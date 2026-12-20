// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "technology_rc.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <queue>
#include <vector>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
struct Technology_rc : ::testing::Test {
  physical::Technology tech;
  std::filesystem::path root;
  void SetUp() override {
    root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / ::testing::UnitTest::GetInstance()->current_test_info()->name();
    std::filesystem::create_directories(root);
    tech.routing_layers = {"M2", "M3"};
    tech.layers["M2"].direction = "HORIZONTAL";
    tech.layers["M3"].direction = "VERTICAL";
  }
  std::string write(const char* name, const std::string& data) {
    const auto path = root / name;
    std::ofstream(path) << data;
    return path.string();
  }
};
TEST_F(Technology_rc, PessimismScalesWireProductAndPreservesDefault) {
  const auto nominal = technology_wire_rc(tech, "", "", 3, 4);
  const auto unchanged = technology_wire_rc(tech, "", "", 3, 4, 1);
  EXPECT_DOUBLE_EQ(nominal.horizontal_r, unchanged.horizontal_r);
  EXPECT_DOUBLE_EQ(nominal.vertical_c, unchanged.vertical_c);
  for (double factor : {1.5, 2.}) {
    const auto wire = technology_wire_rc(tech, "", "", 3, 4, factor);
    EXPECT_DOUBLE_EQ(wire.horizontal_r, 3 * std::sqrt(factor));
    EXPECT_DOUBLE_EQ(wire.horizontal_c, 4 * std::sqrt(factor));
    EXPECT_NEAR(wire.horizontal_r * wire.horizontal_c, 12 * factor, 1e-12);
    EXPECT_NEAR(wire.vertical_r * wire.vertical_c, 12 * factor, 1e-12);
  }
  const auto file = write("rc.tcl", "set_cmd_units -resistance ohm -capacitance ff\nset_wire_rc -signal -resistance 3 -capacitance 4\n");
  const auto characterized = technology_wire_rc(tech, "", file, -1, -1, 2);
  EXPECT_DOUBLE_EQ(characterized.horizontal_r, 3 * std::sqrt(2.));
  EXPECT_DOUBLE_EQ(characterized.vertical_c, 4 * std::sqrt(2.));
  for (double invalid : {0., -1., .5, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    EXPECT_THROW(technology_wire_rc(tech, "", "", 3, 4, invalid), std::invalid_argument);
  }
}
TEST_F(Technology_rc, ExplicitOverrideAndLefFallbackKeepTheirUnits) {
  const auto explicit_rc = technology_wire_rc(tech, "", "missing", 3, 4);
  EXPECT_EQ(explicit_rc.horizontal_r, 3);
  EXPECT_EQ(explicit_rc.vertical_c, 4);
  auto& h = tech.layers.at("M2");
  h.width = .2;
  h.resistance = 2;
  h.capacitance = .3;
  h.edge_cap = .01;
  auto& v = tech.layers.at("M3");
  v.width = .1;
  v.resistance = 3;
  v.capacitance = .4;
  v.edge_cap = .02;
  const auto rc = technology_wire_rc(tech, "", "");
  EXPECT_DOUBLE_EQ(rc.horizontal_r, 10);
  EXPECT_DOUBLE_EQ(rc.horizontal_c, 80);
  EXPECT_DOUBLE_EQ(rc.vertical_r, 30);
  EXPECT_DOUBLE_EQ(rc.vertical_c, 80);
}
TEST_F(Technology_rc, CharacterizedSignalUsesMainLibraryUnitsAndDoesNotExecuteTcl) {
  const auto lib = write("cells.lib", R"(library(main) {
 pulling_resistance_unit : "1kohm";
 capacitive_load_unit(1,ff);
 cell(inv) { }
}
library(memory) { pulling_resistance_unit : "1ohm"; capacitive_load_unit(1,pf); }
)");
  const auto file = write("setRC.tcl", R"(# Technology data, not an executable input.
set_layer_rc -layer M2 -resistance .02 -capacitance .18
set_layer_rc -via V1 -resistance .0172
set_wire_rc -signal -resistance 3.23151E-02 \
 -capacitance 1.73323E-01
set_wire_rc -clock -resistance .05 -capacitance .14
)");
  const auto rc = technology_wire_rc(tech, lib, file);
  EXPECT_DOUBLE_EQ(rc.horizontal_r, 32.3151);
  EXPECT_DOUBLE_EQ(rc.vertical_r, 32.3151);
  EXPECT_DOUBLE_EQ(rc.horizontal_c, .173323);
  EXPECT_EQ(rc.source, file);
  const auto wires = technology_net_wire_rc(tech, lib, file);
  EXPECT_EQ(per_um(wires.signal), per_um(rc));
  EXPECT_DOUBLE_EQ(wires.clock.horizontal_r, 50);
  EXPECT_DOUBLE_EQ(wires.clock.vertical_c, .14);
  // Some libraries write their header units without quotes.
  const auto bare = write("bare.lib", "library(bare) {\n pulling_resistance_unit : 1ohm ;\n capacitive_load_unit(1, pf);\n cell(inv) { }\n}\n");
  const auto ohms = technology_wire_rc(tech, bare, file);
  EXPECT_DOUBLE_EQ(ohms.horizontal_r, .0323151);
  EXPECT_DOUBLE_EQ(ohms.horizontal_c, 173.323);
}
TEST_F(Technology_rc, CommonAndLayerSpecificCommandsApplyInOrder) {
  const std::string layers
      = "set_cmd_units -resistance ohm -capacitance ff\n"
        "set_layer_rc -layer M2 -resistance 10 -capacitance .2\n"
        "set_layer_rc -layer M3 -resistance 30 -capacitance .4\n";
  const auto split = technology_net_wire_rc(tech, "", write("split.tcl", layers + "set_wire_rc -clock -layer M3\nset_wire_rc -signal -layer M2\n"));
  EXPECT_EQ(split.signal.horizontal_r, 10);
  EXPECT_EQ(split.clock.horizontal_r, 30);
  EXPECT_DOUBLE_EQ(split.clock.vertical_c, .4);
  const auto common = technology_net_wire_rc(tech, "", write("common.tcl", layers + "set_wire_rc -clock -layer M3\nset_wire_rc -layer M2\n"));
  EXPECT_EQ(per_um(common.signal), per_um(common.clock));
  EXPECT_EQ(common.clock.horizontal_r, 10);
  const auto fallback = technology_net_wire_rc(tech, "", write("signal.tcl", layers + "set_wire_rc -signal -layer M3\n"));
  EXPECT_EQ(per_um(fallback.signal), per_um(fallback.clock));
}
TEST_F(Technology_rc, ExplicitFileUnitsAndLayerSelectionAreTechIndependent) {
  const auto file = write("rc.tcl", R"(set_cmd_units -time ns -resistance ohm -capacitance pf
set_layer_rc -layer M2 -resistance 12 -capacitance .001
set_layer_rc -layer M3 -resistance 13 -capacitance .002
)");
  const auto rc = technology_wire_rc(tech, "", file);
  EXPECT_EQ(rc.horizontal_r, 12);
  EXPECT_EQ(rc.horizontal_c, 1);
  EXPECT_EQ(rc.vertical_r, 13);
  EXPECT_EQ(rc.vertical_c, 2);
  const auto selected = technology_wire_rc(tech, "", write("layer.tcl", R"(set_cmd_units -resistance kohm -capacitance ff
set_layer_rc -layer M3 -resistance .013 -capacitance 2
set_wire_rc -signal -layer M3
)"));
  EXPECT_DOUBLE_EQ(selected.horizontal_r, 13);
  EXPECT_EQ(selected.horizontal_c, 2);
  EXPECT_EQ(selected.vertical_r, selected.horizontal_r);
}
TEST_F(Technology_rc, MissingOrAmbiguousTechnologyDataFailsInsteadOfGuessing) {
  EXPECT_THROW(technology_wire_rc(tech, "", ""), std::runtime_error);
  EXPECT_THROW(technology_wire_rc(tech, "", write("no_units.tcl", "set_wire_rc -signal -resistance 1 -capacitance 2\n")), std::runtime_error);
  for (const auto* value : {"nan", "inf", "-1", "$r", "[expr"}) {
    EXPECT_THROW(technology_wire_rc(tech, "",
                                    write("bad.tcl", std::string("set_cmd_units -resistance ohm -capacitance ff\nset_wire_rc -signal -resistance ") + value
                                                         + " -capacitance 2\n")),
                 std::runtime_error);
  }
  EXPECT_THROW(technology_wire_rc(tech, "", write("code.tcl", "exec touch sentinel\n")), std::runtime_error);
  EXPECT_FALSE(std::filesystem::exists(root / "sentinel"));
  EXPECT_THROW(technology_wire_rc(tech, "",
                                  write("unknown.tcl",
                                        "set_cmd_units -resistance ohm -capacitance ff\nset_wire_rc -signal -resistance 1 "
                                        "-capacitance 2 -corner arbitrary\n")),
               std::runtime_error);
}
TEST_F(Technology_rc, DistanceUnitsNormalizePerLengthValues) {
  const auto rc = technology_wire_rc(
      tech, "", write("distance.tcl", "set_cmd_units -resistance kohm -capacitance ff -distance nm\nset_wire_rc -signal -resistance .03 -capacitance .2\n"));
  EXPECT_DOUBLE_EQ(rc.horizontal_r, 30000);
  EXPECT_DOUBLE_EQ(rc.horizontal_c, 200);
}
TEST_F(Technology_rc, ClockLayersReplaceThePlatformClockWireWithTheDirectionAveragedLayers) {
  tech.routing_layers = {"M2", "M3", "M4", "M5", "M6"};
  for (const char* name : {"M2", "M3", "M4", "M5", "M6"}) {
    tech.layers[name].direction = (name[1] - '0') % 2 == 0 ? "HORIZONTAL" : "VERTICAL";
  }
  const auto file = write("rc.tcl",
                          "set_cmd_units -resistance ohm -capacitance ff\n"
                          "set_layer_rc -layer M2 -resistance 30 -capacitance 180\n"
                          "set_layer_rc -layer M3 -resistance 31 -capacitance 150\n"
                          "set_layer_rc -layer M4 -resistance 18 -capacitance 190\n"
                          "set_layer_rc -layer M5 -resistance 19 -capacitance 170\n"
                          "set_layer_rc -layer M6 -resistance 12 -capacitance 176\n"
                          "set_wire_rc -signal -resistance 32 -capacitance 173\n"
                          "set_wire_rc -clock -resistance 51 -capacitance 144\n");
  const auto platform = technology_net_wire_rc(tech, "", file);
  EXPECT_DOUBLE_EQ(platform.clock.horizontal_r, 51);
  // The empty specification keeps the platform value; the signal wire is never touched.
  const auto same = technology_net_wire_rc(tech, "", file, -1, -1, 1, std::nullopt, "");
  EXPECT_DOUBLE_EQ(same.clock.horizontal_c, 144);
  const auto range = technology_net_wire_rc(tech, "", file, -1, -1, 1, std::nullopt, "M5-M6");
  EXPECT_DOUBLE_EQ(range.clock.horizontal_r, 12);  // M6 is the only horizontal layer of the range
  EXPECT_DOUBLE_EQ(range.clock.horizontal_c, 176);  // no width or pitch: no evidence of a wider clock spacing
  EXPECT_DOUBLE_EQ(range.clock.vertical_r, 19);
  EXPECT_DOUBLE_EQ(range.clock.vertical_c, 170);
  EXPECT_DOUBLE_EQ(range.signal.horizontal_r, 32);
  EXPECT_NE(range.clock.source.find("M5,M6"), std::string::npos);
  const auto list = technology_net_wire_rc(tech, "", file, -1, -1, 1, std::nullopt, "M2,M4");
  EXPECT_DOUBLE_EQ(list.clock.horizontal_r, (30 + 18) / 2.);
  EXPECT_DOUBLE_EQ(list.clock.vertical_r, (30 + 18) / 2.);  // no vertical layer listed: the horizontal average
  // auto: the two highest characterized layers.
  const auto automatic = technology_net_wire_rc(tech, "", file, -1, -1, 1, std::nullopt, "auto");
  EXPECT_DOUBLE_EQ(automatic.clock.horizontal_r, 12);
  EXPECT_DOUBLE_EQ(automatic.clock.vertical_r, 19);
  // Pessimism applies to the layered clock wire like to the platform one.
  const auto pessimistic = technology_net_wire_rc(tech, "", file, -1, -1, 4, std::nullopt, "M5-M6");
  EXPECT_DOUBLE_EQ(pessimistic.clock.horizontal_r, 24);
  EXPECT_DOUBLE_EQ(pessimistic.clock.horizontal_c, 352);
  // Errors name the layer.
  EXPECT_THROW(technology_net_wire_rc(tech, "", file, -1, -1, 1, std::nullopt, "M9"), std::runtime_error);
  EXPECT_THROW(technology_net_wire_rc(tech, "", file, -1, -1, 1, std::nullopt, "M2-M3-M4"), std::runtime_error);
  for (const auto spec : {"M5,", "M5-", "M5,,M6"}) {
    EXPECT_THROW(technology_net_wire_rc(tech, "", file, -1, -1, 1, std::nullopt, spec), std::runtime_error);
  }
  // An explicit wire RC wins over everything.
  EXPECT_DOUBLE_EQ(technology_net_wire_rc(tech, "", file, 3, 4, 1, std::nullopt, "M5-M6").clock.horizontal_r, 3);
  // Without set_layer_rc lines, auto leaves the platform clock RC alone.
  const auto bare = write("bare.tcl",
                          "set_cmd_units -resistance ohm -capacitance ff\nset_wire_rc -clock -resistance 51 -capacitance "
                          "144\nset_wire_rc -signal -resistance 32 -capacitance 173\n");
  EXPECT_DOUBLE_EQ(technology_net_wire_rc(tech, "", bare, -1, -1, 1, std::nullopt, "auto").clock.horizontal_r, 51);
}
TEST_F(Technology_rc, ClockCouplingUsesPlacedDemandAndTheSelectedLayersTrackSpacing) {
  auto& h = tech.layers.at("M2");
  h.width = .1;
  h.pitch_y = .2;
  auto& v = tech.layers.at("M3");
  v.width = .1;
  v.pitch_x = .2;
  const auto rc = write("rc.tcl",
                        "set_cmd_units -resistance ohm -capacitance ff\n"
                        "set_layer_rc -layer M2 -resistance 3 -capacitance 6\n"
                        "set_layer_rc -layer M3 -resistance 4 -capacitance 8\n");
  const auto profile = read_wire_coupling(write("coupling.json", R"({"layers":{"M2":{"ground_ff_um":2,"coupling_ff_um":4}}})"));
  physical::Floorplan fp;
  fp.dbu = 1000;
  fp.die = {0, 0, 1000, 1000};
  fp.tracks = {
      {"Y", "M2", 100, 3, 400}
  };
  // One placed net spans 750 DBU horizontally and 100 vertically. Its
  // horizontal share of the 3,000 DBU of track is 1/4. The gap is 3x nominal.
  fp.terminals = {
      {"a", "n",  "INPUT"},
      {"b", "n", "OUTPUT"}
  };
  for (auto& port : fp.terminals) {
    port.status = physical::Status::PLACED;
  }
  fp.terminals[1].x = 750;
  fp.terminals[1].y = 100;
  fp.nets = {
      {"n", {{"PIN", "a"}, {"PIN", "b"}}}
  };
  Clock_wire_context context{&fp, &profile, placed_wire_span(fp, tech)};
  ASSERT_TRUE(context.placed_span);
  EXPECT_EQ(*context.placed_span, (Wire_span{750, 100}));
  const auto model = [&] { return technology_net_wire_rc(tech, "", rc, -1, -1, 1, {}, "auto", context); };
  const auto sparse = model();
  EXPECT_NEAR(sparse.clock.horizontal_c, 2 + 2 * .25 * 4 / 3, 1e-12);
  EXPECT_EQ(sparse.clock.horizontal_r, 3);
  EXPECT_EQ(sparse.clock.vertical_c, 8);  // independent nominal layer with no coupling profile
  EXPECT_EQ(sparse.signal.horizontal_c, 6);
  EXPECT_NE(sparse.clock.source.find("M2 placed track demand"), std::string::npos);
  context.placed_span = Wire_span{9000, 0};
  EXPECT_NEAR(model().clock.horizontal_c, 2 + 8. / 3, 1e-12);  // at most two occupied neighbors
  context.placed_span = Wire_span{};
  EXPECT_EQ(model().clock.horizontal_c, 2);
  fp.terminals[1].status = physical::Status::UNPLACED;
  context.placed_span = placed_wire_span(fp, tech);
  EXPECT_FALSE(context.placed_span);
  EXPECT_NEAR(model().clock.horizontal_c, 2 + 4. / 3, 1e-12);
  context.coupling = nullptr;
  EXPECT_DOUBLE_EQ(model().clock.horizontal_c, .90 * 6);
  h.capacitance = .005;
  h.edge_cap = .00075;  // 2 fF/um of LEF area and fringe combined
  EXPECT_NEAR(model().clock.horizontal_c, 2 + 4. / 3, 1e-12);
  fp.tracks.clear();
  EXPECT_EQ(model().clock.horizontal_c, 6);
  context.coupling = &profile;
  context.placed_span = Wire_span{2500, 0};  // 1/2 the capacity from the LEF pitch
  EXPECT_EQ(model().clock.horizontal_c, 6);
  const auto explicit_rc = technology_net_wire_rc(tech, "", rc, 10, 20, 4, {}, "auto", context);
  EXPECT_EQ(explicit_rc.clock.horizontal_c, 40);
}
TEST_F(Technology_rc, AssignedSpacingChangesOnlyItsClockNet) {
  tech.layers.at("M2").width = .1;
  tech.layers.at("M2").pitch_y = .2;
  const auto file = write("rc.tcl",
                          "set_cmd_units -resistance ohm -capacitance ff\n"
                          "set_layer_rc -layer M2 -resistance 1 -capacitance 6\n"
                          "set_wire_rc -signal -resistance 1 -capacitance 9\n");
  physical::Floorplan fp;
  fp.dbu = 1000;
  fp.snapshot_ndr.spacing["wide"].layers["M2"] = 300;
  fp.snapshot_ndr.net_rules = {
      {"wide_clock", "wide"},
      {      "data", "wide"}
  };
  fp.terminals = {
      {"a", "",  "INPUT"},
      {"b", "", "OUTPUT"}
  };
  for (auto& port : fp.terminals) {
    port.status = physical::Status::PLACED;
  }
  fp.terminals[1].x = 1000;
  for (const char* net : {"wide_clock", "ordinary_clock", "data"}) {
    fp.nets.push_back({
        net, {{"PIN", "a"}, {"PIN", "b"}},
         {},
         std::string_view(net) == "data" ? "SIGNAL" : "CLOCK"
    });
  }
  Wire_coupling profile;
  profile.coupling_ff_um["M2"] = {2, 4};
  const auto wire = technology_net_wire_rc(tech, "", file, -1, -1, 1, {}, "M2", {&fp, &profile});
  const auto result = estimate_floorplan_rc(fp, tech, wire);
  ASSERT_EQ(result.nets.size(), 3U);
  const auto cap = [&](size_t i) {
    double total = 0;
    for (const auto& node : result.nets[i].nodes) {
      total += node.capacitance_ff;
    }
    return total;
  };
  EXPECT_NEAR(cap(0), 2 + 4. / 3, 1e-9);
  EXPECT_NEAR(cap(1), 6., 1e-9);
  EXPECT_NEAR(cap(2), 9., 1e-9);
  fp.snapshot_ndr.library_rules.insert("wide");
  auto& characterized = tech.nondefault_rules["wide"].layers["M2"];
  characterized.width = .2;
  characterized.capacitance = .03;
  characterized.edge_cap = .001;
  const auto lef_rule = technology_net_wire_rc(tech, "", file, -1, -1, 1, {}, "M2", {&fp});
  EXPECT_DOUBLE_EQ(lef_rule.clock_by_rule.at("wide").horizontal_c, 8);  // LEF area at rule width plus two edges
  EXPECT_DOUBLE_EQ(lef_rule.clock.horizontal_c, 6);
}
TEST(Steiner_rc, NetsBeyondFluteDegreeAreTreesNotStars) {
  // 1500 sinks on a 1 um pitch line, driver at one end: a Steiner tree has
  // about 1500 um of wire; a star from the driver would have about 1.1 m.
  std::vector<std::pair<std::string, std::pair<double, double>>> pins{
      {"drv:Y", {0, 0}}
  };
  for (int i = 1; i <= 1500; ++i) {
    pins.emplace_back("s" + std::to_string(i) + ":A", std::pair{1000.0 * i, 1000.0 * (i % 3)});
  }
  Wire_rc wire;
  wire.horizontal_r = wire.vertical_r = 1;
  wire.horizontal_c = wire.vertical_c = 1;
  bool approximate = false;
  const auto rc = steiner_rc("drv:Y", pins, wire, 1000, &approximate);
  EXPECT_TRUE(approximate);
  double cap = 0;
  for (const auto& node : rc.nodes) {
    cap += node.capacitance_ff;
  }
  EXPECT_LT(cap, 3 * 1500.0 + 3 * 1500);  // tree length (with the 0..2 um zigzag), not a star
  EXPECT_GT(cap, 1400);
  // Every pin is connected to the driver.
  std::vector<std::vector<unsigned>> adjacent(rc.nodes.size());
  for (const auto& e : rc.edges) {
    adjacent[e.from].push_back(e.to);
    adjacent[e.to].push_back(e.from);
  }
  std::vector<bool> seen(rc.nodes.size(), false);
  std::queue<unsigned> todo;
  todo.push(0);
  seen[0] = true;
  while (!todo.empty()) {
    const auto n = todo.front();
    todo.pop();
    for (const auto m : adjacent[n]) {
      if (!seen[m]) {
        seen[m] = true;
        todo.push(m);
      }
    }
  }
  for (size_t i = 0; i < rc.nodes.size(); ++i) {
    if (!rc.nodes[i].pin.empty()) {
      EXPECT_TRUE(seen[i]) << rc.nodes[i].pin;
    }
  }
}
}  // namespace
TEST_F(Technology_rc, RoutedLayersRetainTheirOwnRcAndLumpedCutResistance) {
  tech.cut_layers["V2"].width = .018;
  tech.vias["VIA23"].resistance = 9;
  const auto file = write("routed.tcl", R"(set_cmd_units -resistance kohm -capacitance pf -distance nm
set_layer_rc -layer M2 -resistance .002 -capacitance .000003
set_layer_rc -layer M3 -resistance .001 -capacitance .000004
set_layer_rc -via V2 -resistance .007
set_wire_rc -signal -resistance .010 -capacitance .000009
)");
  const auto table = technology_route_rc(tech, "", file);
  EXPECT_DOUBLE_EQ(table.layers.at("M2").r, 2000);
  EXPECT_DOUBLE_EQ(table.layers.at("M2").c, 3);
  EXPECT_DOUBLE_EQ(table.layers.at("M3").r, 1000);
  EXPECT_DOUBLE_EQ(table.layers.at("M3").c, 4);
  EXPECT_DOUBLE_EQ(table.cut_resistance_ohm.at("V2"), 7);
  EXPECT_DOUBLE_EQ(table.via_resistance_ohm.at("VIA23"), 9);
  EXPECT_DOUBLE_EQ(technology_wire_rc(tech, "", file).horizontal_r, 10000);
}
TEST_F(Technology_rc, GenericSignalDoesNotInventCharacterizedRouteLayers) {
  const auto file = write("generic.tcl", R"(set_cmd_units -resistance ohm -capacitance ff
set_wire_rc -signal -resistance 2 -capacitance 3
)");
  EXPECT_TRUE(technology_route_rc(tech, "", file).layers.empty());
  EXPECT_DOUBLE_EQ(technology_wire_rc(tech, "", file).horizontal_c, 3);
  const auto bad = write("badcut.tcl", R"(set_cmd_units -resistance ohm -capacitance ff
set_layer_rc -via UNKNOWN -resistance 2
)");
  EXPECT_THROW(technology_route_rc(tech, "", bad), std::runtime_error);
}
TEST(Technology_rc_clock, PlanningUsesTheRuleOfMostClockNets) {
  Net_wire_rc wire{
      {1, 1, 1, 1,  "signal"},
      {1, 2, 1, 2, "default"}
  };
  wire.clock_by_rule.emplace("NDR2S", Wire_rc{1, .5, 1, .5, "ndr"});
  physical::Floorplan fp;
  fp.nets.push_back({"clk", {}, {}, "CLOCK"});
  EXPECT_EQ(dominant_clock_rc(wire, fp).source, "default");
  fp.snapshot_ndr.net_rules.emplace("clk", "NDR2S");
  EXPECT_EQ(dominant_clock_rc(wire, fp).source, "ndr");
  fp.nets.push_back({"clk_b", {}, {}, "CLOCK"});  // one net each way: the default rule wins the tie
  EXPECT_EQ(dominant_clock_rc(wire, fp).source, "default");
  fp.nets.push_back({"data", {}, {}, {}});  // a signal net's rule does not count
  fp.snapshot_ndr.net_rules.emplace("data", "NDR2S");
  EXPECT_EQ(dominant_clock_rc(wire, fp).source, "default");
  fp.nets.push_back({"clk_c", {}, {}, "CLOCK"});
  fp.snapshot_ndr.net_rules.emplace("clk_c", "NDR2S");
  EXPECT_EQ(dominant_clock_rc(wire, fp).source, "ndr");
}

