// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cut_rules.hpp"

#include "gtest/gtest.h"

using namespace livehd::physical;

namespace {
using Enclosures = std::vector<std::array<int64_t, 2>>;
constexpr int64_t dbu = 1000;
const char* const classes = "CUTCLASS VA WIDTH 0.02 ; CUTCLASS VB WIDTH 0.02 LENGTH 0.04 CUTS 2 ORIENT HORIZONTAL ;";
const std::array<int64_t, 2> square{20, 20}, bar{40, 20}, upright_bar{20, 40};
Layer metal(const char* direction) {
  Layer layer;
  layer.direction = direction;
  return layer;
}
Cut_layer cut_layer(const std::string& enclosure) {
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  cut.properties["LEF58_ENCLOSURE"] = {enclosure};
  return cut;
}
Enclosures enclosures(const Cut_layer& cut, const std::array<int64_t, 2>& size, bool above, const char* direction, std::array<int64_t, 2> extent,
                      const Cut_enclosure_query& query = {}) {
  return cut_enclosures(cut, dbu, size, above, metal(direction), extent, query);
}
}  // namespace

TEST(CutRules, CutClassReadsCutsAndOrient) {
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  const auto rules = compiled_cut_rules(cut, dbu);
  ASSERT_EQ(rules->classes.size(), 2);
  EXPECT_EQ(rules->classes[1].name, "VB");
  EXPECT_EQ(rules->classes[1].width, 20);
  EXPECT_EQ(rules->classes[1].length, 40);
  EXPECT_EQ(rules->classes[1].cuts, 2);
  EXPECT_EQ(rules->classes[1].orient, Cut_orient::horizontal);
  EXPECT_EQ(rules->class_of(square), 0);
  EXPECT_EQ(rules->class_of(bar), 1);
  EXPECT_EQ(rules->class_of(upright_bar), Cut_rule_set::illegal_orientation);
  EXPECT_EQ(rules->class_of({30, 30}), Cut_rule_set::no_class);
  // Without ORIENT a class holds the cut in either orientation.
  cut.properties["LEF58_CUTCLASS"] = {"CUTCLASS VB WIDTH 0.02 LENGTH 0.04 ;"};
  EXPECT_EQ(compiled_cut_rules(cut, dbu)->class_of(bar), 0);
  EXPECT_EQ(compiled_cut_rules(cut, dbu)->class_of(upright_bar), 0);
  // The class map keeps serving the spacing table.
  std::set<std::string> single;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  const auto map = cut_classes(cut, dbu, &single);
  EXPECT_EQ(map.at("VB"), (std::array<int64_t, 2>{20, 40}));
  EXPECT_EQ(single, (std::set<std::string>{"VA"}));
  for (const char* bad : {"CUTCLASS VA WIDTH 0.02 ORIENT DIAGONAL ;", "CUTCLASS VA WIDTH 0.02 ; CUTCLASS VA WIDTH 0.03 ;", "CUTCLASS VA WIDTH 0.02 CUTS 0 ;",
                          "CUTCLASS VA WIDTH 0.02 LENGTH ;", "CUTCLASS VA WIDTH 0.02"}) {
    cut.properties["LEF58_CUTCLASS"] = {bad};
    EXPECT_THROW(compiled_cut_rules(cut, dbu), std::invalid_argument) << bad;
    EXPECT_THROW(signal_cut_spacing(cut, dbu), std::invalid_argument) << bad;
  }
}

