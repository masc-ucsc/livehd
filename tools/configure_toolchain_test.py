# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""configure_toolchain.py and the tools/bazel wrapper, against fake compilers."""

import io
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import configure_toolchain as ct  # noqa: E402

BANNERS = {
    "gcc": "gcc (GCC) {v}\nCopyright (C) 2026 Free Software Foundation, Inc.",
    "clang": "clang version {v}",
}

# Answers the queries the script makes; "compiling" writes a program that succeeds.
FAKE = """#!/bin/sh
case "$1" in
  --version) printf '%s\\n' '{banner}'; exit 0 ;;
  -dumpfullversion) echo {version}; exit 0 ;;
  -print-file-name=*) echo '{libdir}'"${{1#-print-file-name=}}"; exit 0 ;;
  -std=c++23) if [ {cxx23} = no ]; then echo "error: unrecognized -std=c++23" >&2; exit 1; fi ;;
esac
name=default
for arg do
  case "$arg" in
    -c) name=compile ;;
    -fuse-ld=*) name=${{arg#-fuse-ld=}} ;;
  esac
done
if [ "$name" != compile ] && [ "$name" != {linker} ]; then
  if [ "$name" = default ]; then
    echo "ld: unsupported relocation" >&2
    echo "collect2: error: ld returned 1 exit status" >&2
  else
    echo "error: cannot find ld.$name" >&2
  fi
  exit 1
fi
while [ $# -gt 0 ]; do
  if [ "$1" = -o ]; then printf '#!/bin/sh\\nexit {run_status}\\n' > "$2"; /bin/chmod +x "$2"; fi
  shift
done
"""


