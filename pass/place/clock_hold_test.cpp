// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_hold.hpp"

#include "gtest/gtest.h"

namespace livehd::placement {
TEST(ClockHold, FullPinAccessBinReservesOnlyIntersectingSites) {
  std::vector<Row_gaps> rows{
      {0, 0, 0, 1, 1, 6, {{0, 6}}},
      {1, 0, 1, 1, 1, 6, {{0, 6}}}
  };
  Satlegalize_route_grid access;
  access.bounds = {0, 0, 6, 2};
  access.bins_x = access.bins_y = 2;
  access.pin_utilization        = {0.9, 0, 1, 0.5};
  reserve_hold_pin_access(rows, access);
  EXPECT_EQ(rows[0].free.at(0), 3);
  EXPECT_EQ(rows[1].free.at(0), 6);
}

TEST(ClockHold, RanksRecoverableHoldPerPhysicalAreaAcrossSharedLoads) {
  physical::Technology tech;
  for (const auto& name : {"BUF", "DELAY"}) {
    auto& m = tech.macros[name];
    m.width = m.height    = 1;
    m.pins["A"].direction = "INPUT";
  }
  tech.macros.at("DELAY").width = 2;
  physical::Floorplan fp;
  fp.components = {
      {"x", "BUF", {}},
      {"y", "BUF", {}},
      {"z", "BUF", {}}
  };
  fp.nets = {
      {"single",             {{"PIN", "a"}, {"x", "A"}}},
      {"shared", {{"PIN", "b"}, {"y", "A"}, {"z", "A"}}}
  };
  pcrs::Clock_driver fast{"BUF", "A", "Y"}, slow{"DELAY", "A", "Y"};
  fast.intrinsic_ps = 10;
  slow.intrinsic_ps = 30;
  liberty::timing::Library  timing;
  const Hold_repair_options opts{
      2,
      timing,
      {&fast, &slow}
  };
  Endpoint_hold hold{
      {"x:A", -100},
      {"y:A",  -27},
      {"z:A",  -19}
  };
  auto choices = rank_hold_delays(fp, tech, opts, hold, 2);
  ASSERT_EQ(choices.size(), 4u);
  EXPECT_EQ(choices.front().net, 1u);
  EXPECT_EQ(choices.front().driver, &slow);
  EXPECT_DOUBLE_EQ(choices.front().gain_per_area, 23);
  const Endpoint_hold setup{
      {"x:A", 90},
      {"y:A",  0},
      {"z:A",  0}
  };
  auto ranked = rank_hold_delays(fp, tech, opts, hold, 2, &setup);
  ASSERT_EQ(ranked.size(), 2u);
  EXPECT_EQ(ranked.front().net, 0u);
  auto refill = rank_hold_delays(fp,
                                 tech,
                                 opts,
                                 hold,
                                 2,
                                 &setup,
                                 {
                                     {0, ranked.front().driver->master}
  });
  ASSERT_EQ(refill.size(), 1u);
  EXPECT_NE(refill.front().driver, ranked.front().driver);
  choices = rank_hold_delays(fp, tech, opts, hold, 1);
  ASSERT_EQ(choices.size(), 2u);
  EXPECT_EQ(choices.front().driver, &fast);
  fp.nets[1].use  = "CLOCK";
  slow.max_fanout = 1;
  choices         = rank_hold_delays(fp, tech, opts, hold, 2);
  ASSERT_EQ(choices.size(), 2u);
  EXPECT_EQ(choices.front().net, 0u);
  EXPECT_TRUE(rank_hold_delays(fp, tech, opts, hold, .5).empty());
}
TEST(ClockHold, InsertsIntoFreeLegalSiteAndMovesOnlyFailingLoads) {
  physical::Technology tech;
  tech.dbu           = 100;
  tech.sites["core"] = {1, 1, true};
  auto& master       = tech.macros["BUF"];
  master.width = master.height = 1;
  master.site                  = "core";
  master.klass                 = "CORE";
  master.pins["A"].direction   = "INPUT";
  master.pins["Y"].direction   = "OUTPUT";
  master.pins["A"].shapes.push_back({
      "M1",
      {.4, .4, .6, .6}
  });
  physical::Floorplan fp;
  fp.dbu  = 100;
  fp.die  = {0, 0, 500, 200};
  fp.rows = {
      {"bottom", "core", 0,   0, 5, 100,  physical::Orientation::N},
      {   "top", "core", 0, 100, 5, 100, physical::Orientation::FS}
  };
  // Zero footprint fields are typical after DEF import. LEF supplies the master dimensions.
  for (const auto& [name, x] : std::vector<std::pair<std::string, int>>{
           {  "drive",   0},
           {"failing", 100},
           {  "clean", 200}
  }) {
    Ann_place pose(x, 0, 0, 0);
    pose.status = physical::Status::PLACED;
    fp.components.push_back({name, "BUF", pose});
  }
  fp.blockages.push_back({false, {}, {{300, 0, 400, 100}}});
  fp.nets.push_back({
      "data",
      {{"drive", "Y"}, {"failing", "A"}, {"clean", "A"}}
  });
  fp.snapshot_ndr.net_rules["data"] = "wide";
  pcrs::Clock_driver buffer{"BUF", "A", "Y"};
  Endpoint_hold      hold{
           {"failing:A", -2},
           {  "clean:A",  4}
  };
  auto edit = plan_hold_delay(fp, tech, buffer, hold, 0);
  ASSERT_TRUE(edit);
  EXPECT_EQ(edit->cell.place.x, 400);
  EXPECT_EQ(edit->cell.place.y, 0);
  EXPECT_DOUBLE_EQ(edit->area_um2, 1);
  EXPECT_DOUBLE_EQ(edit->hpwl_delta_um, 5);
  insert_hold_delay(fp, *edit);
  EXPECT_EQ(fp.components.size(), 4);
  EXPECT_EQ(fp.nets.size(), 2);
  EXPECT_EQ(fp.nets[0].connections,
            (std::vector<physical::Connection>{
                {        "drive", "Y"},
                {        "clean", "A"},
                {edit->cell.name, "A"}
  }));
  EXPECT_EQ(fp.nets[1].connections,
            (std::vector<physical::Connection>{
                {edit->cell.name, "Y"},
                {      "failing", "A"}
  }));
  EXPECT_EQ(fp.snapshot_ndr.net_rules.at(edit->new_net), "wide");
  EXPECT_FALSE(plan_hold_delay(fp, tech, buffer, hold, 1));  // Remaining free row has illegal orientation.
  master.symmetry_x = true;
  fp.nets[1].use    = "CLOCK";
  EXPECT_FALSE(plan_hold_delay(fp, tech, buffer, hold, 1));
}
TEST(ClockHold, BatchPlansSharedAndDirectChainsWithinSetupAndArea) {
  physical::Technology tech;
  tech.dbu           = 100;
  tech.sites["core"] = {1, 1, true};
  for (const auto& name : {"BUF", "DLY", "FF", "AND"}) {
    auto& m = tech.macros[name];
    m.width = m.height = 1;
    m.site             = "core";
    m.klass            = "CORE";
  }
  tech.macros.at("DLY").width = 2;
  for (const auto& name : {"BUF", "DLY"}) {
    tech.macros.at(name).pins["A"].direction = "INPUT";
    tech.macros.at(name).pins["Y"].direction = "OUTPUT";
  }
  auto& ff                 = tech.macros.at("FF");
  ff.pins["D"].direction   = "INPUT";
  ff.pins["CK"].direction  = "INPUT";
  ff.pins["Q"].direction   = "OUTPUT";
  auto& gate               = tech.macros.at("AND");
  gate.pins["A"].direction = gate.pins["B"].direction = "INPUT";
  gate.pins["Y"].direction                            = "OUTPUT";
  for (auto& [name, m] : tech.macros) {
    for (auto& [pin, shape] : m.pins) {
      shape.shapes.push_back({
          "M1",
          {.4, .4, .6, .6}
      });
    }
  }
  physical::Floorplan fp;
  fp.dbu  = 100;
  fp.die  = {0, 0, 2000, 200};
  fp.rows = {
      {"r0", "core", 0,   0, 20, 100,  physical::Orientation::N},
      {"r1", "core", 0, 100, 20, 100, physical::Orientation::FS}
  };
  const auto add = [&](const char* name, const char* master, int x) {
    Ann_place pose(x, 0, 0, 0);
    pose.status = physical::Status::PLACED;
    fp.components.push_back({name, master, pose});
  };
  add("r", "FF", 0);  // a reset-like launch feeding two gates, each feeding a failing flop
  add("g1", "AND", 100);
  add("g2", "AND", 200);
  add("f1", "FF", 300);
  add("f2", "FF", 400);
  add("s", "FF", 500);  // a launch feeding one failing and one passing flop directly
  add("f3", "FF", 600);
  add("f4", "FF", 700);
  fp.nets = {
      {"rq", {{"r", "Q"}, {"g1", "A"}, {"g2", "A"}}},
      {"d1",             {{"g1", "Y"}, {"f1", "D"}}},
      {"d2",             {{"g2", "Y"}, {"f2", "D"}}},
      {"sq", {{"s", "Q"}, {"f3", "D"}, {"f4", "D"}}}
  };
  pcrs::Clock_driver buf{"BUF", "A", "Y"}, dly{"DLY", "A", "Y"};
  buf.intrinsic_ps = 20;
  dly.intrinsic_ps = 100;
  liberty::timing::Library timing;
  Hold_repair_options      opts{
      100,
      timing,
           {&buf, &dly}
  };
  opts.batch = true;
  Endpoint_hold hold{
      {"f1:D", -150},
      {"f2:D", -230},
      {"f3:D",  -90},
      {"f4:D",   50},
      { "r:D",   10},
      { "s:D",   10}
  };
  Endpoint_hold setup{
      {"f1:D", 1000},
      {"f2:D", 1000},
      {"f3:D",   95},
      {"f4:D", 1000},
      { "r:D",    0}, // the design's worst setup: the floor repaired endpoints keep
      { "s:D", 1000}
  };
  const Endpoint_hold pins{
      {"g1:A", 1000},
      {"g2:A", 1000}
  };
  // Without per-pin slack the paths through rq are unknown: f1, f2 and f3 each get their own chain.
  EXPECT_EQ(plan_hold_batch(fp, tech, opts, hold, setup, 100).size(), 3u);
  auto targets = plan_hold_batch(fp, tech, opts, hold, setup, 100, {}, &pins);
  ASSERT_EQ(targets.size(), 2u);
  // Worst first: the shared chain on rq serves f1 and f2 with the smaller deficit (150 ps: DLY + BUF + BUF + ...).
  EXPECT_EQ(targets[0].net, 0u);
  EXPECT_EQ(targets[0].endpoints, (std::vector<Pin_label>{"f1:D", "f2:D"}));
  EXPECT_EQ(targets[0].sinks.size(), 2u);
  EXPECT_GE(targets[0].delay_ps, 140);
  EXPECT_LE(targets[0].delay_ps, 160);
  // f3 alone moves behind a chain bounded by its 95 ps of setup slack; f4 stays on the source.
  EXPECT_EQ(targets[1].net, 3u);
  EXPECT_EQ(targets[1].sinks,
            (std::vector<physical::Connection>{
                {"f3", "D"}
  }));
  EXPECT_LE(targets[1].delay_ps, 95);
  EXPECT_GE(targets[1].delay_ps, 80);
  // A target that does not fit the area is left out; a blocked endpoint is never planned.
  EXPECT_EQ(plan_hold_batch(fp, tech, opts, hold, setup, 4, {}, &pins).size(), 1u);
  EXPECT_EQ(plan_hold_batch(fp, tech, opts, hold, setup, 100, {"f3:D"}, &pins).size(), 1u);
  // A passing endpoint behind the shared net blocks the shared chain; the direct ones remain.
  hold.at("f2:D") = 5;
  targets         = plan_hold_batch(fp, tech, opts, hold, setup, 100, {}, &pins);
  ASSERT_EQ(targets.size(), 2u);
  EXPECT_EQ(targets[0].net, 1u);
  hold.at("f2:D") = -230;
  // With a worse design setup slack of 20 ps, f3 keeps it: only 75 ps of chain fit.
  setup.at("r:D") = 20;
  targets         = plan_hold_batch(fp, tech, opts, hold, setup, 100, {}, &pins);
  ASSERT_EQ(targets.size(), 2u);
  EXPECT_LE(targets[1].delay_ps, 75);
  setup.at("r:D") = 0;

  auto rows  = unoccupied_rows(tech, fp, 0);
  targets    = plan_hold_batch(fp, tech, opts, hold, setup, 100, {}, &pins);
  auto edits = insert_hold_chain(fp, tech, targets[0], rows, 0);
  ASSERT_EQ(edits.size(), targets[0].chain.size());
  // The last cell drives the sinks; the first is fed by the original driver.
  EXPECT_EQ(fp.nets[0].connections.back(), (physical::Connection{edits.front().cell.name, "A"}));
  const auto& last = fp.nets.back();
  EXPECT_EQ(last.connections.front(), (physical::Connection{edits.back().cell.name, "Y"}));
  EXPECT_EQ(last.connections.size(), 3u);
  EXPECT_EQ(fp.components.size(), 8 + edits.size());
}
}  // namespace livehd::placement
