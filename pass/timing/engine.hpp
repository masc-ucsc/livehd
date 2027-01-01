// This file is distributed under the BSD 3-Clause License. See LICENSE for
// details.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/wire_estimate.hpp"
#include "netlist.hpp"
#include "pi_response.hpp"
#include "window.hpp"

// The propagation of the fast timing engine: arrival and slew forward, required
// time backward, for every Liberty corner in one walk of the levelized pins, in
// single precision.
//
// What it times: delay arcs of combinational cells; edge-triggered flip-flops
// with ideal or propagated clocks (clock to output, setup and hold checks);
// primary inputs with an input delay and a transition; primary outputs with an
// output delay and a load. Cell delay and output slew come from the NLDM tables
// at the input slew and the total load of the net (pin capacitances plus wire
// capacitance); with Timing_model::effective_load the driver of a solved wire
// sees the effective part of it (pi_response.hpp). Rise and fall are kept
// apart. A wire contributes an optional delay and slew term per sink, a load
// per net (Wire_model; no_index means zero wire). Everything it does not time
// is listed in Report::unsupported.
//
// What it computes: per pin, per corner and transition, the late arrival, slew
// and required time; the early arrival and slew on the hold corner; the
// endpoint slack; per clock the worst and total negative slack and the
// achievable period; per-pin criticality when requested; the electrical limit
// violations; the worst path.
namespace livehd::timing::fast {

struct Clock {
  std::string name;
  std::string port; // the input port that is the ideal clock source (used when
                    // source_pins is empty)
  float period_ps = 1000;
  float uncertainty_ps = 0; // taken off every setup requirement of the clock
  float slew_ps = 0;        // the ideal transition at every clock pin
  // The pins the ideal clock starts at: port pins or the pins of cells (a clock
  // made on the output of a macro, a generated clock on a divider or on an
  // output port). The network of a clock stops at a source pin of another
  // clock. Empty with an empty `port`: a virtual clock, which only references
  // IO delays.
  std::vector<uint32_t> source_pins;
  uint32_t group = 0; // the launch group of the flip-flops this clock clocks
  bool propagated = false;
  uint32_t master = no_index; // Generated clock whose physical insertion starts
                              // on this master.
  std::optional<float> high_ps{};  // SDC waveform, default half-period
  // Early rise/fall, late rise/fall. Propagated insertion replaces only the ideal network component.
  std::array<float, 4> source_latency{}, network_latency{};
  // The edges with a source latency of their own, also one of 0: a propagated generated clock starts there. On its other edges
  // the source latency is that of the master, which its pins get through the clock path.
  std::array<bool, 4> source_given{};
  // The explicit latency at a register or a memory. A tree has its delay in place of the network latency.
  [[nodiscard]] float latency(unsigned edge, bool tree) const { return source_latency[edge] + (tree || propagated ? 0.f : network_latency[edge]); }
};
struct Input_delay {
  std::string port, clock; // an empty clock is the first one
  float delay_ps = 0, slew_ps = 0;
  uint32_t group = 0;             // the launch group
  bool late = true, early = true; // which walks the port launches (-max only:
                                  // late; -min only: early)
  float early_delay_ps =
      0; // used when `early_set`; otherwise the hold walk starts at delay_ps
  bool early_set = false;
  // set_driving_cell: the port is driven by this output pin of a cell of this
  // type. The arrival grows by the cell's delay at the load of the port's net
  // less its delay without load, and the slew is the cell's output slew at that
  // load (slew_ps is then the transition at the input of the driving cell).
  uint32_t drive_type = no_index, drive_pin = 0;
  // When the transitions differ, retain the early rise/fall and late rise/fall
  // separately. Unselected edges have no arrival (+inf early, -inf late).
  // The scalar values above remain the bounds over the selected edges.
  std::optional<std::array<float, 4>> edge_delays_ps{};
  [[nodiscard]] float delay(unsigned t, bool hold) const {
    if (edge_delays_ps) {
      return (*edge_delays_ps)[(hold ? 0 : 2) + t];
    }
    return hold && early_set ? early_delay_ps : delay_ps;
  }
};
struct Output_delay {
  std::string port, clock;
  float delay_ps = 0, load_ff = 0;
  bool check = true; // false: only the load of the port (a set_load without a
                     // set_output_delay)
  // false: the port has no output delay against a clock; it is an endpoint only
  // for the groups an endpoint relation (set_max_delay) names, with nothing but
  // that delay as its requirement.
  bool clocked = true;
  std::optional<float> min_delay_ps{}; // external minimum delay, subtracted
                                       // from its capture edge
  std::string min_clock{};
};
// The setup relation of one endpoint for the arrivals of one launch group
// (no_index: of every group), in place of the relation between the group and
// the capture clock. +inf: not checked, for hold neither (a false path from
// some start points to this endpoint). A delay: set_max_delay, the time the
// path may take from its launch edge (the setup time or the output delay and
// the uncertainty still come off; hold is unchanged). A relation between clocks
// that is +inf (a false path, asynchronous groups) stays unchecked whatever a
// delay says.
struct Endpoint_relation {
  uint32_t pin = 0, group = no_index;
  float setup_ps = std::numeric_limits<float>::infinity();
};
struct Clock_derates {
  // Global, dimensionless delay multipliers, indexed by early (0) or late (1).
  std::array<float, 2> cell{1, 1}, net{1, 1};
  bool operator==(const Clock_derates &) const = default;
};
// A projected sink has its own edge and slew per corner, in the same
// early-rise, early-fall, late-rise, late-fall order as set_clock_latency.
struct Projected_clock {
  std::array<float, 4> arrival{}, slew{};
};
struct Constraints {
  std::vector<Clock> clocks;
  // The clock relation and launch group of each physical clock's falling edge.
  // Entries identify virtual clocks with their own phase and no network.
  std::vector<uint32_t> falling_clocks;
  // Unshifted launch-to-capture separation before exceptions, for transparent
  // latch windows.
  std::vector<float> nominal_edges_ps;
  // A register start with a pin-specific exception has a group per source
  // clock.
  std::map<uint32_t, std::vector<uint32_t>> register_groups;
  std::vector<Input_delay> inputs; // an input port without an entry: arrival 0,
                                   // default slew, default_input_group
  std::vector<Output_delay>
      outputs; // an output port without an entry is not an endpoint
  float default_input_slew_ps = 0;
  // False paths: no arrival or required time passes through a cut pin, and an
  // excluded endpoint has no check.
  std::map<uint32_t, bool> cases;
  std::vector<uint32_t> cut_pins, excluded_endpoints;
  // Launch groups. Every start point (the flip-flops of a clock, an input port)
  // launches in one group, and the arrivals of the groups are kept apart, so a
  // check can depend on where the path started: a false path or an asynchronous
  // relation between two clocks, two clocks of different periods, a false path
  // from some ports to some pins. One group (the default) is the engine without
  // any of this, at the same cost.
  uint32_t groups = 1;
  uint32_t default_input_group = 0;
  // Synthesis keeps input launches apart from state. Only the setup budget of
  // paths touching a primary port uses the optional second period per clock.
  uint32_t port_groups = 0;
  std::vector<float> port_period_ps;
  [[nodiscard]] bool from_port(size_t group) const { return (port_groups >> group) & 1u; }
  // [group * clocks + capture clock]: for setup, the time from the launch edge
  // of the group to the capture edge that checks it (the period, for one
  // clock); +inf: not checked. Empty: the period of the capture clock.
  std::vector<float> setup_relation_ps;
  // Same layout. A set_max_delay can replace the edge separation for a
  // whole launch group. Such a deadline does not scale with the clock.
  std::vector<uint8_t> fixed_setup;
  // Same layout, for hold: the capture edge that must not catch the data,
  // relative to the launch edge (0 for one clock, never positive); +inf: not
  // checked. Empty: 0.
  std::vector<float> hold_relation_ps;
  std::vector<Endpoint_relation> endpoint_relations;
  // set_max_fanout on the design: the most sinks a driver may have; 0: no
  // limit.
  float max_fanout = 0;
  // Items the constraint reader could not honor; copied into the report so that
  // nothing is dropped silently.
  std::vector<std::string> unsupported;
  // Items it honors in a simpler form. The report lists them as well, but no
  // step stops for them.
  std::vector<std::string> approximated;
  Clock_derates clock_derates;
  std::map<uint32_t, std::array<float, 4>>
      sink_latencies; // NaN for an unspecified edge/analysis.
  std::map<uint32_t, std::vector<Projected_clock>> projected_clocks;
  bool has_absolute_setup =
      false; // A set_max_delay stays fixed when a clock period changes.
  [[nodiscard]] std::optional<float> single_full_cycle_period() const;
  // The one period that every setup check has, also with several clocks.
  [[nodiscard]] std::optional<float> common_full_cycle_period() const;
  // The period of the only clock, whichever of its edges the registers use. Empty
  // with several clocks.
  [[nodiscard]] std::optional<float> single_period() const;
};
// Which loads of a virtual buffer tree stay on its driver, where they see no level of it: what the realization of the trees does.
enum class Tree_order : uint8_t {
  balanced,  // none
  slots,     // the most urgent ones, as far as the first branches leave slots: a tree that is built into the netlist
  shield,    // the most urgent ones, next to the first branches or to one stage that carries all the others: a tree that a
             // placement builds. A net on the critical paths may get such a stage without needing a tree
};

// Tree_order::shield: what is on the driver next to the loads that stay there. Stored with a netlist, so the numbers stay.
enum class Tree_root : uint8_t {
  open = 0,      // the faster one
  branches = 1,  // the first branches
  stage = 2,     // one stage, which carries all the others
  added = 3,     // the same in a net that needs no tree
};
// What was decided about the tree of a net. The rest of its plan follows from this, the loads on the driver and the netlist.
struct Tree_choice {
  Tree_root root = Tree_root::open;
  uint8_t width = 0;   // the loads of a stage, when fewer than the cap allows are faster. 0: as many levels as the cap asks for, evenly filled
  float spare_ps = 0;  // slack that the tree gave to its area
  bool operator==(const Tree_choice &) const = default;
};

// Interconnect, from the wire trees of step D. Empty vectors are zero.
struct Wire_model {
  std::vector<float> net_cap_ff; // [net * corners + corner]
  std::vector<float>
      sink_delay_ps; // [pin * corners + corner], on the sink pins of a net
  std::vector<float>
      sink_slew_ps; // same; added to the driver slew in quadrature
  // [pin] Estimated nets: the resistance on the way to a sink in kOhm. It charges what the net has by then (`sharing`), so
  // the delay follows every load of the net. That comes on top of sink_delay_ps, which stays as its owner set it.
  // from_delay: the net was solved, and sink_delay_ps holds at the loads that it has now. Engine::set_wire turns that delay
  // into a resistance, so an edit of a load moves it as it moves an estimated one.
  static constexpr float from_delay = -1;
  std::vector<float> sink_res_kohm;
  // Solved nets with Timing_model::effective_load: how much of the load is at the driver, and the resistance in front of the
  // rest, whatever the rest is by then (pi_response.hpp). Empty, or no resistance: the driver sees the whole load.
  std::vector<float> near_cap_ff, far_res_kohm;  // [net * corners + corner]
  // Solved nets: how much earlier the edge is at a sink when every pin of the net has the smallest capacitance of its range,
  // [pin * corners + corner]. Empty when no pin of the library has a range.
  std::vector<float> sink_spread_ps;
  physical::Wire_sharing sharing;
  // Virtual buffer trees (placement, synth.place.virtual_buffers): a net whose
  // driver stands for a synthesis fanout tree that placement has not rebuilt
  // yet. When the direct net would break the driver's Liberty limits (the same
  // test the expansion applies), it is timed as the balanced tree the expansion
  // will build: the root drives the first level of `buffer_type`,
  // ceil(log_fanout(sinks)) levels deep, each sink seeing the buffer stages and
  // its share of the wire. Within the limits the net stays direct, as the
  // expansion leaves it.
  struct Virtual_tree {
    uint32_t buffer_type =
        no_index; // a Cell_types index; no_index: an ordinary net
    uint32_t fanout = 16;
    bool allow_repeaters = false;
    uint32_t boundary = 0;  // mandatory isolation cells, including shared module entries downstream of a broadcast
    enum class Entry : uint8_t { plain, paired, mux_bank };
    Entry entry = Entry::plain;
    bool reset = false;
    // Of an unplaced net: what `estimate` needs for the wire of another number of readers among the same cells. A realized tree consists
    // of such nets. No area: the metal of a stage goes by its share of the loads.
    struct Region {
      float endpoint_um2 = 0, spread_um2 = 0;
      physical::Net_reach reach = physical::Net_reach::color;
    };
    Region region = {};
  };
  std::vector<Virtual_tree> net_virtual; // [net]; empty: no virtual nets
  // One immutable routing trial, used only for a full evaluation. The parent
  // of a branch or sink is another branch or no_index for the actual driver.
  struct Branch_input {
    uint32_t parent = no_index;
    float wire_ps = 0;
  };
  struct Routed_branch {
    Branch_input input;
    uint32_t type, arc;
    float load_ff;
  };
  struct Routed_tree {
    uint32_t net, first, count;
    float root_ff;
  };
  std::vector<Routed_tree> routed_trees;
  std::vector<Routed_branch> routed_branches;
  std::vector<Branch_input> routed_sinks;  // [pin]
  std::shared_ptr<const physical::Unplaced_wire> estimate;
  std::vector<uint8_t> virtual_local; // [pin] local loads bypass receiver isolation
  // Other than balanced: evaluate() times the balanced trees, orders the sinks
  // of each by their required times, and times the design again.
  Tree_order virtual_order = Tree_order::balanced;
  // The trees to go on with: the choice of each net, and the loads that stay on their drivers [pin]. evaluate() keeps them, whatever the
  // slacks are, or starts from them with `virtual_reorder`. Without choices it starts from the balanced trees.
  std::vector<Tree_choice> virtual_choice;
  std::vector<uint8_t> virtual_direct;
  bool virtual_reorder = false;
  // Crosstalk (si.hpp, synth.route.timing_si): per net, the capacitance added
  // to its late (setup) load and to its early (hold) load on top of net_cap_ff,
  // in every corner: the coupling to its routed neighbours rescaled by their
  // switching windows (negative: coupling net_cap_ff counts that the window
  // takes away). Empty, or a net past the end: none.
  std::vector<float> si_late_cap_ff, si_early_cap_ff; // [net]
  // Earliest projected tap of a logical gate with multiple physical copies.
  std::map<uint32_t, float> gate_hold_delay_ps;
  // Cell_types indices of the other buffer strengths the realization may use on
  // an `allow_repeaters` net. With them each such tree is timed with its
  // fastest strength, and behind a root stage when that shields a weak source.
  std::vector<uint32_t> virtual_strengths;
  std::vector<uint32_t> virtual_inverters;  // only offered in two-level receiver trees
  // Synthesis can realize mixed levels (direct loads beside branches). Indexed by
  // cell type, zero means no Liberty fanout limit. Empty keeps the placement model.
  std::vector<uint32_t> virtual_fanout;
};

struct Critical_target_policy {
  double window_percent = kDefaultWindowPercent;
  double max_cell_percent = kDefaultMaxCellPercent;
  bool include_violations = false;
  bool record_arcs = false;
  bool size_explicit_cells = false;  // rank named Liberty instances for sizing, without granting structural edits
};

struct Critical_arc {
  float score = -1.f;
  float slack_ps = 0.f;
  float relative_delay = 0.f;
  size_t relation = 0;
  uint32_t from = no_index, to = no_index;
  unsigned input_transition = 0, output_transition = 0;
};

struct Options {
  // Corners whose setup is timed (the worst of them rules), as a bit mask; all
  // corners by default.
  uint32_t setup_corners = ~0u;
  // The corner of the early walk and the hold check; no_index: the last corner.
  // Hold is only computed by evaluate().
  size_t hold_corner = no_index;
  // The corner whose worst-path predecessors are recorded.
  size_t path_corner = 0;
  std::optional<Critical_target_policy> critical_targets;
  // rank() leaves the required times against the true requirements instead of
  // rebased ones (one more backward walk).
  bool true_slack_in_rank = false;
  // Random variation (R14): at an endpoint the arrival grows by margin[corner]
  // / sqrt(logic depth) of itself.
  std::vector<float> depth_margin;
  // Pre-CTS only. Reserve the delay from a gate to its receiving
  // registers on setup. Never credit this estimate to hold.
  bool predict_gate_insertion = false;
  // The most loads that the clock tree will give one of its cells. The estimate times a net with more as such a tree. 0: as it is.
  uint32_t clock_fanout = 0;
  // Threads of the levelized walks of rank() and evaluate(). The result is the
  // same for every count. Edit sessions use one.
  unsigned threads = 1;
  // The part of every slew and load limit of the library that has to stay free,
  // below 1. A pin exceeds its limit from there on. Another extraction gives the
  // same nets other wires.
  float limit_margin = 0;
};

struct Clock_report {
  std::string name;
  float period_ps = 0, wns_ps = 0, tns_ps = 0, achievable_period_ps = 0;
  float hold_wns_ps = 0, hold_tns_ps = 0;
  size_t endpoints = 0;
};
struct Corner_report {
  std::string name;
  float wns_ps = 0, tns_ps = 0;
};
struct Report {
  std::vector<Clock_report> clocks;
  std::vector<Corner_report> corners;
  float wns_ps = 0, tns_ps = 0;
  size_t endpoints = 0, unclocked_endpoints = 0, unclocked_flops = 0;
  size_t stopped_flops = 0;  // a constant clock, or one behind a gate that never opens: no check, and none is missing
  size_t slew_violations = 0, capacitance_violations = 0, fanout_violations = 0;
  size_t groups = 1;
  bool unsupported_clock_phase = false;
  double electrical_excess = 0;
  bool hold_computed = false;
  std::vector<std::string> unsupported;
};

// A pin beyond its electrical limits after evaluate(): how many limits (slew,
// capacitance, fanout) and the summed excess ratio.
struct Electrical_pin {
  uint32_t pin = 0;
  uint8_t count = 0;
  float excess = 0;
};

struct Path_point {
  uint32_t pin = 0;
  unsigned transition = 0;
  float arrival_ps = 0;
};

// The clock of `pin` has no arrival: the last pin its clock path reaches is
// `end`. what() names both by index; the owner of the netlist knows the names.
class Uncharacterized_clock : public std::runtime_error {
public:
  Uncharacterized_clock(uint32_t untimed, uint32_t reached,
                        const std::string &text)
      : std::runtime_error(text), pin(untimed), end(reached) {}
  uint32_t pin, end;
};

class Ramp_curve; // engine.cpp: a precomputed ramp_through_pole
// The delay of a wire with the time constant `tau`, and the transition at its end, for one that enters it with `slew`. All ps.
class Wire_response {
public:
  explicit Wire_response(const Cell_types::Slew_measure &measure);
  [[nodiscard]] std::pair<float, float> operator()(float slew, float tau) const;

private:
  const Ramp_curve *curve_;  // of the process
};

class Engine {
public:
  Engine(Netlist &netlist, Constraints constraints, Options options = {});
  // This evaluated engine over `copy`, a copy of its netlist, for edits on one
  // thread. The state is copied, not timed again. This one must hold no edit.
  [[nodiscard]] std::unique_ptr<Engine> replica(Netlist &copy) const;

