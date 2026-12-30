// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "physical.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>

#include "cell_edge_rules.hpp"
#include "core/diag.hpp"
#include "cut_rules.hpp"
#include "gtest/gtest.h"
#include "lef_writer.hpp"
#include "routing_geometry.hpp"
#include "routing_occupancy.hpp"
#include "routing_rules.hpp"
#include "zlib.h"
namespace livehd::physical {
namespace {
std::filesystem::path routing_lef() {
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "routing.lef";
  std::ofstream out(path);
  out << R"(VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
MANUFACTURINGGRID 0.001 ;
PROPERTYDEFINITIONS
 LAYER LEF58_RECTONLY STRING ;
END PROPERTYDEFINITIONS
LAYER M1
 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.036 ; WIDTH 0.018 ; SPACING 0.018 ;
 SPACING 0.04 SAMENET ;
END M1
LAYER V1
 TYPE CUT ; WIDTH 0.018 ; SPACING 0.018 ;
END V1
LAYER M2
 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.036 ; WIDTH 0.018 ; SPACING 0.018 ;
 AREA 0.000666 ; MINWIDTH 0.018 ; MAXWIDTH 0.5 ;
 SPACING 0.025 RANGE 0.036 0.1 ;
 SPACING 0.031 ENDOFLINE 0.025 WITHIN 0.02 PARALLELEDGE 0.025 WITHIN 0.02 TWOEDGES ;
 SPACINGTABLE PARALLELRUNLENGTH 0.0 0.2
  WIDTH 0.018 0.018 0.020
  WIDTH 0.1 0.030 0.040 ;
 MINSIZE 0.037 0.018 ;
 MINSTEP 0.01 MAXEDGES 2 ;
 PROPERTY LEF58_RECTONLY "RECTONLY ;" ;
END M2
LAYER V2
 TYPE CUT ; WIDTH 0.018 ; SPACING 0.036 CENTERTOCENTER ;
 ENCLOSURE BELOW 0.055 0.085 ; ENCLOSURE ABOVE 0.065 0.065 ;
END V2
VIA VIA12 DEFAULT
 RESISTANCE 5 ;
 LAYER M1 ; RECT -0.009 -0.011 0.009 0.011 ;
 LAYER V1 ; RECT -0.009 -0.009 0.009 0.009 ;
 LAYER M2 ; RECT -0.014 -0.009 0.014 0.009 ;
END VIA12
VIARULE M2_M1 GENERATE DEFAULT
 LAYER M1 ; ENCLOSURE 0.0 0.0 ; WIDTH 0.018 TO 0.5 ;
 LAYER M2 ; ENCLOSURE 0.002 0.0 ;
 LAYER V1 ; RECT -0.009 -0.009 0.009 0.009 ; SPACING 0.036 BY 0.036 ;
END M2_M1
SITE unit
 CLASS CORE ; SIZE 0.054 BY 0.27 ; SYMMETRY Y ;
END unit
MACRO inv
 CLASS CORE ; ORIGIN 0 0 ; SIZE 0.108 BY 0.27 ; SITE unit ;
END inv
END LIBRARY
)";
  return path;
}
}  // namespace
TEST(Physical, BacksideAndNamedTsvLandings) {
  const auto path = std::filesystem::path(testing::TempDir()) / "faces.lef";
  const auto load = [&](const std::string& endpoints, const std::string& extra = "") {
    std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
 LAYER LEF58_BACKSIDE STRING ;
 LAYER LEF58_TYPE STRING ;
END PROPERTYDEFINITIONS
LAYER rear TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 1 ; WIDTH 0.2 ;
 PROPERTY LEF58_BACKSIDE "BACKSIDE ;" ; END rear
LAYER first TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 1 ; WIDTH 0.2 ; END first
LAYER last TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 1 ; WIDTH 0.2 ; END last
LAYER tunnel TYPE CUT ; PROPERTY LEF58_TYPE "TYPE TSV LAYER )"
                        << endpoints << " ;\" ; " << extra << " END tunnel\nEND LIBRARY\n";
    return read_lef({path.string()});
  };
  auto t = load("rear last");
  EXPECT_EQ(routing_stack_base(t), 1);
  EXPECT_TRUE(t.layers.at("rear").rules.modeled_properties.contains("LEF58_BACKSIDE"));
  Floorplan fp;
  fp.dbu = 1000;
  auto& shapes = t.vias["bridge"].shapes;
  shapes = {
      {  "rear",       {0, 0, .2, .2}},
      {"tunnel", {.02, .02, .18, .18}},
      {  "last",       {0, 0, .2, .2}}
  };
  EXPECT_EQ(via_geometry(t, fp, {"bridge"}).size(), 3u);
  shapes.back().layer = "first";
  EXPECT_THROW(via_geometry(t, fp, {"bridge"}), std::runtime_error);
  EXPECT_THROW(load("rear unknown"), std::runtime_error);
  EXPECT_THROW(load("rear last", R"(PROPERTY LEF58_BACKSIDE "BACKSIDE ;" ;)"), std::runtime_error);
}

TEST(Physical, GzipLibraryPreservesSitePatternsAndExcludesRegionFromRouting) {
  const auto path = std::filesystem::path(testing::TempDir()) / "sites.lef.gz";
  const std::string source = R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
 LAYER LEF58_REGION STRING ;
END PROPERTYDEFINITIONS
LAYER region TYPE ROUTING ; PROPERTY LEF58_REGION "REGION ;" ; END region
SITE child CLASS CORE ; SIZE 1 BY 2 ; SYMMETRY Y ; END child
SITE hybrid CLASS CORE ; SIZE 1 BY 4 ; SYMMETRY X Y R90 ; ROWPATTERN child N child FS ; END hybrid
END LIBRARY
)";
  const auto file = gzopen(path.c_str(), "wb");
  ASSERT_NE(file, nullptr);
  const auto bytes = gzwrite(file, source.data(), static_cast<unsigned>(source.size()));
  ASSERT_EQ(gzclose(file), Z_OK);
  ASSERT_EQ(bytes, source.size());
  const auto tech = read_lef({path.string()});
  EXPECT_TRUE(tech.routing_layers.empty());
  const auto& site = tech.sites.at("hybrid");
  EXPECT_EQ(site.klass, "CORE");
  EXPECT_TRUE(site.symmetry_r90);
  EXPECT_EQ(site.row_pattern, (std::vector<std::pair<std::string, Orientation>>{
                                  {"child",  Orientation::N},
                                  {"child", Orientation::FS}
  }));
  std::filesystem::resize_file(path, std::filesystem::file_size(path) - 5);
  EXPECT_THROW(read_lef({path.string()}), std::runtime_error);
}
TEST(Physical, AFileTheReaderRefusesSaysWhereAndWhy) {
  const auto reason = [](const char* name, const std::string& text) -> std::string {
    const auto path = std::filesystem::path(testing::TempDir()) / name;
    std::ofstream(path) << text;
    try {
      path.extension() == ".lef" ? void(read_lef({path.string()})) : void(read_def(path.string()));
    } catch (const std::runtime_error& e) {
      return e.what();
    }
    return {};
  };
  const auto lef = reason("refused.lef", "VERSION 5.8 ;\nLAYER M1\n  TYPE ROUTING ;\n  DIRECTION SIDEWAYS ;\nEND M1\nEND LIBRARY\n");
  EXPECT_NE(lef.find("LEF read failed"), std::string::npos) << lef;
  EXPECT_NE(lef.find("line 4, on token SIDEWAYS"), std::string::npos) << lef;
  const auto def = reason("refused.def", "VERSION 5.8 ;\nDESIGN top ;\nUNITS DISTANCE SIDEWAYS 1000 ;\nEND DESIGN\n");
  EXPECT_NE(def.find("DEF read failed"), std::string::npos) << def;
  EXPECT_NE(def.find("line 3"), std::string::npos) << def;
  EXPECT_EQ(lef.find('\n'), std::string::npos);
}
TEST(Physical, LibraryEdgeTableChecksExactGapsAndDefaultBoundarySegments) {
  const auto path = std::filesystem::path(testing::TempDir()) / "edge_types.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
 LIBRARY LEF58_CELLEDGESPACINGTABLE STRING "CELLEDGESPACINGTABLE EDGETYPE 1 DEFAULT EXACT .05 ;" ;
 LIBRARY LEF58_METALWIDTHVIAMAP STRING "METALWIDTHVIAMAP VIA cut .02 .03 via1 VIA cut .04 .08 .01 .05 via2 PGVIA ; METALWIDTHVIAMAP USEVIACUTCLASS VIA cut .1 .1 via3 ;" ;
 MACRO LEF58_EDGETYPE STRING ;
END PROPERTYDEFINITIONS
MACRO a CLASS CORE ; SIZE 1 BY 1 ; PROPERTY LEF58_EDGETYPE "EDGETYPE TOP 1 RANGE .2 .7 ;" ; END a
MACRO b CLASS CORE ; SIZE 1 BY 1 ; END b
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  EXPECT_EQ(mapped_via(tech, "cut", .02, .03, false, "via1"), true);
  EXPECT_EQ(mapped_via(tech, "cut", .02, .03, false, "other"), false);
  EXPECT_EQ(mapped_via(tech, "cut", .04, .05, true, "via2"), true);
  EXPECT_FALSE(mapped_via(tech, "cut", .04, .05, false, "via2").has_value());
  EXPECT_TRUE(tech.width_via_rules.at("cut").back().use_cut_class);
  Floorplan fp;
  fp.components.push_back({"x", "a", Ann_place(0, 0, 0, 0)});
  fp.components.push_back({"y", "b", Ann_place(0, 1050, 0, 0)});
  for (auto& c : fp.components) {
    c.place.status = Status::PLACED;
  }
  const Cell_edge_rules rules(tech, fp.dbu);
  ASSERT_FALSE(rules.empty());
  EXPECT_THROW(rules.check(fp), std::runtime_error);
  fp.components[1].place.x = 700;
  EXPECT_NO_THROW(rules.check(fp));
  fp.components[1].place.x = 0;
  fp.components[1].place.y = 1049;
  EXPECT_NO_THROW(rules.check(fp));
}
TEST(Physical, TypelessLayerExtendsAKnownLayerWithoutReplacingIt) {
  const auto dir = std::filesystem::path(testing::TempDir());
  std::ofstream(dir / "ext_tech.lef") << R"(VERSION 5.8 ;
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.1 ; WIDTH 0.05 ; SPACING 0.06 ; AREA 0.01 ; END M1
LAYER V1 TYPE CUT ; WIDTH 0.05 ; SPACING 0.07 ; END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.1 ; WIDTH 0.05 ; SPACING 0.06 ; END M2
END LIBRARY
)";
  std::ofstream(dir / "ext_rules.lef") << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LAYER LEF58_AREA STRING ;
  LAYER LEF58_CUTCLASS STRING ;
