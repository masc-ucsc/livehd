// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "routing_tracks.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <set>

#include "gtest/gtest.h"
#include "inou/lefdef/tests/policy.hpp"
#include "macro_tracks.hpp"
#include "place_internal.hpp"

namespace livehd::placement {
TEST(RoutingTracks, AutomaticPortsUseTracksAboveTheCellPinLayer) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.routing_layers = {"pin", "vertical", "horizontal", "upper"};
  for (const auto& name : tech.routing_layers) {
    auto& layer = tech.layers[name];
    layer.width = .02;
    layer.direction = name == "pin" || name == "horizontal" ? "HORIZONTAL" : "VERTICAL";
  }
  auto& cell = tech.macros["gate"];
  cell.klass = "CORE";
  cell.pins["A"] = {"INPUT", "SIGNAL", {{"pin", {0, 0, .1, .02}}}};
  physical::Floorplan fp;
  fp.die = {0, 0, 1000, 1000};
  fp.tracks = {
      {"Y",        "pin", 10, 20, 50},
      {"X",   "vertical", 20, 20, 50},
      {"Y", "horizontal", 30, 20, 50},
      {"X",      "upper", 40, 20, 50}
  };
  Options options;
  const auto slots = io_track_slots(tech, fp, io_banks(tech, options), 50, true);
  ASSERT_EQ(slots.size(), 80U);
  for (const auto& slot : slots) {
    if (slot.x == fp.die.xl || slot.x == fp.die.xh) {
      EXPECT_EQ(slot.layer, "horizontal");
      EXPECT_EQ(std::llround(slot.y) % 50, 30);
    } else {
      EXPECT_EQ(slot.layer, "upper");
      EXPECT_EQ(std::llround(slot.x) % 50, 40);
    }
  }
  options.legroute_options.route_layers = "pin:horizontal";
  EXPECT_EQ(automatic_io_layers(tech, options), std::make_pair(std::string("horizontal"), std::string("vertical")));
  options.io_layers = "pin:vertical";
  const auto explicit_banks = io_banks(tech, options);
  ASSERT_EQ(explicit_banks.size(), 2U);
  EXPECT_EQ(explicit_banks.front().layer, "pin");
  EXPECT_EQ(explicit_banks.back().layer, "vertical");
  options.io_layers.clear();
  options.legroute_options.route_layers = "pin:vertical";
  EXPECT_EQ(automatic_io_layers(tech, options), std::make_pair(std::string("pin"), std::string("vertical")));
}

TEST(RoutingTracks, PerimeterShapingPreservesPlacedSupplyPins) {
  physical::Floorplan fp;
  fp.die = {0, 0, 1000, 1000};
  for (const auto* use : {"POWER", "GROUND"}) {
    fp.terminals.push_back({.name = use, .x = 0, .y = 200, .status = physical::Status::PLACED, .shapes = {{"M2", {0, -10, 90, 10}}}, .use = use});
  }
  const auto before = fp.terminals;
  shape_io_perimeter_pins(fp);
  EXPECT_EQ(fp.terminals, before);
}

