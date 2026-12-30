// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "calibration.hpp"

#include <fstream>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
TEST(Calibration, RaggedTimingAndRouteConfidence) {
  Calibration c;
  c.history = {
      {.5, true,  true, 100, -25},
      {.6, true,  true,  90,  -9},
      {.7, true,  true,  80, -21},
      {.8, true, false,  70, 100}
  };
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .6);
  EXPECT_DOUBLE_EQ(*c.neighbor(.6, .4, .8, .02, true), .55);
  // A later GR-only estimate cannot overwrite a DR failure.
  c.history.push_back({.8, false, true, 70, 500});
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .6);
  c.history.push_back({.55, true, true, 95, 40});
  c.history.push_back({.65, true, true, 85, 10});
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .65);
  EXPECT_DOUBLE_EQ(*c.neighbor(.65, .4, .8, .02, true), .675);
  EXPECT_FALSE(c.neighbor(.65, .4, .66, .02, true));
  EXPECT_DOUBLE_EQ(*c.seed(.4, .6, true), .55);
  c.area_limit = 96;
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .55);
  EXPECT_DOUBLE_EQ(*c.neighbor(.55, .4, .8, .02, true), .525);
  c.area_limit = 90;
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .65);
  EXPECT_DOUBLE_EQ(*c.seed(.75, .8, true), .775);
}

TEST(Calibration, ResumeInterruptedBackoff) {
  Calibration c;
  c.history = {
      {.8, false, true, 100, -30, true},
      {.75, true, false, 110, {}},
      {.575, true, false, 130, {}},
      {.8, false, true, 100, 10}
  };
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .4875);
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, false), .4875);
  c.history.push_back({.50, false, true, 150, 20});
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .50);
  c.history.push_back({.75, true, true, 110, -10});
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .75);
}

TEST(Calibration, FailedRouteShapesNextMacroPlan) {
  Calibration c;
  physical::Floorplan frame;
  for (const char* name : {"u", "v", "w", "other"}) {
    frame.components.emplace_back().name = name;
  }
  c.owners = {
      {"u",  "busy"},
      {"v",  "busy"},
      {"w", "quiet"}
  };
  c.observe_congestion(frame, std::vector<double>{1.1, 0., .9, 2.}, std::vector<unsigned>{2, 0, 1});
  ASSERT_TRUE(c.measured);
  ASSERT_EQ(c.observed.size(), 2u);
  c.prior = c.observed;
  c.begin();
  c.owners = {
      {"new_u",  "busy"},
      {"new_w", "quiet"}
  };
  EXPECT_DOUBLE_EQ(c.spread("new_u"), .5);
  EXPECT_EQ(c.spread("new_w"), 0);
  c.initial_utilization = .8;
  EXPECT_EQ(c.macro_reserve(.75), 0);
  EXPECT_NEAR(c.macro_reserve(.7), .25 * (.8 / .7 - 1), 1e-9);
  EXPECT_DOUBLE_EQ(c.macro_reserve(.25), .05);
}

TEST(Calibration, WholeCoreNeedsBroadPressure) {
  Calibration c;
  auto& color = c.observed["busy"];
  color.cells = 1000;
  color.hot = 1;
  color.crowded = 500;
  EXPECT_FALSE(c.tight());
  color.critical = 600;
  EXPECT_TRUE(c.tight());
  c.history.push_back({.8, false, true, 100, -30, c.tight()});
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .75);
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, false), .8);
  c.history.push_back({.8, true, true, 100, 50});
  EXPECT_DOUBLE_EQ(*c.seed(.4, .8, true), .8);
}

TEST(Calibration, IsolatedAndWidespreadSymptoms) {
  Calibration c;
  physical::Floorplan frame;
  gcell::Hints grid;
  grid.util_h = {1.f, .1f};
  for (int i = 0; i < 100; ++i) {
    const auto name = std::to_string(i);
    c.owners[name] = "core";
    grid.cells[name] = i < 3 ? 0 : 1;
  }
  c.observe(frame, grid);
  EXPECT_EQ(c.observed.at("core").hot, 3);
  EXPECT_EQ(c.observed.at("core").spread, 0);
  for (int i = 0; i < 30; ++i) {
    grid.cells[std::to_string(i)] = 0;
  }
  c.observe(frame, grid);
  EXPECT_GT(c.observed.at("core").spread, .05);
}

