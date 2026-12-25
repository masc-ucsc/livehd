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
  // With EOLONLY such a statement can be the one that counts, so the cut meets it and the others too.
  cut = cut_layer("ENCLOSURE CUTCLASS VA 0.004 0.004 ; ENCLOSURE CUTCLASS VA EOL 0.03 MINLENGTH 0.1 EOLONLY 0.012 0.0 ;");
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
}

// LEF58_EOLENCLOSURE asks for metal toward the end of a narrow wire, on top of the ordinary enclosures.
TEST(CutRules, EolEnclosureBindsTheClassTheDirectionAndTheEdgeItNames) {
  const auto with = [](const char* text) {
    auto cut = cut_layer("ENCLOSURE CUTCLASS VA 0.002 0.001 ; ENCLOSURE CUTCLASS VB END 0.002 SIDE 0.001 ;");
    cut.properties["LEF58_EOLENCLOSURE"] = {text};
    return cut;
  };
  const auto along_x
      = [&](const char* text, const std::array<int64_t, 2>& size = square) { return enclosures(with(text), size, true, "HORIZONTAL", {100, 24}); };
  const auto along_y = [&](const char* text, const std::array<int64_t, 2>& size = square) { return enclosures(with(text), size, true, "VERTICAL", {24, 100}); };
  EXPECT_EQ(along_x("EOLENCLOSURE 0.03 CUTCLASS VA ABOVE 0.012 ;"), (Enclosures{
                                                                        {12, 1}
  }));
  EXPECT_EQ(along_y("EOLENCLOSURE 0.03 CUTCLASS VA ABOVE 0.012 ;"), (Enclosures{
                                                                        {1, 12}
  }));
  for (const char* other :
       {"EOLENCLOSURE 0.03 CUTCLASS VB ABOVE 0.012 ;", "EOLENCLOSURE 0.03 CUTCLASS VA BELOW 0.012 ;", "EOLENCLOSURE 0.024 CUTCLASS VA 0.012 ;",
        "EOLENCLOSURE 0.03 MINEOLWIDTH 0.025 CUTCLASS VA 0.012 ;", "EOLENCLOSURE 0.03 HORIZONTAL CUTCLASS VA 0.012 ;"}) {
    EXPECT_EQ(along_x(other), (Enclosures{
                                  {2, 1}
    }))
        << other;
  }
  // A wire along x ends in a vertical edge, one along y in a horizontal edge.
  EXPECT_EQ(along_x("EOLENCLOSURE 0.03 VERTICAL CUTCLASS VA 0.012 ;"), (Enclosures{
                                                                           {12, 1}
  }));
  EXPECT_EQ(along_y("EOLENCLOSURE 0.03 HORIZONTAL CUTCLASS VA 0.012 ;"), (Enclosures{
                                                                             {1, 12}
  }));
  // Conditions on metal that a landing does not show are taken as met, and the exact overhang is not used.
  for (const char* conditional :
       {"EOLENCLOSURE 0.03 MINEOLWIDTH 0.024 EQUALRECTWIDTH CUTCLASS VA 0.012 ;", "EOLENCLOSURE 0.03 CUTCLASS VA 0.012 0.000 ;",
        "EOLENCLOSURE 0.03 CUTCLASS VA 0.012 PARALLELEDGE 0.05 EXTENSION 0.01 0.02 MINLENGTH 0.03 ;",
        "EOLENCLOSURE 0.03 CUTCLASS VA 0.012 PARALLELEDGE 0.05 EXTENSION 0.01 0.02 ;", "EOLENCLOSURE 0.03 CUTCLASS VA 0.012 MINLENGTH 0.03 ;"}) {
    EXPECT_EQ(along_x(conditional), (Enclosures{
                                        {12, 1}
    }))
        << conditional;
  }
  EXPECT_EQ(along_x("EOLENCLOSURE 0.03 CUTCLASS VA 0.012 ALLSIDES ;"), (Enclosures{
                                                                           {12, 12}
  }));
  // The long edges of the bar lie along x, so its short edges face the ends of a wire along x.
  EXPECT_EQ(along_x("EOLENCLOSURE 0.03 CUTCLASS VB SHORTEDGEONLY 0.012 ;", bar), (Enclosures{
                                                                                     {12, 1}
  }));
  EXPECT_EQ(along_x("EOLENCLOSURE 0.03 CUTCLASS VB LONGEDGEONLY 0.012 ;", bar), (Enclosures{
                                                                                    {2, 1}
  }));
  EXPECT_EQ(along_y("EOLENCLOSURE 0.03 CUTCLASS VB LONGEDGEONLY 0.012 ;", bar), (Enclosures{
                                                                                    {2, 12}
  }));
  EXPECT_EQ(along_y("EOLENCLOSURE 0.03 CUTCLASS VB LONGEDGEONLY 0.012 PARALLELEDGE 0.05 EXTENSION 0.01 0.02 MINLENGTH 0.03 ;", bar), (Enclosures{
                                                                                                                                         {2, 12}
  }));
  // A square landing ends both ways.
  EXPECT_EQ(enclosures(with("EOLENCLOSURE 0.03 CUTCLASS VA 0.012 ;"), square, true, "HORIZONTAL",
                       {
                           24, 24
  }),
            (Enclosures{{12, 12}}));
  for (const char* bad : {"EOLENCLOSURE ;", "EOLENCLOSURE 0.03 ;", "EOLENCLOSURE 0.03 CUTCLASS VC 0.012 ;", "EOLENCLOSURE 0.03 0.012 SOMEDAY ;",
                          "EOLENCLOSURE 0.03 0.012 PARALLELEDGE 0.05 ;", "EOLENCLOSURE 0.03 LONGEDGEONLY 0.012 ALLSIDES ;", "EOLENCLOSURE 0.03 0.012"}) {
    EXPECT_THROW(along_x(bad), std::invalid_argument) << bad;
  }
}

