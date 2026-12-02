// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

#include "gtest/gtest.h"
#include "legroute_test_frame.hpp"
#include "rapidjson/document.h"

namespace livehd::placement {
using Fixture = Legroute_test_frame;

TEST(LegroutePlan, TreeReportKeepsEveryPinOfASingleTileNet) {
  Fixture f(64, 4);
  const auto a = f.cell("inv", 0, 0), b = f.cell("inv", 0, 0), c = f.cell("inv", 2500, 250);
  f.net({{a, "Y"}, {b, "A"}});
  f.net({{b, "Y"}, {c, "A"}});
  std::ostringstream trees;
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, {}, {}, nullptr, 100000, nullptr, &trees);
  const auto dump = trees.str();
  EXPECT_EQ(plan.unrouted, 0u);
  EXPECT_NE(dump.find("n0\tpin\tc0\tY\t0\n"), dump.npos);
  EXPECT_NE(dump.find("n0\tpin\tc1\tA\t0\n"), dump.npos);
  EXPECT_NE(dump.find("n0\trouted\t"), dump.npos);
  EXPECT_EQ(dump.find("n0\tedge\t"), dump.npos);
  EXPECT_NE(dump.find("n1\tedge\t"), dump.npos);
}

TEST(LegroutePlan, AcceptsOverlappingCellsAndLeavesThePlacementUnchanged) {
  Fixture    f(64, 4);
  const auto a = f.cell("inv", 100, 0), b = f.cell("inv", 100, 0), c = f.cell("inv", 2500, 250);
  f.net({
      {a, "Y"},
      {c, "A"}
  });
  f.net({
      {b, "Y"},
      {c, "Y"}
  });
  Legroute_options opt;
  opt.clock_charge  = false;
  const auto before = f.fp.components;
  const auto plan   = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_TRUE(plan.pg_missing);
  EXPECT_EQ(plan.signals, 2u);
  EXPECT_EQ(plan.timed_signals, 2u);
  EXPECT_EQ(plan.unrouted, 0u);
  EXPECT_EQ(plan.overflow_tracks, 0u);
  EXPECT_EQ(plan.residual(), 0u);
  EXPECT_EQ(plan.hot_tiles, 0u);
  EXPECT_TRUE(std::ranges::all_of(plan.component_hot_distance,
                                  [](unsigned distance) { return distance == std::numeric_limits<unsigned>::max(); }));
  for (size_t i = 0; i < before.size(); ++i) {
    EXPECT_EQ(f.fp.components[i].place.x, before[i].place.x);
    EXPECT_EQ(f.fp.components[i].place.y, before[i].place.y);
    EXPECT_DOUBLE_EQ(plan.component_pressure[i], 1);
  }
}

