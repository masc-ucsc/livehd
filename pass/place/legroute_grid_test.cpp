// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <map>
#include <numeric>

#include "gtest/gtest.h"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/tests/policy.hpp"
#include "legroute_test_frame.hpp"

namespace livehd::placement {
using Fixture = Legroute_test_frame;

TEST(LegrouteGrid, WorkerClosesNeighborTracksButRetainsWireAccessAcrossRowCuts) {
  Fixture f;
  // Two notches without cell sites. Only one is owned by a neighbor.
  for (int i = 0; i < 4; ++i) {
    f.fp.rows[i].x = 2000;
    f.fp.rows[i].count -= 40;
  }
  f.fp.blockages.push_back({false, {}, {{8000, 0, 10000, 1000}}});
  Legroute_options opt;
  opt.tile_rows = 1;
  opt.retained_tile_width = 500;
  opt.exclusions_block_routing = true;
  const auto g = lr::build_grid(lr::build_design(f.tech, f.fp, f.timing, opt), {});
  const auto gap = g.tile_of(1200, 500), cut = g.tile_of(8800, 500);
  EXPECT_EQ(g.placeable_sites[gap], 0);
  EXPECT_EQ(g.placeable_sites[cut], 0);
  ASSERT_FALSE(g.cap.empty());
  for (const auto& layer : g.cap) {
    EXPECT_GT(layer[gap], 0);
    EXPECT_EQ(layer[cut], 0);
  }
}

TEST(LegrouteGrid, WorkerCutAllowsPinEscapeOnlyOnTheOpenSide) {
  Fixture f;
  f.fp.blockages.push_back({
      false, {},
       {{2200, 400, 3750, 1100}, {5350, 0, 5650, 1200}}
  });
  Legroute_options opt;
  opt.tile_rows = 1;
  opt.retained_tile_width = 500;
  opt.exclusions_block_routing = true;
  const auto g = lr::build_grid(lr::build_design(f.tech, f.fp, f.timing, opt), {});
  for (size_t i = 0; i < g.layers.size(); ++i) {
    const auto cap = [&](int x, int y) { return g.cap[i][g.tile_of(x, y)]; };
    EXPECT_EQ(cap(2700, 600), 0);
    if (g.layers[i].horizontal) {
      EXPECT_GT(cap(2100, 600), 0);
      EXPECT_GT(cap(3800, 600), 0);
      // A narrow obstacle spanning exactly two partial tiles still
      // interrupts the track between the two free ends.
      EXPECT_EQ(std::min(cap(5250, 600), cap(5750, 600)), 0);
    } else {
      EXPECT_GT(cap(2700, 350), 0);
      EXPECT_GT(cap(2700, 1150), 0);
    }
  }
}

TEST(LegrouteGrid, BufferCentersAvoidPartialMacroTiles) {
  Fixture f;
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 1;
  ram.height = 2;
  const auto id = f.cell("ram", 3000, 1000);
  f.fp.components[id].place.status = ph::Status::FIXED;
  Legroute_options opt;
  opt.tile_rows = 1;
  opt.retained_tile_width = 500;
  opt.buffer_drive.fanout = 4;
  opt.macro_halos["c0"] = {300, 0, 100, 0};
  const auto g = lr::build_grid(lr::build_design(f.tech, f.fp, f.timing, opt), {});
  const int left = g.tile_of(2750, 1100), right = g.tile_of(4250, 1100);
  ASSERT_GT(g.placeable_sites[left], 0);
  EXPECT_FALSE(g.buffer_site(left));
  EXPECT_TRUE(g.buffer_site(right));
  EXPECT_FALSE(g.buffer_site(g.tile_of(3250, 1100)));
  EXPECT_TRUE(g.dr_placeable_sites.empty());
  // The center is clear by 150 DBU, but a 400 DBU buffer straddles the reserve.
  f.tech.macros["wide"] = f.tech.macros.at("dff");
  f.tech.macros["wide"].width = .4;
  opt.buffer_drive.master = "wide";
  const auto wide = lr::build_grid(lr::build_design(f.tech, f.fp, f.timing, opt), {});
  EXPECT_FALSE(wide.buffer_site(right));
  EXPECT_TRUE(wide.buffer_site(wide.tile_of(4750, 1100)));
}

TEST(LegrouteGrid, RepeatersGetTheMacroMargins) {
  Fixture f;
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 1;
  ram.height = 2;
  const auto id = f.cell("ram", 3000, 1000);
  f.fp.components[id].place.status = ph::Status::FIXED;
  Legroute_options opt;
  opt.tile_rows = 1;
  opt.retained_tile_width = 500;
  opt.buffer_drive.fanout = 4;
  opt.macro_halos["c0"] = {1000, 0, 500, 250};
  const auto build = [&] { return lr::build_grid(lr::build_design(f.tech, f.fp, f.timing, opt), {}); };
  const auto shut = build();
  opt.margin_repeaters = true;
  const auto open = build();
  EXPECT_TRUE(shut.repeater_sites.empty());
  EXPECT_EQ(open.placeable_sites, shut.placeable_sites);
  ASSERT_EQ(open.repeater_sites.size(), open.size());
  for (const auto& [x, y, sites, before, after] : {
           std::tuple{2250, 1100, 10, false,  true},
           std::tuple{2750, 1100, 10, false,  true},
           std::tuple{3250, 1100,  0, false, false},
           std::tuple{4250, 1100, 10, false,  true},
           std::tuple{3250, 3100, 10, false,  true},
           std::tuple{4750, 1100, 10,  true,  true},
           std::tuple{3250,  900, 10,  true,  true}
  }) {
    SCOPED_TRACE(std::to_string(x) + "," + std::to_string(y));
    const int t = open.tile_of(x, y);
    EXPECT_EQ(open.repeater_sites[t], sites);
    EXPECT_EQ(shut.buffer_site(t), before);
    EXPECT_EQ(open.buffer_site(t), after);
  }
}

// A plan that needs the margins counts them as any other room, right up to the macro.
TEST(LegrouteGrid, OpenMarginsAreRoomForEveryCell) {
  Fixture f;
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 1;
  ram.height = 2;
  const auto id = f.cell("ram", 3000, 1000);
  f.fp.components[id].place.status = ph::Status::FIXED;
  Legroute_options opt;
  opt.tile_rows = 1;
  opt.retained_tile_width = 500;
  opt.buffer_drive.fanout = 4;
  const auto build = [&] { return lr::build_grid(lr::build_design(f.tech, f.fp, f.timing, opt), {}); };
  opt.macro_halos["c0"] = {0, 0, 0, 0};
  const auto bare = build();
  opt.macro_halos["c0"] = {1000, 0, 500, 250};
  const auto shut = build();
  opt.open_margins = true;
  const auto open = build();
  EXPECT_TRUE(shut.closed_margins);
  EXPECT_FALSE(open.closed_margins);
  EXPECT_NE(open.placeable_sites, shut.placeable_sites);
  EXPECT_EQ(open.placeable_sites, bare.placeable_sites);
  EXPECT_TRUE(open.repeater_sites.empty());
  EXPECT_TRUE(open.dr_placeable_sites.empty());
  const int beside = open.tile_of(2750, 1100), on = open.tile_of(3250, 1100);
  EXPECT_FALSE(shut.buffer_site(beside));
  EXPECT_TRUE(open.buffer_site(beside));
  EXPECT_FALSE(open.buffer_site(on));
}

TEST(LegrouteGrid, MovableWholeRowSpansKeepTheSingleRowFlopReference) {
  for (int rows : {2, 3, 4, 5, 6, 8}) {
    SCOPED_TRACE(rows);
    Fixture f;
    auto& tall = f.tech.macros["tall"] = f.tech.macros.at("dff");
    tall.height = rows * .25;
    tall.width = .6;
    f.cell("dff", 0, 0);
    f.cell("tall", 800, 0);
    f.cell("tall", 1600, 0);
    f.fp.components.back().place.status = ph::Status::FIXED;
    Legroute_options opt;
    opt.tile_rows = 3;
    const auto d = lr::build_design(f.tech, f.fp, f.timing, opt);
    EXPECT_EQ(d.movable, (std::vector<int>{0, 1}));
    EXPECT_EQ(d.flop_w, 400);
    EXPECT_EQ(d.widest, 600);
    const auto g = lr::build_grid(d, {});
    EXPECT_EQ(g.tile_w, 800);
    EXPECT_EQ(g.tile_h, 750);
    for (int r = 0; r < 3; ++r) {
      EXPECT_EQ(g.placeable_sites[g.tile(1, r)], 48);
      EXPECT_EQ(g.placeable_sites[g.tile(2, r)], 48 - 12 * std::clamp(rows - 3 * r, 0, 3));
    }
  }
}

TEST(LegrouteGrid, RejectsFractionalRowSpans) {
  Fixture f;
  f.tech.macros.at("inv").height = .625;
  f.cell("inv", 0, 0);
  EXPECT_THROW(lr::build_design(f.tech, f.fp, f.timing, {}), std::invalid_argument);
}

TEST(LegrouteGrid, AnchoredLogicSizesColumnsWhenNoSingleRowFlopRemains) {
  Fixture f;
  f.tech.macros.at("dff").height = 1.0;
  f.tech.macros.at("nand").height = .5;
  const auto ff = f.cell("dff", 0, 0);
  const auto gate = f.cell("nand", 400, 0);
  f.fp.components.at(ff).place.status = ph::Status::FIXED;
  f.fp.components.at(gate).place.status = ph::Status::FIXED;
  f.net({
      {gate, "Y"},
      {  ff, "D"}
  });
  Legroute_options options;
  const auto d = lr::build_design(f.tech, f.fp, f.timing, options);
  EXPECT_TRUE(d.movable.empty());
  EXPECT_EQ(d.flop_w, 400);
  EXPECT_EQ(d.widest, 400);
}

TEST(LegrouteGrid, LefGeometrySetsCapacityWithAnyProfile) {
  Fixture f;
  f.cell("dff", 0, 0);
  const auto reference = legroute_plan(f.tech, f.fp, f.timing, {});
  auto profile = physical::fixture::profile("vertical");
  for (bool has_route_policy : {false, true}) {
    profile.route = {};
    if (has_route_policy) {
      profile.route.access = {"pin", "escape", "via"};
      profile.route.signal_layers = {"escape", "upper"};
    }
    ASSERT_EQ(profile.provides(physical::Tech_policy::route), has_route_policy);
    const auto actual = legroute_plan(f.tech, f.fp, f.timing, {}, {}, &profile);
    ASSERT_EQ(actual.layers.size(), reference.layers.size());
    for (size_t i = 0; i < actual.layers.size(); ++i) {
      EXPECT_EQ(actual.layers[i].name, reference.layers[i].name);
      EXPECT_EQ(actual.layers[i].capacity_tracks, reference.layers[i].capacity_tracks);
    }
  }
}

TEST(LegrouteGrid, SignalPinShapesAndConnectedViasSelectTheEscapeMetal) {
  Fixture f;
  f.cell("dff", 0, 0);
  for (auto& [name, macro] : f.tech.macros) {
    for (auto& [pin_name, pin] : macro.pins) {
      pin.shapes.front().layer = "M2";
    }
    macro.pins["supply"] = {"INOUT", "POWER", {{"M1", {0, 0, .1, .1}}}};
  }
  auto d = lr::build_design(f.tech, f.fp, f.timing, {});
  d.opt.route_escape = true;
  const auto grid = lr::build_grid(d, {});
  EXPECT_EQ(grid.escape_layer, "M3");
  ASSERT_EQ(grid.layers.size(), 4u);
  EXPECT_EQ(grid.layers.front().name, "M3");
  // No eligible tracks on M3. The direct M2-M5 via still reaches two crossing metals.
  for (auto& t : f.fp.tracks) {
    if (t.layer == "M3") {
      t.axis = "Y";
    }
  }
  f.tech.vias["bridge"] = f.tech.vias.at("via2");
  f.tech.vias.at("bridge").shapes.back().layer = "M5";
  const auto bridged = lr::build_grid(d, {});
  EXPECT_EQ(bridged.escape_layer, "M5");
  ASSERT_EQ(bridged.layers.size(), 2u);
  EXPECT_EQ(bridged.layers.back().name, "M6");
  f.tech.vias.erase("bridge");
  EXPECT_THROW((void)lr::build_grid(d, {}), std::invalid_argument);
}

TEST(LegrouteGrid, LefPitchEstimatesCapacityBeforeDefTracksExist) {
  Fixture f;
  f.cell("dff", 0, 0);
  auto d = lr::build_design(f.tech, f.fp, f.timing, {});
  d.opt.route_layers = "M4:M5";
  const auto tracked = lr::build_grid(d, {});
  ASSERT_EQ(tracked.layers.size(), 2u);
  EXPECT_EQ(tracked.layers.front().name, "M4");
  EXPECT_EQ(tracked.layers.back().name, "M5");
  f.fp.tracks.clear();
  const auto estimated = lr::build_grid(d, {});
  EXPECT_EQ(estimated.cap, tracked.cap);
  f.tech.layers.at("M5").pitch_x *= 2;
  const auto sparse = lr::build_grid(d, {});
  const auto tile = sparse.tile(2, 1);
  EXPECT_EQ(estimated.cap[1][tile], 2 * sparse.cap[1][tile]);
  f.fp.tracks.push_back({"Y", "M2", 25, 64, 50});
  EXPECT_THROW((void)lr::build_grid(d, {}), std::invalid_argument);
}

TEST(LegrouteGrid, TwoLayerStackRoutesOnBothLayers) {
  // A two-layer technology has no layer to spare for pin escape: both layers route, one per direction.
  for (size_t keep : {2u, 1u}) {
    SCOPED_TRACE(keep);
    Fixture f;
    f.cell("dff", 0, 0);
    f.tech.routing_layers.resize(keep);
    std::erase_if(f.fp.tracks, [&](const auto& t) { return t.layer != "M1" && t.layer != "M2"; });
    for (const auto* name : {"M3", "M4", "M5", "M6"}) {
      f.tech.layers.erase(name);
    }
    const auto d = lr::build_design(f.tech, f.fp, f.timing, {});
    if (keep == 1) {
      EXPECT_THROW((void)lr::build_grid(d, {}), std::invalid_argument);
      continue;
    }
    const auto g = lr::build_grid(d, {});
    EXPECT_TRUE(g.escape_layer.empty());
    ASSERT_EQ(g.layers.size(), 2u);
    EXPECT_EQ(g.layers[0].name, "M1");
    EXPECT_FALSE(g.layers[0].horizontal);
    EXPECT_EQ(g.layers[1].name, "M2");
    EXPECT_TRUE(g.layers[1].horizontal);
    const auto [h, v] = lr::transit_capacity(g);
    EXPECT_GT(h[size_t(g.tile(2, 3))], 0);
    EXPECT_GT(v[size_t(g.tile(2, 3))], 0);
    f.tech.vias.at("via1").is_default = false;
    EXPECT_THROW((void)lr::build_grid(d, {}), std::invalid_argument);
    f.tech.vias.clear();
    f.fp.tracks.clear();
    EXPECT_EQ(lr::build_grid(d, {}).cap, g.cap);
  }
}

TEST(LegrouteGrid, RouteEscapeCountsTheEscapeLayerAndEveryInterleavedTrackPattern) {
  // The first reachable metal contributes through-wire tracks when route_escape is set.
  Fixture f;
  f.cell("dff", 0, 0);
  Legroute_options opt;
  opt.tile_rows = 2;  // the grid tests check 2-row tile geometry
  opt.route_escape = true;
  const auto d = lr::build_design(f.tech, f.fp, f.timing, opt);
  const auto g = lr::build_grid(d, {});
  ASSERT_EQ(g.layers.size(), 5u);  // M2..M6
  EXPECT_EQ(g.layers[0].name, "M2");
  EXPECT_TRUE(g.layers[0].horizontal);
  const auto single = g.cap[0];
  // The same M2 tracks written as five patterns with one placement row per step.
  Fixture split;
  split.cell("dff", 0, 0);
  std::erase_if(split.fp.tracks, [](const auto& t) { return t.layer == "M2"; });
  for (int64_t start : {25, 75, 125, 175, 225}) {
    split.fp.tracks.push_back({"Y", "M2", start, 16, 250});
  }
  const auto ds = lr::build_design(split.tech, split.fp, split.timing, opt);
  const auto gs = lr::build_grid(ds, {});
  ASSERT_EQ(gs.layers[0].name, "M2");
  EXPECT_EQ(gs.layers[0].pitch, 50);
  EXPECT_EQ(gs.cap[0], single);
  // without route_escape the escape layer stays out of the stack
  const auto dn = lr::build_design(f.tech, f.fp, f.timing, {});
  EXPECT_EQ(lr::build_grid(dn, {}).layers.front().name, "M3");
}

TEST(LegrouteGrid, TileGridCapacityStripesAndMacros) {
  Fixture f;
  f.cell("dff", 0, 0);
  // a fixed obstacle macro over the right part of rows 4..7, and an M4 power stripe at y = 2075
  auto& block = f.tech.macros["block"];
  block.width = 1.6;
  block.height = 1;
  block.klass = "BLOCK";
  block.obstructions.push_back({
      "M3", {0, 0, 1.6, 1}
  });
  Ann_place p(8000, 1000, 1600, 1000);
  p.status = ph::Status::FIXED;
  f.fp.components.push_back({"blk", "block", p});
  ph::Net vdd{"VDD", {}};
  vdd.use = "POWER";
  ph::Route_path stripe{
      "M4", 20, {},
        {ph::Route_point{0, 2075, {}}, ph::Route_point{10000, 2075, {}}},
        {}
  };
  vdd.wires.push_back({"FIXED", {stripe}});
  f.fp.special_nets.push_back(vdd);
  for (unsigned reserved : {0u, 1u}) {
    SCOPED_TRACE(reserved);
    Legroute_options opt;
    opt.tile_rows = 2;  // this test checks the 2-row tile geometry
    opt.reserved_tracks = reserved;
    const auto d = lr::build_design(f.tech, f.fp, f.timing, opt);
    const auto g = lr::build_grid(d, {});
    EXPECT_EQ(g.tile_w, 800);  // two flops wide
    EXPECT_EQ(g.tile_h, 500);  // two rows
    EXPECT_EQ(g.cols, 13);
    EXPECT_EQ(g.rows, 8);
    EXPECT_EQ(g.escape_layer, "M2");
    ASSERT_EQ(g.layers.size(), 4u);  // M3..M6: the stack above the escape layer
    int m3 = -1, m4 = -1;
    for (int l = 0; l < int(g.layers.size()); ++l) {
      m3 = g.layers[l].name == "M3" ? l : m3;
      m4 = g.layers[l].name == "M4" ? l : m4;
    }
    ASSERT_GE(m3, 0);
    ASSERT_GE(m4, 0);
    EXPECT_FALSE(g.layers[size_t(m3)].horizontal);
    EXPECT_TRUE(g.layers[size_t(m4)].horizontal);
    // a macro tile loses the macro's layers and its row sites
    EXPECT_EQ(g.cap[m3][g.tile(10, 2)], 0);
    EXPECT_EQ(g.placeable_sites[size_t(g.tile(10, 2))], 0);
    EXPECT_EQ(g.placeable_sites[size_t(g.tile(2, 2))], 32);  // 16 sites in each of the two rows
    EXPECT_EQ(g.cap[m3][g.tile(2, 2)], 16 - int(reserved));  // 800 / 50 tracks
    // The stripe takes one of the ten M4 tracks of its tile row (the track after the reserved one).
    EXPECT_EQ(g.cap[m4][g.tile(2, 4)], 10 - int(reserved) - 1);
    EXPECT_EQ(g.cap[m4][g.tile(2, 3)], 10 - int(reserved));
    const auto [h, v] = lr::transit_capacity(g);
    EXPECT_EQ(h[size_t(g.tile(2, 3))], (10 - int(reserved)) + (5 - int(reserved)));  // M4 + M6
    EXPECT_EQ(v[size_t(g.tile(2, 3))], (16 - int(reserved)) + (8 - int(reserved)));  // M3 + M5
  }
}

TEST(LegrouteGrid, PhysicalPowerTracksAreDeduplicatedAgainstEachOtherAndTheReserve) {
  Fixture f(64, 8);
  f.cell("dff", 0, 0);
  auto& ram = f.tech.macros["ram"];  // away from the rails: the escapes of its pin look at the shapes on M4
  ram.klass = "BLOCK";
  ram.width = .4;
  ram.height = .25;
  ram.pins["L"] = {"INPUT", "SIGNAL", {{"M4", {0, .1, .1, .15}}}};
  f.fp.components[f.cell("ram", 2800, 0)].place.status = ph::Status::FIXED;
  ph::Net power;
  power.name = "VDD";
  power.use = "POWER";
  const ph::Route_path rail{
      "M4", 20, {},
        {ph::Route_point{0, 1075, {}}, ph::Route_point{3200, 1075, {}}},
        {}
  };
  power.wires.push_back({
      "FIXED", {rail, rail}
  });
  f.fp.special_nets.push_back(power);
  Legroute_power resources;
  resources.obstacles = {
      {"M4",  {800, 1065, 2400, 1085}}, // same physical track, partial overlapping span
      {"M4",    {0, 1015, 3200, 1035}}, // the first track of the band: the reserved one when a reserve is set
      {"M4", {1240, 1000, 1260, 1500}}  // perpendicular metal remains an obstacle, takes no track
  };
  for (unsigned reserved : {0u, 1u}) {
    SCOPED_TRACE(reserved);
    Legroute_options options;
    options.tile_rows = 2;  // the grid tests check 2-row tile geometry
    options.reserved_tracks = reserved;
    const auto design = lr::build_design(f.tech, f.fp, f.timing, options);
    auto grid = lr::build_grid(design, resources);
    const auto layer = size_t(std::ranges::find(grid.layers, "M4", &lr::Layer::name) - grid.layers.begin());
    ASSERT_LT(layer, grid.layers.size());
    const int tile = grid.tile(1, 2);
    const auto [first, last] = grid.tracks(int(layer), 2);
    EXPECT_EQ(last - first + 1, 10);
    EXPECT_EQ(grid.cap[layer][tile], 8);          // the first track once (reserve or metal) and one different PG track
    ASSERT_EQ(grid.obstacles[layer].size(), 6u);  // no obstacle was discarded; one more is the body of the macro
    EXPECT_TRUE(std::ranges::any_of(grid.obstacles[layer], [](const ph::Rect& r) { return r.xl == 1240 && r.xh == 1260 && r.yl == 1000 && r.yh == 1500; }));
    auto more = resources;
    more.obstacles.push_back({
        "M4", {0, 1115, 3200, 1135}
    });
    grid = lr::build_grid(design, more);
    EXPECT_EQ(grid.cap[layer][tile], 7);  // a genuinely different physical track is still deducted
  }
}

TEST(LegrouteGrid, PartialPowerTracksTakeTracksByTheLengthTheyCover) {
  // pg_partial_tracks (p5g): a power shape a quarter of the gcell long (a via landing) takes no whole track; one across
  // the gcell takes its track either way
  Fixture f(64, 8);
  f.cell("dff", 0, 0);
  for (const bool partial : {false, true}) {
    SCOPED_TRACE(partial);
    Legroute_options options;
    options.tile_rows = 2;
    options.pg_partial_tracks = partial;
    const auto design = lr::build_design(f.tech, f.fp, f.timing, options);
    const auto base = lr::build_grid(design, {});
    const auto layer = size_t(std::ranges::find(base.layers, "M4", &lr::Layer::name) - base.layers.begin());
    ASSERT_LT(layer, base.layers.size());
    const int tile = base.tile(1, 2);
    const auto x0 = double(base.x0 + base.tile_w);
    ASSERT_GT(double(base.tile_w) / 4, 20.0);
    Legroute_power landing;
    landing.obstacles.push_back({
        "M4", {x0 + base.tile_w * .1, 1115, x0 + base.tile_w * .35, 1135}
    });
    EXPECT_EQ(lr::build_grid(design, landing).cap[layer][tile], base.cap[layer][tile] - (partial ? 0 : 1));
    Legroute_power stripe;
    stripe.obstacles.push_back({
        "M4", {0, 1115, 3200, 1135}
    });
    EXPECT_EQ(lr::build_grid(design, stripe).cap[layer][tile], base.cap[layer][tile] - 1);
    // four quarter landings on one track add up to the whole track
    Legroute_power four;
    for (int k = 0; k < 4; ++k) {
      four.obstacles.push_back({
          "M4", {x0 + base.tile_w * .25 * k, 1115, x0 + base.tile_w * .25 * (k + 1), 1135}
      });
    }
    EXPECT_EQ(lr::build_grid(design, four).cap[layer][tile], base.cap[layer][tile] - 1);
  }
}

TEST(LegrouteGrid, PlaceableSitesSubtractFixedObjectsButNotMovableCells) {
  Fixture f(40, 2);
  auto& macro = f.tech.macros["block"];
  macro.klass = "BLOCK";
  macro.width = .5;
  macro.height = .5;
  const auto fixed_macro = f.cell("block", 0, 0);
  f.fp.components[fixed_macro].place.status = ph::Status::FIXED;
  const auto fixed_core = f.cell("inv", 500, 0);
  f.fp.components[fixed_core].place.status = ph::Status::FIXED;
  f.tech.macros["tap"] = f.tech.macros.at("inv");
  f.tech.macros["tap"].klass = "CORE WELLTAP";
  f.tech.macros["tap"].pins.clear();
  const auto tap = f.cell("tap", 1000, 250);
  f.fp.components[tap].place.status = ph::Status::FIXED;
  f.cell("inv", 750, 0);
  f.cell("dff", 1200, 250);
  Legroute_options options;
  options.tile_rows = 2;  // the grid tests check 2-row tile geometry
  const auto d = lr::build_design(f.tech, f.fp, f.timing, options);
  const auto g = lr::build_grid(d, {});
  ASSERT_EQ(g.placeable_sites.size(), g.size());
  // 2 rows x 40 sites, less the macro (10 sites in both rows), the fixed inverter and the tap (2 sites each)
  EXPECT_EQ(std::accumulate(g.placeable_sites.begin(), g.placeable_sites.end(), int64_t{}), 56);
  EXPECT_EQ(d.movable.size(), 2u);
}

TEST(LegrouteGrid, MacroTileSnap) {
  Fixture f;
  f.cell("dff", 0, 0);
  const auto t = legroute_tile(f.tech, f.fp);
  EXPECT_EQ(t.w, 800);
  EXPECT_EQ(t.h, 500);
  EXPECT_EQ(snap_to_tiles(t, 1234, 777, 0, 0), (std::pair<int64_t, int64_t>{1600, 1000}));
  EXPECT_EQ(snap_to_tiles(t, 1234, 777, 100, 100), (std::pair<int64_t, int64_t>{900, 600}));
}

TEST(LegrouteGrid, FixedMacroPinsUseTheirTransformedAccessAndRotatedFootprint) {
  for (const auto orientation : {ph::Orientation::N, ph::Orientation::S, ph::Orientation::FN, ph::Orientation::FS, ph::Orientation::E, ph::Orientation::W,
                                 ph::Orientation::FE, ph::Orientation::FW}) {
    SCOPED_TRACE(int(orientation));
    Fixture f;
    f.cell("dff", 0, 0);
    auto& macro = f.tech.macros["ram"];
    macro.width = 2;
    macro.height = 1;
    macro.origin_x = .2;
    macro.origin_y = .1;
    macro.klass = "BLOCK";
    macro.blocked_layers = {"M1", "M2", "M3", "M4", "M5", "M6"};
    macro.pins["L"] = {"INPUT", "SIGNAL", {{"M4", {-.2, 0, -.1, .05}}}};
    macro.pins["R"] = {"INPUT", "SIGNAL", {{"M4", {1.7, .5, 1.8, .55}}}};
    macro.pins["I"] = {"INPUT", "SIGNAL", {{"M4", {.6, .3, .7, .35}}}};
    const auto hard = f.cell("ram", 4000, 1500), driver = f.cell("inv", 500, 0);
    f.fp.components[hard].place.status = ph::Status::FIXED;
    f.fp.components[hard].place.orientation = orientation;
    if (ph::swaps_axes(orientation)) {
      std::swap(f.fp.components[hard].place.width, f.fp.components[hard].place.height);
    }
    f.net({
        {driver, "Y"},
        {  hard, "L"}
    });
    f.net({
        {driver, "Y"},
        {  hard, "R"}
    });
    Legroute_options options;
    options.tile_rows = 2;  // the grid tests check 2-row tile geometry
    options.clock_charge = false;
    const auto d = lr::build_design(f.tech, f.fp, f.timing, options);
    const auto g = lr::build_grid(d, {});
    const auto left = lr::physical_pin_access(d, g, d.nets[0].pins[1]);
    const auto right = lr::physical_pin_access(d, g, d.nets[1].pins[1]);
    EXPECT_NE(left.tile, right.tile);  // distinct macro pins must not collapse to its center
    const double width = ph::swaps_axes(orientation) ? 1000 : 2000;
    const double height = ph::swaps_axes(orientation) ? 2000 : 1000;
    const int center = g.tile_of(4000 + width / 2, 1500 + height / 2);
    for (size_t layer = 0; layer < g.layers.size(); ++layer) {
      EXPECT_EQ(g.cap[layer][size_t(center)], 0) << "rotated macro interior acquired routing capacity";
    }
    if (!ph::swaps_axes(orientation)) {
      EXPECT_TRUE(left.x < 4000 || left.x >= 4000 + width);
      EXPECT_TRUE(right.x < 4000 || right.x >= 4000 + width);
      EXPECT_NE(left.tile, center);
      EXPECT_NE(right.tile, center);
      if (orientation == ph::Orientation::N) {
        EXPECT_DOUBLE_EQ(left.y, 1625);
        EXPECT_DOUBLE_EQ(right.y, 2125);
        const auto plan = legroute_plan(f.tech, f.fp, f.timing, options);
        EXPECT_EQ(plan.unrouted, 0u);
        EXPECT_EQ(plan.overflow_tracks, 0u);
      }
    } else {
      // Rotating an M4 pin onto a horizontal side does not create a vertical
      // escape on that horizontal routing layer. Keep its actual pin tile.
      const auto rect = ph::placed_rect(macro, f.fp.components[hard].place, f.fp.dbu, macro.pins.at("L").shapes.front().rect);
      EXPECT_DOUBLE_EQ(left.x, (rect.xl + rect.xh) / 2);
      EXPECT_DOUBLE_EQ(left.y, (rect.yl + rect.yh) / 2);
    }
    const lr::Pin interior{int(hard), -1, &macro.pins.at("I"), "I"};
    const auto inside = lr::physical_pin_access(d, g, interior);
    const auto rect = ph::placed_rect(macro, f.fp.components[hard].place, f.fp.dbu, macro.pins.at("I").shapes.front().rect);
    EXPECT_DOUBLE_EQ(inside.x, (rect.xl + rect.xh) / 2);
    EXPECT_DOUBLE_EQ(inside.y, (rect.yl + rect.yh) / 2);
  }
}

// A macro layer with pins and no obstruction is open between the pins: a pin takes the tracks it covers, by its length.
TEST(LegrouteGrid, MacroPinsTakeTheirOwnTracksOnALayerWithoutObstructions) {
  Fixture f;
  f.cell("dff", 0, 0);
  auto& macro = f.tech.macros["ram"];
  macro.width = 2;
  macro.height = 1;
  macro.klass = "BLOCK";
  const auto hard = f.cell("ram", 4000, 1500);
  f.fp.components[hard].place.status = ph::Status::FIXED;
  Legroute_options options;
  options.tile_rows = 2;  // the grid tests check 2-row tile geometry
  const auto capacity = [&] {
    std::map<std::string, std::vector<int16_t>> result;
    const auto g = lr::build_grid(lr::build_design(f.tech, f.fp, f.timing, options), {});
    for (size_t l = 0; l < g.layers.size(); ++l) {
      result[g.layers[l].name] = g.cap[l];
    }
    return result;
  };
  const auto g = lr::build_grid(lr::build_design(f.tech, f.fp, f.timing, options), {});
  const auto inside = size_t(g.tile_of(5000, 2000));
  ASSERT_GT(g.left(g.col(int(inside))), 4000);
  ASSERT_LT(g.left(g.col(int(inside))) + g.tile_w, 6000);
  const auto open = capacity();
  ASSERT_GT(open.at("M3")[inside], 0);
  ASSERT_GT(open.at("M4")[inside], 2);

  macro.blocked_layers = {"M1", "M2", "M3"};
  EXPECT_EQ(capacity().at("M3")[inside], 0);
  EXPECT_EQ(capacity().at("M4"), open.at("M4"));
  // a supply strap across the body covers two M4 tracks
  const double y = (double(g.bottom(g.row(int(inside)))) - 1500) / 1000 + .1;
  macro.pins["VDD"] = {"INOUT", "POWER", {{"M4", {0, y, 2, y + .1}}}};
  auto left = capacity();
  EXPECT_EQ(left.at("M3")[inside], 0);
  EXPECT_EQ(left.at("M4")[inside], open.at("M4")[inside] - 2);
  EXPECT_EQ(left.at("M5"), open.at("M5"));
  // a signal pin is too short to cost the gcell a track
  macro.pins["D"] = {"INPUT", "SIGNAL", {{"M4", {1, y + .2, 1.02, y + .22}}}};
  EXPECT_EQ(capacity(), left);
  // an obstruction on the pins' layer closes it
  macro.blocked_layers.insert("M4");
  EXPECT_EQ(capacity().at("M4")[inside], 0);
  // an abstract without obstructions does not describe its body: the pins' layers stay closed
  macro.blocked_layers.clear();
  EXPECT_EQ(capacity().at("M4")[inside], 0);
  EXPECT_EQ(capacity().at("M3"), open.at("M3"));
}

TEST(LegrouteGrid, MacroBoundaryAccessCannotCrossAnExternalObstruction) {
  Fixture f;
  f.cell("dff", 0, 0);
  auto& macro = f.tech.macros["ram"];
  macro.width = 2;
  macro.height = 1;
  macro.klass = "BLOCK";
  macro.blocked_layers = {"M3", "M4", "M5", "M6"};
  macro.pins["L"] = {"INPUT", "SIGNAL", {{"M4", {0, .1, .1, .15}}}};
  const auto hard = f.cell("ram", 4000, 1500);
  f.fp.components[hard].place.status = ph::Status::FIXED;
  Legroute_options options;
  options.tile_rows = 2;  // the grid tests check 2-row tile geometry
  const auto d = lr::build_design(f.tech, f.fp, f.timing, options);
  Legroute_power power;
  power.obstacles = {
      {"M4", {3800, 1450, 3900, 1800}}, // the pin's M4 track and two on each side (pitch 50)
      {"M4", {1240, 1000, 1260, 1500}}, // perpendicular to the tracks
      {"M5", {1240, 1000, 1260, 1500}}
  };
  const auto g = lr::build_grid(d, power);
  for (size_t l = 0; l < g.layers.size(); ++l) {
    // two shapes and the macro's body on the pin's layer; no escape looks at the others
    EXPECT_EQ(g.obstacles[l].size(), g.layers[l].name == "M4" ? 3u : 0u) << g.layers[l].name;
  }
  const lr::Pin pin{int(hard), -1, &macro.pins.at("L"), "L"};
  const auto access = lr::physical_pin_access(d, g, pin);
  EXPECT_DOUBLE_EQ(access.x, 4050);
  EXPECT_DOUBLE_EQ(access.y, 1625);  // retain the blocked pin, do not jump the obstruction
  EXPECT_EQ(access.tile, g.tile_of(4050, 1625));
  // an obstacle on the pin's own track only (a power via landing) is one the detailed router jogs around: the pin
  // escapes past the macro edge (otherwise every fifth SRAM macro pin of a design stayed inside the macro, its net
  // disconnected)
  Legroute_power landing;
  landing.obstacles.push_back({
      "M4", {3800, 1600, 3900, 1650}
  });
  const auto jog = lr::physical_pin_access(d, lr::build_grid(d, landing), pin);
  EXPECT_LT(jog.x, 4000);
  EXPECT_DOUBLE_EQ(jog.y, 1625);
  // the same among many obstacles beside the escape, one of them across all tracks
  for (auto* obstacles : {&power.obstacles, &landing.obstacles}) {
    obstacles->push_back({
        "M4", {200, 0, 210, 4000}
    });
    for (int y = 0; y < 4000; y += 20) {
      obstacles->push_back({
          "M4", {100, double(y), 110, double(y + 10)}
      });
    }
  }
  EXPECT_DOUBLE_EQ(lr::physical_pin_access(d, lr::build_grid(d, power), pin).x, access.x);
  EXPECT_DOUBLE_EQ(lr::physical_pin_access(d, lr::build_grid(d, landing), pin).x, jog.x);
  // and with one across the escape that starts far below it, before many that end there
  landing.obstacles.push_back({
      "M4", {3850, 0, 3860, 4000}
  });
  EXPECT_DOUBLE_EQ(lr::physical_pin_access(d, lr::build_grid(d, landing), pin).x, access.x);
}

// A standard cell whose centre lies in a gcell without routing capacity (global placement put it across a hard macro's
// body, as with tie cells under an SRAM macro's bottom pins) starts its pins in the nearest gcell
// with capacity: the legalizer seats it outside the macro, and left inside its net was topology-disconnected although
// the detailed router routes it. A cell in a gcell with capacity keeps its centre's gcell.
TEST(LegrouteGrid, CellInsideAMacroBodyStartsInTheNearestGcellWithCapacity) {
  Fixture f;
  auto& macro = f.tech.macros["ram"];
  macro.width = 2.5;
  macro.height = 1.5;
  macro.klass = "BLOCK";
  macro.blocked_layers = {"M1", "M2", "M3", "M4", "M5", "M6"};
  const auto hard = f.cell("ram", 4000, 1500);  // its body covers whole gcells
  f.fp.components[hard].place.status = ph::Status::FIXED;
  const auto inside = f.cell("inv", 4900, 1750);  // centre (4950, 1875), inside the macro body
  const auto driver = f.cell("inv", 500, 0), sink = f.cell("inv", 1500, 500);
  f.net({
      {driver, "Y"},
      {inside, "A"}
  });
  f.net({
      {driver, "Y"},
      {  sink, "A"}
  });
  Legroute_options options;
  options.tile_rows = 2;
  options.clock_charge = false;
  const auto d = lr::build_design(f.tech, f.fp, f.timing, options);
  const auto g = lr::build_grid(d, {});
  const int centre = g.tile_of(4950, 1875);
  for (const auto& c : g.cap) {
    ASSERT_EQ(c[size_t(centre)], 0) << "the macro body has no routing capacity";
  }
  const auto access = lr::physical_pin_access(d, g, d.nets[0].pins[1]);
  // a gcell with capacity, and none nearer the cell's centre (4950, 1875)
  const auto capacity = [&](int t) { return std::ranges::any_of(g.cap, [&](const auto& c) { return c[size_t(t)] > 0; }); };
  const auto distance = [&](int t) {
    const double dx = std::clamp(4950.0, double(g.left(g.col(t))), double(g.left(g.col(t)) + g.tile_w)) - 4950;
    const double dy = std::clamp(1875.0, double(g.bottom(g.row(t))), double(g.bottom(g.row(t)) + g.tile_h)) - 1875;
    return std::abs(dx) + std::abs(dy);
  };
  EXPECT_NE(access.tile, centre);
  EXPECT_TRUE(capacity(access.tile));
  for (int t = 0; t < int(g.size()); ++t) {
    if (capacity(t)) {
      EXPECT_GE(distance(t), distance(access.tile)) << t;
    }
  }
  EXPECT_DOUBLE_EQ(access.x, 4900 + 20 + 10);  // the pin keeps its own position
  const auto keeps = lr::physical_pin_access(d, g, d.nets[1].pins[1]);
  EXPECT_EQ(keeps.tile, g.tile_of(1550, 625));
  const auto plan = legroute_plan(f.tech, f.fp, f.timing, options);
  EXPECT_EQ(plan.topology_disconnected, 0u);
  EXPECT_EQ(plan.unrouted, 0u);
}

TEST(LegrouteGrid, FinalGuidesIncludeImplicitClockSinksWithoutDoubleCharging) {
  Fixture f(64, 4);
  const auto driver = f.cell("inv", 0, 0);
  const auto sink = f.cell("dff", 2600, 500);
  f.net(
      {
          {driver,   "Y"},
          {  sink, "CLK"}
  },
      0, "SIGNAL");
  Legroute_options opt;
  const auto before = lr::build_design(f.tech, f.fp, f.timing, opt);
  ASSERT_EQ(before.nets.size(), 1U);
  EXPECT_TRUE(before.nets[0].clock);
  EXPECT_FALSE(before.nets[0].routed);
  opt.guide_signal_clocks = true;
  for (const auto& use : {"SIGNAL", ""}) {
    f.fp.nets[0].use = use;
    const auto after = lr::build_design(f.tech, f.fp, f.timing, opt);
    EXPECT_TRUE(after.nets[0].routed);
    EXPECT_FALSE(after.nets[0].clock);
    EXPECT_TRUE(after.nets[0].propagated_clock);
    EXPECT_TRUE(after.nets[0].pins[1].clock);
  }
  opt.keep_edge_capacity = true;
  opt.retained_tile_width = 500;
  opt.tile_rows = 2;
  gcell::Hints guides;
  legroute_plan(f.tech, f.fp, {}, opt, {}, nullptr, 0, nullptr, nullptr, &guides);
  ASSERT_TRUE(guides.nets.contains("n0"));
  EXPECT_EQ(guides.nets.at("n0").kind, gcell::Hints::routed);
  EXPECT_FALSE(guides.nets.at("n0").edges.empty());
  f.fp.nets[0].wires.edit().emplace_back();
  EXPECT_FALSE(lr::build_design(f.tech, f.fp, f.timing, opt).nets[0].routed);
  f.fp.nets[0].wires.clear();
  f.fp.nets[0].use = "CLOCK";
  EXPECT_FALSE(lr::build_design(f.tech, f.fp, f.timing, opt).nets[0].routed);
}

TEST(LegrouteGrid, CriticalityFollowsTheSlackWindowAndSkipsClockPowerAndResetNets) {
  Fixture f(64, 4);
  const auto ff = f.cell("dff", 0, 0);
  const auto a = f.cell("inv", 800, 0), b = f.cell("inv", 1600, 0);
  f.net(
      {
          {ff, "Q"},
          { a, "A"}
  },
      -.1);  // the worst slack (ns)
  f.net(
      {
          {a, "Y"},
          {b, "A"}
  },
      0);  // 100 ps above it
  f.net(
      {
          { b,   "Y"},
          {ff, "CLK"}
  },
      -.5, "CLOCK");
  Legroute_options options;
  options.tile_rows = 2;           // the grid tests check 2-row tile geometry
  options.crit_max_percent = 100;  // the window alone
  // It is a share of the critical path delay: 20% of 1, 10 and .5 ns.
  f.timing.clock_period = 9.9;
  EXPECT_DOUBLE_EQ(lr::build_design(f.tech, f.fp, f.timing, options).nets[1].crit, .95);
  f.timing.clock_period = .4;
  EXPECT_DOUBLE_EQ(lr::build_design(f.tech, f.fp, f.timing, options).nets[1].crit, 0);
  f.timing.clock_period = .9;
  const auto d = lr::build_design(f.tech, f.fp, f.timing, options);
  ASSERT_EQ(d.nets.size(), 3u);
  EXPECT_TRUE(d.nets[0].routed);
  EXPECT_DOUBLE_EQ(d.nets[0].crit, 1);
  EXPECT_DOUBLE_EQ(d.nets[1].crit, .5);
  EXPECT_FALSE(d.nets[2].routed);  // a clock net is charged, not routed
  EXPECT_TRUE(d.nets[2].clock);
  EXPECT_DOUBLE_EQ(d.nets[2].crit, 0);
  EXPECT_EQ(d.flop_w, 400);
  EXPECT_DOUBLE_EQ(d.wns, -100);

  // At most half of the two timed nets is critical: the worst keeps its window criticality, the other is not critical.
  options.crit_max_percent = 50;
  const auto capped = lr::build_design(f.tech, f.fp, f.timing, options);
  EXPECT_DOUBLE_EQ(capped.nets[0].crit, 1);
  EXPECT_DOUBLE_EQ(capped.nets[1].crit, 0);
}
}  // namespace livehd::placement
