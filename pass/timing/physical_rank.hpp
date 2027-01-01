// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "bind_graph.hpp"
#include "core/interned_name.hpp"
#include "core/physical_rc.hpp"
#include "core/timing_feedback.hpp"
#include "core/timing_whatif.hpp"
#include "engine.hpp"
#include "placed_wire.hpp"
#include "sdc.hpp"
#include "si.hpp"
#include "wire.hpp"

// The fast engine behind the placement `rank` callback: the placed, mapped
// graph and the placer's RC snapshot in, the `Feedback::Ranking` the global placer weights nets with out.
//
// The graph is bound to the numeric netlist when its structure changes (hhds body epoch); a resize keeps the
// cell index and only changes its type, so it rebinds too. The RC snapshot is mapped to engine pins by label
// once per snapshot topology; every call then solves the Elmore tree of each net per corner, hands the engine
// the net capacitance, sink delay and sink slew, and runs `Engine::rank()`.
//
// Same inputs as the OpenTimer session's ranking evaluation (Elmore RC model, late setup slack per pin, the
// ideal clock marked), so the two can be compared label by label.
namespace livehd::timing::fast {

// The identity of the wire trees of a placed design, built once while the placed graph keeps its connectivity: for each
// tree (a net with at least two pins) its pins by label, and which of them drives. Pointer identity tells the ranker
// that the labels are the same as last time.
struct Tree_topology {
  std::vector<uint32_t> net_pin_start;  // [tree] first pin; one more entry at the end
  std::vector<Pin_label> pin_label;     // per tree pin
  std::vector<uint32_t> driver_index;   // per tree: the index of the driver among its pins
  [[nodiscard]] size_t trees() const { return driver_index.size(); }
};
// The wire of every tree of one placement state as numbers (no labels, no strings): the nodes of tree k are the pins of
// the topology in order, then the junctions; the edges are the resistors between nodes of the tree.
struct Wire_trees {
  std::shared_ptr<const Tree_topology> topology;
  std::vector<uint32_t> node_start, edge_start;  // [tree], one more entry at the end
  std::vector<float> node_cap_ff;                // the wire capacitance at each node
  std::vector<Wire_edge> edges;
  [[nodiscard]] size_t bytes() const {
    return (node_start.capacity() + edge_start.capacity()) * 4 + node_cap_ff.capacity() * 4 + edges.capacity() * sizeof(Wire_edge);
  }
};

// The constraints a design is timed with when the constraint file leaves things out (or there is none). Without an SDC
// (`sdc_empty`) and with `default_constraints`: every input port whose net reaches a Liberty clock pin through cells with
// one input is an ideal clock of `default_period_ps` (a virtual clock for a combinational design). With
// `default_constraints`, an output no constraint checks is checked against the first clock with a zero output delay, and a
// pin of a memory against the clock of the memory. The latency of that clock counts, for a port as in a delay of the file and
// for a memory as at a register. `clock_tree`: see resolve. An output with no load sees `output_load_ff`.
void complete_constraints(Constraints& constraints, const Netlist& netlist, bool sdc_empty, bool default_constraints, float default_period_ps,
                          float output_load_ff, bool clock_tree = false);

// Crosstalk inputs and counters of Physical_ranker::set_si (synth.route.timing_si).
struct Si_couplings {
  std::vector<Pin_label> drivers;  // the physical driver of each net; empty for a net that no pair names
  std::vector<Si_pair> pairs;      // of places in `drivers`
};
struct Si_options {
  unsigned rounds = 2;
  float tolerance_ff = 0.01f;
};
struct Si_statistics {
  size_t evaluations = 0, rounds = 0, pairs = 0, resolved_pairs = 0, nets_coupled = 0;
  double seconds = 0;  // window passes and the extra evaluations
  // The first evaluation with couplings: its timing at factor 1 (before any round) and after its rounds.
  bool first = false;
  unsigned first_rounds = 0;
  float base_wns_ps = 0, base_tns_ps = 0, base_hold_wns_ps = 0, base_hold_tns_ps = 0;
  float wns_ps = 0, tns_ps = 0, hold_wns_ps = 0, hold_tns_ps = 0;
  // The corrections of the last evaluation: nets whose late (early) correction is at least 1 fF, the largest.
  size_t late_nets_1ff = 0, early_nets_1ff = 0;
  float max_late_ff = 0, max_early_ff = 0, sum_late_ff = 0, sum_early_ff = 0;
};

class Physical_ranker {
public:
  struct Options {
    std::vector<std::string> liberty_texts;  // one concatenated Liberty text per corner; the first is the setup corner
    std::vector<std::string> corner_names;   // optional, same length
    std::string sdc_text;
    // Unit-less SDC numbers are in the units of the first Liberty (as every SDC consumer reads them).
    fast::Options engine;
    // Without an SDC (`sdc_text` empty): every input port whose net reaches a Liberty clock pin, through cells with
    // one input, is an ideal clock of `default_period_ps`; inputs launch at 0 and every output port is an endpoint.
    bool default_constraints = false;
    bool propagate_clocks = false;  // after physical clock construction, including inferred clocks
    float default_period_ps = 1e6f;
    // The load of an output port the constraints give none (synth.io_load, shared with the mappers), in fF.
    float output_load_ff = 0;
    Timing_model model;
  };
  struct Statistics {
    size_t binds = 0, ranks = 0, evaluations = 0, remaps = 0, bad_trees = 0, unresolved_labels = 0;
    double bind_seconds = 0, map_seconds = 0, wire_seconds = 0, engine_seconds = 0, feedback_seconds = 0;
  };

