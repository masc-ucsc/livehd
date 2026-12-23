// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "budget.hpp"

#include "gtest/gtest.h"
#include "truth_table.hpp"

namespace livehd::xag {

TEST(Budget, SpendRefusesWithoutChargingAndStaysExhausted) {
  Budget work{10};
  EXPECT_TRUE(work.spend(7));
  EXPECT_TRUE(work.available(3));
  EXPECT_FALSE(work.available(4));
  EXPECT_FALSE(work.spend(4));
  EXPECT_TRUE(work.exhausted);
  EXPECT_FALSE(work.resource_exhausted);
  EXPECT_EQ(work.remaining, 3U);
  EXPECT_EQ(work.consumed, 7U);
  EXPECT_FALSE(work.spend());
  EXPECT_FALSE(work.available(0));
}

TEST(Budget, AdmissionIsSampledAtItsIntervalAndItsRefusalIsSticky) {
  int samples = 0;
  Budget work{1000};
  work.admission_interval = 10;
  work.admission = [&] { return ++samples < 3; };
  uint64_t done = 0;
  while (work.spend()) {
    ++done;
  }
  EXPECT_EQ(samples, 3);
  EXPECT_EQ(done, 18U);  // the unit that reaches the interval asks again before it is spent
  EXPECT_TRUE(work.resource_exhausted);
  EXPECT_FALSE(work.spend());
  EXPECT_EQ(samples, 3);  // a refusal is not asked again
}

TEST(Budget, SliceIsBoundedAndChargesItsParent) {
  Budget work{100};
  EXPECT_EQ(work.slice(1000).remaining, 100U);
  EXPECT_EQ(work.slice(1000, 3, 10).remaining, 30U);
  EXPECT_EQ(work.slice(5, 3, 10).remaining, 5U);
  EXPECT_EQ(work.slice(1000, 1, 100).remaining, 0U);
  {
    Work_slice child(work, 40);
    EXPECT_TRUE(child.work.spend(30));
    EXPECT_FALSE(child.work.spend(20));
  }
  EXPECT_EQ(work.remaining, 70U);
  EXPECT_EQ(work.consumed, 30U);
  EXPECT_FALSE(work.exhausted);  // the child ran out, not its parent
  auto cancelled = work.slice(40);
  cancelled.admission = [] { return false; };
  EXPECT_FALSE(cancelled.spend());
  work.absorb(cancelled);
  EXPECT_TRUE(work.exhausted);
  EXPECT_TRUE(work.resource_exhausted);
}

TEST(Budget, SpendTimesIsTheLoopOfSpends) {
  for (const uint64_t credits : {0, 5, 29, 30, 31, 100}) {
    for (const uint64_t interval : {1, 7, 1000}) {
      Budget once{credits}, loop{credits};
      once.admission_interval = loop.admission_interval = interval;
      once.admission = loop.admission = [] { return true; };
      bool all = true;
      for (int i = 0; i < 10 && all; ++i) {
        all = loop.spend(3);
      }
      EXPECT_EQ(once.spend_times(3, 10), all);
      EXPECT_EQ(once.remaining, loop.remaining);
      EXPECT_EQ(once.consumed, loop.consumed);
      EXPECT_EQ(once.exhausted, loop.exhausted);
      EXPECT_EQ(once.checkpoint_work, loop.checkpoint_work);
    }
  }
}

TEST(TruthTable, WordsStayNormalizedAndComplementIsExact) {
  for (uint32_t n = 0; n <= 8; ++n) {
    Truth_table t(n);
    for (uint32_t x = 0; x < (1U << n); x += 3) {
      t.set(x, true);
    }
    const auto c = t.complement();
    EXPECT_TRUE(valid_truth_table(t));
    EXPECT_TRUE(valid_truth_table(c));
    for (uint32_t x = 0; x < (1U << n); ++x) {
      EXPECT_NE(t.get(x), c.get(x));
    }
  }
  Truth_table bad(2);
  bad.words[0] = 1U << 5;
  EXPECT_FALSE(valid_truth_table(bad));
  EXPECT_THROW(Truth_table(17), std::invalid_argument);
}

}  // namespace livehd::xag
