// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "routed_rc.hpp"

#include <numeric>

#include "gtest/gtest.h"
namespace livehd::placement {
namespace {
using namespace physical;
struct Fixture {
  Technology tech;
  Floorplan fp;
  Net net;
  Fixture() {
    tech.routing_layers = {"M1", "M2"};
    tech.layers["M1"].width = .02;
    tech.layers["M2"].width = .02;
    tech.layers["M2"].direction = "HORIZONTAL";
    tech.cut_layers["V1"].width = .01;
    tech.vias["via"].shapes = {
        {"M1",     {-.01, -.01, .01, .01}},
        {"V1", {-.005, -.005, .005, .005}},
        {"M2",     {-.01, -.01, .01, .01}}
    };
    auto& master = tech.macros["cell"];
    master.width = .2;
    master.height = .2;
    master.pins["A"].shapes = {
        {"M1", {.09, .09, .11, .11}}
    };
    for (auto [name, x] : {
             std::pair{"a",    0},
             std::pair{"b", 1000}
    }) {
      Ann_place p(x, 0, 200, 200);
      p.status = Status::PLACED;
      fp.components.push_back({name, "cell", p});
      net.connections.push_back({name, "A"});
    }
    net.wires.push_back({
        "FIXED",
        {{"M1", {}, {}, {Route_point{100, 100, {}}, Route_via{"via"}}},
          {"M1", {}, {}, {Route_point{1100, 100, {}}, Route_via{"via"}}},
          {"M2", {}, {}, {Route_point{100, 100, 0}, Route_point{1100, 100, 0}}}}
    });
  }
  // A layer above M2, and a via to it with a wider M2 landing.
  void add_m3() {
    tech.routing_layers.emplace_back("M3");
    tech.layers["M3"].width = .02;
    tech.layers["M3"].direction = "HORIZONTAL";
    tech.cut_layers["V2"].width = .01;
    tech.vias["upper"].shapes = {
        {"M2",     {-.03, -.02, .03, .02}},
        {"V2", {-.005, -.005, .005, .005}},
        {"M3",     {-.01, -.01, .01, .01}}
    };
  }
};
Route_technology_rc model() {
  Route_technology_rc rc;
  rc.layers["M2"] = {2, 3};
  rc.cut_resistance_ohm["V1"] = 7;
  return rc;
}
std::vector<Route_rc_pin> pins() {
  return {
      {"a:A", "M1",  100, 100},
      {"b:A", "M1", 1100, 100}
  };
}
double capacitance(const Rc_net& net) {
  double c = 0;
  for (const auto& n : net.nodes) {
    c += n.capacitance_ff;
  }
  return c;
}
double resistance(const Rc_net& net) {
  double r = 0;
  for (const auto& e : net.edges) {
    r += e.resistance_ohm;
  }
  return r;
}
}  // namespace
TEST(RoutedRc, PathWidthsUnionWithoutDoubleCounting) {
  Fixture f;
  f.fp.nondefault_rules["wide"] = {
      {"M1", 20},
      {"M2", 40}
  };
  f.net.wires.edit()[0].paths[2].taper_rule = "wide";
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NEAR(rc.wire_length_um, 1, 1e-12);
  EXPECT_NEAR(capacitance(rc), 6, 1e-12);
  EXPECT_NEAR(resistance(rc), 15, 1e-12);
  auto ordinary = f.net.wires.edit()[0].paths[2];
  ordinary.taper_rule.clear();
  f.net.wires.edit()[0].paths.push_back(ordinary);
  EXPECT_EQ(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model()), rc);
}
TEST(RoutedRc, ClockNetRuleAndTaperUseTheirActualWidths) {
  Fixture f;
  f.net.name = "clk";
  f.fp.snapshot_ndr.net_rules.emplace("clk", "CTS_NDR_0");
  f.fp.nondefault_rules["CTS_NDR_0"] = {
      {"M2", 40}
  };
  const auto wide = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_DOUBLE_EQ(capacitance(wide), 6);
  EXPECT_DOUBLE_EQ(resistance(wide), 15);
  // The same geometry can return to the LEF width on a tapered pin escape.
  f.net.wires.edit()[0].paths[2].taper = true;
  const auto tapered = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_DOUBLE_EQ(capacitance(tapered), 3);
  EXPECT_DOUBLE_EQ(resistance(tapered), 16);
}
TEST(RoutedRc, OnlyExposedViaLengthAddsMetal) {
  Fixture f;
  f.net.wires.edit()[0].paths.push_back({
      "M1", {},
       {},
       {Route_point{600, 100, {}}, Route_via{"via"}}
  });
  Route_geometry geometry;
  geometry.include_pads = true;
  for (int trial = 0; trial < 2; ++trial) {
    const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model(), nullptr, nullptr, nullptr, &geometry);
    EXPECT_DOUBLE_EQ(resistance(rc), 23);
    EXPECT_EQ(geometry.spans.size(), 2);
    // Half a landing beyond each end of the wire, and the landing under its middle. The M1 landings on the pins are
    // in the capacitance that the library gives the pins.
    ASSERT_EQ(geometry.exposed_pads.size(), 3);
    for (const auto& pad : geometry.exposed_pads) {
      EXPECT_EQ(pad.from, pad.to);
      EXPECT_EQ(pad.hi - pad.lo, pad.layer == "M1" ? 20 : 10);
      EXPECT_EQ(pad.layer == "M1", pad.cross == 600);
    }
  }
  // No library has the metal at a port of the design.
  f.fp.terminals.push_back({.name = "q", .x = 1100, .y = 100, .status = Status::PLACED, .shapes = {{"M1", {-10, -10, 10, 10}}}});
  f.net.connections[1] = {"PIN", "q"};
  auto access = pins();
  access[1].pin = "q";
  routed_rc(f.tech, f.fp, f.net, "a:A", access, model(), nullptr, nullptr, nullptr, &geometry);
  EXPECT_EQ(geometry.exposed_pads.size(), 4);
  EXPECT_EQ(std::ranges::count(geometry.exposed_pads, 1100, &Route_geometry::Span::cross), 1);
}
// The landings of two vias on top of each other are one piece of metal, as wide as the wider one where both are.
TEST(RoutedRc, ALandingOfTwoViasCountsOnce) {
  Fixture f;
  f.add_m3();
  f.net.wires.edit()[0].paths[2] = {
      "M3", {},
       {},
       {Route_point{100, 100, 0}, Route_point{1100, 100, 0}}
  };
  f.net.wires.edit()[0].paths[0].steps.emplace_back(Route_via{"upper"});
  f.net.wires.edit()[0].paths[1].steps.emplace_back(Route_via{"upper"});
  auto rc = model();
  rc.layers["M3"] = {2, 3};
  rc.cut_resistance_ohm["V2"] = 7;
  Route_geometry geometry;
  geometry.include_pads = true;
  const auto landings = [&] {
    routed_rc(f.tech, f.fp, f.net, "a:A", pins(), rc, nullptr, nullptr, nullptr, &geometry);
    std::vector<std::tuple<int64_t, int64_t, double>> out;
    for (const auto& pad : geometry.exposed_pads) {
      if (pad.layer == "M2" && pad.lo < 600) {
        out.emplace_back(pad.lo, pad.hi, pad.width);
      }
    }
    std::ranges::sort(out);
    return out;
  };
  using Landings = decltype(landings());
  EXPECT_EQ(landings(), (Landings{
                            {70, 130, 40}
  }));
  // The other landing is the longer one now: it adds only what is left at both ends.
  f.tech.vias["via"].shapes.back().rect = {-.05, -.01, .05, .01};
  EXPECT_EQ(landings(), (Landings{
                            { 50,  70, 20},
                            { 70, 130, 40},
                            {130, 150, 20}
  }));
  // A wire of the net covers a part of all of them.
  f.net.wires.edit()[0].paths.push_back({
      "M2", {},
       {},
       {Route_point{100, 100, 0}, Route_point{140, 100, 0}}
  });
  EXPECT_EQ(landings(), (Landings{
                            { 50,  70, 20},
                            { 70, 100, 40},
                            {140, 150, 20}
  }));
}
TEST(RoutedRc, RealWireLengthAndViaResistance) {
  Fixture f;
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_DOUBLE_EQ(rc.wire_length_um, 1);
  EXPECT_DOUBLE_EQ(capacitance(rc), 3);
  EXPECT_DOUBLE_EQ(resistance(rc), 16);
  EXPECT_NO_THROW(physical::validate_rc_tree(rc));
}
TEST(RoutedRc, OverlappingPatchUsesUnionAndWidthDependentEstimate) {
  Fixture f;
  auto& steps = f.net.wires.edit()[0].paths[2].steps;
  // A 0.2um section doubles in width; its resistance halves and its
  // area-equivalent effective capacitance doubles. No overlap is counted twice.
  steps.emplace_back(Route_rect{-650, -20, -450, 20});
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NEAR(rc.wire_length_um, 1, 1e-12);
  EXPECT_NEAR(resistance(rc), 15.8, 1e-12);
  EXPECT_NEAR(capacitance(rc), 3.6, 1e-12);
  steps.push_back(steps.back());
  EXPECT_EQ(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model()), rc);
  // An ordinary-width duplicate adds neither area nor capacitance.
  steps.back() = Route_rect{-650, -10, -450, 10};
  EXPECT_EQ(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model()), rc);
  steps.back() = Route_rect{-650, -30, -550, 30};
  const auto nested = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NEAR(nested.wire_length_um, 1, 1e-12);
  EXPECT_NEAR(resistance(nested), 14 + .8 * 2 + .1 + .1 * 2 / 3, 1e-12);
  EXPECT_NEAR(capacitance(nested), 3.9, 1e-12);
}
TEST(RoutedRc, VerticalPatchUsesLayerDirection) {
  Fixture f;
  f.tech.layers["M2"].direction = "VERTICAL";
  f.fp.components[1].place.x = 0;
  f.fp.components[1].place.y = 1000;
  f.net.wires.edit()[0].paths[1].steps[0] = Route_point{100, 1100, {}};
  f.net.wires.edit()[0].paths[2].steps = {
      Route_point{100, 100, 0},
      Route_point{100, 1100, 0},
      Route_rect{-20, -650, 20, -450}
  };
  auto accesses = pins();
  accesses[1].x = 100;
  accesses[1].y = 1100;
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", accesses, model());
  EXPECT_NEAR(rc.wire_length_um, 1, 1e-12);
  EXPECT_NEAR(resistance(rc), 15.8, 1e-12);
  EXPECT_NEAR(capacitance(rc), 3.6, 1e-12);
}
TEST(RoutedRc, ViaLandingMayTouchAdjacentWidthSection) {
  Fixture f;
  f.net.wires.edit()[0].paths[2].steps.emplace_back(Route_rect{-10, -20, 0, 20});
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NEAR(resistance(rc), 15.99, 1e-12);
  EXPECT_NEAR(capacitance(rc), 3.03, 1e-12);
  // A wire that stops short of the via centre but inside its landing pad is connected through the pad's metal: the
  // via joins the nearest centerline point with the pad's own resistance (0.005 um of M2) instead of failing.
  f.net.wires.edit()[0].paths[2].steps = {
      Route_point{ 100, 100, 0},
      Route_point{1095, 100, 0}
  };
  const auto short_end = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NO_THROW(physical::validate_rc_tree(short_end));
  EXPECT_NEAR(resistance(short_end), 14 + .995 * 2 + .005 * 2, 1e-9);
  EXPECT_NEAR(capacitance(short_end), .995 * 3, 1e-9);
  // The landing of another via at the same place makes no second contact.
  f.add_m3();
  f.net.wires.edit()[0].paths[1].steps.emplace_back(Route_via{"upper"});
  auto layers = model();
  layers.cut_resistance_ohm["V2"] = 7;
  size_t dropped = 0;
  const auto stack = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), layers, nullptr, &dropped);
  EXPECT_EQ(dropped, 0U);
  EXPECT_NEAR(resistance(stack), resistance(short_end) + 7, 1e-9);
}
TEST(RoutedRc, JogOnTheSameWireAsTheViaIsNotASecondResistor) {
  Fixture f;
  // The M2 via landing at x=100 touches the vertical jog at x=115.
  // Its projected contact is already on the horizontal wire through the via.
  f.net.wires.edit()[0].paths.push_back({
      "M2", {},
       {},
       {Route_point{115, 100, 0}, Route_point{115, 200, 0}}
  });
  size_t dropped = 0;
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model(), nullptr, &dropped);
  EXPECT_EQ(dropped, 0U);
  EXPECT_NO_THROW(validate_rc_tree(rc));
  EXPECT_NEAR(capacitance(rc), 1.1 * 3, 1e-9);
  EXPECT_NEAR(resistance(rc), 14 + 1.1 * 2, 1e-9);

  // Split the same connection at a width change. Keep both sections'
  // resistance and capacitance without adding a shortcut around them.
  f.net.wires.edit()[0].paths[2].steps.emplace_back(Route_rect{-1000, -20, -996, 20});
  const auto wide = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model(), nullptr, &dropped);
  EXPECT_EQ(dropped, 0U);
  EXPECT_NEAR(capacitance(wide), 1.104 * 3, 1e-9);
  EXPECT_NEAR(resistance(wide), 14 + 1.098 * 2, 1e-9);
}
TEST(RoutedRc, UnusualPatchesDoNotSilentlyLoseElectricalImpact) {
  Fixture f;
  auto& steps = f.net.wires.edit()[0].paths[2].steps;
  // Twice the width of the wire, with its center beside that of the wire: metal of its own, joined through .01 um.
  steps.emplace_back(Route_rect{-650, -10, -450, 30});
  const auto beside = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NO_THROW(validate_rc_tree(beside));
  EXPECT_NEAR(capacitance(beside), 3 + .2 * 2 * 3, 1e-9);
  EXPECT_NEAR(resistance(beside), 16 + .2 / 2 * 2 + .01 * 2, 1e-9);
  // Narrower than the wire and inside it: nothing.
  steps.back() = Route_rect{-650, -5, -450, 5};
  const auto inside = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NEAR(capacitance(inside), 3, 1e-9);
  EXPECT_NEAR(resistance(inside), 16, 1e-9);
  steps.back() = Route_rect{-650, -20, -450, 20};
  f.tech.layers["M2"].direction.clear();
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model()), std::invalid_argument);
}
TEST(RoutedRc, SplitsAtThirdPinAndDeduplicatesMetal) {
  Fixture f;
  auto c = f.fp.components[0];
  c.name = "c";
  c.place.x = 500;
  f.fp.components.push_back(c);
  f.net.connections.push_back({"c", "A"});
  f.net.wires.edit()[0].paths.push_back({
      "M1", {},
       {},
       {Route_point{600, 100, {}}, Route_via{"via"}}
  });
  auto access = pins();
  access.push_back({"c:A", "M1", 600, 100});
  f.net.wires.edit()[0].paths.push_back(f.net.wires[0].paths[2]);
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", access, model());
  EXPECT_DOUBLE_EQ(rc.wire_length_um, 1);
  EXPECT_DOUBLE_EQ(capacitance(rc), 3);
  EXPECT_DOUBLE_EQ(resistance(rc), 23);
  EXPECT_EQ(rc.edges.size() + 1, rc.nodes.size());
}
TEST(RoutedRc, MissingCharacterizationAndMisboundPinsReject) {
  Fixture f;
  auto missing = model();
  missing.cut_resistance_ohm.clear();
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), missing), std::invalid_argument);
  missing = model();
  missing.layers.clear();
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), missing), std::invalid_argument);
  auto access = pins();
  access[0].x = 1100;
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", access, model()), std::invalid_argument);
}
TEST(RoutedRc, RotatedTerminalJoinsAStubToTheInteriorOfACrossingWire) {
  Fixture f;
  f.fp.terminals.push_back({.name = "q", .x = 1100, .y = 100, .orientation = Orientation::E, .status = Status::FIXED, .shapes = {{"M2", {-110, -10, 10, 10}}}});
  f.net.connections[1] = {"PIN", "q"};
  auto& paths = f.net.wires.edit()[0].paths;
  paths.erase(paths.begin() + 1);
  paths.back().steps.back() = Route_point{1200, 100, 0};
  paths.push_back({
      "M2", {},
       {},
       {Route_point{1090, 200, 0}, Route_point{1110, 200, 0}}
  });
  auto access = pins();
  access[1] = {"q", "M2", 1100, 200};
  for (const auto& taps : {access, derive_route_pins(f.tech, f.fp, f.net)}) {
    size_t dropped = 0;
    const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", taps, model(), nullptr, &dropped);
    EXPECT_NO_THROW(validate_rc_tree(rc));
    EXPECT_EQ(dropped, 0u);
    EXPECT_NEAR(rc.wire_length_um, 1.12, 1e-9);
    EXPECT_NEAR(capacitance(rc), 1.12 * 3, 1e-9);
    EXPECT_NEAR(resistance(rc), 7 + 1.12 * 2, 1e-9);
  }
  auto off_wire = access;
  off_wire[1].y = 150;
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", off_wire, model()), std::invalid_argument);
  // A common terminal name alone cannot bridge a gap in the metal.
  auto& shapes = f.fp.terminals[0].shapes;
  shapes = {
      {"M2", {-110, -10, -90, 10}},
      {"M2",   {-10, -10, 10, 10}}
  };
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", access, model()), std::invalid_argument);
  shapes.pop_back();
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", access, model()), std::invalid_argument);
}
TEST(RoutedRc, TerminalDriverJoinsViaAndWireOnlyOnItsOwnLayer) {
  Fixture f;
  f.fp.terminals.push_back({.name = "clk", .x = 100, .y = 100, .status = Status::PLACED, .shapes = {{"M1", {-10, -10, 110, 10}}}});
  f.net.connections[0] = {"PIN", "clk"};
  f.net.wires.edit()[0].paths.push_back({
      "M1", {},
       {},
       {Route_point{200, 90, 0}, Route_point{200, 110, 0}}
  });
  auto access = pins();
  access[0] = {"clk", "M1", 200, 100};
  auto layers = model();
  layers.layers["M1"] = {4, 5};
  const auto rc = routed_rc(f.tech, f.fp, f.net, "clk", access, layers);
  EXPECT_NO_THROW(validate_rc_tree(rc));
  EXPECT_NEAR(capacitance(rc), 3 + .02 * 5, 1e-9);
  EXPECT_NEAR(resistance(rc), 16 + .02 * 4, 1e-9);
  f.fp.terminals[0].shapes[0].layer = "M2";
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "clk", access, layers), std::invalid_argument);
}
TEST(RoutedRc, BranchLeavesThroughAWireCoveringThePinStrap) {
  Fixture f;
  f.tech.macros.at("cell").pins.at("A").shapes.push_back({
      "M2", {.14, .15, .18, .17}
  });
  f.net.wires.edit()[0].paths.push_back({
      "M2", {},
       {},
       {Route_point{140, 160, 0}, Route_point{350, 160, 0}}
  });
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NO_THROW(validate_rc_tree(rc));
  EXPECT_NEAR(capacitance(rc), 1.21 * 3, 1e-9);
  EXPECT_NEAR(resistance(rc), 14 + 1.21 * 2, 1e-9);
}
TEST(RoutedRc, WireBesideThePinStrapMeetsItAtItsMiddle) {
  Fixture f;
  f.tech.macros.at("cell").pins.at("A").shapes.push_back({
      "M2", {.14, .15, .18, .17}
  });
  // Its metal covers y 165 to 185 and only the side of the strap. It has no node there, at x 160.
  f.net.wires.edit()[0].paths.push_back({
      "M2", {},
       {},
       {Route_point{100, 175, 0}, Route_point{350, 175, 0}}
  });
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NO_THROW(validate_rc_tree(rc));
  EXPECT_NEAR(capacitance(rc), 1.25 * 3, 1e-9);
  EXPECT_NEAR(resistance(rc), 14 + 1.25 * 2, 1e-9);
  for (const double part : {.06 * 2, .19 * 2}) {
    EXPECT_EQ(std::ranges::count_if(rc.edges, [&](const Rc_edge& e) { return std::abs(e.resistance_ohm - part) < 1e-9; }), 1) << part;
  }
  // The pin is one node. A second strap at the same wire makes no loop.
  f.tech.macros.at("cell").pins.at("A").shapes.push_back({
      "M2", {.2, .15, .24, .17}
  });
  size_t dropped = 0;
  EXPECT_EQ(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model(), nullptr, &dropped), rc);
  EXPECT_EQ(dropped, 0U);
}
TEST(RoutedRc, BranchLeavesThroughAnotherLandingOnTheSamePin) {
  Fixture f;
  auto& pin = f.tech.macros.at("cell").pins.at("A");
  pin.shapes.push_back({
      "M1", {.15, .09, .17, .11}
  });
  f.net.wires.edit()[0].paths.push_back({
      "M1", {},
       {},
       {Route_point{160, 100, {}}, Route_via{"via"}}
  });
  f.net.wires.edit()[0].paths.push_back({
      "M2", {},
       {},
       {Route_point{160, 100, 0}, Route_point{160, 300, 0}}
  });
  f.net.wires.edit()[0].paths[2].steps = {
      Route_point{ 100, 100, 0},
      Route_point{ 100,  40, 0},
      Route_point{1100,  40, 0},
      Route_point{1100, 100, 0}
  };
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  EXPECT_NO_THROW(validate_rc_tree(rc));
  EXPECT_NEAR(capacitance(rc), 1.32 * 3, 1e-9);
  EXPECT_NEAR(resistance(rc), 21 + 1.32 * 2, 1e-9);
  pin.ports = {
      {0, ""},
      {1, ""}
  };
  pin.must_join_all_ports = true;
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model()), std::invalid_argument);
}
TEST(RoutedRc, LoopBecomesItsMinimumResistanceTreeWithAllItsCapacitance) {
  Fixture f;
  f.net.wires.edit()[0].paths.push_back({
      "M2", {},
       {},
       {Route_point{100, 100, 0}, Route_point{100, 200, 0}, Route_point{1100, 200, 0}, Route_point{1100, 100, 0}}
  });
  // Elmore delay never falls when a resistor opens, so the spanning tree is pessimistic: one of the two parallel
  // 1 um branches (2 ohm each) is dropped, every femtofarad of the 2.2 um of metal stays.
  size_t dropped = 0;
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model(), nullptr, &dropped);
  EXPECT_EQ(dropped, 1U);
  EXPECT_NO_THROW(physical::validate_rc_tree(rc));
  EXPECT_NEAR(capacitance(rc), 2.2 * 3, 1e-9);
  EXPECT_NEAR(resistance(rc), 14 + .1 * 2 + 1 * 2 + .1 * 2, 1e-9);
}
TEST(RoutedRc, NonCenterlineContactIsNotSilentlyOmitted) {
  Fixture f;
  // Side by side over half a micron. The metal between the two centerlines joins them.
  f.net.wires.edit()[0].paths.push_back({
      "M2", {},
       {},
       {Route_point{300, 120, 0}, Route_point{800, 120, 0}}
  });
  size_t dropped = 0;
  const auto side = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model(), nullptr, &dropped);
  EXPECT_NO_THROW(validate_rc_tree(side));
  EXPECT_EQ(dropped, 0U);
  EXPECT_NEAR(capacitance(side), 1.5 * 3, 1e-9);
  EXPECT_NEAR(resistance(side), 16 + .02 * 2 + .5 * 2, 1e-9);
  // In the middle of what they have in common, at x 550.
  EXPECT_EQ(std::ranges::count_if(side.edges, [](const Rc_edge& e) { return std::abs(e.resistance_ohm - .25 * 2) < 1e-9; }), 2);
  // A wire across the end of the other one, and beyond its centerline.
  f.net.wires.edit()[0].paths.back().steps = {
      Route_point{1315, 100, 0},
      Route_point{1315, 300, 0}
  };
  f.net.wires.edit()[0].paths[2].steps.back() = Route_point{1305, 100, 0};
  const auto corner = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model(), nullptr, &dropped);
  EXPECT_NO_THROW(validate_rc_tree(corner));
  EXPECT_EQ(dropped, 0U);
  EXPECT_NEAR(capacitance(corner), 1.405 * 3, 1e-9);
  EXPECT_NEAR(resistance(corner), 14 + (1.205 + .01 + .2) * 2, 1e-9);
  // The same corner with a gap is open.
  f.net.wires.edit()[0].paths.back().steps = {
      Route_point{1330, 100, 0},
      Route_point{1330, 300, 0}
  };
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model()), std::invalid_argument);
}
// Patches that some router left behind touch only each other and conduct nothing. The net without them is whole.
TEST(RoutedRc, AScrapOfMetalIsNotAnOpen) {
  Fixture f;
  auto& paths = f.net.wires.edit()[0].paths;
  const auto whole = routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model());
  paths.push_back({
      "M2", {},
       {},
       {Route_point{600, 100, 0}, Route_rect{-4, 28, 5, 46}}
  });
  EXPECT_EQ(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model()), whole);
  paths[2].steps.emplace_back(Route_rect{-495, 28, -480, 46});
  EXPECT_EQ(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model()), whole);
  // A piece of wire away from the net is an open, and so is a gap that only a patch closes.
  const auto open = [&] { EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model()), std::invalid_argument); };
  paths.push_back({
      "M2", {},
       {},
       {Route_point{600, 300, 0}, Route_point{700, 300, 0}}
  });
  open();
  paths.back().steps = {
      Route_point{1100, 100, 0},
      Route_point{ 800, 100, 0}
  };
  paths[2].steps[1] = Route_point{700, 100, 0};
  open();
}
// Other routers end a wire or a via beside a pin when its metal reaches the pin.
TEST(RoutedRc, MetalBesideThePinReachesIt) {
  Fixture f;
  // The M1 landing of the first via covers y 75 to 95 and its center is below the pin (90 to 110).
  f.net.wires.edit()[0].paths[0].steps[0] = Route_point{100, 85, {}};
  // The M2 wire (90 to 110) shares an edge with an M2 shape of the second pin, without a via.
  f.net.wires.edit()[0].paths.erase(f.net.wires.edit()[0].paths.begin() + 1);
  auto other = f.tech.macros.at("cell");
  other.pins.at("A").shapes = {
      {"M2", {.09, .11, .11, .13}}
  };
  f.tech.macros["other"] = other;
  f.fp.components[1].macro = "other";
  const auto access = derive_route_pins(f.tech, f.fp, f.net);
  ASSERT_EQ(access.size(), 2);
  EXPECT_EQ(std::tie(access[0].layer, access[0].x, access[0].y), std::tuple("M1", 100, 85));
  EXPECT_EQ(std::tie(access[1].layer, access[1].x, access[1].y), std::tuple("M2", 1100, 100));
  const auto rc = routed_rc(f.tech, f.fp, f.net, "a:A", access, model());
  EXPECT_NO_THROW(validate_rc_tree(rc));
  EXPECT_NEAR(capacitance(rc), 3, 1e-9);
  EXPECT_NEAR(resistance(rc), 7 + .015 * 2 + 1 * 2, 1e-9);
  // Beyond the reach of its metal the access is no contact.
  f.fp.components[1].place.y = 10;
  EXPECT_THROW(derive_route_pins(f.tech, f.fp, f.net), std::invalid_argument);
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", access, model()), std::invalid_argument);
}
TEST(RoutedRc, ViaOfTheDefHasTheResistanceOfItsCut) {
  Fixture f;
  f.fp.vias.push_back({
      "local", {{"M1", {-10, -10, 10, 10}}, {"V1", {-5, -5, 5, 5}}, {"M2", {-10, -10, 10, 10}}},
       {}
  });
  f.net.wires.edit()[0].paths[0].steps[1] = Route_via{"local"};
  EXPECT_DOUBLE_EQ(resistance(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), model())), 16);
  auto missing = model();
  missing.cut_resistance_ohm.clear();
  missing.via_resistance_ohm["via"] = 7;
  EXPECT_THROW(routed_rc(f.tech, f.fp, f.net, "a:A", pins(), missing), std::invalid_argument);
}
using namespace physical;
TEST(RoutedRc, CouplingProfileFollowsAdjacentTrackOccupancy) {
  Fixture f;
  f.tech.layers["M2"].pitch_y = .05;  // 50 DBU between M2 tracks
  f.net.name = "n";
  Net other;
  other.name = "m";
  other.wires.push_back({"FIXED", {{"M2", {}, {}, {Route_point{100, 150, 0}, Route_point{600, 150, 0}}}}});
  f.fp.nets = {f.net, other};
  auto coupled = model();
  coupled.coupling_ff_um["M2"] = {1, 4};
  coupled.via_ff = .5;
  const auto tracks = route_tracks(f.tech, f.fp);
  // Half of one adjacent track is another net's metal: 1 um x (1 + 4 x 0.5) fF/um, and 0.5 fF at each of the two vias.
  EXPECT_NEAR(capacitance(routed_rc(f.tech, f.fp, f.fp.nets[0], "a:A", pins(), coupled, nullptr, nullptr, &tracks)), 4, 1e-9);
  // Without the tracks the platform's layer C stays.
  EXPECT_NEAR(capacitance(routed_rc(f.tech, f.fp, f.fp.nets[0], "a:A", pins(), coupled)), 3, 1e-9);
  // An empty neighbourhood is the ground part alone.
  f.fp.nets.resize(1);
  const auto alone = route_tracks(f.tech, f.fp);
  EXPECT_NEAR(capacitance(routed_rc(f.tech, f.fp, f.fp.nets[0], "a:A", pins(), coupled, nullptr, nullptr, &alone)), 2, 1e-9);
}
TEST(RoutedRc, CouplingOccupancyUsesTheDefTrackStep) {
  Fixture f;
  f.tech.layers["M2"].pitch_y = .05;  // LEF: 50 DBU
  f.fp.tracks = {
      {"Y", "M2", 30, 40, 70}
  };  // DEF: horizontal M2 tracks 70 DBU apart (y = 100 is one of them)
  f.net.name = "n";
  Net other;
  other.name = "m";
  other.wires.push_back({"FIXED", {{"M2", {}, {}, {Route_point{100, 150, 0}, Route_point{600, 150, 0}}}}});
  f.fp.nets = {f.net, other};
  auto coupled = model();
  coupled.coupling_ff_um["M2"] = {1, 4};
  coupled.via_ff = .5;
  auto tracks = route_tracks(f.tech, f.fp);
  EXPECT_EQ(tracks.step.at({"M2", true}), 70);
  EXPECT_EQ(tracks.adjacent(f.tech, f.fp.dbu, "M2", true), 70);
  // y = 150 is one LEF pitch away but not on the adjacent DEF track: ground part alone.
  EXPECT_NEAR(capacitance(routed_rc(f.tech, f.fp, f.fp.nets[0], "a:A", pins(), coupled, nullptr, nullptr, &tracks)), 2, 1e-9);
  // On the adjacent DEF track (y = 170), half covered: 1 um x (1 + 4 x 0.5) fF/um plus the two vias.
  f.fp.nets[1].wires.edit()[0].paths[0].steps = {
      Route_point{100, 170, 0},
      Route_point{600, 170, 0}
  };
  tracks = route_tracks(f.tech, f.fp);
  EXPECT_NEAR(capacitance(routed_rc(f.tech, f.fp, f.fp.nets[0], "a:A", pins(), coupled, nullptr, nullptr, &tracks)), 4, 1e-9);
  // And the pair: 0.5 um at 4 fF/um.
  const auto pairs = route_couplings(f.tech, f.fp, tracks, coupled);
  ASSERT_EQ(pairs.size(), 1u);
  EXPECT_NEAR(pairs[0].cap_ff, 2.0, 1e-9);
}
TEST(RoutedRc, CouplingPairsAreTheParallelOverlapOnAdjacentTracks) {
  Technology tech;
  tech.layers["M2"].pitch_y = .05;  // 50 DBU between horizontal M2 tracks
  tech.layers["M3"].pitch_x = .05;
  Floorplan fp;
  fp.dbu = 1000;
  fp.nets.resize(4);
  Route_tracks tracks;
  // Net 0 on y=100 over 0..1000 (in two touching pieces, unioned); net 1 on y=150 over 500..1500; net 2 on y=50 over
  // 900..1000 twice (the duplicate counts once); net 3 on y=200 (two tracks from net 0: no coupling to it).
  tracks
      .lines[{
          "M2", true, 100
  }]
      .spans = {{0, 600, 0}, {600, 1000, 0}};
  tracks
      .lines[{
          "M2", true, 150
  }]
      .spans = {{500, 1500, 1}};
  tracks
      .lines[{
          "M2", true, 50
  }]
      .spans = {{900, 1000, 2}, {900, 1000, 2}};
  tracks
      .lines[{
          "M2", true, 200
  }]
      .spans = {{0, 2000, 3}};
  // M3 is not in the profile: no coupling there.
  tracks
      .lines[{
          "M3", false, 100
  }]
      .spans = {{0, 1000, 0}};
  tracks
      .lines[{
          "M3", false, 150
  }]
      .spans = {{0, 1000, 1}};
  for (auto& [key, line] : tracks.lines) {
    for (const auto& [lo, hi, n] : line.spans) {
      line.longest = std::max(line.longest, hi - lo);
    }
  }
  Wire_coupling profile;
  profile.coupling_ff_um["M2"] = {1, 2};
  const auto pairs = route_couplings(tech, fp, tracks, profile);
  ASSERT_EQ(pairs.size(), 3u);
  EXPECT_EQ(pairs[0].a, 0u);  // 0-1: 500 DBU = 0.5 um at 2 fF/um
  EXPECT_EQ(pairs[0].b, 1u);
  EXPECT_NEAR(pairs[0].cap_ff, 1.0, 1e-9);
  EXPECT_EQ(pairs[1].a, 0u);  // 0-2: 0.1 um
  EXPECT_EQ(pairs[1].b, 2u);
  EXPECT_NEAR(pairs[1].cap_ff, 0.2, 1e-9);
  EXPECT_EQ(pairs[2].a, 1u);  // 1-3: 500..1500 = 1 um
  EXPECT_EQ(pairs[2].b, 3u);
  EXPECT_NEAR(pairs[2].cap_ff, 2.0, 1e-9);
  // No coupling part in the profile: nothing.
  profile.coupling_ff_um["M2"] = {1, 0};
  EXPECT_TRUE(route_couplings(tech, fp, tracks, profile).empty());
}
}  // namespace livehd::placement
