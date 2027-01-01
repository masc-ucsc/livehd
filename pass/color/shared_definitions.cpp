// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "shared_definitions.hpp"

#include <algorithm>
#include <bit>
#include <functional>
#include <limits>

#include "predict_abc_size.hpp"

namespace livehd::color {
namespace {
using graph_util::sat_add;
using graph_util::sat_mul;

// Three significant bits: a small edit seldom changes the size of a definition here, and so which of them are shared.
uint64_t rounded(uint64_t size) {
  const auto shift = std::max(0, static_cast<int>(std::bit_width(size)) - 3);
  return size >> shift << shift;
}
}  // namespace

size_t dissolve_cheap(std::span<Shared_definition> definitions, unsigned percent, uint64_t per_ram) {
  const auto n = static_cast<uint32_t>(definitions.size());
  // Holders before what they hold. A recursive hierarchy is refused elsewhere: its back edges end the walk.
  std::vector<uint32_t> order;
  std::vector<uint8_t> seen(n, 0);
  const std::function<void(uint32_t)> visit = [&](uint32_t d) {
    if (seen[d]) {
      return;
    }
    seen[d] = 1;
    for (const auto& [other, count] : definitions[d].instances) {
      visit(other);
    }
    order.push_back(d);
  };
  for (uint32_t d = 0; d < n; ++d) {
    visit(d);
  }
  std::ranges::reverse(order);

  std::vector<uint64_t> logic(n), copies(n), rams(n);  // including the definitions dissolved into this one
  const auto measure = [&] {
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
      logic[*it] = rounded(definitions[*it].size);
      rams[*it] = definitions[*it].ram_cells;
      for (const auto& [other, count] : definitions[*it].instances) {
        logic[*it] = sat_add(logic[*it], definitions[other].kept ? 0 : sat_mul(logic[other], count));
        rams[*it] = sat_add(rams[*it], definitions[other].kept ? 0 : sat_mul(rams[other], count));
      }
    }
    // For a kept definition: its places in all that is mapped, each of which would hold a copy.
    std::ranges::fill(copies, 0);
    for (const auto d : order) {
      const auto here = definitions[d].kept ? 1 : copies[d];
      for (const auto& [other, count] : definitions[d].instances) {
        copies[other] = sat_add(copies[other], sat_mul(here, count));
      }
    }
  };
  measure();
  uint64_t total = 0;
  for (uint32_t d = 0; d < n; ++d) {
    total = sat_add(total, definitions[d].kept ? logic[d] : 0);
  }
  auto budget = sat_add(sat_mul(total / 100, percent), (total % 100) * percent / 100);
  // Expose the interface of a repeated RAM bank to its caller. Charge only the logic beyond a
  // small input cone per macro. Reusing a compute block with private RAMs still saves its datapath.
  const auto extra = [&](uint32_t d) {
    const auto allowance = sat_mul(rams[d], per_ram);
    return sat_mul(logic[d] - std::min(logic[d], allowance), copies[d] - std::min<uint64_t>(copies[d], 1));
  };
  for (size_t dissolved = 0;; ++dissolved) {
    uint32_t best = n;
    uint64_t least = std::numeric_limits<uint64_t>::max();
    for (uint32_t d = 0; d < n; ++d) {
      if (definitions[d].kept && definitions[d].optional) {
        if (const auto cost = extra(d); cost < least) {
          best = d;
          least = cost;
        }
      }
    }
    if (best == n || least > budget) {
      return dissolved;
    }
    budget -= least;
    definitions[best].kept = false;
    measure();
  }
}

}  // namespace livehd::color
