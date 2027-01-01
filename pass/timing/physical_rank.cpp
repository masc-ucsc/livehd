// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "physical_rank.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <set>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "core/binary_message.hpp"
#include "critical_targets.hpp"

namespace livehd::timing::fast {
namespace {
// The clock period a launch group's slack is measured against: the shortest period of the clocks that launch in
// the group; a group without a clock (ports with no input delay) takes the shortest period of the design.
// `.back()` is that design period (0 without clocks).
std::vector<float> group_periods(const Constraints& constraints, size_t groups) {
  std::vector<float> out(groups + 1, 0.f);
  float shortest = 0;
  for (const auto& clock : constraints.clocks) {
    if (!(clock.period_ps > 0) || !std::isfinite(clock.period_ps)) {
      continue;
    }
    shortest = shortest == 0 ? clock.period_ps : std::min(shortest, clock.period_ps);
    if (clock.group < groups) {
      auto& slot = out[clock.group];
      slot = slot == 0 ? clock.period_ps : std::min(slot, clock.period_ps);
    }
  }
  for (const auto& [pin, by_clock] : constraints.register_groups) {
    for (size_t i = 0; i < std::min(by_clock.size(), constraints.clocks.size()); ++i) {
      const auto group = by_clock[i];
      const auto period = constraints.clocks[i].period_ps;
      if (group < groups && period > 0 && std::isfinite(period)) {
        out[group] = out[group] == 0 ? period : std::min(out[group], period);
      }
    }
  }
  for (auto& slot : out) {
    slot = slot == 0 ? shortest : slot;
  }
  return out;
}
using Steady = std::chrono::steady_clock;
double since(Steady::time_point start) { return std::chrono::duration<double>(Steady::now() - start).count(); }
}  // namespace

// Only numeric state, resolved constraints, Liberty, and stable names cross
// exec. No graph handle, task executor, lock or library callback crosses it.
template <class A>
void field(A& a, Clock& v) {
  binary_message::fields(a, v.name, v.port, v.period_ps, v.uncertainty_ps, v.slew_ps, v.source_pins, v.group);
}
template <class A>
void field(A& a, Input_delay& v) {
  binary_message::fields(a, v.port, v.clock, v.delay_ps, v.slew_ps, v.group, v.late, v.early, v.early_delay_ps, v.early_set, v.drive_type, v.drive_pin);
}
template <class A>
void field(A& a, Output_delay& v) {
  binary_message::fields(a, v.port, v.clock, v.delay_ps, v.load_ff, v.check, v.clocked);
}
template <class A>
void field(A& a, Endpoint_relation& v) {
  binary_message::fields(a, v.pin, v.group, v.setup_ps);
}
template <class A>
void field(A& a, Constraints& v) {
  binary_message::fields(a, v.clocks, v.inputs, v.outputs, v.default_input_slew_ps, v.cut_pins, v.excluded_endpoints, v.groups, v.default_input_group,
                         v.setup_relation_ps, v.hold_relation_ps, v.endpoint_relations, v.max_fanout, v.unsupported, v.has_absolute_setup);
}
template <class A>
void field(A& a, Critical_target_policy& v) {
  binary_message::fields(a, v.window_percent, v.max_cell_percent);
}
template <class A>
void field(A& a, Options& v) {
  // Preserve the pre-selector frozen input layout. Policy is appended to the checkpoint.
  float legacy_window = .10f;
  binary_message::fields(a, v.setup_corners, v.hold_corner, v.path_corner, legacy_window, v.true_slack_in_rank, v.depth_margin);
}
template <class A>
void field(A& a, Wire_model& v) {
  binary_message::fields(a, v.net_cap_ff, v.sink_delay_ps, v.sink_slew_ps);
}
template <class A>
void field(A& a, Wire_model::Virtual_tree& v) {
  binary_message::fields(a, v.buffer_type, v.fanout, v.allow_repeaters, v.boundary, v.entry, v.reset);
}
// The buffer trees that the engine only plans. They follow the older fields of a checkpoint. What a netlist keeps of its plan
// (virtual_choice) is not there: the timer of a placed design has none and plans the trees from these fields.
template <class A>
void tree_fields(A& a, Wire_model& v) {
  binary_message::fields(a, v.net_virtual, v.virtual_local, v.virtual_order, v.virtual_strengths, v.virtual_inverters, v.virtual_fanout);
}
// The last fields of a checkpoint of a timer with other settings than the default, and what only such a timer has of its wires.
template <class A>
void model_fields(A& a, Timing_model& model, Wire_model& v) {
  binary_message::fields(a, model.default_arcs, model.effective_load, model.opposite_credit, v.near_cap_ff, v.far_res_kohm, v.sink_spread_ps);
}

void complete_constraints(Constraints& constraints, const Netlist& netlist, bool sdc_empty, bool default_constraints, float default_period_ps,
                          float output_load_ff, bool clock_tree) {
  absl::flat_hash_map<std::string, uint32_t> port_pin;
  for (const auto& port : netlist.ports()) {
    port_pin.emplace(port.name, netlist.pin(port.cell, 0u));
  }
  if (sdc_empty && default_constraints) {
    // Ideal clocks on the input ports that reach a clock pin: walk back from every clock pin through one-input
    // cells (buffers, inverters) to the port.
    absl::flat_hash_map<uint32_t, std::string> port_of_cell;
    for (const auto& port : netlist.ports()) {
      if (port.input) {
        port_of_cell.emplace(port.cell, port.name);
      }
    }
    std::set<std::string> clock_ports;
    for (uint32_t cell = 0; cell < netlist.cells(); ++cell) {
      const auto& type = netlist.types().type(netlist.type_of(cell));
      for (uint32_t local = 0; local < type.pin_count; ++local) {
        const auto pin = netlist.pin(cell, local);
        if (!netlist.pin_type(pin).clock) {
          continue;
        }
        auto at = pin;
        for (int hop = 0; hop < 32; ++hop) {
          const auto net = netlist.net_of(at);
          if (net == no_index) {
            break;
          }
          const auto driver = netlist.driver_of(net);
          const auto owner = netlist.cell_of(driver);
          if (const auto it = port_of_cell.find(owner); it != port_of_cell.end()) {
            clock_ports.insert(it->second);
            break;
          }
          // Continue through a cell with exactly one input pin.
          const auto& otype = netlist.types().type(netlist.type_of(owner));
          uint32_t inputs = 0, input = no_index;
          for (uint32_t l = 0; l < otype.pin_count; ++l) {
            if (netlist.pin_type(netlist.pin(owner, l)).direction == Direction::input) {
              ++inputs;
              input = netlist.pin(owner, l);
            }
          }
          if (inputs != 1) {
            break;
          }
          at = input;
        }
      }
    }
    for (const auto& port : clock_ports) {
      Clock clock;
      clock.name = port;
      clock.port = port;
      clock.period_ps = default_period_ps;
      clock.source_pins.push_back(port_pin.at(port));
      constraints.clocks.push_back(std::move(clock));
    }
    if (constraints.clocks.empty()) {
      // A purely combinational design: its outputs are checked against one virtual clock, so the report still
      // carries the worst input-to-output arrival.
      Clock clock;
      clock.name = "virtual_clock";
      clock.period_ps = default_period_ps;
      constraints.clocks.push_back(std::move(clock));
    }
  }
  if (default_constraints && !constraints.clocks.empty()) {
    // An output the constraints leave unchecked is checked against the first clock with a zero output delay
    // (an unconstrained input already launches with that clock): a constraint file that only creates the clock still
    // times its input-to-output paths, as the OpenTimer flow did. A pin of a memory is sampled by the clock of the
    // memory. Every such delay has the explicit latency of its clock: at a port like one of set_output_delay, at a memory
    // like the check of a register.
    const auto zero_delay = [&](uint32_t clock, bool internal) {
      const auto& c = constraints.clocks[clock];
      return 0.f - (internal ? c.latency(0, clock_tree) : c.source_latency[0] + c.network_latency[0]);
    };
    absl::flat_hash_set<std::string> constrained;
    for (const auto& out : constraints.outputs) {
      if (out.check || out.min_delay_ps) {
        constrained.insert(out.port);
      }
    }
    for (auto& out : constraints.outputs) {
      if (!out.check && !constrained.contains(out.port)) {  // a set_load alone: keep its load, add the check
        out.check = true;
        out.clocked = true;
        out.clock = constraints.clocks.front().name;
        out.delay_ps = zero_delay(0, false);
        constrained.insert(out.port);
      }
    }
    absl::flat_hash_map<uint32_t, uint32_t> sampled_by{
        {no_index, 0}
    };  // driver of a clock pin -> clock
    for (const auto& port : netlist.ports()) {
      if (!port.input && !constrained.contains(port.name)) {
        const auto [clock, fresh] = sampled_by.try_emplace(port.clock, 0);
        if (fresh) {
          const auto found = clock_behind(constraints.clocks, netlist, port.clock);
          clock->second = found == no_index ? 0 : found;
        }
        constraints.outputs.push_back(
            {port.name, constraints.clocks[clock->second].name, zero_delay(clock->second, port.internal), port.internal ? 0.f : output_load_ff});
      }
    }
  }
  if (output_load_ff > 0) {
    // An output the constraints give no load (or none at all) sees synth.io_load: a primary output of the top. An
    // endpoint inside the design (a bit a native memory samples) is none, and drives nothing outside.
    absl::flat_hash_set<std::string> seen, internal;
    seen.reserve(constraints.outputs.size());
    for (const auto& port : netlist.ports()) {
      if (port.internal) {
        internal.insert(port.name);
      }
    }
    for (auto& out : constraints.outputs) {
      seen.insert(out.port);
      if (out.load_ff == 0 && !internal.contains(out.port)) {
        out.load_ff = output_load_ff;
      }
    }
    for (const auto& port : netlist.ports()) {
      if (!port.input && !port.internal && !seen.contains(port.name)) {
        Output_delay load_only;
        load_only.port = port.name;
        load_only.load_ff = output_load_ff;
        load_only.check = false;
        constraints.outputs.push_back(std::move(load_only));
      }
    }
  }
}

std::vector<std::string> Physical_ranker::unsupported() const {
  std::vector<std::string> out = constraints_.unsupported;
  if (bound_) {
    out.insert(out.end(), bound_->unsupported.begin(), bound_->unsupported.end());
  }
  return out;
}

std::vector<std::vector<std::string>> Physical_ranker::hold_starts(std::span<const std::string> endpoints, unsigned depth) {
  std::vector<std::vector<std::string>> out(endpoints.size());
  if (!bound_ || !engine_) {
    return out;
  }
  const auto& netlist = *bound_->netlist;
  const auto& types = netlist.types();
  absl::flat_hash_map<uint32_t, const Port*> port_of;  // cell -> input port
  for (const auto& port : netlist.ports()) {
    if (port.input) {
      port_of.emplace(port.cell, &port);
    }
  }
  const auto label_of = [&](uint32_t driver) -> std::string {
    const auto cell = netlist.cell_of(driver);
    if (const auto it = port_of.find(cell); it != port_of.end()) {
      return it->second->name;
    }
    return std::string(bound_->name(cell)) + ":" + netlist.pin_type(driver).name;
  };
  for (size_t i = 0; i < endpoints.size(); ++i) {
    const auto pin = resolve_label(Pin_label(endpoints[i]));
    if (pin == no_index || pin >= netlist.pins()) {
      continue;
    }
    const auto launch = engine_->worst_hold_path(pin).launch;
    const auto launch_cell = launch == no_index ? no_index : netlist.cell_of(launch);
    if (launch == no_index) {  // a port launch: the port the earliest arrival starts at, when the trace knows it
      if (const auto port = engine_->hold_port_origin(pin); port != no_index && port < netlist.pins()) {
        out[i].push_back(label_of(port));
        continue;
      }
    }
    // Breadth-first over drivers, `depth` cells back; a cell other than the launch one that holds state ends a branch.
    std::vector<uint32_t> frontier{pin};
    absl::flat_hash_set<uint32_t> seen{pin};
    std::set<std::string> found;
    for (unsigned level = 0; level <= depth && !frontier.empty() && seen.size() < 4096; ++level) {
      std::vector<uint32_t> next;
      for (const auto sink : frontier) {
        const auto net = netlist.net_of(sink);
        if (net == no_index) {
          continue;
        }
        const auto driver = netlist.driver_of(net);
        if (driver == no_index || !seen.insert(driver).second) {
          continue;
        }
        const auto cell = netlist.cell_of(driver);
        if (launch_cell != no_index ? cell == launch_cell : port_of.contains(cell)) {
          found.insert(label_of(driver));
          continue;
        }
        const auto& type = types.type(netlist.type_of(cell));
        if (port_of.contains(cell) || type.sequential || type.untimed()) {
          continue;
        }
        for (uint32_t p = netlist.first_pin(cell); p < netlist.pins() && netlist.cell_of(p) == cell; ++p) {
          if (p != driver && !netlist.is_driver(p) && netlist.net_of(p) != no_index && seen.insert(p).second) {
            next.push_back(p);
          }
        }
      }
      frontier = std::move(next);
    }
    out[i].assign(found.begin(), found.end());
  }
  return out;
}

void Physical_ranker::bind_port_drives() {
  auto models = std::make_shared<Feedback::Port_drives>();
  for (const auto& input : constraints_.inputs) {
    if (input.drive_type != no_index) {
      models->emplace(input.port, std::pair{Name(types_.type(input.drive_type).name), Name(types_.pin(input.drive_type, input.drive_pin).name)});
    }
  }
  port_drives_ = std::move(models);
}

void Physical_ranker::bind(const std::shared_ptr<hhds::Graph>& graph) {
  const auto start = Steady::now();
  // The old binding goes first, so that there are never two of them.
  engine_.reset();
  names_.reset();
  port_index_.clear();
  bound_.reset();
  mapping_bound_ = false;
  const auto nodes = graph->body().nodes();
  const bool hierarchical = std::ranges::any_of(nodes, [](const auto& node) {
    const auto io = node.get_subnode_io();
    return io && io->has_graph();
  });
  bound_ = std::make_unique<Bound_graph>(hierarchical ? bind_hier(*graph, types_) : bind_graph(*graph, types_));
  bound_graph_ = graph;
  bound_epoch_ = binding_epoch(*graph);
  const auto& netlist = *bound_->netlist;
  names_ = std::make_unique<Bound_names>(*bound_);
  for (const auto& port : netlist.ports()) {
    port_index_.emplace(port.name, netlist.pin(port.cell, 0u));
  }
  // The constraint file is run against this netlist: its object queries and its own checks see these names.
  constraints_ = read_constraints(options_.sdc_text, liberty_->units, netlist, names_.get(), options_.propagate_clocks);
  complete_constraints(constraints_, netlist, options_.sdc_text.empty(), options_.default_constraints, options_.default_period_ps, options_.output_load_ff,
                       options_.propagate_clocks);
  if (options_.propagate_clocks) {
    for (auto& clock : constraints_.clocks) {
      clock.propagated = true;
    }
  }
  bind_port_drives();
  ++stats_.binds;
  stats_.bind_seconds += since(start);
}

uint64_t Physical_ranker::binding_epoch(const hhds::Graph& graph) const {
  // A child body or a previously opaque declaration can change independently of the top body.
  const auto io = graph.get_io();
  const auto* library = io ? io->get_library() : nullptr;
  return library ? library->mutation_epoch() : graph.body_epoch();
}

uint32_t Physical_ranker::resolve_label(const Pin_label& label) const {
  const auto& netlist = *bound_->netlist;
  if (label.bare()) {
    const auto it = port_index_.find(label.pin().view());
    return it == port_index_.end() ? no_index : it->second;
  }
  if (!added_cells_.empty()) {
    if (const auto added = added_cells_.find(label.instance().str()); added != added_cells_.end()) {
      return netlist.pin(added->second, label.pin().view());
    }
  }
  uint32_t cell = no_index;
  if (!names_) {
    const auto frozen = frozen_cells_.find(label.instance().str());
    cell = frozen == frozen_cells_.end() ? no_index : frozen->second;
  } else {
    cell = names_->cell(label.instance().view());
  }
  if (cell != no_index) {
    return netlist.pin(cell, label.pin().view());
  }
  // A memory macro pin is a boundary port named by its whole label (bind_graph).
  const auto it = port_index_.find(label.str());
  return it == port_index_.end() ? no_index : it->second;
}

void Physical_ranker::build_engine(const std::set<std::string>& cuts, const physical::Parasitics& rc) {
  auto constraints = constraints_;
  std::set<std::string> all = cuts;
  all.insert(rc.timing_cuts.begin(), rc.timing_cuts.end());
  for (const auto& text : all) {
    if (const auto pin = resolve_label(Pin_label(text)); pin != no_index) {
      constraints.cut_pins.push_back(pin);
    }
  }
  engine_ = std::make_unique<Engine>(*bound_->netlist, std::move(constraints), options_.engine);
  engine_cuts_ = std::move(all);
}

void Physical_ranker::run_engine(void (Engine::*step)()) {
  try {
    (engine_.get()->*step)();
  } catch (const Uncharacterized_clock& e) {
    const auto& netlist = *bound_->netlist;
    const auto name = [&](uint32_t pin) {
      const auto cell = netlist.cell_of(pin);
      for (const auto& port : netlist.ports()) {
        if (port.cell == cell) {
          return "port " + port.name;
        }
      }
      return std::format("{}:{} ({})", bound_->name(cell), netlist.pin_type(pin).name, netlist.types().type(netlist.type_of(cell)).name);
    };
    throw std::runtime_error(std::format("the clock of {} has no characterized path: it ends at {}", name(e.pin), name(e.end)));
  }
}

bool Physical_ranker::mapping_valid(const physical::Parasitics& rc) const {
  if (!mapping_bound_ || mapping_.source != nullptr || mapping_.net_driver.size() != rc.nets.size()) {
    return false;
  }
  size_t at = 0;
  for (size_t i = 0; i < rc.nets.size(); ++i) {
    const auto& net = rc.nets[i];
    if (mapping_.net_start[i] != at || at + net.nodes.size() > mapping_.labels.size()) {
      return false;
    }
    for (const auto& node : net.nodes) {
      if (!(mapping_.labels[at++] == node.pin)) {
        return false;
      }
    }
  }
  return at == mapping_.labels.size();
}

void Physical_ranker::remap(const physical::Parasitics& rc) {
  const auto start = Steady::now();
  auto& m = mapping_;
  m = Mapping{};
  size_t nodes = 0;
  for (const auto& net : rc.nets) {
    nodes += net.nodes.size();
  }
  m.labels.reserve(nodes);
  m.pin.reserve(nodes);
  m.net_start.reserve(rc.nets.size() + 1);
  m.net_driver.reserve(rc.nets.size());
  m.net_root.reserve(rc.nets.size());
  for (const auto& net : rc.nets) {
    m.net_start.push_back(static_cast<uint32_t>(m.labels.size()));
    const auto driver = net.driver.empty() ? no_index : resolve_label(net.driver);
    m.net_driver.push_back(driver);
    uint32_t root = 0;
    for (uint32_t i = 0; i < net.nodes.size(); ++i) {
      const auto& label = net.nodes[i].pin;
      m.labels.push_back(label);
      if (label.empty()) {
        m.pin.push_back(no_index);
        continue;
      }
      const auto pin = resolve_label(label);
      if (pin == no_index) {
        ++stats_.unresolved_labels;
      }
      m.pin.push_back(pin);
      if (label == net.driver) {
        root = i;
      }
    }
    m.net_root.push_back(root);
  }
  m.net_start.push_back(static_cast<uint32_t>(m.labels.size()));
  build_layout(m, m.labels, rc.nets.size());
  mapping_bound_ = true;
  ++mapping_generation_;
  ++stats_.remaps;
  stats_.map_seconds += since(start);
}

void Physical_ranker::build_layout(Mapping& m, std::span<const Pin_label> labels, size_t nets) {
  // The ranking layout: sorted unique labels, and per net the layout index of each of its labelled nodes.
  std::vector<uint32_t> order;
  order.reserve(labels.size());
  for (uint32_t k = 0; k < labels.size(); ++k) {
    if (!labels[k].empty()) {
      order.push_back(k);
    }
  }
  std::ranges::sort(order, [&](uint32_t a, uint32_t b) { return labels[a] < labels[b]; });
  auto layout = std::make_shared<livehd::timing::Feedback::Ranking::Layout>();
  std::vector<uint32_t> index(labels.size(), 0);  // of the node's label in the layout
  layout->labels.reserve(order.size());
  m.layout_pin.reserve(order.size());
  for (size_t i = 0; i < order.size(); ++i) {
    if (i == 0 || !(labels[order[i - 1]] == labels[order[i]])) {
      layout->labels.push_back(labels[order[i]]);
      m.layout_pin.push_back(m.pin[order[i]]);
    }
    index[order[i]] = static_cast<uint32_t>(layout->labels.size() - 1);
  }
  layout->net_offsets.reserve(nets + 1);
  layout->net_pins.reserve(order.size());
  for (size_t n = 0; n < nets; ++n) {
    layout->net_offsets.push_back(layout->net_pins.size());
    for (uint32_t k = m.net_start[n]; k < m.net_start[n + 1]; ++k) {
      if (!labels[k].empty()) {
        layout->net_pins.push_back(index[k]);
      }
    }
  }
  layout->net_offsets.push_back(layout->net_pins.size());
  m.layout = std::move(layout);
}

void Physical_ranker::install_net(Wire_model& wire, const physical::Rc_net& net, std::span<const uint32_t> pins, uint32_t root, uint32_t driver,
                                  Net_solver::Solved& solved) {
  if (!solver_.solve(*bound_->netlist, net, pins, root, driver, solved)) {
    ++stats_.bad_trees;
    return;
  }
  fast::set_wire(wire, *bound_->netlist, pins, driver, solved);
}

void Physical_ranker::record_virtual_model(physical::Parasitics& rc) const {
  rc.virtual_roots.clear();
  rc.virtual_default = {};
  rc.virtual_strengths.clear();
  rc.virtual_shields = false;
  if (virtual_roots_) {
    for (const auto& [label, root] : *virtual_roots_) {
      rc.virtual_roots[label] = {root.master, root.fanout};
    }
  }
  if (!virtual_default_.master.empty()) {
    rc.virtual_default = {virtual_default_.master, virtual_default_.fanout};
    rc.virtual_strengths = virtual_default_.strengths;
    rc.virtual_shields = virtual_default_.order == Tree_order::shield;
  }
}

void Physical_ranker::use_virtual_model(const physical::Parasitics& rc) {
  auto roots = std::make_shared<std::map<std::string, Virtual_root>>();
  for (const auto& [label, root] : rc.virtual_roots) {
    roots->emplace(label, Virtual_root{root.master, root.fanout, {}});
  }
  virtual_roots_ = roots->empty() ? nullptr : std::move(roots);
  virtual_default_ = rc.virtual_default.master.empty() ? Virtual_root{}
                                                       : Virtual_root{rc.virtual_default.master, rc.virtual_default.fanout, rc.virtual_strengths,
                                                                      rc.virtual_shields ? Tree_order::shield : Tree_order::balanced};
}

void Physical_ranker::fill_virtual(Wire_model& wire) const {
  if ((!virtual_roots_ || virtual_roots_->empty()) && virtual_default_.master.empty()) {
    return;
  }
  const auto& netlist = *bound_->netlist;
  Wire_model::Virtual_tree fallback;
  if (!virtual_default_.master.empty()) {
    fallback = {netlist.types().find(virtual_default_.master), virtual_default_.fanout, true};
    wire.virtual_order = virtual_default_.order;
    for (const auto& name : virtual_default_.strengths) {
      if (const auto type = netlist.types().find(name); type != no_index) {
        wire.virtual_strengths.push_back(type);
      }
    }
  }
  wire.net_virtual.assign(netlist.nets(), fallback);
  if (!virtual_roots_) {
    return;
  }
  std::map<std::string, uint32_t, std::less<>> types;
  for (const auto& [label, root] : *virtual_roots_) {
    const auto pin = resolve_label(Pin_label(label));
    if (pin == no_index) {
      continue;
    }
    const auto net = netlist.net_of(pin);
    if (net == no_index || !netlist.is_driver(pin)) {
      continue;
    }
    auto it = types.find(root.master);
    if (it == types.end()) {
      it = types.emplace(root.master, netlist.types().find(root.master)).first;
    }
    // A tree recorded from removed inverter pairs has no buffer master of its own. Realization gives it the default
    // buffer, so time it with that one instead of as a direct drive of every load.
    wire.net_virtual[net] = {it->second == no_index ? fallback.buffer_type : it->second, root.fanout, fallback.allow_repeaters};
  }
}

void Physical_ranker::install_plan(Wire_model& wire, std::span<const Route_tree> trees) const {
  const auto& netlist = *bound_->netlist;
  const auto& types = netlist.types();
  if (trees.empty()) {
    return;
  }
  wire.routed_sinks.resize(netlist.pins());
  wire.routed_trees.reserve(trees.size());
  std::vector<bool> used(netlist.pins());
  for (const auto& tree : trees) {
    const auto driver = resolve_label(Pin_label(tree.driver));
    const auto net = driver == no_index ? no_index : netlist.net_of(driver);
    const size_t count = tree.masters.size();
    const auto invalid = [&] { throw std::invalid_argument(std::format("stale buffer plan at {}", tree.driver)); };
    if (net == no_index || !netlist.is_driver(driver) || used[driver] || count == 0 || count + 1 != tree.load_ff.size()
        || count + tree.sinks.size() != tree.parent.size() || tree.parent.size() != tree.wire_ps.size() || netlist.sinks_of(net).size() != tree.sinks.size()) {
      invalid();
    }
    used[driver] = true;
    const auto first = static_cast<uint32_t>(wire.routed_branches.size());
    wire.routed_trees.push_back({net, first, static_cast<uint32_t>(count), tree.load_ff.back()});
    for (size_t i = 0; i < tree.parent.size(); ++i) {
      const auto parent = tree.parent[i];
      if (parent > count || (i < count && parent <= i)) {
        invalid();
      }
      const Wire_model::Branch_input link{parent == count ? no_index : first + parent, tree.wire_ps[i]};
      if (i < count) {
        const auto type = types.find(tree.masters[i]);
        if (type == no_index) {
          invalid();
        }
        const auto arcs = types.arcs(type);
        const auto arc = std::ranges::find_if(arcs, [](const Arc& a) { return a.kind == Arc_kind::combinational && a.sense == Sense::positive; });
        if (arc == arcs.end()) {
          invalid();
        }
        wire.routed_branches.push_back({link, type, static_cast<uint32_t>(arc - arcs.begin()), tree.load_ff[i]});
      } else {
        const auto sink = resolve_label(Pin_label(tree.sinks[i - count]));
        if (sink == no_index || used[sink] || netlist.net_of(sink) != net) {
          invalid();
        }
        used[sink] = true;
        wire.routed_sinks[sink] = link;
      }
    }
  }
}

Wire_model Physical_ranker::ideal_wires() const {
  const auto& netlist = *bound_->netlist;
  const size_t C = netlist.types().corners();
  Wire_model wire;
  wire.net_cap_ff.assign(netlist.nets() * C, 0.f);
  wire.sink_delay_ps.assign(netlist.pins() * C, 0.f);
  wire.sink_slew_ps.assign(netlist.pins() * C, 0.f);
  add_solved(wire, netlist);
  return wire;
}

Wire_model Physical_ranker::wire_model(const physical::Parasitics& rc, Route_plan plan) {
  const auto start = Steady::now();
  const auto& netlist = *bound_->netlist;
  auto wire = ideal_wires();
  const auto& m = mapping_;
  Net_solver::Solved solved;
  for (size_t n = 0; n < rc.nets.size(); ++n) {
    const auto driver = m.net_driver[n];
    const auto& net = rc.nets[n];
    if (driver == no_index || netlist.net_of(driver) == no_index || net.nodes.empty()) {
      continue;
    }
    const auto first = m.net_start[n];
    install_net(wire, net, std::span<const uint32_t>(m.pin.data() + first, net.nodes.size()), m.net_root[n], driver, solved);
  }
  if (plan) {
    install_plan(wire, *plan);
  } else {
    fill_virtual(wire);
  }
  stats_.wire_seconds += since(start);
  return wire;
}

void Physical_ranker::remap_trees(const std::shared_ptr<const Tree_topology>& topology) {
  const auto start = Steady::now();
  auto& m = mapping_;
  m = Mapping{};
  m.source = topology.get();
  const auto& t = *topology;
  m.net_start = t.net_pin_start;
  m.pin.reserve(t.pin_label.size());
  for (size_t k = 0; k < t.pin_label.size(); ++k) {
    const auto pin = resolve_label(t.pin_label[k]);
    if (pin == no_index) {
      ++stats_.unresolved_labels;
    }
    m.pin.push_back(pin);
  }
  for (size_t n = 0; n < t.trees(); ++n) {
    const auto driver_node = t.net_pin_start[n] + t.driver_index[n];
    m.net_driver.push_back(m.pin[driver_node]);
    m.net_root.push_back(t.driver_index[n]);
  }
  build_layout(m, t.pin_label, t.trees());
  mapping_topology_ = topology;
  mapping_bound_ = true;
  ++mapping_generation_;
  ++stats_.remaps;
  stats_.map_seconds += since(start);
}

Wire_model Physical_ranker::wire_model_trees(const Wire_trees& trees) {
  const auto start = Steady::now();
  const auto& netlist = *bound_->netlist;
  auto wire = ideal_wires();
  const auto& m = mapping_;
  Net_solver::Solved solved;
  for (size_t n = 0; n < trees.node_start.size() - 1; ++n) {
    const auto driver = m.net_driver[n];
    if (driver == no_index || netlist.net_of(driver) == no_index) {
      continue;
    }
    const auto pin_first = m.net_start[n], pins = m.net_start[n + 1] - pin_first;
    const auto nodes = trees.node_start[n + 1] - trees.node_start[n];
    const auto edges_n = trees.edge_start[n + 1] - trees.edge_start[n];
    const std::span<const uint32_t> node_pins(m.pin.data() + pin_first, pins);
    if (!solver_.solve(netlist, std::span<const float>(trees.node_cap_ff.data() + trees.node_start[n], nodes),
                       std::span<const Wire_edge>(trees.edges.data() + trees.edge_start[n], edges_n), node_pins, m.net_root[n], driver, solved)) {
      ++stats_.bad_trees;
      continue;
    }
    fast::set_wire(wire, netlist, node_pins, driver, solved);
  }
  fill_virtual(wire);
  stats_.wire_seconds += since(start);
  return wire;
}

livehd::timing::Feedback Physical_ranker::rank_trees(const std::shared_ptr<hhds::Graph>& graph, const Wire_trees& trees,
                                                     const std::shared_ptr<const physical::Parasitics>& skeleton, const std::set<std::string>& cuts) {
  if (!graph || !skeleton || !trees.topology) {
    throw std::invalid_argument("fast ranking from trees requires a graph, trees and their skeleton");
  }
  if (engine_) {
    engine_->end_edits();
  }
  added_cells_.clear();
  added_names_.clear();
  rc_.reset();
  if (!binding_current(*graph)) {
    bind(graph);
  }
  if (!mapping_bound_ || mapping_.source != trees.topology.get()) {
    remap_trees(trees.topology);
    engine_.reset();
  }
  auto combined = cuts;
  combined.insert(skeleton->timing_cuts.begin(), skeleton->timing_cuts.end());
  if (!engine_ || combined != engine_cuts_) {
    build_engine(cuts, *skeleton);
  }
  engine_->set_wire(wire_model_trees(trees));
  const auto engine_start = Steady::now();
  run_engine(&Engine::rank);
  stats_.engine_seconds += since(engine_start);
  return ranking_feedback(skeleton);
}

void Physical_ranker::prepare(const std::shared_ptr<hhds::Graph>& graph, const std::shared_ptr<const physical::Parasitics>& rc,
                              const std::set<std::string>& cuts, Route_plan plan) {
  if (!graph || !rc) {
    throw std::invalid_argument("fast timing requires a graph and in-memory RC");
  }
  if (engine_) {
    engine_->end_edits();  // what a what-if left pending is discarded before a full evaluation
  }
  added_cells_.clear();
  added_names_.clear();
  rc_ = rc;
  if (!binding_current(*graph)) {
    bind(graph);
  }
  if (!mapping_valid(*rc)) {
    remap(*rc);
    engine_.reset();
  }
  auto combined = cuts;
  combined.insert(rc->timing_cuts.begin(), rc->timing_cuts.end());
  if (!engine_ || combined != engine_cuts_) {
    build_engine(cuts, *rc);
  }
  set_wires(wire_model(*rc, plan));
}

void Physical_ranker::set_wires(Wire_model wire) {
  if (si_active()) {
    apply_si(wire);
  }
  engine_->set_wire(std::move(wire));
}

livehd::timing::Feedback Physical_ranker::rank(const std::shared_ptr<hhds::Graph>& graph, const std::shared_ptr<const physical::Parasitics>& rc,
                                               const std::set<std::string>& cuts) {
  prepare(graph, rc, cuts);
  const auto engine_start = Steady::now();
  run_engine(&Engine::rank);
  stats_.engine_seconds += since(engine_start);
  return ranking_feedback(rc);
}

livehd::timing::Feedback Physical_ranker::ranking_feedback(const std::shared_ptr<const physical::Parasitics>& rc) {
  const auto feedback_start = Steady::now();
  livehd::timing::Feedback result;
  result.port_drives = port_drives_;
  if (options_.engine.critical_targets) {
    result.critical_targets = std::make_shared<const Critical_targets>(select_critical_targets(*engine_, *bound_, *options_.engine.critical_targets));
  }
  result.ranking_only = true;
  result.time_unit_ps = 1;
  auto& ranking = result.make_ranking();
  ranking.layout = mapping_.layout;
  ranking.parasitics = rc;
  ranking.values.resize(mapping_.layout_pin.size());
  const auto& netlist = *bound_->netlist;
  const auto periods = group_periods(engine_->constraints(), engine_->groups());
  result.clock_period = periods.back();
  for (size_t i = 0; i < ranking.values.size(); ++i) {
    const auto pin = mapping_.layout_pin[i];
    if (pin == no_index) {
      continue;
    }
    uint32_t group = 0;
    const float slack = engine_->slack(pin, group);
    const auto type = netlist.type_of(netlist.cell_of(pin)), local = netlist.local_of(pin);
    ranking.values[i].capacitance_ff = type == Cell_types::output_port_type ? engine_->output_load_ff(netlist.cell_of(pin))
                                                                            : std::max(types_.pin_cap(type, local, 0, 0), types_.pin_cap(type, local, 0, 1));
    ranking.values[i].slack = std::isfinite(slack) ? slack : std::numeric_limits<double>::infinity();
    ranking.values[i].period = periods[group];
    ranking.values[i].criticality = engine_->criticality(pin);
    ranking.values[i].clock = engine_->clock_network(pin) || netlist.pin_type(pin).clock;
  }
  ++stats_.ranks;
  stats_.feedback_seconds += since(feedback_start);
  return result;
}

}  // namespace livehd::timing::fast