// CONCAVECORNERS counts the inner corners of the metal in a window around the cut.
TEST(CutRules, ConcaveCornersAreCountedOnTheShapeOfTheLanding) {
  const auto cut = cut_layer("ENCLOSURE CUTCLASS VA ABOVE 0.02 0.02 CONCAVECORNERS 1 ;");
  EXPECT_EQ(enclosures(cut, square, true, "VERTICAL",
                       {
                           20, 500
  }),
            (Enclosures{{0, 0}}));
  // The window reaches 30 from the centre of the cut.
  const auto fit = [&](std::vector<Rect> metal, bool above = true) { return concave_corners_fit(cut, dbu, above, {-10, -10, 10, 10}, metal); };
  EXPECT_TRUE(fit({
      {-10, -200, 10, 200}
  }));
  EXPECT_TRUE(fit({
      {-10, -200, 10,   0},
      {-10,    0, 10, 200}
  }));  // abutting pieces have no corner
  EXPECT_TRUE(fit({
      {-10, -200,  10, 10},
      {-10,  -10, 200, 10}
  }));  // an L has one
  EXPECT_FALSE(fit({
      { -10, -200,  10, 10},
      {-200,  -10, 200, 10}
  }));  // a T has two
  EXPECT_TRUE(fit(
      {
          { -10, -200,  10, 10},
          {-200,  -10, 200, 10}
  },
      false));
  const Rect wide{-12, -28, 12, 28}, wire{-10, -200, 10, 200};
  EXPECT_FALSE(fit({wide, wire}));  // four corners at (+-10, +-28)
  EXPECT_TRUE(fit({
      {-12, -31, 12, 31},
      wire
  }));  // they lie outside the window
  EXPECT_FALSE(fit({
      {-12, -30, 12, 30},
      wire
  }));  // on a side of the window
  EXPECT_TRUE(fit({
      {-40,  -30, 40, 200},
      {-30, -200, 30,   0}
  }));                                                       // on its corners
  EXPECT_TRUE(concave_corners_fit(cut, dbu, true, {-20, -10, 20, 10}, std::vector<Rect>{wide, wire}));  // another class
}

TEST(CutRules, RulesWithoutACheckAreListed) {
  auto cut = cut_layer("ENCLOSURE CUTCLASS VA ABOVE 0.02 0.02 OTHERWITHINWIDTH 0.05 WITHIN 0.03 OTHERSIDE 0.01 ; ENCLOSURE CUTCLASS VA ABOVE 0.01 0.0 ;");
  EXPECT_EQ(enclosures(cut, square, true, "VERTICAL",
                       {
                           20, 500
  }),
            (Enclosures{{0, 10}}));
  EXPECT_EQ(unchecked_cut_rules(cut, dbu), (std::set<std::string>{"LEF58_ENCLOSURE OTHERWITHINWIDTH"}));
  cut = cut_layer("ENCLOSURE CUTCLASS VA ABOVE 0.02 0.02 ;");
  EXPECT_TRUE(unchecked_cut_rules(cut, dbu).empty());
  cut.properties["LEF58_ENCLOSUREEDGE"] = {"ENCLOSUREEDGE CUTCLASS VA ABOVE 0.004 WIDTH 0.02 ;"};
  cut.properties["LEF58_ANTENNADIFFGATEPWL"] = {"ANTENNADIFFGATEPWL ( ( 0 1 ) ( 1 2 ) ) ;"};
  cut.properties["LEF58_TYPE"] = {"TYPE TSV ;"};
  EXPECT_EQ(unchecked_cut_rules(cut, dbu), (std::set<std::string>{"LEF58_ENCLOSUREEDGE"}));
}

TEST(CutRules, SpacingPropertyKeepsTheCutsOfTheLayerApart) {
  // The conditions only narrow the pairs a statement binds, so its distance between all cuts meets it.
  Cut_layer cut;
  cut.spacing = {0.02};
  cut.properties["LEF58_CUTCLASS"] = {classes};
  const auto apart = [&](const char* text) {
    cut.properties["LEF58_SPACING"] = {text};
    EXPECT_TRUE(unchecked_cut_rules(cut, dbu).empty()) << text;
    return signal_cut_spacing(cut, dbu);
  };
  EXPECT_EQ(apart("SPACING 0.01 SAMEMASK ;"), 20);  // the spacing of the layer is larger
  EXPECT_EQ(apart("SPACING 0.03 CENTERTOCENTER SAMENET ;"), 30);
  EXPECT_EQ(apart("SPACING 0.03 SAMEMETAL ; SPACING 0.04 PARALLELOVERLAP EXCEPTSAMEMETALOVERLAP ;"), 40);
  EXPECT_EQ(apart("SPACING 0.035 ADJACENTCUTS 3 EXACTALIGNED 4 WITHIN 0.04 0.05 EXCEPTSAMEPGNET EXCEPTALLWITHIN 0.03 ENCLOSURE ABOVE 0.01"
                  " METALMASK 1 METALWIDTH 0.02 EXCEPTLINEENDGAP CUTCLASS VA TO ALL NOPRL HORIZONTAL SAMEMASK ;"),
            35);
  EXPECT_EQ(apart("SPACING 0.03 PARALLELWITHIN 0.05 EXCEPTSAMENET CUTCLASS VB ENCLOSURE 0.01 ABOVE PARALLEL -0.02 WITHIN 0.04 ;"), 30);
  EXPECT_EQ(apart("SPACING 0.03 SAMEMETALSHAREDEDGE 0.06 ABOVE CUTCLASS VA EXCEPTTWOEDGES EXCEPTSAMEVIA 2 ;"), 30);
  EXPECT_EQ(apart("SPACING 0.0305 AREA 0.0004 ;"), 31);
  // MAXXY holds along x or along y: a corner distance of the same length does not give it.
  EXPECT_EQ(apart("SPACING 0.03 MAXXY ;"), 43);
  // EACHCUTS counts the neighbours within a distance of its own.
  EXPECT_EQ(apart("SPACING 0.03 ADJACENTCUTS 3 EACHCUTS 2 EXCEPTEVENNUMCUT WITHIN 0.045 ;"), 45);
  // A statement for one class does not bind a cut of another.
  cut.properties["LEF58_SPACING"] = {"SPACING 0.05 PARALLELWITHIN 0.01 CUTCLASS VB ; SPACING 0.03 SAMEMASK ;"};
  EXPECT_EQ(conditional_cut_spacing_bound(cut, dbu, 0), 30);
  EXPECT_EQ(conditional_cut_spacing_bound(cut, dbu, 1), 50);
  EXPECT_EQ(conditional_cut_spacing_bound(cut, dbu), 50);
  for (const char* to_all : {"SPACING 0.05 ADJACENTCUTS 2 WITHIN 0.06 CUTCLASS VB TO ALL ;", "SPACING 0.05 SAMEMETALSHAREDEDGE 0.06 CUTCLASS VB ;",
                             "SPACING 0.05 PARALLELWITHIN 0.01 CUTCLASS VB ENCLOSURE 0.01 BELOW PARALLEL 0.01 WITHIN 0.02 ;"}) {
    cut.properties["LEF58_SPACING"] = {to_all};
    EXPECT_EQ(compiled_cut_rules(cut, dbu)->keepout(0, 1), 50) << to_all;
    EXPECT_EQ(compiled_cut_rules(cut, dbu)->keepout(0, 0), 0) << to_all;
  }
}

