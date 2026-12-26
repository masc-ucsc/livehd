// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "and_rewrite.hpp"

#include <algorithm>
#include <array>
#include <random>
#include <string>
#include <utility>

#include "gtest/gtest.h"

namespace livehd::xag {
namespace {
constexpr uint32_t max_inputs = 10;
using Bits = std::array<uint64_t, (1U << max_inputs) / 64>;

// The value of every output for all assignments of up to ten inputs.
std::vector<Bits> tables(const Xag& g, std::span<const Xsignal> outputs) {
  EXPECT_LE(g.input_names().size(), max_inputs);
  std::vector<Bits> values(g.size(), Bits{});
  const auto word = [&](Xsignal s, size_t w) { return s.inverted ? ~values[s.id][w] : values[s.id][w]; };
  for (Id id = 1; id < g.size(); ++id) {
    const auto& n = g.node(id);
    for (size_t w = 0; w < Bits{}.size(); ++w) {
      if (n.kind == Xag::Kind::source) {
        values[id][w] = input_word(n.source_index, w);
      } else {
        const auto a = word(n.inputs[0], w), b = word(n.inputs[1], w);
        values[id][w] = n.kind == Xag::Kind::and_gate ? a & b : a ^ b;
      }
    }
  }
  std::vector<Bits> out(outputs.size());
  for (size_t i = 0; i < outputs.size(); ++i) {
    for (size_t w = 0; w < Bits{}.size(); ++w) {
      out[i][w] = word(outputs[i], w);
    }
  }
  return out;
}

struct Design {
  Xag graph;
  std::vector<Xsignal> outputs;
};

// Runs the rewriter and checks what must hold for every graph.
Residual_result rewrite(const Design& design, const Rewrite_options& options = {}, uint64_t credits = unlimited_work) {
  Budget work{credits};
  auto result = rewrite_ands(design.graph, design.outputs, options, work);
  if (!result.network) {
    EXPECT_NE(result.status, Status::feasible);
    return result;
  }
  EXPECT_EQ(result.status, Status::feasible);
  const auto& [graph, outputs, cost] = *result.network;
  EXPECT_EQ(graph.input_names(), design.graph.input_names());
  EXPECT_EQ(tables(graph, outputs), tables(design.graph, design.outputs));
  uint64_t gates = 0;
  for (Id id = 1; id < graph.size(); ++id) {
    EXPECT_NE(graph.node(id).kind, Xag::Kind::xor_gate);
    gates += graph.node(id).kind == Xag::Kind::and_gate;
  }
  EXPECT_EQ(cost, gates);
  EXPECT_EQ(result.report.cost_after, gates);
  EXPECT_LE(result.report.cost_after, result.report.cost_before);
  if (options.keep_depth) {
    const auto start = expand_xors(design.graph, design.outputs, options.max_nodes, work);
    EXPECT_TRUE(start);
    for (size_t i = 0; start && i < outputs.size(); ++i) {
      EXPECT_LE(graph.node(outputs[i].id).level, start->graph.node(start->outputs[i].id).level) << "output " << i;
    }
  }
  return result;
}

Design random_design(uint32_t seed, uint32_t inputs, uint32_t gates) {
  std::mt19937 random(seed);
  Design out;
  std::vector<Xsignal> signals;
  for (uint32_t i = 0; i < inputs; ++i) {
    signals.push_back(out.graph.input("i" + std::to_string(i)));
  }
  const auto pick = [&] {
    const auto s = signals[random() % signals.size()];
    return random() % 2 != 0 ? ~s : s;
  };
  for (uint32_t i = 0; i < gates; ++i) {
    signals.push_back(random() % 4 == 0 ? out.graph.lxor(pick(), pick()) : out.graph.land(pick(), pick()));
  }
  for (uint32_t i = 0; i < 12; ++i) {
    out.outputs.push_back(pick());
  }
  return out;
}

// The AND of the first k inputs for every k, in as few levels as possible.
std::vector<Xsignal> prefixes(Xag& g, std::span<const Xsignal> inputs) {
  if (inputs.size() == 1) {
    return {inputs[0]};
  }
  const auto half = inputs.size() / 2;
  auto out = prefixes(g, inputs.first(half));
  const auto low = out.back();
  for (const auto high : prefixes(g, inputs.subspan(half))) {
    out.push_back(g.land(low, high));
  }
  return out;
}
}  // namespace

TEST(And_rewrite, KeepsTheFunctionsOfRandomLogic) {
  uint64_t before = 0, after = 0;
  for (uint32_t seed = 0; seed < 60; ++seed) {
    const auto result = rewrite(random_design(seed, 5 + seed % 6, 20 + 3 * seed));
    ASSERT_TRUE(result.network) << seed;
    before += result.report.cost_before;
    after += result.report.cost_after;
  }
  EXPECT_LT(after * 10, before * 7);
}

TEST(And_rewrite, AFastPrefixNetworkBecomesAChain) {
  Design design;
  std::vector<Xsignal> inputs;
  for (uint32_t i = 0; i < 10; ++i) {
    inputs.push_back(design.graph.input("i" + std::to_string(i)));
  }
  design.outputs = prefixes(design.graph, inputs);
  const auto result = rewrite(design);
  EXPECT_GT(result.report.cost_before, 9U);
  EXPECT_EQ(result.report.cost_after, 9U);  // one gate for each function that is not an input
}

TEST(And_rewrite, KeepsTheDepthWhenAsked) {
  uint64_t before = 0, after = 0, any = 0;
  for (uint32_t seed = 0; seed < 60; ++seed) {
    auto design = random_design(seed, 5 + seed % 6, 20 + 3 * seed);
    // Half of the designs read some inputs late.
    std::vector<uint32_t> levels(design.graph.input_names().size());
    for (size_t i = seed % 2; i < levels.size(); i += 3) {
      levels[i] = seed % 4 < 2 ? 0 : 7;
    }
    design.graph.arrive(levels);
    const auto result = rewrite(design, {.keep_depth = true});
    ASSERT_TRUE(result.network) << seed;
    before += result.report.cost_before;
    after += result.report.cost_after;
    any += rewrite(design).report.cost_after;
  }
  EXPECT_LT(after * 10, before * 8);
  EXPECT_LT(any, after);
}

TEST(And_rewrite, AFastPrefixNetworkStaysFastWhenAsked) {
  Design design;
  std::vector<Xsignal> inputs;
  for (uint32_t i = 0; i < 8; ++i) {
    inputs.push_back(design.graph.input("i" + std::to_string(i)));
  }
  design.outputs = prefixes(design.graph, inputs);
  const auto result = rewrite(design, {.keep_depth = true});
  ASSERT_TRUE(result.network);
  EXPECT_EQ(result.network->graph.node(result.network->outputs.back().id).level, 3U);
  EXPECT_GT(result.report.cost_after, 7U);  // the chain has one gate for each function that is not an input
  EXPECT_LE(result.report.cost_after, result.report.cost_before);
}

// A chain that computes nothing makes every output look deep. The rest of their logic must not become as deep as it.
TEST(And_rewrite, ARedundantChainDoesNotSlowTheLogicBesideIt) {
  Design design;
  auto& g = design.graph;
  std::vector<Xsignal> inputs;
  for (uint32_t i = 0; i < 8; ++i) {
    inputs.push_back(g.input("i" + std::to_string(i)));
  }
  const auto select = g.input("select");
  auto valid = g.input("valid");
  for (uint32_t i = 0; i < 20; ++i) {
    valid = ~g.land(~g.land(valid, select), ~g.land(valid, ~select));  // the same value either way
  }
  for (const auto all : prefixes(g, inputs)) {
    design.outputs.push_back(g.land(all, valid));
  }
  const auto result = rewrite(design, {.keep_depth = true});
  ASSERT_TRUE(result.network);
  for (const auto output : result.network->outputs) {
    EXPECT_LE(result.network->graph.node(output.id).level, 5U);
  }
}

// Neither output is built before the other, so each has to see the gates of the other one.
TEST(And_rewrite, SharesBetweenOutputsOfTheSameLevel) {
  Design design;
  auto& g = design.graph;
  const auto a = g.input("a"), b = g.input("b"), c = g.input("c"), d = g.input("d");
  design.outputs = {g.land(g.land(a, b), c), g.land(g.land(b, d), a), g.land(g.land(c, d), g.land(a, b))};
  const auto result = rewrite(design);
  EXPECT_EQ(result.report.cost_before, 6U);
  EXPECT_EQ(result.report.cost_after, 4U);
}

TEST(And_rewrite, FactorsAConeThatNoFourInputCutCovers) {
  // The six products of (a | b | c) & (d | e), one gate chain each.
  Design design;
  auto& g = design.graph;
  std::array<Xsignal, 5> in{};
  for (uint32_t i = 0; i < in.size(); ++i) {
    in[i] = g.input("i" + std::to_string(i));
  }
  auto sum = g.constant(false);
  for (const auto& [x, y] : {
           std::pair{0, 3},
           {1, 4},
           {2, 3},
           {0, 4},
           {1, 3},
           {2, 4}
  }) {
    sum = g.lor(sum, g.land(in[x], in[y]));
  }
  design.outputs = {~sum};
  const auto result = rewrite(design);
  EXPECT_EQ(result.report.cost_before, 11U);
  EXPECT_EQ(result.report.cost_after, 4U);
}

// Chains far deeper than any call stack, also two of them that turn out to be the same.
TEST(And_rewrite, HandlesVeryDeepLogic) {
  Design design;
  auto& g = design.graph;
  std::array<Xsignal, 6> in{};
  for (uint32_t i = 0; i < in.size(); ++i) {
    in[i] = g.input("i" + std::to_string(i));
  }
  auto x = g.land(in[0], in[1]), y = g.land(in[0], g.lor(in[1], g.land(~in[0], in[2]))), z = in[5];
  std::mt19937 random(5);
  for (uint32_t i = 0; i < 40000; ++i) {
    const auto a = in[random() % 4], b = in[random() % 4];
    const bool sum = random() % 2 != 0;
    x = sum ? g.lor(x, g.land(a, b)) : ~g.land(x, g.lor(a, ~b));
    y = sum ? g.lor(y, g.land(a, b)) : ~g.land(y, g.lor(a, ~b));
    z = g.land(z, g.lor(in[4], i % 2 != 0 ? x : ~y));
  }
  design.outputs = {x, y, z};
  const auto result = rewrite(design);
  ASSERT_TRUE(result.network);
  EXPECT_LT(result.report.cost_after * 100, result.report.cost_before);
}

TEST(And_rewrite, ConstantsInputsAndRepeatedOutputs) {
  Design design;
  auto& g = design.graph;
  const auto a = g.input("a"), b = g.input("b");
  g.input("unused");
  const auto both = g.land(a, b);
  design.outputs = {g.constant(true), ~a, both, both, ~both, g.land(both, ~g.land(a, ~b)), g.land(~both, g.land(a, b))};
  const auto result = rewrite(design);
  EXPECT_EQ(result.report.cost_after, 1U);
  Design empty;
  EXPECT_EQ(rewrite(empty).report.cost_after, 0U);
}

TEST(And_rewrite, IsDeterministicAndRespectsItsBudgets) {
  const auto design = random_design(7, 10, 400);
  const auto full = rewrite(design);
  ASSERT_TRUE(full.network);
  const auto same = rewrite(design);
  EXPECT_EQ(same.report.candidates, full.report.candidates);
  EXPECT_EQ(same.network->outputs, full.network->outputs);
  EXPECT_FALSE(full.report.exhausted);

  // A pass without work left copies the rest of the graph.
  Rewrite_options options;
  options.sweep_work = 2000;
  const auto part = rewrite(design, options);
  ASSERT_TRUE(part.network);
  EXPECT_TRUE(part.report.exhausted);
  EXPECT_EQ(part.report.limits, std::vector<std::string>{"rewrite pass work"});
  EXPECT_GT(part.report.cost_after, full.report.cost_after);
  options = {};
  options.node_work = 20;
  EXPECT_EQ(rewrite(design, options).report.limits, std::vector<std::string>{"rewrite node work"});
  options = {};
  options.max_nodes = 700;
  EXPECT_EQ(rewrite(design, options).report.limits, std::vector<std::string>{"rewrite node limit"});

  // The caller's budget may end anywhere.
  for (uint64_t credits = 1; credits < 40000000; credits = credits * 3 + 1) {
    const auto any = rewrite(design, {}, credits);
    EXPECT_TRUE(any.network || any.status == Status::search_exhausted) << credits;
  }
  // Enough to copy the input but too little to pay for the first pass.
  Design tiny;
  const auto a = tiny.graph.input("a"), b = tiny.graph.input("b");
  tiny.outputs = {tiny.graph.land(a, b)};
  const auto limited = rewrite(tiny, {}, 30);
  ASSERT_TRUE(limited.network);
  EXPECT_TRUE(limited.report.exhausted);
  EXPECT_EQ(limited.report.limits, std::vector<std::string>{"rewrite work budget"});
  Budget refused{unlimited_work, false, [] { return false; }};
  EXPECT_FALSE(rewrite_ands(design.graph, design.outputs, {}, refused).network);
}

TEST(And_rewrite, RefusesInvalidRequests) {
  const auto design = random_design(3, 4, 10);
  for (const auto member : {&Rewrite_options::cuts, &Rewrite_options::cone_inputs, &Rewrite_options::cone_nodes, &Rewrite_options::cone_cubes,
                            &Rewrite_options::gain_share, &Rewrite_options::max_nodes}) {
    Rewrite_options options;
    options.*member = 0;
    EXPECT_EQ(rewrite(design, options).status, Status::invalid);
  }
  Rewrite_options options;
  options.cone_inputs = 13;
  EXPECT_EQ(rewrite(design, options).status, Status::invalid);
  Budget work{1000};
  EXPECT_EQ(rewrite_ands(design.graph, std::vector<Xsignal>{{1000}}, {}, work).status, Status::invalid);
}
}  // namespace livehd::xag
