// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// CONE-SEEDED synthesis coloring -- `pass.color synth --set pass.color.synth.mode=cones`
// (see pass/color/README.md).
//
// The shape, in one paragraph. Seed one BACKWARD cone per register data input
// and one per register enable (plus one per memory port, per stateful instance,
// per graph output and per large arithmetic node). Walk each cone backward,
// claiming every still-unowned node first-wins; when a cone reaches a node an
// earlier cone already owns it keeps walking THROUGH it and records the
// predicted size of that shared sub-cone as an overlap between the two colors.
// Then merge the overlapping color pairs, largest overlap first (including
// zero-cost wiring last), while the union stays under `max_gate`. What survives
// is a partition whose boundaries fall where two register cones share little
// logic.
//
// Why this and not the forward `synth` walk. `synth` propagates one id along
// combinational fan-out and cuts at state, so the region shape is decided by
// connectivity alone and then RESHAPED afterwards by the GE size window
// (color_size.cpp) -- split the monsters, merge the singletons. Cones decides
// size while it decides shape, in a unit that tracks what ABC actually builds.
// Both algorithms are kept; `synth` remains the default and a --set selects.
//
// THE UNIT. Everything here is counted in predict_abc_size (a predicted
// generic-AIG score), never in nodes and never in synthesis GE. Wiring --
// Concat, constant masks, constant shifts, Sext, Not -- scores ZERO and so
// consumes no budget: that is deliberate (a zero-score node cannot be made
// cheaper by cutting in front of it), and its cost is that a wiring-dominated
// shared cone may be re-walked once per root. Measured and accepted; see the
// task's Risks section.
//
// THE ONE PERFORMANCE INVARIANT. hhds `inp_edges()` is eager and scans a node's
// WHOLE edge slot list including its out-edges (the old graph.cpp inp_edges_local, the
// `vid & 2` filter). Calling it from inside the per-cone loop on a 100k-fanout
// reset/enable driver is the quadratic re-scan that cost `pass.opentimer`
// minutes per def. So the fan-in (and the fan-out derived from it) is
// materialized ONCE into dense CSR arrays up front, and no phase after
// prepare() touches the graph's edges at all.

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <print>
#include <queue>
#include <sstream>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "affine_amount.hpp"
#include "color_region_graph.hpp"
#include "color_synth.hpp"
#include "diag.hpp"
#include "node_util.hpp"
#include "predict_abc_size.hpp"

namespace livehd::color {

namespace {

using livehd::graph_util::predict_abc_size;
using livehd::graph_util::type_op_of;

// Dense per-node index. `Graph::ref_node` indexes node_table by `nid >> 2`, so
// this is the storage slot itself -- the tightest key available and the reason
// every array below can be a plain vector instead of a hash map. Builtins
// (INPUT_NODE / OUTPUT_NODE / CONST_NODE) occupy 0..3; user nodes start at 4.
[[nodiscard]] inline uint32_t idx_of(const hhds::Node_class& n) { return static_cast<uint32_t>(n.get_debug_nid() >> 2); }

constexpr uint8_t kPresent      = 1;    // a live node of this def's body
constexpr uint8_t kPart         = 2;    // is_partitionable
constexpr uint8_t kSeeded       = 4;    // a source-seeded (block-attr) node: a wall
constexpr uint8_t kLoopBreak    = 8;    // flop / memory / latch / stateful sub
constexpr uint8_t kArithCut     = 16;   // Mult/Div, Sum wider than 8: its own color
constexpr uint8_t kConstMaskGet = 32;   // Get_mask with a CONSTANT mask
constexpr uint8_t kRuntimeSra   = 64;   // SRA with a runtime amount (barrel)
constexpr uint8_t kDead         = 128;  // combinational, observed by no output/state/instance

// The register / memory sink pids this file decodes, spelled ONCE. Not asked of
// Ntype::get_sink_pid: that lookup's fast path derives the pid from the leading
// char for 'a'..'f' and then ASSERTS the name round-trips, so
// `get_sink_pid(Fflop, "enable")` -- a pin an Fflop does not have -- trips a
// debug assert instead of returning invalid (the same reason
// graph/predict_abc_size.hpp's `ctrl_pids` spells them out). Keep the two in
// lockstep with graph/cell.cpp.
constexpr uint32_t kPidDin      = 3;  // Flop/Latch/Fflop din, and a Memory port's din
constexpr uint32_t kPidEnable   = 4;  // Flop/Latch enable, and a Memory port's enable (Fflop has none)
constexpr uint32_t kPidAddr     = 0;  // a Memory port's addr
// Memory whole-array write: `update` / `update_enable`, offsets inside one
// Memory_port_stride block rather than a per-port pin.
constexpr uint32_t kPidUpdate   = 12;
constexpr uint32_t kPidUpdateEn = 13;

[[nodiscard]] constexpr bool is_mem_port_off(uint32_t off) { return off == kPidAddr || off == kPidDin || off == kPidEnable; }
[[nodiscard]] constexpr bool is_mem_whole_array_off(uint32_t off) { return off == kPidUpdate || off == kPidUpdateEn; }

// Predicted logic LEVELS of one node, the depth companion of predict_abc_size:
// what a delay-driven mapping makes of it, in two-input gates. It only has to
// tell a deep path from a shallow one (the soft cap asks whether a cut sits
// mid-way on a long path), so the table is coarse on purpose: balanced trees
// for reductions and selects, a logarithmic carry for arithmetic.
[[nodiscard]] uint32_t clog2(uint64_t v) {
  uint32_t r = 0;
  while (r < 63 && (uint64_t{1} << r) < v) {
    ++r;
  }
  return r;
}

[[nodiscard]] uint32_t predict_levels(const hhds::Node_class& node, Ntype_op op, uint64_t pred) {
  if (pred == 0) {
    return 0;  // wiring, constants, blackboxes: no gate, no level
  }
  const auto     sh    = graph_util::predict_detail::fanin_shape(node, op);
  const uint64_t width = std::max<uint64_t>({1, sh.widest, graph_util::ge_detail::out_width(node)});
  const uint32_t terms = std::max<uint32_t>(1, clog2(sh.terms));
  switch (op) {
    case Ntype_op::And     :
    case Ntype_op::Or      : return terms;
    case Ntype_op::Xor     : return 2 * terms;
    case Ntype_op::Ror     : return std::max<uint32_t>(1, clog2(width));
    case Ntype_op::Rxor    : return 2 * std::max<uint32_t>(1, clog2(width));
    case Ntype_op::Popcount: return 3 * std::max<uint32_t>(1, clog2(width));
    case Ntype_op::Mux     : return 2 * std::max<uint32_t>(1, clog2(sh.arms));
    case Ntype_op::Hotmux  : return 1 + std::max<uint32_t>(1, clog2(sh.arms));
    case Ntype_op::Sum     : return (2 * clog2(width) + 2) * terms;
    case Ntype_op::LT      :
    case Ntype_op::GT      : return 2 * clog2(width) + 1;
    case Ntype_op::EQ      : return clog2(width) + 1;
    case Ntype_op::SHL     :
    case Ntype_op::SRA     : return 2 * std::max<uint32_t>(1, clog2(width));
    case Ntype_op::Mult    : return 4 * clog2(width) + 4;
    case Ntype_op::Div     :
    case Ntype_op::Rem     : return static_cast<uint32_t>(std::min<uint64_t>(4 * width, 1U << 16));
    default                : return 1;
  }
}

// Phase-2 forward merge (pass.color.synth.forward).
// `pair` ranks one (register color, ONE consumer color) candidate at a time;
// `all` ranks the register against the WHOLE qualifying Q fanout at once and
// fires only if every one of those colors fits. Which is better is an open
// question the lhdsuite A/B answers -- hence both.
enum class Forward_mode : uint8_t { off, pair, all };

struct Cone_stats {
  uint64_t              roots = 0, r_din = 0, r_en = 0, r_mem = 0, r_sub = 0, r_cut = 0, r_out = 0, r_sweep = 0;
  uint64_t              truncated = 0;  // roots whose walk hit the max_gate budget
  uint64_t              merges = 0, refused = 0;
  uint64_t              max_pred = 0, over_max = 0;
  uint64_t              fwd_merges = 0, fwd_refused = 0, fwd_max_chain = 0;
  uint64_t              dead       = 0;                                  // dead combinational nodes (shape no region)
  uint64_t              ctrl_small = 0;                                  // control groups under min_nodes left to data
  uint64_t              absorbed = 0, absorb_left = 0, absorb_ctrl = 0;  // small data colors folded / left alone / into control
  uint64_t              memory_rounds = 0, memory_merges = 0;
  std::vector<uint64_t> memory_merges_per_round;
  // Data colors on a combinational cycle of the color graph (a path leaves the
  // color and re-enters it): how many, in how many groups, the largest group's
  // predicted AIG, and how many colors the convex join folded away.
  uint64_t              cyc_colors = 0, cyc_groups = 0, cyc_max_pred = 0, cyc_joined = 0;
  // The soft cap's own joins and refusals: colors folded across a cut that sat
  // mid-way on a deep path, colors folded because they fed each other before
  // any merge, and capped merges refused because they would have made a cycle.
  uint64_t              deep_joined = 0, pre_joined = 0, cyc_refused = 0, max_levels = 0;
};

// One def's cone state. Every array is indexed by idx_of(); every phase after
// prepare() reads only these arrays.
struct Cones {
  hhds::Graph* g            = nullptr;
  uint64_t     max_gate     = 0;
  uint64_t     min_gate     = 0;
  bool         flop_to_flop = false;  // walks and the overlap merge ignore max_gate
  bool         convex       = false;  // max_gate is a soft bound: no cut that costs efficiency
  uint32_t     deep_path    = 0;      // percent of the deepest path a cut may sit on ...
  uint32_t     deep_side    = 0;      // ... once both of its sides are at least this deep
  Forward_mode forward      = Forward_mode::off;

  bool                                                 ctrl_cones         = false;
  bool                                                 memory_color_first = false;
  bool                                                 isolate_divergence = false;
  bool                                                 divergence_active  = false;
  std::vector<uint8_t>                                 shared_cone;
  std::vector<uint64_t>                                cone_sig;
  bool                                                 mux_in_data = false;
  // Per-cell overrides from `synth.stop_*` source attributes: -1 = the global
  // option applies. ov_mux: 1 = mux stays in the data cone (stop_mux=false),
  // 0 = mux is control-grouped (stop_mux=true). ov_arith: 1 = a wall, 0 = not.
  std::vector<int8_t>                                  ov_mux;
  std::vector<int8_t>                                  ov_arith;
  bool                                                 any_mux_ctrl  = false;  // some mux is control-grouped (global or per cell)
  bool                                                 stop_arith    = true;
  uint64_t                                             ctrl_max_gate = 0, ctrl_min_gate = 0;
  uint32_t                                             min_nodes  = 0;  // no emitted color below this many nodes (0: no floor)
  uint32_t                                             ctrl_count = 0, ctrl_mux_groups = 0, ctrl_enable_groups = 0;
  uint32_t                                             infrastructure_count = 0, clock_groups = 0, reset_groups = 0;
  uint32_t                                             memory_last = 0;
  std::vector<uint32_t>                                memory_colors;
  std::vector<uint8_t>                                 memory_node, clock_node;
  absl::flat_hash_map<uint32_t, std::vector<uint32_t>> memory_pids, clock_pids;
  uint64_t                                             ctrl_roots = 0, ctrl_empty = 0, ctrl_nodes = 0;
  uint64_t                                             ctrl_largest = 0, ctrl_pred = 0;
  // The control color a node belongs to, 0 when it belongs to none. A node has
  // at most one: the mint loop claims each index exactly once.
  std::vector<uint32_t>                                ctrl_member;

  bool is_ctrl(uint32_t c) const { return c != 0 && c <= ctrl_count; }
  bool is_infrastructure(uint32_t c) const { return c != 0 && c <= infrastructure_count; }
  bool is_memory_color(uint32_t c) const { return memory_color_first && c > ctrl_count && c <= memory_last; }
  bool same_tier(uint32_t a, uint32_t b) const {
    return !divergence_active || is_ctrl(a) || is_ctrl(b) || shared_cone[a] == shared_cone[b];
  }
  bool memory_data_pin(uint32_t n, uint32_t pid) const {
    if (static_cast<Ntype_op>(op[n]) == Ntype_op::Memory) {
      const auto off = pid % Ntype::Memory_port_stride;
      return off == kPidAddr || off == kPidDin || off == kPidUpdate;
    }
    const auto it = memory_pids.find(n);
    return it != memory_pids.end() && std::ranges::find(it->second, pid) != it->second.end();
  }
  // A color is SMALL when it has fewer than min_nodes nodes AND predicts at
  // most this much AIG. A few-node color can hold one heavy operation (a wide
  // multiplier a truncated walk left behind): it is a real region, and folding
  // several of them together would build a monster.
  // Raw cones (max_gate=0, no merge at all) keep every color: nothing is small.
  uint64_t small_limit() const { return max_gate / 64; }
  bool     is_mux(uint32_t n) const {
    return n < op.size() && (static_cast<Ntype_op>(op[n]) == Ntype_op::Mux || static_cast<Ntype_op>(op[n]) == Ntype_op::Hotmux);
  }
  [[nodiscard]] bool mux_data(uint32_t n) const { return n < ov_mux.size() && ov_mux[n] >= 0 ? ov_mux[n] == 1 : mux_in_data; }
  bool               control_cut(uint32_t n) const {
    const bool stop = n < ov_arith.size() && ov_arith[n] >= 0 ? ov_arith[n] == 1 : stop_arith;
    if (!stop) {
      return false;
    }
    const auto type = static_cast<Ntype_op>(op[n]);
    // Control closures include comparisons and runtime shifts even when the
    // ordinary ware policy isolates them. Only the plan's large arithmetic
    // operations are walls here, plus state (checked by the walker).
    return type == Ntype_op::Mult || type == Ntype_op::Div || (type == Ntype_op::Sum && (flag[n] & kArithCut));
  }
  bool control_pin(uint32_t n, uint32_t pid) const {
    const auto o = static_cast<Ntype_op>(op[n]);
    if (o == Ntype_op::Hotmux) {
      return graph_util::is_hotmux_control(static_cast<hhds::Port_id>(pid), fin_cnt[n] / 2 * 2);
    }
    if (o == Ntype_op::Mux) {
      return pid == 0;
    }
    if (o == Ntype_op::Flop || o == Ntype_op::Latch) {
      return pid == kPidEnable;
    }
    if (o == Ntype_op::Memory) {
      const auto off = pid % Ntype::Memory_port_stride;
      return off == kPidEnable || off == kPidUpdateEn;
    }
    return false;
  }

  std::vector<uint8_t>  flag;
  std::vector<uint8_t>  op;  // Ntype_op, so no phase after prepare() needs a node handle
  std::vector<uint64_t> pred;
  std::vector<uint32_t> lvl;  // predicted logic levels of the node (convex only)
  // Depth in predicted levels (convex only): the deepest path from a register
  // up to and including the node, and from the node on to a register.
  std::vector<uint32_t> arr, req;
  uint32_t              deepest = 0;
  std::vector<uint32_t> owner;  // color id, 0 = unowned
  std::vector<uint32_t> epoch;  // per-root visited stamp

