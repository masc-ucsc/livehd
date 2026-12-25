// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "inou/lefdef/tests/policy.hpp"
#include "pin_access.hpp"

#include <algorithm>

#include "gtest/gtest.h"
#include "routing_occupancy.hpp"

namespace livehd::physical {
namespace {
Technology technology() {
  Technology t;
  t.manufacturing_grid = .001;
  t.routing_layers = {"M1", "M2"};
  for (const auto& name : t.routing_layers) {
    auto& layer = t.layers[name];
    layer.width = .018;
    layer.direction = name == "M1" ? "VERTICAL" : "HORIZONTAL";
    layer.rules.loaded = true;
    layer.rules.area = .000666;
    layer.rules.spacing = {
        {.018, {}, {}}
    };
  }
  t.layers["M2"].rules.min_size = {
      {.037, .018}
  };
  t.layers["M2"].rules.properties["LEF58_RIGHTWAYONGRIDONLY"] = {"RIGHTWAYONGRIDONLY ;"};
  t.cut_layers["V1"].width = .018;
  t.cut_layers["V1"].spacing = {.018};
  t.vias["VIA12"].shapes = {
      {"M1", {-.009, -.011, .009, .011}},
      {"M2", {-.014, -.009, .014, .009}},
      {"V1", {-.009, -.009, .009, .009}}
  };
  auto& cell = t.macros["cell"];
  cell.klass = "CORE";
  cell.width = .162;
  cell.height = .270;
  cell.pins["A"] = {"INPUT", "SIGNAL", {{"M1", {.018, .027, .036, .243}}}};
  return t;
}
Floorplan frame() {
  Floorplan f;
  f.die = {0, 0, 3000, 3000};
  f.tracks = {
      {"Y", "M2", 1045, 6, 36}
  };
  Ann_place place(1000, 1000, 162, 270);
  place.status = Status::PLACED;
  f.components.push_back({"u0", "cell", place});
  return f;
}
const Pin_access_layers& staggered_access() { return fixture::profile("staggered").route.access; }
}  // namespace
TEST(PinAccess, FitsLowerPinAndBuildsMinimumAreaOnTrackEscape) {
  const auto tech = technology();
  const auto fp = frame();
  const auto r = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access());
  ASSERT_EQ(r.points.size(), 6);
  EXPECT_FALSE(r.exhausted);
  for (const auto& p : r.points) {
    EXPECT_EQ(p.x, 1027);
    EXPECT_EQ(p.via, "VIA12");
    EXPECT_EQ(p.escape.rect.xh - p.escape.rect.xl, 38);
    EXPECT_TRUE(Signal_metal_rules(tech, fp).rectangle(p.escape).legal);
  }
}
TEST(PinAccess, CutLengthUsesFixedPinUnionAndExtendsEscape) {
  auto tech = technology();
  const auto fp = frame();
  tech.cut_layers.at("V1").properties["LEF58_CUTCLASS"] = {"CUTCLASS dot WIDTH .018 ;"};
  auto& pin = tech.layers.at("M1").rules;
  ASSERT_TRUE(compile_lef58_metal_property(pin, "LEF58_MINLENGTHWITHCUT", "MINLENGTHWITHCUT .216 CUTCLASSLIST dot FROMABOVE ;"));
  ASSERT_TRUE(compile_lef58_metal_property(tech.layers.at("M2").rules, "LEF58_MINLENGTHWITHCUT", "MINLENGTHWITHCUT .051 CUTCLASSLIST dot FROMBELOW ;"));
  const auto run = [&] { return enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access()); };
  const auto access = run();
  ASSERT_EQ(access.points.size(), 6u);
  for (const auto& p : access.points) {
    EXPECT_EQ(p.escape.rect.xh - p.escape.rect.xl, 52);
  }
  pin.min_length_with_cut.front().length = .217;
  EXPECT_TRUE(run().points.empty());
  // The pin is one default M1 wire wide at every access point: a range for other widths does not bind it.
  const double width = tech.layers.at("M1").width;
  pin.min_length_with_cut.front().width = {width, width};
  EXPECT_TRUE(run().points.empty());
  pin.min_length_with_cut.front().width = {width + .001, 1};
  EXPECT_EQ(run().points.size(), 6u);
  auto& escape = tech.layers.at("M2").rules.min_length_with_cut.front();
  escape.width = {0, tech.layers.at("M2").width - .001};
  const auto unbound = run();
  ASSERT_EQ(unbound.points.size(), 6u);
  EXPECT_LT(unbound.points.front().escape.rect.xh - unbound.points.front().escape.rect.xl, 52);
}
TEST(PinAccess, EnclosureIsThatOfThePinAndTheEscapeRunsPastTheCut) {
  // Six tracks cross the pin, whose ends are 9 past the cut on the outer two and 45 on the next ones. It is as wide as
  // the cut, and the pad of the via gives 2 along it.
  struct Case {
    const char *property, *text;
    size_t points;
    double escape;  // length
    const char* reason;
  };
  for (const auto& c : {
           Case{     "LEF58_ENCLOSURE",                    "ENCLOSURE CUTCLASS dot BELOW .000 .020 ;", 4,  38, "enclosure of V1 by M1"},
           Case{     "LEF58_ENCLOSURE",                    "ENCLOSURE CUTCLASS dot ABOVE .000 .020 ;", 6,  58,                      ""},
           Case{     "LEF58_ENCLOSURE",                          "ENCLOSURE CUTCLASS dot .000 .009 ;", 6,  38,                      ""},
           Case{     "LEF58_ENCLOSURE",                    "ENCLOSURE CUTCLASS dot BELOW .001 .020 ;", 0,   0, "enclosure of V1 by M1"},
           Case{     "LEF58_ENCLOSURE",                    "ENCLOSURE CUTCLASS dot ABOVE .001 .020 ;", 0,   0,  "signal cut enclosure"},
           Case{  "LEF58_EOLENCLOSURE",          "EOLENCLOSURE .019 CUTCLASS dot LONGEDGEONLY .046 ;", 2, 110, "enclosure of V1 by M1"},
           Case{"LEF58_ENCLOSURETABLE", "ENCLOSURETABLE CUTCLASS dot WIDTH 0.0 .010 .010 .000 .000 ;", 4,  38, "enclosure of V1 by M1"},
  }) {
    SCOPED_TRACE(c.text);
    auto tech = technology();
    const auto fp = frame();
    tech.cut_layers.at("V1").properties = {
        {"LEF58_CUTCLASS", {"CUTCLASS dot WIDTH .018 ;"}},
        {      c.property,                      {c.text}}
    };
    const Signal_metal_rules rules(tech, fp);
    const auto access = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, rules, 1000, staggered_access());
    EXPECT_EQ(access.points.size(), c.points);
    for (const auto& p : access.points) {
      EXPECT_EQ(p.escape.rect.xh - p.escape.rect.xl, c.escape);
    }
    EXPECT_EQ(access.rejected.contains(c.reason), *c.reason != 0);
    Routing_occupancy occupancy(64);
    EXPECT_EQ(enumerate_pin_access(tech, fp, fp.components[0], "A", occupancy, rules, 1000, "net", staggered_access()).points.size(), c.points);
  }
}
TEST(PinAccess, ParallelEnclosureBindsWhereOtherPinMetalIsNear) {
  auto tech = technology();
  const auto fp = frame();
  tech.cut_layers.at("V1").properties = {
      { "LEF58_CUTCLASS",                                                                             {"CUTCLASS dot WIDTH .018 ;"}},
      {"LEF58_ENCLOSURE", {"ENCLOSURE CUTCLASS dot .000 .000 ; ENCLOSURE CUTCLASS dot BELOW .001 .001 PARALLEL .000 WITHIN .030 ;"}}
  };
  const Signal_metal_rules rules(tech, fp);
  // A wire 25 beside the pin along its lower half.
  const std::vector<Shape> near{
      {"M1", {1061, 1000, 1079, 1130}}
  };
  const auto points = [&](std::span<const Shape> obstacles) {
    Routing_occupancy occupancy(64);
    occupancy.insert({
        {"M1", {1018, 1027, 1036, 1243}},
        "net"
    });
    for (const auto& s : obstacles) {
      occupancy.insert({s, "other"});
    }
    const auto listed = enumerate_pin_access(tech, fp, fp.components[0], "A", obstacles, rules, 1000, staggered_access()).points.size();
    EXPECT_EQ(enumerate_pin_access(tech, fp, fp.components[0], "A", occupancy, rules, 1000, "net", staggered_access()).points.size(), listed);
    return listed;
  };
  EXPECT_EQ(points({}), 6u);
  EXPECT_EQ(points(near), 3u);
}
TEST(PinAccess, WidthMapSelectsNondefaultViaAcrossAdjacentPinShapes) {
  auto tech = technology();
  const auto fp = frame();
  tech.macros.at("cell").pins.at("A").shapes.push_back({
      "M1", {.036, .027, .054, .243}
  });
  tech.vias["Mapped"] = tech.vias.at("VIA12");
  tech.width_via_rules["V1"].push_back({
      {.036, .036},
      {.018, .018},
      "Mapped", false, false
  });
  const auto r = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access());
  ASSERT_FALSE(r.points.empty());
  for (const auto& p : r.points) {
    EXPECT_EQ(p.via, "Mapped");
  }
}
TEST(PinAccess, UnrelatedViaLayersPreserveAccessCandidatesAndBudgets) {
  auto tech = technology();
  const auto fp = frame();
  const auto before = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 6, staggered_access());
  tech.layers["M3"] = tech.layers.at("M1");
  tech.routing_layers.push_back("M3");
  tech.cut_layers["V2"] = tech.cut_layers.at("V1");
  tech.vias["VIA23"].shapes = {
      {"M2", {-.009, -.011, .009, .011}},
      {"M3", {-.014, -.009, .014, .009}},
      {"V2", {-.009, -.009, .009, .009}}
  };
  const auto after = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 6, staggered_access());
  ASSERT_FALSE(before.points.empty());
  ASSERT_EQ(before.points.size(), after.points.size());
  EXPECT_EQ(before.examined, after.examined);
  EXPECT_EQ(before.exhausted, after.exhausted);
  EXPECT_EQ(before.rejected, after.rejected);
  for (size_t i = 0; i < before.points.size(); ++i) {
    EXPECT_EQ(before.points[i].x, after.points[i].x);
    EXPECT_EQ(before.points[i].y, after.points[i].y);
    EXPECT_EQ(before.points[i].via, after.points[i].via);
    EXPECT_EQ(before.points[i].escape, after.points[i].escape);
    EXPECT_EQ(before.points[i].pin_layer, after.points[i].pin_layer);
  }
}
TEST(PinAccess, ForeignMetalAndCutsRemoveOnlyAffectedCandidates) {
  const auto tech = technology();
  const auto fp = frame();
  const std::vector<Shape> obstacles = {
      {"M2", {1050, 1036, 1100, 1054}},
      {"V1", {1018, 1072, 1036, 1090}}
  };
  const auto r = enumerate_pin_access(tech, fp, fp.components[0], "A", obstacles, Signal_metal_rules(tech, fp), 1000, staggered_access());
  ASSERT_EQ(r.points.size(), 4);
  for (const auto& p : r.points) {
    EXPECT_NE(p.y, 1045);
    EXPECT_NE(p.y, 1081);
  }
}
TEST(PinAccess, PinUnionDoesNotCreateFalseGapsOrFillRealHoles) {
  auto tech = technology();
  const auto fp = frame();
  tech.macros["cell"].pins["A"].shapes = {
      {"M1", {.018, .027, .036, .134}},
      {"M1", {.018, .134, .036, .243}}
  };
  auto r = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access());
  EXPECT_EQ(r.points.size(), 6);
  tech.macros["cell"].pins["A"].shapes = {
      {"M1", {.018, .027, .036, .110}},
      {"M1", {.018, .112, .036, .243}}
  };
  r = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access());
  EXPECT_EQ(r.points.size(), 5);
  EXPECT_TRUE(std::none_of(r.points.begin(), r.points.end(), [](const auto& p) { return p.y == 1117; }));
}
TEST(PinAccess, MirroringAndUnsupportedInputs) {
  auto tech = technology();
  auto fp = frame();
  tech.macros["cell"].pins["A"].shapes = {
      {"M1", {.018, .027, .036, .207}}
  };
  fp.components[0].place.orientation = Orientation::FS;
  auto r = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access());
  ASSERT_EQ(r.points.size(), 5);
  EXPECT_EQ(r.points.front().y, 1081);
  tech.cut_layers["V1"].unsupported.insert("qualified SPACING");
  r = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access());
  EXPECT_TRUE(r.points.empty());
  EXPECT_TRUE(r.rejected.contains("unsupported V1 cut rules"));
}
TEST(PinAccess, BudgetBoundsEnumeration) {
  const auto tech = technology();
  const auto fp = frame();
  const auto r = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 6, staggered_access());
  EXPECT_LE(r.examined, 6);
  const auto limited = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 5, staggered_access());
  EXPECT_TRUE(limited.exhausted);
  EXPECT_LE(limited.examined, 5);
}
TEST(PinAccess, WidePinUsesTrackCrossingsAndCenter) {
  auto tech = technology();
  auto fp = frame();
  tech.macros["cell"].pins["A"].shapes = {
      {"M1", {.018, .027, .090, .243}}
  };
  fp.tracks.push_back({"X", "M1", 1027, 2, 36});
  const auto r = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access());
  ASSERT_EQ(r.points.size(), 18);
  EXPECT_EQ(r.examined, 18);
  for (const auto& p : r.points) {
    EXPECT_TRUE(p.x == 1027 || p.x == 1054 || p.x == 1063);
  }
  fp.tracks.back().step = 0;
  const auto bad = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access());
  EXPECT_TRUE(bad.points.empty());
  EXPECT_TRUE(bad.rejected.contains("unsupported M1 tracks"));
}
TEST(PinAccess, IndexedAndFullScanChecksAgreeAndSameNetCutsStillBlock) {
  const auto tech = technology();
  const auto fp = frame();
  const Signal_metal_rules rules(tech, fp);
  const std::vector<Shape> obstacles = {
      {"M2", {1050, 1036, 1100, 1054}},
      {"V1", {1018, 1072, 1036, 1090}}
  };
  Routing_occupancy index(64);
  index.insert({obstacles[0], "foreign"});
  index.insert({obstacles[1], "self"});
  const auto flat = enumerate_pin_access(tech, fp, fp.components[0], "A", obstacles, rules, 1000, staggered_access());
  const auto indexed = enumerate_pin_access(tech, fp, fp.components[0], "A", index, rules, 1000, "self", staggered_access());
  ASSERT_EQ(indexed.points.size(), flat.points.size());
  EXPECT_EQ(indexed.rejected, flat.rejected);
  for (size_t i = 0; i < flat.points.size(); ++i) {
    EXPECT_EQ(indexed.points[i].x, flat.points[i].x);
    EXPECT_EQ(indexed.points[i].y, flat.points[i].y);
    EXPECT_EQ(indexed.points[i].escape, flat.points[i].escape);
  }
}
TEST(PinAccess, DefViaCannotShadowValidatedLefTemplate) {
  const auto tech = technology();
  auto fp = frame();
  fp.vias.push_back({
      "VIA12", {{"M1", {-100, -100, 100, 100}}, {"M2", {-100, -100, 100, 100}}, {"V1", {-50, -50, 50, 50}}},
       {}
  });
  const auto r = enumerate_pin_access(tech, fp, fp.components[0], "A", {}, Signal_metal_rules(tech, fp), 1000, staggered_access());
  EXPECT_TRUE(r.points.empty());
  EXPECT_EQ(r.rejected.at("DEF overrides LEF access via"), 1);
}
}  // namespace livehd::physical