TEST(LegroutePlan, CongestionPressuresMovableCellsWithoutInflatingFixedCells) {
  Fixture    f(200, 16);
  const auto fixed                    = f.cell("inv", 1400, 750);
  f.fp.components[fixed].place.status = ph::Status::FIXED;
  const auto resident                 = f.cell("inv", 100, 0);  // no signal endpoint: transit pressure still identifies this cell
  const auto distant                  = f.cell("inv", 9000, 3500);
  for (int i = 0; i < 12; ++i) {
    const auto a = f.cell("inv", 100, 0), b = f.cell("inv", 2500, 0);
    f.net({
        {a, "Y"},
        {b, "A"}
    });
  }
  Legroute_options opt;
  opt.clock_charge   = false;
  opt.pin_charge     = 0;  // this fixture counts transit tracks exactly; the pin charge has its own check
  opt.capacity_share = .1;
  opt.global_rounds  = 2;
  const auto plan    = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_GT(plan.overflow_tracks + plan.unrouted, 0u);
  EXPECT_GT(plan.residual(), 0u);
  EXPECT_EQ(plan.overflow_edges, plan.overflow_edges_h + plan.overflow_edges_v);
  EXPECT_EQ(plan.overflow_tracks, plan.overflow_tracks_h + plan.overflow_tracks_v);
  EXPECT_EQ(plan.component_pressure[fixed], 1);
  EXPECT_GT(plan.hot_tiles, 0u);
  EXPECT_EQ(plan.component_hot_distance[fixed], std::numeric_limits<unsigned>::max());
  EXPECT_EQ(plan.component_hot_distance[resident], 0u);
  EXPECT_GT(plan.component_hot_distance[distant], 2u);
  EXPECT_LT(plan.component_hot_distance[distant], std::numeric_limits<unsigned>::max());
  EXPECT_GT(plan.tile_width_dbu, 0);
  EXPECT_GT(plan.tile_height_dbu, 0);
  EXPECT_TRUE(std::ranges::any_of(plan.component_pressure, [](double value) { return value > 1; }));
  // Search exhaustion is recorded, but does not manufacture inflation pressure.
  const auto limited = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 1);
  EXPECT_EQ(limited.search_limited, 12u);
  EXPECT_EQ(limited.unrouted, 12u);
  EXPECT_GT(limited.hot_tiles, 0u);  // movement feedback, while bounded search still creates no inflation pressure
  EXPECT_TRUE(std::ranges::all_of(limited.component_pressure, [](double value) { return value == 1; }));
}

TEST(LegroutePlan, ReportsOverflowPerDirectionAndCapacityPerLayer) {
  Fixture f(200, 16);
  f.cell("dff", 0, 3500);         // a flop sets the tile width
  for (int i = 0; i < 12; ++i) {  // twelve nets along one tile row: horizontal demand only
    const auto a = f.cell("inv", 100, 0), b = f.cell("inv", 2500, 0);
    f.net({
        {a, "Y"},
        {b, "A"}
    });
  }
  Legroute_options opt;
  opt.tile_rows = 2;  // the capacity counts below are for 2-row tiles
  opt.clock_charge   = false;
  opt.capacity_share = .1;
  opt.global_rounds  = 0;  // one pass: a full edge is closed, so nothing overflows and nets are left unrouted
  const auto closed  = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(closed.overflow_tracks, 0u);
  EXPECT_GT(closed.unrouted, 0u);
  EXPECT_EQ(closed.residual(), closed.unrouted + closed.hard_pin_excess);  // this many nets on one tile also pass its hard-pin limit
  opt.global_rounds = 2;
  opt.global_margin = 0;  // the nets cannot leave their row: the negotiation ends with horizontal overflow
  Legroute_congestion map;
  const auto          plan = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, &map);
  EXPECT_EQ(plan.unrouted, 0u);
  EXPECT_GT(plan.overflow_tracks_h, 0u);
  EXPECT_EQ(plan.overflow_tracks_v, 0u);
  EXPECT_EQ(plan.overflow_edges_v, 0u);
  EXPECT_EQ(plan.overflow_tracks, plan.overflow_tracks_h);
  EXPECT_EQ(plan.residual(), plan.overflow_tracks + plan.overflow_edges + plan.hard_pin_excess);
  EXPECT_EQ(map.cols, plan.cols);
  EXPECT_EQ(map.rows, plan.rows);
  EXPECT_DOUBLE_EQ(map.admission_share, .1);
  EXPECT_GT(*std::ranges::max_element(map.horizontal), 1);
  // The routed stack and what each layer gives over 13 x 8 tiles. A track keeps one pitch inside the die:
  // 198 M3 and 98 M5 tracks cross each of the 8 tile rows, 78 M4 and 38 M6 tracks each of the 13 columns.
  ASSERT_EQ(plan.layers.size(), 4u);
  EXPECT_EQ(plan.cols, 13);
  EXPECT_EQ(plan.rows, 8);
  EXPECT_EQ(plan.layers[0].name, "M3");
  EXPECT_FALSE(plan.layers[0].horizontal);
  EXPECT_EQ(plan.layers[0].capacity_tracks, 198u * 8);
  EXPECT_EQ(plan.layers[1].name, "M4");
  EXPECT_TRUE(plan.layers[1].horizontal);
  EXPECT_EQ(plan.layers[1].capacity_tracks, 78u * 13);
  EXPECT_EQ(plan.layers[2].capacity_tracks, 98u * 8);
  EXPECT_EQ(plan.layers[3].capacity_tracks, 38u * 13);
  rapidjson::Document json;
  json.Parse(legroute_plan_json(plan).c_str());
  ASSERT_FALSE(json.HasParseError());
  EXPECT_EQ(json["overflow_tracks"].GetUint64(), plan.overflow_tracks);
  EXPECT_EQ(json["overflow"]["horizontal"]["tracks"].GetUint64(), plan.overflow_tracks_h);
  EXPECT_EQ(json["overflow"]["vertical"]["edges"].GetUint64(), 0u);
  EXPECT_EQ(json["residual"].GetUint64(), plan.residual());
  ASSERT_EQ(json["layers"].Size(), 4u);
  EXPECT_STREQ(json["layers"][1]["name"].GetString(), "M4");
  EXPECT_STREQ(json["layers"][1]["direction"].GetString(), "horizontal");
  EXPECT_EQ(json["layers"][1]["capacity_tracks"].GetUint64(), 78u * 13);
}

