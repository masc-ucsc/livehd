// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <string>
#include <utility>
#include <vector>

#include "dreamplace/native/placement.hpp"

namespace livehd::placement {
// One synthesis color and stable instance name per movable node. Return physical lower-left targets
// in the original array order. Terminals, masks and fixed bodies anchor the coarse solve. boxes (empty, or
// one per movable node: xl, yl, xh, yh; an empty box means the whole layout) keep each node's group, and
// the hierarchy spread, inside its chunk: groups never span two boxes.
std::vector<std::pair<double, double>> macro_seed_targets(const DreamPlace::native::Design& design, const std::vector<std::string>& colors,
                                                          const std::vector<std::string>& names, bool hierarchy_spread,
                                                          const std::vector<std::array<double, 4>>& boxes = {});
}  // namespace livehd::placement
