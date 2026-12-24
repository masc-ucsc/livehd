// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "clock_aim.hpp"

#include <gtest/gtest.h>

using livehd::bsyn::Clock_aim;

TEST(Clock_aim, FollowsAClockThatIsOutOfReach) {
  Clock_aim aim;
  // Within reach once the paths are a fifth shorter: work towards what was asked.
  EXPECT_FALSE(aim.move(
      {
          {"clk", {500, 600}}
  },
      0.8, true));
  EXPECT_FALSE(aim.active());

  EXPECT_TRUE(aim.move(
      {
          { "clk",    {1, 900}},
          {"slow", {2000, 700}}
  },
      0.8, true));
  EXPECT_NEAR(aim.periods().at("clk"), 720, 720 / 64.);
  EXPECT_FALSE(aim.periods().contains("slow"));

  // A design that got faster takes the aim along, and one that got slower does too.
  EXPECT_TRUE(aim.move(
      {
          { "clk",    {1, 700}},
          {"slow", {2000, 700}}
  },
      0.9, false));
  EXPECT_NEAR(aim.periods().at("clk"), 630, 630 / 64.);
  EXPECT_TRUE(aim.move(
      {
          {"clk", {1, 800}}
  },
      0.9, false));
  EXPECT_NEAR(aim.periods().at("clk"), 720, 720 / 64.);
}

TEST(Clock_aim, EndsAtTheRequestedPeriod) {
  Clock_aim aim;
  ASSERT_TRUE(aim.move(
      {
          {"clk", {600, 900}}
  },
      0.8, true));
  EXPECT_TRUE(aim.move(
      {
          {"clk", {600, 640}}
  },
      0.9, false));
  EXPECT_FLOAT_EQ(aim.periods().at("clk"), 600);
  EXPECT_FALSE(aim.move(
      {
          {"clk", {600, 610}}
  },
      0.9, false));
}

TEST(Clock_aim, StaysThroughSmallChanges) {
  Clock_aim aim;
  ASSERT_TRUE(aim.move(
      {
          {"clk", {1, 500}}
  },
      0.9, true));
  const auto before = aim.periods().at("clk");
  int moves = 0;
  for (float shortest = 500; shortest < 510; shortest += 0.5F) {  // 2% in small steps
    moves += aim.move(
        {
            {"clk", {1, shortest}}
    },
        0.9, false);
  }
  EXPECT_LE(moves, 2);
  EXPECT_NEAR(aim.periods().at("clk") / before, 1.02, 0.02);
}

TEST(Clock_aim, StaysWhereAnEarlierRunHadIt) {
  const livehd::timing::fast::Clock_periods last{
      {"clk", 460}
  };
  const auto towards = [&](float requested, float shortest) {
    Clock_aim aim;
    aim.move(
        {
            {"clk", {requested, shortest}}
    },
        0.9, true, &last);
    return aim.active() ? aim.periods().at("clk") : requested;
  };
  EXPECT_FLOAT_EQ(towards(1, 500), 460);
  EXPECT_FLOAT_EQ(towards(1, 530), 460);  // 477, 4% further
  EXPECT_NEAR(towards(1, 560), 504, 504 / 64.);
  EXPECT_NEAR(towards(1, 460), 414, 414 / 64.);
  // It never replaces the requested period, nor keeps a run from it.
  EXPECT_FLOAT_EQ(towards(455, 500), 455);
  EXPECT_FLOAT_EQ(towards(470, 480), 470);
}

TEST(Clock_aim, OnlySomeStagesEnlistAClock) {
  Clock_aim aim;
  EXPECT_FALSE(aim.move(
      {
          {"clk", {200, 600}}
  },
      0.9, false));
  EXPECT_FALSE(aim.active());
  EXPECT_TRUE(aim.move(
      {
          {"clk", {200, 600}}
  },
      0.9, true));
  EXPECT_TRUE(aim.active());
  // A clock that checks nothing has nothing to say.
  EXPECT_FALSE(aim.move(
      {
          {"other", {200, 0}}
  },
      0.9, true));
  EXPECT_FALSE(aim.periods().contains("other"));
}
