// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Standalone graph-pass command plumbing, including semdiff.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <tuple>

#include "color_common.hpp"
#include "core/hash_util.hpp"
#include "design_prepare.hpp"
#include "diag.hpp"
#include "fflop.hpp"
#include "fflop_verify.hpp"
#include "file_utils.hpp"
#include "graph_library_singleton.hpp"
#include "hhds/graph.hpp"
#include "inline_sub.hpp"
#include "lhd_kernel_internal.hpp"
#include "lhd_semdiff.hpp"
#include "lnast_llvm.hpp"
#include "lnast_sim.hpp"
#include "nest_regions.hpp"
#include "node_util.hpp"
#include "pass.hpp"
#include "proof_prep.hpp"
#include "query.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "semdiff.hpp"
#include "split_selfref.hpp"
#include "str_tools.hpp"
#include "synth_policy.hpp"

namespace lhd {

// ---- semdiff (structural diff/match: stamp the `match` attribute) -----------

int collapse_side_fluid_flops(const Options& opts, Eprp_var& ref_var, Eprp_var& impl_var) {
  int collapsed = 0;
  // A mapped implementation may expose only the individual q/shadow
  // registers of a fluid stage. Collapsing just the RTL side then loses
  // every one of their bit names. As in LEC, intersect the verified
  // instances before rewriting either library in a cell-model comparison.
  const bool mapped = !opts.libs.empty();
  absl::flat_hash_set<std::string> verified[2];
  if (mapped) {
    size_t side_index = 0;
    for (auto* side : {&ref_var, &impl_var}) {
      for (const auto& g : side->graphs) {
        if (g) {
          (void)livehd::lec::collapse_verified_fluid_flops(
              *g,
              [&](const std::string& key) {
                verified[side_index].insert(key);
                return false;
              },
              true);
        }
      }
      ++side_index;
    }
  }
  for (auto* side : {&ref_var, &impl_var}) {
    for (const auto& g : side->graphs) {
      if (g) {
        if (!mapped) {
          collapsed += livehd::lec::collapse_verified_fluid_flops(*g);
        } else if (!verified[0].empty() && !verified[1].empty()) {
          collapsed += livehd::lec::collapse_verified_fluid_flops(
              *g, [&](const std::string& key) { return verified[0].contains(key) && verified[1].contains(key); }, false);
        }
      }
    }
  }
  return collapsed;
}

namespace {
// The module behind a parameter variant: `ff` of `ff_p1` (numbered by the
// Verilog reader) and of `file.ff__U8` or `ff__k<hash>` (named by its parameters).
struct Variant_name {
  std::string base;
  bool numbered = false;
};
Variant_name variant_name(std::string_view name) {
  const auto dot = name.rfind('.');
  auto entity = dot == std::string_view::npos ? name : name.substr(dot + 1);
  if (const auto at = entity.find("__"); at != std::string_view::npos && at != 0) {
    return {std::string{entity.substr(0, at)}, false};
  }
  const auto digits = entity.find_last_not_of("0123456789");
  if (digits != std::string_view::npos && digits + 1 < entity.size() && digits >= 2 && entity.substr(digits - 1, 2) == "_p") {
    return {std::string{entity.substr(0, digits - 1)}, true};
  }
  return {std::string{entity}, false};
}

// The graph `want` names, null when there is none.
hhds::Graph* graph_of_top(const Eprp_var& var, std::string_view want) {
  std::vector<std::string> names;
  for (const auto& g : var.graphs) {
    if (g) {
      names.emplace_back(g->get_name());
    }
  }
  const auto name = want.empty() ? std::string{} : resolve_top_name(names, want, "");
  for (const auto& g : var.graphs) {
    if (g && !name.empty() && g->get_name() == name) {
      return g.get();
    }
  }
  return nullptr;
}

bool instantiates(const hhds::Graph* graph, const hhds::Graph* child) {
  absl::flat_hash_set<const hhds::Graph*> seen{graph};
  std::vector<const hhds::Graph*> pending{graph};
  while (!pending.empty()) {
    const auto* at = pending.back();
    pending.pop_back();
    for (const auto node : at->body().nodes()) {
      const auto def = node.get_subnode_graph();
      if (def.get() == child) {
        return true;
      }
      if (def && seen.insert(def.get()).second) {
        pending.push_back(def.get());
      }
    }
  }
  return false;
}

std::vector<std::pair<std::string, int64_t>> port_shape(const hhds::Graph& g) {
  std::vector<std::pair<std::string, int64_t>> ports;
  if (const auto io = g.get_io()) {
    for (const auto* decls : {&io->get_input_pin_decls(), &io->get_output_pin_decls()}) {
      for (const auto& decl : *decls) {
        ports.emplace_back(decl.name, decl.bits);
      }
    }
  }
  std::ranges::sort(ports);
  return ports;
}
}  // namespace

Variant_pairing pair_variants(const Options& opts, const Eprp_var& ref_var, const Eprp_var& impl_var) {
  namespace gu = livehd::graph_util;
  struct Family {
    std::vector<hhds::Graph*> side[2];
    bool numbered = false;
  };
  std::map<std::string, Family> families;
  absl::flat_hash_map<const hhds::Graph*, Family*> family_of;
  for (const int side : {0, 1}) {
    for (const auto& g : side == 0 ? ref_var.graphs : impl_var.graphs) {
      if (g) {
        const auto name = variant_name(g->get_name());
        auto& family = families[name.base];
        family.side[side].push_back(g.get());
        family.numbered |= name.numbered;
        family_of[g.get()] = &family;
      }
    }
  }
  Variant_pairing out;
  std::vector<std::pair<hhds::Graph*, hhds::Graph*>> pending;
  absl::flat_hash_set<std::pair<const hhds::Graph*, const hhds::Graph*>> seen;
  const auto visit = [&](hhds::Graph* a, hhds::Graph* b) {
    if (a != nullptr && b != nullptr && seen.emplace(a, b).second) {
      pending.emplace_back(a, b);
      out.one_path.emplace_back(a, b);
    }
  };
  std::vector<Family*> open;
  for (auto& [base, family] : families) {
    auto& [a, b] = family.side;
    if (a.empty() || b.empty()) {
      continue;
    }
    for (auto* list : {&a, &b}) {
      std::ranges::sort(*list, {}, [](const auto* g) { return std::string{g->get_name()}; });
    }
    if (a.size() == 1 && b.size() == 1) {
      visit(a.front(), b.front());
      if (str_tools::canonical_entity_name(a.front()->get_name()) == str_tools::canonical_entity_name(b.front()->get_name())) {
        continue;  // the name tells
      }
    }
    open.push_back(&family);
  }
  if (open.empty()) {
    return out;
  }
  auto* const ref_top = graph_of_top(ref_var, !opts.ref_top.empty() ? opts.ref_top : opts.top);
  auto* const impl_top = graph_of_top(impl_var, !opts.impl_top.empty() ? opts.impl_top : opts.top);
  visit(ref_top, impl_top);

  // The instances the two sides have at one path.
  absl::flat_hash_map<std::pair<const hhds::Graph*, const hhds::Graph*>, size_t> votes;
  if (ref_top != nullptr && impl_top != nullptr) {
    votes[{ref_top, impl_top}] = std::numeric_limits<size_t>::max() / 2;  // asked for
  }
  while (!pending.empty()) {
    const auto [a, b] = pending.back();
    pending.pop_back();
    absl::flat_hash_map<std::string, hhds::Graph*> children;
    const auto each_child = [&](hhds::Graph* g, auto&& fn) {
      for (const auto node : g->body().nodes()) {
        if (gu::type_op_of(node) == Ntype_op::Sub) {
          if (const auto def = node.get_subnode_graph(); def && family_of.contains(def.get())) {
            fn(gu::logical_hier_name(gu::default_instance_name(node)), def.get());
          }
        }
      }
    };
    each_child(a, [&](std::string name, hhds::Graph* def) { children.emplace(std::move(name), def); });
    each_child(b, [&](const std::string& name, hhds::Graph* def) {
      if (const auto it = children.find(name); it != children.end() && family_of.at(it->second) == family_of.at(def)) {
        ++votes[{it->second, def}];
        visit(it->second, def);
      }
    });
  }

  for (const auto* family : open) {
    struct Choice {
      size_t votes = 0;
      bool ports = false, name = false;
      hhds::Graph *a = nullptr, *b = nullptr;
    };
    std::vector<Choice> choices;
    absl::flat_hash_set<const hhds::Graph*> placed;  // some instance of it is on the other side
    for (auto* a : family->side[0]) {
      const auto shape = port_shape(*a);
      for (auto* b : family->side[1]) {
        const auto it = votes.find({a, b});
        if (it != votes.end()) {
          placed.insert({a, b});
        }
        choices.push_back({it == votes.end() ? 0 : it->second, shape == port_shape(*b),
                           str_tools::canonical_entity_name(a->get_name()) == str_tools::canonical_entity_name(b->get_name()), a, b});
      }
    }
    const bool one = family->side[0].size() == 1 && family->side[1].size() == 1;
    std::erase_if(choices, [&](const Choice& c) {
      if (c.votes != 0) {
        return false;
      }
      // Without a common path: a name made of the parameters tells, a number only with the same ports.
      const bool moved = !placed.contains(c.a) && !placed.contains(c.b);
      return family->numbered ? !moved || !(c.ports || (c.name && one)) : !c.name;
    });
    std::ranges::stable_sort(choices, [&](const Choice& x, const Choice& y) {
      if (!family->numbered && x.name != y.name) {
        return x.name;
      }
      return std::tuple{x.votes, x.ports, x.name} > std::tuple{y.votes, y.ports, y.name};
    });
    absl::flat_hash_set<const hhds::Graph*> taken;
    for (const auto& c : choices) {
      if (!taken.contains(c.a) && !taken.contains(c.b)) {
        taken.insert({c.a, c.b});
        out.impl_of.emplace(c.a, c.b);
      }
    }
    for (const int side : {0, 1}) {
      for (auto* g : family->side[side]) {
        if (side == 0) {
          out.impl_of.try_emplace(g, nullptr);
        }
        out.paired[side].emplace(g->get_name(), taken.contains(g));
      }
    }
  }
  return out;
}

namespace {
// One side has two variants of a module where the other has one: the variant
// without a partner is dissolved into its caller, but the instance the other
// side has at that path is of the variant that did pair, and would keep its
// state out of the caller it is compared in. Splice the two together. Returns
// the splices per side and adds the variants without a partner to `absorbed`.
std::array<size_t, 2> dissolve_crossed_variants(const Variant_pairing& variants, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>& sub_lib,
                                                absl::flat_hash_set<std::string>& absorbed) {
  namespace gu = livehd::graph_util;
  std::array<size_t, 2> done{};
  const auto lost = [&](size_t side, std::string_view name) {
    const auto it = variants.paired[side].find(name);
    return it != variants.paired[side].end() && !it->second;
  };
  for (const auto& [ref, impl] : variants.one_path) {
    if (const auto it = variants.impl_of.find(ref); it != variants.impl_of.end() && it->second != impl) {
      continue;  // not compared with each other
    }
    const std::array<hhds::Graph*, 2> host{ref, impl};
    std::array<std::optional<gu::Host_inliner>, 2> inliner;
    std::array<std::vector<hhds::Node_class>, 2> level;  // the instances to look at: of the caller, then of what was spliced
    for (const size_t side : {0, 1}) {
      for (const auto node : host[side]->body().nodes()) {
        if (gu::type_op_of(node) == Ntype_op::Sub) {
          level[side].push_back(node);
        }
      }
    }
    while (!level[0].empty() && !level[1].empty()) {
      absl::flat_hash_map<std::string, hhds::Node_class> by_name;
      const auto each = [&](size_t side, auto&& fn) {
        for (const auto& node : level[side]) {
          if (const auto def = node.get_subnode_graph(); def && !node.is_loop_subnode() && !sub_lib.contains(def->get_gid())) {
            fn(gu::logical_hier_name(gu::default_instance_name(node)), node, std::string{def->get_name()});
          }
        }
      };
      each(0, [&](std::string path, const hhds::Node_class& node, const std::string&) { by_name.emplace(std::move(path), node); });
      std::array<std::vector<hhds::Node_class>, 2> spliced;
      each(1, [&](const std::string& path, const hhds::Node_class& node, const std::string& impl_def) {
        const auto it = by_name.find(path);
        if (it == by_name.end()) {
          return;
        }
        const std::string ref_def{it->second.get_subnode_graph()->get_name()};
        if ((!lost(0, ref_def) && !lost(1, impl_def)) || variant_name(ref_def).base != variant_name(impl_def).base) {
          return;
        }
        const std::array<hhds::Node_class, 2> instance{it->second, node};
        by_name.erase(it);
        for (const size_t side : {0, 1}) {
          if (!inliner[side]) {
            inliner[side].emplace(host[side], "pass.semdiff");
          }
          if (inliner[side]->splice(instance[side], &spliced[side])) {
            ++done[side];
            const auto& def = side == 0 ? ref_def : impl_def;
            if (lost(side, def)) {
              absorbed.insert(def);
            }
          }
        }
      });
      level = std::move(spliced);
    }
    for (const size_t side : {0, 1}) {
      if (inliner[side]) {
        inliner[side].reset();
        (void)gu::split_packed_cycle_slices(host[side]);  // as the splice of a missing definition does
      }
    }
  }
  return done;
}
}  // namespace

absl::flat_hash_set<std::string> dissolve_missing_instances(const Options& opts, Eprp_var& ref_var, Eprp_var& impl_var, const Variant_pairing& variants) {
  absl::flat_hash_set<std::string> absorbed;
  // A top the sweep below would refuse is refused here too, BEFORE any
  // splice: `side` names it in the sweep's own message. A plain --top the
  // impl side lacks is no error there (the sweep resolves only the ref top),
  // so it is none here either.
  auto top_of = [](const Eprp_var& var, std::string_view want, std::string_view side) -> hhds::Graph* {
    if (want.empty()) {
      return nullptr;
    }
    std::vector<std::string> names;
    for (const auto& g : var.graphs) {
      if (g) {
        names.emplace_back(g->get_name());
      }
    }
    const auto name = resolve_top_name(names, want, "");  // quiet: the sweep below announces its own pick
    for (const auto& g : var.graphs) {
      if (g && !name.empty() && g->get_name() == name) {
        return g.get();
      }
    }
    if (!side.empty()) {
      throw Lhd_error{"config", std::format("pass semdiff: {} top '{}' not found", side, want), ""};
    }
    return nullptr;
  };
  auto* const ref_top = top_of(ref_var, !opts.ref_top.empty() ? opts.ref_top : opts.top, "ref");
  auto* const impl_top = !opts.impl_top.empty() ? top_of(impl_var, opts.impl_top, "impl") : top_of(impl_var, opts.top, "");
  // --lib lg:DIR cell-model libraries, exactly as in lec: a mapped netlist keeps its registers inside body-less
  // Liberty cell instances, and without the models (`lhd pass liberty gensim`) the splice below has no body to
  // dissolve -- the report then reads `registers impl 0/0` for a netlist full of flops. With them every mapped
  // flop is a state cell named by its instance (`x[i].flop_16`, regrouped to `x` by its bus name).
  absl::flat_hash_map<hhds::Gid, hhds::Graph*> sub_lib;
  std::vector<std::shared_ptr<hhds::Graph>> sub_lib_keep;
  for (const auto& lp : opts.libs) {
    if (lp.kind != "lg") {
      throw Lhd_error{"usage", std::format("pass semdiff --lib expects lg:DIR, got '{}:'", lp.kind),
                      "the cell-model library, e.g. --lib lg:models (`lhd pass liberty gensim cells.lib --emit-dir lg:models`)"};
    }
    if (!fs::is_directory(lp.path)) {
      throw Lhd_error{"missing_file", std::format("pass semdiff --lib not found: {}", lp.path), ""};
    }
    auto& lib = livehd::Hhds_graph_library::instance(lp.path);
    for (const hhds::Gid id : lib.all_gids()) {
      if (auto g = lib.get_graph(id)) {
        sub_lib_keep.push_back(g);
        sub_lib[id] = g.get();  // later --lib wins on a gid clash
      }
    }
  }
  // Compare the explicit gate latches that synthesis maps, including
  // gates shared by memories, registers and child clock ports. Expand
  // before inlining so the latch keeps its owning instance's path.
  if (!sub_lib.empty()) {
    for (const auto* side : {&ref_var, &impl_var}) {
      for (const auto& g : side->graphs) {
        if (g && !sub_lib.contains(g->get_gid())) {
          livehd::synth::expose_clock_gate_latches(*g);
        }
      }
    }
  }
  const auto crossed = dissolve_crossed_variants(variants, sub_lib, absorbed);
  const auto ref_flat = livehd::single_edge::inline_instances_missing_from_other_side(sub_lib, ref_var.graphs, impl_var.graphs, ref_top, &absorbed, {}, nullptr,
                                                                                      /*keep_clock_gates=*/false, &variants.paired[0]);
  const auto impl_flat
      = livehd::single_edge::inline_instances_missing_from_other_side(sub_lib, impl_var.graphs, ref_var.graphs, impl_top, &absorbed, {}, nullptr,
                                                                      /*keep_clock_gates=*/false, &variants.paired[1]);
  if (ref_flat + impl_flat + crossed[0] + crossed[1] > 0 && !opts.quiet) {
    std::print("semdiff: inlined {} ref and {} impl instance(s) absent from the other hierarchy\n", ref_flat + crossed[0], impl_flat + crossed[1]);
  }
  // The stateful cell models are spliced where their instances now stand (the regions above are dissolved), so
  // each mapped flop or latch is real body state named after its instance -- what lec does before it cuts state.
  // The combinational cells stay instances: the name correspondence does not need their function.
  if (!sub_lib.empty()) {
    for (const auto* side : {&ref_var, &impl_var}) {
      for (const auto& g : side->graphs) {
        if (!g || sub_lib.contains(g->get_gid())) {
          continue;
        }
        if (auto why = livehd::single_edge::inline_stateful_lib_cells(sub_lib, g.get()); !why.empty()) {
          throw Lhd_error{"unsupported", std::format("pass semdiff: a --lib cell model does not bind to its instance in '{}': {}", g->get_name(), why),
                          "regenerate the models from the Liberty the netlist was mapped with"};
        }
      }
    }
  }
  return absorbed;
}

Semdiff_pairing pair_semdiff_definitions(const Options& opts, const Eprp_var& ref_var, const Eprp_var& impl_var,
                                         const absl::flat_hash_set<std::string>& absorbed, const Variant_pairing& variants) {
  // Mirrors lec_hierarchical's correspondence: defs pair by CANONICAL entity
  // (post-'.' tail with primitive `__uN/sN/bool` specialization suffixes
  // stripped — str_tools::canonical_entity_name; before the consolidation
  // semdiff used the bare tail and did NOT actually mirror lec) when the
  // entity is side-unique, else full name; scoped to --top's transitive
  // ref-side subtree when a top is given, else every shared def.
  namespace gu = livehd::graph_util;
  Semdiff_pairing out;
  auto& want_top = out.top;
  hhds::Graph* top_impl = nullptr;  // the partner --impl-top asks for
  Entity_canonicalizer canon_ref(ref_var);
  Entity_canonicalizer canon_impl(impl_var);
  absl::flat_hash_map<std::string, hhds::Graph*> ref_by_name, impl_by_name;
  for (auto& g : ref_var.graphs) {
    if (g) {
      ref_by_name[canon_ref(g->get_name())] = g.get();
    }
  }
  for (auto& g : impl_var.graphs) {
    if (g) {
      impl_by_name[canon_impl(g->get_name())] = g.get();
    }
  }
  // Scope: --top's ref-side transitive subtree (over ALL ref defs, so
  // one-sided children are still visited and reported), else every ref def.
  std::vector<std::string> scope;  // ref canon keys, leaves-first
  absl::flat_hash_map<std::string, std::vector<std::string>> children;
  for (auto& [name, g] : ref_by_name) {
    absl::flat_hash_set<std::string> seen;
    for (auto node : g->body().nodes(hhds::Node_order::forward)) {
      if (gu::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      auto sio = node.get_subnode_io();
      if (!sio) {
        continue;
      }
      std::string cn = canon_ref(sio->get_name());
      if (ref_by_name.contains(cn) && seen.insert(cn).second) {
        children[name].push_back(cn);
      }
    }
    std::ranges::sort(children[name]);
  }
  want_top = !opts.ref_top.empty() ? opts.ref_top : opts.top;
  if (want_top.empty() && !opts.impl_top.empty()) {
    // --impl-top names the ref top's renamed counterpart; anchor the pair on
    // the sole ref def when no --ref-top/--top disambiguates.
    if (ref_by_name.size() == 1) {
      want_top = ref_by_name.begin()->first;
    } else {
      throw Lhd_error{"usage", "pass semdiff: --impl-top needs --ref-top (or --top) when the ref library holds several defs", ""};
    }
  }
  if (!want_top.empty()) {
    // Accept the top as full name or unambiguous entity (lec's rule, via
    // the shared resolver — it warns when the fallback substitutes).
    std::vector<std::string> ref_names;
    ref_names.reserve(ref_var.graphs.size());
    for (const auto& g : ref_var.graphs) {
      if (g) {
        ref_names.emplace_back(g->get_name());
      }
    }
    const std::string resolved = resolve_top_name(ref_names, want_top, "pass.semdiff");
    if (resolved.empty()) {
      throw Lhd_error{"config", std::format("pass semdiff: ref top '{}' not found", want_top), ""};
    }
    const std::string top_key = canon_ref(resolved);
    if (!opts.impl_top.empty()) {
      // Renamed-top compare: the sweep pairs defs by canonical name, which
      // can never find a differently-named counterpart — seed the explicit
      // top pair under the ref key (children still pair by name).
      std::vector<std::string> impl_names;
      impl_names.reserve(impl_var.graphs.size());
      for (const auto& g : impl_var.graphs) {
        if (g) {
          impl_names.emplace_back(g->get_name());
        }
      }
      const std::string iresolved = resolve_top_name(impl_names, opts.impl_top, "pass.semdiff");
      if (iresolved.empty()) {
        throw Lhd_error{"config", std::format("pass semdiff: impl top '{}' not found", opts.impl_top), ""};
      }
      top_impl = impl_by_name.at(canon_impl(iresolved));
      // Where one top only wraps the module that is the other one, that module pairs by its name and the wrapper has no partner.
      const auto own = canon_impl(iresolved);
      const auto wrapped = impl_by_name.find(top_key);
      const bool wraps = own != top_key
                         && (std::ranges::contains(postorder_sub_hierarchy(children, top_key), own)
                             || (wrapped != impl_by_name.end() && instantiates(top_impl, wrapped->second)));
      if (wraps) {
        top_impl = nullptr;
      } else {
        impl_by_name[top_key] = top_impl;
      }
    }
    scope = postorder_sub_hierarchy(children, top_key);
  } else {
    for (auto& [name, g] : ref_by_name) {
      if (!absorbed.contains(std::string{g->get_name()})) {  // dissolved into the defs that call it
        scope.push_back(name);
      }
    }
    std::sort(scope.begin(), scope.end());
  }
  for (const auto& name : scope) {
    auto rit = ref_by_name.find(name);
    auto iit = impl_by_name.find(name);
    if (rit == ref_by_name.end()) {
      // Defensive: every use of `ref` assumes the scope DFS could only ever
      // push names that are ref keys. When that assumption broke the symptom
      // was an absl end()-deref ABORT with no message.
      throw Lhd_error{"internal", std::format("pass semdiff: scoped def '{}' has no ref graph", name),
                      "the --top/--ref-top name resolved to a def the sweep cannot address"};
    }
    auto* impl = iit == impl_by_name.end() ? nullptr : iit->second;
    if (impl == nullptr || impl != top_impl) {
      if (const auto variant = variants.impl_of.find(rit->second); variant != variants.impl_of.end()) {
        impl = variant->second;
      }
      if (impl != nullptr && impl == top_impl) {
        impl = nullptr;
      }
    }
    out.definitions.push_back({name, rit->second, impl});
  }
  return out;
}

// `lhd pass semdiff --ref lg:A --impl lg:B [--top m]`: structural LEC. Mirrors
// lec_command (two sides, per-side top pick) but instead of an SMT proof it
// calls semdiff::structural_match to stamp corresponding nodes/pins of both
// libraries with a shared `match` id (0 = no counterpart), then saves both lg:
// back in place — so the diff is greppable (`lhd tool grep match=0 lg:B`) and
// visualizable (`lhd tool diff lg:A lg:B --match`). v1 marks lg: libraries in
// place, so both sides must be lg: (compile sources to lg: first); the
// structural_match API itself is kind-agnostic (pass.semdiff / a future lec).
// Reached only through pass_command (`lhd pass semdiff`), not a top-level word.
void semdiff_command(Options& opts, Result& res) {
  setup_diag(opts, "semdiff");
  if (opts.impl_path.empty() || opts.ref_path.empty()) {
    throw Lhd_error{"usage", "pass semdiff requires --ref lg:DIR and --impl lg:DIR", "e.g. `lhd pass semdiff --ref lg:gold --impl lg:opt --top adder`"};
  }
  if (opts.ref_kind != "lg" || opts.impl_kind != "lg") {
    throw Lhd_error{"usage", "v1 semdiff marks lg: libraries in place, so both --ref and --impl must be lg:DIR",
                    "compile sources to lg: first (e.g. `lhd compile a.v --emit-dir lg:gold`)"};
  }
  if (fs::weakly_canonical(opts.ref_path) == fs::weakly_canonical(opts.impl_path)) {
    throw Lhd_error{"usage", "pass semdiff --ref and --impl must be different lg: libraries", ""};
  }

  // Each side loads from its OWN library instance, so the two graphs keep
  // independent gids and attr stores (the cross-library trap) — hold the two
  // Graph* directly.
  Eprp_var ref_var;
  Eprp_var impl_var;
  load_side_graphs(opts, res, opts.ref_kind, opts.ref_path, "ref", ref_var);
  load_side_graphs(opts, res, opts.impl_kind, opts.impl_path, "impl", impl_var);

  Eprp_var::Eprp_dict labels;
  merge_sets(opts, "pass.semdiff", labels);
  auto label = [&](std::string_view k, std::string_view def) -> std::string {
    auto it = labels.find(std::string{k});
    return it == labels.end() ? std::string{def} : it->second;
  };
  auto truthy = [&](std::string_view k, std::string_view def) {
    auto v = label(k, def);
    if (v.empty()) {
      v = def;  // a registry-injected empty default means "unset"
    }
    return v != "false" && v != "0";
  };
  // `stats` is a PRESET, not just a report toggle: "how well do these two
  // designs correspond?" needs the state tiers on, and a single-def node count
  // answers nothing. An explicit --set of any implied key still wins — label()
  // returns the registry default only when the key is absent, so
  // --stats / lhd.stats selects reporting across passes. hier is on by default
  // (like every hier option): sweep the whole def DAG; hier=false compares one
  // top pair.
  using livehd::semdiff::Input_usage_mode;
  const auto usage = label("input_usage", "off");
  auto usage_mode = Input_usage_mode::off;
  if (usage == "all") {
    usage_mode = Input_usage_mode::all;
  } else if (usage == "changes" || usage == "true" || usage == "1") {
    usage_mode = Input_usage_mode::changes;
  } else if (usage != "off" && usage != "false" && usage != "0" && !usage.empty()) {
    throw Lhd_error{"usage", "--set pass.semdiff.input_usage expects off|changes|all", ""};
  }
  const bool stats = opts.stats || usage_mode != Input_usage_mode::off;
  const bool hier = truthy("hier", "1");
  // --set pass.semdiff.fflop=true: every instance of a fluid-flop module (the
  // Verilog fflop of tech/rtl/fluid, its translation, a Pyrope fluid stage's
  // generated lambda) becomes one Fflop cell on both sides first, so the two
  // designs pair fluid flop to fluid flop (graph/fflop.hpp; in memory only).
  // Default: on whenever the run does not write the libraries back.
  const bool saving = truthy("save", stats ? "0" : "1");
  if (truthy("fflop", saving ? "false" : "true")) {
    if (saving) {
      throw Lhd_error{"usage", "pass semdiff: fflop=true collapses fluid flops in the loaded libraries, which a saving run would write back",
                      "pass --set pass.semdiff.save=0 (the --stats default), or use `lhd pass fflop` to write a collapsed copy"};
    }
    const int collapsed = collapse_side_fluid_flops(opts, ref_var, impl_var);
    if (!opts.quiet) {
      std::print("semdiff: collapsed {} fluid flop instance(s) into Fflop cells (each proven equivalent to fflop.v)\n", collapsed);
    }
  }

  livehd::semdiff::Semdiff_options o;
  o.input_usage = usage_mode;
  o.matching_names = truthy("matching_names", stats ? "true" : "false");
  // --set pass.semdiff.match=ref=impl,... or @FILE: explicit state pairs (the
  // formal.lec.match spelling), tier-1 anchors like a name match.
  if (auto spec = label("match", ""); !spec.empty()) {
    std::string text = spec;
    if (spec.front() == '@') {
      const std::string path = spec.substr(1);
      if (!fs::is_regular_file(path)) {
        throw Lhd_error{"missing_file", std::format("pass.semdiff.match file not found: {}", path), ""};
      }
      std::ifstream f(path);
      std::stringstream ss;
      ss << f.rdbuf();
      text = ss.str();
    }
    o.seed_pairs = livehd::lec::parse_match_pairs(text);
  }
  o.state_pairing = truthy("state_pairing", stats ? "true" : "false");
  o.project_state_bits = stats;
  o.dump_state = truthy("dump_state", "false");
  o.id_granularity = label("id_granularity", "pair");
  o.verbose = false;  // the command prints its own summary below
  if (o.id_granularity != "pair" && o.id_granularity != "region") {
    throw Lhd_error{"usage", std::format("--set pass.semdiff.id_granularity expects pair|region, got '{}'", o.id_granularity), ""};
  }
  if (auto v = label("name_noise", "0"); !v.empty() && v != "0") {
    char* end = nullptr;
    double frac = std::strtod(v.c_str(), &end);
    if (end == v.c_str() || frac < 0.0 || frac > 1.0) {
      throw Lhd_error{"usage", std::format("--set pass.semdiff.name_noise expects a fraction in [0,1], got '{}'", v), ""};
    }
    o.name_noise = frac;
  }
  if (auto v = label("noise_seed", "1"); !v.empty()) {
    o.noise_seed = std::strtoull(v.c_str(), nullptr, 10);
  }
  if (auto v = label("synalign_maxiter", "64"); !v.empty()) {
    o.synalign_maxiter = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
    if (o.synalign_maxiter == 0) {
      throw Lhd_error{"usage", "--set pass.semdiff.synalign_maxiter expects a round count >= 1", ""};
    }
  }
  if (auto v = label("explain_noise", "0"); !v.empty()) {
    o.explain_noise = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
  }
  // Stats sweeps are the iterate-on-the-matcher loop; re-saving two whole
  // libraries per iteration is pure drag, so stats defaults save OFF. Plain
  // runs save, keeping the mark-in-place `match` workflow (tool grep/diff).
  const bool save = truthy("save", stats ? "0" : "1");

  // Answer "do these designs correspond?" for the hierarchy `lhd lec` actually
  // compares: an instance whose definition the other side lacks (a cgen memory
  // wrapper `cgen_memory_*`, a synthesis region, a helper module one front end
  // flattened) is dissolved into the definitions both sides keep, by the same
  // single_edge::inline_instances_missing_from_other_side lec[hier] calls. Its
  // state is then counted where the other side holds it -- a memory behind a
  // wrapper pairs memory-to-memory with the other side's memory instead of
  // reading `memories ref 0/N` while lec pairs it. The splice edits the loaded
  // libraries, so it never meets a run that saves them (mark in place).
  const bool inline_absent = truthy("inline_absent", stats ? "1" : "0");
  if (inline_absent && save) {
    throw Lhd_error{"usage", "pass semdiff: inline_absent dissolves hierarchy in the loaded libraries, which a saving run would write back",
                    "pass --set pass.semdiff.save=0 (the --stats default), or --set pass.semdiff.inline_absent=0"};
  }
  absl::flat_hash_set<std::string> absorbed;  // definitions dissolved into their callers
  const auto variants = hier ? pair_variants(opts, ref_var, impl_var) : Variant_pairing{};
  if (inline_absent) {
    absorbed = dissolve_missing_instances(opts, ref_var, impl_var, variants);
  }

  res.recipe_steps.emplace_back(std::format("pass.semdiff matching_names:{} state_pairing:{} hier:{} id_granularity:{}{}", o.matching_names, o.state_pairing,
                                            hier, o.id_granularity, inline_absent ? " inline_absent:true" : ""));

  // The state-correspondence stats line — the per-def and aggregate instrument
  // for iterating on the tier-2 matcher (two-tier correspondence).
  auto print_state = [](std::string_view tag, const livehd::semdiff::State_stats& st) {
    std::print(
        "semdiff[state]{}: state ref/impl {}/{} (mems {}/{}), name-paired {} (grouped {}/{}), full-paired {} ({} rounds), "
        "unpaired ref {} (ambiguous {}) impl {} (ambiguous {})\n",
        tag, st.a_total, st.b_total, st.a_mems, st.b_mems, st.name_pairs, st.a_name_grouped, st.b_name_grouped, st.full_pairs, st.rounds, st.a_unpaired,
        st.a_ambiguous, st.b_unpaired, st.b_ambiguous);
    if (st.noised != 0) {
      std::print("semdiff[noise]{}: noised {} recovered {} (correct {}, wrong {})\n", tag, st.noised, st.noised_recovered, st.noised_correct,
                 st.noised_recovered - st.noised_correct);
    }
  };

  // The `stats` report: the one-screen "do these two designs correspond?" answer.
  // Deliberately reports BOTH sides — a ref-side-only view hides impl-side extra
  // logic (the flatten/inline asymmetry that makes a diff look clean from one
  // end). `pct` guards div-by-zero on empty designs.
  auto print_stats = [](uint32_t def_pairs, uint32_t ref_only, uint64_t a_matched, uint64_t a_total, uint64_t b_matched, uint64_t b_total, uint64_t regions,
                        const livehd::semdiff::State_stats& st) {
    auto pct = [](uint64_t n, uint64_t d) { return d == 0 ? 100.0 : 100.0 * static_cast<double>(n) / static_cast<double>(d); };
    // Registers = every state cell that is not a Memory; the pair counts carry
    // their own Memory subset so both rows are exact rather than inferred.
    const uint32_t a_regs = st.a_total - st.a_mems;
    const uint32_t b_regs = st.b_total - st.b_mems;
    const uint32_t a_paired_regs = st.a_paired - st.a_paired_mems;
    const uint32_t b_paired_regs = st.b_paired - st.b_paired_mems;
    std::print("semdiff[stats]: defs      {} paired, {} ref-only\n", def_pairs, ref_only);
    std::print("semdiff[stats]: nodes     ref {}/{} matched ({:.1f}%), impl {}/{} matched ({:.1f}%), {} region(s)\n", a_matched, a_total,
               pct(a_matched, a_total), b_matched, b_total, pct(b_matched, b_total), regions);
    std::print("semdiff[stats]: registers ref {}/{} paired ({:.1f}%), impl {}/{} — ref pairs by name {}, by structure {}\n", a_paired_regs, a_regs,
               pct(a_paired_regs, a_regs), b_paired_regs, b_regs, st.name_pairs - st.name_pairs_mem, st.full_pairs - st.full_pairs_mem);
    std::print("semdiff[stats]: memories  ref {}/{} paired ({:.1f}%), impl {}/{} — ref pairs by name {}, by structure {}\n", st.a_paired_mems, st.a_mems,
               pct(st.a_paired_mems, st.a_mems), st.b_paired_mems, st.b_mems, st.name_pairs_mem, st.full_pairs_mem);
    std::print("semdiff[stats]: UNMATCHED ref {} node(s) / {} state ({} ambiguous), impl {} node(s) / {} state ({} ambiguous)\n", a_total - a_matched,
               st.a_unpaired, st.a_ambiguous, b_total - b_matched, st.b_unpaired, st.b_ambiguous);
    if (st.projected_name_pairs != 0) {
      std::print("semdiff[stats]: projected {} register name pair(s) with eliminated bits; requires retained-state proof\n", st.projected_name_pairs);
    }
    if (st.projection_candidates != 0) {
      std::print("semdiff[stats]: {} renamed register projection candidate(s); requires initial-state and transition proof\n", st.projection_candidates);
    }
    if (st.memory_projection_candidates != 0) {
      std::print("semdiff[stats]: {} memory storage-bank candidate(s); requires initial-state and transition proof\n", st.memory_projection_candidates);
    }
    if (st.memory_partial_candidates != 0) {
      std::print(
          "semdiff[stats]: {} memory partial bank(s): {} storage bits keep their memory names, {} removed (unread); "
          "a name relation, not a correspondence\n",
          st.memory_partial_candidates, st.memory_partial_kept_bits, st.memory_partial_removed_bits);
    }
    // What the unpaired state of each side is: a memory the other side holds as registers, the storage bits of a memory
    // the other side keeps (both named after it), clock-gate latches synthesis inserted, and the rest -- the state whose name was lost or that has no
    // source counterpart. Only the last is a naming gap.
    const auto explain = [](std::string_view side, uint32_t memories, uint64_t bank_bits, uint32_t gates, uint32_t other) {
      if (memories == 0 && bank_bits == 0 && gates == 0) {
        return;
      }
      std::print("semdiff[stats]: {} unpaired state: {} lowered memory(ies), {} lowered-memory bit(s) in banks, {} inserted clock gate(s), {} other\n", side,
                 memories, bank_bits, gates, other);
    };
    explain("ref ", st.a_lowered_mems, st.a_bank_bits, st.a_clock_gates, st.a_other);
    explain("impl", st.b_lowered_mems, st.b_bank_bits, st.b_clock_gates, st.b_other);
    const bool clean = a_matched == a_total && b_matched == b_total && st.a_unpaired == 0 && st.b_unpaired == 0 && st.projected_name_pairs == 0
                       && st.projection_candidates == 0 && st.memory_projection_candidates == 0 && st.memory_partial_candidates == 0 && ref_only == 0;
    std::print("semdiff[stats]: => {}\n",
               clean ? "designs fully correspond" : "DIFFERENCES present (grep the `match=0` nodes: `lhd tool grep match=0 lg:<impl>`)");
  };

  struct Definition_inputs {
    std::string ref, impl;
    livehd::semdiff::Input_usage inputs;
  };
  std::vector<Definition_inputs> reports;
  auto note_inputs = [&](std::string_view ref, std::string_view impl, livehd::semdiff::Match_result& r) {
    if (usage_mode == Input_usage_mode::off) {
      return;
    }
    if (!opts.quiet) {
      r.input_usage.print(ref);
    }
    reports.push_back({std::string(ref), std::string(impl), std::move(r.input_usage)});
  };

  // The same totals as the envelope's "qor" member (kind "semdiff"), so a caller never reads them from the log.
  auto record_stats = [&res, &reports, usage_mode](uint32_t def_pairs, uint32_t ref_only, uint64_t a_matched, uint64_t a_total, uint64_t b_matched,
                                                   uint64_t b_total, const livehd::semdiff::State_stats& st) {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
    const auto side = [&w](std::string_view name, uint64_t matched, uint64_t total) {
      w.Key(name.data(), static_cast<rapidjson::SizeType>(name.size()));
      w.StartObject();
      w.Key("matched");
      w.Uint64(matched);
      w.Key("total");
      w.Uint64(total);
      w.EndObject();
    };
    const auto pair = [&](const char* name, uint64_t a_done, uint64_t a_all, uint64_t b_done, uint64_t b_all) {
      w.Key(name);
      w.StartObject();
      side("ref", a_done, a_all);
      side("impl", b_done, b_all);
      w.EndObject();
    };
    const auto unpaired = [&w](const char* name, uint32_t total, uint32_t memories, uint64_t bank_bits, uint32_t gates, uint32_t other, uint32_t ambiguous) {
      w.Key(name);
      w.StartObject();
      w.Key("total");
      w.Uint(total);
      w.Key("lowered_memories");
      w.Uint(memories);
      w.Key("lowered_memory_bits");
      w.Uint64(bank_bits);
      w.Key("inserted_clock_gates");
      w.Uint(gates);
      w.Key("other");
      w.Uint(other);
      w.Key("ambiguous");
      w.Uint(ambiguous);
      w.EndObject();
    };
    w.StartObject();
    w.Key("kind");
    w.String("semdiff");
    pair("defs", def_pairs, def_pairs + ref_only, def_pairs, def_pairs);
    pair("nodes", a_matched, a_total, b_matched, b_total);
    pair("registers", st.a_paired - st.a_paired_mems, st.a_total - st.a_mems, st.b_paired - st.b_paired_mems, st.b_total - st.b_mems);
    pair("memories", st.a_paired_mems, st.a_mems, st.b_paired_mems, st.b_mems);
    w.Key("unpaired");
    w.StartObject();
    unpaired("ref", st.a_unpaired, st.a_lowered_mems, st.a_bank_bits, st.a_clock_gates, st.a_other, st.a_ambiguous);
    unpaired("impl", st.b_unpaired, st.b_lowered_mems, st.b_bank_bits, st.b_clock_gates, st.b_other, st.b_ambiguous);
    w.EndObject();
    if (usage_mode != Input_usage_mode::off) {
      uint64_t compared = 0, changed = 0;
      auto field = [&](const char* key, const std::string& value) {
        w.Key(key);
        w.String(value.c_str());
      };
      auto inputs = [&](const char* key, const auto& values) {
        w.Key(key);
        w.StartArray();
        for (const auto& v : values) {
          w.String(v.c_str());
        }
        w.EndArray();
      };
      w.Key("input_usage");
      w.StartObject();
      w.Key("cones");
      w.StartArray();
      for (const auto& report : reports) {
        compared += report.inputs.compared;
        changed += report.inputs.changed;
        for (const auto& c : report.inputs.cones) {
          w.StartObject();
          field("ref_def", report.ref);
          field("impl_def", report.impl);
          field("ref", c.a_sink);
          field("impl", c.b_sink);
          inputs("ref_only", c.a_only);
          inputs("impl_only", c.b_only);
          if (usage_mode == Input_usage_mode::all) {
            w.Key("shared");
            w.StartArray();
            for (const auto& [a, b] : c.shared) {
              w.StartObject();
              field("ref", a);
              field("impl", b);
              w.EndObject();
            }
            w.EndArray();
          }
          w.EndObject();
        }
      }
      w.EndArray();
      w.Key("compared");
      w.Uint64(compared);
      w.Key("changed");
      w.Uint64(changed);
      w.EndObject();
    }
    w.EndObject();
    res.qor_json = buffer.GetString();
  };

  // State the match left unpaired on either side, beyond the storage of a
  // lowered memory and the clock gates synthesis inserts.
  o.list_state = o.state_pairing;
  bool open_registers = false, open_memories = false;
  auto note_open = [&](const livehd::semdiff::Match_result& r) {
    for (const auto* cells : {&r.a_cells, &r.b_cells}) {
      for (const auto& cell : *cells) {
        if (cell.open()) {
          (cell.is_mem ? open_memories : open_registers) = true;
        }
      }
    }
  };
  auto print_hint = [&] {
    if (const auto command = state_diff_command(opts, open_registers, open_memories); !command.empty()) {
      std::print("semdiff: unpaired state, compare it with: {}\n", command);
    }
  };

  if (hier) {
    // ---- hierarchical stats sweep: every def pair, entity-canonicalized ------
    namespace gu = livehd::graph_util;
    const auto pairing = pair_semdiff_definitions(opts, ref_var, impl_var, absorbed, variants);
    const auto& want_top = pairing.top;

    livehd::semdiff::State_stats agg;
    uint32_t def_pairs = 0, ref_only = 0;
    // NODE totals across the sweep (the state agg above covers state cells only).
    // A ref-only def's nodes are unmatched by construction and are counted below,
    // so `nodes ref X/Y` stays honest about one-sided defs.
    uint64_t agg_a_matched = 0, agg_a_total = 0, agg_b_matched = 0, agg_b_total = 0, agg_regions = 0;
    uint32_t explain_left = o.explain_noise;  // budget shared across defs
    auto count_state = [](hhds::Graph* g, uint32_t& total, uint32_t& mems) {
      for (auto node : g->body().nodes(hhds::Node_order::forward)) {
        auto op = gu::type_op_of(node);
        if (livehd::semdiff::is_persistent_state(node)) {
          ++total;
          mems += op == Ntype_op::Memory ? 1 : 0;
        }
      }
    };
    for (const auto& [name, ref_g, impl_g] : pairing.definitions) {
      if (impl_g == nullptr) {
        // One-sided def: its state is unpairable by construction — count it so
        // the aggregate totals stay honest.
        ++ref_only;
        uint32_t t = 0, m = 0;
        count_state(ref_g, t, m);
        for (auto node : ref_g->body().nodes(hhds::Node_order::forward)) {
          (void)node;
          ++agg_a_total;  // one-sided def: every node is unmatched by construction
        }
        agg.a_total += t;
        agg.a_mems += m;
        agg.a_unpaired += t;
        open_registers |= o.state_pairing && t > m;
        open_memories |= o.state_pairing && m != 0;
        if (!opts.quiet && t != 0) {
          std::print("semdiff[hier]: '{}' REF-ONLY, {} state cell(s) unpairable\n", name, t);
        }
        continue;
      }
      ++def_pairs;
      auto o2 = o;
      o2.explain_noise = explain_left;
      auto r = livehd::semdiff::structural_match(ref_g, impl_g, o2);
      explain_left -= std::min(explain_left, r.state.explained);
      note_inputs(ref_g->get_name(), impl_g->get_name(), r);
      note_open(r);
      agg += r.state;
      agg_a_matched += r.a_matched;
      agg_a_total += r.a_matched + r.a_unmatched;
      agg_b_matched += r.b_matched;
      agg_b_total += r.b_matched + r.b_unmatched;
      agg_regions += r.regions;
      const auto& st = r.state;
      if (!opts.quiet && (st.a_unpaired != 0 || st.b_unpaired != 0 || st.full_pairs != 0)) {
        print_state(std::format(" '{}'", name), st);
      }
    }
    if (def_pairs == 0) {
      // A sweep that paired NOTHING compared nothing — never a silent "pass"
      // (differently-named tops land here; the sweep pairs defs by name).
      throw Lhd_error{"config", std::format("pass semdiff: 0 def pairs ({} ref-only def(s)) — no impl def pairs any ref def by name", ref_only),
                      "tops named differently? pass --ref-top/--impl-top for the renamed top pair, or "
                      "--set pass.semdiff.hier=0 for a single top-pair compare"};
    }
    if (!opts.quiet) {
      std::print("semdiff[hier]: {} def pair(s), {} ref-only def(s){}\n", def_pairs, ref_only,
                 want_top.empty() ? std::string{} : std::format(", scope top '{}'", want_top));
      print_state("[total]", agg);
      if (stats) {
        print_stats(def_pairs, ref_only, agg_a_matched, agg_a_total, agg_b_matched, agg_b_total, agg_regions, agg);
      }
      print_hint();
    }
    if (stats) {
      record_stats(def_pairs, ref_only, agg_a_matched, agg_a_total, agg_b_matched, agg_b_total, agg);
    }
    res.recipe_steps.emplace_back(
        std::format("pass.semdiff hier defs:{} state:{}/{} name:{} full:{} unpaired:{}/{}{}", def_pairs, agg.a_total, agg.b_total, agg.name_pairs,
                    agg.full_pairs, agg.a_unpaired, agg.b_unpaired,
                    // Node totals ride the machine-readable line only under stats (they cost
                    // an extra aggregate the plain hier sweep does not promise).
                    stats ? std::format(" nodes:{}/{}/{}/{}", agg_a_matched, agg_a_total, agg_b_matched, agg_b_total) : std::string{}));
    if (save) {
      livehd::Hhds_graph_library::save(opts.ref_path);
      livehd::Hhds_graph_library::save(opts.impl_path);
      res.outputs.push_back(opts.ref_path);
      res.outputs.push_back(opts.impl_path);
    }
    return;
  }

  // Pick the top module on each side (same rule as lec): explicit
  // --{ref,impl}-top, else --top, else the sole module (pick_top_graph: exact
  // name or unambiguous entity fallback with a diag warning).
  auto ref_g = pick_top_graph(ref_var, opts.ref_top, opts.top, "ref", "pass semdiff", "pass.semdiff");
  auto impl_g = pick_top_graph(impl_var, opts.impl_top, opts.top, "impl", "pass semdiff", "pass.semdiff");
  auto r = livehd::semdiff::structural_match(ref_g.get(), impl_g.get(), o);
  note_inputs(ref_g->get_name(), impl_g->get_name(), r);
  if (stats) {
    record_stats(1, 0, r.a_matched, r.a_matched + r.a_unmatched, r.b_matched, r.b_matched + r.b_unmatched, r.state);
  }

  if (!opts.quiet) {
    std::print("semdiff: ref '{}' {}/{} matched, impl '{}' {}/{} matched, {} regions, similarity {:.3f}\n", ref_g->get_name(), r.a_matched,
               r.a_matched + r.a_unmatched, impl_g->get_name(), r.b_matched, r.b_matched + r.b_unmatched, r.regions, r.similarity);
    if (o.matching_names || o.state_pairing) {
      print_state("", r.state);
    }
    if (stats) {
      // Single-pair: this def only. hier defaults on, so reaching here means
      // the user asked for hier=false explicitly — report the one pair honestly
      // (0 ref-only: a single pair has no one-sided defs by construction).
      print_stats(1, 0, r.a_matched, r.a_matched + r.a_unmatched, r.b_matched, r.b_matched + r.b_unmatched, r.regions, r.state);
    }
    note_open(r);
    print_hint();
    std::print("  inspect: `lhd tool diff lg:{} lg:{} --match`  |  `lhd tool grep match=0 lg:{}`\n", opts.ref_path, opts.impl_path, opts.impl_path);
  }

  // v1 persistence: mark-in-place. Save both libraries back so the `match`
  // attribute survives for the greppable / visualizable workflow
  // (--set pass.semdiff.save=0 skips it — the stats-iteration loop).
  if (save) {
    livehd::Hhds_graph_library::save(opts.ref_path);
    livehd::Hhds_graph_library::save(opts.impl_path);
    res.outputs.push_back(opts.ref_path);
    res.outputs.push_back(opts.impl_path);
  }
}

// ---- pass (graph-pass plumbing: color / partition) --------------------------

// Load every graph of an lg: library into `var` (mirrors synth's lg branch).
std::vector<livehd::partition::Region_entry> apply_region_nesting(const std::string& lib_path) {
  auto& lib = livehd::Hhds_graph_library::instance(lib_path);
  std::vector<std::shared_ptr<hhds::Graph>> wrappers;
  for (const hhds::Gid id : lib.all_gids()) {
    if (auto g = lib.get_graph(id); g && g->get_input_node().attr(livehd::attrs::region_nesting).has()) {
      wrappers.push_back(std::move(g));
    }
  }
  std::vector<livehd::partition::Region_entry> entries;
  for (const auto& g : wrappers) {
    auto own = livehd::partition::region_entries(*g);
    entries.insert(entries.end(), std::make_move_iterator(own.begin()), std::make_move_iterator(own.end()));
    (void)livehd::partition::nest_regions(lib, *g);
  }
  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.module < b.module; });
  return entries;
}

