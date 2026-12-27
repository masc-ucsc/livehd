// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "effort.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <memory>
#include <stdexcept>
#include <type_traits>

#include "absl/container/flat_hash_set.h"
#include "debug_env.hpp"
#include "diag.hpp"
#include "fresh_solver.hpp"
#include "solver_profile.hpp"
#include "term_sim.hpp"

namespace livehd::lec {

Effort parse_effort(std::string_view name) {
  if (name.empty()) {
    return Effort::Legacy;
  }
  if (name == "quick-check") {
    return Effort::Quick;
  }
  if (name == "test") {
    return Effort::Test;
  }
  if (name == "long-check") {
    return Effort::Long;
  }
  if (name == "verify") {
    return Effort::Verify;
  }
  if (name == "proof") {
    return Effort::Legacy;  // the pre-preset proof-only defaults (timeout=120)
  }
  throw std::invalid_argument("formal.effort expects quick-check|test|long-check|verify|proof");
}

std::string_view effort_name(Effort effort) {
  switch (effort) {
    case Effort::Quick : return "quick-check";
    case Effort::Test  : return "test";
    case Effort::Long  : return "long-check";
    case Effort::Verify: return "verify";
    case Effort::Legacy: return "";
  }
  return "";
}

bool is_sampled(Effort effort) { return effort == Effort::Quick || effort == Effort::Test || effort == Effort::Long; }

uint64_t effort_vectors(Effort effort) {
  switch (effort) {
    case Effort::Quick: return 256;
    case Effort::Test : return 2048;
    case Effort::Long : return 16384;
    default           : return 0;
  }
}

Effort effort_reached(uint64_t vectors) {
  for (auto effort : {Effort::Long, Effort::Test, Effort::Quick}) {
    if (vectors >= effort_vectors(effort)) {
      return effort;
    }
  }
  return Effort::Legacy;
}

void Input_sampler::add_input(const cvc5::Term& term, int cycle, std::string_view port) {
  int port_id = -1;
  if (!port.empty()) {
    port_id = port_ids_.try_emplace(std::string(port), static_cast<int>(port_ids_.size())).first->second;
  }
  std::vector<cvc5::Term> stack{term};
  while (!stack.empty()) {
    auto t = stack.back();
    stack.pop_back();
    if (t.isNull()) {
      continue;
    }
    if (t.getKind() == cvc5::Kind::CONSTANT) {
      if (t.getSort().isBitVector() && input_ids_.insert(t.getId()).second) {
        inputs_.push_back(t);
        input_cycles_.push_back(cycle);
        input_ports_.push_back(port_id);
      }
      continue;
    }
    for (size_t i = 0; i < t.getNumChildren(); ++i) {
      stack.push_back(t[i]);
    }
  }
}

void Input_sampler::add_state_diff(const std::string& key, int cycle, const cvc5::Term& diff) {
  if (!diff.isNull()) {
    state_diffs_.push_back({key, cycle, diff});
  }
}

namespace {
// The first local divergence is useful even when following it to an
// output exhausts the budget. Emit just its input prefix, before the
// confirmation search. Power-on state and free arrays can still vary.
template <class Value>
void local_seed(const Sample_report& report, int first, const std::vector<std::string>& keys, const std::vector<cvc5::Term>& inputs,
                const std::vector<int>& cycles, Value value) {
  if (report.leads != 1 || keys.empty() || !diag::enabled("pass.lec", "lec-local-seed")) {
    return;
  }
  std::string prefix;
  for (size_t i = 0; i < inputs.size(); ++i) {
    if (cycles[i] <= first) {
      if (auto v = value(i); !v.isNull()) {
        prefix += std::format(" [{}]{}={}", cycles[i], inputs[i].toString(), v.toString());
      }
    }
  }
  diag::info("pass.lec", "lec-local-seed", "progress")
      .msg("unconfirmed register divergence cycle={} key={} count={} inputs:{}", first, keys.front(), keys.size(), prefix)
      .emit();
}

// The random draws of one free symbol in one trace (splitmix64). They depend on
// the trace and the symbol's NAME: the order in which the symbols are collected
// follows hash maps, which differs from run to run and with lhd.jobs.
class Draw {
public:
  Draw(uint64_t trace, uint64_t name) : state_(trace ^ name) {}
  uint64_t operator()() {
    uint64_t z = state_ += 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }

private:
  uint64_t state_;
};
uint64_t name_hash(const cvc5::Term& symbol) {  // FNV-1a
  uint64_t h = 0xcbf29ce484222325ULL;
  for (const char ch : symbol.toString()) {
    h = (h ^ static_cast<uint8_t>(ch)) * 0x100000001b3ULL;
  }
  return h;
}

// STATS: wall microseconds (reported, never deciding).
using Clock = std::chrono::steady_clock;
uint64_t micros(Clock::time_point start) { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count()); }
// DECISIONS: counted work since `start` (livehd::work_clock), in work
// microseconds (1/1000 of a tick), so the existing thresholds keep their scale.
using Work = livehd::work_clock;
uint64_t work_us(Work::time_point start) { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Work::now() - start).count()); }
}  // namespace