END PROPERTYDEFINITIONS
LAYER M1 PROPERTY LEF58_AREA "AREA 0.02 ;" ; END M1
LAYER V1 PROPERTY LEF58_CUTCLASS "CUTCLASS VA WIDTH 0.05 ;" ; END V1
END LIBRARY
)";
  const auto tech = read_lef({(dir / "ext_tech.lef").string(), (dir / "ext_rules.lef").string()});
  // The extension neither retypes the cut layer nor replaces the routing rules read before it.
  EXPECT_EQ(tech.routing_layers, (std::vector<std::string>{"M1", "M2"}));
  EXPECT_EQ(tech.layer_types.at("V1"), "CUT");
  EXPECT_FALSE(tech.layers.contains("V1"));
  const auto& m1 = tech.layers.at("M1");
  EXPECT_EQ(m1.width, 0.05);
  EXPECT_EQ(m1.direction, "HORIZONTAL");
  ASSERT_EQ(m1.rules.spacing.size(), 1u);
  EXPECT_EQ(m1.rules.spacing.front().distance, 0.06);
  EXPECT_EQ(m1.rules.area, 0.02);
  EXPECT_EQ(tech.cut_layers.at("V1").spacing, std::vector<double>{0.07});
  EXPECT_TRUE(tech.cut_layers.at("V1").properties.contains("LEF58_CUTCLASS"));
}
TEST(Physical, PortsNormalizeCornersSkipEmptyPortsAndKeepTristateAsOutput) {
  const auto path = std::filesystem::path(testing::TempDir()) / "ports.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  PIN LEF58_MUSTJOINALLPORTS STRING ;
END PROPERTYDEFINITIONS
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.1 ; WIDTH 0.05 ; SPACING 0.06 ; END M1
MACRO c CLASS CORE ; SIZE 1 BY 1 ;
  PIN Z DIRECTION OUTPUT TRISTATE ; USE SIGNAL ;
    PROPERTY LEF58_MUSTJOINALLPORTS "MUSTJOINALLPORTS ;" ;
    PORT LAYER M1 ; RECT 0.2 0.3 0.1 0.1 ; END
    PORT END
  END Z
  OBS LAYER M1 ; RECT 0.9 0.8 0.6 0.5 ; END
END c
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  const auto& macro = tech.macros.at("c");
  const auto& pin = macro.pins.at("Z");
  // A tristate output drives its net like any other output.
  EXPECT_EQ(pin.direction, "OUTPUT");
  EXPECT_TRUE(pin.tristate);
  ASSERT_EQ(pin.shapes.size(), 1u);
  EXPECT_EQ(pin.shapes.front().rect, (Rect{0.1, 0.1, 0.2, 0.3}));
  // The PORT without geometry is no second endpoint for MUSTJOINALLPORTS.
  EXPECT_TRUE(pin.must_join_all_ports);
  EXPECT_EQ(pin.port_count(), 1u);
  EXPECT_EQ(pin.access_count(), 1u);
  ASSERT_EQ(macro.obstructions.size(), 1u);
  EXPECT_EQ(macro.obstructions.front().rect, (Rect{0.6, 0.5, 0.9, 0.8}));
  EXPECT_NE(write_lef_macros(tech.macros, tech.dbu).find("DIRECTION OUTPUT TRISTATE ;"), std::string::npos);
}
TEST(Physical, R90SymmetryOnlyAddsRotationsOfSquareMasters) {
  Macro m;
  m.width = m.height = 1;
  m.symmetry_r90 = m.symmetry_y = true;
  EXPECT_TRUE(orientation_allowed(m, Orientation::FN));
  EXPECT_TRUE(orientation_allowed(m, Orientation::W));
  EXPECT_TRUE(orientation_allowed(m, Orientation::E));
  EXPECT_FALSE(orientation_allowed(m, Orientation::FS));  // needs X
  EXPECT_FALSE(orientation_allowed(m, Orientation::S));   // needs X and Y
  EXPECT_FALSE(orientation_allowed(m, Orientation::FW));
  m.symmetry_x = true;
  EXPECT_TRUE(orientation_allowed(m, Orientation::S));
  EXPECT_TRUE(orientation_allowed(m, Orientation::FE));
  m.width = 2;  // row packers keep the master dimensions
  EXPECT_FALSE(orientation_allowed(m, Orientation::W));
  EXPECT_TRUE(orientation_allowed(m, Orientation::FS));
  m.symmetry_r90 = false;
  m.width = 1;
  EXPECT_FALSE(orientation_allowed(m, Orientation::E));
}
TEST(Physical, WidthViaMapAcceptsViaNamesThatDoNotStartWithALetter) {
  Technology tech;
  tech.library_rules["LEF58_METALWIDTHVIAMAP"] = {"METALWIDTHVIAMAP VIA cut .02 .03 _v1 VIA cut .05 .06 .07 .08 1x2 ;"};
  read_width_via_rules(tech);
  EXPECT_EQ(mapped_via(tech, "cut", .02, .03, false, "_v1"), true);
  EXPECT_EQ(mapped_via(tech, "cut", .055, .075, false, "1x2"), true);
  EXPECT_EQ(mapped_via(tech, "cut", .055, .075, false, "_v1"), false);
}
TEST(Physical, CellRowEdgesOfAMultiRowMasterUseTheCoreRowHeight) {
  Technology tech;
  tech.sites["row"] = {0.19, 1.4};
  tech.sites["row"].klass = "CORE";
  tech.sites["double"] = {0.19, 2.8};
  tech.sites["double"].klass = "core";
  tech.library_rules["LEF58_CELLEDGESPACINGTABLE"] = {"CELLEDGESPACINGTABLE EDGETYPE A B 0.4 ;"};
  auto& tall = tech.macros["tall"];
  tall.width = 0.76;
  tall.height = 2.8;
  tall.site = "double";
  tall.properties.push_back({"LEF58_EDGETYPE", "EDGETYPE LEFT A CELLROW 2 ;", 'S'});
  auto& one = tech.macros["one"];
  one.width = 0.76;
  one.height = 1.4;
  one.site = "row";
  one.properties.push_back({"LEF58_EDGETYPE", "EDGETYPE RIGHT B ;", 'S'});
  Floorplan fp;
  fp.components.push_back({"u1", "one", Ann_place(40, 1400, 0, 0)});
  fp.components.push_back({"u2", "tall", Ann_place(1000, 0, 0, 0)});
  for (auto& c : fp.components) {
    c.place.status = Status::PLACED;
  }
  const Cell_edge_rules rules(tech, fp.dbu);
  // The second cell row of the two-row master faces u1 across 200 DBU; its first row carries no edge type.
  EXPECT_THROW(rules.check(fp), std::runtime_error);
  fp.components[0].place.y = 0;
  EXPECT_NO_THROW(rules.check(fp));
  fp.components[0].place.y = 1400;
  fp.components[0].place.x = -160;
  EXPECT_NO_THROW(rules.check(fp));
  // A repeated pair keeps its minimum and every forbidden exact gap.
  tech.library_rules["LEF58_CELLEDGESPACINGTABLE"] = {"CELLEDGESPACINGTABLE EDGETYPE A B 0.4 EDGETYPE A B EXACT 0.5 ;"};
  const Cell_edge_rules both(tech, fp.dbu);
  fp.components[0].place.x = 40;  // 200 DBU: below the minimum
  EXPECT_THROW(both.check(fp), std::runtime_error);
  fp.components[0].place.x = -260;  // exactly 500 DBU
  EXPECT_THROW(both.check(fp), std::runtime_error);
  fp.components[0].place.x = -261;
  EXPECT_NO_THROW(both.check(fp));
}
TEST(Physical, ClassicArrayAndOrthogonalCutRulesBoundSeparateVias) {
  const auto path = std::filesystem::path(testing::TempDir()) / "cutarray.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
LAYER V1 TYPE CUT ; WIDTH .02 ; SPACING .015 ;
  SPACING .12 ADJACENTCUTS 2 WITHIN .2 EXCEPTSAMEPGNET ;
  ARRAYSPACING LONGARRAY WIDTH .08 CUTSPACING .02 ARRAYCUTS 2 SPACING .06 ARRAYCUTS 3 SPACING .09 ;
  SPACINGTABLE ORTHOGONAL WITHIN .01 SPACING .1 WITHIN .02 SPACING .08 ;
END V1
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  const auto& cut = tech.cut_layers.at("V1");
  ASSERT_TRUE(cut.array_spacing);
  EXPECT_TRUE(cut.array_spacing->long_array);
  EXPECT_EQ(cut.array_spacing->cuts.size(), 2);
  EXPECT_EQ(cut.orthogonal_spacing.size(), 2);
  ASSERT_EQ(cut.qualified_spacing.size(), 1);
  ASSERT_TRUE(cut.qualified_spacing.front().adjacent);
  EXPECT_EQ(cut.qualified_spacing.front().adjacent->first, 2);
  EXPECT_DOUBLE_EQ(cut.qualified_spacing.front().adjacent->second, .2);
  EXPECT_TRUE(cut.qualified_spacing.front().except_same_pg);
  EXPECT_EQ(signal_cut_spacing(cut, 1000), 120);
}
TEST(Physical, LefViaGeometryAndGenerationRules) {
  const auto tech = read_lef({routing_lef().string()});
  EXPECT_EQ(tech.routing_layers, (std::vector<std::string>{"M1", "M2"}));
  EXPECT_FALSE(tech.layers.contains("V1"));
  ASSERT_EQ(tech.cut_layers.size(), 2);
  EXPECT_DOUBLE_EQ(tech.cut_layers.at("V1").width, .018);
  EXPECT_EQ(tech.cut_layers.at("V1").spacing, (std::vector<double>{.018}));
  EXPECT_TRUE(tech.cut_layers.at("V1").unsupported.empty());
  EXPECT_TRUE(tech.cut_layers.at("V2").spacing.empty());
  EXPECT_EQ(tech.cut_layers.at("V2").enclosure[0], (std::array<double, 2>{.055, .085}));
  EXPECT_EQ(tech.cut_layers.at("V2").enclosure[1], (std::array<double, 2>{.065, .065}));
  const auto& v2 = tech.cut_layers.at("V2");
  ASSERT_EQ(v2.qualified_spacing.size(), 1);
  EXPECT_TRUE(v2.qualified_spacing[0].center_to_center);
  EXPECT_TRUE(v2.unsupported.empty());
  EXPECT_EQ(signal_cut_spacing(v2, 1000), 36);
  const auto& via = tech.vias.at("VIA12");
  EXPECT_TRUE(via.is_default);
  EXPECT_DOUBLE_EQ(via.resistance, 5);
  ASSERT_EQ(via.shapes.size(), 3);
  EXPECT_EQ(via.shapes[0], (Shape{
                               "M1", {-.009, -.011, .009, .011}
  }));
  EXPECT_TRUE(via.unsupported.empty());
  const auto& rule = tech.via_rules.at("M2_M1");
  EXPECT_TRUE(rule.generate);
  EXPECT_TRUE(rule.is_default);
  EXPECT_TRUE(rule.unsupported.empty());
  ASSERT_EQ(rule.layers.size(), 3);
  EXPECT_EQ(rule.layers[0].width, (std::array<double, 2>{.018, .5}));
  EXPECT_EQ(rule.layers[1].enclosure, (std::array<double, 2>{.002, 0}));
  EXPECT_EQ(rule.layers[2].name, "V1");
  EXPECT_EQ(rule.layers[2].cut, (Rect{-.009, -.009, .009, .009}));
  // A 36 nm cut pitch is distinct from the 18 nm edge spacing of V1.
  EXPECT_EQ(rule.layers[2].spacing, (std::array<double, 2>{.036, .036}));
}
TEST(Physical, PortAndObstructionPathsAndVias) {
  const auto path = routing_lef();
  std::ifstream input(path);
  const std::string original((std::istreambuf_iterator<char>(input)), {});
  input.close();
  for (const bool pin : {false, true}) {
    for (const std::string shape : {"PATH 0.01 0.01 0.08 0.01 ;", "VIA 0.04 0.04 VIA12 ;"}) {
      auto text = original;
      const auto geometry = (pin ? "PIN A\n DIRECTION INPUT ;\n PORT\n" : "OBS\n") + std::string(" LAYER M1 ;\n WIDTH 0.018 ;\n RECT 0.01 0.01 0.03 0.03 ;\n ")
                            + shape + "\n END\n" + (pin ? "END A\n" : "");
      text.insert(text.find("END inv"), geometry);
      {
        std::ofstream output(path);
        output << text;
      }
      const auto tech = read_lef({path.string()});
      const auto& macro = tech.macros.at("inv");
      const auto& shapes = pin ? macro.pins.at("A").shapes : macro.obstructions;
      ASSERT_EQ(shapes.size(), shape.starts_with("PATH") ? 2 : 4);
      if (shape.starts_with("PATH")) {
        EXPECT_NEAR(shapes.back().rect.xh, .089, 1e-9);
      } else {
        EXPECT_EQ(shapes.back().layer, "M2");
        EXPECT_NEAR(shapes.back().rect.xl, .026, 1e-9);
      }
    }
  }
}
TEST(Physical, PinAndObstructionGeometryRulesAreNotDiscarded) {
  const auto path = routing_lef();
  std::ifstream input(path);
  const std::string original((std::istreambuf_iterator<char>(input)), {});
  input.close();
  for (const bool pin : {false, true}) {
    for (const std::string rule : {"LAYER M1 SPACING 0.03 ; RECT 0 0 0.03 0.03 ;", "LAYER M1 DESIGNRULEWIDTH 0.05 ; RECT 0 0 0.03 0.03 ;",
                                   "LAYER M1 ; RECT MASK 1 0 0 0.03 0.03 ;", "LAYER M1 ; POLYGON MASK 1 0 0 0.03 0 0.03 0.03 0 0.03 ;"}) {
      auto text = original;
      text.insert(text.find("END inv"), (pin ? "PIN A\n DIRECTION INPUT ;\n PORT\n" : "OBS\n") + rule + "\n END\n" + (pin ? "END A\n" : ""));
      {
        std::ofstream output(path);
        output << text;
      }
      const auto tech = read_lef({path.string()});
      const auto& macro = tech.macros.at("inv");
      const auto& shapes = pin ? macro.pins.at("A").shapes : macro.obstructions;
      ASSERT_EQ(shapes.size(), 1);
      const auto& qualifier = shapes.front().obstruction_rule;
      if (rule.find(" MASK ") != std::string::npos) {
        EXPECT_EQ(qualifier.mask, 1);
      } else if (rule.find(" SPACING ") != std::string::npos) {
        EXPECT_EQ(qualifier, (Obstruction_rule{Obstruction_rule::spacing, .03, false, 0, pin}));
      } else {
        EXPECT_EQ(qualifier, (Obstruction_rule{Obstruction_rule::design_rule_width, .05, false, 0, pin}));
      }
    }
  }
}
TEST(Physical, ColoredPortArraysSurviveMirroringAndLefExport) {
  const auto path = routing_lef();
  std::ifstream source(path);
  std::string text((std::istreambuf_iterator<char>(source)), {});
  text.insert(text.find(" DIRECTION VERTICAL"), " MASK 2 ;");
  text.insert(text.find(" WIDTH 0.018", text.find("LAYER V1")), " MASK 2 ;");
  text.replace(text.find("RECT -0.009 -0.009 0.009 0.009"), 4, "RECT MASK 2");
  text.insert(text.find("END inv"), R"(PIN A
    DIRECTION INPUT ;
    PORT
      CLASS CORE ;
      LAYER M1 DESIGNRULEWIDTH 0.05 ;
      RECT MASK 2 ITERATE 0 0 0.01 0.02 DO 2 BY 2 STEP 0.02 0.03 ;
      LAYER M1 ;
      PATH MASK 1 ITERATE 0.01 0.08 0.03 0.08 DO 2 BY 1 STEP 0.04 0 ;
      POLYGON MASK 2 ITERATE 0 0.1 0.01 0.1 0.01 0.11 0 0.11 DO 1 BY 2 STEP 0 0.02 ;
      VIA ITERATE MASK 012 0.02 0.18 VIA12 DO 2 BY 1 STEP 0.04 0 ;
    END
    PORT
      LAYER M1 SPACING 0 ;
      RECT MASK 2 0 0.23 0.01 0.25 ;
    END
  END A
)");
  std::ofstream(path) << text;
  const auto tech = read_lef({path.string()});
  const auto& macro = tech.macros.at("inv");
  const auto& shapes = macro.pins.at("A").shapes;
  ASSERT_TRUE(tech.vias.at("VIA12").unsupported.empty());
  const auto route_via = via_geometry(tech, Floorplan{}, {"VIA12"});
  EXPECT_EQ(route_via.at(1).obstruction_rule.mask, 0);  // an uncolored instance of the colored master
  ASSERT_EQ(shapes.size(), 15);
  EXPECT_TRUE(macro.blocked_layers.empty());
  EXPECT_TRUE(macro.obstructions.empty());
  EXPECT_EQ(shapes[3], (Shape{
                           "M1", {.02, .03, .03, .05},
                            {Obstruction_rule::design_rule_width, .05, false, 2, true}
  }));
  EXPECT_NEAR(shapes[5].rect.xh, .079, 1e-12);  // default layer width, square end
  EXPECT_EQ(shapes[5].obstruction_rule.mask, 1);
  EXPECT_NEAR(shapes[7].rect.yh, .13, 1e-12);
  EXPECT_EQ(shapes[7].obstruction_rule.mask, 2);
  EXPECT_EQ(shapes[9].layer, "M1");
  EXPECT_EQ(shapes[9].obstruction_rule.mask, 2);
  EXPECT_EQ(shapes[11].layer, "V1");
  EXPECT_EQ(shapes[11].obstruction_rule.mask, 1);
  EXPECT_EQ(shapes[13].layer, "M2");
  EXPECT_EQ(shapes[13].obstruction_rule.mask, 0);
  EXPECT_NEAR(shapes[13].rect.xl, .046, 1e-12);

  Floorplan fp;
  Ann_place location(100, 200, 108, 270);
  location.status = Status::PLACED;
  location.orientation = Orientation::FN;
  fp.components.push_back({"u", "inv", location});
  fp.nets.push_back({"signal", {{"u", "A"}}});
  const auto occupancy = routing_occupancy(tech, fp, 64);
  const auto ids = occupancy.query("M1", {180, 235, 181, 236}, 0);
  ASSERT_EQ(ids.size(), 1);
  const auto placed = occupancy.at(ids.front());
  EXPECT_EQ(placed.net, "signal");
  EXPECT_EQ(placed.shape, (Shape{
                              "M1", {178, 230, 188, 250},
                               shapes[3].obstruction_rule
  }));

  // Round-trip through a separate macro LEF, as a library consumer would.
  const auto out = path.parent_path() / "abstract.lef";
  std::ofstream(out) << write_lef_macros(
      {
          {"copy", macro}
  },
      tech.dbu);
  const auto back = read_lef({path.string(), out.string()});
  const auto& copied = back.macros.at("copy").pins.at("A").shapes;
  ASSERT_EQ(copied.size(), shapes.size());
  for (size_t i = 0; i < shapes.size(); ++i) {
    EXPECT_EQ(copied[i].layer, shapes[i].layer);
    EXPECT_EQ(copied[i].obstruction_rule, shapes[i].obstruction_rule);
    EXPECT_EQ(snapped_dbu(placed_rect(macro, location, fp.dbu, copied[i].rect), 1e-6), snapped_dbu(placed_rect(macro, location, fp.dbu, shapes[i].rect), 1e-6));
  }
  text.replace(text.find("RECT MASK 2 ITERATE"), 11, "RECT MASK 3");
  std::ofstream(path) << text;
  EXPECT_THROW(read_lef({path.string()}), std::runtime_error);
}
TEST(Physical, ObstructionTechnologyDefaultsArraysAndSpacingLimit) {
  const auto path = routing_lef();
  std::ifstream source(path);
  const std::string base((std::istreambuf_iterator<char>(source)), {});
  auto text = base;
  text.insert(text.find("LAYER M1"),
              "LAYER I1 TYPE IMPLANT ; WIDTH 0.05 ; SPACING 0.02 ; END I1\nLAYER I2 TYPE IMPLANT ; SPACING 0.03 LAYER I1 ; END "
              "I2\nLAYER FP TYPE OVERLAP ; END FP\n");
  text.replace(text.find("TYPE CUT ;"), 10, "TYPE CUT ; MASK 2 ;");
  text.replace(text.find("LAYER V1 ; RECT -0.009 -0.009 0.009 0.009 ;"), std::string_view("LAYER V1 ; RECT -0.009 -0.009 0.009 0.009 ;").size(),
               "LAYER V1 ; RECT MASK 1 -0.009 -0.009 0.009 0.009 ; RECT MASK 2 0.02 -0.009 0.038 0.009 ;");
  text.insert(text.find("VIA VIA12"),
              "LAYER M3 TYPE ROUTING ; DIRECTION HORIZONTAL ; WIDTH 0.018 ; PITCH 0.04 ; SPACING 0.018 ; SPACING 0.03 RANGE 0.05 "
              "0.2 ; END M3\n");
  text.insert(text.find("END inv"), R"(OBS
    LAYER M2 ; RECT ITERATE 0 0 0.1 0.1 DO 2 BY 1 STEP 0.2 0 ;
    VIA MASK 020 0.01 0.01 VIA12 ;
    LAYER M2 SPACING 0.04 ; RECT 0 0 0.02 0.02 ;
    END
)");
  std::ofstream(path) << text;
  const auto tech = read_lef({path.string()});
  EXPECT_EQ(tech.clearance_measure, Clearance_measure::euclidean);
  EXPECT_DOUBLE_EQ(tech.implant_layers.at("I2").spacing.at("I1"), .03);
  EXPECT_DOUBLE_EQ(tech.implant_layers.at("I1").width, .05);
  EXPECT_TRUE(tech.overlap_layers.contains("FP"));
  const auto& shapes = tech.macros.at("inv").obstructions;
  ASSERT_EQ(shapes.size(), 7);
  EXPECT_DOUBLE_EQ(shapes[1].rect.xl, .2);
  EXPECT_EQ(effective_obs_rule(tech, shapes.front()), (Obstruction_rule{Obstruction_rule::design_rule_width, .018}));
  EXPECT_EQ(shapes[3].obstruction_rule.mask, 2);
  EXPECT_EQ(shapes[4].obstruction_rule.mask, 1);
  const auto abstract = write_lef_macros(tech.macros, tech.dbu);
  EXPECT_NE(abstract.find("RECT MASK 2"), std::string::npos);
  text.insert(text.find("UNITS"), "USEMINSPACING OBS OFF ;\nCLEARANCEMEASURE MAXXY ;\n");
  std::ofstream(path) << text;
  const auto off = read_lef({path.string()});
  const auto wire_clears = [&](const Technology& t) {
    Shape wide{
        "M3", {0, 0, 100, 100}
    };
    wide.obstruction_rule = effective_obs_rule(t, wide);
    return check_metal_spacing(t, t.dbu, wide,
                               {
                                   "M3", {120, 0, 138, 100}
    })
        .legal;
  };
  EXPECT_TRUE(wire_clears(tech));
  EXPECT_FALSE(wire_clears(off));
  EXPECT_EQ(off.clearance_measure, Clearance_measure::max_xy);
  EXPECT_EQ(effective_obs_rule(off, shapes.front()).kind, Obstruction_rule::layer_default);
  EXPECT_EQ(effective_obs_rule(off, shapes.back()), (Obstruction_rule{Obstruction_rule::spacing, .04}));
  text.replace(text.find("M2 SPACING 0.04"), std::string_view("M2 SPACING 0.04").size(), "M2 SPACING 0.041");
  std::ofstream(path) << text;
  EXPECT_THROW(read_lef({path.string()}), std::runtime_error);
}
TEST(Physical, GeneratedViaObstructionArrayKeepsCutAndLandingOffsets) {
  const auto path = routing_lef();
  std::ifstream source(path);
  std::string text((std::istreambuf_iterator<char>(source)), {});
  text.insert(text.find("SITE unit"), R"(VIA G
  VIARULE M2_M1 ;
  CUTSIZE 0.010 0.010 ;
  LAYERS M1 V1 M2 ;
  CUTSPACING 0.010 0.010 ;
  ENCLOSURE 0.002 0.002 0.004 0.004 ;
  ROWCOL 1 2 ;
  END G
)");
  text.insert(text.find("END inv"), "OBS\n VIA ITERATE 0.1 0.1 G DO 1 BY 2 STEP 0 0.2 ;\n END\n");
  std::ofstream(path) << text;
  const auto t = read_lef({path.string()});
  const auto& obs = t.macros.at("inv").obstructions;
  EXPECT_TRUE(t.vias.at("G").unsupported.empty());
  EXPECT_EQ(via_geometry(t, Floorplan{}, {"G"}).size(), 4u);
  ASSERT_EQ(obs.size(), 8);
  unsigned cuts = 0;
  for (const auto& s : obs) {
    const auto rect = snapped_dbu(placed_rect(t.macros.at("inv"), Ann_place(0, 0, 0, 0), t.dbu, s.rect), 1e-6);
    ASSERT_TRUE(rect);
    if (s.layer == "V1") {
      ++cuts;
      EXPECT_TRUE(rect->xl == 85 || rect->xl == 105);
      EXPECT_TRUE(rect->yl == 95 || rect->yl == 295);
      EXPECT_EQ(rect->xh - rect->xl, 10);
    } else {
      EXPECT_EQ(rect->xh - rect->xl, s.layer == "M1" ? 34 : 38);
    }
  }
  EXPECT_EQ(cuts, 4);
}
TEST(Physical, AbuttingImplantsShareWidthAndRespectBothSpacingDirections) {
  Technology tech;
  tech.implant_layers["A"] = {1., {{"A", .4}}};
  tech.implant_layers["B"] = {0., {{"A", .5}}};
  tech.macros["a"].obstructions = {
      {"A", {0, 0, .5, 1}}
  };
  tech.macros["b"].obstructions = {
      {"B", {0, 0, .5, 1}}
  };
  Floorplan fp;
  fp.dbu = 100;
  fp.components = {
      { "first", "a",   Ann_place(0, 0, 50, 100)},
      {"filler", "a",  Ann_place(50, 0, 50, 100)},
      {"second", "b", Ann_place(150, 0, 50, 100)}
  };
  EXPECT_NO_THROW(check_implant_rules(tech, fp));
  --fp.components[2].place.x;
  EXPECT_THROW(check_implant_rules(tech, fp), std::runtime_error);
  fp.components.pop_back();
  fp.components.pop_back();
  EXPECT_THROW(check_implant_rules(tech, fp), std::runtime_error);
  tech.implant_layers["A"].width = 0;
  fp.components.push_back({"next", "a", Ann_place(89, 0, 50, 100)});
  EXPECT_THROW(check_implant_rules(tech, fp), std::runtime_error);
  ++fp.components.back().place.x;
  EXPECT_NO_THROW(check_implant_rules(tech, fp));
}
TEST(Physical, PolygonPiecesContinueAcrossForeignLevelsAndLongDiagonalsUseTallerStrips) {
  const auto path = routing_lef();
  std::ifstream input(path);
  std::string text((std::istreambuf_iterator<char>(input)), {});
  input.close();
  // A U whose right arm narrows half way up: that level must not cut the left arm. Then a 5 um diagonal.
  text.insert(text.find("END inv"),
              "OBS\nLAYER M1 ; POLYGON 0 0 0.05 0 0.05 0.06 0.04 0.06 0.04 0.10 0.03 0.10 0.03 0.02 0.01 0.02 0.01 0.10 0 0.10 ;\n"
              "LAYER M2 ; POLYGON 0 0 5 0 0 5 ;\nEND\n");
  {
    std::ofstream output(path);
    output << text;
  }
  const auto tech = read_lef({path.string()});
  const auto& shapes = tech.macros.at("inv").obstructions;
  ASSERT_GT(shapes.size(), 4u);
  EXPECT_EQ(shapes[0].rect, (Rect{0, 0, .05, .02}));
  EXPECT_EQ(shapes[1].rect, (Rect{0, .02, .01, .10}));
  EXPECT_EQ(shapes[2].rect, (Rect{.03, .02, .05, .06}));
  EXPECT_EQ(shapes[3].rect, (Rect{.03, .06, .04, .10}));
  // A memory or an inductor abstract has thousands of such edges: each takes at most 1024 strips, and every strip
  // still encloses the polygon over its height.
  EXPECT_EQ(shapes.size() - 4, 1000u);
  double top = 0;
  for (size_t i = 4; i < shapes.size(); ++i) {
    const auto& r = shapes[i].rect;
    EXPECT_EQ(shapes[i].layer, "M2");
    EXPECT_DOUBLE_EQ(r.yl, top);
    EXPECT_DOUBLE_EQ(r.xl, 0);
    EXPECT_GE(r.xh, 5 - r.yl - 1e-9);
    EXPECT_LE(r.xh, 5 - r.yl + .001 + 1e-9);
    top = r.yh;
  }
  EXPECT_DOUBLE_EQ(top, 5);
}
TEST(Physical, Lef57NamesCountAndRulesWithoutACheckAreListedOnce) {
  const auto path = std::filesystem::path(testing::TempDir()) / "lef57_names.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
PROPERTYDEFINITIONS
  LAYER LEF57_MINSTEP STRING ;
  LAYER LEF57_CUTCLASS STRING ;
  LAYER LEF57_SPACING STRING ;
  LAYER LEF58_SPACING STRING ;
  LAYER LEF58_ENCLOSUREEDGE STRING ;
  LAYER LEF57_ANTENNACUMROUTINGPLUSCUT STRING ;
END PROPERTYDEFINITIONS
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.04 ; WIDTH 0.02 ; SPACING 0.02 ; SPACING 0.02 SAMENET ;
  PROPERTY LEF57_MINSTEP "MINSTEP 0.011 MAXEDGES 1 ;" ;
END M1
LAYER V1 TYPE CUT ; WIDTH 0.02 ; SPACING 0.02 ;
  PROPERTY LEF57_CUTCLASS "CUTCLASS one WIDTH 0.02 ;" ;
  PROPERTY LEF57_SPACING "SPACING 0.034 SAMEMASK ;" ;
  PROPERTY LEF58_ENCLOSUREEDGE "ENCLOSUREEDGE CUTCLASS one ABOVE 0.004 WIDTH 0.02 PARALLEL 0.03 WITHIN 0.02 ;" ;
END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.04 ; WIDTH 0.02 ; SPACING 0.02 ; END M2
LAYER V2 TYPE CUT ; WIDTH 0.02 ; SPACING 0.02 ;
  PROPERTY LEF58_SPACING "SPACING 0.028 SAMEMASK ;" ;
  PROPERTY LEF57_SPACING "SPACING 0.050 SAMEMASK ;" ;
END V2
LAYER M3 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.04 ; WIDTH 0.02 ; SPACING 0.02 ; END M3
END LIBRARY
)";
  auto& sink = livehd::diag::sink();
  sink.clear();
  const auto tech = read_lef({path.string()});
  ASSERT_EQ(tech.layers.at("M1").rules.min_step.size(), 1u);
  EXPECT_DOUBLE_EQ(tech.layers.at("M1").rules.min_step[0].distance, .011);
  EXPECT_EQ(cut_classes(tech.cut_layers.at("V1"), 1000).at("one"), (std::array<int64_t, 2>{20, 20}));
  EXPECT_EQ(conditional_cut_spacing_bound(tech.cut_layers.at("V1"), 1000), 34);
  EXPECT_EQ(conditional_cut_spacing_bound(tech.cut_layers.at("V2"), 1000), 28) << "the LEF58 name goes first";
  std::vector<std::string> lists;
  for (const auto& record : sink.records()) {
    if (record.code == "layer-rule-unchecked") {
      lists.push_back(record.message);
    }
  }
  sink.clear();
  ASSERT_EQ(lists.size(), 1u);
  EXPECT_NE(lists[0].find("LEF58_ENCLOSUREEDGE on V1"), std::string::npos) << lists[0];
  EXPECT_NE(lists[0].find("SPACING SAMENET on M1"), std::string::npos) << lists[0];
  EXPECT_EQ(lists[0].find("V2"), std::string::npos) << lists[0];
}
TEST(Physical, PlainMinimumCutIsModeledAndCountsCutsFromItsSide) {
  const auto path = std::filesystem::path(testing::TempDir()) / "minimum_cut.lef";
  std::ofstream(path) << R"(VERSION 5.7 ;
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.56 ; WIDTH 0.28 ; SPACING 0.28 ; END M1
LAYER V1 TYPE CUT ; WIDTH 0.26 ; SPACING 0.26 ; ENCLOSURE 0 0.05 ; PREFERENCLOSURE 0.05 0.05 ; END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 4 ; WIDTH 2.2 ; SPACING 1.8 ;
  MINIMUMCUT 4 WIDTH 1.79 FROMBELOW ;
END M2
LAYER V2 TYPE CUT ; WIDTH 0.26 ; SPACING 0.26 ; END V2
LAYER M3 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 4 ; WIDTH 2.2 ; SPACING 1.8 ;
  MINIMUMCUT 2 WIDTH 1.0 LENGTH 2.0 WITHIN 3.0 ;
END M3
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  EXPECT_TRUE(tech.layers.at("M2").rules.unsupported.empty());
  // LENGTH WITHIN is about thin wires joined to a wide one: named, not counted as a rule of the wide wire itself.
  EXPECT_TRUE(tech.layers.at("M3").rules.unsupported.empty());
  EXPECT_EQ(tech.layers.at("M3").rules.unchecked, (std::set<std::string>{"MINIMUMCUT LENGTH WITHIN"}));
  EXPECT_EQ(minimum_cuts(tech, "M2", "M3", 2.2, 2.2), 1);
  // A preferred enclosure is advice: the cut layer stays usable and its minimum enclosure is the rule.
  EXPECT_TRUE(tech.cut_layers.at("V1").unsupported.empty());
  EXPECT_EQ(tech.cut_layers.at("V1").enclosure[0], (std::array<double, 2>{0, .05}));
  EXPECT_EQ(signal_cut_spacing(tech.cut_layers.at("V1"), 1000), 260);
  EXPECT_EQ(minimum_cuts(tech, "M1", "M2", .28, 2.2), 4);
  EXPECT_EQ(minimum_cuts(tech, "M1", "M2", .28, 1.79), 1);  // the rule is for wires wider than its width
  Technology plain = tech;
  plain.layers.at("M3").rules.minimum_cut.clear();
  EXPECT_EQ(minimum_cuts(plain, "M2", "M3", 2.2, 2.2), 1);  // FROMBELOW does not count a via from above
}
TEST(Physical, Lef58MinimumCutCombinesWithClassicRulesAndRejectsPartialProperties) {
  const auto path = std::filesystem::path(testing::TempDir()) / "minimum_cut_58.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LAYER LEF58_MINIMUMCUT STRING ;
END PROPERTYDEFINITIONS
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.1 ; WIDTH 0.02 ; SPACING 0.02 ; END M1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.1 ; WIDTH 0.02 ; SPACING 0.02 ;
  MINIMUMCUT 2 WIDTH 0.03 FROMBELOW ;
END M2
LAYER M2 PROPERTY LEF58_MINIMUMCUT "MINIMUMCUT CUTCLASS dot 4 CUTCLASS bar 2 WIDTH .04 WITHIN .06 FROMBELOW EXCEPTOTHERWIDTH .08 ;
  MINIMUMCUT 3 WIDTH .05 FROMABOVE ;" ; END M2
LAYER M3 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.1 ; WIDTH 0.02 ; SPACING 0.02 ;
  PROPERTY LEF58_MINIMUMCUT "MINIMUMCUT 5 WIDTH .01 ; MINIMUMCUT 2 WIDTH .04 UNKNOWN ;" ;
END M3
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  const auto& rules = tech.layers.at("M2").rules;
  EXPECT_TRUE(rules.unsupported.empty());
  EXPECT_EQ(rules.modeled_properties.at("LEF58_MINIMUMCUT").size(), 1u);
  ASSERT_EQ(rules.minimum_cut.size(), 4u);
  EXPECT_EQ(rules.minimum_cut[2].within, .06);
  EXPECT_EQ(minimum_cuts(tech, "M1", "M2", .02, .04, "dot"), 2);
  EXPECT_EQ(minimum_cuts(tech, "M1", "M2", .02, .06, "dot"), 4);
  EXPECT_EQ(minimum_cuts(tech, "M1", "M2", .02, .06, "bar"), 2);
  EXPECT_EQ(minimum_cuts(tech, "M1", "M2", .08, .06, "dot"), 2);
  EXPECT_EQ(minimum_cuts(tech, "M2", "M3", .06, .02, "dot"), 3);
  const auto& bad = tech.layers.at("M3").rules;
  EXPECT_TRUE(bad.unsupported.contains("PROPERTY LEF58_MINIMUMCUT"));
  EXPECT_TRUE(bad.minimum_cut.empty());
  EXPECT_FALSE(Signal_metal_rules(tech, Floorplan{}).clearance("M3"));
  for (const auto* text : {"MINIMUMCUT 0 WIDTH .01 ;", "MINIMUMCUT 1.5 WIDTH .01 ;", "MINIMUMCUT 2147483648 WIDTH .01 ;", "MINIMUMCUT 2 WIDTH -1 ;",
                           "MINIMUMCUT 2 WIDTH .01", "MINIMUMCUT 2 WIDTH .01 LENGTH .05 ;"}) {
    Metal_rules rejected;
    EXPECT_FALSE(compile_lef58_metal_property(rejected, "LEF58_MINIMUMCUT", text)) << text;
    EXPECT_TRUE(rejected.minimum_cut.empty());
  }
}
TEST(Physical, Lef58PitchReplacesTheClassicOneAndTiesTracksToRows) {
  const auto path = std::filesystem::path(testing::TempDir()) / "pitch_58.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LAYER LEF58_PITCH STRING ;
END PROPERTYDEFINITIONS
LAYER M1 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.030 ; WIDTH 0.02 ; SPACING 0.02 ;
  PROPERTY LEF58_PITCH "PITCH 0.040 0.044 ;" ;
END M1
LAYER M2 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.050 0.040 ; WIDTH 0.02 ; SPACING 0.02 ;
  PROPERTY LEF58_PITCH "PITCH 0.040 FIRSTLASTPITCH 0.052 ;" ;
END M2
LAYER M3 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.060 ; WIDTH 0.02 ; SPACING 0.02 ;
  PROPERTY LEF58_PITCH "PITCH 0.040 FIRSTLASTPITCH ;" ;
END M3
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  const auto pitches = [&](const std::string& name) {
    const auto& layer = tech.layers.at(name);
    return std::array{layer.pitch_x, layer.pitch_y, layer.first_last_pitch};
  };
  EXPECT_EQ(pitches("M1"), (std::array{.040, .044, 0.}));
  EXPECT_EQ(pitches("M2"), (std::array{.040, .040, .052}));
  // Text that is not understood leaves the classic pitch, and the layer unusable with the reason.
  EXPECT_EQ(pitches("M3"), (std::array{.060, .060, 0.}));
  const Signal_metal_rules rules(tech, Floorplan{});
  EXPECT_TRUE(rules.clearance("M2"));
  EXPECT_FALSE(rules.clearance("M3"));
  EXPECT_TRUE(rules.unusable("M3").contains("LEF58_PITCH")) << rules.unusable("M3");
}
TEST(Physical, PolygonExtensionsOutsideCellRemainBlocked) {
  const auto path = routing_lef();
  std::ifstream input(path);
  const std::string original((std::istreambuf_iterator<char>(input)), {});
  input.close();
  for (const bool pin : {false, true}) {
    auto text = original;
    text.insert(text.find("END inv"), std::string(pin ? "PIN A\n DIRECTION INPUT ;\n PORT\n" : "OBS\n")
                                          + "LAYER M1 ; POLYGON -0.05 0.02 0.16 0.02 0.16 0.05 0.03 0.05 0.03 0.10 -0.05 0.10 ;\n END\n"
                                          + (pin ? "END A\n" : ""));
    {
      std::ofstream output(path);
      output << text;
    }
    const auto tech = read_lef({path.string()});
    const auto& macro = tech.macros.at("inv");
    const auto& shapes = pin ? macro.pins.at("A").shapes : macro.obstructions;
    ASSERT_EQ(shapes.size(), 2);
    EXPECT_EQ(shapes[0].rect, (Rect{-.05, .02, .16, .05}));
    EXPECT_EQ(shapes[1].rect, (Rect{-.05, .05, .03, .10}));
    EXPECT_EQ(macro.obstructions.empty(), pin);
    EXPECT_TRUE(macro.conservative_obstructions.empty());
    for (auto orientation : {Orientation::N, Orientation::FN}) {
      Floorplan fp;
      Ann_place location(100, 200, 108, 270);
      location.status = Status::PLACED;
      location.orientation = orientation;
      fp.components.push_back({"u", "inv", location});
      if (pin) {
        fp.nets.push_back({"signal", {{"u", "A"}}});
      }
      const auto index = routing_occupancy(tech, fp, 64);
      const double x = orientation == Orientation::N ? 250 : 50;
      const auto blocked = index.query("M1", {x, 225, x + 1, 226}, 0);
      ASSERT_FALSE(blocked.empty());
      for (auto id : blocked) {
        EXPECT_EQ(index.at(id).net, pin ? "signal" : "");
      }
    }
  }
}
TEST(Physical, LineObstructionIsBlockedAndWritesItsOriginalExtent) {
  const auto path = std::filesystem::path(testing::TempDir()) / "line.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
MACRO PAD
 SIZE 1 BY 1 ;
 OBS LAYER M2 ; RECT MASK 2 0 0.5 1 0.5 ; END
END PAD
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  const auto& pad = tech.macros.at("PAD");
  ASSERT_EQ(pad.line_obstructions.at(0), (Rect{0, .5, 1, .5}));
  EXPECT_LT(pad.obstructions.front().rect.yl, .5);
  EXPECT_GT(pad.obstructions.front().rect.yh, .5);
  EXPECT_NE(write_lef_macros(tech.macros, tech.dbu).find("RECT MASK 2 0 0.5 1 0.5"), std::string::npos);
}
TEST(Physical, DiagonalPinKeepsConservativeAccessAndLibraryFixedMask) {
  const auto path = routing_lef();
  std::ifstream source(path);
  std::string text((std::istreambuf_iterator<char>(source)), {});
  text.insert(text.find("MANUFACTURINGGRID"), "FIXEDMASK ;\n");
  text.insert(text.find("END inv"), R"(PIN A
    PORT
      LAYER M1 ;
      POLYGON MASK 2 0 0 0.04 0 0 0.04 ;
    END
  END A
)");
  std::ofstream(path) << text;
  const auto tech = read_lef({path.string()});
  const auto& macro = tech.macros.at("inv");
  EXPECT_TRUE(macro.fixed_mask);
  const auto& shapes = macro.pins.at("A").shapes;
  ASSERT_FALSE(shapes.empty());
  ASSERT_FALSE(macro.obstructions.empty());
  for (const auto& sh : shapes) {
    EXPECT_FALSE(sh.rect.empty());
    EXPECT_EQ(sh.obstruction_rule.mask, 2);
    EXPECT_LE(sh.rect.xh + sh.rect.yh, .04 + 1e-10);
  }
  const auto out = write_lef_macros(tech.macros, tech.dbu);
  EXPECT_NE(out.find("POLYGON MASK 2 0 0 0.04 0 0 0.04 ;"), out.npos);
  EXPECT_EQ(out.find("  OBS"), out.npos);
  std::ofstream(path) << out;
  const auto reread = read_lef({path.string()});
  EXPECT_EQ(reread.macros.at("inv").pins.at("A").polygons.at(0).vertices, macro.pins.at("A").polygons.at(0).vertices);
}
TEST(Physical, LefBlockSoftAndBlackboxClasses) {
  const auto path = routing_lef();
  std::ifstream input(path);
  const std::string original((std::istreambuf_iterator<char>(input)), {});
  input.close();
  auto text = original;
  text.insert(text.find("END LIBRARY"),
              "MACRO cluster\n CLASS BLOCK SOFT ; ORIGIN 0 0 ; SIZE 2 BY 3 ;\n"
              " PIN A\n DIRECTION INPUT ;\n PORT\n LAYER M2 ; RECT 0.5 0.5 0.6 0.6 ;\n END\n END A\nEND cluster\n"
              "MACRO box\n CLASS BLOCK BLACKBOX ; ORIGIN 0 0 ; SIZE 2 BY 3 ;\nEND box\n"
              "MACRO ram\n CLASS BLOCK ; ORIGIN 0 0 ; SIZE 2 BY 3 ;\nEND ram\n");
  {
    std::ofstream output(path);
    output << text;
  }
  const auto tech = read_lef({path.string()});
  EXPECT_EQ(tech.macros.at("cluster").klass, "BLOCK SOFT");
  EXPECT_TRUE(soft_block(tech.macros.at("cluster")));
  EXPECT_FALSE(hard_macro(tech.macros.at("cluster")));
  EXPECT_EQ(tech.macros.at("cluster").pins.size(), 1);
  EXPECT_EQ(tech.macros.at("box").klass, "BLOCK BLACKBOX");
  EXPECT_FALSE(soft_block(tech.macros.at("box")));
  EXPECT_TRUE(hard_macro(tech.macros.at("box")));
  EXPECT_TRUE(hard_macro(tech.macros.at("ram")));
  EXPECT_FALSE(soft_block(tech.macros.at("inv")));
  EXPECT_FALSE(hard_macro(tech.macros.at("inv")));
}
TEST(Physical, LefConflictingViaCannotReplaceGeometry) {
  const auto base = routing_lef();
  const auto extra = base.parent_path() / "extra_via.lef";
  const auto write = [&](double width) {
    std::ofstream out(extra);
    out << "VERSION 5.8 ;\nVIA VIA12 DEFAULT\n RESISTANCE 5 ;\n"
           " LAYER M1 ; RECT -0.009 -0.011 0.009 0.011 ;\n"
           " LAYER V1 ; RECT -0.009 -0.009 0.009 0.009 ;\n"
           " LAYER M2 ; RECT -0.014 -0.009 "
        << width
        << " 0.009 ;\n"
           "END VIA12\nEND LIBRARY\n";
  };
  write(.014);
  EXPECT_NO_THROW(read_lef({base.string(), extra.string()}));
  write(.015);
  EXPECT_THROW(read_lef({base.string(), extra.string()}), std::runtime_error);
}
TEST(Physical, TwoWidthsUsesBothIndicesAndTheRunThreshold) {
  const auto path = std::filesystem::path(testing::TempDir()) / "two_widths.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
LAYER M1 TYPE ROUTING ; WIDTH 0.02 ;
  SPACINGTABLE TWOWIDTHS
    WIDTH 0 0.01 0.03
    WIDTH 0.04 PRL 0.10 0.03 0.08 ;
END M1
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  const auto& table = tech.layers.at("M1").rules.two_widths.at(0);
  EXPECT_DOUBLE_EQ(table.spacing(.04, .05, .1), .03);
  EXPECT_DOUBLE_EQ(table.spacing(.05, .06, .099), .01);
  EXPECT_DOUBLE_EQ(table.spacing(.05, .06, .1), .08);
  const Shape wide{
      "M1", {0, 0, 120, 50}
  };
  EXPECT_FALSE(check_metal_spacing(tech, 1000, wide,
                                   {
                                       "M1", {0, 100, 120, 150}
  })
                   .legal);
  EXPECT_TRUE(check_metal_spacing(tech, 1000, wide,
                                  {
                                      "M1", {0, 100, 120, 125}
  })
                  .legal);
}
TEST(Physical, RoutingEnclosureWithEolBindsTheCutFromAbove) {
  const auto path = std::filesystem::path(testing::TempDir()) / "enclosure_with_eol.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LAYER LEF58_ENCLOSUREWITHEOL STRING ;
  LAYER LEF58_CUTCLASS STRING ;
END PROPERTYDEFINITIONS
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; WIDTH 0.02 ; SPACING 0.02 ;
  PROPERTY LEF58_ENCLOSUREWITHEOL "
    ENCLOSUREWITHEOL .02025 CUTCLASS dot FROMABOVE ENCLOSURE .007 EXCEPTLINEENDSPACING .04 ;
    ENCLOSUREWITHEOL .02025 CUTCLASS dot FROMBELOW ENCLOSURESPACING .02 .012 ;" ;
END M1
LAYER V1 TYPE CUT ; WIDTH .016 ; SPACING .016 ;
  PROPERTY LEF58_CUTCLASS "CUTCLASS dot WIDTH .016 ; CUTCLASS bar WIDTH .016 LENGTH .024 ;" ;
END V1
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  Signal_metal_rules rules(tech, Floorplan{});
  EXPECT_EQ(rules.property_error("M1"), "");
  EXPECT_EQ(rules.clearance("M1"), 20);
  EXPECT_TRUE(rules
                  .rectangle({
                      "M1", {0, 0, 120, 20}
  })
                  .legal);
  const auto need = [&](int length, bool above, int width) {
    return cut_enclosures(tech.cut_layers.at("V1"), 1000, {16, length}, above, tech.layers.at("M1"), {120, width}, {}).at(0);
  };
  EXPECT_EQ(need(16, false, 20), (std::array<int64_t, 2>{7, 0}));
  EXPECT_EQ(need(16, true, 20)[0], 12);
  EXPECT_EQ(need(24, false, 20)[0], 0);
  EXPECT_EQ(need(16, false, 21)[0], 0);
}
TEST(Physical, MaskConditionalPrlAndWrongWayWidthSurviveImport) {
  const auto path = std::filesystem::path(testing::TempDir()) / "mask_prl.lef";
  std::ofstream(path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LAYER LEF58_MINWIDTH STRING ;
  LAYER LEF58_SPACING STRING ;
  LAYER LEF58_SPACINGTABLE STRING ;
END PROPERTYDEFINITIONS
LAYER M1 TYPE ROUTING ; MASK 2 ; DIRECTION HORIZONTAL ; WIDTH 0.02 ;
  PROPERTY LEF58_MINWIDTH "MINWIDTH 0.03 WRONGDIRECTION ;" ;
  PROPERTY LEF58_SPACING "SPACING 0.055 WRONGDIRECTION NONEOL .01 PRL .02 LENGTH .03 ;" ;
  PROPERTY LEF58_SPACINGTABLE "SPACINGTABLE PARALLELRUNLENGTH SAMEMASK -0.01 0.1 WIDTH 0 0.03 0.06 ;
     SPACINGTABLE PARALLELRUNLENGTH 0 WIDTH 0 0.02 ;" ;
END M1
END LIBRARY
)";
  const auto tech = read_lef({path.string()});
  ASSERT_EQ(tech.layers.at("M1").rules.parallel.size(), 2u);
  Signal_metal_rules rules(tech, Floorplan{});
  Shape a{
      "M1", {0, 0, 120, 20}
  },
      b{"M1", {0, 50, 120, 70}};
  a.obstruction_rule.mask = 2;
  EXPECT_FALSE(rules.spacing(a, b).legal);
  b.obstruction_rule.mask = 1;
  EXPECT_TRUE(rules.spacing(a, b).legal);
  b.obstruction_rule.mask = 2;
  EXPECT_FALSE(rules.spacing(a, b).legal);
  EXPECT_EQ(rules.clearance("M1"), 60);
  Shape across{
      "M1", {0, 0, 30, 120}
  },
      neighbour{"M1", {75, 0, 105, 120}};
  across.obstruction_rule.mask = 1;
  neighbour.obstruction_rule.mask = 2;
  EXPECT_FALSE(rules.spacing(across, neighbour).legal);
  EXPECT_TRUE(rules.rectangle(a).legal);
  EXPECT_FALSE(rules
                   .rectangle({
                       "M1", {0, 0, 20, 120}
  })
                   .legal);
  // Ends of preferred-direction wires face each other across wrong-direction edges. The 30 nm ends are not
  // end-of-line edges (NONEOL .01) and project 30 nm onto each other (PRL .02), so the 55 nm spacing holds.
  const auto ends = [&](double gap, double width) {
    return rules
        .spacing(
            {
                "M1", {0, 0, 120, width}
    },
            {"M1", {120 + gap, 0, 240 + gap, width}})
        .legal;
  };
  EXPECT_FALSE(ends(54, 30));
  EXPECT_TRUE(ends(55, 30));
  EXPECT_TRUE(ends(40, 20));  // a 20 nm projection is not longer than PRL
}
TEST(Physical, LefMetalRulesRetainConditionsAndUnknownExtensions) {
  const auto tech = read_lef({routing_lef().string()});
  const auto& r = tech.layers.at("M2").rules;
  EXPECT_TRUE(r.loaded);
  EXPECT_DOUBLE_EQ(r.area, .000666);
  EXPECT_EQ(r.min_width, .018);
  EXPECT_EQ(r.max_width, .5);
  ASSERT_EQ(r.spacing.size(), 3);
  EXPECT_DOUBLE_EQ(r.spacing[0].distance, .018);
  EXPECT_EQ(r.spacing[1].range, (std::array<double, 2>{.036, .1}));
  ASSERT_TRUE(r.spacing[2].eol);
  EXPECT_DOUBLE_EQ(r.spacing[2].eol->width, .025);
  EXPECT_DOUBLE_EQ(r.spacing[2].eol->within, .02);
  EXPECT_EQ(r.spacing[2].eol->parallel_edge, (std::array<double, 2>{.025, .02}));
  EXPECT_TRUE(r.spacing[2].eol->two_edges);
  ASSERT_EQ(r.parallel.size(), 1);
  EXPECT_EQ(r.parallel[0].widths, (std::vector<double>{.018, .1}));
  EXPECT_EQ(r.parallel[0].lengths, (std::vector<double>{0, .2}));
  EXPECT_EQ(r.parallel[0].spacing, (std::vector<std::vector<double>>{
                                       {.018, .020},
                                       {.030, .040}
  }));
  EXPECT_EQ(r.min_size, (std::vector<std::array<double, 2>>{
                            {.037, .018}
  }));
  ASSERT_EQ(r.min_step.size(), 1);
  EXPECT_DOUBLE_EQ(r.min_step[0].distance, .01);
  EXPECT_EQ(r.min_step[0].max_edges, 2);
  EXPECT_EQ(r.properties.at("LEF58_RECTONLY"), (std::vector<std::string>{"RECTONLY ;"}));
  EXPECT_TRUE(r.unsupported.contains("PROPERTY LEF58_RECTONLY"));
  // The spacing inside one net is not a spacing between nets.
  EXPECT_EQ(tech.layers.at("M1").rules.spacing.size(), 1u);
  EXPECT_TRUE(tech.layers.at("M1").rules.unsupported.empty());
  EXPECT_EQ(tech.layers.at("M1").rules.unchecked, (std::set<std::string>{"SPACING SAMENET"}));
  EXPECT_FALSE(Layer{}.rules.loaded);
}
TEST(Physical, Sky130GeometryAndRc) {
  const auto tech = read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  EXPECT_GT(tech.dbu, 0);
  EXPECT_NEAR(tech.manufacturing_grid, .005, 1e-12);
  EXPECT_NEAR(tech.macros.at("sky130_fd_sc_hd__inv_1").width, 1.38, 1e-9);
  EXPECT_FALSE(tech.macros.at("sky130_fd_sc_hd__inv_1").pins.at("Y").shapes.empty());
  EXPECT_GT(tech.layers.at("met1").resistance, 0);
  EXPECT_TRUE(tech.macros.at("sky130_fd_sc_hd__inv_1").blocked_layers.contains("li1"));
  EXPECT_FALSE(tech.macros.at("sky130_fd_sc_hd__inv_1").obstructions.empty());
  EXPECT_TRUE(tech.layers.at("li1").has_offset);
  EXPECT_NEAR(tech.layers.at("li1").offset_x, .23, 1e-9);
  EXPECT_NEAR(tech.layers.at("li1").offset_y, .17, 1e-9);
  EXPECT_NEAR(tech.layers.at("li1").pitch_x, 0.46, 1e-9);
  EXPECT_NEAR(tech.layers.at("li1").pitch_y, 0.34, 1e-9);
  EXPECT_NEAR(tech.layers.at("met1").pitch_y, 0.34, 1e-9);
}
TEST(Physical, DesignTrackPropertiesFillMissingPatterns) {
  const std::string text = R"(VERSION 5.8 ;
DESIGN demo ;
UNITS DISTANCE MICRONS 1000 ;
PROPERTYDEFINITIONS
  DESIGN TRACKPROPERTIES STRING "
    TRACKS X 3 DO 8 STEP 5 LAYER railA WIDTH 2 ;
    TRACKS Y 7 DO 4 STEP 80 LAYER railB WIDTH 10 ;
    TRACKS Y 51 DO 3 STEP 80 LAYER railB WIDTH 10;
    TRACKS Y 6 DO 4 STEP 90 LAYER railA WIDTH 10 ;
  " ;
  NET TRACKPROPERTIES STRING "unrelated" ;
  DESIGN ANOTHER STRING "TRACKS Y 0 DO 1 STEP 1 LAYER other WIDTH 1 ;" ;
END PROPERTYDEFINITIONS
DIEAREA ( 0 0 ) ( 500 500 ) ;
TRACKS X 20 DO 4 STEP 100 LAYER railA ;
END DESIGN
)";
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "track_property.def";
  std::ofstream(path) << text;
  const std::vector<Track> expected{{"X", "railA", 20, 4, 100},
                                    {"Y", "railB", 7, 4, 80},
                                    {"Y", "railB", 51, 3, 80},
                                    {"Y", "railA", 6, 4, 90}};
  const auto fp = read_def(path.string());
  EXPECT_EQ(fp.tracks, expected);
  EXPECT_EQ(read_def_snapshot_text(text, "demo.def").tracks, expected);
  EXPECT_EQ(frame_step_dbu(path.string(), {}, Frame_step::track_pitch), 80);
  write_def(fp, path.string());
  EXPECT_EQ(read_def(path.string()).tracks, expected);
}

