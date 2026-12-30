// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tie_groups.hpp"

#include <algorithm>
#include <random>
#include <set>

#include "gtest/gtest.h"
namespace p = livehd::placement;
namespace {
using Groups = std::vector<std::vector<size_t>>;
// The inputs of every group as places, in an order that does not depend on the indices.
std::set<std::vector<std::pair<double, double>>> places(const std::vector<p::Constant_input>& inputs, const Groups& groups) {
  std::set<std::vector<std::pair<double, double>>> out;
  for (const auto& group : groups) {
    std::vector<std::pair<double, double>> members;
    for (size_t i : group) {
      members.emplace_back(inputs[i].x, inputs[i].y);
    }
    out.insert(std::move(members));
  }
  return out;
}
TEST(TieGroups, OnlyNeighboursOnOneBlockOrInTheCoreShare) {
  const std::vector<p::Constant_input> inputs{
      {"", 0, 0, "", false},
      {"a", 1, 1},
      {"b", 1, 1},
      {"a", 1, 2},
      {"", 1, 3},
      {"a", 1, 11},
      {"", 0, 0, "", false},
      {"", 9, 1},
      {"", 1, 11}
  };
  EXPECT_EQ(p::share_tie_cells(inputs, 10, 8), (Groups{
                                                   {0},
                                                   {6},
                                                   {7, 4},
                                                   {8},
                                                   {1, 3},
                                                   {5},
                                                   {2}
  }));
}
TEST(TieGroups, ACrowdedSquareIsSharedEvenly) {
  std::vector<p::Constant_input> inputs;
  for (int i = 0; i < 17; ++i) {
    inputs.push_back({"a", 0, i * .5});
  }
  const auto groups = p::share_tie_cells(inputs, 10, 16);
  ASSERT_EQ(groups.size(), 2);
  EXPECT_EQ(groups[0].size(), 8);
  EXPECT_EQ(groups[1].size(), 9);
  EXPECT_LT(inputs[groups[0].back()].y, inputs[groups[1].front()].y);
}
TEST(TieGroups, GroupsDependNeitherOnTheOrderNorOnDistantInputs) {
  std::vector<p::Constant_input> inputs;
  for (int i = 0; i < 300; ++i) {
    inputs.push_back({"a", i % 2 ? 0. : 40., i * .3});
  }
  const auto expected = places(inputs, p::share_tie_cells(inputs, 10, 6));
  std::mt19937 random(7);
  auto shuffled = inputs;
  std::ranges::shuffle(shuffled, random);
  EXPECT_EQ(places(shuffled, p::share_tie_cells(shuffled, 10, 6)), expected);
  // Without one input only the groups of its square change.
  const auto gone = inputs[100];
  inputs.erase(inputs.begin() + 100);
  for (const auto& group : places(inputs, p::share_tie_cells(inputs, 10, 6))) {
    if (!expected.contains(group)) {
      EXPECT_EQ(int(group.front().first / 10), int(gone.x / 10));
      EXPECT_EQ(int(group.front().second / 10), int(gone.y / 10));
    }
  }
}
TEST(TieGroups, NamesOrderTheInputsAtOnePlace) {
  std::vector<p::Constant_input> inputs;
  for (int i = 0; i < 20; ++i) {
    inputs.push_back({"a", 5, 5, "D" + std::to_string(i)});
  }
  const auto names = [](const std::vector<p::Constant_input>& all) {
    std::vector<std::vector<std::string>> out;
    for (const auto& group : p::share_tie_cells(all, 10, 6)) {
      auto& pins = out.emplace_back();
      for (size_t i : group) {
        pins.push_back(all[i].pin);
      }
    }
    return out;
  };
  const auto expected = names(inputs);
  ASSERT_EQ(expected.size(), 4);
  std::ranges::reverse(inputs);
  EXPECT_EQ(names(inputs), expected);
}
TEST(TieGroups, RejectsAnEmptyWindow) {
  const std::vector<p::Constant_input> inputs{
      {"a", 1, 1}
  };
  EXPECT_THROW((void)p::share_tie_cells(inputs, 0, 8), std::invalid_argument);
  EXPECT_THROW((void)p::share_tie_cells(inputs, 10, 0), std::invalid_argument);
}
}  // namespace