  // Fan-in CSR, materialized from ONE inp_edges() call per node.
  std::vector<uint32_t> fin_start, fin_cnt, fin_drv, fin_pid;
  std::vector<uint64_t> fin_dpid;
  std::vector<uint8_t>  fin_const;
  std::vector<uint8_t>  fin_primary;
  // Fan-out CSR, derived from the fan-in by counting sort -- so the walk's
  // "does this node still have an uncolored consumer?" and the SRA group's
  // one forward hop never call out_edges() either.
  std::vector<uint32_t> fout_start, fout_cnt, fout;

  // Body nodes in body().nodes(forward) order. Every later phase iterates THIS
  // rather than the graph, so root ids, sweep order and the renumber are one
  // deterministic function of the graph and never of hash iteration.
  std::vector<uint32_t> forward_idx;

  // A lookup's stride/bias expression is part of the operator, not an opaque
  // region input: otherwise index*64 turns into an arbitrary shift amount.
  // Materialized once in preparation, never by a per-root edge walk.
  std::vector<std::vector<uint32_t>> affine_groups;

  // Roots, flattened: root `c` (1-based, == its color id) seeds from
  // seed_pool[root_start[c-1] .. +root_cnt[c-1]) and starts its budget at
  // root_init[c-1].
  std::vector<uint32_t> seed_pool, root_start, root_cnt;
  std::vector<uint64_t> root_init;

  // Register node -> the R_din color minted for it, so A4 can hand the register
  // that id when its din driver is not an ordinary owned node.
  absl::flat_hash_map<uint32_t, uint32_t> din_color;

  // (min<<32)|max color pair -> predicted size of the sub-cone they share.
  // Presence records shared logic, including zero-cost wiring; the weight only
  // ranks merges. Absence means the cones never meet. A shared inversion or
  // slice still exposes correlated inputs to ABC when its cones are combined.
  absl::flat_hash_map<uint64_t, uint64_t>                      pair_w;
  // A primary-input pin is a shared zero-cost leaf, even when its consumers
  // have independent expression trees. Keep a star and a chain of contacts:
  // the chain lets later colors merge after the first fills its budget,
  // without materializing a quadratic clique for a high-fanout input.
  absl::flat_hash_map<uint64_t, std::pair<uint32_t, uint32_t>> input_roots;

  uint32_t              cur_epoch = 0;
  std::vector<uint32_t> work;  // walk worklist, reused across roots
  Cone_stats            st;

  [[nodiscard]] bool traversable(uint32_t i) const {
    return i < flag.size() && (flag[i] & (kPresent | kPart | kSeeded | kDead)) == (kPresent | kPart);
  }

  // ---- roots -------------------------------------------------------------
  uint32_t begin_root(uint64_t init) {
    root_start.emplace_back(static_cast<uint32_t>(seed_pool.size()));
    root_cnt.emplace_back(0);
    root_init.emplace_back(init);
    ++st.roots;
    return static_cast<uint32_t>(root_start.size());  // color ids are 1-based
  }
  void push_seed(uint32_t drv) {
    if (traversable(drv)) {
      seed_pool.emplace_back(drv);
      ++root_cnt.back();
    }
  }

  void record_pair(uint32_t a, uint32_t b, uint64_t w) {
    if (a == 0 || b == 0 || a == b || is_ctrl(a) || is_ctrl(b)) {
      return;
    }
    const uint64_t key = (static_cast<uint64_t>(std::min(a, b)) << 32) | std::max(a, b);
    auto&          acc = pair_w[key];
    acc                = graph_util::sat_add(acc, w);
  }

  // ---- A3: one root's backward walk --------------------------------------
  void walk_root(uint32_t c) {
    uint64_t traversed = root_init[c - 1];
    ++cur_epoch;
    const uint32_t start = root_start[c - 1];
    work.assign(seed_pool.begin() + start, seed_pool.begin() + start + root_cnt[c - 1]);

    while (!work.empty()) {
      const uint32_t n = work.back();
      work.pop_back();
      // The epoch stamp also covers compact-loop self edges and comb cycles, so
      // no separate cycle guard is needed.
      if (!traversable(n) || epoch[n] == cur_epoch) {
        continue;
      }
      epoch[n] = cur_epoch;
      if (is_ctrl(owner[n])) {
        continue;
      }

      if ((flag[n] & kLoopBreak) != 0) {
        continue;  // crossing a register/memory/stateful sub is not sharing logic
      }
      if ((flag[n] & kArithCut) != 0) {
        // Pre-owned by its own root. Record the CONTACT overlap so the merge can
        // still fold the adder into a consumer cone when it fits, then stop:
        // an arithmetic cut is never claimed by another walk.
        record_pair(owner[n], c, pred[n]);
        continue;
      }

      const auto next = graph_util::sat_add(traversed, pred[n]);
      if (!flop_to_flop && !convex && max_gate != 0 && next > max_gate && traversed != 0) {
        // Leave the crossing node for another cone. An indivisible node may
        // exceed the heuristic by itself, but it must not grow an existing
        // color past the limit. Retain known overlap before stopping the walk.
        if (owner[n] != 0) {
          record_pair(owner[n], c, pred[n]);
        }
        ++st.truncated;
        work.clear();
        break;
      }
      if (owner[n] == 0) {
        owner[n] = c;
        claim_sra_group(n, c);
      } else {
        record_pair(owner[n], c, pred[n]);  // the shared sub-cone, in predicted AIG
      }

      traversed = next;
      if (!flop_to_flop && !convex && max_gate != 0 && traversed > max_gate) {
        // The first indivisible node alone exceeds the soft bound.
        ++st.truncated;
        work.clear();
        break;
      }

      for (uint32_t k = fin_start[n]; k < fin_start[n] + fin_cnt[n]; ++k) {
        if (!ctrl_cones || !control_pin(n, fin_pid[k]) || !is_ctrl(owner[fin_drv[k]])) {
          if (fin_primary[k]) {
            auto [it, added] = input_roots.try_emplace(fin_dpid[k], c, c);
            if (!added) {
              record_pair(it->second.first, c, 0);
              record_pair(it->second.second, c, 0);
              it->second.second = c;
            }
          }
          work.emplace_back(fin_drv[k]);
        }
      }
    }
  }

  // pass.abc builds a runtime right shift's barrel only to the width its
  // constant-mask consumers actually demand, and ONLY while the two share a
  // region (graph/synthesis_cost.hpp, ColorSize.WideSraUsesNarrowSliceDemand).
  // Keep them together where ownership permits -- best effort: a consumer an
  // earlier root already claimed stays with that root, first-wins is not broken
  // for it, and the resulting under-prediction is recorded rather than fixed by
  // silent reassignment.
  void claim_sra_group(uint32_t n, uint32_t c) {
    if ((flag[n] & kRuntimeSra) == 0) {
      return;
    }
    for (uint32_t k = fout_start[n]; k < fout_start[n] + fout_cnt[n]; ++k) {
      const uint32_t m = fout[k];
      if (traversable(m) && (flag[m] & kConstMaskGet) != 0 && owner[m] == 0) {
        owner[m] = c;
      }
    }
  }

  [[nodiscard]] bool is_register(uint32_t i) const {
    const auto o = i < op.size() ? static_cast<Ntype_op>(op[i]) : Ntype_op::Invalid;
    return o == Ntype_op::Flop || o == Ntype_op::Latch || o == Ntype_op::Fflop;
  }

  [[nodiscard]] uint8_t infrastructure_role(uint32_t n, uint32_t pid) const {
    const auto o = static_cast<Ntype_op>(op[n]);
    if ((is_register(n) && pid == 2) || (o == Ntype_op::Clock_cell && (pid == 2 || pid == 4))
        || (o == Ntype_op::Memory && pid % Ntype::Memory_port_stride == 2)) {
      return 1;
    }
    if ((is_register(n) && pid == 7) || (o == Ntype_op::Memory && pid % Ntype::Memory_port_stride == 14)) {
      return 2;
    }
    if (const auto it = clock_pids.find(n); it != clock_pids.end() && std::ranges::find(it->second, pid) != it->second.end()) {
      return 1;
    }
    return 0;
  }

  // Is `m` a consumer of `n` that the FORWARD merge may follow? "merge forward
  // between Q and Din (not enable)": into a register, ONLY its `din` (pid 3)
  // qualifies -- enable, clock, reset, async and initial are the control pins
  // ruling 2 keeps out of the data cone, and following Q into one of them would
  // re-weld the data and control cones the backward walk just separated. Every
  // other consumer (ordinary logic, Memory, Sub, a graph output) qualifies on
  // any pin.
  [[nodiscard]] bool forward_edge_ok(uint32_t n, uint32_t m) const {
    for (uint32_t k = fin_start[m]; k < fin_start[m] + fin_cnt[m]; ++k) {
      if (fin_drv[k] == n && (!is_register(m) || fin_pid[k] == kPidDin)
          && (!ctrl_cones || (!control_pin(m, fin_pid[k]) && !infrastructure_role(m, fin_pid[k])))) {
        return true;  // reached through din
      }
    }
    return false;
  }

  [[nodiscard]] bool has_unowned_consumer(uint32_t n) const {
    for (uint32_t k = fout_start[n]; k < fout_start[n] + fout_cnt[n]; ++k) {
      const uint32_t m = fout[k];
      if (traversable(m) && owner[m] == 0) {
        return true;
      }
    }
    return false;
  }
};

// ---------------------------------------------------------------------------
// A2 -- roots, in body().nodes(forward) first-encounter order
// ---------------------------------------------------------------------------
//
// Collected in ONE pass and walked in a SECOND. That split is load-bearing:
// forward order emits cut nodes first, so a flop is reached BEFORE the cone that
// feeds its din exists, and a walk started during the iteration would see an
// empty graph of owners.
// Each family visits a node's fanin once. A later root meeting it unions with
// its existing component instead of walking/copying the same closure again.
// Mux and enable roots share one overlap graph. Control never joins data.
void collect_infrastructure_roots(Cones& cn) {
  if (!cn.ctrl_cones) {
    return;
  }
  // Clock/reset roles come from state/control pin semantics, not signal names.
  // Walk backward only: driven registers and memories never enter a group.
  std::vector<uint32_t> member(cn.flag.size(), 0), parent{0};
  std::vector<uint8_t>  kind{0};
  const auto            find = [&](uint32_t c) {
    while (parent[c] != c) {
      parent[c] = parent[parent[c]];
      c         = parent[c];
    }
    return c;
  };
  // A closure fed by a latch is a (possible) latch-based clock gate. It stays
  // with its latch for clock-gate mapping (keep_clock_gates_whole and pass.abc
  // gate recognition), so it is not claimed as a standalone clock/reset color.
  std::vector<uint8_t> latch_fed(cn.flag.size(), 0);
  for (auto i : cn.forward_idx) {
    for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
      const auto d = cn.fin_drv[k];
      if (static_cast<Ntype_op>(cn.op[d]) == Ntype_op::Latch || (!(cn.flag[d] & kLoopBreak) && latch_fed[d])) {
        latch_fed[i] = 1;
        break;
      }
    }
  }
  const auto walk = [&](uint32_t root, uint8_t role) {
    if (!cn.traversable(root) || member[root] || latch_fed[root]) {
      return;
    }
    const auto c = static_cast<uint32_t>(parent.size());
    parent.push_back(c);
    kind.push_back(role);
    cn.work.assign(1, root);
    while (!cn.work.empty()) {
      const auto i = cn.work.back();
      cn.work.pop_back();
      if (!cn.traversable(i) || ((cn.flag[i] & kLoopBreak) && !cn.clock_node[i])) {
        continue;
      }
      if (member[i]) {
        const auto other = find(member[i]);
        if (kind[other] == role) {
          const auto self               = find(c);
          parent[std::max(self, other)] = std::min(self, other);
        }
        continue;
      }
      member[i] = c;
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
        if (!cn.fin_const[k]) {
          cn.work.push_back(cn.fin_drv[k]);
        }
      }
    }
  };
  for (uint8_t role : {uint8_t{1}, uint8_t{2}}) {
    for (auto sink : cn.forward_idx) {
      if (role == 1 && cn.clock_node[sink]) {
        walk(sink, role);
      }
      for (uint32_t k = cn.fin_start[sink]; k < cn.fin_start[sink] + cn.fin_cnt[sink]; ++k) {
        if (cn.infrastructure_role(sink, cn.fin_pid[k]) == role && !cn.fin_const[k]) {
          walk(cn.fin_drv[k], role);
        }
      }
    }
  }
  std::vector<uint32_t> colors(parent.size(), 0);
  std::vector<uint64_t> weights(parent.size(), 0);
  for (auto i : cn.forward_idx) {
    if (!member[i]) {
      continue;
    }
    const auto component = find(member[i]);
    auto&      c         = colors[component];
    auto&      weight    = weights[component];
    const auto limit = cn.ctrl_max_gate ? (cn.max_gate ? std::min(cn.ctrl_max_gate, cn.max_gate) : cn.ctrl_max_gate) : cn.max_gate;
    if (!c || (limit && weight && graph_util::sat_add(weight, cn.pred[i]) > limit)) {
      c      = cn.begin_root(0);
      weight = 0;
      ++cn.ctrl_count;
      ++(kind[component] == 1 ? cn.clock_groups : cn.reset_groups);
    }
    weight             = graph_util::sat_add(weight, cn.pred[i]);
    cn.ctrl_largest    = std::max(cn.ctrl_largest, weight);
    cn.ctrl_member[i]  = c;
    cn.owner[i]        = c;
    cn.flag[i]        &= ~kArithCut;
    ++cn.ctrl_nodes;
    cn.ctrl_pred = graph_util::sat_add(cn.ctrl_pred, cn.pred[i]);
  }
  cn.infrastructure_count = cn.ctrl_count;
}