TEST(RoutingTracks, AutomaticIoShapesReachStaggeredTracksOnEveryDieEdge) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.layers["M2"].width = .018;
  physical::Floorplan fp;
  fp.die = {1000, 2000, 20000, 22000};
  // staggered's staggered M2 Y grids are unrelated to the 54-DBU site pitch.
  fp.tracks.push_back({"X", "M2", 1009, 528, 36});
  for (int offset : {45, 81, 117, 153, 189, 225, 270}) {
    fp.tracks.push_back({"Y", "M2", 2000 + offset, 74, 270});
  }
  const auto slots = io_perimeter_slots(tech, fp, "M2", 54);
  ASSERT_FALSE(slots.empty());
  for (auto [x, y] : slots) {
    physical::Terminal terminal;
    terminal.x = std::llround(x);
    terminal.y = std::llround(y);
    terminal.status = physical::Status::PLACED;
    terminal.shapes.push_back({
        "M2", {-9, -9, 9, 9}
    });
    fp.terminals.push_back(terminal);
  }
  auto fixed = fp.terminals.front();
  fixed.name = "fixed";
  fixed.status = physical::Status::FIXED;
  fixed.shapes.front().rect = {-5, -7, 15, 17};
  fp.terminals.push_back(fixed);
  shape_io_perimeter_pins(fp);
  EXPECT_EQ(fp.terminals.back(), fixed);
  for (size_t i = 0; i < slots.size(); ++i) {
    const auto& t = fp.terminals[i];
    const auto& r = t.shapes.front().rect;
    EXPECT_GE(t.x + r.xl, fp.die.xl);
    EXPECT_GE(t.y + r.yl, fp.die.yl);
    EXPECT_LE(t.x + r.xh, fp.die.xh);
    EXPECT_LE(t.y + r.yh, fp.die.yh);
    for (const auto* axis : {"X", "Y"}) {
      const bool x = std::string_view(axis) == "X";
      const double lo = x ? t.x + r.xl : t.y + r.yl, hi = x ? t.x + r.xh : t.y + r.yh;
      EXPECT_TRUE(std::any_of(fp.tracks.begin(), fp.tracks.end(),
                              [&](const auto& track) {
                                if (track.axis != axis) {
                                  return false;
                                }
                                const auto index = std::max(0.0, std::ceil((lo - track.start) / track.step));
                                return index < track.count && track.start + index * track.step <= hi;
                              }))
          << axis << " at " << t.x << ',' << t.y;
    }
  }
  const auto before = fp.terminals;
  shape_io_perimeter_pins(fp);
  EXPECT_EQ(fp.terminals, before);
}

TEST(RoutingTracks, IoSlotsKeepLegacySpreadWithoutKnownTracks) {
  physical::Technology tech;
  physical::Floorplan fp;
  fp.die = {0, 0, 100, 100};
  const auto slots = io_perimeter_slots(tech, fp, "unknown", 20);
  ASSERT_EQ(slots.size(), 20);
  EXPECT_EQ(slots.front(), (std::pair<double, double>{10, 0}));
  EXPECT_THROW(io_perimeter_slots(tech, fp, "unknown", 0), std::invalid_argument);
  fp.tracks.push_back({"X", "known", 1000, 3, 20});
  EXPECT_THROW(io_perimeter_slots(tech, fp, "known", 20), std::invalid_argument);
}

TEST(RoutingTracks, PerimeterPinShapesReachTrackEndpointsOnDenseGrids) {
  physical::Floorplan fp;
  fp.die = {0, 0, 6000040, 300};
  fp.tracks.push_back({"X", "M2", 17, 2000001, 3});
  fp.tracks.push_back({"Y", "M2", 25, 9, 25});
  for (int x : {0, 6000040}) {
    fp.terminals.push_back({.x = x, .y = 100, .status = physical::Status::PLACED, .shapes = {{"M2", {-9, -9, 9, 9}}}});
  }
  shape_io_perimeter_pins(fp);
  EXPECT_EQ(fp.terminals[0].shapes.front().rect, (physical::Rect{0, -9, 26, 9}));
  EXPECT_EQ(fp.terminals[1].shapes.front().rect, (physical::Rect{-32, -9, 0, 9}));
}

TEST(RoutingTracks, IsolatedPerimeterPinMeetsMinimumMetalAreaAndSize) {
  physical::Technology tech;
  tech.dbu = 2000;
  tech.manufacturing_grid = .001;
  auto& rules = tech.layers["M2"].rules;
  rules.area = .000288;
  rules.min_size = {
      {.012, .024},
      {.020, .080}
  };
  physical::Floorplan fp;
  fp.dbu = tech.dbu;
  fp.die = {0, 0, 2000, 2000};
  fp.terminals.push_back({.name = "unused", .net = "unused", .x = 2000, .y = 600, .status = physical::Status::PLACED, .shapes = {{"M2", {-12, -12, 12, 12}}}});
  shape_io_perimeter_pins(fp, &tech);
  EXPECT_EQ(fp.terminals.front().shapes.front().rect, (physical::Rect{-48, -12, 0, 12}));
  rules.area = .00036;
  shape_io_perimeter_pins(fp, &tech);
  EXPECT_EQ(fp.terminals.front().shapes.front().rect, (physical::Rect{-60, -12, 0, 12}));
}

