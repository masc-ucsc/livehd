// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include "clock_clone.hpp"
#include "clock_hold.hpp"
#include "clock_trial_timer.hpp"
#include "pass/place/pcrs/clock_gate.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
struct Clock_schedule {
  std::map<uint64_t, unsigned> drive_steps;
  std::map<uint64_t, double> delay_ps;
  std::set<uint64_t> separate;
  bool balance = false;
  // Keep the balanced tree when no timing check can score it (a gate without a gating check, a register behind a
  // clock inverter). The planner already leaves gaps the period tolerates alone and pads only the early band.
  bool balance_unverified = false;
  // The bounds a timed balanced tree must meet besides no setup regression (synth.clock.tree.balance_bounds):
  // 0 every bound (arrival offset within the period fraction, hold margin, hold TNS), 1 no arrival offset bound,
  // 2 setup alone (hold is left to the hold repair).
  uint8_t balance_bounds = 0;
  unsigned port_source_stages = 0;
  // Unless timing accepts the balanced tree, pad the leaves that share the slack of slow paths with their neighbours.
  bool windows = false;
  bool signed_arrivals = false;
  std::map<std::string, std::string> gate_sizes;  // same-site source gate masters by instance
  // How much worse than the worst hold path of the tree without them these pads may make a hold path, as a share of the shortest period.
  double window_hold_loss = 0;
  // Above zero: twice that share, and so on, as long as a tree costs less by it. Its cost is (the area of the cells + this much for each ps
  // that an endpoint fails hold by, for the buffers that repair it) x the square of the period that it reaches.
  double hold_area_per_ps = 0, cell_area_um2 = 0;
  // Then divide the leaves that hold pins with opposite wishes, and share the slack again: pins with the same part keep a leaf.
  bool split_windows = false;
  // With either of the two a second search lets a leaf wait longer than the arrivals differ.
  std::map<uint64_t, uint64_t> leaf_part;
  // A trunk that is chosen for the arrivals at all pins (pcrs::Clock_limits::fast_trunk) saves its buffers where it has few pins. In it the pins
  // that launch a path which limits the period count as much as a whole leaf, where that pays: these.
  bool weigh_launches = false;
  std::set<uint64_t> early;
  // synth.place.pcrs.reset_follow_sinks: reset-pipeline flops take their own leaves (Clock_sink::leaf_class).
  bool split_reset = false;
  auto operator<=>(const Clock_schedule&) const = default;
};
struct Clock_trial_layout {
  physical::Floorplan floorplan;
  std::map<Pin_label, Schedule_leaf> sinks;
  std::map<uint64_t, uint64_t> leaf_above;    // for windows: a leaf behind a clock gate -> the leaf that drives the gate's clock pin
  std::map<uint64_t, uint64_t> gate_above;    // the same leaf -> that clock pin
  bool split_windows = false;                 // measure what every pin captures and launches
  bool active_edges = false;                  // a leaf arrives when the edges that clock its registers do, not at the mean of both edges
  std::map<Pin_label, Pin_label> carried_by;  // for windows: a clock pin on its gate, without a buffer -> the gate's clock pin
  // Resolved Tcl commands when the SDC queries internal design objects.
  std::vector<std::string> internal_sdc;
  bool sdc_supported = true;
  std::map<std::string, Wire_rc> branch_rc{};
  bool port_source_pair = false;
  // Score the design without the endpoints an inverted clock branch reaches, instead of refusing it (half_cycle_endpoints).
  bool score_half_cycle = false;
  std::optional<double> falling_to_rising_ps{};  // one primary clock with a known waveform
};
struct Clock_score {
  double setup = std::numeric_limits<double>::infinity(), hold = std::numeric_limits<double>::infinity();
  double setup_tns = 0, hold_tns = 0;
};
struct Clock_source_drive_trial {
  unsigned stages;
  std::string decision;
  std::optional<Clock_score> score;
  std::optional<Clock_bound_violation> bound;
};
struct Clock_pulses {
  size_t checks = 0, unspecified = 0;
  std::string missing, limiting, corner;
  bool high = false;
  double width_ps = 0, minimum_ps = 0, slack_ps = std::numeric_limits<double>::infinity();
  std::string_view failure() const {
    if (!missing.empty() || !checks) {
      return "missing_pulse_check";
    }
    return slack_ps < 0 || width_ps <= 0 ? "pulse_width" : "";
  }
};
struct Clock_gate_trial {
  std::optional<Clock_pulses> pulses;
  std::optional<Clock_bound_violation> bound;
  std::vector<std::string> controls;
  std::vector<std::string> clock_sinks;
  double saved_area_um2 = 0, saved_switched_ff = 0, gating_slack_ps = 0, cost_gain = 0;
  std::optional<Clock_score> score;
  std::string decision;
};
struct Clock_merge_trial : Clock_gate_trial {
  pcrs::Gate_merge gate;
};
struct Gate_leaf_trial : Clock_gate_trial {
  size_t distribution;
  std::string instance;
  bool raised = false;
  bool planned = false;
  std::vector<std::pair<size_t, std::string>> siblings;  // same parent, one balanced trial and one cost
};
// A private group taken from an existing gate before its parent is fitted.
// The two locations are compared against the same selected topology.
struct Gate_partition_trial : Clock_gate_trial {
  size_t donor = 0, parent = 0;
  std::string gate, clk, enable, test;
  size_t groups = 0;
  // A previous accepted copy changes the donor's load indices. Keep the
  // sorted physical graph pin IDs until all groups have been evaluated.
  std::vector<uint64_t> member_pins;
  bool contains(uint64_t pin) const { return std::ranges::binary_search(member_pins, pin); }
  std::vector<std::pair<std::string, size_t>> inputs;
  physical::Component cell;
  double control_ff = 0;
  bool toward_enable = false, direct_residual = false;
};
struct Clock_clone_trial {
  std::string gate, leaf, decision;
  std::optional<physical::Connection> upstream_tap;
  unsigned loads = 0;
  double area_delta_um2 = 0;
  std::optional<physical::Component> cell;
  std::optional<Clock_bound_violation> bound;
  std::optional<Clock_score> score;
};
struct Clock_gate_search {
  std::map<Pin_label, double> credits;
  std::map<uint64_t, uint64_t> credit_part;  // Clock_schedule::leaf_part for them: pins with the same credit share leaves, apart from the others
  bool check_pulses = false;                 // an edit may not take the check of a clock pulse away or make one fall below its limit
  bool every_pulse = false;                  // and each pulse needs a check, and has to meet it, whatever the tree is like before the edit
  std::function<void(Clock_schedule&, const std::map<Pin_label, double>&)> size_sources;
  std::function<std::vector<Clock_clone_leaf>(const Endpoint_hold&, const Endpoint_hold&)> clone_candidates;
  std::function<bool(const physical::Floorplan&, const Clock_clone&)> external_clock_legal;
  unsigned clone_budget = 0;
  pcrs::Clock_limits clone_limits;
  Output_fanout_limits input_limits;
  std::vector<Clock_clone_trial> clone_trials;
  std::vector<Clock_clone> copies;
  std::optional<Clock_score> before_clones;
  std::vector<Gate_partition_trial> partitions;
  std::function<bool(Gate_partition_trial&)> locate;
  std::function<void(const Gate_partition_trial&)> partition;
  std::function<void()> undo_partition;
  std::vector<Gate_leaf_trial> leaves;
  std::function<std::vector<Gate_leaf_trial>()> leaf_candidates;
  std::function<void(size_t, bool)> direct_leaf;
  std::optional<Clock_score> baseline, before_leaves;
  std::vector<Clock_merge_trial> trials;
  std::vector<pcrs::Gate_merge> candidates, active;
  size_t budget = 0;
  std::function<bool(Clock_merge_trial&)> prepare;
  std::function<void(const pcrs::Gate_merge&)> apply;
  std::function<void()> undo;
  std::function<double()> clock_area, switched_cap;
  bool measured_activity = false;
};
struct Clock_schedule_trial {
  unsigned round;
  std::string launch_pin, endpoint_pin;
  bool targets_hold;
  Clock_schedule changes;
  std::optional<Clock_score> score;
  std::string decision, compensated_endpoint;
  bool joint = false;
  std::optional<Clock_bound_violation> bound;
};
// synth.place.pcrs.reset_follow_sinks: one reset-pipeline flop's clock pin (`member` is its graph pin, as in
// Clock_schedule::delay_ps) and the clock pins of the flops its Q reaches.
struct Reset_follow_pin {
  uint64_t member = 0;
  Pin_label clock;
  std::vector<Pin_label> sinks;
};
using Reset_follow = std::vector<Reset_follow_pin>;
struct Clock_trial_counts {
  unsigned timed = 0, incremental_trials = 0, full_evaluations = 0;  // trees, those that kept the wires of the nets they did not change, and the others
  size_t rcx_fallbacks = 0;                                          // the nets of all these trees that have no wire from the extraction
  void add(const Clock_trial_counts& other) {
    timed += other.timed;
    incremental_trials += other.incremental_trials;
    full_evaluations += other.full_evaluations;
    rcx_fallbacks += other.rcx_fallbacks;
  }
};
struct Clock_schedule_result : Clock_trial_counts {
  Clock_schedule schedule;
  std::optional<Clock_score> baseline, selected;
  unsigned offset_rejections = 0, hold_rejections = 0;
  std::optional<Clock_bound_violation> worst_offset, worst_hold;
  std::vector<Hold_delay> delays;
  double added_area_um2 = 0;
  unsigned delay_trials = 0, delay_batch_trials = 0, delay_batches = 0;
  std::string delay_stop, skew_stop, balance_decision;
  std::vector<Clock_source_drive_trial> source_drive_trials;
  std::vector<std::string> unsupported_checks;
  size_t half_cycle_endpoints = 0;  // endpoints left out of every score
  size_t timed_inverted_captures = 0;
  struct Request {
    double requested_ps, earlier_ps, later_ps;
    std::optional<double> built_ps;
  };
  std::map<Pin_label, Request> requests;
  struct Output_check {
    Pin_label port, launch;
    double slack_ps, insertion_ps;
  };
  std::vector<Output_check> failing_outputs;
  std::string schedule_decision;               // the signed schedule (Clock_schedule::signed_arrivals)
  std::optional<Clock_score> scheduled_score;  // the tree after it
  std::string window_decision;  // arrival windows (Clock_schedule::windows)
  std::optional<Clock_score> window_score;
  size_t window_leaves = 0, window_edges = 0, window_rounds = 0;  // padded leaves, the leaf pairs they were solved for, timed trees
  double window_max_ps = 0;
  size_t window_splits = 0;      // leaves divided for them (Clock_schedule::split_windows)
  double window_hold_share = 0;  // the share of the period that they could take from hold
  std::optional<Clock_score> unbalanced_score, balanced_score;
  std::string reset_follow_decision;  // empty: not requested (Reset_follow)
  std::optional<Clock_score> reset_follow_score;
  size_t reset_follow_pins = 0, reset_follow_delayed = 0;
  double reset_follow_max_ps = 0;
  std::optional<Clock_bound_violation> balance_bound;
  std::optional<Clock_score> after_delays;
  double selected_max_shift_ps = 0;
  std::vector<Clock_schedule_trial> trials;
  unsigned infeasible = 0, accepted = 0;
};
// Plans and places the tree of a schedule. `plans` has the planning session of each domain.
using Clock_tree_builder = std::function<Clock_trial_layout(const Clock_schedule&, std::vector<pcrs::Clock_plan_cache>& plans)>;
// With more than one thread two searches can run at the same time. The result does not depend on `threads`.
Clock_schedule_result choose_clock_schedule(const Clock_schedule&, unsigned rounds, double period_fraction, double hold_margin_ps,
                                            const Hold_repair_options& hold_repair, const physical::Technology&, const Net_wire_rc&,
                                            std::unique_ptr<timing::fast::Physical_ranker>, const Clock_tree_builder& build,
                                            std::vector<pcrs::Clock_plan_cache>& plans, const std::function<void(Clock_trial_layout&)>& resolve_sdc,
                                            Clock_gate_search* gates, bool incremental, const Reset_follow* reset_follow, const Clock_rc_estimator& estimate,
                                            int threads);
}  // namespace livehd::placement
