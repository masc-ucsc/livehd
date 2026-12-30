// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "flat_state.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <print>
#include <string>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "debug_env.hpp"
#include "hash_util.hpp"
#include "inherit_colors.hpp"
#include "inline_sub.hpp"
#include "memory_view.hpp"
#include "node_util.hpp"
#include "specialize.hpp"
#include "sweep.hpp"

namespace livehd::synth {
namespace gu = livehd::graph_util;

namespace {

struct Bit_origin {
  int32_t context = -1;
  hhds::Nid nid = 0;
  int bit = -1;
};

// Body nodes of `g` by debug nid (a content-named copy keeps its source's nids).
class Nid_index {
public:
  hhds::Node_class find(hhds::Graph& g, hhds::Nid nid) {
    auto& index = by_graph_[&g];
    if (index.empty()) {
      for (auto node : g.body().nodes()) {
        index.emplace(node.get_debug_nid(), node);
      }
    }
    auto it = index.find(nid);
    return it == index.end() ? hhds::Node_class{} : it->second;
  }

private:
  absl::flat_hash_map<const hhds::Graph*, absl::flat_hash_map<hhds::Nid, hhds::Node_class>> by_graph_;
};

}  // namespace

std::optional<Flat_state_stats> fold_flat_state(std::vector<std::shared_ptr<hhds::Graph>>& definitions, std::string_view top, Preparation_budget* budget) {
  if (top.empty() || livehd::debug::env<"LHD_NO_FLAT_STATE">() != nullptr) {
    return std::nullopt;
  }
  std::shared_ptr<hhds::Graph> root;
  absl::flat_hash_map<hhds::Gid, std::shared_ptr<hhds::Graph>> by_gid;
  for (const auto& graph : definitions) {
    if (!graph) {
      continue;
    }
    by_gid.emplace(graph->get_gid(), graph);
    if (!root && graph->get_name() == top) {
      root = graph;
    }
  }
  if (!root || !root->get_io()) {
    return std::nullopt;
  }
  const auto holds_state = [](const std::shared_ptr<hhds::Graph>& graph) {
    if (graph) {
      for (auto node : graph->body().nodes()) {
        if (const auto op = gu::type_op_of(node); op == Ntype_op::Flop || op == Ntype_op::Memory) {
          return true;
        }
      }
    }
    return false;
  };
  if (std::ranges::none_of(definitions, holds_state) || (budget != nullptr && !budget->check("flat-state"))) {
    return std::nullopt;
  }
  const bool debug = livehd::debug::env<"LHD_FLAT_STATE_DEBUG">() != nullptr;

  // ---- the flat analysis copy, swept like synth.flat_sweep sweeps the real one ----
  auto* library = root->get_io()->get_library();
  std::vector<std::shared_ptr<hhds::Graph>> scratch;
  std::string analysis_name = std::format("__flat_state_{}", top);
  for (int n = 1; library->find_io(analysis_name); ++n) {
    analysis_name = std::format("__flat_state_{}_{}", top, n);
  }
  auto analysis = specialize::clone_definition(scratch, root, analysis_name);
  const auto analysis_gid = analysis->get_gid();

  Flat_state_stats stats;
  sweep::Flat_origin origin;
  (void)sweep::flatten({analysis}, &origin);
  stats.contexts = origin.contexts.size();
  if (!origin.contexts.empty()) {
    origin.contexts[0].def = root->get_gid();  // the analysis copy stands for `top`
  }

  absl::flat_hash_map<hhds::Class_index, std::vector<Bit_origin>> provenance;  // per flop bit, or memory column
  absl::flat_hash_map<std::pair<int32_t, hhds::Nid>, int> width_of;            // of the definition's flop or memory
  for (auto node : analysis->body().nodes()) {
    const bool memory = gu::type_op_of(node) == Ntype_op::Memory;
    if (!memory && gu::type_op_of(node) != Ntype_op::Flop) {
      continue;
    }
    const auto& from = memory ? origin.memories : origin.flops;
    auto it = from.find(node.get_class_index());
    if (it == from.end()) {
      continue;
    }
    const int w = memory ? static_cast<int>(gu::memory_view(node).bits) : gu::bits_of(node.get_driver_pin(0));
    if (w <= 0) {
      continue;
    }
    std::vector<Bit_origin> bits(static_cast<size_t>(w));
    for (int i = 0; i < w; ++i) {
      bits[static_cast<size_t>(i)] = {.context = it->second.first, .nid = it->second.second, .bit = i};
    }
    provenance.emplace(node.get_class_index(), std::move(bits));
    width_of.emplace(it->second, w);
  }

  // (context, definition flop or memory nid) -> per-bit verdict (-1: state, 0/1: reads that constant)
  absl::flat_hash_map<std::pair<int32_t, hhds::Nid>, std::vector<int8_t>> verdicts;
  sweep::State_options options{.observe_markers = false, .fold_memories = true};
  bool constants_only = false;
  absl::flat_hash_set<std::pair<int32_t, hhds::Nid>> dropped_memories;  // (context, definition memory nid)
  options.on_memory_dropped = [&](const hhds::Node_class& mem) {
    if (auto it = origin.memories.find(mem.get_class_index()); it != origin.memories.end() && !constants_only) {
      dropped_memories.insert(it->second);
    }
  };
  absl::flat_hash_set<hhds::Class_index> rebuilt;  // flops the sweep cut (each bit got a verdict or a run)
  options.on_fold = [&](const hhds::Node_class& old, int bit, int8_t value) {
    rebuilt.insert(old.get_class_index());
    if (constants_only && value > 1) {
      return;
    }
    auto it = provenance.find(old.get_class_index());
    if (it == provenance.end() || bit < 0 || static_cast<size_t>(bit) >= it->second.size() || it->second[static_cast<size_t>(bit)].bit < 0) {
      ++stats.lost_bits;
      return;
    }
    const auto& o = it->second[static_cast<size_t>(bit)];
    const auto key = std::pair{o.context, o.nid};
    auto& v = verdicts[key];
    if (v.empty()) {
      v.assign(static_cast<size_t>(width_of[key]), -1);
    }
    if (static_cast<size_t>(o.bit) < v.size()) {
      v[static_cast<size_t>(o.bit)] = value > 1 ? int8_t{2} : (value != 0 ? int8_t{1} : int8_t{0});
    }
  };
  options.on_run = [&](const hhds::Node_class& old, int lo, int hi, const hhds::Node_class& run) {
    rebuilt.insert(old.get_class_index());
    auto it = provenance.find(old.get_class_index());
    if (it == provenance.end()) {
      return;
    }
    std::vector<Bit_origin> bits;
    for (int i = lo; i < hi; ++i) {
      bits.push_back(static_cast<size_t>(i) < it->second.size() ? it->second[static_cast<size_t>(i)] : Bit_origin{});
    }
    provenance[run.get_class_index()] = std::move(bits);
  };

  const auto sweep_all = [&] {
    specialize::refold_private_body(analysis, specialize::Refold_cost::synth, "synth.flat_state");
    for (int round = 0; round < 16; ++round) {
      if (budget != nullptr && !budget->check("flat-state-round")) {
        return false;
      }
      if (!sweep::sweep_state(*analysis, options).changed()) {
        break;
      }
      specialize::refold_private_body(analysis, specialize::Refold_cost::synth, "synth.flat_state");
    }
    return true;
  };
  // The first sweep holds for any value of the ?. Reading every ? as 0 proves more, and a bit that is constant then may
  // still read that constant. But the rest of the synthesis may read the ? as 1, which shows a bit that nothing observes
  // for 0: r in `r | ~(a & ?)`.
  bool finished = sweep_all();
  if (finished && sweep::refine_unknown(*analysis) > 0) {
    constants_only = true;
    finished = sweep_all();
  }
  if (!finished) {
    analysis.reset();
    scratch.clear();
    library->delete_graph(analysis_gid);
    return std::nullopt;
  }
  if (debug) {
    absl::flat_hash_set<hhds::Class_index> live;
    for (auto node : analysis->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Flop || gu::type_op_of(node) == Ntype_op::Memory) {
        live.insert(node.get_class_index());
      }
    }
    uint64_t vanished = 0, kept = 0;
    for (const auto& [ci, bits] : provenance) {
      if (live.contains(ci)) {
        kept += bits.size();
      } else if (!rebuilt.contains(ci)) {
        vanished += bits.size();
      }
    }
    std::print(stderr, "flat-state live_tracked_bits={} vanished_in_refold_bits={}\n", kept, vanished);
  }
  analysis.reset();
  scratch.clear();
  library->delete_graph(analysis_gid);
  if (verdicts.empty() && dropped_memories.empty()) {
    return stats;
  }

