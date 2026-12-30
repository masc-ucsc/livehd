// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "core/wire_estimate.hpp"
#include "hhds/graph.hpp"
#include "netlist.hpp"
#include "sdc.hpp"

// Binding of a flat, technology-mapped graph to the numeric netlist of the fast timing engine.
// The graph is the authority on connectivity; the netlist is built from it once per
// topology and keeps, per cell index, the graph node it came from, so that results can be written back.
//
// What is bound: Sub instances of body-less Liberty cells (the cell is found by the name of its IO
// declaration); the bits of the graph's input and output ports (a port of width w is w port cells named
// `name[bit]`, a one-bit port keeps its name). The wiring between them, which a synthesized graph keeps as
// get_mask / set_mask / concat nodes and constant shifts, is resolved bit by bit down to the driving cell
// pin or port bit, so a sink pin is connected to its real driver.
//
// Memories are clock boundaries with zero internal delay: each consumed read-data bit is a start point (an
// input port cell named `<memory>:out_<pid>[<bit>]`) and each runtime data/address/enable bit it samples is an
// endpoint (an output port cell `<memory>:in_<pid>[<bit>]`) in the domain of the clock of that memory port. A start
// launches with the latency of that clock. The names are the placement labels of the memory macro pins, so placed RC
// binds to them. They are no ports of the design: a constraint on all inputs or outputs leaves them alone.
//
// What is not, is counted and listed: cells with no Liberty model, instances that are not flat, logic that
// was not mapped (the sink behind it is left undriven), sinks driven by a constant.
namespace livehd::timing::fast {

// Some modules of a design, and single cells of others by their names.
struct Design_part {
  using Names = std::set<std::string, std::less<>>;
  Names modules;
  std::map<std::string, Names, std::less<>> cells;  // by module
  [[nodiscard]] bool empty() const { return modules.empty() && cells.empty(); }
};

struct Bound_graph {
  std::unique_ptr<Netlist> netlist;
  // Per netlist cell; an invalid node for a port cell. After bind_hier it is the DEFINITION node the occurrence is an
  // instance of (its graph is the module the cell belongs to; class attributes such as srcid read from it).
  std::vector<hhds::Node_class> cell_node;
  // bind_hier only (empty after bind_graph): per cell, the dotted instance path of the occurrence (`a.b.`, empty at the
  // top), the full hierarchical name (prefix + node name, the name a flattened copy would give the cell), and the color of
  // the occurrence (its hier_color, else the definition color).
  hhds::Gid root = hhds::Gid_invalid;
  std::vector<uint32_t> cell_context;
  std::vector<std::vector<hhds::Hier_attr_step>> context_paths;
  std::vector<physical::Place> cell_place;  // Unplaced_wire::places of each cell, not a number for one that has none
  std::vector<uint32_t> cell_prefix;
  std::vector<std::string> prefixes;
  std::vector<std::string> cell_name;
  std::vector<int32_t> cell_color;
  // The memory bits among the port cells.
  struct Memory_pin {
    uint32_t cell;
    hhds::Node_class memory;  // of the module that holds it
    uint32_t port;
    int bit;
    bool input;  // of the memory
  };
  std::vector<Memory_pin> memory_pins;
  std::vector<std::string> unsupported;
  size_t mapped_cells = 0, opaque_cells = 0, unmapped_nodes = 0, memory_nodes = 0;
  size_t constant_sinks = 0, undriven_sinks = 0, multiple_driver_sinks = 0, unresolved_sinks = 0;

  [[nodiscard]] bool mapping_complete() const { return unsupported.empty() && !memory_nodes && !undriven_sinks; }

  // Whether each cell is in this part: the pins of a memory belong to the module that holds it, those of the design to `top`.
  [[nodiscard]] std::vector<bool> cells_of(const Design_part& part, std::string_view top) const;

  std::vector<uint8_t> frozen_editable;
  [[nodiscard]] bool target_editable(uint32_t cell, bool size_explicit_cells = false) const;
  // Whether an edit may take the cell away or give it other readers. A repeater can change its size, but it belongs to its wire.
  [[nodiscard]] bool movable(uint32_t cell) const;

