// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "effort.hpp"
#include "hhds/graph.hpp"
#include "phase_sched.hpp"
#include "property_types.hpp"
#include "solve_stats.hpp"
#include "solver_profile.hpp"
#include "state_match.hpp"
#include "work_clock.hpp"

namespace livehd::lec {

// L1 relational query API. v1 covers the combinational equivalence client:
// prove_equal(ref, impl) under assume_equal(primary inputs). prove_distinct /
// is_sat are the duals/relatives (added as the clients land).

// Machine-readable counterexample trace: the reproducible input sequence a
// REFUTED BMC run found, uncapped and grouped by cycle (the display `witness`
// string caps its input tokens for readability). `lhd lec` turns this into a
// self-contained Pyrope testbench (simfail_<top>.prp) that drives BOTH designs with
// the sequence and dumps a VCD, so the divergence is visualized / re-run.
// Only the BMC engine fills it — its CEX is reachable from reset; the inductive
// engine's single-step CEX may be an unreachable step-case, so `ind` leaves it
// empty (and the `auto` portfolio only trusts a BMC-Refuted, so a REFUTED verdict
// always carries a BMC trace).
struct Witness_in {
  std::string name;   // primary-input name (implicit `clock`/`reset` included)
  std::string value;  // satisfying value, decimal (unsigned magnitude)
  int width = 1;      // symbol bit-width
};
struct Witness_cycle {
  bool reset_asserted = false;     // a reset-hold prologue cycle
  std::vector<Witness_in> inputs;  // every primary input this cycle
};
struct Witness_trace {
  int reset_cycles = 0;                      // leading reset-hold cycles
  int diverge_cycle = -1;                    // index into `cycles` of the first output divergence
  std::vector<std::string> diverge_outputs;  // "name(ref=X impl=Y)" tokens at diverge_cycle
  std::vector<Witness_cycle> cycles;         // driven sequence (reset prologue first)
  // F7 root cut — the FIRST diverging STATE cut (the state the diverging output
  // inherits), for the machine-readable simfail JSON and the source-mapped root
  // clause. `root_src` is "file:line" of the flop's declaration (empty if the
  // node carried no source id). All empty when the trace has no state cut.
  std::string root_key;             // canonical flop key (display-stripped in the clause)
  int root_cycle = -1;              // checked step of the diverging cut
  std::string root_ref, root_impl;  // paired current values (unsigned-magnitude decimal)
  std::string root_src;             // "file:line" of the flop decl, or ""
  // The start state the counterexample chose (formal verify's cvc5 engine;
  // empty from the others): every register by its flop key (canon_flop_name)
  // and every array by its cut key, the values it holds before cycle 0. A run
  // from this state with these inputs reproduces the trace.
  bool start_known = false;  // the engine reported the start state (cvc5 and ABC traces both do)
  std::vector<Witness_in> start_regs;
  struct Array_start {
    std::string key;
    std::string name;  // canon_flop_name of the memory's hierarchical name, for a reader that matches it to its own graph
    int addr_w = 0;
    int bits = 0;
    int size = 0;
    std::string fill;                                       // every entry not listed (decimal)
    std::vector<std::pair<std::string, std::string>> entries;  // address, value (decimal), increasing
  };
  std::vector<Array_start> start_arrays;
  bool empty() const { return cycles.empty(); }
};

struct Portfolio_arm_stats {
  std::string engine, profile, verdict;
  int64_t elapsed_work = 0;
  bool won = false, killed = false, queued = false;
};
struct Query_result {
  std::vector<Portfolio_arm_stats> arms;
  Verdict verdict = Verdict::Undecided;
  std::string witness;  // satisfying input assignment when Refuted
  std::string detail;   // engine / bound / encode error, for diagnostics

  // The DECIDING sub-result's own detail when `detail` concatenates several
  // undecided attempts (the auto portfolio fold): the top-level outcome is
  // classified from this text (query_outcome), never from the concatenation,
  // whose other arms' keywords would otherwise compete by substring precedence
  // (one arm's wall-deadline kill must not hide another arm's contradictory
  // assumptions). Empty = classify `detail` itself.
  std::string cause_detail;

  // The ENCODER refused a cell/shape it does not model (Encoded::unsupported) —
  // e.g. a Latch, an unsupported op. Unlike a solver give-up this decided
  // NOTHING and no extra budget can change it, so it is REFUTED-unsupported
  // (exit 7), never a warning: an exit-0 "undecided" here would be read
  // downstream as "verified", which makes every gate built on this run vacuous
  //.
  bool unsupported = false;

  // The miter was EMPTY: not one (output, cycle) pair entered the comparison —
  // either side has no outputs/state at all, or no output could be paired across
  // the two sides. Like `unsupported` (and unlike a solver give-up) this decided
  // NOTHING, and no extra budget can change it, so a driver must exit non-zero
  // unconditionally. Before this flag existed the empty miter was
  // reported as `Proven` with detail "no comparable outputs": `lhd lec` on an
  // empty module printed "PROVEN equivalent", status "pass", exit 0, with ZERO
  // warnings. A check that compares nothing is not a proof of anything.
  bool nothing_compared = false;

  // The Proven verdict is BOUNDED: BMC found no counterexample up to
  // `formal.bound`, which says nothing about deeper cycles. An INDUCTIVE proof
  // leaves this false -- that one is unbounded.
  //
  // A bounded success reports its depth rather than claiming an unbounded
  // inductive proof. This qualifier must survive cache replay and hierarchical
  // composition: a bounded child makes the composed result bounded too.
  bool bounded = false;
  // Driver level: what the bounded proof, and every one it composes, says about
  // a reset asserted again (second_reset_cover of its detail).
  Second_reset second_reset = Second_reset::no;

  bool tested = false;  // sampled effort level reached; NOT an equivalence theorem
  Sample_report sampling;

  // A name-independent packed-register <-> scalar-replica relation can prove
  // the inductive STEP, but it is not a complete proof until BMC from reset
  // establishes that relation on a reachable state. These two wire-visible
  // flags let the auto portfolio combine the independently checked obligations;
  // an explicit ind-only run remains Undecided.
  bool packed_scalar_step_proven = false;
  bool packed_scalar_base_proven = false;

  // The query exhausted its allowance, including during encoding or while
  // queued. Workers serialize this flag so drivers can avoid spending the
  // same budget again on a retry.
  bool budget_killed = false;
  // Narrower: the IND racer itself exhausted its allowance (make_undecided keeps
  // budget_killed = either leg). The int-blast retry exists to turn an ind
  // SOLVER give-up into a proof, so it gates on this one: a bmc-only wall kill
  // leaves ind's give-up genuine, and the retry's own race trusts an ind
  // Proven at once (a stuck bmc there is bounded by the retry's deadline).
  bool ind_budget_killed = false;

  // The INDUCTION-STEP counterexample (inputs, then `| state: ...`) that kept a
  // weaker-than-unbounded verdict from being an unbounded proof: the auto
  // portfolio fell back to a bounded PASS or UNDECIDED while the ind leg
  // found a step CEX from an arbitrary state. The state is what a reader needs
  // to tell an unreachable corner (fix: a proven `assume` over that state) from
  // a real bug (suggestions6 1.6). Empty otherwise.
  std::string step_cex;

  // Structured, uncapped counterexample trace for witness reproduction (empty
  // unless a BMC REFUTE built one). See Witness_trace.
  Witness_trace trace;

  // Which engine produced this verdict + how long it took (for the per-block
  // progress/info record). Normally just the requested engine; under the `auto`
  // portfolio it is the engine that reached the trustworthy verdict FIRST
  // (inductive-Proven or BMC-Refuted) — and for an undecided auto run it lists
  // the attempted engines. `elapsed_work` is that engine's wall-clock (-1 = unset).
  std::string engine;
  long long elapsed_work = -1;

  // Time spent inside formal solver calls only. Unlike elapsed_work, this excludes
  // parsing, graph transforms, encoding, and CVC5 term construction. Hierarchical
  // scheduling uses this value to draw down formal.work_budget.
  long long solve_work = 0;

  // The case-split selector that produced this verdict ("" = no split). The
  // structured twin of the "case-split <name>[Nb]" detail text: the verdict
  // cache persists it as a strategy hint (keyed by def entity name) and replays
  // it next run via lec.split=<name>, so a known-good split is tried first.
  std::string split_used;

  // BMC bound bookkeeping for the `auto` portfolio's bounded-Proven policy: the
  // checked-window size and the number of (output,cycle) comparisons actually run.
  // A BMC `Proven` with output_checks>0 is a BOUNDED proof (no CEX <= bound), which
  // `auto` reports as PASS (transparently labelled) rather than undecided —
  // deeper-than-bound cycles are out of scope by design.
  int checked_steps = 0;
  int output_checks = 0;
  // The reset/flush prologue the BMC ran before its checked window = the
  // deepest pipeline's latency (pipeline_flush_latency). A collapsed-box
  // counterexample can surface flat up to this many cycles later than it did
  // under the boxes, which is how the kernel sizes a deepened confirmation.
  int reset_hold = 0;

  // Structural-correspondence report (so `lhd lec` can ITERATE instead of bailing
  // on the first unmatched cut point). When the two designs don't expose the same
  // set of state/outputs, the miter still runs over the COMMON ones and these list
  // what is unmatched on each side (human-readable, control prefixes stripped).
  // Non-empty `unmatched_*` ⇒ the verdict cannot be a definitive Proven (the
  // correspondence is incomplete); the engine reports Undecided but `detail`/`witness`
  // still carry the matched-portion result + the per-output divergences found.
  std::vector<std::string> unmatched_ref;   // in ref, no corresponding impl signal
  std::vector<std::string> unmatched_impl;  // in impl, no corresponding ref signal

  // Uncertain (tier-2) pairs that were APPLIED for this verdict — copied from
  // Lec_options::uncertain_match by the discipline wrapper; empty when the
  // verdict came from the pair-free confirming retry. On an ind-PROVEN the
  // proof itself validates them: the driver promotes exactly this list to
  // entity-keyed pair hints in the persistent cache.
  std::vector<std::pair<std::string, std::string>> uncertain_pairs_used;

  // Cone digests (cone_digest) this run PROVED for the first time. The engine
  // may live in a forked worker, so it cannot touch the driver's verdict cache
  // itself: it reports what it proved and the driver persists it. See
  // Lec_options::_cone_cache for the read direction.
  std::vector<std::string> cone_proven;

  // M6 compact-loop certificates consumed by this result. Each entry is a
  // machine-readable premise summary (instance/body plus P0..P5 discharge),
  // also emitted on the per-block progress diagnostic. Empty means no compact
  // recurrence was summarized.
  std::vector<std::string> loop_certificates;

