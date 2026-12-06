// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pass/route/route_tech.hpp"

#include <tuple>

#include "gtest/gtest.h"
#include "inou/lefdef/tech_profile.hpp"

using livehd::physical::Lef_via;
using livehd::physical::Technology;
using livehd::routing::derive_tech_stack;

namespace {
// The rules of ASAP7 M2 and M4 as its technology LEF states them, with the vias around them.
Technology asap7_like() {
  Technology t;
  t.sites["asap7sc7p5t"] = {0.054, 0.27, true};
  t.routing_layers = {"M1", "M2", "M3", "M4", "M5", "M6", "M7", "M8"};
  const auto metal = [&](const char* name, bool horizontal, double width, double pitch, double area) -> auto& {
    auto& l = t.layers[name];
    l.width = width;
    l.direction = horizontal ? "HORIZONTAL" : "VERTICAL";
    l.pitch_x = l.pitch_y = pitch;
    l.rules.loaded = true;
    l.rules.area = area;
    l.rules.spacing.push_back({width, {}, {}});
    return l.rules;
  };
  metal("M1", false, .018, .036, 0);
  for (const char* name : {"M2", "M3"}) {
    auto& r = metal(name, name[1] == '2', .018, .036, .000666);
    r.min_size.push_back({.037, .018});
    r.properties["LEF58_SPACING"] = {"SPACING 0.018 ENDOFLINE 0.025 WITHIN 0.02 ENDTOEND 0.031 PARALLELEDGE 0.025 WITHIN 0.02 ;"};
    r.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT 0.025 EXTENSION 0.0 0.0125 0.031 CORNERONLY ;"};
    r.properties["LEF58_CORNERSPACING"] = {"CORNERSPACING CONVEXCORNER WIDTH 0.0 SPACING 0.02 ;"};
  }
  for (const char* name : {"M4", "M5"}) {
    auto& r = metal(name, name[1] == '4', .024, .048, .002);
    r.properties["LEF58_SPACING"] = {"SPACING 0.024 ENDOFLINE 0.025 WITHIN 0.04 ENDTOEND 0.04 ;"};
    r.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT 0.025 EXTENSION 0.048 0.02425 0.048 CORNERONLY ;"};
    r.properties["LEF58_CORNERSPACING"] = {"CORNERSPACING CONVEXCORNER CORNERONLY 0.048 WIDTH 0.0 SPACING 0.04 ;"};
    r.parallel.push_back({
        {0, .025},
        {0},
        {{.024}, {.072}}
    });
    r.properties["LEF58_RECTONLY"] = {"RECTONLY ;"};
  }
  for (const char* name : {"M6", "M7"}) {
    auto& r = metal(name, name[1] == '6', .032, .064, .0021875);
    r.properties["LEF58_SPACING"] = {"SPACING 0.032 ENDOFLINE 0.0375 WITHIN 0.04 ENDTOEND 0.04 ;"};
    r.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT 0.05 EXTENSION 0.048 0.03225 0.048 CORNERONLY ;"};
    r.properties["LEF58_CORNERSPACING"] = {"CORNERSPACING CONVEXCORNER CORNERONLY 0.048 WIDTH 0.0 SPACING 0.04 ;"};
    r.parallel.push_back({
        {0, .033},
        {0},
        {{.032}, {.072}}
    });
  }
  metal("M8", true, .04, .08, 0);
  const auto via = [&](const char* name, const char* lower, const char* cut, const char* upper, double lx, double ly, double cx, double cy, double ux,
                       double uy, double spacing, bool table) {
    Lef_via v;
    v.is_default = true;
    v.shapes = {
        {lower, {-lx, -ly, lx, ly}},
        {upper, {-ux, -uy, ux, uy}},
        {  cut, {-cx, -cy, cx, cy}}
    };
    t.vias[name] = v;
    auto& c = t.cut_layers[cut];
    if (table) {
      c.properties["LEF58_CUTCLASS"] = {"CUTCLASS Vx WIDTH " + std::to_string(2 * cx) + " LENGTH " + std::to_string(2 * cy) + " ;"};
      c.properties["LEF58_SPACINGTABLE"] = {"SPACINGTABLE DEFAULT " + std::to_string(spacing) + " CUTCLASS Vx Vx - - ;"};
    } else {
      c.spacing = {spacing};
    }
  };
  via("VIA12", "M1", "V1", "M2", .009, .011, .009, .009, .014, .009, .018, false);
  via("VIA23", "M2", "V2", "M3", .014, .009, .009, .009, .009, .014, .018, false);
  via("VIA34", "M3", "V3", "M4", .009, .017, .009, .012, .020, .012, .034, true);
  via("VIA45", "M4", "V4", "M5", .023, .012, .012, .012, .012, .023, .034, true);
  via("VIA56", "M5", "V5", "M6", .012, .027, .012, .016, .023, .016, .034, true);
  via("VIA67", "M6", "V6", "M7", .027, .016, .016, .016, .016, .027, .034, true);
  via("VIA78", "M7", "V7", "M8", .016, .034, .016, .016, .034, .020, .034, true);
  return t;
}
}  // namespace