TEST(CutRules, SpacingPropertyWithALayerReachesTheCutsBelow) {
  Cut_layer cut, below;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  cut.properties["LEF58_SPACING"] = {"SPACING 0.03 LAYER V1 ; SPACING 0.02 SAMENET LAYER V1 STACK ; SPACING 0.01 CENTERTOCENTER LAYER V0 ;"};
  ASSERT_TRUE(has_cut_cross_rules(cut));
  EXPECT_EQ(cut_cross_layers(cut, dbu), (std::set<std::string>{"V0", "V1"}));
  const auto rule = cut_cross_spacing(cut, "V1", below, dbu);
  ASSERT_TRUE(rule.other_nets && rule.same_net);
  EXPECT_EQ(rule.other_nets->apart, 30);
  EXPECT_EQ(rule.same_net->apart, 20);
  EXPECT_TRUE(rule.stack);
  EXPECT_TRUE(cut_cross_spacing(cut, "V0", below, dbu).other_nets->centres);
  EXPECT_EQ(interlayer_cut_spacing_bound(cut, dbu), 30);
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 0);
  EXPECT_TRUE(unchecked_cut_rules(cut, dbu, {"M1", "M2"}).empty());
  // A layer that turns out to be a metal, or a class after the layer: from cut to metal, which nothing checks.
  const std::set<std::string> to_metal{"LEF58_SPACING from cut to metal"};
  EXPECT_EQ(unchecked_cut_rules(cut, dbu, {"M1", "V0"}), to_metal);
  cut.properties["LEF58_SPACING"]
      = {"SPACING 0.03 LAYER M2 CUTCLASS VA SHORTEDGEONLY PRL 0.01 ; SPACING 0.02 LAYER M2 CUTCLASS VA CONCAVECORNER WIDTH 0.05 ENCLOSURE 0.01"
         " EDGELENGTH 0.03 ; SPACING 0.03 LAYER M1 ORTHOGONALSPACING 0.02 ;"};
  EXPECT_EQ(unchecked_cut_rules(cut, dbu), to_metal);
  EXPECT_TRUE(cut_cross_layers(cut, dbu).empty());
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 0);
}

TEST(CutRules, KeepoutZonesStandInForTheSpacingTableOfAClass) {
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  // Outside the diagonal of its boxes a cut is outside the zone. A box can be narrower than its edge.
  cut.properties["LEF58_KEEPOUTZONE"]
      = {"KEEPOUTZONE CUTCLASS VA TO VA SAMEMASK EXTENSION 0.03 0.04 SPIRALEXTENSION 0.02 CORNERONLY ;"
         "KEEPOUTZONE CUTCLASS VB TO VB DIFFMETAL EXCEPTEXACTALIGNED SIDE 0.01 ENDEXTENSION -0.005 0.07 SIDEEXTENSION 0.0 0.03 SPIRALEXTENSION 0.06 ;"};
  auto rules = compiled_cut_rules(cut, dbu);
  EXPECT_EQ(rules->keepout(0, 0), 50);
  EXPECT_EQ(rules->keepout(1, 1), 70);
  EXPECT_EQ(rules->keepout(0, 1), 0);
  EXPECT_EQ(rules->keepout(0), 50);
  EXPECT_EQ(rules->keepout(), 70);
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 70);
  // Without TO the zone keeps every cut out.
  cut.properties["LEF58_KEEPOUTZONE"] = {"KEEPOUTZONE CUTCLASS VB HORIZONTALEXTENSION 0.0 0.02 VERTICALEXTENSION 0.0 0.05 SPIRALEXTENSION 0.0 ;"};
  rules = compiled_cut_rules(cut, dbu);
  EXPECT_EQ(rules->keepout(0, 1), 50);
  EXPECT_EQ(rules->keepout(1, 0), 50);
  EXPECT_EQ(rules->keepout(0, 0), 0);
  EXPECT_TRUE(unchecked_cut_rules(cut, dbu).empty());
}

TEST(CutRules, ArraySpacingIsLeftToViasWithManyCuts) {
  Cut_layer cut;
  cut.spacing = {0.02};
  cut.properties["LEF58_CUTCLASS"] = {classes};
  cut.properties["LEF58_ARRAYSPACING"]
      = {"ARRAYSPACING CUTCLASS VA PARALLELOVERLAP LONGARRAY WIDTH 0.5 CUTSPACING 0.03 ARRAYCUTS 4 SPACING 0.05 ARRAYCUTS 3 SPACING 0.06 ;"
         "ARRAYSPACING CUTCLASS VB WITHIN 0.2 ARRAYWIDTH 0.06 CUTSPACING 0.05 ARRAYCUTS 3 SPACING 0.05 ;"};
  const auto rules = compiled_cut_rules(cut, dbu);
  ASSERT_EQ(rules->arrays.size(), 2u);
  EXPECT_EQ(rules->arrays[0].cut_class, 0);
  EXPECT_EQ(rules->arrays[0].cuts, 3);
  EXPECT_EQ(rules->arrays[0].distance, 60);
  EXPECT_EQ(rules->arrays[1].distance, 50);
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 20);
  EXPECT_TRUE(unchecked_cut_rules(cut, dbu).empty());
}

