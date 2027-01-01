// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "inou/lefdef/tests/policy.hpp"
#include "legroute_test_frame.hpp"
#include "rapidjson/document.h"

namespace livehd::placement {
using Fixture = Legroute_test_frame;

TEST(LegroutePlan, DefReplayRetainsFixedSiteDemand) {
  Fixture f;
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 1;
  ram.height = 2;
  const auto id = f.cell("ram", 2000, 1000);
  auto& body = f.fp.components[id].place;
  body.status = ph::Status::FIXED;
  body.orientation = ph::Orientation::E;
  std::swap(body.width, body.height);
  const auto fixed = f.cell("inv", 500, 500);
  f.fp.components[fixed].place.status = ph::Status::FIXED;
  f.net({
      {f.cell("inv",  100,  500), "Y"},
      {f.cell("inv", 8000, 2500), "A"}
  });
  f.fp.design = "replay";
  std::ostringstream text;
  ph::write_def(f.fp, text);
  auto replay = ph::read_def_text(text.str(), "replay.def");
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.macro_halo_x_dbu = 100;
  const auto capacity = [&](ph::Floorplan& frame) {
    gcell::Hints hints;
    legroute_plan(f.tech, frame, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &hints);
    return hints.site_capacity;
  };
  const auto original = capacity(f.fp);
  ASSERT_FALSE(original.empty());
  const auto before = replay.components;
  EXPECT_EQ(capacity(replay), original);
  EXPECT_EQ(replay.components, before);
}

TEST(LegroutePlan, SignalReserveRestoresOnlyPhysicalSites) {
  Fixture f;
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 1;
  ram.height = 2;
  for (int x : {2000, 3500}) {
    const auto id = f.cell("ram", x, 1000);
    f.fp.components[id].place.status = ph::Status::FIXED;
  }
  const auto fixed = f.cell("inv", 3000, 1000);
  f.fp.components[fixed].place.status = ph::Status::FIXED;
  f.fp.blockages.push_back({false, {}, {{3100, 1000, 3200, 1250}}});
  f.net({
      {f.cell("inv",  100,  500), "Y"},
      {f.cell("inv", 8000, 2500), "A"}
  });
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  gcell::Hints physical, reserved;
  legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &physical);
  EXPECT_TRUE(physical.dr_site_capacity.empty());
  opt.macro_halo_x_dbu = 500;
  legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &reserved);
  ASSERT_EQ(reserved.dr_site_capacity, physical.site_capacity);
  EXPECT_EQ(reserved.edge_capacity, physical.edge_capacity);
  int released = 0;
  for (size_t i = 0; i < reserved.site_capacity.size(); ++i) {
    EXPECT_GE(reserved.dr_site_capacity[i], reserved.site_capacity[i]);
    released += reserved.dr_site_capacity[i] - reserved.site_capacity[i];
  }
  EXPECT_EQ(released, 3 * 10 * 8 - 4);  // three strips, less the fixed inverter and blockage
  std::stringstream text;
  gcell::write_hints(reserved, text);
  const auto replay = gcell::read_hints(text);
  EXPECT_EQ(replay.site_capacity, reserved.site_capacity);
  EXPECT_EQ(replay.dr_site_capacity, physical.site_capacity);
}

TEST(LegroutePlan, AsymmetricPlacementReserveKeepsMetalAndPhysicalSites) {
  Fixture f;
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 1;
  ram.height = 2;
  const auto id = f.cell("ram", 3000, 1000);
  f.fp.components[id].place.status = ph::Status::FIXED;
  f.net({
      {f.cell("inv",  100,  500), "Y"},
      {f.cell("inv", 8000, 2500), "A"}
  });
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.tile_rows = 1;
  opt.retained_tile_width = 500;
  opt.macro_halo_x_dbu = 500;
  gcell::Hints base, adaptive;
  legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &base);
  opt.macro_halos[f.fp.components[id].name.str()] = {1000, 0, 500, 250};
  legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &adaptive);
  EXPECT_EQ(adaptive.edge_capacity, base.edge_capacity);
  EXPECT_EQ(adaptive.dr_site_capacity, base.dr_site_capacity);
  const auto left = adaptive.gcell_of(2100, 1200);
  EXPECT_EQ(base.site_capacity[left], 10);
  EXPECT_EQ(adaptive.site_capacity[left], 0);
  EXPECT_EQ(adaptive.dr_site_capacity[left], 10);
  EXPECT_EQ(adaptive.dr_site_capacity[adaptive.gcell_of(3100, 1200)], 0);
  EXPECT_EQ(adaptive.site_capacity[adaptive.gcell_of(3100, 3100)], 0);
  EXPECT_EQ(adaptive.site_capacity[adaptive.gcell_of(3100, 800)], 10);
  EXPECT_EQ(adaptive.site_capacity[adaptive.gcell_of(4600, 1200)], 10);
}

TEST(LegroutePlan, DensitySampleMatchesFullMapWithoutKeepingTheTrees) {
  Fixture f;
  f.net({
      {f.cell("inv",  100,  500), "Y"},
      {f.cell("inv", 8000, 2500), "A"}
  });
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.headroom = .05;
  gcell::Hints hints;
  const auto full = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &hints);
  const auto pressure = spread_map(hints, opt.headroom);
  ASSERT_FALSE(pressure.tiles.empty());
  opt.keep_edge_capacity = false;
  opt.headroom = 0;
  opt.density_sample = {1, 0, 1};
  const auto sample = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_EQ(sample.sample_pressure.size(), opt.density_sample.size());
  EXPECT_EQ(sample.sample_tiles, 2u);
  EXPECT_EQ(sample.residual(), full.residual());
  for (size_t i = 0; i < opt.density_sample.size(); ++i) {
    const auto& c = f.fp.components[opt.density_sample[i]];
    EXPECT_DOUBLE_EQ(sample.sample_pressure[i], pressure.tiles[hints.cells.at(c.name.str())].pressure());
  }
}

TEST(LegroutePlan, ExtractionRetainsAccessTilesWithoutDetailedRouteRepair) {
  Fixture f;
  f.net({
      {f.cell("inv",  100,  500), "Y"},
      {f.cell("inv", 8000, 2500), "A"}
  });
  Legroute_options opt;
  opt.keep_layer_capacity = true;
  opt.keep_edge_capacity = false;
  gcell::Hints hints;
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &hints);
  ASSERT_FALSE(plan.capacity_grid.layers.empty());
  ASSERT_EQ(hints.nets.size(), 1u);
  const auto& guide = hints.nets.begin()->second;
  ASSERT_EQ(guide.kind, gcell::Hints::routed);
  ASSERT_EQ(guide.access_tiles.size(), 2u);
  for (const auto tile : guide.access_tiles) {
    EXPECT_NE(std::ranges::find(guide.edges, tile), guide.edges.end());
  }
  // Every plan that is kept holds such lists for all nets of the design: none has spare room.
  EXPECT_GT(guide.gcells.size(), 2u);
  const auto exact = [](const auto&... list) { return ((list.capacity() == list.size()) && ...); };
  EXPECT_TRUE(exact(guide.access_tiles, guide.gcells, guide.edges, guide.tree_xy, guide.tree_edges, guide.tree_pins));
}

TEST(LegroutePlan, SharedBufferMeasuresBothBranchesAndKeepsTheFallbackAcrossReplay) {
  Fixture f;
  f.tech.macros["buf"] = f.tech.macros.at("inv");
  auto& fork = f.tech.macros["fork"] = f.tech.macros.at("inv");
  fork.pins["Z"] = fork.pins.at("Y");
  std::vector<std::pair<size_t, std::string>> pins{
      {f.cell("inv", 0, 1000), "Y"}
  };
  for (int i = 0; i < 8; ++i) {
    pins.emplace_back(f.cell("inv", 100 + 100 * i, 1000), "A");
  }
  f.net(pins);
  Legroute_options opt;
  f.timing.clock_period = 1;  // ns: what a tree has to gain is a share of it
  opt.keep_edge_capacity = true;
  opt.clock_charge = false;
  opt.tile_rows = 8;
  opt.retained_tile_width = 2000;  // Both groups of four are on one tile.
  opt.buffer_drive = {"buf", "A", "Y", 4, 10000};
  opt.buffer_drive.strengths.push_back({"buf", 1., 10., 100., .025, 0., 4});
  opt.buffer_drive.forks.push_back({"fork", "A", "Y", "Z", 1.5});
  // A lane below four rules out this 4 + 4 split even when the parent load and area fit.
  for (const auto& [load, limit] : std::array{std::pair{1.5, 4}, std::pair{3., 4}, std::pair{1.5, 3}}) {
    opt.buffer_drive.forks[0].input_ff = load;
    opt.buffer_drive.forks[0].max_fanout1 = limit;
    gcell::Hints hints;
    const auto plan = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
    EXPECT_EQ(plan.unrouted, 0u);
    std::stringstream saved;
    gcell::write_hints(hints, saved);
    auto replay = gcell::read_hints(saved);
    ASSERT_EQ(replay.buffers.size(), 1u);
    const auto& tree = replay.buffers.begin()->second;
    ASSERT_EQ(tree.instances.size(), 2u) << saved.str();
    for (const auto& b : tree.topology.branches) {
      EXPECT_EQ(b.loads.size(), 4U);
    }
    ASSERT_EQ(tree.forks.size(), load < 2 && limit >= 4 ? 1u : 0u) << saved.str();
    if (!tree.forks.empty()) {
      const auto& kept = tree.forks.front();
      EXPECT_NE(kept.first, kept.second);
      EXPECT_EQ(kept.master, "fork");
      EXPECT_EQ(kept.input, "A");
      EXPECT_EQ(kept.output0, "Y");
      EXPECT_EQ(kept.output1, "Z");
    }
  }
  // A 4 + 3 split needs the fourth load on the stronger output. Reverse the
  // limits, keeping the branch and parent identities fixed across replay.
  // Four local sinks and three a tile farther away need sibling stages at
  // the first crossing. Without a reach limit the root serves three directly.
  f.fp.nets.front().connections.pop_back();
  opt.buffer_drive.reach_dbu = 2100;
  for (size_t i = 1; i <= 7; ++i) {
    f.fp.components[i].place.x += i <= 4 ? 2000 : 4000;
  }
  for (int first : {3, 4}) {
    opt.buffer_drive.forks[0] = {"fork", "A", "Y", "Z", 1.5, double(first), double(7 - first)};
    gcell::Hints hints;
    const auto plan = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
    EXPECT_EQ(plan.unrouted, 0u);
    std::stringstream saved;
    gcell::write_hints(hints, saved);
    const auto replay = gcell::read_hints(saved);
    ASSERT_EQ(replay.buffers.size(), 1u);
    const auto& tree = replay.buffers.begin()->second;
    ASSERT_EQ(tree.forks.size(), 1u) << saved.str();
    const auto& kept = tree.forks.front();
    EXPECT_EQ(tree.topology.branches.at(kept.first).loads.size(), kept.output0 == "Y" ? first : 7 - first);
    EXPECT_EQ(tree.topology.branches.at(kept.second).loads.size(), kept.output1 == "Y" ? first : 7 - first);
  }
}

TEST(LegroutePlan, PreservesAreaForADeferredMultilevelTreeAtTheFinalVerdict) {
  Fixture f;
  f.tech.macros["buf"] = f.tech.macros.at("inv");
  for (int n : {3, 5}) {
    std::vector<std::pair<size_t, std::string>> pins{
        {f.cell("inv", 0, 250 * n), "Y"}
    };
    for (int i = 0; i < n; ++i) {
      pins.emplace_back(f.cell("inv", 100 + i * 100, 250 * n), "A");
    }
    f.net(pins);
  }
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.clock_charge = false;
  opt.tile_rows = 8;
  opt.tile_flops = 8;
  opt.buffer_drive = {"buf", "A", "Y", 2, 10000};
  opt.buffer_drive.max_cells = 100;
  opt.buffer_drive.area_budget = 0.075;  // three stages, although the cell limit has room for both trees
  gcell::Hints hints;
  const auto original = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(original.buffer_demand.worst_root, 5u);
  EXPECT_EQ(original.buffer_demand.deferred_net, 1u);
  auto preclock = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr);
  EXPECT_EQ(preclock.buffer_demand.worst_root, 5u);
  opt.fund_deferred_tree = true;
  const auto verdict = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
  EXPECT_EQ(verdict.buffer_demand.worst_root, 3u);
  EXPECT_EQ(verdict.unrouted, 0u);
  EXPECT_EQ(verdict.overflow_tracks, 0u);
  ASSERT_EQ(hints.buffers.size(), 1u);
  EXPECT_EQ(hints.buffers.begin()->second.sinks.size(), 5u);
  EXPECT_EQ(hints.buffers.begin()->second.masters.size(), 3u);
  EXPECT_FALSE(legroute_plan_has_clock(hints.buffers, f.timing));
  f.timing.pin(hints.buffers.begin()->second.sinks.front()).clock = true;
  EXPECT_TRUE(legroute_plan_has_clock(hints.buffers, f.timing));
  const auto revised = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
  EXPECT_EQ(revised.unrouted, 0u);
  EXPECT_FALSE(legroute_plan_has_clock(hints.buffers, f.timing));
  ASSERT_EQ(hints.buffers.size(), 1u);
  EXPECT_EQ(hints.buffers.begin()->second.sinks.size(), 3u);
}

