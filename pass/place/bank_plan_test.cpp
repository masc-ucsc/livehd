// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "bank_plan.hpp"

#include <algorithm>
#include <format>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
namespace ph = physical;

struct Banks : testing::Test {
  Technology tech{{}, ""};
  ph::Floorplan frame;

  void SetUp() override {
    auto& t = tech.lef;
    t.dbu = frame.dbu = 1;
    t.sites["grid"] = {1, 2, true};
    t.routing_layers = {"V"};
    t.layers["V"].direction = "VERTICAL";
    t.layers["V"].pitch_x = 2;
    t.layers["V"].width = 1;
    frame.tracks = {
        {"X", "V", 1, 200, 2}
    };
    frame.die = {0, 0, 400, 120};
    for (int i = 0; i < 60; ++i) {
      frame.rows.push_back({"r" + std::to_string(i), "grid", 0, i * 2, 400, 1});
    }
    auto& m = t.macros["store"];
    m.klass = "BLOCK";
    m.width = 20;
    m.height = 12;
    m.symmetry_y = true;
    for (int i = 0; i < 8; ++i) {
      Ann_place p(10 + 49 * i, 10 + 10 * i, 20, 12);
      p.status = ph::Status::PLACED;
      frame.components.push_back({"bank" + std::to_string(i), i == 0 ? "copy" : "store", p});
    }
    for (const auto* port : {"wr_din_0", "address", "enable"}) {
      for (int i = 0; i < 3; ++i) {
        const auto pin = std::format("{}[{}]", port, i);
        m.pins[pin] = {"INPUT", "SIGNAL", {{"H", {0., 1. + 3 * i, 2., 3. + 3 * i}}}};
        auto& net = frame.nets.emplace_back(ph::Net{pin, {{"PIN", pin}}});
        for (const auto& c : frame.components) {
          net.connections.push_back({c.name, pin});
        }
      }
    }
    t.macros["copy"] = m;
  }

  std::vector<Bank_plan> plans(std::vector<Macro_pose>* seed = nullptr) const { return bank_plans(tech, frame, {2, 2}, std::pair{12., 4.}, {}, seed); }
};

TEST_F(Banks, NumberedPortsWithAndWithoutLibertyWriteMasks) {
  for (int i = 0; i < 6; ++i) {
    const auto name = std::format("RW2_{}_IN[{}]", i < 3 ? "WD" : "WMASK", i % 3);
    for (auto& [master, macro] : tech.lef.macros) {
      auto pin = macro.pins.extract(frame.nets[i].name.str());
      pin.key() = name;
      macro.pins.insert(std::move(pin));
    }
    for (auto& pin : frame.nets[i].connections) {
      pin.pin = name;
    }
  }
  const auto fallback = plans();
  ASSERT_EQ(fallback.size(), 1);
  ASSERT_EQ(fallback[0].bits.size(), 3);
  for (const auto& [master, macro] : tech.lef.macros) {
    auto& memory = tech.cells.memories.emplace_back();
    memory.name = master;
    for (const auto* name : {"RW2_WD_IN", "RW2_WMASK_IN"}) {
      auto& pin = memory.pins.emplace_back();
      pin.name = name;
      pin.direction = "input";
      pin.bus = true;
      pin.write_address = "address";
    }
  }
  const auto annotated = plans();
  ASSERT_EQ(annotated.size(), 1);
  EXPECT_EQ(annotated[0].key, fallback[0].key);
}