TEST(CutRules, ReadsACutLayerWithOrientedClasses) {
  // The property text of a cut layer as a technology LEF writes it: several statements and line breaks in one value.
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"]
      = {"\n    CUTCLASS Vx WIDTH 0.001 LENGTH 0.001 CUTS 1 ORIENT VERTICAL ;\n"
         "    CUTCLASS VxLRG WIDTH 0.002 LENGTH 0.004 CUTS 1 ORIENT HORIZONTAL ; "};
  cut.properties["LEF58_ENCLOSURE"] = {"\n    ENCLOSURE CUTCLASS Vx BELOW 0.001 0.0 ;\n    ENCLOSURE CUTCLASS VxLRG BELOW 0.002 0.0 ; "};
  cut.unsupported = {"PROPERTY LEF58_CUTCLASS", "PROPERTY LEF58_ENCLOSURE"};
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 0);
  const auto rules = compiled_cut_rules(cut, dbu);
  EXPECT_EQ(rules->class_of({1, 1}), 0);  // ORIENT says nothing about a square cut
  EXPECT_EQ(rules->class_of({4, 2}), 1);
  EXPECT_EQ(enclosures(cut,
                       {
                           1, 1
  },
                       false, "HORIZONTAL", {100, 10}),
            (Enclosures{{1, 0}}));
  EXPECT_EQ(enclosures(cut,
                       {
                           4, 2
  },
                       false, "HORIZONTAL", {100, 10}),
            (Enclosures{{2, 0}}));
  EXPECT_EQ(enclosures(cut,
                       {
                           1, 1
  },
                       true, "VERTICAL", {10, 100}),
            (Enclosures{{0, 0}}));
  EXPECT_TRUE(enclosures(cut, {2, 4}, false, "HORIZONTAL", {100, 10}).empty()) << "an upright cut of a HORIZONTAL class is illegal";
}

TEST(CutRules, WidthSelectsTheWidestGroupTheLandingReaches) {
  auto cut = cut_layer(
      "ENCLOSURE CUTCLASS VA 0.06 0.0 ; ENCLOSURE CUTCLASS VA 0.03 0.03 WIDTH 0.1 ;"
      "ENCLOSURE CUTCLASS VA 0.05 0.05 WIDTH 0.2 EXCEPTEXTRACUT 0.1 EXACTPRL 0.02 ;");
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 60
  }),
            (Enclosures{{60, 0}}));
  EXPECT_EQ(enclosures(cut, square, false, "VERTICAL",
                       {
                           60, 500
  }),
            (Enclosures{{0, 60}}));
  // minWidth is inclusive, and a wide landing no longer needs the minimum-width statement.
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 100
  }),
            (Enclosures{{30, 30}}));
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 199
  }),
            (Enclosures{{30, 30}}));
  // One cut never earns the extra-cut exception, with or without EXACTPRL.
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 250
  }),
            (Enclosures{{50, 50}}));
  // An array may earn it, and then the minimum-width statement is back in force: it meets both.
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 250
  },
                       {.policy = Cut_enclosure_policy::pdngen}),
            (Enclosures{{60, 50}}));
  // Statements of one width are alternatives.
  cut = cut_layer("ENCLOSURE CUTCLASS VA END 0.01 SIDE 0.0 WIDTH 0.1 ; ENCLOSURE CUTCLASS VA HORIZONTAL 0.004 VERTICAL 0.006 WIDTH 0.1 ;");
  EXPECT_EQ(enclosures(cut, square, true, "VERTICAL",
                       {
                           100, 500
  }),
            (Enclosures{{10, 0}, {4, 6}}));
  EXPECT_EQ(enclosures(cut, square, true, "VERTICAL",
                       {
                           99, 500
  }),
            (Enclosures{{0, 0}}));
  // INCLUDEABUTTED: a wide wire may abut a narrow landing, which this query cannot see.
  cut = cut_layer("ENCLOSURE CUTCLASS VA 0.02 0.0 ; ENCLOSURE CUTCLASS VA 0.03 0.03 WIDTH 0.1 INCLUDEABUTTED ;");
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 60
  }),
            (Enclosures{{30, 30}}));
}

TEST(CutRules, ExtraCutStatementsBindOnlyViasWithSeveralCuts) {
  const auto cut = cut_layer(
      "ENCLOSURE CUTCLASS VA 0.0 0.02 ; ENCLOSURE CUTCLASS VA 0.03 0.0 EXTRACUT EXTRAONLY PRL 0.02 ;"
      "ENCLOSURE CUTCLASS VA 0.0 0.0 EXTRACUT ; ENCLOSURE CUTCLASS VA 0.0 0.0 REDUNDANTCUT 0.1 ;");
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 60
  }),
            (Enclosures{{20, 0}}));
  // An array that may hold several cuts must also meet EXTRAONLY, and gets no relaxation it cannot prove.
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 60
  },
                       {.policy = Cut_enclosure_policy::pdngen}),
            (Enclosures{{30, 0}}));
}

