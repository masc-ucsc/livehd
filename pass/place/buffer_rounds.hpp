// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The repeaters of the global route stay virtual as long as possible, and their first plan is made with estimated trees. These rounds
// realize a plan, time it, and plan again from there: first the nets that miss their time, then the room that others can give back.
#pragma once
#include <functional>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "pass/timing/window.hpp"
#include "repair.hpp"

namespace livehd::placement {
using Tree_drivers = std::set<std::string, std::less<>>;
// The drivers whose tree is not the same in both plans.
Tree_drivers changed_trees(const gcell::Buffer_assignments& best, const gcell::Buffer_assignments& next);
// The best slacks of all plans kept so far, as far as they fail (0: met). A plan may be a little slower than these, but not than the plan
// before it: many small losses would add up.
struct Reached_slack {
  double setup = -std::numeric_limits<double>::infinity(), setup_total = setup, hold = setup;
  void add(const Timing_feedback& kept);
};
// What the setup slacks of two frames can differ by without saying anything, as their wires are estimates.
struct Setup_noise {
  double wns, tns;
  Setup_noise(double period, double missing_tns);
};
// What a plan is made for: time or room, in plans of their own; both at once, net by net; or room alone, where a gain in time is worth nothing.
enum class Plan_goal { either, joint, room };
// Why a plan does not replace the best one so far: no_timing, setup_wns, setup_tns, hold_wns, electrical, no_improvement. Empty: it does. An
// area gain below `least_area` is no improvement.
std::vector<std::string_view> plan_refusals(const Timing_feedback& best, const Reached_slack& reached, const Timing_feedback& next, double least_area,
                                            Plan_goal goal = Plan_goal::either);
// The rule for a joint plan, for other cell sizes on one frame. A limit that holds again is worth its area. Without a clock the longest path is
// all that there is to judge: max_delay.
std::vector<std::string_view> size_refusals(const Timing_feedback& before, const Timing_feedback& after);
// The changed trees that a refused plan got worse with: a failing pin of the net lost setup slack (with `hold` also hold slack), or a pin
// of the net or behind its loads has more electrical trouble.
Tree_drivers worse_trees(const Timing_feedback& best, const Timing_feedback& next, const gcell::Buffer_assignments& best_trees,
                         const gcell::Buffer_assignments& next_trees, const Tree_drivers& changed, bool hold);
// The changed trees where a plan lacks room: a wire over a full edge or without a way, or a stage in a gcell that can't hold what is in it.
Tree_drivers crowding_trees(const physical::Floorplan& frame, const gcell::Hints& plan, const Legroute_plan_report& checked, const Tree_drivers& changed);

struct Buffer_rounds {
  unsigned plans = 0, kept = 0;              // realized and timed; better than the ones before
  std::shared_ptr<const gcell::Hints> plan;  // the one that is realized now; none: no round was made
};
// `expanded` is `frame` with its buffer plan realized as `late` says, and timed. It becomes the best of the plans tried, at most `rounds` for
// time and as many for room. A plan that lacks room is made again without the trees that cause this, at most `rounds` times as well.
struct Round_steps {
  // The trees planned again as `revision` says, for the timing of the best plan. `checked` tells what lacks room.
  std::function<gcell::Hints(Plan_revision revision, const Timing_feedback& timing, Legroute_plan_report& checked)> plan;
  std::function<Repair_result(std::shared_ptr<gcell::Hints> plan, Virtual_expansion& stats)> realize;  // built and timed
  std::function<double(const gcell::Buffer_assignments&)> area;                                        // of all repeaters, in the unit of the timing
  bool projected = false;  // the timer used the planned segments without editing the graph
  bool local = false;  // reopen a settled choice only on an input or site change
  double window_percent = timing::kDefaultWindowPercent;
};
Buffer_rounds revise_buffer_plan(const physical::Floorplan& frame, std::shared_ptr<const gcell::Hints> best, const Round_steps& steps, unsigned rounds,
                                 bool log, Repair_result& expanded, Virtual_expansion& stats);
using Project_trees = std::function<Timing_feedback(const Result&, const gcell::Buffer_assignments&)>;
Buffer_rounds revise_buffer_plan(Result& frame, const Options& options, const Options& late, const Evaluate& evaluate, unsigned rounds, bool log,
                                 Repair_result& expanded, Virtual_expansion& stats, const Project_trees& project = {});
}  // namespace livehd::placement
