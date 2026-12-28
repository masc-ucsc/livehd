// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Simulation and source-level checking commands.

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <span>
#include <sstream>
#include <thread>

#include "absl/strings/str_join.h"
#include "cgen_verilog.hpp"
#include "diag.hpp"
#include "elaborated.hpp"
#include "elaborated_salt.hpp"
#include "file_utils.hpp"
#include "graph_library_singleton.hpp"
#include "job_manager.hpp"
#include "lhd_compile_cache.hpp"
#include "lhd_kernel_internal.hpp"
#include "lhd_sim_fuzz.hpp"
#include "lhd_sim_options.hpp"
#include "lnast_sim.hpp"
#include "option_text.hpp"
#include "pass.hpp"
#include "prp2lnast.hpp"
#include "prp_sim.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "run.hpp"
#include "sim_driver_error.hpp"
#include "source_path.hpp"
#include "tb_abi.hpp"
#include "upass_tolg.hpp"
#include "worker_pool.hpp"  // livehd::run_workers (big-stack workers)

namespace lhd {

// ---- sim --------------------------------------------------------------------

std::string shell_quote(const std::string& s);  // defined below (check section)

// The standalone runtime of the LLVM testbench flow: `lhd_simrt`, built beside `lhd` (a data dependency of it).
// A separate small executable on purpose: starting the compiler binary costs over a second on its own.
std::string simrt_path() {
  if (const char* env = std::getenv("LHD_SIMRT"); env != nullptr && ::access(env, X_OK) == 0) {
    return fs::absolute(env).string();
  }
  const std::string exe_dir = livehd::file_utils::get_exe_path();  // the directory holding lhd, symlinks resolved
  for (const auto& cand : {exe_dir + "/lhd_simrt", exe_dir + "/lhd.runfiles/_main/lhd/lhd_simrt", exe_dir + "/../lhd_simrt"}) {
    if (::access(cand.c_str(), X_OK) == 0) {
      return fs::absolute(cand).string();
    }
  }
  throw Lhd_error{"dependency", "lhd_simrt (the LLVM testbench runtime) not found next to lhd", "build //lhd:lhd_simrt or set LHD_SIMRT=/path/to/lhd_simrt"};
}

namespace {

uint32_t parse_u32(std::string_view key, const std::string& v, uint32_t lo, uint32_t hi) {
  uint32_t out = 0;
  const auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), out);
  if (error != std::errc{} || end != v.data() + v.size() || out < lo || out > hi) {
    throw Lhd_error{"usage", std::format("--set {} expects a whole number in [{}, {}], got '{}'", key, lo, hi, v), ""};
  }
  return out;
}

sim_fuzz::Config decode_fuzz(const Options& opts) {
  sim_fuzz::Config c;
  for (const auto& [k, v] : opts.sets) {
    if (k == "sim.fuzz.lambda") {
      c.lambda = v;
    } else if (k == "sim.fuzz.golden") {
      c.golden = v;
    } else if (k == "sim.fuzz.tokens") {
      c.tokens = parse_u32(k, v, 1, 1u << 20);
    } else if (k == "sim.fuzz.valid") {
      c.valid = parse_u32(k, v, 1, 100);
    } else if (k == "sim.fuzz.retry") {
      c.retry = parse_u32(k, v, 0, 99);
    } else if (k == "sim.fluid.jitter") {
      c.jitter = parse_u32(k, v, 0, 99);
    }
  }
  if (!c.golden.empty() && c.lambda.empty()) {
    throw Lhd_error{"usage", "--set sim.fuzz.golden needs --set sim.fuzz.lambda (the lambda under test)", ""};
  }
  uint64_t seed = 0;
  const auto [end, error] = std::from_chars(opts.seed.data(), opts.seed.data() + opts.seed.size(), seed);
  if (error == std::errc{} && end == opts.seed.data() + opts.seed.size()) {
    c.seed = seed;
  }
  return c;
}

Lhd_error to_lhd_error(const livehd::sim::Driver_error& error) {
  using Kind = livehd::sim::Driver_error_kind;
  const char* cls = "internal";
  switch (error.kind) {
    case Kind::usage       : cls = "usage"; break;
    case Kind::missing_file: cls = "missing_file"; break;
    case Kind::unsupported : cls = "unsupported"; break;
    case Kind::config      : cls = "config"; break;
    case Kind::internal    : cls = "internal"; break;
  }
  return {cls, error.message, error.hint};
}

std::vector<std::shared_ptr<Lnast>> select_elaborated_tests(const Eprp_var& design, std::span<const std::string> sources, const std::string& selector,
                                                            std::string& file) {
  std::map<fs::path, std::vector<std::shared_ptr<Lnast>>> by_source;
  for (const auto& unit : design.lnasts) {
    if (unit && unit->is_test() && !unit->test_name().empty()) {
      const auto span = unit->span_of_nearest(unit->get_root());
      if (!span.file.empty()) {
        by_source[fs::path(span.file).lexically_normal()].push_back(unit);
      }
    }
  }
  for (auto it = sources.rbegin(); it != sources.rend(); ++it) {
    const auto path = fs::path(livehd::srcloc::workspace_relative(*it)).lexically_normal();
    const auto found = by_source.find(path);
    if (found == by_source.end()) {
      continue;
    }
    file = *it;
    auto roots = std::move(found->second);
    if (!selector.empty()) {
      std::erase_if(roots, [&](const auto& unit) { return unit->test_name() != selector; });
    }
    if (!roots.empty()) {
      std::ranges::sort(roots, {}, [](const auto& unit) { return unit->span_of_nearest(unit->get_root()).start_byte; });
      return roots;
    }
    break;
  }
  throw Lhd_error{"usage", selector.empty() ? std::format("no test blocks found in {}", file) : std::format("no test named '{}' in {}", selector, file), ""};
}

