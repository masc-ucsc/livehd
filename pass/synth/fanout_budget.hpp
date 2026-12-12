// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The share of synth.fanout.max a net that crosses regions leaves to each region that reads it. A region bounds only
// its own loads: a net read by N regions, each tree capped at max_fanout, leaves its driver up to N * max_fanout loads.
// The cap is split instead. Each reading group (a color of a graph, or a black-box instance) asks for as many slots as
// it has readers; when the asks exceed the cap, every group gets the same water level L (a group under it keeps what it
// asked for, the rest share what is left), and each region's tree root takes at most L loads, so the driver sees about
// max_fanout. Primary inputs are not split: their fanout is a virtual tree in which each region is one load, and a
// region trees its share of it under the whole cap.
#include <cstdint>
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
};

// The share of the net driven by `driver` (a pin of `graph`). A graph input of an instantiated graph is followed to
// its driver in the parent when the graph has one instance; a graph input of a design root is a primary input (cap 0).
// A sink that is wiring (a constant slice, a sign extension, a concatenation) passes its readers on; a clock pin is not
// a data load.
[[nodiscard]] Fanout_share crossing_fanout_share(const hhds::Graph* graph, const hhds::Pin_class& driver, uint32_t max_fanout, const Instance_index& instances);

// The water level: the largest L with sum(min(ask_i, L)) <= cap, at least 1. 0 when every ask fits or there is one.
[[nodiscard]] uint32_t fanout_water_level(std::vector<uint64_t> asks, uint32_t cap);

}  // namespace livehd::synth
