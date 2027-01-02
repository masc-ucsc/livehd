// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// lhd — the stateless, hermetic LiveHD CLI kernel.
// Contract: the LiveHD docs ("Stateless build-system mode").
//
// One invocation = one step: (declared inputs, config) -> (declared outputs,
// exit code). No @tag, no ~/.cache, no lock, no `latest` symlink. lhd drives
// the registered EPRP methods programmatically (Eprp::run_method_now) plus
// the direct C++ entry points (Lnast::dump, uPass_tolg::run,
// livehd::Hhds_graph_library). lhd is the only driver; `lhd pyrope lsp`
// serves the LSP.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace livehd::metadata {
class Bundle;
}
namespace livehd::placement {
class Difficulties;
}

namespace lhd {

inline constexpr std::string_view kVersion = "0.1.0";

// One typed I/O slot: --in KIND:PATH / --emit KIND:PATH / --emit-dir KIND:DIR/
struct Typed_path {
  std::string kind;
  std::string path;
};

// Rendering of the stdout result envelope and the stderr diagnostic stream:
// machine JSONL or human text. `--diag-fmt auto` (the default) resolves at
// Options construction via default_diag_fmt(); a presentation choice only, so
// it is a top-level flag (never --set: those hash into the run_id).
enum class Diag_fmt { jsonl, pretty };

// pretty when stdout is a terminal, jsonl when piped/captured (agents, CI,
// pipelines) — clang/git-style isatty detection, overridable with --diag-fmt.
Diag_fmt default_diag_fmt();

struct Options {
  std::vector<std::string> invocation_argv;  // exact CLI tokens, before normalization/config expansion
  bool                     replayed = false;  // rebuilt from a directory's recorded invocation (replay_recorded_invocation)
  bool                     search_density = false;  // synth.place.density in `sets` is from the core search, not the caller
  std::vector<std::string> mapped_outputs;    // lg: and verilog: paths that hold the netlist of a stop at the mapping (recorded)
  std::string              command;          // compile|lec|scan|pyrope|tool|pass|list|describe|version|help
  std::string              language;         // verilog|pyrope ("" for the IR/meta commands)

  std::vector<std::string>                        metadata_files;  // positional JSON, dispatched by record class
  std::shared_ptr<const livehd::metadata::Bundle> metadata;
  std::vector<std::string>                        files;  // positional: source files / list pattern / describe name

  std::vector<Typed_path> emits;
  std::vector<Typed_path> emit_dirs;
  std::vector<Typed_path> ins;
  std::vector<Typed_path> in_dirs;
  // --lib KIND:DIR (repeatable): extra graph libraries used only to resolve
  // references, never elaborated as inputs. lec uses them to flatten Sub
  // instances (e.g. the gensim cell models behind an ABC standard-cell netlist).
  std::vector<Typed_path> libs;

  std::string top;
  // Shared across every pass that wants determinism (e.g. pass.color mincut):
  // the `lhd.seed` kernel field, set via `--set lhd.seed=N` or `--seed N`
  // (default 0). One seed for the whole run rather than a per-pass
  // `pass.X.seed` option. `lhd sim` forwards it to each test driver as `--seed`
  // (the driver seeds hlop's PRNG) only when `seed_explicit` — otherwise the
  // driver keeps its own default seed.
  unsigned    jobs          = 0;  // shared cross-domain ceiling; 0 = affinity-aware CPU count
  uint64_t    ram_budget_bytes = uint64_t{8} << 30;  // lhd.ram_budget_gb: soft RAM target that sizes chunks; 0 = no split
  std::string seed          = "0";
  bool        seed_explicit = false;  // user passed `--seed`/`--set lhd.seed=`
  // Verilog front-end. Default `slang` — the direct inou.slang SV -> LNAST
  // front-end, so verilog joins the pyrope flow (ln:/lg: emits, in-process
  // lec). `--reader yosys-slang|yosys-verilog` overrides to the yosys path
  // (SV/Verilog -> LGraphs).
  std::string reader        = "slang";
  std::string depfile;
  // --unused-inputs PATH (compile): write the declared source-file positionals
  // whose contents did NOT reach the compiled closure (absent from every final
  // unit's Source_locator table, e.g. a .sv outside the --top hierarchy) — one
  // cwd(exec-root)-relative path per line, empty when everything was read; the
  // format Bazel's unused_inputs_list consumes for input pruning.
  std::string unused_inputs;
  std::string config;  // --config lhd.toml: pass-flag defaults (CLI --set wins)

  std::vector<std::pair<std::string, std::string>> sets;  // --set pass[.idx].flag=value

  // --dump WHAT (repeat or comma-separated): debug observables printed to
  // stderr at the named pipeline stage. parse = post-frontend LNAST,
  // lnast = post-upass LNAST, lg = textual LGraph node/edge dump. A dump
  // forces the stage that produces it (the screen twin of --emit-dir
  // lnast-dump:/lg:).
  std::vector<std::string> dumps;

  // `lhd tool` inspector: target = node|pin|edge|all ("" => all);
  // attr = explicit display column CSV ("" => per-target defaults); max = row
  // cap (0 = unlimited); hier = -1 unset (flat for cat/grep/diff, full for
  // tree), INT_MAX = bare --hier (all levels), else an explicit depth.
  std::string              tool_target;
  long                     tool_depth = -1;  // tool pipe: state hops around --target (-1 = unspecified)
  // `tool tree --target kind:<X>` (repeatable): node kinds to list inside each
  // module of the hierarchy — registers/memories that ride the same instance
  // tree. Empty => the bare instance tree (default). `kind:register` aliases
  // flop/fflop/latch, `kind:memory` aliases memory; any Ntype name (flop, mux,
  // sub, …) also matches exactly.
  std::vector<std::string> tool_kinds;
  std::string              tool_attr;
  int                      tool_max        = 200;
  int                      tool_hier       = -1;
  int                      tool_context    = 2;      // `tool diff -C n` text-line context
  bool                     tool_invert     = false;  // `tool grep -v`: keep records that do NOT match
  bool                     tool_match      = false;  // `tool diff --match`: visualize via the semdiff `match` attribute
  bool                     tool_structural = false;  // `tool diff --structural`: strict compile-cache H5 comparison
  bool                     tool_keep_hierarchy = false;  // state diff within corresponding definitions only
  bool                     tool_diff_memory   = false;  // `tool diff --memory`: compare the memories (lhd_tool_state_diff.cpp)
  bool                     tool_diff_register = false;  // `tool diff --register`: compare the registers

  // `--stats` (canonical `--set lhd.stats=true`): ask whichever pass runs for its
  // aggregate report. Meaning is per consumer: `pass semdiff` prints the
  // node/register/memory match report, `pass color` the partition-size report,
  // `pass abc` / `pass opentimer` one row per mapped color (including resynth), and
  // `lhd lec` / `lhd formal verify` (canonical knob `lhd.stats`) a cvc5
  // solve-insight report (problem size, conflicts = learned clauses, decisions,
  // propagations, restarts, theory lemmas, resource units, timings). The formal
  // consumer also registers a cvc5 plugin that makes the solve ~8x SLOWER, so it is a
  // diagnosis tool — never leave it on, and never time a run with it.
  bool stats = false;

  // Internal design-load policy: formal verify discharges hierarchy assumptions
  // with its own engine instead of the compile-time preflight.
  bool compile_formal_preflight = true;

  // `--set lhd.incremental=true|false` (default true): the ONE switch for every
  // persistent reuse tier -- the Pyrope compile cache, pass.abc's per-region
  // cache, and the formal/lec verdict cache. Reuse also needs a user-named
  // --workdir (the caches live under it; a scratch dir would start cold every
  // run), so `incremental` means "reuse when there is somewhere to keep it".
  // false forces an honest cold run with byte-identical outputs (reuse is a
  // speedup, never an oracle of record) while the telemetry keeps reporting
  // enabled=false, so a benchmark row can tell a disabled tier from an old
  // binary. There is deliberately no per-tier switch.
  bool incremental = true;
  // synth: synth.place.macro.seed_state was picked up from the workdir's trained selection (W/macro_seed/selected.json),
  // not given by the user. A selection that no longer fits the design warns and places the macros freely.
  bool macro_seed_from_workdir = false;
  // synth: the record of what this run struggles with, W/place_difficulties.json. Null without a named workdir.
  std::shared_ptr<livehd::placement::Difficulties> difficulties;
  std::vector<std::pair<std::string, std::string>> difficulty_sets;  // those of `sets` that it added
  // synth: the placement that the command itself asks for, as one number. Only with flow steps, whose entries keep it.
  std::string placement_key;

  std::string              impl_kind, impl_path, impl_top;  // lec --impl
  std::string              ref_kind, ref_path, ref_top;     // lec --ref
  // lec, while it lowers a reference whose resets are exercised (formal.lec.second_reset): `if (rst) q <= 'x` stays a reset to
  // an unknown value. Everywhere else it refines to no reset (uPass_tolg::run).
  bool                     keep_unknown_reset = false;
  std::string              formal_filter;                   // formal verify / lec: formal-block name glob
  // lec --collapse <def> (repeatable): module-def names the driver has already
  // proven equivalent, forced to the sound black-box path even when --lib could
  // flatten them (proven-module collapse — the parent stops re-solving them).
  std::vector<std::string> collapse;
  // lec --trust <def> (repeatable): module-def names ASSUMED equivalent without a
  // proof — the escape hatch for a cell the encoder cannot yet model (a Latch).
  // The driver skips proving them and force-blackboxes their instances, keeping
  // them boxed even through a refute's flat-confirm; a top proven under a
  // non-empty trust list is disclosed, never a silent unconditional pass.
  std::vector<std::string> trust;

  // `lhd pyrope fmt` formatter knobs (clang-format-like). Consumed only by the
  // pyrope command; harmless defaults elsewhere.
  bool        fmt_inplace = false;  // -i / --inplace: rewrite each input file
  std::string fmt_output;           // -o / --output FILE: write to FILE (one input)
  bool        fmt_human  = false;   // --mode human|ai: width-limited, aligned layout (ai, the default, has neither)
  int         fmt_indent = 2;       // --indent N: spaces per level
  int         fmt_width  = 0;       // --width N: wrap column, --mode human only (0 = unset: prpfmt's 132)
  bool        fmt_verify = false;   // --verify: re-parse the formatted output

  // Source-only repetition analysis (`pyrope style`).
  bool style_register_order = false;
  size_t style_min_repeats          = 7;
  size_t style_max_block_statements = 128;
  size_t style_max_findings         = 20;

  std::string result_json;
  // `lhd synth --gui` serves the live placement on 127.0.0.1 (never part of the run id).
  bool        gui         = false;
  int         gui_port    = 0;      // 0: any free port
  bool          gui_interactive = false;
  bool        gui_no_open = false;  // print the URL, do not start a browser
  // Resume after a restart from a checkpoint (set by the page's "replay from here"; hidden flags): replay gui_replay's
  // actions up to gui_replay_seq without blocking, then become interactive at the checkpoint gui_resume ("label:nth").
  std::string   gui_resume, gui_replay, gui_token;
  std::string   gui_worker_socket, gui_worker_id, gui_worker_tier;
  int gui_timing_call_limit = -1;
  unsigned gui_repair_limit=0;
  std::string gui_repair_mode;
  std::uint64_t gui_replay_seq = 0;
  std::string gui_trace;            // JSONL action trace path (default <workdir>/synth/place/gui_trace.jsonl)
  std::string driver_path;  // current executable for independent route workers
  std::string workdir;
  // Set by workdir() when it MINTED an ephemeral scratch dir because the user
  // named none. Every persistent-reuse gate (compile cache, abc_cache,
  // formal verdict cache) keys on "user-named workdir", so a command that
  // needs a scratch path BEFORE it runs a sub-flow (synth mints <scratch>/synth
  // and then compiles into it) must not turn reuse on by accident.
  bool        workdir_scratch = false;
  // `lhd synth` flow steps (lhd/flow_steps.hpp): --from STEP, --until STEP, --only STEP
  // (= --from S --until S), --list-steps, --strict-binary. Not run options: never in `sets`, so they change no run_id,
  // fingerprint or recorded invocation.
  std::string step_from, step_until;
  bool        step_list = false, step_strict_binary = false;

  std::vector<std::string>                         raw_args;  // after `--` (elaborate verilog: raw slang args)

  bool quiet   = false;
  bool verbose = false;
  // `--bench[=PATH]`: record where the run spends its time and memory (core/bench.hpp): a Chrome trace-event JSON
  // (PATH, default ./lhd_bench.json; open it in ui.perfetto.dev) and a text table of the phases next to it.
  // `--bench-hw` adds instructions per cycle (and miss rates where the host exposes them) per phase. Not an input:
  // never in `sets`, so no run_id, cache key or recorded invocation changes with it.
  bool        bench = false, bench_hw = false;
  std::string bench_path;
  // `-d WORD[,WORD...]` (repeatable): the log categories to show (see core/diag.hpp). Not an input: never hashed.
  std::string debug;

  // `--list-tests`: enumerate the source's TEST UNITS as JSON (or a human list in
  // pretty mode) and exit without building/proving anything. Shared by the two
  // test-bearing commands so they read the same: `sim` lists its `test` blocks,
  // `formal verify` lists its `formal` blocks (each is an independent test).
  bool list_tests = false;

  // `sim` command modifiers
  bool                     sim_setup_only = false;  // generate the C++ sim, do NOT build/run
  bool                     sim_run_only   = false;  // build/run an already-generated sim (needs --workdir), no regen
  // Ordered application arguments; signature defaults stay local to each test.
  std::vector<std::string> sim_plusargs;  // ordered +key[=value], including normalized --arg aliases
  // `sim` debug-replay flags (sim_checkpoint_debug_plan). The driver loads the
  // nearest checkpoint <= the target and resumes from there. -1 = not requested.
  long                     sim_restart_cycle   = -1;     // --restart-cycle N: jump to cycle N
  std::string              sim_restart_from;
  long                     sim_vcd_from        = -1;     // --vcd-from Y: trace VCD starting at cycle Y
  long                     sim_vcd_to          = -1;     // --vcd-to Z: trace VCD up to cycle Z (with --vcd-from)
  bool                     sim_vcd_on_fail     = false;  // --vcd-on-fail: re-run a failed test with a VCD of the failure region
  long                     sim_vcd_fail_window = 20;     // --vcd-fail-window N: cycles before the failure to trace
  // `sim` observability: query signal values without re-instrumenting (the driver
  // snapshots scalar signals by hierarchical name). Results land in the result
  // envelope's "debug" member (and `--result-json`).
  bool                     sim_list_signals    = false;  // --list-signals: enumerate observable signals, then exit
  std::string              sim_probe;                    // --probe SIG,...: per-cycle JSON trajectory of these signals
  long                     sim_probe_from = -1;          // --probe-from A
  long                     sim_probe_to   = -1;          // --probe-to B
  std::string              sim_break_when;               // --break-when 'SIG OP VALUE|SIG': first cycle the condition holds
  // A version 1 JSON batch. The runtime schedules its ranges over retained
  // checkpoint intervals and reports answers in the "query" member.
  std::string              sim_query;
  std::string              sim_testbench_file;  // resolved testbench among the positional sources
  bool                     sim_elaborate_tests = false;
  bool                     sim_dump_bitcode = false;
  bool                     sim_observe = false;  // setup-time hierarchical instrumentation needed by VCD/probe/query
  // The RESOLVED `sim.tune.*` vector (explicit --set > positional simulation tuning > the
  // workdir's tuned decision > default), set by `lhd sim` before it compiles
  // and handed to inou.cgen.sim as concrete labels. Deliberately NOT mirrored
  // into `sets`: those hash into the run_id and the compile-cache context, and
  // a store-derived value must move neither. `lhd compile --emit-dir sim:`
  // leaves it unresolved and resolves explicit + positional simulation tuning itself.
  struct Sim_tune {
    bool     resolved       = false;
    bool     dirty          = true;  // the built-in L1 vector (sim_tune_vector.hpp kTuneDefault*)
    int64_t  fence          = 16;    // std::numeric_limits<int64_t>::max() = no fences ("none")
    uint64_t live_words     = 512;   // kTuneDefaultLiveWords
    bool     llvm           = true;  // an unset sim.tune.backend is llvm (kTuneDefaultLlvm)
    // Neither dirty nor fence is pinned by any source: inou.cgen.sim receives
    // `auto` and picks the pair from the design's dirty partition (LLVM only,
    // Cgen auto-dirty rule); `dirty`/`fence` above then name the request.
    bool     partition_auto = false;
  } sim_tune;

  Diag_fmt diag_fmt = default_diag_fmt();

  [[nodiscard]] bool is_tool_pipe() const { return command == "tool" && !files.empty() && files.front() == "pipe"; }
};

// Process exit code for an error class. 0 is success and EVERY failure stays
// non-zero, so `cmd || handle` keeps working; the distinct values let a caller
// tell WHY without parsing stdout — notably `assert` (the tool worked, the
// DESIGN failed) apart from `usage`/`missing_file` (the invocation was wrong).
// Unknown and `internal` stay 1, the historical value.
int exit_code_for(std::string_view error_class);

// The structured result envelope (future_cli.md "Result schema"). Written as
// one JSON object to --result-json (else stdout).
struct Result {
  std::string command;          // e.g. "compile verilog"
  std::string status = "pass";  // pass|fail
  std::string run_id;           // content hash (deterministic, never wall clock)
  int         exit_code = 0;
  bool routing_failed = false;             // a completed GR or DR checkpoint can still report failure
  bool macro_handoff = false;              // generated macro plan handed to this attempt’s final placement
  // `lhd synth`: the data and reset nets over synth.fanout.max of a netlist written with virtual buffer trees, and the option that
  // builds the trees.
  struct Virtual_trees {
    size_t nets = 0;
    std::string build;
  } virtual_trees;

  std::vector<std::string> inputs;
  std::vector<std::string> outputs;
  std::vector<std::string> recipe_steps;  // the expanded steps that actually ran
  // `lhd synth` flow steps (lhd/flow_steps.hpp): the result's "steps" member, a JSON object; empty (absent) unless
  // lhd.steps or a step flag is on.
  std::string              steps_json;

  // Per-phase wall clock (steady_clock), milliseconds, in COMPLETION order —
  // the result's "phases" member. A nested phase precedes its parent. Each
  // row excludes time recorded by its children so the rows can be summed. Deliberately SEPARATE from recipe_steps:
  // recipe_steps is the human-readable expanded recipe, carrying the
  // label-decorated step string ("pass.abc cache_dir:… recipe:…") plus purely
  // informational lines that never ran as a timed phase. phase_ms holds only
  // genuinely timed work, keyed by the BARE step name ("pass.abc"), so a
  // performance consumer can key on it. A name may repeat when a step runs
  // more than once in a pipeline (the array is ordered; the consumer sums).
  // Never part of run_id — a wall-clock value in a content hash breaks caching.
  std::vector<std::pair<std::string, double>> phase_ms;
  // Process CPU (CLOCK_PROCESS_CPUTIME_ID, all threads) of a phase_ms row, milliseconds, keyed by the row's index:
  // the result's "phases" member prints it as "cpu_ms" beside "ms". Rows appended without a Phase_timer have none.
  std::vector<std::pair<size_t, double>> phase_cpu_ms;

  // Synthesis CLI envelope observation, including handled failures. The wall
  // interval starts at main entry and ends just before final result emission;
  // it encloses all command phases and publication. RSS is this process only,
  // never a claim about simultaneous memory across its child processes.
  struct Synthesis_invocation {
    bool     present               = false;
    double   wall_ms               = 0;
    uint64_t parent_peak_rss_bytes = 0;  // zero means unavailable
  } synthesis_invocation;

  // `lhd compile` incremental front-end accounting (docs/opt_loop_incr.md L8).
  // Present for a Pyrope source compile with a user-named --workdir, including
  // lhd.incremental=false (enabled=false + zero counters), so benchmark rows can
  // distinguish an honestly disabled cache from an old binary that reports no
  // cache telemetry. `redone_ms` is work on cache misses only; sync/lookup/store
  // have disjoint Phase_timer rows and never ride this counter.
  struct Compile_cache_stats {
    bool     present{false};
    bool     enabled{false};
    uint64_t hits{0};
    uint64_t misses{0};
    double   redone_ms{0.0};
    uint64_t store_failed{0};
    uint64_t refused{0};
  } compile_cache;

  // pass.abc's incremental region reuse (`lhd synth` / `lhd pass abc`),
  // harvested from the embedded qor report (harvest_abc_incremental) so the
  // envelope's `incremental` member carries EVERY reuse tier in one place --
  // what a stats report builder (../lhdsuite) reads, instead of digging the
  // counters out of the pass's own qor object. `regions` is the mapped region
  // count; `store_failed` the regions the cache could not snapshot (each one
  // re-runs ABC forever -- a bug, not a property of the design).
  struct Abc_incr_stats {
    bool     present{false};
    bool     enabled{false};  // the region cache ran (user --workdir + lhd.incremental); false = honest cold map
    uint64_t hits{0};
    uint64_t misses{0};
    double   hit_ms{0.0};
    double   miss_ms{0.0};
    uint64_t regions{0};
    uint64_t store_failed{0};
  } abc_incr;

  // pass.opentimer's incremental STA reuse (`lhd synth` / `lhd pass opentimer`),
  // harvested from the embedded sta report exactly like abc_incr. ONE analysis
  // per run, so `hits`/`misses` are 0/1 or 1/0; `digestable` is false when the
  // netlist could not be given a reproducible identity (an anonymous state
  // cell), which is the one way the tier is enabled and still never hits.
  struct Sta_incr_stats {
    bool     present{false};
    bool     enabled{false};
    uint64_t hits{0};
    uint64_t misses{0};
    bool     digestable{true};
    double   lookup_ms{0.0};
  } sta_incr;

  // `lhd lec`'s VERDICT, as a machine-readable value.
  //
  // The envelope's `status` is the process outcome, not the proof: a
  // TIMEOUT-budget run, a TESTED-sampled run and a real proof ALL exit 0 with
  // `"status":"pass"` (by design -- running out of budget must not fail a
  // pair), so a consumer that reads only `status` records a non-proof AS a
  // proof. That is the exact conflation lec's verdict discipline exists to
  // prevent, and a tracker aggregating it silently promotes an unverified
  // design into a headline comparison (lhdtrack flows/lib/lec.py). Emitted for
  // every solver, alongside the human verdict line.
  //
  // The outcome words of the owner rulings 2026-10-14 (the table is
  // pass/lec/property_types.hpp; the same words as `lhd formal verify`):
  //   proven-full          an unbounded (inductive) proof                    exit 0
  //   proven-bounded       no difference for `bound` design cycles from reset exit 0
  //   tested-sampled       a sampled effort preset: `vectors` agreed         exit 0
  //   timeout-budget       a work budget ran out; nothing claimed            exit 0 + warning
  //   timeout-memory       out of memory, caught; nothing claimed            exit 0 + warning
  //   refuted-cex          a real counterexample                             exit 10
  //   refuted-interface | refuted-unsupported | refuted-unchecked |
  //   refuted-vacuous | refuted-unexplained   no answer; the word names why  exit 7
  //                        (refuted-vacuous: nothing to compare, or a
  //                        contradictory assume set -- it proved nothing)
  struct Lec_verdict {
    bool        present{false};
    std::string verdict{};         // one of the outcome words above
    std::string effort{};          // requested formal.effort preset ("" = legacy)
    bool        sampled{false};    // input-vector sampling ran
    std::string effort_reached{};  // highest preset the sampled vectors satisfy ("" = none)
    // sample_capped: sampling queries that hit their per-query cap (no answer).
    uint64_t    sample_vectors{0}, sample_traces{0}, sample_partial{0}, sample_queries{0}, sample_capped{0};
    uint64_t    sample_solve_us{0};
    uint64_t    vectors{0};      // tested-sampled: the N of TESTED-sampled(N)
    int64_t     work_units{0};   // counted work (livehd::work_clock units; 250,000 per formal.work_budget unit)
    std::string solver{};        // cvc5 | bitwuzla | lgyosys | …
    bool        bounded{false};  // proven-bounded: proven only to `bound` design cycles from reset
    int64_t     bound{0};        // the n of PROVEN-bounded(n), in design cycles
    // Explicit exclusions from the claim, even if the top is proven-full.
    std::vector<std::string> trusted_definitions;
    std::vector<std::string> ignored_memories;
    // Independent oracle result; a native proof cannot stand in for this.
    // empty until invoked; proven-full | proven-bounded | refuted-cex |
    // incomplete (lgcheck could not decide) | failed (lgcheck did not run)
    std::string crosscheck_verdict{};
    int         crosscheck_exit_code{-1};
    bool        crosscheck_bounded{false};  // proven only by lgcheck's complete bounded miter
    int64_t     crosscheck_bound{0};        // that window, in native design cycles (formal.bound)
    // State the proof could NOT correspond, reported only when a def ended
    // weaker than PROVEN-full (bounded / undecided): the usual reason a
    // run stops at PROVEN-bounded(n). `reason` is semdiff's (no full match / ambiguous /
    // kind/init mismatch) or "uncertain pair dropped". `suggested_match` is a
    // HEURISTIC `formal.lec.match` string (the dropped pairs, then same width +
    // name similarity) — a starting point to try, never assumed by the prover.
    struct Unpaired_state {
      std::string def;
      std::string side;  // ref | impl
      std::string name;
      std::string reason;
      int64_t     bits{0};
    };
    std::vector<Unpaired_state> unpaired_state{};
    std::string                 suggested_match{};
    // A weak verdict (PROVEN-bounded / undecided) whose induction step failed from
    // an ARBITRARY state: the step counterexample, inputs then `| state: k=v`.
    // That state may be unreachable; a proven `assume` over it makes the step
    // inductive (suggestions6 1.6). Empty when not applicable.
    std::string                 induction_cex{};
  } lec;

  // `lhd formal verify`'s run VERDICT (its obligation rows folded by severity),
  // as a machine-readable value: the same lowercase outcome words as
  // `lec.verdict` above, for the same reason (a TIMEOUT-budget or TESTED-sampled
  // run exits 0 too). formal_report.json carries the per-obligation rows.
  struct Formal_verdict {
    bool        present{false};
    std::string verdict{};  // one of the outcome words of Lec_verdict
    bool        bounded{false};
    int64_t     bound{0};  // the n of PROVEN-bounded(n), in design cycles
  } formal;

  // Internal hand-off from Tier A (source/LNAST sync) to Tier B (final LGraph  // Internal hand-off from Tier A (source/LNAST sync)
  // to Tier B (final LGraph restore/store). Not serialized; the public machine contract is the stats object above. A graph
  // inventory independently records this closure key, so a compile that fails after updating the parse cache cannot authorize a
  // stale pre-failure graph generation on the next run.
  std::string                                      compile_cache_scope;
  std::string                                      compile_cache_context;
  std::string                                      compile_cache_closure_key;
  std::vector<std::pair<std::string, std::string>> compile_cache_unit_keys;
  std::vector<std::pair<std::string, uint64_t>>    compile_cache_unit_interfaces;  // source interface hash per unit
  std::vector<std::string>                         compile_cache_clean_units;
  // Each source unit and the source units it imports (a re-lowered
  // unit may call any of them: lhd_compile_cache valid-port bounds).
  std::vector<std::pair<std::string, std::vector<std::string>>> compile_cache_imports;
  std::vector<std::string>                         compile_cache_restored_graphs;
  // Default specializations whose live callers must confirm the same binding.
  std::vector<std::string>                         compile_cache_pending_mints;
  // Clean final graph bodies to overlay after a diagnostic-carrying partial
  // restore is refused and the complete pipeline runs live.
  std::vector<std::string>                         compile_cache_overlay_graphs;
  // Unit names of this scope's PRIOR generation (empty when none/incompatible),
  // plus the modules the library's ownership record lists (lg_owners_load). Ghost pruning may delete artifacts of a unit that left
  // the closure only when that unit provably belonged to this design's previous compile.
  std::vector<std::string>                         compile_cache_prior_units;
  // The graph library's ownership record (lg_owners_load): this design's key
  // (empty: the compile records no ownership) and the roots OTHER designs
  // recorded in the library, which the prune never deletes.
  std::string                                      lg_owner_design;
  std::vector<std::string>                         lg_foreign_claims;
  // [mark, end) is the half-open range of diag::sink().records() produced by the
  // GRAPH PIPELINE — upass, tolg, cprop, pass.formal — which is exactly the set
  // of stages a warm restore SKIPS, so it is what the generation must carry and
  // replay to stay diagnostic-equal. Both ends matter: before the mark is the
  // front end and the deferred-source materialization, and after the end are
  // the emits; all of those run on a warm restore too, so a record from either
  // side would be printed twice (or, since the cache key ignores the `--emit`
  // slots, replayed onto a run that never requested that emit).
  size_t                                           compile_cache_diag_mark = 0;
  // Set by graph_pipeline_and_emits once the pipeline stages are done. SIZE_MAX
  // ("not yet closed") keeps a path that stores without running the pipeline on
  // the old carry-everything behavior rather than silently carrying nothing.
  size_t                                           compile_cache_diag_end  = std::numeric_limits<size_t>::max();

  // `lhd scan` payload: a pre-serialized JSON array of per-file import lists,
  // embedded verbatim as the result's "scan" member.
  std::string scan_json;

  // `lhd sim` payload: a pre-serialized JSON array of per-test results
  // [{test,status,cycle,failing_assert,prp_file,line,msg}, ...] read back from
  // the driver's sidecar, embedded verbatim as the result's "tests" member.
  std::string sim_tests_json;

  // `lhd sim` observability payload (--list-signals / --probe / --break-when): a
  // pre-serialized JSON object {signals?, probe?, break?} read back from the
  // driver's debug sidecar, embedded verbatim as the result's "debug" member.
  std::string sim_debug_json;

  // `lhd sim --query` payload: the {schema_version, kind:"sim_query_result",
  // run, results} object embedded verbatim as the result's "query" member. Built
  // from the runtime's <simdir>/sim_query.json sidecar, in request order.
  std::string sim_query_json;

  // `lhd sim` profile-guided tuning (sim.tune.*): the envelope's "sim_tune"
  // member, a pre-serialized JSON object built with a rapidjson Writer (applied
  // vector + per-knob source, this run's activity stats, trial / verdict,
  // pending step, convergence, the reproducing --set list). Present for every
  // `lhd sim` that reaches setup or run, enabled or not. `sim_tune_note` is its
  // one-line human summary for the pretty output.
  std::string sim_tune_json;
  std::string sim_tune_note;

  // `lhd pass abc` QoR payload: the qor.json sidecar content
  // (per-region + total mapped gates/area/critical delay, source-attributed),
  // embedded verbatim as the result's "qor" member.
  std::string qor_json;

  // pass.satopt's stage report (satopt::Report::json: per-stage state, cost,
  // candidates, proofs, rewrites and budget skips), embedded verbatim as the
  // result's "satopt" member when compile or `lhd pass satopt` ran it (one
  // merged report when a command runs it more than once, e.g. lec's sides).
  std::string satopt_json;

  std::string error_class;  // empty when status == pass (future_cli.md taxonomy)
  // The pinned diagnostic category of the error that failed the run
  // (core/diag.hpp: syntax|name|type|bitwidth|time|...), when one did: the
  // exit-code class folds every source-level category onto `syntax`, so an
  // overflow would otherwise read as a syntax error. Empty for kernel failures.
  std::string error_category;
  std::string error_message;
  std::string error_hint;