TEST(CutRules, EnclosureTableOffersTheChoicesOfItsRow) {
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  const auto of = [&](const char* text, const std::array<int64_t, 2>& size, bool above, std::array<int64_t, 2> extent) {
    cut.properties["LEF58_ENCLOSURETABLE"] = {text};
    return enclosures(cut, size, above, "HORIZONTAL", extent);
  };
  // The example of the reference: DEFAULT serves every wire, a row the wires wider than its width.
  const char* table
      = "ENCLOSURETABLE DEFAULT 0.01 0.01 0.02 0.02 WIDTH 0.1 0.015 0.015 0.015 0.015"
        " WIDTH 0.2 0.015 0.016 0.017 0.018 0.025 0.03 0.0 0.0 WIDTH 0.3 0.019 0.019 0.019 0.019 ;";
  EXPECT_EQ(of(table, square, true,
               {
                   500, 100
  }),
            (Enclosures{{20, 10}}));
  EXPECT_EQ(of(table, square, true,
               {
                   500, 101
  }),
            (Enclosures{{20, 10}, {15, 15}}));
  EXPECT_EQ(of(table, square, true,
               {
                   500, 250
  }),
            (Enclosures{{20, 10}, {18, 16}, {30, 0}}));
  EXPECT_EQ(of(table, square, true,
               {
                   500, 400
  }),
            (Enclosures{{20, 10}, {19, 19}}));
  // The first two overhangs belong to the short edges of a rectangular cut, whatever the direction of the wire.
  table = "ENCLOSURETABLE CUTCLASS VB USEMINWIDTH WIDTH 0.0 ABOVE 0.02 0.02 0.005 0.005 BELOW 0.03 0.03 0.0 0.0 ;";
  EXPECT_EQ(of(table, bar, true,
               {
                   60, 500
  }),
            (Enclosures{{20, 5}}));
  EXPECT_EQ(of(table, bar, false,
               {
                   60, 500
  }),
            (Enclosures{{30, 0}}));
  EXPECT_EQ(of(table, square, true,
               {
                   60, 500
  }),
            (Enclosures{{0, 0}}));
  // MUSTUSE replaces the other choices where its condition holds. A landing shorter than LENGTH may lie on a longer wire. The
  // neighbour of the last choice is not known, so nothing relies on it.
  table
      = "ENCLOSURETABLE WIDTH 0.0 BELOW 0.09 0.09 0.0 0.0 WIDTH 0.0 BELOW 0.12 0.12 0.0 0.0 MUSTUSE LENGTH 0.5"
        " WIDTH 0.0 BELOW 0.06 0.06 0.0 0.0 OTHERWITHINWIDTH 0.039 WITHIN 0.008 ;";
  EXPECT_EQ(of(table, square, false,
               {
                   600, 20
  }),
            (Enclosures{{120, 0}}));
  EXPECT_EQ(of(table, square, false,
               {
                   300, 20
  }),
            (Enclosures{{120, 0}}));
  EXPECT_EQ(of(table, square, true,
               {
                   300, 20
  }),
            (Enclosures{{0, 0}}));
  // EXACTZERO: the metal ends with the cut where the overhang is zero.
  table = "ENCLOSURETABLE WIDTH 0.0 0.0 0.0 0.030 0.030 EXACTZERO 0.015 0.015 0.015 0.015 ;";
  EXPECT_EQ(of(table, square, true,
               {
                   500, 20
  }),
            (Enclosures{{30, 0}, {15, 15}}));
  EXPECT_EQ(of(table, square, true,
               {
                   500, 60
  }),
            (Enclosures{{15, 15}}));
  // The mask of a wire is not known, and the ordinary statements hold too.
  table = "ENCLOSURETABLE MASK 1 WIDTH 0.0 0.02 0.02 0.0 0.0 ; ENCLOSURETABLE MASK 2 WIDTH 0.0 0.01 0.01 0.005 0.005 MINSUM ;";
  EXPECT_EQ(of(table, square, true,
               {
                   500, 40
  }),
            (Enclosures{{20, 5}}));
  cut.properties["LEF58_ENCLOSURE"] = {"ENCLOSURE CUTCLASS VA ABOVE 0.025 0.0 ;"};
  EXPECT_EQ(of(table, square, true,
               {
                   500, 40
  }),
            (Enclosures{{25, 5}}));
  EXPECT_TRUE(unchecked_cut_rules(cut, dbu).empty());
  cut.properties["LEF58_ENCLOSURETABLE"]
      = {"ENCLOSURETABLE WIDTH 0.0 0.02 0.02 0.0 0.0 WIDTH 0.1 0.03 0.03 0.0 0.0 INCLUDEABUTTED OTHERWIDTH 0.05 PARALLEL -0.01 WITHIN 0.04"
         " ABOVE 0.03 0.03 0.0 0.0 ;"};
  EXPECT_EQ(unchecked_cut_rules(cut, dbu), (std::set<std::string>{"LEF58_ENCLOSURETABLE INCLUDEABUTTED", "LEF58_ENCLOSURETABLE OTHERWIDTH"}));
}

TEST(CutRules, NoCutClassLeavesTheClassWithoutALegalLanding) {
  auto cut = cut_layer("ENCLOSURE 0.01 0.0 ;");
  cut.properties["LEF58_NOCUTCLASS"] = {"NOCUTCLASS VB ; NOCUTCLASS VA EXCEPTMULTICUTS ;"};
  EXPECT_TRUE(enclosures(cut, bar, true, "HORIZONTAL", {500, 60}).empty());
  EXPECT_TRUE(enclosures(cut, square, true, "HORIZONTAL", {500, 60}).empty());
  EXPECT_FALSE(enclosures(cut, square, true, "HORIZONTAL", {500, 60}, {.policy = Cut_enclosure_policy::pdngen}).empty()) << "an array may use it";
  EXPECT_TRUE(enclosures(cut, bar, true, "HORIZONTAL", {500, 60}, {.policy = Cut_enclosure_policy::pdngen}).empty());
}