// Small trees can exhaust the budget before a high-fanout net gets a buffer. The retry reorders all trees by size.
TEST(LegroutePlan, TheLargestStarvedTreesAreFundedBeforeTheSmallOnes) {
  Fixture f;
  f.tech.macros["buf"] = f.tech.macros.at("inv");
  for (int n : {3, 5, 6}) {
    std::vector<std::pair<size_t, std::string>> pins{
        {f.cell("inv", 0, 250 * n), "Y"}
    };
    for (int i = 0; i < n; ++i) {
      pins.emplace_back(f.cell("inv", 100 + i * 100, 250 * n), "A");
    }
    f.net(pins);
  }
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.clock_charge = false;
  opt.tile_rows = 8;
  opt.tile_flops = 8;
  opt.buffer_drive = {"buf", "A", "Y", 2, 10000};
  opt.buffer_drive.max_cells = 100;
  opt.buffer_drive.area_budget = 0.175;  // seven stages: the two large trees, or the small one and one large
  const auto original = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(original.buffer_demand.worst_root, 6u);
  EXPECT_EQ(original.buffer_demand.starved_nets, (std::vector<size_t>{2}));
  opt.fund_deferred_tree = true;
  gcell::Hints hints;
  const auto verdict = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
  EXPECT_EQ(verdict.buffer_demand.worst_root, 3u) << "the three-sink net is the one left to its driver";
  EXPECT_EQ(verdict.buffer_demand.starved_nets, (std::vector<size_t>{0}));
  EXPECT_EQ(verdict.unrouted, 0u);
  EXPECT_EQ(verdict.overflow_tracks, 0u);
  ASSERT_EQ(hints.buffers.size(), 2u);
  std::vector<size_t> served;
  for (const auto& [root, tree] : hints.buffers) {
    served.push_back(tree.sinks.size());
  }
  std::ranges::sort(served);
  EXPECT_EQ(served, (std::vector<size_t>{5, 6}));
}

// Two equal nets outside the window of the critical ones, and room for the tree of one of them: the one with less slack gets it, wherever
// it stands in the netlist.
TEST(LegroutePlan, TheNetWithLessSlackIsFundedFirstOutsideTheCriticalWindow) {
  const auto left_out = [](double first_ps, double second_ps) {
    Fixture f;
    f.tech.macros["buf"] = f.tech.macros.at("inv");
    for (int64_t row : {750, 1250}) {
      std::vector<std::pair<size_t, std::string>> pins{
          {f.cell("inv", 0, row), "Y"}
      };
      for (int i = 0; i < 5; ++i) {
        pins.emplace_back(f.cell("inv", 100 + i * 100, row), "A");
      }
      f.net(pins, row == 750 ? first_ps : second_ps);
    }
    f.net(
        {
            {f.cell("nand",   0, 2500), "Y"},
            { f.cell("inv", 200, 2500), "A"}
    },
        -1000);
    Legroute_options opt;
    opt.keep_edge_capacity = true;
    opt.clock_charge = false;
    opt.tile_rows = 8;
    opt.tile_flops = 8;
    opt.buffer_drive = {"buf", "A", "Y", 2, 10000};
    opt.buffer_drive.max_cells = 100;
    opt.buffer_drive.area_budget = 0.075;  // three stages, one tree
    const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt);
    EXPECT_EQ(plan.buffer_demand.worst_root, 5u);
    return plan.buffer_demand.deferred_net;
  };
  EXPECT_EQ(left_out(500, -50), 0u);
  EXPECT_EQ(left_out(-50, 500), 1u);
}

TEST(LegroutePlan, AShortQuietNetPastItsSourceMaxCapacitanceGetsAStage) {
  const auto stages = [](double limit_ff, double buffer_limit_ff = 0., double wire_ohm_dbu = 0., double source_ohm = 10000., double slack = 1000.) {
    Fixture f;
    f.tech.macros["buf"] = f.tech.macros.at("inv");
    std::vector<std::pair<size_t, std::string>> pins{
        {f.cell("inv", 0, 1000), "Y"}
    };
    for (int i = 0; i < 4; ++i) {
      pins.emplace_back(f.cell("inv", 200 + i * 200, 1000), "A");
    }
    f.net(pins, slack);
    // the design's worst net, so that the one above is off the critical paths; its source has no drive model
    f.net(
        {
            {f.cell("nand",   0, 2500), "Y"},
            { f.cell("inv", 200, 2500), "A"}
    },
        -1000);
    Legroute_options opt;
    opt.keep_edge_capacity = true;
    opt.clock_charge = false;
    opt.tile_rows = 8;
    opt.tile_flops = 8;
    opt.buffer_drive = {"buf", "A", "Y", 8, 1e9};
    opt.buffer_drive.max_cells = 100;
    opt.buffer_drive.wire_ohm_dbu = wire_ohm_dbu;
    opt.buffer_drive.strengths = {
        {"buf", 1., 10., 100., .025, buffer_limit_ff, 8, 20}
    };
    if (wire_ohm_dbu > 0) {
      f.tech.macros["wide"] = f.tech.macros.at("inv");
      opt.buffer_drive.strengths.push_back({"wide", 2., 10., 50., .025, buffer_limit_ff, 8, 1000});
    }
    auto models = std::make_shared<Legroute_options::Buffer_drive::Pin_models>();
    models->output_ohm[{Name("inv"), Name("Y")}] = source_ohm;
    models->input_ff[{Name("inv"), Name("A")}] = 10;
    if (limit_ff > 0) {
      models->output_max_ff[{Name("inv"), Name("Y")}] = limit_ff;
    }
    opt.buffer_drive.pins = models;
    gcell::Hints hints;
    const auto verdict = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
    EXPECT_EQ(verdict.unrouted, 0u);
    if (wire_ohm_dbu > 0 && !hints.buffers.empty()) {
      EXPECT_EQ(hints.buffers.begin()->second.masters.front(), wire_ohm_dbu < 1 ? "buf" : "wide");
    }
    return hints.buffers.empty() ? size_t(0) : hints.buffers.begin()->second.masters.size();
  };
  EXPECT_EQ(stages(30, 50, .001), 1u);
  EXPECT_EQ(stages(30, 50, 5), 1u) << "wire transition at the distant pin requires the stronger stage";
  EXPECT_EQ(stages(30), 1u) << "four 10 fF pins on a 30 fF limit";
  EXPECT_EQ(stages(30, 50, 0, 150), 1u) << "isolation can cost delay on a quiet overloaded net";
  EXPECT_EQ(stages(30, 50, 0, 150, -1000), 0u) << "the same stage cannot slow a critical sink";
  EXPECT_GE(stages(15, 22), 2u) << "neither the source nor one buffer can drive all four pins";
  EXPECT_EQ(stages(50, 22), 0u) << "a strong enough source still drives the net directly";
  EXPECT_EQ(stages(50), 0u);
  EXPECT_EQ(stages(0), 0u) << "no limit in the liberty: as before";
}

// A flop input that is not spelled like data is an asynchronous reset. Its recovery and the slack that the source has from it are not
// critical, but the data gates on the same net are. The other inputs of a clock gate or a memory are data, though it has a clock pin.
TEST(LegroutePlan, OnlyTheRecoveryOfAFlopResetIsLeftOutOfTheSlack) {
  const auto slack = [](const std::string& klass, bool clock_gate) {
    Fixture f;
    auto& state = f.tech.macros["state"] = f.tech.macros.at("dff");
    state.klass = klass;
    state.clock_gate = clock_gate;
    state.pins["EN"] = state.pins.at("D");
    state.pins.erase("D");
    f.net({
        {  f.cell("inv",    0, 1000),  "Y"},
        {f.cell("state", 3000, 1000), "EN"},
        {  f.cell("inv",  400, 1000),  "A"}
    });
    f.timing.pin("c0:Y").slack = f.timing.pin("c1:EN").slack = -90;
    f.timing.pin("c2:A").slack = -20;
    const auto d = lr::build_design(f.tech, f.fp, f.timing, {});
    EXPECT_EQ(d.nets.front().crit, 1) << "the worst slack that counts";
    return d.nets.front().slack;
  };
  EXPECT_EQ(slack("CORE", false), slack("CORE", true) * 20 / 90);
  EXPECT_EQ(slack("BLOCK", false), slack("CORE", true));
}

// A clock can reset flops. Such a net belongs to the clock network, which has buffers of its own.
TEST(LegroutePlan, ANetOfThePropagatedClockIsKnownByItsDriverWhenItResetsAFlop) {
  Fixture f;
  f.tech.macros.at("dff").pins["RN"] = f.tech.macros.at("dff").pins.at("D");
  f.net({
      {f.cell("inv",    0, 1000),  "Y"},
      {f.cell("dff", 3000, 1000), "RN"}
  });
  EXPECT_FALSE(lr::build_design(f.tech, f.fp, f.timing, {}).nets.front().propagated_clock);
  f.timing.pin("c0:Y").clock = true;
  EXPECT_TRUE(lr::build_design(f.tech, f.fp, f.timing, {}).nets.front().propagated_clock);
}

// The leaf net of a reset tree can cross the whole core, and data gates read it too. Without repeaters it is the slowest net.
TEST(LegroutePlan, ANetThatReachesAFlopResetGetsItsBuffers) {
  const auto sinks = [](const std::string& reader) {
    Fixture f;
    f.tech.macros["buf"] = f.tech.macros.at("inv");
    auto& flop = f.tech.macros.at("dff");
    flop.pins["RN"] = flop.pins.at("D");
    std::vector<std::pair<size_t, std::string>> pins{
        {f.cell("inv",    0, 1000),                                         "Y"},
        {f.cell("dff", 3000, 1000), std::string(reader == "reset" ? "RN" : "D")}
    };
    for (int i = 0; i < 5; ++i) {
      pins.emplace_back(f.cell("inv", 400 + i * 400, 1000), "A");
    }
    f.net(pins);
    Legroute_options opt;
    opt.keep_edge_capacity = true;
    opt.clock_charge = false;
    opt.tile_rows = 8;
    opt.tile_flops = 8;
    opt.buffer_drive = {"buf", "A", "Y", 2, 10000};
    opt.buffer_drive.max_cells = 100;
    gcell::Hints hints;
    const auto verdict = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
    EXPECT_EQ(verdict.unrouted, 0u);
    return hints.buffers.empty() ? size_t(0) : hints.buffers.begin()->second.masters.size();
  };
  EXPECT_GT(sinks("data"), 0u);
  EXPECT_EQ(sinks("reset"), sinks("data"));
}

// A constant can hang far from the cell that ties it. It has no edge to repeat, and its load can be a pin the netlist sets by itself.
TEST(LegroutePlan, AConstantNetGetsNoRepeaters) {
  const auto repeaters = [](const std::string& driver) {
    Fixture f;
    f.tech.macros["buf"] = f.tech.macros.at("inv");
    f.tech.macros["tie"] = f.tech.macros.at("inv");
    f.tech.macros.at("tie").pins.erase("A");
    f.net({
        {f.cell(driver,    0, 1000), "Y"},
        { f.cell("inv", 3000, 1000), "A"}
    });
    Legroute_options opt;
    opt.keep_edge_capacity = true;
    opt.clock_charge = false;
    opt.tile_rows = 8;
    opt.tile_flops = 8;
    opt.buffer_drive = {"buf", "A", "Y", 2, 1000};
    opt.buffer_drive.max_cells = 100;
    gcell::Hints hints;
    const auto verdict = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
    EXPECT_EQ(verdict.unrouted, 0u);
    return hints.buffers.empty() ? size_t(0) : hints.buffers.begin()->second.masters.size();
  };
  EXPECT_GT(repeaters("inv"), 0u);
  EXPECT_EQ(repeaters("tie"), 0u);
}

// Two macros leave a channel that their margins fill. Only repeaters may stand in it, so only they can keep a long wire
// through it fast.
TEST(LegroutePlan, RepeatersStandInAChannelThatTheMarginsFill) {
  Fixture f;
  f.tech.macros["buf"] = f.tech.macros.at("inv");
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 8;
  ram.height = 1;
  for (int y : {0, 2000}) {
    f.fp.components[f.cell("ram", 1000, y)].place.status = ph::Status::FIXED;
  }
  f.net({
      {f.cell("inv",    0, 1500), "Y"},
      {f.cell("inv", 9800, 1500), "A"}
  });
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.clock_charge = false;
  opt.retained_tile_width = 500;
  opt.macro_halo_x_dbu = opt.macro_halo_y_dbu = 500;
  opt.buffer_drive = {"buf", "A", "Y", 2, 1500};
  opt.buffer_drive.max_cells = 100;
  opt.buffer_drive.wire_ohm_dbu = .5;
  opt.buffer_drive.wire_cap_ff_dbu = .01;
  opt.buffer_drive.enforce_local_capacity = true;
  opt.buffer_drive.strengths = {
      {"buf", .1, 1., 100., .025, 0., 2}
  };
  for (bool open : {false, true}) {
    SCOPED_TRACE(open);
    opt.margin_repeaters = open;
    gcell::Hints hints;
    const auto plan = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
    EXPECT_EQ(plan.unrouted, 0u);
    EXPECT_EQ(plan.density_full_gcells, 0u);
    EXPECT_EQ(plan.pin_full_gcells, 0u);
    size_t inside = 0;
    for (const auto& [driver, tree] : hints.buffers) {
      for (size_t i = 0; i < tree.instances.size(); ++i) {
        EXPECT_TRUE(tree.instances[i].starts_with(gcell::kRepeater_prefix));
        const auto x = hints.x0 + (tree.topology.branches[i].tile % hints.cols) * hints.tile_w;
        inside += x >= 1000 && x < 9000;
      }
    }
    if (open) {
      EXPECT_GE(inside, 4u);
    } else {
      EXPECT_EQ(inside, 0u);
    }
  }
}

// The buffers of a clock tree that does not exist yet may stand in a closed margin, as its cells will.
TEST(LegroutePlan, EstimatedClockBuffersMayTakeTheMargins) {
  Fixture f(20, 4);  // one gcell: the macro, 8 sites of margin and 32 other sites, which the cells fill
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = .5;
  ram.height = 1;
  f.fp.components[f.cell("ram", 0, 0)].place.status = ph::Status::FIXED;
  std::vector<std::pair<size_t, std::string>> clock;
  for (int x = 600; x < 1000; x += 100) {
    const auto id = f.cell("inv", x, 750);
    if (clock.empty()) {
      clock.emplace_back(id, "Y");
    }
  }
  for (int row = 0; row < 3; ++row) {
    clock.emplace_back(f.cell("dff", 600, 250 * row), "CLK");
  }
  f.net(clock, 1, "CLOCK");
  Legroute_options opt;
  opt.hard_pin_limit = 0;
  opt.retained_tile_width = 1000;
  opt.macro_halo_x_dbu = 100;
  opt.virtual_clock_master = "inv";
  opt.virtual_clock_leaf_fanout = 4;
  for (const bool late_sites : {true, false}) {
    opt.margin_repeaters = late_sites;
    const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt);
    EXPECT_EQ(plan.density_full_gcells == 0, late_sites) << plan.density_peak;
  }
}

