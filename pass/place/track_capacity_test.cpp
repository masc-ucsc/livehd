// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "track_capacity.hpp"

#include <string>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
// Three routing layers with 1000 units per micron: the pins of the cells are on the first one.
physical::Technology stack(double horizontal_pitch, double vertical_pitch) {
  physical::Technology tech;
  tech.dbu = 1000;
  const auto layer = [&](const std::string& name, const char* direction, double pitch) {
    physical::Layer l;
    l.direction = direction;
    l.pitch_x = l.pitch_y = pitch;
    tech.layers.emplace(name, l);
    tech.routing_layers.push_back(name);
  };
  layer("M1", "VERTICAL", .024);
  if (horizontal_pitch > 0) {
    layer("M2", "HORIZONTAL", horizontal_pitch);
  }
  if (vertical_pitch > 0) {
    layer("M3", "VERTICAL", vertical_pitch);
  }
  return tech;
}

// The pins and the wires of a bin share its tracks: a pin on every site takes them all.
TEST(TrackCapacity, OnePinPerSiteTakesTheTracks) {
  const double site = 48 * 168;
  EXPECT_DOUBLE_EQ(lef_pin_capacity(stack(.028, .032), site) * site, 1);
  // the pitches only decide whether the pins count, not how much
  EXPECT_DOUBLE_EQ(lef_pin_capacity(stack(.05, .05), site), lef_pin_capacity(stack(.028, .032), site));
}

TEST(TrackCapacity, PinCapacityScalesWithTheSignalPitch) {
  auto tech = stack(.28, .32);
  const double site = 480 * 1680;
  EXPECT_EQ(lef_pin_capacity(tech, site), 0);
  tech.layers.at("M1").pitch_x = .24;
  EXPECT_DOUBLE_EQ(lef_pin_capacity(tech, site) * site, 1);
}

TEST(TrackCapacity, PinsAreLeftOutOnCoarsePitches) {
  const double site = 460 * 2720;
  EXPECT_EQ(lef_pin_capacity(stack(.34, .46), site), 0);
  EXPECT_EQ(lef_pin_capacity(stack(.028, .056), site), 0);
  EXPECT_GT(lef_pin_capacity(stack(.028, .056), site, 2.5), 0);
  // a direction without tracks says nothing about them, and neither does a missing site
  EXPECT_EQ(lef_pin_capacity(stack(.028, 0), site), 0);
  EXPECT_EQ(lef_pin_capacity(stack(.028, .032), 0), 0);
}

TEST(TrackCapacity, TracksOfTheLayersAboveThePins) {
  const auto [horizontal, vertical] = lef_track_capacity(stack(.025, .05));
  EXPECT_DOUBLE_EQ(horizontal, 1 / 25.);
  EXPECT_DOUBLE_EQ(vertical, 1 / 24. + 1 / 50.);
}
}  // namespace
}  // namespace livehd::placement
