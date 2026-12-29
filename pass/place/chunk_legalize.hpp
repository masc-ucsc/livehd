// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <vector>

#include "terminal_legalize.hpp"

namespace livehd::placement {
// Assigned footprint rectangles in DBU, indexed by Floorplan::components.
// An empty span for a component leaves it subject to the ordinary row rules.
using Chunk_regions = std::span<const std::array<double, 4>>;
bool chunk_contains(Chunk_regions home, const physical::Rect& body);
std::vector<physical::Rect> inscribed_rectangles(Chunk_regions home);

// Intersect the final row solver's existing holds and movement domains with
// each home, accounting for the width and height of the current master.
void restrict_chunk_domains(const physical::Technology&, const physical::Floorplan&, std::span<const Chunk_regions> homes, Terminal_legalize_options&);

// Repack a placed frame within the same homes. Fixed cells, macros and
// infrastructure retain their poses. Failure leaves the frame unchanged.
size_t legalize_chunk_cells(const physical::Technology&, physical::Floorplan&, std::span<const Chunk_regions> homes, const Occupancy_controls&);
}  // namespace livehd::placement