template <class Solver>
Input_sampler::Outcome Input_sampler::run_solver(Solver& solver, const cvc5::Term& bad, Effort effort, const Check& check,
                                                 const std::function<bool()>& expired) {
  Outcome out;
  auto& report = out.report;
  report.requested = effort;
  const uint64_t target = target_ != 0 ? target_ : effort_vectors(effort);
  // Pin-probability schedule (percent of input symbols fixed), cycled per
  // query. 100 = simulation of random traces; lower = the solver searches the
  // free symbols for ANY mismatching assignment, i.e. many traces at once.
  constexpr int kSchedule[] = {100, 90, 100, 75, 100, 50};
  // A fully pinned query costs about one propagation pass (~55 ms on dino
  // PipelinedDualIssueCPU, mostly per-checkSat overhead). Do NOT batch traces
  // as a disjunction of cubes: cvc5 then case-splits instead of propagating
  // (8 cubes: >4 s per query on dino).
  // Partial queries are bimodal: either propagation-cheap or a real search.
  // Give up on the expensive ones quickly; a stuck one says nothing.
  constexpr long long kFullCapMs = 4000;
  constexpr long long kPartialCapMs = 250;
  // Consecutive capped queries before giving up (the design does not admit
  // cheap traces at this depth; whatever was counted still stands).
  constexpr uint64_t kUnknownStreak = 32;

  // One random cube over the inputs: pin_pct percent of the symbols pinned.
  auto cube = [&](int pin_pct, uint64_t& free_symbols) {
    std::vector<cvc5::Term> pins;
    pins.reserve(inputs_.size());
    const auto trace = rng_();
    for (const auto& input : inputs_) {
      Draw rng(trace, name_hash(input));
      if (pin_pct < 100 && static_cast<int>(rng() % 100) >= pin_pct) {
        ++free_symbols;
        continue;
      }
      // Biased draws: all-zero / all-one words exercise enables and wide
      // compares that uniform bits almost never hit.
      const auto width = input.getSort().getBitVectorSize();
      const auto mode = rng() % 8;
      std::string bits(width, '0');
      for (uint32_t i = 0; i < width; ++i) {
        bits[i] = mode == 0 ? '0' : mode == 1 ? '1' : ((rng() & 1) ? '1' : '0');
      }
      pins.push_back(tm_.mkTerm(cvc5::Kind::EQUAL, {input, tm_.mkBitVector(width, bits, 2)}));
    }
    return pins.empty() ? tm_.mkTrue() : pins.size() == 1 ? pins.front() : tm_.mkTerm(cvc5::Kind::AND, pins);
  };
  // Paired-register leads: OR over the registers not yet excluded.
  std::set<std::pair<std::string, int>> excluded;  // diverged there without reaching an output
  auto state_any = [&]() {
    std::vector<cvc5::Term> terms;
    for (const auto& d : state_diffs_) {
      if (!excluded.contains({d.key, d.cycle})) {
        terms.push_back(d.diff);
      }
    }
    return terms.empty() ? cvc5::Term{} : terms.size() == 1 ? terms.front() : tm_.mkTerm(cvc5::Kind::OR, terms);
  };
  auto watch = state_any();
  report.watched = state_diffs_.size();
  constexpr long long kConfirmCapMs = 2000;

  uint64_t streak = 0;
  for (uint64_t q = 0; report.vectors < target; ++q) {
    if (expired && expired()) {
      out.reason = "work_budget exhausted";
      break;
    }
    const int pin_pct = kSchedule[q % std::size(kSchedule)];
    uint64_t free_symbols = 0;
    const auto miter = watch.isNull() ? bad : tm_.mkTerm(cvc5::Kind::OR, {bad, watch});
    const auto goal = tm_.mkTerm(cvc5::Kind::AND, {miter, cube(pin_pct, free_symbols)});
    const auto start = Clock::now();
    solver.push();
    solver.assertFormula(goal);
    // The first query pays for bit-blasting: only the total timeout caps it.
    const auto result = check ? check(q == 0 ? 0 : free_symbols ? kPartialCapMs : kFullCapMs) : solver.checkSat();
    ++report.queries;
    if (result.isSat() && solver.getValue(bad).getBooleanValue()) {
      report.solve_us += micros(start);
      out.mismatch = true;
      out.result = result;  // push and model stay live for the witness
      return out;
    }
    if (result.isSat()) {
      // A paired register diverged on a reachable trace whose outputs still
      // agree. Find the first diverging cycle and its registers, then pin
      // that trace's inputs up to that cycle and search the remaining cycles
      // for an OUTPUT mismatch.
      ++report.leads;
      int first = INT32_MAX;
      std::vector<std::string> keys;
      for (const auto& d : state_diffs_) {
        if (!excluded.contains({d.key, d.cycle}) && d.cycle <= first && solver.getValue(d.diff).getBooleanValue()) {
          if (d.cycle < first) {
            keys.clear();
          }
          first = d.cycle;
          keys.push_back(d.key);
        }
      }
      std::vector<cvc5::Term> prefix;
      for (size_t i = 0; i < inputs_.size(); ++i) {
        if (input_cycles_[i] <= first) {
          prefix.push_back(tm_.mkTerm(cvc5::Kind::EQUAL, {inputs_[i], solver.getValue(inputs_[i])}));
        }
      }
      local_seed(report, first, keys, inputs_, input_cycles_, [&](size_t i) { return solver.getValue(inputs_[i]); });
      solver.pop();
      if (expired && expired()) {
        report.solve_us += micros(start);
        out.reason = "work_budget exhausted";
        break;
      }
      prefix.push_back(bad);
      solver.push();
      solver.assertFormula(prefix.size() == 1 ? prefix.front() : tm_.mkTerm(cvc5::Kind::AND, prefix));
      const auto confirm = check ? check(kConfirmCapMs) : solver.checkSat();
      ++report.queries;
      if (confirm.isSat()) {
        report.solve_us += micros(start);
        out.mismatch = true;
        out.result = confirm;
        return out;
      }
      solver.pop();
      report.solve_us += micros(start);
      // Not observable at an output within the bound from that trace (or the
      // confirm capped out): stop chasing these registers.
      for (const auto& k : keys) {
        excluded.insert({k, first});
      }
      watch = state_any();
      continue;
    }
    solver.pop();
    report.solve_us += micros(start);
    if (result.isUnsat()) {
      streak = 0;
      ++report.traces;
      // A partially pinned UNSAT covers every assignment of its free symbols;
      // count it as one trace per free symbol plus the pinned one (a floor,
      // not 2^bits).
      report.partial += free_symbols ? 1 : 0;
      report.vectors += cycles_ * (1 + free_symbols);
    } else {
      ++report.unknown;
      if (++streak >= kUnknownStreak) {
        out.reason = "sampling queries kept hitting their per-query cap";
        break;
      }
    }
  }
  report.reached = effort_reached(report.vectors);
  if (out.reason.empty() && !report.passed()) {
    out.reason = "too few input vectors checked";
  }
  return out;
}