// Cells beside a macro. The right half of their tile is its margin, the left half has room for 8 of them.
struct Beside_a_margin : Fixture {
  Legroute_options closed;
  explicit Beside_a_margin(int cells) : Fixture(20, 4) {
    auto& ram = tech.macros["ram"];
    ram.klass = "BLOCK";
    ram.width = .5;
    ram.height = 1;
    fp.components[cell("ram", 500, 0)].place.status = ph::Status::FIXED;
    std::vector<size_t> ids;
    for (int i = 0; i < cells; ++i) {
      ids.push_back(cell("inv", 100 * (i / 4), 250 * (i % 4)));
    }
    net({
        {ids.front(), "Y"},
        { ids.back(), "A"}
    });
    closed.clock_charge = false;
    closed.hard_pin_limit = 0;
    closed.retained_tile_width = 500;
    closed.macro_halo_x_dbu = 300;
    closed.margin_repeaters = true;
  }
};

// Logic that finds no room beside the margins gets them in a second plan, and the later plans follow it.
TEST(LegroutePlan, MarginsOpenForCellsThatNeedThem) {
  Beside_a_margin f(12);
  auto closed = f.closed;
  closed.repair_moves = 10;
  gcell::Hints hints;
  Legroute_congestion map;
  auto plan = legroute_plan(f.tech, f.fp, f.timing, closed, {}, nullptr, 0, &map, nullptr, &hints);
  EXPECT_TRUE(plan.closed_margins);
  EXPECT_GT(plan.density_full_gcells, 0u);
  EXPECT_FALSE(hints.open_margins);
  auto options = closed;
  ASSERT_TRUE(legroute_open_margins(f.tech, f.fp, f.timing, options, {}, nullptr, 0, plan, &map, nullptr, &hints));
  EXPECT_TRUE(options.open_margins);
  EXPECT_TRUE(plan.open_margins);
  EXPECT_EQ(plan.unrouted + plan.overflow_tracks + plan.density_full_gcells + plan.pin_full_gcells, 0u);
  EXPECT_FALSE(legroute_open_margins(f.tech, f.fp, f.timing, options, {}, nullptr, 0, plan)) << "they are open";
  std::stringstream saved;
  gcell::write_hints(hints, saved);
  auto later = closed;
  later.follow(gcell::read_hints(saved));
  EXPECT_TRUE(later.open_margins);
  EXPECT_EQ(later.retained_tile_width, 500);

  // The verdict on the plan that is realized does the same. The gate of a flow whose cells are legal before the route does not.
  for (const bool late_sites : {true, false}) {
    SCOPED_TRACE(late_sites);
    options = closed;
    options.margin_repeaters = late_sites;
    options.keep_edge_capacity = true;
    options.repair_moves = 0;
    options.buffer_drive = {"inv", "A", "Y", 4, 1e6};
    hints = {};
    const auto verdict = legroute_buffer_verdict(f.tech, f.fp, f.timing, options, {}, nullptr, 0, &hints);
    EXPECT_EQ(verdict.open_margins, late_sites);
    EXPECT_EQ(hints.open_margins, late_sites);
    EXPECT_EQ(verdict.density_full_gcells == 0, late_sites);
  }

  // Nothing is short, and an open net alone says nothing about room: they stay closed.
  f = Beside_a_margin(8);
  options = closed;
  plan = legroute_plan(f.tech, f.fp, f.timing, options);
  plan.unrouted = 1;
  EXPECT_FALSE(legroute_open_margins(f.tech, f.fp, f.timing, options, {}, nullptr, 0, plan));
  EXPECT_FALSE(options.open_margins);
  EXPECT_FALSE(plan.open_margins);

  // Only the tracks are short: no other plan of the same cells finds more of them, but the next steps may use the margins.
  plan.overflow_tracks = 3;
  hints = {};
  EXPECT_TRUE(legroute_open_margins(f.tech, f.fp, f.timing, options, {}, nullptr, 0, plan, nullptr, nullptr, &hints));
  EXPECT_TRUE(options.open_margins && plan.open_margins && hints.open_margins);
  EXPECT_EQ(plan.overflow_tracks, 3u);

  // More cells than the margins can take: they open too. An open net counts more than full gcells.
  f = Beside_a_margin(28);
  options = closed;
  plan = legroute_plan(f.tech, f.fp, f.timing, options);
  const auto full = plan.density_full_gcells + plan.pin_full_gcells;
  EXPECT_GT(full, 0u);
  for (const bool open_net : {false, true}) {
    options = closed;
    auto other = plan;
    if (open_net) {
      other.unrouted = 1;
      other.pin_full_gcells = 0;
      other.density_full_gcells = 1;
    }
    EXPECT_TRUE(legroute_open_margins(f.tech, f.fp, f.timing, options, {}, nullptr, 0, other));
    EXPECT_TRUE(options.open_margins && other.open_margins);
    EXPECT_EQ(other.unrouted, 0u);
    EXPECT_GT(other.density_full_gcells + other.pin_full_gcells, 0u);
    EXPECT_LE(other.density_full_gcells + other.pin_full_gcells, full);
  }
}

// A revision that lacks room is not taken, so the margins of the plan that it revises do not open for it.
TEST(LegroutePlan, ARevisionLeavesTheMarginsClosed) {
  Beside_a_margin roomy(8), crowded(12);
  auto options = roomy.closed;
  options.keep_edge_capacity = true;
  options.buffer_drive = {"inv", "A", "Y", 4, 1e6};
  auto best = std::make_shared<gcell::Hints>();
  EXPECT_EQ(legroute_buffer_verdict(roomy.tech, roomy.fp, roomy.timing, options, {}, nullptr, 0, best.get()).density_full_gcells, 0u);
  for (const bool revised : {true, false}) {
    SCOPED_TRACE(revised);
    options.buffer_drive.revision = revised ? std::make_shared<const Plan_revision>(best) : nullptr;
    gcell::Hints hints;
    const auto plan = legroute_buffer_verdict(crowded.tech, crowded.fp, crowded.timing, options, {}, nullptr, 0, &hints);
    EXPECT_EQ(plan.density_full_gcells > 0, revised);
    EXPECT_EQ(plan.open_margins, !revised);
    EXPECT_EQ(hints.open_margins, !revised);
  }
}

// The cells of a gcell take the free sites of the gcells around it. One without cells has nothing to legalize, even if the gcells that are
// around it are too small for the cells there.
TEST(LegroutePlan, AnEmptyGcellIsNotFull) {
  Fixture f(60, 4);  // six gcells of 40 sites in a row, the last two under a macro
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 1;
  ram.height = 1;
  f.fp.components[f.cell("ram", 2000, 0)].place.status = ph::Status::FIXED;
  Legroute_options options;
  options.clock_charge = false;
  options.hard_pin_limit = 0;
  options.retained_tile_width = 500;
  std::vector<size_t> ids;
  const auto full = [&](int cells) {  // two sites wide, all in the third gcell
    while (int(ids.size()) < cells) {
      ids.push_back(f.cell("inv", 1000 + 100 * (int(ids.size()) / 4 % 5), 250 * (int(ids.size()) % 4)));
    }
    return legroute_plan(f.tech, f.fp, f.timing, options).density_full_gcells;
  };
  ids.push_back(f.cell("inv", 1000, 0));
  ids.push_back(f.cell("inv", 1100, 0));
  f.net({
      {ids[0], "Y"},
      {ids[1], "A"}
  });
  EXPECT_EQ(full(70), 0u) << "160 sites for cells of 140, although the gcells beside see only 120";
  EXPECT_EQ(full(90), 1u) << "cells of 180 sites";
}

TEST(LegroutePlan, LateCellsAreKnownByTheirNames) {
  for (const auto* name : {"__gr_buffer_3", "u_core.u_alu.__gr_buffer_3", "__gr_fork_0_1", "__pcrs_l_12", "a.b.__pcrs_t"}) {
    EXPECT_TRUE(gcell::placed_late(name)) << name;
  }
  for (const auto* name : {"", "u1", "__pcrs_x.u1", "my__pcrs_x", "__gr_buffer"}) {
    EXPECT_FALSE(gcell::placed_late(name)) << name;
  }
}

// The free sites are for all cells, the margins for the repeaters and the clock tree.
TEST(LegroutePlan, OnlyLateCellsFillAMacroMargin) {
  const auto fits = [](int logic, int late, bool open, std::string_view prefix = gcell::kRepeater_prefix, bool all = false) {
    Fixture f(20, 4);
    auto& ram = f.tech.macros["ram"];
    ram.klass = "BLOCK";
    ram.width = .5;
    ram.height = 1;
    f.fp.components[f.cell("ram", 0, 0)].place.status = ph::Status::FIXED;
    size_t last = 0;
    for (int i = 0; i < logic + late; ++i) {  // columns of four, two sites wide, from the right edge
      const auto c = f.cell("inv", 900 - 100 * (i / 4), 250 * (i % 4));
      if (i >= logic) {
        f.fp.components[c].name = std::string(prefix) + std::to_string(i);
      }
      if (i) {
        f.net({
            {last, "Y"},
            {   c, "A"}
        });
      }
      last = c;
    }
    Legroute_options opt;
    opt.clock_charge = false;
    opt.hard_pin_limit = 0;
    opt.retained_tile_width = 500;
    opt.macro_halo_x_dbu = 400;  // 8 sites are left free, and 32 are margin
    opt.margin_repeaters = open;
    opt.open_margins = all;
    const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt);
    return plan.density_full_gcells == 0 && plan.pin_full_gcells == 0;
  };
  EXPECT_TRUE(fits(4, 0, false));
  EXPECT_FALSE(fits(4, 1, false));
  for (const std::string_view prefix : {gcell::kRepeater_prefix, std::string_view("__pcrs_")}) {
    EXPECT_TRUE(fits(4, 16, true, prefix)) << prefix;
    EXPECT_FALSE(fits(4, 17, true, prefix)) << prefix;
  }
  EXPECT_FALSE(fits(5, 3, true));
  EXPECT_TRUE(fits(20, 0, true, "", true)) << "with the margins open";
}

// A repeater in the margin of a macro makes no room for the cells beside it. So the repair moves these cells, and it leaves
// the repeater on the way of its net.
TEST(LegroutePlan, LocalRepairLeavesTheRepeatersOfAMargin) {
  for (const bool pins : {false, true}) {
    SCOPED_TRACE(pins);
    Fixture f;
    auto& ram = f.tech.macros["ram"];
    ram.klass = "BLOCK";
    ram.width = pins ? .5 : 8;
    ram.height = 1;
    for (int y : {0, 2000}) {
      f.fp.components[f.cell("ram", pins ? 0 : 1000, y)].place.status = ph::Status::FIXED;
    }
    const auto repeater = [&](int x, int y) {
      const auto c = f.cell("inv", x, y);
      f.fp.components[c].name = std::string(gcell::kRepeater_prefix) + std::to_string(c);
      return c;
    };
    if (pins) {  // eight free sites beside the margin, for the ten pins of five cells
      std::vector<size_t> cells;
      for (int i = 0; i < 3; ++i) {
        cells.push_back(repeater(600 + 100 * i, 0));
      }
      for (int i = 0; i < 5; ++i) {
        cells.push_back(f.cell("inv", 900, 250 * (i % 4)));
      }
      for (size_t i = 0; i < cells.size(); ++i) {
        f.net({
            {                     cells[i], "Y"},
            {cells[(i + 1) % cells.size()], "A"}
        });
      }
    } else {  // the margins fill the channel between the macros, and the free column beside it is full
      for (int i = 0; i < 8; ++i) {
        repeater(1000 + 100 * (i % 4), 1250 + 250 * (i / 4));
      }
      for (int i = 0; i < 62; ++i) {
        f.cell("inv", 100 * (i / 8 % 5), 250 * (i % 8));
      }
    }
    Legroute_options opt;
    opt.clock_charge = false;
    opt.hard_pin_limit = 0;
    opt.retained_tile_width = 500;
    opt.macro_halo_x_dbu = pins ? 400 : 500;
    opt.macro_halo_y_dbu = pins ? 0 : 500;
    opt.margin_repeaters = true;
    opt.repair_moves = 100;
    const auto before = legroute_plan(f.tech, f.fp, f.timing, opt);
    ASSERT_GT(pins ? before.pin_full_gcells : before.density_full_gcells, 0u);
    ASSERT_FALSE(before.repairs.empty());
    EXPECT_EQ(before.repair_left, 0u);
    for (const auto& move : before.repairs) {
      auto& cell = f.fp.components.at(move.component);
      EXPECT_FALSE(cell.name.view().starts_with(gcell::kRepeater_prefix));
      cell.place.x = move.x;
      cell.place.y = move.y;
    }
    const auto after = legroute_plan(f.tech, f.fp, f.timing, opt);
    EXPECT_EQ(after.pin_full_gcells + after.density_full_gcells, 0u);
  }
}

// A long net keeps no way for the next plan: the shortest one can run over a macro, where no repeater can stand. A net
// within the reach of its driver keeps its way.
TEST(LegroutePlan, ALongNetWithoutRepeatersIsRoutedAgain) {
  Fixture f;
  f.tech.macros["buf"] = f.tech.macros.at("inv");
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 8;
  ram.height = 1;
  f.fp.components[f.cell("ram", 1000, 1000)].place.status = ph::Status::FIXED;
  f.net({
      {f.cell("inv",    0, 1250), "Y"},
      {f.cell("inv", 9800, 1250), "A"}
  });
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.clock_charge = false;
  opt.retained_tile_width = 500;
  gcell::Hints first;
  legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &first);
  const auto& way = first.nets.at("n0");
  const int row = way.access_tiles.at(0) / first.cols;
  ASSERT_TRUE(std::ranges::all_of(way.edges, [&](int tile) { return tile / first.cols == row; }));  // over the macro
  opt.retained_guides = std::make_shared<gcell::Hints>(first);
  for (const auto& [reach, again] : {
           std::pair{ 1500.,  true},
           std::pair{20000., false}
  }) {
    SCOPED_TRACE(reach);
    opt.buffer_drive = {"buf", "A", "Y", 2, reach};
    opt.buffer_drive.max_cells = 100;
    opt.buffer_drive.wire_ohm_dbu = .5;
    opt.buffer_drive.wire_cap_ff_dbu = .01;
    opt.buffer_drive.enforce_local_capacity = true;
    opt.buffer_drive.strengths = {
        {"buf", .1, 1., 100., .025, 0., 2}
    };
    gcell::Hints second;
    legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &second);
    if (again) {
      ASSERT_EQ(second.buffers.size(), 1u);
      const auto& tree = second.buffers.begin()->second;
      const size_t n = tree.instances.size();
      EXPECT_EQ(tree.segments.load_ff.size(), n + 1);
      EXPECT_EQ(tree.segments.parent.size(), n + tree.sinks.size());
      EXPECT_EQ(tree.segments.wire_ps.size(), tree.segments.parent.size());
      for (size_t j = 0; j < n; ++j) {
        EXPECT_GT(tree.segments.parent.at(j), j);
        EXPECT_LE(tree.segments.parent.at(j), n);
      }
      EXPECT_GE(second.buffers.begin()->second.instances.size(), 5u);  // over the macro: one at each end
    } else {
      EXPECT_TRUE(second.buffers.empty());
      EXPECT_EQ(second.nets.at("n0").edges, way.edges);
    }
  }
}

