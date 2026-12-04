// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <gtest/gtest.h>
#include <rapidjson/document.h>

#include <string>

#include "legroute.hpp"

namespace lp = livehd::placement;

namespace {
lp::Legroute_plan_report clean() {
  lp::Legroute_plan_report r;
  r.signals             = 100;
  // comfort limits over (the 95th percentile steering terms): never a stop reason
  r.density_gcells      = 12;
  r.internal_pin_gcells = 30;
  r.external_pin_gcells = 40;
  r.hard_pin_gcells     = 5;
  r.hard_pin_excess     = 9;
  r.density_peak        = 0.97;
  r.route_peak          = 0.8;
  return r;
}
rapidjson::Document parse(const std::string& text) {
  rapidjson::Document d;
  d.Parse(text.c_str());
  EXPECT_FALSE(d.HasParseError()) << text;
  return d;
}
}  // namespace

TEST(LegrouteFailure, ComfortLimitsAloneNeverFail) {
  const auto r = clean();
  ASSERT_NE(r.residual(), 0u);  // the gate still has something against it: more rounds, but no stop
  EXPECT_FALSE(r.local_capacity_overflow());  // these comfort terms are not a reason for more GP resumes after route fit
  const auto f = lp::legroute_failure(r, false);
  EXPECT_FALSE(f.failed);
  EXPECT_TRUE(f.reasons.empty());
  EXPECT_NE(f.line().find("passes"), std::string::npos);
  const auto d = parse(f.json());
  EXPECT_FALSE(d["failed"].GetBool());
  EXPECT_EQ(d["reasons"].Size(), 0u);
}

TEST(LegrouteFailure, LocalSpreadingTracksRealCapacityOnly) {
  auto r = clean();
  EXPECT_FALSE(r.local_capacity_overflow());
  r.density_full_gcells = 1;
  EXPECT_TRUE(r.local_capacity_overflow());
  r.density_full_gcells = 0;
  r.pin_full_gcells = 1;
  EXPECT_TRUE(r.local_capacity_overflow());
  r.pin_full_gcells = 0;
  r.hard_pin_full_gcells = 1;
  EXPECT_TRUE(r.local_capacity_overflow());
}

TEST(LegrouteFailure, EachRealTermIsAReason) {
  struct Case {
    const char* reason;
    void (*set)(lp::Legroute_plan_report&);
  };
  const Case cases[] = {
      {"global_route_overflow", [](lp::Legroute_plan_report& r) { r.overflow_tracks = 3, r.overflow_edges = 2; }},
      {        "unrouted_nets", [](lp::Legroute_plan_report& r) { r.unrouted = 1, r.topology_disconnected = 1; }},
      {   "gcell_density_full",                   [](lp::Legroute_plan_report& r) { r.density_full_gcells = 1; }},
      {      "gcell_pins_full",                       [](lp::Legroute_plan_report& r) { r.pin_full_gcells = 2; }},
      { "gcell_hard_pins_full",                  [](lp::Legroute_plan_report& r) { r.hard_pin_full_gcells = 4; }},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.reason);
    auto r = clean();
    c.set(r);
    const auto f = lp::legroute_failure(r, false);
    EXPECT_TRUE(f.failed);
    ASSERT_EQ(f.reasons.size(), 1u);
    EXPECT_EQ(f.reasons[0], c.reason);
    EXPECT_NE(f.line().find("FAILED"), std::string::npos);
    EXPECT_NE(f.line().find(c.reason), std::string::npos);
    const auto d = parse(f.json());
    EXPECT_TRUE(d["failed"].GetBool());
    EXPECT_STREQ(d["reasons"][0].GetString(), c.reason);
  }
}

TEST(LegrouteFailure, PendingGrowthIsNotAFailureYet) {
  auto r            = clean();
  r.overflow_tracks = 50;
  const auto f      = lp::legroute_failure(r, true);
  EXPECT_FALSE(f.failed);
  EXPECT_TRUE(f.growth_pending);
  EXPECT_EQ(f.reasons.size(), 1u);  // what would fail, kept for the report
  EXPECT_NE(f.line().find("larger core"), std::string::npos);
}

TEST(LegrouteFailure, WorstGcellsAreNamedWorstFirst) {
  auto r            = clean();
  r.overflow_tracks = 7;
  for (int i = 0; i < 12; ++i) {
    r.full_gcells.push_back({i % 2 ? "route_h" : "density", i, 2 * i, 1.5 * i, 3.0 * i, 1.0 + 0.1 * i});
  }
  const auto f = lp::legroute_failure(r, false);
  ASSERT_EQ(f.worst.size(), 8u);
  EXPECT_EQ(f.worst.front().col, 11);
  EXPECT_DOUBLE_EQ(f.worst.front().value, 2.1);
  EXPECT_NE(f.worst_text(1).find("route_h 2.10 at gcell (11,22)"), std::string::npos);
  EXPECT_NE(f.line().find("hard pins 0); peaks at real capacity"), std::string::npos) << f.line();
  EXPECT_NE(f.line().find("; worst: route_h 2.10 at gcell (11,22)"), std::string::npos) << f.line();
  const auto d = parse(f.json());
  EXPECT_EQ(d["worst_gcells"].Size(), 8u);
  EXPECT_STREQ(d["worst_gcells"][0]["term"].GetString(), "route_h");
  EXPECT_EQ(d["worst_gcells"][0]["row"].GetInt(), 22);
}

TEST(LegrouteFailure, EveryTermOverIsNamedAndTheModelReported) {
  auto r                = clean();
  r.overflow_tracks     = 4;
  r.route_full_gcells   = 9;
  r.route_peak          = 1.8;
  r.density_full_gcells = 1;
  r.density_peak        = 1.02;
  for (int i = 0; i < 10; ++i) {  // ten route gcells worse than the one density gcell
    r.full_gcells.push_back({"route_h", i, i, 1.0 * i, 1.0 * i, 1.1 + 0.07 * i});
  }
  r.full_gcells.push_back({"density", 40, 41, 50.0, 51.0, 1.02});
  const auto f = lp::legroute_failure(r, false, "real");
  ASSERT_EQ(f.worst.size(), 8u);
  EXPECT_EQ(f.worst.back().term, "density");  // kept although seven route gcells are worse
  EXPECT_DOUBLE_EQ(f.worst.front().value, 1.1 + 0.07 * 9);
  EXPECT_EQ(f.terms_over(), "route 9 gcells (peak 1.80), density 1 gcells (peak 1.02)");
  EXPECT_NE(f.line().find("(real route)"), std::string::npos) << f.line();
  EXPECT_NE(f.line().find("; over 100%: route 9 gcells"), std::string::npos) << f.line();
  const auto d = parse(f.json());
  EXPECT_STREQ(d["model"].GetString(), "real");
  EXPECT_STREQ(d["terms_over"].GetString(), f.terms_over().c_str());
  EXPECT_STREQ(parse(lp::legroute_failure(clean(), false).json())["model"].GetString(), "comfort");
  EXPECT_TRUE(lp::legroute_failure(clean(), false).terms_over().empty());
}
