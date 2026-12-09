// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "macro_seed.hpp"

#include <algorithm>
#include <map>
#include <numeric>
#include <tuple>

#include "quadratic_seed.hpp"

namespace livehd::placement {
std::vector<std::pair<double, double>> macro_seed_targets(const DreamPlace::native::Design& d, const std::vector<std::string>& colors,
                                                          const std::vector<std::string>& names, bool hierarchy_spread) {
  namespace dp = DreamPlace::native;
  dp::Design coarse;
  coarse.layout = d.layout;
  std::map<std::tuple<bool, std::string, std::string>, int> groups;
  std::vector<int> group(d.node_x.size());
  std::vector<double> area;
  const auto add = [&](double x, double y) {
    const int id = coarse.node_x.size();
    coarse.node_x.push_back(x);
    coarse.node_y.push_back(y);
    area.push_back(0);
    return id;
  };
  for (int i = 0; i < d.num_movable; ++i) {
    const auto& name = names.at(i);
    const auto sep = name.rfind('.');
    const bool macro = d.node_macro.at(i);
    const auto scope = sep == std::string::npos ? name : name.substr(0, sep);
    const auto key = std::make_tuple(macro, macro ? name : colors.at(i), !macro && (hierarchy_spread || colors.at(i).empty()) ? scope : "");
    auto [it, fresh] = groups.try_emplace(key);
    if (fresh) {
      it->second = add((d.layout.xl + d.layout.xh) / 2, (d.layout.yl + d.layout.yh) / 2);
    }
    group[i] = it->second;
    area[group[i]] += d.node_size_x[i] * d.node_size_y[i];
  }
  coarse.num_movable = coarse.node_x.size();
  for (size_t i = d.num_movable; i < group.size(); ++i) {
    group[i] = add(d.node_x[i] + d.node_size_x[i] / 2, d.node_y[i] + d.node_size_y[i] / 2);
  }
  coarse.node_size_x.resize(area.size());
  coarse.node_size_y.resize(area.size());
  std::vector<int> endpoints;
  for (size_t n = 0; n + 1 < d.flat_net2pin_start.size(); ++n) {
    if (!d.net_mask.empty() && !d.net_mask[n]) {
      continue;
    }
    endpoints.clear();
    for (int j = d.flat_net2pin_start[n]; j < d.flat_net2pin_start[n + 1]; ++j) {
      endpoints.push_back(group[d.pin2node[d.flat_net2pin[j]]]);
    }
    std::sort(endpoints.begin(), endpoints.end());
    endpoints.erase(std::unique(endpoints.begin(), endpoints.end()), endpoints.end());
    if (endpoints.size() < 2) {
      continue;
    }
    for (int g : endpoints) {
      coarse.flat_net2pin.push_back(coarse.pin2node.size());
      coarse.pin2node.push_back(g);
    }
    coarse.flat_net2pin_start.push_back(coarse.pin2node.size());
  }
  coarse.pin_offset_x.resize(coarse.pin2node.size());
  coarse.pin_offset_y.resize(coarse.pin2node.size());
  quadratic_seed(coarse, 5);
  // Area-weighted ranks separate hierarchy groups without randomized bisections. Each body's
  // center occupies the midpoint of its share of each axis, in quadratic coordinate order.
  const double total = std::accumulate(area.begin(), area.end(), 0.);
  if (hierarchy_spread && total > 0) {
    const auto spread = [&](std::vector<double>& axis, double lo, double hi) {
      std::vector<int> order(coarse.num_movable);
      std::iota(order.begin(), order.end(), 0);
      std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return axis[a] < axis[b]; });
      double used = 0;
      for (int g : order) {
        axis[g] = lo + (hi - lo) * (used + .5 * area[g]) / total;
        used += area[g];
      }
    };
    spread(coarse.node_x, d.layout.xl, d.layout.xh);
    spread(coarse.node_y, d.layout.yl, d.layout.yh);
  }
  std::vector<std::pair<double, double>> targets(d.num_movable);
  for (int i = 0; i < d.num_movable; ++i) {
    targets[i] = {coarse.node_x[group[i]] - d.node_size_x[i] / 2, coarse.node_y[group[i]] - d.node_size_y[i] / 2};
  }
  return targets;
}
}  // namespace livehd::placement