void collect_control_roots(Cones& cn) {
  if (!cn.ctrl_cones) {
    return;
  }
  std::vector<uint32_t>                      member(cn.flag.size(), 0), parent{0};
  std::vector<uint8_t>                       enable_walked(cn.flag.size(), 0);
  std::vector<std::pair<uint32_t, uint32_t>> select_contacts;
  const auto                                 find = [&](uint32_t c) {
    while (parent[c] != c) {
      parent[c] = parent[parent[c]];
      c         = parent[c];
    }
    return c;
  };
  const auto join = [&](uint32_t a, uint32_t b) {
    a                      = find(a);
    b                      = find(b);
    parent[std::max(a, b)] = std::min(a, b);
  };
  absl::flat_hash_map<uint64_t, uint32_t> select_roots;
  absl::flat_hash_map<uint64_t, uint32_t> control_inputs;
  std::vector<uint8_t>                    enable_seen(cn.flag.size(), 0);
  const auto                              walk = [&](uint32_t root, uint32_t component, bool enable_family) {
    cn.work.assign(1, root);
    while (!cn.work.empty()) {
      const auto i = cn.work.back();
      cn.work.pop_back();
      if (!cn.traversable(i) || cn.is_ctrl(cn.owner[i]) || (cn.flag[i] & kLoopBreak) || cn.control_cut(i)
          || (cn.is_mux(i) && cn.mux_data(i))) {
        continue;
      }
      if (member[i]) {
        join(component, member[i]);
        // An enable closure can need data arms of a mux already visited by
        // the select walk. Expand those once, without copying shared nodes.
        if (!enable_family || enable_walked[i]) {
          continue;
        }
      } else {
        member[i] = component;
      }
      if (enable_family) {
        enable_walked[i] = 1;
      }
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
        const auto d = cn.fin_drv[k];
        // Mux data arms are region inputs, except for a direct mux chain.
        // Every admitted mux contributes its own select closure.
        if (enable_family || !cn.is_mux(i) || cn.control_pin(i, cn.fin_pid[k]) || cn.is_mux(d)) {
          if (cn.fin_primary[k]) {
            auto [it, added] = control_inputs.try_emplace(cn.fin_dpid[k], i);
            if (!added && it->second != i) {
              join(component, member[it->second]);
              select_contacts.emplace_back(i, it->second);
              it->second = i;
            }
          }
          cn.work.push_back(d);
        }
      }
    }
  };
  for (auto sink : cn.forward_idx) {
    if ((cn.flag[sink] & kDead) || cn.is_ctrl(cn.owner[sink])) {
      continue;  // a dead mux or register-less cone controls nothing
    }
    if (cn.is_mux(sink) && !cn.mux_data(sink) && cn.traversable(sink)) {
      ++cn.ctrl_roots;
      const auto c = static_cast<uint32_t>(parent.size());
      parent.push_back(c);
      // Use full pin identity: built-in IO pins must not alias one another
      // merely because their master/port representation is shared.
      for (uint32_t k = cn.fin_start[sink]; k < cn.fin_start[sink] + cn.fin_cnt[sink]; ++k) {
        if (cn.control_pin(sink, cn.fin_pid[k])) {
          const uint64_t key = cn.fin_dpid[k];
          auto [it, added]   = select_roots.try_emplace(key, sink);
          if (!added && it->second != sink) {
            join(c, member[it->second]);
            select_contacts.emplace_back(sink, it->second);
          }
        }
      }
      walk(sink, c, false);
    } else if (!cn.is_mux(sink) || cn.mux_data(sink)) {
      for (uint32_t k = cn.fin_start[sink]; k < cn.fin_start[sink] + cn.fin_cnt[sink]; ++k) {
        const auto d = cn.fin_drv[k];
        if (!cn.control_pin(sink, cn.fin_pid[k]) || d >= enable_seen.size() || enable_seen[d]) {
          continue;
        }
        enable_seen[d] = 1;
        ++cn.ctrl_roots;
        if (!cn.traversable(d) || (cn.flag[d] & kLoopBreak) || cn.control_cut(d) || (cn.is_mux(d) && cn.mux_data(d))) {
          ++cn.ctrl_empty;
          continue;
        }
        const auto c = static_cast<uint32_t>(parent.size());
        parent.push_back(c);
        walk(d, c, true);
      }
    }
  }
  if (cn.any_mux_ctrl) {
    // Preserve bit identities across a group's own wiring. Constant shifts
    // and bitwise constant masks between muxes only rewire, tie or invert
    // bits. Cutting them hides correlated bits from ABC (in particular,
    // mux(s, x, x | constant) must not expose x and x|constant as independent
    // region inputs).
    // Admit only wiring whose nonconstant inputs all come from one existing
    // group, and which leads back into that same group. Real data logic and
    // PI-driven data arms remain boundaries; no new groups are joined here.
    auto origin = member;
    for (auto i : cn.forward_idx) {
      if (member[i] || cn.is_infrastructure(cn.owner[i]) || !cn.traversable(i) || (cn.flag[i] & kLoopBreak)) {
        continue;
      }
      const auto op      = static_cast<Ntype_op>(cn.op[i]);
      const bool bitwise = op == Ntype_op::And || op == Ntype_op::Or || op == Ntype_op::Xor || op == Ntype_op::Not;
      const bool wiring = cn.pred[i] == 0
                          && (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask || op == Ntype_op::Concat || op == Ntype_op::Sext
                              || op == Ntype_op::SHL || op == Ntype_op::SRA);
      if (!bitwise && !wiring) {
        continue;
      }
      uint32_t group      = 0;
      uint32_t variables  = 0;
      bool     compatible = true;
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
        if (cn.fin_const[k]) {
          continue;
        }
        ++variables;
        const auto d = cn.fin_drv[k];
        if (d >= origin.size() || !origin[d]) {
          compatible = false;
          break;
        }
        const auto c = find(origin[d]);
        if (group && group != c) {
          compatible = false;
          break;
        }
        group = c;
      }
      if (compatible && (!bitwise || variables == 1)) {
        origin[i] = group;
      }
    }
    for (auto it = cn.forward_idx.rbegin(); it != cn.forward_idx.rend(); ++it) {
      const auto i = *it;
      if (member[i] || !origin[i]) {
        continue;
      }
      const auto c = find(origin[i]);
      for (uint32_t k = cn.fout_start[i]; k < cn.fout_start[i] + cn.fout_cnt[i]; ++k) {
        const auto m = cn.fout[k];
        if (member[m] && find(member[m]) == c) {
          member[i] = c;
          break;
        }
      }
    }
  }
  std::vector<uint64_t> sizes(parent.size(), 0);
  for (auto i : cn.forward_idx) {
    if (member[i]) {
      member[i]        = find(member[i]);
      sizes[member[i]] = graph_util::sat_add(sizes[member[i]], cn.pred[i]);
    }
  }

  // Most groups fit intact. Partition only oversized overlap components,
  // retaining every control node exactly once. Edges represent contact inside
  // a control closure; shared primary select pins add contact without a node.
  // Largest shared producers merge first. A refused union can never fit later
  // because weights only grow, so one sorted pass leaves no fitting contact
  // between different colors. Zero-cost wiring is contact too.
  const uint64_t limit = cn.ctrl_max_gate == 0 ? cn.max_gate
                         : cn.max_gate == 0    ? cn.ctrl_max_gate
                                               : std::min(cn.max_gate, cn.ctrl_max_gate);
  const auto     split = [&](uint32_t i) { return member[i] && limit && sizes[member[i]] > limit; };

  // "Most groups fit intact" is the common case, so the two node-table-sized
  // side arrays below are built ONLY when something actually has to be cut --
  // otherwise every pass.color run pays 12 bytes per node of allocation plus a
  // full initializing pass per def for a union-find nobody queries.
  bool any_split = false;
  for (auto i : cn.forward_idx) {
    if (!member[i]) {
      continue;
    }
    if (cn.ctrl_max_gate && cn.pred[i] > cn.ctrl_max_gate) {
      livehd::diag::err("pass.color", "ctrl-cone-oversize", "unsupported")
          .msg("indivisible control node in '{}' exceeds ctrl_max_gate={} (predicted AIG {})",
               cn.g->get_name(),
               cn.ctrl_max_gate,
               cn.pred[i])
          .fatal();
      return;
    }
    any_split = any_split || split(i);
  }
  std::vector<uint32_t> parts;
  std::vector<uint64_t> weights;
  if (any_split) {
    parts.resize(cn.flag.size());
    weights.resize(cn.flag.size());
    for (auto i : cn.forward_idx) {
      parts[i]   = i;
      weights[i] = cn.pred[i];
    }
  }
  const auto part = [&](uint32_t i) {
    while (parts[i] != i) {
      parts[i] = parts[parts[i]];
      i        = parts[i];
    }
    return i;
  };
  struct Contact {
    uint64_t weight;
    uint32_t a, b;
  };
  std::vector<Contact> contacts;
  for (auto i : cn.forward_idx) {
    if (!split(i)) {
      continue;
    }
    for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
      const auto d = cn.fin_drv[k];
      if (member[d] == member[i]) {
        contacts.push_back({cn.pred[d], std::min(i, d), std::max(i, d)});
      }
    }
  }
  for (auto [a, b] : select_contacts) {
    if (split(a)) {
      contacts.push_back({0, std::min(a, b), std::max(a, b)});
    }
  }
  std::sort(contacts.begin(), contacts.end(), [](const Contact& a, const Contact& b) {
    if (a.weight != b.weight) {
      return a.weight > b.weight;
    }
    return a.a != b.a ? a.a < b.a : a.b < b.b;
  });
  for (auto edge : contacts) {
    auto       a = part(edge.a), b = part(edge.b);
    const auto combined = graph_util::sat_add(weights[a], weights[b]);
    if (a != b && combined <= limit) {
      if (a > b) {
        std::swap(a, b);
      }
      parts[b]   = a;
      weights[a] = combined;
    }
  }

  // Logical component ids and split node ids occupy disjoint ranges. Mint
  // dense colors in forward encounter order, with a single membership per
  // node even when mux and enable closures overlap.
  const auto component_of = [&](uint32_t i) { return split(i) ? static_cast<uint32_t>(parent.size()) + part(i) : member[i]; };
  // The floor is about the color that is actually EMITTED, so after a split it
  // is the part's weight -- reading the whole overlap component's size would
  // emit ten 3k control colors under a 5k floor just because they arrived as
  // one 30k component.
  const auto emitted_size = [&](uint32_t i) { return split(i) ? weights[part(i)] : sizes[member[i]]; };
  std::vector<uint32_t> colors(parent.size() + parts.size(), 0);
  std::vector<uint8_t>  has_mux(colors.size(), 0);
  std::vector<uint32_t> nodes(colors.size(), 0);
  for (auto i : cn.forward_idx) {
    if (member[i]) {
      has_mux[component_of(i)] = has_mux[component_of(i)] || cn.is_mux(i);
      ++nodes[component_of(i)];
    }
  }
  // A SMALL control group -- under min_nodes AND light (see small_limit) -- is
  // not worth a region of its own: like one under ctrl_min_gate it stays
  // unowned, so the data walks claim it.
  std::vector<uint8_t> dropped(colors.size(), 0);
  for (auto i : cn.forward_idx) {
    if (!member[i] || emitted_size(i) < cn.ctrl_min_gate) {
      continue;
    }
    if (nodes[component_of(i)] < cn.min_nodes && emitted_size(i) <= cn.small_limit()) {
      if (!dropped[component_of(i)]) {
        dropped[component_of(i)] = 1;
        ++cn.st.ctrl_small;
      }
      continue;
    }
    const auto component = component_of(i);
    if (!colors[component]) {
      colors[component] = cn.begin_root(0);
      ++cn.ctrl_count;
      ++(has_mux[component] ? cn.ctrl_mux_groups : cn.ctrl_enable_groups);
      cn.ctrl_largest = std::max(cn.ctrl_largest, emitted_size(i));
    }
    const auto c       = colors[component];
    cn.ctrl_member[i]  = c;
    cn.flag[i]        &= ~kArithCut;
    cn.owner[i]        = c;
    ++cn.ctrl_nodes;
    cn.ctrl_pred = graph_util::sat_add(cn.ctrl_pred, cn.pred[i]);
  }
}

void collect_memory_roots(Cones& cn) {
  if (!cn.memory_color_first) {
    return;
  }
  // Identical driver-pin bundles share one cone. Distinct primary inputs do
  // not alias just because both cones contain no combinational gates.
  std::map<std::vector<uint64_t>, uint32_t> identical;
  for (auto i : cn.forward_idx) {
    if (!cn.memory_node[i] || !cn.traversable(i)) {
      continue;
    }
    std::vector<uint64_t> signature;
    for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
      if (cn.memory_data_pin(i, cn.fin_pid[k])) {
        signature.push_back(cn.fin_dpid[k]);
      }
    }
    std::sort(signature.begin(), signature.end());
    signature.erase(std::unique(signature.begin(), signature.end()), signature.end());
    if (!signature.empty()) {
      if (const auto it = identical.find(signature); it != identical.end()) {
        cn.owner[i] = it->second;
        continue;
      }
    }
    const auto c = cn.begin_root(0);
    cn.owner[i]  = c;
    cn.memory_colors.push_back(c);
    ++cn.st.r_mem;
    if (!signature.empty()) {
      identical.emplace(std::move(signature), c);
    }
    for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
      if (cn.memory_data_pin(i, cn.fin_pid[k])) {
        cn.push_seed(cn.fin_drv[k]);
      }
    }
  }
  cn.memory_last = static_cast<uint32_t>(cn.root_start.size());
}

