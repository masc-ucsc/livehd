// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "path_places.hpp"

#include <cmath>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
std::optional<Spot> anywhere(size_t, Spot at) { return at; }
double distance(Spot a, Spot b) { return std::abs(a.first - b.first) + std::abs(a.second - b.second); }
double length(const std::vector<Spot>& at) {
  double sum = 0;
  for (size_t i = 1; i < at.size(); ++i) {
    sum += distance(at[i - 1], at[i]);
  }
  return sum;
}
physical::Rect point(Spot at) { return {at.first, at.second, at.first, at.second}; }
// Gates of one kind, each driving the next one.
Slow_path chain(const std::vector<Spot>& at) {
  Slow_path path;
  path.resistance = .01;
  path.capacitance = .2;
  for (size_t i = 0; i < at.size(); ++i) {
    path.gates.push_back({at[i], i != 0 && i + 1 != at.size(), {}});
    if (i != 0) {
      path.wires.push_back({.drive = 1, .load = 1, .tree = 1, .rest = {}, .readers = {}});
    }
  }
  return path;
}

TEST(PathMoves, GatesFarFromBothEndsComeBackTogether) {
  const auto path = chain({{0, 0}, {50, 100}, {60, 100}, {100, 0}});
  const auto places = straighten(path, anywhere, 1);
  ASSERT_EQ(places.at.size(), 4u);
  EXPECT_EQ(places.at.front(), path.gates.front().at);
  EXPECT_EQ(places.at.back(), path.gates.back().at);
  EXPECT_NEAR(length(places.at), 100, 1);
  // Two thirds of 200 um at .2 fF/um and 1 ps/fF, and the wires' own delay.
  EXPECT_GT(places.gain, 40);
  // Alone, neither of them shortens the way.
  for (const size_t only : {1, 2}) {
    auto one = path;
    one.gates[3 - only].moves = false;
    EXPECT_GT(length(straighten(one, anywhere, 1).at), 190);
  }
  // On the straight way already, they stay.
  const auto straight = chain({{0, 0}, {30, 0}, {70, 0}, {100, 0}});
  EXPECT_LT(straighten(straight, anywhere, 1).gain, 1);
}

TEST(PathMoves, AGateStandsOnlyWhereItCan) {
  const auto path = chain({{0, 0}, {50, 100}, {100, 0}});
  // Nothing fits between the ends below y = 40, and a point there is served by the edge.
  const auto places = straighten(
      path, [](size_t, Spot at) { return std::optional(Spot{at.first, std::max(at.second, 40.)}); }, 1);
  EXPECT_NEAR(places.at[1].second, 40, 1e-9);
  // No place at all: everything stays.
  const auto none = straighten(path, [](size_t, Spot) { return std::optional<Spot>(); }, 1);
  EXPECT_EQ(none.at[1], path.gates[1].at);
  EXPECT_EQ(none.gain, 0);
}

TEST(PathMoves, ReadersOffThePathHoldAGate) {
  auto path = chain({{50, 90}, {50, 100}, {100, 0}});
  path.wires[0].drive = .01;
  // The gate also drives a pin next to where it is now. Away from it, the wire to this pin gets longer.
  const Spot reader{50, 105};
  path.wires[1].rest = point(reader);
  path.goal = 0;
  path.wires[1].readers = {{reader, 1, 1000}};  // with all the time in the world
  const auto free = straighten(path, anywhere, 1);
  EXPECT_LT(free.at[1].second, 100);
  path.wires[1].readers.front().slack = 0;  // it cannot lose anything
  const auto held = straighten(path, anywhere, 1);
  EXPECT_LT(held.gain, free.gain);
  EXPECT_LT(distance(held.at[1], reader), distance(free.at[1], reader));
}

TEST(PathMoves, AnotherInputSetsHowMuchThePathCanGain) {
  auto path = chain({{0, 0}, {50, 100}, {100, 0}});
  // It arrives 5 ps before the signal of the path, from a gate at the present place.
  path.gates[1].sides.push_back({{.drive = 1, .load = 1, .tree = 1, .rest = {}, .readers = {}}, path.gates[1].at, 5});
  const auto places = straighten(path, anywhere, 1);
  const auto alone = straighten(chain({{0, 0}, {50, 100}, {100, 0}}), anywhere, 1);
  EXPECT_GT(places.gain, 0);
  EXPECT_LT(places.gain, alone.gain);
  // Behind a gate that waits for another input anyway, the ones before it have no reason to move.
  auto late = chain({{0, 0}, {50, 100}, {100, 0}, {200, 0}, {250, 100}, {300, 0}});
  late.gates[2].moves = late.gates[3].moves = false;
  EXPECT_NE(straighten(late, anywhere, 1).at[1], late.gates[1].at);
  late.gates[2].sides.push_back({{.drive = 1, .load = 1, .tree = 1, .rest = {}, .readers = {}}, late.gates[2].at, 0});
  const auto still = straighten(late, anywhere, 1);
  EXPECT_EQ(still.at[1], late.gates[1].at);
  EXPECT_NE(still.at[4], late.gates[4].at);
}
}  // namespace
}  // namespace livehd::placement
