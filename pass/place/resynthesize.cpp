// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <queue>
#include <set>
#include <stdexcept>

#include "attrs.hpp"
#include "graph_library_singleton.hpp"
#include "growth_budget.hpp"
#include "gui/gui_session.hpp"
#include "node_util.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/synth/arith.hpp"
#include "pass/synth/lnet_ops.hpp"
#include "pass/timing/critical_targets.hpp"
#include "placement_technology.hpp"
#include "power_grid.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "repair.hpp"
#include "repair_internal.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
namespace {
namespace gu = graph_util;
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;

// A user pin identifies a physical instance across scene rebuilds. Treat it as a cone boundary
// so a proved replacement cannot discard a cell the user has anchored.
void protect_pinned_instances(const Options& options, std::set<std::string>& names) {
  if (options.gui) {
    for (const auto& [name, position] : options.gui->pin_positions()) {
      names.insert(name);
    }
  }
}
using Cells = std::map<std::string, liberty::Comb_cell>;
std::string label(Node n, const std::string& pin) { return std::string(n.get_name()) + ":" + pin; }
const liberty::Comb_cell* cell(Node n, const Cells& cells) {
  const auto io = n.get_subnode_io();
  if (!io) {
    return nullptr;
  }
  const auto it = cells.find(std::string(io->get_name()));
  if (it == cells.end() || io->get_input_pin_decls().size() != it->second.inputs.size() || io->get_output_pin_decls().size() != 1) {
    return nullptr;
  }
  return &it->second;
}
struct Cut_limit : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct Cone {
  Node owner;
  synth::Lnet logic;
  synth::Cone_boundary boundary;
  std::vector<Node> nodes;
  std::vector<Pin> inputs, outputs;
};
enum class Cone_selection { full, selected_only, mffc };

Cone extract(hhds::Graph& graph, const std::string& root, const Cells& cells, const Timing_feedback& timing, const std::set<std::string>& protected_names,
             unsigned max_cells, const timing::Critical_targets* targets, Cone_selection selection) {
  std::map<std::string, Node> selected;
  const auto admit = [&](Node n, unsigned depth) {
    const auto* c = cell(n, cells);
    const auto name = std::string(n.get_name());
    if (!c || detail::keep_structure(n) || protected_names.contains(name) || selected.contains(name) || depth > 16 || selected.size() == max_cells) {
      return false;
    }
    const auto out = n.get_driver_pin(c->output);
    if (out.is_invalid() || gu::bits_of(out) != 1) {
      return false;
    }
    selected.emplace(name, n);
    return true;
  };
  const auto fanins_f = [&](Node n, const auto& add) {
    for (const auto& pin : cell(n, cells)->inputs) {
      const auto sink = n.get_sink_pin(pin);
      const auto drivers = sink.get_driver_pins();
      if (drivers.size() != 1) {
        throw std::runtime_error("cone input is not singly driven");
      }
      if (!drivers.front().is_const()) {
        add(drivers.front().get_master_node(), pin);
      }
    }
  };
  for (const auto n : graph.body().nodes()) {
    if (n.get_name() != root) {
      continue;
    }
    if (targets) {
      struct Entry {
        Node node;
        unsigned depth;
        float score;
        bool operator<(const Entry& other) const {
          if (score != other.score) {
            return score < other.score;
          }
          if (depth != other.depth) {
            return depth > other.depth;
          }
          return node.get_name() > other.node.get_name();
        }
      };
      std::priority_queue<Entry> queue;
      std::map<hhds::Nid, size_t> external_readers;
      queue.push({n, 0, 1});
      while (!queue.empty() && selected.size() < max_cells) {
        const auto next = queue.top();
        queue.pop();
        if (!admit(next.node, next.depth)) {
          continue;
        }
        fanins_f(next.node, [&](Node input, const std::string& pin) {
          const auto* target = targets->find(input.get_name());
          if (selection == Cone_selection::mffc) {
            const auto* upstream = cell(input, cells);
            if (!upstream) {
              return;
            }
            auto [it, fresh] = external_readers.try_emplace(input.get_debug_nid(), 0);
            if (fresh) {
              it->second = input.get_driver_pin(upstream->output).out_edges().size();
            }
            if (it->second == 0 || --it->second != 0) {
              return;
            }
          }
          if (target || selection != Cone_selection::selected_only) {
            const auto* feedback = timing.find_label(label(next.node, pin));
            const float branch = feedback ? feedback->criticality : -1.f;
            queue.push({input, next.depth + 1, target && branch >= 0 ? std::min(target->score, branch) : -1.f});
          }
        });
      }
    } else {
      const auto visit = [&](auto&& self, Node node, unsigned depth) -> void {
        if (admit(node, depth)) {
          fanins_f(node, [&](Node input, const std::string&) { self(self, input, depth + 1); });
        }
      };
      visit(visit, n, 0);
    }
    break;
  }
  if (selected.empty()) {
    throw std::runtime_error("critical root is fixed, protected or not scalar combinational logic");
  }
  Cone cone;
  cone.owner = selected.at(root);
  std::map<uint64_t, synth::Lid> values;
  std::map<uint64_t, size_t> input_indices;
  std::set<uint64_t> busy;
  const auto build = [&](auto&& self, Pin driver, const std::string& sink) -> synth::Lid {
    if (driver.is_const()) {
      const auto& c = gu::const_of(driver);
      if (c.unknown_bit_test(0)) {
        throw std::runtime_error("unknown cone constant");
      }
      return cone.logic.add_constant(c.bit_test(0));
    }
    if (gu::bits_of(driver) != 1) {
      throw std::runtime_error("cone boundary is not scalar");
    }
    const auto id = driver.get_debug_pid();
    auto n = driver.get_master_node();
    if (!selected.contains(std::string(n.get_name()))) {
      const auto it = timing.find_label(sink);
      if (it == nullptr || !it->arrival || !it->slew || it->clock) {
        throw std::runtime_error("missing data-pin arrival/slew at cut input: " + sink);
      }
      const auto& p = *it;
      size_t index;
      if (const auto found = input_indices.find(id); found != input_indices.end()) {
        index = found->second;
      } else {
        index = cone.inputs.size();
        if (index == 12) {
          throw Cut_limit("cone exceeds 12 independent inputs");
        }
        input_indices.emplace(id, index);
        cone.inputs.push_back(driver);
        cone.boundary.inputs.push_back({});
        values.emplace(id, cone.logic.add_input("cut_" + std::to_string(index)));
      }
      auto& b = cone.boundary.inputs[index];
      if (*p.arrival < 0 || *p.slew < 0) {
        throw std::runtime_error("negative cut arrival/slew is unsupported");
      }
      b.arrival_ps = std::max(b.arrival_ps, *p.arrival * timing.time_unit_ps);
      b.slew_ps = std::max(b.slew_ps, *p.slew * timing.time_unit_ps);
      return values.at(id);
    }
    if (const auto it = values.find(id); it != values.end()) {
      return it->second;
    }
    if (!busy.insert(id).second) {
      throw std::runtime_error("combinational cycle in cut");
    }
    const auto& c = *cell(n, cells);
    if (driver != n.get_driver_pin(c.output)) {
      throw std::runtime_error("unexpected cone output");
    }
    std::vector<synth::Lid> inputs;
    for (const auto& pin : c.inputs) {
      inputs.push_back(self(self, n.get_sink_pin(pin).get_driver_pin(), label(n, pin)));
    }
    const auto value = cone.logic.add_lut(inputs, *liberty::cell_truth(c));
    values.emplace(id, value);
    busy.erase(id);
    return value;
  };
  for (const auto& [name, n] : selected) {
    cone.nodes.push_back(n);
    const auto& c = *cell(n, cells);
    auto out = n.get_driver_pin(c.output);
    bool crossing = false;
    for (const auto& e : out.out_edges()) {
      crossing |= !selected.contains(std::string(e.sink.get_master_node().get_name()));
    }
    if (!crossing) {
      continue;
    }
    if (cone.outputs.size() == 8) {
      throw Cut_limit("cone exceeds eight outputs");
    }
    const auto it = timing.find_label(label(n, c.output));
    if (it == nullptr || !it->required || !it->load_ff) {
      throw std::runtime_error("missing output required time/load");
    }
    double load = *it->load_ff;
    // Keep wire capacitance and external pins; remove the selected sink cells'
    // old pin capacitance because ABC accounts for its replacement cells.
    timing.for_each_pin([&](const auto& pin_name, const auto& pin) {
      const auto colon = pin_name.rfind(':');
      if (colon == std::string::npos || !selected.contains(pin_name.substr(0, colon)) || !pin.capacitance_ff) {
        return;
      }
      auto sink_node = selected.at(pin_name.substr(0, colon));
      const auto* sc = cell(sink_node, cells);
      const auto port = pin_name.substr(colon + 1);
      if (std::find(sc->inputs.begin(), sc->inputs.end(), port) == sc->inputs.end()) {
        return;
      }
      if (sink_node.get_sink_pin(port).get_driver_pin() == out) {
        load -= *pin.capacitance_ff;
      }
    });
    cone.outputs.push_back(out);
    cone.boundary.outputs.push_back({*it->required * timing.time_unit_ps, std::max(0.0, load)});
    cone.logic.add_output(build(build, out, {}), "out_" + std::to_string(cone.outputs.size() - 1));
  }
  if (cone.outputs.empty()) {
    throw std::runtime_error("cone has no external output");
  }
  cone.boundary.budget_ps = std::max(1.0, timing.delay * timing.time_unit_ps * 0.99);
  return cone;
}
// Complete combinational proof over independent cut inputs, including every
// reconvergent side output. Validate the provider against the actual Liberty;
// a self-reported truth table is never accepted as equivalence evidence.
unsigned prove(const Cone& cone, const synth::Cone_mapping& mapping, const Cells& cells) {
  const auto& net = mapping.netlist;
  if (!net.latches.empty() || net.cells.size() > 256 || net.sources.size() != cone.inputs.size() || net.outputs.size() != cone.outputs.size()) {
    throw std::runtime_error("invalid mapped cone boundary");
  }
  std::vector<uint64_t> functions;
  std::vector<bool> defined(net.signals.size());
  for (size_t i = 0; i < net.sources.size(); ++i) {
    const auto s = net.sources[i];
    if (s >= defined.size() || defined[s]) {
      throw std::runtime_error("invalid cone source");
    }
    defined[s] = true;
  }
  for (const auto& c : net.cells) {
    if (c.type >= mapping.cells.size() || c.output >= defined.size() || defined[c.output]) {
      throw std::runtime_error("invalid mapped cell");
    }
    const auto& type = mapping.cells.type(c.type);
    const auto it = cells.find(type.name);
    if (it == cells.end() || it->second.output != type.output || type.inputs.size() != it->second.inputs.size() || c.fanins.size() != type.inputs.size()) {
      throw std::runtime_error("unsupported replacement cell: " + type.name);
    }
    auto declared = it->second;
    auto a = declared.inputs, b = type.inputs;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    if (a != b) {
      throw std::runtime_error("replacement pin interface mismatch");
    }
    declared.inputs = type.inputs;
    const auto truth = liberty::cell_truth(declared);
    if (!truth || *truth != type.truth) {
      throw std::runtime_error("replacement function differs from Liberty");
    }
    for (const auto f : c.fanins) {
      if (f >= defined.size() || !defined[f]) {
        throw std::runtime_error("mapped cone is not topological");
      }
    }
    functions.push_back(*truth);
    defined[c.output] = true;
  }
  for (const auto out : net.outputs) {
    if (out >= defined.size() || !defined[out]) {
      throw std::runtime_error("undriven replacement output");
    }
  }
  const auto assignments = 1U << cone.inputs.size();
  for (unsigned pattern = 0; pattern < assignments; ++pattern) {
    std::vector<bool> old(cone.logic.size()), next(net.signals.size());
    for (synth::Lid id = 0; id < cone.logic.size(); ++id) {
      if (cone.logic.kind(id) == synth::Lnet::Kind::source) {
        old[id] = (pattern >> cone.logic.source_index(id)) & 1;
      } else if (cone.logic.kind(id) == synth::Lnet::Kind::constant) {
        old[id] = cone.logic.eval(id, 0);
      } else {
        unsigned p = 0;
        for (unsigned i = 0; i < cone.logic.fanin_count(id); ++i) {
          p |= unsigned(old[cone.logic.fanin(id, i)]) << i;
        }
        old[id] = cone.logic.eval(id, p);
      }
    }
    for (size_t i = 0; i < net.sources.size(); ++i) {
      next[net.sources[i]] = (pattern >> i) & 1;
    }
    for (size_t i = 0; i < net.cells.size(); ++i) {
      const auto& c = net.cells[i];
      unsigned p = 0;
      for (unsigned j = 0; j < c.fanins.size(); ++j) {
        p |= unsigned(next[c.fanins[j]]) << j;
      }
      next[c.output] = (functions[i] >> p) & 1;
    }
    for (size_t i = 0; i < net.outputs.size(); ++i) {
      if (old[cone.logic.outputs()[i].node] != next[net.outputs[i]]) {
        throw std::runtime_error("cone equivalence REFUTED");
      }
    }
  }
  return assignments;
}
// `seeds`, when given, holds one position per mapped cell; otherwise every new
// cell starts at the centre of the cells it replaces.
// Splices the mapping of a cone in place of its cells. An input may not gain loads past `max_fanout` (synth.fanout.max, 0: no cap):
// nothing builds a tree for such a net any more, so the trial fails instead.
void splice(hhds::Graph& graph, const Cone& cone, const synth::Cone_mapping& mapping, unsigned max_fanout, unsigned attempt,
            std::string_view prefix = "__place_resynth", const std::vector<std::pair<double, double>>* seeds = nullptr,
            std::set<std::string>* inserted = nullptr) {
  std::vector<size_t> loads;
  loads.reserve(cone.inputs.size());
  for (const auto& input : cone.inputs) {
    loads.push_back(input.out_edges().size());
  }
  const auto root = cone.owner;
  const auto place_attr = root.attr(attrs::place);
  Ann_place seed = place_attr.has() ? place_attr.get() : Ann_place{};
  seed.status = Ann_place::Status::PLACED;
  if (!cone.nodes.empty()) {
    seed.x = seed.y = 0;
    for (auto n : cone.nodes) {
      const auto p = n.attr(attrs::place);
      if (p.has()) {
        seed.x += p.get().x;
        seed.y += p.get().y;
      }
    }
    seed.x /= cone.nodes.size();
    seed.y /= cone.nodes.size();
  }
  const auto& net = mapping.netlist;
  std::vector<Pin> signals(net.signals.size());
  for (size_t i = 0; i < cone.inputs.size(); ++i) {
    signals[net.sources[i]] = cone.inputs[i];
  }
  std::set<std::string> names;
  for (auto n : graph.body().nodes()) {
    names.emplace(n.get_name());
  }
  unsigned serial = 0;
  for (const auto& c : net.cells) {
    const auto& type = mapping.cells.type(c.type);
    auto n = gu::create_typed_node(graph, Ntype_op::Sub);
    n.set_subnode(synth::declare_cell(*graph.get_io()->get_library(), type).io);
    std::string name;
    do {
      name = std::format("{}_{}_{}", prefix, attempt, serial++);
    } while (!names.insert(name).second);
    n.set_name(name);
    if (inserted) {
      inserted->insert(name);
    }
    if (seeds != nullptr) {
      const auto at = static_cast<size_t>(&c - net.cells.data());
      seed.x = static_cast<decltype(seed.x)>(std::llround((*seeds)[at].first));
      seed.y = static_cast<decltype(seed.y)>(std::llround((*seeds)[at].second));
    }
    n.attr(attrs::place).set(seed);
    n.attr(attrs::color).set(gu::node_color_of(root));
    if (const auto a = root.attr(hhds::attrs::srcid); a.has()) {
      n.attr(hhds::attrs::srcid).set(a.get());
    }
    gu::Placement_block::copy(root, n);
    if (const auto a = root.attr(attrs::synth_region_id); a.has()) {
      n.attr(attrs::synth_region_id).set(a.get());
    }
    for (size_t i = 0; i < c.fanins.size(); ++i) {
      n.create_sink_pin(type.inputs[i]).connect_driver(signals[c.fanins[i]]);
    }
    auto out = n.create_driver_pin(type.output);
    gu::set_bits(out, 1);
    signals[c.output] = out;
  }
  std::set<uint64_t> selected;
  for (auto n : cone.nodes) {
    selected.insert(n.get_debug_nid());
  }
  for (size_t i = 0; i < cone.outputs.size(); ++i) {
    const auto old = cone.outputs[i];
    const auto edges = gu::Edge_vec(old.out_edges().begin(), old.out_edges().end());
    for (const auto& e : edges) {
      if (selected.contains(e.sink.get_master_node().get_debug_nid())) {
        continue;
      }
      e.sink.del_sink(old);
      e.sink.connect_driver(signals[net.outputs[i]]);
    }
  }
  for (auto n : cone.nodes) {
    n.del_node();
  }
  for (size_t i = 0; max_fanout != 0 && i < cone.inputs.size(); ++i) {
    if (cone.inputs[i].out_edges().size() > std::max<size_t>(max_fanout, loads[i])) {
      throw std::runtime_error("an input of the cone would drive more loads than synth.fanout.max allows");
    }
  }
}
std::vector<std::pair<double, double>> seed_positions(const Cone& cone, const synth::Cone_mapping& mapping);
// ---- Cone restructuring planned on the incremental timer ------------------------------------
// The cones of the shared targets are cut, mapped and proved one at a time against the what-if timer of the placement:
// the new cells are added to the timer where they would be seeded, their nets get Steiner wires, and a cone is kept
// when the design slack gets better and never worse. Nothing is copied or placed while planning; the kept cones are
// cut again and spliced together by the caller, which confirms them with one full evaluation.
struct Planned_cone {
  std::string root;
  std::set<std::string> nodes;  // the cells it replaces: the cone must be the same when it is cut again
  size_t mapped = 0;            // the cells that replace them
  unsigned candidate = 0;       // provider (0), area (1), depth (2)
  double wns = 0, tns = 0;      // the design on the what-if timer with this cone and the ones before it, ps
};
struct Cone_plan {
  std::vector<Planned_cone> cones;
  unsigned roots = 0, uncut = 0, small = 0, overlapping = 0, unmapped = 0, unchanged = 0, over_budget = 0, unmodelled = 0, slower = 0;
  unsigned depth_trials = 0, depth_kept = 0, no_room = 0;
  unsigned second = 0;                                                  // of the kept cones, the ones the alternative mapping gave
  std::string unmodelled_why;                                           // what the what-if timer said of the first cone it refused
  double wns_before = 0, tns_before = 0, wns_after = 0, tns_after = 0;  // what-if, ps
};

Cone extract_mffc(hhds::Graph& graph, const std::string& root, const Cells& cells, const Timing_feedback& timing,
                  const std::set<std::string>& protected_names) {
  for (const unsigned limit : {32U, 16U, 8U, 4U}) {
    try {
      return extract(graph, root, cells, timing, protected_names, limit, timing.critical_targets.get(), Cone_selection::mffc);
    } catch (const Cut_limit&) {  // a smaller cone may fit the boundary
    }
  }
  return extract(graph, root, cells, timing, protected_names, 2, timing.critical_targets.get(), Cone_selection::mffc);
}

Cone_plan plan_cones(const Result& state, const Options& options, const Cells& cells, const Timing_feedback& timing,
                     const std::set<std::string>& protected_names, const synth::Cone_provider& provider, const synth::Cone_provider& alternative,
                     const synth::Cone_provider& depth, timing::Whatif& whatif) {
  enum class Outcome { kept, unmapped, unchanged, over_budget, unmodelled, slower };
  Cone_plan plan;
  auto& graph = *state.graph;
  const auto& technology = options.technology();
  const auto wire = options.signal_wire(technology.lef);
  // The nets and pin positions as the timer has them, kept in step with the cones that are accepted.
  std::map<std::string, std::vector<std::string>> nets;  // driver label -> sink labels
  std::map<std::string, std::string> net_of;             // sink label -> driver label
  std::map<std::string, std::pair<double, double>> position;
  if (state.parasitics) {
    for (const auto& net : state.parasitics->nets) {
      auto& sinks = nets[net.driver.str()];
      for (const auto& node : net.nodes) {
        if (!node.pin.empty() && node.pin != net.driver) {
          sinks.push_back(node.pin.str());
          net_of.emplace(node.pin.str(), net.driver.str());
        }
      }
    }
  }
  for (const auto& [pin, at] : state.pin_locations) {
    position.emplace(pin.str(), at);
  }
  const auto net_rc = [&](const std::string& driver, const std::vector<std::string>& sinks) {
    std::vector<std::pair<std::string, std::pair<double, double>>> pins;
    const auto add = [&](const std::string& pin) {
      const auto at = position.find(pin);
      if (at == position.end()) {
        throw std::runtime_error("no position for " + pin);
      }
      pins.emplace_back(pin, at->second);
    };
    add(driver);
    for (const auto& sink : sinks) {
      add(sink);
    }
    return steiner_rc(driver, pins, wire, technology.lef.dbu);
  };
  // Growth: a cone may grow the design while the budget of the placement has room, and never when it has none.
  const auto* budget = options.growth_budget.get();
  Physical_size size;
  if (budget != nullptr) {
    size = physical_size(graph, technology.lef, nullptr, {}, &budget->constants);
  }
  int64_t grown_cells = 0;
  double grown_area = 0;
  const auto admissible = [&](int64_t more_cells, double more_area) {
    const auto cells_then = grown_cells + more_cells;
    const auto area_then = grown_area + more_area;
    if (budget == nullptr || (cells_then <= 0 && area_then <= 1e-9)) {
      return true;
    }
    auto candidate = size;
    candidate.cells = static_cast<uint64_t>(std::max<int64_t>(0, static_cast<int64_t>(size.cells) + cells_then));
    candidate.area_um2 += area_then;
    return budget->allows(candidate);
  };
  const auto base = whatif.mark();
  plan.wns_before = whatif.wns();
  plan.tns_before = whatif.tns();
  double wns = plan.wns_before, tns = plan.tns_before;
  const double path_ps = whatif.critical_path();
  std::set<std::string> used;  // the cells of the accepted cones
  unsigned serial = 0;
  for (const auto& target : timing.critical_targets->cells()) {
    if (!target.violating() || !target.mffc_root) {
      continue;
    }
    const std::string root{timing.critical_targets->instance_name(target)};
    // A cell the placement added is wire repair, not mapped logic to cut at.
    if (root.starts_with("__place_")) {
      continue;
    }
    if (plan.roots == 1024) {
      break;
    }
    ++plan.roots;
    Cone cone;
    try {
      cone = extract_mffc(graph, root, cells, timing, protected_names);
    } catch (const std::exception&) {
      ++plan.uncut;
      continue;
    }
    if (cone.nodes.size() < 2 && cone.inputs.size() < 2) {
      ++plan.small;  // a buffer or an inverter: sizing, not restructuring
      continue;
    }
    std::set<std::string> names;
    bool overlap = false;
    for (auto n : cone.nodes) {
      overlap |= !names.emplace(n.get_name()).second || used.contains(std::string(n.get_name()));
    }
    for (const auto& in : cone.inputs) {
      overlap |= used.contains(std::string(in.get_master_node().get_name()));
    }
    if (overlap) {
      ++plan.overlapping;
      continue;
    }
    std::string tried;
    const auto attempt = [&](const synth::Cone_provider& mapper, bool local_budget = false) -> Outcome {
      std::optional<synth::Cone_mapping> mapping;
      try {
        mapping = mapper(cone.logic, cone.boundary, options.liberty);
        if (mapping) {
          prove(cone, *mapping, cells);
        }
      } catch (const std::exception&) {
        mapping.reset();
      }
      if (!mapping) {
        return Outcome::unmapped;
      }
      const auto& net = mapping->netlist;
      double more_area = 0;
      bool known = true;
      for (auto n : cone.nodes) {
        more_area -= cell(n, cells)->area;
      }
      for (const auto& c : net.cells) {
        const auto it = cells.find(mapping->cells.type(c.type).name);
        known = known && it != cells.end();
        more_area += known ? it->second.area : 0;
      }
      // The same cells wired the same way are nothing to try. The inputs of a cell count in any order; a cone with a
      // constant input is tried anyway.
      const auto same_structure = [&] {
        if (net.cells.size() != cone.nodes.size() || net.sources.size() != cone.inputs.size()) {
          return false;
        }
        const auto mix = [](uint64_t a, uint64_t b) { return a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2)); };
        const auto fold = [&](const std::string& name, std::vector<uint64_t>& in) {
          std::sort(in.begin(), in.end());
          uint64_t h = std::hash<std::string>{}(name);
          for (const auto x : in) {
            h = mix(h, x);
          }
          return h;
        };
        bool constant = false;
        std::map<std::string, uint64_t> seen;
        const std::function<uint64_t(Node)> old_of = [&](Node n) {
          const std::string name{n.get_name()};
          if (const auto it = seen.find(name); it != seen.end()) {
            return it->second;
          }
          const auto* c = cell(n, cells);
          std::vector<uint64_t> in;
          for (const auto& pin : c->inputs) {
            const auto driver = n.get_sink_pin(pin).get_driver_pin();
            if (driver.is_const()) {
              constant = true;
              continue;
            }
            const auto master = driver.get_master_node();
            if (names.contains(std::string(master.get_name()))) {
              in.push_back(old_of(master));
            } else {
              const auto at = std::find(cone.inputs.begin(), cone.inputs.end(), driver);
              in.push_back(mix(2, static_cast<uint64_t>(at - cone.inputs.begin())));
            }
          }
          return seen[name] = fold(c->name, in);
        };
        std::vector<uint64_t> now(net.signals.size(), 0);
        for (size_t i = 0; i < net.sources.size(); ++i) {
          now[net.sources[i]] = mix(2, i);
        }
        for (const auto& c : net.cells) {
          std::vector<uint64_t> in;
          for (const auto f : c.fanins) {
            constant = constant || f >= now.size() || now[f] == 0;
            in.push_back(f < now.size() ? now[f] : 0);
          }
          now[c.output] = fold(mapping->cells.type(c.type).name, in);
        }
        for (size_t i = 0; i < cone.outputs.size(); ++i) {
          if (net.outputs[i] >= now.size() || old_of(cone.outputs[i].get_master_node()) != now[net.outputs[i]]) {
            return false;
          }
        }
        return !constant;
      };
      if (same_structure()) {
        return Outcome::unchanged;
      }
      // A second candidate that is the first one again is not tried again.
      std::string signature;
      for (const auto& c : net.cells) {
        signature += mapping->cells.type(c.type).name;
        for (const auto f : c.fanins) {
          signature += std::format(" {}", f);
        }
        signature += std::format(">{};", c.output);
      }
      if (signature == tried) {
        return Outcome::unchanged;
      }
      tried = std::move(signature);
      if (!known) {
        return Outcome::unmodelled;
      }
      const auto more_cells = static_cast<int64_t>(net.cells.size()) - static_cast<int64_t>(cone.nodes.size());
      if (!admissible(more_cells, more_area)) {
        return Outcome::over_budget;
      }
      if (local_budget) {
        // Only spend the footprint and pin access freed by this cone.
        // When there is a route grid, enforce the budget independently in
        // each affected tile. Positions are in the same DEF DBU as net_rc.
        const auto tile = [&](std::pair<double, double> point) {
          const auto* grid = state.buffer_plan.get();
          if (!grid || grid->tile_w <= 0 || grid->tile_h <= 0 || grid->cols <= 0 || grid->rows <= 0) {
            return 0;
          }
          const auto x = std::clamp(static_cast<int>((point.first - grid->x0) / grid->tile_w), 0, grid->cols - 1);
          const auto y = std::clamp(static_cast<int>((point.second - grid->y0) / grid->tile_h), 0, grid->rows - 1);
          return y * grid->cols + x;
        };
        struct Usage {
          double area = 0;
          int64_t pins = 0;
        };
        std::map<int, Usage> added;
        for (auto old : cone.nodes) {
          const auto* type = cell(old, cells);
          const auto at = position.find(label(old, type->output));
          if (at == position.end()) {
            return Outcome::unmodelled;
          }
          auto& usage = added[tile(at->second)];
          usage.area -= type->area;
          usage.pins -= static_cast<int64_t>(1 + type->inputs.size());
        }
        const auto seeds = seed_positions(cone, *mapping);
        for (size_t i = 0; i < net.cells.size(); ++i) {
          const auto& type = mapping->cells.type(net.cells[i].type);
          auto& usage = added[tile(seeds.at(i))];
          usage.area += cells.at(type.name).area;
          usage.pins += static_cast<int64_t>(1 + type.inputs.size());
        }
        for (const auto& [index, usage] : added) {
          if (usage.area > 1e-9 || usage.pins > 0) {
            ++plan.no_room;
            return Outcome::over_budget;
          }
        }
      }
      const auto mark = whatif.mark();
      std::vector<std::string> fresh;                           // the labels this cone gave a position
      std::map<std::string, std::vector<std::string>> changed;  // the nets it changes, as they would be
      bool better = false;
      Outcome failed = Outcome::slower;
      try {
        // The pins of the cells that go away, and the net of each cut input.
        std::set<std::string> gone;
        std::vector<std::string> input(cone.inputs.size());
        for (auto n : cone.nodes) {
          for (const auto& pin : cell(n, cells)->inputs) {
            const auto driver = n.get_sink_pin(pin).get_driver_pin();
            if (driver.is_const()) {
              continue;
            }
            const auto sink = label(n, pin);
            gone.insert(sink);
            if (names.contains(std::string(driver.get_master_node().get_name()))) {
              continue;
            }
            const auto at = std::find(cone.inputs.begin(), cone.inputs.end(), driver);
            const auto found = net_of.find(sink);
            if (at == cone.inputs.end() || found == net_of.end()) {
              throw std::runtime_error("a cut input has no net");
            }
            input[static_cast<size_t>(at - cone.inputs.begin())] = found->second;
          }
        }
        std::vector<std::string> signal(net.signals.size());
        for (size_t i = 0; i < cone.inputs.size(); ++i) {
          if (input[i].empty()) {
            throw std::runtime_error("a cut input has no net");
          }
          signal[net.sources[i]] = input[i];
        }
        const auto seeds = seed_positions(cone, *mapping);
        std::vector<std::string> instance(net.cells.size());
        for (size_t i = 0; i < net.cells.size(); ++i) {
          const auto& type = mapping->cells.type(net.cells[i].type);
          instance[i] = std::format("__whatif_resynth_{}_{}", serial, i);
          whatif.add_cell(instance[i], type.name);
          signal[net.cells[i].output] = instance[i] + ":" + type.output;
          for (const auto& pin : type.inputs) {
            fresh.push_back(instance[i] + ":" + pin);
          }
          fresh.push_back(signal[net.cells[i].output]);
          for (size_t k = fresh.size() - type.inputs.size() - 1; k < fresh.size(); ++k) {
            position[fresh[k]] = seeds[i];
          }
        }
        ++serial;
        // A changed net starts from what the timer has, without the pins that go away.
        const auto edit = [&](const std::string& driver) -> std::vector<std::string>& {
          const auto [it, first] = changed.try_emplace(driver);
          if (const auto old = nets.find(driver); first && old != nets.end()) {
            for (const auto& sink : old->second) {
              if (!gone.contains(sink)) {
                it->second.push_back(sink);
              }
            }
          }
          return it->second;
        };
        std::vector<std::string> order;  // the nets, each after the nets of the cells that drive it
        for (const auto& driver : input) {
          if (!changed.contains(driver)) {
            edit(driver);
            order.push_back(driver);
          }
        }
        for (size_t i = 0; i < net.cells.size(); ++i) {
          const auto& type = mapping->cells.type(net.cells[i].type);
          for (size_t k = 0; k < net.cells[i].fanins.size(); ++k) {
            const auto& driver = signal.at(net.cells[i].fanins[k]);
            if (driver.empty()) {
              throw std::runtime_error("a mapped cell reads a signal the cone does not have");
            }
            edit(driver).push_back(instance[i] + ":" + type.inputs[k]);
          }
        }
        for (size_t i = 0; i < cone.outputs.size(); ++i) {
          const auto old_node = cone.outputs[i].get_master_node();
          const auto old = label(old_node, cell(old_node, cells)->output);
          if (net.outputs[i] >= signal.size() || signal[net.outputs[i]].empty()) {
            throw std::runtime_error("a cone output is not driven by the mapping");
          }
          auto& readers = edit(signal[net.outputs[i]]);
          if (const auto there = nets.find(old); there != nets.end()) {
            for (const auto& sink : there->second) {
              if (!gone.contains(sink)) {
                readers.push_back(sink);
              }
            }
          }
          changed.try_emplace(old);  // the old output reads nothing the design keeps
        }
        // The cells are in the order the mapping made them, fanins first: each cell has its inputs before its output.
        for (size_t i = 0; i < net.cells.size(); ++i) {
          order.push_back(signal[net.cells[i].output]);
        }
        for (const auto& driver : order) {
          whatif.set_net(net_rc(driver, changed.at(driver)));
        }
        const double wns_then = whatif.wns(), tns_then = whatif.tns();
        better = cone_pays({plan.wns_before, plan.tns_before}, {wns, tns}, {wns_then, tns_then}, path_ps);
        if (better) {
          wns = wns_then;
          tns = tns_then;
        }
      } catch (const std::exception& e) {
        failed = Outcome::unmodelled;
        if (plan.unmodelled_why.empty()) {
          plan.unmodelled_why = e.what();
        }
      }
      if (!better) {
        whatif.rollback(mark);
        for (const auto& pin : fresh) {
          position.erase(pin);
        }
        return failed;
      }
      for (auto& [driver, sinks] : changed) {
        for (const auto& sink : sinks) {
          net_of[sink] = driver;
        }
        nets[driver] = std::move(sinks);
      }
      grown_cells += more_cells;
      grown_area += more_area;
      used.insert(names.begin(), names.end());
      plan.cones.push_back({root, std::move(names), net.cells.size(), 0, wns, tns});
      return Outcome::kept;
    };
    // The delay mapping first; the second candidate (the mapping with area recovery) when that one is not kept: it
    // is the one that fits when the growth allowance is used up.
    auto outcome = attempt(provider);
    if (outcome != Outcome::kept && alternative && attempt(alternative) == Outcome::kept) {
      outcome = Outcome::kept;
      plan.cones.back().candidate = 1;
      ++plan.second;
    }
    if (outcome != Outcome::kept && depth) {
      ++plan.depth_trials;
      if (attempt(depth, true) == Outcome::kept) {
        outcome = Outcome::kept;
        plan.cones.back().candidate = 2;
        ++plan.depth_kept;
      }
    }
    switch (outcome) {
      case Outcome::kept       : break;
      case Outcome::unmapped   : ++plan.unmapped; break;
      case Outcome::unchanged  : ++plan.unchanged; break;
      case Outcome::over_budget: ++plan.over_budget; break;
      case Outcome::unmodelled : ++plan.unmodelled; break;
      case Outcome::slower     : ++plan.slower; break;
    }
  }
  plan.wns_after = wns;
  plan.tns_after = tns;
  whatif.rollback(base);  // the timer is left as the evaluation left it
  return plan;
}
}  // namespace
// The total gets better by a thousandth of the critical path delay and the worst path does not pay for it, or the worst path gets better and
// the total does not pay for it. "Does not pay" is what the confirming evaluation tolerates, a thousandth of a picosecond, counted from
// where the plan started so that the cones do not add it up.
bool cone_pays(const Setup_slack& start, const Setup_slack& now, const Setup_slack& then, double critical_path_ps) {
  constexpr double eps = 1e-3;
  const double gain = 1e-3 * critical_path_ps;
  return (then.tns > now.tns + gain && then.wns >= std::max(now.wns, start.wns) - eps)
         || (then.wns > now.wns + gain && then.tns >= std::max(now.tns, start.tns) - eps);
}
bool route_cones_pay(const Setup_slack& start, const Setup_slack& then, double critical_path_ps) {
  // Small isolated slack gains are easily lost on new pins and wires.
  // Measure the batch against both the longest path and the overall deficit.
  const double worst = then.wns - start.wns;
  const double total = then.tns - start.tns;
  const double deficit = std::max(critical_path_ps, -start.tns);
  // Two independent signs of an improvement can justify a smaller move.
  // Avoid spending a route on a few isolated TNS-only edits.
  return critical_path_ps > 0 && worst >= 0 && total >= 0
         && (worst >= .01 * critical_path_ps || total >= .01 * deficit || (worst >= .0025 * critical_path_ps && total >= .0025 * deficit));
}
Repair_result resynthesize_cones(Result initial, const Options& requested, const Evaluate& evaluate, const synth::Cone_provider& provider,
                                 std::optional<Timing_feedback> prior_timing, const Trial_admission& admit_trial, const std::string& stage,
                                 const synth::Cone_provider& alternative, const synth::Cone_provider& depth) {
  std::optional<Options> resolved_options;
  if (requested.cell_halo) {
    resolved_options = final_cell_options(requested);
  }
  const auto& options = resolved_options ? *resolved_options : requested;
  if (options.cell_halo) {
    check_placed_legality(initial, options);
  }
  if (!options.full || !provider) {
    throw std::invalid_argument("cone re-synthesis requires full placement and a provider");
  }
  const auto prior_qor = initial.qor;
  Repair_result result;
  result.placed = std::move(initial);
  const auto& technology = options.technology();
  const auto cells = detail::inventory(options, technology.lef, &result.placed.floorplan);
  const auto controls = detail::scan_special_pins(technology.cells, /*protect_reset=*/true);
  auto score = prior_timing && !prior_timing->ranking_only ? std::move(*prior_timing) : evaluate(result.placed);
  std::optional<std::string> capture_root;
  if (!options.resynth_capture.empty()) {
    for (const auto node : result.placed.graph->body().nodes()) {
      if (node.get_name() != options.resynth_capture) {
        continue;
      }
      const auto io = node.get_subnode_io();
      if (!io) {
        break;
      }
      const auto capture = [&](const auto& flops) {
        for (const auto& flop : flops) {
          if (flop.name != io->get_name()) {
            continue;
          }
          const auto pin = node.get_sink_pin(flop.d_pin);
          if (pin.is_invalid()) {
            return;
          }
          const auto source = pin.get_driver_pin();
          if (source.is_invalid()) {
            return;
          }
          const auto driver = source.get_master_node();
          if (cell(driver, cells)) {
            capture_root = driver.get_name();
          }
          return;
        }
      };
      capture(technology.cells.dffs);
      if (!capture_root) {
        capture(technology.cells.async_dffs);
      }
      break;
    }
    if (!capture_root) {
      throw std::invalid_argument("capture instance has no mapped combinational data driver: " + options.resynth_capture);
    }
  }
  rapidjson::StringBuffer trace;
  rapidjson::Writer<rapidjson::StringBuffer> w(trace);
  w.StartObject();
  w.Key("model");
  w.String("proved_critical_cone_resynthesis");
  w.Key("before_delay");
  w.Double(score.delay);
  const auto write_slacks = [&](const char* key, const Timing_feedback& feedback) {
    w.Key(key);
    w.StartObject();
    for (const auto& [metric, value] : {
             std::pair{     "wns_ps",      feedback.wns},
             {     "tns_ps",      feedback.tns},
             {"hold_wns_ps", feedback.hold_wns}
    }) {
      w.Key(metric);
      if (value && std::isfinite(*value)) {
        w.Double(*value * feedback.time_unit_ps);
      } else {
        w.Null();
      }
    }
    w.EndObject();
  };
  write_slacks("before_setup_hold", score);
  if (score.critical_targets) {
    w.Key("target_population");
    w.Uint64(score.critical_targets->population());
    w.Key("target_candidates");
    w.Uint64(score.critical_targets->candidates());
    w.Key("target_selected");
    w.Uint64(score.critical_targets->cells().size());
  }
  std::set<std::string> tried;
  unsigned attempts = 0, accepted = 0;
  // With the shared targets and an incremental timer the cones are planned on that timer, hundreds in the time of one
  // evaluation, and confirmed together by a full one.
  // At the selected route, use the previous gcell positions for the exterior.
  // Only the replacements need positions. A private trial cannot publish a
  // new frame or spend the next global solve's placement history.
  const bool routed = options.buffers_after_gr && result.placed.stable_global_route && result.placed.buffer_plan;
  const auto place_trial = [&](hhds::Graph& graph, hhds::GraphLibrary& owner, Options& trial) {
    if (routed) {
      trial.legroute = false;
      // A cone trial owns only its replacements. Rebuilding PCRS reset
      // groups here can retire clocked flops unrelated to the edit and
      // invalidate timing comparisons on the otherwise frozen frame.
      trial.runtime_policy = std::make_shared<Mutation_policy>(trial.mutation_policy());
      trial.runtime_policy->no_buffer_edits = true;
      trial.freeze_eco_exterior = !trial.route_handoff && result.placed.cells_legal;
      trial.placement_session.reset();
      trial.after_stage = {};
      trial.growth_remap = {};
      trial.persist_parasitics = false;
    }
    auto placed = place(graph, owner, trial);
    placed.gp_density_weight = result.placed.gp_density_weight;
    if (routed) {
      update_supply_pins(options.technology().lef, trial.previous->components, placed.floorplan);
      placed.macro_halos = result.placed.macro_halos;
      placed.accepted_chunk_plan = result.placed.accepted_chunk_plan;
      placed.boundary_refined = result.placed.boundary_refined;
      placed.pcrs_stats = result.placed.pcrs_stats;
    }
    return placed;
  };
  const auto keep_trial = [&](Result& placed, const Timing_feedback& next, const Options& trial) {
    if (!timing_improves(score, next)) {
      return false;
    }
    if (!routed) {
      return true;
    }
    if (!next.gained_setup(score, .0005) && next.area >= score.area) {
      w.Key("reason");
      w.String("no material setup or area gain");
      return false;
    }
    auto guides = options;
    auto& route = guides.legroute_options;
    route = real_capacity_options(route);
    route.follow(*result.placed.buffer_plan);
    route.retained_guides = result.placed.buffer_plan;
    route.retained_frame = trial.previous;
    route.keep_edge_capacity = true;
    route.buffer_drive = global_buffer_drive(options, *placed.graph, &placed.floorplan);
    route.rescue_pops = options.legroute_rescue_pops;
    route.fund_deferred_tree = !options.clock_after_gr;
    Legroute_plan_report report;
    auto plan = global_route_hints(placed.floorplan, guides, &report, next);
    if (const auto failure = legroute_failure(report, false, "real"); failure.failed) {
      w.Key("reason");
      w.String(failure.line().c_str());
      return false;
    }
    placed.buffer_plan = std::make_shared<gcell::Hints>(std::move(plan));
    placed.stable_global_route = true;
    return true;
  };
  const bool planned
      = options.resynth_mffc && options.whatif != nullptr && score.critical_targets && !capture_root && !options.mutation_policy().no_resynthesis;
  const auto admitted = [&] { return (!admit_trial || admit_trial()) && options.trial_available(); };
  if (planned && prior_timing && admitted()) {
    // The timer must hold this placement: the evaluation before this one may have been of a trial that was not kept.
    score = evaluate(result.placed);
  }
  if (planned && admitted() && score.critical_targets) {
    auto protected_names = detail::protected_buffers(*result.placed.graph, cells, controls, /*protect_reset=*/true, {}, &score);
    protect_pinned_instances(options, protected_names);
    if (!options.control_ports.empty()) {
      protected_names.merge(detail::protected_buffers(*result.placed.graph, cells, controls, true, options.control_ports));
    }
    const auto plan = plan_cones(result.placed, options, cells, score, protected_names, provider, alternative, depth, *options.whatif);
    w.Key("plan");
    w.StartObject();
    for (const auto& [key, count] : {
             std::pair{             "roots",                               plan.roots},
             {             "uncut",                               plan.uncut},
             {          "one_cell",                               plan.small},
             {       "overlapping",                         plan.overlapping},
             {          "unmapped",                            plan.unmapped},
             {         "unchanged",                           plan.unchanged},
             {"over_growth_budget",                         plan.over_budget},
             {        "unmodelled",                          plan.unmodelled},
             {        "not_faster",                              plan.slower},
             {              "kept", static_cast<unsigned>(plan.cones.size())},
             {  "kept_alternative",                              plan.second}
    }) {
      w.Key(key);
      w.Uint(count);
    }
    if (depth) {
      w.Key("depth_trials");
      w.Uint(plan.depth_trials);
      w.Key("depth_kept");
      w.Uint(plan.depth_kept);
      w.Key("depth_no_room");
      w.Uint(plan.no_room);
    }
    if (!plan.unmodelled_why.empty()) {
      w.Key("unmodelled_reason");
      w.String(plan.unmodelled_why.c_str());
    }
    for (const auto& [key, value] : {
             std::pair{"wns_before_ps", plan.wns_before},
             {"tns_before_ps", plan.tns_before},
             { "wns_after_ps",  plan.wns_after},
             { "tns_after_ps",  plan.tns_after}
    }) {
      w.Key(key);
      w.Double(value);
    }
    w.Key("cones");
    w.StartArray();
    for (const auto& cone : plan.cones) {
      w.StartObject();
      w.Key("root");
      w.String(cone.root.c_str());
      w.Key("cells");
      w.Uint64(cone.nodes.size());
      w.Key("mapped");
      w.Uint64(cone.mapped);
      w.Key("candidate");
      w.Uint(cone.candidate);
      w.Key("wns_ps");
      w.Double(cone.wns);
      w.Key("tns_ps");
      w.Double(cone.tns);
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
    const bool confirm = !routed || route_cones_pay({plan.wns_before, plan.tns_before}, {plan.wns_after, plan.tns_after}, score.critical_path_ps());
    if (!confirm && !plan.cones.empty()) {
      w.Key("skipped");
      w.String("predicted gain below route threshold");
    }
    w.Key("commits");
    w.StartArray();
    // Keep the more critical half alone when it already covers the
    // worst-path gain within timing noise. Decide from the incremental
    // trace before paying for a placement or changing any real guides.
    size_t batch = confirm ? plan.cones.size() : 0;
    if (routed && batch > 1 && plan.wns_after > plan.wns_before && plan.tns_after - plan.tns_before < -.01 * plan.tns_before) {
      const auto& half = plan.cones[batch / 2 - 1];
      if (half.wns > plan.wns_before && half.wns >= plan.wns_after - .0005 * score.critical_path_ps()) {
        batch /= 2;
      }
    }
    for (size_t count = batch; count > 0 && admitted() && options.take_repair_trial(); count = routed ? 0 : count / 2) {
      ++attempts;
      w.StartObject();
      w.Key("cones");
      w.Uint64(count);
      bool kept = false;
      try {
        hhds::GraphLibrary draft;
        auto graph = copy_with_callees(draft, *result.placed.graph);
        if (!graph) {
          throw std::runtime_error("cannot clone cone trial");
        }
        unsigned applied = 0;
        std::set<std::string> replaced;
        for (size_t k = 0; k < count; ++k) {
          try {
            const auto cone = extract_mffc(*graph, plan.cones[k].root, cells, score, protected_names);
            std::set<std::string> names;
            for (auto n : cone.nodes) {
              names.emplace(n.get_name());
            }
            if (names != plan.cones[k].nodes) {
              continue;  // an earlier cone changed what this one reads: it is not the cone that was planned
            }
            const auto mapping = (plan.cones[k].candidate == 2   ? depth
                                  : plan.cones[k].candidate == 1 ? alternative
                                                                 : provider)(cone.logic, cone.boundary, options.liberty);
            if (!mapping) {
              continue;
            }
            prove(cone, *mapping, cells);
            const auto wished = seed_positions(cone, *mapping);
            splice(*graph, cone, *mapping, options.virtual_buffer_fanout, static_cast<unsigned>(k), "__place_resynth", &wished);
            replaced.insert(names.begin(), names.end());
            ++applied;
          } catch (const std::exception&) {  // this cone stays as it was
          }
        }
        w.Key("applied");
        w.Uint(applied);
        if (applied == 0) {
          throw std::runtime_error("no planned cone could be cut again");
        }
        auto trial = options;
        trial.cache_dir.clear();
        trial.legalize_cells = true;
        trial.net_weights = result.placed.net_weights;
        trial.previous = std::make_shared<physical::Floorplan>(result.placed.floorplan);
        trial.changed_cells.clear();
        for (const auto& c : result.placed.floorplan.components) {
          if (replaced.contains(std::string(c.name.view()))) {
            trial.changed_cells.emplace_back(c.name.view());
          }
        }
        trial.output_dir = options.output_dir + "/" + stage + "/commit_" + std::to_string(attempts);
        std::filesystem::create_directories(trial.output_dir);
        trial.own_frame = options.own_frame || options.floorplan.empty();
        trial.floorplan = trial.output_dir + "/floorplan.def";
        detail::write_eco_floorplan(result.placed.floorplan, trial.floorplan);
        // A design that does not grow is admitted whatever the placement spent before.
        if (const auto* budget = options.growth_budget.get(); budget != nullptr) {
          const auto now = physical_size(*result.placed.graph, technology.lef, nullptr, {}, &budget->constants);
          const auto then = physical_size(*graph, technology.lef, nullptr, {}, &budget->constants);
          if (!budget->allows(then) && (then.charged_cells() > now.charged_cells() || budget->charged_area(then) > budget->charged_area(now) + 1e-9)) {
            throw std::runtime_error("physical cell/area growth budget exceeded");
          }
        }
        auto owner = std::make_unique<hhds::GraphLibrary>();
        auto placed = place_trial(*graph, *owner, trial);
        const auto next = evaluate(placed);
        for (const auto& [key, value] : {
                 std::pair{"before_wns_ps", score.wns ? *score.wns * score.time_unit_ps : 0.0},
                 {"before_tns_ps", score.tns ? *score.tns * score.time_unit_ps : 0.0},
                 {       "wns_ps",    next.wns ? *next.wns * next.time_unit_ps : 0.0},
                 {       "tns_ps",    next.tns ? *next.tns * next.time_unit_ps : 0.0}
        }) {
          w.Key(key);
          w.Double(value);
        }
        kept = keep_trial(placed, next, trial);
        if (!kept) {
          if (const auto* lost = score.lost_clock(next)) {
            w.Key("lost_clock_pin");
            w.String(std::string(lost->pin).c_str());
          }
          w.Key("refused");
          w.StartArray();
          for (const auto why : timing_refusals(score, next)) {
            w.String(why.data(), static_cast<rapidjson::SizeType>(why.size()));
          }
          w.EndArray();
        }
        if (kept) {
          result.placed = std::move(placed);
          result.libraries.push_back(std::move(owner));
          score = next;
          accepted += applied;
        }
      } catch (const std::exception& e) {
        w.Key("reason");
        w.String(e.what());
      }
      w.Key("accepted");
      w.Bool(kept);
      w.EndObject();
      if (kept) {
        break;
      }
    }
    w.EndArray();
  }
  w.Key("trials");
  w.StartArray();
  while (!planned && attempts < (routed ? 1u : 4u) && options.trial_available() && !options.mutation_policy().no_resynthesis) {
    if (admit_trial && !admit_trial()) {
      break;
    }
    if (capture_root && attempts != 0) {
      break;
    }
    std::string root = capture_root.value_or("");
    if (!capture_root && score.critical_targets) {
      for (const auto& target : score.critical_targets->cells()) {
        const auto name = score.critical_targets->instance_name(target);
        if (target.violating() && (!options.resynth_mffc || target.mffc_root) && !tried.contains(std::string(name)) && !name.starts_with("__place_resynth_")) {
          root = name;
          break;
        }
      }
    }
    for (auto it = score.path.rbegin(); !capture_root && !score.critical_targets && it != score.path.rend(); ++it) {
      const auto colon = it->rfind(':');
      if (colon == std::string::npos) {
        continue;
      }
      const auto name = it->substr(0, colon);
      // One call per cone: a root is tried once, and what an accepted cone left
      // behind is not cut again.
      if (tried.contains(name) || name.starts_with("__place_resynth_")) {
        continue;
      }
      for (auto n : result.placed.graph->body().nodes()) {
        if (n.get_name() == name && cell(n, cells)) {
          root = name;
          break;
        }
      }
      if (!root.empty()) {
        break;
      }
    }
    if (root.empty() || !options.take_repair_trial()) {
      break;
    }
    tried.insert(root);
    ++attempts;
    w.StartObject();
    w.Key("root");
    w.String(root.c_str());
    bool kept = false;
    try {
      hhds::GraphLibrary draft;
      auto graph = copy_with_callees(draft, *result.placed.graph);
      if (!graph) {
        throw std::runtime_error("cannot clone cone trial");
      }
      auto protected_names = detail::protected_buffers(*graph, cells, controls, /*protect_reset=*/true, {}, &score);
      protect_pinned_instances(options, protected_names);
      if (!options.control_ports.empty()) {
        protected_names.merge(detail::protected_buffers(*graph, cells, controls, true, options.control_ports));
      }
      Cone cone;
      const auto* targets = capture_root ? nullptr : score.critical_targets.get();
      for (const unsigned limit : {32, 16, 8, 4, 2, 1}) {
        try {
          cone = extract(*graph, root, cells, score, protected_names, limit, targets, options.resynth_mffc ? Cone_selection::mffc : Cone_selection::full);
          break;
        } catch (const Cut_limit&) {
          if (limit == 1) {
            throw;
          }
          if (targets && !options.resynth_mffc) {
            try {
              cone = extract(*graph, root, cells, score, protected_names, limit, targets, Cone_selection::selected_only);
              break;
            } catch (const Cut_limit&) {
              // Try a smaller cut when even the selected fanin exceeds the
              // boundary size.
            }
          }
        }
      }
      w.Key("cells");
      w.Uint64(cone.nodes.size());
      w.Key("inputs");
      w.Uint64(cone.inputs.size());
      w.Key("outputs");
      w.Uint64(cone.outputs.size());
      w.Key("boundary");
      w.StartObject();
      w.Key("budget_ps");
      w.Double(cone.boundary.budget_ps);
      w.Key("inputs");
      w.StartArray();
      for (const auto& in : cone.boundary.inputs) {
        w.StartObject();
        w.Key("arrival_ps");
        w.Double(in.arrival_ps);
        w.Key("slew_ps");
        w.Double(in.slew_ps);
        w.EndObject();
      }
      w.EndArray();
      w.Key("outputs");
      w.StartArray();
      for (const auto& out : cone.boundary.outputs) {
        w.StartObject();
        w.Key("required_ps");
        w.Double(out.required_ps);
        w.Key("load_ff");
        w.Double(out.load_ff);
        w.EndObject();
      }
      w.EndArray();
      w.EndObject();
      const auto mapping = provider(cone.logic, cone.boundary, options.liberty);
      if (!mapping) {
        throw std::runtime_error("cone mapper unavailable, refused or timed out");
      }
      const auto assignments = prove(cone, *mapping, cells);
      w.Key("proof");
      w.String("exhaustive_equivalent");
      w.Key("assignments");
      w.Uint(assignments);
      // Wished positions: the new cells start where what they connect to is,
      // not stacked at the centre of the cone.
      std::vector<std::pair<double, double>> wished;
      if (options.route_handoff || options.wished) {
        wished = seed_positions(cone, *mapping);
      }
      splice(*graph, cone, *mapping, options.virtual_buffer_fanout, attempts, "__place_resynth", wished.empty() ? nullptr : &wished);
      auto trial = options;
      trial.cache_dir.clear();
      trial.legalize_cells = true;
      trial.net_weights = result.placed.net_weights;
      trial.previous = std::make_shared<physical::Floorplan>(result.placed.floorplan);
      trial.changed_cells.clear();
      for (const auto& c : result.placed.floorplan.components) {
        if (c.name == root) {
          trial.changed_cells.push_back(c.name);
        }
      }
      trial.output_dir = options.output_dir + "/" + stage + "/trial_" + std::to_string(attempts);
      std::filesystem::create_directories(trial.output_dir);
      trial.own_frame = options.own_frame || options.floorplan.empty();
      trial.floorplan = trial.output_dir + "/floorplan.def";
      detail::write_eco_floorplan(result.placed.floorplan, trial.floorplan);
      auto owner = std::make_unique<hhds::GraphLibrary>();
      require_growth_budget(*graph, trial);
      auto placed = place_trial(*graph, *owner, trial);
      const auto next = evaluate(placed);
      w.Key("delay");
      w.Double(next.delay);
      w.Key("before_wns_ps");
      if (score.wns && std::isfinite(*score.wns)) {
        w.Double(*score.wns * score.time_unit_ps);
      } else {
        w.Null();
      }
      w.Key("wns_ps");
      if (next.wns && std::isfinite(*next.wns)) {
        w.Double(*next.wns * next.time_unit_ps);
      } else {
        w.Null();
      }
      w.Key("area");
      w.Double(next.area);
      kept = keep_trial(placed, next, trial);
      if (kept) {
        result.placed = std::move(placed);
        result.libraries.push_back(std::move(owner));
        score = next;
        ++accepted;
      }
    } catch (const std::exception& e) {
      w.Key("reason");
      w.String(e.what());
    }
    w.Key("accepted");
    w.Bool(kept);
    w.EndObject();
  }
  w.EndArray();
  w.Key("attempts");
  w.Uint(attempts);
  w.Key("accepted");
  w.Uint(accepted);
  w.Key("timing_budget_exhausted");
  w.Bool(admit_trial && !admit_trial());
  w.Key("after_delay");
  w.Double(score.delay);
  write_slacks("after_setup_hold", score);
  w.EndObject();
  result.report = trace.GetString();
  physical::write_def(result.placed.floorplan, options.output_dir + "/out.def");
  if (stage == "resynth") {
    detail::publish_engine_qor(result.placed, prior_qor, {}, {}, "resynth", result.report, options.output_dir);
  } else {
    // A later stage is an ECO on the final solve: what that solve reported (its routing verdict too) stays with the
    // placement.
    detail::publish_engine_qor(result.placed, prior_qor, {"legroute", "before_final_legalization", "final_legalization"}, {}, stage.c_str(), result.report,
                               options.output_dir);
  }
  std::ofstream(options.output_dir + "/" + stage + ".json") << result.report << '\n';
  result.timing = std::move(score);
  return result;
}
// ---------------------------------------------------------------------------------------------------------------
// Whole-color resynthesis on the placed, flat netlist.
//
// A cone is 32 cells on the worst path. A color is every combinational cell of
// one placement block (one instance prefix and color): its body as it stands
// after sizing, buffering and cones is cut out, mapped again against the
// arrival and required times the placement measured at its boundary, proved
// equivalent, and spliced back. Only that block is placed again; every other
// cell keeps its site.
namespace {
struct Block_view {
  uint32_t id = 0;
  std::string name;
  unsigned cells = 0;
  double area = 0;       // of the combinational cells that can be replaced
  double cone_area = 0;  // of those, the cells accepted cones left behind
  double slack_ps = std::numeric_limits<double>::infinity();
  double period_ps = 0;
  bool critical = false;
  uint32_t region = 0;
};
bool replaceable(Node n, const Cells& cells, const std::set<std::string>& protected_names) {
  const auto* c = cell(n, cells);
  if (!c || detail::keep_structure(n) || protected_names.contains(std::string(n.get_name()))) {
    return false;
  }
  const auto out = n.get_driver_pin(c->output);
  if (out.is_invalid() || gu::bits_of(out) != 1) {
    return false;
  }
  for (const auto& pin : c->inputs) {
    if (n.get_sink_pin(pin).get_driver_pins().size() != 1) {
      return false;
    }
  }
  return true;
}
std::vector<Block_view> block_views(hhds::Graph& graph, const Cells& cells, const Timing_feedback& timing, const std::set<std::string>& protected_names) {
  std::map<uint32_t, Block_view> found;
  for (auto n : graph.body().nodes()) {
    const auto id = gu::Placement_block::id_of(n);
    if (id == 0 || !replaceable(n, cells, protected_names)) {
      continue;
    }
    const auto& c = *cell(n, cells);
    auto& b = found[id];
    if (b.id == 0) {
      b.id = id;
      b.name = std::string(gu::Placement_block::text(n));
      if (const auto region = n.attr(attrs::synth_region_id); region.has()) {
        b.region = region.get();
      }
    }
    if (timing.critical_targets) {
      const auto* target = timing.critical_targets->find(n.get_name());
      b.critical |= target && target->violating();
    }
    ++b.cells;
    b.area += c.area;
    if (n.get_name().starts_with("__place_resynth_")) {
      b.cone_area += c.area;
    }
    if (const auto* pin = timing.find_label(label(n, c.output)); pin != nullptr && !pin->clock) {
      if (pin->slack) {
        b.slack_ps = std::min(b.slack_ps, *pin->slack * timing.time_unit_ps);
      } else if (pin->arrival && pin->required) {
        b.slack_ps = std::min(b.slack_ps, (*pin->required - *pin->arrival) * timing.time_unit_ps);
      }
      b.period_ps = std::max(b.period_ps, double(pin->period) * timing.time_unit_ps);
    }
  }
  std::vector<Block_view> result;
  for (auto& [id, b] : found) {
    result.push_back(std::move(b));
  }
  return result;
}
// The cut of one block: every replaceable cell of it. Unlike a cone it has no
// size limit, and a boundary pin the timer did not time (a constant-like or
// unconstrained input) is an early input or an unconstrained output instead of
// a refusal.
Cone extract_block(hhds::Graph& graph, uint32_t block, const Cells& cells, const Timing_feedback& timing, const std::set<std::string>& protected_names,
                   double budget_ps, double headroom_ps, uint64_t source_id) {
  std::map<std::string, Node> selected;
  for (auto n : graph.body().nodes()) {
    const auto source = n.attr(hhds::attrs::srcid);
    if (gu::Placement_block::id_of(n) == block && replaceable(n, cells, protected_names) && (!source_id || (source.has() && source.get() == source_id))) {
      selected.emplace(std::string(n.get_name()), n);
    }
  }
  if (selected.empty()) {
    throw std::runtime_error("the color has no replaceable combinational cell");
  }
  Cone cone;
  cone.owner = selected.begin()->second;
  cone.boundary.budget_ps = budget_ps;
  std::map<uint64_t, synth::Lid> values;
  std::map<uint64_t, size_t> input_indices;
  std::map<uint64_t, double> replaced_load;  // per driver pin: capacitance of
                                             // the sink pins that go away
  for (const auto& [name, n] : selected) {
    const auto& c = *cell(n, cells);
    for (const auto& pin : c.inputs) {
      const auto driver = n.get_sink_pin(pin).get_driver_pin();
      if (const auto* p = timing.find_label(label(n, pin)); p != nullptr && p->capacitance_ff && !driver.is_const()) {
        replaced_load[driver.get_debug_pid()] += *p->capacitance_ff;
      }
    }
  }
  // Iterative, in dependency order: a color's logic can be far deeper than a
  // cone's.
  const auto external = [&](Pin driver, const std::string& sink) -> synth::Lid {
    const auto id = driver.get_debug_pid();
    size_t index;
    if (const auto it = input_indices.find(id); it != input_indices.end()) {
      index = it->second;
    } else {
      index = cone.inputs.size();
      input_indices.emplace(id, index);
      cone.inputs.push_back(driver);
      cone.boundary.inputs.push_back({});
      values.emplace(id, cone.logic.add_input("cut_" + std::to_string(index)));
    }
    if (const auto* p = timing.find_label(sink); p != nullptr && !p->clock && p->arrival && p->slew) {
      auto& b = cone.boundary.inputs[index];
      b.arrival_ps = std::max(b.arrival_ps, std::max(0.0, *p->arrival * timing.time_unit_ps));
      b.slew_ps = std::max(b.slew_ps, std::max(0.0, *p->slew * timing.time_unit_ps));
    }
    return values.at(id);
  };
  std::set<uint64_t> busy;
  struct Frame {
    Node node;
    size_t next = 0;
  };
  const auto build = [&](Node root) {
    std::vector<Frame> stack{{root}};
    busy.insert(root.get_debug_nid());
    while (!stack.empty()) {
      auto& frame = stack.back();
      const auto n = frame.node;
      const auto& c = *cell(n, cells);
      bool descended = false;
      while (frame.next < c.inputs.size()) {
        const auto driver = n.get_sink_pin(c.inputs[frame.next]).get_driver_pin();
        ++frame.next;
        if (driver.is_const() || values.contains(driver.get_debug_pid())) {
          continue;
        }
        auto from = driver.get_master_node();
        if (!selected.contains(std::string(from.get_name()))) {
          continue;  // becomes a cut input below
        }
        if (driver != from.get_driver_pin(cell(from, cells)->output)) {
          throw std::runtime_error("unexpected output pin inside the color");
        }
        if (!busy.insert(from.get_debug_nid()).second) {
          throw std::runtime_error("combinational cycle inside the color");
        }
        stack.push_back({from});
        descended = true;
        break;
      }
      if (descended) {
        continue;
      }
      std::vector<synth::Lid> fanins;
      for (const auto& pin : c.inputs) {
        const auto driver = n.get_sink_pin(pin).get_driver_pin();
        if (driver.is_const()) {
          const auto& value = gu::const_of(driver);
          if (value.unknown_bit_test(0)) {
            throw std::runtime_error("unknown constant inside the color");
          }
          fanins.push_back(cone.logic.add_constant(value.bit_test(0)));
        } else if (const auto it = values.find(driver.get_debug_pid());
                   it != values.end() && selected.contains(std::string(driver.get_master_node().get_name()))) {
          fanins.push_back(it->second);
        } else {
          if (gu::bits_of(driver) != 1) {
            throw std::runtime_error("color boundary is not scalar");
          }
          fanins.push_back(external(driver, label(n, pin)));
        }
      }
      values.emplace(n.get_driver_pin(c.output).get_debug_pid(), cone.logic.add_lut(fanins, *liberty::cell_truth(c)));
      busy.erase(n.get_debug_nid());
      stack.pop_back();
    }
  };
  for (const auto& [name, n] : selected) {
    cone.nodes.push_back(n);
    if (!values.contains(n.get_driver_pin(cell(n, cells)->output).get_debug_pid())) {
      build(n);
    }
  }
  for (const auto& [name, n] : selected) {
    const auto& c = *cell(n, cells);
    auto out = n.get_driver_pin(c.output);
    bool crossing = false;
    for (const auto& e : out.out_edges()) {
      crossing |= !selected.contains(std::string(e.sink.get_master_node().get_name()));
    }
    if (!crossing) {
      continue;
    }
    synth::Cone_boundary::Output boundary{budget_ps, 0};
    if (const auto* p = timing.find_label(label(n, c.output)); p != nullptr) {
      if (p->required && !p->clock) {
        boundary.required_ps = *p->required * timing.time_unit_ps - headroom_ps;
      }
      if (p->load_ff) {
        const auto gone = replaced_load.find(out.get_debug_pid());
        boundary.load_ff = std::max(0.0, *p->load_ff - (gone == replaced_load.end() ? 0.0 : gone->second));
      }
    }
    cone.outputs.push_back(out);
    cone.boundary.outputs.push_back(boundary);
    cone.logic.add_output(values.at(out.get_debug_pid()), "out_" + std::to_string(cone.outputs.size() - 1));
  }
  if (cone.outputs.empty()) {
    throw std::runtime_error("the color has no external output");
  }
  return cone;
}
// The mapped replacement as a logic network over the cut inputs, built from the
// Liberty functions and not from what the mapper says its cells compute.
// Returns the replacement's cell area with it.
std::pair<synth::Lnet, double> mapped_logic(const Cone& cone, const synth::Cone_mapping& mapping, const Cells& cells) {
  const auto& net = mapping.netlist;
  if (!net.latches.empty() || net.sources.size() != cone.inputs.size() || net.outputs.size() != cone.outputs.size()) {
    throw std::runtime_error("invalid mapped color boundary");
  }
  synth::Lnet logic;
  std::vector<synth::Lid> value(net.signals.size(), synth::Lnet::kNone);
  for (size_t i = 0; i < net.sources.size(); ++i) {
    if (net.sources[i] >= value.size() || value[net.sources[i]] != synth::Lnet::kNone) {
      throw std::runtime_error("invalid mapped color source");
    }
    value[net.sources[i]] = logic.add_input("cut_" + std::to_string(i));
  }
  double area = 0;
  for (const auto& c : net.cells) {
    if (c.type >= mapping.cells.size() || c.output >= value.size() || value[c.output] != synth::Lnet::kNone) {
      throw std::runtime_error("invalid mapped cell");
    }
    const auto& type = mapping.cells.type(c.type);
    const auto it = cells.find(type.name);
    if (it == cells.end() || it->second.output != type.output || type.inputs.size() != it->second.inputs.size() || c.fanins.size() != type.inputs.size()) {
      throw std::runtime_error("unsupported replacement cell: " + type.name);
    }
    auto declared = it->second;
    auto a = declared.inputs, b = type.inputs;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    if (a != b) {
      throw std::runtime_error("replacement pin interface mismatch");
    }
    declared.inputs = type.inputs;
    const auto truth = liberty::cell_truth(declared);
    if (!truth) {
      throw std::runtime_error("replacement cell without a Liberty function: " + type.name);
    }
    std::vector<synth::Lid> fanins;
    for (const auto f : c.fanins) {
      if (f >= value.size() || value[f] == synth::Lnet::kNone) {
        throw std::runtime_error("mapped color is not topological");
      }
      fanins.push_back(value[f]);
    }
    value[c.output] = logic.add_lut(fanins, *truth);
    area += it->second.area;
  }
  for (size_t i = 0; i < net.outputs.size(); ++i) {
    if (net.outputs[i] >= value.size() || value[net.outputs[i]] == synth::Lnet::kNone) {
      throw std::runtime_error("undriven replacement output");
    }
    logic.add_output(value[net.outputs[i]], "out_" + std::to_string(i));
  }
  return {std::move(logic), area};
}
// A start position per new cell: the mean of what it connects to, relaxed a few
// times with the boundary held. The local placement that follows only has to
// spread the cells; the wire length is already close.
std::vector<std::pair<double, double>> seed_positions(const Cone& cone, const synth::Cone_mapping& mapping) {
  const auto& net = mapping.netlist;
  double cx = 0, cy = 0;
  size_t placed = 0;
  for (auto n : cone.nodes) {
    if (const auto p = n.attr(attrs::place); p.has()) {
      cx += double(p.get().x);
      cy += double(p.get().y);
      ++placed;
    }
  }
  if (placed != 0) {
    cx /= double(placed);
    cy /= double(placed);
  }
  const auto pose = [](Node n) -> std::optional<std::pair<double, double>> {
    if (const auto p = n.attr(attrs::place); p.has() && p.get().status != Ann_place::Status::UNPLACED) {
      return std::pair{double(p.get().x), double(p.get().y)};
    }
    return {};
  };
  std::set<uint64_t> gone;
  for (auto n : cone.nodes) {
    gone.insert(n.get_debug_nid());
  }
  // Held neighbours of each signal: the driver of a cut input, the outside
  // readers of a cut output.
  std::vector<std::vector<std::pair<double, double>>> held(net.signals.size());
  for (size_t i = 0; i < cone.inputs.size(); ++i) {
    if (const auto at = pose(cone.inputs[i].get_master_node())) {
      held[net.sources[i]].push_back(*at);
    }
  }
  for (size_t i = 0; i < cone.outputs.size(); ++i) {
    for (const auto& e : cone.outputs[i].out_edges()) {
      const auto sink = e.sink.get_master_node();
      if (gone.contains(sink.get_debug_nid())) {
        continue;
      }
      if (const auto at = pose(sink)) {
        held[net.outputs[i]].push_back(*at);
      }
    }
  }
  std::vector<int64_t> producer(net.signals.size(), -1);
  for (size_t k = 0; k < net.cells.size(); ++k) {
    producer[net.cells[k].output] = int64_t(k);
  }
  std::vector<std::vector<uint32_t>> readers(net.cells.size());  // cells that read each cell's output
  for (size_t k = 0; k < net.cells.size(); ++k) {
    for (const auto f : net.cells[k].fanins) {
      if (producer[f] >= 0) {
        readers[size_t(producer[f])].push_back(uint32_t(k));
      }
    }
  }
  std::vector<std::pair<double, double>> at(net.cells.size(), {cx, cy});
  for (int round = 0; round < 24; ++round) {
    auto next = at;
    for (size_t k = 0; k < net.cells.size(); ++k) {
      double sx = 0, sy = 0;
      size_t count = 0;
      const auto add = [&](const std::pair<double, double>& p) {
        sx += p.first;
        sy += p.second;
        ++count;
      };
      for (const auto f : net.cells[k].fanins) {
        if (producer[f] >= 0) {
          add(at[size_t(producer[f])]);
        }
        for (const auto& p : held[f]) {
          add(p);
        }
      }
      for (const auto r : readers[k]) {
        add(at[r]);
      }
      for (const auto& p : held[net.cells[k].output]) {
        add(p);
      }
      if (count != 0) {
        next[k] = {sx / double(count), sy / double(count)};
      }
    }
    at = std::move(next);
  }
  return at;
}
// A cheap refutation before the proof: random input vectors through both
// networks. Returns the first output that differs, or nothing.
std::vector<bool> simulate(const synth::Lnet& net, const std::vector<bool>& in) {
  std::vector<bool> value(net.size());
  for (synth::Lid id = 0; id < net.size(); ++id) {
    if (net.kind(id) == synth::Lnet::Kind::source) {
      value[id] = in[net.source_index(id)];
    } else if (net.kind(id) == synth::Lnet::Kind::constant) {
      value[id] = net.eval(id, 0);
    } else {
      unsigned p = 0;
      for (unsigned i = 0; i < net.fanin_count(id); ++i) {
        p |= unsigned(value[net.fanin(id, i)]) << i;
      }
      value[id] = net.eval(id, p);
    }
  }
  std::vector<bool> outputs;
  for (const auto& output : net.outputs()) {
    outputs.push_back(value[output.node]);
  }
  return outputs;
}
std::optional<size_t> simulation_difference(const synth::Lnet& a, const synth::Lnet& b, unsigned vectors) {
  uint64_t state = 0x9e3779b97f4a7c15ULL;
  const auto next = [&] {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  };
  for (unsigned v = 0; v < vectors; ++v) {
    std::vector<bool> in(a.inputs().size());
    for (size_t i = 0; i < in.size(); ++i) {
      in[i] = (next() >> 17) & 1;
    }
    const auto va = simulate(a, in), vb = simulate(b, in);
    for (size_t o = 0; o < a.outputs().size(); ++o) {
      if (va[o] != vb[o]) {
        return o;
      }
    }
  }
  return {};
}

// Recover the order of a closed scalar add/add-sub cut. Simulations only
// propose a bit binding. The caller proves the mapped replacement for every
// assignment of the actual physical cut.
synth::Lnet adder_variant(const synth::Lnet& original, synth::arith::Adder_kind kind) {
  const size_t width = original.outputs().size();
  const size_t input_count = original.inputs().size();
  const auto reject = [&] {
    return std::runtime_error(
        std::format("the selected operation has no closed adder cut ({} "
                    "inputs, {} outputs)",
                    input_count, width));
  };
  if (width < 2 || width > 128 || (input_count != 2 * width && input_count != 2 * width + 1)) {
    throw reject();
  }
  std::vector<bool> stimulus(input_count);
  const auto single_output = [&](const std::vector<bool>& output) {
    size_t pin = width;
    for (size_t i = 0; i < width; ++i) {
      if (output[i]) {
        if (pin != width) {
          throw reject();
        }
        pin = i;
      }
    }
    return pin;
  };
  if (single_output(simulate(original, stimulus)) != width) {
    throw reject();
  }
  std::vector<std::vector<size_t>> pairs(width);
  size_t mode = input_count;
  for (size_t input = 0; input < input_count; ++input) {
    stimulus[input] = true;
    const auto pin = single_output(simulate(original, stimulus));
    stimulus[input] = false;
    if (pin == width) {
      if (mode != input_count || input_count != 2 * width + 1) {
        throw reject();
      }
      mode = input;
    } else {
      pairs[pin].push_back(input);
    }
  }
  std::vector<size_t> next(width);
  std::vector<bool> successor(width);
  size_t carry = input_count, carry_pin = width;
  for (size_t pin = 0; pin < width; ++pin) {
    auto& pair = pairs[pin];
    if (pair.size() == 3 && mode == input_count && carry == input_count) {
      carry = pair.back();
      carry_pin = pin;
      pair.pop_back();
    }
    if (pair.size() != 2) {
      throw reject();
    }
    stimulus[pair[0]] = stimulus[pair[1]] = true;
    next[pin] = single_output(simulate(original, stimulus));
    stimulus[pair[0]] = stimulus[pair[1]] = false;
    if (next[pin] != width) {
      if (successor[next[pin]]) {
        throw reject();
      }
      successor[next[pin]] = true;
    }
  }
  synth::Lnet variant;
  std::vector<synth::Lid> inputs;
  for (const auto& input : original.inputs()) {
    inputs.push_back(variant.add_input(input.name));
  }
  synth::Lnet_ops ops(variant);
  std::vector<size_t> order;
  std::vector<synth::arith::Sum_operand<synth::Lid>> terms(2);
  const bool subtract = mode < input_count;
  size_t pin = size_t(std::ranges::find(successor, false) - successor.begin());
  if (carry < input_count && carry_pin != pin) {
    throw reject();
  }
  for (; pin != width && order.size() < width; pin = next[pin]) {
    const auto& pair = pairs[pin];
    size_t lhs = pair[0], rhs = pair[1];
    if (subtract && next[pin] != width) {
      stimulus[mode] = stimulus[lhs] = true;
      const bool negative = simulate(original, stimulus)[next[pin]];
      stimulus[mode] = stimulus[lhs] = false;
      if (negative) {
        std::swap(lhs, rhs);
      }
    }
    terms[0].bits.push_back(inputs[lhs]);
    terms[1].bits.push_back(subtract ? ops.xor_(inputs[rhs], inputs[mode]) : inputs[rhs]);
    order.push_back(pin);
  }
  if (pin != width || order.size() != width) {
    throw reject();
  }
  if (subtract || carry < input_count) {
    terms.emplace_back();
    terms.back().bits.push_back(inputs[subtract ? mode : carry]);
  }
  const auto bits = synth::arith::build_sum(kind, 4, ops, terms, int(width));
  std::vector<synth::Lid> output(width);
  for (size_t bit = 0; bit < width; ++bit) {
    output[order[bit]] = bits[bit];
  }
  for (size_t i = 0; i < width; ++i) {
    variant.add_output(output[i], original.outputs()[i].name);
  }
  if (simulation_difference(original, variant, 256)) {
    throw reject();
  }
  return variant;
}
void verify_color_placement(const physical::Floorplan& before, const physical::Floorplan& after, const std::set<std::string>& removed,
                            const std::set<std::string>& inserted) {
  if (before.dbu != after.dbu || before.die != after.die || before.rows != after.rows || before.tracks != after.tracks || before.blockages != after.blockages
      || before.terminals.size() != after.terminals.size()) {
    throw std::runtime_error("the ECO changed the floorplan");
  }
  std::map<std::string_view, const physical::Terminal*> ports;
  for (const auto& p : after.terminals) {
    ports.emplace(p.name, &p);
  }
  for (auto p : before.terminals) {
    const auto found = ports.find(p.name);
    if (found == ports.end()) {
      throw std::runtime_error("the ECO changed an IO terminal: " + p.name);
    }
    p.status = found->second->status;  // ECO input marks imported positions fixed.
    p.net = found->second->net;        // The cut proof covers any renamed signal driver.
    if (p != *found->second) {
      throw std::runtime_error("the ECO moved an IO terminal: " + p.name);
    }
  }
  std::map<std::string_view, const physical::Component*> exterior;
  for (const auto& cell : after.components) {
    exterior.emplace(cell.name.view(), &cell);
  }
  for (const auto& cell : before.components) {
    if (removed.contains(std::string(cell.name.view()))) {
      continue;
    }
    const auto found = exterior.find(cell.name.view());
    if (found == exterior.end() || found->second->macro != cell.macro || found->second->place.x != cell.place.x || found->second->place.y != cell.place.y
        || found->second->place.orientation != cell.place.orientation || found->second->place.status != cell.place.status) {
      throw std::runtime_error("the ECO changed an exterior instance: " + std::string(cell.name.view()));
    }
    exterior.erase(found);
  }
  for (const auto& [name, cell] : exterior) {
    if (!inserted.contains(std::string(name))) {
      throw std::runtime_error("the ECO introduced an unexpected instance: " + std::string(cell->name.view()));
    }
  }
  const auto exterior_connections = [](const auto& nets, const auto& cut) {
    using Connection_key = std::pair<std::string_view, std::string_view>;
    std::vector<std::vector<Connection_key>> groups;
    for (const auto& net : nets) {
      std::vector<Connection_key> group;
      for (const auto& pin : net.connections) {
        if (!cut.contains(std::string(pin.instance.view()))) {
          group.emplace_back(pin.instance.view(), pin.pin.view());
        }
      }
      if (!group.empty()) {
        std::ranges::sort(group);
        groups.push_back(std::move(group));
      }
    }
    std::ranges::sort(groups);
    return groups;
  };
  if (exterior_connections(before.nets, removed) != exterior_connections(after.nets, inserted)) {
    throw std::runtime_error("the ECO changed connectivity outside the selected adder");
  }
}

bool no_timing_loss(const Timing_feedback& before, const Timing_feedback& after) {
  const double eps = 1e-6 * std::max(1.0, std::abs(before.delay));
  if (before.wns && after.wns) {
    if (*after.wns < *before.wns - eps) {
      return false;
    }
    return !before.tns || !after.tns || *after.tns >= *before.tns - eps * 16;
  }
  return after.delay <= before.delay + eps;
}
}  // namespace
Repair_result resynthesize_colors(Result initial, const Options& requested, const Evaluate& evaluate,
                                  const std::vector<std::pair<std::string, synth::Cone_provider>>& providers, const Color_request& request,
                                  std::optional<Timing_feedback> prior_timing, const Trial_admission& admit_trial) {
  std::optional<Options> resolved_options;
  if (requested.cell_halo) {
    resolved_options = final_cell_options(requested);
  }
  const auto& options = resolved_options ? *resolved_options : requested;
  if (!options.full || providers.empty()) {
    throw std::invalid_argument("color re-synthesis requires full placement and a provider");
  }
  const bool preview = request.goal == Color_request::Goal::preview;
  const bool growth = !request.pressure_cells.empty();
  const bool frozen = preview || growth;
  const auto adder = synth::arith::parse_adder_kind(request.adder);
  if (preview && (!initial.cells_legal || request.occurrence.empty() || !adder)) {
    throw std::invalid_argument(
        "adder preview requires a legal placement, a "
        "color occurrence and an adder architecture");
  }
  const auto prior_qor = initial.qor;
  Repair_result result;
  result.placed = std::move(initial);
  const auto& technology = options.technology();
  const auto cells = detail::inventory(options, technology.lef, &result.placed.floorplan);
  const auto controls = detail::scan_special_pins(technology.cells, /*protect_reset=*/true);
  auto score = prior_timing && !prior_timing->ranking_only ? std::move(*prior_timing) : evaluate(result.placed);
  const bool timing_goal = request.goal == Color_request::Goal::timing;
  rapidjson::StringBuffer trace;
  rapidjson::Writer<rapidjson::StringBuffer> w(trace);
  w.StartObject();
  w.Key("model");
  w.String("proved_color_resynthesis");
  if (request.boundary_feedback) {
    w.Key("provider");
    w.String(request.prover.c_str());
    w.Key("threshold_percent");
    w.Double(100.0 * request.trigger);
  }
  w.Key("goal");
  w.String(growth ? "pre_growth" : preview ? "preview" : timing_goal ? "timing" : request.goal == Color_request::Goal::area ? "area" : "area_any");
  w.Key("before_delay");
  w.Double(score.delay);
  std::set<std::string> eligible = request.pressure_cells;
  if (growth) {
    // Missing hold or setup data freezes the cell, even on a path omitted
    // from the timing optimizer's target set.
    std::set<std::string> timed;
    score.for_each_pin([&](const Pin_label& label, const auto& pin) {
      const auto name = (label.bare() ? label.pin() : label.instance()).str();
      if (!eligible.contains(name)) {
        return;
      }
      const auto positive = [](const auto& slack) { return slack && std::isfinite(*slack) && *slack > 0; };
      if (pin.clock || !positive(pin.slack) || !positive(pin.hold_slack)) {
        eligible.erase(name);
      } else {
        timed.insert(name);
      }
    });
    std::erase_if(eligible, [&](const auto& name) { return !timed.contains(name); });
    w.Key("pressure_cells");
    w.Uint64(request.pressure_cells.size());
    w.Key("eligible");
    w.Uint64(eligible.size());
  }
  const auto protect = [&](hhds::Graph& graph) {
    auto names = detail::protected_buffers(graph, cells, controls,
                                           /*protect_reset=*/true, {}, &score);
    protect_pinned_instances(options, names);
    if (!options.control_ports.empty()) {
      names.merge(detail::protected_buffers(graph, cells, controls, true, options.control_ports));
    }
    if (growth) {
      for (const auto& node : graph.body().nodes()) {
        if (!eligible.contains(std::string(node.get_name()))) {
          names.emplace(node.get_name());
        }
      }
    }
    return names;
  };
  // Which occurrences, in which order.
  struct Candidate {
    Block_view view;
    const char* why = "";
  };
  std::vector<Candidate> candidates;
  unsigned skipped_size = 0, skipped_history = 0, skipped_done = 0, checked = 0;
  for (auto& b : block_views(*result.placed.graph, cells, score, protect(*result.placed.graph))) {
    if (preview && b.name != request.occurrence) {
      continue;
    }
    if (request.done.contains(b.name)) {
      ++skipped_done;
      continue;
    }
    if (b.cells < (growth ? 2u : 8u) || (request.max_cells != 0 && b.cells > request.max_cells)) {
      ++skipped_size;
      continue;
    }
    if (!timing_goal) {
      candidates.push_back({std::move(b), growth ? "local route pressure" : preview ? "explicit occurrence" : "does not fit"});
      continue;
    }
    // Smallest-area bodies get timing once they fail. A body that was mapped
    // with timing and missed its target has nothing left to give; one that met
    // it is tried again only when the placement moved it well past the target.
    const int history = request.history ? request.history(b.region) : 0;
    if (std::isfinite(b.slack_ps)) {
      ++checked;
    }
    if (!std::isfinite(b.slack_ps) || b.slack_ps >= 0 || history == 2) {
      skipped_history += history == 2;
      continue;
    }
    if (request.boundary_feedback) {
      const double period = b.period_ps > 0 ? b.period_ps : score.delay * score.time_unit_ps;
      if (b.slack_ps > -request.trigger * period || (score.critical_targets && !b.critical)) {
        continue;
      }
    } else if (score.critical_targets ? !b.critical
                               : history == 1 && b.slack_ps > -request.trigger * (b.period_ps > 0 ? b.period_ps : score.delay * score.time_unit_ps)) {
      ++skipped_history;
      continue;
    }
    candidates.push_back({std::move(b), request.boundary_feedback ? "placed boundary missed its margin"
                                                               : history == 1 ? "met its target, now fails" : "untimed body on a failing path"});
  }
  std::stable_sort(candidates.begin(), candidates.end(), [&](const Candidate& a, const Candidate& b) {
    if (timing_goal) {
      return a.view.slack_ps < b.view.slack_ps;
    }
    return a.view.cone_area != b.view.cone_area ? a.view.cone_area > b.view.cone_area : a.view.area > b.view.area;
  });
  w.Key("candidates");
  w.Uint64(candidates.size());
  if (request.boundary_feedback) {
    w.Key("checked");
    w.Uint(checked);
    w.Key("fired");
    w.Uint64(candidates.size());
  }
  w.Key("skipped_size");
  w.Uint(skipped_size);
  w.Key("skipped_history");
  w.Uint(skipped_history);
  w.Key("skipped_done");
  w.Uint(skipped_done);
  w.Key("trials");
  w.StartArray();
  unsigned attempts = 0, accepted = 0;
  std::string remap_plan, remap_failure;
  for (const auto& candidate : candidates) {
    if (attempts >= request.max_colors || !options.trial_available() || options.mutation_policy().no_resynthesis) {
      break;
    }
    if (admit_trial && !admit_trial()) {
      break;
    }
    result.colors_tried.push_back(candidate.view.name);
    // Every flow maps the same cut; each result is placed and timed, and the
    // best one that passes stays.
    struct Passed {
      Result placed;
      std::unique_ptr<hhds::GraphLibrary> owner;
      Timing_feedback timing;
      double area = 0;
      std::string plan, failure;
    };
    std::optional<Passed> best;
    for (const auto& [flow, provider] : providers) {
      if (!options.take_repair_trial()) {
        break;
      }
      ++attempts;
      w.StartObject();
      w.Key("color");
      w.String(candidate.view.name.c_str());
      w.Key("why");
      w.String(candidate.why);
      w.Key("flow");
      w.String(flow.c_str());
      w.Key("slack_ps");
      w.Double(std::isfinite(candidate.view.slack_ps) ? candidate.view.slack_ps : 0);
      w.Key("cone_area");
      w.Double(candidate.view.cone_area);
      bool kept = false;
      try {
        const auto start = std::chrono::steady_clock::now();
        const auto seconds = [](auto from) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count(); };
        auto& source = *result.placed.graph;
        // Faster for a timing call; for an area call the same delay with less
        // area.
        const double budget = std::max(1.0, score.delay * score.time_unit_ps * (timing_goal ? 0.99 : 1.0));
        // A timing call asks for a tenth of the period more than the placement
        // needs today, as the stage-boundary resynthesis does: the new body
        // still has to be placed, buffered and sized.
        const double period = candidate.view.period_ps > 0 ? candidate.view.period_ps : score.delay * score.time_unit_ps;
        const auto cut = [&](hhds::Graph& graph) {
          return extract_block(graph, candidate.view.id, cells, score, protect(graph), budget, timing_goal ? (request.boundary_feedback ? request.trigger : 0.1) * period : 0.0,
                               preview ? request.source_id : 0);
        };
        auto cone = cut(source);
        double before_area = 0;
        std::set<std::string> removed;
        for (auto n : cone.nodes) {
          before_area += cell(n, cells)->area;
          removed.emplace(n.get_name());
        }
        w.Key("cells");
        w.Uint64(cone.nodes.size());
        w.Key("inputs");
        w.Uint64(cone.inputs.size());
        w.Key("outputs");
        w.Uint64(cone.outputs.size());
        w.Key("area_before");
        w.Double(before_area);
        // The wires this block has today, by fanout: what its nets will look
        // like again after placement.
        if (result.placed.parasitics) {
          std::map<unsigned, std::pair<double, unsigned>> lengths;
          for (const auto& net : result.placed.parasitics->nets) {
            if (net.driver.bare() || net.wire_length_um <= 0 || !removed.contains(net.driver.instance().str())) {
              continue;
            }
            unsigned fanout = 0;
            for (const auto& node : net.nodes) {
              fanout += !node.pin.empty() && node.pin != net.driver;
            }
            if (fanout != 0) {
              lengths[fanout].first += net.wire_length_um;
              ++lengths[fanout].second;
            }
          }
          if (!lengths.empty()) {
            const auto rc = options.signal_wire(technology.lef);
            cone.boundary.wire.capacitance_ff_um = (rc.horizontal_c + rc.vertical_c) / 2;
            cone.boundary.wire.resistance_ohm_um = (rc.horizontal_r + rc.vertical_r) / 2;
            for (const auto& [fanout, sum] : lengths) {
              cone.boundary.wire.length_um[fanout] = sum.first / sum.second;
            }
          }
        }
        const auto alternate = preview ? std::optional(adder_variant(cone.logic, *adder)) : std::nullopt;
        w.Key("cut_seconds");
        w.Double(seconds(start));
        const auto map_start = std::chrono::steady_clock::now();
        const auto mapping = provider(alternate ? *alternate : cone.logic, cone.boundary, options.liberty);
        w.Key("map_seconds");
        w.Double(seconds(map_start));
        if (!mapping) {
          throw std::runtime_error("color mapper unavailable, refused or timed out");
        }
        const auto [after_logic, after_area] = mapped_logic(cone, *mapping, cells);
        w.Key("cells_after");
        w.Uint64(mapping->netlist.cells.size());
        w.Key("area_after");
        w.Double(after_area);
        if (!preview && !timing_goal && after_area >= before_area) {
          throw std::runtime_error("no area gain");
        }
        if (const auto differs = simulation_difference(cone.logic, after_logic, 256)) {
          throw std::runtime_error("color equivalence REFUTED by simulation at output " + std::to_string(*differs));
        }
        const auto proof_start = std::chrono::steady_clock::now();
        const auto proved = synth::prove_equivalent(request.prover, cone.logic, after_logic);
        w.Key("proof_seconds");
        w.Double(seconds(proof_start));
        if (!proved || !*proved) {
          throw std::runtime_error(proved ? "color equivalence unproven; retained original" : "no equivalence prover");
        }
        w.Key("proof");
        w.String("sat_equivalent");
        const auto place_start = std::chrono::steady_clock::now();
        hhds::GraphLibrary draft;
        auto graph = copy_with_callees(draft, source);
        if (!graph) {
          throw std::runtime_error("cannot clone color trial");
        }
        // Rebind the proved boundary on the private, exact clone before
        // mutating anything. The placement-block table and the instance names
        // used to order the cut are copied.
        cone = cut(*graph);
        const auto seeds = seed_positions(cone, *mapping);
        std::set<std::string> inserted;
        splice(*graph, cone, *mapping, options.virtual_buffer_fanout, request.serial + attempts, "__place_color", &seeds, frozen ? &inserted : nullptr);
        auto trial = options;
        trial.cache_dir.clear();
        if (request.boundary_feedback || growth) {
          trial.growth_remap = {};
          trial.after_stage = {};
          trial.placement_session.reset();
          trial.gui.reset();
          trial.native_gp_timing.reset();
          trial.native_gp_buffering.reset();
        }
        trial.legalize_cells = true;
        trial.net_weights = result.placed.net_weights;
        trial.previous = std::make_shared<physical::Floorplan>(result.placed.floorplan);
        if (growth) {
          trial.allow_increase_area = false;
          trial.route_handoff = trial.legroute_options.margin_repeaters = false;
        }
        if (frozen) {
          trial.freeze_eco_exterior = true;
          trial.gui.reset();
          trial.fp_place = trial.fp_auto = trial.fp_chunks = false;
          trial.macro_mode = "none";
          trial.wished = trial.optimization_pending = false;
          trial.legroute = trial.satlegalize = trial.preroute.enabled = false;
          trial.native_gp_timing.reset();
          trial.native_gp_buffering.reset();
          trial.placement_session.reset();
          trial.handoff_taps = false;
          trial.iterations = std::min(trial.iterations, 24);
        }
        trial.changed_cells.clear();
        for (const auto& c : result.placed.floorplan.components) {
          if (removed.contains(std::string(c.name.str()))) {
            trial.changed_cells.push_back(c.name);
          }
        }
        trial.output_dir = options.output_dir + "/color_resynth/trial_" + std::to_string(request.serial + attempts);
        std::filesystem::create_directories(trial.output_dir);
        trial.own_frame = options.own_frame || options.floorplan.empty();
        trial.floorplan = trial.output_dir + "/floorplan.def";
        detail::write_eco_floorplan(result.placed.floorplan, trial.floorplan);
        auto owner = std::make_unique<hhds::GraphLibrary>();
        require_growth_budget(*graph, trial);
        auto placed = place(*graph, *owner, trial);
        if (frozen) {
          if (!placed.cells_legal) {
            throw std::runtime_error("the local trial did not produce legal placement");
          }
          verify_color_placement(*trial.previous, placed.floorplan, removed, inserted);
        }
        w.Key("place_seconds");
        w.Double(seconds(place_start));
        placed.gp_density_weight = result.placed.gp_density_weight;
        const auto timing_start = std::chrono::steady_clock::now();
        const auto next = evaluate(placed);
        w.Key("sta_seconds");
        w.Double(seconds(timing_start));
        w.Key("delay");
        w.Double(next.delay);
        kept = request.goal == Color_request::Goal::timing ? timing_improves(score, next)
               : request.goal == Color_request::Goal::area ? no_timing_loss(score, next)
                                                           : true;
        std::string plan, failure;
        if (kept && (request.boundary_feedback || growth)) {
          kept = next.violations <= score.violations && next.electrical_excess <= score.electrical_excess && !score.lost_clock(next)
                 && (!score.hold_wns || (next.hold_wns && *next.hold_wns >= std::min(0.0, *score.hold_wns)) || score.trades_hold_for_gain(next));
          if (growth) {
            kept = kept && score.wns && score.tns && score.hold_wns && next.wns && next.tns && next.hold_wns;
          }
          if (kept && (result.placed.buffer_plan || growth)) {
            auto check = options;
            check.legroute_options.keep_edge_capacity = true;
            if (result.placed.buffer_plan) {
              check.legroute_options.follow(*result.placed.buffer_plan);
            }
            if (options.buffers_after_gr) {
              check.legroute_options.buffer_drive = global_buffer_drive(options, *placed.graph, &placed.floorplan);
            }
            check.legroute_options.retained_guides.reset();
            Legroute_plan_report report;
            auto hints = global_route_hints(placed.floorplan, check, &report, next);
            kept = !legroute_failure(report, false, "real").failed;
            w.Key("verdict");
            const auto verdict = legroute_failure(report, false, "real").json();
            w.RawValue(verdict.data(), verdict.size(), rapidjson::kObjectType);
            if (kept) {
              placed.buffer_plan = std::make_shared<gcell::Hints>(std::move(hints));
              placed.stable_global_route = true;
              plan = legroute_plan_json(report);
              failure = verdict;
            }
          }
        }
        if (kept && (!best || (timing_goal ? timing_improves(best->timing, next) : after_area < best->area))) {
          best = Passed{std::move(placed), std::move(owner), next, after_area, std::move(plan), std::move(failure)};
        }
      } catch (const std::exception& e) {
        w.Key("reason");
        w.String(e.what());
      }
      w.Key("accepted");
      w.Bool(kept);
      w.EndObject();
    }
    if (best) {
      result.placed = std::move(best->placed);
      remap_plan = std::move(best->plan);
      remap_failure = std::move(best->failure);
      result.libraries.push_back(std::move(best->owner));
      score = std::move(best->timing);
      ++accepted;
      result.colors.push_back(candidate.view.name);
    }
  }
  w.EndArray();
  w.Key("attempts");
  w.Uint(attempts);
  w.Key("accepted");
  w.Uint(accepted);
  w.Key("after_delay");
  w.Double(score.delay);
  w.EndObject();
  result.report = trace.GetString();
  if (!remap_plan.empty()) {
    rapidjson::Document info, plan, failure;
    info.Parse(result.placed.qor.c_str());
    plan.Parse(remap_plan.c_str());
    failure.Parse(remap_failure.c_str());
    auto& a = info.GetAllocator();
    plan.AddMember("failure", rapidjson::Value(failure, plan.GetAllocator()), plan.GetAllocator());
    info.RemoveMember("legroute");
    info.AddMember("legroute", rapidjson::Value(plan, a), a);
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    info.Accept(writer);
    result.placed.qor = buffer.GetString();
  }
  if (accepted != 0) {
    physical::write_def(result.placed.floorplan, options.output_dir + "/out.def");
  }
  const char* key = request.boundary_feedback ? "io_resynth" : preview ? "adder_trial" : timing_goal ? "color_resynth" : "color_resynth_area";
  detail::publish_engine_qor(result.placed, prior_qor, {}, {}, key, result.report, options.output_dir);
  std::ofstream(options.output_dir + "/" + key + ".json") << result.report << '\n';
  // The area call can run several times in one final legalization; every call
  // keeps its line.
  std::ofstream(options.output_dir + "/color_resynth.jsonl", std::ios::app) << result.report << '\n';
  result.timing = std::move(score);
  return result;
}
}  // namespace livehd::placement