TEST(RoutingTracks, TopAndBottomIoSlotsUseVerticalLayerTrackPhase) {
  physical::Technology tech;
  tech.layers["M2"].width = .018;
  tech.layers["M3"].width = .018;
  physical::Floorplan fp;
  fp.die = {0, 0, 1000, 1000};
  fp.tracks = {
      {"X", "M2", 27, 20,  48},
      {"Y", "M2", 45,  4, 270},
      {"X", "M3",  9, 28,  36},
      {"Y", "M3",  9, 28,  36}
  };
  const auto slots = io_perimeter_slots(tech, fp, "M2", 54, "M3");
  for (auto [x, y] : slots) {
    if (y == 0 || y == 1000) {
      EXPECT_EQ(std::llround(x - 9) % 36, 0);
    } else {
      EXPECT_EQ(std::llround(y - 45) % 270, 0);
    }
  }
}

TEST(RoutingTracks, ExplicitPhaseSurvivesDieTranslationAndWireMargin) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.layers["M3"].width = .018;
  tech.layers["M6"].width = .032;
  physical::Floorplan fp;
  fp.die = {1000, 2000, 250000, 250000};
  apply_routing_tracks(tech, fp,
                       "# Explicit grid from platform data\n"
                       "make_tracks M3 -x_offset .009 -x_pitch .036 \\\n -y_offset .009 -y_pitch .036\n"
                       "make_tracks M6 -x_offset .012 -x_pitch .048 -y_offset .016 -y_pitch .064\n");
  ASSERT_EQ(fp.tracks.size(), 4);
  EXPECT_EQ(fp.tracks[0], (physical::Track{"X", "M3", 1009, 6917, 36}));
  EXPECT_EQ(fp.tracks[1], (physical::Track{"Y", "M3", 2009, 6889, 36}));
  EXPECT_EQ(fp.tracks[2], (physical::Track{"X", "M6", 1060, 5186, 48}));
  EXPECT_EQ(fp.tracks[3], (physical::Track{"Y", "M6", 2016, 3875, 64}));
}

TEST(RoutingTracks, DefaultPlatformGridPreservesImportedTracksAndMakesSramPinsAccessible) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.layers["M2"].width = tech.layers["M3"].width = .018;
  tech.layers["M3"].direction = "VERTICAL";
  physical::Floorplan fp;
  fp.dbu = 1000;
  fp.die = {0, 0, 250000, 250000};
  apply_default_routing_tracks(tech, fp);
  EXPECT_TRUE(fp.tracks.empty());  // Layer names alone do not imply staggered.
  tech.policy = physical::parse_tech_policy(physical::fixture::staggered);
  tech.sites["staggered_row"] = {.054, .270, true};
  fp.tracks.push_back({"X", "M3", 21, 42, 36});
  const auto imported = fp.tracks;
  apply_default_routing_tracks(tech, fp);
  EXPECT_EQ(fp.tracks, imported);
  fp.tracks.clear();
  apply_default_routing_tracks(tech, fp);
  std::vector<int64_t> m2_y;
  for (const auto& t : fp.tracks) {
    if (t.layer == "M2" && t.axis == "Y") {
      EXPECT_EQ(t.step, 270);
      m2_y.push_back(t.start);
    }
  }
  EXPECT_EQ(m2_y, (std::vector<int64_t>{45, 81, 117, 153, 189, 225, 270}));
  auto& m = tech.macros["sram"];
  m.klass = "BLOCK";
  m.width = m.height = 1;
  m.pins["clock"] = {"INPUT", "SIGNAL", {{"M3", {.207, 0, .225, .054}}}};
  fp.rows.push_back({"row", "staggered_row", 0, 0, 4600, 54, physical::Orientation::N});
  fp.rows.push_back({"last", "staggered_row", 0, 249480, 4600, 54, physical::Orientation::N});
  Ann_place pose(36000, 36000, 1000, 1000);
  pose.status = Ann_place::Status::FIXED;
  std::vector<physical::Component> cells{
      {"ram0", "sram", pose}
  };
  EXPECT_THROW(legalize_macro_tracks(tech, fp, cells, 0, 0, true), std::runtime_error);
  cells.front().place.status = Ann_place::Status::PLACED;
  legalize_macro_tracks(tech, fp, cells, 0, 0, true);
  EXPECT_EQ((cells.front().place.x + 216 - 9) % 36, 0);
  cells.front().place.status = Ann_place::Status::FIXED;
  EXPECT_NO_THROW(legalize_macro_tracks(tech, fp, cells, 0, 0, true));
}