namespace {
std::vector<cvc5::Term> base_assertions(cvc5::Solver& solver) { return solver.getAssertions(); }
std::vector<cvc5::Term> base_assertions(Fresh_solver& solver) { return solver.assertions(); }

// One simulated trace as a model of the unrolling: a term's value is the term with every symbol replaced by the
// trace's value, rewritten by cvc5.
class Trace_model {
public:
  Trace_model(cvc5::TermManager& tm, Term_sim::Substitution sub) : tm_(tm), simp_(tm), sub_(std::move(sub)), reads_(tm) {
    for (size_t i = 0; i < sub_.read_from.size(); ++i) {
      const auto& read = sub_.read_from[i];
      reads_.add(read, sub_.read_to[i]);
      free_reads_[read[0].getId()].emplace_back(read[1], sub_.read_to[i]);
    }
  }
  // Does `t` rewrite to true whatever the symbols the trace does not pin are?
  bool holds(const cvc5::Term& t) {
    const auto v = rewrite(t);
    return v.isBooleanValue() && v.getBooleanValue();
  }
  cvc5::Term value(const cvc5::Term& t) {
    const auto v = rewrite(t);
    if (is_value(v)) {
      return v;
    }
    // Symbols the mismatch does not depend on: any value completes the model, 0 here.
    std::vector<cvc5::Term> from, to, todo{v};
    absl::flat_hash_set<uint64_t> seen;
    while (!todo.empty()) {
      const auto n = todo.back();
      todo.pop_back();
      if (!seen.insert(n.getId()).second) {
        continue;
      }
      if (n.getKind() == cvc5::Kind::CONSTANT) {
        from.push_back(n);
        to.push_back(zero(n));
      }
      for (size_t k = 0; k < n.getNumChildren(); ++k) {
        todo.push_back(n[k]);
      }
    }
    return simp_.simplify(substitute_all(tm_, v, from, to));
  }

private:
  static bool is_value(const cvc5::Term& t) { return t.isBitVectorValue() || t.isBooleanValue(); }
  cvc5::Term rewrite(const cvc5::Term& t) {
    auto v = simp_.simplify(sub_.pins.apply(t));
    if (!is_value(v) && !sub_.read_from.empty()) {
      v = simp_.simplify(reads_.apply(v));
    }
    return v;
  }
  cvc5::Term zero(const cvc5::Term& symbol) {
    const auto sort = symbol.getSort();
    if (!sort.isArray()) {
      return sort.isBoolean() ? tm_.mkFalse() : tm_.mkBitVector(sort.getBitVectorSize(), 0);
    }
    auto a = tm_.mkConstArray(sort, tm_.mkBitVector(sort.getArrayElementSort().getBitVectorSize(), 0));
    if (const auto it = free_reads_.find(symbol.getId()); it != free_reads_.end()) {
      for (const auto& [index, element] : it->second) {
        a = tm_.mkTerm(cvc5::Kind::STORE, {a, index, element});  // the entries the trace did read
      }
    }
    return a;
  }

  cvc5::TermManager& tm_;
  cvc5::Solver simp_;
  Term_sim::Substitution sub_;
  Term_substitution reads_;
  absl::flat_hash_map<uint64_t, std::vector<std::pair<cvc5::Term, cvc5::Term>>> free_reads_;  // free memory's id -> (index, entry)
};
}  // namespace

