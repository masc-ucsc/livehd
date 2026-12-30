// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_bounds.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <utility>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
TEST(ClockBounds, GateEditsKeepBothTransitionsAtEveryActiveCorner) {
  const std::vector<Clock_slack_view> before{
      {"slow", false, {{"gate:E", {-50, 10}}}},
      {"fast", false,  {{"gate:E", {10, 15}}}},
      {"fast",  true,   {{"gate:E", {65, 6}}}},
  };
  auto after = before;
  after[0].pins.at("gate:E")[0] = -40;
  after[1].pins.at("gate:E")[1] = -2;
  after[2].pins.at("gate:E") = {64, 8};
  // Both worst values improved. The fast fall now misses setup and
  // the rise lost hold below the reserve.
  const auto checks = check_gate_slacks(before, after, 80);
  ASSERT_TRUE(checks.same_coverage && checks.setup && checks.hold);
  EXPECT_EQ(checks.setup->corner, "fast");
  EXPECT_EQ(checks.setup->edge, "fall");
  EXPECT_EQ(checks.setup->limit_ps, 0);
  EXPECT_EQ(checks.hold->edge, "rise");
  EXPECT_EQ(checks.hold->excess_ps, 1);
  EXPECT_FALSE(check_gate_slacks(before, after, 64).hold);
  after[1].pins.at("gate:E")[1] = 1;
  EXPECT_FALSE(check_gate_slacks(before, after, 64).setup);
  after[1].pins.at("gate:E")[1] = std::numeric_limits<float>::infinity();
  EXPECT_FALSE(check_gate_slacks(before, after, 64).same_coverage);
  after = before;
  std::swap(after[0], after[1]);
  EXPECT_FALSE(check_gate_slacks(before, after, 64).same_coverage);
  after = before;
  after[2].pins.clear();
  EXPECT_FALSE(check_gate_slacks(before, after, 64).same_coverage);
}

TEST(ClockBounds, AnEditIsRefusedOnlyForWhatItDoesToAPulse) {
  constexpr float none = std::numeric_limits<float>::infinity(), unchecked = std::numeric_limits<float>::quiet_NaN();
  const auto pins = [](std::vector<float> a, std::vector<float> b) {
    return Sink_arrivals{
        {"a:CK", {"clock", 100, {}, std::move(a)}},
        {"b:CK", {"clock", 100, {}, std::move(b)}}
    };
  };
  const auto before = pins({5, none}, {-3, unchecked});
  EXPECT_EQ(pulse_regression(before, before), "");
  EXPECT_EQ(pulse_regression(before, pins({0, none}, {-3, unchecked})), "");
  EXPECT_EQ(pulse_regression(before, pins({5, none}, {-1, 2})), "");  // better, and with one more check
  EXPECT_EQ(pulse_regression(before, pins({-1, none}, {-3, unchecked})), "pulse_width");
  EXPECT_EQ(pulse_regression(before, pins({5, none}, {-4, unchecked})), "pulse_width");
  EXPECT_EQ(pulse_regression(before, pins({5, -none}, {-3, unchecked})), "pulse_width");  // no pulse is left
  EXPECT_EQ(pulse_regression(before, pins({5, none}, {-3, -2})), "pulse_width");          // a new check that fails
  EXPECT_EQ(pulse_regression(before, pins({unchecked, none}, {-3, unchecked})), "missing_pulse_check");
  EXPECT_EQ(pulse_regression(before, pins({none, none}, {-3, unchecked})), "missing_pulse_check");  // a cell without the limit
  EXPECT_EQ(pulse_regression(before, pins({5, none}, {})), "missing_pulse_check");
  // A pin that the edit adds has no other pulse to compare with, and one that it removes has no pulse.
  auto added = before;
  added["c:CK"].pulse_slack_ps = {unchecked, 1};
  EXPECT_EQ(pulse_regression(before, added), "");
  EXPECT_EQ(pulse_regression(added, before), "");
  added.at("c:CK").pulse_slack_ps = {unchecked, -1};
  EXPECT_EQ(pulse_regression(before, added), "pulse_width");
  EXPECT_EQ(pulse_regression({}, {}), "");
}

