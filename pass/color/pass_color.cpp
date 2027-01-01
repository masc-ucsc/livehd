// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "pass_color.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "clock_gate.hpp"
#include "color_acyclic.hpp"
#include "color_cgen.hpp"
#include "color_common.hpp"
#include "color_flat.hpp"
#include "color_mincut.hpp"
#include "color_path.hpp"
#include "color_stats.hpp"
#include "color_synth.hpp"
#include "diag.hpp"
#include "fflop.hpp"
#include "flatten.hpp"
#include "liberty_dff.hpp"
#include "node_util.hpp"
#include "predict_abc_size.hpp"
#include "shared_definitions.hpp"
#include "str_tools.hpp"
#include "synth_groups.hpp"
#include "synth_policy.hpp"

using namespace livehd::color;

static Pass_plugin sample("pass_color", Pass_color::setup);

Pass_color::Pass_color(const Eprp_var& var) : Pass("pass.color", var) {}

void Pass_color::setup() {
  Eprp_method m("pass.color", "Hierarchical node coloring (acyclic|cgen|synth|path|mincut|flat|clear)", &Pass_color::color);
  m.add_label_optional("alg", "algorithm: acyclic|cgen|synth|path|mincut|flat|clear", "acyclic");
  // The top module is the shared kernel `--top` flag (lhd plumbs it into the
  // `top` label), not a per-pass --set option.
  m.add_label_optional("verbose", "print per-graph coloring statistics", "false");
  m.add_label_optional("liberty", "INTERNAL: Liberty files declaring memory cells and their clock inputs", "");
  m.add_label_optional("memory", "INTERNAL: effective memory lowering mode", "auto");
  m.add_label_optional("memory_max_bits", "INTERNAL: memory lowering size threshold", "1024");
  m.add_label_optional("drop_init", "INTERNAL: allow dropping initial contents of writable memories", "false");
  m.add_label_optional("stats",
                       "print the partition report (count, max/min/avg/median size, singletons, uncolored) to stderr. "
                       "A partition is one (def, color) -- the unit pass.partition emits as `<def>__c<id>`. "
                       "`--stats` is the CLI sugar for the same knob; verbose adds the per-def table",
                       "false");

  m.add_label_optional("cutoff", "acyclic: small-partition node-count merge cutoff", "1");
  m.add_label_optional("merge", "acyclic: enable same/one-parent partition merging", "false");
  // The mincut RNG seed is the shared kernel `lhd.seed` (lhd plumbs it into the
  // `seed` label), not a per-pass --set option.
  m.add_label_optional("iters", "mincut: how many times to run the cut", "1");
  m.add_label_optional("mincut_alg", "mincut: VieCut algorithm (vc, cactus, ...)", "vc");
  // What the synthesis partition does is decided by the logic alone (color_synth.hpp). Its one option is which repeated
  // modules keep their own implementation.
  m.add_label_optional("reuse_min_ge",
                       "synth: a module instantiated more than once is mapped once and reused only when it holds at least "
                       "this many gate equivalents (its own logic plus the modules under it). A smaller one dissolves into "
                       "the logic around each instance, where regions and fanout trees cross its ports. A fluid flop is always "
                       "reused (lhd lec pairs it by instance). 0 reuses every repeated module",
                       "64");
  m.add_label_optional("instance", "path: comma-separated seed instance names (forward-only)", "");
  register_pass(m);
}

