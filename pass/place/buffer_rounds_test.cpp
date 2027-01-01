// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "buffer_rounds.hpp"

#include <algorithm>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
using Refusals = std::vector<std::string_view>;

gcell::Buffer_assignment tree(std::vector<std::string> masters, std::vector<gcell::Buffer_branch> branches, std::vector<int> root,
                              std::vector<std::string> sinks) {
  gcell::Buffer_assignment planned;
  planned.master = "buf";
  planned.masters = std::move(masters);
  planned.topology = {std::move(branches), std::move(root)};
  planned.sinks = std::move(sinks);
  for (size_t i = 0; i < planned.masters.size(); ++i) {
    planned.instances.push_back(std::string(gcell::kRepeater_prefix) + planned.sinks.front().substr(0, 1) + "_" + std::to_string(i));
  }
  return planned;
}

// Slacks in ns with a clock of 1 ns, as a library in ns gives them.
Timing_feedback timed(double wns, double tns, double area) {
  Timing_feedback timing;
  timing.time_unit_ps = 1000;
  timing.clock_period = 1;
  timing.wns = wns;
  timing.tns = tns;
  timing.hold_wns = 0;
  timing.area = area;
  return timing;
}

TEST(BufferRounds, TellsWhichTreesArePlannedDifferently) {
  gcell::Buffer_assignments best;
  best["a:Y"] = tree(
      {
          "small"
  },
      {{4, {0, 1}}}, {-1}, {"a1:A", "a2:A"});
  best["b:Y"] = tree(
      {
          "small"
  },
      {{4, {0}}}, {-1, 1}, {"b1:A", "b2:A"});
  best["c:Y"] = tree(
      {
          "small"
  },
      {{4, {0}}}, {-1}, {"c1:A"});
  best["d:Y"] = best["c:Y"];
  auto next = best;
  EXPECT_TRUE(changed_trees(best, next).empty());
  next["b:Y"].masters = {"large"};
  next["c:Y"].topology.branches.front().tile = 5;
  next.erase("d:Y");
  next["e:Y"] = best["a:Y"];
  EXPECT_EQ(changed_trees(best, next), (Tree_drivers{"b:Y", "c:Y", "d:Y", "e:Y"}));
}

TEST(BufferRounds, SameBranchIndicesCanDriveDifferentPinsOrUseDifferentCells) {
  gcell::Buffer_assignments best;
  best["a:Y"] = tree(
      {
          "small", "small"
  },
      {{4, {0}}, {4, {1}}}, {-1, -2}, {"a1:A", "a2:A"});
  best["b:Y"] = best["a:Y"];
  best["b:Y"].masters.clear();
  best["c:Y"] = best["a:Y"];
  auto next = best;
  std::swap(next["a:Y"].sinks[0], next["a:Y"].sinks[1]);
  next["b:Y"].master = "large";
  next["c:Y"].forks.push_back({0, 1, "pair", "A", "Y", "Z"});
  EXPECT_EQ(changed_trees(best, next), (Tree_drivers{"a:Y", "b:Y", "c:Y"}));
}

// Judged against the plan before it, when no other one was kept.
Refusals refused(const Timing_feedback& best, const Timing_feedback& next, double least_area = 1) {
  Reached_slack reached;
  reached.add(best);
  return plan_refusals(best, reached, next, least_area);
}

TEST(BufferRounds, AFasterPlanIsNotRefusedForNoise) {
  const auto best = timed(-.100, -5, 100);
  // Both slacks move by less than the wires are known, and the longest path anywhere grows.
  auto next = timed(-.1004, -5.009, 90);
  next.delay = best.delay + 1;
  EXPECT_EQ(refused(best, next), Refusals{});
  // A gain in total slack that is worth something, for a hold loss that the repair after routing takes care of.
  next = timed(-.100, -4, 101);
  next.hold_wns = -.02;
  next.electrical_excess = 3;
  next.violations = 2;
  EXPECT_EQ(refused(best, next), Refusals{});
  next.hold_wns = -.2;
  EXPECT_EQ(refused(best, next), Refusals{"hold_wns"});
}