TEST(CutRules, EndSideFollowsTheCutAndHollowKeepsTheOverhangs) {
  const auto cut = cut_layer("ENCLOSURE CUTCLASS VB BELOW END 0.01 SIDE 0.002 HOLLOW VERTICAL 0.005 ;");
  // The end edges of a bar are its short ones. HOLLOW only frees metal under the middle of a cut that bridges two
  // shapes; a landing under the whole cut keeps the overhangs.
  EXPECT_EQ(enclosures(cut, bar, false, "VERTICAL",
                       {
                           60, 500
  }),
            (Enclosures{{10, 2}}));
  EXPECT_EQ(enclosures(cut, bar, true, "HORIZONTAL",
                       {
                           500, 60
  }),
            (Enclosures{{0, 0}}));
  EXPECT_TRUE(enclosures(cut, upright_bar, false, "VERTICAL", {60, 500}).empty());
  EXPECT_EQ(compiled_cut_rules(cut, dbu)->enclosures.at(0).hollow, Cut_orient::vertical);
  EXPECT_EQ(compiled_cut_rules(cut, dbu)->enclosures.at(0).hollow_length, 5);
}

TEST(CutRules, ParallelBindsUnlessTheNeighbourOrTheExemptionIsProven) {
  const auto cut = cut_layer(
      "ENCLOSURE CUTCLASS VA ABOVE 0.02 0.0 ;"
      "ENCLOSURE CUTCLASS VA ABOVE 0.015 0.015 PARALLEL -0.08 -0.1 WITHIN 0.04 0.06 BELOWENCLOSURE 0.05 ALLSIDES 0.01 0.07 ;");
  const auto above = [&](const Cut_enclosure_query& query) { return enclosures(cut, square, true, "VERTICAL", {20, 500}, query); };
  // With a neighbour on one side the PARALLEL statement replaces the others; without one they apply. Unknown: both.
  EXPECT_EQ(above({
  }),
            (Enclosures{{15, 20}}));
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 20
  }),
            (Enclosures{{0, 0}}));
  // A neighbour must come nearer than the larger window.
  EXPECT_EQ(above({
                .neighbour_clearance = 59
  }),
            (Enclosures{{15, 20}}));
  EXPECT_EQ(above({
                .neighbour_clearance = 60
  }),
            (Enclosures{{0, 20}}));
  // Or the caller keeps the window empty itself.
  EXPECT_EQ(above({
                .no_neighbour = true
  }),
            (Enclosures{{0, 20}}));
  // BELOWENCLOSURE: the lower metal overhangs the cut by the limit on two opposite sides. The reference names the
  // sides in words that fit either axis, so the exemption is taken only when both axes reach the limit.
  EXPECT_EQ(above({
                .other_overhang = {{49, 60}}
  }),
            (Enclosures{{15, 20}}));
  EXPECT_EQ(above({
                .other_overhang = {{50, 0}}
  }),
            (Enclosures{{15, 20}}));
  EXPECT_EQ(above({
                .other_overhang = {{50, 50}}
  }),
            (Enclosures{{0, 20}}));
  // ALLSIDES: the smaller value on every side and the larger on two opposite ones.
  EXPECT_EQ(above({
                .other_overhang = {{10, 70}}
  }),
            (Enclosures{{0, 20}}));
  EXPECT_EQ(above({
                .other_overhang = {{9, 70}}
  }),
            (Enclosures{{15, 20}}));
  const auto& rule = compiled_cut_rules(cut, dbu)->enclosures.at(1);
  EXPECT_EQ(rule.par_length, -80);
  EXPECT_EQ(rule.par_length2, -100);
  EXPECT_EQ(rule.par_within2, 60);
}

