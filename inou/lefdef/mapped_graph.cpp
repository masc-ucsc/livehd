// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "mapped_graph.hpp"

#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "node_util.hpp"

namespace livehd::physical {
namespace {
// What the instances of one macro share: its declaration, and where each signal pin is in it.
struct Master {
  struct Pin {
    hhds::Port_id port;
    bool output;
    uint32_t input;  // its place among the declared inputs
  };
  std::shared_ptr<hhds::GraphIO> io;
  absl::flat_hash_map<Name, Pin, Name::Identity_hash> pins;
};
struct Cell {
  hhds::Node_class node;
  const Master* master;
  size_t first_input;  // of the inputs of all cells
};
}  // namespace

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
  absl::flat_hash_map<std::string_view, bool> input_ports;
  for (const auto& port : fp.terminals) {
    if (declare(io, port.name, port.direction)) {
      input_ports.emplace(port.name, port.direction == "INPUT");
    }
  }
  auto graph = io->create_graph();
  std::unordered_map<Name, Master, Name::Identity_hash> masters;
  const auto master_of = [&](const Name& macro) -> const Master& {
    const auto [it, fresh] = masters.try_emplace(macro);
    auto& master = it->second;
    if (fresh) {
      master.io = library.find_io(macro);
      if (!master.io) {
        master.io = library.create_io(macro);
        for (const auto& [name, pin] : tech.macros.at(macro).pins) {
          declare(master.io, name, pin.direction);
        }
      }
      uint32_t inputs = 0;
      for (const auto& pin : master.io->get_input_pin_decls()) {
        master.pins.emplace(pin.name, Master::Pin{pin.port_id, false, inputs++});
      }
      for (const auto& pin : master.io->get_output_pin_decls()) {
        master.pins.emplace(pin.name, Master::Pin{pin.port_id, true, 0});
      }
    }
    return master;
  };
  std::vector<Cell> cells;
  cells.reserve(fp.components.size());
  absl::flat_hash_map<Name, size_t, Name::Identity_hash> cell_at;
  cell_at.reserve(fp.components.size());
  size_t inputs = 0;
  for (const auto& cell : fp.components) {
    const auto& master = master_of(cell.macro);
    auto node = livehd::graph_util::create_typed_node(*graph, Ntype_op::Sub);
    node.set_name(cell.name);
    node.set_subnode(master.io);
    cell_at.emplace(cell.name, cells.size());
    cells.push_back({node, &master, inputs});
    inputs += master.io->get_input_pin_decls().size();
  }
  std::vector<bool> connected(inputs);
  std::vector<hhds::Pin_class> drivers;
  std::vector<hhds::Pin_class> sinks;
  for (const auto& net : fp.nets) {
    drivers.clear();
    sinks.clear();
    for (const auto& pin : net.connections) {
      bool output = false;
      hhds::Pin_class physical;
      if (pin.instance == "PIN") {
        const auto port = input_ports.find(pin.pin.view());
        if (port == input_ports.end()) {
          throw std::runtime_error("unsupported DEF signal port: " + pin.pin);
        }
        output = port->second;
        physical = output ? graph->get_input_pin(pin.pin) : graph->get_output_pin(pin.pin);
      } else {
        const auto at = cell_at.find(pin.instance);
        if (at == cell_at.end()) {
          throw std::out_of_range("DEF net " + net.name + " connects an unknown component: " + pin.instance);
        }
        const auto& cell = cells[at->second];
        const auto declaration = cell.master->pins.find(pin.pin);
        if (declaration == cell.master->pins.end()) {
          throw std::runtime_error("unsupported DEF signal direction: " + pin.instance + ":" + pin.pin);
        }
        const auto& [port, driver, input] = declaration->second;
        output = driver;
        if (!output) {
          connected[cell.first_input + input] = true;
        }
        physical = output ? cell.node.create_driver_pin(port) : cell.node.create_sink_pin(port);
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
  for (const auto& cell : cells) {
    std::vector<std::string> open;
    size_t input = cell.first_input;
    for (const auto& declaration : cell.master->io->get_input_pin_decls()) {
      if (!connected[input++]) {
        open.push_back(declaration.name);
      }
    }
    if (!open.empty()) {
      cell.node.attr(livehd::attrs::physical_open_inputs).set(std::move(open));
    }
  }
  return graph;
}
}  // namespace livehd::physical
