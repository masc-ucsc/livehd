// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "inou/lefdef/physical.hpp"

namespace livehd::placement {
struct Cell_move {
  size_t component;
  int64_t x, y;  // proposed lower-left in DBU, before terminal legalization
};

// Taking single stages out of a full tile leaves a chain of buffers that goes back and forth between its old and its new tile. Every way adds a
// delay that nobody planned, and in a chain that delays a clock they add up. So the stages of the same master trade the places that the moves
// give them until the chain passes each place once. Only chains with a moved stage change, and the same places get taken.
void order_chains(const physical::Floorplan& frame, const physical::Technology& tech, std::vector<Cell_move>& moves);
}  // namespace livehd::placement
