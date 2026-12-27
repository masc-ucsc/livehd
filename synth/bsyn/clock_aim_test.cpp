// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "clock_aim.hpp"

#include <gtest/gtest.h>

#include <limits>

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

TEST(Clock_aim, PortPathsHaveTheirOwnAimWhereTheySetTheClockOrMeetIt) {
  Clock_aim aim;
  livehd::timing::fast::Clock_reaches reach{
      {"a",  {100, 800, {800, 60}, "a [ports]"}},
      {"b", {200, 700, {180, 700}, "b [ports]"}},
  };
  ASSERT_TRUE(aim.move(reach, .9, true));
  EXPECT_NEAR(aim.periods().at("a"), 720, 12);
  EXPECT_FLOAT_EQ(aim.periods().at("a [ports]"), 100);
  EXPECT_FALSE(aim.periods().contains("b"));
  EXPECT_NEAR(aim.periods().at("b [ports]"), 630, 10);
  reach["a"].paths = {600, 300};
  EXPECT_TRUE(aim.move(reach, .9, false));
  EXPECT_NEAR(aim.periods().at("a"), 540, 9);
  EXPECT_FALSE(aim.periods().contains("a [ports]")) << "the register paths are the slower ones";
  EXPECT_FALSE(aim.move(reach, .9, false));
  reach["a"].paths = {400, 500};
  EXPECT_TRUE(aim.move(reach, .9, false));
  EXPECT_NEAR(aim.periods().at("a"), 360, 6);
  EXPECT_NEAR(aim.periods().at("a [ports]"), 450, 8);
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
  std::vector<livehd::timing::fast::Clock_periods> last{{{"clk", 460}}};
  const auto towards = [&](float requested, float shortest) {
    Clock_aim aim;
    aim.move(
        {
            {"clk", {requested, shortest}}
    },
        0.9, true, last);
    return aim.active() ? aim.periods().at("clk") : requested;
  };
  EXPECT_FLOAT_EQ(towards(1, 500), 460);
  EXPECT_FLOAT_EQ(towards(1, 530), 460);  // 477, 4% further
  EXPECT_NEAR(towards(1, 560), 504, 504 / 64.);
  EXPECT_NEAR(towards(1, 460), 414, 414 / 64.);
  // It never replaces the requested period, nor keeps a run from it.
  EXPECT_FLOAT_EQ(towards(455, 500), 455);
  EXPECT_FLOAT_EQ(towards(470, 480), 470);
  // Of the aims that the earlier run went through there, it takes the closest one.
  last.push_back({
      {"clk", 440}
  });
  EXPECT_FLOAT_EQ(towards(1, 500), 440);  // 448
  EXPECT_FLOAT_EQ(towards(1, 520), 460);  // 464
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

TEST(Clock_aim, RatesAChangeByTheClockThatGainsTheLeast) {
  using livehd::timing::fast::Clock_reach;
  // The {requested, shortest} periods of two clocks before a change, and after it.
  const auto ratio = [](Clock_reach a, Clock_reach b, Clock_reach new_a, Clock_reach new_b) {
    livehd::timing::fast::Clock_reaches before, after;
    before["a"] = a;
    before["b"] = b;
    after["a"] = new_a;
    after["b"] = new_b;
    return livehd::bsyn::period_ratio(before, after);
  };
  EXPECT_NEAR(ratio({1, 100}, {1, 200}, {1, 50}, {1, 180}), 0.9, 1e-6);
  // Speed beyond the request is worth nothing, neither gained nor lost.
  EXPECT_NEAR(ratio({80, 100}, {500, 200}, {80, 60}, {500, 400}), 0.8, 1e-6);
  EXPECT_NEAR(ratio({1, 100}, {200, 150}, {1, 90}, {200, 220}), 1.1, 1e-6);
  EXPECT_EQ(ratio({200, 150}, {200, 100}, {200, 180}, {200, 90}), 1);
  EXPECT_EQ(livehd::bsyn::period_ratio({}, {}), 0);
}

TEST(Clock_aim, WeighsAreaAgainstDelay) {
  using livehd::bsyn::worth;
  EXPECT_TRUE(worth(1.2, 0.9, 2));
  EXPECT_FALSE(worth(1.25, 0.9, 2));
  EXPECT_FALSE(worth(1, 1, 2));
  EXPECT_TRUE(worth(0.8, 1.1, 2));
  constexpr auto speed_first = std::numeric_limits<double>::infinity();
  EXPECT_TRUE(worth(3, 0.99, speed_first));
  EXPECT_FALSE(worth(0.5, 1.01, speed_first));
  EXPECT_TRUE(worth(0.9, 1, speed_first));
}
