// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/physical_rc.hpp"
#include "core/wire_estimate.hpp"
#include "engine.hpp"
#include "hhds/graph.hpp"
#include "logic_depth.hpp"
#include "physical_rank.hpp"
#include "sdc.hpp"

namespace livehd::timing::fast {

class Engine;
// The same footprint and load estimate is used by full and journaled trials.
// `context` is Bound_graph::cell_context: the color occurrence of each cell. Without it the design is one color.
// `places` is Bound_graph::cell_place.
Wire_model star_wire(const Netlist& netlist, const physical::Unplaced_wire& estimate, std::span<const uint32_t> context = {},
                     std::span<const physical::Place> places = {});

// The same estimate one net at a time, for a net an edit session changes. The areas of the colors are the ones of the
// netlist given to the constructor. `sinks` in pin order gives the value star_wire computes.
class Star_estimate {
public:
  Star_estimate(const Netlist& netlist, const physical::Unplaced_wire& estimate, std::span<const uint32_t> context = {},
                std::span<const physical::Place> places = {}, std::span<const uint8_t> retired = {});
  // Assign each appended trial cell to the color and the place of the one it replaces. The baseline color areas stay fixed during a trial.
  void inherit_color(uint32_t cell, uint32_t original);
  // Unplaced_wire::regions for a later estimate that must not see the area of an edit. Empty without the color model.
  [[nodiscard]] std::shared_ptr<const physical::Region_areas> regions() const { return estimate_->regions; }
  double length(const Netlist& netlist, uint32_t driver, std::span<const uint32_t> sinks) { return metal(netlist, driver, sinks).total(); }
  // cap_ff: one value per corner. res_kohm: Wire_model::sink_res_kohm of each sink.
  void net(const Netlist& netlist, uint32_t driver, std::span<const uint32_t> sinks, std::span<float> cap_ff, std::span<float> res_kohm);

  // The metal of a net: the tree of its readers, and what its repeaters say they have in front of them and behind them
  // (Wire_span). The way to the pin of a macro or a port is all behind the repeater that drives it.
  struct Metal {
    double tree_um = 0;
    size_t readers = 0;                  // of the tree
    double behind_um = 0, front_um = 0;  // behind the driver, and in front of all the readers together
    bool repeated = false;               // the driver is a repeater: the way to a pin that is far from everything is behind it
    [[nodiscard]] double total() const { return tree_um + behind_um + front_um; }
  };
  Metal metal(const Netlist& netlist, uint32_t driver, std::span<const uint32_t> sinks);
  // From the driver of such a net to one of its readers.
  [[nodiscard]] double way(const Netlist& netlist, const Metal& metal, uint32_t sink) const;
  // Whether a pin can be a long way from the cells it is connected to: one of a macro, or a port of the design.
  [[nodiscard]] bool far(const Netlist& netlist, uint32_t pin) const { return far_[netlist.type_of(netlist.cell_of(pin))]; }
  // What the net that was measured last is spread over. Empty with places, and where some of its metal does not belong to a tree.
  [[nodiscard]] const Wire_model::Virtual_tree::Region& region() const { return region_; }
  [[nodiscard]] const std::shared_ptr<const physical::Unplaced_wire>& estimate() const { return estimate_; }

private:
  double tree_length(const Netlist& netlist, uint32_t driver, std::span<const uint32_t> sinks);
  std::shared_ptr<const physical::Unplaced_wire> estimate_;
  std::vector<double> area_;       // per type, um2
  std::vector<bool> far_;          // per type
  std::vector<uint32_t> reached_;  // the readers of a tree, while metal() measures it
  std::vector<uint32_t> context_;  // per cell, including trial cells
  std::vector<physical::Place> places_;
  std::vector<uint32_t> color_stamp_;
  std::vector<uint32_t> stamp_;
  uint32_t mark_ = 0;
  Wire_model::Virtual_tree::Region region_;
};
// The nets of star_wire, without evaluating timing or reading placed attributes: the metal of each and the way to every reader, um.
void visit_wires(const Netlist& netlist, const physical::Unplaced_wire& estimate,
                 const std::function<void(uint32_t net, double metal_um, std::span<const double> way_um)>& visit, std::span<const uint32_t> context = {});
struct Bound_graph;
struct Fanout_binding;
struct Report_inputs;
struct Tree_plan;
// Summarizes an evaluated engine and traces only the worst setup path. Times are in ps.
std::string setup_summary_json(const Engine&, const Bound_graph&, bool include_corner = false);
// The propagated post-route binding after repair and the corresponding pin feedback.
std::string clock_audit_json(const Physical_ranker&, const Feedback&);

// One entry per synthesis invocation. Fanout repair, sizing, backward
// trials and signoff may share immutable cells, never graph bindings or
// constraints. A macro substitution can change either corner mid-flow.
// They share the reading of the constraint file too, which checks what it asked the design for.
class Synth_library_cache {
  friend std::shared_ptr<const Cell_types> cell_types(const Report_inputs&, Sdc_units*);
  friend class Synth_timing;
  Sdc_reading sdc;
  std::mutex mutex;
  std::string setup, hold, setup_name, hold_name;
  Timing_model model;
  Sdc_units units;
  std::shared_ptr<const Cell_types> types;
};

// Immutable, name-based PCRS predictions. Every BSYN trial rebinds
// them to its own clock sinks and control wires.
struct Clock_plan {
  struct Sink {
    std::vector<Projected_clock> edges;
    std::vector<float> load_ff;
    std::string gate;
  };
  struct Control {
    float wire_ff = 0, extra_pin_ff = 0, delay_ps = 0, hold_delay_ps = 0, slew_ps = 0;
  };
  std::map<std::string, Sink> sinks;
  std::map<std::string, std::vector<Control>> controls;
  std::map<std::string, std::string> copies;