namespace {

bool parse_bool(std::string_view v) { return v != "false" && v != "0" && !v.empty(); }

// A plain non-negative integer label (counts). No silent fallback: a mis-typed
// `reuse_min_ge=3O` must not quietly become something else.
uint64_t parse_count(const Eprp_var& var, std::string_view label, std::string_view dflt) {
  const auto s = std::string{var.get(label, std::string{dflt})};
  uint64_t v = 0;
  auto* b = s.data();
  auto* e = s.data() + s.size();
  if (auto [p, ec] = std::from_chars(b, e, v); ec != std::errc{} || p != e) {
    livehd::diag::err("pass.color", "bad-count", "io").msg("pass.color: {} must be a non-negative integer, got '{}'", label, s).fatal();
  }
  return v;
}

// JSON object string of the algorithm parameters (for the metadata blob).
std::string params_json(std::string_view alg, const Eprp_var& var, bool hier_flat) {
  std::string s;
  if (alg == "acyclic") {
    s += std::format(",\"cutoff\":{},\"merge\":{}", var.get("cutoff", "1"), parse_bool(var.get("merge", "false")));
  } else if (alg == "synth") {
    s += std::format(",\"reuse_min_ge\":{}", parse_count(var, "reuse_min_ge", "64"));
    // pass.partition copies constant wiring into every color that reads it, and a color may hold several
    // disconnected clouds, which it must not split back into one module each.
    s += ",\"boundary_wiring\":true,\"packed\":true";
    // pass.partition / pass.abc key `flatten=auto` off this: the colors describe the FLAT design and only mean what
    // they say once the hierarchy is inlined again. A single-def top needs no re-flatten.
    if (hier_flat) {
      s += ",\"hier_flat\":true";
    }
  } else if (alg == "mincut") {
    s += std::format(",\"iters\":{},\"seed\":{},\"mincut_alg\":\"{}\"", var.get("iters", "1"), var.get("seed", "0"), var.get("mincut_alg", "vc"));
  } else if (alg == "path") {
    s += std::format(",\"instance\":\"{}\"", var.get("instance", ""));
  }
  return std::format("{{{}}}", s.empty() ? s : s.substr(1));
}

// Can `top` be colored through a virtual flat view? Recursive hierarchy must
// not turn the optional cross-module coloring into a hard failure:
// colouring the flat view is a QoR choice, and a design that cannot be
// flattened simply falls back to the per-def colouring it always had.
//
// Recursive hierarchy cannot be inlined. Compact loops remain opaque in the
// virtual view, so their presence does not prevent ordinary module merging.
// This visits each unique definition once.
bool hierarchy_is_flattenable(hhds::Graph* top, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>& gid2graph, std::string* why) {
  absl::flat_hash_set<hhds::Gid> done;
  absl::flat_hash_set<hhds::Gid> on_path;
  const auto walk = [&](auto&& self, hhds::Graph* g) -> bool {
    if (g == nullptr) {
      return true;
    }
    if (!on_path.insert(g->get_gid()).second) {
      *why = std::format("'{}' is instantiated recursively", g->get_name());
      return false;
    }
    if (!done.insert(g->get_gid()).second) {
      on_path.erase(g->get_gid());
      return true;  // already cleared through another parent
    }
    for (auto n : g->body().nodes()) {
      if (livehd::graph_util::type_op_of(n) != Ntype_op::Sub) {
        continue;
      }
      auto it = gid2graph.find(n.get_subnode_gid());
      if (it == gid2graph.end() || it->second == nullptr) {
        continue;  // body-less black box: stays an opaque instance, always fine
      }
      if (!self(self, it->second)) {
        return false;
      }
    }
    on_path.erase(g->get_gid());
    return true;
  };
  return walk(walk, top);
}

// Each algorithm hands apply_coloring its own Node2Id, so the per-def sizes are
// collected there. Color_opts carries the sink so every algorithm reports
// without each one growing a stats parameter.
void run_one(std::string_view alg, hhds::Graph* g, const Color_opts& opts, const Eprp_var& var) {
  if (alg == "acyclic") {
    Color_acyclic c(opts, str_tools::to_i(var.get("cutoff", "1")), parse_bool(var.get("merge", "false")));
    c.label(g);
  } else if (alg == "cgen") {
    Color_cgen c(opts);
    c.label(g);
  } else if (alg == "synth") {
    Color_synth c(opts);
    c.label(g);
  } else if (alg == "path") {
    Color_path c(opts, var.get("instance", ""));
    c.label(g);
  } else if (alg == "mincut") {
    Color_mincut c(opts, str_tools::to_i(var.get("iters", "1")), str_tools::to_i(var.get("seed", "0")), var.get("mincut_alg", "vc"));
    c.label(g);
  } else if (alg == "flat") {
    Color_flat c(opts);
    c.label(g);
  }
}

}  // namespace