  // ---- instance signatures: equal signature, equal facts in the whole subtree ----
  const auto n = static_cast<int32_t>(origin.contexts.size());
  std::vector<std::vector<std::tuple<hhds::Nid, int, int8_t>>> own(static_cast<size_t>(n));
  for (const auto& [key, v] : verdicts) {
    for (size_t i = 0; i < v.size(); ++i) {
      if (v[i] >= 0) {
        own[static_cast<size_t>(key.first)].emplace_back(key.second, static_cast<int>(i), v[i]);
      }
    }
  }
  for (const auto& [context, nid] : dropped_memories) {
    own[static_cast<size_t>(context)].emplace_back(nid, -1, int8_t{0});  // bit -1: the whole memory, unobserved
  }
  std::vector<std::vector<std::pair<hhds::Nid, int32_t>>> children(static_cast<size_t>(n));
  for (int32_t c = 1; c < n; ++c) {
    children[static_cast<size_t>(origin.contexts[static_cast<size_t>(c)].parent)].emplace_back(origin.contexts[static_cast<size_t>(c)].sub, c);
  }
  Nid_index index;
  const auto label = [&](int32_t context, hhds::Nid nid) {
    const auto def = by_gid.find(origin.contexts[static_cast<size_t>(context)].def);
    const auto node = def == by_gid.end() ? hhds::Node_class{} : index.find(*def->second, nid);
    const auto name = node.is_invalid() ? std::string_view{} : gu::node_name_of(node);
    return name.empty() ? static_cast<uint64_t>(nid) : hash_util::fnv1a64(name);
  };
  absl::flat_hash_map<std::vector<int64_t>, int32_t> interned;
  std::vector<uint64_t> sig_digest;
  std::vector<bool> sig_has;
  std::vector<int32_t> sig(static_cast<size_t>(n), -1);
  for (int32_t c = n - 1; c >= 0; --c) {  // a child's context comes after its parent's
    auto& mine = own[static_cast<size_t>(c)];
    std::ranges::sort(mine);
    auto& kids = children[static_cast<size_t>(c)];
    std::ranges::sort(kids);
    std::vector<int64_t> content;
    content.push_back(static_cast<int64_t>(origin.contexts[static_cast<size_t>(c)].def));
    bool has = !mine.empty();
    for (const auto& [nid, bit, value] : mine) {
      content.push_back(static_cast<int64_t>(nid));
      content.push_back(bit * 2 + value);
    }
    content.push_back(-1);
    for (const auto& [nid, child] : kids) {
      content.push_back(static_cast<int64_t>(nid));
      content.push_back(sig[static_cast<size_t>(child)]);
      has = has || sig_has[static_cast<size_t>(sig[static_cast<size_t>(child)])];
    }
    auto [it, added] = interned.emplace(std::move(content), static_cast<int32_t>(sig_digest.size()));
    if (added) {
      // The synthesis caches and placement identify the colors of a definition by its name across source edits. Graph IDs
      // and signature indices depend on other modules in this invocation, and node ids move with every edit. The names of
      // the registers, memories and instances that have facts stay.
      const auto io = library->find_io(origin.contexts[static_cast<size_t>(c)].def);
      auto digest = hash_util::fnv1a64(io ? io->get_name() : std::string_view{});
      std::vector<std::tuple<uint64_t, int, int8_t>> facts;
      for (const auto& [nid, bit, value] : mine) {
        facts.emplace_back(label(c, nid), bit, value);
      }
      std::ranges::sort(facts);
      digest = hash_util::combine64(digest, facts.size());
      for (const auto& [name, bit, value] : facts) {
        digest = hash_util::combine64(hash_util::combine64(hash_util::combine64(digest, name), bit), value);
      }
      std::vector<std::pair<uint64_t, uint64_t>> inside;
      for (const auto& [nid, child] : kids) {
        if (const auto s = static_cast<size_t>(sig[static_cast<size_t>(child)]); sig_has[s]) {
          inside.emplace_back(label(c, nid), sig_digest[s]);
        }
      }
      std::ranges::sort(inside);
      for (const auto& [name, facts_of] : inside) {
        digest = hash_util::combine64(hash_util::combine64(digest, name), facts_of);
      }
      sig_digest.push_back(digest);
      sig_has.push_back(has);
    }
    sig[static_cast<size_t>(c)] = it->second;
  }

