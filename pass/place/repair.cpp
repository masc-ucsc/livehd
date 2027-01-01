// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "repair.hpp"

#include <fnmatch.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attrs.hpp"
#include "buffer_rounds.hpp"
#include "chunk_legalize.hpp"
#include "clock_model.hpp"
#include "color_density.hpp"
#include "core/debug_env.hpp"
#include "core/diag.hpp"
#include "custom_cells.hpp"
#include "graph_library_singleton.hpp"
#include "growth_budget.hpp"
#include "handoff_rows.hpp"
#include "memory_proxy.hpp"
#include "node_util.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/liberty/timing_model.hpp"
#include "pass/partition/flatten.hpp"
#include "pass/place/pcrs/clock_gate.hpp"
#include "pass/route/route_tech.hpp"
#include "pass/timing/window.hpp"
#include "path_mover.hpp"
#include "placement_technology.hpp"
#include "power_grid.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "repair_internal.hpp"
#include "row_occupancy.hpp"
#include "steiner_repair.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
namespace detail {
namespace gu = graph_util;
namespace fs = std::filesystem;
struct Edit {
  std::string kind, node, master;
  unsigned fanout = 4;
  double gain_ps = 0;
  std::string driver{};
  std::string reason{};  // why a tree was proposed: the clauses of edits() that held, for the report
  double effort = 1;     // how many of the planner's alternatives to try (see plan_buffer_choices)
  double stress = 0;     // electrical stress of the net (1 + worst excess ratio at its driver or sinks; 0 within limits)
};
const Buffer* combinational(Node n, const Inventory& cells) {
  const auto io = n.get_subnode_io();
  if (!io) {
    return nullptr;
  }
  const auto it = cells.find(std::string(io->get_name()));
  return it == cells.end() ? nullptr : &it->second;
}
bool identity(const Buffer& cell) { return cell.inputs.size() == 1 && liberty::cell_truth(cell) == uint64_t{0xaaaaaaaaaaaaaaaa}; }
bool matches_dont_use(const std::string& name, const Options& options) {
  return std::any_of(options.resize_dont_use.begin(), options.resize_dont_use.end(),
                     [&](const auto& pattern) { return fnmatch(pattern.c_str(), name.c_str(), 0) == 0; });
}
const Buffer* buffer(Node n, const Inventory& cells) {
  const auto* cell = combinational(n, cells);
  return cell && identity(*cell) ? cell : nullptr;
}
// The loads of a constant never switch, so no number of them needs a buffer.
bool constant(Node n, const Options& options) {
  const auto io = n.get_subnode_io();
  return io && std::ranges::any_of(options.technology().cells.constants, [&](const auto& cell) { return cell.name == io->get_name(); });
}
bool fixed(Node n) {
  const auto p = n.attr(attrs::place);
  return p.has() && (p.get().status == Ann_place::Status::FIXED || p.get().status == Ann_place::Status::LOCKED);
}
bool keep_structure(Node n) { return fixed(n) || n.attr(attrs::user_cell).has(); }
bool can_size(Node n, const Options& options) { return !fixed(n) && (options.size_explicit_cells || !n.attr(attrs::user_cell).has()); }
Pin input(Node n, const Buffer& cell) { return n.get_sink_pin(cell.inputs.front()).get_driver_pin(); }
Pin output(Node n, const Buffer& cell) { return n.get_driver_pin(cell.output); }
std::vector<Pin> sinks(Pin driver) {
  std::vector<Pin> result;
  for (const auto& e : driver.out_edges()) {
    result.push_back(e.sink);
  }
  return result;
}
Inventory inventory(const Options& options, const physical::Technology& tech, const physical::Floorplan* frame) {
  Multirow_options controls;
  controls.access = options.row_access ? &*options.row_access : nullptr;
  controls.templates = &options.multirow_templates;
  if (!frame) {
    frame = options.previous.get();
  }
  if (frame) {
    controls.core_origins = first_core_rows(*frame);
  }
  Inventory result;
  const routing::Row_pin_access access(tech, options.legroute_options.route_layers);
  for (auto cell : options.technology().cells.combinational) {
    if (cell.physical_barrier || !tech.macros.contains(cell.name) || !liberty::cell_truth(cell)) {
      continue;
    }
    const auto& macro = tech.macros.at(cell.name);
    std::vector<std::string_view> pins(cell.inputs.begin(), cell.inputs.end());
    pins.emplace_back(cell.output);
    if (!macro.klass.starts_with("CORE") || !access.allows(macro, pins)
        || (frame && !frame->rows.empty() && !has_compatible_rows(tech, *frame, cell.name, controls))) {
      continue;
    }
    result.emplace(cell.name, std::move(cell));
  }
  return result;
}
// Protect all combinational logic upstream of clock/reset sinks, including a whole tree
// when it branches into both a protected net and a data net. Conservative name
// matching covers uncharacterized macros and primary clocks too. Pre-CTS
// callers always protect reset cones; the old repair-reset override is rejected.
// Liberty parses are expensive and independent of the graph: floorplan repair scans once.
Special_pins scan_special_pins(const std::string& libs, bool protect_reset) { return scan_special_pins(liberty::Cell_library(libs), protect_reset); }
Special_pins scan_special_pins(const liberty::Cell_library& library, bool protect_reset) {
  Special_pins special;
  auto state = library.dffs;
  const auto async = library.async_dffs;
  state.insert(state.end(), async.begin(), async.end());
  const auto latch = library.latches;
  state.insert(state.end(), latch.begin(), latch.end());
  for (const auto& c : state) {
    special[c.name] = {c.clk_pin};
    if (protect_reset) {
      special[c.name].insert({c.reset0_pin, c.reset1_pin});
    }
  }
  // A clock gate's enable and test inputs are data: the timer checks them like a flop's D (the "gated clock" group).
  // Seeding protection at these inputs would freeze the enable cone and its unary branches, preventing repair
  // from sizing or buffering those data paths.
  // LHD_PROTECT_ICG_ENABLE=1 restores the old seeds, for A/B runs.
  const bool protect_enable = livehd::debug::env<"LHD_PROTECT_ICG_ENABLE">() != nullptr;
  for (const auto& c : library.icgs) {
    special[c.name] = {c.clk_pin};
    if (protect_enable) {
      special[c.name].insert({c.en_pin, c.test_pin});
    }
  }
  for (const auto& cell : library.memories) {
    for (const auto& pin : cell.pins) {
      if (pin.clock_input) {
        special[cell.name].insert(pin.name);
      }
    }
  }
  return special;
}
std::set<std::string> protected_buffers(hhds::Graph& graph, const Inventory& cells, const Special_pins& special, bool protect_reset,
                                        const std::string& control_ports, const Timing_feedback* timing, const std::set<std::string>& sampled_enables) {
  std::set<std::string> protected_names;
  // Protection is keyed by instance name, but control trees pass through unnamed wiring nodes. Every unnamed node
  // keyed as "" made one shared entry: once any control tree crossed an unnamed node, every buffer driven by ANY
  // unnamed node was protected, and repair could never touch it.
  const auto key = [](const Node& n) {
    const auto name = n.get_name();
    return name.empty() ? std::format("#unnamed:{}", n.get_debug_nid()) : std::string(name);
  };
  gu::visit_published_clock_drivers(graph, [&](const Pin& pin) {
    const auto node = pin.get_master_node();
    protected_names.insert(node.is_input_node() ? "@port:" + std::string(pin.get_pin_name()) : key(node));
  });
  const auto roots = prects_library("", control_ports);
  for (const auto& port : roots.ports) {
    protected_names.insert("@port:" + port);
  }
  std::set<uint64_t> visited;
  const auto protect = [&](auto&& self, Pin driver) -> void {
    if (driver.is_invalid() || driver.is_const()) {
      return;
    }
    auto n = driver.get_master_node();
    if (n.is_input_node()) {
      protected_names.emplace("@port:" + std::string(driver.get_pin_name()));
      return;
    }
    // The physical tree identifies every driver. Walking through a published gate
    // would wrongly protect the logic driving its enable as clock distribution.
    if (gu::is_published_clock_driver(driver)) {
      return;
    }
    const auto* b = combinational(n, cells);
    if (!visited.insert(n.get_debug_nid()).second) {
      return;
    }
    protected_names.emplace(key(n));
    const auto op = gu::type_op_of(n);
    const bool wiring = !n.get_subnode_io() && op != Ntype_op::Flop && op != Ntype_op::Latch && op != Ntype_op::Memory;
    if (b || wiring) {
      for (auto sink : n.inp_sorted_pins()) {
        // Only stop this walk at the proven enable input. A separate clock
        // or reset use of the same source still protects its entire tree.
        if (!sampled_enables.empty() && sampled_enables.contains(physical_label(sink))) {
          continue;
        }
        for (auto upstream : sink.get_driver_pins()) {
          self(self, upstream);
        }
      }
    }
  };
  if (!roots.override_controls) {
    for (auto driver : graph.get_input_node().out_sorted_pins()) {
      const auto mask = attrs::signal_clock | (protect_reset ? attrs::signal_reset : 0);
      if (gu::signal_roles_of(driver) & mask) {
        protect(protect, driver);
      }
    }
  }
  for (auto n : graph.body().nodes()) {
    const auto io = n.get_subnode_io();
    if (!roots.override_controls) {
      for (auto driver : n.out_sorted_pins()) {
        const auto mask = attrs::signal_clock | (protect_reset ? attrs::signal_reset : 0);
        if (gu::signal_roles_of(driver) & mask) {
          protect(protect, driver);
        }
      }
    }
    for (auto sink : n.inp_sorted_pins()) {
      std::string name(sink.get_pin_name());
      if (io) {
        for (const auto& decl : io->get_input_pin_decls()) {
          if (decl.port_id == sink.get_port_id()) {
            name = decl.name;
          }
        }
      }
      const auto op = gu::type_op_of(n);
      const auto off = sink.get_port_id() % Ntype::Memory_port_stride;
      const auto* timed = timing == nullptr ? nullptr : timing->find_label(std::string(n.get_name()) + ":" + name);
      if ((timed != nullptr && timed->clock)
          || (!roots.override_controls
              && ((op == Ntype_op::Memory && (off == 2 || off == 14))
                  || ((op == Ntype_op::Flop || op == Ntype_op::Latch)
                      && (Ntype::get_sink_name(op, sink.get_port_id()) == "clock_pin"
                          || (protect_reset && Ntype::get_sink_name(op, sink.get_port_id()) == "reset_pin")))
                  || (io && special.contains(std::string(io->get_name())) && special.at(std::string(io->get_name())).contains(name))))) {
        for (auto driver : sink.get_driver_pins()) {
          protect(protect, driver);
        }
      }
    }
  }
  // A control tree can branch into a buffered data-looking sink. Protect all
  // unary distribution branches, not just the ancestry of a recognized leaf.
  std::unordered_map<std::string, std::vector<std::string>> branches;
  for (auto n : graph.body().nodes()) {
    const auto* cell = combinational(n, cells);
    if (!cell || cell->inputs.size() != 1) {
      continue;
    }
    const auto truth = liberty::cell_truth(*cell);
    if (!truth || (*truth != 0xaaaaaaaaaaaaaaaaULL && *truth != 0x5555555555555555ULL)) {
      continue;
    }
    for (auto driver : n.get_sink_pin(cell->inputs.front()).get_driver_pins()) {
      const auto from = driver.get_master_node();
      branches[from.is_input_node() ? "@port:" + std::string(driver.get_pin_name()) : key(from)].emplace_back(key(n));
    }
  }
  std::vector<std::string> pending(protected_names.begin(), protected_names.end());
  for (size_t i = 0; i < pending.size(); ++i) {
    if (auto found = branches.find(pending[i]); found != branches.end()) {
      for (const auto& name : found->second) {
        if (protected_names.insert(name).second) {
          pending.push_back(name);
        }
      }
    }
  }
  return protected_names;
}
std::set<std::string> protected_buffers(hhds::Graph& graph, const Inventory& cells, const std::string& libs, bool protect_reset,
                                        const std::string& control_ports) {
  auto special = scan_special_pins(libs, protect_reset);
  return protected_buffers(graph, cells, special, protect_reset, control_ports);
}
void write_eco_floorplan(const physical::Floorplan& floorplan, const std::string& path) {
  auto frame = floorplan;
  std::erase_if(frame.components, [](const auto& c) { return c.place.status != Ann_place::Status::FIXED && c.place.status != Ann_place::Status::LOCKED; });
  for (auto& port : frame.terminals) {
    port.status = Ann_place::Status::FIXED;
  }
  physical::write_def(frame, path);
}

std::pair<double, double> wire_rc(const Options& options, const physical::Technology& tech) {
  const auto rc = options.signal_wire(tech);
  return {std::max(rc.horizontal_r, rc.vertical_r), std::max(rc.horizontal_c, rc.vertical_c)};
}
double wire_limit(const Buffer& b, double r, double c) {
  if (!(r > 0 && c > 0 && b.intrinsic_ps > 0)) {
    return std::numeric_limits<double>::infinity();
  }
  const double cap = b.input_capacitance_ff.empty() ? 0 : b.input_capacitance_ff.front();
  const double intrinsic = b.intrinsic_ps + b.resistance_ohm * cap * 1e-3;
  double length = std::sqrt(2 * intrinsic / (r * c * 1e-3));
  if (b.max_capacitance_ff && *b.max_capacitance_ff > cap) {
    length = std::min(length, (*b.max_capacitance_ff * 0.9 - cap) / c);
  }
  return std::max(length, 1e-6);
}
std::string physical_label(Pin p) {
  auto n = p.get_master_node();
  if (n.is_output_node() || n.is_input_node()) {
    return std::string(p.get_pin_name());
  }
  if (const auto io = n.get_subnode_io()) {
    const auto& decls = p.is_driver() ? io->get_output_pin_decls() : io->get_input_pin_decls();
    for (const auto& d : decls) {
      if (d.port_id == p.get_port_id()) {
        return std::string(n.get_name()) + ":" + d.name;
      }
    }
  }
  return {};
}
using Rc_index = std::unordered_map<Pin_label, const physical::Rc_net*>;
bool needs_repair(Node n, const Inventory& cells, const Timing_feedback& timing, const Result& state, double limit_dbu, const Rc_index& nets) {
  const auto io = n.get_subnode_io();
  if (!io || io->get_output_pin_decls().size() != 1) {
    return false;
  }
  auto out = n.try_get_driver_pin(io->get_output_pin_decls().front().port_id);
  if (out.is_invalid() || gu::bits_of(out) != 1) {
    return false;
  }
  const auto label = physical_label(out);
  const auto found = nets.find(label);
  if (found == nets.end()) {
    return false;
  }
  const auto* physical = found->second;
  if (physical->nodes.size() && std::count_if(physical->nodes.begin(), physical->nodes.end(), [](const auto& p) { return !p.pin.empty(); }) > 4) {
    return true;
  }
  const auto point = state.pin_locations.find(label);
  if (point != state.pin_locations.end()) {
    for (const auto& p : physical->nodes) {
      const auto xy = state.pin_locations.find(p.pin);
      if (xy != state.pin_locations.end()
          && std::abs(xy->second.first - point->second.first) + std::abs(xy->second.second - point->second.second) > limit_dbu) {
        return true;
      }
    }
  }
  const auto* c = combinational(n, cells);
  const auto pin = timing.find_label(label);
  if (c && pin != nullptr) {
    const auto& p = *pin;
    if (c->max_capacitance_ff && p.load_ff && *p.load_ff > *c->max_capacitance_ff) {
      return true;
    }
    if (c->max_transition_ps && p.slew && *p.slew * timing.time_unit_ps > *c->max_transition_ps) {
      return true;
    }
    if (c->max_fanout && sinks(out).size() > *c->max_fanout) {
      return true;
    }
  }
  return false;
}
// First-order Liberty delay estimate is a proposal heuristic only. Fresh STA
// (including the changed input capacitance) remains the acceptance authority.
double drive_cost(const Buffer& cell, double load_ff) { return cell.intrinsic_ps + cell.resistance_ohm * load_ff * 1e-3; }
double drive_stress(const auto& cell, const Timing_feedback::Pin& pin, double time_unit_ps) {
  double stress = 0;
  if (cell.max_capacitance_ff && *cell.max_capacitance_ff > 0 && pin.load_ff) {
    stress = std::max(stress, *pin.load_ff / *cell.max_capacitance_ff);
  }
  if (cell.max_transition_ps && *cell.max_transition_ps > 0 && pin.slew) {
    stress = std::max(stress, *pin.slew * time_unit_ps / *cell.max_transition_ps);
  }
  return stress;
}
// Sensitivity of each sink arrival to its input capacitance: source drive R
// plus the resistance along its physical RC-tree path. This prevents an upsize
// from fixing its own output while overloading a weak, distant upstream gate.
std::unordered_map<std::string, double> input_resistance(hhds::Graph& graph, const Inventory& cells, const Result& placed,
                                                         const std::vector<liberty::Output_drive>& output_drives) {
  std::map<std::pair<std::string, std::string>, double> sequential_drives;
  for (const auto& drive : output_drives) {
    if (drive.sequential && (drive.resistance_ohm > 0 || drive.intrinsic_ps > 0)) {
      sequential_drives.emplace(std::pair{drive.name, drive.output}, drive.resistance_ohm);
    }
  }
  std::unordered_map<std::string, double> drivers;
  for (auto n : graph.body().nodes()) {
    if (const auto* c = combinational(n, cells)) {
      drivers.emplace(physical_label(output(n, *c)), c->resistance_ohm);
    } else if (const auto io = n.get_subnode_io()) {
      for (const auto& decl : io->get_output_pin_decls()) {
        const auto drive = sequential_drives.find({std::string(io->get_name()), decl.name});
        if (drive == sequential_drives.end()) {
          continue;
        }
        const auto pin = n.try_get_driver_pin(decl.port_id);
        if (!pin.is_invalid()) {
          drivers.emplace(physical_label(pin), drive->second);
        }
      }
    }
  }
  std::unordered_map<std::string, double> result;
  for (const auto& net : placed.parasitics->nets) {
    if (net.nodes.empty()) {
      continue;
    }
    std::vector<std::vector<std::pair<unsigned, double>>> adjacent(net.nodes.size());
    for (const auto& edge : net.edges) {
      if (edge.from >= adjacent.size() || edge.to >= adjacent.size() || edge.resistance_ohm < 0 || !std::isfinite(edge.resistance_ohm)) {
        throw std::runtime_error("invalid repair RC-tree edge");
      }
      adjacent[edge.from].emplace_back(edge.to, edge.resistance_ohm);
      adjacent[edge.to].emplace_back(edge.from, edge.resistance_ohm);
    }
    const auto root = std::find_if(net.nodes.begin(), net.nodes.end(), [&](const auto& p) { return p.pin == net.driver; });
    if (root == net.nodes.end()) {
      throw std::runtime_error("repair RC tree has no driver");
    }
    const auto source = drivers.find(net.driver);
    const double drive_r = source == drivers.end() ? 0 : source->second;
    std::vector<double> resistance(net.nodes.size(), -1);
    std::vector<unsigned> pending{static_cast<unsigned>(root - net.nodes.begin())};
    resistance[pending.front()] = drive_r;
    for (size_t i = 0; i < pending.size(); ++i) {
      const auto n = pending[i];
      if (!net.nodes[n].pin.empty()) {
        result.emplace(net.nodes[n].pin, resistance[n]);
      }
      for (const auto& [next, r] : adjacent[n]) {
        if (resistance[next] < 0) {
          resistance[next] = resistance[n] + r;
          pending.push_back(next);
        }
      }
    }
  }
  return result;
}
std::vector<Edit> edits(hhds::Graph& graph, const Inventory& cells, const Timing_feedback& timing, const std::set<std::string>& protected_names,
                        const Result& placed, const Options& options, const physical::Technology& tech,
                        const std::vector<liberty::Output_drive>* scanned_drives = nullptr, bool repair_only = false, bool size_only = false) {
  const bool repair_violations = repair_only && timing.electrical_pin_feedback;
  const auto output_drives = !timing.has_pins() ? std::vector<liberty::Output_drive>{} : scanned_drives ? *scanned_drives : options.technology().cells.drives;
  const auto input_r = !timing.has_pins() ? std::unordered_map<std::string, double>{} : input_resistance(graph, cells, placed, output_drives);
  std::vector<Node> buffers;
  for (auto n : graph.body().nodes()) {
    if (combinational(n, cells) && can_size(n, options) && !protected_names.contains(std::string(n.get_name()))) {
      buffers.push_back(n);
    }
  }
  const auto critical = [&](const Node& n) {
    const auto stem = std::format("{}__n{}:", gu::default_instance_name(n), n.get_debug_nid());
    return std::any_of(timing.path.begin(), timing.path.end(),
                       [&](const auto& p) { return p.starts_with(stem) || p.starts_with(std::string(n.get_name()) + ":"); });
  };
  std::set<uint64_t> critical_nodes;
  for (auto n : buffers) {
    if (critical(n)) {
      critical_nodes.insert(n.get_debug_nid());
    }
  }
  struct Node_priority {
    std::pair<double, double> score;
    bool critical;
    std::string name;
  };
  Rc_index nets;
  nets.reserve(placed.parasitics->nets.size());
  for (const auto& net : placed.parasitics->nets) {
    nets.emplace(net.driver, &net);
  }
  // The worst electrical excess at the SINKS of a driver's net (1 + excess ratio, 0 within limits). A strong
  // driver of a long, heavily loaded net keeps its own output slew low while the far sinks see a slew many
  // times the library limit; ranking by the driver pin alone let the budget go to milder nets first and left
  // the worst ones (588/146-load decode nets) with nothing.
  const auto sink_stress = [&](const std::string& label) {
    double worst = 0;
    const auto found = nets.find(label);
    if (found == nets.end()) {
      return worst;
    }
    for (const auto& node : found->second->nodes) {
      if (node.pin.empty() || node.pin == label) {
        continue;
      }
      if (const auto* p = timing.find_label(node.pin); p != nullptr && p->electrical_excess > 0) {
        worst = std::max(worst, 1 + p->electrical_excess);
      }
    }
    return worst;
  };
  std::unordered_map<uint64_t, Node_priority> priorities;
  priorities.reserve(buffers.size());
  // These graph/name/feedback lookups do not mutate the graph. Compute them
  // once instead of rebuilding long physical labels in every sort comparison.
  // Keep sorting the original Node vector with the same comparison sequence,
  // including its name tie-break, so equivalent keys retain the old permutation.
  for (const auto& n : buffers) {
    const auto* c = combinational(n, cells);
    const auto p = timing.find_label(physical_label(output(n, *c)));
    const double stress = p == nullptr ? 0 : drive_stress(*c, *p, timing.time_unit_ps);
    const double slack = p == nullptr ? 0 : -p->slack.value_or(0);
    priorities.emplace(n.get_debug_nid(), Node_priority{
                                              {stress > 1 ? stress : 0, slack},
                                              critical_nodes.contains(n.get_debug_nid()), std::string(n.get_name())
    });
  }
  std::sort(buffers.begin(), buffers.end(), [&](const auto& a, const auto& b) {
    const auto& pa = priorities.at(a.get_debug_nid());
    const auto& pb = priorities.at(b.get_debug_nid());
    if (pa.score != pb.score) {
      return pa.score > pb.score;
    }
    return pa.critical != pb.critical ? pa.critical > pb.critical : pa.name < pb.name;
  });
  std::map<std::string, std::vector<const Buffer*>> ladders;
  std::map<std::string, std::optional<uint64_t>> truths;  // one truth table per cell, not per pair
  for (const auto& [name, c] : cells) {
    truths.emplace(name, liberty::cell_truth(c));
  }
  for (const auto& [master, current] : cells) {
    auto& ladder = ladders[master];
    const auto truth = truths.at(master);
    for (const auto& [name, c] : cells) {
      if (name != master && c.inputs == current.inputs && c.output == current.output && c.footprint == current.footprint && truths.at(name) == truth
          && (!size_only || truth.has_value()) && !matches_dont_use(name, options)) {
        ladder.push_back(&c);
      }
    }
    std::sort(ladder.begin(), ladder.end(), [](const auto* a, const auto* b) { return std::tie(a->area, a->name) < std::tie(b->area, b->name); });
  }
  const Buffer* preferred = nullptr;
  for (const auto& [name, c] : cells) {
    if (identity(c) && !matches_dont_use(name, options) && (!preferred || std::tie(c.area, name) < std::tie(preferred->area, preferred->name))) {
      preferred = &c;
    }
  }
  const auto [wire_r, wire_c] = wire_rc(options, tech);
  const double limit_dbu = preferred ? wire_limit(*preferred, wire_r, wire_c) * tech.dbu : std::numeric_limits<double>::infinity();
  const double min_effort = std::clamp(options.repair_tree_min_effort, 0.0, 1.0);
  const double wns_native = timing.wns ? *timing.wns : 0.0;
  std::vector<Edit> result;
  // Interleave action classes so a bounded search does not spend its entire
  // budget sizing a long chain before it ever considers removing/rebuilding it.
  for (auto n : buffers) {
    const auto* current = combinational(n, cells);
    const auto feedback = timing.find_label(physical_label(output(n, *current)));
    if (repair_violations && feedback != nullptr && feedback->slack && *feedback->slack >= 0 && feedback->violations == 0 && feedback->electrical_excess <= 1e-6
        && drive_stress(*current, *feedback, timing.time_unit_ps) <= 1) {
      // An unrelated electrical violation must not launch hundreds of area
      // recovery edits on otherwise healthy gates. Explicit recovery keeps
      // its separate path; ordinary repair spends work on actual violations.
      continue;
    }
    const bool is_buffer = identity(*current);
    const bool removable = is_buffer && !n.attr(attrs::user_cell).has();
    if (removable) {
      result.push_back({"remove", std::string(n.get_name()), {}, 0});
    }
    auto ladder = ladders.at(current->name);
    std::vector<double> upstream;
    for (const auto& pin : current->inputs) {
      const auto r = input_r.find(physical_label(n.get_sink_pin(pin)));
      upstream.push_back(r == input_r.end() ? 0 : r->second);
    }
    const auto pin = timing.find_label(physical_label(output(n, *current)));
    const auto load = pin != nullptr ? pin->load_ff.value_or(0) : 0;
    const auto candidate_cost = [&](const Buffer* c) {
      double input_delay = -std::numeric_limits<double>::infinity();
      for (size_t i = 0; i < upstream.size(); ++i) {
        const auto from = i < current->input_capacitance_ff.size() ? current->input_capacitance_ff[i] : 0;
        const auto to = i < c->input_capacitance_ff.size() ? c->input_capacitance_ff[i] : from;
        input_delay = std::max(input_delay, (to - from) * upstream[i] * 1e-3);
      }
      return drive_cost(*c, load) + (upstream.empty() ? 0 : input_delay);
    };
    if (pin != nullptr && pin->load_ff) {
      std::stable_sort(ladder.begin(), ladder.end(), [&](const auto* a, const auto* b) {
        const bool recover_area = pin->slack.value_or(0) > 0 && drive_stress(*current, *pin, timing.time_unit_ps) <= 1;
        const double budget = .5 * pin->slack.value_or(0) * timing.time_unit_ps;
        const auto cost = [&](const Buffer* c) {
          const auto delay = candidate_cost(c);
          return std::tuple{bool(c->max_capacitance_ff && load > *c->max_capacitance_ff) || (recover_area && delay > drive_cost(*current, load) + budget),
                            recover_area ? c->area : delay, recover_area ? delay : c->area, c->name};
        };
        return cost(a) < cost(b);
      });
      // The smallest cell that covers the slack deficit preserves the growth budget for later drivers.
      // If none covers it, maximize gain per added area among cells that achieve at least half the largest gain.
      const double deficit = -pin->slack.value_or(0) * timing.time_unit_ps;
      if (options.resize_pick == "cover" && deficit > 0 && !ladder.empty()) {
        const double now = drive_cost(*current, load);
        const auto legal = [&](const Buffer* c) { return !(c->max_capacitance_ff && load > *c->max_capacitance_ff); };
        double best = 0;
        for (const auto* c : ladder) {
          if (legal(c)) {
            best = std::max(best, now - candidate_cost(c));
          }
        }
        const Buffer* pick = nullptr;
        for (const auto* c : ladder) {  // smallest area that covers the deficit
          if (legal(c) && now - candidate_cost(c) >= deficit && (!pick || std::tie(c->area, c->name) < std::tie(pick->area, pick->name))) {
            pick = c;
          }
        }
        if (!pick && best > 1e-6) {
          double pick_ratio = -1;
          for (const auto* c : ladder) {
            const double gain = now - candidate_cost(c);
            if (!legal(c) || gain < .5 * best) {
              continue;
            }
            const double ratio = gain / std::max(c->area - current->area, 1e-9);
            if (ratio > pick_ratio + 1e-12 || (std::abs(ratio - pick_ratio) <= 1e-12 && c->area < pick->area)) {
              pick = c;
              pick_ratio = ratio;
            }
          }
        }
        if (pick) {
          std::stable_partition(ladder.begin(), ladder.end(), [&](const Buffer* c) { return c == pick; });
        }
      }
    }
    for (const auto* c : ladder) {
      result.push_back({is_buffer ? "resize" : "gate_resize",
                        std::string(n.get_name()),
                        c->name,
                        0,
                        drive_cost(*current, load) - candidate_cost(c),
                        {},
                        {},
                        1,
                        pin != nullptr ? drive_stress(*current, *pin, timing.time_unit_ps) : 0.0});
    }
    if (removable) {
      // Existing excluded masters still need characterization and may be
      // removed. Rebuilding would create new instances, so use allowed cells.
      if (!matches_dont_use(current->name, options)) {
        result.push_back({"rebuild", std::string(n.get_name()), current->name, 2});
      }
      if (!ladder.empty()) {
        result.push_back({"rebuild", std::string(n.get_name()), ladder.back()->name, 4});
      }
    }
  }
  if (size_only) {
    return result;
  }
  if (timing.has_pins() && preferred) {
    std::map<std::pair<std::string, std::string>, const liberty::Output_drive*> state_drives;
    for (const auto& drive : output_drives) {
      if (drive.sequential && (drive.resistance_ohm > 0 || drive.intrinsic_ps > 0)) {
        state_drives.emplace(std::pair{drive.name, drive.output}, &drive);
      }
    }
    std::unordered_map<std::string, Node> nodes;
    for (auto n : graph.body().nodes()) {
      if (!n.get_name().empty()) {
        nodes.emplace(std::string(n.get_name()), n);
      }
    }
    std::unordered_map<std::string, bool> forest_needed;
    const auto needs_forest_repair = [&](const physical::Rc_net& root) {
      if (const auto known = forest_needed.find(root.driver); known != forest_needed.end()) {
        return known->second;
      }
      std::vector<const physical::Rc_net*> pending{&root};
      std::set<std::string> visited;
      const auto needed = [&] {
        for (size_t cursor = 0; cursor < pending.size(); ++cursor) {
          const auto& net = *pending[cursor];
          if (!visited.insert(net.driver).second) {
            continue;
          }
          const auto colon = net.driver.rfind(':');
          if (colon != std::string::npos) {
            const auto node = nodes.find(net.driver.substr(0, colon));
            if (node != nodes.end()) {
              const auto pin = timing.find_label(net.driver);
              if (pin == nullptr) {
                return true;
              }
              const auto exceeds = [&](const auto& model) {
                const auto fanout = std::count_if(net.nodes.begin(), net.nodes.end(), [](const auto& p) { return !p.pin.empty(); }) - 1;
                return (model.max_fanout && fanout > *model.max_fanout) || drive_stress(model, *pin, timing.time_unit_ps) > 1;
              };
              if (const auto* cell = combinational(node->second, cells); cell && exceeds(*cell)) {
                return true;
              }
              const auto io = node->second.get_subnode_io();
              if (io) {
                const auto model = state_drives.find({std::string(io->get_name()), net.driver.substr(colon + 1)});
                if (model != state_drives.end() && exceeds(*model->second)) {
                  return true;
                }
              }
            }
          }
          for (const auto& point : net.nodes) {
            if (point.pin.empty()) {
              continue;
            }
            const auto pin = timing.find_label(point.pin);
            if (pin == nullptr || !pin->slack || *pin->slack < 0 || pin->violations || pin->electrical_excess > 1e-6) {
              return true;
            }
            if (point.pin == net.driver) {
              continue;
            }
            const auto split = point.pin.rfind(':');
            if (split == std::string::npos) {
              continue;
            }
            const auto node = nodes.find(point.pin.substr(0, split));
            if (node == nodes.end() || keep_structure(node->second)) {
              continue;
            }
            if (const auto* b = buffer(node->second, cells)) {
              const auto next = nets.find(physical_label(output(node->second, *b)));
              if (next == nets.end()) {
                return true;
              }
              pending.push_back(next->second);
            }
          }
        }
        return false;
      }();
      forest_needed.emplace(root.driver, needed);
      if (!needed) {
        for (const auto& driver : visited) {
          forest_needed.emplace(driver, false);
        }
      }
      return needed;
    };
    for (const auto& net : placed.parasitics->nets) {
      if (repair_violations && timing.wns && *timing.wns >= 0 && !needs_forest_repair(net)) {
        continue;
      }
      const auto colon = net.driver.rfind(':');
      std::string owner;
      const Buffer* cell = nullptr;
      if (colon == std::string::npos) {
        owner = "__port_" + net.driver;
        if (protected_names.contains("@port:" + net.driver)) {
          continue;
        }
      } else {
        owner = net.driver.substr(0, colon);
        const auto node = nodes.find(owner);
        if (node == nodes.end() || protected_names.contains(owner) || constant(node->second, options)) {
          continue;
        }
        // Movable buffer chains belong to their upstream forest. Fixed buffers
        // remain drivers and may have their downstream loads repaired.
        if (const auto* b = buffer(node->second, cells); b && !keep_structure(node->second) && sinks(output(node->second, *b)).size() <= 1) {
          continue;
        }
        cell = combinational(node->second, cells);
      }
      const auto pin = timing.find_label(net.driver);
      if (pin != nullptr && pin->clock) {
        continue;
      }
      const bool critical_net = pin != nullptr && pin->slack.value_or(0) < 0;
      const liberty::Output_drive* state_drive = nullptr;
      if (!cell && colon != std::string::npos) {
        const auto node = nodes.find(owner);
        const auto io = node == nodes.end() ? nullptr : node->second.get_subnode_io();
        const auto model = io ? state_drives.find({std::string(io->get_name()), net.driver.substr(colon + 1)}) : state_drives.end();
        if (model != state_drives.end()) {
          state_drive = model->second;
        }
      }
      const bool characterize_source = cell || state_drive;
      const auto sink_count = std::count_if(net.nodes.begin(), net.nodes.end(), [](const auto& p) { return !p.pin.empty(); }) - 1;
      // A characterized gate or state output does not need a fanout-four tree merely because
      // it has several loads. Repair electrical violations, critical long
      // wires, or removable existing chains; leave healthy positive-slack nets
      // alone. Unknown sources retain the conservative fanout fallback.
      std::string reason;
      const auto why = [&](const char* clause) {
        if (reason.find(clause) == std::string::npos) {
          reason += reason.empty() ? clause : std::string(",") + clause;
        }
      };
      // How critical this net is: 0 (no slack problem) to 1 (the worst slack of the design).
      const double crit = pin != nullptr && pin->slack && *pin->slack < 0 && wns_native < 0 ? std::clamp(*pin->slack / wns_native, 0.0, 1.0) : 0.0;
      bool needed = (!characterize_source || critical_net) && sink_count > 3;
      if (needed) {
        why("fanout4");
      }
      const auto max_fanout = cell ? cell->max_fanout : state_drive ? state_drive->max_fanout : std::nullopt;
      if (max_fanout && sink_count > *max_fanout) {
        needed = true;
        why("max_fanout");
      }
      if (state_drive && pin != nullptr && drive_stress(*state_drive, *pin, timing.time_unit_ps) > 1) {
        needed = true;
        why("stress");
      }
      double net_stress = 0;
      if (cell && pin != nullptr && drive_stress(*cell, *pin, timing.time_unit_ps) > 1) {
        needed = true;
        net_stress = drive_stress(*cell, *pin, timing.time_unit_ps);
        why("stress");
      }
      if (state_drive && pin != nullptr) {
        net_stress = std::max(net_stress, drive_stress(*state_drive, *pin, timing.time_unit_ps));
      }
      // A far sink past its max_transition (a long, heavily loaded net whose strong driver keeps its own output
      // slew low) needs a tree as much as an overloaded driver does.
      if (const double s = sink_stress(net.driver); s > 1) {
        needed = true;
        net_stress = std::max(net_stress, s);
        why("sink_slew");
      }
      const auto root = placed.pin_locations.find(net.driver);
      for (const auto& p : net.nodes) {
        if (p.pin.empty() || p.pin == net.driver) {
          continue;
        }
        const auto split = p.pin.rfind(':');
        if (split != std::string::npos) {
          const auto child = nodes.find(p.pin.substr(0, split));
          if (child != nodes.end() && buffer(child->second, cells) && !keep_structure(child->second)) {
            needed = true;
            why("chain");
          }
        }
        const auto xy = placed.pin_locations.find(p.pin);
        if (root != placed.pin_locations.end() && xy != placed.pin_locations.end() && (!characterize_source || critical_net)
            && std::abs(xy->second.first - root->second.first) + std::abs(xy->second.second - root->second.second) > limit_dbu) {
          needed = true;
          why("long");
        }
      }
      if (needed) {
        // Nets that break an electrical limit keep every alternative; the others get fewer as they matter less.
        const bool electrical
            = reason.find("stress") != std::string::npos || reason.find("max_fanout") != std::string::npos || reason.find("sink_slew") != std::string::npos;
        const double effort = electrical ? 1.0 : min_effort + (1.0 - min_effort) * crit;
        result.push_back({"tree", owner, preferred->name, 4, 0, net.driver, reason, effort, net_stress});
      }
    }
  } else {
    for (auto n : graph.body().nodes()) {
      if (!n.get_subnode_io() || buffer(n, cells) || fixed(n) || constant(n, options) || protected_names.contains(std::string(n.get_name()))) {
        continue;
      }
      const auto io = n.get_subnode_io();
      if (io->get_output_pin_decls().size() != 1) {
        continue;
      }
      auto p = n.try_get_driver_pin(io->get_output_pin_decls().front().port_id);
      const auto targets = p.is_invalid() ? std::vector<Pin>{} : sinks(p);
      const bool drives_buffer
          = std::any_of(targets.begin(), targets.end(), [&](const auto& sink) { return buffer(sink.get_master_node(), cells) != nullptr; });
      if (p.is_invalid() || gu::bits_of(p) != 1 || (!drives_buffer && !needs_repair(n, cells, timing, placed, limit_dbu, nets))) {
        continue;
      }
      for (const auto& [name, c] : cells) {
        if (!preferred || !identity(c) || c.footprint != preferred->footprint || matches_dont_use(name, options)) {
          continue;
        }
        result.push_back({"tree", std::string(n.get_name()), name, 4});
      }
    }
  }
  std::map<std::string, unsigned> rank;
  std::vector<std::pair<unsigned, Edit>> fair;
  for (auto& edit : result) {
    fair.emplace_back(rank[edit.node]++, std::move(edit));
  }
  std::stable_sort(fair.begin(), fair.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  result.clear();
  for (auto& [round, edit] : fair) {
    (void)round;
    result.push_back(std::move(edit));
  }
  return result;
}
std::shared_ptr<hhds::GraphIO> buffer_io(hhds::Graph& graph, const Buffer& b) {
  return liberty::create_comb_io(*graph.get_io()->get_library(), b.name, b.inputs, b.output);
}
void change_master(Node n, const Buffer& from, const Buffer& to) {
  std::map<std::string, Pin> drivers;
  for (const auto& name : from.inputs) {
    const auto p = n.get_sink_pin(name);
    const auto d = p.get_driver_pins();
    if (d.size() != 1 || gu::bits_of(d.front()) != 1) {
      throw std::runtime_error("gate sizing requires scalar, singly driven inputs");
    }
    drivers.emplace(name, d.front());
  }
  const auto targets = sinks(output(n, from));
  const auto io = buffer_io(*n.get_graph(), to);
  // Port IDs can differ between independently imported black-box declarations.
  for (auto p : n.inp_pins_snapshot()) {
    gu::drop_drivers(p);
  }
  const auto old_output = output(n, from);
  const auto old_roles = gu::signal_roles_of(old_output);
  for (auto p : targets) {
    p.del_sink(old_output);
  }
  n.set_subnode(io);
  for (const auto& name : to.inputs) {
    n.create_sink_pin(name).connect_driver(drivers.at(name));
  }
  auto out = n.create_driver_pin(to.output);
  gu::set_bits(out, 1);
  gu::add_signal_roles(out, old_roles);
  for (auto p : targets) {
    p.connect_driver(out);
  }
}
void change_master(Node n, std::span<const std::string> inputs, const std::string& output, const std::shared_ptr<hhds::GraphIO>& to) {
  std::vector<std::pair<std::string, Pin>> drivers;
  for (const auto& p : n.inp_pins_snapshot()) {
    for (const auto& d : p.get_driver_pins()) {
      const auto name = std::ranges::find(inputs, p.get_pin_name());
      if (name == inputs.end()) {
        throw std::runtime_error(std::format("cell {} has a connection at a pin {} that {} lacks", n.get_name(), p.get_pin_name(), to->get_name()));
      }
      drivers.emplace_back(*name, d);
    }
  }
  const auto old = n.get_driver_pin(output);
  const auto roles = gu::signal_roles_of(old);
  const auto targets = sinks(old);
  for (auto p : targets) {
    p.del_sink(old);
  }
  // The port numbers of the two masters can differ, so nothing stays of the pins.
  for (auto p : n.inp_pins_snapshot()) {
    gu::drop_drivers(p);
    p.del_pin();
  }
  for (auto p : n.out_pins_snapshot()) {
    p.del_pin();
  }
  n.set_subnode(to);
  for (const auto& [name, driver] : drivers) {
    n.create_sink_pin(name).connect_driver(driver);
  }
  auto out = n.create_driver_pin(output);
  gu::set_bits(out, 1);
  gu::add_signal_roles(out, roles);
  for (auto p : targets) {
    p.connect_driver(out);
  }
}
Physical_sink physical_pin(hhds::Graph& graph, const std::string& label, const Node_index& nodes, bool driver) {
  const auto bit = [](const std::string& text, const std::string& prefix) -> std::optional<unsigned> {
    if (!text.starts_with(prefix + "[") || text.back() != ']') {
      return {};
    }
    const auto number = text.substr(prefix.size() + 1, text.size() - prefix.size() - 2);
    unsigned value = 0;
    const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), value);
    return error == std::errc{} && end == number.data() + number.size() ? std::optional<unsigned>{value} : std::nullopt;
  };
  const auto colon = label.rfind(':');
  const auto name = colon == std::string::npos ? label : label.substr(colon + 1);
  if (colon == std::string::npos) {
    for (const auto& p : (driver ? graph.get_io()->get_input_pin_decls() : graph.get_io()->get_output_pin_decls())) {
      if (p.name == name) {
        return {(driver ? graph.get_input_pin(p.name) : graph.get_output_pin(p.name)), 0,
                static_cast<unsigned>(std::max<int64_t>(1, graph.get_io()->get_bits(p.name)))};
      }
    }
    for (const auto& p : (driver ? graph.get_io()->get_input_pin_decls() : graph.get_io()->get_output_pin_decls())) {
      if (const auto b = bit(name, p.name); b) {
        const auto width = static_cast<unsigned>(graph.get_io()->get_bits(p.name));
        if (*b < width) {
          return {(driver ? graph.get_input_pin(p.name) : graph.get_output_pin(p.name)), *b, width, true};
        }
      }
    }
  } else {
    const auto found = nodes.find(label.substr(0, colon));
    if (found == nodes.end()) {
      throw std::runtime_error("physical edit lost instance: " + label);
    }
    auto n = found->second;
    if (const auto io = n.get_subnode_io()) {
      for (const auto& p : (driver ? io->get_output_pin_decls() : io->get_input_pin_decls())) {
        if (p.name == name) {
          return {(driver ? n.get_driver_pin(p.port_id) : n.get_sink_pin(p.port_id)), 0, static_cast<unsigned>(std::max<int64_t>(1, io->get_bits(p.name)))};
        }
      }
      for (const auto& p : (driver ? io->get_output_pin_decls() : io->get_input_pin_decls())) {
        if (const auto b = bit(name, p.name); b) {
          const auto width = static_cast<unsigned>(io->get_bits(p.name));
          if (*b < width) {
            return {(driver ? n.get_driver_pin(p.port_id) : n.get_sink_pin(p.port_id)), *b, width, true};
          }
        }
      }
    } else if (gu::type_op_of(n) == Ntype_op::Memory && name.starts_with(driver ? "out_" : "in_")) {
      const auto open = name.find('[');
      const size_t prefix = driver ? 4 : 3;
      const auto pid_text = name.substr(prefix, open - prefix);
      unsigned pid = 0;
      const auto [end, error] = std::from_chars(pid_text.data(), pid_text.data() + pid_text.size(), pid);
      const auto b = bit(name, std::string(driver ? "out_" : "in_") + pid_text);
      if (error == std::errc{} && end == pid_text.data() + pid_text.size() && b) {
        auto p = driver ? n.get_driver_pin(pid) : n.get_sink_pin(pid);
        const auto width = static_cast<unsigned>(std::max(1, gu::bits_of(driver ? p : p.get_driver_pin())));
        if (*b < width) {
          return {p, *b, width, true};
        }
      }
    }
  }
  throw std::runtime_error("cannot resolve physical repair sink: " + label);
}
Physical_sink physical_sink(hhds::Graph& graph, const std::string& label, const Node_index& nodes) { return physical_pin(graph, label, nodes, false); }
Physical_rewire connect_bit(hhds::Graph& graph, const Physical_sink& sink, Pin driver) {
  const auto old = sink.pin.get_driver_pin();
  if (old.is_invalid()) {
    throw std::runtime_error("undriven repair sink");
  }
  Node mask;
  if (sink.width > 1) {
    mask = gu::create_set_mask(graph, old, driver, sink.bit, sink.bit + 1);
    auto replacement = mask.get_driver_pin(0);
    gu::set_bits(replacement, sink.width);
    if (gu::is_unsign(old)) {
      gu::set_unsign(replacement);
    } else {
      gu::set_sign(replacement);
    }
    driver = replacement;
  }
  gu::drop_drivers(sink.pin);
  sink.pin.connect_driver(driver);
  return {sink.pin, old, mask};
}
void undo_bit_connections(std::vector<Physical_rewire>& edits) {
  // Several edited bits can share one graph pin. Each mask wraps the previous driver.
  for (auto edit = edits.rbegin(); edit != edits.rend(); ++edit) {
    gu::drop_drivers(edit->sink);
    edit->sink.connect_driver(edit->previous);
    if (!edit->mask.is_invalid()) {
      edit->mask.del_node();
    }
  }
  edits.clear();
}
struct Apply_index {
  std::vector<std::string> tree_leaves, tree_instances;
  Node_index nodes;
  std::set<std::string> names;
  std::map<std::string, const physical::Rc_net*> nets;
  std::optional<std::pair<double, double>> rc;
  std::optional<std::map<std::pair<std::string, std::string>, liberty::Output_drive>> output_drives;
  std::unordered_map<std::string, std::string> pin_driver, origins;
  std::map<std::string, double> weights;
  size_t sequential_drivers = 0;
  std::optional<Physical_size> growth_size;
  Apply_index(hhds::Graph& graph, const Result& placed) : weights(placed.net_weights) {
    for (auto n : graph.body().nodes()) {
      if (!n.get_name().empty()) {
        nodes.emplace(std::string(n.get_name()), n);
        names.emplace(n.get_name());
      }
    }
    for (const auto& net : placed.parasitics->nets) {
      nets.emplace(net.driver, &net);
    }
    parasitics = placed.parasitics;
  }
  // The driver of the net a pin is on. Only the removal of a buffer asks, so the map of every pin of the design is built on
  // the first question, not for every trial.
  const std::string* driver_of_pin(const std::string& pin) {
    if (!pins_indexed) {
      pins_indexed = true;
      for (const auto& net : parasitics->nets) {
        for (const auto& p : net.nodes) {
          if (!p.pin.empty()) {
            pin_driver.emplace(p.pin, net.driver);
          }
        }
      }
    }
    const auto found = pin_driver.find(pin);
    return found == pin_driver.end() ? nullptr : &found->second;
  }
  std::shared_ptr<physical::Parasitics> parasitics;
  bool pins_indexed = false;
};
std::optional<Buffer_tree> apply(hhds::Graph& graph, const Inventory& cells, const Edit& edit, const std::set<std::string>& protected_names,
                                 const Result& placed, const Timing_feedback& timing, const Options& options, const physical::Technology& tech,
                                 Apply_index* shared = nullptr, bool preserve_chains = false) {
  const bool size_edit = edit.kind == "resize" || edit.kind == "gate_resize";
  if (size_edit ? options.mutation_policy().no_sizing : !options.buffer_repair_allowed()) {
    return {};
  }
  std::optional<Apply_index> owned;
  if (!shared) {
    owned.emplace(graph, placed);
    shared = &*owned;
  }
  const auto admit_growth = [&](int64_t cells_delta, double area_delta, bool sizing = false) -> std::optional<Physical_size> {
    if (!options.growth_budget) {
      return {};
    }
    if (!shared->growth_size) {
      shared->growth_size = physical_size(graph, tech, nullptr, {}, &options.growth_budget->constants);
    }
    auto proposed = *shared->growth_size;
    proposed.cells = static_cast<uint64_t>(static_cast<int64_t>(proposed.cells) + cells_delta);
    proposed.area_um2 += area_delta;
    // Sizing may use only part of the allowance: the rest is for the buffer trees that sizing cannot replace.
    if (!options.growth_budget->allows(proposed, sizing ? options.growth_budget->sizing_share : 1.0)) {
      ++options.growth_budget->rejected;
      if (edit.kind == "global_buffer") {
        const auto& budget = *options.growth_budget;
        const double factor = 1 + budget.fraction + budget.extra();
        throw std::runtime_error(std::format("physical cell/area growth budget exceeded ({} cells / {:.9f} um2 charged, {:.0f} cells / {:.9f} um2 allowed)",
                                             proposed.charged_cells(), budget.charged_area(proposed),
                                             std::floor(budget.baseline.charged_cells() * factor + 1e-9),
                                             (budget.baseline.area_um2 - budget.baseline.constant_um2) * factor));
      }
      throw std::runtime_error("physical cell/area growth budget exceeded");
    }
    return proposed;
  };
  const auto master_area = [&](const std::string& name) {
    const auto& macro = tech.macros.at(name);
    return macro.width * macro.height;
  };
  std::optional<Physical_sink> source;
  if (!edit.driver.empty()) {
    source = physical_pin(graph, edit.driver, shared->nodes, true);
  }
  auto n = source ? source->pin.get_master_node() : shared->nodes.at(edit.node);
  const auto* current = source ? nullptr : buffer(n, cells);
  if (edit.kind == "resize" || edit.kind == "gate_resize") {
    const auto proposed = admit_growth(0, master_area(edit.master) - master_area(std::string(n.get_subnode_io()->get_name())), true);
    change_master(n, *combinational(n, cells), cells.at(edit.master));
    shared->growth_size = proposed;
    return {};
  }
  if (edit.kind == "remove") {
    const auto driver = input(n, *current);
    if (driver.is_const() || gu::bits_of(driver) != 1) {
      throw std::runtime_error("buffer input is not scalar");
    }
    const auto proposed = admit_growth(-1, -master_area(current->name));
    gu::carry_preroute_exclusion(output(n, *current), driver);
    if (n.attr(attrs::preroute_exclude).has()) {
      driver.attr(attrs::preroute_net_exclude).set();
    }
    for (auto target : sinks(output(n, *current))) {
      gu::drop_drivers(target);
      target.connect_driver(driver);
    }
    shared->weights.erase(physical_label(output(n, *current)));
    shared->nodes.erase(std::string(n.get_name()));
    n.del_node();
    shared->growth_size = proposed;
    return {};
  }
  const auto& b = cells.at(edit.master);
  Pin root = source ? source->pin : current ? input(n, *current) : n.try_get_driver_pin(n.get_subnode_io()->get_output_pin_decls().front().port_id);
  if (root.is_invalid() || root.is_const() || (!source && gu::bits_of(root) != 1)) {
    throw std::runtime_error("buffer tree root is not scalar");
  }
  const auto& nets = shared->nets;
  const auto& node_index = shared->nodes;
  std::vector<Node> removed;
  std::vector<Physical_sink> leaves;
  std::vector<std::string> leaf_names;
  std::set<std::string> visited, leaf_set;
  const auto collect = [&](const std::string& start) {
    std::vector<std::string> pending{start};
    for (size_t cursor = 0; cursor < pending.size(); ++cursor) {
      const auto driver = pending[cursor];
      if (!visited.insert(driver).second) {
        throw std::runtime_error("cycle in physical buffer tree");
      }
      const auto net = nets.find(driver);
      if (net == nets.end()) {
        throw std::runtime_error("missing physical buffer net: " + driver);
      }
      for (const auto& point : net->second->nodes) {
        if (point.pin.empty() || point.pin == driver) {
          continue;
        }
        const auto leaf = physical_sink(graph, point.pin, node_index);
        auto node = leaf.pin.get_master_node();
        // A protected load (a cell whose OUTPUT is a clock or control network: the buffer in front of a RAM's
        // latch enables, a clock gate's logic) is a leaf like any other. What is protected is the cell and the
        // net it drives; this net only feeds it, and refusing the whole tree left a data net with one such load
        // unbuffered (vortex: an address bit on 25 loads across the die, 1.8 ns of wire). It is never absorbed.
        const bool protected_leaf = protected_names.contains(std::string(node.get_name()));
        // Retain distribution forks as timing cut points. Flattening every fork
        // can replace an existing shallow backbone with a long wire-minimal
        // path. Single-load chains remain removable/rebuildable as a unit.
        if (const auto* next = buffer(node, cells); next && !protected_leaf && !preserve_chains && !options.realizing_buffers && edit.kind != "preroute"
                                                    && !keep_structure(node) && leaf.width == 1 && sinks(output(node, *next)).size() <= 1) {
          removed.push_back(node);
          pending.push_back(physical_label(output(node, *next)));
        } else if (leaf_set.insert(point.pin).second) {
          leaves.push_back(leaf);
          leaf_names.push_back(point.pin);
        }
      }
    }
  };
  std::string root_name = source ? edit.driver : physical_label(root);
  if (current) {
    removed.push_back(n);
    const auto entry = physical_label(n.get_sink_pin(current->inputs.front()));
    if (const auto* driver = shared->driver_of_pin(entry)) {
      root_name = *driver;
    }
    collect(physical_label(output(n, *current)));
  } else {
    collect(root_name);
  }
  if (leaves.empty()) {
    throw std::runtime_error("tree leaf count outside repair budget");
  }
  bool preroute_excluded = gu::preroute_net_excluded(root) || root.get_master_node().attr(attrs::preroute_exclude).has();
  for (auto removed_cell : removed) {
    preroute_excluded |= removed_cell.attr(attrs::preroute_exclude).has() || gu::preroute_net_excluded(output(removed_cell, *buffer(removed_cell, cells)));
  }
  for (const auto& leaf : leaves) {
    preroute_excluded |= leaf.pin.get_master_node().attr(attrs::preroute_exclude).has();
  }
  if (edit.kind == "preroute" && preroute_excluded) {
    throw std::runtime_error("pre-route repeater tree reaches an excluded net");
  }
  if (edit.kind == "preroute" || options.realizing_buffers) {
    shared->tree_leaves = leaf_names;
  }
  Node owner = n;
  if (n.is_input_node()) {
    std::vector<Node> members = removed;
    for (const auto& leaf : leaves) {
      const auto node = leaf.pin.get_master_node();
      if (!node.is_output_node()) {
        members.push_back(node);
      }
    }
    if (!members.empty()) {
      // One graph: two nodes are in the same group exactly when their ids are equal.
      const auto group = gu::Color_group::id_of(members.front());
      if (group != 0 && !gu::Color_group::text(members.front()).empty()
          && std::all_of(members.begin(), members.end(), [&](const auto& member) { return gu::Color_group::id_of(member) == group; })) {
        owner = members.front();
      }
    }
  }
  const std::string owner_name = std::string(owner.get_name());
  const auto owner_color = gu::node_color_of(owner);
  // The owner may be one of the cells removed below, so its group and block are taken now, as ids of this graph.
  const auto color_group_id = gu::Color_group::text(owner).empty() ? 0U : gu::Color_group::id_of(owner);
  const auto owner_block_id = gu::Placement_block::text(owner).empty() ? 0U : gu::Placement_block::id_of(owner);
  const auto region_attr = owner.attr(attrs::synth_region_id);
  const auto owner_region = region_attr.has() ? region_attr.get() : 0;
  const auto root_xy = placed.pin_locations.find(root_name);
  if (root_xy == placed.pin_locations.end()) {
    throw std::runtime_error("missing Steiner root pin geometry: " + root_name);
  }
  std::vector<Point> locations;
  std::vector<double> capacitances;
  for (const auto& name : leaf_names) {
    const auto xy = placed.pin_locations.find(name);
    if (xy == placed.pin_locations.end()) {
      throw std::runtime_error("missing Steiner sink geometry: " + name);
    }
    locations.push_back(xy->second);
    const auto pin = timing.find_label(name);
    if (pin != nullptr && pin->clock) {
      throw std::runtime_error("Steiner branch reaches a clock sink");
    }
    capacitances.push_back(pin == nullptr ? 0 : pin->capacitance_ff.value_or(pin->load_ff.value_or(0)));
  }
  if (!shared->rc) {
    shared->rc = wire_rc(options, tech);
  }
  const auto [r, c] = *shared->rc;
  const double input_cap = b.input_capacitance_ff.empty() ? 0 : b.input_capacitance_ff.front();
  const double cap_limit = b.max_capacitance_ff.value_or(std::numeric_limits<double>::infinity()) * 0.9;
  const auto fanout = b.max_fanout ? std::min(edit.fanout, static_cast<unsigned>(std::max(0.0, *b.max_fanout))) : edit.fanout;
  Buffer_tree plan;
  std::vector<const Buffer*> drive_cells{&b};
  // A virtual buffer tree first takes the timing-aware planner (drive ladder, required times), like repair. When that
  // finds nothing to split although the net is electrically overloaded (a timer that misses the far sinks' slew),
  // "virtual_fixed" builds the mapper's fanout- and capacitance-bounded spatial tree regardless of the timer.
  const gcell::Buffer_assignment* assigned = nullptr;
  if (edit.kind == "global_buffer") {
    const auto& grid = *placed.buffer_plan;
    assigned = &grid.buffers.at(edit.driver);
    if (assigned->sinks.size() != leaf_names.size()) {
      throw std::runtime_error("global buffer plan sink count changed");
    }
    std::map<Pin_label, unsigned> leaf_index;
    for (unsigned i = 0; i < leaf_names.size(); ++i) {
      leaf_index.emplace(leaf_names[i], i);
    }
    std::vector<unsigned> indices;
    for (const auto& sink : assigned->sinks) {
      indices.push_back(leaf_index.at(sink));
    }
    const auto translate = [&](const std::vector<int>& loads) {
      std::vector<Buffer_tree::Load> mapped;
      for (int i : loads) {
        mapped.push_back({i < 0, i < 0 ? unsigned(-1 - i) : indices.at(i)});
      }
      return mapped;
    };
    for (const auto& name : assigned->instances) {
      if (shared->names.contains(name)) {
        throw std::runtime_error("global buffer instance already exists: " + name);
      }
    }
    std::map<std::string_view, unsigned> strength{
        {b.name, 0}
    };
    for (const auto& branch : assigned->topology.branches) {
      unsigned choice = 0;
      if (!assigned->masters.empty()) {
        const auto& master = assigned->masters.at(plan.buffers.size());
        auto [found, fresh] = strength.emplace(master, drive_cells.size());
        if (fresh) {
          drive_cells.push_back(&cells.at(master));
        }
        choice = found->second;
      }
      const auto x = grid.x0 + (branch.tile % grid.cols) * grid.tile_w + grid.tile_w / 2;
      const auto y = grid.y0 + (branch.tile / grid.cols) * grid.tile_h + grid.tile_h / 2;
      plan.buffers.push_back({
          {double(x), double(y)},
          translate(branch.loads), choice
      });
    }
    plan.root = translate(assigned->topology.root);
  } else if (timing.has_pins() && edit.kind != "virtual_fixed") {
    drive_cells.clear();
    std::vector<Buffer_drive> drives;
    // A tree built for routability (reason "wide") keeps the mapper's fanout per buffer even when Liberty omits max_fanout.
    // A split before the global route (reason "split", synth.place.repair_electrical.fanout_limit) keeps it too.
    const size_t fanout_cap = edit.reason == "wide" || edit.reason == "split" ? std::max<size_t>(2, edit.fanout) : std::max<size_t>(2, locations.size());
    const auto model = [&](const Buffer& cell) {
      return Buffer_drive{cell.input_capacitance_ff.empty() ? 0 : cell.input_capacitance_ff.front(),
                          cell.max_capacitance_ff.value_or(std::numeric_limits<double>::infinity()) * .9,
                          wire_limit(cell, r, c) * tech.dbu,
                          cell.max_fanout ? static_cast<unsigned>(std::clamp(*cell.max_fanout, 1.0, double(fanout_cap))) : static_cast<unsigned>(fanout_cap),
                          cell.intrinsic_ps,
                          cell.resistance_ohm,
                          options.growth_budget ? master_area(cell.name) : cell.area};
    };
    for (const auto& [name, cell] : cells) {
      if (identity(cell) && (!cell.max_fanout || *cell.max_fanout >= 2) && cell.inputs == b.inputs && cell.output == b.output && cell.footprint == b.footprint
          && !matches_dont_use(name, options)) {
        drive_cells.push_back(&cell);
        drives.push_back(model(cell));
      }
    }
    // An unconstrained sink (no required time) must not look like the most critical one:
    // it sits well after every constrained sink. With no constraint at all every sink is 0.
    std::vector<std::optional<double>> constrained;
    double latest = 0;
    bool any = false;
    for (const auto& name : leaf_names) {
      const auto pin = timing.find_label(name);
      if (pin == nullptr || !pin->required) {
        constrained.emplace_back();
        continue;
      }
      constrained.emplace_back(*pin->required * timing.time_unit_ps);
      latest = any ? std::max(latest, *constrained.back()) : *constrained.back();
      any = true;
    }
    std::vector<double> required;
    for (const auto& value : constrained) {
      required.push_back(value ? *value : any ? latest + 1e6 : 0);
    }
    auto driver_cell_it = shared->nodes.find(root_name.substr(0, root_name.rfind(':')));
    const auto* root_cell = driver_cell_it == shared->nodes.end() ? nullptr : combinational(driver_cell_it->second, cells);
    auto root_model = root_cell ? model(*root_cell) : model(b);
    // A register output is not a combinational resize candidate, but its
    // clock-to-Q tables and electrical limits still characterize its drive.
    // Only genuinely uncharacterized ports/macros use the conservative fallback.
    if (!root_cell) {
      if (!shared->output_drives) {
        shared->output_drives.emplace();
        for (auto drive : options.technology().cells.drives) {
          shared->output_drives->emplace(std::pair{drive.name, drive.output}, std::move(drive));
        }
      }
      const auto io = driver_cell_it == shared->nodes.end() ? nullptr : driver_cell_it->second.get_subnode_io();
      const auto pin_name = root_name.substr(root_name.rfind(':') + 1);
      const auto characterized = io ? shared->output_drives->find({std::string(io->get_name()), pin_name}) : shared->output_drives->end();
      if (characterized != shared->output_drives->end() && characterized->second.sequential
          && (characterized->second.resistance_ohm > 0 || characterized->second.intrinsic_ps > 0)) {
        ++shared->sequential_drivers;
        const auto& drive = characterized->second;
        Buffer estimate;
        estimate.intrinsic_ps = drive.intrinsic_ps;
        estimate.resistance_ohm = drive.resistance_ohm;
        estimate.max_capacitance_ff = drive.max_capacitance_ff;
        root_model.intrinsic_ps = drive.intrinsic_ps;
        root_model.resistance_ohm = drive.resistance_ohm;
        root_model.max_cap_ff = drive.max_capacitance_ff.value_or(std::numeric_limits<double>::infinity()) * .9;
        root_model.max_fanout = drive.max_fanout ? static_cast<unsigned>(std::clamp(*drive.max_fanout, 1.0, double(std::max<size_t>(2, locations.size()))))
                                                 : static_cast<unsigned>(std::max<size_t>(2, locations.size()));
        if (edit.reason == "split" || edit.reason == "wide") {  // a register drives no more sinks of a split net than a buffer does
          root_model.max_fanout = std::min<unsigned>(root_model.max_fanout, static_cast<unsigned>(fanout_cap));
        }
        root_model.max_distance_dbu = wire_limit(estimate, r, c) * tech.dbu;
      } else {
        root_model.max_cap_ff = std::numeric_limits<double>::infinity();
        root_model.resistance_ohm = 0;
        root_model.max_fanout = 4;  // uncharacterized output: validate the conservative tree with fresh STA
      }
    }
    // Optimal repeater spacing is a topology-generation heuristic, not an
    // electrical maximum wire length for the original source. Capacitance and
    // real fanout limits still apply; RC delay decides whether a direct source
    // connection or an extra root buffer is faster.
    root_model.max_distance_dbu = std::numeric_limits<double>::infinity();
    Buffer_limits limits;
    limits.tie_ps = 2e-3 * timing.critical_path_ps();
    if (options.growth_budget) {
      if (!shared->growth_size) {
        shared->growth_size = physical_size(graph, tech, nullptr, {}, &options.growth_budget->constants);
      }
      const auto& budget = *options.growth_budget;
      const auto& now = *shared->growth_size;
      double removed_area = 0;
      for (const auto& cell : removed) {
        removed_area += master_area(std::string(cell.get_subnode_io()->get_name()));
      }
      // Only a net that breaks an electrical limit plans against the electrical allowance.
      const double extra = edit.stress > 1 || edit.reason == "split" ? budget.extra() : 0.0;
      const auto max_cells = static_cast<uint64_t>(std::floor(budget.baseline.charged_cells() * (1 + budget.fraction + extra) + 1e-9));
      limits.cells = max_cells + removed.size() >= now.charged_cells() ? max_cells + removed.size() - now.charged_cells() : 0;
      limits.area
          = std::max(0.0, (budget.baseline.area_um2 - budget.baseline.constant_um2) * (1 + budget.fraction + extra) - budget.charged_area(now) + removed_area);
    }
    plan = plan_buffer_choices(root_xy->second, locations, capacitances, required, drives, root_model, r / tech.dbu, c / tech.dbu, limits, edit.effort,
                               options.repair_tree_min_topologies);
  } else {
    plan = plan_buffers(root_xy->second, locations, capacitances, input_cap, cap_limit, fanout, wire_limit(b, r, c) * tech.dbu, c / tech.dbu);
  }
  if (plan.buffers.empty() && removed.empty()) {
    if (edit.kind == "preroute") {
      return plan;
    }
    throw std::runtime_error("Steiner split is not needed for this drive");
  }
  for (const auto& leaf : leaves) {
    if (leaf.pin.get_driver_pin().is_invalid() || leaf.bit >= leaf.width) {
      throw std::runtime_error("invalid repair sink wiring");
    }
  }
  double area_delta = 0;
  for (const auto& buffer : plan.buffers) {
    area_delta += master_area(drive_cells.at(buffer.drive)->name);
  }
  for (const auto& cell : removed) {
    area_delta -= master_area(std::string(cell.get_subnode_io()->get_name()));
  }
  // A deferred fork is built on a private graph. The two branch handles must collapse to
  // this exact master before any timing evaluation or publication of the trial.
  const auto proposed = assigned && edit.reason == "shared_fork"
                            ? admit_growth(1, master_area(assigned->forks.at(0).master))
                            : admit_growth(static_cast<int64_t>(plan.buffers.size()) - static_cast<int64_t>(removed.size()), area_delta);
  if (source && source->width > 1) {
    root = gu::create_get_mask(graph, root, source->bit).get_driver_pin(0);
    gu::set_bits(root, 1);
  }
  if (preroute_excluded) {
    root.attr(attrs::preroute_net_exclude).set();
  }
  // Keep all original wiring aliases well driven while bypassing the identity
  // cells. Physical sinks are then rewired per bit; unrelated packed bits stay.
  for (auto removed_cell : removed) {
    const auto* original = buffer(removed_cell, cells);
    const auto old = output(removed_cell, *original);
    for (auto target : sinks(old)) {
      target.del_sink(old);
      target.connect_driver(root);
    }
  }
  for (auto removed_cell : removed) {
    shared->weights.erase(physical_label(output(removed_cell, *buffer(removed_cell, cells))));
    shared->nodes.erase(std::string(removed_cell.get_name()));
    removed_cell.del_node();
  }
  std::vector<Node> nodes;
  std::vector<Pin> outputs;
  unsigned serial = 0;
  auto& names = shared->names;
  for (const auto& branch : plan.buffers) {
    const auto& selected = *drive_cells.at(branch.drive);
    const auto& macro = tech.macros.at(selected.name);
    auto cell = gu::create_typed_node(graph, Ntype_op::Sub);
    cell.set_subnode(buffer_io(graph, selected));
    std::string name;
    if (assigned) {
      name = assigned->instances.at(serial++);
      names.insert(name);
    } else {
      do {
        name = std::format("__place_rebuffer_{}_{}", edit.node, serial++);
      } while (!names.insert(name).second);
    }
    cell.set_name(name);
    if (edit.kind == "preroute" || options.realizing_buffers) {
      shared->tree_instances.push_back(name);
    }
    shared->nodes.emplace(name, cell);
    shared->origins.emplace(name, owner_name);
    cell.attr(attrs::color).set(owner_color);
    gu::Color_group::set_id(cell, color_group_id);
    gu::Placement_block::set_id(cell, owner_block_id);
    if (owner_region) {
      cell.attr(attrs::synth_region_id).set(owner_region);
    }
    Ann_place seed(branch.position.first - macro.width * tech.dbu / 2, branch.position.second - macro.height * tech.dbu / 2, macro.width * tech.dbu,
                   macro.height * tech.dbu);
    seed.status = Ann_place::Status::PLACED;
    cell.attr(attrs::place).set(seed);
    auto out = cell.create_driver_pin(b.output);
    gu::set_bits(out, 1);
    if (preroute_excluded) {
      out.attr(attrs::preroute_net_exclude).set();
    }
    nodes.push_back(cell);
    outputs.push_back(out);
  }
  const auto connect = [&](Pin driver, const std::vector<Buffer_tree::Load>& loads) {
    for (const auto& load : loads) {
      if (load.buffer) {
        nodes.at(load.index).create_sink_pin(b.inputs.front()).connect_driver(driver);
      } else {
        connect_bit(graph, leaves.at(load.index), driver);
      }
    }
  };
  for (size_t i = 0; i < plan.buffers.size(); ++i) {
    connect(outputs[i], plan.buffers[i].loads);
  }
  connect(root, plan.root);
  std::vector<std::string> output_names;
  for (const auto& pin : outputs) {
    output_names.push_back(physical_label(pin));
  }
  inherit_buffer_weights(shared->weights, root_name, output_names);
  shared->growth_size = proposed;
  return plan;
}

// Use the final physical terminals, not graph edge count: wiring aliases and
// output branches can conceal extra loads. Both nets must be simple cell nets.
std::vector<Edit> final_buffer_candidates(const Result& state, const Inventory& cells, const std::set<std::string>& protected_names,
                                          const physical::Technology& tech, const Timing_feedback* repair_timing) {
  std::unordered_map<std::string, const physical::Rc_net*> nets, incoming;
  for (const auto& net : state.parasitics->nets) {
    nets.emplace(net.driver, &net);
    for (const auto& point : net.nodes) {
      if (!point.pin.empty() && point.pin != net.driver) {
        incoming.emplace(point.pin, &net);
      }
    }
  }
  const auto length = [&](const physical::Rc_net& net) -> std::optional<double> {
    std::vector<std::string> terminals;
    for (const auto& point : net.nodes) {
      if (!point.pin.empty()) {
        if (point.pin.find(':') == std::string::npos) {
          return {};  // primary port load/driver
        }
        terminals.push_back(point.pin);
      }
    }
    if (terminals.size() != 2 || !state.pin_locations.contains(terminals[0]) || !state.pin_locations.contains(terminals[1])) {
      return {};
    }
    const auto a = state.pin_locations.at(terminals[0]), b = state.pin_locations.at(terminals[1]);
    return std::abs(a.first - b.first) + std::abs(a.second - b.second);
  };
  std::vector<std::pair<double, Edit>> ranked;
  for (auto node : state.graph->body().nodes()) {
    const auto* cell = buffer(node, cells);
    if (!cell || keep_structure(node) || protected_names.contains(std::string(node.get_name()))) {
      continue;
    }
    const auto in = incoming.find(physical_label(node.get_sink_pin(cell->inputs.front())));
    const auto out = nets.find(physical_label(output(node, *cell)));
    if (in == incoming.end() || out == nets.end()) {
      continue;
    }
    const auto upstream = input(node, *cell);
    if (upstream.is_invalid() || upstream.is_const() || gu::bits_of(upstream) != 1 || upstream.get_master_node().is_input_node()
        || protected_names.contains(std::string(upstream.get_master_node().get_name()))) {
      continue;
    }
    if (repair_timing && repair_timing->electrical_pin_feedback) {
      const auto healthy = [&](const physical::Rc_net& net) {
        return std::all_of(net.nodes.begin(), net.nodes.end(), [&](const auto& point) {
          if (point.pin.empty()) {
            return true;
          }
          const auto pin = repair_timing->find_label(point.pin);
          return pin != nullptr && pin->slack && *pin->slack >= 0 && pin->violations == 0 && pin->electrical_excess <= 1e-6;
        });
      };
      if (healthy(*in->second) && healthy(*out->second)) {
        continue;  // Normal repair does not spend a detailed STA trial on area-only recovery.
      }
    }
    const auto a = length(*in->second), b = length(*out->second);
    const double nearby = 2 * tech.macros.at(cell->name).height * tech.dbu;
    if (a && b && std::min(*a, *b) <= nearby) {
      ranked.push_back({
          std::min(*a, *b), {"remove", std::string(node.get_name()), {}, 0}
      });
    }
  }
  std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return std::tie(a.first, a.second.node) < std::tie(b.first, b.second.node); });
  std::vector<Edit> result;
  for (auto& item : ranked) {
    result.push_back(std::move(item.second));
  }
  return result;
}

std::vector<std::string_view> retention_failures(const Timing_feedback& before, const Timing_feedback& after) {
  if (before.lost_clock(after)) {
    return {"clock_coverage"};
  }
  constexpr double epsilon = 1e-6;
  const auto not_worse = [&](auto a, auto b) { return !a || (b && *b + epsilon >= *a); };
  std::vector<std::string_view> failures;
  if (!std::isfinite(after.delay) || after.delay > before.delay + epsilon) {
    failures.emplace_back("max_delay");
  }
  if (!not_worse(before.wns, after.wns)) {
    failures.emplace_back("setup_wns");
  }
  if (!not_worse(before.tns, after.tns)) {
    failures.emplace_back("setup_tns");
  }
  // Hold at placement time is an estimate before the clock tree, and the violations already there are repaired later. A trial
  // that gives up a little hold slack to remove a large setup violation is not a regression: refusing it on the last picosecond
  // kept a net 1.2 mm long with 284 loads unbuffered (litepci: 7 ns of setup for a hold loss in the noise), and whether the
  // refusal happened depended on the placement to the picosecond. The setup gain has to be at least four times the hold loss
  // and the loss at most this share of the critical path delay. A hold that was clean and becomes violating is still refused.
  constexpr double kHoldTrade = .05;
  if (!(!before.hold_wns || (after.hold_wns && std::min(0.0, *after.hold_wns) + epsilon >= std::min(0.0, *before.hold_wns)))) {
    bool traded = false;
    if (before.hold_wns && *before.hold_wns < 0 && after.hold_wns && before.wns && *before.wns < 0 && after.wns && *after.wns > *before.wns + epsilon
        && not_worse(before.tns, after.tns)) {
      const double loss = std::min(0.0, *before.hold_wns) - std::min(0.0, *after.hold_wns);
      traded = loss * before.time_unit_ps <= kHoldTrade * before.critical_path_ps() && (*after.wns - *before.wns) >= 4 * loss;
    }
    if (!traded && !before.trades_hold_for_gain(after)) {
      failures.emplace_back("hold_wns");
    }
  }
  const bool setup_gain = (before.wns && *before.wns < 0 && after.wns && *after.wns > *before.wns + epsilon)
                          || (before.tns && *before.tns < 0 && after.tns && *after.tns > *before.tns + epsilon);
  // A material setup gain (1% of the violation, WNS or TNS, the other not worse) outranks the electrical tally. The
  // trees that split a net far over its limits leave more, smaller violations behind, which the next sizing sweep
  // works on; a veto keeps the unbuffered net instead (coralnpu: -9.2 ns to -2.2 ns refused for its violation count).
  const auto material = [](const auto& was, const auto& now) { return was && *was < 0 && now && *now >= *was * .99; };
  const bool setup_outranks = failures.empty() && setup_gain && (material(before.wns, after.wns) || material(before.tns, after.tns));
  if (!setup_outranks) {
    if (after.violations > before.violations) {
      failures.emplace_back("electrical_violations");
    }
    if (after.electrical_excess > before.electrical_excess + epsilon) {
      failures.emplace_back("electrical_excess");
    }
  }
  // Different endpoint requirements can improve WNS/TNS without changing the
  // absolute longest arrival. That is real progress toward the SDC objective.
  if (failures.empty()
      && !(setup_gain || after.delay + epsilon < before.delay || after.area + epsilon < before.area || after.violations < before.violations
           || after.electrical_excess + epsilon < before.electrical_excess)) {
    failures.emplace_back("no_improvement");
  }
  return failures;
}
bool retain(const Timing_feedback& before, const Timing_feedback& after) { return retention_failures(before, after).empty(); }

// A failed batch is useful feedback: isolate the newly stressed pins and their
// immediate electrical neighborhood instead of blindly halving instance names.
// This only proposes a smaller batch; fresh STA still decides acceptance.
std::set<std::string> regressed_nodes(const Timing_feedback& before, const Timing_feedback& after, const physical::Parasitics& nets) {
  constexpr double eps = 1e-6;
  const bool setup = (before.wns && after.wns && *after.wns < *before.wns - eps) || (before.tns && after.tns && *after.tns < *before.tns - eps);
  const bool electrical = before.electrical_pin_feedback && after.electrical_pin_feedback
                          && (after.violations > before.violations || after.electrical_excess > before.electrical_excess + eps);
  std::set<std::string> bad_pins, nodes;
  const auto add_node = [&](const std::string& pin) {
    const auto colon = pin.rfind(':');
    if (colon != std::string::npos) {
      nodes.insert(pin.substr(0, colon));
    }
  };
  after.for_each_pin([&](const auto& name, const auto& pin) {
    const auto old = before.find_label(name);
    if (old == nullptr || pin.clock) {
      return;
    }
    const auto& prior = *old;
    if ((electrical && (pin.violations > prior.violations || pin.electrical_excess > prior.electrical_excess + eps))
        || (setup && pin.slack && prior.slack && *pin.slack < std::min(0.0, *prior.slack) - eps)) {
      bad_pins.insert(name);
      add_node(name);
    }
  });
  // Do not expand recursively: a shared high-fanout net must not flood the
  // entire design simply because a neighbor was marked by an earlier net.
  for (const auto& net : nets.nets) {
    if (std::any_of(net.nodes.begin(), net.nodes.end(), [&](const auto& pin) { return bad_pins.contains(pin.pin); })) {
      for (const auto& pin : net.nodes) {
        add_node(pin.pin);
      }
    }
  }
  return nodes;
}
Repeater_proposer::Repeater_proposer(const Options& options, const physical::Technology& tech)
    : options_(options), tech_(tech), cells_(inventory(options, tech)) {}
void Repeater_proposer::prepare() {
  if (prepared_) {
    return;
  }
  auto special = scan_special_pins(options_.technology().cells, true);
  decltype(drives_) drives;
  for (auto drive : options_.technology().cells.drives) {
    drives.emplace(std::pair{drive.name, drive.output}, std::move(drive));
  }
  special_ = std::move(special);
  drives_ = std::move(drives);
  prepared_ = true;
}
double Repeater_proposer::length_limit_um(Layer_rc routing_rc) const {
  if (!std::isfinite(routing_rc.r) || routing_rc.r <= 0 || !std::isfinite(routing_rc.c) || routing_rc.c <= 0) {
    throw std::invalid_argument("repeater length limit requires characterized routing RC");
  }
  const Buffer* seed = nullptr;
  for (const auto& [name, cell] : cells_) {
    if (identity(cell) && !matches_dont_use(name, options_) && (!seed || cell.area < seed->area)) {
      seed = &cell;
    }
  }
  return seed ? wire_limit(*seed, routing_rc.r, routing_rc.c) : std::numeric_limits<double>::infinity();
}
std::optional<Repeater_graph> Repeater_proposer::propose(const Result& state, const Timing_feedback& timing, const std::string& driver, Layer_rc routing_rc,
                                                         const Work_budget& work) {
  if (!state.graph || !state.parasitics || !std::isfinite(routing_rc.r) || routing_rc.r <= 0 || !std::isfinite(routing_rc.c) || routing_rc.c <= 0
      || state.floorplan.dbu != tech_.dbu || !work.limited()) {
    throw std::invalid_argument("repeater proposal requires final graph/RC, matching DBU, characterized routing RC and a finite work budget");
  }
  const auto expired = [&] { return work.spend(); };
  if (expired()) {
    return {};
  }
  const Buffer* seed = nullptr;
  for (const auto& [name, cell] : cells_) {
    if (identity(cell) && !matches_dont_use(name, options_) && (!seed || cell.area < seed->area)) {
      seed = &cell;
    }
  }
  if (!seed) {
    return {};
  }
  prepare();
  if (expired()) {
    return {};
  }
  const auto protected_names = protected_buffers(*state.graph, cells_, special_, true, options_.control_ports);
  const auto original = std::find_if(state.parasitics->nets.begin(), state.parasitics->nets.end(), [&](const auto& net) { return net.driver == driver; });
  if (original == state.parasitics->nets.end()) {
    throw std::invalid_argument("missing repeater source RC");
  }
  // Never remove/resize existing cells or alter clock/reset cones, ports,
  // macros or a pin already carrying fixed wiring. A cell locked by another
  // pre-route can still receive a repeater on an unrelated pin: the proposal
  // only reconnects this net and leaves the original cell and other nets intact.
  // The host additionally supplies synthesis dont_touch eligibility.
  std::set<std::string> routed_cells, routed_pins;
  for (const auto& net : state.floorplan.nets) {
    if (net.wires.empty()) {
      continue;
    }
    const bool fixed_wiring = std::all_of(net.wires.begin(), net.wires.end(), [](const auto& wire) { return wire.type == "FIXED"; });
    for (const auto& pin : net.connections) {
      if (pin.instance != "PIN") {
        if (fixed_wiring) {
          routed_cells.insert(pin.instance);
        }
        routed_pins.insert(pin.instance + ":" + pin.pin);
      }
    }
  }
  std::map<std::string, const physical::Component*> components;
  for (const auto& cell : state.floorplan.components) {
    components.emplace(cell.name, &cell);
  }
  for (const auto& point : original->nodes) {
    if (point.pin.empty()) {
      continue;
    }
    const auto colon = point.pin.rfind(':');
    if (colon == std::string::npos) {
      return {};
    }
    const auto name = point.pin.substr(0, colon);
    const auto cell = components.find(name);
    if (protected_names.contains(name) || routed_pins.contains(point.pin) || cell == components.end()) {
      return {};
    }
    const auto& master = tech_.macros.at(cell->second->macro);
    const auto status = cell->second->place.status;
    const bool prior_route_lock = status == physical::Status::FIXED && routed_cells.contains(name);
    if (!master.klass.starts_with("CORE") || master.virtual_proxy || (status != physical::Status::PLACED && !prior_route_lock)) {
      return {};
    }
  }
  if (expired()) {
    return {};
  }
  Repeater_graph proposal;
  proposal.library = std::make_shared<hhds::GraphLibrary>();
  proposal.graph = copy_with_callees(*proposal.library, *state.graph);
  if (!proposal.graph) {
    throw std::runtime_error("cannot clone pre-route repeater trial");
  }
  Apply_index index(*proposal.graph, state);
  index.rc = {routing_rc.r, routing_rc.c};
  index.output_drives = drives_;
  const Edit edit{"preroute", driver.substr(0, driver.rfind(':')), seed->name, 32, 0, driver};
  auto tree = apply(*proposal.graph, cells_, edit, protected_names, state, timing, options_, tech_, &index);
  if (!tree || tree->buffers.empty() || expired()) {
    return {};
  }
  std::vector<Repeater_site_request> requests;
  for (size_t i = 0; i < tree->buffers.size(); ++i) {
    const auto& name = index.tree_instances.at(i);
    const auto node = index.nodes.at(name);
    const auto master = std::string(node.get_subnode_io()->get_name());
    const auto& cell = cells_.at(master);
    proposal.ports.emplace_back(cell.inputs.front(), cell.output);
    requests.push_back({name, master, tree->buffers[i].position.first, tree->buffers[i].position.second});
  }
  auto sites = reserve_repeater_sites(state.floorplan, tech_, requests, work);
  if (!sites) {
    return {};
  }
  for (const auto& cell : *sites) {
    index.nodes.at(cell.name).attr(attrs::place).set(cell.place);
  }
  proposal.cells = std::move(*sites);
  proposal.tree = std::move(*tree);
  proposal.sinks = std::move(index.tree_leaves);
  return proposal;
}
}  // namespace detail
Wire_delay_growth wire_delay_growth(const Options& options) {
  const auto [r, c] = detail::wire_rc(options, options.technology().lef);
  if (!(r > 0 && c > 0)) {
    return {};
  }
  constexpr double none = std::numeric_limits<double>::infinity();
  Wire_delay_growth growth{none, none};
  for (const auto& cell : options.technology().cells.combinational) {
    if (!detail::identity(cell) || detail::matches_dont_use(cell.name, options) || cell.intrinsic_ps <= 0 || cell.resistance_ohm <= 0
        || cell.input_capacitance_ff.empty()) {
      continue;
    }
    // ohm / (ohm / um) and fF / (fF / um): the wire that has the resistance of the driver and the capacitance of the reader.
    growth.reach = std::min(growth.reach, cell.resistance_ohm / r + cell.input_capacitance_ff.front() / c);
    growth.limit = std::min(growth.limit, detail::wire_limit(cell, r, c));
  }
  return growth.reach < none && growth.limit < none ? growth : Wire_delay_growth{};
}
using namespace detail;

std::optional<physical::Technology> detail::technology_of_memories(const Result& placed, const Options& options) {
  const auto& known = options.technology().lef;
  if (!placed.graph || std::ranges::all_of(placed.floorplan.components, [&](const auto& c) { return known.macros.contains(c.macro); })) {
    return {};
  }
  auto tech = known;
  memory_proxies(*placed.graph, tech, options.liberty, options.legroute_options.route_layers);
  align_memory_proxy_pins(tech, placed.floorplan);
  return tech;
}

void refresh_changed_parasitics(Result& placed, const physical::Floorplan& before, const Options& options) {
  const auto& frame = placed.floorplan;
  const auto with_memories = technology_of_memories(placed, options);
  const auto& tech = with_memories ? *with_memories : options.technology().lef;
  std::map<Name, const physical::Component*> old_cells;
  std::set<Name> changed;
  for (const auto& c : before.components) {
    old_cells.emplace(c.name, &c);
  }
  for (const auto& c : frame.components) {
    const auto old = old_cells.find(c.name);
    if (old == old_cells.end() || c.place != old->second->place || c.macro != old->second->macro) {
      changed.insert(c.name);
    }
    if (old != old_cells.end()) {
      old_cells.erase(old);
    }
  }
  for (const auto& [name, c] : old_cells) {
    changed.insert(name);
  }
  std::map<Name, const physical::Net*> old_nets;
  for (const auto& net : before.nets) {
    old_nets.emplace(net.name, &net);
  }
  std::set<Pin_label> stale;
  const auto remove = [&](const physical::Net& net) {
    for (const auto& pin : net.connections) {
      stale.emplace(pin.instance, pin.pin);
    }
  };
  std::vector<size_t> indices;
  for (size_t i = 0; i < frame.nets.size(); ++i) {
    const auto& net = frame.nets[i];
    const auto old = old_nets.find(net.name);
    if (old == old_nets.end() || old->second->use != net.use || old->second->connections != net.connections
        || std::ranges::any_of(net.connections, [&](const auto& pin) { return changed.contains(pin.instance); })) {
      indices.push_back(i);
      if (old != old_nets.end()) {
        remove(*old->second);
      }
    }
    if (old != old_nets.end()) {
      old_nets.erase(old);
    }
  }
  for (const auto& [name, net] : old_nets) {
    remove(*net);
  }
  if (indices.empty() && changed.empty() && stale.empty()) {
    return;
  }
  const auto wire = options.net_wire(tech);
  auto patch = estimate_floorplan_rc(frame, tech, wire, {}, std::span<const size_t>(indices));
  auto rc = std::make_shared<physical::Parasitics>(*placed.parasitics);
  rc->identity.clear();
  std::erase_if(rc->nets, [&](const auto& net) { return stale.contains(net.driver); });
  rc->nets.insert(rc->nets.end(), std::make_move_iterator(patch.nets.begin()), std::make_move_iterator(patch.nets.end()));
  std::erase_if(rc->cells, [&](const auto& c) { return changed.contains(c.name); });
  std::erase_if(placed.pin_locations, [&](const auto& item) { return changed.contains(item.first.instance()); });
  for (const auto& c : frame.components) {
    if (!changed.contains(c.name)) {
      continue;
    }
    rc->cells.push_back({c.name, c.place.x, c.place.y, unsigned(c.place.orientation), c.macro, c.place.width, c.place.height});
    const auto& macro = tech.macros.at(c.macro);
    for (const auto& [pin, port] : macro.pins) {
      if (port.use == "POWER" || port.use == "GROUND") {
        continue;
      }
      const auto [x, y] = placement_pin_offset(macro, pin, c.place.orientation, frame.dbu);
      placed.pin_locations[{c.name, pin}] = {c.place.x + x, c.place.y + y};
    }
  }
  placed.parasitics = std::move(rc);
  placed.preroute_design.reset();
}

static const auto& repair_plan(const Result& placed, const Options& options) {
  return placed.accepted_chunk_plan ? placed.accepted_chunk_plan : options.accepted_chunk_plan;
}

// These edits bypass the placer. Preserve the accepted home, including stepped
// boundaries, even when a master grows without changing its origin.
static bool fits_repair_home(const Clock_chunk_homes& homes, Node node, const Ann_place& from, const Ann_place& to, bool macro = false) {
  if (homes.regions.empty()) {
    return true;
  }
  std::string_view owner;
  if (!node.is_invalid()) {
    if (macro) {
      if (homes.obstacles.contains(node.get_name())) {
        return true;
      }
      owner = homes.member(true, node.get_name());
    } else {
      if (gu::Color_group::has(node)) {
        owner = homes.member(false, gu::Color_group::text(node));
      }
      if (owner.empty() && !generated_tie(node.get_name())) {
        owner = homes.member(false, gu::Placement_block::text(node));
      }
    }
  }
  const auto body = [](const Ann_place& p) { return physical::Rect{double(p.x), double(p.y), double(p.x + p.width), double(p.y + p.height)}; };
  if (!owner.empty()) {
    return chunk_contains(homes.regions.at(std::string(owner)), body(to));
  }
  // An inserted cell without its own color already acquired a home in the
  // last legal placement. A proposed move cannot choose a new one.
  return std::ranges::any_of(homes.regions, [&](const auto& entry) {
    return chunk_contains(entry.second, body(from)) && chunk_contains(entry.second, body(to));
  });
}

static bool fits_repair_home(const Clock_chunk_homes& homes, Node node, const physical::Component& cell, const Result& placed, const Options& options,
                             int64_t x, int64_t y) {
  const auto& master = options.technology().lef.macros.at(cell.macro);
  const bool swap = physical::swaps_axes(cell.place.orientation);
  auto from = cell.place;
  from.width = std::llround((swap ? master.height : master.width) * placed.floorplan.dbu);
  from.height = std::llround((swap ? master.width : master.height) * placed.floorplan.dbu);
  auto to = from;
  to.x = x;
  to.y = y;
  return fits_repair_home(homes, node, from, to, physical::hard_macro(master));
}

// With walls in the core, the plan proposes only moves on the side of the wall where the cell is. The others would be
// dropped, and the tile would stay full. `placed` and `options` must outlive `route`.
static void keep_moves_home(const Result& placed, const Options& options, Legroute_options& route) {
  auto homes = std::make_shared<const Clock_chunk_homes>(route.repair_moves ? repair_plan(placed, options) : nullptr);
  if (homes->regions.size() < 2) {
    return;
  }
  const auto& cells = placed.floorplan.components;
  absl::flat_hash_map<std::string_view, size_t> index;
  for (size_t c = 0; c < cells.size(); ++c) {
    index.emplace(cells[c].name.view(), c);
  }
  auto nodes = std::make_shared<std::vector<Node>>(cells.size());
  for (auto node : placed.graph->body().nodes()) {
    if (const auto it = index.find(node.get_name()); it != index.end()) {
      (*nodes)[it->second] = node;
    }
  }
  route.move_allowed = [&placed, &options, homes, nodes](size_t c, int64_t x, int64_t y) {
    // What comes after the cells of the frame is only planned.
    return c >= nodes->size() || fits_repair_home(*homes, (*nodes)[c], placed.floorplan.components[c], placed, options, x, y);
  };
}

void Staged_poses::publish() {
  for (auto& [node, place] : poses) {
    node.attr(attrs::place).set(place);
  }
  poses.clear();
}

template <class Keep>
static size_t try_spread(Result& placed, const Options& options, const Clock_chunk_homes& homes, std::span<const Cell_move> moves, Keep keep,
                         Staged_poses* pending = nullptr) {
  // The measured plan excludes its generated cells from repairs. Multi-row cells and every routed
  // clock endpoint are fixed in the planning frame. Recompute RC and STA before scoring the new splits.
  // Index only proposed cells. The graph's component order can change
  // during buffer insertion and does not necessarily match the frame.
  absl::flat_hash_map<std::string_view, Node> nodes;
  for (const auto& move : moves) {
    nodes.try_emplace(placed.floorplan.components.at(move.component).name.view());
  }
  for (auto node : placed.graph->body().nodes()) {
    if (auto it = nodes.find(node.get_name()); it != nodes.end()) {
      it->second = node;
    }
  }
  auto next = placed;
  size_t applied = 0;
  for (const auto& move : moves) {
    auto& cell = next.floorplan.components.at(move.component);
    auto& location = cell.place;
    if (location.status == physical::Status::FIXED || location.status == physical::Status::LOCKED) {
      throw std::logic_error("global-route repair proposed moving a fixed cell");
    }
    if (!homes.regions.empty() && !fits_repair_home(homes, nodes.at(cell.name.view()), cell, next, options, move.x, move.y)) {
      continue;
    }
    location.x = move.x;
    location.y = move.y;
    ++applied;
  }
  if (!applied) {
    return 0;
  }
  next.cells_legal = false;
  refresh_changed_parasitics(next, placed.floorplan, options);
  if (!keep(next)) {
    return 0;
  }
  // The graph keeps each cell's pose like the other late edits do: the accepted moves go back to their nodes.
  for (const auto& move : moves) {
    const auto& c = next.floorplan.components.at(move.component);
    auto node = nodes.at(c.name.view());
    if (!node.is_invalid() && c.place != placed.floorplan.components.at(move.component).place) {
      if (pending) {
        pending->poses.emplace_back(node, c.place);
      } else {
        node.attr(attrs::place).set(c.place);
      }
    }
  }
  placed = std::move(next);
  return applied;
}

// Both the clocked plan and the realized frame can overfill a tile. Use
// the same placement feedback and accept only measured improvements.
template <class Measure>
static size_t spread_congested_tiles(Result& placed, const Options& options, Legroute_plan_report& report, Measure measure, Staged_poses* pending = nullptr) {
  size_t moves = 0;
  const Clock_chunk_homes homes(report.repairs.empty() ? nullptr : repair_plan(placed, options));
  const auto local_shortage = [](const auto& r) { return r.pin_full_gcells + r.density_full_gcells; };
  for (unsigned pass = 0; pass < options.legroute_repair_passes && local_shortage(report) && !report.repairs.empty(); ++pass) {
    // Wires that do not fit often start at an overfull tile: its pins take the tracks, and all its wires leave from there. So neither
    // overflow nor nets without a path stop the repair. The trial has to strictly reduce the local shortage and must not route worse. A net
    // without a path counts more than any overflow: it takes no tracks as long as it has none.
    if (report.hard_pin_full_gcells) {
      break;
    }
    Legroute_plan_report trial;
    const size_t applied = try_spread(
        placed, options, homes, report.repairs,
        [&](const Result& next) {
          auto accept = measure(next, trial);
          if (std::pair(trial.unrouted, trial.overflow_tracks) > std::pair(report.unrouted, report.overflow_tracks) || trial.hard_pin_full_gcells
              || local_shortage(trial) >= local_shortage(report)) {
            return false;
          }
          accept();
          return true;
        },
        pending);
    if (!applied) {
      break;
    }
    diag::outcome("synth.gr", "gr-local-spread", "time")
        .msg("Moved {} cells on pass {}, local pin and density shortages fell from {} to {}", applied, pass + 1, local_shortage(report),
             local_shortage(trial))
        .emit();
    moves += applied;
    report = std::move(trial);
  }
  return moves;
}

gcell::Hints clock_sited_buffer_plan(Result& placed, const Options& options, const Timing_feedback& clock_timing, const Evaluate& evaluate,
                                     Legroute_plan_report& report, Staged_poses* pending) {
  auto guides = options;
  guides.legroute_options.repair_moves = options.legroute_repair_passes ? options.legroute_repair_moves : 0;
  guides.legroute_options.repair_reach = options.legroute_repair_reach;
  guides.legroute_options.extend_repair = options.channel_refine;
  guides.legroute_options.fund_deferred_tree = true;
  keep_moves_home(placed, options, guides.legroute_options);
  auto hints = global_route_hints(placed.floorplan, guides, &report, clock_timing);
  guides.legroute_options.open_margins = hints.open_margins;
  spread_congested_tiles(
      placed, guides, report,
      [&](const Result& next, Legroute_plan_report& trial) {
        auto candidate = global_route_hints(next.floorplan, guides, &trial, evaluate(next));
        return [&hints, next_hints = std::move(candidate)]() mutable { hints = std::move(next_hints); };
      },
      pending);
  return hints;
}

Legroute_plan_report realized_frame_plan(Result& placed, const Options& options, size_t& moves, const Timing_feedback* timing) {
  auto check = options;
  // GCell proposals are wishes. Only the pre-legal handoff can accept them.
  const bool can_move = !placed.cells_legal && placed.graph && placed.parasitics && options.legroute_repair_passes;
  check.legroute_options.repair_moves = can_move ? options.legroute_repair_moves : 0;
  check.legroute_options.repair_timing = can_move ? timing : nullptr;
  check.legroute_options.repair_reach = options.legroute_repair_reach;
  check.legroute_options.extend_repair = options.channel_refine;
  keep_moves_home(placed, options, check.legroute_options);
  const auto with_memories = technology_of_memories(placed, options);
  const auto& tech = with_memories ? *with_memories : options.technology().lef;
  check.legroute_options.open_margins |= placed.buffer_plan && placed.buffer_plan->open_margins;
  auto report = frame_verdict_plan(placed.floorplan, check, tech);
  check.legroute_options.open_margins = report.open_margins;
  moves = spread_congested_tiles(placed, check, report, [&](const Result& next, Legroute_plan_report& trial) {
    trial = frame_verdict_plan(next.floorplan, check, tech);
    return [] {};
  });
  if (report.open_margins && placed.buffer_plan && !placed.buffer_plan->open_margins) {
    placed.buffer_plan = std::make_shared<gcell::Hints>(*placed.buffer_plan);
    placed.buffer_plan->open_margins = true;
  }
  return report;
}

Physical_size global_buffer_plan_size(const gcell::Buffer_assignments& plans, const physical::Technology& tech) {
  Physical_size size;
  std::map<std::string_view, size_t> counts;
  for (const auto& [driver, tree] : plans) {
    size.cells += tree.instances.size();
    if (tree.masters.empty()) {
      counts[tree.master] += tree.instances.size();
    } else {
      for (const auto& master : tree.masters) {
        ++counts[master];
      }
    }
  }
  for (const auto& [name, count] : counts) {
    const auto& macro = tech.macros.at(std::string(name));
    size.area_um2 += count * macro.width * macro.height;
  }
  return size;
}

// Why the identity buffers of the library cannot be used, for the message that says none is left.
static std::string refused_buffers(const Options& options, const physical::Technology& tech) {
  constexpr size_t most = 6;
  const routing::Row_pin_access access(tech, options.legroute_options.route_layers);
  std::string text;
  size_t buffers = 0;
  for (const auto& cell : options.technology().cells.combinational) {
    if (cell.inputs.size() != 1 || !identity(cell) || ++buffers > most) {
      continue;
    }
    const auto macro = tech.macros.find(cell.name);
    std::string why = cell.physical_barrier                  ? "a physical barrier"
                      : matches_dont_use(cell.name, options) ? "dont_use"
                      : macro == tech.macros.end()           ? "no LEF master"
                      : !macro->second.klass.starts_with("CORE")
                          ? "not of the LEF class CORE"
                          : access.refusal(macro->second, std::array<std::string_view, 2>{cell.inputs.front(), cell.output});
    text += "; " + cell.name + ": " + (why.empty() ? "no rows for it, or it drives fewer than two pins" : why);
  }
  return text + (buffers > most ? "; and " + std::to_string(buffers - most) + " more" : "");
}

static auto owner_limits(const Options& options, hhds::Graph& graph) {
  using Limits = std::map<std::string, unsigned, std::less<>>;
  std::shared_ptr<Limits> limits;
  if (!options.region_fanout.empty()) {
    limits = std::make_shared<Limits>();
    for (auto node : graph.body().nodes()) {
      if (auto region = node.attr(attrs::synth_region_id); region.has()) {
        const auto cap = options.region_fanout.find(region.get());
        if (cap != options.region_fanout.end() && !node.get_name().empty()) {
          limits->emplace(node.get_name(), cap->second);
        }
      }
    }
  }
  return limits;
}

static bool protect_reset_tree(const Options& options) { return options.reset_after_gr || !pcrs_active(options); }

// A flop sampling an enable on the opposite edge launches a timed data
// path to the gate. Use the same phase proof as PCRS when reserving and
// realizing repeaters. Leave the two clock arms and latch forks intact.
static std::set<std::string> repeater_controls(const Options& options, hhds::Graph& graph, const Inventory& cells, const physical::Floorplan* frame,
                                               Legroute_options::Buffer_drive* drive = nullptr) {
  const auto& tech = options.technology();
  const bool protect_reset = protect_reset_tree(options);
  std::set<std::string> enables;
  if (frame && !frame->nets.empty() && options.plan_global_buffers && options.control_ports.empty() && !tech.cells.dffs.empty()) {
    std::set<std::string> sources;
    const auto clocks = prects_networks(tech.lef, *frame, prects_library(tech.cells)).clock_nets;
    for (const auto& gate : pcrs::discrete_gate_paths(*frame, tech.cells, clocks).gates) {
      if (gate.edge_triggered_enable) {
        enables.emplace(gate.instance + ":" + gate.control_pin);
        sources.emplace(gate.latch);
      }
    }
    if (drive && !sources.empty()) {
      drive->sampled_enable_drivers = std::make_shared<const std::set<std::string>>(std::move(sources));
    }
  }
  return protected_buffers(graph, cells, scan_special_pins(tech.cells, protect_reset), protect_reset, options.control_ports, nullptr, enables);
}

Legroute_options::Buffer_drive global_buffer_drive(const Options& options, hhds::Graph& graph, const physical::Floorplan* frame) {
  const auto& tech = options.technology().lef;
  const auto cells = inventory(options, tech, frame);
  const Buffer* best = nullptr;
  for (const auto& [name, cell] : cells) {
    if (identity(cell) && !matches_dont_use(name, options) && (!cell.max_fanout || *cell.max_fanout >= 2) && (!best || cell.area < best->area)) {
      best = &cell;
    }
  }
  if (!best) {
    throw std::runtime_error("no characterized identity buffer for global buffer planning" + refused_buffers(options, tech));
  }
  const auto [r, c] = wire_rc(options, tech);
  // Honor the physical branching limit when reserving the tree, before its cells exist.
  unsigned cap = std::max(2u, options.virtual_buffer_fanout);
  if (options.plan_global_buffers && options.virtual_buffer_route_fanout) {
    cap = std::min(cap, std::max(2u, options.virtual_buffer_route_fanout));
  }
  const unsigned fanout = best->max_fanout ? unsigned(std::clamp(*best->max_fanout, 2., double(cap))) : cap;
  Legroute_options::Buffer_drive drive{best->name, best->inputs.front(), best->output, fanout, wire_limit(*best, r, c) * tech.dbu};
  if (options.plan_global_buffers) {
    drive.owner_limits = owner_limits(options, graph);
    drive.alternate_trees = options.alternate_buffer_trees;
    drive.critical_sinks = options.critical_buffer_sinks;
    drive.timed_trees = options.timed_buffer_trees;
    drive.wire_cap_ff_dbu = c / tech.dbu;
    drive.wire_ohm_dbu = r / tech.dbu;
    auto pins = std::make_shared<Legroute_options::Buffer_drive::Pin_models>();
    for (const auto& output : options.technology().cells.drives) {
      if (output.resistance_ohm > 0) {
        pins->output_ohm[{output.name, output.output}] = output.resistance_ohm;
      }
      if (output.max_capacitance_ff && *output.max_capacitance_ff > 0) {
        pins->output_max_ff[{output.name, output.output}] = *output.max_capacitance_ff;
      }
      if (output.max_transition_ps && *output.max_transition_ps > 0) {
        pins->output_max_ps[{output.name, output.output}] = *output.max_transition_ps;
      }
    }
    for (const auto& cell : options.technology().cells.combinational) {
      for (size_t i = 0; i < std::min(cell.inputs.size(), cell.input_capacitance_ff.size()); ++i) {
        pins->input_ff.emplace(std::pair{Name(cell.name), Name(cell.inputs[i])}, cell.input_capacitance_ff[i]);
      }
    }
    // Include sequential sink pins too. Their load can differ substantially
    // from the minimum buffer input used for an uncharacterized endpoint.
    const auto models = options.technology().clock_library();
    for (const auto& [master, model] : models->cells) {
      for (const auto& [name, pin] : model.pins) {
        if (pin.direction == "input") {
          const auto ff = std::max(pin.capacitance_ff[0].value_or(0), pin.capacitance_ff[1].value_or(0));
          if (ff > 0) {
            pins->input_ff[{Name(master), Name(name)}] = ff;
          }
        } else if (pin.direction == "output") {
          if (const auto ff = plan_load_limit_ff(pin); ff && *ff > 0) {
            pins->output_max_ff[{Name(master), Name(name)}] = *ff;
          }
          if (pin.max_transition_ps && *pin.max_transition_ps > 0) {
            pins->output_max_ps[{Name(master), Name(name)}] = *pin.max_transition_ps;
          }
        }
      }
    }
    drive.pins = std::move(pins);
    if (options.pair_virtual_buffers) {
      add_fork_drives(options, drive);
    }
    for (const auto& [name, cell] : cells) {
      if (!identity(cell) || matches_dont_use(name, options) || cell.inputs != best->inputs || cell.output != best->output || cell.intrinsic_ps <= 0
          || cell.resistance_ohm <= 0 || cell.input_capacitance_ff.empty()) {
        continue;
      }
      const auto& macro = tech.macros.at(name);
      const auto output = std::pair{Name(name), Name(cell.output)};
      const auto found = drive.pins->output_max_ff.find(output);
      const double limit = found == drive.pins->output_max_ff.end() ? cell.max_capacitance_ff.value_or(0) : found->second;
      const auto transition = drive.pins->output_max_ps.find(output);
      const double slew = transition == drive.pins->output_max_ps.end() ? cell.max_transition_ps.value_or(0) : transition->second;
      drive.strengths.push_back({name, cell.input_capacitance_ff.front(), cell.intrinsic_ps, cell.resistance_ohm, macro.width * macro.height, limit,
                                 unsigned(std::clamp(cell.max_fanout.value_or(cap), 1., double(cap))), slew});
    }
    std::ranges::sort(drive.strengths, {}, &Legroute_options::Buffer_drive::Strength::area);
  }
  if (options.plan_global_buffers || options.reset_after_gr) {
    // PCRS can have already installed a clock tree. Protect its graph cone even on internal
    // branches whose physical net has no clock annotation or direct clock sink.
    drive.control_drivers = std::make_shared<const std::set<std::string>>(repeater_controls(options, graph, cells, frame, &drive));
  }
  if (const auto& budget = options.growth_budget) {
    const auto now = physical_size(graph, tech, nullptr, {}, &budget->constants);
    const double growth = 1 + budget->fraction + budget->repeater_fraction();
    const double count = std::floor(budget->baseline.charged_cells() * growth + 1e-9) - now.charged_cells();
    const double area = (budget->baseline.area_um2 - budget->baseline.constant_um2) * growth - budget->charged_area(now);
    const auto& macro = tech.macros.at(drive.master);
    drive.area_budget = std::max(0., area);
    drive.max_cells = size_t(std::max(0., std::min(count, std::floor((area + 1e-9) / (macro.width * macro.height)))));
  }
  return drive;
}

// The input count n of a cell that computes the AND of all its inputs, else 0.
static unsigned and_arity(const Buffer& cell) {
  const auto truth = liberty::cell_truth(cell);
  const auto n = cell.inputs.size();
  if (!truth || n < 2 || n > 6) {
    return 0;
  }
  const uint64_t all = (uint64_t{1} << n) - 1;
  uint64_t expect = 0;
  for (uint64_t i = 0; i < 64; ++i) {
    if ((i & all) == all) {
      expect |= uint64_t{1} << i;
    }
  }
  return *truth == expect ? static_cast<unsigned>(n) : 0;
}
// Cascaded clock gates: AND(AND(clk, q0), q1) -> AND3(clk, q0, q1). A gated domain two gates below its root clock
// gets a clock tree that starts after the first gate's tree, so after CTS it arrives late against the first domain
// and its paths can need hold buffers. The function is identical and the
// enable latches keep their clocks, so the merged gate is glitch-free exactly when the cascade was. Only an AND cell
// whose output reaches clock pins is rewritten; the inner gate stays for its other loads and is deleted when unused.
static unsigned flatten_clock_gate_chains(hhds::Graph& graph, const Inventory& cells, const Special_pins& clock_pins, const Options& options) {
  const auto and_cell = [&](Node n) -> const Buffer* {
    const auto* c = combinational(n, cells);
    return c && and_arity(*c) ? c : nullptr;
  };
  const auto keep = keep_structure;
  const auto is_clock_sink = [&](Pin sink) {
    const auto n = sink.get_master_node();
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Flop || op == Ntype_op::Latch) {
      return Ntype::get_sink_name(op, sink.get_port_id()) == "clock_pin";
    }
    const auto io = n.get_subnode_io();
    if (!io) {
      return false;
    }
    const auto it = clock_pins.find(std::string(io->get_name()));
    if (it == clock_pins.end()) {
      return false;
    }
    for (const auto& decl : io->get_input_pin_decls()) {
      if (decl.port_id == sink.get_port_id()) {
        return it->second.contains(decl.name);
      }
    }
    return false;
  };
  const auto clocks = [&](Pin driver) {
    for (auto sink : sinks(driver)) {
      if (is_clock_sink(sink)) {
        return true;
      }
    }
    return false;
  };
  unsigned max_arity = 0;
  for (const auto& [name, cell] : cells) {
    if (!matches_dont_use(name, options)) {
      max_arity = std::max(max_arity, and_arity(cell));
    }
  }
  const auto drive_of = [](const std::string& name) {
    const auto x = name.find('x', name.find("AND") == std::string::npos ? 0 : name.find("AND"));
    return x == std::string::npos ? std::string{} : name.substr(x, name.find('_', x) - x);
  };
  const auto pick = [&](unsigned arity, const std::string& like) -> const Buffer* {
    const Buffer* best = nullptr;
    for (const auto& [name, cell] : cells) {  // map order: deterministic
      if (and_arity(cell) != arity || matches_dont_use(name, options)) {
        continue;
      }
      if (!best || (drive_of(name) == drive_of(like) && drive_of(best->name) != drive_of(like))) {
        best = &cell;
      }
    }
    return best;
  };
  std::vector<Node> gates;
  for (auto n : graph.body().nodes()) {
    if (const auto* c = and_cell(n); c && !keep(n) && gu::bits_of(output(n, *c)) == 1 && clocks(output(n, *c))) {
      gates.push_back(n);
    }
  }
  std::sort(gates.begin(), gates.end(), [](Node a, Node b) { return a.get_debug_nid() < b.get_debug_nid(); });
  unsigned merged = 0;
  absl::flat_hash_set<uint64_t> deleted;
  for (auto outer : gates) {
    if (deleted.contains(outer.get_debug_nid())) {
      continue;
    }
    const auto* oc = and_cell(outer);
    if (!oc) {
      continue;  // already rewritten into a wider gate this pass
    }
    // Inputs of the merged gate: an input driven by a clock-gating AND (one that also clocks state, or feeds only
    // this gate) is replaced by that gate's inputs, transitively, while the result fits the widest AND cell.
    std::vector<Pin> leaves;
    std::vector<Node> inner;
    bool ok = true;
    for (const auto& name : oc->inputs) {
      const auto d = outer.get_sink_pin(name).get_driver_pins();
      if (d.size() != 1 || gu::bits_of(d.front()) != 1) {
        ok = false;
        break;
      }
      leaves.push_back(d.front());
    }
    if (!ok) {
      continue;
    }
    for (bool grew = true; grew;) {
      grew = false;
      for (size_t i = 0; i < leaves.size(); ++i) {
        const auto drv = leaves[i];
        if (drv.is_const() || drv.get_master_node().is_input_node()) {
          continue;
        }
        const auto g = drv.get_master_node();
        const auto* gc = and_cell(g);
        if (!gc || keep(g) || g == outer || drv != output(g, *gc)) {
          continue;
        }
        const auto loads = sinks(drv);
        if (!clocks(drv) && loads.size() != 1) {
          continue;  // a data AND that happens to feed this gate: not a clock gate
        }
        std::vector<Pin> sub;
        for (const auto& name : gc->inputs) {
          const auto d = g.get_sink_pin(name).get_driver_pins();
          if (d.size() != 1 || gu::bits_of(d.front()) != 1) {
            sub.clear();
            break;
          }
          sub.push_back(d.front());
        }
        if (sub.empty() || leaves.size() - 1 + sub.size() > max_arity) {
          continue;
        }
        leaves.erase(leaves.begin() + static_cast<std::ptrdiff_t>(i));
        leaves.insert(leaves.begin() + static_cast<std::ptrdiff_t>(i), sub.begin(), sub.end());
        inner.push_back(g);
        grew = true;
        break;
      }
    }
    if (inner.empty()) {
      continue;
    }
    std::vector<Pin> unique;  // first occurrence order: deterministic, the root clock first when it came first
    for (auto p : leaves) {
      if (std::find(unique.begin(), unique.end(), p) == unique.end()) {
        unique.push_back(p);
      }
    }
    leaves = std::move(unique);
    const auto* to = leaves.size() >= 2 ? pick(static_cast<unsigned>(leaves.size()), oc->name) : nullptr;
    if (!to) {
      continue;
    }
    // Rewire the outer gate in place (its name, attributes and loads stay).
    const auto targets = sinks(output(outer, *oc));
    const auto old_out = output(outer, *oc);
    const auto old_roles = gu::signal_roles_of(old_out);
    for (auto p : outer.inp_pins_snapshot()) {
      gu::drop_drivers(p);
    }
    for (auto p : targets) {
      p.del_sink(old_out);
    }
    outer.set_subnode(buffer_io(graph, *to));
    for (size_t k = 0; k < to->inputs.size(); ++k) {
      outer.create_sink_pin(to->inputs[k]).connect_driver(leaves[k]);
    }
    auto out = outer.create_driver_pin(to->output);
    gu::set_bits(out, 1);
    gu::add_signal_roles(out, old_roles);
    for (auto p : targets) {
      p.connect_driver(out);
    }
    for (auto g : inner) {
      const auto* gc = and_cell(g);
      if (gc && !deleted.contains(g.get_debug_nid()) && sinks(output(g, *gc)).empty()) {
        deleted.insert(g.get_debug_nid());
        g.del_node();
      }
    }
    ++merged;
  }
  return merged;
}
Buffer_cleanup remove_synthesis_buffers(hhds::Graph& source, hhds::GraphLibrary& library, const Options& options) {
  const auto& tech = options.technology();
  const auto cells = inventory(options, tech.lef);
  const auto special = scan_special_pins(tech.cells, true);
  // Classify controls across hierarchy, but retain the original port cells for
  // mapper IO binding. Only this physical copy changes: logical region hashes
  // must continue to match the mapper cache and its failed-target history.
  partition::Flat_origin_map origins;
  std::unordered_set<hhds::Gid> preserved;
  for (const auto& graph : source.definitions().graphs()) {
    if (tech.lef.macros.contains(std::string(graph->get_name()))) {
      preserved.insert(graph->get_gid());
    }
  }
  auto flat = partition::flatten_hierarchy(&source, &library, source.get_name(), &origins, false, preserved, {}, true);
  if (!flat) {
    throw std::runtime_error("cannot flatten mapped netlist for synthesis buffer cleanup");
  }
  auto protected_names = protected_buffers(*flat, cells, special, true, "");
  if (!options.control_ports.empty()) {
    const auto explicit_controls = protected_buffers(*flat, cells, special, true, options.control_ports);
    protected_names.insert(explicit_controls.begin(), explicit_controls.end());
  }
  Buffer_cleanup result;
  result.graph = flat;
  const auto merge_clock_gates = [&] {
    if (options.flatten_clock_gates) {
      result.clock_gates = flatten_clock_gate_chains(*result.graph, cells, scan_special_pins(tech.cells, false), options);
    }
  };
  if (options.keep_timed_buffers && source.get_input_node().attr(attrs::timed_buffers).has()) {
    const auto nodes = flat->body().nodes();
    result.kept = static_cast<unsigned>(std::count_if(nodes.begin(), nodes.end(), [&](Node n) { return buffer(n, cells) != nullptr; }));
    merge_clock_gates();
    return result;
  }
  // A tree whose root net reaches more final loads than the cap stays whole: location-based repair rebuilds a moderate
  // fanout, not a several-hundred-load decode or enable net (litepci's 588-load write enable lost its tree and
  // finished with a 3.8 ns slew).
  const auto is_buffer_cell = [&](Node n) {
    const auto* b = buffer(n, cells);
    return b != nullptr && n.get_sink_pin(b->inputs.front()).get_driver_pins().size() == 1;
  };
  absl::flat_hash_map<Pin, size_t> tree_loads;
  std::function<size_t(Pin)> loads_of = [&](Pin driver) -> size_t {
    if (auto it = tree_loads.find(driver); it != tree_loads.end()) {
      return it->second;
    }
    tree_loads[driver] = 0;  // cycle guard
    size_t total = 0;
    for (auto sink : sinks(driver)) {
      const auto n = sink.get_master_node();
      total += is_buffer_cell(n) && !keep_structure(n) ? loads_of(output(n, *buffer(n, cells))) : 1;
    }
    tree_loads[driver] = total;
    return total;
  };
  const auto root_of = [&](Node n) {
    Pin driver = input(n, *buffer(n, cells));
    for (int guard = 0; guard < 64; ++guard) {
      const auto m = driver.get_master_node();
      if (driver.is_const() || m.is_input_node() || !is_buffer_cell(m) || keep_structure(m)) {
        break;
      }
      driver = input(m, *buffer(m, cells));
    }
    return driver;
  };
  // The flattening leaves wiring (a single-input OR, a sign extension) where an instance port was: look through it.
  const auto wiring = [](Node n) {
    const auto op = gu::type_op_of(n);
    return (op == Ntype_op::Or || op == Ntype_op::Sext) && n.get_sink_pin(0).get_driver_pins().size() == 1;
  };
  const auto through_wiring = [&](Pin p) {
    for (int depth = 0; depth < 8 && !p.is_const() && wiring(p.get_master_node()); ++depth) {
      p = p.get_master_node().get_sink_pin(0).get_driver_pins().front();
    }
    return p;
  };
  // Only named physical drivers can override the default virtual tree.
  // A wiring node has no pin label and cannot be persisted as an RC root.
  const auto tree_label = [&](Pin p) {
    const auto driver = through_wiring(p);
    return driver.is_const() ? std::string{} : physical_label(driver);
  };
  // Select before editing: deleting a chain must not turn its later buffers
  // into apparent input boundaries, making the result depend on node order.
  std::vector<Node> remove;
  for (const auto& [node, origin] : origins) {
    const auto* cell = buffer(node, cells);
    if (!cell) {
      continue;
    }
    const auto original = origin.src_node;
    // A buffer the design instantiated (attrs::user_cell) is a timing anchor SDC can name: never bypassed.
    if (keep_structure(node) || keep_structure(original) || protected_names.contains(std::string(node.get_name()))) {
      ++result.protected_cells;
      continue;
    }
    const auto drivers = node.get_sink_pin(cell->inputs.front()).get_driver_pins();
    const auto out = output(node, *cell);
    if (drivers.size() != 1 || drivers.front().is_const() || gu::bits_of(drivers.front()) != 1 || gu::bits_of(out) != 1) {
      ++result.unsupported;
      continue;
    }
    const auto original_driver = input(original, *cell);
    const auto targets = sinks(output(original, *cell));
    // A buffer at a port of its module binds that port for the mapper. In the flattened copy only the design's own
    // ports still have one: with virtual buffer trees, a buffer at the boundary of an inner module is tree buffering
    // like any other and is bypassed.
    const auto reaches_output = [&](auto&& self, Pin p, int depth) -> bool {
      for (const auto& e : p.out_edges()) {
        const auto m = e.sink.get_master_node();
        if (m.is_output_node() || (depth < 8 && wiring(m) && self(self, m.get_driver_pin(hhds::Port_id{0}), depth + 1))) {
          return true;
        }
      }
      return false;
    };
    const auto source_pin = through_wiring(drivers.front());
    const bool design_port = (!source_pin.is_const() && source_pin.get_master_node().is_input_node()) || reaches_output(reaches_output, out, 0);
    if ((original_driver.get_master_node().is_input_node()
         || std::any_of(targets.begin(), targets.end(), [](Pin sink) { return sink.get_master_node().is_output_node(); }))
        && (!options.virtual_buffers || design_port)) {
      ++result.boundary;
      continue;
    }
    // With virtual buffer trees every tree is bypassed: the wide ones are exactly the nets the post-placement
    // expansion must rebuild, so keeping them whole (the cap) is only the fallback without virtual trees.
    if (!options.virtual_buffers && options.buffer_cleanup_max_fanout > 0) {
      const auto root = root_of(node);
      if (!root.is_const() && loads_of(root) > options.buffer_cleanup_max_fanout) {
        ++result.protected_cells;
        continue;
      }
    }
    remove.push_back(node);
  }
  // The order of the hash table above changes from run to run, and the last buffer at a root gives the tree its master.
  std::sort(remove.begin(), remove.end(), [](Node a, Node b) { return a.get_debug_nid() < b.get_debug_nid(); });
  if (options.virtual_buffers) {
    // One virtual node per tree root, recorded before the bypass rewires the loads onto it.
    for (auto node : remove) {
      const auto root = root_of(node);
      const auto label = tree_label(root);
      if (label.empty()) {
        continue;
      }
      auto& tree = result.virtual_trees[label];
      ++tree.buffers;
      tree.loads = static_cast<unsigned>(loads_of(root));
      if (input(node, *buffer(node, cells)) == root || tree.master.empty()) {
        tree.master = buffer(node, cells)->name;  // the drive the mapper put at the root
      }
    }
  }
  for (auto node : remove) {
    const auto* cell = buffer(node, cells);
    const auto driver = input(node, *cell);
    const auto out = output(node, *cell);
    gu::carry_signal_roles(out, driver);
    gu::carry_preroute_exclusion(out, driver);
    if (node.attr(attrs::preroute_exclude).has()) {
      driver.attr(attrs::preroute_net_exclude).set();
    }
    for (auto sink : sinks(out)) {
      gu::drop_drivers(sink);
      sink.connect_driver(driver);
    }
    node.del_node();
    ++result.removed;
  }
  if (options.virtual_buffers) {
    // Inverter pairs are buffering too: an inverter that drives another inverter is a polarity-neutral fanout stage
    // (a mapper's or an imported netlist's). The second inverters' loads move onto the first inverter's driver and
    // join that driver's virtual tree; the first inverter goes when nothing else reads it, and stays for the loads
    // that read the inverted value (picorv32 routed: +5% with the module-boundary bypass above, +10% together).
    // A port load, a fixed, protected or design-instantiated cell keeps its inverter.
    const auto inverter = [&](Node n) -> const Buffer* {
      const auto* c = combinational(n, cells);
      return c && c->inputs.size() == 1 && liberty::cell_truth(*c) == uint64_t{0x5555555555555555} ? c : nullptr;
    };
    const auto keep = [&](Node n) { return keep_structure(n) || protected_names.contains(std::string(n.get_name())); };
    std::vector<Node> candidates;
    for (auto n : result.graph->body().nodes()) {
      if (inverter(n)) {
        candidates.push_back(n);
      }
    }
    std::sort(candidates.begin(), candidates.end(), [](Node a, Node b) { return a.get_debug_nid() < b.get_debug_nid(); });
    absl::flat_hash_set<uint64_t> gone;
    for (auto first : candidates) {
      if (gone.contains(first.get_debug_nid()) || keep(first)) {
        continue;
      }
      const auto* a = inverter(first);
      const auto drivers = first.get_sink_pin(a->inputs.front()).get_driver_pins();
      const auto out = output(first, *a);
      if (drivers.size() != 1 || drivers.front().is_const() || gu::bits_of(drivers.front()) != 1 || gu::bits_of(out) != 1
          || drivers.front().get_master_node().is_input_node()) {
        continue;
      }
      const auto loads = sinks(out);
      std::vector<Node> seconds;
      bool ok = !loads.empty();
      bool partial = false;  // some loads read the inverted value itself: the first inverter stays for them
      for (auto load : loads) {
        auto second = load.get_master_node();
        const auto* b = second == first ? nullptr : inverter(second);
        bool fits = b && !keep(second) && !gone.contains(second.get_debug_nid()) && gu::bits_of(output(second, *b)) == 1;
        if (fits) {
          const auto targets = sinks(output(second, *b));
          fits = std::none_of(targets.begin(), targets.end(), [](Pin t) { return t.get_master_node().is_output_node(); });
        }
        if (!fits) {
          partial = true;
          continue;
        }
        if (std::find(seconds.begin(), seconds.end(), second) == seconds.end()) {
          seconds.push_back(second);
        }
      }
      if (!ok || seconds.empty()) {
        continue;
      }
      const auto root = drivers.front();
      unsigned rewired = 0;
      for (auto second : seconds) {
        const auto* b = inverter(second);
        const auto ob = output(second, *b);
        gu::carry_signal_roles(ob, root);
        gu::carry_preroute_exclusion(ob, root);
        for (auto sink : sinks(ob)) {
          gu::drop_drivers(sink);
          sink.connect_driver(root);
          ++rewired;
        }
        gone.insert(second.get_debug_nid());
        second.del_node();
      }
      gone.insert(first.get_debug_nid());
      if (!partial) {
        first.del_node();
      }
      result.inverter_pairs += static_cast<unsigned>(seconds.size());
      if (auto label = tree_label(root); !label.empty()) {
        auto& tree = result.virtual_trees[label];
        tree.buffers += static_cast<unsigned>(seconds.size()) + (partial ? 0 : 1);
        tree.loads += rewired;
      }
    }
  }
  merge_clock_gates();
  return result;
}
// Everything outside a windowed edit is off limits to repair: cells and ports whose center is outside the box.
static void protect_outside_window(std::set<std::string>& names, const Result& placed, const Options& options) {
  if (!options.edit_window) {
    return;
  }
  const auto& box = *options.edit_window;
  const auto inside = [&](double x, double y) { return x >= box.xl && x <= box.xh && y >= box.yl && y <= box.yh; };
  for (auto n : placed.graph->body().nodes()) {
    if (n.get_name().empty() || !n.attr(attrs::place).has()) {
      continue;
    }
    const Ann_place p = n.attr(attrs::place).get();
    if (!inside(p.x + p.width / 2., p.y + p.height / 2.)) {
      names.emplace(n.get_name());
    }
  }
  for (const auto& t : placed.floorplan.terminals) {
    if (!inside(double(t.x), double(t.y))) {
      names.insert("@port:" + std::string(t.name));
    }
  }
}

Repair_result window_edit(Result initial, const Options& options, const Window_edit& edit, const Evaluate& evaluate) {
  using namespace detail;
  const auto start = std::chrono::steady_clock::now();
  const auto& tech = options.technology().lef;
  const auto cells = inventory(options, tech, &initial.floorplan);
  if (!options.full || !initial.graph) {
    throw std::invalid_argument("a window edit needs a legal full placement");
  }
  Repair_result result;
  // A floorplan read back from a checkpoint's DEF has no cell sizes, which the ECO compares: take the graph's.
  {
    std::unordered_map<std::string, Ann_place> poses;
    for (auto n : initial.graph->body().nodes()) {
      if (!n.get_name().empty() && n.attr(attrs::place).has()) {
        poses.emplace(n.get_name(), n.attr(attrs::place).get());
      }
    }
    for (auto& c : initial.floorplan.components) {
      if (const auto it = poses.find(std::string(c.name)); it != poses.end()) {
        c.place.width = it->second.width;
        c.place.height = it->second.height;
      }
    }
  }
  result.libraries.push_back(std::make_unique<hhds::GraphLibrary>());
  auto graph = copy_with_callees(*result.libraries.back(), *initial.graph);
  if (!graph) {
    throw std::runtime_error("cannot clone the placement for a window edit");
  }
  Node macro;
  for (auto n : graph->body().nodes()) {
    if (n.get_name() == edit.macro) {
      macro = n;
    }
  }
  if (macro.is_invalid() || !macro.attr(attrs::place).has()) {
    throw std::invalid_argument("window edit: no placed instance named " + edit.macro);
  }
  const auto component = std::ranges::find_if(initial.floorplan.components, [&](const auto& c) { return std::string_view(c.name) == edit.macro; });
  if (component == initial.floorplan.components.end() || !physical::hard_macro(tech.macros.at(std::string(component->macro)))) {
    throw std::invalid_argument("window edit: " + edit.macro + " is not a hard macro");
  }
  const Ann_place from = macro.attr(attrs::place).get();
  const int64_t to_x = std::llround(edit.x_um * tech.dbu), to_y = std::llround(edit.y_um * tech.dbu);
  const double pad = edit.margin_um * tech.dbu;
  Options::Edit_window box{std::min<double>(from.x, to_x) - pad, std::min<double>(from.y, to_y) - pad, std::max<double>(from.x, to_x) + from.width + pad,
                           std::max<double>(from.y, to_y) + from.height + pad, edit.iterations};
  if (edit.apply) {
    Ann_place pose = from;
    pose.x = to_x;
    pose.y = to_y;
    if (!fits_repair_home(Clock_chunk_homes(repair_plan(initial, options)), macro, from, pose, true)) {
      throw std::invalid_argument("window edit would move " + edit.macro + " outside its floorplan chunk");
    }
    macro.attr(attrs::place).set(pose);
  }
  const auto movable = [](const Ann_place& p) { return p.status != Ann_place::Status::FIXED && p.status != Ann_place::Status::LOCKED; };
  const auto within = [&](const Ann_place& p) { return p.x >= box.xl && p.y >= box.yl && p.x + p.width <= box.xh && p.y + p.height <= box.yh; };
  // Buffers an earlier repair put in the box were sited for the old floorplan: bypass them and let repair start again.
  std::vector<std::string> removed;
  if (edit.unbuffer) {
    const auto protected_names
        = protected_buffers(*graph, cells, scan_special_pins(options.technology().cells, !pcrs_active(options)), !pcrs_active(options), options.control_ports);
    std::vector<Node> doomed;
    for (auto n : graph->body().nodes()) {
      const auto name = std::string(n.get_name());
      if (!name.starts_with("__place_rebuffer_") || protected_names.contains(name) || keep_structure(n) || !n.attr(attrs::place).has()
          || !within(n.attr(attrs::place).get())) {
        continue;
      }
      const auto* cell = buffer(n, cells);
      if (!cell || n.get_sink_pin(cell->inputs.front()).get_driver_pins().size() != 1) {
        continue;
      }
      const auto in = input(n, *cell), out = output(n, *cell);
      if (in.is_const() || gu::bits_of(in) != 1 || gu::bits_of(out) != 1) {
        continue;
      }
      doomed.push_back(n);
    }
    for (auto n : doomed) {
      const auto* cell = buffer(n, cells);
      const auto root = input(n, *cell), out = output(n, *cell);
      for (auto target : sinks(out)) {
        target.del_sink(out);
        target.connect_driver(root);
      }
      removed.emplace_back(n.get_name());
      n.del_node();
    }
  }
  std::vector<std::string> changed = removed;
  for (auto n : graph->body().nodes()) {
    if (n.get_name().empty() || !n.attr(attrs::place).has()) {
      continue;
    }
    if (const Ann_place p = n.attr(attrs::place).get(); movable(p) && within(p)) {
      changed.emplace_back(n.get_name());
    }
  }
  const auto replaced = changed.size() - removed.size();
  if (edit.apply) {
    changed.push_back(edit.macro);
  }
  const auto directory = options.output_dir + "/window_edit";
  fs::create_directories(directory);
  // The reference of the re-placement is the accepted frame with the macro already at its new place: fixed poses are
  // restored from it.
  auto frame = initial.floorplan;
  if (edit.apply) {
    for (auto& c : frame.components) {
      if (std::string_view(c.name) == edit.macro) {
        c.place.x = to_x;
        c.place.y = to_y;
      }
    }
  }
  auto trial_options = options;
  trial_options.accepted_chunk_plan = repair_plan(initial, options);
  trial_options.cache_dir.clear();
  trial_options.legalize_cells = true;
  trial_options.previous = std::make_shared<physical::Floorplan>(frame);
  trial_options.changed_cells = std::move(changed);
  trial_options.freeze_eco_exterior = true;
  trial_options.edit_window = box;
  if (edit.iterations > 1 && !initial.net_weights.empty()) {  // the timing weights the accepted placement ended with
    trial_options.net_weights = initial.net_weights;
  }
  trial_options.output_dir = directory;
  trial_options.own_frame = options.own_frame || options.floorplan.empty();
  trial_options.floorplan = directory + "/floorplan.def";
  write_eco_floorplan(frame, trial_options.floorplan);
  result.libraries.push_back(std::make_unique<hhds::GraphLibrary>());
  auto placed = place(*graph, *result.libraries.back(), trial_options);
  placed.gp_density_weight = initial.gp_density_weight;
  const auto replace_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  auto timing = evaluate(placed);
  const auto after_replace = timing;
  auto repair_options = trial_options;
  repair_options.freeze_eco_exterior = false;  // repair legalizes only what it adds or resizes
  repair_options.previous.reset();
  repair_options.changed_cells.clear();
  unsigned rounds = 0;
  while (rounds < edit.rounds) {
    ++rounds;
    const auto before = timing;
    auto sized = repair_buffers(std::move(placed), repair_options, evaluate, Repair_scope::sizing, std::move(timing));
    auto trees = repair_buffers(std::move(sized.placed), repair_options, evaluate, Repair_scope::design_after_sizing, std::move(sized.timing));
    placed = std::move(trees.placed);
    timing = trees.timing ? std::move(*trees.timing) : evaluate(placed);
    for (auto* libraries : {&sized.libraries, &trees.libraries}) {
      for (auto& library : *libraries) {
        result.libraries.push_back(std::move(library));
      }
    }
    if (!timing_improves(before, timing)) {
      break;
    }
  }
  // What changed, split by the box: outside it only legalization of nearby edits should show up.
  std::map<std::string, const physical::Component*> was;
  for (const auto& c : initial.floorplan.components) {
    was.emplace(std::string(c.name), &c);
  }
  unsigned moved_in = 0, moved_out = 0, resized_in = 0, resized_out = 0, added_in = 0, added_out = 0;
  for (const auto& c : placed.floorplan.components) {
    const bool in = c.place.x >= box.xl && c.place.x <= box.xh && c.place.y >= box.yl && c.place.y <= box.yh;
    const auto old = was.find(std::string(c.name));
    if (old == was.end()) {
      ++(in ? added_in : added_out);
    } else if (c.macro != old->second->macro) {
      ++(in ? resized_in : resized_out);
    } else if (c.place.x != old->second->place.x || c.place.y != old->second->place.y) {
      ++(in ? moved_in : moved_out);
    }
  }
  const auto slack = [](const std::optional<double>& v) { return v ? std::format("{:.3f}", *v) : std::string("null"); };
  const auto um = [&](double v) { return v / tech.dbu; };
  const auto report = std::format(
      "{{\"macro\":\"{}\",\"applied\":{},\"from_um\":[{:.3f},{:.3f}],\"to_um\":[{:.3f},{:.3f}],\"margin_um\":{},"
      "\"box_um\":[{:.3f},{:.3f},{:.3f},{:.3f}],\"cells_replaced\":{},\"buffers_removed\":{},\"repair_rounds\":{},"
      "\"moved\":[{},{}],\"resized\":[{},{}],\"added\":[{},{}],"
      "\"after_replace\":{{\"wns\":{},\"tns\":{}}},\"after_repair\":{{\"wns\":{},\"tns\":{}}},"
      "\"replace_s\":{:.2f},\"seconds\":{:.2f}}}",
      edit.macro, edit.apply, um(from.x), um(from.y), edit.x_um, edit.y_um, edit.margin_um, um(box.xl), um(box.yl), um(box.xh), um(box.yh), replaced,
      removed.size(), rounds, moved_in, moved_out, resized_in, resized_out, added_in, added_out, slack(after_replace.wns), slack(after_replace.tns),
      slack(timing.wns), slack(timing.tns), replace_s, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
  std::ofstream(options.output_dir + "/window_edit.json") << report << '\n';
  if (edit.apply) {
    const auto landed = std::ranges::find_if(placed.floorplan.components, [&](const auto& c) { return std::string_view(c.name) == edit.macro; });
    if (landed == placed.floorplan.components.end() || landed->place.x != to_x || landed->place.y != to_y) {
      throw std::runtime_error("window edit: " + edit.macro + " did not stay at the requested position");
    }
  }
  result.placed = std::move(placed);
  result.report = report;
  result.timing = std::move(timing);
  return result;
}

Fanout_networks detail::fanout_networks(const physical::Floorplan& frame, const Result& state, const Options& options) {
  auto roles = state.prects;
  roles.reset_is_data = false;
  roles.override_controls = true;
  roles.ports.clear();
  roles.pins.clear();
  // PCRS keeps synchronous reset paths in the placement timing graph. Its pre-CTS
  // exclusion sets deliberately omit them. Recover the electrical role on a private
  // copy, including both sides of each pipeline stage, then follow physical links.
  const auto seed = [&](const Node& node) {
    const bool stage = node.attr(attrs::pcrs_stage).has();
    for (const auto pin : node.out_sorted_pins()) {
      if (!stage && !(gu::signal_roles_of(pin) & attrs::signal_reset)) {
        continue;
      }
      const auto label = physical_label(pin);
      if (label.empty()) {
        continue;
      }
      auto& names = node.is_input_node() ? roles.reset_ports : roles.reset_pins;
      if (gu::bits_of(pin) <= 1) {
        names.insert(label);
      } else {
        for (int i = 0; i < gu::bits_of(pin); ++i) {
          names.insert(std::format("{}[{}]", label, i));
        }
      }
    }
    if (stage) {
      const auto io = node.get_subnode_io();
      if (!io) {
        return;
      }
      const auto& cells = options.technology().cells;
      for (const auto* group : {&cells.dffs, &cells.async_dffs}) {
        const auto it = std::ranges::find(*group, io->get_name(), &liberty::Dff_cell::name);
        if (it != group->end()) {
          roles.reset_pins.insert(physical::connection_label(std::string(node.get_name()), it->d_pin));
          break;
        }
      }
    }
  };
  seed(state.graph->get_input_node());
  for (const auto node : state.graph->body().nodes()) {
    seed(node);
  }
  auto networks = prects_networks(options.technology().lef, frame, roles);
  for (size_t i = 0; i < frame.nets.size(); ++i) {
    const auto& net = frame.nets[i];
    networks.clock_nets[i] = networks.clock_nets[i] || net.use == "CLOCK";
    networks.ignored[i] = !networks.clock_nets[i] && (net.use == "RESET" || state.late_reset_nets.contains(net.name.str()) || networks.ignored[i]);
  }
  return {std::move(networks.clock_nets), std::move(networks.ignored)};
}

// Independent of the mapper and the timing graph. Count the physical contacts of each exported
// net even if a missing model or a second driver prevents assigning a limit to it.
size_t write_def_fanout(const physical::Floorplan& frame, const Result& state, const Options& options, const std::string& path, bool routed) {
  const auto& tech = options.technology().lef;
  const auto networks = fanout_networks(frame, state, options);
  const auto limits = owner_limits(options, *state.graph);
  // PCRS bounds the buffers it inserts by the leaf limit (trunk stages only tighter). Every other clock driver
  // (a port, an ICG, a discrete gate or inverter, a divider flop) is a tree source under the clock source limit.
  std::unordered_set<std::string> stages;
  for (auto node : state.graph->body().nodes()) {
    if (node.attr(attrs::pcrs_clock_buffer).has()) {
      stages.emplace(node.get_name());
    }
  }
  std::unordered_map<std::string_view, const physical::Macro*> components;
  for (const auto& c : frame.components) {
    const auto m = tech.macros.find(c.macro);
    if (m != tech.macros.end()) {
      components.emplace(c.name.view(), &m->second);
    }
  }
  std::unordered_map<std::string_view, std::string_view> ports;
  for (const auto& t : frame.terminals) {
    ports.emplace(t.name, t.direction);
  }
  std::ofstream out(path);
  out.exceptions(std::ios::failbit | std::ios::badbit);
  size_t over = 0, excess = 0, unresolved = 0, deferred = 0;
  const bool held = !routed && options.hold_buffers;
  out << std::format(R"({{"schema_version":1,"stage":"{}","data_trees_held":{},"nets":[)", routed ? "routed" : "placed", held);
  bool first = true;
  for (size_t i = 0; i < frame.nets.size(); ++i) {
    const auto& net = frame.nets[i];
    if (net.tie >= 0 || net.use == "POWER" || net.use == "GROUND") {
      continue;
    }
    const physical::Connection* driver = nullptr;
    size_t drivers = 0, loads = 0, unknown = 0;
    for (const auto& pin : net.connections) {
      const bool port = pin.instance == "PIN";
      std::string_view direction;
      if (port) {
        if (auto it = ports.find(pin.pin.view()); it != ports.end()) {
          direction = it->second;
        }
      } else if (auto it = components.find(pin.instance.view()); it != components.end()) {
        const auto& pins = it->second->pins;
        if (auto p = pins.find(pin.pin); p != pins.end()) {
          direction = p->second.direction;
        }
      }
      if (direction == (port ? "INPUT" : "OUTPUT")) {
        driver = &pin;
        ++drivers;
      } else if (direction == (port ? "OUTPUT" : "INPUT")) {
        ++loads;
      } else {
        ++unknown;
      }
    }
    const bool clock = networks.clock[i];
    const bool reset = networks.reset[i];
    // Before CTS a primary clock has no tree to audit. Once installed, check sources and generated stages.
    unsigned cap = reset ? options.reset_fanout : options.virtual_buffer_fanout;
    if (clock) {
      cap = 0;
      if (driver && options.has_physical_clock_tree()) {
        const bool stage = driver->instance != "PIN" && stages.contains(driver->instance.str());
        cap = stage ? options.clock_leaf_fanout : options.clock_source_fanout;
      }
    }
    if (limits && driver && !reset && !clock) {
      if (auto it = limits->find(driver->instance.view()); it != limits->end()) {
        cap = std::min(cap, it->second);
      }
    }
    // Count the exported pins even when the placer still models a tree virtually.
    // A deferred data tree cannot excuse an overloaded reset or a routed net.
    const char* status = cap ? "ok" : "excluded";
    if (drivers != 1 || unknown) {
      status = "unresolved";
      ++unresolved;
    } else if (cap && loads > cap) {
      const bool pending = held && !reset && !clock;
      status = pending ? "deferred" : "over";
      deferred += pending;
      ++over;
      excess += loads - cap;
    }
    rapidjson::StringBuffer row;
    rapidjson::Writer<rapidjson::StringBuffer> w(row);
    w.StartObject();
    w.Key("net");
    w.String(net.name.str().c_str());
    w.Key("driver");
    w.String(drivers == 1 ? physical::connection_label(*driver).c_str() : "");
    w.Key("role");
    w.String(clock ? "clock" : reset ? "reset" : "data");
    w.Key("status");
    w.String(status);
    w.Key("limit");
    w.Uint(cap);
    w.Key("loads");
    w.Uint64(loads);
    w.Key("drivers");
    w.Uint64(drivers);
    w.Key("unknown");
    w.Uint64(unknown);
    w.EndObject();
    out << (first ? "" : ",") << row.GetString();
    first = false;
  }
  out << std::format(R"(],"over":{},"excess":{},"deferred":{},"unresolved":{},"passes":{}}})", over, excess, deferred, unresolved, !over && !unresolved)
      << '\n';
  return over;
}

void write_tree_shapes(const physical::Floorplan& frame, const Options& options, const std::vector<std::string>& roots, const std::string& path) {
  std::ofstream out(path);
  out.exceptions(std::ios::failbit | std::ios::badbit);
  out << "root\tcells\tmax_depth\tmax_fanout\tlongest_connection_um\tmissing_pins\n";
  if (roots.empty()) {
    return;
  }
  const auto& tech = options.technology().lef;
  const auto library = inventory(options, tech);
  std::unordered_map<std::string, std::string> repeater_output;
  for (const auto& [name, cell] : library) {
    if (cell.inputs.size() != 1) {
      continue;
    }
    const auto truth = liberty::cell_truth(cell);
    if (truth == uint64_t{0xaaaaaaaaaaaaaaaa} || truth == uint64_t{0x5555555555555555}) {
      repeater_output.emplace(name, cell.output);
    }
  }
  std::unordered_map<std::string_view, const physical::Component*> components;
  std::unordered_map<std::string_view, const physical::Terminal*> ports;
  for (const auto& c : frame.components) {
    components.emplace(c.name.view(), &c);
  }
  for (const auto& t : frame.terminals) {
    ports.emplace(t.name, &t);
  }
  using Endpoint = std::pair<const physical::Net*, const physical::Connection*>;
  std::map<Pin_label, Endpoint> nets;
  for (const auto& n : frame.nets) {
    for (const auto& c : n.connections) {
      nets.emplace(physical::connection_label(c), Endpoint{&n, &c});
    }
  }
  const auto location = [&](const physical::Connection& c) -> std::optional<std::pair<double, double>> {
    if (c.instance == "PIN") {
      const auto port = ports.find(c.pin.view());
      if (port == ports.end()) {
        return {};
      }
      return std::pair{port->second->x, port->second->y};
    }
    const auto inst = components.find(c.instance.view());
    if (inst == components.end()) {
      return {};
    }
    const auto& cell = *inst->second;
    const auto& macro = tech.macros.at(cell.macro);
    const auto pin = macro.pins.find(c.pin);
    if (pin == macro.pins.end() || pin->second.shapes.empty()) {
      return {};
    }
    const auto r = physical::placed_rect(macro, cell.place, frame.dbu, pin->second.shapes.front().rect);
    return std::pair{(r.xl + r.xh) / 2, (r.yl + r.yh) / 2};
  };
  for (const auto& root : roots) {
    std::vector<std::pair<Pin_label, unsigned>> pending{
        {root, 0}
    };
    std::set<Pin_label> visited;
    size_t cells = 0, missing = 0, max_fanout = 0;
    unsigned max_depth = 0;
    double longest = 0;
    while (!pending.empty()) {
      const auto [driver, depth] = pending.back();
      pending.pop_back();
      if (!visited.insert(driver).second) {
        continue;
      }
      const auto it = nets.find(driver);
      if (it == nets.end()) {
        ++missing;
        continue;
      }
      const auto [net, source] = it->second;
      const auto src = location(*source);
      max_depth = std::max(max_depth, depth);
      cells += depth != 0;
      max_fanout = std::max(max_fanout, net->connections.size() - 1);
      for (const auto& sink : net->connections) {
        if (&sink == source) {
          continue;
        }
        const auto dst = location(sink);
        if (src && dst) {
          longest = std::max(longest, std::abs(src->first - dst->first) + std::abs(src->second - dst->second));
        } else {
          ++missing;
        }
        if (const auto inst = components.find(sink.instance.view()); inst != components.end()) {
          const auto buffer = repeater_output.find(inst->second->macro.str());
          if (buffer != repeater_output.end() && sink.pin != buffer->second) {
            pending.emplace_back(physical::connection_label(sink.instance, buffer->second), depth + 1);
          }
        }
      }
    }
    out << root << '\t' << cells << '\t' << max_depth << '\t' << max_fanout << '\t' << longest / frame.dbu << '\t' << missing << '\n';
  }
}

struct Realized_tree {
  std::string driver;
  Buffer_tree tree;
  std::vector<std::string> buffers, sinks;
};

void sync_signal_terminal_nets(physical::Floorplan& frame) {
  // DEF records a terminal's owner both in PINS and in the owning NETS connection list.
  std::unordered_map<std::string_view, physical::Terminal*> ports;
  for (auto& port : frame.terminals) {
    ports.emplace(port.name, &port);
  }
  for (const auto& net : frame.nets) {
    for (const auto& pin : net.connections) {
      if (pin.instance == "PIN") {
        ports.at(pin.pin.view())->net = net.name.str();
      }
    }
  }
}

// Update only the split nets, their RC and the new components. Endcaps, IO, power, rows, and all original poses belong to the selected GR frame.
static void install_realized_trees(Result& placed, const Options& options, const Inventory& cells, const Apply_index& index,
                                   const std::vector<Realized_tree>& trees) {
  auto& frame = placed.floorplan;
  const auto original_cells = frame.components.size();
  placed.parasitics = std::make_shared<physical::Parasitics>(*placed.parasitics);
  auto& rc = *placed.parasitics;
  rc.identity.clear();
  std::map<Pin_label, size_t> def_nets, rc_nets;
  std::set<Pin_label> roots;
  std::set<Name> names;
  for (const auto& tree : trees) {
    roots.emplace(tree.driver);
  }
  for (size_t i = 0; i < frame.nets.size(); ++i) {
    names.insert(frame.nets[i].name);
    for (const auto& pin : frame.nets[i].connections) {
      const Pin_label label = pin.instance == "PIN" ? Pin_label(pin.pin) : Pin_label(pin.instance, pin.pin);
      if (roots.contains(label)) {
        def_nets.emplace(label, i);
      }
    }
  }
  for (size_t i = 0; i < rc.nets.size(); ++i) {
    if (roots.contains(rc.nets[i].driver)) {
      rc_nets.emplace(rc.nets[i].driver, i);
    }
  }
  const auto& tech = options.technology().lef;
  const auto wire = options.signal_wire(tech);
  const auto connection = [](const std::string& label) -> physical::Connection {
    const auto at = label.rfind(':');
    return at == std::string::npos ? physical::Connection{"PIN", label} : physical::Connection{label.substr(0, at), label.substr(at + 1)};
  };
  // Branches start at gcell centres. Give tall buffers legal sites together before computing pin locations and RC.
  size_t component = frame.components.size();
  for (const auto& tree : trees) {
    for (const auto& name : tree.buffers) {
      const auto node = index.nodes.at(name);
      frame.components.push_back({name, std::string(node.get_subnode_io()->get_name()), node.attr(attrs::place).get()});
    }
  }
  bool shifted = false;
  if (options.legroute_options.exclusions_block_routing) {
    for (const auto i : project_chunk_wishes(tech, frame, component)) {
      const auto& c = frame.components[i];
      index.nodes.at(c.name.str()).attr(attrs::place).set(c.place);
      shifted = true;
    }
  }
  const auto packed = anchor_late_multirow_cells(tech, placed, options, component);
  release_multirow_anchors(frame, packed);
  // A full tile can displace a buffer. Keep its binding consistent with the pose used to recheck routing.
  const bool update_tiles = (shifted || packed.full_core_scans) && options.plan_global_buffers && placed.buffer_plan && !placed.buffer_plan->empty();
  if (update_tiles && placed.buffer_plan.use_count() > 1) {
    placed.buffer_plan = std::make_shared<gcell::Hints>(*placed.buffer_plan);
  }
  for (const auto& anchor : packed.anchors) {
    const auto& c = frame.components[anchor.component];
    auto node = index.nodes.at(c.name.str());
    if (node.get_subnode_io()->get_name() != c.macro.view()) {
      change_custom_declaration(node, c.macro.str());
    }
    node.attr(attrs::place).set(c.place);
  }
  for (const auto& tree : trees) {
    const auto original = def_nets.at(tree.driver);
    std::set<Pin_label> expected{tree.driver};
    for (const auto& sink : tree.sinks) {
      expected.emplace(sink);
    }
    if (expected.size() != frame.nets[original].connections.size()
        || !std::ranges::all_of(frame.nets[original].connections, [&](const auto& pin) { return expected.contains(physical::connection_label(pin)); })) {
      throw std::runtime_error("GR buffer tree differs from physical endpoints: " + tree.driver);
    }
    std::vector<std::string> inputs, outputs;
    auto* assignment = update_tiles ? &placed.buffer_plan->buffers.at(tree.driver) : nullptr;
    for (size_t i = 0; i < tree.buffers.size(); ++i) {
      const auto& name = tree.buffers[i];
      const auto& buffer = frame.components.at(component++);
      const auto& master = buffer.macro.str();
      const auto& pose = buffer.place;
      const auto& macro = tech.macros.at(master);
      if (assignment && (shifted || is_multirow_core(tech, macro, frame))) {
        const auto tile = placed.buffer_plan->gcell_of(pose.x + pose.width / 2, pose.y + pose.height / 2);
        assignment->topology.branches.at(i).tile = tile;
        placed.buffer_plan->cells[name] = tile;
      }
      rc.cells.push_back({name, pose.x, pose.y, unsigned(pose.orientation), master, pose.width, pose.height});
      const auto& cell = cells.at(master);
      inputs.push_back(physical::connection_label(name, cell.inputs.front()));
      outputs.push_back(physical::connection_label(name, cell.output));
      for (const auto& pin : {cell.inputs.front(), cell.output}) {
        const auto [x, y] = placement_pin_offset(macro, pin, pose.orientation, frame.dbu);
        placed.pin_locations[physical::connection_label(name, pin)] = {pose.x + x, pose.y + y};
      }
    }
    const auto install = [&](const std::string& driver, const std::vector<Buffer_tree::Load>& loads, physical::Net& net) {
      net.connections = {connection(driver)};
      std::vector<std::pair<std::string, Point>> points{
          {driver, placed.pin_locations.at(driver)}
      };
      for (const auto& load : loads) {
        const auto& label = load.buffer ? inputs.at(load.index) : tree.sinks.at(load.index);
        net.connections.push_back(connection(label));
        points.emplace_back(label, placed.pin_locations.at(label));
      }
      return steiner_rc(driver, points, wire, frame.dbu);
    };
    rc.nets.at(rc_nets.at(tree.driver)) = install(tree.driver, tree.tree.root, frame.nets[original]);
    for (size_t i = 0; i < tree.buffers.size(); ++i) {
      physical::Net net;
      std::string name = gcell::stage_net(tree.buffers[i]);
      while (!names.emplace(name).second) {
        name += "_";
      }
      net.name = name;
      net.use = "SIGNAL";
      rc.nets.push_back(install(outputs[i], tree.tree.buffers[i].loads, net));
      frame.nets.push_back(std::move(net));
    }
  }
  update_supply_pins(tech, std::span(frame.components).first(original_cells), frame);
  sync_signal_terminal_nets(frame);
  placed.preroute_design.reset();  // its CSR referred to unsplit nets
  placed.cells_legal = false;      // the detailed router assigns sites to the remaining single-row cells
}

// The cells that can take the place of a gate: same pins, function and row height. The smallest first.
static std::vector<const Buffer*> strengths(const Buffer& from, const Inventory& cells, const Options& options) {
  const auto& macros = options.technology().lef.macros;
  const auto truth = liberty::cell_truth(from);
  std::vector<const Buffer*> result;
  for (const auto& [master, candidate] : cells) {
    if (candidate.inputs == from.inputs && candidate.output == from.output && candidate.footprint == from.footprint && candidate.resistance_ohm > 0
        && macros.at(master).height == macros.at(from.name).height && liberty::cell_truth(candidate) == truth && !matches_dont_use(master, options)) {
      result.push_back(&candidate);
    }
  }
  std::ranges::sort(result, [](const auto* a, const auto* b) { return std::tie(a->area, a->name) < std::tie(b->area, b->name); });
  return result;
}

// Screen the local choices on the actual split nets. Keep interacting
// critical edits together. The frame check measures all edits together
// on their final geometry, including electrically screened leaf removals.
class Tree_trials {
  livehd::timing::Whatif* timer;
  std::ofstream trace;
  const Result& placed;
  const Wire_rc wire;
  Virtual_expansion& stats;
  const double area;  // of the design
  size_t base = 0;
  double worst = 0, total = 0;

public:
  Tree_trials(const Options& options, const Result& state, Virtual_expansion& counts, double design_area)
      : timer(options.local_sizing ? options.whatif : nullptr)
      , placed(state)
      , wire(options.signal_wire(options.technology().lef))
      , stats(counts)
      , area(design_area) {
    if (timer) {
      if (debug::env<"LHD_REPAIR_TRACE">() && !options.output_dir.empty()) {
        trace.open(options.output_dir + "/tree_stages.tsv", std::ios::app);
      }
      base = timer->mark();
      worst = timer->wns();
      total = timer->tns();
    }
  }
  Tree_trials(const Tree_trials&) = delete;
  ~Tree_trials() { finish(); }
  void finish() {
    if (timer) {
      timer->rollback(base);
      timer = nullptr;
    }
  }
  bool active() const { return timer != nullptr; }
  void candidate(const std::string& driver, const Buffer& from, const Buffer& selected, double load, double slack, double band,
                 bool critical, size_t choices, double width) {
    if (trace.is_open()) {
      trace << driver << '\t' << from.name << '\t' << selected.name << '\t' << load << '\t' << slack << '\t' << band
            << "\tstage\t" << critical << '\t' << choices << '\t' << width << '\n';
    }
  }

  // Another master for a cell, none: the one it has, and the wires of the output that takes over the loads of some leaves, none: they stay.
  // These loads leave the nets they were on, so a removed leaf drives nothing from then on.
  void change(const std::string& cell, const std::string& master, const std::string& driver, std::span<const std::string> loads) {
    if (!master.empty()) {
      timer->resize(cell, master);
    }
    if (!loads.empty()) {
      std::vector<std::pair<std::string, std::pair<double, double>>> points;
      for (const auto& pin : loads) {
        points.emplace_back(pin, placed.pin_locations.at(pin));
      }
      points.emplace_back(driver, placed.pin_locations.at(driver));
      timer->set_net(steiner_rc(driver, points, wire, placed.floorplan.dbu));
    }
  }
  // Changes that were accepted before, all at once. They stay when no more gets lost with them than the check of the whole lets go.
  bool repeat(const std::function<void()>& changes) {
    const auto mark = timer->mark();
    ++stats.stage_trials;
    {
      const livehd::timing::Whatif::Group group(*timer);
      changes();
    }
    const auto wns = timer->wns(), tns = timer->tns();
    const auto noise = Setup_noise(timer->clock_period(), std::min(0., total));
    if (!(wns >= worst - noise.wns && tns >= total - noise.tns)) {
      timer->rollback(mark);
      return false;
    }
    worst = wns;
    total = tns;
    return true;
  }

  // `joins`: the driver takes over the loads of some leaves. `loads` are all its loads then. `added`: the area of the stages after less before.
  // `defer_setup`: its slack is far from the worst one.
  bool accept(const std::string& driver, Node node, const Buffer& from, const Buffer& to, bool joins, const std::vector<std::string>& loads, double added,
              bool defer_setup) {
    if (!timer) {
      return true;
    }
    const auto mark = timer->mark();
    ++stats.stage_trials;
    std::vector<std::string> pins = loads;
    pins.push_back(driver);
    // A strength change loads the preceding drivers, even on a side input.
    // Include those pins in the guard, never in the joined output RC tree.
    const auto outputs = pins.size();
    if (&from != &to) {
      for (const auto& input_name : from.inputs) {
        const auto input = node.get_sink_pin(input_name);
        pins.push_back(physical_label(input));
        for (auto source : input.get_driver_pins()) {
          pins.push_back(physical_label(source));
        }
      }
      std::ranges::sort(pins.begin() + outputs, pins.end());
      pins.erase(std::unique(pins.begin() + outputs, pins.end()), pins.end());
    }
    const auto electrical = timer->electrical(pins);
    // Reading an endpoint's hold slack here runs a full early walk after
    // every edit. Check all endpoints together on the extracted frame
    // below, including paths through logic beyond these immediate loads.
    const auto decision = [&](std::string_view reason) {
      if (trace.is_open()) {
        trace << driver << '\t' << from.name << '\t' << to.name << '\t' << loads.size() << '\t' << joins << '\t' << added << '\t' << reason << '\n';
      }
    };
    const auto undo = [&](std::string_view reason) {
      decision(reason);
      timer->rollback(mark);
      return false;
    };
    try {
      const livehd::timing::Whatif::Group group(*timer);
      change(std::string(node.get_name()), &from != &to ? to.name : "", driver, joins ? std::span(loads) : std::span<const std::string>{});
    } catch (const std::invalid_argument&) {
      return undo("invalid");
    } catch (const std::domain_error&) {
      return undo("domain");
    }
    const auto after = timer->electrical(pins);
    if (after.first > electrical.first || after.second > electrical.second + 1e-6) {
      return undo("electrical");
    }
    if (defer_setup && joins && &from == &to) {
      // The driver and its input load stay unchanged. Only its output
      // tree changes. Avoid walking every downstream clock path for
      // each off-critical leaf. Publish only after the full frame check.
      timer->rollback(mark);
      decision("deferred");
      ++stats.deferred_setup;
      ++stats.stage_kept;
      return true;
    }
    const auto wns = timer->wns(), tns = timer->tns();
    if (!(wns >= worst && tns >= total)) {
      return undo(wns < worst ? "wns" : "tns");
    }
    // Growth has to take off at least as large a share of the longest delay, or of the missing setup time, as it adds to the area.
    const double delay = timer->clock_period() - worst;
    const double gain = std::max(delay > 0 ? (wns - worst) / delay : 0., total < 0 ? (tns - total) / -total : 0.);
    if (after >= electrical && ((!joins && added >= 0 && gain <= 0) || gain * area < added)) {
      return undo("gain");
    }
    decision("accepted");
    worst = wns;
    total = tns;
    ++stats.stage_kept;
    return true;
  }
};

// The loads of a stage that takes over those of the `retired` leaves behind it. Empty: a repeater is no plain buffer.
static std::vector<std::string> joint_loads(const Realized_tree& tree, const std::vector<Buffer_tree::Load>& loads, const std::set<size_t>& retired,
                                            const Apply_index& index, const Inventory& cells) {
  std::vector<std::string> joint;
  for (const auto& load : loads) {
    if (!load.buffer) {
      joint.push_back(tree.sinks.at(load.index));
    } else if (retired.contains(load.index)) {
      for (const auto& edge : tree.tree.buffers.at(load.index).loads) {
        joint.push_back(tree.sinks.at(edge.index));
      }
    } else {
      const auto& child = tree.buffers.at(load.index);
      const auto* cell = buffer(index.nodes.at(child), cells);
      if (!cell) {
        return {};
      }
      joint.push_back(physical::connection_label(child, cell->inputs.front()));
    }
  }
  return joint;
}

// A batch of changes to the realized trees, built and timed.
struct Tree_batch {
  std::optional<Result> trial;  // none: it can't be built
  std::optional<Timing_feedback> score;
  std::string refusal;           // empty: it is as good as the frame before
  std::string worse;             // why single pins speak against it all the same
  std::set<std::string> blamed;  // the changed cells behind them
};

// Which changes can have made a pin worse: those of the cells that drive a net on the way to it or load one. The nets are those of the frame
// before the batch, where a removed leaf still has its own.
class Tree_blame {
  const std::vector<physical::Rc_net>& nets;
  const Timing_feedback& timing;  // of that frame
  const Apply_index& index;
  const std::map<std::string, const Buffer*>& sizes;
  const std::set<std::string>& bypass;
  std::set<std::string>& blamed;
  std::unordered_map<Pin_label, size_t> net_of;
  std::unordered_map<Name, std::vector<size_t>, Name::Identity_hash> inputs;  // the nets a cell loads
  std::set<std::string, std::less<>> through;                                 // the masters without state, with any number of outputs
  std::vector<bool> seen;

  void net(size_t i) {
    if (nets[i].driver.bare()) {
      return;  // a port switches as early with any load
    }
    for (const auto& node : nets[i].nodes) {
      if (const auto& cell = node.pin.instance().str(); sizes.contains(cell) || bypass.contains(cell)) {
        blamed.insert(cell);
      }
    }
  }

public:
  Tree_blame(const Result& placed, const Timing_feedback& timed, const Options& options, const Apply_index& graph,
             const std::map<std::string, const Buffer*>& resized, const std::set<std::string>& removed, std::set<std::string>& found)
      : nets(placed.parasitics->nets), timing(timed), index(graph), sizes(resized), bypass(removed), blamed(found), seen(nets.size()) {
    for (size_t i = 0; i < nets.size(); ++i) {
      for (const auto& node : nets[i].nodes) {
        if (!node.pin.empty() && net_of.emplace(node.pin, i).second && node.pin != nets[i].driver) {
          inputs[node.pin.instance()].push_back(i);
        }
      }
    }
    const auto& library = options.technology().cells;
    for (const auto& cell : library.combinational) {
      through.insert(cell.name);
    }
    for (const auto& drive : library.drives) {
      if (!drive.sequential) {
        through.insert(drive.name);
      }
    }
  }
  // At the pin alone. The limits of an output also depend on the slews at the inputs of its cell.
  void at(const Pin_label& pin, bool electrical) {
    const auto it = net_of.find(pin);
    if (it == net_of.end()) {
      return;
    }
    net(it->second);
    if (electrical && nets[it->second].driver == pin && !pin.bare()) {
      if (const auto loaded = inputs.find(pin.instance()); loaded != inputs.end()) {
        std::ranges::for_each(loaded->second, [&](size_t i) { net(i); });
      }
    }
  }
  // Back to the launches. Several captures share most of their logic: each net counts once.
  void behind(const Pin_label& capture) {
    std::vector<size_t> todo;
    const auto visit = [&](size_t i) {
      if (!seen[i]) {
        seen[i] = true;
        todo.push_back(i);
      }
    };
    if (const auto it = net_of.find(capture); it != net_of.end()) {
      visit(it->second);
    }
    while (!todo.empty()) {
      const auto i = todo.back();
      todo.pop_back();
      net(i);
      const auto& driver = nets[i].driver;
      if (const auto* pin = timing.find_label(driver); pin && pin->clock) {
        continue;  // logic can read a clock, but its tree is no part of the path
      }
      const auto cell = driver.bare() ? index.nodes.end() : index.nodes.find(driver.instance().str());
      const auto io = cell == index.nodes.end() ? nullptr : cell->second.get_subnode_io();
      const auto loaded = inputs.find(driver.instance());
      if (io && loaded != inputs.end() && through.contains(io->get_name())) {
        std::ranges::for_each(loaded->second, visit);
      }
    }
  }
};

// The wires of a batch are the same estimates as those of the buffer plans, so it is judged by the rule for their revisions.
static Tree_batch time_tree_batch(const Repair_result& result, const Options& options, const Evaluate& evaluate, const Inventory& cells,
                                  const Apply_index& index, const std::map<std::string, const Buffer*>& sizes, const std::set<std::string>& bypass) {
  Tree_batch batch;
  const auto& placed = result.placed;
  const auto& before = *result.timing;
  const auto& tech = options.technology().lef;
  batch.refusal = "contacts";
  auto trial = placed;
  trial.fp_library = std::make_shared<hhds::GraphLibrary>();
  trial.graph = copy_with_callees(*trial.fp_library, *placed.graph);
  if (!trial.graph) {
    throw std::runtime_error("could not clone realized buffer trees for sizing");
  }
  auto& frame = trial.floorplan;
  Node_index nodes;
  for (auto n : trial.graph->body().nodes()) {
    if (!n.get_name().empty()) {
      nodes.emplace(std::string(n.get_name()), n);
    }
  }
  // Only newly inserted identity leaves are removed. Each output net's
  // contacts replace its single input on the parent net.
  std::map<std::string, std::vector<physical::Connection>> contacts;
  for (const auto& name : bypass) {
    auto n = nodes.at(name);
    const auto* cell = buffer(n, cells);
    const auto front = input(n, *cell);
    const auto out = output(n, *cell);
    gu::carry_preroute_exclusion(out, front);
    for (auto sink : sinks(out)) {
      sink.del_sink(out);
      front.connect_sink(sink);
    }
    trial.net_weights.erase(physical_label(out));
    n.del_node();
  }
  std::erase_if(frame.nets, [&](const auto& net) {
    if (net.connections.empty() || !bypass.contains(net.connections.front().instance.str())) {
      return false;
    }
    const auto& source = net.connections.front();
    const auto& cell = *buffer(index.nodes.at(source.instance.str()), cells);
    if (source.pin != cell.output) {
      return false;
    }
    contacts[source.instance.str()].assign(net.connections.begin() + 1, net.connections.end());
    return true;
  });
  if (contacts.size() != bypass.size()) {
    return batch;
  }
  for (auto& net : frame.nets) {
    std::vector<physical::Connection> added;
    std::erase_if(net.connections, [&](const auto& contact) {
      const auto it = contacts.find(contact.instance.str());
      if (it == contacts.end()) {
        return false;
      }
      added.insert(added.end(), it->second.begin(), it->second.end());
      return true;
    });
    net.connections.insert(net.connections.end(), added.begin(), added.end());
  }
  for (auto& net : frame.special_nets) {
    std::erase_if(net.connections, [&](const auto& contact) { return bypass.contains(contact.instance.str()); });
  }
  std::erase_if(frame.components, [&](const auto& c) { return bypass.contains(c.name.str()); });
  const Clock_chunk_homes homes(repair_plan(placed, options));
  for (auto& c : frame.components) {
    if (const auto it = sizes.find(c.name.str()); it != sizes.end()) {
      auto node = nodes.at(it->first);
      auto resized = with_master(c, it->second->name, tech, frame, false);
      if (!fits_repair_home(homes, node, c.place, resized.place)) {
        batch.refusal = "home";
        batch.blamed.insert(it->first);
        return batch;  // It can include a leaf bypass that requires the larger driver.
      }
      change_master(node, *combinational(node, cells), *it->second);
      c = std::move(resized);
      node.attr(attrs::place).set(c.place);
    }
  }
  if (!growth_admissible(*trial.graph, options)) {
    batch.refusal = "growth_limit";
    return batch;
  }
  sync_signal_terminal_nets(frame);
  refresh_changed_parasitics(trial, placed.floorplan, options);
  auto score = evaluate(trial);
  // What a pin may lose without a say, as shares of the period. A hold slack that fails already is repaired in any case, so it may lose more.
  constexpr double kPinPart = .01, kFailingHoldPart = .1;
  const double period = before.clock_period > 0 ? before.clock_period : before.delay;
  auto refused = size_refusals(before, score);
  if (!bypass.empty()) {
    std::erase(refused, "no_improvement");  // a stage less is also a wire less
  }
  const bool wns_loss = std::ranges::contains(refused, "setup_wns"), setup_loss = wns_loss || std::ranges::contains(refused, "setup_tns");
  // WNS can fall while TNS improves. Freezing every negative pin in that
  // case can exclude every tree, even those on much faster paths. A TNS
  // regression alone still needs the whole failing band. The retry must
  // independently pass both checks on the new wires.
  const double setup_floor = wns_loss ? *before.wns : 0.;
  const bool delay_loss = std::ranges::contains(refused, "max_delay"), hold_loss = std::ranges::contains(refused, "hold_wns");
  const double worst_hold = std::min(0., before.hold_wns.value_or(0));
  const double estimated_room = before.trades_hold_for_gain(score) ? .05 * before.critical_path_ps() / before.time_unit_ps : 0.;
  bool hold_pin = false, electrical_pin = false;
  std::optional<Tree_blame> blame;
  std::vector<Pin_label> suspects;  // a loss of setup or a limit there says nothing about where it comes from
  std::ofstream trace;
  if (livehd::debug::env<"LHD_REPAIR_TRACE">()) {
    trace.open(options.output_dir + "/tree_refusals.tsv", std::ios::app);
  }
  score.for_each_pin([&](const auto& label, const auto& pin) {
    const auto* prior = before.find_label(label);
    if (!prior) {
      return;
    }
    const double hold_floor = prior->hold_slack.value_or(0) < 0 ? *prior->hold_slack - std::max(kFailingHoldPart * period, estimated_room)
                                                                : -std::max(kPinPart * period, estimated_room);
    const bool hold = prior->hold_slack && (!pin.hold_slack || *pin.hold_slack < hold_floor || (hold_loss && *pin.hold_slack < worst_hold));
    const bool electrical = pin.violations > prior->violations || pin.electrical_excess > prior->electrical_excess + 1e-6;
    hold_pin |= hold;
    electrical_pin |= electrical;
    const bool late = delay_loss && pin.arrival && *pin.arrival > before.delay + 1e-6 && (!prior->arrival || *pin.arrival > *prior->arrival);
    if (hold || late || electrical || (setup_loss && prior->slack && (!pin.slack || (*pin.slack < *prior->slack && *pin.slack < setup_floor)))) {
      if (!blame) {
        blame.emplace(placed, before, options, index, sizes, bypass, batch.blamed);
      }
      blame->at(label, electrical);
      // Both minimum checks and maximum delay are measured at endpoints. A changed branch several
      // gates upstream is invisible there.
      if (hold || late) {
        blame->behind(label);
      } else {
        suspects.emplace_back(label);
      }
      if (trace.is_open()) {
        trace << Pin_label(label).str() << '\t' << hold << '\t' << electrical << '\t' << prior->hold_slack.value_or(0) << '\t' << pin.hold_slack.value_or(0)
              << '\t' << prior->slack.value_or(0) << '\t' << pin.slack.value_or(0) << '\t' << late << '\n';
      }
    }
  });
  batch.refusal = refused.empty() ? "" : refused.front();
  batch.worse = hold_pin ? "hold_pin" : electrical_pin ? "electrical_pin" : "";
  if (batch.blamed.empty() && !(batch.refusal.empty() && batch.worse.empty())) {
    // A setup loss can show at an endpoint alone, as at a port, and a slew at a side input of its path makes one as well.
    std::ranges::for_each(suspects, [&](const auto& pin) { blame->behind(pin); });
  }
  batch.trial = std::move(trial);
  batch.score = std::move(score);
  return batch;
}

// The frame with the batch, when its wires still find their tracks.
static bool take_tree_batch(Repair_result& result, Tree_batch& batch, const Options& options, const Evaluate& evaluate, const std::vector<Realized_tree>& trees,
                            const std::map<std::string, const Buffer*>& sizes, const std::set<std::string>& bypass, Virtual_expansion& stats) {
  auto check = options;
  auto& route = check.legroute_options;
  route.keep_edge_capacity = true;
  route.follow(*result.placed.buffer_plan);
  route.retained_guides.reset();
  route.buffer_drive = {};
  // The clock sites are fixed. A few crowded tiles should not veto an
  // otherwise useful batch if moving nearby data cells restores capacity.
  route.repair_moves = !batch.trial->cells_legal && options.legroute_repair_passes ? options.legroute_repair_moves : 0;
  route.repair_reach = options.legroute_repair_reach;
  route.extend_repair = options.channel_refine;
  keep_moves_home(*batch.trial, options, route);
  Legroute_plan_report report;
  auto hints = global_route_hints(batch.trial->floorplan, check, &report, *batch.score);
  route.open_margins = hints.open_margins;
  const auto moves = spread_congested_tiles(*batch.trial, check, report, [&](const Result& next, Legroute_plan_report& trial) {
    auto candidate = global_route_hints(next.floorplan, check, &trial, *batch.score);
    return [&hints, moved = std::move(candidate)]() mutable { hints = std::move(moved); };
  });
  if (legroute_failure(report, false, "real").failed) {
    stats.size_verdict += "route_capacity";
    return false;
  }
  if (moves) {
    batch.score = evaluate(*batch.trial);
    const auto refusals = [&] {
      auto refused = size_refusals(*result.timing, *batch.score);
      if (!bypass.empty()) {
        std::erase(refused, "no_improvement");
      }
      return refused;
    };
    auto refused = refusals();
    // Expansion can overfill the original frame too. If the moves alone
    // lost setup, compare both alternatives with their required moves.
    // Keep any repairs of the original even if it wins the comparison.
    if (!refused.empty() && std::ranges::all_of(refused, [](auto reason) { return reason.starts_with("setup"); })) {
      size_t original_moves = 0;
      const auto original = realized_frame_plan(result.placed, options, original_moves, &*result.timing);
      if (original_moves) {
        result.timing = evaluate(result.placed);
        if (!legroute_failure(original, false, "real").failed) {
          refused = refusals();
        }
      }
      const auto& base = *result.timing;
      const auto& trial = *batch.score;
      diag::stat("synth.gr", "gr-tree-repair", "time")
          .msg("Original and sized trees after {} and {} site moves, WNS {:.2f} and {:.2f} ps, TNS {:.2f} and {:.2f} ps, area {:.2f} and {:.2f}",
               original_moves, moves, base.wns.value_or(0) * base.time_unit_ps, trial.wns.value_or(0) * trial.time_unit_ps,
               base.tns.value_or(0) * base.time_unit_ps, trial.tns.value_or(0) * trial.time_unit_ps, base.area, trial.area)
          .emit();
    }
    if (!refused.empty()) {
      stats.size_verdict += refused.front();
      return false;
    }
  }
  stats.size_verdict += "accepted";
  batch.trial->buffer_plan = std::make_shared<gcell::Hints>(std::move(hints));
  result.placed = std::move(*batch.trial);
  result.timing = std::move(*batch.score);
  stats.buffers -= bypass.size();
  stats.bypassed = bypass.size();
  stats.resized = sizes.size();
  result.realized_roots.clear();
  for (const auto& tree : trees) {
    if (std::ranges::any_of(tree.buffers, [&](const auto& name) { return !bypass.contains(name); })) {
      result.realized_roots.push_back(tree.driver);
    }
  }
  stats.expanded = result.realized_roots.size();
  return true;
}

// Use the RC of the split nets, including the actual pin loads. Select only
// adjacent stages here. One transaction checks all their changed input loads,
// clock margins and routing capacity before publishing the physical frame.
// `verdicts` gets what became of each tree. Those of an earlier plan for this frame are in `stats`.
static void size_realized_trees(Repair_result& result, const Options& options, const Evaluate& evaluate, const Inventory& cells, const Apply_index& index,
                                const std::vector<Realized_tree>& trees, const std::set<std::string>& protected_names, Virtual_expansion& stats,
                                Tree_choices& verdicts) {
  constexpr unsigned kTreeChecks = 4;  // timed batches, each without the trees that spoiled the one before
  const auto& placed = result.placed;
  const auto& before = *result.timing;
  if (!before.has_pins() || before.ranking_only || options.mutation_policy().no_sizing || !placed.buffer_plan || placed.buffer_plan->empty()) {
    return;
  }
  const auto& tech = options.technology().lef;
  const auto band = timing::window_limit(before.clock_period, before.wns.value_or(0), options.timing_window_percent);
  const auto limits = owner_limits(options, *placed.graph);
  std::map<std::string, const Buffer*> sizes;
  std::set<std::string> bypass;  // only newly inserted identity leaves
  std::map<std::string, std::vector<const Buffer*>> ladders;
  const Clock_chunk_homes homes(repair_plan(placed, options));
  // The new cells have no sites yet, so the density check of the global route tells where a wider one finds them. A narrower or removed one
  // gives none back: it can return when its tree spoils the batch. Without local sizing only free sites on the row count, and only for a driver.
  const auto with_memories = technology_of_memories(placed, options);
  const auto& all_masters = with_memories ? *with_memories : tech;
  auto room = options.local_sizing ? frame_site_room(placed.floorplan, options, all_masters) : std::optional<Site_room>{};
  const auto widths = options.local_sizing ? std::map<std::string, double>{} : gcell_resize_widths(placed.floorplan, options, *placed.buffer_plan);
  // Those of several rows have their sites by now.
  const auto exchange = late_multirow_exchange(all_masters, placed.floorplan, options);
  std::unordered_map<std::string_view, const physical::Component*> components;
  for (const auto& c : placed.floorplan.components) {
    components.emplace(c.name.view(), &c);
  }
  const auto wider
      = [&](const std::string& cell, const std::string& master) { return tech.macros.at(master).width > tech.macros.at(components.at(cell)->macro).width; };
  const auto keeps_corner = [&](const std::string& cell, const std::string& master) {
    return exchange.allows(size_t(components.at(cell) - placed.floorplan.components.data()), master);
  };
  const auto has_sites = [&](const std::string& cell, const std::string& master, bool root) {
    if (!keeps_corner(cell, master)) {
      return false;
    }
    if (!wider(cell, master)) {
      return true;
    }
    const auto& was = *components.at(cell);
    const auto now = with_master(was, master, tech, placed.floorplan, false);
    if (options.local_sizing) {
      return room && room->fits(was, now);
    }
    const auto limit = widths.find(cell);
    return !root || (limit != widths.end() && now.place.width <= limit->second);
  };
  const auto take_sites = [&](const std::string& cell, const std::string& master, bool back = false) {
    if (room && wider(cell, master)) {
      const auto& was = *components.at(cell);
      const auto now = with_master(was, master, tech, placed.floorplan, false);
      room->change(back ? now : was, back ? was : now);
    }
  };
  Tree_trials trials(options, placed, stats, before.area);
  // A tree that an earlier plan had as well keeps its verdict while its slacks stand. All these verdicts together must not cost time.
  constexpr double kSmallPart = .01;  // of the period
  std::vector<std::vector<double>> margins;
  std::set<std::string_view> kept;
  if (trials.active()) {
    const auto slack = [&](const std::string& pin) {
      const auto* timed = before.find_label(pin);
      return timed ? timed->slack.value_or(std::numeric_limits<double>::infinity()) : std::numeric_limits<double>::infinity();
    };
    for (const auto& tree : trees) {
      auto& slacks = margins.emplace_back(1, slack(tree.driver));
      std::ranges::transform(tree.sinks, std::back_inserter(slacks), slack);
    }
  }
  if (trials.active() && stats.choices && stats.choices->plan) {
    const auto changed = changed_trees(stats.choices->plan->buffers, placed.buffer_plan->buffers);
    const auto stands = [&](double a, double b) { return a == b || std::abs(a - b) <= kSmallPart * before.clock_period; };
    std::vector<std::pair<const Realized_tree*, const Tree_choices::Tree*>> same;
    for (size_t t = 0; t < trees.size(); ++t) {
      const auto& tree = trees[t];
      const auto old = changed.contains(tree.driver) ? stats.choices->trees.end() : stats.choices->trees.find(tree.driver);
      if (old == stats.choices->trees.end() || !std::ranges::equal(old->second.margins, margins[t], stands)) {
        continue;
      }
      const auto cell_of = [&](size_t stage) { return stage < tree.buffers.size() ? tree.buffers[stage] : Pin_label(tree.driver).instance().str(); };
      if (!std::ranges::all_of(old->second.masters,
                               [&](const auto& size) { return has_sites(cell_of(size.first), size.second, size.first == tree.buffers.size()); })) {
        continue;
      }
      same.emplace_back(&tree, &old->second);
      kept.insert(tree.driver);
      for (const auto i : old->second.retired) {
        bypass.insert(tree.buffers.at(i));
      }
      for (const auto& [stage, master] : old->second.masters) {
        sizes[cell_of(stage)] = &cells.at(master);
        take_sites(cell_of(stage), master);
      }
    }
    const auto repeat = [&] {
      for (const auto& [tree, old] : same) {
        for (size_t stage = 0; stage <= tree->buffers.size(); ++stage) {
          const bool root = stage == tree->buffers.size();
          const auto cell = root ? Pin_label(tree->driver).instance().str() : tree->buffers[stage];
          const auto& loads = root ? tree->tree.root : tree->tree.buffers[stage].loads;
          const auto size = old->masters.find(stage);
          const bool joins = std::ranges::any_of(loads, [&](const auto& load) { return load.buffer && old->retired.contains(load.index); });
          if (joins || size != old->masters.end()) {
            trials.change(cell, size == old->masters.end() ? "" : size->second,
                          root ? tree->driver : physical_label(output(index.nodes.at(cell), *buffer(index.nodes.at(cell), cells))),
                          joins ? joint_loads(*tree, loads, old->retired, index, cells) : std::vector<std::string>{});
          }
        }
      }
    };
    if (!sizes.empty() || !bypass.empty()) {
      if (!trials.repeat(repeat)) {
        for (const auto& [cell, master] : sizes) {
          take_sites(cell, master->name, true);
        }
        kept.clear();
        sizes.clear();
        bypass.clear();
      }
    }
  }
  stats.trees_kept = static_cast<unsigned>(kept.size());
  stats.leaf_candidates += static_cast<unsigned>(bypass.size());
  for (const auto& tree : trees) {
    if (kept.contains(tree.driver)) {
      continue;
    }
    const auto owner = Pin_label(tree.driver).instance().str();
    unsigned cap = options.virtual_buffer_fanout;
    if (options.virtual_buffer_route_fanout) {
      cap = std::min(cap, options.virtual_buffer_route_fanout);
    }
    if (limits && limits->contains(owner)) {
      cap = std::min(cap, limits->at(owner));
    }
    const auto stage = [&](const std::string& name, const std::vector<Buffer_tree::Load>& loads, bool root) {
      const auto found = index.nodes.find(name);
      if (found == index.nodes.end() || protected_names.contains(name)) {
        return;
      }
      const auto* from = combinational(found->second, cells);
      // PCRS fixes register sites. Its data output can still absorb a leaf
      // at exactly the same strength and pose, using fixed_drive below.
      const bool fixed_root = root && !from && fixed(found->second) && !found->second.attr(attrs::user_cell).has();
      if (!fixed_root && !can_size(found->second, options)) {
        return;
      }
      // A register or a multi-output cell can absorb a nearby leaf without
      // changing master. Price only this output, never a sibling's limits.
      Buffer fixed_drive;
      if (!from && root && trials.active() && index.output_drives) {
        const auto io = found->second.get_subnode_io();
        if (io) {
          const auto it = index.output_drives->find({std::string(io->get_name()), Pin_label(tree.driver).pin().str()});
          if (it != index.output_drives->end() && (it->second.sequential || io->get_output_pin_decls().size() > 1)) {
            const auto& drive = it->second;
            fixed_drive.name = drive.name;
            fixed_drive.output = drive.output;
            fixed_drive.max_capacitance_ff = drive.max_capacitance_ff;
            fixed_drive.max_transition_ps = drive.max_transition_ps;
            fixed_drive.max_fanout = drive.max_fanout;
            fixed_drive.intrinsic_ps = drive.intrinsic_ps;
            fixed_drive.resistance_ohm = drive.resistance_ohm;
            from = &fixed_drive;
          }
        }
      }
      if (!from || from->resistance_ohm <= 0) {
        return;
      }
      const auto driver = root ? tree.driver : physical_label(output(found->second, *from));
      const auto* pin = before.find_label(driver);
      if (!pin || !pin->load_ff || pin->clock) {
        return;
      }
      if (root && std::ranges::any_of(from->inputs, [&](const auto& input_name) {
            const auto drivers = found->second.get_sink_pin(input_name).get_driver_pins();
            return drivers.size() != 1 || gu::bits_of(drivers.front()) != 1;
          })) {
        return;
      }
      const auto& macro = tech.macros.at(from->name);
      auto& ladder = ladders[from->name];
      if (from != &fixed_drive && ladder.empty()) {
        ladder = strengths(*from, cells, options);
      }
      const auto choices = from == &fixed_drive ? std::span(&from, 1) : std::span(ladder);
      const auto& pose = *components.at(name);
      double widest = macro.width, too_wide = std::numeric_limits<double>::infinity();  // that finds sites, and that does not
      const auto fits = [&](const Buffer& cell, double ff, size_t count) {
        if (count > cap || (cell.max_fanout && count > *cell.max_fanout) || (cell.max_capacitance_ff && ff > *cell.max_capacitance_ff)) {
          return false;
        }
        const double slew = 2.2e-3 * cell.resistance_ohm * ff;
        if (cell.max_transition_ps && slew > *cell.max_transition_ps) {
          return false;
        }
        if (&cell == from) {
          return true;
        }
        const auto resized = with_master(pose, cell.name, tech, placed.floorplan, false);
        if (!keeps_corner(name, cell.name) || (!homes.regions.empty() && !fits_repair_home(homes, found->second, pose.place, resized.place))) {
          return false;
        }
        const double width = tech.macros.at(cell.name).width;
        if (width > widest && width < too_wide) {
          (has_sites(name, cell.name, root) ? widest : too_wide) = width;
        }
        return width <= widest;
      };
      const bool critical = options.local_sizing && before.wns && before.clock_period > 0 && pin->slack && *pin->slack <= band
                            && options.timing_window_percent > 0 && options.timing_max_cell_percent > 0;
      const Buffer* selected = from;
      double ff = *pin->load_ff;
      size_t count = loads.size();
      std::set<size_t> retired;
      double saved = 0;  // the area of these leaves
      // A leaf can move up only with all the other loads of its parent.
      for (const auto& load : loads) {
        if (!load.buffer) {
          continue;
        }
        const auto& branch = tree.tree.buffers.at(load.index);
        if (branch.loads.empty() || count - 1 + branch.loads.size() > cap || std::ranges::any_of(branch.loads, [](const auto& edge) { return edge.buffer; })) {
          continue;
        }
        const auto& child = tree.buffers.at(load.index);
        const auto node = index.nodes.at(child);
        const auto* buf = buffer(node, cells);
        if (!buf || keep_structure(node) || buf->input_capacitance_ff.empty()) {
          continue;
        }
        const auto* out = before.find_label(physical_label(output(node, *buf)));
        if (!out || !out->load_ff || out->clock) {
          continue;
        }
        const double merged = std::max(0., ff - buf->input_capacitance_ff.front()) + *out->load_ff;
        const auto fanout = count - 1 + branch.loads.size();
        const auto retained = options.local_sizing && sizes.contains(child) ? sizes.at(child) : buf;
        const auto delay = drive_cost(*selected, ff) + drive_cost(*retained, *out->load_ff);
        const Buffer* best = nullptr;
        for (const auto* to : choices) {
          if (!fits(*to, merged, fanout) || drive_cost(*to, merged) > delay
              || (to->area > selected->area + retained->area && (!critical || drive_cost(*to, merged) >= delay))) {
            continue;
          }
          if (!best || drive_cost(*to, merged) < drive_cost(*best, merged)) {
            best = to;
          }
          if (!critical) {
            break;
          }
        }
        if (best) {
          saved += retained->area;
          retired.insert(load.index);
          selected = best;
          ff = merged;
          count = fanout;
        }
      }
      // A legal stage on a limiting path can still be too slow. The
      // measured batch below charges its extra load to the parent.
      if (critical) {
        for (const auto* to : choices) {
          if (drive_cost(*to, ff) < drive_cost(*selected, ff) && fits(*to, ff, count)) {
            selected = to;
          }
        }
      }
      if (selected == from && (pin->violations || drive_stress(*from, *pin, before.time_unit_ps) > 1 || !fits(*from, ff, count))) {
        for (const auto* to : choices) {
          if (to->resistance_ohm < from->resistance_ohm && fits(*to, ff, count)) {
            selected = to;
            break;
          }
        }
      }
      trials.candidate(driver, *from, *selected, ff, pin->slack.value_or(0.), band, critical, choices.size(), widest);
      if (trials.active() && (!retired.empty() || selected != from)) {
        stats.leaf_candidates += retired.size();
        const auto joint = joint_loads(tree, loads, retired, index, cells);
        if (joint.empty()) {
          return;
        }
        const bool defer_setup = before.wns && before.clock_period > 0 && pin->slack && *pin->slack > std::max({0., band, *before.wns});
        if (!trials.accept(driver, found->second, *from, *selected, !retired.empty(), joint, selected->area - from->area - saved, defer_setup)) {
          if (retired.empty() || selected == from || !fits(*from, ff, count)
              || !trials.accept(driver, found->second, *from, *from, true, joint, -saved, defer_setup)) {
            return;
          }
          selected = from;
        }
      }
      for (const auto i : retired) {
        const auto& child = tree.buffers.at(i);
        bypass.insert(child);
        sizes.erase(child);
      }
      if (selected != from) {
        sizes[name] = selected;
        take_sites(name, selected->name);
      }
    };
    for (size_t i = 0; i < tree.buffers.size(); ++i) {
      stage(tree.buffers[i], tree.tree.buffers[i].loads, false);
    }
    stage(owner, tree.tree.root, true);
  }
  trials.finish();
  if (sizes.empty() && bypass.empty()) {
    stats.size_verdict = "no_candidates";
    return;
  }
  // The last batch that is as good as the frame, with its changes. A smaller one without the trees that spoiled some pin comes after it.
  struct Passing {
    Tree_batch batch;
    std::map<std::string, const Buffer*> sizes;
    std::set<std::string> bypass;
  };
  std::optional<Passing> passing;
  stats.size_verdict.clear();
  for (unsigned checks = 1;; ++checks) {
    auto batch = time_tree_batch(result, options, evaluate, cells, index, sizes, bypass);
    const auto blamed = std::exchange(batch.blamed, {});
    auto why = batch.refusal.empty() ? batch.worse : batch.refusal;
    bool last = checks == kTreeChecks;
    if (batch.refusal.empty()) {
      // Fewer changes spare single pins. That is not worth the setup gain of the others.
      const auto lost = passing ? size_refusals(*passing->batch.score, *batch.score) : std::vector<std::string_view>{};
      if (const auto setup = std::ranges::find_if(lost, [](auto reason) { return reason.starts_with("setup"); }); setup != lost.end()) {
        why = *setup;
        last = true;
      } else {
        passing.emplace(std::move(batch), sizes, bypass);
      }
    }
    if (why.empty()) {
      break;
    }
    // The exact geometry can expose a bad load on a preceding stage or
    // a hold failure beyond the local check. Freeze that entire tree,
    // including any driver change on which a bypass depended. Recheck
    // only if the surviving proposal is both nonempty and different.
    const auto previous = sizes.size() + bypass.size();
    std::vector<const Realized_tree*> changed, dropped;
    for (const auto& tree : trees) {
      const auto owns = [&](const auto& cells_of) {
        return cells_of.contains(Pin_label(tree.driver).instance()) || std::ranges::any_of(tree.buffers, [&](const auto& b) { return cells_of.contains(b); });
      };
      if (owns(sizes) || owns(bypass)) {
        changed.push_back(&tree);
        if (owns(blamed)) {
          dropped.push_back(&tree);
        }
      }
    }
    // Nothing passed yet, and the blame tells none of them from the others: the later half goes. What gains nothing gains no more that way.
    if (!passing && why != "no_improvement" && (dropped.empty() || dropped.size() == changed.size())) {
      dropped.assign(changed.begin() + (changed.size() + 1) / 2, changed.end());
    }
    for (const auto* tree : dropped) {
      sizes.erase(Pin_label(tree->driver).instance());
      for (const auto& b : tree->buffers) {
        sizes.erase(b);
        bypass.erase(b);
      }
    }
    stats.size_verdict += why;
    if (last || (sizes.empty() && bypass.empty()) || sizes.size() + bypass.size() == previous) {
      if (passing) {
        stats.size_verdict += " | ";
      }
      break;
    }
    stats.size_verdict += " | retry ";
  }
  const auto plan = placed.buffer_plan;
  if (!passing || !take_tree_batch(result, passing->batch, options, evaluate, trees, passing->sizes, passing->bypass, stats) || margins.empty()) {
    return;
  }
  verdicts.plan = plan;
  for (size_t t = 0; t < trees.size(); ++t) {
    auto& tree = verdicts.trees[trees[t].driver];
    // Small moves of a slack from plan to plan add up: it is compared with the one that a tree was tried at.
    tree.margins = kept.contains(trees[t].driver) ? stats.choices->trees.at(trees[t].driver).margins : std::move(margins[t]);
    for (size_t stage = 0; stage <= trees[t].buffers.size(); ++stage) {
      const auto cell = stage < trees[t].buffers.size() ? trees[t].buffers[stage] : Pin_label(trees[t].driver).instance().str();
      if (const auto size = passing->sizes.find(cell); size != passing->sizes.end()) {
        tree.masters.emplace(stage, size->second->name);
      }
      if (passing->bypass.contains(cell)) {
        tree.retired.insert(stage);
      }
    }
  }
}

static Repair_result expand_buffer_plans(Result initial, const Options& options, const Evaluate& evaluate, Virtual_expansion* stats,
                                         const Timing_feedback* fallback_timing = nullptr) {
  const bool shared_only = fallback_timing != nullptr;
  Repair_result result;
  Virtual_expansion local;
  auto& st = stats ? *stats : local;
  result.placed = std::move(initial);
  if (!options.virtual_buffers
      || (!options.plan_global_buffers && !options.virtual_repeater_model && !options.virtual_buffer_route_fanout
          && (!options.virtual_buffer_trees || options.virtual_buffer_trees->empty()))
      || !options.buffer_repair_allowed() || !result.placed.graph || !result.placed.parasitics) {
    return result;
  }
  const auto& tech = options.technology().lef;
  const auto cells = inventory(options, tech, &result.placed.floorplan);
  const auto protected_names = repeater_controls(options, *result.placed.graph, cells, &result.placed.floorplan);
  const auto limits = owner_limits(options, *result.placed.graph);
  const auto limit_of = [&](std::string_view owner) {
    if (limits) {
      if (const auto it = limits->find(owner); it != limits->end()) {
        return it->second;
      }
    }
    return std::max(2U, options.virtual_buffer_fanout);
  };
  // The fallback drive: the smallest identity buffer that may be used.
  const Buffer* fallback = nullptr;
  for (const auto& [name, cell] : cells) {
    if (identity(cell) && !matches_dont_use(name, options) && (!fallback || cell.area < fallback->area)) {
      fallback = &cell;
    }
  }
  // Pin capacitances for the electrical estimate below; the tree itself does not depend on the timer's slack or slew.
  auto score = shared_only ? *fallback_timing : st.choices ? *st.choices->frame : evaluate(result.placed);
  std::map<std::pair<std::string, std::string>, liberty::Output_drive> output_drives;
  for (const auto& drive : options.technology().cells.drives) {
    if (drive.sequential || options.local_sizing) {
      output_drives.emplace(std::pair{drive.name, drive.output}, drive);
    }
  }
  Node_index nodes;
  for (auto n : result.placed.graph->body().nodes()) {
    if (!n.get_name().empty()) {
      nodes.emplace(std::string(n.get_name()), n);
    }
  }
  // Whether the driver can carry the whole net by itself: a first-order, timer-independent electrical estimate
  // from the placed wire (RC nodes and edges) and the sink pins against the driver's Liberty limits. A net within
  // them stays direct (timing-driven repair may still split it); one over them -- a several-hundred-load decode
  // net -- is realized now, whatever the timer reported for it.
  const auto overloaded = [&](const physical::Rc_net& net) {
    const auto colon = net.driver.rfind(':');
    if (colon == std::string::npos) {
      return false;  // a port: its drive is the environment's
    }
    const auto found = nodes.find(net.driver.substr(0, colon));
    if (found == nodes.end()) {
      return false;
    }
    std::optional<double> max_cap, max_slew;
    double resistance = 0;
    if (const auto* cell = combinational(found->second, cells)) {
      max_cap = cell->max_capacitance_ff;
      max_slew = cell->max_transition_ps;
      resistance = cell->resistance_ohm;
    } else if (const auto io = found->second.get_subnode_io()) {
      const auto drive = output_drives.find({std::string(io->get_name()), net.driver.substr(colon + 1)});
      if (drive == output_drives.end() || !drive->second.sequential) {
        return false;
      }
      max_cap = drive->second.max_capacitance_ff;
      max_slew = drive->second.max_transition_ps;
      resistance = drive->second.resistance_ohm;
    } else {
      return false;
    }
    double load = 0, wire_r = 0;
    for (const auto& node : net.nodes) {
      load += node.capacitance_ff;
      if (!node.pin.empty() && node.pin != net.driver) {
        if (const auto* pin = score.find_label(node.pin)) {
          load += pin->capacitance_ff.value_or(0);
        }
      }
    }
    for (const auto& edge : net.edges) {
      wire_r += edge.resistance_ohm;
    }
    // 10-90% transition of a lumped driver plus half the wire's RC (Elmore of a distributed line), in ps.
    const double slew = 2.2 * (resistance * load + .5 * wire_r * load) * 1e-3;
    return (max_cap && *max_cap > 0 && load > *max_cap) || (max_slew && *max_slew > 0 && slew > *max_slew);
  };
  const auto route_rc = options.virtual_repeater_model ? wire_rc(options, tech) : std::pair{0., 0.};
  const auto max_span = options.virtual_repeater_model && fallback ? 2 * wire_limit(*fallback, route_rc.first, route_rc.second) * tech.dbu
                                                                   : std::numeric_limits<double>::infinity();
  const auto long_branch = [&](const physical::Rc_net& net) {
    if (!std::isfinite(max_span)) {
      return false;
    }
    const auto root = result.placed.pin_locations.find(net.driver);
    if (root == result.placed.pin_locations.end()) {
      return false;
    }
    for (const auto& pin : net.nodes) {
      if (!pin.pin.empty()) {
        const auto p = result.placed.pin_locations.find(pin.pin);
        if (p != result.placed.pin_locations.end()
            && std::abs(root->second.first - p->second.first) + std::abs(root->second.second - p->second.second) > max_span) {
          return true;
        }
      }
    }
    return false;
  };
  const std::map<std::string, Options::Virtual_buffer> empty;
  const auto& roots = options.virtual_buffer_trees ? *options.virtual_buffer_trees : empty;
  std::vector<Edit> selected;
  if (options.plan_global_buffers) {
    if (!result.placed.buffer_plan) {
      throw std::runtime_error("accepted global buffer plan missing");
    }
    for (const auto& [driver, assignment] : result.placed.buffer_plan->buffers) {
      Pin_label label(driver);
      const auto owner = label.bare() ? "__port_" + driver : label.instance().str();
      selected.push_back({"global_buffer", owner, assignment.master, limit_of(owner), 0, driver,
                          shared_only && !assignment.forks.empty() ? "shared_fork" : "global_buffer", 1});
    }
  } else {
    // PCRS built the reset trees, under a limit of their own.
    std::unordered_set<std::string> resets;
    if (options.virtual_buffer_route_fanout && !protect_reset_tree(options)) {
      const auto networks = fanout_networks(result.placed.floorplan, result.placed, options);
      for (size_t i = 0; i < networks.reset.size(); ++i) {
        if (networks.reset[i]) {
          for (const auto& pin : result.placed.floorplan.nets[i].connections) {
            resets.insert(physical::connection_label(pin));
          }
        }
      }
    }
    for (const auto& net : result.placed.parasitics->nets) {
      const auto colon = net.driver.rfind(':');
      const auto owner = colon == std::string::npos ? "__port_" + net.driver : net.driver.substr(0, colon);
      const auto fanout = limit_of(owner);
      auto route_fanout = options.virtual_buffer_route_fanout;
      if (fanout < options.virtual_buffer_fanout) {
        route_fanout = route_fanout ? std::min(fanout, route_fanout) : fanout;
      }
      if (resets.contains(net.driver)) {
        route_fanout = std::max(route_fanout, options.reset_fanout);
      }
      const auto tree = roots.find(net.driver);
      if (tree == roots.end()) {
        // A partition-boundary buffer or primary port can exceed the routing fanout limit without a recorded tree.
        // The clock tree handles clock nets separately.
        if ((!options.virtual_repeater_model && route_fanout <= 0) || fallback == nullptr) {
          continue;
        }
        const auto wide_loads = std::count_if(net.nodes.begin(), net.nodes.end(), [](const auto& p) { return !p.pin.empty(); }) - 1;
        const bool wide = route_fanout > 0 && wide_loads > route_fanout;
        if (!wide && !(options.virtual_repeater_model && (overloaded(net) || long_branch(net)))) {
          continue;
        }
        bool clocked = false;
        for (const auto& node : net.nodes) {
          if (!node.pin.empty()) {
            if (const auto* pin = score.find_label(node.pin); pin && pin->clock) {
              clocked = true;
              break;
            }
          }
        }
        const auto source = nodes.find(owner);
        if (clocked || protected_names.contains(owner) || protected_names.contains("@port:" + net.driver)
            || (source != nodes.end() && constant(source->second, options))) {
          continue;
        }
        ++st.unrecorded;
        selected.push_back({"virtual", owner, fallback->name, fanout, 0, net.driver, wide ? "wide" : "virtual", 1, double(wide_loads) / fanout});
        continue;
      }
      ++st.roots;
      const auto loads = std::count_if(net.nodes.begin(), net.nodes.end(), [](const auto& p) { return !p.pin.empty(); }) - 1;
      const bool wide = route_fanout > 0 && loads > route_fanout;
      const bool heavy = overloaded(net);
      if (options.virtual_repeater_model ? (!wide && !heavy && !long_branch(net)) : (loads <= static_cast<int64_t>(fanout) || (!wide && !heavy))) {
        ++st.skipped;  // within the mapper's fanout (GP-time repair or a narrow tree), or electrically fine direct
        continue;
      }
      st.wide += !heavy;
      if (protected_names.contains(owner) || protected_names.contains("@port:" + net.driver)) {
        ++st.skipped;
        continue;
      }
      const auto seed = cells.find(tree->second.master);
      const auto* master = seed != cells.end() && identity(seed->second) && !matches_dont_use(seed->first, options) ? &seed->second : fallback;
      if (!master) {
        ++st.failed;
        continue;
      }
      selected.push_back({"virtual", owner, master->name, fanout, 0, net.driver, heavy && fanout == options.virtual_buffer_fanout ? "virtual" : "wide", 1, double(loads) / fanout});
    }
  }
  std::sort(selected.begin(), selected.end(), [&](const Edit& a, const Edit& b) {
    if (options.realizing_buffers && a.stress != b.stress) {
      return a.stress > b.stress;
    }
    return a.driver < b.driver;
  });
  if (selected.empty()) {
    if (options.plan_global_buffers && options.realizing_buffers) {  // the plan does without repeaters: this is its realized state
      result.timing = std::move(score);
    }
    return result;
  }
  auto draft = std::make_shared<hhds::GraphLibrary>();
  auto graph = copy_with_callees(*draft, *result.placed.graph);
  if (!graph) {
    throw std::runtime_error("cannot clone the placement for virtual buffer expansion");
  }
  Apply_index index(*graph, result.placed);
  if (options.local_sizing) {
    index.output_drives.emplace(std::move(output_drives));
  }
  // The trees that synthesis left to this step are no timing growth.
  std::optional<Options> realization_options;
  if ((options.realizing_buffers || options.virtual_buffer_route_fanout) && options.growth_budget) {
    realization_options = options;
    realization_options->growth_budget = std::make_shared<Growth_budget>(*options.growth_budget);
    realization_options->growth_budget->electrical = true;
  }
  std::optional<Physical_size> before_trees;
  if (options.virtual_buffer_route_fanout && !options.realizing_buffers && options.growth_budget) {
    before_trees = physical_size(*graph, tech, nullptr, {}, &options.growth_budget->constants);
    index.growth_size = before_trees;
  }
  std::ofstream refusals;
  if (options.realizing_buffers) {
    refusals.open(options.output_dir + (shared_only ? "/fork_refusals.tsv" : "/buffer_refusals.tsv"));
    refusals.exceptions(std::ios::failbit | std::ios::badbit);
    refusals << "driver\treason\n";
  }
  std::vector<Realized_tree> realized;
  std::vector<std::string> changed;
  for (const auto& edit : selected) {
    // apply plans and validates before mutating, so a refused plan leaves the net's direct wiring for the next try.
    std::optional<Buffer_tree> tree;
    for (const auto* kind : {"virtual", "virtual_fixed"}) {
      auto attempt = edit;
      if (!options.plan_global_buffers) {
        attempt.kind = kind;
      }
      index.tree_instances.clear();
      try {
        tree = apply(*graph, cells, attempt, protected_names, result.placed, score, realization_options ? *realization_options : options, tech, &index);
      } catch (const std::runtime_error& e) {
        if (options.realizing_buffers && (options.plan_global_buffers || attempt.kind == "virtual_fixed")) {
          refusals << edit.driver << '\t' << e.what() << '\n';
        }
        if (shared_only) {
          return {};
        }
        if (options.plan_global_buffers) {
          throw Unrealizable_tree(edit.driver, e.what());
        }
        tree.reset();
      }
      if (tree && !tree->buffers.empty()) {
        st.fixed += attempt.kind == "virtual_fixed";
        break;
      }
    }
    if (tree && !tree->buffers.empty()) {
      if (options.buffers_after_gr) {
        result.realized_roots.push_back(edit.driver);
      }
      ++st.expanded;
      st.buffers += static_cast<unsigned>(tree->buffers.size());
      changed.push_back(edit.node);
      if (options.realizing_buffers) {
        realized.push_back({edit.driver, std::move(*tree), std::move(index.tree_instances), std::move(index.tree_leaves)});
      }
    } else {
      ++st.failed;
    }
  }
  if (changed.empty()) {
    result.timing = std::move(score);
    return result;
  }
  if (before_trees) {
    st.added_cells = static_cast<int64_t>(index.growth_size->cells) - static_cast<int64_t>(before_trees->cells);
    st.added_um2 = index.growth_size->area_um2 - before_trees->area_um2;
  }
  if (options.realizing_buffers) {
    install_realized_trees(result.placed, options, cells, index, realized);
    result.placed.graph = std::move(graph);
    result.placed.fp_library = std::move(draft);
    result.placed.net_weights = std::move(index.weights);
    if (shared_only) {
      result.timing = std::move(score);  // measured fallback with the original direct loads
    } else {
      score = {};  // the trees are planned: the next timing does not need the old one beside it
      result.timing = evaluate(result.placed);
    }
    bool timed_pairs = false;
    if (options.pair_virtual_buffers) {
      std::set<std::string> branches;
      for (const auto& tree : realized) {
        if (!shared_only || !result.placed.buffer_plan->buffers.at(tree.driver).forks.empty()) {
          branches.insert(tree.buffers.begin(), tree.buffers.end());
        }
      }
      unsigned merged_new = 0;
      std::string reason;
      const Evaluate time_pairs = [&](const Result& frame) {
        timed_pairs = true;
        return evaluate(frame);
      };
      st.paired_buffers = pack_virtual_forks(result, realization_options ? *realization_options : options, time_pairs, branches, protected_names, &merged_new,
                                             shared_only ? &reason : nullptr);
      if (!reason.empty()) {
        for (const auto& [driver, tree] : result.placed.buffer_plan->buffers) {
          if (!tree.forks.empty()) {
            refusals << driver << '\t' << reason << '\n';
          }
        }
      }
      st.buffers -= merged_new;
    }
    if (!shared_only && !st.paired_buffers && options.buffers_after_gr) {
      if (timed_pairs && options.local_sizing && options.whatif) {
        result.timing = evaluate(result.placed);  // the timer still stands on the frame with the refused pairs
      }
      auto choices = std::make_shared<Tree_choices>();
      choices->frame = st.choices ? st.choices->frame : std::make_shared<const Timing_feedback>(std::move(score));
      size_realized_trees(result, realization_options ? *realization_options : options, evaluate, cells, index, realized, protected_names, st, *choices);
      st.choices = std::move(choices);
    }
    return result;
  }
  auto trial_options = options;
  trial_options.accepted_chunk_plan = repair_plan(result.placed, options);
  trial_options.legalize_cells = true;
  trial_options.cache_dir.clear();
  const auto directory = options.output_dir + "/virtual_buffers";
  fs::create_directories(directory);
  trial_options.net_weights = std::move(index.weights);
  trial_options.previous = std::make_shared<physical::Floorplan>(result.placed.floorplan);
  trial_options.changed_cells = std::move(changed);
  trial_options.output_dir = directory;
  trial_options.own_frame = options.own_frame || options.floorplan.empty();
  trial_options.floorplan = directory + "/floorplan.def";
  auto frame = result.placed.floorplan;
  std::erase_if(frame.components, [](const auto& c) { return c.place.status != Ann_place::Status::FIXED && c.place.status != Ann_place::Status::LOCKED; });
  for (auto& port : frame.terminals) {
    port.status = Ann_place::Status::FIXED;
  }
  physical::write_def(frame, trial_options.floorplan);
  // Displacement accounting (the space question): where the planner put each new buffer against where legalization
  // found room, and how far the existing cells had to move for them.
  std::map<std::string, std::pair<int64_t, int64_t>> before, seeds;
  for (const auto& c : result.placed.floorplan.components) {
    before.emplace(std::string(c.name), std::pair{c.place.x, c.place.y});
  }
  for (auto n : graph->body().nodes()) {
    if (const auto name = std::string(n.get_name()); !name.empty() && !before.contains(name) && n.attr(attrs::place).has()) {
      const Ann_place seed = n.attr(attrs::place).get();
      seeds.emplace(name, std::pair{seed.x, seed.y});
    }
  }
  auto owner = std::make_unique<hhds::GraphLibrary>();
  auto placed = place(*graph, *owner, trial_options);
  placed.gp_density_weight = result.placed.gp_density_weight;
  {
    const double dbu = placed.floorplan.dbu > 0 ? double(placed.floorplan.dbu) : 1.0;
    double moved = 0, inserted = 0;
    for (const auto& c : placed.floorplan.components) {
      const auto name = std::string(c.name);
      const auto at = [&](const auto& m) { return m.find(name); };
      double d = -1;
      if (const auto b = at(before); b != before.end()) {
        d = (std::abs(c.place.x - b->second.first) + std::abs(c.place.y - b->second.second)) / dbu;
        if (d > 0) {
          ++st.moved_cells;
          moved += d;
          st.moved_max_um = std::max(st.moved_max_um, d);
        }
      } else if (const auto seed = at(seeds); seed != seeds.end()) {
        d = (std::abs(c.place.x - seed->second.first) + std::abs(c.place.y - seed->second.second)) / dbu;
        inserted += d;
        st.buffer_max_um = std::max(st.buffer_max_um, d);
        ++st.placed_buffers;
      }
    }
    st.moved_mean_um = st.moved_cells ? moved / st.moved_cells : 0;
    st.buffer_mean_um = st.placed_buffers ? inserted / st.placed_buffers : 0;
  }
  auto next = evaluate(placed);
  result.placed = std::move(placed);
  result.libraries.push_back(std::move(owner));
  refresh_repair_weights(result.placed, options, next);
  std::ofstream(directory + "/report.json") << std::format(
      "{{\"roots\":{},\"expanded\":{},\"fixed\":{},\"buffers\":{},\"skipped\":{},\"failed\":{},\"wide\":{},\"unrecorded\":{},"
      "\"buffer_disp_mean_um\":{:.3f},"
      "\"buffer_disp_max_um\":{:.3f},\"moved_cells\":{},\"moved_mean_um\":{:.3f},\"moved_max_um\":{:.3f},\"wns_before\":{},"
      "\"wns_after\":{}}}\n",
      st.roots, st.expanded, st.fixed, st.buffers, st.skipped, st.failed, st.wide, st.unrecorded, st.buffer_mean_um, st.buffer_max_um, st.moved_cells,
      st.moved_mean_um, st.moved_max_um, score.wns.value_or(0), next.wns.value_or(0));
  result.timing = std::move(next);
  return result;
}
Repair_result expand_virtual_buffers(Result initial, const Options& options, const Evaluate& evaluate, Virtual_expansion* stats) {
  if (!options.pair_virtual_buffers || !options.plan_global_buffers || !options.virtual_buffers || !options.realizing_buffers
      || !options.buffer_repair_allowed() || !initial.buffer_plan || !initial.graph || !initial.parasitics) {
    return expand_buffer_plans(std::move(initial), options, evaluate, stats);
  }
  auto plans = deferred_forks(initial, options);
  if (plans.empty()) {
    return expand_buffer_plans(std::move(initial), options, evaluate, stats);
  }
  Virtual_expansion original, extra;
  auto result = expand_buffer_plans(initial, options, evaluate, &original);
  const auto required = std::ranges::count_if(plans, [](const auto& entry) { return !entry.second.forks.empty(); });
  initial.buffer_plan = std::make_shared<gcell::Hints>(*initial.buffer_plan);
  initial.buffer_plan->buffers = std::move(plans);
  auto trial = expand_buffer_plans(std::move(initial), options, evaluate, &extra, &result.timing.value());
  if (extra.paired_buffers == required) {
    result = std::move(trial);
    original = extra;
  }
  if (stats) {
    *stats = original;
  }
  return result;
}
bool timing_improves(const Timing_feedback& before, const Timing_feedback& after) { return retain(before, after); }
std::vector<std::string_view> timing_refusals(const Timing_feedback& before, const Timing_feedback& after) { return retention_failures(before, after); }
Timing_feedback timing_feedback(std::string_view text) {
  rapidjson::Document json;
  json.Parse(text.data(), text.size());
  if (json.HasParseError() || !json.IsObject() || !json.HasMember("designs") || !json["designs"].IsArray() || json["designs"].Size() != 1) {
    throw std::runtime_error("buffer repair requires one timing design");
  }
  const auto& d = json["designs"][0];
  if (!d.HasMember("max_delay") || !d.HasMember("area") || !d.HasMember("electrical") || !d.HasMember("timing_cells_complete")
      || !d["timing_cells_complete"].GetBool()) {
    throw std::runtime_error("buffer repair requires complete cell timing, area and electrical feedback");
  }
  Timing_feedback result;
  result.delay = d["max_delay"].GetDouble();
  result.area = d["area"].GetDouble();
  if (d.HasMember("wns")) {
    result.wns = d["wns"].GetDouble();
  }
  if (d.HasMember("tns")) {
    result.tns = d["tns"].GetDouble();
  }
  if (d.HasMember("hold_wns")) {
    result.hold_wns = d["hold_wns"].GetDouble();
  }
  result.violations = d["electrical"]["violations"].GetUint();
  result.electrical_excess = d["electrical"]["excess"].GetDouble();
  result.electrical_pin_feedback = d.HasMember("electrical_pin_feedback") && d["electrical_pin_feedback"].GetBool();
  for (const auto& point : d["path"].GetArray()) {
    result.path.emplace_back(point["pin"].GetString());
  }
  if (d.HasMember("time_unit_ps")) {
    result.time_unit_ps = d["time_unit_ps"].GetDouble();
  }
  std::map<std::string, std::string> physical_names;
  if (d.HasMember("physical_pins")) {
    for (const auto& pin : d["physical_pins"].GetArray()) {
      Timing_feedback::Pin p;
      const auto number
          = [&](const char* key) -> std::optional<double> { return pin.HasMember(key) ? std::optional<double>{pin[key].GetDouble()} : std::nullopt; };
      p.arrival = number("arrival");
      p.required = number("required");
      p.slew = number("slew");
      p.load_ff = number("load_ff");
      p.slack = number("slack");
      p.capacitance_ff = number("capacitance_ff");
      p.hold_slack = number("hold_slack");
      p.clock = pin["clock"].GetBool();
      p.violations = pin.HasMember("violations") ? pin["violations"].GetUint() : 0;
      p.electrical_excess = number("electrical_excess").value_or(0);
      if (!result.find_label(pin["pin"].GetString())) {
        result.pin(pin["pin"].GetString()) = p;
      }
      physical_names.emplace(pin["timer_pin"].GetString(), pin["pin"].GetString());
    }
  }
  for (auto& point : result.path) {
    if (const auto it = physical_names.find(point); it != physical_names.end()) {
      point = it->second;
    }
  }
  return result;
}
// Share the immutable LEF and drive tables across sizing trials on this technology.
struct Floorplan_library {
  const physical::Technology& tech;
  Inventory cells;
  Special_pins special;
  const std::vector<liberty::Output_drive>& drives;
};
static Floorplan_library read_floorplan_library(const Options& options, const physical::Floorplan& frame) {
  const auto& technology = options.technology();
  return {technology.lef, inventory(options, technology.lef, &frame), scan_special_pins(technology.cells, true), technology.cells.drives};
}
std::set<std::string> reset_timing_cuts(const Result& state) {
  std::set<std::string> cuts;
  absl::flat_hash_map<std::string_view, std::set<uint64_t>> internal;
  // Before PCRS chooses its domains, signal roles identify reset. After realization the domain roots
  // and the pipeline D/Q pins define the exceptions on this particular physical graph.
  const bool realized = state.pcrs_stats && !state.pcrs_stats->domains.empty();
  if (realized) {
    for (const auto& domain : state.pcrs_stats->domains) {
      cuts.insert(domain.flop_pins.begin(), domain.flop_pins.end());
      const auto root = std::string_view(domain.name).substr(0, domain.name.rfind('@'));
      const auto colon = root.rfind(':');
      if (colon != root.npos) {
        uint64_t id = 0;
        const auto [end, error] = std::from_chars(root.data() + colon + 1, root.data() + root.size(), id);
        if (error == std::errc{} && end == root.data() + root.size()) {
          internal[root.substr(0, colon)].insert(id);
          continue;
        }
      }
      cuts.emplace(root);
    }
    if (internal.empty()) {
      return cuts;
    }
  }
  const auto collect = [&](const Node& node) {
    const auto pins = internal.find(node.get_name());
    if (realized && pins == internal.end()) {
      return;
    }
    for (auto pin : node.out_sorted_pins()) {
      const auto role = realized ? 0 : gu::signal_roles_of(pin);
      if (((role & attrs::signal_reset) && !(role & attrs::signal_clock))
          || (pins != internal.end() && pins->second.contains(static_cast<uint64_t>(pin.get_port_id())))) {
        cuts.insert(physical_label(pin));
      }
    }
  };
  collect(state.graph->get_input_node());
  for (auto node : state.graph->body().nodes()) {
    collect(node);
  }
  return cuts;
}
std::map<std::string, double> gcell_resize_widths(const physical::Floorplan& fp, const Options& options, const gcell::Hints& grid) {
  std::map<std::string, double> widths;
  if (grid.empty() || fp.rows.empty()) {
    return widths;
  }
  const auto& tech = options.technology().lef;
  const auto& site = tech.sites.at(fp.rows.front().site);
  // Where the free sites from a place on end. A buffer may also grow in the margin of a macro, and any cell once the plan has opened them.
  const auto free_ends = [&](std::pair<int64_t, int64_t> halo) {
    std::map<std::pair<int64_t, int64_t>, int64_t> ends;
    for (const auto& r : unoccupied_rows(tech, fp, 0, halo.first, halo.second)) {
      for (const auto& [lo, hi] : r.free) {
        ends[{r.y, r.x + lo * r.step}] = r.x + hi * r.step;
      }
    }
    return ends;
  };
  constexpr std::pair<int64_t, int64_t> none{0, 0};
  const auto halo = grid.open_margins ? none : placement_cell_halo(options, site, fp.dbu);
  const auto buffer_halo = grid.open_margins ? none : placement_buffer_halo(options, site, fp.dbu);
  const auto cell_ends = free_ends(halo);
  const auto buffer_ends = buffer_halo == halo ? cell_ends : free_ends(buffer_halo);
  const auto row_h = std::llround(site.height * fp.dbu);
  for (const auto& c : fp.components) {
    const auto& at = c.place;
    const auto& master = tech.macros.at(c.macro);
    if (at.status != physical::Status::PLACED || physical::swaps_axes(at.orientation) || !master.klass.starts_with("CORE")
        || std::llround(master.height * fp.dbu) != row_h) {
      continue;
    }
    const auto end = at.x + std::llround(master.width * fp.dbu);
    const int tile = grid.gcell_of((at.x + end) / 2, at.y + row_h / 2);
    const auto left = grid.x0 + (tile % grid.cols) * grid.tile_w;
    const auto bottom = grid.y0 + (tile / grid.cols) * grid.tile_h;
    if (at.x < left || at.y < bottom || at.y + row_h > bottom + grid.tile_h) {
      continue;
    }
    const auto& ends = gcell::placed_late(c.name.view()) ? buffer_ends : cell_ends;
    const auto gap = ends.find({at.y, end});
    const int64_t right = gap == ends.end() ? end : gap->second;
    widths.emplace(c.name.str(), std::min<int64_t>(right, left + grid.tile_w) - at.x);
  }
  return widths;
}
// What a batch of sizes at the global route keeps to.
struct Route_batch {
  unsigned changes = 0;       // at most
  Site_room* room = nullptr;  // the free sites, when the cells have none of their own yet. On a legal frame the width limits tell them.
  const Multirow_exchange* exchange = nullptr;  // the cells of several rows, which have theirs in any case
  std::function<bool(const Result&, const Timing_feedback&)> routable;
};
// Without a clock period only the slacks tell how late a path may be. The longest one can have a later required time than the worst one, so it
// may grow by what the worst slack gains, as long as no other check loses.
static bool setup_pays_delay(const Timing_feedback& before, const Timing_feedback& after) {
  if (!before.wns || !after.wns || !before.tns || !after.tns || *before.wns >= 0 || after.ranking_only || after.pin_count() != before.pin_count()
      || after.time_unit_ps != before.time_unit_ps) {
    return false;
  }
  const double gain = *after.wns - *before.wns;
  return std::isfinite(gain) && std::isfinite(*after.tns - *before.tns) && *after.tns >= *before.tns && !before.lost_clock(after)
         && (!before.hold_wns || (after.hold_wns && *after.hold_wns >= *before.hold_wns) || before.trades_hold_for_gain(after))
         && after.delay - before.delay <= gain;
}
static Floorplan_resize resize_floorplan(Result& state, const Options& options, const Timing_feedback& before, const Evaluate& evaluate,
                                         const std::function<void(Result&)>& refresh, const Floorplan_library& library,
                                         const std::map<std::string, double>* width_limits = nullptr, const Route_batch* at_gr = nullptr) {
  if (options.mutation_policy().no_sizing) {
    return {.timing = before};
  }
  auto* room = at_gr ? at_gr->room : nullptr;
  const double path_ps = before.critical_path_ps();
  const auto& tech = library.tech;
  const auto& cells = library.cells;
  const auto protected_names = protected_buffers(*state.graph, cells, library.special, true, options.control_ports);
  auto candidates = edits(*state.graph, cells, before, protected_names, state, options, tech, &library.drives, false, at_gr != nullptr);
  // A drive proxy does not see the extra load on the preceding stage. In
  // local mode try the critical path first, then the remaining candidates
  // in electrical and slack order. Keep the tree and its sites virtual.
  auto* timer = at_gr && options.local_sizing && before.wns ? options.whatif : nullptr;
  if (timer) {
    std::set<std::string> path;
    for (const auto& label : before.path) {
      path.emplace(label.substr(0, label.rfind(':')));
    }
    std::stable_partition(candidates.begin(), candidates.end(), [&](const auto& edit) { return path.contains(edit.node); });
  }
  const Clock_chunk_homes homes(repair_plan(state, options));
  const auto saved = state.floorplan;
  struct Change {
    Node node;
    const Buffer* from;
    const Buffer* to;
    physical::Component* component;
    physical::Component was;
  };
  std::vector<Change> changes;
  std::set<std::string> selected;
  Node_index node_index;
  std::map<std::string, physical::Component*> components;
  for (auto n : state.graph->body().nodes()) {
    node_index.emplace(std::string(n.get_name()), n);
  }
  for (auto& c : state.floorplan.components) {
    components.emplace(c.name, &c);
  }
  const auto keep_first = [&](size_t count) {
    for (; changes.size() > count; changes.pop_back()) {
      auto& change = changes.back();
      if (room) {
        room->change(*change.component, change.was);
      }
      change_master(change.node, *change.to, *change.from);
      *change.component = std::move(change.was);
    }
  };
  const auto restore = [&] {
    keep_first(0);
    state.floorplan = saved;
    refresh(state);
  };
  unsigned trials = 0, crowded = 0;
  std::optional<size_t> base;
  double worst = 0, total = 0;
  if (timer) {
    base = timer->mark();
    timer->replan_trees(true);
    worst = timer->wns();
    total = timer->tns();
  }
  const auto end_trials = [&] {
    if (base) {
      timer->rollback(*base);
      timer->replan_trees(false);
      base.reset();
    }
  };
  try {
    for (const auto& edit : candidates) {
      if (timer && trials >= 4 * at_gr->changes) {
        break;
      }
      if ((edit.kind != "resize" && edit.kind != "gate_resize") || selected.contains(edit.node)) {
        continue;
      }
      auto node = node_index.at(edit.node);
      const auto* from = combinational(node, cells);
      const auto& to = cells.at(edit.master);
      // A bounded next-drive upsize; electrical/timing acceptance below decides
      // the batch. Macro, state, protected and interface-changing edits are absent.
      if (!from) {
        continue;
      }
      const auto pin = before.find_label(physical_label(output(node, *from)));
      if (pin == nullptr) {
        continue;
      }
      const auto& p = *pin;
      const double gain = edit.gain_ps;
      const bool recover = at_gr && tech.macros.at(to.name).width < tech.macros.at(from->name).width && p.slack && before.wns && p.load_ff
                           && *p.slack > std::max(0., *before.wns) && -gain < .5 * (*p.slack - std::max(0., *before.wns)) * before.time_unit_ps
                           && drive_stress(to, p, before.time_unit_ps) <= 1;
      if (!recover) {
        if (!p.load_ff || (!timer && (gain < -1e-6 || (std::abs(gain) <= 1e-6 && (at_gr || to.area <= from->area))))) {
          continue;
        }
        const bool timing
            = p.slack && (at_gr ? before.wns && (*p.slack - *before.wns) * before.time_unit_ps <= options.legroute_options.crit_window * path_ps : *p.slack < 0);
        const bool stressed = drive_stress(*from, p, before.time_unit_ps) > 1 || (from->max_fanout && sinks(output(node, *from)).size() > *from->max_fanout);
        if (!timing && !stressed) {
          continue;
        }
      }
      // Speed is worth something only while time is missing.
      const bool other_gain = recover || (edit.stress > 1 && gain > 0);
      if (timer && worst >= 0 && !other_gain) {
        continue;
      }
      const auto found = components.find(edit.node);
      if (found == components.end()) {
        continue;
      }
      auto* component = found->second;
      if (component->place.status == Ann_place::Status::FIXED || component->place.status == Ann_place::Status::LOCKED) {
        continue;
      }
      const auto& master = tech.macros.at(edit.master);
      if (at_gr && !at_gr->exchange->allows(size_t(component - state.floorplan.components.data()), edit.master)) {
        ++crowded;
        continue;
      }
      auto resized = with_master(*component, edit.master, tech, state.floorplan, !room);
      if (width_limits) {
        const auto limit = width_limits->find(edit.node);
        if (limit == width_limits->end() || resized.place.width > limit->second) {
          continue;
        }
      }
      if (std::abs(master.height * tech.dbu - component->place.height) > 1e-6 || !fits_repair_home(homes, node, component->place, resized.place)) {
        continue;
      }
      if (room && !room->fits(*component, resized)) {
        ++crowded;
        continue;
      }
      if (timer) {
        const auto mark = timer->mark();
        ++trials;
        try {
          timer->resize(edit.node, edit.master);
        } catch (const std::invalid_argument&) {
          timer->rollback(mark);
          continue;
        }
        const auto wns = timer->wns(), tns = timer->tns();
        // Test each drive on top of those already selected. A neutral
        // edit must save area or relieve an electrical violation.
        const bool helps = wns > worst || tns > total || other_gain;
        if (!(wns >= worst && tns >= total && helps)) {
          timer->rollback(mark);
          continue;
        }
        worst = wns;
        total = tns;
      }
      change_master(node, *from, to);
      changes.push_back({node, from, &to, component, *component});
      if (room) {
        room->change(*component, resized);
      }
      *component = std::move(resized);
      selected.insert(edit.node);
      if (at_gr && changes.size() >= at_gr->changes) {
        break;
      }
    }
    // Reprice the selected batch with fresh pin locations and all checks.
    end_trials();
    Floorplan_resize result;
    result.timing = before;
    result.proposed = static_cast<unsigned>(changes.size());
    result.trials = trials;
    result.crowded = crowded;
    if (at_gr && changes.empty()) {
      result.report = trials ? "no_local_gain" : crowded ? "crowded" : "no_candidate";
      return result;
    }
    // The trials saw no moved pin, no hold check and no track. As long as one of these refuses the batch its later half goes. What only
    // gains nothing gains no more with fewer changes.
    for (;; keep_first(changes.size() / 2)) {
      std::vector<std::string_view> failures;
      std::optional<Timing_feedback> after;
      if (!growth_admissible(*state.graph, options)) {
        failures.emplace_back("growth_limit");
      } else {
        refresh(state);
        after = evaluate(state);
        const bool longer = at_gr && before.wns && before.clock_period <= 0 && after->delay > before.delay, paid = longer && setup_pays_delay(before, *after);
        if (!at_gr || !options.local_sizing) {
          failures = retention_failures(before, *after);
          if (paid) {
            std::erase(failures, "max_delay");
          }
        } else if (longer && !paid) {
          failures.emplace_back("max_delay");
        }
        if (at_gr && failures.empty()) {
          failures = size_refusals(before, *after);
        }
        if (at_gr && failures.empty() && !at_gr->routable(state, *after)) {
          failures.emplace_back("global_route");
        }
      }
      if (at_gr) {
        if (result.batches++) {
          result.report += std::format(" | {} changes ", changes.size());
        }
        for (const auto reason : failures) {
          result.report += reason;
          result.report += ',';
        }
        if (failures.empty()) {
          result.report += "accepted";
        } else {
          result.report.pop_back();
          if (before.wns && after && after->wns) {
            result.report += std::format(" (WNS {:+.3f} ps)", (*after->wns - *before.wns) * before.time_unit_ps);
            if (std::ranges::contains(failures, "max_delay")) {
              result.report += std::format(" (delay {:+.3f} ps)", (after->delay - before.delay) * before.time_unit_ps);
            }
          }
        }
      }
      if (failures.empty() && !changes.empty()) {
        result.timing = std::move(*after);
        result.accepted = static_cast<unsigned>(changes.size());
        break;
      }
      if (!timer || changes.size() < 2 || std::ranges::equal(failures, std::array{std::string_view("no_improvement")})) {
        if (!changes.empty()) {
          restore();
        }
        return result;
      }
    }
    if (at_gr) {
      for (auto& change : changes) {
        const auto& was = tech.macros.at(change.from->name);
        const auto& now = tech.macros.at(change.to->name);
        result.larger_footprints += now.width > was.width;
        result.smaller_footprints += now.width < was.width;
        result.accepted_footprint_delta_um2 += (now.width - was.width) * now.height;
        change.node.attr(attrs::place).set(change.component->place);
      }
    }
    return result;
  } catch (...) {
    end_trials();
    if (!changes.empty()) {
      restore();
    }
    throw;
  }
}
Floorplan_resize resize_floorplan(Result& state, const Options& options, const Timing_feedback& before, const Evaluate& evaluate,
                                  const std::function<void(Result&)>& refresh, const std::map<std::string, double>* width_limits) {
  return resize_floorplan(state, options, before, evaluate, refresh, read_floorplan_library(options, state.floorplan), width_limits);
}
std::shared_ptr<gcell::Hints> resize_guides(const Result& placed, const Result& trial, const Options& options, const Timing_feedback& timing) {
  auto guide_options = options;
  auto& routing = guide_options.legroute_options;
  routing.buffer_drive = global_buffer_drive(options, *trial.graph, &trial.floorplan);
  routing.retained_guides = placed.buffer_plan;
  routing.keep_edge_capacity = true;
  routing.rescue_pops = options.legroute_rescue_pops;
  // A late clock funds the deferred trees on its clock-sited frame.
  routing.fund_deferred_tree = !options.clock_after_gr;
  Legroute_plan_report report;
  auto guides = std::make_shared<gcell::Hints>(global_route_hints(trial.floorplan, guide_options, &report, timing));
  if (report.unrouted || report.overflow_tracks || report.density_full_gcells || report.pin_full_gcells || report.hard_pin_full_gcells) {
    return {};
  }
  return guides;
}

// Rebuild color membership from the accepted graph. Cone remapping and
// resizing can both change the load of a color since the learning probe.
// Fixed chunk boundaries allow exchanges only inside a home.
static std::string allocate_route_space(const Result& placed, const Options& options, Spread_map& map) {
  const auto& plan = *placed.buffer_plan;
  const auto& fp = placed.floorplan;
  const auto& chunks = repair_plan(placed, options);
  std::vector<Density_color> colors;
  std::map<std::string, int, std::less<>> index;
  std::vector<bool> authored;
  const auto add = [&](std::string id, std::string home, double density, bool protect) {
    const int i = int(colors.size());
    index.emplace(id, i);
    colors.push_back({std::move(id), std::move(home), 0, 0., density});
    authored.push_back(protect);
    return i;
  };
  if (chunks) {
    rapidjson::Document doc;
    doc.Parse(chunks->c_str());
    if (!doc.IsObject() || !doc.HasMember("chunks")) {
      return "[]";
    }
    for (const auto& row : doc["chunks"].GetArray()) {
      for (const auto& member : row["members"].GetArray()) {
        if (member["macro"].GetBool() || !member.HasMember("density")) {
          continue;
        }
        const std::string_view source = member.HasMember("density_source") ? member["density_source"].GetString() : "design";
        add(member["id"].GetString(), row["id"].GetString(), member["density"].GetDouble(), source != "design" && source != "learned");
      }
    }
  }
  absl::flat_hash_map<std::string_view, int> owners;
  absl::flat_hash_map<uint64_t, int> groups;
  owners.reserve(fp.components.size());
  for (const auto node : placed.graph->body().nodes()) {
    const auto group = gu::Color_group::id_of(node);
    const auto block = gu::Placement_block::id_of(node);
    if ((!group && !block) || generated_tie(node.get_name())) {
      continue;
    }
    auto [it, fresh] = groups.try_emplace(group ? 2ULL * group : 2ULL * block + 1, -1);
    if (fresh) {
      const std::string raw(group ? gu::Color_group::text(node) : gu::Placement_block::text(node));
      auto found = index.find(raw);
      if (found == index.end() && chunks) {
        found = index.find(gu::logical_hier_name(raw, true));
      }
      if (found != index.end()) {
        it->second = found->second;
      } else if (!chunks && !raw.empty() && options.utilization > 0 && options.utilization <= 1) {
        it->second = add(raw, "core", options.utilization, false);
      }
    }
    if (it->second >= 0) {
      owners.emplace(node.get_name(), it->second);
    }
  }
  struct Cell {
    int color, tile;
    double sites;
  };
  struct Exposure {
    size_t cells = 0, on_detours = 0, bypassed = 0;
    double tracks = 0, pins = 0, sites = 0;
  };
  std::vector<Exposure> exposure(colors.size());
  std::vector<Cell> cells;
  cells.reserve(owners.size());
  for (const auto& cell : fp.components) {
    const auto it = owners.find(cell.name.view());
    const auto& p = cell.place;
    if (it == owners.end() || p.status != physical::Status::PLACED || p.width <= 0 || p.height <= 0) {
      continue;
    }
    const int tile = plan.gcell_of(p.x + p.width / 2, p.y + p.height / 2);
    const double capacity = plan.site_capacity[tile];
    if (capacity <= 0) {
      continue;
    }
    auto& color = colors[it->second];
    const auto& use = map.tiles[tile];
    const double sites = double(p.width) * p.height / (double(plan.site_pitch) * plan.row_height);
    ++color.cells;
    color.area += sites;
    color.pressure += use.pressure();
    auto& sample = exposure[it->second];
    ++sample.cells;
    sample.on_detours += use.detours > 0;
    sample.bypassed += use.bypassed > 0;
    sample.tracks += use.tracks;
    sample.pins += use.pins;
    sample.sites += use.sites;
    cells.push_back({it->second, tile, sites});
  }
  if (cells.empty()) {
    return "[]";
  }
  std::map<std::vector<int>, unsigned> shared;
  std::vector<int> ends;
  for (const auto& net : fp.nets) {
    if (net.use == "POWER" || net.use == "GROUND" || net.use == "CLOCK") {
      continue;
    }
    ends.clear();
    for (const auto& pin : net.connections) {
      if (const auto it = owners.find(pin.instance.view()); it != owners.end()) {
        ends.push_back(it->second);
      }
    }
    std::ranges::sort(ends);
    ends.erase(std::unique(ends.begin(), ends.end()), ends.end());
    if (ends.size() >= 2) {
      ++shared[ends];
    }
  }
  for (size_t i = 0; i < colors.size(); ++i) {
    auto& c = colors[i];
    if (c.cells) {
      c.pressure /= c.cells;
      if (authored[i]) {
        c.cells = 0;  // explicit reservations do not participate in transfers
      }
    }
  }
  const auto changes = density_proposal(colors, density_groups(colors, shared), false, options.legroute_options.headroom);
  std::vector<double> delta(colors.size());
  rapidjson::StringBuffer data;
  rapidjson::Writer<rapidjson::StringBuffer> out(data);
  out.StartArray();
  for (size_t i = 0; i < colors.size(); ++i) {
    const auto& c = colors[i];
    if (c.area <= 0 || c.density <= 0) {
      continue;
    }
    if (const auto it = changes.find(c.id); it != changes.end()) {
      delta[i] = c.density / it->second - 1;
    }
    out.StartObject();
    out.Key("id");
    out.String(c.id.c_str());
    out.Key("chunk");
    out.String(c.home.c_str());
    out.Key("sites");
    out.Double(c.area);
    const auto& sample = exposure[i];
    out.Key("cells");
    out.Uint64(sample.cells);
    out.Key("cells_on_detours");
    out.Uint64(sample.on_detours);
    out.Key("cells_on_bypassed_tracks");
    out.Uint64(sample.bypassed);
    out.Key("track_use");
    out.Double(sample.tracks / sample.cells);
    out.Key("pin_use");
    out.Double(sample.pins / sample.cells);
    out.Key("site_use");
    out.Double(sample.sites / sample.cells);
    out.Key("pressure");
    out.Double(c.pressure);
    out.Key("density");
    out.Double(c.density);
    out.Key("target");
    out.Double(c.density / (1 + delta[i]));
    out.EndObject();
  }
  out.EndArray();
  for (const auto& cell : cells) {
    const auto density = colors[cell.color].density;
    if (density > 0) {
      map.tiles[cell.tile].color_sites += cell.sites / density * delta[cell.color];
    }
  }
  return {data.GetString(), data.GetSize()};
}

void Spread_result::record_trial_tracks(double original, double trial, double headroom) {
  trial_peak_tracks = std::max(trial_peak_tracks, trial);
  const double limit = 1 - headroom;
  if (trial > limit) {
    ++trial_busy_tiles;
    // Utilization comes from single-precision track counts.
    if (trial > original + 1e-6) {
      if (original <= limit) {
        ++new_busy_tiles;
      } else {
        ++worse_busy_tiles;
      }
    }
  }
}

std::string Spread_result::json() const {
  const auto describe = [](const Spread_routes& r) {
    return std::format(R"({{"crossing":{},"detoured":{},"wire_dbu":{},"extra_dbu":{}}})", r.crossing, r.detoured, r.wire_dbu, r.extra_dbu);
  };
  return std::format(R"({{"tight_tiles":{},"proposed":{},"kept":{},"shortfall_before":{},"shortfall_after":{},"reason":"{}",)"
                     R"("busy_tiles":{},"peak_tracks":{},"trial_busy_tiles":{},"trial_peak_tracks":{},)"
                     R"("new_busy_tiles":{},"worse_busy_tiles":{},"routes":{},"trial_routes":{},"colors":{}}})",
                     tight, proposed, kept, before, after ? std::format("{}", *after) : "null", reason, busy_tiles, peak_tracks, trial_busy_tiles,
                     trial_routes ? std::format("{}", trial_peak_tracks) : "null", new_busy_tiles, worse_busy_tiles, describe(routes),
                     trial_routes ? describe(*trial_routes) : "null", allocation);
}

Spread_result spread_before_clock(Result& placed, const Options& options, Timing_feedback& timing, const Evaluate& evaluate) {
  if (!placed.stable_global_route || !placed.buffer_plan || placed.cells_legal || !options.legroute_repair_passes || !options.legroute_repair_moves
      || options.legroute_options.headroom <= 0 || timing.ranking_only || !timing.has_pins()) {
    return {.reason = "unavailable"};
  }
  const auto memories = technology_of_memories(placed, options);
  const auto& tech = memories ? *memories : options.technology().lef;
  auto route = options.legroute_options;
  route.repair_moves = options.legroute_repair_moves;
  route.repair_reach = options.legroute_repair_reach;
  auto map = spread_map(*placed.buffer_plan, route.headroom);
  if (map.tiles.empty() || !placed.graph || !placed.parasitics) {
    return {.reason = "unavailable"};
  }
  Spread_result result;
  result.routes = map.routes;
  for (const auto& tile : map.tiles) {
    result.peak_tracks = std::max(result.peak_tracks, tile.tracks);
    result.busy_tiles += tile.tracks > 1 - route.headroom;
  }
  result.allocation = allocate_route_space(placed, options, map);
  keep_moves_home(placed, options, route);
  const auto proposal = legroute_spread(tech, placed.floorplan, timing, route, *placed.buffer_plan, map);
  result.tight = proposal.tight_tiles;
  result.proposed = proposal.moves.size();
  result.before = proposal.shortfall;
  if (proposal.moves.empty()) {
    result.reason = result.tight ? "no_local_move" : "room";
    return result;
  }
  // Retain the accepted graph, IO, macro and clock seeds. Reprice only
  // changed nets, then rebuild the route from its surviving guides once.
  result.reason = "no_local_move";
  result.kept = try_spread(placed, options, Clock_chunk_homes(repair_plan(placed, options)), proposal.moves, [&](Result& next) {
    auto score = evaluate(next);
    const double tolerance = .005 * timing.critical_path_ps();
    if (!score.has_pins() || timing.lost_clock(score) || !std::isfinite(score.delay)
        || (timing.wns && (!score.wns || !std::isfinite(*score.wns) || (*timing.wns - *score.wns) * timing.time_unit_ps > tolerance))
        || (timing.tns && (!score.tns || !std::isfinite(*score.tns) || *score.tns < *timing.tns - .01 * std::abs(*timing.tns)))
        || (score.delay - timing.delay) * timing.time_unit_ps > tolerance) {
      result.reason = "timing";
      return false;
    }
    auto plan = resize_guides(placed, next, options, score);
    if (!plan || plan->placement_load.empty()) {
      result.reason = "route_capacity";
      return false;
    }
    route.repair_moves = 0;
    auto trial = spread_map(*plan, route.headroom);
    if (trial.tiles.size() != map.tiles.size() || plan->cols != placed.buffer_plan->cols || plan->rows != placed.buffer_plan->rows) {
      result.reason = "grid_changed";
      return false;
    }
    result.trial_routes = trial.routes;
    for (size_t i = 0; i < map.tiles.size(); ++i) {
      result.record_trial_tracks(map.tiles[i].tracks, trial.tiles[i].tracks, route.headroom);
      trial.tiles[i].color_sites = map.tiles[i].color_sites;
    }
    const auto measured = legroute_spread(tech, next.floorplan, score, route, *plan, trial);
    result.after = measured.shortfall;
    if (trial.routes.detoured > map.routes.detoured) {
      result.reason = "more_detours";
      return false;
    }
    if (trial.routes.extra_dbu > map.routes.extra_dbu) {
      result.reason = "longer_detours";
      return false;
    }
    // A reduction in total detours cannot pay for a newly congested
    // neighborhood elsewhere. Compare the same windows on the same grid.
    if (result.new_busy_tiles || result.worse_busy_tiles) {
      result.reason = "track_pressure";
      return false;
    }
    const bool fewer = trial.routes.detoured < map.routes.detoured || trial.routes.extra_dbu < map.routes.extra_dbu;
    // Sites reserved for a color are a prediction. If no detour gets
    // better, do not spend real wire to improve the predicted margin.
    if (!fewer && trial.routes.wire_dbu > map.routes.wire_dbu) {
      result.reason = "longer_wire";
      return false;
    }
    if (!fewer && (measured.shortfall >= proposal.shortfall || measured.tight_tiles > proposal.tight_tiles)) {
      result.reason = "no_improvement";
      return false;
    }
    next.buffer_plan = std::move(plan);
    timing = std::move(score);
    result.reason = "accepted";
    return true;
  });
  return result;
}

Floorplan_resize resize_at_global_route(Result& placed, const Options& options, const Timing_feedback& before, const Evaluate& evaluate) {
  if (!placed.buffer_plan || !placed.stable_global_route || before.ranking_only || !before.has_pins()) {
    return {.timing = before};
  }
  // On its own sites a cell can use the free ones beside it. Before that the density check of the global route has to leave them. Without local
  // sizing nothing tells which of the wider cells help, so only free sites on the row count then.
  std::map<std::string, double> widths;
  const auto with_memories = technology_of_memories(placed, options);
  const auto& tech = with_memories ? *with_memories : options.technology().lef;
  auto room = placed.cells_legal || !options.local_sizing ? std::optional<Site_room>{} : frame_site_room(placed.floorplan, options, tech);
  const auto exchange = late_multirow_exchange(tech, placed.floorplan, options);
  if (!room) {
    widths = gcell_resize_widths(placed.floorplan, options, *placed.buffer_plan);
  }
  auto trial = placed;
  trial.fp_library = std::make_shared<hhds::GraphLibrary>();
  trial.graph = copy_with_callees(*trial.fp_library, *placed.graph);
  if (!trial.graph) {
    throw std::runtime_error("could not clone the global-route sizing frame");
  }
  const auto refresh = [&](Result& state) {
    state.parasitics = placed.parasitics;
    state.pin_locations = placed.pin_locations;
    refresh_changed_parasitics(state, placed.floorplan, options);
  };
  std::shared_ptr<gcell::Hints> guides;
  const auto routable = [&](const Result& state, const Timing_feedback& timing) {
    guides = resize_guides(placed, state, options, timing);
    return guides != nullptr;
  };
  const auto library = read_floorplan_library(options, placed.floorplan);
  Route_batch batch{.changes = 32, .room = room ? &*room : nullptr, .exchange = &exchange, .routable = routable};
  const auto* limits = room ? nullptr : &widths;
  auto sized = resize_floorplan(trial, options, before, evaluate, refresh, library, limits, &batch);
  if (!sized.accepted && !sized.trials && sized.proposed > 4) {  // no timer screened the changes: the few best ones alone
    const auto first = std::move(sized);
    batch.changes = 4;
    sized = resize_floorplan(trial, options, before, evaluate, refresh, library, limits, &batch);
    sized.report = std::format("{} changes {} | retry {} changes {}", first.proposed, first.report, sized.proposed, sized.report);
    sized.batches += first.batches;
    sized.proposed += first.proposed;
  }
  if (sized.accepted) {
    trial.buffer_plan = std::move(guides);
    placed = std::move(trial);
  }
  return sized;
}
// Registers that differ in nothing but their strength.
static bool same_register(const liberty::Dff_cell& a, const liberty::Dff_cell& b) {
  const auto function = [](const liberty::Dff_cell& c) {
    return std::tie(c.d_pin, c.clk_pin, c.q_pin, c.q_inverted, c.reset0_pin, c.reset0_low, c.reset1_pin, c.reset1_low, c.both_value, c.latch, c.en_low,
                    c.power_on);
  };
  return function(a) == function(b);
}
Floorplan_resize size_worst_paths(Result& placed, const Options& options, const Timing_feedback& before, const Evaluate& evaluate, const Check_route& check) {
  Floorplan_resize result;
  result.timing = before;
  if (options.path_size_trials == 0u || !options.whatif || options.mutation_policy().no_sizing || !before.wns) {
    return result;
  }
  // A cell grows only where the density check of the global route leaves the sites for it. One of several rows needs its own.
  const auto with_memories = technology_of_memories(placed, options);
  const auto& tech = with_memories ? *with_memories : options.technology().lef;
  auto room = frame_site_room(placed.floorplan, options, tech);
  if (!room) {
    return result;
  }
  const auto exchange = late_multirow_exchange(tech, placed.floorplan, options);
  auto& timer = *options.whatif;
  const double period = timer.clock_period(), window = .05 * (period - timer.wns());
  if (period <= 0 || window <= 0) {
    return result;
  }
  // The paths near the worst one limit the clock next, also when this estimate still gives them slack.
  double goal = timer.wns() + window;
  const double least = 1e-4 * window, least_move = 1e-3 * window;
  const bool moving = options.path_size_moves && !placed.cells_legal;
  auto trial = placed;
  trial.fp_library = std::make_shared<hhds::GraphLibrary>();
  trial.graph = copy_with_callees(*trial.fp_library, *placed.graph);
  if (!trial.graph) {
    throw std::runtime_error("could not clone the frame to size its worst paths");
  }
  const auto library = read_floorplan_library(options, placed.floorplan);
  struct Instance {
    size_t component = 0;  // its position in the frame
    Node node;
    bool sizes = false;
  };
  std::unordered_map<Name, Instance> instances;
  for (size_t i = 0; i < trial.floorplan.components.size(); ++i) {
    if (const auto& c = trial.floorplan.components[i]; c.place.status == Ann_place::Status::PLACED) {
      instances[c.name].component = i;
    }
  }
  const auto component = [&](const Instance& cell) -> physical::Component& { return trial.floorplan.components[cell.component]; };
  const auto controls = protected_buffers(*trial.graph, library.cells, library.special, true, options.control_ports);
  std::unordered_set<Name> gates;  // that can move
  for (auto n : trial.graph->body().nodes()) {
    const auto at = instances.find(n.get_name());
    if (at == instances.end()) {
      continue;
    }
    at->second.node = n;
    if (physical::swaps_axes(component(at->second).place.orientation) || controls.contains(at->first.str())) {
      continue;
    }
    at->second.sizes = can_size(n, options);
    if (moving && !fixed(n) && combinational(n, library.cells)) {
      gates.insert(at->first);
    }
  }
  // The next stronger and the next weaker cell, by master. Drive resistance orders them: some strengths share one width.
  const routing::Row_pin_access access(tech, options.legroute_options.route_layers);
  std::map<std::string, std::vector<std::string>> ladders;
  const auto neighbors = [&](const std::string& master) -> const std::vector<std::string>& {
    const auto [at, fresh] = ladders.try_emplace(master);
    if (!fresh) {
      return at->second;
    }
    std::pair<double, std::string> own{0, master};
    std::vector<std::pair<double, std::string>> ladder;
    if (const auto gate = library.cells.find(master); gate != library.cells.end()) {
      own.first = gate->second.resistance_ohm;
      for (const auto* cell : strengths(gate->second, library.cells, options)) {
        ladder.emplace_back(cell->resistance_ohm, cell->name);
      }
    }
    for (const auto* family : {&options.technology().cells.dffs, &options.technology().cells.async_dffs}) {
      const auto from = std::ranges::find(*family, master, &liberty::Dff_cell::name);
      if (from == family->end()) {
        continue;
      }
      const auto& old = tech.macros.at(master);
      for (const auto& cell : *family) {
        const auto drive = std::ranges::find_if(library.drives, [&](const auto& d) { return d.name == cell.name && d.output == cell.q_pin; });
        const auto macro = tech.macros.find(cell.name);
        if (drive == library.drives.end() || drive->resistance_ohm <= 0 || macro == tech.macros.end() || !same_register(cell, *from)) {
          continue;
        }
        if (cell.name == master) {
          own.first = drive->resistance_ohm;
          continue;
        }
        std::vector<std::string_view> pins;
        for (const auto& [pin, port] : macro->second.pins) {
          if (port.use != "POWER" && port.use != "GROUND") {
            pins.emplace_back(pin);
          }
        }
        if (macro->second.klass == old.klass && macro->second.site == old.site && macro->second.height == old.height
            && std::ranges::equal(
                macro->second.pins, old.pins, {}, [](const auto& p) { return p.first; }, [](const auto& p) { return p.first; })
            && !matches_dont_use(cell.name, options) && access.allows(macro->second, pins)) {
          ladder.emplace_back(drive->resistance_ohm, cell.name);
        }
      }
    }
    if (own.first > 0) {
      std::ranges::sort(ladder);
      if (const auto stronger = std::ranges::lower_bound(ladder, own); stronger != ladder.begin()) {
        at->second.push_back(std::prev(stronger)->second);
      }
      if (const auto weaker = std::ranges::upper_bound(ladder, own); weaker != ladder.end()) {
        at->second.push_back(weaker->second);
      }
    }
    return at->second;
  };
  // Another master or another place for a cell, in the netlist, the frame and its gcells.
  const auto install = [&](Instance& cell, const physical::Component& now) {
    auto& c = component(cell);
    if (c.macro != now.macro) {
      try {
        if (const auto* from = combinational(cell.node, library.cells)) {
          change_master(cell.node, *from, library.cells.at(now.macro));
        } else {
          change_custom_declaration(cell.node, now.macro);
        }
      } catch (const std::invalid_argument&) {
        return false;  // the netlist declares this register with other pins
      } catch (const std::runtime_error&) {
        return false;  // an input of the gate is not one scalar net
      }
    }
    room->change(c, now);
    c = now;
    if (!cell.node.is_invalid()) {
      cell.node.attr(attrs::place).set(c.place);
    }
    return true;
  };
  const auto fits = [&](const Instance& cell, const physical::Component& now) {
    if (exchange.allows(cell.component, now.macro) && room->fits(component(cell), now)) {
      return true;
    }
    ++result.crowded;
    return false;
  };
  const auto resized = [&](const Instance& cell, const std::string& master) { return with_master(component(cell), master, tech, placed.floorplan, placed.cells_legal); };
  // The pins whose load or slew a change of this cell can spoil: those on its nets.
  const auto around = [](const Node& cell) {
    std::vector<std::string> pins;
    const auto net = [&](const Pin& driver) {
      if (!driver.is_const()) {
        pins.push_back(physical_label(driver));
        for (const auto& load : sinks(driver)) {
          pins.push_back(physical_label(load));
        }
      }
    };
    for (const auto& pin : cell.inp_sorted_pins()) {
      for (const auto& driver : pin.get_driver_pins()) {
        net(driver);
      }
    }
    for (const auto& driver : cell.out_sorted_pins()) {
      net(driver);
    }
    return pins;
  };
  // The worst slack first, then how far the endpoints below the goal are from it.
  using Score = std::pair<double, double>;
  const auto score = [&] { return Score{timer.wns(), timer.tns_below(goal)}; };
  const auto better = [&](const Score& now, const Score& was, double by) {
    return now.first > was.first + by || (now.first >= was.first - least && now.second > was.second + by);
  };
  const auto resize = [&](const Name& cell, const std::string& master) {
    ++result.trials;
    try {
      timer.resize(cell, master);
      return true;
    } catch (const std::invalid_argument&) {
      return false;  // the timer knows no such swap
    }
  };
  struct Change {
    Name cell;
    physical::Component from, to;
  };
  std::vector<Change> changes;
  const auto base = timer.mark();
  const auto first = score();
  auto best = first;
  std::set<std::string> done;  // endpoints whose path no change helps
  // A trial can cost a hundred times as much in one design as in another. So without a limit the search ends after a share of what it takes to
  // time the design as a whole, or when many trials in a row gain nothing.
  constexpr unsigned kIdleTrials = 150;
  constexpr uint64_t kWorkPerCell = 1000;  // pins and arcs
  uint64_t allowed_work = 0;
  unsigned last_gain = 0;
  const auto allow = [&] {
    last_gain = result.trials;
    allowed_work = timer.work() + kWorkPerCell * placed.floorplan.components.size();
  };
  allow();
  size_t path_end = 0;  // a path that was begun is tried to its end
  // The search leaves one trial for each change it finds, so that a given limit is exact.
  const auto ends = [&](size_t found) {
    return options.path_size_trials ? result.trials + found + 1 >= *options.path_size_trials
                                    : (result.trials >= last_gain + kIdleTrials && result.trials >= path_end) || timer.work() >= allowed_work;
  };
  std::optional<Path_mover> mover;
  if (moving) {
    mover.emplace(trial.floorplan, tech, options, library.drives, timer, *room, gates,
                  [&, homes = Clock_chunk_homes(repair_plan(placed, options))](const physical::Component& c, const Ann_place& to) {
                    return fits_repair_home(homes, instances.at(c.name).node, c.place, to);
                  });
  }
  const auto rewire = [&](const std::vector<uint32_t>& nets) {
    const timing::Whatif::Group group(timer);
    try {
      for (const auto n : nets) {
        timer.set_net(mover->wire(n));
      }
    } catch (const std::invalid_argument&) {
      return false;  // the timer does not know a pin of these nets
    }
    return true;
  };
  // These gates in their new places, all together. Whether they stay.
  const auto move = [&](std::span<const Path_mover::Shift> shifts) {
    if (ends(0)) {
      return false;
    }
    const auto nets = mover->nets(shifts);
    std::vector<std::string> pins;
    for (const auto n : nets) {
      for (const auto& pin : trial.floorplan.nets[n].connections) {
        pins.push_back(physical::connection_label(pin));
      }
    }
    const auto violations = timer.electrical(pins).first;
    ++result.trials;
    const auto mark = timer.mark();
    const auto kept = changes.size();
    for (const auto& [gate, to] : shifts) {
      auto& cell = instances.at(gate);
      const auto from = component(cell);
      auto now = from;
      now.place = to;
      if (fits(cell, now) && install(cell, now)) {
        changes.push_back({gate, from, now});
      }
    }
    if (changes.size() != kept && rewire(nets)) {
      if (const auto now = score(); better(now, best, least_move) && timer.electrical(pins).first <= violations) {
        best = {std::max(best.first, now.first), now.second};
        last_gain = result.trials;
        return true;
      }
    }
    timer.rollback(mark);
    for (; changes.size() > kept; changes.pop_back()) {
      install(instances.at(changes.back().cell), changes.back().from);
    }
    return false;
  };
  // Better places for the gates of a path, or for those of a part of it. Whether some of them moved.
  const auto move_path = [&](const std::vector<std::string>& path) {
    constexpr unsigned kParts = 6;
    path_end = result.trials + 2 + kParts;
    ++result.trials;  // the search for the places
    const auto shifts = mover->better_places(path, goal, goal + 4 * window, least_move);
    if (shifts.empty()) {
      return false;
    }
    if (move(shifts)) {
      return true;
    }
    // Some of these places are wrong. Look for the stretch of the path that is right.
    bool moved = false;
    std::vector<std::span<const Path_mover::Shift>> parts{shifts};
    unsigned tried = 0;
    for (size_t i = 0; i < parts.size(); ++i) {
      const auto all = parts[i];
      if (all.size() < 2) {
        continue;
      }
      for (const auto half : {all.first(all.size() / 2), all.subspan(all.size() / 2)}) {
        if (tried++ == kParts) {
          return moved;
        }
        if (move(half)) {
          moved = true;
        } else {
          parts.push_back(half);
        }
      }
    }
    return moved;
  };
  // A path takes a few trials to move its gates and many to size them. So all of them get their places first.
  bool sizing = !moving;
  for (bool gained = false;;) {
    std::string endpoint;
    if (!ends(0)) {
      for (const auto& [label, slack] : timer.failing_endpoints(goal)) {
        if (!done.contains(label)) {
          endpoint = label;
          break;
        }
      }
    }
    if (endpoint.empty()) {
      // A large gain can move every endpoint beyond the original window
      // while setup still fails. Follow the new limiting paths within the
      // same work allowance. Rebase the total slack on the new cutoff.
      if (sizing && gained && !ends(0) && best.first >= goal && best.first < 0) {
        goal = best.first + .05 * (period - best.first);
        best = score();
      }
      if (!gained || ends(0)) {
        if (sizing) {
          break;
        }
        sizing = true;
        // Moving gates can lift every path above the original cutoff. Size the paths now closest to limiting the clock.
        const double slack = timer.wns();
        goal = slack + .05 * (period - slack);
        best = score();
        allow();
      }
      gained = false;
      done.clear();  // the changes for the other paths can help these now
      continue;
    }
    std::vector<std::tuple<double, double, Name, std::string>> found;  // gain of the worst slack, of the total, cell, new master
    auto path = timer.setup_path(endpoint);
    const bool moved = moving && move_path(path);
    if (moved && sizing) {
      path = timer.setup_path(endpoint);
    }
    path_end = result.trials + path.size();  // two pins and at most two trials for each gate
    for (size_t i = 1; i < path.size() && sizing; ++i) {
      const auto name = Pin_label(path[i]).instance();
      const auto at = instances.find(name);
      if (at == instances.end() || !at->second.sizes || name != Pin_label(path[i - 1]).instance()) {
        continue;
      }
      for (const auto& master : neighbors(component(at->second).macro)) {
        if (ends(found.size()) || !fits(at->second, resized(at->second, master))) {
          continue;
        }
        const auto mark = timer.mark();
        if (resize(name, master)) {
          if (const auto now = score(); better(now, best, least)) {
            found.emplace_back(now.first > best.first + least ? now.first - best.first : 0, now.second - best.second, name, master);
          }
        }
        timer.rollback(mark);
      }
    }
    path_end = 0;
    std::ranges::sort(found, std::greater<>());
    // Each one again on top of those before it: two cells of one path share their gain.
    std::set<Name> changed;
    for (const auto& [slack, total, name, master] : found) {
      auto& cell = instances.at(name);
      const auto next = resized(cell, master);
      if (changed.contains(name) || !fits(cell, next)) {
        continue;
      }
      const auto pins = around(cell.node);
      const auto violations = timer.electrical(pins).first;
      const auto mark = timer.mark();
      const auto from = component(cell);
      const auto now = resize(name, master) ? score() : best;
      if (!better(now, best, least) || timer.electrical(pins).first > violations || !install(cell, next)) {
        timer.rollback(mark);
        continue;
      }
      best = {std::max(best.first, now.first), now.second};
      last_gain = result.trials;
      changed.insert(name);
      changes.push_back({name, from, next});
    }
    if (changed.empty() && !moved) {
      done.insert(endpoint);
    } else {
      gained = true;
    }
  }
  timer.rollback(base);
  mover.reset();
  goal = first.first + window;  // compare total slack against the same cutoff as the original frame
  result.proposed = static_cast<unsigned>(changes.size());
  // The late buffers may have used the whole growth allowance. Sizing adds no cell, so it gets its share of the area on top of theirs.
  double allowed_um2 = std::numeric_limits<double>::infinity();
  if (const auto* budget = options.growth_budget.get()) {
    allowed_um2 = budget->fraction * budget->sizing_share * (budget->baseline.area_um2 - budget->baseline.constant_um2);
  }
  const auto area = [&](const std::string& master) {
    const auto& macro = tech.macros.at(master);
    return macro.width * macro.height;
  };
  // The gain counts for all paths near the worst one, also when that one meets the clock.
  const auto refusals = [&](const Timing_feedback& after) {
    auto refused = size_refusals(before, after);
    std::erase(refused, "no_improvement");
    if (!better(score(), first, least)) {
      refused.emplace_back("no_improvement");
    }
    return refused;
  };
  std::vector<physical::Component> spread;  // where the check of the global route found the cells that it moved
  // The trials left the pins of a resized cell where they were. Time the whole with its real pins, electrical limits and hold, and give up
  // the later half as long as that or the global route refuses it.
  for (size_t keep = changes.size(); keep != 0; keep /= 2) {
    for (const auto& was : spread) {
      install(instances.at(was.name), was);
    }
    spread.clear();
    for (; changes.size() > keep; changes.pop_back()) {
      install(instances.at(changes.back().cell), changes.back().from);
    }
    double added_um2 = 0;
    std::set<Name> moved;
    for (const auto& change : changes) {
      added_um2 += area(change.to.macro) - area(change.from.macro);
      if (change.from.macro == change.to.macro) {
        moved.insert(change.cell);
      }
    }
    if (added_um2 > allowed_um2) {
      continue;
    }
    trial.parasitics = placed.parasitics;
    trial.pin_locations = placed.pin_locations;
    refresh_changed_parasitics(trial, placed.floorplan, options);
    ++result.batches;
    auto after = evaluate(trial);
    auto refused = refusals(after);
    if (refused.empty() && check && !moved.empty()) {
      const auto mine = trial.floorplan.components;
      const auto route = check(trial);
      if (route.moved) {
        for (size_t i = 0; i < mine.size(); ++i) {
          if (mine[i].place != trial.floorplan.components[i].place) {
            spread.push_back(mine[i]);
          }
        }
      }
      if (!route.passes) {
        refused.emplace_back("global_route");
      } else if (route.moved) {
        after = evaluate(trial);
        refused = refusals(after);
      }
    }
    if (!refused.empty()) {
      result.report = refused.front();
      continue;
    }
    result.report = "accepted";
    result.timing = std::move(after);
    result.accepted = static_cast<unsigned>(changes.size());
    result.moved = static_cast<unsigned>(moved.size());
    if (trial.buffer_plan && !moved.empty()) {
      // The detailed router looks for a late buffer in the gcell that the plan names for it.
      trial.buffer_plan = std::make_shared<gcell::Hints>(*trial.buffer_plan);
      for (auto& [driver, tree] : trial.buffer_plan->buffers) {
        for (size_t i = 0; i < tree.instances.size() && i < tree.topology.branches.size(); ++i) {
          if (const Name name(tree.instances[i]); moved.contains(name)) {
            const auto& at = component(instances.at(name)).place;
            tree.topology.branches[i].tile = trial.buffer_plan->gcell_of(at.x + at.width / 2, at.y + at.height / 2);
          }
        }
      }
    }
    for (const auto& change : changes) {
      const auto& from = tech.macros.at(change.from.macro);
      const auto& to = tech.macros.at(change.to.macro);
      result.larger_footprints += to.width > from.width;
      result.smaller_footprints += to.width < from.width;
      result.accepted_footprint_delta_um2 += (to.width - from.width) * to.height;
    }
    placed = std::move(trial);
    break;
  }
  if (result.batches && !result.accepted) {
    result.timing = evaluate(placed);  // the timer still stands on the refused frame, which ends here
  }
  return result;
}
Floorplan_resize repair_floorplan(Result& state, const Options& options, const Timing_feedback& before, const Evaluate& evaluate,
                                  const std::function<void(Result&)>& refresh) {
  const auto scanned = read_floorplan_library(options, state.floorplan);
  const auto& tech = scanned.tech;
  const auto& cells = scanned.cells;
  auto result = resize_floorplan(state, options, before, evaluate, refresh, scanned);
  std::set<std::string> tried;
  rapidjson::StringBuffer trace;
  rapidjson::Writer<rapidjson::StringBuffer> w(trace);
  w.StartObject();
  w.Key("model");
  w.String("fp_placement_rc_gate_buffer_steiner_repair");
  w.Key("trials");
  w.StartArray();
  const bool allow_buffers = options.buffer_repair_allowed();
  if (allow_buffers && result.timing.has_pins()) {
    w.StartObject();
    w.Key("kind");
    w.String("forest_sweep");
    bool keep = false;
    unsigned changed = 0;
    std::vector<std::pair<std::string, std::string>> failures;
    try {
      auto library = std::make_shared<hhds::GraphLibrary>();
      auto graph = copy_with_callees(*library, *state.graph);
      if (!graph) {
        throw std::runtime_error("cannot clone FP electrical sweep");
      }
      const auto protected_names = protected_buffers(*state.graph, cells, scanned.special, true, options.control_ports);
      auto candidates = edits(*state.graph, cells, result.timing, protected_names, state, options, tech, &scanned.drives);
      Apply_index index(*graph, state);
      std::set<std::string> visited;
      for (const auto& edit : candidates) {
        // Pin-level trees already cover every retained fork; a legacy rebuild of the same
        // buffer would reuse stale pre-sweep connectivity (see repair_buffers).
        if (edit.kind != "tree" || !visited.insert(edit.driver.empty() ? edit.node : edit.driver).second
            || (edit.driver.empty() && !index.nodes.contains(edit.node))) {
          continue;
        }
        try {
          apply(*graph, cells, edit, protected_names, state, result.timing, options, tech, &index);
          ++changed;
        } catch (const std::runtime_error& error) {
          failures.emplace_back(edit.node, error.what());
        }
      }
      if (changed) {
        Result trial = state;
        trial.fp_library = std::move(library);
        trial.graph = std::move(graph);
        trial.net_weights = std::move(index.weights);
        trial.fp_buffer_origins.insert(index.origins.begin(), index.origins.end());
        require_growth_budget(*trial.graph, options);
        refresh(trial);
        const auto next = evaluate(trial);
        keep = retain(result.timing, next);
        if (keep) {
          const auto previous_owner = state.fp_library;  // outlive the assignment that drops the old graph
          state = std::move(trial);
          result.timing = next;
          ++result.repair_accepted;  // one accepted STA proposal, same unit as repair_proposed
        }
      }
    } catch (const std::exception& error) {
      w.Key("reason");
      w.String(error.what());
    }
    w.Key("eligibility_failures");
    w.StartArray();
    for (const auto& [name, reason] : failures) {
      w.StartObject();
      w.Key("instance");
      w.String(name.c_str());
      w.Key("reason");
      w.String(reason.c_str());
      w.EndObject();
    }
    w.EndArray();
    if (changed) {
      ++result.repair_proposed;  // one STA proposal; the batch size is reported as "changed"
    }
    if (!keep) {
      refresh(state);
    }
    w.Key("changed");
    w.Uint(changed);
    w.Key("accepted");
    w.Bool(keep);
    w.EndObject();
  }
  // FP coordinates can overlap. Do not run ECO legalization or freeze macros:
  // trial only the wiring/masters, seeded Steiner buffers and fresh physical RC.
  unsigned individual = 0;  // the forest batch above is not charged against the individual trials
  unsigned individual_accepted = 0;
  while (allow_buffers && individual < 8 && individual_accepted < 4) {
    const auto protected_names = protected_buffers(*state.graph, cells, scanned.special, true, options.control_ports);
    const auto candidates = edits(*state.graph, cells, result.timing, protected_names, state, options, tech, &scanned.drives);
    bool progress = false;
    for (const auto& edit : candidates) {
      if (edit.kind == "resize" || edit.kind == "gate_resize") {
        continue;  // batch above
      }
      const auto key = std::format("{}:{}:{}:{}:{}", edit.kind, edit.node, edit.master, edit.fanout, edit.driver);
      if (!tried.insert(key).second) {
        continue;
      }
      ++result.repair_proposed;
      ++individual;
      w.StartObject();
      w.Key("kind");
      w.String(edit.kind.c_str());
      w.Key("node");
      w.String(edit.node.c_str());
      bool keep = false;
      try {
        auto library = std::make_shared<hhds::GraphLibrary>();
        auto graph = copy_with_callees(*library, *state.graph);
        if (!graph) {
          throw std::runtime_error("cannot clone FP repair trial");
        }
        Apply_index trial_index(*graph, state);
        const auto tree = apply(*graph, cells, edit, protected_names, state, result.timing, options, tech, &trial_index);
        if (tree) {
          w.Key("topology");
          w.String("flute_steiner");
          w.Key("buffers");
          w.Uint64(tree->buffers.size());
        }
        Result trial = state;
        trial.fp_library = std::move(library);
        trial.graph = std::move(graph);
        trial.net_weights = std::move(trial_index.weights);
        trial.fp_buffer_origins.insert(trial_index.origins.begin(), trial_index.origins.end());
        require_growth_budget(*trial.graph, options);
        refresh(trial);
        const auto next = evaluate(trial);
        keep = retain(result.timing, next);
        w.Key("delay");
        w.Double(next.delay);
        w.Key("area");
        w.Double(next.area);
        if (keep) {
          const auto previous_owner = state.fp_library;  // outlive the assignment that drops the old graph
          state = std::move(trial);
          result.timing = next;
          ++result.repair_accepted;
          ++individual_accepted;
          progress = true;
        }
      } catch (const std::exception& error) {
        w.Key("reason");
        w.String(error.what());
      }
      if (!keep) {
        refresh(state);  // discard graph, pins, RC and centroid remapping together
      }
      w.Key("accepted");
      w.Bool(keep);
      w.EndObject();
      if (progress || individual >= 8) {
        break;
      }
    }
    if (!progress) {
      break;
    }
  }
  w.EndArray();
  w.Key("accepted");
  w.Uint(result.repair_accepted);
  w.EndObject();
  result.report = trace.GetString();
  // The FP caller refreshes the checkpoint weights from result.timing.
  return result;
}

// The options of a zero-GP pass over an already placed graph (final legalization, region refinement):
// no floorplan/macro/GP work, seeded from the current placement.
static Options zero_gp_options(const Options& requested, const Result& initial) {
  auto options = final_cell_options(requested);
  options.accepted_chunk_plan = repair_plan(initial, requested);
  // No GP is run here. Its requested target may equal/exceed the terminal
  // legalizer's hard bin cap (e.g. ORFS PLACE_DENSITY=.8). Give this internal
  // terminal solve a target strictly inside that cap without relaxing the cap
  // or changing the caller's GP options.
  options.density = std::min(options.density, std::nextafter(options.terminal_legalize_options.max_density, 0.0));
  options.completed_stage = Placement_stage::final;
  options.cell_stage = true;
  options.fp_place = options.final_cells = options.timing_seed = options.retain_placement = options.fp_auto = false;
  options.macro_mode = "none";
  options.macro_snap = false;
  options.macro_align_weight = options.macro_cell_density_weight = options.macro_density_pull_weight = 0;
  options.fp_pin_adjust = options.macro_pin_adjust = false;
  options.after_stage = {};
  options.fp_resize = false;
  options.iterations = options.min_iterations = options.final_iterations = options.io_iterations = options.schedule_iterations = 0;
  options.post_density_factor = 0;
  options.vanished_memory = false;
  options.vanished_memory_local_floor = 0;
  options.vanished_memory_initial_scale = .6;
  options.vanished_memory_growth_iterations = 25;
  options.vanished_memory_start = 70;
  options.macro_transparency = {};
  options.gp_search.enabled = false;
  options.cell_jump = {};
  options.satlegalize = false;
  options.legalize_timing_corrections = 0;
  options.legalize_cells = false;
  options.previous.reset();
  options.changed_cells.clear();
  options.cache_dir.clear();
  options.net_weights = initial.net_weights;
  return options;
}

Repair_result finalize_placement(const Result& initial, const Options& requested, const Evaluate& evaluate, std::optional<Timing_feedback> prior_timing) {
  if (!initial.graph || !requested.full) {
    throw std::invalid_argument("final legalization requires a placed graph in full mode");
  }
  auto options = zero_gp_options(requested, initial);
  options.optimization_pending = false;
  options.fp_evaluate = evaluate;
  // The region refinements ran once, in the dedicated refine_regions step (or the first placement when nothing
  // else is pending); their result is the placement the optimizations continued from.
  options.boundarypins.enabled = options.boundarypins.align = false;
  options.output_dir = requested.output_dir + "/final";
  fs::create_directories(options.output_dir);
  auto frame = initial.floorplan;
  // Preserve IO locations while rebuilding RC and legalizing the repaired cells. The freeze is for this solve
  // only: the status restored afterwards is the user's. A pin is a user constraint only through an imported
  // floorplan; without one every pin is the placer's own, even when an earlier stage froze it (the macro-to-cell
  // handoff writes FIXED pins and the repair steps inherit them).
  const bool user_pins = !requested.floorplan.empty();
  for (auto& terminal : frame.terminals) {
    const bool supply = terminal.use == "POWER" || terminal.use == "GROUND";
    options.stage_pin_status[terminal.name] = user_pins || supply ? terminal.status : physical::Status::PLACED;
    terminal.status = physical::Status::FIXED;
  }
  options.floorplan = options.output_dir + "/input.def";
  physical::write_def(frame, options.floorplan);
  options.restart_seed = std::make_shared<physical::Floorplan>(std::move(frame));
  Repair_result result;
  auto library = std::make_unique<hhds::GraphLibrary>();
  result.placed = place(*initial.graph, *library, options);
  // Coordinate-only legalization retains the previous GP continuation state.
  result.placed.gp_density_weight = initial.gp_density_weight;
  result.libraries.push_back(std::move(library));
  if (!requested.route_handoff) {  // the router owns the sites: cells may overlap and sit off them until it has run
    check_placed_legality(result.placed, options);
  }
  const auto& before_rc = initial.parasitics;
  const auto& after_rc = result.placed.parasitics;
  const bool same_timing_state = before_rc && after_rc && before_rc->nets == after_rc->nets && before_rc->cells == after_rc->cells
                                 && before_rc->terminals == after_rc->terminals && before_rc->timing_cuts == after_rc->timing_cuts;
  result.same_wires = same_timing_state;
  const bool reuse_timing = prior_timing && !prior_timing->ranking_only && same_timing_state;
  result.timing = reuse_timing ? std::move(*prior_timing) : evaluate(result.placed);
  result.report = std::format("{{\"stage\":\"final_legalization\",\"gp_iterations\":0,\"reused_timing\":{}}}", reuse_timing);
  // Keep optimization diagnostics, replacing geometry/RC metrics with the final
  // result. Both the pre-final and final reports remain in their stage directory.
  rapidjson::Document prior, final;
  prior.Parse(initial.qor.c_str());
  final.Parse(result.placed.qor.c_str());
  if (prior.IsObject() && final.IsObject()) {
    // This pass performs no GP iterations and bypasses the placement cache.
    // Preserve optimization history and routing metadata while keeping the
    // final geometry/RC metrics from this legalization pass.
    for (const auto* key :
         {"incremental", "gp_converged", "gp_overflow", "gp_iterations", "gp_total_iterations", "gp_density_ready_iteration", "gp_continuation_iteration",
          "gp_objective_converged", "gp_timing_satisfied", "gp_stop_reason", "initial_hpwl_um", "virtual_filler_count", "virtual_filler_area_um2",
          "virtual_filler_size_x_um", "virtual_filler_size_y_um", "virtual_filler_count_limited", "route_model"}) {
      if (prior.HasMember(key)) {
        final.RemoveMember(key);
        final.AddMember(rapidjson::Value(key, final.GetAllocator()), rapidjson::Value(prior[key], final.GetAllocator()), final.GetAllocator());
      }
    }
    for (auto it = prior.MemberBegin(); it != prior.MemberEnd(); ++it) {
      if (!final.HasMember(it->name)) {
        final.AddMember(rapidjson::Value(it->name, final.GetAllocator()), rapidjson::Value(it->value, final.GetAllocator()), final.GetAllocator());
      }
    }
    final.AddMember("before_final_legalization", rapidjson::Value(prior, final.GetAllocator()), final.GetAllocator());
    rapidjson::Document completion;
    completion.Parse(result.report.c_str());
    final.RemoveMember("final_legalization");
    final.AddMember("final_legalization", rapidjson::Value(completion, final.GetAllocator()), final.GetAllocator());
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    final.Accept(writer);
    result.placed.qor = buffer.GetString();
  }
  physical::write_def(result.placed.floorplan, requested.output_dir + "/out.def");
  const auto grid_report = fs::path(options.output_dir) / "power_grid.json";
  const auto handoff_report = fs::path(requested.output_dir) / "power_grid.json";
  if (fs::is_regular_file(grid_report)) {
    fs::copy_file(grid_report, handoff_report, fs::copy_options::overwrite_existing);
  } else {
    fs::remove(handoff_report);
  }
  std::ofstream(requested.output_dir + "/qor.json") << result.placed.qor << '\n';
  return result;
}

Repair_result refine_regions(Result initial, const Options& requested, const Evaluate& evaluate) {
  if (!initial.graph || !requested.full) {
    throw std::invalid_argument("region refinement requires a placed graph in full mode");
  }
  auto options = zero_gp_options(requested, initial);
  options.optimization_pending = true;  // native legalization only; the terminal one stays in finalize_placement
  options.region_refine = true;
  // Zero GP iterations here: the boundary refinement settles the placed result with more DREAMPlace iterations and
  // must start from that placement's converged density weight (place() seeds it from options.density_weight_seed)
  if (initial.gp_density_weight) {
    options.density_weight_seed = initial.gp_density_weight;
  }
  options.fp_evaluate = evaluate;
  options.output_dir = requested.output_dir + "/regions";
  fs::create_directories(options.output_dir);
  const auto before = initial.floorplan.components;
  auto frame = initial.floorplan;
  for (auto& terminal : frame.terminals) {
    options.stage_pin_status[terminal.name] = terminal.status;
    terminal.status = physical::Status::FIXED;
  }
  options.floorplan = options.output_dir + "/input.def";
  physical::write_def(frame, options.floorplan);
  options.restart_seed = std::make_shared<physical::Floorplan>(std::move(frame));
  Repair_result result;
  auto library = std::make_unique<hhds::GraphLibrary>();
  result.placed = place(*initial.graph, *library, options);
  if (!result.placed.boundary_refined) {
    // a single region rectangle (bus order is on by default): nothing to refine, the placement stays as it was
    Repair_result unchanged;
    unchanged.placed = std::move(initial);
    unchanged.timing = evaluate(unchanged.placed);
    unchanged.report = R"({"stage":"region_refinement","moved_cells":0,"skipped":"single region"})";
    return unchanged;
  }
  // Coordinate-only legalization retains the previous GP continuation state.
  result.placed.gp_density_weight = initial.gp_density_weight;
  result.libraries.push_back(std::move(library));
  check_placed_legality(result.placed, options);
  std::map<std::string, std::pair<double, double>> old_position;
  for (const auto& c : before) {
    old_position[c.name] = {c.place.x, c.place.y};
  }
  unsigned moved = 0;
  for (const auto& c : result.placed.floorplan.components) {
    const auto it = old_position.find(c.name);
    moved += it == old_position.end() || it->second.first != c.place.x || it->second.second != c.place.y;
  }
  result.moved_cells = moved;
  result.timing = evaluate(result.placed);
  result.report = std::format("{{\"stage\":\"region_refinement\",\"moved_cells\":{}}}", moved);
  return result;
}

Repair_result sat_align_placed(Result initial, const Options& requested, const Evaluate& evaluate) {
  if (!initial.graph || !requested.full || !requested.satlegalize) {
    throw std::invalid_argument("SAT legalization requires a placed graph in full mode with satlegalize enabled");
  }
  auto options = zero_gp_options(requested, initial);
  options.satlegalize = true;
  options.optimization_pending = true;  // native legalization only; the terminal one stays in finalize_placement
  options.region_sat = true;
  options.boundarypins.enabled = options.boundarypins.align = false;  // ran earlier
  options.fp_evaluate = evaluate;
  options.output_dir = requested.output_dir + "/satlegalize_step";
  fs::create_directories(options.output_dir);
  auto frame = initial.floorplan;
  for (auto& terminal : frame.terminals) {
    options.stage_pin_status[terminal.name] = terminal.status;
    terminal.status = physical::Status::FIXED;
  }
  options.floorplan = options.output_dir + "/input.def";
  physical::write_def(frame, options.floorplan);
  options.restart_seed = std::make_shared<physical::Floorplan>(std::move(frame));
  Repair_result result;
  auto library = std::make_unique<hhds::GraphLibrary>();
  result.placed = place(*initial.graph, *library, options);
  // Coordinate-only legalization retains the previous GP continuation state.
  result.placed.gp_density_weight = initial.gp_density_weight;
  result.libraries.push_back(std::move(library));
  check_placed_legality(result.placed, options);
  result.timing = evaluate(result.placed);
  result.report = "{\"stage\":\"satlegalize\"}";
  return result;
}

Repair_result repair_buffers(Result initial, const Options& requested, const Evaluate& evaluate, Repair_scope scope,
                             std::optional<Timing_feedback> prior_timing, const Trial_admission& admit_trial) {
  std::optional<Options> resolved_options;
  if (requested.cell_halo) {
    resolved_options = final_cell_options(requested);
  }
  const auto& options = resolved_options ? *resolved_options : requested;
  if (options.cell_halo) {
    check_placed_legality(initial, options);
  }
  const auto prior_qor = initial.qor;
  const bool design = scope == Repair_scope::design || scope == Repair_scope::design_after_sizing || scope == Repair_scope::forest;
  const std::string report_key = scope == Repair_scope::recovery ? "buffer_recovery" : design ? "repair" : "resize";
  if (!options.full) {
    throw std::invalid_argument("buffer repair requires legal full placement");
  }
  if (scope == Repair_scope::design_after_sizing && (!prior_timing || prior_timing->ranking_only)) {
    throw std::invalid_argument("design repair after sizing requires the unchanged sizing result's timing");
  }
  Repair_result result;
  result.placed = std::move(initial);
  const auto& tech = options.technology().lef;
  const auto cells = inventory(options, tech, &result.placed.floorplan);
  auto score = prior_timing && !prior_timing->ranking_only ? std::move(*prior_timing) : evaluate(result.placed);
  // With pass.pcrs a reset is data behind its tree: repair splits the tree's long nets and resizes its cells like
  // any other, on real RC and slack (pcrs sizes for load, and knows neither the wire resistance nor the slack).
  // The next pcrs rebuild of a network strips whatever was added here. Without pcrs the reset stays protected.
  const bool protect_reset = !pcrs_active(options);
  auto protected_names
      = protected_buffers(*result.placed.graph, cells, scan_special_pins(options.technology().cells, protect_reset), protect_reset, options.control_ports);
  protect_outside_window(protected_names, result.placed, options);
  std::set<std::string> tried;
  rapidjson::StringBuffer trace;
  rapidjson::Writer<rapidjson::StringBuffer> w(trace);
  w.StartObject();
  w.Key("model");
  w.String(design ? "placement_rc_steiner_repair" : "placement_rc_gate_and_buffer_repair");
  w.Key("before_delay");
  w.Double(score.delay);
  w.Key("before_area");
  w.Double(score.area);
  w.Key("trials");
  w.StartArray();
  unsigned accepted = 0, attempt = 0;
  bool sizing_reused = false;
  const auto needs_repair
      = [&] { return scope == Repair_scope::recovery || !score.wns || *score.wns < 0 || score.violations > 0 || score.electrical_excess > 1e-6; };
  const auto trial_available = [&] { return options.trial_available() && (!admit_trial || admit_trial()); };
  const bool physical_recovery = score.has_pins() && scope != Repair_scope::sizing && scope != Repair_scope::forest;
  const unsigned sweep_budget = physical_recovery ? 12 : 24;
  const auto directory = options.output_dir + "/" + report_key;
  fs::create_directories(directory);
  // Real physical feedback enables a design-wide electrical sweep. One
  // proposal per driver is applied transactionally, then legalized and timed
  // once for the batch. Rejected batches are bisected; the STA budget bounds
  // evaluations, not which two instance names happen to appear first.
  const bool split_nets = scope == Repair_scope::forest && (options.repair_fanout_limit > 0 || options.repair_split_wire_um > 0);
  if ((needs_repair() || split_nets) && trial_available() && score.has_pins() && scope != Repair_scope::recovery) {
    // `electrical`: the design-rule pass (max transition, max capacitance, max fanout) that runs before timing repair,
    // as OpenROAD's repair_design does. Only drivers that break a limit are touched; sizing takes the smallest drive
    // that meets the limits and trees follow only where sizing could not; the electrical growth allowance is open
    // whatever the setup slack; a batch is kept when it lowers the electrical excess without adding violations or
    // costing more than 1% of the clock period of setup WNS.
    // split: the clustered splits of wide signal nets before the final global route (trees, electrical allowance).
    // One tree edit per signal net with more sinks than synth.place.repair_electrical.fanout_limit: its drive planner
    // keeps at most .fanout_limit.cluster sinks per buffer and per root (Steiner clusters), on the smallest usable buffer.
    const auto split_edits = [&](unsigned limit, unsigned cluster) {
      std::vector<Edit> out;
      const Buffer* smallest = nullptr;
      for (const auto& [name, cell] : cells) {
        if (identity(cell) && !matches_dont_use(name, options) && (!smallest || cell.area < smallest->area)) {
          smallest = &cell;
        }
      }
      if (!smallest || !result.placed.parasitics) {
        return out;
      }
      std::unordered_set<std::string> named;
      for (auto n : result.placed.graph->body().nodes()) {
        if (!n.get_name().empty() && !constant(n, options)) {
          named.emplace(n.get_name());
        }
      }
      for (const auto& net : result.placed.parasitics->nets) {
        const auto sinks = std::count_if(net.nodes.begin(), net.nodes.end(), [](const auto& p) { return !p.pin.empty(); }) - 1;
        const bool wide = limit > 0 && sinks > static_cast<int64_t>(limit);
        const bool long_tree = options.repair_split_wire_um > 0 && net.wire_length_um > options.repair_split_wire_um && sinks > static_cast<int64_t>(cluster);
        if (!wide && !long_tree) {
          continue;
        }
        const auto* pin = score.find_label(net.driver);
        bool clocked = pin != nullptr && pin->clock;
        for (const auto& node : net.nodes) {
          if (!clocked && !node.pin.empty()) {
            const auto* p = score.find_label(node.pin);
            clocked = p != nullptr && p->clock;
          }
        }
        const auto colon = net.driver.rfind(':');
        const auto owner = colon == std::string::npos ? "__port_" + net.driver : net.driver.substr(0, colon);
        if (clocked || protected_names.contains(owner) || protected_names.contains("@port:" + net.driver)
            || (colon != std::string::npos && !named.contains(owner))) {
          continue;
        }
        out.push_back({"tree", owner, smallest->name, cluster, 0, net.driver, "split", 1, 0});
      }
      return out;
    };
    // forced (with split): the fanout limit; the batch is kept whatever the setup or electrical estimate.
    const auto sweep = [&](bool trees, bool electrical = false, bool split = false, bool forced = false) {
      if (!trial_available()) {
        return;
      }
      const auto phase_limit = std::min(sweep_budget, attempt + (electrical ? 4 : 12));
      const auto candidates = split ? split_edits(options.repair_fanout_limit, options.repair_fanout_cluster)
                                    : edits(*result.placed.graph, cells, score, protected_names, result.placed, options, tech, nullptr, true);
      // The electrical allowance (Growth_budget::electrical_fraction) is open only while a tree sweep carries a net
      // that breaks an electrical limit AND setup is met: it is a cleanup after timing closure. Opened while setup
      // still fails, it let electrical trees spend the room the timing repair loop needed (minimax: +65 -> -216 ps);
      // a sweep of timing-only trees (fanout4/chain/long) always stays within place.growth.
      struct Electrical_scope {
        Growth_budget* budget;
        Electrical_scope(Growth_budget* b, bool on) : budget(on ? b : nullptr) {
          if (budget) {
            budget->electrical = true;
          }
        }
        ~Electrical_scope() {
          if (budget) {
            budget->electrical = false;
          }
        }
      } electrical_scope(
          options.growth_budget.get(),
          electrical
              || (trees && score.wns && *score.wns >= 0 && std::any_of(candidates.begin(), candidates.end(), [](const Edit& e) { return e.stress > 1; })));
      const auto breaks_limit = [](const Edit& e) { return e.stress > 1 || e.reason.find("max_fanout") != std::string::npos; };

      Node_index index;
      for (auto n : result.placed.graph->body().nodes()) {
        if (!n.get_name().empty()) {
          index.emplace(std::string(n.get_name()), n);
        }
      }
      std::vector<Edit> selected;
      std::set<std::string> selected_names;
      std::unordered_map<std::string, std::vector<size_t>> sizing_of;  // electrical sizing: a driver's ladder entries
      for (const auto& edit : candidates) {
        const bool tree = edit.kind == "tree" || edit.kind == "rebuild";
        if (tree != trees || (!tree && edit.kind != "resize" && edit.kind != "gate_resize")) {
          continue;
        }
        // Pin-level tree entries cover ports and every retained distribution
        // fork. A second legacy rebuild at a fork would delete that cut point
        // using the stale pre-sweep connectivity after its nets were repaired.
        if (trees && edit.kind != "tree") {
          continue;
        }
        const auto key = edit.driver.empty() ? edit.node : edit.driver;
        if (selected_names.contains(key) || (electrical && !split && !breaks_limit(edit))) {
          continue;
        }
        if (!trees && electrical) {
          // The smallest drive whose estimated load and slew meet the limits; else the strongest of the ladder.
          auto node = index.at(edit.node);
          const auto* from = combinational(node, cells);
          const auto pin = score.find_label(physical_label(output(node, *from)));
          if (pin == nullptr || !pin->load_ff) {
            continue;
          }
          const auto predicted = [&](const Buffer& to) {
            double stress = 0;
            if (to.max_capacitance_ff && *to.max_capacitance_ff > 0) {
              stress = std::max(stress, *pin->load_ff / *to.max_capacitance_ff);
            }
            if (to.max_transition_ps && *to.max_transition_ps > 0 && pin->slew && from->resistance_ohm > 0) {
              stress = std::max(stress, *pin->slew * score.time_unit_ps * to.resistance_ohm / from->resistance_ohm / *to.max_transition_ps);
            }
            return stress;
          };
          if (sizing_of.empty()) {
            for (size_t i = 0; i < candidates.size(); ++i) {
              if (candidates[i].kind == "resize" || candidates[i].kind == "gate_resize") {
                sizing_of[candidates[i].node].push_back(i);
              }
            }
          }
          const Buffer* best = nullptr;
          for (const auto i : sizing_of[edit.node]) {
            const auto& other = candidates[i];
            const auto& to = cells.at(other.master);
            if (std::abs(tech.macros.at(to.name).height - tech.macros.at(from->name).height) > 1e-6 || to.area < from->area) {
              continue;
            }
            const bool meets = predicted(to) <= 1, best_meets = best && predicted(*best) <= 1;
            if (!best || (meets && !best_meets) || (meets && best_meets && std::tie(to.area, to.name) < std::tie(best->area, best->name))
                || (!meets && !best_meets && predicted(to) < predicted(*best))) {
              best = &to;
            }
          }
          if (best == nullptr || best->name == from->name) {
            continue;
          }
          auto pick = edit;
          pick.master = best->name;
          selected.push_back(pick);
          selected_names.insert(key);
          continue;
        }
        if (!trees) {
          auto node = index.at(edit.node);
          const auto* from = combinational(node, cells);
          const auto& to = cells.at(edit.master);
          const auto pin = score.find_label(physical_label(output(node, *from)));
          if (pin == nullptr || !pin->load_ff) {
            continue;
          }
          const auto& feedback = *pin;
          const double slack_ps = feedback.slack.value_or(0) * score.time_unit_ps;
          const bool recover_area = slack_ps > 0 && drive_stress(*from, feedback, score.time_unit_ps) <= 1;
          if (recover_area) {
            if (to.area >= from->area || -edit.gain_ps > .5 * slack_ps || (to.max_capacitance_ff && *feedback.load_ff > *to.max_capacitance_ff)) {
              continue;
            }
          } else if (edit.gain_ps <= 1e-6) {
            continue;
          }
          if (std::abs(tech.macros.at(to.name).height - tech.macros.at(from->name).height) > 1e-6) {
            continue;
          }
        }
        selected.push_back(edit);
        selected_names.insert(key);
      }
      if (trees) {
        std::stable_sort(selected.begin(), selected.end(), [](const auto& a, const auto& b) {
          // Non-buffer drivers own entire forests. Process them before residual
          // buffer roots (e.g. behind primary ports), so nested branches vanish.
          return (a.kind == "tree") > (b.kind == "tree");
        });
      }
      if (options.growth_budget) {
        const auto priority = [&](const Edit& edit) {
          auto driver = edit.driver;
          if (driver.empty()) {
            const auto found = index.find(edit.node);
            const auto* cell = found == index.end() ? nullptr : combinational(found->second, cells);
            if (cell) {
              driver = physical_label(output(found->second, *cell));
            }
          }
          const auto pin = score.find_label(driver);
          const double slack = pin == nullptr ? std::numeric_limits<double>::infinity() : pin->slack.value_or(std::numeric_limits<double>::infinity());
          // The net's own stress counts its far sinks too (Edit::stress, sink_slew): a strong driver of a 512-load
          // net keeps its output within limits while the sinks see 10x max_transition.
          const double excess = std::max(score.electrical_pin_feedback && pin != nullptr ? std::max(0.0, pin->electrical_excess) : 0.0,
                                         edit.stress > 1 ? edit.stress - 1 : 0.0);
          // Setup-violating drivers first, worst slack first; then the rest by electrical excess. The growth
          // allowance is spent in this order, and a critical net can be inside its driver's cap and slew
          // ratings. Ranking only by excess can exhaust the allowance before reaching those critical nets.
          const bool violating = slack < 0;
          return std::tuple{!violating, violating ? slack : -excess, violating ? -excess : slack};
        };
        // apply() admits each complete edit before mutation, so an oversized forest
        // cannot discard other useful repairs in the same batch.
        std::stable_sort(selected.begin(), selected.end(), [&](const auto& a, const auto& b) { return priority(a) < priority(b); });
      }
      index.clear();
      std::vector<std::vector<size_t>> pending(1);
      pending.front().resize(selected.size());
      std::iota(pending.front().begin(), pending.front().end(), 0);
      const auto run = [&](const std::vector<size_t>& batch) {
        if (batch.empty() || attempt >= phase_limit || !trial_available() || !options.take_repair_trial()) {
          return;
        }
        w.StartObject();
        w.Key("action");
        w.String(trees ? "forest_sweep" : "sizing_sweep");
        w.Key("drivers");
        w.Uint64(batch.size());
        if (trees) {
          // Why these nets were chosen: the clauses of edits() that held, counted over the batch.
          std::map<std::string, size_t> reasons;
          for (const auto i : batch) {
            ++reasons[selected[i].reason];
          }
          w.Key("reasons");
          w.StartObject();
          for (const auto& [clause, count] : reasons) {
            w.Key(clause.c_str());
            w.Uint64(count);
          }
          w.EndObject();
        }
        std::vector<size_t> retry;
        size_t feedback_pruned = 0;
        bool kept = false;
        size_t changed = 0, buffers_added = 0, sequential_drivers = 0;
        size_t upsized = 0, downsized = 0, same_area = 0;
        const auto trial_start = std::chrono::steady_clock::now();
        std::vector<std::pair<std::string, std::string>> failures;
        std::map<std::string, size_t> applied_by_reason;
        try {
          hhds::GraphLibrary draft;
          auto graph = copy_with_callees(draft, *result.placed.graph);
          if (!graph) {
            throw std::runtime_error("cannot clone electrical sweep");
          }
          Apply_index draft_index(*graph, result.placed);
          std::vector<std::string> changed_names;
          for (const auto i : batch) {
            const auto& edit = selected[i];
            if (edit.driver.empty() && !draft_index.nodes.contains(edit.node)) {
              continue;  // covered by an upstream forest
            }
            try {
              const Buffer* from = trees ? nullptr : combinational(draft_index.nodes.at(edit.node), cells);
              const auto tree = apply(*graph, cells, edit, protected_names, result.placed, score, options, tech, &draft_index);
              if (tree) {
                buffers_added += tree->buffers.size();
              }
              if (from) {  // counted only once apply() succeeded
                const auto& to = cells.at(edit.master);
                upsized += to.area > from->area;
                downsized += to.area < from->area;
                same_area += to.area == from->area;
              }
              changed_names.push_back(edit.node);
              ++changed;
              ++applied_by_reason[edit.reason];
            } catch (const std::runtime_error& error) {
              // apply plans and validates the complete tree before changing it.
              // Eligibility failures are reported, not charged as STA trials.
              failures.emplace_back(edit.node, error.what());
            }
          }
          sequential_drivers = draft_index.sequential_drivers;
          if (changed) {
            ++attempt;
            auto trial_options = options;
            trial_options.accepted_chunk_plan = repair_plan(result.placed, options);
            trial_options.cache_dir.clear();
            trial_options.legalize_cells = true;
            trial_options.net_weights = std::move(draft_index.weights);
            trial_options.previous = std::make_shared<physical::Floorplan>(result.placed.floorplan);
            trial_options.changed_cells = std::move(changed_names);
            trial_options.output_dir = directory + "/sweep_" + std::to_string(attempt);
            trial_options.own_frame = options.own_frame || options.floorplan.empty();
            trial_options.floorplan = directory + "/floorplan.def";
            auto frame = result.placed.floorplan;
            std::erase_if(frame.components,
                          [](const auto& c) { return c.place.status != Ann_place::Status::FIXED && c.place.status != Ann_place::Status::LOCKED; });
            for (auto& port : frame.terminals) {
              port.status = Ann_place::Status::FIXED;
            }
            physical::write_def(frame, trial_options.floorplan);
            const auto placement_start = std::chrono::steady_clock::now();
            auto owner = std::make_unique<hhds::GraphLibrary>();
            require_growth_budget(*graph, trial_options);
            auto placed = place(*graph, *owner, trial_options);
            placed.gp_density_weight = result.placed.gp_density_weight;
            const auto timing_start = std::chrono::steady_clock::now();
            auto next = evaluate(placed);
            const auto timing_done = std::chrono::steady_clock::now();
            w.Key("prepare_s");
            w.Double(std::chrono::duration<double>(placement_start - trial_start).count());
            w.Key("placement_rc_s");
            w.Double(std::chrono::duration<double>(timing_start - placement_start).count());
            w.Key("timing_s");
            w.Double(std::chrono::duration<double>(timing_done - timing_start).count());
            w.Key("delay");
            w.Double(next.delay);
            w.Key("area");
            w.Double(next.area);
            if (next.wns) {
              w.Key("setup_wns");
              w.Double(*next.wns);
            }
            if (next.tns) {
              w.Key("setup_tns");
              w.Double(*next.tns);
            }
            if (next.hold_wns) {
              w.Key("hold_wns");  // so that a refusal for hold shows how much hold slack the trial cost
              w.Double(*next.hold_wns);
            }
            std::vector<std::string_view> refused;
            if (forced) {
              if (!std::isfinite(next.delay)) {
                refused.emplace_back("max_delay");
              }
            } else if (electrical) {
              const double period = score.clock_period > 0 ? score.clock_period : 0;
              if (!(next.electrical_excess + 1e-6 < score.electrical_excess)) {
                refused.emplace_back("electrical_excess");
              }
              if (next.violations > score.violations) {
                refused.emplace_back("electrical_violations");
              }
              if (score.wns && (!next.wns || *next.wns < *score.wns - .01 * period - 1e-6)) {
                refused.emplace_back("setup_wns");
              }
              if (!std::isfinite(next.delay)) {
                refused.emplace_back("max_delay");
              }
            } else {
              refused = retention_failures(score, next);
            }
            kept = refused.empty();
            w.Key("design_rules");
            w.Bool(electrical);
            if (forced) {
              w.Key("fanout_limit");
              w.Uint64(options.repair_fanout_limit);
              if (options.repair_split_wire_um > 0) {
                w.Key("split_wire_um");
                w.Double(options.repair_split_wire_um);
              }
            }
            w.Key("electrical_excess");
            w.Double(next.electrical_excess);
            w.Key("violations");
            w.Uint64(next.violations);
            w.Key("rejection_reasons");
            w.StartArray();
            for (const auto reason : refused) {
              w.String(reason.data(), reason.size());
            }
            w.EndArray();
            if (livehd::debug::env<"LHD_REPAIR_TRACE">() != nullptr) {  // debug: the trial's worst path, before and after
              w.Key("trace_path");
              w.StartArray();
              for (const auto& label : next.path) {
                const auto* a = next.find_label(label);
                const auto* b = score.find_label(label);
                w.StartArray();
                w.String(label.c_str());
                w.Double(a && a->arrival ? *a->arrival * next.time_unit_ps : -1);
                w.Double(a && a->slew ? *a->slew * next.time_unit_ps : -1);
                w.Double(b && b->arrival ? *b->arrival * score.time_unit_ps : -1);
                w.Double(b && b->slew ? *b->slew * score.time_unit_ps : -1);
                w.EndArray();
              }
              w.EndArray();
            }
            if (!kept && !trees) {
              const auto bad = regressed_nodes(score, next, *placed.parasitics);
              for (const auto i : batch) {
                if (!bad.contains(selected[i].node)) {
                  retry.push_back(i);
                }
              }
              feedback_pruned = batch.size() - retry.size();
            }
            if (kept) {
              result.placed = std::move(placed);
              // place owns a complete independent clone; old accepted libraries
              // no longer back any live result and must not grow with trials.
              result.libraries.clear();
              result.libraries.push_back(std::move(owner));
              score = std::move(next);
              refresh_repair_weights(result.placed, options, score);
              ++accepted;
            }
          }
        } catch (const std::exception& error) {
          w.Key("reason");
          w.String(error.what());
        }
        w.Key("eligibility_failures");
        w.StartArray();
        for (const auto& [name, reason] : failures) {
          w.StartObject();
          w.Key("instance");
          w.String(name.c_str());
          w.Key("reason");
          w.String(reason.c_str());
          w.EndObject();
        }
        w.EndArray();
        w.Key("changed");
        w.Uint64(changed);
        if (trees) {
          w.Key("applied_reasons");
          w.StartObject();
          for (const auto& [clause, count] : applied_by_reason) {
            w.Key(clause.c_str());
            w.Uint64(count);
          }
          w.EndObject();
        }
        w.Key("upsized");
        w.Uint64(upsized);
        w.Key("downsized");
        w.Uint64(downsized);
        w.Key("same_area_resized");
        w.Uint64(same_area);
        w.Key("buffers");
        w.Uint64(buffers_added);
        w.Key("sequential_driver_models");
        w.Uint64(sequential_drivers);
        w.Key("accepted");
        w.Bool(kept);
        w.Key("feedback_pruned");
        w.Uint64(feedback_pruned);
        w.Key("total_s");
        w.Double(std::chrono::duration<double>(std::chrono::steady_clock::now() - trial_start).count());
        w.EndObject();
        if (!kept && changed && batch.size() > 1 && attempt < phase_limit) {
          if (feedback_pruned && !retry.empty()) {
            pending.push_back(std::move(retry));
          } else {
            const auto middle = batch.begin() + batch.size() / 2;
            pending.emplace_back(batch.begin(), middle);
            pending.emplace_back(middle, batch.end());
          }
        }
      };
      // Breadth first: a pathological subset must not spend the whole timing
      // budget before a disjoint half of the design gets an evaluation.
      for (size_t cursor = 0; cursor < pending.size() && attempt < phase_limit && (split || needs_repair()) && trial_available(); ++cursor) {
        // Own the indices while run() appends retries to pending.
        const auto batch = std::move(pending[cursor]);
        run(batch);
      }
    };
    bool sizing_done = scope == Repair_scope::design_after_sizing;
    // Design rules first (synth.place.resize.design_rules, opt-in).
    if (options.resize_design_rules && (scope == Repair_scope::sizing || scope == Repair_scope::design || scope == Repair_scope::design_after_sizing)
        && (score.violations > 0 || score.electrical_excess > 1e-6)) {
      sweep(false, true);
      if (score.violations > 0 || score.electrical_excess > 1e-6) {
        sweep(true, true);
      }
    }
    // The electrical cleanup before the final global route (0.5): the fanout-limit splits of wide nets, design-rule
    // sizing (resize.pick ladder, smallest drive within the limits), then design-rule trees.
    if (scope == Repair_scope::forest) {
      const auto electrical_left = [&] { return score.violations > 0 || score.electrical_excess > 1e-6; };
      if (split_nets) {
        sweep(true, true, true, true);
      }
      if (options.repair_electrical_sizing && electrical_left()) {
        sweep(false, true);
      }
      if (options.repair_electrical_sizing && electrical_left()) {
        sweep(true, true);
      }
    }
    if (!design) {
      sweep(false);
      sizing_done = true;
    }
    if (scope != Repair_scope::sizing) {
      const auto before_forest = accepted;
      sweep(true);
      // Buffer insertion changes gate loads. Size remaining stressed gates
      // using fresh post-repair timing; healthy neighbors need no repair.
      // Transactional STA/RC checks still guard WNS, TNS, hold and electrical QoR.
      // Rejected forest trials leave the preceding sizing result unchanged.
      // Repeating that sweep would replay the same proposals and detailed STA.
      if (scope != Repair_scope::forest && (!sizing_done || accepted != before_forest)) {
        sweep(false);
      } else if (scope != Repair_scope::forest && sizing_done) {
        sizing_reused = true;
      }
    }
  }
  // Reserve half the shared 24-trial budget for final physical recovery.
  // Every accepted bypass refreshes candidates against the new legal geometry.
  unsigned recovery_attempts = 0, recovery_accepted = 0;
  size_t recovery_group = 16;  // candidates removed per trial; halved when a group is refused
  while (needs_repair() && trial_available() && (scope == Repair_scope::recovery || !score.wns || *score.wns < 0)
         && ((physical_recovery && attempt < 24 && recovery_attempts < 12 && recovery_accepted < 8)
             || (!score.has_pins() && scope != Repair_scope::recovery && attempt < 24 && accepted < 8))) {
    auto candidates = physical_recovery
                          ? final_buffer_candidates(result.placed, cells, protected_names, tech, scope == Repair_scope::recovery ? nullptr : &score)
                          : edits(*result.placed.graph, cells, score, protected_names, result.placed, options, tech);
    if (!physical_recovery) {
      std::erase_if(candidates, [&](const auto& edit) {
        const bool tree = edit.kind == "tree" || edit.kind == "rebuild";
        return scope == Repair_scope::sizing ? tree : design ? !tree : false;
      });
    }
    bool progress = false;
    // Physical recovery removes buffers one whole-design trial at a time: a clone, a legalization of every cell and a full
    // timing run to test one removal. The sweep above batches its edits and bisects a rejected batch; recovery does the
    // same, starting with a group of candidates, halving it when the group is refused, and so spends one trial where it
    // spent one per buffer.
    for (size_t first = 0; first < candidates.size();) {
      if (!trial_available()) {
        break;
      }
      const auto key_of = [](const Edit& edit) { return std::format("{}:{}:{}:{}:{}", edit.kind, edit.node, edit.master, edit.fanout, edit.driver); };
      std::vector<size_t> group;
      for (size_t next = first; next < candidates.size() && group.size() < (physical_recovery ? recovery_group : 1); ++next) {
        if (!tried.contains(key_of(candidates[next]))) {
          group.push_back(next);
        }
      }
      if (group.empty()) {
        break;
      }
      first = group.front() + 1;
      const auto& edit = candidates[group.front()];
      if (!options.take_repair_trial()) {
        break;
      }
      ++attempt;
      recovery_attempts += physical_recovery;
      w.StartObject();
      w.Key("action");
      w.String(edit.kind.c_str());
      w.Key("instance");
      w.String(edit.node.c_str());
      w.Key("master");
      w.String(edit.master.c_str());
      w.Key("group");
      w.Uint64(group.size());
      bool kept = false;
      try {
        hhds::GraphLibrary draft;
        auto graph = copy_with_callees(draft, *result.placed.graph);
        if (!graph) {
          throw std::runtime_error("cannot clone buffer trial");
        }
        Apply_index trial_index(*graph, result.placed);
        std::vector<std::string> changed_names;
        std::optional<Buffer_tree> tree;
        for (const auto member : group) {
          const auto& item = candidates[member];
          if (group.size() > 1 && !trial_index.nodes.contains(item.node)) {
            continue;  // removed together with an earlier member
          }
          try {
            auto applied = apply(*graph, cells, item, protected_names, result.placed, score, options, tech, &trial_index);
            if (applied && !tree) {
              tree = std::move(applied);
            }
            changed_names.push_back(item.node);
          } catch (const std::runtime_error&) {
            if (group.size() == 1) {
              throw;  // a single edit reports its own reason
            }
          }
        }
        if (changed_names.empty()) {
          throw std::runtime_error("no edit of the group could be applied");
        }
        if (tree) {
          w.Key("topology");
          w.String("flute_steiner");
          w.Key("buffers");
          w.Uint64(tree->buffers.size());
        }
        auto trial_options = options;
        trial_options.accepted_chunk_plan = repair_plan(result.placed, options);
        trial_options.cache_dir.clear();
        trial_options.legalize_cells = true;
        trial_options.net_weights = std::move(trial_index.weights);
        trial_options.previous = std::make_shared<physical::Floorplan>(result.placed.floorplan);
        trial_options.changed_cells = std::move(changed_names);
        trial_options.output_dir = directory + "/trial_" + std::to_string(attempt);
        trial_options.own_frame = options.own_frame || options.floorplan.empty();
        trial_options.floorplan = directory + "/floorplan.def";
        auto floorplan = result.placed.floorplan;
        std::erase_if(floorplan.components,
                      [](const auto& c) { return c.place.status != Ann_place::Status::FIXED && c.place.status != Ann_place::Status::LOCKED; });
        for (auto& terminal : floorplan.terminals) {
          terminal.status = Ann_place::Status::FIXED;
        }
        physical::write_def(floorplan, trial_options.floorplan);
        auto library = std::make_unique<hhds::GraphLibrary>();
        require_growth_budget(*graph, trial_options);
        auto placed = place(*graph, *library, trial_options);
        placed.gp_density_weight = result.placed.gp_density_weight;
        const auto next = evaluate(placed);
        w.Key("delay");
        w.Double(next.delay);
        w.Key("area");
        w.Double(next.area);
        kept = retain(score, next);
        if (kept) {
          result.placed = std::move(placed);
          result.libraries.clear();
          result.libraries.push_back(std::move(library));
          score = next;
          refresh_repair_weights(result.placed, options, score);
          ++accepted;
          recovery_accepted += physical_recovery;
          if (physical_recovery) {
            tried.clear();  // the aggregate-only fallback never retries a rejected edit
          }
          progress = true;
        }
      } catch (const std::exception& error) {
        w.Key("reason");
        w.String(error.what());
      }
      w.Key("accepted");
      w.Bool(kept);
      w.EndObject();
      if (!kept && group.size() > 1) {
        // Refused as a group: the same start again with half of it (nothing is marked tried yet).
        recovery_group = std::max<size_t>(1, group.size() / 2);
        first = group.front();
      } else if (!(kept && physical_recovery)) {
        tried.insert(key_of(edit));  // as before: every edit tried is remembered, except after a physical recovery's reset
      }
      if (progress || attempt >= 24 || (physical_recovery && recovery_attempts >= 12)) {
        break;
      }
    }
    if (!progress) {
      break;
    }
  }
  w.EndArray();
  w.Key("accepted");
  w.Uint(accepted);
  w.Key("attempts");
  w.Uint(attempt);
  w.Key("timing_budget_exhausted");
  w.Bool(!trial_available());
  w.Key("sizing_reused");
  w.Bool(sizing_reused);
  w.Key("recovery_attempts");
  w.Uint(recovery_attempts);
  w.Key("recovery_accepted");
  w.Uint(recovery_accepted);
  w.Key("after_delay");
  w.Double(score.delay);
  w.Key("after_area");
  w.Double(score.area);
  w.Key("setup_wns");
  if (score.wns) {
    w.Double(*score.wns);
  } else {
    w.Null();
  }
  w.Key("hold_wns");
  if (score.hold_wns) {
    w.Double(*score.hold_wns);
  } else {
    w.Null();
  }
  w.EndObject();
  result.report = trace.GetString();
  // Publish only the accepted state; trials never overwrite the original DEF.
  physical::write_def(result.placed.floorplan, options.output_dir + "/out.def");
  rapidjson::Document qor;
  qor.Parse(result.placed.qor.c_str());
  rapidjson::Document repair;
  repair.Parse(result.report.c_str());
  rapidjson::Document prior;
  prior.Parse(prior_qor.c_str());
  for (const auto* key : {"timing_driven", "resize", "repair", "satlegalize"}) {
    if (prior.HasMember(key) && !qor.HasMember(key) && key != report_key) {
      qor.AddMember(rapidjson::Value(key, qor.GetAllocator()), rapidjson::Value(prior[key], qor.GetAllocator()), qor.GetAllocator());
    }
  }
  // Legal repair candidates run zero GP steps; retain the optimization history.
  for (const auto* key : {"gp_converged", "gp_overflow", "gp_iterations", "gp_total_iterations", "gp_density_ready_iteration", "gp_continuation_iteration",
                          "gp_objective_converged", "gp_timing_satisfied", "gp_stop_reason", "initial_hpwl_um"}) {
    if (prior.HasMember(key)) {
      qor.RemoveMember(key);
      qor.AddMember(rapidjson::Value(key, qor.GetAllocator()), rapidjson::Value(prior[key], qor.GetAllocator()), qor.GetAllocator());
    }
  }
  if (accepted > 0 && qor.HasMember("satlegalize") && qor["satlegalize"].IsObject()) {
    auto& alignment = qor["satlegalize"];
    if (alignment.HasMember("retained")) {
      if (!alignment.HasMember("previous_retained")) {
        alignment.AddMember("previous_retained", rapidjson::Value(alignment["retained"], qor.GetAllocator()), qor.GetAllocator());
      }
      alignment["retained"].SetUint(0);
    }
    if (alignment.HasMember("relaxed_by")) {
      alignment["relaxed_by"].SetString("physical_repair", qor.GetAllocator());
    } else {
      alignment.AddMember("relaxed_by", "physical_repair", qor.GetAllocator());
    }
  }
  if (qor.HasMember(report_key.c_str())) {
    qor.RemoveMember(report_key.c_str());
  }
  qor.AddMember(rapidjson::Value(report_key.c_str(), qor.GetAllocator()), rapidjson::Value(repair, qor.GetAllocator()), qor.GetAllocator());
  rapidjson::StringBuffer out;
  rapidjson::Writer<rapidjson::StringBuffer> qw(out);
  qor.Accept(qw);
  result.placed.qor = out.GetString();
  std::ofstream(options.output_dir + "/qor.json") << result.placed.qor << '\n';
  std::ofstream(options.output_dir + "/" + report_key + ".json") << result.report << '\n';
  result.timing = std::move(score);
  return result;
}
}  // namespace livehd::placement