  explicit Physical_ranker(Options options);
  // For subsequent bindings, including independent search lanes made with twin().
  void set_evaluation_threads(unsigned threads) { options_.engine.threads = threads; }
  void propagate_clocks() {
    if (!options_.propagate_clocks) {
      options_.propagate_clocks = true;
      bound_graph_.reset();  // resolve the new policy at the next evaluation, preserving the what-if session identity
    }
  }
  // A session with the same constraints and models, for a search that runs beside this one. It has no graph yet, and shares the libraries.
  [[nodiscard]] std::unique_ptr<Physical_ranker> twin() const;
  static std::unique_ptr<Physical_ranker> from_frozen_checkpoint(std::string_view);
  livehd::timing::Feedback evaluate_frozen(const std::vector<physical::Rc_net>& changed);
  ~Physical_ranker();

  [[nodiscard]] livehd::timing::Feedback rank(const std::shared_ptr<hhds::Graph>& graph, const std::shared_ptr<const physical::Parasitics>& rc,
                                              const std::set<std::string>& cuts);

  // The same ranking from numeric wire trees (see Wire_trees). `skeleton` is what the caller keeps as its parasitics: its
  // nets are the trees, in order (only the driver label of each is read), and the ranking refers to it.
  [[nodiscard]] livehd::timing::Feedback rank_trees(const std::shared_ptr<hhds::Graph>& graph, const Wire_trees& trees,
                                                    const std::shared_ptr<const physical::Parasitics>& skeleton, const std::set<std::string>& cuts);

  // Trace the actual limiting setup view after the last SI round.
  void trace_worst_setup() { trace_worst_setup_ = true; }

  // The selected buffer strengths, loads and RC are borrowed only until
  // evaluate returns. Parent indices increase toward the source. The last
  // load belongs to the source and remaining inputs are the original sinks.
  struct Route_tree {
    std::string_view driver;
    std::span<const std::string> sinks, masters;
    std::span<const uint32_t> parent;
    std::span<const float> wire_ps, load_ff;
  };
  // No plan uses the generic virtual model. An explicit, empty plan drives every sink directly.
  using Route_plan = std::optional<std::span<const Route_tree>>;

  // The detailed evaluation: everything `rank` does, then true requirements, hold, the electrical limits, and the
  // per-pin arrival, required, slack, hold slack, slew, load and capacitance (`Feedback::dense`), the worst path and
  // the totals, as OpenTimer's detailed physical evaluation returns them.
  [[nodiscard]] livehd::timing::Feedback evaluate(const std::shared_ptr<hhds::Graph>& graph, const std::shared_ptr<const physical::Parasitics>& rc,
                                                  const std::set<std::string>& cuts, Route_plan plan = {});

  // The same evaluation of a graph that is bound anew, with wires that the caller solved: `fill` gives the capacitance of each net and the
  // delay and slew of each sink, which are zero before. For a search that times one layout after the other, knows which nets did not
  // change, and reads engine() and bound() itself. No feedback comes back, and whatif() needs an evaluate() first.
  void evaluate_wires(const std::shared_ptr<hhds::Graph>& graph, const std::function<void(Wire_model&)>& fill);

  // Transient edits on top of the last evaluate(), answered incrementally by the engine (see Engine's edit
  // sessions). Valid after an evaluate(); the next rank() or evaluate() discards what is pending. Endpoint hold
  // checks are refreshed on demand. The electrical checks are the Liberty
  // slew and capacitance limits and the fanout limit of the SDC (set_max_fanout on the design).
  [[nodiscard]] livehd::timing::Whatif& whatif();

