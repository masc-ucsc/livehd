#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Select the gcc/clang that Bazel uses to build LiveHD.

  tools/configure_toolchain.py                    # newest usable compiler on PATH
  tools/configure_toolchain.py /opt/gcc-15        # install prefix or bin directory
  tools/configure_toolchain.py /usr/bin/clang-20  # a specific compiler
  tools/configure_toolchain.py gcc-14             # a name looked up on PATH
  tools/configure_toolchain.py --list             # show what was found, write nothing

The choice is written to .bazelrc.toolchain (per machine, not tracked), which
.bazelrc imports. tools/bazel runs this script the first time Bazel is invoked.

A compiler is usable when it builds and runs a -std=c++23 program. On Linux
we check the linker too (see --list for the fallback order). "Newest" is
the highest version number; macOS prefers any usable clang over gcc. When $CC is
set, the automatic choice is that compiler instead.
"""

import argparse
import collections
import os
import re
import shutil
import subprocess
import sys
import tempfile

RC_NAME = ".bazelrc.toolchain"
CC_MARKER = "# livehd-toolchain-cc: "
MODE_MARKER = "# livehd-toolchain-mode: "

# Keep in step with the build:macos flags in .bazelrc.
MACOS_MIN_FLAG = "-mmacosx-version-min=26.0"
# The SDK path rules_cc accepts as built-in (versioned aliases of it are not).
MACOS_SDK = "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk"

# Compilers here are what apple_support already builds with.
APPLE_SYSTEM_DIRS = ("/usr/bin", "/Library/Developer/CommandLineTools/usr/bin")
# Actions find compilers here without any PATH help.
SYSTEM_BIN_DIRS = ("/usr/bin", "/bin")
# Runtime libraries here are on the dynamic loader's default search path.
SYSTEM_LIB_DIRS = ("/usr/lib", "/usr/lib32", "/usr/lib64", "/lib", "/lib32", "/lib64")
STANDARD_PATH = ("/usr/local/bin", "/usr/bin", "/bin", "/usr/sbin", "/sbin")

CANDIDATE_RE = re.compile(r"^(gcc|clang)(-\d+(\.\d+)*)?$")

# What LiveHD needs from -std=c++23, in both the compiler and its C++ library.
CXX_PROBE = r"""
#include <charconv>
#include <format>
#include <print>
#include <string>

#if __cplusplus <= 202002L
#error "-std=c++23 did not enable C++23"
#endif

