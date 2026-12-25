// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Which colors to map as one region, to save area.
//
// Colors that read the same signals, or the logic of each other, need parts of the same functions, and one mapper run builds
// each of them once. The pair with the most bits in common for its size goes first, as in a netlist clustering, so the groups
// grow evenly instead of one of them swallowing its neighbors.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace livehd::bsyn {

// A signal that several colors compute with.
struct Color_net {
  int bits = 1;
  std::vector<uint32_t> colors;  // its readers, and the color of its driver when that is logic. No color twice.
};

// The groups of two or more colors. `sizes` has the size of each color, and a group adds up to `limit` at most.
std::vector<std::vector<uint32_t>> group_colors(std::span<const size_t> sizes, std::span<const Color_net> nets, size_t limit);

}  // namespace livehd::bsyn
