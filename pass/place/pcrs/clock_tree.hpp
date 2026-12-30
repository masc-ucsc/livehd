// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/interned_name.hpp"
#include "pass/liberty/timing_model.hpp"

namespace livehd::pcrs {
// The base of what a tree is refused with. A search that made its own request goes on without that tree.
struct Clock_unbuildable {};
// No driver gives a leaf the step that its pins ask for, or they ask for more than one.
struct Clock_drive_unavailable : std::invalid_argument, Clock_unbuildable {
  explicit Clock_drive_unavailable(const std::string& what, std::vector<uint64_t> asked = {}) : std::invalid_argument(what), pins(std::move(asked)) {}
  std::vector<uint64_t> pins;  // Clock_sink::graph_pin of all pins that ask in all leaves without such a driver
};
struct Clock_infeasible : std::runtime_error, Clock_unbuildable {
  using std::runtime_error::runtime_error;
};
// A discrete gate fork (pins that must share one leaf) that no legal leaf driver reaches at its pins' positions.
struct Clock_fork_infeasible : Clock_infeasible {
  using Clock_infeasible::Clock_infeasible;
};

// One invocation serves one physical clock net. A gating function, a root
// or a polarity change starts a separate net. Coordinates in micrometres.
struct Clock_sink {
  Pin_label name;
  double x_um = 0, y_um = 0, cap_ff = 0;
  bool macro = false;
  double max_slew_ps = 0;
  std::optional<unsigned> drive_steps{};                         // explicit size step for the final leaf containing this sink
  Pin_label coupled_group{};                                     // Pins at a discrete clock-gate fork must share a leaf.
  std::optional<std::pair<double, double>> previous_position{};  // Before relocating a private phase cell, in micrometres.
  Name chunk{};                                                  // Accepted floorplan home.
  double downstream_ps = 0;                                      // Latest effective arrival below a gate, relative to requested arrival.
  double insertion_ps = 0, wanted_ps = 0;                        // Internal clock-pin latency and desired relative effective arrival.
  double leaf_delay_ps = 0;                                      // Requested physical delay ahead of this leaf.
  bool separate_leaf = false;
  uint64_t graph_pin = 0;  // HHDS pin class index in the accepted physical graph.
  // Earliest arrival through the gate and its own sink subtree, when it differs from downstream_ps (the latest).
  // The subtree below a gate has its own spread: the tree above sees the interval, not one number.
  std::optional<double> downstream_min_ps{};
  // Sinks of different classes never share a leaf (synth.place.pcrs.reset_follow_sinks: the reset-pipeline flops). Empty:
  // the ordinary class.
  Name leaf_class{};
  uint64_t leaf_part = 0;  // the same for sinks of different parts: it repeats the leaves of an earlier tree, and divides some
  double weight = 1;       // what its arrival counts in the choice of a trunk: at a gate the clock pins that wait for it
  [[nodiscard]] bool valid_downstream() const {
    return std::isfinite(downstream_ps) && (!downstream_min_ps || (std::isfinite(*downstream_min_ps) && *downstream_min_ps <= downstream_ps));
  }
  [[nodiscard]] double tail_lo_ps() const { return downstream_min_ps.value_or(downstream_ps) + insertion_ps - wanted_ps; }
  [[nodiscard]] double tail_hi_ps() const { return downstream_ps + insertion_ps - wanted_ps; }
  bool operator==(const Clock_sink&) const = default;
};

struct Clock_driver {
  std::string master, input, output;
  double input_ff = 0, max_load_ff = 0, area_um2 = 0;
  double resistance_ohm = 0, max_slew_ps = 0;
  size_t max_fanout = 0;  // zero means the library specifies no limit
  double intrinsic_ps = 0, input_max_slew_ps = 0;
  // Rise and fall NLDM slices at an input slew representative of a fanout-of-four stage.
  // Only arcs of the actual buffer input/output pair enter this model.
  struct Arc {
    liberty::timing::Table delay, slew;  // at the reference input transition, over the output load
    double wire_slew_factor = 0;
  };
  std::vector<Arc> arcs{};
  double reference_slew_ps = 0;
  double slew_gain = 0;               // what a longer input transition adds to its delay, up to three times the reference
  double paired_input_delay_ps = -1;  // nonnegative for a polarity-preserving two-inverter stage
  double side_um = 0;                 // how much farther than the narrowest buffer its middle has to stay from an obstacle, horizontally
};
void characterize_clock_driver(Clock_driver& driver, const liberty::timing::Cell& cell, std::optional<double> input_slew_ps = {});
struct Clock_drive {
  double delay_ps = 0, slew_ps = 0;  // to its output, and the transition at the end of a wire that spreads an edge by `wire_ps`
};
[[nodiscard]] Clock_drive clock_drive(const Clock_driver& driver, double load_ff, double wire_ps);

// Existing port or cell output that drives the root buffer. An unconstrained port
// has zero output resistance, but still charges the distributed wire resistance.
struct Clock_source {
  double x_um = 0, y_um = 0;
  Clock_driver driver;
  std::vector<Clock_sink> direct{};  // Existing phase-sensitive loads retained at the source.
  std::string chunk{};               // Empty for an external clock.
  // The cells that can take the place of the driver. A fast trunk chooses one of them, or the driver, together with its stages: for its
  // area, and for a price in ps at a clock pin of weight 1, because its input is also a load of the net in front of it.
  struct Size {
    Clock_driver driver;
    double price_ps = 0;
  };
  std::vector<Size> sizes{};
};

// A part of the core where the middle of the narrowest clock buffer cannot stand, in micrometres: a macro, with its margins where they
// take no buffers.
struct Clock_obstacle {
  double xl, yl, xh, yh;
  bool operator==(const Clock_obstacle&) const = default;
};
// The nearest place to (x, y) that is in none of them; (x, y) itself when they leave no place around it.
std::pair<double, double> clear_site(std::span<const Clock_obstacle> obstacles, double x, double y);
// Places at the given distances from (x, y), all on one shortest way to (to_x, to_y) and none in an obstacle: of the ways that have them
// the one nearest to the straight line, seen from the end. Every such way has the same length. Nothing when there is none. The places are
// for buffers of the given Clock_driver::side_um.
std::vector<std::pair<double, double>> way_sites(std::span<const Clock_obstacle> obstacles, double x, double y, double to_x, double to_y,
                                                 std::span<const double> distances, double side_um = 0);

struct Clock_limits {
  size_t fanout = 8;
  double wire_ff_um = 0, wire_ohm_um = 0;
  double radius_um = 0;                                        // optional hard limit for leaf groups
  size_t repeater_sites = std::numeric_limits<size_t>::max();  // absolute placement capacity
  unsigned leaf_drive_steps = 0;                               // discrete faster legal drivers per leaf
  bool minimize_source_latency = false;                        // Size a gated domain's shared repeater chain against its insertion delay.
  bool allow_source_fork = false;                              // Compare direct drive of the top branches against one more shared buffer.
  std::optional<double> source_fork_cap_ff{};                  // For a primary port without a driving cell, bound its new load by the original net.
  double dbu_per_um = 1000;
  bool balance = false;
  bool operator==(const Clock_limits&) const = default;
  std::optional<std::array<double, 4>> leaf_rc{}, trunk_rc{};  // Calibrated branches; the existing source keeps platform RC.
  std::optional<std::array<double, 4>> directional_rc{};       // Horizontal R,C and vertical R,C per micron.
  bool split_scheduled_leaves = false;                         // Keep explicit drives feasible on the nominal reference for a balancing trial.
  unsigned source_drive_stages = 0;                            // First one or two stages of the nominal tree to size together.
  // Largest estimated transition a planned stage may deliver to its loads, ps. Zero keeps the library's
  // max_transition as the only bound, which lets every stage run at the limit of the smallest buffer.
  // Declared last: callers and tests initialize the fields above by position.
  double target_slew_ps = 0;
  // Faster legal drivers for each planned trunk stage (the stages above the leaves), as leaf_drive_steps does for
  // leaves. A trunk stage is few cells and its delay is shared by every sink below it. UINT_MAX: until no faster
  // driver exists at its load.
  unsigned trunk_drive_steps = 0;
  // Arrival differences below this between sibling subtrees are left alone when balancing: padding a gap the
  // clock period tolerates costs buffers for no timing gain. Zero pads to the resolution of the smallest stage.
  double skew_bound_ps = 0;
  // Put a buffer beside a weak existing source when the source then reaches the root sooner (it drives one input, the
  // buffer drives the wire), and, with trunk_drive_steps, choose a repeater chain of a given depth by its delay.
  bool source_buffer = false;
  // Most delay that balancing adds to one arm, ps. Negative: pad each early arm up to the latest one.
  double pad_limit_ps = -1;
  // A source (port or driving cell) farther than this from its single root (Manhattan, um) drives a new root buffer
  // beside it instead, and repeaters carry the trunk from there to the old root. 0: off (the source drives the wire).
  double source_root_um = 0;
  // Most children of a stage above the leaves (0: fanout, the leaf limit). A trunk stage of 23 leaves spread over the die is
  // one long net.
  size_t trunk_fanout = 0;
  [[nodiscard]] size_t stage_fanout(bool leaf) const { return leaf || trunk_fanout == 0 ? fanout : std::min(fanout, trunk_fanout); }
  // Discrete gate forks (Clock_sink::coupled_group) that no legal leaf reaches at their placed pins: each is cut by
  // position like flops, each piece on its own leaf, instead of failing the plan with Clock_fork_infeasible, and
  // Clock_tree::cut_forks lists it. Any other fork without a common leaf, such as one a clock trial creates, is refused.
  std::set<Pin_label> cut_forks{};
  // Without balancing, let the trunk grow from the source outward (clock_ways.hpp) instead of joining neighbours in their middle: every
  // leaf then gets the clock about as early as its distance from the source allows, and neighbours get it at about the same time.
  bool outward = false;
  // The delay that all leaves ask for goes ahead of the trunk, once, and each leaf gets the rest. False: every leaf has its own chain.
  bool common_delay_at_root = false;
  // A stage planned inside one of these stands beside it, and its wires are measured from there. Left where it is, the
  // legalizer would put each stage of a chain at either side, and the clock would cross the macro at every stage.
  std::vector<Clock_obstacle> obstacles{};
  std::vector<Clock_obstacle> outside{};  // around the core, for the delay stages; `obstacles` has them too when a macro is in the way
  double delay_pitch_um = 0;              // from one delay stage of a leaf to the next; 0: all at the leaf
  // With `outward`: choose the stages of the trunk together, for the least sum of the arrivals (clock_trunk.hpp). False: a stage stands
  // only where the limits of a driver or the reach of a wire ask for one.
  bool fast_trunk = false;
  // With `fast_trunk`: a source drives the pins of its only leaf itself where that costs less than a buffer in front of them.
  bool bare_leaf = false;
  // How much sooner the clock has to arrive with a buffer beside the source, ps, for `source_buffer` and `source_root_um` to add it.
  double least_gain_ps = 0;
};

// Shortest positive delay of a legal clock buffer driving one copy of its own input at zero wire length.
// The stage fit uses the slower edge at the planner's reference slew. Returns zero if no such stage fits.
double clock_stage_delay_ps(const std::vector<Clock_driver>& drivers, const Clock_limits& limits);

struct Clock_branch {
  size_t driver;  // index in the supplied library
  double x_um, y_um, load_ff, radius_um;
  // Children index either the input sinks, or earlier entries in branches.
  bool leaf;
  std::vector<size_t> children;
  double delay_ps = 0, far_slew_ps = 0, wire_um = 0;
  unsigned drive_steps = 0;
  double cell_delay_ps = 0;
  double input_arrival_ps = 0;  // Estimated from the physical source pin.