TEST(BufferRounds, TheHoldLossOfAFasterPlanIsAShareOfTheCriticalPath) {
  for (const double period : {.05, 1., 20.}) {
    auto best = timed(-.1 * period, -5 * period, 100), next = timed(-.05 * period, -4 * period, 100);
    best.clock_period = next.clock_period = period;
    for (const double loss : {.04, .07}) {
      next.hold_wns = -loss * period;
      EXPECT_EQ(refused(best, next), loss > .05 ? Refusals{"hold_wns"} : Refusals{}) << period;
    }
  }
}

TEST(BufferRounds, ASlowerPlanIsRefusedWhateverItsArea) {
  const auto best = timed(-.100, -5, 100);
  EXPECT_EQ(refused(best, timed(-.102, -5, 50)), Refusals{"setup_wns"});
  EXPECT_EQ(refused(best, timed(-.100, -5.2, 50)), Refusals{"setup_tns"});
  // A plan that the timer can't judge is none.
  auto unknown = timed(-.05, -1, 50);
  unknown.wns.reset();
  EXPECT_EQ(refused(best, unknown), Refusals{"no_timing"});
  unknown.wns = std::numeric_limits<double>::quiet_NaN();
  EXPECT_EQ(refused(best, unknown), Refusals{"no_timing"});
  unknown = timed(-.05, -1, 50);
  unknown.delay = std::numeric_limits<double>::infinity();
  EXPECT_EQ(refused(best, unknown), Refusals{"no_timing"});
}

TEST(BufferRounds, AreaCountsWhenTheTimeIsTheSame) {
  const auto best = timed(-.100, -5, 100);
  EXPECT_EQ(refused(best, timed(-.100, -5, 98)), Refusals{});
  EXPECT_EQ(refused(best, timed(-.100, -5, 99.5)), Refusals{"no_improvement"});
  auto worse = timed(-.100, -5, 98);
  worse.violations = 1;
  EXPECT_EQ(refused(best, worse), Refusals{"electrical"});
  // Hold slack costs area again when it is repaired.
  worse = timed(-.100, -5, 98);
  worse.hold_wns = -.02;
  EXPECT_EQ(refused(best, worse), Refusals{"hold_wns"});
}

TEST(BufferRounds, OnlyAGainThatIsWorthItOutranksElectricalTrouble) {
  auto best = timed(-.100, -5, 100), next = timed(-.0994, -5, 100);  // above the noise, below 1% of what fails
  best.violations = 40;
  best.electrical_excess = 10;
  next.violations = 43;
  next.electrical_excess = 10;
  EXPECT_EQ(refused(best, next), Refusals{"electrical"});
  // A missing TNS measurement must not turn a small WNS gain into a material one.
  auto partial = best;
  partial.tns.reset();
  next.tns.reset();
  EXPECT_EQ(refused(partial, next), Refusals{"electrical"});
  next.tns = best.tns;
  next.wns = -.098;
  EXPECT_EQ(refused(best, next), Refusals{});
  // The excess is a sum over many estimated wires.
  next = timed(-.100, -5, 90);
  next.violations = 40;
  next.electrical_excess = 10.01;
  EXPECT_EQ(refused(best, next), Refusals{});
  next.electrical_excess = 10.1;
  EXPECT_EQ(refused(best, next), Refusals{"electrical"});
}

TEST(BufferRounds, SmallLossesDoNotAddUp) {
  const auto first = timed(-.100, -5, 100), second = timed(-.1004, -5.008, 90), third = timed(-.1008, -5.016, 80);
  Reached_slack reached;
  reached.add(first);
  EXPECT_EQ(plan_refusals(first, reached, second, 1), Refusals{});
  reached.add(second);
  EXPECT_EQ(plan_refusals(second, reached, third, 1), (Refusals{"setup_wns", "setup_tns"}));
  // Nor does the hold slack that faster plans may cost.
  auto held = timed(-.09, -4, 100), next = timed(-.08, -3, 100);
  held.hold_wns = -.03;
  next.hold_wns = -.06;
  reached.add(held);
  EXPECT_EQ(plan_refusals(held, reached, next, 1), Refusals{"hold_wns"});
  // A plan for room may stay where the plan before it has brought hold.
  auto smaller = timed(-.09, -4, 90);
  smaller.hold_wns = -.03;
  EXPECT_EQ(plan_refusals(held, reached, smaller, 1), Refusals{});
  // A clock that is met stays met, however little is missing.
  EXPECT_EQ(refused(timed(.01, 0, 100), timed(-.0001, -.0001, 50)), Refusals{"setup_wns"});
}