void collect_roots(Cones& cn) {
  const auto stride = static_cast<uint32_t>(Ntype::Memory_port_stride);

  for (uint32_t i : cn.forward_idx) {
    if (!cn.traversable(i) || cn.is_ctrl(cn.owner[i]) || (cn.memory_color_first && cn.memory_node[i])) {
      continue;
    }
    // An arithmetic cut owns its color OUTRIGHT and is pre-owned before any walk
    // runs, so every cone that reaches it records contact overlap instead of
    // claiming it. Its own cone is its operand logic, and its budget starts
    // already charged with its own (large) score.
    if ((cn.flag[i] & kArithCut) != 0) {
      const uint32_t c = cn.begin_root(cn.pred[i]);
      ++cn.st.r_cut;
      cn.owner[i] = c;
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
        cn.push_seed(cn.fin_drv[k]);
      }
      continue;
    }
    if ((cn.flag[i] & kLoopBreak) == 0) {
      continue;
    }

    const auto op = static_cast<Ntype_op>(cn.op[i]);
    if (op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Fflop) {
      // `din` seeds one color and `enable` a SEPARATE one: welding a stage's
      // data cone to the stall cone that gates it is exactly what made the
      // forward algorithm put 99.4% of a flat dino in one region. Clock, reset,
      // async and initial never seed and are never colored through the flop --
      // their driver logic is picked up by the leftover sweep.
      //
      // ONE din root for the whole node regardless of Q width: v1 is
      // node-granular, and an LGraph node cannot carry more than one color.
      const uint32_t cdin = cn.begin_root(0);
      ++cn.st.r_din;
      cn.din_color[i] = cdin;
      uint32_t en_drv = 0;
      bool     has_en = false;
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
        if (cn.fin_pid[k] == kPidDin) {
          cn.push_seed(cn.fin_drv[k]);
        } else if (cn.fin_pid[k] == kPidEnable) {  // Fflop has no enable pin, so this never fires for one
          en_drv = cn.fin_drv[k];
          has_en = true;
        }
      }
      if (has_en && !cn.ctrl_cones) {
        cn.begin_root(0);
        ++cn.st.r_en;
        cn.push_seed(en_drv);
      }
      continue;
    }

    if (op == Ntype_op::Memory) {
      // The Memory node itself is ONE hard-stop node with ONE anchor color; the
      // per-port roots describe the logic AROUND it. Ports are decoded from the
      // Memory_port_stride blocks: port p's addr/din/enable sit at raw pids
      // p*stride + {0,3,4}. The comptime pins (bits/size/rdport/fwd/...) and the
      // clock never participate.
      const uint32_t anchor = cn.begin_root(0);
      ++cn.st.r_mem;
      cn.owner[i] = anchor;

      // Ascending raw port index, so ids are a function of the cell layout.
      std::vector<uint32_t> ports;
      bool                  whole_array = false;
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
        const uint32_t off = cn.fin_pid[k] % stride;
        if (is_mem_whole_array_off(off)) {  // update / update_enable: the whole-array write
          whole_array = true;
          continue;
        }
        if (is_mem_port_off(off)) {  // addr / din / enable
          ports.emplace_back(cn.fin_pid[k] / stride);
        }
      }
      std::sort(ports.begin(), ports.end());
      ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
      for (uint32_t p : ports) {
        cn.begin_root(0);
        ++cn.st.r_mem;
        for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
          const uint32_t off = cn.fin_pid[k] % stride;
          if (cn.fin_pid[k] / stride == p && is_mem_port_off(off) && (!cn.ctrl_cones || !cn.is_ctrl(cn.owner[cn.fin_drv[k]]))) {
            cn.push_seed(cn.fin_drv[k]);
          }
        }
      }
      if (whole_array) {
        cn.begin_root(0);
        ++cn.st.r_mem;
        for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
          const uint32_t off = cn.fin_pid[k] % stride;
          if (is_mem_whole_array_off(off) && (!cn.ctrl_cones || !cn.is_ctrl(cn.owner[cn.fin_drv[k]]))) {
            cn.push_seed(cn.fin_drv[k]);
          }
        }
      }
      continue;
    }

    // A STATEFUL Sub (is_loop_break after the set_subnode re-stamp): one anchor
    // color for the instance node, one root over its inputs. A COMBINATIONAL Sub
    // is not a loop break at all -- it is an ordinary 0-score pass-through node
    // every walk continues through, since its logic is weighed inside its own
    // def's cones.
    //
    // Every input driver seeds, clock included: a Sub's sink names come from the
    // child's GraphIO and there is no reliable clock predicate over them, while
    // a real clock driver is a graph input (not traversable) or a Clock_cell
    // whose small cone belongs with the instance anyway.
    const uint32_t anchor = cn.begin_root(0);
    ++cn.st.r_sub;
    cn.owner[i] = anchor;
    cn.begin_root(0);
    ++cn.st.r_sub;
    for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
      cn.push_seed(cn.fin_drv[k]);
    }
  }

  // Graph outputs, ascending port id. They overlap and merge exactly like
  // register cones; without them, output-only glue would reach the totality
  // fallback as a pile of one-node colors.
  std::vector<std::pair<uint32_t, uint32_t>> outs;               // (port id, driver idx)
  for (auto sink : cn.g->get_output_node().inp_sorted_pins()) {  // read-only
    for (const auto& drv : sink.get_driver_pins()) {
      outs.emplace_back(static_cast<uint32_t>(sink.get_port_id()), idx_of(drv.get_master_node()));
    }
  }
  std::sort(outs.begin(), outs.end());
  for (const auto& [pid, drv] : outs) {
    (void)pid;
    cn.begin_root(0);
    ++cn.st.r_out;
    cn.push_seed(drv);
  }
}

// ---------------------------------------------------------------------------
// A4 -- root placement and totality
// ---------------------------------------------------------------------------
void place_state_and_sweep(Cones& cn) {
  // "The stage is the logic plus the register it writes": a register joins the
  // color of its din cone when that cone is an ordinary owned node. A register
  // fed by a primary input, by another register or by an arithmetic cut is a
  // one-node color of its own (ruling 4: no floor, nothing is added to it).
  std::vector<uint64_t> color_weight(cn.root_start.size() + 1, 0);
  for (uint32_t i : cn.forward_idx) {
    if (cn.owner[i]) {
      color_weight[cn.owner[i]] = graph_util::sat_add(color_weight[cn.owner[i]], cn.pred[i]);
    }
  }
  for (uint32_t i : cn.forward_idx) {
    if (!cn.traversable(i) || cn.owner[i] != 0) {
      continue;
    }
    auto it = cn.din_color.find(i);
    if (it == cn.din_color.end()) {
      continue;  // not a register (memories and stateful subs are anchored already)
    }
    uint32_t placed = it->second;
    for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
      if (cn.fin_pid[k] != kPidDin) {
        continue;
      }
      const uint32_t d = cn.fin_drv[k];
      // "Owned NON-CUT node" in both senses of cut. A register fed by another
      // register, a memory, a stateful instance or an arithmetic cut is a
      // one-node color of its own -- joining it would weld two pipeline stages
      // through the very boundary the algorithm exists to place, and forward
      // order means whether the upstream register happened to be placed first
      // would decide it.
      if (cn.traversable(d) && cn.owner[d] != 0 && !cn.is_ctrl(cn.owner[d]) && (cn.flag[d] & (kArithCut | kLoopBreak)) == 0) {
        placed = cn.owner[d];
      }
      break;
    }
    if (cn.max_gate && graph_util::sat_add(color_weight[placed], cn.pred[i]) > cn.max_gate && color_weight[placed]) {
      placed = cn.begin_root(0);
      color_weight.resize(cn.root_start.size() + 1, 0);
    }
    cn.owner[i]          = placed;
    color_weight[placed] = graph_util::sat_add(color_weight[placed], cn.pred[i]);
  }

  // Leftover sweep: root every still-unowned node that no longer has an
  // uncolored consumer -- a SINK of the uncolored subgraph (reset/clock glue,
  // output glue nobody reached, dead logic). Rooting at the sinks and walking
  // backward keeps those leftovers in cones rather than in singletons.
  for (uint32_t i : cn.forward_idx) {
    if (!cn.traversable(i) || cn.owner[i] != 0 || cn.has_unowned_consumer(i)) {
      continue;
    }
    const uint32_t c = cn.begin_root(0);
    ++cn.st.r_sweep;
    cn.push_seed(i);
    cn.walk_root(c);
  }

  // Totality fallback. An isolated combinational cycle has no sink -- every
  // member has an unowned consumer -- so it is invisible to the sweep above.
  // pass.partition warns and pass.analyze flags a node left at NO_COLOR, so
  // finish the job in forward order.
  for (uint32_t i : cn.forward_idx) {
    if (!cn.traversable(i) || cn.owner[i] != 0) {
      continue;
    }
    const uint32_t c = cn.begin_root(0);
    ++cn.st.r_sweep;
    cn.push_seed(i);
    cn.walk_root(c);
  }
}

// ---------------------------------------------------------------------------
// A5 -- merge, most-overlapping pair first
// ---------------------------------------------------------------------------
//
// Sound because ownership is DISJOINT: size(A u B) = size(A) + size(B), and
// overlaps fold additively too (overlap(A u B, C) = overlap(A,C) + overlap(B,C)).
// That additivity plus "weights only grow" is what makes a refused pair refused
// forever, and therefore what makes a single pass over a priority queue a
// fixpoint rather than an approximation.
struct Heap_entry {
  uint64_t ov;
  uint32_t a, b;  // region ids, a < b
  uint32_t ver;
};

struct Heap_cmp {
  bool operator()(const Heap_entry& x, const Heap_entry& y) const {
    if (x.ov != y.ov) {
      return x.ov < y.ov;  // largest overlap first
    }
    if (x.a != y.a) {
      return x.a > y.a;  // ties: smallest id first, so the order is total
    }
    return x.b > y.b;
  }
};

// ---------------------------------------------------------------------------
// Phase 2 -- FORWARD merge across the register (the `forward` option)
// ---------------------------------------------------------------------------
//
// Runs AFTER the backward overlap merge, never before. That order is the whole
// point: the backward cones are what ABC optimizes, so they get first claim on
// the budget, and forward merging spends only what is left. Reversed, a greedy
// forward pass would eat the budget and the shared sub-cones the backward phase
// exists to fuse would stay split.
//
// It also lands exactly where it is needed. The backward phase only merges
// pairs that CONTACT -- a recorded pair, whose weight may be zero when the two
// cones share only wiring -- so a color that touches nothing never grows there,
// and that is precisely the singleton tail: a register fed by a primary input
// or by another register seeds a root whose walk claims nothing, so it has no
// pair-map entry at all and ends up a one-node color.
//
// There is no overlap to rank by here, so candidates are ordered by SMALLEST
// COMBINED SIZE -- the exact dual of the backward phase's largest-overlap-first
// heap. Merging keeps going as long as something still fits, so a chain of
// stages packs until `max_gate` stops it.
//
// CAVEAT worth measuring: a plain shift-register flop predicts ZERO AIG
// (predict_abc_size charges a register only for folded enable/reset muxes), so
// for such a chain the cap never binds and the whole chain fuses into one
// weightless color. `fwd_max_chain` reports it.
// Strongly connected components of a small dense digraph (iterative Tarjan;
// the color graph of a flat CPU is thousands of vertices deep). comp[v] is a
// component id; two vertices share one iff each reaches the other.
[[nodiscard]] std::vector<uint32_t> strong_components(const std::vector<std::vector<uint32_t>>& succ) {
  const uint32_t                             k = static_cast<uint32_t>(succ.size());
  std::vector<uint32_t>                      index(k, UINT32_MAX), low(k, 0), comp(k, UINT32_MAX);
  std::vector<uint8_t>                       on_stack(k, 0);
  std::vector<uint32_t>                      stack;
  std::vector<std::pair<uint32_t, uint32_t>> call;  // (vertex, next successor)
  uint32_t                                   next = 0, n_comp = 0;
  for (uint32_t root = 0; root < k; ++root) {
    if (index[root] != UINT32_MAX) {
      continue;
    }
    call.emplace_back(root, 0);
    while (!call.empty()) {
      const uint32_t v  = call.back().first;
      const uint32_t at = call.back().second;
      if (at == 0) {
        index[v] = low[v] = next++;
        stack.emplace_back(v);
        on_stack[v] = 1;
      }
      if (at < succ[v].size()) {
        ++call.back().second;
        const uint32_t w = succ[v][at];
        if (index[w] == UINT32_MAX) {
          call.emplace_back(w, 0);
        } else if (on_stack[w]) {
          low[v] = std::min(low[v], index[w]);
        }
        continue;
      }
      call.pop_back();
      if (!call.empty()) {
        low[call.back().first] = std::min(low[call.back().first], low[v]);
      }
      if (low[v] != index[v]) {
        continue;
      }
      for (;;) {
        const uint32_t w = stack.back();
        stack.pop_back();
        on_stack[w] = 0;
        comp[w]     = n_comp;
        if (w == v) {
          break;
        }
      }
      ++n_comp;
    }
  }
  return comp;
}

// Which color feeds which, by Region_graph root, kept current across merges.
// Only what the soft cap asks of it: fold one color into another, and tell
// whether a merge would close a cycle.
struct Color_deps {
  std::vector<absl::flat_hash_set<int>> succ;
  std::vector<uint32_t>                 seen;
  uint32_t                              epoch = 0;
  std::vector<int>                      work;

  void fold(int survivor, int dissolved) {
    for (int t : succ[dissolved]) {
      succ[survivor].insert(t);
    }
    absl::flat_hash_set<int>().swap(succ[dissolved]);
  }

  // A path from `from` to `to` through at least one other color. Merging the
  // two would then leave that color both fed by and feeding the union. `find`
  // resolves a stored id to its live color (ids go stale as colors fold).
  template <typename Find>
  [[nodiscard]] bool closes_cycle(Find&& find, int a, int b) {
    return path_around(find, a, b) || path_around(find, b, a);
  }
  template <typename Find>
  [[nodiscard]] bool path_around(Find&& find, int from, int to) {
    ++epoch;
    work.clear();
    seen[from] = epoch;
    for (int t : succ[from]) {
      const int r = find(t);
      if (r != from && r != to && seen[r] != epoch) {
        seen[r] = epoch;
        work.emplace_back(r);
      }
    }
    while (!work.empty()) {
      const int v = work.back();
      work.pop_back();
      for (int t : succ[v]) {
        const int r = find(t);
        if (r == to) {
          return true;
        }
        if (seen[r] != epoch) {
          seen[r] = epoch;
          work.emplace_back(r);
        }
      }
    }
    return false;
  }
};

