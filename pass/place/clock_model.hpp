// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "pass/place/pcrs/clock_tree.hpp"
#include "place.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
struct Clock_planning_model {
  std::vector<pcrs::Clock_driver> drivers;
  Net_wire_rc wires;
  Wire_rc leaf_rc, trunk_rc;
  pcrs::Clock_limits limits;
  std::map<Name, pcrs::Clock_driver> gate_drivers{};
  std::vector<pcrs::Clock_driver> data_drivers{};  // ordinary hold-repair candidates when drivers contains dedicated clock cells
};
Clock_planning_model clock_planning_model(const Options&, const liberty::timing::Library&, const physical::Floorplan&, const Net_wire_rc&);
struct Clock_chunk_homes {
  std::map<std::string, std::string, std::less<>> workers;
  std::map<std::pair<bool, std::string>, std::string> members;
  std::set<std::string, std::less<>> obstacles;  // macros that were fixed before the plan: a wall may cross them
  std::map<std::string, std::vector<std::array<double, 4>>> regions;
  explicit Clock_chunk_homes(const std::shared_ptr<const std::string>& plan);
  std::string_view member(bool macro, std::string_view key) const;
  std::string locate(bool macro, std::string_view key, Point pos) const;
  std::string home(const physical::Connection&, const std::map<std::string, hhds::Node_class, std::less<>>& nodes,
                   const std::map<std::string, const physical::Component*, std::less<>>& instances, bool macro, Point pos) const;
};
// A tie cell that the placement made. The plan holds all of them as one group, for their area. Each of them stands beside its loads.
inline bool generated_tie(std::string_view name) { return name.starts_with("__place_tiehi_") || name.starts_with("__place_tielo_"); }
}  // namespace livehd::placement