// The Y grids of a layer interleave and each comes with the same X grid. A DEF states that one once, and so does the floorplan.
TEST(RoutingTracks, InterleavedPlatformGridsSurviveADefRoundtrip) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.layers["M2"].width = .018;
  tech.policy = physical::parse_tech_policy(physical::fixture::staggered);
  physical::Floorplan fp;
  fp.design = "top";
  fp.dbu = 1000;
  fp.die = {0, 0, 2700, 2700};
  apply_default_routing_tracks(tech, fp);
  EXPECT_EQ(std::ranges::count(fp.tracks, "X", &physical::Track::axis), 1);
  EXPECT_EQ(std::ranges::count(fp.tracks, "Y", &physical::Track::axis), 7);
  auto stated = fp;
  apply_routing_tracks(tech, stated,
                       "make_tracks M2 -x_offset .009 -x_pitch .036 -y_offset .045 -y_pitch .270\n"
                       "make_tracks M2 -x_offset .009 -x_pitch .036 -y_offset .081 -y_pitch .270\n");
  EXPECT_EQ(stated.tracks.size(), 3);
  for (const auto& frame : {fp, stated}) {
    const auto path = (std::filesystem::path(std::getenv("TEST_TMPDIR")) / "interleaved.def").string();
    physical::write_def(frame, path);
    EXPECT_NO_THROW(physical::verify_def_roundtrip(frame, physical::read_def(path)));
  }
}