TEST(LegroutePlan, ALocalEditCanRenumberNetsWithoutLosingUnchangedGuides) {
  Fixture f;
  for (int i = 0; i < 4; ++i) {
    f.net({
        {f.cell("inv",    0,  500 + 500 * i), "Y"},
        {f.cell("inv", 4000, 2500 - 500 * i), "A"}
    });
  }
  Legroute_options opt;
  opt.clock_charge = false;
  opt.keep_edge_capacity = true;
  auto plan = std::make_shared<gcell::Hints>();
  legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, plan.get());
  opt.retained_guides = plan;
  opt.retained_frame = std::make_shared<ph::Floorplan>(f.fp);
  for (size_t i = 0; i < f.fp.nets.size(); ++i) {
    f.fp.nets[i].name = "new_" + std::to_string(i);
  }
  std::swap(f.fp.nets[0].connections.back(), f.fp.nets[1].connections.back());
  testing::internal::CaptureStderr();
  gcell::Hints edited;
  const auto report = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &edited);
  const auto log = testing::internal::GetCapturedStderr();
  EXPECT_EQ(report.unrouted, 0u);
  EXPECT_TRUE(log.contains("retained 2 net guides, searching 2")) << log;
  EXPECT_EQ(edited.nets.at("new_2").edges, plan->nets.at("n2").edges);
}

TEST(LegroutePlan, PlansOfOnePlacementShareTheirWays) {
  Fixture f;
  f.tech.macros["buf"] = f.tech.macros.at("inv");
  for (int i = 0; i < 4; ++i) {
    f.net({
        {f.cell("inv",    0,  500 + 500 * i), "Y"},
        {f.cell("inv", 4000, 2500 - 500 * i), "A"}
    });
  }
  Legroute_options opt;
  opt.clock_charge = false;
  opt.buffer_drive = {"buf", "A", "Y", 2, 1000};
  opt.buffer_drive.max_cells = 100;
  const auto plan = [&] {
    gcell::Hints hints;
    testing::internal::CaptureStderr();
    const auto verdict = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
    const bool reused = testing::internal::GetCapturedStderr().contains("retained 4 net guides, searching 0");
    EXPECT_EQ(verdict.unrouted, 0u);
    std::vector<int> tiles;
    for (const auto& [driver, tree] : hints.buffers) {
      for (const auto& branch : tree.topology.branches) {
        tiles.push_back(branch.tile);
      }
    }
    return std::pair{tiles, reused};
  };
  const auto alone = plan();
  EXPECT_FALSE(alone.first.empty());
  EXPECT_FALSE(alone.second);
  opt.memo = route_memo();
  EXPECT_EQ(plan(), alone);  // the first one leaves its ways
  EXPECT_EQ(plan(), std::pair(alone.first, true));
}

// Three long nets of two pins. The second one has to go around a macro that takes all tracks.
struct Long_nets : Legroute_test_frame {
  Legroute_options opt;
  std::shared_ptr<Legroute_options::Buffer_drive::Pin_models> models = std::make_shared<Legroute_options::Buffer_drive::Pin_models>();
  using Hints = std::shared_ptr<const gcell::Hints>;
  Long_nets() {
    tech.macros["small"] = tech.macros.at("inv");
    tech.macros["large"] = tech.macros.at("nand");
    timing.time_unit_ps = 1;
    timing.clock_period = 1000;
    for (int i = 0; i < 3; ++i) {
      net({
          {cell("inv",    0, 500 + 1250 * i), "Y"},
          {cell("inv", 9000, 500 + 1250 * i), "A"}
      });
    }
    auto& ram = tech.macros["ram"];
    ram.klass = "BLOCK";
    ram.width = 4;
    ram.height = 1;
    for (const auto& layer : tech.routing_layers) {
      ram.obstructions.push_back({
          layer, {0, 0, 4, 1}
      });
    }
    fp.components[cell("ram", 2500, 1000)].place.status = ph::Status::FIXED;
    opt.keep_edge_capacity = true;
    opt.clock_charge = false;
    opt.retained_tile_width = 500;
    opt.buffer_drive = {"small", "A", "Y", 4, 1500};
    opt.buffer_drive.max_cells = 100;
    opt.buffer_drive.wire_ohm_dbu = .5;
    opt.buffer_drive.wire_cap_ff_dbu = .002;
    opt.buffer_drive.strengths = {
        {"small", 1., 5., 3000., .0250, 0., 4},
        {"large", 2., 5.,  800., .0375, 0., 4}
    };
    models->output_ohm[{Name("inv"), Name("Y")}] = 3000;
    models->input_ff[{Name("inv"), Name("A")}] = 1;
    opt.buffer_drive.pins = models;
  }
  // With this much time for each net.
  Hints plan(std::array<double, 3> time) {
    for (int i = 0; i < 3; ++i) {
      timing.pin(std::format("c{}:Y", 2 * i)).slack = timing.pin(std::format("c{}:A", 2 * i + 1)).slack = time[size_t(i)];
    }
    auto hints = std::make_shared<gcell::Hints>();
    const auto verdict = legroute_buffer_verdict(tech, fp, timing, opt, {}, nullptr, 0, hints.get());
    EXPECT_EQ(verdict.unrouted, 0u);
    EXPECT_EQ(verdict.overflow_tracks, 0u);
    return hints;
  }
  Hints revise(const Hints& best, std::array<double, 3> time, bool narrow, std::set<std::string, std::less<>> settled = {}) {
    opt.retained_guides = best;
    opt.buffer_drive.revision = std::make_shared<const Plan_revision>(best, std::move(settled), narrow);
    return plan(time);
  }
  static const gcell::Buffer_assignment& tree(const Hints& hints, int i) { return hints->buffers.at(std::format("c{}:Y", 2 * i)); }
  static auto larges(const Hints& hints, int i) { return std::ranges::count(tree(hints, i).masters, "large"); }
  static double area(const Hints& hints, int i) { return .025 * double(tree(hints, i).masters.size()) + .0125 * double(larges(hints, i)); }
  static size_t length(const Hints& hints, int i) {  // tile edges
    size_t edges = hints->nets.at(std::format("n{}", i)).edges.size();
    if (const auto planned = hints->buffers.find(std::format("c{}:Y", 2 * i)); planned != hints->buffers.end()) {
      for (const auto& repeater : planned->second.instances) {
        edges += hints->nets.at(repeater + "_net").edges.size();
      }
    }
    return edges / 2;
  }
  // The same repeaters, and the same way through them.
  static bool same(const Hints& a, const Hints& b, int i) {
    const auto &old = tree(a, i), &now = tree(b, i);
    const auto way = [&](const std::string& net) { return a->nets.at(net).edges == b->nets.at(net).edges; };
    return old.masters == now.masters && old.topology == now.topology && way(std::format("n{}", i))
           && std::ranges::all_of(old.instances, [&](const auto& repeater) { return way(repeater + "_net"); });
  }
};

// A later plan of one placement starts from the best one so far. What it does not plan again keeps its repeaters and its way through them.
TEST(LegroutePlan, ARevisionChangesOnlyWhatItIsMadeFor) {
  Long_nets f;
  // The first plan, with estimated times: the first net is critical, the others have time enough for some small repeaters.
  const auto best = f.plan({10, 180, 180});
  ASSERT_EQ(best->buffers.size(), 3u);
  for (int i : {1, 2}) {
    EXPECT_GT(f.larges(best, i), 0);
    EXPECT_LT(f.larges(best, i), std::ssize(f.tree(best, i).masters));
  }
  // Measured, the second net has much more time than that, and the third none. The macro is gone, so that another way is shorter.
  f.fp.components.pop_back();
  const std::array<double, 3> measured{10, 900, 12};
  const auto anew = f.plan(measured);
  EXPECT_LT(f.length(anew, 1), f.length(best, 1));
  EXPECT_LT(f.larges(anew, 1), f.larges(best, 1));

  const auto faster = f.revise(best, measured, false);
  EXPECT_TRUE(f.same(best, faster, 0));  // already as fast as it gets
  EXPECT_TRUE(f.same(best, faster, 1));
  EXPECT_FALSE(f.same(best, faster, 2));
  EXPECT_EQ(f.larges(faster, 2), std::ssize(f.tree(faster, 2).masters));
  EXPECT_TRUE(f.same(best, f.revise(best, measured, false, {"c4:Y"}), 2));  // another tree made it worse before

  const auto less = f.revise(best, measured, true);
  EXPECT_TRUE(f.same(best, less, 0));
  EXPECT_LT(f.larges(less, 1), f.larges(best, 1));
  EXPECT_EQ(f.tree(less, 1).topology, f.tree(best, 1).topology);
  EXPECT_TRUE(f.same(best, less, 2));  // no time to give
  EXPECT_TRUE(f.same(best, f.revise(best, measured, true, {"c2:Y"}), 1));
}

TEST(LegroutePlan, OneRevisionCanGrowAndShrinkDifferentTrees) {
  Long_nets f;
  const auto best = f.plan({10, 180, 900});
  f.fp.components.pop_back();  // the obstruction no longer blocks the shorter way
  f.opt.retained_guides = best;
  f.opt.buffer_drive.revision = std::make_shared<const Plan_revision>(best, std::set<std::string, std::less<>>{"c0:Y"}, false, true);
  const auto both = f.plan({10, 900, 12});
  EXPECT_TRUE(f.same(best, both, 0));
  EXPECT_LT(f.larges(both, 1), f.larges(best, 1));
  EXPECT_GT(f.larges(both, 2), f.larges(best, 2));
  EXPECT_EQ(f.larges(both, 2), std::ssize(f.tree(both, 2).masters));
}

// The third net is late, and all the room is taken. The second one has time to give, and its smaller tree leaves some.
TEST(LegroutePlan, TheRoomOfASmallerTreeServesALateNetOfTheSameRevision) {
  Long_nets f;
  f.opt.buffer_drive.timed_trees = false;
  const auto best = f.plan({10, 180, 180});
  ASSERT_EQ(best->buffers.size(), 3u);
  double room = 0;
  for (int i = 0; i < 3; ++i) {
    room += f.area(best, i);
  }
  ASSERT_LT(f.larges(best, 2), std::ssize(f.tree(best, 2).masters));
  f.opt.buffer_drive.area_budget = room + 1e-6;
  f.opt.retained_guides = best;
  f.opt.buffer_drive.revision = std::make_shared<const Plan_revision>(best, std::set<std::string, std::less<>>{"c0:Y"}, false, true);
  const auto next = f.plan({10, 900, 12});
  EXPECT_TRUE(f.same(best, next, 0));
  EXPECT_LT(f.area(next, 1), f.area(best, 1));
  EXPECT_GT(f.larges(next, 2), f.larges(best, 2));
  EXPECT_LE(f.area(next, 0) + f.area(next, 1) + f.area(next, 2), room + 1e-6);
}

// The nets that are planned again share the room that the others leave, and none of them loses its tree to one before it.
TEST(LegroutePlan, ARevisionTakesNoRoomFromAStandingTree) {
  Long_nets f;
  f.opt.buffer_drive.timed_trees = false;  // its trees need less room
  const auto best = f.plan({10, 180, 180});
  ASSERT_EQ(best->buffers.size(), 3u);
  // Now all of them are late, and the room is that of their trees.
  double room = 0;
  for (int i = 0; i < 3; ++i) {
    EXPECT_GT(f.larges(best, i), 0);
    room += f.area(best, i);
  }
  f.opt.buffer_drive.area_budget = room + 1e-6;
  const auto next = f.revise(best, {10, 11, 12}, false);
  ASSERT_EQ(next->buffers.size(), 3u);
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(f.tree(next, i).masters.size(), f.tree(best, i).masters.size());
    EXPECT_GE(f.larges(next, i), f.larges(best, i));
    room -= f.area(next, i);
  }
  EXPECT_GE(room, -1e-6);
}

// The first net is not planned any more. The room of its tree is free then.
TEST(LegroutePlan, ARevisionFreesTheRoomOfATreeThatIsNotPlannedAgain) {
  Long_nets f;
  f.opt.buffer_drive.timed_trees = false;
  const auto best = f.plan({10, 180, 180});
  ASSERT_EQ(best->buffers.size(), 3u);
  double room = 0;
  for (int i = 0; i < 3; ++i) {
    room += f.area(best, i);
    EXPECT_LT(f.larges(best, i), i ? std::ssize(f.tree(best, i).masters) : 100);
  }
  f.opt.buffer_drive.area_budget = room + 1e-6;
  f.opt.buffer_drive.control_drivers = std::make_shared<const std::set<std::string>>(std::set<std::string>{"c0"});
  const auto next = f.revise(best, {10, 11, 12}, false);
  EXPECT_FALSE(next->buffers.contains("c0:Y"));
  for (int i : {1, 2}) {
    EXPECT_EQ(f.larges(next, i), std::ssize(f.tree(next, i).masters));  // all of them are the fast ones now
  }
}

