// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "macro_seed.hpp"

#include <algorithm>
#include <map>
#include <numeric>
#include <tuple>

#include "quadratic_seed.hpp"

namespace livehd::placement {
std::vector<std::pair<double, double>> macro_seed_targets(const DreamPlace::native::Design& d, const std::vector<std::string>& colors,
                                                          const std::vector<std::string>& names, bool hierarchy_spread,
                                                          const std::vector<std::array<double, 4>>& boxes) {
  namespace dp = DreamPlace::native;
  dp::Design coarse;
  coarse.layout = d.layout;
  const std::array<double, 4> whole{double(d.layout.xl), double(d.layout.yl), double(d.layout.xh), double(d.layout.yh)};
  std::map<std::array<double, 4>, int> box_ids;  // distinct chunk boxes; 0 = the whole layout
  std::vector<std::array<double, 4>> box_of{whole};
  box_ids.emplace(whole, 0);
  const auto box_id = [&](int i) {
    if (boxes.empty() || boxes.at(i)[2] <= boxes.at(i)[0] || boxes.at(i)[3] <= boxes.at(i)[1]) {
      return 0;
    }
    auto [it, fresh] = box_ids.try_emplace(boxes[i], int(box_of.size()));
    if (fresh) {
      box_of.push_back(boxes[i]);
    }
    return it->second;
  };
  std::map<std::tuple<int, bool, std::string, std::string>, int> groups;
  std::vector<int> group(d.node_x.size());
  std::vector<double> area;
  std::vector<int> group_box;  // per coarse movable node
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
    const int b = box_id(i);
    const auto key = std::make_tuple(b, macro, macro ? name : colors.at(i), !macro && (hierarchy_spread || colors.at(i).empty()) ? scope : "");
    auto [it, fresh] = groups.try_emplace(key);
    if (fresh) {
      const auto& box = box_of[b];
      it->second = add((box[0] + box[2]) / 2, (box[1] + box[3]) / 2);
      group_box.push_back(b);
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
  for (int g = 0; g < coarse.num_movable; ++g) {  // a group's center stays in its chunk
    const auto& box = box_of[group_box[g]];
    coarse.node_x[g] = std::clamp(coarse.node_x[g], box[0], box[2]);
    coarse.node_y[g] = std::clamp(coarse.node_y[g], box[1], box[3]);
  }
  // Area-weighted ranks separate hierarchy groups without randomized bisections. Each body's
  // center occupies the midpoint of its share of each axis of its own box, in quadratic coordinate order.
  if (hierarchy_spread) {
    for (int b = 0; b < int(box_of.size()); ++b) {
      std::vector<int> members;
      double total = 0;
      for (int g = 0; g < coarse.num_movable; ++g) {
        if (group_box[g] == b) {
          members.push_back(g);
          total += area[g];
        }
      }
      if (total <= 0) {
        continue;
      }
      const auto spread = [&](std::vector<double>& axis, double lo, double hi) {
        auto order = members;
        std::stable_sort(order.begin(), order.end(), [&](int a, int c) { return axis[a] < axis[c]; });
        double used = 0;
        for (int g : order) {
          axis[g] = lo + (hi - lo) * (used + .5 * area[g]) / total;
          used += area[g];
        }
      };
      spread(coarse.node_x, box_of[b][0], box_of[b][2]);
      spread(coarse.node_y, box_of[b][1], box_of[b][3]);
    }
  }
  std::vector<std::pair<double, double>> targets(d.num_movable);
  for (int i = 0; i < d.num_movable; ++i) {
    targets[i] = {coarse.node_x[group[i]] - d.node_size_x[i] / 2, coarse.node_y[group[i]] - d.node_size_y[i] / 2};
  }
  return targets;
}
}  // namespace livehd::placement