TEST(LegroutePlan, ClockChargeAndPowerMetalComeOffTheCapacity) {
  Fixture f(64, 8);
  f.random_design(6, 3);
  Legroute_options opt;
  opt.global_rounds = 0;
  Legroute_congestion with_clock, without_clock, with_power;
  (void)legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, &with_clock);
  opt.clock_charge = false;
  (void)legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, &without_clock);
  ASSERT_EQ(with_clock.limit_v.size(), without_clock.limit_v.size());
  bool less = false;
  for (size_t k = 0; k < with_clock.limit_v.size(); ++k) {
    EXPECT_LE(with_clock.limit_v[k], without_clock.limit_v[k]);
    EXPECT_LE(with_clock.limit_h[k], without_clock.limit_h[k]);
    less |= with_clock.limit_v[k] < without_clock.limit_v[k];
  }
  EXPECT_TRUE(less);  // a spine track per tile at least
  // a planned power stripe (not yet in the floorplan) takes its M4 track across the die
  Legroute_power power;
  power.obstacles.push_back({
      "M4",
      {0, 1065, 3200, 1085}
  });
  ph::Net vdd{"VDD", {}};
  vdd.use = "POWER";
  power.power_nets.push_back(vdd);
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt, power, nullptr, 100000, &with_power);
  EXPECT_FALSE(plan.pg_missing);
  size_t fewer = 0;
  for (size_t k = 0; k < with_power.limit_h.size(); ++k) {
    EXPECT_LE(with_power.limit_h[k], without_clock.limit_h[k]);
    fewer += with_power.limit_h[k] < without_clock.limit_h[k];
  }
  EXPECT_GT(fewer, 0u);
  EXPECT_EQ(with_power.limit_v, without_clock.limit_v);
}

TEST(LegroutePlan, CellMetalChargeIsOptInAndTakesTheCoveredTracks) {
  Fixture f(64, 8);
  f.random_design(6, 3);
  // every inverter carries a vertical M3 obstruction across its height (5 tracks of the 0.05 pitch over 0.25 um)
  f.tech.macros["inv"].obstructions.push_back({
      "M3",
      {0.01, 0, 0.24, 0.25}
  });
  Legroute_options opt;
  opt.global_rounds = 0;
  opt.clock_charge  = false;
  Legroute_congestion off, on;
  (void)legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, &off);
  opt.cell_metal_charge = 1;
  (void)legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, &on);
  ASSERT_EQ(on.limit_v.size(), off.limit_v.size());
  size_t fewer = 0;
  for (size_t k = 0; k < on.limit_v.size(); ++k) {
    EXPECT_LE(on.limit_v[k], off.limit_v[k]);
    fewer += on.limit_v[k] < off.limit_v[k];
  }
  EXPECT_GT(fewer, 0u);
  EXPECT_EQ(on.limit_h, off.limit_h);  // M3 is vertical: the horizontal capacity keeps every track
  opt.cell_metal_charge = -1;
  EXPECT_THROW((void)legroute_plan(f.tech, f.fp, f.timing, opt), std::invalid_argument);
}