  // ---- one definition per signature: `top` in place, a fresh copy for any other signature with facts ----
  std::vector<std::shared_ptr<hhds::Graph>> graph_of(sig_digest.size());
  graph_of[static_cast<size_t>(sig[0])] = root;
  absl::flat_hash_set<std::string> used;
  for (int32_t c = 1; c < n; ++c) {
    const auto s = static_cast<size_t>(sig[static_cast<size_t>(c)]);
    if (graph_of[s]) {
      continue;
    }
    auto def = by_gid.find(origin.contexts[static_cast<size_t>(c)].def);
    if (def == by_gid.end()) {
      continue;  // a callee outside the private copy: left as compiled (never gains facts below)
    }
    if (!sig_has[s]) {
      graph_of[s] = def->second;
      continue;
    }
    auto name = std::format("{}__f{:016x}", def->second->get_name(), sig_digest[s]);
    for (int k = 1; used.contains(name) || library->find_io(name); ++k) {
      name = std::format("{}__f{:016x}_{}", def->second->get_name(), sig_digest[s], k);
    }
    used.insert(name);
    graph_of[s] = specialize::clone_definition(definitions, def->second, name);
    ++stats.copies;
  }

  // Re-point each instance in a copy at its own signature's copy.
  for (int32_t c = 1; c < n; ++c) {
    const auto& ctx = origin.contexts[static_cast<size_t>(c)];
    const auto ps = static_cast<size_t>(sig[static_cast<size_t>(ctx.parent)]);
    const auto s = static_cast<size_t>(sig[static_cast<size_t>(c)]);
    if (!sig_has[ps] || !graph_of[ps] || !graph_of[s]) {
      continue;
    }
    auto node = index.find(*graph_of[ps], ctx.sub);
    if (node.is_invalid() || gu::type_op_of(node) != Ntype_op::Sub) {
      continue;
    }
    auto callee = node.get_subnode_graph();
    if (!callee || callee.get() != graph_of[s].get()) {
      node.set_subnode(graph_of[s]->get_io());
    }
  }

