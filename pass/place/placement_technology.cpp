// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "placement_technology.hpp"

#include <array>
#include <cmath>
#include <fstream>
#include <set>
#include <stdexcept>

#include "diag.hpp"
#include "hash_util.hpp"
#include "pass/liberty/timing_model.hpp"
#include "pass/route/route_tech.hpp"
#include "place.hpp"
#include "rcx.hpp"

namespace livehd::placement {
std::optional<double> plan_load_limit_ff(const liberty::timing::Pin& output) {
  auto limit = output.max_capacitance_ff;
  if (!output.max_transition_ps || *output.max_transition_ps <= 0) {
    return limit;
  }
  // Leave a quarter of the transition budget for wire detours. Project the
  // NLDM tables once per library pin, outside the route and tree searches.
  const double target = .75 * *output.max_transition_ps;
  for (const auto& arc : output.arcs) {
    if (!arc.unsupported.empty()) {
      continue;
    }
    for (const auto& table : arc.slew) {
      if (!table) {
        continue;
      }
      const auto slice = table->output_load_slice({.input_slew_ps = .25 * *output.max_transition_ps});
      for (size_t i = 1; i < slice.x.size(); ++i) {
        const double lo = slice.values[i - 1], hi = slice.values[i];
        if (hi < target && i + 1 != slice.x.size()) {
          continue;
        }
        // As in Table::lookup, use the last segment for extrapolation.
        if (hi > lo) {
          const double load = std::lerp(slice.x[i - 1], slice.x[i], (target - lo) / (hi - lo));
          if (load > 0 && (!limit || load < *limit)) {
            limit = load;
          }
        }
        break;
      }
    }
  }
  return limit;
}

std::string clock_cell_refusal(const physical::Technology& tech, const routing::Row_pin_access& access, const std::string& name,
                               std::span<const std::string_view> pins) {
  const auto master = tech.macros.find(name);
  if (master == tech.macros.end() || !master->second.klass.starts_with("CORE") || master->second.width <= 0 || master->second.height <= 0) {
    return "missing LEF CORE master";
  }
  const auto& macro = master->second;
  for (auto pin : pins) {
    const auto port = macro.pins.find(std::string(pin));
    const std::string_view wanted = pin == pins.front() ? "OUTPUT" : "INPUT";
    // A pin without a DIRECTION statement is an input (the LEF default).
    if (port == macro.pins.end() || (port->second.direction.empty() ? std::string_view{"INPUT"} : port->second.direction) != wanted) {
      return "missing or mismatched LEF pin " + std::string(pin);
    }
    // A logical-only view may omit all metal. In a routing technology every
    // signal pin needs geometry, even if the other pins have legal landings.
    if (!tech.routing_layers.empty() && port->second.shapes.empty()) {
      return "missing LEF geometry for " + std::string(pin);
    }
  }
  return access.refusal(macro, pins);
}

std::set<std::string> physical_icgs(const physical::Technology& tech, std::span<const liberty::Icg_cell> gates, std::string_view route_layers) {
  std::set<std::string> names;
  const routing::Row_pin_access access(tech, route_layers);
  for (const auto& gate : gates) {
    const std::array<std::string_view, 4> pins{gate.out_pin, gate.clk_pin, gate.en_pin, gate.test_pin};
    const auto why = clock_cell_refusal(tech, access, gate.name, std::span(pins).first(gate.test_pin.empty() ? 3 : 4));
    if (why.empty()) {
      names.insert(gate.name);
    } else {
      diag::warn("pass.place", "icg-lef", "unsupported").msg("Skipping integrated clock gate {}: {}", gate.name, why).emit();
    }
  }
  return names;
}

Technology::Technology(const std::vector<std::string>& paths, const std::string& lib, const std::array<std::string, 2>& ties)
    : lefs(paths)
    , liberty_path(lib)
    , tie_masters(ties)
    , lef(paths.empty() ? physical::Technology{} : physical::read_lef(paths))
    , cells(lib, {ties[0], ties[1]}) {
  for (auto& cell : std::array{std::span(cells.combinational), std::span(cells.clock_only)} | std::views::join) {
    if (cell.inputs.size() == 1 && !cell.clock_buffer) {
      const auto master = lef.macros.find(cell.name);
      cell.clock_buffer = master != lef.macros.end() && master->second.clock_buffer_candidate() && liberty::cell_truth(cell) == 0xaaaaaaaaaaaaaaaaULL;
    }
  }
  if (!paths.empty() && !cells.icgs.empty()) {
    const auto available = physical_icgs(lef, cells.icgs, {});
    std::erase_if(cells.icgs, [&](const auto& gate) { return !available.contains(gate.name); });
  }
  for (const auto& gate : cells.icgs) {
    if (const auto macro = lef.macros.find(gate.name); macro != lef.macros.end()) {
      macro->second.clock_gate = true;
    }
  }
  content_hash = hash_util::fnv1a64(cells.contents);
  for (const auto& path : paths) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
      throw std::runtime_error("cannot read " + path);
    }
    std::array<char, 65536> buffer;
    while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
      content_hash = hash_util::fnv1a64(std::string_view(buffer.data(), input.gcount()), content_hash);
    }
    if (!input.eof()) {
      throw std::runtime_error("incomplete LEF input: " + path);
    }
  }
}
std::shared_ptr<const liberty::timing::Library> Technology::clock_library(std::string extra_liberty) const {
  std::lock_guard lock(clock_library_mutex_);
  if (auto it = clock_libraries_.find(extra_liberty); it != clock_libraries_.end()) {
    return it->second;
  }
  auto parsed = std::make_shared<const liberty::timing::Library>(extra_liberty.empty() ? liberty::timing::parse(cells.contents)
                                                                                       : liberty::timing::parse(cells.contents + extra_liberty));
  clock_libraries_.emplace(std::move(extra_liberty), parsed);
  return parsed;
}