// A plan whose trees change for time and for room at once.
Refusals refused_joint(const Timing_feedback& best, const Timing_feedback& next) {
  Reached_slack reached;
  reached.add(best);
  return plan_refusals(best, reached, next, 0, Plan_goal::joint);
}

TEST(BufferRounds, SingleCornerHoldHasACostButDoesNotVetoSetup) {
  auto best = timed(-.23, -4, 100), next = timed(-.21, -3, 101);
  best.hold_wns = -.15;
  next.hold_wns = -.17;
  EXPECT_EQ(refused_joint(best, next), Refusals{"hold_wns"});
  best.single_corner = next.single_corner = true;
  EXPECT_TRUE(refused_joint(best, next).empty());
  next.hold_wns = -.26;
  EXPECT_EQ(refused_joint(best, next), Refusals{"hold_wns"});
  next.hold_wns = -.17;
  next.hold_tns = -1;
  EXPECT_EQ(refused_joint(best, next), Refusals{"hold_wns"});
  next.hold_wns.reset();
  EXPECT_EQ(refused_joint(best, next), Refusals{"no_timing"});
}

TEST(BufferRounds, ClockCoverageIncludesSourceAndEdge) {
  auto best = timed(-.23, -4, 100), next = timed(-.21, -3, 100);
  using Bindings = Timing_feedback::Clock_bindings;
  best.clocks = std::make_shared<Bindings>(Bindings{
      {"reg/CK", "clk", false}
  });
  for (const auto& bad : Bindings{
           {"other/CK",  "clk", false},
           {  "reg/CK", "clk2", false},
           {  "reg/CK",  "clk",  true}
  }) {
    next.clocks = std::make_shared<Bindings>(Bindings{bad});
    EXPECT_EQ(refused_joint(best, next), Refusals{"clock_coverage"});
  }
  next.clocks = std::make_shared<Bindings>(Bindings{
      {"mem/CK", "clk", false},
      {"reg/CK", "clk", false}
  });
  EXPECT_TRUE(refused_joint(best, next).empty());
}

TEST(BufferRounds, AJointPlanIsNotRefusedForNoise) {
  const auto best = timed(-.100, -5, 100);
  // One of the two slacks gains, and the other one loses less than the wires are known.
  EXPECT_EQ(refused_joint(best, timed(-.1004, -4, 101)), Refusals{});
  EXPECT_EQ(refused_joint(best, timed(-.080, -5.009, 101)), Refusals{});
  EXPECT_EQ(refused_joint(best, timed(-.102, -4, 90)), Refusals{"setup_wns"});
  EXPECT_EQ(refused_joint(best, timed(-.080, -5.2, 90)), Refusals{"setup_tns"});
  // Any room counts, but noise in the slacks pays for none.
  EXPECT_EQ(refused_joint(best, timed(-.100, -5, 99.9)), Refusals{});
  EXPECT_EQ(refused_joint(best, timed(-.0999, -5, 100.1)), Refusals{"no_improvement"});
}

TEST(BufferRounds, AJointPlanThatGainsMuchTimeMayStressSomePins) {
  const auto best = timed(-.500, -459, 100);
  auto next = timed(-.300, -137, 101);
  next.violations = 12;
  next.electrical_excess = 40;
  EXPECT_EQ(refused_joint(best, next), Refusals{});
  next = timed(-.500, -459, 99);
  next.violations = 1;
  EXPECT_EQ(refused_joint(best, next), Refusals{"electrical"});
}

TEST(BufferRounds, AJointPlanPaysForLostHoldWithSetup) {
  auto best = timed(-.500, -800, 100), next = timed(-.420, -700, 101);
  best.hold_wns = -.120;
  next.hold_wns = -.139;
  EXPECT_EQ(refused_joint(best, next), Refusals{});
  next.hold_wns = -.141;  // more than a quarter of what the worst setup slack gains
  EXPECT_EQ(refused_joint(best, next), Refusals{"hold_wns"});
  next.wns = -.500;  // the total alone pays for no more than a hundredth of the period
  next.hold_wns = -.129;
  EXPECT_EQ(refused_joint(best, next), Refusals{});
  next.hold_wns = -.131;
  EXPECT_EQ(refused_joint(best, next), Refusals{"hold_wns"});
  next = timed(-.200, -100, 90);  // a hold that was met stays met
  next.hold_wns = -.001;
  best.hold_wns = 0;
  EXPECT_EQ(refused_joint(best, next), Refusals{"hold_wns"});
}