  // Fold each signature's own facts into its definition, once.
  absl::flat_hash_set<const hhds::Graph*> done;
  for (int32_t c = 0; c < n; ++c) {
    const auto s = static_cast<size_t>(sig[static_cast<size_t>(c)]);
    auto& g = graph_of[s];
    if (!g || own[static_cast<size_t>(c)].empty() || !done.insert(g.get()).second) {
      continue;
    }
    if (g != root && !std::ranges::any_of(definitions, [&](const auto& d) { return d.get() == g.get(); })) {
      continue;
    }
    absl::flat_hash_set<uint64_t> existed;
    for (auto node : g->body().nodes()) {
      existed.insert(node.get_debug_nid());
    }
    std::map<hhds::Nid, std::vector<std::pair<int, int8_t>>> per_state;  // in bit order: -1 comes first
    for (const auto& [nid, bit, value] : own[static_cast<size_t>(c)]) {
      per_state[nid].emplace_back(bit, value);
    }
    bool changed = false;
    for (const auto& [nid, bits] : per_state) {
      auto state = index.find(*g, nid);
      if (bits.front().first < 0) {
        if (sweep::drop_memory(*g, state)) {
          ++stats.memories_dropped;
          changed = true;
        }
        continue;
      }
      const bool memory = !state.is_invalid() && gu::type_op_of(state) == Ntype_op::Memory;
      if (state.is_invalid() || (!memory && gu::type_op_of(state) != Ntype_op::Flop)) {
        if (debug) {
          std::print(stderr, "flat-state miss {} nid={} bits={} (no such flop or memory)\n", g->get_name(), nid, bits.size());
        }
        continue;
      }
      const int w = memory ? static_cast<int>(gu::memory_view(state).bits) : gu::bits_of(state.get_driver_pin(0));
      if (w <= 0) {
        continue;
      }
      std::vector<int8_t> replace(static_cast<size_t>(w), -1);
      uint64_t count = 0;
      for (const auto& [bit, value] : bits) {
        if (bit < w) {
          replace[static_cast<size_t>(bit)] = value > 1 ? int8_t{0} : value;  // an unobserved bit reads 0
          ++count;
        }
      }
      if (memory ? sweep::fold_memory_columns(*g, state, replace) : sweep::fold_flop_bits(*g, state, replace)) {
        (memory ? stats.memory_columns : stats.folded_bits) += count;
        changed = true;
      } else if (debug) {
        std::print(stderr, "flat-state refused {} {} w={} bits={} memory={}\n", g->get_name(), gu::node_name_of(state), w, count, memory);
      }
    }
    if (changed) {
      ++stats.graphs_folded;
      specialize::refold_private_body(g, specialize::Refold_cost::synth, "synth.flat_state");
      gu::inherit_colors(*g, &existed);
    }
  }

