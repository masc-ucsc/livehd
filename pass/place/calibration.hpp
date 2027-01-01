// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "gcell_hints.hpp"
#include "inou/lefdef/physical.hpp"

namespace livehd::placement {

// Advisory state, never a legality or timing verdict. An attempt sees a frozen
// set of hints, so restoring its point uses the same local adjustments.
struct Calibration {
  struct Point {
    double target;
    bool detailed, passed;
    double area;
    std::optional<double> slack;
    bool tight = false;
  };
  struct Color {
    unsigned cells = 0, pins = 0, hot = 0, maze = 0, detours = 0, failed = 0;
    unsigned crowded = 0, critical = 0;
    double spread = 0;
  };
  using Colors = std::map<std::string, Color>;
  std::vector<Point> history;
  Colors prior, observed;
  std::unordered_map<std::string, std::string> owners;
  std::set<std::string> escapes, stressed;
  std::set<std::string> roomy;  // colors that get the extra room whatever was measured (synth.place.spread)
  unsigned padded = 0;
  unsigned failed_nets = 0, blocked_ports = 0;
  bool planned_pins = false;
  bool port_limited() const { return blocked_ports && blocked_ports > failed_nets / 2; }
  bool measured = false;
  bool reused = false;
  double area_limit = 0;
  double initial_utilization = 0;
  // Nonzero only for a fresh automatic frame search. A recorded or
  // caller-selected starting point already incorporates its own headroom.
  double macro_frame_cap = 0;
  bool replanning = false;
  void observe_congestion(const physical::Floorplan& frame, std::span<const double> pressure, std::span<const unsigned> distance);
  double macro_reserve(double utilization) const;
  std::set<std::string> critical_cells;

  bool tight() const;
  bool prefer(const Point& a, const Point& b) const;

  void load(const std::filesystem::path& file, const std::string& key);
  void save(const std::filesystem::path& file, const std::string& key) const;
  void begin();
  void observe(const physical::Floorplan& frame, const gcell::Hints& grid, const std::filesystem::path& feedback = {});
  double spread(const std::string& name) const;
  bool wants_room(const std::string& name) const;  // a site on each side, within the budget of the placement
  std::optional<double> seed(double lo, double hi, bool detailed) const;
  std::optional<double> neighbor(double best, double lo, double hi, double tolerance, bool detailed) const;
};
}  // namespace livehd::placement
