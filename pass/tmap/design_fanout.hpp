// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Fanout trees for the nets that cross regions of a mapped hierarchy (synth.fanout.trees=post, synthesis-only runs).
//
// The tree built when a region is mapped (pass/synth/fanout_trees.hpp) sees the loads of one region. A net read by a
// few cells in each of many regions is under the cap in every one of them and far over it in the design: nobody
// buffers it, and one small cell drives a hundred pins. This pass sees the design. The mapped hierarchy is bound in
// place as the timer binds it, and the loads of a net over the cap are grouped by where they sit: the loads next to the
// driver (already bounded by the region's own tree) and, for every other region the net enters, the loads behind that
// entry. An entry with two or more loads gets one buffer inside its region, with a balanced tree below it past the cap,
// so the driver sees one pin per region instead of every load. Buffers and inverters are one family of tree cells: when
// the library's inverter drives a stage of loads faster than its buffer, two levels of a tree are a pair of inverter
// levels (two stages where two buffers are four), and only a level left over is a buffer.
//
// Primary inputs are not buffered (their driver is outside the design), and a net with a clock pin among its loads is
// left alone. A region instantiated more than once is edited once: its occurrences share the tree.
//
// A net that enters more regions than the cap is still over it after the entries. When the driver's region hands it
// out through many uses (ports, or a bus that repeats the net bit after bit, which the parent deals out to the
// readers), those uses get a buffer tree in the driver's region, each use weighted by its share of the loads outside.
// A net that leaves through one use that alone carries more than the cap is the parent's to split and is counted
// (Design_fanout_stats::over).
//
// A run with placement does not call this: the placer strips synthesis buffers into virtual trees and realizes them
// from positions, so a cross-region net is its to buffer.
#include <cstdint>
#include <string_view>

#include "hhds/graph.hpp"
#include "match_library.hpp"
#include "pass/timing/report.hpp"

namespace livehd::tmap {

struct Design_fanout_stats {
  uint32_t nets = 0;     // nets of the design over the cap with loads outside the driver's region
  uint32_t entries = 0;  // region entries that got a buffer
  uint32_t buffers = 0;  // tree cells added: buffers and inverters
  uint32_t inverters = 0;  // of those, the inverters
  uint32_t over = 0;       // nets left over the cap: one use in the driver's region carries more loads than the cap
  uint32_t drivers = 0;    // nets still over the cap after the entries that got a tree in the driver's region
  uint32_t weak = 0;     // nets under the cap whose entries got buffers: the driver was too weak for its loads
  uint32_t splits = 0;   // copies of wiring nodes (a bus read by more instances than the cap) that took a group of its uses
  uint32_t bit_splits = 0;  // bus bits read by more instances than the cap, buffered once per group of the bus's uses
};

// Bound the fanout of the nets of the mapped design `top` of `library` that cross regions, in place. `inputs` are the
// synthesis report's (the Liberty text is what binds the cells); `cells` is the mapper's view of the same Liberty and
// names the buffer. A cap below two, or a library without a buffer, changes nothing. Throws std::runtime_error when
// the design cannot be bound.
Design_fanout_stats bound_design_fanout(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs,
                                        const Match_library& cells, uint32_t max_fanout);

}  // namespace livehd::tmap
