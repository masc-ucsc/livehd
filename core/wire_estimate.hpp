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
#include <unordered_map>
#include <vector>

namespace livehd::physical {

// The middle of a cell, or where a port is, in um.
struct Place {
  float x = 0, y = 0;
};
// Of a placement, by the name of the instance or port.
struct Places {
  std::unordered_map<std::string, Place> cells, ports;
};

// The tree over `pins` places in a box of this half perimeter: the usual correction for more than three of them.
inline double box_wire_length(size_t pins, double half_perimeter) { return half_perimeter * std::max(1., .408 + .337 * std::sqrt(double(pins))); }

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

// The placement keeps connected cells together: a reader is a few cells away from its driver, however large their color is.
// `cell_um2` is the area of a mean cell. This factor and those of color_wire_length are means over placed netlists.
inline double near_wire_length(size_t fanout, double cell_um2, double utilization) { return 2.6 * fanout * std::sqrt(cell_um2 / utilization); }

// Where the cells of a net are: in one color, in several, or also at a port of the design.
enum class Net_reach : unsigned char { color, colors, port };

// What a net has besides that. The readers of a wide net are spread over the color, those in another color are some way off,
// and a port can be anywhere around the design. `cells_um2` is the area of the colors of the net, or of the design.
inline double spread_wire_length(size_t fanout, double cells_um2, double utilization, Net_reach reach) {
  const double share = reach == Net_reach::port ? .25 : reach == Net_reach::colors ? .045 * fanout : .045 * fanout * std::min(1., (double(fanout) - 1) / 12);
  return share * std::sqrt(cells_um2 / utilization);
}

// No tree is longer than the one that reaches as many places anywhere in the area.
inline double color_wire_length(size_t fanout, double cells_um2, double cell_um2, double utilization, Net_reach reach) {
  return std::min(near_wire_length(fanout, cell_um2, utilization) + spread_wire_length(fanout, cells_um2, utilization, reach),
                  .75 * std::sqrt(fanout * cells_um2 / utilization));
}

// What the resistance on the way from a driver to one reader has to charge. The readers hang on a common trunk, so that is a
// share of what belongs to the others too. Fitted to routed nets of several technologies (synth/bsyn/rcpred.md).
struct Wire_sharing {
  double pins = .83;    // of the pins of the other readers
  double metal = .083;  // of the metal of one way, for each other reader

  // The length of a net over that of the way to a mean reader: the square root of its readers, as long as that leaves the
  // metal which hangs on one way.
  double ways(size_t readers) const {
    if (readers < 2) {
      return 1;
    }
    const double leaf = pins > 0 ? metal / pins : .5 + (double(readers) - 1) * metal, fork = pins > 0 ? (.5 - leaf) / pins : 0;
    return std::max(std::sqrt(double(readers)), .5 + fork + leaf * readers);
  }
  // Of a net with `metal_ff` in all.
  double metal_behind(double metal_ff, size_t readers) const { return metal_ff / ways(readers) * (.5 + metal * (double(readers) - 1)); }
  double pins_behind(double own_ff, double all_ff) const { return pins * all_ff + (1 - pins) * own_ff; }
  // To a mean reader, in ps, of a net whose metal has this resistance in all.
  double delay(double metal_ohm, double metal_ff, double pins_ff, size_t readers) const {
    return .001 * metal_ohm / ways(readers) * (metal_behind(metal_ff, readers) + pins_behind(pins_ff / double(readers), pins_ff));
  }
};

// The net as a tree with these Elmore delays: a trunk from the driver to a junction, and a branch from there to each reader.
struct Wire_trunk {
  double trunk_ohm = 0, branch_ohm = 0;
  double driver_ff = 0, junction_ff = 0, reader_ff = 0;

  // `way_ohm` is the resistance to one reader. A single reader has no junction, and the branch is all of the way.
  Wire_trunk(double way_ohm, double metal_ff, size_t readers, const Wire_sharing& share) {
    const double way_ff = metal_ff / share.ways(readers);
    double leaf = .5, fork = 0;
    if (readers > 1) {
      leaf = share.pins > 0 ? share.metal / share.pins : .5 + (double(readers) - 1) * share.metal;
      fork = share.pins > 0 ? (.5 - leaf) / share.pins : 0;
      trunk_ohm = share.pins * way_ohm;
    }
    branch_ohm = way_ohm - trunk_ohm;
    junction_ff = fork * way_ff;
    reader_ff = leaf * way_ff;
    driver_ff = metal_ff - junction_ff - readers * reader_ff;  // loads the driver without a delay to the readers
  }
};

// The regions of color_wire_length, um2.
struct Region_areas {
  double design = 0, cells = 0;  // with and without the macros
  double cell = 0;               // of the mean cell, without the macros
  std::vector<double> colors;    // per color occurrence, without the macros
};

struct Unplaced_wire {
  double cap_ff_um = 0, res_ohm_um = 0;
  double way_ohm = 0, turn_ohm = 0;  // vias on the way to a reader, and those of each further branching level
  double access_um = 0;              // metal at the pins, per way
  double turn_length = 0;            // unshared metal of each further branching level, over the length of the net
  Wire_sharing sharing;
  double utilization = 1;
  bool color = false;  // color_wire_length over the region of a net, when it is longer than the footprint estimate
  std::map<std::string, double, std::less<>> master_area_um2;
  std::set<std::string, std::less<>> macros;  // LEF masters that are not placed in rows
  std::set<std::string> clock_buffers;  // unary LEF masters marked USE CLOCK, subject to Liberty function checks
  // Present when matching Liberty clock gates against a placement technology.
  // An empty set means every Liberty gate lacked a usable LEF view.
  std::shared_ptr<const std::set<std::string>> physical_icgs;
  double reference_area_um2 = 0, reference_liberty_area = 0;
  std::shared_ptr<const Region_areas> regions;  // of a baseline, for an edit that is compared with it. Empty: measured
  std::shared_ptr<const Places> places;         // of the cells of the netlist: its nets are as long as there
  std::map<unsigned, double> fanout_um;
  double slope_um = 0;
  std::string length_source, rc_source;

  bool active() const { return (cap_ff_um > 0 || res_ohm_um > 0) && (reference_area_um2 > 0 || !fanout_um.empty()); }

  // Branching levels after the first one, along a way across a region with two dimensions.
  static double turns(size_t readers) { return readers > 1 ? std::sqrt(double(readers)) - 1 : 0; }
  // The metal of a net whose tree has this length. A table of lengths counts the detours already.
  double metal_um(double tree_um, size_t readers) const {
    const double detour = fanout_um.empty() ? std::clamp(turn_length * turns(readers), 0., 1.) : 0;
    return tree_um * (1 + detour) + sharing.ways(readers) * access_um;
  }
  // Of the way to one reader, with this much metal.
  double way_resistance(double way_um, size_t readers) const { return res_ohm_um * way_um + way_ohm + turn_ohm * turns(readers); }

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
