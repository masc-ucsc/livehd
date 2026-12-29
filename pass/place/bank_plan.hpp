// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "macro_state.hpp"
#include "placement_technology.hpp"

namespace livehd::placement {
struct Bank_metrics {
  double span_um = 0, gap_um = 0;
  int64_t tracks = 0, demand = 0;
  physical::Rect channel_dbu;
  int64_t free_sites = -1, widest_gap_sites = -1;  // Available after cell placement.
  bool valid = false;                              // All bus pins could be measured.
  bool channel = false;                            // The pin faces bound a common vertical channel.
};

struct Bank_plan {
  std::string key;  // Local connectivity and geometry, independent of placement.
  std::vector<std::string> banks, sources;
  std::vector<std::string> signal_layers;               // Effective routing stack for both planning and measurement.
  std::vector<std::vector<physical::Connection>> bits;  // One sink set per source.
  std::vector<Macro_pose> poses;                        // All movable hard macros. Only this group moves.
  std::string reason;                                   // Why no legal, useful replay was found.
  Bank_metrics proposed;                                // Includes the bottleneck of a rejected frame.
  int64_t halo_x = 0, halo_y = 0;
  Bank_metrics measure(const physical::Technology& tech, const physical::Floorplan& frame) const;
};

// Halo and minimum channel are in microns. Each returned alternative is
// relative to the same free plan, including the poses of unrelated macros.
// Optionally propose a separate movable GP start on the control's exact
// slots within the same home. Empty when no reassignment shortens the
// shared data buses. With `fixed_off_track` (macro.fixed_access=any) the
// signal pins of the fixed macros may miss the routing tracks.
std::vector<Bank_plan> bank_plans(const Technology& technology, const physical::Floorplan& frame, std::pair<double, double> halo,
                                  std::optional<std::pair<double, double>> channel, std::string_view route_layers = {},
                                  std::vector<Macro_pose>* movable_seed = nullptr, const std::map<std::string, std::string>& homes = {},
                                  bool fixed_off_track = false);
}  // namespace livehd::placement
