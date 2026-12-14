// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "backwire.hpp"
#include "pass/timing/bind_graph.hpp"
#include "pass/timing/report.hpp"

namespace livehd::bsyn {
struct Placement {
  // Coordinates are physical pin centers in microns. Require exact masters
  // for fixed pins. New masters and replications get virtual positions.
  std::map<std::string, std::pair<double, double>, std::less<>> pins;
  std::map<std::string, std::string, std::less<>> masters;
  std::map<std::pair<std::string, std::string>, double> measured_ff;
  Wire_fit fit;
};

class Geometry {
  struct Point {
    double x = 0, y = 0;
    bool known = false;
  };
  struct Axis {
    double origin = 0, step = 1;
    std::array<double, 16> seed{}, trial{};
    unsigned bin(double x) const;
    double map(double x) const;
  };
  Axis x, y;
  std::vector<Point> pins;
  std::map<std::string, double> seed_cap;
  bool initialized = false;
  const Placement& layout;
  double distance(Point a, Point b) const;

public:
  explicit Geometry(const Placement& p) : layout(p) {}
  // The two unchanged controls use exactly the candidate's displacement.
  size_t apply(const timing::fast::Bound_graph& bound, timing::fast::Wire_model& wires, bool control);
  Path_wire path(uint32_t driver, std::span<const uint32_t> sinks, size_t count) const;
};
}  // namespace livehd::bsyn
