// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sram_layout.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <vector>

#include "gtest/gtest.h"
#include "inou/lefdef/routing_rules.hpp"
#include "sram_macro.hpp"

namespace livehd::synth {
namespace {
using Sites = std::vector<int64_t>;

TEST(SramLayout, CentersAndCapacity) {
  const Sites sites{0, 4, 8, 12, 16, 20, 24, 28, 32, 36};
  EXPECT_TRUE(distribute_sram_pins(sites, 0, 40, 2, 8).empty());
  EXPECT_EQ(distribute_sram_pins(sites, 1, 40, 2, 8), Sites({20}));
  EXPECT_EQ(distribute_sram_pins(sites, 4, 40, 2, 8), Sites({4, 12, 24, 32}));
  // Starting at the nearest target (4) strands the last pin.
  const Sites holes{0, 4, 8, 16, 24};
  EXPECT_EQ(distribute_sram_pins(holes, 4, 40, 2, 8), Sites({0, 8, 16, 24}));
  EXPECT_TRUE(distribute_sram_pins(holes, 5, 40, 2, 8).empty());
}

TEST(SramLayout, ExhaustiveSmallEdges) {
  // Enumerate every subset of every available-site mask. Compare the lexicographic
  // sequence of (target error, coordinate) pairs, including ties and infeasible sets.
  for (int available = 0; available < 256; ++available) {
    const auto subset = [](int mask) {
      Sites sites;
      for (int bit = 0; bit < 8; ++bit) {
        if (mask & (1 << bit)) {
          sites.push_back(2 * bit);
        }
      }
      return sites;
    };
    const auto sites = subset(available);
    for (int gap : {2, 4, 6}) {
      std::array<Sites, 9> best, costs;
      for (int mask = available; mask; mask = (mask - 1) & available) {
        const auto xs = subset(mask);
        if (std::adjacent_find(xs.begin(), xs.end(), [gap](auto a, auto b) { return b - a < gap; }) != xs.end()) {
          continue;
        }
        const int n = std::popcount(static_cast<unsigned>(mask));
        Sites cost;
        for (int i = 0; i < n; ++i) {
          cost.push_back(std::abs(n * (2 * xs[i] + 1) - (2 * i + 1) * 16));
          cost.push_back(xs[i]);
        }
        if (costs[n].empty() || cost < costs[n]) {
          costs[n] = cost;
          best[n] = xs;
        }
      }
      for (size_t n = 0; n < best.size(); ++n) {
        ASSERT_EQ(distribute_sram_pins(sites, n, 16, 1, gap), best[n]) << available << " count " << n << " gap " << gap;
      }
    }
  }
}

Sram_tech synthetic() {
  Sram_tech t;
  t.dbu = 100;
  t.grid = 1;
  t.aspect = 1;
  t.min_dim_um = 1;
  t.snap_w_um = t.snap_h_um = 0.1;
  t.lr_pitch_um = t.tb_pitch_um = 0.04;
  t.lr_width_um = t.tb_width_um = 0.02;
  t.lr_len_um = t.tb_len_um = 0.06;
  t.lr_layer = t.supply_layer = "across";
  t.tb_layer = "up";
  t.supply_inset_um = 0.12;
  t.supply_pitch_um = 0.2;
  t.supply_width_um = 0.04;
  return t;
}

TEST(SramLayout, OrderAndPinLimitedGrowth) {
  const auto t = synthetic();
  const auto plan = plan_sram(t, 1, 5, 61);
  EXPECT_EQ(plan.width, 130);
  EXPECT_EQ(plan.height, 100);
  ASSERT_EQ(plan.lr.size(), 5u);
  ASSERT_EQ(plan.tb.size(), 61u);
  EXPECT_EQ(plan.lr[0].xl, 0);
  EXPECT_EQ(plan.lr[1].xh, plan.width);
  EXPECT_EQ(plan.tb[0].yh, plan.height);
  EXPECT_EQ(plan.tb[1].yl, 0);
  EXPECT_LT(plan.lr[0].yl, plan.lr[2].yl);
  EXPECT_GT(plan.lr[4].yl, plan.lr[2].yl);
  EXPECT_TRUE(plan_sram(t, 1, 0, 1).lr.empty());
}

TEST(SramLayout, VerticalSuppliesAndBlockedCapacity) {
  auto t = synthetic();
  t.supply_layer = t.tb_layer;
  t.supply_vertical = true;
  t.supply_inset_um = t.tb_len_um;
  const auto plan = plan_sram(t, 1, 3, 15);
  for (const auto& pin : plan.tb) {
    for (const auto& rails : plan.supplies) {
      for (const auto& rail : rails) {
        EXPECT_TRUE(pin.farther_than(rail, 0));
      }
    }
  }
  // A rail touches every possible site, regardless of how far we grow.
  t.supply_pitch_um = t.tb_pitch_um;
  t.supply_width_um = t.tb_width_um;
  EXPECT_THROW(plan_sram(t, 1, 3, 15), std::invalid_argument);
}

TEST(SramLayout, PinLimitedBanksLeaveAnEscapeTrack) {
  auto t = synthetic();
  physical::Technology tech;
  for (const auto& name : {t.lr_layer, t.tb_layer}) {
    auto& rules = tech.layers[name].rules;
    rules.loaded = true;
    rules.spacing.push_back({.distance = 0.01});
  }
  physical::Floorplan fp;
  fp.dbu = t.dbu;
  t.metal = std::make_shared<physical::Signal_metal_rules>(tech, fp);
  const auto plan = plan_sram(t, 1, 40, 41);
  ASSERT_EQ(plan.lr.size(), 40u);
  ASSERT_EQ(plan.tb.size(), 41u);
  for (size_t i = 2; i < plan.lr.size(); ++i) {
    EXPECT_GE(plan.lr[i].yl - plan.lr[i - 2].yl, 3 * t.lr_pitch_um * t.dbu);
  }
  for (size_t i = 2; i < plan.tb.size(); ++i) {
    EXPECT_GE(plan.tb[i].xl - plan.tb[i - 2].xl, 3 * t.tb_pitch_um * t.dbu);
  }
  const auto single = plan_sram(t, 1, 40, 1);
  EXPECT_LT(single.height, plan.height);
  EXPECT_GE(single.lr[2].yl - single.lr[0].yl, 2 * t.lr_pitch_um * t.dbu);
}

TEST(SramLayout, SpacingAndSupplyExclusions) {
  auto t = synthetic();
  physical::Technology tech;
  for (const auto& name : {t.lr_layer, t.tb_layer}) {
    auto& rules = tech.layers[name].rules;
    rules.loaded = true;
    rules.spacing.push_back({.distance = 0.03});
  }
  physical::Floorplan fp;
  fp.dbu = t.dbu;
  t.metal = std::make_shared<physical::Signal_metal_rules>(tech, fp);
  const auto clear = plan_sram(t, 1, 25, 0);
  EXPECT_EQ(clear.height, 100);
  EXPECT_EQ(clear.lr[2].yl - clear.lr[0].yl, 8);
  t.supply_inset_um = t.lr_len_um;
  const auto blocked = plan_sram(t, 1, 25, 0);
  EXPECT_GT(blocked.height, clear.height);
  for (const auto& pin : blocked.lr) {
    for (const auto& rails : blocked.supplies) {
      for (const auto& rail : rails) {
        EXPECT_TRUE(t.metal->spacing({t.lr_layer, pin}, {t.supply_layer, rail}).legal);
      }
    }
  }
  t.grid = 3;
  EXPECT_THROW(plan_sram(t, 1, 1, 1), std::invalid_argument);
}
}  // namespace
}  // namespace livehd::synth
