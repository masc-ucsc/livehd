// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "effort.hpp"
#include "fresh_solver.hpp"

#include <stdexcept>

#include "gtest/gtest.h"

using namespace livehd::lec;
using cvc5::Kind;

TEST(Effort, PresetsAndLevels) {
  EXPECT_EQ(parse_effort(""), Effort::Legacy);
  EXPECT_EQ(parse_effort("proof"), Effort::Legacy);
  EXPECT_EQ(parse_effort("quick-check"), Effort::Quick);
  EXPECT_EQ(parse_effort("test"), Effort::Test);
  EXPECT_EQ(parse_effort("long-check"), Effort::Long);
  EXPECT_EQ(parse_effort("verify"), Effort::Verify);
  EXPECT_THROW(parse_effort("fast"), std::invalid_argument);
  EXPECT_TRUE(is_sampled(Effort::Quick) && is_sampled(Effort::Test) && is_sampled(Effort::Long));
  EXPECT_FALSE(is_sampled(Effort::Verify) || is_sampled(Effort::Legacy));
  EXPECT_LT(effort_vectors(Effort::Quick), effort_vectors(Effort::Test));
  EXPECT_LT(effort_vectors(Effort::Test), effort_vectors(Effort::Long));
  // The reached level is the highest one whose vector count is met.
  EXPECT_EQ(effort_reached(0), Effort::Legacy);
  EXPECT_EQ(effort_reached(effort_vectors(Effort::Quick) - 1), Effort::Legacy);
  EXPECT_EQ(effort_reached(effort_vectors(Effort::Quick)), Effort::Quick);
  EXPECT_EQ(effort_reached(effort_vectors(Effort::Test)), Effort::Test);
  EXPECT_EQ(effort_reached(effort_vectors(Effort::Long) * 2), Effort::Long);
}

struct SamplerFixture : testing::Test {
  cvc5::TermManager tm;
  cvc5::Solver solver{tm};
  Input_sampler sampler{tm};
  SamplerFixture() {
    solver.setLogic("QF_BV");
    solver.setOption("incremental", "true");
    solver.setOption("produce-models", "true");
    solver.setOption("bv-solver", "bitblast-internal");
  }
  cvc5::Term variable(unsigned width, const std::string& name) { return tm.mkConst(tm.mkBitVectorSort(width), name); }
};

TEST_F(SamplerFixture, FreshReplayWithNoBaseReturnsALiveMismatchModel) {
  Fresh_solver fresh(tm);
  fresh.setLogic("QF_BV");
  fresh.setOption("produce-models", "true");
  const auto input = variable(16, "a");
  sampler.add_input(input);
  const auto bad = tm.mkTerm(Kind::DISTINCT, {input, tm.mkTerm(Kind::BITVECTOR_NOT, {input})});
  const auto out = sampler.run(fresh, bad, Effort::Quick);
  ASSERT_TRUE(out.mismatch);
  ASSERT_TRUE(out.result.isSat());
  EXPECT_TRUE(fresh.getValue(bad).getBooleanValue());
  fresh.pop();
  EXPECT_TRUE(fresh.assertions().empty());
}

// Two copies of a 2-cycle design: y = a + b per cycle. Equal designs never
// mismatch; every query is UNSAT and the requested level is reached.
TEST_F(SamplerFixture, EquivalentDesignReachesRequestedLevel) {
  std::vector<cvc5::Term> diffs;
  for (int cyc = 0; cyc < 2; ++cyc) {
    const auto a = variable(16, "a" + std::to_string(cyc));
    const auto b = variable(16, "b" + std::to_string(cyc));
    sampler.add_input(a);
    sampler.add_input(tm.mkTerm(tm.mkOp(Kind::BITVECTOR_ZERO_EXTEND, {4}), {b}));  // free core under an extension
    const auto ref = tm.mkTerm(Kind::BITVECTOR_ADD, {a, b});
    const auto impl = tm.mkTerm(Kind::BITVECTOR_ADD, {b, a});
    diffs.push_back(tm.mkTerm(Kind::DISTINCT, {ref, impl}));
  }
  EXPECT_EQ(sampler.input_count(), 4u);
  sampler.set_cycles(2);
  const auto bad = tm.mkTerm(Kind::OR, diffs);
  const auto result = sampler.run(solver, bad, Effort::Quick);
  EXPECT_FALSE(result.mismatch);
  EXPECT_EQ(result.report.reached, Effort::Quick) << result.reason;
  EXPECT_GE(result.report.vectors, effort_vectors(Effort::Quick));
  EXPECT_GT(result.report.partial, 0u) << "the schedule must include partially pinned queries";
  EXPECT_EQ(result.report.unknown, 0u);
  EXPECT_TRUE(solver.checkSat().isSat()) << "sampling must balance its assertion stack";
}

