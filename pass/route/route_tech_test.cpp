// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "inou/lefdef/tests/policy.hpp"
#include "pass/route/route_tech.hpp"

#include <string>
#include <tuple>
#include <vector>

#include "gtest/gtest.h"
#include "inou/lefdef/tech_profile.hpp"

using livehd::physical::Lef_via;
using livehd::physical::Technology;
using livehd::routing::derive_tech_stack;

namespace {
// The rules of staggered M2 and M4 as its technology LEF states them, with the vias around them.
Technology staggered_like() {
  Technology t;
  t.policy = livehd::physical::parse_tech_policy(livehd::physical::fixture::staggered);
  t.sites["staggered_row"] = {0.054, 0.27, true};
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

TEST(RouteTech, RowPinAccessUsesReachableMetalAndEachRequiredPort) {
  auto tech = staggered_like();
  livehd::physical::Macro master;
  master.klass = "CORE";
  master.width = master.height = 1;
  auto& pin = master.pins["Y"];
  pin.shapes = {
      {"M5", {.20, .20, .28, .40}}
  };
  livehd::routing::Row_pin_access access(tech, {});
  EXPECT_TRUE(access.allows(master, {"Y"}));
  EXPECT_FALSE(access.allows(master, {"missing"}));

  auto top_only = tech;
  top_only.macros["upper"] = master;
  top_only.macros.at("upper").pins.at("Y").shapes.front().layer = "M8";
  EXPECT_TRUE(livehd::routing::Row_pin_access(top_only, {}).allows(top_only.macros.at("upper"), {"Y"}));
  EXPECT_EQ(derive_tech_stack(top_only, 1000, [](const auto&, bool) { return true; }, true).layers.back().name, "M8");
  // route.layers caps the stack: an M8-only pin is out of reach under M2:M7, an M5 pin still in reach.
  EXPECT_FALSE(livehd::routing::Row_pin_access(top_only, "M2:M7").allows(top_only.macros.at("upper"), {"Y"}));
  EXPECT_TRUE(livehd::routing::Row_pin_access(top_only, "M2:M8").allows(top_only.macros.at("upper"), {"Y"}));
  EXPECT_TRUE(livehd::routing::Row_pin_access(tech, "M2:M5").allows(master, {"Y"}));
  EXPECT_FALSE(livehd::routing::Row_pin_access(tech, "M2:M4").allows(master, {"Y"}));

  auto disconnected = tech;
  disconnected.vias.erase("VIA45");
  EXPECT_FALSE(livehd::routing::Row_pin_access(disconnected, {}).allows(master, {"Y"}));

  master.obstructions = pin.shapes;
  EXPECT_FALSE(access.allows(master, {"Y"}));
  pin.shapes.push_back({
      "M3", {.40, .20, .48, .40}
  });
  pin.ports = {
      {0, ""},
      {1, ""}
  };
  EXPECT_TRUE(access.allows(master, {"Y"}));
  pin.must_join_all_ports = true;
  EXPECT_FALSE(access.allows(master, {"Y"}));
  master.obstructions.clear();
  EXPECT_TRUE(access.allows(master, {"Y"}));
}

TEST(RouteTech, RowPinViaFitsAcrossAbuttingRectanglesAndClearsBothLandingsAndCut) {
  const auto tech = staggered_like();
  livehd::routing::Row_pin_access access(tech, {});
  livehd::physical::Macro master;
  master.klass = "CORE";
  master.width = master.height = 1;
  master.pins["A"].shapes = {
      {"M1", {.091, .089, .100, .111}},
      {"M1", {.100, .089, .109, .111}}
  };
  EXPECT_TRUE(access.allows(master, {"A"}));
  auto eol = tech;
  eol.layers.at("M2").rules.properties["LEF58_ENCLOSUREWITHEOL"] = {"ENCLOSUREWITHEOL .020 FROMBELOW ENCLOSURESPACING 0 .010 ;"};
  // The M2 wire can extend past the pad, while M1 must fit inside the pin.
  EXPECT_TRUE(livehd::routing::Row_pin_access(eol, {}).allows(master, {"A"}));
  eol.layers.at("M1").rules.properties["LEF58_ENCLOSUREWITHEOL"] = {"ENCLOSUREWITHEOL .020 FROMABOVE ENCLOSURESPACING 0 .010 ;"};
  EXPECT_FALSE(livehd::routing::Row_pin_access(eol, {}).allows(master, {"A"}));
  auto larger_landing = tech;
  larger_landing.cut_layers.at("V1").enclosure[0] = {.002, .006};
  livehd::routing::Row_pin_access enclosed(larger_landing, {});
  EXPECT_FALSE(enclosed.allows(master, {"A"}));
  auto wide = master;
  wide.pins["A"].shapes = {{"M1", {.089, .085, .111, .115}}};
  EXPECT_TRUE(enclosed.allows(wide, {"A"}));
  for (const auto layer : {"M1", "V1", "M2"}) {
    master.pins["VSS"].shapes = {
        {layer, {.090, .090, .110, .110}}
    };
    EXPECT_FALSE(access.allows(master, {"A"})) << layer;
  }
  master.pins.erase("VSS");
  master.pins["A"].shapes.pop_back();
  EXPECT_FALSE(access.allows(master, {"A"}));

  // The asymmetric via fits B only in a rotated row orientation. Both pins must fit in the same orientation.
  master.pins["A"].shapes = {
      {"M1", {.091, .089, .109, .111}}
  };
  master.pins["B"].shapes = {
      {"M1", {.389, .391, .411, .409}}
  };
  EXPECT_FALSE(access.allows(master, {"B"}));
  master.symmetry_r90 = true;
  EXPECT_TRUE(access.allows(master, {"B"}));
  EXPECT_FALSE(access.allows(master, {"A", "B"}));
}

// The numbers the router used to carry as a table, measured with OpenROAD's checker on two-wire layouts, follow from
// the LEF: width, end-to-end, corner spacing, minimum length, extension past a via, spacing from wide metal.
TEST(RouteTech, StaggeredLimitsMatchTheCalibratedTable) {
  const auto stack = derive_tech_stack(staggered_like(), 1000, [](const std::string& name, bool) { return name != "M8"; });
  EXPECT_EQ(stack.pin_layer, "M1");
  ASSERT_EQ(stack.layers.size(), 6u);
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
  auto tech = staggered_like();
  auto& rules = tech.layers.at("M2").rules;
  rules.spacing.push_back({.05, {}, {}, livehd::physical::Wrong_direction_spacing{}});
  const auto e2e = [&] { return derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }).layers.at(0).e2e; };
  // Wire ends are wrong-direction edges: they keep the wrong-direction spacing along the track.
  EXPECT_EQ(e2e(), 50);
  // NONEOL exempts the 18 nm ends of default wires; the end-to-end rule of the layer remains.
  rules.spacing.back().wrong_direction->non_eol_width = .03;
  EXPECT_EQ(e2e(), 31);
}