// The numbers the router used to carry as a table, measured with OpenROAD's checker on two-wire layouts, follow from
// the LEF: width, end-to-end, corner spacing, minimum length, extension past a via, spacing from wide metal.
TEST(RouteTech, Asap7LimitsMatchTheCalibratedTable) {
  const auto stack = derive_tech_stack(asap7_like(), 1000, [](const std::string&, bool) { return true; });
  EXPECT_EQ(stack.pin_layer, "M1");
  ASSERT_EQ(stack.layers.size(), 6u);  // the profile stops at M7
  const int expected[6][6] = {
      {18, 31, 20, 37, 19, 36},
      {18, 31, 20, 37, 19, 36},
      {24, 48, 40, 84, 23, 72},
      {24, 48, 40, 84, 27, 72},
      {32, 48, 40, 69, 27, 72},
      {32, 48, 40, 69, 27, 72}
  };
  for (size_t i = 0; i < 6; ++i) {
    const auto& l = stack.layers[i];
    EXPECT_EQ(l.name, std::string("M") + char('2' + i));
    EXPECT_EQ(l.horiz, i % 2 == 0) << l.name;
    const int got[6] = {l.w, l.e2e, l.cs, l.minlen, l.ext, l.wide};
    for (int k = 0; k < 6; ++k) {
      EXPECT_EQ(got[k], expected[i][k]) << l.name << " field " << k;
    }
    EXPECT_EQ(l.bump, 0) << l.name;                                      // the pads are as wide as the wires
    EXPECT_EQ(l.rect_only, l.name == "M4" || l.name == "M5") << l.name;  // the layers given LEF58_RECTONLY here
  }
  ASSERT_EQ(stack.cuts.size(), 6u);
  const int cuts[6][3] = {
      { 9,  9, 18},
      { 9,  9, 18},
      { 9, 12, 34},
      {12, 12, 34},
      {12, 16, 34},
      {16, 16, 34}
  };
  for (size_t k = 0; k < 6; ++k) {
    const auto& c = stack.cuts[k];
    EXPECT_EQ(c.via, "VIA" + std::to_string(k + 1) + std::to_string(k + 2));
    EXPECT_EQ(c.name, "V" + std::to_string(k + 1));
    EXPECT_EQ(c.hx, cuts[k][0]) << c.via;
    EXPECT_EQ(c.hy, cuts[k][1]) << c.via;
    EXPECT_EQ(c.space, cuts[k][2]) << c.via;
  }
  EXPECT_EQ(stack.cuts[0].lower_pad, (livehd::physical::Rect{-9, -11, 9, 11}));  // the landing on the M1 pin
}