  // cvc5 solve-insight accounting (lhd.stats / --stats). Empty (solvers == 0)
  // when stats are off or no cvc5 query ran. Summed, never assigned, at every
  // point that merges two results (the auto portfolio, the case split, the
  // `full` phase pair) — a losing racer really did burn that CPU.
  //
  // TAIL field of the fork wire codec: solving happens in FORKED CHILDREN that
  // _exit(0), so anything not carried by put_cvc5_stats/get_cvc5_stats comes
  // back ALL ZEROS in the parent with NO warning. See the codec comment block at
  // query.cpp:340-351 (and its three repeats) for the four times that exact bug
  // shipped. Add a member here => extend BOTH codec halves.
  Cvc5_stats cvc5;
};

// A register/memory that exists on only one side is not itself part of the
// module's observable interface. It is safe to omit that cut only when every
// COMMON output/state obligation is nevertheless proved for arbitrary values
// of the one-sided state: then the state is unobservable by construction. This
// must stay narrower than generic incomplete correspondence; a missing primary
// output or black-box obligation is never excused by this rule.
//
// Exported because it is also the acceptance rule for CLIENTS of a Proven
// verdict (pass.synth's publication gate): a Proven carrying unmatched cut
// points is sound exactly when this holds, and nowhere else.
// The inductive engines apply it more narrowly still: a key whose CURRENT
// state a name/shape bridge tied to the other side (a bit-blast regroup, a
// memory <-> flop-bank pairing) is never excused, since its value is not free
// (query.cpp `ind_tied_state`), so a Proven never carries one.
template <typename Ref_range, typename Impl_range>
bool internal_state_only(const Ref_range& unmatched_ref, const Impl_range& unmatched_impl) {
  if (unmatched_ref.empty() && unmatched_impl.empty()) {
    return false;
  }
  auto is_state = [](const std::string& name) { return name.starts_with("nxt:") || name.starts_with("mem:"); };
  return std::all_of(unmatched_ref.begin(), unmatched_ref.end(), is_state) && std::all_of(unmatched_impl.begin(), unmatched_impl.end(), is_state);
}

struct Monitor;

// Discharge / engine knobs (filled from the lec.* set-options).
struct Lec_options {
  livehd::work_clock::time_point _work_end{};  // one parent-owned deadline, inherited by every arm
  std::string profile = "internal";            // fresh-solver configuration / portfolio arm
  std::string portfolio = "auto";
  Effort effort = Effort::Legacy;
  // Canonical assumption policy shared by compile, verify, and LEC.
  // true: checked assumptions are proof obligations before use. A checked
  // assumption over the selected top's primary IO is necessarily uncheckable
  // and is treated as an explicitly disclosed assume_nocheck. false: every
  // assume remains active but is trusted like assume_nocheck.
  bool assume_check = true;

  // Equivalence-only internal switch: include design-tier fproperty assumptions
  // in each cvc5 frame. The CLI enables it only after the selected tops have
  // passed the occurrence-aware assumption-discharge preflight (or when
  // assume_check=false explicitly trusts them).
  bool design_assumes = false;

  // Inputs take only the values their integer type declares (attrs::
  // declared_port_range). On for the design the user names, where that is a
  // promise of its environment, disclosed in the detail. Off for a definition
  // proven alone to stand for its instances: nothing proves that a parent keeps
  // the promise (a register without a reset value does not).
  bool hold_input_ranges = false;

  // The port bits the reference releases (graph/release_pair.hpp) are unknown.
  // On for the design the user names. Off for a definition proven alone: its
  // parent reads the value port itself.
  bool release_unknown = false;

  // Reference-side X semantics — the cvc5 analogue of yosys `miter
  // -ignore_gold_x`. "ignore" (default): a ref constant's '?' bits source an
  // undef bit-plane; the miters exclude ref-unknown output/next-state bits from
  // the compare, and the shared state hypothesis binds ref X-state to the
  // impl's value (any impl choice is a legal resolution of a ref don't-care).
  // "zero": legacy behavior — '?' bits silently concretized to 0 on BOTH sides.
  std::string gold_x = "ignore";

  // Implementation-side X semantics (gold_x=ignore only). "zero" (default): its
  // '?' bits and its divisions by zero read 0. "free": each use reads a fresh
  // free value, so the reference must accept every value the implementation can
  // take (Encoder::set_undef_const_free).
  std::string impl_x = "zero";

  std::string engine = "bmc";   // bmc | ind (k-induction) | ic3 | auto (portfolio). This is
                                // the programmatic-API fallback (a single, fork-free engine for
                                // in-pass design-queries); the `lhd lec` CLI defaults to `auto`.
  std::string solver = "cvc5";  // cvc5 | bitwuzla (not yet built)
  // cvc5 int-blasting (solve-bv-as-int): translate the BV encoding to unbounded
  // integer arithmetic inside cvc5 (VMCAI'22 "iand" lazy refinement). Measured
  // split: arithmetic-rewrite miters (reassociated / distributed / commuted
  // multiplies) that neither abc nor BV bit-blasting finish in 60s prove in
  // ~0.1s as integers, while mask/extract/memory-heavy cones degrade to Undecided
  // (nonlinear integer arithmetic is undecidable). Hence:
  //   auto (default) — solve BV-first; a solver-give-up Undecided earns ONE
  //     int-blasted re-solve at the the per-unit min_work budget (int_blast_retry,
  //     called by the drivers — never by the engines, so the portfolio/tier-2
  //     recursion inside prove_equal retries at most once per driver query);
  //   off — never int-blast;
  //   iand | sum | bitwise | bv — force that cvc5 mode from the first solve.
  // Verdicts stay sound either way (the translation is equisatisfiable).
  // Main lec solve path only (the verify engine never int-blasts).
  std::string int_blast = "auto";
  // This query is the integer solve `auto` adds by itself. cvc5 registers integer terms at a cost that grows with the square of the
  // query and counts none of it as work (30 min and 41 GB for a 2.7M-term miter with a 120 s allowance), so it gets a term limit.
  bool _int_blast_auto = false;
  int bound = 6;  // BMC / induction depth
  // formal.work_budget: the deterministic WORK allowance (livehd::work_clock
  // "seconds" = work units: 250,000 counted cvc5 resource units / charged
  // encoder, sampler and ABC steps each; owner rule 2026-12-02 -- no verdict
  // may depend on elapsed time). lhd LEC commands enforce one parent-owned
  // allowance across encoding, obligations, retries, racers and witnesses;
  // _work_end carries the absolute boundary on the work clock, and each cvc5
  // check gets rlimit-per = what is left. A forked racer's work is charged back
  // to its parent. Legacy property verification retains its soft solver-work
  // budget and per-unit floor. 0 means unbounded. Compiler-private resource
  // budgets remain independent of public formal effort settings.
  int work_budget = 0;
  // FLOOR, in seconds, under the soft total: once `timeout` is spent, a unit
  // that has NO verdict yet still gets at least this much solver time so it
  // earns a real Undecided/CEX instead of a silent "not checked". A "unit" is one
  // obligation (verify) or one def (hier lec).
  //
  // This is deliberately allowed to overshoot `timeout` — that is the point.
  // The bound is `timeout + (unsettled units x min_work)`, and what keeps
  // the second term at ONE floor per unit (not one per BMC cycle) is the FREEZE
  // in prove_properties: once the budget is spent, a unit that already has a
  // bounded proof stops deepening, and a unit with none takes its single floored
  // attempt and then latches `undecided_at`, which the cycle loop skips. Removing
  // that freeze turns this into units x cycles x floor.
  //
  // Default 20s. 1s (the value both floors were hardcoded to before this
  // became a knob) is far too small for a unit to earn a real verdict on
  // anything but a trivial def.
  //
  // The measured symptom on a wide design: minion_lec took
  // `minion_dcache_miss_handler` to REFUTED in 2253ms on one run and to UNDECIDED
  // on the next, because most defs land past the soft total and draw the floor
  // (`budget 120s target / 485s actual over 116 def(s) solved, 92 on the 1s
  // floor`). A verdict that flips run to run is unusable as an oracle to debug
  // against, and a 1s floor mints undecided results that read as design problems when
  // they are pure scheduling.
  //
  // Lower it to trade undecided results back for a tighter overrun; the bound is still
  // `timeout + (unsettled units x min_work)` and the run always reports
  // target/actual/units/floored, so the overrun is never silent.
  int min_work = 20;
  // Hierarchical top-down driver: wall budget (seconds) for ONE in-context
  // confirmation of a refuted block (a parent re-proved with the refuted child
  // INLINED). The block CEX was found in milliseconds and every ancestor already
  // proved with the block boxed, so the only open question is whether the CEX is
  // reachable in context; a from-reset BMC of a large parent routinely cannot
  // answer that (cvc5 preprocesses the whole unrolled design), and spending the
  // whole run on it, then on every larger ancestor, hid the known counterexample
  // behind a TIMEOUT. The effective cap is max(confirm_work, 2 x the parent's
  // own boxed proof time), never above a third of `timeout`. 0 = uncapped.
  int confirm_work = 30;
  // Independent budget (seconds, 0 = off) for the SPECULATIVE post-run phase:
  // the hier straggler list, the cvc5 timeout-CORE diagnosis (which subset of
  // still-Undecided obligations is jointly toxic), and P3 invariant MINING. All
  // three are diagnosis — they cost solver time and can never change a verdict —
  // which is why they share one budget that is never drawn from `timeout`
  // (mining's induction rung must be able to open even when the main run is
  // exhausted, which is the normal mining scenario).
  int spec_mining_work = 0;
  // Deterministic per-query budget (cvc5 `rlimit-per`): a machine-/wall-clock-
  // independent internal resource counter, so the SAME config yields the SAME
  // verdict on every machine and build mode. The compile tier sets
  // this (with timeout=0) so a verdict that ELIDES a runtime check is
  // reproducible across `-c dbg`/`-c opt` binaries; the verify/lec CLIs default
  // to wall-clock `timeout`. 0 = off. Both may be set (each bounds a checkSat).
  int compile_resource_limit = 0;
  bool witness = true;             // print counterexample on Refuted
  // Hierarchical driver: before a refuted block is confirmed in context, sample the
  // requested top once for a from-reset counterexample, with at most half of
  // confirm_work. Only a counterexample is used; a silent sample changes nothing.
  bool confirm_sample = false;
  std::string decompose = "auto";  // prove each cut/output diff as a separate UNSAT query
                                   // instead of one monolithic OR-miter. Same proof (an OR
                                   // is UNSAT iff every disjunct is), but each query is a
                                   // small focused cone, so the easy cuts discharge instantly
                                   // and only the genuinely-hard one is the bottleneck.
                                   //   auto  (default): run the per-cut sweep AND fall back
                                   //          to the monolithic solve on any cut that does not
                                   //          discharge — fast when it proves, definitive (+a
                                   //          witness on a real diff) otherwise. The intended
                                   //          everyday mode: same verdict as monolithic, but it
                                   //          turns a 60s monolithic miter into ~1s when the cuts
                                   //          are easy (a name-matched register-correspondence
                                   //          proof of two large front-end netlists is the case).
                                   //   true  : decompose ONLY — report "N/M cuts PROVEN" + the
                                   //          unresolved residue as Undecided, NEVER run the
                                   //          monolithic solve (the diagnostic mode to isolate the
                                   //          hard cone fast, e.g. a wide ALU/barrel-shift cone
                                   //          that needs SAT-sweeping). LHD_LEC_DECOMP_LOG=1 logs each
                                   //          cut's PROVEN/DIFF/unknown verdict.
                                   //   false : monolithic OR-miter only (one big checkSat).
                                   // on/1 == true, off/0 == false.
  std::string cones = "auto";      // register-cone decomposition: before cvc5 sees the induction
                                   // step, try to discharge each per-cut obligation by bit-blasting
                                   // it into an AIG and proving it with ABC (see cone_abc.hpp). Every
                                   // cut ABC proves is SUBTRACTED from the cvc5 obligation, so only
                                   // the cones ABC could not settle are ever handed to the SMT
                                   // solver. This is the classic compare-point decomposition: cutting
                                   // at name-matched registers makes each next-state cone an
                                   // independent combinational miter, which is what a bit-level
                                   // engine is good at (cvc5 chokes on the monolithic OR of a
                                   // tech-mapped pipeline). ABC NEVER decides a verdict on its own:
                                   // only Proven subtracts; a refuted/unknown/unsupported cone stays
                                   // with cvc5, which owns every verdict and witness exactly as
                                   // before.
                                   //   auto (default): subtract what ABC proves, cvc5 does the rest.
                                   //   true : same, and report each cone's outcome (diagnostic).
                                   //   false: skip the ABC pass entirely.
  int conelimit = 10000;           // per-cone ABC SAT conflict budget (0 = ABC's own default).
                                   // Bounds a hard cone so it falls back to cvc5 instead of hanging.