TEST(ClockBounds, JointLeafArrivalsRespectHoldingEdgesPeriodAndBlockedComponents) {
  auto x = solve_leaf_arrivals(
      {
          0, 50, 50, 50, 40
  },
      {{0, 1, -30, 0}, {1, 2, -20, 0}, {2, 0, 47, 2}, {3, 0, -9, 0}, {0, 3, 0, 0}, {0, 4, -35, 0}, {4, 4, -200, 0}});
  // The two communicating leaves consume 45 ps of hold headroom together.
  EXPECT_NEAR(x[1], 27, 1e-4);
  EXPECT_NEAR(x[2], 45, 1e-4);
  EXPECT_DOUBLE_EQ(x[3], 0);
  EXPECT_DOUBLE_EQ(x[4], 35);
}

TEST(ClockBounds, ImprovesReachableLeavesBesideATightCycle) {
  // Leaves 1 and 2 must move together to preserve the two failing paths.
  // Delaying both by 10 ps and leaf 3 by 30 ps fixes the other two paths.
  std::vector<Leaf_slack_edge> paths{
      {1, 2, -15, 0},
      {2, 1,  -2, 4},
      {0, 1, -10, 0},
      {2, 3, -20, 0}
  };
  EXPECT_EQ(solve_leaf_arrivals({0, 40, 40, 40}, paths), (std::vector<double>{0, 10, 10, 30}));
  std::reverse(paths.begin(), paths.end());
  EXPECT_EQ(solve_leaf_arrivals({0, 40, 40, 40}, paths), (std::vector<double>{0, 10, 10, 30}));
}

TEST(ClockBounds, FixedLaunchAndExhaustedBudgetStillProtectTheirPaths) {
  // Leaf 1 cannot shift without hurting a path to the fixed port. Leaf 2
  // has also consumed its budget. Both can launch into a later leaf.
  const auto x = solve_leaf_arrivals(
      {
          0, 50, 0, 50
  },
      {{1, 0, -8, 0}, {0, 2, -4, 0}, {1, 3, -14, 0}, {2, 3, -20, 0}});
  EXPECT_EQ(x, (std::vector<double>{0, 0, 0, 20}));
}

TEST(ClockBounds, PreservingGlobalHoldCanHideANewViolation) {
  Endpoint_hold before{
      {"A:D", -5},
      {"B:D", -3},
      {"C:D",  1}
  },
      after{{"A:D", -5}, {"B:D", 2}, {"C:D", -2}};
  const auto result = check_clock_bounds(before, after, {}, {}, .05, 0);
  ASSERT_FALSE(result.allowed());
  ASSERT_TRUE(result.hold);
  EXPECT_EQ(result.hold->pin, "C:D");
  EXPECT_DOUBLE_EQ(result.hold->excess_ps, 2);
}
TEST(ClockBounds, RetriesOnlyRegressingSiblingCapturesOnceEach) {
  const Schedule_leaf first{10, 0, false, 10, 100, "parent"};
  const Schedule_leaf second{20, 2, false, 21, 100, "parent"};
  const Schedule_leaf third{30, 1, false, 31, 100, "parent"};
  std::map<Pin_label, Schedule_leaf> captures{
      {"A:D",  first},
      {"B:D", second},
      {"C:D", second},
      {"D:D",  third}
  };
  Endpoint_hold before{
      {"A:D", -20},
      {"B:D",  -4},
      {"C:D",  -3},
      {"D:D",   5},
      {"E:D",  10}
  };
  Endpoint_hold after{
      {"A:D",    -12},
      {"B:D",  -4.1f},
      {"C:D", -3.07f},
      {"D:D",   1.9f},
      {"E:D",      2}
  };
  const auto retry = [&] { return sibling_hold_drives(first, captures, before, after, 2); };
  EXPECT_EQ(retry(), (std::map<uint64_t, unsigned>{
                         {20, 3},
                         {30, 2}
  }));
  after["D:D"] = 1.99999f;
  EXPECT_EQ(retry(), (std::map<uint64_t, unsigned>{
                         {20, 3}
  }));
  captures.at("B:D").parent = "unrelated";
  EXPECT_TRUE(retry().empty());
  captures.at("B:D") = first;
  EXPECT_TRUE(retry().empty());
  captures.at("B:D") = second;
  captures.at("B:D").fixed = true;
  EXPECT_TRUE(retry().empty());
  captures.at("B:D").fixed = false;
  captures.at("B:D").steps = std::numeric_limits<unsigned>::max();
  EXPECT_TRUE(retry().empty());
  captures.erase("B:D");
  EXPECT_TRUE(retry().empty());
}

