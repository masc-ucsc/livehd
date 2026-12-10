// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Post-mapping data fanout trees. The tree bounds each driver's electrical fanout
// before placement. Placement can virtualize it and choose physical buffer sites.
#include <cstdint>
#include <span>

#include "cell_netlist.hpp"

namespace livehd::synth {

struct Fanout_tree_stats {
  uint32_t nets = 0;     // signals that got a tree
  uint32_t buffers = 0;  // buffers added
  uint32_t levels = 0;   // deepest tree
};

// Bound cell and latch-data loads. Long downstream paths get the shallow branches,
// with ties in netlist order. Region outputs keep the root. An optional byte per
// source exempts primary inputs or disabled boundary trees. A cap below two or a
// library with no buffer leaves the mapped netlist unchanged.
Fanout_tree_stats realize_fanout_trees(Cell_netlist& net, const Cell_library& library, uint32_t max_fanout, std::span<const uint8_t> exempt_sources = {});

}  // namespace livehd::synth