// A bug only on ONE operand value (a == 0x1234): random vectors essentially
// never hit it, the partially pinned queries let the solver find it.
TEST_F(SamplerFixture, PartialPinningFindsRareMismatch) {
  const auto a = variable(16, "a");
  const auto b = variable(16, "b");
  sampler.add_input(a);
  sampler.add_input(b);
  const auto ref = tm.mkTerm(Kind::BITVECTOR_ADD, {a, b});
  const auto hit = tm.mkTerm(Kind::EQUAL, {a, tm.mkBitVector(16, 0x1234)});
  const auto impl = tm.mkTerm(Kind::ITE, {hit, tm.mkTerm(Kind::BITVECTOR_SUB, {a, b}), ref});
  const auto bad = tm.mkTerm(Kind::DISTINCT, {ref, impl});
  const auto out = sampler.run(solver, bad, Effort::Test);
  ASSERT_TRUE(out.mismatch);
  EXPECT_TRUE(out.result.isSat());
  EXPECT_EQ(solver.getValue(a).getBitVectorValue(16), "1234");
  solver.pop();  // the caller owns the live mismatch model
  EXPECT_TRUE(solver.checkSat().isSat());
}

// A value the implementation takes on its own (add_free) is searched with the
// inputs of its cycle, but no input vector is counted for it.
TEST_F(SamplerFixture, FreeImplementationValueIsSearchedButNotCounted) {
  for (const bool windowed : {false, true}) {
    for (const bool differs : {false, true}) {
      Input_sampler one(tm);
      const auto a = variable(4, "a");
      const auto x = variable(40, "x");
      one.add_input(a, 0, "a");
      one.add_free(x, 0);
      EXPECT_EQ(one.input_count(), 1u);
      // Only one value of x is wrong: no random draw hits it.
      const auto hit = tm.mkTerm(Kind::EQUAL, {x, tm.mkBitVector(40, 0x1234567890)});
      const auto bad = differs ? tm.mkTerm(Kind::AND, {hit, tm.mkTerm(Kind::DISTINCT, {a, tm.mkBitVector(4, 0)})}) : tm.mkTerm(Kind::AND, {hit, tm.mkFalse()});
      if (windowed) {
        one.add_output_diff(0, bad);
      }
      const auto out = one.run(solver, bad, Effort::Quick);
      EXPECT_EQ(out.mismatch, differs);
      if (out.mismatch) {
        EXPECT_EQ(solver.getValue(x).getBitVectorValue(16), "1234567890");
        solver.pop();  // the caller owns the live mismatch model
      } else {
        EXPECT_LE(out.report.vectors, out.report.traces + out.report.partial) << "only `a` is an input vector";
      }
    }
  }
}

