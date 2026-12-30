// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Fanout trees for the nets that cross regions of a mapped hierarchy (synth.fanout.trees=post, synthesis-only runs).
//
// The tree built when a region is mapped (pass/synth/fanout_trees.hpp) sees the loads of one region. A net read by a
// few cells in each of many regions is under the cap in every one of them and far over it in the design: nobody
// buffers it, and one small cell drives a hundred pins. This pass sees the design. The mapped hierarchy is bound in
// place as the timer binds it, and the loads of a net over the cap are grouped by where they sit: the loads next to the
// driver (already bounded by the region's own tree) and, for every other region the net enters, the loads behind that
// entry. A single receiving region with multiple loads gets an input buffer and a bounded tree below it.
// Broadcasts use driver-side distribution, splitting a physical port locally only if that port alone exceeds the cap.
// The legacy per-entry repair (color_edges=false) groups every region independently,
// so the driver sees one pin per region instead of every load. Buffers and inverters are one family of tree cells: when
// the library's inverter drives a stage of loads faster than its buffer, two levels of a tree are a pair of inverter
// levels (two stages where two buffers are four), and only a level left over is a buffer.
//
// Primary data inputs get one budget per bit across the design unless their trees are explicitly virtual.
// Primary clocks remain whole until CTS by default, including at export. All occurrences of a region share its entry tree.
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
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "hhds/graph.hpp"
#include "match_library.hpp"
#include "pass/timing/report.hpp"

namespace livehd::timing::fast {
struct Design_part;
}

