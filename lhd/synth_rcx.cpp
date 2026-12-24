// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "synth_rcx.hpp"

#include <algorithm>
#include <format>
#include <map>

#include "core/diag.hpp"
#include "graph/node_util.hpp"
#include "inou/cgen/cgen_verilog.hpp"
#include "pass/liberty/timing_model.hpp"
#include "pass/timing/bind_graph.hpp"
#include "pass/timing/report.hpp"
#include "synth/ware/identity.hpp"

namespace livehd::rcx {
namespace {
std::string identifier(const std::string& s) {
  if (!s.starts_with('\\')) {
    return s;
  }
  return s.substr(1, s.find_last_not_of(" "));
}

// Run only the declaration phase, once per definition. A sink encountered
// before its source can own the name, as can an existing port or instance.
class Names {
  std::map<hhds::Graph*, Cgen_verilog::Declarations> definitions;
  const Cgen_verilog::Declarations& names(const hhds::Node_class& node) {
    auto* graph = node.get_graph();
    auto [it, fresh] = definitions.try_emplace(graph);
    if (fresh) {
      it->second = Cgen_verilog::declarations(graph);
    }
    return it->second;
  }

public:
  std::string instance(const hhds::Node_class& node) {
    const auto& ids = names(node).instances;
    if (const auto it = ids.find(node.get_class_index()); it != ids.end()) {
      return identifier(it->second);
    }
    throw std::invalid_argument(std::format("missing Verilog instance for {} node {}", node.get_graph()->get_name(), node.get_debug_nid()));
  }
  std::string wire(const hhds::Node_class& node, hhds::Port_id port) {
    const auto& ids = names(node).wires;
    if (const auto it = ids.find(node.get_driver_pin(port).get_class_index()); it != ids.end()) {
      return identifier(it->second);
    }
    throw std::invalid_argument(std::format("missing Verilog wire for {} port {}", instance(node), port));
  }
};
}  // namespace

Snapshot synthesis(hhds::Graph& top, std::string_view liberty_text, const physical::Unplaced_wire& estimate, const bsyn::Wire_profile& profile) {
  using namespace timing::fast;
  Snapshot snapshot;
  Names names;
  const auto library = liberty::timing::parse(liberty_text);
  const auto types = Cell_types::build(std::array{&library}, std::array{std::string("setup")});
  Output_aliases aliases;
  const auto bound = bind_hier(top, types, nullptr, nullptr, nullptr, &aliases);
  const auto& nl = *bound.netlist;
  // Timing elides transparent wrappers. SPEF must follow the hierarchy
  // of the mapped Verilog, including Cgen's anonymous region instances.
  std::vector<std::string> prefixes(bound.context_paths.size());
  const bool report_color = diag::enabled("synth.rcx", "rcx-color");
  std::vector<std::string> physical_prefix(report_color ? prefixes.size() : 0);
  std::vector<int> owner(physical_prefix.size());
  for (size_t ctx = 1; ctx < prefixes.size(); ++ctx) {
    for (const auto& step : bound.context_paths[ctx]) {
      const auto graph = top.get_io()->get_library()->get_graph(step.site_gid);
      const auto instance = graph->get_node(hhds::Class_index{step.site_value});
      prefixes[ctx] += names.instance(instance) + "/";
      if (report_color) {
        physical_prefix[ctx] += graph_util::physical_instance_prefix(instance);
        // Nested mapped regions can reuse a local color number. Use the
        // outermost nonzero owner for comparisons across the whole design.
        if (!owner[ctx]) {
          owner[ctx] = graph_util::node_color_of(instance.get_subnode_io()->get_graph()->get_input_node());
        }
      }
    }
  }
  for (uint32_t cell = 0; cell < nl.cells(); ++cell) {
    if (!bound.cell_node[cell].is_invalid()) {
      const auto& node = bound.cell_node[cell];
      auto instance = prefixes[bound.cell_context[cell]] + names.instance(node);
      if (report_color) {
        const auto ctx = bound.cell_context[cell];
        const auto region = node.attr(attrs::synth_region_id).get_or(node.get_graph()->get_input_node().attr(attrs::synth_region_id).get_or(0));
        diag::info("synth.rcx", "rcx-color", "time")
            .msg("{}", instance)
            .attr("physical", physical_prefix[ctx] + graph_util::default_instance_name(node))
            .attr("region", std::to_string(region))
            .attr("color", std::to_string(owner[ctx] ? owner[ctx] : bound.cell_color[cell]))
            .emit();
      }
      snapshot.verilog_instances.emplace(bound.name(cell), std::move(instance));
    }
  }
  std::map<uint32_t, std::string> ports;
  for (const auto& port : nl.ports()) {
    ports.emplace(port.cell, port.name);
  }
  const auto label = [&](uint32_t pin) {
    const auto cell = nl.cell_of(pin);
    if (bound.cell_node[cell].is_invalid()) {
      return ports.at(cell);
    }
    return std::format("{}:{}", bound.name(cell), nl.pin_type(pin).name);
  };
  visit_wire_lengths(nl, estimate, [&](uint32_t index, double length) {
    const auto driver = nl.driver_of(index);
    const auto cell = nl.cell_of(driver);
    const auto source = label(driver);
    auto name = source;
    std::vector<std::string> sinks;
    if (const auto& node = bound.cell_node[cell]; !node.is_invalid()) {
      const std::string_view pin = nl.pin_type(driver).name;
      const auto io = node.get_subnode_io();
      for (const auto& decl : io->get_output_pin_decls()) {
        if (pin == decl.name || (pin.starts_with(decl.name) && pin.substr(decl.name.size()).starts_with("["))) {
          name = prefixes[bound.cell_context[cell]] + names.wire(node, decl.port_id) + std::string(pin.substr(decl.name.size()));
          break;
        }
      }
    }
    if (const auto it = aliases.find(driver); it != aliases.end()) {
      const auto& alias = it->second;
      const auto& path = bound.context_paths[alias.context];
      // A pass-through output can alias a buffer in its parent scope.
      if (bound.cell_node[cell].is_valid() && path.size() <= bound.context_paths[bound.cell_context[cell]].size() + 1) {
        const auto graph = top.get_io()->get_library()->get_graph(path.back().site_gid);
        const auto instance = graph->get_node(hhds::Class_index{path.back().site_value});
        const auto& prefix = prefixes[alias.context];
        name = prefix.substr(0, prefix.size() - names.instance(instance).size() - 1) + names.wire(instance, alias.port);
        if (alias.width > 1) {
          name += std::format("[{}]", alias.bit);
        }
      }
    }
    for (const auto sink : nl.sinks_of(index)) {
      sinks.push_back(label(sink));
    }
    if (estimate.fanout_um.empty()) {
      // The density estimate assumes ideal sharing. Budget the unshared
      // fraction once per expected turn, capped at one extra tree. An
      // explicit wire-length table already includes its own detours.
      length *= 1 + std::clamp((1 - profile.fit.k_other) * profile.fit.turn_stacks(sinks.size()), 0., 1.);
    }
    // Only the generator owns both ends of a local wire. A wrapper net,
    // inserted buffer, or another occurrence of the same definition breaks locality.
    const auto& node = bound.cell_node[cell];
    if (!profile.ware_stretch.empty() && node.is_valid() && node.attr(attrs::ware_slot).has() && std::ranges::all_of(nl.sinks_of(index), [&](auto sink) {
          const auto dest = nl.cell_of(sink);
          return bound.cell_context[dest] == bound.cell_context[cell] && bound.cell_node[dest].is_valid() && bound.cell_node[dest].attr(attrs::ware_slot).has();
        })) {
      const auto instance = graph_util::default_instance_name(node);
      const auto id = ware::identify(instance);
      std::string role = id ? std::string(id->role) : instance.starts_with("_mem[") ? "storage" : "";
      if (role.starts_with("rd")) {
        role = "rd";
      }
      if (sinks.size() > 1) {
        role += "_multi";
      }
      if (auto it = profile.ware_stretch.find(role); it != profile.ware_stretch.end()) {
        length *= it->second;
      }
    }
    snapshot.nets.push_back({std::move(name), predict(profile.fit, length, source, sinks)});
  }, bound.cell_context, bound.context_share);
  return snapshot;
}
}  // namespace livehd::rcx
