// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "cvc5/cvc5.h"
#include "work_clock.hpp"

namespace livehd::lec {

// Effort presets select immediate sampling or proof-only solving. Each preset is a
// WORK count, not a wall-clock budget: how many input vectors were checked
// against the equivalence miter without a mismatch. formal.work_budget is only
// the total backstop. `verify` is the uncapped proof.
enum class Effort { Legacy, Quick, Test, Long, Verify };
Effort parse_effort(std::string_view name);  // "" and "proof" -> Legacy
// The `lhd lec` default preset. An UNSET formal.effort that meets options the
// sampled presets cannot serve (non-cvc5 solver, a proof-only engine, cross
// checking, a phase other than after_reset) falls back to Legacy instead.
inline constexpr std::string_view kDefaultLecEffort = "test";
std::string_view effort_name(Effort effort);
bool is_sampled(Effort effort);  // quick-check | test | long-check
// Input vectors (one per cycle of a sampled trace) a preset must check.
uint64_t effort_vectors(Effort effort);
// The highest sampled preset whose vector count `vectors` satisfies (Legacy
// when not even quick-check's).
Effort effort_reached(uint64_t vectors);
// Kept separate from Verdict: a sampled test must never discharge a proof
// obligation, enter the theorem cache, or become a hierarchical premise.
struct Sample_report {
  Effort requested = Effort::Legacy;
  Effort reached = Effort::Legacy;
  uint64_t vectors = 0;  // per-cycle input vectors checked with no mismatch
  uint64_t traces = 0;   // sampled traces with no mismatch
  uint64_t partial = 0;  // of those, traces where the solver searched free inputs
  uint64_t queries = 0;
  uint64_t unknown = 0;  // queries that hit the per-query cap (not counted)
  uint64_t watched = 0;  // name-paired register x cycle points watched for leads
  uint64_t leads = 0;    // paired-register divergences followed up toward an output
  uint64_t solve_us = 0;
  bool ran() const { return requested != Effort::Legacy; }
  bool passed() const { return reached != Effort::Legacy; }
};

// Random-restricted BMC. Each step pins a pseudo-random subset of the free
// primary-input symbols (every cycle of the unrolling) to random constants
// and asks whether the miter's `bad` can hold:
//   no      the trace(s) admitted by those pins never mismatch -> counted;
//   yes     a mismatch: the caller's solver re-derives it with every free
//           symbol pinned and the push is left live, so the caller extracts
//           the ordinary witness from that model;
//   unknown the per-query cap hit -> not counted.
// A FULLY pinned step pins every other free symbol too (power-on state, free
// memory contents, fresh X values) and is SIMULATED: term_sim.hpp evaluates
// the unrolled miter natively, one linear pass per trace, no SMT query.
// A PARTIALLY pinned step lets a solver search the free inputs, which is what
// finds a bug a random vector essentially never hits (one opcode among 2^32);
// it solves only the symbolic cone left after constant-folding the pinned
// values (Term_sim::reduce), never the whole unrolling.
// When the miter is outside the simulator's fragment the steps fall back to
// solver queries on the caller's solver (run_solver).
class Fresh_solver;
class Input_sampler {
public:
  explicit Input_sampler(cvc5::TermManager& tm) : tm_(tm) {}
  // A free primary-input term of `cycle`; its free BV symbols are collected
  // (a minted input may be a free core under a zero/sign extension). `port`
  // names the input port: the symbols of one port over all cycles share the
  // constants the design compares their fields against (see run()).
  void add_input(const cvc5::Term& term, int cycle = 0, std::string_view port = {});
  // A free value the implementation takes on its own in `cycle` (its undefined
  // bits, formal.lec.impl_x=free). Every trace draws one, and a search frees it
  // with the inputs of its cycle, but it is no input vector: it is not counted
  // and never named as an input.
  void add_free(const cvc5::Term& term, int cycle) { free_values_.push_back({cycle, term}); }
  // DISTINCT(ref, impl) of a name-paired register's next state at `cycle`.
  // A reachable divergence is a LEAD, never a verdict: the sampler pins that
  // trace's inputs up to the divergence and asks for an OUTPUT mismatch in the
  // remaining cycles; only that is reported. It finds bugs whose effect needs
  // several cycles to reach an output (dino's ADDW-only ALU mutation) far
  // sooner than an output-only search.
  void add_state_diff(const std::string& key, int cycle, const cvc5::Term& diff);
  // One output compare of `bad` (DISTINCT(ref, impl), ref-X masked) at
  // `cycle`. With them the searches are WINDOWED: free inputs of a cycle or
  // two, divergences looked for within `horizon` cycles after (set_horizon),
  // so a search solves a few cycles of logic instead of the whole unrolling.
  void add_output_diff(int cycle, const cvc5::Term& diff) { out_diffs_.push_back({cycle, diff}); }
  void set_horizon(int cycles) { horizon_ = cycles; }
  void set_cycles(uint64_t cycles) { cycles_ = cycles; }
  // Work allowance (livehd::work_clock time point) of the search queries the
  // sampler issues on its own solvers (the caller's `check` caps its own
  // queries); unset = none.
  void set_deadline(livehd::work_clock::time_point deadline) { deadline_ = deadline; }
  // Input vectors to check in place of the preset's own count; 0 = the preset's.
  void set_target(uint64_t vectors) { target_ = vectors; }
  // Only simulate random traces: no search, no lead confirmation, and no solver
  // steps for a miter outside the simulator's fragment (Outcome::unmodeled). For
  // the short windows of a refutation run, which grow anyway (Lec_options::_refute_only).
  void set_simulate_only(bool on) { simulate_only_ = on; }
  size_t input_count() const { return inputs_.size(); }

