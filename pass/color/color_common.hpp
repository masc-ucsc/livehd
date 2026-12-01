// This file is distributed under the BSD 3-Clause License. See LICENSE for
// details.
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

// A source attribute can switch one cut condition (`synth.stop_mux`,
// `stop_arith`, `stop_cmp`, `stop_shift`) for the cells it covers. Returns the
// node's own setting, or nullopt when the source says nothing: the global
// pass.color.synth.stop_* value then applies. The most specific attribute wins
// because the policy is stamped per cell with the source's own precedence.
[[nodiscard]] inline std::optional<bool> stop_override(const hhds::Node_class& node, std::string_view key) {
  const auto a = node.attr(livehd::attrs::synth_policy);
  if (!a.has()) {
    return std::nullopt;
  }
  const auto hints = livehd::synth_attr::read(a.get());
  const auto it    = hints.find(std::string(key));
  if (it != hints.end()) {
    return it->second.value == "true";  // the specific cut condition wins
  }
  // `synth.partition` sets all four at once for its scope: coarse = no cut,
  // fine = every cut (the width/size conditions still decide what is cuttable).
  if (const auto part = livehd::synth_attr::get(hints, "partition"); part == "coarse") {
    return false;
  } else if (part == "fine") {
    return true;
  }
  return std::nullopt;
}

constexpr int32_t NO_COLOR = 0;

using Node    = hhds::Node_class;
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
      auto gp      = parent_[p];
      parent_[cur] = gp;  // path halving
      cur          = gp;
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

// Union-find over COLOR IDs (ints). Same iterative contract as Union_find.
// Union-by-min keeps the representative the smallest id in the class, so the
// resulting color ids are a deterministic function of the id allocation order
// rather than of hash iteration order.
class Int_union_find {
public:
  int find(int x) {
    parent_.try_emplace(x, x);
    while (true) {
      const int p = parent_[x];
      if (p == x) {
        return x;
      }
      const int gp = parent_[p];
      parent_[x]   = gp;  // path halving
      x            = gp;
    }
  }
  void merge(int a, int b) {
    const int ra = find(a);
    const int rb = find(b);
    if (ra == rb) {
      return;
    }
    if (ra < rb) {
      parent_[rb] = ra;
    } else {
      parent_[ra] = rb;
    }
  }

private:
  absl::flat_hash_map<int, int> parent_;
};

// Per-def coloring outcome, filled by apply_coloring from the walk it already
// makes (so `--stats` costs no extra traversal). `color_nodes` is keyed by the
// color id AS WRITTEN (post seeded-base shift), which is the id pass.partition
// turns into the `<def>__c<id>` module name.
struct Def_color_sizes {
  absl::flat_hash_map<int, uint64_t>    color_nodes;
  // Gate equivalents per color, same keys as `color_nodes`. This -- not the node
  // count -- is what the size window bounds and what predicts ABC's memory: a
  // 200k-node region of wide datapath passes any node gate and still OOMs
  // (todo/livehd/2c-color-size.html R1).
  absl::flat_hash_map<int, uint64_t>    color_ge;
  // Diagnose a window escape without another graph walk: an over-max region is
  // normally caused by one indivisible graph node heavier than max_ge. Keep the
  // largest node's identity alongside each color's aggregate.
  absl::flat_hash_map<int, uint64_t>    color_max_node_ge;
  absl::flat_hash_map<int, uint64_t>    color_max_node_bits;
  absl::flat_hash_map<int, uint64_t>    color_max_node_id;
  absl::flat_hash_map<int, std::string> color_max_node_op;
  absl::flat_hash_map<int, bool>        color_max_node_const_shift;
  // Predicted generic-AIG size per color (graph/predict_abc_size.hpp), filled
  // ONLY by cones mode -- it is the unit that mode's max_gate threshold is
  // expressed in, so the report can say how many colors escaped it. Same keys as
  // `color_nodes`, and only for colors the ALGORITHM owns: a source-seeded
  // region is outside the cones policy and must not be reported as an escape.
  absl::flat_hash_map<int, uint64_t>    color_pred;
  uint64_t                              partitionable = 0;  // nodes the algorithm was allowed to color
  uint64_t                              uncolored     = 0;  // ... that it left without a color
};