// A fully pinned step is SIMULATED (term_sim.hpp): every free symbol gets a
// value -- the inputs and also a power-on state symbol the old cube left free,
// which turned each "fully pinned" query into a real search -- and no solver
// query is issued for it. Here the free state symbol `s` is shared by both
// sides through a definitional assertion chain, as the BMC unrolling writes it.
TEST_F(SamplerFixture, PinnedTracesAreSimulatedWithoutSolverQueries) {
  std::vector<cvc5::Term> diffs;
  cvc5::Term state = variable(32, "s0");  // power-on state: not an input
  for (int cyc = 0; cyc < 4; ++cyc) {
    const auto a = variable(32, "a" + std::to_string(cyc));
    const auto st = variable(32, "st" + std::to_string(cyc));
    sampler.add_input(a, cyc, "a");
    solver.assertFormula(tm.mkTerm(Kind::EQUAL, {st, tm.mkTerm(Kind::BITVECTOR_MULT, {state, a})}));
    const auto ref = tm.mkTerm(Kind::BITVECTOR_ADD, {st, a});
    const auto impl = tm.mkTerm(Kind::BITVECTOR_ADD, {a, st});
    const auto diff = tm.mkTerm(Kind::DISTINCT, {ref, impl});
    diffs.push_back(diff);
    sampler.add_output_diff(cyc, diff);
    state = st;
  }
  sampler.set_cycles(4);
  const auto out = sampler.run(solver, tm.mkTerm(Kind::OR, diffs), Effort::Quick);
  EXPECT_FALSE(out.mismatch);
  EXPECT_EQ(out.report.reached, Effort::Quick) << out.reason;
  EXPECT_NE(out.note.find("simulated"), std::string::npos) << out.note;
  EXPECT_LT(out.report.queries, out.report.traces) << "most steps must be simulations, not solver queries";
}

// The constants a design compares an input FIELD against bias the random
// values: a bug behind a 32-bit opcode (one value in 2^32) is hit by a
// simulated trace at once, and the caller's solver re-derives the mismatch
// with every free symbol pinned so its witness path reads a live model.
TEST_F(SamplerFixture, DecodedFieldConstantsReachARareOpcode) {
  std::vector<cvc5::Term> diffs, hits;
  for (int cyc = 0; cyc < 2; ++cyc) {
    const auto inst = variable(48, "inst" + std::to_string(cyc));
    sampler.add_input(inst, cyc, "inst");
    const auto op = tm.mkTerm(tm.mkOp(Kind::BITVECTOR_EXTRACT, {39, 8}), {inst});
    const auto x = tm.mkTerm(tm.mkOp(Kind::BITVECTOR_EXTRACT, {7, 0}), {inst});
    const auto hit = tm.mkTerm(Kind::EQUAL, {op, tm.mkBitVector(32, 0xC0FFEE11u)});
    const auto ref = tm.mkTerm(Kind::ITE, {hit, tm.mkTerm(Kind::BITVECTOR_ADD, {x, x}), x});
    const auto impl = tm.mkTerm(Kind::ITE, {hit, tm.mkTerm(Kind::BITVECTOR_ADD, {x, tm.mkBitVector(8, 1)}), x});
    const auto diff = tm.mkTerm(Kind::DISTINCT, {ref, impl});
    diffs.push_back(diff);
    hits.push_back(hit);
    sampler.add_output_diff(cyc, diff);
  }
  sampler.set_cycles(2);
  const auto out = sampler.run(solver, tm.mkTerm(Kind::OR, diffs), Effort::Test);
  ASSERT_TRUE(out.mismatch) << out.reason << " / " << out.note;
  EXPECT_NE(out.note.find("1 decoded input field(s)"), std::string::npos) << out.note;
  EXPECT_TRUE(out.result.isSat());
  EXPECT_TRUE(solver.getValue(tm.mkTerm(Kind::OR, hits)).getBooleanValue()) << "the witness takes the rare opcode";
  solver.pop();  // the caller owns the live mismatch model
  EXPECT_TRUE(solver.checkSat().isSat());
}

TEST_F(SamplerFixture, ImpossibleAssumptionsNeverCountAsMismatch) {
  // An environment that admits no trace: every query is UNSAT, which is the
  // honest "no mismatch among admitted traces" -- never a refutation.
  const auto a = variable(8, "a");
  sampler.add_input(a);
  solver.assertFormula(tm.mkBoolean(false));
  const auto out = sampler.run(solver, tm.mkTerm(Kind::DISTINCT, {a, a}), Effort::Quick);
  EXPECT_FALSE(out.mismatch);
}