// Two late nets with a small repeater each, and four free sites. A large one takes three of them.
TEST(LegroutePlan, ARevisionKeepsTheSitesOfAStandingTree) {
  Legroute_test_frame f(60, 4);
  f.tech.macros["small"] = f.tech.macros.at("inv");
  f.tech.macros["large"] = f.tech.macros.at("nand");
  f.timing.time_unit_ps = 1;
  f.timing.clock_period = 1000;
  for (int i = 0; i < 2; ++i) {
    f.net({
        {f.cell("inv",    0, 500 * i), "Y"},
        {f.cell("inv", 2900, 500 * i), "A"}
    });
  }
  for (const int sites : {8, 9, 10}) {
    auto& fill = f.tech.macros["fill" + std::to_string(sites)] = f.tech.macros.at("inv");
    fill.width = .05 * sites;
  }
  for (int row = 0; row < 4; ++row) {
    for (int tile = 0; tile < 6; ++tile) {
      const bool pins = row % 2 == 0 && tile % 5 == 0;
      f.cell(pins ? "fill8" : tile == 2 ? "fill9" : "fill10", 500 * tile + (pins && !tile ? 100 : 0), 250 * row);
    }
  }
  auto models = std::make_shared<Legroute_options::Buffer_drive::Pin_models>();
  models->output_ohm[{Name("inv"), Name("Y")}] = 500;
  models->input_ff[{Name("inv"), Name("A")}] = 1;
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.clock_charge = false;
  opt.retained_tile_width = 500;
  opt.buffer_drive = {"small", "A", "Y", 4, 1500};
  opt.buffer_drive.timed_trees = false;
  opt.buffer_drive.wire_ohm_dbu = .5;
  opt.buffer_drive.wire_cap_ff_dbu = .002;
  opt.buffer_drive.pins = models;
  opt.buffer_drive.strengths = {
      {"small", 1., 5., 3000., .0250, 0., 4}
  };
  const auto plan = [&](double time) {
    for (int i = 0; i < 4; ++i) {
      f.timing.pin(std::format("c{}:{}", i, i % 2 ? "A" : "Y")).slack = time + i / 2;
    }
    auto hints = std::make_shared<gcell::Hints>();
    legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, hints.get());
    return hints;
  };
  const auto best = plan(10);
  ASSERT_EQ(best->buffers.size(), 2u);
  opt.buffer_drive.strengths.push_back({"large", 2., 5., 800., .0375, 0., 4});
  opt.buffer_drive.revision = std::make_shared<const Plan_revision>(best);
  const auto masters = [&](const gcell::Hints& h, int i) {
    const auto tree = h.buffers.find(std::format("c{}:Y", 2 * i));
    return tree == h.buffers.end() ? std::vector<std::string>{} : tree->second.masters;
  };
  using Masters = std::vector<std::string>;
  const auto faster = plan(10);
  EXPECT_EQ(masters(*faster, 0), Masters{"large"});
  EXPECT_EQ(masters(*faster, 1), Masters{"large"});
  opt.buffer_drive.enforce_local_capacity = true;
  const auto fitted = plan(10);
  EXPECT_EQ(masters(*fitted, 0), Masters{"small"});
  EXPECT_EQ(masters(*fitted, 1), Masters{"small"});
}

// Two nets that each want a repeater, and room for one. The slack of a net assumes that it has its repeaters: the first one has less, but
// can do without. The second one is late alone, because its source is weak.
TEST(LegroutePlan, ScarceRoomGoesToTheNetThatIsWorstWithoutIt) {
  for (const int weak : {0, 1}) {
    SCOPED_TRACE(weak);
    Legroute_test_frame f(60, 4);
    f.tech.macros["buf"] = f.tech.macros.at("inv");
    f.tech.macros["weak"] = f.tech.macros.at("inv");
    f.timing.time_unit_ps = 1;
    f.timing.clock_period = 1000;
    for (int i = 0; i < 2; ++i) {
      f.net(
          {
              {f.cell(i == weak ? "weak" : "inv",    0, 500 * i), "Y"},
              {                     f.cell("inv", 2900, 500 * i), "A"}
      },
          i == weak ? 60 : 50);
    }
    for (const int sites : {8, 9, 10}) {
      auto& fill = f.tech.macros["fill" + std::to_string(sites)] = f.tech.macros.at("inv");
      fill.width = .05 * sites;
    }
    for (int row = 0; row < 4; ++row) {  // all sites but two, in one tile
      for (int tile = 0; tile < 6; ++tile) {
        const bool pins = row % 2 == 0 && tile % 5 == 0;
        f.cell(pins ? "fill8" : tile == 2 && row < 2 ? "fill9" : "fill10", 500 * tile + (pins && !tile ? 100 : 0), 250 * row);
      }
    }
    auto models = std::make_shared<Legroute_options::Buffer_drive::Pin_models>();
    models->output_ohm[{Name("inv"), Name("Y")}] = 1000;
    models->output_ohm[{Name("weak"), Name("Y")}] = 40000;
    models->input_ff[{Name("inv"), Name("A")}] = 1;
    Legroute_options opt;
    opt.keep_edge_capacity = true;
    opt.clock_charge = false;
    opt.retained_tile_width = 500;
    opt.buffer_drive = {"buf", "A", "Y", 4, 1500};
    opt.buffer_drive.timed_trees = false;
    opt.buffer_drive.wire_ohm_dbu = .5;
    opt.buffer_drive.wire_cap_ff_dbu = .002;
    opt.buffer_drive.pins = models;
    opt.buffer_drive.strengths = {
        {"buf", 1., 5., 3000., .0250, 0., 4}
    };
    gcell::Hints hints;
    const auto free_choice = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, nullptr, nullptr, &hints);
    ASSERT_EQ(hints.buffers.size(), 2u);
    EXPECT_GT(free_choice.density_full_gcells, 0u);
    const auto fitted = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
    EXPECT_EQ(fitted.density_full_gcells, 0u);
    ASSERT_EQ(hints.buffers.size(), 1u);
    EXPECT_EQ(hints.buffers.begin()->first, std::format("c{}:Y", 2 * weak));
  }
}

// Two of its stages stand in one cell with two buffers. It is no other tree because of that.
TEST(LegroutePlan, ATreeWithASharedForkStaysInARevision) {
  Legroute_test_frame f;
  f.tech.macros["small"] = f.tech.macros.at("inv");
  f.tech.macros["large"] = f.tech.macros.at("nand");
  auto& fork = f.tech.macros["fork"] = f.tech.macros.at("nand");
  fork.pins["Z"] = fork.pins.at("Y");
  f.timing.time_unit_ps = 1;
  f.timing.clock_period = 1000;
  std::vector<std::pair<size_t, std::string>> pins{
      {f.cell("inv", 0, 1000), "Y"}
  };
  for (int i = 0; i < 8; ++i) {
    pins.emplace_back(f.cell("inv", 6000 + 100 * i, 1000), "A");
  }
  f.net(pins, 5);
  f.net(
      {
          {f.cell("inv",    0, 3000), "Y"},
          {f.cell("inv", 9000, 3000), "A"}
  },
      0);  // the critical one
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.clock_charge = false;
  opt.tile_rows = 8;
  opt.retained_tile_width = 2000;
  opt.buffer_drive = {"small", "A", "Y", 4, 100000};
  opt.buffer_drive.timed_trees = false;
  opt.buffer_drive.wire_cap_ff_dbu = .002;
  opt.buffer_drive.strengths = {
      {"small", 1., 5., 3000., .0250, 0., 4},
      {"large", 2., 5.,  800., .0375, 0., 4}
  };
  opt.buffer_drive.forks.push_back({"fork", "A", "Y", "Z", 1.5});
  auto best = std::make_shared<gcell::Hints>();
  legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, best.get());
  ASSERT_EQ(best->buffers.at("c0:Y").forks.size(), 1u);
  for (const auto& pin : f.fp.nets.front().connections) {
    f.timing.pin(pin.instance.str() + ":" + pin.pin.str()).slack = 900;  // enough for the smallest repeaters
  }
  opt.retained_guides = best;
  opt.buffer_drive.revision = std::make_shared<const Plan_revision>(best, std::set<std::string, std::less<>>{"c0:Y"}, false);
  gcell::Hints next;
  legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &next);
  EXPECT_EQ(next.buffers.at("c0:Y").masters, best->buffers.at("c0:Y").masters);
  EXPECT_EQ(next.buffers.at("c0:Y").topology, best->buffers.at("c0:Y").topology);
  EXPECT_EQ(next.buffers.at("c0:Y").forks.size(), 1u);
}

TEST(LegroutePlan, SampledEnablesReserveLongBranchesBeforeClockSiting) {
  Long_nets f;
  f.opt.virtual_clock_master = "small";
  f.opt.buffer_drive.sampled_enable_drivers = std::make_shared<const std::set<std::string>>(std::set<std::string>{"c0"});
  const auto long_span = f.plan({10, 10, 10});
  EXPECT_TRUE(long_span->buffers.contains("c0:Y"));
  f.opt.buffer_drive.reach_dbu = 6000;
  const auto short_span = f.plan({10, 10, 10});
  EXPECT_FALSE(short_span->buffers.contains("c0:Y"));
  EXPECT_TRUE(short_span->buffers.contains("c4:Y"));
  f.opt.virtual_clock_master.clear();
  EXPECT_TRUE(f.plan({10, 10, 10})->buffers.contains("c0:Y"));
}

// A revision leaves a net without repeaters alone, and on its way, as long as it is in time.
TEST(LegroutePlan, ARevisionGivesRepeatersOnlyToABareNetThatIsLate) {
  Long_nets f;
  const auto drive = std::exchange(f.opt.buffer_drive, {});
  const auto best = f.plan({500, 500, 500});
  ASSERT_TRUE(best->buffers.empty());
  f.opt.buffer_drive = drive;
  f.fp.components.pop_back();  // without the macro its way would be shorter
  EXPECT_LT(f.length(f.plan({500, 500, 500}), 1), f.length(best, 1));
  const auto in_time = f.revise(best, {500, 500, 500}, false);
  EXPECT_TRUE(in_time->buffers.empty());
  EXPECT_EQ(in_time->nets.at("n1").edges, best->nets.at("n1").edges);
  const auto late = f.revise(best, {500, 10, 500}, false);
  ASSERT_EQ(late->buffers.size(), 1u);
  EXPECT_FALSE(f.tree(late, 1).masters.empty());
  EXPECT_EQ(late->nets.at("n0").edges, best->nets.at("n0").edges);
  EXPECT_TRUE(f.revise(best, {500, 10, 500}, true)->buffers.empty());
}

// 18 fF of wire with 4.5 kohm, behind 3 kohm: a transition of 159 ps at the far end.
TEST(LegroutePlan, ANetWithTimeLosesItsRepeatersWithinTheLimitsOfItsSource) {
  const auto repeaters = [](double most_ff, double most_ps) {
    Long_nets f;
    const std::pair output{Name("inv"), Name("Y")};
    if (most_ff > 0) {
      f.models->output_max_ff[output] = most_ff;
    }
    if (most_ps > 0) {
      f.models->output_max_ps[output] = most_ps;
    }
    const auto plan = f.plan({10, 5000, 5000});
    EXPECT_TRUE(plan->buffers.contains("c0:Y"));  // critical
    return plan->buffers.contains("c4:Y");
  };
  EXPECT_TRUE(repeaters(0, 0)) << "nothing tells what the source may drive";
  EXPECT_FALSE(repeaters(30, 0));
  EXPECT_TRUE(repeaters(15, 0));
  EXPECT_FALSE(repeaters(0, 250));
  EXPECT_FALSE(repeaters(30, 250));
  EXPECT_TRUE(repeaters(30, 180)) << "no room for the detours of the routed wire";
}

TEST(LegroutePlan, TheLogTellsWhyALongNetHasNoRepeaters) {
  const auto told = [](Long_nets& f, std::array<double, 3> time) {
    testing::internal::CaptureStderr();
    f.plan(time);
    return testing::internal::GetCapturedStderr();
  };
  const std::string left = "longest net left without repeaters for ";
  Long_nets f;
  EXPECT_EQ(told(f, {10, 180, 180}).find(left), std::string::npos);
  f.models->output_max_ff[{Name("inv"), Name("Y")}] = 30;  // its source may drive it, and it has the time for that
  const auto spare = told(f, {10, 5000, 5000});
  EXPECT_NE(spare.find(left + "time to spare: n1 from c2:Y"), std::string::npos) << spare;
  EXPECT_EQ(spare.find("no admissible"), std::string::npos) << spare;
  Long_nets poor;
  poor.opt.buffer_drive.area_budget = .1;
  const auto budget = told(poor, {10, 10, 10});
  EXPECT_NE(budget.find(left + "no admissible buffered tree (area or stage budget): "), std::string::npos) << budget;
  Long_nets closed;  // the margins of a macro leave no tile for a repeater
  auto& wall = closed.tech.macros["wall"] = closed.tech.macros.at("ram");
  wall.width = 8;
  wall.height = 4;
  wall.obstructions.clear();
  closed.fp.components[closed.cell("wall", 500, 0)].place.status = ph::Status::FIXED;
  closed.opt.macro_halo_x_dbu = 500;
  const auto walls = told(closed, {10, 10, 10});
  EXPECT_NE(walls.find(left + "no admissible buffered tree (no branch): "), std::string::npos) << walls;
}

TEST(LegroutePlan, RemeasuresThreeRowBuffersOnTheOriginalGrid) {
  Fixture f;
  auto& buffer = f.tech.macros["buf"] = f.tech.macros.at("inv");
  buffer.height = .75;
  std::vector<std::pair<size_t, std::string>> pins{
      {f.cell("dff", 0, 1000), "Q"}
  };
  for (int i = 0; i < 5; ++i) {
    pins.emplace_back(f.cell("inv", 800 + i * 800, 1000), "A");
  }
  f.net(pins);
  Legroute_options opt;
  opt.clock_charge = false;
  opt.keep_edge_capacity = true;
  opt.buffer_drive = {"buf", "A", "Y", 2, 10000};
  opt.buffer_drive.max_cells = 100;
  gcell::Hints hints;
  const auto plan = legroute_buffer_verdict(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &hints);
  ASSERT_EQ(hints.buffers.size(), 1u);
  const auto& tree = hints.buffers.begin()->second;
  ASSERT_FALSE(tree.instances.empty());
  EXPECT_EQ(hints.tile_h, 1000);
  EXPECT_EQ(plan.unrouted, 0u);
  EXPECT_EQ(f.fp.components.size(), 6u);
}

