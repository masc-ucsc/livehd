// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "quadratic_seed.hpp"

#include <stdexcept>

#include "gtest/gtest.h"

namespace livehd::placement {
TEST(QuadraticSeed, AnchorsPhysicalPinsAndPreservesFixedMaskedAndDisconnectedNodes) {
  DreamPlace::native::Design d;
  d.layout.xh = d.layout.yh = 1000;
  d.layout.site_width = 1;
  d.num_movable = 4;
  d.node_x = {100, 900, 32, 72, 500};
  d.node_y = {700, 20, 43, 62, 100};
  d.node_size_x.assign(5, 10);
  d.node_size_y.assign(5, 10);
  d.node_macro = {0, 1, 0, 0, 0};
  d.flat_net2pin = {0, 1, 2, 3};
  d.flat_net2pin_start = {0, 2, 4};
  d.pin2node = {0, 4, 1, 2};
  d.pin_offset_x = {3, 7, 0, 0};
  d.pin_offset_y = {9, 2, 0, 0};
  d.net_mask = {1, 0};
  const auto before = d;
  quadratic_seed(d, 0);
  EXPECT_EQ(d.node_x, before.node_x);
  quadratic_seed(d, 3);
  EXPECT_NEAR(d.node_x[0], 504, 1e-4);
  EXPECT_NEAR(d.node_y[0], 93, 1e-4);
  for (int i = 1; i < 5; ++i) {
    EXPECT_EQ(d.node_x[i], before.node_x[i]);
    EXPECT_EQ(d.node_y[i], before.node_y[i]);
  }
}

TEST(QuadraticSeed, CouplesMovableEndpointsAndHonorsOriginBounds) {
  DreamPlace::native::Design d;
  d.layout.xh = d.layout.yh = 200;
  d.layout.site_width = 1;
  d.num_movable = 3;
  d.node_x = {10, 40, 120, 120};
  d.node_y = {10, 40, 60, 60};
  d.node_size_x.assign(4, 10);
  d.node_size_y.assign(4, 10);
  d.node_boxes.assign(4, {0, 0, 190, 190});
  d.node_boxes[0].xh = 80;
  d.node_legalize_fixed = {0, 0, 1};
  // The first cell only connects to the second. The second has a three-pin net
  // to two coincident terminals, one fixed by the host and one outside the movable range.
  d.flat_net2pin = {0, 1, 2, 3, 4};
  d.flat_net2pin_start = {0, 2, 5};
  d.pin2node = {0, 1, 1, 2, 3};
  d.pin_offset_x.assign(5, 0);
  d.pin_offset_y.assign(5, 0);
  quadratic_seed(d, 5);
  EXPECT_DOUBLE_EQ(d.node_x[0], 80);
  EXPECT_NEAR(d.node_y[0], 60, .001);
  EXPECT_NEAR(d.node_x[1], 120, .01);
  EXPECT_NEAR(d.node_y[1], 60, .001);
  EXPECT_EQ(d.node_x[2], 120);
  EXPECT_EQ(d.node_y[2], 60);
}
TEST(QuadraticSeed, MovesMovableMacrosOnlyWhenAsked) {
  // Node 0 is a movable macro between two fixed terminals; node 1 is a fixed macro.
  DreamPlace::native::Design d;
  d.layout.xh = d.layout.yh = 1000;
  d.layout.site_width = 1;
  d.num_movable = 2;
  d.node_x = {100, 600, 400, 450};
  d.node_y = {100, 600, 400, 400};
  d.node_size_x = {50, 50, 1, 1};
  d.node_size_y = {50, 50, 1, 1};
  d.node_macro = {1, 1, 0, 0};
  d.node_legalize_fixed = {0, 1};
  d.flat_net2pin = {0, 1, 2, 3, 4, 5};
  d.flat_net2pin_start = {0, 2, 4, 6};
  d.pin2node = {0, 2, 0, 3, 1, 2};
  d.pin_offset_x.assign(6, 0);
  d.pin_offset_y.assign(6, 0);
  const auto before = d;
  quadratic_seed(d, 3);
  EXPECT_EQ(d.node_x, before.node_x);
  EXPECT_EQ(d.node_y, before.node_y);
  quadratic_seed(d, 3, true);
  EXPECT_GE(d.node_x[0], 399);
  EXPECT_LE(d.node_x[0], 451);
  EXPECT_NEAR(d.node_y[0], 400, 1);
  EXPECT_EQ(d.node_x[1], 600);
  EXPECT_EQ(d.node_y[1], 600);
}
TEST(QuadraticSeed, LearnedFlopsAndMacrosAnchorOnlyInitialization) {
  DreamPlace::native::Design d;
  d.layout.xh = d.layout.yh = 1000;
  d.layout.site_width = 1;
  d.num_movable = 3;
  // An unseeded gate between a learned flop and a learned macro.
  // A fixed terminal on the opposite edge pulls the flop on the next solve.
  d.node_x = {100, 900, 100, 950};
  d.node_y = {300, 50, 300, 950};
  d.node_size_x.assign(4, 1);
  d.node_size_y.assign(4, 1);
  d.node_macro = {0, 0, 1, 0};
  d.flat_net2pin = {0, 1, 2, 3, 4, 5};
  d.flat_net2pin_start = {0, 2, 4, 6};
  d.pin2node = {0, 1, 1, 2, 0, 3};
  d.pin_offset_x.assign(6, 0);
  d.pin_offset_y.assign(6, 0);
  const std::vector<std::uint8_t> anchors{1, 0, 1};
  EXPECT_THROW(quadratic_seed(d, 5, true, 0, std::span{anchors}.first(2)), std::invalid_argument);
  quadratic_seed(d, 5, true, 0, anchors);
  for (int i : {0, 2}) {
    EXPECT_DOUBLE_EQ(d.node_x[i], 100);
    EXPECT_DOUBLE_EQ(d.node_y[i], 300);
    EXPECT_FALSE(d.legalization_fixed(i));
  }
  EXPECT_NEAR(d.node_x[1], 100, .001);
  EXPECT_NEAR(d.node_y[1], 300, .001);
  quadratic_seed(d, 5, true);
  EXPECT_GT(d.node_x[0], 100);
  EXPECT_GT(d.node_x[2], 100);
}
TEST(QuadraticSeed, ClockCohesionPullsMaskedSmallNetsOnly) {
  // Two flops, each with a data net to its own fixed pin at opposite edges, share a masked clock-gate net.
  DreamPlace::native::Design d;
  d.layout.xh = d.layout.yh = 1000;
  d.layout.site_width = 1;
  d.num_movable = 2;
  d.node_x = {100, 900, 0, 1000};
  d.node_y = {500, 500, 500, 500};
  d.node_size_x = {1, 1, 1, 1};
  d.node_size_y = {1, 1, 1, 1};
  d.flat_net2pin = {0, 1, 2, 3, 4, 5};
  d.flat_net2pin_start = {0, 2, 4, 6};
  d.pin2node = {0, 2, 1, 3, 0, 1};
  d.pin_offset_x.assign(6, 0);
  d.pin_offset_y.assign(6, 0);
  d.net_mask = {1, 1, 0};
  auto plain = d;
  quadratic_seed(plain, 5);
  EXPECT_LT(plain.node_x[0], 10);
  EXPECT_GT(plain.node_x[1], 990);
  quadratic_seed(d, 5, false, 4);
  EXPECT_GT(d.node_x[0], 300);
  EXPECT_LT(d.node_x[1], 700);
}
TEST(QuadraticSeed, PullsReadersOfSlowPathsToTheirDrivers) {
  // Node 0 drives node 1, whose own three nets go to the other side.
  DreamPlace::native::Design d;
  d.layout.xh = d.layout.yh = 1000;
  d.layout.site_width = 1;
  d.num_movable = 2;
  d.node_x = {500, 500, 0, 1000};
  d.node_y = {500, 500, 500, 500};
  d.node_size_x.assign(4, 1);
  d.node_size_y.assign(4, 1);
  d.flat_net2pin = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  d.flat_net2pin_start = {0, 2, 4, 6, 8, 10};
  d.pin2node = {2, 0, 0, 1, 1, 3, 1, 3, 1, 3};
  d.pin_offset_x.assign(10, 0);
  d.pin_offset_y.assign(10, 0);
  auto plain = d;
  quadratic_seed(plain, 30);
  EXPECT_GT(plain.node_x[1], 990);
  DreamPlace::native::PinTiming slow;
  slow.driver.assign(10, -1);
  slow.weight.assign(10, 0);
  slow.driver[1] = 0;  // the reader at node 0 of the fixed driver, and the reader at node 1 of node 0
  slow.weight[1] = 1;
  slow.driver[3] = 2;
  slow.weight[3] = 1;
  slow.coefficient = 5;
  d.pin_timing = slow;
  auto strong = d;
  quadratic_seed(strong, 30);
  EXPECT_LT(strong.node_x[0], 10);
  EXPECT_LT(strong.node_x[1], 10);
  // Weaker than the three nets, unless the pull grows with the distance.
  d.pin_timing->coefficient = 1;
  auto weak = d;
  quadratic_seed(weak, 30);
  EXPECT_GT(weak.node_x[1], 990);
  d.pin_timing->growth_distance = 50;
  d.pin_timing->growth_limit = 250;
  quadratic_seed(d, 30);
  EXPECT_LT(d.node_x[1], 200);
}
}  // namespace livehd::placement
