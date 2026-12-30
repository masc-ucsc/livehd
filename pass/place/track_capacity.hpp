// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <span>
#include <utility>

#include "inou/lefdef/physical.hpp"

namespace livehd::placement {
// LEF routing tracks per DBU, {horizontal, vertical}, summed over the named
// layers' preferred directions. Names without a LEF layer or a positive pitch
// contribute zero (macro OBS layers may name cut or masterslice layers).
template <class Layers>
std::pair<double, double> lef_track_capacity(const physical::Technology& tech, const Layers& layers) {
  double horizontal = 0, vertical = 0;
  for (const auto& name : layers) {
    const auto found = tech.layers.find(name);
    if (found == tech.layers.end()) {
      continue;
    }
    const auto& layer = found->second;
    if (layer.direction == "HORIZONTAL" && layer.pitch_y > 0) {
      horizontal += 1 / (layer.pitch_y * tech.dbu);
    }
    if (layer.direction == "VERTICAL" && layer.pitch_x > 0) {
      vertical += 1 / (layer.pitch_x * tech.dbu);
    }
  }
  return {horizontal, vertical};
}
// Full routing capacity of the technology's routing layers from the routing stack base (the cell-pin metal) up: a LEF can
// list metals below it that cell signals never reach.
inline std::pair<double, double> lef_track_capacity(const physical::Technology& tech) {
  const auto& order = tech.routing_layers;
  return lef_track_capacity(tech, std::span(order).subspan(std::min(physical::routing_stack_base(tech), order.size())));
}
// Standard-cell pins per area that take all tracks of a routing bin when no wire crosses it: one per site, in the unit of
// `site_area`. The wires share these tracks, so half as many pins leave them half the tracks. Zero, which leaves the pins
// out, when the first horizontal or the first vertical routing layer above the cell-pin layer is missing or has a pitch
// more than max_pitch_tracks times the signal access pitch.
inline double lef_pin_capacity(const physical::Technology& tech, double site_area, double max_pitch_tracks = 2.25) {
  const double max_pitch_um = max_pitch_tracks * physical::signal_track_pitch(tech);
  double horizontal = 0, vertical = 0;  // the pitches
  for (size_t i = physical::routing_stack_base(tech) + 1; i < tech.routing_layers.size() && (horizontal == 0 || vertical == 0); ++i) {
    const auto found = tech.layers.find(tech.routing_layers[i]);
    if (found == tech.layers.end()) {
      continue;
    }
    const auto& layer = found->second;
    if (horizontal == 0 && layer.direction == "HORIZONTAL" && layer.pitch_y > 0) {
      horizontal = layer.pitch_y;
    }
    if (vertical == 0 && layer.direction == "VERTICAL" && layer.pitch_x > 0) {
      vertical = layer.pitch_x;
    }
  }
  return horizontal > 0 && vertical > 0 && std::max(horizontal, vertical) <= max_pitch_um && site_area > 0 ? 1 / site_area : 0;
}
}  // namespace livehd::placement