void merge_forward(Cones& cn, Region_graph& rg, Int_union_find& cuf, Color_deps* deps) {
  struct Cand {
    uint64_t key;  // combined predicted size if this candidate fires
    uint32_t reg;  // the register node index
    int      tgt;  // pair mode: the one consumer color; all mode: -1
  };
  struct Cmp {
    bool operator()(const Cand& x, const Cand& y) const {
      if (x.key != y.key) {
        return x.key > y.key;  // SMALLEST combined size first
      }
      if (x.reg != y.reg) {
        return x.reg > y.reg;  // deterministic: forward-order register, then color
      }
      return x.tgt > y.tgt;
    }
  };

  // The qualifying Q-fanout colors of `reg`, resolved to live regions and with
  // the register's own color removed. Recomputed on every pop: merges move ids.
  const auto targets = [&](uint32_t reg, std::vector<int>& out) {
    out.clear();
    if (cn.is_memory_color(static_cast<uint32_t>(cuf.find(static_cast<int>(cn.owner[reg]))))) {
      return;  // memory groups grow only in the round-robin stage
    }
    const int self = rg.find(static_cast<int>(cn.owner[reg]) - 1);
    for (uint32_t k = cn.fout_start[reg]; k < cn.fout_start[reg] + cn.fout_cnt[reg]; ++k) {
      const uint32_t m = cn.fout[k];
      if (!cn.traversable(m) || cn.owner[m] == 0 || cn.is_ctrl(cn.owner[m]) || !cn.forward_edge_ok(reg, m)) {
        continue;
      }
      const int c = rg.find(static_cast<int>(cn.owner[m]) - 1);
      if (cn.is_memory_color(static_cast<uint32_t>(cuf.find(static_cast<int>(cn.owner[m]))))) {
        continue;
      }
      if (!cn.same_tier(static_cast<uint32_t>(cuf.find(static_cast<int>(cn.owner[reg]))),
                        static_cast<uint32_t>(cuf.find(static_cast<int>(cn.owner[m]))))) {
        continue;
      }
      if (c != self && std::find(out.begin(), out.end(), c) == out.end()) {
        out.emplace_back(c);
      }
    }
    std::sort(out.begin(), out.end());
  };

  // SATURATING, exactly like Region_graph::merge and the backward phase's cap
  // test: a vertex weight can already be the clamped uint64 max (a
  // predict_abc_size overflow), and a plain `+` would wrap it back to a SMALL
  // number -- `key > max_gate` would then ADMIT the monster region the clamp
  // exists to keep out.
  const auto combined = [&](uint32_t reg, const std::vector<int>& tg) {
    uint64_t w = rg.weight(rg.find(static_cast<int>(cn.owner[reg]) - 1));
    for (int c : tg) {
      w = graph_util::sat_add(w, rg.weight(c));
    }
    return w;
  };
  const auto pair_cost = [&](uint32_t reg, int c) {
    return graph_util::sat_add(rg.weight(rg.find(static_cast<int>(cn.owner[reg]) - 1)), rg.weight(c));
  };

  std::priority_queue<Cand, std::vector<Cand>, Cmp> heap;
  std::vector<int>                                  tg;
  for (uint32_t i : cn.forward_idx) {
    if (!cn.traversable(i) || cn.owner[i] == 0 || !cn.is_register(i)) {
      continue;
    }
    targets(i, tg);
    if (tg.empty()) {
      continue;
    }
    if (cn.forward == Forward_mode::all) {
      heap.push({combined(i, tg), i, -1});
    } else {
      for (int c : tg) {
        heap.push({pair_cost(i, c), i, c});
      }
    }
  }

  absl::flat_hash_map<int, uint64_t> chain;  // forward merges folded into each live color
  while (!heap.empty()) {
    const Cand e = heap.top();
    heap.pop();
    if (!cn.traversable(e.reg) || cn.owner[e.reg] == 0) {
      continue;
    }
    const int self = rg.find(static_cast<int>(cn.owner[e.reg]) - 1);

    // Rebuild the candidate against the CURRENT colors. Lazy re-keying: if a
    // merge elsewhere changed what this one would cost, push it back with the
    // new key instead of acting on a stale order. Weights only grow and are
    // bounded by max_gate, so this terminates.
    std::vector<int> now;
    uint64_t         key = 0;
    if (e.tgt < 0) {
      targets(e.reg, now);
      if (now.empty()) {
        continue;
      }
      key = combined(e.reg, now);
    } else {
      const int t = rg.find(e.tgt);
      if (t == self || !rg.alive(t)) {
        continue;
      }
      targets(e.reg, now);
      if (std::find(now.begin(), now.end(), t) == now.end()) {
        continue;  // no longer a qualifying neighbour
      }
      now.assign(1, t);
      key = graph_util::sat_add(rg.weight(self), rg.weight(t));
    }
    if (key != e.key) {
      heap.push({key, e.reg, e.tgt});
      continue;
    }
    if (cn.max_gate != 0 && key > cn.max_gate) {
      ++cn.st.fwd_refused;
      continue;  // sizes only grow: this candidate can never fit later
    }

    int  survivor   = self;
    bool folded_any = false;
    for (int t : now) {
      const int tt = rg.find(t);
      if (tt == survivor) {
        continue;  // an earlier target in this same candidate already absorbed it
      }
      if (deps != nullptr && deps->closes_cycle([&](int c) { return rg.find(c); }, survivor, tt)) {
        ++cn.st.cyc_refused;
        continue;  // a third color sits between the register's cone and this consumer
      }
      const int      a      = survivor;  // capture BEFORE merge: rg.merge picks the survivor
      // Two LOOKUPS, never two `operator[]`s inside one expression: `chain[a]`
      // and `chain[tt]` both INSERT, the operands of `+` are unsequenced, and a
      // rehash from the second call dangles the reference the first returned.
      const auto     ia     = chain.find(a);
      const auto     itt    = chain.find(tt);
      const uint64_t folded = (ia == chain.end() ? 0 : ia->second) + (itt == chain.end() ? 0 : itt->second) + 1;
      chain.erase(a);
      chain.erase(tt);
      const int gone = rg.dissolved_side(a, tt);
      survivor       = rg.merge(a, tt);
      if (deps != nullptr) {
        deps->fold(survivor, gone);
      }
      chain[survivor] = folded;
      folded_any      = true;
      cuf.merge(a + 1, tt + 1);  // union the two ORIGINAL cone-id classes
      ++cn.st.fwd_merges;
      cn.st.fwd_max_chain = std::max(cn.st.fwd_max_chain, folded);
    }
    // The register's color grew, so every candidate touching it is now stale;
    // lazy re-keying above catches them when they surface. A candidate that
    // folded nothing (every target would have closed a cycle) is spent: its
    // colors can only grow more entangled, never less.
    if (!folded_any) {
      continue;
    }
    targets(e.reg, now);
    if (!now.empty()) {
      if (cn.forward == Forward_mode::all) {
        heap.push({combined(e.reg, now), e.reg, -1});
      } else {
        for (int c : now) {
          heap.push({pair_cost(e.reg, c), e.reg, c});
        }
      }
    }
  }
}

// The joins the soft cap owes BEFORE any size-capped merge: a cut that would
// cost efficiency is not a cut, whatever the union weighs.
//
//   deep   the cut sits mid-way on a deep register-to-register path. Each side
//          is mapped against the whole delay target, so a path that crosses is
//          granted the target once per region; and the mapper restructures
//          neither side across the net. A cut next to a register (one side
//          shallow) or on a short path costs nothing and stays a candidate.
//   cycle  the two colors feed each other. Raw cones do so only around a
//          word-level loop; the deep joins above add more.
void join_required(Cones& cn, Region_graph& rg, Int_union_find& cuf, Color_deps& deps) {
  const uint32_t n_colors = static_cast<uint32_t>(rg.size());
  const auto     data     = [&](uint32_t i) {
    return cn.traversable(i) && cn.owner[i] != 0 && !cn.is_ctrl(cn.owner[i])
           && !cn.is_memory_color(static_cast<uint32_t>(cuf.find(static_cast<int>(cn.owner[i]))));
  };
  const auto join = [&](int a, int b) {
    const int ra = rg.find(a);
    const int rb = rg.find(b);
    if (ra == rb) {
      return false;
    }
    const int d = rg.dissolved_side(ra, rb);
    const int s = rg.merge(ra, rb);
    cuf.merge(a + 1, b + 1);
    deps.fold(s, d);
    ++cn.st.merges;
    return true;
  };

  deps.succ.assign(n_colors, {});
  deps.seen.assign(n_colors, 0);
  for (uint32_t i : cn.forward_idx) {
    if (!data(i)) {
      continue;
    }
    for (uint32_t e = cn.fin_start[i]; e < cn.fin_start[i] + cn.fin_cnt[i]; ++e) {
      const uint32_t d = cn.fin_drv[e];
      if (data(d) && (cn.flag[d] & kLoopBreak) == 0 && cn.owner[d] != cn.owner[i]) {
        deps.succ[cn.owner[d] - 1].insert(static_cast<int>(cn.owner[i]) - 1);
      }
    }
  }

  // Depth in predicted levels: arr = deepest path from a register (or input)
  // up to and including the node, req = deepest path from the node to a
  // register (or output), the node included. forward_idx is a topological
  // schedule; a word-level loop only makes the estimate a little shallow.
  {
    auto&    arr     = cn.arr;
    auto&    req     = cn.req;
    uint32_t deepest = 0;
    arr.assign(cn.owner.size(), 0);
    req.assign(cn.owner.size(), 0);
    for (uint32_t i : cn.forward_idx) {
      if (!cn.traversable(i) || (cn.flag[i] & kLoopBreak) != 0) {
        continue;
      }
      uint32_t in = 0;
      for (uint32_t e = cn.fin_start[i]; e < cn.fin_start[i] + cn.fin_cnt[i]; ++e) {
        const uint32_t d = cn.fin_drv[e];
        if (cn.traversable(d) && (cn.flag[d] & kLoopBreak) == 0) {
          in = std::max(in, arr[d]);
        }
      }
      arr[i]  = in + cn.lvl[i];
      deepest = std::max(deepest, arr[i]);
    }
    for (auto it = cn.forward_idx.rbegin(); it != cn.forward_idx.rend(); ++it) {
      const uint32_t i = *it;
      if (!cn.traversable(i) || (cn.flag[i] & kLoopBreak) != 0) {
        continue;
      }
      uint32_t out = 0;
      for (uint32_t k = cn.fout_start[i]; k < cn.fout_start[i] + cn.fout_cnt[i]; ++k) {
        const uint32_t m = cn.fout[k];
        if (cn.traversable(m) && (cn.flag[m] & kLoopBreak) == 0) {
          out = std::max(out, req[m]);
        }
      }
      req[i] = out + cn.lvl[i];
    }
    cn.st.max_levels    = deepest;
    cn.deepest          = deepest;
    const uint64_t path = (static_cast<uint64_t>(deepest) * cn.deep_path + 99) / 100;
    const uint64_t side = std::max<uint64_t>(1, (static_cast<uint64_t>(deepest) * cn.deep_side + 99) / 100);
    for (uint32_t i : cn.forward_idx) {
      if (cn.deep_path == 0 || !data(i) || (cn.flag[i] & kLoopBreak) != 0 || req[i] < side) {
        continue;
      }
      for (uint32_t e = cn.fin_start[i]; e < cn.fin_start[i] + cn.fin_cnt[i]; ++e) {
        const uint32_t d = cn.fin_drv[e];
        if (!data(d) || (cn.flag[d] & kLoopBreak) != 0 || cn.owner[d] == cn.owner[i]) {
          continue;
        }
        if (arr[d] >= side && static_cast<uint64_t>(arr[d]) + req[i] >= path
            && join(static_cast<int>(cn.owner[d]) - 1, static_cast<int>(cn.owner[i]) - 1)) {
          ++cn.st.deep_joined;
        }
      }
    }
  }

  // Whatever now feeds itself is one color.
  std::vector<uint32_t> dense(n_colors, UINT32_MAX);
  std::vector<int>      root_of;
  for (uint32_t c = 0; c < n_colors; ++c) {
    if (rg.alive(static_cast<int>(c)) && rg.find(static_cast<int>(c)) == static_cast<int>(c)) {
      dense[c] = static_cast<uint32_t>(root_of.size());
      root_of.emplace_back(static_cast<int>(c));
    }
  }
  std::vector<std::vector<uint32_t>> succ(root_of.size());
  for (uint32_t v = 0; v < root_of.size(); ++v) {
    for (int t : deps.succ[root_of[v]]) {
      const int r = rg.find(t);
      if (r != root_of[v] && dense[r] != UINT32_MAX) {
        succ[v].emplace_back(dense[r]);
      }
    }
    std::sort(succ[v].begin(), succ[v].end());
    succ[v].erase(std::unique(succ[v].begin(), succ[v].end()), succ[v].end());
  }
  const auto            comp = strong_components(succ);
  std::vector<uint32_t> head(root_of.size(), UINT32_MAX);
  for (uint32_t v = 0; v < root_of.size(); ++v) {
    auto& h = head[comp[v]];
    if (h == UINT32_MAX) {
      h = v;
    } else if (join(root_of[h], root_of[v])) {
      ++cn.st.pre_joined;
    }
  }
}

void merge_colors(Cones& cn, uint32_t n_colors, Int_union_find& cuf) {
  // 0 means RAW cones -- no walk budget and NO merge, backward or forward. Both
  // phases size their result against `max_gate`, so without it there is nothing
  // to merge under; this is the documented debugging escape hatch (Color_opts),
  // and pass.color warns when `forward` was asked for anyway.
  if ((cn.max_gate == 0 && !cn.flop_to_flop) || n_colors == 0) {
    return;
  }

  std::vector<uint64_t> weight(n_colors, 0);
  for (uint32_t i = 0; i < cn.owner.size(); ++i) {
    if (cn.owner[i] != 0) {
      auto& w = weight[cn.owner[i] - 1];
      w       = graph_util::sat_add(w, cn.pred[i]);
    }
  }
  std::vector<absl::flat_hash_map<int, uint64_t>> adj(n_colors);
  for (const auto& [key, ov] : cn.pair_w) {
    const int a = static_cast<int>(key >> 32) - 1;
    const int b = static_cast<int>(key & 0xffffffffU) - 1;
    adj[a][b]   = ov;
    adj[b][a]   = ov;
  }
  Region_graph rg(std::move(weight), {}, std::move(adj));
  Color_deps   deps;
  if (cn.convex) {
    join_required(cn, rg, cuf, deps);
  }

  if (cn.memory_color_first) {
    std::vector<uint64_t> served(n_colors, 0);
    bool                  changed = true;
    while (changed) {
      changed = false;
      ++cn.st.memory_rounds;
      cn.st.memory_merges_per_round.push_back(0);
      for (auto root : cn.memory_colors) {
        const int a = rg.find(static_cast<int>(root) - 1);
        if (served[a] == cn.st.memory_rounds) {
          continue;
        }
        served[a]        = cn.st.memory_rounds;
        int      best    = -1;
        uint64_t overlap = 0, best_size = 0;
        for (const auto& [b, ov] : rg.neighbours(a)) {
          if (!ov || served[b] == cn.st.memory_rounds) {
            continue;  // no shared AIG, or that memory group already had its turn
          }
          const auto size = graph_util::sat_add(rg.weight(a), rg.weight(b));
          if ((!cn.flop_to_flop && size > cn.max_gate) || cn.is_ctrl(static_cast<uint32_t>(cuf.find(b + 1)))) {
            continue;
          }
          if (best < 0 || ov > overlap || (ov == overlap && std::pair(size, b) < std::pair(best_size, best))) {
            best      = b;
            overlap   = ov;
            best_size = size;
          }
        }
        if (best < 0) {
          continue;
        }
        const auto survivor = rg.merge(a, best);
        cuf.merge(a + 1, best + 1);
        served[survivor] = cn.st.memory_rounds;
        ++cn.st.merges;
        ++cn.st.memory_merges;
        ++cn.st.memory_merges_per_round.back();
        changed = true;
      }
    }
  }

  std::priority_queue<Heap_entry, std::vector<Heap_entry>, Heap_cmp> heap;
  absl::flat_hash_map<uint64_t, uint32_t>                            ver;
  const auto pair_key = [](uint32_t a, uint32_t b) { return (static_cast<uint64_t>(a) << 32) | b; };
  if (cn.memory_color_first || cn.convex) {
    // The required joins and the memory rounds already folded colors: seed
    // from what is left, not from the raw pair map.
    for (uint32_t a = 0; a < n_colors; ++a) {
      if (!rg.alive(a) || rg.find(static_cast<int>(a)) != static_cast<int>(a)
          || cn.is_memory_color(static_cast<uint32_t>(cuf.find(a + 1)))) {
        continue;
      }
      for (const auto& [b, ov] : rg.neighbours(a)) {
        if (a < static_cast<uint32_t>(b) && !cn.is_memory_color(static_cast<uint32_t>(cuf.find(b + 1)))) {
          heap.push({ov, a, static_cast<uint32_t>(b), 0});
        }
      }
    }
  } else {
    for (const auto& [key, ov] : cn.pair_w) {
      const uint32_t a = static_cast<uint32_t>(key >> 32) - 1;
      const uint32_t b = static_cast<uint32_t>(key & 0xffffffffU) - 1;
      heap.push({ov, a, b, 0});
    }
  }

  std::vector<int> touched;
  while (!heap.empty()) {
    const Heap_entry e = heap.top();
    heap.pop();
    // Lazy invalidation: an entry is valid iff BOTH ids are still live roots and
    // its stored version matches. A merge re-pushes only the pairs whose overlap
    // it changed; a survivor's untouched pairs stay valid even though its size
    // grew, because the size test happens here, at pop time.
    if (rg.find(static_cast<int>(e.a)) != static_cast<int>(e.a) || rg.find(static_cast<int>(e.b)) != static_cast<int>(e.b)) {
      continue;
    }
    if (auto it = ver.find(pair_key(e.a, e.b)); (it == ver.end() ? 0U : it->second) != e.ver) {
      continue;
    }
    const int a = static_cast<int>(e.a);
    const int b = static_cast<int>(e.b);
    if (cn.is_memory_color(static_cast<uint32_t>(cuf.find(a + 1))) || cn.is_memory_color(static_cast<uint32_t>(cuf.find(b + 1)))) {
      continue;
    }
    if (!cn.same_tier(static_cast<uint32_t>(cuf.find(a + 1)), static_cast<uint32_t>(cuf.find(b + 1)))) {
      ++cn.st.refused;
      continue;
    }
    if (!cn.flop_to_flop && graph_util::sat_add(rg.weight(a), rg.weight(b)) > cn.max_gate) {
      // Discard for good. Sizes only ever grow, so this pair can never fit
      // later; re-pushing it after an unrelated merge would only re-refuse it.
      ++cn.st.refused;
      continue;
    }
    if (cn.convex && deps.closes_cycle([&](int c) { return rg.find(c); }, a, b)) {
      // A third color sits between the two: the union would feed it and be fed
      // by it. Not a pair the cap may fold on its own.
      ++cn.st.cyc_refused;
      continue;
    }

    // Snapshot exactly what the merge is about to rewrite -- the DISSOLVED
    // side's adjacency. Snapshotting both sides instead would cost the hub's
    // degree on every merge into a reset/flush cone.
    const int d = rg.dissolved_side(a, b);
    touched.clear();
    touched.reserve(rg.neighbours(d).size());
    for (const auto& [nb, w] : rg.neighbours(d)) {
      (void)w;
      touched.emplace_back(nb);
    }

    const int s = rg.merge(a, b);
    cuf.merge(a + 1, b + 1);  // union the two ORIGINAL cone-id classes
    ++cn.st.merges;
    if (cn.convex) {
      deps.fold(s, d);
    }

    for (int nb_raw : touched) {
      const int nb = rg.find(nb_raw);
      if (nb == s || !rg.alive(nb)) {
        continue;
      }
      auto it = rg.neighbours(s).find(nb);
      if (it == rg.neighbours(s).end()) {
        continue;
      }
      const uint32_t lo = static_cast<uint32_t>(std::min(s, nb));
      const uint32_t hi = static_cast<uint32_t>(std::max(s, nb));
      const uint32_t v  = ++ver[pair_key(lo, hi)];
      heap.push({it->second, lo, hi, v});
    }
  }

  // Phase 2: only now, on whatever budget the backward cones left behind.
  if (cn.forward != Forward_mode::off && cn.max_gate != 0) {
    merge_forward(cn, rg, cuf, cn.convex ? &deps : nullptr);
  }
}

