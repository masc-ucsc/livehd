// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tree_plan.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attrs.hpp"
#include "node_util.hpp"

namespace livehd::timing::fast {
namespace {
using Stored = attrs::planned_tree_t::value_type;

// The graph pins behind the pins of the netlist.
class Graph_pins {
public:
  Graph_pins(const Bound_graph& bound, const Fanout_binding& binding) : bound_(bound), netlist_(*bound.netlist), binding_(binding) {}

  struct Driver {
    hhds::Pin_class pin;  // invalid: none that can keep something
    size_t bit = 0;
  };
  Driver driver(uint32_t pin) {
    if (const auto at = binding_.sources.find(pin); at != binding_.sources.end()) {
      return {at->second.pin, static_cast<size_t>(at->second.bit)};
    }
    const auto cell = netlist_.cell_of(pin);
    const auto& node = bound_.cell_node[cell];
    const auto port = node.is_invalid() ? none : ports(cell, node)[netlist_.local_of(pin)];
    return {port == none ? hhds::Pin_class{} : node.try_get_driver_pin(static_cast<hhds::Port_id>(port)), 0};
  }
  // Invalid for a load that cannot keep anything.
  hhds::Pin_class load(uint32_t pin) {
    const auto cell = netlist_.cell_of(pin);
    const auto& node = bound_.cell_node[cell];
    const auto port = node.is_invalid() ? none : ports(cell, node)[netlist_.local_of(pin)];
    return port == none ? hhds::Pin_class{} : node.try_get_sink_pin(static_cast<hhds::Port_id>(port));
  }

private:
  static constexpr int64_t none = -1;
  // The port of each pin of the type of this cell. None for a pin that is one bit of a port.
  const std::vector<int64_t>& ports(uint32_t cell, const hhds::Node_class& node) {
    auto& made = ports_[node.get_subnode_gid()];
    if (made.empty()) {
      const auto type = netlist_.type_of(cell);
      const auto& types = netlist_.types();
      made.assign(types.type(type).pin_count, none);
      const auto io = node.get_subnode_io();
      const auto add = [&](const auto& declarations) {
        for (const auto& declaration : declarations) {
          if (const auto local = declaration.bits <= 1 ? types.find_pin(type, declaration.name) : no_index; local != no_index) {
            made[local] = static_cast<int64_t>(declaration.port_id);
          }
        }
      };
      add(io->get_input_pin_decls());
      add(io->get_output_pin_decls());
    }
    return made;
  }