TEST(LegroutePlan, GcellsOnlyThePlannedBufferStagesFillAreNotThePlacedCellsResidual) {
  // The limit is searched for: the cells alone stay under it everywhere, a planned stage puts a gcell over it.
  bool found = false;
  for (double limit = 1; limit > .005 && !found; limit *= .9) {
    Fixture f;
    f.tech.macros["buf"] = f.tech.macros.at("inv");
    std::vector<std::pair<size_t, std::string>> pins{
        {f.cell("inv", 0, 1250), "Y"}
    };
    for (int i = 0; i < 5; ++i) {
      pins.emplace_back(f.cell("inv", 100 + i * 100, 1250), "A");
    }
    f.net(pins);
    Legroute_options opt;
    opt.keep_edge_capacity = true;
    opt.clock_charge = false;
    opt.tile_rows = 8;
    opt.tile_flops = 8;
    opt.cell_density_limit = limit;
    const auto cells = legroute_plan(f.tech, f.fp, f.timing, opt);
    EXPECT_FALSE(cells.unbuffered_local_residual.has_value());
    EXPECT_EQ(cells.placed_local_residual(), cells.local_residual());
    opt.buffer_drive = {"buf", "A", "Y", 2, 10000};
    opt.buffer_drive.max_cells = 100;
    const auto staged = legroute_plan(f.tech, f.fp, f.timing, opt);
    if (cells.local_residual() != 0 || staged.local_residual() == 0) {
      continue;
    }
    found = true;
    ASSERT_TRUE(staged.unbuffered_local_residual.has_value());
    EXPECT_EQ(*staged.unbuffered_local_residual, 0u);
    EXPECT_EQ(staged.placed_local_residual(), 0u);
    EXPECT_GT(staged.density_gcells, 0u);
  }
  EXPECT_TRUE(found);
}

TEST(LegroutePlan, FixedClockSitesInMacroMarginsOnlyFundTheirOwnPins) {
  Fixture f(20, 4);
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = .5;
  ram.height = 1;
  f.fp.components[f.cell("ram", 0, 0)].place.status = ph::Status::FIXED;
  std::vector<size_t> cells;
  for (int row = 0; row < 4; ++row) {
    const auto c = f.cell("inv", 800, 250 * row);
    f.fp.components[c].name = "__pcrs_clk_" + std::to_string(row);
    f.fp.components[c].place.status = ph::Status::FIXED;
    cells.push_back(c);
  }
  cells.push_back(f.cell("inv", 900, 0));
  cells.push_back(f.cell("inv", 900, 250));
  for (size_t i = 0; i < cells.size(); ++i) {
    f.net({
        {                     cells[i], "Y"},
        {cells[(i + 1) % cells.size()], "A"}
    });
  }
  Legroute_options opt;
  opt.clock_charge = false;
  opt.hard_pin_limit = 0;
  opt.retained_tile_width = 500;
  opt.macro_halo_x_dbu = 450;  // four free sites outside the margin, eight occupied inside
  opt.margin_repeaters = true;
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(plan.pin_full_gcells, 0u);
  EXPECT_DOUBLE_EQ(plan.pin_peak, 1.);
  const auto extra = f.cell("inv", 900, 500);
  f.fp.nets.front().connections.push_back({f.fp.components[extra].name, "A"});
  const auto over = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(over.pin_full_gcells, 1u);
  EXPECT_DOUBLE_EQ(over.pin_peak, 1.25);
}

TEST(LegroutePlan, FixedLogicPinsUseTheirOccupiedSitesAndMovablePinsStillNeedFreeSites) {
  Fixture f(8, 1);
  std::vector<size_t> cells;
  for (int i = 0; i < 4; ++i) {
    cells.push_back(f.cell("inv", i * 100, 0));
    if (i < 3) {
      f.fp.components.back().place.status = ph::Status::FIXED;
    }
  }
  for (size_t i = 0; i < cells.size(); ++i) {
    f.net({
        {                     cells[i], "Y"},
        {cells[(i + 1) % cells.size()], "A"}
    });
  }
  Legroute_options opt;
  opt.tile_flops = 32;
  const auto full = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_DOUBLE_EQ(full.pin_peak, 1);
  EXPECT_EQ(full.pin_full_gcells, 0u);

  // One additional movable input on the two remaining sites.
  const auto extra = f.cell("inv", 300, 0);
  f.fp.nets.front().connections.push_back({f.fp.components[extra].name, "A"});
  const auto crowded = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_DOUBLE_EQ(crowded.pin_peak, 1.5);
  EXPECT_EQ(crowded.pin_full_gcells, 1u);
  const auto full_pins = std::ranges::find(crowded.full_gcells, "pins", &Legroute_plan_report::Gcell_over::term);
  ASSERT_NE(full_pins, crowded.full_gcells.end());
  EXPECT_GT(full_pins->have, 0);
  EXPECT_DOUBLE_EQ(full_pins->need, 1.5 * full_pins->have);
}

TEST(LegroutePlan, SpreadsOnlyMovableCellsFromPinFullGcellsAndRemeasuresTheProposal) {
  Fixture f(64, 8);
  std::vector<size_t> cells;
  for (int i = 0; i < 8; ++i) {
    cells.push_back(f.cell("inv", 800, 500));
  }
  f.fp.components.front().place.status = ph::Status::FIXED;
  for (size_t i = 0; i < cells.size(); ++i) {
    f.net({
        {                     cells[i], "Y"},
        {cells[(i + 1) % cells.size()], "A"}
    });
  }
  Legroute_options opt;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  const auto before = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_GT(before.pin_full_gcells, 0u);
  EXPECT_TRUE(before.pin_moves.empty());
  opt.spread_full_pins = true;
  const auto proposal = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_FALSE(proposal.pin_moves.empty());
  for (const auto& m : proposal.pin_moves) {
    ASSERT_NE(m.component, cells.front());
    auto& pos = f.fp.components.at(m.component).place;
    EXPECT_EQ(pos.x, 800);
    EXPECT_EQ(pos.y, 500);
    pos.x = m.x;
    pos.y = m.y;
  }
  const auto after = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(after.pin_full_gcells, 0u);
  EXPECT_EQ(after.unrouted, 0u);
  EXPECT_TRUE(after.pin_moves.empty());
}

TEST(LegroutePlan, LocalRepairClearsPinFullGcellsWithMovableCellsOnly) {
  Fixture f(64, 8);
  std::vector<size_t> cells;
  for (int i = 0; i < 8; ++i) {
    cells.push_back(f.cell("inv", 800, 500));
  }
  f.fp.components.front().place.status = ph::Status::FIXED;
  for (size_t i = 0; i < cells.size(); ++i) {
    f.net({
        {                     cells[i], "Y"},
        {cells[(i + 1) % cells.size()], "A"}
    });
  }
  Legroute_options opt;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  const auto before = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_GT(before.pin_full_gcells, 0u);
  EXPECT_TRUE(before.repairs.empty());  // no proposal unless asked
  opt.repair_moves = 100;
  const auto proposal = legroute_plan(f.tech, f.fp, f.timing, opt);
  const auto again = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_FALSE(proposal.repairs.empty());
  EXPECT_EQ(proposal.repair_left, 0u);
  ASSERT_EQ(again.repairs.size(), proposal.repairs.size());  // deterministic
  for (size_t i = 0; i < proposal.repairs.size(); ++i) {
    EXPECT_EQ(again.repairs[i].component, proposal.repairs[i].component);
    EXPECT_EQ(again.repairs[i].x, proposal.repairs[i].x);
    EXPECT_EQ(again.repairs[i].y, proposal.repairs[i].y);
  }
  for (const auto& m : proposal.repairs) {
    ASSERT_NE(m.component, cells.front());
    auto& pos = f.fp.components.at(m.component).place;
    pos.x = m.x;
    pos.y = m.y;
  }
  const auto after = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(after.pin_full_gcells, 0u);
  EXPECT_EQ(after.density_full_gcells, 0u);
  EXPECT_EQ(after.unrouted, 0u);
  EXPECT_TRUE(after.repairs.empty());

  // a bound of one move per proposal: the repair stops there and says what is left
  Fixture g(64, 8);
  for (int i = 0; i < 8; ++i) {
    g.cell("inv", 800, 500);
  }
  for (size_t i = 0; i < 8; ++i) {
    g.net({
        {          i, "Y"},
        {(i + 1) % 8, "A"}
    });
  }
  opt.repair_moves = 1;
  const auto bounded = legroute_plan(g.tech, g.fp, g.timing, opt);
  EXPECT_EQ(bounded.repairs.size(), 1u);
}

TEST(LegroutePlan, LateRepairPreservesTheCriticalPathWhenOtherCellsCanMove) {
  Fixture f(64, 8);
  for (int i = 0; i < 8; ++i) {
    f.cell("inv", 800, 500);
  }
  for (size_t i = 0; i < 8; ++i) {
    f.net(
        {
            {          i, "Y"},
            {(i + 1) % 8, "A"}
    },
        i == 0 ? -1 : 1);
  }
  f.fp.nets[6].wires.push_back(ph::Wire{});
  Legroute_options opt;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  opt.repair_moves = 1;
  const auto proposal = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_EQ(proposal.repairs.size(), 1u);
  EXPECT_GT(proposal.repairs.front().component, 1u);
  EXPECT_LT(proposal.repairs.front().component, 6u);
  // The final capacity check has no route weights. It should still
  // preserve the same critical branch when choosing a cell to move.
  opt.repair_timing = &f.timing;
  auto check = legroute_plan(f.tech, f.fp, {}, opt);
  ASSERT_EQ(check.repairs.size(), 1u);
  EXPECT_EQ(check.repairs.front().component, proposal.repairs.front().component);
}

TEST(LegroutePlan, AChainLeavesAFullGcellOnce) {
  // A chain of inverters on one place, and more pins in its gcell than there is room for.
  Fixture f(64, 8);
  std::vector<size_t> cells;
  for (int i = 0; i < 24; ++i) {
    cells.push_back(f.cell("inv", 800, 500));
  }
  for (size_t i = 0; i + 1 < cells.size(); ++i) {
    f.net({
        {    cells[i], "Y"},
        {cells[i + 1], "A"}
    });
  }
  Legroute_options opt;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  opt.repair_moves = 100;
  const auto proposal = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_GT(proposal.repairs.size(), 1u);
  ASSERT_LT(proposal.repairs.size(), cells.size());
  for (const auto& m : proposal.repairs) {
    auto& pos = f.fp.components.at(m.component).place;
    pos.x = m.x;
    pos.y = m.y;
  }
  std::set<std::pair<int64_t, int64_t>> passed;
  std::pair<int64_t, int64_t> here{-1, -1};
  for (const auto c : std::span(cells).subspan(1, cells.size() - 2)) {  // its ends have no net on one side and trade no places
    const auto& pos = f.fp.components[c].place;
    if (const std::pair<int64_t, int64_t> at{pos.x, pos.y}; at != here) {
      EXPECT_TRUE(passed.insert(at).second) << f.fp.components[c].name.str();  // no stage comes back
      here = at;
    }
  }
}

TEST(LegroutePlan, LocalRepairUsesGcellsWithAFewSitesTakenByFixedCells) {
  // Every gcell (8 sites x 2 rows) holds a fixed two-site cell. No gcell is wholly free, and
  // the repair still finds destinations, placing each cell at the centre of the gcell
  Fixture f(64, 8);
  for (int c = 0; c < 8; ++c) {
    for (int r = 0; r < 4; ++r) {
      f.cell("inv", c * 400, r * 500);
      f.fp.components.back().place.status = ph::Status::FIXED;
    }
  }
  std::vector<size_t> cells;
  for (int i = 0; i < 8; ++i) {
    cells.push_back(f.cell("inv", 800, 500));
  }
  for (size_t i = 0; i < cells.size(); ++i) {
    f.net({
        {                     cells[i], "Y"},
        {cells[(i + 1) % cells.size()], "A"}
    });
  }
  Legroute_options opt;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  opt.repair_moves = 100;
  const auto before = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_GT(before.pin_full_gcells, 0u);
  ASSERT_FALSE(before.repairs.empty());
  for (const auto& m : before.repairs) {
    EXPECT_EQ((m.x - before.repairs.front().x) % before.tile_width_dbu, 0);  // every cell at a gcell's centre
    auto& pos = f.fp.components.at(m.component).place;
    pos.x = m.x;
    pos.y = m.y;
  }
  const auto after = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(after.pin_full_gcells, 0u);
  EXPECT_EQ(after.density_full_gcells, 0u);
}

