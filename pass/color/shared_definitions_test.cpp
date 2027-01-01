// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "shared_definitions.hpp"

#include <vector>

#include "gtest/gtest.h"

namespace {
using livehd::color::dissolve_cheap;
using livehd::color::Shared_definition;

constexpr bool kKept = true, kOptional = true;

std::vector<bool> kept(const std::vector<Shared_definition>& definitions) {
  std::vector<bool> out;
  for (const auto& d : definitions) {
    out.push_back(d.kept);
  }
  return out;
}

TEST(Shared_definitions, TheCostIsTheLogicOfTheExtraCopies) {
  // Eight lanes hold two arrays each. The lanes are alike and stay one: their copies would double the design. The array has 16
  // instances, but a copy in each place of the one lane is all it takes.
  enum { top, lane, array };
  std::vector<Shared_definition> d(3);
  d[top] = {.size = 8192, .instances = {{lane, 8}}, .kept = kKept};
  d[lane] = {.size = 4096, .instances = {{array, 2}}, .kept = kKept, .optional = kOptional};
  d[array] = {.size = 512, .kept = kKept, .optional = kOptional};
  EXPECT_EQ(dissolve_cheap(d, 10), 1U);
  EXPECT_EQ(kept(d), (std::vector<bool>{true, true, false}));
}

TEST(Shared_definitions, TheCheapestGoFirstUpToTheLimit) {
  // Copies of `a` add 1024 to a design of about 17000, those of `b` 512, and those of `c` 1536.
  std::vector<Shared_definition> d(4);
  d[0] = {
      .size = 16384, .instances = {{1, 5}, {2, 3}, {3, 4}},
           .kept = kKept
  };
  d[1] = {.size = 256, .kept = kKept, .optional = kOptional};
  d[2] = {.size = 256, .kept = kKept, .optional = kOptional};
  d[3] = {.size = 512, .kept = kKept, .optional = kOptional};
  auto some = d;
  EXPECT_EQ(dissolve_cheap(some, 10), 2U);
  EXPECT_EQ(kept(some), (std::vector<bool>{true, false, false, true}));
  auto none = d;
  EXPECT_EQ(dissolve_cheap(none, 0), 0U);
  auto all = d;
  EXPECT_EQ(dissolve_cheap(all, 20), 3U);
}

TEST(Shared_definitions, ADissolvedHolderBringsMorePlacesForWhatItHolds) {
  // Alone, `inner` has one place in `outer`. Once `outer` dissolves into its 9 places, it has nine.
  std::vector<Shared_definition> d(3);
  d[0] = {.size = 65536, .instances = {{1, 9}}, .kept = kKept};
  d[1] = {.size = 64, .instances = {{2, 1}}, .kept = kKept, .optional = kOptional};
  d[2] = {.size = 1024, .kept = kKept};  // not optional
  EXPECT_EQ(dissolve_cheap(d, 10), 1U);
  EXPECT_EQ(kept(d), (std::vector<bool>{true, false, true}));
  // The first one to go is free here, and then the other one costs eight copies of itself with it: more than the limit.
  d[1].kept = d[2].optional = true;
  EXPECT_EQ(dissolve_cheap(d, 10), 1U);
  EXPECT_EQ(kept(d), (std::vector<bool>{true, true, false}));
}

TEST(Shared_definitions, ASmallEditKeepsTheChoice) {
  for (const uint64_t size : {4100, 4350, 4700}) {
    std::vector<Shared_definition> d(2);
    d[0] = {.size = 40960, .instances = {{1, 2}}, .kept = kKept};
    d[1] = {.size = size, .kept = kKept, .optional = kOptional};
    EXPECT_EQ(dissolve_cheap(d, 10), 1U) << size;
  }
}

TEST(Shared_definitions, BankWrappersExposeInputsButComputeBlocksStayShared) {
  enum { top, bank, compute, ram };
  std::vector<Shared_definition> d(4);
  d[top] = {
      .size = 4096, .instances = {{bank, 8}, {compute, 8}},
           .kept = kKept
  };
  d[bank] = {.size = 512, .instances = {{ram, 2}}, .kept = kKept, .optional = kOptional};
  d[compute] = {.size = 4096, .kept = kKept, .optional = kOptional, .ram_cells = 1};
  d[ram] = {.size = 256, .ram_cells = 1};
  EXPECT_EQ(dissolve_cheap(d, 0), 0U);
  EXPECT_EQ(dissolve_cheap(d, 0, 512), 1U);
  EXPECT_EQ(kept(d), (std::vector<bool>{true, false, true, false}));
}

TEST(Shared_definitions, ALargeCountDoesNotOverflow) {
  std::vector<Shared_definition> d(2);
  d[0] = {.size = 100, .instances = {{1, UINT64_MAX / 2}}, .kept = kKept};
  d[1] = {.size = 1U << 20U, .kept = kKept, .optional = kOptional};
  EXPECT_EQ(dissolve_cheap(d, 100), 0U);
}

TEST(Shared_definitions, TheBudgetIncludesTheLastPartialHundred) {
  std::vector<Shared_definition> d(2);
  d[0] = {.size = 64, .instances = {{1, 2}}, .kept = kKept};
  d[1] = {.size = 7, .kept = kKept, .optional = kOptional};
  EXPECT_EQ(dissolve_cheap(d, 9), 0U);
  EXPECT_EQ(dissolve_cheap(d, 10), 1U);
}

}  // namespace
