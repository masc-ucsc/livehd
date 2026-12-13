// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_pairs.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <utility>

#include "attr_carry.hpp"
#include "cell.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/timing/bind_graph.hpp"

namespace livehd::tmap {
namespace {
namespace gu = graph_util;
namespace fast = timing::fast;
using Pin = hhds::Pin_class;
using Node = hhds::Node_class;
struct Single {
  Node node;
  Pin out;
  std::vector<Pin> inputs;
  Lane_kind kind;
  double area;
  bool used = false;
};

// NAND and NOR are commutative. Try both pin orders on each lane when a physical pin is shared.
std::vector<Pin> bind_lanes(const Paired_cell& pair, const std::array<Single*, 2>& lanes) {
  const unsigned orders = pair.inputs.size() == 2 || pair.inputs.size() == 3 ? 4 : 1;
  for (unsigned order = 0; order < orders; ++order) {
    std::vector<Pin> drivers(pair.inputs.size());
    bool consistent = true;
    for (unsigned l = 0; l < 2; ++l) {
      const auto& pins = pair.lanes[l].pins;
      for (unsigned k = 0; k < pins.size(); ++k) {
        auto& driver = drivers[pins[k]];
        const auto input = lanes[l]->inputs[k ^ ((order >> l) & 1)].get_driver_pin();
        consistent &= driver.is_invalid() || driver == input;
        driver = input;
      }
    }
    if (consistent) {
      return drivers;
    }
  }
  return {};
}

std::optional<Lane_kind> kind_of(const Gate& gate) {
  if (gate.pins == 1 && gate.truth == kVar[0]) {
    return Lane_kind::buffer;
  }
  if (gate.pins == 1 && gate.truth == ~kVar[0]) {
    return Lane_kind::inverter;
  }
  if (gate.pins == 2 && gate.truth == ~(kVar[0] & kVar[1])) {
    return Lane_kind::nand2;
  }
  if (gate.pins == 2 && gate.truth == ~(kVar[0] | kVar[1])) {
    return Lane_kind::nor2;
  }
  return std::nullopt;
}

// A packed instance must remain a DAG node as well as having two independent functions.
// Stop on an unknown cone or on exhausting the local search budget.
bool independent(const Single& a, const Single& b) {
  std::vector<Pin> todo;
  for (const auto* gate : {&a, &b}) {
    for (const auto& input : gate->inputs) {
      todo.push_back(input.get_driver_pin());
    }
  }
  std::set<uint64_t> seen;
  while (!todo.empty()) {
    const auto pin = todo.back();
    todo.pop_back();
    if (pin.is_invalid() || pin.is_const()) {
      continue;
    }
    const auto node = pin.get_master_node();
    if (node == a.node || node == b.node || seen.size() >= 64) {
      return false;
    }
    if (!node.is_input_node() && seen.insert(node.get_debug_nid()).second) {
      for (const auto sink : node.inp_sorted_pins()) {
        todo.push_back(sink.get_driver_pin());
      }
    }
  }
  return true;
}

struct Edit {
  Node packed;
  std::array<Node, 2> original;
  std::vector<std::pair<Pin, Pin>> detached;
  void undo() {
    packed.del_node();
    for (const auto& [driver, sink] : detached) {
      driver.connect_sink(sink);
    }
  }
};

struct Score {
  float worst = 0, total = 0;
  uint64_t electrical = 0;
  size_t unsupported = 0;
  double excess = 0, area = 0;
  std::vector<std::pair<float, float>> hold;
};
Score score(hhds::Graph& top, const fast::Report_inputs& inputs, const std::vector<Edit>& edits = {}) {
  std::set<std::pair<hhds::Gid, uint64_t>> detached;
  for (const auto& edit : edits) {
    for (const auto& node : edit.original) {
      detached.emplace(node.get_graph()->get_gid(), node.get_debug_nid());
    }
  }
  fast::Synth_timing session(top, inputs);
  auto& engine = session.engine();
  const auto& bound = session.bound();
  Score s;
  s.worst = engine.wns();
  s.total = engine.tns();
  s.unsupported = session.unsupported().size();
  s.excess = engine.report().electrical_excess;
  for (const auto& clock : engine.report().clocks) {
    s.hold.emplace_back(clock.hold_wns_ps, clock.hold_tns_ps);
  }
  for (uint32_t c = 0; c < bound.netlist->cells(); ++c) {
    const auto& node = bound.cell_node[c];
    if (node.is_valid() && !detached.contains({node.get_graph()->get_gid(), node.get_debug_nid()})) {
      s.area += bound.netlist->types().type(bound.netlist->type_of(c)).area;
    }
  }
  for (uint32_t p = 0; p < bound.netlist->pins(); ++p) {
    if (bound.netlist->net_of(p) != fast::no_index) {
      s.electrical += engine.pin_electrical(p).count;
    }
  }
  return s;
}

bool fits(const Score& old, const Score& now) {
  const auto safe = [](float a, float b) { return (!std::isfinite(a) && !std::isfinite(b)) || (std::isfinite(b) && b >= a - 0.001f); };
  if (old.hold.size() != now.hold.size() || now.excess > old.excess) {
    return false;
  }
  for (size_t i = 0; i < old.hold.size(); ++i) {
    if (!safe(std::min(0.f, old.hold[i].first), now.hold[i].first) || !safe(old.hold[i].second, now.hold[i].second)) {
      return false;
    }
  }
  return safe(old.worst, now.worst) && safe(old.total, now.total) && now.electrical <= old.electrical && now.unsupported <= old.unsupported;
}
}  // namespace

Pair_stats pack_design_pairs(hhds::GraphLibrary& library, std::string_view top, const fast::Report_inputs& inputs, const Match_library& cells,
                             const Pair_options& options) {
  Pair_stats stats;
  std::optional<liberty::timing::Library> timing;
  if (options.timing) {
    timing = liberty::timing::parse(inputs.liberty_text);
  }
  auto pairs = paired_cells(inputs.liberty_text, timing ? &*timing : nullptr);
  std::erase_if(
      pairs, [&](const auto& pair) { return !(pair.inputs.size() == 1 ? options.buffers : options.logic) || (options.available && !options.available(pair)); });
  if (pairs.empty()) {
    return stats;
  }
  std::map<std::string, uint32_t, std::less<>> types;
  for (uint32_t id = 0; id < cells.size(); ++id) {
    if (kind_of(cells.gate(id))) {
      types.emplace(cells.gate(id).name, id);
    }
  }
  const auto top_io = library.find_io(top);
  if (!top_io || !top_io->get_graph()) {
    throw std::runtime_error(std::format("design pairing: no module {}", top));
  }
  auto root = top_io->get_graph();
  std::set<hhds::Graph*> seen;
  std::vector<hhds::Graph*> pending{root.get()};
  std::vector<Edit> edits;
  std::optional<Score> before;
  while (!pending.empty()) {
    auto& graph = *pending.back();
    pending.pop_back();
    if (!seen.insert(&graph).second || graph.has_attr(attrs::hier_color)) {
      continue;
    }
    std::vector<Single> singles;
    std::set<std::string> names;
    for (auto node : graph.body().nodes(hhds::Node_order::forward)) {
      if (gu::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      names.emplace(node.get_name());
      const auto io = node.get_subnode_io();
      if (!io) {
        continue;
      }
      if (const auto child = io->get_graph()) {
        pending.push_back(child.get());
        continue;
      }
      const auto at = types.find(io->get_name());
      if (at == types.end()) {
        continue;
      }
      const auto& type = cells.cells().type(at->second);
      const auto out = node.get_driver_pin(type.output);
      if (out.is_invalid() || out.out_edges().empty() || gu::signal_roles_of(out) || gu::preroute_net_excluded(out)
          || (options.max_fanout >= 2 && out.out_edges().size() > options.max_fanout)) {
        continue;
      }
      Single single{node, out, {}, *kind_of(cells.gate(at->second)), type.area};
      for (const auto& input : type.inputs) {
        const auto pin = node.get_sink_pin(input);
        if (pin.is_invalid() || pin.get_driver_pins().size() != 1 || pin.get_driver_pin().is_const() || gu::signal_roles_of(pin.get_driver_pin())) {
          break;
        }
        single.inputs.push_back(pin);
      }
      if (single.inputs.size() == type.inputs.size()) {
        singles.push_back(std::move(single));
      }
    }

    // Try a bounded neighborhood in graph order. For buffers, look up siblings at the same source
    // even when their consumers are far apart in that order.
    std::map<uint64_t, std::vector<size_t>> siblings;
    for (size_t j = 0; j < singles.size(); ++j) {
      auto& b = singles[j];
      const bool fork = b.inputs.size() == 1;
      auto& candidates = siblings[fork ? b.inputs.front().get_driver_pin().get_debug_pid() : 0];
      for (auto it = candidates.rbegin(); it != candidates.rend() && !b.used; ++it) {
        auto& a = singles[*it];
        if (a.used || gu::node_color_of(a.node) != gu::node_color_of(b.node) || a.inputs.size() != b.inputs.size()) {
          continue;
        }
        for (const auto& pair : pairs) {
          if (pair.area >= a.area + b.area || (pair.inputs.size() == 1) != fork) {
            continue;
          }
          std::array<Single*, 2> lanes{&a, &b};
          if (pair.lanes[0].kind != a.kind) {
            std::swap(lanes[0], lanes[1]);
          }
          if (pair.lanes[0].kind != lanes[0]->kind || pair.lanes[1].kind != lanes[1]->kind) {
            continue;
          }
          const auto legal = [&](unsigned i) { return pair.lanes[i].fits(lanes[i]->out.out_edges().size()); };
          if (!legal(0) || !legal(1)) {
            std::swap(lanes[0], lanes[1]);
            if (lanes[0]->kind != lanes[1]->kind || !legal(0) || !legal(1)) {
              continue;
            }
          }
          auto drivers = bind_lanes(pair, lanes);
          if (drivers.empty() || (!fork && !independent(a, b))) {
            continue;
          }
          ++stats.candidates;
          auto io = library.find_io(pair.name);
          if (!io) {
            io = library.create_io(pair.name);
            hhds::Port_id pid = 1;
            for (const auto& pin : pair.inputs) {
              io->add_input(pin, pid++);
              io->set_bits(pin, 1);
            }
            for (const auto& lane : pair.lanes) {
              io->add_output(lane.output, pid++);
              io->set_bits(lane.output, 1);
            }
          } else if (io->get_graph() || io->get_input_pin_decls().size() != pair.inputs.size() || io->get_output_pin_decls().size() != 2
                     || !std::ranges::equal(io->get_input_pin_decls(), pair.inputs,
                                            [](const auto& decl, const auto& name) { return decl.name == name && decl.bits == 1; })
                     || !std::ranges::equal(io->get_output_pin_decls(), pair.lanes,
                                            [](const auto& decl, const auto& lane) { return decl.name == lane.output && decl.bits == 1; })) {
            continue;
          }
          if (options.timing && !before) {
            before = score(*root, inputs);
          }
          auto node = gu::create_typed_node(graph, Ntype_op::Sub);
          node.set_subnode(io);
          gu::carry_node_attrs(a.node, node, {.names = false});
          auto name = std::format("pair{}_{}", edits.size(), pair.name);
          while (!names.insert(name).second) {
            name += "_";
          }
          node.attr(hhds::attrs::name).set(name);
          Edit edit{
              node, {a.node, b.node},
               {}
          };
          for (unsigned k = 0; k < drivers.size(); ++k) {
            drivers[k].connect_sink(node.create_sink_pin(pair.inputs[k]));
          }
          for (unsigned l = 0; l < 2; ++l) {
            const auto output = node.create_driver_pin(pair.lanes[l].output);
            const auto old = lanes[l]->out;
            gu::carry_pin_attrs(old, output, {.names = false});
            gu::set_ubits(output, 1);
            for (const auto& edge : old.out_edges()) {
              edit.detached.emplace_back(old, edge.sink);
              edge.sink.del_sink(old);
              output.connect_sink(edge.sink);
            }
            for (const auto& input : lanes[l]->inputs) {
              const auto driver = input.get_driver_pin();
              edit.detached.emplace_back(driver, input);
              input.del_sink(driver);
            }
          }
          edits.push_back(std::move(edit));
          stats.saved += a.area + b.area - pair.area;
          stats.buffers += fork;
          stats.logic += !fork;
          a.used = b.used = true;
          break;
        }
      }
      if (!b.used) {
        if (candidates.size() >= 16) {
          candidates.erase(candidates.begin());
        }
        candidates.push_back(j);
      }
    }
  }
  if (before) {
    const auto after = score(*root, inputs, edits);
    if (!fits(*before, after)) {
      for (auto it = edits.rbegin(); it != edits.rend(); ++it) {
        it->undo();
      }
      return {.candidates = stats.candidates, .reverted = true};
    }
    stats.design_area = after.area;
    stats.wns = after.worst;
    stats.tns = after.total;
  }
  for (auto& edit : edits) {
    for (auto& node : edit.original) {
      node.del_node();
    }
  }
  return stats;
}
}  // namespace livehd::tmap