  // There is no design-size gate: every design is attempted. A run that
  // outgrows memory is caught (std::bad_alloc, cvc5 MEMOUT, a forked worker
  // killed at the RLIMIT_AS backstop) and reported as an undecided result
  // whose detail classifies TIMEOUT-memory, never a crash.

  // Reset-phase separation for the BMC engine (lec.phase). The reset-asserted
  // and the free-running behaviors are best checked SEPARATELY:
  //   after_reset (default): hold reset asserted for `reset_cycles` cycles (NO
  //           miter — just to drive both into their reset state), then DEASSERT
  //           it and miter the following `bound` cycles — free-running equivalence.
  //   just_reset : hold every primary reset input ASSERTED on every cycle and
  //           miter each cycle — proves the two designs agree DURING reset.
  //   free_toreset : reset input ranges freely; the unrolling mixes both (the
  //           solver may still assert reset, so it explores odd reset patterns).
  //   full : run BOTH just_reset and after_reset and require equivalence in each.
  //           The after_reset run then has a second reset (second_reset below).
  // A primary reset input is one that drives some flop's reset_pin directly;
  // its asserted level follows the flop's negreset attribute (active-low -> 0).
  std::string phase = "after_reset";  // after_reset | just_reset | free_toreset | full
  int reset_cycles = 2;               // after_reset phase: reset-hold prologue length

  // Optional explicit reset-input spec (lec.reset), comma-separated, each
  // `name` (polarity inferred from a _n/_ni suffix) or `name:lo` / `name:hi`.
  // When set it is AUTHORITATIVE (replaces auto-detection). Auto-detection
  // otherwise finds (a) every primary input that drives a flop reset_pin
  // (async resets) and (b) canonical reset-named inputs like rst / rst_ni
  // (synchronous resets, which the front-end folds into din rather than a
  // reset_pin so they have no structural marker).
  std::string reset;  // e.g. "rst_ni,clr_i:hi"

  // formal.lec.second_reset: the checked window of the after_reset phase holds
  // every reset input RELEASED, so a bounded proof says nothing about a reset
  // asserted again: a netlist that lost a register's reset but blocks its
  // writes while reset is asserted and powers on at the reset value passes.
  // true: reset, `bound` steps, a second reset of `reset_cycles`, `bound` steps.
  // The resets are free inputs in the first `bound` steps, so a second reset at
  // any of them counts too. Where an asynchronous reset stands against a
  // synchronous one under a phase schedule the resets stay released there and the
  // steps of the second reset are not compared. State that only the
  // implementation resets takes its value after every reset. The detail and the
  // headline say so (Second_reset::partly). Sampled efforts have no second reset.
  // The label's default `auto` is true for phase=full: that asks about the reset.
  bool second_reset = false;
  // Internal: false = only the first `bound` steps, with their resets as above.
  bool _second_reset_tail = true;
  // Internal: state without a counterpart resets in both ways, and this run takes the asynchronous resets of the two designs as
  // the same registers (_equal), or as standing against synchronous ones (_differ).
  bool _async_resets_equal = false;
  bool _async_resets_differ = false;
  // Internal, hierarchical driver: the reset inputs the checked window may hold
  // released. Unset = every one (the design the user names). For a definition
  // proven on its own, the ones every instance wires straight to a held reset
  // of the selected top. A reset its parent computes (`rst | clr`) may assert
  // in any cycle, so the proof that stands for the instances leaves it free.
  std::optional<std::vector<std::string>> _released_resets;

  // Explicit register/state CORRESPONDENCE (`lhd lec --match FILE` / lec.match):
  // {ref_state_name, impl_state_name} pairs that name the SAME state element when
  // the two front-ends chose unrelated names — e.g. a firtool stage register
  // `id_ex_ctrl.reg_ex_ctrl_aluop` vs a flat reimplementation `idex_aluop`. Each
  // side is canonicalized (canon_flop_name) and collapsed onto ONE shared cut
  // symbol, so the inductive miter shares their current state and compares their
  // next states directly. Names that already agree (after canon) need no entry;
  // the register-file flop-bank <-> Memory case is bridged structurally, no entry
  // needed there either.
  std::vector<std::pair<std::string, std::string>> match;

  // Tier-2 UNCERTAIN state correspondence (produced by pass/semdiff's
  // full-match signature pass or replayed pair hints): {ref,impl} pairs applied
  // to the flop name-alias exactly like `match`, but SPECULATIVE. prove_equal
  // enforces the uncertain discipline itself: REFUTED with pairs applied is
  // never final — drop ALL of them and re-solve once (a pair-free re-refute is
  // the real FAIL; anything else ceilings at Undecided, since dropping any pair
  // already makes the correspondence incomplete). A timeout/Undecided never
  // retries (the retry's ceiling is the Undecided the timeout already reports).
  // A BOUNDED bmc-Proven is never claimed while pairs are applied (the shared
  // s0 constraints can mask a real bounded CEX — a false PASS). prove_equal
  // drops the speculative pairs and retries BMC through the existing prologue:
  // a detected reset establishes state normally; with no reset, otherwise-
  // uninitialized reference state starts as tracked '?' (or canonical zero
  // under gold_x=zero), matching hardware's unspecified power-on contract.
  // Only that pair-free bounded result, or an unbounded inductive Proven, is
  // accepted. The latter is self-certifying (any inductive, output-implying,
  // initially-true relation certifies) PROVIDED the paired reset/init values
  // are equal, which the producer guarantees and validate_uncertain_pairs
  // re-checks on hint replay.
  std::vector<std::pair<std::string, std::string>> uncertain_match;
  // Semdiff proposals, revalidated against the encoded state and proved by
  // the packed-state portfolio (induction plus reset-reachable base).
  std::vector<livehd::state_match::Register_projection> _state_projections;
  std::vector<livehd::state_match::Memory_projection> _memory_projections;

  // Confident MEMORY correspondence (diverged-use collapse guard; produced
  // by pass/semdiff's full-match signature pass, the mem entries of state_pairs).
  // {ref_mem_hier_name, impl_mem_hier_name}. Unlike flops, memories are NOT
  // name-aliased — they collapse by shape (size×bits) × RTL occurrence order. That
  // occurrence pairing is a false-PROVEN hazard when a shape bucket holds MORE THAN
  // ONE memory per side and the two front-ends emit them in a different order (the
  // wrong two memories then share one initial-contents array). build_shared_mems
  // uses this list (plus canon-name agreement) to CONFIRM an ambiguous bucket's
  // occurrence pairing before collapsing it; an unconfirmed ambiguous bucket is
  // kept UNCOLLAPSED (fresh per-design array symbols) — a sound degrade (worst
  // case Undecided/flat-refute, never a false PROVEN). Empty ⇒ rely on canon names
  // alone (still sound: renamed-and-reordered ambiguous mems stay uncollapsed).
  std::vector<std::pair<std::string, std::string>> mem_match;

  // Memories (raw hier names, either side) that semdiff flagged as GENUINELY
  // diverged — unpaired with a kind/init mismatch or no counterpart (NOT mere
  // symmetric ambiguity). Such a memory must NOT be force-collapsed by shape ×
  // occurrence: the two sides use/initialize it differently, so sharing one
  // current-state array would be unsound. build_shared_mems leaves any shape
  // bucket containing a diverged memory uncollapsed (fresh per-design arrays).
  std::vector<std::string> mem_diverged;