TEST(BufferRounds, WithoutAClockTheLongestPathIsTheScale) {
  auto best = timed(-.100, -5, 100), next = timed(-.1004, -5.009, 90);
  best.clock_period = next.clock_period = 0;
  best.delay = next.delay = 1.1;
  EXPECT_EQ(refused(best, next), Refusals{});
}

TEST(BufferRounds, OtherCellSizesAreJudgedLikeAJointPlan) {
  auto best = timed(-.100, -5, 100);
  best.hold_wns = -.05;
  best.violations = 2;
  best.electrical_excess = 1;
  auto next = best;
  EXPECT_EQ(size_refusals(best, next), Refusals{"no_improvement"});
  // A limit that holds again is worth its area, also without any setup gain.
  next.area = 101;
  EXPECT_EQ(size_refusals(best, next), Refusals{"no_improvement"});
  next.violations = 1;
  EXPECT_EQ(size_refusals(best, next), Refusals{});
  next.violations = 2;
  next.electrical_excess = .5;
  EXPECT_EQ(size_refusals(best, next), Refusals{});
  // One cell is little of the whole design. What sums in another order differ by is no saving.
  next = best;
  next.area = 99.99;
  EXPECT_EQ(size_refusals(best, next), Refusals{});
  next.area = 100 - 1e-9;
  EXPECT_EQ(size_refusals(best, next), Refusals{"no_improvement"});
  // Setup pays for hold.
  next = timed(-.080, -4, 101);
  next.hold_wns = -.055;
  EXPECT_EQ(size_refusals(best, next), Refusals{});
  next.hold_wns = -.08;
  EXPECT_EQ(size_refusals(best, next), Refusals{"hold_wns"});
}

TEST(BufferRounds, WithoutAClockOtherCellSizesAreJudgedByTheLongestPath) {
  Timing_feedback best;
  best.delay = 200;
  best.area = 100;
  auto next = best;
  next.area = 99;
  next.delay = 201;
  EXPECT_EQ(size_refusals(best, next), Refusals{});
  next.delay = 203;
  EXPECT_EQ(size_refusals(best, next), Refusals{"max_delay"});
  next.area = 101;
  next.delay = 197;
  EXPECT_EQ(size_refusals(best, next), Refusals{});
  next.delay = 199;
  EXPECT_EQ(size_refusals(best, next), Refusals{"no_improvement"});
}

TEST(BufferRounds, SettlesOnlyTheChangedTreesThatGotWorse) {
  gcell::Buffer_assignments best, next;
  best["a:Y"] = tree(
      {
          "small"
  },
      {{4, {0}}}, {-1}, {"a1:A"});
  best["b:Y"] = tree(
      {
          "small"
  },
      {{4, {0}}}, {-1}, {"b1:A"});
  best["c:Y"] = tree(
      {
          "small"
  },
      {{4, {0}}}, {-1}, {"c1:A"});
  best["d:Y"] = tree(
      {
          "small"
  },
      {{4, {0}}}, {-1}, {"d1:A"});
  next = best;
  for (const char* driver : {"a:Y", "b:Y", "c:Y"}) {
    next[driver].masters = {"large"};
  }
  auto before = timed(-.1, -1, 100), after = before;
  const auto slack = [](Timing_feedback& timing, const char* pin, double value) { timing.pin(pin).slack = value; };
  for (auto* timing : {&before, &after}) {
    for (const char* pin : {"a1:A", "b1:A", "c1:A", "d1:A"}) {
      slack(*timing, pin, -.05);
    }
  }
  slack(after, "a1:A", -.08);  // its new tree is slower
  slack(after, "b1:A", -.02);  // faster
  slack(after, "d1:A", -.09);  // slower, but its tree is the same
  // The output of a new repeater is over its limit. It has no pin in the plan before.
  after.pin(next["c:Y"].instances.front() + ":Y").electrical_excess = 1;
  const auto changed = changed_trees(best, next);
  ASSERT_EQ(changed, (Tree_drivers{"a:Y", "b:Y", "c:Y"}));
  EXPECT_EQ(worse_trees(before, after, best, next, changed, false), (Tree_drivers{"a:Y", "c:Y"}));
  // Hold slack counts when that is why the plan was refused.
  slack(after, "a1:A", -.05);
  after.pin(next["c:Y"].instances.front() + ":Y").electrical_excess = 0;
  before.pin("b1:A").hold_slack = .01;
  after.pin("b1:A").hold_slack = -.01;
  EXPECT_EQ(worse_trees(before, after, best, next, changed, false), Tree_drivers{});
  EXPECT_EQ(worse_trees(before, after, best, next, changed, true), Tree_drivers{"b:Y"});
  // The edge at the output of a load depends on the edge at its input. Its slack can have other reasons.
  after.pin("b1:A").hold_slack = .01;
  before.pin("c1:Y").slack = -.05;
  after.pin("c1:Y").slack = -.06;
  EXPECT_EQ(worse_trees(before, after, best, next, changed, false), Tree_drivers{});
  after.pin("c1:Y").violations = 1;
  EXPECT_EQ(worse_trees(before, after, best, next, changed, false), Tree_drivers{"c:Y"});
}

