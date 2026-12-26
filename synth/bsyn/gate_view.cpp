// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "gate_view.hpp"

#include <algorithm>
#include <format>

#include "cell.hpp"
#include "core/fnv1a.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/synth/cache_annotations.hpp"
#include "pass/synth/cell_netlist.hpp"

namespace livehd::bsyn {
namespace gu = graph_util;

Cell_functions::Cell_functions(const tmap::Match_library& cells) : cells_(cells) {
  for (uint32_t id = 0; id < cells.cells().size(); ++id) {
    const auto& type = cells.cells().type(id);
    add(type.name, {
                       {&type.inputs, type.output, id, {}}
    });
  }
  for (uint32_t id = 0; id < cells.pairs().size(); ++id) {
    const auto& pair = cells.pairs()[id];
    add(pair.name, {
                       {&pair.inputs, pair.lanes[0].output, id, uint8_t{0}},
                       {&pair.inputs, pair.lanes[1].output, id, uint8_t{1}}
    });
  }
}

void Cell_functions::add(std::string_view name, std::initializer_list<Function> functions) {
  const auto pins = functions.begin()->inputs->size();
  if (pins && pins <= (functions.begin()->lane ? tmap::kMaxLeaves : tmap::kMaxGatePins)) {
    names_.try_emplace(name, static_cast<uint32_t>(functions_.size()), static_cast<uint32_t>(functions.size()));
    functions_.insert(functions_.end(), functions);
  }
}

std::shared_ptr<hhds::GraphIO> Cell_functions::declare(hhds::GraphLibrary& library, uint32_t id) const {
  const auto& f = functions_[id];
  return f.lane ? tmap::declare_pair(library, cells_.pairs()[f.cell]) : synth::declare_cell(library, cells_.cells().type(f.cell)).io;
}

bool Cell_functions::value(uint32_t id, unsigned row) const {
  const auto& f = functions_[id];
  return f.lane ? ((cells_.pairs()[f.cell].lanes[*f.lane].truth >> row) & 1U) != 0 : cells_.cells().type(f.cell).evaluate(row);
}

std::optional<bool> Cell_functions::inverts(uint32_t id) const {
  if (functions_[id].inputs->size() != 1 || value(id, 0) == value(id, 1)) {
    return {};
  }
  return value(id, 0);
}

std::string instance_name(const hhds::Node_class& node) {
  std::string name(node.get_name());
  if (name.empty() && gu::type_op_of(node) == Ntype_op::Sub) {
    if (const auto io = node.get_subnode_io()) {
      name = io->get_name();
    }
  }
  return name;
}

Gate_view::Gate_view(hhds::Graph& graph, const Cell_functions& functions) {
  std::vector<Node> others;
  for (const auto node : graph.body().nodes()) {
    if (node.get_debug_nid() != hhds::Graph::INPUT_NODE && node.get_debug_nid() != hhds::Graph::OUTPUT_NODE && !gu::is_type_const(node)
        && !add(node, functions)) {
      others.push_back(node);
    }
  }
  for (auto& gate : gates) {
    for (const auto& name : *functions[gate.function].inputs) {
      gate.inputs.push_back(net_of(gate.node.get_sink_pin(name).get_driver_pin()));
    }
  }
  const auto end = [&](const Pin& sink) {
    const auto drivers = sink.is_valid() ? sink.get_driver_pins().size() : 0;
    plain_ &= drivers <= 1;
    if (drivers != 1) {
      return;
    }
    if (const auto driver = sink.get_driver_pin(); !driver.is_const()) {
      if (const auto name = name_of_end(sink); !name.empty()) {
        if (const auto [place, fresh] = ended.try_emplace(name, static_cast<uint32_t>(ends.size())); !fresh) {
          place->second = no_net;
        }
      }
      ends.push_back({sink, net_of(driver)});
    }
  };
  for (const auto& node : others) {
    for (const auto sink : node.inp_sorted_pins()) {  // inp_pins() leaves out port 0
      end(sink);
    }
  }
  for (const auto& port : graph.get_io()->get_output_pin_decls()) {
    end(graph.get_output_pin(port.name));
  }
  for (uint32_t net = 0; net < nets.size(); ++net) {
    if (nets[net].gate == no_net && nets[net].value < 0) {
      if (const auto name = name_of_source(nets[net].pin); !name.empty()) {
        if (const auto [place, fresh] = sources.try_emplace(name, net); !fresh) {
          place->second = no_net;
        }
      }
    }
  }
  sort();
}

bool Gate_view::add(const Node& node, const Cell_functions& functions) {
  const auto io = gu::type_op_of(node) == Ntype_op::Sub ? node.get_subnode_io() : nullptr;
  if (!io || io->has_graph() || synth::node_annotations(node) || node.get_name().empty()) {
    return false;
  }
  const auto [first, count] = functions.find(io->get_name());
  std::vector<std::pair<uint32_t, Pin>> outputs;
  for (auto id = first; id < first + count; ++id) {
    const auto pin = node.get_driver_pin(functions[id].output);
    if (pin.is_valid() && !pin.out_edges().empty()) {
      if (synth::driver_annotations(pin)) {
        return false;
      }
      outputs.emplace_back(id, pin);
    }
  }
  if (outputs.empty() || !std::ranges::all_of(*functions[first].inputs, [&](const auto& name) {
        const auto sink = node.get_sink_pin(name);
        return sink.is_valid() && sink.get_driver_pins().size() == 1;
      })) {
    return false;
  }
  for (const auto& [id, pin] : outputs) {
    const auto net = net_of(pin);
    nets[net].gate = static_cast<uint32_t>(gates.size());
    gates.push_back({node, id, net, {}});
  }
  return true;
}

uint32_t Gate_view::net_of(const Pin& pin) {
  if (pin.is_const()) {
    if (const auto value = pin.is_known_false() ? 0 : pin.is_known_true() ? 1 : -1; value >= 0) {
      if (constants_[value] == no_net) {
        constants_[value] = static_cast<uint32_t>(nets.size());
        nets.push_back({pin, no_net, value});
      }
      return constants_[value];
    }
  }
  const auto [place, fresh] = known_.try_emplace(pin.get_class_index(), static_cast<uint32_t>(nets.size()));
  if (fresh) {
    nets.push_back({pin});
  }
  return place->second;
}

std::string_view Gate_view::port_of(const Node& node, const Pin& pin, bool sink) {
  const auto io = gu::type_op_of(node) == Ntype_op::Sub ? node.get_subnode_io() : nullptr;
  if (!io) {
    return {};
  }
  const auto [ports, fresh] = ports_[sink].try_emplace(io->get_gid());
  if (fresh) {
    for (const auto& port : sink ? io->get_input_pin_decls() : io->get_output_pin_decls()) {
      ports->second.emplace(port.port_id, port.name);
    }
  }
  const auto port = ports->second.find(pin.get_port_id());
  return port == ports->second.end() ? std::string_view{} : std::string_view(port->second);
}

const std::string& Gate_view::name(const Pin& pin, bool sink, unsigned depth) {
  static const std::string unknown;
  constexpr unsigned max_depth = 64;
  constexpr size_t max_size = 128;
  if (pin.is_invalid() || depth > max_depth) {
    return unknown;
  }
  if (const auto known = names_[sink].find(pin.get_class_index()); known != names_[sink].end()) {
    return known->second;
  }
  const auto node = pin.get_master_node();
  std::string text;
  if (pin.is_const()) {
    text = "constant " + pin.const_value()->to_pyrope();
  } else if (gu::is_graph_input_pin(pin) || gu::is_graph_output_pin(pin)) {
    text = std::format("port {}", pin.get_pin_name());
  } else if (!sink && gate_of(pin) != no_net) {
    // unknown
  } else if (const auto own = instance_name(node); !own.empty()) {
    const auto port = port_of(node, pin, sink);
    text = port.empty() ? std::format("{}/{}", own, pin.get_port_id()) : std::format("{}/{}", own, port);
  } else if (!sink) {
    text = std::format("{}(", static_cast<int>(gu::type_op_of(node)));
    for (const auto operand : node.inp_sorted_pins()) {
      const auto& from = operand.get_driver_pins().size() == 1 ? name(operand.get_driver_pin(), false, depth + 1) : unknown;
      if (from.empty()) {
        text.clear();
        break;
      }
      text += std::format("{}={},", operand.get_port_id(), from);
    }
    if (!text.empty()) {
      text += std::format("){}", pin.get_port_id());
    }
  } else {
    // The first of its readers in the order of the names.
    std::string first;
    for (const auto out : node.out_sorted_pins()) {
      for (const auto& edge : out.out_edges()) {
        const auto& to = name(edge.sink, true, depth + 1);
        if (!to.empty() && (first.empty() || to < first)) {
          first = to;
        }
      }
    }
    if (!first.empty()) {
      text = std::format("{}<{}/{}", first, static_cast<int>(gu::type_op_of(node)), pin.get_port_id());
    }
  }
  if (text.size() > max_size) {
    text = std::format("#{:016x}{:016x}", hash_util::fnv1a64(text), hash_util::fnv1a64(text, 0x9E3779B97F4A7C15ULL));
  }
  return names_[sink].insert_or_assign(pin.get_class_index(), std::move(text)).first->second;
}

void Gate_view::sort() {
  std::vector<uint32_t> waits(gates.size());
  std::vector<std::vector<uint32_t>> readers(gates.size());
  for (uint32_t g = 0; g < gates.size(); ++g) {
    for (const auto net : gates[g].inputs) {
      if (const auto from = nets[net].gate; from != no_net) {
        ++waits[g];
        readers[from].push_back(g);
      }
    }
    if (!waits[g]) {
      order.push_back(g);
    }
  }
  for (size_t i = 0; i < order.size(); ++i) {
    for (const auto g : readers[order[i]]) {
      if (!--waits[g]) {
        order.push_back(g);
      }
    }
  }
}

}  // namespace livehd::bsyn
