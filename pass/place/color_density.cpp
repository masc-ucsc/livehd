// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "color_density.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

namespace livehd::placement {
namespace {
constexpr double max_change = .05;
constexpr double minimum_spread = .01;
}  // namespace

std::vector<Density_group> density_groups(const std::vector<Density_color>& colors, const std::map<std::vector<int>, unsigned>& shared) {
  // Keep hyperedges intact. Each signal votes once per neighbor, discounted
  // by fanout, even when several group members touch the same signal.
  struct Signal {
    const std::vector<int>& ends;
    int64_t weight;
    int visited = -1;
  };
  std::vector<Signal> signals;
  std::vector<std::vector<size_t>> incident(colors.size());
  for (const auto& [ends, count] : shared) {
    if (ends.size() < 2 || !count) {
      continue;
    }
    for (int i : ends) {
      if (colors.at(i).cells) {
        incident[i].push_back(signals.size());
      }
    }
    // Fixed point keeps tie breaking independent of signal traversal order.
    signals.push_back({ends, (int64_t(count) << 20) / int64_t(ends.size() - 1)});
  }

  std::vector<int> order;
  for (size_t i = 0; i < colors.size(); ++i) {
    if (colors[i].cells) {
      order.push_back(i);
    }
  }
  // Already-large colors stand alone. Grow the largest remaining samples
  // first, with stable selectors deciding ties across netlist reorderings.
  std::sort(order.begin(), order.end(), [&](int a, int b) {
    if (colors[a].cells != colors[b].cells) {
      return colors[a].cells > colors[b].cells;
    }
    return std::tie(colors[a].home, colors[a].id) < std::tie(colors[b].home, colors[b].id);
  });
  std::vector<Density_group> result;
  std::vector<int> owner(colors.size(), -1);
  for (int seed : order) {
    if (owner[seed] != -1) {
      continue;
    }
    const int current = result.size();
    Density_group group;
    std::map<int, int64_t> affinity, neighbors;
    std::set<std::tuple<int64_t, std::string_view, int>> frontier;
    int pick = seed;
    for (;;) {
      owner[pick] = current;
      group.colors.push_back(pick);
      group.cells += colors[pick].cells;
      if (group.cells >= density_min_cells) {
        break;
      }
      for (auto index : incident[pick]) {
        auto& signal = signals[index];
        if (signal.visited == seed) {
          continue;
        }
        signal.visited = seed;
        std::set<int> seen;
        for (int i : signal.ends) {
          const auto& c = colors[i];
          if (!c.cells || c.home != colors[seed].home || owner[i] == current || owner[i] == -2) {
            continue;
          }
          if (owner[i] >= 0) {
            if (seen.insert(owner[i]).second) {
              neighbors[owner[i]] += signal.weight;
            }
            continue;
          }
          auto& weight = affinity[i];
          frontier.erase({-weight, c.id, i});
          weight += signal.weight;
          frontier.emplace(-weight, c.id, i);
        }
      }
      if (frontier.empty()) {
        break;
      }
      pick = std::get<2>(*frontier.begin());
      frontier.erase(frontier.begin());
    }
    if (group.cells >= density_min_cells) {
      result.push_back(std::move(group));
      continue;
    }
    // Absorb a connected remainder into its strongest adjacent group.
    // A smaller isolated component supplies no density evidence.
    const auto strongest = std::ranges::max_element(neighbors, {}, [](const auto& item) { return item.second; });
    const int target = strongest == neighbors.end() ? -2 : strongest->first;
    for (int i : group.colors) {
      owner[i] = target;
      if (target >= 0) {
        result[target].colors.push_back(i);
        result[target].cells += colors[i].cells;
      }
    }
  }
  for (auto& group : result) {
    for (int i : group.colors) {
      group.pressure += colors[i].pressure * colors[i].cells;
    }
    group.pressure /= group.cells;
  }
  return result;
}

static std::map<std::string, double> exchange_space(const std::vector<Density_color>& colors, const std::vector<Density_group>& groups, bool across_homes,
                                                    double headroom, size_t minimum) {
  struct Sample {
    const Density_group& group;
    double reserve, max_shrink, max_grow;
    // All members keep their relative densities. The densest member
    // limits how much space this group can give to another.
    double change(double reference) const { return std::clamp(group.pressure - reference, -max_shrink, max_grow); }
  };
  const double limit = headroom > 0 ? std::min(max_change, headroom) : max_change;
  std::map<std::string_view, std::vector<Sample>> pools;
  for (const auto& group : groups) {
    if (group.cells < minimum || group.colors.empty() || !std::isfinite(group.pressure)) {
      continue;
    }
    // Compression by a fraction f scales demand by 1 / (1 - f). Even a
    // relatively quiet group must keep enough room for its measured load.
    double reserve = 0, shrink = headroom > 0 ? std::clamp(1 - group.pressure, 0., limit) : limit;
    const auto& home = colors.at(group.colors.front()).home;
    for (int i : group.colors) {
      const auto& c = colors.at(i);
      if (!(c.area > 0 && c.density > 0 && c.density <= 1) || c.home != home) {
        reserve = 0;
        break;
      }
      reserve += c.area / c.density;
      // A proposal must leave some headroom even at high initial fill.
      shrink = std::min(shrink, 1 - std::nextafter(c.density, 1.));
    }
    if (reserve > 0 && std::isfinite(reserve)) {
      pools[across_homes ? std::string_view{} : std::string_view(home)].push_back({group, reserve, shrink, limit});
    }
  }
  std::map<std::string, double> proposal;
  for (const auto& [home, pool] : pools) {
    auto [low, high] = std::ranges::minmax_element(pool, {}, [](const Sample& s) { return s.group.pressure; });
    double lo = low->group.pressure, hi = high->group.pressure;
    if (hi - lo < minimum_spread) {
      continue;
    }
    // Net area transfer decreases monotonically as the pressure reference
    // rises. Balance after applying both the 5% limit and density headroom.
    for (int iteration = 0; iteration < 56; ++iteration) {
      const double mid = std::midpoint(lo, hi);
      double delta = 0;
      for (const auto& s : pool) {
        delta += s.reserve * s.change(mid);
      }
      if (delta > 0) {
        lo = mid;
      } else {
        hi = mid;
      }
    }
    const double reference = std::midpoint(lo, hi);
    for (const auto& s : pool) {
      const double change = s.change(reference);
      if (std::abs(change) > 1e-12) {
        for (int i : s.group.colors) {
          const auto& c = colors[i];
          proposal.emplace(c.id, c.density / (1 + change));
        }
      }
    }
  }
  return proposal;
}
std::map<std::string, double> density_proposal(const std::vector<Density_color>& colors, const std::vector<Density_group>& groups, bool across_homes,
                                               double headroom) {
  return exchange_space(colors, groups, across_homes, headroom, density_min_cells);
}

size_t density_sample_size(size_t cells) { return std::min<size_t>(64, std::ceil(std::sqrt(double(cells)))); }

Density_prediction predict_density(const std::vector<Density_color>& colors, const std::vector<Density_group>& groups, std::span<const double> pressure) {
  Density_prediction result;
  if (pressure.size() != colors.size()) {
    return result;
  }
  // Connected groups supply a prior for small colors. Retain the measured
  // lower bound for congested colors, which must never donate space.
  std::map<std::string, std::vector<Density_group>> homes;
  for (const auto& group : groups) {
    if (group.cells < density_min_cells || group.colors.empty() || !std::isfinite(group.pressure)) {
      continue;
    }
    for (int i : group.colors) {
      const auto& c = colors.at(i);
      if (!c.cells || !(c.area > 0 && c.density > 0 && c.density <= 1) || !std::isfinite(pressure[i]) || pressure[i] < 0) {
        continue;
      }
      const double confidence = std::min(1., double(density_sample_size(c.cells)) / 32);
      const double p = std::lerp(group.pressure, pressure[i], confidence);
      homes[c.home].push_back({{i}, c.cells, pressure[i] >= 1 ? std::max(pressure[i], p) : p});
    }
  }
  for (const auto& [home, local] : homes) {
    // At fixed demand, load per area scales as target / base. Minimize
    // the integral of squared load over the new reservations. Charge the
    // actual observations, independent of the prior used for proposals.
    const auto cost = [&](const auto& targets) {
      double total = 0;
      for (const auto& item : local) {
        const int i = item.colors.front();
        const auto& c = colors[i];
        auto it = targets.find(c.id);
        const double scale = it == targets.end() ? 1. : it->second / c.density;
        if (scale > 1 && pressure[i] * scale > 1) {
          return std::numeric_limits<double>::infinity();
        }
        total += c.area / c.density * pressure[i] * pressure[i] * scale;
      }
      return total;
    };
    std::map<std::string, double> best;
    double score = cost(best);
    double& step = result.step[home];
    for (double limit : {.0125, .025, max_change}) {
      auto proposal = exchange_space(colors, local, false, limit, 1);
      const double trial = cost(proposal);
      if (trial < score && !proposal.empty()) {
        step = limit;
        score = trial;
        best = std::move(proposal);
      }
    }
    result.targets.merge(best);
  }
  return result;
}
}  // namespace livehd::placement
