// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/pin_access.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/routing_rules.hpp"
#include "inou/lefdef/signal_via.hpp"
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
  for (const std::string profile : {"base", "single", "sized", "mixed", "renamed", "tall", "tracks"}) {
    SCOPED_TRACE(profile);
    const auto dir = root + profile + "/";
    const auto tech = ph::read_lef({dir + "tech.lef", dir + "cells.lef"});
    EXPECT_DOUBLE_EQ(tech.vias.at("hop23_pad").resistance, 12.0);
    EXPECT_DOUBLE_EQ(tech.vias.at("hop34_bar").resistance, 6.0);
    const auto library = timing(profile);
    // The detailed lane libraries also contain one physical-only filler.
    const bool has_spacer = profile != "sized";
    ASSERT_EQ(tech.macros.size(), library.cells.size() + has_spacer);
    if (has_spacer) {
      const auto& spacer = tech.macros.at("STRIP2");
      EXPECT_EQ(spacer.klass, "CORE SPACER");
      EXPECT_EQ(spacer.pins.at("VSS").use, "GROUND");
      EXPECT_FALSE(library.cells.contains("STRIP2"));
    }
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

TEST(LhdFake2n, WireframePinAccess) {
  ph::Floorplan fp;
  fp.dbu = 1000;
  fp.die = {0, 0, 5000, 5000};
  fp.tracks = {
      {"X", "AP", 12, 200, 24},
      {"Y", "M2", 14, 175, 28}
  };
  const ph::Pin_access_layers layers{"AP", "M2", "C1"};
  for (const std::string profile : {"base", "single", "mixed", "renamed", "tall", "tracks", "sized", "sized_dual"}) {
    SCOPED_TRACE(profile);
    const bool dual = profile == "sized_dual";
    const auto source = dual ? "sized" : profile;
    const auto dir = root + source + "/";
    const auto tech = ph::read_lef({dir + "wireframe.tech.lef", dir + (dual ? "wireframe_dual.lef" : "wireframe.lef")});
    const ph::Signal_metal_rules rules(tech, fp);
    const auto library = timing(source);
    ASSERT_EQ(tech.macros.size(), library.cells.size());
    size_t folded = 0;
    for (const auto& [name, cell] : library.cells) {
      SCOPED_TRACE(name);
      const auto& m = tech.macros.at(name);
      const auto& site = tech.sites.at(m.site);
      const auto rows = std::llround(m.height / site.height);
      EXPECT_NEAR(m.width / site.width, std::round(m.width / site.width), 1e-9);
      EXPECT_NEAR(m.height / site.height, rows, 1e-9);
      EXPECT_NEAR(m.width * m.height, cell.area, 1e-9);
      EXPECT_EQ(m.pins.size(), cell.pins.size() + 2);
      folded += rows == 2;
      ph::Component inst{"u", name, Ann_place(1008, 1008, m.width * fp.dbu, m.height * fp.dbu)};
      inst.place.status = ph::Status::PLACED;
      for (auto orientation : {ph::Orientation::N, ph::Orientation::FS, ph::Orientation::FN, ph::Orientation::S}) {
        inst.place.orientation = orientation;
        for (const auto& [pin, signal] : cell.pins) {
          SCOPED_TRACE(pin);
          const auto& port = m.pins.at(pin);
          EXPECT_EQ(port.direction, signal.direction == "input" ? "INPUT" : "OUTPUT");
          EXPECT_EQ(port.use == "CLOCK", signal.clock);
          std::vector<ph::Shape> obstacles;
          for (const auto& [other, neighbour] : m.pins) {
            if (other == pin) {
              continue;
            }
            for (const auto& shape : neighbour.shapes) {
              const auto box = ph::placed_rect(m, inst.place, fp.dbu, shape.rect);
              obstacles.push_back({shape.layer, ph::snapped_dbu(box, 1e-6).value()});
            }
          }
          for (const auto& shape : port.shapes) {
            const auto box = ph::placed_rect(m, inst.place, fp.dbu, shape.rect);
            const ph::Shape landing{shape.layer, ph::snapped_dbu(box, 1e-6).value()};
            for (const auto& obstacle : obstacles) {
              EXPECT_TRUE(rules.spacing(landing, obstacle).legal);
            }
          }
          const auto access = ph::enumerate_pin_access(tech, fp, inst, pin, obstacles, rules, 100, layers);
          const auto tracks = profile == "tracks" ? 1 : signal.clock || signal.direction == "output" ? 4 : 3;
          ASSERT_EQ(access.points.size(), size_t(rows * tracks));
          for (const auto& point : access.points) {
            EXPECT_EQ(point.x % 24, 12);
            EXPECT_EQ(point.y % 28, 14);
          }
          // Occupying one escape must leave the other choices available.
          obstacles.push_back(access.points.front().escape);
          const auto retry = ph::enumerate_pin_access(tech, fp, inst, pin, obstacles, rules, 100, layers);
          EXPECT_EQ(retry.points.size() + 1, access.points.size());
        }
      }
    }
    if (dual) {
      EXPECT_GT(folded, 0u);
      EXPECT_LT(folded, library.cells.size());
    }
  }
}

// Each fake rule has to reach the checks: a rule that no check reads would test nothing.
TEST(LhdFake2n, EveryLayerIsUsableAndNoRuleIsLeftUnchecked) {
  for (const std::string profile : {"base", "single", "sized", "mixed", "renamed", "tall", "tracks"}) {
    SCOPED_TRACE(profile);
    const auto tech = ph::read_lef({root + profile + "/tech.lef"});
    ph::Floorplan fp;
    fp.dbu = 1000;
    fp.die = {0, 0, 10000, 10000};
    const ph::Signal_metal_rules rules(tech, fp);
    for (const auto& name : tech.routing_layers) {
      SCOPED_TRACE(name);
      EXPECT_TRUE(rules.clearance(name)) << rules.property_error(name);
      EXPECT_TRUE(rules.unchecked(name).empty()) << *rules.unchecked(name).begin();
    }
    for (const auto& [name, layer] : tech.cut_layers) {
      const auto unchecked = ph::unchecked_cut_rules(layer, fp.dbu, tech.routing_layers);
      EXPECT_TRUE(unchecked.empty()) << name << ": " << *unchecked.begin();
    }
    // Between each two metals, a via whose own pads or default wires meet every rule around its cut.
    for (size_t i = 0; i + 1 < tech.routing_layers.size(); ++i) {
      const std::array pair{tech.routing_layers[i], tech.routing_layers[i + 1]};
      const bool found = std::ranges::any_of(tech.vias, [&](const auto& v) {
        const auto shapes = ph::via_geometry(tech, fp, {v.first});
        return std::ranges::all_of(pair, [&](const auto& name) {
          return std::ranges::any_of(shapes, [&](const auto& s) {
            const bool h = tech.layers.at(name).direction == "HORIZONTAL";
            const auto pad = h ? s.rect.yh - s.rect.yl : s.rect.xh - s.rect.xl;
            return s.layer == name && ph::landing_reach(tech, fp.dbu, shapes, name, std::max(pad, tech.layers.at(name).width * double(fp.dbu)));
          });
        });
      });
      EXPECT_TRUE(found) << pair[0] << " " << pair[1];
    }
  }
}

TEST(LhdFake2n, FixedLanePortsMeetTheSharedMetalRules) {
  for (const std::string profile : {"base", "single", "mixed", "renamed", "tall", "tracks"}) {
    SCOPED_TRACE(profile);
    const auto dir = root + profile + "/";
    const auto tech = ph::read_lef({dir + "tech.lef"});
    const auto fp = ph::read_def(dir + "lane.def");
    const ph::Signal_metal_rules rules(tech, fp);
    for (const auto& layer : {"M4", "M5"}) {
      ASSERT_TRUE(rules.clearance(layer)) << rules.property_error(layer);
      EXPECT_EQ(rules.minimum_area_length(layer, 24, 24, 2), 100);
    }
    ASSERT_EQ(fp.terminals.size(), 3u);
    std::vector<ph::Shape> placed;
    for (const auto& pin : fp.terminals) {
      SCOPED_TRACE(pin.name);
      ASSERT_EQ(pin.shapes.size(), 1u);
      auto shape = pin.shapes.front();
      shape.rect = ph::orient_rect(shape.rect, 0, 0, pin.orientation).translated(pin.x, pin.y);
      const auto check = rules.rectangle(shape);
      EXPECT_TRUE(check.legal) << check.reason;
      EXPECT_TRUE(shape.rect.xl == fp.die.xl || shape.rect.xh == fp.die.xh);
      for (const auto& other : placed) {
        EXPECT_TRUE(rules.spacing(shape, other).legal);
      }
      placed.push_back(shape);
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

// Every function has the full ladder or the short one, wider and stronger at each step. The tables stay monotonic, and
// some strengths do not pay off.
TEST(LhdFake2n, SizedLadders) {
  const auto path = root + "sized/cells.lib";
  const auto library = timing("sized");
  std::map<std::string, std::map<int, const tm::Cell*>> functions;
  for (const auto& [name, cell] : library.cells) {
    if (const auto x = name.rfind("_X"); x != std::string::npos) {
      functions[name.substr(0, x)].emplace(std::stoi(name.substr(x + 2)), &cell);
    }
  }
  EXPECT_EQ(functions.size(), 88u);
  size_t slower = 0, steps = 0;
  for (const auto& [name, ladder] : functions) {
    SCOPED_TRACE(name);
    std::vector<int> strengths;
    double area = 0, limit = 0, last = 0;
    for (const auto& [strength, cell] : ladder) {
      strengths.push_back(strength);
      EXPECT_GT(cell->area, area);
      area = cell->area;
      for (const auto& [pin, signal] : cell->pins) {
        if (signal.direction != "output" || signal.arcs.empty()) {
          continue;
        }
        const auto& table = signal.arcs.front().delay[0].value();
        const auto at = [&](double slew, double load) { return table.lookup({.input_slew_ps = slew, .output_load_ff = load}); };
        for (const double load : {1., 4., 16.}) {
          EXPECT_LT(at(5, load), at(5, 1.5 * load));
          EXPECT_LT(at(5, load), at(40, load));
        }
        EXPECT_GT(*signal.max_capacitance_ff, limit * 1.05);
        if (last > 0) {
          ++steps;
          slower += at(12, 3. * strength) > last * 1.1;
        }
        limit = *signal.max_capacitance_ff;
        last = at(12, 3. * strength);
        break;
      }
    }
    const bool full = strengths == std::vector<int>{1, 2, 3, 4, 6, 8, 10, 12};
    EXPECT_TRUE(full || strengths == (std::vector<int>{1, 2, 4, 6, 8}));
  }
  EXPECT_GT(slower, steps / 20);
  EXPECT_LT(slower, steps / 3);

  // Four kinds of clock gate. The mapper drives the ones with an AND of the clock and the held enable.
  std::map<std::string, int> styles;
  for (const auto& [name, cell] : library.cells) {
    if (cell.clock_gate) {
      ++styles[cell.gate_style];
    }
  }
  EXPECT_EQ(styles, (std::map<std::string, int>{
                        {            "latch_negedge", 5},
                        {            "latch_posedge", 8},
                        {"latch_posedge_postcontrol", 5},
                        { "latch_posedge_precontrol", 5}
  }));
  const auto picks = lib::resolve_dff_cells(path);
  ASSERT_EQ(picks.icg_ladder.size(), 5u);
  EXPECT_EQ(picks.icg_ladder.front().name, "CG_X1");
  EXPECT_EQ(lib::scan_icg_cells(path).size(), 13u);
  EXPECT_FALSE(picks.areset_ladder[0].empty());
  EXPECT_FALSE(picks.areset_ladder[1].empty());
  EXPECT_FALSE(picks.latch_ladder[0][0].empty());
  EXPECT_FALSE(picks.latch_ladder[1][0].empty());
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
