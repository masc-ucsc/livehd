// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "split_selfref.hpp"

#include <pthread.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <exception>
#include <functional>  // std::greater<> (comb_emit_order's stable min-heap)
#include <optional>
#include <print>
#include <queue>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "cell.hpp"  // Ntype / Ntype_op
#include "debug_env.hpp"
#include "diag.hpp"       // livehd::diag::warn / err (cap diagnostic, retired-entry trip-wire)
#include "node_util.hpp"  // livehd::graph_util::* helpers

namespace livehd::graph_util {

// Break a FALSE word-level combinational loop through a PACKED wire. A single net
// `W` driven by an `Or` (a bit-field pack) whose operands occupy DISJOINT constant
// bit ranges is really a concat: a constant Get_mask slice of `W` reads only ONE
// operand. A `Concat` cell is that same pack spelled EXPLICITLY -- its lanes are
// disjoint by construction, so the footprint/disjointness proof the Or spelling
// needs is replaced by a direct lane lookup (see the Concat arms below).
// inou.cgen.sim schedules `W` as one atomic object, so a slice-read of
// `W` that (through parent logic) drives a DIFFERENT slice of that same `W` looks
// like a cycle even though the bit-level DAG is acyclic -- e.g.
//   hi = io#[2..=3];  low = hi & 3;  io = low | (a << 2);  z = io#[0..=1]
// (io[3:2] comes only from `a<<2`, io[1:0] only from `low`). The fix REDIRECTS
// each constant Get_mask slice-read of such a packed net to read DIRECTLY from the
// Or operand that drives the covered range. This is exactly value-preserving (OR
// of disjoint ranges == concat, so the sliced bits come only from that one
// operand) and drops the false word-level edge so forward_class can order the
// now-acyclic DAG. Strictly a NO-OP unless a genuine word-level comb cycle exists;
// a GENUINE bit-level loop (driver is not an Or of disjoint operands, e.g.
// `w=w+1`) is never split and still fails loudly at emission. Runs on the live sim
// graph, before emission. Returns #rewired reads.
// One dissolve pass. Rewrites are DEFERRED to the end, so a reader cannot see
// another reader's rewrite until the next pass -- the wrapper below iterates.
// Why a slice descent gave up. These used to be one bool named `cap_hit`, and
// the warning it fed said "node-creation budget exhausted" for every one of
// them — which is how an investigation came to raise a budget that, measured,
// changed nothing at all on the design that triggered the message. Naming the
// real limit is the difference between "give it more nodes" (budget), "the
// expression nests deeper than the walker goes" (depth) and "this operand shape
// is not one the pass can descend into" (shape).
enum Stop_reason : unsigned {
  kStopBudget = 1u,  // per-reader or global node-creation allowance
  kStopDepth = 2u,   // deeper than the `max_depth` recursion guard
  kStopShape = 4u,   // invalid pin or a degenerate slice range
};

// The recursion guard is a STACK budget, so the numbers below have to be read
// together -- keeping them apart is how a guard comes to be sized for a stack
// the pass does not actually run on.
//
// MEASURED on XiangShan `Rob`: the walk crashed at depth 1024 on an
// 8 MB stack, i.e. ~8 KB per frame for this 470-line lambda.
inline constexpr size_t kSplitFrameBytes = 8u * 1024;
// The stack the ESCALATED local wire walk gets. Reserved
// address space only: pages commit as deep as the walk actually goes.
inline constexpr size_t kSplitStackBytes = 512UL * 1024 * 1024;
// Depth guard for the escalated walk, backstopping a runaway well inside the
// stack above.
inline constexpr int kSplitWorkerDepth = 16384;
// Depth guard when the walk runs on the CALLER's stack. Keep the inline attempt
// conservative; deep packed structures escalate to the private stack above.
inline constexpr int kSplitInlineDepth = 64;
static_assert(static_cast<size_t>(kSplitWorkerDepth) * kSplitFrameBytes <= kSplitStackBytes, "the escalated depth guard must fit inside the escalated stack");
static_assert(kSplitInlineDepth < kSplitWorkerDepth, "the inline guard is the conservative one");

// `unresolved_out` reports the on-cycle reads this pass could not dissolve;
// `stop_reasons_out` is the OR of the `kStop*` bits saying which limit stopped
// them, for the wrapper's final diagnostic. `max_depth` is the recursion guard,
// a property of the STACK THIS CALL RUNS ON -- see the constants above.
static int split_selfref_pass(hhds::Graph* g, int& unresolved_out, unsigned& stop_reasons_out, int max_depth,
                              const absl::flat_hash_set<hhds::Node_class>* scoped_cycle) {
  namespace gu = livehd::graph_util;

  unresolved_out = 0;
  stop_reasons_out = 0;

  I(scoped_cycle != nullptr);
  // A REFERENCE, not a copy: this set is read-only here, it can hold every comb
  // node of a large module, and the body's fixpoint re-enters this function
  // once per round.
  const auto& in_cycle = *scoped_cycle;
  std::vector<hhds::Node_class> comb_nodes(in_cycle.begin(), in_cycle.end());
  std::sort(comb_nodes.begin(), comb_nodes.end(), [](const auto& a, const auto& b) { return a.get_debug_nid() < b.get_debug_nid(); });
  if (livehd::debug::env<"LHD_SIM_SPLIT_DEBUG">() != nullptr) {
    std::print(stderr, "split[dbg]: {} comb node(s), {} on a word-level cycle\n", comb_nodes.size(), in_cycle.size());
    for (auto& n : in_cycle) {
      std::print(stderr, "split[dbg]:   on-cycle {}\n", gu::debug_name(n));
    }
  }
  if (in_cycle.empty()) {
    return 0;  // an acyclic word-level schedule already exists -> strict no-op
  }

  auto drv_at = [](const hhds::Node_class& n, uint32_t pid) -> hhds::Pin_class {
    for (auto sink : n.inp_sorted_pins()) {
      if (static_cast<uint32_t>(sink.get_port_id()) == pid) {
        return sink.get_driver_pin();
      }
    }
    return {};
  };

  // footprint(p) = an OVER-approximation [lo,hi) of the bit positions where `p`
  // can be nonzero; {-1,-1} means "cannot bound -> do not split". A sound UPPER
  // bound is required for the disjointness proof below.
  auto footprint = [&](auto&& self, const hhds::Pin_class& p, int depth) -> std::pair<int, int> {
    const std::pair<int, int> kBail{-1, -1};
    if (depth > 8 || p.is_invalid()) {
      return kBail;
    }
    if (p.is_const()) {
      const auto& c = gu::const_of(p);
      if (c.is_negative()) {
        return kBail;
      }
      if (c.has_unknowns()) {
        // a '?'-const (the slang->prp X-seed idiom) still occupies FIXED bit
        // positions: its declared width is a sound upper bound
        return {0, static_cast<int>(c.get_signed_bits())};
      }
      int lo = c.get_first_bit_set();
      int hi = c.get_last_bit_set();
      if (lo < 0 || hi < 0) {
        return {0, 0};  // known zero -> contributes no bits
      }
      return {lo, hi + 1};
    }
    auto m = p.get_master_node();
    auto op = gu::type_op_of(m);
    if (op == Ntype_op::SHL) {
      auto kd = drv_at(m, 1);
      if (kd.is_invalid() || !kd.is_const()) {
        return kBail;
      }
      const auto& kc = gu::const_of(kd);
      if (kc.has_unknowns() || kc.is_negative() || !kc.is_just_i64()) {
        return kBail;
      }
      int k = static_cast<int>(kc.to_just_i64());
      auto fx = self(self, drv_at(m, 0), depth + 1);
      if (fx.first < 0) {
        return kBail;
      }
      if (fx.second <= fx.first) {
        return {0, 0};
      }
      return {fx.first + k, fx.second + k};
    }
    if (op == Ntype_op::Concat) {
      // A Concat is always NON-NEGATIVE and strictly below 2^sum(lane widths),
      // so the lane table alone gives the bound -- no recursion into the lanes
      // (each is masked into its own window, so a wide or negative lane cannot
      // spill above the total). Asking the generic arm below instead would tie
      // this to the driver's stamped bits/sign and bail on an O0 graph that has
      // not run bitwidth yet.
      const int total = static_cast<int>(gu::concat_total_width(m));
      return total > 0 ? std::pair<int, int>{0, total} : kBail;
    }
    if (op == Ntype_op::And) {
      // And with a NON-NEGATIVE constant bounds the result to the constant's
      // set-bit range regardless of the other operands' signs (bitwise and
      // clears everything above the mask's top set bit) -- covers the `x & 1`
      // valid-bit clamps the slang->prp regeneration emits.
      std::pair<int, int> best = kBail;
      for (auto sink : m.inp_sorted_pins()) {
        auto drv = sink.get_driver_pin();
        if (!drv.is_const()) {
          continue;
        }
        const auto& c = gu::const_of(drv);
        if (c.has_unknowns() || c.is_negative()) {
          continue;
        }
        int clo = c.get_first_bit_set();
        int chi = c.get_last_bit_set();
        if (clo < 0 || chi < 0) {
          return {0, 0};  // and with 0 -> known zero
        }
        if (best.first < 0 || (chi + 1 - clo) < (best.second - best.first)) {
          best = {clo, chi + 1};
        }
      }
      if (best.first >= 0) {
        return best;
      }
      // no constant operand -> fall through to the generic unsigned bound
    }
    if (op == Ntype_op::Mux || op == Ntype_op::Hotmux) {
      // the result is always one of the DATA operands (port 0 is the
      // selector; an out-of-range selector yields 0) -> union of their bounds
      const auto control_end = op == Ntype_op::Hotmux ? gu::hotmux_control_end(m) : 0;
      std::pair<int, int> u{0, 0};
      bool any = false;
      for (auto sink : m.inp_sorted_pins()) {
        if ((op == Ntype_op::Mux && sink.get_port_id() == 0) || (op == Ntype_op::Hotmux && gu::is_hotmux_control(sink.get_port_id(), control_end))) {
          continue;  // selector
        }
        auto f = self(self, sink.get_driver_pin(), depth + 1);
        if (f.first < 0) {
          return kBail;
        }
        if (f.second > f.first) {
          u = any ? std::pair<int, int>{std::min(u.first, f.first), std::max(u.second, f.second)} : f;
          any = true;
        }
      }
      return any ? u : std::pair<int, int>{0, 0};
    }
    if (op == Ntype_op::Get_mask) {
      const auto range = gu::bit_range(m);
      return range ? std::pair<int, int>{0, range->second - range->first} : kBail;
    }
    if (op == Ntype_op::Sext) {
      // Sext(a, b) keeps bits [0,b) of `a` and fills every position at or above
      // b with a copy of bit b-1. It is value-preserving -- and NON-NEGATIVE,
      // which every consumer of a footprint needs -- exactly when the operand's
      // own bits already sit strictly below the sign position, so no fill can
      // happen. Without this arm a Sext fell to the generic bound below, which
      // bails on any signed pin, and that bail propagated up through the Mux
      // union and the Set_mask `value` check.
      auto bd = drv_at(m, 1);
      if (!bd.is_const()) {
        return kBail;
      }
      const auto& bc = gu::const_of(bd);
      if (bc.has_unknowns() || bc.is_negative() || !bc.is_just_i64() || bc.to_just_i64() < 1 || bc.to_just_i64() > (1 << 28)) {
        return kBail;
      }
      const int b = static_cast<int>(bc.to_just_i64());
      auto fx = self(self, drv_at(m, 0), depth + 1);
      if (fx.first < 0) {
        return kBail;
      }
      if (fx.second <= fx.first) {
        return {0, 0};  // known zero stays zero under any extension
      }
      return fx.second <= b - 1 ? fx : kBail;  // sign position provably clear
    }
    // generic value: an over-approximation is sound only when UNSIGNED; its
    // literal width bounds every possibly-set bit.
    int b = gu::bits_of(p);
    if (gu::is_unsign(p)) {
      return b > 0 ? std::pair<int, int>{0, b} : kBail;
    }
    return kBail;
  };

  // ---- generalized slice resolution ----------------------------------------
  // resolve(v, lo, hi) returns a pin VALUE-EQUAL (at emitted-sim semantics) to
  // `Get_mask(v, mask[lo, hi))` -- the packed-down bit-field read -- built only
  // from OFF-CYCLE pins and NEW nodes, or an invalid pin when the slice cannot
  // be proven independent of the word-level cycle. Every rule is locally
  // value-preserving, so ANY subset of rewires keeps the graph correct (a
  // genuine bit-level loop resolves to invalid and still fails loudly):
  //  * const / off-cycle value        -> a fresh Get_mask slice node (terminal)
  //  * Or with a unique covering operand disjoint from all others -> descend
  //  * And/Or/Xor (bit-parallel)      -> distribute the slice over every
  //    operand and rebuild the op on the resolved slices
  //  * SHL by a constant k            -> re-based descent (zeros below k)
  //  * Get_mask const [a,b) extraction -> descend at positions [a+lo, a+hi)
  //  * to-unsigned / unary-zext Get_mask -> position-preserving descent
  //  * Sum with no subtrahend and pairwise-DISJOINT operand footprints == Or
  //  * a real Sum slice [lo,hi) -> add the independently resolved LOW hi bits,
  //    then slice the result (low result bits never depend on higher inputs)
  //  * Or operands with footprints outside the requested slice -> exact zero
  //  * EQ control bit -> rebuild only from complete bounded operands
  //  * Concat -> re-based descent into the lane(s) the slice lands in (the
  //    disjointness the Or spelling must PROVE is a cell invariant here)
  // Node-creation budget, split into a PER-READER cap (reset at the reader-loop
  // head below) and a GLOBAL ceiling proportional to the design. The old code
  // had ONE global counter that was never reset: a big def's early readers burnt
  // the whole budget, after which every later reader refused instantly at depth
  // 0 and its slice was left on the cycle -- a silent, def-size-dependent failure
  // (semdiff then read the survivors as a 62%-different "diff" on a bit-identical
  // library). Per-reader budgeting makes each read pay only for its own subtree;
  // the global ceiling is the real anti-blowup net and is loose because distinct
  // sub-slices are memoized and shared across readers.
  //
  // MEASURED: raising this does NOT help the design that motivated asking. XiangShan `Rob` leaves 914 on-cycle reads
  // undissolved with the node budget reported as exhausted; growing the
  // allowance 8x ran three extra fixpoint rounds, rewired exactly the same
  // 315,791 reads, and cost +5.5% wall and 10.4 GB peak RSS for nothing. The
  // hint that says "raise the split budget" was believed because `cap_hit`
  // conflated every refusal into one bit -- see `Stop_reason` below, which now
  // says which of the three actually fired.
  constexpr int per_reader_cap = 16384;
  const int global_cap = 16384 + 8 * static_cast<int>(comb_nodes.size());
  int created = 0;        // per-reader (reset at each reader below)
  int total_created = 0;  // global (never reset)
  // LHD_SIM_SPLIT_DEBUG=1 traces every reader attempt + the deepest resolve
  // refusal (op, slice) -- the fast way to see WHY a pack did not split.
  const bool split_dbg = livehd::debug::env<"LHD_SIM_SPLIT_DEBUG">() != nullptr;
  absl::flat_hash_map<std::tuple<hhds::Class_index, int, int>, hhds::Pin_class> memo;
  // A (pin,slice) already on the RESOLUTION STACK means this slice depends on
  // itself -- a GENUINE bit-level cycle: fail it permanently. That makes the
  // depth cap a pure safety net (deep-but-acyclic sbox/crypto chains resolve),
  // and a failure caused ONLY by the caps must NOT be memoized -- an earlier
  // capped frame would otherwise poison every later resolution through that
  // slice (the BlockCipherModule 21-bit sbox hit exactly this).
  absl::flat_hash_set<std::tuple<hhds::Class_index, int, int>> on_stack;
  // The recursion guard arrives as `max_depth`. `on_stack` above already catches
  // a genuine bit-level self-dependency EXACTLY, so this is purely a
  // stack-exhaustion net and never a semantic limit — which means the right
  // value is "as deep as the stack THIS CALL runs on safely allows", and that is
  // the caller's to decide (kSplitInlineDepth on its own stack,
  // kSplitWorkerDepth on the escalated one), not a constant here.
  //
  // MEASURED on XiangShan `Rob`: at 64 this was the ONLY limit that
  // fired (the node budget took the blame for years because both set the same
  // flag; raising the budget 8x dissolved zero reads). 256 changed nothing —
  // the failing descents go far deeper — and 1024 died with a stack overflow on
  // an 8 MB stack. Making `resolve` ITERATIVE would remove the guard entirely
  // and is still the eventual answer.
  bool cap_hit = false;
  // WHICH limit stopped a descent, not merely THAT one did. These were a single
  // bool, and the resulting diagnostic blamed the node budget for every one of
  // the six refusal conditions -- which sent an investigation into raising a
  // budget that turned out to change nothing (see the comment on per_reader_cap
  // above). Depth and an unhandled operand shape are entirely different problems
  // with different fixes.
  unsigned stop_reasons = 0;
  // The values that the amount of a shift can have, or nothing.
  constexpr int kMaxShift = 1 << 12;
  const auto amount_range = [&](const auto& self, const hhds::Pin_class& p, int depth) -> std::optional<std::pair<int, int>> {
    if (p.is_invalid() || depth > 8) {
      return std::nullopt;
    }
    if (p.is_const()) {
      const auto& c = gu::const_of(p);
      if (c.has_unknowns() || !c.is_just_i64() || c.to_just_i64() > kMaxShift || c.to_just_i64() < -kMaxShift) {
        return std::nullopt;
      }
      return std::pair(static_cast<int>(c.to_just_i64()), static_cast<int>(c.to_just_i64()));
    }
    const int bits = gu::bits_of(p);
    if (bits <= 0) {
      return std::nullopt;
    }
    const int cap = 1 << std::min(bits, 24);
    const auto type = gu::is_unsign(p) ? std::pair(0, cap - 1) : std::pair(-cap / 2, cap / 2 - 1);
    const auto whole = bits <= 12 ? std::optional(type) : std::nullopt;
    if (gu::is_graph_input_pin(p)) {
      return whole;
    }
    const auto node = p.get_master_node();
    std::optional<std::pair<int, int>> exact;
    if (gu::type_op_of(node) == Ntype_op::Sum) {
      exact = {0, 0};
      for (const auto& sink : node.inp_sorted_pins()) {
        const auto part = self(self, sink.get_driver_pin(), depth + 1);
        if (!part) {
          return whole;
        }
        const bool minus = Ntype::sink_bank(Ntype_op::Sum, sink.get_port_id()) != 0;
        exact = {exact->first + (minus ? -part->second : part->first), exact->second + (minus ? -part->first : part->second)};
      }
    } else if (gu::type_op_of(node) == Ntype_op::And || gu::type_op_of(node) == Ntype_op::Mult) {
      const bool product = gu::type_op_of(node) == Ntype_op::Mult;
      int64_t most = product ? 1 : INT_MAX;
      for (const auto& sink : node.inp_sorted_pins()) {
        const auto part = self(self, sink.get_driver_pin(), depth + 1);
        if (part && part->first >= 0) {
          most = product ? most * part->second : std::min<int64_t>(most, part->second);
        } else if (product) {
          return whole;
        }
        if (product && most > cap) {
          return whole;
        }
      }
      if (most < INT_MAX) {
        exact = {0, static_cast<int>(most)};
      }
    } else if (const auto window = gu::type_op_of(node) == Ntype_op::Get_mask ? gu::bit_range(node) : std::nullopt;
               window && window->first == 0 && window->second <= bits + (gu::is_unsign(p) ? 0 : -1)) {
      exact = self(self, drv_at(node, 0), depth + 1);
      if (exact && window->second < 24 && exact->second >= (1 << window->second)) {
        exact.reset();
      }
      if (exact && exact->first < 0) {
        exact.reset();
      }
    }
    return exact && exact->first >= type.first && exact->second <= type.second ? exact : whole;  // it wraps otherwise
  };
  const auto same_value = [](const std::vector<std::pair<hhds::Port_id, hhds::Pin_class>>& arms) {
    return std::ranges::all_of(arms, [&](const auto& arm) { return arm.second.get_class_index() == arms.front().second.get_class_index(); });
  };
  const auto shift = [&](Ntype_op kind, const hhds::Pin_class& value, const hhds::Pin_class& by, int bits) {
    auto n = gu::create_typed_node(*g, kind);
    ++created;
    value.connect_sink(gu::setup_sink_pid(n, static_cast<hhds::Port_id>(0)));
    by.connect_sink(gu::setup_sink_pid(n, static_cast<hhds::Port_id>(1)));
    auto out = n.create_driver_pin(0);
    gu::set_ubits(out, bits);
    return out;
  };
  // Bits [lo, lo + bits) of an unsigned value.
  const auto bits_at = [&](const hhds::Pin_class& value, int lo, int bits) {
    if (lo == 0 && gu::bits_of(value) == bits) {
      return value;
    }
    auto n = gu::create_get_mask(*g, value, lo, lo + bits);
    ++created;
    auto out = n.create_driver_pin(0);
    gu::set_ubits(out, bits);
    return out;
  };
  // The amount of a shift, which is not negative, without the word that the cycle goes through.
  const auto amount = [&](auto&& self, const hhds::Pin_class& by, int depth) {
    return in_cycle.contains(by.get_master_node()) ? self(self, by, 0, std::max(1, static_cast<int>(gu::bits_of(by))), depth + 1) : by;
  };
  // The unsigned value of `bits` bits that has each part at its position, and zeros elsewhere.
  const auto join = [&](const std::vector<std::pair<hhds::Pin_class, int>>& parts, int bits) {
    std::vector<hhds::Pin_class> placed;
    for (const auto& [part, at] : parts) {
      placed.push_back(at == 0 ? part : shift(Ntype_op::SHL, part, gu::create_const(*g, *Dlop::create_integer(at)), bits));
    }
    if (placed.size() == 1) {
      return placed.front();  // one part covers the read: the descent IS the answer
    }
    auto n = gu::create_typed_node(*g, Ntype_op::Or);
    ++created;
    for (const auto& part : placed) {
      part.connect_sink(gu::setup_sink_pid(n, static_cast<hhds::Port_id>(0)));
    }
    auto out = n.create_driver_pin(0);
    gu::set_ubits(out, bits);
    return out;
  };
  auto resolve = [&](auto&& self, const hhds::Pin_class& v, int lo, int hi, int depth) -> hhds::Pin_class {
    const bool over_budget = created > per_reader_cap || total_created > global_cap;
    const bool too_deep = depth > max_depth;
    const bool bad_shape = v.is_invalid() || lo < 0 || hi <= lo;
    if (too_deep || bad_shape || over_budget) {
      if (split_dbg) {
        std::print(stderr, "split[dbg]: refuse depth={} lo={} hi={} created={} total={} invalid={}\n", depth, lo, hi, created, total_created, v.is_invalid());
      }
      stop_reasons |= (over_budget ? kStopBudget : 0u) | (too_deep ? kStopDepth : 0u) | (bad_shape ? kStopShape : 0u);
      cap_hit = true;
      return {};
    }
    const int w = hi - lo;
    auto slice_node = [&](const hhds::Pin_class& val) -> hhds::Pin_class {
      auto n = gu::create_get_mask(*g, val, lo, hi);
      ++created;
      ++total_created;
      auto dp = n.create_driver_pin(0);
      gu::set_ubits(dp, w);
      return dp;
    };
    if (v.is_const()) {
      return slice_node(v);  // node_expr folds const operands at emission
    }
    std::tuple<hhds::Class_index, int, int> key{v.get_class_index(), lo, hi};
    if (auto it = memo.find(key); it != memo.end()) {
      return it->second;
    }
    if (!on_stack.insert(key).second) {
      // the slice's own value is on the current resolution path: a genuine
      // bit-level self-dependency -- permanently unresolvable
      if (split_dbg) {
        std::print(stderr, "split[dbg]: on-stack self-dependency [{},{}) depth={}\n", lo, hi, depth);
      }
      memo.emplace(key, hhds::Pin_class{});
      return {};
    }
    struct Stack_pop {
      absl::flat_hash_set<std::tuple<hhds::Class_index, int, int>>* s;
      std::tuple<hhds::Class_index, int, int> k;
      ~Stack_pop() { s->erase(k); }
    } stack_pop{&on_stack, key};
    auto m = v.get_master_node();
    if (!in_cycle.contains(m)) {
      auto r = slice_node(v);
      memo.emplace(key, r);
      return r;
    }
    const bool cap_before = cap_hit;
    auto op = gu::type_op_of(m);
    hhds::Pin_class res{};
    if (op == Ntype_op::Or || op == Ntype_op::And || op == Ntype_op::Xor || op == Ntype_op::Sum) {
      std::vector<hhds::Pin_class> operands;
      bool has_sub = false;
      for (auto sink : m.inp_sorted_pins()) {  // read-only walk
        // BANK, not the raw sink pid. All four of these ops are BANKED
        // (graph/cell.hpp's ONE DRIVER PER SINK PIN block), so each operand of
        // the ADD bank owns its own pid -- 0, 2, 4, ... for a Sum, and 0, 1,
        // 2, ... for the single-bank Or/And/Xor. Testing `pid != 0` therefore
        // declared the SECOND operand of every pack a "subtrahend", set
        // has_sub and left `usable` false, so split_selfref silently refused
        // every commutative pack and the false word-level cycle it exists to
        // cut survived to the back end (selfref_wire regenerated with a
        // self-referential `or_64`, and lec REFUSED to encode it).
        // Ntype::sink_bank folds the per-operand pids back to the role, so
        // bank 1 means the Sum's `bs` side and nothing else.
        if (Ntype::sink_bank(op, sink.get_port_id()) != 0) {
          has_sub = true;  // Sum subtrahend (or unexpected port) -> not a pack
          break;
        }
        operands.push_back(sink.get_driver_pin());
      }
      bool usable = !has_sub && !operands.empty();
      // A dominating constant makes this slice independent of every other
      // operand, including a feedback operand. Check it before descending:
      // resolving that feedback first would reject even one-bit `r = r | 1`.
      if (usable && (op == Ntype_op::Or || op == Ntype_op::And)) {
        for (const auto& d : operands) {
          if (!d.is_const()) {
            continue;
          }
          const auto& value = gu::const_of(d);
          if (!value.is_integer() || value.has_unknowns()) {
            continue;
          }
          const auto window = gu::mask_window_const(lo, hi);
          const auto bits = value.and_op(window);
          if ((op == Ntype_op::Or && bits->eq_op(window)->is_known_true()) || (op == Ntype_op::And && bits->is_known_zero())) {
            res = gu::create_const(*g, op == Ntype_op::Or ? gu::mask_window_const(0, w) : *Dlop::create_integer(0));
            usable = false;
            break;
          }
        }
      }
      // A Sum is only a pack when NO carry can occur: every operand bounded
      // and pairwise disjoint (then Sum == Or, e.g. `low + (a << 2)`). An Or
      // gets the same analysis for the cheap unique-cover descent; And/Xor
      // always distribute (bit-parallel).
      if (usable && (op == Ntype_op::Or || op == Ntype_op::Sum)) {
        std::vector<std::pair<int, int>> fps;
        bool bounded = true;
        for (auto& d : operands) {
          auto f = footprint(footprint, d, 0);
          if (f.first < 0) {
            bounded = false;
            break;
          }
          fps.push_back(f);
        }
        bool disjoint = bounded;
        for (size_t i = 0; bounded && i + 1 < fps.size() && disjoint; ++i) {
          for (size_t j = i + 1; j < fps.size() && disjoint; ++j) {
            if (fps[i].second > fps[i].first && fps[j].second > fps[j].first && !(fps[i].second <= fps[j].first || fps[j].second <= fps[i].first)) {
              disjoint = false;
            }
          }
        }
        if (op == Ntype_op::Sum && !disjoint) {
          // A real adder cannot distribute [lo,hi) operand-by-operand because
          // carries cross `lo`. It can still be resolved exactly from each
          // operand's LOW `hi` bits: modulo 2^hi arithmetic is independent of
          // every higher input bit. Rebuild that truncated sum and select its
          // [lo,hi) result. This is the packed carry-chain shape used by
          // Reduction.sv (`cin[k]` depends on an earlier `cout[j]`).
          //
          // A narrower signed operand would be sign-extended before addition;
          // resolving it as a packed low slice would instead zero-extend it, so
          // retain the conservative refusal for that case.
          bool low_ok = true;
          std::vector<hhds::Pin_class> lows;
          lows.reserve(operands.size());
          for (auto& d : operands) {
            const int dbits = gu::bits_of(d);
            if (!gu::is_unsign(d) && (dbits <= 0 || dbits < hi)) {
              // A narrower/unbounded SIGNED addend: an operand-shape refusal,
              // not a budget or depth one. Say which, or the `Stop_reason`
              // report blames whichever limit fired last (the conflation the
              // enum exists to remove).
              if (split_dbg) {
                std::print(stderr, "split[dbg]:   Sum low-slice refused: signed addend bits={} < hi={}\n", dbits, hi);
              }
              stop_reasons |= kStopShape;  // diagnostic only: this refusal is PERMANENT,
              low_ok = false;              // so it must stay memoizable (cap_hit untouched)
              break;
            }
            auto low = self(self, d, 0, hi, depth + 1);
            if (low.is_invalid()) {
              low_ok = false;
              break;
            }
            lows.push_back(low);
          }
          if (low_ok) {
            auto n = gu::create_typed_node(*g, Ntype_op::Sum);
            ++created;
            ++total_created;
            for (auto& low : lows) {
              low.connect_sink(livehd::graph_util::setup_sink_pid(n, static_cast<hhds::Port_id>(0)));
            }
            auto dp = n.create_driver_pin(0);
            gu::set_ubits(dp, hi);
            res = slice_node(dp);
          }
          usable = false;  // handled above, or conservatively refused
        }
        if (usable && bounded && disjoint) {
          hhds::Pin_class cover;
          int covers = 0;
          bool clean = true;
          for (size_t i = 0; i < operands.size(); ++i) {
            bool covers_slice = lo >= fps[i].first && hi <= fps[i].second;
            bool overlaps = !(hi <= fps[i].first || lo >= fps[i].second);
            if (covers_slice) {
              cover = operands[i];
              ++covers;
            } else if (overlaps) {
              clean = false;  // straddles -> distribute below (Or/disjoint-Sum only)
            }
          }
          if (covers == 1 && clean) {
            res = self(self, cover, lo, hi, depth + 1);
          } else if (covers == 0 && clean) {
            res = livehd::graph_util::create_const(*g, *Dlop::create_integer(0));  // slice outside every operand
          }
        }
      }
      if (usable && res.is_invalid()) {
        // distribute the slice over every operand; a Sum only reaches here
        // when proven disjoint (rebuilt as Or).
        std::vector<hhds::Pin_class> parts;
        bool ok = true;
        for (auto& d : operands) {
          if (op == Ntype_op::Or) {
            // Global pack disjointness is unnecessary for a local OR slice:
            // an operand whose proven nonzero footprint does not overlap
            // [lo,hi) contributes exactly zero here. This is crucial when an
            // unrelated output field has overlapping OR contributors but the
            // requested input field has one clean driver (XSCore LruStateGen's
            // packed io word).
            auto f = footprint(footprint, d, 0);
            if (f.first >= 0 && (hi <= f.first || lo >= f.second)) {
              continue;
            }
          }
          auto r = self(self, d, lo, hi, depth + 1);
          if (r.is_invalid()) {
            ok = false;
            break;
          }
          parts.push_back(r);
        }
        if (ok && parts.empty()) {
          res = livehd::graph_util::create_const(*g, *Dlop::create_integer(0));
        } else if (ok) {
          auto n = gu::create_typed_node(*g, op == Ntype_op::Sum ? Ntype_op::Or : op);
          ++created;
          for (auto& pp : parts) {
            pp.connect_sink(livehd::graph_util::setup_sink_pid(n, static_cast<hhds::Port_id>(0)));
          }
          auto dp = n.create_driver_pin(0);
          gu::set_ubits(dp, w);
          res = dp;
        }
      }
    } else if (op == Ntype_op::SHL) {
      auto kd = drv_at(m, 1);
      if (kd.is_const()) {
        const auto& kc = gu::const_of(kd);
        if (!kc.has_unknowns() && !kc.is_negative() && kc.is_just_i64()) {
          int k = static_cast<int>(kc.to_just_i64());
          if (hi <= k) {
            res = livehd::graph_util::create_const(*g, *Dlop::create_integer(0));
          } else if (lo >= k) {
            res = self(self, drv_at(m, 0), lo - k, hi - k, depth + 1);
          } else {
            // straddle: bits [lo,k) are zero; the rest is x[0, hi-k) shifted up
            auto low = self(self, drv_at(m, 0), 0, hi - k, depth + 1);
            if (!low.is_invalid()) {
              auto n = gu::create_typed_node(*g, Ntype_op::SHL);
              ++created;
              low.connect_sink(livehd::graph_util::setup_sink_pid(n, static_cast<hhds::Port_id>(0)));
              livehd::graph_util::create_const(*g, *Dlop::create_integer(k - lo))
                  .connect_sink(livehd::graph_util::setup_sink_pid(n, static_cast<hhds::Port_id>(1)));
              auto dp = n.create_driver_pin(0);
              gu::set_ubits(dp, w);
              res = dp;
            }
          }
        }
      } else if (const auto range = amount_range(amount_range, kd, 0); range && range->first >= 0 && range->second <= kMaxShift) {
        // A runtime amount in [first, second]: bits [lo-second, hi-first) of the operand can get here, shifted by the rest.
        const int from = std::max(0, lo - range->second);
        const int to = hi - range->first;
        if (to <= from) {
          res = gu::create_const(*g, *Dlop::create_integer(0));
        } else if (const auto src = self(self, drv_at(m, 0), from, to, depth + 1); !src.is_invalid()) {
          if (const auto by = amount(self, kd, depth); !by.is_invalid()) {
            res = bits_at(shift(Ntype_op::SHL, src, by, to - from + range->second), lo - from, w);
          }
        }
      }
    } else if (op == Ntype_op::SRA) {
      auto kd = drv_at(m, 1);
      if (kd.is_const()) {
        const auto& kc = gu::const_of(kd);
        if (!kc.has_unknowns() && !kc.is_negative() && kc.is_just_i64()) {
          // bits [lo,hi) of an arithmetic right shift are bits [lo+k,hi+k) of
          // the operand -- exact for ANY sign (Get_mask reads the conceptual
          // two's-complement value, whose sign replication matches sra's fill).
          int k = static_cast<int>(kc.to_just_i64());
          res = self(self, drv_at(m, 0), lo + k, hi + k, depth + 1);
        } else if (split_dbg) {
          std::print(stderr, "split[dbg]:   sra amount const but unknowns/neg/wide\n");
        }
      } else if (const auto range = amount_range(amount_range, kd, 0); range && range->first >= 0 && range->second <= kMaxShift) {
        // A runtime amount in [first, second]: only bits [lo+first, hi+second)
        // of the operand can get here. Shift those, put back at bit `first`.
        const auto [first, last] = *range;
        auto src = self(self, drv_at(m, 0), lo + first, hi + last, depth + 1);
        const auto by = src.is_invalid() ? src : amount(self, kd, depth);
        if (!by.is_invalid()) {
          const int span = w + last - first;
          if (first > 0) {
            src = shift(Ntype_op::SHL, src, gu::create_const(*g, *Dlop::create_integer(first)), span + first);
          }
          res = bits_at(shift(Ntype_op::SRA, src, by, span), 0, w);
        }
      } else if (split_dbg) {
        std::print(stderr, "split[dbg]:   sra amount NON-CONST (dynamic shift)\n");
      }
    } else if (op == Ntype_op::Sext) {
      // Sext(a, b) keeps bits [0,b) of `a` and fills everything at or above b
      // with a COPY of bit b-1 (the cell's `b` is the kept bit COUNT -- the
      // same convention cgen_verilog documents and cprop's
      // Sext(Sext(X,a),b) == Sext(X,min(a,b)) rule assumes). Both halves are
      // reads of `a` ALONE, so a slice walks straight through. Sext was the one
      // op on the sext -> get_mask -> sra -> shl chain legalize reports for the
      // CVA6 MMU with no arm here, so every descent into that SCC died at the
      // first sign extend.
      auto bd = drv_at(m, 1);
      if (bd.is_const()) {
        const auto& bc = gu::const_of(bd);
        if (!bc.has_unknowns() && !bc.is_negative() && bc.is_just_i64() && bc.to_just_i64() >= 1 && bc.to_just_i64() <= (1 << 28)) {
          const int b = static_cast<int>(bc.to_just_i64());
          const auto src = drv_at(m, 0);
          // The operand's OWN width also bounds the pass-through. `b` is the
          // kept bit COUNT and may exceed bits(a): Op_Sext with n > a.width is
          // a real shape -- LGraphModel's `eval_op` carries an arm for exactly
          // it -- and there it ZERO-fills, because `mk_bv n (bv_uint a)` is
          // unsigned. Resolving the slice against a signed operand pin would
          // sign-replicate instead, so the two sides would disagree on the fill
          // for a slice landing in [bits(a), b). Staying inside the operand's
          // width makes the question moot; a slice past it falls through to the
          // straddle case and stays unresolved, which is the safe answer.
          const int aw = src.is_invalid() ? 0 : static_cast<int>(gu::bits_of(src));
          if (hi <= b && hi <= aw) {
            res = self(self, src, lo, hi, depth + 1);  // wholly inside the kept bits
          } else if (lo >= b) {
            // wholly above the sign: every requested bit IS bit b-1 of `a`
            auto sgn = self(self, src, b - 1, b, depth + 1);
            if (!sgn.is_invalid()) {
              if (w == 1) {
                res = sgn;
              } else {
                // replicate: Sext(sgn,1) is all-ones exactly when sgn is 1, and
                // the And re-packs it to the requested unsigned width
                auto rep = gu::create_typed_node(*g, Ntype_op::Sext);
                ++created;
                sgn.connect_sink(livehd::graph_util::setup_sink_pid(rep, static_cast<hhds::Port_id>(0)));
                livehd::graph_util::create_const(*g, *Dlop::create_integer(1))
                    .connect_sink(livehd::graph_util::setup_sink_pid(rep, static_cast<hhds::Port_id>(1)));
                auto rp = rep.create_driver_pin(0);
                gu::set_sbits(rp, w + 1);
                auto n = gu::create_typed_node(*g, Ntype_op::And);
                ++created;
                rp.connect_sink(livehd::graph_util::setup_sink_pid(n, static_cast<hhds::Port_id>(0)));
                livehd::graph_util::create_const(*g, gu::mask_window_const(0, w))
                    .connect_sink(livehd::graph_util::setup_sink_pid(n, static_cast<hhds::Port_id>(0)));
                auto dp = n.create_driver_pin(0);
                gu::set_ubits(dp, w);
                res = dp;
              }
            }
          } else if (split_dbg) {
            // [lo,b) kept + [b,hi) sign-filled. A 1-bit read -- what this chain
            // actually asks for -- can never land here, so leave it unresolved
            // rather than grow a concat whose value equality no test pins yet.
            std::print(stderr, "split[dbg]:   sext slice straddles the sign at b={}\n", b);
          }
        } else if (split_dbg) {
          std::print(stderr, "split[dbg]:   sext width const but unknowns/neg/zero/wide\n");
        }
      } else if (split_dbg) {
        std::print(stderr, "split[dbg]:   sext width NON-CONST\n");
      }
    } else if (op == Ntype_op::Mux) {
      // Distribute the slice through the arms: Get_mask(mux(s, xs...), m) ==
      // mux(s, Get_mask(x, m)...) -- the mux picks one arm's bit pattern, so
      // bits [lo,hi) of the result are bits [lo,hi) of the picked arm (the
      // BlockCipherModule/round-chaining shape: a packed word driven by a Mux
      // whose arms pack a field computed from a slice of the same word). The
      // selector is NOT sliced (it picks the same arm either way); an on-cycle
      // selector resolves as its own full-width slice (sound for an unsigned
      // pin: Get_mask[0, sig) of an unsigned value is the value).
      // Bits that no arm changes do not depend on the selector.
      {
        std::vector<std::pair<hhds::Port_id, hhds::Pin_class>> arms;
        bool ok = true;
        // SNAPSHOT: `self` RECURSES and creates nodes/edges in `g` -- the very
        // graph `m` lives in -- so a lazy view over live pin storage would be
        // invalidated mid-walk. inp_edges() materialized, and this must too.
        for (auto sink : m.inp_pins_snapshot()) {
          if (static_cast<uint32_t>(sink.get_port_id()) == 0) {
            continue;  // selector (Mux is NOT banked: pid 0 is the role)
          }
          auto r = self(self, sink.get_driver_pin(), lo, hi, depth + 1);
          if (r.is_invalid()) {
            ok = false;
            break;
          }
          arms.emplace_back(sink.get_port_id(), r);
        }
        hhds::Pin_class rsel;
        if (ok && arms.size() > 1 && same_value(arms)) {
          res = arms.front().second;
        } else if (const auto sel = ok ? drv_at(m, 0) : hhds::Pin_class{}; !sel.is_invalid()) {
          if (sel.is_const() || !in_cycle.contains(sel.get_master_node())) {
            rsel = sel;
          } else if (gu::is_unsign(sel)) {
            int sb = gu::bits_of(sel);
            rsel = self(self, sel, 0, std::max(1, sb), depth + 1);
          }
        }
        if (!rsel.is_invalid() && !arms.empty()) {
          auto n = gu::create_typed_node(*g, Ntype_op::Mux);
          ++created;
          rsel.connect_sink(livehd::graph_util::setup_sink_pid(n, static_cast<hhds::Port_id>(0)));
          for (auto& [pid, ap] : arms) {
            ap.connect_sink(n.create_sink_pin(pid));
          }
          auto dp = n.create_driver_pin(0);
          gu::set_ubits(dp, w);
          res = dp;
        }
      }
    } else if (op == Ntype_op::Hotmux) {
      const auto control_end = gu::hotmux_control_end(m);
      std::vector<std::pair<hhds::Port_id, hhds::Pin_class>> ins;
      bool ok = true;
      bool fallback = false;
      const auto sinks = m.inp_pins_snapshot();
      for (const auto& sink : sinks) {
        const auto pid = sink.get_port_id();
        if (gu::is_hotmux_control(pid, control_end)) {
          continue;
        }
        fallback |= pid >= control_end;
        auto r = self(self, sink.get_driver_pin(), lo, hi, depth + 1);
        if (r.is_invalid()) {
          ok = false;
          break;
        }
        ins.emplace_back(pid, r);
      }
      const bool same = ok && fallback && same_value(ins);  // as in the Mux above: no control decides these bits
      if (same) {
        res = ins.front().second;
      }
      for (const auto& sink : sinks) {
        const auto pid = sink.get_port_id();
        if (!ok || same || !gu::is_hotmux_control(pid, control_end)) {
          continue;
        }
        const auto d = sink.get_driver_pin();
        hhds::Pin_class r;
        if (d.is_const() || !in_cycle.contains(d.get_master_node())) {
          r = d;
        } else if (gu::is_unsign(d)) {
          r = self(self, d, 0, std::max(1, static_cast<int>(gu::bits_of(d))), depth + 1);
        }
        ok = !r.is_invalid();
        ins.emplace_back(pid, r);
      }
      if (ok && !same && !ins.empty()) {
        auto n = gu::create_typed_node(*g, Ntype_op::Hotmux);
        ++created;
        for (auto& [pid, p] : ins) {
          p.connect_sink(livehd::graph_util::setup_sink_pid(n, pid));
        }
        auto dp = n.create_driver_pin(0);
        gu::set_ubits(dp, w);
        res = dp;
      }
    } else if (op == Ntype_op::Rxor || op == Ntype_op::Popcount) {
      const int count = gu::reduction_count(m);
      const int width = op == Ntype_op::Rxor ? 1 : std::max(1, static_cast<int>(std::bit_width(static_cast<unsigned>(count))));
      if (count == 0 || lo >= width) {
        res = gu::create_const(*g, *Dlop::create_integer(0));
      } else {
        // Every result bit depends only on the explicit selected window.
        auto source = self(self, drv_at(m, 0), 0, count, depth + 1);
        if (!source.is_invalid()) {
          auto reduced = gu::create_typed_node(*g, op);
          ++created;
          source.connect_sink(livehd::graph_util::setup_sink_pid(reduced, 0));
          drv_at(m, 1).connect_sink(livehd::graph_util::setup_sink_pid(reduced, 1));
          auto output = reduced.create_driver_pin(0);
          gu::set_ubits(output, width);
          res = lo == 0 && hi >= width ? output : slice_node(output);
        }
      }
    } else if (op == Ntype_op::EQ || op == Ntype_op::Ror) {
      // Equality and reduce-OR have a one-bit control result, but unlike
      // bit-parallel ops that bit depends on every operand bit. Rebuild only
      // when each on-cycle operand resolves as its COMPLETE unsigned value.
      // This covers
      // packed-slice predicates used as Mux selectors (the XSCore Btb/PreDecode
      // tail) and packed reduction trees without treating a partial operand
      // as the complete value.
      if (lo >= 1) {
        res = livehd::graph_util::create_const(*g, *Dlop::create_integer(0));
      } else {
        std::vector<hhds::Pin_class> operands;
        bool ok = true;
        // SNAPSHOT: `self` recurses and creates nodes in `g` below.
        for (auto sink : m.inp_pins_snapshot()) {
          // BANK, not the raw sink pid -- the same defect this file already
          // carries a note about at the Or/And/Xor/Sum pack above. EQ and Ror
          // are SINGLE-bank commutative ops, so operand k now owns pid k; the
          // old `pid != 0` test was unsatisfiable past the first operand and
          // silently killed every EQ/Ror rebuild.
          if (Ntype::sink_bank(op, sink.get_port_id()) != 0) {
            ok = false;
            break;
          }
          auto d = sink.get_driver_pin();
          if (!d.is_const() && in_cycle.contains(d.get_master_node())) {
            const int db = gu::bits_of(d);
            int whole_w = 0;
            if (gu::is_unsign(d) && db > 0) {
              whole_w = std::max(1, db);
            } else {
              // A signed-typed masked value is still exactly reconstructible
              // when footprint proves it nonnegative and zero above hi.
              auto f = footprint(footprint, d, 0);
              if (f.first >= 0) {
                whole_w = std::max(1, f.second);
              }
            }
            if (whole_w == 0) {
              if (split_dbg) {
                std::print(stderr, "split[dbg]:   control operand {} bits={} unsigned={} has no complete bound\n",
                           Ntype::get_name(gu::type_op_of(d.get_master_node())), db, gu::is_unsign(d));
              }
              ok = false;
              break;
            }
            d = self(self, d, 0, whole_w, depth + 1);
            if (split_dbg) {
              std::print(stderr, "split[dbg]:   control operand complete width={} -> {}\n", whole_w, d.is_invalid() ? "FAIL" : "ok");
            }
          }
          if (d.is_invalid()) {
            ok = false;
            break;
          }
          operands.push_back(d);
        }
        if (ok && !operands.empty()) {
          auto n = gu::create_typed_node(*g, op);
          ++created;
          for (auto& d : operands) {
            d.connect_sink(livehd::graph_util::setup_sink_pid(n, static_cast<hhds::Port_id>(0)));
          }
          auto dp = n.create_driver_pin(0);
          gu::set_ubits(dp, 1);  // unsigned boolean
          res = dp;
        }
      }
    } else if (op == Ntype_op::Not) {
      // bits of ~x at [lo,hi) = complement of x's bits there, re-masked to w
      auto r = self(self, drv_at(m, 0), lo, hi, depth + 1);
      if (!r.is_invalid()) {
        auto n1 = gu::create_typed_node(*g, Ntype_op::Not);
        ++created;
        r.connect_sink(livehd::graph_util::setup_sink_pid(n1, static_cast<hhds::Port_id>(0)));
        auto np = n1.create_driver_pin(0);
        gu::set_sbits(np, w + 1);
        auto n2 = gu::create_typed_node(*g, Ntype_op::And);
        ++created;
        np.connect_sink(livehd::graph_util::setup_sink_pid(n2, static_cast<hhds::Port_id>(0)));
        livehd::graph_util::create_const(*g, gu::mask_window_const(0, w)).connect_sink(livehd::graph_util::setup_sink_pid(n2, static_cast<hhds::Port_id>(0)));
        auto dp = n2.create_driver_pin(0);
        gu::set_ubits(dp, w);
        res = dp;
      }
    } else if (op == Ntype_op::Get_mask) {
      // A Get_mask output is a NON-NEGATIVE packed value of its extraction
      // width, so a slice reaching ABOVE that width reads zeros: cap the
      // recursion instead of failing (the sbox chains read bit k of narrower
      // extractions all the time).
      if (const auto window = gu::bit_range(m)) {
        const auto [a, b] = *window;
        const int width = b - a;
        if (lo >= width) {
          res = gu::create_const(*g, *Dlop::create_integer(0));
        } else {
          res = self(self, drv_at(m, 0), a + lo, a + std::min(hi, width), depth + 1);
        }
      }
    } else if (op == Ntype_op::Set_mask) {
      // A Set_mask rewrites ONLY the bits inside its own constant lane, so a
      // slice resolves to exactly ONE source: the base `a` when disjoint from
      // the lane, the written `value` when contained in it. This is the same
      // pair of rules cprop applies while walking a Set_mask `a`-chain
      // (pass/cprop/cprop.cpp) — ported here so an O0 graph, which never runs
      // cprop, can dissolve the packed field-write chain too.
      //
      // The chain is what manufactures the false loop: `c.f0 = …; c.f1 = …`
      // on one packed net lowers to Set_mask(Set_mask(base,…),…), and a read
      // of f0 binds to the LAST version — so if f1's value depends on that
      // read the word-level graph closes a cycle the bit-level DAG does not
      // have. Walking the slice down to the version that wrote its own lane is
      // what the per-leaf (flattened) form would have given for free.
      auto md = drv_at(m, 2);
      if (md.is_const()) {
        if (auto window = gu::bit_range(m); window) {
          const auto [a, b] = *window;
          if (hi <= a || lo >= b) {
            res = self(self, drv_at(m, 0), lo, hi, depth + 1);  // disjoint lane: `a` is untouched here
          } else {
            // Inside the lane the slice reads back exactly what `value` put
            // there, LSB-aligned to the lane's low bit. Guard on a bounded
            // NON-NEGATIVE footprint — that is what makes the two forms agree
            // ABOVE `value`'s significant width (Get_mask reads 0 there, and a
            // zero-extended `value` is what the lane holds). The bits of a
            // slice that lie beside the lane come from the operand.
            const auto vd = drv_at(m, 4);
            bool ok = !vd.is_invalid() && footprint(footprint, vd, 0).first >= 0;
            std::vector<std::pair<hhds::Pin_class, int>> parts;
            const auto add = [&](const hhds::Pin_class& from, int first, int last, int base) {
              if (ok && first < last) {
                parts.emplace_back(self(self, from, first - base, last - base, depth + 1), first - lo);
                ok = !parts.back().first.is_invalid();
              }
            };
            add(vd, std::max(lo, a), std::min(hi, b), a);
            add(drv_at(m, 0), lo, std::min(hi, a), 0);
            add(drv_at(m, 0), std::max(lo, b), hi, 0);
            if (ok) {
              res = join(parts, w);
            }
          }
        }
      }
    } else if (op == Ntype_op::Concat) {
      // The cheapest pack to dissolve, because the cell CARRIES its lane table:
      // bits [lo,hi) come only from the lanes whose windows they land in, at a
      // known re-based position. None of the footprint/disjointness proof the
      // Or-of-SHL spelling needs applies -- lane i owning exactly
      // [offset_i, offset_i + width_i) is a cell invariant.
      //
      // Unlike the Set_mask arm above there is NO "value must be non-negative"
      // guard: a lane holds `value mod 2^w`, i.e. value's low w bits as spelled
      // in two's complement, and Get_mask reads those same conceptual
      // two's-complement bits, so the two forms already agree for a negative or
      // over-wide lane. A straddling read is handled (not refused) so that a
      // frontend emitting Concat is never WEAKER than the hand-spelled Or/SHL
      // pack, whose straddles the SHL arm already splits.
      auto lanes = gu::concat_lanes(m);
      std::vector<std::pair<hhds::Pin_class, int>> parts;  // resolved pieces and where in [lo,hi) each one starts
      bool ok = !lanes.empty();                            // empty == malformed cell: fail closed
      for (const auto& l : lanes) {
        const int l_lo = static_cast<int>(l.offset);
        const int l_hi = l_lo + static_cast<int>(l.width);
        if (hi <= l_lo || lo >= l_hi) {
          continue;  // this lane's window does not intersect the slice
        }
        const int a = std::max(lo, l_lo);
        const int b = std::min(hi, l_hi);
        auto r = self(self, l.value, a - l_lo, b - l_lo, depth + 1);
        if (r.is_invalid()) {
          ok = false;
          break;
        }
        parts.emplace_back(r, a - lo);
      }
      if (ok && parts.empty()) {
        // entirely above the top lane: the result is non-negative and bounded
        // by the lane sum, so those bits read as exact zeros
        res = livehd::graph_util::create_const(*g, *Dlop::create_integer(0));
      } else if (ok) {
        res = join(parts, w);
      }
    }
    if (split_dbg && res.is_invalid()) {
      std::print(stderr, "split[dbg]: unresolved {} [{},{}) depth={}\n", Ntype::get_name(op), lo, hi, depth);
    }
    if (!res.is_invalid() || cap_hit == cap_before) {
      // memoize successes always; memoize failures only when NOT tainted by a
      // depth/creation cap in this subtree (a shallower entry may still succeed)
      memo.emplace(key, res);
    }
    return res;
  };

  // ---- collect on-cycle bit-field readers -----------------------------------
  // (a) constant Get_mask slice-reads; (b) `(w >> k) & m` spelled as
  // And(SRA(w, const k), const 2^j-1) -- the other reader form the slang->prp
  // regeneration emits. Mutation is deferred so the analysis sees a stable
  // graph (created helper nodes are new and never on the cycle).
  std::vector<std::tuple<hhds::Node_class, hhds::Pin_class, int>> gm_rewires;                // (reader, resolved, new mask)
  std::vector<std::tuple<hhds::Node_class, hhds::Pin_class, hhds::Pin_class>> and_rewires;   // (And, old SRA driver, resolved)
  std::vector<std::tuple<hhds::Node_class, hhds::Pin_class, hhds::Pin_class>> sext_rewires;  // (Sext, old operand, resolved)
  int unresolved_on_cycle = 0;                                                               // on-cycle bit-field reads we could not dissolve (diagnostic)
  unsigned any_stop_reasons = 0;                                                             // ... and WHICH limit stopped them (kStop* bits)
  for (auto& R : comb_nodes) {                                                               // == in_cycle, sorted for a deterministic visit order
    created = 0;                                                                             // per-reader budget: this read pays only for its own subtree
    cap_hit = false;  // per-reader cap-taint detection (the memoization guard in resolve)
    // Per-reader too, and for the same reason `cap_hit` is: a descent that was
    // refused once and then succeeded from a shallower frame still set its bit,
    // so carrying the bits across readers would attribute an EARLIER read's
    // recovered refusal to whichever later read actually failed -- reintroducing
    // by accumulation exactly the conflation this enum exists to remove.
    stop_reasons = 0;
    auto rop = gu::type_op_of(R);
    if (rop == Ntype_op::Get_mask) {
      const auto window = gu::bit_range(R);
      if (!window || window->second > (1 << 28)) {
        continue;  // not a bit-field slice
      }
      const auto [rlo, rhi] = *window;
      auto vd = drv_at(R, 0);
      if (vd.is_invalid() || vd.is_const()) {
        continue;
      }
      auto res = resolve(resolve, vd, rlo, rhi, 0);
      if (res.is_invalid()) {
        ++unresolved_on_cycle;
        any_stop_reasons |= stop_reasons;
        continue;
      }
      gm_rewires.emplace_back(R, res, rhi - rlo);
    } else if (rop == Ntype_op::And) {
      // exactly two operands: a const 2^j-1 mask and an SRA(word, const k)
      hhds::Pin_class cpin, other;
      int nins = 0;
      bool bad = false;
      for (auto sink : R.inp_sorted_pins()) {  // read-only walk
        auto drv = sink.get_driver_pin();
        ++nins;
        if (drv.is_const()) {
          if (cpin.is_invalid()) {
            cpin = drv;
          } else {
            bad = true;
          }
        } else if (other.is_invalid()) {
          other = drv;
        } else {
          bad = true;
        }
      }
      if (bad || nins != 2 || cpin.is_invalid() || other.is_invalid()) {
        continue;
      }
      const auto& cc = gu::const_of(cpin);
      if (cc.has_unknowns() || cc.is_negative()) {
        continue;
      }
      int cl = cc.get_first_bit_set();
      int ch = cc.get_last_bit_set();
      if (cl != 0 || ch < 0 || cc.popcount() != ch - cl + 1) {
        continue;  // need a contiguous-from-0 mask
      }
      int j = ch + 1;
      auto sm = other.get_master_node();
      int k = 0;
      auto wd = other;  // direct `w & m` read of the packed word (no shift)
      if (gu::type_op_of(sm) == Ntype_op::SRA) {
        auto kd = drv_at(sm, 1);
        if (kd.is_invalid() || !kd.is_const()) {
          continue;
        }
        const auto& kc = gu::const_of(kd);
        if (kc.has_unknowns() || kc.is_negative() || !kc.is_just_i64()) {
          continue;
        }
        k = static_cast<int>(kc.to_just_i64());
        wd = drv_at(sm, 0);
        if (wd.is_invalid()) {
          continue;
        }
      }
      auto res = resolve(resolve, wd, k, k + j, 0);
      if (split_dbg) {
        std::print(stderr, "split[dbg]: And-reader j={} k={} sra={} -> {}\n", j, k, gu::type_op_of(sm) == Ntype_op::SRA, res.is_invalid() ? "FAIL" : "ok");
      }
      if (res.is_invalid()) {
        ++unresolved_on_cycle;
        any_stop_reasons |= stop_reasons;
        continue;
      }
      and_rewires.emplace_back(R, other, res);
    } else if (rop == Ntype_op::Sext) {
      // (c) Sext(w, n) or Sext(SRA(w, const k), n): the SIGNED field w[k +: n].
      //
      // Forms (a) and (b) both zero-extend, so neither can spell a read that
      // KEEPS its sign; yosys emits this instead, and CSR files are full of it.
      // The pass used to walk straight past the shape -- not a refusal, an
      // unrecognised form, which is why it could warn about nothing while the
      // cycle survived into pass.lean.
      auto nd = drv_at(R, 1);
      if (nd.is_invalid() || !nd.is_const()) {
        continue;  // non-constant sign position
      }
      const auto& nc = gu::const_of(nd);
      if (nc.has_unknowns() || nc.is_negative() || !nc.is_just_i64()) {
        continue;
      }
      // VALIDATE AT 64 BITS, NARROW AFTERWARDS. A constant wider than `int`
      // wraps on the cast -- a positive 2^40 sign position becomes 0 -- and
      // `k + n` can overflow before any range test sees it. Both are silent,
      // and both would hand `resolve` a slice that is not the field.
      const int64_t n64 = nc.to_just_i64();
      auto vd = drv_at(R, 0);
      if (vd.is_invalid() || vd.is_const()) {
        continue;
      }
      int64_t k64 = 0;
      auto wd = vd;  // direct `$signed(w[0 +: n])` with no shift
      auto sm = vd.get_master_node();
      if (gu::type_op_of(sm) == Ntype_op::SRA) {
        auto kd = drv_at(sm, 1);
        if (kd.is_invalid() || !kd.is_const()) {
          continue;  // dynamic shift: the field position is not a constant
        }
        const auto& kc = gu::const_of(kd);
        if (kc.has_unknowns() || kc.is_negative() || !kc.is_just_i64()) {
          continue;
        }
        k64 = kc.to_just_i64();
        wd = drv_at(sm, 0);
        if (wd.is_invalid() || wd.is_const()) {
          continue;
        }
      }
      // OUT OF RANGE IS A REFUSAL, not a zero fill. Above the packed word's own
      // width an arithmetic shift yields the word's replicated SIGN, and
      // `resolve`'s Or/footprint descent would answer "outside every operand ->
      // zero" instead. That is only the same answer for a non-negative word, so
      // reading past the end is declined rather than guessed.
      //
      // `k > wb - n` and not `k + n > wb`: the sum can overflow, the difference
      // cannot once `0 < n <= wb` is already proved.
      const int64_t wb64 = static_cast<int64_t>(gu::bits_of(wd));
      if (wb64 <= 0 || n64 <= 0 || n64 > wb64 || k64 < 0 || k64 > wb64 || k64 > wb64 - n64) {
        if (split_dbg) {
          std::print(stderr, "split[dbg]: Sext-reader REFUSE k={} n={} word_bits={} (out of range)\n", k64, n64, wb64);
        }
        continue;
      }
      const int n = static_cast<int>(n64);  // both now proved to lie in [1, wb]
      const int k = static_cast<int>(k64);
      const int wb = static_cast<int>(wb64);
      auto res = resolve(resolve, wd, k, k + n, 0);
      if (split_dbg) {
        std::print(stderr, "split[dbg]: Sext-reader n={} k={} sra={} word_bits={} -> {}\n", n, k, gu::type_op_of(sm) == Ntype_op::SRA, wb,
                   res.is_invalid() ? "FAIL" : "ok");
      }
      if (res.is_invalid()) {
        ++unresolved_on_cycle;
        any_stop_reasons |= stop_reasons;
        continue;
      }
      sext_rewires.emplace_back(R, vd, res);
    }
  }

  for (auto& [R, res, nm] : gm_rewires) {
    // SNAPSHOT before mutating: the body deletes the edge it stands on.
    for (auto sink : R.inp_pins_snapshot()) {
      auto pid = static_cast<uint32_t>(sink.get_port_id());
      if (pid == 0 || pid == 2 || pid == 3) {
        sink.del_sink(sink.get_driver_pin());  // drop this sink pin's one driver
      }
    }
    // resolve() returned the packed-down [0,w) slice, so the reader becomes a
    // low-w identity read: same value, same single-bit clamp semantics.
    res.connect_sink(livehd::graph_util::setup_sink_pid(R, static_cast<hhds::Port_id>(0)));
    gu::connect_bit_range(R, 0, nm);
  }
  for (auto& [A, oldd, res] : and_rewires) {
    // SNAPSHOT before mutating: the body deletes the edge it stands on.
    for (auto sink : A.inp_pins_snapshot()) {
      if (auto drv = sink.get_driver_pin(); drv == oldd) {
        sink.del_sink(drv);
      }
    }
    // And(res, 2^j-1) == res: the const mask stays, other SRA consumers keep
    // their (possibly still cyclic) reads and fail loudly if unresolvable.
    res.connect_sink(livehd::graph_util::setup_sink_pid(A, static_cast<hhds::Port_id>(0)));
  }
  for (auto& [S, oldd, res] : sext_rewires) {
    // SNAPSHOT before mutating: the body deletes the edge it stands on.
    for (auto sink : S.inp_pins_snapshot()) {
      if (auto drv = sink.get_driver_pin(); drv == oldd) {
        sink.del_sink(drv);
      }
    }
    // Sext(res, n) == Sext(SRA(word, k), n): resolve returned the field packed
    // down to [0,n), whose low n bits -- and therefore whose bit n-1 sign -- are
    // the same. The sign-position operand (pid 1) is untouched. Any other
    // consumer of the old SRA keeps its own read and fails loudly if it cannot
    // be resolved.
    res.connect_sink(livehd::graph_util::setup_sink_pid(S, static_cast<hhds::Port_id>(0)));
  }
  const int nrew = static_cast<int>(gm_rewires.size() + and_rewires.size() + sext_rewires.size());
  // Report the survivors to the caller (the iterating wrapper decides whether to
  // warn -- an intermediate round leaves nested reads unresolved only because the
  // next round's rewrites are not applied yet, so warning per pass would spam).
  unresolved_out = unresolved_on_cycle;
  stop_reasons_out = any_stop_reasons;
  if (nrew > 0) {
    // The edge rewires above only INCREMENTALLY patch forward_class's in-edge
    // counts; its cached Pass-2 deferral order was built while the graph still had
    // the (now-removed) cycle and would otherwise replay that stale, invalid
    // schedule. Re-stamping a touched node's UNCHANGED type forces a full rebuild
    // of the forward-traversal caches on the now-acyclic graph (same effect the
    // node/pin creation in flatten_false_loop_subs has for free), so the scheduler
    // re-derives a correct topological order.
    // Any rewired reader will do -- including a SIGNED-field (Sext) one: a round
    // whose only rewires are Sext readers left both other lists empty, and
    // `and_rewires.front()` on an empty vector crashed in get_type() (SoomRV SoC).
    auto R = !gm_rewires.empty()    ? std::get<0>(gm_rewires.front())
             : !and_rewires.empty() ? std::get<0>(and_rewires.front())
                                    : std::get<0>(sext_rewires.front());
    R.set_type(R.get_type());
  }
  return nrew;
}

// What one fixpoint run of the splitter ended up with. RETURNED rather than
// reported on the spot: the wrapper may run the walk twice (a shallow attempt on
// the caller's stack, then a deep one on a big-stack worker), and one call must
// not turn into two contradictory warnings.
struct Split_result {
  int total = 0;              // reads rewired
  int unresolved = 0;         // on-cycle reads the last pass could not dissolve
  unsigned stop_reasons = 0;  // OR of the kStop* bits
  int rounds = 0;             // fixpoint rounds ACTUALLY run
  bool fixpoint = false;
  bool cycle_gone = false;  // the scoped stop check (comb_pin_depends_on) proved the wire no longer depends on itself
};

// Is this `Sub` instance a PURE-COMB call -- is its whole callee CLOSURE
// state-free? Such an instance is NOT a scheduling boundary: it is ordinary
// combinational logic that merely happens to be spelled as a hierarchy edge,
// and a cycle running through it is a cycle NOW, not one that appears later
// when somebody dissolves the instance.
//
// Cutting a pure-comb Sub is what used to make lnast.tolg's per-wire splitter
// report NO self-dependency for a packed wire whose feedback threads through an
// instance (tests/equiv/selfref_thru_comb_sub): the backward cone stopped at the
// callee and never reached the wire's own buffer. The cycle then surfaced only
// once a writer flattened the instance, which is why the repair used to be
// re-derived over the whole graph. Seeing through the instance here resolves it
// at bind time instead, where the wire's driver is in hand.
//
// Both cycle questions in this file share this predicate on purpose -- the
// caller asking "did the split finish?" and the one asking "is a genuine self
// dependency left?" must not disagree about what a cycle is (see the header).
//
// A LOOP sub is never transparent: its body is a rolled occurrence standing for
// `count` replicas, not ordinary comb logic in the caller's schedule. A
// body-less black box (liberty cell, external IP) is likewise opaque.
using Sub_comb_cache = absl::flat_hash_map<hhds::Gid, bool>;

static bool sub_closure_is_comb(const std::shared_ptr<hhds::Graph>& cg, Sub_comb_cache& cache);

static bool sub_is_pure_comb(const hhds::Node_class& n, Sub_comb_cache& cache) {
  if (n.is_invalid() || n.is_loop_subnode()) {
    return false;
  }
  const auto gid = n.get_subnode_gid();
  if (auto it = cache.find(gid); it != cache.end()) {
    return it->second;
  }
  // Seed FALSE before recursing: a hierarchy that reaches itself is not a
  // transparent comb call, and the seed doubles as the recursion guard.
  cache.emplace(gid, false);
  const bool ok = sub_closure_is_comb(n.get_subnode_graph(), cache);
  cache[gid] = ok;
  return ok;
}

static bool sub_closure_is_comb(const std::shared_ptr<hhds::Graph>& cg, Sub_comb_cache& cache) {
  if (!cg) {
    return false;  // body-less black box: nothing to see through
  }
  for (auto n : cg->body().nodes()) {
    const auto op = type_op_of(n);
    if (op == Ntype_op::Memory || op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Fflop) {
      return false;
    }
    if (op == Ntype_op::Sub && !sub_is_pure_comb(n, cache)) {
      return false;
    }
  }
  return true;
}

// Which INPUT port ids of this `Sub` instance does its OUTPUT port `out_pid`
// depend on COMBINATIONALLY? Answered by walking backward inside the callee
// from that output's IO pin, cutting at state and recursing pin-accurately
// through nested instances.
//
// This is the PRECISE version of "see through a comb Sub". Modelling the
// instance as a crossbar (every output depends on every input) is safe when the
// answer only decides whether to ATTEMPT a split -- an over-approximation just
// widens the cone. It is NOT safe for comb_pin_depends_on below, which backs
// lnast.tolg's `combinational loop through wire` ERROR: the
// tests/equiv/sim_sub_nested_comb_feedback shape (`x = leaf(a,b)` independent of
// input `c`, parent feeds `x` back into `c`) has no bit-level cycle at all, and
// a crossbar reports one. Per-output-cone precision reports it correctly as
// acyclic.
//
// A LOOP sub stays opaque: its body is a rolled occurrence standing for `count`
// replicas, so its internal cones do not describe the caller's schedule. A
// body-less black box yields an empty set, i.e. a boundary -- which is exactly
// how every Sub used to be treated.
using Sub_dep_key = std::pair<hhds::Gid, uint32_t>;
using Sub_dep_cache = Comb_dependency_cache;

// The drivers of the inputs of Sub `n` that `deps` names, appended to `out` in
// no particular order (every caller computes a set or a reachability answer,
// which no visit order changes). `inputs` keeps each Sub's input drivers by
// port id for one walk: a walk reaches a large instance through many of its
// outputs, and rescanning every input pin per output dominated (XiangShan
// Backend).
using Sub_input_drivers = absl::flat_hash_map<hhds::Node_class, absl::flat_hash_map<uint32_t, hhds::Pin_class>>;
static void push_sub_input_drivers(const hhds::Node_class& n, const absl::flat_hash_set<uint32_t>& deps, Sub_input_drivers& inputs,
                                   std::vector<hhds::Pin_class>& out) {
  if (deps.empty()) {
    return;
  }
  auto [it, fresh] = inputs.try_emplace(n);
  if (fresh) {
    for (auto sink : n.inp_sorted_pins()) {
      it->second.emplace(static_cast<uint32_t>(sink.get_port_id()), sink.get_driver_pin());
    }
  }
  const auto& drivers = it->second;
  if (deps.size() <= drivers.size()) {
    for (const auto pid : deps) {
      if (const auto d = drivers.find(pid); d != drivers.end()) {
        out.push_back(d->second);
      }
    }
  } else {
    for (const auto& [pid, drv] : drivers) {
      if (deps.contains(pid)) {
        out.push_back(drv);
      }
    }
  }
}

static const absl::flat_hash_set<uint32_t>& sub_output_deps_ref(const hhds::Node_class& inst, uint32_t out_pid, Sub_dep_cache& cache);

static absl::flat_hash_set<uint32_t> sub_output_deps(const hhds::Node_class& inst, uint32_t out_pid, Sub_dep_cache& cache) {
  absl::flat_hash_set<uint32_t> res;
  if (inst.is_invalid() || inst.is_loop_subnode()) {
    return res;
  }
  const Sub_dep_key key{inst.get_subnode_gid(), out_pid};
  if (auto it = cache.find(key); it != cache.end()) {
    return it->second;
  }
  // Seed EMPTY before recursing: a hierarchy that reaches itself contributes no
  // new comb dependency, and the seed doubles as the recursion guard.
  cache.emplace(key, absl::flat_hash_set<uint32_t>{});

  auto cg = inst.get_subnode_graph();
  if (!cg) {
    return res;  // body-less black box: opaque, exactly as before
  }
  auto gio = cg->get_io();
  if (!gio) {
    return res;
  }
  absl::flat_hash_map<std::string, uint32_t> in_name2pid;
  for (const auto& d : gio->get_input_pin_decls()) {
    in_name2pid[d.name] = static_cast<uint32_t>(d.port_id);
  }
  std::string oname;
  for (const auto& d : gio->get_output_pin_decls()) {
    if (static_cast<uint32_t>(d.port_id) == out_pid) {
      oname = d.name;
      break;
    }
  }
  if (oname.empty()) {
    // An output the callee does not declare: fall back to the conservative
    // crossbar rather than silently reporting independence.
    for (const auto& [nm, pid] : in_name2pid) {
      res.insert(pid);
    }
    cache[key] = res;
    return res;
  }
  auto opin = cg->get_output_pin(oname);
  if (opin.is_invalid()) {
    cache[key] = res;
    return res;
  }

  // ONE pass for every output of this callee. Which input ports an output depends on is a fact about the
  // callee alone, and a caller asks for output after output (CVA6/XiangShan decode lanes: hundreds of
  // outputs of one large module): a backward walk per output walked the whole cone each time. Here a
  // dependency set (a bitset over the callee's input ports) is computed per driver pin, once, and the
  // cache is filled for every output port.
  std::vector<uint32_t> index_to_pid;
  absl::flat_hash_map<std::string, uint32_t> name_to_index;
  for (const auto& [nm, pid] : in_name2pid) {
    name_to_index.emplace(nm, static_cast<uint32_t>(index_to_pid.size()));
    index_to_pid.push_back(pid);
  }
  const size_t W = (index_to_pid.size() + 63) / 64 + 1;
  // An iterative Tarjan walk over the driver pins (a node per pin; its kids are
  // the drivers its value combinationally reads). Components close successors
  // first, so a component's set is its members' input bits OR the sets of the
  // components their kids sit in: exact backward reachability for every pin in
  // one pass, a combinational cycle sharing one set. (A post-order walk with a
  // per-output exact re-walk once a cycle showed up was quadratic on a large
  // cyclic callee: XiangShan Backend.)
  constexpr uint32_t kOpen = UINT32_MAX;
  Sub_input_drivers sub_inputs;  // push_sub_input_drivers, for this callee walk
  absl::flat_hash_map<hhds::Pin_class, uint32_t> id_of;
  std::vector<uint32_t> order;    // Tarjan index
  std::vector<uint32_t> low;      // Tarjan lowlink
  std::vector<uint32_t> comp_of;  // kOpen until its component closes
  std::vector<int64_t> leaf;      // input index, or -1
  std::vector<std::vector<uint32_t>> kid_ids;
  std::vector<uint32_t> tarjan;  // the Tarjan stack
  std::vector<uint64_t> bits;    // W words per component
  uint32_t n_comps = 0;
  struct Frame {
    uint32_t id = 0;
    std::vector<hhds::Pin_class> kids;
    size_t next = 0;
  };
  std::vector<Frame> stack;
  // A new node for pin d (not yet known), pushed as an open frame.
  const auto open = [&](const hhds::Pin_class& d) -> uint32_t {
    const auto id = static_cast<uint32_t>(order.size());
    id_of.emplace(d, id);
    order.push_back(id);
    low.push_back(id);
    comp_of.push_back(kOpen);
    leaf.push_back(-1);
    kid_ids.emplace_back();
    tarjan.push_back(id);
    Frame f;
    f.id = id;
    if (is_graph_input_pin(d)) {
      if (auto it = name_to_index.find(std::string{pin_name_of(d)}); it != name_to_index.end()) {
        leaf[id] = it->second;
      }
    } else if (auto dn = d.get_master_node(); !dn.is_invalid()) {
      const auto op = type_op_of(dn);
      if (op == Ntype_op::Memory || op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Fflop) {
        // state cuts the cone, so it contributes no comb dependency
      } else if (op == Ntype_op::Sub) {
        push_sub_input_drivers(dn, sub_output_deps_ref(dn, static_cast<uint32_t>(d.get_port_id()), cache), sub_inputs, f.kids);
      } else {
        for (auto sink : dn.inp_sorted_pins()) {
          f.kids.push_back(sink.get_driver_pin());
        }
      }
    }
    stack.push_back(std::move(f));
    return id;
  };
  const auto close = [&](uint32_t v) {
    if (low[v] != order[v]) {
      return;
    }
    const uint32_t c = n_comps++;
    bits.resize(static_cast<size_t>(n_comps) * W, 0);
    size_t first = tarjan.size();
    do {
      --first;
      comp_of[tarjan[first]] = c;
    } while (tarjan[first] != v);
    for (size_t k = first; k < tarjan.size(); ++k) {
      const auto m = tarjan[k];
      if (leaf[m] >= 0) {
        bits[c * W + static_cast<size_t>(leaf[m]) / 64] |= uint64_t{1} << (static_cast<size_t>(leaf[m]) % 64);
      }
      for (const auto w : kid_ids[m]) {
        const auto wc = comp_of[w];  // closed: in this component or a successor one
        if (wc != c) {
          for (size_t i = 0; i < W; ++i) {
            bits[c * W + i] |= bits[static_cast<size_t>(wc) * W + i];
          }
        }
      }
    }
    tarjan.resize(first);
  };
  // The component of pin d (walking whatever of its cone is new), or -1.
  const auto walk = [&](const hhds::Pin_class& d) -> int64_t {
    if (d.is_invalid() || d.is_const()) {
      return -1;
    }
    if (const auto it = id_of.find(d); it != id_of.end()) {
      return comp_of[it->second];  // closed: every walk ends with an empty stack
    }
    const auto root = open(d);
    while (!stack.empty()) {
      auto& f = stack.back();
      if (f.next < f.kids.size()) {
        const auto kid = f.kids[f.next++];
        if (kid.is_invalid() || kid.is_const()) {
          continue;
        }
        const auto v = f.id;
        if (const auto it = id_of.find(kid); it != id_of.end()) {
          const auto w = it->second;
          kid_ids[v].push_back(w);
          if (comp_of[w] == kOpen) {
            low[v] = std::min(low[v], order[w]);  // on the Tarjan stack: a cycle
          }
          continue;
        }
        kid_ids[v].push_back(static_cast<uint32_t>(order.size()));
        open(kid);  // invalidates f
        continue;
      }
      const auto v = f.id;
      stack.pop_back();
      close(v);
      if (!stack.empty()) {
        auto& parent = stack.back();
        low[parent.id] = std::min(low[parent.id], low[v]);
      }
    }
    return comp_of[root];
  };
  for (const auto& od : gio->get_output_pin_decls()) {
    auto opn = cg->get_output_pin(od.name);
    absl::flat_hash_set<uint32_t> deps;
    if (!opn.is_invalid()) {
      const auto c = walk(opn.get_driver_pin());  // a graph output pin is a sink: at most one driver
      if (c >= 0) {
        for (size_t k = 0; k < index_to_pid.size(); ++k) {
          if ((bits[static_cast<size_t>(c) * W + k / 64] >> (k % 64)) & 1) {
            deps.insert(index_to_pid[k]);
          }
        }
      }
    }
    const Sub_dep_key okey{inst.get_subnode_gid(), static_cast<uint32_t>(od.port_id)};
    if (okey == key) {
      res = deps;
    }
    cache[okey] = std::move(deps);
  }
  return res;
}

// sub_output_deps as a reference into the cache (it fills the cache for the
// key on every path): a hot caller must not copy a large set per visit. Valid
// until the next call that may insert into the cache.
static const absl::flat_hash_set<uint32_t>& sub_output_deps_ref(const hhds::Node_class& inst, uint32_t out_pid, Sub_dep_cache& cache) {
  static const absl::flat_hash_set<uint32_t> none;
  if (inst.is_invalid() || inst.is_loop_subnode()) {
    return none;
  }
  const Sub_dep_key key{inst.get_subnode_gid(), out_pid};
  if (const auto it = cache.find(key); it != cache.end()) {
    return it->second;
  }
  (void)sub_output_deps(inst, out_pid, cache);
  const auto it = cache.find(key);
  return it == cache.end() ? none : it->second;
}

bool comb_pin_depends_on(const hhds::Pin_class& driver, const hhds::Node_class& target, Comb_dependency_cache* dependencies) {
  if (driver.is_invalid() || target.is_invalid() || driver.is_const() || is_graph_input_pin(driver)) {
    return false;
  }
  // Restrict the precise backward walk to the target's parent-level fanout.
  // Treating each Sub as a crossbar is conservative here: absence proves
  // independence, while a possible path still needs the pin-accurate callee
  // check below. Without this filter a split wire in Backend repeatedly scans
  // large child output cones that cannot possibly reach this target.
  absl::flat_hash_set<hhds::Node_class> candidates;
  std::vector<hhds::Node_class> forward{target};
  while (!forward.empty()) {
    const auto n = forward.back();
    forward.pop_back();
    if (n.is_invalid() || (n != target && is_type_register(n)) || !candidates.insert(n).second) {
      continue;
    }
    for (auto out : n.out_sorted_pins()) {
      for (const auto& edge : out.out_edges()) {
        const auto next = edge.sink.get_master_node();
        if (!next.is_invalid() && type_op_of(next) != Ntype_op::IO) {
          forward.push_back(next);
        }
      }
    }
  }
  if (!candidates.contains(driver.get_master_node())) {
    return false;
  }

  // A PIN worklist, not a node one: crossing a Sub depends on WHICH output pin
  // the walk arrived through, and dedup must therefore be per pin.
  absl::flat_hash_set<hhds::Pin_class> seen;
  Sub_dep_cache local_dependencies;
  auto& dep_cache = dependencies ? *dependencies : local_dependencies;
  std::vector<hhds::Pin_class> work{driver};
  Sub_input_drivers sub_inputs;  // push_sub_input_drivers, for this walk
  while (!work.empty()) {
    auto d = work.back();
    work.pop_back();
    if (d.is_invalid() || d.is_const() || is_graph_input_pin(d) || !seen.insert(d).second) {
      continue;
    }
    auto n = d.get_master_node();
    if (n.is_invalid() || !candidates.contains(n)) {
      continue;
    }
    if (n == target) {
      return true;
    }
    const auto op = type_op_of(n);
    if (is_type_register(n)) {  // Flop/Latch/Fflop/Memory all cut the cone
      continue;
    }
    if (op == Ntype_op::Sub) {
      // Follow only the inputs this particular output actually depends on. An
      // empty set (loop sub, black box, state-fed output) leaves the instance a
      // boundary, which is how every Sub used to be treated.
      push_sub_input_drivers(n, sub_output_deps_ref(n, static_cast<uint32_t>(d.get_port_id()), dep_cache), sub_inputs, work);
      continue;
    }
    for (auto sink : n.inp_sorted_pins()) {
      work.push_back(sink.get_driver_pin());
    }
  }
  return false;
}

// `max_rounds` is the caller's round budget. The per-wire entry point can afford
// the full 16 because it hands over a scoped buffer/driver pair and stops the
// moment `comb_pin_depends_on` goes false. A caller with NO such stop condition
// must ask for ONE round instead: running the fixpoint blind keeps splitting
// long after the cycle is gone and leaves a chain of identity Get_masks behind.
// Every caller today is scoped (the whole-graph entry point that needed the
// one-round budget was deleted), so this only pins the contract.
static Split_result split_packed_selfref_wires_body(hhds::Graph* g, int max_depth, const absl::flat_hash_set<hhds::Node_class>* scoped_cycle,
                                                    const hhds::Node_class* scoped_buffer, const hhds::Pin_class* scoped_driver, int max_rounds = 16,
                                                    Comb_dependency_cache* dependencies = nullptr) {
  // Iterate to a fixpoint. Each pass defers its rewrites to the end, so a reader
  // whose value depends on ANOTHER reader (nested slice-of-slice packing, e.g.
  // Phr's io bundle read as `io#[..]#[..]`) can only resolve one nesting level per
  // pass. Loop until a pass rewrites nothing; a hard round cap is the safety net.
  Split_result r;
  for (; r.rounds < max_rounds; ++r.rounds) {
    const int n = split_selfref_pass(g, r.unresolved, r.stop_reasons, max_depth, scoped_cycle);
    r.total += n;
    if (scoped_buffer != nullptr && scoped_driver != nullptr && n > 0 && !comb_pin_depends_on(*scoped_driver, *scoped_buffer, dependencies)) {
      ++r.rounds;
      r.fixpoint = true;
      r.cycle_gone = true;
      break;
    }
    if (n == 0) {
      ++r.rounds;         // count the fixpoint round that proved there was nothing left
      r.fixpoint = true;  // ... and record WHY the loop ended
      break;              // cycle gone, or genuinely stuck
    }
  }
  return r;
}

void word_level_cycle_nodes(hhds::Graph* g, bool strict, absl::flat_hash_set<hhds::Node_class>& out, const absl::flat_hash_set<hhds::Class_index>* allowed) {
  namespace gu = livehd::graph_util;
  auto comb = [strict](const hhds::Node_class& n) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::IO) {
      return false;
    }
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
      return false;  // true state cuts in both models
    }
    if (op == Ntype_op::Memory || op == Ntype_op::Sub) {
      return strict;
    }
    return true;
  };
  std::vector<hhds::Node_class> nodes;
  absl::flat_hash_map<hhds::Node_class, int> indeg;
  absl::flat_hash_map<hhds::Node_class, std::vector<hhds::Node_class>> succ;
  for (auto n : g->body().nodes()) {
    if ((allowed == nullptr || allowed->contains(n.get_class_index())) && comb(n)) {
      nodes.push_back(n);
      indeg.try_emplace(n, 0);
    }
  }
  for (auto& n : nodes) {
    for (auto sink : n.inp_sorted_pins()) {  // read-only walk
      for (auto d : sink.get_driver_pins()) {
        if (d.is_invalid() || d.is_const()) {
          continue;
        }
        auto m = d.get_master_node();
        if (!indeg.contains(m)) {
          continue;  // the `contains` guard also drops boundary masters fast_class never lists
        }
        ++indeg[n];
        succ[m].push_back(n);
      }
    }
  }
  std::vector<hhds::Node_class> q;
  for (auto& [n, d] : indeg) {
    if (d == 0) {
      q.push_back(n);
    }
  }
  absl::flat_hash_set<hhds::Node_class> removed;
  while (!q.empty()) {
    auto n = q.back();
    q.pop_back();
    removed.insert(n);
    auto it = succ.find(n);
    if (it == succ.end()) {
      continue;
    }
    for (auto& sx : it->second) {
      if (--indeg[sx] == 0) {
        q.push_back(sx);
      }
    }
  }
  for (auto& n : nodes) {
    if (!removed.contains(n)) {
      out.insert(n);
    }
  }
}