int main() {
  const char text[] = "1.5";
  double     value  = 0;
  std::from_chars(text, text + 3, value);
  const std::string out = std::format("{}", value);
  std::println("{}", out);
  return out == "1.5" ? 0 : 1;
}
"""
C_PROBE = "int main(void) { return 0; }\n"

Compiler = collections.namedtuple("Compiler", "cc cxx family apple version order linker_opts")
Result = collections.namedtuple("Result", "returncode stdout stderr")
LINUX_LINKERS = ("lld", "gold", "mold", "bfd")


class ToolchainError(Exception):
    pass


def is_macos():
    return sys.platform == "darwin"


def run(cmd, env=None):
    """Run cmd, capturing text output. Only Python 3.3+ standard library calls."""
    try:
        proc = subprocess.Popen(cmd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    except OSError as exc:
        return Result(127, "", str(exc))
    try:
        out, err = proc.communicate(timeout=120)
    except subprocess.TimeoutExpired as exc:
        proc.kill()
        proc.communicate()
        return Result(127, "", str(exc))
    return Result(proc.returncode, out.decode("utf-8", "replace"), err.decode("utf-8", "replace"))


def is_executable(path):
    return os.path.isfile(path) and os.access(path, os.X_OK)


def path_dirs(path_value):
    """Absolute, existing, unique directories of a PATH string, in order."""
    dirs = []
    for entry in path_value.split(os.pathsep):
        entry = os.path.normpath(entry) if entry else ""
        if os.path.isabs(entry) and os.path.isdir(entry) and entry not in dirs:
            dirs.append(entry)
    return dirs


def c_driver_name(name):
    for cxx, cc in (("clang++", "clang"), ("g++", "gcc"), ("c++", "cc")):
        if cxx in name:
            return cc.join(name.rsplit(cxx, 1))
    return name


def cxx_driver_name(name):
    for cc, cxx in (("clang", "clang++"), ("gcc", "g++"), ("cc", "c++")):
        if cc in name:
            return cxx.join(name.rsplit(cc, 1))
    return None


def identify(path, order=0):
    """Describe the compiler at `path` (either driver). Raises ToolchainError."""
    directory, name = os.path.split(os.path.abspath(path))
    cc = os.path.join(directory, c_driver_name(name))
    if not is_executable(cc):
        raise ToolchainError("%s: no executable C compiler" % cc)

    banner = run([cc, "--version"])
    if banner.returncode != 0:
        raise ToolchainError("%s --version failed: %s" % (cc, banner.stderr.strip()))
    text = banner.stdout
    clang = re.search(r"clang version (\d+(?:\.\d+)*)", text)
    if clang:
        family, version = "clang", clang.group(1)
    elif "Free Software Foundation" in text:
        dumped = run([cc, "-dumpfullversion", "-dumpversion"])
        family, version = "gcc", dumped.stdout.strip()
    else:
        raise ToolchainError("%s is neither gcc nor clang" % cc)
    if not re.match(r"^\d+(\.\d+)*$", version):
        raise ToolchainError("%s: cannot read its version" % cc)

    cxx_name = cxx_driver_name(os.path.basename(cc))
    cxx = os.path.join(directory, cxx_name) if cxx_name else ""
    if not is_executable(cxx):
        raise ToolchainError("%s: the matching C++ compiler (%s) is missing" % (cc, cxx or "unknown name"))

    return Compiler(cc, cxx, family, "Apple clang" in text, tuple(int(x) for x in version.split(".")), order, ())


def version_string(compiler):
    name = "Apple clang" if compiler.apple else compiler.family
    return "%s %s" % (name, ".".join(str(x) for x in compiler.version))


def scan_directory(directory, order):
    try:
        names = os.listdir(directory)
    except OSError:
        return []
    found = []
    # Unversioned names first, so that they win over their aliases below.
    for name in sorted((n for n in names if CANDIDATE_RE.match(n)), key=lambda n: (len(n), n)):
        try:
            found.append(identify(os.path.join(directory, name), order))
        except ToolchainError:
            continue
    return found


def discover(directories):
    """Every gcc/clang in `directories`, one entry per distinct compiler."""
    unique = {}
    for order, directory in enumerate(directories):
        for compiler in scan_directory(directory, order):
            key = (os.path.realpath(compiler.cc), compiler.family, compiler.version)
            kept = unique.get(key)
            # macOS ships /usr/bin/gcc as another name for clang: report clang.
            misnamed = kept and compiler.family == "clang" and "clang" not in os.path.basename(kept.cc)
            if kept is None or (misnamed and "clang" in os.path.basename(compiler.cc) and kept.order == order):
                unique[key] = compiler
    return list(unique.values())


def rank(compilers):
    """Best first: newest version, earlier PATH entry on a tie; clang first on macOS."""

    def key(c):
        prefer_clang = is_macos() and c.family == "clang"
        return (prefer_clang, c.version, -c.order, c.family == "clang", "clang" in os.path.basename(c.cc))

    return sorted(compilers, key=key, reverse=True)


def uses_apple_toolchain(compiler):
    return is_macos() and compiler.apple and os.path.dirname(compiler.cc) in APPLE_SYSTEM_DIRS


def runtime_lib_dir(compiler):
    """Directory of the compiler's C++ library when the loader would not search it."""
    suffix = "dylib" if is_macos() else "so"
    if compiler.family == "clang" and is_macos():
        # Homebrew/upstream LLVM ship their own libc++ beside the compiler.
        prefix = os.path.dirname(os.path.dirname(os.path.realpath(compiler.cc)))
        library = os.path.join(prefix, "lib", "c++", "libc++." + suffix)
    else:
        library = run([compiler.cc, "-print-file-name=libstdc++." + suffix]).stdout.strip()
    if not os.path.isabs(library) or not os.path.exists(library):
        return None
    directory = os.path.dirname(os.path.realpath(library))
    for system in SYSTEM_LIB_DIRS:
        if directory == system or directory.startswith(system + "/"):
            return None
    return directory


def toolchain_path(compiler, path_value):
    """PATH for repository rules: the caller's, plus the compiler's directory."""
    dirs = path_dirs(path_value) or list(STANDARD_PATH)
    directory = os.path.dirname(compiler.cc)
    if directory not in dirs:
        dirs.insert(0, directory)
    return os.pathsep.join(dirs)