// Per-pass options shared by every algorithm. `hier` selects whether the pass
// driver colors the whole instance hierarchy (every unique def) or only the
// given graph. Structural algorithms write one color per definition.
// `continuous` splits each color into one id per maximal
// connected same-color region. `keep_colored` preserves pre-existing colors on
// nodes the algorithm leaves uncolored (the 2p iterative flow).
// Port roles from Liberty metadata. No memory/clock inference from cell names.
struct Color_cell_ports {
  bool                     memory = false, clock_gate = false;
  std::vector<std::string> data, clock;
};

struct Color_opts {
  absl::flat_hash_map<std::string, Color_cell_ports> library_ports;
  bool                                               hier         = true;
  bool                                               verbose      = false;
  bool                                               continuous   = false;
  bool                                               keep_colored = false;

  // Size window, in synthesis gate equivalents (synthesis_ge_weight:
  // a Sub instance counts ~1, everything else ge_weight), honored by the
  // algorithms that opt in (today: synth). Regions below `min_ge` are merged
  // into a neighbour; regions above `max_ge` are split. 0 disables that half of
  // the window.
  //
  // Both default to 0 -- INERT -- on purpose: this struct is the algorithm's
  // contract, and an algorithm asked for the raw coloring must give the raw
  // coloring. The shipped policy (1000 / 25000) lives on the pass.color
  // labels, so it applies to the CLI without silently rewriting what a direct
  // caller or a unit test asked for.
  uint64_t min_ge = 0;
  uint64_t max_ge = 0;

  // Name-boundary tilt for the size window. A crossing whose driver would give a
  // STABLE port name (graph input / named pin / named register) keeps its plain
  // bit weight; an ANONYMOUS crossing (a Mult/Div/mask intermediate that
  // pass.partition would name `<op>_<nid>`) has its crossing weight multiplied
  // by this, so the Best-Choice merge binds those regions tighter and swallows
  // the anonymous cut -- leaving surviving boundaries name-stable, which the
  // incremental cache can order across a recompile. 1 = off. Measured QoR-
  // neutral (minion: delay unchanged, area/gates -0.25%). Inert here (1) like
  // min_ge/max_ge; the shipped policy (4) lives on the pass.color CLI label.
  int name_weight = 1;

