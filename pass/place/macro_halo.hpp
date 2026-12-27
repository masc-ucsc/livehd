// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace livehd::gcell {
// Per-instance exclusion in the final macro orientation, through the GR handoff.
struct Macro_halo {
  int64_t left, bottom, right, top;
  template <typename Rect>
  Rect expand(const Rect& r) const {
    return {r.xl - left, r.yl - bottom, r.xh + right, r.yh + top};
  }
};
using Macro_halos = std::map<std::string, Macro_halo, std::less<>>;

// The margin of a macro keeps logic out. Repeaters may stand in it, except in the quarter next to the macro (in whole
// sites and rows), so that a channel between two macros can carry a buffered wire.
inline Macro_halo repeater_margin(const Macro_halo& margin, int64_t site, int64_t row) {
  const auto part = [](int64_t side, int64_t step) { return (side + 4 * step - 1) / (4 * step) * step; };
  return {part(margin.left, site), part(margin.bottom, row), part(margin.right, site), part(margin.top, row)};
}

inline Macro_halo margin_for(const Macro_halos& halos, std::string_view name, int64_t x, int64_t y) {
  const auto it = halos.find(name);
  return it == halos.end() ? Macro_halo{x, y, x, y} : it->second;
}
}  // namespace livehd::gcell