TEST(CutRules, ParallelWindowIsTheWidestLookOfTheStatementsForTheCutAndTheSide) {
  const auto cut = cut_layer(
      "ENCLOSURE CUTCLASS VA ABOVE 0.02 0.0 ;"
      "ENCLOSURE CUTCLASS VA ABOVE 0.015 0.015 PARALLEL -0.08 -0.1 WITHIN 0.04 0.06 ;"
      "ENCLOSURE CUTCLASS VA ABOVE 0.03 0.03 PARALLEL 0.01 WITHIN 0.07 ;"
      "ENCLOSURE CUTCLASS VB BELOW 0.03 0.03 PARALLEL 0.02 WITHIN 0.09 ;");
  // The farthest a neighbour is looked for, and the shortest run beside the cut that makes it one.
  const auto above = cut_parallel_window(cut, dbu, square, true);
  ASSERT_TRUE(above.has_value());
  EXPECT_EQ(above->within, 70);
  EXPECT_EQ(above->length, -100);
  EXPECT_FALSE(cut_parallel_window(cut, dbu, square, false).has_value());
  const auto under_bar = cut_parallel_window(cut, dbu, bar, false);
  ASSERT_TRUE(under_bar.has_value());
  EXPECT_EQ(under_bar->within, 90);
  EXPECT_EQ(under_bar->length, 20);
  EXPECT_FALSE(cut_parallel_window(cut, dbu, bar, true).has_value());
  EXPECT_FALSE(cut_parallel_window(cut_layer("ENCLOSURE CUTCLASS VA ABOVE 0.02 0.0 ;"), dbu, square, true).has_value());
}

TEST(CutRules, EndOfLineQualifiers) {
  auto cut = cut_layer("ENCLOSURE CUTCLASS VA EOL 0.03 VERTICAL 0.012 0.001 ;");
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           100, 20
  }),
            (Enclosures{{12, 1}}));
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           20, 100
  }),
            (Enclosures{{0, 0}}))
      << "a wire along y ends in a horizontal edge";
  // EOLONLY: at an end-of-line edge only the EOL statements count, elsewhere only the others.
  cut = cut_layer("ENCLOSURE CUTCLASS VA 0.004 0.004 ; ENCLOSURE CUTCLASS VA EOL 0.03 EOLONLY 0.012 0.0 ;");
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           100, 20
  }),
            (Enclosures{{12, 4}}));
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           100, 40
  }),
            (Enclosures{{4, 4}}));
  // SHORTEDGEONEOL puts the first overhang past the short edges of a bar.
  cut = cut_layer("ENCLOSURE CUTCLASS VB EOL 0.03 SHORTEDGEONEOL 0.012 0.001 ;");
  EXPECT_EQ(enclosures(cut, bar, false, "VERTICAL",
                       {
                           20, 100
  }),
            (Enclosures{{12, 1}}));
  // A condition on the neighbourhood of the edge is not proven: the statement is no alternative.
  cut = cut_layer(
      "ENCLOSURE CUTCLASS VA 0.02 0.0 ; ENCLOSURE CUTCLASS VA EOL 0.03 0.0 0.0 SIDESPACING 0.04 EXTENSION 0.03 0.03 ;"
      "ENCLOSURE CUTCLASS VA EOL 0.03 MINLENGTH 0.1 0.0 0.0 ; ENCLOSURE CUTCLASS VA EOL 0.03 0.0 0.0 ENDSPACING 0.08 EXTENSION 0.06 ;");
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           100, 20
  }),
            (Enclosures{{20, 0}}));
}

TEST(CutRules, StatementsWithoutAModelFailOnlyWhereTheyApply) {
  auto cut = cut_layer(
      "ENCLOSURE CUTCLASS VA ABOVE 0.02 0.02 CONCAVECORNERS 1 ; ENCLOSURE CUTCLASS VA BELOW 0.01 0.0 ;"
      "ENCLOSURE CUTCLASS VB OFFCENTERLINE END 0.01 SIDE 0.0 WIDTH 0.06 ;");
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 20
  }),
            (Enclosures{{10, 0}}));
  EXPECT_THROW(enclosures(cut, square, true, "VERTICAL", {20, 500}), std::invalid_argument);
  EXPECT_THROW(enclosures(cut, bar, false, "HORIZONTAL", {500, 20}), std::invalid_argument);
  // Statements whose condition the reader keeps but that only add an alternative do not fail.
  cut = cut_layer(
      "ENCLOSURE CUTCLASS VA MINCORNER 0.02 0.0 ; ENCLOSURE CUTCLASS VA 0.0 0.0 JOGLENGTHONLY 0.1 INCLUDELSHAPE ;"
      "ENCLOSURE CUTCLASS VA 0.0 0.0 LENGTH 0.7 ;");
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           500, 20
  }),
            (Enclosures{{20, 0}}));
  EXPECT_EQ(enclosures(cut, square, false, "HORIZONTAL",
                       {
                           700, 20
  }),
            (Enclosures{{20, 0}, {0, 0}}));
  // A statement without CUTCLASS binds every cut.
  Cut_layer plain;
  plain.properties["LEF58_ENCLOSURE"] = {"ENCLOSURE 0.03 0.03 WIDTH 0.3 EXCEPTEXTRACUT 0.2 PRL ; ENCLOSURE ABOVE 0.01 0.0 ;"};
  EXPECT_EQ(enclosures(plain,
                       {
                           30, 30
  },
                       true, "VERTICAL", {300, 900}),
            (Enclosures{{30, 30}}));
  EXPECT_EQ(enclosures(plain,
                       {
                           30, 30
  },
                       true, "VERTICAL", {299, 900}),
            (Enclosures{{0, 10}}));
}