def action_path(compiler):
    dirs = [os.path.dirname(compiler.cc)]
    dirs += [d for d in STANDARD_PATH if d not in dirs]
    return os.pathsep.join(dirs)


def link_settings(compiler):
    """(BAZEL_LINKOPTS list, BAZEL_LINKLIBS list or None) for the rules_cc toolchain."""
    opts = []
    libdir = runtime_lib_dir(compiler)
    if libdir:
        opts = ["-L" + libdir, "-Wl,-rpath," + libdir]
    # rules_cc assumes libc++ on macOS, which is wrong for gcc.
    libs = ["-lstdc++", "-lm"] if is_macos() and compiler.family == "gcc" else None
    return opts, libs


def macos_flags(compiler):
    """Bazel flags that make the rules_cc toolchain work with this compiler on macOS."""
    if compiler.family == "gcc":
        # These rules_cc features pass clang-only flags (-ffile-compilation-dir,
        # -fobjc-link-runtime). The latter also pulled in CoreFoundation (abseil).
        return [
            (flag, "-" + feature)
            for feature in ("macos_reproducible", "macos_default_link_flags")
            for flag in ("--features", "--host_features")
        ] + [(flag, "-Wl,-framework,CoreFoundation") for flag in ("--linkopt", "--host_linkopt")] + [
            # libstdc++ needs the SDK declarations that a lone _XOPEN_SOURCE (abseil) hides.
            (flag, "-D_DARWIN_C_SOURCE")
            for flag in ("--copt", "--host_copt")
        ]
    # Other clangs may default to a versioned SDK path, which fails inclusion checks.
    return [(flag, "-isysroot" + MACOS_SDK) for flag in ("--copt", "--host_copt", "--linkopt", "--host_linkopt")]


def linker_options(compiler, path):
    """Yield driver flags in probe order, with () for the driver default."""
    if not sys.platform.startswith("linux"):
        yield ()
        return

    # rules_cc tries lld and gold before the driver default, using an empty
    # program. When either is on PATH, validate and pin a named linker instead
    # of letting that weaker check override a successful C++23 probe.
    paths = {name: shutil.which("ld." + name, path=path) for name in LINUX_LINKERS}
    named_first = paths["lld"] or paths["gold"]
    if not named_first:
        yield ()
    for name in LINUX_LINKERS:
        # The driver can also find linkers in its private search directories.
        flags = ("-fuse-ld=" + name,)
        binary = paths[name]
        if binary and compiler.family == "clang":
            # Override any --ld-path added by rules_cc for a different linker.
            flags += ("--ld-path=" + binary,)
        elif binary and os.path.dirname(binary) not in action_path(compiler).split(os.pathsep):
            # Bazel actions have a shorter PATH than repository rules.
            flags += ("-B" + os.path.dirname(binary),)
        yield flags
    if named_first:
        yield ()


def probe(compiler, path_value):
    """Return the compiler with its tested link options, or raise ToolchainError."""
    if is_macos() and compiler.apple and not uses_apple_toolchain(compiler):
        raise ToolchainError("Apple clang is only supported from the Command Line Tools (use /usr/bin/clang)")

    # Bazel actions do not inherit LD_LIBRARY_PATH and friends, so neither does the probe.
    env = {"PATH": toolchain_path(compiler, path_value)}
    for name in ("HOME", "TMPDIR"):
        if name in os.environ:
            env[name] = os.environ[name]
    platform_flags = [MACOS_MIN_FLAG] if is_macos() else []
    if is_macos() and compiler.family == "clang" and not uses_apple_toolchain(compiler):
        platform_flags.append("-isysroot" + MACOS_SDK)
    if uses_apple_toolchain(compiler):
        opts, libs = [], None
    else:
        opts, libs = link_settings(compiler)
    if libs is None:
        libs = ["-lc++" if is_macos() else "-lstdc++", "-lm"]

    def check(what, cmd):
        result = run(cmd, env)
        if result.returncode != 0:
            lines = (result.stderr or result.stdout).strip().splitlines()
            # Do not hide the linker's diagnostic behind a generic driver summary.
            errors = [
                line
                for line in lines
                if ("error" in line.lower() or "undefined reference" in line)
                and "ld returned" not in line
                and "linker command failed" not in line
            ]
            detail = (errors or lines)[0] if lines else "exit " + str(result.returncode)
            raise ToolchainError(what + " failed: " + detail)

    with tempfile.TemporaryDirectory(prefix="livehd-toolchain-") as tmp:
        c_src, cxx_src = os.path.join(tmp, "probe.c"), os.path.join(tmp, "probe.cpp")
        for source, text in ((c_src, C_PROBE), (cxx_src, CXX_PROBE)):
            with open(source, "w") as handle:
                handle.write(text)
        obj = os.path.join(tmp, "probe.o")
        binary = os.path.join(tmp, "probe")
        driver = [compiler.cc] + platform_flags
        check("-std=gnu17", driver + ["-std=gnu17", "-c", c_src, "-o", os.path.join(tmp, "c.o")])
        check("-std=c++23", driver + ["-std=c++23", "-fexceptions", "-c", cxx_src, "-o", obj])

        # Like Bazel, link C++ through the C driver. Reuse the object on retries.
        failures = []
        for flags in linker_options(compiler, env["PATH"]):
            label = flags[0] if flags else "default linker"
            try:
                check("linking with " + label, driver + [obj, "-o", binary] + opts + list(flags) + libs)
                check("running the -std=c++23 probe with " + label, [binary])
            except ToolchainError as exc:
                failures.append(str(exc))
                continue
            return compiler._replace(linker_opts=flags)
        raise ToolchainError(" | ".join(failures))


