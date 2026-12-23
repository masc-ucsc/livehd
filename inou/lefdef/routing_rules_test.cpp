// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "routing_rules.hpp"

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
  auto& wire = fp.nets.back().wires.emplace_back();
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
  EXPECT_FALSE(check_metal_rectangle(tech, 1000, a).legal);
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
  for (const auto& text : {"RECTONLY EXCEPTNONCOREPINS ;", "RECTONLY ; RECTONLY ;", "RECTONLY"}) {
    rules.properties["LEF58_RECTONLY"] = {text};
    EXPECT_FALSE(Signal_metal_rules(tech, {}).rectangle(shape).legal);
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
