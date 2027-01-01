// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include <filesystem>
#include <fstream>
#include <sstream>

#include "gtest/gtest.h"
#include "place_internal.hpp"
#include "rapidjson/document.h"

namespace livehd::placement {
namespace {
TEST(Learn, SampleFreezesCoveredGroupsAtControl) {
  place_impl::Density_study study;
  study.colors = {
      {"a", "h", 1000},
      {"b", "h", 1000},
      {"c", "h", 2000}
  };
  study.groups = {
      {{0, 1}, 2000},
      {   {2}, 2000}
  };
  std::array<size_t, 3> counts{density_sample_size(1000), density_sample_size(1000) - 1, density_sample_size(2000)};
  EXPECT_TRUE(study.match_sample(counts, true));
  ASSERT_EQ(study.groups.size(), 1);
  EXPECT_EQ(study.groups.front().colors, std::vector<int>{2});
  ++counts[1];
  EXPECT_TRUE(study.match_sample(counts, false));
  --counts[2];
  EXPECT_FALSE(study.match_sample(counts, false));
  EXPECT_EQ(study.groups.size(), 1);
  EXPECT_FALSE(study.match_sample(counts, true));
  EXPECT_TRUE(study.groups.empty());
}

TEST(Learn, EstimatesPreRouteWorkIndependentlyOfThreadCountAndRouting) {
  Options o;
  o.iterations = 1500;
  o.final_iterations = 1000;
  o.io_iterations = 500;
  o.fp_place = false;
  Learn_phase phase;
  phase.synthesis = true;
  const auto cold = place_impl::estimate_learning(o, phase, true);
  EXPECT_EQ(cold.synthesis, 500u);
  EXPECT_EQ(cold.placement, 3000u);
  EXPECT_EQ(cold.trial, 1000u);
  EXPECT_EQ(cold.limit, 3u);
  o.threads = 4;
  o.legroute = !o.legroute;
  o.legroute_options.global_rounds = 50;
  EXPECT_EQ(place_impl::estimate_learning(o, phase, true).limit, cold.limit);
  phase.synthesis = false;
  EXPECT_EQ(place_impl::estimate_learning(o, phase, false).synthesis, 0u);
  phase.work_percent = 250;
  EXPECT_GT(place_impl::estimate_learning(o, phase, true).limit, 4u);
  phase.iterations = 1000;
  EXPECT_LT(place_impl::estimate_learning(o, phase, true).limit, 5u);
  phase.force = true;
  phase.trials = 2;
  EXPECT_EQ(place_impl::estimate_learning(o, phase, true).limit, 2u);
}

TEST(Learn, ATrialLacksRoomWithTooManyTracksOverOrFullGcells) {
  Legroute_plan_report plan;
  plan.occupied_gcells = 1000;
  EXPECT_TRUE(place_impl::route_lack(plan).none());
  // A placement that routes has a few full gcells and tracks over this early.
  plan.density_full_gcells = 50;
  plan.overflow_tracks = 10;
  EXPECT_TRUE(place_impl::route_lack(plan).none());
  // Open nets and full pins of so short a route say nothing about the placement.
  plan.unrouted = 7;
  plan.hard_pin_gcells = 300;
  EXPECT_TRUE(place_impl::route_lack(plan).none());
  plan.density_full_gcells = 51;
  EXPECT_FALSE(place_impl::route_lack(plan).none());
  EXPECT_EQ(place_impl::route_lack(plan).gcells, 1U);
  plan.density_full_gcells = 0;
  plan.overflow_tracks = 12;
  EXPECT_FALSE(place_impl::route_lack(plan).none());
  EXPECT_EQ(place_impl::route_lack(plan).tracks, 2U);
}

TEST(Learn, NoOtherStartMakesRoomInAFullCore) {
  Legroute_plan_report plan;
  plan.occupied_gcells = 1000;
  place_impl::Trial t;
  EXPECT_FALSE(t.improvable());
  plan.density_full_gcells = 500;
  t.lack = place_impl::route_lack(plan);
  EXPECT_TRUE(t.lacks_room() && t.improvable());
  plan.density_full_gcells = 501;
  t.lack = place_impl::route_lack(plan);
  EXPECT_TRUE(t.lacks_room() && !t.improvable());
  // The start that failed before still has to make way for another one.
  t.doubtful = true;
  EXPECT_TRUE(t.improvable());
  t.doubtful = false;
  t.failed = true;
  EXPECT_TRUE(t.improvable());
}

TEST(Learn, TracksCountBeforeFullGcells) {
  const place_impl::Route_lack tracks{2, 0}, gcells{0, 400}, both{2, 1};
  EXPECT_LT(gcells, tracks);
  EXPECT_LT(tracks, both);
}

TEST(Learn, RoomDecidesBeforeTheWires) {
  const auto trial = [](size_t tracks, double wire) {
    place_impl::Trial t;
    t.ready = t.settled = true;
    t.lack = place_impl::Route_lack{tracks, 0};
    t.wire = wire;
    return t;
  };
  const auto better = [](const place_impl::Trial& t, const place_impl::Trial& base) { return place_impl::improves(t, base, Options{}, .01, 0); };
  auto control = trial(9, 100), fine = trial(0, 120);
  EXPECT_TRUE(better(fine, control));
  EXPECT_FALSE(better(control, fine));
  // Only the study of the color densities measures the demand of the wires.
  control.pressure = .5;
  EXPECT_TRUE(better(fine, control));
  EXPECT_FALSE(better(control, fine));
  // With the same room shorter wires win, unless they crowd more, or nobody knows.
  control.lack = fine.lack;
  fine.wire = 90;
  EXPECT_FALSE(better(fine, control));
  fine.pressure = .6;
  EXPECT_FALSE(better(fine, control));
  fine.pressure = .5;
  EXPECT_TRUE(better(fine, control));
}

TEST(Learn, AStartThatFailedOnceIsNotTakenAgain) {
  place_impl::Trial failed, other;
  for (auto* t : {&failed, &other}) {
    t->ready = t->settled = true;
    t->lack = place_impl::Route_lack{0, 0};
    t->wire = 100;
  }
  failed.wire = 80;
  const auto better = [](const place_impl::Trial& t, const place_impl::Trial& base) { return place_impl::improves(t, base, Options{}, .01, 0); };
  EXPECT_TRUE(better(failed, other));
  // With other options than now, the failure counts for more than the wires, but what the short check measures now counts for more than it.
  failed.doubtful = true;
  EXPECT_TRUE(failed.lacks_room());
  EXPECT_TRUE(better(other, failed));
  EXPECT_FALSE(better(failed, other));
  other.lack = place_impl::Route_lack{5, 0};
  EXPECT_FALSE(better(other, failed));
  EXPECT_TRUE(better(failed, other));
  // With the same options the start fails again, whatever the short check says.
  failed.doubtful = false;
  failed.failed = true;
  EXPECT_TRUE(failed.lacks_room());
  EXPECT_TRUE(better(other, failed));
  EXPECT_FALSE(better(failed, other));
}

TEST(Learn, AQuickSolveKeepsTheCellsApartAndTimesNothing) {
  Options o;
  o.iterations = 1000;
  o.schedule_iterations = 700;
  o.io_iterations = 600;
  o.min_iterations = 40;
  o.initial_density_weight = .01;
  o.density_weight_seed = 3e-9;
  o.macro_timing_interval = 30;
  o.post_density_factor = 4;
  o.ware_as_macro = {"memory"};
  auto quick = o;
  place_impl::quick_solve(quick, 500);
  EXPECT_TRUE(quick.quick);
  EXPECT_EQ(quick.iterations, 500);
  EXPECT_EQ(quick.schedule_iterations, 500);
  EXPECT_EQ(quick.io_iterations, 500);
  EXPECT_EQ(quick.min_iterations, 40);
  EXPECT_EQ(quick.post_density_factor, 0);
  EXPECT_EQ(quick.macro_timing_interval, 0);
  EXPECT_FALSE(quick.density_weight_seed);
  EXPECT_GT(quick.initial_density_weight, 1);  // more than the pull of the wires, so that no pile forms
  EXPECT_TRUE(quick.ware_as_macro.empty());    // packed cells would look like a place without room
  // A shorter placement stays as short, and a stronger start stays as strong.
  o.iterations = 30;
  o.initial_density_weight = 100;
  place_impl::quick_solve(o, 500);
  EXPECT_EQ(o.iterations, 30);
  EXPECT_EQ(o.schedule_iterations, 30);
  EXPECT_EQ(o.io_iterations, 30);
  EXPECT_EQ(o.min_iterations, 30);
  EXPECT_EQ(o.initial_density_weight, 100);
}

TEST(Learn, ACellCrossesTheCoarseGridInOneSolve) {
  for (int iterations : {100, 200, 300, 500, 512, 1000, 3000}) {
    const int bins = place_impl::quick_bins(iterations);
    EXPECT_LE(2 * bins, iterations);  // half a bin in each iteration
    EXPECT_GT(4 * bins, iterations);
    EXPECT_EQ(bins & (bins - 1), 0);
  }
  EXPECT_EQ(place_impl::quick_bins(500), 128);
  EXPECT_EQ(place_impl::quick_bins(1), 32);  // the coarsest grid that the solver takes
}

TEST(Learn, TheFullSolveSpreadsTheCellsAgainInBalance) {
  Options o;
  o.initial_density_weight = .01;
  o.density_weight_seed = 3e-9;  // of the grid of the quick solve
  place_impl::after_quick_solve(o);
  EXPECT_FALSE(o.density_weight_seed);
  EXPECT_EQ(o.initial_density_weight, 1);
  EXPECT_TRUE(o.quadratic_seed_handoff) << "the wires draw the cells together, around fixed macros as well";
  o.initial_density_weight = 5;  // asked for
  place_impl::after_quick_solve(o);
  EXPECT_EQ(o.initial_density_weight, 5);
}

// The file of a run whose placement never reached the global route still says which start it had, and that it failed.
TEST(Learn, AStoppedRunLeavesItsReason) {
  Learn_phase phase;
  phase.file = (std::filesystem::path(::testing::TempDir()) / "lessons.json").string();
  phase.journal = R"({"schema_version":1,"runs":[{"selected":"control"},{"selected":"coarse","trials":[]}]})";
  phase.selected = "coarse";
  phase.pending = true;
  phase.stopped("the cells do not fit");
  EXPECT_FALSE(phase.pending);
  std::ifstream in(phase.file);
  std::stringstream text;
  text << in.rdbuf();
  rapidjson::Document doc;
  doc.Parse(text.str().c_str());
  ASSERT_TRUE(doc.IsObject());
  ASSERT_EQ(doc["runs"].Size(), 2U);
  EXPECT_FALSE(doc["runs"][0].HasMember("outcome"));
  const auto& outcome = doc["runs"][1]["outcome"];
  EXPECT_STREQ(outcome["candidate"].GetString(), "coarse");
  EXPECT_STREQ(outcome["stopped"].GetString(), "the cells do not fit");
  // Only the start that is under way can be blamed.
  std::filesystem::remove(phase.file);
  phase.stopped("again");
  EXPECT_FALSE(std::filesystem::exists(phase.file));
}
}  // namespace
}  // namespace livehd::placement
