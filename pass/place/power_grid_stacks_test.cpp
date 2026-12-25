// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "power_grid_stacks.hpp"

#include <random>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
namespace ph = physical;
using Box = ph::Cut_cross_spacing::Box;
// Four metals with square cuts between them: 20, 24 and 30 nm wide and 20, 30 and 34 nm apart.
ph::Technology technology() {
  ph::Technology t;
  t.manufacturing_grid = .001;
  const std::array<double, 3> cut{.020, .024, .030}, space{.020, .030, .034};
  for (int i = 0; i < 4; ++i) {
    const auto name = "M" + std::to_string(i + 1);
    t.routing_layers.push_back(name);
    t.layers[name].direction = i % 2 ? "HORIZONTAL" : "VERTICAL";
  }
  for (int i = 0; i < 3; ++i) {
    const auto lower = "M" + std::to_string(i + 1), upper = "M" + std::to_string(i + 2), name = "V" + std::to_string(i + 1);
    const double half = cut[i] / 2;
    t.cut_layers[name].spacing = {space[i]};
    t.vias["via" + std::to_string(i + 1)].shapes = {
        {lower, {-half, -half, half, half}},
        {upper, {-half, -half, half, half}},
        { name, {-half, -half, half, half}}
    };
  }
  return t;
}
std::vector<Box> boxes(const Pg_cuts& a) {
  std::vector<Box> out;
  for (int64_t i = 0; i < a.count[0]; ++i) {
    for (int64_t j = 0; j < a.count[1]; ++j) {
      const auto x = a.centre[0] - ((a.count[0] - 1) * a.pitch[0] + a.size[0]) / 2 + i * a.pitch[0];
      const auto y = a.centre[1] - ((a.count[1] - 1) * a.pitch[1] + a.size[1]) / 2 + j * a.pitch[1];
      out.push_back({x, y, x + a.size[0], y + a.size[1]});
    }
  }
  return out;
}
// Every cut of one array against every cut of the other.
bool each_kept(const ph::Technology& t, const Pg_cuts& a, const Pg_cuts& b) {
  for (const auto& [mine, other] : {
           std::pair{&a, &b},
           std::pair{&b, &a}
  }) {
    const auto rule = ph::cut_cross_spacing(t.cut_layers.at(mine->layer), other->layer, t.cut_layers.at(other->layer), 1000, mine->size, other->size);
    for (const auto& one : boxes(*mine)) {
      for (const auto& two : boxes(*other)) {
        if (rule.violated(one, two, true)) {
          return false;
        }
      }
    }
  }
  return true;
}
std::vector<Pg_via_request> crossing(int64_t width, int64_t height, int layers = 3) {
  std::vector<Pg_via_request> steps;
  for (int i = 1; i < layers; ++i) {
    steps.push_back({
        "M" + std::to_string(i), "M" + std::to_string(i + 1), {width, height},
                {width, height},
                i != 1, i + 1 != layers
    });
  }
  return steps;
}
std::array<int64_t, 2> count(const Pg_via_array& via) { return {via.columns, via.rows}; }
}  // namespace