  // Virtual buffer trees (placement): drivers, by physical pin label, that stand for a synthesis fanout tree the
  // placement has not rebuilt yet, with the buffer master it will use and the fanout cap. Until cleared, such a net
  // over its driver's limits is timed as the balanced tree (Wire_model::Virtual_tree). nullptr clears them.
  struct Virtual_root {
    std::string master;
    unsigned fanout = 16;
    std::vector<std::string> strengths;  // the default only: every buffer master the realization chooses from
    Tree_order order = Tree_order::balanced;  // the default only: which loads the realization keeps on the driver
  };
  void set_virtual_roots(std::shared_ptr<const std::map<std::string, Virtual_root>> roots) { virtual_roots_ = std::move(roots); }

  void set_virtual_default(Virtual_root root) { virtual_default_ = std::move(root); }
  void copy_virtual_model(const Physical_ranker& other) {
    virtual_roots_ = other.virtual_roots_;
    virtual_default_ = other.virtual_default_;
  }
  // The model as RC data (physical::Parasitics::virtual_roots and friends), so that every later reader of a placed
  // graph whose buffers are still virtual -- the timing report, a standalone STA, a cache replay -- times it the same
  // way. record_virtual_model writes the current model (nothing when none is set); use_virtual_model replaces it.
  [[nodiscard]] bool has_virtual_model() const { return (virtual_roots_ && !virtual_roots_->empty()) || !virtual_default_.master.empty(); }
  void record_virtual_model(physical::Parasitics& rc) const;
  void use_virtual_model(const physical::Parasitics& rc);
  [[nodiscard]] const Statistics& statistics() const { return stats_; }
  // Crosstalk (synth.route.timing_si, si.hpp): the coupling capacitors between routed nets, by the physical driver labels
  // of the two nets, each pair once. While set, rank() and evaluate() correct the loads by the window-aware Miller
  // factors; evaluate() runs up to `rounds` more evaluations (windows of the last timing, factors, evaluate again) and
  // stops early when no net's correction moves by more than `tolerance_ff`. The factors carry over to the next call
  // (warm start: a repeated evaluation usually costs one window pass). nullptr or rounds 0 turns it off.
  using Si_couplings = fast::Si_couplings;
  using Si_options = fast::Si_options;
  using Si_statistics = fast::Si_statistics;
  void set_si(std::shared_ptr<const Si_couplings> couplings, Si_options options = {});
  [[nodiscard]] const Si_statistics& si_statistics() const { return si_stats_; }
  [[nodiscard]] Engine::Hold_path worst_hold_path(uint32_t endpoint) { return engine_->worst_hold_path(endpoint); }
  // Post-route hold repair (synth.dr.hold_repair): per endpoint label (after an evaluate()), the physical driver labels
  // of the nets its worst hold path may start from: the output pins of the launch flop of that path found in its fan-in cone
  // at most `depth` cells back; for a path from a port, the input port its earliest arrival starts at
  // (Engine::hold_port_origin), else every input port of the cone. Empty for an unknown label or an empty cone.
  [[nodiscard]] std::vector<std::vector<std::string>> hold_starts(std::span<const std::string> endpoints, unsigned depth = 8);
  void evaluate_edits() { engine_->evaluate_edits(); }
  [[nodiscard]] std::shared_ptr<const Critical_targets> rank_targets(const Critical_target_policy& policy);
  [[nodiscard]] const Engine* engine() const { return engine_.get(); }
  [[nodiscard]] const Bound_graph* bound() const { return bound_.get(); }
  // The binding is current for `graph`: the next rank() or evaluate() on it does not bind again (lhd flow steps: a
  // restarted flow's fresh ranker binds once where the recorded one did not, and reports the recorded counters).
  [[nodiscard]] bool binding_current(const hhds::Graph& graph) const {
    return bound_ && bound_graph_.lock().get() == &graph && bound_epoch_ == binding_epoch(graph);
  }
  // What the constraint reader and the binding could not honor, for the log.
  [[nodiscard]] std::vector<std::string> unsupported() const;

private:
  livehd::timing::Feedback detailed_feedback();
  class Whatif_impl;
  struct Mapping {
    std::vector<Pin_label> labels;     // per RC node of every net, in order (empty for a junction)
    std::vector<uint32_t> pin;         // the engine pin of each, no_index for a junction or an unmapped label
    std::vector<uint32_t> net_start;   // per RC net: first entry; plus one more
    std::vector<uint32_t> net_driver;  // per RC net: engine pin of the driver, no_index when unmapped
    std::vector<uint32_t> net_root;    // per RC net: the node of the driver
    const void* source = nullptr;      // the Tree_topology of a tree mapping
    std::shared_ptr<const livehd::timing::Feedback::Ranking::Layout> layout;
    std::vector<uint32_t> layout_pin;  // per label of the layout
  };