TEST(CutRules, UnsupportedEnclosureTextNamesTheStatement) {
  for (const char* bad : {"ENCLOSURE CUTCLASS VA 0.01 ;", "ENCLOSURE CUTCLASS VA 0.01 0.0 EXTRA ;", "ENCLOSURE CUTCLASS VA EOL 0.03 0.0 0.0 EOLONLY ;",
                          "ENCLOSURE CUTCLASS VA 0.01 0.0 PARALLEL 0.1 0.05 WITHIN 0.04 ;",
                          "ENCLOSURE CUTCLASS VA 0.01 0.0 PARALLEL 0.1 WITHIN 0.04 BELOWENCLOSURE 0.05 ;", "ENCLOSURE CUTCLASS VA BELOW 0.01 0.0 HOLLOW 0.02 ;",
                          "ENCLOSURE CUTCLASS VC 0.01 0.0 ;", "ENCLOSURE CUTCLASS VA 0.01 0.0 WIDTH 0.1 LENGTH 0.2 ;", "ENCLOSURE CUTCLASS VA 0.01 0.0"}) {
    const auto cut = cut_layer(bad);
    try {
      enclosures(cut, square, true, "VERTICAL", {20, 500});
      ADD_FAILURE() << bad;
    } catch (const std::invalid_argument& e) {
      // The message carries the class or the statement it stopped in.
      EXPECT_NE(std::string(e.what()).find(std::string(bad).find("VC") == std::string::npos ? "CUTCLASS VA" : "VC"), std::string::npos) << e.what();
    }
    // The classes of the layer stay usable: the cut spacing does not depend on the enclosure text.
    EXPECT_EQ(compiled_cut_rules(cut, dbu)->classes.size(), 2) << bad;
  }
}

TEST(CutRules, MaxSpacingMarksTheClassesThatMayNotStandAlone) {
  Cut_layer cut;
  cut.spacing = {.05};
  cut.properties["LEF58_CUTCLASS"] = {classes};
  cut.properties["LEF58_MAXSPACING"] = {"MAXSPACING 0.3 CUTCLASS VA ; MAXSPACING 0.25 CUTCLASS VA ;"};
  cut.unsupported = {"PROPERTY LEF58_CUTCLASS", "PROPERTY LEF58_MAXSPACING"};
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 50);
  auto rules = compiled_cut_rules(cut, dbu);
  EXPECT_EQ(rules->lonely_distance(rules->class_of(square)), 250);
  EXPECT_FALSE(rules->lonely_distance(rules->class_of(bar)));
  cut.properties["LEF58_MAXSPACING"] = {"MAXSPACING 0.3 ;"};
  rules = compiled_cut_rules(cut, dbu);
  EXPECT_EQ(rules->lonely_distance(rules->class_of(bar)), 300);
  EXPECT_EQ(rules->lonely_distance(Cut_rule_set::no_class), 300);
  cut.properties["LEF58_MAXSPACING"] = {"MAXSPACING 0.3 CUTCLASS VC ;"};
  EXPECT_THROW(signal_cut_spacing(cut, dbu), std::invalid_argument);
}