namespace livehd::timing::fast {

livehd::timing::Feedback Physical_ranker::evaluate(const std::shared_ptr<hhds::Graph>& graph, const std::shared_ptr<const physical::Parasitics>& rc,
                                                   const std::set<std::string>& cuts, Route_plan plan) {
  prepare(graph, rc, cuts, plan);
  evaluate_engine();
  auto result = detailed_feedback();
  if (plan) {
    result.area += engine_->virtual_buffer_area();
  }
  return result;
}

std::shared_ptr<const Critical_targets> Physical_ranker::rank_targets(const Critical_target_policy& policy) {
  engine_->rank_targets(policy);
  return std::make_shared<const Critical_targets>(select_critical_targets(*engine_, *bound_, policy));
}

void Physical_ranker::evaluate_wires(const std::shared_ptr<hhds::Graph>& graph, const std::function<void(Wire_model&)>& fill) {
  if (!graph) {
    throw std::invalid_argument("fast timing requires a graph");
  }
  added_cells_.clear();
  added_names_.clear();
  rc_.reset();
  bind(graph);
  build_engine({}, {});
  const auto start = Steady::now();
  auto wire = ideal_wires();
  fill(wire);
  fill_virtual(wire);
  set_wires(std::move(wire));
  stats_.wire_seconds += since(start);
  evaluate_engine();
}

void Physical_ranker::evaluate_engine() {
  const auto engine_start = Steady::now();
  run_engine(&Engine::evaluate);
  stats_.engine_seconds += since(engine_start);
  if (si_active()) {
    iterate_si();
  }
  if (trace_worst_setup_) {
    const auto trace_start = Steady::now();
    engine_->trace_worst_setup();
    stats_.engine_seconds += since(trace_start);
  }
}

void Physical_ranker::set_si(std::shared_ptr<const Si_couplings> couplings, Si_options options) {
  si_couplings_ = std::move(couplings);
  si_options_ = options;
  si_stats_ = {};
  si_stats_.pairs = si_couplings_ ? si_couplings_->pairs.size() : 0;
  si_k_.late.assign(si_stats_.pairs * 2, 0.f);
  si_k_.early.assign(si_stats_.pairs * 2, 0.f);
  si_binds_ = ~size_t{0};
}

void Physical_ranker::apply_si(Wire_model& wire) {
  const auto& netlist = *bound_->netlist;
  if (si_binds_ != stats_.binds) {  // a new binding: the engine nets of the labels
    si_net_of_.clear();
    si_net_of_.reserve(si_couplings_->drivers.size());
    for (const auto& driver : si_couplings_->drivers) {
      const auto pin = resolve_label(driver);
      si_net_of_.push_back(pin == no_index ? no_index : netlist.net_of(pin));
    }
    si_stats_.resolved_pairs = 0;
    std::vector<bool> coupled(netlist.nets());
    for (const auto& pair : si_couplings_->pairs) {
      if (si_coupled().joins(pair)) {
        coupled[si_net_of_[pair.a]] = coupled[si_net_of_[pair.b]] = true;
        ++si_stats_.resolved_pairs;
      }
    }
    si_nets_.clear();
    for (uint32_t n = 0; n < coupled.size(); ++n) {
      if (coupled[n]) {
        si_nets_.push_back(n);
      }
    }
    si_stats_.nets_coupled = si_nets_.size();
    si_binds_ = stats_.binds;
  }
  si_caps(si_coupled(), si_k_, netlist.nets(), wire.si_late_cap_ff, wire.si_early_cap_ff);
}

void Physical_ranker::iterate_si() {
  const auto start = Steady::now();
  const auto& netlist = *bound_->netlist;
  const auto hold_totals = [&](float& wns, float& tns) {
    wns = std::numeric_limits<float>::infinity();
    tns = 0;
    for (const auto pin : engine_->endpoint_pins()) {
      const float h = engine_->hold_slack(pin);
      if (std::isfinite(h)) {
        wns = std::min(wns, h);
        tns += std::min(0.f, h);
      }
    }
    wns = std::isfinite(wns) ? wns : 0.f;
  };
  const bool first = !si_stats_.first;
  if (first) {
    si_stats_.base_wns_ps = engine_->report().wns_ps;
    si_stats_.base_tns_ps = engine_->report().tns_ps;
    hold_totals(si_stats_.base_hold_wns_ps, si_stats_.base_hold_tns_ps);
  }
  std::vector<float> late, early;
  unsigned rounds = 0;
  for (unsigned r = 0; r < si_options_.rounds; ++r) {
    const auto windows = si_windows(*engine_, netlist, si_nets_);
    si_factors(si_coupled(), windows, si_k_);
    si_caps(si_coupled(), si_k_, netlist.nets(), late, early);
    const auto& w = engine_->wire();
    float moved = 0;
    for (size_t n = 0; n < late.size(); ++n) {
      moved = std::max(moved, std::abs(late[n] - (n < w.si_late_cap_ff.size() ? w.si_late_cap_ff[n] : 0.f)));
      moved = std::max(moved, std::abs(early[n] - (n < w.si_early_cap_ff.size() ? w.si_early_cap_ff[n] : 0.f)));
    }
    if (moved <= si_options_.tolerance_ff) {
      break;
    }
    engine_->set_si_caps(std::move(late), std::move(early));
    run_engine(&Engine::evaluate);
    ++rounds;
  }
  const auto& w = engine_->wire();
  si_stats_.late_nets_1ff = si_stats_.early_nets_1ff = 0;
  si_stats_.max_late_ff = si_stats_.max_early_ff = si_stats_.sum_late_ff = si_stats_.sum_early_ff = 0;
  for (const float v : w.si_late_cap_ff) {
    si_stats_.late_nets_1ff += v >= 1.f;
    si_stats_.max_late_ff = std::max(si_stats_.max_late_ff, v);
    si_stats_.sum_late_ff += v;
  }
  for (const float v : w.si_early_cap_ff) {
    si_stats_.early_nets_1ff += -v >= 1.f;
    si_stats_.max_early_ff = std::max(si_stats_.max_early_ff, -v);
    si_stats_.sum_early_ff -= v;
  }
  if (first) {
    si_stats_.first = true;
    si_stats_.first_rounds = rounds;
    si_stats_.wns_ps = engine_->report().wns_ps;
    si_stats_.tns_ps = engine_->report().tns_ps;
    hold_totals(si_stats_.hold_wns_ps, si_stats_.hold_tns_ps);
  }
  ++si_stats_.evaluations;
  si_stats_.rounds += rounds;
  si_stats_.seconds += since(start);
}

livehd::timing::Feedback Physical_ranker::detailed_feedback() {
  const auto feedback_start = Steady::now();
  const auto& netlist = *bound_->netlist;
  const auto& types = netlist.types();
  const size_t C = types.corners();
  const auto& report = engine_->report();
  livehd::timing::Feedback result;
  result.port_drives = port_drives_;
  result.single_corner = C == 1;
  auto bindings = std::make_shared<Feedback::Clock_bindings>();
  const auto& clocks = engine_->constraints().clocks;
  std::vector<Name> sources;
  for (const auto& clock : clocks) {
    sources.emplace_back(clock.name);
  }
  if (options_.engine.critical_targets) {
    result.critical_targets = std::make_shared<const Critical_targets>(select_critical_targets(*engine_, *bound_, *options_.engine.critical_targets));
  }
  result.time_unit_ps = 1;
  const auto periods = group_periods(engine_->constraints(), engine_->groups());
  result.clock_period = periods.back();
  const auto finite = [](float v) { return std::isfinite(v); };
  if (report.endpoints != 0 && finite(report.wns_ps)) {
    result.wns = report.wns_ps;
    result.tns = report.tns_ps;
  }
  float hold_wns = std::numeric_limits<float>::infinity();
  float delay = 0;
  for (const auto pin : engine_->endpoint_pins()) {
    const auto hold = engine_->hold_slack(pin);
    hold_wns = std::min(hold_wns, hold);
    if (finite(hold) && hold < 0) {
      ++result.hold_violations;
      result.hold_tns += hold;
    }
    for (size_t k = 0; k < C; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        if (finite(engine_->arrival(pin, k, t))) {
          delay = std::max(delay, engine_->arrival(pin, k, t));
        }
      }
    }
  }
  if (finite(hold_wns)) {
    result.hold_wns = hold_wns;
  }
  result.delay = delay;
  for (uint32_t cell = 0; cell < netlist.cells(); ++cell) {
    result.area += types.type(netlist.type_of(cell)).area;
  }
  result.violations = static_cast<unsigned>(report.slew_violations + report.capacitance_violations + report.fanout_violations);
  result.electrical_excess = report.electrical_excess;
  result.electrical_pin_feedback = true;

