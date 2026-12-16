// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <optional>
#include <string_view>

#include "attrs.hpp"
#include "hhds/graph.hpp"
#include "synth_policy.hpp"

// Shared helpers for the pass/color algorithms (the revived pass/label, 2c).
//
// The algorithms (acyclic, cgen, synth, path, mincut, flat) each compute a
// per-node color id over a single graph def and then hand the result to
// apply_coloring, which performs the optional continuous (per-region) split and
// writes the flat per-definition color.

#include <cstdint>
#include <string>
#include <string_view>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "cell.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "synthesis_cost.hpp"

namespace livehd::color {

constexpr int32_t NO_COLOR = 0;

using Node = hhds::Node_class;
using NodeSet = absl::flat_hash_set<hhds::Node_class>;
using Node2Id = absl::flat_hash_map<hhds::Node_class, int>;

using livehd::graph_util::synthesis_ge_weight;

// Union-find over node identities (a region = connected component of same-color
// nodes). Shared by the continuous per-region split (apply_coloring) and the
// partition pass; keep the single definition here so the two never drift.
//
// find() is ITERATIVE (path halving). It walks a chain as long as the design is
// wide -- a whole-design walk is millions of nodes -- so recursion here is a
// stack overflow, not a style preference.
class Union_find {
public:
  hhds::Node_class find(const hhds::Node_class& n) {
    auto cur = n;
    parent_.try_emplace(cur, cur);
    while (true) {
      auto p = parent_[cur];
      if (p == cur) {
        return cur;
      }
      auto gp = parent_[p];
      parent_[cur] = gp;  // path halving
      cur = gp;
    }
  }
  void merge(const hhds::Node_class& a, const hhds::Node_class& b) {
    auto ra = find(a);
    auto rb = find(b);
    if (ra != rb) {
      parent_[ra] = rb;
    }
  }

  template <class Same_color>
  void merge_neighbors(const Node& node, Same_color same_color) {
    for (const auto& edge : node.out_edges()) {
      const auto sink = edge.sink.get_master_node();
      if (same_color(sink)) {
        merge(node, sink);
      }
    }
  }

private:
  // Invariant every value stored is also a key -- that is what lets find()
  // index with operator[] without inserting a bogus default-constructed root.
  absl::flat_hash_map<hhds::Node_class, hhds::Node_class> parent_;
};

// Per-def coloring outcome, filled by apply_coloring from the walk it already
// makes (so `--stats` costs no extra traversal). `color_nodes` is keyed by the
// color id AS WRITTEN (post seeded-base shift), which is the id pass.partition
// turns into the `<def>__c<id>` module name.
struct Def_color_sizes {
  absl::flat_hash_map<int, uint64_t> color_nodes;
  // Gate equivalents per color, same keys as `color_nodes`. This -- not the node
  // count -- is what predicts a mapper's memory.
  absl::flat_hash_map<int, uint64_t> color_ge;
  // A very large region is normally one indivisible node. Keep the largest
  // node's identity alongside each color's aggregate.
  absl::flat_hash_map<int, uint64_t> color_max_node_ge;
  absl::flat_hash_map<int, uint64_t> color_max_node_bits;
  absl::flat_hash_map<int, uint64_t> color_max_node_id;
  absl::flat_hash_map<int, std::string> color_max_node_op;
  absl::flat_hash_map<int, bool> color_max_node_const_shift;
  uint64_t partitionable = 0;  // nodes the algorithm was allowed to color
  uint64_t uncolored = 0;      // ... that it left without a color
};

// Per-pass options shared by every algorithm. `hier` selects whether the pass
// driver colors the whole instance hierarchy (every unique def) or only the
// given graph. Structural algorithms write one color per definition.
// `continuous` splits each color into one id per maximal
// connected same-color region. `keep_colored` preserves pre-existing colors on
// nodes the algorithm leaves uncolored (the 2p iterative flow).
struct Color_opts {
  absl::flat_hash_set<std::string> memory_cells;  // Liberty cells that are RAMs (synth)
  bool hier = true;
  bool verbose = false;
  bool continuous = false;
  bool keep_colored = false;

  // `--stats` sink for the def currently being colored, or nullptr. It rides on
  // the options so every algorithm reports without each one growing a
  // parameter; the driver re-points it per def and owns the cross-def
  // aggregation (an algorithm only ever sees one def).
  Def_color_sizes* sizes = nullptr;
};

// A node participates in partitioning iff it is a regular (non-builtin) node
// that is neither a constant nor graph IO. INPUT/OUTPUT/CONST live on the HHDS
// singleton nodes (nid < 4<<2, caught by is_builtin_node); legacy LiveHD
// constants are CONST_NODE pool pins, never body nodes.
[[nodiscard]] inline bool is_partitionable(const hhds::Node_class& n) {
  if (n.is_invalid() || livehd::graph_util::is_builtin_node(n)) {
    return false;
  }
  auto op = livehd::graph_util::type_op_of(n);
  return op != Ntype_op::IO && op != Ntype_op::Invalid;
}

// Write `node2id` onto `g`'s regular nodes. Applies the continuous split when
// requested, then writes the flat per-definition color. Nodes
// absent from node2id are cleared (unless keep_colored leaves an existing
// color in place). Returns the number of distinct color ids written; fills
// `sizes` when non-null.
// Source-SEEDED colors (block attributes: coloring_info
// algorithm=="block-attr", or "seeded":true carried by a later rebuild) win
// over the algorithm: seeded nodes keep their color and algorithm ids shift
// above the max seeded id.
int apply_coloring(hhds::Graph* g, const Node2Id& node2id, const Color_opts& opts, Def_color_sizes* sizes = nullptr);

// True when g's active coloring carries source-seeded block regions.
[[nodiscard]] bool has_seeded_coloring(hhds::Graph* g);

// Drop the active coloring on `g` (flat + hier color attrs on every node).
void clear_coloring(hhds::Graph* g);

// Active-coloring descriptor (ColoringInfo) persistence. Stored as a JSON blob
// on the graph's INPUT_NODE (a stable builtin carrier that persists with the
// body). One record per top graph.
void set_coloring_info(hhds::Graph* g, const std::string& json);
void del_coloring_info(hhds::Graph* g);

// Splice the source-seeded members ("seeded" + the block-attribute
// "region_opts" pass.abc consumes) from g's CURRENT coloring_info into a
// freshly built one, so a pass.color rebuild never drops the user's block
// annotations. Identity when g carries no seeded coloring.
[[nodiscard]] std::string preserve_seeded_info(hhds::Graph* g, std::string fresh_json);

// Build the serialized ColoringInfo for `g` from its active (flat) coloring:
// schema_version, top, algorithm, params (verbatim JSON object string), and a
// per-color {region_cnt, instance_cnt} map. `params_json` is inlined as-is.
[[nodiscard]] std::string build_coloring_info_json(hhds::Graph* g, std::string_view top, std::string_view algorithm, std::string_view params_json);

}  // namespace livehd::color
