// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "solver_profile.hpp"

#include <functional>

#include "effort.hpp"
#include "fresh_solver.hpp"
#include "gtest/gtest.h"
#include "solve_stats.hpp"
using namespace livehd::lec;
using cvc5::Kind;
TEST(SolverProfile, EligibleProfilesSolveAndRespectModels) {
  for (const auto& profile : solver_profiles()) {
    SCOPED_TRACE(profile.name);
#ifndef LIVEHD_CVC5_SOURCE_BUILD
    if (profile.needs_models_off) {
      continue;
    }
#endif
    try {
      cvc5::TermManager tm;
      cvc5::Solver solver(tm);
      Solver_query_ctx ctx{.witness = !profile.needs_models_off};
      solver.setLogic(profile.name == "intblast" ? "QF_AUFBVNIA" : "QF_BV");
      configure_solver(solver, profile, ctx);
      auto x = tm.mkConst(tm.mkBitVectorSort(8), "x"), y = tm.mkConst(tm.mkBitVectorSort(8), "y");
      auto eq = tm.mkTerm(Kind::EQUAL, {tm.mkTerm(Kind::BITVECTOR_MULT, {x, y}), tm.mkBitVector(8, 15)});
      solver.assertFormula(eq);
      ASSERT_TRUE(solver.checkSat().isSat());
      if (ctx.witness) {
        EXPECT_TRUE(solver.getValue(eq).getBooleanValue());
      }
      EXPECT_EQ(solver.getOption("incremental"), profile.incremental ? "true" : "false");
    } catch (const std::exception& error) {
      ADD_FAILURE() << profile.name << ": " << error.what();
    }
  }
}
TEST(SolverProfile, ArrayGatingAndFreshAssertionScopes) {
  Solver_query_ctx memory{.has_mem = true, .witness = false};
  EXPECT_FALSE(profile_eligible(solver_profile("eager-kissat"), memory));
  cvc5::TermManager tm;
  Fresh_solver solver(tm);
  solver.setLogic("QF_ABV");
  solver.set_profile("internal", memory);
  auto bv = tm.mkBitVectorSort(8), arr = tm.mkArraySort(bv, bv);
  auto a = tm.mkConst(arr, "a"), i = tm.mkConst(bv, "i"), v = tm.mkConst(bv, "v");
  auto roundtrip = tm.mkTerm(Kind::SELECT, {tm.mkTerm(Kind::STORE, {a, i, v}), i});
  solver.push();
  solver.assertFormula(tm.mkTerm(Kind::DISTINCT, {roundtrip, v}));
  EXPECT_TRUE(solver.checkSat().isUnsat());
  solver.pop();
  solver.assertFormula(tm.mkTerm(Kind::EQUAL, {v, tm.mkBitVector(8, 42)}));
  solver.setOption("produce-models", "true");
  EXPECT_TRUE(solver.checkSat().isSat());
  EXPECT_EQ(solver.getValue(v).getBitVectorValue(10), "42");
}
TEST(SolverProfile, LargeBasesPreserveModelsAndContradictions) {
  for (const auto* profile : {"internal", "intblast"}) {
    SCOPED_TRACE(profile);
    cvc5::TermManager tm;
    Fresh_solver solver(tm);
    solver.setLogic("QF_BV");
    solver.set_profile(profile, {.witness = true});
    const auto zero = tm.mkBitVector(1, 0);
    const auto bit = tm.mkBitVectorSort(1);
    const auto last = tm.mkConst(bit, "last");
    for (int i = 0; i < 4096; ++i) {
      solver.assertFormula(tm.mkTerm(Kind::EQUAL, {tm.mkConst(bit), zero}));
    }
    solver.assertFormula(tm.mkTerm(Kind::EQUAL, {last, zero}));
    ASSERT_TRUE(solver.checkSat().isSat());
    EXPECT_EQ(solver.getValue(last), zero);
    solver.push();
    solver.assertFormula(tm.mkTerm(Kind::DISTINCT, {last, zero}));
    EXPECT_TRUE(solver.checkSat().isUnsat());
    solver.pop();
  }
}
TEST(SolverProfile, SharedSubtermsAcrossAssertionsAndQueries) {
  cvc5::TermManager tm;
  cvc5::Solver solver(tm);
  solver.setLogic("QF_LIA");
  solver.setOption("incremental", "true");
  solver.setOption("simplification", "none");
  solver.setOption("arith-rewrite-equalities", "true");
  const auto x = tm.mkConst(tm.getIntegerSort(), "x");
  const auto shared = tm.mkTerm(Kind::EQUAL, {tm.mkTerm(Kind::ADD, {x, tm.mkInteger(1)}), tm.mkInteger(3)});
  const auto a = tm.mkConst(tm.getBooleanSort(), "a");
  const auto b = tm.mkConst(tm.getBooleanSort(), "b");
  solver.assertFormula(tm.mkTerm(Kind::OR, {shared, a}));
  solver.assertFormula(tm.mkTerm(Kind::OR, {shared, b}));
  solver.push();
  solver.assertFormula(tm.mkTerm(Kind::DISTINCT, {x, tm.mkInteger(2)}));
  solver.assertFormula(tm.mkTerm(Kind::NOT, {b}));
  EXPECT_TRUE(solver.checkSat().isUnsat());
  solver.pop();
  solver.assertFormula(tm.mkTerm(Kind::EQUAL, {x, tm.mkInteger(2)}));
  solver.assertFormula(tm.mkTerm(Kind::NOT, {a}));
  EXPECT_TRUE(solver.checkSat().isSat());
}