  absl::flat_hash_map<uint32_t, std::pair<unsigned, double>> electrical;
  for (const auto& e : engine_->electrical_pins()) {
    electrical.emplace(e.pin, std::pair{unsigned(e.count), double(e.excess)});
  }
  auto& dense = result.make_detailed();
  dense.layout = mapping_.layout;
  dense.values.resize(mapping_.layout_pin.size());
  for (size_t i = 0; i < dense.values.size(); ++i) {
    const auto pin = mapping_.layout_pin[i];
    if (pin == no_index) {
      continue;
    }
    auto& value = dense.values[i];
    if (const auto it = electrical.find(pin); it != electrical.end()) {
      value.violations = it->second.first;
      value.electrical_excess = it->second.second;
    }
    float arrival = -std::numeric_limits<float>::infinity(), slew = arrival;
    for (size_t k = 0; k < C; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        arrival = std::max(arrival, engine_->arrival(pin, k, t));
        if (finite(engine_->arrival(pin, k, t))) {
          slew = std::max(slew, engine_->slew(pin, k, t));
        }
      }
    }
    if (finite(arrival)) {
      value.arrival = arrival;
      value.slew = slew;
    }
    float required = std::numeric_limits<float>::infinity();
    for (size_t k = 0; k < C; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        if (finite(engine_->arrival(pin, k, t))) {
          required = std::min(required, engine_->required(pin, k, t));
        }
      }
    }
    if (finite(required)) {
      value.required = required;
    }
    uint32_t group = 0;
    if (const auto slack = engine_->slack(pin, group); finite(slack)) {
      value.slack = slack;
      value.period = periods[group];
    }
    if (const auto hold = engine_->hold_slack(pin); finite(hold)) {
      value.hold_slack = hold;
    }
    const auto cell = netlist.cell_of(pin);
    const auto type = netlist.type_of(cell);
    const auto local = netlist.local_of(pin);
    if (const auto net = netlist.net_of(pin); net != no_index && (netlist.is_driver(pin))) {
      float load = 0;
      for (size_t k = 0; k < C; ++k) {
        load = std::max(load, engine_->net_load_ff(net, k));
      }
      value.load_ff = load;
    }
    if (type == Cell_types::output_port_type) {
      value.capacitance_ff = engine_->output_load_ff(cell);
    } else if (const float cap = std::max(types.pin_cap(type, local, 0, 0), types.pin_cap(type, local, 0, 1)); cap > 0) {
      value.capacitance_ff = cap;
    }
    value.criticality = engine_->criticality(pin);
    value.clock = engine_->clock_network(pin) || netlist.pin_type(pin).clock;
    if (netlist.pin_type(pin).clock && engine_->clock_network(pin)) {
      const auto& kind = types.type(type);
      if ((kind.sequential || kind.memory) && !kind.clock_gate && !netlist.gating_storage(cell)) {
        const auto source = &engine_->clock_at(pin) - clocks.data();
        bindings->push_back({dense.layout->labels[i], sources[source], kind.falling_clock != engine_->clock_inverted(pin)});
      }
    }
  }
  result.clocks = std::move(bindings);
  // Share the pin lookup between the absolute slack and period traces.
  if (result.wns) {
    absl::flat_hash_map<uint32_t, size_t> label_of;
    const auto labels = [&](const std::vector<Path_point>& points, std::vector<std::string>& path) {
      if (points.empty()) {
        return;
      }
      if (label_of.empty()) {
        label_of.reserve(mapping_.layout_pin.size());
        for (size_t i = 0; i < mapping_.layout_pin.size(); ++i) {
          label_of.emplace(mapping_.layout_pin[i], i);
        }
      }
      for (const auto& point : points) {
        if (const auto it = label_of.find(point.pin); it != label_of.end()) {
          path.push_back(mapping_.layout->labels[it->second].str());
        }
      }
    };
    labels(engine_->worst_path(), result.path);
    if (rc_ && rc_->stage == physical::Parasitics::Stage::detailed_route && !engine_->constraints().common_full_cycle_period()) {
      Engine::Period_limit check;
      (void)engine_->needed_periods(nullptr, false, &check);
      if (check.needed_ps > 0 && finite(check.needed_ps)) {
        result.period_limit = livehd::timing::Feedback::Period_limit{check.needed_ps, check.target_ps, {}};
        labels(check.path, result.period_limit->path);
      }
    }
  }
  ++stats_.evaluations;
  stats_.feedback_seconds += since(feedback_start);
  return result;
}

}  // namespace livehd::timing::fast