TEST_F(SamplerFixture, TimeoutStopsBeforeTheLevel) {
  const auto a = variable(8, "a");
  sampler.add_input(a);
  const auto out = sampler.run(solver, tm.mkTerm(Kind::DISTINCT, {a, a}), Effort::Long, {}, [] { return true; });
  EXPECT_EQ(out.report.queries, 0u);
  EXPECT_FALSE(out.report.passed());
  EXPECT_EQ(out.reason, "work_budget exhausted");
}

// Timeout during a state lead must not start another query or count the lead.
// The first (simulated) trace finds the lead; the deadline passes before its
// confirmation search starts.
TEST_F(SamplerFixture, TimeoutBeforeLeadConfirmation) {
  const auto a = variable(8, "a");
  sampler.add_input(a);
  sampler.add_state_diff("q", 0, tm.mkTrue());
  int checks = 0;
  int polls = 0;
  const auto out = sampler.run(
      solver, tm.mkFalse(), Effort::Test,
      [&](long long) {
        ++checks;
        return solver.checkSat();
      },
      [&] { return polls++ > 0; });
  EXPECT_EQ(checks, 0);
  EXPECT_EQ(out.report.queries, 0u);
  EXPECT_EQ(out.report.leads, 1u);
  EXPECT_EQ(out.report.vectors, 0u);
  EXPECT_FALSE(out.report.passed());
  EXPECT_EQ(out.reason, "work_budget exhausted");
  EXPECT_TRUE(solver.checkSat().isSat());
}

// A decoded selector must also be exercised through a pipeline, rather than
// independently glitched at every stage. Every selector value is legal here;
// the difference appears only after eight cycles of coherent nonzero input.
TEST_F(SamplerFixture, DecodedSelectorsExerciseDelayedStableInputs) {
  std::vector<cvc5::Term> inputs, conditions;
  for (int cycle = 0; cycle < 8; ++cycle) {
    const auto input = variable(5, "selector" + std::to_string(cycle));
    sampler.add_input(input, cycle, "selector");
    inputs.push_back(input);
    std::vector<cvc5::Term> decode;
    for (uint64_t value = 0; value < 32; ++value) {
      decode.push_back(tm.mkTerm(Kind::EQUAL, {input, tm.mkBitVector(5, value)}));
    }
    conditions.push_back(tm.mkTerm(Kind::OR, decode));
    if (cycle > 0) {
      conditions.push_back(tm.mkTerm(Kind::EQUAL, {input, inputs.front()}));
    }
  }
  conditions.push_back(tm.mkTerm(Kind::DISTINCT, {inputs.front(), tm.mkBitVector(5, 0)}));
  const auto bad = tm.mkTerm(Kind::AND, conditions);
  sampler.add_output_diff(7, bad);
  sampler.set_cycles(8);
  const auto out = sampler.run(solver, bad, Effort::Test);
  ASSERT_TRUE(out.mismatch) << out.reason << " / " << out.note;
  ASSERT_TRUE(out.result.isSat());
  const auto chosen = solver.getValue(inputs.front());
  EXPECT_NE(chosen, tm.mkBitVector(5, 0));
  for (const auto& input : inputs) {
    EXPECT_EQ(solver.getValue(input), chosen);
  }
  solver.pop();
  EXPECT_TRUE(solver.checkSat().isSat());
}