// The simulated sampler (see effort.hpp). Same counting and lead policy as
// run_solver, but every step first SIMULATES one fully pinned trace (one
// Term_sim evaluation), and the search steps solve only a reduced cone on a
// private solver:
//   * with per-cycle output compares (add_output_diff), a search frees the
//     inputs of a short WINDOW of cycles and asks for an output or paired-
//     register divergence within a HORIZON after it -- a few cycles of logic,
//     not the whole unrolling, so its cost stays near the per-query cap;
//   * without them, it frees a random subset of all inputs (run_solver's
//     partial pinning) over the constant-folded miter.
// The caller's solver is used for exactly one thing: turning a mismatch --
// every free symbol pinned -- into the live model its witness path reads.
// That keeps the cost of sampling independent of how expensive a whole-
// unrolling solve is (a fresh non-incremental solver per query re-bit-blasted
// all 26 cycles of dino every time: ~19 s per step).
template <class Solver>
Input_sampler::Outcome Input_sampler::run(Solver& solver, const cvc5::Term& bad, Effort effort, const Check& check, const std::function<bool()>& expired) {
  const auto build_work = Work::now();
  Term_sim sim(tm_);
  const auto base = base_assertions(solver);
  std::vector<cvc5::Term> roots{bad};
  roots.reserve(1 + state_diffs_.size() + out_diffs_.size() + base.size());
  for (const auto& d : state_diffs_) {
    roots.push_back(d.diff);
  }
  for (const auto& d : out_diffs_) {
    roots.push_back(d.diff);
  }
  // A mismatch witness must satisfy the whole base, including state that no output reads. Evaluate its
  // definitions too: otherwise substitution cannot confirm that base, and replay re-solves the entire
  // unrolling instead of checking the fully pinned trace. Append after the observed roots to retain their ids.
  for (const auto& a : base) {
    if (a.getKind() == cvc5::Kind::EQUAL && a.getNumChildren() == 2 && a[0].getKind() == cvc5::Kind::CONSTANT) {
      roots.push_back(a[0]);
    }
  }
  std::string why;
  if (!sim.build(base, roots, why)) {
    if (simulate_only_) {
      Outcome out;
      out.unmodeled = true;
      out.report.requested = effort;
      out.reason = out.note = "not simulated: " + why;
      return out;
    }
    auto out = run_solver(solver, bad, effort, check, expired);
    out.note = "solver-only sampling: " + why;
    return out;
  }
  // Simulation and cone reduction are WORK the deterministic budget counts
  // (livehd::work_clock, 250 units per ~ms of cvc5): one unit per 32 term
  // nodes evaluated (~10 ns each), one per 4 terms a reduction rebuilds
  // (~1 us each), so the sampling loop and its search-share heuristic stop at
  // the same step on any machine and load. The search share is tuned to that
  // high price of a trace; a run without searches pays the measured one.
  const int64_t nodes_per_unit = simulate_only_ ? 256 : 32;
  livehd::work_clock::charge(1 + static_cast<int64_t>(sim.nodes()) / 4);  // the build
  // The build's counted work (work ticks), for the note: deterministic, unlike its wall time.
  const uint64_t build_ticks = work_us(build_work) / 1000;
  const auto sim_eval = [&](bool record = false) {
    livehd::work_clock::charge(1 + static_cast<int64_t>(sim.nodes()) / nodes_per_unit);
    return sim.eval(record);
  };
  const auto sim_reduce = [&](const std::vector<bool>& symbolic, const std::vector<size_t>& ids) {
    auto red = sim.reduce(symbolic, ids);
    livehd::work_clock::charge(1 + static_cast<int64_t>(red.terms) / 4);
    return red;
  };
  const size_t state_root = 1;                      // roots [1, 1+S): paired-register diffs
  const size_t out_root = 1 + state_diffs_.size();  // roots [1+S, 1+S+O): per-cycle output diffs
  const bool windowed = !out_diffs_.empty();

  Outcome out;
  auto& report = out.report;
  report.requested = effort;
  report.watched = state_diffs_.size();
  const uint64_t target = target_ != 0 ? target_ : effort_vectors(effort);
  // Partial pin rates of the unwindowed search, cycled per search.
  constexpr int kSchedule[] = {90, 75, 50};
  constexpr long long kSearchCapMs = 250;
  constexpr long long kConfirmCapMs = 2000;
  constexpr uint64_t kUnknownStreak = 32;                                            // capped searches in a row: stop searching, keep simulating
  constexpr uint64_t kRejectStreak = 256;                                            // steps in a row no assumption admits: stop
  constexpr size_t kMaxSearchTerms = 25000;                                          // a reduced cone this large is not a cheap search: narrow or skip it
  const bool trace_steps = livehd::debug::env<"LHD_LEC_SAMPLE_TRACE">() != nullptr;  // debug: one stderr line per search

  const auto& leaves = sim.leaves();
  std::vector<int> leaf_cycle(leaves.size(), -1);  // an input's or free implementation value's cycle; -1 for every other free symbol
  std::vector<int> input_leaf(inputs_.size(), -1);
  int last_cycle = 0;
  for (size_t k = 0; k < inputs_.size(); ++k) {
    input_leaf[k] = sim.leaf_index(inputs_[k]);
    if (input_leaf[k] >= 0) {
      leaf_cycle[static_cast<size_t>(input_leaf[k])] = input_cycles_[k];
    }
    last_cycle = std::max(last_cycle, input_cycles_[k]);
  }
  for (const auto& f : free_values_) {
    if (const int i = sim.leaf_index(f.term); i >= 0) {
      leaf_cycle[static_cast<size_t>(i)] = f.cycle;
    }
  }
  int first_checked = INT32_MAX;
  for (const auto& d : out_diffs_) {
    first_checked = std::min(first_checked, d.cycle);
    last_cycle = std::max(last_cycle, d.cycle);
  }
  // Decoded input fields (Term_sim::fields): an opcode the design compares
  // against is drawn from those constants instead of uniformly, so a random
  // instruction word is a real instruction (dino's ADDIW: 1/1024 per slot
  // uniformly, ~1/80 from the dictionary).
  std::vector<int> leaf_port(leaves.size(), -1);
  for (size_t k = 0; k < inputs_.size(); ++k) {
    if (input_leaf[k] >= 0) {
      leaf_port[static_cast<size_t>(input_leaf[k])] = input_ports_[k] >= 0 ? input_ports_[k] : (1 << 20) + static_cast<int>(k);
    }
  }
  const auto fields = sim.fields(leaf_port);
  std::map<int, std::vector<const Term_sim::Field*>> port_fields;
  for (const auto& f : fields) {
    port_fields[f.port].push_back(&f);
    if (trace_steps) {
      std::string vs;
      for (const auto v : f.values) {
        vs += std::format(" {:x}", v);
      }
      std::fprintf(stderr, "[LEC_SAMPLE] field port %d bits [%u,+%u):%s\n", f.port, f.lo, f.width, vs.c_str());
    }
  }
  // Every free symbol gets a value: inputs (biased draws, as run_solver's
  // cube, then decoded fields), power-on state, X values, and a content seed
  // per free memory. Three traces in four draw the decoded fields (each with
  // probability 7/8): measured on dino's ADDIW mutation, one in ~25 such
  // traces exposes it, against one in ~250 at half that rate and none in
  // 1024 uniform traces; the fourth stays uniform for whatever the
  // dictionary misses.
  std::vector<uint64_t> leaf_name(leaves.size());
  for (size_t i = 0; i < leaves.size(); ++i) {
    leaf_name[i] = name_hash(leaves[i].term);
  }
  auto randomize = [&]() {
    const auto trace = rng_();
    const bool decoded_trace = !port_fields.empty() && trace % 4 != 0;
    for (size_t i = 0; i < leaves.size(); ++i) {
      Draw rng(trace, leaf_name[i]);
      if (leaves[i].is_array) {
        sim.set_array_seed(i, rng());
        continue;
      }
      const auto mode = rng() % 8;
      uint64_t* w = sim.leaf_words(i);
      for (uint32_t k = 0; k < sim.leaf_nwords(i); ++k) {
        w[k] = mode == 0 ? 0 : mode == 1 ? ~uint64_t{0} : rng();
      }
      const auto pf = port_fields.find(leaf_port[i]);
      if (pf == port_fields.end() || !decoded_trace) {
        continue;
      }
      for (const auto* f : pf->second) {
        if (rng() % 8 == 0) {
          continue;
        }
        const uint64_t v = f->values[rng() % f->values.size()];
        for (uint32_t b = 0; b < f->width; ++b) {
          const uint32_t pos = f->lo + b;
          if (pos >= leaves[i].width) {
            break;
          }
          const uint64_t m = uint64_t{1} << (pos & 63);
          w[pos >> 6] = ((v >> b) & 1) != 0 ? (w[pos >> 6] | m) : (w[pos >> 6] & ~m);
        }
      }
    }
  };
  // Work ticks left of the shared allowance (livehd::work_clock).
  auto left_ms = [&]() -> long long {
    if (deadline_ == Work::time_point{}) {
      return LLONG_MAX;
    }
    return (deadline_ - Work::now()).count();
  };
  auto budget_spent = [&]() { return (expired && expired()) || left_ms() <= 0; };
  // One search on a private solver over the reduced formula only.
  auto solve = [&](const Term_sim::Reduced& red, const cvc5::Term& goal, long long cap_ms, std::unique_ptr<cvc5::Solver>& s) -> cvc5::Result {
    const auto t0 = Clock::now();
    s = std::make_unique<cvc5::Solver>(tm_);
    s->setLogic(red.has_arrays ? "QF_ABV" : "QF_BV");
    Solver_query_ctx ctx;
    ctx.has_mem = red.has_arrays;
    ctx.witness = true;
    ctx.work_ticks = std::max<long long>(1, std::min(cap_ms, left_ms()));
    configure_solver(*s, solver_profile("internal"), ctx);
    Solver_work_meter meter(*s);
    for (const auto& a : red.assertions) {
      s->assertFormula(a);
    }
    if (!goal.isNull()) {
      s->assertFormula(goal);
    }
    const auto r = s->checkSat();
    ++report.queries;
    report.solve_us += micros(t0);
    if (trace_steps) {
      std::fprintf(stderr, "[LEC_SAMPLE] search: %zu rebuilt term(s), %zu assertion(s), cap %lldms -> %s in %llums\n", red.terms, red.assertions.size(), cap_ms,
                   r.isSat()     ? "sat"
                   : r.isUnsat() ? "unsat"
                                 : "unknown",
                   static_cast<unsigned long long>(micros(t0) / 1000));
    }
    return r;
  };
  // A mismatch becomes the model the caller's witness path reads. cvc5 first
  // CONFIRMS the simulated trace -- every base assertion and `bad`, with the
  // trace substituted, must rewrite to true -- and the trace itself is then the
  // model: a full re-check would re-preprocess the whole unrolling (dino:
  // 13.6 s, 9M rewrite steps, no search). When the rewrite does not settle it,
  // the caller's solver re-derives the mismatch with every free symbol pinned,
  // and on SAT the push stays live for the witness.
  uint64_t replay_failed = 0;
  auto replay = [&](std::vector<cvc5::Term> pins) {
    const auto t0 = Clock::now();
    cvc5::Result r;
    bool rewritten = false;
    solver.push();
    if constexpr (std::is_same_v<Solver, Fresh_solver>) {
      livehd::work_clock::charge(1 + static_cast<int64_t>(sim.nodes()));  // one rewrite of the unrolling (~4 us per node)
      auto model = std::make_shared<Trace_model>(tm_, sim.substitution());
      rewritten = model->holds(bad) && std::all_of(base.begin(), base.end(), [&](const cvc5::Term& a) { return model->holds(a); });
      if (rewritten) {
        solver.adopt_model([model](const cvc5::Term& t) { return model->value(t); });
        r = cvc5::Solver(tm_).checkSat();  // no assertion: just the SAT answer
      }
    }
    if (!rewritten) {
      pins.push_back(bad);
      solver.assertFormula(pins.size() == 1 ? pins.front() : tm_.mkTerm(cvc5::Kind::AND, pins));
      r = check ? check(0) : solver.checkSat();
      ++report.queries;
    }
    report.solve_us += micros(t0);
    if (trace_steps) {
      std::fprintf(stderr, "[LEC_SAMPLE] replay of %zu pin(s) over %zu node(s)%s: %s in %llums\n", pins.size(), sim.nodes(),
                   rewritten ? " (confirmed by rewriting)" : "",
                   r.isSat()     ? "sat"
                   : r.isUnsat() ? "unsat"
                                 : "unknown",
                   static_cast<unsigned long long>(micros(t0) / 1000));
    }
    if (r.isSat()) {
      out.mismatch = true;
      out.result = r;
      return true;
    }
    solver.pop();
    ++replay_failed;
    return false;
  };
  // A search's model as pins: its symbolic leaves take the model value (also
  // written back into the simulator). Memories keep their simulated content
  // when that reproduces the mismatch; otherwise (a symbolic read chose an
  // entry the simulation never fixed) they take the model's content.
  auto model_pins = [&](cvc5::Solver& s, const std::vector<bool>& symbolic) {
    for (size_t i = 0; i < leaves.size(); ++i) {
      if (symbolic[i] && !leaves[i].is_array) {
        sim.set_leaf_value(i, s.getValue(leaves[i].term));
      }
    }
    sim_eval(true);
    if (sim.root(0) || !sim.has_arrays()) {
      return sim.pins();
    }
    auto pins = sim.pins(false);
    for (const auto& l : leaves) {
      if (l.is_array) {
        pins.push_back(tm_.mkTerm(cvc5::Kind::EQUAL, {l.term, s.getValue(l.term)}));
      }
    }
    return pins;
  };

  std::set<std::pair<std::string, int>> excluded;  // diverged there without reaching an output
  auto live_diff = [&](size_t k) { return !excluded.contains({state_diffs_[k].key, state_diffs_[k].cycle}); };
  // Roots a search asks for: every output compare and live paired-register
  // diff in cycles [lo, hi] (the whole `bad` when unwindowed).
  auto search_roots = [&](int lo, int hi) {
    std::vector<size_t> ids;
    if (!windowed) {
      ids.push_back(0);
    }
    for (size_t k = 0; k < out_diffs_.size(); ++k) {
      if (out_diffs_[k].cycle >= lo && out_diffs_[k].cycle <= hi) {
        ids.push_back(out_root + k);
      }
    }
    for (size_t k = 0; k < state_diffs_.size(); ++k) {
      if (live_diff(k) && state_diffs_[k].cycle >= lo && state_diffs_[k].cycle <= hi) {
        ids.push_back(state_root + k);
      }
    }
    return ids;
  };
  int horizon = std::max(1, horizon_);             // halves while a window's cone is too large for a cheap search
  const int lead_horizon = std::max(2, horizon_);  // a lead's confirmation looks this far (it has a larger cap)
  // A paired register diverged on an admitted trace whose outputs agree: pin
  // that trace up to the divergence and search the following cycles for an
  // OUTPUT mismatch. 1 = mismatch (out is set), 2 = timeout, 0 = not confirmed.
  auto chase_lead = [&](int first, const std::vector<std::string>& keys) {
    ++report.leads;
    local_seed(report, first, keys, inputs_, input_cycles_,
               [&](size_t i) { return input_leaf[i] < 0 ? cvc5::Term{} : sim.leaf_value(static_cast<size_t>(input_leaf[i])); });
    if (trace_steps) {
      std::fprintf(stderr, "[LEC_SAMPLE] lead at cycle %d on %s (+%zu)\n", first, keys.front().c_str(), keys.size() - 1);
    }
    if (budget_spent()) {
      return 2;
    }
    std::vector<bool> symbolic(leaves.size(), false);
    for (size_t i = 0; i < leaves.size(); ++i) {
      symbolic[i] = leaf_cycle[i] > first && (!windowed || leaf_cycle[i] <= first + lead_horizon);
    }
    std::vector<size_t> ids;
    if (windowed) {
      for (size_t k = 0; k < out_diffs_.size(); ++k) {
        if (out_diffs_[k].cycle > first && out_diffs_[k].cycle <= first + 2 * lead_horizon) {
          ids.push_back(out_root + k);
        }
      }
    } else {
      ids.push_back(0);
    }
    sim_eval(true);
    if (!ids.empty()) {
      const auto red = sim_reduce(symbolic, ids);
      std::vector<cvc5::Term> goals;
      for (const auto& t : red.roots) {
        if (!(t.isBooleanValue() && !t.getBooleanValue())) {
          goals.push_back(t);
        }
      }
      if (!red.vacuous && !goals.empty() && red.terms <= kMaxSearchTerms) {
        std::unique_ptr<cvc5::Solver> s;
        if (solve(red, goals.size() == 1 ? goals.front() : tm_.mkTerm(cvc5::Kind::OR, goals), kConfirmCapMs, s).isSat()) {
          auto pins = model_pins(*s, symbolic);
          s.reset();
          if (replay(std::move(pins))) {
            return 1;
          }
        }
      }
    }
    for (const auto& k : keys) {
      excluded.insert({k, first});
    }
    return 0;
  };
  // Earliest live paired-register divergence under the current evaluation
  // (`truth(root id)` reads either the simulator or a search model).
  auto first_lead = [&](const std::vector<size_t>& ids, const std::function<bool(size_t)>& truth, std::vector<std::string>& keys) {
    int first = INT32_MAX;
    keys.clear();
    for (const auto id : ids) {
      if (id < state_root || id >= out_root) {
        continue;
      }
      const auto& d = state_diffs_[id - state_root];
      if (d.cycle <= first && live_diff(id - state_root) && truth(id)) {
        if (d.cycle < first) {
          keys.clear();
        }
        first = d.cycle;
        keys.push_back(d.key);
      }
    }
    return first;
  };
  std::vector<size_t> all_state_ids;
  for (size_t k = 0; k < state_diffs_.size(); ++k) {
    all_state_ids.push_back(state_root + k);
  }

  uint64_t sims = 0, rejected = 0, searches = 0, skipped = 0, unknown_streak = 0, reject_streak = 0;
  bool searching = true;
  // Searches share the run with simulation: they may spend as much time as
  // building and simulating did (plus a small floor), so a design whose
  // search queries are expensive still finishes its vector count at
  // simulation speed instead of at one capped solve per step.
  constexpr uint64_t kSearchFloorUs = 500000;
  uint64_t search_us = 0;
  uint64_t prefix_queries = 0;
  bool prefix_tried = false;
  const auto run_start = build_work;
  for (uint64_t q = 0; report.vectors < target; ++q) {
    if (budget_spent()) {
      out.reason = "work_budget exhausted";
      break;
    }
    // 1) Simulate one fully pinned trace.
    randomize();
    ++sims;
    if (!sim_eval()) {
      ++rejected;
      if (++reject_streak >= kRejectStreak) {
        out.reason = "no sampled input vector satisfies the design's assumptions";
        break;
      }
      continue;
    }
    reject_streak = 0;
    if (sim.root(0)) {
      sim_eval(true);  // record the free-memory reads the witness pins need
      if (replay(sim.pins())) {
        break;
      }
      continue;
    }
    if (simulate_only_) {
      ++report.traces;
      report.vectors += cycles_;
      continue;
    }
    std::vector<std::string> keys;
    const int first = first_lead(all_state_ids, [&](size_t id) { return sim.root(id); }, keys);
    if (first != INT32_MAX) {
      const int rc = chase_lead(first, keys);
      if (rc == 1) {
        break;
      }
      if (rc == 2) {
        out.reason = "work_budget exhausted";
        break;
      }
      continue;  // a trace with an unconfirmed lead is not counted
    }
    ++report.traces;
    report.vectors += cycles_;

    // Search observable prefixes before randomized windows. State-watch cones
    // can dwarf the output cone and force those windows below a pipeline's
    // latency. Keep the initial state's concrete value, free primary inputs
    // through a checked cycle, and ask only for its output difference. This
    // remains sampling: an UNSAT prefix is not a whole-design proof.
    if (!prefix_tried && windowed && report.vectors < target) {
      prefix_tried = true;
      const auto prefix_start = Work::now();
      const int last_prefix = std::min(last_cycle, first_checked + std::max(1, horizon_));
      for (int cycle = first_checked; cycle <= last_prefix; ++cycle) {
        if (budget_spent() || work_us(prefix_start) >= kSearchFloorUs) {
          break;
        }
        std::vector<bool> symbolic(leaves.size(), false);
        for (size_t i = 0; i < leaves.size(); ++i) {
          symbolic[i] = leaf_cycle[i] >= 0 && leaf_cycle[i] <= cycle;
        }
        std::vector<size_t> ids;
        for (size_t k = 0; k < out_diffs_.size(); ++k) {
          if (out_diffs_[k].cycle == cycle) {
            ids.push_back(out_root + k);
          }
        }
        if (ids.empty()) {
          continue;
        }
        sim_eval(true);
        const auto red = sim_reduce(symbolic, ids);
        if (trace_steps) {
          std::fprintf(stderr, "[LEC_SAMPLE] output prefix through %d: %zu term(s), %zu output(s)\n", cycle, red.terms, ids.size());
        }
        if (red.vacuous || red.terms > kMaxSearchTerms) {
          continue;
        }
        std::vector<cvc5::Term> goals;
        for (const auto& term : red.roots) {
          if (!(term.isBooleanValue() && !term.getBooleanValue())) {
            goals.push_back(term);
          }
        }
        if (goals.empty()) {
          continue;
        }
        std::unique_ptr<cvc5::Solver> query;
        ++prefix_queries;
        const auto result = solve(red, goals.size() == 1 ? goals.front() : tm_.mkTerm(cvc5::Kind::OR, goals), kConfirmCapMs, query);
        if (result.isSat()) {
          auto pins = model_pins(*query, symbolic);
          query.reset();
          if (replay(std::move(pins))) {
            break;
          }
        } else if (!result.isUnsat()) {
          ++report.unknown;
        }
      }
      search_us += work_us(prefix_start);
      if (out.mismatch) {
        break;
      }
    }

    // 2) Every other step, a search around the same trace.
    if (!searching || q % 2 == 0 || report.vectors >= target || search_us > std::max(kSearchFloorUs, work_us(run_start) - search_us)) {
      continue;
    }
    const auto search_start = Work::now();
    struct Search_clock {
      uint64_t& acc;
      Work::time_point t0;
      ~Search_clock() { acc += work_us(t0); }
    } search_clock{search_us, search_start};
    if (budget_spent()) {
      out.reason = "work_budget exhausted";
      break;
    }
    ++searches;
    std::vector<bool> symbolic(leaves.size(), false);
    uint64_t free_symbols = 0;
    uint64_t span = cycles_;  // cycles a search UNSAT covers per free symbol
    int lo = 0, hi = last_cycle;
    if (windowed) {
      // A window of one or two cycles inside the checked range, and the
      // horizon after it.
      const int width = 1 + static_cast<int>(rng_() % 2);
      const int start = first_checked + static_cast<int>(rng_() % static_cast<uint64_t>(std::max(1, last_cycle - first_checked + 1)));
      lo = start;
      hi = std::min(last_cycle, start + width - 1 + horizon);
      span = static_cast<uint64_t>(hi - lo + 1);
      for (size_t i = 0; i < leaves.size(); ++i) {
        if (leaf_cycle[i] >= start && leaf_cycle[i] < start + width) {
          symbolic[i] = true;
          free_symbols += leaf_port[i] >= 0 ? 1 : 0;
        }
      }
    } else {
      const int pin_pct = kSchedule[searches % std::size(kSchedule)];
      const auto draw = rng_();
      for (size_t k = 0; k < inputs_.size(); ++k) {
        if (static_cast<int>(Draw(draw, name_hash(inputs_[k]))() % 100) >= pin_pct) {
          ++free_symbols;
          if (input_leaf[k] >= 0) {
            symbolic[static_cast<size_t>(input_leaf[k])] = true;
          }
        }
      }
      for (size_t i = 0; i < leaves.size(); ++i) {
        symbolic[i] = symbolic[i] || (leaf_cycle[i] >= 0 && leaf_port[i] < 0);
      }
    }
    const auto ids = search_roots(lo, hi);
    const auto red_t0 = Clock::now();
    sim_eval(true);  // the concrete memory reads reduce() pins
    const auto red = sim_reduce(symbolic, ids);
    if (trace_steps) {
      std::fprintf(stderr, "[LEC_SAMPLE] search %llu: cycles [%d,%d], %llu free symbol(s), %zu root(s), reduce %llums\n",
                   static_cast<unsigned long long>(searches), lo, hi, static_cast<unsigned long long>(free_symbols), ids.size(),
                   static_cast<unsigned long long>(micros(red_t0) / 1000));
    }
    if (red.vacuous || free_symbols == 0) {
      continue;
    }
    std::vector<cvc5::Term> goals;
    for (const auto& t : red.roots) {
      if (!(t.isBooleanValue() && !t.getBooleanValue())) {
        goals.push_back(t);
      }
    }
    if (red.terms > kMaxSearchTerms) {
      ++skipped;
      if (windowed && horizon > 1) {
        horizon = std::max(1, horizon / 2);
      } else if (skipped >= 4) {
        searching = false;  // even the narrowest window is too large here
      }
      continue;
    }
    std::unique_ptr<cvc5::Solver> s;
    cvc5::Result r;
    const bool folded = goals.empty();  // no admitted assignment can mismatch
    if (!folded) {
      r = solve(red, goals.size() == 1 ? goals.front() : tm_.mkTerm(cvc5::Kind::OR, goals), kSearchCapMs, s);
    }
    if (folded || r.isUnsat()) {
      if (red.constrained) {
        // Never count a trace set the assumptions exclude: they must admit one.
        std::unique_ptr<cvc5::Solver> c;
        if (!solve(red, cvc5::Term{}, kSearchCapMs, c).isSat()) {
          continue;
        }
      }
      unknown_streak = 0;
      ++report.partial;
      report.vectors += span * free_symbols;
      continue;
    }
    if (r.isSat()) {
      unknown_streak = 0;
      std::vector<size_t> hold;  // the roots the model makes true
      for (size_t j = 0; j < ids.size(); ++j) {
        if (s->getValue(red.roots[j]).getBooleanValue()) {
          hold.push_back(ids[j]);
        }
      }
      const bool output_mismatch = std::any_of(hold.begin(), hold.end(), [&](size_t id) { return id == 0 || id >= out_root; });
      if (output_mismatch) {
        auto pins = model_pins(*s, symbolic);
        s.reset();
        if (replay(std::move(pins))) {
          break;
        }
        continue;
      }
      for (size_t i = 0; i < leaves.size(); ++i) {
        if (symbolic[i] && !leaves[i].is_array) {
          sim.set_leaf_value(i, s->getValue(leaves[i].term));
        }
      }
      s.reset();
      const int lead = first_lead(hold, [](size_t) { return true; }, keys);
      if (lead == INT32_MAX) {
        continue;
      }
      const int rc = chase_lead(lead, keys);
      if (rc == 1) {
        break;
      }
      if (rc == 2) {
        out.reason = "work_budget exhausted";
        break;
      }
      continue;
    }
    ++report.unknown;
    if (++unknown_streak >= kUnknownStreak) {
      searching = false;  // this design admits no cheap search; keep simulating
    }
  }
  report.reached = effort_reached(report.vectors);
  if (!out.mismatch && out.reason.empty() && !report.passed()) {
    out.reason = "too few input vectors checked";
  }
  out.note = std::format(
      "{} trace(s) simulated over {} term node(s) ({} free symbol(s), {} decoded input field(s), built in {} work tick(s)){}, {} "
      "{}search(es){}{}{}",
      sims, sim.nodes(), leaves.size(), fields.size(), build_ticks, rejected ? std::format(", {} trace(s) the assumptions rejected", rejected) : std::string{},
      searches, windowed ? std::format("{}-cycle-horizon ", horizon) : std::string{},
      skipped ? std::format(" ({} skipped as too large)", skipped) : std::string{}, searching ? "" : " (searching stopped: per-query cap)",
      replay_failed ? std::format(", {} mismatch replay(s) the solver did not confirm", replay_failed) : std::string{});
  if (prefix_queries != 0) {
    out.note += std::format(", {} output-prefix query(s)", prefix_queries);
  }
  return out;
}

template Input_sampler::Outcome Input_sampler::run(cvc5::Solver&, const cvc5::Term&, Effort, const Check&, const std::function<bool()>&);
template Input_sampler::Outcome Input_sampler::run(Fresh_solver&, const cvc5::Term&, Effort, const Check&, const std::function<bool()>&);

}  // namespace livehd::lec