TEST(Physical, RepeatedTrackStatementsGiveTheSameTracksOnce) {
  const std::string text = R"(VERSION 5.8 ;
DESIGN demo ;
UNITS DISTANCE MICRONS 1000 ;
PROPERTYDEFINITIONS
  DESIGN TRACKPROPERTIES STRING "
    TRACKS X 3 DO 8 STEP 5 LAYER railC WIDTH 2 ;
    TRACKS X 3 DO 8 STEP 5 LAYER railC WIDTH 4 ;
  " ;
END PROPERTYDEFINITIONS
DIEAREA ( 0 0 ) ( 500 500 ) ;
TRACKS X 20 DO 4 STEP 100 LAYER railA ;
TRACKS Y 7 DO 4 STEP 80 LAYER railB ;
TRACKS X 20 DO 4 STEP 100 LAYER railA ;
TRACKS X 70 DO 4 STEP 100 LAYER railA ;
END DESIGN
)";
  const std::vector<Track> expected{{"X", "railA", 20, 4, 100},
                                    {"Y", "railB", 7, 4, 80},
                                    {"X", "railA", 70, 4, 100},
                                    {"X", "railC", 3, 8, 5}};
  EXPECT_EQ(read_def_text(text, "demo.def").tracks, expected);
  EXPECT_EQ(read_def_snapshot_text(text, "demo.def").tracks, expected);
}