// Watching a large, equivalent state cone must not prevent a small observable
// mismatch from being searched across its pipeline latency.
TEST_F(SamplerFixture, LargeUnobservableStateDoesNotHideDelayedOutput) {
  std::vector<cvc5::Term> noise;
  for (int cycle = 0; cycle < 8; ++cycle) {
    noise.push_back(variable(32, "noise" + std::to_string(cycle)));
    sampler.add_input(noise.back(), cycle, "noise");
  }
  const auto a = variable(32, "a");
  const auto b = variable(32, "b");
  sampler.add_input(a, 0, "a");
  sampler.add_input(b, 1, "b");
  auto large = noise.front();
  for (uint32_t i = 0; i < 26000; ++i) {
    large = tm.mkTerm(Kind::BITVECTOR_ADD, {large, tm.mkBitVector(32, i + 1)});
    large = tm.mkTerm(Kind::BITVECTOR_XOR, {large, noise[i % 5]});
  }
  const auto same = tm.mkTerm(Kind::BITVECTOR_XOR, {tm.mkTerm(Kind::BITVECTOR_XOR, {large, a}), a});
  sampler.add_state_diff("irrelevant", 4, tm.mkTerm(Kind::DISTINCT, {large, same}));
  const auto bad = tm.mkTerm(Kind::EQUAL, {tm.mkTerm(Kind::BITVECTOR_ADD, {a, b}), tm.mkBitVector(32, 0xc0ffee11u)});
  for (int cycle = 0; cycle < 8; ++cycle) {
    sampler.add_output_diff(cycle, cycle == 4 ? bad : tm.mkFalse());
  }
  sampler.set_cycles(8);
  sampler.set_horizon(5);
  const auto out = sampler.run(solver, bad, Effort::Test);
  ASSERT_TRUE(out.mismatch) << out.reason << " / " << out.note;
  EXPECT_TRUE(out.result.isSat());
  EXPECT_TRUE(solver.getValue(bad).getBooleanValue());
  solver.pop();
  EXPECT_TRUE(solver.checkSat().isSat());
}

// The symbols are collected from hash maps: their order must not change which
// trace shows a mismatch, or a refutation would depend on lhd.jobs.
TEST_F(SamplerFixture, DrawsFollowTheSymbolNameNotItsPosition) {
  std::vector<cvc5::Term> inputs;
  for (int i = 0; i < 6; ++i) {
    inputs.push_back(variable(9, "in" + std::to_string(i)));
  }
  const auto rare = [&](size_t i) { return tm.mkTerm(Kind::EQUAL, {inputs[i], tm.mkBitVector(9, 37 + i)}); };
  std::string first;
  for (const bool reversed : {false, true}) {
    Input_sampler one(tm);
    for (size_t k = 0; k < inputs.size(); ++k) {
      one.add_input(inputs[reversed ? inputs.size() - 1 - k : k]);
    }
    one.set_target(4096);
    one.set_simulate_only(true);
    const auto bad = reversed ? tm.mkTerm(Kind::OR, {rare(4), rare(1)}) : tm.mkTerm(Kind::OR, {rare(1), rare(4)});
    const auto out = one.run(solver, bad, Effort::Test);
    ASSERT_TRUE(out.mismatch) << out.reason;
    auto trace = std::to_string(out.report.traces);
    for (const auto& input : inputs) {
      trace += " " + solver.getValue(input).getBitVectorValue(16);
    }
    solver.pop();
    if (!reversed) {
      first = trace;
    } else {
      EXPECT_EQ(trace, first);
    }
  }
}

// The short windows of a refutation run: simulation only, and every run() of a
// sampler draws new traces (a value one run missed is found by a later one).
TEST_F(SamplerFixture, SimulateOnlyRunsDrawNewTracesAndSkipSearches) {
  const auto a = variable(10, "a");
  sampler.add_input(a);
  sampler.set_target(16);
  sampler.set_simulate_only(true);
  // One value of `a`, behind a product: no decoded field gives it away.
  const auto bad = tm.mkTerm(Kind::EQUAL, {tm.mkTerm(Kind::BITVECTOR_MULT, {a, tm.mkBitVector(10, 0x2b5)}), tm.mkBitVector(10, 0x0a7)});
  sampler.add_output_diff(0, bad);
  int misses = 0;
  for (; misses < 1000; ++misses) {
    const auto out = sampler.run(solver, bad, Effort::Test);
    if (out.mismatch) {
      EXPECT_TRUE(solver.getValue(bad).getBooleanValue());
      solver.pop();
      break;
    }
    ASSERT_EQ(out.report.vectors, 16u) << out.reason;
    ASSERT_EQ(out.report.queries, 0u) << "a search ran";
  }
  EXPECT_GT(misses, 0) << "the value is too common for this test";
  EXPECT_LT(misses, 1000) << "every run repeats the same traces";
}

