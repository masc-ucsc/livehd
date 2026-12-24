// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "inou/lefdef/physical.hpp"

namespace livehd::synth {
struct Sram_tech;

// Geometry of one reusable master, in integer LEF database units. Signal rectangles
// are in declaration order, alternating west/east and north/south respectively.
struct Sram_layout {
  int64_t width, height;
  std::vector<physical::Rect> lr, tb;
  std::array<std::vector<physical::Rect>, 2> supplies;  // ground, power
};

Sram_layout plan_sram(const Sram_tech&, double area_um2, size_t inputs, size_t outputs_and_clock);

// Sorted, distinct lower coordinates of equal-width terminals on one edge.
// An empty result for a nonempty edge means insufficient capacity.
std::vector<int64_t> distribute_sram_pins(std::span<const int64_t> sites, size_t count, int64_t length, int64_t width, int64_t separation);
}  // namespace livehd::synth