  void capture(const Physical_ranker&, const std::map<std::string, std::string>&);
  void bind(const Bound_graph&, Constraints&) const;
  void apply(const Bound_graph&, const Engine&, Wire_model&) const;
  std::string json() const;
};

// The synthesis timing report (`lhd synth`'s timing.json) from the fast engine (the same Physical_ranker placement
// ranks with): the mapped design `top` of `library`, flattened in memory when it is hierarchical (a scratch def,
// removed again), timed on the setup and optional hold Liberty corners with the placed parasitics when given,
// else with the synthesis wire estimate below (zero wire without one). The JSON has the
// schema pass.opentimer writes (schema_version, kind "sta", time_unit, designs[0] with area, cells, max_delay,
// critical_pin/src, path, endpoints and the per-region `colors` rows), plus "engine":"fast" and the "unsupported"
// list: what the engine does not time yet (latches, memories, clock gates, ...) is listed there, never dropped
// silently. "approximated" lists the constraints that it checks in a simpler form.
//
// Placed parasitics that carry a virtual buffer model (physical::Parasitics::virtual_roots: the placement has not
// realized those buffers) are timed with it, as the placement timed them, and the report says so in
// designs[0].virtual_buffers ("estimate": true): the figures estimate the design after realization.
//
// Unplaced, the fanout of the primary inputs is a virtual buffer tree too until something realizes it (a placement, or
// a synthesis-only run with synth.place.virtual_data_buffers.realize=true): with `virtual_input_buffer` named, every net an
// input port drives past `virtual_input_fanout` loads is timed as the tree its realization builds
// (Wire_model::Virtual_tree), and designs[0].virtual_buffers says so ("primary_inputs": true).
//
// Without an SDC every input port whose net reaches a Liberty clock pin (through identity cells) is an ideal clock,
// inputs launch at 0, and every output port is an endpoint with `io_load_ff`; an SDC output without set_load gets
// that load too. Throws std::runtime_error when the design or the library cannot be bound.
struct Report_inputs {
  void include_macro(std::string_view, std::string_view liberty) {
    liberty_text.append(liberty).push_back('\n');
    if (!hold_liberty_text.empty()) {
      hold_liberty_text.append(liberty).push_back('\n');
    }
  }

