// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <set>

#include "inou/lefdef/physical.hpp"
#include "pass/route/route.hpp"

namespace livehd::routing {
struct Window_choice {
  std::vector<physical::Wire> wires;
  Net_access                  access;
};
using Window_choices = std::map<size_t, std::vector<Window_choice>>;

// Whole nets from fixed-placement trials can be combined because their terminals never move.
// A landing belongs to the same trial as its wires, including for timing extraction.
void collect_window_choices(Window_choices&, const physical::Floorplan& original, const physical::Floorplan& trial,
                            const std::set<std::string>& selected, const std::vector<Net_access>& access);

struct Joint_window_result {
  Outcome               checked;
  std::set<std::string> changed;
  int                   checks = 0;
  size_t                states = 0, nogoods = 0;
};

// Starts at the best accepted layout. Only returns changed nets after checking the complete
// mixed layout. The verified DEF is written to frame.output_def.
Joint_window_result combine_window_choices(const Window_choices&, physical::Floorplan, const Frame&, const Settings&,
                                           const std::vector<Blocked_pin>&, int check_limit, double timing_margin_ps = 0);
}  // namespace livehd::routing