TEST(LegroutePlan, PatternSeedsReportTheirWork) {
  Fixture    f(64, 4);
  const auto a = f.cell("dff", 100, 0), b = f.cell("dff", 2500, 500);
  f.net({
      {a, "Q"},
      {b, "D"}
  });
  Legroute_options opt;
  opt.clock_charge = false;
  const auto maze  = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(maze.pattern_attempts, 0u);
  EXPECT_GT(maze.search_pops, 0u);
  opt.global_pattern = true;
  const auto plan    = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(plan.residual(), 0u);
  EXPECT_EQ(plan.pattern_attempts, 1u);
  EXPECT_EQ(plan.pattern_completed, 1u);
  EXPECT_EQ(plan.pattern_fallbacks, 0u);
  EXPECT_GT(plan.pattern_work, 0u);
  EXPECT_EQ(plan.search_pops, 0u);
}

TEST(LegroutePlan, ReportsTopologyDisconnectionSeparatelyFromBudgetExhaustion) {
  Fixture    f(100, 8);
  const auto a = f.cell("inv", 0, 0), b = f.cell("inv", 3000, 0), c = f.cell("inv", 4500, 1000);
  f.net({
      {a, "Y"},
      {b, "A"}
  });
  f.net({
      {b, "Y"},
      {c, "A"}
  });
  Legroute_options options;
  options.clock_charge   = false;
  options.capacity_share = .001;  // Every shared edge rounds down to zero capacity.
  options.global_rounds  = 4;
  const auto plan        = legroute_plan(f.tech, f.fp, f.timing, options, {}, nullptr, 1);
  EXPECT_EQ(plan.signals, 2u);
  EXPECT_EQ(plan.unrouted, 2u);
  EXPECT_EQ(plan.topology_disconnected, 2u);
  EXPECT_EQ(plan.search_limited, 0u);
  EXPECT_EQ(plan.search_pops, 0u);
  ASSERT_EQ(plan.failures.size(), 2u);
  for (const auto& failure : plan.failures) {
    EXPECT_TRUE(failure.topology_disconnected);
    EXPECT_FALSE(failure.search_limited);
    EXPECT_EQ(failure.last_attempt_pops, 0u);
    EXPECT_EQ(failure.search_pops, 0u);
    EXPECT_EQ(failure.search_attempts, 1u);
  }
  // an unresolved net marks the tiles of its cells, and pushes them apart (it is not a budget stop)
  EXPECT_EQ(plan.component_hot_distance[a], 0u);
  EXPECT_EQ(plan.component_hot_distance[c], 0u);
  EXPECT_DOUBLE_EQ(plan.component_pressure[a], 1.5);
  const auto path = std::filesystem::path(testing::TempDir()) / "legroute_plan_topology.tsv";
  write_legroute_plan_failures(plan, path.string());
  std::ifstream file(path);
  std::string   line;
  ASSERT_TRUE(bool(std::getline(file, line)));
  EXPECT_TRUE(line.ends_with("search_limited\ttopology_disconnected\tlast_attempt_pops\tsearch_pops\tsearch_attempts"));
  for (size_t k = 0; k < plan.failures.size(); ++k) {
    ASSERT_TRUE(bool(std::getline(file, line)));
    EXPECT_TRUE(line.ends_with("\t0\t1\t0\t0\t1"));
  }
  EXPECT_FALSE(bool(std::getline(file, line)));
  std::filesystem::remove(path);
}