  void set_wire(Wire_model wire);
  // Replace only the crosstalk capacitances of the wire
  // (Wire_model::si_late_cap_ff, si_early_cap_ff) and recompute the loads; the
  // timing is stale until the next rank() or evaluate(). Ends an edit session.
  void set_si_caps(std::vector<float> late_ff, std::vector<float> early_ff);
  [[nodiscard]] const Wire_model &wire() const { return wire_; }
  // From the driver of its net to a sink, without a virtual tree. Early: with the smallest capacitances of the pins.
  [[nodiscard]] float wire_delay(uint32_t pin, size_t corner, bool early = false) const;
  [[nodiscard]] const Constraints &constraints() const { return constraints_; }
  // Setup only: late walk, endpoint slacks and optional setup targets. Legacy
  // pin slacks can read rebased requirements. Setup targets always use true
  // endpoint checks.
  void rank();
  // Everything: rank, then true required times, the hold walk and check, the
  // electrical checks.
  void evaluate();
  // On an evaluated plan, try the first reorder with the slacks already
  // computed. No value means the caller needs a fresh evaluation.
  [[nodiscard]] std::optional<bool> reorder_evaluated_trees();
  // After evaluate(), record predecessors in the view limiting setup.
  void trace_worst_setup();
  [[nodiscard]] size_t path_corner() const { return options_.path_corner; }
  // Refresh endpoint, hold and electrical reports after a journaled edit.
  void evaluate_edits();

