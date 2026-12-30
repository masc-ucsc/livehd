// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "inou/lefdef/physical.hpp"

namespace livehd::placement {
// Places for the gates of one slow path, for all of them at once: between two far neighbors a gate alone gains nothing. A gate is one
// point, its pins included. Lengths are um, times ps, loads fF, and the resistance of a driver ps per fF.
using Spot = std::pair<double, double>;

// A net that a gate of the path drives or reads.
struct Path_wire {
  struct Reader {
    Spot at;
    double load = 0, slack = 0;
  };
  double drive = 0;                    // resistance of its driver
  double load = 0;                     // of its pin on the path
  double tree = 1;                     // its length over half the perimeter of the box around its pins
  std::optional<physical::Rect> rest;  // the box around its pins off the path
  std::vector<Reader> readers;         // off the path, the ones that can get too late
};
struct Path_gate {
  struct Side {
    Path_wire wire;
    Spot driver;
    double spare = 0;  // how much earlier than the signal of the path this one arrives
  };
  Spot at;
  bool moves = false;
  std::vector<Side> sides;  // its other inputs
};
struct Slow_path {
  std::vector<Path_gate> gates;            // from the launch to the capture
  std::vector<Path_wire> wires;            // wires[i] leads from gates[i] to gates[i + 1]
  double resistance = 0, capacitance = 0;  // of one um of wire
  double goal = 0;                         // a reader off the path with more slack than this can give up the rest
};
struct Path_places {
  std::vector<Spot> at;  // by gate
  double gain = 0;       // ps that the path gets faster, less what readers off it lose below the goal
};
// `open` gives the place nearest to a point where a gate can stand, if there is one. No place is searched closer than `step`.
Path_places straighten(const Slow_path&, const std::function<std::optional<Spot>(size_t gate, Spot)>& open, double step);
}  // namespace livehd::placement