namespace livehd::timing::fast {

class Physical_ranker::Whatif_impl final : public livehd::timing::Whatif {
public:
  explicit Whatif_impl(Physical_ranker& owner) : o_(owner) {}

  [[nodiscard]] size_t mark() const override {
    engine().defer_required(true);  // a refused trial asks for no required time
    return engine().mark();
  }
  void rollback(size_t to) override {
    engine().rollback(to);
    while (!rc_log_.empty() && rc_log_.back().mark >= to) {
      auto& entry = rc_log_.back();
      if (entry.had) {
        edited_rc_[entry.driver] = std::move(entry.net);
      } else {
        edited_rc_.erase(entry.driver);
      }
      rc_log_.pop_back();
    }
    while (!added_log_.empty() && added_log_.back().first >= to) {
      o_.added_names_.erase(o_.added_cells_.at(added_log_.back().second));
      o_.added_cells_.erase(added_log_.back().second);
      added_log_.pop_back();
    }
  }
  std::string frozen_checkpoint() const override {
    if (!o_.bound_ || !o_.names_ || !added_log_.empty() || !rc_log_.empty()) {
      return {};
    }
    const auto& net = *o_.bound_->netlist;
    std::vector<std::string> names(net.cells());
    std::vector<uint32_t> types;
    for (uint32_t c = 0; c < net.cells(); ++c) {
      const auto t = net.type_of(c);
      types.push_back(t);
      if (t != Cell_types::input_port_type && t != Cell_types::output_port_type) {
        names[c] = o_.bound_->name(c);
      }
    }
    for (const auto& port : net.ports()) {
      names[port.cell] = port.name;
    }
    std::vector<std::pair<uint32_t, uint32_t>> links;
    for (uint32_t n = 0; n < net.nets(); ++n) {
      for (const auto sink : net.sinks_of(n)) {
        links.emplace_back(net.driver_of(n), sink);
      }
    }
    const auto& pins = o_.mapping_.layout->labels;
    const std::vector<std::string> labels(pins.begin(), pins.end());
    binary_message::Encoder a;
    binary_message::put(a, o_.liberty_->texts, o_.options_.corner_names, o_.options_.engine, names, types, links, engine().constraints(), engine().wire(),
                        labels, o_.mapping_.layout_pin);
    // Existing checkpoints end at layout_pin and contain ideal clocks only.
    std::vector<uint32_t> propagated;
    const auto& clocks = engine().constraints().clocks;
    for (uint32_t i = 0; i < clocks.size(); ++i) {
      if (clocks[i].propagated) {
        propagated.push_back(i);
      }
    }
    std::vector<std::pair<uint32_t, std::pair<std::string, float>>> output_holds;
    const auto& outputs = engine().constraints().outputs;
    for (uint32_t i = 0; i < outputs.size(); ++i) {
      if (outputs[i].min_delay_ps) {
        output_holds.emplace_back(i, std::pair{outputs[i].min_clock, *outputs[i].min_delay_ps});
      }
    }
    std::vector<std::pair<uint32_t, uint32_t>> masters;
    for (uint32_t i = 0; i < clocks.size(); ++i) {
      if (clocks[i].master != no_index) {
        masters.emplace_back(i, clocks[i].master);
      }
    }
    const auto& derates = engine().constraints().clock_derates;
    const bool has_derates = derates != Clock_derates{};
    const auto& latencies = engine().constraints().sink_latencies;
    const auto& targets = o_.options_.engine.critical_targets;
    const auto& cases = engine().constraints().cases;
    const auto& falling_clocks = engine().constraints().falling_clocks;
    const auto& register_groups = engine().constraints().register_groups;
    // Missing graph cells cannot be rediscovered from the frozen numeric netlist.
    // Append coverage after the existing optional fields so older checkpoints still load.
    const auto& fixed_setup = engine().constraints().fixed_setup;
    std::vector<std::pair<uint32_t, std::array<float, 4>>> edge_delays;
    const auto& inputs = engine().constraints().inputs;
    for (uint32_t i = 0; i < inputs.size(); ++i) {
      if (inputs[i].edge_delays_ps) {
        edge_delays.emplace_back(i, *inputs[i].edge_delays_ps);
      }
    }
    // A memory boundary also uses port cells. Preserve that distinction when
    // rebuilding the endpoint families from the frozen numeric netlist.
    std::map<uint32_t, uint32_t> internal_ports;
    for (const auto& port : net.ports()) {
      if (port.internal) {
        internal_ports.emplace(port.cell, port.clock);
      }
    }
    // The delays of the ports include the latency of their clock, so the registers need it too.
    const bool has_latencies = std::ranges::any_of(clocks, [](const Clock& clock) {
      return clock.source_latency != decltype(clock.source_latency){} || clock.network_latency != decltype(clock.network_latency){}
             || clock.source_given != decltype(clock.source_given){};
    });
    const auto& approximated = engine().constraints().approximated;
    auto model = o_.types_.model();
    const bool write_model = model != Timing_model{};
    const bool write_latencies = has_latencies || !approximated.empty() || write_model;
    const bool write_trees = write_latencies || !engine().wire().net_virtual.empty();
    const bool write_ports = write_trees || !edge_delays.empty() || !internal_ports.empty();
    const bool write_coverage = !o_.bound_->mapping_complete() || !fixed_setup.empty() || write_ports;
    const bool write_edges = write_coverage || !engine().constraints().nominal_edges_ps.empty();
    const bool write_groups = write_edges || !register_groups.empty();
    const bool write_phases = !falling_clocks.empty() || write_groups;
    const bool write_policy = write_phases || targets.has_value() || !cases.empty() || !net.constants().empty();
    if (write_policy || !propagated.empty() || !output_holds.empty() || has_derates || !masters.empty() || !latencies.empty()) {
      binary_message::put(a, propagated);
    }
    if (write_policy || !output_holds.empty() || has_derates || !masters.empty() || !latencies.empty()) {
      binary_message::put(a, output_holds);
    }
    if (write_policy || has_derates || !masters.empty() || !latencies.empty()) {
      binary_message::put(a, derates.cell, derates.net);
    }
    if (write_policy || !masters.empty() || !latencies.empty()) {
      binary_message::put(a, masters);
    }
    if (write_policy || !latencies.empty()) {
      binary_message::put(a, latencies);
    }
    if (write_policy) {
      std::vector<uint8_t> editable(net.cells());
      for (uint32_t cell = 0; cell < net.cells(); ++cell) {
        editable[cell] = o_.bound_->target_editable(cell, targets && targets->size_explicit_cells);
      }
      binary_message::put(a, targets, editable);
    }
    if (write_phases || !cases.empty() || !net.constants().empty()) {
      binary_message::put(a, cases);
      if (write_phases || !net.constants().empty()) {
        binary_message::put(a, net.constants());
        if (write_phases) {
          binary_message::put(a, falling_clocks);
        }
        if (write_groups) {
          binary_message::put(a, register_groups);
        }
        if (write_edges) {
          binary_message::put(a, engine().constraints().nominal_edges_ps);
        }
        if (write_coverage) {
          const auto& bound = *o_.bound_;
          binary_message::put(a, bound.unsupported, bound.memory_nodes, bound.undriven_sinks, bound.unmapped_nodes, bound.opaque_cells);
        }
        if (!fixed_setup.empty() || write_ports) {
          binary_message::put(a, fixed_setup);
        }
        if (write_ports) {
          binary_message::put(a, edge_delays, internal_ports);
        }
        if (write_trees) {
          tree_fields(a, const_cast<Wire_model&>(engine().wire()));
        }
        if (write_latencies) {
          for (const auto& clock : clocks) {
            binary_message::put(a, clock.source_latency, clock.network_latency, clock.source_given);
          }
          binary_message::put(a, approximated);
        }
        if (write_model) {
          model_fields(a, model, const_cast<Wire_model&>(engine().wire()));
        }
      }
    }
    return std::move(a.bytes);
  }
  void resize(const std::string& instance, const std::string& master) override {
    auto& e = engine();
    const auto cell = cell_of(instance);
    const auto type = type_of(master);
    const Engine::Edit_group group(e);  // the cell and the wires to it are one change: the next query times them at once
    e.resize_cell(cell, type);
    // The wire delay of a net depends on the capacitance of the pins it ends on: solve the nets of the new cell's
    // input pins again.
    const auto& netlist = *o_.bound_->netlist;
    const auto first = netlist.first_pin(cell);
    for (uint32_t local = 0; local < o_.types_.type(netlist.type_of(cell)).pin_count; ++local) {
      const auto pin = first + local;
      if (netlist.pin_type(pin).direction == Direction::input && netlist.net_of(pin) != no_index) {
        refresh_wire(netlist.net_of(pin));
      }
    }
  }
  void add_cell(const std::string& instance, const std::string& master) override {
    const auto type = type_of(master);
    auto& e = engine();
    // The side tables need only the undo offset. A mark would propagate
    // the preceding edits before the new cells have even been wired up.
    const Engine::Edit_group group(e);
    const auto at = e.journaled();
    const auto cell = e.add_cell(type);
    o_.added_cells_[instance] = cell;
    o_.added_names_[cell] = instance;
    added_log_.emplace_back(at, instance);
  }
  void set_net(const physical::Rc_net& net) override {
    auto& e = engine();
    const auto& netlist = *o_.bound_->netlist;
    const size_t C = netlist.types().corners();
    const auto driver = o_.resolve_label(net.driver);
    if (driver == no_index) {
      throw std::invalid_argument("what-if net driver is not in the timing netlist: " + net.driver.str());
    }
    std::vector<uint32_t> pins(net.nodes.size(), no_index), sinks;
    uint32_t root = 0;
    for (uint32_t i = 0; i < net.nodes.size(); ++i) {
      if (net.nodes[i].pin.empty()) {
        continue;
      }
      pins[i] = o_.resolve_label(net.nodes[i].pin);
      if (pins[i] == no_index) {
        throw std::invalid_argument("what-if net pin is not in the timing netlist: " + net.nodes[i].pin.str());
      }
      if (pins[i] == driver) {
        root = i;
      } else {
        sinks.push_back(pins[i]);
      }
    }
    Net_solver::Solved solved;
    if (!o_.solver_.solve(*o_.bound_->netlist, net, pins, root, driver, solved)) {
      throw std::invalid_argument("what-if net is not an RC tree");
    }
    std::vector<float> delay, slew, spread;
    for (uint32_t i = 0; i < net.nodes.size(); ++i) {
      if (pins[i] == no_index || pins[i] == driver) {
        continue;
      }
      add_sink(solved, i, C, delay, slew, spread);
    }
    // Several nets of one change are timed together, and a bypass disconnects the leaf and then reattaches its sinks.
    // So this does not settle the nets before: the next timing query or public mark does it for the complete edit.
    const Engine::Edit_group group(e);
    const auto at = e.journaled();
    e.set_net(driver, sinks, solved.cap, delay, slew, {}, {solved.near, solved.far_res, spread});
    const auto it = edited_rc_.find(driver);
    rc_log_.push_back({at, driver, it != edited_rc_.end(), it != edited_rc_.end() ? it->second : physical::Rc_net{}});
    edited_rc_[driver] = net;
  }

