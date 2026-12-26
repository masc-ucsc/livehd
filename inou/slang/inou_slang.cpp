// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// clang-format off

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <optional>

#include "absl/strings/str_split.h"

#include "diag.hpp"
#include "file_utils.hpp"
#include "slang_context.hpp"
#include "liberty_dff.hpp"
#include "inou_slang.hpp"

#include "bench.hpp"

// clang-format on

extern int slang_main(int argc, char** argv, Slang_context& tree);  // in slang_driver.cpp

static Pass_plugin sample("inou.verilog", Inou_slang::setup);

namespace {
namespace fs = std::filesystem;

// Locate LiveHD's built-in `tech/rtl` Verilog library: the cgen_memory_*.v RAM
// wrappers that cgen emits ``\`include "cgen_memory_<R>rd_<W>wr.v"`` lines for.
// cgen-generated Verilog read back through --reader slang (e.g. the `lhd lec`
// re-check path) must find these, so the directory is added to slang's include
// search path by default. Probed across the bazel runfiles layouts (a direct
// ./bazel-bin invocation, `bazel run`, `bazel test`) and the source/install
// tree; returns nullopt when no copy is found (the include then fails as before
// — nothing to add). A directory only counts when it actually holds a wrapper.
std::optional<std::string> find_ware_rtl_dir() {
  auto is_ware_rtl = [](const fs::path& p) -> bool {
    std::error_code ec;
    return fs::is_regular_file(p / "cgen_memory_1rd_1wr.v", ec);
  };
  // A runfiles/exec root nests the workspace under its REPO directory: `_main`
  // when livehd is the ROOT module, but `livehd+` (bzlmod canonical name) or
  // `livehd` when livehd is a DEPENDENCY -- which is how lhdsuite/lhdtrack
  // consume it, and the layout this used to miss silently. A plain source/exec
  // root holds `tech/rtl` directly. Same probe list as inou.yosys's bundled
  // script resolver and pass.abc's memory_rtl_dir, for the same reason.
  auto under = [&](const fs::path& base) -> std::optional<std::string> {
    for (const char* ws : {"livehd+", "_main", "livehd"}) {
      if (fs::path cand = base / ws / "tech" / "rtl"; is_ware_rtl(cand)) {
        return cand.string();
      }
    }
    if (fs::path direct = base / "tech" / "rtl"; is_ware_rtl(direct)) {
      return direct.string();
    }
    return std::nullopt;
  };

  // 1. Runfiles dir from the environment (`bazel run` / `bazel test`).
  for (const char* env : {"RUNFILES_DIR", "TEST_SRCDIR"}) {
    if (const char* v = std::getenv(env); v != nullptr && *v != '\0') {
      if (auto r = under(fs::path(v))) {
        return r;
      }
    }
  }

  // 2. `<exe>.runfiles/...` sitting next to the binary (direct ./bazel-bin run).
  const fs::path exe_dir = livehd::file_utils::get_exe_path();
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(exe_dir, ec)) {
    if (e.path().extension() == ".runfiles") {
      if (auto r = under(e.path())) {
        return r;
      }
    }
  }

  // 3. Source / install tree relative to the exe, then the current directory.
  for (const fs::path& base : {exe_dir, exe_dir.parent_path(), exe_dir.parent_path().parent_path(), fs::path{"."}}) {
    if (auto r = under(base)) {
      return r;
    }
  }

  return std::nullopt;
}
}  // namespace

