// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_trial_timer.hpp"

#include <algorithm>
#include <span>
#include <unordered_map>

#include "inou/lefdef/mapped_graph.hpp"

namespace livehd::placement {
using timing::fast::no_index;

Clock_trial_timer::Clock_trial_timer(std::unique_ptr<timing::fast::Physical_ranker> timer, const physical::Technology& tech, const Net_wire_rc& wire_rc,
                                     const Clock_rc_estimator& estimate, bool keep_wires)
    : timer_(std::move(timer)), tech_(tech), wire_rc_(wire_rc), estimate_(estimate), keep_wires_(keep_wires) {
  timer_->propagate_clocks();
}

std::unique_ptr<Clock_trial_timer> Clock_trial_timer::twin() const {
  auto other = std::make_unique<Clock_trial_timer>(timer_->twin(), tech_, wire_rc_, estimate_, keep_wires_);
  other->instances_ = instances_;
  other->ports_ = ports_;
  other->wires_ = wires_;
  other->coupled_ = coupled_;
  other->fallbacks_ = fallbacks_;
  other->branch_models_ = branch_models_;
  return other;
}

size_t Clock_trial_timer::evaluate(const physical::Floorplan& floorplan, const std::map<std::string, Wire_rc>& branch_rc) {
  graph_.reset();  // the graph of the last layout goes before the next one comes
  library_ = std::make_unique<hhds::GraphLibrary>();
  graph_ = physical::mapped_graph(*library_, floorplan, tech_, nullptr, true);
  size_t kept = 0;
  timer_->evaluate_wires(graph_, [&](timing::fast::Wire_model& wires) { kept = fill_wires(floorplan, branch_rc, wires); });
  return kept;
}

Pin_label Clock_trial_timer::label(uint32_t pin) {
  const auto& cells = netlist();
  const auto cell = cells.cell_of(pin), type = cells.type_of(cell);
  if (type == timing::fast::Cell_types::input_port_type || type == timing::fast::Cell_types::output_port_type) {
    return {cell_name_[cell]};
  }
  const auto id = cells.types().type(type).first_pin + cells.local_of(pin);
  if (id >= pin_name_.size()) {
    pin_name_.resize(id + 1);
  }
  auto& name = pin_name_[id];
  if (name.empty()) {
    name = Name(cells.pin_type(pin).name);
  }
  return {cell_name_[cell], name};
}

// Where the instances and ports of a layout are, and their cells in its netlist.
void Clock_trial_timer::locate(const physical::Floorplan& floorplan) {
  const auto put = [](Site& site, const Name& master, const Ann_place& place) {
    if (!site.version || site.master != master || site.place != place) {
      site = {master, place, site.version + 1};
    }
    site.cell = no_index;
  };
  for (const auto& cell : floorplan.components) {
    put(instances_[cell.name], cell.macro, cell.place);
  }
  for (const auto& port : floorplan.terminals) {
    Ann_place place;
    place.x = port.x;
    place.y = port.y;
    place.status = port.status;
    put(ports_[port.name], port.direction, place);
  }
  const auto& bound = *timer_->bound();
  cell_name_.assign(bound.netlist->cells(), {});
  for (const auto& port : bound.netlist->ports()) {
    cell_name_[port.cell] = port.name;
    ports_[port.name].cell = port.cell;
  }
  for (uint32_t cell = 0; cell < cell_name_.size(); ++cell) {
    if (bound.cell_node[cell].is_valid()) {
      cell_name_[cell] = bound.name(cell);
      instances_[cell_name_[cell]].cell = cell;
    }
  }
}

const Clock_trial_timer::Site* Clock_trial_timer::site_of(const Pin_label& pin) const {
  const auto& sites = pin.bare() ? ports_ : instances_;
  const auto it = sites.find(pin.bare() ? pin.pin() : pin.instance());
  return it == sites.end() ? nullptr : &it->second;
}

size_t Clock_trial_timer::fill_wires(const physical::Floorplan& floorplan, const std::map<std::string, Wire_rc>& branch_rc, timing::fast::Wire_model& wires) {
  locate(floorplan);
  const auto& cells = netlist();
  std::unordered_map<Pin_label, const Wire_rc*> branch_model;
  for (const auto& [driver, model] : branch_rc) {
    auto it = std::ranges::find_if(branch_models_, [&](const auto& known) { return *known == model; });
    if (it == branch_models_.end()) {
      it = branch_models_.insert(it, std::make_shared<const Wire_rc>(model));
    }
    branch_model.emplace(driver, it->get());
  }
  const auto model_of = [&](const physical::Net& net, const Pin_label& driver) {
    const auto it = branch_model.find(driver);
    return it == branch_model.end() ? &net_wire_rc(floorplan, net, wire_rc_) : it->second;
  };
  const auto pin_of
      = [&](const Site& site, uint32_t local) { return site.cell == no_index || local == no_index ? no_index : cells.first_pin(site.cell) + local; };
  std::vector<uint32_t> pins;  // of the nets that keep their wires, by the nodes of these
  const auto unchanged = [&](const physical::Net& net, const Net_wire& wire) {
    if (net.connections.size() != wire.pins.size()) {
      return false;
    }
    const auto first = pins.size();
    pins.resize(first + wire.nodes, no_index);
    for (size_t i = 0; i < wire.pins.size(); ++i) {
      const auto& [label, version, local, node] = wire.pins[i];
      if (label != Pin_label(net.connections[i].instance, net.connections[i].pin)) {
        return false;
      }
      const auto* site = site_of(label);
      if (!site || site->version != version) {
        return false;
      }
      pins[first + node] = pin_of(*site, local);
    }
    return wire.model == model_of(net, wire.pins[wire.driver].label);
  };
  std::vector<const Net_wire*> kept;
  std::vector<size_t> changed;
  size_t coupled = 0;
  bool together = false;  // the coupled nets all get new wires
  for (size_t i = 0; i < floorplan.nets.size(); ++i) {
    const auto& net = floorplan.nets[i];
    if (!has_placed_wire(net)) {
      continue;
    }
    const bool couples = estimate_ && net.use != "CLOCK";
    coupled += couples;
    const auto first = pins.size();
    if (const auto it = wires_.find(net.name); it != wires_.end() && it->second.coupled == couples && unchanged(net, it->second)) {
      kept.push_back(&it->second);
    } else {
      pins.resize(first);
      changed.push_back(i);
      together |= couples;
    }
  }
  if (together || coupled != coupled_) {
    kept.clear();
    changed.clear();
    for (size_t i = 0; i < floorplan.nets.size(); ++i) {
      if (has_placed_wire(floorplan.nets[i])) {
        changed.push_back(i);
      }
    }
    together = true;
  }
  const auto install = [&](std::span<const uint32_t> nodes, uint32_t driver, const timing::fast::Net_solver::Solved& solved) {
    if (driver != no_index && cells.net_of(driver) != no_index && !solved.cap.empty()) {
      timing::fast::set_wire(wires, cells, nodes, driver, solved);
    }
  };
  size_t first = 0;
  for (const auto* wire : kept) {
    const auto nodes = std::span(pins).subspan(first, wire->nodes);
    install(nodes, nodes[wire->pins[wire->driver].node], wire->solved);
    first += nodes.size();
  }
  const auto [rc, fallbacks]
      = together ? estimate_(floorplan, branch_rc)
                 : Clock_rc_estimate{estimate_floorplan_rc(floorplan, tech_, wire_rc_, branch_rc, std::span<const size_t>(changed)), fallbacks_};
  coupled_ = coupled;
  fallbacks_ = fallbacks;
  for (size_t n = 0; n < rc.nets.size(); ++n) {
    const auto& net = rc.nets[n];
    Net_wire wire{};
    uint32_t root = no_index;
    pins.clear();
    for (uint32_t i = 0; i < net.nodes.size(); ++i) {
      const auto& label = net.nodes[i].pin;
      const auto* site = label.empty() ? nullptr : site_of(label);
      const auto local = !site || site->cell == no_index ? no_index : label.bare() ? 0 : cells.types().find_pin(cells.type_of(site->cell), label.pin().view());
      pins.push_back(site ? pin_of(*site, local) : no_index);
      if (!label.empty()) {
        if (label == net.driver) {
          root = i;
        }
        wire.pins.push_back({label, site ? site->version : 0, local, i});
        wire.nodes = i + 1;
      }
    }
    const auto driver = root == no_index ? no_index : pins[root];
    if (driver != no_index && cells.net_of(driver) != no_index && !solver_.solve(cells, net, pins, root, driver, wire.solved)) {
      wire.solved = {};
    }
    install(pins, driver, wire.solved);
    if (keep_wires_ && n < changed.size()) {
      const auto& placed = floorplan.nets[changed[n]];
      // A joined worker tree can start at a receiver and contain
      // unlabeled junctions between pins. Validate future layouts in
      // DEF order while reinstalling delays in RC node order.
      const auto label_of = [](const auto& c) { return Pin_label(c.instance, c.pin); };
      if (root == no_index || placed.connections.size() != wire.pins.size()) {
        wires_.erase(placed.name);
        continue;
      }
      if (!std::ranges::equal(wire.pins, placed.connections, {}, &Net_wire::Pin::label, label_of)) {
        std::unordered_map<Pin_label, Net_wire::Pin> by_label;
        for (const auto& pin : wire.pins) {
          by_label.emplace(pin.label, pin);
        }
        wire.pins.clear();
        for (const auto& connection : placed.connections) {
          if (auto it = by_label.find(label_of(connection)); it != by_label.end()) {
            wire.pins.push_back(it->second);
            by_label.erase(it);
          }
        }
        if (wire.pins.size() != placed.connections.size()) {
          wires_.erase(placed.name);
          continue;
        }
      }
      wire.driver = std::ranges::find(wire.pins, root, &Net_wire::Pin::node) - wire.pins.begin();
      wire.model = model_of(placed, net.driver);
      wire.coupled = estimate_ && placed.use != "CLOCK";
      wires_.insert_or_assign(placed.name, std::move(wire));
    }
  }
  return kept.size();
}
}  // namespace livehd::placement