TEST(LegroutePlan, FailuresKeepOriginalNetIdsAndActualRoutingEndpoints) {
  Fixture    f(100, 8);
  const auto ff = f.cell("dff", 4500, 1000);
  const auto a = f.cell("inv", 0, 0), nearby = f.cell("inv", 100, 0), far = f.cell("inv", 3000, 0);
  f.net(
      {
          {  a, "Y"},
          {far, "A"}
  },
      1,
      "POWER");
  f.net(
      {
          { a,   "Y"},
          {ff, "CLK"}
  },
      1,
      "CLOCK");
  f.net({
      {     a, "Y"},
      {nearby, "A"}
  });  // one endpoint tile, no search needed
  f.net({
      {   far, "Y"},
      {     a, "A"},
      {nearby, "A"}
  });
  f.net({
      {  a, "Y"},
      {far, "A"}
  });
  f.fp.nets[3].name = "hard_a";
  f.fp.nets[4].name = "hard_b";
  Legroute_options options;
  options.clock_charge  = false;
  options.global_rounds = 0;
  const auto plan       = legroute_plan(f.tech, f.fp, f.timing, options, {}, nullptr, 1);
  EXPECT_EQ(plan.signals, 3u);
  EXPECT_EQ(plan.unrouted, 2u);
  ASSERT_EQ(plan.failures.size(), plan.unrouted);
  for (size_t k = 0; k < plan.failures.size(); ++k) {
    const auto& failure = plan.failures[k];
    EXPECT_EQ(failure.net_index, k + 3);
    EXPECT_EQ(failure.net_name, f.fp.nets[k + 3].name);
    EXPECT_EQ(failure.pin_count, k ? 2u : 3u);
    EXPECT_EQ(failure.endpoint_tiles, 2u);
    EXPECT_GT(failure.bbox_width_tiles, 0);
    EXPECT_EQ(failure.bbox_height_tiles, 0);
    EXPECT_TRUE(failure.search_limited);
    EXPECT_FALSE(failure.topology_disconnected);
    EXPECT_EQ(failure.last_attempt_pops, 1u);
    EXPECT_EQ(failure.search_pops, 1u);
    EXPECT_EQ(failure.search_attempts, 1u);
  }
  const auto path = std::filesystem::path(testing::TempDir()) / "legroute_plan_failures.tsv";
  write_legroute_plan_failures(plan, path.string());
  std::ifstream            file(path);
  std::vector<std::string> lines;
  for (std::string line; std::getline(file, line);) {
    lines.push_back(std::move(line));
  }
  ASSERT_EQ(lines.size(), 3u);
  EXPECT_TRUE(lines[0].starts_with("net_index\tnet_name\tpin_count\tendpoint_tiles\t"));
  EXPECT_TRUE(lines[1].starts_with("3\thard_a\t3\t2\t"));
  EXPECT_TRUE(lines[2].starts_with("4\thard_b\t2\t2\t"));
  std::filesystem::remove(path);
}

TEST(LegroutePlan, RejectsInvalidOptionsAndUnsupportedFrames) {
  Fixture f(64, 4);
  f.cell("dff", 0, 0);
  for (double share : {0., -1., 1.5, double(NAN)}) {
    Legroute_options options;
    options.capacity_share = share;
    EXPECT_THROW(validate_legroute_options(options), std::invalid_argument);
    EXPECT_THROW(legroute_plan(f.tech, f.fp, f.timing, options), std::invalid_argument);
  }
  Legroute_options options;
  options.rib_tiles = 0;
  EXPECT_THROW(validate_legroute_options(options), std::invalid_argument);
  options = {};
  // a stack with one direction above the escape layer cannot be routed
  ph::Tech_profile profile;
  profile.route.access        = {"M1", "M4", "V3"};
  profile.route.signal_layers = {"M4", "M5"};
  EXPECT_THROW(legroute_plan(f.tech, f.fp, f.timing, options, {}, &profile), std::invalid_argument);
  auto no_rows = f.fp;
  no_rows.rows.clear();
  EXPECT_THROW(legroute_plan(f.tech, no_rows, f.timing, options), std::invalid_argument);
}

