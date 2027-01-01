// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "color_density.hpp"

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
using Colors = std::vector<Density_color>;
using Nets = std::map<std::vector<int>, unsigned>;

TEST(ColorDensity, PredictOnBoundedColorSamplesWithoutMovingChunkBoundaries) {
  EXPECT_EQ(density_sample_size(0), 0u);
  EXPECT_EQ(density_sample_size(1), 1u);
  EXPECT_EQ(density_sample_size(100), 10u);
  EXPECT_EQ(density_sample_size(100000), 64u);
  const Colors colors{
      {"busy", "A", 1250, 600, .75, 1.1},
      {"free", "A",  900, 200,  .5, .35},
      {   "x", "B", 3000, 300,  .4,  .8},
      {   "y", "B", 4000, 600,  .6,  .8}
  };
  const auto groups = density_groups(colors, {
                                                 {{0, 1}, 1}
  });
  const std::vector<double> load{1.1, .35, .8, .8};
  const auto prediction = predict_density(colors, groups, load);
  ASSERT_EQ(prediction.targets.size(), 2u);
  EXPECT_EQ(prediction.targets, predict_density(colors, groups, load).targets);
  EXPECT_GT(prediction.step.at("A"), 0.);
  EXPECT_EQ(prediction.step.at("B"), 0.);
  EXPECT_LT(prediction.targets.at("busy"), .75);
  EXPECT_GT(prediction.targets.at("free"), .5);
  EXPECT_NEAR(600 / prediction.targets.at("busy") + 200 / prediction.targets.at("free"), 1200, 1e-9);
  EXPECT_TRUE(predict_density(colors, groups, {}).targets.empty());
}

TEST(ColorDensity, SamplesNeedTwoThousandConnectedCellsInOneHome) {
  const Colors colors{
      {"a", "A", 1100, 100, .5, 1},
      {"b", "A", 600},
      {"c", "A", 300},
      {"isolated", "A", 1999},
      {"other", "B", 1200},
      {"macro", "A", 0}
  };
  const Nets nets{
      {{0, 1},   1},
      {{1, 2},   1},
      {{0, 4}, 100},
      {{0, 5}, 100},
      {{3, 5}, 100}
  };
  const auto groups = density_groups(colors, nets);
  ASSERT_EQ(groups.size(), 1u);
  EXPECT_EQ(groups[0].colors, (std::vector<int>{0, 1, 2}));
  EXPECT_EQ(groups[0].cells, 2000u);
  EXPECT_DOUBLE_EQ(groups[0].pressure, .55);
}

TEST(ColorDensity, DiscountFanoutAndBreakTiesByName) {
  const Colors colors{
      {"a", "A", 1000},
      {"d", "A", 1000},
      {"b", "A", 1000},
      {"c", "A", 1000}
  };
  // B and D tie on their direct signals to A. B wins by name even
  // though it appears later in the input and the shared signal.
  const Nets nets{
      {      {0, 1}, 2},
      {      {0, 2}, 2},
      {{0, 1, 2, 3}, 3},
      {      {1, 3}, 3}
  };
  const auto groups = density_groups(colors, nets);
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0].colors, (std::vector<int>{0, 2}));
  EXPECT_EQ(groups[1].colors, (std::vector<int>{3, 1}));
}

TEST(ColorDensity, StrongPairOutweighsMoreHighFanoutSignals) {
  const Colors colors{
      {"a", "A", 1000},
      {"b", "A", 1000},
      {"c", "A", 1000},
      {"d", "A", 1000}
  };
  const Nets nets{
      {{0, 1, 3}, 9},
      {   {0, 2}, 5},
      {   {1, 3}, 1}
  };
  const auto groups = density_groups(colors, nets);
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0].colors, (std::vector<int>{0, 2}));
  EXPECT_EQ(groups[1].colors, (std::vector<int>{1, 3}));
}

TEST(ColorDensity, SmallRemainderJoinsStrongestNeighbor) {
  const Colors colors{
      { "left", "A", 2500},
      {"right", "A", 2000},
      {    "a", "A", 1300},
      {    "b", "A",  100}
  };
  const Nets nets{
      {{0, 2}, 4},
      {{2, 3}, 1},
      {{1, 2}, 3},
      {{1, 3}, 2}
  };
  const auto groups = density_groups(colors, nets);
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0].colors, (std::vector<int>{0}));
  EXPECT_EQ(groups[1].colors, (std::vector<int>{1, 2, 3}));
  EXPECT_EQ(groups[1].cells, 3400u);
}

TEST(ColorDensity, HomeConservationAndOptionalBoundaryMove) {
  const Colors colors{
      { "hot", "A", 2000, 300, .3, 1},
      {"cold", "B", 2000, 900, .9, 0}
  };
  const auto groups = density_groups(colors, {});
  EXPECT_TRUE(density_proposal(colors, groups, false).empty());
  const auto proposal = density_proposal(colors, groups, true);
  ASSERT_EQ(proposal.size(), 2u);
  EXPECT_NEAR(300 / proposal.at("hot"), 1050, 1e-9);
  EXPECT_NEAR(900 / proposal.at("cold"), 950, 1e-9);
}

TEST(ColorDensity, RoutePressureBoundsHowMuchSpaceTheQuieterGroupCanRelease) {
  const Colors colors{
      {  "hot", "A", 2000, 500, .5, 1.1},
      {"quiet", "A", 2000, 800, .8, .98}
  };
  const auto groups = density_groups(colors, {});
  const auto proposal = density_proposal(colors, groups, false, .05);
  // Only 2% left locally despite the lower pressure and a 5% limit.
  EXPECT_NEAR(800 / proposal.at("quiet"), 980, 1e-9);
  EXPECT_NEAR(500 / proposal.at("hot"), 1020, 1e-9);
  const auto small = density_proposal(colors, groups, false, .01);
  EXPECT_NEAR(800 / small.at("quiet"), 990, 1e-9);
  EXPECT_NEAR(500 / small.at("hot"), 1010, 1e-9);
}

TEST(ColorDensity, GroupScalesAllMembersTogetherAndRespectsHeadroom) {
  const Colors colors{
      {"a", "A", 1200, 240,  .6,  1},
      {"b", "A",  800, 300,  .5,  1},
      {"c", "A", 4000, 495, .99,  0},
      {"d", "B", 5000, 700,  .5, .3}
  };
  const auto groups = density_groups(colors, {
                                                 {{0, 1}, 1}
  });
  const auto proposal = density_proposal(colors, groups, false);
  ASSERT_EQ(proposal.size(), 3u);
  EXPECT_NEAR(.6 / proposal.at("a"), 1.005, 1e-12);
  EXPECT_NEAR(.5 / proposal.at("b"), 1.005, 1e-12);
  EXPECT_LT(proposal.at("c"), 1);
  EXPECT_NEAR(240 / proposal.at("a") + 300 / proposal.at("b") + 495 / proposal.at("c"), 1500, 1e-9);
}

TEST(ColorDensity, NoShiftForNoiseOrNoDonor) {
  Colors colors{
      {"a", "A", 2000, 300, .7, .504},
      {"b", "A", 2000, 900, .5,   .5}
  };
  EXPECT_TRUE(density_proposal(colors, density_groups(colors, {}), false).empty());
  colors[0].pressure = 1;
  colors[1].density = 1;
  EXPECT_TRUE(density_proposal(colors, density_groups(colors, {}), false).empty());
}
}  // namespace
}  // namespace livehd::placement