TEST(Physical, RejectsMalformedTrackProperty) {
  const std::string text = R"(VERSION 5.8 ;
DESIGN demo ;
PROPERTYDEFINITIONS
  DESIGN TRACKPROPERTIES STRING "TRACKS X 6 DO 10 STEP 0 LAYER rail WIDTH 2 ;" ;
END PROPERTYDEFINITIONS
END DESIGN
)";
  EXPECT_THROW(read_def_text(text, "bad_track.def"), std::runtime_error);
}

TEST(Physical, ComponentsWithoutPlacementDoNotInheritThePreviousPose) {
  const auto fp = read_def_text(R"(VERSION 5.8 ;
DESIGN demo ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 100 ) ;
COMPONENTS 3 ;
- anchor CELL + FIXED ( 17 23 ) FS ;
- implicit CELL ;
- explicit CELL + UNPLACED ;
END COMPONENTS
END DESIGN
)",
                                "poses.def");
  ASSERT_EQ(fp.components.size(), 3u);
  EXPECT_EQ(fp.components[0].place.orientation, Orientation::FS);
  EXPECT_EQ(fp.components[1].place, Ann_place{});
  EXPECT_EQ(fp.components[2].place, Ann_place{});
  std::ostringstream out;
  write_def(fp, out);
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def_text(out.str(), "roundtrip.def")));
}