  std::string liberty_text;  // the setup corner: synth.liberty plus the macro libraries, concatenated
  std::string corner_name;
  std::string sdc_text;  // empty: no constraint file
  Clock_periods setup_periods;  // set_setup_periods: a search works towards these clocks instead of the requested ones
  std::optional<Critical_target_policy> critical_targets;
  bool physical_clock_tree = false;
  bool clock_audit = false;
  float io_load_ff = 0;
  double time_unit_ps = 1000;  // the Liberty time unit the report is written in (ns: 1000)
  physical::Unplaced_wire wire;
  std::string parasitic_model = "placement_flute";
  std::string hold_liberty_text;  // empty: use the setup corner for hold too
  // Unplaced timing uses this buffer for primary inputs and, with virtual_data_limits, for internal data nets.
  // An empty buffer name keeps direct drive.
  std::string virtual_input_buffer;
  uint32_t virtual_input_fanout = 16;
  std::vector<std::string> virtual_input_strengths;  // the other buffer strengths the realization may use
  // Which loads of those trees stay on the driver: what the step that builds them does.
  Tree_order virtual_order = Tree_order::balanced;
  // Per-net deferred data fanout. Zero keeps the physical connection
  // (e.g. a clock). Recompute after every hierarchy rebind.
  struct Data_limits {
    std::vector<uint32_t> caps;
    std::vector<uint32_t> boundary;  // [net] mandatory isolation cells across definition occurrences
    std::vector<uint32_t> fanout_by_type;  // Liberty fanout limit of each available drive strength
    std::vector<uint8_t> local;     // [pin] remains on the driver
    std::vector<Wire_model::Virtual_tree::Entry> pair_entry;  // [net] one receiving data region can own both inverter levels
    std::vector<uint32_t> inverters;                          // characterized inverter strengths, indexed in Cell_types
    std::vector<bool> reset;                                  // [net] reset distribution, including polarity changes
  };
  std::function<Data_limits(const Bound_graph&, const Fanout_binding&)> virtual_data_limits;
  bool virtual_crossings = true;  // these limits give a net that enters another color a stage there: part of the identity of a result
  // The step that builds these trees also puts a buffer in front of each output port that logic reads too
  // (fanout.output_buffers). The driver of such a net has the input of the buffer for a load until then, and the port is later by its delay.
  bool virtual_outputs = false;
  std::string hold_corner_name;
  // synth.route.timing_si: the coupling pairs of the routed nets; with them a placed report applies the window-aware
  // Miller correction (Physical_ranker::set_si) as the routed flow timing does. nullptr: none.
  std::shared_ptr<const Si_couplings> si_couplings{};
  Si_options si{};
  bool report_depth = false;
  uint32_t depth_max = 0;
  double fo4_ps = 0;
  std::shared_ptr<Synth_library_cache> library_cache;
  bool predict_gate_insertion = false;
  uint32_t clock_fanout = 0;  // for that estimate, the most loads of a cell in the clock tree
  std::shared_ptr<const Clock_plan> clock_plan;
  // The placement of this netlist, for a Synth_timing. Its nets have the wires they have there, and `wire.places` gives those
  // that change since.
  std::shared_ptr<const physical::Parasitics> placed;
  unsigned threads = 1;  // Options::threads of the engine
  float limit_margin = 0;  // Options::limit_margin of the engine of a Synth_timing
  Timing_model model;
};
// The buffer in front of an output port, and what is behind it.
struct Output_stage {
  uint32_t type = no_index;
  float input_ff = 0, load_ff = 0, delay_ps = 0;
};
// The stage for a load on the output `pin` of a cell: of these strengths of a buffer the smallest one that gets there at most 20% later than the
// fastest one. A small saving in area buys only its share of that. None without a characterized delay.
std::optional<Output_stage> output_stage(const Cell_types& types, uint32_t driver, uint32_t pin, std::span<const uint32_t> strengths, float load_ff);

// Structural report only, without evaluating STA or inventing a clock.
std::string structural_depth_json(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs);
std::string report_json(hhds::GraphLibrary& library, std::string_view top, const Report_inputs& inputs,
                        const std::shared_ptr<const physical::Parasitics>& placed = nullptr);

// The unplaced timing of that report as a session: the mapped hierarchy of `top` bound in place (bind_hier), the
// constraints read and completed, and an engine evaluated with the synthesis wire estimate. A caller that changes the
// types of bound cells (Netlist::retype, or Engine::resize_cell left in place) or the nets of their pins
// (Engine::set_net left in place) calls evaluate() again: the edits become the netlist (Netlist::commit_edits) and a
// fresh engine times it as it is, with the wire estimate of its new pin capacitances and, when the inputs carry a
// policy, the criticality select_critical_targets reads. The graph must outlive the session and keep its cells.
class Synth_timing {
public:
  Synth_timing(hhds::Graph& top, const Report_inputs& inputs, Fanout_binding* fanout = nullptr);
  ~Synth_timing();
  Synth_timing(const Synth_timing&) = delete;
  Synth_timing& operator=(const Synth_timing&) = delete;

