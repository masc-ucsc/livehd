// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "macro_seed.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <numeric>
#include <tuple>

#include "quadratic_seed.hpp"

namespace livehd::placement {
std::optional<std::pair<int64_t, int64_t>> nearest_free_slot(int64_t tx, int64_t ty, int64_t sw, int64_t rh, Macro_origin_box core,
                                                             std::vector<Macro_origin_box> blocked, const std::vector<Macro_origin_box>& regions) {
  // A nearest legal row is either the closest row of its region or the first
  // row past an obstacle. Otherwise one step toward ty keeps the same x legal.
  const auto down = [](int64_t v, int64_t origin, int64_t step) {
    const auto rem = (v - origin) % step;
    return v - (rem < 0 ? rem + step : rem);
  };
  const auto up = [&](int64_t v, int64_t origin, int64_t step) { return down(v + step - 1, origin, step); };
  std::ranges::sort(blocked, {}, &Macro_origin_box::xl);
  std::optional<std::pair<int64_t, int64_t>> best;
  // Preserve the row walk's ties: smaller vertical distance, then +y, then +x.
  const auto rank = [&](int64_t x, int64_t y) { return std::tuple{std::abs(y - ty) + std::abs(x - tx), std::abs(y - ty), -y, -x}; };
  const auto search = [&](Macro_origin_box region) {
    const auto xl = up(std::max(core.xl, region.xl), tx, sw), xh = down(std::min(core.xh, region.xh), tx, sw);
    const auto yl = up(std::max(core.yl, region.yl), ty, rh), yh = down(std::min(core.yh, region.yh), ty, rh);
    if (xl > xh || yl > yh) {
      return;
    }
    std::vector<int64_t> rows{std::clamp(ty, yl, yh)};
    for (const auto& b : blocked) {
      if (b.xh < xl || b.xl > xh || b.yh < yl || b.yl > yh) {
        continue;
      }
      if (b.yl > yl) {
        rows.push_back(down(b.yl - 1, ty, rh));
      }
      if (b.yh < yh) {
        rows.push_back(up(b.yh + 1, ty, rh));
      }
    }
    const auto closest = std::clamp(tx, xl, xh);
    std::ranges::sort(rows, {}, [&](int64_t y) { return rank(closest, y); });
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    for (const int64_t y : rows) {
      if (best && rank(closest, y) >= rank(best->first, best->second)) {
        break;
      }
      // Subtract the sorted blocked intervals, considering just the nearest
      // site of each gap. Cost is independent of the number of sites in a gap.
      int64_t left = xl;
      const auto gap = [&](int64_t right) {
        if (left <= right) {
          const auto x = std::clamp(tx, left, right);
          if (!best || rank(x, y) < rank(best->first, best->second)) {
            best = {x, y};
          }
        }
      };
      for (const auto& b : blocked) {
        if (left > xh || b.xl > xh) {
          break;
        }
        if (b.xh < left || b.yl > y || b.yh < y) {
          continue;
        }
        gap(down(b.xl - 1, tx, sw));
        left = up(b.xh + 1, tx, sw);
      }
      gap(xh);
    }
  };
  if (regions.empty()) {
    search(core);
  } else {
    for (const auto& region : regions) {
      search(region);
    }
  }
  return best;
}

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