  struct Outcome {
    Sample_report report;
    std::string reason;
    std::string note;     // how the steps ran (simulated traces, search queries), for the detail
    cvc5::Result result;  // SAT only for a mismatch; its model stays live
    bool mismatch = false;
    bool unmodeled = false;  // a simulate-only run of a miter the simulator cannot evaluate: nothing was sampled
  };
  // check runs one whole checkSat with an extra per-query work cap in
  // work_clock ticks (0 = none; cvc5 rlimit-per) under the caller's
  // accounting; expired reports the caller's TOTAL formal.work_budget as spent.
  using Check = std::function<cvc5::Result(long long cap_ms)>;
  template <class Solver>
  Outcome run(Solver& solver, const cvc5::Term& bad, Effort effort, const Check& check = {}, const std::function<bool()>& expired = {});

private:
  template <class Solver>
  Outcome run_solver(Solver& solver, const cvc5::Term& bad, Effort effort, const Check& check, const std::function<bool()>& expired);

  struct State_diff {
    std::string key;
    int cycle;
    cvc5::Term diff;
  };
  struct Out_diff {
    int cycle;
    cvc5::Term diff;
  };
  struct Free_value {
    int cycle;
    cvc5::Term term;
  };
  cvc5::TermManager& tm_;
  std::vector<cvc5::Term> inputs_;
  std::vector<int> input_cycles_;
  std::vector<int> input_ports_;  // per input: its port id (one per name; unnamed inputs get their own)
  std::map<std::string, int> port_ids_;
  std::set<uint64_t> input_ids_;
  std::vector<State_diff> state_diffs_;
  std::vector<Out_diff> out_diffs_;
  std::vector<Free_value> free_values_;
  int horizon_ = 4;
  uint64_t cycles_ = 1;
  uint64_t target_ = 0;
  bool simulate_only_ = false;
  std::mt19937_64 rng_{0x6c68645f74657374ULL};  // fixed seed: reproducible samples; a second run() draws new traces
  livehd::work_clock::time_point deadline_{};
};

}  // namespace livehd::lec
