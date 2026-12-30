// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "routing_rules.hpp"

#include "cut_rules.hpp"
#include "gtest/gtest.h"

namespace livehd::physical {
namespace {
Technology technology() {
  Technology tech;
  tech.manufacturing_grid = .001;
  auto& layer = tech.layers["M2"];
  layer.width = .018;
  layer.rules.loaded = true;
  layer.rules.area = .000666;
  layer.rules.min_size = {
      {.037, .018}
  };
  layer.rules.spacing.push_back({.018, {}, {}});
  return tech;
}
Shape metal(double xl, double yl, double xh, double yh) {
  return {
      "M2", {xl, yl, xh, yh}
  };
}
}  // namespace
TEST(RoutingRules, MinimumLengthWithCutRequiresCompleteStatements) {
  Metal_rules rules;
  const std::string key = "LEF58_MINLENGTHWITHCUT";
  const std::string first = "MINLENGTHWITHCUT .04 FROMBELOW CUTCLASSLIST dot bar ; ";
  for (const char* bad : {"MINLENGTHWITHCUT .05 CUTCLASSLIST FROMABOVE ;", "MINLENGTHWITHCUT .05 CUTCLASSLIST dot ;",
                          "MINLENGTHWITHCUT .05 CUTCLASSLIST dot FROMABOVE FROMBELOW ;", "MINLENGTHWITHCUT .05 CUTCLASSLIST dot FROMABOVE WIDTH .02 ;",
                          "MINLENGTHWITHCUT -.05 CUTCLASSLIST dot FROMABOVE ;", "MINLENGTHWITHCUT .05 CUTCLASSLIST dot FROMABOVE"}) {
    EXPECT_FALSE(compile_lef58_metal_property(rules, key, first + bad)) << bad;
    EXPECT_TRUE(rules.min_length_with_cut.empty());
    EXPECT_TRUE(rules.modeled_properties.empty());
  }
  const auto text = first + "MINLENGTHWITHCUT .05 CUTCLASSLIST FROMABOVE dot ;";
  ASSERT_TRUE(compile_lef58_metal_property(rules, key, text));
  ASSERT_EQ(rules.min_length_with_cut.size(), 2u);
  EXPECT_TRUE(rules.min_length_with_cut.front().upper_landing);
  EXPECT_FALSE(rules.min_length_with_cut.back().upper_landing);
  EXPECT_FALSE(rules.min_length_with_cut.back().width);
  EXPECT_EQ(rules.modeled_properties.at(key).front(), text);
}
TEST(RoutingRules, MinimumLengthWithCutKeepsTheWireWidthRange) {
  Metal_rules rules;
  const std::string key = "LEF58_MINLENGTHWITHCUT";
  for (const char* bad : {"MINLENGTHWITHCUT .05 WIDTH CUTCLASSLIST dot FROMABOVE ;", "MINLENGTHWITHCUT .05 WIDTH .03 .02 CUTCLASSLIST dot FROMABOVE ;",
                          "MINLENGTHWITHCUT .05 WIDTH .02 .03 WIDTH .04 .05 CUTCLASSLIST dot FROMABOVE ;", "MINLENGTHWITHCUT .05 WIDTH .02 .03 dot FROMABOVE ;",
                          "MINLENGTHWITHCUT .05 WIDTH .02 .03 .04 FROMABOVE ;"}) {
    EXPECT_FALSE(compile_lef58_metal_property(rules, key, bad)) << bad;
    EXPECT_TRUE(rules.min_length_with_cut.empty());
  }
  // Both spellings of each keyword occur in technology files, and so does either order of the range and the side.
  ASSERT_TRUE(compile_lef58_metal_property(rules, key, R"(
    MINLENGHTWITHCUT 0.08 WIDTH 0.02 0.03
      CUTCLASSLIST dot FROMBELOW ;
    MINLENGHTWITHCUT 0.10 WIDHT 0.03 0.05
      CUTCLASSLIST dot bar FROMBELOW ;
    MINLENGTHWITHCUT 0.12 FROMABOVE WIDTH 0.05 0.05 CUTCLASSLIST bar ;
  )"));
  ASSERT_EQ(rules.min_length_with_cut.size(), 3u);
  const auto &narrow = rules.min_length_with_cut[0], &wide = rules.min_length_with_cut[1], &exact = rules.min_length_with_cut[2];
  EXPECT_EQ(narrow.width, (std::array<double, 2>{.02, .03}));
  EXPECT_EQ(narrow.classes, std::vector<std::string>{"dot"});
  EXPECT_EQ(wide.width, (std::array<double, 2>{.03, .05}));
  EXPECT_EQ(wide.classes, (std::vector<std::string>{"dot", "bar"}));
  EXPECT_TRUE(narrow.upper_landing && wide.upper_landing && !exact.upper_landing);
  EXPECT_EQ(exact.width, (std::array<double, 2>{.05, .05}));
}
TEST(RoutingRules, MinimumLengthWithCutReadsShorterStatements) {
  Metal_rules rules;
  const auto length = [&](const char* text, std::string_view cut_class, double width) {
    rules = {};
    EXPECT_TRUE(compile_lef58_metal_property(rules, "LEF58_MINLENGTHWITHCUT", text)) << text;
    return min_length_with_cut(rules, 1000, true, cut_class, width);
  };
  // One width is the smallest that the rule binds.
  const char* wide = "MINLENGTHWITHCUT .05 WIDTH .02 CUTCLASSLIST dot FROMBELOW ;";
  EXPECT_EQ(length(wide, "dot", 19), 0);
  EXPECT_EQ(length(wide, "dot", 20), 50);
  EXPECT_EQ(length(wide, "dot", 2000), 50);
  EXPECT_EQ(length(wide, "bar", 20), 0);
  // Without a list the rule binds every cut.
  for (const char* any : {"MINLENGTHWITHCUT .05 FROMBELOW ;", "MINLENGTHWITHCUT .05 WIDTH .02 .03 FROMBELOW ;", "MINLENGTHWITHCUT .05 FROMBELOW WIDTH .02 ;"}) {
    EXPECT_EQ(length(any, "bar", 20), 50) << any;
    EXPECT_EQ(length(any, {}, 20), 50) << any;
  }
  const char* listed = "MINLENGTHWITHCUT .05 CUTCLASS dot bar FROMBELOW ;";
  EXPECT_EQ(length(listed, "bar", 20), 50);
  EXPECT_EQ(length(listed, "disc", 20), 0);
}
TEST(RoutingRules, MalformedEnclosureWithEolKeepsLayerIneligible) {
  auto tech = technology();
  auto& texts = tech.layers.at("M2").rules.properties["LEF58_ENCLOSUREWITHEOL"];
  for (const char* bad : {"", "ENCLOSUREWITHEOL .03 ENCLOSURE .01 ;", "ENCLOSUREWITHEOL .03 ENCLOSURESPACING .05 ;",
                          "ENCLOSUREWITHEOL .03 FROMABOVE FROMBELOW ENCLOSURESPACING 0 .01 ;", "ENCLOSUREWITHEOL .03 ENCLOSURESPACING 0 -.01 ;",
                          "ENCLOSUREWITHEOL .03 ENCLOSURESPACING .02 .01 UNKNOWN ;"}) {
    texts = {"ENCLOSUREWITHEOL .03 ENCLOSURESPACING 0 .01 ;", bad};
    Signal_metal_rules rules(tech, Floorplan{});
    EXPECT_TRUE(rules.property_error("M2").contains("LEF58_ENCLOSUREWITHEOL")) << bad;
    EXPECT_FALSE(rules.clearance("M2")) << bad;
  }
}
TEST(RoutingRules, EnclosedAreaMeasuresConnectedVoidsAndExcludesOpenChannels) {
  std::vector<Rect> metal{
      {0, 0, 10,  2},
      {0, 8, 10, 10},
      {0, 2,  2,  8},
      {8, 2, 10,  8},
      {2, 2,  5,  5}
  };
  EXPECT_TRUE(small_enclosed_areas(metal, 27).empty());
  EXPECT_EQ(small_enclosed_areas(metal, 28), (std::vector<Rect>{
                                                 {2, 2, 8, 8}
  }));
  metal[1].xh = 7;
  EXPECT_TRUE(small_enclosed_areas(metal, 40).empty());
  // A degenerate rectangle is no metal: it must not move the frame that tells a channel open to the right from a hole.
  const std::vector<Rect> open{
      {50, 3, 50,  4},
      { 0, 0, 10,  2},
      { 0, 8, 10, 10},
      { 0, 2,  2,  8},
      { 2, 2,  5,  5}
  };
  EXPECT_TRUE(small_enclosed_areas(open, 1000).empty());
}
TEST(RoutingRules, ObstructionLayerOverridesApplyOnlyToTheirShape) {
  auto tech = technology();
  const auto wire = metal(0, 0, 100, 18);
  auto obs = metal(0, 23, 100, 103);
  tech.layers["M2"].rules.spacing.push_back({.040, {{.050, .100}}, {}});
  EXPECT_FALSE(check_metal_spacing(tech, 1000, wire, obs).legal);
  obs.obstruction_rule = {Obstruction_rule::spacing, 0};
  EXPECT_TRUE(check_metal_spacing(tech, 1000, wire, obs).legal);
  EXPECT_FALSE(check_metal_spacing(tech, 1000, metal(0, 20, 100, 25), obs).legal);
  obs.obstruction_rule = {Obstruction_rule::spacing, .006};
  EXPECT_FALSE(check_metal_spacing(tech, 1000, wire, obs).legal);
  obs.obstruction_rule = {Obstruction_rule::spacing, .005};
  EXPECT_TRUE(check_metal_spacing(tech, 1000, obs, wire).legal);
  obs.rect = {0, 38, 100, 118};
  obs.obstruction_rule = {};
  EXPECT_FALSE(check_metal_spacing(tech, 1000, wire, obs).legal);
  obs.obstruction_rule = {Obstruction_rule::design_rule_width, .020};
  EXPECT_TRUE(check_metal_spacing(tech, 1000, wire, obs).legal);
}
TEST(RoutingRules, FinalRouteChecksPinSpacingWidthAndOwnership) {
  auto tech = technology();
  tech.layers.at("M2").rules.spacing.push_back({.04, {{.05, .10}}, {}});
  auto& macro = tech.macros["inv"];
  macro.width = macro.height = .12;
  auto& shape = macro.pins["A"].shapes.emplace_back(Shape{
      "M2", {0, 0, .10, .018}
  });
  shape.obstruction_rule = {Obstruction_rule::design_rule_width, .06, false, 2, true};
  Floorplan fp;
  Ann_place location(0, 0, 120, 120);
  location.status = Status::PLACED;
  fp.components.push_back({"u", "inv", location});
  fp.nets.push_back({"pin_net", {{"u", "A"}}});
  fp.nets.push_back({"other"});
  auto& wire = fp.nets.back().wires.edit().emplace_back();
  auto& path = wire.paths.emplace_back();
  path.layer = "M2";
  const auto violations = [&](int y) {
    path.steps = {
        Route_point{  0, y},
        Route_point{100, y}
    };
    int count = 0;
    check_routed_pin_rules(tech, fp, [&](const Shape& offending, const std::string& net, const std::string& owner) {
      EXPECT_EQ(offending.layer, "M2");
      EXPECT_EQ(net, "other");
      EXPECT_EQ(owner, "pin_net");
      ++count;
    });
    return count;
  };
  EXPECT_EQ(violations(66), 1);  // 39 DBU clearance, 40 required for the effective width
  EXPECT_EQ(violations(67), 0);
  shape.obstruction_rule = {Obstruction_rule::spacing, 0, false, 2, true};
  EXPECT_EQ(violations(27), 1);  // touching a different-net pin shorts it even with SPACING 0
  EXPECT_EQ(violations(28), 0);
  fp.nets.back().connections.swap(fp.nets.front().connections);
  EXPECT_EQ(violations(20), 0);
}
TEST(RoutingRules, RectangleWidthAreaSizeAndManufacturingGrid) {
  auto tech = technology();
  EXPECT_TRUE(check_metal_rectangle(tech, 1000, metal(0, 0, 37, 18)).legal);
  EXPECT_TRUE(check_metal_rectangle(tech, 1000, metal(0, 0, 18, 37)).legal);
  EXPECT_EQ(check_metal_rectangle(tech, 1000, metal(0, 0, 100, 17)).reason, "minimum width");
  EXPECT_EQ(check_metal_rectangle(tech, 1000, metal(0, 0, 36, 18)).reason, "minimum area");
  EXPECT_EQ(check_metal_rectangle(tech, 1000, metal(0, 0, 30, 30)).reason, "minimum size");
  tech.layers["M2"].rules.max_width = .036;
  EXPECT_EQ(check_metal_rectangle(tech, 1000, metal(0, 0, 50, 37)).reason, "maximum width");
  tech.manufacturing_grid = .002;
  EXPECT_EQ(check_metal_rectangle(tech, 1000, metal(0, 0, 37, 18)).reason, "off manufacturing grid");
  EXPECT_TRUE(check_metal_rectangle(tech, 1000, metal(0, 0, 38, 18)).legal);
}
TEST(RoutingRules, SpacingTouchRangeAndConservativeCorners) {
  auto tech = technology();
  const auto a = metal(0, 0, 100, 18);
  EXPECT_FALSE(check_metal_spacing(tech, 1000, a, metal(0, 18, 100, 36)).legal);
  EXPECT_FALSE(check_metal_spacing(tech, 1000, a, metal(0, 35, 100, 53)).legal);
  EXPECT_TRUE(check_metal_spacing(tech, 1000, a, metal(0, 36, 100, 54)).legal);
  EXPECT_TRUE(check_metal_spacing(tech, 1000, a, metal(117, 35, 200, 53)).legal);
  tech.clearance_measure = Clearance_measure::max_xy;
  EXPECT_FALSE(check_metal_spacing(tech, 1000, a, metal(117, 35, 200, 53)).legal);
  EXPECT_TRUE(check_metal_spacing(tech, 1000, a, metal(118, 35, 200, 53)).legal);
  tech.layers["M2"].rules.spacing.push_back({
      .030, std::array{.036, .100},
       {}
  });
  EXPECT_TRUE(check_metal_spacing(tech, 1000, a, metal(0, 36, 100, 54)).legal);
  EXPECT_FALSE(check_metal_spacing(tech, 1000, a, metal(0, 36, 100, 72)).legal);
  EXPECT_TRUE(check_metal_spacing(tech, 1000, a, metal(0, 48, 100, 84)).legal);
}
TEST(RoutingRules, ExactCappedSourceContourPreservesRealSpacingAndExposedEnds) {
  auto tech = technology();
  tech.layers["M2"].rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT .01825 EXTENSION 0 0 .031 ;"};
  Floorplan frame;
  frame.dbu = 1000;
  const Signal_metal_rules rules(tech, frame);
  // Exact translated DFF QN contour: 18-wide stem, 50-wide outer caps.
  const auto stem = metal(44, 27, 62, 243), rail = metal(-100, 261, 200, 279);
  std::vector<Shape> pin{stem, metal(12, 225, 62, 243), metal(12, 27, 62, 45)};
  ASSERT_EQ(rules.spacing(stem, rail).reason, "LEF58 EOL keepout");
  for (const auto& piece : pin) {
    EXPECT_TRUE(rules.spacing_with_union(piece, rail, pin).legal);
    EXPECT_TRUE(rules.spacing_with_union(rail, piece, {}, pin).legal);
  }
  EXPECT_FALSE(rules.spacing_with_union(stem, metal(-100, 260, 200, 278), pin).legal);
  EXPECT_FALSE(rules.spacing_with_union(stem, rail, std::span<const Shape>(&stem, 1)).legal);
  EXPECT_FALSE(rules.spacing_with_union(stem, metal(-100, 240, 200, 258), pin).legal);
  auto missing = pin;
  missing.front().rect.xh = 61;
  EXPECT_EQ(rules.spacing_with_union(stem, rail, missing).reason, "invalid native metal union context");
  auto foreign_layer = pin;
  foreign_layer[1].layer = "M3";
  EXPECT_FALSE(rules.spacing_with_union(stem, rail, foreign_layer).legal);
  // Merely touching at a corner cannot supply a cap across the stem's end.
  const std::vector<Shape> corner{stem, metal(62, 243, 112, 261)};
  EXPECT_FALSE(rules.spacing_with_union(stem, rail, corner).legal);
  // Split cap pieces have exactly the same contour, independent of ordering.
  pin = {stem, metal(12, 225, 37, 243), metal(37, 225, 62, 243), metal(12, 27, 62, 45)};
  for (int order = 0; order != 2; ++order) {
    for (const auto& piece : pin) {
      EXPECT_TRUE(rules.spacing_with_union(piece, rail, pin).legal);
    }
    std::reverse(pin.begin(), pin.end());
  }
}

TEST(RoutingRules, UnionContourRetainsPartialEndsNotchesAndTrueCapEnds) {
  auto tech = technology();
  tech.layers["M2"].rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT .025 EXTENSION 0 0 .040 ;"};
  Floorplan frame;
  frame.dbu = 1000;
  const Signal_metal_rules rules(tech, frame);
  const auto stem = metal(0, 0, 20, 100);
  // A cap over only half the stem leaves a real 10-wide exposed end.
  const std::vector<Shape> partial{stem, metal(-30, 100, 10, 120)};
  EXPECT_FALSE(rules.spacing_with_union(stem, metal(15, 130, 45, 150), partial).legal);
  // The outward-open notch remains an exposed inner boundary, not a hull.
  const std::vector<Shape> notch{metal(0, 0, 40, 100), metal(60, 0, 100, 100), metal(0, 0, 100, 20)};
  EXPECT_FALSE(rules.spacing_with_union(notch.back(), metal(40, 39, 60, 59), notch).legal);
  // A true narrow cap end is still checked even though the stem end is hidden.
  const std::vector<Shape> cap{stem, metal(-30, 100, 50, 120)};
  EXPECT_FALSE(rules.spacing_with_union(cap.back(), metal(80, 100, 110, 120), cap).legal);
}
TEST(RoutingRules, ShortEdgeOfAPadBesideItsWireIsNoLineEndOnRequest) {
  auto tech = technology();
  tech.layers["M2"].rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT .025 EXTENSION 0 0 .040 ;"};
  const Signal_metal_rules rules(tech, {});
  // A pad 30 wide on a wire 20 wide: two edges 5 long face up, each between an outer and an inner corner.
  const auto wire = metal(0, 0, 20, 200), pad = metal(-5, 80, 25, 110);
  const std::vector<Shape> via{wire, pad};
  const auto above = metal(21, 130, 61, 330);  // too wide for a line end of its own
  EXPECT_FALSE(rules.spacing_with_union(pad, above, via).legal);
  EXPECT_TRUE(rules.spacing_with_union(pad, above, via, {}, false).legal);
  // The low end of a narrow wire looks at the pad.
  const auto over = metal(21, 130, 41, 330);
  EXPECT_FALSE(rules.spacing_with_union(pad, over, via, std::span(&over, 1), false).legal);
  // The end of the wire itself has two outer corners.
  EXPECT_FALSE(rules.spacing_with_union(wire, metal(0, 230, 20, 330), via, {}, false).legal);
  // Pieces of one end do not make it a step.
  const std::vector<Shape> split{metal(0, 0, 8, 200), metal(8, 0, 20, 200)};
  EXPECT_FALSE(rules.spacing_with_union(split.front(), metal(0, 230, 20, 330), split, {}, false).legal);
  EXPECT_FALSE(rules.spacing_with_union(split.back(), metal(0, 230, 20, 330), split, {}, false).legal);
}
TEST(RoutingRules, ParallelRunTableAndConditionalEolBound) {
  auto tech = technology();
  auto& rules = tech.layers["M2"].rules;
  rules.parallel.push_back({
      {           0,         .036},
      {           0,         .100},
      {{.018, .020}, {.024, .032}}
  });
  EXPECT_TRUE(check_metal_spacing(tech, 1000, metal(0, 0, 99, 36), metal(0, 60, 99, 96)).legal);
  EXPECT_FALSE(check_metal_spacing(tech, 1000, metal(0, 0, 100, 36), metal(0, 60, 100, 96)).legal);
  EXPECT_TRUE(check_metal_spacing(tech, 1000, metal(0, 0, 100, 36), metal(0, 68, 100, 104)).legal);
  rules.spacing.push_back({
      .040, {},
       Eol_spacing{.025, .020, std::array{.045, .020}, false}
  });
  EXPECT_FALSE(check_metal_spacing(tech, 1000, metal(0, 0, 100, 18), metal(0, 62, 100, 80)).legal);
  EXPECT_TRUE(check_metal_spacing(tech, 1000, metal(0, 0, 100, 18), metal(0, 63, 100, 81)).legal);
}
TEST(RoutingRules, EolWithinDistanceCannotBeIgnoredAtDiagonalSeparation) {
  auto tech = technology();
  tech.layers["M2"].rules.spacing.push_back({
      .018, {},
       Eol_spacing{.025, .040, {}, false}
  });
  const auto a = metal(0, 0, 100, 18);
  EXPECT_FALSE(check_metal_spacing(tech, 1000, a, metal(130, 35, 230, 53)).legal);
  EXPECT_TRUE(check_metal_spacing(tech, 1000, a, metal(140, 35, 240, 53)).legal);
}
TEST(RoutingRules, UnsupportedOrMalformedRulesFailClosed) {
  auto tech = technology();
  const auto a = metal(0, 0, 100, 18), b = metal(0, 100, 100, 118);
  tech.layers["M2"].rules.properties["LEF58_SPACING"] = {"SPACING .031 ENDOFLINE .025 ;"};
  EXPECT_FALSE(check_metal_rectangle(tech, 1000, a).legal);
  EXPECT_FALSE(check_metal_spacing(tech, 1000, a, b).legal);
  tech = technology();
  tech.layers["M2"].rules.min_step.push_back({.010});
  EXPECT_TRUE(check_metal_rectangle(tech, 1000, a).legal);
  tech.layers["M2"].rules.min_step.push_back({.020, {}, {}, {}, {}, 0});
  EXPECT_EQ(check_metal_rectangle(tech, 1000, a).reason, "minimum step");
  tech = technology();
  tech.layers["M2"].rules.parallel.push_back({
      {0},
      {0, .1},
      {{.018}}
  });
  EXPECT_FALSE(check_metal_spacing(tech, 1000, a, b).legal);
  EXPECT_FALSE(check_metal_rectangle(tech, 0, a).legal);
  EXPECT_FALSE(check_metal_rectangle(tech, 1000, metal(.5, 0, 100, 18)).legal);
  EXPECT_FALSE(check_metal_spacing(tech, 1000, a, {"M3", b.rect}).legal);
}
TEST(RoutingRules, CompiledAsap7ExtensionsRequireExplicitTracksAndWidths) {
  auto tech = technology();
  auto& layer = tech.layers["M2"];
  layer.direction = "HORIZONTAL";
  layer.rules.properties = {
      {           "LEF58_SPACING", {"SPACING .018 ENDOFLINE .025 WITHIN .02 ENDTOEND .031 PARALLELEDGE .025 WITHIN .02 ;"}},
      {        "LEF58_EOLKEEPOUT",                                 {"EOLKEEPOUT .025 EXTENSION 0 .0125 .031 CORNERONLY ;"}},
      {     "LEF58_CORNERSPACING",                                    {"CORNERSPACING CONVEXCORNER WIDTH 0 SPACING .02 ;"}},
      {        "LEF58_WIDTHTABLE",                                                          {"WIDTHTABLE .018 .09 .162 ;"}},
      {             "LEF58_PITCH",                                                    {"PITCH .036 FIRSTLASTPITCH .045 ;"}},
      {"LEF58_RIGHTWAYONGRIDONLY",                                                                {"RIGHTWAYONGRIDONLY ;"}},
      {          "LEF58_RECTONLY",                                                                          {"RECTONLY ;"}}
  };
  for (const auto& [name, text] : layer.rules.properties) {
    layer.rules.unsupported.insert("PROPERTY " + name);
  }
  Floorplan fp;
  fp.tracks = {
      {"Y", "M2",  9, 2, 270},
      {"Y", "M2", 45, 2, 270}
  };
  const Signal_metal_rules compiled(tech, fp);
  EXPECT_TRUE(compiled.rectangle(metal(0, 0, 100, 18)).legal);
  EXPECT_TRUE(compiled.rectangle(metal(0, 36, 100, 54)).legal);
  EXPECT_FALSE(compiled.rectangle(metal(0, 72, 100, 90)).legal);
  EXPECT_FALSE(compiled.rectangle(metal(0, 0, 100, 20)).legal);
  EXPECT_FALSE(compiled.rectangle(metal(0, 0, 18, 100)).legal);
  EXPECT_TRUE(compiled.spacing(metal(0, 0, 100, 18), metal(0, 36, 100, 54)).legal);
  EXPECT_FALSE(compiled.spacing(metal(0, 0, 100, 18), metal(130, 0, 230, 18)).legal);
  EXPECT_TRUE(compiled.spacing(metal(0, 0, 100, 18), metal(131, 0, 231, 18)).legal);
  EXPECT_FALSE(compiled.spacing(metal(0, 0, 100, 18), metal(130, 30, 230, 48)).legal);
  EXPECT_TRUE(compiled.spacing(metal(0, 0, 100, 18), metal(131, 30, 231, 48)).legal);
  EXPECT_FALSE(compiled.spacing(metal(0, 0, 100, 18), metal(119, 37, 219, 55)).legal);
  EXPECT_TRUE(compiled.spacing(metal(0, 0, 100, 18), metal(120, 37, 220, 55)).legal);
  EXPECT_FALSE(compiled.spacing(metal(0, 0, 100, 18), metal(0, 87.5, 100, 105.5)).legal);
  EXPECT_TRUE(compiled.spacing(metal(0, 0, 100, 18), metal(0, 87, 100, 105)).legal);
  // Import retains the original rules and still rejects them without compiling.
  EXPECT_FALSE(check_metal_rectangle(tech, 1000, metal(0, 0, 100, 18)).legal);
  fp.tracks.clear();
  EXPECT_FALSE(Signal_metal_rules(tech, fp).rectangle(metal(0, 0, 100, 18)).legal);
  fp.tracks = {
      {"Y", "M2", 9, 2, 270, 1}
  };
  EXPECT_FALSE(Signal_metal_rules(tech, fp).rectangle(metal(0, 0, 100, 18)).legal);
}
TEST(RoutingRules, UnknownLef58SuffixCannotBeSilentlyAccepted) {
  auto tech = technology();
  auto& rules = tech.layers["M2"].rules;
  const Shape shape = metal(0, 0, 100, 18);
  for (const auto& [text, legal] : std::vector<std::pair<std::string, bool>>{
           {"RECTONLY EXCEPTNONCOREPINS ;",  true},
           {       "RECTONLY ; RECTONLY ;",  true},
           {                    "RECTONLY", false},
           {        "RECTONLY SOMETIMES ;", false}
  }) {
    rules.properties["LEF58_RECTONLY"] = {text};
    EXPECT_EQ(Signal_metal_rules(tech, {}).rectangle(shape).legal, legal) << text;
  }
  rules.properties = {
      {"LEF58_WIDTHTABLE", {"WIDTHTABLE .018 .018 ;"}}
  };
  EXPECT_FALSE(Signal_metal_rules(tech, {}).rectangle(shape).legal);
}
TEST(RoutingRules, WidthCandidatesComeFromValidatedTechnology) {
  auto tech = technology();
  EXPECT_EQ(Signal_metal_rules(tech, {}).candidate_widths("M2"), (std::vector<int64_t>{18}));
  tech.layers["M2"].rules.properties["LEF58_WIDTHTABLE"] = {"WIDTHTABLE .018 .090 .162 ;"};
  EXPECT_EQ(Signal_metal_rules(tech, {}).candidate_widths("M2"), (std::vector<int64_t>{18, 90, 162}));
  EXPECT_TRUE(Signal_metal_rules(tech, {}).candidate_widths("absent").empty());
  tech.layers["M2"].rules.properties["LEF58_WIDTHTABLE"] = {"WIDTHTABLE .018 .018 ;"};
  EXPECT_TRUE(Signal_metal_rules(tech, {}).candidate_widths("M2").empty());
}
TEST(RoutingRules, QueryClearanceIncludesAllTableEntriesAndFailsForUnknownRules) {
  auto tech = technology();
  tech.layers["M2"].rules.parallel = {
      {{0, .036}, {0, .100}, {{.018, .020}, {.024, .032}}}
  };
  EXPECT_EQ(Signal_metal_rules(tech, {}).clearance("M2"), 32);
  tech.layers["M2"].rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT .025 EXTENSION 0 .0125 .031 CORNERONLY ;"};
  EXPECT_EQ(Signal_metal_rules(tech, {}).clearance("M2"), 69);
  tech.layers["M2"].rules.properties["LEF58_NEW_RULE"] = {"UNKNOWN ;"};
  EXPECT_FALSE(Signal_metal_rules(tech, {}).clearance("M2"));
}
TEST(RoutingRules, BoundaryBandsFollowTheDieOriginAndLayerDirection) {
  auto tech = technology();
  auto& layer = tech.layers.at("M2");
  layer.rules.properties["LEF58_BOUNDARYBLOCKAGE"] = {"BOUNDARYBLOCKAGE .0195 ;"};
  layer.rules.properties["LEF58_BOUNDARYEOLBLOCKAGE"] = {"BOUNDARYEOLBLOCKAGE .050 OFFSET .010 PARALLEL .030 WITHIN .020 SPACING .010 ;"};
  Floorplan fp;
  fp.die = {-100, -100, 500, 500};
  for (bool horizontal : {true, false}) {
    layer.direction = horizontal ? "HORIZONTAL" : "VERTICAL";
    const Signal_metal_rules rules(tech, fp);
    EXPECT_EQ(rules.clearance("M2"), 18);
    const auto legal = [&](double start, double end, double side) {
      return rules.rectangle(horizontal ? metal(start, side, end, side + 18) : metal(side, start, side + 18, end)).legal;
    };
    EXPECT_TRUE(legal(-100, -55, -80));  // crosses the band toward the die boundary
    EXPECT_FALSE(legal(-100, -55, -81));
    EXPECT_FALSE(legal(-89, -45, -80));  // wholly in the band
    EXPECT_FALSE(legal(-41, 0, -80));
    EXPECT_TRUE(legal(-40, 0, -80));
    EXPECT_TRUE(legal(0, 440, 462));
    EXPECT_FALSE(legal(0, 441, 462));
    EXPECT_TRUE(legal(0, 500, 462));
    EXPECT_FALSE(legal(0, 500, 463));
  }
}
TEST(RoutingRules, AreaExceptionsAndWidthPrecedenceUseTheFinalRectangle) {
  auto tech = technology();
  auto& r = tech.layers.at("M2").rules;
  r.properties["LEF58_AREA"] = {"AREA .0018 EXCEPTMINWIDTH .025 ; AREA .004 EXCEPTRECTANGLE ;"};
  const Signal_metal_rules narrow(tech, {});
  EXPECT_FALSE(narrow.rectangle(metal(0, 0, 99, 18)).legal);
  EXPECT_TRUE(narrow.rectangle(metal(0, 0, 100, 18)).legal);
  EXPECT_TRUE(narrow.rectangle(metal(0, 0, 25, 37)).legal);
  r.properties["LEF58_AREA"] = {"AREA .003 EXCEPTEDGELENGTH .050 .090 EXCEPTMINSIZE .025 .055 .018 .070 ;"};
  const Signal_metal_rules edges(tech, {});
  EXPECT_TRUE(edges.rectangle(metal(0, 0, 49, 18)).legal);
  EXPECT_FALSE(edges.rectangle(metal(0, 0, 50, 18)).legal);
  EXPECT_EQ(edges.minimum_area_length("M2", 18, 50, 4), 72);
  EXPECT_TRUE(edges.rectangle(metal(0, 0, 25, 55)).legal);
  r.area = .003;
  r.properties["LEF58_AREA"] = {"AREA .002 RECTWIDTH .030 ; AREA .0009 RECTWIDTH .018 ;"};
  const Signal_metal_rules widths(tech, {});
  EXPECT_TRUE(widths.rectangle(metal(0, 0, 50, 18)).legal);
  EXPECT_FALSE(widths.rectangle(metal(0, 0, 50, 19)).legal);
  EXPECT_TRUE(widths.rectangle(metal(0, 0, 70, 30)).legal);
  EXPECT_FALSE(widths.rectangle(metal(0, 0, 70, 31)).legal);
}
TEST(RoutingRules, EolKeepoutHonorsWidthRangeDirectionAndMultipleStatements) {
  auto tech = technology();
  auto& layer = tech.layers.at("M2");
  layer.direction = "HORIZONTAL";
  layer.rules.properties["LEF58_EOLKEEPOUT"]
      = {"EOLKEEPOUT .018 .021 WRONGWAYONLY EXTENSION 0 .003 .040 EXCEPTSAMEMETAL ; EOLKEEPOUT .012 EXTENSION 0 .007 .020 ;"};
  const Signal_metal_rules rules(tech, {});
  EXPECT_EQ(rules.clearance("M2"), 64);
  const auto target = metal(139, 0, 210, 50);
  EXPECT_TRUE(rules.spacing(metal(0, 0, 100, 17), target).legal);
  EXPECT_FALSE(rules.spacing(metal(0, 0, 100, 18), target).legal);
  EXPECT_TRUE(rules.spacing(metal(0, 0, 100, 21), target).legal);
  EXPECT_TRUE(rules.spacing(metal(0, 0, 18, 100), metal(0, 139, 50, 210)).legal);
  EXPECT_FALSE(rules.spacing(metal(0, 0, 100, 11), metal(119, 0, 210, 50)).legal);
}
TEST(RoutingRules, SignedExceptWithinExemptsAlignedButNotOffsetNeighbors) {
  auto tech = technology();
  tech.layers.at("M2").rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT .020 EXTENSION 0 .030 .040 EXCEPTWITHIN -.002 .010 ;"};
  const Signal_metal_rules rules(tech, {});
  const auto source = metal(0, 0, 100, 18);
  EXPECT_TRUE(rules.spacing(source, metal(120, 0, 220, 18)).legal);
  EXPECT_FALSE(rules.spacing(source, metal(120, 30, 220, 48)).legal);
  EXPECT_FALSE(rules.spacing(source, metal(120, -30, 220, -12)).legal);
}
TEST(RoutingRules, EolKeepoutConditionsOnUnseenContextKeepTheRuleActive) {
  auto tech = technology();
  auto& texts = tech.layers.at("M2").rules.properties["LEF58_EOLKEEPOUT"];
  const auto source = metal(0, 0, 100, 18), inside = metal(120, 22, 220, 40), outside = metal(141, 22, 241, 40);
  for (const std::string suffix :
       {"CLASS A", "CLASS A OTHERENDEOL", "CLASS A CORNERONLY", "CORNERONLY MASK 1", "CORNERONLY MASK 2 TWOSIDES SAMEMASK", "CORNERONLY DIFFMASK",
        "CORNERONLY SAMEMASK", "CORNERONLY EXCEPTSAMESIDEMETAL .01 .02 .03", "CORNERONLY EXCEPTNOOPPSIDEMETAL .01 .02 .03",
        "CORNERONLY EXCEPTLINEENDSPACING .02", "CORNERONLY EXCEPTLINEENDGAP", "CORNERONLY EOLWITHINCUT .01", "CORNERONLY EXCEPTEOLSPACING .03",
        "EXCEPTWITHIN .03 .04 CLASS A OTHERENDEOL CORNERONLY EXCEPTFROM BACKEDGE EXACTALIGNED .03 MASK 1 TWOSIDES SAMEMASK "
        "EXCEPTSAMESIDEMETAL .01 .02 .03 EXCEPTNOOPPSIDEMETAL .01 .02 .03 EXCEPTLINEENDGAP EOLWITHINCUT .01 EXCEPTEOLSPACING .03 EXCEPTSAMEMETAL"}) {
    texts = {"EOLKEEPOUT .020 EXTENSION 0 .010 .040 " + suffix + ";"};
    const Signal_metal_rules rules(tech, {});
    EXPECT_EQ(rules.property_error("M2"), "") << suffix;
    EXPECT_EQ(rules.spacing(source, inside).reason, "LEF58 EOL keepout") << suffix;
    EXPECT_TRUE(rules.spacing(source, outside).legal) << suffix;
  }
}
TEST(RoutingRules, EolKeepoutRejectsUnknownOrMalformedConditions) {
  auto tech = technology();
  auto& texts = tech.layers.at("M2").rules.properties["LEF58_EOLKEEPOUT"];
  for (const auto& [suffix, reason] : std::vector<std::pair<std::string, std::string>>{
           {                                     "NEWTHING ;",        "expected ; at 'NEWTHING'"},
           {                                               "",           "expected ; at the end"},
           {                                        "CLASS ;",          "expected a name at ';'"},
           {                         "EXCEPTFROM FRONTEDGE ;",      "expected ; at 'EXCEPTFROM'"},
           {                        "CORNERONLY EXCEPTFROM ;",        "expected BACKEDGE at ';'"},
           {                          "CORNERONLY MASK 1.5 ;", "expected a mask number at '1.5'"},
           {       "CORNERONLY EXCEPTSAMESIDEMETAL .01 .02 ;",                                ""},
           {"CORNERONLY EXCEPTFROM BACKEDGE FORWARDGAP .05 ;",          "unsupported FORWARDGAP"}
  }) {
    texts = {"EOLKEEPOUT .020 EXTENSION 0 .010 .040 " + suffix};
    const Signal_metal_rules rules(tech, {});
    EXPECT_TRUE(rules.property_error("M2").starts_with("LEF58_EOLKEEPOUT: ")) << suffix;
    EXPECT_TRUE(rules.property_error("M2").contains(reason)) << suffix << " gave " << rules.property_error("M2");
    EXPECT_FALSE(rules.clearance("M2")) << suffix;
  }
}
TEST(RoutingRules, EolKeepoutExceptFromExemptsOnlyNeighborsEnteringThroughThatEdge) {
  auto tech = technology();
  auto& texts = tech.layers.at("M2").rules.properties["LEF58_EOLKEEPOUT"];
  // Window around the right end of the source: x 90..140, y -30..48. The
  // neighbors are too wide to have an end-of-line edge of their own.
  const auto source = metal(0, 0, 100, 18);
  const auto front = metal(120, 38, 240, 68), back = metal(0, 38, 120, 68), side = metal(110, 38, 135, 138);
  const auto mirrored = metal(200, 0, 300, 18), mirrored_front = metal(60, 38, 180, 68);
  const auto legal = [&](const std::string& except, const Shape& end, const Shape& neighbor) {
    texts = {"EOLKEEPOUT .020 EXTENSION .010 .030 .040 CORNERONLY " + except + " ;"};
    return Signal_metal_rules(tech, {}).spacing(end, neighbor).legal;
  };
  for (const auto& neighbor : {front, back, side}) {
    EXPECT_FALSE(legal("", source, neighbor));
  }
  EXPECT_TRUE(legal("EXCEPTFROM FRONTEDGE", source, front));
  EXPECT_FALSE(legal("EXCEPTFROM FRONTEDGE", source, back));
  EXPECT_FALSE(legal("EXCEPTFROM FRONTEDGE", source, side));
  EXPECT_FALSE(legal("EXCEPTFROM BACKEDGE", source, front));
  EXPECT_TRUE(legal("EXCEPTFROM BACKEDGE", source, back));
  EXPECT_FALSE(legal("EXCEPTFROM BACKEDGE", source, side));
  // The left end of a wire looks the other way.
  EXPECT_TRUE(legal("EXCEPTFROM FRONTEDGE", mirrored, mirrored_front));
  EXPECT_FALSE(legal("EXCEPTFROM BACKEDGE", mirrored, mirrored_front));
  // A wire that sticks out in front but runs across still comes from the side.
  EXPECT_FALSE(legal("EXCEPTFROM FRONTEDGE", source, metal(120, 38, 145, 138)));
}
TEST(RoutingRules, EolKeepoutCombinesWrongWayAndExceptFromAcrossLines) {
  auto tech = technology();
  auto& layer = tech.layers.at("M2");
  layer.direction = "HORIZONTAL";
  layer.rules.properties["LEF58_EOLKEEPOUT"]
      = {"\n  EOLKEEPOUT .020 WRONGWAYONLY\n    EXTENSION .010 .030 .040\n    CORNERONLY EXCEPTFROM BACKEDGE ;\n"};
  const Signal_metal_rules rules(tech, {});
  EXPECT_EQ(rules.property_error("M2"), "");
  const auto source = metal(0, 0, 100, 18);
  EXPECT_EQ(rules.spacing(source, metal(120, 38, 240, 68)).reason, "LEF58 EOL keepout");
  EXPECT_TRUE(rules.spacing(source, metal(0, 38, 120, 68)).legal);
  // The same shapes turned by 90 degrees have their end edge along the preferred direction.
  EXPECT_TRUE(rules.spacing(metal(0, 0, 18, 100), metal(38, 120, 68, 240)).legal);
}
TEST(RoutingRules, EolKeepoutExactAlignedReplacesTheExtensionsForMatchingEnds) {
  auto tech = technology();
  auto& texts = tech.layers.at("M2").rules.properties["LEF58_EOLKEEPOUT"];
  const auto source = metal(0, 0, 100, 18);
  texts = {"EOLKEEPOUT .020 EXTENSION 0 .010 .040 CORNERONLY EXCEPTFROM BACKEDGE EXACTALIGNED .030 ;"};
  const Signal_metal_rules shorter(tech, {});
  EXPECT_FALSE(shorter.spacing(source, metal(129, 0, 229, 18)).legal);
  EXPECT_TRUE(shorter.spacing(source, metal(130, 0, 230, 18)).legal);
  EXPECT_FALSE(shorter.spacing(source, metal(130, 1, 230, 19)).legal);  // offset
  EXPECT_FALSE(shorter.spacing(source, metal(130, 0, 230, 17)).legal);  // narrower
  EXPECT_TRUE(shorter.spacing(metal(0, 0, 18, 100), metal(0, 130, 18, 230)).legal);
  // The aligned distance can also be the larger one, and the search radius covers it.
  texts = {"EOLKEEPOUT .020 EXTENSION 0 0 .020 CORNERONLY EXCEPTFROM BACKEDGE EXACTALIGNED .090 ;"};
  const Signal_metal_rules longer(tech, {});
  EXPECT_GE(*longer.clearance("M2"), 90);
  EXPECT_FALSE(longer.spacing(source, metal(189, 0, 289, 18)).legal);
  EXPECT_TRUE(longer.spacing(source, metal(190, 0, 290, 18)).legal);
  EXPECT_TRUE(longer.spacing(source, metal(150, 1, 250, 19)).legal);
}
TEST(RoutingRules, ExactAlignedUsesBothExposedContoursWhenEndsAreSplit) {
  auto tech = technology();
  tech.layers.at("M2").rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT .020 EXTENSION 0 .010 .040 CORNERONLY EXCEPTFROM BACKEDGE EXACTALIGNED .090 ;"};
  const Signal_metal_rules rules(tech, {});
  const std::vector<Shape> left{metal(0, 0, 100, 9), metal(0, 9, 100, 18)};
  for (const int gap : {89, 90}) {
    const std::vector<Shape> right{metal(100 + gap, 0, 200 + gap, 6), metal(100 + gap, 6, 200 + gap, 18)};
    for (const auto& a : left) {
      for (const auto& b : right) {
        EXPECT_EQ(rules.spacing_with_union(a, b, left, right).legal, gap >= 90);
      }
    }
  }
  // An aligned piece alone does not qualify when its neighbor makes the end wider.
  const std::vector<Shape> wide{metal(150, 0, 250, 18), metal(150, 18, 250, 30)};
  EXPECT_TRUE(rules.spacing_with_union(metal(0, 0, 100, 18), wide.front(), {}, wide).legal);
  tech.layers.at("M2").rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT .020 EXTENSION 0 .010 .040 CORNERONLY EXCEPTFROM BACKEDGE EXACTALIGNED .030 ;"};
  const Signal_metal_rules shorter(tech, {});
  EXPECT_TRUE(shorter.spacing_with_union(left.front(), metal(130, 0, 230, 18), left).legal);
  // Splitting the wire along its length also leaves the contour unchanged. The seam at x=135
  // lies inside the ordinary extension but contributes no corner.
  const auto source = metal(0, 0, 100, 18);
  const std::vector<Shape> split{metal(130, 0, 135, 18), metal(135, 0, 230, 18)};
  for (const auto& piece : split) {
    EXPECT_TRUE(shorter.spacing_with_union(source, piece, {}, split).legal);
    EXPECT_TRUE(shorter.spacing_with_union(piece, source, split).legal);
  }
  const std::vector<Shape> step{split.front(), metal(135, 0, 230, 24)};
  EXPECT_FALSE(shorter.spacing_with_union(source, step.back(), {}, step).legal);
}
TEST(RoutingRules, BadStatementsDoNotSilentlyDisableGeometryChecks) {
  auto tech = technology();
  auto& layer = tech.layers.at("M2");
  layer.direction = "HORIZONTAL";
  Floorplan fp;
  fp.die = {0, 0, 500, 500};
  for (const auto& [name, value] : std::vector<std::pair<std::string, std::string>>{
           {   "LEF58_BOUNDARYBLOCKAGE",                                                       "BOUNDARYBLOCKAGE -.1 ;"},
           {"LEF58_BOUNDARYOLDBLOCKAGE",                                             "BOUNDARYOLDBLOCKAGE .01 OFFSET ;"},
           {"LEF58_BOUNDARYEOLBLOCKAGE",                                                    "BOUNDARYEOLBLOCKAGE .01 ;"},
           {               "LEF58_AREA",                         "AREA .001 EXCEPTEDGELENGTH .02 ; AREA .002 UNKNOWN ;"},
           {         "LEF58_EOLKEEPOUT", "EOLKEEPOUT .018 EXTENSION 0 0 .020 ; EOLKEEPOUT .03 .02 EXTENSION 0 0 .040 ;"}
  }) {
    layer.rules.properties = {
        {name, {value}}
    };
    const Signal_metal_rules rules(tech, fp);
    EXPECT_FALSE(rules.clearance("M2")) << name;
    EXPECT_FALSE(rules.rectangle(metal(10, 10, 110, 30)).legal) << name;
  }
}
TEST(RoutingRules, EolKeepoutUsesBackwardSideForwardOrderAndBothDirections) {
  auto tech = technology();
  tech.layers["M2"].rules.spacing = {
      {.001, {}, {}}
  };
  tech.layers["M2"].rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT .025 EXTENSION .010 .005 .020 CORNERONLY ;"};
  const Signal_metal_rules rules(tech, {});
  const auto a = metal(0, 0, 100, 18), b = metal(95, 22, 130, 40), c = metal(95, 23, 130, 41);
  EXPECT_EQ(rules.spacing(a, b).reason, "LEF58 EOL keepout");
  EXPECT_EQ(rules.spacing(b, a).reason, "LEF58 EOL keepout");
  EXPECT_TRUE(rules.spacing(a, c).legal);
  // Rotation preserves the geometric rule; the spacing primitive does not
  // presume that an existing obstacle follows the preferred routing direction.
  EXPECT_FALSE(rules.spacing(metal(0, 0, 18, 100), metal(22, 95, 40, 130)).legal);
}
}  // namespace livehd::physical

namespace livehd::physical {
TEST(RoutingRules, ExistingSourceUsesEveryExactEolFootprintAndPreservesOtherChecks) {
  auto tech = technology();
  tech.layers.at("M2").rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT .01825 EXTENSION 0 0 .031 ;"};
  Floorplan fp;
  const auto source = metal(720, 3814, 738, 3836);
  const auto target = metal(63, 3771, 11925, 3789);
  const Signal_metal_rules rules(tech, fp);
  EXPECT_EQ(rules.spacing(source, target).reason, "LEF58 EOL keepout");
  std::vector<Rect> footprints;
  EXPECT_TRUE(rules
                  .spacing_with_existing_source(source, target,
                                                [&](const Rect& footprint) {
                                                  footprints.push_back(footprint);
                                                  return true;
                                                })
                  .legal);
  ASSERT_EQ(footprints.size(), 1);
  EXPECT_EQ(footprints.front(), (Rect{720, 3783, 738, 3789}));
  EXPECT_GT(*rules.clearance("M2"), 31);  // a query bound is not the directional influence
  EXPECT_FALSE(rules.spacing_with_existing_source(source, target, [](const Rect&) { return false; }).legal);
  // The callback cannot erase target-to-source EOL checks or ordinary spacing.
  EXPECT_FALSE(rules.spacing_with_existing_source(target, source, [](const Rect&) { return true; }).legal);
  bool called = false;
  EXPECT_FALSE(rules
                   .spacing_with_existing_source(source, metal(63, 3771, 11925, 3797),
                                                 [&](const Rect&) {
                                                   called = true;
                                                   return true;
                                                 })
                   .legal);
  EXPECT_FALSE(called);
  tech.layers.at("M2").rules.properties.at("LEF58_EOLKEEPOUT").push_back("EOLKEEPOUT .01825 EXTENSION 0 .010 .035 ;");
  const Signal_metal_rules two_rules(tech, fp);
  footprints.clear();
  EXPECT_FALSE(two_rules
                   .spacing_with_existing_source(source, target,
                                                 [&](const Rect& footprint) {
                                                   footprints.push_back(footprint);
                                                   return footprint.xl >= 720 && footprint.xh <= 738;
                                                 })
                   .legal);
  ASSERT_EQ(footprints.size(), 2);
  EXPECT_EQ(footprints.back(), (Rect{710, 3779, 748, 3789}));
}
}  // namespace livehd::physical

namespace livehd::physical {
namespace {
// One property on a horizontal layer of 18-wide wires whose other spacing is 1.
Signal_metal_rules with(const std::string& name, const std::string& text, const std::string& direction = "HORIZONTAL") {
  auto tech = technology();
  auto& layer = tech.layers.at("M2");
  layer.direction = direction;
  layer.rules.spacing = {
      {.001, {}, {}}
  };
  add_lef58_metal_property(layer.rules, name, text);
  Signal_metal_rules rules(tech, {});
  EXPECT_EQ(rules.unusable("M2"), "") << text;
  return rules;
}
// Smallest gap at which the rules accept a wire `right` moved this far beyond x = 100, tried both ways around.
int end_gap(const Signal_metal_rules& rules, const Shape& left, Shape right) {
  const auto start = right.rect;
  for (int gap = 1; gap < 200; ++gap) {
    right.rect.xl = start.xl + gap;
    right.rect.xh = start.xh + gap;
    const bool legal = rules.spacing(left, right).legal;
    EXPECT_EQ(legal, rules.spacing(right, left).legal);
    if (legal) {
      return gap;
    }
  }
  return 200;
}
const Shape wire = metal(0, 0, 100, 18), aligned = metal(100, 0, 300, 18), side = metal(100, -100, 118, 100), beside = metal(100, 40, 300, 58);
}  // namespace
TEST(RoutingRules, LineEndSpacingWithoutEndToEndHoldsForEveryFacingEdge) {
  const auto plain = with("LEF58_SPACING", "SPACING .030 ENDOFLINE .020 WITHIN .023 ;");
  EXPECT_EQ(end_gap(plain, wire, aligned), 30);
  EXPECT_EQ(end_gap(plain, wire, side), 30);
  EXPECT_EQ(end_gap(plain, wire, beside), 30);  // 22 away sideways, WITHIN 23
  EXPECT_EQ(end_gap(plain, wire, metal(100, 41, 300, 59)), 1);
  const auto both = with("LEF58_SPACING", "SPACING .030 ENDOFLINE .020 WITHIN .023 ENDTOEND .040 ;");
  EXPECT_EQ(end_gap(both, wire, aligned), 40);
  EXPECT_EQ(end_gap(both, wire, side), 30);
  EXPECT_EQ(end_gap(both, wire, beside), 1);
  // Cuts at one or both ends are not known here: the largest of the three distances holds.
  EXPECT_EQ(end_gap(with("LEF58_SPACING", "SPACING .030 ENDOFLINE .020 WITHIN .001 ENDTOEND .040 .044 .048 ;"), wire, aligned), 48);
  EXPECT_EQ(end_gap(with("LEF58_SPACING", "SPACING .030 ENDOFLINE .020 WITHIN .001 WITHCUT CUTCLASS dot .034 ;"), wire, side), 34);
}
TEST(RoutingRules, LineEndSpacingHonorsItsConditionsOnThePair) {
  const std::string start = "SPACING .030 ENDOFLINE .018 EXACTWIDTH ";
  const auto exact = with("LEF58_SPACING", start + "WITHIN .001 ;");
  EXPECT_EQ(end_gap(exact, wire, side), 30);
  EXPECT_EQ(end_gap(exact, metal(0, 0, 100, 17), metal(100, -100, 120, 100)), 1);
  const auto thin = with("LEF58_SPACING", start + "OPPOSITEWIDTH .025 WITHIN .001 ;");
  EXPECT_EQ(end_gap(thin, wire, side), 30);
  EXPECT_EQ(end_gap(thin, wire, metal(100, -100, 125, 100)), 1);
  const auto stub = with("LEF58_SPACING", start + "WITHIN .001 MAXLENGTH .099 ;");
  EXPECT_EQ(end_gap(stub, wire, metal(100, -100, 125, 100)), 1);
  EXPECT_EQ(end_gap(stub, metal(1, 0, 100, 18), metal(100, -100, 125, 100)), 30);
  const auto partial = with("LEF58_SPACING", start + "WITHIN .001 ENDPRLSPACING .036 PRL .006 ;");
  EXPECT_EQ(end_gap(partial, wire, metal(100, 12, 125, 100)), 36);
  EXPECT_EQ(end_gap(partial, wire, metal(100, 11, 125, 100)), 30);
  const auto pairs = with("LEF58_SPACING", start + "WITHIN .001 EXCEPTEXACTWIDTH .018 .018 ;");
  EXPECT_EQ(end_gap(pairs, wire, aligned), 1);
  EXPECT_EQ(end_gap(pairs, wire, side), 30);
  const auto wide_other = with("LEF58_SPACING", "SPACING .030 ENDOFLINE .020 WITHIN .001 ENDTOEND .040 EXTENSION .011 OTHERENDWIDTH .019 ;");
  EXPECT_EQ(end_gap(wide_other, wire, aligned), 40);
  EXPECT_EQ(end_gap(wide_other, wire, metal(100, 0, 300, 19)), 40);   // the 19-wide end still sees an 18-wide one
  EXPECT_EQ(end_gap(wide_other, wire, metal(100, 39, 300, 57)), 40);  // extended by 11 on each side
  EXPECT_EQ(end_gap(wide_other, wire, beside), 1);
  // The second distances are for ends that run along the preferred direction.
  const auto turned = "SPACING .030 ENDOFLINE .020 WRONGDIRSPACING .044 WITHIN .001 ;";
  EXPECT_EQ(end_gap(with("LEF58_SPACING", turned), wire, side), 30);
  EXPECT_EQ(end_gap(with("LEF58_SPACING", turned, "VERTICAL"), wire, side), 44);
  const auto perpendicular = with("LEF58_SPACING", "SPACING .030 EOLPERPENDICULAR .020 .025 ;");
  EXPECT_EQ(end_gap(perpendicular, wire, side), 30);
  EXPECT_EQ(end_gap(perpendicular, wire, metal(100, -100, 125, 100)), 1);
  EXPECT_EQ(end_gap(perpendicular, wire, aligned), 1);
}
TEST(RoutingRules, MaskRulesBindUnlessBothMasksAreKnownToDiffer) {
  for (const auto& [name, text] : std::vector<std::pair<std::string, std::string>>{
           {            "LEF58_SPACING",                                           "SPACING .030 SAMEMASK ;"},
           {            "LEF58_SPACING",                "SPACING .030 ENDOFLINE .020 WITHIN .001 SAMEMASK ;"},
           {       "LEF58_SPACINGTABLE",    "SPACINGTABLE PARALLELRUNLENGTH SAMEMASK .000 WIDTH .000 .030 ;"},
           {       "LEF58_SPACINGTABLE",                 "SPACINGTABLE TWOWIDTHS SAMEMASK WIDTH .000 .030 ;"},
           {"LEF58_EOLEXTENSIONSPACING", "EOLEXTENSIONSPACING .010 SAMEMASK ENDOFLINE .020 EXTENSION .010 ;"},
  }) {
    const auto rules = with(name, text);
    auto a = wire, b = aligned;
    EXPECT_EQ(end_gap(rules, a, b), 30) << text;
    a.obstruction_rule.mask = 1;
    EXPECT_EQ(end_gap(rules, a, b), 30) << text;
    b.obstruction_rule.mask = 1;
    EXPECT_EQ(end_gap(rules, a, b), 30) << text;
    b.obstruction_rule.mask = 2;
    EXPECT_EQ(end_gap(rules, a, b), 1) << text;
  }
  const auto second = with("LEF58_SPACINGTABLE", "SPACINGTABLE TWOWIDTHS MASK 2 WIDTH .000 .030 ;");
  auto a = wire;
  EXPECT_EQ(end_gap(second, a, aligned), 30);
  a.obstruction_rule.mask = 1;
  EXPECT_EQ(end_gap(second, a, aligned), 1);
}
TEST(RoutingRules, SpacingTablesSeparateSidesFromEnds) {
  // A table against the preferred direction is about the ends of wires along it, not about their sides.
  const auto ends = with("LEF58_SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH WRONGDIRECTION .000 WIDTH .000 .030 ;");
  EXPECT_EQ(end_gap(ends, wire, aligned), 30);
  EXPECT_EQ(end_gap(ends, wire, metal(100, 18, 300, 36)), 1);
  EXPECT_TRUE(ends.spacing(wire, metal(0, 20, 100, 38)).legal);
  const auto exempt = with("LEF58_SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH WRONGDIRECTION EXCEPTEOL .019 .000 WIDTH .000 .030 ;");
  EXPECT_EQ(end_gap(exempt, wire, aligned), 1);
  const auto sides = with("LEF58_SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH EXCEPTEOL .019 .000 WIDTH .000 .030 ;");
  EXPECT_EQ(end_gap(sides, wire, aligned), 1);
  EXPECT_FALSE(sides.spacing(wire, metal(0, 47, 100, 65)).legal);
  EXPECT_TRUE(sides.spacing(wire, metal(0, 48, 100, 66)).legal);
  // Gaps from 40 up to 50 are legal although the row of wide metal asks for 60.
  const auto window = with("LEF58_SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH .000 WIDTH .000 .020 WIDTH .040 EXCEPTWITHIN .040 .050 .060 ;");
  const auto strap = [](double gap) { return metal(0, 18 + gap, 100, 58 + gap); };
  for (const auto& [gap, legal] : std::vector<std::pair<double, bool>>{
           {39, false},
           {40,  true},
           {49,  true},
           {50, false},
           {59, false},
           {60,  true}
  }) {
    EXPECT_EQ(window.spacing(wire, strap(gap)).legal, legal) << gap;
  }
}
TEST(RoutingRules, RangeOfASecondWireNarrowsAClassicSpacing) {
  auto tech = technology();
  tech.layers.at("M2").rules.spacing.push_back({
      .050, std::array{.030, .060},
       {},
       {},
       std::array{.018, .020}
  });
  const auto apart = [&](double a, double b) { return check_metal_spacing(tech, 1000, metal(0, 0, 100, a), metal(0, a + 40, 100, a + 40 + b)).legal; };
  EXPECT_FALSE(apart(18, 30));
  EXPECT_FALSE(apart(30, 20));
  EXPECT_TRUE(apart(30, 30));
  EXPECT_TRUE(apart(18, 18));
}
TEST(RoutingRules, SpanTableAsksByExtentRunAndExactDistances) {
  const std::string head = "SPACINGTABLE DIRECTIONALSPANLENGTH ", rows = "PRL .000 .050 SPANLENGTH .000 .020 .024 SPANLENGTH .030 ";
  const auto across = [](const Signal_metal_rules& rules, double width, double gap, double run = 100) {
    return rules.spacing(wire, metal(100 - run, 18 + gap, 300, 18 + gap + width)).legal;
  };
  const auto plain = with("LEF58_SPACINGTABLE", head + rows + ".040 .044 ;");
  EXPECT_FALSE(across(plain, 18, 23));
  EXPECT_TRUE(across(plain, 18, 24));
  EXPECT_FALSE(across(plain, 18, 19, 50));
  EXPECT_TRUE(across(plain, 18, 20, 50));
  EXPECT_FALSE(across(plain, 31, 43));
  EXPECT_TRUE(across(plain, 31, 44));
  EXPECT_TRUE(across(plain, 18, 2, 0));  // no run beside each other, no rule
  EXPECT_EQ(end_gap(plain, wire, aligned), 1);
  const auto exact = with("LEF58_SPACINGTABLE", head + rows + "EXACTSPACING .032 .040 .044 ;");
  EXPECT_FALSE(across(exact, 31, 31));
  EXPECT_TRUE(across(exact, 31, 32));
  EXPECT_FALSE(across(exact, 31, 33));
  const auto minimum = with("LEF58_SPACINGTABLE", head + rows + "SPACINGTOMINSPAN .036 .040 .044 ;");
  EXPECT_FALSE(across(minimum, 31, 35));
  EXPECT_TRUE(across(minimum, 31, 36));
  const auto listed = with("LEF58_SPACINGTABLE", head + "EXACTSPANLENGTHSPACING .018 TO .031 .012 .014 " + rows + ".040 .044 ;");
  EXPECT_TRUE(across(listed, 31, 14));
  EXPECT_FALSE(across(listed, 31, 13));
  EXPECT_FALSE(across(listed, 32, 14));
  // The other table of the layer, along the wires, usually leaves line ends to their own rules.
  EXPECT_EQ(end_gap(with("LEF58_SPACINGTABLE", head + "WRONGDIRECTION PRL .000 SPANLENGTH .000 .030 ;"), wire, aligned), 30);
  EXPECT_EQ(end_gap(with("LEF58_SPACINGTABLE", head + "WRONGDIRECTION EXCEPTEOL .019 PRL .000 SPANLENGTH .000 EOLSPACING .034 .030 ;"), wire, aligned), 34);
  EXPECT_EQ(end_gap(with("LEF58_SPACINGTABLE", head + "WRONGDIRECTION EXCEPTEOL .019 PRL .000 SPANLENGTH .000 .030 ;"), wire, aligned), 1);
  // Such tables can be the only spacing of a layer.
  auto tech = technology();
  auto& layer = tech.layers.at("M2");
  layer.direction = "HORIZONTAL";
  layer.rules.spacing.clear();
  add_lef58_metal_property(layer.rules, "LEF58_SPACINGTABLE", head + rows + ".040 .044 ;");
  EXPECT_EQ(Signal_metal_rules(tech, {}).clearance("M2"), 44);
}
TEST(RoutingRules, EndsGrowBeforeTheirSpacingIsMeasured) {
  const std::string head = "EOLEXTENSIONSPACING .010 ", rows = "ENDOFLINE .019 EXTENSION .014 ENDOFLINE .025 EXTENSION .012 ENDTOEND .013 ;";
  const auto rules = with("LEF58_EOLEXTENSIONSPACING", head + rows);
  EXPECT_EQ(end_gap(rules, wire, aligned), 38);  // 14 + 10 + 14
  EXPECT_EQ(end_gap(rules, metal(0, 0, 100, 20), metal(100, 0, 300, 20)), 36);
  EXPECT_EQ(end_gap(rules, wire, side), 24);
  EXPECT_EQ(end_gap(rules, metal(0, 0, 100, 25), metal(100, -100, 125, 100)), 1);
  EXPECT_EQ(end_gap(rules, wire, metal(100, 24, 300, 42)), 36);  // 6 aside leaves 8 along
  EXPECT_EQ(end_gap(rules, wire, metal(100, 28, 300, 46)), 1);
  EXPECT_EQ(end_gap(with("LEF58_EOLEXTENSIONSPACING", head + "PARALLELONLY NONEOL " + rows), wire, aligned), 1);
  EXPECT_EQ(end_gap(with("LEF58_EOLEXTENSIONSPACING", head + "OTHERWIDTH .018 " + rows), wire, side), 1);
}
TEST(RoutingRules, CornerRulesFollowWidthEndsAndShape) {
  // Wide metal whose corner faces the corner of `other`, this far away along x and y.
  const auto legal = [](const Signal_metal_rules& rules, double dx, double dy, double width = 30) {
    return rules.spacing(metal(0, 0, 100, width), metal(100 + dx, width + dy, 200 + dx, width + dy + 40)).legal;
  };
  const auto box = with("LEF58_CORNERSPACING", "CORNERSPACING CONVEXCORNER CORNERONLY .010 WIDTH .020 SPACING .024 ;");
  EXPECT_FALSE(legal(box, 23, 9));
  EXPECT_TRUE(legal(box, 24, 9));
  EXPECT_TRUE(legal(box, 23, 10));
  const auto rows = with("LEF58_CORNERSPACING", "CORNERSPACING CONVEXCORNER WIDTH .020 SPACING .012 WIDTH .035 SPACING .024 ;");
  EXPECT_FALSE(legal(rows, 23, 23));  // the other shape is 40 wide
  EXPECT_TRUE(legal(rows, 24, 23));
  const auto narrow = [&](double gap) { return rows.spacing(metal(0, 0, 100, 30), metal(100 + gap, 30 + gap, 300, 48 + gap)).legal; };
  EXPECT_FALSE(narrow(11));
  EXPECT_TRUE(narrow(12));
  EXPECT_TRUE(rows.spacing(wire, metal(101, 19, 300, 37)).legal);  // both too narrow for any row
  const auto round = with("LEF58_CORNERSPACING", "CORNERSPACING CONVEXCORNER CORNERTOCORNER WIDTH .000 SPACING .025 ;");
  EXPECT_TRUE(legal(round, 15, 20));
  EXPECT_FALSE(legal(round, 15, 19));
  EXPECT_TRUE(legal(round, 0, 5));
  const auto no_ends = with("LEF58_CORNERSPACING", "CORNERSPACING CONVEXCORNER EXCEPTEOL .035 WIDTH .000 SPACING .020 ;");
  EXPECT_FALSE(legal(no_ends, 10, 10));  // the 40-wide end is no line end
  EXPECT_TRUE(no_ends.spacing(wire, metal(110, 28, 300, 46)).legal);
  const auto ends = with("LEF58_CORNERSPACING", "CORNERSPACING CONVEXCORNER EOLONLY .035 WIDTH .000 SPACING .020 ;");
  EXPECT_TRUE(legal(ends, 10, 10));
  EXPECT_FALSE(ends.spacing(wire, metal(110, 28, 300, 46)).legal);
}
TEST(RoutingRules, WidthAndSpanTablesDependOnTheDirection) {
  auto tech = technology();
  auto& layer = tech.layers.at("M2");
  layer.direction = "HORIZONTAL";
  layer.width = .012;
  layer.rules.area = 0;
  layer.rules.min_size.clear();
  add_lef58_metal_property(layer.rules, "LEF58_WIDTHTABLE", "WIDTHTABLE .012 .018 .030 ; WIDTHTABLE .016 .024 WRONGDIRECTION ;");
  const Signal_metal_rules widths(tech, {});
  const auto legal = [](const Signal_metal_rules& rules, double x, double y) { return rules.rectangle(metal(0, 0, x, y)).legal; };
  EXPECT_TRUE(legal(widths, 100, 12));
  EXPECT_FALSE(legal(widths, 100, 16));
  EXPECT_FALSE(legal(widths, 100, 29));
  EXPECT_TRUE(legal(widths, 100, 31));  // the last width is a minimum
  EXPECT_TRUE(legal(widths, 16, 100));
  EXPECT_FALSE(legal(widths, 18, 100));
  EXPECT_TRUE(legal(widths, 18, 18));
  EXPECT_TRUE(legal(widths, 16, 16));
  EXPECT_FALSE(legal(widths, 14, 14));
  EXPECT_EQ(widths.candidate_widths("M2"), (std::vector<int64_t>{12, 18, 30}));

  layer.rules.properties.clear();
  layer.rules.unsupported.clear();
  add_lef58_metal_property(layer.rules, "LEF58_SPANLENGTHTABLE",
                           "SPANLENGTHTABLE .012 .018 ; SPANLENGTHTABLE .040 .060 .090 WRONGDIRECTION OTHERSPAN .012 MINSPANLENGTH .050 ;");
  const Signal_metal_rules spans(tech, {});
  EXPECT_TRUE(legal(spans, 40, 18));
  EXPECT_FALSE(legal(spans, 50, 18));
  EXPECT_TRUE(legal(spans, 100, 18));
  EXPECT_FALSE(legal(spans, 49, 12));
  EXPECT_TRUE(legal(spans, 50, 12));
  EXPECT_FALSE(legal(spans, 100, 13));
  EXPECT_EQ(spans.wire_length("M2", 18, 41, 2), 60);
  EXPECT_EQ(spans.wire_length("M2", 18, 41, 2, true), 90);  // 62 to 88 is illegal
  EXPECT_EQ(spans.wire_length("M2", 12, 12, 2), 40);
  EXPECT_EQ(spans.wire_length("M2", 12, 12, 2, true), 50);

  // A single table holds along both directions.
  layer.rules.properties.clear();
  add_lef58_metal_property(layer.rules, "LEF58_SPANLENGTHTABLE", "SPANLENGTHTABLE .012 .018 .080 ;");
  const Signal_metal_rules one(tech, {});
  EXPECT_FALSE(legal(one, 79, 12));
  EXPECT_TRUE(legal(one, 80, 12));
}
// 24 by 48 units at 2000 units per micron are exactly this area, but the product in floating point is a little more.
TEST(RoutingRules, AnExactMinimumAreaIsNotRoundedUp) {
  const double area = .000288 * 2000 * 2000;
  ASSERT_GT(area, 24 * 48);
  EXPECT_EQ(min_area_half_length(24, area, 1), 24);
  EXPECT_EQ(min_area_half_length(24, area + .1, 1), 25);
}
TEST(RoutingRules, WireLengthMeetsEveryRuleOnTheLength) {
  auto tech = technology();
  auto& layer = tech.layers.at("M2");
  layer.direction = "HORIZONTAL";
  EXPECT_EQ(Signal_metal_rules(tech, {}).wire_length("M2", 18, 0, 2), 38);  // area 666, size 37
  add_lef58_metal_property(layer.rules, "LEF58_MINSIZE", "MINSIZE .018 .045 .020 .030 ;");
  EXPECT_EQ(Signal_metal_rules(tech, {}).wire_length("M2", 18, 0, 2), 46);
  EXPECT_EQ(Signal_metal_rules(tech, {}).wire_length("M2", 20, 0, 2), 38);
  EXPECT_FALSE(Signal_metal_rules(tech, {}).rectangle(metal(0, 0, 44, 18)).legal);
  add_lef58_metal_property(layer.rules, "LEF58_MINSTEP", "MINSTEP .020 MAXEDGES 1 MINADJACENTLENGTH .050 ;");
  EXPECT_EQ(Signal_metal_rules(tech, {}).wire_length("M2", 18, 0, 2), 50);
  EXPECT_EQ(Signal_metal_rules(tech, {}).wire_length("M2", 20, 0, 2), 38);
  add_lef58_metal_property(layer.rules, "LEF58_AREA", "AREA .0018 EXCEPTEDGELENGTH .060 .200 ;");
  EXPECT_EQ(Signal_metal_rules(tech, {}).wire_length("M2", 18, 0, 2), 50);
  EXPECT_EQ(Signal_metal_rules(tech, {}).wire_length("M2", 18, 60, 2), 100);
  EXPECT_EQ(Signal_metal_rules(tech, {}).wire_length("M2", 18, 0, 2, true), 100);
  layer.rules.min_step.push_back({.020, {}, {}, {}, {}, 0});
  EXPECT_FALSE(Signal_metal_rules(tech, {}).wire_length("M2", 18, 0, 2));
}
TEST(RoutingRules, MinimumStepsAreRunsOfShortEdgesOnTheContour) {
  const auto broken = [](const std::string& text, const Contour& contour) {
    Metal_rules rules;
    std::string error;
    EXPECT_TRUE(compile_lef58_metal_property(rules, "LEF58_MINSTEP", text, &error)) << error;
    return broken_min_step(rules, 1000, contour) != nullptr;
  };
  const Contour line_end{
      {  18,  200,   18,  200},
      {true, true, true, true}
  },
      dot{{18, 19, 18, 19}, {true, true, true, true}};
  EXPECT_FALSE(broken("MINSTEP .020 ;", line_end));
  EXPECT_TRUE(broken("MINSTEP .020 ;", dot));
  EXPECT_FALSE(broken("MINSTEP .020 LENGTHSUM .074 ;", dot));
  EXPECT_TRUE(broken("MINSTEP .020 LENGTHSUM .073 ;", dot));
  EXPECT_FALSE(broken("MINSTEP .018 ;", dot));
  EXPECT_TRUE(broken("MINSTEP .020 MAXEDGES 0 ;", line_end));
  EXPECT_FALSE(broken("MINSTEP .020 MAXEDGES 1 ;", line_end));
  EXPECT_TRUE(broken("MINSTEP .020 MAXEDGES 1 ;", dot));
  EXPECT_FALSE(broken("MINSTEP .020 MAXEDGES 1 EXCEPTRECTANGLE ;", dot));
  EXPECT_FALSE(broken("MINSTEP .020 MAXEDGES 1 MINADJACENTLENGTH .200 ;", line_end));
  EXPECT_TRUE(broken("MINSTEP .020 MAXEDGES 1 MINADJACENTLENGTH .100 .201 ;", line_end));
  EXPECT_TRUE(broken("MINSTEP .020 MAXEDGES 1 MINBETWEENLENGTH .201 ;", line_end));
  EXPECT_FALSE(broken("MINSTEP .020 MAXEDGES 1 MINBETWEENLENGTH .201 EXCEPTSAMECORNERS ;", line_end));
  EXPECT_TRUE(broken("MINSTEP .020 MAXEDGES 1 NOBETWEENEOL .201 ;", line_end));
  EXPECT_FALSE(broken("MINSTEP .020 MAXEDGES 1 NOBETWEENEOL .200 ;", line_end));
  EXPECT_TRUE(broken("MINSTEP .020 MAXEDGES 1 NOADJACENTEOL .201 ;", line_end));
  // A 40-wide pad on an 18-wide wire: the pad stands 11 out on both sides.
  const Contour pad{
      {  40,   60,    11,  300,   18,   300,   11,   60},
      {true, true, false, true, true, false, true, true}
  };
  EXPECT_FALSE(broken("MINSTEP .012 ;", pad));  // each is one short edge between parallel ones: a step
  EXPECT_TRUE(broken("MINSTEP .012 STEP ;", pad));
  EXPECT_FALSE(broken("MINSTEP .012 INSIDECORNER ;", pad));
  EXPECT_TRUE(broken("MINSTEP .012 MAXEDGES 0 ;", pad));
  EXPECT_FALSE(broken("MINSTEP .012 MAXEDGES 1 ;", pad));
  EXPECT_FALSE(broken("MINSTEP .012 MAXEDGES 0 CONCAVEANDCONVEX ;", line_end));
  EXPECT_TRUE(broken("MINSTEP .012 MAXEDGES 0 CONCAVEANDCONVEX ;", pad));
  EXPECT_FALSE(broken("MINSTEP .012 MAXEDGES 1 NOADJACENTEOL .041 ;", pad));  // the pad end is not beside the short edges
  // A corner with two short edges, once cut out of it and once filled into it.
  const Contour notch{
      { 200,  100,     8,    8,  192,  108},
      {true, true, false, true, true, true}
  };
  EXPECT_TRUE(broken("MINSTEP .010 ;", notch));
  EXPECT_TRUE(broken("MINSTEP .010 OUTSIDECORNER ;", notch));
  EXPECT_FALSE(broken("MINSTEP .010 INSIDECORNER ;", notch));
  EXPECT_TRUE(broken("MINSTEP .010 MAXEDGES 1 ;", notch));
  EXPECT_FALSE(broken("MINSTEP .010 MAXEDGES 2 ;", notch));
  EXPECT_FALSE(broken("MINSTEP .010 LENGTHSUM .016 ;", notch));
  EXPECT_TRUE(broken("MINSTEP .010 LENGTHSUM .015 ;", notch));
}
TEST(RoutingRules, OutlinesFollowTheMergedMetal) {
  const auto trace = [](std::vector<Rect> metal) { return metal_outlines(metal); };
  const auto lengths = [](const Outlines& outlines) {
    std::vector<std::vector<double>> out;
    for (const auto& contour : outlines.contours) {
      out.push_back(contour.length);
      std::ranges::sort(out.back());
    }
    std::ranges::sort(out);
    return out;
  };
  using Lengths = std::vector<std::vector<double>>;
  EXPECT_TRUE(trace({}).contours.empty());
  // One rectangle however it is cut into pieces.
  for (const auto& metal : {
           std::vector<Rect>{{0, 0, 100, 18}},
           {{0, 0, 60, 18}, {40, 0, 100, 18}},
           {{0, 0, 100, 9}, {0, 9, 50, 18}, {50, 9, 100, 18}}
  }) {
    const auto one = trace(metal);
    EXPECT_EQ(lengths(one), (Lengths{
                                {18, 18, 100, 100}
    }));
    EXPECT_EQ(one.area, 1800);
    EXPECT_EQ(std::ranges::count(one.contours.front().convex, true), 4);
  }
  // A pad 11 wider than the wire on both sides, at its end and inside it.
  const auto end = trace({
      {  0,   0, 300, 18},
      {-60, -11,   0, 29}
  });
  EXPECT_EQ(lengths(end), (Lengths{
                              {11, 11, 18, 40, 60, 60, 300, 300}
  }));
  EXPECT_EQ(end.area, 300 * 18 + 60 * 40);
  EXPECT_EQ(std::ranges::count(end.contours.front().convex, false), 2);
  const auto inside = trace({
      {  0,   0, 300, 18},
      {100, -11, 160, 29}
  });
  EXPECT_EQ(lengths(inside), (Lengths{
                                 {11, 11, 11, 11, 18, 18, 60, 60, 100, 100, 140, 140}
  }));
  EXPECT_EQ(std::ranges::count(inside.contours.front().convex, false), 4);
  // The order of the edges is that of the outline: each short edge here lies between a pad side and a wire side.
  const auto& ring = end.contours.front();
  for (size_t i = 0; i < ring.length.size(); ++i) {
    if (ring.length[i] == 11) {
      const auto a = ring.length[(i + 7) % 8], b = ring.length[(i + 1) % 8];
      EXPECT_EQ(std::minmax(a, b), std::minmax(60., 300.));
      EXPECT_NE(ring.convex[(i + 7) % 8], ring.convex[i]);
    }
  }
  // A hole is an outline of its own, and its corners are concave metal corners.
  const auto frame = trace({
      { 0,  0, 50, 10},
      { 0, 40, 50, 50},
      { 0,  0, 10, 50},
      {40,  0, 50, 50}
  });
  EXPECT_EQ(lengths(frame), (Lengths{
                                {30, 30, 30, 30},
                                {50, 50, 50, 50}
  }));
  EXPECT_EQ(frame.area, 1600);
  EXPECT_EQ(std::ranges::count(frame.contours[0].convex, true) + std::ranges::count(frame.contours[1].convex, true), 4);
  // Pieces that touch at a corner only stay apart, whichever diagonal they are on.
  EXPECT_EQ(lengths(trace({
                { 0,  0, 10, 20},
                {10, 20, 40, 50}
  })),
            (Lengths{{10, 10, 20, 20}, {30, 30, 30, 30}}));
  EXPECT_EQ(lengths(trace({
                { 0, 20, 10, 40},
                {10,  0, 40, 20}
  })),
            (Lengths{{10, 10, 20, 20}, {20, 20, 30, 30}}));
}
}  // namespace livehd::physical