TEST(RouteTech, WrongDirectionSpacingSeparatesWireEndsUnlessTheyAreEndOfLineEdges) {
  auto tech = asap7_like();
  auto& rules = tech.layers.at("M2").rules;
  rules.spacing.push_back({.05, {}, {}, livehd::physical::Wrong_direction_spacing{}});
  const auto e2e = [&] { return derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }).layers.at(0).e2e; };
  // Wire ends are wrong-direction edges: they keep the wrong-direction spacing along the track.
  EXPECT_EQ(e2e(), 50);
  // NONEOL exempts the 18 nm ends of default wires; the end-to-end rule of the layer remains.
  rules.spacing.back().wrong_direction->non_eol_width = .03;
  EXPECT_EQ(e2e(), 31);
}

TEST(RouteTech, MinimumCutEndsTheSingleCutStackBelowTheWideLayer) {
  auto tech = asap7_like();
  const auto stack = [&] { return derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }); };
  // Default M6 wires (32 nm) are wider than the rule width: every via up to M6 needs two cuts.
  tech.layers.at("M6").rules.minimum_cut.push_back({2, .03, "FROMBELOW"});
  const auto cut = stack();
  ASSERT_EQ(cut.layers.size(), 4u);
  EXPECT_EQ(cut.layers.back().name, "M5");
  EXPECT_EQ(cut.cuts.size(), 4u);
  EXPECT_EQ(cut.unused, (std::vector<std::string>{"M6", "M7"}));
  tech.layers.at("M6").rules.minimum_cut.front().width = .032;  // not wider than the rule width
  EXPECT_EQ(stack().layers.size(), 6u);
  // Without two routed layers below it there is nothing left to route on.
  tech.layers.at("M3").rules.minimum_cut.push_back({2, .01, ""});
  EXPECT_THROW(stack(), std::runtime_error);
}

TEST(RouteTech, WidthMapSelectsNamedNondefaultViaAtTheWidthBoundary) {
  auto tech = asap7_like();
  tech.vias["VIA23_MAP"] = tech.vias.at("VIA23");
  tech.vias.at("VIA23_MAP").is_default = false;
  tech.width_via_rules["V2"].push_back({
      {.018,  .05},
      {.017, .018},
      "VIA23_MAP", false, false
  });
  const auto stack = derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; });
  EXPECT_EQ(stack.cuts.at(1).via, "VIA23_MAP");
  tech.vias.erase("VIA23_MAP");
  EXPECT_THROW(derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }), std::runtime_error);
}

