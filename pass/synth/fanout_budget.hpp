// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Word-level estimate for independently mapped colors. One remote receiver gets a single input slot.
// Multiple receivers leave distribution to the driving color. The water level estimates each reader's
// share before the integrated binding can count actual bit loads.
#include <cstdint>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "hhds/graph.hpp"

namespace livehd::synth {

// Every instance of each instantiated graph, for walks that leave a definition through a graph port.
using Instance_index = absl::flat_hash_map<hhds::Gid, std::vector<hhds::Node_class>>;

struct Fanout_share {
  uint32_t groups = 0;  // regions (and black boxes) that read the net
  uint64_t loads = 0;   // their readers, at word level (a pre-mapping estimate)
  // The most loads a region's tree root on this net may take; 0 = the whole cap (the net fits, one group reads it, a
  // primary input drives it, or the walk gave up).
  uint32_t cap = 0;
  uint32_t receivers = 0;  // reading groups outside the driver, excluding top outputs
  std::vector<uint64_t> asks;  // the loads of each group: fanout_water_level(asks, limit) is `cap` under another limit
};

// The share of the net driven by `driver` (a pin of `graph`). A graph input of an instantiated graph is followed to
// its driver in the parent when the graph has one instance; a graph input of a design root is a primary input (cap 0).
// A sink that is wiring (a constant slice, a sign extension, a concatenation) passes its readers on; a clock pin is not
// a data load.
[[nodiscard]] Fanout_share crossing_fanout_share(const hhds::Graph* graph, const hhds::Pin_class& driver, uint32_t max_fanout, const Instance_index& instances);

// The shares asked for so far, under any limit (`cap` is for a limit of 2; take the level from `asks`).
class Fanout_shares {
public:
  const Fanout_share& of(const hhds::Graph* graph, const hhds::Pin_class& driver, const Instance_index& instances);

private:
  // The key names the graph too: pins of two graphs compare equal when their ids do.
  absl::flat_hash_map<std::pair<hhds::Gid, hhds::Pin_class>, Fanout_share> shares_;
};

// The water level: the largest L with sum(min(ask_i, L)) <= cap, at least 1. 0 when every ask fits or there is one.
[[nodiscard]] uint32_t fanout_water_level(std::vector<uint64_t> asks, uint32_t cap);

}  // namespace livehd::synth