// The CLI supplies compile results and decoded options to the DUT package.
std::vector<livehd::sim::Dut> setup_dut_kernels(Options& opts, Result& res, const Eprp_var& design, const std::string& dir,
                                                std::span<const std::shared_ptr<Lnast>> tests, std::span<const std::string> fuzz_roots,
                                                std::string_view test_selector) {
  const auto artifact_key = compile_cache_sim_artifact_key(opts, res, test_selector);
  if (auto cached = compile_cache_restore_sim_artifact(artifact_key, res, dir)) {
    res.outputs.push_back(dir);
    return std::move(*cached);
  }
  if (design.graphs.empty()) {
    throw Lhd_error{"config", "no synthesizable modules to emit as sim:", "the design produced no LGraphs (a pure-comptime program has no module IO)"};
  }

  livehd::lnast_llvm::Sim_request request;
  request.graphs = design.graphs;
  request.odir = dir;
  request.incremental = opts.incremental;
  request.dump_bitcode = opts.sim_dump_bitcode;
  request.prune_dead = !opts.sim_observe && !opts.sim_testbench_file.empty();

  std::vector<std::string> names;
  for (const auto& graph : request.graphs) {
    if (graph) {
      names.emplace_back(graph->get_name());
    }
  }
  if (!opts.top.empty() && opts.top != "-auto-top") {
    request.top = resolve_top_name(names, opts.top, "lhd.sim");
    if (request.top.empty()) {
      livehd::diag::warn("lhd.sim", "top-not-found", "name")
          .msg("top '{}' matches no module (or is ambiguous); the VCD will not be rooted at it", opts.top)
          .emit();
      request.top = opts.top;
    }
  }

  Eprp_var::Eprp_dict labels;
  merge_sets(opts, "compile.cgen", labels);
  for (const auto& [key, value] : opts.sets) {
    if (key == "compile.unknown_zero") {
      labels["unknown_zero"] = value;
    } else if (key == "pass.lg2lnast.passes") {
      request.passes = value;
    } else if (key == "sim.tune.region") {
      request.region = value;
    } else if (key == "sim.clock.random_bypass") {
      request.random_bypass = str_tools::parse_bool(value).value_or(false);
    }
  }
  for (auto& [key, value] : sim_tune_codegen_labels(opts, res)) {
    labels[key] = std::move(value);
  }
  if (labels["backend"] == "slop") {
    throw Lhd_error{"unsupported",
                    "`lhd sim` does not cover this run: sim.tune.backend=slop: the generated-C++ Slop simulator was "
                    "removed (the LLVM kernels are the only simulator)",
                    ""};
  }
  request.unknown_zero = str_tools::parse_bool(labels["unknown_zero"]).value_or(false);
  if (const auto it = labels.find("color_dirty"); it != labels.end() && it->second != "auto") {
    request.dirty = str_tools::parse_bool(it->second).value_or(false) ? "on" : "off";
  }

  if (!fuzz_roots.empty()) {
    for (const auto& root : fuzz_roots) {
      const auto module = livehd::sim::resolve_dut_module(names, root);
      if (module.empty()) {
        throw Lhd_error{"usage", std::format("sim.fuzz: no simulated lambda named '{}' (available: {})", root, join_csv(names)), ""};
      }
      request.duts.emplace_back(module);
    }
  } else if (!tests.empty()) {
    for (const auto& test : tests) {
      const auto bindings = livehd::sim::tb_llvm::test_dut_bindings(*test);
      if (!bindings) {
        const auto& error = bindings.error();
        livehd::diag::err("sim.tbgen", error.code, error.category).at(error.span).msg("{}", error.message).emit();
        throw Lhd_error{error.category == "unsupported" ? "unsupported" : "syntax", error.message, ""};
      }
      for (const auto& binding : *bindings) {
        const auto module = livehd::sim::resolve_dut_module(names, binding.artifact);
        if (module.empty()) {
          std::vector<std::string> available;
          for (const auto& name : names) {
            available.emplace_back(top_entity_of(name));
          }
          std::ranges::sort(available);
          available.erase(std::unique(available.begin(), available.end()), available.end());
          livehd::diag::err("sim.tbgen", "test-dut-not-found", "name")
              .at(test->span_of_nearest(binding.declaration))
              .msg("unknown DUT `{}` (simulated modules: {})", binding.artifact, join_csv(available))
              .fatal();
        }
        request.duts.emplace_back(module);
        request.observed_cells.insert(request.observed_cells.end(), binding.observed_fields.begin(), binding.observed_fields.end());
      }
    }
  }

  livehd::lnast_llvm::Sim_emitted emitted;
  {
    Phase_timer phase(res, "pass.lnast_sim");
    emitted = livehd::lnast_llvm::emit_sim(request);
  }
  if (!emitted.ok) {
    throw Lhd_error{"unsupported", std::format("`lhd sim` does not cover this run: {}", emitted.why), ""};
  }
  res.recipe_steps.emplace_back(std::format("pass.lnast_sim words:{} instructions:{} invalid_checks:{} collision_checks:{} assert_checks:{}", emitted.words,
                                            emitted.instructions, emitted.invalid_checks, emitted.collision_checks, emitted.assert_checks));
  std::vector<Eprp_var::Emitted_file> manifest;
  std::vector<std::string> emitted_files;
  for (const auto& dut : emitted.duts) {
    auto descriptor = dut.stem + ".dut.json";
    manifest.push_back({dut.stem, descriptor});
    emitted_files.push_back(std::move(descriptor));
    for (const auto& object : dut.objects) {
      manifest.push_back({object, object});
      emitted_files.push_back(object);
      if (opts.sim_dump_bitcode) {
        emitted_files.push_back(fs::path(object).replace_extension(".bc").string());
      }
    }
  }
  std::ranges::sort(manifest, {}, &Eprp_var::Emitted_file::name);
  write_emitted_manifest(dir, "sim", manifest);
  compile_cache_store_sim_artifact(artifact_key, res, dir, emitted_files);
  res.outputs.push_back(dir);
  std::ranges::sort(emitted.duts, {}, &livehd::sim::Dut::stem);
  return std::move(emitted.duts);
}

}  // namespace

