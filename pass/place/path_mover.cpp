// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "path_mover.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>

namespace livehd::placement {
namespace {
Spot center(const Ann_place& place, double dbu) { return {(double(place.x) + double(place.width) / 2) / dbu, (double(place.y) + double(place.height) / 2) / dbu}; }
physical::Rect point(Spot at) { return {at.first, at.second, at.first, at.second}; }
physical::Connection connection(const Pin_label& pin) { return {pin.bare() ? Name("PIN") : pin.instance(), pin.pin()}; }
}  // namespace

Path_mover::Path_mover(const physical::Floorplan& frame, const physical::Technology& tech, const Options& options,
                       const std::vector<liberty::Output_drive>& drives, timing::Whatif& timer, const Site_room& room, const std::unordered_set<Name>& gates,
                       Allowed allowed)
    : frame_(frame)
    , tech_(tech)
    , timer_(timer)
    , room_(room)
    , allowed_(std::move(allowed))
    , pins_(frame, tech)
    , wire_(options.net_wire(tech).signal)
    , rows_(frame_open_rows(frame, options, tech)) {
  for (const auto& drive : drives) {
    drives_.emplace(drive.name + ":" + drive.output, drive.resistance_ohm * 1e-3);
  }
  for (const auto& cell : frame.components) {
    if (gates.contains(cell.name)) {
      gates_[cell.name].cell = &cell;
    }
  }
  for (uint32_t n = 0; n < frame.nets.size(); ++n) {
    const auto& net = frame.nets[n];
    if (!has_placed_wire(net)) {
      continue;
    }
    for (const auto& pin : net.connections) {
      if (net.use == "CLOCK" || !net.wires.empty()) {
        gates_.erase(pin.instance);
      } else if (const auto gate = gates_.find(pin.instance); gate != gates_.end()) {
        gate->second.nets.emplace_back(pin.pin, n);
      }
      if (const auto at = pins_.pose(pin); at && at->drives) {
        driven_by_.emplace(Pin_label(pin.instance, pin.pin), n);
      }
    }
  }
}

physical::Rc_net Path_mover::wire(uint32_t net) const {
  const auto placed = pins_.net(frame_.nets[net]);
  return steiner_rc(placed.driver, placed.pins, wire_, double(frame_.dbu));
}

std::vector<uint32_t> Path_mover::nets(std::span<const Shift> gates) const {
  std::vector<uint32_t> found;
  for (const auto& shift : gates) {
    for (const auto& [pin, net] : gates_.at(shift.gate).nets) {
      found.push_back(net);
    }
  }
  std::ranges::sort(found);
  found.erase(std::ranges::unique(found).begin(), found.end());
  return found;
}

Spot Path_mover::spot(const physical::Connection& pin) const {
  const auto at = pins_.pose(pin).value();
  return {at.x / double(frame_.dbu), at.y / double(frame_.dbu)};
}
double Path_mover::slack(const physical::Connection& pin) const {
  return timer_.setup_slack(physical::connection_label(pin)).value_or(std::numeric_limits<double>::infinity());
}

// The free place closest to where the center of the cell should be, if the gcells around it have room.
std::optional<Ann_place> Path_mover::stand(const physical::Component& cell, Spot at) const {
  const double dbu = double(frame_.dbu);
  const auto place = closest_free_site(frame_, rows_, tech_.macros.at(cell.macro), at.first * dbu - double(cell.place.width) / 2,
                                       at.second * dbu - double(cell.place.height) / 2);
  if (!place) {
    return {};
  }
  const auto fill = room_.fill(double(place->x) + double(place->width) / 2, double(place->y) + double(place->height) / 2);
  return fill && *fill < 1 && allowed_(cell, *place) ? place : std::nullopt;
}

Path_wire Path_mover::path_wire(uint32_t n, const physical::Connection& reader, const std::unordered_set<Name>& along, double goal, double near) const {
  constexpr size_t most_readers = 4;  // the latest ones
  constexpr double far = std::numeric_limits<double>::infinity();
  Path_wire wire;
  physical::Rect all{far, far, -far, -far};
  const auto& net = frame_.nets[n];
  for (const auto& pin : net.connections) {
    const auto at = spot(pin);
    all = all.hull(point(at));
    const auto* macro = pin.instance == "PIN" ? nullptr : &pins_.cell(pin.instance).macro;
    const auto load = [&] { return macro ? timer_.pin_capacitance(*macro, pin.pin).value_or(0) : 0.; };
    if (pin == reader) {
      wire.load = load();
    } else if (pins_.pose(pin)->drives) {
      if (macro) {
        const auto drive = drives_.find(*macro + ":" + pin.pin);
        wire.drive = drive == drives_.end() ? 0 : drive->second;
      }
    } else if (!along.contains(pin.instance)) {  // a gate that can move with the path does not hold it
      wire.rest = wire.rest ? wire.rest->hull(point(at)) : point(at);
      if (const double left = slack(pin); left < std::max(goal, near)) {
        wire.readers.push_back({at, load(), left});
      }
    }
  }
  std::ranges::sort(wire.readers, {}, [](const auto& r) { return std::tuple(r.slack, r.at); });
  wire.readers.resize(std::min(wire.readers.size(), most_readers));
  if (const double half = all.xh - all.xl + all.yh - all.yl; net.connections.size() > 3 && half > 0) {
    wire.tree = std::max(1., this->wire(n).wire_length_um / half);
  }
  return wire;
}

std::optional<Slow_path> Path_mover::model(const std::vector<Step>& steps, double goal, double near) const {
  Slow_path path;
  path.resistance = (wire_.horizontal_r + wire_.vertical_r) / 2 * 1e-3;
  path.capacitance = (wire_.horizontal_c + wire_.vertical_c) / 2;
  path.goal = goal;
  std::unordered_set<Name> along;
  for (size_t i = 1; i + 1 < steps.size(); ++i) {
    if (gates_.contains(steps[i].in.instance)) {
      along.insert(steps[i].in.instance);
    }
  }
  if (along.empty()) {
    return {};
  }
  for (size_t i = 0; i < steps.size(); ++i) {
    const auto& [in, out] = steps[i];
    Path_gate gate;
    if (i != 0) {
      const auto from = driven_by_.find(Pin_label(steps[i - 1].out.instance, steps[i - 1].out.pin));
      if (from == driven_by_.end() || !std::ranges::contains(frame_.nets[from->second].connections, in)) {
        return {};  // no wire of the frame leads here
      }
      path.wires.push_back(path_wire(from->second, in, along, goal, near));
      gate.at = spot(in);
    } else if (driven_by_.contains(Pin_label(out.instance, out.pin))) {
      gate.at = spot(out);
    } else {
      return {};
    }
    if (const auto cell = gates_.find(in.instance); cell != gates_.end() && i != 0 && i + 1 != steps.size()) {
      gate.moves = true;
      gate.at = center(cell->second.cell->place, double(frame_.dbu));
      const double own = slack(in);
      for (const auto& [pin, n] : cell->second.nets) {
        const physical::Connection side{in.instance, pin};
        if (side == in || pins_.pose(side)->drives) {
          continue;
        }
        const auto& pins = frame_.nets[n].connections;
        const auto driver = std::ranges::find_if(pins, [&](const auto& c) { return pins_.pose(c)->drives; });
        if (driver != pins.end() && !along.contains(driver->instance)) {
          gate.sides.push_back({path_wire(n, side, along, goal, near), spot(*driver), std::max(0., slack(side) - own)});
        }
      }
    }
    path.gates.push_back(std::move(gate));
  }
  return path;
}

std::vector<Path_mover::Step> Path_mover::steps(const std::vector<std::string>& path) {
  std::vector<Step> steps;
  for (const auto& label : path) {
    const auto pin = connection(Pin_label(label));
    if (pin.instance != "PIN" && !steps.empty() && steps.back().in.instance == pin.instance && steps.back().in == steps.back().out) {
      steps.back().out = pin;
    } else {
      steps.push_back({pin, pin});
    }
  }
  return steps;
}

std::vector<Path_mover::Shift> Path_mover::better_places(const std::vector<std::string>& path, double goal, double near, double least) const {
  const auto along = steps(path);
  const auto now = along.size() < 3 || rows_.empty() ? std::nullopt : model(along, goal, near);
  if (!now) {
    return {};
  }
  const double dbu = double(frame_.dbu);
  const auto open = [&](size_t i, Spot at) -> std::optional<Spot> {
    const auto place = stand(*gates_.at(along[i].in.instance).cell, at);
    return place ? std::optional(center(*place, dbu)) : std::nullopt;
  };
  const auto best = straighten(*now, open, double(rows_.front().height) / dbu);
  std::vector<Shift> shifts;
  for (size_t i = 0; i < along.size() && best.gain >= least; ++i) {
    if (best.at[i] != now->gates[i].at) {
      if (const auto place = stand(*gates_.at(along[i].in.instance).cell, best.at[i])) {
        shifts.push_back({along[i].in.instance, *place});
      }
    }
  }
  return shifts;
}
}  // namespace livehd::placement
