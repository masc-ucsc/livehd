// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cross_wires.hpp"

#include <algorithm>
#include <map>
#include <utility>

#include "cell.hpp"
#include "graph_library_singleton.hpp"
#include "node_util.hpp"

namespace livehd::bsyn {
namespace gu = graph_util;

namespace {
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
using Instances = std::map<std::string, Node, std::less<>>;

std::optional<Instances> instances_of(hhds::Graph& graph, const Cross_wires::Names& children) {
  Instances result;
  for (const auto node : graph.body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Sub && node.get_subnode_io() && children.contains(node.get_subnode_io()->get_name())
        && (node.get_name().empty() || node.is_loop_subnode() || !result.emplace(node.get_name(), node).second)) {
      return {};
    }
  }
  return result;
}

Pin driver_of(const Node& node, hhds::Port_id port) {
  const auto sink = node.try_get_sink_pin(port);
  return sink.is_valid() && sink.get_driver_pins().size() == 1 ? sink.get_driver_pin() : Pin{};
}

// The children whose inputs alone read this pin, as the name of each with its port. None: something else reads it.
std::optional<std::set<std::pair<std::string, hhds::Port_id>>> private_readers(const Pin& pin, const Instances& instances) {
  std::set<std::pair<std::string, hhds::Port_id>> readers;
  if (pin.is_valid()) {
    for (const auto& edge : pin.out_edges()) {
      const auto node = edge.sink.get_master_node();
      const auto child = instances.find(node.get_name());
      if (child == instances.end() || child->second != node) {
        return {};
      }
      readers.emplace(node.get_name(), edge.sink.get_port_id());
    }
  }
  return readers;
}
}  // namespace

std::optional<Cross_wires> Cross_wires::find(hhds::Graph& now_graph, hhds::Graph& mapped_graph, hhds::Graph& finished_graph, const Names& children,
                                             const Cell_functions& functions) {
  const auto now = instances_of(now_graph, children), mapped = instances_of(mapped_graph, children), finished = instances_of(finished_graph, children);
  const auto child_of = [](const auto& instance) { return std::pair(instance.first, std::string(instance.second.get_subnode_io()->get_name())); };
  if (!now || !mapped || !finished || !std::ranges::equal(*now, *mapped, {}, child_of, child_of)
      || !std::ranges::equal(*now, *finished, {}, child_of, child_of)) {
    return {};
  }
  Gate_view now_view(now_graph, functions), mapped_view(mapped_graph, functions), finished_view(finished_graph, functions);
  // The net behind the trees in front of a pin.
  const auto source = [&](Pin pin) -> Pin {
    bool inverted = false;
    for (auto gate = finished_view.gate_of(pin); gate != no_net; gate = finished_view.gate_of(pin)) {
      const auto inverts = functions.inverts(finished_view.gates[gate].function);
      if (!inverts) {
        return {};
      }
      inverted ^= *inverts;
      pin = finished_view.nets[finished_view.gates[gate].inputs.front()].pin;
    }
    return inverted ? Pin{} : pin;
  };
  Cross_wires result;
  for (const auto& [name, node] : *now) {
    const auto &before = mapped->at(name), &after = finished->at(name);
    const auto io = node.get_subnode_io(), edited = after.get_subnode_io();
    if (!same_ports(*io, *before.get_subnode_io())) {
      return {};
    }
    std::map<hhds::Port_id, std::string> nets;  // by input, as the mapper connected it
    for (const auto& port : io->get_input_pin_decls()) {
      const auto here = driver_of(node, port.port_id), there = driver_of(before, port.port_id);
      if (here.is_invalid() && there.is_invalid()) {
        continue;
      }
      auto net = now_view.name_of_source(here);
      if (net.empty() || net != mapped_view.name_of_source(there)) {
        return {};
      }
      nets.emplace(port.port_id, std::move(net));
    }
    for (const auto& port : io->get_output_pin_decls()) {
      const auto had = private_readers(before.try_get_driver_pin(port.port_id), *mapped);
      if (had && !had->empty() && private_readers(node.try_get_driver_pin(port.port_id), *now) != had) {
        return {};
      }
    }
    // The ports that the edits added come behind the others.
    const auto kept = [](const auto& old, const auto& with) {
      return std::ranges::all_of(old, [&](const auto& port) {
        const auto at = std::ranges::find(with, port.name, [](const auto& p) { return p.name; });
        return at != with.end() && at->port_id == port.port_id && at->bits == port.bits && at->loop_break == port.loop_break && at->unsign == port.unsign;
      });
    };
    if (!kept(io->get_input_pin_decls(), edited->get_input_pin_decls()) || !kept(io->get_output_pin_decls(), edited->get_output_pin_decls())) {
      return {};
    }
    for (const auto& port : edited->get_input_pin_decls()) {
      const auto driver = driver_of(after, port.port_id);
      const auto had = nets.find(port.port_id);
      if (driver.is_invalid()) {
        if (had != nets.end()) {
          return {};
        }
        continue;
      }
      const auto from = source(driver);
      const auto net = from.is_valid() ? finished_view.name_of_source(from) : std::string{};
      if (net.empty()) {
        return {};
      }
      if (had != nets.end() && had->second == net) {
        continue;
      }
      Wire wire{.to = node, .port = port.name, .from = {}, .child = {}, .child_port = {}, .bits = port.bits};
      const auto master = from.get_master_node();
      if (const auto child = finished->find(master.get_name()); child != finished->end() && child->second == master) {
        const auto& ports = master.get_subnode_io()->get_output_pin_decls();
        const auto out = std::ranges::find(ports, from.get_port_id(), [](const auto& p) { return p.port_id; });
        if (out == ports.end()) {
          return {};
        }
        wire.child = now->at(child->first);
        wire.child_port = out->name;
        wire.bits = out->bits;
      } else if (const auto at = now_view.source_of(net); at != no_net) {
        wire.from = now_view.nets[at].pin;
      } else {
        return {};
      }
      result.wires_.push_back(std::move(wire));
    }
  }
  return result;
}

void Cross_wires::connect() const {
  for (const auto& wire : wires_) {
    auto from = wire.from;
    if (from.is_invalid()) {
      from = wire.child.create_driver_pin(wire.child_port);
      gu::set_ubits(from, static_cast<int32_t>(wire.bits));
    }
    auto to = wire.to.create_sink_pin(wire.port);
    for (const auto& driver : to.get_driver_pins()) {
      to.del_sink(driver);
    }
    from.connect_sink(to);
  }
}

}  // namespace livehd::bsyn