void sim_command(Options& opts, Result& res) {
  res.command = "sim pyrope";
  if (opts.files.empty() && (!opts.sim_run_only || opts.list_tests)) {
    throw Lhd_error{"usage", "sim requires a .prp file", "e.g. `lhd sim foo.prp` or `lhd sim foo.prp test.name`"};
  }
  // Positional args: every `.prp` is a SOURCE — `lhd sim a.prp b.prp top.prp`
  // loads all three so the top's `import("a")`/`import("b")` resolve to the
  // co-loaded units (no relative path or `-I` needed). A lone non-`.prp` token is
  // the test selector. The LAST source is the primary, test-containing file;
  // any earlier sources are the units it imports.
  //
  // `ln:DIR` / `lg:DIR` positionals never reach here: the option parser routes
  // them to opts.in_dirs / opts.ins exactly as it does for `lhd compile`, and
  // gather_ir_inputs below hands them to the same compile_sources. So the DUT
  // may equally be a pre-elaborated ln: forest (`import("ln:Cpu")`) or a
  // pre-compiled lg: library (`import("lg:Cpu")`) beside the testbench.
  // Run-only execution can get the testbench filename from setup metadata.
  std::vector<std::string> sources;
  std::string test_sel;
  for (const auto& f : opts.files) {
    if (str_tools::ends_with(f, ".prp")) {
      sources.push_back(f);
    } else {
      test_sel = str_tools::canonical_escaped_path(f);  // `cnt`.`basic` selects cnt.basic
    }
  }
  if (sources.empty() && (!opts.sim_run_only || opts.list_tests)) {
    throw Lhd_error{"usage", "sim requires a .prp file", "e.g. `lhd sim foo.prp` or `lhd sim foo.prp test.name`"};
  }
  // The LAST source is the primary, test-containing file by convention — but
  // accept either order: when the last source holds no `test` block and an
  // earlier positional does, that one is the testbench
  // (`lhd sim tb.prp dut.prp` behaves the same as `lhd sim dut.prp tb.prp`).
  std::string file = sources.empty() ? std::string{} : sources.back();
  if (opts.list_tests && sources.size() > 1) {
    std::vector<prp_sim::Test_info> probe;
    std::string perr;
    // A non-zero return means the probe FAILED — but list_tests conflates two
    // failures under rc=1: a real read/parse error (the user's problem, must
    // surface) and "parsed fine, holds no `test` block" (the REORDER SIGNAL —
    // the last positional is the DUT, `lhd sim tb.prp dut.prp`). Telling them
    // apart by the message keeps genuine errors loud while making both
    // argument orders work; treating both as fatal made tb-first invocations
    // die with "no test blocks found in <dut>.prp" before the reorder scan
    // ever ran.
    const int rc = prp_sim::list_tests(file, "", probe, perr);
    const bool last_testless = rc != 0 && perr.rfind("no test blocks found", 0) == 0;
    if (rc != 0 && !last_testless) {
      throw Lhd_error{"usage", perr.empty() ? std::format("cannot read `{}`", file) : perr, ""};
    }
    if (probe.empty()) {
      for (auto it = std::next(sources.rbegin()); it != sources.rend(); ++it) {
        probe.clear();
        perr.clear();
        if (prp_sim::list_tests(*it, "", probe, perr) == 0 && !probe.empty()) {
          file = *it;
          break;
        }
      }
    }
  }
  const bool setup_only = opts.sim_setup_only;
  const bool run_only = opts.sim_run_only;
  const bool list_only = opts.list_tests;
  const bool pretty = opts.diag_fmt == Diag_fmt::pretty;
  if (setup_only && run_only) {
    throw Lhd_error{"usage", "--setup-only and --run-only are mutually exclusive", ""};
  }

  // ---- --list-tests: a pure parse of the source's `test` blocks -> the dotted
  // names + parameters. No DUT lowering / build, so tooling can enumerate the
  // tests cheaply (and even when the design does not compile). Output honors
  // --diag-fmt like every other command: JSON (machine-readable, the SAME shape
  // the built binary's `--list-tests` prints) by default when piped, or a
  // human-readable listing in pretty mode; `--diag-fmt` overrides the auto-pick.
  if (list_only) {
    std::vector<prp_sim::Test_info> tests;
    std::string err;
    if (prp_sim::list_tests(file, test_sel, tests, err) != 0) {
      res.status = "fail";
      res.error_class = "usage";
      res.error_message = err;
      res.exit_code = exit_code_for(res.error_class);
      return;
    }
    if (pretty) {
      std::print("{} test(s) in {}:\n", tests.size(), file);
      for (const auto& t : tests) {
        std::print("  {}", t.name);
        for (size_t i = 0; i < t.params.size(); ++i) {
          const auto& p = t.params[i];
          std::print("{}{}{}", i == 0 ? "(" : ", ", p.name, p.required ? std::string(": required") : std::format(" = {}", p.default_text));
        }
        if (!t.params.empty()) {
          std::print(")");
        }
        std::print("\n");
      }
    } else {
      std::print("{}\n", prp_sim::tests_to_json(file, tests));
    }
    std::fflush(stdout);
    return;  // status stays pass (a pure query — no output artifact)
  }

  // The sim build dir: --workdir if given (REUSED in place — generated files are
  // overwritten, nothing is deleted), else a fresh OS-temp dir. The temp dir is
  // OUTSIDE any workspace, so a later `bazel build //...` in the user's repo
  // never sweeps the nested BUILD package or follows its convenience symlinks.
  std::string simroot;
  if (!opts.workdir.empty()) {
    // Absolute, so the compile commands (and their up-to-date stamps) are the
    // same whether the build is started by the original command or by a replay
    // from inside the sim dir.
    std::error_code abs_ec;
    simroot = fs::absolute(opts.workdir, abs_ec).string();
    if (abs_ec) {
      simroot = opts.workdir;
    }
  } else {
    if (run_only) {
      throw Lhd_error{"usage", "--run-only needs --workdir pointing at a prior --setup-only build", ""};
    }
    auto tmpl = (fs::temp_directory_path() / "lhd_sim_XXXXXX").string();
    std::vector<char> buf(tmpl.c_str(), tmpl.c_str() + tmpl.size() + 1);
    if (::mkdtemp(buf.data()) == nullptr) {
      throw Lhd_error{"config", "could not create a temp dir for the sim build", "set $TMPDIR or pass --workdir"};
    }
    simroot = buf.data();
  }
  const std::string simdir = simroot + "/sim";

  // --run-only against a workdir that holds no prior --setup-only build has
  // nothing to run. Say so instead of proceeding into a confusing downstream
  // failure (a missing driver source reads as a codegen bug, not a stale or
  // mistyped --workdir).
  if (run_only && !fs::exists(simdir)) {
    throw Lhd_error{"missing_file", std::format("--run-only found no sim build in '{}'", simroot),
                    "run `lhd sim <tb.prp> --setup-only --workdir <dir>` first, or check --workdir points at that dir"};
  }

  // --set sim.vcd=true / --vcd-from / --vcd-on-fail: the VCD is not the simulator's business. The setup also writes a
  // trace object (`drv.tb.trace.o`) and, after the run, lhd replays it from the nearest checkpoint (`lhd_simrt
  // --vcd-out`), one `<workdir>/<test>.vcd` per test.
  bool eval_counts = false;
  bool compile_only = false;
  bool vcd_on = false;
  std::optional<bool> random_bypass;
  std::optional<std::string> optional_gates;
  std::string tune_profile = "auto";
  for (const auto& [k, v] : opts.sets) {
    if (k == "sim.compile_only") {
      compile_only = str_tools::parse_bool(v).value_or(false);
    } else if (k == "sim.eval_counts") {
      eval_counts = str_tools::parse_bool(v).value_or(false);
    } else if (k == "sim.clock.random_bypass") {
      random_bypass = str_tools::parse_bool(v).value_or(false);
    } else if (k == "compile.clock.optional_gates") {
      optional_gates = v;
    } else if (k == "sim.tune.profile") {
      tune_profile = v;
    } else if (k == "sim.dump_bitcode") {
      opts.sim_dump_bitcode = str_tools::parse_bool(v).value_or(false);
    } else if (k == "sim.vcd") {
      vcd_on = !(v == "false" || v == "0" || v == "off" || v.empty());
    }
  }
  // Randomization changes the kernel state layout. A run-only invocation
  // inherits setup unless it explicitly asks for an incompatible choice.
  if (run_only && (random_bypass || optional_gates)) {
    const auto saved = manifest_get(simdir, "optional_gates").value_or("\"off\"");
    const auto mode = saved == "\"random\"" ? "\"keep\"" : saved == "\"random_split\"" ? "\"split\"" : saved == "\"random_bits\"" ? "\"bits\"" : saved;
    const bool random = mode != saved;
    if ((random_bypass && *random_bypass != random) || (optional_gates && mode != std::format("\"{}\"", *optional_gates))) {
      throw Lhd_error{"usage", "--run-only cannot change the optional clock mode", "rerun setup with the requested clock options"};
    }
  }
  if (!run_only && random_bypass.value_or(false)) {
    if (!optional_gates) {
      opts.sets.emplace_back("compile.clock.optional_gates", "keep");
    } else if (*optional_gates != "keep" && *optional_gates != "split" && *optional_gates != "bits") {
      throw Lhd_error{"usage", "sim.clock.random_bypass needs the optional gate predicates",
                      "omit compile.clock.optional_gates or set it to keep, split or bits"};
    }
  }
  // Incremental PGO: sim.tune.profile=on applies only when there is a place to keep the profile (--workdir; a temp
  // sim dir is discarded). Then the first run with no kernel profile in simdir collects eval_kernels.txt, and later
  // runs consume it (hot-first JIT layout and branch weights). Otherwise (off/auto, or no --workdir) the profile is
  // neither collected nor consumed, even if a stale eval_kernels.txt sits in the workdir.
  const bool profile_use = !opts.workdir.empty() && (tune_profile == "on" || tune_profile == "true" || tune_profile == "1");
  bool profile_collect = false;
  if (!run_only && !eval_counts && profile_use) {
    std::error_code pec;
    if (!fs::exists(fs::path(simdir) / "eval_kernels.txt", pec)) {
      eval_counts = true;
      profile_collect = true;
    }
  }
  if (run_only && opts.sim_dump_bitcode) {
    throw Lhd_error{"usage", "sim.dump_bitcode requires simulator setup", "use --setup-only to write LLVM bitcode"};
  }
  // lhd_sim_fuzz.hpp: --set sim.fluid.jitter gives every fflop-lowered fluid stage a random hold
  // The frontend generates the jitter. Fuzzing builds the kernels first, then
  // elaborates the generated harness against the resulting DUT descriptors.
  const auto fuzz = decode_fuzz(opts);
  if (!run_only) {
    Prp2lnast::set_sim_fluid_jitter({fuzz.jitter, fuzz.seed});
    uPass_tolg::set_sim_protocol_checks(true);  // 06d "Protocol checks": stateful sim-only checks
  }
  if (!fuzz.lambda.empty()) {
    if (!test_sel.empty()) {
      throw Lhd_error{"usage", std::format("--set sim.fuzz.lambda runs only its generated harness; drop the test selector '{}'", test_sel), ""};
    }
    file = sim_fuzz::harness_path(simroot, fuzz);
  }
  if (run_only && eval_counts) {
    const auto manifest = livehd::file_utils::read_file(simdir + "/" + std::string(prp_tb::kManifest));
    if (!manifest || manifest->find("\"eval_word\"") == std::string::npos) {
      throw Lhd_error{"usage", "sim.eval_counts requires simulator setup", "rerun --setup-only with --set sim.eval_counts=true"};
    }
  }
  if (opts.sim_vcd_from >= 0 || opts.sim_vcd_on_fail) {
    vcd_on = true;
  }
  opts.sim_observe = vcd_on || !opts.sim_probe.empty() || !opts.sim_break_when.empty() || !opts.sim_query.empty();
  const std::string vcd_dir = vcd_on ? fs::absolute(simroot).string() : std::string{};

  // --set sim.checkpoint* : periodic native checkpoints of the DUT state and the testbench frame under
  // <simroot>/ckpt/<test>/c<cycle>/ (state.bin, frame.bin, meta.json). Default ON; a short run (< the min-secs floor)
  // writes none. The runtime owns the fork cadence and the prune.
  bool ckpt_on = true;
  bool init_zero = false;
  std::string warn_undefined, stop_after_fail;
  bool unknown_zero = false;
  std::string ckpt_min_secs, ckpt_max, ckpt_max_overhead, ckpt_every;
  for (const auto& [k, v] : opts.sets) {
    if (k == "sim.checkpoint") {
      ckpt_on = str_tools::parse_bool(v).value_or(false);
    } else if (k == "sim.checkpoint_min_secs") {
      ckpt_min_secs = v;
    } else if (k == "sim.checkpoint_max") {
      ckpt_max = v;
    } else if (k == "sim.checkpoint_max_overhead") {
      ckpt_max_overhead = v;
    } else if (k == "sim.checkpoint_every") {
      ckpt_every = v;
    } else if (k == "sim.init_zero") {
      init_zero = str_tools::parse_bool(v).value_or(false);
    } else if (k == "sim.warn_undefined") {
      warn_undefined = str_tools::parse_bool(v).value_or(false) ? "true" : "false";
    } else if (k == "sim.stop_after_fail") {
      stop_after_fail = v;
    } else if (k == "compile.unknown_zero") {
      unknown_zero = str_tools::parse_bool(v).value_or(false);  // the testbench's `?` literals too (the DUT side gets the same flag)
    }
  }
  const std::string ckpt_dir = ckpt_on ? (fs::absolute(simroot).string() + "/ckpt") : std::string{};

  // Debug-flag sanity: catch contradictory combinations up front instead of silently producing a degenerate run.
  if (opts.sim_vcd_to >= 0 && opts.sim_vcd_from < 0) {
    throw Lhd_error{"usage", "--vcd-to needs --vcd-from (the window start)", "e.g. --vcd-from 100 --vcd-to 140"};
  }
  if (opts.sim_vcd_from >= 0 && opts.sim_vcd_to >= 0 && opts.sim_vcd_from > opts.sim_vcd_to) {
    throw Lhd_error{"usage", std::format("--vcd-from {} is after --vcd-to {}", opts.sim_vcd_from, opts.sim_vcd_to), ""};
  }
  if ((opts.sim_probe_from >= 0 || opts.sim_probe_to >= 0) && opts.sim_probe.empty()) {
    throw Lhd_error{"usage", "--probe-from and --probe-to require --probe", ""};
  }
  if (opts.sim_probe_to >= 0 && opts.sim_probe_from > opts.sim_probe_to) {
    throw Lhd_error{"usage", "--probe-from is after --probe-to", ""};
  }
  if (ckpt_dir.empty() && opts.sim_restart_cycle >= 0) {
    throw Lhd_error{"usage", "--restart-cycle needs checkpoints — do not combine it with --set sim.checkpoint=false",
                    "run once with checkpointing on to create them, then --restart-cycle"};
  }
  if (!opts.sim_restart_from.empty()) {
    if (opts.sim_restart_cycle >= 0 || eval_counts) {
      throw Lhd_error{"usage", std::format("--restart-from cannot be combined with {}", eval_counts ? "evaluation counts" : "--restart-cycle"), ""};
    }
    if (!fs::is_directory(opts.sim_restart_from)) {
      throw Lhd_error{"missing_file", std::format("--restart-from directory '{}' does not exist", opts.sim_restart_from),
                      "pass the --workdir of an earlier run of the same test"};
    }
  }

  size_t test_count = 0;

  // A failed setup must not leave a runnable simulator behind: in a reused --workdir, --run-only would otherwise run
  // the PREVIOUS setup's testbench object and report PASS for sources that no longer compile. A failing setup deletes
  // the old object and records its error in kSetupFailed, so --run-only can report the real setup error.
  static constexpr std::string_view kSetupFailed = "setup_failed.txt";
  const std::string setup_failed = std::format("{}/{}", simdir, kSetupFailed);
  struct Setup_outcome {
    const std::string& marker;
    const Result& res;
    const int uncaught = std::uncaught_exceptions();
    std::string thrown_cls;  // an exception the setup threw (it never reaches res here)
    std::string thrown_msg;
    ~Setup_outcome() {
      std::error_code ec;
      if (res.status == "pass" && std::uncaught_exceptions() == uncaught) {
        fs::remove(marker, ec);
        return;
      }
      const auto dir = fs::path(marker).parent_path();
      fs::remove(dir / prp_tb::kObject, ec);
      fs::remove(dir / prp_tb::kTraceObject, ec);
      fs::remove(dir / prp_tb::kManifest, ec);
      std::ofstream out(marker, std::ios::trunc);
      const bool from_res = res.status != "pass";
      const auto cls = from_res ? res.error_class : thrown_cls;
      const auto msg = from_res ? res.error_message : thrown_msg;
      out << (cls.empty() ? "internal" : cls) << '\n' << (msg.empty() ? std::string{"the setup did not complete (see its diagnostics)"} : msg) << '\n';
    }
  };

  // ---- setup: the DUT as native kernels (pass.lnast_sim), the testbench as one object (prp_tb)
  std::optional<Setup_outcome> setup_outcome;
  if (!run_only) {
    ensure_dir(simdir);
    setup_outcome.emplace(setup_failed, res);
    opts.language = "pyrope";
    opts.files = sources;  // compile ALL positional sources (imports resolve across them)
    // `sim` is DYNAMIC verification: each `test` block's asserts are checked by running it, not formally. Skip
    // pass.formal — a `test` lowers to a never-instantiated comb whose runtime parameters become free inputs, so a
    // concrete-valued assert (`assert(acc == 22)`) would otherwise be "refuted" over those free inputs even though the
    // bound run satisfies it.
    opts.sets.emplace_back("compile.formal.mode", "none");
    opts.sim_elaborate_tests = true;
    std::vector<std::string> fuzz_roots;
    if (!fuzz.lambda.empty()) {
      fuzz_roots.push_back(fuzz.lambda);
      if (!fuzz.golden.empty()) {
        fuzz_roots.push_back(fuzz.golden);
      }
    }
    std::vector<std::shared_ptr<Lnast>> elaborated_tests;
    std::vector<std::shared_ptr<Lnast>> port_design;
    std::vector<livehd::sim::Dut> duts;
    try {
      auto ir = gather_ir_inputs(opts, "sim");
      std::optional<std::vector<livehd::sim::Dut>> cached_duts;
      const auto reuse_duts = [&] {
        if (!opts.emits.empty() || !opts.emit_dirs.empty() || !opts.dumps.empty()) {
          return false;
        }
        const auto key = compile_cache_sim_artifact_key(opts, res, test_sel);
        cached_duts = compile_cache_restore_sim_artifact(key, res, simdir);
        return cached_duts.has_value();
      };
      const auto design = compile_sources(opts, res, ir, /*need_design=*/true, reuse_duts);
      if (res.status == "pass") {
        if (fuzz_roots.empty()) {
          elaborated_tests = select_elaborated_tests(design, sources, test_sel, file);
          port_design = design.lnasts;
        }
        opts.sim_testbench_file = file;
        if (cached_duts) {
          duts = std::move(*cached_duts);
          res.outputs.push_back(simdir);
        } else {
          duts = setup_dut_kernels(opts, res, design, simdir, elaborated_tests, fuzz_roots, test_sel);
        }
        if (!fuzz.lambda.empty()) {
          try {
            sim_fuzz::write_harness(file, duts, fuzz, sources);
          } catch (const livehd::sim::Driver_error& e) {
            throw to_lhd_error(e);
          }
          Eprp_var harness;
          run_step("inou.prp", harness,
                   {
                       {"files", file}
          },
                   opts, res);
          run_step("pass.upass", harness,
                   {
                       {                "toln", "true"},
                       {"elaborate_test_ticks", "true"}
          },
                   opts, res);
          const std::array generated{file};
          elaborated_tests = select_elaborated_tests(harness, generated, test_sel, file);
        }
      }
    } catch (const Lhd_error& e) {
      setup_outcome->thrown_cls = e.cls;
      setup_outcome->thrown_msg = e.msg;
      throw;
    } catch (const std::exception& e) {
      const auto classified = classify_engine_failure(e.what());  // what lhd_main reports for it
      setup_outcome->thrown_cls = classified.cls;
      setup_outcome->thrown_msg = classified.msg;
      throw;
    }
    if (res.status != "pass") {
      return;
    }
    {
      Phase_timer tbgen(res, "sim.tbgen");
      namespace tb = livehd::sim::tb_llvm;
      const auto result = tb::emit_elaborated({.roots = elaborated_tests,
                                               .duts = duts,
                                               .directory = simdir,
                                               .cache_salt = opts.incremental ? std::optional{tb::kSourceSalt} : std::nullopt,
                                               .dump_bitcode = opts.sim_dump_bitcode,
                                               .emit_trace = opts.sim_observe,
                                               .eval_counts = eval_counts,
                                               .use_profile = profile_use,
                                               .source_file = file,
                                               .design = port_design});
      if (!result) {
        const auto& error = result.error();
        livehd::diag::err("sim.tbgen", error.code, error.category).at(error.span).msg("{}", error.message).emit();
        res.status = "fail";
        res.error_class = error.category == "type" ? "syntax" : "unsupported";
        res.error_message = error.message;
        res.exit_code = exit_code_for(res.error_class);
        return;
      }
    }
    test_count = elaborated_tests.size();
    record_invocation(opts, "sim", simroot, simdir);
    const auto random_mode = optional_gates == "bits" ? "random_bits" : optional_gates == "split" ? "random_split" : "random";
    manifest_put(simdir, "optional_gates", std::format("\"{}\"", random_bypass.value_or(false) ? random_mode : optional_gates.value_or("off")));
    res.recipe_steps.push_back(std::format("sim setup: {} test(s) in {}", test_count, simdir));
    setup_outcome.reset();  // the setup passed: clear the marker now, before any test outcome
  }

  if (setup_only) {
    res.outputs.push_back(simdir);
    if (pretty) {
      std::print("  sim setup complete: {} test(s) generated in {}\n", test_count, simdir);
      std::print("  run with: lhd sim {} --run-only --workdir {}\n", file, simroot);
      std::fflush(stdout);
    }
    return;  // status stays pass
  }
  if (run_only && fs::exists(setup_failed)) {
    std::ifstream fin(setup_failed);
    std::string klass;
    std::getline(fin, klass);
    std::string msg{std::istreambuf_iterator<char>(fin), std::istreambuf_iterator<char>()};
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) {
      msg.pop_back();
    }
    res.status = "fail";
    res.error_class = klass.empty() ? "internal" : klass;
    res.error_message = std::format("the last --setup-only in {} failed: {}", simroot, msg);
    res.error_hint = "fix that error and rerun --setup-only; --run-only never runs a simulator older than the sources";
    res.exit_code = exit_code_for(res.error_class);
    return;
  }
  if (compile_only) {
    return;  // nothing is built any more: the setup is the whole compile
  }

  livehd::sim::Run_request request;
  request.runtime = simrt_path();
  request.file = file;
  request.simdir = simdir;
  request.workdir = simroot;
  request.test = test_sel;
  request.seed = opts.seed_explicit ? opts.seed : std::string{};
  request.plusargs = opts.sim_plusargs;
  request.init_zero = init_zero;
  request.unknown_zero = unknown_zero;
  request.use_profile = profile_use;
  request.pretty = pretty;
  request.warn_undefined = warn_undefined;
  request.stop_after_fail = stop_after_fail;
  request.ckpt_dir = ckpt_dir;
  request.ckpt_min_secs = ckpt_min_secs;
  request.ckpt_max = ckpt_max;
  request.ckpt_max_overhead = ckpt_max_overhead;
  request.ckpt_every = ckpt_every;
  request.restart_cycle = opts.sim_restart_cycle;
  if (!opts.sim_restart_from.empty()) {
    request.restart_from = (fs::absolute(opts.sim_restart_from) / "ckpt").lexically_normal().string();
  }
  request.list_signals = opts.sim_list_signals;
  request.probe = opts.sim_probe;
  request.probe_from = opts.sim_probe_from;
  request.probe_to = opts.sim_probe_to;
  request.break_when = opts.sim_break_when;
  request.query = opts.sim_query;
  request.vcd_dir = vcd_dir;
  request.vcd_on = vcd_on;
  request.vcd_on_fail = opts.sim_vcd_on_fail;
  request.vcd_from = opts.sim_vcd_from;
  request.vcd_to = opts.sim_vcd_to;
  request.vcd_fail_window = opts.sim_vcd_fail_window;
  request.jobs = livehd::Job_manager::global().ceiling();
  try {
    auto result = livehd::sim::run(request, [&res](std::string_view name, const std::function<void()>& task) {
      Phase_timer phase(res, name);
      task();
    });
    res.sim_tests_json = std::move(result.tests_json);
    res.sim_debug_json = std::move(result.debug_json);
    res.sim_query_json = std::move(result.query_json);
    for (auto& verdict : result.verdicts) {
      res.recipe_steps.push_back(std::move(verdict));
    }
    if (result.image_used) {
      res.outputs.push_back(simdir);
    }
    if (pretty) {
      std::istringstream text(std::move(result.output));
      std::string line;
      while (std::getline(text, line)) {
        std::print("    {}\n", line);
      }
      std::fflush(stdout);
    }
    if (result.status != livehd::sim::Run_status::passed) {
      res.status = "fail";
      res.error_class = result.status == livehd::sim::Run_status::usage_error ? "usage" : "assert";
      res.error_message = std::move(result.message);
      res.exit_code = exit_code_for(res.error_class);
    }
  } catch (const livehd::sim::Driver_error& e) {
    throw to_lhd_error(e);
  }
  if (profile_collect) {
    // The runtime writes eval_kernels.txt only when some kernel was profiled. Leave an empty marker otherwise, so the
    // next run does not collect again (the readers ignore an empty profile).
    std::error_code pec;
    const auto prof = fs::path(simdir) / "eval_kernels.txt";
    if (!fs::exists(prof, pec)) {
      std::ofstream{prof};
    }
  }
}

