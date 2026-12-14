// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <optional>
#include <ostream>

#include "design_fanout.hpp"
#include "node_util.hpp"
#include "pass/timing/bind_graph.hpp"
#include "synth_policy.hpp"

namespace livehd::tmap {
namespace {
namespace fast = timing::fast;
using synth_attr::quote;

struct Distribution {
  std::vector<size_t> loads;
  size_t excess = 0, over = 0;
  std::string worst;
  size_t peak = 0;
  void add(std::string_view name, size_t count, unsigned limit) {
    if (count > peak) {
      peak = count;
      worst = name;
    }
    if (limit >= 2 && count > limit) {
      ++over;
      excess += count - limit;
    }
    loads.push_back(count);
  }
  std::string json() {
    std::sort(loads.begin(), loads.end());
    const auto percentile = [&](size_t p) { return loads.empty() ? 0 : loads[(loads.size() * p - 1) / 100]; };
    return std::format(R"({{"nets":{},"p95":{},"p99":{},"peak":{},"worst":{},"over":{},"excess":{}}})", loads.size(), percentile(95), percentile(99), peak,
                       quote(worst), over, excess);
  }
};
std::string number(float v) { return std::isfinite(v) ? std::format("{}", v) : "null"; }
}  // namespace

// Read the actual post-edit connectivity, including the two output pins of a packed cell. Stream
// details instead of retaining copies of the hierarchical names for every pin of the design.
Fanout_audit audit_design_fanout(std::ostream& out, hhds::Graph& top, const fast::Report_inputs& inputs, const Match_library& cells, uint32_t data_max,
                                 Design_fanout_options options) {
  fast::Fanout_binding binding;
  std::optional<fast::Synth_timing> session;
  std::optional<fast::Cell_types> logic_types;
  fast::Bound_graph structural;
  if (options.timing) {
    session.emplace(top, inputs, &binding);
  } else {
    const auto lib = liberty::timing::parse(inputs.liberty_text);
    const std::array<const liberty::timing::Library*, 1> libraries{&lib};
    const std::array<std::string, 1> names{"mapping"};
    logic_types.emplace(fast::Cell_types::build(libraries, names));
    structural = fast::bind_hier(top, *logic_types, nullptr, &binding);
  }
  const auto& bound = session ? session->bound() : structural;
  const auto& nl = *bound.netlist;
  const auto& types = nl.types();
  std::vector<uint32_t> gates(types.types(), fast::no_index);
  for (uint32_t gate = 0; gate < cells.size(); ++gate) {
    if (const auto type = types.find(cells.gate(gate).name); type != fast::no_index) {
      gates[type] = gate;
    }
  }
  const auto limits = fanout_limits(bound, data_max);
  const auto roles = fanout_roles(bound, binding, cells, gates);
  Distribution checked;
  std::map<std::string, Distribution> groups;
  std::map<const hhds::Graph*, std::string> origins;
  const auto name = [&](uint32_t p) {
    const auto c = nl.cell_of(p);
    return bound.cell_node[c].is_invalid() ? std::string(bound.name(c)) : std::format("{}.{}", bound.name(c), nl.pin_type(p).name);
  };
  // Count instances once, including cells whose output has no remaining net.
  size_t buffers = 0, inverters = 0;
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    const auto gate = gates[nl.type_of(c)];
    if (gate != fast::no_index) {
      buffers += cells.cells().is_identity(gate);
      inverters += cells.cells().is_inverter(gate);
    }
  }
  out << std::format(R"({{"schema_version":1,"stage":"mapped","buffers":{},"inverters":{},"nets":[)", buffers, inverters);
  bool first = true;
  for (uint32_t n = 0; n < nl.nets(); ++n) {
    const auto driver = nl.driver_of(n);
    if (driver == fast::no_index) {
      continue;
    }
    const auto c = nl.cell_of(driver);
    const auto type = nl.type_of(c);
    const auto& cell = types.type(type);
    const auto gate = gates[type];
    const auto sinks = nl.sinks_of(n);
    const auto source = binding.sources.find(driver);
    const bool primary = source != binding.sources.end() && source->second.primary;
    const bool reset = roles[n] & attrs::signal_reset;
    const bool clock = roles[n] & attrs::signal_clock;
    const auto clocks = binding.memory_clocks.find(driver);
    const auto count = sinks.size() + (clocks == binding.memory_clocks.end() ? 0 : clocks->second.size());
    const bool memory_crossing = clocks != binding.memory_clocks.end() && std::ranges::any_of(clocks->second, [&](const auto& pin) {
      return pin.context != bound.cell_context[c] || pin.color != bound.cell_color[c];
    });
    const bool crossing = memory_crossing || std::ranges::any_of(sinks, [&](auto p) {
      const auto s = nl.cell_of(p);
      return bound.cell_context[c] != bound.cell_context[s] || bound.cell_color[c] != bound.cell_color[s];
    });
    const bool deferred_data = session && inputs.virtual_data_limits ? session->engine().timed_as_tree(n)
                                                                     : primary && (options.virtual_inputs || !inputs.virtual_input_buffer.empty());
    const bool deferred = clock ? primary || !options.icg_fanout : deferred_data;
    const auto limit = clock ? (primary ? 0u : options.icg_fanout) : reset && options.reset_max ? options.reset_max : limits[n];
    const auto id = name(driver);
    std::string_view kind = primary                                                     ? "input"
                            : cell.memory || source != binding.sources.end()            ? "memory"
                            : cell.clock_gate                                           ? "icg"
                            : cell.sequential                                           ? "register"
                            : gate != fast::no_index && cells.cells().is_identity(gate) ? "buffer"
                            : gate != fast::no_index && cells.cells().is_inverter(gate) ? "inverter"
                                                                                        : "logic";
    std::string_view origin = "design";
    if (!bound.cell_node[c].is_invalid()) {
      auto* graph = bound.cell_node[c].get_graph();
      auto [it, fresh] = origins.try_emplace(graph, "design");
      if (fresh) {
        if (auto a = graph->get_input_node().attr(attrs::synth_policy); a.has()) {
          it->second = synth_attr::get(synth_attr::read(a.get()), "_fanout_origin", "design");
        }
      }
      origin = it->second;
    }
    if (clock || (reset && options.reset_max)) {
      origin = clock ? "clock" : "reset";
    }
    const auto role = clock ? (reset ? "clock+reset" : "clock") : reset ? "reset" : "data";
    const auto cap = deferred ? 0u : limit;
    groups[std::format("{}/{}/{}", role, kind, crossing ? "crossing" : "local")].add(id, count, cap);
    if (cap >= 2) {
      checked.add(id, count, cap);
    }
    if (!first) {
      out << ',';
    }
    first = false;
    out << std::format(R"({{"driver":{},"type":{},"kind":"{}","role":"{}","color":{},"crossing":{},"limit":{},"origin":"{}","virtual":{},"loads":{})",
                       quote(id), quote(cell.name), kind, role, bound.cell_color[c], crossing, limit, origin, deferred, count);
    if (session) {
      auto& engine = session->engine();
      out << std::format(R"(,"load_ff":{},"slew_ps":{},"slack_ps":{},"electrical":{})", number(engine.net_load_ff(n, 0)),
                         number(std::max(engine.slew(driver, 0, 0), engine.slew(driver, 0, 1))), number(engine.slack(driver)),
                         engine.pin_electrical(driver).count);
    }
    out << R"(,"sinks":[)";
    for (const auto sink : sinks) {
      const auto s = nl.cell_of(sink);
      const auto st = nl.type_of(s);
      const auto local = nl.local_of(sink);
      const auto ff = std::max(types.pin_cap(st, local, 0, 0), types.pin_cap(st, local, 0, 1));
      out << std::format(R"({}{{"pin":{},"color":{},"clock":{},"cap_ff":{}}})", sink == sinks.front() ? "" : ",", quote(name(sink)), bound.cell_color[s],
                         nl.pin_type(sink).clock, number(ff));
    }
    if (clocks != binding.memory_clocks.end()) {
      bool comma = !sinks.empty();
      for (const auto& pin : clocks->second) {
        out << std::format(R"({}{{"pin":{},"color":{},"clock":true,"cap_ff":null}})", comma ? "," : "", quote(pin.pin), pin.color);
        comma = true;
      }
    }
    out << "]}";
  }
  out << ']';
  if (session) {
    // Rank paths by their capture checks. A shared driver's slack is the worst
    // across its sinks and cannot tell which endpoints a different cut slowed.
    const auto& engine = session->engine();
    out << R"(,"setup_endpoints":[)";
    bool comma = false;
    for (const auto pin : engine.endpoint_pins()) {
      out << std::format(R"({}{{"pin":{},"slack_ps":{}}})", comma ? "," : "", quote(name(pin)), number(engine.endpoint_setup_slack(pin)));
      comma = true;
    }
    out << ']';
  }
  out << std::format(R"(,"checked":{},"undriven":{},"multiple_driver":{},"unresolved":{},"opaque_cells":{},"groups":{{)", checked.json(), bound.undriven_sinks,
                     bound.multiple_driver_sinks, bound.unresolved_sinks, bound.opaque_cells);
  for (auto& [key, group] : groups) {
    out << (key == groups.begin()->first ? "" : ",") << quote(key) << ':' << group.json();
  }
  out << "}}\n";
  return {checked.over, checked.excess, bound.unresolved_sinks};
}
}  // namespace livehd::tmap
