// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "placed_wire.hpp"

#include <algorithm>
#include <cmath>

namespace livehd::timing::fast {

bool Net_solver::solve(const Netlist& netlist, const physical::Rc_net& net, std::span<const uint32_t> node_pins, uint32_t root, uint32_t driver, Solved& out) {
  edges_.clear();
  for (const auto& e : net.edges) {
    edges_.push_back({e.from, e.to, static_cast<float>(e.resistance_ohm)});
  }
  node_wire_cap_.clear();
  for (const auto& node : net.nodes) {
    node_wire_cap_.push_back(static_cast<float>(node.capacitance_ff));
  }
  return solve(netlist, node_wire_cap_, edges_, node_pins, root, driver, out);
}

bool Net_solver::solve(const Netlist& netlist, std::span<const float> wire_cap, std::span<const Wire_edge> edges, std::span<const uint32_t> node_pins,
                       uint32_t root, uint32_t driver, Solved& out) {
  const auto& types = netlist.types();
  const size_t C = types.corners();
  const size_t count = wire_cap.size();
  const bool effective = types.model().effective_load;
  out.cap.assign(C, 0.f);
  out.delay.assign(count * C, 0.f);
  out.slew.assign(count * C, 0.f);
  out.near.assign(effective ? C : 0, 0.f);
  out.far_res.assign(effective ? C : 0, 0.f);
  out.spread.clear();
  std::vector<float>& cap = node_cap_;
  for (size_t k = 0; k < C; ++k) {
    cap.assign(count, 0.f);
    float sink_pins = 0;
    for (size_t i = 0; i < count; ++i) {
      float c = wire_cap[i];
      if (i < node_pins.size() && node_pins[i] != no_index) {
        const auto pin = node_pins[i];
        const auto cell = netlist.cell_of(pin);
        const float input = netlist.is_driver(pin) || pin == driver ? 0.f
                                                                    : std::max(types.pin_cap(netlist.type_of(cell), netlist.local_of(pin), k, 0),
                                                                               types.pin_cap(netlist.type_of(cell), netlist.local_of(pin), k, 1));
        c += input;
        sink_pins += input;
      }
      cap[i] = c;
    }
    if (!solver_.solve(cap, edges, root)) {
      return false;
    }
    out.cap[k] = std::max(0.f, solver_.total_cap_ff() - sink_pins);
    for (size_t i = 0; i < count; ++i) {
      out.delay[i * C + k] = solver_.delay_ps(static_cast<uint32_t>(i));
      out.slew[i * C + k] = std::sqrt(solver_.impulse_ps2(static_cast<uint32_t>(i)));
    }
    if (effective) {
      solve_pi(k, out);
      if (types.pin_ranges()) {
        solve_early(netlist, wire_cap, node_pins, driver, k, out);
      }
    }
  }
  return true;
}

// The pi model with the first three moments of the load. The third one is the sum of C * delay^2, because the resistance that two
// nodes share is the same from either of them.
void Net_solver::solve_pi(size_t corner, Solved& out) const {
  double second = 0, third = 0;
  for (size_t i = 0; i < node_cap_.size(); ++i) {
    const double delay = solver_.delay_ps(static_cast<uint32_t>(i));
    second += node_cap_[i] * delay;
    third += node_cap_[i] * delay * delay;
  }
  out.near[corner] = solver_.total_cap_ff();
  if (third > 0) {
    const double far = second * second / third;
    out.near[corner] = std::max(0.f, out.near[corner] - static_cast<float>(far));
    out.far_res[corner] = static_cast<float>(third / second / far);
  }
}

void Net_solver::solve_early(const Netlist& netlist, std::span<const float> wire_cap, std::span<const uint32_t> node_pins, uint32_t driver, size_t corner,
                             Solved& out) {
  const auto& types = netlist.types();
  const size_t C = types.corners(), count = wire_cap.size();
  least_cap_.assign(wire_cap.begin(), wire_cap.end());
  bool ranges = false;
  for (size_t i = 0; i < std::min(count, node_pins.size()); ++i) {
    const auto pin = node_pins[i];
    if (pin == no_index || pin == driver || netlist.is_driver(pin)) {
      continue;
    }
    const auto type = netlist.type_of(netlist.cell_of(pin)), local = netlist.local_of(pin);
    // The wider range of the two edges. Another capacitance of the falling edge alone is no range.
    float largest = 0, range = 0;
    for (unsigned t = 0; t < 2; ++t) {
      const float late = types.pin_cap(type, local, corner, t);
      largest = std::max(largest, late);
      range = std::max(range, late - types.pin_cap(type, local, corner, t, true));
    }
    least_cap_[i] += std::max(0.f, largest - range);
    ranges |= range > 0;
  }
  if (!ranges) {
    return;
  }
  out.spread.resize(count * C, 0.f);
  solver_.reload(least_cap_);
  for (size_t i = 0; i < count; ++i) {
    out.spread[i * C + corner] = std::max(0.f, out.delay[i * C + corner] - solver_.delay_ps(static_cast<uint32_t>(i)));
  }
}

void add_solved(Wire_model& wire, const Netlist& netlist) {
  const auto& types = netlist.types();
  if (types.model().effective_load) {
    wire.near_cap_ff.assign(netlist.nets() * types.corners(), 0.f);
    wire.far_res_kohm.assign(netlist.nets() * types.corners(), 0.f);
    wire.sink_spread_ps.assign(types.pin_ranges() ? netlist.pins() * types.corners() : 0, 0.f);
  }
}

void set_wire(Wire_model& wire, const Netlist& netlist, std::span<const uint32_t> node_pins, uint32_t driver, const Net_solver::Solved& solved) {
  const size_t C = netlist.types().corners();
  const size_t net = netlist.net_of(driver);
  for (size_t k = 0; k < C; ++k) {
    wire.net_cap_ff[net * C + k] = solved.cap[k];
    if (!wire.far_res_kohm.empty()) {
      wire.near_cap_ff[net * C + k] = solved.near[k];
      wire.far_res_kohm[net * C + k] = solved.far_res[k];
    }
  }
  for (size_t i = 0; i < node_pins.size(); ++i) {
    const auto pin = node_pins[i];
    if (pin == no_index || pin == driver) {
      continue;
    }
    if (!wire.sink_res_kohm.empty()) {
      wire.sink_res_kohm[pin] = Wire_model::from_delay;
    }
    for (size_t k = 0; k < C; ++k) {
      wire.sink_delay_ps[static_cast<size_t>(pin) * C + k] = solved.delay[i * C + k];
      wire.sink_slew_ps[static_cast<size_t>(pin) * C + k] = solved.slew[i * C + k];
      if (!wire.sink_spread_ps.empty()) {
        wire.sink_spread_ps[static_cast<size_t>(pin) * C + k] = solved.spread.empty() ? 0.f : solved.spread[i * C + k];
      }
    }
  }
}

Placed_wires::Placed_wires(const Bound_graph& bound, std::shared_ptr<const physical::Parasitics> placed)
    : bound_(bound), placed_(std::move(placed)), names_(bound) {
  const auto& netlist = *bound.netlist;
  for (const auto& port : netlist.ports()) {
    ports_.emplace(port.name, netlist.pin(port.cell, 0u));
  }
  for (const auto& rc : placed_->nets) {
    const auto driver = rc.driver.empty() ? no_index : find(rc.driver);
    if (driver == no_index || rc.nodes.empty()) {
      continue;
    }
    Net net{driver, 0, static_cast<uint32_t>(pins_.size()), static_cast<uint32_t>(rc.nodes.size()), &rc};
    for (uint32_t i = 0; i < rc.nodes.size(); ++i) {
      const auto pin = rc.nodes[i].pin.empty() ? no_index : find(rc.nodes[i].pin);
      if (pin == driver) {
        net.root = i;
      }
      pins_.push_back(pin);
    }
    nets_.push_back(net);
  }
}

uint32_t Placed_wires::find(const Pin_label& label) const {
  if (!label.bare()) {
    if (const auto cell = names_.cell(label.instance().view()); cell != no_index) {
      return bound_.netlist->pin(cell, label.pin().view());
    }
  }
  // The pin of a memory macro is a port with its whole label as the name.
  const auto port = label.bare() ? ports_.find(label.pin().view()) : ports_.find(label.str());
  return port == ports_.end() ? no_index : port->second;
}

void Placed_wires::apply(Wire_model& wire) {
  const auto& netlist = *bound_.netlist;
  Net_solver::Solved solved;
  add_solved(wire, netlist);
  for (const auto& net : nets_) {
    const auto at = netlist.net_of(net.driver);
    if (at == no_index) {
      continue;
    }
    const std::span pins(pins_.data() + net.first, net.count);
    size_t readers = 0;
    bool same = true;
    for (const auto pin : pins) {
      if (pin != no_index && pin != net.driver) {
        same &= netlist.net_of(pin) == at;
        ++readers;
      }
    }
    if (same && readers == netlist.sinks_of(at).size() && solver_.solve(netlist, *net.rc, pins, net.root, net.driver, solved)) {
      set_wire(wire, netlist, pins, net.driver, solved);
    }
  }
}

void Placed_wires::add_virtual_trees(Wire_model& wire) const {
  const auto& netlist = *bound_.netlist;
  const auto& types = netlist.types();
  Wire_model::Virtual_tree fallback;
  if (const auto& all = placed_->virtual_default; !all.master.empty()) {
    fallback = {types.find(all.master), all.fanout, true};
    wire.virtual_order = placed_->virtual_shields ? Tree_order::shield : Tree_order::balanced;
    for (const auto& name : placed_->virtual_strengths) {
      if (const auto type = types.find(name); type != no_index) {
        wire.virtual_strengths.push_back(type);
      }
    }
  } else if (placed_->virtual_roots.empty()) {
    return;
  }
  wire.net_virtual.assign(netlist.nets(), fallback);
  for (const auto& [label, root] : placed_->virtual_roots) {
    const auto pin = find(Pin_label(label));
    const auto net = pin == no_index || !netlist.is_driver(pin) ? no_index : netlist.net_of(pin);
    if (net != no_index) {
      const auto master = types.find(root.master);
      wire.net_virtual[net] = {master == no_index ? fallback.buffer_type : master, root.fanout, fallback.allow_repeaters};
    }
  }
}

std::vector<uint32_t> Placed_wires::cut_pins() const {
  std::vector<uint32_t> pins;
  for (const auto& label : placed_->timing_cuts) {
    if (const auto pin = find(Pin_label(label)); pin != no_index) {
      pins.push_back(pin);
    }
  }
  return pins;
}

}  // namespace livehd::timing::fast