TEST(ClockBounds, ProtectsTheExistingMarginAtEachPin) {
  Endpoint_hold previous{
      {"A:D", -3},
      {"B:D",  5},
      {"C:D", 22}
  },
      edited{{"A:D", -1}, {"B:D", 5}, {"C:D", 12}};
  EXPECT_TRUE(check_clock_bounds(previous, edited, {}, {}, .05, 12).allowed());
  edited["B:D"] = 4;
  const auto check = check_clock_bounds(previous, edited, {}, {}, .05, 12);
  ASSERT_TRUE(check.hold);
  EXPECT_EQ(check.hold->pin, "B:D");
  EXPECT_DOUBLE_EQ(check.hold->limit_ps, 5);
}
TEST(ClockBounds, UsesEachDomainPeriodAndEveryTransitionRelativeToOriginalArrival) {
  Sink_arrivals base{
      {"A:CK", {"fast", 100, {25, 26, 32, 33, 45, 46, 53, 54}}},
      {"B:CK", {"slow", 400, {25, 26, 32, 33, 45, 46, 53, 54}}}
  };
  auto trial = base;
  trial.at("A:CK").arrivals.back() -= 5;
  trial.at("B:CK").arrivals.front() += 20;
  const auto first = check_clock_bounds({}, {}, base, trial, .05, 0);
  ASSERT_TRUE(first.allowed());
  EXPECT_DOUBLE_EQ(first.max_shift_ps, 20);
  trial.at("A:CK").arrivals.back() -= 2;
  const auto second = check_clock_bounds({}, {}, base, trial, .05, 0);
  ASSERT_TRUE(second.offset);
  EXPECT_EQ(second.offset->pin, "A:CK");
  EXPECT_DOUBLE_EQ(second.offset->excess_ps, 2);
}
TEST(ClockBounds, RequiresTheSameEndpointsClockWaveformsAndDomains) {
  Sink_arrivals base{
      {"A:CK", {"clock", 100, {10, 20, 30, 40}}}
  },
      other = base;
  EXPECT_FALSE(check_clock_bounds(
                   {
                       {"A:D", 1}
  },
                   {{"B:D", 1}}, base, base, .05, 0)
                   .allowed());
  other.at("A:CK").clock = "other_clock";
  EXPECT_FALSE(check_clock_bounds({}, {}, base, other, .05, 0).same_coverage);
  other = base;
  other.at("A:CK").arrivals.pop_back();
  EXPECT_FALSE(check_clock_bounds({}, {}, base, other, .05, 0).same_coverage);
}
TEST(ClockBounds, BalancePassesLackingSlackOnToTheNextLeaves) {
  const std::vector<double> budgets{0, 1000, 1000, 1000};
  const std::vector<size_t> alone(4, 0);
  // Leaf 1 launches a path into leaf 2 that fails by 100 ps; the path from there into leaf 3 has 60 ps to spare.
  auto x = balance_leaf_slacks(budgets, alone,
                               {
                                   {1, 2, -100, 0},
                                   {2, 3,   60, 0}
  });
  EXPECT_EQ(x[1], 0);  // an earlier launch is not on offer: arrivals only move later
  EXPECT_NEAR(x[2], 100, .2);
  EXPECT_NEAR(x[3], 40, .2);
  // Behind leaf 2 comes a port, which cannot wait: both paths end up equally late.
  x = balance_leaf_slacks(budgets, alone,
                          {
                              {1, 2, -100, 0},
                              {2, 0,   60, 0}
  });
  EXPECT_NEAR(x[2], 80, .2);
  // A path that passes asks for nothing, also when another one of the same leaf fails.
  x = balance_leaf_slacks(budgets, alone,
                          {
                              {1, 2,  8, 0},
                              {2, 3, 10, 0},
                              {3, 1, -1, 5}
  });
  EXPECT_NEAR(x[1], 6, .2);  // the margin counts
  EXPECT_EQ(x[2], 0);
  EXPECT_EQ(x[3], 0);
}
TEST(ClockBounds, OnlyPathsThatLimitThePeriodWait) {
  // A period of 100 ps. The leaves 1 and 2 launch into each other and both paths miss by 200 ps, so neither can wait for the other and
  // 300 ps stay the period in reach. The paths into the leaves 3 and 4 fail as well, at 250 and 290 ps.
  const std::vector<double> budgets(6, 1000);
  const std::vector<size_t> alone(6, 0);
  std::vector<double> from_zero = budgets;
  from_zero[0] = 0;
  std::vector<Leaf_slack_edge> edges{
      {1, 2, -200, 0},
      {2, 1, -200, 0},
      {1, 3, -150, 0},
      {1, 4, -190, 0}
  };
  std::vector<Leaf_clock> clocks(6, {0, 100});
  auto x = balance_leaf_slacks(from_zero, alone, edges);
  EXPECT_NEAR(x[3], 150, .2);
  EXPECT_NEAR(x[4], 190, .2);
  x = balance_leaf_slacks(from_zero, alone, edges, clocks, .9);
  EXPECT_EQ(x[3], 0) << "faster than 270 ps already";
  EXPECT_NEAR(x[4], 20, .2) << "down to 270 ps";
  // Another clock has a period of its own in reach, and so have the paths of ports.
  clocks[3].id = 1;
  EXPECT_NEAR(balance_leaf_slacks(from_zero, alone, edges, clocks, .9)[3], 150, .2);
  clocks[3].id = 0;
  edges[2].from = 0;
  EXPECT_NEAR(balance_leaf_slacks(from_zero, alone, edges, clocks, .9)[3], 150, .2);
  // Within reach every failing path counts.
  edges = {
      {1, 2, -20, 0},
      {1, 3,  -5, 0}
  };
  x = balance_leaf_slacks(from_zero, alone, edges, clocks, .9);
  EXPECT_NEAR(x[2], 20, .2);
  EXPECT_NEAR(x[3], 5, .2);
  EXPECT_THROW((void)balance_leaf_slacks(from_zero, alone, edges,
                                         {
                                             {0, 100}
  },
                                         .9),
               std::invalid_argument);
}
// The worst setup slack by clock and apart for the paths of ports, and the worst hold slack, with these delays. The arrival of each leaf too.
struct Balanced {
  std::map<std::pair<size_t, bool>, double> setup;
  double hold = 0;
  std::vector<double> arrival;
};
Balanced balanced(const std::vector<double>& delays, const std::vector<size_t>& above, const std::vector<Leaf_slack_edge>& edges,
                  const std::vector<Leaf_clock>& clocks) {
  Balanced result;
  for (size_t i = 0; i < delays.size(); ++i) {  // here a leaf comes after the one above it
    result.arrival.push_back(delays[i] + (above[i] ? result.arrival[above[i]] : 0.));
  }
  for (const auto& e : edges) {
    const double slack = e.slack_ps - e.margin_ps + result.arrival[e.to] - result.arrival[e.from];
    auto& worst = e.hold ? result.hold : result.setup[{clocks[e.to ? e.to : e.from].id, !e.from || !e.to}];
    worst = std::min(worst, slack);
  }
  return result;
}
TEST(ClockBounds, LeavingOutThePathsThatDoNotLimitThePeriodMakesNoLimitingOneSlower) {
  // The path from leaf 3 to leaf 1 limits the period. A hold path ties leaf 1 to leaf 2: it can only wait when leaf 2 does, although the
  // path into leaf 2 is fast enough.
  const std::vector<Leaf_slack_edge> tied{
      {3, 1, -240, 0},
      {1, 3, 0, 0},
      {3, 2, -65, 0},
      {1, 2, 5, 0, true}
  };
  const std::vector<size_t> alone(4, 0);
  const std::vector<Leaf_clock> clock(4, {0, 500});
  const auto all = balanced(balance_leaf_slacks({0, 400, 400, 400}, alone, tied), alone, tied, clock);
  const auto limiting = balanced(balance_leaf_slacks({0, 400, 400, 400}, alone, tied, clock, .9), alone, tied, clock);
  EXPECT_NEAR(all.setup.at({0, false}), -170, .2);
  EXPECT_NEAR(limiting.setup.at({0, false}), -170, .2);
  // The same over many graphs, with ports, gates and two clocks. No leaf arrives later than without the share, and no hold path gets worse
  // than the worst one without any delay.
  std::mt19937 random(1);
  const auto any = [&](int lo, int hi) { return lo + int(random() % unsigned(hi - lo + 1)); };
  double padding = 0, less = 0;
  for (int graph = 0; graph < 200; ++graph) {
    constexpr int leaves = 16;
    std::vector<double> budgets(leaves, 300);
    budgets[0] = 0;
    std::vector<size_t> above(leaves, 0);
    std::vector<Leaf_clock> clocks(leaves, {0, 500});
    for (int i = 2; i < leaves; ++i) {
      if (any(0, 5) == 0) {
        above[i] = size_t(any(1, i - 1));
      }
      clocks[i].id = size_t(any(0, 3) == 0);
    }
    std::vector<Leaf_slack_edge> edges;
    for (int i = 0; i < 3 * leaves; ++i) {
      const bool hold = any(0, 3) == 0;
      const int from = any(hold, leaves - 1), to = any(hold, leaves - 1);
      if (from != to) {
        edges.push_back({size_t(from), size_t(to), double(hold ? any(-20, 60) : any(-240, 200)), hold ? 5. : 0., hold});
      }
    }
    const auto before = balance_leaf_slacks(budgets, above, edges), after = balance_leaf_slacks(budgets, above, edges, clocks, .9);
    const auto none = balanced(std::vector<double>(leaves, 0), above, edges, clocks);
    const auto was = balanced(before, above, edges, clocks), is = balanced(after, above, edges, clocks);
    for (const auto& [group, slack] : was.setup) {
      EXPECT_GE(is.setup.at(group), slack - .01) << "graph " << graph;
    }
    EXPECT_GE(is.hold, none.hold - .01) << "graph " << graph;
    for (int i = 0; i < leaves; ++i) {
      EXPECT_GE(after[i], 0);
      EXPECT_LE(is.arrival[i], was.arrival[i] + .01) << "graph " << graph << " leaf " << i;
    }
    padding += std::accumulate(before.begin(), before.end(), 0.);
    less += std::accumulate(after.begin(), after.end(), 0.);
  }
  EXPECT_LT(less, .95 * padding);
}
TEST(ClockBounds, APathWithinALeafCountsForThePeriodInReach) {
  const std::vector<size_t> alone(5, 0);
  const std::vector<Leaf_clock> clock(5, {0, 500});
  std::vector<Leaf_slack_edge> edges{
      {1, 2, -150, 0},
      {2, 1, -150, 0},
      {1, 3, -140, 0}
  };
  EXPECT_NEAR(balance_leaf_slacks({0, 400, 400, 400, 400}, alone, edges, clock, .9)[3], 55, .2);  // 585 ps are 90% of the period in reach
  edges.push_back({4, 4, -300, 0});                                                               // no delay helps this one
  EXPECT_EQ(balance_leaf_slacks({0, 400, 400, 400, 400}, alone, edges, clock, .9), std::vector<double>(5, 0));
}
TEST(ClockBounds, BalanceKeepsTheWorstHoldPathAndTheBudget) {
  const std::vector<size_t> alone(5, 0);
  const std::vector<Leaf_slack_edge> edges{
      {1, 2, -100, 0},
      {2, 1, 10, 0, true}, // leaf 2 captures this hold path: 10 ps to spare
      {4, 3, -30, 0, true}, // the worst hold path of the design
  };
  EXPECT_NEAR(balance_leaf_slacks({0, 1000, 1000, 1000, 1000}, alone, edges)[2], 40, .2);
  EXPECT_DOUBLE_EQ(balance_leaf_slacks({0, 1000, 25, 1000, 1000}, alone, edges)[2], 25);
  // With a lower floor for hold, until the setup path has what it lacks. A floor above the worst hold path changes nothing.
  EXPECT_NEAR(balance_leaf_slacks({0, 1000, 1000, 1000, 1000}, alone, edges, {}, 0, -20)[2], 40, .2);
  EXPECT_NEAR(balance_leaf_slacks({0, 1000, 1000, 1000, 1000}, alone, edges, {}, 0, -40)[2], 50, .2);
  EXPECT_NEAR(balance_leaf_slacks({0, 1000, 1000, 1000, 1000}, alone, edges, {}, 0, -530)[2], 100, .2);
  EXPECT_THROW((void)balance_leaf_slacks({0, 1000, 1000, 1000, 1000}, alone, edges, {}, 0, 1), std::invalid_argument);
}
TEST(ClockBounds, LeafDelaysMustGainMoreSetupThanTheyLoseHold) {
  // The same rule with a critical path of 500 ps and of 10 ns.
  for (const double unit : {1., 20.}) {
    const auto pay = [&](const Tree_slack& before, const Tree_slack& after) {
      const auto times = [&](const Tree_slack& tree) { return Tree_slack{unit * tree.setup, unit * tree.hold, unit * tree.setup_tns}; };
      return leaf_delays_pay(times(before), times(after), unit * 500);
    };
    EXPECT_TRUE(pay({-200, -75, -900}, {-180, -77, -800}));
    EXPECT_FALSE(pay({-200, -75, -900}, {-198, -83, -800}));
    EXPECT_FALSE(pay({-200, -75, -900}, {-200, -83, -600})) << "the sum decides only when the worst hold path stays";
    EXPECT_TRUE(pay({-200, -75, -900}, {-200.2, -75.2, -600}));
    EXPECT_FALSE(pay({-200, -75, -900}, {-200, -60, -900})) << "delays are for setup";
    EXPECT_FALSE(pay({-200, -75, -900}, {-202, -75, -600}));
    // Hold that passes, or has no check, can only lose what then fails.
    EXPECT_TRUE(pay({-200, 60, -900}, {-190, 5, -800}));
    EXPECT_FALSE(pay({-200, 60, -900}, {-190, -15, -800}));
    constexpr auto none = std::numeric_limits<double>::infinity();
    EXPECT_TRUE(pay({-200, none, -900}, {-190, none, -800}));
  }
}
using Parts = std::map<uint64_t, uint64_t>;
TEST(ClockBounds, PinsThatCaptureSlowPathsLeaveThoseThatLaunchThem) {
  constexpr auto none = std::numeric_limits<double>::infinity();
  std::vector<Leaf_pin> pins{
      {1, 9, -100,   40},
      {2, 9,   50, -100},
      {3, 9,  -80, none},
      {4, 9, none,  -90}
  };
  const auto split = [&](const Leaf_wait& wait, double most_wait_ps) {
    return split_leaves(pins,
                        {
                            {9, wait}
    },
                        most_wait_ps);
  };
  const Parts together{
      {1, 1},
      {2, 1},
      {3, 1},
      {4, 1}
  },
      apart{{1, 1}, {2, 2}, {3, 1}, {4, 2}};
  // Together none can wait. Apart the pins 1 and 3 can by 70 ps, until pin 1 launches a path that is as late as the one it captures.
  const auto parts = split({.least_gain_ps = 70}, 200);
  EXPECT_EQ(parts.splits, 1u);
  EXPECT_EQ(parts.part, apart);
  EXPECT_EQ(split({.least_gain_ps = 71}, 200).part, together);
  EXPECT_EQ(split({.least_gain_ps = 20}, 19).part, together) << "within reach";
  EXPECT_EQ(split({.aim_ps = -90, .least_gain_ps = 20}, 200).part, together) << "faster than needed";
  // The measured padding is a part of the longest wait.
  EXPECT_EQ(split({.now_ps = 30, .least_gain_ps = 70}, 100).part, apart);
  EXPECT_EQ(split({.now_ps = 31, .least_gain_ps = 70}, 100).part, together);
  // Another leaf keeps its pins.
  const auto others = split_leaves(pins, {}, 200);
  EXPECT_EQ(others.splits, 0u);
  EXPECT_EQ(others.part, together);
  // A pin that cannot leave the leaf stays with the ones that do not wait.
  pins[2].movable = false;
  EXPECT_EQ(split(
                {
                    .least_gain_ps = 5
  },
                200)
                .part,
            (Parts{{1, 1}, {2, 2}, {3, 2}, {4, 2}}));
  // A second leaf does not help a pin that does both itself.
  pins = {
      {1, 9, -100, -100},
      {2, 9,   50,   50}
  };
  EXPECT_EQ(split({.least_gain_ps = 1}, 200).splits, 0u);
}
TEST(ClockBounds, PinsThatLaunchALimitingPathGetTheirOwnLeaf) {
  constexpr auto none = std::numeric_limits<double>::infinity();
  std::vector<Leaf_pin> pins{
      {1, 9, none,   40},
      {2, 9, none, -100},
      {3, 9, -200, none},
      {4, 9, none,  -90},
      {5, 8, none, -100},
      {6, 8, none, -100},
      {7, 7, none, -100},
      {8, 7, none,   10}
  };
  const auto parts = split_launches(pins, {
                                              {9, -80.},
                                              {8, -80.}
  });
  EXPECT_EQ(parts.splits, 1u);
  EXPECT_EQ(parts.part, (Parts{
                            {1, 1},
                            {2, 2},
                            {3, 1},
                            {4, 2},
                            {5, 5},
                            {6, 5},
                            {7, 7},
                            {8, 7}
  }))
      << "a leaf with no other pins stays, and one that is not named";
  EXPECT_EQ(parts.launches, (std::set<uint64_t>{2, 4, 5, 6}));
  EXPECT_EQ(split_launches(pins,
                           {
                               {9, -90.}
  })
                .part,
            (Parts{{1, 1}, {2, 2}, {3, 1}, {4, 1}, {5, 5}, {6, 5}, {7, 7}, {8, 7}}))
      << "slower than the limit";
  pins[1].movable = pins[3].movable = false;
  EXPECT_EQ(split_launches(pins,
                           {
                               {9, -80.}
  })
                .splits,
            0u);
}
TEST(ClockBounds, AmongEqualCutsTheMostDifferentPinsPart) {
  const std::vector<Leaf_pin> pins{
      {1, 9, -100,   50},
      {2, 9,  -98,   50},
      {3, 9,   40,   50},
      {4, 9,   60,   50},
      {5, 9,   90, -100}
  };
  EXPECT_EQ(split_leaves(pins,
                         {
                             {9, {}}
  },
                         200)
                .part,
            (Parts{{1, 1}, {2, 1}, {3, 3}, {4, 3}, {5, 3}}));
}
TEST(ClockBounds, NoOtherDivisionOfALeafLeavesMoreSlack) {
  constexpr auto none = std::numeric_limits<double>::infinity();
  std::mt19937 random(1);
  const auto any = [&](int lo, int hi) { return lo + int(random() % unsigned(hi - lo + 1)); };
  int divided = 0;
  constexpr int leaves = 400, size = 7, all = (1 << size) - 1;
  for (int leaf = 0; leaf < leaves; ++leaf) {
    std::vector<Leaf_pin> pins;
    for (int i = 0; i < size; ++i) {
      pins.push_back({uint64_t(i), 0, double(any(-100, 60)), double(any(-100, 60))});
    }
    const Leaf_wait wait{.now_ps = double(any(0, 30)), .aim_ps = none, .least_gain_ps = 1};
    const double most = any(0, 100);
    // The captured paths of some pins, when these wait until the paths they launch are as late.
    const auto slack = [&](int group) {
      double capture = none, launch = none;
      for (int i = 0; i < size; ++i) {
        if (group >> i & 1) {
          capture = std::min(capture, pins[i].capture_ps);
          launch = std::min(launch, pins[i].launch_ps);
        }
      }
      return capture + std::clamp((launch - capture) / 2, -wait.now_ps, std::max(0., most) - wait.now_ps);
    };
    double best = -none;
    for (int group = 1; group < all; ++group) {
      best = std::max(best, std::min(slack(group), slack(all ^ group)));
    }
    const auto parts = split_leaves(pins,
                                    {
                                        {0, wait}
    },
                                    most);
    ASSERT_EQ(parts.part.size(), pins.size());
    const bool pays = best >= slack(all) + wait.least_gain_ps;
    EXPECT_EQ(parts.splits, pays) << "leaf " << leaf;
    int first = 0;
    for (const auto& [pin, part] : parts.part) {
      first |= int(part == parts.part.at(0)) << pin;
    }
    ASSERT_EQ(first != all, pays) << "leaf " << leaf;
    if (pays) {
      EXPECT_EQ(std::min(slack(first), slack(all ^ first)), best) << "leaf " << leaf;
      ++divided;
    }
  }
  EXPECT_GT(divided, leaves / 10);
  EXPECT_LT(divided, leaves);
}
TEST(ClockBounds, BalanceMovesTheLeavesBehindAGateWithIt) {
  // Leaf 2 also drives the gate of leaf 3, so a later arrival of leaf 2 takes slack from the path that leaf 3 launches into a port.
  const std::vector<Leaf_slack_edge> edges{
      {1, 2, -100, 0},
      {3, 0,   20, 0}
  };
  EXPECT_NEAR(balance_leaf_slacks({0, 1000, 1000, 1000}, {0, 0, 0, 0}, edges)[2], 100, .2);
  EXPECT_NEAR(balance_leaf_slacks({0, 1000, 1000, 1000}, {0, 0, 0, 2}, edges)[2], 60, .2);
  // Leaf 3 needs 50 ps of its own. When leaf 2 then moves, leaf 3 gives up as much of its padding as it inherits.
  const auto x = balance_leaf_slacks(
      {
          0, 1000, 1000, 1000
  },
      {0, 0, 0, 2}, {{1, 3, -50, 0}, {1, 2, -100, 0}});
  EXPECT_NEAR(x[2], 100, .2);
  EXPECT_NEAR(x[3], 0, .2);
  EXPECT_THROW((void)balance_leaf_slacks({0, 1, 1}, {0, 2, 1}, {}), std::invalid_argument);
}