  [[nodiscard]] bool hierarchical() const { return !cell_name.empty(); }
  // The name of a cell: its hierarchical name after bind_hier, the graph node name after bind_graph.
  [[nodiscard]] std::string_view name(uint32_t cell) const { return hierarchical() ? std::string_view{cell_name[cell]} : cell_node[cell].get_name(); }
};

Bound_graph bind_graph(const hhds::Graph& flat, const Cell_types& types);

// The same binding over the instance hierarchy of `top`, without flattening it: the cells are the occurrences of the
// body-less Liberty instances found by the hierarchical traversal (graph->occurrences()), and a sink is resolved to its
// driver across instance boundaries by the occurrence connectivity. Names are the dotted instance paths a flattened copy
// would carry, so constraints and reports see the same design.
Bound_graph bind_hier(hhds::Graph& top, const Cell_types& types);
// Whether `module` holds a memory and `types` has a cell with its name: the Liberty view of the macro that will replace it. The
// binding takes the cell and does not look inside.
bool has_memory_view(const hhds::Graph& module, const Cell_types& types);
// Optional synthesis provenance. Port and memory bits are both modeled as input cells. Retain their actual
// graph pins and collect control roles from all aliases traversed while resolving a driver, including region inputs.
struct Fanout_binding {
  struct Source {
    hhds::Pin_class pin;
    int bit;
    int width;
    uint32_t context;
    bool primary;
  };
  // A native memory samples its clock but has no Liberty timing endpoint for it. Keep
  // these physical loads out of the STA graph and count each shared pin once in audits.
  struct Memory_clock {
    std::string pin;
    int32_t color;
    uint32_t context;
  };
  absl::flat_hash_map<uint32_t, std::vector<Memory_clock>> memory_clocks;
  // Index of the input port bit in this occurrence reached through pure wiring.
  // Multiple extracts of one bit share the index, different ports never do.
  absl::flat_hash_map<uint32_t, uint32_t> entry_of;  // sink -> input bit
  absl::flat_hash_map<uint32_t, Source> sources;  // driver pin index in the timing netlist
  absl::flat_hash_map<uint32_t, uint8_t> roles;   // same key, attrs::signal_roles
};
// Optionally retain the bound values of literal sink pins for structural analysis.
// Optional per-sink provenance, collected while resolving wiring. Two outputs
// of a region may alias the same driver but feed different consumers. Index
// the path at the consumer and share its suffix through the binding memo.
struct Region_binding {
  struct Region {
    std::string module, occurrence;
  };
  struct Output {
    uint32_t context;
    std::string port;
    int bit;
    uint32_t next;
  };
  static constexpr uint32_t ambiguous = no_index - 1;
  absl::flat_hash_map<uint32_t, Region> regions;  // Bound_graph::cell_context
  std::vector<Output> outputs;
  absl::flat_hash_map<uint32_t, uint32_t> first;  // netlist sink pin -> outputs, nearest first
};
// A driver may leave a module on multiple ports, including unused bus lanes.
// The linked Verilog net is named by its first outermost alias.
struct Output_alias {
  uint32_t context;
  hhds::Port_id port;
  int bit, width;
};
using Output_aliases = absl::flat_hash_map<uint32_t, Output_alias>;
Bound_graph bind_hier(hhds::Graph& top, const Cell_types& types, absl::flat_hash_map<uint32_t, bool>* constants, Fanout_binding* fanout = nullptr,
                      Region_binding* regions = nullptr, Output_aliases* aliases = nullptr);

// The names of a bound graph for the constraint reader: instances by their name in the graph, nets by the name
// of the pin that drives them (the name the Verilog writer gives the wire: the pin's own name, or the name of
// its instance). The graph must stay alive and unchanged. Build each index
// on first lookup so port-only constraints need neither on a timing rebind.
class Bound_names final : public Design_names {
public:
  explicit Bound_names(const Bound_graph& bound);
  [[nodiscard]] uint32_t cell(std::string_view instance) const override;
  void cells(const std::function<void(std::string_view, uint32_t)>& visit) const override;
  [[nodiscard]] uint32_t net_driver(std::string_view net) const override;
  void nets(const std::function<void(std::string_view, uint32_t)>& visit) const override;

private:
  void gather_cells() const;
  void gather_nets() const;
  [[nodiscard]] std::string_view cell_name(uint32_t cell) const { return bound_.name(cell); }
  const Bound_graph& bound_;
  mutable bool cells_ready_ = false;
  mutable absl::flat_hash_map<std::string_view, uint32_t> cells_;
  mutable bool nets_ready_ = false;
  mutable absl::flat_hash_map<std::string, uint32_t> nets_;
};

}  // namespace livehd::timing::fast
