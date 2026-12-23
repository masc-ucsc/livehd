// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "decomposition.hpp"

#include "gtest/gtest.h"

namespace livehd::xag {
namespace {
void check_composition(const Truth_table& source, const Decomposition& d) {
  ASSERT_EQ(d.status, Status::feasible);
  std::vector<bool> image(1U << d.top.inputs);
  for (uint32_t x = 0; x < (1U << source.inputs); ++x) {
    uint32_t bound = 0, top = 0;
    for (uint32_t i = 0; i < d.bound.size(); ++i) {
      bound |= ((x >> d.bound[i]) & 1) << i;
    }
    for (uint32_t i = 0; i < d.divisors.size(); ++i) {
      top |= uint32_t{d.divisors[i].get(bound)} << i;
    }
    for (uint32_t i = 0; i < d.free.size(); ++i) {
      top |= ((x >> d.free[i]) & 1) << (d.divisors.size() + i);
    }
    EXPECT_EQ(d.top.get(top), source.get(x)) << x;
    image[top] = true;
  }
  ASSERT_EQ(d.top_care.inputs, d.top.inputs);
  for (uint32_t x = 0; x < image.size(); ++x) {
    EXPECT_EQ(d.top_care.get(x), image[x]) << x;
  }
}
}  // namespace

TEST(Decomposition, ExhaustiveThreeInputFunctionsAndAllProperPartitions) {
  for (uint32_t bits = 0; bits < 256; ++bits) {
    Truth_table table(3);
    table.words[0] = bits;
    for (uint32_t mask = 1; mask < 7; ++mask) {
      Budget work{100000};
      const auto d = decompose_function(table, mask, 3, work);
      ASSERT_FALSE(work.exhausted);
      if (d.status == Status::feasible) {
        check_composition(table, d);
      } else {
        EXPECT_EQ(d.status, Status::unsupported);
      }
    }
  }
}

TEST(Decomposition, CreatesMultipleCodeBitsAndRejectsTooSmallAnInterface) {
  // Four bound assignments select cofactors 0, r, !r, 1.
  Truth_table table(3);
  for (uint32_t x = 0; x < 8; ++x) {
    const auto b = x & 3;
    table.set(x, b == 3 || (b == 1 && (x & 4)) || (b == 2 && !(x & 4)));
  }
  Budget work{100000};
  const auto d = decompose_function(table, 3, 3, work);
  ASSERT_EQ(d.divisors.size(), 2U);
  check_composition(table, d);
  EXPECT_EQ(decompose_function(table, 3, 2, work).status, Status::unsupported);
  Budget empty{0};
  EXPECT_EQ(decompose_function(table, 3, 3, empty).status, Status::search_exhausted);
  EXPECT_EQ(decompose_function(table, 8, 3, work).status, Status::invalid);
}

TEST(Decomposition, SixteenInputAnalysisRemainsBounded) {
  Truth_table table(16);
  for (uint32_t x = 0; x < 65536; ++x) {
    table.set(x, (x & 255) == 255 && (x >> 8) != 0);
  }
  Budget work{2000000};
  const auto d = decompose_function(table, 255, 9, work);
  ASSERT_EQ(d.divisors.size(), 1U);
  check_composition(table, d);
  EXPECT_FALSE(work.exhausted);
}

}  // namespace livehd::xag
