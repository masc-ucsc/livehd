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
static Fanout_audit inspect_fanout(std::ostream* report, const fast::Bound_graph& bound, const fast::Fanout_binding& binding, fast::Engine* engine_of,
                                   const fast::Report_inputs& inputs, const Match_library& cells, uint32_t data_max, const Design_fanout_options& options) {
  Fanout_audit result;
  const auto& nl = *bound.netlist;
  const auto& types = nl.types();
  const auto gates = gates_of(types, cells);
  const auto limits = fanout_limits(bound, data_max);
  std::vector<bool> primary_clock;
  const auto roles = fanout_roles(bound, binding, cells, gates, &primary_clock);
  result.unresolved = bound.unresolved_sinks;
  Distribution checked;
  std::map<std::string, Distribution> groups;
  std::map<const hhds::Graph*, std::string> origins;
  const auto name = [&](uint32_t p) {
    const auto c = nl.cell_of(p);
    return bound.cell_node[c].is_invalid() ? std::string(bound.name(c)) : std::format("{}.{}", bound.name(c), nl.pin_type(p).name);
  };
  // Count instances once, including cells whose output has no remaining net.
  size_t buffers = 0, inverters = 0;
  for (uint32_t c = 0; report && c < nl.cells(); ++c) {
    const auto gate = gates[nl.type_of(c)];
    if (gate != fast::no_index) {
      buffers += cells.cells().is_identity(gate);
      inverters += cells.cells().is_inverter(gate);
    }
  }
  if (report) {
    *report << std::format(R"({{"schema_version":1,"stage":"mapped","buffers":{},"inverters":{},"nets":[)", buffers, inverters);
  }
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
    const bool deferred_data = options.virtual_all || inputs.virtual_data_limits
                               || (primary && (options.virtual_inputs || !inputs.virtual_input_buffer.empty()));
    const auto limit = clock ? (primary_clock[n] ? options.clock_max : options.icg_fanout) : reset && options.reset_max ? options.reset_max : limits[n];
    const bool deferred = clock ? !limit : limit && deferred_data;
    const auto budget = clock && !limit ? options.deferred_clock_max : limit;
    const auto cap = deferred ? 0u : limit;
    const auto role = clock ? (reset ? "clock+reset" : "clock") : reset ? "reset" : "data";
    const auto edge = color_fanout(bound, binding, n);
    const bool crossing = edge.remote != 0;
    // Keep the color attribution, but count every pin at the real driver
    // when the published crossing no longer needs an isolation stage.
    const bool direct = options.direct_data && !clock && !reset && !deferred && crossing && count <= cap
                        && (primary || edge.remote == 1 || options.planned_crossings
                            || !needs_tree_isolation(bound, binding, cells, gates, driver, n, options.register_ladders));
    // Nor when a placement builds its tree.
    const bool uncut = direct || (deferred && !clock && inputs.virtual_data_limits && !inputs.virtual_crossings);
    const auto topology = uncut ? Color_fanout{.source = edge.source, .local = count} : edge;
    const auto tree = count && budget >= 2 && (deferred || crossing) ? topology.plan(budget) : std::vector<Color_fanout::Level>{};
    if (crossing) {
      result.single += !edge.broadcast;
      result.broadcast += edge.broadcast;
    }
    if (deferred && !tree.empty()) {
      size_t drivers = 0;
      for (auto& stage : tree) {
        drivers += stage.drivers;
      }
      --drivers;  // the real root
      result.virtual_buffers += drivers;
      if (clock) {
        result.virtual_clock += drivers;
      } else if (reset) {
        result.virtual_reset += drivers;
      } else {
        result.virtual_data += drivers;
      }
    }
    bool sound = true;
    const auto broke = [&](const auto& say) {
      if (std::exchange(sound, false)) {
        result.broken.push_back(n);
      }
      if (result.error.empty()) {
        result.error = say();
      }
    };
    if (cap >= 2 && count > cap) {
      ++result.over;
      result.excess += count - cap;
      broke([&] {
        return std::format("{} driver '{}' (color {}, context {}) has {} loads ({} local, {} remote), limit {}", role, name(driver), edge.source.color,
                           edge.source.context, count, edge.local, edge.remote, cap);
      });
    }
    if (sound && (edge.local + edge.remote != count || (!tree.empty() && !topology.valid(budget, tree)))) {
      broke([&] {
        return std::format("invalid {} fanout tree for '{}' (color {}, context {}, {} loads, limit {})", role, name(driver), edge.source.color,
                           edge.source.context, count, budget);
      });
    }
    // Independently check the realized boundary, using actual receiver ports from the
    // binding. Multiple extracts from one port bit still consume one root slot.
    // Timed cleanup can remove a data isolator. The physical pin count above still applies across the whole hierarchy.
    if (options.color_edges && !direct && !primary && cap >= 2 && edge.remote > 1 && sound) {
      const auto buffer = [&](uint32_t pin) {
        const auto g = gates[nl.type_of(nl.cell_of(pin))];
        return g != fast::no_index && cells.cells().is_identity(g);
      };
      const bool clock_tree = clock && !sinks.empty() && std::ranges::all_of(sinks, buffer);
      if (!clock_tree && edge.broadcast && !buffer(driver)) {
        broke(
            [&] { return std::format("broadcast '{}' (color {}, context {}) lacks its driver buffer", name(driver), edge.source.color, edge.source.context); });
      } else if (!clock_tree && !edge.broadcast && !buffer(driver)) {
        // Buffer outputs are already stages of the realized distribution.
        // Their physical fanout is checked above, even at a single-color leaf.
        std::vector<uint32_t> entries;
        // A flat color lives in the module of its driver. Its loads read the driver bit itself, one more input beside the
        // ports of that module. The bit can also leave the module and come back through a port.
        const bool flat = edge.source.context == edge.destination.context;
        size_t beside = 0;
        for (const auto sink : sinks) {
          const auto s = nl.cell_of(sink);
          if (bound.cell_context[s] != edge.destination.context || bound.cell_color[s] != edge.destination.color) {
            continue;
          }
          if (auto i = binding.entry_of.find(sink); i != binding.entry_of.end()) {
            entries.push_back(i->second);
          } else {
            beside += flat;
          }
        }
        std::sort(entries.begin(), entries.end());
        if (beside > 1 || std::adjacent_find(entries.begin(), entries.end()) != entries.end()) {
          broke([&] {
            return std::format("driver '{}' presents multiple loads on one input bit of color {} (context {})", name(driver), edge.destination.color,
                               edge.destination.context);
          });
        }
      }
    }
    if (!report) {
      continue;
    }
    auto& out = *report;
    const auto id = name(driver);
    const bool native_reg = source != binding.sources.end() && !primary && graph_util::type_op_of(source->second.pin.get_master_node()) == Ntype_op::Flop;
    std::string_view kind = native_reg                                                  ? "register"
                            : primary                                                   ? "input"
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
    groups[std::format("{}/{}/{}", role, kind, crossing ? "crossing" : "local")].add(id, count, cap);
    if (cap >= 2) {
      checked.add(id, count, cap);
    }
    if (!first) {
      out << ',';
    }
    first = false;
    // BSYN can defer the whole design while timing only the nets that actually need a tree.
    // Keep the timing report's virtual bit distinct from ownership of the pending realization.
    const bool modeled = !clock && engine_of && inputs.virtual_data_limits ? engine_of->timed_as_tree(n) : deferred;
    out << std::format(R"({{"driver":{},"type":{},"kind":"{}","role":"{}","color":{},"crossing":{},"limit":{},"origin":"{}","virtual":{},"loads":{})",
                       quote(id), quote(cell.name), kind, role, bound.cell_color[c], crossing, limit, origin, modeled, count);
    if (crossing || deferred) {
      out << std::format(R"(,"context":{},"local":{},"remote":{},"boundary":"{}","budget":{},"levels":[)", edge.source.context, edge.local, edge.remote,
                         uncut             ? "direct"
                         : edge.broadcast  ? "driver"
                         : edge.remote > 1 ? "sink"
                                           : "direct",
                         budget);
      for (const auto& level : tree) {
        out << std::format(R"({}{{"color":{},"context":{},"drivers":{},"loads":{}}})", &level == &tree.front() ? "" : ",", level.owner.color,
                           level.owner.context, level.drivers, level.loads);
      }
      out << ']';
    }
    if (engine_of) {
      auto& engine = *engine_of;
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
      out << std::format(R"({}{{"pin":{},"color":{},"context":{},"clock":{},"cap_ff":{}}})", sink == sinks.front() ? "" : ",", quote(name(sink)),
                         bound.cell_color[s], bound.cell_context[s], nl.pin_type(sink).clock, number(ff));
    }
    if (clocks != binding.memory_clocks.end()) {
      bool comma = !sinks.empty();
      for (const auto& pin : clocks->second) {
        out << std::format(R"({}{{"pin":{},"color":{},"context":{},"clock":true,"cap_ff":null}})", comma ? "," : "", quote(pin.pin), pin.color, pin.context);
        comma = true;
      }
    }
    out << "]}";
  }
  if (!report) {
    return result;
  }
  auto& out = *report;
  out << std::format(R"(],"color_fanout":{{"single":{},"broadcast":{},"virtual_buffers":{}}})", result.single, result.broadcast, result.virtual_buffers);
  if (engine_of) {
    // Rank paths by their capture checks. A shared driver's slack is the worst
    // across its sinks and cannot tell which endpoints a different cut slowed.
    const auto& engine = *engine_of;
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
  return result;
}