TEST(CutRules, SpacingTableGivesOneKeepoutForEveryHeaderForm) {
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  cut.unsupported = {"PROPERTY LEF58_CUTCLASS", "PROPERTY LEF58_SPACINGTABLE"};
  const auto keepout = [&](const std::string& table) {
    cut.properties["LEF58_SPACINGTABLE"] = {table};
    EXPECT_EQ(compiled_cut_rules(cut, dbu)->table_error, "") << table;
    EXPECT_EQ(cut_table_spacing(cut, dbu), signal_cut_spacing(cut, dbu)) << table;
    return signal_cut_spacing(cut, dbu);
  };
  // A parallel-run-length header, and no DEFAULT: the larger entry of a pair holds with and without the run.
  EXPECT_EQ(keepout("SPACINGTABLE PRL 0 MAXXY CUTCLASS VA VB VA 0.05 0.06 0.07 0.08 VB 0.07 0.08 0.09 0.10 ;"), 100);
  EXPECT_EQ(keepout("SPACINGTABLE DEFAULT 0.11 PRL 0.01 HORIZONTAL CUTCLASS VA VB VA 0.05 - - 0.08 VB - 0.08 0.09 0.10 ;"), 110);
  // A negative PRL also binds cuts that pass within 30 nm of each other. Edge to edge the larger entry covers it;
  // MAXXY wants the 40 nm along one axis, which takes the diagonal of 30 and 40 corner to corner.
  EXPECT_EQ(keepout("SPACINGTABLE PRL -0.03 CUTCLASS VA VA 0.03 0.04 ;"), 40);
  EXPECT_EQ(keepout("SPACINGTABLE PRL -0.03 MAXXY CUTCLASS VA VA 0.03 0.04 ;"), 50);
  // The PRL of a class pair counts like the general one; the reach never exceeds the spacing itself.
  EXPECT_EQ(keepout("SPACINGTABLE PRL USEDEFAULT MAXXY VA TO VB -0.06 VERTICAL ALL TO ALL 0 CUTCLASS VA VA 0.03 0.04 ;"), 57);
  // Qualifiers that narrow where a distance applies leave the edge-to-edge keepout at the largest distance named.
  EXPECT_EQ(keepout("SPACINGTABLE DEFAULT 0.03 SAMEMASK SAMENET CENTERTOCENTER VA TO VA CENTERANDEDGE NOPRL VA TO VB VB TO VB"
                    " PRLSPACING 0.12 PRL -0.01 CUTCLASS VA VA - - ;"),
            120);
  EXPECT_EQ(keepout("SPACINGTABLE PRLTWOSIDES -0.01 0.01 -0.02 0.02 WITHIN 0.05 VA TO VB 0.13 0 0 0 0 VB TO VB 0.09"
                    " CUTCLASS VA VA 0.03 0.04 ;"),
            130);
  EXPECT_EQ(keepout("SPACINGTABLE EXACTALIGNEDSPACING HORIZONTAL VA 0.07 ALL 0.06 EXACTALIGNEDSPACING VERTICAL VB 0.05"
                    " NONOPPOSITEENCLOSURESPACING VA 0.08 OPPOSITEENCLOSURERESIZESPACING VA 0.05 0.03 0.09 EDGEALIGNED HORIZONTAL"
                    " PRL 0 CUTCLASS VA VA 0.03 0.04 ;"),
            90);
  // An extension moves the measured edge of either cut out.
  EXPECT_EQ(keepout("SPACINGTABLE ENDEXTENSION 0.005 TO VB 0.01 SIDEEXTENSION TO VA 0.002 CUTCLASS VA VA 0.03 0.04 ;"), 60);
  // Side and end edges of a rectangular class are columns of their own (the example of the reference).
  EXPECT_EQ(keepout("SPACINGTABLE DEFAULT 0.15 CENTERTOCENTER VA TO VA CUTCLASS VA VB SIDE VB END"
                    " VA 0.20 0.20 - - 0.30 - VB SIDE - - - - - 0.40 VB END - 0.30 - 0.40 - 0.40 ;"),
            400);
  EXPECT_EQ(keepout("SPACINGTABLE ORTHOGONAL WITHIN 0.01 SPACING 0.1 WITHIN 0.02 SPACING 0.08 ;"), 100);
  // Several statements in one value, and several values.
  EXPECT_EQ(keepout("SPACINGTABLE PRL 0 CUTCLASS VA VA 0.03 0.04 ;\n SPACINGTABLE DEFAULT 0.06 SAMENET CUTCLASS VB VB - - ;"), 60);
  cut.properties["LEF58_SPACINGTABLE"] = {"SPACINGTABLE PRL 0 CUTCLASS VA VA 0.03 0.04 ;", "SPACINGTABLE DEFAULT 0.07 CUTCLASS VB VB - - ;"};
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 70);
  // The other spacing of the layer still counts.
  cut.spacing = {.08};
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 80);
  // ALL names the cuts of a layer without classes.
  Cut_layer plain;
  plain.properties["LEF58_SPACINGTABLE"] = {"SPACINGTABLE DEFAULT 0.02 PRL 0 MAXXY CUTCLASS ALL ALL 0.03 0.05 ;"};
  plain.unsupported = {"PROPERTY LEF58_SPACINGTABLE"};
  EXPECT_EQ(signal_cut_spacing(plain, dbu), 50);
}

