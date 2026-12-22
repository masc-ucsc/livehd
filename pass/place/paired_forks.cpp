// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>

#include "attr_carry.hpp"
#include "graph_library_singleton.hpp"
#include "growth_budget.hpp"
#include "node_util.hpp"
#include "pass/tmap/paired_cells.hpp"
#include "placement_technology.hpp"
#include "repair.hpp"
#include "repair_internal.hpp"

namespace livehd::placement {
namespace {
namespace gu = graph_util;
using namespace detail;

// Keep the first reserved site. Power pin names stay valid, and each signal needs its own physical terminal.
bool fits(const physical::Macro& old, const physical::Macro& macro, const tmap::Paired_cell& pair, double extra_width = 0) {
  if (macro.virtual_proxy || macro.width <= 0 || macro.width > old.width + extra_width || macro.height != old.height || macro.site != old.site) {
    return false;
  }
  const auto signal = [&](const auto& name, std::string_view direction) {
    const auto pin = macro.pins.find(name);
    return pin != macro.pins.end() && !pin->second.shapes.empty() && pin->second.direction == direction && !pin->second.tristate;
  };
  for (const auto* source : {&old, &macro}) {
    const auto& other = source == &old ? macro : old;
    for (const auto& [pin, port] : source->pins) {
      if ((port.use == "POWER" || port.use == "GROUND") && (!other.pins.contains(pin) || other.pins.at(pin).use != port.use)) {
        return false;
      }
    }
  }
  return signal(pair.inputs.front(), "INPUT") && signal(pair.lanes[0].output, "OUTPUT") && signal(pair.lanes[1].output, "OUTPUT");
}

struct Branch {
  std::string name;
  Node node;
  const Buffer* cell;
  physical::Component* component;
  bool inverted;
};

struct Patch {
  std::string instance, input, old_output, output;
  bool remove;
};

bool try_fork(Result& trial, const Options& options, const tmap::Paired_cell& pair, Branch& a, Branch& b, bool swap, bool required,
              std::map<std::string, Patch>& changes) {
  const auto& tech = options.technology().lef;
  const auto& macro = tech.macros.at(pair.name);
  auto pose = a.component->place;
  const auto& other = b.component->place;
  // Floating global buffers will be assigned sites by routing. A premeasured pair may use
  // the combined footprint in its tile. Never widen a cell that already owns a legal site.
  const bool floating = !trial.cells_legal && trial.buffer_plan && !b.inverted && !is_multirow_core(tech, macro, trial.floorplan);
  const double extra = floating ? tech.macros.at(b.cell->name).width : 0;
  if (!fits(tech.macros.at(a.cell->name), macro, pair, extra) || (!required && a.cell->area + b.cell->area <= pair.area)
      || gu::node_color_of(a.node) != gu::node_color_of(b.node) || std::abs(pose.x - other.x) + std::abs(pose.y - other.y) > 2 * (pose.width + pose.height)) {
    return false;
  }
  const auto owner = [](const auto& node) {
    auto id = node.attr(attrs::synth_region_id);
    return id.has() ? id.get() : 0u;
  };
  if (owner(a.node) != owner(b.node)) {
    return false;
  }
  unsigned lane = pair.lanes[0].kind == tmap::Lane_kind::buffer ? 0 : 1;
  const auto fits_lane = [&](unsigned i) {
    return pair.lanes[i].fits(output(a.node, *a.cell).out_edges().size()) && pair.lanes[i ^ 1].fits(output(b.node, *b.cell).out_edges().size());
  };
  if (!b.inverted && (swap || !fits_lane(lane))) {
    lane ^= 1;
  }
  if (!fits_lane(lane)) {
    return false;
  }
  auto& lib = *trial.fp_library;
  auto io = lib.find_io(pair.name);
  if (!io) {
    io = lib.create_io(pair.name);
    io->add_input(pair.inputs.front(), 1);
    io->set_bits(pair.inputs.front(), 1);
    hhds::Port_id pid = 2;
    for (const auto& port : pair.lanes) {
      io->add_output(port.output, pid++);
      io->set_bits(port.output, 1);
    }
  } else if (io->get_graph() || io->get_input_pin_decls().size() != 1 || io->get_input_pin_decls().front().name != pair.inputs.front()
             || io->get_output_pin_decls().size() != 2 || io->get_output_pin_decls()[0].name != pair.lanes[0].output
             || io->get_output_pin_decls()[1].name != pair.lanes[1].output) {
    return false;
  }
  auto packed = gu::create_typed_node(*trial.graph, Ntype_op::Sub);
  packed.set_subnode(io);
  gu::carry_node_attrs(a.node, packed, {.names = false});
  const auto old_width = pose.width;
  pose.width = std::llround(macro.width * tech.dbu);
  if (extra) {
    pose.x += (old_width - pose.width) / 2;
  }
  a.component->place = pose;
  a.component->macro = pair.name;
  packed.attr(attrs::place).set(pose);
  packed.create_sink_pin(pair.inputs.front()).connect_driver(a.node.get_sink_pin(a.cell->inputs.front()).get_driver_pin());
  for (auto* old : {&a, &b}) {
    const auto& name = pair.lanes[lane].output;
    auto out = packed.create_driver_pin(name);
    const auto original = output(old->node, *old->cell);
    gu::carry_pin_attrs(original, out, {.names = false});
    gu::set_ubits(out, 1);
    for (auto sink : sinks(original)) {
      sink.del_sink(original);
      out.connect_sink(sink);
    }
    changes.emplace(old->name, Patch{a.name, pair.inputs.front(), old->cell->output, name, old == &b});
    if (auto weight = trial.net_weights.extract(physical::connection_label(old->name, old->cell->output)); !weight.empty()) {
      weight.key() = physical::connection_label(a.name, name);
      trial.net_weights.insert(std::move(weight));
    }
    old->node.del_node();
    lane ^= 1;
  }
  packed.set_name(a.name);
  return true;
}
}  // namespace

void add_fork_drives(const Options& options, Legroute_options::Buffer_drive& drive) {
  const auto& tech = options.technology();
  const auto model = tech.clock_library();
  if (!model) {
    return;
  }
  for (const auto& pair : tmap::paired_cells(tech.cells.contents, model.get())) {
    if (pair.inputs.size() != 1 || pair.lanes[0].kind != tmap::Lane_kind::buffer || pair.lanes[1].kind != tmap::Lane_kind::buffer
        || !tech.lef.macros.contains(pair.name) || matches_dont_use(pair.name, options)
        || !fits(tech.lef.macros.at(drive.master), tech.lef.macros.at(pair.name), pair, tech.lef.macros.at(drive.master).width)) {
      continue;
    }
    const auto& pins = model->cells.at(pair.name).pins;
    const auto input = pins.find(pair.inputs.front());
    if (input == pins.end()) {
      continue;
    }
    const auto& cap = input->second.capacitance_ff;
    const double load = std::max(cap[0].value_or(0), cap[1].value_or(0));
    if (load > 0) {
      drive.forks.push_back(
          {pair.name, pair.inputs.front(), pair.lanes[0].output, pair.lanes[1].output, load, pair.lanes[0].max_fanout, pair.lanes[1].max_fanout});
    }
  }
}

// A full tile or growth budget can rule out two buffers before the planner ever sees their shared
// replacement. Reconsider only data roots still over their cap on the accepted frame. The two names
// below are temporary wiring handles. Neither is a reservation for a single-output cell.
gcell::Buffer_assignments detail::deferred_forks(const Result& state, const Options& options) {
  gcell::Buffer_assignments plans;
  const auto& grid = *state.buffer_plan;
  const auto& frame = state.floorplan;
  const auto ceiling = std::max(2u, options.virtual_buffer_fanout);
  size_t minimum = ceiling;
  for (const auto& [region, cap] : options.region_fanout) {
    minimum = std::min<size_t>(minimum, cap);
  }
  const auto candidate = [&](const auto& net) { return net.connections.size() > minimum + 1 && net.connections.size() <= 3ull * ceiling; };
  if (grid.empty() || std::ranges::none_of(frame.nets, candidate)) {
    return plans;
  }
  const auto drive = global_buffer_drive(options, *state.graph, &frame);
  if (drive.forks.empty() || !drive.max_cells) {
    return plans;
  }
  const auto& tech = options.technology().lef;
  const auto roles = fanout_networks(frame, state, options);
  std::set<Pin_label> drivers;
  for (const auto& net : state.parasitics->nets) {
    drivers.emplace(net.driver);
  }
  std::set<Name> used;
  for (const auto& c : frame.components) {
    used.insert(c.name);
  }
  // Only one-reader repeaters may give up their reservation. Keep every fanout tree.
  // Try the original route first and use its measured electrical and timing scores as vetoes.
  const auto occupied = global_buffer_plan_size(grid.buffers, tech);
  if (occupied.cells > drive.max_cells || occupied.area_um2 > drive.area_budget + 1e-9) {
    return plans;
  }
  size_t slots = drive.max_cells - occupied.cells;
  double remaining = drive.area_budget - occupied.area_um2;
  std::vector<std::pair<double, std::string>> repeaters;
  for (const auto& [driver, tree] : grid.buffers) {
    if (tree.instances.size() == 1 && tree.sinks.size() == 1) {
      const auto& macro = tech.macros.at(tree.masters.empty() ? tree.master : tree.masters.front());
      repeaters.emplace_back(macro.width * macro.height, driver);
    }
  }
  std::ranges::sort(repeaters);
  std::set<std::string> displaced;
  for (size_t i = 0; i < frame.nets.size() && plans.size() < 16 && (slots || !repeaters.empty()); ++i) {
    const auto& net = frame.nets[i];
    if (roles.clock[i] || roles.reset[i] || !candidate(net)) {
      continue;
    }
    Pin_label driver;
    gcell::Buffer_assignment plan;
    bool valid = true;
    for (const auto& pin : net.connections) {
      const Pin_label label(pin.instance, pin.pin);
      if (!state.pin_locations.contains(label)) {
        valid = false;
        break;
      }
      if (drivers.contains(label)) {
        valid &= driver.empty();
        driver = label;
      } else {
        plan.sinks.push_back(label.str());
      }
    }
    const auto owner = driver.bare() ? "@port:" + driver.str() : driver.instance().str();
    if (!valid || driver.empty() || grid.buffers.contains(driver.str()) || (drive.control_drivers && drive.control_drivers->contains(owner))) {
      continue;
    }
    const size_t cap = drive.owner_limits && drive.owner_limits->contains(owner) ? std::min(ceiling, drive.owner_limits->at(owner)) : ceiling;
    const size_t n = plan.sinks.size();
    if (cap < 2 || n <= cap || n > 3 * cap - 1) {
      continue;
    }
    const auto origin = state.pin_locations.at(driver);
    const auto distance = [&](const auto& sink) {
      const auto xy = state.pin_locations.at(sink);
      return std::abs(xy.first - origin.first) + std::abs(xy.second - origin.second);
    };
    std::ranges::stable_sort(plan.sinks, {}, distance);
    for (const auto& fork : drive.forks) {
      const auto& macro = tech.macros.at(fork.master);
      const double area = macro.width * macro.height;
      if (area > remaining + (repeaters.empty() ? 0. : repeaters.back().first) + 1e-9) {
        continue;
      }
      const auto limit = [&](double value) { return value > 0 ? size_t(std::min(value, double(cap))) : cap; };
      const auto left = limit(fork.max_fanout0), right = limit(fork.max_fanout1);
      const size_t count = std::min(n, left + right);
      if (!left || !right || n - count >= cap) {
        continue;
      }
      // Keep the nearest direct loads, then split the distant readers along their longer axis.
      const size_t direct = n - count;
      const auto location = [&](const auto& name) { return state.pin_locations.at(name); };
      auto sinks = std::span(plan.sinks).subspan(direct);
      const auto span = [&](auto axis) {
        const auto [lo, hi] = std::ranges::minmax_element(sinks, {}, axis);
        return axis(*hi) - axis(*lo);
      };
      const auto x = [&](const auto& name) { return location(name).first; };
      const auto y = [&](const auto& name) { return location(name).second; };
      const bool horizontal = span(x) >= span(y);
      std::ranges::stable_sort(sinks, {}, [&](const auto& name) { return horizontal ? x(name) : y(name); });
      const size_t split = std::min(left, std::max(count / 2, count - std::min(count, right)));
      const auto [cx, cy] = location(sinks[count / 2]);
      const int tile = grid.gcell_of(cx, cy);
      plan.master = drive.master;
      plan.topology.root.resize(direct);
      std::iota(plan.topology.root.begin(), plan.topology.root.end(), 0);
      for (unsigned lane = 0; lane < 2; ++lane) {
        auto name = std::format("__gr_fork_{}_{}", i, lane);
        while (!used.emplace(name).second) {
          name += "_";
        }
        plan.instances.push_back(name);
        auto& branch = plan.topology.branches.emplace_back();
        branch.tile = tile;
        branch.loads.resize(lane ? count - split : split);
        std::iota(branch.loads.begin(), branch.loads.end(), int(direct + (lane ? split : 0)));
        plan.topology.root.push_back(-1 - int(lane));
      }
      plan.forks.push_back({0, 1, fork.master, fork.input, fork.output0, fork.output1});
      plans.emplace(driver.str(), std::move(plan));
      if (!slots || area > remaining + 1e-9) {
        remaining += repeaters.back().first;
        displaced.insert(repeaters.back().second);
        repeaters.pop_back();
      } else {
        --slots;
      }
      remaining -= area;
      break;
    }
  }
  if (!plans.empty()) {
    for (const auto& [driver, tree] : grid.buffers) {
      if (displaced.contains(driver)) {
        continue;
      }
      // On this trial only the new pairs are compulsory. The original realization,
      // including any optional pairs it accepted, is retained whole for rollback.
      plans.emplace(driver, tree).first->second.forks.clear();
    }
  }
  return plans;
}

// The ordinary realization is the rollback state. Only siblings of one parent are combined. A complementary
// fork must replace an existing inverter with all its readers, never invert a set of same-phase sinks.
unsigned pack_virtual_forks(Repair_result& result, const Options& options, const Evaluate& evaluate, const std::set<std::string>& branches,
                            const std::set<std::string>& protected_names, unsigned* merged_new, std::string* deferred_refusal) {
  const bool required = deferred_refusal != nullptr;
  if (required) {
    *deferred_refusal = "ineligible_fork";
  }
  if (branches.empty() || !result.timing || !result.placed.graph || !result.placed.parasitics) {
    return 0;
  }
  const auto& tech = options.technology();
  const auto model = tech.clock_library();
  auto pairs = tmap::paired_cells(tech.cells.contents, model.get());
  std::erase_if(pairs,
                [&](const auto& pair) { return pair.inputs.size() != 1 || !tech.lef.macros.contains(pair.name) || matches_dont_use(pair.name, options); });
  if (pairs.empty()) {
    return 0;
  }
  const auto cells = inventory(options, tech.lef, &result.placed.floorplan);
  // The plan stores the two branch names separately so its original guides are still usable on rollback.
  const bool planned = options.plan_global_buffers && result.placed.buffer_plan && !result.placed.buffer_plan->buffers.empty();
  std::map<std::string, std::pair<std::string, const gcell::Buffer_assignment::Fork*>> partners;
  std::set<std::string> reserved;
  if (planned) {
    for (const auto& [driver, tree] : result.placed.buffer_plan->buffers) {
      for (const auto& fork : tree.forks) {
        const auto& a = tree.instances.at(fork.first);
        const auto& b = tree.instances.at(fork.second);
        partners.emplace(a, std::pair{b, &fork});
        reserved.insert(a);
        reserved.insert(b);
      }
    }
  }
  bool swappable = false;
  const auto attempt = [&](bool swap) -> unsigned {
    auto trial = result.placed;
    trial.fp_library = std::make_shared<hhds::GraphLibrary>();
    trial.graph = copy_with_callees(*trial.fp_library, *result.placed.graph);
    if (!trial.graph) {
      return 0;
    }
    auto& frame = trial.floorplan;
    std::map<std::string, physical::Component*> components;
    for (auto& c : frame.components) {
      components.emplace(c.name.str(), &c);
    }
    std::map<uint64_t, std::vector<Branch>> forks;
    for (auto node : trial.graph->body().nodes()) {
      if (gu::type_op_of(node) != Ntype_op::Sub || keep_structure(node)) {
        continue;
      }
      const auto name = std::string(node.get_name());
      const auto* single = combinational(node, cells);
      if (!single || single->inputs.size() != 1 || protected_names.contains(name) || !components.contains(name)) {
        continue;
      }
      const bool inverted = liberty::cell_truth(*single) == 0x5555555555555555ULL;
      if (!inverted && (!branches.contains(name) || !identity(*single))) {
        continue;
      }
      const auto source = node.get_sink_pin(single->inputs.front()).get_driver_pin();
      const auto out = output(node, *single);
      unsigned cap = options.virtual_buffer_fanout;
      if (auto region = node.attr(attrs::synth_region_id); region.has()) {
        if (auto it = options.region_fanout.find(region.get()); it != options.region_fanout.end()) {
          cap = std::min(cap, it->second);
        }
      }
      if (source.is_invalid() || source.is_const() || out.is_invalid() || out.out_edges().empty() || out.out_edges().size() > cap || gu::signal_roles_of(source)
          || gu::signal_roles_of(out) || gu::preroute_net_excluded(out)) {
        continue;
      }
      forks[source.get_debug_pid()].push_back({name, node, single, components.at(name), inverted});
    }
    std::map<std::string, Patch> changes;
    unsigned count = 0, removed_branches = 0;
    for (auto& [id, group] : forks) {
      for (auto& a : group) {
        if (a.inverted || changes.contains(a.name)) {
          continue;
        }
        for (auto& b : group) {
          if (&a == &b || changes.contains(b.name)) {
            continue;
          }
          if (planned && (b.inverted ? reserved.contains(a.name) : !partners.contains(a.name) || partners.at(a.name).first != b.name)) {
            continue;
          }
          if (std::ranges::any_of(pairs, [&](const auto& pair) {
                const bool mixed = pair.lanes[0].kind != pair.lanes[1].kind;
                if (mixed != b.inverted) {
                  return false;
                }
                bool reverse = swap;
                if (planned && !mixed) {
                  const auto& fork = *partners.at(a.name).second;
                  if (fork.master != pair.name || fork.input != pair.inputs.front()) {
                    return false;
                  }
                  const bool flipped = fork.output0 == pair.lanes[1].output;
                  if (fork.output0 != pair.lanes[flipped].output || fork.output1 != pair.lanes[!flipped].output) {
                    return false;
                  }
                  reverse ^= flipped;
                }
                return try_fork(trial, options, pair, a, b, reverse, required, changes);
              })) {
            swappable |= !b.inverted;
            ++count;
            removed_branches += branches.contains(b.name);
            break;
          }
        }
      }
    }
    if (count == 0 || (required && count * 2 != branches.size())) {
      return 0;
    }
    const auto removed = [&](const auto& name) {
      const auto it = changes.find(name.str());
      return it != changes.end() && it->second.remove;
    };
    std::erase_if(frame.components, [&](const auto& c) { return removed(c.name); });
    for (auto& net : frame.special_nets) {
      std::erase_if(net.connections, [&](const auto& pin) { return removed(pin.instance); });
    }
    for (auto& net : frame.nets) {
      std::erase_if(net.connections, [&](const auto& pin) { return removed(pin.instance) && pin.pin != changes.at(pin.instance.str()).old_output; });
      for (auto& pin : net.connections) {
        if (const auto it = changes.find(pin.instance.str()); it != changes.end()) {
          const auto& patch = it->second;
          pin.instance = patch.instance;
          pin.pin = pin.pin == patch.old_output ? patch.output : patch.input;
        }
      }
    }
    if (required && !growth_admissible(*trial.graph, options)) {
      *deferred_refusal = "growth_budget";
      return 0;
    }
    refresh_changed_parasitics(trial, result.placed.floorplan, options);
    auto score = evaluate(trial);
    const auto& before = *result.timing;
    auto failures = timing_refusals(before, score);
    if (required) {
      std::erase(failures, "no_improvement");  // fixing a physical fanout violation is itself a gain
    }
    if (!failures.empty() || score.violations > before.violations || score.electrical_excess > before.electrical_excess
        || (before.hold_wns && (!score.hold_wns || *score.hold_wns < std::min(0.0, *before.hold_wns)))) {
      if (required) {
        *deferred_refusal = failures.empty() ? "electrical_or_hold" : failures.front();
      }
      return 0;
    }
    if (trial.buffer_plan) {
      // Neither the old driver names nor its pre-split tree describe the physical nets anymore.
      auto check = options;
      auto& route = check.legroute_options;
      route.keep_edge_capacity = true;
      route.retained_tile_width = trial.buffer_plan->tile_w;
      route.retained_guides.reset();
      route.buffer_drive = {};
      Legroute_plan_report report;
      auto hints = global_route_hints(trial.floorplan, check, &report, score);
      if (const auto failure = legroute_failure(report, false, "real"); failure.failed) {
        if (required) {
          *deferred_refusal = failure.reasons.front();
        }
        return 0;
      }
      trial.buffer_plan = std::make_shared<gcell::Hints>(std::move(hints));
    }
    result.placed = std::move(trial);
    result.timing = std::move(score);
    if (required) {
      deferred_refusal->clear();
    }
    if (merged_new) {
      *merged_new = removed_branches;
    }
    return count;
  };
  const auto accepted = attempt(false);
  // Unequal output drives can make the opposite assignment legal. Rebuild from the untouched
  // singles and bound the retry to one batch, regardless of the number of physical forks.
  return !accepted && swappable ? attempt(true) : accepted;
}
}  // namespace livehd::placement
