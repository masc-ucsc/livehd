// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "via_checks.hpp"

#include "gtest/gtest.h"
#include "routing_rules.hpp"

namespace livehd::physical {
namespace {
Technology stack() {
  Technology t;
  t.routing_layers = {"A", "B", "C", "D"};
  for (const auto& m : t.routing_layers) {
    t.layers[m].direction = m == "A" || m == "C" ? "VERTICAL" : "HORIZONTAL";
  }
  for (const auto* k : {"AB", "BC", "CD"}) {
    t.cut_layers[k].properties["LEF58_CUTCLASS"] = {"CUTCLASS P WIDTH 0.024 ; CUTCLASS Q WIDTH 0.036 ;"};
  }
  return t;
}

std::vector<Shape> contact(std::string low, std::string high, double width = 24, double overhang = 4) {
  const Rect pad{-overhang, -overhang, width + overhang, width + overhang};
  return {
      {       low,                  pad},
      {low + high, {0, 0, width, width}},
      {      high,                  pad}
  };
}

TEST(ViaChecks, CutLengthUsesContinuousMetalThroughTheWholeCut) {
  auto t = stack();
  auto& rules = t.layers.at("B").rules;
  ASSERT_TRUE(compile_lef58_metal_property(rules, "LEF58_MINLENGTHWITHCUT",
                                           "MINLENGTHWITHCUT .0395 CUTCLASSLIST R P FROMBELOW ; MINLENGTHWITHCUT .032 CUTCLASSLIST P FROMABOVE ;"));
  const auto run = [&](double start, double end, const std::string& owner, double split) {
    Via_checks v(t, 1000, 32, {});
    EXPECT_TRUE(v.needs_metal());
    v.via(contact("A", "B"), {0, 0}, "x");
    v.add(
        {
            "B", {start, 0, end, 12}
    },
        owner);
    v.add(
        {
            "B", {start, split, end, 24}
    },
        owner);
    return v.check();
  };
  EXPECT_TRUE(run(28, 36, "x", 12).empty());  // [-4,36] through both halves
  const auto short_run = run(28, 35, "x", 12);
  ASSERT_EQ(short_run.size(), 1u);
  EXPECT_EQ(short_run.front().kind, "min-length-with-cut");
  EXPECT_EQ(short_run.front().layer, "B");
  EXPECT_EQ(run(28, 36, "y", 12).size(), 1u);
  EXPECT_EQ(run(29, 80, "x", 12).size(), 1u);
  EXPECT_EQ(run(28, 80, "x", 13).size(), 1u);
  Via_checks v(t, 1000, 32, {});
  v.via(contact("B", "C"), {0, 0}, "x");           // FROMABOVE, exactly 32
  v.via(contact("A", "B", 36, 0), {100, 0}, "x");  // other class
  v.via(contact("A", "B"), {200, 0}, "x");
  v.add(
      {
          "B", {200, 28, 224, 36}
  },
      "x");  // vertical run
  EXPECT_TRUE(v.check().empty());
}
TEST(ViaChecks, EnclosureWithEolUsesExposedEndsAndActualGap) {
  auto t = stack();
  auto& property = t.layers.at("B").rules.properties["LEF58_ENCLOSUREWITHEOL"];
  property = {"ENCLOSUREWITHEOL .03225 CUTCLASS P FROMBELOW ENCLOSURE .008 EXCEPTLINEENDSPACING .020 ;"};
  const auto run = [&](int gap, bool extend = false, bool aligned = true) {
    Via_checks v(t, 1000, 32, {});
    EXPECT_TRUE(v.needs_metal());
    v.via(contact("A", "B"), {0, 0}, "x");
    // Complete the left end. The right end is 4 DBU past the cut, or 8
    // when two abutting pieces of wire cover the original pad edge.
    v.add(
        {
            "B", {-60, -4, 0, 28}
    },
        "x");
    if (extend) {
      v.add(
          {
              "B", {28, -4, 32, 12}
      },
          "x");
      v.add(
          {
              "B", {28, 12, 32, 28}
      },
          "x");
    }
    if (gap > 0) {
      const double x = 28 + gap, y = aligned ? -4 : 28;
      v.add(
          {
              "B", {x, y, x + 60, y + 32}
      },
          "y");
    }
    return v.check();
  };
  const auto violations = run(0);
  ASSERT_EQ(violations.size(), 1u);
  EXPECT_EQ(violations.front().kind, "enclosure-with-eol");
  EXPECT_TRUE(run(0, true).empty());
  EXPECT_TRUE(run(20).empty());
  EXPECT_EQ(run(19).size(), 1u);
  EXPECT_EQ(run(21).size(), 1u);
  EXPECT_EQ(run(20, false, false).size(), 1u);
  property = {"ENCLOSUREWITHEOL .033 ENCLOSURESPACING .010 .004 ENCLOSURESPACING .020 .006 ;"};
  EXPECT_TRUE(run(20).empty());
  EXPECT_EQ(run(21).size(), 1u);
  property = {"ENCLOSUREWITHEOL .032 ENCLOSURESPACING 0 .007 ;"};
  EXPECT_TRUE(run(0).empty());
  property = {"ENCLOSUREWITHEOL .033 CUTCLASS Q ENCLOSURESPACING 0 .007 ; ENCLOSUREWITHEOL .033 FROMABOVE ENCLOSURESPACING 0 .007 ;"};
  EXPECT_TRUE(run(0).empty());
}

TEST(ViaChecks, CornerContactDoesNotHideAShortLineEnd) {
  auto t = stack();
  t.layers.at("B").rules.properties["LEF58_ENCLOSUREWITHEOL"] = {"ENCLOSUREWITHEOL .033 FROMBELOW ENCLOSURESPACING 0 .008 ;"};
  Via_checks v(t, 1000, 32, {});
  v.via(contact("A", "B"), {0, 0}, "x");
  v.add(
      {
          "B", {-60, -4, 0, 28}
  },
      "x");
  // The upper right corner touches another piece of the same net.
  // The entire right edge is still exposed, 4 DBU from the cut.
  v.add(
      {
          "B", {28, 28, 68, 60}
  },
      "x");
  const auto violations = v.check();
  ASSERT_EQ(violations.size(), 1U);
  EXPECT_EQ(violations.front().kind, "enclosure-with-eol");
}

TEST(ViaChecks, ContinuousDepthUsesOverlapAndRespectsArraysAndRange) {
  auto t = stack();
  t.max_via_stack = Max_via_stack{2, {}, {}};
  const auto run = [&](int x, bool array) {
    Via_checks v(t, 1000, 48, {});
    auto middle = contact("B", "C");
    if (array) {
      middle.push_back({
          "BC", {0, 64, 24, 88}
      });
      middle.front().rect.yh = middle[2].rect.yh = 92;
    }
    v.via(contact("C", "D"), {x, 0}, "clk");
    v.via(contact("A", "B"), {-18, 0}, "clk");
    v.via(middle, {0, 0}, "clk");
    return v.check();
  };
  const auto findings = run(23, false);
  ASSERT_EQ(findings.size(), 1);
  EXPECT_EQ(findings.front().kind, "max-via-stack");
  EXPECT_EQ(findings.front().layer, "CD");
  EXPECT_TRUE(run(24, false).empty());
  EXPECT_TRUE(run(0, true).empty());
  t.max_via_stack->bottom = "B";
  t.max_via_stack->top = "D";
  EXPECT_TRUE(run(0, false).empty());
}

TEST(ViaChecks, BacksideCutTableUsesActualClassAndDirectedRun) {
  auto t = stack();
  auto& props = t.cut_layers.at("AB").properties;
  props["LEF58_BACKSIDE"] = {"BACKSIDE ;"};
  props["LEF58_SPACINGTABLE"] = {"SPACINGTABLE PRL 0.012 VERTICAL CUTCLASS P Q P 0.010 0.016 0.010 0.030 Q 0.010 0.030 0.010 0.040 ;"};
  const auto run = [&](int width, int x, int y) {
    Via_checks v(t, 1000, 64,
                 {
                     {"AB", 40}
    });
    v.via(contact("A", "B"), {0, 0}, "supply");
    v.via(contact("A", "B", width), {x, y}, "return");
    return v.check();
  };
  EXPECT_TRUE(run(24, 43, 0).empty());
  EXPECT_TRUE(run(36, 43, 12).empty());
  EXPECT_TRUE(run(36, 0, 43).empty());
  const auto violations = run(36, 43, 11);
  ASSERT_EQ(violations.size(), 1);
  EXPECT_EQ(violations.front().kind, "cut-spacing");
  EXPECT_EQ(violations.front().nets, "supply return");
}

TEST(ViaChecks, ObstructionSpacingChangesOnlyThePairItTouches) {
  auto t = stack();
  Via_checks v(t, 1000, 32,
               {
                   {"AB", 10}
  });
  v.via(contact("A", "B"), {0, 0}, "q");
  v.add(
      {
          "AB", {65, 0, 89, 24},
           {Obstruction_rule::spacing, .042}
  },
      {});
  v.add(
      {
          "AB", {-26, 0, -2, 24},
           {Obstruction_rule::spacing, .002}
  },
      {});
  const auto findings = v.check();
  ASSERT_EQ(findings.size(), 1);
  EXPECT_EQ(findings.front().box.xh, 89);
}

TEST(ViaChecks, CrossLayerSpacingUsesBothCutSizesAndActualUpperLanding) {
  auto t = stack();
  t.cut_layers.at("BC").properties["LEF58_SPACINGTABLE"] = {"SPACINGTABLE LAYER AB EXCEPTENCLOSURE 0.007 CUTCLASS P Q P 0 0.016 0 0.045 Q 0 0.028 0 0.056 ;"};
  const auto run = [&](int low, int high, int pad) {
    Via_checks v(t, 1000, 64, {});
    v.via(contact("A", "B", low), {0, 0}, "a");
    v.via(contact("B", "C", high, pad), {low + 32, 0}, "b");
    return v.check();
  };
  EXPECT_TRUE(run(24, 24, 8).empty());
  EXPECT_TRUE(run(36, 24, 8).empty());
  EXPECT_TRUE(run(24, 36, 7).empty());
  auto findings = run(24, 36, 8);
  ASSERT_EQ(findings.size(), 1);
  EXPECT_EQ(findings.front().kind, "cut-layer-spacing");
}

TEST(ViaChecks, ParallelWindowCanBeSatisfiedByJoinedWireOrOppositePad) {
  auto t = stack();
  t.cut_layers.at("AB").properties["LEF58_ENCLOSURE"]
      = {"ENCLOSURE CUTCLASS P ABOVE 0.008 0.008 PARALLEL 0.010 -0.006 WITHIN 0.020 0.040 BELOWENCLOSURE 0.012 ;"};
  const auto run = [&](double x, double y, bool upper, bool lower) {
    Via_checks v(t, 1000, 32, {});
    v.via(contact("A", "B"), {0, 0}, "x");
    v.add(
        {
            "B", {x, y, x + 48, y + 12}
    },
        "neighbour");
    if (upper) {
      v.add(
          {
              "B", {-8, -8, 12, 32}
      },
          "x");
      v.add(
          {
              "B", {12, -8, 32, 32}
      },
          "x");
    }
    if (lower) {
      v.add(
          {
              "A", {-12, -12, 36, 36}
      },
          "x");
    }
    return v.check();
  };
  const auto findings = run(14, 43, false, false);
  ASSERT_EQ(findings.size(), 1);
  EXPECT_EQ(findings.front().kind, "parallel-enclosure");
  EXPECT_TRUE(run(14, 44, false, false).empty());
  EXPECT_TRUE(run(14, 43, true, false).empty());
  EXPECT_TRUE(run(14, 43, false, true).empty());
  EXPECT_EQ(run(30, 63, false, false).size(), 1);
  EXPECT_TRUE(run(31, 63, false, false).empty());
}
}  // namespace
}  // namespace livehd::physical