void Inou_slang::setup() {
  Eprp_method m1("inou.verilog", "System verilog to LNAST using slang", &Inou_slang::work);

  m1.add_label_optional("files", "input verilog files (optional when slang_flags supplies the sources, e.g. -F filelist.f)");
  m1.add_label_optional("top", "elaborate only this top module's hierarchy (forwarded to slang as --top)");

  m1.add_label_optional("timecheck", "true to keep timechecks on generated mods (default: suppressed for slang input)");
  m1.add_label_optional("unroll_limit", "slang-side loop unroll budget per process (default: 4000)");
  m1.add_label_optional("roll_loops",
                        "true to hand a canonical procedural `for` to LNAST as a LOOP (break/continue supported) instead of "
                        "unrolling it in the reader");
  m1.add_label_optional("preserve_param_provenance",
                        "true to keep package params as `pkg.PARAM` refs + emit `pub comptime const` package units (readable Pyrope emission)");
  m1.add_label_optional("struct_port_bundles",
                        "false to flatten qualifying packed-struct ports into one bus (default true: LiveHD's representation of a "
                        "struct is a bundle)");
  m1.add_label_optional("flat_top_io",
                        "true to keep ONLY the top module's struct ports packed (for generated-vs-original Verilog equivalence, "
                        "where the top interface must match)");
  m1.add_label_optional("inout_as_driven",
                        "true to lower an inout port as an output when its module drives it (a z drive is a don't-care) and as an "
                        "input otherwise; the external value of a bidirectional pad is not modeled (default: inout is refused)");
  m1.add_label_optional("inout_pair",
                        "true to lower an inout port `p` as the outputs `p` and `p__drive` and the inputs `p__in` and `p__in__drive` "
                        "(the top module has no `p__in__drive`); wins over inout_as_driven (default: inout is refused)");
  m1.add_label_optional("slang_flags", "raw slang driver args ('\\x1f'-separated, e.g. -F filelist.f); supplied by `lhd --reader slang -- ...`");
  m1.add_label_optional("ignore_uninstantiated_modules",
                        "skip semantic elaboration of modules outside the --top hierarchy (same as the slang flag "
                        "--ignore-uninstantiated-modules; syntax errors are still reported everywhere); default true when "
                        "a top is given, false to elaborate every module");
  m1.add_label_optional("translate_off",
                        "true (default) to drop the source text between `// synopsys translate_off` and `// synopsys translate_on` (and the "
                        "`synthesis` and `pragma` spellings), as DC, Yosys and Vivado do (same as slang --translate-off-format)");
  m1.add_label_optional("liberty_macro_precedence",
                        "a synth.liberty RAM macro wins over a same-named design-source module, with a note (default true, like "
                        "Yosys read_liberty -overwrite); false to refuse the collision");
  m1.add_label_optional("liberty_allow_truncation",
                        "true to keep the low bits when a wider actual drives a narrower synth.liberty RAM input, with a warning "
                        "(default: refuse; Verilog/Yosys truncate silently)");
  m1.add_label_optional("liberty_cells",
                        "bind a module that only the selected synth.liberty defines (a standard cell instantiated by name) as a "
                        "typed, opaque cell instance (default true; false to report it as an unknown module)");
  m1.add_label_optional("unconnected_input", "zero|one to read an unconnected instance input as that constant instead of the unknown 'x (default: x)");
  m1.add_label_optional("blackbox_attribute",
                        "true to treat a module marked (* blackbox *) as an interface only: ports declared, no body, instances stay opaque");
  m1.add_label_optional("flatten_state_arrays",
                        "true to lower a one-dimensional unpacked state array as one register vector instead of a Memory with a port per access");

  register_pass(m1);

  Eprp_method m2("inou.slang", "alias for inou.verilog (System verilog to LNAST using slang)", &Inou_slang::work);
  m2.add_label_optional("files", "input verilog files (optional when slang_flags supplies the sources, e.g. -F filelist.f)");
  m2.add_label_optional("top", "elaborate only this top module's hierarchy (forwarded to slang as --top)");

  m2.add_label_optional("timecheck", "true to keep timechecks on generated mods (default: suppressed for slang input)");
  m2.add_label_optional("unroll_limit", "slang-side loop unroll budget per process (default: 4000)");
  m2.add_label_optional("roll_loops",
                        "true to hand a canonical procedural `for` to LNAST as a LOOP (break/continue supported) instead of "
                        "unrolling it in the reader");
  m2.add_label_optional("preserve_param_provenance",
                        "true to keep package params as `pkg.PARAM` refs + emit `pub comptime const` package units (readable Pyrope emission)");
  m2.add_label_optional("struct_port_bundles",
                        "false to flatten qualifying packed-struct ports into one bus (default true: LiveHD's representation of a "
                        "struct is a bundle)");
  m2.add_label_optional("flat_top_io",
                        "true to keep ONLY the top module's struct ports packed (for generated-vs-original Verilog equivalence, "
                        "where the top interface must match)");
  m2.add_label_optional("inout_as_driven",
                        "true to lower an inout port as an output when its module drives it (a z drive is a don't-care) and as an "
                        "input otherwise; the external value of a bidirectional pad is not modeled (default: inout is refused)");
  m2.add_label_optional("inout_pair",
                        "true to lower an inout port `p` as the outputs `p` and `p__drive` and the inputs `p__in` and `p__in__drive` "
                        "(the top module has no `p__in__drive`); wins over inout_as_driven (default: inout is refused)");
  m2.add_label_optional("slang_flags", "raw slang driver args ('\\x1f'-separated, e.g. -F filelist.f); supplied by `lhd --reader slang -- ...`");
  m2.add_label_optional("ignore_uninstantiated_modules",
                        "skip semantic elaboration of modules outside the --top hierarchy (same as the slang flag "
                        "--ignore-uninstantiated-modules; syntax errors are still reported everywhere); default true when "
                        "a top is given, false to elaborate every module");
  m2.add_label_optional("translate_off",
                        "true (default) to drop the source text between `// synopsys translate_off` and `// synopsys translate_on` (and the "
                        "`synthesis` and `pragma` spellings), as DC, Yosys and Vivado do (same as slang --translate-off-format)");
  m2.add_label_optional("liberty_macro_precedence",
                        "a synth.liberty RAM macro wins over a same-named design-source module, with a note (default true, like "
                        "Yosys read_liberty -overwrite); false to refuse the collision");
  m2.add_label_optional("liberty_allow_truncation",
                        "true to keep the low bits when a wider actual drives a narrower synth.liberty RAM input, with a warning "
                        "(default: refuse; Verilog/Yosys truncate silently)");
  m2.add_label_optional("liberty_cells",
                        "bind a module that only the selected synth.liberty defines (a standard cell instantiated by name) as a "
                        "typed, opaque cell instance (default true; false to report it as an unknown module)");
  m2.add_label_optional("unconnected_input", "zero|one to read an unconnected instance input as that constant instead of the unknown 'x (default: x)");
  m2.add_label_optional("blackbox_attribute",
                        "true to treat a module marked (* blackbox *) as an interface only: ports declared, no body, instances stay opaque");
  m2.add_label_optional("flatten_state_arrays",
                        "true to lower a one-dimensional unpacked state array as one register vector instead of a Memory with a port per access");

  m2.add_label_optional("liberty", "Selected Liberty: typed, opaque memory-cell interfaces", "");
  register_pass(m2);
}

