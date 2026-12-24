// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "and_table.hpp"

#include <algorithm>

#include "gtest/gtest.h"

namespace livehd::xag {
namespace {
constexpr auto a = And_table::variable[0], b = And_table::variable[1], c = And_table::variable[2], d = And_table::variable[3];
constexpr uint16_t f(uint32_t value) { return static_cast<uint16_t>(value); }
}  // namespace

TEST(And_table, KnowsTheSmallestTrees) {
  const auto& table = And_table::get();
  EXPECT_EQ(table.cost(0), 0U);
  EXPECT_EQ(table.cost(0xFFFF), 0U);
  for (const auto x : And_table::variable) {
    EXPECT_EQ(table.cost(x), 0U);
    EXPECT_EQ(table.cost(f(~x)), 0U);
  }
  EXPECT_EQ(table.cost(f(a & b)), 1U);
  EXPECT_EQ(table.cost(f(a | ~d)), 1U);
  EXPECT_EQ(table.cost(f(a ^ b)), 3U);
  EXPECT_EQ(table.cost(f((a & b) | (~a & c))), 3U);       // a multiplexer
  EXPECT_EQ(table.cost(f((a & b) | (c & (a | b)))), 4U);  // a majority
  EXPECT_EQ(table.cost(f(a & b & c & d)), 3U);
  EXPECT_EQ(table.cost(f(a ^ b ^ c ^ d)), 9U);
}

TEST(And_table, EverySplitGivesItsFunction) {
  const auto& table = And_table::get();
  for (uint32_t normal = 0; normal < 0x10000; normal += 2) {
    const auto cost = table.cost(f(normal));
    const auto splits = table.splits(f(normal));
    ASSERT_EQ(splits.empty(), cost == 0) << normal;
    ASSERT_LE(splits.size(), size_t{And_table::max_splits});
    for (size_t i = 0; i < splits.size(); ++i) {
      const auto& s = splits[i];
      ASSERT_EQ(And_table::normal(s.value()), normal);
      ASSERT_LT(table.cost(s.a), cost) << normal;
      ASSERT_LT(table.cost(s.b), cost) << normal;
      const auto whole = table.cost(s.a) + table.cost(s.b) + (s.exclusive ? 3 : 1);
      ASSERT_TRUE(whole == cost || (i > 0 && whole == cost + 1)) << normal;
      ASSERT_EQ(std::ranges::count(splits, s), 1) << normal;
    }
  }
}

// A gate that exists for any part of a function must be found, not only for the part that the search met first.
TEST(And_table, KeepsTheVariantsOfSymmetricFunctions) {
  const auto has = [](uint32_t x, uint32_t y) {
    const auto splits = And_table::get().splits(f(x & y));
    return std::ranges::any_of(splits, [&](const And_table::Split& s) { return !s.exclusive && ((s.a == x && s.b == y) || (s.a == y && s.b == x)); });
  };
  EXPECT_TRUE(has(a, b & c) && has(b, a & c) && has(c, a & b));
  EXPECT_TRUE(has(b, c & d) && has(c, b & d) && has(d, b & c));
  EXPECT_TRUE(has(a, b & c & d) && has(b, a & c & d) && has(c, a & b & d) && has(d, a & b & c));
  EXPECT_TRUE(has(a & b, c & d) && has(a & c, b & d) && has(a & d, b & c));
}
}  // namespace livehd::xag
