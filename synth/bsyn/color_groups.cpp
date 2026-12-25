// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "color_groups.hpp"

#include <algorithm>
#include <map>
#include <numeric>
#include <set>
#include <tuple>

namespace livehd::bsyn {

std::vector<std::vector<uint32_t>> group_colors(std::span<const size_t> sizes, std::span<const Color_net> nets, size_t limit) {
  constexpr size_t kBroadcast = 64;  // a signal that this many colors read says nothing about any two of them
  const auto n = static_cast<uint32_t>(sizes.size());
  std::vector<size_t> size(sizes.begin(), sizes.end());
  std::vector<std::map<uint32_t, double>> common(n);  // the bits in common with each other color
  for (const auto& net : nets) {
    if (net.colors.size() < 2 || net.colors.size() > kBroadcast) {
      continue;
    }
    // Once a net has all of its colors in one group it counts once, whatever their number.
    const auto share = static_cast<double>(net.bits) / static_cast<double>(net.colors.size() - 1);
    for (const auto a : net.colors) {
      for (const auto b : net.colors) {
        if (a != b) {
          common[a][b] += share;
        }
      }
    }
  }

  using Pair = std::tuple<double, uint32_t, uint32_t>;  // the best is the first: less is better, then the lower names
  std::set<Pair> order;
  const auto rank = [&](uint32_t a, uint32_t b, double bits) {
    return Pair{-bits / static_cast<double>(std::max<size_t>(1, size[a] + size[b])), std::min(a, b), std::max(a, b)};
  };
  for (uint32_t a = 0; a < n; ++a) {
    for (const auto& [b, bits] : common[a]) {
      if (a < b) {
        order.insert(rank(a, b, bits));
      }
    }
  }
  std::vector<std::vector<uint32_t>> members(n);
  for (uint32_t i = 0; i < n; ++i) {
    members[i] = {i};
  }
  while (!order.empty()) {
    const auto [score, a, b] = *order.begin();
    order.erase(order.begin());
    if (size[a] > limit || size[b] > limit - size[a]) {
      continue;
    }
    // `b` becomes part of `a`: what either has in common with others is now one number, for a larger size.
    for (const auto& [other, bits] : common[a]) {
      order.erase(rank(a, other, bits));
    }
    for (const auto& [other, bits] : common[b]) {
      order.erase(rank(b, other, bits));
      common[other].erase(b);
      if (other != a) {
        common[a][other] += bits;
        common[other][a] = common[a][other];
      }
    }
    common[a].erase(b);
    common[b].clear();
    size[a] += size[b];
    members[a].insert(members[a].end(), members[b].begin(), members[b].end());
    members[b].clear();
    for (const auto& [other, bits] : common[a]) {
      order.insert(rank(a, other, bits));
    }
  }
  std::erase_if(members, [](const auto& group) { return group.size() < 2; });
  for (auto& group : members) {
    std::ranges::sort(group);
  }
  return members;
}

}  // namespace livehd::bsyn
