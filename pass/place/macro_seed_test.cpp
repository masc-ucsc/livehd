// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "macro_seed.hpp"

#include <array>
#include <string>
#include <vector>

#include "gtest/gtest.h"

namespace {
namespace dp = DreamPlace::native;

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