  size_t n_errors   = 0;
  size_t n_warnings = 0;
};

// Failure the kernel detects itself (usage/missing_file/config/unsupported/
// dependency/equiv_fail). Pass failures (std::exception out of Eprp/upass)
// are classified via the diag sink category instead.
struct Lhd_error {
  std::string cls;
  std::string msg;
  std::string hint;
};

// argv -> Options. Throws Lhd_error{usage,...} on malformed input.
void    load_metadata(Options& opts);
Options parse_args(int argc, char** argv);
// `lhd @FILE` (gcc/clang response files): every argument that starts with '@' is replaced by the options read
// from that file, in place. Options are separated by whitespace (so one per line works); '...' and "..." group
// text with blanks, a backslash takes the next character literally, and a '#' where an option would start
// comments out the rest of its line. A file may name other @FILEs; paths are relative to the working directory,
// as on the command line. Nothing after a bare `--` is expanded. args[0] is the program name.
std::vector<std::string> expand_option_files(const std::vector<std::string>& args);

// Inside a generated `sim/` or `synth/` directory, the same command with no
// sources replays the invocation recorded in its manifest.json (sources, top,
// options) and returns true with `opts` rewritten.
bool replay_recorded_invocation(Options& opts);

// Computed GP density for a legroute core search. Stay strictly below the
// terminal hard cap; explicit user densities are validated separately.
double placement_search_density(double utilization, double max_density);

// Resolve an abbreviated --set/--config key to its canonical
// "<passtoken>.<flag>" form, given the command-path context
// (the dotted command words to the LEFT of the flag, e.g. "pass.abc"; "" when
// the flag precedes any command word). Returns the key unchanged when it does
// not resolve. Uses only the constexpr pass-name table — no init_engine().
std::string canonical_set_key(std::string_view key, std::string_view ctx);

// Meta commands (list/describe/version/help). Most need no engine init;
// `list options` / `describe pass.flag` initialize the pass registry
// themselves (the option vocabulary lives on the registered EPRP labels).
bool is_meta_command(const Options& opts);
int  run_meta_command(const Options& opts);

inline constexpr bool valid_tune_mode(std::string_view value) { return value == "auto" || value == "on" || value == "off"; }

// The `sim.*` command-namespace options. NOT pass labels — the `lhd sim`
// command (sim_command) consumes them directly — but they ride the same
// --set/--config syntax, so they must appear in `lhd list options` /
// `lhd describe` and validate like any pass flag. THIS array is their single
// source of truth: check_known_set_passes (validation), list_set_options (the
// `lhd list options` vocabulary), and the `lhd sim --help` options block all
// derive from it, so the three can never drift. `inline constexpr` so it is one
// shared definition across translation units.
struct Sim_set_option {
  // The value grammar enforced on --set:
  //   boolean      true|false|1|0|on|off
  //   non_neg_num  a non-negative number
  //   bool_or_file false|true|FILE (text, not checked)
  //   backend      auto|slop|llvm
  //   tri          auto|on|off; true|false|1|0 are accepted aliases (TOML `dirty = true`)
  //   tune_mode    auto|on|off exactly: a mode, not a boolean
  //   fence        auto|none|N, N a whole number in [0, 2^20]
  //   num_or_auto  auto|N, N a whole number in [1, 2^20] (0 is spelled `auto`)
  //   path         FILE/DIR text; empty = unset; the consumer checks it
  //   count        a whole number
  //   num_or_none  none|N, N a whole number
  enum class Kind { boolean, non_neg_num, bool_or_file, backend, tri, tune_mode, fence, num_or_auto, path, count, num_or_none };
  // Where the value takes effect: lhd itself, the generated C++ (baked into
  // drv.bin, so a --run-only value must match what setup baked -- drv.bin's
  // `--set` parser checks it), the run (a drv.bin argument), or both.
  enum class Stage { lhd, codegen, run, both };
  // The sim_profile.md §3 trial-cost class of a TUNABLE knob (none = not one):
  // R = a drv.bin argument, H = a host rebuild, G = regenerated C++. manual: a
  // speed knob the tuner never moves (no tv1 key), set by hand only.
  enum class Tune { none, perf_r, perf_h, perf_g, manual };
  std::string_view name;           // flag under sim.*, e.g. "checkpoint_min_secs" or "tune.dirty"
  std::string_view default_value;  // shown by `lhd list options`
  Kind             kind;
  std::string_view help;  // full help (also `lhd describe sim.flag`)
  Stage            stage  = Stage::lhd;
  Tune             tune   = Tune::none;
  std::string_view tv_key = {};  // the knob's key in the canonical `tv1:` tune vector (d, f, lw, be)
};

inline constexpr Sim_set_option kSimSetOptions[] = {
    {"compile_only",
     "false", Sim_set_option::Kind::boolean,
     "prepare native DUT and testbench objects and stop before running the tests"},
    {"clock.random_bypass",
     "false", Sim_set_option::Kind::boolean,
     "use --seed to vary optional clock bypass per gate and eligible parent edge during simulation. "
     "Enables compile.clock.optional_gates=keep during setup", Sim_set_option::Stage::codegen},
    {"vcd",
     "false", Sim_set_option::Kind::bool_or_file,
     "false|true|FILE — replay an edge-aligned VCD for each selected test under the workdir", Sim_set_option::Stage::codegen},
    {"vcd_fake_delay",
     "true", Sim_set_option::Kind::boolean,
     "legacy generated-driver setting; native VCD replay always writes edge-aligned values", Sim_set_option::Stage::codegen},
    {"hlop_dir",
     "", Sim_set_option::Kind::bool_or_file,
     "DIR — hlop checkout to build the sim driver against (resolves slop.hpp/blop.hpp/vcd_writer.hpp). Empty = "
     "auto: the bazel runfiles, else the sibling ../hlop of a source checkout. Set it to build the driver against "
     "a WIP hlop — testing new slop/vcd_writer code without reinstalling it is the reason this knob exists"},
    {"iassert_dir",
     "", Sim_set_option::Kind::bool_or_file,
     "DIR — iassert checkout to build the sim driver against (resolves iassert.hpp, which slop.hpp pulls in). "
     "Empty = auto: the bazel runfiles, else the sibling ../iassert/src. Same purpose as sim.hlop_dir"},
    {"slop_u",
     "true", Sim_set_option::Kind::boolean,
     "materialize LGraph-proven unsigned combinational values as the CANONICAL-unsigned Slop_u<n> instead of a "
     "lazily-masked Slop<n+1>. Slop makes no promise about storage above bit n-1, so every READ of a stored value "
     "re-masks; Slop_u pays ONE mask at the write and none at the reads. Reset-free state and other unknown-capable "
     "boundaries remain Slop. Set false only for lowering comparisons", Sim_set_option::Stage::codegen},
    {"debug",
     "false", Sim_set_option::Kind::boolean,
     "retain runtime validation landings for bitwidth-proven unsigned Slop_u values. The default trusts the proof "
     "and emits only compile-time width checks, avoiding masks in production generated code", Sim_set_option::Stage::codegen},
    {"unroll_sites",
     "0", Sim_set_option::Kind::count,
     "DEBUG/EXPERIMENT: N — expand a compact (rolled) loop into straight-line code when its trip count times its "
     "body's node count, nested loops multiplied out, is at most N. Default 0 keeps every loop rolled: the compact "
     "form's O(1)-in-trip-count code footprint is what the large benchmarks depend on, so it is preserved by "
     "ruling. Set it to measure what a rolled loop costs (lhdtrack br_mux_onehot ran 2.5x, br_arb_lru 5.6x faster "
     "flat). Speed only: the simulated values never change", Sim_set_option::Stage::codegen},
    {"eval_counts",
     "false", Sim_set_option::Kind::boolean,
     "count attempted and executed native evaluation kernels separately for each testbench DUT instance", Sim_set_option::Stage::codegen},
    {"dump_bitcode",
     "false", Sim_set_option::Kind::boolean,
     "write the pre-optimization LLVM module for each native kernel and testbench beside its object as .bc", Sim_set_option::Stage::codegen},
    {"init_zero",
     "false", Sim_set_option::Kind::boolean,
     "use zero as the power-on value only for flops and memories that have neither an initializer nor a reset. "
     "Explicit initial values and runtime reset values are unchanged", Sim_set_option::Stage::run},
    {"warn_undefined",
     "true", Sim_set_option::Kind::boolean,
     "print a warning on stderr the FIRST time each site computes a value the source leaves undefined -- a division "
     "or remainder by zero, a memory write or read outside its array -- naming the source location and cycle. One "
     "line per site (a soft limit, not a count); the simulated value is unchanged (X for a division, a dropped write, "
     "a 0 read). Usually a design bug, hence on by default", Sim_set_option::Stage::run},
    {"stop_after_fail",
     "4", Sim_set_option::Kind::num_or_none,
     "none|N — the clock cycles a test still runs after its first failure: a failed assert of the test or of the design, an invalid (`nil`) value "
     "that commits, or a read of an ordering=\"none\" memory at an address it writes. A log or a waveform then shows "
     "what the failure led to. none runs every test to its end, as needed to count every failure",
     Sim_set_option::Stage::run},
    // ---- sim.fuzz.* / sim.fluid.*: the randomized fluid harness and the fluid-flop jitter (
    // lhd_sim_fuzz.hpp). Off by default; one seed for both, lhd.seed (--seed).
    {"fuzz.lambda",
     "", Sim_set_option::Kind::path,
     "NAME — instead of the file's tests, run a generated randomized harness on the fluid or pipe lambda NAME (a mod "
     "with x/x_valid/x_retry ports too): random valid on its inputs, random retry on its outputs, and every output "
     "token checked in order against a reference (sim.fuzz.golden); the first mismatch is reported with its output, "
     "token index and cycle. The harness is written to <workdir>/fuzz/fuzz_NAME.prp. Seed: --seed"},
    {"fuzz.golden",
     "", Sim_set_option::Kind::path,
     "NAME — the reference of sim.fuzz.lambda: a comb with the same ports (output token j == the comb of input token j), "
     "or a lambda with the same fluid ports (same token streams). Empty: a second instance of sim.fuzz.lambda at "
     "another timing. A pipe[N] lambda needs a comb golden"},
    {"fuzz.tokens",
     "200", Sim_set_option::Kind::count,
     "tokens the harness sends on every input of sim.fuzz.lambda"},
    {"fuzz.valid",
     "50", Sim_set_option::Kind::count,
     "1..100: percent chance per cycle that an idle input of the harness presents its next token"},
    {"fuzz.retry",
     "30", Sim_set_option::Kind::count,
     "0..99: percent chance per cycle that the harness retries an output (none while it drains)"},
    {"fluid.jitter",
     "0", Sim_set_option::Kind::count,
     "0..99: percent chance per cycle that each fluid flop (a typed fluid stage lowered to its ___fflop mod, the "
     "default) withholds its token for that cycle: valid low to the consumer, the flop resends inside. Legal fluid "
     "behaviour that only adds latency, so a latency-insensitive design still passes and one that assumes a latency "
     "fails. Simulation only; seed: --seed", Sim_set_option::Stage::codegen},
    {"checkpoint",
     "true", Sim_set_option::Kind::boolean,
     "periodic editable state checkpoints of the DUT + testbench (default on; --restart-cycle needs them)", Sim_set_option::Stage::run},
    {"checkpoint_min_secs",
     "10", Sim_set_option::Kind::non_neg_num,
     "wall-clock floor in seconds between checkpoints (a short run writes none)", Sim_set_option::Stage::run},
    {"checkpoint_max",
     "10", Sim_set_option::Kind::non_neg_num,
     "max checkpoints kept per test (oldest pruned first, 0 keeps all)", Sim_set_option::Stage::run},
    {"checkpoint_max_overhead",
     "0.10", Sim_set_option::Kind::non_neg_num,
     "target checkpoint cost as a fraction of run time (caps how often they are taken)", Sim_set_option::Stage::run},
    {"checkpoint_every",
     "0", Sim_set_option::Kind::non_neg_num,
     "deterministic cadence: checkpoint every N cycles (0 = time-based, the default)", Sim_set_option::Stage::run},
    {"learn",
     "auto", Sim_set_option::Kind::tune_mode,
     "auto uses existing kernel counts for JIT layout and branch weights, on also collects missing counts in --workdir, off ignores them",
     Sim_set_option::Stage::both},
    // sim.tune.* holds reusable settings. sim_tune_registry_ok checks that they affect speed only.
    {"tune.dirty",
     "auto", Sim_set_option::Kind::tri,
     "legacy generated-driver color activation option (auto|on|off); native kernels schedule activity from the design", Sim_set_option::Stage::codegen,
     Sim_set_option::Tune::perf_g,
     "d"},
    {"tune.fence",
     "auto", Sim_set_option::Kind::fence,
     "legacy generated-driver module fence (auto|none|N); accepted for configuration compatibility", Sim_set_option::Stage::codegen,
     Sim_set_option::Tune::perf_g,
     "f"},
    {"tune.live_words",
     "auto", Sim_set_option::Kind::num_or_auto,
     "legacy generated-driver live-word budget (auto|N); accepted for configuration compatibility", Sim_set_option::Stage::codegen,
     Sim_set_option::Tune::perf_g,
     "lw"},
    {"tune.backend",
     "auto", Sim_set_option::Kind::backend,
     "llvm|auto selects the native simulator; the removed slop backend reports unsupported", Sim_set_option::Stage::codegen,
     Sim_set_option::Tune::perf_g,
     "be"},
    {"tune.region",
     "auto", Sim_set_option::Kind::tune_mode,
     "off|on|auto — token-region kernels: a register that loads only under a runtime guard (a stage payload under its "
     "token valid, a clock-gate activation) holds while the guard is off, so the ops only it needs become kernels the "
     "simulator calls only while the guard holds, with no change check. on: every region of at least 32 words (gated) "
     "or 64 (ungated); auto: only regions a static cost model expects to pay (none in a small ungated design), and a "
     "design too large for activity gating is gated when its regions cover a large share of it. Speed only: the "
     "simulated values never change (LHD_SIM_LNAST_REGION, a debug override, wins)", Sim_set_option::Stage::codegen,
     Sim_set_option::Tune::manual},
    {"tune.export",
     "", Sim_set_option::Kind::path,
     "legacy generated-driver tuning export path; the native runtime does not produce tuning decisions"},
    {"tune.profile_dir",
     "", Sim_set_option::Kind::path,
     "legacy profile output directory; the native runtime does not write profiler files", Sim_set_option::Stage::run},
    {"tune.profile_stride",
     "0", Sim_set_option::Kind::count,
     "legacy profiling stride; accepted for configuration compatibility", Sim_set_option::Stage::run},
};

// Only speed knobs live under sim.tune.*: every entry there is either a tunable
// knob (a trial-cost class and a tv1 key), a manual speed knob (Tune::manual:
// no tv1 key, the tuner never moves it) or one of the tuner's controls, and
// every tunable knob lives there. A semantic, observability or plumbing knob
// placed under `tune` fails the BUILD, not a test.
consteval bool sim_tune_registry_ok() {
  for (const auto& s : kSimSetOptions) {
    const bool in_tune = s.name.starts_with("tune.");
    const bool control = s.name == "tune.export" || s.name == "tune.profile_dir" || s.name == "tune.profile_stride";
    const bool knob   = s.tune != Sim_set_option::Tune::none;
    const bool manual = s.tune == Sim_set_option::Tune::manual;  // a speed knob outside the tune vector
    if (in_tune != (control || knob) || (control && knob) || (knob && !manual) == s.tv_key.empty()) {
      return false;
    }
    if (knob && s.stage != Sim_set_option::Stage::codegen && s.tune == Sim_set_option::Tune::perf_g) {
      return false;  // a G-class knob regenerates C++: it is a codegen knob by definition
    }
  }
  return true;
}
static_assert(sim_tune_registry_ok(), "sim.tune.* holds only speed knobs (a tv1 key unless manual) plus the tuner controls");

// The `synth.*` command-namespace options (consumed by synth_command -- the
// one-shot compile -> pass.color synth -> pass.abc ->
// pass.opentimer flow --
// not pass labels). Same contract as kSimSetOptions: this array is the single
// source of truth for --set validation, `lhd list options`, and the
// `lhd synth --help` options block. Pass-level tuning still rides the pass
// namespaces (`--set synth.adder=cla`, `--set color.reuse_min_ge=0`, ...).
struct Synth_set_option {
  // `source_only`: a source attribute with no run-wide value; --set is refused.
  enum class Kind { boolean, auto_boolean, tune_mode, file, integer, auto_integer, mapper, source_only };
  std::string_view name;
  std::string_view default_value;
  Kind             kind;
  std::string_view help;
};

// Scoped to the search driver. Ordinary synthesis rejects these settings.
inline constexpr Synth_set_option kClockFallbackOptions[] = {
    {"feedback", "false", Synth_set_option::Kind::boolean, "try BSYN with clock arrivals and control loads predicted by PCRS"},
    {"plan_first", "false", Synth_set_option::Kind::boolean, "rank predicted controls before routing the reference and alternatives"},
    {"optional_gates", "auto", Synth_set_option::Kind::auto_boolean, "compare keep and bypass for register fills (auto enables Pyrope only)"},
    {"split_optional", "false", Synth_set_option::Kind::boolean, "prove independent word choices and try a word bypass"},
    {"split_bits", "false", Synth_set_option::Kind::boolean, "prove independent bit choices and try a partial bypass"},
    {"far_leaf", "false", Synth_set_option::Kind::boolean, "try restoring the farthest eligible clock leaf to the parent"},
    {"fixed_flops", "", Synth_set_option::Kind::file, "hold flop and port locations from this routed trial directory"},
    {"pass_limit", "", Synth_set_option::Kind::integer, "cap BSYN and placement passes across all trials (minimum 4 with plan_first)"},
    {"hold_percent", "1", Synth_set_option::Kind::file, "minimum final hold reserve as a percentage of the critical path delay"},
};

// The technology mappers (abc_cleanup.md section 6): `synth.mapper=<name>` in
// `lhd synth`, `lhd pass <name>` standalone. Every mapper-specific decision of
// the kernel reads this table.
struct Mapper {
  std::string_view name;           // the synth.mapper value and the `lhd pass` subcommand
  std::string_view method;         // its EPRP pass
  std::string_view cache_dir;      // <workdir>/<cache_dir>: its incremental region cache
};
inline constexpr std::string_view kDefaultSynthMapper = "bsyn";
inline constexpr std::string_view kDefaultFanoutMax = "48";
inline constexpr std::string_view kDefaultFanoutResetMax = "32";
inline constexpr std::string_view kDefaultFanoutClockMax = "24";
inline constexpr std::string_view kDefaultChunkAdaptiveAspect = "auto";
inline constexpr std::string_view kDefaultDrShortSearch = "true";
inline constexpr std::string_view kDefaultDrBudgetRetryMult = "4";
inline constexpr std::string_view kDefaultDrSoftSpacing = "true";
inline constexpr std::string_view kDefaultDrCouplingWindowPercent = "5";
inline constexpr std::string_view kDefaultClockGateMinBits = "4";
inline constexpr std::string_view kDefaultBsynSeed = "balanced";
inline constexpr std::string_view kDefaultWareDirect = "auto";
inline constexpr std::string_view kDefaultTimingWindowPercent = "15";
inline constexpr std::string_view kDefaultTimingMaxCellPercent = "15";
inline constexpr std::string_view kDefaultBsynVirtualBuffers = "auto";
inline constexpr std::string_view kDefaultFastCandidates = "auto";
inline constexpr std::string_view kDefaultLocalSizing = "auto";
inline constexpr std::string_view kDefaultFanoutDeadline = "auto";
inline constexpr std::string_view kDefaultPathSize = "auto";
inline constexpr std::string_view kDefaultBsynConeTarget = "0.8";
inline constexpr std::string_view kDefaultBsynAim = "reachable";
inline constexpr std::string_view kDefaultBsynJoin = "25000";
inline constexpr std::string_view kDefaultBsynCriticalBandPercent = "5";
inline constexpr std::string_view kDefaultBsynDelayExponent = "2";
inline constexpr Mapper kMappers[] = {
    { "abc",  "pass.abc",  "abc_cache"},
    {"bsyn", "pass.bsyn", "bsyn_cache"},
};
[[nodiscard]] constexpr const Mapper* find_mapper(std::string_view name) {
  for (const auto& m : kMappers) {
    if (m.name == name) {
      return &m;
    }
  }
  return nullptr;
}
[[nodiscard]] constexpr const Mapper* mapper_of_method(std::string_view method) {
  for (const auto& m : kMappers) {
    if (m.method == method) {
      return &m;
    }
  }
  return nullptr;
}

inline constexpr Synth_set_option kSynthSetOptions[] = {
    {"input_mapped_def", "", Synth_set_option::Kind::file, "use this complete DEF signal netlist as the exact mapped placement implementation"},
    {"input_mapped", "false", Synth_set_option::Kind::boolean,
     "use the compiled technology-cell graph directly, preserving its instance names and masters and skipping coloring and mapping"},
    {"place.tie_low", "", Synth_set_option::Kind::file, "physical constant-zero master selected by the platform"},
    {"place.tie_high", "", Synth_set_option::Kind::file, "physical constant-one master selected by the platform"},
    {"place.policy.fast", "false", Synth_set_option::Kind::boolean, "freeze resynthesis, sizing and buffer edits after mapping"},
    {"place.policy.no_resynthesis", "false", Synth_set_option::Kind::boolean, "defer placement-triggered remapping"},
    {"place.policy.no_sizing", "false", Synth_set_option::Kind::boolean, "defer drive and master changes"},
    {"place.policy.no_buffer_edits", "false", Synth_set_option::Kind::boolean, "preserve the buffer network"},
    {"place.gui.explore.scorer", "", Synth_set_option::Kind::file, "trusted PlaceReasoner validation script for the current benchmark task"},
    {"place.gui.explore.flow", "", Synth_set_option::Kind::file, "PlaceReasoner-Beta checkout for T4 validation"},
    {"place.gui.explore.openroad", "openroad", Synth_set_option::Kind::file, "OpenROAD executable for T4 validation"},
    {"place.gui.explore.heavy_jobs", "1", Synth_set_option::Kind::integer, "maximum concurrent repair/validation explorations within the exploration share"},
    {"place.gui.explore.queue", "8", Synth_set_option::Kind::integer, "maximum pending background placements waiting for admission"},
    {"place.gui.explore.open", "12", Synth_set_option::Kind::integer, "maximum open exploration results per GUI session"},
    {"place.gui.explore.threads", "1", Synth_set_option::Kind::integer,
     "CPU shares per spawned background evaluator, bounded by lhd.jobs with one share reserved for main"},
    {"place.gui.explore.jobs", "2", Synth_set_option::Kind::integer, "maximum concurrent background replay evaluators within lhd.jobs"},
    {"place.gui.explore.worker", "auto", Synth_set_option::Kind::file, "T1 evaluator selection: auto, snapshot or replay"},
    {"place.gui.explore.memory_gb", "auto", Synth_set_option::Kind::file,
     "resident-memory limit per admitted evaluator process tree in GiB; auto = the session budget"},
    {"place.gui.explore.session_memory_gb", "auto", Synth_set_option::Kind::file,
     "aggregate RSS budget for the main evaluator, controller and all their descendants in GiB; auto = half the host or cgroup RAM"},
    {"place.gui.explore.disk_gb", "4", Synth_set_option::Kind::file, "private scratch disk limit per evaluator in GiB"},
    {"place.gui.explore.history_gb", "0.015625", Synth_set_option::Kind::file,
     "closed exploration detail budget in GiB (16 MiB); older entries retain compact metrics"},
    {"place.gui.explore.timeout.t1", "auto", Synth_set_option::Kind::file, "wall deadline for t1 workers in seconds; auto = gui.explore.timeout"},
    {"place.gui.explore.timeout.t2", "auto", Synth_set_option::Kind::file, "wall deadline for t2 workers in seconds; auto = gui.explore.timeout"},
    {"place.gui.explore.timeout.t3", "auto", Synth_set_option::Kind::file, "wall deadline for t3 workers in seconds; auto = gui.explore.timeout"},
    {"place.gui.explore.timeout.t4", "auto", Synth_set_option::Kind::file, "wall deadline for t4 workers in seconds; auto = gui.explore.timeout"},
    {"place.gui.explore.timeout.foreground", "auto", Synth_set_option::Kind::file, "wall deadline for foreground workers in seconds; auto = gui.explore.timeout"},
    {"place.gui.explore.timeout.region", "auto", Synth_set_option::Kind::file, "wall deadline for region workers in seconds; auto = gui.explore.timeout"},
    {"place.gui.explore.timeout", "600", Synth_set_option::Kind::integer, "maximum elapsed seconds for a replay exploration"},
    {"place", "false", Synth_set_option::Kind::boolean, "place mapped cells with native DREAMPlace before final STA"},
    {"lef", "", Synth_set_option::Kind::file, "comma-separated LEF files, technology first, then cells and macros (required for placement)"},
    {"place.mode", "full", Synth_set_option::Kind::file, "full: legalize/detail and emit DEF; gp: approximate global placement, no DEF"},
    {"place.utilization", "0", Synth_set_option::Kind::file,
     "total cell and hard macro area / generated core area, in (0,1). Default 0 searches growable cores with legroute enabled, "
     "from area_search.start between area_search.min and area_search.max, at most area_restarts placements. "
     "Without core search, the implicit estimate is 0.30"},
    {"place.tune", "auto", Synth_set_option::Kind::tune_mode,
     "automatic core search: auto keeps a working utilization or density, on searches the configured range again, off ignores and leaves place_search.txt unchanged"},
    {"place.learn", "auto", Synth_set_option::Kind::tune_mode,
     "auto learns on cold placement and reuses compatible lessons, on remeasures and saves calibration, off ignores both; "
     "auto and on also follow the adjustments in place_difficulties.json of the workdir"},
    {"place.spread", "", Synth_set_option::Kind::file,
     "synthesis colors, separated by commas, whose cells ask for one more site on each side in the global placement; all of "
     "them together get 1% of the movable cell area, or each up to 5% of its own while a core search plans the macros again. "
     "place_difficulties.json names the colors in crowded places"},
    {"place.learn.work_percent", "75", Synth_set_option::Kind::file,
     "automatic placement learning budget as a percentage of estimated synthesis and placement work, excluding global routing. "
     "Values above 100 allow extended comparisons. A trial that starts finishes. Zero disables placement trials"},
    {"place.learn.trials", "4", Synth_set_option::Kind::integer,
     "explicitly set to override the estimated work budget with a maximum trial count including the control (1..4, 0 disables). "
     "Also bounds the alternatives per chunk. An explicit count includes placements of fewer than 40 iterations"},
    {"place.learn.iterations", "500", Synth_set_option::Kind::integer,
     "GP iteration cap per solve of a trial (1..10000), also bounded by the requested stage length. Unset uses 1500 for large densely "
     "connected macro banks. The last placement of the cells starts from the selected trial"},
    {"place.learn.color_density", "auto", Synth_set_option::Kind::file,
     "auto tries per-color density within the trial budget, without macros to arrange only when the control lacks room. local and replan "
     "always compare. local keeps each chunk's area, replan redistributes area across chunks. sample tests local targets on a subset "
     "of each color using the short global route. off skips density trials"},
    {"place.learn.area_inverters", "0", Synth_set_option::Kind::file,
     "soft die area budget in minimum inverter footprints. Within budget, optimize setup even after meeting the clock (0 disables)"},
    {"place.learn.extra", "0", Synth_set_option::Kind::integer, "additional neighboring targets with place.learn=on (0..32), bounded by place.area_restarts"},
    {"place.area_search", "false", Synth_set_option::Kind::boolean, "INTERNAL: core search state, set by the driver: failures go back to the search"},
    {"place.area_search.start", "0.8", Synth_set_option::Kind::file, "core search: the first utilization tried"},
    {"place.area_search.min", "0.25", Synth_set_option::Kind::file, "core search: the lowest utilization considered"},
    {"place.area_search.max", "0.99", Synth_set_option::Kind::file, "core search: the highest utilization considered"},
    {"place.area_search.tolerance", "0.02", Synth_set_option::Kind::file, "core search: stop when the routable and failing utilizations are this close"},
    {"place.area", "fixed", Synth_set_option::Kind::file,
     "fixed: place in the whole given core; auto: an imported floorplan's core places in the smallest region (rows "
     "clipped to a sub-rectangle) that still routes, bisected with placement + legroute global-route probes "
     "(generated cores: use place.utilization=0)"},
    {"place.area.min_fraction", "0.5", Synth_set_option::Kind::file, "area=auto: the smallest region area / core area tried"},
    {"place.area.max_utilization", "0.9", Synth_set_option::Kind::file, "area=auto: ceiling of standard-cell area / (region area - macro area)"},
    {"place.area.tolerance", "0.03", Synth_set_option::Kind::file, "area=auto: stop when routable and failing fractions are this close"},
    {"place.area.probes", "4", Synth_set_option::Kind::integer, "area=auto: placements after the full-core reference"},
    {"place.area.overflow_slack", "0.05", Synth_set_option::Kind::file, "area=auto: a region routes with overflow tracks <= reference x (1 + slack) + floor"},
    {"place.area.overflow_floor", "0.001", Synth_set_option::Kind::file, "area=auto: overflow allowance per signal net"},
    {"place.area.anchor", "io", Synth_set_option::Kind::file, "area=auto: region center, io (pin centroid) or center"},
    {"place.area.oracle", "legroute", Synth_set_option::Kind::file, "area=auto: routability oracle, legroute or rudy"},
    {"place.mesh_variant", "0", Synth_set_option::Kind::integer, "INTERNAL: restart-loop state the driver sets (the legroute regional retry was removed)"},
    {"place.area_restarts", "12", Synth_set_option::Kind::integer,
     "placements at a lower utilization (core growth: legroute, or a generated core whose cells or macros do not "
     "legalize) before stopping"},
    {"place.legroute.area_restarts", "1", Synth_set_option::Kind::integer,
     "with legroute and allow_increase_area on a generated core: core growths the plan's leftover routing overflow "
     "may ask for; after that the best measured round goes to the terminal legalizer with its overflow reported"},
    {"place.legroute.pre_growth", "false", Synth_set_option::Kind::boolean,
     "before a routing-driven growth request, check the selected frame at real capacity and try one bounded local repair "
     "when timing allows. Keep the original restart on failure"},
    {"place.legroute.continue_on_failure", "false", Synth_set_option::Kind::boolean,
     "with legroute and route: when the global router fails (after the gate's rounds and core growths "
     "the plan still has overflow, nets it did not connect, or a gcell over a real capacity: route use, cell density, "
     "pins, hard pins) the flow stops before the detailed route with error class unroutable (exit 13), naming "
     "place/legroute_plan_selection.json and the worst gcells; the placement DEF and the gate report are still written. "
     "true: try to see what happens, for debugging, not the default: route the placement anyway (the report is still "
     "written); the late realization (virtual_buffers.after_gr, clock.tree.after_gr) builds on that round as well when "
     "every net has a global route"},
    {"place.legroute.repair", "3", Synth_set_option::Kind::integer,
     "with legroute and verdict=real: when the verdict plan fails only on gcells over a real pin or cell-density "
     "capacity (no overflow, every net connected, no hard-pin gcell over), at most this many local repair passes: each "
     "moves cells of the selected round out of those gcells (up to repair_moves cells, each to the nearest gcell within "
     "repair_reach, or 4 times that when none is, that has at least 3/4 of its sites free and stays within both capacities) and measures the verdict plan again; "
     "0: no repair (the flow stops as before)"},
    {"place.legroute.repair_moves", "20000", Synth_set_option::Kind::integer, "with legroute.repair: the cells one repair pass may move (0: no repair)"},
    {"place.legroute.repair_reach", "8", Synth_set_option::Kind::integer, "with legroute.repair: the gcells (Chebyshev distance) a repaired cell may move"},
    {"place.legroute.rescue_pops", "1600000", Synth_set_option::Kind::integer,
     "with legroute and verdict=real: the verdict plan searches each net still without a route because its maze ran "
     "out of plan.net_pops once more with this many pops (deterministic; over-limit edges stay open and any overflow is "
     "counted); 0: none"},
    {"place.legroute.verdict", "real", Synth_set_option::Kind::file,
     "with legroute: real | comfort, the global route the stop judges. real: one extra plan at real "
     "capacity (capacity_model=real, global_rip_window>=1, routed share = real_share) on the selected placement decides "
     "whether the global router failed; the gate's comfort plan, which steers the rounds and core growth, is still "
     "reported (legroute_plan_selection.json comfort_failure). comfort: the steering plan's own overflow decides"},
    {"place.legroute.verdict_frame", "gate", Synth_set_option::Kind::file,
     "with legroute and route: gate | legal, the frame the stop judges. gate: the gate's own frame "
     "(place.legroute.verdict). legal: the frame the router gets, with a legal site for every cell (as dr.sites_first): one "
     "plan at real capacity on that placement decides; overflow tracks, nets not connected or a gcell over 100% "
     "stop before pass 0 (error class unroutable, route/legal_verdict.json with both frames); the gate's verdict is "
     "then reported only, and the macro margins never open for cells other than late buffers"},
    {"place.legroute.short_demand", "0.85", Synth_set_option::Kind::file,
     "with legroute: the plan is short of tracks when in both directions the routed demand over capacity (whole grid, "
     "the selected plan round) is at least this and short_edges of the direction's gcell edges overflow (or a tenth of "
     "the nets has no route)"},
    {"place.legroute.short_edges", "0.05", Synth_set_option::Kind::file,
     "with legroute: the share of a direction's gcell edges over their limit from which the plan is short of tracks "
     "(with short_demand)"},
    {"place.area_step", "0.92", Synth_set_option::Kind::file, "core growth: the utilization is multiplied by this per step"},
    {"place.allow_increase_area", "true", Synth_set_option::Kind::boolean,
     "a generated core (no die/core/floorplan given) may grow: placement restarts at a lower utilization when its "
     "cells or macros do not legalize, and with legroute also when the plan rounds leave routing overflow"},
    {"place.aspect", "1", Synth_set_option::Kind::file, "generated core width / height"},
    {"place.core_margin_tracks", "auto", Synth_set_option::Kind::file,
     "generated frame only: tracks between the core rows and the die edge on every side (ORFS CORE_MARGIN), rounded up "
     "to whole sites/rows; auto = six row heights. The native power grid always keeps at least one site/row"},
    {"place.die", "", Synth_set_option::Kind::file,
     "fixed generated die as xl,yl,xh,yh microns (ORFS DIE_AREA); empty derives it from utilization/aspect; "
     "without place.core the core equals the die"},
    {"place.core", "", Synth_set_option::Kind::file,
     "fixed generated core as xl,yl,xh,yh microns (ORFS CORE_AREA), snapped inward to the site/row grid; "
     "utilization and aspect then do not apply"},
    {"place.watchdog_s", "86400", Synth_set_option::Kind::file,
     "wall seconds the placement work of one run may take before the run FAILS (exit 124) with an error naming the "
     "stage and its counters (work steps, SAT conflict limit). A livelock guard only: no placement step stops early or "
     "changes a result on elapsed time; 0 is off"},
    {"place.density", "0.5", Synth_set_option::Kind::file,
     "soft standard-cell density after macro reservations. With automatic utilization, a positive value seeds the search; omitted or 0 follows utilization"},
    {"place.snapshots", "false", Synth_set_option::Kind::boolean, "save physical GP coordinates before legalization"},
    {"place.gui.break", "", Synth_set_option::Kind::file,
     "--gui: comma-separated locations where the flow stops every time it reaches them, like the socket's break command: fp, "
     "macro, macro_legalize, final, legalize, edit, route, post_cts. Empty: no breakpoints, the flow runs on its own. To hold "
     "before anything moves: fp for the chunked flow (it comes first), macro for the whole-design flow, final for a design "
     "without macros. legalize and edit are reached only with synth.place.legalize=true; route, the end of placement, only "
     "without it (the default, where legalization is handed to the router); post_cts only with the native clock tree. A "
     "location these options never reach is refused at startup. Whether the design reaches fp, macro, macro_legalize, final "
     "or post_cts is known only while it runs: they are armed (macro_legalize and post_cts with a warning), and the socket's "
     "info_break says whether each was reached"},
    {"place.gui.tbreak", "", Synth_set_option::Kind::file,
     "--gui: like synth.place.gui.break, but each location stops the flow only the next time it is reached, like the "
     "socket's tbreak command. tbreak=macro holds a run before anything moves and lets later macro rounds run through. A "
     "location in both lists is refused"},
    {"place.window.move", "", Synth_set_option::Kind::file,
     "NAME,X_UM,Y_UM: move a placed macro and redo only the area around it (--from final_plan.clock_tree)"},
    {"place.window.apply", "true", Synth_set_option::Kind::boolean, "false: the matched control of place.window.move (same box and steps, the macro stays)"},
    {"place.window.margin_tracks", "16", Synth_set_option::Kind::file, "margin around the macro's old and new footprints"},
    {"place.window.iterations", "1", Synth_set_option::Kind::integer, "local global-placement cap in the box (1 iteration before legalization by default)"},
    {"place.window.unbuffer", "false", Synth_set_option::Kind::boolean, "remove earlier repair buffers inside the box first"},
    {"place.window.rounds", "2", Synth_set_option::Kind::integer, "sizing and buffer-tree repair rounds inside the box"},
    {"place.gui.poll", "10", Synth_set_option::Kind::integer, "--gui: GP iterations between polls of the interactive session (1..20)"},
    {"place.gui.replay", "", Synth_set_option::Kind::file,
     "replay a --gui action trace (JSONL) in batch: the recorded moves and unpins are applied at the same phase and GP iteration, with no browser"},
    {"place.gui.video", "", Synth_set_option::Kind::file,
     "replay only: write one PNG per frame to <path>.frames/ (or <path> when it is a directory) and an .mp4 with ffmpeg when <path> ends in .mp4 and ffmpeg is on the PATH"},
    {"place.gui.timing_budget", "10", Synth_set_option::Kind::integer,
     "--gui: percent of wall time the page may spend refreshing WNS/TNS from the solver's current positions (0: only on request and after a released edit)"},
    {"place.gui.history_every", "50", Synth_set_option::Kind::integer,
     "--gui: GP iterations between the timeline's placement snapshots (gates and checkpoints always record one); smaller scrubs finer, larger uses less memory"},
    {"place.gui.history_gb", "0.25", Synth_set_option::Kind::file,
     "--gui: memory in GiB for the timeline's per-poll placement snapshots; beyond it the older ones are thinned"},
    {"place.gui.min_iters", "20", Synth_set_option::Kind::integer, "--gui: minimum extra GP iterations when run follows a finished GP"},
    {"place.cohesion", "0", Synth_set_option::Kind::file, "soft synthesis-color cohesion coefficient in inverse microns; zero disables"},
    {"place.centroid_strength", "0.1", Synth_set_option::Kind::file,
     "pull, in inverse microns, of a centroid record of the placement hints that has no strength of its own"},
    {"place.halo_tracks", "auto", Synth_set_option::Kind::file,
     "non-CORE macro clearance per side: auto = 10 placement-row heights, or H / X,Y tracks (site/row rounded up); buffers of the "
     "global route, the clock tree and hold repair may stand in it, other cells once the global route is short of room"},
    {"place.macro.channel_tracks", "auto", Synth_set_option::Kind::file,
     "minimum clear spacing between two macro bodies: auto = largest minimum metal spacing of the layers macros "
     "obstruct (at least one manufacturing grid), or X / X,Y tracks rounded up only to the manufacturing grid; "
     "macro pairs keep max(channel, both halos); macro.pdn may raise it"},
    {"place.macro.fixed_access", "tracks", Synth_set_option::Kind::file,
     "pins of a macro that the floorplan fixes: tracks = a signal pin that no routing track crosses is an error, "
     "any = the macro keeps its place and a warning counts such pins (the router must reach a pin beside the tracks)"},
    {"place.macro.pdn", "auto", Synth_set_option::Kind::file,
     "power-grid aware macro spacing from the technology profile's PDN strategy: gap = channel at least the "
     "any-phase strap requirement, align = the aligned requirement with macro edges snapped onto the strap lattice "
     "(when the frame admits it), off = metal-spacing channel only; gap/align are strict (legalization failure is an "
     "error); auto = gap, degrading to align then off when the macros cannot be legalized (QoR macro_pdn.used_level)"},
    {"place.macro.pdn_origin", "core", Synth_set_option::Kind::file,
     "strap grid origin for macro.pdn alignment: core (row core lower-left) or X,Y microns in the placement frame"},
    {"place.macro.edge_snap_tracks", "auto", Synth_set_option::Kind::file,
     "after native macro legalization, slide macros toward their nearest core edge across slivers of at most this "
     "width: off, auto (one tenth of the core extent per axis where the cells fill a fifth of the free area, else nothing), "
     "or X / X,Y tracks; keeps halo, channel and legality"},
    {"place.macro.slivers", "true", Synth_set_option::Kind::boolean,
     "after native macro legalization, close any clear sliver narrower than the clearance it faces (macro bodies "
     "under 2x their spacing max(channel, 2*halo) apart, or a body under 2x halo from the core edge) by sliding the "
     "macro toward its core edge onto its track lattice; a channel between two faces that both have signal pins stays"},
    {"place.macro.row_strip_tracks", "auto", Synth_set_option::Kind::file,
     "with a technology profile that cuts placement rows around macros at handoff, macro-to-macro spacing on both axes is at "
     "least 2x that halo plus this usable strip, so the channel rows left downstream can hold CTS and repair buffers (half of "
     "it remains between a macro and the core edge): auto (twice the placement halo on that axis), 0 (off) or X tracks; "
     "degrades to the plain spacing when the macros cannot fit the core"},
    {"place.macro.refine.rounds", "0", Synth_set_option::Kind::file,
     "after native macro legalization (edge snap, dead-space collapse), resume macro-stage GP for refine.iterations "
     "steps with the macros movable and legalize again, this many times; 0 disables it"},
    {"place.macro.refine.iterations", "30", Synth_set_option::Kind::file, "GP steps of each place.macro.refine.rounds burst"},
    {"place.macro.dead_space", "off", Synth_set_option::Kind::file,
     "dead space left by macro planning: off; metric (report macro_dead_space in QoR only); auto (metric plus a "
     "collapse pass after the edge snap that slides macros or aligned macro columns/rows into dead pockets, notches "
     "and corners within a 2% macro-net HPWL budget); or key=value,... (metric, collapse, narrow=tracks|auto, pocket=, "
     "cells=, hpwl=, move_hpwl=, moves=, grid=)"},
    {"place.channel_refine", "true", Synth_set_option::Kind::boolean,
     "refine crowded channels at the macro handoff, adapt inherited cell halos, and retry limited GR repairs"},
    {"place.cell_halo_tracks", "", Synth_set_option::Kind::file,
     "optional final-cell clearance around fixed macros: H or X,Y tracks; empty inherits place.halo_tracks; "
     "each axis must not exceed place.halo_tracks; macro placement and macro-to-macro spacing retain place.halo_tracks; the late buffers "
     "that place.halo_tracks admits may stand in it as well"},
    {"place.chunk.route_layers", "", Synth_set_option::Kind::file, "inclusive LEF routing range for chunk track estimates and IO slots, e.g. M2:M7"},
    {"place.io.spread", "false", Synth_set_option::Kind::boolean,
     "try wider track spacing and corner margins on automatic top-level pins and chunk IO contracts"},
    {"place.io.macro_detour", "true", Synth_set_option::Kind::boolean,
     "automatic top-level pins pay the detour around hard macros between the pin and its logic, so pins avoid edge stretches a macro shadows"},
    {"place.chunk.area_weight", "0", Synth_set_option::Kind::file, "weight of physical area versus worker memory in target-home partitioning, from 0 to 1"},
    {"place.chunk.adaptive_aspect", kDefaultChunkAdaptiveAspect, Synth_set_option::Kind::auto_boolean,
     "auto enables adaptive tiles for mapped worker frames and large full-flow designs. Allow up to 8:1 when padded memories and the logic margin fit"},
    {"place.chunk.shape_rank", "0", Synth_set_option::Kind::integer, "choose a distinct feasible frame by its coarse wirelength rank"},
    {"place.chunk.target", "0", Synth_set_option::Kind::integer,
     "requested placement homes (0 uses the memory budget). Keep whole colors and repeated groups together when possible. "
     "The worker memory limit can require more homes"},
    {"place.chunk.connectivity", "true", Synth_set_option::Kind::boolean, "grow memory-sized worker homes along nets connecting pairs of colors or macros"},
    {"place.chunk.repeated_scopes", "false", Synth_set_option::Kind::boolean,
     "try separate homes for similar siblings even when the design fits one worker. Set false explicitly to disable automatic sibling detection"},
    {"place.chunk.pack_scopes", "false", Synth_set_option::Kind::boolean,
     "pack hierarchy-ordered colors and macros into memory-sized worker homes across scope boundaries"},
    {"place.chunk.only", "", Synth_set_option::Kind::file, "physical home ID to project and place in export or feedback mode; default: all homes"},
    {"place.chunk.run", "flow", Synth_set_option::Kind::file,
     "flow runs full placement, feedback places isolated homes, export writes standalone jobs, frames writes mapped workers after macro planning, local runs a worker with a fixed floorplan"},
    {"place.chunk.clock", "", Synth_set_option::Kind::file,
     "for a local worker at global_router, collect saves the stable signal frame for unified PCRS, or supply the selected worker schedule file"},
    {"place.chunk.seed_detail", "true", Synth_set_option::Kind::boolean,
     "run detailed swaps in chunk workers when synth.place.legalize=true; FP seeds and chunk macro runs skip cell detail"},
    {"place.chunk.seed_cache", "off", Synth_set_option::Kind::file,
     "off|exact|translate: keep each chunk's finished local placement in <workdir>/chunk_seed_cache, keyed by what the chunk contains and stored relative to its box, so a chunk that was only moved or reshaped is replaced instead of placed again (exact: also needs the same boundary contacts; translate: keeps the interior when they moved). Not for byte-identical replays"},
    {"place.chunk.profile", "", Synth_set_option::Kind::file, "shared JSON history of observed placement peaks; default: place_memory.json in the workdir"},
    {"place.chunk.require_fit", "false", Synth_set_option::Kind::boolean,
     "guard whole-flow admission; default on for independent workers with a positive budget (check estimate and RSS)"},
    {"place.fp", "auto", Synth_set_option::Kind::file,
     "auto|true|chunks: plan chunks of whole colors and their macros; false: bypass; centroid: experimental centroid GP"},
    {"place.fp.auto.share", "0.2", Synth_set_option::Kind::file,
     "fp=auto: minimum share of flop+memory area inside one group of matching sibling copies (0..1)"},
    {"place.fp.auto.min_copies", "2", Synth_set_option::Kind::integer, "fp=auto: minimum matching copies in a group (at least 2)"},
    {"place.fp.auto.min_copy_share", "0.02", Synth_set_option::Kind::file,
     "fp=auto: each copy's own minimum share of flop+memory area, so tiny repeated helpers never add up (0..1)"},
    {"place.fp.auto.candidates", "true", Synth_set_option::Kind::boolean,
     "fp=auto: count only repeated groups the floorplan stage can center (more than fp.min_macros memories per copy and "
     "fp.min_copies copies)"},
    {"place.fp.auto.tolerance", "0.05", Synth_set_option::Kind::file, "fp=auto: relative flop-count and memory-area mismatch still matching two copies (0..1)"},
    {"place.final", "true", Synth_set_option::Kind::boolean, "after floorplan/macro placement, fix macros and place cells without centroid anchors"},
    {"place.final.iterations", "0", Synth_set_option::Kind::integer, "final cell GP cap; zero uses place.iterations"},
    {"place.row_patterns", "", Synth_set_option::Kind::file,
     "bottom-up row access by master, e.g. REG=HV,BANK=HVH (horizontal on the first site row, vertical on the next)"},
    {"place.legalize", "false", Synth_set_option::Kind::boolean,
     "enable pre-route standard-cell legalization and detail in the final placement stage (native row legalization includes Abacus); routing otherwise owns the sites"},
    {"place.fp.snap", "true", Synth_set_option::Kind::boolean, "snap floorplan centroid targets; false freezes the original GP means"},
    {"place.fp.iterations", "1500", Synth_set_option::Kind::integer, "floorplan GP cap; zero uses place.iterations"},
    {"place.fp.timing_interval", "50", Synth_set_option::Kind::integer,
     "FP-only RC/STA and net-weight checkpoint interval; 0 disables checkpoints including FP resize"},
    {"place.fp.timing_movement", "0", Synth_set_option::Kind::file,
     "FP timing RMS movement threshold in bins; 0 uses fixed intervals, positive uses the timing_max_updates budget"},
    {"place.fp.timing_max_updates", "10", Synth_set_option::Kind::integer,
     "maximum movement-triggered FP timing updates including the final cap sample (at least 2); fixed cadence is unaffected"},
    {"place.fp.timing_after_density", "false", Synth_set_option::Kind::boolean,
     "defer FP RC/STA and repair until GP overflow meets its stop threshold; always evaluate the iteration cap"},
    {"place.fp.minimum", "3000", Synth_set_option::Kind::file, "candidate minimum equivalent physical cell area"},
    {"place.control_ports", "", Synth_set_option::Kind::file,
     "optional comma-separated clock/reset root-port override; absent uses synthesis and Liberty/LEF metadata"},
    {"place.pcrs", "true", Synth_set_option::Kind::boolean,
     "rebuild every reset distribution "
     "(reset-role nets and asynchronous clear/preset pins) as one balanced tree per (reset root, clock domain), at most "
     "synth.fanout.reset_max loads per driver (0 inherits synth.fanout.max), timed and repaired as ordinary data. false: no pcrs (the legacy buffer tree, outside "
     "timing)"},
    {"clock.audit", "false", Synth_set_option::Kind::boolean,
     "write per-pin propagated clock, pulse width, setup and hold coverage after detailed routing to route/clock_audit.json"},
    {"clock.preview", "false", Synth_set_option::Kind::boolean,
     "stop at the provisional PCRS tree and report predicted clock checks and the limiting path before routing"},
    {"clock.report", "false", Synth_set_option::Kind::boolean,
     "write the mapped hierarchy clock structure and RTL feedback to pcrs_clock_structure.json and include BSYN gate timing in the result"},
    {"clock.source_names", "false", Synth_set_option::Kind::boolean,
     "preserve definition-local names of anonymous registers on the private synthesis copy, including ungated controls"},
    {"clock.fixed_outputs", "", Synth_set_option::Kind::file,
     "fixed flop frame only: JSON map of direct output ports to instance:pin in the seed DEF, requires clock.report"},
    {"clock.tree", "false", Synth_set_option::Kind::boolean, "build the physical PCRS clock. Routing an automatic floorplan enables it unless explicitly disabled. See clock.tree.after_gr for scheduling"},
    {"clock.tree.retained_reach_tracks", "512", Synth_set_option::Kind::file,
     "tracks: a retained clock sink (one kept on its existing source to see its gate's edge) farther than this from the "
     "source joins the tree as an ordinary sink; 0 keeps every retained sink on the source"},
    {"clock.tree.initial", "false", Synth_set_option::Kind::boolean,
     "with clock.tree: build a first clock tree before timing-driven placement and repair, so those steps see a "
     "propagated clock; false (the default) times them with an ideal clock and builds the tree once, before final "
     "legalization"},
    {"clock.tree.source_fork", "false", Synth_set_option::Kind::boolean,
     "let a characterized clock source drive several buffer branches directly when it meets limits and saves insertion delay"},
    {"clock.tree.leaf_pull", "0", Synth_set_option::Kind::file,
     "pull, in inverse microns, of the centroid PCRS forms around each clock leaf group during final cell GP (the same unit as "
     "synth.place.centroid_strength); zero forms none"},
    {"clock.tree.leaf_pull_reach_tracks", "0", Synth_set_option::Kind::file,
     "with clock.tree.leaf_pull: a flop farther than this (tracks, Manhattan) from the median centre of its leaf group is "
     "left out of that group's pull, so the next regrouping places it with nearer flops; 0 keeps every member"},
    {"clock.tree.leaf_pull_min", "0", Synth_set_option::Kind::integer,
     "with clock.tree.leaf_pull: a leaf group of fewer flops merges into the nearest group of its gating domain (within "
     "leaf_pull_reach_um when set, and within leaf_pull_max); 0 disables"},
    {"clock.tree.leaf_pull_max", "0", Synth_set_option::Kind::integer,
     "with clock.tree.leaf_pull: most flops of one leaf-pull group; a larger group keeps its nearest members; 0: no bound"},
    {"clock.tree.gate_pull", "2", Synth_set_option::Kind::file,
     "pull, in inverse microns, of one centroid per clock gate (an ICG, or a discrete gate and its latch) with the flops it "
     "clocks, from the netlist, active from the start of final cell GP (the same unit as clock.tree.leaf_pull); 0 forms none. "
     "Needs clock.tree (without it the default is off)"},
    {"clock.tree.gate_pull_max", "0", Synth_set_option::Kind::integer,
     "with clock.tree.gate_pull: a gate clocking more flops than this forms no centroid; 0: no bound"},
    {"clock.tree.hold_area_inverters", "0", Synth_set_option::Kind::file,
     "pre-route area budget in minimum inverter footprints for buffers inserted to repair hold after native clock synthesis"},
    {"clock.tree.hold_batch", "false", Synth_set_option::Kind::boolean,
     "with clock.tree.hold_area_inverters > 0: repair hold in up to four timed rounds of delay-cell chains, each sized by the "
     "endpoint's hold deficit and bounded by the setup slack of the delayed pins, in front of the failing endpoints or on a "
     "net whose whole fanout (three levels) ends at failing endpoints; false: one timing per clock-buffer insertion"},
    {"clock.tree.hold_area_frac", "0", Synth_set_option::Kind::file,
     "with clock.tree.hold_area_inverters > 0: also cap the hold buffers' area at this fraction of the placed standard-cell area "
     "(0 to 1; 0: the absolute budget alone)"},
    {"clock.tree.hold_max_cells", "0", Synth_set_option::Kind::integer, "with clock.tree.hold_area_inverters > 0: most hold buffers inserted (0: no count cap)"},
    {"place.pcrs.reset_follow_sinks", "false", Synth_set_option::Kind::boolean,
     "with the timed clock search (clock.tree.windows or clock.tree.balance): reset-pipeline flops (pass.pcrs) take their own clock "
     "leaves, delayed to the earliest clock arrival of the flops their Q reaches (behind a clock gate too), exempt from "
     "clock.tree.skew_period_fraction and kept when timing improves; false: ordinary sinks of their clock net"},
    {"clock.tree.hold_target_percent", "0", Synth_set_option::Kind::file,
     "with clock.tree.hold_batch: hold slack as a percentage of the critical path delay the repair aims for at each endpoint (a margin over the placement "
     "estimate), also kept as setup slack at every repaired endpoint"},
    {"clock.tree.gate_clone_trials", "0", Synth_set_option::Kind::integer,
     "maximum local gate copies to time at existing flop leaves, preserving other leaf groups"},
    {"clock.tree.gate_raise_trials", "0", Synth_set_option::Kind::integer,
     "maximum gated subtrees to try feeding before distribution where all downstream sinks share the gate"},
    {"clock.tree.gated_leaves", "0", Synth_set_option::Kind::integer,
     "maximum private integrated gates to fit as local leaves before balancing their parent tree (0 disables)"},
    {"clock.tree.gate_copies", "1", Synth_set_option::Kind::integer,
     "maximum private leaf groups to try copying per donor with clock.tree.gated_leaves, in decreasing distance from the donor"},
    {"clock.tree.gate_leaf_trials", "0", Synth_set_option::Kind::integer,
     "maximum integrated clock gate outputs to time as direct drivers of local flop groups"},
    {"clock.tree.gate_merge_trials", "0", Synth_set_option::Kind::integer,
     "maximum integrated clock gate survivor choices to time across adjacent pairs; each accepted merge saves area and meets endpoint constraints"},
    {"clock.tree.skew_rounds", "0", Synth_set_option::Kind::integer,
     "maximum useful-skew rounds to repair setup and hold failures with discrete clock-leaf drive changes"},
    {"clock.tree.skew_period_fraction", "0.05", Synth_set_option::Kind::file,
     "maximum change in clock arrival at each sink during automatic useful skew, as a fraction of its period (0 to 1)"},
    {"clock.tree.skew_hold_margin_percent", "auto", Synth_set_option::Kind::file,
     "hold slack to preserve at every checked endpoint as a percentage of the critical path delay (auto uses the fastest legal clock buffer driving one copy of itself, or 0 if none fits)"},
    {"clock.tree.gate_activity", "", Synth_set_option::Kind::file,
     "JSON map from physical clock net name to the fraction of source cycles toggling (0 to 1) for gate trials"},
    {"clock.tree.leaf_schedule", "", Synth_set_option::Kind::file,
     "JSON map from physical sink pins to unsigned drive steps or objects with steps (default 0) and delay_ps"},
    {"clock.tree.rcx", "false", Synth_set_option::Kind::boolean,
     "use placement RCX for PCRS trials and BSYN clock forecasts without writing SPEF (also enabled by timed RCX export)"},
    {"clock.tree.incremental_trials", "true", Synth_set_option::Kind::boolean, "reuse unchanged clock branches and wires during schedule trials"},
    {"clock.tree.balance", "auto", Synth_set_option::Kind::file,
     "balance native clock subtrees toward their effective arrival targets: auto (where timing cannot check the tree, and with "
     "clock.tree.arrival_targets or clock.tree.gated_leaves; elsewhere clock.tree.windows shapes the arrivals), true (by timing where "
     "it can be checked, kept where it cannot), verified (only when timing accepts it) or false"},
    {"clock.tree.balance_bounds", "all", Synth_set_option::Kind::file,
     "the bounds a timed balanced clock tree must also meet beyond no setup regression: all (no sink arrival moves more than "
     "skew_period_fraction of the period, no hold slack below its margin, no hold TNS loss), hold (the arrival bound is "
     "dropped: balancing exists to move arrivals) or setup (only setup decides; hold is left to the hold repair)"},
    {"clock.tree.arrival_targets", "", Synth_set_option::Kind::file, "JSON object of sink pin names with insertion_ps and wanted_ps"},
    {"clock.tree.rc_fit", "", Synth_set_option::Kind::file, "routed clock RC calibration profile from clock_rc_fit"},
    {"clock.tree.leaf_fanout", "auto", Synth_set_option::Kind::file, "maximum native clock group size (2 to 30). auto inherits fanout.clock_max"},
    {"clock.tree.leaf_radius_tracks", "0", Synth_set_option::Kind::file, "maximum native clock leaf radius in tracks (0 disables)"},
    {"clock.tree.trunk_drive_steps", "all", Synth_set_option::Kind::file,
     "faster legal drivers for each native clock stage above the leaves: all (as many as help), or 0 to 64 (0 keeps the smallest)"},
    {"clock.tree.cells", "all", Synth_set_option::Kind::file,
     "the Liberty buffer or inverter masters that the clock tree may use: a comma-separated list, all for every eligible buffer, or marked "
     "(also an empty value) for the buffers that the libraries mark for clocks, or every eligible buffer when they mark none"},
    {"clock.tree.layers", "auto", Synth_set_option::Kind::file,
     "routing layers whose RC, averaged by direction, is the native clock wire RC: auto (the two highest layers the wire_rc file characterizes), a range like M6-M7, a list like M4,M6, or empty for the platform's set_wire_rc -clock"},
    {"clock.tree.max_slew_percent", "0", Synth_set_option::Kind::file,
     "largest estimated transition a planned native clock stage may deliver, as a percentage of the critical path delay (0 keeps the library max_transition as the "
     "only bound)"},
    {"clock.tree.source_upsize", "true", Synth_set_option::Kind::boolean,
     "a plain buffer at the root of a gated clock subtree of 64 or more sinks takes the library's strongest buffer with the "
     "same pins"},
    {"clock.tree.bypass_buffers", "true", Synth_set_option::Kind::boolean,
     "plain buffers that synthesis left between a clock source and its sinks go before the native tree is planned, and their "
     "loads join the net that drove them. A buffer the design instantiated, one a constraint names and one in front of a port "
     "stay; false: each keeps its cell and roots a tree of its own"},
    {"clock.tree.source_buffer", "true", Synth_set_option::Kind::boolean,
     "a weak existing clock source (a discrete or integrated gate, a small synthesized buffer) gets a native buffer beside "
     "it when that reaches the domain's root sooner than the source driving the wire itself (an ideal port keeps its wire), and "
     "a clock repeater chain of a given depth is chosen by its delay rather than its area"},
    {"clock.tree.source_root_tracks", "1024", Synth_set_option::Kind::file,
     "a native clock source (port or driving cell) farther than this many tracks from its tree's root drives a new root "
     "buffer, placed on the closest free legal site to the source, and repeaters carry the trunk to the old root (0: off, the "
     "source drives the whole wire)"},
    {"clock.tree.trunk_replant", "false", Synth_set_option::Kind::boolean,
     "with the route handoff: after final legalization's global placement rounds, put each native clock trunk buffer (one "
     "driving another tree buffer) back where the tree planned it, shifted by the mean move of the loads below it, before the "
     "router sites it"},
    {"clock.tree.trunk_fanout", "0", Synth_set_option::Kind::file,
     "most children of a native clock stage above the leaves, 2 to 30 (0: clock.tree.leaf_fanout). A trunk stage with the "
     "leaf limit drives up to leaf_fanout leaves spread over the die on one net"},
    {"clock.tree.fast_trunk", "true", Synth_set_option::Kind::boolean,
     "choose the places and drivers of all native clock stages above the leaves, and the drivers of the leaves (up to "
     "clock.tree.leaf_drive_steps), together: for the least mean arrival of the clock at its pins and a price on the area of the buffers. "
     "A branch then gets a stage of its own where the pins behind the other branches gain more than it loses. A tree that is balanced "
     "(clock.tree.balance) does not use it. false: a stage stands only where the limits of a driver or the reach of a wire ask for one, "
     "and every leaf gets the same drive steps"},
    {"clock.tree.gate_sizes", "false", Synth_set_option::Kind::boolean,
     "with clock.tree.fast_trunk: choose also the size of the cells that are part of the clock network (integrated and discrete clock gates, "
     "inverters, buffers that stay), by the same measure and with what a larger input costs the network in front. A cell that is strong enough "
     "for the pins of its only leaf then drives them without a buffer. A cell that the design instantiated or a constraint names keeps its "
     "size, and synth.place.policy.no_sizing keeps all of them. Not with a search for clock gates (clock.tree.gate_merge_trials, "
     "gate_clone_trials, gate_raise_trials, gate_leaf_trials, gated_leaves). false: they keep the size from synthesis, except for "
     "clock.tree.source_upsize"},
    {"clock.tree.nets", "true", Synth_set_option::Kind::boolean,
     "keep placement edges on synthesized buffer and inverter clock branches up to clock.tree.leaf_fanout, and on the "
     "installed native clock tree, so clock buffers stay with their loads"},
    {"clock.tree.enable_with_gate", "true", Synth_set_option::Kind::boolean,
     "clock balancing treats the enable latch or opposite-edge enable flop of a discrete clock gate as arriving with the "
     "gate's own clock pin (its gating check), so its arm is not padded up to the flops below the gate"},
    {"clock.tree.compact_gate_forks", "true", Synth_set_option::Kind::boolean,
     "move outlying movable gates or phase cells toward their fork when its clock pins cannot share an electrically legal "
     "leaf; a fork still without a common leaf is cut by position in the final build, with a WARNING and the network's "
     "cut_forks"},
    {"clock.tree.score_half_cycle", "false", Synth_set_option::Kind::boolean,
     "clock trials are timed without the endpoints an inverted clock branch reaches (opposite-edge flops, negative latches, "
     "gate enable storage: the fast timer times every sequential pin on the rising edge), instead of leaving the trial "
     "unscored and keeping the balanced tree unverified"},
    {"clock.tree.time_inverted_capture", "false", Synth_set_option::Kind::boolean,
     "score verified rising-launch to inverted-capture paths with the primary clock waveform in PCRS trials; omit ambiguous phase paths"},
    {"clock.tree.schedule", "false", Synth_set_option::Kind::boolean,
     "solve signed setup and hold shifts, try clock gates and leaf drivers of another strength before padding and report per-pin arrival "
     "requests. Includes synth.clock.tree.window_split for the arrival windows, which start from the tree of the schedule. An edit may not "
     "take away the check of a clock pulse or make a pulse fall below its limit"},
    {"clock.tree.windows", "true", Synth_set_option::Kind::boolean,
     "share the slack of slow paths between their neighbours: unless timing accepts a balanced clock tree, a leaf that captures a "
     "failing path (where the clock is out of reach, one slower than 90% of the period in reach) is padded until this path is as "
     "late as the ones the leaf launches, in a few timed rounds. A round is kept "
     "when setup improves. synth.clock.tree.window_hold_loss limits how much hold slack the plan may spend"},
    {"clock.tree.window_split", "true", Synth_set_option::Kind::boolean,
     "with synth.clock.tree.windows, divide a leaf that limits the period into two: pins that capture slow paths can then wait without the "
     "others, and where that does not help, pins that launch such paths, and the clock gates in front of them, get the clock earlier "
     "without the load of the others (with synth.clock.tree.fast_trunk each of them also counts as much as a whole leaf). The slack is "
     "shared again on the divided tree, as long as that pays, up to twelve times. All of this "
     "runs twice, with waits up to the spread of the clock arrivals and with waits up to the period that the slowest path needs, and the "
     "tree with the better setup slack is kept. synth.clock.tree.schedule includes it"},
    {"clock.tree.window_hold_loss", "0.1", Synth_set_option::Kind::file,
     "with synth.clock.tree.windows, how much worse than the worst hold path of the tree without padding the padding may make a hold path, "
     "as a share of the shortest clock period (0 to 1): the hold repair after the route pays for the setup that this gains. Above 0 a leaf "
     "may also wait longer than the arrivals differ, up to the period that the slowest path needs (0: hold stays). auto starts with 0.2 "
     "and doubles it as long as that lowers the area with the estimated hold repair times the square of the period"},
    {"clock.tree.pad_limit_percent", "off", Synth_set_option::Kind::file,
     "most delay clock balancing adds to one arm: off pads each early arm up to the latest one, auto is "
     "synth.clock.tree.skew_period_fraction of the shortest clock period, numeric values are percentages of the critical path delay"},
    {"clock.tree.leaf_drive_steps", "4", Synth_set_option::Kind::integer,
     "with PCRS clock synthesis, try this many faster legal leaf driver sizes (0 keeps the smallest, and is the default with "
     "clock.tree.gated_leaves, gate_leaf_trials or gate_raise_trials: there the clock gates drive the leaves)"},
    {"place.pcrs.reset_pipeline", "true", Synth_set_option::Kind::boolean,
     "with synth.place.pcrs: pipeline the reset tree with flop levels chosen by placement timing feedback (a level is added "
     "while the tree is on the worst path, taken back where slack allows); every sink of a domain sees the reset the same "
     "number of cycles late, so release stays synchronous. false: 0 levels, a balanced buffer tree"},
    {"place.eval_budget", "6", Synth_set_option::Kind::integer,
     "detailed STA evaluations the placement-time optional trials (timing rounds, sizing, buffering) may use in one run, at least 4"},
    {"place.growth", "0.05", Synth_set_option::Kind::file,
     "fraction of the synthesized standard-cell count and area that placement-time repair (sizing, buffering) may add; "
     "tie cells minted by placement are not charged"},
    {"place.repair.iterations", "3", Synth_set_option::Kind::integer,
     "after the first sizing and buffering pass, re-place with the result's timing weights (buffers are timed nets, so they stay near "
     "their loads) and repair again, up to this many times, keeping an iteration only while it improves timing; one that gains less "
     "than 1% of the missing slack is the last; each iteration may use a growing multiple of place.growth; 0 = a single pass"},
    {"place.growth.sizing_share", "0.3", Synth_set_option::Kind::file,
     "part of place.growth that gate sizing may use, in (0,1]; buffer insertion may use all of it, so a smaller share keeps more "
     "headroom for the buffer trees of high-fanout nets"},
    {"place.growth.electrical", "0.3", Synth_set_option::Kind::file,
     "extra cell/area allowance (a fraction of the mapped netlist, on top of place.growth) that only buffer trees fixing a "
     "max_transition/max_capacitance/max_fanout violation, the repeaters of global routing and the trees built after global placement "
     "may use, plus place.growth times the area of the hard macros; timing-driven growth stays within place.growth"},
    {"place.macro.affinity", "true", Synth_set_option::Kind::boolean,
     "macro GP dataflow pulls: trace macro-to-macro paths forward over low-fanout nets (never through another macro or an "
     "IO, at most max_stages register stages of max_hops nets) and pull each connected macro pair together with an "
     "optimizer-only two-pin anchor weighted by its bits, stage_decay^stages and 4/(3+hops)"},
    {"place.macro.affinity.weight", "1", Synth_set_option::Kind::file, "anchor pull per bit-equivalent (1 = one direct net), 0..1000"},
    {"place.macro.affinity.max_share", "1", Synth_set_option::Kind::file,
     "cap on the total anchor weight as a multiple of the active real nets touching a movable macro; 0 = no cap"},
    {"place.macro.affinity.max_stages", "2", Synth_set_option::Kind::integer, "register stages a traced path may cross, 0..8"},
    {"place.macro.affinity.max_hops", "32", Synth_set_option::Kind::integer, "nets followed inside one register stage, 1..256"},
    {"place.macro.affinity.stage_decay", "0.5", Synth_set_option::Kind::file, "pull factor per register stage crossed, (0,1]"},
    {"place.macro.affinity.max_fanout", "32", Synth_set_option::Kind::integer, "nets with more pins (driver included) are not followed"},
    {"place.macro.anchor", "false", Synth_set_option::Kind::boolean,
     "macro GP soft anchors: periodically legalize a copy of the GP macros (macro LP, snap, edge snap, track snap) and "
     "pull each macro toward its legal target"},
    {"place.macro.anchor.weight", "0.5", Synth_set_option::Kind::file,
     "peak anchor pull weight 0..8, relative to the mean ordinary macro force; 0 measures only"},
    {"place.macro.anchor.gate", "1", Synth_set_option::Kind::file,
     "wirelength-gradient gating: weight / (1 + gate * HPWL slope toward target / median slope); 0 disables"},
    {"place.macro.anchor.start_overflow", "0.3", Synth_set_option::Kind::file, "first anchor targets at this GP overflow"},
    {"place.macro.anchor.milestones", "0.15,0.1", Synth_set_option::Kind::file, "extra refreshes at these overflows"},
    {"place.macro.anchor.refresh_interval", "30", Synth_set_option::Kind::integer, "GP iterations between periodic target refreshes until targets stabilize"},
    {"place.macro.anchor.ramp", "3", Synth_set_option::Kind::integer, "refreshes to reach the full anchor weight"},
    {"place.macro.anchor.final_weight", "2", Synth_set_option::Kind::file,
     "after the targets stabilize, keep refreshing and ramp the weight to this (0..8; <= weight disables)"},
    {"place.macro.anchor.max_refreshes", "40", Synth_set_option::Kind::integer, "maximum target refreshes"},
    {"place.macro.anchor.settle", "20", Synth_set_option::Kind::integer, "GP iterations kept after each refresh"},
    {"place.macro.anchor.swaps", "false", Synth_set_option::Kind::boolean,
     "exchange targets of nearby equal-size macros whose wirelength gradients cross when the exact incident HPWL improves"},
    {"place.macro.anchor.swap_tolerance", "0.05", Synth_set_option::Kind::file, "relative size difference for swap pairs"},
    {"place.macro.anchor.swap_lock", "2", Synth_set_option::Kind::integer, "refreshes a swapped pair holds its targets"},
    {"place.macro.anchor.dead_space_refreshes", "2", Synth_set_option::Kind::file,
     "refreshes in the last N refresh windows also run macro.dead_space collapse on their targets; 0 never, -1 always"},
    {"place.macro.anchor.swap_jump", "true", Synth_set_option::Kind::boolean,
     "a swap also exchanges the two macros' GP positions instead of waiting for GP to carry them across"},
    {"place.macro.anchor.inflate", "0", Synth_set_option::Kind::file,
     "early macro density margin per side (fraction of the padded macro), ramped to 0 at the first anchor refresh"},
    {"place.macro.anchor.select", "edge+random", Synth_set_option::Kind::file,
     "edge+random|edge+stable|all: edge/boundary-array targets (edge_weight) plus a fresh random sample of the rest "
     "(random_weight) per refresh; edge+stable: the rest are anchored (random_weight) only while their legal target holds "
     "between refreshes; all: every macro with weight/final_weight (round-4 behavior)"},
    {"place.macro.anchor.edge_weight", "4", Synth_set_option::Kind::file, "select=edge+random|edge+stable: edge anchor weight 0..64"},
    {"place.macro.anchor.random_weight", "1", Synth_set_option::Kind::file, "select=edge+random|edge+stable: weak (random or stable) anchor weight 0..64"},
    {"place.macro.anchor.random_fraction", "0.25", Synth_set_option::Kind::file, "select=edge+random: fraction of non-edge macros anchored each refresh"},
    {"place.macro.anchor.edge_gate", "false", Synth_set_option::Kind::boolean, "also gate edge anchors by the wirelength gradient"},
    {"place.macro.anchor.edge_chain", "true", Synth_set_option::Kind::boolean,
     "macros chained to an edge macro (edge-snap style, within the macro spacing) are edge anchors too"},
    {"place.macro.anchor.final_targets", "true", Synth_set_option::Kind::boolean,
     "start the final hard macro legalization from the last legal anchor targets instead of the GP pose"},
    {"place.macro.anchor.spring_length", "0.1", Synth_set_option::Kind::file,
     "anchor spring softening length, fraction of the mean macro max side (0: native default 1)"},
    {"place.macro.anchor.target_hysteresis", "0.5", Synth_set_option::Kind::file,
     "legalize targets from GP macro centers moved this fraction toward the previous targets (0..1)"},
    {"place.fp.colors", "false", Synth_set_option::Kind::boolean, "add eligible color leaves with a movable macro to floorplan candidates"},
    {"place.fp.min_copies", "4", Synth_set_option::Kind::integer, "minimum matching candidate copies per immediate hierarchy parent (at least 2)"},
    {"place.fp.min_macros", "2", Synth_set_option::Kind::integer, "a hierarchy candidate needs more than this many movable macros (0 = at least one)"},
    {"place.fp.color_source", "synthesis", Synth_set_option::Kind::file, "synthesis|placement|memory_first: membership for FP color centroids"},
    {"place.fp.color_maximum", "30000", Synth_set_option::Kind::file,
     "memory-first color growth cap in equivalent standard-cell logic area; SRAM area only affects centroid size"},
    {"place.fp.color_minimum", "auto", Synth_set_option::Kind::file, "color centroid minimum physical equivalent area; auto = fp.minimum"},
    {"place.fp.pin_adjust", "true", Synth_set_option::Kind::boolean, "adjust ordered IO buses along the perimeter during FP"},
    {"place.fp.pin_adjust.interval", "50", Synth_set_option::Kind::integer, "FP IO adjustment interval, independently of STA"},
    {"place.fp.pin_adjust.step", "0.01", Synth_set_option::Kind::file, "maximum per-pin perimeter travel per update as a perimeter fraction"},
    {"place.fp.pin_adjust.improvement", "0.001", Synth_set_option::Kind::file, "minimum relative wirelength improvement for IO moves/reversal"},
    {"place.macro.pin_adjust", "true", Synth_set_option::Kind::boolean, "adjust ordered IO buses during movable-macro GP (off under place.macro=h2d)"},
    {"place.macro.pin_adjust.interval", "50", Synth_set_option::Kind::integer, "macro GP IO adjustment interval, independently of STA"},
    {"place.macro.pin_adjust.step", "0.01", Synth_set_option::Kind::file, "maximum per-pin macro GP travel as a perimeter fraction"},
    {"place.macro.pin_adjust.improvement", "0.001", Synth_set_option::Kind::file, "minimum relative weighted-HPWL gain for macro GP IO moves"},
    {"place.fp.attraction", "0.25", Synth_set_option::Kind::file, "floorplan member attraction relative to GP forces"},
    {"place.fp.distance_attraction", "true", Synth_set_option::Kind::boolean, "calibrate centroid attraction once; restoring force grows with distance"},
    {"place.fp.attraction_outside", "4", Synth_set_option::Kind::file, "additional attraction stiffness outside the centroid circle (4 gives 5x slope)"},
    {"place.fp.repulsion", "5", Synth_set_option::Kind::file, "initial adaptive same-type circle repulsion multiplier"},
    {"place.fp.align.weight", "0", Synth_set_option::Kind::file, "moving hierarchy-centroid alignment relative to candidate net force; zero disables"},
    {"place.fp.align.sigma", "0.25", Synth_set_option::Kind::file, "centroid alignment well width as a fraction of circle diameter"},
    {"place.fp.align.start", "100", Synth_set_option::Kind::integer, "first FP iteration of centroid alignment ramp"},
    {"place.fp.align.full", "500", Synth_set_option::Kind::integer, "FP iteration at which centroid alignment reaches full strength"},
    {"place.fp.parent_weight", "0", Synth_set_option::Kind::file,
     "FP-only parent-child centroid spring relative to calibrated member attraction; zero disables"},
    {"place.fp.parent_outside", "4", Synth_set_option::Kind::file, "quartic excess-distance energy outside the parent circle; cubic restoring force"},
    {"place.fp.anchor.macros_only", "false", Synth_set_option::Kind::boolean, "pull only macros toward frozen FP targets during macro GP; cells remain free"},
    {"place.fp.anchor.weight", "0.25", Synth_set_option::Kind::file, "member attraction to frozen snapped targets in the next GP"},
    {"place.fp.snap.alignment", "1", Synth_set_option::Kind::file, "snap center-offset threshold in smaller-circle radii"},
    {"place.fp.snap.spacing_tolerance", "0.25", Synth_set_option::Kind::file, "maximum normalized range of a shared gap class"},
    {"place.fp.snap.spacing_penalty", "0.02", Synth_set_option::Kind::file, "penalty per distinct neighbor spacing"},
    {"place.fp.snap.symmetry", "1", Synth_set_option::Kind::file, "shared midpoint threshold in smaller-circle radii"},
    {"place.fp.snap.displacement", "1", Synth_set_option::Kind::file, "local snap movement limit per axis in own-circle radii"},
    {"place.macro", "none", Synth_set_option::Kind::file, "none|h2d: opt-in native hierarchical macro placement"},
    {"place.macro.magnet", "false", Synth_set_option::Kind::boolean, "globally merge equal-shape macros into rigid placement blocks"},
    {"place.macro.magnet.start_displacement", "0.10", Synth_set_option::Kind::file, "one-shot global macro motion limit before local stability checks"},
    {"place.macro.magnet.before_snap", "false", Synth_set_option::Kind::boolean, "merge only after ordinary macro GP, immediately before snap; no GP restart"},
    {"place.macro.magnet.settle_window", "10", Synth_set_option::Kind::integer, "macro movement observation window"},
    {"place.macro.magnet.settle_displacement", "0.05", Synth_set_option::Kind::file,
     "maximum movement of each candidate macro normalized by its own smaller extent"},
    {"place.macro.magnet.max_gap", "1", Synth_set_option::Kind::file, "maximum candidate gap in macro extents"},
    {"place.macro.magnet.density_fraction", "0.25", Synth_set_option::Kind::file, "maximum gap cell density relative to global cell density"},
    {"place.macro.magnet.max_per_round", "0", Synth_set_option::Kind::integer, "maximum independent merges per round; zero is unbounded"},
    {"place.macro.magnet.max_rounds", "0", Synth_set_option::Kind::integer, "maximum magnet rounds; zero is unbounded"},
    {"place.macro.align.weight", "25", Synth_set_option::Kind::file,
     "macro GP alignment relative to mean macro force; zero disables (0 under place.macro=h2d)"},
    {"place.macro.align.sigma", "0.25", Synth_set_option::Kind::file, "bounded alignment-well width as a fraction of macro extent; zero is quadratic"},
    {"place.macro.align.start", "100", Synth_set_option::Kind::integer, "first global iteration of the macro alignment ramp"},
    {"place.macro.align.full", "500", Synth_set_option::Kind::integer, "global iteration at which macro alignment reaches full strength"},
    {"place.macro.align.overlap_boost", "0", Synth_set_option::Kind::file, "additional macro-overlap weight scaled by alignment ramp"},
    {"place.macro.align.nearest", "false", Synth_set_option::Kind::boolean, "align only nearest same-class partner per side"},
    {"place.macro.align.global", "true", Synth_set_option::Kind::boolean,
     "macro GP: align same-master projections across colors using strip-grid pairs refreshed each iteration; needs align.weight > "
     "0"},
    {"place.macro.snap", "true", Synth_set_option::Kind::boolean,
     "soft snap of equal-size macros within hierarchy scopes during macro legalization (off under place.macro=h2d)"},
    {"place.macro.snap.mode", "alignment", Synth_set_option::Kind::file,
     "alignment: existing line snap; symmetry: same-scope/size line, gap and symmetry snap"},
    {"place.macro.snap.alignment", "1", Synth_set_option::Kind::file, "hierarchy snap line threshold in equal-area macro radii"},
    {"place.macro.snap.spacing_tolerance", "0.25", Synth_set_option::Kind::file, "hierarchy snap maximum normalized range per gap class"},
    {"place.macro.snap.spacing_penalty", "0.02", Synth_set_option::Kind::file, "hierarchy snap penalty per distinct neighbor spacing"},
    {"place.macro.snap.symmetry", "1", Synth_set_option::Kind::file, "hierarchy snap shared midpoint threshold in macro radii"},
    {"place.macro.snap.displacement", "1", Synth_set_option::Kind::file, "hierarchy snap per-axis movement limit in macro radii"},
    {"place.macro.snap.tolerance", "0.25", Synth_set_option::Kind::file, "maximum snap-group center offset as a fraction of extent"},
    {"place.macro.snap.weight", "100", Synth_set_option::Kind::integer, "soft equality weight relative to unit macro displacement anchors"},
#define H2D_INT(n, d, h)    {"place.macro." #n, #d, Synth_set_option::Kind::integer, h},
#define H2D_REAL(n, d, h)   {"place.macro." #n, #d, Synth_set_option::Kind::file, h},
#define H2D_BOOL(n, d, h)   {"place.macro." #n, #d, Synth_set_option::Kind::boolean, h},
#define H2D_STRING(n, d, h) {"place.macro." #n, d, Synth_set_option::Kind::file, h},
#include "dreamplace/native/macro/params.def"
#undef H2D_INT
#undef H2D_REAL
#undef H2D_BOOL
#undef H2D_STRING
    {"place.preserve_imported_io", "false", Synth_set_option::Kind::boolean, "hold placed ports at the positions supplied by the input floorplan DEF"},
    {"place.floorplan", "", Synth_set_option::Kind::file, "optional DEF with contiguous N/FS rows and FIXED pins/macros"},
    {"place.start_map", "", Synth_set_option::Kind::file,
     "optional TSV (instance, x, y in DBU) of initial cell positions; a forked region starts from its parent's placement. "
     "Not an RNG seed: that is the shared `lhd.seed`"},
    {"place.refine_critical_trees", "false", Synth_set_option::Kind::boolean, "refine GP Steiner trees against critical-sink wire delay"},
    {"place.rc_pessimism", "1", Synth_set_option::Kind::file, "wire RC product multiplier >=1; scales wire R and C by its square root"},
    {"place.tracks", "", Synth_set_option::Kind::file, "routing grid file: literal make_tracks data; overrides DEF/LEF track grids"},
    {"place.iterations", "1500", Synth_set_option::Kind::integer, "GP iteration budget per call (0 runs legalization only in full mode)"},
    {"place.grid.density", "64", Synth_set_option::Kind::integer, "GP density-grid bins per axis (the uniform force grid)"},
    {"place.grid.density_mode", "auto", Synth_set_option::Kind::file,
     "fixed uses grid.density; dynamic sizes the grid from movable area up to grid.density_max (OpenROAD style); auto is "
     "fixed unless a bin would be taller than 8 rows, then dynamic; macro picks 32..64 bins from the physical macro size"},
    {"place.grid.density_max", "512", Synth_set_option::Kind::integer, "dynamic density-grid cap per axis (power of two, 32..1024)"},
    {"place.grid.route", "inherit", Synth_set_option::Kind::file,
     "routing grid per axis for RUDY/RSMT, macro channel pressure, native legalization/detailed placement, terminal "
     "and SAT route-grid bins: inherit follows the density grid (the configured grid.density in dynamic mode), or 2..1024"},
    {"place.macro.fill_cell_space", "false", Synth_set_option::Kind::boolean,
     "macro-plan filler budget: (1-cell density) times core space excluding physical macro bodies; scaled by "
     "virtual_filler_fraction"},
    {"place.macro.filler_fraction", "auto", Synth_set_option::Kind::file,
     "macro-plan virtual filler axes as a fraction of the smallest memory's physical axes, (0,1]; auto = cell sizing"},
    {"place.virtual_fillers", "true", Synth_set_option::Kind::boolean, "internal density-only particles; no netlist cells or legal sites"},
    {"place.virtual_filler_max_count", "0", Synth_set_option::Kind::integer,
     "particle count guard; zero selects a limit from the movable cell count and density grid"},
    {"place.virtual_filler_cell_scale", "2", Synth_set_option::Kind::file, "particle dimensions relative to central-90%-mean standard cells"},
    {"place.virtual_filler_bin_fraction", "0.25", Synth_set_option::Kind::file, "maximum particle dimension as a fraction of each density-bin axis"},
    {"place.virtual_filler_fraction", "1", Synth_set_option::Kind::file, "multiplier of target-density whitespace charge (0..2, positive; above 1 overfills)"},
    {"place.local_density_weight", "0", Synth_set_option::Kind::file, "screened local electrostatic force relative to ordinary GP force; zero disables"},
    {"place.grid.local", "512", Synth_set_option::Kind::integer, "local spreading grid per axis (power of two, 8..1024)"},
    {"place.local_density_target", "auto", Synth_set_option::Kind::file,
     "extra cell-spreading density threshold in [0,1]; auto = the global density, without changing its target"},
    {"place.macro.cell_density.weight", "0", Synth_set_option::Kind::file,
     "long-range standard-cell pressure on movable macros in macro GP only; zero disables"},
    {"place.macro.cell_density.reach", "2", Synth_set_option::Kind::file,
     "cell-to-memory screening length in largest physical SRAM side lengths; independent of cell spreading"},
    {"place.macro.density_pull.weight", "0", Synth_set_option::Kind::file,
     "weak local density-slope force on FP/macro GP macros, relative to ordinary force and centroid reference (0..1)"},
    {"place.macro.density_pull.range", "4", Synth_set_option::Kind::file, "density-pull side-strip reach in local-density bin pitches (0..32, positive)"},
    {"place.local_density_range", "4", Synth_set_option::Kind::file, "electrostatic screening length in local-bin pitches"},
    {"place.cell_repulsion.weight", "0.1", Synth_set_option::Kind::file,
     "pairwise short-range repulsion between standard cells in GP, relative to the ordinary force (frozen once it starts); 0: off"},
    {"place.cell_repulsion.reach", "1.5", Synth_set_option::Kind::file,
     "cell repulsion reach: cells push apart closer than this many times the sum of their disc radii (0..4]"},
    {"place.cell_repulsion.start", "0.5", Synth_set_option::Kind::file,
     "density overflow (0..1] at which the cell repulsion starts, once the cells have spread out of their first clump; 1: at the first step"},
    {"place.local_density_reach", "1.5", Synth_set_option::Kind::file,
     "local spreading reach in average movable cell sides (technology independent); > 0 replaces place.local_density_range"},
    {"place.local_density_jitter", "0.01", Synth_set_option::Kind::file, "deterministic cell jitter fraction when local spreading is enabled (0..0.1)"},
    {"place.stop_overflow", "0.1", Synth_set_option::Kind::file, "native GP overflow stopping threshold in [0,1], also used by FP timing density gating"},
    {"place.initial_density_weight", "0.01", Synth_set_option::Kind::file,
     "positive initial density-force multiplier before native gradient normalization. A learned start uses at least 1, and its quick solves use at "
     "least 10"},
    {"place.quadratic_seed_rounds", "5", Synth_set_option::Kind::integer,
     "bound-to-bound wirelength relaxation rounds on movable standard cells before global placement (0 disables)"},
    {"clock.quadratic_seed", "0", Synth_set_option::Kind::file,
     "cohesion weight of the pre-CTS clock/reset distribution nets of at most 64 pins (clock-gate leaves) in the "
     "quadratic seed, not divided by the net degree; keeps a gated register bank with its clock gate. 0 = ignored, "
     "like global placement"},
    {"place.quadratic_seed_macro", "cells", Synth_set_option::Kind::file,
     "where quadratic_seed_rounds runs on a design with a macro stage: cells = before the macro-stage GP, macros "
     "anchored; macros = there with the movable macros in the relaxation; final = only before the final cell GP, from "
     "the macro-stage pose; both = cells, then again in the final cell stage. Designs without macros seed their one "
     "cell GP. After a learning trial (place.learn) that placed the cells around fixed macros, the final cell stage is "
     "seeded in every mode"},
    {"place.gp_seed", "1000", Synth_set_option::Kind::integer,
     "random seed of the native global placement (filler particles, local-density jitter); 1000 is DREAMPlace's own "
     "default and keeps today's placement"},
    {"place.vanished_memory", "false", Synth_set_option::Kind::boolean,
     "experiment, final cell GP only: each fixed memory starts at vanished_memory.scale of its width and height, centered "
     "(density charge, routing obstacle and filler accounting follow; pins and legalization keep the full body), holds it "
     "for vanished_memory.start steps, then grows linearly to full size over vanished_memory.growth steps"},
    {"place.vanished_memory.scale", "0.6", Synth_set_option::Kind::file,
     "initial fraction of a memory's width and height with place.vanished_memory, in [0,1] (0.6 keeps 36% of its area)"},
    {"place.vanished_memory.start", "70", Synth_set_option::Kind::integer, "GP steps the initial memory size is held with place.vanished_memory"},
    {"place.vanished_memory.growth", "25", Synth_set_option::Kind::integer, "GP steps of the linear growth to full size with place.vanished_memory"},
    {"place.min_iterations", "40", Synth_set_option::Kind::integer, "minimum GP iterations before convergence checks"},
    {"place.region.max_cells", "10000", Synth_set_option::Kind::integer,
     "movable-cell cap per detail-final region rectangle (shared by region.busorder, region.boundarypins, region.pinalign)"},
    {"place.region.merge_tracks", "auto", Synth_set_option::Kind::file,
     "merge region cut lines from macro edges and IO bus spans within this distance in tracks; auto = 20 placement-row "
     "heights"},
    {"place.region.cut", "macro", Synth_set_option::Kind::file,
     "region cut lines: macro = every macro edge and IO bus span first, then the longest side split at its middle; ratio = "
     "no forced line, each split takes the axis and position whose children have the lowest worst internal cut over the "
     "tracks across it; ratio_through = the same, counting the nets that cross a child end to end as well; "
     "mincut = no forced line, each split takes the position in the middle half of the longest side that the fewest "
     "nets cross (a macro sits inside its region, no boundary runs along its channel)"},
    {"place.region.boundarypins", "false", Synth_set_option::Kind::boolean, "experimental fixed RSMT boundary pins on region edges before final legalization"},
    {"place.region.boundarypins.split", "true", Synth_set_option::Kind::boolean, "split placement nets at boundary pins; false runs the extra-GP control"},
    {"place.region.pinalign", "false", Synth_set_option::Kind::boolean, "align opposite-edge virtual pins across zero or one cell; preserve bus order"},
    {"place.region.pinalign.near", "0", Synth_set_option::Kind::file,
     "with pinalign: also align a net's input and output virtual pins on opposite region edges with cells in between "
     "when within this many pin pitches (0 = only across zero or one cell)"},
    {"place.region.cleancuts", "false", Synth_set_option::Kind::boolean,
     "with busorder/boundarypins: a cell whose nets all leave its region through one side moves across it, and an RSMT "
     "piece with no pin entering and leaving a region through one side is dropped (no 0/1-cell dips); on with legroute "
     "unless set"},
    {"place.region.boundarypins.order", "false", Synth_set_option::Kind::boolean,
     "optimize virtual pins along their original rectangle edge with monotone bus order"},
    {"place.region.boundarypins.iterations", "50", Synth_set_option::Kind::integer, "extra final GP iterations with frozen boundary pins"},
    {"place.region.boundarypins.max_displacement_tracks", "auto", Synth_set_option::Kind::file,
     "maximum extra GP movement per axis in tracks, reduced by timing criticality; auto = 75 placement-row heights"},
    {"place.region.boundarypins.settle_iterations", "20", Synth_set_option::Kind::integer,
     "with order: GP iterations at the original crossings before each bus is ordered by where its cells pull"},
    {"place.region.boundarypins.pitch_tracks", "auto", Synth_set_option::Kind::file,
     "with order: spacing of the virtual pins on an edge in tracks (auto = twice the widest flop, one 2x2 cell-box; a "
     "crowded edge halves it down to one site)"},
    {"place.region.busorder", "true", Synth_set_option::Kind::boolean,
     "bus order across region edges: fixed virtual IO pins on the region boundaries, each bus ordered by where its "
     "cells pull and spaced (the boundary-pin flow with boundarypins.order; its settle/pitch/iteration options apply)"},
    {"place.legroute", "true", Synth_set_option::Kind::boolean,
     "routability step at the end of placement: plan rounds route the converged placement "
     "on a tile grid, widen the cells of congested nets and resume global placement; the best measured round goes to "
     "the regular terminal legalizer. Remaining routing overflow is reported (qor.json, legroute_plan_selection.json); "
     "on a fixed die/core it never stops the run. On by default with placement (a two-layer stack routes on both "
     "layers); false turns it off"},
    {"place.legroute.plan.headroom", "0", Synth_set_option::Kind::file,
     "with late PCRS, fraction of local pin and site capacity to seek as spare room after logic edits. One timing-guided placement update and route check. Zero disables it"},
    {"place.legroute.plan.dense", "true", Synth_set_option::Kind::boolean,
     "use bounded real-capacity routing to steer local tile spreading, then verify the winner at full effort. "
     "With utilization=0 search up to 80% unless area_search.max is set"},
    {"place.legroute.plan.learn", "auto", Synth_set_option::Kind::tune_mode,
     "auto reuses a matching tile inflation stopping point and rechecks capacity, on also records it, off ignores it"},
    {"place.legroute.plan.rounds", "2", Synth_set_option::Kind::integer,
     "with legroute: maximum routing-feedback placement rounds; each candidate is rerouted before acceptance"},
    {"place.legroute.plan.iterations", "400", Synth_set_option::Kind::integer, "with legroute: GP iteration budget per feedback round (at least 50 are run)"},
    {"place.legroute.plan.min_iterations", "0", Synth_set_option::Kind::integer,
     "with legroute: minimum GP iterations per feedback round (a 50-step floor applies)"},
    {"place.legroute.plan.timing_interval", "0", Synth_set_option::Kind::integer,
     "with legroute: refresh physical timing weights every N feedback GP steps; 5 when a timing provider exists and N is 0"},
    {"place.legroute.plan.route_model", "legacy", Synth_set_option::Kind::file,
     "with legroute: feedback between rounds: legacy (widen the cells of the nets under routing pressure) or coarse "
     "(the router's H/V maps drive the placer's routability force during the resumed GP)"},
    {"place.legroute.plan.route_interval", "50", Synth_set_option::Kind::integer, "with legroute.plan.route_model=coarse: GP steps between route samples"},
    {"place.legroute.plan.route_net_pops", "2000", Synth_set_option::Kind::integer,
     "with legroute.plan.route_model=coarse: per-net search budget of a route sample; unresolved requests remain "
     "penalties; the measured rounds use plan.net_pops"},
    {"place.legroute.plan.max_degradation_percent", "off", Synth_set_option::Kind::file,
     "with legroute: maximum estimated worst data-pin slack degradation versus the first measured round, as a share of the "
     "critical path delay (in percent), or off; requires comparable finite timing feedback, not routed WNS"},
    {"place.legroute.plan.local_tiles", "0", Synth_set_option::Kind::integer,
     "with legroute: bounded hotspot movement within this tile distance when at most 25% of the movable cells are "
     "near a hot tile; 0 keeps whole-placement movement"},
    {"place.legroute.plan.net_pops", "100000", Synth_set_option::Kind::integer,
     "with legroute: queue-pop budget per net search in a measured round; exhaustion is reported as unresolved routing"},
    {"place.legroute.plan.inflate", "tile", Synth_set_option::Kind::file,
     "with legroute: pressure (widen the cells of nets under routing pressure) or tile (OpenROAD's routability loop: "
     "cells in congested tiles grow, accumulating, until the route fits, the area budget is spent or progress stops)"},
    {"place.legroute.plan.tile_min_congestion", "0.95", Synth_set_option::Kind::file, "with plan.inflate=tile: tiles below this use do not inflate"},
    {"place.legroute.plan.tile_exponent", "2", Synth_set_option::Kind::file, "with plan.inflate=tile: exponent of the inflation (c / min)^e"},
    {"place.legroute.plan.tile_max_ratio", "3", Synth_set_option::Kind::file, "with plan.inflate=tile: largest area ratio of one tile's cells"},
    {"place.legroute.plan.tile_budget", "0.90", Synth_set_option::Kind::file, "with plan.inflate=tile: total inflation as a share of the movable area"},
    {"place.legroute.plan.tile_budget_parts", "18", Synth_set_option::Kind::integer,
     "with plan.inflate=tile: a round inflates at most tile_budget / this of the movable area (small steps converge, large ones oscillate)"},
    {"place.legroute.plan.tile_patience", "5", Synth_set_option::Kind::integer, "with plan.inflate=tile: rounds without a 0.5% gain before the loop stops"},
    {"place.legroute.plan.tile_rounds", "30", Synth_set_option::Kind::integer, "with plan.inflate=tile: most feedback rounds"},
    {"place.legroute.plan.accept_hpwl", "1.03", Synth_set_option::Kind::file,
     "with plan.inflate=tile: a round whose HPWL is over this times the best HPWL measured so far is rejected, and the "
     "loop stops, unless its residual fell by at least the same share (for example 1.03); 0: off"},
    {"place.legroute.plan.local_rounds", "4", Synth_set_option::Kind::integer,
     "with legroute.local_soft and plan.inflate=tile: once the route fits, at most this many more rounds spread the "
     "gcells over a local limit (best with plan.accept_hpwl); 0: the loop stops when the route fits"},
    {"place.legroute.plan.accept_hpwl_fits", "true", Synth_set_option::Kind::boolean,
     "with plan.accept_hpwl: the HPWL test applies only once a round fits (residual 0); rounds that still clear a "
     "residual are judged by the residual alone"},
    {"place.legroute.plan.spread_full_pins", "false", Synth_set_option::Kind::boolean,
     "try shifting movable cells out of pin-full gcells before another tile round, within two gcells; measure the resulting "
     "placement with the same routing, HPWL, timing and real-capacity checks"},
    {"place.legroute.plan.local_select", "true", Synth_set_option::Kind::boolean,
     "with legroute.local_soft: the rounds are still ranked (best round, plan.accept_hpwl, tile_patience) by the full "
     "residual, the per-gcell limits included; local_soft then only decides when the loop may stop"},
    {"place.legroute.plan.tile_cell_max", "16", Synth_set_option::Kind::file,
     "with plan.inflate=tile: largest accumulated area ratio of one cell over all rounds (the "
     "per-round growth compounds: NVDLA p reached x410 and its rounds inflated HPWL; every widened cell also stays "
     "within half the core width); 0: no cap"},
    {"place.legroute.plan.max_inflate", "1.5", Synth_set_option::Kind::file, "with legroute: maximum virtual cell-width inflation per feedback round"},
    {"place.legroute.capacity_share", "auto", Synth_set_option::Kind::file,
     "with legroute: share in (0,1] of an edge's tracks (after power, macros, blockages and the clock charge) the global "
     "router may use; auto: 1 - synth.gr.layer_adjustment, the derate FastRoute's set_global_routing_layer_adjustment applies"},
    {"place.legroute.route_escape", "true", Synth_set_option::Kind::boolean,
     "include the first via-connected metal above the standard-cell pins in global routing capacity; two-metal stacks use both layers"},
    {"place.legroute.local_soft", "keep_hard_pins", Synth_set_option::Kind::file,
     "with legroute: the per-gcell limits (hard pins, cell density, internal and external pins) are reported and steer "
     "the loop's spreading but leave the residual that decides whether the plan passes; only unrouted nets and track "
     "overflow (and maze_gate_share) count; keep_hard_pins: the same but the hard pins still count; false: they count"},
    {"place.legroute.cell_density_limit", "0.9", Synth_set_option::Kind::file,
     "with legroute: the most cell area a gcell may hold, over its placeable area; a gcell over it counts against the "
     "placement and the placement loop spreads it; 0: no limit"},
    {"place.legroute.internal_pin_limit", "auto", Synth_set_option::Kind::file,
     "with legroute: most connected pins per placeable site of a gcell whose nets stay inside it; auto: the technology "
     "profile's value; 0: none"},
    {"place.legroute.external_pin_limit", "auto", Synth_set_option::Kind::file,
     "with legroute: most connected pins per placeable site of a gcell whose nets leave it; auto: the technology's value; 0: "
     "none"},
    {"place.legroute.hard_pin_limit", "11", Synth_set_option::Kind::file,
     "with legroute: hard pins a gcell may hold. A hard pin is a connected input pin no taller than one track of the lowest "
     "routed layer (one landing); more than the limit in a gcell counts against the placement and the placement loop spreads "
     "that gcell. Given per area of a gcell 2 rows by 2 flops and scaled to the gcell size (22 at the default 4 x 2). auto: "
     "half the lowest routed layer's tracks across the gcell; 0: no limit"},
    {"place.legroute.maze_gate_share", "off", Synth_set_option::Kind::file,
     "with legroute: the gate's second counter. Nets whose tree no straight, L or Z route could make (the maze made it) "
     "count against the placement beyond this share of the nets that cross a gcell edge (for example 0.0025); off: not counted"},
    {"place.legroute.pin_charge", "1", Synth_set_option::Kind::file,
     "with legroute: pin-aware capacity. Each connected standard-cell pin takes a landing with a short stub on the two "
     "lowest routed layers of its gcell (sized from the layers' pitches); this scales it, 0 makes pins free"},
    {"place.legroute.tile_rows", "4", Synth_set_option::Kind::integer,
     "with legroute: placement rows per gcell (the global router's tile, and the gcell the detailed router is bound to)"},
    {"place.legroute.tile_flops", "2", Synth_set_option::Kind::integer,
     "with legroute: gcell width in widths of the widest single-row flop (never narrower than the widest movable cell)"},
    {"place.legroute.global_margin", "8", Synth_set_option::Kind::integer,
     "with legroute: tiles around a net's bounding box the path search covers (grown when no path fits)"},
    {"place.legroute.global_rounds", "16", Synth_set_option::Kind::integer,
     "with legroute: negotiation rounds of the global router (the nets on an edge over its share reroute under a "
     "congestion cost that doubles each round plus the edge's overuse history; then the nets with the shortest detours "
     "leave the edges still over it); 0 = one pass with full edges closed"},
    {"place.legroute.global_pattern", "true", Synth_set_option::Kind::boolean,
     "with legroute: FastRoute-derived L/Z pattern seed using native timing topology and remaining edge capacity; "
     "bounded unsuccessful attempts fall back to the native maze router"},
    {"place.legroute.global_astar_weight", "1", Synth_set_option::Kind::file,
     "with legroute: A* heuristic weight of the global router (finite, >=1); 1 preserves shortest-path ordering, >1 "
     "favors faster goal-directed search without relaxing capacity or connectivity checks; large-fanout nets use Dijkstra"},
    {"place.legroute.global_rip_window", "0", Synth_set_option::Kind::integer,
     "with legroute: the search window (0, 1, 2) a net ripped up in a negotiation round starts from; 0 = the first "
     "(margin plus an eighth of the span), 1 = 4x margin plus a quarter, so a detour around a macro can beat an "
     "overflowing straight path. A net "
     "that comes back over an edge starts its next search one window larger once the rounds stop cutting overflow"},
    {"place.legroute.capacity_model", "legacy", Synth_set_option::Kind::file,
     "with legroute: legacy | real. real: power-grid shapes shorter than a gcell (via landings) take tracks in proportion to "
     "the length they cover, and with capacity_share=auto the routed share is 1 - the supplied policy's layer "
     "adjustment with a fallback of 0.75"},
    {"place.legroute.pg_partial_tracks", "auto", Synth_set_option::Kind::file,
     "with legroute: auto | true | false. true: the steering route's power-grid shapes shorter than a gcell (via landings) "
     "take tracks in proportion to the length they cover (one part of capacity_model=real, which sets it). auto: the "
     "technology profile decides"},
    {"place.legroute.share_from_profile", "false", Synth_set_option::Kind::boolean,
     "with legroute and capacity_share=auto: the steering route's share is 1 - the supplied policy's layer adjustment "
     "with a fallback of 0.75 (one part of capacity_model=real, which sets it)"},
    {"place.legroute.real_share", "auto", Synth_set_option::Kind::file,
     "with legroute: the edge share of the REAL capacity check (the gate report's route_full_gcells; over it an edge cannot "
     "be routed); auto = 1 - the supplied policy's layer adjustment, else capacity_share"},
    {"place.post_density_factor", "4", Synth_set_option::Kind::file,
     "maximum additional GP iterations as a multiple of the first geometry/density-converged iteration; 0 restores density-only "
     "stopping"},
    {"place.convergence_tolerance", "0.01", Synth_set_option::Kind::file, "relative weighted-HPWL/inflation tolerance for two successive GP samples"},
    {"place.satlegalize", "false", Synth_set_option::Kind::boolean,
     "incremental local pin-access SAT alignment before final legalization (experimental, opt-in)"},
    {"place.satlegalize.backend", "cadical", Synth_set_option::Kind::file, "incremental model backend: cadical, cms-cnf or cms-xor"},
    {"place.satlegalize.encoding", "candidate", Synth_set_option::Kind::file, "local position encoding: candidate or bounded binary DBU coordinates"},
    {"place.satlegalize.max_cells", "24", Synth_set_option::Kind::integer, "maximum movable cells in a SAT region (1..65536)"},
    {"place.satlegalize.max_candidates", "12", Synth_set_option::Kind::integer, "candidate row/site positions per movable cell (1..128)"},
    {"place.satlegalize.max_windows", "8", Synth_set_option::Kind::integer, "maximum local SAT windows (1..1024)"},
    {"place.satlegalize.max_pairs", "32", Synth_set_option::Kind::integer, "maximum incremental alignment proposals (1..1024)"},
    {"place.satlegalize.max_pairs_per_window", "0", Synth_set_option::Kind::integer,
     "alignment trial cap per region (0 uses only the global budget, 1..1024 caps each region)"},
    {"place.satlegalize.check_packing", "false", Synth_set_option::Kind::boolean,
     "probe candidate-menu packing before alignment; skip a region on unsat or exhausted probe budget"},
    {"place.satlegalize.max_moved_cells", "0", Synth_set_option::Kind::integer,
     "maximum moved members per SAT region, including endpoints and spills (0 unbounded, 1..128); post-repair experiment"},
    {"place.satlegalize.move_sites", "4", Synth_set_option::Kind::integer, "horizontal movement radius in sites (0..128)"},
    {"place.satlegalize.move_rows", "1", Synth_set_option::Kind::integer, "vertical movement radius in rows (0..16)"},
    {"place.satlegalize.route", "false", Synth_set_option::Kind::boolean,
     "route retained two-pin SAT alignments as checked FIXED metal; requires satlegalize, final placement, taps and native PG"},
    {"place.satlegalize.route.vias", "false", Synth_set_option::Kind::boolean,
     "Permit SAT escape-layer corridors with DRC-checked pin-access vias from the technology profile (experimental)."},
    {"place.satlegalize.route.pg_after", "false", Synth_set_option::Kind::boolean, "Rebuild native PG around accepted SAT signal routes (experimental)."},
    {"place.satlegalize.bin.grid", "none", Synth_set_option::Kind::file,
     "route uses the exact RSMT routing grid for SAT bins; none keeps bin.size_um or pair-centered windows"},
    {"place.satlegalize.route_guidance", "true", Synth_set_option::Kind::boolean,
     "prioritize congested bins and lower-congestion spill destinations with bin.grid=route"},
    {"place.satlegalize.route_peak_floor", "0", Synth_set_option::Kind::file,
     "peak-utilization comparison floor (0..1); 0 is strict, 1 allows changes below estimated routing capacity"},
    {"place.satlegalize.bin.size_tracks", "", Synth_set_option::Kind::file,
     "fixed SAT bin width,height in tracks, anchored at the die origin; empty preserves pair-centered windows"},
    {"place.satlegalize.spill_neighbors", "false", Synth_set_option::Kind::boolean,
     "allow noncritical cells to move into less-dense adjacent fixed SAT bins (bin.size_um or bin.grid=route)"},
    {"place.satlegalize.conflicts", "10000", Synth_set_option::Kind::integer,
     "SAT conflicts per incremental solve: the only limit (deterministic); replaces the retired "
     "place.satlegalize.milliseconds (50 ms at the fastest measured rate is 10,000 conflicts)"},
    {"place.satlegalize.skip_conflicts", "true", Synth_set_option::Kind::boolean, "continue the window after a conflicting or undecided pair"},
    {"place.satlegalize.boundary_growth", "0.05", Synth_set_option::Kind::file, "maximum relative incident-net HPWL growth per accepted alignment (0..1)"},
    {"place.detailed_iterations", "2", Synth_set_option::Kind::integer, "iteration cap per detailed-placement kernel (1..100)"},
    {"place.density_upper_bound", "false", Synth_set_option::Kind::boolean, "experimental underfull-bin-neutral density penalty"},
    {"place.fixed_macro_overlap", "0", Synth_set_option::Kind::file, "bounded exact-footprint cell/fixed-macro repulsion; zero disables"},
    {"place.scale_macro_density", "true", Synth_set_option::Kind::boolean, "scale movable macro occupancy by target density and compensate fillers"},
    {"place.exact_macro_density", "true", Synth_set_option::Kind::boolean, "keep macro occupancy footprints without density smoothing"},
    {"place.macro_overlap", "50", Synth_set_option::Kind::file, "normalized squared macro-overlap penalty weight; zero disables"},
    {"place.macro_jitter", "0.01", Synth_set_option::Kind::file, "deterministic initial macro jitter as fraction of dimensions (0..0.1)"},
    {"place.adaptive_density", "true", Synth_set_option::Kind::boolean, "overflow-feedback density weight with HPWL growth brake"},
    {"place.routability", "true", Synth_set_option::Kind::boolean, "late budgeted RUDY inflation using LEF capacity, blockages and macro pins"},
    {"place.route.model", "rsmt", Synth_set_option::Kind::file, "route estimator: off, rudy, rsmt, auto (one-way rudy to rsmt)"},
    {"place.route.degree", "40", Synth_set_option::Kind::integer, "maximum FLUTE net degree (2..1000); larger nets use weighted RUDY"},
    {"place.route.accuracy", "3", Synth_set_option::Kind::integer, "FLUTE accuracy (1..10)"},
    {"gr.layer_adjustment", "auto", Synth_set_option::Kind::file,
     "fraction of tracks withheld from global routing capacity, in [0, 1). auto reads gr.fastroute or uses 0.25"},
    {"gr.fastroute", "", Synth_set_option::Kind::file,
     "ORFS FASTROUTE_TCL (platforms/<pdk>/fastroute.tcl) whose set_global_routing_layer_adjustment sets "
     "gr.layer_adjustment=auto"},
    {"place.tile_spread", "true", Synth_set_option::Kind::boolean,
     "after cell legalization, inside each routing tile (the global router's GCell: 15 pitches of the 4th routing "
     "layer) and row, spread the cells evenly over the free sites instead of abutting them, and line up the pins of "
     "cells that share a net with a cell in the row below"},
    {"place.route.pins_per_inverter", "auto", Synth_set_option::Kind::file,
     "standard-cell pins per minimum inverter footprint that take all tracks of a routability bin. The wires share these tracks, and "
     "the cells of a bin that needs more inflate. auto = one pin per site when both lower routing pitches are at most "
     "2.25 times the signal access pitch, else 0. 0 leaves the pins out"},
    {"place.fp.route.model", "inherit", Synth_set_option::Kind::file, "route estimator override: inherit, off, rudy, rsmt, auto"},
    {"place.fp.route.switch", "0.05", Synth_set_option::Kind::file, "RUDY mean route overflow at or below which auto latches RSMT"},
    {"place.fp.route.target", "0.000000001", Synth_set_option::Kind::file, "active mean route overflow success level (nonnegative, <= switch)"},
    {"place.fp.route.hold", "1", Synth_set_option::Kind::integer, "consecutive qualifying route samples before auto switches (1..1000)"},
    {"place.fp.route.probe", "false", Synth_set_option::Kind::file, "convergence probe: false, true/rsmt; bounded feedback on failure"},
    {"place.fp.route.probe_iterations", "100", Synth_set_option::Kind::integer, "maximum additional GP iterations after a failed RSMT probe (1..10000)"},
    {"place.macro.route.model", "inherit", Synth_set_option::Kind::file, "route estimator override: inherit, off, rudy, rsmt, auto"},
    {"place.macro.route.switch", "0.05", Synth_set_option::Kind::file, "RUDY mean route overflow at or below which auto latches RSMT"},
    {"place.macro.route.target", "0.000000001", Synth_set_option::Kind::file, "active mean route overflow success level (nonnegative, <= switch)"},
    {"place.macro.route.hold", "1", Synth_set_option::Kind::integer, "consecutive qualifying route samples before auto switches (1..1000)"},
    {"place.macro.route.probe", "false", Synth_set_option::Kind::file, "convergence probe: false, true/rsmt; bounded feedback on failure"},
    {"place.macro.route.probe_iterations", "100", Synth_set_option::Kind::integer, "maximum additional GP iterations after a failed RSMT probe (1..10000)"},
    {"place.final.route.model", "inherit", Synth_set_option::Kind::file, "route estimator override: inherit, off, rudy, rsmt, auto"},
    {"place.final.route.switch", "0.05", Synth_set_option::Kind::file, "RUDY mean route overflow at or below which auto latches RSMT"},
    {"place.final.route.target", "0.000000001", Synth_set_option::Kind::file, "active mean route overflow success level (nonnegative, <= switch)"},
    {"place.final.route.hold", "1", Synth_set_option::Kind::integer, "consecutive qualifying route samples before auto switches (1..1000)"},
    {"place.final.route.probe", "false", Synth_set_option::Kind::file, "convergence probe: false, true/rsmt; bounded feedback on failure"},
    {"place.final.route.probe_iterations", "100", Synth_set_option::Kind::integer, "maximum additional GP iterations after a failed RSMT probe (1..10000)"},
    {"place.routability_charge_compensation", "true", Synth_set_option::Kind::boolean,
     "rebalance charges with RUDY inflation; false reproduces the earlier R4 charge model"},
    {"place.routability_fixed_charge_level", "true", Synth_set_option::Kind::boolean,
     "with charge compensation, fixed macros keep at least the free core's charge level so they do not pull cells in"},
    {"place.runaway_plateau_samples", "0", Synth_set_option::Kind::integer,
     "GP: stop a density plateau (overflow not 1% lower for N 20-iteration samples, weight 8x) at the least-overflow sample; 0 off"},
    {"place.routability_macro_weight", "1", Synth_set_option::Kind::file,
     "direct RUDY channel pressure on movable macros; quadratic below capacity too; zero disables"},
    {"place.routability_macro_range", "2", Synth_set_option::Kind::file, "macro channel pressure reach in density bins (0,16]"},
    {"place.preserve_imported_ties", "false", Synth_set_option::Kind::boolean,
     "preserve characterized imported shared tie masters and nets for fixed-netlist physical replay"},
    {"place.debug_allow_no_tie_cell", "false", Synth_set_option::Kind::boolean,
     "warn and skip missing Liberty/LEF tie cells for placement and timing estimates only. Affected pins float and the layout cannot be fabricated"},
    {"place.unknown_const", "error", Synth_set_option::Kind::file,
     "error refuses a mapped net tied to an unknown (X) constant; zero ties those bits low, a legal refinement of a don't-care"},
    {"place.io_iterations", "500", Synth_set_option::Kind::integer, "automatic IO prototype iteration cap; zero uses place.iterations"},
    {"place.schedule_iterations", "500", Synth_set_option::Kind::integer, "GP annealing horizon; zero uses iteration budget"},
    {"place.timing_driven", "true", Synth_set_option::Kind::boolean,
     "post-synth timing weights and placed-RC refinement for full placement; false disables for debugging; requires OpenTimer"},
    {"place.timing_rounds", "3", Synth_set_option::Kind::integer, "timing-driven placement checkpoints (1..8)"},
    {"place.legalize.eco_connectivity_weight", "0", Synth_set_option::Kind::file,
     "incident-net wirelength cost during edited-cell legalization, 0..100; zero keeps nearest-seed placement"},
    {"place.legalize.bin.max_density", "0.8", Synth_set_option::Kind::file, "hard per-bin density cap for terminal legalization"},
    {"place.legalize.bin.grid", "route", Synth_set_option::Kind::file,
     "terminal legalization bins per axis: route = the routing grid (bounded for tiny cores), or an explicit 1..1024"},
    {"place.legalize.local_pair_fraction", "0.5", Synth_set_option::Kind::file, "local SAT occupancy budget as a fraction of target density"},
    {"place.legalize.padding_sites", "1", Synth_set_option::Kind::integer, "reserved sites on each side of terminally legalized cells"},
    {"place.legalize.remainder_wire_weight", "4", Synth_set_option::Kind::file,
     "wirelength weight when relocating unprotected cells; 0 uses displacement only"},
    {"place.legalize.padding_max_extra_rows", "0", Synth_set_option::Kind::integer,
     "relax noncritical padding if it adds more than this many rows of movement; 0 disables"},
    {"place.legalize.critical_padding_sites", "0", Synth_set_option::Kind::integer, "reserved sites on each side of protected critical cells"},
    {"place.legalize.pin_density_per_inverter", "0", Synth_set_option::Kind::file,
     "signal pins per minimum inverter footprint above which terminally legalized cells take extra side padding; 0 disables"},
    {"place.legalize.pin_footprint_per_inverter", "0", Synth_set_option::Kind::file,
     "signal pins per minimum inverter footprint of its own rows a terminally legalized cell may show with its padding; 0 disables"},
    {"place.legalize.pin_padding_critical", "false", Synth_set_option::Kind::boolean,
     "pin-density padding and pin footprint also apply to the protected critical cells"},
    {"place.legalize.pin_padding_max", "3", Synth_set_option::Kind::integer, "most extra sites per side a cell takes for pin density"},
    {"place.legalize.pin_padding_rows", "4", Synth_set_option::Kind::integer, "rows of movement beyond which a cell gives up its pin-density padding"},
    {"place.legalize.critical_fanin_depth", "0", Synth_set_option::Kind::integer, "optional untimed side-input support depth for critical cells, 0..8"},
    {"place.legalize.joint_minimize_total", "true", Synth_set_option::Kind::boolean, "minimize total critical SAT displacement after maximum displacement"},
    {"place.legalize.candidates", "12", Synth_set_option::Kind::integer, "retained legal positions per SAT endpoint and anchor"},
    {"place.legalize.pair_move_sites", "4", Synth_set_option::Kind::integer, "maximum SAT displacement in sites from original GP coordinates"},
    {"place.legalize.pair_move_rows", "1", Synth_set_option::Kind::integer, "maximum SAT displacement in rows from original GP coordinates"},
    {"place.legalize.critical_pair_limit", "256", Synth_set_option::Kind::integer, "global critical SAT proposal budget; zero disables alignment"},
    {"place.legalize.local_pair_limit", "0", Synth_set_option::Kind::integer, "local SAT proposal budget; zero disables local pairs"},
    {"place.legalize.timing_corrections", "0", Synth_set_option::Kind::integer, "optional bounded local timing correction attempts after detail, 0..2"},
    {"place.legalize.timing_strength", "0", Synth_set_option::Kind::file, "optional timing displacement scaling, 0..99; zero keeps legacy legalization"},
    {"place.timing_max_weight", "2", Synth_set_option::Kind::file,
     "weight of the worst failing net, finite, 1..100. Every timed non-clock net is weighted by its slack relative to the "
     "clock period of its own domain: comfortable nets weigh 1, rising to the midpoint "
     "between 1 and this at zero slack, and failing nets share the other half by how far they are toward the worst one; "
     "1 turns weighting off. Global placement uses these weights with timing_pull=0, detailed placement always"},
    {"place.timing_min_weight", "0.5", Synth_set_option::Kind::file,
     "legacy slack-rank weights only (the timing source reports no clock period): weight of the best-slack net, in (0,1]"},
    {"place.timing_exponent", "1", Synth_set_option::Kind::file,
     "shape of the timing weight and of the pull of timing_pull, in (0,8]: the criticality (0 at a slack of 0.2 clock periods, 0.5 at "
     "zero slack, 1 on the worst failing net) is raised to this power; above 1 concentrates the weight on the most critical nets"},
    {"place.timing_pull", "4", Synth_set_option::Kind::file,
     "how hard global placement and its quadratic seed pull the reader of the slowest path to its driver, in net weights on top of the "
     "weight 1 of every net, 0..100. The pull falls to nothing for a path a fifth shorter, reaches at most a fifth of the readers, and "
     "grows with the distance as the delay of the wire does; 0 weighs whole nets by timing_max_weight instead"},
    {"place.timing_spread_weight", "0", Synth_set_option::Kind::file,
     "extra routing/local spreading protection from incident timing weights, [0,1]; 0 off, 1 inverse-weight response. Needs the weights "
     "of whole nets (timing_pull=0)"},
    {"place.macro.detailed", "true", Synth_set_option::Kind::boolean,
     "run detailed cell placement in the movable-macro stage when cell legalization is enabled"},
    {"place.macro.ware_as_macro", "all", Synth_set_option::Kind::file,
     "group WARE cells as zero-halo macros during macro placement only. all groups memory and add, a comma-separated list selects kinds, empty disables grouping"},
    {"place.macro.legalize_cells", "false", Synth_set_option::Kind::boolean,
     "opt in to native cell legalization (including Abacus) in the whole-design macro stage; default legalizes hard macros only"},
    {"place.final.timing_start", "200", Synth_set_option::Kind::integer,
     "minimum final GP iterations before timing checkpoints or adaptive timing trials; final reports remain enabled"},
    {"tech_node_nm", "auto", Synth_set_option::Kind::file,
     "process node in nm for unplaced estimates without physical data. auto reads Liberty technology_node_nm, process_node_nm, or a node labeled nm in the library name"},
    {"wire_rc", "auto", Synth_set_option::Kind::file,
     "wire resistance and capacitance per micron: auto uses technology LEF, then the Liberty wire-load model or a nominal local metal estimate when the node is known. "
     "Supply R,C in ohm/um,fF/um, 0 for ideal wires, or a set_layer_rc/set_wire_rc file. Unplaced lengths use cell footprints and utilization, "
     "the Liberty fanout curve, or node-scaled inverter footprints in that order"},
    {"wire_fit", "", Synth_set_option::Kind::file,
     "wire delay model of unplaced nets and of synth.backsynth.def (synth/bsyn/rcpred.md): a JSON fit whose members override the model "
     "derived from synth.lef and synth.wire_rc. The timer takes the resistance and capacitance of a fit that names them, or else those of "
     "synth.wire_rc. For synth.map.spef, ware_stretch scales local generated wire lengths by role and fanout. A fit with every "
     "per-technology input skips the derivation. A run with synth.map.spef or synth.backsynth.def writes the fit it used to "
     "<workdir>/synth/wire_fit.json"},
    {"wire_spread", "color", Synth_set_option::Kind::file,
     "unplaced length of a net. color: every reader is a few cells away from the driver, plus a share of the side of the colors the net "
     "connects for a wide net or one that leaves its color, or of the whole design when it reaches a port. It also applies to a Liberty "
     "fanout curve that is shorter. none packs the cells of the net together, short of placement"},
    {"timing.work_per_pin", "auto", Synth_set_option::Kind::file,
     "incremental timing work per bound pin per whole-design sizing pass, auto for BSYN, 0 for unlimited. Final checks always run"},
    {"timing.fast_candidates", kDefaultFastCandidates, Synth_set_option::Kind::auto_boolean,
     "limit constrained BSYN comparison sizing to critical paths or one strength step per timing update. "
     "auto limits large candidates, true limits all candidates. Independent of final sizing. Explicit local sizing takes precedence"},
    {"timing.local_sizing", kDefaultLocalSizing, Synth_set_option::Kind::auto_boolean,
     "auto uses critical paths and joint driver and tree sizing for constrained BSYN with fast timing and virtual data loads. "
     "An explicit fast_candidates value selects the comparison flow unless local_sizing is true"},
    {"timing.frozen_sweeps", "0", Synth_set_option::Kind::integer,
     "experimental local sizing with frozen timing for 1, 2 or 4 sweeps per check, 0 disables"},
    {"timing.frozen_handoff_sweeps", "0", Synth_set_option::Kind::integer,
     "experimental strength sweeps before joint sizing at synthesis export, 1, 2 or 4 per check, 0 disables. "
     "No effect in a run that exports no synthesis netlist"},
    {"timing.targets", "false", Synth_set_option::Kind::boolean, "enable the shared native setup criticality selector"},
    {"timing.window_percent", kDefaultTimingWindowPercent, Synth_set_option::Kind::file,
     "setup target window as a percent of the larger of requested and achieved period per timing relation [0,100]. "
     "Final synthesis sizing also protects this percentage of each critical path when downsizing and removing buffers (0 disables that recovery)"},
    {"timing.max_cell_percent", kDefaultTimingMaxCellPercent, Synth_set_option::Kind::file,
     "maximum percent of timed editable mapped combinational occurrences to target (design sizing looks at every cell in "
     "the window and changes at most this many in one sweep, and at least one when the percentage is not 0), and of "
     "timed nets the placed global-route buffer planner "
     "treats as critical; fewer when fewer are in the window [0,100]"},
    {"timing.driver_load", "total", Synth_set_option::Kind::file,
     "total|effective: what a cell drives in every step that times with the fast engine. total: the whole load of its net, as the Liberty "
     "tables were measured. effective: what it sees of the load through the resistance of a placed or routed wire, as sign-off timers "
     "count, and early (hold) edges then find the smallest capacitances of the Liberty pin ranges behind that wire. A cell in front of a long "
     "wire gets faster and the end of its edge slower. Estimated wires and planned buffer trees keep the whole load. Costs timing runtime"},
    {"timing.default_arcs", "false", Synth_set_option::Kind::boolean,
     "time the unconditional Liberty arc of a pin pair next to its conditional (`when`) arcs in every state of the inputs, as sign-off timers do "
     "by default. false: it stands for the states that the conditions leave, so that a library whose conditions cover every state "
     "never uses it. Read by every step that times with the fast engine, from synthesis to the final report"},
    {"timing.clock_credit", "same_edge", Synth_set_option::Kind::file,
     "same_edge|same_pin: which pins of the clock a launch and its capture share. The difference between the early and the late arrival at "
     "the last shared pin does not count against the check. same_edge: pins that both pass with the same edge, so none for a path of half "
     "a cycle. same_pin: whatever the edges are, and opposite ones share the smaller of their two differences"},
    {"timing.engine", "fast", Synth_set_option::Kind::file,
     "fast|opentimer|compare: the timing engine of `lhd synth` -- the synthesis timing report (timing.json) and the placement "
     "ranking. fast = the native engine (pass/timing: SDC, placed RC, or the synthesis wire estimate before placement: the "
     "per-length RC and net lengths from synth.wire_rc). opentimer = OpenTimer, for debugging and validation; compare "
     "runs both for the placement ranking and logs the agreement"},
    {"place.timing_profile", "false", Synth_set_option::Kind::boolean, "log disjoint STA cost buckets for every physical timing evaluation"},
    {"place.timing_milestones", "0.5,0.3,0.2,0.1", Synth_set_option::Kind::file,
     "GP overflow levels (descending, in (0,1]) at which net weights are refreshed from the current placement RC, each "
     "once per GP stage; with the post-synthesis seed and the final sample a run refreshes its weights 3 to 6 times"},
    {"place.final.timing_schedule", "fixed", Synth_set_option::Kind::file,
     "fixed|late: late uses 4x, 2x, then 1x macro.timing_interval over the first half, next quarter and last quarter after "
     "warm-up"},
    {"place.handoff.taps", "false", Synth_set_option::Kind::boolean,
     "technology-profile fixed tap/endcap generation and cut rows; requires fresh final terminal legalization"},
    {"place.pg", "none", Synth_set_option::Kind::file,
     "native grid after final legalization: auto reads LIBRARY LHD_POLICY from the supplied LEFs, none/off disables it"},
    {"place.pg.channel.patches", "", Synth_set_option::Kind::file,
     "experimental PG channels: semicolon-separated style,layer,xl,yl,xh,yh in microns; style skip or gap; empty disables"},
    {"place.pg.macro_pin_overlap", "false", Synth_set_option::Kind::boolean,
     "native power grid: keep a macro whose own power and ground pin shapes overlap in its LEF (a generated SRAM macro) "
     "with a warning instead of failing the export"},
    {"place.pg.channel.max_ir_drop", "", Synth_set_option::Kind::file,
     "maximum additional channel IR drop in volts for independent validation; empty leaves IR acceptance unconfigured"},
    {"place.preroute", "false", Synth_set_option::Kind::boolean, "signal pre-routing after final placement and repair"},
    {"place.preroute.capacity", "0.30", Synth_set_option::Kind::file, "maximum fraction of usable tracks reserved per layer and gcell, 0..1"},
    {"place.preroute.setup_margin_percent", "auto", Synth_set_option::Kind::file,
     "minimum pre-route setup slack as a percentage of the critical path delay; auto = 1.5 FO4 of the Liberty's smallest NOT cell"},
    {"place.preroute.hold_margin_percent", "auto", Synth_set_option::Kind::file, "minimum hold slack as a percentage of the critical path delay; auto = two HOLD_BUF delays"},
    {"place.preroute.hold_buffer", "auto", Synth_set_option::Kind::file, "Liberty hold buffer; auto uses the profile default"},
    {"place.preroute.nominal_slew_percent", "auto", Synth_set_option::Kind::file,
     "HOLD_BUF nominal input slew as a percentage of the critical path delay, at fanout-one load; auto = the HOLD_BUF's own output slew driving one copy of "
     "itself (the fixed point of a buffer chain)"},
    {"place.preroute.net_work", "20000", Synth_set_option::Kind::file,
     "work steps one pre-route net may spend (search, access and timing checks; deterministic); replaces the retired "
     "place.preroute.budget_ms (10 ms of the reference run)"},
    {"place.preroute.stage_work", "20000000", Synth_set_option::Kind::file,
     "work steps of the whole pre-route stage (deterministic); replaces the retired place.preroute.stage_budget_ms "
     "(10 s of the reference run)"},
    {"place.preroute.bins", "64", Synth_set_option::Kind::integer, "pre-route capacity/RSMT bins per axis, 1..512"},
    {"place.preroute.max_rows", "0", Synth_set_option::Kind::integer, "maximum original-net pin Y span in rows; 0 unlimited"},
    {"place.preroute.max_sites", "0", Synth_set_option::Kind::integer, "maximum original-net pin X span in sites; 0 unlimited"},
    {"place.final.independent_timing", "false", Synth_set_option::Kind::boolean,
     "start final cells with synthesis weights, then refresh timing after density settles instead of inheriting macro weights"},
    {"place.macro.seed_method", "auto", Synth_set_option::Kind::file,
     "macro arrangement: auto uses a learned workdir state unless place.learn=off, otherwise free. "
     "Explicit free, color-quadratic or hierarchy-spread overrides it"},
    {"place.macro.seed_state", "", Synth_set_option::Kind::file, "replay a measured memory arrangement at the macro stage from a placement state JSON file"},
    {"place.macro.measure", "false", Synth_set_option::Kind::boolean,
     "report macro handoff area, WNS, TNS and estimated single-clock MHz in macro_handoff.json"},
    {"place.macro.arrangement_search", "auto", Synth_set_option::Kind::file,
     "macro plan tries the generator arrangements beside its own and keeps the one with the shortest wires (see .metric): auto (two or more hard "
     "macros, constrained timing, and its own solve left the wires over three times as long as at their shortest), true, false"},
    {"place.macro.arrangement_search.candidates", "color-quadratic,hierarchy-spread", Synth_set_option::Kind::file,
     "generators the macro plan explores (comma list)"},
    {"place.macro.arrangement_search.cell_iterations", "0", Synth_set_option::Kind::integer,
     "macro-stage GP iterations of a generator's candidate (cells around its fixed macros); 0: the macro stage's own budget"},
    {"place.macro.untangle", "0", Synth_set_option::Kind::integer,
     "macro stage: rounds of bus-ordered virtual pins on a regular grid of square tiles, shifted half a tile every other round, "
     "the cells settling against them (macros keep their poses); 0: off"},
    {"place.macro.start_swap", "", Synth_set_option::Kind::file,
     "diagnostic: A,B macro instances trade centers at the start of the macro stage (both stay movable)"},
    {"place.macro.start_def", "false", Synth_set_option::Kind::boolean,
     "diagnostic: write macro/start.def, the macro stage's starting pose (seeded macros, cells after the quadratic seed)"},
    {"place.macro.untangle.tile_rows", "256", Synth_set_option::Kind::integer, "untangle tile side in placement rows"},
    {"place.macro.untangle.iterations", "50", Synth_set_option::Kind::integer, "GP iterations of each untangle round with frozen pins"},
    {"place.macro.arrangement_search.metric", "hpwl", Synth_set_option::Kind::file,
     "how candidates compare: hpwl (smaller by margin_pct) or wns (larger by margin_ps)"},
    {"place.macro.arrangement_search.margin_pct", "2", Synth_set_option::Kind::file,
     "HPWL percent a generator must save over free to replace it (metric=hpwl)"},
    {"place.macro.arrangement_search.eval_iterations", "", Synth_set_option::Kind::file,
     "empty: compare the macro-stage handoffs; a comma list of final-cell GP lengths scored from each handoff (0: the final pass's count), the last selects"},
    {"place.macro.arrangement_search.margin_percent", "0", Synth_set_option::Kind::file,
     "setup WNS a generator's score must gain over free's to replace it, as a percentage of the critical path delay (metric=wns)"},
    {"place.macro.timing_interval", "50", Synth_set_option::Kind::integer,
     "macro GP timing checkpoint cadence; 0 disables; inherits FP movement/density gate and update budget; no resizing"},
    {"place.timing_smoothing", "0.5", Synth_set_option::Kind::file,
     "new target share in timing weight updates [0,1]; 0 holds prior weights, 1 applies targets directly"},
    {"place.resynth", "true", Synth_set_option::Kind::boolean,
     "try proved critical-cone resynthesis with local placement and timing acceptance in full timed placement"},
    {"place.resynth.capture", "", Synth_set_option::Kind::file,
     "limit cone resynthesis to the combinational driver of this physical flip-flop's data input (exact instance name)"},
    {"route", "false", Synth_set_option::Kind::boolean,
     "route the placed design as a last stage of this command: placement hands the router its "
     "wished positions and the cells get their legal sites there (dr.sites_first), so nothing legalizes before it. Needs full placement with "
     "timing and turns the native clock tree on (an imported floorplan keeps its own). The delivered DEF is the routed one"},
    {"dr.sites_first", "true", Synth_set_option::Kind::boolean,
     "with route: give every cell a legal site before the route guides and the first wire, all cells of the rows at once with little movement. "
     "Repeaters and the cells of the clock tree may stand in the macro margins, other cells once the global route was short of room. "
     "false: a cell takes its site when a net first needs it, "
     "which leaves nets open in full rows"},
    {"dr.abacus", "false", Synth_set_option::Kind::boolean,
     "with dr.sites_first=false: use Abacus positions as site-selection targets during detailed routing"},
    {"dr.work_limit", "0", Synth_set_option::Kind::file,
     "with route: search expansions one run of the routing loop may spend; the nets not reached stay unrouted (reason "
     "work_limit). Deterministic: the same count on any machine and load. Replaces the retired CPU-seconds "
     "route.time_limit at 2,000,000 expansions per old CPU second; 0 is no limit (dr.retry_frac and "
     "dr.repair_retries decide when the router moves on)"},
    {"dr.watchdog_s", "86400", Synth_set_option::Kind::file,
     "with route: wall seconds one run of a routing loop (signal, clock stage, post-route repairs) or one SAT pick may "
     "take before the run FAILS with an error naming the stage and the counters (pops, expansions, nets routed). A "
     "livelock guard only: it never changes a routed result; 0 is off"},
    {"dr.retry_frac", "2", Synth_set_option::Kind::file,
     "with route: route-first stops after this many repeated route calls per net and hands what is left to the repair passes"},
    {"dr.repair_retries", "2", Synth_set_option::Kind::file,
     "maximum repeated route calls per net handed to repair, subject to the minimum budget set by dr.repair_floor"},
    {"dr.post_size", "false", Synth_set_option::Kind::boolean,
     "with route and dr.timing: post-route in-place sizing on the routed RC (B9). Drivers over max transition/capacitance and "
     "drivers on the worst setup paths get a larger cell of the same function that fits in place (same width, or free sites "
     "to its right); only their nets (and nets near changed cell geometry) are routed again; the router verifies the whole "
     "design; cells whose nets fail or get a new finding go back; a round is kept only with no new unrouted net or finding "
     "and better setup; route/post_size.json. Off by default (the last user-approved value)"},
    {"dr.post_size_rounds", "2", Synth_set_option::Kind::file,
     "with dr.post_size: sizing rounds at most (each routes the batch, then at most three more router calls to repair it)"},
    {"dr.post_size_trials", "0", Synth_set_option::Kind::file,
     "changes of a cell tried on the timer per round at most in the sizing after the hold repair of the default flow "
     "(detail_router.final_size), for example 1000: the timer then chooses the changes, each on top of those before it, half of a refused "
     "batch is tried again, and dr.post_size_rounds is 4 and dr.post_size_cells 100 unless they are set. 0: estimates choose"},
    {"dr.coupling_window_percent", kDefaultDrCouplingWindowPercent, Synth_set_option::Kind::file,
     "after final sizing with routed extraction and a physical clock tree, try moving coupled signals next to paths within this "
     "percentage of the worst delay. Keep the verified route only on a setup improvement. 0 disables the pass"},
    {"dr.post_size_target_percent", "0", Synth_set_option::Kind::file,
     "with dr.post_size: target routed setup slack for candidate selection, as a percentage of the critical path delay"},
    {"dr.post_size_cells", "100", Synth_set_option::Kind::file, "with dr.post_size: cells resized per round at most, by gain per touched net"},
    {"dr.hold_repair", "true", Synth_set_option::Kind::boolean,
     "with route: repair hold after the route on the routed RC: chains of the smallest buffer between failing "
     "endpoints and their driver, one shared chain at the start net (launch flop output or input port) of several failing "
     "endpoints, each delay bounded by the setup slack of the pins it delays; only the cut nets are routed again; a round is kept "
     "only with no new unrouted net or finding, better hold and setup WNS not below min(before, margin); route/post_hold.json"},
    {"dr.hold_repair_rounds", "auto", Synth_set_option::Kind::auto_integer,
     "with dr.hold_repair: maximum repair rounds, plus as many for unshared start nets (dr.hold_min_share). "
     "Auto runs one round or up to three with an explicit hold target."},
    {"dr.hold_target_percent", "1", Synth_set_option::Kind::file, "with dr.hold_repair: the hold slack (% of critical path delay) every endpoint should reach"},
    {"dr.hold_setup_margin_percent", "1", Synth_set_option::Kind::file, "with dr.hold_repair: setup slack (% of critical path delay) every delayed pin keeps"},
    {"dr.hold_max_chain", "16", Synth_set_option::Kind::integer, "with dr.hold_repair: delay cells per chain at most"},
    {"dr.hold_min_share", "2", Synth_set_option::Kind::integer, "with dr.hold_repair: failing endpoints a shared chain at their start net must serve; one is enough for an endpoint no other repair can serve, in up to dr.hold_repair_rounds rounds after the others"},
    {"dr.hold_capture_after_shared", "false", Synth_set_option::Kind::boolean,
     "after a shared launch-side delay is accepted, repair any remaining hold deficit at each affected endpoint"},
    {"dr.hold_max_cells", "0", Synth_set_option::Kind::integer, "with dr.hold_repair: delay cells per round at most (0: no cap)"},
    {"dr.hold_by_coverage", "false", Synth_set_option::Kind::boolean,
     "with a binding hold area or cell limit, address the worst affordable deficit first, then maximize estimated violations closed per cell"},
    {"dr.hold_protect_fanout", "0", Synth_set_option::Kind::integer,
     "with dr.hold_repair: preserve existing routed signal nets with at least this many loads (0 disables)"},
    {"dr.hold_route_attempts", "8", Synth_set_option::Kind::integer,
     "maximum localized route attempts per hold-repair round; each takes out the fixes behind the new findings of the one before and "
     "routes only what that opens"},
    {"dr.hold_keep_wns", "true", Synth_set_option::Kind::boolean,
     "with dr.hold_repair: every delayed pin keeps at least the design's setup WNS of before the repair (and the margin), so "
     "the frequency the design reaches changes by no more than dr.hold_setup_tolerance_percent allows; false: only the margin"},
    {"dr.hold_max_area_frac", "0.025", Synth_set_option::Kind::file,
     "with dr.hold_repair: the delay cells add at most this share of the placed standard-cell area (0: no cap)"},
    {"dr.hold_setup_tolerance_percent", "1", Synth_set_option::Kind::file, "with dr.hold_repair: cumulative setup loss below the floor as a percentage of the initial critical path delay"},
    {"dr.hold_path_setup", "false", Synth_set_option::Kind::boolean,
     "with dr.hold_repair: a delay chain at the end of a path gets only the setup slack that the shared chain at its start leaves; false: "
     "each chain is planned on the slack of its own pins"},
    {"dr.hold_on_incomplete", "false", Synth_set_option::Kind::boolean,
     "with dr.hold_repair: repair hold also when the route left nets unrouted; false skips the repair then "
     "(route/post_hold.json: route incomplete), since such a route fails anyway and the repair only spends router calls"},
    {"dr.hold_skip_unfixable", "false", Synth_set_option::Kind::boolean,
     "with dr.hold_repair: no repair when the worst hold deficit (hold target less the routed hold WNS) exceeds what the "
     "longest chain adds (hold_max_chain times the delay cell's estimate): a clock-latency problem buffers cannot close "
     "(route/post_hold.json: unfixable)"},
    {"dr.hold_min_gain_percent", "0", Synth_set_option::Kind::file,
     "with dr.hold_repair: after a kept round that raised the hold WNS by less than this percentage of the critical path delay and cut the failing endpoints by less than hold_min_gain_frac of them, no further round (0: off)"},
    {"dr.hold_min_gain_frac", "0", Synth_set_option::Kind::file,
     "with dr.hold_repair: the failing-endpoint share a round must cut to run another when its hold WNS gain is below the hold_min_gain_percent threshold (0: off)"},
    {"dr.hold_buffer", "auto", Synth_set_option::Kind::file,
     "with dr.hold_repair: the delay cell; auto: the smallest-area buffer of the Liberty that is not dont_use"},
    {"dr.timing", "true", Synth_set_option::Kind::boolean,
     "with route: extract the RC of the routed nets from their wires (layer RC of the platform file) and time the design on "
     "it; qor route.wns_ps/tns_ps, and the timing reported after routing is post-route"},
    {"route.timing_coupling", "", Synth_set_option::Kind::file,
     "per-layer capacitance profile with layers[name].ground_ff_um, layers[name].coupling_ff_um per adjacent track, and optional via_ff. "
     "Clock planning estimates occupied tracks from placed pins and routing capacity. Routed timing measures adjacent parallel overlap."},
    {"route.timing_si", "1", Synth_set_option::Kind::integer,
     "with synth.timing.engine=fast: crosstalk in the routed timing (default 1; worse but more realistic). The coupling between adjacent routed "
     "nets, counted at a fixed Miller factor of 1, is rescaled per net by the switching windows of each pair (up to 2x for setup "
     "when the neighbour can switch the opposite way at the same time, down to 0x for hold when it can switch the same way); the "
     "windows come from the timing itself, so this many window rounds at most (0: off). qor route.si"},
    {"dr.sat_repair", "12", Synth_set_option::Kind::file,
     "with route: in a repair pass that starts with few leftovers (route.sat_left), a SAT solver picks one of several routes "
     "for up to this many small nets around a failed pin (0: off)"},
    {"dr.joint_rows", "2", Synth_set_option::Kind::integer, "with route: legalize while routing gives a cell a site within this many rows of its placed row"},
    {"dr.atomic", "1", Synth_set_option::Kind::file,
     "with route: recovery 2 as transactions. Each repair of a failed net (slide its cell, move it to one of the nearest free "
     "sites, reserve its pins, rip what closes it in) runs with its whole rip-up chain and is kept only when more nets are "
     "routed, else undone exactly, so these passes cannot lose a net; when one gains nothing the rip-up queue gets the remaining passes. 0: only the queue"},
    {"clock.route_stage", "false", Synth_set_option::Kind::boolean,
     "site the clocked cells and route their clock nets before the signal route. A late PCRS tree already runs this "
     "stage. With an early tree this option requests the separate stage and repeats the final placement around the fixed clock"},
    {"dr.gcell_bind", "true", Synth_set_option::Kind::boolean,
     "with route: bind route-first to the global route. The final placement is global-routed once more and its gcells are "
     "handed to the router: route-first searches a net only in the gcells of its global route and sites a cell only in its "
     "gcell; what fails that way goes to route/gcell_fail.tsv per gcell and kind, and the recovery passes are free"},
    {"dr.gcell_repair", "auto", Synth_set_option::Kind::auto_boolean,
     "auto enables repair with late data buffers and gcell binding. Check detailed routes against live global edge reservations and reroute affected waiting nets on a conflict"},
    {"dr.gcell_margin", "1", Synth_set_option::Kind::file, "with dr.gcell_bind: gcells a net's search may leave its global route by"},
    {"dr.gcell_cell_margin", "1", Synth_set_option::Kind::file, "with dr.gcell_bind: gcells a cell's site may leave its gcell by"},
    {"dr.upper_wide_pads", "true", Synth_set_option::Kind::boolean,
     "Allow an upper routing layer when its via pad needs clearance on the adjacent track below"},
    {"dr.recover_expansion_ratio", "2", Synth_set_option::Kind::file,
     "with route: search expansions all repair passes together may spend, in multiples of pass 0's (deterministic); 0: no limit. "
     "2 since 2026-11-30, measured after the retry pass (recover_expansion_after_retry)"},
    {"dr.recover_expansion_after_retry", "1", Synth_set_option::Kind::file,
     "with dr.recover_expansion_ratio: 1 measures the ratio against pass 0 plus the retry pass (pass 1, never capped) and "
     "caps only the passes after it; 0: against pass 0, all repair passes"},
    {"dr.post_atomic_stop", "40", Synth_set_option::Kind::file,
     "with route: a repair pass of plain rip-up chains ends, with the passes, as soon as it has this many routed nets fewer "
     "than at its start, checked between chains. The router retains the better state. 0 disables the limit"},
    {"dr.partial_ripup", "true", Synth_set_option::Kind::boolean,
     "with route: a repair pass first lets a failed net go through others, which lose only the metal in its way and are "
     "joined again. A net that full tile edges stop first gets other nets moved to freer ones in the global route. All the "
     "nets a repair touched end connected, or everything goes back"},
    {"dr.recover_total", "0", Synth_set_option::Kind::file,
     "with route: search all recovery transactions may spend, in net budgets per net left; 0 keeps "
     "the router's 0.5"},
    {"dr.recover_expand", "0", Synth_set_option::Kind::file,
     "with route: search expansions all recovery repairs of one failed net may spend, in per-call budgets; 0 keeps the "
     "router's 8"},
    {"dr.recover_calls", "0", Synth_set_option::Kind::file,
     "with route: route calls all recovery repairs of one failed net may make in a pass; 0 keeps the router's 512"},
    {"dr.recover_victims", "0", Synth_set_option::Kind::file, "with route: most nets one crossing repair of the recovery may rip; 0 keeps the router's 8"},
    {"dr.txn_calls", "0", Synth_set_option::Kind::file,
     "with route: route calls one recovery transaction (its whole rip-up chain) may make; 0 keeps the router's 64"},
    {"dr.budget_retry_mult", kDefaultDrBudgetRetryMult, Synth_set_option::Kind::file,
     "with route: a connection whose search ended on its budget gets this many times the budget on its next attempts "
     "(deterministic); 0 or 1: off"},
    {"dr.guide_heur", "true", Synth_set_option::Kind::boolean,
     "with dr.gcell_bind: a bound connection's search heuristic is the larger of the distance to its aim and the walk "
     "along its global route's gcells less two gcells (a guided search)"},
    {"dr.search_closed", "true", Synth_set_option::Kind::boolean,
     "with route: a search state whose moves were expanded is not reopened by a cheaper arrival (a weighted search keeps its "
     "weight as the bound)"},
    {"dr.leftover_tube", "2", Synth_set_option::Kind::file,
     "widen the guide by this many gcells during repair. With live edge reservations the guide binds the first repair of a net, zero uses "
     "the normal margin, and a net that found no route in it may leave it within the edge capacities. Without reservations zero disables "
     "the initial guided attempt"},
    {"route.io_layers", "", Synth_set_option::Kind::file,
     "inclusive LOW:HIGH range in LEF signal-layer order for automatic IO pins and chunk contacts, with both H and V directions. "
     "Empty keeps the technology's default IO pair and the chunk track policy"},
    {"route.layers", "", Synth_set_option::Kind::file,
     "inclusive LOW:HIGH signal-wire range for global capacity and detailed routing; lower layers remain available for pin "
     "access. Empty: the technology profile's signal metals, else every connected layer except top metals whose spacing does not fit "
     "their track pitch"},
    {"dr.trunk_min_rows", "32", Synth_set_option::Kind::integer,
     "minimum projected branch span in standard-cell row heights for an ordinary signal to receive an upper-metal discount"},
    {"dr.hi_cost", "1", Synth_set_option::Kind::file,
     "relative upper-metal wire cost; a price advantage over local metal requires lower wire-plus-via delay, and ordinary signals must span trunk_min_rows"},
    {"clock.route_trunk_spacing", "false", Synth_set_option::Kind::boolean,
     "protect long upper-metal clock wires by reserving adjacent free tracks during detailed routing"},
    {"clock.route_trunk_discount", "0", Synth_set_option::Kind::file,
     "additional fraction off clock wire cost on a higher layer with better wire-plus-via delay (0 to 1); clocks have no row minimum"},
    {"dr.port_access_retry", "false", Synth_set_option::Kind::boolean, "retry nearby terminals with distinct via approaches before widening the search"},
    {"dr.retry_failed_branch", "true", Synth_set_option::Kind::boolean,
     "on a routing retry, visit the Steiner branch of the last trapped sink before its siblings"},
    {"dr.retry_branch_history", "0", Synth_set_option::Kind::integer, "visit branches to this many recently trapped sinks first on a routing retry"},
    {"dr.pin_window_probes", "0", Synth_set_option::Kind::integer, "maximum diagnostic eight-sink searches for post-route pin windows (0 disables)"},
    {"dr.pin_window_terminals", "0", Synth_set_option::Kind::integer,
     "try a fixed-placement window around every terminal when the open nets have at most this many connections (0 disables)"},
    {"dr.pin_window_batch_terminals", "0", Synth_set_option::Kind::integer,
     "select batches of open nets up to this many terminals for fixed-placement repair, smallest nets first; "
     "preserve every previously connected net (requires pin_window_trials, 0 uses ordinary windows)"},
    {"dr.pin_window_handoff_terminals", "0", Synth_set_option::Kind::integer,
     "skip plain rip-up after stalled atomic repair when every open net has a failed pin and their combined connections fit this limit (requires verified pin-window trials, 0 disables)"},
    {"dr.pin_window_endpoint_batch", "0", Synth_set_option::Kind::integer,
     "group this many open nets at a time for fixed-placement endpoint repair, protecting clocks and handoff wires; "
     "pin_window_trials bounds reroutes and pin_window_joint_checks combines alternatives (0 disables)"},
    {"dr.pin_window_joint_checks", "0", Synth_set_option::Kind::integer,
     "maximum full-layout checks when choosing compatible wires across pin-window trials (0 disables)"},
    {"dr.pin_window_trials", "0", Synth_set_option::Kind::integer,
     "maximum fixed-placement reroutes around blocked pin sites after detailed routing (0 disables)"},
    {"dr.pin_window_first_pass", "false", Synth_set_option::Kind::boolean,
     "run route-first, then verified pin-window DP before ordinary recovery; a non-clean result falls back to the standard full route (requires pin-window trials)"},
    {"dr.pin_window_timing_margin_percent", "0", Synth_set_option::Kind::file,
     "with pin-window trials and joint checks, gather alternatives for placed endpoints within this margin of the worst setup or hold slack, "
     "a percentage of the critical path delay, and select by a wire-RC delay proxy (0 disables)"},
    {"dr.pocket_rip", "0", Synth_set_option::Kind::integer,
     "try rerouting up to this many wires that bound a trapped pin's reachable region before moving its cell"},
    {"dr.access_patterns", "true", Synth_set_option::Kind::boolean,
     "reserve joint pin escapes on shared-track cells during detailed routing, in addition to reservations required by the technology"},
    {"dr.shared_pin_first", "0", Synth_set_option::Kind::integer,
     "route data nets with at least this many sinks on shared-track cells ahead of other data nets"},
    {"dr.detour_max", "3", Synth_set_option::Kind::file,
     "with route: a connection's path may be at most this many times the larger of its guide way and the distance between its "
     "ends, plus one gcell; a longer path is a failure of the connection like the others (every pass and transaction is "
     "judged with it); 0: off"},
    {"dr.detour_slack_percent", "1%", Synth_set_option::Kind::file,
     "with dr.detour_max: a net whose pre-route slack is below this percentage of the critical path delay "
     "gets half the excess (1 + (detour_max - 1) / 2); 0: no tighter bound"},
    {"dr.detour_waive_after", "2", Synth_set_option::Kind::integer,
     "with dr.detour_max: a net whose attempts ended on the bound this many times is routed without it in the repair passes "
     "after the retry (an open net is worse than a long way); 0: never waived"},
    {"dr.seed", "0", Synth_set_option::Kind::integer,
     "with route: salt of the router's main net order among nets whose order key ties; 0 keeps their "
     "input order (today's result), any other value a hashed order of the net index and the seed"},
    {"dr.elastic", "0", Synth_set_option::Kind::file,
     "with route: in route-first, a net that failed on a pin of a settled cell moves that cell (or the "
     "cell at the other end of the failed connection) up to this many sites along its row, or one row up or down, inside "
     "its gcell; the cell's own nets are ripped and routed again after the failed net, kept only when it routes and none "
     "is lost (never a foreign net, never a cell with a critical routed net); 0: off"},
    {"dr.elastic_moves", "4", Synth_set_option::Kind::file, "with dr.elastic: free sites tried per failed net, nearest first"},
    {"dr.verify_repair", "3", Synth_set_option::Kind::file,
     "with route: rounds of rerouting disconnected signal wires and signal nets with geometry violations after verification. "
     "Keep a round only when total findings drop, geometry violations do not increase and no connection is lost. 0 disables repair"},
    {"dr.via_reduce", "2", Synth_set_option::Kind::file,
     "with route: passes of a post-route via reduction: routed signal nets of at most 10 pins with at least 2 vias per pin "
     "are routed again one at a time, every other net fixed (never a clock or PCRS net), with vias priced higher; a new "
     "route stays only with fewer vias and bounded added wire, and the pass is undone when the verify's geometry "
     "findings grow; 0: off"},
    {"dr.via_reduce_cost", "0", Synth_set_option::Kind::file, "with dr.via_reduce: the via price multiple of its searches; 0 keeps the router's 2"},
    {"dr.via_reduce_wire", "0", Synth_set_option::Kind::file,
     "with dr.via_reduce: wire a removed via may add, in plain via costs (dr.via_cost); 0 keeps the router's 1"},
    {"dr.via_reduce_work", "0", Synth_set_option::Kind::file,
     "with dr.via_reduce: search expansions of all its passes, in multiples of the route's (deterministic); 0 keeps "
     "the router's 0.1"},
    {"dr.via_reduce_slack_percent", "0", Synth_set_option::Kind::file,
     "with dr.via_reduce: a net whose pin slack is below this percentage of the critical path delay may lose "
     "vias but never add wire (0: the violating nets)"},
    {"dr.via_cost", "120", Synth_set_option::Kind::file,
     "with route: the detailed router's cost of a via, in DBU of wire on a 36-unit first-layer pitch (scaled with it)"},
    {"dr.m2_cost", "0", Synth_set_option::Kind::file,
     "with route: relative wire cost of the first routed layer; 0 keeps the router's (1.6, or 1.2 on four routed layers "
     "or fewer)"},
    {"dr.m3_cost", "0", Synth_set_option::Kind::file,
     "with route: relative wire cost of the second routed layer; 0 keeps the router's (1.1, or 1.0 on four routed layers "
     "or fewer)"},
    {"dr.ladder", "2", Synth_set_option::Kind::file,
     "with route: search attempts route-first gives a connection before it fails it to repair (0: all 12; the repair passes "
     "always use 12)"},
    {"dr.repair_floor", "0.2", Synth_set_option::Kind::file,
     "with route: the repair passes may always use this many repeated route calls per net of the whole design, however few "
     "nets they are handed"},
    {"dr.fill_cost", "0", Synth_set_option::Kind::file,
     "with route: extra share of the price of a wire where every track of its layer in the gcell is taken (1: twice the price). It "
     "starts at half of the tracks, so nets move to the next layer before the pins below a full one are shut in. Clocks keep "
     "the plain price, and so do all nets without dr.gcell_repair; 0 is off"},
    {"dr.soft_spacing", kDefaultDrSoftSpacing, Synth_set_option::Kind::boolean,
     "during detailed routing, give tracks beside long clock wires and signals in the timing window second priority. "
     "The search makes them available when a clear path would need a long detour"},
    {"dr.space_frac", "0", Synth_set_option::Kind::file,
     "with route: share of the nets, those with the worst slack, that keep the tracks beside their long wires empty where they are "
     "free (0.02: two of a hundred). The wires then couple to fewer neighbours; 0 is off"},
    {"dr.drive_cost", "false", Synth_set_option::Kind::boolean,
     "with route: price the wires of a signal by the delay they give the cell that drives it (its resistance times the capacitance of "
     "the wire, and the resistance of the wire times half the load): a layer that costs the driver more than the lowest one of its "
     "direction gets dearer in proportion, and a long branch takes a higher layer only where that is faster behind this driver. "
     "false: by the resistance and capacitance of the wires alone"},
    {"dr.hweight", "1.05", Synth_set_option::Kind::file,
     "with route: weight of estimated remaining cost in signal searches and local reroutes. A higher weight favors progress toward the target"},
    {"dr.short_search", kDefaultDrShortSearch, Synth_set_option::Kind::boolean,
     "with route: a search that expands fewer stops. It estimates what is left of a connection with the price of the cheapest layer "
     "in each direction, and the later attempts of a connection get dr.budget_retry_mult times the budget of its first one (12,000 "
     "expansions and one for every two stops of its length). The routes change a little"},
    {"dr.pin_guard", "10", Synth_set_option::Kind::file,
     "with route: pitches a lower-layer wire pays for crossing a landing of another net's unrouted pin, times 1 / the "
     "landings that pin has left. The clock stage also guards clearance at fixed pins and discourages long wires on "
     "the pin access layer. Set 0 to disable the guard"},
    {"dr.pin_guard_span_tracks", "0", Synth_set_option::Kind::file,
     "with dr.pin_guard: nets whose pin box is wider (half perimeter, tracks) pay no guard; 0 is every net"},
    {"place.wished", "false", Synth_set_option::Kind::boolean,
     "one legalization: global placement, sizing, buffering and the resynthesis steps keep "
     "the positions global placement wished for, with no legalization or legal local move between them, and the final "
     "solve legalizes once when place.legalize=true. Otherwise the router owns the cell sites"},
    {"place.color_resynth", "false", Synth_set_option::Kind::boolean,
     "whole-color resynthesis inside the final phase: after the first sizing and buffering, a color (one placement block) "
     "on a failing path is mapped again against the arrival and required times placement measured at its boundary, proved "
     "equivalent, and placed again alone; and when the cells do not fit a fixed core, the colors with the most cone area "
     "get a smaller body before the legalizer gives up its padding. At most one timing call and one area call per color"},
    {"place.color_resynth.max_cells", "20000", Synth_set_option::Kind::integer,
     "with color_resynth: the most replaceable cells one color occurrence may have (0: no limit)"},
    {"place.io_resynth", "5", Synth_set_option::Kind::file,
     "whole-color placement-aware resynthesis: critical margin and tightening threshold as percent of the clock period; "
     "0 disables. ABC runs by default with an SDC clock. For native mapping an explicit positive value tries one failing "
     "color before buffer realization. Requires a resolvable SDC clock, full placement with timing and --workdir"},
    {"place.resize", "true", Synth_set_option::Kind::boolean,
     "timing-checked gate sizing, buffer removal and Steiner repair with single-cell legalization. The native mapper's netlist "
     "is first sized as a whole for the placed wires (final_plan.size), and once more when the final solve changed those wires"},
    {"place.buffer_cleanup", "auto", Synth_set_option::Kind::file,
     "auto|true|false: bypass internal non-inverting synthesis buffers on the physical copy before full placement. auto: "
     "when placement resize or the gcell planner rebuilds the buffer trees, except in a netlist whose timing they are part of "
     "(BSYN built its trees against the SDC, see virtual_data_buffers.realize). true: there too"},
    {"place.buffer_cleanup.max_fanout", "256", Synth_set_option::Kind::integer,
     "with buffer_cleanup: keep a synthesis buffer tree whole when its root net reaches more final loads than this (very wide "
     "decode/enable nets that location-based repair does not rebuild); 0 bypasses every tree"},
    {"clock.gate_flatten", "true", Synth_set_option::Kind::boolean,
     "with buffer_cleanup: a clock-gating AND fed by another clock-gating AND takes that gate's inputs "
     "(AND(AND(clk, q0), q1) -> AND3(clk, q0, q1)), so every gated domain sits one gate below its root clock and CTS "
     "balances it against its sibling domains (fewer post-CTS hold fixes); false keeps the cascade"},
    {"place.wl_resynth", "true", Synth_set_option::Kind::boolean,
     "try wirelength-driven local logic changes after global placement in full timed placement and keep a legalized timing-safe improvement"},
    {"place.virtual_buffers", "true", Synth_set_option::Kind::boolean,
     "with buffer_cleanup: every bypassed synthesis buffer tree becomes a virtual node (driver, loads, synth.fanout.max) that "
     "global placement sees as one net and every timing (reports included) estimates as the tree its realization builds; "
     "realized late (see virtual_data_buffers.realize); buffer_cleanup.max_fanout then does not apply. false: wide trees stay whole (the cap)"},
    {"place.virtual_data_buffers.realize", "auto", Synth_set_option::Kind::auto_boolean,
     "auto keeps data trees virtual through synthesis and placement with the all-data repeater model. The stable global "
     "route (virtual_buffers.after_gr) realizes them. A routed run without that step builds them after global placement. "
     "A run that does not get to such a step (synth.route off, or --until before it) keeps them virtual, "
     "holds buffer repair, and reports timing estimated with the virtual-tree model (timing.json designs[0].virtual_buffers). "
     "For synthesis alone auto realizes and sizes the winning netlist at export. true requests early realization only without routing. "
     "When routing, synth-lg builds a separate copy and the routing graph stays virtual until the placement builds the trees. "
     "false keeps the trees virtual and is incompatible with after_gr. See virtual_clock_buffers.realize for clocks"},
    {"place.virtual_clock_buffers.realize", "auto", Synth_set_option::Kind::auto_boolean,
     "Realize primary clocks. auto resolves to false for synthesis alone and true with placement. false leaves primary "
     "clocks ideal up to gate, register and memory clock pins and omits their RC from synthesis map.spef. true builds "
     "trees under fanout.clock_max at synthesis export or enables physical clock synthesis when requested with placement. "
     "Gated clocks independently follow clock.icg_fanout"},
    {"place.virtual_buffers.learn", "auto", Synth_set_option::Kind::tune_mode,
     "auto reuses compatible buffer counts, flop positions and routing shortages, on also records them after routing, off ignores them"},
    {"place.pcrs.reset_after_gr", "false", Synth_set_option::Kind::boolean, "Realize PCRS reset distribution after data buffers and route reset nets last."},
    {"clock.tree.after_gr", "auto", Synth_set_option::Kind::auto_boolean,
     "Auto builds and sites the clock on the selected global route before late data realization unless an initial tree is requested. With either mapper the gated clocks then stay whole (synth.clock.icg_fanout auto resolves to 0)."},
    {"place.virtual_buffers.gcell_plan", "auto", Synth_set_option::Kind::auto_boolean,
     "auto follows virtual_buffers.after_gr. Cut data buffer stages on global route vertices and charge them to the gate."},
    {"place.virtual_buffers.alternate_trees", "true", Synth_set_option::Kind::boolean,
     "Compare whole-net Steiner splits when planning global-route buffer stages."},
    {"place.virtual_buffers.critical_sinks", "true", Synth_set_option::Kind::boolean,
     "Keep the sinks that set a critical net's slack off the fanout stages when planning global-route buffer stages. false: only the "
     "fanout and the distance place the stages, so that timed_trees, smaller buffers for nets with slack and replan have no effect."},
    {"place.virtual_buffers.timed_trees", "true", Synth_set_option::Kind::boolean,
     "On a critical net, or one that stages by count and distance would make critical, place and size the global-route buffer stages by "
     "each sink's slack with wire RC. The tree is kept when the modeled worst slack of the net improves and no sink that arrives later "
     "becomes critical."},
    {"place.virtual_buffers.replan", "4", Synth_set_option::Kind::integer,
     "Maximum revisions before committing the final buffer plan. Local sizing combines timing and area in each revision and keeps stable trees. "
     "Outside the critical window the plan must save area. Without local sizing the limit applies separately to timing and area. "
     "Set 0 to keep the original global-route plan."},
    {"place.path_size", kDefaultPathSize, Synth_set_option::Kind::auto_integer,
     "Maximum incremental strength trials on the worst setup paths after clock and data tree realization. "
     "auto goes on until 150 trials in a row gain nothing, or until the trials have timed 1000 pins and arcs per cell of the design, with "
     "local sizing and data realization after global routing, otherwise 0. "
     "Set 0 to disable. The selected changes must fit nearby sites and pass a full timing check."},
    {"place.path_size.moves", "false", Synth_set_option::Kind::boolean,
     "The trials of path_size also move the gates of a path, so that it takes a shorter way from its launch to its capture. A gate goes to a "
     "site of a gcell that has room for it, outside of the halos of the macros and the blockages. The search for the places of one path counts "
     "as a trial. All paths get their moves before their strengths, and with path_size=auto each of the two has the limits of auto. The global "
     "route is checked again with the moved gates. No effect when the cells have their sites before this step."},
    {"place.virtual_buffers.planned_strengths", "true", Synth_set_option::Kind::boolean,
     "With repeaters and gcell_plan, time each estimated tree with the buffer strength and source shielding the global-route plan will choose."},
    {"place.virtual_buffers.repeaters", "auto", Synth_set_option::Kind::auto_boolean,
     "auto is on when the placement of a routed run builds the data buffers, and while virtual_data_buffers.realize holds them virtual. "
     "Model electrical buffering on all data nets, including repeaters on long Steiner branches, until the trees are built"},
    {"place.virtual_buffers.after_gr", "auto", Synth_set_option::Kind::auto_boolean,
     "auto enables late data buffers in full routing with buffer edits, virtual buffers and a real-capacity gate. Hold data buffer "
     "edits until the selected global route passes its real-capacity verdict. false builds the trees of a routed run after global placement"},
    {"place.virtual_buffers.route_fanout", "0", Synth_set_option::Kind::integer,
     "realize virtual buffer trees above this load count even when the driver could carry the net, including port-driven nets. "
     "0 uses synth.fanout.max, or the drive limits alone where synthesis built the trees"},
    {"place.resize.engine", "legacy", Synth_set_option::Kind::file,
     "new|legacy: new = path-based sizing/buffering evaluated on the incremental what-if timer (FP checkpoints and after "
     "legal placement); legacy = the batch sizing/forest sweeps"},
    {"place.resize.design_rules", "false", Synth_set_option::Kind::boolean,
     "legacy resize: before timing repair, a design-rule pass (as OpenROAD's repair_design) sizes, then buffers, only the "
     "drivers that break max transition, max capacitance or max fanout, with the synth.place.growth.electrical allowance "
     "whatever the setup slack"},
    {"place.repair_electrical.any_wns", "true", Synth_set_option::Kind::boolean,
     "legacy resize: run the electrical cleanup before the final global route (final_plan.repair_electrical, "
     "growth.electrical allowance) also when setup fails; false keeps it to placements whose setup is met"},
    {"place.repair_electrical.sizing", "true", Synth_set_option::Kind::boolean,
     "legacy resize: the electrical cleanup first sizes the drivers that break max transition, max capacitance or max "
     "fanout (smallest drive within the limits), then buffers the ones left, before its timing tree sweep"},
    {"place.repair_electrical.fanout_limit", "200", Synth_set_option::Kind::integer,
     "legacy resize: first step of the electrical cleanup: every signal net with more sinks than this, port-driven ones "
     "included, is split into real buffers on Steiner clusters of at most fanout_limit.cluster sinks (growth.electrical "
     "allowance) and kept whatever the setup estimate. 0: off"},
    {"place.repair_electrical.fanout_limit.cluster", "32", Synth_set_option::Kind::integer,
     "with place.repair_electrical.fanout_limit: the most sinks per buffer of a split net"},
    {"place.repair_electrical.split_wire_tracks", "0", Synth_set_option::Kind::file,
     "also split a signal net whose estimated Steiner wire length exceeds this many tracks and whose sinks exceed one "
     "fanout_limit.cluster. Uses the same electrical growth allowance and clock exclusions. Zero disables the wire limit."},
    {"place.resize.pick", "cover", Synth_set_option::Kind::file,
     "fastest|cover: the cell legacy gate sizing gives a setup-violating driver. fastest = the lowest-delay cell (the largest "
     "drive); cover = the smallest cell whose gain covers the slack deficit, else the best gain per added area among the "
     "cells with at least half the largest gain, so the growth allowance reaches more drivers"},
    {"place.resize.vt_swap", "false", Synth_set_option::Kind::boolean,
     "engine=new: allow same-footprint, same-function swaps across Liberty files (multi-VT); default keeps each cell's file"},
    {"place.resize.dont_use", "", Synth_set_option::Kind::file,
     "comma-separated cell-name globs never chosen as a new master or repeater by either resize engine"},
    {"place.resize.pin_swap", "true", Synth_set_option::Kind::boolean,
     "after the final legalization (global_router.resize_polish): on failing paths, move the critical input of a gate to an "
     "interchangeable input (same Liberty function) whose signal arrives earlier, kept when the what-if timer and one ECO "
     "evaluation agree; no cell, no area. engine=new also tries it on its paths"},
    {"place.resize.clone", "true", Synth_set_option::Kind::boolean,
     "after the final legalization (global_router.resize_polish): copy a single-output combinational driver of a spread-out "
     "net (4+ sinks) next to its far sinks (or its critical sink) and split the sinks; never a sequential cell. Adds "
     "cells, so a design past synth.place.growth only takes it after area_recovery refunds room. engine=new also tries it"},
    {"place.resize.area_recovery", "true", Synth_set_option::Kind::boolean,
     "after the final legalization (global_router.resize_polish): down-size gates with setup slack above 10% of the clock "
     "period in every corner, at most four sinks on a short net and no more leakage; kept only when setup WNS/TNS, "
     "electrical checks and hold are not worse. Refunds growth allowance"},
    {"place.meet_limits", "20", Synth_set_option::Kind::file,
     "off|PERCENT: after the late buffers and before the area recovery (global_router.meet_limits), give every gate or register that "
     "exceeds a slew or load limit of the library, at its output or at one of its loads, the smallest strength that ends it. PERCENT (0 to "
     "50) is the part of each limit that stays free, because another extraction sees other wires. The area recovery keeps it free too. "
     "The worst setup and hold slack stay, and the cells of the clock tree keep their strengths. The wider cells have to pass the "
     "capacity check of the global route, which may move cells out of gcells that they overfill. If they do not, only those with "
     "enough free sites around them stay. All of them keep within the allowance of place.growth.electrical. Needs a full placement with "
     "BSYN, the native timer and an SDC, whose cells have no sites yet: elsewhere the default does nothing"},
    {"place.recover_area", "2", Synth_set_option::Kind::file,
     "off|auto|PERCENT: after the last netlist edit before detailed routing, recover area on paths with slack to spare. "
     "auto keeps the requested periods and protects the synth.timing.window_percent margin. A numeric value reserves that percentage "
     "of the period the placement reaches when it misses the requested one. The worst slack stays, and other failing paths may get "
     "slower up to there. Paths between registers and paths of ports reach a period each. No cell moves. Clock tree cells and registers "
     "keep their strengths. Needs a full placement with BSYN, the native timer and an SDC: elsewhere the default does nothing"},
    {"adder", "auto", Synth_set_option::Kind::file,
     "shared default: auto|rca|cska|cla|prefix|brent|sklansky (auto: rca untimed, brent with a delay budget in pass.abc); source pins override it"},
    {"multiplier", "auto", Synth_set_option::Kind::file, "shared default: auto|array|tree|csa|tdm|dadda"},
    {"barrel", "auto", Synth_set_option::Kind::file, "shared default: auto|log|reverse"},
    {"block_size", "auto", Synth_set_option::Kind::file, "shared CSKA/CLA block width; auto derives it from the operand width"},
    {"area_relax", "100", Synth_set_option::Kind::integer,
     "max percent of measured timing slack a timed region trades back for area (either mapper): when the mapped region "
     "beats its delay budget it is re-mapped with ABC's `&nf -R <pct>` relaxation, bounded by this cap and the real "
     "slack, then re-sized to the budget. 0 always maps for minimum delay. Needs a delay budget and an NLDM Liberty"},
    {"boundary", "false", Synth_set_option::Kind::boolean,
     "size every region against what lies beyond its partition boundary (either mapper): a static estimate of the "
     "consumer pins per output bit and a stand-in driver per input while it maps, then the exact drivers and sink "
     "capacitances read off the stitched netlist, against which each region is re-sized in place (needs an NLDM "
     "Liberty; the exact re-size also needs a delay budget)"},
    {"clock.derived", "true", Synth_set_option::Kind::boolean,
     "map a register clocked by logic that is not a recognized clock gate (a gated or derived clock, e.g. `clk & latch` "
     "when the Liberty has no integrated clock-gate cell) to a plain DFF cell whose clock pin the mapped logic drives, "
     "instead of a native flop that physical synthesis cannot place (either mapper)"},
    {"io_load", "auto", Synth_set_option::Kind::file,
     "load in fF on every primary output of --top (and on a port whose sink cannot be resolved), the same for pass.abc, "
     "pass.bsyn and pass.opentimer: the mappers size against the load the timer measures. auto = 16 input capacitances of "
     "the synth.liberty smallest NOT cell (a 4xFO4 load)"},
    {"flatten_debug_only", "false", Synth_set_option::Kind::boolean,
     "debugging and benchmarking only; optimization never selects it. Normal synthesis flattens per color: a color may "
     "span module boundaries, its hierarchy is inlined with dotted instance names, and distinct colors stay separate. "
     "true makes `lhd synth` map the whole design as one region. The standalone `lhd pass partition|abc|bsyn` "
     "inline the whole hierarchy but keep one region per existing color (`lhd pass color flat` first for one region)."},
    {"unroll_carry", "true", Synth_set_option::Kind::boolean,
     "expand carry-dependent loops before mapping (either mapper). false maps their bodies separately and stitches the "
     "carry connections afterwards, for benchmarking; independent loops always map separately"},
    {"power_on_reset", "", Synth_set_option::Kind::file,
     "use a one-bit top input (por or !por_n for active low) to asynchronously load resetless registers' initial values. "
     "Assert at power-up and release before the first clock. Requires matching clear/preset cells"},
    {"drop_init", "false", Synth_set_option::Kind::boolean,
     "map a resetless register with a power-on `initial` value to a plain DFF cell and drop the value (what Yosys does "
     "for an ASIC), instead of keeping it on a native flop that cannot be placed. Also drop the power-on contents of an "
     "array that the design writes when they alone keep it from being an SRAM macro (synth.memory=sram); a ROM keeps them"},
    {"released_outputs", "keep", Synth_set_option::Kind::file,
     "keep|drive: top outputs that can release (high impedance). keep prints an assign with 1'bz for each of them, with a "
     "warning, and synth.place refuses the design. drive builds gates that always drive: the netlist loses the drive mask, "
     "a bit has any value where the source releases it, and LEC against the source refutes the missing mask"},
    {"port_bypass", "", Synth_set_option::Kind::file,
     "true|false: a region output reads the signal at the root of the buffer chain that leads to it, not the chain's last "
     "buffer (placement buffers what is beyond a port). Empty = true for the abc mapper, false for "
     "the others"},
    {"boundary_drive", "", Synth_set_option::Kind::file,
     "stand-in Liberty cell driving a region input whose real driver is not a mapped cell (a primary input, a flop, a "
     "memory or child output): empty = the library's smallest buffer, `none` = an ideal zero-slew driver"},
    {"boundary_rounds", "1", Synth_set_option::Kind::integer,
     "rounds of the exact boundary re-size: each round sizes every region under the loads and drivers as they stand plus "
     "the budgets the previous round propagated across the hierarchy (a path through k regions needs k rounds), 1..64"},
    {"fanout.max", kDefaultFanoutMax, Synth_set_option::Kind::integer,
     "maximum cell and register data loads per driver: the synthesis fanout trees (any mapped driver, logic gates "
     "included), the virtual buffer trees and their realization, including primary inputs. 0 leaves data nets flat "
     "through synthesis and placement. Reset has its own limit (fanout.reset_max)"},
    {"fanout.output_buffers", "true", Synth_set_option::Kind::boolean,
     "a buffer in front of each output port bit of the design whose net internal logic reads too. The load of the port "
     "(synth.io_load or the constraints) and its wire then stay off that logic. The timing counts these buffers from the first "
     "mapping on, also while they are virtual. Later steps remove the buffers that do not pay. Clock and reset outputs keep their "
     "trees. An output port straight on an input port behind a driving cell gets its buffer in either case when that input misses "
     "setup"},
    {"fanout.repeaters", "true", Synth_set_option::Kind::boolean,
     "buffers along the wires to the macros and the ports of a design without a placement, where such a wire costs setup time or "
     "breaks a limit of the library. These wires are estimated to be as long as the macro or the design is large, and the delay of "
     "a wire grows with the square of its length. Slow nets with many readers get fanout trees with fewer loads per stage too, where "
     "the wire of a wide stage takes longer than another buffer. A placed run plans its repeaters from the positions "
     "(place.virtual_buffers.repeaters), and gets narrower trees only for nets beyond a limit of the library"},
    {"fanout.deadline", kDefaultFanoutDeadline, Synth_set_option::Kind::auto_boolean,
     "time a virtual buffer tree with its most urgent loads on the driver. auto keeps those loads next to the first branches or to one "
     "stage that carries all the others, and may give such a stage to a critical net that needs no tree. Synthesis and the placement "
     "both time and build their trees like that. true leaves the loads of the trees that synthesis writes into its netlist on the "
     "driver only as far as the first branches leave slots there. false times every load behind all the levels of a balanced tree, in "
     "the placement too"},
    {"debug_colors", "false", Synth_set_option::Kind::boolean, "debug builds only: allow inspection of a failed synthesis color fanout check"},
    {"fanout.audit", "false", Synth_set_option::Kind::boolean,
     "write mapped driver and sink pins, per-color limits, loads and violations to synth/fanout.json in a named workdir"},
    {"fanout.clock_max", kDefaultFanoutClockMax, Synth_set_option::Kind::integer,
     "maximum clock loads per stage (2 to 30). Inherited by early gated-clock trees and PCRS leaf and trunk stages"},
    {"fanout.reset_max", kDefaultFanoutResetMax, Synth_set_option::Kind::integer,
     "maximum loads per reset driver in mapped synthesis and placement, including PCRS stages. 0 follows fanout.max, "
     "otherwise at least 2. Leaves the data and clock limits unchanged"},
    {"fanout.replicate", "0", Synth_set_option::Kind::integer,
     "replicas a register may get when its Q drives more than synth.fanout.max loads and the logic after Q is at least two "
     "levels deeper than the logic before D (a word-level estimate before mapping). Each replica reads the same D, clock, "
     "reset, enable and initial value; one goes into each other color that reads the register (the crossing net becomes "
     "one per color), the rest split the register's own readers. 0 = off, at most 64. Read by the abc mapper only"},
    {"tmap_pairs", "false", Synth_set_option::Kind::boolean,
     "try two-output NAND/NOR and buffer cells in native mapping when the area decreases and timing permits"},
    {"depth.guard_percent", "2", Synth_set_option::Kind::file, "minimum passing setup margin as a percentage of the applicable timing budget for depth trials"},
    {"depth.relax", "false", Synth_set_option::Kind::boolean, "allow a loss of up to 0.2% of the path delay on non-worst failing endpoints when WNS, TNS and worst-ten slack improve"},
    {"depth.area_percent", "1", Synth_set_option::Kind::file, "maximum whole-design area growth in percent for depth trials"},
    {"depth.adaptive_cuts", "false", Synth_set_option::Kind::boolean, "keep more native cuts near or beyond time and depth limits"},
    {"depth.report", "false", Synth_set_option::Kind::boolean, "report structural gate depth, physical stages, and timing witnesses across the bound design"},
    {"depth.max", "0", Synth_set_option::Kind::integer, "native tmap logic depth goal in gates (0 off). Also protects timing during area recovery"},
    {"depth.protect", "false", Synth_set_option::Kind::boolean, "native tmap: protect each endpoint through area recovery and peephole even with depth.max=0"},
    {"ware.direct", kDefaultWareDirect, Synth_set_option::Kind::file,
     "auto|false|smallest|fastest: generated register files, adders and products. smallest and fastest optimize area and delay, "
     "respectively. Timed BSYN search keeps the better final implementation against generic BSYN. auto uses timing "
     "through surrounding logic to select each block and tries faster recipes inside timing.window_percent. false keeps the generic mapping"},
    {"ware.seed", "true", Synth_set_option::Kind::boolean, "initialize movable generated cells in relative row and bit order"},
    {"tmap_wire_cost", "0", Synth_set_option::Kind::integer,
     "native mapping cost per live net as a percentage of inverter area (0 to 100). Positive values also price input loads. Post-mapping buffer trees always contribute area"},
    {"backsynth.virtual_buffers", kDefaultBsynVirtualBuffers, Synth_set_option::Kind::auto_boolean,
     "true keeps the data buffers of BSYN virtual through synthesis, charged in timing and area, until placement builds them or a "
     "synthesis-only run writes its netlist (place.virtual_data_buffers.realize). auto uses this model with fast timing, "
     "post-mapping trees and a fanout cap of at least two unless early realization is requested. Placement also needs the "
     "all-data repeater model. false disables BSYN virtual data loads"},
    {"backsynth.cone_target", kDefaultBsynConeTarget, Synth_set_option::Kind::file,
     "remap the critical regions against their measured times with this fraction of the clock period as the target, and repeat while it "
     "pays. A clock within reach takes only timing.window_percent off the period (0 = one remap against the ordinary budgets)"},
    {"backsynth.aim", kDefaultBsynAim, Synth_set_option::Kind::file,
     "reachable|requested: the clock that the search works towards while the requested one is out of reach. reachable: "
     "synth.timing.window_percent below the shortest period the design passes, moving on each time the design gets there. "
     "requested: always the one of the SDC"},
    {"backsynth.join", kDefaultBsynJoin, Synth_set_option::Kind::integer,
     "map several colors as one region of up to this many subject nodes when that makes a better design: those along the slowest paths, "
     "and those with time to spare that share the most logic (0 = every color by itself)"},
    {"backsynth.search", "off", Synth_set_option::Kind::file, "native backward search after fanout and sizing: off|check|upstream"},
    {"backsynth.def", "", Synth_set_option::Kind::file, "optional prior placement DEF for backward timing, requires synth.lef"},
    {"backsynth.calls", "110", Synth_set_option::Kind::integer, "whole-design timer call budget including initial, spacing controls and verification"},
    {"backsynth.rounds", "4", Synth_set_option::Kind::integer, "backward search rounds, each installing one verified batch of edits"},
    {"backsynth.cell_work", "4000000", Synth_set_option::Kind::integer,
     "credits for final BSYN rounds that select the cell form, pin order and strength of every stage of a path together (0 = off)"},
    {"backsynth.cell_batches", "32", Synth_set_option::Kind::integer,
     "divide each BSYN area sweep into this many batches (1 to 64). Zero skips the area sweeps and keeps critical-path and paired-cell selection"},
    {"backsynth.cell_inputs", "9", Synth_set_option::Kind::integer, "inputs of the largest window of the cell rounds (6 to 9)"},
    {"backsynth.cell_trade", "true", Synth_set_option::Kind::boolean,
     "let the cell rounds exchange area and delay where area x delay^backsynth.delay_exponent falls. false keeps every edit from adding either"},
    {"backsynth.cell_gates", "9", Synth_set_option::Kind::integer,
     "gates a window of the cell rounds may replace and use (2 to 9, 2 keeps to single cells and pairs of cells)"},
    {"backsynth.work", "4000000", Synth_set_option::Kind::integer, "independent search work credits"},
    {"backsynth.strict", "false", Synth_set_option::Kind::boolean, "protect the unstretched failing endpoint floors during growth"},
    {"backsynth.critical_band_percent", kDefaultBsynCriticalBandPercent, Synth_set_option::Kind::file,
     "protect this percent of each setup budget above WNS when trading late slack for WNS and TNS gains. A smaller cover may also cost "
     "each path this percent of the failing delay when area x delay^backsynth.delay_exponent falls (0 disabled, strict overrides)"},
    {"backsynth.price_copies", "true", Synth_set_option::Kind::boolean,
     "charge each reader split its area at the slack one spacing control says the design loses, drop those that cannot pay and "
     "try the rest by what they leave. false ranks without the area charge after checking the journal against a rebuild"},
    {"backsynth.critical_band_passing", "true", Synth_set_option::Kind::boolean,
     "let an endpoint that meets its requirement trade slack by the same band when WNS and TNS both improve or a smaller cover is worth "
     "it (false: no passing endpoint may become late)"},
    {"backsynth.tie", "true", Synth_set_option::Kind::boolean,
     "offer a plan in front of every endpoint as late as the one it was found for, in the same transaction (a bus of equal bits)"},
    {"backsynth.clock_balance", "false", Synth_set_option::Kind::boolean,
     "try balanced two-input priority chains on the worst failing clock control within the BSYN call budget"},
    {"backsynth.clock_priority", "false", Synth_set_option::Kind::boolean,
     "give the worst failing clock gate with setup and hold coverage the first of the existing backward path slots"},
    {"backsynth.retime", "false", Synth_set_option::Kind::boolean,
     "try locally proved register moves on slow pipelines before structural search. Enables local sizing (synth.timing.local_sizing)"},
    {"backsynth.arrival_credit", "false", Synth_set_option::Kind::boolean,
     "rank paths with a shared clock shift of at most five percent of the period and request those arrivals from PCRS. "
     "Enables local sizing (synth.timing.local_sizing) and the clock schedule (synth.clock.tree.schedule)"},
    {"backsynth.clock_feedback", "false", Synth_set_option::Kind::boolean,
     "plan one PCRS tree before BSYN refinement and reprice all clock sinks and gate controls before rebuilding placement"},
    {"backsynth.predict_clock", "false", Synth_set_option::Kind::boolean,
     "reserve downstream clock insertion on ideal-clock BSYN gate setup checks using characterized cell and wire delays. A gate "
     "with more registers than fanout.clock_max counts with the clock tree that they get"},
    {"backsynth.quadratic_percent", "40", Synth_set_option::Kind::file, "quadratic fraction of synthesis wire delay, in percent"},
    {"backsynth.max_area", "0", Synth_set_option::Kind::file, "optional standard-cell Liberty area ceiling (0 disabled)"},
    {"backsynth.delay_exponent", kDefaultBsynDelayExponent, Synth_set_option::Kind::file,
     "whole-cover area times delay^C while timing fails: auto, nonnegative C (0 area, 1 throughput, 2 speed), or inf for timing first. "
     "Covers that both meet timing compare by area, except with inf"},
    {"backsynth.replay", "auto", Synth_set_option::Kind::file,
     "auto uses adaptive replay for incremental BSYN searches with a named workdir. off|only|recover|resume|adaptive override the policy. "
     "The first four work in a copy of the records of the workdir, which later runs without them do not see"},
    {"backsynth.scope", "true", Synth_set_option::Kind::boolean,
     "with a journal from the same workdir, search only colors mapped again, colors whose journaled edits did not replay, "
     "unchanged colors whose worst slack got worse by over 1% of the critical path delay, and edges with one such side"},
    {"backsynth.prove", "false", Synth_set_option::Kind::boolean, "SAT check every seed boundary, also enabled by backsynth.search=check"},
    {"backsynth.seed", kDefaultBsynSeed, Synth_set_option::Kind::file,
     "how a region is restructured before its cover: balanced (associative balance and prefix chains), clean (also SAT sweep, "
     "rewriting and resubstitution) or native (the graph as blasted)"},
    {"tmap_peephole", "true", Synth_set_option::Kind::boolean,
     "native mapper: after the cover, replace cones of up to five mapped cells by one or two "
     "cells and absorb inverters into their readers or drivers, when area drops without making a cell with little "
     "slack later (pass/tmap/peephole.hpp)"},
    {"size_explicit_cells", "true", Synth_set_option::Kind::boolean,
     "allow gate sizing to change the drive strength of explicitly instantiated Liberty gates with the same function, "
     "pins and footprint. Keep instance names and pin assignments. false preserves their original masters"},
    {"design_size", "auto", Synth_set_option::Kind::file,
     "auto|true|false: whole-design gate sizing after mapping, on the native timer with the SDC (needs synth.sdc): the drive "
     "strength of the cells in the setup window, judged on the real endpoints across region boundaries. auto: after the "
     "native mapper, and in any synthesis-only run that has an SDC. A placed run sizes the native mapper's netlist once "
     "more for the wires of its placement (synth.place.resize). Only the cells in the window are sized, at most "
     "synth.timing.max_cell_percent of them in one sweep"},
    {"covers", "auto", Synth_set_option::Kind::file,
     "auto|full|false: try alternative mappings when the sized, unplaced design misses timing. Auto targets critical "
     "regions in partitioned direct BSYN. Full compares whole-design recipes. BSYN prices covers at any "
     "design size within its timer budget and optional area limit. Sizer-only comparisons allow up to 100000 timed cells. "
     "Each recipe preserves colors and respects explicit options. Requires synth.design_size. Disabled for debug flattening"},
    {"fanout.trees", "auto", Synth_set_option::Kind::file,
     "auto|post|mapper: auto selects post. After mapping, synthesis buffers internal data nets, placing sinks with deeper "
     "downstream logic on shallower branches. Input trees follow place.virtual_data_buffers.realize in both modes. "
     "Placement can virtualize the trees during buffer "
     "cleanup. Select mapper to use the technology mapper's own buffering"},
    {"reg_margin_percent", "auto", Synth_set_option::Kind::file,
     "register overhead subtracted from the delay budget of a flop-bearing region: auto = the mapped DFF cell's clk->Q + "
     "setup from its Liberty tables, a number = that percentage of the region delay budget, 0 = no margin"},
    {"region_opts", "", Synth_set_option::Kind::file,
     "per-region option overrides as JSON keyed by color id, e.g. '{\"4\":{\"adder\":\"cla\"}}'; overridable per region: "
     "flow|delay|load|adder|block_size|multiplier|barrel|ware|fanout.max (unknown keys or malformed values are hard errors)"},
    {"memory", "auto", Synth_set_option::Kind::file,
     "auto|flops|macro|sram|sram_fit: bit-blast memories to flops + decode (flops), keep the native memory instance (macro), "
     "let the size threshold and the port count decide (auto; with synth.place auto generates a macro only for a "
     "memory in a generated-macro shape -- over 4096 bits, at least 32 entries, at most 2 ports -- and folds the rest to flops), "
     "or generate an SRAM macro -- any port count, a Liberty "
     "and LEF view written under --workdir/synth and handed to the timers and the placer -- for every memory of at "
     "least synth.memory.max_bits (smaller ones become flops; forwarding between ports, power-on contents, whole-array "
     "update/reset and several write clocks keep the native instance) (sram); sram_fit = sram limited to "
     "generated-macro shapes (what auto does with synth.place); "
     "source pins override it per memory"},
    {"delay", "", Synth_set_option::Kind::file,
     "timing budget in ps for every region, read by either mapper (`lhd synth`, `lhd pass abc|bsyn`); source pins override it"},
    {"delay_frac", "0.4", Synth_set_option::Kind::file,
     "timing budget as a fraction of the smallest create_clock period of synth.sdc (e.g. 0.4); used only when no "
     "synth.delay is set, so one value can be shared by designs with different clocks"},
    {"abc_pre", "", Synth_set_option::Kind::file,
     "`;`-separated ABC optimization steps run before the abc mapper of every region, e.g. `dc2; &dch -f` "
     "(= pass.abc.pre; ignored by bsyn); a source pin overrides it per region, and one color is one run, so "
     "cells of a color that disagree are an error"},
    {"color", "", Synth_set_option::Kind::source_only, "no run-wide value; names one explicit synthesis group (a name or integer)"},
    {"preroute_exclude", "", Synth_set_option::Kind::source_only,
     "no run-wide value; true excludes the annotated scope's mapped nets from LiveHD pre-routing; not a synthesis optimization "
     "lock"},
    {"ware", "", Synth_set_option::Kind::source_only,
     "no run-wide value; true|false whether the region's arithmetic/shift modules are explored; run-wide control is "
     "synth.tune"},
    {"abc", "", Synth_set_option::Kind::source_only, "no run-wide value; the ABC flow script for the region (run-wide: pass.abc.flow)"},
    {"tune", "auto", Synth_set_option::Kind::tune_mode,
     "ABC arithmetic options: auto reuses compatible values, on tunes unpinned values, off ignores stored tuning"},
    {"tune.validate", "structural", Synth_set_option::Kind::file, "structural|region|design: validation required before storing a tuned choice"},
    {"tune.export", "", Synth_set_option::Kind::file, "export compatible synthesis decisions as versioned JSON"},
    {"tune.attempts", "24", Synth_set_option::Kind::integer, "maximum arithmetic candidates per region with synth.tune=on"},
    {"tune.patience", "3", Synth_set_option::Kind::integer, "stop exploring a region after this many consecutive non-improving candidates (0 = never)"},
    {"tune.min_share", "0.02", Synth_set_option::Kind::file,
     "skip regions below this fraction of the mapped area (area objective); regions are explored most-critical / largest first"},
    {"mapper", kDefaultSynthMapper, Synth_set_option::Kind::mapper, "bsyn|abc: native mapping with backward synthesis (default), or ABC"},
    {"macro_liberty", "", Synth_set_option::Kind::file,
     "comma-separated Liberty files of hard macros (blackbox modules with a MACRO in synth.lef), read by the timers "
     "after synth.liberty"},
    {"memory.inverters_per_bit", "auto", Synth_set_option::Kind::file,
     "generated SRAM macro area per stored bit in minimum inverter areas; auto = 11 areas of the synth.liberty smallest NOT cell"},
    {"memory.access_fo4", "auto", Synth_set_option::Kind::file,
     "generated SRAM macro read delay (clock to data, or address to data for an asynchronous read) in FO4 delays; auto = 18 FO4 of the "
     "synth.liberty smallest NOT cell. Setup/hold, pin loads and voltage scale with the same cell"},
    {"memory.require_sram", "false", Synth_set_option::Kind::boolean,
     "with memory=sram, reject inferred arrays at or above memory.max_bits that cannot become SRAM macros before flop lowering"},
    {"memory.max_bits", "auto", Synth_set_option::Kind::file,
     "the memory size threshold in bits (bits x entries): with synth.memory=auto a memory within it folds to flops and a "
     "larger one stays native; with synth.memory=sram a memory below it folds to flops (the smallest macro). auto = "
     "1024 (auto), 4097 (auto with synth.place) or 2048 (sram); 0 = no threshold (auto folds every memory, sram "
     "makes every memory a macro)"},
    {"liberty", "", Synth_set_option::Kind::file,
     "PATH[,PATH...] -- THE Liberty .lib, for every command that reads one: `lhd synth`, `lhd pass abc` (maps to its "
     "cells) and `lhd pass opentimer` (times with it, when no .lib positional is given). A comma-separated list is read "
     "in order like repeated OpenROAD read_liberty calls and becomes one merged library per corner (under "
     "<workdir>/liberty): libraries at one operating condition (nom_process/nom_voltage/nom_temperature) are one corner "
     "and keep the first model read of each cell; a cell modelled at several conditions makes each a corner (the "
     "slowest is mapped to and times setup, the fastest times hold); a library of other units is read like a "
     "synth.macro_liberty file. `-d synth.liberty` prints the corners. Required for technology mapping."},
    {"timing", "true", Synth_set_option::Kind::boolean,
     "time the mapped netlist (synth.timing.engine; timing.json under --workdir/synth, the critical path in the "
     "report). false stops after the technology map"},
    {"specialize", "true", Synth_set_option::Kind::boolean,
     "run pass.specialize on the mapper's private copy after pass.color: a constant instance input is folded into a "
     "content-named copy of its state-free callee, and a constant a callee returns reaches its parent. false keeps "
     "every instance boundary as compiled"},
    {"state_sweep", "true", Synth_set_option::Kind::boolean,
     "opt in to the observability sweep of the mapper's private copy: delete the registers and cells that no output, memory or "
     "body-less cell can observe and narrow each register to its highest observed bit, tracking the demand per bit across the "
     "instance hierarchy (what Yosys gets from flattening and opt_clean). Works on the private copy only and also sweeps the "
     "lowered memories and the registers of the mapped netlist whose last reader the mapping removed; complements "
     "compile.sweep, which edits the flat compile graphs. Enabled by default"},
    {"merge_registers", "true", Synth_set_option::Kind::boolean,
     "opt in to merging registers that are the same machine (same clock, enable, reset, reset value, width and D driver) on the "
     "mapper's private copy, repeating until nothing merges: Yosys's opt_merge on flops. Enabled by default"},
    {"boundary_bits", "true", Synth_set_option::Kind::boolean,
     "no constant, no second copy of a signal and no unread bit crosses a synthesis color: right before a colored graph is cut "
     "into regions, the readers of another color read the structurally known bits of a value as constants, a bit that reaches "
     "a color as part of two values (an old record and the new one with one field changed) is read once from where it comes "
     "from, and a value only partly read crosses as `value & read`, so the producing region drops the logic of the unread "
     "bits. Per bit, no proof search. Across instances the same known bits cross with the state sweep. Enabled by default"},
    {"flat_sweep", "false", Synth_set_option::Kind::boolean,
     "opt in to flattening the mapper's private copy of the top and folding the registers that are constant jointly across the "
     "instance boundaries (router rings, tied-off clusters): the proof compile.flatten + compile.sweep make, without flattening "
     "the compiled graphs, so the compile cache stays hierarchical and incremental. Disabled by default: the flattened top loses "
     "its region colors, so the whole inlined hierarchy maps as one region that every edit re-synthesizes"},
    {"clock.gate", "true", Synth_set_option::Kind::boolean,
     "clock gating on the mapper's private copy: registers on one clock whose enables share a conjunct move behind one Clock_cell "
     "(an ICG: a latch and an AND, or the library's integrated cell) carrying the shared part, keeping only the rest as their own "
     "enable; existing Clock_cells are collapsed (a gate in a row whose enable the gates above already check is removed, equal "
     "gates merge). The common part is the safe one to gate: pushing it back into per-register enables later is the easy "
     "direction. For generated SRAMs with constrained fast timing, try gating off-critical accesses while preserving "
     "worst and total negative setup slack"},
    {"clock.gate_min_bits", kDefaultClockGateMinBits, Synth_set_option::Kind::integer,
     "minimum total register bits sharing an inferred clock gate. Any remaining enable terms stay on the data path"},
    {"clock.gate_depth", "1", Synth_set_option::Kind::integer,
     "synth.clock.gate: how many gates may be chained clock -> gate -> gate -> register, each factoring the next shared conjunct "
     "(default 1: pass.lec "
     "cannot prove a mapped cascade of inferred gates yet)"},
    {"clock.bypass_regs", "", Synth_set_option::Kind::file,
     "bypass only the optional clock predicate shared by this complete comma-separated group of source registers"},
    {"clock.bypass_bits", "", Synth_set_option::Kind::file,
     "bypass P for these comma-separated scalar decisions (e.g. payload[1],payload[5]) from compile.clock.optional_gates=bits"},
    {"clock.parent_bits", "", Synth_set_option::Kind::file,
     "restore these comma-separated source bits (e.g. payload[0],payload[3]) to the parent clock and full data enable in a single gated bank"},
    {"clock.data_input", "", Synth_set_option::Kind::file,
     "keep conjuncts driven by this top input or bus bit (e.g. valid[1]) on the required data enable during clock inference"},
    {"clock.icg_fanout", "auto", Synth_set_option::Kind::file,
     "maximum loads per derived clock driver before CTS. auto inherits fanout.clock_max on early realization and "
     "leaves gated clocks whole for late realization. 0 disables early buffering, an explicit cap of at least 2 forces it"},
    {"clock.icg_input_min", "off", Synth_set_option::Kind::file,
     "opt into a mapper primary clock tree at this register bit count (0 always, off follows place.virtual_clock_buffers.realize)"},
    {"sdc", "", Synth_set_option::Kind::file, "PATH -- optional .sdc timing constraints handed to pass.opentimer"},
    {"map.spef", "", Synth_set_option::Kind::file, "PATH -- write the density-based synthesis prediction as SPEF"},
    {"place.spef", "", Synth_set_option::Kind::file, "PATH -- write placed Steiner RC as SPEF"},
    {"gr.spef", "", Synth_set_option::Kind::file, "PATH -- write global-route GCell RC as SPEF"},
    {"dr.debug_disable_coupling_capacitance", "false", Synth_set_option::Kind::boolean,
     "diagnostic only: omit signal-to-signal capacitors from detailed-route timing, repair and SPEF"},
    {"dr.spef", "", Synth_set_option::Kind::file, "PATH -- write detailed-route RC including coupling as SPEF"},
    {"rcx_rules", "", Synth_set_option::Kind::file,
     "PATH -- required with Liberty and LEF. Use --emit rcx-rules:FILE to generate or set empty to disable rules"},
    {"spef", "", Synth_set_option::Kind::file, "PATH -- optional .spef parasitics handed to pass.opentimer"},
    // Lint (W/lint.json from `lhd compile` and `lhd synth`): synth.lint.<check>.enable plus the thresholds of each check.
    {"lint.combloop.enable", "true", Synth_set_option::Kind::boolean, "lint: record combinational loops (comb-loop, comb-loop-through-loop) in lint.json"},
    {"lint.clock_gate.enable", "true", Synth_set_option::Kind::boolean,
     "lint: report registers wider than synth.clock.gate_min_bits without a usable write enable or a required or optional clock gate"},
    {"lint.fanout.enable", "true", Synth_set_option::Kind::boolean,
     "lint: report data signals with high fanout (high-fanout, very-high-fanout); clock and reset nets never count"},
    {"lint.fanout.edges", "32", Synth_set_option::Kind::integer, "lint: a data signal driving more than this many destination edges is high-fanout"},
    {"lint.fanout.very_high_edges", "128", Synth_set_option::Kind::integer,
     "lint: a data signal driving more than this many destination edges is very-high-fanout"},
    {"lint.multiport.enable", "true", Synth_set_option::Kind::boolean,
     "lint: report memories with several ports (multiported-memory, heavily-multiported-memory); per-entry reset writes are "
     "not ports"},
    {"lint.multiport.ports", "1", Synth_set_option::Kind::integer, "lint: a memory with more than this many ports is multiported-memory"},
    {"lint.multiport.bits", "1024", Synth_set_option::Kind::integer,
     "lint: only a memory with more than this many bits (entries x width) is a multiport finding; a smaller one is cheap as "
     "flops (the synth.memory.max_bits auto default). A memory of unknown size is always checked"},
    {"lint.multiport.heavy_ports", "3", Synth_set_option::Kind::integer, "lint: a memory with more than this many ports is heavily-multiported-memory"},
    {"lint.memsize.enable", "true", Synth_set_option::Kind::boolean, "lint: suggest banking large memories (large-memory)"},
    {"lint.memsize.entries", "2048", Synth_set_option::Kind::integer,
     "lint: a memory narrower than synth.lint.memsize.wide_bits with more than this many entries is large-memory"},
    {"lint.memsize.wide_bits", "64", Synth_set_option::Kind::integer,
     "lint: entries of at least this many bits are wide (synth.lint.memsize.wide_entries applies)"},
    {"lint.memsize.wide_entries", "512", Synth_set_option::Kind::integer, "lint: a wide memory with more than this many entries is large-memory"},
    {"lint.memreset.enable", "true", Synth_set_option::Kind::boolean,
     "lint: report large SRAM-shaped memories with a reset value, which forces flops/latches (large-memory-reset)"},
    {"lint.memreset.bits", "8192", Synth_set_option::Kind::integer, "lint: large-memory-reset needs more than this many bits (entries x width)"},
    {"lint.memreset.width", "1", Synth_set_option::Kind::integer, "lint: large-memory-reset needs entries wider than this many bits"},
    {"lint.memreset.max_ports", "2", Synth_set_option::Kind::integer,
     "lint: large-memory-reset needs at most this many ports (at least one; per-entry reset writes are not ports)"},
};

// Renamed synth.* options. Placement partitions are named by role: `grid` for the
// uniform GP force fields (synth.place.grid.*), `region` for the detail-final
// rectangles (synth.place.region.*), `bin` for legalization capacity cells
// (synth.place.legalize.bin.*, synth.place.satlegalize.bin.*). The synthesis clock options are grouped under
// synth.clock.* and the data fanout cap under synth.fanout.* (2026-12-11). The old
// spellings are RETIRED: --set refuses each one with this hint (retired_set_hint).
struct Synth_set_rename {
  std::string_view old_name, hint;
};
inline constexpr Synth_set_rename kSynthSetRenames[] = {
    {"tune.profile", "use --set synth.tune=auto|on|off"},
    {"place.calibrate", "use --set synth.place.learn=auto|on|off (true becomes on, false becomes off)"},
    {"place.calibrate.extra", "use --set synth.place.learn.extra=<count>"},
    {"place.calibrate.area_um2", "use --set synth.place.learn.area_inverters=<area>"},
    {"place.legroute.plan.history", "use --set synth.place.legroute.plan.learn=auto|on|off (true becomes on, false becomes off)"},
    {"place.virtual_buffers.history", "use --set synth.place.virtual_buffers.learn=auto|on|off (true becomes on, false becomes off)"},
    {"flatten", "remove this setting to preserve colors or use --set synth.flatten_debug_only=true for a single debug region"},
    {"reduce", "the repeated-cone extraction was removed (2026-12-16); drop the setting"},
    {"grow", "an explicit synth.color group always takes the cones next to it (2026-12-16); drop the setting"},
    {"place.wished_spread_new_only",
     "a pile of edited cells is always spread by moving the new ones, and the others only when their bin is full (2026-12-25); drop the setting"},
    // Every memory and disk limit is in GiB, fractions included (2026-12-16).
    {"place.gui.explore.memory_mb", "use --set synth.place.gui.explore.memory_gb=<GiB>|auto (the old value / 1024)"},
    {"place.gui.explore.session_memory_mb", "use --set synth.place.gui.explore.session_memory_gb=<GiB>|auto (the old value / 1024)"},
    {"place.gui.explore.disk_mb", "use --set synth.place.gui.explore.disk_gb=<GiB> (the old value / 1024)"},
    {"place.gui.explore.history_mb", "use --set synth.place.gui.explore.history_gb=<GiB> (the old value / 1024)"},
    {"place.gui.history_mb", "use --set synth.place.gui.history_gb=<GiB> (the old value / 1024)"},
    // The background evaluators belong to the GUI session (2026-12-28).
    {"place.explore.scorer", "use --set synth.place.gui.explore.scorer"},
    {"place.explore.flow", "use --set synth.place.gui.explore.flow"},
    {"place.explore.openroad", "use --set synth.place.gui.explore.openroad"},
    {"place.explore.heavy_jobs", "use --set synth.place.gui.explore.heavy_jobs"},
    {"place.explore.queue", "use --set synth.place.gui.explore.queue"},
    {"place.explore.open", "use --set synth.place.gui.explore.open"},
    {"place.explore.threads", "use --set synth.place.gui.explore.threads"},
    {"place.explore.jobs", "use --set synth.place.gui.explore.jobs"},
    {"place.explore.worker", "use --set synth.place.gui.explore.worker"},
    {"place.explore.memory_gb", "use --set synth.place.gui.explore.memory_gb"},
    {"place.explore.session_memory_gb", "use --set synth.place.gui.explore.session_memory_gb"},
    {"place.explore.disk_gb", "use --set synth.place.gui.explore.disk_gb"},
    {"place.explore.history_gb", "use --set synth.place.gui.explore.history_gb"},
    {"place.explore.timeout.t1", "use --set synth.place.gui.explore.timeout.t1"},
    {"place.explore.timeout.t2", "use --set synth.place.gui.explore.timeout.t2"},
    {"place.explore.timeout.t3", "use --set synth.place.gui.explore.timeout.t3"},
    {"place.explore.timeout.t4", "use --set synth.place.gui.explore.timeout.t4"},
    {"place.explore.timeout.foreground", "use --set synth.place.gui.explore.timeout.foreground"},
    {"place.explore.timeout.region", "use --set synth.place.gui.explore.timeout.region"},
    {"place.explore.timeout", "use --set synth.place.gui.explore.timeout"},
    {"place.explore.memory_mb", "use --set synth.place.gui.explore.memory_gb=<GiB>|auto (the old value / 1024)"},
    {"place.explore.session_memory_mb", "use --set synth.place.gui.explore.session_memory_gb=<GiB>|auto (the old value / 1024)"},
    {"place.explore.disk_mb", "use --set synth.place.gui.explore.disk_gb=<GiB> (the old value / 1024)"},
    {"place.explore.history_mb", "use --set synth.place.gui.explore.history_gb=<GiB> (the old value / 1024)"},
    {"clock_gate", "use --set synth.clock.gate"},
    {"clock_gate_min_bits", "use --set synth.clock.gate_min_bits"},
    {"clock_gate_depth", "use --set synth.clock.gate_depth"},
    {"clock_data_input", "use --set synth.clock.data_input"},
    {"derived_clock", "use --set synth.clock.derived"},
    {"pcrs.clock_report", "use --set synth.clock.report"},
    {"max_fanout", "use --set synth.fanout.max"},
    {"fanout_trees", "use --set synth.fanout.trees"},
    {"place.virtual_buffers.realize", "use --set synth.place.virtual_data_buffers.realize for data and synth.place.virtual_clock_buffers.realize for clocks"},
    {"boundary_buffer",
     "region inputs are always fanout-treed now (each under its share of synth.fanout.max, a primary input under the "
     "whole cap); drop the setting"},
    // The physical clock tree options (2026-12-11): synth.place.pcrs.clock -> synth.clock.tree, the rest under
    // synth.clock.tree.* (the reset ones stay synth.place.pcrs.reset_*).
    {"place.pcrs.clock", "use --set synth.clock.tree"},
    {"place.pcrs.clock_layers", "use --set synth.clock.tree.layers"},
    {"place.pcrs.clock_rc_fit", "use --set synth.clock.tree.rc_fit"},
    {"place.pcrs.retained_reach", "use --set synth.clock.tree.retained_reach_tracks"},
    {"place.pcrs.initial", "use --set synth.clock.tree.initial"},
    {"place.pcrs.source_fork", "use --set synth.clock.tree.source_fork"},
    {"place.pcrs.leaf_pull", "use --set synth.clock.tree.leaf_pull"},
    {"place.pcrs.leaf_pull_reach_um", "use --set synth.clock.tree.leaf_pull_reach_tracks"},
    {"place.pcrs.leaf_pull_min", "use --set synth.clock.tree.leaf_pull_min"},
    {"place.pcrs.leaf_pull_max", "use --set synth.clock.tree.leaf_pull_max"},
    {"place.pcrs.gate_pull", "use --set synth.clock.tree.gate_pull"},
    {"place.pcrs.gate_pull_max", "use --set synth.clock.tree.gate_pull_max"},
    {"place.pcrs.hold_area_um2", "use --set synth.clock.tree.hold_area_inverters"},
    {"place.pcrs.hold_batch", "use --set synth.clock.tree.hold_batch"},
    {"place.pcrs.hold_area_frac", "use --set synth.clock.tree.hold_area_frac"},
    {"place.pcrs.hold_max_cells", "use --set synth.clock.tree.hold_max_cells"},
    {"place.pcrs.hold_target_ps", "use --set synth.clock.tree.hold_target_percent"},
    {"place.pcrs.gate_clone_trials", "use --set synth.clock.tree.gate_clone_trials"},
    {"place.pcrs.gate_raise_trials", "use --set synth.clock.tree.gate_raise_trials"},
    {"place.pcrs.gate_leaf_trials", "use --set synth.clock.tree.gate_leaf_trials"},
    {"place.pcrs.gate_merge_trials", "use --set synth.clock.tree.gate_merge_trials"},
    {"place.pcrs.skew_rounds", "use --set synth.clock.tree.skew_rounds"},
    {"place.pcrs.skew_period_fraction", "use --set synth.clock.tree.skew_period_fraction"},
    {"place.pcrs.skew_hold_margin_ps", "use --set synth.clock.tree.skew_hold_margin_percent"},
    {"place.pcrs.gate_activity", "use --set synth.clock.tree.gate_activity"},
    {"place.pcrs.leaf_schedule", "use --set synth.clock.tree.leaf_schedule"},
    {"place.pcrs.incremental_trials", "use --set synth.clock.tree.incremental_trials"},
    {"place.pcrs.balance", "use --set synth.clock.tree.balance"},
    {"place.pcrs.balance_bounds", "use --set synth.clock.tree.balance_bounds"},
    {"place.pcrs.arrival_targets", "use --set synth.clock.tree.arrival_targets"},
    {"place.pcrs.leaf_fanout", "use --set synth.clock.tree.leaf_fanout"},
    {"place.pcrs.leaf_radius_um", "use --set synth.clock.tree.leaf_radius_tracks"},
    {"place.pcrs.trunk_drive_steps", "use --set synth.clock.tree.trunk_drive_steps"},
    {"place.pcrs.max_slew_ps", "use --set synth.clock.tree.max_slew_percent"},
    {"place.pcrs.source_upsize", "use --set synth.clock.tree.source_upsize"},
    {"place.pcrs.source_buffer", "use --set synth.clock.tree.source_buffer"},
    {"place.pcrs.source_root_um", "use --set synth.clock.tree.source_root_tracks"},
    {"place.pcrs.trunk_replant", "use --set synth.clock.tree.trunk_replant"},
    {"place.pcrs.trunk_fanout", "use --set synth.clock.tree.trunk_fanout"},
    {"place.pcrs.tree_nets", "use --set synth.clock.tree.nets"},
    {"place.pcrs.enable_with_gate", "use --set synth.clock.tree.enable_with_gate"},
    {"place.pcrs.compact_gate_forks", "use --set synth.clock.tree.compact_gate_forks"},
    {"place.pcrs.score_half_cycle", "use --set synth.clock.tree.score_half_cycle"},
    {"place.pcrs.time_inverted_capture", "use --set synth.clock.tree.time_inverted_capture"},
    {"place.pcrs.windows", "use --set synth.clock.tree.windows"},
    {"place.pcrs.pad_limit_ps", "use --set synth.clock.tree.pad_limit_percent"},
    {"place.pcrs.leaf_drive_steps", "use --set synth.clock.tree.leaf_drive_steps"},
    {"place.pcrs.after_gr", "use --set synth.clock.tree.after_gr"},
    {"place.clock_gate_flatten", "use --set synth.clock.gate_flatten"},
    {"place.quadratic_seed_clock", "use --set synth.clock.quadratic_seed"},
    {"route.clock_stage", "use --set synth.clock.route_stage"},
    {"route.clock_trunk_discount", "use --set synth.clock.route_trunk_discount"},
    {"place.timing_margin", "enable synth.timing.targets and use synth.timing.window_percent and/or synth.timing.max_cell_percent"},
    {"place.color_resynth.percent", "enable synth.timing.targets and use synth.timing.window_percent"},
    {"place.legalize.timing_threshold", "enable synth.timing.targets and use synth.timing.window_percent"},
    {"place.satlegalize.spill_slack_margin_ps", "enable synth.timing.targets and use synth.timing.window_percent"},
    {"place.legalize.critical_fraction", "enable synth.timing.targets and use synth.timing.max_cell_percent"},
    {"place.satlegalize.route.critical_fraction", "enable synth.timing.targets and use synth.timing.max_cell_percent"},
    {"place.bins", "use --set synth.place.grid.density=<bins>"},
    {"place.seed", "the start-position file is synth.place.start_map; the RNG seed is lhd.seed"},
    {"place.bin_max", "use --set synth.place.grid.density_max"},
    {"place.local_density_bins", "use --set synth.place.grid.local"},
    {"place.dynamic_bins", "use --set synth.place.grid.density_mode=dynamic (false: fixed)"},
    {"place.auto_bins", "use --set synth.place.grid.density_mode=macro (false: fixed)"},
    {"place.busorder.max_cells", "use --set synth.place.region.max_cells"},
    {"place.busorder.merge_um", "use --set synth.place.region.merge_tracks"},
    {"place.busorder", "use --set synth.place.region.busorder"},
    {"place.boundarypins", "use --set synth.place.region.boundarypins"},
    {"place.boundarypins.split", "use --set synth.place.region.boundarypins.split"},
    {"place.boundarypins.order", "use --set synth.place.region.boundarypins.order"},
    {"place.boundarypins.iterations", "use --set synth.place.region.boundarypins.iterations"},
    {"place.boundarypins.max_displacement_um", "use --set synth.place.region.boundarypins.max_displacement_tracks"},
    {"place.pinalign", "use --set synth.place.region.pinalign"},
    {"place.legalize.max_density", "use --set synth.place.legalize.bin.max_density"},
    {"place.satlegalize.region_size", "use --set synth.place.satlegalize.bin.size_tracks"},
    {"place.satlegalize.route_grid", "use --set synth.place.satlegalize.bin.grid=route (false: none)"},
    // Shared per-stage mechanisms grouped as sub-options (2026-12-12): <stage>.snap.*, <stage>.pin_adjust.*,
    // <stage>.align.*, <stage>.anchor.*, macro.magnet.*, macro.refine.*, macro.cell_density.*, macro.density_pull.*,
    // cell_repulsion.*, fp.auto.*; the macro plan's generator search is macro.arrangement_search.*.
    {"place.fp.alignment", "use --set synth.place.fp.snap.alignment"},
    {"place.fp.spacing_tolerance", "use --set synth.place.fp.snap.spacing_tolerance"},
    {"place.fp.spacing_penalty", "use --set synth.place.fp.snap.spacing_penalty"},
    {"place.fp.symmetry", "use --set synth.place.fp.snap.symmetry"},
    {"place.fp.max_displacement", "use --set synth.place.fp.snap.displacement"},
    {"place.macro.snap_mode", "use --set synth.place.macro.snap.mode"},
    {"place.macro.snap_alignment", "use --set synth.place.macro.snap.alignment"},
    {"place.macro.snap_spacing_tolerance", "use --set synth.place.macro.snap.spacing_tolerance"},
    {"place.macro.snap_spacing_penalty", "use --set synth.place.macro.snap.spacing_penalty"},
    {"place.macro.snap_symmetry", "use --set synth.place.macro.snap.symmetry"},
    {"place.macro.snap_displacement", "use --set synth.place.macro.snap.displacement"},
    {"place.macro.snap_tolerance", "use --set synth.place.macro.snap.tolerance"},
    {"place.macro.snap_weight", "use --set synth.place.macro.snap.weight"},
    {"place.fp.pin_interval", "use --set synth.place.fp.pin_adjust.interval"},
    {"place.fp.pin_step", "use --set synth.place.fp.pin_adjust.step"},
    {"place.fp.pin_improvement", "use --set synth.place.fp.pin_adjust.improvement"},
    {"place.macro.pin_interval", "use --set synth.place.macro.pin_adjust.interval"},
    {"place.macro.pin_step", "use --set synth.place.macro.pin_adjust.step"},
    {"place.macro.pin_improvement", "use --set synth.place.macro.pin_adjust.improvement"},
    {"place.fp.align_weight", "use --set synth.place.fp.align.weight"},
    {"place.fp.align_sigma", "use --set synth.place.fp.align.sigma"},
    {"place.fp.align_start", "use --set synth.place.fp.align.start"},
    {"place.fp.align_full", "use --set synth.place.fp.align.full"},
    {"place.macro.align_weight", "use --set synth.place.macro.align.weight"},
    {"place.macro.align_sigma", "use --set synth.place.macro.align.sigma"},
    {"place.macro.align_start", "use --set synth.place.macro.align.start"},
    {"place.macro.align_full", "use --set synth.place.macro.align.full"},
    {"place.macro.align_overlap_boost", "use --set synth.place.macro.align.overlap_boost"},
    {"place.macro.align_nearest", "use --set synth.place.macro.align.nearest"},
    {"place.macro.align_global", "use --set synth.place.macro.align.global"},
    {"place.macro.magnet_start_displacement", "use --set synth.place.macro.magnet.start_displacement"},
    {"place.macro.magnet_before_snap", "use --set synth.place.macro.magnet.before_snap"},
    {"place.macro.magnet_settle_window", "use --set synth.place.macro.magnet.settle_window"},
    {"place.macro.magnet_settle_displacement", "use --set synth.place.macro.magnet.settle_displacement"},
    {"place.macro.magnet_max_gap", "use --set synth.place.macro.magnet.max_gap"},
    {"place.macro.magnet_density_fraction", "use --set synth.place.macro.magnet.density_fraction"},
    {"place.macro.magnet_max_per_round", "use --set synth.place.macro.magnet.max_per_round"},
    {"place.macro.magnet_max_rounds", "use --set synth.place.macro.magnet.max_rounds"},
    {"place.macro.explore", "use --set synth.place.macro.arrangement_search"},
    {"place.macro.explore.candidates", "use --set synth.place.macro.arrangement_search.candidates"},
    {"place.macro.explore.cell_iterations", "use --set synth.place.macro.arrangement_search.cell_iterations"},
    {"place.macro.explore.metric", "use --set synth.place.macro.arrangement_search.metric"},
    {"place.macro.explore.margin_pct", "use --set synth.place.macro.arrangement_search.margin_pct"},
    {"place.macro.explore.margin_ps", "use --set synth.place.macro.arrangement_search.margin_percent"},
    {"place.macro.explore.eval_iterations", "use --set synth.place.macro.arrangement_search.eval_iterations"},
    {"place.fp.anchor", "use --set synth.place.fp.anchor.weight"},
    {"place.fp.anchor_macros_only", "use --set synth.place.fp.anchor.macros_only"},
    {"place.macro.refine_rounds", "use --set synth.place.macro.refine.rounds"},
    {"place.macro.refine_iterations", "use --set synth.place.macro.refine.iterations"},
    {"place.macro.cell_density_weight", "use --set synth.place.macro.cell_density.weight"},
    {"place.macro.cell_density_reach", "use --set synth.place.macro.cell_density.reach"},
    {"place.macro.density_pull_weight", "use --set synth.place.macro.density_pull.weight"},
    {"place.macro.density_pull_range", "use --set synth.place.macro.density_pull.range"},
    {"place.cell_repulsion_weight", "use --set synth.place.cell_repulsion.weight"},
    {"place.cell_repulsion_reach", "use --set synth.place.cell_repulsion.reach"},
    {"place.cell_repulsion_start", "use --set synth.place.cell_repulsion.start"},
    {"place.fp.auto_share", "use --set synth.place.fp.auto.share"},
    {"place.fp.auto_min_copies", "use --set synth.place.fp.auto.min_copies"},
    {"place.fp.auto_min_copy_share", "use --set synth.place.fp.auto.min_copy_share"},
    {"place.fp.auto_candidates", "use --set synth.place.fp.auto.candidates"},
    {"place.fp.auto_tolerance", "use --set synth.place.fp.auto.tolerance"},
};

// The `lhd pass` subcommand vocabulary (pass_command dispatches exactly these).
// ONE spelling for every surface that lists it -- the bare-`pass` usage error,
// the unknown-subcommand hints, the general help and the machine records --
// so the lists can never disagree again.
inline constexpr std::string_view kPassSubcommands
    = "color <alg> | partition | single_edge | fflop | satopt | abc | bsyn | opentimer | formal | liberty gensim | semdiff | analyze | lg2lnast | lnast-llvm";

// One --set/--config option in the `pass.flag` vocabulary: an EPRP label of
// the method that consumes it. Enumerated from the live registry, so
// `lhd list options`, --set validation, and the lhd.toml tables can never
// drift apart.
struct Set_option {
  std::string name;           // "cgen.srcmap"
  std::string method;         // "inou.cgen.verilog" (the consuming EPRP method)
  std::string default_value;  // "" = no default
  std::string help;           // the registered help text, in full
};

// Every option --set/--config accepts, sorted by name. Runs init_engine()
// itself (idempotent).
std::vector<Set_option> list_set_options();

// Engine commands (compile/lec/scan/pass/tool/lsp). Requires the pass registry
// to be initialized. Throws Lhd_error or std::exception on failure.
void run_engine_command(Options& opts, Result& res);

// Map an engine failure to the error.class taxonomy via the diag sink (the
// most recent error-severity record); falls back to `internal`.
Lhd_error classify_engine_failure(std::string_view fallback_msg);

// Initialize the pass/inou registry: every static Pass_plugin plus
// setup_inou_yosys() (no REPL-style Top/Meta command surface).
void init_engine();

// Name the crash. A pass that dies on SIGSEGV (ABC and the solvers do not
// null-check their allocations) unwinds nothing, so no diagnostic, no result
// envelope and no exit-code class ever reach the user -- and off glibc the
// installed handler prints not even a backtrace, leaving a bare exit 1 with no
// output at all. install_crash_reporter() reports which step died and where its
// log is, from data run_step parks in fixed buffers for the handler to read.
void install_crash_reporter();

// Deterministic content-hash run_id over (tool version + command + resolved
// config + input bytes). The input bytes include the transitive on-disk import
// closure of every Pyrope source (resolved like the compile driver does), so
// an edit of an imported file moves it. A lec --impl/--ref side of kind lg:
// hashes only its per-side --top slice — the top graph(s) plus transitive Sub
// dependencies, bodies AND library.txt IO declarations — because the proof
// reads nothing else, so nothing else may move the run_id. The side role and
// per-side top hash into every impl/ref row (file or directory); --lib model
// libraries and every other directory input hash whole.
std::string route_input_identity(const Options& opts);
std::string compute_run_id(const Options& opts);

// Serialize the result envelope (single JSON line) to --result-json or stdout.
void write_result(const Options& opts, const Result& res);
// `lhd synth --gui` when the run failed: show the error (and the error diagnostics) in the page and keep serving, so a
// restart with other flags is possible, until the user exits. A no-op without a GUI session.
void gui_report_failure(const Result& res);
// `lhd pcrs-replay DEF OUT_DIR [--clock-port PORT]... synth ARGS...`: only the final PCRS clock build on a placed DEF
// (argv[0] is "lhd", argv[1] "pcrs-replay"). Exit 0 when it builds, 7 when it fails, 2 on a usage error.
int  pcrs_replay(int argc, char** argv);

}  // namespace lhd