TEST_F(Banks, MovableSeedUsesExistingSlotsAndSharedSelectOrder) {
  std::vector<Macro_pose> seed;
  ASSERT_EQ(plans(&seed).size(), 1);
  EXPECT_TRUE(seed.empty());
  // Interleaved slices share a write bus within each slice and have
  // corresponding selects in reverse instance order across the slices.
  frame.nets.resize(6);
  for (int i = 0; i < 3; ++i) {
    auto& data = frame.nets[i].connections;
    ph::Net other{"d" + std::to_string(i), {{"PIN", "d" + std::to_string(i)}}};
    for (int j = 8; j >= 2; j -= 2) {
      other.connections.push_back(data[j]);
      data.erase(data.begin() + j);
    }
    frame.nets.push_back(other);
  }
  for (int i = 0; i < 8; i += 2) {
    const auto sel = "select" + std::to_string(i);
    frame.nets.push_back({
        sel, {{"PIN", sel}, {frame.components[i].name, "enable[0]"}, {frame.components[7 - i].name, "enable[0]"}}
    });
  }
  frame.components[2].place.orientation = ph::Orientation::FN;
  auto extra = frame.components[0];
  extra.name = "unused";
  extra.place.y = 104;
  frame.components.push_back(extra);
  extra.name = "held";
  extra.place.status = ph::Status::FIXED;
  extra.place.x = 102;
  frame.components.push_back(extra);
  const auto groups = plans(&seed);
  ASSERT_EQ(groups.size(), 2);
  ASSERT_EQ(seed.size(), 9);
  std::map<std::string, std::string> homes;
  for (int i = 0; i < 8; ++i) {
    homes[frame.components[i].name.str()] = i % 2 ? "A" : "B";
  }
  std::vector<Macro_pose> fenced;
  bank_plans(tech, frame, {2, 2}, std::pair{12., 4.}, {}, &fenced, homes);
  EXPECT_TRUE(fenced.empty());
  std::vector<ph::Component> slots = frame.components;
  for (const auto& pose : seed) {
    auto& c = *std::ranges::find(frame.components, pose.name, &ph::Component::name);
    EXPECT_EQ(c.macro, pose.master);
    c.place.x = pose.x_um;
    c.place.y = pose.y_um;
    c.place.orientation = ph::parse_orientation(pose.orientation);
    EXPECT_EQ(std::erase_if(slots, [&](const auto& s) { return c.place == s.place; }), 1);
  }
  ASSERT_EQ(slots.size(), 1);
  EXPECT_EQ(slots.front().name, "held");
  EXPECT_EQ(frame.components[8].place.y, 104);
  for (int i = 0; i < 8; i += 2) {
    EXPECT_EQ(std::abs(frame.components[i].place.x - frame.components[7 - i].place.x), 4 * 49);
  }
  // Already compact slices have no second distinct, shorter start.
  EXPECT_EQ(plans(&seed).size(), 2);
  EXPECT_TRUE(seed.empty());
}

TEST_F(Banks, ReplaysLegalOrientationsAndMeasuresActualPins) {
  const auto groups = plans();
  ASSERT_EQ(groups.size(), 1);
  const auto& g = groups.front();
  EXPECT_EQ(g.banks.size(), 8);
  EXPECT_EQ(g.sources.size(), 3);
  ASSERT_EQ(g.poses.size(), 8) << g.reason;
  const auto control = g.measure(tech.lef, frame);
  EXPECT_TRUE(control.valid);
  EXPECT_FALSE(control.channel);
  for (const auto& pose : g.poses) {
    auto& p = std::ranges::find(frame.components, pose.name, &ph::Component::name)->place;
    p.x = pose.x_um;
    p.y = pose.y_um;
    p.orientation = ph::parse_orientation(pose.orientation);
  }
  const auto metrics = g.measure(tech.lef, frame);
  EXPECT_TRUE(metrics.valid);
  EXPECT_TRUE(metrics.channel);
  EXPECT_EQ(metrics.gap_um, 12);
  EXPECT_EQ(metrics.tracks, 5);  // Tracks centered on the two edges lack wire clearance.
  EXPECT_EQ(metrics.demand, 3);
  EXPECT_EQ(metrics.widest_gap_sites, 8);
  // Channel y extent [21,81] contains 29 complete two-DBU rows.
  EXPECT_EQ(metrics.free_sites, 8 * 29);
  EXPECT_EQ(metrics.span_um, 3 * (14 + 3 * 16));
  EXPECT_LT(metrics.span_um, control.span_um);
  frame.tracks.clear();
  frame.tracks.push_back({"X", "V", 0, 1, 2});
  EXPECT_EQ(g.measure(tech.lef, frame).tracks, 0);
  const auto blocked = plans();
  ASSERT_EQ(blocked.size(), 1);
  EXPECT_TRUE(blocked[0].poses.empty());
  EXPECT_EQ(blocked[0].proposed.channel_dbu, metrics.channel_dbu);
  EXPECT_TRUE(blocked[0].reason.ends_with("needs 3 tracks and has 0"));
}