TEST(LegroutePlan, CountsOnlyExcessLengthBetweenTerminalsAndForks) {
  gcell::Hints plan;
  plan.cols = 5;
  plan.rows = 3;
  plan.tile_w = 1000;
  plan.tile_h = 500;
  plan.site_pitch = 50;
  plan.row_height = 250;
  plan.site_capacity.assign(15, 40);
  plan.placement_load.resize(15);
  plan.util_h.assign(15, 0);
  plan.util_v.assign(15, 0);
  auto& fork = plan.nets["fork"];
  fork.gcells = {0, 1, 6, 7, 8, 12};
  fork.edges = {1, 0, 6, 1, 6, 7, 7, 8, 12, 7};
  fork.access_tiles = {0, 8, 12};
  fork.no_pattern = true;  // a maze route can still use minimum length
  auto map = spread_map(plan);
  EXPECT_EQ(map.routes.crossing, 1u);
  EXPECT_EQ(map.routes.detoured, 0u);
  EXPECT_EQ(map.routes.extra_dbu, 0);
  auto& dogleg = plan.nets["dogleg"];
  dogleg.gcells = {0, 1, 2, 3, 6, 7};
  dogleg.edges = {1, 6, 0, 1, 2, 7, 6, 7, 2, 3};
  dogleg.access_tiles = {0, 3};
  map = spread_map(plan);
  EXPECT_EQ(map.routes.crossing, 2u);
  EXPECT_EQ(map.routes.detoured, 1u);
  EXPECT_EQ(map.routes.extra_dbu, 1000);
  EXPECT_EQ(map.routes.wire_dbu, 8000);
  EXPECT_DOUBLE_EQ(map.tiles[6].detour_share(), .5);
  EXPECT_DOUBLE_EQ(map.tiles[2].detour_share(), 1);
  EXPECT_DOUBLE_EQ(map.tiles[0].detour_share(), 0);
  EXPECT_DOUBLE_EQ(map.tiles[3].detour_share(), 0);
  EXPECT_DOUBLE_EQ(map.tiles[12].detour_share(), 0);
  dogleg.access_tiles.push_back(6);
  EXPECT_EQ(spread_map(plan).routes.detoured, 0u);
  // The new bend skips the horizontal crossing at 2. A vertical
  // bottleneck at the same location does not explain this detour.
  dogleg.gcells = {0, 1, 3, 4, 6, 7, 8};
  dogleg.edges = {0, 1, 1, 6, 6, 7, 7, 8, 8, 3, 3, 4};
  dogleg.access_tiles = {0, 4};
  plan.util_v[2] = 1;
  EXPECT_EQ(spread_map(plan, .05).tiles[2].bypassed, 0u);
  plan.util_h[2] = 1;
  map = spread_map(plan, .05);
  EXPECT_EQ(map.tiles[2].bypassed, 1u);
  EXPECT_DOUBLE_EQ(map.tiles[2].detour_share(), 0);
  EXPECT_DOUBLE_EQ(map.tiles[2].affected_share(), 1);
  EXPECT_EQ(map.tiles[0].bypassed, 0u);
  EXPECT_NEAR(map.tiles[2].track_excess, .05 / 6., 1e-9);
  EXPECT_EQ(map.routes.detoured, 1u);
}

TEST(LegroutePlan, NearbyColorsCanAbsorbAPinButAnUnchangedDetourEarnsNoCredit) {
  Fixture f(100, 2);
  const auto a = f.cell("inv", 2450, 0);
  const auto b = f.cell("inv", 4600, 0);
  // Keep the critical path outside the detour so a is free to move.
  f.net(
      {
          {f.cell("inv",    0, 250), "Y"},
          {f.cell("inv", 4600, 250), "A"}
  },
      -1);
  f.net({
      {a, "Y"},
      {b, "A"}
  });
  gcell::Hints plan;
  plan.cols = 5;
  plan.rows = 1;
  plan.tile_w = 1000;
  plan.tile_h = 500;
  plan.site_pitch = 50;
  plan.row_height = 250;
  plan.site_capacity.assign(5, 40);
  plan.util_h.assign(5, 0);
  plan.util_v.assign(5, 0);
  plan.placement_load.assign(5, {.sites = 24, .pins_left = 20});
  auto map = spread_map(plan);
  ASSERT_DOUBLE_EQ(map.tiles[2].pressure(), .6);
  map.tiles[2].branches = 20;
  map.tiles[2].detours = 1;
  EXPECT_GT(map.tiles[2].pressure(), 1);
  Legroute_options opt;
  opt.headroom = .05;
  opt.repair_moves = 1;
  opt.repair_reach = 1;
  const auto measure = [&] { return legroute_spread(f.tech, f.fp, f.timing, opt, plan, map); };
  const auto tied = measure();
  ASSERT_EQ(tied.moves.size(), 1u);
  EXPECT_EQ(tied.moves[0].x, 1900);
  EXPECT_EQ(tied.shortfall, 0);
  map.tiles[3].color_sites = -2;
  const auto right = measure();
  ASSERT_EQ(right.moves.size(), 1u);
  EXPECT_EQ(right.moves[0].x, 3000);
  plan.placement_load[3].sites = 40;
  const auto full = measure();
  ASSERT_EQ(full.moves.size(), 1u);
  EXPECT_EQ(full.moves[0].x, 1900);
  // Without detours or a site shortage, a single busy edge has
  // insufficient weight to request a pin. A band of full edges does.
  plan.placement_load[3].sites = 24;
  plan.placement_load[2].pins_left = 10;
  plan.util_h[2] = 1;
  map = spread_map(plan, opt.headroom);
  map.tiles[2].branches = 20;
  EXPECT_TRUE(measure().moves.empty());
  plan.util_h[1] = plan.util_h[3] = 1;
  map = spread_map(plan, opt.headroom);
  map.tiles[2].branches = 20;
  EXPECT_EQ(measure().moves.size(), 1u);
}

TEST(LegroutePlan, SpreadsFromBusyWindowsUsingCurrentCriticalityAndSeeds) {
  Fixture f(160, 2);
  const auto a = f.cell("inv", 2000, 0);
  const auto b = f.cell("inv", 2150, 0);
  const auto fixed = f.cell("inv", 2300, 0);
  f.fp.components[fixed].place.status = ph::Status::FIXED;
  const auto sink = f.cell("inv", 6100, 250);
  const auto other = f.cell("inv", 6300, 250);
  f.net(
      {
          {   a, "Y"},
          {sink, "A"}
  },
      -1);
  f.net({
      {    b, "Y"},
      {other, "A"}
  });
  gcell::Hints plan;
  plan.cols = 8;
  plan.rows = 1;
  plan.tile_w = 1000;
  plan.tile_h = 500;
  plan.site_pitch = 50;
  plan.row_height = 250;
  plan.site_capacity.assign(8, 40);
  plan.util_h.assign(8, 0);
  plan.util_v.assign(8, 0);
  plan.placement_load.assign(8, {.sites = 2, .pins_left = 20});
  for (size_t i = 0; i < 3; ++i) {
    plan.placement_load[i].sites = 39;
  }
  Legroute_options opt;
  opt.repair_moves = 10;
  opt.repair_reach = 2;
  opt.headroom = .05;
  const auto measure = [&] { return legroute_spread(f.tech, f.fp, f.timing, opt, plan, spread_map(plan)); };
  // Equal site demand can fit on easy crossings. Full tracks at the edge
  // leave too little margin in the corner's three-tile window.
  EXPECT_EQ(measure().tight_tiles, 0u);
  std::fill_n(plan.util_h.begin(), 3, 1);
  const auto corner = measure();
  EXPECT_EQ(corner.tight_tiles, 1u);
  EXPECT_NEAR(corner.shortfall, 1. / 3., 1e-9);
  ASSERT_EQ(corner.moves.size(), 1u);
  EXPECT_EQ(corner.moves.front().component, b);
  EXPECT_EQ(corner.moves.front().x, 3000);
  EXPECT_EQ(f.fp.components[b].place.x, 2150);
  // A revised timing order protects the other endpoint, even on the same map.
  for (const auto& net : f.fp.nets) {
    for (const auto& pin : net.connections) {
      f.timing.pin(ph::connection_label(pin.instance, pin.pin)).slack = net.name == "n0" ? 1 : -1;
    }
  }
  const auto revised = measure();
  ASSERT_EQ(revised.moves.size(), 1u);
  EXPECT_EQ(revised.moves.front().component, a);
  std::fill(plan.util_h.begin(), plan.util_h.end(), 0);
  plan.placement_load[2].pins_left = .5;
  EXPECT_EQ(measure().tight_tiles, 1u);
  // The first three tiles now exactly fill the corner window. Moving
  // a pin from tile two to tile one uses no new sites in that window.
  plan.placement_load[0].sites = 39;
  plan.placement_load[1].sites = 29;
  plan.placement_load[2].sites = 52;
  opt.repair_reach = 1;
  opt.move_allowed = [](size_t, int64_t x, int64_t) { return x < 2000; };
  const auto adjacent = measure();
  ASSERT_EQ(adjacent.moves.size(), 1u);
  EXPECT_EQ(adjacent.moves.front().x, 1900);
  opt.repair_moves = 0;
  EXPECT_TRUE(measure().moves.empty());
  EXPECT_GT(measure().shortfall, 0);
  opt.headroom = 0;
  EXPECT_EQ(measure().tight_tiles, 0u);
}

TEST(LegroutePlan, LocalRepairClearsADensityPocketWithoutFillingAnotherWindow) {
  // 25 x 8 gcells of 8 sites x 2 rows; 80 two-site cells piled in the corner gcell: its 3 x 3 window (the 5 x 5 window
  // clipped by the corner) holds 160 sites of cells over 144 free sites
  Fixture f(200, 16);
  std::vector<size_t> cells;
  for (int i = 0; i < 80; ++i) {
    cells.push_back(f.cell("inv", 100, 0));
  }
  f.net({
      {cells[0], "Y"},
      {cells[1], "A"}
  });
  Legroute_options opt;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  opt.repair_moves = 1000;
  const auto before = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_GT(before.density_full_gcells, 0u);
  const auto& pile = before.full_gcells.front();
  EXPECT_EQ(pile.term, "density");
  EXPECT_DOUBLE_EQ(pile.need, 160);  // sites of the piled cells
  EXPECT_DOUBLE_EQ(pile.need, pile.value * pile.have);
  ASSERT_FALSE(before.repairs.empty());
  EXPECT_EQ(before.repair_left, 0u);
  for (const auto& m : before.repairs) {
    auto& pos = f.fp.components.at(m.component).place;
    // never farther than repair_reach gcells (8 x 400 DBU across, 8 x 500 up)
    EXPECT_LE(std::abs(m.x - pos.x), 9 * 400);
    EXPECT_LE(std::abs(m.y - pos.y), 9 * 500);
    pos.x = m.x;
    pos.y = m.y;
  }
  const auto after = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(after.density_full_gcells, 0u);
  EXPECT_LE(after.density_peak, 1.0 + 1e-6);
  EXPECT_TRUE(after.repairs.empty());
}

TEST(LegroutePlan, ProposedMovesStayOnTheirSideOfAWall) {
  // A full pocket at the right of a wall. The nearest free gcells are behind the wall, but there is room on this side.
  constexpr int64_t wall = 2000;
  const auto across = [](const auto& moves) { return std::ranges::count_if(moves, [](const auto& m) { return m.x < wall; }); };
  for (const bool pins : {false, true}) {
    SCOPED_TRACE(pins);
    Fixture f(200, 16);
    const size_t cells = pins ? 8 : 80;
    for (size_t i = 0; i < cells; ++i) {
      f.cell("inv", wall, 500);
    }
    for (size_t i = 0; i < (pins ? cells : 1); ++i) {
      f.net({
          {              i, "Y"},
          {(i + 1) % cells, "A"}
      });
    }
    Legroute_options opt;
    opt.tile_rows = 2;
    opt.tile_flops = 1;
    opt.clock_charge = false;
    opt.repair_moves = 1000;
    opt.spread_full_pins = pins;
    const auto open = legroute_plan(f.tech, f.fp, f.timing, opt);
    ASSERT_GT(pins ? open.pin_full_gcells : open.density_full_gcells, 0u);
    EXPECT_GT(across(open.repairs), 0);
    EXPECT_EQ(across(open.pin_moves) > 0, pins);
    opt.move_allowed = [](size_t, int64_t x, int64_t) { return x >= wall; };
    const auto walled = legroute_plan(f.tech, f.fp, f.timing, opt);
    EXPECT_EQ(across(walled.repairs) + across(walled.pin_moves), 0);
    EXPECT_EQ(walled.repair_left, 0u);
    for (const auto& m : walled.repairs) {
      auto& pos = f.fp.components.at(m.component).place;
      pos.x = m.x;
      pos.y = m.y;
    }
    const auto after = legroute_plan(f.tech, f.fp, f.timing, opt);
    EXPECT_EQ(after.pin_full_gcells + after.density_full_gcells, 0u);
  }
}

TEST(LegroutePlan, BuffersLeaveAFullPocketBeforeAnyCellDoes) {
  // The cells of the seven columns of gcells at the right fill them. The driver of eight of these cells is at the left.
  Fixture f(200, 16);
  f.tech.macros["buf"] = f.tech.macros.at("inv");
  std::vector<std::pair<size_t, std::string>> pins{
      {f.cell("inv", 0, 1000), "Y"}
  };
  for (int x = 7200; x < 10000; x += 100) {
    for (int y = 0; y < 4000; y += 250) {
      const auto cell = f.cell("inv", x, y);
      if (y == 2000 && x >= 8000 && pins.size() < 9) {
        pins.emplace_back(cell, "A");
      }
    }
  }
  f.net(pins);
  Legroute_options opt;
  opt.keep_edge_capacity = true;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  EXPECT_EQ(legroute_plan(f.tech, f.fp, f.timing, opt).density_full_gcells, 0u);
  opt.buffer_drive = {"buf", "A", "Y", 4, 1e9};
  opt.buffer_drive.strengths = {
      {"buf", 1., 10., 100., .025, 0., 4}
  };
  auto models = std::make_shared<Legroute_options::Buffer_drive::Pin_models>();
  models->output_ohm[{Name("inv"), Name("Y")}] = 10000;
  models->input_ff[{Name("inv"), Name("A")}] = 10;
  opt.buffer_drive.pins = models;
  auto plan = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(plan.unrouted + plan.overflow_tracks, 0u);
  EXPECT_EQ(plan.buffer_demand.worst_root, 2u);
  ASSERT_GT(plan.density_full_gcells, 0u);
  Legroute_congestion map;
  Legroute_cut_check cut;
  EXPECT_TRUE(legroute_fit_buffers(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, plan, &map, &cut));
  EXPECT_EQ(plan.unrouted + plan.overflow_tracks + plan.density_full_gcells + plan.pin_full_gcells, 0u);
  EXPECT_LE(plan.buffer_demand.worst_root, 4u);
  EXPECT_EQ(map.horizontal.size(), size_t(map.cols) * size_t(map.rows));
  EXPECT_FALSE(legroute_fit_buffers(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, plan)) << "nothing is short of room now";
}

