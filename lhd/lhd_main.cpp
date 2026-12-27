// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "pass/place/place.hpp"
//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// lhd — the stateless, hermetic LiveHD CLI kernel.
// See lhd.hpp and the LiveHD docs.

#include <spawn.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <new>

#include "bench.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "file_utils.hpp"
#include "host_mem.hpp"
#include "iassert.hpp"
#include "job_manager.hpp"
#include "lhd.hpp"
#include "lhd_pyrope.hpp"
#include "pass/place/chunk_jobs.hpp"
#include "pass/place/gui/gui_ipc.hpp"
#include "pass/route/route.hpp"
#include "process_group.hpp"
#include "rules_cc/cc/runfiles/runfiles.h"

namespace {

void mark_failed(lhd::Result& res, const lhd::Lhd_error& e) {
  res.status = "fail";
  res.exit_code = lhd::exit_code_for(e.cls);
  res.error_class = e.cls;
  res.error_message = e.msg;
  res.error_hint = e.hint;
}

// Declared first in the engine's try block, so its destructor runs when the work is over and BEFORE any handler: the
// handlers and the report below allocate, which the memory backstop that stopped the run would deny again.
struct Report_reserve {
  Report_reserve() = default;
  Report_reserve(const Report_reserve&) = delete;
  Report_reserve& operator=(const Report_reserve&) = delete;
  ~Report_reserve() { livehd::cost::grant_report_reserve(); }
};

// `lhd --bench` (core/bench.hpp): the recorder's lifetime, an RAII guard covering every main() exit path. The
// process the user started owns the trace; it names a directory in LHD_BENCH_CHILDREN, and every lhd process below
// it (route, placement and chunk workers) records into that directory for the owner to merge.
struct Bench_guard {
  bool active = false, owner = false, quiet = false;
  livehd::bench::Scope run;  // the whole process, the root of its phases

  void start_owner(const livehd::bench::Config& config, bool quiet_mode) {
    std::string children_dir;
    active = livehd::bench::start(config, &children_dir);
    owner = active;
    quiet = quiet_mode;
    if (active) {
      if (!children_dir.empty()) {
        ::setenv("LHD_BENCH_CHILDREN", children_dir.c_str(), 1);
      }
      run.begin_phase(config.process);
    } else if (!quiet) {
      std::fprintf(stderr, "lhd: --bench: cannot write %s; nothing is recorded\n", config.path.c_str());
    }
  }