class ConfigureToolchainTest(unittest.TestCase):
    def setUp(self):
        self.tmp = os.path.realpath(tempfile.mkdtemp(dir=os.environ.get("TEST_TMPDIR")))
        self.addCleanup(shutil.rmtree, self.tmp)
        self.output = os.path.join(self.tmp, ct.RC_NAME)
        patcher = mock.patch.object(sys, "platform", "linux")
        patcher.start()
        self.addCleanup(patcher.stop)

    def fake(self, directory, family, version, cxx23=True, libdir="", suffix="", linker="default", run_status=0):
        bindir = os.path.join(self.tmp, directory)
        os.makedirs(bindir, exist_ok=True)
        text = FAKE.format(
            banner=BANNERS[family].format(v=version).replace("\n", "' '"),
            version=version,
            cxx23="yes" if cxx23 else "no",
            libdir=libdir,
            linker=linker,
            run_status=run_status,
        )
        for name in (family, {"gcc": "g++", "clang": "clang++"}[family]):
            path = os.path.join(bindir, name + suffix)
            with open(path, "w") as handle:
                handle.write(text)
            os.chmod(path, 0o755)
        return os.path.join(bindir, family + suffix)

    def pick(self, request, *dirs):
        return ct.select(request, os.pathsep.join(os.path.join(self.tmp, d) for d in dirs), lambda _: None)

    def test_newest_usable_wins(self):
        self.fake("a", "gcc", "15.1.0")
        newest = self.fake("b", "clang", "20.1.2")
        self.fake("c", "gcc", "99.0.0", cxx23=False)
        self.assertEqual(self.pick(None, "a", "b", "c").cc, newest)

    def test_macos_prefers_clang(self):
        gcc = self.fake("a", "gcc", "99.0.0")
        clang = self.fake("b", "clang", "20.1.2")
        self.assertEqual(self.pick(None, "a", "b").cc, gcc)
        with mock.patch.object(sys, "platform", "darwin"):
            self.assertEqual(self.pick(None, "a", "b").cc, clang)

    def test_path_order_breaks_ties(self):
        self.fake("a", "gcc", "15.1.0")
        self.fake("b", "gcc", "15.1.0")
        self.assertEqual(self.pick(None, "b", "a").cc, os.path.join(self.tmp, "b", "gcc"))

    def test_explicit_requests(self):
        old = self.fake("prefix/bin", "gcc", "14.2.0", suffix="-14")
        self.fake("new", "gcc", "16.1.0")
        for request in (old, old.replace("gcc-14", "g++-14"), os.path.join(self.tmp, "prefix")):
            self.assertEqual(self.pick(request, "new").cc, old)
        self.assertEqual(self.pick("gcc-14", "new", "prefix/bin").cc, old)

    def test_rejects_missing_cxx23(self):
        old = self.fake("a", "gcc", "11.4.0", cxx23=False)
        with self.assertRaisesRegex(ct.ToolchainError, "c\\+\\+23") as error:
            self.pick(old, "a")
        self.assertNotIn("lld", str(error.exception))
        with self.assertRaisesRegex(ct.ToolchainError, "no compiler supports"):
            self.pick(None, "a")

    def test_linux_linker_fallback(self):
        lib = os.path.join(self.tmp, "p", "lib64")
        os.makedirs(lib)
        open(os.path.join(lib, "libstdc++.so"), "w").close()
        cc = self.fake("p/bin", "gcc", "16.1.0", linker="lld", libdir=lib + "/")
        self.fake("other", "clang", "15.0.0")
        for request in (cc, None):
            selected = self.pick(request, "p/bin", "other")
            self.assertEqual(selected.cc, cc)
            text = ct.render(selected, "/usr/bin", "auto")
            self.assertIn(f'BAZEL_LINKOPTS=-L{lib}:-Wl,-rpath,{lib}:-fuse-ld=lld"', text)

    def test_linux_checks_linkers_on_path(self):
        # Both are visible to rules_cc but only gold passes the C++23 check.
        bindir = os.path.join(self.tmp, "linkers")
        os.mkdir(bindir)
        for name in ("ld.lld", "ld.gold"):
            os.symlink(sys.executable, os.path.join(bindir, name))
        for family, extra in (("gcc", "-B" + bindir), ("clang", "--ld-path=" + os.path.join(bindir, "ld.gold"))):
            cc = self.fake("bin", family, "20.1.0", linker="gold")
            selected = self.pick(cc, "bin", "linkers")
            self.assertEqual(selected.linker_opts, ("-fuse-ld=gold", extra))
            text = ct.render(selected, bindir, "manual")
            self.assertIn(f'BAZEL_LINKOPTS=-fuse-ld=gold:{extra}"', text)
            self.assertNotIn("ld=lld", text)

    def test_linux_link_failures(self):
        cc = self.fake("a", "gcc", "16.1.0", linker="broken")
        with self.assertRaisesRegex(ct.ToolchainError, "unsupported relocation.*-fuse-ld=lld.*cannot find ld.lld"):
            self.pick(cc, "a")
        other = self.fake("b", "gcc", "15.1.0")
        selected = self.pick(None, "a", "b")
        self.assertEqual(selected.cc, other)
        self.assertNotIn("fuse-ld", ct.render(selected, "/usr/bin", "auto"))

    def test_must_run_after_linker_fallback(self):
        cc = self.fake("a", "clang", "20.1.2", linker="lld", run_status=3)
        with self.assertRaisesRegex(ct.ToolchainError, "running .*exit 3"):
            self.pick(cc, "a")

    @mock.patch.object(sys, "platform", "darwin")
    def test_no_linker_fallback_on_macos(self):
        cc = self.fake("a", "clang", "20.1.2", linker="lld")
        with self.assertRaisesRegex(ct.ToolchainError, "unsupported relocation"):
            self.pick(cc, "a")

    def test_list_shows_fallback_without_writing(self):
        cc = self.fake("bin", "gcc", "16.1.0", linker="lld")
        self.fake("bin", "clang", "20.1.2")
        with mock.patch.dict(os.environ, PATH=os.path.dirname(cc)), mock.patch("sys.stdout", new_callable=io.StringIO) as out:
            self.assertEqual(ct.main(["--list", "--output", self.output]), 0)
        self.assertRegex(out.getvalue(), "gcc .*ok.*-fuse-ld=lld")
        self.assertRegex(out.getvalue(), r"clang .*ok \(driver default\)")
        self.assertIn("ld.lld, ld.gold, ld.mold, ld.bfd", out.getvalue())
        self.assertFalse(os.path.exists(self.output))

    def test_render_private_library_dir(self):
        lib = os.path.join(self.tmp, "p", "lib64")
        os.makedirs(lib)
        open(os.path.join(lib, "libstdc++.so"), "w").close()
        cc = self.fake("p/bin", "gcc", "15.1.0", libdir=lib + "/")
        text = ct.render(self.pick(cc, "p/bin"), "/usr/bin", "manual")
        self.assertIn('common --repo_env="CC=%s"' % cc, text)
        self.assertIn('common --repo_env="BAZEL_LINKOPTS=-L%s:-Wl,-rpath,%s"' % (lib, lib), text)
        self.assertIn('common --repo_env="PATH=%s:/usr/bin"' % os.path.dirname(cc), text)
        self.assertIn('build --host_action_env="CC=%s"' % cc, text)
        self.assertNotIn("APPLE", text)

    @mock.patch.object(sys, "platform", "darwin")
    def test_render_macos_leaves_apple_support(self):
        cc = self.fake("a", "gcc", "16.1.0")
        text = ct.render(self.pick(cc, "a"), "/usr/bin", "manual")
        self.assertIn("BAZEL_NO_APPLE_CPP_TOOLCHAIN=1", text)
        self.assertIn('"BAZEL_LINKLIBS=-lstdc++:-lm"', text)
        self.assertIn('build --host_features="-macos_reproducible"', text)
        clang = ct.Compiler("/opt/llvm/bin/clang", "/opt/llvm/bin/clang++", "clang", False, (23, 0, 0), 0, ())
        text = ct.render(clang, "/usr/bin", "manual")
        self.assertIn('build --copt="-isysroot%s"' % ct.MACOS_SDK, text)
        self.assertNotIn("macos_reproducible", text)
        apple = ct.Compiler("/usr/bin/clang", "/usr/bin/clang++", "clang", True, (21, 0, 0), 0, ())
        text = ct.render(apple, "/usr/bin", "auto")
        self.assertNotIn("BAZEL_NO_APPLE", text)
        self.assertNotIn("action_env", text)

    def wrapper(self, env):
        tools = os.path.join(self.tmp, "ws", "tools")
        if not os.path.isdir(tools):
            os.makedirs(tools)
            for name in ("bazel", "configure_toolchain.py"):
                shutil.copy(os.path.join(HERE, name), tools)
            os.chmod(os.path.join(tools, "bazel"), 0o755)
            os.symlink(sys.executable, os.path.join(self.tmp, "python3"))
        # Like Bazelisk, with the wrapper's directory prepended to PATH.
        full = {"PATH": os.pathsep.join((tools, self.tmp, "/usr/bin", "/bin")), "BAZEL_REAL": "/bin/echo"}
        full.update(env)
        return subprocess.run([os.path.join(tools, "bazel"), "build", "//x"], env=full, capture_output=True, text=True)

    def test_wrapper_configures_once(self):
        # The wrapper runs the real platform logic: a CLT-less fake clang works on both.
        cc = self.fake("a", "clang", "20.1.2")
        rc = os.path.join(self.tmp, "ws", ct.RC_NAME)
        first = self.wrapper({"CC": cc})
        self.assertEqual((first.returncode, first.stdout), (0, "build //x\n"), first.stderr)
        self.assertEqual(ct.read_marker(rc, ct.CC_MARKER), cc, first.stderr)
        with open(rc) as handle:
            self.assertNotIn(os.path.join(self.tmp, "ws", "tools"), handle.read())

        second = self.wrapper({})
        self.assertEqual((second.stdout, second.stderr), ("build //x\n", ""))

        # An automatic choice whose compiler disappears is made again.
        other = self.fake("b", "clang", "21.0.1")
        os.remove(cc)
        third = self.wrapper({"CC": other})
        self.assertEqual(third.stdout, "build //x\n")
        self.assertEqual(ct.read_marker(rc, ct.CC_MARKER), other, third.stderr)

    def test_wrapper_stops_before_build_on_failed_link(self):
        cc = self.fake("a", "gcc", "16.1.0", linker="broken")
        result = self.wrapper({"CC": cc})
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")
        self.assertIn("unsupported relocation", result.stderr)
        self.assertFalse(os.path.exists(os.path.join(self.tmp, "ws", ct.RC_NAME)))

    def test_ensure_keeps_a_manual_choice(self):
        with open(self.output, "w") as handle:
            handle.write(ct.CC_MARKER + "/nonexistent/gcc\n" + ct.MODE_MARKER + "manual\n")
        self.assertEqual(ct.main(["--ensure", "--output", self.output]), 1)
        self.assertEqual(ct.read_marker(self.output, ct.CC_MARKER), "/nonexistent/gcc")


if __name__ == "__main__":
    unittest.main()
