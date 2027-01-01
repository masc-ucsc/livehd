// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <functional>
#include <optional>

#include "pass/synth/cone_map.hpp"
#include "place.hpp"

namespace livehd::timing::fast {
class Physical_ranker;
}
namespace livehd::placement {
// Shared admission for optional optimization trials. Check before cloning,
// legalization or STA; baseline and final validation remain mandatory. Callers
// may reserve final evaluations against their invocation-wide timing count.
using Trial_admission = std::function<bool()>;
// Make a physical copy without synthesis-only identity buffers before a fresh
// solve. Preserve port bindings, fixed cells and every clock/reset cone,
// including cones crossing hierarchy boundaries. Logical definitions and their
// resynthesis identities/history remain unchanged.
// Never apply to an already placed/ECO graph: its physical trees are intentional. So are those of a design with
// attrs::timed_buffers, which keeps them (Options::keep_timed_buffers).
struct Buffer_cleanup {
  std::shared_ptr<hhds::Graph> graph;
  unsigned removed = 0, boundary = 0, protected_cells = 0, unsupported = 0, inverter_pairs = 0;
  unsigned kept = 0;         // buffers that stay because synthesis chose them by timing
  unsigned clock_gates = 0;  // cascaded clock-gating ANDs merged (Options::flatten_clock_gates)
  // With options.virtual_buffers: every bypassed tree as one virtual node, by root driver label (see Options).
  std::map<std::string, Options::Virtual_buffer> virtual_trees;
};
Buffer_cleanup remove_synthesis_buffers(hhds::Graph& source, hhds::GraphLibrary& library, const Options& options);
Timing_feedback timing_feedback(std::string_view json);
// A weight per timed non-clock net from its slack relative to the clock period of its own domain (x = slack /
// period): 1 for x >= margin, rising to the midpoint between 1 and max_weight at zero slack and to max_weight on
// the worst failing net (`exponent` shapes the rise). margin 0, or timing that reports no clock period: the
// legacy slack-RANK weights (worst max_weight, median 1, best min_weight).
std::map<std::string, double> timing_weights(const physical::Parasitics& nets, const Timing_feedback& timing, double min_weight = .5, double max_weight = 2,
                                             double margin = default_timing_margin, double exponent = 1);
// The pull between a driver and its reader in global placement follows the time that the slowest path through the reader takes, as a
// share of the slowest path of that clock (or of the period of a clock that is met): 0 for a path a fifth shorter, 1 for the slowest one,
// shaped by `exponent`. At most a fifth of the readers are pulled, else there is nothing left that could make room for them: where more
// than a fifth share the slowest path, only they are.
struct Timed_reader {
  double slack, period;  // of its clock, positive
};
std::vector<double> critical_pulls(const std::vector<Timed_reader>& readers, double exponent);
// The readers that are pulled and how hard, by pin label; none on the nets of `controls`.
std::map<std::string, double> critical_readers(const physical::Parasitics& nets, const Timing_feedback& timing, double exponent = 1,
                                               const Prects_networks* controls = nullptr);
// Those of a placement, with the exponent and the control nets of its options.
std::map<std::string, double> critical_readers(const Result& state, const Options& options, const Timing_feedback& timing);
// The delay of a wire of length z between well sized cells grows in proportion to reach + z, up to `limit`, from where a repeater pays (um).
struct Wire_delay_growth {
  double reach = 0, limit = 0;  // 0: the technology does not tell
};
Wire_delay_growth wire_delay_growth(const Options& options);
// The weights above for every timed non-clock net; nets without timing return to the baseline weight 1, and the
// weights are smoothed against the previous ones.
void refresh_timing_weights(Result& state, const Options& options, const Timing_feedback& timing);
// Reuse the unmodified Liberty/control-port roles parsed for this placement
// invocation. Graph-specific control seeds still come from state.prects.
void refresh_timing_weights(Result& state, const Options& options, const Timing_feedback& timing, const Prects_library& library_roles);
Prects_networks timing_weight_controls(const Result& state, const Options& options, const Timing_feedback& timing, const Prects_library& library_roles);
std::map<std::string, double> smoothed_timing_weights(const physical::Parasitics& nets, const Options& options, const Timing_feedback& timing,
                                                      const std::map<std::string, double>& previous, const Prects_networks* controls);
// smoothed_timing_weights of weights, in place: kept entries are updated rather than rebuilt.
void smooth_timing_weights(std::map<std::string, double>& weights, const physical::Parasitics& nets, const Options& options, const Timing_feedback& timing,
                           const Prects_networks* controls);
// All edges of one newly inserted tree share half the source's excess pull.
void inherit_buffer_weights(std::map<std::string, double>& weights, const std::string& driver, const std::vector<std::string>& outputs);
struct Repair_result {
  // Own independent accepted graphs; libraries outlive the placed graph.
  std::vector<std::unique_ptr<hhds::GraphLibrary>> libraries;
  Result placed;
  std::string report;
  std::optional<Timing_feedback> timing;
  std::vector<std::string> realized_roots;  // roots of successfully materialized trees
  unsigned moved_cells = 0;  // refine_regions: cells whose pose changed
  // timing_place: a round ran out of its GP continuation budget before the solve converged, so nothing was accepted. A
  // later round from nearly the same placement and weights runs the same budget and ends the same way.
  bool gp_unconverged = false;
  // finalize_placement: the wires are still those of the placement it got, and so is the timing.
  bool same_wires = false;
  // resynthesize_colors: the occurrences it tried and the ones whose new body it kept.
  std::vector<std::string> colors_tried, colors;
};
// Expand every recorded virtual buffer tree (options.virtual_buffer_trees) whose root net still has more loads than
// options.virtual_buffer_fanout into a position-aware, fanout- and capacitance-bounded tree at the current
// placement, legalize the new cells and re-time. Mandatory, not a trial: the mapper asked for this buffering, so a
// timer that misjudges a wide net (no slew limit seen) cannot leave it unbuffered. Later repair may resize or
// rebuild these trees on timing like any other.
void refresh_changed_parasitics(Result& placed, const physical::Floorplan& before, const Options& options);
// Pack appended multi-row cells near their post-GR seeds. Existing anchors keep their sites.
Multirow_report anchor_late_multirow_cells(const physical::Technology&, Result&, const Options&, size_t first_new, bool clock = false);
// The other masters that these cells can have there. The technology and the options have to outlive the result.
Multirow_exchange late_multirow_exchange(const physical::Technology&, const physical::Floorplan&, const Options&);
void sync_signal_terminal_nets(physical::Floorplan& frame);
Legroute_options::Buffer_drive global_buffer_drive(const Options& options, hhds::Graph& graph, const physical::Floorplan* frame = nullptr);
void add_fork_drives(const Options& options, Legroute_options::Buffer_drive& drive);
struct Physical_size;
// One optional, seeded placement update after logic edits and before clock siting.
struct Spread_result {
  size_t tight = 0, proposed = 0, kept = 0;
  double before = 0, peak_tracks = 0;
  size_t busy_tiles = 0;
  double trial_peak_tracks = 0;
  size_t trial_busy_tiles = 0, new_busy_tiles = 0, worse_busy_tiles = 0;
  Spread_routes routes;
  std::optional<Spread_routes> trial_routes;
  std::string allocation = "[]";
  std::optional<double> after;
  std::string reason;
  void record_trial_tracks(double original, double trial, double headroom);
  std::string json() const;
};
Spread_result spread_before_clock(Result&, const Options&, Timing_feedback&, const Evaluate&);
// A trial frame shares its graph with the incumbent. Defer writing the
// graph until the revised trees and their local capacity repairs win together.
struct Staged_poses {
  std::vector<std::pair<hhds::Node_class, Ann_place>> poses;
  void publish();
};
// Recheck the buffer budget on the clocked frame. Only movable logic may relieve a local site or pin shortage.
gcell::Hints clock_sited_buffer_plan(Result& placed, const Options& options, const Timing_feedback& clock_timing, const Evaluate& evaluate,
                                     Legroute_plan_report& report, Staged_poses* pending = nullptr);
// Recheck local pin and site capacity after the planned buffers have become real cells. A frame that only fits with the macro margins
// open opens them for the steps that follow (gcell::Hints::open_margins of its plan).
Legroute_plan_report realized_frame_plan(Result& placed, const Options& options, size_t& moves, const Timing_feedback* timing = nullptr);
Physical_size global_buffer_plan_size(const gcell::Buffer_assignments& plans, const physical::Technology& tech);
// What the realizations of one frame with several plans have in common.
struct Tree_choices {
  std::shared_ptr<const Timing_feedback> frame;  // before any tree has its cells
  std::shared_ptr<const gcell::Hints> plan;      // the one that these trees were sized for
  struct Tree {
    std::vector<double> margins;            // setup slacks of its driver and its loads
    std::map<size_t, std::string> masters;  // by repeater; one past the last: its driver
    std::set<size_t> retired;               // the repeaters whose loads went to the stage before them
  };
  std::map<std::string, Tree> trees;  // by driver
};
struct Virtual_expansion {
  unsigned roots = 0, expanded = 0, fixed = 0, buffers = 0, skipped = 0, failed = 0, wide = 0,
           unrecorded = 0;                       // fixed: the timer-independent tree
  unsigned resized = 0, bypassed = 0;            // local sizing at global-route realization
  unsigned stage_trials = 0, stage_kept = 0, deferred_setup = 0, leaf_candidates = 0;
  unsigned trees_kept = 0;  // that needed no trial: `choices` had them
  std::string size_verdict;
  std::shared_ptr<const Tree_choices> choices;  // in: of an earlier plan for the same frame; out: of this one
  unsigned paired_buffers = 0;  // two output nets sharing one physical master
  unsigned placed_buffers = 0, moved_cells = 0;  // legalized new buffers; existing cells legalization moved
  double buffer_mean_um = 0, buffer_max_um = 0;  // new buffer: planned position to legal site
  double moved_mean_um = 0, moved_max_um = 0;    // existing cells that moved, by how much
  int64_t added_cells = 0;                       // what the trees built after GP add to the netlist (Growth_budget::baseline)
  double added_um2 = 0;
};
// A deferred batch must pack every requested branch. Its single-output placeholders
// cannot be committed, so pass back the reason for restoring the ordinary plan.
unsigned pack_virtual_forks(Repair_result& result, const Options& options, const Evaluate& evaluate, const std::set<std::string>& branches,
                            const std::set<std::string>& protected_names, unsigned* merged_new = nullptr, std::string* deferred_refusal = nullptr);
// A planned tree that cannot be built where it stands.
struct Unrealizable_tree : std::runtime_error {
  Unrealizable_tree(std::string of, std::string_view why)
      : std::runtime_error(std::format("cannot realize global buffer plan for {}: {}", of, why)), driver(std::move(of)) {}
  std::string driver;
};
Repair_result expand_virtual_buffers(Result initial, const Options& options, const Evaluate& evaluate, Virtual_expansion* stats = nullptr);
// Re-read connectivity and pin geometry from each measured frame. Distances are Manhattan pin-to-pin distances.
size_t write_def_fanout(const physical::Floorplan&, const Result&, const Options&, const std::string& path, bool routed);
void write_tree_shapes(const physical::Floorplan&, const Options&, const std::vector<std::string>& roots, const std::string& path);
Repair_result wirelength_resynthesize(Result initial, const Options& options, const Evaluate& evaluate, const Evaluate& trial_evaluate,
                                      Virtual_expansion& stats);
// Build the native clock network on the private graph and seed its cells for terminal legalization.
struct Clock_handoff {
  std::set<std::string> buffers;
  Clock_driver_pins drivers;
};
// Optional pre-route estimate of the winning tree, including private gate copies.
struct Clock_forecast {
  std::shared_ptr<const physical::Parasitics> parasitics;
  std::map<std::string, std::string> copies;
};
Clock_handoff build_clock_handoff(Result&, const Options&, const std::vector<std::string>&, std::string_view, std::unique_ptr<timing::fast::Physical_ranker>,
                                  const std::string& previous_clock_report = {}, Clock_forecast* forecast = nullptr);
void record_final_clock_leaf_geometry(const Result&, const std::string& output_dir);
std::set<std::string> build_clock_tree(Result& placed, const Options& options, const std::vector<std::string>& macro_libraries, std::string_view sdc_text);
std::set<std::string> build_clock_tree(Result&, const Options&, const std::vector<std::string>&, std::string_view,
                                       std::unique_ptr<timing::fast::Physical_ranker>);
struct Floorplan_resize {
  Timing_feedback timing;
  unsigned proposed = 0, accepted = 0, repair_proposed = 0, repair_accepted = 0;
  std::string report;
  unsigned larger_footprints = 0, smaller_footprints = 0;
  double accepted_footprint_delta_um2 = 0;
  unsigned batches = 0;  // Nonempty near-GR proposals, including a smaller retry.
  unsigned trials = 0;   // individual drive changes and moves tried on the incremental timer
  unsigned crowded = 0;  // strengths and places left out because there are no free sites for them
  unsigned moved = 0;    // gates of the worst paths that end in another place
};
// Physical pins of the freely repipelineable reset distribution, before or after PCRS realization.
std::set<std::string> reset_timing_cuts(const Result&);
// Maximum physical width at each existing one-row cell site inside its GR tile.
std::map<std::string, double> gcell_resize_widths(const physical::Floorplan&, const Options&, const gcell::Hints&);
// Reprice changed drivers on the existing grid while data trees are virtual.
// A null plan means the revised placement exceeded routing or site capacity.
std::shared_ptr<gcell::Hints> resize_guides(const Result& placed, const Result& trial, const Options&, const Timing_feedback&);
// Try real gates on the converged placement. Commit the frame only after timing and the updated GR both pass, if need be with fewer changes.
Floorplan_resize resize_at_global_route(Result&, const Options&, const Timing_feedback&, const Evaluate&);
// The last check of the global route of a frame, which can take cells out of gcells that are too full.
struct Route_verdict {
  bool passes = false, moved = false;  // moved: it did take some out
};
using Check_route = std::function<Route_verdict(Result&)>;
// The gates and registers of the worst setup paths, one strength up or down at a time, on the clock and the wires of the delivered
// frame. Each change is tried on Options::whatif, so evaluate(placed) has to be the last evaluation and `before` its result.
// It makes at most Options::path_size_trials trials, or without a number as many as pay. The full timing confirms the whole.
// With Options::path_size_moves the gates of these paths also get better places, as long as the cells have no sites yet. Then `check`
// judges the frame with the moved gates, if there is one.
Floorplan_resize size_worst_paths(Result& placed, const Options&, const Timing_feedback& before, const Evaluate&, const Check_route& check = {});
// Load-ranked size-only sweep at overlapping GP coordinates. refresh rebuilds physical
// geometry/RC; no legalization, topology edits or macro movement are permitted.
Floorplan_resize resize_floorplan(Result& state, const Options& options, const Timing_feedback& before, const Evaluate& evaluate,
                                  const std::function<void(Result&)>& refresh, const std::map<std::string, double>* width_limits = nullptr);
// Size plus whole-forest repair (with bounded fallback trials) at current GP coordinates.
// refresh must rebuild the physical view after topology changes without legalization.
Floorplan_resize repair_floorplan(Result& state, const Options& options, const Timing_feedback& before, const Evaluate& evaluate,
                                  const std::function<void(Result&)>& refresh);
// Design-wide sizing/forest sweeps with transactional bisection and a bounded
// fallback search. Every accepted batch has fresh legal placement, RC and STA.
bool timing_improves(const Timing_feedback& before, const Timing_feedback& after);
// Why timing_improves says no (max_delay, setup_wns, setup_tns, hold_wns, electrical_violations, electrical_excess,
// no_improvement); empty when it says yes.
std::vector<std::string_view> timing_refusals(const Timing_feedback& before, const Timing_feedback& after);
// prior must describe exactly initial under the same constraints/model.
// Zero rounds refreshes the weights without moving cells.
Repair_result timing_place(Result initial, const Options& options, const Evaluate& evaluate, unsigned rounds,
                           std::optional<Timing_feedback> prior = std::nullopt, const Trial_admission& admit_trial = {});
// Complete the accepted optimization result with zero-GP terminal legalization,
// fresh RC/STA, and the exact repaired netlist. Does not insert or resize cells.
// Reuse prior only if final graph bindings, cell/IO poses, RC and cuts are
// identical. The caller must use unchanged timing constraints/model.
Repair_result finalize_placement(const Result& initial, const Options& options, const Evaluate& evaluate, std::optional<Timing_feedback> prior = std::nullopt);
// Bus ordering / boundary pins / pin alignment (whichever the options enable) on a placed result: extra GP
// iterations from the current placement, then native legalization (the terminal legalization stays in
// finalize_placement). Runs once, on the timing-driven result; the caller gives timing a chance to react
// afterwards (timing_place again) when `moved_cells` is nonzero, then resizes and repairs.
Repair_result refine_regions(Result initial, const Options& options, const Evaluate& evaluate);
// The experimental SAT legalization (satlegalize, fixed bins) on a placed result: run after resize and repair,
// immediately before final legalization; nothing resizes afterwards and timing-driven placement is not re-run.
Repair_result sat_align_placed(Result initial, const Options& options, const Evaluate& evaluate);
// A windowed edit of an accepted placement: move one placed macro and judge it on the area around the edit. The box
// covers the macro at its old and new place plus margin_um. Inside it the standard cells are re-placed with everything
// outside frozen (after removing the earlier repair buffers, with unbuffer), and sizing and buffer-tree repair run
// again (rounds).
// apply=false runs the same steps over the same box with the macro left where it is: the matched control. The clock
// tree is not built here; the caller continues the flow from before it.
struct Window_edit {
  std::string macro;
  double x_um = 0, y_um = 0;  // requested lower-left corner of the macro
  bool apply = true;
  double margin_um = 0;
  unsigned iterations = 1;  // local global-placement cap, followed by legalization
  bool unbuffer = false;
  unsigned rounds = 2;  // sizing + tree repair rounds; a round that does not improve timing ends them
};
Repair_result window_edit(Result initial, const Options& options, const Window_edit& edit, const Evaluate& evaluate);
// design_after_sizing consumes an unchanged sizing result: gate sizing only
// reopens if a forest edit is accepted. forest skips sizing/area recovery.
enum class Repair_scope { all, sizing, design, design_after_sizing, forest, recovery };
// prior must describe exactly initial under the same timing constraints/model.
Repair_result repair_buffers(Result initial, const Options& options, const Evaluate& evaluate, Repair_scope scope = Repair_scope::all,
                             std::optional<Timing_feedback> prior = std::nullopt, const Trial_admission& admit_trial = {});
// The worst and the total setup slack, ps.
struct Setup_slack {
  double wns = 0, tns = 0;
};
// Whether new logic for a cone stays. `start` is the slack before the first cone of the plan, `now` before this one and `then` with it.
// Is the gain of the whole virtual batch large enough to rebuild a stable route?
bool route_cones_pay(const Setup_slack& start, const Setup_slack& then, double critical_path_ps);
bool cone_pays(const Setup_slack& start, const Setup_slack& now, const Setup_slack& then, double critical_path_ps);
// Up to four 32-cell/12-input combinational cuts. Exact exhaustive equivalence
// precedes splicing, and each proved candidate gets local placement + fresh STA.
// With Options::resynth_mffc and Options::whatif the fanout-free cones of the shared targets are planned on the
// incremental timer instead, and the kept ones are confirmed together by one placement and evaluation.
// `stage` names the report (the qor key and <output_dir>/<stage>.json) and the trial directory. A planned
// cone tries the ordinary provider, then area recovery, then optional depth recovery, stopping at the first gain.
Repair_result resynthesize_cones(Result initial, const Options& options, const Evaluate& evaluate, const synth::Cone_provider& provider,
                                 std::optional<Timing_feedback> prior = std::nullopt, const Trial_admission& admit_trial = {},
                                 const std::string& stage = "resynth", const synth::Cone_provider& alternative = {}, const synth::Cone_provider& depth = {});
// Whole-color resynthesis inside the final phase. One call tries up to `max_colors` color occurrences (placement
// blocks). A timing call takes the failing ones, worst slack first; an area call takes the ones with the most cone
// area first and keeps a smaller body only without timing loss (area_any: whatever the timing).
struct Color_request {
  enum class Goal { timing, area, area_any, preview };
  Goal goal = Goal::timing;
  double trigger = 0.05;       // of the clock period: how far past its met target a color must be to be called again
  unsigned max_cells = 20000;  // replaceable cells of one occurrence; 0: no limit
  unsigned max_colors = 4;
  unsigned serial = 0;  // offset of the trial numbers, so that two calls do not share names
  std::string prover = "abc";
  bool boundary_feedback = false;  // one placed-boundary pass before realizing virtual trees
  std::set<std::string> pressure_cells;  // nonempty for a bounded pre-growth trial on the provisional frame
  std::string occurrence;  // one exact placement block for an explicit preview
  uint64_t source_id = 0;
  std::string adder;
  // Occurrences this goal already took in this run.
  std::set<std::string> done;
  // What is known about the body a synthesis region id was mapped with: 0 no timing, 1 met its target, 2 missed it.
  std::function<int(uint32_t)> history;
};
Repair_result resynthesize_colors(Result initial, const Options& options, const Evaluate& evaluate,
                                  const std::vector<std::pair<std::string, synth::Cone_provider>>& providers, const Color_request& request,
                                  std::optional<Timing_feedback> prior = std::nullopt, const Trial_admission& admit_trial = {});
}  // namespace livehd::placement