  livehd::bench::Report finish(unsigned jobs = 0) {
    if (!active) {
      return {};
    }
    active = false;
    run.end();
    auto report = livehd::bench::finish(jobs);
    if (owner && !quiet && !report.trace.empty()) {
      std::fprintf(stderr, "%s  trace: %s (open in https://ui.perfetto.dev)\n", report.table.c_str(), report.trace.c_str());
    }
    return report;
  }
  ~Bench_guard() { (void)finish(); }
};

// External front ends recurse over the SOURCE expression nest on the main
// thread (slang's constant evaluator: one frame chain per `((x << 1) | y)`
// level). Their depth follows the design, not LiveHD's own code, so do not let
// a default 8 MiB soft limit decide which designs compile. Linux grows the main
// stack on demand up to the CURRENT soft limit, so raising it here takes effect
// for this process; the hard limit is never exceeded.
void raise_main_stack_limit() {
#ifdef __linux__
  constexpr rlim_t kWanted = rlim_t{256} * 1024 * 1024;
  rlimit rl{};
  if (::getrlimit(RLIMIT_STACK, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur >= kWanted) {
    return;
  }
  rl.rlim_cur = rl.rlim_max == RLIM_INFINITY ? kWanted : std::min(kWanted, rl.rlim_max);
  (void)::setrlimit(RLIMIT_STACK, &rl);
#endif
}

std::filesystem::path executable_path(const char* argv0) {
  std::error_code ec;
  auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? std::filesystem::path(livehd::file_utils::get_exe_path()) / std::filesystem::path(argv0).filename() : exe;
}

}  // namespace

int main(int argc, char** argv) {
  raise_main_stack_limit();
  // The launcher supplies the role first, before the role-specific arguments. Consume it here so
  // neither the role nor the private arguments enter option files, cache keys or recorded invocations.
  std::string_view role = "main";
  constexpr std::string_view role_key = "lhd.role=";
  if (argc >= 3 && std::string_view(argv[1]) == "--set" && std::string_view(argv[2]).starts_with(role_key)) {
    role = std::string_view(argv[2]).substr(role_key.size());
    argv[2] = argv[0];
    argv += 2;
    argc -= 2;
  }
  const bool worker = role != "main";
  if (!worker) {
    if (const char* root = livehd::debug::env<"LHD_SOURCE_ROOT">()) {
      std::error_code ec;
      if (!*root || !std::filesystem::is_regular_file(std::filesystem::path(root) / "tech/rtl/add_csa.v", ec)) {
        std::fprintf(stderr, "lhd: error: LHD_SOURCE_ROOT='%s' must point to a LiveHD checkout containing tech/rtl/add_csa.v\n", root);
        return lhd::exit_code_for("config");
      }
    }
  }
  Bench_guard bench_guard;
  std::error_code bench_dir_error;
  if (const char* dir = livehd::debug::env<"LHD_BENCH_CHILDREN">(); dir != nullptr && std::filesystem::is_directory(dir, bench_dir_error)) {
    livehd::bench::Config config;
    config.children_dir = dir;
    config.fragment = true;
    config.process = worker ? "lhd " + std::string(role) : argc >= 2 ? std::string("lhd ") + argv[1] : std::string("lhd");
    bench_guard.active = livehd::bench::start(config);
    bench_guard.run.begin_phase(config.process);
  }
  // `lhd @FILE ...`: options read from a file, expanded before anything looks at argv (lhd.hpp,
  // expand_option_files). The internal worker modes take the arguments their parent already expanded.
  std::vector<std::string> expanded_args;
  std::vector<char*> expanded_argv;
  if (!worker && std::any_of(argv + 1, argv + argc, [](const char* arg) { return arg[0] == '@' && arg[1] != '\0'; })) {
    try {
      expanded_args = lhd::expand_option_files(std::vector<std::string>(argv, argv + argc));
    } catch (const lhd::Lhd_error& e) {
      lhd::Options opts;
      lhd::Result res;
      res.command = "usage";
      res.n_errors = 1;
      mark_failed(res, e);
      lhd::write_result(opts, res);
      return res.exit_code;
    }
    for (auto& arg : expanded_args) {
      expanded_argv.push_back(arg.data());
    }
    expanded_argv.push_back(nullptr);
    argc = static_cast<int>(expanded_args.size());
    argv = expanded_argv.data();
  }
  // `lhd step STEP --workdir W [--set k=v]...` is `lhd synth --only STEP --workdir W ...`: with no sources, the workdir's
  // recorded invocation supplies the run's arguments.
  std::vector<char*> step_argv;
  const std::string_view command = !worker && argc >= 2 ? argv[1] : "";
  if (command == "step") {
    if (argc < 3 || std::string_view(argv[2]).starts_with("-")) {
      std::fprintf(stderr,
                   "usage: lhd step STEP --workdir W [--set k=v]...   (= lhd synth --only STEP --workdir W; "
                   "`lhd synth --workdir W --list-steps` lists the steps)\n");
      return 2;
    }
    static char synth_word[] = "synth", only_word[] = "--only";
    step_argv = {argv[0], synth_word, only_word, argv[2]};
    step_argv.insert(step_argv.end(), argv + 3, argv + argc);
    argc = static_cast<int>(step_argv.size());
    step_argv.push_back(nullptr);
    argv = step_argv.data();
  }
  if (role == "route_worker") {
    // A route worker belongs to its coordinator: it stops when the coordinator goes away, also when that is killed.
#ifdef __linux__
    const pid_t coordinator = ::getppid();
    ::prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (::getppid() != coordinator) {
      return 1;
    }
#endif
    (void)livehd::cost::install_memory_backstop();
    livehd::cost::start_memory_watchdog();
    return livehd::routing::worker(argc, argv);
  }
  const bool clock_fallback = argc >= 3 && std::string_view(argv[2]) == "clock-fallback";
  if (argc >= 3 && command == "synth" && (clock_fallback || std::string_view(argv[2]) == "chunk")
      && !(argc > 3 && (std::string_view(argv[3]) == "--help" || std::string_view(argv[3]) == "-h" || std::string_view(argv[3]).starts_with("--diag-fmt")))) {
    using rules_cc::cc::runfiles::Runfiles;
    std::string error;
    auto exe = executable_path(argv[0]);
    std::unique_ptr<Runfiles> files(Runfiles::Create(exe.string(), BAZEL_CURRENT_REPOSITORY, &error));
    if (!files) {
      std::fprintf(stderr, "lhd synth %s: %s\n", argv[2], error.c_str());
      return 1;
    }
    if (clock_fallback) {
      auto script = files->Rlocation("_main/lhd/clock_fallback.py");
      auto binary = exe.string();
      std::vector<char*> args{const_cast<char*>("python3"), script.data(), binary.data()};
      args.insert(args.end(), argv + 3, argv + argc + 1);
      execvp(args[0], args.data());
      std::perror("lhd synth clock-fallback: python3");
      return 1;
    }
    auto script = files->Rlocation("_main/lhd/chunk_flow.py");
    auto page = files->Rlocation("_main/lhd/chunk_gui.html");
    auto binary = exe.string();
    std::vector<char*> args{const_cast<char*>("python3"), script.data(), binary.data(), page.data()};
    // `--bench` is this process's: the driver and the lhd runs it starts never see it. With it, this process stays
    // as the owner of the trace and waits for the driver, whose lhd runs record into the children directory.
    char help[] = "help";
    std::vector<char*> bench_args{argv[0], help};
    bool raw = false;
    for (int i = 3; i < argc; ++i) {
      const std::string_view arg(argv[i]);
      raw = raw || arg == "--";
      if (!raw && (arg == "--bench" || arg.starts_with("--bench=") || arg == "--bench-hw" || arg.starts_with("--bench-hw="))) {
        bench_args.push_back(argv[i]);
      } else {
        args.push_back(argv[i]);
      }
    }
    args.push_back(nullptr);
    if (bench_args.size() > 2) {
      try {
        const auto options = lhd::parse_args(static_cast<int>(bench_args.size()), bench_args.data());
        if (!bench_guard.active) {
          livehd::bench::Config config;
          config.path = options.bench_path;
          config.process = "lhd synth chunk";
          config.hw = options.bench_hw;
          bench_guard.start_owner(config, false);
        }
      } catch (const lhd::Lhd_error& e) {
        std::fprintf(stderr, "lhd synth chunk: %s\n", e.msg.c_str());
        return lhd::exit_code_for(e.cls);
      }
    }
    if (bench_guard.active) {
      pid_t driver = -1;
      if (const int rc = ::posix_spawnp(&driver, args[0], nullptr, nullptr, args.data(), environ); rc != 0) {
        errno = rc;
        std::perror("lhd synth chunk: python3");
        return 1;
      }
      // As in system(3), the terminal's interrupt is the driver's to handle.
      struct sigaction ignore{};
      struct sigaction old_int{};
      struct sigaction old_quit{};
      ignore.sa_handler = SIG_IGN;
      sigemptyset(&ignore.sa_mask);
      ::sigaction(SIGINT, &ignore, &old_int);
      ::sigaction(SIGQUIT, &ignore, &old_quit);
      int status = 0;
      pid_t waited = -1;
      do {
        waited = ::waitpid(driver, &status, 0);
      } while (waited < 0 && errno == EINTR);
      ::sigaction(SIGINT, &old_int, nullptr);
      ::sigaction(SIGQUIT, &old_quit, nullptr);
      if (waited < 0) {
        std::perror("lhd synth chunk: waitpid");
        return 1;
      }
      return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    execvp(args[0], args.data());
    std::perror("lhd synth chunk: python3");
    return 1;
  }
  if (command == "place-chunks" || (role == "place_chunk" && argc == 4)) {
    try {
      (void)livehd::cost::install_memory_backstop();
      livehd::cost::start_memory_watchdog();
      if (role == "place_chunk") {
        return livehd::placement::place_chunk_worker(argv[1], argv[2], argv[3]);
      }
      if ((argc == 5 || (argc == 7 && std::string_view(argv[5]) == "--chunk")) && std::string_view(argv[3]) == "--out") {
        std::error_code ec;
        // Spawn workers from the running image if the build replaces lhd during a long queue.
        const auto self = std::filesystem::exists("/proc/self/exe", ec) ? "/proc/self/exe" : argv[0];
        return livehd::placement::place_chunk_batch(self, argv[2], argv[4], argc == 7 ? std::optional<std::string>(argv[6]) : std::nullopt);
      }
      std::fprintf(stderr, "usage: lhd place-chunks MANIFEST --out DIR [--chunk PHYSICAL_ID]\n");
      return argc == 3 && std::string_view(argv[2]) == "--help" ? 0 : 2;
    } catch (const std::exception& e) {
      std::fprintf(stderr, "lhd place-chunks: %s\n", e.what());
      return 1;
    }
  }
  if (command == "pcrs-replay") {
    I_setup();
    // The foreign-DEF form stays for runs without step checkpoints (it rebuilds the graph from the DEF: no clock roles,
    // not byte-identical to the flow). A workdir run with lhd.steps=light restarts the real step instead.
    std::fprintf(stderr,
                 "lhd pcrs-replay: kept for DEFs without a step checkpoint; on a workdir run with --set lhd.steps=light use "
                 "`lhd step final_plan.clock_tree --workdir W` (the flow's own state, byte-identical)\n");
    return lhd::pcrs_replay(argc, argv);
  }
  if (role == "place_snapshot" && argc == 3) {
    return livehd::placement::gui::serve_frozen_owner(std::atoi(argv[1]), std::atoi(argv[2]));
  }
  if (role == "place_validation" && argc >= 4) {
    const auto parent = std::atoi(argv[1]);
    if (parent <= 1 || getppid() != parent) {
      return 1;
    }
    livehd::process_group::watch_parent(parent);
    pid_t child = -1;
    if (posix_spawnp(&child, argv[2], nullptr, nullptr, argv + 2, environ) != 0) {
      return 1;
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
      if (errno != EINTR) {
        return 1;
      }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
  }
  if (role == "place_controller" && argc == 3) {
    livehd::Job_manager::Probe admission_probe;
#ifdef LHD_TEST_GUI_JOB_PROBE
    // Smoke tests run concurrently with thousands of unrelated Bazel jobs.
    // Exercise actual shared-table admission using a measured-host fixture.
    admission_probe = [] { return livehd::Host_resources{4, 0, 16ULL << 30, 8ULL << 30, 64ULL << 20}; };
#endif
    return livehd::placement::gui::serve_controller(std::atoi(argv[1]), std::atoi(argv[2]), std::move(admission_probe));
  }
  std::string worker_socket, worker_id, worker_tier, repair_mode;
  unsigned repair_limit = 0;
  int timing_call_limit = -1;
  if (role == "place_worker" && argc >= 10) {
    const auto parent = std::atoi(argv[1]);
    if (parent <= 1 || getppid() != parent) {
      return 1;
    }
    livehd::process_group::watch_parent(parent);
    worker_socket = argv[2];
    worker_id = argv[3];
    livehd::Job_manager::global(std::atoi(argv[4]));
    worker_tier = argv[5];
    repair_limit = std::atoi(argv[6]);
    repair_mode = argv[7];
    timing_call_limit = std::atoi(argv[8]);
    argv[8] = argv[0];
    argv += 8;
    argc -= 8;
  } else if (worker) {
    std::fprintf(stderr, "lhd: invalid role or arguments for --set lhd.role=%.*s\n", static_cast<int>(role.size()), role.data());
    return lhd::exit_code_for("usage");
  }
  const auto invocation_started = std::chrono::steady_clock::now();
  I_setup();
  // AFTER I_setup: on platforms where iassert's SIGSEGV handler renders nothing
  // this takes the signal over and reports which pass died and where its log is
  // (a crash in ABC/yosys/a solver otherwise exits 1 with no output at all).
  lhd::install_crash_reporter();

  // Hard memory backstop (see pass/cost/host_mem.hpp). Armed FIRST, before any
  // large allocation, so a runaway pass (a whole-design ABC/LEC run that would
  // otherwise grow to hundreds of GB and take the machine down through swap/
  // jetsam) hits an address-space ceiling and dies alone instead. Inherited
  // across fork+exec, so this one call also bounds yosys and any re-invoked
  // `lhd`. Silent by default; LHD_MEMORY_DEBUG reports the armed ceiling.
  // This is a backstop, not a clean error by itself. What makes it clean: pass/abc's
  // sampled admission refuses a region before it allocates, the std::bad_alloc a
  // failed allocation raises is caught at the pass.abc/pass.bsyn entry (a
  // `memory-exhausted` TIMEOUT-memory error) and in the formal engines, and a
  // forked prover child killed at this ceiling is decoded by its parent -- all
  // of them report TIMEOUT-memory (lec / formal verify exit 0 with a warning)
  // instead of crashing. pass/abc's admission also compares the process
  // address space with this cap, and a SIGSEGV that still lands at the cap (an
  // unchecked ABC/solver malloc) is diagnosed TIMEOUT-memory by the crash
  // reporter above, not "a livehd bug". There is no design-size gate and no
  // override flag.
  if (const uint64_t limit = livehd::cost::install_memory_backstop(); limit != 0 && livehd::debug::env<"LHD_MEMORY_DEBUG">() != nullptr) {
    std::fprintf(stderr, "lhd: memory backstop armed (RLIMIT_AS = %llu MiB)\n", static_cast<unsigned long long>(limit >> 20));
  }
  lhd::Options opts;
  lhd::Result res;

  // argv parsing runs BEFORE the diagnostics sink is configured from opts, so a
  // failure here is counted straight into the envelope rather than emitted: the
  // header must never say "0 errors" for a run that failed (see the sink
  // reconciliation after run_engine_command below).
  try {
    opts = lhd::parse_args(argc, argv);
    if (opts.command == "route") {
      opts.driver_path = executable_path(argv[0]).string();
      for (auto& in : opts.ins) {
        if (in.kind == "route" || in.kind == "reuse") {
          in.path = std::filesystem::weakly_canonical(in.path).string();
        }
      }
    }
    opts.gui_worker_socket = worker_socket;
    opts.gui_worker_id = worker_id;
    opts.gui_worker_tier = worker_tier;
    opts.gui_repair_limit = repair_limit;
    opts.gui_timing_call_limit = timing_call_limit;
    opts.gui_repair_mode = repair_mode;
    // Replay may change the working directory and parse its saved arguments. Keep benchmark output relative
    // to the directory where this invocation was started.
    const bool trace = opts.bench && !bench_guard.active && worker_id.empty();
    const bool trace_hw = opts.bench_hw;
    auto trace_path = opts.bench_path;
    const auto cwd = trace ? std::filesystem::current_path() : std::filesystem::path{};
    if (lhd::replay_recorded_invocation(opts) && trace && cwd != std::filesystem::current_path()) {
      trace_path = (cwd / trace_path).string();
    }
    if (trace) {
      livehd::bench::Config config;
      config.path = trace_path;
      config.process = opts.language.empty() ? "lhd " + opts.command : "lhd " + opts.command + " " + opts.language;
      config.hw = trace_hw;
      bench_guard.start_owner(config, opts.quiet);
    }
  } catch (const lhd::Lhd_error& e) {
    res.command = "usage";
    res.n_errors = 1;
    mark_failed(res, e);
    lhd::write_result(opts, res);
    return res.exit_code;
  } catch (const std::exception& e) {  // backstop: argv parsing must never abort
    res.command = "usage";
    res.n_errors = 1;
    mark_failed(res, lhd::Lhd_error{"usage", e.what(), ""});
    lhd::write_result(opts, res);
    return res.exit_code;
  }

  // The budget is HOST-WIDE: every live lhd process of this user shares it. The
  // watchdog measures the others' footprints, publishes this process's
  // allowance to every sampled admission (configured_budget_bytes) and re-arms
  // the soft RLIMIT_AS under the backstop above (pass/cost/host_mem.hpp).
  livehd::cost::start_memory_watchdog();
  if (livehd::debug::env<"LHD_MEMORY_DEBUG">() != nullptr) {
    const auto note = livehd::cost::host_budget_note();
    std::fprintf(stderr, "lhd: host-wide memory budget %llu MiB, this run's allowance %llu MiB%s%s\n",
                 static_cast<unsigned long long>(livehd::cost::host_budget_bytes() >> 20),
                 static_cast<unsigned long long>(livehd::cost::configured_budget_bytes() >> 20), note.empty() ? "" : ": ", note.c_str());
  }

  // Configure the diagnostics sink from `opts` ONCE, here, before anything can
  // fail. Several failures are raised BEFORE any per-step setup_diag runs
  // (--emit/--dump validation, an unknown `--set`, `lhd sim --list-tests`, and
  // every `lhd pyrope fmt` failure below), and an unconfigured sink falls back
  // to its env default: it would ignore --quiet and write its records to a
  // stray ./diag.jsonl in the user's cwd while the declared
  // `--emit diagnostics:` file stays empty. The per-step setup_diag calls
  // inside the kernel re-apply these same three settings.
  {
    auto& sink = livehd::diag::sink();
    std::string_view diag_path{"off"};
    for (const auto& e : opts.emits) {
      if (e.kind == "diagnostics") {
        diag_path = e.path;
        break;
      }
    }
    sink.set_human_stderr(!opts.quiet);
    sink.set_stderr_jsonl(opts.diag_fmt == lhd::Diag_fmt::jsonl);
    sink.set_jsonl_path(diag_path);
    livehd::diag::set_debug(opts.debug);
    livehd::diag::set_stats(opts.stats);
  }

  // `lhd pyrope <lsp|fmt>` — the Pyrope developer tools. `pyrope lsp` is the
  // Pyrope LSP server (JSON-RPC owns stdio, so run_stdio() reassigns fd 1
  // internally and drives the front-end passes directly); `pyrope fmt` is the
  // prpfmt source formatter. Both run before the pass/inou engine is
  // initialized and write no result envelope (fmt's output is the formatted
  // source on stdout / the rewritten files) -- but their failures still go
  // through the sink configured above, so --diag-fmt / -q / --emit diagnostics:
  // work there too.
  if (opts.command == "pyrope") {
    return livehd::pyrope::run(opts);
  }

  if (lhd::is_meta_command(opts)) {
    return lhd::run_meta_command(opts);
  }

  res.command = opts.command;
  if (!opts.language.empty()) {
    res.command += ' ';
    res.command += opts.language;
  }

  try {
    const Report_reserve report_reserve;
    lhd::load_metadata(opts);
    // The run_id content hash is size-dependent WORK, not a constant preamble:
    // it reads every input's bytes, and for `lhd lec` with two lg: sides that is
    // the per-side slice of both libraries — measured 0.4 s of a 2.6 s proof on
    // two 32 MB minion libraries, which is where the lg-to-lg gap actually was
    // (the graph library's own load() is lazy: see "lec.load", ~0.1 ms). Timed
    // inline rather than with Phase_timer, which lives in the kernel-internal
    // header; init_engine() is pass registration only and stays in the residual.
    // The phase is also a BUDGET entry: `lhd lec` charges it to formal.timeout
    // (the whole run's wall budget; lhd_kernel_formal.cpp, run_deadline), so
    // keep its name and keep it recorded before run_engine_command.
    {
      const auto t0 = std::chrono::steady_clock::now();
      res.run_id = lhd::compute_run_id(opts);
      const std::chrono::duration<double, std::milli> dt = std::chrono::steady_clock::now() - t0;
      res.phase_ms.emplace_back("lhd.run_id", dt.count());
    }
    lhd::init_engine();
    lhd::run_engine_command(opts, res);
  } catch (const lhd::Lhd_error& e) {
    mark_failed(res, e);
  } catch (const std::bad_alloc& e) {
    // An allocation the RLIMIT_AS backstop denied before any pass-level catch
    // (e.g. engine setup under a small lhd.ram_max_gb) is out of memory, not a
    // livehd bug: report it as TIMEOUT-memory like the pass entries do.
    if (livehd::cost::address_space_limit_bytes() != 0) {
      const std::string shared = livehd::cost::host_budget_note();
      mark_failed(res, lhd::Lhd_error{"unsupported",
                                      "TIMEOUT-memory: out of memory at the memory backstop (lhd.ram_max_gb / RLIMIT_AS)"
                                          + (shared.empty() ? std::string{} : "; " + shared),
                                      "run on a host with more memory or a larger --set lhd.ram_max_gb"});
    } else {
      mark_failed(res, lhd::classify_engine_failure(e.what()));
    }
  } catch (const std::exception& e) {
    mark_failed(res, lhd::classify_engine_failure(e.what()));
  } catch (...) {
    mark_failed(res, lhd::Lhd_error{"internal", "unknown exception", ""});
  }

  auto& sink = livehd::diag::sink();
  if (res.status == "pass" && sink.has_errors()) {
    mark_failed(res, lhd::classify_engine_failure("diagnostics reported errors"));
  }
  if (res.status != "pass" && res.error_category.empty()) {
    // The category of the diagnostic the summary reports (the same message),
    // so `error[bitwidth]` is not printed as `error[syntax]`. Looked up BEFORE
    // the synthesized `run-failed` record below: that one echoes a kernel
    // failure's message with a class-derived category, and a kernel failure
    // keeps an empty category (its class is what the summary prints).
    const auto& recs = sink.records();
    for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
      if (it->severity == livehd::diag::Severity::error && it->message == res.error_message) {
        res.error_category = it->category;
        break;
      }
    }
  }
  // A kernel-level failure (a thrown Lhd_error, or any std::exception the
  // catches above classified) never went through the diagnostics sink, so the
  // envelope and the pretty header would report "0 errors" for a run that
  // failed -- a reader cannot tell that from a miscounted success, and no
  // `--emit diagnostics:` consumer sees the reason at all. Record it as the
  // error it is, exactly once (an error already in the sink IS the reason, and
  // re-reporting it would double the count).
  if (res.status != "pass" && !sink.has_errors()) {
    // Machine channel only: write_result already prints this same text to the
    // human channel (`error[<class>]: …` in pretty mode, `error.message` in the
    // envelope), so leaving the human copy on would say it twice.
    sink.set_human_stderr(false);
    // lhd's error CLASS (the exit-code vocabulary, see exit_code_for) folded
    // onto the pinned diagnostic categories, the way `missing_file` folds onto
    // `io` (core/tests/diag_test.cpp). "io" covers options and paths; anything
    // that is not a user-facing input problem stays `internal`.
    const std::string_view category
        = res.error_class == "syntax"                                                                                                           ? "syntax"
          : res.error_class == "unsupported"                                                                                                    ? "unsupported"
          : (res.error_class == "usage" || res.error_class == "missing_file" || res.error_class == "config" || res.error_class == "dependency") ? "io"
                                                                                                                                                : "internal";
    auto b = livehd::diag::err("lhd", "run-failed", category).msg("{}", res.error_message);
    if (!res.error_hint.empty()) {
      b.hint(res.error_hint);
    }
    b.emit();
    sink.set_human_stderr(!opts.quiet);
  }
  res.n_errors = sink.count(livehd::diag::Severity::error);
  res.n_warnings = sink.count(livehd::diag::Severity::warning);

  if (opts.command == "synth" || (opts.command == "pass" && !opts.files.empty() && lhd::find_mapper(opts.files.front()) != nullptr)) {
    res.synthesis_invocation.present = true;
    res.synthesis_invocation.parent_peak_rss_bytes = livehd::cost::process_peak_rss_bytes();
    res.synthesis_invocation.wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - invocation_started).count();
  }

  if (opts.stats) {
    livehd::Job_manager::global().report();
  }
  for (const auto& path : opts.metadata_files) {
    if (std::find(res.inputs.begin(), res.inputs.end(), path) == res.inputs.end()) {
      res.inputs.push_back(path);
    }
  }
  if (bench_guard.owner) {
    auto report = bench_guard.finish(livehd::Job_manager::global().ceiling());
    if (!report.trace.empty()) {
      res.outputs.push_back(std::move(report.trace));
    }
    if (!report.summary.empty()) {
      res.outputs.push_back(std::move(report.summary));
    }
  }
  lhd::write_result(opts, res);
  if (res.status != "pass") {
    lhd::gui_report_failure(res);
  }
  // Without --workdir the kernel makes a scratch directory and never names it, so nobody can read or remove it.
  if (opts.workdir_scratch && opts.dumps.empty()
      && std::ranges::none_of(res.outputs, [&](const std::string& path) { return path.starts_with(opts.workdir); })) {
    std::error_code ec;
    std::filesystem::remove_all(opts.workdir, ec);
  }
  return res.exit_code;
}