// A miter the simulator cannot evaluate is skipped by a simulate-only run: a
// solver query per trace would cost as much as the confirmation it precedes.
TEST_F(SamplerFixture, SimulateOnlySkipsAMiterOutsideTheFragment) {
  const auto bv8 = tm.mkBitVectorSort(8);
  const auto f = tm.mkConst(tm.mkFunctionSort({bv8}, bv8), "f");
  const auto a = variable(8, "a");
  sampler.add_input(a);
  sampler.set_target(16);
  sampler.set_simulate_only(true);
  const auto bad = tm.mkTerm(Kind::DISTINCT, {tm.mkTerm(Kind::APPLY_UF, {f, a}), a});
  const auto checks = [](long long) -> cvc5::Result { throw std::runtime_error("a solver step ran"); };
  const auto out = sampler.run(solver, bad, Effort::Test, checks);
  EXPECT_TRUE(out.unmodeled);
  EXPECT_FALSE(out.mismatch);
  EXPECT_EQ(out.report.vectors, 0u);
}

// A mismatch cvc5 confirmed by rewriting is read back without another solve:
// getValue is the trace itself, also for memory reads and for symbols the
// mismatch does not depend on, and the next check drops it.
TEST_F(SamplerFixture, ConfirmedTraceIsTheModelOfMemoriesAndUnreadSymbols) {
  Fresh_solver fresh(tm);
  fresh.setLogic("QF_ABV");
  fresh.setOption("produce-models", "true");
  const auto bv8 = tm.mkBitVectorSort(8);
  const auto mem0 = tm.mkConst(tm.mkArraySort(tm.mkBitVectorSort(4), bv8), "mem0");  // free power-on contents
  const auto mem1 = tm.mkConst(mem0.getSort(), "mem1");
  const auto addr = variable(4, "addr"), data = variable(8, "data"), other = variable(4, "other"), unread = variable(8, "unread");
  fresh.assertFormula(tm.mkTerm(Kind::EQUAL, {mem1, tm.mkTerm(Kind::STORE, {mem0, addr, data})}));
  for (const auto& t : {addr, data, other}) {
    sampler.add_input(t);
  }
  const auto read = tm.mkTerm(Kind::SELECT, {mem1, other});
  const auto old = tm.mkTerm(Kind::SELECT, {mem0, other});
  // Shows only when the read misses the write, so its value comes from the free memory.
  const auto miss = tm.mkTerm(Kind::DISTINCT, {addr, other});
  const auto bad = tm.mkTerm(Kind::AND, {miss, tm.mkTerm(Kind::DISTINCT, {read, tm.mkBitVector(8, 0)})});
  const auto checks = [](long long) -> cvc5::Result { throw std::runtime_error("the confirmed trace was solved again"); };
  const auto out = sampler.run(fresh, bad, Effort::Test, checks);
  ASSERT_TRUE(out.mismatch) << out.reason;
  EXPECT_TRUE(out.result.isSat());
  EXPECT_TRUE(fresh.getValue(bad).getBooleanValue());
  EXPECT_TRUE(fresh.getValue(miss).getBooleanValue());
  EXPECT_NE(fresh.getValue(read), tm.mkBitVector(8, 0));
  EXPECT_EQ(fresh.getValue(read), fresh.getValue(old)) << "one value per memory entry";
  EXPECT_EQ(fresh.getValue(tm.mkTerm(Kind::SELECT, {mem1, addr})), fresh.getValue(data)) << "the write is in the model";
  EXPECT_TRUE(fresh.getValue(unread).isBitVectorValue());
  // An entry the trace never read has a value too, through both memories.
  const auto far = tm.mkTerm(Kind::BITVECTOR_NOT, {other});
  EXPECT_TRUE(fresh.getValue(tm.mkTerm(Kind::SELECT, {mem0, far})).isBitVectorValue());
  fresh.pop();
  EXPECT_TRUE(fresh.checkSat().isSat());
  EXPECT_TRUE(fresh.getValue(tm.mkTerm(Kind::EQUAL, {mem1, tm.mkTerm(Kind::STORE, {mem0, addr, data})})).getBooleanValue()) << "a new check, a new model";
}
