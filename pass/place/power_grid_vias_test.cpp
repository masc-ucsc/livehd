// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "power_grid_vias.hpp"

#include "gtest/gtest.h"
#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/routing_rules.hpp"

namespace livehd::placement {
namespace {
namespace ph = physical;
ph::Technology technology() {
  ph::Technology t;
  for (int i = 1; i <= 6; ++i) {
    t.layers["M" + std::to_string(i)].direction = (i == 1 || i == 3 || i == 5) ? "VERTICAL" : "HORIZONTAL";
  }
  t.cut_layers["V1"].spacing = {.018};
  t.cut_layers["V2"].spacing = {.018};
  t.via_rules["M2_M1"] = {
      true,
      true,
      {{"M1", "", std::array{0., 0.}}, {"M2", "", std::array{.002, 0.}}, {"V1", "", {}, {}, std::array{.036, .036}, ph::Rect{-.009, -.009, .009, .009}}}
  };
  t.via_rules["M6_M5widePWR1p152"] = {
      true,
      false,
      {{"M5", "", std::array{0., 0.}},
        {"M6", "", std::array{0., 0.}, std::array{.288, .288}},
        {"V5", "", {}, {}, std::array{.096, .382}, ph::Rect{-.012, -.144, .012, .144}}}
  };
  t.vias["VIA23"].shapes = {
      {"M2", {-.014, -.009, .014, .009}},
      {"M3", {-.009, -.014, .009, .014}},
      {"V2", {-.009, -.009, .009, .009}}
  };
  t.vias["VIA34"].shapes = {
      {"M3", {-.009, -.017, .009, .017}},
      {"M4", {-.020, -.012, .020, .012}},
      {"V3", {-.009, -.012, .009, .012}}
  };
  t.vias["VIA45"].shapes = {
      {"M4", {-.023, -.012, .023, .012}},
      {"M5", {-.012, -.023, .012, .023}},
      {"V4", {-.012, -.012, .012, .012}}
  };
  for (const auto& [layer, width, height] : std::vector<std::tuple<std::string, std::string, std::string>>{
           {"V3", ".018", ".024"},
           {"V4", ".024", ".024"},
           {"V5", ".024", ".288"}
  }) {
    auto& c = t.cut_layers[layer];
    c.properties["LEF58_CUTCLASS"] = {"CUTCLASS cut WIDTH " + width + " LENGTH " + height + " ;"};
    c.properties["LEF58_SPACINGTABLE"] = {"SPACINGTABLE DEFAULT .034 CUTCLASS cut cut - - ;"};
    c.unsupported = {"PROPERTY LEF58_CUTCLASS", "PROPERTY LEF58_SPACINGTABLE"};
  }
  t.cut_layers["V3"].properties["LEF58_ENCLOSURE"] = {"ENCLOSURE CUTCLASS cut BELOW EOL 0.0 .005 0 ; ENCLOSURE CUTCLASS cut ABOVE EOL .02425 .011 0 ;"};
  return t;
}
std::vector<ph::Shape> geometry(const ph::Technology& tech, const Pg_via_array& array) {
  ph::Floorplan fp;
  fp.vias.push_back(array.via);
  return ph::via_geometry(tech, fp, {array.via.name});
}
}  // namespace
TEST(PowerGridVias, GeneratedRailArrayAndWideStripeViaUseLefRules) {
  const auto t = technology();
  auto a = make_pg_via(t, 1000,
                       {
                           "M1", "M2", {12852, 18},
                             {12852, 18}
  });
  EXPECT_EQ(a.rows, 1);
  EXPECT_EQ(a.columns, 357);
  ASSERT_TRUE(a.via.generated);
  EXPECT_EQ(a.via.generated->enclosure, (std::array<int64_t, 4>{0, 0, 2, 0}));
  EXPECT_EQ(geometry(t, a).size(), 359);
  a = make_pg_via(t, 1000,
                  {
                      "M5", "M6", {  120, 12960},
                        {12852,   288}
  });
  EXPECT_EQ(a.rows, 1);
  EXPECT_EQ(a.columns, 2);
  ASSERT_TRUE(a.via.generated);
  EXPECT_EQ(a.via.generated->cut_spacing, (std::array<int64_t, 2>{34, 34}));
  EXPECT_EQ(a.via.generated->enclosure, (std::array<int64_t, 4>{19, 0, 0, 0}));
}
TEST(PowerGridVias, PowerWidthMapRestrictsBothTheViaAndItsCutPattern) {
  auto t = technology();
  t.vias["PG23"] = t.vias.at("VIA23");
  t.width_via_rules["V2"].push_back({
      {.018, .018},
      { .03,  .05},
      "PG23", true, false
  });
  auto a = make_pg_via(t, 1000,
                       {
                           "M2", "M3", {12852, 18},
                             {  120, 34},
                             false, true
  });
  EXPECT_TRUE(a.via.name.starts_with("LHD_PG_PG23_"));
  EXPECT_EQ(a.rows * a.columns, 1);
  t.vias.erase("PG23");
  EXPECT_THROW(make_pg_via(t, 1000,
                           {
                               "M2", "M3", {12852, 18},
                                 {  120, 34},
                                 false, true
  }),
               Pg_via_no_fit);
}
TEST(PowerGridVias, FixedStackArraysRespectApplicableAsap7Enclosures) {
  const auto t = technology();
  auto a = make_pg_via(t, 1000,
                       {
                           "M2", "M3", {12852, 18},
                             {  120, 34},
                             false, true
  });
  EXPECT_FALSE(a.via.generated);
  EXPECT_EQ(a.rows, 1);
  EXPECT_EQ(a.columns, 3);
  auto shapes = geometry(t, a);
  EXPECT_EQ(shapes[0], (ph::Shape{
                           "M2", {-50, -9, 50, 9}
  }));
  EXPECT_EQ(shapes[1], (ph::Shape{
                           "M3", {-45, -14, 45, 14}
  }));
  a = make_pg_via(t, 1000,
                  {
                      "M3", "M4", {120, 34},
                        {120, 24},
                        true, true
  });
  EXPECT_EQ(a.columns, 2);
  shapes = geometry(t, a);
  // PDNGEN conservatively applies EOL enclosure even at threshold zero.
  // Preserve its PG geometry without changing signal-rule applicability.
  EXPECT_EQ(shapes[0], (ph::Shape{
                           "M3", {-40, -17, 40, 17}
  }));
  EXPECT_EQ(shapes[1], (ph::Shape{
                           "M4", {-46, -12, 46, 12}
  }));
  a = make_pg_via(t, 1000,
                  {
                      "M4", "M5", {120,    24},
                        {120, 12960},
                        true, false
  });
  EXPECT_EQ(a.columns, 2);
  shapes = geometry(t, a);
  EXPECT_EQ(shapes[0], (ph::Shape{
                           "M4", {-52, -12, 52, 12}
  }));
  EXPECT_EQ(shapes[1], (ph::Shape{
                           "M5", {-60, -23, 60, 23}
  }));
}
TEST(PowerGridVias, PdnEnclosurePolicyDoesNotChangeSignalRules) {
  const auto t = technology();
  const auto& cut = t.cut_layers.at("V3");
  const auto classes = ph::cut_classes(cut, 1000);
  EXPECT_EQ(ph::cut_enclosures(cut, 1000, classes,
                               {
                                   18, 24
  },
                               false, t.layers.at("M3"), {120, 34}),
            (std::vector<std::array<int64_t, 2>>{{0, 0}}));
  EXPECT_EQ(ph::cut_enclosures(cut, 1000, classes,
                               {
                                   18, 24
  },
                               false, t.layers.at("M3"), {120, 34}, ph::Cut_enclosure_policy::pdngen),
            (std::vector<std::array<int64_t, 2>>{{5, 0}}));
}
TEST(PowerGridVias, ClassicEnclosureUsesTheLandingDirectionAndCutSide) {
  const auto t = technology();
  ph::Cut_layer cut;
  cut.enclosure = {
      {{.055, .085}, {.065, .065}}
  };
  EXPECT_EQ(ph::cut_enclosures(cut, 1000,
                               {
  },
                               {150, 150}, false, t.layers.at("M2"), {480, 480}),
            (std::vector<std::array<int64_t, 2>>{{85, 55}}));
  EXPECT_EQ(ph::cut_enclosures(cut, 1000,
                               {
  },
                               {150, 150}, false, t.layers.at("M3"), {480, 480}),
            (std::vector<std::array<int64_t, 2>>{{55, 85}}));
  EXPECT_EQ(ph::cut_enclosures(cut, 1000,
                               {
  },
                               {150, 150}, true, t.layers.at("M3"), {480, 480}),
            (std::vector<std::array<int64_t, 2>>{{65, 65}}));
}
TEST(PowerGridVias, LengthQualifiedEnclosureBindsAShortLandingThatHasNoOtherRule) {
  const auto t = technology();
  ph::Cut_layer cut;
  cut.qualified_enclosures.push_back({"", .05, 0, {}, .7, {}});
  using Enclosures = std::vector<std::array<int64_t, 2>>;
  const std::map<std::string, std::array<int64_t, 2>> classes;
  const std::array<int64_t, 2> size{150, 150};
  const auto landing = [&](int64_t length) { return ph::cut_enclosures(cut, 1000, classes, size, false, t.layers.at("M2"), {length, 480}); };
  // LENGTH is an alternative for a landing at least that long through the cut. Without any other rule a
  // shorter landing may not fall to zero enclosure.
  EXPECT_EQ(landing(800), (Enclosures{
                              {50, 0}
  }));
  EXPECT_EQ(landing(480), (Enclosures{
                              {50, 0}
  }));
  cut.enclosure[0] = {.02, .02};
  EXPECT_EQ(landing(480), (Enclosures{
                              {20, 20}
  }));
  EXPECT_EQ(landing(800), (Enclosures{
                              {50, 20}
  }));
}
TEST(PowerGridVias, EolEnclosureKeepsTheOverhangTowardTheEndsOfANarrowWire) {
  const auto t = technology();
  ph::Cut_layer cut;
  cut.spacing = {.26};
  cut.enclosure[0] = {0, .06};
  cut.enclosure[1] = {.12, .25};
  cut.properties["LEF58_EOLENCLOSURE"] = {"\n\tEOLENCLOSURE 0.34 0.06 ;", "EOLENCLOSURE 2.5 ABOVE 0.250 ;"};
  cut.unsupported = {"PROPERTY LEF58_EOLENCLOSURE"};
  using Enclosures = std::vector<std::array<int64_t, 2>>;
  const std::map<std::string, std::array<int64_t, 2>> classes;
  const std::array<int64_t, 2> size{260, 260};
  const auto one = [](int64_t x, int64_t y) { return Enclosures(1, std::array<int64_t, 2>{x, y}); };
  const auto below = [&](int64_t x, int64_t y) { return ph::cut_enclosures(cut, 1000, classes, size, false, t.layers.at("M2"), {x, y}); };
  const auto above = [&](int64_t x, int64_t y) { return ph::cut_enclosures(cut, 1000, classes, size, true, t.layers.at("M3"), {x, y}); };
  // M2 runs horizontally: the classic rule alone puts the 60 nm on the x sides.
  EXPECT_EQ(below(600, 400), one(60, 0));
  EXPECT_EQ(below(400, 600), one(60, 0));   // 400 nm wide: not an end-of-line edge
  EXPECT_EQ(below(300, 600), one(60, 60));  // a narrow wrong-way piece ends in y
  EXPECT_EQ(below(300, 300), one(60, 60));
  // The ABOVE rule binds the upper metal only, here up to 2.5 um wide.
  EXPECT_EQ(above(1000, 3000), one(120, 250));
  EXPECT_EQ(above(3000, 1000), one(250, 250));
  EXPECT_EQ(above(3000, 2500), one(120, 250));
  EXPECT_EQ(ph::signal_cut_spacing(cut, 1000), 260);
  cut.properties["LEF58_EOLENCLOSURE"] = {"EOLENCLOSURE 0.34 CUTCLASS VA 0.06 ;"};
  EXPECT_THROW(below(300, 600), std::invalid_argument);
}
TEST(PowerGridVias, MinimumCutRefusesACrossingWithTooFewCuts) {
  auto t = technology();
  const Pg_via_request crossing{
      "M2", "M3", {12852, 18},
        {  120, 34},
        false, true
  };
  const auto cuts = [&] {
    const auto a = make_pg_via(t, 1000, crossing);
    return a.rows * a.columns;
  };
  const auto plain = cuts();
  auto& rules = t.layers.at("M3").rules.minimum_cut;
  rules.push_back({int(plain), .02, "FROMBELOW"});  // the 34 nm strap is wider than 20 nm
  EXPECT_EQ(cuts(), plain);
  rules.front().cuts = int(plain) + 1;
  EXPECT_THROW(cuts(), Pg_via_no_fit);
  rules.front().connection = "FROMABOVE";  // not this via: it reaches M3 from below
  EXPECT_EQ(cuts(), plain);
  rules.front() = {int(plain) + 1, .034, ""};  // not wider than the rule width
  EXPECT_EQ(cuts(), plain);
}
TEST(PowerGridVias, CutLengthChecksTheStrapOfTheMatchingClassAndSide) {
  auto t = technology();
  auto& metal = t.layers.at("M5").rules;
  ASSERT_TRUE(ph::compile_lef58_metal_property(metal, "LEF58_MINLENGTHWITHCUT",
                                               "MINLENGTHWITHCUT 10 CUTCLASSLIST cut FROMBELOW ; MINLENGTHWITHCUT 11 CUTCLASSLIST cut FROMABOVE ;"));
  Pg_via_request crossing{
      "M4", "M5", {58320,    96},
        {  120, 10000},
        false, false, true, false
  };
  EXPECT_NO_THROW(make_pg_via(t, 1000, crossing));
  crossing.upper_size[1] -= 1;
  EXPECT_THROW(make_pg_via(t, 1000, crossing), Pg_via_no_fit);
}
TEST(PowerGridVias, Lef58MinimumCutCountsOnlyCloseCutsOfTheCandidateClass) {
  auto t = technology();
  auto& metal = t.layers.at("M5").rules;
  ASSERT_TRUE(ph::compile_lef58_metal_property(metal, "LEF58_MINIMUMCUT", "MINIMUMCUT CUTCLASS dot 3 CUTCLASS cut 2 WIDTH .08 WITHIN .035 FROMBELOW ;"));
  const Pg_via_request crossing{
      "M4", "M5", {58320,    96},
        {  120, 10000},
        false, false, true, false
  };
  const auto array = make_pg_via(t, 1000, crossing);
  EXPECT_EQ(array.columns, 2);
  EXPECT_EQ(array.rows, 1);
  // Adjacent cuts are .034 apart edge to edge. WITHIN is strict.
  metal.minimum_cut.back().within = .034;
  EXPECT_THROW(make_pg_via(t, 1000, crossing), Pg_via_no_fit);
}
TEST(PowerGridVias, FixedMacroContactKeepsMinimumEnclosureAndFitsCrossing) {
  const auto t = technology();
  auto a = make_pg_via(t, 1000,
                       {
                           "M4", "M5", {58320,    96},
                             {  120, 10000},
                             false, false, true, false
  });
  EXPECT_EQ(a.columns, 2);
  EXPECT_EQ(a.rows, 1);
  const auto shapes = geometry(t, a);
  EXPECT_EQ(shapes[0], (ph::Shape{
                           "M4", {-52, -12, 52, 12}
  }));
  EXPECT_EQ(shapes[1], (ph::Shape{
                           "M5", {-60, -23, 60, 23}
  }));
  // A narrow contact at the edge of a pin must not inherit the full pin extent.
  EXPECT_THROW(make_pg_via(t, 1000,
                           {
                               "M4", "M5", { 40,    96},
                                 {120, 10000},
                                 false, false, true, false
  }),
               std::invalid_argument);
}
TEST(PowerGridVias, InterLayerCutSpacingForTheCutsOfOneNetIsRefused) {
  auto t = technology();
  const auto via = [&] {
    return make_pg_via(t, 1000,
                       {
                           "M4", "M5", {120,    24},
                             {120, 12960},
                             true, false
    });
  };
  EXPECT_NO_THROW(via());
  // Against the cuts of other nets on the layer below: nothing the array of one supply has to keep.
  auto& tables = t.cut_layers["V4"].properties["LEF58_SPACINGTABLE"];
  tables.push_back("SPACINGTABLE LAYER V3 CUTCLASS cut cut 0.04 0.05 ;");
  EXPECT_NO_THROW(via());
  // The arrays of a supply are not placed by the cuts under them: a rule for the cuts of one net has no model.
  tables.back() = "SPACINGTABLE SAMENET LAYER V3 NOSTACK CUTCLASS cut cut 0.04 0.05 ;";
  EXPECT_THROW(via(), std::invalid_argument);
  tables.pop_back();
  EXPECT_NO_THROW(via());
  t.cut_layers["V4"].qualified_spacing.push_back(ph::Cut_spacing{.distance = .04, .other_layer = "V3"});
  EXPECT_THROW(via(), std::invalid_argument);
}
TEST(PowerGridVias, RejectsUnsupportedTableAndUnbuildableRequests) {
  auto t = technology();
  EXPECT_THROW(make_pg_via(t, 1000,
                           {
                               "M1", "M2", {1, 1},
                                 {1, 1}
  }),
               std::invalid_argument);
  EXPECT_THROW(make_pg_via(t, 1000,
                           {
                               "M1", "M6", {100, 100},
                                 {100, 100}
  }),
               std::invalid_argument);
  t.cut_layers["V4"].properties["LEF58_SPACINGTABLE"] = {"SPACINGTABLE DEFAULT .034 CUTCLASS cut cut .04 - ;"};
  const auto array = make_pg_via(t, 1000,
                                 {
                                     "M4", "M5", {120,    24},
                                       {120, 12960},
                                       true, false
  });
  const auto shapes = geometry(t, array);
  std::vector<ph::Rect> cuts;
  for (const auto& shape : shapes) {
    if (shape.layer == "V4") {
      cuts.push_back(shape.rect);
    }
  }
  ASSERT_EQ(cuts.size(), 2u);
  EXPECT_EQ(cuts[1].xl - cuts[0].xh, 40);
  t.cut_layers["V4"].properties["LEF58_SPACINGTABLE"] = {"SPACINGTABLE DEFAULT .034 CUTCLASS cut cut .04 ;"};
  EXPECT_THROW(make_pg_via(t, 1000,
                           {
                               "M4", "M5", {120,    24},
                                 {120, 12960},
                                 true, false
  }),
               std::invalid_argument);
}
}  // namespace livehd::placement