// The trimmed Sky130 LEF does not detect the profile (no tap cell): the stack is the LEF's, pins on li1, wires on met1 to met5.
TEST(RouteTech, Sky130StackComesFromTheLef) {
  const auto tech = livehd::physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  const auto stack = derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; });
  EXPECT_EQ(stack.pin_layer, "li1");
  EXPECT_EQ(stack.grid, 5);
  // met5 is left out: its via puts a 1.18 um pad on met4, whose tracks are 0.92 um apart.
  ASSERT_EQ(stack.layers.size(), 4u);
  EXPECT_EQ(stack.unused, std::vector<std::string>{"met5"});
  const auto& met1 = stack.layers[0];
  EXPECT_EQ(met1.name, "met1");
  EXPECT_TRUE(met1.horiz);
  EXPECT_EQ(met1.w, 140);
  EXPECT_EQ(met1.spacing, 140);
  EXPECT_EQ(met1.e2e, 140);
  EXPECT_EQ(met1.cs, 0);        // tracks 340 apart leave 200 between wires
  EXPECT_EQ(met1.minlen, 595);  // 0.083 um2 over 0.14, on the 5 nm grid
  EXPECT_EQ(met1.ext, 160);     // the met1 pad of M1M2_PR along the wire
  EXPECT_EQ(met1.bump, 60);     // and beside it: 130 against half a wire of 70
  EXPECT_EQ(met1.wide, 280);
  EXPECT_EQ(stack.layers[3].name, "met4");
  EXPECT_EQ(stack.layers[3].bump, 15);
  for (const auto& l : stack.layers) {
    EXPECT_FALSE(l.rect_only) << l.name;  // no LEF58_RECTONLY in Sky130
  }
  ASSERT_EQ(stack.cuts.size(), 4u);
  EXPECT_EQ(stack.cuts[0].via, "L1M1_PR");
  EXPECT_EQ(stack.cuts[0].name, "mcon");
  EXPECT_EQ(stack.cuts[0].hx, 85);
  EXPECT_EQ(stack.cuts[0].space, 190);
  EXPECT_EQ(stack.cuts[1].via, "M1M2_PR");
  EXPECT_EQ(stack.cuts[0].lower_pad, (livehd::physical::Rect{-85, -85, 85, 85}));
  // Only layers with tracks are routed.
  const auto three = derive_tech_stack(tech, 1000, [](const std::string& layer, bool) { return layer != "met4"; });
  EXPECT_EQ(three.layers.size(), 3u);
  EXPECT_TRUE(three.unused.empty());
}
// The sky130hd profile's routing policy states the stack the LEF gave without it: the same layers, cuts, rules and
// dropped top layer, with and without route.upper_wide_pads, and with a layer missing its tracks.
TEST(RouteTech, Sky130ProfileStackEqualsTheLefStack) {
  const auto lef = livehd::physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  auto profiled = lef;
  profiled.macros["sky130_fd_sc_hd__tapvpwrvgnd_1"];  // what detects the profile in the full library
  ASSERT_EQ(livehd::physical::detect_tech_profile(lef), nullptr);
  const auto* profile = livehd::physical::detect_tech_profile(profiled);
  ASSERT_NE(profile, nullptr);
  EXPECT_EQ(profile->name, "sky130hd");
  for (bool keep : {false, true}) {
    for (const char* missing : {"", "met4", "met5"}) {
      SCOPED_TRACE(std::string(keep ? "keep " : "drop ") + missing);
      const auto tracks = [&](const std::string& layer, bool) { return layer != missing; };
      const auto a = derive_tech_stack(lef, 1000, tracks, keep);
      const auto b = derive_tech_stack(profiled, 1000, tracks, keep);
      EXPECT_EQ(a.pin_layer, b.pin_layer);
      EXPECT_EQ(a.grid, b.grid);
      EXPECT_EQ(a.unused, b.unused);
      ASSERT_EQ(a.layers.size(), b.layers.size());
      for (size_t i = 0; i < a.layers.size(); ++i) {
        const auto &x = a.layers[i], &y = b.layers[i];
        EXPECT_EQ(x.name, y.name);
        EXPECT_EQ(std::tie(x.horiz, x.w, x.pitch, x.spacing, x.e2e, x.cs, x.minlen, x.ext, x.wide, x.bump),
                  std::tie(y.horiz, y.w, y.pitch, y.spacing, y.e2e, y.cs, y.minlen, y.ext, y.wide, y.bump))
            << x.name;
        EXPECT_EQ(x.width_spacing, y.width_spacing) << x.name;
      }
      ASSERT_EQ(a.cuts.size(), b.cuts.size());
      for (size_t k = 0; k < a.cuts.size(); ++k) {
        EXPECT_EQ(a.cuts[k].via, b.cuts[k].via);
        EXPECT_EQ(a.cuts[k].space, b.cuts[k].space);
      }
    }
  }
  // Without the wide-pad option met5 is left out; with it, met1 to met5 are routed.
  EXPECT_EQ(derive_tech_stack(profiled, 1000, [](const std::string&, bool) { return true; }).layers.size(), 4u);
  EXPECT_EQ(derive_tech_stack(profiled, 1000, [](const std::string&, bool) { return true; }, true).layers.size(), 5u);
}