TEST(Calibration, NamedColorsGetRoomWithoutAMeasurement) {
  Calibration c;
  c.owners = {
      {"u",  "core"},
      {"v", "other"}
  };
  c.escapes = {"v"};
  EXPECT_FALSE(c.wants_room("u"));
  EXPECT_TRUE(c.wants_room("v"));
  EXPECT_EQ(c.spread("u"), 0);
  c.roomy = {"core"};
  EXPECT_TRUE(c.wants_room("u"));
  EXPECT_FALSE(c.wants_room("w"));
  EXPECT_EQ(c.spread("u"), 1);
  EXPECT_EQ(c.spread("v"), 0);
}

TEST(Calibration, BoundaryFailuresAreNotCellPressure) {
  Calibration c;
  physical::Floorplan frame;
  frame.terminals.emplace_back().name = "data";
  frame.nets.push_back({
      "wire", {{"u", "Q"}, {"PIN", "data"}}
  });
  c.owners["u"] = "core";
  gcell::Hints grid;
  grid.cells["u"] = 0;
  const auto dir = std::filesystem::path(testing::TempDir());
  const auto feedback = dir / "ports.tsv";
  std::ofstream(feedback) << "net\tpins\thpwl\tstatus\tfail_pin\twhy\nwire\t2\t25\tfailed\tdata\tno-candidates\n";
  c.observe(frame, grid, feedback);
  EXPECT_TRUE(c.port_limited());
  EXPECT_EQ(c.blocked_ports, 1);
  EXPECT_EQ(c.observed.at("core").failed, 0);
  EXPECT_TRUE(c.stressed.empty());
  c.planned_pins = true;
  c.save(dir / "pins.json", "id");
  Calibration warm;
  warm.load(dir / "pins.json", "id");
  EXPECT_TRUE(warm.planned_pins);
  c.begin();
  EXPECT_FALSE(c.port_limited());
  EXPECT_TRUE(c.planned_pins);
}

TEST(Calibration, LocalPressureAndRestart) {
  Calibration c;
  c.owners = {
      {"u",  "left"},
      {"v", "right"},
      {"w", "right"}
  };
  physical::Floorplan frame;
  frame.nets.push_back({
      "trouble", {{"u", "Q"}, {"PIN", "out"}}
  });
  frame.nets.push_back({
      "quiet", {{"v", "A"}, {"w", "B"}}
  });
  gcell::Hints grid;
  grid.cells = {
      {"u", 0},
      {"v", 1},
      {"w", 1}
  };
  grid.util_h = {1.f, .3f};
  grid.nets["trouble"].no_pattern = true;
  grid.nets["quiet"] = {};
  const auto dir = std::filesystem::path(testing::TempDir());
  const auto file = dir / "profile.json";
  const auto feedback = dir / "feedback.tsv";
  std::ofstream(feedback) << "net\tpins\thpwl\tstatus\ntrouble\t2\t30\tfailed\tQ\troot-blocked\n"
                          << "quiet\t2\t20\trouted\t\t\t10\t1\t\t\tpass0\t20\t\n";
  c.observe(frame, grid, feedback);
  EXPECT_EQ(c.observed.at("left").hot, 1);
  EXPECT_EQ(c.observed.at("left").failed, 1);
  EXPECT_EQ(c.observed.at("left").maze, 1);
  EXPECT_EQ(c.observed.at("right").pins, 2);
  EXPECT_EQ(c.observed.at("right").detours, 0);
  EXPECT_EQ(c.stressed.size(), 1);
  c.history.push_back({.8, true, false, 100, {}});
  c.save(file, "key");
  Calibration warm;
  warm.load(file, "key");
  EXPECT_TRUE(warm.reused);
  EXPECT_DOUBLE_EQ(*warm.seed(.4, .8, true), .6);
  warm.owners = c.owners;
  EXPECT_EQ(warm.spread("u"), 1);
  EXPECT_EQ(warm.spread("v"), 0);
  EXPECT_TRUE(warm.escapes.contains("u"));
  Calibration stale;
  stale.load(file, "changed");
  EXPECT_FALSE(stale.reused);
  std::ofstream(file) << "{";
  stale.load(file, "key");
  EXPECT_FALSE(stale.reused);
}
}  // namespace
}  // namespace livehd::placement
