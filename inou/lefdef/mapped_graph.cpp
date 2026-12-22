// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "mapped_graph.hpp"

#include <map>
#include <set>
#include <stdexcept>
#include <vector>

#include "node_util.hpp"

namespace livehd::physical {
std::shared_ptr<hhds::Graph> mapped_graph(hhds::GraphLibrary& library, const Floorplan& fp, const Technology& tech, std::vector<Net>* unresolved,
                                          bool publish_clock_nets) {
  // One-bit signal pins; other LEF/DEF directions are not imported.
  const auto declare = [](const auto& io, const std::string& name, const std::string& direction) {
    if (direction == "INPUT") {
      io->add_input(name, io->get_input_pin_decls().size());
    } else if (direction == "OUTPUT") {
      io->add_output(name, io->get_output_pin_decls().size());
    } else {
      return false;
    }
    io->set_bits(name, 1);
    return true;
  };
  auto io = library.create_io(fp.design);
  std::map<std::string, bool> input_ports;
  for (const auto& port : fp.terminals) {
    if (declare(io, port.name, port.direction)) {
      input_ports.emplace(port.name, port.direction == "INPUT");
    }
  }
  auto graph = io->create_graph();
  std::map<std::string, hhds::Node_class> nodes;
  for (const auto& cell : fp.components) {
    auto master = library.find_io(cell.macro);
    if (!master) {
      master = library.create_io(cell.macro);
      for (const auto& [name, pin] : tech.macros.at(cell.macro).pins) {
        declare(master, name, pin.direction);
      }
    }
    auto node = livehd::graph_util::create_typed_node(*graph, Ntype_op::Sub);
    node.set_name(cell.name);
    node.set_subnode(master);
    nodes.emplace(cell.name, node);
  }
  std::set<std::pair<std::string, std::string>> connected_inputs;
  for (const auto& net : fp.nets) {
    std::vector<hhds::Pin_class> drivers;
    std::vector<hhds::Pin_class> sinks;
    for (const auto& pin : net.connections) {
      bool output = false;
      hhds::Pin_class physical;
      if (pin.instance == "PIN") {
        if (!input_ports.contains(pin.pin)) {
          throw std::runtime_error("unsupported DEF signal port: " + pin.pin);
        }
        if (input_ports.at(pin.pin)) {
          physical = graph->get_input_pin(pin.pin);
          output = true;
        } else {
          physical = graph->get_output_pin(pin.pin);
        }
      } else {
        auto node = nodes.at(pin.instance);
        const auto& declaration = tech.macros.at(std::string(node.get_subnode_io()->get_name())).pins.at(pin.pin);
        output = declaration.direction == "OUTPUT";
        if (!output && declaration.direction != "INPUT") {
          throw std::runtime_error("unsupported DEF signal direction: " + pin.instance + ":" + pin.pin);
        }
        if (!output) {
          connected_inputs.emplace(pin.instance, pin.pin);
        }
        physical = output ? node.create_driver_pin(pin.pin) : node.create_sink_pin(pin.pin);
      }
      if (output) {
        livehd::graph_util::set_bits(physical, 1);
        drivers.push_back(physical);
      } else {
        sinks.push_back(physical);
      }
    }
    if (publish_clock_nets && net.use == "CLOCK" && drivers.size() == 1) {
      drivers.front().attr(livehd::attrs::pcrs_clock_driver).set(1);
      livehd::graph_util::add_signal_roles(drivers.front(), livehd::attrs::signal_clock);
    }
    if (drivers.empty() && !sinks.empty() && net.tie >= 0) {
      // Restore logical constants on cell inputs and top outputs without a physical tie master.
      auto value = livehd::graph_util::create_const(*graph, *Dlop::create_integer(net.tie));
      for (auto sink : sinks) {
        sink.connect_driver(value);
      }
      continue;
    }
    if (drivers.size() > 1 || (drivers.empty() && !sinks.empty())) {
      if (!unresolved) {
        throw std::runtime_error((drivers.empty() ? "undriven DEF signal net cannot be imported exactly: " : "multiple DEF signal drivers: ") + net.name);
      }
      unresolved->push_back(net);
      continue;  // retain every endpoint in the physical net; there is no directed LGraph edge
    }
    for (auto sink : sinks) {
      for (auto source : drivers) {
        sink.connect_driver(source);
      }
    }
  }
  // DEF is also the authority for deliberately unused inputs (for example a
  // macro's write-mask bus). Record that intent separately from connectivity;
  // subsequent timing must still reject any originally connected input lost
  // during graph or timer construction.
  for (const auto& [name, node] : nodes) {
    std::vector<std::string> open;
    for (const auto& declaration : node.get_subnode_io()->get_input_pin_decls()) {
      if (!connected_inputs.contains({name, declaration.name})) {
        open.push_back(declaration.name);
      }
    }
    if (!open.empty()) {
      node.attr(livehd::attrs::physical_open_inputs).set(std::move(open));
    }
  }
  return graph;
}
}  // namespace livehd::physical