void write_color_index(const std::vector<livehd::partition::Region_entry>& regions, const std::string& path) {
  // Previous run: file -> content hash, and region -> its files.
  absl::flat_hash_map<std::string, uint64_t> old_hash;
  absl::flat_hash_map<std::string, std::vector<std::string>> old_files;
  if (const auto text = livehd::file_utils::read_file(path)) {
    rapidjson::Document doc;
    doc.Parse(text->c_str());
    if (doc.IsObject() && doc.HasMember("files") && doc["files"].IsObject() && doc.HasMember("regions") && doc["regions"].IsArray()) {
      for (const auto& f : doc["files"].GetObject()) {
        old_hash[f.name.GetString()] = std::strtoull(f.value.GetString(), nullptr, 16);
      }
      for (const auto& r : doc["regions"].GetArray()) {
        auto& files = old_files[r["module"].GetString()];
        for (const auto& f : r["files"].GetArray()) {
          files.emplace_back(f.GetString());
        }
      }
    }
  }
  absl::flat_hash_map<std::string, uint64_t> hash;
  for (const auto& r : regions) {
    for (const auto& f : r.files) {
      if (!hash.contains(f)) {
        // The source locator may keep an absolute path without its leading '/'.
        auto contents = livehd::file_utils::read_file(f);
        if (!contents && !f.starts_with('/')) {
          contents = livehd::file_utils::read_file("/" + f);
        }
        hash[f] = contents ? livehd::hash_util::fnv1a64(*contents) : 0;
      }
    }
  }
  size_t clean = 0, known = 0;
  for (const auto& r : regions) {
    const auto it = old_files.find(r.module);
    if (it == old_files.end()) {
      continue;
    }
    ++known;
    clean += it->second == r.files && std::all_of(r.files.begin(), r.files.end(), [&](const auto& f) {
               const auto o = old_hash.find(f);
               return hash[f] != 0 && o != old_hash.end() && o->second == hash[f];
             });
  }
  std::string out = "{\"schema_version\":1,\"files\":{";
  std::vector<std::string> names;
  for (const auto& [f, h] : hash) {
    names.push_back(f);
  }
  std::sort(names.begin(), names.end());
  for (size_t i = 0; i < names.size(); ++i) {
    out += std::format("{}{}:\"{:016x}\"", i ? "," : "", livehd::synth_attr::quote(names[i]), hash[names[i]]);
  }
  out += "},\"regions\":[";
  for (size_t i = 0; i < regions.size(); ++i) {
    const auto& r = regions[i];
    out += std::format("{}{{\"module\":{},\"color\":{},\"parent\":{},\"path\":[", i ? "," : "", livehd::synth_attr::quote(r.module), r.color,
                       livehd::synth_attr::quote(r.parent));
    for (size_t j = 0; j < r.path.size(); ++j) {
      out += (j ? "," : "") + r.path[j];  // each path element is already JSON
    }
    out += "],\"files\":[";
    for (size_t j = 0; j < r.files.size(); ++j) {
      out += (j ? "," : "") + livehd::synth_attr::quote(r.files[j]);
    }
    out += "]}";
  }
  out += "]}\n";
  if (!(std::ofstream(path) << out)) {
    throw Lhd_error{"config", "cannot write " + path, "check workdir permissions"};
  }
  if (known != 0) {
    livehd::diag::outcome("synth", "color-index", "progress")
        .msg("color index: {} of {} colors depend only on unchanged sources", clean, regions.size())
        .emit();
  }
}