  // `formal.ignore_memory` — memories EXCLUDED from the comparison by the user.
  // Matched by full hier name, canonical name, or bare leaf name (the two
  // front-ends spell a memory differently, so one entry covers both sides).
  //
  // An ignored memory is BLACKBOXED: each read dout becomes ONE SHARED free
  // symbol per (memory, port, cycle) across ref and impl, and no next-state
  // array is built. The logic AROUND it is still proved; nothing is claimed
  // about what it STORES. This is a disclosed ASSUMPTION in exactly the sense
  // `formal.lec.trust` is for a def, and it is the escape hatch for a memory
  // the encoder refuses to model — today, one with PER-PORT clock edge
  // polarity (Ntype::Memory_posclk_mixed).
  std::vector<std::string> ignore_memory;
  // Hierarchical driver only (never a CLI option): output ports of the def under
  // proof that NO instance of it reads, in any parent, on either side. Nothing
  // downstream of such a port exists, so its value cannot reach the top, and the
  // block obligation leaves it out (both encoders emit one constant for it). A
  // synthesized netlist legally drops the logic behind an unread port (bedrock's
  // `.out_stages()  // unused`), so comparing it refuted equivalent blocks.
  std::vector<std::string> unobserved_outputs;
  // Valid-qualified state (formal.lec.valid_qualified; the option defaults to true since 2026-12-01, this
  // struct default stays false for internal callers that do not read the option). A fluid
  // flop's payload is don't-care while its valid is clear (owner ruling
  // 2026-11-30: fflop.v's payload while invalid is don't-care), so the
  // single-step inductive arm relates each paired fluid-flop payload cut
  // (fflop.v names after graph/fflop expand: <cell>.q / <cell>.shadowq, or the
  // Pyrope ___fflop_* mod's <cell>.qr) only where its paired valid cut
  // (<cell>.priv_qValidla2 / <cell>.shadowValid / <cell>.qValid) is set: the
  // hypothesis is `v -> q_ref == q_impl` and the step compares the payload's
  // next state only under the valid's next state. Valid bits stay exact. The
  // relation is weaker than full equality, so it is initially true whenever
  // full equality is, and the step still proves every output: SOUND for any
  // choice of guarded cut (a wrong guess only costs the proof). BMC compares
  // outputs, never state, so it is unaffected.
  bool valid_qualified = false;
  // Explicit induction hints (payload state, one-bit guard state). Guard
  // state stays exact. A failed guess cannot excuse an output mismatch.
  std::vector<std::pair<std::string, std::string>> state_guards;
  // Valid-qualified TOP outputs (formal.lec.valid_outputs=payload:valid,...):
  // each listed payload output is compared only in cycles where its valid
  // output is non-zero (both sides encode it as `valid ? payload : 0`; the
  // valid output itself is still compared exactly). This is an ASSUMPTION about
  // the environment -- the consumer ignores the payload while valid is low --
  // so it changes what is claimed, is disclosed in the verdict and keys the
  // verdict cache. The hierarchical driver applies it to the top def only.
  std::vector<std::pair<std::string, std::string>> valid_outputs;
  // Proven-module black-box collapse (`lhd lec --collapse <def>` / lec.collapse):
  // module-def names the driver has ALREADY proven equivalent in isolation, which
  // are FORCED to the sound black-box path even when they could be flattened (a
  // combinational def supplied via --lib). Their outputs become shared UF(inputs)
  // symbols and their inputs become miter compare points, so the parent proof
  // stops re-solving the leaf's internals ("equal inputs => equal outputs", already
  // discharged when the leaf was proven). Matched case-sensitively (name policy).
  // The bottom-up hierarchical driver fills this with its per-round proven set.
  std::vector<std::string> collapse;

  // Trusted-module assume-equal blackbox (`lhd lec --trust <def>` / lec.trust):
  // module-def names ASSUMED equivalent WITHOUT a proof — the escape hatch for a
  // cell the encoder cannot yet model (a Latch: "sequential op 'latch' not
  // supported yet"). The bottom-up driver skips proving these defs entirely and
  // force-blackboxes their instances in every parent (it seeds them into the
  // effective `collapse` set, so the encoder treats them exactly like a proven
  // collapse — outputs become shared UF(inputs), inputs stay miter compare
  // points), and — unlike a proven collapse — KEEPS them boxed through the
  // flat-confirm re-solve of a refute elsewhere, so a real counterexample in an
  // untrusted cone is still reported (never re-flattened into the unmodeled
  // cell). Boxing over-approximates, so a PASS under trust is a real PASS
  // (modulo the trusted internals) while a refute can only be spurious at a box
  // boundary, never a missed bug outside the trusted cones. The encoder never
  // reads this field — only the driver does; it is a DISCLOSED assumption, so a
  // top proven with a non-empty trust list is reported "PROVEN under N trusted
  // def(s)", never a silent unconditional pass. Matched by entity name (or
  // either side's full spelling), like collapse.
  std::vector<std::string> trust;

  // Structural def-diff reduction (`lec.semdiff`, M3): the semdiff matching
  // algorithm to run per module BEFORE the solver — `none` (default, always LEC)
  // or `structural` (pass/semdiff::structural_match). A def whose ref/impl are
  // structurally IDENTICAL (no unmatched node on either side) AND whose children
  // are all already proven needs NO solver call — it is dropped as proven. Only
  // the changed defs reach cvc5. The driver (lhd lec --set lec.hier=true)
  // consumes this; prove_equal itself ignores it.
  std::string semdiff = "none";

  // Tier-2 speculative state pairing (lec.state_pairing, CLI default on): when
  // unmatched state survives tier-1 name correspondence, the DRIVER runs
  // pass/semdiff's full-match signature pass per def-pair (or replays a
  // persisted pair hint) and injects the surviving pairs as `uncertain_match`.
  // prove_equal itself ignores this flag — it only enforces the uncertain
  // discipline on whatever pairs it is handed.
  bool state_pairing = true;

  // FORMAL PHASE SCHEDULE. When true (the default), a
  // design holding a latch, a negedge endpoint or a recognized clock gate is
  // encoded over FOUR ordered microsteps per source period instead of being
  // rewritten by `pass.single_edge` first. Read-only: no coloring, no graph
  // rewrite, no synthesized phase counter, no timing state threaded through
  // module ports — so it composes across hierarchy, which the M8 rewrite never
  // could (it refuses a latch or a negedge flop inside a def outright).
  //
  // Set false to fall back to the M8 preflight. That path stays a landed
  // standalone transform and the independent Icarus oracle either way; this flag
  // only decides which one FORMAL depends on.
  bool phase_sched = true;

  // BOX MODEL for a PROVEN collapsed child (formal.lec.box_model).
  //
  //   true  (seq, the default) — the child is a SEQUENCE TRANSDUCER and nothing
  //     more. Its proof says: from reset, identical input sequences produce
  //     identical output sequences. So the parent proves the INPUTS equal
  //     (`bbin:` obligations) and shares ONE free symbol per (instance, port,
  //     cycle) for the outputs. No state cut, no uninterpreted function, no
  //     congruence rule — comb and stateful children are the same object here,
  //     because from the caller's side they are.
  //   false (uf) — the legacy `Comb_box` / `State_box` encoding: UF(inputs) for
  //     a stateless child, UF_out(state)/UF_next(inputs,state) plus a threaded
  //     state cut for a stateful one. Kept as an escape hatch and for A/B.
  //
  // Why seq is better and not just simpler: the UF boxes force the query into
  // QF_AUFBV, which DISABLES cvc5's eager bit-blaster (the driver's flat retry
  // exists to work around exactly that); they need `boxcong` to recover
  // "equal inputs => equal next state"; the stateless variant emits NO `bbin:`
  // obligations at all, so a comb box's inputs were never checked; and the
  // stateful variant threads a per-instance state cut whose correspondence can
  // cross two interchangeable instances and refute two equivalent designs.
  // None of that is needed to justify "assume the outputs are equal".
  bool box_seq = true;

  // DESIGN-WIDE CLOCK FOREST, resolved
  // TOP-DOWN once per design and carried BY VALUE so it survives the isolated
  // worker fork. See Clock_forest for what it fixes and why per-endpoint
  // bottom-up resolution cannot: an implicit clock has no cone to walk, and a
  // cone that stops at an opaque boundary names the CHILD's port. Empty means
  // every port is its own root — the pre-propagation behaviour.
  Clock_forest clock_forest;
  // The IMPL side's own forest when the driver built one per side; empty means
  // `clock_forest` serves both designs. Both are keyed by def NAME, and the two
  // designs share names (the same top on each side), so one merged map let the
  // ref's row for a port decide the impl's root for that port too: a ref whose
  // unused `clock` input closed onto its only root `clk_b` scheduled the impl's
  // `clock` registers on `clk_b` -- a register moved between two independent
  // clocks came back PROVEN.
  Clock_forest clock_forest_impl;

  // Input-space case-split (lec.partitions / lec.split): prove the combinational
  // miter one CONTROL-cofactor at a time, in parallel. `partitions` caps the
  // number of forked workers (default 4; <2 disables). `split` names the control
  // input to case-split on ("auto" = pick the input feeding the widest control
  // operand — a variable barrel shift / mux selector — via graph_is_combinational's
  // caller; "" / "none" disables). Each worker sweeps a disjoint slice of the
  // selector's values; every value is pinned to a CONSTANT so cvc5 folds the
  // control-dependent wide operators (a 1088-bit variable ashr becomes a static
  // slice), turning one intractable monolithic miter into many trivial cubes.
  // Only applied to purely combinational pairs (no unreachable-state concern, so
  // any SAT cube is a genuine counterexample). v1: combinational only.
  int partitions = 4;
  int jobs = 4;  // shared formal worker-pool bound (hier proof DAG)
  std::string split = "auto";

  // Internal (set by run_case_split, not a user knob): when `_split_values` is
  // non-empty, prove_equal's ind path runs the cube sweep over exactly these
  // selector values of input `_split_name` instead of the monolithic solve.
  std::string _split_name;
  std::vector<uint64_t> _split_values;

  // One immutable snapshot per run. Per-definition options and solver
  // retries share it while the driver records new proofs separately.
  std::shared_ptr<const absl::flat_hash_set<std::string>> _cone_cache;
  bool _isolated_worker = false;  // one global-pool job: no concurrent solver forks
  // A sampled run that only looks for a counterexample (the hierarchical driver's
  // confirmation of a refuted block). Boxes are allowed as in any BMC (their model
  // is the contract), the unrolling is probed as it grows and stops at the first
  // mismatch, and it gives up when its allowance cannot reach the first checked
  // cycles. Its silence claims nothing: the caller continues as if it had not run.
  bool _refute_only = false;
  // Nobody edits this query's result after the engine returns it, so an isolated
  // worker may send it from inside the engine and exit (see g_worker_deliver).
  bool _final_query = false;
  // Preserve BMC's original share when a collapsed induction attempt precedes
  // flat auto recovery. 0 uses the ordinary half-budget reservation.
  int _bmc_reserved_work = 0;
  // Internal recursion guard: prove_equal() has already copied the design into
  // private scratch, summarized every admissible matched compact loop, and
  // materialized the remaining loop occurrences. Portfolio/tier retries must
  // reuse that prepared graph rather than copying and expanding it again.
  bool _loop_prepared = false;
  bool _ports_fitted = false;  // every unfit Sub port is spelled (scratch)
  // Internal-only mode for the speculative-pair recovery leg. With a detected
  // reset it is inert. Without one, otherwise-uninitialized reference flop state
  // gets a full '?' plane under gold_x=ignore (implementation power-on remains
  // arbitrary); gold_x=zero instead gives both sides canonical zero. This avoids
  // an adversarial independent-state CEX while keeping the chosen no-reset/X
  // contract explicit in the verdict detail.
  bool _init_no_reset = false;

