// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_attract.hpp"

#include <gtest/gtest.h>

using namespace livehd::placement;

namespace {
// Nodes 0..9 on a line at x = 10 * i, y = 0.
struct Line {
  std::vector<double> x, y;
  explicit Line(int n) {
    for (int i = 0; i < n; ++i) {
      x.push_back(10. * i);
      y.push_back(0);
    }
  }
};
}  // namespace

TEST(ClockAttract, InactiveKeepsGroups) {
  Line                          l(4);
  std::vector<Clock_leaf_group> g{{-1, {0, 1}, 0}, {-1, {2, 3}, 0}};
  const auto                    s = refine_leaf_groups(g, l.x, l.y, {});
  EXPECT_EQ(g.size(), 2u);
  EXPECT_EQ(s.merged + s.reach_dropped + s.shed + s.removed, 0u);
}

TEST(ClockAttract, ReachDropsFarMembers) {
  Line                          l(10);
  std::vector<Clock_leaf_group> g{{7, {0, 1, 2, 9}, 0}};
  const auto                    s = refine_leaf_groups(g, l.x, l.y, {.reach = 25});
  ASSERT_EQ(g.size(), 1u);
  EXPECT_EQ(g[0].members, (std::vector<int>{0, 1, 2}));  // median centre 15: node 9 at 90 is beyond reach
  EXPECT_EQ(g[0].gate, 7);
  EXPECT_EQ(s.reach_dropped, 1u);
}

TEST(ClockAttract, SmallGroupMergesIntoNearestOfItsDomain) {
  Line                          l(10);
  // group 2 (node 4) is small; group 0 is nearer but another domain; group 1 is the nearest of its domain.
  std::vector<Clock_leaf_group> g{{-1, {3, 5}, 1}, {-1, {7, 8, 9}, 0}, {-1, {4}, 0}};
  const auto                    s = refine_leaf_groups(g, l.x, l.y, {.min_flops = 2});
  ASSERT_EQ(g.size(), 2u);
  EXPECT_EQ(s.merged, 1u);
  EXPECT_EQ(s.removed, 1u);
  EXPECT_EQ(g[1].members, (std::vector<int>{7, 8, 9, 4}));
}

TEST(ClockAttract, MergeRespectsMaxAndReach) {
  Line                          l(10);
  std::vector<Clock_leaf_group> g{{-1, {7, 8, 9}, 0}, {-1, {0}, 0}};
  EXPECT_EQ(refine_leaf_groups(g, l.x, l.y, {.min_flops = 2, .max_flops = 3}).merged, 0u);
  EXPECT_EQ(g.size(), 2u);
  EXPECT_EQ(refine_leaf_groups(g, l.x, l.y, {.reach = 50, .min_flops = 2}).merged, 0u);  // 80 apart
}

TEST(ClockAttract, LargeGroupShedsFarthest) {
  Line                          l(10);
  std::vector<Clock_leaf_group> g{{-1, {9, 0, 1, 2, 3}, 0}};
  const auto                    s = refine_leaf_groups(g, l.x, l.y, {.max_flops = 3});
  ASSERT_EQ(g.size(), 1u);
  EXPECT_EQ(s.shed, 2u);
  EXPECT_EQ(g[0].members, (std::vector<int>{2, 1, 3}));  // median centre 20
}