// A plan that lacks room at a few places gives back only the trees there.
TEST(BufferRounds, FindsTheChangedTreesThatLackRoom) {
  physical::Floorplan frame;
  gcell::Hints plan;
  plan.cols = 10;
  plan.rows = 10;
  const auto planned = [&](const std::string& name, int tile) {
    plan.buffers[name + ":Y"] = tree(
        {
            "small"
    },
        {{tile, {0}}}, {-1}, {name + "1:A"});
    plan.nets[name].kind = gcell::Hints::routed;
    plan.nets[gcell::stage_net(plan.buffers[name + ":Y"].instances.front())].kind = gcell::Hints::routed;
    physical::Net net;
    net.name = name;
    net.connections = {
        {name + "1", "A"},
        {      name, "Y"}
    };
    frame.nets.push_back(net);
  };
  for (const char* name : {"a", "b", "c", "d", "e", "f", "g"}) {
    planned(name, 99);
  }
  const auto behind = [&](const char* driver) -> gcell::Hints::Net& { return plan.nets.at(gcell::stage_net(plan.buffers.at(driver).instances.front())); };
  behind("a:Y").pressure = 1.5F;                      // a wire of its stage crosses a full edge
  plan.nets.at("b").kind = gcell::Hints::unresolved;  // no way to its stage
  Legroute_plan_report checked;
  const auto full = [&](const char* term, int col, int row) { checked.full_gcells.push_back({term, col, row, 0, 0, 1.2}); };
  full("pins", 3, 2);
  plan.buffers.at("c:Y").topology.branches.front().tile = 23;
  full("density", 5, 5);  // the limit is one of the 5 x 5 gcells around it
  plan.buffers.at("d:Y").topology.branches.front().tile = 73;
  plan.buffers.at("e:Y").topology.branches.front().tile = 52;
  full("route_h", 8, 8);  // that says nothing about the wires of a tree that stands there
  plan.buffers.at("f:Y").topology.branches.front().tile = 88;
  behind("g:Y").pressure = 1.5F;  // on the full edge as well, but it was there before
  EXPECT_EQ(crowding_trees(frame, plan, checked, {"a:Y", "b:Y", "c:Y", "d:Y", "e:Y", "f:Y"}), (Tree_drivers{"a:Y", "b:Y", "c:Y", "d:Y"}));
}

// A pin with slack to spare may lose some: that is how the room is won.
TEST(BufferRounds, ANetThatPaysWithSlackIsNotWorse) {
  gcell::Buffer_assignments best, next;
  best["a:Y"] = tree(
      {
          "large"
  },
      {{4, {0}}}, {-1}, {"a1:A"});
  next["a:Y"] = tree(
      {
          "small"
  },
      {{4, {0}}}, {-1}, {"a1:A"});
  auto before = timed(-.1, -1, 100), after = before;
  before.pin("a1:A").slack = .30;
  after.pin("a1:A").slack = .25;
  EXPECT_TRUE(worse_trees(before, after, best, next, {"a:Y"}, false).empty());
  after.pin("a1:A").slack = -.01;
  EXPECT_EQ(worse_trees(before, after, best, next, {"a:Y"}, false), Tree_drivers{"a:Y"});
}

