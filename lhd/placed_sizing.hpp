// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "hhds/graph.hpp"
#include "pass/place/place.hpp"
#include "pass/place/repair.hpp"
#include "pass/timing/report.hpp"
#include "pass/tmap/design_sizer.hpp"

namespace livehd {

// Reset loads, by the label of their pin.
using Reset_loads = std::set<std::string, std::less<>>;

struct Placed_sizing {
  const tmap::Match_library& cells;
  timing::fast::Report_inputs timing;  // as synthesis sized the netlist: the constraints, the wire model, the policy
  tmap::Design_size_options sizing;
  unsigned rounds = 3;
  // Its rounds follow the final solve: the cells they change are legalized at once, and the reports of that solve are kept.
  bool finished = false;
  std::string name = "size";  // of the reports and the directories of its rounds
  // Loads that had to leave the full reset branches. They stay apart in later rounds, when their registers launch in time.
  Reset_loads apart;
  // Adds the data trees a placement keeps virtual to its parasitics. Null: nets are timed with their placed wires as they are.
  std::function<void(physical::Parasitics&)> virtual_trees;
  // Whether the placement passes the last check of its global route, which can move cells out of gcells that are too full. Null: nothing
  // checks the placement after this step.
  placement::Check_route check_route;
  bool before_clock = false;  // the plan still has virtual data branches
};

struct Placed_sizing_result {
  placement::Result placed;
  std::optional<placement::Timing_feedback> timing;
  std::vector<std::unique_ptr<hhds::GraphLibrary>> owners;  // of the netlist of `placed`, if a round was kept. They outlive it
  std::string report;                                       // a JSON array with an object for each round. Empty: nothing to size
  Reset_loads apart;                                        // for the next step
};

// Synthesis sized the netlist for the wires it expected. This sizes it again for the wires the placement gave it.
//
// A round takes every cell where it is, gives the reset loads that hold the clock back small branches of their own, and sizes gates
// and registers together. The cells that changed are then fitted in around the others, and the result is timed. A round that does
// not improve the placement is dropped. It ends the step, and so does one that gains little. A met clock that gives slack for area
// counts as an improvement while it stays met.
Placed_sizing_result size_placed(placement::Result placed, std::optional<placement::Timing_feedback> timing, const placement::Options& options,
                                 const placement::Evaluate& evaluate, Placed_sizing setup);

struct Placed_resize {
  std::optional<placement::Result> trial;  // empty: no cell changes. The timer refers to it until it times something else
  bool accepted = false;                   // the trial takes the place of the placement
  placement::Timing_feedback timing;       // of the one that remains
  std::string report;                      // one round, as in Placed_sizing_result::report
};

// A register that violates its output limit needs its strength before clock routing fixes its site.
bool overloaded_register(const placement::Result&, const placement::Timing_feedback&, const Placed_sizing&, const timing::fast::Cell_types&);

// Gives a gate or a register that exceeds an electrical limit of the library, or that gives one of its loads an edge that does, the
// smallest strength that ends it, else the one that comes closest. Earlier steps time such a net as the buffer tree they expect it to
// get, and the late buffers do not come to all of them: not to those of a reset, for example. This step follows the last buffer. It
// asks for free room below the limits when the inputs of the timer do (Report_inputs::limit_margin).
//
// The cells stay where they are, except for those that the check of the route moves to make room. When it fails, or without one, only the
// cells with enough free sites around them get wider. The worst setup and hold slack stay, and the clock tree keeps its cells.
Placed_resize meet_placed_limits(const placement::Result& placed, const placement::Timing_feedback& before, const placement::Options& options,
                                 const placement::Evaluate& evaluate, Placed_sizing setup);

// Takes back the area that no path needs. Every step before this one leaves slack beside the critical path, because the next one still
// changes wires and clock arrivals. This one follows the last edit of the netlist. A gate gets the smallest strength that leaves all
// its paths `margin_percent` of the period in slack, or as much as they have now if that is less.
//
// At the requested periods, failing paths have no slack to spend. A numeric margin uses the periods the placement reaches. Most paths have time to
// spare, although they fail. So the total slack at the requested period gets worse, and the worst slack stays. The paths from and to the
// ports and those between registers reach a period of their own, and neither get slower for the sake of the others.
//
// No cell moves, and those of the clock tree and the registers keep their strengths.
Placed_resize recover_placed_area(const placement::Result& placed, const placement::Timing_feedback& before, const placement::Options& options,
                                  const placement::Evaluate& evaluate, Placed_sizing setup, double margin_percent, bool at_target);

}  // namespace livehd