TEST(RouteTech, EolKeepoutForwardAndExactAlignedDistancesSeparateWireEnds) {
  auto tech = staggered_like();
  auto& rules = tech.layers.at("M2").rules;
  const auto e2e = [&] { return derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }).layers.at(0).e2e; };
  rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT 0.025 EXTENSION 0.0 0.0125 0.044;"};
  EXPECT_EQ(e2e(), 44);
  rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT 0.025 EXTENSION 0.0 0.0125 0.031 CORNERONLY EXCEPTFROM BACKEDGE EXACTALIGNED 0.052;"};
  EXPECT_EQ(e2e(), 52);
}

TEST(RouteTech, MinimumCutAtWidePinUsesTheSelectedClassAndItsCutCount) {
  auto tech = staggered_like();
  auto& metal = tech.layers.at("M1").rules;
  ASSERT_TRUE(
      livehd::physical::compile_lef58_metal_property(metal, "LEF58_MINIMUMCUT", "MINIMUMCUT CUTCLASS dot 2 CUTCLASS bar 3 WIDTH .020 WITHIN .05 FROMABOVE ;"));
  auto& classes = tech.cut_layers.at("V1").properties["LEF58_CUTCLASS"];
  classes = {"CUTCLASS dot WIDTH .018 CUTS 2 ; CUTCLASS bar WIDTH .018 LENGTH .024 ;"};
  livehd::physical::Macro master;
  master.klass = "CORE";
  master.width = master.height = 1;
  // The default wire is only .018 wide. The .022 pin triggers the rule during access.
  master.pins["A"].shapes = {
      {"M1", {.089, .085, .111, .115}}
  };
  EXPECT_TRUE(livehd::routing::Row_pin_access(tech, {}).allows(master, {"A"}));
  classes = {"CUTCLASS dot WIDTH .018 ; CUTCLASS bar WIDTH .018 LENGTH .024 ;"};
  EXPECT_FALSE(livehd::routing::Row_pin_access(tech, {}).allows(master, {"A"}));
}

TEST(RouteTech, MinimumCutEndsTheSingleCutStackBelowTheWideLayer) {
  auto tech = staggered_like();
  const auto stack = [&] { return derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }); };
  // Default M6 wires (32 nm) are wider than the rule width: every via up to M6 needs two cuts.
  tech.layers.at("M6").rules.minimum_cut.push_back({2, .03, "FROMBELOW"});
  const auto cut = stack();
  ASSERT_EQ(cut.layers.size(), 4u);
  EXPECT_EQ(cut.layers.back().name, "M5");
  EXPECT_EQ(cut.cuts.size(), 4u);
  EXPECT_EQ(cut.unused, (std::vector<std::string>{"M6", "M7", "M8"}));
  tech.layers.at("M6").rules.minimum_cut.front().width = .032;  // not wider than the rule width
  EXPECT_EQ(stack().layers.size(), 7u);
  // Without two routed layers below it there is nothing left to route on.
  tech.layers.at("M3").rules.minimum_cut.push_back({2, .01, ""});
  EXPECT_THROW(stack(), std::runtime_error);
}