// Rounds without a design. Each plan gives the trees of a and b, unless they are settled, a stage of the next strength.
class Rounds : public ::testing::Test {
protected:
  Rounds() {
    auto start = std::make_shared<gcell::Hints>();
    start->cols = start->rows = 10;
    for (const std::string name : {"a", "b"}) {
      start->buffers[name + ":Y"] = tree(
          {
              "0"
      },
          {{4, {0}}}, {-1}, {name + "1:A"});
    }
    first = start;
    expanded.timing = timed(-.100, -5, 100);
    steps.plan = [this](Plan_revision revision, const Timing_feedback& timing, Legroute_plan_report& checked) {
      asked.push_back(revision);
      times.push_back(*timing.wns);
      auto next = *revision.plan;
      for (auto& [driver, planned] : next.buffers) {
        if (!revision.settled.contains(driver)) {
          planned.masters = {std::to_string(asked.size())};
        }
      }
      if (asked.size() <= crowded) {  // over a full edge behind the driver of a
        checked.overflow_tracks = 1;
        next.nets[gcell::stage_net(next.buffers.at("a:Y").instances.front())].pressure = 2;
      }
      return next;
    };
    steps.realize = [this](std::shared_ptr<gcell::Hints> plan, Virtual_expansion&) {
      Repair_result result;
      if (const auto round = built.size(); round < results.size()) {
        result.timing = results[round];
      }
      built.push_back(std::move(plan));
      return result;
    };
    steps.area = [](const auto&) { return 100.; };
  }
  Buffer_rounds run(unsigned rounds) {
    Virtual_expansion stats;
    return revise_buffer_plan(physical::Floorplan{}, first, steps, rounds, false, expanded, stats);
  }
  std::shared_ptr<const gcell::Hints> first;
  Round_steps steps;
  Repair_result expanded;
  size_t crowded = 0;                                // the first plans that lack room
  std::vector<Timing_feedback> results;              // of the plans that are built
  std::vector<Plan_revision> asked;                  // what each plan starts from
  std::vector<double> times;                         // and with which timing
  std::vector<std::shared_ptr<gcell::Hints>> built;  // the plans that were built
};

TEST_F(Rounds, StableTreeSleepsUntilItsLoadChanges) {
  steps.local = true;
  auto plan = std::make_shared<gcell::Hints>(*first);
  plan->buffers.at("b:Y").topology.branches.front().tile = 77;
  first = plan;
  const auto propose = steps.plan;
  steps.plan = [&](Plan_revision revision, const Timing_feedback& timing, Legroute_plan_report& checked) {
    auto next = propose(revision, timing, checked);
    next.buffers.at("b:Y") = first->buffers.at("b:Y");
    return next;
  };
  results = {timed(-.080, -4, 100), timed(-.070, -3, 100), timed(-.060, -2, 100)};
  for (auto* sample : {&*expanded.timing, &results[0], &results[1], &results[2]}) {
    sample->pin("b:Y").slew = .03;
    sample->pin("b1:A").slack = -.02;
  }
  results[1].pin("b:Y").slew = .04;
  const auto done = run(3);
  ASSERT_GE(done.kept, 3u);
  EXPECT_TRUE(asked.at(0).settled.empty());
  EXPECT_TRUE(asked.at(1).settled.contains("b:Y"));
  EXPECT_FALSE(asked.at(2).settled.contains("b:Y"));
}

TEST_F(Rounds, RejectedProjectionLeavesOtherTreesEligibleOnTheRepairedFrame) {
  steps.local = true;
  steps.projected = true;
  results = {timed(-.110, -6, 100), timed(-.080, -4, 100)};
  expanded.timing->pin("a:Y").slack = -.100;
  results.front().pin("a:Y").slack = -.110;
  const auto done = run(2);
  ASSERT_EQ(done.plans, 2u);
  EXPECT_EQ(asked[1].settled, Tree_drivers{"a:Y"});
  EXPECT_EQ(done.kept, 1u);
  EXPECT_EQ(done.plan, built[1]);
  EXPECT_EQ(done.plan->buffers.at("a:Y").masters.front(), "0");
  EXPECT_EQ(done.plan->buffers.at("b:Y").masters.front(), "2");
}