void comb_emit_order(hhds::Graph* g, std::vector<hhds::Node_class>& order, absl::flat_hash_set<hhds::Node_class>* cut_subs,
                     std::vector<hhds::Node_class>* residual) {
  order.clear();
  if (cut_subs != nullptr) {
    cut_subs->clear();
  }
  if (residual != nullptr) {
    residual->clear();
  }
  if (g == nullptr) {
    return;
  }

  // The BACKEND's placement model, which is not the splitter's: a `Sub` is an
  // ordinary node here because an instance is one indivisible item in the
  // emitted schedule, and state/Memory/Clock_cell are sources because something
  // else drives their outputs.
  const auto placeable = [](const hhds::Node_class& n) {
    const auto op = type_op_of(n);  // is_type_register covers Memory too
    return op != Ntype_op::IO && op != Ntype_op::Clock_cell && !is_type_register(n);
  };

  std::vector<hhds::Node_class> nodes;
  absl::flat_hash_map<hhds::Node_class, int> idx;
  for (auto n : g->body().nodes()) {
    if (placeable(n)) {
      idx.emplace(n, static_cast<int>(nodes.size()));
      nodes.push_back(n);
    }
  }
  const int total = static_cast<int>(nodes.size());
  if (total == 0) {
    return;
  }

  std::vector<int> indeg(total, 0);
  std::vector<std::vector<int>> succ(total);
  for (int i = 0; i < total; ++i) {
    for (auto sink : nodes[i].inp_sorted_pins()) {  // read-only walk
      for (auto drv : sink.get_driver_pins()) {
        if (drv.is_invalid() || drv.is_const()) {
          continue;
        }
        auto d = drv.get_master_node();
        if (auto it = idx.find(d); it != idx.end() && it->second != i) {
          ++indeg[i];
          succ[it->second].push_back(i);
        }
      }
    }
  }

  // STABLE Kahn with a min-heap keyed by storage index, the same tie-break hhds
  // uses, so an already-topological input comes back verbatim.
  std::priority_queue<int, std::vector<int>, std::greater<>> ready;
  for (int i = 0; i < total; ++i) {
    if (indeg[i] == 0) {
      ready.push(i);
    }
  }
  std::vector<char> emitted(total, 0);
  int done = 0;
  while (done < total) {
    if (ready.empty()) {
      // Stalled on a word-level cycle. Force the lowest-index unemitted `Sub`
      // through: an instance boundary is where the emitter can legally break
      // the block, because the module item is a concurrent construct that the
      // simulator schedules for us. Nothing else in the cycle can be cut
      // without changing what the emitted RTL means.
      int cut = -1;
      for (int i = 0; i < total; ++i) {
        if (!emitted[i] && type_op_of(nodes[i]) == Ntype_op::Sub) {
          cut = i;
          break;
        }
      }
      if (cut < 0) {
        break;  // a genuine comb loop with no instance on it: report below
      }
      if (cut_subs != nullptr) {
        cut_subs->insert(nodes[cut]);
      }
      ready.push(cut);
    }
    const int i = ready.top();
    ready.pop();
    if (emitted[i]) {
      continue;
    }
    emitted[i] = 1;
    ++done;
    order.push_back(nodes[i]);
    for (const int sx : succ[i]) {
      if (--indeg[sx] == 0 && emitted[sx] == 0) {
        ready.push(sx);
      }
    }
  }
  if (done < total) {
    // A genuine comb loop with no instance on it. The nodes still have to be
    // EMITTED -- dropping them turns a mis-ordered always_comb into one that
    // never assigns those variables at all (an inferred latch / a constant X),
    // which is strictly worse than what `Node_order::forward` used to do: its
    // raw-index tail emitted the whole SCC, just without a dependency check.
    // Append them in ascending storage order, exactly that tail, and report
    // them through `residual` so the caller can still diagnose.
    for (int i = 0; i < total; ++i) {
      if (!emitted[i]) {
        order.push_back(nodes[i]);
        if (residual != nullptr) {
          residual->push_back(nodes[i]);
        }
      }
    }
  }
}