TEST(Physical, DefNameWithDividerRoundtrip) {
  // A flattened netlist names instances with `/`. The writer escapes it (it is the DIVIDERCHAR), and the reader
  // gives the name back as it was.
  Floorplan fp;
  fp.design = "top";
  fp.die = {0, 0, 10000, 10000};
  fp.rows.push_back({"row0", "unithd", 0, 0, 10, 460, Orientation::FS});
  Ann_place place(460, 0, 1380, 2720);
  place.status = Status::FIXED;
  fp.components.push_back({"core/u0.gate[0]", "sky130_fd_sc_hd__inv_1", place});
  fp.terminals.push_back({"a", "wire/0", "INPUT", 0, 1360, Orientation::N, Status::FIXED, {{"met1", {0, -10, 10, 10}}}});
  fp.nets.push_back({
      "wire/0", {{"PIN", "a"}, {"core/u0.gate[0]", "A"}}
  });
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "divider.def";
  write_def(fp, path.string());
  const auto back = read_def(path.string());
  EXPECT_NO_THROW(verify_def_roundtrip(fp, back));
  EXPECT_EQ(back.components[0].name, fp.components[0].name);
  EXPECT_EQ(back.nets[0].name, fp.nets[0].name);
}
TEST(Physical, DefIdentityRoundtrip) {
  Floorplan fp;
  fp.design = "top";
  fp.die = {0, 0, 10000, 10000};
  fp.rows.push_back({"row0", "unithd", 0, 0, 10, 460, Orientation::FS});
  Ann_place place(460, 0, 1380, 2720);
  place.orientation = Orientation::FS;
  place.status = Status::FIXED;
  fp.components.push_back({"block.gate[0]", "sky130_fd_sc_hd__inv_1", place});
  fp.terminals.push_back({"a[0]", "wire0", "INPUT", 0, 1360, Orientation::N, Status::FIXED, {{"met1", {0, -10, 10, 10}}}});
  fp.nets.push_back({
      "wire0", {{"PIN", "a[0]"}, {"block.gate[0]", "A"}}
  });
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "roundtrip.def";
  write_def(fp, path.string());
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def(path.string())));
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def_snapshot(path.string())));
  auto broken = read_def(path.string());
  broken.terminals[0].x++;
  EXPECT_THROW(verify_def_roundtrip(fp, broken), std::runtime_error);
}
TEST(Physical, DefTracksAndMasksRoundtrip) {
  Floorplan fp;
  fp.design = "tracks";
  fp.die = {0, 0, 10000, 10000};
  fp.tracks = {
      {"X", "met2", 230, 20, 460},
      {"Y", "met1", 170, 30, 340, 1, true}
  };
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "tracks.def";
  write_def(fp, path.string());
  const auto restored = read_def(path.string());
  EXPECT_EQ(restored.tracks, fp.tracks);
  EXPECT_NO_THROW(verify_def_roundtrip(fp, restored));
  auto changed = restored;
  ++changed.tracks.front().start;
  EXPECT_THROW(verify_def_roundtrip(fp, changed), std::runtime_error);
}
TEST(Physical, DefNonuniformGcellGridRoundtrip) {
  Floorplan fp;
  fp.design = "gcells";
  fp.die = {0, 0, 10300, 12000};
  fp.gcell_grid = {
      {"X",     0, 11, 1000},
      {"X", 10000,  2,  300},
      {"Y",     0,  7, 2000}
  };
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "gcells.def";
  write_def(fp, path.string());
  auto actual = read_def(path.string());
  EXPECT_NO_THROW(verify_def_roundtrip(fp, actual));
  ++actual.gcell_grid[1].step;
  EXPECT_THROW(verify_def_roundtrip(fp, actual), std::runtime_error);
  fp.gcell_grid[0].axis = "Z";
  EXPECT_THROW(write_def(fp, path.string()), std::runtime_error);
}
TEST(Physical, DefEscapedInstanceNames) {
  // The Si2 DEF reader retains escapes, as OpenDB does. Re-escaping these
  // names during export changes the instances referenced by their nets.
  Floorplan fp;
  fp.design = "top";
  fp.die = {0, 0, 10000, 10000};
  const std::string name = "delay_data\\[10\\]$_SDFF_PP0_";
  Ann_place place(460, 0, 1380, 2720);
  place.status = Status::FIXED;
  fp.components.push_back({name, "sky130_fd_sc_hd__inv_1", place});
  fp.nets.push_back({"wire0", {{name, "A"}}});
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "escaped.def";
  write_def(fp, path.string());
  const auto restored = read_def(path.string());
  EXPECT_EQ(restored.components.front().name, name);
  EXPECT_EQ(restored.nets.front().connections.front().instance, name);
  EXPECT_NO_THROW(verify_def_roundtrip(fp, restored));
}
TEST(Physical, DefPreEscapedSpecialNames) {
  // Names that already carry a retained escape before a special character must not be escaped twice.
  Floorplan fp;
  fp.design = "top";
  fp.die = {0, 0, 10000, 10000};
  Ann_place place(460, 0, 1380, 2720);
  place.status = Status::FIXED;
  for (const std::string name : {"a\\+b", "a\\(b", "a\\;b"}) {
    fp.components.clear();
    fp.nets.clear();
    fp.components.push_back({name, "sky130_fd_sc_hd__inv_1", place});
    fp.nets.push_back({"wire0", {{name, "A"}}});
    const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "pre_escaped.def";
    write_def(fp, path.string());
    const auto restored = read_def(path.string());
    EXPECT_EQ(restored.components.front().name, name);
    EXPECT_EQ(restored.nets.front().connections.front().instance, name);
  }
  // A trailing lone backslash must not swallow the following separator; it reads back as an escaped backslash.
  fp.components.clear();
  fp.nets.clear();
  fp.components.push_back({"tail\\", "sky130_fd_sc_hd__inv_1", place});
  fp.nets.push_back({"wire0", {{"tail\\", "A"}}});
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "trailing.def";
  write_def(fp, path.string());
  const auto restored = read_def(path.string());
  ASSERT_EQ(restored.components.size(), 1);
  ASSERT_EQ(restored.nets.size(), 1);
  EXPECT_EQ(restored.components.front().macro, "sky130_fd_sc_hd__inv_1");
}
TEST(Physical, DefSinglePortPinKeepsGeometryAndPlacement) {
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "port.def";
  const auto write = [&](const std::string& geometry) {
    std::ofstream out(path);
    out << "VERSION 5.8 ;\nDESIGN top ;\nUNITS DISTANCE MICRONS 1000 ;\n"
           "DIEAREA ( 0 0 ) ( 10000 10000 ) ;\nPINS 1 ;\n"
           "- a + NET wire0 + DIRECTION INPUT "
        << geometry << " ;\nEND PINS\nEND DESIGN\n";
  };
  const std::string geometry = "+ LAYER met1 ( -10 -20 ) ( 10 20 ) + FIXED ( 100 200 ) FN";
  write(geometry);
  const auto direct = read_def(path.string());
  write("+ PORT " + geometry);
  const auto port = read_def(path.string());
  EXPECT_NO_THROW(verify_def_roundtrip(direct, port));
  ASSERT_EQ(port.terminals.size(), 1);
  EXPECT_EQ(port.terminals[0].x, 100);
  EXPECT_EQ(port.terminals[0].y, 200);
  EXPECT_EQ(port.terminals[0].orientation, Orientation::FN);
  EXPECT_EQ(port.terminals[0].status, Status::FIXED);
  const auto roundtrip = path.parent_path() / "port_roundtrip.def";
  write_def(port, roundtrip.string());
  EXPECT_NO_THROW(verify_def_roundtrip(port, read_def(roundtrip.string())));
  write("+ PORT " + geometry + " + PORT " + geometry);
  EXPECT_THROW(read_def(path.string()), std::runtime_error);
  write("+ PORT + POLYGON met1 ( 0 0 ) ( 20 0 ) ( 20 20 ) + FIXED ( 100 200 ) N");
  EXPECT_THROW(read_def(path.string()), std::runtime_error);
}
TEST(Physical, DefSupplyPinKeepsTheShapesOfAllItsPorts) {
  // A power grid gives its pin one PORT per strap end, each with its own placement.
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "supply.def";
  const auto write = [&](const std::string& geometry) {
    std::ofstream out(path);
    out << "VERSION 5.8 ;\nDESIGN top ;\nUNITS DISTANCE MICRONS 1000 ;\n"
           "DIEAREA ( 0 0 ) ( 10000 10000 ) ;\nPINS 1 ;\n"
           "- vdd + NET vdd + SPECIAL + DIRECTION INOUT + USE POWER "
        << geometry << " ;\nEND PINS\nEND DESIGN\n";
  };
  write("+ PORT + LAYER met1 ( -10 -20 ) ( 30 20 ) + FIXED ( 100 200 ) N + PORT + LAYER met1 ( -10 -20 ) ( 30 20 ) + FIXED ( 100 900 ) W");
  const auto fp = read_def(path.string());
  ASSERT_EQ(fp.terminals.size(), 1);
  const auto& pin = fp.terminals.front();
  EXPECT_EQ(pin.x, 100);
  EXPECT_EQ(pin.y, 200);
  EXPECT_EQ(pin.status, Status::FIXED);
  ASSERT_EQ(pin.shapes.size(), 2);
  const auto placed = [&](size_t i) { return orient_rect(pin.shapes[i].rect, 0, 0, pin.orientation).translated(pin.x, pin.y); };
  EXPECT_EQ(placed(0), (Rect{90, 180, 130, 220}));
  EXPECT_EQ(placed(1), (Rect{80, 890, 120, 930}));  // turned by 90 degrees around its own origin
  const auto roundtrip = path.parent_path() / "supply_roundtrip.def";
  write_def(fp, roundtrip.string());
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def(roundtrip.string())));
  write("+ PORT + LAYER met1 ( -10 -20 ) ( 30 20 ) + FIXED ( 100 200 ) N + PORT + LAYER met1 ( -10 -20 ) ( 30 20 )");
  EXPECT_THROW(read_def(path.string()), std::runtime_error);
}
TEST(Physical, OrientationTransforms) {
  EXPECT_EQ(orient_point(1, 2, 10, 20, Orientation::FS), (std::pair<double, double>{1, 18}));
  EXPECT_EQ(orient_point(1, 2, 10, 20, Orientation::FN), (std::pair<double, double>{9, 2}));
  EXPECT_EQ(orient_point(1, 2, 10, 20, Orientation::W), (std::pair<double, double>{18, 1}));
}
TEST(Physical, ConnectionLabel) {
  EXPECT_EQ(connection_label(Connection{"PIN", "clk"}), "clk");
  EXPECT_EQ(connection_label(Connection{"u1", "A"}), "u1:A");
  EXPECT_EQ(connection_label("u1", "A"), connection_label(Connection{"u1", "A"}));
}
TEST(Physical, SharedGeometryHelpers) {
  const Rect a{0, 0, 10, 10}, b{10, 0, 20, 10}, c{10, 10, 20, 20};
  EXPECT_TRUE(a.touches(b));
  EXPECT_FALSE(a.overlaps(b));
  EXPECT_FALSE(a.touches(c));  // A shared corner point does not connect.
  EXPECT_TRUE(a.intersection(c).empty());
  EXPECT_EQ(a.hull(c), (Rect{0, 0, 20, 20}));
  EXPECT_EQ(orient_rect({1, 2, 3, 6}, 10, 20, Orientation::W), (Rect{14, 1, 18, 3}));
  EXPECT_EQ(merge_intervals<int>({
                {8, 9},
                {0, 2},
                {2, 5},
                {1, 3}
  }),
            (std::vector<std::pair<int, int>>{{0, 5}, {8, 9}}));
  Macro macro;
  macro.width = 1;
  macro.height = 2;
  macro.origin_x = 0.5;
  Ann_place place(100, 200, 0, 0);
  place.orientation = Orientation::FN;
  EXPECT_EQ(placed_rect(macro, place, 1000, {0, 0, 0.25, 1}), (Rect{350, 200, 600, 1200}));
  EXPECT_EQ(oriented_center(macro, {0, 0, 0.25, 1}, Orientation::FN), (std::pair<double, double>{0.375, 0.5}));
  const Track track{"Y", "M2", 5, 4, 10};  // 5, 15, 25, 35
  EXPECT_TRUE(track.supported());
  EXPECT_EQ(track.index_range(6, 30), (std::pair<int64_t, int64_t>{1, 2}));
  EXPECT_FALSE((Track{"Y", "M2", 5, 4, 10, 1}).supported());
  EXPECT_EQ(rounded_dbu(17.9999999, 1e-6), 18);
  EXPECT_FALSE(rounded_dbu(17.9999, 1e-6));
  EXPECT_EQ(rounded_dbu(17.6, std::numeric_limits<double>::infinity()), 18);
  EXPECT_FALSE(rounded_dbu(4e9, 1e-6));
  EXPECT_EQ(rule_dbu(0.018, 1000), 18);
  EXPECT_EQ(rule_dbu(0.0181, 1000), 19);
  Technology tech;
  EXPECT_EQ(manufacturing_grid_dbu(tech, 1000), 1);
  tech.manufacturing_grid = 0.005;
  EXPECT_EQ(manufacturing_grid_dbu(tech, 1000), 5);
  tech.manufacturing_grid = 0.0005;
  EXPECT_FALSE(manufacturing_grid_dbu(tech, 1000));
  Layer layer;
  layer.width = 0.018;
  EXPECT_EQ(wire_width_dbu(layer, 1000), 18);
  layer.width = 0.019;
  EXPECT_FALSE(wire_width_dbu(layer, 1000));  // Odd widths have half-DBU centerline edges.
}
TEST(Physical, RoutedSnapshotPreservesBlockagesWithoutPlacementAuthority) {
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "snapshot_blockages.def";
  {
    std::ofstream file(path);
    file << R"(VERSION 5.8 ; DESIGN routed ; UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
BLOCKAGES 6 ;
- PLACEMENT + SOFT + COMPONENT u + PUSHDOWN RECT ( 10 20 ) ( 30 40 ) ;
- PLACEMENT + PARTIAL 37.5 RECT ( 100 200 ) ( 300 400 ) ;
- PLACEMENT RECT ( 500 600 ) ( 700 800 ) RECT ( 900 1000 ) ( 1100 1200 ) ;
- LAYER met1 + MASK 2 + COMPONENT u + PUSHDOWN + EXCEPTPGNET + SPACING 50
  POLYGON ( 10 10 ) ( 50 10 ) ( 50 50 ) ( 10 50 ) ;
- LAYER met2 + DESIGNRULEWIDTH 80 + SLOTS RECT ( 20 30 ) ( 40 50 ) ;
- LAYER met3 + FILLS RECT ( 60 70 ) ( 80 90 ) ;
END BLOCKAGES
END DESIGN
)";
  }
  EXPECT_THROW(read_def(path.string()), std::runtime_error);
  const auto snapshot = read_def_snapshot(path.string());
  ASSERT_EQ(snapshot.snapshot_blockages.size(), 6);
  const auto& soft = snapshot.snapshot_blockages[0];
  EXPECT_TRUE(soft.placement);
  EXPECT_TRUE(soft.soft);
  EXPECT_TRUE(soft.pushdown);
  EXPECT_EQ(soft.component, "u");
  EXPECT_EQ(soft.rectangles, (std::vector<Rect>{
                                 {10, 20, 30, 40}
  }));
  EXPECT_DOUBLE_EQ(snapshot.snapshot_blockages[1].partial_density, 37.5);
  EXPECT_EQ(snapshot.snapshot_blockages[2].rectangles.size(), 2);
  const auto& routing = snapshot.snapshot_blockages[3];
  EXPECT_FALSE(routing.placement);
  EXPECT_EQ(routing.layer, "met1");
  EXPECT_EQ(routing.component, "u");
  EXPECT_EQ(routing.mask, 2);
  EXPECT_EQ(routing.spacing, 50);
  EXPECT_TRUE(routing.except_pg);
  EXPECT_TRUE(routing.pushdown);
  EXPECT_EQ(routing.polygons, (std::vector<std::vector<std::pair<int64_t, int64_t>>>{
                                  {{10, 10}, {50, 10}, {50, 50}, {10, 50}}
  }));
  EXPECT_EQ(snapshot.snapshot_blockages[4].design_rule_width, 80);
  EXPECT_TRUE(snapshot.snapshot_blockages[4].slots);
  EXPECT_TRUE(snapshot.snapshot_blockages[5].fills);
  EXPECT_NO_THROW(verify_def_roundtrip(snapshot, snapshot));
  EXPECT_TRUE(snapshot.blockages.empty());
  EXPECT_THROW(placement_exclusions(snapshot, snapshot.die), std::invalid_argument);
  auto altered = snapshot;
  altered.snapshot_blockages.front().soft = false;
  EXPECT_THROW(verify_def_roundtrip(snapshot, altered), std::runtime_error);
  // Reading a snapshot cannot enable unsupported placement on a later call.
  EXPECT_THROW(read_def(path.string()), std::runtime_error);
  const auto output = path.parent_path() / "preserved_blockage_destination.def";
  {
    std::ofstream file(output);
    file << "preserve this destination";
  }
  EXPECT_THROW(write_def(snapshot, output.string()), std::runtime_error);
  std::ifstream file(output);
  EXPECT_EQ(std::string((std::istreambuf_iterator<char>(file)), {}), "preserve this destination");
}
TEST(Physical, PlacementBlockagesPreserveAssociationsAndRoundtrip) {
  Floorplan fp;
  fp.design = "blocked";
  fp.die = {0, 0, 10000, 10000};
  Ann_place fixed(1000, 1000, 1000, 1000);
  fixed.status = Status::FIXED;
  fp.components.push_back({"ram\\[0\\]", "RAM", fixed});
  fp.blockages = {
      { true, "ram\\[0\\]", {{900, 900, 2100, 2100}, {3000, 3000, 4000, 4000}}},
      {false,           {},                           {{0, 5000, 10000, 6000}}}
  };
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "blockages.def";
  write_def(fp, path.string());
  const auto restored = read_def(path.string());
  EXPECT_EQ(restored.blockages, fp.blockages);
  EXPECT_EQ(restored.components.size(), 1);
  EXPECT_NO_THROW(verify_def_roundtrip(fp, restored));
  auto changed = restored;
  changed.blockages[0].soft = false;
  EXPECT_THROW(verify_def_roundtrip(fp, changed), std::runtime_error);
  changed = restored;
  changed.blockages[0].component = "missing";
  EXPECT_THROW(write_def(changed, path.string()), std::invalid_argument);
  changed = restored;
  changed.blockages[0].rectangles[0].xl = .5;
  EXPECT_THROW(write_def(changed, path.string()), std::invalid_argument);
  changed = restored;
  changed.components[0].place.status = Status::PLACED;
  EXPECT_THROW(placement_exclusions(changed, fp.die), std::invalid_argument);
}
TEST(Physical, PlacementExclusionsClipUnionAndSubtractFixedOccupancy) {
  Floorplan fp;
  fp.blockages = {
      { true, {}, {{-5, -5, 15, 15}, {0, 0, 10, 10}}},
      {false, {},                    {{0, 0, 6, 10}}}
  };
  const auto pieces = placement_exclusions(fp,
                                           {
                                               0, 0, 10, 10
  },
                                           {{2, 2, 8, 8}});
  double hard = 0, soft = 0;
  for (size_t i = 0; i < pieces.size(); ++i) {
    const auto& r = pieces[i].rect;
    EXPECT_GE(r.xl, 0);
    EXPECT_GE(r.yl, 0);
    EXPECT_LE(r.xh, 10);
    EXPECT_LE(r.yh, 10);
    const auto area = (r.xh - r.xl) * (r.yh - r.yl);
    (pieces[i].kind == Placement_mask::hard ? hard : soft) += area;
    EXPECT_FALSE(r.xl < 8 && r.xh > 2 && r.yl < 8 && r.yh > 2);
    for (size_t j = 0; j < i; ++j) {
      const auto& q = pieces[j].rect;
      EXPECT_FALSE(r.xl < q.xh && r.xh > q.xl && r.yl < q.yh && r.yh > q.yl);
    }
  }
  EXPECT_DOUBLE_EQ(hard, 36);  // 60 minus the 24-DBU² fixed overlap.
  EXPECT_DOUBLE_EQ(soft, 28);
  EXPECT_TRUE(placement_exclusions(fp, {20, 20, 30, 30}).empty());
}
TEST(Physical, LargeExclusionSweepMatchesIndependentRaster) {
  Floorplan fp;
  fp.blockages = {
      {false, {}, std::vector<Rect>(1100, {0, 0, 1, 1})},
      {true, {}, {}}
  };
  for (int i = 0; i < 120; ++i) {
    const double x = (i * 17) % 37 - 3, y = (i * 11) % 29 - 2;
    fp.blockages[i % 2].rectangles.push_back({x, y, x + 1 + i % 5, y + 1 + i % 4});
  }
  std::vector<Rect> fixed;
  for (int i = 0; i < 17; ++i) {
    const double x = (i * 7) % 32, y = (i * 13) % 24;
    fixed.push_back({x, y, x + 3, y + 2});
  }
  const auto pieces = placement_exclusions(fp, {0, 0, 32, 24}, fixed);
  const auto contains = [](const Rect& r, double x, double y) { return r.xl <= x && x < r.xh && r.yl <= y && y < r.yh; };
  size_t expected_area = 0;
  for (double y = .5; y < 24; y += 1) {
    for (double x = .5; x < 32; x += 1) {
      auto expected = Placement_mask::none;
      for (const auto& b : fp.blockages) {
        for (const auto& r : b.rectangles) {
          if (contains(r, x, y) && (expected == Placement_mask::none || !b.soft)) {
            expected = b.soft ? Placement_mask::soft : Placement_mask::hard;
          }
        }
      }
      for (const auto& r : fixed) {
        if (contains(r, x, y)) {
          expected = Placement_mask::none;
        }
      }
      expected_area += expected != Placement_mask::none;
      size_t matches = 0;
      for (const auto& p : pieces) {
        if (contains(p.rect, x, y)) {
          ++matches;
          EXPECT_EQ(p.kind, expected);
        }
      }
      EXPECT_EQ(matches, expected == Placement_mask::none ? 0 : 1) << x << ',' << y;
    }
  }
  double area = 0;
  bool seen_soft = false;
  for (const auto& p : pieces) {
    EXPECT_GE(p.rect.xl, 0);
    EXPECT_GE(p.rect.yl, 0);
    EXPECT_LE(p.rect.xh, 32);
    EXPECT_LE(p.rect.yh, 24);
    if (p.kind == Placement_mask::soft) {
      seen_soft = true;
    } else {
      EXPECT_FALSE(seen_soft);
    }
    area += (p.rect.xh - p.rect.xl) * (p.rect.yh - p.rect.yl);
  }
  EXPECT_DOUBLE_EQ(area, expected_area);
}
TEST(Physical, LargeSparseFixedOccupancyDoesNotFillWhitespace) {
  Floorplan fp;
  fp.blockages = {
      {false, {}, {}}
  };
  for (int y = 0; y < 64; ++y) {
    for (int x = 0; x < 64; ++x) {
      fp.blockages.front().rectangles.push_back({double(2 * x), double(2 * y), double(2 * x + 1), double(2 * y + 1)});
    }
  }
  const auto pieces = placement_exclusions(fp, {0, 0, 128, 128});
  ASSERT_EQ(pieces.size(), 4096);
  for (const auto& p : pieces) {
    EXPECT_EQ(p.kind, Placement_mask::hard);
    EXPECT_DOUBLE_EQ(p.rect.xh - p.rect.xl, 1);
    EXPECT_DOUBLE_EQ(p.rect.yh - p.rect.yl, 1);
    EXPECT_EQ(static_cast<int>(p.rect.xl) % 2, 0);
    EXPECT_EQ(static_cast<int>(p.rect.yl) % 2, 0);
  }
}
TEST(Physical, UnsupportedBlockagesFailBeforeTheyCanBeDropped) {
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "unsupported_blockage.def";
  for (const std::string body : {"PLACEMENT + PARTIAL 50 RECT ( 0 0 ) ( 100 100 )", "LAYER met1 RECT ( 0 0 ) ( 100 100 )",
                                 "PLACEMENT POLYGON ( 0 0 ) ( 100 0 ) ( 100 100 )", "PLACEMENT + COMPONENT absent RECT ( 0 0 ) ( 100 100 )"}) {
    {
      std::ofstream out(path);
      out << "VERSION 5.8 ;\nDESIGN top ;\nUNITS DISTANCE MICRONS 1000 ;\n"
             "DIEAREA ( 0 0 ) ( 1000 1000 ) ;\nBLOCKAGES 1 ;\n- "
          << body << " ;\nEND BLOCKAGES\nEND DESIGN\n";
    }
    EXPECT_ANY_THROW(read_def(path.string())) << body;
  }
}
TEST(Physical, SegmentedRowAdapterPreservesEveryAvailableSiteAndOrientation) {
  Technology tech;
  tech.sites["core"] = {1, 1, true};
  Floorplan fp;
  fp.design = "segmented";
  fp.die = {0, 0, 10000, 4000};
  fp.rows = {
      {"r0a", "core",    0,    0,  6, 1000,  Orientation::N},
      {"r0b", "core", 8000,    0,  2, 1000,  Orientation::N},
      {"r1a", "core",    0, 1000,  6, 1000, Orientation::FS},
      {"r1b", "core", 8000, 1000,  2, 1000, Orientation::FS},
      { "r3", "core",    0, 3000, 10, 1000, Orientation::FS}
  };
  fp.blockages = {
      {true, {}, {{9000, 0, 10000, 1000}}}
  };
  const auto adapted = rectangular_placement_frame(fp, tech);
  ASSERT_EQ(adapted.rows.size(), 4);
  ASSERT_EQ(adapted.blockages.size(), 2);
  EXPECT_EQ(adapted.blockages.front(), fp.blockages.front());
  EXPECT_FALSE(adapted.blockages.back().soft);
  ASSERT_EQ(adapted.blockages.back().rectangles.size(), 2);
  for (int row = 0; row < 4; ++row) {
    EXPECT_EQ(adapted.rows[row].x, 0);
    EXPECT_EQ(adapted.rows[row].y, row * 1000);
    EXPECT_EQ(adapted.rows[row].count, 10);
    if (row != 2) {
      EXPECT_EQ(adapted.rows[row].orientation, row % 2 ? Orientation::FS : Orientation::N);
    }
    for (int site = 0; site < 10; ++site) {
      const bool original = std::any_of(fp.rows.begin(), fp.rows.end(),
                                        [&](const auto& r) { return r.y == row * 1000 && site * 1000 >= r.x && site * 1000 < r.x + r.count * r.step; });
      const bool masked = std::any_of(adapted.blockages.back().rectangles.begin(), adapted.blockages.back().rectangles.end(),
                                      [&](const auto& r) { return site * 1000 >= r.xl && site * 1000 < r.xh && row * 1000 >= r.yl && row * 1000 < r.yh; });
      EXPECT_EQ(original, !masked) << row << ':' << site;
    }
  }
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "segmented_stage.def";
  write_def(adapted, path.string());
  EXPECT_NO_THROW(verify_def_roundtrip(adapted, read_def(path.string())));
  EXPECT_EQ(fp.rows.size(), 5);  // original input was never rewritten
}
TEST(Physical, PrecutRowsPreserveFixedMacroRoutingAndRealExclusions) {
  Technology tech;
  tech.sites["core"] = {1, 1, true};
  auto& bank = tech.macros["SRAM"];
  bank.klass = "BLOCK";
  bank.width = 1;
  bank.height = 2;
  Floorplan fp;
  fp.die = {0, 0, 8000, 2000};
  fp.rows = {
      {"a", "core",    0,    0, 1, 1000},
      {"b", "core", 6000,    0, 2, 1000},
      {"c", "core",    0, 1000, 8, 1000}
  };
  Ann_place fixed(2000, 0, 0, 0);  // A read DEF supplies no dimensions; the rotated LEF footprint is authoritative.
  fixed.orientation = Orientation::E;
  fixed.status = Status::FIXED;
  auto movable = fixed;
  movable.status = Status::PLACED;
  movable.x = 4000;
  fp.components = {
      { "sram", "SRAM",   fixed},
      {"trial", "SRAM", movable}
  };
  fp.blockages = {
      {false, {}, {{2500, 0, 3000, 1000}}}
  };
  std::vector<Rect> gaps;
  const auto solver = rectangular_placement_frame(fp, tech, &gaps);
  const auto covered = [](const std::vector<Rect>& rects, double x) {
    return std::any_of(rects.begin(), rects.end(), [&](const Rect& r) { return r.xl <= x && x < r.xh && r.yl <= 500 && 500 < r.yh; });
  };
  EXPECT_TRUE(covered(solver.blockages.back().rectangles, 3500));  // No standard-cell site under the macro.
  EXPECT_FALSE(covered(gaps, 2250));
  EXPECT_FALSE(covered(gaps, 3500));                                // Routing there follows the actual rotated macro obstruction.
  EXPECT_TRUE(covered(gaps, 1500));                                 // The true notch still excludes all routing.
  EXPECT_TRUE(covered(gaps, 4750));                                 // A movable candidate cannot punch a hole in the notch.
  EXPECT_TRUE(covered(solver.blockages.front().rectangles, 2750));  // Explicit hard overlap is preserved.
}
TEST(Physical, SegmentedRowAdapterRejectsAmbiguousOrOffGridFrames) {
  Technology tech;
  tech.sites["core"] = {1, 1, true};
  Floorplan fp;
  fp.die = {0, 0, 10000, 4000};
  fp.rows = {
      {"r0", "core", 0,    0, 10, 1000,  Orientation::N},
      {"r1", "core", 0, 1000, 10, 1000, Orientation::FS}
  };
  for (int mode = 0; mode < 4; ++mode) {
    auto changed = fp;
    if (mode == 0) {
      changed.rows[1].y = 500;
    }
    if (mode == 1) {
      changed.rows[1].step = 500;
    }
    if (mode == 2) {
      changed.rows[1].orientation = Orientation::E;
    }
    if (mode == 3) {
      changed.rows.push_back({"overlap", "core", 1000, 0, 2, 1000, Orientation::N});
    }
    EXPECT_THROW(rectangular_placement_frame(changed, tech), std::invalid_argument) << mode;
  }
}
TEST(Physical, DefFixedWiresSpecialNetsAndViasRoundtrip) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR"));
  const auto input = dir / "fixed_input.def";
  {
    std::ofstream out(input);
    out << R"(VERSION 5.8 ;
DESIGN wires ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
VIAS 1 ;
- via12 + RECT M1 ( -10 -20 ) ( 10 20 )
        + RECT V1 ( -5 -5 ) ( 5 5 )
        + RECT M2 ( -20 -10 ) ( 20 10 ) ;
END VIAS
COMPONENTS 2 ;
- u0 inv + FIXED ( 100 100 ) N ;
- u1 inv + FIXED ( 500 100 ) FS ;
END COMPONENTS
PINS 1 ;
- VDD + NET VDD + DIRECTION INOUT + USE POWER
  + LAYER M1 ( -10 -10 ) ( 10 10 ) + FIXED ( 100 0 ) N ;
END PINS
SPECIALNETS 1 ;
- VDD ( * VDD ) ( PIN VDD ) + USE POWER
  + ROUTED M1 20 + SHAPE FOLLOWPIN ( 0 0 0 ) ( 10000 * 0 )
  NEW M1 20 ( 100 0 ) via12 ;
END SPECIALNETS
NETS 1 ;
- n ( u0 Y ) ( u1 A ) + USE SIGNAL
  + FIXED M1 ( 110 120 ) via12
  NEW M2 ( 110 120 0 ) ( 510 * 0 ) via12 FS ;
END NETS
END DESIGN
)";
  }
  const auto fp = read_def(input.string());
  ASSERT_EQ(fp.nets.size(), 1);
  ASSERT_EQ(fp.special_nets.size(), 1);
  ASSERT_EQ(fp.vias.size(), 1);
  ASSERT_EQ(fp.terminals.size(), 1);
  EXPECT_EQ(fp.terminals[0].use, "POWER");
  ASSERT_EQ(fp.nets[0].wires.size(), 1);
  EXPECT_EQ(fp.nets[0].wires[0].type, "FIXED");
  ASSERT_EQ(fp.nets[0].wires[0].paths.size(), 2);
  const auto& path = fp.nets[0].wires[0].paths[1];
  ASSERT_EQ(path.steps.size(), 3);
  EXPECT_EQ(std::get<Route_point>(path.steps[1]).y, 120);
  EXPECT_EQ(std::get<Route_point>(path.steps[1]).extension, 0);
  EXPECT_EQ(std::get<Route_via>(path.steps[2]).orientation, Orientation::FS);
  EXPECT_EQ(fp.special_nets[0].wires[0].paths[0].shape, "FOLLOWPIN");
  const auto output = dir / "fixed_output.def";
  write_def(fp, output.string());
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def(output.string())));
  auto broken = fp;
  std::get<Route_point>(broken.nets[0].wires.edit()[0].paths[1].steps[1]).x++;
  EXPECT_THROW(verify_def_roundtrip(fp, broken), std::runtime_error);
  broken = fp;
  broken.vias[0].shapes[0].rect.xh++;
  EXPECT_THROW(verify_def_roundtrip(fp, broken), std::runtime_error);
  broken = fp;
  broken.special_nets[0].wires.clear();
  EXPECT_THROW(verify_def_roundtrip(fp, broken), std::runtime_error);
}
TEST(Physical, DefUnsupportedRouteMustNotDisappear) {
  const auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "unsupported_route.def";
  for (const std::string route : {"+ FIXED M1 MASK 1 ( 0 0 ) ( 100 0 )", "+ FIXED M1 TAPER ( 0 0 ) ( 100 0 )"}) {
    {
      std::ofstream out(path);
      out << "VERSION 5.8 ;\nDESIGN top ;\nUNITS DISTANCE MICRONS 1000 ;\n"
             "NETS 1 ;\n- n "
          << route << " ;\nEND NETS\nEND DESIGN\n";
    }
    EXPECT_THROW(read_def(path.string()), std::runtime_error) << route;
  }
  // The parser drops what a special net has beside its wires with every wire that it hands over.
  std::string rail = "+ ROUTED M1 20 ( 0 0 ) ( 100 0 )", via = " + VIA via12 ( 0 0 )", vias;
  for (int i = 0; i < 1500; ++i) {
    rail += std::format(" NEW M1 20 ( 0 {0} ) ( 100 {0} )", 100 * (i + 1));
    vias += via;
  }
  const auto special = [&](const std::string& route) {
    std::ofstream(path) << "VERSION 5.8 ;\nDESIGN top ;\nUNITS DISTANCE MICRONS 1000 ;\nSPECIALNETS 1 ;\n- VDD " << route
                        << " + USE POWER ;\nEND SPECIALNETS\nEND DESIGN\n";
    return read_def(path.string());
  };
  for (const std::string other : {"+ RECT M1 ( 0 0 ) ( 11 11 )", "+ MASK 1 + RECT M1 ( 0 0 ) ( 10 10 )", "+ POLYGON M1 ( 0 0 ) ( 10 0 ) ( 10 10 )",
                                  "+ SHIELD VSS M1 20 ( 0 0 ) ( 100 0 )"}) {
    EXPECT_THROW(special(other + " " + rail), std::runtime_error) << other;
    EXPECT_THROW(special(rail + " " + other), std::runtime_error) << other;
  }
  const auto tech = read_lef({routing_lef().string()});
  const std::string patch = "+ RECT M1 ( 0 0 ) ( 10 10 )";
  for (const auto& route : {patch + " " + rail, rail + " " + patch}) {
    const auto fp = special(route);
    const auto shapes = route_geometry(tech, fp, fp.special_nets.at(0), true);
    ASSERT_EQ(shapes.size(), 1502);
    EXPECT_EQ(std::ranges::count(shapes,
                                 Shape{
                                     "M1", {0, 0, 10, 10}
    }),
              1);
  }
  const auto with_vias = special(rail + vias);  // more of them than the parser keeps: it hands over the net once more
  ASSERT_EQ(with_vias.special_nets.at(0).wires.size(), 1);
  EXPECT_EQ(with_vias.special_nets[0].wires[0].paths.size(), 1501);
}
TEST(Physical, SpecialRectanglesSurvivePartialCallbacksAndRoundTrip) {
  std::string text
      = "VERSION 5.8 ;\nDESIGN top ;\nUNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 2000 5000 ) ;\n"
        "SPECIALNETS 1 ;\n- supply ( * supply ) + USE POWER\n";
  std::vector<Shape> expected;
  for (int i = 0; i < 1001; ++i) {
    text += std::format("+ RECT M1 ( 1 {} ) ( 98 {} )\n", 4 * i, 4 * i + 2);
    expected.push_back({
        "M1", {1, double(4 * i), 98, double(4 * i + 2)}
    });
  }
  text += "+ FIXED + SHAPE STRIPE + RECT M1 ( 101 1 ) ( 111 98 ) ;\nEND SPECIALNETS\nEND DESIGN\n";
  expected.push_back({
      "M1", {101, 1, 111, 98}
  });
  const auto fp = read_def_text(text, "rectangles.def");
  const auto tech = read_lef({routing_lef().string()});
  const auto& net = fp.special_nets.at(0);
  EXPECT_EQ(route_geometry(tech, fp, net, true), expected);
  ASSERT_FALSE(net.wires.empty());
  EXPECT_EQ(net.wires[net.wires.size() - 1].type, "FIXED");
  EXPECT_EQ(net.wires[net.wires.size() - 1].paths.at(0).shape, "STRIPE");
  const auto path = (std::filesystem::path(std::getenv("TEST_TMPDIR")) / "stripes.def").string();
  write_def(fp, path);
  const auto reread = read_def(path, &fp);
  EXPECT_EQ(reread.special_nets, fp.special_nets);
}
namespace {
Wire power_wire(const std::string& type, int paths, int64_t y) {
  Wire wire{type, {}};
  for (int i = 0; i < paths; ++i) {
    wire.paths.push_back({
        "M1", 20, i % 3 ? "STRIPE" : "", {Route_point{i, y, {}}, Route_point{i, y + 100, {}}},
                 {},
                 false
    });
  }
  return wire;
}
Floorplan power_frame() {
  Floorplan fp;
  fp.design = "grid";
  fp.die = {0, 0, 10000, 10000};
  // The parser hands over at most 1000 paths at a time: more of them, exactly as many, and fewer.
  fp.special_nets = {
      {"VDD", {}, std::vector<Wire>{power_wire("ROUTED", 2500, 0), power_wire("FIXED", 1000, 200), power_wire("COVER", 1, 400)},  "POWER"},
      {"VSS", {},                                                             std::vector<Wire>{power_wire("FIXED", 1001, 600)}, "GROUND"},
      {"VNW", {},                                                                                                            {},  "POWER"},
      {"VPW", {},                                                                std::vector<Wire>{power_wire("FIXED", 2, 800)}, "GROUND"},
  };
  return fp;
}
}  // namespace
TEST(Physical, LongSpecialWiresReadWholeAndInOrder) {
  const auto path = (std::filesystem::path(std::getenv("TEST_TMPDIR")) / "power_grid.def").string();
  const auto fp = power_frame();
  write_def(fp, path);
  const auto read = read_def(path);
  ASSERT_EQ(read.special_nets.size(), fp.special_nets.size());
  for (size_t i = 0; i < fp.special_nets.size(); ++i) {
    EXPECT_TRUE(read.special_nets[i] == fp.special_nets[i]) << fp.special_nets[i].name;
  }
}
TEST(Physical, FramesShareTheSpecialWiresThatTheyHaveInCommon) {
  const auto path = (std::filesystem::path(std::getenv("TEST_TMPDIR")) / "shared_grid.def").string();
  const auto known = power_frame();
  write_def(known, path);
  const auto same = read_def(path, &known);
  for (size_t i = 0; i < known.special_nets.size(); ++i) {
    EXPECT_TRUE(same.special_nets.at(i).wires.shares(known.special_nets[i].wires)) << known.special_nets[i].name;
  }
  // Whatever differs, a net is read as the file has it, and only the other nets are shared.
  const std::vector<std::function<void(Floorplan&)>> edits{
      [](Floorplan& fp) {
        fp.special_nets[0].wires.edit()[0].paths[0].steps = {
            Route_point{5,   0, {}},
            Route_point{5, 100, {}}
        };
      },
      [](Floorplan& fp) { fp.special_nets[0].wires.edit()[0].paths[1700].width = 40; },
      [](Floorplan& fp) { fp.special_nets[0].wires.edit()[0].paths.pop_back(); },
      [](Floorplan& fp) { fp.special_nets[0].wires.edit()[0].paths.push_back(fp.special_nets[0].wires[0].paths[0]); },
      [](Floorplan& fp) { fp.special_nets[0].wires.edit()[1].type = "ROUTED"; },
      [](Floorplan& fp) { fp.special_nets[0].wires.edit().pop_back(); },
      [](Floorplan& fp) { fp.special_nets[0].wires.edit().back().paths.push_back(fp.special_nets[0].wires[0].paths[0]); },
      [](Floorplan& fp) { fp.special_nets[0].wires.edit().push_back(power_wire("COVER", 3, 900)); },
      [](Floorplan& fp) { fp.special_nets[0].wires.clear(); },
      [](Floorplan& fp) { fp.special_nets[0].name = "VDDA"; },
  };
  for (size_t e = 0; e < edits.size(); ++e) {
    auto other = known;
    edits[e](other);
    write_def(other, path);
    const auto read = read_def(path, &known);
    ASSERT_EQ(read.special_nets.size(), other.special_nets.size()) << e;
    for (size_t i = 0; i < other.special_nets.size(); ++i) {
      EXPECT_TRUE(read.special_nets[i] == other.special_nets[i]) << e << ' ' << other.special_nets[i].name;
      EXPECT_EQ(read.special_nets[i].wires.shares(known.special_nets[i].wires), i != 0 || known.special_nets[i].wires.empty()) << e << ' ' << i;
    }
  }
  // A net more or less moves the others: they are read, not mixed up.
  auto fewer = known;
  fewer.special_nets.erase(fewer.special_nets.begin());
  write_def(fewer, path);
  EXPECT_TRUE(read_def(path, &known).special_nets == fewer.special_nets);
  write_def(known, path);
  EXPECT_TRUE(read_def(path, &fewer).special_nets == known.special_nets);
}
TEST(Physical, ARoutedFrameSharesTheWiresOfTheNetsThatStayAsTheyWere) {
  auto routed = power_frame();
  const auto metal = [](int x) { return Wire{"ROUTED", {{"M1", {}, {}, {Route_point{x, 0, {}}, Route_point{x, 100, {}}}}}}; };
  for (int i = 0; i < 4; ++i) {
    routed.nets.push_back({
        "n" + std::to_string(i), {{"PIN", "p" + std::to_string(i)}},
           {metal(i), metal(10 + i)}
    });
  }
  auto repaired = routed;
  repaired.nets[1].wires.edit()[1] = metal(50);
  repaired.nets[2].name = "renamed";
  std::ostringstream text;
  write_def(repaired, text);
  const auto read = read_def_snapshot_text(text.str(), "repaired.def", nullptr, &routed);
  EXPECT_TRUE(read.nets == repaired.nets);
  EXPECT_TRUE(read.nets == read_def_snapshot_text(text.str(), "repaired.def").nets);
  for (size_t i = 0; i < read.nets.size(); ++i) {
    EXPECT_EQ(read.nets[i].wires.shares(routed.nets[i].wires), i == 0 || i == 3) << i;
  }
}
// A frame that was read hands its special nets on to the next text with the same ones, so that a power grid is parsed once. The
// result must be what the text gives alone, also for a text that differs where it is easily overlooked.
TEST(Physical, SpecialNetsOfTheSameTextAreNotParsedAgain) {
  const auto path = (std::filesystem::path(std::getenv("TEST_TMPDIR")) / "known_grid.def").string();
  auto fp = power_frame();
  Ann_place at(100, 200, 0, 0);
  at.status = Status::PLACED;
  fp.components = {
      {"u1", "INV", at},
      {"u2", "INV", at}
  };
  fp.nets = {
      {"n", {{"u1", "Y"}, {"u2", "A"}}}
  };
  write_def(fp, path);
  const auto first = read_def(path);
  ASSERT_TRUE(first.special_nets_text);
  // Another placement with one cell more.
  fp.components[0].place.x = 300;
  fp.components.push_back({"u3", "BUF", at});
  fp.nets.push_back({
      "m", {{"u3", "A"}, {"u1", "A"}}
  });
  write_def(fp, path);
  const auto next = read_def(path, &first);
  EXPECT_EQ(next.special_nets_text, first.special_nets_text);
  EXPECT_NO_THROW(verify_def_roundtrip(fp, next));
  // Edits of the frame don't change what its text said.
  auto edited = read_def_snapshot(path);
  edited.special_nets[0].wires.edit()[0].paths.pop_back();
  edited.special_nets.pop_back();
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def(path, &edited)));

  const std::string plain
      = "VERSION 5.5 ;\nDESIGN grid ;\nUNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 1000 1000 ) ;\n"
        "COMPONENTS 1 ;\n- u1 INV ;\nEND COMPONENTS\n"
        "SPECIALNETS 1 ;\n- vdd + USE POWER + FIXED M1 20 + SHAPE STRIPE ( 0 0 ) ( 0 100 ) ;\nEND SPECIALNETS\n"
        "NETS 1 ;\n- n ( u1 A ) ;\nEND NETS\nEND DESIGN\n";
  const auto with = [](std::string text, std::string_view from, std::string_view to) { return text.replace(text.find(from), from.size(), to); };
  const auto read = [&](const std::string& text, const Floorplan* known) {
    std::ofstream(path) << text;
    try {
      auto got = read_def(path, known);
      const bool same = known && known->special_nets_text && got.special_nets_text == known->special_nets_text;
      got.special_nets_text.reset();
      return std::tuple{std::move(got), std::string{}, same};
    } catch (const std::exception& e) {
      return std::tuple{Floorplan{}, std::string(e.what()), false};
    }
  };
  // Net names from an alias whose lines look like those of a component.
  const auto alias = with(with(plain, "DESIGN", "&ALIAS &RAIL =\n- vdd ;\n&ENDALIAS\nDESIGN"),
                          "- vdd + USE POWER + FIXED M1 20 + SHAPE STRIPE ( 0 0 ) ( 0 100 ) ;", "&RAIL");
  struct Case {
    std::string known, text;
    bool same;  // the special nets can be taken over
  };
  const std::vector<Case> cases{
      {plain, plain, true},
      {plain, with(plain, "- u1 INV ;", "- u7 BUF + PLACED ( 5 5 ) N ;"), true},
      {plain, with(plain, "( 0 100 )", "( 0 101 )"), false},
      {plain, with(plain, "DESIGN", "NAMESCASESENSITIVE OFF ;\nDESIGN"), false},
      {plain, with(plain, "- u1 INV ;", "- u1 INV ; END COMPONENTS\nSPECIALNETS 1 ;\n- vss ;\nEND SPECIALNETS\nCOMPONENTS 0 ;"), false},
      {plain, with(plain, "NETS 1 ;\n- n", "SPECIALNETS 1 ;\n- vss + USE GROUND ;\nEND SPECIALNETS\nNETS 1 ;\n- n"), false},
      {plain, with(plain, "- n ( u1 A ) ;", "- n ( u1 A ) + ;"), false},
      {plain, with(plain, "- n ( u1 A ) ;", "- n ( u1 A ) + FIXED M1 ( 0 0 ) ( 0 100 ) TAPER ;"), false},
      {plain, with(plain, "END SPECIALNETS\n", "END SPECIALNETS "), false},
      {plain, plain.substr(0, plain.find("END SPECIALNETS")), false},
      {plain, with(plain, plain.substr(plain.find("SPECIALNETS"), plain.find("NETS 1 ;\n- n") - plain.find("SPECIALNETS")), ""), false},
      {alias, alias, false},
      {alias, with(alias, "- vdd ;", "- vss ;"), false},
  };
  for (size_t i = 0; i < cases.size(); ++i) {
    std::ofstream(path) << cases[i].known;
    const auto known = read_def(path);
    const auto [alone, why, unused] = read(cases[i].text, nullptr);
    const auto [got, reason, same] = read(cases[i].text, &known);
    EXPECT_EQ(reason, why) << i;
    EXPECT_NO_THROW(verify_def_roundtrip(alone, got)) << i;
    EXPECT_EQ(same, cases[i].same) << i;
  }
}
TEST(Physical, SignalPatchRoundtrip) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR"));
  const auto input = dir / "patch.def";
  {
    std::ofstream out(input);
    out << "VERSION 5.8 ;\nDESIGN patch ;\nUNITS DISTANCE MICRONS 1000 ;\n"
           "NETS 1 ;\n- n + FIXED M1 ( 100 200 ) RECT ( -12 -38 12 -27 )"
           " ( 300 200 ) ;\nEND NETS\nEND DESIGN\n";
  }
  const auto fp = read_def(input.string());
  const auto& steps = fp.nets.at(0).wires.at(0).paths.at(0).steps;
  ASSERT_EQ(steps.size(), 3);
  EXPECT_EQ(std::get<Route_rect>(steps[1]), (Route_rect{-12, -38, 12, -27}));
  const auto output = dir / "patch_out.def";
  write_def(fp, output.string());
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def(output.string())));
  auto invalid = fp;
  invalid.nets[0].wires.edit()[0].paths[0].steps[1] = Route_rect{1, 0, 1, 10};
  EXPECT_THROW(write_def(invalid, output.string()), std::runtime_error);
  invalid = fp;
  invalid.nets[0].wires.edit()[0].paths[0].steps.erase(invalid.nets[0].wires[0].paths[0].steps.begin());
  EXPECT_THROW(write_def(invalid, output.string()), std::runtime_error);
}
TEST(Physical, DefGeneratedViaRoundtrip) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR"));
  const auto path = dir / "generated_via.def";
  {
    std::ofstream out(path);
    out << R"(VERSION 5.8 ;
DESIGN generated ;
UNITS DISTANCE MICRONS 1000 ;
VIAS 1 ;
- array12 + VIARULE M2_M1 + CUTSIZE 18 18 + LAYERS M1 V1 M2
  + CUTSPACING 18 18 + ENCLOSURE 0 0 2 0 + ROWCOL 2 3
  + ORIGIN 4 -5 + OFFSET 1 2 3 4 ;
END VIAS
END DESIGN
)";
  }
  const auto fp = read_def(path.string());
  ASSERT_EQ(fp.vias.size(), 1);
  ASSERT_TRUE(fp.vias[0].generated);
  EXPECT_EQ(fp.vias[0].generated->rule, "M2_M1");
  EXPECT_EQ(fp.vias[0].generated->row_col, (std::array<int64_t, 2>{2, 3}));
  const auto output = dir / "generated_via_out.def";
  write_def(fp, output.string());
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def(output.string())));
}
TEST(Physical, DefRejectsMalformedCustomWiresBeforeOpeningOutput) {
  Floorplan fp;
  fp.design = "bad_wire";
  Net net;
  net.name = "n";
  Wire wire;
  Route_path route;
  route.layer = "M2";
  route.steps = {
      Route_point{  0,   0, {}},
      Route_point{100, 100, {}}
  };
  wire.paths.push_back(route);
  net.wires.push_back(wire);
  fp.nets.push_back(net);
  const auto output = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "invalid_custom.def";
  {
    std::ofstream out(output);
    out << "preserved";
  }
  EXPECT_THROW(write_def(fp, output.string()), std::runtime_error);
  std::ifstream in(output);
  std::string text;
  in >> text;
  EXPECT_EQ(text, "preserved");
  fp.nets[0].wires.edit()[0].paths[0].steps = {Route_via{"v12"}};
  EXPECT_THROW(write_def(fp, output.string()), std::runtime_error);
  fp.nets[0].wires.edit()[0].paths.clear();
  EXPECT_THROW(write_def(fp, output.string()), std::runtime_error);
  fp.nets[0].wires.edit()[0] = wire;
  fp.nets[0].wires.edit()[0].paths[0].steps = {
      Route_point{  0, 0, {}},
      Route_point{100, 0, {}}
  };
  fp.special_nets = std::move(fp.nets);
  EXPECT_THROW(write_def(fp, output.string()), std::runtime_error);  // special wires need explicit width
}
TEST(Physical, ViaOnlySpecialPathHasZeroWidth) {
  Floorplan fp;
  fp.design = "pg";
  fp.die = {0, 0, 1000, 1000};
  Via via;
  via.name = "v12";
  via.shapes = {
      {"M1", {-10, -10, 10, 10}},
      {"V1",     {-5, -5, 5, 5}},
      {"M2", {-10, -10, 10, 10}}
  };
  fp.vias.push_back(via);
  Route_path path;
  path.layer = "M1";
  path.width = 0;
  path.shape = "STRIPE";
  path.steps = {
      Route_point{100, 100, {}},
      Route_via{"v12"}
  };
  Net net;
  net.name = "VDD";
  net.use = "POWER";
  net.wires.push_back({"ROUTED", {path}});
  fp.special_nets.push_back(net);
  const auto file = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "via_only.def";
  write_def(fp, file.string());
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def(file.string())));
  fp.special_nets[0].wires.edit()[0].paths[0].steps.push_back(Route_point{200, 100, {}});
  EXPECT_THROW(write_def(fp, file.string()), std::runtime_error);
}
TEST(Physical, SnapshotPreservesCtsNetRulesAndPathTaper) {
  const auto file = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "clock_ndr.def";
  const std::string text = R"(VERSION 5.8 ;
DESIGN clocks ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
NONDEFAULTRULES 1 ;
- CTS_NDR_0 + HARDSPACING + LAYER M1 WIDTH 40 SPACING 80 ;
END NONDEFAULTRULES
NETS 1 ;
- clk ( PIN clk ) ( ff CK ) + USE CLOCK + NONDEFAULTRULE CTS_NDR_0
  + ROUTED M1 ( 100 100 ) ( 500 * ) NEW M1 TAPER ( 500 100 ) ( 600 * ) ;
END NETS
END DESIGN
)";
  std::ofstream(file) << text;
  EXPECT_THROW(read_def(file.string()), std::runtime_error);
  const auto fp = read_def_snapshot(file.string());
  EXPECT_EQ(fp.nondefault_rules.at("CTS_NDR_0").at("M1"), 40);
  EXPECT_EQ(fp.snapshot_ndr.net_rules.at("clk"), "CTS_NDR_0");
  EXPECT_TRUE(fp.snapshot_ndr.spacing.at("CTS_NDR_0").hard);
  EXPECT_EQ(fp.snapshot_ndr.spacing.at("CTS_NDR_0").layers.at("M1"), 80);
  ASSERT_EQ(fp.nets.at(0).wires.at(0).paths.size(), 2u);
  EXPECT_FALSE(fp.nets[0].wires[0].paths[0].taper);
  EXPECT_TRUE(fp.nets[0].wires[0].paths[1].taper);
  EXPECT_THROW(write_def(fp, file.string()), std::invalid_argument);
  auto unknown = text;
  unknown.replace(unknown.rfind("CTS_NDR_0"), 9, "NO_RULE");
  std::ofstream(file) << unknown;
  EXPECT_THROW(read_def_snapshot(file.string()), std::runtime_error);
}