  [[nodiscard]] const Report &report() const { return report_; }
  [[nodiscard]] size_t corners() const { return corners_; }
  [[nodiscard]] size_t groups() const { return groups_; }
  // Per pin. Arrival -inf: not reached; required +inf: no endpoint downstream.
  // With several launch groups these are the latest arrival, the largest slew
  // and the earliest requirement over the groups (the slack of a pin is
  // `slack`, which pairs each arrival with the requirement of its own group);
  // the overloads with a group are exact.
  [[nodiscard]] float arrival(uint32_t pin, size_t corner, unsigned t) const {
    float v = arrival_[index(pin, corner, t)];
    for (size_t g = 1; g < groups_; ++g) {
      v = std::max(v, arrival_[index(pin, g * corners_ + corner, t)]);
    }
    return v;
  }
  [[nodiscard]] float slew(uint32_t pin, size_t corner, unsigned t) const {
    float v = slew_[index(pin, corner, t)];
    for (size_t g = 1; g < groups_; ++g) {
      v = std::max(v, slew_[index(pin, g * corners_ + corner, t)]);
    }
    return v;
  }
  [[nodiscard]] float required(uint32_t pin, size_t corner, unsigned t) const {
    float v = required_[index(pin, corner, t)];
    for (size_t g = 1; g < groups_; ++g) {
      v = std::min(v, required_[index(pin, g * corners_ + corner, t)]);
    }
    return v;
  }
  [[nodiscard]] float arrival(uint32_t pin, size_t corner, unsigned t,
                              size_t group) const {
    return arrival_[index(pin, group * corners_ + corner, t)];
  }
  [[nodiscard]] float required(uint32_t pin, size_t corner, unsigned t,
                               size_t group) const {
    return required_[index(pin, group * corners_ + corner, t)];
  }
  // The hold walk's state exists after evaluate(); before it, +inf and 0. The
  // earliest over the groups.
  [[nodiscard]] float early_arrival(uint32_t pin, unsigned t) const {
    float v = std::numeric_limits<float>::infinity();
    if (!early_arrival_.empty()) {
      for (size_t g = 0; g < groups_; ++g) {
        v = std::min(v, early_arrival_[(pin * groups_ + g) * 2 + t]);
      }
    }
    return v;
  }
  [[nodiscard]] float early_arrival(uint32_t pin, unsigned t,
                                    size_t group) const {
    return early_arrival_.empty()
               ? std::numeric_limits<float>::infinity()
               : early_arrival_[(pin * groups_ + group) * 2 + t];
  }
  [[nodiscard]] float early_slew(uint32_t pin, unsigned t) const {
    float v = 0.f;
    if (!early_slew_.empty()) {
      v = std::numeric_limits<float>::infinity();
      for (size_t g = 0; g < groups_; ++g) {
        if (early_arrival_[(pin * groups_ + g) * 2 + t] !=
            std::numeric_limits<float>::infinity()) {
          v = std::min(v, early_slew_[(pin * groups_ + g) * 2 + t]);
        }
      }
      v = v == std::numeric_limits<float>::infinity() ? 0.f : v;
    }
    return v;
  }
  // The logic depth of the latest arrival.
  [[nodiscard]] uint16_t depth(uint32_t pin, size_t corner, unsigned t) const {
    size_t best = index(pin, corner, t);
    for (size_t g = 1; g < groups_; ++g) {
      if (const auto at = index(pin, g * corners_ + corner, t);
          arrival_[at] > arrival_[best]) {
        best = at;
      }
    }
    return depth_[best];
  }
  // Setup slack over the setup corners and both transitions; +inf when no path
  // passes the pin.
  [[nodiscard]] float slack(uint32_t pin) const;
  // The same slack, and the launch group whose arrival gives it (0 when no path
  // passes the pin).
  [[nodiscard]] float slack(uint32_t pin, uint32_t &group) const;
  // Rank the last evaluation on demand for one cone search. Other
  // placement and routing evaluations need only slacks.
  void rank_targets(const Critical_target_policy& policy);
  [[nodiscard]] float criticality(uint32_t pin) const {
    return pin_criticality_.empty() ? -1.f : pin_criticality_[pin];
  }
  [[nodiscard]] std::span<const Critical_arc> cell_criticality() const {
    return cell_criticality_;
  }
  [[nodiscard]] std::span<const Critical_arc> contributing_arcs() const {
    return contributing_arcs_;
  }
  [[nodiscard]] float setup_budget_ps(uint32_t pin) const;
  // Per clock, the period at which every path it captures would pass setup,
  // with the arrivals as they are. 0 when it checks nothing. What set_max_delay
  // limits is left out.
  // `paths` takes the paths that touch a primary data port apart from those
  // between registers. The later of the two gives the period of the clock.
  // `full_cycles` leaves out what has less than one cycle, such as a path
  // from a rising to a falling edge.
  struct Path_periods {
    float registers = 0, ports = 0;
  };
  // The check requiring the longest period at the current arrivals. Its
  // launch group and transition can differ from the worst slack at the
  // same pin. A corner without predecessors has no trace.
  struct Period_limit {
    float needed_ps = 0, target_ps = 0, budget_ps = 0, slack_ps = 0;
    std::vector<Path_point> path;
  };
  [[nodiscard]] std::vector<float> needed_periods(std::vector<Path_periods>* paths = nullptr, bool full_cycles = false, Period_limit* limit = nullptr) const;
  [[nodiscard]] std::span<const uint8_t> timed_combinational() const {
    return timed_combinational_;
  }
  [[nodiscard]] size_t critical_relations() const {
    return critical_relations_;
  }
  [[nodiscard]] bool approximate_criticality() const {
    return approximate_criticality_;
  }
  [[nodiscard]] size_t critical_arc_states() const {
    return critical_arc_states_;
  }
  // Nets the last timing modeled as a virtual buffer tree
  // (Wire_model::Virtual_tree) instead of a direct drive.
  [[nodiscard]] size_t virtual_buffer_count() const { return virtual_count_; }
  [[nodiscard]] double virtual_buffer_area() const { return virtual_area_; }
  [[nodiscard]] bool timed_as_tree(uint32_t net) const {
    return virtual_net(net);
  }
  // The tree a net is timed as: what its realization should build.
  struct Planned_tree {
    uint32_t buffer = no_index; // a Cell_types index; no_index: a direct net
    uint32_t branch = 0;        // loads of each stage
    bool isolated = false; // one buffer between the driver and the first stage
    bool packed = false;  // use spare slots at each depth for direct loads
    uint32_t levels = 0;  // without the isolating one
  };
  [[nodiscard]] Planned_tree planned_tree(uint32_t net) const {
    return virtual_net(net) ? Planned_tree{virt_buffer_[net], virt_branch_[net], virt_isolated_[net] != 0, virt_packed_[net] != 0,
                                           static_cast<uint32_t>(virt_levels_[net] - virt_isolated_[net])}
                            : Planned_tree{};
  }
  // Bound a wider branch by its heaviest pin and the planned buffer's
  // Liberty limits. The caller supplies the effective fanout limit.
  [[nodiscard]] uint32_t packed_branch_limit(uint32_t net, uint32_t limit) const;
  // What was decided about that tree. A plain choice for a net without one.
  [[nodiscard]] Tree_choice tree_choice(uint32_t net) const { return virtual_net(net) ? virt_choice_[net] : Tree_choice{}; }
  // Sinks the deadline order left on the roots of their trees.
  [[nodiscard]] size_t virtual_kept_sinks() const { return virt_kept_count_; }
  [[nodiscard]] bool virtual_root_sink(uint32_t sink) const { return sink < virt_kept_.size() && virt_kept_[sink]; }
  // The same without the local loads of a crossing, which have no choice.
  [[nodiscard]] bool chosen_root_sink(uint32_t sink) const {
    return virtual_root_sink(sink) && !(sink < wire_.virtual_local.size() && wire_.virtual_local[sink]);
  }
  // The load of the predicted last stage for a receiver behind the tree.
  [[nodiscard]] float virtual_leaf_load_ff(uint32_t net, size_t corner) const {
    if (!virtual_net(net)) {
      return net_load_ff(net, corner);
    }
    const auto level = virt_levels_[net];
    return virt_stage_[(static_cast<size_t>(net) * corners_ + corner) * virtual_slots + virtual_slot(level, level)].load;
  }
  [[nodiscard]] size_t virtual_tree_nets() const {
    return static_cast<size_t>(std::ranges::count_if(
        virt_levels_, [](uint8_t levels) { return levels != 0; }));
  }
  [[nodiscard]] size_t critical_scratch_bytes() const {
    return critical_scratch_bytes_;
  }
  // True for a pin on a clock network (clock source to flip-flop clock pins).
  [[nodiscard]] bool clock_network(uint32_t pin) const {
    return clock_pin_[pin] != 0;
  }
  [[nodiscard]] bool clock_inverted(uint32_t pin) const { return clock_inverted_[pin] != 0; }
  struct Clock_edge {
    float arrival = 0;
    float slew = 0;
    uint32_t parent =
        no_index; // clock pin index and transition on this selected path
    bool inverted = false; // Relative to the active edge of this domain.
  };
  [[nodiscard]] bool propagated_clock_sink(uint32_t pin) const {
    return clock_pin_[pin] && netlist_->pin_type(pin).clock &&
           constraints_.clocks[pin_clock_[pin]].propagated;
  }
  [[nodiscard]] const Clock &clock_at(uint32_t pin) const {
    return constraints_.clocks.at(pin_clock_.at(pin));
  }
  [[nodiscard]] Clock_edge clock_edge(uint32_t pin, size_t corner,
                                      unsigned transition, bool early) const;
  [[nodiscard]] float gate_insertion_ps(uint32_t clock_pin, size_t corner,
                                        unsigned transition) const;
  struct Gate_checks {
    unsigned setup_edges = 0, hold_edges = 0;
    float reserve_ps = 0;
    bool complete = false;
  };
  // One closing edge with both data transitions at each active corner.
  [[nodiscard]] Gate_checks gate_checks(uint32_t pin) const;
  // Active timing views using the reference corner's arc as an estimate.
  [[nodiscard]] uint32_t borrowed_corners(uint32_t cell, const Arc& arc) const;
  // Per data transition, with the same launch groups and enabled corners
  // as endpoint scoring. Inactive corners and missing paths give +inf.
  struct Edge_slacks {
    std::array<float, 2> setup_ps, hold_ps;
    bool setup_corner = false, hold_corner = false;
  };
  [[nodiscard]] Edge_slacks edge_slacks(uint32_t pin, size_t corner) const;
  struct Pulse_check {
    std::array<float, 2> width_ps{};
    std::array<std::optional<float>, 2> minimum_ps{};
    bool supported = false;
  };
  // Conservative full-open pulse at a propagated sink, including skew
  // between rising and falling insertion. Each Liberty limit is optional.
  [[nodiscard]] Pulse_check pulse_check(uint32_t pin, size_t corner) const;
  [[nodiscard]] bool case_fixed(uint32_t pin) const { return fixed(pin); }
  // Slack of the setup check at an endpoint, excluding requirements propagated
  // back from downstream endpoints.
  [[nodiscard]] float endpoint_setup_slack(uint32_t pin) const {
    return endpoint_slack_at(endpoint_of(pin));
  }
  // The same by the place of the endpoint, for a caller that reads many of them
  // after every edit. Edits and replicas keep the places.
  [[nodiscard]] size_t endpoint_place(uint32_t pin) const {
    return endpoint_of(pin);
  }
  [[nodiscard]] float endpoint_slack_at(size_t place) const {
    return place < endpoint_slack_.size()
               ? endpoint_slack_[place]
               : std::numeric_limits<float>::infinity();
  }
  // Hold slack of a data pin (after evaluate); +inf without a check.
  [[nodiscard]] float hold_slack(uint32_t pin) const {
    return hold_slack_.empty() ? std::numeric_limits<float>::infinity()
                               : hold_slack_[pin];
  }
  struct Hold_path {
    float slack_ps = std::numeric_limits<float>::infinity();
    uint32_t launch = no_index, capture = no_index;
    float arrival_ps = std::numeric_limits<float>::infinity();
    unsigned transition = 0;
    bool falling = false;
  };
  // The evaluated minimum check, without materializing extra launch origins.
  [[nodiscard]] Hold_path hold_check(uint32_t pin) const;
  // Pins responsible for the evaluated minimum check, after common-path credit.
  // An external capture or a conservative untracked launch has no physical pin.
  [[nodiscard]] Hold_path worst_hold_path(uint32_t endpoint);
  // The input port pin the earliest arrival at an endpoint starts from, or
  // no_index when it starts at a clock (a launch flop) or is not an endpoint. A
  // trace walk materialized on first use after an evaluation (post-route hold
  // repair).
  [[nodiscard]] uint32_t hold_port_origin(uint32_t endpoint);
  // ---- Edit sessions: transient edits on top of an evaluate(), settled
  // incrementally and undone exactly. The late setup state (arrival, slew,
  // depth, required, endpoint slack, loads) is kept up to date; the hold walk
  // and the criticality are not (they are stale until the next evaluate()).
  // Edits are journaled; rollback(mark) restores every value stored after the
  // mark. A mark is a settled state: mark() settles first.
  // Serial incremental timing only. Charge rolled-back trials too. Full
  // evaluate() sweeps have their own fixed schedule outside this counter.
  [[nodiscard]] uint64_t edit_work() const { return edit_work_; }
  // Serial edit work, including rejected trials. Full and parallel walks do not touch these counters.
  struct Tree_work {
    uint64_t reused = 0, hits = 0, misses = 0, lookups = 0, stage_hits = 0;
    void add(const Tree_work &other) {
      reused += other.reused;
      hits += other.hits;
      misses += other.misses;
      lookups += other.lookups;
      stage_hits += other.stage_hits;
    }
  };
  [[nodiscard]] Tree_work tree_work() const { return tree_work_; }
  [[nodiscard]] size_t mark();
  // Check the changed setup endpoints of a speculative edit. A failing
  // endpoint keeps its achieved slack. Positive margins stop at the guard.
  // During relative area recovery an already failing endpoint outside
  // the protected band may spend slack down to failing_floor_ps.
  [[nodiscard]] bool preserves_setup(size_t mark, double guard, float failing_floor_ps = 0);
  // For a sweep with multiple setup relations. A shared endpoint may have
  // different guards on two launches even when its worst slack is unchanged.
  struct Setup_guards {
    float least_ps = std::numeric_limits<float>::infinity();
    std::vector<float> floor_ps;  // endpoint, slot
  };
  [[nodiscard]] Setup_guards setup_guards(double window_percent, bool relative) const;
  // A relation that fails may lose `yield_ps` below its floor.
  [[nodiscard]] bool preserves_guards(size_t mark, const Setup_guards& guards, float yield_ps = 0);
  // Spare setup slack per pin, taking the minimum across the independent
  // windows of every relation through it. Leaves the critical ranking intact.
  // For final recovery, measure the window from each achieved path delay
  // even when it beats its budget, and record the corresponding endpoint
  // floors for checking edits with preserves_guards().
  [[nodiscard]] std::vector<float> window_room(double window_percent, Setup_guards* recovery = nullptr);
  void rollback(size_t mark);
  // Drop the entries after `mark` that rollback(mark) does not need: of a value
  // stored several times, all but its first entry. Marks taken after `mark` are
  // void afterwards. A session that keeps many edits and only ever returns to
  // `mark` is then as large as what it changed, not as what it did.
  void squash(size_t mark);
  [[nodiscard]] size_t journaled() const { return journal_.size(); }
  void accept_edits();
  // Undo everything and leave edit mode; the engine is then in the state
  // evaluate() left it.
  void end_edits();
  // The same cell with another type of the same interface (Netlist::retype), at
  // the engine's corners.
  void resize_cell(uint32_t cell, uint32_t type, bool allow_unary_flip = false);
  // Replace the wire of a net: its capacitance per corner, and for each listed
  // sink pin its delay and slew per corner ([pin][corner]) and its resistance
  // (Wire_model::sink_res_kohm, none when empty). Sinks not listed keep theirs.
  // `solved` is what only the solution of its tree tells. The net has none of it without one.
  struct Solved_wire {
    std::span<const float> near_cap_ff, far_res_kohm;  // [corner]
    std::span<const float> spread_ps;                  // [pin][corner], or empty: no ranges
  };
  void set_net_wire(uint32_t net, std::span<const float> cap_ff, std::span<const uint32_t> sink_pins, std::span<const float> delay_ps,
                    std::span<const float> slew_ps, std::span<const float> res_kohm = {}, const Solved_wire &solved = {});
  // A new combinational cell of `type` (not a flip-flop), without connections:
  // connect its inputs with set_net, in any order, before its output. Returns
  // its index.
  uint32_t add_cell(uint32_t type);
  // Make the net driven by `driver` have exactly `sinks`, with its wire (as
  // set_net_wire, for all sinks). The pins keep a valid order: a sink must come
  // after the driver in the design's levelized order, a new cell is placed
  // between the driver and the sinks that used to follow it (close behind a
  // driver without any), and a sink that
  // comes before the driver moves behind it when the pins it reaches inside its
  // cell come later (two inputs of a cell that trade nets), a combinational cell
  // that drives nothing yet moves behind the driver with all its pins (the
  // inputs of a new cell, in any order); otherwise this throws
  // std::domain_error
  // and the netlist is unchanged except for the keys of new pins (the caller
  // rolls back, or evaluates from scratch). Returns the net.
  uint32_t set_net(uint32_t driver, std::span<const uint32_t> sinks, std::span<const float> cap_ff, std::span<const float> delay_ps,
                   std::span<const float> slew_ps, std::span<const float> res_kohm = {}, const Solved_wire &solved = {});
  // Group the edits until the next query: without it each edit call propagates
  // the one before it. The caller may set it only while the edits of a group
  // leave every pin with a place in the order (add_cell and set_net do).
  void group_edits(bool on) { grouped_ = on; }
  // One logical edit may change several nets or several instances. Nesting
  // preserves an outer batch, including when a rejected edit returns early.
  class Edit_group {
    Engine &engine_;
    bool previous_;
  public:
    explicit Edit_group(Engine &engine) : engine_(engine), previous_(std::exchange(engine.grouped_, true)) {}
    Edit_group(const Edit_group &) = delete;
    Edit_group &operator=(const Edit_group &) = delete;
    ~Edit_group() { engine_.grouped_ = previous_; }
  };
  // Plan the virtual trees of the nets an edit changes again (balanced: the
  // urgent sinks evaluate() kept on a root stay there, new ones join the tree).
  // Off, such a net keeps the plan of its old sinks.
  void replan_edited_trees(bool on) { replan_edits_ = on; }
  // Give a new net the tree options of another one, and with `choice`, for a driver that takes its loads, what was decided about its tree.
  void inherit_tree(uint32_t net, uint32_t from, bool choice);
  // A load of an edit takes the place of one that stays on the driver of its tree. Call it before set_net.
  void keep_on_driver(uint32_t sink);
  // Number of clock pins reevaluated by the most recent clock-subtree edit.
  [[nodiscard]] size_t last_clock_edit_pins() const { return clock_edit_pins_; }
  // Propagate the pending edits; every query below does it first.
  void settle();
  // On: the slack queries (wns, tns, tns_below, failing_endpoints,
  // preserves_setup, pin_electrical, endpoint_setup_slack after one of them)
  // leave the required times for later: no endpoint slack depends on them.
  // mark(), accept_edits() and settle() complete them, and rollback() drops
  // them, so a refused trial never walks backward. Until then slack() and
  // required() are old values: the caller settles before it reads them.
  void defer_required(bool on) { defer_required_ = on; }
  // Edits that nobody asks a time about, like the ones a former run made: from here on they change the netlist, its wires and
  // the order of its pins, and nothing is propagated. Every time value stays the old one. The design needs a new engine then.
  void stop_timing() { stopped_ = true; }
  // What the slack queries do first.
  void settle_slack();
  [[nodiscard]] float
  wns(); // worst endpoint slack over the setup corners, +inf without endpoints
  [[nodiscard]] float tns(); // sum of the negative endpoint slacks
  // The longest clock period, plus what the worst path of the last evaluate() misses its requirement by. Limits on a change of a
  // delay are shares of it: they mean the same on every design and technology.
  [[nodiscard]] float longest_path_ps() const;
  // The critical path delay (core/critical_path.hpp): what the worst setup check
  // allows, whether a clock or set_max_delay gives it, less its slack. 0 without
  // a check.
  [[nodiscard]] float critical_path_ps();
  // The same sum against a limit: how far the endpoints at or below `limit_ps`
  // of slack are below it, as a negative total (tns() is tns_below(0)). An edit
  // that leaves it unchanged moved no endpoint to or further below the limit.
  [[nodiscard]] float tns_below(float limit_ps);
  [[nodiscard]] float settled_slack(uint32_t pin) {
    settle();
    return slack(pin);
  }
  // Hold checks are rebuilt lazily after a journaled timing change.
  [[nodiscard]] float settled_hold_slack(uint32_t pin);
  // Setup slack of the endpoints below a limit, ascending.
  [[nodiscard]] std::vector<std::pair<uint32_t, float>>
  failing_endpoints(float below_ps);
  // The electrical limits of one pin as evaluate() counts them: {limits
  // exceeded, excess ratio}.
  [[nodiscard]] Electrical_pin pin_electrical(uint32_t pin);
  // Trial filter only. Settle arrivals through this pin, leaving downstream
  // work queued for the next timing query or rollback. Does not settle slack.
  [[nodiscard]] Electrical_pin trial_electrical(uint32_t pin);