Inou_slang::Inou_slang(const Eprp_var& var) : Pass("inou.slang", var) {}

void Inou_slang::work(Eprp_var& var) {
  LHD_BENCH("verilog", "verilog_tolnast");
  Inou_slang p(var);

  std::vector<char*> argv;

  argv.push_back(strdup("lhd"));  // argv[0] placeholder for the slang driver

  // Collect the raw slang_flags first so the convenience defaults below
  // (`--quiet`, `--ignore-unknown-modules`) are only injected when the caller
  // did NOT already pass them. slang declares these as `optional<bool>`
  // options, so supplying one twice is a hard "more than one value provided"
  // error rather than a harmless repeat.
  std::vector<std::string> user_flags;
  const bool has_slang_flags = var.has_label("slang_flags");
  if (has_slang_flags) {
    auto txt = var.get("slang_flags");
    for (const auto f : absl::StrSplit(txt, '\x1f')) {
      if (!f.empty()) {
        user_flags.emplace_back(f);
      }
    }
  }
  const auto user_has = [&](std::string_view flag) { return std::find(user_flags.begin(), user_flags.end(), flag) != user_flags.end(); };

  if (!user_has("-q") && !user_has("--quiet")) {
    argv.push_back(strdup("--quiet"));
  }
  if (!user_has("--ignore-unknown-modules")) {
    argv.push_back(strdup("--ignore-unknown-modules"));
  }
  // slang's default parser recursion cap (1024) rejects some cgen-emitted
  // Verilog: a wide mux/case chain (e.g. a large priority encoder) lowers to
  // deeply nested if/else or concatenation expressions that legitimately need
  // more parser stack depth than typical hand-written RTL ("language
  // constructs are too deeply nested" / ParseTreeTooDeep). Raise it well above
  // anything reasonable rather than rejecting valid-but-deep generated code.
  if (!user_has("--max-parse-depth")) {
    argv.push_back(strdup("--max-parse-depth"));
    argv.push_back(strdup("8192"));
  }

  // Vendor-bundle policies are also available through typed labels. Honor
  // synthesis translate-off regions by default, as Yosys does; callers can
  // explicitly disable this with compile.slang.translate_off=false. Raw
  // translate-off formats override the built-in list.
  const auto label_true = [&](std::string_view label) { return var.has_label(label) && (var.get(label) == "true" || var.get(label) == "1"); };
  const auto user_has_prefix
      = [&](std::string_view prefix) { return std::any_of(user_flags.begin(), user_flags.end(), [&](const std::string& f) { return f.starts_with(prefix); }); };
  // Default on whenever a top is given: modules outside its hierarchy are not the design (vendor bundles carry
  // unfinished or simulation-only modules); compile.slang.ignore_uninstantiated_modules=false elaborates them all.
  const bool ignore_uninstantiated = var.has_label("ignore_uninstantiated_modules") ? label_true("ignore_uninstantiated_modules")
                                                                                    : (var.has_label("top") && !var.get("top").empty()) || user_has("--top");
  if (ignore_uninstantiated && !user_has("--ignore-uninstantiated-modules")) {
    argv.push_back(strdup("--ignore-uninstantiated-modules"));
  }
  if ((!var.has_label("translate_off") || label_true("translate_off")) && !user_has_prefix("--translate-off-format")) {
    for (const char* common : {"synopsys", "synthesis", "pragma"}) {
      argv.push_back(strdup("--translate-off-format"));
      argv.push_back(strdup(std::format("{},translate_off,translate_on", common).c_str()));
    }
  }

  // Forward lhd's `--top` so slang elaborates ONLY that module's hierarchy.
  // Without it slang auto-tops EVERY uninstantiated module (e.g. a SimTop with
  // difftest probes), wasting elaboration on -- and emitting reader errors for
  // -- modules outside the design under test. Skip when the caller already
  // passed an explicit `--top` in the raw slang args (slang's `--top` is
  // repeatable, but honor the user's intent).
  if (!user_has("--top") && var.has_label("top")) {
    auto top = var.get("top");
    if (!top.empty() && top != "-auto-top") {
      argv.push_back(strdup("--lhd-top"));
      argv.push_back(strdup(std::string(top).c_str()));
    }
  }

  // `files` is optional: slang_flags (e.g. `-F filelist.f`) may supply the
  // sources instead. The `files` label, when present, is a comma list; when
  // absent the Pass base leaves a "/INVALID" sentinel, so read the label
  // directly rather than `p.files`. Parsed up here so the input directories can
  // seed the default include search path below.
  std::vector<std::string> file_list;
  if (var.has_label("files")) {
    auto txt = var.get("files");
    if (!txt.empty()) {
      file_list = absl::StrSplit(txt, ',');
    }
  }

  // Default include search path: the
  // directory of every input source file (the documented "verilog paths"
  // default — lets a source ``\`include`` a header sitting next to a sibling
  // input), then LiveHD's built-in `tech/rtl` library (so cgen-generated
  // Verilog, whose memories ``\`include "cgen_memory_*.v"``, reads back without
  // the caller spelling out `-I tech/rtl`). slang searches a quoted include's
  // own directory first, so these are pure fallbacks and never shadow a local
  // file. De-duplicated to keep the argv tidy.
  std::vector<std::string> inc_dirs;
  const auto add_inc = [&](std::string dir) {
    if (dir.empty()) {
      return;
    }
    if (std::find(inc_dirs.begin(), inc_dirs.end(), dir) == inc_dirs.end()) {
      inc_dirs.emplace_back(std::move(dir));
    }
  };

  for (const auto& f : file_list) {
    add_inc(fs::path(f).parent_path().string());
  }
  if (auto ware = find_ware_rtl_dir()) {
    add_inc(*ware);
  }
  for (const auto& dir : inc_dirs) {
    argv.push_back(strdup("-I"));
    argv.push_back(strdup(dir.c_str()));
  }

  // Raw slang driver args (e.g. `-F filelist.f`) passed through verbatim from
  // `lhd --reader slang -- <args>` (already split into `user_flags` above).
  for (const auto& f : user_flags) {
    if (f == "--ignore-assertions") {
      continue;  // LiveHD policy below, not a slang driver option
    }
    argv.push_back(strdup(f.c_str()));
  }

  // Timechecks on generated `mod`s are suppressed by default for slang input
  // (the direct reader predates the io/timing conventions),
  // overridable via --set compile.slang.timecheck=true.
  const bool keep_timecheck = var.has_label("timecheck") && var.get("timecheck") == "true";

  Slang_context::Options opts;
  if (var.has_label("liberty") && !var.get("liberty").empty()) {
    const auto memories = livehd::liberty::scan_memory_cells(std::string(var.get("liberty")));
    opts.liberty_declarations = livehd::liberty::memory_cell_declarations(memories);
    for (const auto& cell : memories) {
      opts.liberty_memories.insert(cell.name);
    }
  }
  const auto flag_true = [&](std::string_view name) { return var.has_label(name) && var.get(name) == "true"; };
  // Default-on flags: only an explicit false/0 turns them off.
  const auto flag_default_true = [&](std::string_view name) { return !var.has_label(name) || (var.get(name) != "false" && var.get(name) != "0"); };
  opts.liberty_macro_precedence = flag_default_true("liberty_macro_precedence");
  opts.liberty_allow_truncation = flag_true("liberty_allow_truncation");
  opts.liberty_cells = flag_default_true("liberty_cells");
  opts.blackbox_attribute = flag_true("blackbox_attribute");
  opts.flatten_state_arrays = flag_true("flatten_state_arrays");
  if (var.has_label("unconnected_input")) {
    const auto value = std::string(var.get("unconnected_input"));
    if (value == "zero") {
      opts.unconnected_input = '0';
    } else if (value == "one") {
      opts.unconnected_input = '1';
    } else if (!value.empty() && value != "x") {
      livehd::diag::err("inou.slang", "bad-unconnected-input", "io").msg("compile.slang.unconnected_input must be zero|one|x, got '{}'", value).fatal();
    }
  }
  if (var.has_label("liberty")) {
    opts.liberty_files = std::string(var.get("liberty"));
  }
  opts.keep_timecheck = keep_timecheck;
  // Only a USER-supplied --ignore-unknown-modules turns unknown modules into
  // blackbox sub-instances; the copy injected above (so slang itself never
  // hard-errors and the reader owns the diagnostic) does not.
  opts.blackbox_unknown = user_has("--ignore-unknown-modules");
  // Explicit opt-in for synthesis (yosys-slang spells it the same way): drop
  // every immediate and concurrent assertion/assume/cover instead of lowering
  // it or refusing a temporal SVA property. Never the default, because a
  // dropped assertion proves nothing in a verification flow.
  opts.ignore_assertions = user_has("--ignore-assertions");
  // Keep package-parameter references symbolic (`pkg.PARAM` + `pub comptime
  // const` package units) for provenance-preserving Pyrope emission.
  opts.preserve_param_provenance = var.has_label("preserve_param_provenance") && var.get("preserve_param_provenance") == "true";
  // Emit qualifying packed-struct ports as tuple/bundle ports (per-leaf dotted
  // io after SSA). Defaulted ON by the CLI for pyrope-emitting no-graphs
  // compiles, mirroring preserve_param_provenance.
  opts.struct_port_bundles = !var.has_label("struct_port_bundles") || var.get("struct_port_bundles") == "true";
  // flat_top_io: keep ONLY the top module's ports packed (Verilog-vs-Verilog
  // equivalence needs the emitted top interface to match the source module's).
  opts.flat_top_io = var.has_label("flat_top_io") && var.get("flat_top_io") == "true";
  opts.inout_as_driven = var.has_label("inout_as_driven") && var.get("inout_as_driven") == "true";
  opts.inout_pair = var.has_label("inout_pair") && var.get("inout_pair") == "true";
  if (var.has_label("unroll_limit")) {
    if (int v = atoi(std::string(var.get("unroll_limit")).c_str()); v > 0) {
      opts.unroll_limit = v;
    }
  }
  opts.roll_loops = var.has_label("roll_loops") && var.get("roll_loops") == "true";
  if (opts.roll_loops) {
    // Still opt-in while it earns mileage, but no longer known-broken: the
    // statement-ordering miscompile it used to hit was an SSA bug (a loop is a
    // rename barrier, so a name written before the loop kept its pre-loop
    // version across it) and is fixed in upass/ssa. A rolled nested loop with
    // break + continue + a shadowed counter now LEC-PROVES against a
    // hand-written reference, and rolled-vs-unrolled is structurally identical.
    livehd::diag::warn("inou.slang", "roll-loops-experimental", "unsupported")
        .msg("inou.slang: roll_loops hands canonical `for` loops to LNAST instead of unrolling them here (opt-in, still settling)")
        .hint("a non-canonical loop shape still unrolls in the reader; report any rolled-vs-unrolled difference")
        .emit();
  }

  // Run ONE slang Driver/Compilation over `argv` plus every positional source
  // file in `fnames`, lowering its lnasts into `var`. All files share a single
  // compilation so cross-file references resolve: packages defined in one file
  // are visible to importers, and a module instantiating another finds its
  // definition (the per-file isolated-compilation model could not — it reported
  // `unknown package`/`unknown module` for any multi-file design). `--top`
  // restricts elaboration to that design's hierarchy; `lower_instance` recurses
  // into each instantiated definition (deduped), so one compilation still emits
  // one Lnast per reachable module. An empty `fnames` means the sources come
  // from `slang_flags` alone (e.g. `-F filelist.f`).
  auto compile_unit = [&](const std::vector<std::string>& fnames) {
    Slang_context tree;
    tree.set_options(opts);

    std::vector<char*> argv_final{argv};
    std::vector<char*> owned;
    owned.reserve(fnames.size());
    for (const auto& fname : fnames) {
      char* ptr = strdup(fname.c_str());
      owned.emplace_back(ptr);
      argv_final.emplace_back(ptr);
    }
    argv_final.emplace_back(nullptr);

    const auto errors_before = livehd::diag::sink().count(livehd::diag::Severity::error);
    const int rc = slang_main(argv_final.size() - 1, argv_final.data(), tree);  // compile to lnasts
    // slang reports command-line / -F filelist failures (e.g. a missing source)
    // straight to stderr, not through the diag sink. Never let such a failure
    // continue as an empty design that exits 0.
    if (rc != 0 && livehd::diag::sink().count(livehd::diag::Severity::error) == errors_before) {
      livehd::diag::err("inou.slang", "slang-frontend-failed", "io")
          .msg("the slang front end failed ({}) before elaboration", rc == 1   ? "invalid command line or -F filelist"
                                                                     : rc == 2 ? "invalid options, or a missing or unreadable source file"
                                                                               : std::format("exit code {}", rc))
          .hint("slang's own message is on stderr above")
          .emit();
    }

    for (auto& ln : tree.pick_lnast()) {
      ln->set_skip_timecheck(!keep_timecheck);
      var.add(ln);
    }

    for (char* ptr : owned) {
      free(ptr);
    }
  };

  if (file_list.empty()) {
    if (!has_slang_flags) {
      livehd::diag::err("inou.slang", "no-input", "io").msg("inou.slang needs `files` or slang_flags supplying the sources (e.g. -F filelist.f)").fatal();
    }
    // One slang Driver/Compilation; sources come from slang_flags.
    compile_unit({});
  } else {
    // One slang Driver/Compilation over every source file. A multi-file design
    // (package + submodules + top) must share a single compilation so slang can
    // resolve cross-file packages and instantiations; the build system still
    // gets parallelism by running independent `lhd compile --reader slang`
    // invocations (one design each) concurrently.
    compile_unit(file_list);
  }

  for (char* ptr : argv) {
    if (ptr) {
      free(ptr);
    }
  }
}
