// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>

namespace livehd::aegraph {

inline constexpr size_t kMinPriorityDecisions = 8;

// Leaves are ordered from highest priority to lowest, then the fallback.
// Split between adjacent groups so overlapping conditions retain their order.
// Both IRs use the same shape, including on non-power-of-two runs.
template <typename Leaf, typename Merge>
auto priority_tree(size_t decisions, Leaf leaf, Merge merge) {
  const auto build = [&](auto&& self, size_t start, size_t count) -> decltype(leaf(start)) {
    if (count == 1) {
      return leaf(start);
    }
    const auto mid = count / 2;
    const auto hi = self(self, start, mid);
    const auto lo = self(self, start + mid, count - mid);
    return merge(hi, lo, count == decisions + 1);
  };
  return build(build, 0, decisions + 1);
}

}  // namespace livehd::aegraph