TEST(LegroutePlan, ExtendedRepairLeavesAnOverfullWindowOnlyWhenNecessary) {
  Fixture f(200, 4);
  for (int i = 0; i < 24; ++i) {
    f.cell("inv", 0, 0);
  }
  f.net({
      {0, "Y"},
      {1, "A"}
  });
  Legroute_options opt;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  opt.repair_reach = 1;
  opt.repair_moves = 1000;
  // Each column holds four inverters. A 5-column window containing the source needs 24 slots but has 20.
  const auto local = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_GT(local.density_full_gcells, 0u);
  EXPECT_TRUE(local.repairs.empty());
  opt.extend_repair = true;
  const auto extended = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_FALSE(extended.repairs.empty());
  EXPECT_GE(extended.repairs.front().x, 5 * extended.tile_width_dbu);
  for (const auto& move : extended.repairs) {
    auto& p = f.fp.components[move.component].place;
    p.x = move.x;
    p.y = move.y;
  }
  EXPECT_EQ(legroute_plan(f.tech, f.fp, f.timing, opt).density_full_gcells, 0u);
}

TEST(LegroutePlan, ClassifiesOnlyUnresolvedNetsForRepair) {
  Legroute_plan_report report;
  report.search_limited = 3;
  EXPECT_FALSE(report.only_search_cutoffs());
  report.unrouted = 1;
  report.failures.resize(1);
  report.failures.front().search_limited = true;
  EXPECT_TRUE(report.only_search_cutoffs());
  report.failures.front().topology_disconnected = true;
  EXPECT_FALSE(report.only_search_cutoffs());
}

TEST(LegroutePlan, TreeReportKeepsEveryPinOfASingleTileNet) {
  Fixture f(64, 4);
  const auto a = f.cell("inv", 0, 0), b = f.cell("inv", 0, 0), c = f.cell("inv", 2500, 250);
  f.net({
      {a, "Y"},
      {b, "A"}
  });
  f.net({
      {b, "Y"},
      {c, "A"}
  });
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
  Fixture f(64, 4);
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
  opt.clock_charge = false;
  const auto before = f.fp.components;
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_TRUE(plan.pg_missing);
  EXPECT_EQ(plan.signals, 2u);
  EXPECT_EQ(plan.timed_signals, 2u);
  EXPECT_EQ(plan.unrouted, 0u);
  EXPECT_EQ(plan.overflow_tracks, 0u);
  EXPECT_EQ(plan.residual(), 0u);
  EXPECT_EQ(plan.hot_tiles, 0u);
  EXPECT_TRUE(std::ranges::all_of(plan.component_hot_distance, [](unsigned distance) { return distance == std::numeric_limits<unsigned>::max(); }));
  for (size_t i = 0; i < before.size(); ++i) {
    EXPECT_EQ(f.fp.components[i].place.x, before[i].place.x);
    EXPECT_EQ(f.fp.components[i].place.y, before[i].place.y);
    EXPECT_DOUBLE_EQ(plan.component_pressure[i], 1);
  }
}

TEST(LegroutePlan, CongestionPressuresMovableCellsWithoutInflatingFixedCells) {
  Fixture f(200, 16);
  const auto fixed = f.cell("inv", 1400, 750);
  f.fp.components[fixed].place.status = ph::Status::FIXED;
  const auto resident = f.cell("inv", 100, 0);  // no signal endpoint: transit pressure still identifies this cell
  const auto distant = f.cell("inv", 9000, 3500);
  for (int i = 0; i < 12; ++i) {
    const auto a = f.cell("inv", 100, 0), b = f.cell("inv", 2500, 0);
    f.net({
        {a, "Y"},
        {b, "A"}
    });
  }
  Legroute_options opt;
  opt.clock_charge = false;
  opt.pin_charge = 0;  // this fixture counts transit tracks exactly; the pin charge has its own check
  opt.capacity_share = .1;
  opt.global_rounds = 2;
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt);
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

TEST(LegroutePlan, BoundaryProbeSkipsOnlyProvablyOverloadedCuts) {
  for (bool horizontal : {true, false}) {
    Fixture f(64, 8);
    f.cell("dff", 0, 0);
    const auto add_crossing = [&] {
      const auto a = f.cell("inv", 100, 0), b = f.cell("inv", horizontal ? 2500 : 100, horizontal ? 0 : 1500);
      f.net({
          {a, "Y"},
          {b, "A"}
      });
    };
    Legroute_options opt;
    opt.tile_rows = 2;
    opt.clock_charge = false;
    opt.pin_charge = 0;
    Legroute_cut_check bound;
    add_crossing();
    const auto measured = legroute_clean_cut_probe(f.tech, f.fp, opt, {}, nullptr, 0, bound);
    ASSERT_TRUE(measured);
    EXPECT_EQ(bound.minimum_overflow, 0u);
    EXPECT_EQ(measured->residual(), 0u);
    opt.capacity_share = .1;
    for (int i = 0; i < 64; ++i) {
      add_crossing();
    }
    EXPECT_FALSE(legroute_clean_cut_probe(f.tech, f.fp, opt, {}, nullptr, 0, bound));
    EXPECT_GT(bound.minimum_overflow, 0u);
    EXPECT_EQ(bound.cut_vertical, horizontal);
    Legroute_cut_check actual;
    const auto plan = legroute_plan(f.tech, f.fp, {}, opt, {}, nullptr, 0, nullptr, nullptr, nullptr, &actual);
    EXPECT_GT(plan.overflow_tracks + plan.unrouted, 0u);
    EXPECT_EQ(actual.minimum_overflow, bound.minimum_overflow);
    EXPECT_EQ(actual.cut_tracks, bound.cut_tracks);
  }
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
  opt.clock_charge = false;
  opt.capacity_share = .1;
  opt.global_rounds = 0;  // one pass: a full edge is closed, so nothing overflows and nets are left unrouted
  const auto closed = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(closed.overflow_tracks, 0u);
  EXPECT_GT(closed.unrouted, 0u);
  EXPECT_EQ(closed.residual(),
            closed.unrouted + closed.hard_pin_excess);  // this many nets on one tile also pass its hard-pin limit
  opt.global_rounds = 2;
  opt.global_margin = 0;  // the nets cannot leave their row: the negotiation ends with horizontal overflow
  Legroute_congestion map;
  Legroute_cut_check cut;
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 100000, &map, nullptr, nullptr, &cut);
  EXPECT_EQ(cut.cut_nets, 12u);
  EXPECT_TRUE(cut.cut_vertical);
  EXPECT_DOUBLE_EQ(cut.span_ratio_v, 0.);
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
  const auto full = std::ranges::find(plan.full_gcells, "route_h", &Legroute_plan_report::Gcell_over::term);
  ASSERT_NE(full, plan.full_gcells.end());
  EXPECT_GT(full->have, 0);
  EXPECT_DOUBLE_EQ(full->need, full->value * full->have);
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

TEST(LegroutePlan, TheReportNamesTheFullestGcellsOfEveryLimit) {
  Legroute_plan_report plan;
  for (int i = 0; i < 100; ++i) {  // the worst come first
    plan.full_gcells.push_back({i < 90 ? "route_h" : "density", i, 0, 0, 0, 3 - .01 * i});
  }
  rapidjson::Document json;
  json.Parse(legroute_plan_json(plan).c_str());
  ASSERT_FALSE(json.HasParseError());
  const auto& full = json["real_capacity"].HasMember("full_gcells") ? json["real_capacity"]["full_gcells"] : json["full_gcells"];
  ASSERT_EQ(full.Size(), 26u);
  EXPECT_EQ(full[0]["col"].GetInt(), 0);
  EXPECT_EQ(full[15]["col"].GetInt(), 15);
  EXPECT_STREQ(full[16]["term"].GetString(), "density");
  EXPECT_EQ(full[16]["col"].GetInt(), 90);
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
      "M4", {0, 1065, 3200, 1085}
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
  auto supply = std::make_shared<ph::Floorplan>();
  supply->dbu = f.fp.dbu;
  ph::Route_path stripe;
  stripe.layer = "M4";
  stripe.width = 20;
  stripe.steps = {
      ph::Route_point{   0, 1075},
      ph::Route_point{3200, 1075}
  };
  vdd.wires.push_back({"FIXED", {stripe}});
  supply->special_nets.push_back(std::move(vdd));
  Legroute_power generated;
  generated.generated_grid = std::move(supply);
  Legroute_congestion streamed;
  const auto replay = legroute_plan(f.tech, f.fp, f.timing, opt, generated, nullptr, 100000, &streamed);
  EXPECT_FALSE(replay.pg_missing);
  EXPECT_EQ(with_power.limit_h, streamed.limit_h);
  EXPECT_EQ(with_power.limit_v, streamed.limit_v);
}

TEST(LegroutePlan, PatternSeedsReportTheirWork) {
  Fixture f(64, 4);
  const auto a = f.cell("dff", 100, 0), b = f.cell("dff", 2500, 500);
  f.net({
      {a, "Q"},
      {b, "D"}
  });
  Legroute_options opt;
  opt.clock_charge = false;
  const auto maze = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(maze.pattern_attempts, 0u);
  EXPECT_GT(maze.search_pops, 0u);
  opt.global_pattern = true;
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, opt);
  EXPECT_EQ(plan.residual(), 0u);
  EXPECT_EQ(plan.pattern_attempts, 1u);
  EXPECT_EQ(plan.pattern_completed, 1u);
  EXPECT_EQ(plan.pattern_fallbacks, 0u);
  EXPECT_GT(plan.pattern_work, 0u);
  EXPECT_EQ(plan.search_pops, 0u);
}

TEST(LegroutePlan, ReportsTopologyDisconnectionSeparatelyFromBudgetExhaustion) {
  Fixture f(100, 8);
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
  options.clock_charge = false;
  options.capacity_share = .001;  // Every shared edge rounds down to zero capacity.
  options.global_rounds = 4;
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, options, {}, nullptr, 1);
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
  std::string line;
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
  Fixture f(100, 8);
  const auto ff = f.cell("dff", 4500, 1000);
  const auto a = f.cell("inv", 0, 0), nearby = f.cell("inv", 100, 0), far = f.cell("inv", 3000, 0);
  f.net(
      {
          {  a, "Y"},
          {far, "A"}
  },
      1, "POWER");
  f.net(
      {
          { a,   "Y"},
          {ff, "CLK"}
  },
      1, "CLOCK");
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
  options.clock_charge = false;
  options.global_rounds = 0;
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, options, {}, nullptr, 1);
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
  std::ifstream file(path);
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
  f.tech.vias.erase("via3");
  EXPECT_THROW(legroute_plan(f.tech, f.fp, f.timing, options), std::invalid_argument);
  auto no_rows = f.fp;
  no_rows.rows.clear();
  EXPECT_THROW(legroute_plan(f.tech, no_rows, f.timing, options), std::invalid_argument);
}

TEST(LegroutePlan, LocalSoftKeepsGcellTermsOutOfTheResidual) {
  // a dense clump over the cell density limit: counted with local_soft=false, reported but out of the residual with
  // local_soft (the default since 2026-12-02 is keep_hard_pins: soft, with the hard pins still counted)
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
  opt.clock_charge = false;
  EXPECT_TRUE(opt.local_soft && opt.local_soft_keep_hard);
  opt.cell_density_limit = 0.05;
  opt.local_soft = false;
  opt.local_soft_keep_hard = false;
  const auto hard = legroute_plan(f.tech, f.fp, f.timing, opt);
  opt.local_soft = true;
  const auto soft = legroute_plan(f.tech, f.fp, f.timing, opt);
  ASSERT_GT(hard.density_gcells, 0u);
  EXPECT_EQ(soft.density_gcells, hard.density_gcells);
  EXPECT_EQ(hard.residual(), hard.routing_residual() + hard.local_residual());
  EXPECT_EQ(soft.residual(), soft.routing_residual());
  EXPECT_LT(soft.residual(), hard.residual());
}
}  // namespace livehd::placement

namespace livehd::placement {
TEST(LegroutePlan, RealShareAndProfileShareFollowTheOrfsLayerAdjustment) {
  // The capacity check and share_from_profile both use the share left by the platform's routing layer adjustment.
  const auto& staggered = physical::fixture::profile("staggered");
  const auto& sky = physical::fixture::profile("wide");
  Legroute_options o;
  o.capacity_share = .75;
  EXPECT_DOUBLE_EQ(legroute_real_share(o, &staggered), .75);
  EXPECT_DOUBLE_EQ(legroute_real_share(o, &sky), .8);
  EXPECT_DOUBLE_EQ(legroute_real_share(o, nullptr), .75);
  o.real_share = .9;
  EXPECT_DOUBLE_EQ(legroute_real_share(o, &sky), .9);
  EXPECT_DOUBLE_EQ(resolved_legroute_options(o, &sky).capacity_share, .75);  // off: unchanged
  o.share_from_profile = true;
  EXPECT_DOUBLE_EQ(resolved_legroute_options(o, &sky).capacity_share, .8);
  EXPECT_DOUBLE_EQ(resolved_legroute_options(o, &staggered).capacity_share, .75);
  EXPECT_DOUBLE_EQ(resolved_legroute_options(o, nullptr).capacity_share, .75);
  const auto verdict = real_capacity_options(o);  // real_share .9 explicit: the verdict routes at it
  EXPECT_TRUE(verdict.pg_partial_tracks);
  EXPECT_FALSE(verdict.share_from_profile);
  EXPECT_DOUBLE_EQ(verdict.capacity_share, .9);
  EXPECT_EQ(verdict.global_rip_window, 1u);
  o.real_share = 0;
  EXPECT_DOUBLE_EQ(resolved_legroute_options(real_capacity_options(o), &sky).capacity_share, .8);
  o.real_share = 1.5;
  EXPECT_THROW(validate_legroute_options(o), std::invalid_argument);
}

TEST(LegroutePlan, PartialPowerTracksFromTheProfileOnSky130Only) {
  // An explicit setting overrides the technology profile's partial-track policy.
  const auto& staggered = physical::fixture::profile("staggered");
  const auto& sky = physical::fixture::profile("wide");
  Legroute_options o;
  EXPECT_FALSE(resolved_legroute_options(o, &sky).pg_partial_tracks);  // not asked: unchanged
  o.pg_partial_from_profile = true;
  EXPECT_TRUE(resolved_legroute_options(o, &sky).pg_partial_tracks);
  EXPECT_FALSE(resolved_legroute_options(o, &staggered).pg_partial_tracks);
  EXPECT_FALSE(resolved_legroute_options(o, nullptr).pg_partial_tracks);
  o.pg_partial_tracks = true;
  EXPECT_TRUE(resolved_legroute_options(o, &staggered).pg_partial_tracks);
}
}  // namespace livehd::placement
