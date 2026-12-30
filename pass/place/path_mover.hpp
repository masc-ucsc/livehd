// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/timing_whatif.hpp"
#include "legroute.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "path_places.hpp"
#include "place.hpp"
#include "row_occupancy.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
// Better places for the gates of slow paths, in a frame whose cells are not on their sites yet. It reads the frame, the timer and the
// room in the gcells, which all have to be up to date with the moves that were made.
class Path_mover {
public:
  using Allowed = std::function<bool(const physical::Component& cell, const Ann_place& to)>;
  // Only the cells in `gates` can move, and not those on a clock net or on a net that has its wires already. What the references name
  // outlives the mover.
  Path_mover(const physical::Floorplan& frame, const physical::Technology& tech, const Options& options, const std::vector<liberty::Output_drive>& drives,
             timing::Whatif& timer, const Site_room& room, const std::unordered_set<Name>& gates, Allowed allowed);
  struct Shift {
    Name gate;
    Ann_place to;
  };
  // New places that make this path of the timer faster by at least `least` ps, all of them together. The other paths through these gates
  // may lose what they have above `goal`, and for one below it the loss counts as much as the gain. `near` is the slack up to which they
  // are looked at. Empty: nothing helps.
  [[nodiscard]] std::vector<Shift> better_places(const std::vector<std::string>& path, double goal, double near, double least) const;
  // The nets on the pins of these gates that have wires to time, by their position in the frame.
  [[nodiscard]] std::vector<uint32_t> nets(std::span<const Shift> gates) const;
  // The wires of a net for the places of its cells now, as every signal net of the frame is timed.
  [[nodiscard]] physical::Rc_net wire(uint32_t net) const;

private:
  struct Gate {
    const physical::Component* cell = nullptr;
    std::vector<std::pair<Name, uint32_t>> nets;  // by pin
  };
  struct Step {  // one cell of a path, or the port at one of its ends
    physical::Connection in, out;
  };
  [[nodiscard]] static std::vector<Step> steps(const std::vector<std::string>& path);
  // The net from its driver to `reader`, for a path through the gates `along`.
  [[nodiscard]] Path_wire path_wire(uint32_t net, const physical::Connection& reader, const std::unordered_set<Name>& along, double goal, double near) const;
  [[nodiscard]] std::optional<Slow_path> model(const std::vector<Step>& steps, double goal, double near) const;
  [[nodiscard]] std::optional<Ann_place> stand(const physical::Component& cell, Spot center) const;
  [[nodiscard]] Spot spot(const physical::Connection& pin) const;
  [[nodiscard]] double slack(const physical::Connection& pin) const;

  const physical::Floorplan& frame_;
  const physical::Technology& tech_;
  timing::Whatif& timer_;
  const Site_room& room_;
  const Allowed allowed_;
  const Floorplan_pins pins_;
  const Wire_rc wire_;
  const std::vector<Row_gaps> rows_;                   // the sites where a cell can stand
  std::unordered_map<std::string, double> drives_;     // ps per fF, by master:output
  std::unordered_map<Name, Gate> gates_;               // that can move
  std::unordered_map<Pin_label, uint32_t> driven_by_;  // the net of a driver
};
}  // namespace livehd::placement