namespace {
// The input pins that clock a cell: a declared clock, the related pin of an edge arc or (for edge-triggered state) of a setup
// or hold check, and the pins that its state clocks name.
std::set<std::string> clock_inputs(const liberty::timing::Cell& cell) {
  std::set<std::string> result;
  for (const auto& [pin, port] : cell.pins) {
    if (port.clock && port.direction == "input") {
      result.insert(pin);
    }
    for (const auto& arc : port.arcs) {
      // A macro can make the clock that times its other outputs. That output pin is a source.
      if (const auto from = cell.pins.find(arc.related_pin); from != cell.pins.end() && from->second.direction == "output") {
        continue;
      }
      const bool edge = arc.type == "rising_edge" || arc.type == "falling_edge";
      const bool check = arc.type.starts_with("setup_") || arc.type.starts_with("hold_");
      if (edge || (check && cell.sequential && !cell.latch)) {
        result.insert(arc.related_pin);
      }
    }
  }
  for (const auto& expr : cell.state_clocks) {
    const auto pin = expr.substr(expr.starts_with('!') ? 1 : 0);
    if (cell.pins.contains(pin)) {
      result.insert(pin);
    }
  }
  return result;
}
}  // namespace

std::map<std::string, std::set<std::string>> Technology::macro_clock_pins(std::string extra_liberty) const {
  std::map<std::string, std::set<std::string>> result;
  const auto lib = clock_library(std::move(extra_liberty));
  for (const auto& [name, macro] : lef.macros) {
    if (!physical::hard_macro(macro)) {
      continue;
    }
    if (const auto model = lib->cells.find(name); model != lib->cells.end()) {
      if (auto pins = clock_inputs(model->second); !pins.empty()) {
        result.emplace(name, std::move(pins));
      }
    }
  }
  return result;
}