def first_usable(compilers, path_value, log):
    rejected = []
    for compiler in rank(compilers):
        try:
            selected = probe(compiler, path_value)
        except ToolchainError as exc:
            rejected.append("%s (%s): %s" % (compiler.cc, version_string(compiler), exc))
            continue
        for reason in rejected:
            log("skipping " + reason)
        return selected
    if not rejected:
        raise ToolchainError("no gcc or clang found")
    raise ToolchainError("no compiler supports -std=c++23 with a working linker and runtime:\n  " + "\n  ".join(rejected))


def select(request, path_value, log):
    """The compiler for `request` (None = automatic, else a name, file or directory)."""
    if request is None:
        return first_usable(discover(path_dirs(path_value)), path_value, log)

    request = os.path.expanduser(request)
    if os.path.isdir(request):
        root = os.path.abspath(request)
        compilers = discover([d for d in (root, os.path.join(root, "bin")) if os.path.isdir(d)])
        if not compilers:
            raise ToolchainError("no gcc or clang in %s or %s/bin" % (root, root))
        return first_usable(compilers, path_value, log)

    if os.sep not in request:
        found = shutil.which(request, path=path_value)
        if not found:
            raise ToolchainError("%s is not on PATH" % request)
        request = found
    compiler = identify(request)
    try:
        return probe(compiler, path_value)
    except ToolchainError as exc:
        raise ToolchainError("%s (%s) cannot be used: %s" % (compiler.cc, version_string(compiler), exc))


def rc_quote(text):
    return '"%s"' % text.replace("\\", "\\\\").replace('"', '\\"')


def list_escape(text):
    """Escape one element of a ':' separated BAZEL_* option list."""
    return text.replace("%", "%%").replace(":", "%:")


def render(compiler, path_value, mode):
    lines = [
        "# Generated by tools/configure_toolchain.py: do not edit, do not commit.",
        "# Change it with `tools/configure_toolchain.py [compiler]`.",
        CC_MARKER + compiler.cc,
        MODE_MARKER + mode,
        "# " + version_string(compiler),
        "",
    ]

    def repo_env(name, value):
        lines.append("common --repo_env=" + rc_quote("%s=%s" % (name, value)))

    repo_env("CC", compiler.cc)
    repo_env("CXX", compiler.cxx)
    repo_env("PATH", toolchain_path(compiler, path_value))

    if uses_apple_toolchain(compiler):
        lines.append("# Built through the apple_support toolchain (Command Line Tools).")
    else:
        if is_macos():
            lines.append("# Replace apple_support and Xcode detection with the rules_cc toolchain for CC.")
            repo_env("BAZEL_NO_APPLE_CPP_TOOLCHAIN", "1")
            repo_env("BAZEL_USE_LEGACY_MACOS_TOOLCHAIN", "1")
            lines.extend("build %s=%s" % (flag, rc_quote(value)) for flag, value in macos_flags(compiler))
        opts, libs = link_settings(compiler)
        if opts:
            lines.append("# The C++ library is outside the loader's default path: link and rpath it.")
        opts.extend(compiler.linker_opts)
        if opts:
            repo_env("BAZEL_LINKOPTS", ":".join(list_escape(o) for o in opts))
        if libs:
            repo_env("BAZEL_LINKLIBS", ":".join(list_escape(o) for o in libs))

    if os.path.dirname(compiler.cc) not in SYSTEM_BIN_DIRS:
        lines.append("# A non-system compiler: build actions need to find it and its tools too.")
        for name, value in (("CC", compiler.cc), ("CXX", compiler.cxx), ("PATH", action_path(compiler))):
            for flag in ("--action_env", "--host_action_env"):
                lines.append("build %s=%s" % (flag, rc_quote("%s=%s" % (name, value))))

    return "\n".join(lines) + "\n"