  // lhd.stats / --stats: capture + report cvc5 solve statistics (also
  // registers the cvc5::Plugin -- makes the solve ~8x slower). OFF by default
  // and strictly zero-cost when off: with stats false the engines pass a NULL
  // accumulator, so no Solve_probe impl is built, no plugin is registered and
  // no statistics snapshot is taken. A plain bool -- the expensive plugin tier
  // rides this same flag; there is deliberately no "deep" value.
  bool stats = false;

  // Heuristic-only strategy replay from the persistent cache. `auto` tries a
  // previously winning ind/bmc engine first, then falls back to its complete
  // normal portfolio if the hint no longer settles the edited design.
  std::string _preferred_engine;

  // Impl-side formal helpers accepted by the lhd driver. Every monitor here
  // contains only `assume` properties: internal facts were independently
  // proven unbounded before insertion, input-only facts are disclosed
  // environment constraints, and unchecked facts carry a distinct warning and
  // verdict disclosure. `assumption_key` participates in the verdict-cache key.
  const std::vector<Monitor>* assumptions = nullptr;
  std::string assumption_key;
  int proven_helpers = 0;
  int input_assumes = 0;
  int unchecked_assumes = 0;
  int proven_assumes = 0;  // design `assume`s pass.formal proved (disclosed apart from contracts)

  // Compile tier: treat design `assume` fproperties as NO-OPs — never
  // asserted as constraints, never induction hypotheses (they still occupy an occ
  // slot / a Prop_result, but are neither checked nor used). Sound for the compile
  // tier because a PROVEN invariant assume is auto-satisfied by BMC-from-reset
  // (reachable states already satisfy it) and an UNPROVEN / input assume must
  // never prune an assert's proof (only proven assumes are hypotheses — that
  // discipline lives in the pass.formal driver, which proves assumes separately
  // and recovers assume-dependent elisions with the single-frame Prover). The
  // verify CLI leaves this false: there, child/local assumes are proof
  // obligations (prove-then-use), a selected-top IO one included; an explicit
  // assume_nocheck, or every assume under formal.assume_check=false, is a
  // disclosed free environment constraint.
  bool ignore_assumes = false;

  // Verify-obligation cache hooks. The engine computes a rule-F key downstream
  // of encoding; the CLI supplies the persistent store without coupling this
  // reusable library to lhd/formal_cache.
  std::function<bool(std::string_view)> verify_cache_lookup;
  std::function<void(std::string)> verify_cache_store;

  // Cross-version reuse in the ABC pre-pass (formal.reuse): bits of
  // kReuseEquiv | kReuseCex | kReuseInv, each property's store under
  // `reuse_dir` (one directory per property identity). `pdr` adds an
  // all-cycles PDR proof; `abc_mem` lets designs with memories into the
  // pre-pass with memory reads abstracted (inexact: refutes go to cvc5).
  unsigned seq_reuse = 0;
  std::string reuse_dir;
  bool abc = false;  // ABC bmc3 pre-pass (also on with reuse equiv/cex/inv, pdr, abc_mem)
  bool pdr = false;
  bool abc_mem = false;
  // ABC sequential tier, deterministic counts (owner rule 2026-12-02; the
  // retired formal.pdr_timeout / sec_timeout / abc_budget were seconds).
  int pdr_conflicts = 1'000'000;      // formal.pdr_conflicts: PDR total SAT conflicts per property
  int sec_conflicts = 150'000;        // formal.sec_conflicts: dsec global induction conflicts per property
  int64_t abc_conflicts = 1'000'000;  // formal.abc_conflicts: bmc3 conflicts per SAT call (both rounds)
  std::string reuse_run;              // this lhd run (its own stored answers are not reuse)