TEST(CutRules, SpacingAndTableTextThatIsNotUnderstoodIsListed) {
  // The rest of the property holds, and the layer stays usable.
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  cut.properties["LEF58_SPACING"] = {"SPACING 0.03 SAMEMASK SOMETHING 3 ; SPACING 0.025 SAMEMASK ;"};
  cut.properties["LEF58_KEEPOUTZONE"] = {"KEEPOUTZONE CUTCLASS VC EXTENSION 0.01 0.02 SPIRALEXTENSION 0.0 ;"};
  cut.properties["LEF58_ENCLOSURETABLE"] = {"ENCLOSURETABLE WIDTH 0.0 0.01 0.01 0.02 ;"};
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 25);
  EXPECT_EQ(enclosures(cut, square, true, "HORIZONTAL",
                       {
                           500, 20
  }),
            (Enclosures{{0, 0}}));
  EXPECT_EQ(unchecked_cut_rules(cut, dbu),
            (std::set<std::string>{"unsupported LEF58_SPACING syntax (unknown condition at 'SOMETHING'): SPACING 0.03 SAMEMASK SOMETHING 3",
                                   "unsupported LEF58_KEEPOUTZONE syntax (unknown cut class at 'VC'): KEEPOUTZONE CUTCLASS VC EXTENSION 0.01 0.02"
                                   " SPIRALEXTENSION 0.0",
                                   "unsupported LEF58_ENCLOSURETABLE syntax (expected a number at ';'): ENCLOSURETABLE WIDTH 0.0 0.01 0.01 0.02"}));
  // A property that the LEF 5.8 reference does not have still refuses the layer.
  cut = {};
  cut.properties["LEF58_VOLTAGESPACING"] = {"VOLTAGESPACING 0.5 0.03 ;"};
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 0);
  cut.properties["LEF58_NOSUCHRULE"] = {"NOSUCHRULE 1 ;"};
  EXPECT_THROW(signal_cut_spacing(cut, dbu), std::invalid_argument);
}