// ---------------------------------------------------------------------------
// A5b -- no small data color
// ---------------------------------------------------------------------------
//
// max_gate is a soft target. The walk budget and the overlap merge both stop at
// it, and what they strand is a tail of tiny colors: the leftover of a
// truncated cone, a register fed by an input or another register, output glue.
// Each one would be its own region. Fold every data color under min_nodes into
// the data color it overlaps most -- the shared sub-cone weight first, then the
// number of connecting edges -- whatever the result's size. Smallest first; a
// color still under the floor after absorbing goes back in the queue.
//
// Arithmetic cuts (and the constant slices that travel with them) are not
// counted and are no contact: preserve_arith_cuts isolates them afterwards on
// purpose. Control colors are neither absorbed nor a target -- control logic
// stays out of data colors, and a control group under the floor was never
// emitted (collect_control_roots).
void absorb_small(Cones& cn, Int_union_find& cuf) {
  const auto n_roots = static_cast<uint32_t>(cn.root_start.size());
  if ((cn.min_nodes == 0 && cn.min_gate == 0) || cn.max_gate == 0 || n_roots == 0) {
    return;  // raw cones merge nothing, and absorbing is a merge
  }
  const auto cut = [&](uint32_t i) {
    if (cn.flag[i] & kArithCut) {
      return true;
    }
    if ((cn.flag[i] & kConstMaskGet) == 0) {
      return false;
    }
    for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
      if (cn.fin_drv[k] < cn.flag.size() && (cn.flag[cn.fin_drv[k]] & kArithCut)) {
        return true;
      }
    }
    return false;
  };
  const auto cls  = [&](uint32_t root) { return static_cast<uint32_t>(cuf.find(static_cast<int>(root))); };
  const auto data = [&](uint32_t c) { return c > cn.ctrl_count; };

  std::vector<uint32_t> nodes(n_roots + 1, 0);
  std::vector<uint64_t> pred(n_roots + 1, 0);
  for (uint32_t i : cn.forward_idx) {
    if (cn.traversable(i) && cn.owner[i] != 0 && !cut(i)) {
      const auto c = cls(cn.owner[i]);
      ++nodes[c];
      pred[c] = graph_util::sat_add(pred[c], cn.pred[i]);
    }
  }
  const auto small = [&](uint32_t c) {
    return nodes[c] != 0
           && ((cn.min_gate != 0 && pred[c] < cn.min_gate) || (nodes[c] < cn.min_nodes && pred[c] <= cn.small_limit()));
  };
  // Contact between classes: (shared sub-cone weight, connecting edges). Keyed
  // by the class ids of the moment; a later merge is resolved through cuf.
  struct Contact {
    uint64_t overlap = 0, edges = 0;
  };
  std::vector<absl::flat_hash_map<uint32_t, Contact>> adj(n_roots + 1);
  for (const auto& [key, ov] : cn.pair_w) {
    const auto a = cls(static_cast<uint32_t>(key >> 32));
    const auto b = cls(static_cast<uint32_t>(key & 0xffffffffU));
    if (a != b && data(a) && data(b) && !cn.is_memory_color(a) && !cn.is_memory_color(b)) {
      adj[a][b].overlap = graph_util::sat_add(adj[a][b].overlap, ov);
      adj[b][a].overlap = graph_util::sat_add(adj[b][a].overlap, ov);
    }
  }
  for (uint32_t i : cn.forward_idx) {
    if (!cn.traversable(i) || cn.owner[i] == 0 || cut(i)) {
      continue;
    }
    const auto a = cls(cn.owner[i]);
    for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
      const auto d = cn.fin_drv[k];
      if (!cn.traversable(d) || cn.owner[d] == 0 || cut(d)) {
        continue;
      }
      const auto b = cls(cn.owner[d]);
      if (a != b && !cn.is_infrastructure(a) && !cn.is_infrastructure(b) && !cn.is_memory_color(a) && !cn.is_memory_color(b)
          && (data(a) || data(b))) {
        ++adj[a][b].edges;
        ++adj[b][a].edges;
      }
    }
  }

  // Soft cap: a small color folds only into a neighbour that leaves no third
  // color between the two. Data colors only -- control and memory groups are
  // separate by design and take no part in the dependency question.
  Color_deps deps;
  const auto find_cls = [&](int c) { return cuf.find(c); };
  if (cn.convex) {
    deps.succ.assign(n_roots + 1, {});
    deps.seen.assign(n_roots + 1, 0);
    const auto plain = [&](uint32_t i) {
      return cn.traversable(i) && cn.owner[i] != 0 && data(cls(cn.owner[i])) && !cn.is_memory_color(cls(cn.owner[i]));
    };
    for (uint32_t i : cn.forward_idx) {
      if (!plain(i)) {
        continue;
      }
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
        const auto d = cn.fin_drv[k];
        if (plain(d) && (cn.flag[d] & kLoopBreak) == 0 && cls(cn.owner[d]) != cls(cn.owner[i])) {
          deps.succ[cls(cn.owner[d])].insert(static_cast<int>(cls(cn.owner[i])));
        }
      }
    }
  }

  using Entry = std::pair<uint32_t, uint32_t>;  // (nodes, class): smallest first, then lowest id
  std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue;
  for (uint32_t c = cn.ctrl_count + 1; c <= n_roots; ++c) {
    if (cls(c) == c && !cn.is_memory_color(c) && small(c)) {
      queue.emplace(nodes[c], c);
    }
  }
  absl::flat_hash_map<uint32_t, Contact> merged;
  while (!queue.empty()) {
    const auto [count, c] = queue.top();
    queue.pop();
    if (cls(c) != c || nodes[c] != count || !small(c)) {
      continue;  // absorbed, or grown since it was queued
    }
    merged.clear();
    for (const auto& [nb, contact] : adj[c]) {
      const auto t = cls(nb);
      if (t != c) {
        auto& m   = merged[t];
        m.overlap = graph_util::sat_add(m.overlap, contact.overlap);
        m.edges   = graph_util::sat_add(m.edges, contact.edges);
      }
    }
    // A data neighbour first; a control color only when there is none (a
    // register between two control muxes). The absorbed nodes join it as
    // plain members: their ctrl_member stays 0.
    const bool any_data = std::ranges::any_of(merged, [&](const auto& kv) { return data(kv.first) && cn.same_tier(c, kv.first); });
    uint32_t   best     = 0;
    Contact    best_contact;
    for (const auto& [t, contact] : merged) {
      if (data(t) && !cn.same_tier(c, t)) {
        continue;
      }
      if (cn.divergence_active && cn.shared_cone[c] == 0 && !data(t)) {
        continue;
      }
      if (any_data && !data(t)) {
        continue;
      }
      if (cn.convex && data(t) && deps.closes_cycle(find_cls, static_cast<int>(c), static_cast<int>(t))) {
        ++cn.st.cyc_refused;
        continue;
      }
      const auto rank = std::tuple(contact.overlap, contact.edges);
      const auto held = std::tuple(best_contact.overlap, best_contact.edges);
      // Ties: the smaller target, then the lower id -- a total order, so the
      // hash-map iteration cannot pick.
      if (best == 0 || rank > held || (rank == held && std::pair(nodes[t], t) < std::pair(nodes[best], best))) {
        best         = t;
        best_contact = contact;
      }
    }
    if (best == 0) {
      ++cn.st.absorb_left;
      continue;
    }
    cn.st.absorb_ctrl += !data(best);
    cuf.merge(static_cast<int>(c), static_cast<int>(best));
    const auto survivor = cls(c);
    const auto gone     = survivor == c ? best : c;
    nodes[survivor]     = nodes[c] + nodes[best];
    pred[survivor]      = graph_util::sat_add(pred[c], pred[best]);
    nodes[gone]         = 0;
    pred[gone]          = 0;
    for (const auto& [nb, contact] : adj[gone]) {
      auto& m   = adj[survivor][nb];
      m.overlap = graph_util::sat_add(m.overlap, contact.overlap);
      m.edges   = graph_util::sat_add(m.edges, contact.edges);
    }
    adj[gone].clear();
    if (cn.convex) {
      deps.fold(static_cast<int>(survivor), static_cast<int>(gone));
    }
    ++cn.st.absorbed;
    if (data(survivor) && small(survivor)) {
      queue.emplace(nodes[survivor], survivor);
    }
  }
}

// ---------------------------------------------------------------------------
// A5c -- no path through the same color twice
// ---------------------------------------------------------------------------
//
// Raw cones are a DAG of colors: cone k owns what cones 1..k-1 left, so every
// edge runs from an earlier color to a later one. Two things break that. A walk
// that stops at the max_gate budget leaves the rest of its cone to later roots,
// and a later walk reaches THROUGH the truncated color to claim it; and an
// overlap merge joins two colors with a third between them. Either way a
// combinational path now leaves a color and comes back, once per crossing: the
// mapper sees the path as unrelated segments, each with the full delay budget,
// and each crossing is a net it may not restructure across.
//
// The quotient graph over data colors (an edge out of a register / memory /
// stateful instance is last cycle's value and orders nothing) is condensed with
// Tarjan; every component of more than one color is a group of colors that
// only make sense together. `convex` joins them. Control and memory colors are
// separate by design and take no part.
void join_cycles(Cones& cn, Int_union_find& cuf) {
  const auto data_class = [&](uint32_t i) -> int {
    if (!cn.traversable(i) || cn.owner[i] == 0 || cn.is_ctrl(cn.owner[i])) {
      return 0;
    }
    const int cls = cuf.find(static_cast<int>(cn.owner[i]));
    return cn.is_memory_color(static_cast<uint32_t>(cls)) ? 0 : cls;
  };

  absl::flat_hash_map<int, uint32_t> dense;  // class -> 0..k-1
  std::vector<int>                   cls_of;
  std::vector<uint64_t>              weight;
  std::vector<uint32_t>              node_cls(cn.owner.size(), UINT32_MAX);
  for (uint32_t i : cn.forward_idx) {
    const int cls = data_class(i);
    if (cls == 0) {
      continue;
    }
    auto [it, added] = dense.try_emplace(cls, static_cast<uint32_t>(cls_of.size()));
    if (added) {
      cls_of.emplace_back(cls);
      weight.emplace_back(0);
    }
    node_cls[i]        = it->second;
    weight[it->second] = graph_util::sat_add(weight[it->second], cn.pred[i]);
  }
  const uint32_t k = static_cast<uint32_t>(cls_of.size());
  if (k < 2) {
    return;
  }

  std::vector<std::vector<uint32_t>> succ(k);
  for (uint32_t i : cn.forward_idx) {
    const uint32_t to = node_cls[i];
    if (to == UINT32_MAX) {
      continue;
    }
    for (uint32_t e = cn.fin_start[i]; e < cn.fin_start[i] + cn.fin_cnt[i]; ++e) {
      const uint32_t d = cn.fin_drv[e];
      if (d >= node_cls.size() || node_cls[d] == UINT32_MAX || node_cls[d] == to || (cn.flag[d] & kLoopBreak) != 0) {
        continue;
      }
      succ[node_cls[d]].emplace_back(to);
    }
  }
  for (auto& out : succ) {
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
  }

  const auto            comp = strong_components(succ);
  std::vector<uint32_t> head(k, UINT32_MAX), members(k, 0);
  std::vector<uint64_t> pred(k, 0);
  for (uint32_t v = 0; v < k; ++v) {
    const uint32_t c = comp[v];
    ++members[c];
    pred[c] = graph_util::sat_add(pred[c], weight[v]);
    if (head[c] == UINT32_MAX) {
      head[c] = v;
    } else if (cn.convex) {
      cuf.merge(cls_of[head[c]], cls_of[v]);
    }
  }
  for (uint32_t c = 0; c < k; ++c) {
    if (members[c] > 1) {
      cn.st.cyc_colors += members[c];
      ++cn.st.cyc_groups;
      cn.st.cyc_max_pred = std::max(cn.st.cyc_max_pred, pred[c]);
      if (cn.convex) {
        cn.st.cyc_joined += members[c] - 1;
      }
    }
  }
}

// The caller's answer to a join_candidates report: each pair names one node on
// either side of a cut, and their colors become one. Control and memory colors
// take no part; a pair that no longer names two data colors is skipped.
uint32_t join_forced(Cones& cn, Int_union_find& cuf, const std::vector<std::pair<uint32_t, uint32_t>>& pairs) {
  uint32_t   folded = 0;
  const auto data   = [&](uint32_t i) {
    return cn.traversable(i) && cn.owner[i] != 0 && !cn.is_ctrl(cn.owner[i])
           && !cn.is_memory_color(static_cast<uint32_t>(cuf.find(static_cast<int>(cn.owner[i]))));
  };
  for (const auto& [a, b] : pairs) {
    if (data(a) && data(b) && cuf.find(static_cast<int>(cn.owner[a])) != cuf.find(static_cast<int>(cn.owner[b]))) {
      cuf.merge(static_cast<int>(cn.owner[a]), static_cast<int>(cn.owner[b]));
      ++folded;
    }
  }
  return folded;
}

