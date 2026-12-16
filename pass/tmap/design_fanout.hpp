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
// Primary data inputs get one budget per bit across the design unless their trees are explicitly virtual.
// Leave primary clocks to clock distribution. All occurrences of a region share its entry tree.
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
#include <iosfwd>
#include <string_view>
#include <vector>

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
  uint32_t inputs = 0;  // over-cap primary data bits included in nets
  uint32_t resets = 0;  // over-cap reset nets (can include inputs)
  // With `realize`, what the virtual trees promised: compare it with the timing of the built ones.
  float estimated_wns_ps = 0, estimated_tns_ps = 0;
  double estimated_tree_area = 0;
  size_t estimated_buffers = 0;
  double tree_area = 0;     // of the cells added
  uint32_t bit_splits = 0;  // bus bits read by more instances than the cap, buffered once per group of the bus's uses
};

struct Design_fanout_options {
  uint32_t reset_max = 0;  // zero inherits the data policy
  uint32_t icg_fanout = 0;  // derived clocks only, zero leaves their loads for CTS
  bool timing = true;      // false binds connectivity without running STA
  bool virtual_inputs = false;
  // The netlist leaves synthesis: build the trees the mapping kept virtual (Report_inputs::virtual_data_limits), the
  // primary inputs' included. The loads keep the order of the slacks the virtual trees gave them.
  bool realize = false;
};

struct Fanout_audit {
  size_t over, excess, unresolved;
};
Fanout_audit audit_design_fanout(std::ostream& out, hhds::Graph& top, const timing::fast::Report_inputs& inputs, const Match_library& cells,
                                  uint32_t data_max, Design_fanout_options options = {});

// Per net, apply the policy of the driving definition (uncolored inputs use the design cap).
std::vector<uint32_t> fanout_limits(const timing::fast::Bound_graph& bound, uint32_t design_max);

// Resolve source control annotations across mapped buffer and inverter chains. Indexed by timing net.
std::vector<uint8_t> fanout_roles(const timing::fast::Bound_graph& bound, const timing::fast::Fanout_binding& binding,
                                  const Match_library& cells, const std::vector<uint32_t>& gate_of);

// Per-net caps for the unplaced virtual tree model. Clocks retain their own flow.
std::vector<uint32_t> virtual_data_limits(const timing::fast::Bound_graph& bound, const timing::fast::Fanout_binding& binding, const Match_library& cells,
                                          uint32_t data_max, uint32_t reset_max);

// Bound the fanout of the nets of the mapped design `top` of `library` that cross regions, in place. `inputs` are the
// synthesis report's (the Liberty text is what binds the cells); `cells` is the mapper's view of the same Liberty and
// names the buffer. A cap below two, or a library without a buffer, changes nothing. Throws std::runtime_error when
// the design cannot be bound.
Design_fanout_stats bound_design_fanout(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs,
                                        const Match_library& cells, uint32_t max_fanout, Design_fanout_options options = {});

}  // namespace livehd::tmap