TEST(RouteTech, CutClassOrientCutsAndMaxSpacingDecideTheVia) {
  auto tech = staggered_like();
  const auto stack = [&] { return derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }); };
  auto& v5 = tech.cut_layers.at("V5").properties;  // the cut of VIA56 is 24 x 32 nm, upright
  // ORIENT names the only direction the long side of the cut may have.
  v5["LEF58_CUTCLASS"] = {"CUTCLASS Vx WIDTH 0.024 LENGTH 0.032 CUTS 1 ORIENT HORIZONTAL ;"};
  auto cut = stack();
  EXPECT_EQ(cut.layers.back().name, "M5");
  EXPECT_EQ(cut.unused, (std::vector<std::string>{"M6", "M7", "M8"}));
  EXPECT_NE(cut.blocked.find("ORIENT"), std::string::npos) << cut.blocked;
  v5["LEF58_CUTCLASS"] = {"CUTCLASS Vx WIDTH 0.024 LENGTH 0.032 CUTS 1 ORIENT VERTICAL ;"};
  EXPECT_EQ(stack().layers.size(), 7u);
  EXPECT_TRUE(stack().blocked.empty());
  // A cut that is in no class of its layer is not a legal cut.
  v5["LEF58_CUTCLASS"] = {"CUTCLASS Vx WIDTH 0.024 LENGTH 0.036 ;"};
  EXPECT_EQ(stack().layers.back().name, "M5");
  // One cut of a class counts as its CUTS for MINIMUMCUT.
  v5["LEF58_CUTCLASS"] = {"CUTCLASS Vx WIDTH 0.024 LENGTH 0.032 ;"};
  tech.layers.at("M6").rules.minimum_cut.push_back({2, .03, "FROMBELOW"});
  EXPECT_EQ(stack().layers.back().name, "M5");
  v5["LEF58_CUTCLASS"] = {"CUTCLASS Vx WIDTH 0.024 LENGTH 0.032 CUTS 2 ;"};
  cut = stack();
  EXPECT_EQ(cut.layers.size(), 7u);
  EXPECT_EQ(cut.cuts.at(4).cuts, 2);
  tech.layers.at("M6").rules.minimum_cut.clear();
  // LEF58_MAXSPACING on the class of the one via of the layer: the via stays, marked for the count of lonely vias.
  v5["LEF58_MAXSPACING"] = {"MAXSPACING 0.3 CUTCLASS Vx ;"};
  cut = stack();
  ASSERT_EQ(cut.layers.size(), 7u);
  EXPECT_EQ(cut.cuts.at(4).lonely, 300);
  ASSERT_EQ(cut.notes.size(), 1u);
  EXPECT_NE(cut.notes.front().find("LEF58_MAXSPACING"), std::string::npos) << cut.notes.front();
  // A via of a class without the rule goes first.
  v5["LEF58_CUTCLASS"] = {"CUTCLASS Vx WIDTH 0.024 LENGTH 0.032 ; CUTCLASS Vs WIDTH 0.024 ;"};
  v5["LEF58_SPACINGTABLE"] = {"SPACINGTABLE DEFAULT 0.034 CUTCLASS Vx Vs Vx - - - - Vs - - - - ;"};
  tech.vias["VIA56_s"] = tech.vias.at("VIA56");
  tech.vias.at("VIA56_s").shapes.at(2).rect = {-.012, -.012, .012, .012};
  cut = stack();
  ASSERT_EQ(cut.layers.size(), 7u) << cut.blocked;
  EXPECT_EQ(cut.cuts.at(4).via, "VIA56_s");
  EXPECT_EQ(cut.cuts.at(4).lonely, 0);
  EXPECT_TRUE(cut.notes.empty());
}