  const Bound_graph& bound_;
  const Netlist& netlist_;
  const Fanout_binding& binding_;
  absl::flat_hash_map<hhds::Gid, std::vector<int64_t>> ports_;
};

// The modules that hold the cells of this binding.
absl::flat_hash_set<hhds::Graph*> modules(const Bound_graph& bound) {
  absl::flat_hash_set<hhds::Graph*> result;
  hhds::Graph* last = nullptr;
  for (const auto& node : bound.cell_node) {
    if (!node.is_invalid() && node.get_graph() != last) {
      result.insert(last = node.get_graph());
    }
  }
  return result;
}

template <class Tag>
void clear(hhds::Graph& graph, Tag tag) {
  if (graph.has_attr(tag)) {
    graph.attr_clear(tag);
  }
}

void clear_pins(hhds::Graph& graph) {
  clear(graph, attrs::planned_tree);
  clear(graph, attrs::tree_direct);
}
}  // namespace

Tree_plan Tree_plan::of(const Engine& engine, const Netlist& netlist) {
  Tree_plan plan{std::vector<Tree_choice>(netlist.nets()), std::vector<uint8_t>(netlist.pins())};
  for (uint32_t net = 0; net < netlist.nets(); ++net) {
    if (!engine.timed_as_tree(net)) {
      continue;
    }
    plan.choice[net] = engine.tree_choice(net);
    for (const auto sink : netlist.sinks_of(net)) {
      plan.direct[sink] = engine.chosen_root_sink(sink);
    }
  }
  return plan;
}

std::optional<Tree_plan> Tree_plan::read(const hhds::Graph& top, const Bound_graph& bound, const Fanout_binding& binding) {
  if (!top.get_input_node().attr(attrs::trees_planned).has()) {
    return {};
  }
  const auto& netlist = *bound.netlist;
  Tree_plan plan{std::vector<Tree_choice>(netlist.nets()), std::vector<uint8_t>(netlist.pins())};
  Graph_pins pins(bound, binding);
  for (uint32_t net = 0; net < netlist.nets(); ++net) {
    const auto driver = netlist.driver_of(net);
    if (driver == no_index) {
      continue;
    }
    if (const auto [pin, bit] = pins.driver(driver); !pin.is_invalid()) {
      const auto attribute = pin.attr(attrs::planned_tree);
      if (const auto* stored = attribute.try_get(); stored && bit < stored->size()) {
        const auto& choice = (*stored)[bit];
        plan.choice[net] = {static_cast<Tree_root>(choice.root), choice.width, choice.spare_ps};
      }
    }
    for (const auto sink : netlist.sinks_of(net)) {
      const auto pin = pins.load(sink);
      plan.direct[sink] = !pin.is_invalid() && pin.attr(attrs::tree_direct).has();
    }
  }
  return plan;
}

void Tree_plan::store(hhds::Graph& top, const Bound_graph& bound, const Fanout_binding& binding, Engine& engine) const {
  auto graphs = modules(bound);
  graphs.insert(&top);
  for (auto* graph : graphs) {
    clear_pins(*graph);
  }
  const auto& netlist = *bound.netlist;
  // With several occurrences of a module the last one to write decides, also for a net without a tree.
  const bool shared = bound.context_paths.size() > graphs.size();
  std::vector<std::pair<float, uint32_t>> order;
  for (uint32_t net = 0; net < netlist.nets(); ++net) {
    const auto driver = netlist.driver_of(net);
    if (driver != no_index
        && (shared || choice[net] != Tree_choice{} || std::ranges::any_of(netlist.sinks_of(net), [&](auto sink) { return direct[sink] != 0; }))) {
      order.emplace_back(shared ? engine.settled_slack(driver) : 0.f, net);
    }
  }
  if (shared) {
    std::ranges::sort(order, [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
  }
  Graph_pins pins(bound, binding);
  for (const auto& [slack, net] : order) {
    if (const auto [pin, bit] = pins.driver(netlist.driver_of(net)); !pin.is_invalid()) {
      auto attribute = pin.attr(attrs::planned_tree);
      auto stored = attribute.get_or(Stored{});
      if (choice[net] != Tree_choice{} || bit < stored.size()) {
        stored.resize(std::max(stored.size(), bit + 1));
        stored[bit] = {static_cast<uint8_t>(choice[net].root), choice[net].width, choice[net].spare_ps};
        attribute.set(std::move(stored));
      }
    }
    for (const auto sink : netlist.sinks_of(net)) {
      if (!shared && !direct[sink]) {
        continue;
      }
      if (const auto load = pins.load(sink); !load.is_invalid()) {
        direct[sink] ? load.attr(attrs::tree_direct).set() : load.attr(attrs::tree_direct).del();
      }
    }
  }
  top.get_input_node().attr(attrs::trees_planned).set({});
}

void clear_tree_plan(hhds::GraphLibrary& library) {
  for (const auto gid : library.all_gids()) {
    if (const auto graph = library.get_graph(gid)) {
      clear_pins(*graph);
      clear(*graph, attrs::trees_planned);
    }
  }
}

void copy_tree_plan(hhds::GraphLibrary& from, hhds::GraphLibrary& to, std::string_view top) {
  clear_tree_plan(to);
  const auto body = [](hhds::GraphLibrary& library, std::string_view name) {
    const auto io = library.find_io(name);
    return io ? io->get_graph() : nullptr;
  };
  const auto source = body(from, top), target = body(to, top);
  if (!source || !target || !source->get_input_node().attr(attrs::trees_planned).has()) {
    return;
  }
  for (const auto gid : from.all_gids()) {
    const auto graph = from.get_graph(gid);
    if (!graph || !(graph->has_attr(attrs::planned_tree) || graph->has_attr(attrs::tree_direct))) {
      continue;
    }
    const auto copy = body(to, graph->get_name());
    if (!copy) {
      continue;
    }
    for (const auto& declaration : graph->get_io()->get_input_pin_decls()) {
      const auto pin = graph->get_input_pin(declaration.name);
      const auto stored = pin.attr(attrs::planned_tree);
      if (const auto io = copy->get_io(); stored.has() && io->has_input(declaration.name)) {
        copy->get_input_pin(declaration.name).attr(attrs::planned_tree).set(stored.get());
      }
    }
    absl::flat_hash_map<std::string_view, hhds::Node_class> named;
    for (const auto node : copy->body().nodes()) {
      if (const auto name = node.get_name(); !name.empty()) {
        named.emplace(name, node);
      }
    }
    for (const auto node : graph->body().nodes()) {
      const auto at = named.find(node.get_name());
      if (at == named.end() || graph_util::type_op_of(node) != graph_util::type_op_of(at->second)) {
        continue;
      }
      const auto& other = at->second;
      if (const auto mine = node.get_subnode_io(), its = other.get_subnode_io(); bool(mine) != bool(its) || (mine && mine->get_name() != its->get_name())) {
        continue;
      }
      for (const auto& pin : node.out_sorted_pins()) {
        if (const auto stored = pin.attr(attrs::planned_tree); stored.has()) {
          if (const auto same = other.try_get_driver_pin(pin.get_port_id()); !same.is_invalid()) {
            same.attr(attrs::planned_tree).set(stored.get());
          }
        }
      }
      for (const auto& pin : node.inp_sorted_pins()) {
        if (pin.attr(attrs::tree_direct).has()) {
          if (const auto same = other.try_get_sink_pin(pin.get_port_id()); !same.is_invalid()) {
            same.attr(attrs::tree_direct).set();
          }
        }
      }
    }
  }
  target->get_input_node().attr(attrs::trees_planned).set({});
}
}  // namespace livehd::timing::fast
