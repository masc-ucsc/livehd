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
};

struct Placed_sizing_result {
  placement::Result placed;
  std::optional<placement::Timing_feedback> timing;
  std::vector<std::unique_ptr<hhds::GraphLibrary>> owners;  // of the netlists of its rounds. They outlive `placed`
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

}  // namespace livehd