// One representative instance per used master. A clock attribute alone is
// insufficient: the timer also needs a propagation arc or a sampling check.
void Technology::check_clock_sinks(const std::map<std::string, std::string>& instances, std::string extra_liberty) const {
  const auto lib = clock_library(std::move(extra_liberty));
  std::set<std::string> buffers;
  for (const auto& cell : cells.clock_models()) {
    if (cell.clock_buffer) {
      buffers.insert(cell.name);
    }
  }
  for (const auto& [name, instance] : instances) {
    const auto macro = lef.macros.find(name);
    const auto model = lib->cells.find(name);
    const auto fail = [&](const std::string& reason) { throw std::invalid_argument("clock sink " + instance + " (" + name + "): " + reason); };
    std::set<std::string> clocks, characterized;
    if (macro != lef.macros.end()) {
      for (const auto& [pin, port] : macro->second.pins) {
        if (port.use == "CLOCK" && port.direction == "INPUT") {
          clocks.insert(pin);
        }
      }
    }
    if (model != lib->cells.end()) {
      const auto& cell = model->second;
      clocks.merge(clock_inputs(cell));
      for (const auto& [pin, port] : cell.pins) {
        for (const auto& arc : port.arcs) {
          const bool edge = arc.type == "rising_edge" || arc.type == "falling_edge";
          const bool check = arc.type.starts_with("setup_") || arc.type.starts_with("hold_");
          // A dedicated clock buffer can mark its input as a clock. Its propagation arc is combinational.
          const bool buffer = port.direction == "output" && arc.type.starts_with("combinational") && buffers.contains(name);
          if (((edge || cell.clock_gate || buffer) && (arc.delay[0] || arc.delay[1])) || (check && (arc.constraint[0] || arc.constraint[1]))) {
            characterized.insert(arc.related_pin);
          }
        }
      }
      if (clocks.empty() && cell.sequential && !cell.latch && !cell.memory) {
        fail("no characterized Liberty clock pin");
      }
    }
    for (const auto& pin : clocks) {
      if (macro == lef.macros.end()) {
        fail("missing LEF master");
      }
      const auto port = macro->second.pins.find(pin);
      if (port == macro->second.pins.end() || port->second.direction != "INPUT" || port->second.shapes.empty()) {
        fail("missing LEF clock input or geometry for " + pin);
      }
      if (model == lib->cells.end() || !model->second.pins.contains(pin) || model->second.pins.at(pin).direction != "input" || !characterized.contains(pin)) {
        fail("missing characterized Liberty clock pin " + pin);
      }
    }
  }
}

Net_wire_rc Options::net_wire(const physical::Technology& tech) const { return net_wire(tech, {}); }

Net_wire_rc Options::net_wire(const physical::Technology& tech, const Clock_wire_context& context) const {
  auto wire = technology_net_wire_rc(tech, liberty, tech_rc_file, resistance_ohm_um, capacitance_ff_um, rc_pessimism, technology().cells.contents,
                                     clock_rc_layers(), context);
  if (rcx_rules) {
    rcx_rules->calibrate(wire.signal, std::sqrt(rc_pessimism));
  }
  return wire;
}

Wire_rc Options::signal_wire(const physical::Technology& tech) const {
  auto wire = technology_wire_rc(tech, liberty, tech_rc_file, resistance_ohm_um, capacitance_ff_um, rc_pessimism, technology().cells.contents);
  if (rcx_rules) {
    rcx_rules->calibrate(wire, std::sqrt(rc_pessimism));
  }
  return wire;
}

rcx::Early_rc Options::placement_rcx(const Wire_rc& signal) const {
  rcx::Early_rc model;
  model.wire = signal;
  model.rules = rcx_rules.get();
  model.cap_scale = std::sqrt(rc_pessimism);
  if (capacitance_ff_um < 0) {
    model.layers = technology_route_rc(technology().lef, liberty, tech_rc_file);
  }
  if (clock_coupling) {
    static_cast<Wire_coupling&>(model.layers) = *clock_coupling;
  }
  return model;
}

Prects_library Options::library_roles() const {
  auto roles = prects_library(technology().cells, control_ports);
  add_clock_pins(roles, macro_clock_pins);
  return roles;
}

const Technology& Options::technology() const {
  if (!technology_cache || technology_cache->lefs != lefs || technology_cache->liberty_path != liberty || technology_cache->tie_masters != tie_masters) {
    technology_cache = std::make_shared<const Technology>(lefs, liberty, tie_masters);
  }
  return *technology_cache;
}
}  // namespace livehd::placement