  // The pins over a limit (after evaluate), in pin order.
  [[nodiscard]] const std::vector<Electrical_pin> &electrical_pins() const {
    return electrical_pins_;
  }
  // Total load of a net in a corner, fF (pin capacitances plus wire).
  // The SDC load of an output terminal, in the same units as a Liberty input
  // pin.
  [[nodiscard]] float output_load_ff(uint32_t cell) const {
    return port_load_.at(cell);
  }
  [[nodiscard]] float net_load_ff(uint32_t net, size_t corner) const {
    return net_load(net, corner, false);
  }
  // How much earlier an input port would switch with so much less load on its
  // net, ps. Zero unless a driving cell is in front of it (set_driving_cell).
  [[nodiscard]] float input_relief_ps(uint32_t port_cell, float less_ff) const;
  // Endpoint-only selection for synthesis. Recompute from current arrivals,
  // including journaled edits, without propagating criticality through every arc.
  // No selection when a setup family cannot be evaluated exactly.
  struct Setup_window {
    std::vector<uint32_t> pins;
    // Conservative for a gate shared across multiple setup relations.
    float slack_limit = -std::numeric_limits<float>::infinity();
  };
  [[nodiscard]] std::optional<Setup_window> setup_window(double window_percent) const;
  // The endpoint pins, in pin order.
  [[nodiscard]] std::vector<uint32_t> endpoint_pins() const;
  // The clock pins whose edges check an endpoint: of its register, or of the
  // gate it controls. None for an output port.
  [[nodiscard]] std::vector<uint32_t> capture_pins(uint32_t endpoint) const;
  // The delay of a cell arc in a corner for an (input, output) transition pair;
  // NaN when the pair is not an arc.
  [[nodiscard]] float arc_delay(uint32_t cell, uint32_t arc, size_t corner,
                                unsigned in, unsigned out) const;
  // Replay a specified structural path with the computed arc delays and
  // slews. Return no estimate if no group has a complete transition chain.
  [[nodiscard]] std::vector<Path_point>
  estimate_path(std::span<const uint32_t> pins) const;
  // The worst setup path of the path corner ending at `endpoint` (or at the
  // worst endpoint), start first.
  [[nodiscard]] std::vector<Path_point>
  worst_path(uint32_t endpoint = no_index) const;
  [[nodiscard]] bool endpoint_path_covers_worst(uint32_t pin) const;
  [[nodiscard]] std::string endpoint_clock(uint32_t pin) const;
  [[nodiscard]] size_t bytes() const;

private:
  Engine(const Engine &) = default; // see replica()
  // A per-pin array whose copy has room to grow: a replica adds cells at once,
  // and an exact copy would be copied a second time by the first of them.
  template <class T> struct Roomy : std::vector<T> {
    using std::vector<T>::vector;
    Roomy(const Roomy &from) : std::vector<T>() {
      this->reserve(from.size() + from.size() / 64 + 1024);
      this->insert(this->end(), from.begin(), from.end());
    }
    Roomy(Roomy &&) noexcept = default;
    Roomy &operator=(const Roomy &) = default;
    Roomy &operator=(Roomy &&) noexcept = default;
    ~Roomy() = default;
  };
  struct Predecessor {
    uint32_t pin = no_index;
    uint8_t transition = 0;
  };
  struct Endpoint {
    uint32_t pin = 0;
    uint32_t clock = 0;
    bool port =
        false; // a primary output (otherwise the data pin of a flip-flop)
    bool unclocked = false; // a primary output without a max delay: setup only
                            // by endpoint relation
    uint32_t hold_clock =
        no_index; // output min delay may refer to a different clock
    float output_min_ps = 0;
    bool external_output = false;
    // A data input of a gate in the clock network, checked against the clock
    // input of that gate instead of by library arcs.
    uint32_t gate_clock = no_index;
    uint8_t opens = 0; // the transition of gate_clock that opens the gate
  };
  // The state of a pin is kept per slot: a Liberty corner in a launch group
  // (slot = group * corners + corner).
  [[nodiscard]] size_t index(uint32_t pin, size_t slot, unsigned t) const {
    return (static_cast<size_t>(pin) * slots_ + slot) * 2 + t;
  }
  [[nodiscard]] size_t path_index(uint32_t pin, size_t group,
                                  unsigned t) const {
    return (static_cast<size_t>(pin) * groups_ + group) * 2 + t;
  }
  struct Latch_phase {
    uint32_t group;
    float opening_ps;
  };
  [[nodiscard]] Latch_phase latch_phase(uint32_t cell, uint32_t group,
                                        bool early = false) const;
  [[nodiscard]] uint32_t launch_group(uint32_t pin, uint32_t clock) const;
  // The clock whose active edge is this transition (0 rise, 1 fall) at a
  // clock-network pin. An odd number of inversions from the source swaps the
  // two. no_index: a falling edge without phase tables.
  [[nodiscard]] uint32_t edge_clock(uint32_t pin, unsigned transition) const;
  [[nodiscard]] float setup_relation(size_t group, size_t clock) const;
  [[nodiscard]] float hold_relation(size_t group, size_t clock) const;
  struct Seed {
    float arrival = 0, slew = 0;
  };
  [[nodiscard]] Seed input_seed(uint32_t port_cell, size_t corner, unsigned t,
                                bool early, bool clock_source = false,
                                float less_ff = 0) const;
  [[nodiscard]] uint32_t input_group(uint32_t port_cell) const;
  [[nodiscard]] double fanout_excess(uint32_t pin) const;

