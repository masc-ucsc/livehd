// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "metal_properties.hpp"

#include "gtest/gtest.h"

namespace livehd::physical {
namespace {
Layer layer(const std::string& direction = "VERTICAL") {
  Layer result;
  result.width = .012;
  result.direction = direction;
  result.rules.loaded = true;
  result.rules.spacing.push_back({.010, {}, {}});
  return result;
}
// The layer as the importer leaves it, then as the oracle reads it.
struct Read {
  Layer metal;
  Metal_extension rules;
  explicit Read(const std::vector<std::pair<std::string, std::string>>& properties, Layer start = layer()) : metal(std::move(start)) {
    for (const auto& [name, text] : properties) {
      add_lef58_metal_property(metal.rules, "LEF58_" + name, text);
    }
    rules.read(metal, 1000);
  }
};
}  // namespace
TEST(MetalProperties, StatementsAreSeparatedByTheirSemicolons) {
  EXPECT_EQ(lef58_statements("\n  A 1 ;\n B 2;C ;"), (std::vector<std::string>{"A 1 ;", "B 2;", "C ;"}));
  EXPECT_EQ(lef58_statements("A 1 ; B"), (std::vector<std::string>{"A 1 ;", "B"}));
  EXPECT_TRUE(lef58_statements(" \n ").empty());
  EXPECT_TRUE(lef58_statements("").empty());
}
TEST(MetalProperties, SpacingStatementsFoldOneByOne) {
  const std::string text = "SPACING .014 ; SPACING .016 ENDOFLINE .013 WITHIN .004 ; SPACING .012 WRONGDIRECTION PRL -.002 ;";
  auto metal = layer();
  add_lef58_metal_property(metal.rules, "LEF58_SPACING", text);
  ASSERT_EQ(metal.rules.spacing.size(), 3u);
  EXPECT_DOUBLE_EQ(metal.rules.spacing[1].distance, .014);
  ASSERT_TRUE(metal.rules.spacing[2].wrong_direction);
  EXPECT_EQ(metal.rules.spacing[2].wrong_direction->prl, -.002);
  // Only the statement that the classic model cannot hold stays as text.
  EXPECT_EQ(metal.rules.properties.at("LEF58_SPACING"), (std::vector<std::string>{"SPACING .016 ENDOFLINE .013 WITHIN .004 ;"}));
  EXPECT_TRUE(metal.rules.unsupported.contains("PROPERTY LEF58_SPACING"));
  Metal_extension rules;
  rules.read(metal, 1000);
  EXPECT_EQ(rules.error, "");
  ASSERT_EQ(rules.eol.size(), 1u);
  EXPECT_FALSE(rules.eol.front().end_to_end);
  EXPECT_TRUE(metal.rules.properties.empty());
  EXPECT_TRUE(metal.rules.unsupported.empty());
}
// Statements as technology files write them, with invented names and values.
TEST(MetalProperties, CommonRoutingStatementsAreUnderstood) {
  const std::vector<std::pair<std::string, std::string>> statements{
      {            "SPACING",                              "SPACING .012 ENDOFLINE .014 WITHIN .004 ENDTOEND .016 PARALLELEDGE .010 WITHIN .020 ;"                             },
      {            "SPACING",
       "SPACING .012 ENDOFLINE .014 WITHIN .004 SAMEMASK ENDTOEND .016 MINLENGTH .030 TWOSIDES PARALLELEDGE SUBTRACTEOLWIDTH .010 WITHIN .020 PRL .01 "
       "MINLENGTH .02 TWOEDGES SAMEMETAL ;"                                                                                                                                    },
      {            "SPACING",
       "SPACING .012 ENDOFLINE .014 EXACTWIDTH WRONGDIRSPACING .014 OPPOSITEWIDTH .014 WITHIN .004 .006 ENDTOEND .016 .018 .020 EXTENSION .002 "
       "OTHERENDWIDTH .014 MAXLENGTH .050 ;"                                                                                                                                   },
      {            "SPACING",
       "SPACING .012 ENDOFLINE .014 WITHIN .004 EXCEPTEXACTWIDTH .012 .012 WITHCUT CUTCLASS dot ABOVE .014 ENCLOSUREEND .004 WITHIN .006 ENDPRLSPACING .015 "
       "PRL .004 ENDTOEND .016 ;"                                                                                                                                              },
      {            "SPACING",                            "SPACING .012 ENDOFLINE .014 WITHIN .004 ENDTOEND .016 EQUALRECTWIDTH ENCLOSECUT BELOW .006 CUTSPACING .020 ALLCUTS ;"},
      {            "SPACING",                                                                               "SPACING .012 EOLPERPENDICULAR .014 .014 ; SPACING .030 SAMEMASK ;"},
      {       "SPACINGTABLE",                                                            "SPACINGTABLE PARALLELRUNLENGTH .000 .030 WIDTH .000 .010 .010 WIDTH .020 .012 .014 ;"},
      {       "SPACINGTABLE",
       "SPACINGTABLE PARALLELRUNLENGTH WRONGDIRECTION SAMEMASK EXCEPTEOL .014 -.004 .030 WIDTH .000 .010 .010 WIDTH .02 EXCEPTWITHIN .01 .012 .014 .016 ;"                     },
      {       "SPACINGTABLE",                                "SPACINGTABLE TWOWIDTHS WRONGDIRECTION MASK 1 EXCEPTEOL .014 WIDTH .000 .010 .010 WIDTH .020 PRL .030 .010 .012 ;"},
      {       "SPACINGTABLE",
       "SPACINGTABLE DIRECTIONALSPANLENGTH WRONGDIRECTION SAMEMASK EXCEPTJOGLENGTH .1 EDGELENGTH INCLUDELSHAPE EXCEPTEOL .014 EXACTSPANLENGTHSPACING .012 TO "
       ".020 PRL .0 .011 .013 PRL .000 .030 SPANLENGTH .000 EXACTSPACING .008 .010 .010 SPANLENGTH .020 SPACINGTOMINSPAN .011 EXACTSELFSPACING .012 "
       "EOLSPACING .014 .012 .014 SPANLENGTH .030 NOEXCEPTEOL .016 .018 ;"                                                                                                     },
      {"EOLEXTENSIONSPACING",
       "EOLEXTENSIONSPACING .010 SAMEMASK PARALLELONLY NONEOL OTHERWIDTH .02 ENDOFLINE .014 EXTENSION .004 ENDTOEND .006 ENDOFLINE .02 EXTENSION .002 MINLENGTH .03 TWOSIDES ;"},
      {         "EOLKEEPOUT",                             "EOLKEEPOUT .014 EXTENSION .004 .010 .020 CLASS k OTHERENDEOL CORNERONLY MASK 1 TWOSIDES SAMEMASK EXCEPTLINEENDGAP ;"},
      {   "CORNEREOLKEEPOUT",                                                                          "CORNEREOLKEEPOUT WIDTH .014 EOLSPACING .020 EXTENSION .004 .004 .010 ;"},
      {      "CORNERSPACING",
       "CORNERSPACING CONVEXCORNER CORNERONLY .010 WIDTH .000 SPACING .012 WIDTH .020 SPACING .014 ; CORNERSPACING CONVEXCORNER SAMEMASK CORNERTOCORNER "
       "EXCEPTEOL .014 EXCEPTJOGLENGTH .1 INCLUDELSHAPE EXCEPTSAMENET WIDTH .000 SPACING .012 .014 ;"                                                                          },
      {   "BOUNDARYBLOCKAGE",                                                                                                                         "BOUNDARYBLOCKAGE .012 ;"},
      {"BOUNDARYEOLBLOCKAGE",                                                                      "BOUNDARYEOLBLOCKAGE .020 OFFSET .010 PARALLEL .03 WITHIN .04 SPACING .02 ;"},
      {               "AREA",                                    "AREA .0006 MASK 1 ; AREA .0006 EXCEPTMINWIDTH .014 ; AREA .0009 RECTWIDTH .014 ; AREA .002 EXCEPTRECTANGLE ;"},
      {               "AREA",                                                  "AREA .0009 EXCEPTEDGELENGTH .040 .060 EXCEPTMINSIZE .012 .060 .014 .050 EXCEPTSTEP .012 .080 ;"},
      {            "MINSIZE",                                                                                                          "MINSIZE RECTONLY .012 .040 .014 .036 ;"},
      {            "MINSTEP",                                         "MINSTEP .010 MAXEDGES 1 EXCEPTRECTANGLE MINADJACENTLENGTH .012 .014 ; MINSTEP .008 STEP LENGTHSUM .02 ;"},
      {            "MINSTEP",                 "MINSTEP .010 MAXEDGES 1 NOADJACENTEOL .014 EXCEPTADJACENTLENGTH .02 CONCAVECORNERS ; MINSTEP .01 MAXEDGES 1 NOBETWEENEOL .014 ;"},
      {         "WIDTHTABLE",                                                                                    "WIDTHTABLE .012 .018 ; WIDTHTABLE .016 .020 WRONGDIRECTION ;"},
      {    "SPANLENGTHTABLE",                                    "SPANLENGTHTABLE .012 .018 .024 ; SPANLENGTHTABLE .040 .060 WRONGDIRECTION OTHERSPAN .014 MINSPANLENGTH .05 ;"},
      { "RIGHTWAYONGRIDONLY",                                                                                                 "RIGHTWAYONGRIDONLY CHECKMASK EXCEPTWIDTH .024 ;"},
      {           "RECTONLY",                                                                             "RECTONLY EXCEPTNONCOREPINS EXCEPTRIGHTWAYWIDTH .024 PARTIALTRACKS ;"},
      {              "PITCH",                                                                                                                               "PITCH .032 .032 ;"},
      {              "PITCH",                                                                                                                "PITCH .032 FIRSTLASTPITCH .040 ;"},
      {           "MINWIDTH",                                                                                                  "MINWIDTH .012 ; MINWIDTH .014 WRONGDIRECTION ;"},
      {           "MAXWIDTH",                                                                                                  "MAXWIDTH .200 ; MAXWIDTH .100 WRONGDIRECTION ;"},
      {              "WIDTH",                                                                                                                                    "WIDTH .012 ;"},
      {              "WIDTH",                                                                                                                     "WIDTH .016 WRONGDIRECTION ;"},
      {  "MANUFACTURINGGRID",                                                                                                                        "MANUFACTURINGGRID .002 ;"},
      {         "MINIMUMCUT",                             "MINIMUMCUT 2 WIDTH .020 FULLYENCLOSED ; MINIMUMCUT CUTCLASS dot 2 CUTCLASS bar 1 WIDTH .020 WITHIN .030 FROMABOVE ;"},
      {   "MINLENGTHWITHCUT",                                                                          "MINLENGHTWITHCUT .030 WIDHT .010 .014 CUTCLASSLIST dot bar FROMBELOW ;"},
      {    "PROTRUSIONWIDTH",                                                                                                   "PROTRUSIONWIDTH .012 LENGTH .020 WIDTH .040 ;"},
      {               "TYPE",                                                                                                                                 "TYPE PADMETAL ;"},
      {  "FILLTOFILLSPACING",                                                                                                                        "FILLTOFILLSPACING .020 ;"},
  };
  for (const auto& [name, text] : statements) {
    const Read one({
        {name, text}
    });
    EXPECT_EQ(one.rules.error, "") << text;
    EXPECT_TRUE(one.rules.unchecked.empty()) << text << " -> " << *one.rules.unchecked.begin();
    EXPECT_TRUE(one.metal.rules.properties.empty()) << text;
    EXPECT_TRUE(one.metal.rules.unsupported.empty()) << text;
  }
}
TEST(MetalProperties, RulesBeyondAPairOfWiresAreNamedAsUnchecked) {
  for (const auto& [name, text, unchecked] : std::vector<std::array<std::string, 3>>{
           {                 "SPACING",                                                     "SPACING .012 NOTCHLENGTH .020 ;","LEF58_SPACING NOTCHLENGTH"                                                                                                                              },
           {                 "SPACING",                                                            "SPACING .012 AREA .010 ;",                      "LEF58_SPACING AREA"},
           {                 "SPACING",                              "SPACING -.004 .012 CONVEXCORNERS EXTENSION .004 .004 ;",                                        ""},
           {                 "SPACING",                               "SPACING .004 .012 CONVEXCORNERS EXTENSION .004 .004 ;",             "LEF58_SPACING CONVEXCORNERS"},
           {                 "SPACING",                        "SPACING .012 ENDOFLINE .014 TOCONCAVECORNER MINLENGTH .030 ;", "LEF58_SPACING ENDOFLINE TOCONCAVECORNER"},
           {            "SPACINGTABLE",                        "SPACINGTABLE INFLUENCE WIDTH .030 WITHIN .040 SPACING .020 ;",            "LEF58_SPACINGTABLE INFLUENCE"},
           {           "CORNERSPACING",    "CORNERSPACING CONCAVECORNER MINLENGTH .020 EXCEPTNOTCH WIDTH .000 SPACING .012 ;",       "LEF58_CORNERSPACING CONCAVECORNER"},
           {                    "AREA",                                                     "AREA .0006 LAYER TM OVERLAP 1 ;",                        "LEF58_AREA LAYER"},
           {              "MINIMUMCUT",                                   "MINIMUMCUT 2 WIDTH .020 LENGTH .100 WITHIN .050 ;",          "LEF58_MINIMUMCUT LENGTH WITHIN"},
           {              "MINIMUMCUT",                                 "MINIMUMCUT CUTCLASS dot 2 DIFFCUTCLASS WIDTH .020 ;",           "LEF58_MINIMUMCUT DIFFCUTCLASS"},
           {         "PROTRUSIONWIDTH",                                       "PROTRUSIONWIDTH .014 LENGTH .020 WIDTH .040 ;",                   "LEF58_PROTRUSIONWIDTH"},
           {        "FORBIDDENSPACING",                        "FORBIDDENSPACING .021 .024 WIDTH .014 WITHIN .030 PRL .030 ;",                  "LEF58_FORBIDDENSPACING"},
           {"TWOWIRESFORBIDDENSPACING", "TWOWIRESFORBIDDENSPACING .021 .024 MINSPANLENGTH .012 MAXSPANLENGTH .014 PRL .030 ;",
            "LEF58_TWOWIRESFORBIDDENSPACING"                                                                                                                            },
           {          "VOLTAGESPACING",                                                   "VOLTAGESPACING .9 .010 1.8 .020 ;",                    "LEF58_VOLTAGESPACING"},
           {                     "GAP",                                                                           "GAP .02 ;",                               "LEF58_GAP"},
  }) {
    const Read one({
        {name, text}
    });
    if (unchecked.empty()) {
      EXPECT_NE(one.rules.error, "") << text;
      continue;
    }
    EXPECT_EQ(one.rules.error, "") << text;
    EXPECT_EQ(one.rules.unchecked, (std::set<std::string>{unchecked})) << text;
  }
  // The parts of a statement that can be checked still are.
  const Read cuts({
      {"MINIMUMCUT", "MINIMUMCUT 3 WIDTH .020 ; MINIMUMCUT 2 WIDTH .010 LENGTH .1 WITHIN .05 ;"}
  });
  ASSERT_EQ(cuts.metal.rules.minimum_cut.size(), 1u);
  EXPECT_EQ(cuts.metal.rules.minimum_cut.front().cuts, 3);
}
TEST(MetalProperties, EveryProblemOfALayerIsReportedAtOnce) {
  auto metal = layer("");
  metal.rules.unsupported.insert("odd rule");
  const Read one(
      {
          {        "NEW_RULE",                                                                                  "NEWRULE .1 ;"},
          {         "SPACING", "SPACING .012 ENDOFLINE .014 WITHIN .004 SIDEWAYS ; SPACING .02 ; SPACING .03 ENDOFLINE .014 ;"},
          {        "RECTONLY",                                                                                      "RECTONLY"},
          {      "WIDTHTABLE",                                                                        "WIDTHTABLE .018 .012 ;"},
          {"BOUNDARYBLOCKAGE",                                                                       "BOUNDARYBLOCKAGE .012 ;"}
  },
      metal);
  for (const char* part : {"LEF58_NEW_RULE: unmodeled property", "LEF58_SPACING: expected ; at 'SIDEWAYS'", "LEF58_SPACING: expected WITHIN at ';'",
                           "LEF58_RECTONLY: expected ; at the end", "LEF58_WIDTHTABLE: unordered width table",
                           "LEF58_BOUNDARYBLOCKAGE: needs a preferred direction", "unsupported metal rule: odd rule"}) {
    EXPECT_TRUE(one.rules.error.contains(part)) << part << " not in " << one.rules.error;
  }
  // What was read stays in force, and the text of the rest stays with its flag.
  EXPECT_EQ(one.metal.rules.spacing.size(), 2u);
  EXPECT_TRUE(one.metal.rules.properties.contains("LEF58_NEW_RULE"));
  EXPECT_TRUE(one.metal.rules.unsupported.contains("PROPERTY LEF58_WIDTHTABLE"));
}
TEST(MetalProperties, ErrorsNameTheKeywordAndNoStatementIsHalfApplied) {
  for (const auto& [name, text, reason] : std::vector<std::array<std::string, 3>>{
           {          "MINSIZE",                                                                    "MINSIZE .012 ;",     "expected a number that is not negative at ';'"},
           {          "MINSTEP",                                                        "MINSTEP .01 MAXEDGES 1.5 ;",                   "expected an edge count at '1.5'"},
           {    "CORNERSPACING",                                          "CORNERSPACING CONVEXCORNER SPACING .01 ;",                       "expected WIDTH at 'SPACING'"},
           {     "SPACINGTABLE",                              "SPACINGTABLE PARALLELRUNLENGTH .0 .03 WIDTH .0 .01 ;",     "expected a number that is not negative at ';'"},
           {     "SPACINGTABLE",                           "SPACINGTABLE TWOWIDTHS WIDTH .0 .01 .01 WIDTH .02 .01 ;",                  "TWOWIDTHS needs ascending widths"},
           {       "EOLKEEPOUT", "EOLKEEPOUT .014 EXTENSION 0 0 .02 CORNERONLY EXCEPTFROM BACKEDGE FORWARDGAP .03 ;",                            "unsupported FORWARDGAP"},
           {            "WIDTH",                                                                      "WIDTH .014 ;",               "differs from the WIDTH of the layer"},
           {"MANUFACTURINGGRID",                                                         "MANUFACTURINGGRID .0005 ;",                "unrepresentable manufacturing grid"},
           {          "SPACING",                                                                   "SPACING 1e400 ;", "expected a number that is not negative at '1e400'"},
           {       "MINIMUMCUT",                                                          "MINIMUMCUT 0 WIDTH .01 ;",                       "expected a cut count at '0'"},
  }) {
    const Read one({
        {name, text}
    });
    EXPECT_TRUE(one.rules.error.contains("LEF58_" + name + ": " + reason)) << text << " -> " << one.rules.error;
    EXPECT_EQ(one.metal.rules.spacing.size(), 1u);
    EXPECT_TRUE(one.metal.rules.min_step.empty() && one.metal.rules.parallel.empty() && one.metal.rules.two_widths.empty());
    EXPECT_TRUE(one.metal.rules.minimum_cut.empty());
    EXPECT_TRUE(one.rules.min_sizes.empty() && one.rules.corners.empty() && one.rules.keepouts.empty());
  }
}
}  // namespace livehd::physical