  void group_edits(bool on) override { engine().group_edits(on); }
  void replan_trees(bool on) override { engine().replan_edited_trees(on); }
  [[nodiscard]] uint64_t work() const override { return engine().edit_work(); }

  double wns() override { return finite_or(engine().wns(), 0.0); }
  double tns() override { return engine().tns(); }
  double critical_path() override { return engine().critical_path_ps(); }
  Pin_timing pin(const std::string& label) override {
    Pin_timing out;
    const auto p = o_.resolve_label(Pin_label(label));
    if (p == no_index) {
      return out;
    }
    auto& e = engine();
    const size_t C = o_.bound_->netlist->types().corners();
    if (const auto slack = e.settled_slack(p); std::isfinite(slack)) {
      out.slack = slack;
    }
    if (const auto hold = e.settled_hold_slack(p); std::isfinite(hold)) {
      out.hold_slack = hold;
    }
    float arrival = -std::numeric_limits<float>::infinity(), slew = arrival, required = std::numeric_limits<float>::infinity();
    for (size_t k = 0; k < C; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        if (std::isfinite(e.arrival(p, k, t))) {
          arrival = std::max(arrival, e.arrival(p, k, t));
          slew = std::max(slew, e.slew(p, k, t));
          required = std::min(required, e.required(p, k, t));
        }
      }
    }
    if (std::isfinite(arrival)) {
      out.arrival = arrival;
      out.slew = slew;
    }
    if (std::isfinite(required)) {
      out.required = required;
    }
    return out;
  }
  std::optional<double> setup_slack(const std::string& label) override {
    const auto p = o_.resolve_label(Pin_label(label));
    const auto slack = p == no_index ? std::numeric_limits<float>::infinity() : engine().settled_slack(p);
    return std::isfinite(slack) ? std::optional<double>(slack) : std::nullopt;
  }
  std::optional<double> load(const std::string& driver) override {
    const auto p = o_.resolve_label(Pin_label(driver));
    if (p == no_index) {
      return std::nullopt;
    }
    auto& e = engine();
    const auto net = o_.bound_->netlist->net_of(p);
    if (net == no_index) {
      return std::nullopt;
    }
    e.settle();
    float load = 0;
    for (size_t k = 0; k < o_.bound_->netlist->types().corners(); ++k) {
      load = std::max(load, e.net_load_ff(net, k));
    }
    return load;
  }
  std::vector<std::pair<std::string, double>> failing_endpoints(double below_ps) override {
    std::vector<std::pair<std::string, double>> out;
    for (const auto& [pin, slack] : engine().failing_endpoints(static_cast<float>(below_ps))) {
      out.emplace_back(label_of(pin), slack);
    }
    return out;
  }
  double tns_below(double limit_ps) override { return engine().tns_below(static_cast<float>(limit_ps)); }
  std::vector<std::string> setup_path(const std::string& endpoint) override {
    std::vector<std::string> path;
    if (const auto end = o_.resolve_label(Pin_label(endpoint)); end != no_index) {
      engine().settle();
      for (const auto& point : engine().worst_path(end)) {
        path.push_back(label_of(point.pin));
      }
    }
    return path;
  }
  Setup_analysis setup_analysis() override {
    Setup_analysis out;
    out.engine = "fast";
    const auto& constraints = engine().constraints();
    out.constraint_issues = constraints.unsupported;
    out.constraint_issues.insert(out.constraint_issues.end(), constraints.approximated.begin(), constraints.approximated.end());
    for (size_t i = 0; i < o_.types_.corners(); ++i) {
      if ((o_.options_.engine.setup_corners >> i) & 1u) {
        out.corners.push_back(o_.types_.corner_name(i));
      }
    }
    for (const auto& clock : constraints.clocks) {
      out.periods_ps.emplace(clock.name, clock.period_ps);
    }
    out.full_cycle = constraints.single_full_cycle_period().has_value() && o_.bound_->mapping_complete() && engine().report().unsupported.empty();
    return out;
  }
  bool visit_setup_paths(const Setup_visitor& visit) override {
    auto& e = engine();
    e.settle();
    std::unordered_map<uint32_t, std::string> labels;
    auto label = [&](uint32_t pin) -> const std::string& {
      auto [it, added] = labels.try_emplace(pin);
      if (added) {
        it->second = label_of(pin);
      }
      return it->second;
    };
    for (const auto& [pin, slack] : e.failing_endpoints(std::numeric_limits<float>::infinity())) {
      std::vector<std::string> path;
      if (e.endpoint_path_covers_worst(pin)) {
        for (const auto& point : e.worst_path(pin)) {
          path.push_back(label(point.pin));
        }
      }
      visit(label(pin), slack, e.endpoint_clock(pin), path);
    }
    return true;
  }
  std::pair<unsigned, double> electrical(const std::vector<std::string>& labels) override {
    unsigned violations = 0;
    double excess = 0;
    for (const auto& label : labels) {
      if (const auto p = o_.resolve_label(Pin_label(label)); p != no_index) {
        // A local tree trial can roll back after this check. Settle
        // through each queried pin and leave the downstream cone lazy.
        const auto e = engine().trial_electrical(p);
        violations += e.count;
        excess += e.excess;
      }
    }
    return {violations, excess};
  }
  std::optional<std::pair<double, double>> arc(const std::string& master, const std::string& from, const std::string& to, double slew_ps,
                                               double load_ff) override {
    const auto& types = o_.types_;
    const auto type = types.find(master);
    if (type == no_index) {
      return std::nullopt;
    }
    const auto a = types.find_pin(type, from), b = types.find_pin(type, to);
    if (a == no_index || b == no_index) {
      return std::nullopt;
    }
    std::optional<std::pair<double, double>> worst;
    for (const auto& arc : types.arcs(type)) {
      if (arc.kind != Arc_kind::combinational || arc.from != a || arc.to != b) {
        continue;
      }
      for (unsigned out = 0; out < 2; ++out) {
        const auto delay_table = types.table(arc, 0, 0, out), slew_table = types.table(arc, 0, 1, out);
        if (delay_table == no_index) {
          continue;
        }
        const Query query{static_cast<float>(slew_ps), static_cast<float>(load_ff), 0.f, 0.f};
        const double delay = types.lookup(delay_table, query);
        const double slew = slew_table == no_index ? 0.0 : std::max(0.f, types.lookup(slew_table, query));
        if (!worst) {
          worst = {delay, slew};
        } else {
          worst = {std::max(worst->first, delay), std::max(worst->second, slew)};
        }
      }
    }
    return worst;
  }
  std::optional<double> pin_capacitance(const std::string& master, const std::string& pin) override {
    const auto& types = o_.types_;
    const auto type = types.find(master);
    if (type == no_index) {
      return std::nullopt;
    }
    const auto local = types.find_pin(type, pin);
    if (local == no_index) {
      return std::nullopt;
    }
    return std::max(types.pin_cap(type, local, 0, 0), types.pin_cap(type, local, 0, 1));
  }
  double clock_period() override {
    double best = 0;
    for (const auto& clock : o_.constraints_.clocks) {
      best = best == 0 ? clock.period_ps : std::min<double>(best, clock.period_ps);
    }
    return best;
  }

private:
  static double finite_or(float v, double fallback) { return std::isfinite(v) ? v : fallback; }
  Engine& engine() const {
    if (!o_.engine_) {
      throw std::logic_error("what-if edits need an evaluation first");
    }
    return *o_.engine_;
  }
  uint32_t cell_of(const std::string& instance) const {
    if (const auto it = o_.added_cells_.find(instance); it != o_.added_cells_.end()) {
      return it->second;
    }
    const auto cell = o_.names_ ? o_.names_->cell(instance) : no_index;
    if (cell == no_index) {
      throw std::invalid_argument("what-if instance is not in the timing netlist: " + instance);
    }
    return cell;
  }
  uint32_t type_of(const std::string& master) const {
    const auto type = o_.types_.find(master);
    if (type == no_index) {
      throw std::invalid_argument("what-if master has no Liberty model: " + master);
    }
    return type;
  }
  std::string label_of(uint32_t pin) const {
    const auto& netlist = *o_.bound_->netlist;
    const auto cell = netlist.cell_of(pin);
    const auto type = netlist.type_of(cell);
    if (type == Cell_types::input_port_type || type == Cell_types::output_port_type) {
      if (!o_.frozen_names_.empty()) {
        return o_.frozen_names_.at(cell);
      }
      for (const auto& port : netlist.ports()) {
        if (port.cell == cell) {
          return port.name;
        }
      }
    }
    std::string name;
    if (const auto it = o_.added_names_.find(cell); it != o_.added_names_.end()) {
      name = it->second;
    } else if (!o_.frozen_names_.empty()) {
      name = o_.frozen_names_[cell];
    } else {
      name = std::string(o_.bound_->name(cell));
    }
    return name + ":" + netlist.pin_type(pin).name;
  }

