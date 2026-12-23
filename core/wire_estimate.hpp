// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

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

// A color is placed as one region, half of it cells, and its nets take a share of the side of that region. The share and
// the growth with the fanout are means over placed netlists, where the readers of a wide net are spread over most of it.
inline double color_wire_length(size_t fanout, double cell_area_um2) {
  constexpr double density = .5;
  return .158 * std::sqrt(cell_area_um2 / density) * std::pow(double(fanout), .75);
}

// Cells of a color mix with their neighbors, so its nets cover about twice the area of its own cells.
inline constexpr double kColorEscape = 2;

// Each sink gets an equal-length pi section, with half its metal capacitance at each end.
struct Estimated_branch {
  double resistance_ohm, half_cap_ff;
};

inline Estimated_branch estimated_branch(double total_um, size_t fanout, double res_ohm_um, double cap_ff_um) {
  const double length = total_um / fanout;
  return {length * res_ohm_um, .5 * length * cap_ff_um};
}

// The regions of color_wire_length, um2.
struct Region_areas {
  double design = 0, cells = 0;  // with and without the macros
  std::vector<double> colors;    // per color occurrence, without the macros
};

struct Unplaced_wire {
  double cap_ff_um = 0, res_ohm_um = 0;
  double utilization = 1;
  bool color = false;  // color_wire_length over the region of a net, when it is longer than the footprint estimate
  std::map<std::string, double, std::less<>> master_area_um2;
  std::set<std::string, std::less<>> macros;  // LEF masters that are not placed in rows
  double reference_area_um2 = 0, reference_liberty_area = 0;
  std::shared_ptr<const Region_areas> regions;  // of a baseline, for an edit that is compared with it. Empty: measured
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