TEST(CutRules, SpacingTableItCannotBoundNamesTheStatement) {
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  cut.properties["LEF58_ENCLOSURE"] = {"ENCLOSURE CUTCLASS VA 0.01 0.0 ;"};
  cut.unsupported = {"PROPERTY LEF58_CUTCLASS", "PROPERTY LEF58_ENCLOSURE", "PROPERTY LEF58_SPACINGTABLE"};
  const std::pair<const char*, const char*> bad[] = {
      {                       "SPACINGTABLE PRL 0 MAXXY CUTCLASS VA VA - 0.04 ;",                 "needs DEFAULT"},
      {"SPACINGTABLE DEFAULT 0.03 SAMENET LAYER V1 NOSTACK CUTCLASS VA VA - - ;",        "between two cut layers"},
      {           "SPACINGTABLE CENTERSPACING LAYER V1 CUTCLASS VA VA 0.1 0.1 ;",        "between two cut layers"},
      {       "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VC VA - - - - VC - - - - ;",     "unknown cut class at 'VC'"},
      { "SPACINGTABLE DEFAULT 0.03 CENTERTOCENTER VA TO VC CUTCLASS VA VA - - ;",     "unknown cut class at 'VC'"},
      {       "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VB VB - - - - VA - - - - ;",              "rows must repeat"},
      {                  "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VB VA - - - - ;",              "rows must repeat"},
      {                           "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VA - ;",             "expected a number"},
      {                       "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VA - - - ;",                    "expected ;"},
      {                           "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VA - -",                    "expected ;"},
      {                     "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VA -0.01 - ;",             "expected a number"},
      {                            "SPACINGTABLE PRL CUTCLASS VA VA 0.03 0.04 ;",             "expected a number"},
      {              "SPACINGTABLE DEFAULT 0.03 WITHIN 0.1 CUTCLASS VA VA - - ;", "expected CUTCLASS at 'WITHIN'"},
      {                         "SPACINGTABLE DEFAULT 0.03 CUTCLASS 0.03 0.04 ;",             "unknown cut class"},
      {                                  "SPACINGTABLE ORTHOGONAL WITHIN 0.01 ;",              "expected SPACING"},
      {           "SPACINGTABLE PRL 0 CUTCLASS VA VA 0.03 0.04 ; DEFAULT 0.03 ;",         "expected SPACINGTABLE"},
      {                                                                       "",         "expected SPACINGTABLE"},
  };
  for (const auto& [text, why] : bad) {
    cut.properties["LEF58_SPACINGTABLE"] = {text};
    for (const bool whole : {false, true}) {
      try {
        whole ? signal_cut_spacing(cut, dbu) : cut_table_spacing(cut, dbu).value();
        ADD_FAILURE() << text;
      } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find("LEF58_SPACINGTABLE"), std::string::npos) << e.what();
        EXPECT_NE(std::string(e.what()).find(why), std::string::npos) << e.what();
      }
    }
    // The classes and the enclosures of the layer do not depend on the table.
    EXPECT_EQ(compiled_cut_rules(cut, dbu)->classes.size(), 2) << text;
    EXPECT_EQ(enclosures(cut, square, true, "VERTICAL",
                         {
                             20, 500
    }),
              (Enclosures{{0, 10}}))
        << text;
  }
}
