// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tree_stages.hpp"

#include <algorithm>
#include <functional>
#include <map>

#include "gtest/gtest.h"

namespace {
using livehd::tmap::place_stages;
using livehd::tmap::Tree_part;
using livehd::tmap::Tree_shape;

Tree_part of(uint32_t loads, uint32_t kept = 0) {
  Tree_part part;
  part.uses.resize(loads);
  for (uint32_t u = 0; u < kept; ++u) {
    part.uses[u].kept = true;
  }
  return part;
}

// A tree as built: how many stages it has, the loads of its fullest wires, and how many stages away the loads are.
struct Built {
  size_t stages = 0;
  uint64_t root = 0, widest = 0;  // loads of the driver, of a stage
  std::map<uint32_t, size_t> depth;
};

Built built(const std::vector<Tree_part>& parts) {
  Built result;
  // Of the wire that drives a pin of a part: its loads, a port with those behind it.
  std::function<uint64_t(uint32_t, uint32_t, uint32_t)> wire = [&](uint32_t p, uint32_t stage, uint32_t depth) {
    const auto& part = parts[p];
    uint64_t loads = 0;
    for (const auto& use : part.uses) {
      if (use.stage != stage) {
        continue;
      }
      if (use.part != Tree_part::none) {
        loads += wire(use.part, Tree_part::none, depth);
        continue;
      }
      loads += use.weight;
      result.depth[depth] += use.weight;
    }
    for (uint32_t s = 0; s < part.stages.size(); ++s) {
      if (part.stages[s] == stage) {
        ++loads;
        ++result.stages;
        result.widest = std::max(result.widest, wire(p, s, depth + 1));
      }
    }
    return loads;
  };
  result.root = wire(0, Tree_part::none, 0);
  return result;
}

TEST(TreeStages, OneModuleGetsTheTreeOfThePlan) {
  std::vector<Tree_part> parts{of(50, 2)};
  EXPECT_EQ(place_stages(parts, {.branch = 5, .levels = 2}), 4u);
  const auto tree = built(parts);
  EXPECT_EQ(tree.stages, 12u);  // 10 with the loads, 2 in front of them
  EXPECT_EQ(tree.root, 4u);     // and the kept loads
  EXPECT_EQ(tree.widest, 5u);
  EXPECT_EQ(tree.depth, (std::map<uint32_t, size_t>{
                            {0,  2},
                            {2, 48}
  }));
}

TEST(TreeStages, SmallModulesShareAStage) {
  // Twelve modules with three loads each. Stages of six in front of pairs of them, not one in every module.
  std::vector<Tree_part> parts{of(12)};
  for (uint32_t i = 0; i < 12; ++i) {
    parts[0].uses[i].part = i + 1;
    parts.push_back(of(3));
  }
  EXPECT_EQ(place_stages(parts, {.branch = 6, .levels = 1}), 6u);
  const auto tree = built(parts);
  EXPECT_EQ(tree.stages, 6u);
  EXPECT_EQ(tree.widest, 6u);
  EXPECT_EQ(tree.depth, (std::map<uint32_t, size_t>{
                            {1, 36}
  }));
  EXPECT_TRUE(std::ranges::all_of(parts, [&](const Tree_part& part) { return &part == &parts[0] || part.stages.empty(); }));
}

TEST(TreeStages, ALargeModuleHasItsOwnStages) {
  // Its port is one load for each of them. All loads are equally far from the driver, whatever their module.
  std::vector<Tree_part> parts{of(6), of(17)};
  parts[0].uses[0].part = 1;
  EXPECT_EQ(place_stages(parts, {.branch = 5, .levels = 2}), 1u);
  const auto tree = built(parts);
  EXPECT_EQ(parts[1].stages.size(), 4u);
  EXPECT_EQ(tree.stages, 6u);  // one for the loads outside, and one for all five
  EXPECT_LE(tree.widest, 5u);
  EXPECT_EQ(tree.depth, (std::map<uint32_t, size_t>{
                            {2, 22}
  }));
}

TEST(TreeStages, AKeptLoadBringsTheDriverToItsModule) {
  // The wire of the driver reaches the kept load through the port. So the other loads of the module need a stage in there.
  std::vector<Tree_part> parts{of(5), of(7, 1)};
  parts[0].uses[4].part = 1;
  EXPECT_EQ(place_stages(parts, {.branch = 8, .levels = 1}), 3u);
  const auto tree = built(parts);
  EXPECT_FALSE(parts[1].uses[1].kept);
  EXPECT_EQ(parts[1].stages.size(), 1u);
  EXPECT_EQ(parts[0].uses[4].stage, Tree_part::none);
  EXPECT_EQ(tree.stages, 2u);
  EXPECT_EQ(tree.root, 3u);
  EXPECT_EQ(tree.depth, (std::map<uint32_t, size_t>{
                            {0,  1},
                            {1, 10}
  }));
}

TEST(TreeStages, AnIsolatingStageTakesAllBranches) {
  std::vector<Tree_part> parts{of(41, 1)};
  EXPECT_EQ(place_stages(parts, {.branch = 5, .levels = 1, .isolated = 10}), 2u);
  const auto tree = built(parts);
  EXPECT_EQ(tree.stages, 9u);
  EXPECT_EQ(tree.widest, 8u);
  EXPECT_EQ(tree.depth, (std::map<uint32_t, size_t>{
                            {0,  1},
                            {2, 40}
  }));
}

TEST(TreeStages, NothingIsBuiltInFrontOfOneLoad) {
  std::vector<Tree_part> parts{of(7)};
  EXPECT_EQ(place_stages(parts, {.branch = 6, .levels = 2}), 1u);
  EXPECT_EQ(built(parts).stages, 3u);
  parts = {of(2), of(1), of(9)};  // the only load of a module goes on the driver, next to the two stages of the other one
  parts[0].uses[0].part = 1;
  parts[0].uses[1].part = 2;
  EXPECT_EQ(place_stages(parts, {.branch = 8, .levels = 1}), 3u);
  EXPECT_TRUE(parts[0].stages.empty());
  EXPECT_TRUE(parts[1].stages.empty());
  EXPECT_EQ(parts[2].stages.size(), 2u);
}

TEST(TreeStages, WiringWithSeveralLoadsStaysTogether) {
  // The loads behind a bus cannot be split. Two groups of four and one of seven still fit two stages of eight.
  std::vector<Tree_part> parts{of(3)};
  parts[0].uses[0].weight = 4;
  parts[0].uses[1].weight = 7;
  parts[0].uses[2].weight = 4;
  EXPECT_EQ(place_stages(parts, {.branch = 8, .levels = 1}), 2u);
  EXPECT_EQ(built(parts).widest, 8u);
  EXPECT_EQ(place_stages(parts, {.branch = 8, .levels = 1}), 2u);  // again, from the same parts
  EXPECT_EQ(built(parts).stages, 2u);
}

}  // namespace