namespace livehd::tmap {

// A path that gains less than this share of the slowest one (Engine::longest_path_ps) did not gain. For the buffers here and for the gate
// sizes after them.
inline constexpr float kLeastGain = 1e-4F;

struct Design_fanout_stats {
  std::vector<std::pair<hhds::Gid, hhds::Nid>> realized_cells;  // definition nodes added by virtual data realization
  uint32_t nets = 0;     // nets of the design over the cap with loads outside the driver's region, or timed with branches below it
  uint32_t entries = 0;  // region entries that got a buffer
  uint32_t buffers = 0;  // tree cells added: buffers and inverters
  uint32_t inverters = 0;  // of those, the inverters
  uint32_t over = 0;       // nets left over the cap: one use in the driver's region carries more loads than the cap
  uint32_t drivers = 0;    // nets still over the cap after the entries that got a tree in the driver's region
  uint32_t weak = 0;     // nets under the cap whose entries got buffers: the driver was too weak for its loads
  uint32_t splits = 0;   // copies of wiring nodes (a bus read by more instances than the cap) that took a group of its uses
  uint32_t inputs = 0;   // primary data bits included in nets
  uint32_t resets = 0;  // over-cap reset nets (can include inputs)
  uint32_t outputs = 0;  // output port bits that got a buffer. Not part of `buffers`
  // With `realize`, what the virtual trees promised: compare it with the timing of the built ones.
  float estimated_wns_ps = 0, estimated_tns_ps = 0;
  double estimated_tree_area = 0;
  size_t estimated_buffers = 0;
  // Of the planned trees of data nets: those with all their stages as planned, and those that a bus or a module shared with other nets did not let.
  uint32_t as_planned = 0, not_as_planned = 0;
  bool data_chain = false;  // adjacent data stages, even when no new tree is required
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
  uint32_t clock_max = 0;           // primary clocks at the final handoff. Zero keeps them for CTS.
  uint32_t deferred_clock_max = 0;  // CTS budget when clocks remain virtual
  bool color_edges = false;         // plan the boundary of the selected cover, including narrow nets
  bool direct_data = false;         // after timed cleanup, retain direct data crossings within the fanout limit
  // The trees were timed without a stage at each crossing (Report_inputs::virtual_crossings) and built like that. The timing already
  // chose a stage for every driver that needs one, also for those that cannot grow. A data crossing alone then asks for none.
  bool planned_crossings = false;
  bool virtual_all = false;         // placement owns realization
  // A data output bit of the design gets a buffer of its own when logic reads the net too. The load of a port is large and its
  // wire long and unknown: neither then slows down that logic. Later steps may remove the buffer where it does not pay.
  bool output_buffers = false;
  // The same for an input port behind a driving cell (set_driving_cell) that misses setup. The port cannot be resized, so what
  // its output ports load it with slows down the logic that reads it.
  bool weak_inputs = false;
  bool area_priority = false;       // allow slack-rich nets to use minimum trees even on the worst path
  // Cells that are finished, with their trees. A net among them stays as it is. One that they share with others keeps its
  // direct crossings like after a timed cleanup.
  const timing::fast::Design_part* settled = nullptr;
  // Window above worst slack for optional data isolation, a fraction of the time the worst path takes. Drivers with
  // more slack than the worst path can reach by its own isolation are left alone.
  float shield_window = 0;
  std::span<const std::vector<liberty::Dff_cell>> register_ladders{};
  // Nets on paths this close to the slowest one get trees as narrow as their wires ask for (tree_widths). A fraction, 0 for none.
  float wire_window = 0;
  bool wire_limits_only = false;  // of these nets just the ones with a pin beyond a limit of the library
};

// A color is an occurrence. Two instances of one definition can both read the same bit.
// Local pins always count separately. Only the remote pins move behind the boundary buffer.
struct Color_fanout {
  struct Region {
    uint32_t context;
    int32_t color;
    bool operator==(const Region&) const = default;
  };
  Region source{}, destination{};
  size_t local = 0, remote = 0;
  bool broadcast = false;
  void add(Region sink) {
    if (sink == source) {
      ++local;
    } else if (remote++ == 0) {
      destination = sink;
    } else {
      broadcast |= sink != destination;
    }
  }
  [[nodiscard]] bool needs_buffer(bool primary, bool buffered) const { return remote > 1 && !primary && !buffered; }
  [[nodiscard]] Region owner() const { return broadcast ? source : destination; }
  [[nodiscard]] size_t root_loads() const { return local + (remote != 0); }
  // Each level deals its loads evenly among its drivers, leaves first. The final
  // level is the real root. Exactly one pin joins the remote tree to the local tree.
  struct Level {
    Region owner;
    size_t drivers, loads;
  };
  [[nodiscard]] std::vector<Level> plan(uint32_t cap) const;
  [[nodiscard]] bool valid(uint32_t cap, const std::vector<Level>& tree) const;
};

Color_fanout color_fanout(const timing::fast::Bound_graph& bound, const timing::fast::Fanout_binding& binding, uint32_t net);

struct Fanout_audit {
  size_t over = 0, excess = 0, unresolved = 0;
  size_t single = 0, broadcast = 0, virtual_buffers = 0;
  size_t virtual_data = 0, virtual_reset = 0, virtual_clock = 0;
  std::string error;             // the first rule broken
  std::vector<uint32_t> broken;  // every net that breaks one, in the binding the check ran on
};
// Structural check without formatting a pin report or running timing.
Fanout_audit check_design_fanout(hhds::Graph& top, const timing::fast::Report_inputs& inputs, const Match_library& cells, uint32_t data_max,
                                 Design_fanout_options options);
// The same check on a design that is already bound, with the fanout binding of that bind.
Fanout_audit check_design_fanout(const timing::fast::Bound_graph& bound, const timing::fast::Fanout_binding& binding, const timing::fast::Report_inputs& inputs,
                                 const Match_library& cells, uint32_t data_max, const Design_fanout_options& options);
Fanout_audit audit_design_fanout(std::ostream& out, hhds::Graph& top, const timing::fast::Report_inputs& inputs, const Match_library& cells,
                                  uint32_t data_max, Design_fanout_options options = {});

// Per net, apply the policy of the driving definition (uncolored inputs use the design cap).
std::vector<uint32_t> fanout_limits(const timing::fast::Bound_graph& bound, uint32_t design_max);

// A strength change must preserve the port numbering of create_dff_io.
bool has_dff_ports(const hhds::GraphIO& io, const liberty::Dff_cell& cell);

// A driver no edit of the logic can make stronger: a register of a single strength, a macro or an input.
bool fixed_driver(const timing::fast::Bound_graph& bound, const timing::fast::Fanout_binding& binding, const std::vector<uint32_t>& gate_of, uint32_t driver,
                  std::span<const std::vector<liberty::Dff_cell>> register_ladders);

// Such a driver with a buffer or an inverter among its readers. Test the proposed load net before a bypass, or the actual load net at publication.
bool needs_tree_isolation(const timing::fast::Bound_graph& bound, const timing::fast::Fanout_binding& binding, const Match_library& cells,
                          const std::vector<uint32_t>& gate_of, uint32_t driver, uint32_t load_net,
                          std::span<const std::vector<liberty::Dff_cell>> register_ladders);

// The mapper's cell behind every cell type of the timer, ~0U where it has none.
std::vector<uint32_t> gates_of(const timing::fast::Cell_types& types, const Match_library& cells);

// Resolve source control annotations across mapped buffer and inverter chains. Indexed by timing net.
std::vector<uint8_t> fanout_roles(const timing::fast::Bound_graph& bound, const timing::fast::Fanout_binding& binding, const Match_library& cells,
                                  const std::vector<uint32_t>& gate_of, std::vector<bool>* primary_clock = nullptr);

// Per-net caps for unplaced timing. Clocks retain their own flow. `crossings`: a net that enters another color has a cell of its own there
// (bound_design_fanout with color_edges). A placement that builds the trees adds none.
timing::fast::Report_inputs::Data_limits virtual_data_limits(const timing::fast::Bound_graph& bound, const timing::fast::Fanout_binding& binding,
                                                             const Match_library& cells, uint32_t data_max, uint32_t reset_max, bool crossings = true);

// Bound the fanout of the nets of the mapped design `top` of `library` that cross regions, in place. `inputs` are the
// synthesis report's (the Liberty text is what binds the cells); `cells` is the mapper's view of the same Liberty and
// names the buffer. A cap below two, or a library without a buffer, changes nothing. Throws std::runtime_error when
// the design cannot be bound.
Design_fanout_stats bound_design_fanout(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs,
                                        const Match_library& cells, uint32_t max_fanout, Design_fanout_options options = {});

}  // namespace livehd::tmap
