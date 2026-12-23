// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backfactor.hpp"

#include <functional>
#include <random>

#include "gtest/gtest.h"

namespace livehd::bsyn {
namespace {
using Signal = usyn::Xsignal;
using Kind = usyn::Xag::Kind;

std::vector<uint64_t> simulate(const usyn::Xag& graph, const std::vector<Signal>& roots) {
  std::vector<uint64_t> value(graph.size());
  std::mt19937_64 random(7);
  std::vector<uint64_t> inputs(graph.input_names().size());
  for (auto& word : inputs) {
    word = random();
  }
  for (uint32_t id = 1; id < graph.size(); ++id) {
    const auto& n = graph.node(id);
    const auto read = [&](Signal x) { return x.inverted ? ~value[x.id] : value[x.id]; };
    value[id] = n.kind == Kind::source     ? inputs[n.source_index]
                : n.kind == Kind::and_gate ? read(n.inputs[0]) & read(n.inputs[1])
                                           : read(n.inputs[0]) ^ read(n.inputs[1]);
  }
  std::vector<uint64_t> out;
  for (const auto root : roots) {
    out.push_back(root.inverted ? ~value[root.id] : value[root.id]);
  }
  return out;
}

size_t gates(const usyn::Xag& graph, const std::vector<Signal>& roots) {
  std::vector<bool> seen(graph.size());
  size_t count = 0;
  std::function<void(uint32_t)> visit = [&](uint32_t id) {
    if (seen[id] || (graph.node(id).kind != Kind::and_gate && graph.node(id).kind != Kind::xor_gate)) {
      return;
    }
    seen[id] = true;
    ++count;
    for (const auto in : graph.node(id).inputs) {
      visit(in.id);
    }
  };
  for (const auto root : roots) {
    visit(root.id);
  }
  return count;
}

// Bit i of a round-robin arbiter: any request ahead of it, in one of two orders that a mask bit selects.
std::vector<Signal> arbiter(usyn::Xag& graph, unsigned n, bool gated) {
  std::vector<Signal> request, mask, roots;
  for (unsigned i = 0; i < n; ++i) {
    request.push_back(graph.input("r" + std::to_string(i)));
  }
  for (unsigned i = 0; i < n; ++i) {
    mask.push_back(graph.input("m" + std::to_string(i)));
  }
  for (unsigned i = 1; i < n; ++i) {
    auto any = graph.constant(false);
    for (unsigned k = 0; k < i; ++k) {
      const auto j = i % 2 ? k : i - 1 - k;  // no common order to hash
      // Two ways to write the same term: a mux of the request and the masked request, or one gate that enables it.
      const auto high = graph.land(request[j], ~mask[j]);
      const auto term = gated ? graph.land(request[j], ~graph.land(mask[j], ~mask[i])) : graph.mux(mask[i], request[j], high);
      any = graph.lor(any, term);
    }
    roots.push_back(any);
  }
  return roots;
}

TEST(Backfactor, OverlappingSumsBehindOneSelectShareTheirLogic) {
  for (const bool gated : {false, true}) {
    usyn::Xag graph;
    auto roots = arbiter(graph, 16, gated);
    const auto before = simulate(graph, roots);
    const auto written = gates(graph, roots);
    usyn::Budget work{10000000};
    EXPECT_GT(split_repeated(graph, roots, work), 8U);
    EXPECT_EQ(simulate(graph, roots), before);
    const auto split = gates(graph, roots);
    EXPECT_LE(split, written);
    EXPECT_GT(share_operands(graph, roots, work), 8U);
    EXPECT_EQ(simulate(graph, roots), before);
    EXPECT_LT(gates(graph, roots), 110U) << "gated " << gated << " written " << written << " split " << split;
    EXPECT_EQ(graph.input_names().size(), 32U);
  }
}

TEST(Backfactor, RandomLogicKeepsItsFunctions) {
  std::mt19937 random(3);
  for (unsigned round = 0; round < 200; ++round) {
    usyn::Xag graph;
    std::vector<Signal> pool{graph.constant(false)};
    for (unsigned i = 0; i < 6; ++i) {
      pool.push_back(graph.input("i" + std::to_string(i)));
    }
    const auto pick = [&] {
      const auto x = pool[random() % pool.size()];
      return random() % 2 ? ~x : x;
    };
    for (unsigned i = 0; i < 60; ++i) {
      const auto a = pick(), b = pick();
      pool.push_back(random() % 3 ? graph.land(a, b) : graph.lxor(a, b));
    }
    std::vector<Signal> roots;
    for (unsigned i = 0; i < 8; ++i) {
      roots.push_back(pick());
    }
    const auto before = simulate(graph, roots);
    usyn::Budget work{10000000};
    split_repeated(graph, roots, work);
    ASSERT_EQ(simulate(graph, roots), before) << round;
    share_operands(graph, roots, work);
    ASSERT_EQ(simulate(graph, roots), before) << round;
    const auto count = gates(graph, roots);
    const auto saved = factor_word(graph, roots, work);
    ASSERT_EQ(simulate(graph, roots), before) << round;
    ASSERT_EQ(gates(graph, roots) + saved, count) << round;
  }
}

TEST(Backfactor, ParityTreesShareOperandsWithTheirInversions) {
  usyn::Xag graph;
  std::vector<Signal> in;
  for (unsigned i = 0; i < 8; ++i) {
    in.push_back(graph.input("i" + std::to_string(i)));
  }
  std::vector<Signal> roots;
  for (unsigned skip = 0; skip < 4; ++skip) {
    auto sum = graph.constant(skip % 2);
    for (unsigned i = 8; i-- > 0;) {
      if (i != skip) {
        sum = graph.lxor(sum, i % 3 ? in[i] : ~in[i]);
      }
    }
    roots.push_back(sum);
  }
  const auto before = simulate(graph, roots);
  const auto written = gates(graph, roots);
  usyn::Budget work{10000000};
  EXPECT_GT(share_operands(graph, roots, work), 0U);
  EXPECT_EQ(simulate(graph, roots), before);
  EXPECT_LE(gates(graph, roots), written);
}
}  // namespace
}  // namespace livehd::bsyn