// Fix 0.5: the hard-pin rule follows the grid's lowest routed layer; padding is opt-in and counts in the gate density.
TEST(LegroutePlan, HardPinRuleFollowsTheLowestRoutedLayer) {
  Fixture    f(64, 4);
  const auto above = legroute_hard_pin_rule(f.tech, nullptr, false);  // M3, vertical: pins are crossed along x
  EXPECT_FALSE(above.horizontal);
  EXPECT_NEAR(above.max_extent_um, .06, 1e-9);
  EXPECT_EQ(hard_input_pins(f.tech.macros.at("nand"), above), 2u);
  EXPECT_EQ(hard_input_pins(f.tech.macros.at("dff"), above), 1u);     // CLK is a clock, Q an output
  const auto escape = legroute_hard_pin_rule(f.tech, nullptr, true);  // M2, horizontal: the pins span .15 um in y
  EXPECT_TRUE(escape.horizontal);
  EXPECT_EQ(hard_input_pins(f.tech.macros.at("nand"), escape), 0u);
  auto block  = f.tech.macros.at("nand");
  block.klass = "BLOCK";
  EXPECT_EQ(hard_input_pins(block, above), 0u);
}

TEST(LegroutePlan, HardPinPaddingIsOptInAndCountsInTheGateDensity) {
  const auto use = [](unsigned pad, double near, unsigned near_sites, bool three) {
    Fixture f(64, 4);
    auto&   m3                                       = f.tech.macros["nand3"];
    m3                                               = f.tech.macros.at("nand");
    m3.width                                         = .2;
    m3.pins["C"]                                     = m3.pins.at("A");
    m3.pins["C"].shapes[0].rect.xl                  += .08;
    m3.pins["C"].shapes[0].rect.xh                  += .08;
    m3.pins["Y"].shapes[0].rect.xl                  += .05;
    m3.pins["Y"].shapes[0].rect.xh                  += .05;
    const auto                                  drv  = f.cell("inv", 2500, 500);
    std::vector<std::pair<size_t, std::string>> sinks{
        {drv, "Y"}
    };
    for (int k = 0; k < 6; ++k) {
      const auto c = f.cell(three ? "nand3" : "nand", 0, 0);
      for (const char* p : {"A", "B", "C"}) {
        if (three || std::string(p) != "C") {
          sinks.emplace_back(c, p);
        }
      }
    }
    f.net(sinks);
    Legroute_options opt;
    opt.clock_charge            = false;
    opt.hard_pin_limit          = 1000;  // the hard pins themselves stay far below the limit: the density decides
    opt.internal_pin_limit      = 0;
    opt.external_pin_limit      = 0;
    opt.hard_cell_pad           = pad;
    opt.hard_pin_pad_near       = near;
    opt.hard_pin_pad_near_sites = near_sites;
    Legroute_congestion map;
    legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, &map);
    EXPECT_FALSE(map.hard_pin_ratio.empty());
    return std::ranges::max(map.hard_pin_use);
  };
  const double base3 = use(0, 0, 1, true), base2 = use(0, 0, 1, false);
  EXPECT_GT(use(2, 0, 1, true), base3);            // 3 hard pins: padded
  EXPECT_DOUBLE_EQ(use(2, 0, 1, false), base2);    // 2 hard pins: not by hard_cell_pad
  EXPECT_GT(use(0, 1e-4, 2, false), base2);        // ... but by the near-limit variant
  EXPECT_DOUBLE_EQ(use(0, 0.5, 2, false), base2);  // not when the gcell is far from the limit
  Legroute_options bad;
  bad.hard_cell_pad = 9;
  EXPECT_THROW(validate_legroute_options(bad), std::invalid_argument);
}