TEST_F(Banks, RestrictedRoutingStackCannotBorrowTracks) {
  tech.lef.routing_layers = {"V", "H", "top"};
  tech.lef.layers["H"].direction = "HORIZONTAL";
  tech.lef.layers["top"] = tech.lef.layers.at("V");
  // The top layer has no tracks in the bank channel. Lower metal can
  // carry the bus only when the caller allows signal routes on it.
  frame.tracks.push_back({"X", "top", 0, 1, 2});
  const auto full = plans();
  ASSERT_EQ(full.size(), 1);
  ASSERT_EQ(full.front().poses.size(), 8) << full.front().reason;
  EXPECT_EQ(full.front().proposed.tracks, 5);
  const auto limited = bank_plans(tech, frame, {2, 2}, std::pair{12., 4.}, "H:top");
  ASSERT_EQ(limited.size(), 1);
  EXPECT_TRUE(limited.front().poses.empty());
  EXPECT_EQ(limited.front().proposed.tracks, 0);
  EXPECT_EQ(limited.front().proposed.demand, 3);
  for (const auto& pose : full.front().poses) {
    auto& p = std::ranges::find(frame.components, pose.name, &ph::Component::name)->place;
    p.x = pose.x_um;
    p.y = pose.y_um;
    p.orientation = ph::parse_orientation(pose.orientation);
  }
  EXPECT_EQ(limited.front().measure(tech.lef, frame).tracks, 0);
}

TEST_F(Banks, LocalKeyCoversPinsNeighborsAndGeometryOnly) {
  const auto original = plans();
  ASSERT_EQ(original.size(), 1);
  const auto key = original[0].key;
  frame.nets.push_back({
      "other", {{"PIN", "in"}, {"PIN", "out"}}
  });
  frame.components[0].place.y += 1;
  std::ranges::reverse(frame.components);
  EXPECT_EQ(plans().at(0).key, key);
  auto& bit = frame.nets[0].connections[1].pin;
  auto& other = frame.nets[1].connections[1].pin;
  std::swap(bit, other);
  EXPECT_NE(plans().at(0).key, key);
  std::swap(bit, other);
  frame.nets.back().connections.push_back({"bank0", "neighbor"});
  EXPECT_NE(plans().at(0).key, key);
  frame.nets.pop_back();
  tech.lef.macros["copy"].pins["wr_din_0[0]"].shapes[0].rect.xh += 1;
  EXPECT_TRUE(plans().empty());
}

TEST_F(Banks, UnrelatedGroupSurvivesBusEdit) {
  for (int i = 0; i < 3; ++i) {
    auto& first = frame.nets[i].connections;
    ph::Net second{"other" + std::to_string(i), {{"PIN", "second" + std::to_string(i)}}};
    second.connections.insert(second.connections.end(), first.begin() + 5, first.end());
    first.resize(5);
    frame.nets.push_back(second);
  }
  const auto before = plans();
  ASSERT_EQ(before.size(), 2);
  frame.nets[0].connections[0].pin = "edited";
  const auto after = plans();
  ASSERT_EQ(after.size(), 2);
  EXPECT_EQ(std::ranges::count_if(after, [&](const auto& g) { return std::ranges::find(before, g.key, &Bank_plan::key) != before.end(); }), 1);
  for (const auto& g : after) {
    ASSERT_EQ(g.poses.size(), 8);
    for (const auto& p : g.poses) {
      if (std::ranges::find(g.banks, p.name) == g.banks.end()) {
        const auto& c = *std::ranges::find(frame.components, p.name, &ph::Component::name);
        EXPECT_EQ(c.place.x, p.x_um);
        EXPECT_EQ(c.place.y, p.y_um);
      }
    }
  }
}