TEST(SolverProfile, BitVectorEqualitiesWithDirectAndNestedOccurrences) {
  cvc5::TermManager tm;
  const auto x = tm.mkConst(tm.mkBitVectorSort(8), "x");
  const auto one = tm.mkBitVector(8, 1);
  const auto add = tm.mkTerm(Kind::BITVECTOR_ADD, {x, one});
  const auto increment = tm.mkTerm(Kind::BITVECTOR_SUB, {x, tm.mkBitVector(8, 255)});
  const auto inv = tm.mkTerm(Kind::BITVECTOR_NOT, {x});
  const auto enable = tm.mkConst(tm.getBooleanSort(), "enable");
  const auto mux = tm.mkTerm(Kind::ITE, {enable, x, add});
  for (bool reverse : {false, true}) {
    auto equal = [&](const cvc5::Term& y) { return reverse ? tm.mkTerm(Kind::EQUAL, {y, x}) : tm.mkTerm(Kind::EQUAL, {x, y}); };
    cvc5::Solver solver(tm);
    solver.setLogic("QF_BV");
    solver.setOption("incremental", "true");
    solver.setOption("simplification", "none");
    for (auto term : {add, increment, inv}) {
      solver.push();
      solver.assertFormula(equal(term));
      EXPECT_TRUE(solver.checkSat().isUnsat());
      solver.pop();
    }
    solver.assertFormula(equal(mux));
    EXPECT_TRUE(solver.checkSatAssuming(enable).isSat());
    EXPECT_TRUE(solver.checkSatAssuming(tm.mkTerm(Kind::NOT, {enable})).isUnsat());
  }
}

TEST(SolverProfile, TermLimitStopsACheckBeforeItIsSolved) {
  cvc5::TermManager tm;
  Fresh_solver solver(tm);
  solver.setLogic("QF_BV");
  const auto bits = tm.mkBitVectorSort(8);
  const auto x = tm.mkConst(bits, "x"), y = tm.mkConst(bits, "y");
  const auto sum = tm.mkTerm(Kind::BITVECTOR_ADD, {x, y});
  solver.assertFormula(tm.mkTerm(Kind::EQUAL, {tm.mkTerm(Kind::BITVECTOR_MULT, {sum, sum}), x}));  // =, *, +, x, y: shared terms count once
  EXPECT_TRUE(solver.checkSat().isSat());
  solver.set_term_limit(5);
  EXPECT_TRUE(solver.checkSat().isSat());
  EXPECT_THROW((void)solver.checkSatAssuming(tm.mkTerm(Kind::DISTINCT, {x, y})), Solver_deadline);
  solver.set_term_limit(4);
  EXPECT_THROW((void)solver.checkSat(), Solver_term_limit);
  solver.set_term_limit(0);
  EXPECT_TRUE(solver.checkSat().isSat());
}

// A worker leaves the solver and terms of a query to its exit, but frees them before its next query, nested ones included.
TEST(SolverProfile, AWorkerKeepsOnlyItsLastQuery) {
  const auto query = [](bool until_exit, const std::function<void()>& nested) {
    Query_terms terms(until_exit);
    Fresh_solver solver(terms.tm());
    solver.set_keeper(terms.keeper());
    solver.setLogic("QF_BV");
    const auto x = terms.tm().mkConst(terms.tm().mkBitVectorSort(8), "x");
    solver.assertFormula(terms.tm().mkTerm(Kind::DISTINCT, {x, x}));
    EXPECT_TRUE(solver.checkSat().isUnsat());
    nested();
    EXPECT_TRUE(solver.checkSat().isUnsat());
    return terms.keeper();
  };
  auto* kept = query(true, [&] { query(true, [] {}); });
  ASSERT_NE(kept, nullptr);
  EXPECT_NE(kept->solver, nullptr);
  EXPECT_EQ(kept->assertions.size(), 1U);
  EXPECT_EQ(query(false, [&] { EXPECT_EQ(kept->solver, nullptr); }), nullptr);
  EXPECT_EQ(kept->tm, nullptr);
  EXPECT_TRUE(kept->assertions.empty());
}