  // The solution at a node, for the next sink of an edit.
  static void add_sink(const Net_solver::Solved& solved, uint32_t node, size_t corners, std::vector<float>& delay, std::vector<float>& slew,
                       std::vector<float>& spread) {
    const auto add = [&](const std::vector<float>& from, std::vector<float>& to) {
      if (!from.empty()) {
        to.insert(to.end(), from.begin() + static_cast<ptrdiff_t>(node * corners), from.begin() + static_cast<ptrdiff_t>((node + 1) * corners));
      }
    };
    add(solved.delay, delay);
    add(solved.slew, slew);
    add(solved.spread, spread);
  }
  // Solve the wire of a net again with the pin capacitances it has now, from the RC it was last given.
  void refresh_wire(uint32_t net) {
    const auto& netlist = *o_.bound_->netlist;
    const size_t C = netlist.types().corners();
    const auto driver = netlist.driver_of(net);
    const physical::Rc_net* rc = nullptr;
    std::vector<uint32_t> pins;
    uint32_t root = 0;
    if (const auto it = edited_rc_.find(driver); it != edited_rc_.end()) {
      rc = &it->second;
      for (const auto& node : rc->nodes) {
        pins.push_back(node.pin.empty() ? no_index : o_.resolve_label(node.pin));
      }
    } else {
      if (by_driver_generation_ != o_.mapping_generation_) {
        by_driver_.clear();
        for (uint32_t n = 0; n < o_.mapping_.net_driver.size(); ++n) {
          if (o_.mapping_.net_driver[n] != no_index) {
            by_driver_[o_.mapping_.net_driver[n]] = n;
          }
        }
        by_driver_generation_ = o_.mapping_generation_;
      }
      const auto base = by_driver_.find(driver);
      if (base == by_driver_.end() || !o_.rc_) {
        return;
      }
      rc = &o_.rc_->nets[base->second];
      const auto first = o_.mapping_.net_start[base->second];
      pins.assign(o_.mapping_.pin.begin() + first, o_.mapping_.pin.begin() + first + rc->nodes.size());
    }
    for (uint32_t i = 0; i < pins.size(); ++i) {
      if (pins[i] == driver) {
        root = i;
      }
    }
    Net_solver::Solved solved;
    if (!o_.solver_.solve(*o_.bound_->netlist, *rc, pins, root, driver, solved)) {
      return;
    }
    std::vector<uint32_t> sinks;
    std::vector<float> delay, slew, spread;
    for (uint32_t i = 0; i < pins.size(); ++i) {
      if (pins[i] == no_index || pins[i] == driver || netlist.net_of(pins[i]) != net) {
        continue;
      }
      sinks.push_back(pins[i]);
      add_sink(solved, i, C, delay, slew, spread);
    }
    engine().set_net_wire(net, solved.cap, sinks, delay, slew, {}, {solved.near, solved.far_res, spread});
  }

