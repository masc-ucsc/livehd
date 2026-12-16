// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "wire_profile.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "gtest/gtest.h"

namespace {
using livehd::bsyn::Wire_fit;

// Three routing layers over a pin layer: M1 pins, signal pair M2/M3, M4 above.
livehd::physical::Technology stack() {
  livehd::physical::Technology tech;
  tech.routing_layers = {"M1", "M2", "M3", "M4"};
  const auto layer = [&](const char* name, const char* dir, double pitch) {
    auto& l = tech.layers[name];
    l.direction = dir;
    l.pitch_x = l.pitch_y = pitch;
  };
  layer("M1", "VERTICAL", .05);
  layer("M2", "HORIZONTAL", .04);
  layer("M3", "VERTICAL", .06);
  layer("M4", "HORIZONTAL", .06);
  for (const char* cut : {"V1", "V2", "V3"}) {
    tech.cut_layers[cut];
  }
  const auto via = [&](const char* name, const char* a, const char* cut, const char* b) {
    auto& v = tech.vias[name];
    v.shapes = {
        {  a, {}},
        {cut, {}},
        {  b, {}}
    };
    v.is_default = true;
  };
  via("VIA12", "M1", "V1", "M2");
  via("VIA23", "M2", "V2", "M3");
  via("VIA34", "M3", "V3", "M4");
  auto& inv = tech.macros["INV"];
  inv.klass = "CORE";
  inv.pins["A"].shapes = {
      {"M1", {}}
  };
  inv.pins["Y"].shapes = {
      {"M1", {}},
      {"M1", {}}
  };
  inv.pins["VDD"].use = "POWER";
  inv.pins["VDD"].shapes = {
      {"M2", {}},
      {"M2", {}},
      {"M2", {}},
      {"M2", {}}
  };
  return tech;
}

livehd::placement::Route_technology_rc table() {
  livehd::placement::Route_technology_rc rc;
  rc.layers["M1"] = {80, .1};
  rc.layers["M2"] = {40, .2};
  rc.layers["M3"] = {20, .1};
  rc.cut_resistance_ohm = {
      {"V1", 10},
      {"V2",  6},
      {"V3",  3}
  };
  return rc;
}

std::string write(const std::string& name, const std::string& text) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR") ? std::getenv("TEST_TMPDIR") : ".");
  const auto path = (dir / name).string();
  std::ofstream(path) << text;
  return path;
}

TEST(WireProfile, PairAbovePinLayerInTracks) {
  std::string why;
  const auto p = livehd::bsyn::derive_wire_profile(stack(), table(), &why);
  ASSERT_TRUE(p) << why;
  EXPECT_EQ(p->pin_layer, "M1");  // power pins do not vote
  EXPECT_EQ(p->lower, "M2");
  EXPECT_EQ(p->upper, "M3");
  EXPECT_DOUBLE_EQ(p->fit.pitch_x, .05);
  EXPECT_DOUBLE_EQ(p->fit.r, 30 * .05);
  EXPECT_DOUBLE_EQ(p->fit.c, .15 * .05);
  EXPECT_DOUBLE_EQ(p->fit.via, 10 + 6);
}

TEST(WireProfile, MissingLayerBorrowsSamePitch) {
  auto rc = table();
  rc.layers.erase("M3");
  rc.layers["M4"] = {5, .3};  // M4 has M3's pitch
  const auto p = livehd::bsyn::derive_wire_profile(stack(), rc, nullptr);
  ASSERT_TRUE(p);
  EXPECT_DOUBLE_EQ(p->fit.r, .5 * (40 + 5) * .05);
  EXPECT_DOUBLE_EQ(p->fit.c, .5 * (.2 + .3) * .05);
}

TEST(WireProfile, Underivable) {
  std::string why;
  EXPECT_FALSE(livehd::bsyn::derive_wire_profile(stack(), {}, &why));
  EXPECT_NE(why.find("characterizes no routing layer"), std::string::npos);
  const auto uniform = livehd::bsyn::derive_wire_profile(stack(), {}, &why, livehd::placement::Layer_rc{10, .2});
  ASSERT_TRUE(uniform) << why;
  EXPECT_DOUBLE_EQ(uniform->fit.r, 10 * .05);
  EXPECT_DOUBLE_EQ(uniform->fit.via, 0);
  auto flat = stack();
  flat.routing_layers = {"M1", "M2"};
  EXPECT_FALSE(livehd::bsyn::derive_wire_profile(flat, table(), &why));
}

