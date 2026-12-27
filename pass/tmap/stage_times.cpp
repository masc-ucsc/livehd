// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "stage_times.hpp"

namespace livehd::tmap {
namespace {
namespace fast = timing::fast;
constexpr uint32_t kNone = fast::no_index;
constexpr float kInf = std::numeric_limits<float>::infinity();
}  // namespace

std::vector<Strength> buffer_strengths(const fast::Cell_types& types, const Match_library& cells) {
  std::vector<Strength> all;
  if (!cells.buffer()) {
    return all;
  }
  for (const auto gate : cells.sizes(*cells.buffer())) {
    const auto& ports = cells.cells().type(gate);
    const auto type = types.find(cells.gate(gate).name);
    const auto in = type == kNone ? kNone : types.find_pin(type, ports.inputs.front()), out = type == kNone ? kNone : types.find_pin(type, ports.output);
    if (in == kNone || out == kNone || cells.gate(gate).arcs[0].delay.empty()) {
      continue;
    }
    all.push_back({gate, type, in, out, std::max(types.pin_cap(type, in, 0, 0), types.pin_cap(type, in, 0, 1)), static_cast<float>(ports.area),
                   types.max_capacitance(type, out, 0), types.max_transition(type, in, 0)});
  }
  return all;
}

Edges Stage_times::along(Edges e, float tau_ps) const {
  for (unsigned t = 0; t < 2; ++t) {
    const auto [delay, slew] = wire_(e.slew[t], tau_ps);
    e.at[t] += delay;
    e.slew[t] = slew;
  }
  return e;
}

Edges Stage_times::through(const Strength& s, const Edges& in, float load_ff) const {
  Edges out{
      {-kInf, -kInf},
      {}
  };
  for (const auto& arc : types_.arcs_into(s.type, s.out)) {
    if (arc.kind != fast::Arc_kind::combinational) {
      continue;
    }
    for (unsigned t = 0; t < 2; ++t) {
      const auto from = arc.sense == fast::Sense::negative ? 1 - t : t;
      const auto delay = types_.table(arc, 0, 0, t), slew = types_.table(arc, 0, 1, t);
      if (delay != kNone && slew != kNone) {
        const fast::Query q{in.slew[from], load_ff};
        out.at[t] = std::max(out.at[t], in.at[from] + types_.lookup(delay, q));
        out.slew[t] = std::max(out.slew[t], types_.lookup(slew, q));
      }
    }
  }
  return out;
}

Net_driver::Net_driver(const fast::Engine& engine, const fast::Netlist& netlist, uint32_t pin)
    : engine_(engine)
    , types_(netlist.types())
    , cell_(netlist.cell_of(pin))
    , port_(netlist.type_of(cell_) == fast::Cell_types::input_port_type)
    , load_(engine.net_load_ff(netlist.net_of(pin), 0))
    , max_load_(port_ ? kInf : types_.max_capacitance(netlist.type_of(cell_), netlist.local_of(pin), 0)) {
  for (unsigned t = 0; t < 2; ++t) {
    now_.at[t] = engine.arrival(pin, 0, t);
    now_.slew[t] = engine.slew(pin, 0, t);
  }
  if (port_) {
    return;
  }
  std::array<float, 2> slowest{-kInf, -kInf};
  for (const auto& arc : types_.arcs_into(netlist.type_of(cell_), netlist.local_of(pin))) {
    if (arc.kind != fast::Arc_kind::combinational && arc.kind != fast::Arc_kind::launch) {
      continue;
    }
    const auto from = netlist.pin(cell_, arc.from);
    const auto slew = std::max(engine.slew(from, 0, 0), engine.slew(from, 0, 1));
    for (unsigned t = 0; t < 2; ++t) {
      const auto delay = types_.table(arc, 0, 0, t), out = types_.table(arc, 0, 1, t);
      if (delay == kNone || out == kNone) {
        continue;
      }
      if (const auto value = types_.lookup(delay, {slew, load_}); value > slowest[t]) {
        slowest[t] = value;
        arcs_[t] = {delay, out, slew, value};
      }
    }
  }
}

Edges Net_driver::with(float load_ff) const {
  auto e = now_;
  if (port_) {
    const auto relief = engine_.input_relief_ps(cell_, load_ - load_ff);
    e.at[0] -= relief;
    e.at[1] -= relief;
    return e;
  }
  for (unsigned t = 0; t < 2; ++t) {
    if (const auto& arc = arcs_[t]; arc.delay != kNone) {
      e.at[t] += types_.lookup(arc.delay, {arc.slew, load_ff}) - arc.now;
      e.slew[t] = types_.lookup(arc.out, {arc.slew, load_ff});
    }
  }
  return e;
}

float pin_load(const fast::Engine& engine, const fast::Netlist& netlist, uint32_t pin) {
  const auto cell = netlist.cell_of(pin), type = netlist.type_of(cell), local = netlist.local_of(pin);
  return type == fast::Cell_types::output_port_type ? engine.output_load_ff(cell)
                                                    : std::max(netlist.types().pin_cap(type, local, 0, 0), netlist.types().pin_cap(type, local, 0, 1));
}

float pin_max_slew(const fast::Netlist& netlist, uint32_t pin) {
  return netlist.types().max_transition(netlist.type_of(netlist.cell_of(pin)), netlist.local_of(pin), 0);
}

bool beyond_limits(const fast::Engine& engine, const fast::Netlist& netlist, uint32_t net) {
  const auto driver = netlist.driver_of(net);
  return engine.net_load_ff(net, 0) > netlist.types().max_capacitance(netlist.type_of(netlist.cell_of(driver)), netlist.local_of(driver), 0)
         || std::ranges::any_of(netlist.sinks_of(net),
                                [&](uint32_t s) { return std::max(engine.slew(s, 0, 0), engine.slew(s, 0, 1)) > pin_max_slew(netlist, s); });
}

}  // namespace livehd::tmap