// LEF58_PITCH ... FIRSTLASTPITCH: every row has its first and last track 42 DBU from its edges and the others 28 apart.
TEST(RoutingTracks, TracksOfALayerRepeatInEveryCellRow) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.routing_layers = {"M2", "M3"};
  tech.layers["M2"] = {.width = .012, .direction = "HORIZONTAL", .pitch_x = .028, .pitch_y = .028, .first_last_pitch = .042};
  tech.layers["M3"] = {.width = .012, .direction = "VERTICAL", .pitch_x = .032, .pitch_y = .032, .first_last_pitch = .042};
  tech.sites = {
      { "low", {.048, .168, true}},
      {"high", {.048, .224, true}},
      { "odd", {.048, .180, true}}
  };
  const auto tracks_of = [&](const std::vector<std::pair<std::string, int64_t>>& rows, size_t lattices) {
    physical::Floorplan fp;
    fp.dbu = 1000;
    fp.die = {0, 1000, 5000, 6000};
    for (const auto& [site, y] : rows) {  // two pieces of the row beside a macro
      fp.rows.push_back({"", site, 96, y, 10, 48});
      fp.rows.push_back({"", site, 960, y, 10, 48});
    }
    const auto off_rows = apply_default_routing_tracks(tech, fp, true);
    EXPECT_EQ(off_rows, lattices ? std::vector<std::string>{} : std::vector<std::string>{"M2"});
    std::vector<int64_t> at;
    std::set<int64_t> steps;
    size_t count = 0;
    for (const auto& t : fp.tracks) {
      EXPECT_TRUE(t.supported());
      if (t.layer != "M2" || t.axis != "Y") {
        EXPECT_EQ(t.step, t.layer == "M2" ? 28 : 32) << t.layer << t.axis;  // the other grids are uniform
        continue;
      }
      ++count;
      steps.insert(t.step);
      for (int64_t i = 0; i < t.count; ++i) {
        at.push_back(t.start + i * t.step);
      }
    }
    EXPECT_EQ(count, lattices ? lattices : 1);
    EXPECT_EQ(steps.size(), 1u);
    std::ranges::sort(at);
    EXPECT_EQ(std::ranges::adjacent_find(at), at.end());
    EXPECT_GE(at.front(), 1006);
    EXPECT_LE(at.back(), 5994);
    return at;
  };
  const auto inside = [](const std::vector<int64_t>& at, int64_t low, int64_t high) {
    std::vector<int64_t> out;
    std::ranges::copy_if(at, std::back_inserter(out), [&](int64_t y) { return y > low && y < high; });
    for (auto& y : out) {
      y -= low;
    }
    return out;
  };
  const std::vector<int64_t> low{42, 70, 98, 126}, high{42, 70, 98, 126, 154, 182};
  // Equal rows from 1100 on, one of them missing: the pattern fills the die.
  auto at = tracks_of(
      {
          {"low", 1100},
          {"low", 1268},
          {"low", 1604}
  },
      4);
  for (int64_t y = 1100; y + 168 < 6000; y += 168) {
    EXPECT_EQ(inside(at, y, y + 168), low) << y;
  }
  EXPECT_EQ(inside(at, 1000, 1100), (std::vector<int64_t>{2 + 28, 2 + 56}));  // the upper part of a row that starts at 932
  // Alternating rows of two heights repeat every 392 DBU.
  std::vector<std::pair<std::string, int64_t>> pairs;
  for (int64_t y = 1000; y < 5900; y += 392) {
    pairs.insert(pairs.end(), {
                                  { "low",       y},
                                  {"high", y + 168}
    });
  }
  at = tracks_of(pairs, 10);
  for (int64_t y = 1000; y + 392 < 6000; y += 392) {
    EXPECT_EQ(inside(at, y, y + 168), low) << y;
    EXPECT_EQ(inside(at, y + 168, y + 392), high) << y;
  }
  // Without a period every position is a lattice of its own: 30 in these rows, 91 in the space above them.
  at = tracks_of(
      {
          { "low", 1000},
          {"high", 1168},
          {"high", 1392},
          { "low", 1616},
          {"high", 1784},
          { "low", 2008}
  },
      121);
  EXPECT_EQ(inside(at, 1168, 1392), high);
  EXPECT_EQ(inside(at, 1392, 1616), high);
  EXPECT_EQ(inside(at, 1616, 1784), low);
  EXPECT_EQ(inside(at, 2008 + 168, 2008 + 336), low);
  // A row of this height has no place for such tracks: a uniform grid, reported.
  at = tracks_of(
      {
          {"odd", 1000},
          {"odd", 1180}
  },
      0);
  EXPECT_EQ(at[1] - at[0], 28);
}

TEST(RoutingTracks, RowOffsetReplacesFractionalHalfPitch) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.routing_layers = {"M2"};
  tech.layers["M2"] = {.width = .012, .direction = "HORIZONTAL", .pitch_x = .028, .pitch_y = .027, .first_last_pitch = .042};
  tech.sites["row"] = {.048, .165, true};
  physical::Floorplan fp;
  fp.dbu = 1000;
  fp.die = {0, 0, 480, 330};
  fp.rows.push_back({"", "row", 0, 0, 10, 48});
  EXPECT_TRUE(apply_default_routing_tracks(tech, fp, true).empty());
  const auto y = imported_tracks(fp, "M2", false);
  ASSERT_EQ(y.patterns.size(), 4u);
  for (size_t i = 0; i < y.patterns.size(); ++i) {
    EXPECT_EQ(y.patterns[i].start, 42 + 27 * int64_t(i));
    EXPECT_EQ(y.patterns[i].step, 165);
    EXPECT_EQ(y.patterns[i].count, 2);
  }
}