TEST(PowerGridStacks, ArraysAreComparedLikeEveryPairOfTheirCuts) {
  std::mt19937 random(7);
  const auto pick = [&](int64_t lo, int64_t hi) { return std::uniform_int_distribution<int64_t>(lo, hi)(random); };
  int kept = 0, broken = 0;
  for (const std::string rule : {"SPACING .03 LAYER V1 STACK ;", "SPACING .03 LAYER V1 ;", "SPACING .05 CENTERTOCENTER LAYER V1 STACK ;"}) {
    auto t = technology();
    t.cut_layers["V2"].properties["LEF58_SPACING"] = {rule};
    const Pg_cut_rules rules(t, 1000);
    ASSERT_FALSE(rules.empty()) << rule;
    ASSERT_TRUE(rules.bound("V1", "V2"));
    ASSERT_FALSE(rules.bound("V2", "V3"));
    for (int i = 0; i < 3000; ++i) {
      const auto array = [&](const std::string& layer, int64_t size) {
        return Pg_cuts{
            layer, {2 * pick(-60, 60), 2 * pick(-60, 60)},
             {size, size},
             {size + 2 * pick(5, 40), size + 2 * pick(5, 40)},
             {pick(1, 6), pick(1, 6)}
        };
      };
      const auto a = array("V1", 20), b = array("V2", 24);
      const bool expected = each_kept(t, a, b);
      ASSERT_EQ(rules.kept(a, b), expected) << rule << " case " << i;
      ASSERT_EQ(rules.kept(b, a), expected) << rule << " case " << i;
      ++(expected ? kept : broken);
    }
  }
  EXPECT_GT(kept, 300);
  EXPECT_GT(broken, 300);
}
TEST(PowerGridStacks, TheCutsOfAStackLieOverEachOtherOrApart) {
  auto t = technology();
  const auto steps = crossing(400, 400);
  const auto arrays = [&](const Pg_cut_rules& rules, std::span<const Pg_via_request> requests) {
    const auto vias = rules.stack(requests);
    EXPECT_EQ(vias.size(), requests.size());
    for (size_t i = 0; i < vias.size(); ++i) {
      for (size_t j = 0; j < i; ++j) {
        EXPECT_TRUE(each_kept(t, pg_cuts(vias[i]), pg_cuts(vias[j])));
      }
    }
    return vias;
  };
  // Without a rule between the layers every array has as many cuts as fit.
  EXPECT_TRUE(Pg_cut_rules(t, 1000).empty());
  auto vias = arrays(Pg_cut_rules(t, 1000), steps);
  EXPECT_EQ(count(vias[0]), (std::array<int64_t, 2>{10, 10}));
  EXPECT_EQ(count(vias[1]), (std::array<int64_t, 2>{7, 7}));
  // Another net: left to the spacing of the straps.
  t.cut_layers["V2"].properties["LEF58_SPACINGTABLE"] = {"SPACINGTABLE LAYER V1 CUTCLASS ALL ALL .03 .03 ;"};
  EXPECT_TRUE(Pg_cut_rules(t, 1000).empty());
  t.cut_layers["V2"].properties.clear();
  // One cut may sit on another: both arrays take the pitch of the wider one, and an even or an odd number of cuts.
  t.cut_layers["V2"].properties["LEF58_SPACING"] = {"SPACING .03 LAYER V1 STACK ;"};
  EXPECT_FALSE(each_kept(t, pg_cuts(vias[0]), pg_cuts(vias[1])));
  vias = arrays(Pg_cut_rules(t, 1000), steps);
  EXPECT_EQ(vias[0].cut_pitch, vias[1].cut_pitch);
  EXPECT_EQ(vias[0].cut_pitch, (std::array<int64_t, 2>{54, 54}));
  EXPECT_GE(vias[0].columns * vias[0].rows, 49);
  EXPECT_GE(vias[1].columns * vias[1].rows, 42);
  // It may not: the columns or the rows of one lie between those of the other.
  t.cut_layers["V2"].properties["LEF58_SPACING"] = {"SPACING .03 LAYER V1 ;"};
  vias = arrays(Pg_cut_rules(t, 1000), steps);
  EXPECT_GT(vias[0].columns * vias[0].rows, 16);
  EXPECT_GT(vias[1].columns * vias[1].rows, 9);
  // Three layers with two rules.
  t.cut_layers["V3"].properties["LEF58_SPACING"] = {"SPACING .04 LAYER V2 STACK ;"};
  vias = arrays(Pg_cut_rules(t, 1000), crossing(400, 400, 4));
  EXPECT_GT(vias[2].columns * vias[2].rows, 1);
  // A crossing with room for one cut of each layer.
  EXPECT_THROW(arrays(Pg_cut_rules(t, 1000), crossing(30, 30)), Pg_via_no_fit);
  t.cut_layers["V2"].properties["LEF58_SPACING"] = {"SPACING .03 LAYER V1 STACK ;"};
  EXPECT_EQ(count(arrays(Pg_cut_rules(t, 1000), crossing(30, 30))[1]), (std::array<int64_t, 2>{1, 1}));
}
TEST(PowerGridStacks, SpacingCanSkipAnIntermediateLayer) {
  auto t = technology();
  t.cut_layers["V3"].properties["LEF58_SPACING"] = {"SPACING .03 LAYER V1 STACK ;"};
  const Pg_cut_rules rules(t, 1000);
  const auto vias = rules.stack(crossing(400, 400, 4));
  ASSERT_EQ(vias.size(), 3);
  EXPECT_TRUE(each_kept(t, pg_cuts(vias.front()), pg_cuts(vias.back())));
  EXPECT_EQ(count(vias[1]), (std::array<int64_t, 2>{7, 7}));
}
TEST(PowerGridStacks, CachedArraysRespectPitchAndCountLimits) {
  auto t = technology();
  Pg_spaced_stacks stacks(t, 1000);
  auto steps = crossing(400, 400, 2);
  const auto place = [&] {
    std::array<int64_t, 2> centre{200, 200};
    return count(stacks.place("VDD", {0, 0, 400, 400}, centre, [&](auto) { return steps; }).front());
  };
  EXPECT_EQ(place(), (std::array<int64_t, 2>{10, 10}));
  steps[0].least_pitch[0] = 80;
  EXPECT_EQ(place(), (std::array<int64_t, 2>{5, 10}));
  steps[0].most_cuts[1] = 2;
  EXPECT_EQ(place(), (std::array<int64_t, 2>{5, 2}));
}
TEST(PowerGridStacks, AStackMovesOutOfTheWayOfTheCutsPlacedBefore) {
  auto t = technology();
  t.cut_layers["V2"].properties["LEF58_SPACING"] = {"SPACING .015 LAYER V1 STACK ;"};
  Pg_spaced_stacks stacks(t, 1000);
  ASSERT_TRUE(stacks.needed());
  std::map<std::string, std::vector<Pg_cuts>> placed;
  const auto place = [&](const std::string& net, const ph::Rect& at, int lower, int upper) {
    std::array<int64_t, 2> centre{std::llround((at.xl + at.xh) / 2), std::llround((at.yl + at.yh) / 2)};
    const auto middle = centre;
    const auto& vias = stacks.place(net, at, centre, [&](std::array<int64_t, 2> shift) {
      std::vector<Pg_via_request> steps;
      const std::array<int64_t, 2> size{std::llround(at.xh - at.xl) - 2 * std::abs(shift[0]), std::llround(at.yh - at.yl) - 2 * std::abs(shift[1])};
      for (int i = lower; i < upper; ++i) {
        steps.push_back({"M" + std::to_string(i), "M" + std::to_string(i + 1), size, size, i != lower, i + 1 != upper});
      }
      return steps;
    });
    for (const auto& via : vias) {
      const auto cuts = pg_cuts(via, centre);
      for (const auto& box : boxes(cuts)) {
        EXPECT_TRUE(double(box[0]) >= at.xl && double(box[1]) >= at.yl && double(box[2]) <= at.xh && double(box[3]) <= at.yh);
      }
      for (const auto& other : placed[net]) {
        EXPECT_TRUE(each_kept(t, cuts, other)) << net << ' ' << cuts.layer << " at " << centre[0] << ' ' << centre[1];
      }
      placed[net].push_back(cuts);
    }
    return std::array{centre[0] - middle[0], centre[1] - middle[1]};
  };
  using Shift = std::array<int64_t, 2>;
  // A rail with a cut every 40 nm: the cuts above it sit on some of them, wherever the strap crosses.
  EXPECT_EQ(place("VDD", {0, 0, 4000, 30}, 1, 2), (Shift{0, 0}));
  for (int64_t x = 200; x < 3600; x += 371) {
    const auto moved = place("VDD", {double(x), 0, double(x + 130), 30}, 2, 3);
    EXPECT_EQ(moved[1], 0);
    EXPECT_LE(std::abs(moved[0]), 20);
  }
  // Another net does not see them.
  EXPECT_EQ(place("VSS", {211, 0, 341, 30}, 2, 3), (Shift{0, 0}));
  // Next to a single cut there is room beside it.
  place("VDD", {5000, 0, 5030, 30}, 1, 2);
  EXPECT_EQ(place("VDD", {5016, 0, 5070, 30}, 2, 3), (Shift{9, 0}));
  // No room at all: the cut can be neither on the one below nor far enough from it.
  place("VDD", {6000, 0, 6020, 20}, 1, 2);
  EXPECT_THROW(place("VDD", {6010, 0, 6036, 26}, 2, 3), Pg_via_no_fit);
}
TEST(PowerGridStacks, ARuleAgainstAnUnknownLayerStopsOnlyTheStacksOfItsLayer) {
  auto t = technology();
  t.cut_layers["V2"].qualified_spacing.push_back(ph::Cut_spacing{.distance = .04, .other_layer = "V9"});
  const Pg_cut_rules rules(t, 1000);
  EXPECT_FALSE(rules.empty());
  EXPECT_NO_THROW(rules.stack(crossing(400, 400, 2)));
  try {
    rules.stack(crossing(400, 400));
    FAIL();
  } catch (const std::invalid_argument& e) {
    EXPECT_NE(std::string(e.what()).find("V9"), std::string::npos) << e.what();
    EXPECT_EQ(dynamic_cast<const Pg_via_no_fit*>(&e), nullptr);
  }
  // From the cut to a metal: another rule, which the import lists.
  t.cut_layers["V2"].qualified_spacing.back().other_layer = "M1";
  EXPECT_TRUE(Pg_cut_rules(t, 1000).empty());
}
}  // namespace livehd::placement
