// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "dead_gates.hpp"

#include <map>
#include <utility>
#include <vector>

#include "node_util.hpp"
#include "pass/timing/bind_graph.hpp"

namespace livehd::tmap {
namespace fast = timing::fast;
namespace gu = graph_util;

Dead_gates remove_dead_gates(hhds::Graph& top, const fast::Report_inputs& inputs) {
  constexpr auto none = fast::no_index;
  Dead_gates out;
  const auto types = fast::cell_types(inputs);
  fast::Fanout_binding binding;
  const auto bound = fast::bind_hier(top, *types, nullptr, &binding);
  if (!bound.unsupported.empty() || bound.opaque_cells || bound.unmapped_nodes || bound.unresolved_sinks || bound.multiple_driver_sinks) {
    return out;
  }
  const auto& nl = *bound.netlist;
  // The occurrences of a gate are one node. It goes only when nothing reads any of them.
  struct Gate {
    std::vector<uint32_t> cells;
    size_t readers = 0;
  };
  std::vector<Gate> gates;
  std::vector<uint32_t> gate_of(nl.cells(), none);
  using Index = decltype(hhds::Node_class{}.get_definition_index());
  std::map<std::pair<decltype(Index::gid), decltype(Index::value)>, uint32_t> known;
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    const auto& node = bound.cell_node[c];
    const auto& type = nl.types().type(nl.type_of(c));
    if (node.is_invalid() || gu::type_op_of(node) != Ntype_op::Sub || type.sequential || type.latch || type.memory || type.clock_gate
        || node.attr(attrs::user_cell).has()) {
      continue;
    }
    const auto index = node.get_definition_index();
    const auto [it, fresh] = known.try_emplace(std::pair{index.gid, index.value}, static_cast<uint32_t>(gates.size()));
    if (fresh) {
      gates.emplace_back();
    }
    gate_of[c] = it->second;
    auto& gate = gates[it->second];
    gate.cells.push_back(c);
    for (auto pin = nl.first_pin(c); pin < nl.first_pin(c + 1); ++pin) {
      const auto net = nl.net_of(pin);
      if (net != none && nl.driver_of(net) == pin) {
        gate.readers += nl.sinks_of(net).size() + binding.memory_clocks.contains(pin);
      }
    }
  }
  std::vector<uint32_t> dead;
  for (uint32_t g = 0; g < gates.size(); ++g) {
    if (!gates[g].readers) {
      dead.push_back(g);
    }
  }
  for (size_t next = 0; next < dead.size(); ++next) {
    for (const auto c : gates[dead[next]].cells) {
      for (auto pin = nl.first_pin(c); pin < nl.first_pin(c + 1); ++pin) {
        const auto net = nl.net_of(pin);
        const auto driver = net == none ? none : nl.driver_of(net);
        if (driver == none || driver == pin) {
          continue;
        }
        if (const auto from = gate_of[nl.cell_of(driver)]; from != none && !--gates[from].readers) {
          dead.push_back(from);
        }
      }
    }
  }
  for (const auto g : dead) {
    const auto& cells = gates[g].cells;
    auto node = bound.cell_node[cells.front()];
    auto& graph = *node.get_graph();
    std::vector<std::pair<hhds::Pin_class, hhds::Pin_class>> edges;
    for (const auto& edge : node.out_edges()) {
      edges.emplace_back(edge.driver, edge.sink);
    }
    for (auto [driver, sink] : edges) {
      sink.del_sink(driver);
      gu::create_const(graph, *Dlop::create_integer(0)).connect_sink(sink);
    }
    node.del_node();
    ++out.gates;
    out.area += static_cast<double>(cells.size()) * nl.types().type(nl.type_of(cells.front())).area;
  }
  return out;
}
}  // namespace livehd::tmap
