// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tie_groups.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <tuple>
namespace livehd::placement {
std::vector<std::vector<size_t>> share_tie_cells(std::span<const Constant_input> inputs, double window, size_t most) {
  if (!(window > 0) || most == 0) {
    throw std::invalid_argument("a tie cell needs a window and at least one input");
  }
  std::vector<std::vector<size_t>> groups;
  std::map<std::tuple<std::string_view, int64_t, int64_t>, std::vector<size_t>> squares;
  for (size_t i = 0; i < inputs.size(); ++i) {
    const auto& input = inputs[i];
    if (input.block.empty()) {
      groups.push_back({i});
    } else {
      squares[{input.block, int64_t(std::floor(input.x / window)), int64_t(std::floor(input.y / window))}].push_back(i);
    }
  }
  for (auto& [square, members] : squares) {
    std::ranges::sort(members, {}, [&](size_t i) { return std::tuple(inputs[i].y, inputs[i].x, std::string_view(inputs[i].pin), i); });
    // Equal shares: a full group and a rest of one would only move the rest's cell away.
    const auto shares = (members.size() + most - 1) / most;
    for (size_t share = 0; share < shares; ++share) {
      groups.emplace_back(members.begin() + ptrdiff_t(members.size() * share / shares), members.begin() + ptrdiff_t(members.size() * (share + 1) / shares));
    }
  }
  return groups;
}
}  // namespace livehd::placement
