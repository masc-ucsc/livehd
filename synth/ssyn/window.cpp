// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <format>
#include <set>

#include "absl/container/flat_hash_set.h"
#include "attr_carry.hpp"
#include "cell.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "synth/ware/identity.hpp"
#include "timer.hpp"

namespace livehd::ssyn {
namespace gu = graph_util;
namespace {
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
using Key = std::pair<std::string, std::string>;
struct Member {
  unsigned type;
  Node node;
  std::map<unsigned, unsigned> instances;
  float slack = std::numeric_limits<float>::infinity();
  bool fixed = false;
};
using Members = std::map<Key, Member>;

bool protected_pin(Pin p) { return p.is_invalid() || p.is_const() || gu::signal_roles_of(p) || gu::preroute_net_excluded(p); }
struct Wiring {
  std::vector<Pin> leaves, drivers;
  std::vector<std::vector<Pin>> readers;
};
// Read the exact definition again on every private copy. A missing pin,
// changed connection or newly escaping value invalidates the transaction.
// Edits on other windows can replace the drivers of the leaves. Identify a
// leaf by the pins it feeds then, never by the name of its driver.
std::optional<Wiring> read(Window& w, const Library& lib, const std::vector<Node>& nodes, bool check) {
  Wiring info;

  std::vector<Pin> leaves(check ? w.count() : 0);
  for (unsigned i = 0; i < nodes.size(); ++i) {
    auto& step = w.original.steps[i];
    const auto& t = lib.types[step.type];
    auto io = nodes[i].get_subnode_io();
    if (!io || io->get_graph() || io->get_name() != t.name) {
      return {};
    }
    for (unsigned l = 0; l < 2; ++l) {
      Pin p;
      if (l < t.outputs.size()) {
        p = nodes[i].get_driver_pin(t.outputs[l]);
        if (p.is_valid() && protected_pin(p)) {
          return {};
        }
      }
      info.drivers.push_back(p);
    }
  }
  for (unsigned i = 0; i < nodes.size(); ++i) {
    const auto& t = lib.types[w.original.steps[i].type];
    for (unsigned j = 0; j < t.inputs.size(); ++j) {
      auto sink = nodes[i].get_sink_pin(t.inputs[j]);
      if (sink.is_invalid() || sink.get_driver_pins().size() != 1) {
        return {};
      }
      auto p = sink.get_driver_pin();
      if (protected_pin(p)) {
        return {};
      }
      if (check) {
        const auto src = w.original.steps[i].pins.at(j);
        auto& expected = src < w.count() ? leaves[src] : info.drivers.at(src - w.net(0));
        if (src < w.count() && expected.is_invalid()) {
          expected = p;
        }
        if (expected != p) {
          return {};
        }
        continue;
      }
      if (std::ranges::find(info.drivers, p) == info.drivers.end() && std::ranges::find(leaves, p) == leaves.end()) {
        leaves.push_back(p);
      }
    }
  }
  if (leaves.empty() || leaves.size() > 32 || std::ranges::any_of(leaves, [](const auto& p) { return p.is_invalid(); })) {
    return {};
  }
  // Stable pin order improves the locality of symmetric group splits.
  if (!check) {
    std::stable_sort(leaves.begin(), leaves.end(), [](const auto& a, const auto& b) {
      return std::pair{std::string(a.get_master_node().get_name()), std::string(a.get_pin_name())}
             < std::pair{std::string(b.get_master_node().get_name()), std::string(b.get_pin_name())};
    });
  }
  info.leaves = leaves;
  w.inputs.resize(leaves.size());
  Pins depth(w.net(nodes.size())), logic(depth.size());
  for (unsigned i = 0; i < nodes.size(); ++i) {
    auto& step = w.original.steps[i];
    if (!check) {
      step.pins.clear();
      for (auto& name : lib.types[step.type].inputs) {
        auto p = nodes[i].get_sink_pin(name).get_driver_pin();
        auto it = std::ranges::find(leaves, p);
        step.pins.push_back(it != leaves.end() ? it - leaves.begin() : w.net(0) + (std::ranges::find(info.drivers, p) - info.drivers.begin()));
      }
    }
    unsigned level = 0, logic_level = 0;
    for (auto src : step.pins) {
      if (src >= w.net(i)) {
        return {};
      }
      level = std::max(level, depth[src]);
      logic_level = std::max(logic_level, logic[src]);
    }
    // Reconvergence can make a different path longest when buffers are free.
    const auto& t = lib.types[step.type];
    const bool buffer = t.is_buffer();
    logic[w.net(i)] = logic[w.net(i, 1)] = logic_level + !buffer;
    depth[w.net(i)] = depth[w.net(i, 1)] = level + 1;
  }
  Pins outputs;
  for (unsigned i = 0; i < info.drivers.size(); ++i) {
    auto p = info.drivers[i];
    if (p.is_invalid()) {
      continue;
    }
    std::vector<Pin> outside;
    for (auto e : p.out_edges()) {
      if (std::ranges::find(nodes, e.sink.get_master_node()) == nodes.end()) {
        outside.push_back(e.sink);
      }
    }
    if (outside.empty()) {
      continue;
    }
    outputs.push_back(w.net(0) + i);
    w.depth = std::max(w.depth, depth[outputs.back()]);
    w.logic_depth = std::max(w.logic_depth, logic[outputs.back()]);
    info.readers.push_back(std::move(outside));
  }
  if (outputs.empty() || (check && outputs != w.original.outputs)) {
    return {};
  }
  w.original.outputs = outputs;
  w.outputs.resize(outputs.size());
  return info;
}

// Longest combinational path in front of each cell. `none` on or behind a loop.
Pins levels_of(const fast::Netlist& nl) {
  Pins level(nl.cells()), missing(nl.cells()), ready;
  const auto source = [&](unsigned c) {
    const auto& t = nl.types().type(nl.type_of(c));
    return t.sequential || t.memory;
  };
  const auto fanin = [&](unsigned c, auto visit) {
    for (auto p = nl.first_pin(c); p < nl.first_pin(c + 1); ++p) {
      if (!nl.is_driver(p) && nl.net_of(p) != none && nl.driver_of(nl.net_of(p)) != none) {
        visit();
      }
    }
  };
  for (unsigned c = 0; c < nl.cells(); ++c) {
    if (!source(c)) {
      fanin(c, [&] { ++missing[c]; });
    }
    if (!missing[c]) {
      ready.push_back(c);
    }
  }
  std::vector<bool> done(nl.cells());
  while (!ready.empty()) {
    const auto c = ready.back();
    ready.pop_back();
    done[c] = true;
    for (auto p = nl.first_pin(c); p < nl.first_pin(c + 1); ++p) {
      if (!nl.is_driver(p) || nl.net_of(p) == none) {
        continue;
      }
      for (auto sink : nl.sinks_of(nl.net_of(p))) {
        const auto next = nl.cell_of(sink);
        if (source(next)) {
          continue;
        }
        level[next] = std::max(level[next], level[c] + 1);
        if (!--missing[next]) {
          ready.push_back(next);
        }
      }
    }
  }
  for (unsigned c = 0; c < nl.cells(); ++c) {
    if (!done[c]) {
      level[c] = none;
    }
  }
  return level;
}

// Walk the flattened timing graph, including hierarchy crossings. A window
// input must not have any window member in its combinational fanin. A cell no
// deeper than every member cannot have one, so the walk stays near the window.
bool boundary(Window& w, const Library& lib, fast::Synth_timing& timing, const Pins& levels) {
  const auto& nl = *timing.bound().netlist;
  auto& engine = timing.engine();
  std::set<unsigned> inside;
  unsigned shallowest = none;
  for (auto& copy : w.occurrences) {
    inside.insert(copy.begin(), copy.end());
    for (auto c : copy) {
      shallowest = std::min(shallowest, levels[c]);
    }
  }
  Pins pending;
  // Track each occurrence separately. Two unrelated overloaded branches
  // (or loads in different instances) must not add two levels to one path.
  Pins repaired(w.net(w.original.steps.size()));
  for (auto& copy : w.occurrences) {
    for (unsigned i = 0; i < copy.size(); ++i) {
      const auto& step = w.original.steps[i];
      const auto& t = lib.types[step.type];
      unsigned level = 0;
      for (auto src : step.pins) {
        level = std::max(level, repaired[src]);
      }
      // Synth_timing uses corner zero for setup. Include wire and port
      // capacitance, and charge each overloaded driver once, even at FO1.
      for (unsigned lane = 0; lane < t.outputs.size(); ++lane) {
        auto pin = nl.pin(copy[i], t.outputs[lane]);
        if (pin == none) {
          return false;
        }
        const auto net = nl.net_of(pin);
        const float limit = nl.types().max_capacitance(nl.type_of(copy[i]), nl.local_of(pin), 0);
        const bool overload = net != none && !nl.untimed(pin) && limit > 0 && engine.net_load_ff(net, 0) > limit;
        // A virtual tree has already reduced the driver load seen by STA.
        // Give the depth sweep one repair level even on a now-legal net.
        const bool tree = net != none && engine.timed_as_tree(net);
        repaired[w.net(i, lane)] = level + 1 + (overload || tree);
      }
      for (unsigned j = 0; j < step.pins.size(); ++j) {
        auto src = step.pins[j];
        if (src >= w.count()) {
          continue;
        }
        auto pin = nl.pin(copy[i], t.inputs[j]);
        if (pin == none || nl.net_of(pin) == none) {
          return false;
        }
        auto driver = nl.driver_of(nl.net_of(pin));
        if (driver == none || engine.clock_network(driver)) {
          return false;
        }
        pending.push_back(nl.cell_of(driver));
        auto& data = w.inputs[src];
        data.driver = nl.type_of(nl.cell_of(driver));
        for (unsigned edge = 0; edge < 2; ++edge) {
          data.slew = std::max(data.slew, engine.slew(pin, 0, edge));
          for (size_t g = 0; g < engine.groups(); ++g) {
            data.arrival = std::max(data.arrival, engine.arrival(pin, 0, edge, g));
          }
        }
      }
    }
    for (unsigned j = 0; j < w.outputs.size(); ++j) {
      w.repair_depth = std::max(w.repair_depth, repaired[w.original.outputs[j]]);
      unsigned id = w.original.outputs[j] - w.net(0);
      auto pin = nl.pin(copy[id / 2], lib.types[w.original.steps[id / 2].type].outputs[id % 2]);
      if (pin == none || nl.net_of(pin) == none || engine.clock_network(pin)) {
        return false;
      }
      auto& data = w.outputs[j];
      unsigned readers = 0;
      float internal = 0;
      for (auto p : nl.sinks_of(nl.net_of(pin))) {
        if (inside.contains(nl.cell_of(p))) {
          auto type = nl.type_of(nl.cell_of(p));
          internal += std::max(nl.types().pin_cap(type, nl.local_of(p), 0, 0), nl.types().pin_cap(type, nl.local_of(p), 0, 1));
        } else {
          ++readers;
          for (unsigned edge = 0; edge < 2; ++edge) {
            for (size_t g = 0; g < engine.groups(); ++g) {
              data.required = std::min(data.required, engine.required(p, 0, edge, g));
            }
          }
        }
      }
      data.readers = std::max(data.readers, readers);
      data.load = std::max(data.load, engine.net_load_ff(nl.net_of(pin), 0) - internal);
    }
  }
  absl::flat_hash_set<unsigned> visited;
  while (!pending.empty()) {
    unsigned c = pending.back();
    pending.pop_back();
    if (inside.contains(c)) {
      return false;
    }
    // Cells a kept trial added have no level. Follow them.
    if (c < levels.size() && levels[c] != none && shallowest != none && levels[c] <= shallowest) {
      continue;
    }
    const auto& t = nl.types().type(nl.type_of(c));
    if (t.sequential || t.memory || !visited.insert(c).second) {
      continue;
    }
    for (auto pin = nl.first_pin(c); pin < nl.first_pin(c + 1); ++pin) {
      if (nl.is_driver(pin) || nl.net_of(pin) == none) {
        continue;
      }
      auto d = nl.driver_of(nl.net_of(pin));
      if (d != none) {
        pending.push_back(nl.cell_of(d));
      }
    }
  }
  return true;
}
using Item = Members::value_type;
struct Cone_cell {
  Item* item;
  Pins fanin, users;
  unsigned endpoints = 0;
  unsigned cones = 0;
  bool covered = false;
};

// Count distinct reachable endpoints, not paths through reconvergent logic.
// Four is the largest sharing threshold. Once reached, further endpoints
// cannot change the decision at this cell or any of its predecessors.
void count_cones(std::vector<Cone_cell>& cells) {
  Pins visited(cells.size(), none), pending;
  for (unsigned i = 0; i < cells.size(); ++i) {
    if (!cells[i].endpoints) {
      continue;
    }
    pending.push_back(i);
    while (!pending.empty()) {
      const auto j = pending.back();
      pending.pop_back();
      auto& c = cells[j];
      if (visited[j] == i || c.cones == 4) {
        continue;
      }
      visited[j] = i;
      c.cones = std::min(4u, c.cones + cells[i].endpoints);
      pending.insert(pending.end(), c.fanin.begin(), c.fanin.end());
    }
  }
}

// Two disjoint cones can implement the two lanes of one master. Match
// small, private cones by their boundary nets before discarding singles.
// Sharing counts stay on the real graph. SAT checks both functions.
Pins paired_roots(const std::vector<Cone_cell>& cells, const Library& lib, fast::Synth_timing& timing, unsigned slots) {
  Pins mates(cells.size(), none);
  std::set<unsigned> widths;
  for (const auto& pair : lib.cells.pairs()) {
    widths.insert(pair.inputs.size());
  }
  if (widths.empty()) {
    return mates;
  }
  const auto& nl = *timing.bound().netlist;
  std::map<std::tuple<std::string, int, Pins>, unsigned> first;
  for (unsigned i = 0; i < cells.size(); ++i) {
    if (!cells[i].endpoints || cells[i].covered) {
      continue;
    }
    Pins pending{i};
    std::set<unsigned> inside;
    while (!pending.empty() && inside.size() < slots) {
      const auto& c = cells[pending.back()];
      if (c.covered || c.cones != 1) {
        break;
      }
      pending.pop_back();
      if (inside.insert(c.item->second.instances.begin()->second).second) {
        pending.insert(pending.end(), c.fanin.begin(), c.fanin.end());
      }
    }
    if (!pending.empty() || inside.size() >= slots) {
      continue;
    }
    std::set<unsigned> nets;
    for (auto cell : inside) {
      for (auto p = nl.first_pin(cell); p < nl.first_pin(cell + 1); ++p) {
        if (nl.is_driver(p) || nl.net_of(p) == none) {
          continue;
        }
        auto driver = nl.driver_of(nl.net_of(p));
        if (driver != none && !inside.contains(nl.cell_of(driver))) {
          nets.insert(nl.net_of(p));
        }
      }
    }
    if (!widths.contains(nets.size())) {
      continue;
    }
    auto& item = *cells[i].item;
    auto [at, fresh] = first.try_emplace(std::tuple{item.first.first, gu::color_of(item.second.node), Pins(nets.begin(), nets.end())}, i);
    if (!fresh) {
      mates[i] = at->second;
      mates[at->second] = i;
      first.erase(at);
    }
  }
  return mates;
}

struct Cones {
  std::vector<Cone_cell> cells;
  Pins mates;
  std::vector<bool> queued;  // roots already tried on this structure
};
// Never use a raw node handle as a key across a graph copy.
Cones connect(Members& members, const Library& lib, fast::Synth_timing& timing, const Options& opt, const Covered& covered) {
  Cones result;
  auto& cells = result.cells;
  std::map<Key, unsigned> ids;
  for (auto& item : members) {
    if (item.second.fixed) {
      continue;
    }
    ids.emplace(item.first, cells.size());
    cells.push_back({&item, {}, {}, 0, 0, covered.contains(item.first)});
  }
  for (unsigned i = 0; i < cells.size(); ++i) {
    auto& c = cells[i];
    const auto& node = c.item->second.node;
    for (const auto& name : lib.types[c.item->second.type].outputs) {
      auto pin = node.get_driver_pin(name);
      if (pin.is_invalid()) {
        continue;
      }
      for (auto edge : pin.out_edges()) {
        const auto next = edge.sink.get_master_node();
        const auto it = ids.find({c.item->first.first, std::string(next.get_name())});
        if (it == ids.end() || cells[it->second].item->second.node != next || gu::color_of(next) != gu::color_of(node)) {
          ++c.endpoints;
          continue;
        }
        c.users.push_back(it->second);
        cells[it->second].fanin.push_back(i);
      }
    }
  }
  count_cones(cells);
  result.mates = paired_roots(cells, lib, timing, opt.slots);
  result.queued.resize(cells.size());
  return result;
}

template <class Attempt>
void grow_cones(Cones& graph, const Library& lib, fast::Synth_timing& timing, const Options& opt, Attempt attempt, std::vector<Window>& windows) {
  auto& [cells, mates, queued] = graph;
  auto& engine = timing.engine();
  const float worst = engine.wns();
  const float period = single_period(engine.constraints());
  const auto slack = [&](unsigned i) { return cells[i].item->second.slack; };
  const auto earlier = [&](unsigned i, unsigned j) { return std::pair{slack(i), i} < std::pair{slack(j), j}; };
  std::set<unsigned, decltype(earlier)> roots(earlier);
  for (unsigned i = 0; i < cells.size(); ++i) {
    auto& c = cells[i];
    if (!c.covered && !queued[i] && (c.endpoints || std::ranges::any_of(c.users, [&](auto j) { return cells[j].covered; }))) {
      roots.insert(i);
    }
  }
  std::vector<bool> inside(cells.size());
  while (!roots.empty() && windows.size() < opt.windows) {
    const unsigned root = *roots.begin();
    roots.erase(roots.begin());
    if (cells[root].covered || queued[root]) {
      continue;
    }
    queued[root] = true;
    const float margin = slack(root) - worst;
    const unsigned limit = margin <= 0.05f * period ? 4 : margin <= 0.10f * period ? 3 : 2;
    // Try a small component or a pair of roots with common inputs.
    Pins region{root};
    inside[root] = true;
    const auto grow = [&](unsigned i) {
      if (!inside[i] && !cells[i].covered) {
        inside[i] = true;
        region.push_back(i);
      }
    };
    const auto outside = [&](unsigned i) { return cells[i].endpoints || std::ranges::any_of(cells[i].users, [&](auto j) { return !inside[j]; }); };
    const auto submit = [&]() {
      std::vector<Item*> nodes;
      unsigned shared = 0, logic = 0;
      for (auto i : region) {
        nodes.push_back(cells[i].item);
        shared += i != root && outside(i);
        logic += lib.types[cells[i].item->second.type].inputs.size() > 1;
      }
      if (!logic || nodes.size() < 2 || !attempt(nodes)) {
        return false;
      }
      auto& w = windows.back();
      w.root = cells[root].item->first.second;
      w.slack = slack(root);
      w.sharing_limit = limit;
      w.shared = shared;
      for (auto i : region) {
        cells[i].covered = true;
      }
      return true;
    };
    if (mates[root] != none) {
      grow(mates[root]);
    }
    for (unsigned k = 0; k < region.size() && region.size() <= opt.slots; ++k) {
      for (auto j : cells[region[k]].fanin) {
        grow(j);
      }
      for (auto j : cells[region[k]].users) {
        if (region.size() > opt.slots) {
          break;
        }
        grow(j);
      }
    }
    // A component that fits only because we already covered one branch
    // still has an external user on that branch. Keep the same sharing cut.
    const auto crosses_cut
        = [&](unsigned i) { return i != root && cells[i].cones >= limit && std::ranges::any_of(cells[i].users, [&](auto j) { return cells[j].covered; }); };
    if (region.size() > opt.slots || std::ranges::any_of(region, crosses_cut) || !submit()) {
      while (region.size() > 1) {
        inside[region.back()] = false;
        region.pop_back();
      }
      // The last internal user absorbs its predecessor even if many
      // endpoints share the root. Otherwise keep escaping functions and
      // let SAT consider a separate implementation for the critical branch.
      while (region.size() < opt.slots) {
        unsigned best = none;
        for (auto i : region) {
          for (auto j : cells[i].fanin) {
            const auto& pred = cells[j];
            if (inside[j] || pred.covered) {
              continue;
            }
            // On a large design almost every gate of the worst path is
            // shared. A sharing cut would leave no two of them together, so
            // the critical path of a near-critical root crosses it. The other
            // readers keep their functions as further outputs.
            const bool on_path = limit == 4 && slack(j) <= slack(root) + 1e-3f * period;
            if (!on_path && pred.cones >= limit && outside(j)) {
              continue;
            }
            if (best == none || earlier(j, best)) {
              best = j;
            }
          }
        }
        if (best == none) {
          break;
        }
        grow(best);
      }
      while (region.size() > 1 && !submit()) {
        inside[region.back()] = false;
        region.pop_back();
      }
    }
    // Every cut becomes a potential sub-cone, including cuts forced by
    // the input, cell or convexity limits.
    for (auto i : region) {
      for (auto j : cells[i].fanin) {
        if (!inside[j] && !cells[j].covered && !queued[j]) {
          roots.insert(j);
        }
      }
    }
    for (auto i : region) {
      inside[i] = false;
    }
  }
}
}  // namespace

struct Selector::State {
  fast::Synth_timing& timing;
  const Library& lib;
  Members members;
  Pins levels;
  std::optional<Cones> cones;
  std::set<Key> taken;
};
Selector::~Selector() = default;
Selector::Selector(fast::Synth_timing& timing, const Library& lib, const Options& opt, const Covered& covered)
    : state(new State{timing, lib, {}, levels_of(*timing.bound().netlist), {}, {}}) {
  const auto& bound = timing.bound();
  const auto& nl = *bound.netlist;
  auto& members = state->members;
  for (unsigned c = 0; c < nl.cells(); ++c) {
    auto node = bound.cell_node[c];
    if (node.is_invalid() || gu::type_op_of(node) != Ntype_op::Sub || node.get_name().empty()) {
      continue;
    }
    const auto& t = nl.types().type(nl.type_of(c));
    auto it = lib.index.find(t.name);
    if (it == lib.index.end() || t.sequential || t.memory) {
      continue;
    }
    Key key{std::string(node.get_graph()->get_name()), std::string(node.get_name())};
    auto [at, fresh] = members.try_emplace(key, Member{it->second, node, {}});
    auto& entry = at->second;
    const unsigned context = bound.cell_context.empty() ? 0 : bound.cell_context[c];
    if (!bound.target_editable(c) || ware::identify(node.get_name()) || entry.node != node || !entry.instances.emplace(context, c).second) {
      entry.fixed = true;
    }
    for (const auto& name : lib.types[it->second].outputs) {
      auto pin = nl.pin(c, name);
      if (pin == none || timing.engine().clock_network(pin)) {
        entry.fixed = true;
      }
    }
  }
  if (opt.cones) {
    state->cones = connect(members, lib, timing, opt, covered);
  }
}

std::vector<Window> Selector::next(const Options& opt, unsigned skip) {
  auto& [timing, lib, members, levels, graph, taken] = *state;
  const auto& nl = *timing.bound().netlist;
  timing.engine().settle();
  for (auto& [key, entry] : members) {
    entry.slack = std::numeric_limits<float>::infinity();
    for (const auto& [context, c] : entry.instances) {
      for (const auto& name : lib.types[entry.type].outputs) {
        if (const auto pin = nl.pin(c, name); pin != none) {
          entry.slack = std::min(entry.slack, timing.engine().slack(pin));
        }
      }
    }
  }
  std::vector<Window> windows;
  if (!graph) {
    taken.clear();
  }
  unsigned seen = 0;
  auto attempt = [&](std::vector<Item*> set) {
    if (set.empty()) {
      return false;
    }
    Window w;
    w.module = set.front()->first.first;
    std::vector<Node> nodes;
    w.occurrences.resize(set.front()->second.instances.size());
    while (!set.empty()) {
      auto ready = std::ranges::find_if(set, [&](auto item) {
        auto& e = item->second;
        for (auto& name : lib.types[e.type].inputs) {
          auto p = e.node.get_sink_pin(name);
          if (p.is_invalid() || p.get_driver_pins().size() != 1) {
            continue;
          }
          auto d = p.get_driver_pin();
          if (!d.is_invalid() && !d.is_const() && std::ranges::any_of(set, [&](auto pred) { return pred->second.node == d.get_master_node(); })) {
            return false;
          }
        }
        return true;
      });
      if (ready == set.end()) {
        return false;
      }
      auto& [key, e] = **ready;
      if (taken.contains(key) || e.instances.size() != w.occurrences.size()) {
        return false;
      }
      w.names.push_back(key.second);
      nodes.push_back(e.node);
      w.original.steps.push_back({e.type, {}});
      w.area += lib.types[e.type].area;
      unsigned k = 0;
      for (auto& [context, c] : e.instances) {
        w.occurrences[k++].push_back(c);
      }
      set.erase(ready);
    }
    if (!read(w, lib, nodes, false) || w.count() > opt.inputs || !boundary(w, lib, timing, levels)) {
      return false;
    }
    for (auto& name : w.names) {
      taken.emplace(w.module, name);
    }
    if (seen++ < skip) {
      return true;
    }
    w.truth = exhaustive(lib, w, w.original);
    windows.push_back(std::move(w));
    return true;
  };
  if (graph) {
    grow_cones(*graph, lib, timing, opt, attempt, windows);
    return windows;
  }
  std::map<std::pair<std::string, int>, std::vector<Item*>> groups;
  for (auto& it : members) {
    if (!it.second.fixed) {
      groups[{it.first.first, gu::color_of(it.second.node)}].push_back(&it);
    }
  }
  std::vector<Item*> roots;
  for (auto& [key, group] : groups) {
    if (group.size() <= 2 * opt.slots && attempt(group)) {
      if (windows.size() >= opt.windows) {
        break;
      }
      continue;
    }
    roots.insert(roots.end(), group.begin(), group.end());
  }
  auto costly = roots;
  std::stable_sort(roots.begin(), roots.end(), [](auto a, auto b) { return a->second.slack < b->second.slack; });
  std::stable_sort(costly.begin(), costly.end(), [&](auto a, auto b) { return lib.types[a->second.type].area > lib.types[b->second.type].area; });
  for (unsigned i = 0; i < roots.size() && windows.size() < opt.windows; ++i) {
    for (auto root : {roots[i], costly[i]}) {
      if (taken.contains(root->first) || windows.size() >= opt.windows) {
        continue;
      }
      std::vector<Item*> region{root};
      for (unsigned j = 0; j < region.size() && region.size() < opt.slots; ++j) {
        auto& e = region[j]->second;
        for (auto& name : lib.types[e.type].inputs) {
          auto p = e.node.get_sink_pin(name);
          if (p.is_invalid() || p.get_driver_pins().size() != 1) {
            continue;
          }
          auto d = p.get_driver_pin();
          if (protected_pin(d)) {
            continue;
          }
          auto node = d.get_master_node();
          auto it = members.find({root->first.first, std::string(node.get_name())});
          if (it != members.end() && !it->second.fixed && it->second.node == node && gu::color_of(node) == gu::color_of(e.node) && !taken.contains(it->first)
              && std::ranges::find(region, &*it) == region.end()) {
            region.push_back(&*it);
          }
          if (region.size() >= opt.slots) {
            break;
          }
        }
      }
      while (!region.empty() && !attempt(region)) {
        region.pop_back();
      }
    }
  }
  return windows;
}

bool install(hhds::GraphLibrary& library, const Library& lib, const Window& window, const Plan& p, unsigned revision, Covered& inserted, Instances& instances) {
  auto w = window;
  auto io = library.find_io(w.module);
  if (!io || !io->get_graph()) {
    return false;
  }
  auto& graph = *io->get_graph();
  auto [known, fresh] = instances.try_emplace(w.module);
  auto& named = known->second;
  if (fresh) {
    for (auto node : graph.body().nodes()) {
      if (!node.get_name().empty()) {
        named.emplace(std::string(node.get_name()), node);
      }
    }
  }
  std::vector<Node> nodes;
  for (auto& name : w.names) {
    if (!named.contains(name)) {
      return false;
    }
    nodes.push_back(named.at(name));
  }
  auto info = read(w, lib, nodes, true);
  if (!info) {
    return false;
  }
  if (w.count() <= simulation_limit && exhaustive(lib, w, p) != w.truth) {
    return false;
  }
  auto values = info->leaves;
  values.resize(w.net(p.steps.size()));
  auto source = [&](unsigned k) {
    if (k == w.count() || k == w.count() + 1) {
      if (values[k].is_invalid()) {
        values[k] = gu::create_const(graph, *Dlop::create_integer(k - w.count()));
      }
    }
    return values.at(k);
  };
  unsigned serial = 0;
  for (unsigned i = 0; i < p.steps.size(); ++i) {
    const auto& step = p.steps[i];
    const auto& t = lib.types[step.type];
    auto decl = library.find_io(t.name);
    if (!decl) {
      decl = library.create_io(t.name);
      hhds::Port_id id = 1;
      for (const auto& name : t.inputs) {
        decl->add_input(name, id++);
        decl->set_bits(name, 1);
      }
      for (const auto& name : t.outputs) {
        decl->add_output(name, id++);
        decl->set_bits(name, 1);
      }
    }
    if (decl->get_graph()) {
      return false;
    }
    auto node = gu::create_typed_node(graph, Ntype_op::Sub);
    node.set_subnode(decl);
    gu::carry_node_attrs(nodes.back(), node, {.names = false});
    std::string name;
    do {
      name = std::format("ss{}_{}", revision, serial++);
    } while (named.contains(name));
    node.attr(hhds::attrs::name).set(name);
    named.emplace(name, node);
    inserted.emplace(window.module, name);
    for (unsigned j = 0; j < step.pins.size(); ++j) {
      source(step.pins[j]).connect_sink(node.create_sink_pin(t.inputs[j]));
    }
    for (unsigned l = 0; l < t.outputs.size(); ++l) {
      auto pin = node.create_driver_pin(t.outputs[l]);
      gu::set_ubits(pin, 1);
      values[w.net(i, l)] = pin;
    }
  }
  for (unsigned j = 0; j < w.outputs.size(); ++j) {
    auto old = info->drivers[w.original.outputs[j] - w.net(0)], out = source(p.outputs[j]);
    if (p.outputs[j] >= w.net(0)) {
      gu::carry_pin_attrs(old, out, {.names = false});
    }
    for (auto sink : info->readers[j]) {
      sink.del_sink(old);
      out.connect_sink(sink);
    }
  }
  for (const auto& name : w.names) {
    named.erase(name);
  }
  for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
    it->del_node();
  }
  return true;
}
}  // namespace livehd::ssyn