  void prepare();
  void refresh_cases(bool schedule);
  bool transition_enabled(uint32_t cell, const Arc &arc, unsigned in,
                          unsigned out) const;
  bool arc_enabled(uint32_t cell, const Arc &arc) const;
  // No case value rules out an input state: every open timed arc of the cell
  // counts, in each of its transitions.
  bool unconstrained(uint32_t cell) const {
    return cell >= case_rows_.size() || case_rows_[cell] == ~uint64_t{0};
  }
  bool fixed(uint32_t pin) const {
    return pin < case_value_.size() && case_value_[pin] >= 0;
  }
  std::vector<int8_t> case_value_;
  std::vector<uint64_t> case_rows_;
  bool cases_dirty_ = false;
  std::vector<uint8_t> mark_clock_network();
  [[nodiscard]] bool passes_clock(uint32_t input, uint32_t output) const;
  [[nodiscard]] bool closed_gate(uint32_t cell) const;
  void predict_gate_insertion();
  std::unordered_map<size_t, float> gate_insertion_;
  void trace_generated_clock_logic();
  [[nodiscard]] uint32_t waveform_domain(uint32_t pin) const;
  void propagate_clocks(std::span<const uint32_t> dirty = {});
  void refresh_clock_metadata();
  void dirty_clock(uint32_t pin);
  [[nodiscard]] std::optional<float>
  scheduled_latency(uint32_t pin, unsigned transition, bool early) const;
  // Which latency of its clock (Clock::source_latency) a transition of a clock pin has: that of the edge that arrives there.
  [[nodiscard]] unsigned latency_edge(uint32_t pin, unsigned transition, bool early) const { return (early ? 0 : 2) + (transition ^ clock_inverted_[pin]); }
  float common_clock_credit(uint32_t early_pin, uint32_t late_pin,
                            size_t corner, unsigned early_edge,
                            unsigned late_edge) const;
  float setup_clock_credit(uint32_t pin, size_t slot, unsigned transition,
                           uint32_t capture, unsigned capture_edge,
                           std::vector<Path_point> *path) const;
  bool clock_spread_ = false;
  std::vector<uint8_t> clock_has_children_;
  // Union of setup credit searches since the last full endpoint walk.
  // Keeping membership across rollback is conservative for both frames.
  // Each search stays in one slot. The low two bits mark its visited
  // transitions, the other bits identify the search. Any nonzero entry
  // also belongs to the union used by incremental propagation.
  mutable std::vector<uint32_t> setup_credit_seen_;
  mutable uint32_t setup_credit_epoch_ = 0;
  mutable std::vector<std::unordered_map<uint64_t, float>> clock_credit_cache_;
  std::vector<uint32_t> clock_index_, clock_sources_, clock_order_,
      clock_position_, dirty_clocks_;
  std::unordered_map<uint32_t, uint32_t> generated_masters_, generation_logic_;
  std::vector<std::vector<uint32_t>> clock_children_;
  std::vector<Clock_edge> clock_undo_;
  size_t clock_edit_pins_ = 0;
  std::vector<Clock_edge> clock_early_, clock_late_;
  void compute_loads();
  bool compute_net_load(uint32_t net);
  void resist_solved_wires();
  // After another load on it: its sinks behind an estimated resistance have another wire delay.
  void push_wire(uint32_t net);
  void store_resistance(std::span<const uint32_t> sinks, std::span<const float> res_kohm);
  void store_solved(uint32_t net, std::span<const uint32_t> sinks, const Solved_wire &solved);
  void resize_solved(size_t nets);
  void seed_late();
  void forward_late();
  void seed_endpoints(bool rebased, bool refresh = false);
  [[nodiscard]] float endpoint_seed(size_t endpoint, size_t slot,
                                    unsigned transition) const;
  struct Tree_delays;
  bool recompute_arrival(uint32_t pin, bool reuse_arcs = false, Tree_delays* trees = nullptr);
  template <class Visit> void sweep(bool backward, const Visit &visit);
  void recompute_required(uint32_t pin);
  [[nodiscard]] float endpoint_budget(size_t endpoint, size_t group,
                                      uint32_t clock = no_index) const;
  [[nodiscard]] float
  endpoint_requirement(size_t endpoint, size_t corner, unsigned transition,
                       std::vector<Path_point> *path = nullptr) const;
  void refresh_requirement(size_t endpoint);
  void find_gate_controls();
  [[nodiscard]] uint32_t last_clocked_pin(uint32_t pin) const;
  [[nodiscard]] float gate_hold_relation(const Endpoint &endpoint,
                                         size_t group) const;
  void backward();
  void measure_endpoints();
  struct Setup_families;
  [[nodiscard]] Setup_families setup_families() const;
  [[nodiscard]] bool approximate_families() const;
  [[nodiscard]] float relation_slack(size_t endpoint, size_t slot) const;
  [[nodiscard]] std::vector<Path_point> trace_path(uint32_t endpoint, size_t group, unsigned transition) const;
  // [pin * 2 + transition]: the arrivals of a slot by where the path starts,
  // with the delays as they are. The later of the two is the arrival.
  struct Launches {
    std::vector<float> ports, registers;
  };
  [[nodiscard]] Launches launches(size_t slot) const;
  void criticality_pass();
  template <bool Room>
  void walk_windows(const Critical_target_policy& policy, std::span<float> room, Setup_guards* recovery = nullptr);
  void forward_early(bool trace_origins = false);
  Hold_path hold_path(size_t endpoint,
                      std::array<float, 2> *by_edge = nullptr) const;
  void check_hold();
  void check_electrical();
  [[nodiscard]] Electrical_pin electrical_at(uint32_t pin) const;
  void electrical_excess(uint32_t pin, double &slew_excess,
                         double &cap_excess) const;
  void mark_start_points();
  [[nodiscard]] float sink_cap(uint32_t pin, size_t corner) const;
  [[nodiscard]] float net_load(uint32_t net, size_t corner, bool early) const;
  [[nodiscard]] std::array<float, 2>
  transition_loads(uint32_t net, size_t corner, bool early) const;
  // The late load of a net as its driver sees it, or the one that makes the early edge at a sink: with the smallest pins there is
  // less behind the resistance, in the proportion of the delays. No resistance: the net was not solved, and all of it is at the
  // driver.
  [[nodiscard]] Pi_load pi_load(uint32_t net, size_t corner, uint32_t early_sink = no_index) const;
  // The delay of an arc into a net and the slew at its output, from the tables at this input slew. The load is the one of the edge.
  // A missing slew table gives `no_slew`.
  struct Edge_time {
    float delay = 0, slew = 0;
  };
  [[nodiscard]] Edge_time gate_time(uint32_t delay_table, uint32_t slew_table, float input_slew, float load_ff, Pi_load net, size_t corner,
                                    float no_slew = 0) const;
  // The delay to a sink of the net and the slew there, for the slew at the driver.
  [[nodiscard]] std::pair<float, float> wire_time(const Pi_load &net, size_t corner, float slew, float wire_delay_ps) const;
  // Virtual buffer trees (see Wire_model::Virtual_tree).
  void plan_virtual_trees();
  struct Virtual_plan {
    bool tree = false;
    bool legal = false;                // some strength respects every limit
    float source_ps = 0, sink_ps = 0;  // the source alone; through every level
    uint32_t branch = 0;               // the most loads of a stage
  };
  Virtual_plan plan_virtual_tree(uint32_t net, bool replan, float spare_ps = 0);
  void total_virtual_trees();
  void count_kept_sinks();
  [[nodiscard]] bool keeps_tree(uint32_t net) const;
  bool order_virtual_trees(bool more);
  void evaluate_trees(unsigned first_round);
  // What an order spends and asks for, all shares of the clock period or of the longest path.
  struct Tree_limits {
    float spare = 0;     // a load with more slack gives the rest to the area of its tree
    float critical = 0;  // the slack of the nets that may get a stage for time alone
    float stage = 0;     // what such a stage gains at least
    float noise = 0;
  };
  // One load of a tree. `behind`: from the driver to it, as last timed.
  struct Tree_load {
    float slack = 0;
    uint32_t pin = 0;
    float behind = 0;
  };
  [[nodiscard]] Tree_limits tree_limits() const;
  bool relax_tree(uint32_t net, const Tree_limits &limits);
  bool fill_tree(uint32_t net, const Tree_limits &limits, std::vector<Tree_load> &loads);
  bool shield_tree(uint32_t net, const Tree_limits &limits, std::vector<Tree_load> &loads);
  bool reorder_tree(uint32_t net, const Tree_limits &limits, std::vector<Tree_load> &loads);
  void drop_tree(uint32_t net);
  void tree_loads(uint32_t net, std::vector<Tree_load> &loads) const;
  [[nodiscard]] const Arc *drive_arc(uint32_t driver) const;
  [[nodiscard]] bool virtual_net(uint32_t net) const {
    return net < virt_levels_.size() && virt_levels_[net] != 0;
  }
  // Delay and slew from the root's output to a sink through the planned stages;
  // `slew` is the root's output slew.
  [[nodiscard]] std::pair<float, float> virtual_sink(uint32_t net, uint32_t sink, size_t corner, unsigned t, float slew, Tree_work *work = nullptr) const;
  [[nodiscard]] float virtual_delay(uint32_t net, uint32_t sink, size_t slot,
                                    unsigned t, float slew) const;
  // From the driver of a net to a sink, for the transition that leaves the driver.
  [[nodiscard]] float net_delay(uint32_t net, uint32_t sink, size_t slot, unsigned t, float slew) const;