  // P3 mining tier. Mining itself is gated by spec_mining_work>0 (it spends that
  // budget, never `timeout`). "" = report only the inductive survivors;
  // "speculative" = also report base-proven candidates the induction step
  // dropped (bounded facts an agent may still find suggestive).
  std::string mine;
};

// lec.decompose mode predicates (auto | true | false; on/1==true, off/0==false).
// `lec_decompose_try` = run the per-cut sweep; `lec_decompose_fallback` = on a cut
// that does not discharge, fall back to the monolithic solve for a definitive
// verdict + witness (only `auto`). `true` runs the sweep but never the monolithic
// solve (the diagnostic mode). See Lec_options::decompose.
inline bool lec_decompose_try(std::string_view m) { return m == "auto" || m == "true" || m == "on" || m == "1"; }
inline bool lec_decompose_fallback(std::string_view m) { return m == "auto"; }

// lec.cones mode predicates (auto | true | false). `lec_cones_try` = run the ABC
// cone pass; `lec_cones_report` = also disclose each cone's outcome. See
// Lec_options::cones.
inline bool lec_cones_try(std::string_view m) { return m == "auto" || m == "true" || m == "on" || m == "1"; }
inline bool lec_cones_report(std::string_view m) { return m == "true" || m == "on" || m == "1"; }

// Normalize a lec.semdiff value to the canonical {none, structural}. `true`/`on`/
// `1` are accepted as ergonomic aliases for `structural` (the only algorithm),
// everything else (false/off/0/none/empty) maps to `none`. Applied at the CLI
// read sites so downstream (the validator + the hierarchical driver) only ever
// sees the canonical pair.
inline std::string lec_canon_semdiff(std::string_view v) {
  if (v == "structural" || v == "true" || v == "on" || v == "1") {
    return "structural";
  }
  return "none";
}

// The BMC engine unrolls `bound` (+ `reset_cycles`) SMT copies of the design;
// an absurd value (e.g. from `--set lec.bound=2000000000`) builds billions of
// cycles and hangs. Callers validate against this ceiling and reject out-of-range
// values with a clean diagnostic. Real bounds are tiny (tests use <= 32).
inline constexpr int kLecMaxUnroll = 100000;

// "" if bound/reset_cycles are in [0, kLecMaxUnroll], else a human message.
inline std::string lec_options_range_error(const Lec_options& o) {
  try {
    const auto& profile = solver_profile(o.profile);
    if (profile.incremental) {
      return "verify is not a LEC profile";
    }
    if (is_sampled(o.effort) && profile.needs_models_off) {
      return "sampled efforts require a model-producing profile";
    }
    if (o.portfolio != "auto") {
      for (const auto& arm : parse_portfolio(o.portfolio)) {
        if (is_sampled(o.effort) && (arm.engine != "bmc" || solver_profile(arm.profile).needs_models_off)) {
          return "sampled portfolios require BMC arms with model support";
        }
      }
    }
  } catch (const std::invalid_argument& error) {
    return error.what();
  }

  if (is_sampled(o.effort) && o.phase != "after_reset") {
    return "sampled effort presets require formal.phase=after_reset";
  }
  if (!o.state_guards.empty()) {
    absl::flat_hash_set<std::string_view> payloads;
    for (const auto& [payload, guard] : o.state_guards) {
      if (payload.empty() || guard.empty() || guard.contains(':') || !payloads.insert(payload).second) {
        return "formal.lec.state_guards expects comma-separated payload:guard pairs with distinct payloads";
      }
    }
    for (const auto& [payload, guard] : o.state_guards) {
      if (payloads.contains(guard)) {
        return "formal.lec.state_guards requires an exact guard, but '" + guard + "' is itself a payload";
      }
    }
  }
  if (o.bound < 0 || o.bound > kLecMaxUnroll) {
    return "formal.bound out of range (0.." + std::to_string(kLecMaxUnroll) + "), got " + std::to_string(o.bound);
  }
  if (o.reset_cycles < 0 || o.reset_cycles > kLecMaxUnroll) {
    return "formal.reset_cycles out of range (0.." + std::to_string(kLecMaxUnroll) + "), got " + std::to_string(o.reset_cycles);
  }
  if (o.phase != "after_reset" && o.phase != "just_reset" && o.phase != "free_toreset" && o.phase != "full") {
    return "formal.phase unknown '" + o.phase + "' (after_reset | just_reset | free_toreset | full)";
  }
  if (o.engine != "bmc" && o.engine != "ind" && o.engine != "ic3" && o.engine != "auto") {
    return "formal.engine unknown '" + o.engine + "' (bmc | ind | ic3 | auto)";
  }
  if (o.impl_x != "zero" && o.impl_x != "free") {
    return "formal.lec.impl_x unknown '" + o.impl_x + "' (zero | free)";
  }
  if (o.impl_x == "free" && o.gold_x == "zero") {
    return "formal.lec.impl_x=free requires formal.lec.gold_x=ignore (gold_x=zero reads the ?/X bits of both sides as 0)";
  }
  if (o.impl_x == "free" && !o.box_seq) {
    return "formal.lec.impl_x=free requires formal.lec.box_model=seq (a uf box gives every instance of a definition the same undefined value)";
  }
  if (o.semdiff != "none" && o.semdiff != "structural") {
    return "formal.lec.semdiff unknown '" + o.semdiff + "' (none | structural)";
  }
  if (o.decompose != "auto" && o.decompose != "true" && o.decompose != "false" && o.decompose != "on" && o.decompose != "off" && o.decompose != "1"
      && o.decompose != "0") {
    return "formal.lec.decompose unknown '" + o.decompose + "' (auto | true | false)";
  }
  if (o.cones != "auto" && o.cones != "true" && o.cones != "false" && o.cones != "on" && o.cones != "off" && o.cones != "1" && o.cones != "0") {
    return "formal.lec.cones unknown '" + o.cones + "' (auto | true | false)";
  }
  if (o.conelimit < 0) {
    return "formal.lec.conelimit must be >= 0 (0 = ABC default), got " + std::to_string(o.conelimit);
  }
  if (o.int_blast != "auto" && o.int_blast != "off" && o.int_blast != "iand" && o.int_blast != "sum" && o.int_blast != "bitwise" && o.int_blast != "bv") {
    return "formal.lec.int_blast unknown '" + o.int_blast + "' (auto | off | iand | sum | bitwise | bv)";
  }
  return {};
}

// Prove the (combinational) outputs of `ref` and `impl` equal for all inputs,
// matching primary inputs by name. Returns Proven / Refuted(+witness) /
// Undecided(+detail).
//
// `sub_lib` (optional): name-hash Gid -> definition graph, used to flatten
// `Sub` instances inline during encoding (M5). Needed when a side is a
// hierarchical / standard-cell netlist (e.g. an ABC mapping whose cells resolve
// to gensim models); nullptr keeps the sound Sub -> Undecided.
Query_result prove_equal(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts = {},
                         const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib = nullptr);

// Tuple-leaf <-> flat-bus port-shape divergence between a corresponding def
// pair: TRUE when at least one port is declared FLAT (`base`, W bits) on one
// side while the other side declares only LEAVES (`base.<field>` decls, any
// nesting depth, whose widths sum to W) — the Pyrope tuple-port vs
// SystemVerilog packed-bus lowering split. prove_equal() bridges the split
// with bundle compare points at its own top-level boundary, but a collapsed
// PROVEN child (a black box) is corresponded by port NAMES and cannot; the
// hierarchical driver uses this predicate to leave such a child OUT of the
// collapse set so it is descended (flattened into the parent) instead.
bool io_bundle_split(hhds::Graph* ref, hhds::Graph* impl);

// Worker-pipe framing for a forked solver's serialized result.
//
// The result codecs are deliberately TAIL-TOLERANT (a short blob stops the
// parse and keeps the trailing fields at their defaults) so a build can add a
// field without breaking an older reader. That rule is wrong for a blob the
// pipe TRUNCATED, because the trailing fields are the soundness qualifiers
// (`bounded`, `unsupported`, `nothing_compared`) and every default reads as
// "nothing to worry about" -- a child SIGKILLed by the wall backstop or its
// RLIMIT_AS share, mid-write, would otherwise hand the parent an UNBOUNDED
// Proven for a bounded claim. Framing makes truncation a parse failure, which
// every caller already routes to "worker produced no result" -> Undecided.
//
// Exposed (rather than file-local) so the seam has a direct regression test.
std::string frame_blob(std::string_view payload);

// False for a short header, a short payload, or trailing garbage: any frame
// that is not byte-exact is no result at all.
bool unframe_blob(std::string_view b, std::string_view& payload);

// Wall deadline (ms, 0 = none) the parent enforces on a forked racer set (the
// auto ind|bmc race, the verify strategy race, the case-split cube workers).
// cvc5's tlimit-per bounds one checkSat but not its preprocessing (push /
// NonClausalSimp) nor a single eager CaDiCaL solve, so without this a stuck
// racer made `formal.work_budget` advisory (formal.work_budget=60 ran 15+ minutes).
// Each racer runs ONE leg under one formal.work_budget allowance, may draw one
// the per-unit min_work floor once it is spent, and also encodes (which
// formal.work_budget deliberately excludes), so the deadline is
//   formal.work_budget + the per-unit min_work + grace,
//   grace = clamp(formal.work_budget / 4, 10 s, 60 s).
// 0 when formal.work_budget == 0 (unbounded / the deterministic rlimit tier) or
// hard_timeout_mult == 0 (the documented "disable the wall backstops"
// setting). A killed racer is a witness-free Undecided, never a verdict.
long long race_deadline_ms(const Lec_options& opts);

// The verify STRATEGY race's wall deadline (engine=auto). Unlike one
// equivalence leg, a verify strategy may legitimately overshoot formal.work_budget
// by one the per-unit min_work floor PER unsettled obligation
// (Lec_options::min_work), so the deadline scales with `n_units` (an upper
// bound on the obligation count):
//   (formal.work_budget + max(1, n_units) x the per-unit min_work) [x2 for phase=full]
//   + grace,
// never under formal.work_budget x hard_timeout_mult. 0 exactly when
// race_deadline_ms is 0.
long long verify_race_deadline_ms(const Lec_options& opts, int n_units);

// Run one proof in a fork-isolated worker. Used by the Taskflow hierarchy DAG:
// one task owns at most one active solver child, so the process count is bounded by
// lhd.jobs and cvc5 instances never execute concurrently in threads.
Query_result prove_equal_isolated(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts = {},
                                  const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib = nullptr);

// int_blast=auto second leg: when the BV-first solve `first` came back a
// SOLVER-GIVE-UP Undecided (not unsupported/nothing-compared — those no
// budget can change), re-solve ONCE with cvc5's int-blasting (iand) at the
// the per-unit min_work budget and adopt the retry iff it SETTLES; a retry Undecided
// keeps `first` (its detail names the real bottleneck) with a note appended.
// DRIVER-level only — call it once per driver query, after any flat-confirm,
// never from inside the engines: prove_equal recurses (tier-2 discipline, the
// auto portfolio's per-engine attempts), and a retry in that recursion would
// fire once per inner attempt instead of once per query. `isolated` selects
// prove_equal_isolated for the re-solve (match how `first` was produced).
// No-op unless opts.int_blast == "auto".
Query_result int_blast_retry(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts, Query_result first,
                             const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib = nullptr, bool isolated = false);

// In the detail of a BMC result whose checked window held no reset input
// released: a second reset is part of what it checked.
inline constexpr std::string_view kNo_held_reset_note = "no reset input held released";
// The same for a check with a second reset (formal.lec.second_reset), and for one that compared only a part of it.
inline constexpr std::string_view kSecond_reset_note = "second reset checked";
inline constexpr std::string_view kSecond_reset_partly_note = "second reset partly checked";
// The detail is all that a cached proof keeps.
[[nodiscard]] inline Second_reset second_reset_cover(std::string_view detail) {
  if (detail.contains(kSecond_reset_partly_note)) {
    return Second_reset::partly;
  }
  return detail.contains(kNo_held_reset_note) || detail.contains(kSecond_reset_note) ? Second_reset::checked : Second_reset::no;
}

// The primary reset inputs of the pair the after_reset phase drives.
std::vector<std::string> held_reset_inputs(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& opts);

// Parse a lec.match correspondence spec into {ref_name, impl_name} pairs. Pure (no
// file IO — a caller resolves any leading "@FILE" to its text first). Pairs are
// separated by commas / semicolons / newlines; the two names within a pair by "="
// or whitespace; blank lines and "#" comments are skipped.
std::vector<std::pair<std::string, std::string>> parse_match_pairs(std::string_view text);

// State spellings visible to the top miter and to each definition-local
// miter, including paths into nested instances. Index once for bulk matches.
absl::flat_hash_set<std::string> match_state_names(hhds::Graph* root);

// Validate explicit names once over the user's complete design pair, before
// hierarchy decomposition gives individual queries only a subset of the state.
std::string match_names_error(hhds::Graph* ref, hhds::Graph* impl, const std::vector<std::pair<std::string, std::string>>& pairs);

// Validate tier-2 uncertain {ref,impl} pairs against the two designs before
// injection (pair-hint replay re-validation; fresh same-process semdiff pairs
// are valid by construction but pass through the same gate). A pair survives
// iff BOTH canonical names resolve to exactly one top-level flop on their own
// side, neither name collides with the other side's flop space or with an
// explicit `base.match` entry (the alias is applied to both designs' walks, so
// a collision would silently remap an unrelated flop), the pair target is not
// already taken by an earlier pair, and the reset/init values are equal (a
// both-init-less pair qualifies; init is never paired with init-less). Each
// dropped pair contributes one "ref<->impl: reason" line to `reasons`.
std::vector<std::pair<std::string, std::string>> validate_uncertain_pairs(hhds::Graph* ref, hhds::Graph* impl, const Lec_options& base,
                                                                          const std::vector<std::pair<std::string, std::string>>& pairs,
                                                                          std::vector<std::string>* reasons = nullptr);

// ── single-design property BMC (`lhd formal verify`) ─────────────
//
// Per-property verdict from prove_properties. A property is one fproperty Sub
// (a user assert / assert_always / assume materialized by tolg). Cycle indices
// are ABSOLUTE unroll indices (the after_reset reset-hold prologue occupies
// 0..reset_hold-1; plain `assert` is checked only in the run window,
// `assert_always` at every cycle, and in just_reset every cycle is checked).
// Prefix of the scope of a closed unit's goals (Prop_result::scope): the rest is
// the instance; every other scope is the name of a formal block.
inline constexpr std::string_view k_unit_scope = "unit:";
// A contract seen from its other side (`wall.<goal>`): a fact in the cycles where
// that goal is checked, which excludes the reset prologue.
[[nodiscard]] inline bool is_contract_fact(std::string_view msg) { return msg.starts_with("wall.") || msg.starts_with("'wall."); }

struct Prop_result {
  std::string kind;   // assert | assert_always | assume
  std::string loc;    // source location ("" when tolg carried none)
  std::string msg;    // user message ("")
  std::string block;  // formal-block dotted name + "@instance" ("" = an fproperty in the design itself)
  // Design-body property occurrence path. Empty for a statement authored in
  // the selected top and for sidecar monitors (whose `block` already carries
  // @instance). This makes repeated child contracts independently attributable
  // now and is the identity seam a future hierarchical-verify driver can reuse.
  std::string instance;
  // The obligation's ASSUME SCOPE: the formal block's dotted name WITHOUT the
  // "@instance" suffix, so every instance context of one authored block shares
  // it ("" = the design tier). Blocks are independent tests: an obligation
  // is discharged under exactly its own scope's
  // assumes plus the always-in-force design-tier ones, never under a sibling
  // block's. See prove_properties' per-scope activation literals.
  std::string scope;
  // kind==assume classification (P1 assume discipline; "" for asserts and under
  // ignore_assumes). Every assume except an unchecked class is a PROOF OBLIGATION,
  // prove-then-use: checked per cycle like a plain assert; only a just-PROVEN
  // cycle's fact constrains later obligations (rule A), and only an inductive
  // survivor constrains the step frame (rule E). REFUTED = a hard error;
  // Undecided = NOT used, disclosed as unproven. Classes:
  //   "input"     — the cond's cone reaches primary inputs (or free blackbox
  //                 outputs) only. Over free inputs such a constraint can
  //                 never be proven unless it is a tautology, so a refute
  //                 earns the "spell it assume_nocheck" hint.
  //   "internal"  — the cond depends on design state / memory: a real claim
  //                 about the design; a refute means the design breaks it.
  //   "unchecked" — assume_nocheck (and the fcore spelling
  //                 assume_nocheck_formal): a free constraint by explicit user
  //                 fiat; never checked, disclosed distinctly.
  //   "check_disabled" — formal.assume_check=false; active and unchecked.
  std::string aclass;
  Verdict verdict = Verdict::Undecided;
  // V3 verdict ladder: a bounded-proven assert that also survives the
  // simultaneous-induction step is PROVEN UNBOUNDED — true at every cycle of
  // every bound (the conjunction of survivors is inductive; the BMC run is its
  // base case), eligible as an unconditional helper everywhere.
  bool unbounded = false;
  int proven_to = -1;            // deepest checked cycle proven (every checked cycle <= it is UNSAT)
  std::string cone_digest;       // structural digest of the property's cone ("" = not measured)
  bool cone_reused = false;      // verdict taken from the per-property cone cache this run
  std::string cone_key;          // per-property cone cache key for a proof to this depth ("" = not cacheable)
  std::string cone_key_any;      // same cone, any depth: stored only for an all-cycles proof
  bool cone_reused_any = false;  // reused from an all-cycles proof
  bool abc_proven = false;       // ABC bmc3 pre-pass: cannot fail within the bound
  bool abc_unbounded = false;    // ABC pre-pass: holds in every cycle (PDR or reused)
  std::string reuse_by;          // "" | hash | twin | equiv | cex | inv | pdr+inv: what settled it
  // The cone cache's footprint key: how many assumes meet the cone (directly or
  // through other assumes) and so enter its key (-1 = no key), whether the reset
  // length enters it (the cone holds state whose value when reset ends depends
  // on it), and, for a goal not solved because another one of this run is the
  // same obligation (same cone, assumes and setup, on other values), that one.
  int fp_assumes = -1;
  bool fp_hold = true;
  std::string twin_of;
  int abc_first_fail = -1;       // ABC bmc3 pre-pass: cannot fail before this cycle
  int refuted_at = -1;           // first cycle with a reachable violation (SAT)
  int undecided_at = -1;         // first cycle where the solver gave up (a limit / no answer);
                                 // later cycles were not attempted for this property
  // WHY an undecided obligation is open, in the shared classifier's vocabulary
  // (undecided_outcome): the solver's own reason at `undecided_at` ("solver
  // gave up at cycle N (hit formal.work_budget ...)"), a strategy that never
  // reached it ("not checked past cycle K: ... wall-killed"), an obligation
  // whose window/past() history is deeper than formal.bound (checked at no
  // cycle), or a contradictory / undecided assume scope that voided its proof.
  // "" only when none of those applies (a bug: REFUTED-unexplained).
  std::string undecided_why;
  // Cumulative cvc5 time spent on THIS obligation's checks (BMC per-cycle checks
  // + its induction-rung candidate checks; cache hits cost ~0). P2 agent-report
  // signal — the report ranks stragglers by it. Serialized by the wire codec.
  long long solve_work = 0;
  // R1 Phase 2 — antecedent (guard) diagnostics. `guarded` = the property was
  // written inside an `if`/`match` arm, so the obligation is `guard implies
  // cond`, not `cond`. `vacuous_guard` = that antecedent is UNSAT over every
  // checked cycle, i.e. the property held only because it was never exercised.
  //
  // The engine Verdict stays Proven (the obligation is genuinely true), but
  // the TOP-LEVEL outcome of such a row is REFUTED-vacuous (prop_outcome; final
  // owner ruling 2026-10-14: a check that checked nothing is a sign of a
  // problem -- a dead branch). Only a PROVEN-unsatisfiable guard sets it: an
  // undecided vacuity query leaves `vacuous_guard` false rather than accusing
  // (the opposite of the conservative direction the per-scope check takes, and
  // deliberately so).
  bool guarded = false;
  bool vacuous_guard = false;
  // Cone of influence: design nodes the property's cond depends on, and how
  // many of those are state. -1 = not measured.
  int cone_nodes = -1;
  int cone_state = -1;
  std::string witness;  // per-cycle input assignment reaching the violation (Refuted)
  // Structured, uncapped input trace for witness reproduction (Refuted only):
  // the same shape the lec engine fills, so `lhd formal verify --workdir` can
  // emit a simfail_<formal-test>.prp testbench + VCD exactly like LEC.
  Witness_trace trace;
};

// Aggregate result of a prove_properties run: Refuted if any assert (or checked
// assume) has a reachable counterexample; else Undecided if anything is
// unresolved (a per-property limit, a contradictory assume set, an encode
// failure, an obligation deeper than formal.bound); else Proven — a BOUNDED
// verdict (no violation within `checked_steps` cycles), or nothing_to_check.
struct Verify_result {
  Verdict verdict = Verdict::Undecided;
  std::string detail;
  bool unsupported = false;  // encoder REFUSED a cell/shape (see Query_result::unsupported)
  // Proven because there was NOTHING to check: no assert/assert_always
  // obligation exists (and no checked assume is refuted or open). REFUTED-vacuous
  // at the top level (nothing to check), never a silent PROVEN-full.
  bool nothing_to_check = false;
  // Refuted while the design holds FREE blackbox outputs (a body-less Sub that
  // nothing flattens): the counterexample may rely on a free box output value.
  // It is still REFUTED-cex (the boxed model is the contract), but a
  // source-level replay (the simfail testbench) cannot drive that output, so a
  // driver must skip the replay and disclose it instead.
  bool cex_free_box = false;
  int checked_steps = 0;  // bound actually run
  int reset_hold = 0;     // after_reset prologue length (incl. pipeline flush)
  // Deepest history any formal block reads (`past(x, n)`). A run whose
  // checked_steps does not exceed it never exercised those properties.
  int max_history = 0;
  bool reset_detected = false;  // a reset prologue actually pinned state[0] (a primary reset input
                                // was found/applied). When false, the BMC starts from FREE flop
                                // state, so a refute may rest on an unreachable initial state — the
                                // compile tier must NOT treat it as reachable-from-reset (no hard error).
  int n_assumes = 0;            // user assumes in force (verdicts are conditional on them)
  // An assume set was PROVEN contradictory (UNSAT), so the proofs it governed
  // were vacuous (REFUTED-vacuous: a check that proves nothing is a problem). With per-scope assume scoping this is a
  // PER-SCOPE property: `vacuous` is the roll-up (true if ANY scope was
  // contradictory) and `vacuous_scopes` names them — "" for the design tier,
  // else the formal block's dotted name. A contradictory BLOCK voids only that
  // block's obligations; a contradictory DESIGN tier voids everything (every
  // scope sits on the design frame). An UNDECIDED consistency check is not a
  // contradiction: it leaves these unset and demotes the proofs it governs with
  // the check's own cause in their undecided_why (a limit stays a TIMEOUT).
  bool vacuous = false;
  std::vector<std::string> vacuous_scopes;
  // Soft-budget accounting (formal.work_budget is a TARGET, not a cap). What was
  // actually spent against it, over how many units, and how many of those ran on
  // the the per-unit min_work floor — the floored ones ARE the overrun, so the two
  // numbers together say whether to raise the target or lower the floor.
  // budget_target_s == 0 means no budget was in force (unbounded / rlimit tier).
  int budget_target_s = 0;
  long long budget_spent_ms = 0;
  int budget_units = 0;    // obligations (verify) actually put to the solver
  int budget_floored = 0;  // of those, how many ran on the floor
  int budget_floor_s = 0;
  std::vector<Prop_result> props;  // one entry per fproperty, walk order
  // STRUCTURED timeout core (formal.spec_mining_work): indices into `props` of the
  // obligations cvc5 named as the toxic subset (the same set res.detail spells
  // in prose). Empty when the diagnosis is off / unavailable / found nothing.
  std::vector<int> budget_core;
  // P3 mining output. Every entry passed the BASE proof (holds at every checked
  // BMC cycle, under the env assumes); `inductive` entries also survived the
  // joint Houdini induction step, so they are GENUINE invariants — safe to
  // paste as formal-block assumes (they re-prove on use; a wrong edit later
  // refutes them instead of corrupting a run). Non-inductive entries appear
  // only under mine=speculative. Candidate sources: solver learned literals
  // over state symbols, and range/equality templates over the registers in the
  // still-Undecided obligations' cones, seeded from a reachable model sample.
  struct Mined_invariant {
    std::string pyrope;             // ready-to-paste block expression ("" = shape not expressible)
    std::string smt2;               // solver-term rendering (debug / non-expressible shapes)
    std::string provenance;         // "learned-literal@cyc N" | "template:range(key)" | ...
    std::vector<std::string> keys;  // state keys mentioned
    std::vector<int> targets;       // indices of still-Undecided props whose cone overlaps
    bool inductive = false;
  };
  std::vector<Mined_invariant> mined;
  long long elapsed_work = -1;

