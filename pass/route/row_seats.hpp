// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Legal sites for all floating cells of a frame at once.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace livehd::routing {
// A free part of a row: [lo, hi) on its site grid.
struct Row_stretch {
  int64_t y = 0, lo = 0, hi = 0;
  bool margin = false;  // in the margin of a macro: only cells that placement put into one may stand there
};
struct Floating_cell {
  int64_t x = 0, y = 0, width = 0;  // the lower left corner that placement wants, and a whole number of sites
  bool in_margin = false;
};
// The corner of each cell on a legal site, or nothing for a cell without room. The cells come by x. Each joins the stretch where it moves
// least, and the cells before it in that stretch make room (Abacus): they stay in order, and every group of abutting cells stands where its
// cells move least together. `allowed` tells whether a cell may stand in the row at y.
std::vector<std::optional<std::pair<int64_t, int64_t>>> seat_cells(std::vector<Row_stretch> stretches, std::span<const Floating_cell> cells, int64_t site,
                                                                   const std::function<bool(size_t cell, int64_t y)>& allowed);
}  // namespace livehd::routing