TEST(WireProfile, ExternalFileOverridesAndRoundTrips) {
  const auto derived = *livehd::bsyn::derive_wire_profile(stack(), table(), nullptr);
  bool complete = true;
  auto fit = livehd::bsyn::read_wire_fit(write("partial.json", R"({"_note": "x", "k_via": 2.5, "r_ohm_per_track": 3})"), derived.fit, &complete);
  EXPECT_FALSE(complete);
  EXPECT_DOUBLE_EQ(fit.k_via, 2.5);
  EXPECT_DOUBLE_EQ(fit.r, 3);
  EXPECT_DOUBLE_EQ(fit.c, derived.fit.c);
  fit = livehd::bsyn::read_wire_fit(write("full.json", livehd::bsyn::wire_fit_json(derived)), Wire_fit{}, &complete);
  EXPECT_TRUE(complete);
  EXPECT_NEAR(fit.r, derived.fit.r, 1e-9);
  EXPECT_NEAR(fit.via, derived.fit.via, 1e-9);
  EXPECT_THROW(livehd::bsyn::read_wire_fit(write("bad.json", R"({"span": 3})"), fit, nullptr), std::runtime_error);
  EXPECT_THROW(livehd::bsyn::read_wire_fit(write("neg.json", R"({"c_ff_per_track": -1})"), fit, nullptr), std::runtime_error);
}

TEST(WireProfile, WareFactorsAreLocalOverrides) {
  auto profile = *livehd::bsyn::derive_wire_profile(stack(), table(), nullptr);
  livehd::bsyn::Ware_stretch factors;
  bool complete = true;
  const auto file = write("local.json", R"({"ware_stretch":{"rd":1.4,"storage_multi":2}})");
  auto fit = livehd::bsyn::read_wire_fit(file, profile.fit, &complete, &factors);
  EXPECT_FALSE(complete);
  EXPECT_DOUBLE_EQ(fit.stretch, profile.fit.stretch);
  EXPECT_DOUBLE_EQ(factors.at("rd"), 1.4);
  EXPECT_DOUBLE_EQ(factors.at("storage_multi"), 2);
  profile.ware_stretch = factors;
  livehd::bsyn::read_wire_fit(write("again.json", livehd::bsyn::wire_fit_json(profile)), {}, &complete, &factors);
  EXPECT_TRUE(complete);
  EXPECT_EQ(factors, profile.ware_stretch);
  for (const auto* bad : {R"({"rd":0})", R"({"rd":-0.4})", R"({"fake":2})", R"({"rd":1,"rd":2})", "3"}) {
    auto path = write("bad_role.json", std::string(R"({"ware_stretch":)") + bad + "}");
    EXPECT_THROW(livehd::bsyn::read_wire_fit(path, fit, nullptr), std::runtime_error);
  }
}

TEST(WireProfile, DelayIsElmoreWithOtherSinks) {
  Wire_fit fit;
  fit.r = 2;
  fit.c = .01;
  fit.via = 10;
  fit.stretch = 1;
  fit.k_via = 1;
  fit.k_other = 1;
  fit.k_branch = 0;
  // (10 + 2 * 100) * (0.5 * 0.01 * 100 + 1 + 3) / 1000
  EXPECT_DOUBLE_EQ(fit.delay(100, 4, 1, 3), 210 * 4.5 / 1000);
  EXPECT_DOUBLE_EQ(fit.delay_like(100, 4, 1), fit.delay(100, 4, 1, 3));
  livehd::bsyn::Path_wire path{fit, 200, 2};
  EXPECT_FLOAT_EQ(path.predict(2, 1), float(fit.delay_like(100, 2, 1) + fit.delay_like(100, 1, 1)));
  EXPECT_EQ(path.predict(0, 1), 0);
}
}  // namespace
