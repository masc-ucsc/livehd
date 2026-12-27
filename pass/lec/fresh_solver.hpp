// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "array_blast.hpp"
#include "debug_env.hpp"
#include "solver_profile.hpp"
#include "work_clock.hpp"

namespace livehd::lec {
// The shared WORK allowance (livehd::work_clock) was spent before this check
// could start. Never a verdict: callers report the obligation undecided
// (TIMEOUT-budget).
class Solver_deadline : public std::runtime_error {
public:
  Solver_deadline() : std::runtime_error("work_budget exhausted (formal.work_budget, the shared work allowance)") {}

protected:
  explicit Solver_deadline(const std::string& why) : std::runtime_error(why) {}
};
// The query has more terms than set_term_limit() allows: undecided like a spent allowance, found out before the work is done.
class Solver_term_limit : public Solver_deadline {
public:
  explicit Solver_term_limit(size_t limit)
      : Solver_deadline("a resource limit: the query has more than " + std::to_string(limit) + " terms, too many for this solver") {}
};

// cvc5's own deterministic resource counter for this solver instance (the
// counter rlimit-per enforces). 0 when the statistic is unavailable.
inline int64_t solver_resource_units(const cvc5::Solver& solver) {
  try {
    cvc5::Statistics st = solver.getStatistics();
    const cvc5::Stat& v = st.get("resource::resourceUnitsUsed");
    return v.isInt() ? static_cast<int64_t>(v.getInt()) : 0;
  } catch (...) {
    return 0;
  }
}
// Charge the work a cvc5 solver did since the last charge (`charged` is the
// caller's per-solver running mark) to this thread's work_clock.
inline void charge_solver_work(const cvc5::Solver& solver, int64_t& charged) {
  const int64_t used = solver_resource_units(solver);
  if (used > charged) {
    livehd::work_clock::charge(used - charged);
    charged = used;
  }
}
// rlimit-per value for an allowance in work_clock ticks ("work milliseconds").
// Set it through the option's alias "reproducible-resource-limit": cvc5 lets
// that spelling change after the solver is initialized (like tlimit-per),
// which the incremental verify solvers need between checks.
inline std::string rlimit_of_ticks(long long ticks) { return std::to_string(livehd::work_clock::units_of_ms(std::max<long long>(1, ticks))); }
// RAII: charges a raw cvc5::Solver's work to the work_clock when it goes out of
// scope (and on each explicit charge()). Declare it AFTER the solver.
class Solver_work_meter {
public:
  explicit Solver_work_meter(const cvc5::Solver& solver) : solver_(solver) {}
  ~Solver_work_meter() { charge(); }
  Solver_work_meter(const Solver_work_meter&) = delete;
  Solver_work_meter& operator=(const Solver_work_meter&) = delete;
  void charge() { charge_solver_work(solver_, charged_); }

private:
  const cvc5::Solver& solver_;
  int64_t charged_ = 0;
};
// What the solver of a query leaves behind: destroyed from the bottom up, the terms before their manager.
struct Solver_remains {
  std::unique_ptr<cvc5::TermManager> tm;
  std::vector<cvc5::Term> assertions;
  std::unique_ptr<Array_blaster> blaster;
  std::unique_ptr<cvc5::Solver> solver;
};
// The terms of one query. A forked worker (`until_exit`) keeps them and what its solver leaves when the query ends: its exit frees them at
// once, while destroying a 14 GB solver took 50 s. Its next query, if there is one, frees them first, so the memory does not add up.
class Query_terms {
public:
  explicit Query_terms(bool until_exit) : until_exit_(until_exit) {
    drop();
    tm_ = std::make_unique<cvc5::TermManager>();
  }
  ~Query_terms() {
    if (until_exit_) {
      kept().tm = std::move(tm_);
    }
  }
  Query_terms(const Query_terms&) = delete;
  Query_terms& operator=(const Query_terms&) = delete;
  cvc5::TermManager& tm() { return *tm_; }
  Solver_remains* keeper() { return until_exit_ ? &kept() : nullptr; }

private:
  static Solver_remains& kept() {
    thread_local Solver_remains remains;
    return remains;
  }
  static void drop() {
    auto& k = kept();
    k.solver.reset();
    k.blaster.reset();
    k.assertions.clear();
    k.tm.reset();
  }
  std::unique_ptr<cvc5::TermManager> tm_;
  bool until_exit_;
};
// Assertion scopes are term-vector snapshots, never SMT push/pop. Every check
// owns a fresh non-incremental solver; its model survives until the next check.
// Terms and the base DAG belong to the caller's shared TermManager.
class Fresh_solver {
public:
  using Attach = std::function<void(cvc5::Solver&)>;
  using Capture = std::function<void(const cvc5::Solver&)>;
  explicit Fresh_solver(cvc5::TermManager& tm, Attach attach = {}, Capture capture = {}) : tm_(tm), attach_(std::move(attach)), capture_(std::move(capture)) {}
  ~Fresh_solver() { finish(keeper_); }
  Fresh_solver(const Fresh_solver&) = delete;
  Fresh_solver& operator=(const Fresh_solver&) = delete;
  // At the end the last solver and its terms move here instead of being destroyed (Query_terms); nullptr = destroy them.
  void set_keeper(Solver_remains* keeper) { keeper_ = keeper; }
  void setLogic(std::string_view logic) { logic_ = logic; }
  void setOption(std::string_view key, std::string_view value) { options_[std::string(key)] = value; }
  void set_profile(std::string_view name, Solver_query_ctx ctx) {
    profile_ = name;
    ctx_ = ctx;
  }
  void set_base_slicing(bool enable) { slice_base_ = enable; }
  // Rewrite arrays whose index has at most `max_index_bits` bits into
  // per-entry bit-vectors before every check (see array_blast.hpp); 0 = off.
  // getValue/simplify follow the same rewrite, so callers keep using their
  // original terms.
  void set_array_blast(uint32_t max_index_bits) {
    blast_bits_ = max_index_bits;
    blaster_.reset();
  }
  // The shared work allowance (work_clock time point; {} = none): each check's
  // cvc5 rlimit-per is capped at what is left, and a check that would start
  // with nothing left throws Solver_deadline.
  void set_deadline(livehd::work_clock::time_point deadline) { deadline_ = deadline; }
  // A check with more than `limit` distinct terms asserted throws Solver_term_limit instead of solving; 0 = no limit. For a solver
  // whose setup grows faster than its input and does not count towards rlimit-per.
  void set_term_limit(size_t limit) { term_limit_ = limit; }
  void assertFormula(const cvc5::Term& term) { assertions_.push_back(term); }
  void push(uint32_t n = 1) {
    while (n--) {
      scopes_.push_back(assertions_.size());
    }
  }
  void pop(uint32_t n = 1) {
    if (n > scopes_.size()) {
      throw std::logic_error("unbalanced fresh-solver assertion scope");
    }
    while (n--) {
      assertions_.resize(scopes_.back());
      scopes_.pop_back();
    }
  }
  cvc5::Result checkSat() { return check(nullptr); }
  cvc5::Result checkSatAssuming(const cvc5::Term& assumption) { return check(&assumption); }
  // Serve getValue from the caller's own model until the next check. For a
  // trace that cvc5 has already confirmed by rewriting (the sampled-effort
  // simulator): deriving that model again would need one more solve.
  void adopt_model(std::function<cvc5::Term(const cvc5::Term&)> value) { model_ = std::move(value); }
  cvc5::Term getValue(const cvc5::Term& term) const {
    if (model_) {
      return model_(term);
    }
    if (blasted_) {
      auto v = blaster_->value(term, [&](const cvc5::Term& t) { return solver_->getValue(t); });
      if (!v.isNull()) {
        return v;
      }
    }
    return solver_->getValue(term);
  }
  cvc5::Term simplify(const cvc5::Term& term) {
    if (!solver_) {
      rebuild();
    }
    return solver_->simplify(blasted(term));
  }
  // simplify() of every term in one call. cvc5 keeps nothing between two calls, so one call each walks again all that the terms share.
  std::vector<cvc5::Term> simplify_all(const std::vector<cvc5::Term>& terms) {
    if (!solver_) {
      rebuild();
    }
    std::vector<cvc5::Term> result;
    std::ranges::transform(terms, std::back_inserter(result), [this](const cvc5::Term& term) { return blasted(term); });
    if (result.size() > 1) {
      const auto together = solver_->simplify(tm_.mkTerm(cvc5::Kind::SEXPR, result));
      if (together.getKind() == cvc5::Kind::SEXPR && together.getNumChildren() == result.size()) {
        return {together.begin(), together.end()};
      }
    }
    std::ranges::transform(result, result.begin(), [this](const cvc5::Term& term) { return solver_->simplify(term); });
    return result;
  }
  const std::vector<cvc5::Term>& assertions() const { return assertions_; }

private:
  // The term as the last check read it: over the entries of the arrays that were rewritten.
  cvc5::Term blasted(const cvc5::Term& term) {
    if (blasted_ && !term.getSort().isArray()) {
      if (auto r = blaster_->rewrite(term); !r.isNull()) {
        return r;
      }
    }
    return term;
  }
  // Distinct terms the solver was given; the count stops at `cap`.
  size_t asserted_terms(size_t cap) const {
    auto todo = solver_->getAssertions();
    std::unordered_set<cvc5::Term> seen;
    while (!todo.empty() && seen.size() < cap) {
      const auto term = todo.back();
      todo.pop_back();
      if (seen.insert(term).second) {
        todo.insert(todo.end(), term.begin(), term.end());
      }
    }
    return seen.size();
  }
  void check_term_limit() const {
    if (term_limit_ > 0 && asserted_terms(term_limit_ + 1) > term_limit_) {
      throw Solver_term_limit{term_limit_};
    }
  }
  cvc5::Result check(const cvc5::Term* assumption) {
    rebuild(assumption, true);
    check_term_limit();
    checked_ = true;
    if (livehd::debug::env<"LHD_WORK_TRACE">() != nullptr) {
      std::fprintf(stderr, "[LHD_WORK] begin %s: %zu assertions, %zu terms, sliced=%d, simplification=%s, static-learning=%s\n", profile_.c_str(),
                   assertions_.size(), asserted_terms(size_t{1} << 24U), sliced_ ? 1 : 0, solver_->getOption("simplification").c_str(),
                   solver_->getOption("static-learning").c_str());
    }
    const auto w0 = std::chrono::steady_clock::now();  // STATS (LHD_WORK_TRACE) only
    auto result = solver_->checkSat();
    const auto c0 = charged_;
    charge_solver_work(*solver_, charged_);
    if (livehd::debug::env<"LHD_WORK_TRACE">() != nullptr) {  // calibration: work units vs wall, by cvc5 step kind
      std::string steps;
      try {
        cvc5::Statistics st = solver_->getStatistics();
        const auto& h = st.get("resource::steps::resource");
        if (h.isHistogram()) {
          for (const auto& [k, v] : h.getHistogram()) {
            steps += " " + k + "=" + std::to_string(v);
          }
        }
      } catch (...) {  // NOLINT(bugprone-empty-catch) -- trace only
      }
      std::fprintf(stderr, "[LHD_WORK] check %s %s %lld units %lld us%s\n", profile_.c_str(), result.toString().c_str(), static_cast<long long>(charged_ - c0),
                   static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - w0).count()), steps.c_str());
    }
    // UNSAT of a weaker base proves the full obligation. SAT/Unknown must be
    // rechecked against the full base; only that model can yield a witness.
    if (sliced_ && !result.isUnsat()) {
      rebuild(assumption, false);
      check_term_limit();
      checked_ = true;
      result = solver_->checkSat();
      charge_solver_work(*solver_, charged_);
    }
    return result;
  }
  std::vector<bool> slice(const cvc5::Term* assumption) const {
    std::vector<bool> keep(assertions_.size(), true);
    if (!slice_base_ || scopes_.empty()) {
      return keep;
    }
    const auto base = scopes_.back();
    // Tiny bases cost less to preprocess than to index. Sampling does not
    // enable this path; its restrictions usually touch the whole unrolling.
    if (base < 256) {
      return keep;
    }
    std::unordered_map<cvc5::Term, std::vector<size_t>> definitions;
    std::vector<cvc5::Term> todo;
    for (size_t i = 0; i < assertions_.size(); ++i) {
      const auto& term = assertions_[i];
      if (i < base && term.getKind() == cvc5::Kind::EQUAL && term[0].getKind() == cvc5::Kind::CONSTANT) {
        definitions[term[0]].push_back(i);
        keep[i] = false;
      } else {
        todo.push_back(term);
      }
    }
    if (assumption) {
      todo.push_back(*assumption);
    }
    std::unordered_set<cvc5::Term> seen;
    while (!todo.empty()) {
      auto term = todo.back();
      todo.pop_back();
      if (!seen.insert(term).second) {
        continue;
      }
      if (auto it = definitions.find(term); it != definitions.end()) {
        for (auto index : it->second) {
          keep[index] = true;
          todo.push_back(assertions_[index][1]);
        }
      }
      for (const auto& child : term) {
        todo.push_back(child);
      }
    }
    return keep;
  }
  void finish(Solver_remains* keeper = nullptr) noexcept {
    if (solver_) {
      charge_solver_work(*solver_, charged_);  // simplify() work too
    }
    charged_ = 0;
    if (solver_ && checked_ && capture_) {
      try {
        capture_(*solver_);
      } catch (...) { /* Statistics must not fail a proof. */
      }
    }
    if (keeper != nullptr) {
      keeper->solver = std::move(solver_);
      keeper->blaster = std::move(blaster_);
      keeper->assertions = std::move(assertions_);
    }
    solver_.reset();
    checked_ = false;
  }
  void rebuild(const cvc5::Term* assumption = nullptr, bool allow_slice = false) {
    finish();
    model_ = {};
    const auto keep = allow_slice ? slice(assumption) : std::vector<bool>(assertions_.size(), true);
    sliced_ = std::find(keep.begin(), keep.end(), false) != keep.end();
    // Small arrays become per-entry bit-vectors (all-or-nothing: an array's
    // entry symbols are related to it only through the rewrite).
    std::vector<cvc5::Term> blasted;
    blasted_ = false;
    if (blast_bits_ > 0) {
      if (!blaster_) {
        blaster_ = std::make_unique<Array_blaster>(tm_, blast_bits_);
      }
      bool ok = !blaster_->failed();
      for (size_t i = 0; ok && i < assertions_.size(); ++i) {
        if (keep[i]) {
          blasted.push_back(blaster_->rewrite(assertions_[i]));
          ok = !blasted.back().isNull();
        }
      }
      if (ok && assumption) {
        blasted.push_back(blaster_->rewrite(*assumption));
        ok = !blasted.back().isNull();
      }
      // A pure-BV profile can start with an empty assertion scope (simplify)
      // or a slice with no memory reads. Keep the rewrite active there too.
      blasted_ = ok && (blaster_->active() || solver_profile(profile_).pure_bv_only);
    }
    solver_ = std::make_unique<cvc5::Solver>(tm_);
    if (attach_) {
      attach_(*solver_);
    }
    // Every array was rewritten away: the query is array-free, and declaring
    // the array theory anyway costs cvc5 several times the solve time (a
    // two-lane 4x8 BMC miter: 11.9 s under QF_ABV, 2.6 s under QF_BV).
    const bool array_free = blasted_ && !blaster_->saw_large_array();
    std::string logic = profile_ == "intblast" ? "QF_AUFBVNIA" : logic_;
    if (array_free && logic == "QF_ABV") {
      logic = "QF_BV";
    } else if (array_free && logic == "QF_AUFBV") {
      logic = "QF_UFBV";
    }
    solver_->setLogic(logic);
    for (const auto& [key, value] : options_) {
      solver_->setOption(key, value);
    }
    auto ctx = ctx_;
    // Legacy call sites can widen the logic for int blasting or UF boxes.
    ctx.int_blast = ctx.int_blast || (logic_ == "ALL" || logic_ == "QF_AUFBVNIA") || profile_ == "intblast";
    ctx.has_boxes = ctx.has_boxes || logic_ == "QF_AUFBV";
    if (array_free) {
      ctx.has_mem = false;
    }
    configure_solver(*solver_, solver_profile(profile_), ctx);
    // With thousands of assertions, non-clausal simplification repeatedly
    // substitutes into the whole set of learned equalities. Static learning
    // can likewise dominate the check before SAT, even for bit-vectors.
    // Keep all assertions, skipping only these optional preprocessing passes.
    constexpr size_t large_base = 4096;
    if (keep.size() >= large_base && std::count(keep.begin(), keep.end(), true) >= static_cast<std::ptrdiff_t>(large_base)) {
      if (!options_.contains("simplification") && !options_.contains("simplification-mode")) {
        solver_->setOption("simplification", "none");
      }
      if (!options_.contains("static-learning")) {
        solver_->setOption("static-learning", "false");
      }
    }
    // Dynamic caps must win over the profile's initial allowance.
    if (auto it = options_.find("reproducible-resource-limit"); it != options_.end()) {
      solver_->setOption(it->first, it->second);
    }
    if (deadline_ != livehd::work_clock::time_point{}) {
      const auto left = livehd::work_clock::units_of(deadline_ - livehd::work_clock::now());
      if (left <= 0) {
        throw Solver_deadline{};
      }
      long long cap = left;
      if (auto it = options_.find("reproducible-resource-limit"); it != options_.end()) {
        const auto requested = std::stoll(it->second);
        if (requested > 0) {
          cap = std::min(cap, requested);
        }
      }
      solver_->setOption("reproducible-resource-limit", std::to_string(cap));
    }
    if (blasted_) {
      for (const auto& t : blasted) {
        solver_->assertFormula(t);
      }
      return;
    }
    for (size_t i = 0; i < assertions_.size(); ++i) {
      if (keep[i]) {
        solver_->assertFormula(assertions_[i]);
      }
    }
    if (assumption) {
      solver_->assertFormula(*assumption);
    }
  }
  cvc5::TermManager& tm_;
  Attach attach_;
  Capture capture_;
  std::string logic_ = "QF_ABV", profile_ = "internal";
  Solver_query_ctx ctx_;
  std::map<std::string, std::string> options_;
  std::vector<cvc5::Term> assertions_;
  std::vector<size_t> scopes_;
  std::unique_ptr<cvc5::Solver> solver_;
  Solver_remains* keeper_ = nullptr;
  std::function<cvc5::Term(const cvc5::Term&)> model_;  // adopt_model
  livehd::work_clock::time_point deadline_{};
  int64_t charged_ = 0;
  std::unique_ptr<Array_blaster> blaster_;
  uint32_t blast_bits_ = 0;
  size_t term_limit_ = 0;
  bool checked_ = false, slice_base_ = false, sliced_ = false, blasted_ = false;
};
}  // namespace livehd::lec
