// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>

#include "dreamplace/native/placement.hpp"

namespace livehd::placement {
// Moves the cells that lie on a macro or its halo beside it and returns their number. Global placement leaves some there, above all the
// logic of a slow path through a macro with pins on several sides, and neither a route nor the timing of that pose is worth much.
// The nearest edge can be the wrong side for such a cell. The cells with the strongest pulls choose first, and each takes the place
// that keeps its nets and pulled pin pairs shortest, among those in reach where the cells stay below the target density.
size_t clear_macros(DreamPlace::native::Design& d, double target_density);
}  // namespace livehd::placement