TEST_F(Banks, TracesOnlyPositiveBuffersAndExcludesConstants) {
  tech.lef.macros["driver"].klass = "CORE";
  auto& driver = tech.cells.combinational.emplace_back();
  driver.name = "driver";
  driver.inputs = {"A"};
  driver.output = "Y";
  driver.function = "A";
  frame.components.push_back({"branch", "driver", {}});
  auto& bit = frame.nets[0];
  ph::Net split{"buffered", {{"branch", "Y"}}};
  split.connections.insert(split.connections.end(), bit.connections.begin() + 5, bit.connections.end());
  bit.connections.resize(5);
  bit.connections.push_back({"branch", "A"});
  frame.nets.push_back(split);
  const auto traced = plans();
  ASSERT_EQ(traced.size(), 1);
  EXPECT_EQ(traced[0].sources.size(), 3);
  tech.cells.combinational[0].function = "!A";
  EXPECT_TRUE(plans().empty());
  tech.cells.combinational[0].function = "A";
  frame.nets[0].tie = 0;
  EXPECT_TRUE(plans().empty());
}

TEST_F(Banks, RespectsFixedBanksAndSymmetry) {
  frame.components[0].place.status = ph::Status::FIXED;
  EXPECT_TRUE(plans().empty());
  frame.components[0].place.status = ph::Status::PLACED;
  tech.lef.macros["copy"].symmetry_y = tech.lef.macros["store"].symmetry_y = false;
  const auto groups = plans();
  ASSERT_EQ(groups.size(), 1);
  EXPECT_TRUE(groups[0].poses.empty());
  EXPECT_TRUE(groups[0].reason.starts_with("no legal inward write face on bank"));
}

// Another tool's floorplan may fix a macro beside the tracks (macro.fixed_access=any): the banks around it are planned all the same.
TEST_F(Banks, FixedMacroBesideTheTracksIsAnObstacleOnRequest) {
  auto& other = tech.lef.macros["other"];
  other.klass = "BLOCK";
  other.width = other.height = 4;
  other.pins["A"] = {"INPUT", "SIGNAL", {{"V", {.5, 0, 1.5, 1}}}};
  Ann_place p(391, 110, 4, 4);  // the tracks are at odd coordinates: they cross the pin from an even origin
  p.status = ph::Status::FIXED;
  frame.components.push_back({"other", "other", p});
  const auto refused = plans();
  ASSERT_EQ(refused.size(), 1);
  EXPECT_TRUE(refused[0].poses.empty());
  EXPECT_EQ(refused[0].reason, "fixed macro pin misses routing tracks: other:A");
  const auto accepted = bank_plans(tech, frame, {2, 2}, std::pair{12., 4.}, {}, nullptr, {}, true);
  ASSERT_EQ(accepted.size(), 1);
  EXPECT_EQ(accepted[0].poses.size(), 8) << accepted[0].reason;
}

TEST_F(Banks, NoTrialForSparseOrAmbiguousMembership) {
  for (int i = 0; i < 3; ++i) {
    auto& data = frame.nets[i].connections;
    data.resize(5);
  }
  EXPECT_TRUE(plans().empty());
  for (int i = 0; i < 3; ++i) {
    auto copy = frame.nets[i];
    copy.connections[0].pin = "second" + std::to_string(i);
    copy.connections.erase(copy.connections.begin() + 1);
    for (int j = 4; j < 8; ++j) {
      copy.connections.push_back({frame.components[j].name, copy.name});
    }
    frame.nets.push_back(copy);
  }
  EXPECT_TRUE(plans().empty());
}
}  // namespace
}  // namespace livehd::placement
