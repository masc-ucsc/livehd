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
  uint32_t resized = 0;  // tree roots that took another drive strength
  uint32_t copies = 0;   // cells added as copies of a tree root
};

// Bound cell and latch-data loads. Long downstream paths get the shallow branches,
// with ties in netlist order. Region outputs keep the root. An optional byte per
// source exempts primary inputs or disabled boundary trees. A cap below two or a
// library with no buffer leaves the mapped netlist unchanged. `cap_only`: a placement follows, which carries each tree
// as one virtual node and realizes it from positions: only the nets past the cap get a tree here, and no root is
// copied (what a net under the cap gains from a buffer depends on its wires).
Fanout_tree_stats realize_fanout_trees(Cell_netlist& net, const Cell_library& library, uint32_t max_fanout, std::span<const uint8_t> exempt_sources = {},
                                       bool cap_only = false);

}  // namespace livehd::synth