  [[nodiscard]] double member_distance_um(const Clock_sink& sink) const { return std::abs(sink.x_um - x_um) + std::abs(sink.y_um - y_um); }
};

struct Clock_tree {
  // Each root is driven by the existing source. Every sink appears once.
  std::vector<Clock_branch> branches;
  std::vector<size_t> roots;
  std::vector<std::pair<std::string, size_t>> chunk_entries;
  size_t border_moves = 0, wire_repeaters = 0;
  double source_wire_um = 0, source_load_ff = 0, source_far_slew_ps = 0;
  std::optional<size_t> source_size{};  // which of Clock_source::sizes took the place of the driver
  size_t source_repeaters = 0;
  bool source_pair_available = false;
  bool used_previous_leaf_regions = false;
  struct Leaf_metrics {
    double min_delay_ps = 0, max_delay_ps = 0, wire_um = 0;
    double delay_stddev_ps = 0, star_wire_um = 0, max_member_distance_um = 0;
    size_t members = 0;
    std::map<size_t, size_t> size_histogram{};
    std::map<std::string, size_t> driver_histogram{};
  };
  Leaf_metrics initial_leaves, refined_leaves;
  // From the existing source output pin, using the fitted Liberty stage and the
  // driver-rooted Steiner RC of each net. Indices in arrival_ps match the input sinks.
  std::vector<double> arrival_ps;
  std::vector<double> retained_arrival_ps;
  double source_cell_delay_ps = 0;
  double max_leaf_skew_ps = 0, target_skew_ps = 0;
  size_t balance_buffers = 0;
  size_t schedule_buffers = 0;
  // The root buffer planted beside the source by Clock_limits::source_root_um (index in branches).
  std::optional<size_t> source_root{};
  bool outward = false;  // the trunk grew from the source (Clock_limits::outward)
  // Discrete gate forks cut by position under Clock_limits::cut_forks: "fork (pins, span)", in plan order.
  std::vector<std::string> cut_forks{};
  // The sinks, when the source drives their only leaf without a buffer (Clock_limits::bare_leaf). Nothing else is in the tree then. A leaf
  // that has to wait keeps its buffer.
  std::vector<size_t> source_pins{};
};

// A session belongs to one immutable technology/driver library. Source changes
// are retimed on every call. Geometry, limits and discrete-gate membership are
// checked before reusing a partition or an electrical fit.
struct Clock_plan_cache {
  struct State;
  std::shared_ptr<State> state;
  std::shared_ptr<State> first;  // what the first plan of the session made
  size_t grouping_hits = 0, reused_stages = 0, fitted_stages = 0;
  // Two sessions planned at the same time, this one with nothing to start from. It now holds and counts what a single session would that
  // made the plans of `before` first and then its own.
  void follow(Clock_plan_cache&& before);
};
Clock_tree plan_clock_tree(const std::vector<Clock_sink>& sinks, const std::vector<Clock_driver>& drivers, const Clock_limits& limits,
                           const std::optional<Clock_source>& source = {}, Clock_plan_cache* cache = nullptr);
// Placement anchors need the fitted leaf groups before any trunk or source is installed.
std::vector<Clock_branch> plan_clock_leaves(const std::vector<Clock_sink>& sinks, const std::vector<Clock_driver>& drivers, const Clock_limits& limits);
// One characterized integrated gate, already restricted to its own private
// sinks. An empty result keeps the incumbent buffer plan. Branch children
// index the original sink array, including after partitioning by arrival.
std::vector<Clock_branch> plan_gated_leaves(const std::vector<Clock_sink>& sinks, const Clock_driver& gate, Clock_limits limits, size_t source_fanout);
}  // namespace livehd::pcrs
