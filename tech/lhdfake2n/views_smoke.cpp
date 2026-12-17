// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "inou/lefdef/pin_access.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/liberty/timing_model.hpp"

namespace {
namespace ph = livehd::physical;
namespace lib = livehd::liberty;
namespace tm = lib::timing;
const std::string root = "tech/lhdfake2n/";

tm::Library timing(const std::string& profile) {
  std::ifstream in(root + profile + "/cells.lib");
  return tm::parse(std::string(std::istreambuf_iterator<char>(in), {}));
}

TEST(LhdFake2n, MatchingFootprintsAndPins) {
  for (const std::string profile : {"base", "single", "mixed", "renamed", "tall", "tracks"}) {
    SCOPED_TRACE(profile);
    const auto dir = root + profile + "/";
    const auto tech = ph::read_lef({dir + "tech.lef", dir + "cells.lef"});
    EXPECT_DOUBLE_EQ(tech.vias.at("hop23_pad").resistance, 12.0);
    EXPECT_DOUBLE_EQ(tech.vias.at("hop34_bar").resistance, 6.0);
    const auto library = timing(profile);
    ASSERT_EQ(tech.macros.size(), library.cells.size());
    for (const auto& [name, cell] : library.cells) {
      SCOPED_TRACE(name);
      const auto& m = tech.macros.at(name);
      EXPECT_NEAR(m.width * m.height, cell.area, 1e-9);
      EXPECT_EQ(m.pins.size(), cell.pins.size() + 2);  // VDD and VSS
      for (const auto& [pin, signal] : cell.pins) {
        const auto& p = m.pins.at(pin);
        EXPECT_FALSE(p.shapes.empty());
        EXPECT_EQ(p.direction, signal.direction == "input" ? "INPUT" : "OUTPUT");
        EXPECT_EQ(p.use == "CLOCK", signal.clock);
      }
    }
  }
}

TEST(LhdFake2n, DriveLaddersPreserveStartup) {
  const auto path = root + "tall/cells.lib";
  for (const auto& [name, initial] : std::vector<std::pair<std::string, int>>{
           {  "FD", -1},
           {"POR0",  0},
           {"POR1",  1}
  }) {
    SCOPED_TRACE(name);
    const auto cell = lib::find_dff_cell(path, name);
    ASSERT_TRUE(cell);
    EXPECT_EQ(cell->power_on, initial);
    const auto ladder = lib::find_dff_ladder(path, *cell);
    ASSERT_FALSE(ladder.empty());
    for (const auto& rung : ladder) {
      EXPECT_EQ(rung.power_on, initial) << rung.name;
    }
  }
}

TEST(LhdFake2n, RoutingTrackHeights) {
  const auto dir = root + "tracks/";
  const auto tech = ph::read_lef({dir + "tech.lef", dir + "cells.lef"});
  const auto& cells = tech.macros;
  EXPECT_DOUBLE_EQ(cells.at("AND2").height, .056);
  EXPECT_DOUBLE_EQ(cells.at("XOR2").height, .112);
  EXPECT_DOUBLE_EQ(cells.at("B99").height, .056);
  EXPECT_DOUBLE_EQ(cells.at("B06").height, .224);
  EXPECT_GT(cells.at("B06").width, cells.at("B99").width);
  EXPECT_DOUBLE_EQ(cells.at("BANK4").height, .084);
  const auto lib = timing("tracks");
  for (const auto pin : {"W", "X", "Y", "Z"}) {
    EXPECT_EQ(lib.cells.at("BANK4").pins.at(pin).arcs.front().related_pin, "K");
  }
}

TEST(LhdFake2n, LoadChangesFastestEligibleBuffer) {
  for (const std::string profile : {"base", "single", "mixed"}) {
    const auto library = timing(profile);
    std::vector<std::string> buffers;
    for (const auto& c : lib::scan_comb_cells(root + profile + "/cells.lib")) {
      if (c.inputs.size() == 1 && c.function == c.inputs[0]) {
        buffers.push_back(c.name);
      }
    }
    ASSERT_EQ(buffers.size(), profile == "single" ? 1u : 4u);
    const auto delay = [&](const std::string& cell, double load) {
      return library.cells.at(cell).pins.at("Y").arcs.at(0).delay[0].value().lookup({.input_slew_ps = 16, .output_load_ff = load});
    };
    for (const auto& [load, winner] : {
             std::pair{ 1., "B17"},
             { 4., "B03"},
             {16., "B99"},
             {48., "B06"}
    }) {
      const auto fastest = std::ranges::min_element(buffers, {}, [&](const auto& name) { return delay(name, load); });
      EXPECT_EQ(*fastest, profile == "single" ? "B17" : winner);
      EXPECT_LT(delay("B00", load), delay(*fastest, load));  // excluded by dont_use
    }
    EXPECT_NEAR(delay("B17", 1.), 9., 1e-6);
    const auto& fa = library.cells.at("FA").pins;
    const auto& nand = library.cells.at("NAND2").pins.at("Y").arcs;
    const tm::Query query{.input_slew_ps = 16, .output_load_ff = 4};
    EXPECT_NEAR(fa.at("S").arcs.at(0).delay[0]->lookup(query) - fa.at("CO").arcs.at(0).delay[0]->lookup(query), 12., 1e-6);
    EXPECT_NEAR(nand.at(1).delay[0]->lookup(query) - nand.at(0).delay[0]->lookup(query), 18., 1e-6);
  }
}

TEST(LhdFake2n, RowPatternAndBlockedAccess) {
  const auto dir = root + "mixed/";
  const auto tech = ph::read_lef({dir + "tech.lef", dir + "cells.lef"});
  const ph::Row row{"stripe", "weave", 0, 0, 2, 384, ph::Orientation::FS};
  EXPECT_EQ(ph::row_site_at(tech, row, tech.macros.at("T0"), 48, 48, 1000), ph::Orientation::S);
  EXPECT_FALSE(ph::row_site_at(tech, row, tech.macros.at("T0"), 192, 48, 1000));
  EXPECT_EQ(ph::row_site_at(tech, row, tech.macros.at("T0F"), 192, 48, 1000), ph::Orientation::FS);
  EXPECT_FALSE(ph::row_site_at(tech, row, tech.macros.at("I32"), 0, 96, 1000));

  const auto fp = ph::read_def(dir + "lane.def");
  const auto& ha = fp.components.at(1);
  const ph::Signal_metal_rules rules(tech, fp);
  const ph::Pin_access_layers layers{"M1", "M2", "C1"};
  const auto access = ph::enumerate_pin_access(tech, fp, ha, "A", {}, rules, 100, layers);
  ASSERT_EQ(access.points.size(), 1u);
  EXPECT_EQ(access.points.front().x, 2532);
  EXPECT_EQ(access.points.front().y, 70);
  const std::vector<ph::Shape> near = {
      {"C1", {2544, 65, 2554, 75}}
  };
  EXPECT_TRUE(ph::enumerate_pin_access(tech, fp, ha, "A", near, rules, 100, layers).points.empty());
  EXPECT_FALSE(ph::enumerate_pin_access(tech, fp, ha, "B", near, rules, 100, layers).points.empty());
}
}  // namespace