  static std::unique_ptr<Physical_ranker> read_checkpoint(std::string_view bytes, const Timing_model& model);
  void prepare(const std::shared_ptr<hhds::Graph>& graph, const std::shared_ptr<const physical::Parasitics>& rc, const std::set<std::string>& cuts,
               Route_plan plan = {});
  void install_plan(Wire_model& wire, std::span<const Route_tree> trees) const;
  void bind(const std::shared_ptr<hhds::Graph>& graph);
  uint64_t binding_epoch(const hhds::Graph& graph) const;
  void build_engine(const std::set<std::string>& cuts, const physical::Parasitics& rc);
  // engine_->evaluate() or rank(), with the names of the design in what they report about a clock that has no arrival.
  void run_engine(void (Engine::*step)());
  bool mapping_valid(const physical::Parasitics& rc) const;
  void remap(const physical::Parasitics& rc);
  uint32_t resolve_label(const Pin_label& label) const;
  Wire_model ideal_wires() const;
  Wire_model wire_model(const physical::Parasitics& rc, Route_plan plan);
  void set_wires(Wire_model wire);
  // engine_->evaluate(), the rounds of set_si, and what trace_worst_setup() asked for.
  void evaluate_engine();
  void install_net(Wire_model&, const physical::Rc_net&, std::span<const uint32_t> pins, uint32_t root, uint32_t driver, Net_solver::Solved&);
  livehd::timing::Feedback ranking_feedback(const std::shared_ptr<const physical::Parasitics>& rc);
  void build_layout(Mapping& m, std::span<const Pin_label> labels, size_t nets);
  void remap_trees(const std::shared_ptr<const Tree_topology>& topology);
  Wire_model wire_model_trees(const Wire_trees& trees);

  std::vector<std::string> frozen_names_;
  std::unordered_map<std::string, uint32_t> frozen_cells_;
  struct Liberty {
    std::vector<std::string> texts;  // moved here from the options
    Cell_types types;
    Sdc_units units;
  };
  [[nodiscard]] static std::shared_ptr<const Liberty> read_liberty(Options& options);
  Physical_ranker(std::shared_ptr<const Liberty> liberty, Options&& options);
  std::shared_ptr<const Liberty> liberty_;
  const Cell_types& types_;
  Options options_;
  bool trace_worst_setup_ = false;
  std::unique_ptr<Bound_graph> bound_;
  // Rejected placement trials can free their graph and reuse its address for the next trial.
  std::weak_ptr<hhds::Graph> bound_graph_;
  uint64_t bound_epoch_ = 0;
  std::unique_ptr<Engine> engine_;
  Constraints constraints_;
  void bind_port_drives();
  std::shared_ptr<const Feedback::Port_drives> port_drives_;
  std::set<std::string> engine_cuts_;
  // Views into the graph (valid while it is bound): instance name -> cell, bare port name -> its pin.
  absl::flat_hash_map<std::string_view, uint32_t> port_index_;
  std::unique_ptr<Bound_names> names_;
  Mapping mapping_;
  bool mapping_bound_ = false;
  Statistics stats_;
  // The cells an open what-if added, by instance name, and the other way round.
  std::unordered_map<std::string, uint32_t> added_cells_;
  std::unordered_map<uint32_t, std::string> added_names_;
  std::unique_ptr<Whatif_impl> whatif_;
  std::shared_ptr<const physical::Parasitics> rc_;  // the snapshot the engine was last evaluated with
  size_t mapping_generation_ = 0;
  Net_solver solver_;
  std::shared_ptr<const Tree_topology> mapping_topology_;  // keeps the topology of a tree mapping alive
  Virtual_root virtual_default_{};
  std::shared_ptr<const std::map<std::string, Virtual_root>> virtual_roots_;
  void fill_virtual(Wire_model& wire) const;
  // Crosstalk state (set_si): the engine net of each driver of the couplings for the binding `si_binds_` (stats_.binds), and
  // the warm factors per coupling and direction ([2 * coupling + side]).
  [[nodiscard]] bool si_active() const { return si_couplings_ && !si_couplings_->pairs.empty() && si_options_.rounds > 0; }
  [[nodiscard]] Si_coupled si_coupled() const { return {si_couplings_->pairs, si_net_of_}; }
  void apply_si(Wire_model& wire);
  void iterate_si();
  std::shared_ptr<const Si_couplings> si_couplings_;
  Si_options si_options_{};
  Si_statistics si_stats_{};
  std::vector<uint32_t> si_net_of_, si_nets_;  // si_nets_: the engine nets with a coupling
  Si_factors si_k_;
  size_t si_binds_ = ~size_t{0};
};

}  // namespace livehd::timing::fast