// The cuts the depth rule could not decide, deepest first and one per color:
// on a path at least half of deep_path long with both sides deep, yet short of
// the rule that joins outright. A pair whose union would leave a third color
// between the two is not offered -- folding it would pull that color in too,
// and the trial would no longer be about one cut.
struct Undecided_cut {
  uint32_t a = 0, b = 0, depth = 0;
};

std::vector<Undecided_cut> undecided_cuts(Cones& cn, Int_union_find& cuf, uint32_t limit) {
  std::vector<Undecided_cut> out;
  if (limit == 0 || cn.deepest == 0 || cn.arr.empty()) {
    return out;
  }
  const auto cls  = [&](uint32_t i) { return cuf.find(static_cast<int>(cn.owner[i])); };
  const auto data = [&](uint32_t i) {
    return cn.traversable(i) && cn.owner[i] != 0 && !cn.is_ctrl(cn.owner[i]) && (cn.flag[i] & kLoopBreak) == 0
           && !cn.is_memory_color(static_cast<uint32_t>(cls(i)));
  };
  const uint64_t side = std::max<uint64_t>(1, (static_cast<uint64_t>(cn.deepest) * cn.deep_side + 99) / 100);
  const uint64_t floor
      = std::max<uint64_t>(1, (static_cast<uint64_t>(cn.deepest) * std::max<uint32_t>(cn.deep_path, 2) / 2 + 99) / 100);

  const auto n_roots = static_cast<uint32_t>(cn.root_start.size());
  Color_deps deps;
  deps.succ.assign(n_roots + 1, {});
  deps.seen.assign(n_roots + 1, 0);
  absl::flat_hash_map<uint64_t, Undecided_cut> best;  // (class a, class b) -> its deepest crossing
  for (uint32_t i : cn.forward_idx) {
    if (!data(i)) {
      continue;
    }
    for (uint32_t e = cn.fin_start[i]; e < cn.fin_start[i] + cn.fin_cnt[i]; ++e) {
      const uint32_t d = cn.fin_drv[e];
      if (!data(d) || cls(d) == cls(i)) {
        continue;
      }
      deps.succ[cls(d)].insert(cls(i));
      const uint64_t through = static_cast<uint64_t>(cn.arr[d]) + cn.req[i];
      if (cn.arr[d] < side || cn.req[i] < side || through < floor) {
        continue;
      }
      const uint64_t key = (static_cast<uint64_t>(cls(d)) << 32) | static_cast<uint32_t>(cls(i));
      auto&          cut = best[key];
      if (through > cut.depth || (through == cut.depth && std::pair(d, i) < std::pair(cut.a, cut.b))) {
        cut = {d, i, static_cast<uint32_t>(through)};
      }
    }
  }
  std::vector<Undecided_cut> ranked;
  ranked.reserve(best.size());
  for (const auto& [key, cut] : best) {
    (void)key;
    ranked.emplace_back(cut);
  }
  std::sort(ranked.begin(), ranked.end(), [](const auto& x, const auto& y) {
    return std::tuple(y.depth, x.a, x.b) < std::tuple(x.depth, y.a, y.b);
  });
  absl::flat_hash_set<int> used;
  const auto               find = [&](int c) { return cuf.find(c); };
  for (const auto& cut : ranked) {
    if (out.size() >= limit) {
      break;
    }
    const int a = cls(cut.a);
    const int b = cls(cut.b);
    if (used.contains(a) || used.contains(b) || deps.closes_cycle(find, a, b)) {
      continue;
    }
    used.insert(a);
    used.insert(b);
    out.push_back({cut.a, cut.b, static_cast<uint32_t>(static_cast<uint64_t>(cut.depth) * 100 / cn.deepest)});
  }
  return out;
}

void classify_cone_divergence(Cones& cn) {
  if (!cn.isolate_divergence) {
    return;
  }
  const auto mix = [](uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
  };
  const uint32_t        n_roots = static_cast<uint32_t>(cn.root_start.size());
  std::vector<uint64_t> node_sig(cn.flag.size(), 0);
  for (uint32_t i : cn.forward_idx) {
    if (!cn.traversable(i)) {
      continue;
    }
    uint64_t sum = 0, xr = 0;
    for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
      uint64_t term = 0;
      if (cn.fin_const[k]) {
        term = mix(0x2222ULL ^ cn.fin_pid[k]);
      } else {
        const uint32_t d = cn.fin_drv[k];
        if (!cn.traversable(d) || (cn.flag[d] & kLoopBreak) != 0) {
          const uint64_t dop = d < cn.op.size() ? cn.op[d] : 0;
          term               = mix(0x1111ULL ^ (dop << 16) ^ cn.fin_pid[k]);
        } else {
          term = mix(node_sig[d] ^ (static_cast<uint64_t>(cn.fin_pid[k]) << 32));
        }
      }
      sum += term;
      xr  ^= mix(term);
    }
    node_sig[i]
        = mix((static_cast<uint64_t>(cn.op[i]) << 48) ^ (static_cast<uint64_t>(cn.fin_cnt[i]) << 32) ^ cn.pred[i] ^ sum ^ xr);
  }

  std::vector<uint64_t> sum_c(n_roots + 1, 0), xr_c(n_roots + 1, 0), cnt_c(n_roots + 1, 0), pred_c(n_roots + 1, 0);
  for (uint32_t i : cn.forward_idx) {
    const uint32_t c = cn.owner[i];
    if (!cn.traversable(i) || c <= cn.ctrl_count || c > n_roots) {
      continue;
    }
    sum_c[c] += node_sig[i];
    xr_c[c]  ^= mix(node_sig[i]);
    ++cnt_c[c];
    pred_c[c] = graph_util::sat_add(pred_c[c], cn.pred[i]);
  }

  cn.cone_sig.assign(n_roots + 1, 0);
  absl::flat_hash_map<uint64_t, uint32_t> freq;
  for (uint32_t c = cn.ctrl_count + 1; c <= n_roots; ++c) {
    if (cnt_c[c] == 0) {
      continue;
    }
    cn.cone_sig[c] = mix(sum_c[c] ^ xr_c[c] ^ (cnt_c[c] << 24) ^ mix(pred_c[c]));
    ++freq[cn.cone_sig[c]];
  }

  cn.shared_cone.assign(n_roots + 1, 0);
  bool any_shared = false, any_divergent = false;
  for (uint32_t c = cn.ctrl_count + 1; c <= n_roots; ++c) {
    if (cnt_c[c] == 0) {
      continue;
    }
    if (freq[cn.cone_sig[c]] >= 2) {
      cn.shared_cone[c] = 1;
      any_shared        = true;
    } else {
      any_divergent = true;
    }
  }
  cn.divergence_active = any_shared && any_divergent;
}

}  // namespace

// ---------------------------------------------------------------------------

