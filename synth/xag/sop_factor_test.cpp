// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sop_factor.hpp"

#include <algorithm>
#include <bit>
#include <random>
#include <string>

#include "gtest/gtest.h"

namespace livehd::xag {
namespace {
bool holds(const Cube& cube, uint32_t x) { return (cube.ones & ~x) == 0 && (cube.zeros & x) == 0; }

Truth_table table_of(const std::vector<Cube>& cover, uint32_t inputs) {
  Truth_table out(inputs);
  for (uint32_t x = 0; x < (1U << inputs); ++x) {
    out.set(x, std::ranges::any_of(cover, [&](const Cube& cube) { return holds(cube, x); }));
  }
  return out;
}

// About one assignment in `rare` is 1.
Truth_table random_table(uint32_t inputs, uint32_t rare, std::mt19937& random) {
  Truth_table out(inputs);
  for (uint32_t x = 0; x < (1U << inputs); ++x) {
    out.set(x, random() % rare == 0);
  }
  return out;
}

struct Cone {
  Xag graph;
  std::vector<Id> leaves;
  explicit Cone(uint32_t inputs) {
    for (uint32_t i = 0; i < inputs; ++i) {
      leaves.push_back(graph.input("i" + std::to_string(i)).id);
    }
  }
  Truth_table table(Xsignal root) {
    Budget work{unlimited_work};
    return basis_function(graph, root, leaves, {}, work).table;
  }
};
const auto no_gate = [](Id) { return false; };
const auto every_gate = [](Id) { return true; };
}  // namespace

TEST(Sop_factor, CoversNeedEveryProductAndEveryLiteral) {
  std::mt19937 random(1);
  for (uint32_t inputs = 1; inputs <= 9; ++inputs) {
    for (const uint32_t rare : {2U, 9U}) {
      const auto table = random_table(inputs, rare, random);
      Budget work{unlimited_work};
      const auto cover = irredundant_cover(table, 1000, work);
      ASSERT_TRUE(cover);
      ASSERT_EQ(table_of(*cover, inputs), table);
      if (inputs > 6) {
        continue;
      }
      for (size_t i = 0; i < cover->size(); ++i) {
        auto fewer = *cover;
        fewer.erase(fewer.begin() + static_cast<ptrdiff_t>(i));
        EXPECT_NE(table_of(fewer, inputs), table);
        for (uint32_t bit = 0; bit < inputs; ++bit) {
          auto wider = *cover;
          const auto keep = static_cast<uint16_t>(~(1U << bit));
          wider[i].ones &= keep;
          wider[i].zeros &= keep;
          if (wider[i] != (*cover)[i]) {
            EXPECT_NE(table_of(wider, inputs), table);
          }
        }
      }
    }
  }
}

TEST(Sop_factor, ConstantsAndLimits) {
  Budget work{unlimited_work};
  EXPECT_EQ(irredundant_cover(Truth_table(4), 10, work), std::vector<Cube>{});
  EXPECT_EQ(irredundant_cover(Truth_table(8, true), 10, work), std::vector<Cube>{Cube{}});
  Truth_table parity(8);
  for (uint32_t x = 0; x < 256; ++x) {
    parity.set(x, std::popcount(x) % 2 == 1);
  }
  EXPECT_EQ(irredundant_cover(parity, 128, work)->size(), 128U);
  EXPECT_FALSE(irredundant_cover(parity, 127, work));
  Truth_table xor2(2);
  xor2.set(1, true);
  xor2.set(2, true);
  EXPECT_FALSE(irredundant_cover(xor2, 1, work));
  EXPECT_FALSE(irredundant_cover(Truth_table(3, true), 0, work));
  EXPECT_EQ(irredundant_cover(Truth_table(3), 0, work), std::vector<Cube>{});
  EXPECT_FALSE(irredundant_cover(parity, 100, work));
  Budget little{20};
  EXPECT_FALSE(irredundant_cover(parity, 128, little));
  EXPECT_FALSE(irredundant_cover(Truth_table(13), 10, work));
}

TEST(Sop_factor, FactoredGatesHaveTheFunctionOfTheCover) {
  std::mt19937 random(2);
  for (uint32_t inputs = 1; inputs <= 8; ++inputs) {
    for (uint32_t trial = 0; trial < 8; ++trial) {
      const auto table = random_table(inputs, 2 + trial, random);
      Budget work{unlimited_work};
      const auto cover = irredundant_cover(table, 1000, work);
      ASSERT_TRUE(cover);
      Cone cone(inputs);
      EXPECT_EQ(cone.table(build_factored(cone.graph, *cover, cone.leaves, no_gate)), table);
      EXPECT_EQ(cone.table(build_factored(cone.graph, *cover, cone.leaves, every_gate)), table);
    }
  }
}

TEST(Sop_factor, TakesCommonLiteralsAndSumsOut) {
  // (a | b) & (c | d) & !e: four products of three literals.
  Cone cone(5);
  const std::vector<Cube> cover{
      {0b00101, 0b10000},
      {0b01001, 0b10000},
      {0b00110, 0b10000},
      {0b01010, 0b10000}
  };
  const auto before = cone.graph.size();
  EXPECT_EQ(cone.table(build_factored(cone.graph, cover, cone.leaves, no_gate)), table_of(cover, 5));
  EXPECT_EQ(cone.graph.size() - before, 4U);
}

TEST(Sop_factor, AWideAndEndsAChainThatIsThere) {
  Cone cone(6);
  auto chain = Xsignal{cone.leaves[0]};
  for (uint32_t i = 1; i < 5; ++i) {
    chain = cone.graph.land(chain, {cone.leaves[i]});
  }
  const auto before = cone.graph.size();
  const std::vector<Cube> all{
      {0b111111, 0}
  };
  EXPECT_EQ(build_factored(cone.graph, all, cone.leaves, every_gate), cone.graph.land(chain, {cone.leaves[5]}));
  EXPECT_EQ(cone.graph.size() - before, 1U);
}
}  // namespace livehd::xag