  // Reuse the parsed Liberty corners and rebind every occurrence and SDC
  // object. The caller keeps the same Report_inputs and may adjust only the
  // newly constructed wires, once, before the full setup and hold evaluation.
  using Wire_adjust = std::function<void(const Bound_graph&, Wire_model&)>;
  // Reload the corners if the caller has appended models for newly generated macros.
  void rebind(hhds::Graph& top, const Report_inputs& inputs, const Wire_adjust& adjust = {}, Fanout_binding* fanout = nullptr, bool reload = false);
  // A topology trial can leave cells disconnected until write-back. Exclude
  // their footprint when rebuilding the actual color and design areas.
  void evaluate(const Wire_adjust& adjust = {}, std::span<const uint8_t> retired = {});
  // The buffer that this session times in front of an output port that is still without one (Report_inputs::virtual_outputs), else null.
  [[nodiscard]] const Output_stage* output_stage(uint32_t port_cell) const;
  // The buffer trees of an unplaced netlist. Whether this session has some that a graph can keep (Tree_plan):
  [[nodiscard]] bool plans_trees() const;
  // The trees that every evaluation of this session has. A binding takes those that its graph keeps. Null: each evaluation plans them
  // for its slacks.
  [[nodiscard]] const Tree_plan* tree_plan() const;
  void use_trees(std::optional<Tree_plan> plan);  // from the next evaluation on
  void keep_trees();                              // those of the last evaluation
  // Time the netlist again with these trees put in order for the slacks of the last evaluation, and go on with them.
  void order_trees(const Wire_adjust& adjust = {}, std::span<const uint8_t> retired = {});
  // The same, but only if the worst slack or then the total one gets better. Returns whether it did.
  bool improve_trees(const Wire_adjust& adjust = {}, std::span<const uint8_t> retired = {});
  // Let the graph keep the trees of this session. It cannot keep every choice, so its next binding can be slower.
  void store_trees(hhds::Graph& top, const Fanout_binding& binding);
  [[nodiscard]] Engine& engine();
  [[nodiscard]] const Bound_graph& bound() const;
  // How fast each clock can be before this netlist misses setup. The session goes on with its own clocks, but with
  // latches in the netlist it times the design several times: what engine() returned before is gone.
  [[nodiscard]] Clock_reaches clock_reach(const Wire_adjust& adjust = {});
  // Setup is checked against another period than the requested one (Report_inputs::setup_periods).
  [[nodiscard]] bool aimed() const;
  // Region areas used by the last evaluation, for trials that keep the same hierarchy.
  [[nodiscard]] std::shared_ptr<const physical::Region_areas> wire_regions() const;
  // What the constraint reader and the binding could not honor.
  [[nodiscard]] const std::vector<std::string>& unsupported() const;

private:
  struct State;
  std::unique_ptr<State> state_;
};

// The cells of both Liberty corners, for a step that only needs to know what is connected. A library_cache parses them once.
std::shared_ptr<const Cell_types> cell_types(const Report_inputs& inputs, Sdc_units* units = nullptr);

Depth_score score_depth(Synth_timing& session, uint32_t limit, bool timed);

}  // namespace livehd::timing::fast
