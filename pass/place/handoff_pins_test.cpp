// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "handoff_pins.hpp"

#include <filesystem>
#include <fstream>
#include <tuple>

#include "core/diag.hpp"
#include "gtest/gtest.h"
#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/routing_rules.hpp"

namespace livehd::placement {
namespace ph = physical;
namespace {
ph::Technology technology() {
  ph::Technology tech;
  tech.manufacturing_grid = .001;
  for (const auto& name : {"M4", "M5"}) {
    auto& layer = tech.layers[name];
    layer.width = .020;
    layer.direction = name == std::string("M4") ? "HORIZONTAL" : "VERTICAL";
    layer.rules.loaded = true;
    layer.rules.area = .002;
    layer.rules.spacing = {
        {.020, {}, {}}
    };
    layer.rules.properties["LEF58_RIGHTWAYONGRIDONLY"] = {"RIGHTWAYONGRIDONLY ;"};
  }
  return tech;
}
ph::Floorplan floorplan() {
  ph::Floorplan fp;
  fp.die = {0, 0, 1000, 1000};
  fp.tracks = {
      {"Y", "M4", 10, 10, 100},
      {"X", "M5", 10, 10, 100}
  };
  fp.terminals = {
      {.name = "a", .net = "a", .x = 105, .y = 0, .status = ph::Status::PLACED},
      {.name = "b", .net = "b", .x = 105, .y = 0, .status = ph::Status::PLACED},
      {.name = "left", .net = "left", .x = 0, .y = 115, .status = ph::Status::PLACED},
      {.name = "locked", .net = "locked", .x = 950, .y = 110, .status = ph::Status::FIXED, .shapes = {{"M4", {-50, -10, 50, 10}}}}
  };
  return fp;
}
}  // namespace
TEST(HandoffPins, CoincidentTracksOnDifferentMetalsAreIndependent) {
  auto tech = technology();
  tech.layers["upper"] = tech.layers.at("M4");
  auto fp = floorplan();
  fp.tracks.push_back({"Y", "upper", 10, 10, 100});
  fp.terminals[0].x = fp.terminals[1].x = 1000;
  fp.terminals[0].y = fp.terminals[1].y = 110;
  const auto pins = handoff_pins(tech, fp, {"M4", "M5", "upper"});
  EXPECT_EQ(pins[3], fp.terminals[3]);
  EXPECT_EQ(pins[0].y, 110);
  EXPECT_EQ(pins[0].shapes.at(0).layer, "upper");
  EXPECT_NE(pins[1].y, 110);
  EXPECT_EQ(pins[1].x, 950);
}

TEST(HandoffPins, AlignsPreferredTracksAndAreaWithoutChangingFixedPins) {
  const auto tech = technology();
  const auto fp = floorplan();
  const auto pins = handoff_pins(tech, fp, "M4", "M5");
  ASSERT_EQ(pins.size(), fp.terminals.size());
  EXPECT_EQ(pins[0].x, 110);
  EXPECT_EQ(pins[0].y, 50);
  EXPECT_EQ(pins[1].x, 210);
  EXPECT_EQ(pins[2].x, 50);
  EXPECT_EQ(pins[2].y, 110);
  EXPECT_EQ(pins[3], fp.terminals[3]);
  const ph::Signal_metal_rules rules(tech, fp);
  for (const auto& pin : pins) {
    ASSERT_EQ(pin.shapes.size(), 1);
    auto shape = pin.shapes[0];
    shape.rect.xl += pin.x;
    shape.rect.xh += pin.x;
    shape.rect.yl += pin.y;
    shape.rect.yh += pin.y;
    EXPECT_TRUE(rules.rectangle(shape).legal);
    EXPECT_GE(shape.rect.xl, 0);
    EXPECT_LE(shape.rect.xh, 1000);
    EXPECT_GE(shape.rect.yl, 0);
    EXPECT_LE(shape.rect.yh, 1000);
  }
  EXPECT_EQ(fp.terminals[0].x, 105);
  EXPECT_TRUE(fp.terminals[0].shapes.empty());
}
TEST(HandoffPins, ReservesPowerAndOtherPinSpacing) {
  auto fp = floorplan();
  fp.terminals.push_back({.name = "VDD", .net = "VDD", .status = ph::Status::FIXED, .shapes = {{"M5", {100, 0, 120, 200}}}, .use = "POWER"});
  const auto pins = handoff_pins(technology(), fp, "M4", "M5");
  EXPECT_EQ(pins[0].x, 10);  // Same distance as 210; deterministic lower-track tie.
  EXPECT_EQ(pins[1].x, 210);
  EXPECT_EQ(pins.back(), fp.terminals.back());
}
TEST(HandoffPins, DiagonalPinSpacingUsesTheTechnologyClearanceMeasure) {
  auto tech = technology();
  auto fp = floorplan();
  fp.terminals.resize(1);
  fp.terminals.push_back({.name = "fixed", .net = "fixed", .x = 145, .y = 165, .status = ph::Status::FIXED, .shapes = {{"M5", {-10, -50, 10, 50}}}});
  // A gap of 15 on each axis clears a Euclidean spacing of 20, but fails MAXXY.
  EXPECT_EQ(handoff_pins(tech, fp, "M4", "M5")[0].x, 110);
  tech.clearance_measure = ph::Clearance_measure::max_xy;
  EXPECT_EQ(handoff_pins(tech, fp, "M4", "M5")[0].x, 10);
}
TEST(HandoffPins, IsolatedRectangularPinMeetsMinimumEnclosedArea) {
  auto tech = technology();
  tech.layers["M4"].rules.unsupported.insert("MINENCLOSEDAREA");
  auto fp = floorplan();
  tech.sites["unithd"].height = 2.72;
  fp.rows.push_back({.site = "unithd"});
  const auto pins = handoff_pins(tech, fp, "M4", "M5");
  EXPECT_EQ(pins, handoff_pins(technology(), floorplan(), "M4", "M5"));
  fp.terminals.push_back({.name = "left_fixed", .net = "left", .x = 50, .y = 110, .status = ph::Status::FIXED, .shapes = {{"M4", {-10, -10, 10, 10}}}});
  EXPECT_EQ(handoff_pins(tech, fp, "M4", "M5")[2].y, 210);
}
// Without an area rule a pin of width alone would be a square between the tracks of the layers below and above
// (a narrow upper-layer pin against a wider lower-layer pitch); it spans the closer crossing pitch instead.
TEST(HandoffPins, PinSpansACrossingTrackOfTheNeighbouringLayers) {
  auto tech = technology();
  tech.routing_layers = {"M3", "M4", "M5", "M6"};
  for (const auto& [name, horizontal, pitch] : {
           std::tuple{"M3", false,  .1},
           {"M4",  true, .05},
           {"M5", false,  .2},
           {"M6",  true,  .3}
  }) {
    auto& layer = tech.layers[name];
    layer.direction = horizontal ? "HORIZONTAL" : "VERTICAL";
    layer.pitch_x = layer.pitch_y = pitch;
  }
  for (const auto& name : {"M4", "M5"}) {
    tech.layers[name].rules.area = 0;
  }
  const auto pins = handoff_pins(tech, floorplan(), "M4", "M5");
  // M4 (left edge): M3 every 100 and M5 every 200 cross it; M5 (bottom edge): M4 every 50, M6 every 300.
  EXPECT_EQ(pins[2].shapes.at(0).rect, (ph::Rect{-50, -10, 50, 10}));
  EXPECT_EQ(pins[0].shapes.at(0).rect, (ph::Rect{-10, -25, 10, 25}));
  // with the area rule of the fixture the area decides, as before (0.002 um2 over 0.02 um: 100)
  EXPECT_EQ(handoff_pins(technology(), floorplan(), "M4", "M5")[2].shapes.at(0).rect, (ph::Rect{-50, -10, 50, 10}));
}
// The crossing tracks need not reach the die edge (they can start above the bottom and end below the top with
// different offsets): a pin flush with an edge that its length would leave without a crossing track reaches to the
// nearest one, at that edge alone.
TEST(HandoffPins, PinReachesTheNearestCrossingTrackAtItsEdge) {
  auto tech = technology();
  tech.routing_layers = {"M3", "M4", "M5", "M6"};
  for (const auto& [name, horizontal, pitch] : {
           std::tuple{"M3", false,  .1},
           {"M4",  true, .05},
           {"M5", false,  .2},
           {"M6",  true,  .3}
  }) {
    auto& layer = tech.layers[name];
    layer.direction = horizontal ? "HORIZONTAL" : "VERTICAL";
    layer.pitch_x = layer.pitch_y = pitch;
  }
  for (const auto& name : {"M4", "M5"}) {
    tech.layers[name].rules.area = 0;
  }
  auto fp = floorplan();
  ASSERT_EQ(fp.tracks[0].layer, "M4");  // M4 at 10 .. 910: none in the top 50 of the die
  fp.terminals.push_back({.name = "top", .net = "top", .x = 505, .y = 1000, .status = ph::Status::PLACED});
  const auto pins = handoff_pins(tech, fp, "M4", "M5");
  EXPECT_EQ(pins[0].shapes.at(0).rect, (ph::Rect{-10, -25, 10, 25})) << "bottom: the M4 track at 10 is covered";
  EXPECT_EQ(pins.back().shapes.at(0).rect, (ph::Rect{-10, -50, 10, 50})) << "top: down to the M4 track at 910";
  EXPECT_EQ(pins.back().y, 950);
}
TEST(HandoffPins, InsetPinReachesAnUnblockedCrossingTrack) {
  auto tech = technology();
  tech.routing_layers = {"M4", "M5"};
  tech.layers.at("M4").rules.properties["LEF58_BOUNDARYEOLBLOCKAGE"] = {"BOUNDARYEOLBLOCKAGE .016 OFFSET 0 ;"};
  tech.layers.at("M5").rules.properties["LEF58_BOUNDARYBLOCKAGE"] = {"BOUNDARYBLOCKAGE .040 ;"};
  auto fp = floorplan();
  fp.tracks[1] = {"X", "M5", 30, 5, 200};
  // The track at 30 is inside the M5 boundary strip. The pin starts at 16 and needs 10 beyond the track at 230.
  const auto pins = handoff_pins(tech, fp, "M4", "M5");
  const auto& pin = pins[2];
  EXPECT_EQ(pin.x + pin.shapes.at(0).rect.xl, 16);
  EXPECT_EQ(pin.x + pin.shapes.at(0).rect.xh, 240);
  // An inset requested between two crossing tracks must still leave a landing.
  fp.tracks[1] = {"X", "M5", 50, 5, 200};
  fp.terminals[2].x = 100;
  const auto moved = handoff_pins(tech, fp, "M4", "M5");
  EXPECT_EQ(moved[2].x, 66);
  EXPECT_EQ(moved[2].shapes.at(0).rect, (ph::Rect{-50, -10, 50, 10}));
}

TEST(HandoffPins, LefBoundaryAreaAndKeepoutChooseLegalTracksAndLengths) {
  const auto tech = ph::read_lef({"tech/lhdfake2n/base/tech.lef"});
  auto fp = floorplan();
  fp.tracks = {
      {"Y", "M4", 24, 20, 48},
      {"X", "M5", 24, 20, 48}
  };
  fp.terminals[0].x = fp.terminals[1].x = 10;
  fp.terminals[2].y = 10;
  const auto pins = handoff_pins(tech, fp, "M4", "M5");
  // The first track overlaps the parallel boundary strip. The next pin
  // must skip one more track for the corner keepout, beyond ordinary spacing.
  EXPECT_EQ(pins[0].x, 72);
  EXPECT_EQ(pins[1].x, 168);
  EXPECT_EQ(pins[0].y, 50);
  EXPECT_EQ(pins[0].shapes.at(0).rect, (ph::Rect{-12, -50, 12, 50}));
  EXPECT_EQ(pins[2].y, 72);
  EXPECT_EQ(pins[2].x, 50);
  EXPECT_EQ(pins[3], fp.terminals[3]);
  // A requested pin inset leaves the outer end in the offset band.
  fp.terminals[2].x = 70;
  fp.terminals[2].y = 168;
  const auto moved = handoff_pins(tech, fp, "M4", "M5");
  EXPECT_EQ(moved[2].x, 50);
  EXPECT_EQ(moved[2].y, 168);
}
TEST(HandoffPins, EndBandsAtTheDieEdgeMovePinsInwardOnGrid) {
  auto tech = technology();
  tech.manufacturing_grid = .002;
  tech.layers.at("M4").rules.properties["LEF58_BOUNDARYEOLBLOCKAGE"] = {"BOUNDARYEOLBLOCKAGE .010 OFFSET .005 ; BOUNDARYEOLBLOCKAGE .008 OFFSET 0 ;"};
  tech.layers.at("M5").rules.properties["LEF58_BOUNDARYOLDBLOCKAGE"] = {"BOUNDARYOLDBLOCKAGE .015 ;"};
  auto fp = floorplan();
  fp.terminals.push_back({.name = "right", .net = "right", .x = 1000, .y = 310, .status = ph::Status::PLACED});
  fp.terminals.push_back({.name = "top", .net = "top", .x = 310, .y = 1000, .status = ph::Status::PLACED});
  const auto pins = handoff_pins(tech, fp, "M4", "M5");
  EXPECT_EQ(pins[0].y, 66);
  EXPECT_EQ(pins[2].x, 66);
  EXPECT_EQ(pins[4].x, 934);
  EXPECT_EQ(pins[5].y, 934);
}
TEST(HandoffPins, EnclosureWithEolDoesNotBlockAnIsolatedIoPin) {
  auto tech = technology();
  const auto fp = floorplan();
  const auto expected = handoff_pins(tech, fp, "M4", "M5");
  auto& rules = tech.layers.at("M4").rules;
  rules.unsupported.insert("PROPERTY LEF58_ENCLOSUREWITHEOL");
  auto& texts = rules.properties["LEF58_ENCLOSUREWITHEOL"];
  texts = {"ENCLOSUREWITHEOL .025 CUTCLASS dot FROMABOVE ENCLOSURE .018 EXCEPTLINEENDSPACING .04 ;"};
  EXPECT_EQ(handoff_pins(tech, fp, "M4", "M5"), expected);
  texts.push_back("ENCLOSUREWITHEOL .025 ENCLOSURESPACING .04 ;");
  EXPECT_THROW(handoff_pins(tech, fp, "M4", "M5"), std::invalid_argument);
}
TEST(HandoffPins, MinimumLengthWithCutDoesNotConstrainBarePins) {
  const auto path = std::filesystem::path(testing::TempDir()) / "length_with_cut.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LAYER LEF58_MINLENGTHWITHCUT STRING ;
END PROPERTYDEFINITIONS
MANUFACTURINGGRID 0.001 ;
LAYER M4 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.1 ; WIDTH 0.02 ; AREA 0.002 ; SPACING 0.02 ;
  PROPERTY LEF58_MINLENGTHWITHCUT "
    MINLENGTHWITHCUT .200 CUTCLASSLIST dot bar FROMBELOW ;
    MINLENGTHWITHCUT .300 CUTCLASSLIST dot FROMABOVE ;" ;
END M4
LAYER M5 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.1 ; WIDTH 0.02 ; AREA 0.002 ; SPACING 0.02 ;
  PROPERTY LEF58_MINLENGTHWITHCUT "
    MINLENGHTWITHCUT .200 WIDTH .010 .020
      CUTCLASSLIST dot FROMBELOW ;
    MINLENGHTWITHCUT .300 WIDHT .021 .040
      CUTCLASSLIST dot bar FROMBELOW ;
  " ;
END M5
END LIBRARY
)";
  const auto tech = ph::read_lef({path.string()});
  auto fp = floorplan();
  fp.design = "length_with_cut";
  for (auto& terminal : fp.terminals) {
    terminal.direction = "INPUT";
  }
  const auto control = handoff_pins(technology(), fp, "M4", "M5");
  fp.terminals = handoff_pins(tech, fp, "M4", "M5");
  EXPECT_EQ(fp.terminals, control);
  const auto def = (path.parent_path() / "length_with_cut.def").string();
  ph::write_def(fp, def);
  EXPECT_EQ(ph::read_def(def).terminals, control);
}
TEST(HandoffPins, Lef58MinimumCutConstrainsViasWithoutChangingPinClearance) {
  const auto path = std::filesystem::path(testing::TempDir()) / "minimum_cut.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LAYER LEF58_MINIMUMCUT STRING ;
  LAYER LEF58_CUTCLASS STRING ;
END PROPERTYDEFINITIONS
MANUFACTURINGGRID 0.001 ;
LAYER M3 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.1 ; WIDTH 0.02 ; SPACING 0.02 ; END M3
LAYER V3 TYPE CUT ; WIDTH 0.02 ; SPACING 0.03 ;
  PROPERTY LEF58_CUTCLASS "CUTCLASS dot WIDTH 0.02 ;" ;
END V3
LAYER M4 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.1 ; WIDTH 0.02 ; AREA 0.002 ; SPACING 0.02 ;
  PROPERTY LEF58_MINIMUMCUT "
    MINIMUMCUT CUTCLASS dot 3
      WIDTH 0.018 WITHIN 0.080 FROMBELOW ;
    MINIMUMCUT CUTCLASS dot 2
      WIDTH 0.015 WITHIN 0.060 FROMABOVE ;
  " ;
END M4
LAYER V4 TYPE CUT ; WIDTH 0.02 ; SPACING 0.03 ;
  PROPERTY LEF58_CUTCLASS "CUTCLASS dot WIDTH 0.02 ;" ;
END V4
LAYER M5 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.1 ; WIDTH 0.02 ; AREA 0.002 ; SPACING 0.02 ; END M5
END LIBRARY
)";
  const auto tech = ph::read_lef({path.string()});
  const auto fp = floorplan();
  EXPECT_EQ(handoff_pins(tech, fp, "M4", "M5"), handoff_pins(technology(), fp, "M4", "M5"));
  EXPECT_EQ(ph::minimum_cuts(tech, "M3", "M4", .020, .020, "dot"), 3);
  EXPECT_EQ(ph::minimum_cuts(tech, "M4", "M5", .020, .020, "dot"), 2);
  EXPECT_EQ(ph::minimum_cuts(tech, "M3", "M4", .020, .018, "dot"), 1);
  EXPECT_EQ(ph::minimum_cuts(tech, "M4", "M5", .015, .020, "dot"), 1);
  EXPECT_EQ(ph::minimum_cuts(tech, "M4", "M5", .020, .020, "bar"), 1);
}
TEST(HandoffPins, LefAntennaPropertyWarnsWithoutChangingClearance) {
  const auto path = std::filesystem::path(testing::TempDir()) / "antenna.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LAYER LEF58_ANTENNADIFFGATEPWL STRING ;
END PROPERTYDEFINITIONS
MANUFACTURINGGRID 0.001 ;
LAYER M4 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.1 ; WIDTH 0.02 ; AREA 0.002 ; SPACING 0.02 ;
  PROPERTY LEF58_ANTENNADIFFGATEPWL "ANTENNADIFFGATEPWL ( ( 0 1 ) ( 1 2 ) ) ;" ;
END M4
LAYER V4 TYPE CUT ; WIDTH 0.02 ; SPACING 0.03 ;
  PROPERTY LEF58_ANTENNADIFFGATEPWL "ANTENNADIFFGATEPWL ( ( 0 1 ) ( 1 3 ) ) ;" ;
END V4
LAYER M5 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.1 ; WIDTH 0.02 ; AREA 0.002 ; SPACING 0.02 ; END M5
END LIBRARY
)";
  const auto before = diag::sink().records().size();
  auto tech = ph::read_lef({path.string()});
  const auto fp = floorplan();
  EXPECT_EQ(ph::Signal_metal_rules(tech, fp).clearance("M4"), 20);
  EXPECT_EQ(ph::signal_cut_spacing(tech.cut_layers.at("V4"), fp.dbu), 30);
  EXPECT_EQ(handoff_pins(tech, fp, "M4", "M5"), handoff_pins(technology(), fp, "M4", "M5"));
  const auto& records = diag::sink().records();
  ASSERT_EQ(records.size(), before + 1);
  EXPECT_EQ(records.back().severity, diag::Severity::warning);
  EXPECT_EQ(records.back().code, "antenna-property-unchecked");
  EXPECT_TRUE(records.back().message.contains("LEF58_ANTENNADIFFGATEPWL"));
  EXPECT_TRUE(records.back().message.contains("M4"));
  EXPECT_TRUE(records.back().message.contains("V4"));
  EXPECT_EQ(tech.other_layer_properties.at("M4").at("LEF58_ANTENNADIFFGATEPWL").at(0), "ANTENNADIFFGATEPWL ( ( 0 1 ) ( 1 2 ) ) ;");

  tech.layers.at("M4").rules.properties["LEF58_SPACING"] = {"SPACING 0.1 UNKNOWN ;"};
  EXPECT_THROW(handoff_pins(tech, fp, "M4", "M5"), std::invalid_argument);
}
// A private technology is debugged from the message alone, so one run has to name everything that stands in the way.
TEST(HandoffPins, OneMessageNamesEveryBlockingRuleOfEveryIoLayer) {
  auto tech = technology();
  tech.layers["M4"].rules.properties["LEF58_SPACING"] = {"SPACING .02 SOMEDAY ;"};
  tech.layers["M4"].rules.properties["LEF58_EOLKEEPOUT"] = {"EOLKEEPOUT ;"};
  tech.layers["M5"].rules.unsupported.insert("PROPERTY LEF58_SOMEDAY");
  tech.layers["M5"].direction.clear();
  try {
    handoff_pins(tech, floorplan(), {"M4", "M5"});
    FAIL() << "the rules are not understood";
  } catch (const std::invalid_argument& e) {
    const std::string message = e.what();
    for (const auto* part : {"M4 (", "LEF58_SPACING", "SOMEDAY", "LEF58_EOLKEEPOUT", "M5 (", "PROPERTY LEF58_SOMEDAY", "missing DIRECTION"}) {
      EXPECT_TRUE(message.contains(part)) << part << " in: " << message;
    }
  }
}
TEST(HandoffPins, MissingTracksAndUnsupportedRulesFailWithoutChangingInput) {
  auto fp = floorplan();
  fp.tracks.clear();
  EXPECT_THROW(handoff_pins(technology(), fp, "M4", "M5"), std::invalid_argument);
  fp = floorplan();
  auto tech = technology();
  tech.layers["M4"].rules.unsupported.insert("unknown rule");
  EXPECT_THROW(handoff_pins(tech, fp, "M4", "M5"), std::invalid_argument);
  EXPECT_TRUE(fp.terminals[0].shapes.empty());
}
// An edge with more pins than legal tracks (as many pins as tracks of the pin layer on an edge, and the power grid's
// pads on that layer take some): the leftover pin takes the nearest legal track of the nearest other edge.
TEST(HandoffPins, PinsBeyondAnEdgesTracksSpillToTheNextEdge) {
  auto fp = floorplan();
  fp.tracks[0] = {.axis = "Y", .layer = "M4", .start = 10, .count = 3, .step = 10};  // M4 at 10, 20, 30: room for one pin
  fp.terminals = {
      {.name = "l0", .net = "l0", .x = 0, .y = 15, .status = ph::Status::PLACED},
      {.name = "l1", .net = "l1", .x = 0, .y = 25, .status = ph::Status::PLACED},
  };
  const auto pins = handoff_pins(technology(), fp, "M4", "M5");
  EXPECT_EQ(pins[0].shapes.at(0).layer, "M4");
  EXPECT_EQ(pins[0].x, 50);
  EXPECT_EQ(pins[1].shapes.at(0).layer, "M5") << "spilled to the bottom edge, the nearer other edge";
  EXPECT_EQ(pins[1].y, 50);
  const ph::Signal_metal_rules rules(technology(), fp);
  ph::Shape b = pins[1].shapes[0];
  b.rect = b.rect.translated(pins[1].x, pins[1].y);
  EXPECT_TRUE(rules.rectangle(b).legal);
  // with room on the edge nothing spills
  fp.tracks[0] = {.axis = "Y", .layer = "M4", .start = 10, .count = 100, .step = 10};
  const auto room = handoff_pins(technology(), fp, "M4", "M5");
  EXPECT_EQ(room[1].shapes.at(0).layer, "M4");
}
}  // namespace livehd::placement