  // cvc5 solve-insight accounting (lhd.stats / --stats) — the verify twin of
  // Query_result::cvc5, with the same TAIL-of-the-wire-codec discipline: the F3
  // verify strategy race FORKS, so a field the serialize_verify /
  // deserialize_verify pair does not carry comes back ALL ZEROS in the parent
  // and the report silently prints a wall of zeros on the default (forking)
  // path while being correct under --workdir. See query.cpp:340-351 (and the
  // repeats at :585-592, :594-597, :606-610) for the four shipped instances of
  // exactly that bug. Add a member here => extend BOTH codec halves.
  Cvc5_stats cvc5;
};

// ── Top-level outcome of a FINAL result (owner rulings 2026-10-14) ──────────
// The mapping a DRIVER applies to the selected top's final result, after every
// escalation it runs (flat retry, inlining, another engine). Never apply it to
// a hierarchy child or an internal sub-attempt: their undecided causes
// (Undecided_cause) are iteration triggers, not verdicts. `engine_forced` is
// true when the options pinned the engine/portfolio (anything but
// engine=auto). See property_types.hpp for the words and exit codes.

// A top PORT name in an unmatched list: no internal prefix. `nxt:`/`mem:` name
// one-sided state, `bbin:`/`bbox:` a collapsed box's obligations; a plain name
// is a primary output that exists on one side only.
[[nodiscard]] inline bool is_port_cut_name(std::string_view name) {
  return !name.starts_with("nxt:") && !name.starts_with("mem:") && !name.starts_with("bbin:") && !name.starts_with("bbox:");
}

[[nodiscard]] inline bool has_one_sided_port(const Query_result& r) {
  return std::any_of(r.unmatched_ref.begin(), r.unmatched_ref.end(), [](const std::string& n) { return is_port_cut_name(n); })
         || std::any_of(r.unmatched_impl.begin(), r.unmatched_impl.end(), [](const std::string& n) { return is_port_cut_name(n); });
}

// A collapsed boundary can survive on just one side after optimization.
// The portfolio stops on this structural mismatch so the driver can
// spend the remaining budget on a miter without speculative boxes.
[[nodiscard]] inline bool has_unmatched_box(const Query_result& r) {
  const auto box = [](const std::string& n) { return n.starts_with("bbin:") || n.starts_with("bbox:"); };
  return r.verdict == Verdict::Undecided
         && (std::any_of(r.unmatched_ref.begin(), r.unmatched_ref.end(), box) || std::any_of(r.unmatched_impl.begin(), r.unmatched_impl.end(), box));
}

// A bmc divergence on a COMMON output whose only unmatched cut points are the
// box points (bbin:/bbox:) of boxes that exist on ONE side -- a tech-mapped
// netlist checked without its cell models, an undefined or trusted cell. Such
// a box's outputs are free, and the boxed model is the contract, so the trace
// is a real counterexample (owner ruling 2026-10-14: "a trace that needs only a
// free blackbox/trusted-box output" is REFUTED-cex). Its one-sided box INPUT
// points have nothing on the other side to compare against; leaving them out
// only removes obligations, so it cannot create the divergence. Box points on
// BOTH sides may be one box whose instances failed to pair (independent free
// outputs for what is one cell): that stays an incomplete correspondence. An
// induction-step witness starts from an arbitrary state and never counts.
[[nodiscard]] inline bool one_sided_box_counterexample(const Query_result& r) {
  if (r.verdict != Verdict::Undecided || r.unsupported || r.nothing_compared || r.witness.empty() || r.engine == "ind") {
    return false;
  }
  if (r.unmatched_ref.empty() == r.unmatched_impl.empty()) {
    return false;  // nothing unmatched (not this case), or unmatched points on both sides
  }
  const auto box = [](const std::string& n) { return n.starts_with("bbin:") || n.starts_with("bbox:"); };
  const auto& one = r.unmatched_ref.empty() ? r.unmatched_impl : r.unmatched_ref;
  return std::all_of(one.begin(), one.end(), box) && r.detail.find("matched portion DIFFERS") != std::string::npos;
}

// The outcome of an equivalence result. A Refuted is a real counterexample; a
// Proven names its strength. An undecided result with a one-sided top output
// is an interface mismatch; an empty miter with no one-sided port (neither
// side exposes anything comparable) is vacuous; every other undecided result
// is classified from its deciding detail (cause_detail, else detail).
// The undecided attempt of a portfolio (or an ind|bmc ladder) whose own cause
// decides the folded outcome (query.cpp); -1 when none is undecided.
[[nodiscard]] int deciding_attempt(const std::vector<const Query_result*>& legs);

[[nodiscard]] inline Outcome query_outcome(const Query_result& r, bool engine_forced) {
  if (r.verdict == Verdict::Refuted) {
    return Outcome::Refuted_cex;
  }
  if (r.verdict == Verdict::Proven) {
    return r.bounded ? Outcome::Proven_bounded : Outcome::Proven_full;
  }
  if (r.tested && !r.unsupported && !r.nothing_compared) {
    return Outcome::Tested_sampled;
  }
  if (has_one_sided_port(r)) {
    return Outcome::Refuted_interface;
  }
  if (one_sided_box_counterexample(r)) {
    return Outcome::Refuted_cex;
  }
  if (r.nothing_compared && !r.unsupported
      && ((r.unmatched_ref.empty() && r.unmatched_impl.empty()) || internal_state_only(r.unmatched_ref, r.unmatched_impl))) {
    return Outcome::Refuted_vacuous;
  }
  return undecided_outcome(r.cause_detail.empty() ? r.detail : r.cause_detail, r.unsupported, engine_forced);
}

// The `n` of outcome_word(): the checked depth of a PROVEN-bounded (design
// cycles after the reset prologue), the vector count of a TESTED-sampled, else -1.
[[nodiscard]] inline int64_t query_outcome_depth(const Query_result& r, Outcome o) {
  if (o == Outcome::Proven_bounded) {
    return r.checked_steps;
  }
  if (o == Outcome::Tested_sampled) {
    return static_cast<int64_t>(r.sampling.vectors);
  }
  return -1;
}

// One verify obligation (an assert, or a checked assume; an unchecked
// assume_nocheck is a constraint, never an obligation: callers skip it). A
// proof whose `if`/`match` guard can never be true checked nothing: vacuous.
[[nodiscard]] inline Outcome prop_outcome(const Prop_result& p, bool engine_forced) {
  if (p.verdict == Verdict::Refuted) {
    return Outcome::Refuted_cex;
  }
  if (p.verdict == Verdict::Proven) {
    return p.vacuous_guard ? Outcome::Refuted_vacuous : p.unbounded ? Outcome::Proven_full : Outcome::Proven_bounded;
  }
  if (!p.undecided_why.empty()) {
    return undecided_outcome(p.undecided_why, false, engine_forced);
  }
  return Outcome::Refuted_unexplained;  // undecided with no recorded reason: a bug to name
}

// Design cycles from reset a bounded-proven obligation covers.
[[nodiscard]] inline int64_t prop_bounded_depth(const Prop_result& p, int reset_hold) {
  return p.proven_to < 0 ? 0 : std::max<int64_t>(0, int64_t{p.proven_to} + 1 - reset_hold);
}

// The outcome of a whole verify run: the rows folded by severity (worse()). An
// assert always counts; a checked assume counts only when it is refuted (an
// unproven assume is unused, not a run-degrader -- the engine's own aggregate
// rule). A run with no assert obligation at all is REFUTED-vacuous; a run whose
// rows all proved but that is still undecided carries a run-level cause in its
// detail (a failed encode or monitor bind, a contradictory scope).
[[nodiscard]] inline Outcome verify_outcome(const Verify_result& v, bool engine_forced) {
  if (v.verdict == Verdict::Refuted) {
    return Outcome::Refuted_cex;
  }
  if (v.verdict == Verdict::Proven && v.nothing_to_check) {
    return Outcome::Refuted_vacuous;
  }
  bool any = false;
  Outcome fold = Outcome::Proven_full;
  for (const auto& p : v.props) {
    if (p.kind == "assume" && (is_unchecked_assume_class(p.aclass) || p.verdict != Verdict::Refuted || is_candidate_message(p.msg))) {
      continue;
    }
    const Outcome o = prop_outcome(p, engine_forced);
    fold = any ? worse(fold, o) : o;
    any = true;
  }
  if (v.verdict == Verdict::Proven) {
    return any ? fold : Outcome::Refuted_vacuous;
  }
  if (v.unsupported) {
    return Outcome::Refuted_unsupported;
  }
  if (any && !is_proven(fold)) {
    return fold;
  }
  if (v.vacuous) {
    // Every open row sits under a CONTRADICTORY assume scope: it proved
    // nothing there and could hide a real counterexample (REFUTED-vacuous).
    return Outcome::Refuted_vacuous;
  }
  return undecided_outcome(v.detail, v.unsupported, engine_forced);
}

// The `n` of outcome_word() for a verify run: the shallowest bounded-proven
// assert's depth (design cycles from reset), else -1.
[[nodiscard]] inline int64_t verify_outcome_depth(const Verify_result& v, Outcome o) {
  if (o != Outcome::Proven_bounded) {
    return -1;
  }
  int64_t n = -1;
  for (const auto& p : v.props) {
    if (p.kind != "assume" && p.verdict == Verdict::Proven && !p.unbounded) {
      const int64_t d = prop_bounded_depth(p, v.reset_hold);
      n = n < 0 ? d : std::min(n, d);
    }
  }
  return n < 0 ? v.checked_steps : n;
}

// A formal-block MONITOR — the block's property statements
// compiled (through the real Pyrope pipeline, so expression semantics never
// diverge) into a tiny comb module whose inputs are the design signals the
// block references. The engine encodes it per cycle with each input bound to
// the design's encoded value for that cycle, and its fproperty obligations
// join the verdict table under the block's dotted name.
struct Monitor {
  hhds::Graph* graph = nullptr;  // the compiled monitor comb (caller owns lifetime)
  std::string block;             // dotted block name + "@instance" (filter/report handle)
  // Assume SCOPE: the block's dotted name with no "@instance" suffix. Every
  // instance context of one authored block shares a scope, so a block that
  // binds to N instances still has ONE assume set (all N in force together —
  // that is one test), while a DIFFERENT block never sees it. Leave empty only
  // for a monitor that should share the design tier's always-in-force assumes.
  std::string scope;
  // One input binding: the monitor's input port name <- a design signal.
  struct Bind {
    enum class Src { input, output, state };
    std::string ident;  // monitor input port
    Src src = Src::state;
    std::string key;  // input/output port name, or the canon flop-state key
    // HISTORY sample: bind to the signal's value `delay` cycles EARLIER
    // (`past(x, delay)`), not this cycle's. 0 = the current cycle, the ordinary
    // case. The monitor itself stays COMBINATIONAL — a flop inside it would be
    // a fresh free symbol per step and silently refute tautologies, which is
    // why the CLI refuses a stateful property. History is resolved by the
    // ENGINE instead: prove_properties keeps each cycle's inputs/outputs/state
    // and indexes the unroll, so the term is the very one asserted at cycle
    // `cyc - delay`. An obligation is SKIPPED for cycles with cyc < delay
    // (there is no such history yet) rather than binding a free symbol, which
    // would manufacture counterexamples out of unconstrained history.
    int delay = 0;
  };
  std::vector<Bind> binds;
  // Generated-source line -> original "file:line" (fproperty locs point into
  // the generated monitor file; the report shows the user's formal block).
  absl::flat_hash_map<int, std::string> line2loc;
  // Generated-source lines holding an `assume_nocheck` (or the fcore spelling
  // `assume_nocheck_formal`) statement (the CLI rewrote the callee to `assume`
  // so the monitor compiles): the engine classifies these props "unchecked" —
  // a free constraint by user fiat, never a proof obligation, disclosed
  // distinctly. Every other `assume` is a proof obligation (prove-then-use).
  absl::flat_hash_set<int> nocheck_lines;
};

// Prove the fproperty obligations of ONE design (plus any formal-block
// monitors) by BMC from reset: unroll cycle by cycle (same reset phases /
// prologue rules as prove_equal's bmc engine), check each obligation per cycle
// as a retractable checkSatAssuming, and re-assert every proven obligation as
// a fact ("frontier assume") so later cycles solve in the pruned space. Honors
// Lec_options bound / timeout / phase / reset_cycles / reset / witness; engine
// must be "bmc" (the only property engine). `sub_lib` resolves Sub instances
// exactly as in prove_equal.
Verify_result prove_properties(hhds::Graph* design, const Lec_options& opts = {}, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib = nullptr,
                               const std::vector<Monitor>* monitors = nullptr);

}  // namespace livehd::lec