// ---- check ------------------------------------------------------------------

std::string shell_quote(const std::string& s) { return str_tools::shell_quote(s); }

std::string locate_lgcheck() {
  if (const char* env = std::getenv("LHD_LGCHECK"); env != nullptr && ::access(env, X_OK) == 0) {
    return fs::absolute(env).string();
  }
  if (const auto dir = find_header_in_runfiles("inou/yosys/lgcheck"); !dir.empty()) {
    const auto cand = dir + "/lgcheck";
    if (::access(cand.c_str(), X_OK) == 0) {
      return fs::absolute(cand).string();
    }
  }
  auto exe_dir = livehd::file_utils::get_exe_path();
  for (const auto& cand : {std::string{"./inou/yosys/lgcheck"}, std::string{"inou/yosys/lgcheck"}, exe_dir + "/../inou/yosys/lgcheck",
                           exe_dir + "/lhd.runfiles/_main/inou/yosys/lgcheck", exe_dir + "/lhd.runfiles/livehd/inou/yosys/lgcheck"}) {
    if (::access(cand.c_str(), X_OK) == 0) {
      return fs::absolute(cand).string();
    }
  }
  throw Lhd_error{"dependency", "lgcheck (inou/yosys/lgcheck) not found", "run from the LiveHD repo root or set LHD_LGCHECK=/path/to/lgcheck"};
}

