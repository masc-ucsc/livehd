// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cstddef>
#include <vector>

#include "dreamplace/native/placement.hpp"

namespace livehd::placement {
// Moves the cells that lie on a macro or its halo beside it and returns their number. Global placement leaves some there, above all the
// logic of a slow path through a macro with pins on several sides, and neither a route nor the timing of that pose is worth much.
// The nearest edge can be the wrong side for such a cell. The cells with the strongest pulls choose first, and each takes the place
// that keeps its nets and pulled pin pairs shortest, among those in reach where the cells stay below the target density.
// The cells that a later step has placed, of the clock tree or repeaters of long wires, stand where their wire passes. A soft placement
// blockage or the halo of a macro often covers the whole channel between two macros, and only keeps the initial placement out. So only
// the macros themselves are in the way of these cells, and the places without sites. Where the step that gives the cells their sites
// keeps the halos free of all of them (`halos` false), these cells move out as well.
struct Late_cells {
  std::vector<bool> cell;                     // per movable node
  std::vector<std::array<double, 4>> closed;  // xl, yl, xh, yh of the places without sites
  bool halos = true;                          // the halos of the macros are room for these cells
};
size_t clear_macros(DreamPlace::native::Design& d, double target_density, const Late_cells& late = {});
}  // namespace livehd::placement
