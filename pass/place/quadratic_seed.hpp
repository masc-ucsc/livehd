// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "dreamplace/native/placement.hpp"

namespace livehd::placement {
// Bound-to-bound wirelength relaxation on movable standard cells before global placement.
void quadratic_seed(DreamPlace::native::Design& design, unsigned rounds);
}
