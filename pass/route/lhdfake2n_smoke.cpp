// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <cmath>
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