static int flatten_false_loop_subs_body(hhds::Graph* g, std::vector<std::string>* inlined_callees, bool include_multiinstance_cycles) {
  // A replicated Sub is never a false-loop target: dissolving one keeps a
  // single body copy and drops count-1 replicas (see graph/replica_desc.hpp).
  // Physical backends materialize it only in their private output state.
  namespace gu = livehd::graph_util;  // the lambdas below qualify with it

  // The whole CLOSURE must be state-free: nested comb Subs are fine (the clone
  // below re-instantiates them in `g` as ordinary pure-comb leaf instances --
  // the ExeUnitImp_4/Alu/AluDataModule shape), but any Flop/Latch/Fflop/Memory
  // anywhere makes inlining change state identity, so those are never touched.
  // Same predicate the cycle walks above use, so "can I dissolve this?" and
  // "should I have seen through this?" cannot drift apart.
  Sub_comb_cache sub_cache;

  auto driver_of = [](const hhds::Pin_class& sink) -> hhds::Pin_class {
    if (sink.is_invalid()) {
      return {};
    }
    return sink.get_driver_pin();  // exactly one driver per sink pin
  };

  // A Sub S is on a false loop iff a backward COMB walk from one of its input
  // drivers reaches S's own output (stopping at any other state/loop_last).
  //
  // The walk STOPS at every other Sub, deliberately. A ring that closes only
  // through two or three DIFFERENT instances is unschedulable for a consumer
  // whose model makes a comb callee ONE ATOMIC node — but no caller has that
  // model any more. `inou.cgen.sim` dissolves those rings by CALLEE
  // PARTITIONING (per-output-group `__settle_g<k>` methods) and `inou.cgen.verilog` schedules across the boundary read-only
  // (comb_emit_order); the callers left are pass.legalize (every compile) and
  // the LEC prep path. Traversing through instances would inline whole
  // multi-instance rings out of the emitted netlist AND — since this rewrites
  // in place — out of the shared library graph, which silently breaks the
  // hierarchical boundaries hier-LEC pairing and semdiff's sub-cutpoints key on.
  auto on_false_loop = [&](const hhds::Node_class& s) {
    absl::flat_hash_set<hhds::Node_class> seen;
    std::vector<hhds::Pin_class> stk;
    for (auto sink : s.inp_sorted_pins()) {  // read-only walk
      stk.push_back(sink.get_driver_pin());
    }
    while (!stk.empty()) {
      auto d = stk.back();
      stk.pop_back();
      if (d.is_invalid() || d.is_const()) {
        continue;
      }
      auto m = d.get_master_node();
      if (m == s) {
        return true;
      }
      auto op = gu::type_op_of(m);
      if (op == Ntype_op::Sub || op == Ntype_op::Memory || gu::is_type_register(m) || op == Ntype_op::IO) {
        continue;  // a real state boundary -- the loop does not thread through it
      }
      if (!seen.insert(m).second) {
        continue;
      }
      for (auto sink : m.inp_sorted_pins()) {
        stk.push_back(sink.get_driver_pin());
      }
    }
    return false;
  };

  // Fixpoint rounds: inlining one level can MOVE the false loop onto a nested
  // instance that just became a direct child (Alu -> AluDataModule), so rescan
  // until no on-false-loop comb-closure Sub remains (bounded).
  int flattened = 0;
  for (int round = 0; round < 8; ++round) {
    // Collect the eligible instances FIRST: a body with no ordinary Sub can
    // never have a target, and the strict cycle walk below is a full-graph
    // topological sort that would otherwise run once per round per definition.
    std::vector<hhds::Node_class> candidates;
    for (auto node : g->body().nodes()) {
      if (gu::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      if (node.is_loop_subnode()) {
        continue;  // count occurrences, not one — inlining here drops count-1 replicas
      }
      candidates.push_back(node);
    }
    if (candidates.empty()) {
      break;
    }
    absl::flat_hash_set<hhds::Node_class> strict_cycle;
    if (include_multiinstance_cycles) {
      word_level_cycle_nodes(g, /*strict=*/true, strict_cycle);
    }
    std::vector<hhds::Node_class> targets;
    for (const auto& node : candidates) {
      const bool selected = include_multiinstance_cycles ? strict_cycle.contains(node) : on_false_loop(node);
      if (!sub_closure_is_comb(node.get_subnode_graph(), sub_cache) || !selected) {
        continue;
      }
      targets.push_back(node);
    }
    if (targets.empty()) {
      break;
    }

    for (auto& sub : targets) {
      auto cg = sub.get_subnode_graph();
      auto sio = sub.get_subnode_io();
      if (!cg || !sio) {
        continue;  // malformed instance: nothing was inlined, so it does not count
      }
      ++flattened;
      if (inlined_callees != nullptr) {
        inlined_callees->emplace_back(sio->get_name());
      }
      // The Sub's driver for each input port (by port id) -- feeds a callee input.
      absl::flat_hash_map<uint32_t, hhds::Pin_class> sub_in_drv;
      for (auto sink : sub.inp_sorted_pins()) {  // read-only walk
        sub_in_drv[static_cast<uint32_t>(sink.get_port_id())] = sink.get_driver_pin();
      }

      // (a) copy every callee comb node into g (consts/IO ports handled on demand).
      absl::flat_hash_map<hhds::Node_class, hhds::Node_class> nmap;
      for (auto cn : cg->body().nodes()) {
        auto op = gu::type_op_of(cn);
        if (op == Ntype_op::IO) {
          continue;
        }
        auto neo = gu::create_typed_node(*g, op);
        if (op == Ntype_op::Sub) {
          // a nested comb Sub is re-instantiated in g as an ordinary child
          // instance (the closure check above guarantees it is state-free)
          if (auto loop = cn.subnode_loop()) {
            neo.set_subnode(cn.get_subnode_io(), *loop);
          } else {
            neo.set_subnode(cn.get_subnode_io());
          }
        }
        if (gu::has_name(cn)) {
          neo.attr(hhds::attrs::name).set(std::string{gu::node_name_of(cn)});
        }
        nmap[cn] = neo;
      }

      // A callee driver pin -> the equivalent driver pin in g.
      auto map_driver = [&](const hhds::Pin_class& cdrv) -> hhds::Pin_class {
        if (gu::is_graph_input_pin(cdrv)) {
          // a callee INPUT port -> the Sub's driver for that port (same port id)
          auto it = sub_in_drv.find(static_cast<uint32_t>(cdrv.get_port_id()));
          return it == sub_in_drv.end() ? hhds::Pin_class{} : it->second;
        }
        if (cdrv.is_const()) {
          return gu::create_const(*g, gu::const_of(cdrv));  // recreate the const in g
        }
        auto mit = nmap.find(cdrv.get_master_node());
        if (mit == nmap.end()) {
          return {};  // an uncopied node (should not happen for a pure-comb callee)
        }
        auto neo = mit->second;
        auto np = neo.create_driver_pin(cdrv.get_port_id());
        if (auto b = gu::bits_of(cdrv); b != 0) {
          gu::set_bits(np, b);
        }
        if (!gu::is_unsign(cdrv)) {
          gu::set_sign(np);
        }
        if (auto pn = gu::pin_name_of(cdrv); !pn.empty()) {
          gu::set_pin_name(np, pn);
        }
        return np;
      };

      // (b) rewire the callee's internal edges onto the copies.
      for (auto cn : cg->body().nodes()) {
        auto it = nmap.find(cn);
        if (it == nmap.end()) {
          continue;
        }
        // SNAPSHOT: the walk is over the CALLEE body but map_driver() creates
        // nodes and pins in `g`. Keeping the snapshot the old inp_edges() gave
        // us makes the loop immune to whichever body the epoch counter belongs
        // to; the cost is one small vector per callee node.
        for (auto sink : cn.inp_pins_snapshot()) {
          auto gdrv = map_driver(sink.get_driver_pin());
          if (gdrv.is_invalid()) {
            continue;
          }
          gdrv.connect_sink(it->second.create_sink_pin(sink.get_port_id()));
        }
      }

      // (c) resolve each callee OUTPUT port to its g-driver and the Sub-output's
      // consumer sinks (computed BEFORE deleting the Sub, which still owns them).
      // Walk the DRIVEN output pins instead of probing get_driver_pin per
      // decl: a declared output with no consumer has no materialized pin and
      // hhds asserts. The per-pin fanout stays edge-shaped because it is a SET;
      // out_sorted_pins() just skips the instance's sink pins on the way.
      absl::flat_hash_map<uint32_t, std::vector<hhds::Pin_class>> out_sinks;
      for (auto drv : sub.out_sorted_pins()) {
        auto& sinks = out_sinks[static_cast<uint32_t>(drv.get_port_id())];
        for (const auto& oe : drv.out_edges()) {
          sinks.push_back(oe.sink);
        }
      }
      std::vector<std::pair<hhds::Pin_class, std::vector<hhds::Pin_class>>> reconnect;
      for (const auto& od : sio->get_output_pin_decls()) {
        auto sit = out_sinks.find(static_cast<uint32_t>(od.port_id));
        if (sit == out_sinks.end()) {
          continue;
        }
        auto internal = driver_of(cg->get_output_pin(od.name));  // driver inside the callee
        if (internal.is_invalid()) {
          continue;
        }
        auto gdrv = map_driver(internal);
        if (gdrv.is_invalid()) {
          continue;
        }
        reconnect.emplace_back(gdrv, std::move(sit->second));
      }

      sub.del_node();  // drops the Sub + all its boundary edges

      // (d) drive the former Sub-output consumers from the inlined logic.
      for (auto& [gdrv, sinks] : reconnect) {
        for (auto& sk : sinks) {
          gdrv.connect_sink(sk);
        }
      }
    }
  }  // fixpoint rounds
  return flattened;
}

int flatten_false_loop_subs(hhds::Graph* g, std::vector<std::string>* inlined_callees) {
  return flatten_false_loop_subs_body(g, inlined_callees, /*include_multiinstance_cycles=*/false);
}

// The pass walks packed bit-slices RECURSIVELY, one frame per nesting level, at
// roughly kSplitFrameBytes a frame. A stack that only reaches ~1000 frames is
// not deep enough for XiangShan's packed structs, and the residual "word-level
// combinational cycle" it leaves behind makes the occurrence color scheduler
// refuse the module, taking the whole design's simulation with it.
//
// Depth is therefore a STACK budget. Rather than cap the design, ESCALATE: run
// the walk on the caller's own stack first under the conservative
// kSplitInlineDepth guard, and only when a descent actually reports
// `recursion-depth` re-run it on a private kSplitStackBytes worker under
// kSplitWorkerDepth. The common shallow wire bind then costs neither a thread
// nor a 512 MB mapping.
//
// Running it twice is safe: the walk is a fixpoint over the graph it is handed,
// so the deep run simply continues from what the shallow one left.
//
// pthreads directly, not std::thread, because the stack size is the whole point
// and std::thread cannot set it.
namespace {
struct Split_job {
  hhds::Graph* g = nullptr;
  const absl::flat_hash_set<hhds::Node_class>* scoped_cycle = nullptr;
  const hhds::Node_class* scoped_buffer = nullptr;
  const hhds::Pin_class* scoped_driver = nullptr;
  int max_rounds = 16;
  Comb_dependency_cache* dependencies = nullptr;
  Split_result result;
  std::exception_ptr error;  // rethrown on the CALLER's thread after the join
};

void* split_worker(void* arg) {
  auto* job = static_cast<Split_job*>(arg);
  // An exception must never escape a pthread start routine: that would call
  // std::terminate instead of returning the lowering error on the caller.
  try {
    job->result = split_packed_selfref_wires_body(job->g, kSplitWorkerDepth, job->scoped_cycle, job->scoped_buffer, job->scoped_driver, job->max_rounds,
                                                  job->dependencies);
  } catch (...) {
    job->error = std::current_exception();
  }
  return nullptr;
}

// Run the deep walk on a private big stack. Returns false when no such stack
// could be had (an unusual rlimit, thread exhaustion); the caller then keeps the
// shallow result rather than running the deep guard on a stack too small to hold
// it.
bool run_deep_on_big_stack(hhds::Graph* g, Split_result& out, const absl::flat_hash_set<hhds::Node_class>* scoped_cycle, const hhds::Node_class* scoped_buffer,
                           const hhds::Pin_class* scoped_driver, int max_rounds = 16, Comb_dependency_cache* dependencies = nullptr) {
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) != 0) {
    return false;
  }
  Split_job job{.g = g,
                .scoped_cycle = scoped_cycle,
                .scoped_buffer = scoped_buffer,
                .scoped_driver = scoped_driver,
                .max_rounds = max_rounds,
                .dependencies = dependencies,
                .result = {},
                .error = {}};
  pthread_t tid{};
  int rc = pthread_attr_setstacksize(&attr, kSplitStackBytes);
  if (rc == 0) {
    rc = pthread_create(&tid, &attr, split_worker, &job);
  }
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    return false;
  }
  pthread_join(tid, nullptr);
  if (job.error) {
    std::rethrow_exception(job.error);
  }
  out = job.result;
  return true;
}
}  // namespace

