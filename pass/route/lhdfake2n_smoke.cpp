// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <variant>
#include <vector>

#include "gtest/gtest.h"
#include "inou/lefdef/physical.hpp"
#include "pass/place/multirow.hpp"
#include "pass/route/route.hpp"
#include "pass/route/route_tech.hpp"

namespace {
namespace ph = livehd::physical;
namespace pl = livehd::placement;
namespace rt = livehd::routing;

std::string root(const std::string& profile) { return "tech/lhdfake2n/" + profile + "/"; }
std::vector<std::string> lefs(const std::string& profile) { return {root(profile) + "tech.lef", root(profile) + "cells.lef"}; }

TEST(LhdFake2n, AnchorBothSiteFamilies) {
  for (const std::string profile : {"mixed", "renamed"}) {
    SCOPED_TRACE(profile);
    const auto tech = ph::read_lef(lefs(profile));
    auto fp = ph::read_def(root(profile) + "lane.def");
    ASSERT_EQ(fp.rows.size(), 8u);
    ASSERT_EQ(fp.components.size(), 5u);
    for (auto& c : fp.components) {
      const auto& m = tech.macros.at(c.macro);
      c.place.width = std::llround(m.width * fp.dbu);
      c.place.height = std::llround(m.height * fp.dbu);
    }
    auto& buffer = fp.components[2];
    auto& flop = fp.components[3];
    ASSERT_NE(fp.rows[2].site, fp.rows[4].site);
    EXPECT_TRUE(pl::multirow_start_allowed(tech, fp, 2, buffer.macro, {}));
    EXPECT_FALSE(pl::multirow_start_allowed(tech, fp, 1, buffer.macro, {}));  // opposite rail phase
    EXPECT_FALSE(pl::multirow_start_allowed(tech, fp, 2, flop.macro, {}));    // same pitch, wrong site
    EXPECT_TRUE(pl::multirow_start_allowed(tech, fp, 4, flop.macro, {}));

    pl::Multirow_options options;
    options.occupancy.bins_x = options.occupancy.bins_y = 1;
    // Leave the right start row but replace its upper neighbour by another site of equal dimensions.
    auto broken = fp;
    broken.rows[5].site = fp.rows[0].site;
    EXPECT_THROW(pl::anchor_multirow_cells(tech, broken, options), pl::Multirow_failure);
    EXPECT_EQ(broken.components, fp.components);

    std::swap(buffer.place.y, flop.place.y);
    const auto report = pl::anchor_multirow_cells(tech, fp, options);
    ASSERT_EQ(report.anchors.size(), 2u);
    EXPECT_EQ(fp.components[3].place.y, 672);
    EXPECT_TRUE(fp.components[2].place.y == 336 || fp.components[2].place.y == 1008);
    pl::release_multirow_anchors(fp, report);
    EXPECT_EQ(fp.components[3].place.status, ph::Status::PLACED);
  }
}

// Legal sites for a whole frame: fixed cells stay, logic keeps out of the margin of a macro, and a repeater that the global router stood
// in the margin stays there, except next to the macro.
TEST(LhdFake2n, SeatsAFrameAroundAMacro) {
  auto def = [] {
    std::ifstream in(root("base") + "lane.def");
    return std::string(std::istreambuf_iterator<char>(in), {});
  }();
  const auto first = def.find("COMPONENTS 5"), last = def.find("END DESIGN");
  ASSERT_NE(first, std::string::npos);
  def.replace(first, last - first,
              "COMPONENTS 7 ;\n"
              "- macro BLOCK1 + FIXED ( 1920 336 ) N ;\n"
              "- flop FD + FIXED ( 0 336 ) N ;\n"
              "- repeater B17 + PLACED ( 1500 510 ) N ;\n"
              "- close B17 + PLACED ( 1800 660 ) N ;\n"
              "- left I32 + PLACED ( 1340 340 ) N ;\n"
              "- right I32 + PLACED ( 1342 340 ) N ;\n"
              "- under I32 + PLACED ( 100 330 ) N ;\n"
              "END COMPONENTS\nNETS 0 ;\nEND NETS\n");
  rt::Frame frame;
  frame.lefs = lefs("base");
  frame.lefs.push_back(testing::TempDir() + "/block.lef");
  std::ofstream(frame.lefs.back()) << "VERSION 5.8 ;\nMACRO BLOCK1\n CLASS BLOCK ;\n ORIGIN 0 0 ;\n SIZE 0.480 BY 0.672 ;\nEND BLOCK1\nEND LIBRARY\n";
  frame.input_def = testing::TempDir() + "/seats.def";
  std::ofstream(frame.input_def) << def;
  auto settings = rt::parse_settings({"--prelegal", "--macro-halo", "480,336"});
  ph::Floorplan legal;
  const auto stats = rt::legalize_frame(frame, settings, legal);
  EXPECT_EQ(stats.at("legalize_only_settled"), 5);
  EXPECT_EQ(stats.at("legalize_only_unsettled"), 0);
  std::map<std::string, std::pair<int64_t, int64_t>> at;
  for (const auto& c : legal.components) {
    at[c.name.str()] = {c.place.x, c.place.y};
  }
  EXPECT_EQ(at.size(), 7u);
  using Seat = std::pair<int64_t, int64_t>;
  EXPECT_EQ(at["flop"], Seat(0, 336));
  EXPECT_EQ(at["repeater"], Seat(1488, 504));
  EXPECT_EQ(at["close"], Seat(1632, 672));  // the quarter of the margin next to the macro starts at 1776
  EXPECT_EQ(at["left"], Seat(1248, 336));   // the margin starts at 1440
  EXPECT_EQ(at["right"], Seat(1344, 336));
  EXPECT_EQ(at["under"], Seat(96, 168)) << "the flop stands in its row";
  // Without a margin around macros the row decides alone.
  settings.macro_halo_x = settings.macro_halo_y = 0;
  rt::legalize_frame(frame, settings, legal);
  for (const auto& c : legal.components) {
    if (c.name.str() == "right") {
      EXPECT_EQ(c.place.x, 1392);
    }
  }
}

// Rows of two sites, one height: a cell wished in a row of the other site takes the nearest one of its own.
TEST(LhdFake2n, CellsStayInRowsOfTheirSite) {
  auto def = [] {
    std::ifstream in(root("mixed") + "lane.def");
    return std::string(std::istreambuf_iterator<char>(in), {});
  }();
  const auto move = [&](const std::string& from, const std::string& to) {
    ASSERT_NE(def.find(from), std::string::npos);
    def.replace(def.find(from), from.size(), to);
  };
  move("I32 + PLACED ( 192 168 ) FS", "I32 + PLACED ( 192 672 ) N");
  move("B17 + PLACED ( 1440 1176 ) FS", "B17 + PLACED ( 1440 840 ) FS");
  rt::Frame frame;
  frame.lefs = lefs("mixed");
  frame.input_def = testing::TempDir() + "/foreign.def";
  std::ofstream(frame.input_def) << def;
  const auto check = [](const ph::Floorplan& fp) {
    for (const auto& c : fp.components) {
      const auto row = std::ranges::find(fp.rows, c.place.y, &ph::Row::y);
      ASSERT_NE(row, fp.rows.end());
      EXPECT_EQ(row->site == "fern", c.macro.str() == "FD2") << c.name.str() << " at " << c.place.y;
    }
  };
  // All sites before the routing, and each when a net first needs it.
  ph::Floorplan legal, routed;
  const auto stats = rt::legalize_frame(frame, rt::parse_settings({"--prelegal"}), legal);
  EXPECT_EQ(stats.at("legalize_only_unsettled"), 0);
  check(legal);
  frame.output_def = testing::TempDir() + "/foreign_routed.def";
  const auto result = rt::route_frame(frame, rt::parse_settings({"--prelegal", "--verify"}), &routed);
  EXPECT_TRUE(result.findings.empty()) << result.stats;
  check(routed);
}

TEST(LhdFake2n, CutSelectionAndDetailedRoute) {
  for (const std::string profile : {"base", "mixed", "renamed"}) {
    SCOPED_TRACE(profile);
    const auto tech = ph::read_lef(lefs(profile));
    const auto stack = rt::derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; });
    ASSERT_EQ(stack.cuts.size(), 5u) << stack.blocked;
    EXPECT_TRUE(stack.notes.empty());
    EXPECT_TRUE(stack.metal_notes.empty()) << stack.metal_notes.front();
    EXPECT_EQ(stack.cuts[1].via, "hop23_pad");
    const auto& cross = stack.cuts[1].below;
    EXPECT_TRUE(cross.violated({0, 0, 10, 10}, {21, 0, 31, 10}, false));
    EXPECT_FALSE(cross.violated({0, 0, 10, 10}, {22, 0, 32, 10}, false));
    EXPECT_EQ(cross.stack, profile == "base");
    EXPECT_EQ(cross.violated({0, 0, 10, 10}, {9, 0, 19, 10}, true), profile != "base");
    EXPECT_TRUE(stack.cuts[2].below.stack);
    EXPECT_EQ(stack.cuts[2].via, "hop34_bar");
    EXPECT_EQ(stack.cuts[2].cuts, 2);
    // What the LEF58 rules of M3 and the cut layers ask of wires on tracks 32 apart.
    const auto& m3 = stack.layers[1];
    EXPECT_EQ(m3.e2e, 22);            // SAMEMASK table: a track has one mask
    EXPECT_EQ(m3.cs, 24);             // CORNERSPACING between two line ends ...
    EXPECT_EQ(m3.pad_end.apart, 16);  // ... and from a line end to the pad of hop23_pad, 2 wider than the wire
    EXPECT_EQ(m3.pad_pad.apart, 18);
    EXPECT_EQ(m3.ext, 18);                   // MINLENGTHWITHCUT 36 for a wire 12 wide
    EXPECT_GE(stack.layers[0].ext, 10);      // EOLENCLOSURE: 5 past a cut 10 long
    EXPECT_GE(stack.cuts[2].space, 24);      // KEEPOUTZONE between two bars
    EXPECT_GE(stack.layers.back().ext, 14);  // ENCLOSURETABLE: 9 past the cut of hop56

    rt::Frame frame;
    frame.lefs = lefs(profile);
    frame.input_def = root(profile) + "lane.def";
    frame.output_def = testing::TempDir() + "/" + profile + ".def";
    ph::Floorplan routed;
    const auto result = rt::route_frame(frame, rt::parse_settings({"--verify"}), &routed);
    ASSERT_EQ(routed.nets.size(), 8u);
    for (const auto& net : routed.nets) {
      EXPECT_FALSE(net.wires.empty()) << result.stats;
    }
    EXPECT_TRUE(result.findings.empty()) << result.stats;
    std::map<std::string, int> vias;
    const auto written = ph::read_def(frame.output_def);
    for (const auto& net : written.nets) {
      for (const auto& wire : net.wires) {
        for (const auto& path : wire.paths) {
          for (const auto& step : path.steps) {
            if (const auto* via = std::get_if<ph::Route_via>(&step)) {
              ++vias[via->name];
            }
          }
        }
      }
    }
    EXPECT_GT(vias["hop23_pad"], 0);
    EXPECT_GT(vias["hop34_bar"], 0);
    EXPECT_EQ(vias["hop23"], 0);
    EXPECT_EQ(vias["hop34"], 0);
  }
}
}  // namespace