TEST(RouteTech, CutSpacingTableWithAParallelRunHeaderSetsTheCutSpacing) {
  auto tech = staggered_like();
  const auto stack = [&] { return derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }); };
  ASSERT_EQ(stack().cuts.at(4).name, "V5");
  EXPECT_EQ(stack().cuts.at(4).space, 34);
  auto& v5 = tech.cut_layers.at("V5").properties;
  // No DEFAULT: the entries are the spacing without and with a parallel run, and the larger one keeps both.
  v5["LEF58_SPACINGTABLE"] = {"SPACINGTABLE PRL 0 MAXXY CUTCLASS Vx Vx 0.034 0.040 ;"};
  auto cut = stack();
  ASSERT_EQ(cut.layers.size(), 7u) << cut.blocked;
  EXPECT_EQ(cut.cuts.at(4).space, 40);
  // A table against the cut layer below is no spacing between the cuts of the layer: it is kept for the two vias.
  v5["LEF58_SPACINGTABLE"] = {"SPACINGTABLE DEFAULT 0.034 CUTCLASS Vx Vx - - ;", "SPACINGTABLE LAYER V4 CUTCLASS Vx Vx 0.040 0.050 ;"};
  cut = stack();
  EXPECT_EQ(cut.cuts.at(4).space, 34);
  ASSERT_TRUE(cut.cuts.at(4).below.other_nets);
  EXPECT_EQ(cut.cuts.at(4).below.other_nets->apart, 40);
  EXPECT_EQ(cut.cuts.at(4).below.other_nets->beside, 50);
  EXPECT_FALSE(cut.cuts.at(4).below.same_net);
}

TEST(RouteTech, InterLayerCutSpacingIsBetweenNeighbouringCutLayersOfTheStack) {
  using livehd::physical::Cut_spacing;
  const auto stack_of = [](const Technology& tech) { return derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }); };
  const auto refused = [&](const Technology& tech, const char* why) {
    try {
      stack_of(tech);
      ADD_FAILURE() << why;
    } catch (const std::runtime_error& e) {
      EXPECT_NE(std::string(e.what()).find(why), std::string::npos) << e.what();
    }
  };
  const char* const own = "SPACINGTABLE DEFAULT 0.034 CUTCLASS Vx Vx - - ;";
  {
    // No rule: no cut layer looks at the one below.
    const auto stack = stack_of(staggered_like());
    for (const auto& cut : stack.cuts) {
      EXPECT_TRUE(cut.below.empty()) << cut.name;
    }
  }
  {
    // The classic rule, on a layer without classes against one without: every pair, and no stacking without STACK.
    auto tech = staggered_like();
    tech.cut_layers.at("V2").qualified_spacing.push_back(Cut_spacing{.distance = .021, .other_layer = "V1"});
    auto stack = stack_of(tech);
    ASSERT_EQ(stack.cuts.at(1).name, "V2");
    EXPECT_EQ(stack.cuts.at(1).below.other_nets->apart, 21);
    EXPECT_EQ(stack.cuts.at(1).below.same_net->apart, 21);
    EXPECT_FALSE(stack.cuts.at(1).below.stack);
    EXPECT_TRUE(stack.cuts.at(0).below.empty());
    EXPECT_TRUE(stack.cuts.at(2).below.empty());
    EXPECT_TRUE(stack.notes.empty());
    tech.cut_layers.at("V2").qualified_spacing = {
        Cut_spacing{.distance = .021, .other_layer = "V1", .stack = true, .same_net = true}
    };
    stack = stack_of(tech);
    EXPECT_FALSE(stack.cuts.at(1).below.other_nets);
    EXPECT_EQ(stack.cuts.at(1).below.same_net->apart, 21);
    EXPECT_TRUE(stack.cuts.at(1).below.stack);
  }
  {
    // The spacing is that of the classes of the two default vias.
    auto tech = staggered_like();
    tech.cut_layers.at("V4").properties["LEF58_CUTCLASS"].push_back("CUTCLASS Wide WIDTH 0.048 ;");
    tech.cut_layers.at("V5").properties["LEF58_SPACINGTABLE"] = {own, "SPACINGTABLE SAMENET LAYER V4 NOSTACK CUTCLASS Vx Vx 0.036 0.044 Wide 0.060 0.080 ;"};
    const auto stack = stack_of(tech);
    EXPECT_FALSE(stack.cuts.at(4).below.other_nets);
    EXPECT_EQ(stack.cuts.at(4).below.same_net->apart, 36);
    EXPECT_EQ(stack.cuts.at(4).below.same_net->beside, 44);
    EXPECT_FALSE(stack.cuts.at(4).below.stack);
  }
  {
    // A table names the cut layer right below, nothing else; a class of its rows is one of that layer.
    auto tech = staggered_like();
    auto& v5 = tech.cut_layers.at("V5").properties["LEF58_SPACINGTABLE"];
    v5 = {own, "SPACINGTABLE LAYER V3 CUTCLASS Vx Vx 0.040 0.050 ;"};
    refused(tech, "V5 has a spacing table against V3, which is not the cut layer below it");
    v5 = {own, "SPACINGTABLE LAYER M5 CUTCLASS Vx Vx 0.040 0.050 ;"};
    refused(tech, "V5 has a spacing table against M5, which is not a cut layer");
    v5 = {own, "SPACINGTABLE LAYER V4 CUTCLASS Vx Vy 0.040 0.050 ;"};
    refused(tech, "names the cut class Vy, which V4 does not have");
    v5 = {own, "SPACINGTABLE LAYER V4 NOSTACK CUTCLASS Vx Vx 0.040 0.050 ;"};
    refused(tech, "NOSTACK needs SAMENET or SAMEMETAL");
  }
  {
    // WARNING: a classic rule against a metal, or a cut layer further down, is not enforced. It is reported.
    auto tech = staggered_like();
    tech.cut_layers.at("V2").qualified_spacing.push_back(Cut_spacing{.distance = .021, .other_layer = "M2"});
    auto stack = stack_of(tech);
    EXPECT_TRUE(stack.cuts.at(1).below.empty());
    ASSERT_EQ(stack.notes.size(), 1u);
    EXPECT_NE(stack.notes[0].find("V2: SPACING against M2"), std::string::npos) << stack.notes[0];
    tech.cut_layers.at("V2").qualified_spacing[0].other_layer = "V0";
    tech.cut_layers["V0"].spacing = {.018};
    stack = stack_of(tech);
    ASSERT_EQ(stack.notes.size(), 1u);
    EXPECT_NE(stack.notes[0].find("V2: SPACING against V0, which is not the cut layer below it"), std::string::npos) << stack.notes[0];
    // The cut layer under the pin metal has its cuts inside the cells: a rule of the pin via against it is left.
    tech.cut_layers.at("V2").qualified_spacing.clear();
    tech.cut_layers.at("V1").qualified_spacing.push_back(Cut_spacing{.distance = .021, .other_layer = "V0"});
    stack = stack_of(tech);
    EXPECT_TRUE(stack.cuts.at(0).below.empty());
    EXPECT_TRUE(stack.notes.empty());
  }
}