void Pass_color::color(Eprp_var& var) {
  auto alg = std::string{var.get("alg", "acyclic")};
  auto top = std::string{var.get("top", "")};
  if (alg == "synth") {
    livehd::synth_attr::specialize_calls(var.graphs);
  }

  if (alg == "clear") {
    for (const auto& g : var.graphs) {
      if (g) {
        clear_coloring(g.get());
      }
    }
    return;
  }

  if (alg != "acyclic" && alg != "cgen" && alg != "synth" && alg != "path" && alg != "mincut" && alg != "flat") {
    livehd::diag::err("pass.color", "bad-alg", "unsupported").msg("unknown algorithm '{}' (expected acyclic|cgen|synth|path|mincut|flat|clear)", alg).fatal();
  }

  Color_opts opts;
  if (alg == "synth") {
    const auto memory = var.get("memory", "auto");
    const auto mode = livehd::synth::parse_memory_fold(memory);
    if (!mode) {
      livehd::diag::err("pass.color", "bad-memory", "io").msg("unknown memory lowering mode '{}'", memory).fatal();
    }
    opts.memory_mode = *mode;
    opts.memory_max_bits = parse_count(var, "memory_max_bits", "1024");
    opts.drop_init = parse_bool(var.get("drop_init", "false"));
  }
  opts.verbose = parse_bool(var.get("verbose", "false"));
  const bool stats = parse_bool(var.get("stats", "false"));
  if (const std::string library{var.get("liberty", "")}; !library.empty()) {
    for (const auto& cell : livehd::liberty::scan_memory_cells(library)) {
      auto& clocks = opts.memory_cells[cell.name];
      for (const auto& pin : cell.pins) {
        if (pin.clock_input) {
          clocks.insert(pin.name);
        }
      }
    }
  }
  // gid -> graph, so the hierarchy walk can resolve sub-def bodies.
  absl::flat_hash_map<hhds::Gid, hhds::Graph*> gid2graph;
  hhds::Graph* top_g = nullptr;
  for (const auto& g : var.graphs) {
    if (!g) {
      continue;
    }
    gid2graph[g->get_gid()] = g.get();
    if (top_g == nullptr && (top.empty() || g->get_name() == top)) {
      top_g = g.get();
    }
  }

  // Size warning: coloring itself is fine at any size, but a flattened design
  // this large is a landmine for a downstream ABC/LEC run (which is exactly why
  // one usually colors before synthesizing). Warn once, up front, with the real
  // count. This is a plain lazy walk of each unique def body -- no O(flat-nodes)
  // materialization (see flat_node_count). Skipped entirely when the gate is
  // disabled, so it never adds a walk to a run that did not ask for it.
  if (const uint64_t threshold = livehd::graph_util::large_design_node_threshold(); top_g != nullptr && threshold != UINT64_MAX) {
    const uint64_t nodes = livehd::graph_util::flat_node_count(top_g, [&](hhds::Gid gid) -> hhds::Graph* {
      auto it = gid2graph.find(gid);
      return it == gid2graph.end() ? nullptr : it->second;
    });
    if (nodes > threshold) {
      livehd::diag::warn("pass.color", "large-design", "unsupported")
          .msg("very large flattened design: {} nodes (over {})", nodes, threshold)
          .hint("synthesis (pass.abc) or formal (pass.lec) on a design this size may exhaust host memory")
          .hint("color into smaller regions (pass.color synth) and check them individually")
          .emit();
    }
  }

  // Declared here because the virtual-flatten path below fills both: it colors
  // ONE graph (the scratch flat def) and must fold its outcome into the same
  // aggregate the per-def path uses, and it must build the descriptor while the
  // flat def still exists.
  Color_stats stats_acc;
  std::string flat_info;

  // ---- VIRTUAL FLATTENING -------------------------------------------------
  //
  // `synth` colors the FLAT VIEW of the hierarchy, never one def at a time.
  //
  // Why. A color is the unit ABC optimizes, and a per-def coloring can never
  // put logic from two defs in one region no matter what the knobs say -- so
  // every module boundary was silently also a region boundary. Worse, it
  // disabled the cross-register (`forward`) merge in exactly the place it was
  // needed: in a leaf module a pipeline register's Q drives an output PORT, the
  // port is a builtin outside the body walk, so the register looked like it had
  // NO fan-out and never became a forward-merge candidate. Measured on
  // logikbench `hft`: 5 defs, and every one of the 20 registers in the four leaf
  // modules was skipped for that reason.
  //
  // How. Inline the hierarchy into a SCRATCH def, color that once, and write the
  // colors back onto the original defs' nodes through the flattener's
  // node-origin map. Nothing about the live design changes -- the scratch def is
  // deleted before this returns, which is what makes it VIRTUAL. Downstream,
  // pass.partition and pass.abc see `"hier_flat":true` in the coloring
  // descriptor and flatten again (their `flatten=auto`), so a color that spans
  // modules becomes one region.
  //
  // Shared definitions retain a separate hier_color for each instance path.
  // Re-flattening reads those overrides, preserving the region
  // membership even when instances of one definition differ.
  // A compact loop shares one implementation across its iterations. Keep that
  // implementation together; ordinary synthesis cuts must not
  // split the body into independently mapped regions.
  std::unordered_set<hhds::Gid> loop_bodies;
  // Loop bodies that stand for more than one occurrence: every instance they
  // hold is physically replicated, even though it is ONE Sub node.
  std::unordered_set<hhds::Gid> replicated_loop_bodies;
  if (alg == "synth") {
    for (const auto& [gid, graph] : gid2graph) {
      for (auto node : graph->body().nodes()) {
        if (node.is_loop_subnode() && gid2graph.contains(node.get_subnode_gid())) {
          loop_bodies.insert(node.get_subnode_gid());
          if (const auto loop = node.subnode_loop(); loop && loop->count > 1) {
            replicated_loop_bodies.insert(node.get_subnode_gid());
          }
        }
      }
    }
  }

  // Repeated implementations are synthesis units, not physical replicas in
  // the flat overlap view. Each one is colored and mapped once, over the flat
  // view of its own body: what it instantiates stays a definition only when it
  // is worth sharing itself. A reused multiplier holds a compressor cell per
  // bit, and each of those would otherwise be a region of a few gates that
  // nothing optimizes with its neighbors.
  std::unordered_map<hhds::Gid, uint64_t> references;
  for (const auto& [gid, graph] : gid2graph) {
    for (auto node : graph->body().nodes()) {
      if (livehd::graph_util::type_op_of(node) == Ntype_op::Sub) {
        ++references[node.get_subnode_gid()];
      }
    }
  }
  std::unordered_set<hhds::Gid> reused_bodies;
  if (alg == "synth") {
    // Mapping needs to see a latch and its clock consumers together. A
    // flop-based clock gate can be reused as a derived-clock definition.
    absl::flat_hash_map<hhds::Gid, bool> reusable_definitions;
    const auto reusable = [&](hhds::Gid gid) {
      auto [it, inserted] = reusable_definitions.try_emplace(gid, false);
      if (inserted && gid2graph.contains(gid) && !loop_bodies.contains(gid)) {
        it->second = livehd::clock_gate::classify_leaf(*gid2graph.at(gid)) != livehd::clock_gate::Leaf_kind::latch;
      }
      return it->second;
    };
    // A repeated module is worth one shared implementation when it is big enough to pay for its boundary: every port
    // of a reused definition is a cut no region, fanout tree or sizing step crosses. A one-gate wrapper instantiated
    // per bit turns one enable net into as many boundaries.
    const uint64_t reuse_min_ge = parse_count(var, "reuse_min_ge", "64");
    absl::flat_hash_map<hhds::Gid, uint64_t> definition_ge;
    const std::function<uint64_t(hhds::Gid)> ge_of = [&](hhds::Gid gid) -> uint64_t {
      if (const auto it = definition_ge.find(gid); it != definition_ge.end()) {
        return it->second;
      }
      definition_ge[gid] = 0;  // a recursive hierarchy is refused elsewhere; do not loop here
      uint64_t ge = 0;
      for (auto node : gid2graph.at(gid)->body().nodes()) {
        if (livehd::graph_util::type_op_of(node) == Ntype_op::Sub && gid2graph.contains(node.get_subnode_gid())) {
          ge += ge_of(node.get_subnode_gid());
        } else if (is_partitionable(node)) {
          ge += synthesis_ge_weight(node);
        }
        if (ge >= reuse_min_ge) {
          break;  // enough to decide
        }
      }
      return definition_ge[gid] = ge;
    };
    // A fluid flop keeps its definition whatever its size: lhd lec pairs it with fflop.v instance by instance, and a
    // retry stage dissolved into its parent is no longer one (graph/fflop.hpp).
    const auto fluid = [&](hhds::Gid gid) { return !livehd::fflop::def_family(gid2graph.at(gid)->get_name()).empty(); };
    const auto worth_sharing = [&](hhds::Gid gid) { return reusable(gid) && (reuse_min_ge == 0 || fluid(gid) || ge_of(gid) >= reuse_min_ge); };
    for (const auto& [gid, count] : references) {
      if (count > 1 && worth_sharing(gid)) {
        reused_bodies.insert(gid);
      }
    }
    // A definition instantiated inside a replicated loop body is reused as
    // much as one an unrolled design instantiates once per iteration: its one
    // Sub node stands for `count` physical instances. Counting Sub nodes alone
    // dissolved it into the loop body, so the netlist of the rolled source
    // lost the definition the unrolled source keeps (a gemmini PE, proven once
    // per definition by netlist LEC, became flat per-iteration logic).
    for (const auto body_gid : replicated_loop_bodies) {
      for (auto node : gid2graph.at(body_gid)->body().nodes()) {
        if (livehd::graph_util::type_op_of(node) != Ntype_op::Sub || node.is_loop_subnode()) {
          continue;
        }
        auto gid = node.get_subnode_gid();
        if (worth_sharing(gid)) {
          reused_bodies.insert(gid);
        }
      }
    }
    // `reuse_min_ge=0` keeps them all.
    constexpr unsigned dissolve_percent = 10;
    if (reuse_min_ge != 0 && !reused_bodies.empty()) {
      using livehd::graph_util::sat_add;
      std::vector<hhds::Gid> gids;
      for (const auto& [gid, graph] : gid2graph) {
        gids.push_back(gid);
      }
      std::ranges::sort(gids, {}, [&](hhds::Gid gid) { return gid2graph.at(gid)->get_name(); });
      std::unordered_map<hhds::Gid, uint32_t> index;
      for (const auto gid : gids) {
        index.emplace(gid, static_cast<uint32_t>(index.size()));
      }
      std::vector<Shared_definition> definitions(gids.size());
      for (uint32_t i = 0; i < gids.size(); ++i) {
        auto& def = definitions[i];
        auto* graph = gid2graph.at(gids[i]);
        const bool reused = reused_bodies.contains(gids[i]);
        def.kept = reused || graph == top_g || !references.contains(gids[i]);
        def.optional = reused && !fluid(gids[i]);
        for (auto node : graph->body().nodes()) {
          if (livehd::graph_util::type_op_of(node) == Ntype_op::Sub && index.contains(node.get_subnode_gid())) {
            const auto loop = node.is_loop_subnode() ? node.subnode_loop() : std::nullopt;
            def.instances.emplace_back(index.at(node.get_subnode_gid()), loop ? loop->count : 1);
          } else if (is_partitionable(node) && !livehd::graph_util::is_source_inversion(node)) {
            const auto op = livehd::graph_util::type_op_of(node);
            if (op == Ntype_op::Memory && opts.macro(node)) {
              ++def.ram_cells;
            } else if (op == Ntype_op::Sub) {
              if (const auto io = node.get_subnode_io(); io && opts.memory_cells.contains(io->get_name())) {
                ++def.ram_cells;
              }
            }
            const bool state = op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Fflop;
            def.size = sat_add(def.size, sat_add(livehd::graph_util::predict_abc_size(node), state ? synthesis_ge_weight(node) : 0));
          }
        }
      }
      dissolve_cheap(definitions, dissolve_percent, Synth_rules{}.small_size);
      std::erase_if(reused_bodies, [&](hhds::Gid gid) { return !definitions[index.at(gid)].kept; });
    }
    for (const auto& [gid, graph] : gid2graph) {
      auto attr = graph->get_input_node().attr(livehd::attrs::synth_policy);
      auto p = attr.has() ? livehd::synth_attr::read(attr.get()) : livehd::synth_attr::Policy{};
      const bool reused = reused_bodies.contains(gid);
      if (reused == p.contains("_reuse_definition")) {
        continue;
      }
      if (reused) {
        p["_reuse_definition"] = {"true", 0};
      } else {
        p.erase("_reuse_definition");  // of an earlier coloring
      }
      p.empty() ? attr.del() : attr.set(livehd::synth_attr::write(p));
    }
  }
  auto retained_bodies = loop_bodies;
  retained_bodies.insert(reused_bodies.begin(), reused_bodies.end());

  // How many times each def appears under --top. hier_range walks the structure
  // tree alone (never node_table), so this is proportional to the hierarchy
  // size, not the node count. Only --stats reads it -- see Color_stats::report.
  absl::flat_hash_map<hhds::Gid, uint64_t> inst_cnt;
  if (stats && top_g != nullptr) {
    inst_cnt[top_g->get_gid()] = 1;  // the top is instantiated once, by definition
    for (auto inst : top_g->grouped_hierarchy().instances()) {
      ++inst_cnt[inst.get_target_gid()];
    }
  }
  const auto add_stats = [&](hhds::Graph* g, const Def_color_sizes& sizes) {
    if (stats) {
      const auto it = inst_cnt.find(g->get_gid());
      stats_acc.add(g->get_name(), sizes, it == inst_cnt.end() ? 1 : it->second);
    }
  };

  // Color `root` and every definition it dissolves as one graph, and write the
  // colors back to their nodes. The top comes first, with a place for `info`.
  const auto color_flat_view = [&](hhds::Graph* root, hhds::GraphLibrary* lib, std::string* info) {
    const std::string flat_name = std::string{root->get_name()} + "__color_flat_tmp";
    livehd::partition::Flat_origin_map origin;
    auto flat = livehd::partition::flatten_hierarchy(root, lib, flat_name, &origin, false, retained_bodies);
    if (!flat) {
      return false;
    }
    Def_color_sizes flat_sizes;
    Color_opts o = opts;
    o.sizes = stats ? &flat_sizes : nullptr;
    o.instance = [&](const hhds::Node_class& node) {
      const auto at = origin.find(node);
      return at == origin.end() ? std::string_view{} : at->second.occurrence_prefix();
    };
    run_one(alg, flat.get(), o, var);

    if (info != nullptr) {
      // Colors are only meaningful as the flat coloring, so the descriptor is
      // built from the FLAT graph (accurate region/instance counts per color)
      // while it still exists.
      *info = preserve_seeded_info(flat.get(), build_coloring_info_json(flat.get(), root->get_name(), alg, params_json(alg, var, /*hier_flat=*/true)));

      // Clear before the first write: a def node whose flat clone was dropped
      // (dead logic the flattener did not reach) must not keep a stale color
      // from an earlier run, and a stale color is a region membership
      // downstream.
      for (const auto& [gid, def] : gid2graph) {
        (void)gid;
        def->attr_clear(livehd::attrs::hier_color);
        for (auto n : def->body().nodes()) {
          livehd::graph_util::del_color(n);
        }
      }
    }
    uint64_t written = 0;
    for (auto fn : flat->body().nodes(hhds::Node_order::forward)) {
      const auto c = livehd::graph_util::node_color_of(fn);
      if (c == NO_COLOR) {
        continue;
      }
      auto it = origin.find(fn);
      if (it == origin.end()) {
        continue;  // a node the flattener minted itself (never happens today)
      }
      it->second.set_color(c);
      ++written;
    }
    lib->delete_graph(flat);
    lib->delete_graphio(flat_name);
    add_stats(root, flat_sizes);
    if (opts.verbose) {
      std::print(stderr, "[color.hier] {} colored over the FLAT view of its hierarchy: {} occurrence node(s) written\n", root->get_name(), written);
    }
    return true;
  };

  bool virtual_flat = false;
  if (alg == "synth" && top_g != nullptr && gid2graph.size() > 1) {
    auto* lib = top_g->get_io() ? top_g->get_io()->get_library() : nullptr;
    std::string why;
    if (lib != nullptr && !hierarchy_is_flattenable(top_g, gid2graph, &why)) {
      // Not an error: colour per def, exactly as before, and say why the regions
      // will stop at module boundaries.
      livehd::diag::warn("pass.color", "hier-flat-skipped", "unsupported")
          .msg("colouring each def separately: the hierarchy under '{}' cannot be flattened -- {}", top_g->get_name(), why)
          .hint("regions will not cross module boundaries, so a cone that spans defs stays split")
          .emit();
      lib = nullptr;
    }
    if (lib != nullptr) {
      if (!color_flat_view(top_g, lib, &flat_info)) {
        return;  // diag already emitted (recursive hierarchy, replicated Sub, ...)
      }
      virtual_flat = true;
    }
  }

  // One def at a time: the algorithms are per-def, so `stats` folds each def's
  // outcome into the cross-def aggregate here. Without --stats the sink stays
  // null and apply_coloring skips the tallying entirely.
  auto color_def = [&](hhds::Graph* g) {
    Def_color_sizes sizes;
    Color_opts o = opts;
    o.sizes = stats ? &sizes : nullptr;
    if (loop_bodies.contains(g->get_gid())) {
      livehd::color::Color_flat(o).label(g);
    } else {
      run_one(alg, g, o, var);
    }
    add_stats(g, sizes);
  };

  if (virtual_flat) {
    // The flat view contains each loop and each reused definition as an opaque
    // node. A loop body still needs its single implementation color, and a
    // reused definition is colored like the top.
    std::vector<hhds::Gid> bodies(retained_bodies.begin(), retained_bodies.end());
    std::ranges::sort(bodies);
    for (auto gid : bodies) {
      auto* def = gid2graph.at(gid);
      if (loop_bodies.contains(gid)) {
        color_def(def);
      } else if (!color_flat_view(def, top_g->get_io()->get_library(), nullptr)) {
        return;
      }
    }
  } else if (top_g != nullptr) {
    // Top-driven hierarchical walk: color the top plus every unique sub-def
    // reachable through the instance hierarchy (hhds hier_range yields one
    // Hier_instance per subnode at every depth). Each unique def is colored
    // once via the per-def algorithm.
    absl::flat_hash_set<hhds::Gid> todo;
    todo.insert(top_g->get_gid());
    for (auto inst : top_g->grouped_hierarchy().instances()) {
      todo.insert(inst.get_target_gid());
    }
    for (auto gid : todo) {
      auto it = gid2graph.find(gid);
      if (it != gid2graph.end()) {
        color_def(it->second);
      }
    }
  } else {
    for (const auto& g : var.graphs) {
      if (g) {
        color_def(g.get());
      }
    }
  }

  if (stats) {
    stats_acc.report(alg, opts.verbose);
  }

  if (top_g != nullptr) {
    // preserve_seeded_info keeps the block-attribute members ("seeded",
    // "region_opts") alive across this rebuild.
    // Under virtual flattening the per-color region/instance counts describe the
    // FLAT design, so they were captured off the scratch def before it was
    // deleted; top_g's own body holds only the top's share of each color and
    // would under-report every one of them.
    const auto info = preserve_seeded_info(
        top_g, flat_info.empty() ? build_coloring_info_json(top_g, top.empty() ? top_g->get_name() : top, alg, params_json(alg, var, false)) : flat_info);
    set_coloring_info(top_g, info);
  }
}
