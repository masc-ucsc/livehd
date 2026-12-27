// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "port_influence.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <map>
#include <optional>
#include <utility>

#include "cell.hpp"
#include "node_util.hpp"

namespace livehd::port_influence {

namespace gu = livehd::graph_util;

namespace {

constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();

// A graph in compressed rows: `to[first[v] .. first[v+1])` are v's successors.
struct Rows {
  std::vector<uint32_t> first{0};
  std::vector<uint32_t> to;
  [[nodiscard]] uint32_t size() const { return static_cast<uint32_t>(first.size() - 1); }
};

// Strongly connected component of every vertex, numbered so that an edge never
// goes from a lower to a higher component (Tarjan's order, explicit stack).
std::vector<uint32_t> components(const Rows& g, uint32_t& n_comp) {
  const uint32_t n = g.size();
  std::vector<uint32_t> comp(n, kNone), low(n, 0), index(n, kNone), open;
  std::vector<std::pair<uint32_t, uint32_t>> stk;  // (vertex, next edge)
  uint32_t next = 0;
  n_comp = 0;
  for (uint32_t root = 0; root < n; ++root) {
    if (index[root] != kNone) {
      continue;
    }
    stk.emplace_back(root, g.first[root]);
    index[root] = low[root] = next++;
    open.push_back(root);
    while (!stk.empty()) {
      auto& [v, e] = stk.back();
      if (e < g.first[v + 1]) {
        const uint32_t w = g.to[e++];
        if (index[w] == kNone) {
          index[w] = low[w] = next++;
          open.push_back(w);
          stk.emplace_back(w, g.first[w]);
        } else if (comp[w] == kNone) {
          low[v] = std::min(low[v], index[w]);
        }
        continue;
      }
      const uint32_t done = v;
      stk.pop_back();
      if (!stk.empty()) {
        low[stk.back().first] = std::min(low[stk.back().first], low[done]);
      }
      if (low[done] == index[done]) {
        for (uint32_t w = kNone; w != done;) {
          w = open.back();
          open.pop_back();
          comp[w] = n_comp;
        }
        ++n_comp;
      }
    }
  }
  return comp;
}

}  // namespace

const std::vector<hhds::Port_id>& Def_influence::inputs_of(hhds::Port_id output) const {
  static const std::vector<hhds::Port_id> none;
  const auto it = set_of_output.find(output);
  return it == set_of_output.end() ? none : sets[it->second];
}

const Def_influence& Cache::of(const std::shared_ptr<hhds::Graph>& g) {
  if (const auto it = memo_.find(g.get()); it != memo_.end()) {
    return *it->second;
  }
  if (busy_.contains(g.get())) {
    // A definition instantiated below itself: every input, conservatively. Kept
    // apart from the real table the outer visit is computing.
    auto& all = reentered_[g.get()];
    if (!all) {
      all = std::make_unique<Def_influence>();
      all->sets.emplace_back();
      for (const auto& d : g->get_io()->get_input_pin_decls()) {
        all->sets[0].push_back(d.port_id);
      }
      std::ranges::sort(all->sets[0]);
      for (const auto& d : g->get_io()->get_output_pin_decls()) {
        all->set_of_output.emplace(d.port_id, 0);
      }
    }
    return *all;
  }
  struct Busy {  // released on a throwing on_steps too
    absl::flat_hash_set<const hhds::Graph*>& set;
    const hhds::Graph* graph;
    Busy(absl::flat_hash_set<const hhds::Graph*>& s, const hhds::Graph* gr) : set(s), graph(gr) { set.insert(graph); }
    ~Busy() { set.erase(graph); }
    Busy(const Busy&) = delete;
    Busy& operator=(const Busy&) = delete;
  };
  auto res = std::make_unique<Def_influence>();
  {
    const Busy busy(busy_, g.get());
    if (g->get_io() != nullptr) {
      compute(g.get(), *res);
    }
  }
  return *memo_.emplace(g.get(), std::move(res)).first->second;
}

void Cache::compute(hhds::Graph* g, Def_influence& res) {
  // Vertices: a cell, one (instance, input set) pair per distinct set its read
  // outputs have, a graph input. An edge v -> w reads "v depends on w".
  struct Instance {
    std::vector<hhds::Pin_class> sinks;  // by port id
    const Def_influence* def = nullptr;
    absl::flat_hash_map<uint32_t, uint32_t> vertex_of_set;
  };
  struct Vertex {  // neither cell nor instance: a graph input, or an output's `joins` row
    hhds::Node_class cell;
    const Instance* instance = nullptr;
    uint32_t set = 0;  // of the instance
  };
  std::vector<Vertex> vertices;
  absl::flat_hash_map<hhds::Class_index, uint32_t> cells;
  absl::flat_hash_map<hhds::Port_id, uint32_t> inputs;
  absl::flat_hash_map<hhds::Class_index, std::unique_ptr<Instance>> instances;

  // The vertex behind driver `d`; kNone when no input can be.
  auto vertex_of = [&](const hhds::Pin_class& d) -> uint32_t {
    if (d.is_invalid() || d.is_const()) {
      return kNone;
    }
    const auto fresh_id = static_cast<uint32_t>(vertices.size());
    if (gu::is_graph_input_pin(d)) {
      const auto [it, fresh] = inputs.try_emplace(d.get_port_id(), fresh_id);
      if (fresh) {
        vertices.push_back({.cell = {}});  // reads nothing
      }
      return it->second;
    }
    const auto node = d.get_master_node();
    if (gu::type_op_of(node) != Ntype_op::Sub) {
      const auto [it, fresh] = cells.try_emplace(node.get_class_index(), fresh_id);
      if (fresh) {
        vertices.push_back({.cell = node});
      }
      return it->second;
    }
    if (gu::is_property_marker(node)) {
      return kNone;
    }
    auto& instance = instances[node.get_class_index()];
    if (!instance) {
      instance = std::make_unique<Instance>();
      if (auto def = node.get_subnode_graph(); def) {
        instance->def = &of(def);
        for (auto sink : node.inp_sorted_pins()) {
          const auto pid = sink.get_port_id();
          if (pid >= instance->sinks.size()) {
            instance->sinks.resize(pid + 1);
          }
          instance->sinks[pid] = sink;
        }
      }
    }
    if (instance->def == nullptr) {
      return kNone;  // body-less: what its outputs carry is not read from this body's inputs
    }
    const auto set = instance->def->set_of_output.find(d.get_port_id());
    if (set == instance->def->set_of_output.end()) {
      return kNone;
    }
    const auto [it, fresh] = instance->vertex_of_set.try_emplace(set->second, fresh_id);
    if (fresh) {
      vertices.push_back({.cell = {}, .instance = instance.get(), .set = set->second});
    }
    return it->second;
  };

  // Outputs, grouped by the vertex that drives them (roots in declaration order).
  std::vector<std::pair<uint32_t, std::vector<hhds::Port_id>>> roots;
  absl::flat_hash_map<uint32_t, uint32_t> root_of;
  absl::flat_hash_map<uint32_t, std::vector<uint32_t>> joins;  // an output with several drivers: a vertex reading each
  for (const auto& decl : g->get_io()->get_output_pin_decls()) {
    const auto pin = g->get_output_pin(decl.name);
    if (pin.is_invalid()) {
      continue;
    }
    std::vector<uint32_t> reads;
    for (const auto& driver : pin.get_driver_pins()) {
      steps(1);
      if (const auto v = vertex_of(driver); v != kNone) {
        reads.push_back(v);
      }
    }
    if (reads.empty()) {
      continue;
    }
    auto v = reads.front();
    if (reads.size() > 1) {
      v = static_cast<uint32_t>(vertices.size());
      vertices.push_back({.cell = {}});
      joins.emplace(v, std::move(reads));
    }
    const auto [it, fresh] = root_of.try_emplace(v, static_cast<uint32_t>(roots.size()));
    if (fresh) {
      roots.emplace_back(v, std::vector<hhds::Port_id>{});
    }
    roots[it->second].second.push_back(decl.port_id);
  }

  // Every vertex an output can depend on, in discovery order.
  Rows graph;
  auto add_reads = [&](const hhds::Pin_class& sink) {
    for (const auto& driver : sink.get_driver_pins()) {
      steps(1);
      if (const auto w = vertex_of(driver); w != kNone) {
        graph.to.push_back(w);
      }
    }
  };
  for (size_t v = 0; v < vertices.size(); ++v) {
    const auto at = vertices[v];  // by value: vertex_of grows the vector
    if (at.instance != nullptr) {
      for (const auto pid : at.instance->def->sets[at.set]) {
        if (pid < at.instance->sinks.size() && !at.instance->sinks[pid].is_invalid()) {
          add_reads(at.instance->sinks[pid]);
        }
      }
    } else if (!at.cell.is_invalid()) {
      for (const auto& sink : at.cell.inp_sorted_pins()) {
        add_reads(sink);
      }
    } else if (const auto join = joins.find(static_cast<uint32_t>(v)); join != joins.end()) {
      graph.to.insert(graph.to.end(), join->second.begin(), join->second.end());
    }
    graph.first.push_back(static_cast<uint32_t>(graph.to.size()));
  }

  uint32_t n_comp = 0;
  const auto comp = components(graph, n_comp);
  // The edges between components, by source component (parallel ones once).
  Rows dag;
  {
    std::vector<std::vector<uint32_t>> members(n_comp);
    for (uint32_t v = 0; v < graph.size(); ++v) {
      members[comp[v]].push_back(v);
    }
    std::vector<uint32_t> last_from(n_comp, kNone);
    for (uint32_t c = 0; c < n_comp; ++c) {
      for (const auto v : members[c]) {
        for (auto e = graph.first[v]; e < graph.first[v + 1]; ++e) {
          const auto to = comp[graph.to[e]];
          if (to != c && last_from[to] != c) {
            last_from[to] = c;
            dag.to.push_back(to);
          }
        }
      }
      dag.first.push_back(static_cast<uint32_t>(dag.to.size()));
    }
  }

  // Push "which outputs depend on me" from the outputs to the inputs, one block
  // of roots per pass over the component DAG.
  constexpr size_t kWords = 8;
  constexpr size_t kBlock = kWords * 64;
  using Mask = std::array<uint64_t, kWords>;
  std::vector<std::pair<uint32_t, hhds::Port_id>> input_comps;  // sorted by port: the sets come out sorted
  for (const auto& [pid, v] : inputs) {
    input_comps.emplace_back(comp[v], pid);
  }
  std::ranges::sort(input_comps, {}, &std::pair<uint32_t, hhds::Port_id>::second);
  std::map<std::vector<hhds::Port_id>, uint32_t> set_index;
  std::vector<Mask> mask(n_comp);
  for (size_t begin = 0; begin < roots.size(); begin += kBlock) {
    const size_t end = std::min(roots.size(), begin + kBlock);
    std::ranges::fill(mask, Mask{});
    for (size_t r = begin; r < end; ++r) {
      mask[comp[roots[r].first]][(r - begin) / 64] |= uint64_t{1} << ((r - begin) % 64);
    }
    steps(1 + dag.to.size() / 16);  // a word loop per edge, much cheaper than a pin visit
    for (uint32_t c = n_comp; c-- > 0;) {
      for (auto e = dag.first[c]; e < dag.first[c + 1]; ++e) {
        for (size_t w = 0; w < kWords; ++w) {
          mask[dag.to[e]][w] |= mask[c][w];
        }
      }
    }
    std::vector<std::vector<hhds::Port_id>> ins(end - begin);
    for (const auto& [c, pid] : input_comps) {
      for (size_t w = 0; w < kWords; ++w) {
        for (auto bits = mask[c][w]; bits != 0; bits &= bits - 1) {
          ins[w * 64 + static_cast<size_t>(std::countr_zero(bits))].push_back(pid);
        }
      }
    }
    for (size_t r = begin; r < end; ++r) {
      auto& set = ins[r - begin];
      steps(1 + set.size() / 16);
      if (set.empty()) {
        continue;
      }
      const auto [it, fresh] = set_index.try_emplace(set, static_cast<uint32_t>(res.sets.size()));
      if (fresh) {
        res.sets.push_back(std::move(set));
      }
      for (const auto out : roots[r].second) {
        res.set_of_output.emplace(out, it->second);
      }
    }
  }
}

}  // namespace livehd::port_influence