void Color_synth::label_cones(hhds::Graph* g) {
  Cones cn;
  cn.g                  = g;
  cn.ctrl_cones         = opts.ctrl_cones;
  cn.memory_color_first = opts.memory_color_first;
  cn.isolate_divergence = opts.isolate_divergence;
  cn.mux_in_data        = opts.mux_in_data;
  cn.any_mux_ctrl       = !opts.mux_in_data;
  cn.stop_arith         = opts.stop_arith;
  cn.ctrl_max_gate      = opts.ctrl_max_gate;
  cn.ctrl_min_gate      = opts.ctrl_min_gate;
  cn.min_nodes          = opts.min_nodes;
  cn.max_gate           = opts.max_gate;
  cn.min_gate           = opts.min_gate;
  cn.flop_to_flop       = opts.flop_to_flop;
  cn.convex             = opts.convex && !opts.flop_to_flop;  // one color per overlapping cone set leaves nothing to bound
  cn.deep_path          = opts.deep_path;
  cn.deep_side          = opts.deep_side;
  cn.forward = opts.forward == "pair" ? Forward_mode::pair : (opts.forward == "all" ? Forward_mode::all : Forward_mode::off);

  // ---- A1: preparation, one pass over the body ----------------------------
  uint32_t nmax = 4;
  uint64_t body = 0;
  for (auto n : g->body().nodes()) {
    nmax = std::max(nmax, idx_of(n));
    ++body;
  }
  const size_t n = static_cast<size_t>(nmax) + 1;
  cn.flag.assign(n, 0);
  cn.memory_node.assign(n, 0);
  cn.clock_node.assign(n, 0);
  if (cn.ctrl_cones || cn.memory_color_first) {
    cn.ctrl_member.assign(n, 0);
  }
  cn.op.assign(n, static_cast<uint8_t>(Ntype_op::Invalid));
  cn.pred.assign(n, 0);
  if (cn.convex) {
    cn.lvl.assign(n, 0);
  }
  cn.owner.assign(n, 0);
  cn.epoch.assign(n, 0);
  cn.fin_start.assign(n, 0);
  cn.fin_cnt.assign(n, 0);
  cn.fout_start.assign(n, 0);
  cn.fout_cnt.assign(n, 0);
  cn.forward_idx.reserve(body);

  for (auto node : g->body().nodes(hhds::Node_order::forward)) {
    const uint32_t i = idx_of(node);
    cn.forward_idx.emplace_back(i);
    uint8_t f = kPresent;
    if (is_partitionable(node)) {
      f |= kPart;
      if (is_seeded(node)) {
        f |= kSeeded;
      }
      if (node.is_loop_break()) {
        f |= kLoopBreak;
      } else if (is_arith_boundary(node)) {
        f |= kArithCut;
      }
      const auto op     = type_op_of(node);
      cn.op[i]          = static_cast<uint8_t>(op);
      cn.memory_node[i] = op == Ntype_op::Memory;
      cn.clock_node[i]  = op == Ntype_op::Clock_cell;
      if (const auto io = node.get_subnode_io(); io) {
        if (const auto it = opts.library_ports.find(std::string(io->get_name())); it != opts.library_ports.end()) {
          cn.memory_node[i] = it->second.memory;
          cn.clock_node[i]  = it->second.clock_gate;
          for (const auto& name : it->second.data) {
            const auto pid = io->get_input_port_id(name);
            if (pid != hhds::Port_invalid) {
              cn.memory_pids[i].push_back(static_cast<uint32_t>(pid));
            }
          }
          for (const auto& name : it->second.clock) {
            const auto pid = io->get_input_port_id(name);
            if (pid != hhds::Port_invalid) {
              cn.clock_pids[i].push_back(static_cast<uint32_t>(pid));
            }
          }
        }
      }
      if (cn.memory_node[i]) {
        f |= kLoopBreak;  // includes asynchronous-read Liberty RAMs
      }
      if (node.attr(livehd::attrs::synth_policy).has()) {
        if (cn.ov_mux.empty()) {
          cn.ov_mux.assign(n, -1);
          cn.ov_arith.assign(n, -1);
        }
        if (op == Ntype_op::Mux || op == Ntype_op::Hotmux) {
          if (const auto v = stop_override(node, "stop_mux"); v.has_value()) {
            cn.ov_mux[i]    = *v ? 0 : 1;
            cn.any_mux_ctrl = cn.any_mux_ctrl || *v;
          }
        } else if (const auto v = stop_override(node,
                                                (op == Ntype_op::LT || op == Ntype_op::GT)     ? "stop_cmp"
                                                : (op == Ntype_op::SHL || op == Ntype_op::SRA) ? "stop_shift"
                                                                                               : "stop_arith");
                   v.has_value()) {
          cn.ov_arith[i] = *v ? 1 : 0;
        }
      }
      if (op == Ntype_op::Get_mask && graph_util::bit_range(node).has_value()) {
        f |= kConstMaskGet;
      } else if (op == Ntype_op::SRA && graph_util::shift_mux_count(node) != 0) {
        f |= kRuntimeSra;
      }
      cn.pred[i] = predict_abc_size(node);
      if (cn.convex) {
        cn.lvl[i] = predict_levels(node, op, cn.pred[i]);
      }
    }
    cn.flag[i] = f;

    // The ONE fan-in walk per node (see the file header). It is now a PIN
    // walk: a driver-only pin is skipped by a bit test before its edge storage
    // is touched, which is what the file header's invariant was asking for.
    cn.fin_start[i] = static_cast<uint32_t>(cn.fin_drv.size());
    for (auto sink : node.inp_sorted_pins()) {
      // PLURAL: a compact loop's carry-in sink holds two drivers (seed +
      // previous ordinal, pass/legalize/legalize.cpp:301). Keeping only one
      // would drop a fan-in entry from this CSR and mis-colour the cone.
      for (const auto& drv : sink.get_driver_pins()) {
        cn.fin_drv.emplace_back(idx_of(drv.get_master_node()));
        cn.fin_dpid.emplace_back(drv.get_class_index().value);
        cn.fin_primary.emplace_back(graph_util::is_graph_input_pin(drv));
        if (cn.ctrl_cones || cn.isolate_divergence) {
          cn.fin_const.emplace_back(drv.is_const());
        }
        cn.fin_pid.emplace_back(static_cast<uint32_t>(sink.get_port_id()));
      }
    }
    cn.fin_cnt[i] = static_cast<uint32_t>(cn.fin_drv.size()) - cn.fin_start[i];
  }

  // Preserve the structural facts the bit blaster uses to lower a packed
  // word lookup. The narrow index can cross a region boundary; its scale/bias
  // chain and the observed output slice must travel with the shift. Explicit
  // source/operator walls win. The group may exceed the soft max_gate target.
  for (auto node : g->body().nodes()) {
    const auto i = idx_of(node);
    if (cn.max_gate == 0 || (cn.flag[i] & kRuntimeSra) == 0 || (cn.flag[i] & (kSeeded | kArithCut)) != 0) {
      continue;
    }
    const auto chain = livehd::synth::affine_chain(graph_util::get_driver_of_sink_name(node, "b"));
    if (!chain || !graph_util::is_unsign(chain->index) || graph_util::bits_of(chain->index) > 16) {
      continue;
    }
    std::vector<uint32_t> group{i};
    bool                  allowed = true;
    for (const auto& [link, output] : chain->links) {
      (void)output;
      const auto j = idx_of(link);
      if (!cn.traversable(j) || (cn.flag[j] & (kArithCut | kLoopBreak)) != 0) {
        allowed = false;
        break;
      }
      group.push_back(j);
    }
    if (allowed) {
      cn.affine_groups.push_back(std::move(group));
    }
  }

  // Fan-out, by counting sort over the fan-in pool. Deriving it costs O(E) and
  // saves every later phase an out_edges() view walk per node.
  for (uint32_t d : cn.fin_drv) {
    if (d < n) {
      ++cn.fout_cnt[d];
    }
  }
  {
    uint32_t acc = 0;
    for (size_t i = 0; i < n; ++i) {
      cn.fout_start[i]  = acc;
      acc              += cn.fout_cnt[i];
    }
    cn.fout.assign(acc, 0);
    std::vector<uint32_t> fill(cn.fout_start);
    for (uint32_t i : cn.forward_idx) {
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
        const uint32_t d = cn.fin_drv[k];
        if (d < n) {
          cn.fout[fill[d]++] = i;
        }
      }
    }
  }

  // ---- A1b: dead logic ---------------------------------------------------
  // Compile keeps a Hotmux nobody reads (its `unique if` exclusivity is an
  // obligation sim/formal still check), with the cone feeding it. Synthesis
  // deletes it (pass.abc drop_dead_logic), so it must not seed or shape a
  // color here: every such cone used to become its own tiny region. Live means
  // observed by an output, state, an instance or a Clock_cell, transitively.
  {
    std::vector<uint8_t>  live(n, 0);
    std::vector<uint32_t> work;
    const auto            mark = [&](uint32_t i) {
      if (i < n && !live[i]) {
        live[i] = 1;
        work.push_back(i);
      }
    };
    for (auto sink : g->get_output_node().inp_sorted_pins()) {  // read-only
      for (const auto& drv : sink.get_driver_pins()) {
        mark(idx_of(drv.get_master_node()));
      }
    }
    for (uint32_t i : cn.forward_idx) {
      const auto op = static_cast<Ntype_op>(cn.op[i]);
      if ((cn.flag[i] & kPart) == 0 || !Ntype::is_comb(op) || op == Ntype_op::Clock_cell) {
        mark(i);
      }
    }
    while (!work.empty()) {
      const auto i = work.back();
      work.pop_back();
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i]; ++k) {
        mark(cn.fin_drv[k]);
      }
    }
    for (uint32_t i : cn.forward_idx) {
      if (!live[i]) {
        cn.flag[i] |= kDead;
        ++cn.st.dead;
      }
    }
  }

  // ---- A2/A3/A4 -----------------------------------------------------------
  collect_infrastructure_roots(cn);
  collect_control_roots(cn);
  collect_memory_roots(cn);
  collect_roots(cn);
  const uint32_t n_primary = static_cast<uint32_t>(cn.root_start.size());
  for (uint32_t c = cn.ctrl_count + 1; c <= n_primary; ++c) {
    cn.walk_root(c);
  }
  place_state_and_sweep(cn);
  classify_cone_divergence(cn);

  // ---- A5: merge ----------------------------------------------------------
  Int_union_find cuf;
  merge_colors(cn, static_cast<uint32_t>(cn.root_start.size()), cuf);
  for (const auto& group : cn.affine_groups) {
    const auto shift = group.front();
    if (cn.owner[shift] == 0 || !cn.traversable(shift)) {
      continue;
    }
    if (std::ranges::any_of(group, [&](uint32_t member) {
          return cn.is_infrastructure(cn.owner[member])
                 || (cn.owner[member] && cn.is_memory_color(static_cast<uint32_t>(cuf.find(static_cast<int>(cn.owner[member])))))
                 || (cn.owner[member] != 0 && cn.is_ctrl(cn.owner[member]) != cn.is_ctrl(cn.owner[shift]));
        })) {
      continue;
    }
    for (const auto member : group) {
      if (cn.owner[member] != 0) {
        cuf.merge(static_cast<int>(cn.owner[shift]), static_cast<int>(cn.owner[member]));
      }
    }
    for (uint32_t k = cn.fout_start[shift]; k < cn.fout_start[shift] + cn.fout_cnt[shift]; ++k) {
      const auto consumer = cn.fout[k];
      if (cn.traversable(consumer) && (cn.flag[consumer] & kConstMaskGet) != 0 && cn.owner[consumer] != 0
          && !cn.is_infrastructure(cn.owner[consumer])
          && !cn.is_memory_color(static_cast<uint32_t>(cuf.find(static_cast<int>(cn.owner[consumer]))))
          && cn.is_ctrl(cn.owner[consumer]) == cn.is_ctrl(cn.owner[shift])) {
        cuf.merge(static_cast<int>(cn.owner[shift]), static_cast<int>(cn.owner[consumer]));
      }
    }
  }
  absorb_small(cn, cuf);
  if (cn.convex && !opts.join.empty()) {
    join_forced(cn, cuf, opts.join);
  }
  if (cn.convex || opts.verbose) {
    join_cycles(cn, cuf);
  }
  auto undecided
      = cn.convex && opts.join_candidates != nullptr ? undecided_cuts(cn, cuf, opts.join_trials) : std::vector<Undecided_cut>{};
  if (cn.convex && opts.join_candidates != nullptr) {
    // The pairs the caller folded come back with the color they ended in
    // (depth 0 marks them): that is how it finds the joined region again.
    for (const auto& [a, b] : opts.join) {
      if (cn.traversable(a) && cn.traversable(b) && cn.owner[a] != 0 && cn.owner[b] != 0) {
        undecided.push_back({a, b, 0});
      }
    }
  }

  // ---- A6: finalize -------------------------------------------------------
  // Renumber 1..k in forward first-encounter order: deterministic ids the caller
  // can pin, and the same rule apply_size_window's final renumber uses.
  //
  // The ORDER comes from the forward_idx that A1 already captured, NOT from a
  // second ordered walk. `body().nodes(forward)` is a Kahn schedule over the
  // whole def; `body().nodes()` is a flat node_table scan and is far cheaper.
  // Only the id MINTING is order-sensitive, and that is a pure array pass here
  // -- the walk after it exists solely to turn indices back into the Node_class
  // keys apply_coloring wants, so it takes the fast order. Verified equivalent
  // in-process on all 171 minion defs: same nodes, same ids.
  absl::flat_hash_map<int, int> class2color;
  // Control ids precede data ids.
  for (uint32_t c = 1; c <= cn.ctrl_count; ++c) {
    class2color.emplace(c, c);
  }
  std::vector<int> final_color(cn.owner.size(), 0);
  for (uint32_t i : cn.forward_idx) {
    if (!cn.traversable(i) || cn.owner[i] == 0) {
      continue;
    }
    const int cls = cuf.find(static_cast<int>(cn.owner[i]));
    auto      it  = class2color.find(cls);
    if (it == class2color.end()) {
      it = class2color.emplace(cls, static_cast<int>(class2color.size()) + 1).first;
    }
    final_color[i] = it->second;
  }
  flat_node2id.clear();
  flat_node2id.reserve(class2color.empty() ? 0 : cn.forward_idx.size());
  for (auto node : g->body().nodes()) {
    if (const int c = final_color[idx_of(node)]; c != 0) {
      flat_node2id[node] = c;
    }
  }

  Color_opts o = opts;
  // The renumber above already minted one dense id per merged class, and a cones
  // color is deliberately NOT a connected component (see "packed" below), so a
  // continuous split on top would shred it.
  o.continuous = false;
  // The GE size window does not shape cones: min_ge/max_ge keep their meaning
  // for absorb and for the `synth` algorithm, and max_gate replaces them here.
  preserve_arith_cuts();
  // Arithmetic output masks may themselves compute a control root. Ownership
  // of a control closure takes precedence over the output-slice heuristic.
  for (auto node : g->body().nodes()) {
    const auto i = idx_of(node);
    if (cn.is_ctrl(cn.owner[i])) {
      flat_node2id[node] = final_color[i];
    }
  }
  // Dead nodes ride along with a colored fan-in (forward order, so a dead chain
  // follows its head) and never add a color; pass.abc deletes them anyway.
  if (cn.st.dead != 0) {
    std::vector<hhds::Node_class> by_idx(cn.flag.size());
    for (auto node : g->body().nodes()) {
      by_idx[idx_of(node)] = node;
    }
    const auto color_of = [&](uint32_t i) {
      if (i >= by_idx.size() || by_idx[i].is_invalid()) {
        return 0;
      }
      auto it = flat_node2id.find(by_idx[i]);
      return it == flat_node2id.end() ? 0 : it->second;
    };
    int fallback = 0;
    for (uint32_t i : cn.forward_idx) {
      if ((fallback = color_of(i)) != 0) {
        break;
      }
    }
    for (uint32_t i : cn.forward_idx) {
      if ((cn.flag[i] & (kDead | kPart | kSeeded)) != (kDead | kPart)) {
        continue;
      }
      int c = 0;
      for (uint32_t k = cn.fin_start[i]; k < cn.fin_start[i] + cn.fin_cnt[i] && c == 0; ++k) {
        c = color_of(cn.fin_drv[k]);
      }
      if ((c = c != 0 ? c : fallback) != 0) {
        flat_node2id[by_idx[i]] = c;
      }
    }
  }
  keep_clock_gates_whole(g);
  const int n_colors = apply_coloring(g, flat_node2id, o, o.sizes);
  if (!undecided.empty()) {
    absl::flat_hash_map<uint32_t, int> written;
    for (const auto& cut : undecided) {
      written.try_emplace(cut.a, 0);
      written.try_emplace(cut.b, 0);
    }
    for (auto node : g->body().nodes()) {
      if (auto it = written.find(idx_of(node)); it != written.end()) {
        it->second = graph_util::node_color_of(node);
      }
    }
    for (const auto& cut : undecided) {
      // A later pass (arithmetic cuts, clock gates) may have moved one end: an
      // undecided cut must still be a cut, a folded pair still one color.
      if ((written[cut.a] != written[cut.b]) == (cut.depth != 0)) {
        opts.join_candidates->push_back({cut.a, cut.b, written[cut.a], written[cut.b], cut.depth});
      }
    }
  }

  if (cn.ctrl_cones || cn.memory_color_first) {
    int base = 0;
    for (auto node : g->body().nodes()) {
      const auto i = idx_of(node);
      if (cn.ctrl_member[i] != 0) {
        base = graph_util::node_color_of(node) - final_color[i];
        break;
      }
    }
    for (auto node : g->body().nodes()) {
      const auto c = cn.ctrl_member[idx_of(node)];
      if (c != 0) {
        node.attr(livehd::attrs::ctrl_members).set(std::to_string(c + base) + " ");
      }
    }
    std::string ids;
    for (uint32_t c = 1; c <= cn.ctrl_count; ++c) {
      if (!ids.empty()) {
        ids += ",";
      }
      ids += std::to_string(c + base);
    }
    uint64_t total_pred = 0;
    for (auto p : cn.pred) {
      total_pred = graph_util::sat_add(total_pred, p);
    }
    auto info = std::format(
        "\"ctrl_cones\":{},\"ctrl_colors\":[{}],\"ctrl_stats\":{{\"roots\":{},\"empty_roots\":{},\"nodes\":{},\"largest_pred_"
        "aig\":{},\"owned_pred_aig\":{},\"total_pred_aig\":{}}}",
        cn.ctrl_cones,
        ids,
        cn.ctrl_roots,
        cn.ctrl_empty,
        cn.ctrl_nodes,
        cn.ctrl_largest,
        cn.ctrl_pred,
        total_pred);
    info += std::format(
        ",\"ctrl_model\":\"overlap-groups\",\"stop_mux\":{},\"stop_arith\":{},\"mux_groups\":{},\"enable_groups\":{}",
        !cn.mux_in_data,
        cn.stop_arith,
        cn.ctrl_mux_groups,
        cn.ctrl_enable_groups);
    info += std::format(",\"clock_groups\":{},\"reset_groups\":{}", cn.clock_groups, cn.reset_groups);
    info += std::format(
        ",\"memory_color_first\":{},\"memory_instances\":{},\"memory_input_cones\":{},\"memory_rounds\":{},\"memory_merges\":{}",
        cn.memory_color_first,
        std::count(cn.memory_node.begin(), cn.memory_node.end(), uint8_t{1}),
        cn.memory_colors.size(),
        cn.st.memory_rounds,
        cn.st.memory_merges);
    std::string merges_per_round;
    for (const auto merges : cn.st.memory_merges_per_round) {
      if (!merges_per_round.empty()) {
        merges_per_round += ",";
      }
      merges_per_round += std::to_string(merges);
    }
    info += ",\"memory_merges_per_round\":[" + merges_per_round + "]";
    g->get_input_node().attr(livehd::attrs::ctrl_stats).set(info);
    if (opts.verbose || opts.sizes) {
      std::print(stderr, "[color.ctrl] {} {}\n", g->get_name(), info);
    }
  }

  // Predicted size per WRITTEN color, for the --stats threshold summary. Read
  // back off the graph so the seeded-base shift apply_coloring applies is
  // accounted for exactly once, and only for nodes this algorithm owns.
  if (o.sizes != nullptr) {
    for (auto node : g->body().nodes()) {  // a sum per color: order cannot matter
      auto it = flat_node2id.find(node);
      if (it == flat_node2id.end()) {
        continue;
      }
      o.sizes->color_pred[graph_util::node_color_of(node)] += cn.pred[idx_of(node)];
    }
  }

  if (opts.verbose) {
    absl::flat_hash_map<int, uint64_t> class_pred;
    for (uint32_t i = 0; i < cn.owner.size(); ++i) {
      if (cn.owner[i] != 0) {
        class_pred[cuf.find(static_cast<int>(cn.owner[i]))] += cn.pred[i];
      }
    }
    for (const auto& [cls, p] : class_pred) {
      (void)cls;
      cn.st.max_pred = std::max(cn.st.max_pred, p);
      if (cn.max_gate != 0 && p > cn.max_gate) {
        ++cn.st.over_max;
      }
    }
    std::print(stderr,
               "[color.cones] {} dead {}, roots {} (din {}, en {}, mem-port {}, sub {}, cut {}, out {}, sweep {}), truncated {}, "
               "pairs {}, merges {}, refused {} over cap, fwd {} merges ({} refused, max chain {}), "
               "min_color_nodes {}: {} small control group(s) left to data, {} small color(s) absorbed ({} into control, {} left), "
               "soft cap: {} level(s) deep, {} joined across a deep cut, {} joined before the merge, {} capped merge(s) "
               "refused for a cycle, {} color(s) in {} dependency cycle(s) (largest {} pred, {} joined), "
               "colors {}, max pred {} ({} over max_gate {})\n",
               g->get_name(),
               cn.st.dead,
               cn.st.roots,
               cn.st.r_din,
               cn.st.r_en,
               cn.st.r_mem,
               cn.st.r_sub,
               cn.st.r_cut,
               cn.st.r_out,
               cn.st.r_sweep,
               cn.st.truncated,
               cn.pair_w.size(),
               cn.st.merges,
               cn.st.refused,
               cn.st.fwd_merges,
               cn.st.fwd_refused,
               cn.st.fwd_max_chain,
               cn.min_nodes,
               cn.st.ctrl_small,
               cn.st.absorbed,
               cn.st.absorb_ctrl,
               cn.st.absorb_left,
               cn.st.max_levels,
               cn.st.deep_joined,
               cn.st.pre_joined,
               cn.st.cyc_refused,
               cn.st.cyc_colors,
               cn.st.cyc_groups,
               cn.st.cyc_max_pred,
               cn.st.cyc_joined,
               n_colors,
               cn.st.max_pred,
               cn.st.over_max,
               cn.max_gate);
  }
}

}  // namespace livehd::color