// The yosys binary lgcheck shells out to. lgcheck's own fallbacks are
// cwd-relative, so pass an absolute path explicitly (lhd runs lgcheck from
// the scratch workdir to keep its trace*/log droppings out of the caller's
// cwd). Empty result -> let lgcheck try `which yosys`.
std::string locate_lgcheck_yosys() {
  if (const char* env = std::getenv("LHD_YOSYS"); env != nullptr && ::access(env, X_OK) == 0) {
    return fs::absolute(env).string();
  }
  if (const auto dir = find_header_in_runfiles("inou/yosys/yosys2"); !dir.empty()) {
    const auto cand = dir + "/yosys2";
    if (::access(cand.c_str(), X_OK) == 0) {
      return fs::absolute(cand).string();
    }
  }
  auto exe_dir = livehd::file_utils::get_exe_path();
  for (const auto& cand : {std::string{"bazel-bin/inou/yosys/yosys2"}, exe_dir + "/../inou/yosys/yosys2", exe_dir + "/lhd.runfiles/_main/inou/yosys/yosys2",
                           exe_dir + "/lhd.runfiles/livehd/inou/yosys/yosys2"}) {
    if (::access(cand.c_str(), X_OK) == 0) {
      return fs::absolute(cand).string();
    }
  }
  return "";
}

