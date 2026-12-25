// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "color_groups.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace livehd::bsyn {
namespace {
using Groups = std::vector<std::vector<uint32_t>>;

TEST(Color_groups, TheMostBitsInCommonForTheSizeGoFirst) {
  const std::vector<size_t> sizes{100, 100, 100, 1000};
  // 0 and 1 read the same word. 2 reads a little of what 0 computes. 3 has more in common with 2, but it is large.
  const std::vector<Color_net> nets{
      {.bits = 32, .colors = {0, 1}},
      { .bits = 4, .colors = {2, 0}},
      { .bits = 8, .colors = {2, 3}}
  };
  EXPECT_EQ(group_colors(sizes, nets, 200), (Groups{{0, 1}}));
  EXPECT_EQ(group_colors(sizes, nets, 300), (Groups{{0, 1, 2}}));
  EXPECT_EQ(group_colors(sizes, nets, 1300), (Groups{{0, 1, 2, 3}}));
  EXPECT_EQ(group_colors(sizes, nets, 199), Groups{});
  // Without room for the large one next to the group of 2, that pair still fits when 2 is free.
  EXPECT_EQ(group_colors(sizes, std::vector<Color_net>{nets[0], nets[2]}, 1100), (Groups{{0, 1}, {2, 3}}));
}

TEST(Color_groups, ASignalWithManyReadersSaysLittleAboutAnyTwo) {
  const std::vector<size_t> sizes(6, 10);
  // Each of the first four has 3 bits in common with the others together, and 2 bits with its partner.
  const std::vector<Color_net> nets{
      {.bits = 3, .colors = {0, 1, 2, 3}},
      {.bits = 2,       .colors = {0, 2}},
      {.bits = 2,       .colors = {1, 3}},
      {.bits = 1,          .colors = {4}}
  };
  EXPECT_EQ(group_colors(sizes, nets, 20), (Groups{{0, 2}, {1, 3}}));
  EXPECT_EQ(group_colors(sizes, nets, 40), (Groups{{0, 1, 2, 3}}));
}

TEST(Color_groups, GroupsGrowEvenly) {
  // A chain of equal links: pairs form before one of them takes the whole chain.
  const std::vector<size_t> sizes(8, 10);
  std::vector<Color_net> nets;
  for (uint32_t i = 0; i + 1 < sizes.size(); ++i) {
    nets.push_back({.bits = 8, .colors = {i, i + 1}});
  }
  EXPECT_EQ(group_colors(sizes, nets, 40), (Groups{{0, 1, 2, 3}, {4, 5, 6, 7}}));
}
}  // namespace
}  // namespace livehd::bsyn
