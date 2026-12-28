// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <iosfwd>

#include "gcell_hints.hpp"
#include "inou/lefdef/physical.hpp"

namespace livehd::placement {
struct Legroute_replay {
  size_t wired = 0, unwired = 0, excluded = 0;
  size_t crossings_h = 0, crossings_v = 0, zero_capacity_crossings = 0;
  size_t overflow_edges = 0, overflow_tracks = 0;
  size_t compared_nets = 0, compared_crossings = 0, guide_edges = 0, shared_edges = 0;
  size_t outside_margin1_nets = 0, outside_margin1_crossings = 0;
};

// Compare regular DEF signal centerlines to a plan on this same frame. Each net
// occupies one track per distinct gcell edge across all layers. No DRC or connectivity check.
Legroute_replay replay_routes(const physical::Floorplan& fp, const gcell::Hints& hints, std::ostream& nets);
}  // namespace livehd::placement
