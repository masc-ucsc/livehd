// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "gtest/gtest.h"
#include "layout.hpp"

namespace livehd::ware {
namespace {
TEST(WareLayout, ReflectEachOccurrenceAndAlignColumns) {
  constexpr auto row = uint64_t{1} << 32;
  std::vector<Site> left{
      {0,       0, 20, 10, 2, 1},
      {1,       0, 22, 10, 3, 1},
      {2,       1, 30, 10, 1, 1},
      {3,     row, 20, 20, 4, 1},
      {4, row + 1, 30, 20, 1, 1}
  };
  auto right = left;
  for (auto& s : right) {
    s.x = 100 - s.x - s.width;
    s.y = 100 - s.y - s.height;
  }
  arrange(left, 0, 0, 100, 100);
  arrange(right, 0, 0, 100, 100);
  EXPECT_EQ(left[0].x + 2, left[1].x);
  EXPECT_EQ(left[1].x + 3, left[2].x);
  EXPECT_EQ(left[2].x, left[4].x);
  EXPECT_EQ(left[0].y + 1, left[3].y);
  for (size_t i = 0; i < left.size(); ++i) {
    EXPECT_DOUBLE_EQ(left[i].x + left[i].width + right[i].x, 100);
    EXPECT_DOUBLE_EQ(left[i].y + left[i].height + right[i].y, 100);
  }
}

TEST(WareLayout, FoldColumnsAndFollowBoundaryPins) {
  constexpr auto row = uint64_t{1} << 32;
  std::vector<Site> bank{
      {0, 0, 0, 2, 3, 1, 20, 18, 2},
      {1, 1, 3, 2, 3, 1},
      {2, 2, 6, 2, 3, 1},
      {3, row, 0, 3, 3, 1},
      {4, row + 1, 3, 3, 3, 1},
      {5, row + 2, 6, 3, 3, 1}
  };
  arrange(bank, 0, 0, 7, 10);
  EXPECT_GT(bank[0].x, bank[1].x);
  EXPECT_GT(bank[0].y, bank[3].y);
  EXPECT_EQ(bank[0].x, bank[2].x);
  EXPECT_EQ(bank[0].y - 2, bank[2].y);
  EXPECT_EQ(bank[2].x, bank[5].x);
}

TEST(WareLayout, SpreadOverwideRowsInsteadOfPilingAtTheEdge) {
  std::vector<Site> row{
      {0, 0, 12, 1, 5, 1},
      {1, 1, 12, 1, 5, 1},
      {2, 2, 12, 1, 5, 1}
  };
  arrange(row, 0, 0, 12, 10);
  EXPECT_LT(row[0].x, row[1].x);
  EXPECT_LT(row[1].x, row[2].x);
}
}  // namespace
}  // namespace livehd::ware