// Bind the connectivity alone.
static Fanout_audit inspect_structure(std::ostream* report, hhds::Graph& top, const fast::Report_inputs& inputs, const Match_library& cells, uint32_t data_max,
                                      const Design_fanout_options& options) {
  const auto lib = liberty::timing::parse_shared(inputs.liberty_text);
  const std::array<const liberty::timing::Library*, 1> libraries{lib.get()};
  const std::array<std::string, 1> names{"mapping"};
  const auto types = fast::Cell_types::build(libraries, names);
  fast::Fanout_binding binding;
  const auto bound = fast::bind_hier(top, types, nullptr, &binding);
  return inspect_fanout(report, bound, binding, nullptr, inputs, cells, data_max, options);
}

Fanout_audit audit_design_fanout(std::ostream& out, hhds::Graph& top, const fast::Report_inputs& inputs, const Match_library& cells, uint32_t data_max,
                                 Design_fanout_options options) {
  if (!options.timing) {
    return inspect_structure(&out, top, inputs, cells, data_max, options);
  }
  fast::Fanout_binding binding;
  fast::Synth_timing session(top, inputs, &binding);
  return inspect_fanout(&out, session.bound(), binding, &session.engine(), inputs, cells, data_max, options);
}

Fanout_audit check_design_fanout(hhds::Graph& top, const fast::Report_inputs& inputs, const Match_library& cells, uint32_t data_max,
                                 Design_fanout_options options) {
  return inspect_structure(nullptr, top, inputs, cells, data_max, options);
}

Fanout_audit check_design_fanout(const fast::Bound_graph& bound, const fast::Fanout_binding& binding, const fast::Report_inputs& inputs,
                                 const Match_library& cells, uint32_t data_max, const Design_fanout_options& options) {
  return inspect_fanout(nullptr, bound, binding, nullptr, inputs, cells, data_max, options);
}
}  // namespace livehd::tmap