  struct Rc_log {
    size_t mark;
    uint32_t driver;
    bool had;
    physical::Rc_net net;
  };
  Physical_ranker& o_;
  std::vector<std::pair<size_t, std::string>> added_log_;
  std::unordered_map<uint32_t, physical::Rc_net> edited_rc_;  // by driver pin, the RC a what-if set
  std::vector<Rc_log> rc_log_;
  std::unordered_map<uint32_t, uint32_t> by_driver_;  // driver pin -> net of the evaluated RC snapshot
  size_t by_driver_generation_ = ~size_t{0};
};

std::shared_ptr<const Physical_ranker::Liberty> Physical_ranker::read_liberty(Options& options) {
  if (options.liberty_texts.empty()) {
    throw std::invalid_argument("Physical_ranker needs at least one Liberty corner");
  }
  std::vector<liberty::timing::Library> libraries;
  for (const auto& text : options.liberty_texts) {
    libraries.push_back(liberty::timing::parse(text));
  }
  std::vector<const liberty::timing::Library*> pointers;
  for (const auto& library : libraries) {
    pointers.push_back(&library);
  }
  std::vector<std::string> names = options.corner_names;
  for (size_t i = names.size(); i < libraries.size(); ++i) {
    names.push_back("corner" + std::to_string(i));
  }
  const Sdc_units units{libraries.front().time_unit_ps, libraries.front().capacitance_unit_ff};
  return std::make_shared<const Liberty>(std::move(options.liberty_texts), Cell_types::build(pointers, names, options.model), units);
}

