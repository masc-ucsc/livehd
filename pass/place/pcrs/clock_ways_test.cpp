// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_ways.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>

using namespace livehd::pcrs;
namespace {
using Point = std::pair<double, double>;

// One ps per micron with stages 20 um apart. A bare wire of the same length is slower, and no driver reaches beyond `limit`.
Clock_way_cost cost(double share, double limit = 60) {
  const auto bare = [=](const Point& from, const Point& to) {
    const double um = std::abs(from.first - to.first) + std::abs(from.second - to.second);
    return um > limit ? std::numeric_limits<double>::infinity() : um * (1 + um / 10);
  };
  return {
      .repeated_ps_um = {1, 1},
        .bare_ps = bare, .stage_um = 20, .share = share
  };
}
double way_um(const std::vector<Clock_place>& places, size_t leaf, const Point& at) {
  const auto start = std::ranges::find_if(places, [&](const Clock_place& p) { return std::ranges::contains(p.leaves, leaf); });
  size_t i = start - places.begin();
  double um = std::abs(places.at(i).x - at.first) + std::abs(places.at(i).y - at.second);
  for (; places.at(i).up != i; i = places.at(i).up) {
    const auto& next = places.at(places.at(i).up);
    um += std::abs(next.x - places[i].x) + std::abs(next.y - places[i].y);
  }
  return um;
}
double wire_um(const std::vector<Clock_place>& places) {
  double um = 0;
  for (const auto& p : places) {
    um += std::abs(places.at(p.up).x - p.x) + std::abs(places.at(p.up).y - p.y);
  }
  return um;
}
}  // namespace

TEST(ClockWays, EveryLeafGetsAWayAboutAsShortAsItsDistance) {
  const std::vector<Point> leaves{
      {100, 40},
      { 95, 48},
      {-60, 20},
      {  0,  0}
  };
  const auto places = clock_ways(leaves, {0, 0}, {}, cost(1));
  ASSERT_FALSE(places.empty());
  EXPECT_EQ(places.back().up, places.size() - 1);
  EXPECT_EQ(places.back().x, 0);
  EXPECT_EQ(places.back().y, 0);
  size_t ends = 0;
  for (size_t i = 0; i < places.size(); ++i) {
    ends += places[i].leaves.size();
    EXPECT_TRUE(i + 1 == places.size() || places[i].up > i);
  }
  EXPECT_EQ(ends, leaves.size());
  for (size_t i = 0; i < leaves.size(); ++i) {
    EXPECT_NEAR(way_um(places, i, leaves[i]), std::abs(leaves[i].first) + std::abs(leaves[i].second), 15) << i;
  }
}

TEST(ClockWays, ZeroDelayWiresStillVisitChildrenBeforeParents) {
  auto ideal = cost(.9);
  ideal.repeated_ps_um[0] = 0;
  const std::vector<Point> leaves{
      {100,  0},
      { 40, 20}
  };
  const auto places = clock_ways(leaves, {0, 0}, {}, ideal);
  ASSERT_GT(places.size(), 1u);
  EXPECT_EQ(places.back().up, places.size() - 1);
  for (size_t i = 0; i + 1 < places.size(); ++i) {
    ASSERT_GT(places[i].up, i);
  }
}

TEST(ClockWays, ALowerShareTakesLessWireAndLongerWays) {
  // The leaves on an arc around the source: by the shortest ways each has its own wire, by the least wire one runs along the arc.
  std::vector<Point> leaves;
  for (int i = 0; i <= 12; ++i) {
    leaves.emplace_back(100 * std::cos(i * .13), 100 * std::sin(i * .13));
  }
  const auto direct = clock_ways(leaves, {0, 0}, {}, cost(1)), shared = clock_ways(leaves, {0, 0}, {}, cost(0));
  EXPECT_LT(wire_um(shared), .8 * wire_um(direct));
  EXPECT_GT(way_um(shared, 12, leaves[12]), 1.3 * way_um(direct, 12, leaves[12]));
}

TEST(ClockWays, AWayGoesAroundAnObstacleAndItsNeighbour) {
  // The second one leaves no room between them, and the way below both is the short one.
  const std::vector<Clock_obstacle> macros{
      {  20,  -30,  60,  80},
      {  20,  -60,  60, -29},
      {-1e9, -1e9, 1e9, -90}
  };
  const std::vector<Point> leaves{
      {100, 0}
  };
  const auto places = clock_ways(leaves, {0, 0}, macros, cost(.9, 30));
  ASSERT_FALSE(places.empty());
  for (const auto& p : places) {
    EXPECT_TRUE(std::ranges::none_of(macros, [&](const auto& o) { return p.x > o.xl && p.x < o.xh && p.y > o.yl && p.y < o.yh; })) << p.x << ' ' << p.y;
  }
  EXPECT_NEAR(way_um(places, 0, leaves[0]), 220, 20);
}

