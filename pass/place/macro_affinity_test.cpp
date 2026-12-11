// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "macro_affinity.hpp"

#include <stdexcept>
#include <vector>

#include "gtest/gtest.h"

namespace {
using livehd::placement::Affinity_kind;
using livehd::placement::Macro_affinity_options;
using livehd::placement::Macro_affinity_report;
namespace dp = DreamPlace::native;

constexpr auto M = Affinity_kind::macro;
constexpr auto L = Affinity_kind::logic;
constexpr auto R = Affinity_kind::reg;
constexpr auto I = Affinity_kind::io;
constexpr auto B = Affinity_kind::blocked;

// A design with one node per role and the given nets (node lists, driver first).
dp::Design design(size_t nodes, const std::vector<std::vector<int>>& nets) {
  dp::Design d;
  d.num_movable = static_cast<int>(nodes);
  d.node_x.assign(nodes, 0);
  d.node_y.assign(nodes, 0);
  d.node_size_x.assign(nodes, 1);
  d.node_size_y.assign(nodes, 1);
  for (const auto& net : nets) {
    for (int node : net) {
      d.flat_net2pin.push_back(static_cast<int>(d.pin2node.size()));
      d.pin2net.push_back(static_cast<int>(d.net_weights.size()));
      d.pin2node.push_back(node);
      d.pin_offset_x.push_back(0);
      d.pin_offset_y.push_back(0);
    }
    d.flat_net2pin_start.push_back(static_cast<int>(d.pin2node.size()));
    d.net_weights.push_back(1);
    d.net_mask.push_back(1);
  }
  return d;
}

Macro_affinity_options uncapped() {
  Macro_affinity_options o;
  o.enabled = true;
  o.max_share = 0;
  return o;
}

Macro_affinity_report run(const dp::Design& d, const std::vector<Affinity_kind>& kind, const Macro_affinity_options& o = uncapped(),
                          const std::vector<std::uint8_t>& undirected = {}) {
  return livehd::placement::macro_affinity(d, kind, undirected, o);
}

TEST(MacroAffinity, DirectNetIsOneBit) {
  const auto r = run(design(2,
                            {
                                {0, 1}
  }),
                     {M, M});
  ASSERT_EQ(r.pairs.size(), 1u);
  EXPECT_EQ(r.pairs[0].first, 0);
  EXPECT_EQ(r.pairs[0].second, 1);
  EXPECT_EQ(r.pairs[0].stages, 0);
  EXPECT_EQ(r.pairs[0].hops, 1);
  EXPECT_DOUBLE_EQ(r.pairs[0].bits, 1);
  EXPECT_DOUBLE_EQ(r.pairs[0].weight, 1);
  EXPECT_EQ(r.real_nets, 1);
}

TEST(MacroAffinity, CombinationalChainDecaysWithHops) {
  // 0 -> 2 -> 3 -> 1
  const auto r = run(design(4,
                            {
                                {0, 2},
                                {2, 3},
                                {3, 1}
  }),
                     {M, M, L, L});
  ASSERT_EQ(r.pairs.size(), 1u);
  EXPECT_EQ(r.pairs[0].hops, 3);
  EXPECT_EQ(r.pairs[0].stages, 0);
  EXPECT_DOUBLE_EQ(r.pairs[0].bits, 4. / 6.);
}

TEST(MacroAffinity, RegisterStartsAStage) {
  // 0 -> reg 2 -> 1
  auto r = run(design(3,
                      {
                          {0, 2},
                          {2, 1}
  }),
               {M, M, R});
  ASSERT_EQ(r.pairs.size(), 1u);
  EXPECT_EQ(r.pairs[0].stages, 1);
  EXPECT_EQ(r.pairs[0].hops, 2);
  EXPECT_DOUBLE_EQ(r.pairs[0].bits, .5 * 4. / 5.);
  auto o = uncapped();
  o.max_stages = 0;
  r = run(design(3,
                 {
                     {0, 2},
                     {2, 1}
  }),
          {M, M, R}, o);
  EXPECT_TRUE(r.pairs.empty());
}

TEST(MacroAffinity, HopBudgetIsPerStage) {
  // 0 -> 2 -> 3 -> 4 -> 1, three nets inside the stage before the macro
  const auto d = design(5, {
                               {0, 2},
                               {2, 3},
                               {3, 4},
                               {4, 1}
  });
  auto o = uncapped();
  o.max_hops = 3;  // cells at in-stage hops 1 and 2 expand; the one at hop 3 does not
  EXPECT_TRUE(run(d, {M, M, L, L, L}, o).pairs.empty());
  o.max_hops = 4;
  EXPECT_EQ(run(d, {M, M, L, L, L}, o).pairs.size(), 1u);
  // A register between resets the budget: 0 -> 2 -> reg 3 -> 4 -> 1
  o.max_hops = 3;
  EXPECT_EQ(run(d, {M, M, L, R, L}, o).pairs.size(), 1u);
}

TEST(MacroAffinity, NeverThroughAnotherMacro) {
  // 0 -> 2 (macro) -> 1
  const auto r = run(design(3,
                            {
                                {0, 2},
                                {2, 1}
  }),
                     {M, M, M});
  ASSERT_EQ(r.pairs.size(), 2u);
  EXPECT_EQ(r.pairs[0].first, 0);
  EXPECT_EQ(r.pairs[0].second, 2);
  EXPECT_EQ(r.pairs[1].first, 1);
  EXPECT_EQ(r.pairs[1].second, 2);
}

TEST(MacroAffinity, SkipsIoBlockedAndBroadcastNets) {
  // net with an IO pin, a blocked cell in the path, and a 9-pin broadcast
  EXPECT_TRUE(run(design(3,
                         {
                             {0, 1, 2}
  }),
                  {M, M, I})
                  .pairs.empty());
  EXPECT_TRUE(run(design(3,
                         {
                             {0, 2},
                             {2, 1}
  }),
                  {M, M, B})
                  .pairs.empty());
  const auto d = design(9, {
                               {0, 1, 2, 3, 4, 5, 6, 7, 8}
  });
  auto o = uncapped();
  o.max_fanout = 8;
  EXPECT_TRUE(run(d, {M, M, L, L, L, L, L, L, L}, o).pairs.empty());
  o.max_fanout = 9;
  EXPECT_EQ(run(d, {M, M, L, L, L, L, L, L, L}, o).pairs.size(), 1u);
}

TEST(MacroAffinity, InactiveNetsAreIgnored) {
  auto d = design(2, {
                         {0, 1}
  });
  d.net_mask[0] = 0;
  const auto r = run(d, {M, M});
  EXPECT_TRUE(r.pairs.empty());
  EXPECT_EQ(r.real_nets, 0);
}

TEST(MacroAffinity, DirectionsAndBusBitsAdd) {
  // eight bits 0 -> 1 and one bit 1 -> 0
  std::vector<std::vector<int>> nets(8, {0, 1});
  nets.push_back({1, 0});
  auto r = run(design(2, nets), {M, M});
  ASSERT_EQ(r.pairs.size(), 1u);
  EXPECT_EQ(r.pairs[0].nets, 9);
  EXPECT_DOUBLE_EQ(r.pairs[0].bits, 9);
  auto o = uncapped();
  o.bit_cap = 4;
  o.weight = .5;
  r = run(design(2, nets), {M, M}, o);
  EXPECT_DOUBLE_EQ(r.pairs[0].bits, 4);
  EXPECT_DOUBLE_EQ(r.pairs[0].weight, 2);
}

TEST(MacroAffinity, ShareCapsTheTotal) {
  // Two real macro nets; the register path adds pairs worth more than half of them.
  const auto d = design(4, {
                               {0, 1},
                               {0, 2},
                               {2, 3},
                               {3, 1}
  });
  auto o = uncapped();
  o.weight = 10;
  o.max_share = .5;
  const auto r = run(d, {M, M, L, L}, o);
  ASSERT_EQ(r.pairs.size(), 1u);
  EXPECT_EQ(r.real_nets, 3);
  EXPECT_NEAR(r.total_weight, 1.5, 1e-12);
  EXPECT_LT(r.scale, 1);
}

TEST(MacroAffinity, UndirectedNetsDriveFromEveryPin) {
  // The net lists the target first; only an undirected flag lets the trace from 0 cross it.
  const auto d = design(2, {
                               {1, 0}
  });
  auto r = run(d, {M, M}, uncapped(), {0});
  ASSERT_EQ(r.pairs.size(), 1u);  // found from 1's trace
  EXPECT_EQ(r.pairs[0].nets, 1);
  r = run(d, {M, M}, uncapped(), {1});
  ASSERT_EQ(r.pairs.size(), 1u);
  EXPECT_EQ(r.pairs[0].nets, 2);  // both macros drive it
}

TEST(MacroAffinity, VisitBoundTruncates) {
  const auto d = design(4, {
                               {0, 2},
                               {2, 3},
                               {3, 1}
  });
  auto o = uncapped();
  o.max_visits = 1;
  const auto r = run(d, {M, M, L, L}, o);
  EXPECT_GE(r.truncated, 1);
}

TEST(MacroAffinity, AnchorsAndValidation) {
  const auto r = run(design(3,
                            {
                                {0, 1},
                                {0, 2}
  }),
                     {M, M, M});
  const auto anchors = livehd::placement::macro_affinity_anchors(r);
  ASSERT_EQ(anchors.size(), 2u);
  EXPECT_EQ(anchors[0], (dp::PairAnchor{0, 1, 1.}));
  EXPECT_EQ(anchors[1], (dp::PairAnchor{0, 2, 1.}));
  Macro_affinity_options bad;
  bad.stage_decay = 0;
  EXPECT_THROW(livehd::placement::validate_macro_affinity_options(bad), std::invalid_argument);
  bad = {};
  bad.max_fanout = 1;
  EXPECT_THROW(livehd::placement::validate_macro_affinity_options(bad), std::invalid_argument);
  EXPECT_THROW(run(design(2,
                          {
                              {0, 1}
  }),
                   {M}),
               std::invalid_argument);
}
}  // namespace