TEST(RouteTech, CutEnclosureLengthensTheWireUnderTheViaOrRulesTheViaOut) {
  auto tech = staggered_like();
  const auto stack = [&] { return derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; }); };
  const auto m5_ext = [&] {
    const auto s = stack();
    EXPECT_GT(s.layers.size(), 3u) << s.blocked;
    return s.layers.size() > 3 ? s.layers[3].ext : -1;
  };
  // VIA45: a 24 nm square cut under a 24 nm vertical M5 wire, whose pad runs 23 nm from the centre along the wire.
  auto& enclosure = tech.cut_layers.at("V4").properties["LEF58_ENCLOSURE"];
  ASSERT_EQ(stack().layers.at(3).name, "M5");
  ASSERT_EQ(m5_ext(), 27);  // the pad of VIA56 below the M5 wire
  // The wire supplies an overhang along its track.
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE HORIZONTAL 0.0 VERTICAL 0.02 ;"};
  EXPECT_EQ(m5_ext(), 32);
  EXPECT_EQ(stack().cuts.at(3).upper_reach, 32);
  {
    // END and SIDE are the short and the long edges of a rectangular cut: VIA34 has an upright 18 x 24 nm cut under
    // a horizontal M4 wire, whose pad runs 20 nm along it. A statement for vias of several cuts does not bind it.
    auto& v3 = tech.cut_layers.at("V3").properties["LEF58_ENCLOSURE"];
    v3 = {"ENCLOSURE CUTCLASS Vx ABOVE END 0.0 SIDE 0.02 ; ENCLOSURE CUTCLASS Vx ABOVE END 0.03 SIDE 0.03 EXTRACUT EXTRAONLY PRL 0.01 ;"};
    EXPECT_EQ(stack().cuts.at(2).upper_reach, 29);
    EXPECT_EQ(stack().layers.at(2).ext, 29);
    tech.cut_layers.at("V3").properties.erase("LEF58_ENCLOSURE");
  }
  // An overhang pair goes either way round: the larger one along the wire.
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.02 0.0 ;"};
  EXPECT_EQ(m5_ext(), 32);
  // A WIDTH statement binds wires of that width or more; the default wire keeps the statement without WIDTH.
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.0 ; ENCLOSURE CUTCLASS Vx ABOVE 0.03 0.03 WIDTH 0.05 EXCEPTEXTRACUT 0.1 EXACTPRL 0.02 ;"};
  EXPECT_EQ(m5_ext(), 27);
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.0 ; ENCLOSURE CUTCLASS Vx ABOVE 0.02 0.0 WIDTH 0.024 ;"};
  EXPECT_EQ(m5_ext(), 32);
  // PARALLEL binds a cut with a neighbour wire in reach. M5 wires keep 24 nm from this one.
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.0 ; ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.02 PARALLEL 0.01 WITHIN 0.024 ;"};
  EXPECT_EQ(m5_ext(), 27);
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.0 ; ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.02 PARALLEL 0.01 WITHIN 0.025 ;"};
  EXPECT_EQ(m5_ext(), 32);
  // The M4 metal overhangs the cut by 11 nm along its wire and by nothing across it. The exemption of the lower
  // metal needs its limit on both axes (the reference fits either), so only a limit of nothing is met here.
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.0 ; ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.02 PARALLEL 0.01 WITHIN 0.025 BELOWENCLOSURE 0.0 ;"};
  EXPECT_EQ(m5_ext(), 27);
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.0 ; ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.02 PARALLEL 0.01 WITHIN 0.025 BELOWENCLOSURE 0.011 ;"};
  EXPECT_EQ(m5_ext(), 32);
  // Metal beside the cut, which a default wire lacks, asked only of a cut with a neighbour wire in the window: the
  // via stays, on the condition that the window stays empty. It is measured from the via centre: the 12 nm half cut
  // and the 25 nm across, and along the wire the half cut less the 10 nm a neighbour has to run beside the cut.
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.0 ; ENCLOSURE CUTCLASS Vx ABOVE 0.005 0.005 PARALLEL 0.01 WITHIN 0.025 ;"};
  EXPECT_EQ(m5_ext(), 27);
  {
    const auto kept = stack();
    EXPECT_EQ(kept.cuts.at(3).via, "VIA45");
    EXPECT_EQ(kept.cuts.at(3).upper_keep_across, 37);
    EXPECT_EQ(kept.cuts.at(3).upper_keep_along, 2);
    EXPECT_EQ(kept.cuts.at(3).lower_keep_across, 0);
    EXPECT_TRUE(kept.cuts.at(3).keeps_neighbours_away());
    EXPECT_FALSE(kept.cuts.at(2).keeps_neighbours_away());
    EXPECT_TRUE(kept.notes.empty());
  }
  // HOLLOW frees the middle of a cut that bridges two shapes; a wire under the whole cut keeps the overhangs.
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.02 HOLLOW VERTICAL 0.004 ;"};
  EXPECT_EQ(m5_ext(), 32);
  // Metal beside the cut is what a default wire cannot add: the via is out and the stack ends below it.
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE HORIZONTAL 0.005 VERTICAL 0.0 ;"};
  auto cut = stack();
  EXPECT_EQ(cut.layers.back().name, "M4");
  EXPECT_NE(cut.blocked.find("VIA45"), std::string::npos) << cut.blocked;
  // So is a via under a statement the router has no model for.
  enclosure = {"ENCLOSURE CUTCLASS Vx ABOVE 0.0 0.0 CONCAVECORNERS 1 ;"};
  cut = stack();
  EXPECT_EQ(cut.layers.back().name, "M4");
  EXPECT_NE(cut.blocked.find("CONCAVECORNERS"), std::string::npos) << cut.blocked;
  // staggered states an EOL enclosure its own default via cannot meet beside the cut. The overhang toward the wire end
  // is kept (the pad has it), the rest is reported.
  enclosure.clear();
  tech.cut_layers.at("V4").properties.erase("LEF58_ENCLOSURE");
  tech.cut_layers.at("V5").properties["LEF58_ENCLOSURE"] = {"ENCLOSURE CUTCLASS Vx EOL 0.02425 0.011 0.011 ;"};
  cut = stack();
  ASSERT_EQ(cut.layers.size(), 7u) << cut.blocked;
  EXPECT_EQ(cut.layers.at(3).ext, 27);
  ASSERT_EQ(cut.notes.size(), 1u);
  EXPECT_NE(cut.notes.front().find("VIA56"), std::string::npos) << cut.notes.front();
  tech.cut_layers.at("V5").properties["LEF58_ENCLOSURE"] = {"ENCLOSURE CUTCLASS Vx EOL 0.02425 0.015 0.0 ;"};
  cut = stack();
  EXPECT_EQ(cut.layers.at(3).ext, 31);
  EXPECT_TRUE(cut.notes.empty());
}

