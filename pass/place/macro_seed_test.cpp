// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "macro_seed.hpp"

#include <algorithm>
#include <array>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include "gtest/gtest.h"

namespace {
namespace dp = DreamPlace::native;

TEST(MacroSeed, NearestSlotMatchesSiteWalkAcrossFragmentedWindows) {
  using livehd::placement::Macro_origin_box;
  std::mt19937 rng(7);
  const Macro_origin_box core{-13, -14, 16, 19};
  const auto boxes = [&] {
    std::vector<Macro_origin_box> result(rng() % 9);
    for (auto& b : result) {
      b.xl = int(rng() % 45) - 24;
      b.yl = int(rng() % 45) - 24;
      b.xh = b.xl + int(rng() % 30);
      b.yh = b.yl + int(rng() % 30);
    }
    return result;
  };
  for (int i = 0; i < 1000; ++i) {
    const int64_t tx = int(rng() % 30) - 13, ty = int(rng() % 34) - 14;
    const int64_t sw = 1 + rng() % 6, rh = 1 + rng() % 7;
    const auto blocked = boxes(), windows = boxes();
    std::optional<std::pair<int64_t, int64_t>> expected;
    const auto rank = [&](int64_t x, int64_t y) { return std::tuple{std::abs(x - tx) + std::abs(y - ty), std::abs(y - ty), -y, -x}; };
    for (int64_t y = core.yl; y <= core.yh; ++y) {
      for (int64_t x = core.xl; x <= core.xh; ++x) {
        const auto inside = [&](Macro_origin_box b) { return b.xl <= x && x <= b.xh && b.yl <= y && y <= b.yh; };
        if ((x - tx) % sw || (y - ty) % rh || std::ranges::any_of(blocked, inside) || (!windows.empty() && std::ranges::none_of(windows, inside))) {
          continue;
        }
        if (!expected || rank(x, y) < rank(expected->first, expected->second)) {
          expected = {x, y};
        }
      }
    }
    EXPECT_EQ(livehd::placement::nearest_free_slot(tx, ty, sw, rh, core, blocked, windows), expected) << "trial " << i;
  }
}

// Four 10x10 macros: a and b pulled to a pad at the top right, c and d to a pad at the bottom left.
dp::Design pulled_macros() {
  dp::Design d;
  d.layout.xl = d.layout.yl = 0;
  d.layout.xh = d.layout.yh = 100;
  d.num_movable = 4;
  d.node_x = {45, 45, 45, 45, 95, 5};
  d.node_y = {45, 45, 45, 45, 95, 5};
  d.node_size_x = {10, 10, 10, 10, 1, 1};
  d.node_size_y = {10, 10, 10, 10, 1, 1};
  d.node_macro = {1, 1, 1, 1, 0, 0};
  d.flat_net2pin_start = {0};
  for (const auto& [macro, pad] : std::vector<std::pair<int, int>>{{0, 4}, {1, 4}, {2, 5}, {3, 5}}) {
    for (const int node : {macro, pad}) {
      d.flat_net2pin.push_back(int(d.pin2node.size()));
      d.pin2node.push_back(node);
    }
    d.flat_net2pin_start.push_back(int(d.pin2node.size()));
  }
  return d;
}

TEST(MacroSeed, ChunkBoxesHoldGroupsAgainstTheirPull) {
  const auto d = pulled_macros();
  const std::vector<std::string> colors(4), names{"left.a", "left.b", "right.c", "right.d"};
  // a and b live in the left chunk, c and d in the right one: the opposite halves of their pads.
  const std::vector<std::array<double, 4>> boxes{{0, 0, 50, 100}, {0, 0, 50, 100}, {50, 0, 100, 100}, {50, 0, 100, 100}};
  const auto free_targets = livehd::placement::macro_seed_targets(d, colors, names, false);
  EXPECT_GT(free_targets[0].first + 5, 50);  // without chunks a follows its pad to the right half
  for (const bool spread : {false, true}) {
    const auto targets = livehd::placement::macro_seed_targets(d, colors, names, spread, boxes);
    ASSERT_EQ(targets.size(), 4u);
    for (int i = 0; i < 4; ++i) {
      const double cx = targets[i].first + 5, cy = targets[i].second + 5;
      EXPECT_GE(cx, boxes[i][0]) << i << (spread ? " spread" : "");
      EXPECT_LE(cx, boxes[i][2]) << i << (spread ? " spread" : "");
      EXPECT_GE(cy, boxes[i][1]) << i << (spread ? " spread" : "");
      EXPECT_LE(cy, boxes[i][3]) << i << (spread ? " spread" : "");
    }
    if (spread) {  // the hierarchy spread shares each box among its own groups only
      EXPECT_NE(targets[0].first, targets[1].first);
      EXPECT_NE(targets[2].first, targets[3].first);
    }
  }
}
}  // namespace
