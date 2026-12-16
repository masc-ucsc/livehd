// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <stdexcept>

#include "inou/lefdef/tech_profile.hpp"
#include "pass/route/route_tech.hpp"

namespace livehd::routing {
// Diagnostic tools use the same connected LEF stack and preferred DEF tracks
// as the native router unless the input explicitly supplies an access policy.
inline physical::Route_policy frame_policy(const physical::Technology& tech, const physical::Floorplan& fp) {
  if (const auto* supplied = physical::detect_tech_profile(tech)) {
    return supplied->route;
  }
  const auto tracks = [&](const auto& layer, bool horizontal) {
    return std::ranges::any_of(fp.tracks,
                               [&](const auto& track) { return track.layer == layer && track.axis == (horizontal ? "Y" : "X") && track.supported(); });
  };
  const auto stack = derive_tech_stack(tech, fp.dbu, tracks, false, {}, fp.tracks);
  if (stack.cuts.empty()) {
    throw std::invalid_argument("no pin escape via in the LEF/DEF routing stack");
  }
  const auto& cut = stack.cuts.front();
  physical::Route_policy policy;
  policy.access = {cut.lower, cut.upper, cut.name};
  if (stack.cuts.size() > 1) {
    policy.branch_layer = stack.cuts[1].upper;
    policy.branch_cut = stack.cuts[1].name;
  }
  for (int i = stack.first_signal; i < stack.signal_end; ++i) {
    policy.signal_layers.push_back(stack.layers.at(i).name);
  }
  return policy;
}
}  // namespace livehd::routing