TEST(CutRules, StatementsBindOnlyWhereTheyApply) {
  // OFFCENTERLINE is about a cut beside the centre line of a wire of exactly that width.
  auto cut = cut_layer("ENCLOSURE CUTCLASS VB OFFCENTERLINE END 0.01 SIDE 0.0 WIDTH 0.06 ;");
  EXPECT_EQ(enclosures(cut, bar, false, "HORIZONTAL",
                       {
                           500, 20
  }),
            (Enclosures{{0, 0}}));
  EXPECT_EQ(enclosures(cut, bar, false, "HORIZONTAL",
                       {
                           500, 60
  }),
            (Enclosures{{10, 0}}));
  EXPECT_EQ(cut_enclosures(cut, dbu, bar, false, metal("HORIZONTAL"),
                           {
                               500, 60
  },
                           {.on_center_line = true}),
            (Enclosures{{0, 0}}));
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
      {                      "SPACINGTABLE PRL 0 MAXXY CUTCLASS VA VA - 0.04 ;",                 "needs DEFAULT"},
      {              "SPACINGTABLE LAYER V1 NOSTACK CUTCLASS VA VA 0.03 0.04 ;",         "NOSTACK needs SAMENET"},
      {      "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VC VA - - - - VC - - - - ;",     "unknown cut class at 'VC'"},
      {"SPACINGTABLE DEFAULT 0.03 CENTERTOCENTER VA TO VC CUTCLASS VA VA - - ;",     "unknown cut class at 'VC'"},
      {      "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VB VB - - - - VA - - - - ;",              "rows must repeat"},
      {                 "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VB VA - - - - ;",              "rows must repeat"},
      {                          "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VA - ;",             "expected a number"},
      {                      "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VA - - - ;",                    "expected ;"},
      {                          "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VA - -",                    "expected ;"},
      {                    "SPACINGTABLE DEFAULT 0.03 CUTCLASS VA VA -0.01 - ;",             "expected a number"},
      {                           "SPACINGTABLE PRL CUTCLASS VA VA 0.03 0.04 ;",             "expected a number"},
      {             "SPACINGTABLE DEFAULT 0.03 WITHIN 0.1 CUTCLASS VA VA - - ;", "expected CUTCLASS at 'WITHIN'"},
      {                        "SPACINGTABLE DEFAULT 0.03 CUTCLASS 0.03 0.04 ;",             "unknown cut class"},
      {                                 "SPACINGTABLE ORTHOGONAL WITHIN 0.01 ;",              "expected SPACING"},
      {          "SPACINGTABLE PRL 0 CUTCLASS VA VA 0.03 0.04 ; DEFAULT 0.03 ;",         "expected SPACINGTABLE"},
      {                                                                      "",         "expected SPACINGTABLE"},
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

// Inter-layer cut spacing: the rules of a cut layer against the cuts of the cut layer below it.
namespace {
using Distances = Cut_cross_spacing::Distances;
using Box = Cut_cross_spacing::Box;
using Size = std::optional<std::array<int64_t, 2>>;
const std::array<int64_t, 2> low_square{30, 30}, low_bar{30, 60};
// The layer below, W1: a square class and a bar that lies either way.
Cut_layer lower_layer() {
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"] = {"CUTCLASS LA WIDTH 0.03 ; CUTCLASS LB WIDTH 0.03 LENGTH 0.06 ;"};
  return cut;
}
// The layer with the rule: the classes VA (a square of 20) and VB (a lying bar).
Cut_layer upper_layer(const std::string& table) {
  Cut_layer cut;
  cut.properties["LEF58_CUTCLASS"] = {classes};
  cut.properties["LEF58_SPACINGTABLE"] = {table};
  cut.unsupported = {"PROPERTY LEF58_CUTCLASS", "PROPERTY LEF58_SPACINGTABLE"};
  return cut;
}
Cut_cross_spacing between(const std::string& table, const Size& mine = square, const Size& theirs = low_square) {
  return cut_cross_spacing(upper_layer(table), "W1", lower_layer(), dbu, mine, theirs);
}
const Box va{0, 0, 20, 20};                                                   // a VA cut
Box la(int64_t xl, int64_t yl) { return {xl, yl, xl + 30, yl + 30}; }         // an LA cut by its lower left corner
Box la_at(int64_t x, int64_t y) { return {x - 15, y - 15, x + 15, y + 15}; }  // and by its centre
}  // namespace

TEST(CutRules, InterLayerTableGivesTheSpacingOfAClassPairWithoutAndWithAParallelRun) {
  const auto lower = lower_layer();
  const auto upper = upper_layer("SPACINGTABLE DEFAULT 0.04 LAYER W1 CUTCLASS VA VB LA 0.05 0.07 0.06 0.09 LB 0.08 0.10 - 0.12 ;");
  EXPECT_TRUE(has_cut_cross_rules(upper));
  EXPECT_FALSE(has_cut_cross_rules(lower));
  EXPECT_EQ(cut_cross_layers(upper, dbu), (std::set<std::string>{"W1"}));
  // It is no spacing between the cuts of the layer itself.
  EXPECT_FALSE(cut_table_spacing(upper, dbu));
  EXPECT_EQ(signal_cut_spacing(upper, dbu), 0);
  const auto pair = [&](const Size& mine, const Size& theirs) {
    const auto rule = cut_cross_spacing(upper, "W1", lower, dbu, mine, theirs);
    EXPECT_FALSE(rule.same_net) << "the plain table says nothing about the cuts of one net";
    EXPECT_TRUE(rule.stack);
    return rule.other_nets.value();
  };
  EXPECT_EQ(pair(square, low_square), (Distances{50, 70}));
  EXPECT_EQ(pair(bar, low_square), (Distances{60, 90}));
  EXPECT_EQ(pair(square, low_bar), (Distances{80, 100}));
  EXPECT_EQ(pair(square,
                 {
                     {60, 30}
  }),
            (Distances{80, 100}))
      << "a class without ORIENT holds the cut either way";
  EXPECT_EQ(pair(bar, low_bar), (Distances{40, 120})) << "'-' is the DEFAULT";
  // Without a size, or with the size of no class: the largest spacing over the classes it could be.
  EXPECT_EQ(pair({}, {}), (Distances{80, 120}));
  EXPECT_EQ(pair(square, {}), (Distances{80, 100}));
  EXPECT_EQ(pair(
                {
                    {25, 25}
  },
                low_square),
            (Distances{60, 90}));
  EXPECT_EQ(cut_cross_spacing(upper, "W1", lower, dbu).reach(), 120);
  // The rule is between this layer and the one it names.
  EXPECT_TRUE(cut_cross_spacing(upper, "W0", lower, dbu).empty());
  // The side and the end of a rectangular class are columns and rows of their own: the larger spacing of the two.
  const auto sides = [&](const Size& mine, const Size& theirs) {
    return between(
               "SPACINGTABLE LAYER W1 CUTCLASS VA VB SIDE VB END LA 0.05 0.06 0.07 0.08 0.09 0.10"
               " LB SIDE 0.06 0.07 0.08 0.09 0.10 0.11 LB END 0.07 0.08 0.09 0.10 0.11 0.14 ;",
               mine, theirs)
        .other_nets.value();
  };
  EXPECT_EQ(sides(square, low_square), (Distances{50, 60}));
  EXPECT_EQ(sides(bar, low_square), (Distances{90, 100}));
  EXPECT_EQ(sides(square, low_bar), (Distances{70, 80}));
  EXPECT_EQ(sides(bar, low_bar), (Distances{110, 140}));
  // ALL names the cuts of layers without classes, and of any class.
  Cut_layer plain;
  plain.properties["LEF58_SPACINGTABLE"] = {"SPACINGTABLE LAYER W1 CUTCLASS ALL ALL 0.03 0.045 ;"};
  EXPECT_EQ(cut_cross_spacing(plain, "W1", Cut_layer{}, dbu, square, low_square).other_nets.value(), (Distances{30, 45}));
  EXPECT_EQ(cut_cross_spacing(plain, "W1", lower, dbu).other_nets.value(), (Distances{30, 45}));
  // A pair the table leaves out has no spacing, unless a DEFAULT gives one.
  EXPECT_TRUE(between("SPACINGTABLE LAYER W1 CUTCLASS VA LA 0.05 0.07 ;", bar, low_square).empty());
  EXPECT_EQ(between("SPACINGTABLE DEFAULT 0.02 LAYER W1 CUTCLASS VA LA 0.05 0.07 ;", bar, low_square).other_nets.value(), (Distances{20, 20}));
}

TEST(CutRules, InterLayerSpacingIsMeasuredBetweenTheNearestEdgesOfTheTwoCuts) {
  const auto rule = between("SPACINGTABLE LAYER W1 CUTCLASS VA LA 0.05 0.07 ;");
  // Side by side, the two share a run along y or along x: the second spacing.
  EXPECT_TRUE(rule.violated(va, la(89, -5), false));
  EXPECT_FALSE(rule.violated(va, la(90, -5), false));
  EXPECT_TRUE(rule.violated(va, la(-5, -99), false));
  EXPECT_FALSE(rule.violated(va, la(-5, -100), false));
  // Corner to corner there is no run: the first spacing, along the diagonal (35 and 35 are 49.5 apart).
  EXPECT_TRUE(rule.violated(va, la(55, 55), false));
  EXPECT_FALSE(rule.violated(va, la(56, 56), false));
  // Edges that only meet at a corner have no run either.
  EXPECT_TRUE(rule.violated(va, la(69, 20), false));
  EXPECT_FALSE(rule.violated(va, la(70, 20), false));
  // One over the other, cuts of two nets.
  EXPECT_TRUE(rule.violated(va, la(-5, -5), false));
  EXPECT_TRUE(rule.violated(la(-5, -5), va, false)) << "either cut first";
  // The plain table does not bind the cuts of one net.
  EXPECT_FALSE(rule.violated(va, la(-5, -5), true));
  EXPECT_FALSE(rule.violated(va, la(30, 0), true));
}

TEST(CutRules, InterLayerTableParallelRunCanReachPastTheCutAndMeasureAlongOneAxis) {
  // A negative PRL: a cut that passes within 20 of the other, short of facing it, is already beside it.
  auto rule = between("SPACINGTABLE LAYER W1 PRL -0.02 CUTCLASS VA LA 0.05 0.07 ;");
  EXPECT_EQ(rule.other_nets.value(), (Distances{50, 70, -20}));
  EXPECT_TRUE(rule.violated(va, la(80, 30), false)) << "10 past the corner, 60 and 10 apart";
  EXPECT_FALSE(rule.violated(va, la(80, 45), false)) << "25 past: the first spacing, and 65 is enough";
  EXPECT_EQ(rule.reach(), 70);
  // MAXXY: the second spacing is asked along x or along y, whichever gap is larger.
  rule = between("SPACINGTABLE LAYER W1 PRL -0.02 MAXXY CUTCLASS VA LA 0.05 0.07 ;");
  EXPECT_EQ(rule.other_nets.value(), (Distances{50, 70, -20, true}));
  EXPECT_TRUE(rule.violated(va, la(89, 35), false));
  EXPECT_FALSE(rule.violated(va, la(90, 35), false));
  EXPECT_FALSE(rule.violated(va, la(90, -5), false));
  EXPECT_EQ(rule.reach(), 99) << "two cuts 70 apart on both axes are that far corner to corner";
  // A positive PRL: only cuts that overlap by more than it are beside each other.
  rule = between("SPACINGTABLE LAYER W1 PRL 0.01 CUTCLASS VA LA 0.05 0.07 ;");
  EXPECT_FALSE(rule.violated(va, la(75, 10), false)) << "a run of 10, and 55 apart";
  EXPECT_TRUE(rule.violated(va, la(75, 9), false)) << "a run of 11";
  // A PRL of its own for a class pair, or along one direction: the larger spacing of a pair, with or without a run.
  rule = between("SPACINGTABLE LAYER W1 PRL 0.01 VA TO LA -0.03 CUTCLASS VA LA 0.05 0.07 ;");
  EXPECT_EQ(rule.other_nets.value(), (Distances{70, 70}));
  EXPECT_TRUE(rule.violated(va, la(60, 60), false)) << "40 and 40 are 56.6 apart";
  EXPECT_FALSE(rule.violated(va, la(70, 70), false));
  rule = between("SPACINGTABLE LAYER W1 PRL 0 VERTICAL MAXXY CUTCLASS VA LA 0.05 0.07 ;");
  EXPECT_EQ(rule.other_nets->apart, 70);
  EXPECT_TRUE(rule.violated(va, la(89, 89), false)) << "69 along both axes";
  EXPECT_FALSE(rule.violated(va, la(90, 89), false));
  // Conditions that narrow where the second spacing applies are met by keeping it for every pair.
  rule = between("SPACINGTABLE LAYER W1 NONZEROENCLOSURE CUTCLASS VA LA 0 0.07 ;");
  EXPECT_EQ(rule.other_nets.value(), (Distances{0, 70}));
  EXPECT_FALSE(rule.violated(va, la(21, 21), false)) << "no run and no first spacing";
  EXPECT_TRUE(rule.violated(va, la(21, 19), false));
}

TEST(CutRules, InterLayerSameNetRuleLetsCutsSitOnEachOtherUnlessNoStack) {
  auto rule = between("SPACINGTABLE SAMENET LAYER W1 CUTCLASS VA LA 0.05 0.07 ;");
  EXPECT_FALSE(rule.other_nets);
  EXPECT_EQ(rule.same_net.value(), (Distances{50, 70}));
  EXPECT_TRUE(rule.stack);
  EXPECT_FALSE(rule.violated(va, la(-5, -5), true)) << "the smaller cut inside the larger";
  EXPECT_FALSE(rule.violated(va, la(-10, 0), true)) << "inside, two edges flush";
  EXPECT_TRUE(rule.violated(va, la(5, -5), true)) << "half over it";
  EXPECT_TRUE(rule.violated(va, la(89, -5), true));
  EXPECT_FALSE(rule.violated(va, la(90, -5), true));
  EXPECT_FALSE(rule.violated(va, la(5, -5), false)) << "the cuts of two nets are not its business";
  // Equal cuts sit on each other on one centre only.
  EXPECT_FALSE(rule.violated(va, va, true));
  EXPECT_TRUE(rule.violated(va, {1, 0, 21, 20}, true));
  // NOSTACK, here with SAMEMETAL (read as SAMENET): no cut of the net over another, in part either.
  rule = between("SPACINGTABLE SAMEMETAL LAYER W1 NOSTACK CUTCLASS VA LA 0 0 ;");
  EXPECT_EQ(rule.same_net.value(), (Distances{0, 0}));
  EXPECT_FALSE(rule.stack);
  EXPECT_FALSE(rule.empty());
  EXPECT_TRUE(rule.violated(va, la(-5, -5), true));
  EXPECT_TRUE(rule.violated(va, la(5, -5), true));
  EXPECT_FALSE(rule.violated(va, la(20, 0), true)) << "abutting, and no spacing asked";
  EXPECT_FALSE(rule.violated(va, la(-5, -5), false));
  // A table for each: the cuts of two nets and the cuts of one.
  rule = between("SPACINGTABLE LAYER W1 CUTCLASS VA LA 0.05 0.07 ; SPACINGTABLE SAMENET LAYER W1 NOSTACK CUTCLASS VA LA 0.02 0.03 ;");
  EXPECT_EQ(rule.other_nets.value(), (Distances{50, 70}));
  EXPECT_EQ(rule.same_net.value(), (Distances{20, 30}));
  EXPECT_FALSE(rule.stack);
  EXPECT_TRUE(rule.violated(va, la(60, -5), false));
  EXPECT_FALSE(rule.violated(va, la(60, -5), true));
  EXPECT_EQ(rule.reach(), 70);
}

TEST(CutRules, InterLayerCentreSpacingIsOneDistanceBetweenTheCutCentres) {
  const char* const table = "SPACINGTABLE CENTERSPACING LAYER W1 CUTCLASS VA VB LA 0.09 0.11 ALL 0.07 0.13 ;";
  const auto rule = between(table);
  EXPECT_EQ(rule.other_nets.value(), (Distances{90, 90, 0, false, true})) << "the row of the class and the row for ALL: the larger";
  EXPECT_FALSE(rule.same_net);
  EXPECT_EQ(between(table, bar, low_square).other_nets.value(), (Distances{130, 130, 0, false, true}));
  EXPECT_EQ(between(table, square, low_bar).other_nets.value(), (Distances{70, 70, 0, false, true}));
  // The centre of the VA cut is (10, 10).
  EXPECT_TRUE(rule.violated(va, la_at(99, 10), false));
  EXPECT_FALSE(rule.violated(va, la_at(100, 10), false));
  EXPECT_TRUE(rule.violated(va, la_at(73, 73), false)) << "63 and 63 are 89.1";
  EXPECT_FALSE(rule.violated(va, la_at(74, 74), false));
  // A larger distance for two cuts on one wide wire is kept for every pair of the classes it names.
  EXPECT_EQ(between("SPACINGTABLE CENTERSPACING LAYER W1 OVERLAPMETALSPACING M3 WIDTH 0.1 VA TO LA 0.14 CUTCLASS VA LA 0.09 ;").other_nets.value(),
            (Distances{140, 140, 0, false, true}));
}

TEST(CutRules, InterLayerSpacingOfAClassicRuleBindsEveryPairUnlessASameNetRuleSaysOtherwise) {
  const Cut_layer lower;
  Cut_layer cut;
  cut.spacing = {.03};
  cut.qualified_spacing.push_back({.distance = .05, .other_layer = "W1"});
  EXPECT_TRUE(has_cut_cross_rules(cut));
  EXPECT_EQ(cut_cross_layers(cut, dbu), (std::set<std::string>{"W1"}));
  EXPECT_EQ(signal_cut_spacing(cut, dbu), 30) << "not a spacing between the cuts of the layer";
  // SPACING 0.05 LAYER W1: every pair, and the cuts of one net do not sit on each other.
  auto rule = cut_cross_spacing(cut, "W1", lower, dbu);
  EXPECT_EQ(rule.other_nets.value(), (Distances{50, 50}));
  EXPECT_EQ(rule.same_net.value(), (Distances{50, 50}));
  EXPECT_FALSE(rule.stack);
  EXPECT_TRUE(rule.violated(va, la(-5, -5), true));
  EXPECT_TRUE(rule.violated(va, la(69, 0), true));
  EXPECT_FALSE(rule.violated(va, la(70, 0), true));
  EXPECT_TRUE(rule.violated(va, la(69, 0), false));
  // ... LAYER W1 STACK: they do.
  cut.qualified_spacing[0].stack = true;
  rule = cut_cross_spacing(cut, "W1", lower, dbu);
  EXPECT_TRUE(rule.stack);
  EXPECT_FALSE(rule.violated(va, la(-5, -5), true));
  EXPECT_TRUE(rule.violated(va, la(-5, -5), false));
  EXPECT_TRUE(rule.violated(va, la(5, -5), true));
  // SPACING 0.02 SAMENET LAYER W1 STACK beside the plain rule: the cuts of one net have their own spacing.
  cut.qualified_spacing[0].stack = false;
  cut.qualified_spacing.push_back({.distance = .02, .other_layer = "W1", .stack = true, .same_net = true});
  rule = cut_cross_spacing(cut, "W1", lower, dbu);
  EXPECT_EQ(rule.other_nets.value(), (Distances{50, 50}));
  EXPECT_EQ(rule.same_net.value(), (Distances{20, 20}));
  EXPECT_TRUE(rule.stack);
  EXPECT_FALSE(rule.violated(va, la(40, 0), true));
  EXPECT_TRUE(rule.violated(va, la(40, 0), false));
  // CENTERTOCENTER.
  cut.qualified_spacing = {
      {.distance = .06, .other_layer = "W1", .center_to_center = true}
  };
  rule = cut_cross_spacing(cut, "W1", lower, dbu);
  EXPECT_EQ(rule.other_nets.value(), (Distances{60, 60, 0, false, true}));
  EXPECT_TRUE(rule.violated(va, la_at(69, 10), false));
  EXPECT_FALSE(rule.violated(va, la_at(70, 10), false));
  // The rule of the supply nets alone asks nothing of a signal cut; nor does a rule between the cuts of the layer.
  cut.qualified_spacing = {
      {.distance = .06, .other_layer = "W1", .same_net = true, .pg_only = true}
  };
  EXPECT_TRUE(cut_cross_spacing(cut, "W1", lower, dbu).empty());
  cut.qualified_spacing = {
      {.distance = .06, .adjacent = std::pair{3, .07}}
  };
  EXPECT_FALSE(has_cut_cross_rules(cut));
  EXPECT_TRUE(cut_cross_spacing(cut, "W1", lower, dbu).empty());
  // A table and a classic rule for the same cuts: the larger spacing. Where the two measure differently, the
  // largest one, along x or along y for every pair, meets both.
  auto both = upper_layer("SPACINGTABLE LAYER W1 CUTCLASS VA LA 0.05 0.07 ;");
  both.qualified_spacing.push_back({.distance = .06, .other_layer = "W1", .stack = true, .same_net = true});
  rule = cut_cross_spacing(both, "W1", lower_layer(), dbu, square, low_square);
  EXPECT_EQ(rule.other_nets.value(), (Distances{50, 70}));
  EXPECT_EQ(rule.same_net.value(), (Distances{60, 60}));
  both.qualified_spacing = {
      {.distance = .06, .other_layer = "W1", .center_to_center = true}
  };
  rule = cut_cross_spacing(both, "W1", lower_layer(), dbu, square, low_square);
  EXPECT_EQ(rule.other_nets->apart, 70);
  EXPECT_EQ(rule.other_nets->beside, 70);
  EXPECT_TRUE(rule.other_nets->maxxy);
  EXPECT_FALSE(rule.other_nets->centres);
  EXPECT_TRUE(rule.violated(va, la(89, 80), false)) << "69 and 60 apart";
  EXPECT_FALSE(rule.violated(va, la(90, 80), false));
}

TEST(CutRules, InterLayerTableItCannotReadNamesTheStatement) {
  const std::pair<const char*, const char*> bad[] = {
      {"SPACINGTABLE LAYER W1 NOSTACK CUTCLASS VA LA 0.05 0.07 ;", "NOSTACK needs SAMENET or SAMEMETAL"},
      {           "SPACINGTABLE LAYER W1 CUTCLASS VA LA - 0.07 ;",                      "needs DEFAULT"},
      {        "SPACINGTABLE LAYER W1 CUTCLASS VA LC 0.05 0.07 ;",             "which W1 does not have"},
      {        "SPACINGTABLE LAYER W1 CUTCLASS VC LA 0.05 0.07 ;",                  "unknown cut class"},
      {             "SPACINGTABLE LAYER W1 CUTCLASS VA LA 0.05 ;",                  "expected a number"},
      {                     "SPACINGTABLE LAYER W1 CUTCLASS VA ;",     "expected the rows of the table"},
      {       "SPACINGTABLE CENTERSPACING LAYER W1 CUTCLASS VA ;",     "expected the rows of the table"},
  };
  for (const auto& [text, why] : bad) {
    try {
      between(text);
      ADD_FAILURE() << text;
    } catch (const std::invalid_argument& e) {
      const std::string what = e.what();
      EXPECT_NE(what.find(why), std::string::npos) << what;
      EXPECT_NE(what.find("SPACINGTABLE"), std::string::npos) << what;
    }
  }
}