TEST(RouteTech, CutLengthExtendsWireButMustFitFixedPin) {
  auto tech = staggered_like();
  tech.cut_layers.at("V1").properties["LEF58_CUTCLASS"] = {"CUTCLASS dot WIDTH .018 ;"};
  auto& wire = tech.layers.at("M2").rules;
  ASSERT_TRUE(livehd::physical::compile_lef58_metal_property(wire, "LEF58_MINLENGTHWITHCUT", "MINLENGTHWITHCUT .051 CUTCLASSLIST dot FROMBELOW ;"));
  const auto stack = derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; });
  ASSERT_FALSE(stack.cuts.empty()) << stack.blocked;
  EXPECT_EQ(stack.cuts.front().upper_reach, 26);
  livehd::physical::Macro master;
  master.klass = "CORE";
  master.width = master.height = 1;
  master.pins["A"].shapes = {
      {"M1", {.091, .089, .100, .111}},
      {"M1", {.100, .089, .109, .111}}
  };
  auto& pin = tech.layers.at("M1").rules;
  ASSERT_TRUE(livehd::physical::compile_lef58_metal_property(pin, "LEF58_MINLENGTHWITHCUT", "MINLENGTHWITHCUT .022 CUTCLASSLIST dot FROMABOVE ;"));
  EXPECT_TRUE(livehd::routing::Row_pin_access(tech, {}).allows(master, {"A"}));
  pin.min_length_with_cut.front().length = .023;
  EXPECT_FALSE(livehd::routing::Row_pin_access(tech, {}).allows(master, {"A"}));
}