void load_lg_into_var(const std::string& lib_path, Eprp_var& var) {
  auto& lib = livehd::Hhds_graph_library::instance(lib_path);
  for (const hhds::Gid id : lib.all_gids()) {  // gids are sparse name-hashes
    auto g = lib.get_graph(id);
    if (g) {
      var.add(g);
    }
  }
  expand_fflop_cells(var);  // only semdiff models the Fflop cell itself
}

// Stamp labels["top"] with --top resolved once against the loaded library, so
// every pass consumer gets the full internal name (they match g->get_name()
// exactly); an unresolvable name passes through unchanged (each pass keeps its
// own not-found policy).
void set_top_label(const Options& opts, const Eprp_var& var, Eprp_var::Eprp_dict& labels, std::string_view diag_pass) {
  if (opts.top.empty()) {
    return;
  }
  std::vector<std::string> names;
  names.reserve(var.graphs.size());
  for (const auto& g : var.graphs) {
    if (g) {
      names.emplace_back(g->get_name());
    }
  }
  const std::string resolved = resolve_top_name(names, opts.top, diag_pass);
  labels["top"] = resolved.empty() ? opts.top : resolved;
}

// Slurp a pass's "qor" sidecar label into the envelope's "qor" member so an
// agent loop reads its score straight from --result-json.
void embed_qor_sidecar(const Eprp_var::Eprp_dict& labels, Result& res) {
  auto qit = labels.find("qor");
  if (qit == labels.end() || qit->second.empty() || !fs::exists(qit->second)) {
    return;
  }
  std::ifstream ifs(qit->second, std::ios::binary);
  std::string j((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  while (!j.empty() && (j.back() == '\n' || j.back() == '\r' || j.back() == ' ')) {
    j.pop_back();  // RawValue must embed exactly one JSON value
  }
  if (!j.empty()) {
    res.qor_json = std::move(j);
    res.outputs.push_back(qit->second);
  }
}

void harvest_abc_incremental(Result& res) {
  if (res.qor_json.empty()) {
    return;
  }
  rapidjson::Document d;
  d.Parse(res.qor_json.data(), res.qor_json.size());
  if (d.HasParseError() || !d.IsObject()) {
    return;
  }
  const rapidjson::Value* abc = &d;
  if (auto k = d.FindMember("kind"); k != d.MemberEnd() && k->value.IsString() && std::string_view{k->value.GetString()} == "synth") {
    auto a = d.FindMember("abc");
    if (a == d.MemberEnd() || !a->value.IsObject()) {
      return;
    }
    abc = &a->value;
  }
  auto num = [](const rapidjson::Value& v, const char* key, double& out) {
    auto it = v.FindMember(key);
    if (it == v.MemberEnd() || !it->value.IsNumber()) {
      return false;
    }
    out = it->value.GetDouble();
    return true;
  };
  if (auto r = abc->FindMember("regions"); r != abc->MemberEnd() && r->value.IsArray()) {
    res.abc_incr.present = true;
    res.abc_incr.regions = r->value.Size();
    for (const auto& region : r->value.GetArray()) {
      if (auto c = region.FindMember("cache");
          region.IsObject() && c != region.MemberEnd() && c->value.IsString() && std::string_view{c->value.GetString()} == "store-failed") {
        ++res.abc_incr.store_failed;
      }
    }
  }
  if (auto inc = abc->FindMember("incremental"); inc != abc->MemberEnd() && inc->value.IsObject()) {
    res.abc_incr.present = true;
    res.abc_incr.enabled = true;
    if (auto enabled = inc->value.FindMember("enabled"); enabled != inc->value.MemberEnd() && enabled->value.IsBool()) {
      res.abc_incr.enabled = enabled->value.GetBool();
    }
    double v = 0;
    if (num(inc->value, "hits", v)) {
      res.abc_incr.hits = static_cast<uint64_t>(v);
    }
    if (num(inc->value, "misses", v)) {
      res.abc_incr.misses = static_cast<uint64_t>(v);
    }
    if (num(inc->value, "store_failed", v)) {
      res.abc_incr.store_failed = static_cast<uint64_t>(v);
    }
    num(inc->value, "hit_ms", res.abc_incr.hit_ms);
    num(inc->value, "miss_ms", res.abc_incr.miss_ms);
  }
}

// --emit-dir report:DIR for `lhd pass abc|bsyn|opentimer`: the report files (and directory sidecars) the pass wrote,
// copied under DIR -- the way to keep a report without --workdir (the report path itself is not an option).
void export_pass_reports(const Options& opts, const std::vector<std::string>& files, Result& res) {
  const auto* slot = find_slot(opts.emit_dirs, "report");
  if (slot == nullptr) {
    return;
  }
  ensure_dir(slot->path);
  for (const auto& src : files) {
    if (src.empty() || !fs::exists(src)) {
      continue;
    }
    const auto dst = fs::path(slot->path) / fs::path(src).filename();
    std::error_code ec;
    if (fs::is_directory(src)) {
      fs::remove_all(dst, ec);
      fs::copy(src, dst, fs::copy_options::recursive, ec);
    } else {
      fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    }
    if (ec) {
      throw Lhd_error{"config", std::format("could not write {}: {}", dst.string(), ec.message()), "check --emit-dir report: permissions"};
    }
    res.outputs.push_back(dst.string());
  }
}

void harvest_sta_incremental(Result& res, std::string_view sta_json) {
  if (sta_json.empty()) {
    return;
  }
  rapidjson::Document d;
  d.Parse(sta_json.data(), sta_json.size());
  if (d.HasParseError() || !d.IsObject()) {
    return;
  }
  const rapidjson::Value* sta = &d;
  // A fused `lhd synth` envelope wraps it; `lhd pass opentimer` emits it bare.
  if (auto k = d.FindMember("kind"); k != d.MemberEnd() && k->value.IsString() && std::string_view{k->value.GetString()} == "synth") {
    auto a = d.FindMember("sta");
    if (a == d.MemberEnd() || !a->value.IsObject()) {
      return;
    }
    sta = &a->value;
  }
  auto inc = sta->FindMember("incremental");
  if (inc == sta->MemberEnd() || !inc->value.IsObject()) {
    return;
  }
  res.sta_incr.present = true;
  if (auto it = inc->value.FindMember("enabled"); it != inc->value.MemberEnd() && it->value.IsBool()) {
    res.sta_incr.enabled = it->value.GetBool();  // false = an honest re-time, not a missing report
  }
  auto num = [](const rapidjson::Value& v, const char* key, double& out) {
    auto it = v.FindMember(key);
    if (it == v.MemberEnd() || !it->value.IsNumber()) {
      return false;
    }
    out = it->value.GetDouble();
    return true;
  };
  double v = 0;
  if (num(inc->value, "hits", v)) {
    res.sta_incr.hits = static_cast<uint64_t>(v);
  }
  if (num(inc->value, "misses", v)) {
    res.sta_incr.misses = static_cast<uint64_t>(v);
  }
  num(inc->value, "lookup_ms", res.sta_incr.lookup_ms);
  if (auto it = inc->value.FindMember("digestable"); it != inc->value.MemberEnd() && it->value.IsBool()) {
    res.sta_incr.digestable = it->value.GetBool();
  }
}

void pass_command(Options& opts, Result& res) {
  setup_diag(opts, "pass");
  if (opts.files.empty()) {
    throw Lhd_error{"usage", std::format("pass requires a subcommand: {}", kPassSubcommands),
                    "e.g. `lhd pass color acyclic --top m lg:dir` or `lhd pass abc --top m lg:dir --emit-dir lg:net`"};
  }
  const std::string sub = opts.files[0];
  if (sub == "usyn") {
    throw Lhd_error{"usage", "`lhd pass usyn` was removed", "use `lhd pass bsyn` or `lhd pass abc`"};
  }

  // Graph-producing passes need a library even when Verilog is the only
  // requested artifact. Their EPRP input var remains the original design;
  // emit from the output library, never from that input snapshot.
  const bool wants_verilog = find_slot(opts.emits, "verilog") != nullptr || find_slot(opts.emit_dirs, "verilog") != nullptr;
  std::optional<Typed_path> graph_out;
  if (const auto* out = find_slot(opts.emit_dirs, "lg")) {
    graph_out = *out;
  } else if (wants_verilog) {
    graph_out = Typed_path{"lg", workdir(opts) + "/pass_net"};
  }
  const auto finish_graph_output = [&] {
    if (!graph_out) {
      return;
    }
    if (find_slot(opts.emit_dirs, "lg") == nullptr && std::find(res.inputs.begin(), res.inputs.end(), graph_out->path) == res.inputs.end()) {
      std::erase(res.outputs, graph_out->path);  // internal scratch is not a declared output
    }
    if (wants_verilog) {
      Eprp_var output;
      load_lg_into_var(graph_out->path, output);
      emit_verilog_outputs(opts, res, output);
    }
  };

  // `pass semdiff --ref lg:A --impl lg:B`: the structural diff/match pass takes
  // two lg: libraries via --ref/--impl (not a positional lg: input) and marks
  // the `match` attribute on both in place — so handle it before the single
  // lg:-input requirement below. semdiff_command holds the side-loading logic
  // (it mirrors lec_command), just like `pass liberty` is handled specially.
  if (sub == "semdiff") {
    // (--emit-dir lg:/verilog:/... is already rejected up front for `pass semdiff`
    // by reject_emit_kind in lhd_kernel_compile.cpp -- it marks match in place.)
    semdiff_command(opts, res);
    return;
  }

  // `pass liberty gensim <file.lib> --emit-dir lg:DIR` takes a Liberty FILE, not
  // an lg: input — handle it before the lg: requirement below.
  if (sub == "liberty") {
    std::string subsub = opts.files.size() > 1 ? opts.files[1] : std::string{};
    if (subsub != "gensim") {
      throw Lhd_error{"usage", "pass liberty supports: gensim [file.lib] --emit-dir lg:DIR", ""};
    }
    // A positional library takes precedence over synth.liberty.
    const std::string lib_file = opts.files.size() > 2 ? opts.files[2] : resolve_liberty(opts);
    check_inputs_exist({lib_file});
    const auto* lg_out = graph_out ? &*graph_out : nullptr;
    if (lg_out == nullptr) {
      throw Lhd_error{"usage", "pass liberty gensim needs --emit-dir lg:DIR for the model library", ""};
    }
    std::error_code ec;
    fs::remove_all(lg_out->path, ec);
    ensure_dir(lg_out->path);
    res.inputs.push_back(lib_file);
    Eprp_var var;
    Eprp_var::Eprp_dict labels{
        {"files",     lib_file},
        {  "out", lg_out->path}
    };
    merge_sets(opts, "pass.liberty", labels);
    run_step("pass.liberty", var, labels, opts, res);
    {
      // Serializing the library IS the emit here, and on a big netlist it is
      // seconds — timed under the same "lg.save" name the compile path uses so
      // a `pass`-command run has no unexplained gap against its wall clock.
      Phase_timer phase(res, "lg.save");
      livehd::Hhds_graph_library::save(lg_out->path);
    }
    res.outputs.push_back(lg_out->path);
    finish_graph_output();
    return;
  }

  auto ir = gather_ir_inputs(opts, "pass");
  if (ir.lg_dirs.empty()) {
    throw Lhd_error{"usage", "pass requires an lg:DIR input", "e.g. `lhd pass color acyclic --top m lg:dir`"};
  }
  if (ir.lg_dirs.size() > 1) {
    throw Lhd_error{"unsupported", "multiple lg: inputs are not supported (gids are library-scoped)", ""};
  }
  const auto& lg_in = ir.lg_dirs.front();
  if (!fs::is_directory(lg_in)) {
    throw Lhd_error{"missing_file", std::format("lg: input not found: {}", lg_in), "an lg: input is a GraphLibrary directory"};
  }
  check_ir_body_magic(lg_in, "graph_", kHhdsGraphBodyMagic, "lg:");
  res.inputs.push_back(lg_in);

  if (sub == "satopt") {
    // Rewrites the loaded input library in place (never saved back to lg_in)
    // and copies every module into --emit-dir lg: (or the verilog scratch).
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    const auto* lg_out = graph_out ? &*graph_out : nullptr;
    Eprp_var::Eprp_dict labels;
    set_top_label(opts, var, labels, "pass.satopt");
    if (lg_out != nullptr) {
      if (fs::weakly_canonical(lg_out->path) == fs::weakly_canonical(lg_in)) {
        throw Lhd_error{"usage", "satopt --emit-dir lg: must differ from the input lg:", ""};
      }
      std::error_code ec;
      fs::remove_all(lg_out->path, ec);
      ensure_dir(lg_out->path);
      labels["out"] = lg_out->path;
    }
    run_satopt_step(var, std::move(labels), opts, res);
    if (lg_out != nullptr) {
      {
        Phase_timer phase(res, "lg.save");
        livehd::Hhds_graph_library::save(lg_out->path);
      }
      res.outputs.push_back(lg_out->path);
    }
    finish_graph_output();
    return;
  }
  if (sub == "color") {
    std::string alg = opts.files.size() > 1 ? opts.files[1] : std::string{"acyclic"};
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    Eprp_var::Eprp_dict labels;
    labels["alg"] = alg;
    labels["seed"] = opts.seed;  // the shared `lhd.seed` (mincut RNG); no per-pass seed option
    set_top_label(opts, var, labels, "pass.color");
    merge_sets(opts, "pass.color", labels);
    if (alg == "synth" && !synth_set(opts, "liberty", "").empty()) {
      labels["liberty"] = resolve_liberty(opts);  // which cells are memories
    }
    if (opts.stats) {
      labels["stats"] = "true";  // shared --stats / lhd.stats selection
    }
    run_step("pass.color", var, labels, opts, res);
    {
      Phase_timer phase(res, "lg.save");
      livehd::Hhds_graph_library::save(lg_in);  // in-place coloring
    }
    res.outputs.push_back(lg_in);

    // `--emit-dir lg:OUT` fuses pass.partition: emit the per-(def,color) module
    // library straight from this run, so a coloring that produces regions (synth,
    // acyclic, ...) does not need a separate `pass partition` afterward. It runs
    // on the just-colored graphs in memory. `flat` colors everything one id, so
    // partition flattens the hierarchy into a single module -- the same result as
    // running the two passes by hand (never a silent no-op).
    if (const auto* lg_out = graph_out ? &*graph_out : nullptr; lg_out != nullptr) {
      if (fs::weakly_canonical(lg_out->path) == fs::weakly_canonical(lg_in)) {
        throw Lhd_error{"usage", "color --emit-dir lg: must differ from the input lg:", ""};
      }
      std::error_code ec;
      fs::remove_all(lg_out->path, ec);
      ensure_dir(lg_out->path);
      Eprp_var::Eprp_dict plabels;
      set_top_label(opts, var, plabels, "pass.partition");
      plabels["out"] = lg_out->path;
      plabels["flatten"] = flatten_label(opts);
      merge_sets(opts, "pass.partition", plabels);
      run_step("pass.partition", var, plabels, opts, res);
      apply_region_nesting(lg_out->path);
      {
        Phase_timer phase(res, "lg.save");
        livehd::Hhds_graph_library::save(lg_out->path);
      }
      res.outputs.push_back(lg_out->path);
    }
  } else if (sub == "partition") {
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    const auto* lg_out = graph_out ? &*graph_out : nullptr;
    Eprp_var::Eprp_dict labels;
    set_top_label(opts, var, labels, "pass.partition");
    if (lg_out != nullptr) {
      if (fs::weakly_canonical(lg_out->path) == fs::weakly_canonical(lg_in)) {
        throw Lhd_error{"usage", "partition --emit-dir lg: must differ from the input lg:", ""};
      }
      std::error_code ec;
      fs::remove_all(lg_out->path, ec);
      ensure_dir(lg_out->path);
      labels["out"] = lg_out->path;
    }
    labels["flatten"] = flatten_label(opts);
    merge_sets(opts, "pass.partition", labels);
    run_step("pass.partition", var, labels, opts, res);
    if (lg_out != nullptr) {
      apply_region_nesting(lg_out->path);
      {
        Phase_timer phase(res, "lg.save");
        livehd::Hhds_graph_library::save(lg_out->path);
      }
      res.outputs.push_back(lg_out->path);
    }
  } else if (const auto* mapper = find_mapper(sub)) {
    const auto method = std::string{mapper->method};
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    const auto* lg_out = graph_out ? &*graph_out : nullptr;
    Eprp_var::Eprp_dict labels;
    set_top_label(opts, var, labels, method);
    if (lg_out != nullptr) {
      if (fs::weakly_canonical(lg_out->path) == fs::weakly_canonical(lg_in)) {
        throw Lhd_error{"usage", std::format("{} --emit-dir lg: must differ from the input lg:", sub), ""};
      }
      std::error_code ec;
      fs::remove_all(lg_out->path, ec);
      ensure_dir(lg_out->path);
      labels["out"] = lg_out->path;
    }
    // Keep BSYN's mapping report in the result even without a user workdir.
    // Only requested outputs should survive the scratch directory.
    const bool user_workdir = !opts.workdir.empty() && !opts.workdir_scratch;
    const bool report_dir = find_slot(opts.emit_dirs, "report") != nullptr;
    const std::string ephemeral_qor
        = (method == "pass.bsyn" || opts.stats || report_dir) && !user_workdir ? (fs::path(workdir(opts)) / "qor.json").string() : std::string{};
    if (user_workdir || !ephemeral_qor.empty()) {
      labels["qor"] = ephemeral_qor.empty() ? (fs::path(opts.workdir) / "qor.json").string() : ephemeral_qor;
    }
    merge_mapper_sets(opts, method, labels);
    labels["library"] = resolve_liberty(opts);
    if (!labels["library"].empty()) {  // the files the user named, not the library merged from them
      for (const auto& f : liberty_option_files(opts)) {
        res.inputs.push_back(f);
      }
    }
    if (opts.stats) {
      labels["stats"] = "true";
    }
    // Incremental region cache: lives under the USER's workdir,
    // exactly like lec's formal_cache.json -- a scratch workdir would make
    // every run cold, so no --workdir means no cache. The location is kernel
    // policy, not a user knob (set AFTER merge_sets on purpose); the user
    // switch is the one shared `lhd.incremental` (no per-pass cache flag).
    if (user_workdir && opts.incremental) {
      labels["cache_dir"] = (fs::path(opts.workdir) / mapper->cache_dir).string();
    }
    run_step(method, var, labels, opts, res);
    if (lg_out != nullptr) {
      apply_region_nesting(lg_out->path);  // after the mapper's region cache persisted the un-nested bodies
      {
        Phase_timer phase(res, "lg.save");
        livehd::Hhds_graph_library::save(lg_out->path);
      }
      res.outputs.push_back(lg_out->path);
    }
    embed_qor_sidecar(labels, res);
    harvest_abc_incremental(res);
    if (labels.contains("qor")) {
      export_pass_reports(opts, {labels["qor"]}, res);
    }
    if (!ephemeral_qor.empty() && labels["qor"] == ephemeral_qor) {
      std::erase(res.outputs, ephemeral_qor);
    }
  } else if (sub == "opentimer") {
    // `lhd pass opentimer --top <module> lg:net cells.lib [file.sdc file.spef]`
    //: STA on ONE tech-mapped module. Timing files are the bare
    // positional args after the subcommand (like `pass liberty gensim`);
    // `files` is a kernel-managed label, so the kernel builds it here.
    std::vector<std::string> tfiles(opts.files.begin() + 1, opts.files.end());
    // Use the SAME predicate pass.opentimer classifies the positionals with
    // (pass_opentimer.cpp), so a name this kernel accepted as "a Liberty was
    // given" can never be one the pass then ignores -- which would leave it
    // timing with no library at all.
    const bool has_lib = std::any_of(tfiles.begin(), tfiles.end(), [](const std::string& f) { return str_tools::ends_with(f, ".lib"); });
    size_t from_option = 0;  // the leading libraries resolved from synth.liberty
    if (!has_lib) {
      // A synth.liberty list of several corners times setup with the slowest and hold with the fastest.
      if (const auto hold = resolve_liberty_hold(opts); !hold.empty()) {
        tfiles.insert(tfiles.begin(), hold);
        ++from_option;
      }
      tfiles.insert(tfiles.begin(), resolve_liberty(opts));
      ++from_option;
      for (const auto& f : liberty_option_files(opts)) {  // declared: the files named, not the library merged from them
        res.inputs.push_back(f);
      }
    }
    check_inputs_exist(tfiles);
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    std::string joined;
    for (size_t i = 0; i < tfiles.size(); ++i) {
      const auto& f = tfiles[i];
      if (!joined.empty()) {
        joined += ",";
      }
      joined += f;
      if (i < from_option) {
        continue;
      }
      res.inputs.push_back(f);
    }
    Eprp_var::Eprp_dict labels{
        {"files", joined}
    };
    set_top_label(opts, var, labels, "pass.opentimer");
    // Timing sidecar: always defaulted — workdir() mints the same ephemeral
    // scratch dir run_step's logs land in when --workdir is absent — so the
    // pretty/jsonl report always has timing data to render. merge_sets runs
    // (The path is not an option: --emit-dir report:DIR keeps a copy.)
    const std::string ephemeral_qor = opts.workdir.empty() ? (fs::path(workdir(opts)) / "timing.json").string() : std::string{};
    labels["qor"] = ephemeral_qor.empty() ? (fs::path(opts.workdir) / "timing.json").string() : ephemeral_qor;
    {
      std::string first_lib;
      for (const auto& f : tfiles) {
        if (first_lib.empty() && f.ends_with(".lib")) {
          first_lib = f;
        }
      }
      labels["io_load"] = resolve_io_load(opts, first_lib);
    }
    if (!has_lib) {  // THE Liberty comes with its macro libraries, as in `lhd synth`
      if (const auto macros = resolve_macro_liberty(opts); !macros.empty()) {
        labels["extra_libs"] = macros;
      }
    }
    merge_sets(opts, "pass.opentimer", labels);
    if (opts.stats) {
      labels["stats"] = "true";
    }
    // Incremental STA reuse, same gate as `lhd synth`'s: a user --workdir plus
    // lhd.incremental. An ephemeral scratch workdir gets no cache (it is gone
    // after the run, so a cache there could only cost time).
    if (!opts.workdir.empty() && opts.incremental) {
      labels["cache_dir"] = (fs::path(opts.workdir) / "sta_cache").string();
    }
    run_step("pass.opentimer", var, labels, opts, res);
    const bool critical = labels["critical"] == "true" || labels["critical"] == "1";
    if (graph_out && fs::weakly_canonical(graph_out->path) != fs::weakly_canonical(lg_in)) {
      // The output is wiped first: it must not contain the input library.
      const auto out_dir = fs::weakly_canonical(graph_out->path).string() + "/";
      if (fs::weakly_canonical(lg_in).string().starts_with(out_dir)) {
        throw Lhd_error{"usage", std::format("--emit-dir lg:{} contains the input lg:{}", graph_out->path, lg_in), "pick a separate directory"};
      }
      std::error_code ec;
      fs::remove_all(graph_out->path, ec);
      ensure_dir(graph_out->path);
      auto& output = livehd::Hhds_graph_library::instance(graph_out->path);
      auto& input = livehd::Hhds_graph_library::instance(lg_in);
      for (const auto& graph : var.graphs) {
        if (graph && !livehd::copy_with_callees(output, input, graph->get_name())) {
          throw Lhd_error{"config", "could not export the STA annotated graph", ""};
        }
      }
      livehd::Hhds_graph_library::save(graph_out->path);
      res.outputs.push_back(graph_out->path);
    } else if (critical || graph_out) {
      livehd::Hhds_graph_library::save(lg_in);
      res.outputs.push_back(lg_in);
    }

    embed_qor_sidecar(labels, res);
    harvest_sta_incremental(res, res.qor_json);
    export_pass_reports(opts, {labels["qor"]}, res);
    if (!ephemeral_qor.empty() && labels["qor"] == ephemeral_qor) {
      // The scratch-dir sidecar only exists to feed the report renderer: keep
      // the embedded qor JSON but do not advertise the ephemeral path as an
      // output (`outputs` lists only user-visible artifacts).
      std::erase(res.outputs, ephemeral_qor);
    }
  } else if (sub == "formal") {
    if (const auto* lg_out = graph_out ? &*graph_out : nullptr; lg_out != nullptr) {
      throw Lhd_error{"usage", std::format("pass formal does not emit an lg: library; --emit-dir lg:{} is unused", lg_out->path),
                      "formal produces a verdict (and marks proven/runtime_check in place), not a graph library"};
    }
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    Eprp_var::Eprp_dict labels;
    set_top_label(opts, var, labels, "pass.formal");
    merge_sets(opts, "pass.formal", labels);
    run_step("pass.formal", var, labels, opts, res);  // marks proven/runtime_check in place; errors on a real violation
  } else if (sub == "single_edge") {
    // Deliberately NOT part of any recipe and NOT reachable
    // from `lhd compile`: edge normalization is for verification and simulation
    // only (slot enables and a phase divider cost QoR, and the netlist handed to
    // ABC must still hold a real always_latch). This subcommand exists so the
    // source-vs-normalized differential harness has an artifact to consume.
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    const auto* lg_out = graph_out ? &*graph_out : nullptr;
    Eprp_var::Eprp_dict labels;
    set_top_label(opts, var, labels, "pass.single_edge");
    if (lg_out != nullptr) {
      if (fs::weakly_canonical(lg_out->path) == fs::weakly_canonical(lg_in)) {
        throw Lhd_error{"usage", "single_edge --emit-dir lg: must differ from the input lg:", ""};
      }
      std::error_code ec;
      fs::remove_all(lg_out->path, ec);
      ensure_dir(lg_out->path);
      labels["out"] = lg_out->path;
    }
    merge_sets(opts, "pass.single_edge", labels);
    run_step("pass.single_edge", var, labels, opts, res);
    if (lg_out != nullptr) {
      {
        Phase_timer phase(res, "lg.save");
        livehd::Hhds_graph_library::save(lg_out->path);
      }
      res.outputs.push_back(lg_out->path);
    }
  } else if (sub == "fflop") {
    // Fluid flops (graph/fflop.hpp): every instance of a fluid-flop module --
    // the Verilog `fflop` of tech/rtl/fluid and its specializations, its Pyrope
    // translation, the generated `___fstage_*` lambda of a Pyrope fluid stage
    // -- becomes ONE Fflop cell, written to a new lg: library. The input is
    // loaded raw (not through load_lg_into_var, which expands Fflop cells).
    if (!graph_out) {
      throw Lhd_error{"usage", "pass fflop needs --emit-dir lg:OUT/ (or a verilog: output)", ""};
    }
    if (fs::weakly_canonical(graph_out->path) == fs::weakly_canonical(lg_in)) {
      throw Lhd_error{"usage", "fflop --emit-dir lg: must differ from the input lg:", ""};
    }
    auto& srclib = livehd::Hhds_graph_library::instance(lg_in);
    std::vector<std::shared_ptr<hhds::Graph>> graphs;
    for (const hhds::Gid id : srclib.all_gids()) {
      if (auto g = srclib.get_graph(id)) {
        graphs.push_back(g);
      }
    }
    if (graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    int collapsed = 0;
    {
      Phase_timer phase(res, "pass.fflop");
      for (const auto& g : graphs) {
        collapsed += livehd::lec::collapse_verified_fluid_flops(*g);
      }
    }
    std::error_code ec;
    fs::remove_all(graph_out->path, ec);
    ensure_dir(graph_out->path);
    auto& outlib = livehd::Hhds_graph_library::instance(graph_out->path);
    // Copy the design closure: from --top when given, else every graph that
    // is still instantiated or is a root. Fluid-flop defs no longer
    // instantiated anywhere are left behind.
    std::vector<std::string> roots;
    if (!opts.top.empty()) {
      std::vector<std::string> names;
      for (const auto& g : graphs) {
        names.emplace_back(g->get_name());
      }
      roots.push_back(resolve_top_name(names, opts.top, "pass.fflop"));
    } else {
      absl::flat_hash_set<std::string> used;
      for (const auto& g : graphs) {
        for (auto n : g->body().nodes()) {
          if (livehd::graph_util::type_op_of(n) == Ntype_op::Sub) {
            if (auto io = n.get_subnode_io()) {
              used.emplace(io->get_name());
            }
          }
        }
      }
      for (const auto& g : graphs) {
        if (!used.contains(g->get_name())) {
          roots.emplace_back(g->get_name());
        }
      }
    }
    for (const auto& r : roots) {
      if (!r.empty() && !livehd::copy_with_callees(outlib, srclib, r)) {
        throw Lhd_error{"internal", std::format("pass fflop: could not copy module '{}' into {}", r, graph_out->path), ""};
      }
    }
    {
      Phase_timer phase(res, "lg.save");
      livehd::Hhds_graph_library::save(graph_out->path);
    }
    res.outputs.push_back(graph_out->path);
    res.recipe_steps.emplace_back(std::format("pass.fflop collapsed:{}", collapsed));
    if (!opts.quiet) {
      std::print("fflop: collapsed {} fluid flop instance(s) into Fflop cells\n", collapsed);
    }
  } else if (sub == "lg2lnast") {
    // Prototype graph -> LNAST lowering (pass/lg2lnast/README.md). The output is
    // ordinary front-end LNAST: `lhd compile ln:DIR` rebuilds a graph from it.
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    Eprp_var::Eprp_dict labels;
    merge_sets(opts, "pass.lg2lnast", labels);
    run_step("pass.lg2lnast", var, labels, opts, res);
    if (var.lnasts.empty()) {
      throw Lhd_error{"unsupported", "pass lg2lnast lowered no graph (see the warnings above)", "milestone 1 covers combinational cells and default flops"};
    }
    if (const auto* ln_out = find_slot(opts.emit_dirs, "ln")) {
      save_ln_dir(opts, res, var.lnasts, ln_out->path);
      res.outputs.push_back(ln_out->path);
    }
    emit_lnast_dump_outputs(var.lnasts, opts, res);
  } else if (sub == "lnast-llvm") {
    // M3 prototype (pass/lg2lnast/README.md): lg -> typed LNAST -> native LLVM state kernel,
    // written to the `sim:` emit dir as kernel*.llvm.o + kernel.dut.json, the same descriptor `lhd sim`
    // writes (sim/formats/dut.md); run it with lnast_llvm_run.
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    Eprp_var::Eprp_dict labels;
    merge_sets(opts, "pass.lg2lnast", labels);
    run_step("pass.lg2lnast", var, labels, opts, res);
    if (var.lnasts.empty()) {
      throw Lhd_error{"unsupported", "pass lnast-llvm: lg2lnast lowered no graph (see the warnings above)", ""};
    }
    const auto* sim_out = find_slot(opts.emit_dirs, "sim");
    if (sim_out == nullptr) {
      throw Lhd_error{"usage", "pass lnast-llvm needs --emit-dir sim:DIR", "the directory receives the kernel objects and kernel.dut.json"};
    }
    std::shared_ptr<Lnast> pick;
    for (const auto& ln : var.lnasts) {
      if (opts.top.empty() || ln->get_top_module_name() == opts.top) {
        pick = ln;
        break;
      }
    }
    if (!pick) {
      throw Lhd_error{"config", "pass lnast-llvm: --top matches no lowered graph", ""};
    }
    const auto gen = livehd::lnast_llvm::generate(*pick, var.lnasts, sim_out->path);
    if (!gen.ok) {
      throw Lhd_error{"unsupported", std::format("pass lnast-llvm: {}", gen.why), "the typed LNAST uses a construct the prototype generator does not cover"};
    }
    if (!livehd::sim::write_dut(sim_out->path, livehd::lnast_llvm::describe_kernels(gen, "kernel", pick->get_top_module_name()))) {
      throw Lhd_error{"io", std::format("pass lnast-llvm: could not write {}/kernel.dut.json", sim_out->path), ""};
    }
    std::print(stderr, "lnast-llvm: {} words, {} instructions, {} kernels -> {}/kernel.dut.json\n", gen.words, gen.instructions, gen.objects.size(),
               sim_out->path);
    res.outputs.push_back(sim_out->path);
  } else if (sub == "analyze") {
    // READ-ONLY diagnosis. Deliberately emits no lg: — it exists to survey a
    // design the transforming passes REFUSE, and it never fails fast, so a
    // single invocation reports every finding in every definition.
    Eprp_var var;
    load_lg_into_var(lg_in, var);
    if (var.graphs.empty()) {
      throw Lhd_error{"config", std::format("lg: input {} holds no graphs", lg_in), ""};
    }
    if (const auto* lg_out = graph_out ? &*graph_out : nullptr; lg_out != nullptr) {
      throw Lhd_error{"usage", std::format("pass analyze does not emit an lg: library; --emit-dir lg:{} is unused", lg_out->path),
                      "analyze reports findings as JSONL on stdout; it transforms nothing"};
    }
    Eprp_var::Eprp_dict labels;
    set_top_label(opts, var, labels, "pass.analyze");
    merge_sets(opts, "pass.analyze", labels);
    run_step("pass.analyze", var, labels, opts, res);
  } else {
    throw Lhd_error{"usage", std::format("unknown pass subcommand '{}'", sub), std::format("use: {}", kPassSubcommands)};
  }
  finish_graph_output();
}

}  // namespace lhd
