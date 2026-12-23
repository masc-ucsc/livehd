// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <map>
#include <string>

namespace livehd::physical {

// An IO terminal gets the average footprint of the connected cells, or the library reference on a port-only net.
inline double endpoint_footprint(double cell_area, size_t cells, size_t ports, double reference_area) {
  return cell_area + ports * (cells ? cell_area / cells : reference_area);
}

// Unplaced cells occupy a local square of side sqrt(area/utilization). For two uniformly distributed
// endpoints the mean Manhattan distance is 2/3 of its side. For N branches use sqrt(N) times that
// distance to estimate shared rectilinear wire. All dimensions come from the caller's technology.
inline double footprint_wire_length(size_t fanout, double endpoint_area_um2, double utilization) {
  return (2.0 / 3.0) * std::sqrt(double(fanout) * endpoint_area_um2 / utilization);
}

// The endpoints of a shared net are not neighbors: each one sits with the cells it feeds. Let the region grow by one
// endpoint footprint per sink, up to the area of all cells. A net with one sink keeps its footprint.
inline double spread_footprint(double endpoint_area_um2, size_t fanout, double design_area_um2) {
  return std::max(endpoint_area_um2, std::min(design_area_um2, endpoint_area_um2 * double(fanout)));
}

// A color is placed as one block. Its nets keep their share of the side of the block, so all of them stretch when the
// block takes more area: four times the area doubles every net. The share of a net with one sink and the growth with
// the fanout are means over placed netlists of 100 to 5000 cells. Half of the block is cells, whatever the utilization
// of the core: the wires of a color need the rest.
inline double block_wire_length(size_t fanout, double cell_area_um2) {
  constexpr double density = .5;
  return .158 * std::sqrt(cell_area_um2 / density) * std::pow(double(fanout), .6);
}

// Each sink gets an equal-length pi section, with half its metal capacitance at each end.
struct Estimated_branch {
  double resistance_ohm, half_cap_ff;
};

inline Estimated_branch estimated_branch(double total_um, size_t fanout, double res_ohm_um, double cap_ff_um) {
  const double length = total_um / fanout;
  return {length * res_ohm_um, .5 * length * cap_ff_um};
}

struct Unplaced_wire {
  double cap_ff_um = 0, res_ohm_um = 0;
  double utilization = 1;
  bool spread = false;  // spread_footprint for a net with several sinks
  bool block = false;   // block_wire_length over the colors a net connects, when it is longer than the footprint estimate
  std::map<std::string, double, std::less<>> master_area_um2;
  double reference_area_um2 = 0, reference_liberty_area = 0;
  std::map<unsigned, double> fanout_um;
  double slope_um = 0;
  std::string length_source, rc_source;

  bool active() const { return (cap_ff_um > 0 || res_ohm_um > 0) && (reference_area_um2 > 0 || !fanout_um.empty()); }

  double length(size_t fanout, double endpoint_area_um2) const {
    if (fanout_um.empty()) {
      return footprint_wire_length(fanout, endpoint_area_um2, utilization);
    }
    const auto above = fanout_um.lower_bound(fanout);
    if (above == fanout_um.end()) {
      const auto& [last, length] = *fanout_um.rbegin();
      return length + slope_um * (fanout - last);
    }
    if (above == fanout_um.begin()) {
      return above->second * fanout / above->first;
    }
    const auto below = std::prev(above);
    return below->second + (above->second - below->second) * (fanout - below->first) / (above->first - below->first);
  }
};

}  // namespace livehd::physical