TEST(RouteTech, MetalEolEnclosureExtendsOnlyTheMatchingViaEnd) {
  auto tech = staggered_like();
  auto& texts = tech.layers.at("M5").rules.properties["LEF58_ENCLOSUREWITHEOL"];
  texts = {"ENCLOSUREWITHEOL .02425 CUTCLASS Vx FROMBELOW ENCLOSURESPACING .020 .015 ENCLOSURESPACING .040 .020 ;",
           "ENCLOSUREWITHEOL .024 CUTCLASS Vx FROMABOVE ENCLOSURE .040 EXCEPTLINEENDSPACING .030 ;"};
  const auto stack = derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; });
  ASSERT_EQ(stack.layers.size(), 7u) << stack.blocked;
  EXPECT_EQ(stack.cuts.at(3).upper_reach, 32);
  EXPECT_EQ(stack.cuts.at(4).lower_reach, 0);
  EXPECT_EQ(stack.layers.at(3).ext, 32);
  EXPECT_TRUE(stack.notes.empty());
}

TEST(RouteTech, WidthMapSelectsNamedNondefaultViaAtTheWidthBoundary) {
  auto tech = staggered_like();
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

TEST(RouteTech, Sky130StackComesFromTheLef) {
  const auto tech = livehd::physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  const livehd::routing::Row_pin_access access(tech, {});
  EXPECT_TRUE(access.allows(tech.macros.at("sky130_fd_sc_hd__buf_1"), {"A", "X"}));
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
TEST(RouteTech, Sky130ProfileStackEqualsTheLefStack) {
  const auto lef = livehd::physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  auto profiled = lef;
  profiled.policy = livehd::physical::parse_tech_policy(livehd::physical::fixture::wide);
  ASSERT_EQ(livehd::physical::detect_tech_profile(lef), nullptr);
  const auto* profile = livehd::physical::detect_tech_profile(profiled);
  ASSERT_NE(profile, nullptr);
  EXPECT_EQ(profile->name, "wide");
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

TEST(RouteTech, PinGeometryAndConnectedTracksSelectTheStack) {
  auto tech = staggered_like();
  auto& cell = tech.macros["gate"];
  cell.klass = "CORE";
  cell.pins["in"] = {"INPUT", "SIGNAL", {{"M2", {0, 0, .05, .01}}}};
  cell.pins["power"] = {"INOUT", "POWER", {{"M1", {0, 0, 1, .1}}}};
  tech.macros["block"].klass = "BLOCK";
  tech.macros["block"].pins["in"].shapes = {{"M1", {0, 0, 1, 1}}};
  const auto all = [](const std::string&, bool) { return true; };
  // A tracked side layer has a via from M3 but no upward connection.
  tech.routing_layers.insert(tech.routing_layers.begin() + 3, "isolated");
  tech.layers["isolated"] = tech.layers.at("M4");
  auto& spur = tech.vias["spur"] = tech.vias.at("VIA34");
  for (auto& shape : spur.shapes) {
    if (shape.layer == "M4") {
      shape.layer = "isolated";
    }
  }
  const auto stack = derive_tech_stack(tech, 1000, all);
  EXPECT_EQ(stack.pin_layer, "M2");
  ASSERT_EQ(stack.layers.size(), 6u);
  EXPECT_EQ(stack.layers.front().name, "M3");
  EXPECT_EQ(stack.layers.back().name, "M8");
  EXPECT_EQ(stack.cuts.front().via, "VIA23");
  const auto bounded = derive_tech_stack(tech, 1000, all, false, "M4:M6");
  ASSERT_EQ(bounded.layers.size(), stack.layers.size());
  EXPECT_EQ(bounded.layers.at(bounded.first_signal).name, "M4");
  EXPECT_EQ(bounded.layers.at(bounded.signal_end - 1).name, "M6");
  EXPECT_EQ(derive_tech_stack(tech, 1000, all, false, "M1:M6").first_signal, 0);
  for (auto limits : {"M1:M3", "M6:M4", "M5:M5", "M2", "M3:missing", "isolated:isolated"}) {
    EXPECT_THROW(derive_tech_stack(tech, 1000, all, false, limits), std::runtime_error) << limits;
  }
  const auto partial = derive_tech_stack(tech, 1000, [](const std::string& layer, bool horizontal) { return layer != "M6" || !horizontal; });
  EXPECT_EQ(partial.layers.back().name, "M5");
  tech.vias.erase("VIA56");
  EXPECT_EQ(derive_tech_stack(tech, 1000, all).layers.back().name, "M5");
  tech.vias.erase("spur");
  tech.vias.erase("VIA34");
  EXPECT_THROW(derive_tech_stack(tech, 1000, all), std::runtime_error);
}

TEST(RouteTech, ProfileSignalLayersBoundTheDefaultStack) {
  const auto all = [](const std::string&, bool) { return true; };
  const auto profiled = derive_tech_stack(staggered_like(), 1000, all, true);
  EXPECT_EQ(profiled.layers.back().name, "M8");  // above the profile's M2:M7: geometry, not signal routing
  EXPECT_EQ(profiled.layers.at(profiled.signal_end - 1).name, "M7");
  auto bare = staggered_like();
  bare.policy.reset();
  bare.sites.clear();  // no profile: every connected layer carries signals
  const auto unbounded = derive_tech_stack(bare, 1000, all, true);
  EXPECT_EQ(unbounded.signal_end, int(unbounded.layers.size()));
  EXPECT_EQ(derive_tech_stack(staggered_like(), 1000, all, true, "M2:M8").signal_end, int(profiled.layers.size()));
}

TEST(RouteTech, SignalRoutingLayersFollowRouteLayersThenProfileThenCellPins) {
  using livehd::routing::signal_routing_layers;
  using Names = std::vector<std::string>;
  EXPECT_EQ(signal_routing_layers(staggered_like()), (Names{"M2", "M3", "M4", "M5", "M6", "M7"}));
  EXPECT_EQ(signal_routing_layers(staggered_like(), "M3:M5"), (Names{"M3", "M4", "M5"}));
  EXPECT_THROW(signal_routing_layers(staggered_like(), "M5:M3"), std::runtime_error);
  // No profile: a backside stack listed first stays out; the stack starts at the cell signal-pin metal.
  auto backside = staggered_like();
  backside.policy.reset();
  backside.sites.clear();
  backside.routing_layers.insert(backside.routing_layers.begin(), {"BM2", "BM1"});
  backside.layers["BM2"] = {.width = .1, .direction = "HORIZONTAL", .pitch_y = .2};
  backside.layers["BM1"] = {.width = .1, .direction = "VERTICAL", .pitch_x = .2};
  auto& cell = backside.macros["INV"];
  cell.klass = "CORE";
  cell.pins["A"] = {"INPUT", "SIGNAL", {{"M1", {0, 0, .018, .1}}}};
  cell.pins["VDD"] = {"INOUT", "POWER", {{"BM2", {0, 0, .2, .1}}}};
  EXPECT_EQ(signal_routing_layers(backside), (Names{"M1", "M2", "M3", "M4", "M5", "M6", "M7", "M8"}));
  EXPECT_EQ(signal_routing_layers(backside, "M2:M4"), (Names{"M2", "M3", "M4"}));
}

TEST(RouteTech, ViaPadFitUsesTheMergedPreferredDefTracks) {
  const auto tech = staggered_like();
  const auto all = [](const std::string&, bool) { return true; };
  std::vector<livehd::physical::Track> tracks = {
      {"Y", "M2", 18,  3, 96},
      {"Y", "M2", 66,  3, 96},
      {"Y", "M2", 18,  3, 96},
      {"X", "M2",  0, 20,  5}
  };
  const auto stack = derive_tech_stack(tech, 1000, all, false, {}, tracks);
  EXPECT_EQ(stack.layers.front().pitch, 48);
  EXPECT_EQ(stack.layers.front().tracks, (std::vector<int>{18, 66, 114, 162, 210, 258}));
  tracks.push_back({"Y", "M2", 19, 1, 96});
  EXPECT_THROW(derive_tech_stack(tech, 1000, all, false, {}, tracks), std::runtime_error);
}

TEST(RouteTech, DeepStackKeepsEightConnectedLayers) {
  auto tech = staggered_like();
  for (unsigned i = 8; i <= 10; ++i) {
    const auto upper = "M" + std::to_string(i + 1);
    tech.routing_layers.push_back(upper);
    tech.layers[upper] = tech.layers.at(i % 2 ? "M8" : "M7");
    auto via = tech.vias.at("VIA78");
    via.shapes[0].layer = "M" + std::to_string(i);
    via.shapes[1].layer = upper;
    via.shapes[2].layer = "cut" + std::to_string(i);
    tech.cut_layers[via.shapes[2].layer] = tech.cut_layers.at("V7");
    tech.vias["up" + std::to_string(i)] = std::move(via);
  }
  const auto stack = derive_tech_stack(tech, 1000, [](const auto&, bool) { return true; }, true);
  ASSERT_EQ(stack.layers.size(), 8u);
  EXPECT_EQ(stack.layers.front().name, "M2");
  EXPECT_EQ(stack.layers.back().name, "M9");
  EXPECT_EQ(stack.cuts.size(), stack.layers.size());
}
