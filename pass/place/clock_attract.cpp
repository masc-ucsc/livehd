// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_attract.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

namespace livehd::placement {
namespace {
// The coordinate-wise median of a group's members: one far member does not move it.
std::pair<double, double> median_centre(const std::vector<int>& members, std::span<const double> x, std::span<const double> y) {
  std::vector<double> xs, ys;
  xs.reserve(members.size());
  ys.reserve(members.size());
  for (const int m : members) {
    xs.push_back(x[m]);
    ys.push_back(y[m]);
  }
  const auto median = [](std::vector<double>& v) {
    std::ranges::sort(v);
    return v.size() % 2 ? v[v.size() / 2] : std::midpoint(v[v.size() / 2 - 1], v[v.size() / 2]);
  };
  return {median(xs), median(ys)};
}
double distance(std::pair<double, double> c, std::span<const double> x, std::span<const double> y, int m) {
  return std::abs(x[m] - c.first) + std::abs(y[m] - c.second);
}
}  // namespace

Leaf_group_refine_stats refine_leaf_groups(std::vector<Clock_leaf_group>& groups, std::span<const double> x,
                                           std::span<const double> y, const Leaf_group_refine& rule) {
  Leaf_group_refine_stats stats;
  if (!rule.active()) {
    return stats;
  }
  std::vector<std::pair<double, double>> centre(groups.size());
  for (size_t g = 0; g < groups.size(); ++g) {
    if (!groups[g].members.empty()) {
      centre[g] = median_centre(groups[g].members, x, y);
    }
  }
  if (rule.min_flops > 0) {
    for (size_t g = 0; g < groups.size(); ++g) {
      const size_t n = groups[g].members.size();
      if (n == 0 || n >= rule.min_flops) {
        continue;
      }
      size_t best = groups.size();
      double best_distance = std::numeric_limits<double>::infinity();
      for (size_t h = 0; h < groups.size(); ++h) {
        if (h == g || groups[h].members.empty() || groups[h].domain != groups[g].domain
            || (rule.max_flops > 0 && groups[h].members.size() + n > rule.max_flops)) {
          continue;
        }
        const double dist = std::abs(centre[h].first - centre[g].first) + std::abs(centre[h].second - centre[g].second);
        if ((rule.reach <= 0 || dist <= rule.reach) && dist < best_distance) {
          best          = h;
          best_distance = dist;
        }
      }
      if (best == groups.size()) {
        continue;
      }
      auto& into = groups[best].members;
      into.insert(into.end(), groups[g].members.begin(), groups[g].members.end());
      groups[g].members.clear();
      centre[best] = median_centre(into, x, y);
      ++stats.merged;
    }
  }
  for (size_t g = 0; g < groups.size(); ++g) {
    auto& members = groups[g].members;
    if (members.empty()) {
      continue;
    }
    if (rule.reach > 0) {
      const auto c      = centre[g];
      const auto before = members.size();
      std::erase_if(members, [&](int m) { return distance(c, x, y, m) > rule.reach; });
      stats.reach_dropped += before - members.size();
    }
    if (rule.max_flops > 0 && members.size() > rule.max_flops) {
      const auto c = members.empty() ? centre[g] : median_centre(members, x, y);
      std::ranges::stable_sort(members, {}, [&](int m) { return distance(c, x, y, m); });
      stats.shed += members.size() - rule.max_flops;
      members.resize(rule.max_flops);
    }
  }
  const auto before = groups.size();
  std::erase_if(groups, [](const Clock_leaf_group& g) { return g.members.empty(); });
  stats.removed = before - groups.size();
  return stats;
}

}  // namespace livehd::placement