  // cones mode's clustering threshold, in PREDICTED generic-AIG size
  // (graph/predict_abc_size.hpp), NOT gate equivalents: the cone walk stops
  // expanding a root past it, and two colors merge only while their union stays
  // under it. Soft and heuristic -- lowering it usually yields more, smaller
  // (and possibly worse) regions, but neither side of it guarantees that
  // pass.abc will or will not succeed; pass.abc's own memory/time guards remain
  // the backstop.
  //
  // 0 is INERT, the same contract min_ge/max_ge carry: RAW cones, no walk budget
  // and no merge at all. The shipped policy (30000) lives on the pass.color
  // label so a direct caller or unit test still gets what it asked for.
  uint64_t max_gate        = 0;
  // Soft lower bound in the same predicted-AIG unit. Unlike a node-count
  // floor, this also catches a few wide operators. Zero preserves the old policy.
  uint64_t min_gate        = 0;
  bool     boundary_wiring = false;  // copy constant bit wiring into consuming regions
  // cones mode: every cone walks to the register boundary and every pair of
  // overlapping cones merges, whatever max_gate says, so each combinational
  // path lies inside one color (flop-to-flop colors, the synth/domino mapper's
  // contract). max_gate then only bounds the forward merge across registers.
  bool     flop_to_flop    = false;
  // cones mode: max_gate is a SOFT bound. A cone is never cut where a walk's
  // budget ran out, two colors that feed each other are one color, and so are
  // two colors whose boundary sits mid-way on a deep path -- each whatever the
  // union weighs. The size cap then only chooses among the cuts that are left.
  bool     convex          = false;
  // What "mid-way on a deep path" means, in percent of the def's deepest
  // register-to-register path (predicted levels): the path through the cut is
  // at least deep_path long and each side of the cut at least deep_side.
  // deep_path 0 leaves depth out of it.
  uint32_t deep_path       = 60;
  uint32_t deep_side       = 10;
  // convex: the cuts the depth rule could NOT decide. A cut on a path at least
  // half of deep_path long, with both sides deep, is neither clearly free nor
  // clearly costly; up to join_trials of them (deepest first, one per color)
  // are reported so the caller can map the pair both ways and keep the better.
  // `join` is that caller's answer: node-index pairs (Join_candidate::a/b of
  // the same definition) whose colors are one color.
  struct Join_candidate {
    uint32_t a = 0, b = 0;              // one node on each side of the cut (index in the colored definition)
    int      color_a = 0, color_b = 0;  // the colors written for them
    uint32_t depth = 0;                 // path through the cut, percent of the deepest path
  };
  uint32_t                                   join_trials = 0;
  std::vector<std::pair<uint32_t, uint32_t>> join;
  std::vector<Join_candidate>*               join_candidates    = nullptr;
  // Raw callers keep the base coloring; the CLI enables shared mux/enable groups.
  bool                                       ctrl_cones         = false;
  // Opt-in memory-seeded cones, grown one best-overlap merge per memory/round.
  bool                                       memory_color_first = false;
  // Opt-in structural-signature cut isolation: keep unique/divergent cones out
  // of repeated shared cone groups so near-duplicate blocks hit region_cache.
  bool                                       isolate_divergence = false;
  // Select/enable logic remains control; optionally let mux data paths merge.
  bool                                       mux_in_data        = false;
  // Keep large adders/multipliers/dividers at color boundaries unless disabled.
  bool                                       stop_arith         = true;
  // The same policy, spelled per operation family, because the three families
  // behave nothing alike under ABC and a design tuning one rarely wants the
  // others moved. `stop_arith` covers Sum/Mult/Div, `stop_cmp` the wide
  // comparisons (LT/GT, which lower to a subtraction) and `stop_shift` the
  // RUNTIME shifters (SHL/SRA with a non-constant amount -- a barrel). All
  // three are independent of `ctrl_cones`: turning control grouping off must
  // never introduce a boundary that having it on did not have.
  bool                                       stop_cmp           = true;
  bool                                       stop_shift         = true;
  // A nonzero bound further limits control merging; otherwise use max_gate.
  uint64_t                                   ctrl_max_gate      = 0;
  uint64_t                                   ctrl_min_gate      = 0;
  // cones mode: no emitted color below this many nodes. A smaller control group
  // is left to the data walks; a smaller data color is folded into the data
  // color it overlaps most, even past max_gate (a soft target). 0, the raw API
  // default, keeps every color; the pass.color CLI label `min_color_nodes`
  // defaults to 12.
  uint32_t                                   min_nodes          = 0;

  // cones mode's PHASE-2 forward merge across the register: "", "pair" or
  // "all". Empty (the raw API default, INERT like max_gate) leaves the backward
  // cones exactly as they were. The pass.color CLI defaults to "all" in cones mode.
  //
  // It runs only AFTER the backward overlap merge, so the cones ABC actually
  // optimizes get first claim on the max_gate budget and forward merging spends
  // only the remainder. Candidates are ordered by SMALLEST combined size (there
  // is no overlap to rank by) and keep firing while they fit. Following a
  // register's Q into another register counts only through its `din` -- never
  // enable/clock/reset, which would re-weld the control cone the walk split off.
  //
  // "pair" ranks one consumer color at a time; "all" ranks the whole qualifying
  // Q fanout as one all-or-nothing candidate.
  std::string forward;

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
// Source-SEEDED colors (2opt-freq B block attributes: coloring_info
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
[[nodiscard]] std::string build_coloring_info_json(hhds::Graph* g, std::string_view top, std::string_view algorithm,
                                                   std::string_view params_json);

}  // namespace livehd::color