TEST(ClockWays, AWayFollowsAChannelAsNarrowAsOneBuffer) {
  // No bare wire reaches across the macros. Between them, a tenth of a micron is left for the middle of a stage, first across and then up.
  const std::vector<Clock_obstacle> macros{
      {  20, -500, 60.3,  .3},
      {  20,   .4, 60.2, 500},
      {60.3,   40,  500, 500},
      {60.3, -500,  500, -40}
  };
  const std::vector<Point> leaves{
      {  100, 10},
      {60.25, 90}
  };
  const auto places = clock_ways(leaves, {0, 50}, macros, cost(.9, 30));
  ASSERT_FALSE(places.empty());
  for (const auto& p : places) {
    EXPECT_TRUE(std::ranges::none_of(macros, [&](const auto& o) { return p.x > o.xl && p.x < o.xh && p.y > o.yl && p.y < o.yh; })) << p.x << ' ' << p.y;
  }
  EXPECT_NEAR(way_um(places, 0, leaves[0]), 160, 15);
  EXPECT_NEAR(way_um(places, 1, leaves[1]), 200, 15);
}

TEST(ClockWays, AWireCrossesAnObstacleWhereADriverStandsAndReachesTheOtherSide) {
  // The bar is 30 um wide at its foot and 50 um above it. A driver that reaches 40 um has room only from y = 0 up.
  const std::vector<Clock_obstacle> bar{
      {20, -500, 50, 500},
      {20,   40, 70, 500},
      {20, -500, 70, -20}
  };
  const std::vector<Point> leaves{
      {100, -60}
  };
  auto some = cost(.9, 40);
  some.bare_ps
      = [bare = some.bare_ps](const Point& from, const Point& to) { return from.second < 0 ? std::numeric_limits<double>::infinity() : bare(from, to); };
  const auto places = clock_ways(leaves, {0, -60}, bar, some);
  ASSERT_FALSE(places.empty());
  size_t crossings = 0;
  for (const auto& p : places) {
    const auto& from = places.at(p.up);
    if (std::abs(p.x - from.x) > 25) {
      ++crossings;
      EXPECT_LE(from.x, 20);
      EXPECT_GE(p.x, 50);
      EXPECT_GE(from.y, 0);
      EXPECT_LE(p.y, 40);
      EXPECT_LE(std::abs(p.x - from.x) + std::abs(p.y - from.y), 40);
    }
  }
  EXPECT_EQ(crossings, 1u);
  EXPECT_NEAR(way_um(places, 0, leaves[0]), 220, 15);
}

TEST(ClockWays, APortInTheCornerOfTheDieReachesTheCore) {
  // It is below the core and left of it, where no stage can stand.
  constexpr double far = 1e9;
  const std::vector<Clock_obstacle> outside{
      {-far, -far, far,   2},
      {-far,  198, far, far},
      {-far, -far,   2, far},
      { 198, -far, far, far}
  };
  const std::vector<Point> leaves{
      {90, 120}
  };
  const auto places = clock_ways(leaves, {0, 0}, outside, cost(.9));
  ASSERT_FALSE(places.empty());
  EXPECT_EQ(places.back().x, 2);
  EXPECT_EQ(places.back().y, 2);
  EXPECT_NEAR(way_um(places, 0, leaves[0]), 206, 10);
}

TEST(ClockWays, ABareWireCrossesAnObstacleWhenItIsSoonerOrTheOnlyWay) {
  const std::vector<Clock_obstacle> bar{
      {20, -200, 30, 200}
  };
  const std::vector<Point> leaves{
      {50, 0}
  };
  EXPECT_NEAR(way_um(clock_ways(leaves, {0, 0}, bar, cost(.9)), 0, leaves[0]), 50, 5);
  const std::vector<Clock_obstacle> ring{
      {20, -30, 80, -10},
      {20,  10, 80,  30},
      {20, -30, 40,  30},
      {60, -30, 80,  30}
  };
  EXPECT_FALSE(clock_ways(leaves, {0, 0}, ring, cost(.9)).empty());
  EXPECT_TRUE(clock_ways(leaves, {0, 0}, ring, cost(.9, 10)).empty());
}