// Load one --impl/--ref side into `var.graphs` (no cgen). Defined below; both
// lec backends share it.
void load_side_graphs(Options& opts, Result& res, const std::string& kind, const std::string& path, std::string_view side, Eprp_var& var);

// Return a verilog file for an --impl/--ref side (the lgyosys/lgcheck backend):
// a verilog side passes straight through (lgcheck reads Verilog directly);
// every other kind is loaded to graphs (load_side_graphs) and re-emitted with
// cgen into the scratch workdir.
std::string materialize_verilog(Options& opts, Result& res, const std::string& kind, const std::string& path, std::string_view side) {
  // Concatenating with `ofs << ifs.rdbuf()` is wrong twice: inserting an EMPTY
  // streambuf sets failbit and silently drops every later module written to the
  // same stream, and a source without a trailing newline glues its `endmodule`
  // onto the next `module`.  Read, then append with a guaranteed separator.
  auto append_file = [](std::ofstream& ofs, const std::string& p) {
    std::ifstream ifs(p);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const auto text = oss.str();
    if (text.empty()) {
      return;
    }
    ofs << text;
    if (text.back() != '\n') {
      ofs << '\n';
    }
  };

  auto out = std::format("{}/check_{}.v", workdir(opts), side);
  if (kind == "verilog") {
    res.inputs.push_back(path);
    check_inputs_exist({path});
    if (opts.libs.empty()) {
      return path;
    }
    std::ofstream ofs(out);
    append_file(ofs, path);
  } else {
    Eprp_var var;
    load_side_graphs(opts, res, kind, path, side, var);  // lg/pyrope/ln -> graphs (throws if empty)
    auto scratch = std::format("{}/check_{}", workdir(opts), side);
    const auto& side_top = side == "ref" ? opts.ref_top : opts.impl_top;
    const auto files = cgen_into(opts, res, var, scratch, false, side_top.empty() ? opts.top : side_top);
    std::ofstream ofs(out);
    for (const auto& file : files) {
      append_file(ofs, std::format("{}/{}", scratch, file.relative_path));
    }
  }

  // The in-process solvers resolve mapped cells directly from --lib LGraphs.
  // lgcheck consumes Verilog, so materialize those same model definitions into
  // both sides.  Without this, every standard cell is an undefined module and
  // the Yosys backend reports SETUP FAILED before it can compare behavior.
  // (Both sides produce the SAME model text, so this repeats one load+cgen per
  // run; caching it must NOT go through the reusable --workdir, where a stale
  // file from an earlier run with a different --lib would silently win.)
  auto lib_opts = library_model_opts(opts);  // the model library is not a proof side
  for (size_t i = 0; i < opts.libs.size(); ++i) {
    const auto& lp = opts.libs[i];
    if (lp.kind != "lg") {
      throw Lhd_error{"usage", std::format("lec --lib expects lg:DIR, got '{}:'", lp.kind), ""};
    }
    Eprp_var lib_var;
    auto lib_side = std::format("{}_lib{}", side, i);
    load_side_graphs(lib_opts, res, lp.kind, lp.path, lib_side, lib_var);
    auto scratch = std::format("{}/check_{}", workdir(opts), lib_side);
    const auto files = cgen_into(lib_opts, res, lib_var, scratch);
    std::ofstream ofs(out, std::ios::app);
    for (const auto& file : files) {
      append_file(ofs, std::format("{}/{}", scratch, file.relative_path));
    }
  }
  return out;
}

}  // namespace lhd