TEST(SolverProfile, SamplerUsesFreshSolversWithoutChangingCoverage) {
  cvc5::TermManager tm;
  Fresh_solver solver(tm);
  solver.setLogic("QF_BV");
  Input_sampler sampler(tm);
  auto a = tm.mkConst(tm.mkBitVectorSort(8), "a");
  sampler.add_input(a);
  const auto out = sampler.run(solver, tm.mkTerm(Kind::DISTINCT, {a, a}), Effort::Quick);
  EXPECT_FALSE(out.mismatch);
  EXPECT_EQ(out.report.reached, Effort::Quick);
  EXPECT_TRUE(solver.checkSat().isSat());
}

// State that does not reach an output still belongs to the witness. Leaving its definitions out of the
// simulated trace makes confirmation fail and reprocesses the whole unrolling in a full SMT replay.
TEST(SolverProfile, SamplerReplayIncludesDefinitionsOutsideTheOutputCone) {
  cvc5::TermManager tm;
  Fresh_solver solver(tm);
  solver.setLogic("QF_BV");
  solver.setOption("produce-models", "true");
  Input_sampler sampler(tm);
  const auto bits = tm.mkBitVectorSort(8);
  const auto a = tm.mkConst(bits, "a"), b = tm.mkConst(bits, "b");
  const auto state = tm.mkConst(bits, "state"), next = tm.mkConst(bits, "next");
  const auto state_def = tm.mkTerm(Kind::EQUAL, {state, tm.mkTerm(Kind::BITVECTOR_MULT, {b, b})});
  const auto next_def = tm.mkTerm(Kind::EQUAL, {next, tm.mkTerm(Kind::BITVECTOR_ADD, {state, a})});
  solver.assertFormula(state_def);
  solver.assertFormula(next_def);
  sampler.add_input(a);
  sampler.add_input(b);
  const auto bad = tm.mkTerm(Kind::DISTINCT, {tm.mkTerm(Kind::BITVECTOR_ADD, {a, tm.mkBitVector(8, 1)}), a});
  size_t full_checks = 0;
  const auto out = sampler.run(solver, bad, Effort::Quick, [&](long long) {
    ++full_checks;
    return solver.checkSat();
  });
  ASSERT_TRUE(out.mismatch);
  EXPECT_EQ(full_checks, 0u) << "the complete trace must confirm without solving the whole base again";
  EXPECT_TRUE(solver.getValue(bad).getBooleanValue());
  EXPECT_TRUE(solver.getValue(state_def).getBooleanValue());
  EXPECT_TRUE(solver.getValue(next_def).getBooleanValue());
  solver.pop();
}

TEST(SolverProfile, LazyArithmeticNeverReportsFalseSat) {
  cvc5::TermManager tm;
  cvc5::Solver solver(tm);
  solver.setLogic("QF_BV");
  configure_solver(solver, solver_profile("lazy"), {.witness = true, .work_ticks = 1000});
  auto bv = tm.mkBitVectorSort(16);
  auto a = tm.mkConst(bv, "a"), b = tm.mkConst(bv, "b"), c = tm.mkConst(bv, "c");
  auto lhs = tm.mkTerm(Kind::BITVECTOR_MULT, {a, tm.mkTerm(Kind::BITVECTOR_ADD, {b, c})});
  auto rhs = tm.mkTerm(Kind::BITVECTOR_ADD, {tm.mkTerm(Kind::BITVECTOR_MULT, {a, b}), tm.mkTerm(Kind::BITVECTOR_MULT, {a, c})});
  solver.assertFormula(tm.mkTerm(Kind::DISTINCT, {lhs, rhs}));
  EXPECT_FALSE(solver.checkSat().isSat());  // Unknown is honest; SAT would be unsound.
}

TEST(SolverProfile, CompilerPrivateBudgetsAreReproducible) {
  for (const auto backend : {"minisat", "cadical"}) {
    std::string verdict;
    int64_t resources = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
      cvc5::TermManager tm;
      cvc5::Solver solver(tm);
      solver.setLogic("QF_BV");
      configure_solver(solver, solver_profile("internal"), {.witness = false, .compiler_budget = true});
      solver.setOption("sat-solver", backend);
      solver.setOption("rlimit-per", "10000");
      auto bv = tm.mkBitVectorSort(16);
      auto x = tm.mkConst(bv, "x"), y = tm.mkConst(bv, "y");
      auto product = tm.mkTerm(Kind::BITVECTOR_MULT, {x, y});
      solver.assertFormula(
          tm.mkTerm(Kind::AND, {tm.mkTerm(Kind::EQUAL, {product, tm.mkBitVector(16, 15)}), tm.mkTerm(Kind::DISTINCT, {x, tm.mkBitVector(16, 0)})}));
      const auto result = solver.checkSat();
      Cvc5_stats stats;
      capture_cvc5_stats(solver, &stats);
      ASSERT_GT(stats.resource_units, 0) << backend;
      if (!attempt) {
        verdict = result.toString();
        resources = stats.resource_units;
      }
      EXPECT_EQ(result.toString(), verdict) << backend;
      EXPECT_EQ(stats.resource_units, resources) << backend;
    }
  }
}