TEST(LegroutePlan, LayeredRouteIsOptInAndHandsEachTreeEdgeItsLayer) {
  Fixture f(200, 16);
  f.cell("dff", 0, 3500);
  for (int i = 0; i < 6; ++i) {
    const auto a = f.cell("inv", 100, 0), b = f.cell("inv", 2500, 1200);
    f.net({
        {a, "Y"},
        {b, "A"}
    });
  }
  Legroute_options opt;
  opt.clock_charge = false;
  gcell::Hints flat_hints, hints;
  const auto   flat = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, nullptr, nullptr, &flat_hints);
  EXPECT_FALSE(flat.layered);
  EXPECT_TRUE(flat_hints.layers.empty());
  opt.layered       = true;
  const auto plan   = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, nullptr, nullptr, &hints);
  ASSERT_TRUE(plan.layered);
  EXPECT_EQ(plan.unrouted, 0u);
  ASSERT_EQ(plan.layer_edges.size(), plan.layers.size());
  ASSERT_EQ(hints.layers.size(), plan.layers.size());
  size_t crossing = 0;
  for (const auto& [name, net] : hints.nets) {
    if (net.kind != gcell::Hints::routed || net.edges.empty()) {
      continue;
    }
    ++crossing;
    ASSERT_EQ(net.edge_layers.size() * 2, net.edges.size()) << name;
    for (size_t e = 0; e < net.edge_layers.size(); ++e) {
      const int  l = net.edge_layers[e];
      ASSERT_GE(l, 0);
      const bool h = std::abs(net.edges[2 * e] - net.edges[2 * e + 1]) == 1;
      EXPECT_EQ(plan.layers[size_t(l)].horizontal, h);  // the layer runs the edge's way
    }
  }
  EXPECT_GT(crossing, 0u);
  // the layers survive the hints file
  std::stringstream io;
  gcell::write_hints(hints, io);
  const auto back = gcell::read_hints(io);
  EXPECT_EQ(back.layers, hints.layers);
  for (const auto& [name, net] : hints.nets) {
    EXPECT_EQ(back.nets.at(name).edge_layers, net.edge_layers) << name;
  }
  rapidjson::Document json;
  json.Parse(legroute_plan_json(plan).c_str());
  ASSERT_FALSE(json.HasParseError());
  EXPECT_STREQ(json["overflow"]["basis"].GetString(), "layered_route_per_layer");
  EXPECT_TRUE(json.HasMember("layer_vias"));
  Legroute_options bad;
  bad.layered_low_hops = 0;
  EXPECT_THROW(validate_legroute_options(bad), std::invalid_argument);
}

TEST(LegroutePlan, QuadrantGuardCountsACornerClump) {
  // eight cells bunched in one corner of a gcell: under the density limit on the mean, over it on the worst quadrant
  Fixture f(200, 16);
  f.cell("dff", 0, 3500);
  for (int i = 0; i < 8; ++i) {
    const auto a = f.cell("inv", 20 * i, 0), b = f.cell("inv", 20 * i, 0);
    f.net({
        {a, "Y"},
        {b, "A"}
    });
  }
  Legroute_options opt;
  opt.clock_charge       = false;
  opt.cell_density_limit = 0.5;
  const auto mean        = legroute_plan(f.tech, f.fp, f.timing, opt);
  opt.quadrant_guard     = true;
  const auto guarded     = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_GT(guarded.density_gcells, mean.density_gcells);
}

