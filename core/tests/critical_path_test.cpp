// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "critical_path.hpp"

#include <limits>
#include <string>

#include "gtest/gtest.h"
#include "timing_feedback.hpp"

namespace {
using livehd::timing::critical_path_delay;
using livehd::timing::Feedback;
using livehd::timing::Relative_delay;
constexpr double inf = std::numeric_limits<double>::infinity();

TEST(CriticalPath, IsThePeriodLessTheWorstSlack) {
  EXPECT_DOUBLE_EQ(critical_path_delay(500., 20.), 480);
  EXPECT_DOUBLE_EQ(critical_path_delay(500., -100.), 600);  // a path that fails takes longer than the period
  EXPECT_DOUBLE_EQ(critical_path_delay(500., 0.), 500);
  EXPECT_FLOAT_EQ(critical_path_delay(2.f, -.5f), 2.5f);  // in any unit
}

TEST(CriticalPath, FallsBackWithoutAPathOrAPeriod) {
  EXPECT_DOUBLE_EQ(critical_path_delay(500., inf), 500);
  EXPECT_DOUBLE_EQ(critical_path_delay(500., 700.), 500);  // several periods to take
  EXPECT_DOUBLE_EQ(critical_path_delay(0., -100.), 0);
  EXPECT_DOUBLE_EQ(critical_path_delay(inf, -100.), 0);
  EXPECT_DOUBLE_EQ(critical_path_delay(0., inf, 350.), 350);
}

TEST(CriticalPath, FollowsTheClockThatCapturesTheWorstPath) {
  Feedback timing;
  timing.time_unit_ps = 1000;
  timing.clock_period = .5;  // the fastest clock
  timing.wns = -.2;
  timing.pin("fast:D").period = .5F;
  timing.pin("slow:D").period = 4.F;
  EXPECT_DOUBLE_EQ(timing.critical_path_ps(), 700);  // no path is known
  timing.path = {"slow:CK", "slow:D"};
  EXPECT_DOUBLE_EQ(timing.critical_path_ps(), 4200);
  timing.path = {"fast:CK", "fast:D"};
  EXPECT_DOUBLE_EQ(timing.critical_path_ps(), 700);
  timing.path = {"fast:CK", "gone:D"};
  EXPECT_DOUBLE_EQ(timing.critical_path_ps(), 700);
}

TEST(CriticalPath, ARankingGetsItsWorstSlackFromTheCaller) {
  Feedback timing;
  timing.time_unit_ps = 10;
  timing.ranking_only = true;
  timing.clock_period = 40;
  EXPECT_DOUBLE_EQ(timing.critical_path_ps(-5), 450);
  EXPECT_DOUBLE_EQ(timing.critical_path_ps(), 400);
}

TEST(CriticalPath, UnconstrainedTimingHasItsLongestDelay) {
  Feedback timing;
  timing.time_unit_ps = 10;
  timing.delay = 7;
  EXPECT_DOUBLE_EQ(timing.critical_path_ps(), 70);
  timing.clock_period = 20;
  EXPECT_DOUBLE_EQ(timing.critical_path_ps(), 200);  // no worst slack yet
}

TEST(CriticalPath, AGainIsAShareOfIt) {
  for (const double unit_ps : {1., 100.}) {
    Feedback before;
    before.time_unit_ps = unit_ps;
    before.clock_period = 90;
    before.wns = -10;
    auto after = before;
    after.wns = -9.89;
    EXPECT_TRUE(after.gained_setup(before, 1e-3)) << unit_ps;
    after.wns = -9.91;
    EXPECT_FALSE(after.gained_setup(before, 1e-3)) << unit_ps;
    EXPECT_FALSE(before.gained_setup(after, 0));
    after.wns.reset();
    EXPECT_FALSE(after.gained_setup(before, 0));
    EXPECT_FALSE(before.gained_setup(after, 0));
  }
}

TEST(RelativeDelay, ReadsPercentWithOrWithoutSuffix) {
  const auto share = Relative_delay::parse("1%");
  ASSERT_TRUE(share);
  EXPECT_EQ(*share, Relative_delay::share(1));
  EXPECT_DOUBLE_EQ(share->ps(200), 2);
  EXPECT_DOUBLE_EQ(share->ps(5000), 50);
  const auto plain = Relative_delay::parse("2.5");
  ASSERT_TRUE(plain);
  EXPECT_TRUE(plain->percent);
  EXPECT_DOUBLE_EQ(plain->ps(200), 5);
  EXPECT_DOUBLE_EQ(plain->ps(5000), 125);
  EXPECT_DOUBLE_EQ(Relative_delay::parse("0.05%")->ps(1000), .5);
  EXPECT_DOUBLE_EQ(Relative_delay::parse("-3")->ps(1000), -30);  // the option decides whether that makes sense
}

TEST(RelativeDelay, RefusesOtherText) {
  for (const auto* text : {"", "%", "1 %", " 1%", "1%%", "1ps", "one", "inf", "nan%", "1,5"}) {
    EXPECT_FALSE(Relative_delay::parse(text)) << text;
  }
}

TEST(RelativeDelay, CanonicalizesPercentages) {
  for (const auto* text : {"1%", "0.5%", "0", "12.5", "-1%"}) {
    EXPECT_EQ(Relative_delay::parse(Relative_delay::parse(text)->str()), Relative_delay::parse(text));
  }
  EXPECT_EQ(Relative_delay::parse("1%"), Relative_delay::parse("1"));
}
}  // namespace
