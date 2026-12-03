// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "quadratic_seed.hpp"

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
}  // namespace livehd::placement
