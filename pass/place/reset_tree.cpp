// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "reset_tree.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "attrs.hpp"
#include "bus_name.hpp"
#include "node_util.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/route/route_tech.hpp"

namespace livehd::placement {
namespace {
namespace gu = graph_util;
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;

// The smallest identity buffer the LEF can place (area, then name: deterministic).
std::optional<liberty::Comb_cell> smallest_buffer(const std::vector<liberty::Comb_cell>& cells, const physical::Technology& tech,
                                                  std::string_view route_layers) {
  std::optional<liberty::Comb_cell> best;
  const routing::Row_pin_access access(tech, route_layers);
  for (const auto& cell : cells) {
    if (cell.physical_barrier || cell.inputs.size() != 1 || liberty::cell_truth(cell) != uint64_t{0xaaaaaaaaaaaaaaaa}) {
      continue;
    }
    const auto macro = tech.macros.find(cell.name);
    if (macro == tech.macros.end() || !macro->second.klass.starts_with("CORE")
        || !access.allows(macro->second, {cell.inputs.front(), cell.output})) {
      continue;
    }
    if (!best || cell.area < best->area || (cell.area == best->area && cell.name < best->name)) {
      best = cell;
    }
  }
  return best;
}

std::shared_ptr<hhds::GraphIO> buffer_io(hhds::Graph& graph, const liberty::Comb_cell& b) {
  auto* lib = graph.get_io()->get_library();
  if (const auto io = lib->find_io(b.name)) {
    return io;
  }
  auto io = lib->create_io(b.name);
  io->add_input(b.inputs.front(), 0);
  io->set_bits(b.inputs.front(), 1);
  io->add_output(b.output, 0);
  io->set_bits(b.output, 1);
  return io;
}

// A placeable library cell: a Sub with a LEF master of the CORE class.
bool is_core_cell(Node n, const physical::Technology& tech) {
  const auto io = n.get_subnode_io();
  if (!io) {
    return false;
  }
  const auto macro = tech.macros.find(std::string(io->get_name()));
  return macro != tech.macros.end() && macro->second.klass.starts_with("CORE");
}

// Every driver of a trigger pin (and, with `roles`, every driver carrying the synthesis reset role) in
// graph order (the minted names follow it), then the tree under each one with more than `cap` loads.
Reset_tree_stats buffer_nets(hhds::Graph& graph, const physical::Technology& tech, const std::vector<liberty::Comb_cell>& cells, unsigned cap,
                             const Constant_test& is_constant, const Reset_pins& trigger_pins, bool roles, std::string_view tag,
                             std::string_view route_layers) {
  Reset_tree_stats stats;
  if (cap < 2 || (trigger_pins.empty() && !roles)) {
    return stats;
  }
  const auto buffer = smallest_buffer(cells, tech, route_layers);
  if (!buffer) {
    return stats;
  }
  const auto& minted = tech.macros.at(buffer->name);
  stats.buffer_um2 = minted.width * minted.height;

  std::vector<Pin> drivers;
  std::set<std::pair<uint64_t, uint64_t>> seen;
  const auto add_driver = [&](const Pin& driver, bool count_skip) {
    if (driver.is_invalid() || driver.is_const()) {
      return;
    }
    if (gu::bits_of(driver) != 1) {
      stats.skipped += count_skip;  // a packed-bus alias: not a net this pass can move pin by pin
      return;
    }
    if (is_constant && is_constant(driver)) {
      return;  // the tied inactive pin of a clear+preset flop
    }
    // A second place() over a placed graph sees that tie as the cell it became: an input-less library cell is a
    // constant source, and a tree behind it would only add cells.
    if (const auto driver_io = driver.get_master_node().get_subnode_io(); driver_io && driver_io->get_input_pin_decls().empty()) {
      return;
    }
    if (seen.insert({driver.get_master_node().get_debug_nid(), driver.get_port_id()}).second) {
      drivers.push_back(driver);
    }
  };
  for (auto n : graph.body().nodes()) {
    const auto io = n.get_subnode_io();
    if (!io) {
      continue;
    }
    const auto it = trigger_pins.find(std::string(io->get_name()));
    if (it == trigger_pins.end()) {
      continue;
    }
    for (const auto& name : it->second) {
      const auto pin = n.get_sink_pin(name);
      if (pin.is_invalid()) {
        continue;
      }
      const auto drv = pin.get_driver_pins();
      if (drv.empty() || drv.front().is_invalid() || drv.front().is_const()) {
        continue;
      }
      if (drv.size() != 1) {
        ++stats.skipped;  // a multi-driver bus alias
        continue;
      }
      add_driver(drv.front(), true);
    }
  }
  if (roles) {
    // A reset net that reaches no reset pin: a synchronous reset folded into data logic keeps the
    // synthesis reset role on its driver (collect_control_roles reads the same metadata).
    const auto role_drivers = [&](const hhds::Node_class& node) {
      for (auto pin : node.out_sorted_pins()) {
        const auto r = gu::signal_roles_of(pin);
        if ((r & attrs::signal_reset) && !(r & attrs::signal_clock)) {
          add_driver(pin, false);  // a multi-bit bus alias is not the net; its 1-bit source is
        }
      }
    };
    role_drivers(graph.get_input_node());
    for (auto n : graph.body().nodes()) {
      role_drivers(n);
    }
  }

  const auto prefix = std::format("__place_{}", tag);
  const auto io = buffer_io(graph, *buffer);
  std::set<std::string> names;  // a rerun over a graph that already holds trees must not reuse a minted name
  bool names_read = false;
  unsigned serial = 0;
  for (const auto& driver : drivers) {
    // The cell pins this net feeds. A graph output, a bus-wiring alias or a macro keeps its direct
    // connection to the driver; only a pin whose single driver is this net can move.
    std::vector<Pin> loads;
    size_t total = 0;
    for (const auto& edge : driver.out_edges()) {
      ++total;
      const auto sink = edge.sink;
      if (is_core_cell(sink.get_master_node(), tech) && sink.get_driver_pins().size() == 1) {
        loads.push_back(sink);
      }
    }
    if (loads.size() <= cap || total <= cap) {
      continue;
    }
    {
      // The tree is built before placement. Keep consecutive register bits in the same
      // branch even across decimal boundaries such as r[9] and r[10].
      using Load_key = std::tuple<std::string, std::optional<int64_t>, uint64_t>;
      std::vector<std::pair<Load_key, Pin>> keyed;
      keyed.reserve(loads.size());
      for (const auto& load : loads) {
        const auto name = load.get_master_node().get_name();
        const auto bit = bus_name::parse_bus_piece(name);
        keyed.emplace_back(Load_key{std::string(bit ? bit->base : name), bit ? std::optional{bit->index} : std::nullopt, load.get_port_id()}, load);
      }
      std::stable_sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
      for (size_t i = 0; i < keyed.size(); ++i) {
        loads[i] = keyed[i].second;
      }
    }
    if (!names_read) {
      names_read = true;
      for (auto n : graph.body().nodes()) {
        if (const auto name = std::string(n.get_name()); name.find(prefix) != std::string::npos) {
          names.insert(name);
        }
      }
    }
    ++stats.nets;
    stats.sinks += static_cast<unsigned>(loads.size());
    unsigned level = 0;
    for (auto& load : loads) {
      load.del_sink(driver);
    }
    while (loads.size() > cap) {
      std::vector<Pin> next;
      for (size_t lo = 0; lo < loads.size(); lo += cap) {
        const size_t hi = std::min(loads.size(), lo + cap);
        const auto owner = loads[lo].get_master_node();
        auto cell = gu::create_typed_node(graph, Ntype_op::Sub);
        cell.set_subnode(io);
        // The buffer lives in its first load's hierarchy, so the placer's block of that load fits it.
        const auto load_name = std::string(owner.get_name());
        const auto dot = load_name.rfind('.');
        std::string name;
        do {
          name = std::format("{}{}{}_{}", dot == std::string::npos ? std::string{} : load_name.substr(0, dot + 1), prefix, level, serial++);
        } while (!names.insert(name).second);
        ++stats.buffers;
        cell.set_name(name);
        cell.attr(attrs::color).set(gu::node_color_of(owner));
        gu::Color_group::copy(owner, cell);
        gu::Placement_block::copy(owner, cell);
        if (const auto region = owner.attr(attrs::synth_region_id); region.has() && region.get()) {
          cell.attr(attrs::synth_region_id).set(region.get());
        }
        auto out = cell.create_driver_pin(buffer->output);
        gu::set_bits(out, 1);
        for (size_t i = lo; i < hi; ++i) {
          loads[i].connect_driver(out);
        }
        next.push_back(cell.create_sink_pin(buffer->inputs.front()));
      }
      loads = std::move(next);
      ++level;
    }
    for (auto& load : loads) {
      load.connect_driver(driver);
    }
    stats.levels = std::max(stats.levels, level);
  }
  return stats;
}
Reset_pins reset_pins_for(const std::vector<liberty::Dff_cell>& cells, const Reset_pins& extra_reset_pins) {
  Reset_pins reset_pins = extra_reset_pins;
  for (const auto& cell : cells) {
    auto& pins = reset_pins[cell.name];
    for (const auto* pin : {&cell.reset0_pin, &cell.reset1_pin}) {
      if (!pin->empty() && std::find(pins.begin(), pins.end(), *pin) == pins.end()) {
        pins.push_back(*pin);
      }
    }
  }
  return reset_pins;
}
}  // namespace

Reset_tree_stats buffer_reset_nets(hhds::Graph& graph, const physical::Technology& tech, const std::string& liberty, unsigned cap,
                                   const Constant_test& is_constant, const Reset_pins& extra_reset_pins, std::string_view route_layers) {
  if (cap < 2) {
    return {};
  }
  const auto pins = reset_pins_for(liberty::scan_async_dff_cells(liberty), extra_reset_pins);
  return buffer_nets(graph, tech, liberty::scan_comb_cells(liberty), cap, is_constant, pins, true, "rsttree", route_layers);
}

Reset_tree_stats buffer_reset_nets(hhds::Graph& graph, const physical::Technology& tech, const liberty::Cell_library& cells, unsigned cap,
                                   const Constant_test& is_constant, const Reset_pins& extra_reset_pins, std::string_view route_layers) {
  if (cap < 2) {
    return {};
  }
  return buffer_nets(graph, tech, cells.combinational, cap, is_constant, reset_pins_for(cells.async_dffs, extra_reset_pins), true, "rsttree", route_layers);
}

Reset_tree_stats buffer_pin_nets(hhds::Graph& graph, const physical::Technology& tech, const std::string& liberty, unsigned cap, const Reset_pins& pins,
                                 std::string_view tag, const Constant_test& is_constant, std::string_view route_layers) {
  if (cap < 2 || pins.empty()) {
    return {};
  }
  return buffer_nets(graph, tech, liberty::scan_comb_cells(liberty), cap, is_constant, pins, false, tag, route_layers);
}

Reset_tree_stats buffer_pin_nets(hhds::Graph& graph, const physical::Technology& tech, const liberty::Cell_library& cells, unsigned cap, const Reset_pins& pins,
                                 std::string_view tag, const Constant_test& is_constant, std::string_view route_layers) {
  return buffer_nets(graph, tech, cells.combinational, cap, is_constant, pins, false, tag, route_layers);
}

Reset_tree_stats buffer_port_feedthroughs(hhds::Graph& graph, const physical::Technology& tech, const liberty::Cell_library& cells,
                                          std::string_view route_layers) {
  Reset_tree_stats stats;
  const auto buffer = smallest_buffer(cells.combinational, tech, route_layers);
  if (!buffer) {
    return stats;
  }
  const auto& minted = tech.macros.at(buffer->name);
  stats.buffer_um2 = minted.width * minted.height;
  const auto prefix = std::string("__place_portbuf");
  std::set<std::string> names;
  for (auto n : graph.body().nodes()) {
    if (const auto name = std::string(n.get_name()); name.find(prefix) != std::string::npos) {
      names.insert(name);
    }
  }
  std::map<std::string, std::string> clock_pins;  // register cell -> its clock pin
  for (const auto* list : {&cells.dffs, &cells.async_dffs}) {
    for (const auto& dff : *list) {
      if (!dff.clk_pin.empty()) {
        clock_pins.emplace(dff.name, dff.clk_pin);
      }
    }
  }
  const auto clocks_registers = [&](const Pin& driver) {
    for (const auto& edge : driver.out_edges()) {
      const auto sink = edge.sink;
      if (const auto sio = sink.get_master_node().get_subnode_io()) {
        const auto it = clock_pins.find(std::string(sio->get_name()));
        if (it != clock_pins.end() && sink.get_pin_name() == it->second) {
          return true;
        }
      }
    }
    return false;
  };
  std::shared_ptr<hhds::GraphIO> io;
  std::set<std::pair<uint64_t, uint64_t>> feeding;  // drivers that already feed one graph output directly
  unsigned serial = 0;
  for (const auto& decl : graph.get_io()->get_output_pin_decls()) {
    auto out = graph.get_output_pin(decl.name);
    const auto drivers = out.get_driver_pins();
    if (drivers.size() != 1 || drivers.front().is_invalid() || drivers.front().is_const()) {
      continue;
    }
    const auto driver = drivers.front();
    const auto key = std::make_pair(driver.get_master_node().get_debug_nid(), uint64_t(driver.get_port_id()));
    const bool shared = !feeding.insert(key).second;
    if (!gu::is_graph_input_pin(driver) && !shared && !clocks_registers(driver)) {
      continue;  // a cell drives this output (and maybe logic): an ordinary output net, as synthesis leaves it
    }
    auto width = gu::bits_of(driver);
    if (width == 0 && gu::is_graph_input_pin(driver)) {
      width = graph.get_io()->get_bits(driver.get_pin_name());  // an input pin's width lives on its declaration
    }
    if (width != 1 || decl.bits > 1) {
      ++stats.skipped;  // a bus feed-through: not a net this pass can split bit by bit
      continue;
    }
    if (!io) {
      io = buffer_io(graph, *buffer);
    }
    auto cell = gu::create_typed_node(graph, Ntype_op::Sub);
    std::string name;
    do {
      name = std::format("{}{}", prefix, serial++);
    } while (!names.insert(name).second);
    cell.set_subnode(io);
    cell.set_name(name);
    out.del_sink(driver);
    auto buffered = cell.create_driver_pin(buffer->output);
    gu::set_bits(buffered, 1);
    out.connect_driver(buffered);
    cell.create_sink_pin(buffer->inputs.front()).connect_driver(driver);
    ++stats.buffers;
    ++stats.nets;
  }
  return stats;
}
}  // namespace livehd::placement