TEST(SolverProfile, SlicedBaseCannotRefuteWithoutFullConstraintsAndModel) {
  cvc5::TermManager tm;
  auto bv = tm.mkBitVectorSort(8);
  auto x = tm.mkConst(bv, "x"), other = tm.mkConst(bv, "other");
  Fresh_solver solver(tm);
  solver.setLogic("QF_BV");
  solver.set_profile("internal", {.witness = true});
  solver.set_base_slicing(true);
  for (int i = 0; i < 300; ++i) {
    auto pad = tm.mkConst(bv, "pad" + std::to_string(i));
    solver.assertFormula(tm.mkTerm(Kind::EQUAL, {pad, tm.mkBitVector(8, i % 256)}));
  }
  solver.assertFormula(tm.mkTerm(Kind::EQUAL, {other, tm.mkBitVector(8, 42)}));
  solver.push();
  solver.assertFormula(tm.mkTerm(Kind::EQUAL, {x, tm.mkBitVector(8, 7)}));
  ASSERT_TRUE(solver.checkSat().isSat());
  EXPECT_EQ(solver.getValue(other).getBitVectorValue(10), "42");
  solver.pop();
  // A contradictory component outside the goal may be omitted by slicing,
  // but its weaker SAT must not become a false mismatch.
  solver.assertFormula(tm.mkTerm(Kind::EQUAL, {other, tm.mkBitVector(8, 43)}));
  solver.push();
  EXPECT_TRUE(solver.checkSatAssuming(tm.mkTerm(Kind::EQUAL, {x, tm.mkBitVector(8, 7)})).isUnsat());
  solver.pop();
  solver.push();
  EXPECT_TRUE(solver.checkSatAssuming(tm.mkTerm(Kind::DISTINCT, {other, tm.mkBitVector(8, 42)})).isUnsat());
  solver.pop();
}

#ifdef LIVEHD_CVC5_SOURCE_BUILD
// The caps are cvc5 resource allowances (work ticks): small ones stop in the
// bit-blast, larger ones reach CryptoMiniSat, whose own search cvc5 does not
// bound by resources (see configure_solver). 8 bits keeps that search to
// milliseconds; at 16 bits an unbounded CMS solve of this identity ran minutes.
TEST(SolverProfile, CryptoMiniSatTimeoutCannotBecomeFalseSat) {
  for (const auto cap : {1, 3, 5, 20, 80, 250}) {
    cvc5::TermManager tm;
    cvc5::Solver solver(tm);
    solver.setLogic("QF_BV");
    configure_solver(solver, solver_profile("eager-cms"), {.witness = false, .work_ticks = cap});
    auto bv = tm.mkBitVectorSort(8);
    auto a = tm.mkConst(bv, "a"), b = tm.mkConst(bv, "b");
    auto product = tm.mkTerm(Kind::BITVECTOR_MULT, {tm.mkTerm(Kind::BITVECTOR_UDIV, {a, b}), b});
    auto sum = tm.mkTerm(Kind::BITVECTOR_ADD, {product, tm.mkTerm(Kind::BITVECTOR_UREM, {a, b})});
    solver.assertFormula(tm.mkTerm(Kind::AND, {tm.mkTerm(Kind::DISTINCT, {b, tm.mkBitVector(8, 0)}), tm.mkTerm(Kind::DISTINCT, {sum, a})}));
    EXPECT_FALSE(solver.checkSat().isSat()) << "CryptoMiniSat timeout=" << cap;
  }
}
#endif

TEST(SolverProfile, PropagationOnlyDoesNotPoisonLaterFullCheck) {
  cvc5::TermManager tm;
  cvc5::Solver solver(tm);
  solver.setLogic("QF_BV");
  configure_solver(solver, solver_profile("lazy"), {.witness = true});
  solver.setOption("bv-propagate", "true");
  auto bv = tm.mkBitVectorSort(16);
  auto x = tm.mkConst(bv, "x"), y = tm.mkConst(bv, "y");
  auto goal = tm.mkTerm(Kind::EQUAL, {tm.mkTerm(Kind::BITVECTOR_ADD, {x, y}), tm.mkBitVector(16, 15)});
  solver.assertFormula(goal);
  ASSERT_TRUE(solver.checkSat().isSat());
  EXPECT_TRUE(solver.getValue(goal).getBooleanValue());
}
