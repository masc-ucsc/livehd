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
  uint32_t buffers = 0;  // tree cells added: buffers and inverters
  uint32_t inverters = 0;     // of those, the inverters
  uint32_t levels = 0;        // deepest tree
  uint32_t resized = 0;       // tree roots that took another drive strength
  uint32_t complemented = 0;  // tree roots replaced by their complement cell, over an odd inverter tree
  uint32_t copies = 0;        // cells added as copies of a tree root
};

// Bound cell and latch-data loads. Long downstream paths get the shallow branches,
// with ties in netlist order. Region outputs keep the root. An optional byte per
// source exempts primary inputs or disabled boundary trees. A cap below two or a
// library with no buffer leaves the mapped netlist unchanged. With the library's electrical view
// (Cell_library::characterize_trees) buffers and inverters are one family of tree cells: a level is either, every load
// sees an even number of inversions, and a root may become its complement cell over an odd tree, whichever chain the
// cell delays favor. `cap_only`: a placement follows, which carries each tree as one virtual node and realizes it from
// positions: only the nets past the cap get a tree here, of buffers alone, and no root is copied or complemented (what
// a net under the cap gains from a buffer depends on its wires).
//
// `root_caps` (by signal, 0 or past the end = max_fanout) lowers the loads a tree root itself may take: a net that also
// feeds other regions keeps only its share of the cap here (fanout_budget.hpp), and the levels below the root use the
// whole cap.
Fanout_tree_stats realize_fanout_trees(Cell_netlist& net, const Cell_library& library, uint32_t max_fanout, std::span<const uint8_t> exempt_sources = {},
                                       bool cap_only = false, std::span<const uint32_t> root_caps = {});

}  // namespace livehd::synth