TEST(LegroutePlan, LocalSoftKeepsGcellTermsOutOfTheResidual) {
  // a dense clump over the cell density limit: counted by default, reported but out of the residual with local_soft
  Fixture f(200, 16);
  f.cell("dff", 0, 3500);
  for (int i = 0; i < 8; ++i) {
    const auto a = f.cell("inv", 20 * i, 0), b = f.cell("inv", 20 * i, 0);
    f.net({
        {a, "Y"},
        {b, "A"}
    });
  }
  Legroute_options opt;
  opt.clock_charge       = false;
  opt.cell_density_limit = 0.05;
  const auto hard        = legroute_plan(f.tech, f.fp, f.timing, opt);
  opt.local_soft         = true;
  const auto soft        = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_GT(hard.density_gcells, 0u);
  EXPECT_EQ(soft.density_gcells, hard.density_gcells);
  EXPECT_EQ(hard.residual(), hard.routing_residual() + hard.local_residual());
  EXPECT_EQ(soft.residual(), soft.routing_residual());
  EXPECT_LT(soft.residual(), hard.residual());
}

TEST(LegroutePlan, SpillIsOptInAndMovesNonCriticalCellsToANeighbourGcell) {
  // sixteen cells on one spot: their gcell is over the density limit; the spill (2.4 tier A) moves some of them into
  // neighbour gcells that stay within the limits, and none when every cell is critical
  const auto build = [](Fixture& f) {
    f.cell("dff", 0, 3500);
    for (int i = 0; i < 8; ++i) {
      const auto a = f.cell("inv", 1000, 1000), b = f.cell("inv", 1000, 1000);
      f.net({
          {a, "Y"},
          {b, "A"}
      });
    }
  };
  Legroute_options opt;
  opt.clock_charge       = false;
  opt.cell_density_limit = 0.3;
  opt.internal_pin_limit = 0;
  opt.external_pin_limit = 0;
  {
    Fixture f(200, 16);
    build(f);
    const auto before = f.fp.components;
    const auto plan   = legroute_plan(f.tech, f.fp, f.timing, opt);
    EXPECT_FALSE(plan.spill_ran);
    EXPECT_GT(plan.density_gcells, 0u);
    for (size_t i = 0; i < before.size(); ++i) {
      EXPECT_EQ(f.fp.components[i].place.x, before[i].place.x);
      EXPECT_EQ(f.fp.components[i].place.y, before[i].place.y);
    }
  }
  opt.spill = true;
  {
    Fixture f(200, 16);
    build(f);
    const auto before = f.fp.components;
    gcell::Hints hints;
    const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, nullptr, nullptr, &hints);
    ASSERT_TRUE(plan.spill_ran);
    EXPECT_GT(plan.spill_over_before, 0u);
    EXPECT_GT(plan.spill_moved, 0u);
    EXPECT_LT(plan.spill_over_after, plan.spill_over_before);
    size_t moved = 0;
    const auto& inv  = f.tech.macros.at("inv");
    const int   home = hints.gcell_of(before[1].place.x + int64_t(inv.width * f.fp.dbu / 2), before[1].place.y + int64_t(inv.height * f.fp.dbu / 2));
    for (size_t i = 1; i < before.size(); ++i) {
      if (f.fp.components[i].place.x == before[i].place.x && f.fp.components[i].place.y == before[i].place.y) {
        continue;
      }
      ++moved;
      const int gc = hints.cells.at(f.fp.components[i].name.str());  // the hints carry the new gcell
      EXPECT_NE(gc, home);
      EXPECT_LE(std::abs(gc % hints.cols - home % hints.cols), 1);
      EXPECT_LE(std::abs(gc / hints.cols - home / hints.cols), 1);
    }
    EXPECT_EQ(moved, plan.spill_moved);
    EXPECT_EQ(f.fp.components[0].place.x, before[0].place.x);  // the clocked cell stays
  }
  {
    Fixture f(200, 16);
    build(f);
    opt.spill_slack_ps.assign(f.fp.components.size(), -500.0);  // every cell at the worst slack: criticality 1
    const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt);
    ASSERT_TRUE(plan.spill_ran);
    EXPECT_EQ(plan.spill_moved, 0u);
  }
}
}  // namespace livehd::placement