// The LEF alone gives the lane example the M2 tracks its DEF lists.
TEST(RoutingTracks, LefTracksOfTheCellLayerMatchThePlacedExample) {
  const auto tech = physical::read_lef({"tech/lhdfake2n/mixed/tech.lef", "tech/lhdfake2n/mixed/cells.lef"});
  auto fp = physical::read_def("tech/lhdfake2n/mixed/lane.def");
  const auto positions = [&] {
    std::set<int64_t> at;
    for (const auto& t : fp.tracks) {
      for (int64_t i = 0; t.layer == "M2" && t.axis == "Y" && i < t.count; ++i) {
        at.insert(t.start + i * t.step);
      }
    }
    return at;
  };
  const auto listed = positions();
  ASSERT_EQ(listed.size(), 32u);
  fp.tracks.clear();
  EXPECT_TRUE(apply_default_routing_tracks(tech, fp, true).empty());
  EXPECT_EQ(positions(), listed);
}

TEST(RoutingTracks, MalformedOrExecutableInputLeavesExistingGridUnchanged) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.layers["M3"].width = .018;
  physical::Floorplan fp;
  fp.die = {0, 0, 1000, 1000};
  fp.tracks = {
      {"X", "old", 0, 5, 10}
  };
  const auto original = fp.tracks;
  for (const auto* bad :
       {"", "source other.tcl", "make_tracks absent -x_offset 0 -x_pitch 1 -y_offset 0 -y_pitch 1",
        "make_tracks M3 -x_offset $x -x_pitch .036 -y_offset .009 -y_pitch .036", "make_tracks M3 -x_offset .009 -x_pitch 0 -y_offset .009 -y_pitch .036",
        "make_tracks M3 -x_offset .009 -x_pitch .036 -y_offset .009", "make_tracks M3 -x_offset .009 -x_pitch .036 -y_offset .009 -y_pitch .036; exec touch x",
        "make_tracks M3 -x_offset .0001 -x_pitch .036 -y_offset .009 -y_pitch .036"}) {
    EXPECT_THROW(apply_routing_tracks(tech, fp, bad), std::invalid_argument) << bad;
    EXPECT_EQ(fp.tracks, original);
  }
}

TEST(RoutingTracks, RoutingPolicyDoesNotRequireAPowerGrid) {
  physical::Technology tech;
  tech.layers["wire"].width = .012;
  tech.policy = physical::parse_tech_policy("NAME example; IO wire other; ROUTE pad wire first other next wire other; TRACK wire .012 .024 .012 .024;");
  physical::Floorplan frame;
  frame.dbu = tech.dbu;
  frame.die = {0, 0, 240, 240};
  apply_default_routing_tracks(tech, frame);
  ASSERT_EQ(frame.tracks.size(), 2u);
  for (const auto& t : frame.tracks) {
    EXPECT_EQ(t.start, 12);
    EXPECT_EQ(t.step, 24);
  }
}