  Netlist *netlist_; // never null, replica() points its copy elsewhere
  const Cell_types &types_;
  Constraints constraints_;
  Options options_;
  size_t corners_ = 0, hold_corner_ = 0, groups_ = 1, slots_ = 0;
  Wire_model wire_;

  // Per pin.
  Roomy<float> arrival_, slew_, required_, early_arrival_, early_slew_,
      hold_slack_;
  std::vector<float> pin_criticality_;
  std::vector<Critical_arc> cell_criticality_;
  std::vector<Critical_arc> contributing_arcs_;
  std::vector<uint8_t> timed_combinational_;
  size_t critical_relations_ = 0;
  size_t critical_arc_states_ = 0, critical_scratch_bytes_ = 0;
  bool approximate_criticality_ = false;
  struct Hold_launch {
    uint32_t pin =
        no_index; // the launch clock of the earliest path, or an external input
    uint32_t second_pin = no_index;
    float second = std::numeric_limits<float>::infinity(),
          others = std::numeric_limits<float>::infinity();
    void consider(float &first, uint32_t origin, float arrival);
  };
  std::vector<Hold_launch> hold_launch_;
  std::vector<uint32_t>
      early_port_; // forward_early(true) only: per early arrival, the input
                   // port its path starts at
  Roomy<uint16_t> depth_;
  Roomy<Predecessor> predecessor_;
  std::vector<uint8_t>
      clock_pin_; // 0 data, 1 inside the clock network, 2 a flop's clock pin
  std::vector<uint8_t> pin_clock_;      // the clock id of a clock-network pin
  std::vector<uint8_t> clock_inverted_; // odd negative-unate arcs between the
                                        // clock source and this pin
  bool unsupported_ideal_phase_ = false;
  // Per net, per corner.
  std::vector<float> load_, early_load_;
  std::vector<float> behind_;  // what the resistance to each sink charges but for the sink's own share; empty: no estimated wire
  // Virtual buffer trees, planned once per wire model: per net the buffer
  // levels (0: timed direct) and per net, corner and stage 0..levels the load
  // each driver of that stage sees (stage 0 is the root). A long tree is a chain of single buffers that widens towards its
  // loads. The buffers of the chain are all alike, so one place is enough for them, next to one for the root and ten for the
  // last stages: these hold every wider stage of a tree with up to 2048 loads.
  static constexpr size_t max_virtual_levels = 250, virtual_slots = 12;
  static constexpr size_t virtual_slot(size_t stage, size_t last) {
    return stage == 0 || last < virtual_slots ? stage : stage + virtual_slots <= last + 1 ? 1 : stage + virtual_slots - 1 - last;
  }
  size_t virtual_count_ = 0;
  double virtual_area_ = 0;
  std::vector<uint8_t> virt_levels_;
  std::vector<uint32_t> virt_buffer_;  // [net] the buffer type
  std::vector<uint8_t> virt_isolated_; // [net] 1: the first level sits at the
                                       // root and takes no wire
  std::vector<uint8_t> virt_packed_;
  std::vector<uint32_t> virt_cells_;   // [net] the cells of its tree
  std::vector<uint32_t> virt_branch_; // [net] loads of each stage
  std::vector<uint8_t> virt_kept_;     // [pin] 1: a sink kept on the root of
                                       // its tree; empty: none
  std::vector<Tree_choice> virt_choice_;  // [net] a later plan of the net keeps it
  size_t virt_kept_count_ = 0;
  bool virt_ordered_ = false;          // the trees of this wire model have their order
  Roomy<float> virt_delay_;            // [index(pin, slot, t)] the tree delay a
                                       // sink's arrival used; NaN: none
  // What a driver of a stage sees, and how much of that the resistance on the way to one of its loads charges (Wire_sharing).
  struct Virtual_stage {
    float load = 0, behind = 0;
    float way = 0;  // the resistance to one of them over that to a load of the whole net. 0: the stages share the latter
  };
  std::vector<Virtual_stage> virt_stage_;  // [(net * corners + corner) * virtual_slots + virtual_slot(stage)]
  std::vector<float> direct_behind_;       // [net * corners + corner] the same share in the net without its tree
  std::vector<const Ramp_curve*> ramp_;  // [corner] what a wire makes of the transition of its driver
  std::vector<const Pi_response *> pi_;  // [corner] the same for solved wires, and what they hide from the driver; empty without any
  std::vector<Electrical_pin> electrical_pins_;
  std::vector<uint32_t> port_input_; // per cell: the index of its input
                                     // constraint, no_index without one
  // Delay of every timed arc of every cell: [cell block][arc][slot][combo].
  Roomy<float> arc_delay_;
  std::vector<uint32_t> cell_base_,
      arc_offset_; // arc_offset_: per arc of the type table, in floats per
                   // corner
  std::vector<uint32_t> type_block_;
  // Per port cell.
  std::vector<float> port_load_, port_delay_;
  std::vector<Endpoint> endpoints_;
  std::vector<float> endpoint_slack_,
      endpoint_path_slack_; // worst setup corner; the path corner
  std::vector<uint8_t> endpoint_path_transition_, endpoint_path_group_;
  std::vector<float> endpoint_override_; // [endpoint][group]: its
                                         // Endpoint_relation; NaN without one
  std::vector<float> before_;            // scratch of settle()
  std::vector<float> clock_wns_;         // [clock * corners + corner]
  // Why no path goes through a pin, zero when paths may: a constraint says so,
  // or it is a clock pin or gate output that no clock reaches.
  static constexpr uint8_t by_constraint = 1, no_clock = 2;
  std::vector<uint8_t> cut_, excluded_;
  bool required_rebased_ = false;
  bool rebased_ = false; // the requirements the endpoints were last seeded with
  static constexpr size_t no_endpoint = ~size_t{0};
  std::vector<float>
      endpoint_required_; // [endpoint][slot][transition], as seeded
  // The journal of an edit session (see mark/rollback): every stored value
  // keeps its old one.
  enum class Undo_kind : uint8_t {
    arrival,
    slew,
    required,
    depth,
    predecessor,
    arc_delay,
    load,
    early_load,
    clock_edge,
    wire_cap,
    wire_delay,
    wire_slew,
    wire_res,
    wire_near,
    wire_far,
    wire_spread,
    behind,
    endpoint_required,
    endpoint_slack,
    virtual_delay,
    cell_type,
    netlist_edit,
    grow_cells,
    grow_nets,
    virtual_plan,
    virtual_kept,
    key
  };
  struct Undo {
    Undo_kind kind;
    uint8_t aux; // the transition of a predecessor
    uint32_t old_bits;
    size_t index;
  };
  // Incremental forward waves often change arrival without changing slew or load.
  // Cache only pure table results. Both table ids are part of the key so sizing
  // and rollback never need to invalidate or journal these entries.
  struct Arc_sample {
    uint32_t delay_table = no_index, slew_table = no_index;
    float input_slew = 0;
    Pi_load load;
    Edge_time time;
  };
  std::vector<Arc_sample> edit_samples_;
  bool journal_on_ = false, detailed_edits_ = false;
  std::vector<Undo> journal_;
  // Edit sessions: dirty pins by position in the order (a forward and a
  // backward heap), flags per pin. The key of a pin orders the walk of an edit
  // session: the position in the levelized order times 2^24 for an existing
  // pin, between its neighbours for a pin of an added cell (unset_key until
  // connected).
  static constexpr uint64_t unset_key = ~uint64_t{0};
  using Heap_entry = std::pair<uint64_t, uint32_t>; // key, pin
  Roomy<uint64_t> key_;
  std::vector<uint64_t> key_undo_;
  // Journaled: what an edit can do does not depend on the trials before it.
  void set_key(uint32_t pin, uint64_t key) {
    journal_.push_back({Undo_kind::key, 0, 0, pin});
    key_undo_.push_back(key_[pin]);
    key_[pin] = key;
  }
  std::vector<Heap_entry> fwd_heap_, bwd_heap_;
  std::vector<uint32_t> touched_endpoints_;
  std::vector<uint8_t> queued_, endpoint_touched_;
  bool grouped_ = false, replan_edits_ = false;
  std::vector<uint32_t> fwd_group_, bwd_group_; // dirty pins of an open group
                                                // or deferred
  mutable uint64_t edit_work_ = 0;
  Tree_work tree_work_;
  // The exact inputs to the two immutable Liberty tables, local to
  // this engine. Only serial edit walks access this small direct map.
  struct Stage_sample {
    uint32_t delay_table = no_index, slew_table = no_index;
    float slew = -1, load = -1, delay = 0, output = 0;
  };
  mutable std::vector<Stage_sample> stage_samples_;
  bool defer_required_ = false;
  bool stopped_ = false;  // stop_timing()
  void propagate(bool backward, uint64_t through = unset_key);
  struct Virtual_undo {
    Wire_model::Virtual_tree options;
    uint8_t levels, isolated, packed;
    Tree_choice choice;
    uint32_t buffer, cells, branch;
    std::vector<Virtual_stage> stage;
    std::vector<float> direct_behind;
    size_t count;
    double area;
  };
  std::vector<Virtual_undo> virtual_undo_;
  void grow_virtual(size_t nets);
  void save_virtual(uint32_t net);
  void keep_direct(uint32_t net);
  [[nodiscard]] float way_resistance(uint32_t net, uint32_t sink, size_t corner) const;
  [[nodiscard]] float root_wire(uint32_t net, uint32_t sink) const;
  [[nodiscard]] Virtual_stage virtual_stage(double pins_ff, double metal_ff, double loads) const;
  // Of a net with this many readers among the cells of an unplaced net: its metal and the resistance to a reader, over those of that net.
  struct Wire_part {
    size_t readers = 0;
    double metal = 1, way = 1;
  };
  [[nodiscard]] Wire_part wire_part(uint32_t net, size_t readers) const;
  [[nodiscard]] bool picks_widths(uint32_t net) const;
  void replan_tree(uint32_t net);
  void begin_group() {
    begin_edits();
    if (!grouped_) {
      settle_slack();
    }
  }
  void begin_edits();
  void shrink_cells(size_t cells, uint32_t pins);
  void shrink_nets(size_t nets);
  void push_forward(uint32_t pin, bool reuse_arcs = false);
  void push_backward(uint32_t pin);
  void refresh_endpoint(size_t endpoint);
  // Sums and minima of endpoint_slack_ by block. A trial moves a few
  // endpoints, and the design totals that judge it read the others from
  // here. Each block is totalled alone and in endpoint order, so a total
  // does not depend on the edits that came before it.
  static constexpr size_t slack_block = 64;
  std::vector<double> slack_sum_;
  std::vector<double> slack_below_;  // what lies below slack_limit_, the limit of the last tns_below()
  float slack_limit_ = 0;
  std::vector<float> slack_min_;
  std::vector<uint32_t> slack_stale_;  // blocks to total again
  std::vector<uint8_t> slack_is_stale_;
  bool slack_all_stale_ = true;
  void stale_slack(size_t endpoint);
  void total_slack();
  void touch_endpoint(uint32_t pin);
  [[nodiscard]] size_t endpoint_of(uint32_t pin) const;
  template <class T> void store(std::vector<T> &v, size_t i, T value);
  void store_predecessor(size_t i, Predecessor value);
  void store_virtual_delay(size_t i, float value);
  Report report_;
};

} // namespace livehd::timing::fast
