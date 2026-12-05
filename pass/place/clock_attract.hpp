// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <span>
#include <vector>

// Clock-driven attraction of flops during global placement (opt-in experiments, docs/placer.html "Clock attraction"):
// the grouping rules of the late leaf pull (synth.place.pcrs.leaf_pull_reach_um, leaf_pull_min, leaf_pull_max) and the
// size bound of the early gate pull (synth.place.pcrs.gate_pull, gate_pull_max). Positions only; no netlist access.
namespace livehd::placement {

// A clock leaf group: the flops one leaf driver feeds and the gate that drives them, when the source is one. `domain`
// tells the gating domains apart (two groups of one domain hang from the same source net).
struct Clock_leaf_group {
  int              gate = -1;
  std::vector<int> members;
  size_t           domain = 0;
};

struct Leaf_group_refine {
  double reach     = 0;  // DBU, Manhattan from the group's median centre; 0: every member is kept
  size_t min_flops = 0;  // a smaller group merges into the nearest group of its domain; 0: no merge
  size_t max_flops = 0;  // a merge may not exceed it, and a larger group keeps only its nearest members; 0: no bound
  [[nodiscard]] bool active() const { return reach > 0 || min_flops > 0 || max_flops > 0; }
};
struct Leaf_group_refine_stats {
  size_t merged = 0, reach_dropped = 0, shed = 0, removed = 0;
};

// Applies the rules in order: merge the small groups (into the nearest group of the same domain whose centre is within
// reach, when reach is set, and whose merged size stays within max_flops), drop the members beyond reach, shed the
// farthest members of a group above max_flops. x and y are member centres indexed by node. Groups left empty are
// removed. Deterministic: groups are visited in order and ties keep the lower index.
Leaf_group_refine_stats refine_leaf_groups(std::vector<Clock_leaf_group>& groups, std::span<const double> x,
                                           std::span<const double> y, const Leaf_group_refine& rule);

}  // namespace livehd::placement
