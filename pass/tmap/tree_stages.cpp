// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tree_stages.hpp"

#include <algorithm>
#include <numeric>

namespace livehd::tmap {
namespace {

struct Item {
  uint64_t weight;
  uint32_t at;  // a use of the part, or a stage
  bool stage;
};

// Deals the items out to as few groups as fit, none with more than `most` loads unless one item alone has more.
std::vector<std::vector<Item>> deal(const std::vector<Item>& items, uint64_t most) {
  std::vector<std::vector<Item>> groups;
  if (std::ranges::all_of(items, [](const Item& item) { return item.weight == 1; })) {
    // Neighbors in the netlist are likely neighbors on the die.
    groups.resize((items.size() + most - 1) / most);
    for (size_t i = 0; i < items.size(); ++i) {
      groups[i * groups.size() / items.size()].push_back(items[i]);
    }
    return groups;
  }
  auto order = items;
  std::ranges::stable_sort(order, std::greater{}, &Item::weight);
  std::vector<uint64_t> loads;
  for (const auto& item : order) {
    const auto room = std::ranges::find_if(loads, [&](uint64_t load) { return load + item.weight <= most; });
    const auto group = static_cast<size_t>(room - loads.begin());
    if (room == loads.end()) {
      loads.push_back(0);
      groups.emplace_back();
    }
    loads[group] += item.weight;
    groups[group].push_back(item);
  }
  // The first group with room fills one after the other. The same number of groups can often share the loads evenly.
  std::vector<std::vector<Item>> even(groups.size());
  std::vector<uint64_t> share(groups.size());
  for (const auto& item : order) {
    const auto group = static_cast<size_t>(std::ranges::min_element(share) - share.begin());
    share[group] += item.weight;
    even[group].push_back(item);
  }
  return std::ranges::max(share) <= std::max(most, order.front().weight) ? even : groups;
}

struct Placed {
  uint32_t height;  // the stages between the pin of the part and its loads
  uint64_t loads;   // on the wire of that pin
  bool driver;      // which is the wire of the driver
};

Placed place(std::vector<Tree_part>& parts, uint32_t index, const Tree_shape& shape) {
  const uint32_t top = shape.levels + (shape.isolated ? 1 : 0);
  std::vector<std::vector<Item>> at(top + 1);
  uint64_t beside = 0;
  uint32_t highest = 0;
  bool driver = index == 0;
  for (uint32_t u = 0; u < parts[index].uses.size(); ++u) {
    if (const auto inner = parts[index].uses[u].part; inner != Tree_part::none) {
      const auto placed = place(parts, inner, shape);
      auto& use = parts[index].uses[u];
      use.weight = static_cast<uint32_t>(placed.loads);
      use.kept = placed.driver;
      if (!use.kept) {
        at[placed.height].push_back({placed.loads, u, false});
        highest = std::max(highest, placed.height);
      }
    } else if (const auto& use = parts[index].uses[u]; !use.kept) {
      at[0].push_back({use.weight, u, false});
    }
    if (const auto& use = parts[index].uses[u]; use.kept) {
      beside += use.weight;
      driver = true;
    }
  }
  auto& part = parts[index];
  for (uint32_t height = 0;; ++height) {
    uint64_t loads = 0;
    for (const auto& item : at[height]) {
      loads += item.weight;
    }
    if (height == top) {
      return {height, beside + loads, true};
    }
    const auto most = height < shape.levels ? shape.branch : shape.isolated;
    if (!driver && height >= highest && loads <= most) {
      return {height, loads, false};
    }
    for (const auto& group : loads == 0 ? std::vector<std::vector<Item>>{} : deal(at[height], most)) {
      if (group.size() == 1 && group.front().weight == 1) {
        at[height + 1].push_back(group.front());  // a buffer in front of one load isolates nothing
        continue;
      }
      const auto stage = static_cast<uint32_t>(part.stages.size());
      part.stages.push_back(Tree_part::none);
      for (const auto& item : group) {
        (item.stage ? part.stages[item.at] : part.uses[item.at].stage) = stage;
      }
      at[height + 1].push_back({1, stage, true});
    }
  }
}

}  // namespace

uint64_t place_stages(std::vector<Tree_part>& parts, const Tree_shape& shape) {
  for (auto& part : parts) {
    part.stages.clear();
    for (auto& use : part.uses) {
      use.stage = Tree_part::none;
    }
  }
  return place(parts, 0, shape).loads;
}

}  // namespace livehd::tmap