int repair_simulator_packed_cycles(hhds::Graph* g) { return repair_private_packed_cycles(g); }

int repair_private_packed_cycles(hhds::Graph* g) {
  if (g == nullptr) {
    return 0;
  }

  // One probe for the whole repair. The non-strict walk below scores an INDUCED
  // subgraph of this one (Memory/Sub and their edges are simply dropped), so an
  // empty strict cycle means there is nothing for either stage to do -- and this
  // runs over every definition of the library on every `inou.cgen.sim`.
  {
    absl::flat_hash_set<hhds::Node_class> any_cycle;
    word_level_cycle_nodes(g, /*strict=*/true, any_cycle);
    if (any_cycle.empty()) {
      return 0;
    }
  }

  // The caller owns a private library, so combinational hierarchy is expendable
  // here. Expose a cross-instance false loop as ordinary logic first; stateful
  // callees remain boundaries because their closure fails the comb predicate.
  int repaired = flatten_false_loop_subs_body(g, nullptr, /*include_multiinstance_cycles=*/true);

  return repaired + split_packed_cycle_slices(g);
}

int split_packed_cycle_slices(hhds::Graph* g) {
  if (g == nullptr) {
    return 0;
  }
  int repaired = 0;

  // One splitter round at a time, always against a freshly computed residual
  // cycle. A blind whole-graph fixpoint keeps producing identity slices after
  // the scheduling obstruction has disappeared.
  for (int round = 0; round < 16; ++round) {
    absl::flat_hash_set<hhds::Node_class> cycle;
    word_level_cycle_nodes(g, /*strict=*/false, cycle);
    if (cycle.empty()) {
      break;
    }

    auto result = split_packed_selfref_wires_body(g, kSplitInlineDepth, &cycle,
                                                  /*scoped_buffer=*/nullptr,
                                                  /*scoped_driver=*/nullptr,
                                                  /*max_rounds=*/1);
    repaired += result.total;

    if ((result.stop_reasons & kStopDepth) != 0) {
      cycle.clear();
      word_level_cycle_nodes(g, /*strict=*/false, cycle);
      if (!cycle.empty()) {
        Split_result deep;
        if (run_deep_on_big_stack(g, deep, &cycle, nullptr, nullptr, /*max_rounds=*/1)) {
          repaired += deep.total;
          result.total += deep.total;
        }
      }
    }
    if (result.total == 0) {
      break;
    }
  }
  return repaired;
}

