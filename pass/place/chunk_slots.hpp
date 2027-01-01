// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "fp_chunks.hpp"

namespace livehd::placement {
// A padded, grid-aligned reservation and the center wanted by the placer.
struct Macro_slot {
  Chunk_box box;
  std::array<double, 2> goal;
};
// Keep a feasible packing at every step. Exchange congruent slots, then
// use the free space on either side to approach the desired positions.
void fit_macro_slots(std::vector<Macro_slot>& slots, Chunk_box bounds, std::array<double, 2> pitch, std::span<const Chunk_box> excluded,
                     std::span<const Chunk_box> pieces = {});
}  // namespace livehd::placement