// Defined after Whatif_impl: the constructor's unwind path destroys whatif_, which needs the complete type.
Physical_ranker::Physical_ranker(Options options) : Physical_ranker(read_liberty(options), std::move(options)) {}

Physical_ranker::Physical_ranker(std::shared_ptr<const Liberty> liberty, Options&& options)
    : liberty_(std::move(liberty)), types_(liberty_->types), options_(std::move(options)) {
  options_.engine.true_slack_in_rank = true;  // the placer's consumers read the slack's sign and size
}

std::unique_ptr<Physical_ranker> Physical_ranker::twin() const {
  std::unique_ptr<Physical_ranker> other(new Physical_ranker(liberty_, Options(options_)));
  other->trace_worst_setup_ = trace_worst_setup_;
  other->copy_virtual_model(*this);
  other->set_si(si_couplings_, si_options_);
  return other;
}

std::unique_ptr<Physical_ranker> Physical_ranker::from_frozen_checkpoint(std::string_view bytes) {
  auto owner = read_checkpoint(bytes, {});
  // The cells need the settings that a checkpoint has last.
  const auto model = owner->options_.model;
  return model == Timing_model{} ? std::move(owner) : read_checkpoint(bytes, model);
}

std::unique_ptr<Physical_ranker> Physical_ranker::read_checkpoint(std::string_view bytes, const Timing_model& model) {
  binary_message::Decoder reader{bytes};
  Options options;
  options.model = model;
  binary_message::fields(reader, options.liberty_texts, options.corner_names, options.engine);
  auto owner = std::make_unique<Physical_ranker>(std::move(options));
  std::vector<uint32_t> types;
  std::vector<std::pair<uint32_t, uint32_t>> links;
  Wire_model wire;
  std::vector<std::string> labels;
  auto layout = std::make_shared<Feedback::Ranking::Layout>();
  binary_message::fields(reader, owner->frozen_names_, types, links, owner->constraints_, wire, labels, owner->mapping_.layout_pin);
  layout->labels.assign(labels.begin(), labels.end());
  if (!reader.bytes.empty()) {
    std::vector<uint32_t> propagated;
    binary_message::fields(reader, propagated);
    for (const auto clock : propagated) {
      owner->constraints_.clocks.at(clock).propagated = true;
    }
  }
  if (!reader.bytes.empty()) {
    std::vector<std::pair<uint32_t, std::pair<std::string, float>>> output_holds;
    binary_message::fields(reader, output_holds);
    for (auto& [index, constraint] : output_holds) {
      auto& out = owner->constraints_.outputs.at(index);
      out.min_clock = std::move(constraint.first);
      out.min_delay_ps = constraint.second;
    }
  }
  if (!reader.bytes.empty()) {
    auto& derates = owner->constraints_.clock_derates;
    binary_message::fields(reader, derates.cell, derates.net);
  }
  if (!reader.bytes.empty()) {
    std::vector<std::pair<uint32_t, uint32_t>> masters;
    binary_message::fields(reader, masters);
    for (const auto& [child, master] : masters) {
      owner->constraints_.clocks.at(child).master = master;
    }
  }
  if (!reader.bytes.empty()) {
    binary_message::fields(reader, owner->constraints_.sink_latencies);
  }
  std::vector<uint8_t> editable;
  if (!reader.bytes.empty()) {
    binary_message::fields(reader, owner->options_.engine.critical_targets, editable);
    if (editable.size() != types.size()) {
      throw std::runtime_error("invalid frozen timing eligibility");
    }
  }
  if (!reader.bytes.empty()) {
    binary_message::fields(reader, owner->constraints_.cases);
  }
  std::map<uint32_t, bool> tied;
  if (!reader.bytes.empty()) {
    binary_message::fields(reader, tied);
  }
  if (!reader.bytes.empty()) {
    binary_message::fields(reader, owner->constraints_.falling_clocks);
  }
  if (!reader.bytes.empty()) {
    binary_message::fields(reader, owner->constraints_.register_groups);
  }
  if (!reader.bytes.empty()) {
    binary_message::fields(reader, owner->constraints_.nominal_edges_ps);
  }
  owner->bound_ = std::make_unique<Bound_graph>();
  if (!reader.bytes.empty()) {
    auto& bound = *owner->bound_;
    binary_message::fields(reader, bound.unsupported, bound.memory_nodes, bound.undriven_sinks, bound.unmapped_nodes, bound.opaque_cells);
  }
  if (!reader.bytes.empty()) {
    binary_message::fields(reader, owner->constraints_.fixed_setup);
  }
  std::map<uint32_t, uint32_t> internal_ports;
  if (!reader.bytes.empty()) {
    std::vector<std::pair<uint32_t, std::array<float, 4>>> edge_delays;
    binary_message::fields(reader, edge_delays, internal_ports);
    for (const auto& [index, delays] : edge_delays) {
      owner->constraints_.inputs.at(index).edge_delays_ps = delays;
    }
  }
  if (!reader.bytes.empty()) {
    tree_fields(reader, wire);
  }
  if (!reader.bytes.empty()) {
    for (auto& clock : owner->constraints_.clocks) {
      binary_message::fields(reader, clock.source_latency, clock.network_latency, clock.source_given);
    }
    binary_message::fields(reader, owner->constraints_.approximated);
  }
  if (!reader.bytes.empty()) {
    model_fields(reader, owner->options_.model, wire);
  }
  owner->mapping_.layout = std::move(layout);
  if (!reader.bytes.empty() || types.size() != owner->frozen_names_.size()) {
    throw std::runtime_error("invalid frozen timer checkpoint");
  }
  owner->bound_->netlist = std::make_unique<Netlist>(owner->types_);
  owner->bound_->cell_name = owner->frozen_names_;
  owner->bound_->frozen_editable = std::move(editable);
  auto& net = *owner->bound_->netlist;
  for (uint32_t c = 0; c < types.size(); ++c) {
    const auto& name = owner->frozen_names_[c];
    if (types[c] == Cell_types::input_port_type || types[c] == Cell_types::output_port_type) {
      const auto port = internal_ports.find(c);
      const bool internal = port != internal_ports.end();
      const auto clock = internal ? port->second : no_index;
      const auto id = types[c] == Cell_types::input_port_type ? net.add_input_port(name, internal, clock) : net.add_output_port(name, internal, clock);
      owner->port_index_.emplace(name, net.first_pin(id));
    } else {
      net.add_cell(types[c]);
      owner->frozen_cells_.emplace(name, c);
    }
  }
  for (const auto& [driver, sink] : links) {
    net.connect(driver, sink);
  }
  for (const auto& [pin, value] : tied) {
    net.set_constant(pin, value);
  }
  net.finalize();
  owner->bind_port_drives();
  owner->engine_ = std::make_unique<Engine>(net, owner->constraints_, owner->options_.engine);
  owner->engine_->set_wire(std::move(wire));
  owner->engine_->evaluate();
  return owner;
}

livehd::timing::Feedback Physical_ranker::evaluate_frozen(const std::vector<physical::Rc_net>& changed) {
  if (frozen_names_.empty()) {
    throw std::logic_error("missing frozen timing netlist");
  }
  if (!changed.empty()) {
    auto wire = engine_->wire();
    const auto& netlist = *bound_->netlist;
    Net_solver::Solved solved;
    for (const auto& net : changed) {
      const auto driver = resolve_label(net.driver);
      if (driver == no_index || netlist.net_of(driver) == no_index) {
        continue;
      }
      std::vector<uint32_t> pins;
      uint32_t root = 0;
      for (const auto& node : net.nodes) {
        if (node.pin == net.driver) {
          root = pins.size();
        }
        pins.push_back(node.pin.empty() ? no_index : resolve_label(node.pin));
      }
      install_net(wire, net, pins, root, driver, solved);
    }
    engine_->set_wire(std::move(wire));
    engine_->evaluate();
  }
  // The frozen owner evaluates the baseline before it forks. A control with
  // no changed RC can extract feedback from that timing state directly.
  return detailed_feedback();
}

Physical_ranker::~Physical_ranker() = default;

livehd::timing::Whatif& Physical_ranker::whatif() {
  if (!whatif_) {
    whatif_ = std::make_unique<Whatif_impl>(*this);
  }
  return *whatif_;
}

}  // namespace livehd::timing::fast