TEST_F(Rounds, JointRevisionKeepsARealGainAndProtectsHold) {
  steps.local = true;
  results = {timed(-.080, -4, 102), timed(-.060, -3, 101)};
  results[1].hold_wns = -.020;
  const auto done = run(2);
  ASSERT_EQ(asked.size(), 2u);
  EXPECT_TRUE(asked.front().joint);
  EXPECT_EQ(done.kept, 1u);
  EXPECT_EQ(done.plan, built[0]);
  EXPECT_EQ(expanded.timing->hold_wns, 0.);
}

TEST_F(Rounds, AJointRevisionIsJudgedByWhatItIsWorth) {
  steps.local = true;
  steps.window_percent = 10;
  const auto with = [](Timing_feedback timing, double hold, unsigned violations) {
    timing.hold_wns = hold;
    timing.violations = violations;
    return timing;
  };
  struct Case {
    const char* name;
    Timing_feedback before, after;
    unsigned kept;
  };
  const Case cases[] = {
      {"a hold that fails loses a hundredth of the gain", with(timed(-.50, -800, 100), -.108, 0), with(timed(-.40, -700, 101), -.109, 0), 1},
      {"the total halves and the worst slack loses noise", timed(-.3050, -24, 100), timed(-.3053, -11, 101), 1},
      {"one more pin over a limit for a fifth of the period", with(timed(-.50, -459, 100), 0, 5), with(timed(-.30, -137, 101), 0, 6), 1},
      {"noise pays for no area", timed(-.50, -459, 100), timed(-.49999, -459, 102), 0},
      {"less area while a met clock has less to spare", timed(.13114, 0, 102), timed(.13112, 0, 101), 1},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.name);
    asked.clear();
    built.clear();
    expanded.timing = test.before;
    results = {test.after, test.after};
    EXPECT_EQ(run(2).kept, test.kept);
    EXPECT_EQ(expanded.timing->area, test.kept ? test.after.area : test.before.area);
    if (test.kept) {
      EXPECT_EQ(asked.size(), 2u) << "the next revision starts from the kept one";
    }
  }
}

TEST_F(Rounds, SmallLossesOfJointRevisionsDoNotAddUp) {
  steps.local = true;
  // Each one saves room and is slower than the one before it by less than the wires are known. Together they are slower by more.
  results = {timed(-.1004, -5, 99), timed(-.1008, -5, 98), timed(-.1004, -5, 97)};
  for (auto& timing : results) {
    timing.pin("a1:A").slack = -.05;
  }
  results[1].pin("a1:A").slack = -.09;
  const auto done = run(3);
  EXPECT_EQ(done.plans, 3u);
  EXPECT_EQ(done.kept, 2u);
  EXPECT_EQ(done.plan, built[2]);
  EXPECT_EQ(asked[2].plan, built[0]) << "the second plan was refused";
}

TEST_F(Rounds, JointRevisionCanRecoverAreaAfterSetupPasses) {
  steps.local = true;
  expanded.timing = timed(.010, 0, 100);
  results = {timed(.010, 0, 99.9)};
  const auto done = run(1);
  ASSERT_EQ(asked.size(), 1u);
  EXPECT_TRUE(asked.front().joint);
  EXPECT_EQ(done.kept, 1u);
  EXPECT_EQ(done.plan, built[0]);
}

TEST_F(Rounds, OutsideTheTimingWindowRevisionsMustSaveRoom) {
  steps.local = true;
  steps.window_percent = 10;
  expanded.timing = timed(.120, 0, 100);
  results = {timed(.130, 0, 102)};
  const auto done = run(1);
  ASSERT_EQ(asked.size(), 1u);
  EXPECT_TRUE(asked.front().narrow);
  EXPECT_FALSE(asked.front().joint);
  EXPECT_EQ(done.kept, 0u);
  EXPECT_EQ(expanded.timing->area, 100);
}

TEST_F(Rounds, GoOnFromTheBestPlan) {
  results = {timed(-.080, -4, 100), timed(-.090, -4, 100), timed(-.070, -3, 100)};
  for (auto& timing : results) {
    timing.pin("a1:A").slack = -.05;
  }
  results[1].pin("a1:A").slack = -.09;  // the second plan is slower, and that is the net of a
  const auto done = run(3);
  ASSERT_GE(asked.size(), 3u);
  EXPECT_EQ(asked[0].plan, first);
  EXPECT_EQ(asked[1].plan, built[0]) << "the first plan was better";
  EXPECT_EQ(asked[2].plan, built[0]) << "the second one was not";
  EXPECT_EQ(times[2], -.080);
  EXPECT_EQ(asked[2].settled, Tree_drivers{"a:Y"});
  EXPECT_FALSE(asked[2].narrow);
  EXPECT_EQ(done.plan, built[2]);
  EXPECT_EQ(done.plan->buffers.at("a:Y").masters, built[0]->buffers.at("a:Y").masters);
  EXPECT_EQ(done.kept, 2u);
  EXPECT_EQ(done.plans, 4u) << "three for time and one for room, which could not be timed";
  EXPECT_TRUE(asked.back().narrow);
  EXPECT_EQ(asked.back().settled, Tree_drivers{});
  EXPECT_EQ(expanded.timing->wns, -.070);
}