TEST(ClockBounds, InheritedDelayCountsAgainstTheLeafBudget) {
  // The gate needs 60 ps and the downstream leaf needs 150 ps. They share the same 100 ps arrival window.
  const auto x = balance_leaf_slacks(
      {
          0, 100, 100
  },
      {0, 0, 1}, {{0, 1, -60, 0}, {0, 2, -150, 0}});
  EXPECT_DOUBLE_EQ(x[1], 60);
  EXPECT_DOUBLE_EQ(x[1] + x[2], 100);
  // A tighter budget two levels down also constrains the gate, even if the intermediate leaf needs no delay.
  const auto y = balance_leaf_slacks(
      {
          0, 100, 100, 25
  },
      {0, 0, 1, 2}, {{0, 1, -60, 0}});
  EXPECT_DOUBLE_EQ(y[1], 25);
}
TEST(ClockBounds, ALongWaitMayLackMoreThanAShortOne) {
  EXPECT_DOUBLE_EQ(wait_correction_ps(8, 20, .25, 500), 8);
  EXPECT_DOUBLE_EQ(wait_correction_ps(40, 20, .25, 500), 15);
  EXPECT_DOUBLE_EQ(wait_correction_ps(400, 200, .25, 5000), 150);
  EXPECT_DOUBLE_EQ(wait_correction_ps(30, 370, .25, 500), 30);
  EXPECT_DOUBLE_EQ(wait_correction_ps(200, 400, .25, 500), 100) << "a leaf without room for its stages must not ask for ever more";
  EXPECT_DOUBLE_EQ(wait_correction_ps(-5, 400, .25, 500), 0);
  EXPECT_DOUBLE_EQ(wait_correction_ps(200, 400, 0, 500), 15);
}
}  // namespace
}  // namespace livehd::placement