TEST(RoutingTracks, MacroAlignmentUsesRouterPhaseInsteadOfLefOffset) {
  physical::Technology tech;
  tech.dbu = 1000;
  auto& layer = tech.layers["M3"];
  layer.direction = "VERTICAL";
  layer.width = .018;
  layer.pitch_x = layer.pitch_y = .036;
  layer.has_offset = true;
  auto& ram = tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = ram.height = 1;
  ram.pins["D"] = {"INPUT", "SIGNAL", {{"M3", {.207, 0, .225, .054}}}};
  physical::Floorplan fp;
  fp.die = {0, 0, 250000, 250000};
  apply_routing_tracks(tech, fp, "make_tracks M3 -x_offset .009 -x_pitch .036 -y_offset .009 -y_pitch .036\n");
  tech.sites["row"] = {1, 1, true};
  for (int64_t y = 0; y < 250000; y += 1000) {
    fp.rows.push_back({"r" + std::to_string(y), "row", 0, y, 250, 1000, physical::Orientation::N});
  }
  Ann_place place(100000, 100000, 1000, 1000);
  place.status = Ann_place::Status::PLACED;
  std::vector<physical::Component> cells{
      {"ram0", "ram", place}
  };
  legalize_macro_tracks(tech, fp, cells, 0, 0, true);
  EXPECT_EQ((cells[0].place.x + 216 - 9) % 36, 0);
  EXPECT_NE(cells[0].place.x, place.x);
}
}  // namespace livehd::placement

namespace livehd::placement {
// Edge-pin spacing: two tracks between pins, no pin near a corner, and a pitch floor that spreads a bus.
TEST(RoutingTracks, IoSlotSpacingHonorsTracksCornersAndSpread) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.layers["M4"].width = .024;
  tech.layers["M5"].width = .024;
  physical::Floorplan fp;
  fp.die = {0, 0, 20000, 20000};
  fp.tracks.push_back({"X", "M5", 50, 200, 100});  // start, count, step; vertical wires: bottom/top pins
  fp.tracks.push_back({"Y", "M4", 50, 200, 100});  // horizontal wires: left/right pins
  const auto edge = [](const std::vector<std::pair<double, double>>& slots) {
    std::vector<double> xs;
    for (auto [x, y] : slots) {
      if (y == 0) {
        xs.push_back(x);  // the bottom edge
      }
    }
    std::sort(xs.begin(), xs.end());
    return xs;
  };
  const auto min_gap = [](const std::vector<double>& xs) {
    double gap = 1e30;
    for (size_t i = 1; i < xs.size(); ++i) {
      gap = std::min(gap, xs[i] - xs[i - 1]);
    }
    return gap;
  };
  const auto dense = edge(io_perimeter_slots(tech, fp, "M4", 54, "M5"));
  ASSERT_GT(dense.size(), 150u);
  EXPECT_DOUBLE_EQ(min_gap(dense), 100);  // default: every track

  const auto two = edge(io_perimeter_slots(tech, fp, "M4", 54, "M5", {.min_tracks = 2}));
  EXPECT_GE(min_gap(two), 200);
  EXPECT_NEAR(double(two.size()), dense.size() / 2.0, 1.0);

  const auto corner = edge(io_perimeter_slots(tech, fp, "M4", 54, "M5", {.min_tracks = 2, .corner_tracks = 15, .corner_cap = 1000}));
  ASSERT_FALSE(corner.empty());
  EXPECT_GE(corner.front(), 1000);  // 15 tracks = 1500 DBU, capped at 1 um
  EXPECT_LE(corner.back(), 19000);

  const auto spread = edge(io_perimeter_slots(tech, fp, "M4", 54, "M5", {.min_tracks = 2, .spread_dbu = 500}));
  EXPECT_GE(min_gap(spread), 500);
  EXPECT_LE(spread.size(), 41u);

  EXPECT_THROW(io_perimeter_slots(tech, fp, "M4", 54, "M5", {.min_tracks = 0}), std::invalid_argument);
}

TEST(RoutingTracks, ResolvedMacroHaloRemembersWhichAxisWasAutomatic) {
  Options options;
  options.halo_y = 3;
  const auto resolved = place_impl::resolve_macro_halo(options, .5);
  EXPECT_DOUBLE_EQ(resolved.halo_x, 5);  // ten rows
  EXPECT_DOUBLE_EQ(resolved.halo_y, 3);
  EXPECT_EQ(resolved.automatic_halo, std::pair(true, false));
  // resolving again does not turn the automatic axis into a requested one
  EXPECT_EQ(place_impl::resolve_macro_halo(resolved, .5).automatic_halo, std::pair(true, false));
}
}  // namespace livehd::placement