TEST(Physical, LibraryNondefaultRuleUsesDefUnitsAndPreservesTaper) {
  const auto dir = std::filesystem::path(testing::TempDir());
  const auto lef = dir / "ndr.lef", def = dir / "ndr.def";
  std::ofstream(lef) << R"(VERSION 5.8 ;
UNITS DATABASE MICRONS 2000 ; END UNITS
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.02 ; END M1
NONDEFAULTRULE wide HARDSPACING ;
 LAYER M1 WIDTH 0.04 ; SPACING 0.08 ; END M1
 MINCUTS V1 2 ;
END wide
END LIBRARY
)";
  const auto tech = read_lef({lef.string()});
  ASSERT_EQ(tech.nondefault_rules.at("wide").min_cuts.at("V1"), 2);
  std::ofstream(def) << R"(VERSION 5.8 ;
DESIGN d ; UNITS DISTANCE MICRONS 1000 ;
NETS 1 ;
- n + NONDEFAULTRULE wide + ROUTED M1 ( 0 0 ) ( 100 * ) NEW M1 TAPER ( 100 0 ) ( 200 * ) ;
END NETS
END DESIGN
)";
  const auto fp = read_def_snapshot(def.string(), &tech);
  EXPECT_EQ(fp.nondefault_rules.at("wide").at("M1"), 40);
  EXPECT_EQ(fp.snapshot_ndr.spacing.at("wide").layers.at("M1"), 80);
  EXPECT_TRUE(fp.snapshot_ndr.spacing.at("wide").hard);
  std::vector<Rect> wires;
  visit_route_geometry(tech, fp, fp.nets.front(), [&](const Shape& s) { wires.push_back(s.rect); });
  ASSERT_EQ(wires.size(), 2u);
  EXPECT_EQ(wires[0].yh - wires[0].yl, 40);
  EXPECT_EQ(wires[1].yh - wires[1].yl, 20);
}
TEST(Physical, PathTaperRuleRoundtripAndRejection) {
  Floorplan fp;
  fp.design = "wide";
  fp.die = {0, 0, 1000, 1000};
  fp.nondefault_rules["wide"] = {
      {"M1", 40},
      {"M2", 80}
  };
  Net net;
  net.name = "n";
  net.wires.push_back({"FIXED", {{"M1", {}, {}, {Route_point{100, 100, 0}, Route_point{500, 100, 0}}, "wide"}}});
  fp.nets.push_back(net);
  const auto file = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "taper.def";
  write_def(fp, file.string());
  EXPECT_NO_THROW(verify_def_roundtrip(fp, read_def(file.string())));
  auto changed = fp;
  changed.nondefault_rules["wide"]["M1"] = 42;
  EXPECT_THROW(verify_def_roundtrip(fp, changed), std::runtime_error);
  fp.nondefault_rules.clear();
  EXPECT_THROW(write_def(fp, file.string()), std::runtime_error);
  // Unsupported rule constraints must not disappear on import.
  std::ifstream input(file);
  std::string text((std::istreambuf_iterator<char>(input)), {});
  input.close();
  text.insert(text.find(" + LAYER M1"), " + HARDSPACING");
  {
    std::ofstream output(file);
    output << text;
  }
  EXPECT_THROW(read_def(file.string()), std::runtime_error);
}
}  // namespace livehd::physical
