// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cstddef>
#include <functional>
#include <span>
#include <utility>
#include <vector>

#include "pass/place/pcrs/clock_tree.hpp"

namespace livehd::pcrs {
// What a way of the clock costs in time, horizontally and vertically.
struct Clock_way_cost {
  using Place = std::pair<double, double>;
  std::array<double, 2> repeated_ps_um{};  // a wire with a stage wherever one helps
  // A wire without a stage from one place to the next one away from the source; infinite when no driver has room at the first one and
  // reaches the other.
  std::function<double(const Place& from, const Place& to)> bare_ps;
  double stage_um = 0;  // the distance between the stages of a long wire
  double share = .9;    // of the way to a place, that a branch from there pays (0: least wire, 1: shortest ways)
};
// A place where a stage can stand. The ways from all of them to the source are a tree.
struct Clock_place {
  double x = 0, y = 0;
  size_t up = 0;                 // the next place towards the source; at the source this one
  std::vector<size_t> leaves{};  // the leaves whose ways begin here
};
// Ways from the source to the leaves, about as short as the obstacles allow. Every place comes before the one above it, so the source is
// the last. Empty when a leaf cannot be reached.
std::vector<Clock_place> clock_ways(std::span<const std::pair<double, double>> leaves, std::pair<double, double> source,
                                    std::span<const Clock_obstacle> obstacles, const Clock_way_cost& cost);
}  // namespace livehd::pcrs