def read_marker(rc_path, marker):
    try:
        with open(rc_path) as handle:
            for line in handle:
                if line.startswith(marker):
                    return line[len(marker):].rstrip("\n")
    except OSError:
        pass
    return None


def write_atomically(path, text):
    handle, tmp = tempfile.mkstemp(prefix=os.path.basename(path) + ".", dir=os.path.dirname(path))
    with os.fdopen(handle, "w") as out:
        out.write(text)
    os.chmod(tmp, 0o644)
    os.replace(tmp, path)


def default_output():
    return os.path.join(os.path.dirname(os.path.dirname(os.path.realpath(__file__))), RC_NAME)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("compiler", nargs="?", help="compiler path or name, bin directory or install prefix")
    parser.add_argument("--list", action="store_true", help="check compilers on PATH and show the linker chosen on Linux")
    parser.add_argument("--dry-run", action="store_true", help="print the file instead of writing it")
    parser.add_argument("--ensure", action="store_true", help="only write if the file is missing or its compiler is gone")
    parser.add_argument("--output", default=None, help="file to write (default: <repo>/%s)" % RC_NAME)
    args = parser.parse_args(argv)

    def log(message):
        print("configure_toolchain: " + message, file=sys.stderr)

    # Bazelisk puts the wrapper's own directory on PATH: keep it out of the file.
    own_dir = os.path.dirname(os.path.realpath(__file__))
    path_value = os.pathsep.join(
        d for d in path_dirs(os.environ.get("PATH", os.pathsep.join(STANDARD_PATH))) if os.path.realpath(d) != own_dir
    )
    output = os.path.abspath(args.output or default_output())

    if args.list:
        compilers = rank(discover(path_dirs(path_value)))
        for compiler in compilers:
            try:
                selected = probe(compiler, path_value)
                status = "ok"
                if sys.platform.startswith("linux"):
                    status += " ({})".format(" ".join(selected.linker_opts) or "driver default")
            except ToolchainError as exc:
                status = str(exc)
            print("%-40s %-24s %s" % (compiler.cc, version_string(compiler), status))
        if sys.platform.startswith("linux"):
            print("Linux checks " + ", ".join("ld." + name for name in LINUX_LINKERS) + " in order until the C++23 probe runs.")
            print("The driver default comes first, or last as a fallback when ld.lld or ld.gold is on PATH.")
        current = read_marker(output, CC_MARKER)
        print("configured: %s" % (current or "nothing"))
        return 0 if compilers else 1

    if args.ensure and os.path.exists(output):
        current = read_marker(output, CC_MARKER)
        if current is None or is_executable(current):
            return 0
        if read_marker(output, MODE_MARKER) != "auto":
            log("error: %s selects %s, which is gone; run tools/configure_toolchain.py" % (output, current))
            return 1
        log("%s is gone, selecting again" % current)

    request, mode = args.compiler, "manual"
    if request is None:
        mode = "auto"
        request = os.environ.get("CC") or None
        if request:
            log("using $CC=%s" % request)

    try:
        compiler = select(request, path_value, log)
    except ToolchainError as exc:
        log("error: %s" % exc)
        return 1

    text = render(compiler, path_value, mode)
    if args.dry_run:
        sys.stdout.write(text)
        return 0
    write_atomically(output, text)
    linker = " with " + " ".join(compiler.linker_opts) if compiler.linker_opts else ""
    log("selected %s (%s)%s, wrote %s" % (compiler.cc, version_string(compiler), linker, output))
    return 0


if __name__ == "__main__":
    sys.exit(main())