  // A folded copy whose output is now a constant: its parent (a copy too, or `top`) reads that constant. The copy is
  // instantiated only where the proof holds, so the output is that constant at every one of its instances. Repeat:
  // the folded parent may now return a constant to its own parent.
  std::vector<std::shared_ptr<hhds::Graph>> ours;
  for (size_t s = 0; s < graph_of.size(); ++s) {
    if (graph_of[s] && sig_has[s] && std::ranges::none_of(ours, [&](const auto& g) { return g.get() == graph_of[s].get(); })) {
      ours.push_back(graph_of[s]);
    }
  }
  for (int round = 0; round < 16; ++round) {
    bool any = false;
    for (const auto& g : ours) {
      absl::flat_hash_set<uint64_t> existed;
      for (auto node : g->body().nodes()) {
        existed.insert(node.get_debug_nid());
      }
      bool changed = false;
      std::vector<hhds::Node_class> subs;
      for (auto node : g->body().nodes()) {
        if (gu::type_op_of(node) == Ntype_op::Sub) {
          subs.push_back(node);
        }
      }
      for (const auto& node : subs) {
        auto callee = node.get_subnode_graph();
        auto io = callee ? callee->get_io() : std::shared_ptr<hhds::GraphIO>{};
        if (!io || node.subnode_loop()) {
          continue;
        }
        for (const auto& decl : io->get_output_pin_decls()) {
          const auto out = node.get_driver_pin(decl.port_id);
          if (out.is_invalid() || out.out_edges().empty()) {
            continue;
          }
          const auto drv = callee->get_output_pin(decl.name).get_driver_pin();
          if (drv.is_invalid() || !drv.is_const() || gu::const_of(drv).has_unknowns()) {
            continue;
          }
          const auto value = gu::create_const(*g, gu::const_of(drv));
          const auto fitted = gu::fit_to_port(*g, value, std::max<int>(1, static_cast<int>(decl.bits)), !decl.unsign);
          for (const auto& e : gu::Edge_vec(out.out_edges().begin(), out.out_edges().end())) {
            e.sink.del_sink(out);
            fitted.connect_sink(e.sink);
          }
          changed = true;
        }
      }
      if (changed) {
        specialize::refold_private_body(g, specialize::Refold_cost::synth, "synth.flat_state");
        gu::inherit_colors(*g, &existed);
        ++stats.outputs_folded;
        any = true;
      }
    }
    if (!any) {
      break;
    }
  }
  if (debug) {
    std::print(stderr, "flat-state contexts={} signatures={} copies={} folded_bits={} columns={} memories={} graphs={} lost_bits={} outputs_folded={}\n",
               stats.contexts, sig_digest.size(), stats.copies, stats.folded_bits, stats.memory_columns, stats.memories_dropped, stats.graphs_folded,
               stats.lost_bits, stats.outputs_folded);
  }
  return stats;
}

}  // namespace livehd::synth
