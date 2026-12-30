// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "ware_macro.hpp"

#include "gtest/gtest.h"

namespace livehd::placement::place_impl {
namespace {
namespace dp = DreamPlace::native;
dp::Design near_anchor() {
  dp::Design d;
  d.layout = {0, 0, 100, 100, 2, 4};
  d.num_movable = 2;
  d.node_x = {20, 50, 7};
  d.node_y = {24, 24, 20};
  d.node_size_x = {10, 10, 10};
  d.node_size_y = {8, 8, 20};
  d.node_macro = {1, 1, 1};
  d.node_halo_x = {0, 0, 3};
  d.node_halo_y = {0, 0, 0};
  d.node_boxes = {
      {0, 0, 90, 92},
      {0, 0, 90, 92},
      {0, 0, 90, 80}
  };
  d.build_maps();
  return d;
}

TEST(WareMacro, SnappedAnchorKeepsHaloAndOtherBlocksStayPut) {
  auto d = near_anchor();
  EXPECT_FALSE(dp::macros_are_legal(d));
  ASSERT_TRUE(clear_ware_overlaps(d));
  EXPECT_EQ(d.node_x, (std::vector<double>{22, 50, 7}));
  EXPECT_EQ(d.node_y, (std::vector<double>{24, 24, 20}));
  EXPECT_TRUE(dp::macros_are_legal(d));
}

TEST(WareMacro, JointRowsRespectGridHaloAndHorizontalOrder) {
  auto d = near_anchor();
  d.num_movable = 3;
  d.node_macro[2] = 0;
  d.node_x = {25, 20, 7};
  d.node_halo_x = {3, 3, 0};
  d.node_halo_y = {1, 1, 0};
  d.build_maps();
  EXPECT_FALSE(dp::macros_are_legal(d));
  ASSERT_TRUE(seed_macro_rows(d));
  EXPECT_TRUE(dp::macros_are_legal(d));
  EXPECT_GE(d.node_x[0] - d.node_x[1], 18);
  EXPECT_EQ(d.node_y[0], d.node_y[1]);
  EXPECT_EQ(d.node_x[2], 7);
  EXPECT_EQ(d.node_y[2], 20);
  EXPECT_FALSE(seed_macro_rows(d));
}

TEST(WareMacro, JointRowsFitBetweenFixedAnchorsAndSnapToBounds) {
  auto d = near_anchor();
  d.node_boxes[0] = {0, 16, 20, 72};
  d.node_x[1] = 21;
  d.node_y[1] = 23;
  ASSERT_TRUE(seed_macro_rows(d));
  EXPECT_EQ(d.node_x, (std::vector<double>{20, 22, 7}));
  EXPECT_EQ(d.node_y, (std::vector<double>{40, 24, 20}));
  EXPECT_TRUE(dp::macros_are_legal(d));
}

TEST(WareMacro, JointRowsUseNarrowGapBelowBank) {
  auto d = near_anchor();
  d.node_size_x[2] = 90;
  d.node_size_y[2] = 80;
  ASSERT_TRUE(seed_macro_rows(d));
  EXPECT_EQ(d.node_y, (std::vector<double>{12, 12, 20}));
  EXPECT_TRUE(dp::macros_are_legal(d));
}

TEST(WareMacro, JointRowsPreserveSeedOnInfeasibleBoxOrObstacle) {
  auto d = near_anchor();
  const auto before = d;
  d.node_boxes[0] = {20, 24, 20, 24};
  EXPECT_FALSE(seed_macro_rows(d));
  EXPECT_EQ(d.node_x, before.node_x);
  EXPECT_EQ(d.node_y, before.node_y);
  d.node_boxes = before.node_boxes;
  d.node_size_x[2] = 88;
  d.node_size_y[2] = 80;
  d.node_boxes[0].yl = 16;
  EXPECT_FALSE(seed_macro_rows(d));
  EXPECT_EQ(d.node_x, before.node_x);
  EXPECT_EQ(d.node_y, before.node_y);
}

TEST(WareMacro, BoundOnOneAxisAndNoLocalSpace) {
  auto d = near_anchor();
  d.node_boxes[0] = {20, 24, 20, 40};
  ASSERT_TRUE(clear_ware_overlaps(d));
  EXPECT_EQ(d.node_x[0], 20);
  EXPECT_EQ(d.node_y[0], 40);

  auto stuck = near_anchor();
  stuck.node_boxes[0] = {20, 24, 20, 24};
  EXPECT_FALSE(clear_ware_overlaps(stuck));
  EXPECT_EQ(stuck.node_x, near_anchor().node_x);
  EXPECT_EQ(stuck.node_y, near_anchor().node_y);
}
}  // namespace
}  // namespace livehd::placement::place_impl
