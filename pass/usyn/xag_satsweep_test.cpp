// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "xag_satsweep.hpp"

#include <random>

#include "cmos_cleanup.hpp"
#include "gtest/gtest.h"

namespace livehd::usyn {
namespace {
std::vector<bool> evaluate(const Xag& graph, std::span<const Xsignal> outputs, uint32_t assignment) {
  std::vector<bool> values(graph.size());
  const auto value = [&](Xsignal s) { return values[s.id] != s.inverted; };
  for (Id id = 1; id < graph.size(); ++id) {
    const auto& n = graph.node(id);
    if (n.kind == Xag::Kind::source) {
      values[id] = (assignment >> n.source_index) & 1;
    } else if (n.kind == Xag::Kind::and_gate) {
      values[id] = value(n.inputs[0]) && value(n.inputs[1]);
    } else if (n.kind == Xag::Kind::xor_gate) {
      values[id] = value(n.inputs[0]) != value(n.inputs[1]);
    }
  }
  std::vector<bool> result;
  for (auto output : outputs) {
    result.push_back(value(output));
  }
  return result;
}
void equivalent(const Xag& graph, std::span<const Xsignal> outputs, const Sat_sweep_result& result) {
  ASSERT_EQ(result.status, Status::feasible);
  ASSERT_EQ(graph.input_names(), result.graph.input_names());
  ASSERT_EQ(outputs.size(), result.outputs.size());
  ASSERT_LE(graph.input_names().size(), 12U);
  for (uint32_t x = 0; x < (1U << graph.input_names().size()); ++x) {
    ASSERT_EQ(evaluate(graph, outputs, x), evaluate(result.graph, result.outputs, x)) << x;
  }
  // Every source first, in its original order (callers bind ports by position).
  for (size_t i = 0; i < graph.input_names().size(); ++i) {
    ASSERT_EQ(result.graph.node(static_cast<Id>(i + 1)).kind, Xag::Kind::source);
    ASSERT_EQ(result.graph.node(static_cast<Id>(i + 1)).source_index, i);
  }
}
size_t gates(const Xag& g) {
  size_t count = 0;
  for (Id id = 1; id < g.size(); ++id) {
    count += g.node(id).kind == Xag::Kind::and_gate || g.node(id).kind == Xag::Kind::xor_gate;
  }
  return count;
}
Sat_sweep_result sweep(const Xag& g, std::span<const Xsignal> outputs, Sat_sweep_options options = {}) {
  Budget work{100000000};
  return sat_sweep_xag(g, outputs, options, work);
}
}  // namespace

TEST(XagSatSweep, MergesEquivalentAndComplementaryStructures) {
  Xag g;
  auto a = g.input("a"), b = g.input("b"), c = g.input("c"), d = g.input("d");
  // a & (b | c) == (a & b) | (a & c)
  const auto f1 = g.land(a, g.lor(b, c));
  const auto f2 = g.lor(g.land(a, b), g.land(a, c));
  // XOR from ANDs == XOR gate, and its complement (XNOR from ANDs)
  const auto x1 = g.lxor(c, d);
  const auto x2 = g.lor(g.land(c, ~d), g.land(~c, d));
  const auto x3 = g.lor(g.land(c, d), g.land(~c, ~d));
  // mux built two ways
  const auto m1 = g.mux(a, b, d);
  const auto m2 = g.lor(g.land(a, b), g.land(~a, d));
  // a constant hidden behind two levels: (a & b) & (~a & c)
  const auto k = g.land(g.land(a, b), g.land(~a, c));
  const std::vector<Xsignal> outputs{f1, f2, x1, x2, x3, m1, m2, k};
  const auto r = sweep(g, outputs);
  equivalent(g, outputs, r);
  EXPECT_GT(r.candidates, 0U);
  EXPECT_EQ(r.merged, 3U);  // f2, x2, x3; m2 (level 2) never moves onto the deeper XOR-form mux m1 (level 3)
  EXPECT_GE(r.deeper, 1U);
  EXPECT_EQ(r.constants, 1U);
  EXPECT_EQ(r.outputs[7].id, 0U);  // proven constant false
  EXPECT_EQ(r.outputs[0].id, r.outputs[1].id);
  EXPECT_EQ(r.outputs[2].id, r.outputs[3].id);
  EXPECT_EQ(r.outputs[3], ~r.outputs[4]);
  EXPECT_LT(gates(r.graph), gates(g));
  EXPECT_FALSE(r.limited);
}

TEST(XagSatSweep, NeverMergesIntoADeeperRepresentative) {
  Xag g;
  auto a = g.input("a"), b = g.input("b"), c = g.input("c"), d = g.input("d"), e = g.input("e"), f = g.input("f");
  // The ripple form first (lower ids, level 5), then the balanced form (level 3).
  const auto chain = g.land(g.land(g.land(g.land(g.land(a, b), c), d), e), f);
  const auto balanced = g.land(g.land(g.land(a, b), g.land(c, d)), g.land(e, f));
  ASSERT_GT(g.node(chain.id).level, g.node(balanced.id).level);
  const std::vector<Xsignal> outputs{balanced, chain};
  const auto r = sweep(g, outputs);
  equivalent(g, outputs, r);
  // The balanced root keeps its depth; the deeper chain may move onto it.
  EXPECT_LE(r.graph.node(r.outputs[0].id).level, g.node(balanced.id).level);
  EXPECT_LE(r.graph.node(r.outputs[1].id).level, g.node(chain.id).level);
  EXPECT_GT(r.deeper, 0U);
}

TEST(XagSatSweep, BailsOutWithoutCandidates) {
  Xag g;
  auto a = g.input("a"), b = g.input("b"), c = g.input("c"), unused = g.input("unused");
  (void)unused;
  const auto f = g.lxor(g.land(a, b), c);
  const std::vector<Xsignal> outputs{f, ~a};
  const auto r = sweep(g, outputs);
  equivalent(g, outputs, r);
  EXPECT_EQ(r.candidates, 0U);
  EXPECT_EQ(r.sat_calls, 0U);
  EXPECT_EQ(r.graph.input_names().size(), 4U);
}

// Random XAGs with duplicated logic rebuilt through De Morgan / distribution:
// every result is exhaustively equivalent, deterministic, and never deeper.
TEST(XagSatSweep, RandomNetworksStayEquivalentAndDeterministic) {
  for (uint32_t trial = 0; trial < 12; ++trial) {
    std::mt19937 rng(1234 + trial);
    Xag g;
    std::vector<Xsignal> pool;
    for (uint32_t i = 0; i < 10; ++i) {
      pool.push_back(g.input("i" + std::to_string(i)));
    }
    const auto pick = [&] {
      auto s = pool[rng() % pool.size()];
      return (rng() & 1) ? ~s : s;
    };
    for (uint32_t i = 0; i < 120; ++i) {
      const auto x = pick(), y = pick(), z = pick();
      switch (rng() % 5) {
        case 0 : pool.push_back(g.land(x, y)); break;
        case 1 : pool.push_back(g.lxor(x, y)); break;
        case 2 : pool.push_back(g.mux(x, y, z)); break;
        case 3 : pool.push_back(g.lor(g.land(x, y), g.land(x, z))); break;  // == x & (y | z)
        default: pool.push_back(g.land(x, g.lor(y, z))); break;
      }
    }
    std::vector<Xsignal> outputs(pool.end() - 16, pool.end());
    const auto r1 = sweep(g, outputs);
    equivalent(g, outputs, r1);
    const auto r2 = sweep(g, outputs);
    ASSERT_EQ(r1.graph.size(), r2.graph.size());
    ASSERT_EQ(r1.outputs, r2.outputs);
    for (Id id = 0; id < r1.graph.size(); ++id) {
      ASSERT_EQ(r1.graph.node(id).inputs, r2.graph.node(id).inputs);
    }
    EXPECT_EQ(r1.merged, r2.merged);
    EXPECT_LE(gates(r1.graph), gates(g));
    for (size_t i = 0; i < outputs.size(); ++i) {
      EXPECT_LE(r1.graph.node(r1.outputs[i].id).level, g.node(outputs[i].id).level);
    }
  }
}

TEST(XagSatSweep, CapsAndBudgetsKeepTheNetworkComplete) {
  std::mt19937 rng(77);
  Xag g;
  std::vector<Xsignal> pool;
  for (uint32_t i = 0; i < 8; ++i) {
    pool.push_back(g.input("i" + std::to_string(i)));
  }
  for (uint32_t i = 0; i < 200; ++i) {
    auto x = pool[rng() % pool.size()], y = pool[rng() % pool.size()], z = pool[rng() % pool.size()];
    pool.push_back((rng() & 1) ? g.lor(g.land(x, y), g.land(x, ~z)) : g.land(x, g.lor(y, ~z)));
  }
  std::vector<Xsignal> outputs(pool.end() - 20, pool.end());
  Sat_sweep_options one;
  one.max_calls = 1;
  const auto capped = sweep(g, outputs, one);
  equivalent(g, outputs, capped);
  EXPECT_LE(capped.sat_calls, 1U);
  EXPECT_TRUE(capped.limited);

  // A budget too small to finish refuses (no partial graph) and never overspends.
  Budget tiny{50};
  const auto refused = sat_sweep_xag(g, outputs, {}, tiny);
  EXPECT_EQ(refused.status, Status::search_exhausted);
  EXPECT_EQ(refused.graph.size(), 1U);
  EXPECT_LE(tiny.consumed, 50U);

  Sat_sweep_options invalid;
  invalid.conflicts = 0;
  EXPECT_EQ(sweep(g, outputs, invalid).status, Status::invalid);
}

TEST(XagSatSweep, ResidualHelperAcceptsOnlySmallerNotDeeperNetworks) {
  install_sat_sweep();
  ASSERT_EQ(sat_sweep_provider().load(), &sat_sweep_xag);
  Xag g;
  auto a = g.input("a"), b = g.input("b"), c = g.input("c");
  Residual_network network;
  network.outputs = {
      {g.land(a, g.lor(b, c)), false},
      {g.lor(g.land(a, b), g.land(a, c)), false},
      {~c, false}
  };
  network.graph = g;
  Residual_options options;
  options.sat_sweep = true;
  Residual_report report;
  Budget search{100000000};
  ASSERT_TRUE(sat_sweep_residual(network, options, search, report));
  EXPECT_GT(report.sat_sweep_merged, 0U);
  EXPECT_GT(report.sat_sweep_calls, 0U);
  EXPECT_EQ(network.outputs[0].signal.id, network.outputs[1].signal.id);
  std::vector<Xsignal> before, after;
  for (const auto& o : network.outputs) {
    after.push_back(o.signal);
  }
  before = {g.land(a, g.lor(b, c)), g.lor(g.land(a, b), g.land(a, c)), ~c};
  for (uint32_t x = 0; x < 8; ++x) {
    EXPECT_EQ(evaluate(g, before, x), evaluate(network.graph, after, x));
  }
  EXPECT_EQ(report.cost_after, 2U * options.and_cost);
}

// The pass.usyn.sat_sweep hook of the final CMOS cleanup: it runs before the
// cleanup's admission, so a region whose search remainder is spent still gets
// the sweep, with its ports rebound by source position.
TEST(XagSatSweep, CmosCleanupPublishesTheSweepEvenWithoutSearchCredits) {
  install_sat_sweep();
  Xag_region region;
  auto x = region.graph.input("x"), q = region.graph.input("q"), a = region.graph.input("a");
  // Gates first, so the sources are not at ids 1..3 of a fresh rebuild order.
  const auto f1 = region.graph.land(a, region.graph.lor(x, q));
  const auto f2 = region.graph.lor(region.graph.land(a, x), region.graph.land(a, q));
  region.inputs = {x, a};
  region.state = {
      {"r", '0', q, f2}
  };
  region.outputs = {
      {"o1", f1},
      {"o2", f2}
  };
  region.status = Status::feasible;
  Residual_options options;
  options.sat_sweep = true;
  for (const uint64_t credits : {uint64_t{0}, uint64_t{100000000}}) {
    Budget search{credits};
    const auto r = clean_cmos_expansion(region, options, search);
    ASSERT_NE(r.status, Status::invalid) << r.reason;
    ASSERT_TRUE(r.region.has_value()) << credits;
    const auto& out = *r.region;
    EXPECT_GT(r.report.sat_sweep_merged, 0U);
    ASSERT_EQ(out.inputs.size(), 2U);
    ASSERT_EQ(out.state.size(), 1U);
    EXPECT_EQ(out.graph.node(out.inputs[0].id).source_index, 0U);   // x
    EXPECT_EQ(out.graph.node(out.inputs[1].id).source_index, 2U);   // a
    EXPECT_EQ(out.graph.node(out.state[0].q.id).source_index, 1U);  // q
    EXPECT_EQ(out.outputs[0].signal, out.outputs[1].signal);
    std::vector<Xsignal> before{f1, f2, f2}, after{out.outputs[0].signal, out.outputs[1].signal, out.state[0].d};
    for (uint32_t v = 0; v < 8; ++v) {
      EXPECT_EQ(evaluate(region.graph, before, v), evaluate(out.graph, after, v)) << v;
    }
  }
  // Off: the cleanup never consults the provider and reports no sweep.
  Residual_options off;
  Budget search{100000000};
  const auto r = clean_cmos_expansion(region, off, search);
  EXPECT_EQ(r.report.sat_sweep_calls, 0U);
  EXPECT_EQ(r.report.sat_sweep_work, 0U);
}
}  // namespace livehd::usyn