int split_packed_selfref_wire(hhds::Graph* g, const hhds::Node_class& buffer, const hhds::Pin_class& driver, const std::vector<hhds::Node_class>& early_readers,
                              Comb_dependency_cache* dependencies, bool* cycle_gone) {
  // Guard BEFORE the trace: debug_name() dereferences the handle, so tracing an
  // invalid buffer/driver would crash exactly the runs that turned tracing on.
  if (g == nullptr || buffer.is_invalid() || driver.is_invalid() || early_readers.empty()) {
    return 0;
  }
  const bool debug = livehd::debug::env<"LHD_SIM_SPLIT_DEBUG">() != nullptr;
  if (debug) {
    std::print("split[wire]: buffer={} driver={} early={}\n", debug_name(buffer), debug_name(driver.get_master_node()), early_readers.size());
  }

  // The defining edge is already present. Find only nodes in the driver's
  // backward cone, then retain the portion reachable from a read that existed
  // before the wire write. Their intersection is precisely the local cycle
  // candidate closed by this one edge. Later readers never enter the seed set.
  absl::flat_hash_set<hhds::Node_class> ancestors;
  std::vector<hhds::Node_class> work;
  Sub_comb_cache sub_cache;
  // A pure-comb Sub joins the walk. Note WHICH model that is: `inp_edges()` /
  // `out_edges()` on an instance are the PARENT-level connections and never
  // enter the callee, so admitting the node models it as a CROSSBAR (every
  // output depends on every input), not per output cone. That is deliberate and
  // safe HERE, where the answer only decides whether to ATTEMPT a split -- an
  // over-approximation just widens the candidate set the splitter is handed. It
  // would NOT be safe in comb_pin_depends_on, which backs an ERROR and therefore
  // pays for the pin-accurate `sub_output_deps` walk instead.
  const auto is_comb = [&sub_cache](const hhds::Node_class& n) {
    const auto op = livehd::graph_util::type_op_of(n);
    if (op == Ntype_op::IO || op == Ntype_op::Memory || livehd::graph_util::is_type_register(n)) {
      return false;
    }
    if (op == Ntype_op::Sub) {
      return sub_is_pure_comb(n, sub_cache);
    }
    return true;
  };
  auto root = driver.get_master_node();
  if (root.is_invalid() || !is_comb(root)) {
    return 0;
  }
  work.push_back(root);
  while (!work.empty()) {
    auto n = work.back();
    work.pop_back();
    if (n.is_invalid() || !ancestors.insert(n).second) {
      continue;
    }
    for (auto sink : n.inp_sorted_pins()) {  // read-only walk
      auto drv = sink.get_driver_pin();
      if (drv.is_invalid() || drv.is_const() || livehd::graph_util::is_graph_input_pin(drv)) {
        continue;
      }
      auto pred = drv.get_master_node();
      if (!pred.is_invalid() && is_comb(pred)) {
        work.push_back(pred);
      }
    }
  }
  if (!ancestors.contains(buffer)) {
    if (debug) {
      std::print("split[wire]: no dependency (ancestors={})\n", ancestors.size());
    }
    return 0;  // attaching the driver did not close a self dependency
  }

  absl::flat_hash_set<hhds::Node_class> scoped_cycle;
  for (const auto& reader : early_readers) {
    if (!reader.is_invalid() && ancestors.contains(reader)) {
      work.push_back(reader);
    }
  }
  while (!work.empty()) {
    auto n = work.back();
    work.pop_back();
    if (n.is_invalid() || !ancestors.contains(n) || !scoped_cycle.insert(n).second) {
      continue;
    }
    // A driver's fanout is a SET, so the inner walk stays edge-shaped -- but
    // out_sorted_pins() gets there through the node's pin list, so the node's
    // SINK pins are skipped by a direction-bit test instead of having their
    // in-edges decoded and thrown away.
    for (auto drv : n.out_sorted_pins()) {
      for (const auto& e : drv.out_edges()) {
        auto succ = e.sink.get_master_node();
        if (!succ.is_invalid() && ancestors.contains(succ)) {
          work.push_back(succ);
        }
      }
    }
  }
  scoped_cycle.insert(buffer);
  scoped_cycle.insert(root);
  if (debug) {
    std::print("split[wire]: ancestors={} scoped={}\n", ancestors.size(), scoped_cycle.size());
  }

  Split_result r = split_packed_selfref_wires_body(g, kSplitInlineDepth, &scoped_cycle, &buffer, &driver, 16, dependencies);
  if ((r.stop_reasons & kStopDepth) != 0) {
    Split_result deep;
    if (run_deep_on_big_stack(g, deep, &scoped_cycle, &buffer, &driver, 16, dependencies)) {
      deep.total += r.total;
      deep.rounds += r.rounds;
      r = deep;
    }
  }
  // The TolG caller owns the source-located diagnostic when a genuine cycle
  // remains; do not emit the legacy global splitter warning here.
  if (debug) {
    std::print("split[wire]: rewired={} unresolved={} rounds={}\n", r.total, r.unresolved, r.rounds);
  }
  if (cycle_gone != nullptr) {
    *cycle_gone = r.cycle_gone;
  }
  return r.total;
}

}  // namespace livehd::graph_util