TEST(Steiner_rc, ReportsGeometricLengthIndependentlyOfRcUnits) {
  const std::vector<std::pair<std::string, std::pair<double, double>>> pins{
      {"drv:Y", {1000, 1000}},
      {  "a:A", {4000, 5000}},
      {  "b:A", {4000, 5000}}
  };
  // An all-zero wire model is the ideal post-synthesis net: one junction,
  // independent of pin geometry, with no wire length (see steiner_rc and
  // Placement.ZeroWireTimingIsIndependentOfPinGeometry). Any nonzero model,
  // however small, reports the geometric Steiner length.
  for (double scale : {1e-12, 1., 100.}) {
    Wire_rc wire;
    wire.horizontal_r = wire.vertical_r = scale;
    wire.horizontal_c = wire.vertical_c = scale;
    const auto rc = steiner_rc("drv:Y", pins, wire, 1000);
    EXPECT_DOUBLE_EQ(rc.wire_length_um, 7);
  }
}

// The RC file and the Liberty header are parsed once per content: a rewritten file is read again, a line that
// fails keeps failing, and the header ends at the first `cell (` group, not at a longer word that ends in cell.
TEST_F(Technology_rc, RepeatedQueriesFollowTheFileContents) {
  const auto file = write("rc.tcl", "set_cmd_units -resistance ohm -capacitance ff\nset_wire_rc -signal -resistance 3 -capacitance 4\n");
  for (int i = 0; i < 2; ++i) {
    const auto wire = technology_wire_rc(tech, "", file);
    EXPECT_DOUBLE_EQ(wire.horizontal_r, 3);
    EXPECT_DOUBLE_EQ(wire.vertical_c, 4);
  }
  write("rc.tcl", "set_cmd_units -resistance kohm -capacitance ff\nset_wire_rc -signal -resistance 0.5 -capacitance 40\n");
  const auto rewritten = technology_wire_rc(tech, "", file);
  EXPECT_DOUBLE_EQ(rewritten.horizontal_r, 500);
  EXPECT_DOUBLE_EQ(rewritten.vertical_c, 40);
  // Same size, written right after the previous query: a size or timestamp key could not tell them apart.
  write("rc.tcl", "set_cmd_units -resistance kohm -capacitance ff\nset_wire_rc -signal -resistance 0.7 -capacitance 40\n");
  EXPECT_DOUBLE_EQ(technology_wire_rc(tech, "", file).horizontal_r, 700);
  const auto bad = write("bad.tcl", "set_cmd_units -resistance ohm -capacitance ff\nset_wire_rc -signal -resistance 3 -capacitance 4\nsource x.tcl\n");
  for (int i = 0; i < 2; ++i) {
    try {
      (void)technology_wire_rc(tech, "", bad);
      ADD_FAILURE() << "an unsupported command must throw";
    } catch (const std::runtime_error& error) {
      EXPECT_EQ(std::string(error.what()), bad + ":3: unsupported technology RC data command: source");
    }
  }
  const std::string header = R"(library(main) {
 lu_cell (x) { }
 pulling_resistance_unit : "1kohm";
 capacitive_load_unit(1,pf);
 cell (inv) { pulling_resistance_unit : "1ohm"; }
})";
  const auto units = write("units.tcl", "set_wire_rc -signal -resistance 2 -capacitance 3\n");
  const auto lib = write("cells.lib", header);
  for (int i = 0; i < 2; ++i) {
    for (const auto& wire : {technology_wire_rc(tech, lib, units), technology_wire_rc(tech, "main", units, -1, -1, 1, std::string_view(header))}) {
      EXPECT_DOUBLE_EQ(wire.horizontal_r, 2000);
      EXPECT_DOUBLE_EQ(wire.vertical_c, 3000);
    }
  }
  auto same_size = header;
  same_size.replace(same_size.find("1kohm"), 5, "2kohm");
  write("cells.lib", same_size);
  EXPECT_DOUBLE_EQ(technology_wire_rc(tech, lib, units).horizontal_r, 4000);
}
// Only the Liberty header is read from a file; a header longer than one read chunk, whose first cell group
// starts across a chunk boundary, still ends at that group.
TEST_F(Technology_rc, LongLibertyHeaderIsReadUpToTheFirstCell) {
  const auto units = write("units.tcl", "set_wire_rc -signal -resistance 2 -capacitance 3\n");
  for (const size_t pad : {size_t{65530}, size_t{200000}}) {
    std::string lib_text = "library(main) {\n /*" + std::string(pad, 'x') + "*/\n pulling_resistance_unit : \"1kohm\";\n";
    lib_text += " capacitive_load_unit(1,pf);\n" + std::string(70, ' ') + "cell" + std::string(70000, ' ') + "(inv) { }\n}\n";
    const auto lib = write("long.lib", lib_text);
    const auto wire = technology_wire_rc(tech, lib, units);
    EXPECT_DOUBLE_EQ(wire.horizontal_r, 2000);
    EXPECT_DOUBLE_EQ(wire.vertical_c, 3000);
    const auto from_text = technology_wire_rc(tech, "main", units, -1, -1, 1, std::string_view(lib_text));
    EXPECT_DOUBLE_EQ(from_text.horizontal_r, wire.horizontal_r);
    EXPECT_DOUBLE_EQ(from_text.vertical_c, wire.vertical_c);
  }
}

}  // namespace livehd::placement
