// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "dreamplace/native/placement.hpp"

namespace livehd::placement {
// Closed bounds on the lower-left origin of a macro, in DBU.
struct Macro_origin_box {
  int64_t xl, yl, xh, yh;
};

// Search the site/row lattice through (tx, ty). Empty regions admit the entire core.
std::optional<std::pair<int64_t, int64_t>> nearest_free_slot(int64_t tx, int64_t ty, int64_t sw, int64_t rh, Macro_origin_box core,
                                                             std::vector<Macro_origin_box> blocked, const std::vector<Macro_origin_box>& regions = {});

// One synthesis color and stable instance name per movable node. Return physical lower-left targets
// in the original array order. Terminals, masks and fixed bodies anchor the coarse solve. boxes (empty, or
// one per movable node: xl, yl, xh, yh; an empty box means the whole layout) keep each node's group, and
// the hierarchy spread, inside its chunk: groups never span two boxes.
std::vector<std::pair<double, double>> macro_seed_targets(const DreamPlace::native::Design& design, const std::vector<std::string>& colors,
                                                          const std::vector<std::string>& names, bool hierarchy_spread,
                                                          const std::vector<std::array<double, 4>>& boxes = {});
}  // namespace livehd::placement
