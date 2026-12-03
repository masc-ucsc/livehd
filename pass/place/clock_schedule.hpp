// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include "clock_clone.hpp"
#include "clock_hold.hpp"
#include "pass/place/pcrs/clock_gate.hpp"
#include "technology_rc.hpp"

namespace livehd::timing::fast {
class Physical_ranker;
}
namespace livehd::placement {
struct Clock_schedule {
  std::map<uint64_t, unsigned> drive_steps;
  std::map<uint64_t, double>   delay_ps;
  std::set<uint64_t>           separate;
  bool                         balance                                  = false;
  // Keep the balanced tree when no timing check can score it (a gate without a gating check, a register behind a
  // clock inverter). The planner already leaves gaps the period tolerates alone and pads only the early band.
  bool                         balance_unverified                       = false;
  // The bounds a timed balanced tree must meet besides no setup regression (synth.place.pcrs.balance_bounds):
  // 0 every bound (arrival offset within the period fraction, hold margin, hold TNS), 1 no arrival offset bound,
  // 2 setup alone (hold is left to the hold repair).
  uint8_t                      balance_bounds                           = 0;
  unsigned                     port_source_stages                       = 0;
  // When timing rejects the balanced tree, pad leaves only as far as their paths' setup and hold windows need.
  bool                         windows                                  = false;
  // synth.place.pcrs.reset_follow_sinks: reset-pipeline flops take their own leaves (Clock_sink::leaf_class).
  bool                         split_reset                              = false;
  auto                         operator<=>(const Clock_schedule&) const = default;
};
struct Clock_trial_layout {
  physical::Floorplan                floorplan;
  std::map<Pin_label, Schedule_leaf> sinks;
  // Resolved Tcl commands when the SDC queries internal design objects.
  std::vector<std::string>           internal_sdc;
  bool                               sdc_supported = true;
  std::map<std::string, Wire_rc>     branch_rc{};
  bool                               port_source_pair = false;
  // Score the design without the endpoints an inverted clock branch reaches, instead of refusing it (half_cycle_endpoints).
  bool                               score_half_cycle = false;
  std::optional<double>              falling_to_rising_ps{};  // one primary clock with a known waveform
};
struct Clock_score {
  double setup = std::numeric_limits<double>::infinity(), hold = std::numeric_limits<double>::infinity();
  double setup_tns = 0, hold_tns = 0;
};
struct Clock_source_drive_trial {
  unsigned                             stages;
  std::string                          decision;
  std::optional<Clock_score>           score;
  std::optional<Clock_bound_violation> bound;
};
struct Clock_gate_trial {
  std::vector<std::string>   controls;
  std::vector<std::string>   clock_sinks;
  double                     saved_area_um2 = 0, saved_switched_ff = 0, gating_slack_ps = 0, cost_gain = 0;
  std::optional<Clock_score> score;
  std::string                decision;
};
struct Clock_merge_trial : Clock_gate_trial {
  pcrs::Gate_merge gate;
};
struct Gate_leaf_trial : Clock_gate_trial {
  size_t      distribution;
  std::string instance;
  bool        raised = false;
};
struct Clock_clone_trial {
  std::string                          gate, leaf, decision;
  std::optional<physical::Connection>  upstream_tap;
  unsigned                             loads          = 0;
  double                               area_delta_um2 = 0;
  std::optional<physical::Component>   cell;
  std::optional<Clock_bound_violation> bound;
  std::optional<Clock_score>           score;
};
struct Clock_gate_search {
  std::function<std::vector<Clock_clone_leaf>(const Endpoint_hold&, const Endpoint_hold&)> clone_candidates;
  std::function<bool(const physical::Floorplan&, const Clock_clone&)>                      external_clock_legal;
  unsigned                                                                                 clone_budget = 0;
  pcrs::Clock_limits                                                                       clone_limits;
  Output_fanout_limits                                                                     input_limits;
  std::vector<Clock_clone_trial>                                                           clone_trials;
  std::vector<Clock_clone>                                                                 copies;
  std::optional<Clock_score>                                                               before_clones;
  std::vector<Gate_leaf_trial>                                                             leaves;
  std::function<std::vector<Gate_leaf_trial>()>                                            leaf_candidates;
  std::function<void(size_t, bool)>                                                        direct_leaf;
  std::optional<Clock_score>                                                               baseline, before_leaves;
  std::vector<Clock_merge_trial>                                                           trials;
  std::vector<pcrs::Gate_merge>                                                            candidates, active;
  size_t                                                                                   budget = 0;
  std::function<bool(Clock_merge_trial&)>                                                  prepare;
  std::function<void(const pcrs::Gate_merge&)>                                             apply;
  std::function<void()>                                                                    undo;
  std::function<double()>                                                                  clock_area, switched_cap;
  bool                                                                                     measured_activity = false;
};
struct Clock_schedule_trial {
  unsigned                             round;
  std::string                          launch_pin, endpoint_pin;
  bool                                 targets_hold;
  Clock_schedule                       changes;
  std::optional<Clock_score>           score;
  std::string                          decision, compensated_endpoint;
  bool                                 joint = false;
  std::optional<Clock_bound_violation> bound;
};
// synth.place.pcrs.reset_follow_sinks: one reset-pipeline flop's clock pin (`member` is its graph pin, as in
// Clock_schedule::delay_ps) and the clock pins of the flops its Q reaches.
struct Reset_follow_pin {
  uint64_t               member = 0;
  Pin_label              clock;
  std::vector<Pin_label> sinks;
};
using Reset_follow = std::vector<Reset_follow_pin>;
struct Clock_schedule_result {
  Clock_schedule                       schedule;
  std::optional<Clock_score>           baseline, selected;
  unsigned                             offset_rejections = 0, hold_rejections = 0;
  std::optional<Clock_bound_violation>  worst_offset, worst_hold;
  std::vector<Hold_delay>               delays;
  double                                added_area_um2 = 0;
  unsigned                              delay_trials = 0, delay_batch_trials = 0, delay_batches = 0;
  std::string                           delay_stop, skew_stop, balance_decision;
  std::vector<Clock_source_drive_trial> source_drive_trials;
  std::vector<std::string>              unsupported_checks;
  size_t                                half_cycle_endpoints = 0;  // endpoints left out of every score
  size_t                                timed_inverted_captures = 0;
  std::string                           window_decision;            // arrival windows (Clock_schedule::windows)
  std::optional<Clock_score>            window_score;
  size_t                                window_leaves = 0, window_requested = 0, window_edges = 0;
  double                                window_max_ps = 0;
  std::optional<Clock_score>            unbalanced_score, balanced_score;
  std::string                           reset_follow_decision;  // empty: not requested (Reset_follow)
  std::optional<Clock_score>            reset_follow_score;
  size_t                                reset_follow_pins = 0, reset_follow_delayed = 0;
  double                                reset_follow_max_ps = 0;
  std::optional<Clock_bound_violation> balance_bound;
  std::optional<Clock_score>           after_delays;
  double                               selected_max_shift_ps = 0;
  std::vector<Clock_schedule_trial>    trials;
  unsigned                             timed = 0, infeasible = 0, accepted = 0;
  unsigned                             journal_trials = 0, full_evaluations = 0;
};
Clock_schedule_result choose_clock_schedule(const Clock_schedule&, unsigned rounds, double period_fraction, double hold_margin_ps,
                                            const Hold_repair_options& hold_repair, const physical::Technology&, const Net_wire_rc&,
                                            std::unique_ptr<timing::fast::Physical_ranker>,
                                            const std::function<Clock_trial_layout(const Clock_schedule&)>& build,
                                            const std::function<void(Clock_trial_layout&)>&                 resolve_sdc,
                                            Clock_gate_search* gates = nullptr, bool incremental = true,
                                            const Reset_follow* reset_follow = nullptr);
}  // namespace livehd::placement
