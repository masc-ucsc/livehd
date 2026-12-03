// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "work_budget.hpp"

#include <gtest/gtest.h>

namespace livehd::placement {
TEST(WorkBudget, CountsStepsNotTime) {
  const Work_budget unlimited;
  EXPECT_FALSE(unlimited.limited());
  for (int i = 0; i < 100000; ++i) {
    ASSERT_FALSE(unlimited.spend());
  }
  EXPECT_FALSE(unlimited.exhausted());

  const Work_budget three("test", 3);
  EXPECT_FALSE(three.spend());
  EXPECT_FALSE(three.spend());
  EXPECT_FALSE(three.exhausted());
  EXPECT_FALSE(three.spend());
  EXPECT_FALSE(three.exhausted());
  EXPECT_TRUE(three.spend());  // the fourth step is past the allowance
  EXPECT_TRUE(three.exhausted());
  EXPECT_TRUE(three.spend());  // and it stays used up
  EXPECT_EQ(three.used(), 3u);
}

TEST(WorkBudget, CopiesShareTheAllowance) {
  const Work_budget stage("stage", 2);
  const auto        copy = stage;
  EXPECT_FALSE(copy.spend());
  EXPECT_FALSE(stage.spend());
  EXPECT_TRUE(copy.spend());
  EXPECT_TRUE(stage.exhausted());
}

TEST(WorkBudget, ChildSpendsItsParent) {
  const Work_budget stage("stage", 5);
  {
    const auto net = stage.child("net", 2);
    EXPECT_FALSE(net.spend());
    EXPECT_FALSE(net.spend());
    EXPECT_TRUE(net.spend());  // the net's own allowance ran out
    EXPECT_FALSE(stage.exhausted());
  }
  const auto other = stage.child("net", 10);
  EXPECT_FALSE(other.spend());  // stage: 4 of 5
  EXPECT_FALSE(other.spend());  // 5 of 5
  EXPECT_TRUE(other.spend());   // the stage ran out first
  EXPECT_TRUE(stage.exhausted());
  EXPECT_NE(other.describe().find("stage 5 of 5 work steps"), std::string::npos);
}

TEST(WorkBudget, WatchdogIsOffOrFar) {
  set_place_watchdog_s(0);
  EXPECT_FALSE(place_watchdog_expired());
  EXPECT_GT(place_watchdog_remaining_ms(), 1000000000u);
  set_place_watchdog_s(86400);
  EXPECT_FALSE(place_watchdog_expired());
  EXPECT_GT(place_watchdog_remaining_ms(), 80000000u);
}

TEST(WorkBudgetDeathTest, WatchdogFailsTheRunLoudly) {
  EXPECT_EXIT(
      {
        set_place_watchdog_s(1e-9);
        const Work_budget work("frozen stage", 1u << 20);
        for (int i = 0; i < 8192; ++i) {
          work.spend();
        }
      },
      ::testing::ExitedWithCode(124),
      "placement watchdog fired .* in frozen stage: frozen stage 4096 of 1048576 work steps");
}
}  // namespace livehd::placement