// A realized plan is as large as the design.
TEST_F(Rounds, OnlyTheBestPlanStaysInMemory) {
  results = {timed(-.090, -4, 100), timed(-.095, -4, 100), timed(-.080, -4, 100)};
  std::vector<std::weak_ptr<hhds::Graph>> netlists;
  const auto alive = [&] { return std::ranges::count_if(netlists, [](const auto& netlist) { return !netlist.expired(); }); };
  steps.realize = [&, realize = steps.realize](std::shared_ptr<gcell::Hints> plan, Virtual_expansion& stats) {
    EXPECT_EQ(alive(), netlists.empty() ? 0 : 1);
    auto result = realize(std::move(plan), stats);
    result.libraries.push_back(std::make_unique<hhds::GraphLibrary>());
    result.placed.graph = result.libraries.back()->create_io("top")->create_graph();
    netlists.push_back(result.placed.graph);
    return result;
  };
  for (size_t i = 0; i < results.size(); ++i) {  // each refused plan settles one more tree
    results[i].pin(i % 2 ? "a1:A" : "b1:A").slack = -.5;
  }
  run(3);
  ASSERT_EQ(netlists.size(), 4u) << "three for time and one for room, which could not be timed";
  EXPECT_EQ(alive(), 1);
  EXPECT_EQ(netlists[2].lock(), expanded.placed.graph);
}

TEST_F(Rounds, APlanThatLacksRoomTakesNoRound) {
  crowded = 1;
  results = {timed(-.080, -4, 100)};
  const auto done = run(1);
  ASSERT_GE(asked.size(), 2u);
  EXPECT_EQ(asked[1].settled, Tree_drivers{"a:Y"}) << "only the tree that lacks room goes back";
  EXPECT_EQ(done.plan, built[0]);
  EXPECT_EQ(done.kept, 1u);
  // It ends all the same when no plan has room.
  crowded = 1000;
  asked.clear();
  built.clear();
  expanded.timing = timed(-.100, -5, 100);
  steps.plan = [plan = steps.plan, this](Plan_revision revision, const Timing_feedback& timing, Legroute_plan_report& checked) {
    auto next = plan(revision, timing, checked);
    next.buffers["c" + std::to_string(asked.size()) + ":Y"] = next.buffers.at("a:Y");  // a tree of a stage over a full edge, and never the same one
    return next;
  };
  EXPECT_EQ(run(3).plans, 0u);
  EXPECT_EQ(asked.size(), 8u) << "a first plan and three more, for time and for room";
}

TEST_F(Rounds, ATreeThatCannotBeBuiltGoesBack) {
  results = {timed(-.080, -4, 100)};
  steps.realize = [realize = steps.realize, count = 0](std::shared_ptr<gcell::Hints> plan, Virtual_expansion& stats) mutable {
    if (!count++) {
      throw Unrealizable_tree("b:Y", "no site");
    }
    return realize(std::move(plan), stats);
  };
  const auto done = run(2);
  ASSERT_GE(asked.size(), 2u);
  EXPECT_EQ(asked[1].settled, Tree_drivers{"b:Y"});
  EXPECT_EQ(done.kept, 1u);
  // A tree that no plan has changed ends the rounds. The plan before them stays.
  steps.realize = [](std::shared_ptr<gcell::Hints>, Virtual_expansion&) -> Repair_result { throw Unrealizable_tree("z:Y", "no site"); };
  const auto kept = expanded.timing->wns;
  const auto none = run(2);
  EXPECT_EQ(none.kept, 0u);
  EXPECT_EQ(none.plan, first);
  EXPECT_EQ(expanded.timing->wns, kept);
}
}  // namespace
}  // namespace livehd::placement
