// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "reassoc.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attrs.hpp"
#include "cell.hpp"
#include "node_util.hpp"

namespace livehd::synth {
namespace {
namespace gu = livehd::graph_util;

// The region blaster keeps a wide disjoint shift/OR pack as native wiring
// (region_blast.cpp kNativeWiringBits); merging links there could change which
// cells it recognizes, so wide cells stay as they are.
constexpr int kMaxReassocBits = 4096;

[[nodiscard]] bool reassoc_op(Ntype_op op) { return op == Ntype_op::And || op == Ntype_op::Or || op == Ntype_op::Xor; }

// The only driver pin an And/Or/Xor cell has. Every reader (the blaster, the
// partitioner) reads the widest driver pin, which is this one.
[[nodiscard]] int out_width(const hhds::Node_class& node) {
  int width = 0;
  for (const auto& pin : node.out_sorted_pins()) {
    width = std::max(width, gu::bits_of(pin));
  }
  return width;
}

// Does `node` expose exactly one consumer edge? Stops at the second.
[[nodiscard]] bool single_consumer(const hhds::Node_class& node, hhds::Pin_class& sink) {
  size_t count = 0;
  for (const auto& edge : node.out_edges()) {
    if (++count > 1) {
      return false;
    }
    sink = edge.sink;
  }
  return count == 1;
}

// A cell a tree may merge through: the operator, a bounded known width, no
// per-cell synthesis policy or native-boundary marker, and no latch operand --
// `clk & latch` (and a chain of such gates) is the integrated clock-gate shape
// clock_gates.cpp recognizes two inputs at a time, so a gate keeps its AND.
[[nodiscard]] bool mergeable(const hhds::Node_class& node) {
  if (gu::is_builtin_node(node) || !reassoc_op(gu::type_op_of(node))) {
    return false;
  }
  if (node.attr(livehd::attrs::synth_policy).has() || node.attr(livehd::attrs::native_comb_boundary).has()) {
    return false;
  }
  const int width = out_width(node);
  if (width <= 0 || width >= kMaxReassocBits) {
    return false;
  }
  for (const auto& sink : node.inp_sorted_pins()) {
    const auto drv = sink.get_driver_pin();
    if (!drv.is_invalid() && !drv.is_const() && gu::type_op_of(drv.get_master_node()) == Ntype_op::Latch) {
      return false;
    }
  }
  return true;
}

// The cells of one color are one region. While passes reshape the design a color also stands for the ones a cell has on every
// instance path (path_colors.hpp).
[[nodiscard]] bool same_region(const hhds::Node_class& a, const hhds::Node_class& b) {
  return gu::has_color(a) == gu::has_color(b) && gu::color_of(a) == gu::color_of(b);
}

// A link that may disappear into its consumer: one consumer edge, into a
// mergeable cell of the same operator in the same synthesis region.
[[nodiscard]] bool structurally_absorbable(const hhds::Node_class& node, const hhds::Node_class& consumer) {
  if (consumer.is_invalid() || consumer == node || gu::type_op_of(consumer) != gu::type_op_of(node)) {
    return false;
  }
  return same_region(node, consumer);  // else a region cut
}

// For every bit b in [width(node), read): does extending `node` (as the
// blaster's abc_bit reads it past the driver width) give the same value as
// applying the operator to its operands' bit b? Bits below width(node) are the
// operator itself. A narrower intermediate is therefore exact when each operand
// already extends the way the intermediate does: zeros for an unsigned link
// (each operand provably zero above it), the link's top bit for a signed one
// (each operand repeats its own bit width-1 above).
[[nodiscard]] bool width_neutral(const hhds::Node_class& node, int read) {
  const int width = out_width(node);
  if (width >= read) {
    return true;
  }
  bool unsigned_link = true;
  for (const auto& pin : node.out_sorted_pins()) {
    unsigned_link = gu::is_unsign(pin);
  }
  for (const auto& sink : node.inp_sorted_pins()) {
    const auto drv = sink.get_driver_pin();
    if (drv.is_invalid()) {
      return false;
    }
    const int bits = gu::bits_of(drv);
    if (drv.is_const() && bits == 0) {
      const auto& value = gu::const_of(drv);
      if (value.has_unknowns() || !value.is_numeric()) {
        return false;
      }
      // signed bits: the minimal two's-complement carrier, sign included.
      const int carrier = value.get_signed_bits();
      if (unsigned_link ? (value.is_negative() || carrier > width + 1) : carrier > width) {
        return false;
      }
      continue;
    }
    if (bits <= 0) {
      return false;
    }
    const bool unsigned_operand = gu::is_unsign(drv);
    if (unsigned_link) {
      if (!unsigned_operand || bits > width) {
        return false;
      }
    } else if (unsigned_operand ? bits > width - 1 : bits > width) {
      return false;
    }
  }
  return true;
}

// A cell whose shape a rewrite may change: no per-cell synthesis policy or
// native-boundary marker, and a bounded known width.
[[nodiscard]] bool rewritable(const hhds::Node_class& node) {
  if (node.attr(livehd::attrs::synth_policy).has() || node.attr(livehd::attrs::native_comb_boundary).has()) {
    return false;
  }
  const int width = out_width(node);
  return width > 0 && width < kMaxReassocBits;
}

// A guard operand of an `op` link: Mux(c, x, id) or Mux(c, id, x) with the
// operator's identity on one arm (0 for Or/Xor; for And all ones, which the
// guard rules spell -1 and bitwidth may respell at the Mux's width).
[[nodiscard]] bool guard_operand(const hhds::Pin_class& pin, Ntype_op op) {
  if (pin.is_invalid() || pin.is_const() || gu::is_graph_input_pin(pin)) {
    return false;
  }
  const auto mux = pin.get_master_node();
  if (gu::is_builtin_node(mux) || gu::type_op_of(mux) != Ntype_op::Mux) {
    return false;
  }
  std::array<hhds::Pin_class, 3> in;
  for (const auto& sink : mux.inp_sorted_pins()) {
    const auto pid = sink.get_port_id();
    if (pid > 2) {
      return false;  // a multi-way Mux
    }
    in[pid] = sink.get_driver_pin();
  }
  const int width = out_width(mux);
  for (int arm = 1; arm <= 2; ++arm) {
    if (in[arm].is_invalid() || !in[arm].is_const()) {
      continue;
    }
    const auto& value = gu::const_of(in[arm]);
    if (value.has_unknowns() || !value.is_just_i64()) {
      continue;
    }
    const auto v = value.to_just_i64();
    if (op != Ntype_op::And) {
      if (v == 0) {
        return true;
      }
    } else if (v == -1 || (width > 0 && width < 63 && v == (int64_t{1} << width) - 1)) {
      return true;
    }
  }
  return false;
}

class Reassociator {
public:
  Reassociator(hhds::Graph* graph, Reassoc_stats& stats, Preparation_budget* budget, const Reassoc_scope& scope, Reassoc_trees trees)
      : graph_(graph), stats_(stats), budget_(budget), scope_(scope), trees_(trees) {}

  bool run() {
    if (!guard_terms()) {
      return false;
    }
    std::vector<hhds::Node_class> roots;
    for (const auto node : graph_->body().nodes()) {
      if (!admit_preparation(budget_, "reassoc-scan")) {
        return false;
      }
      if (!in_scope(node) || !is_mergeable(node)) {
        continue;
      }
      hhds::Pin_class sink;
      if (single_consumer(node, sink) && !sink.is_invalid() && in_scope(sink.get_master_node()) && is_mergeable(sink.get_master_node())
          && structurally_absorbable(node, sink.get_master_node())) {
        absorbable_.insert(node.get_class_index());
      } else {
        roots.push_back(node);
      }
    }
    // A root that rejects a narrower link on width grounds hands that link
    // back here as a root of its own subtree, so each cell is visited once.
    while (!roots.empty()) {
      auto root = roots.back();
      roots.pop_back();
      if (!admit_preparation(budget_, "reassoc-root")) {
        return false;
      }
      flatten(root, roots);
    }
    return true;
  }

private:
  hhds::Graph* graph_;
  Reassoc_stats& stats_;
  Preparation_budget* budget_;
  const Reassoc_scope& scope_;
  Reassoc_trees trees_;
  absl::flat_hash_set<hhds::Class_index> absorbable_;
  absl::flat_hash_map<hhds::Class_index, bool> mergeable_;

  // Guarded accumulation. An unrolled `if c { acc |= x }` is
  // Mux(c, a, Or(a, x)): the hold arm `a` and the same `a` inside the update
  // arm. One per iteration is a serial MUX chain (each link's `a` is the
  // previous Mux) that neither the merge below nor the mapper restructures.
  // Pushing the guard onto the term, Or(a, Mux(c, 0, x)), is the same value
  // bit for bit and leaves each link reading the previous accumulator once,
  // so the chain becomes a plain single-consumer Or chain the merge turns
  // into one balanced n-ary cell. Xor is the same with 0; And holds with all
  // ones: And(a, Mux(c, ~0, x)). The update arm may be either arm.
  //
  // The rewrite swaps the two cells' types in place (the Mux becomes the
  // operator, the operator becomes the guard Mux), so both keep their
  // colors, per-instance regions, control-cone membership and source
  // attributes; it applies only when both sit in one region, the operator
  // cell has exactly the two operands {a, x} and the Mux as its only
  // consumer, and the operator cell is at least as wide as the Mux (each bit
  // the Mux drives is then the operator's own bit, never its extension). A
  // rewritten Mux is an operator from then on, so each Mux rewrites at most
  // once; its consumer is re-examined (a nested `if c1 { if c2 { acc |= x } }`
  // matches from the inside out). A held state output (Flop/Latch/Memory/
  // Sub) stays a direct Mux arm, as in cprop. O(V + E).
  bool guard_terms() {
    std::vector<hhds::Node_class> work;
    for (const auto node : graph_->body().nodes()) {
      if (!admit_preparation(budget_, "reassoc-guard-scan")) {
        return false;
      }
      if (!gu::is_builtin_node(node) && gu::type_op_of(node) == Ntype_op::Mux && in_scope(node)) {
        work.push_back(node);
      }
    }
    while (!work.empty()) {
      const auto mux = work.back();
      work.pop_back();
      if (!admit_preparation(budget_, "reassoc-guard")) {
        return false;
      }
      if (!guard_term(mux)) {
        continue;
      }
      ++stats_.guarded;
      for (const auto& edge : mux.out_edges()) {
        const auto consumer = edge.sink.get_master_node();
        if (!gu::is_builtin_node(consumer) && gu::type_op_of(consumer) == Ntype_op::Mux && in_scope(consumer)) {
          work.push_back(consumer);
        }
      }
    }
    return true;
  }

  bool guard_term(const hhds::Node_class& mux) {
    if (gu::type_op_of(mux) != Ntype_op::Mux || !rewritable(mux)) {
      return false;
    }
    std::array<hhds::Pin_class, 3> in;
    for (const auto& sink : mux.inp_sorted_pins()) {
      const auto pid = sink.get_port_id();
      if (pid > 2) {
        return false;  // a multi-way Mux
      }
      in[pid] = sink.get_driver_pin();
    }
    const auto& sel = in[0];
    if (sel.is_invalid() || sel.is_const() || in[1].is_invalid() || in[2].is_invalid()) {
      return false;
    }
    const int width = out_width(mux);
    for (int update = 1; update <= 2; ++update) {
      const auto& upd = in[update];
      const auto& hold = in[3 - update];
      if (upd.is_const() || gu::is_graph_input_pin(upd)) {
        continue;
      }
      if (!hold.is_const() && !gu::is_graph_input_pin(hold) && Ntype::is_loop_last(gu::type_op_of(hold.get_master_node()))) {
        return false;  // a state hold stays a Mux arm (cprop's rule, the latch contract)
      }
      const auto cell = upd.get_master_node();
      if (cell == mux || !in_scope(cell) || !mergeable(cell) || out_width(cell) < width) {
        continue;
      }
      hhds::Pin_class consumer;
      if (!single_consumer(cell, consumer) || consumer.get_master_node() != mux || consumer.get_port_id() != static_cast<hhds::Port_id>(update)) {
        continue;
      }
      if (!same_region(cell, mux)) {
        continue;  // a region cut
      }
      std::vector<hhds::Pin_class> operands;
      for (const auto& sink : cell.inp_sorted_pins()) {
        operands.push_back(sink.get_driver_pin());
      }
      if (operands.size() != 2 || operands[0].is_invalid() || operands[1].is_invalid()) {
        continue;
      }
      const int at = operands[0] == hold ? 0 : (operands[1] == hold ? 1 : -1);
      if (at < 0 || operands[1 - at] == hold) {
        continue;
      }
      const auto term = operands[1 - at];
      const auto op = gu::type_op_of(cell);
      const auto id = gu::create_const(*graph_, *Dlop::create_integer(op == Ntype_op::And ? -1 : 0));
      for (const auto& sink : cell.inp_pins_snapshot()) {
        sink.del_sink();
      }
      for (const auto& sink : mux.inp_pins_snapshot()) {
        sink.del_sink();
      }
      // The operator cell becomes the guard: the term where the Mux took the
      // update, the identity where it held.
      gu::set_type_op(cell, Ntype_op::Mux);
      cell.create_sink_pin(0).connect_driver(sel);
      cell.create_sink_pin(static_cast<hhds::Port_id>(update)).connect_driver(term);
      cell.create_sink_pin(static_cast<hhds::Port_id>(3 - update)).connect_driver(id);
      // The Mux becomes the operator over the held value and the guard.
      gu::set_type_op(mux, op);
      mux.create_sink_pin(0).connect_driver(hold);
      mux.create_sink_pin(1).connect_driver(cell.get_driver_pin(0));
      return true;
    }
    return false;
  }

  [[nodiscard]] bool in_scope(const hhds::Node_class& node) const { return !scope_ || scope_(node); }
  [[nodiscard]] bool is_absorbable(const hhds::Node_class& node) const { return absorbable_.contains(node.get_class_index()); }
  [[nodiscard]] bool is_mergeable(const hhds::Node_class& node) {
    auto [it, fresh] = mergeable_.try_emplace(node.get_class_index(), false);
    if (fresh) {
      it->second = mergeable(node);
    }
    return it->second;
  }

  void flatten(const hhds::Node_class& root, std::vector<hhds::Node_class>& roots) {
    const auto op = gu::type_op_of(root);
    const int read = out_width(root);
    std::vector<hhds::Pin_class> pending;
    std::vector<hhds::Pin_class> leaves;
    std::vector<hhds::Node_class> absorbed;
    const auto push_operands = [&](const hhds::Node_class& node) {
      const auto sinks = node.inp_sorted_pins();
      const auto first = pending.size();
      for (const auto& sink : sinks) {
        pending.push_back(sink.get_driver_pin());
      }
      std::reverse(pending.begin() + static_cast<std::ptrdiff_t>(first), pending.end());  // left-to-right pop order
    };
    push_operands(root);
    while (!pending.empty()) {
      const auto pin = pending.back();
      pending.pop_back();
      if (pin.is_invalid()) {
        return;  // an undriven operand: leave the tree as written
      }
      if (!pin.is_const() && !gu::is_graph_input_pin(pin)) {
        const auto child = pin.get_master_node();
        if (child == root) {
          return;  // a combinational ring through the root: leave it intact
        }
        if (is_absorbable(child)) {
          if (width_neutral(child, read)) {
            absorbed.push_back(child);
            push_operands(child);
            continue;
          }
          roots.push_back(child);  // merges its own subtree at its own width
        }
      }
      leaves.push_back(pin);
    }
    if (absorbed.empty()) {
      return;
    }
    if (trees_ == Reassoc_trees::guarded) {
      // Every link ORs (XORs, ANDs) in a guard; anything else stays a chain.
      const auto guarded = [op](const hhds::Node_class& link) {
        return std::ranges::any_of(link.inp_sorted_pins(), [op](const hhds::Pin_class& sink) { return guard_operand(sink.get_driver_pin(), op); });
      };
      if (!guarded(root) || !std::ranges::all_of(absorbed, guarded)) {
        return;
      }
    }
    // And/Or are idempotent; Xor cancels pairs. Keep first-occurrence order.
    absl::flat_hash_map<hhds::Class_index, size_t> seen;
    std::vector<hhds::Pin_class> operands;
    std::vector<size_t> count;
    for (const auto& pin : leaves) {
      auto [it, fresh] = seen.try_emplace(pin.get_class_index(), operands.size());
      if (fresh) {
        operands.push_back(pin);
        count.push_back(0);
      }
      ++count[it->second];
    }
    std::vector<hhds::Pin_class> kept;
    kept.reserve(operands.size());
    for (size_t i = 0; i < operands.size(); ++i) {
      if (op != Ntype_op::Xor || (count[i] & 1U) != 0) {
        kept.push_back(operands[i]);
      }
    }
    if (kept.empty()) {
      return;  // a fully cancelling Xor tree: not worth a constant rewrite here
    }
    for (const auto& sink : root.inp_pins_snapshot()) {
      sink.del_sink();
    }
    for (auto& node : absorbed) {
      node.del_node();
    }
    // One operand bank: operand k is pid k (cell.hpp sink-bank convention).
    for (size_t i = 0; i < kept.size(); ++i) {
      root.create_sink_pin(static_cast<hhds::Port_id>(i)).connect_driver(kept[i]);
    }
    ++stats_.roots;
    stats_.absorbed += absorbed.size();
  }
};

using Pin = hhds::Pin_class;
using Node = hhds::Node_class;

bool word_cell(Node n) {
  return !gu::is_builtin_node(n) && !gu::has_runtime_check(n) && rewritable(n) && n.out_sorted_pins().size() == 1 && !n.get_driver_pin(0).is_invalid();
}

bool private_word(Pin p, Node consumer) {
  if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p) || p.get_port_id() != 0) {
    return false;
  }
  const auto n = p.get_master_node();
  Pin sink;
  return word_cell(n) && !gu::has_name(n) && gu::pin_name_of(p).empty() && single_consumer(n, sink) && sink.get_master_node() == consumer;
}

bool same_word(Pin a, Pin b) { return gu::bits_of(a) > 0 && gu::bits_of(a) == gu::bits_of(b) && gu::is_unsign(a) == gu::is_unsign(b); }

template <size_t N>
bool word_inputs(Node n, std::array<Pin, N>& in, unsigned stride = 1) {
  size_t i = 0;
  for (auto sink : n.inp_sorted_pins()) {
    if (i == N || sink.get_port_id() != i * stride || sink.get_driver_pin().is_invalid()) {
      return false;
    }
    in[i++] = sink.get_driver_pin();
  }
  return i == N;
}

struct Zero_gate {
  Pin select, data;
  bool active_high;
};

// A Boolean gate may be a mux or a bitwise mask after extraction.
std::optional<Zero_gate> zero_gate(Pin p, Node consumer) {
  if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p)) {
    return {};
  }
  const auto n = p.get_master_node();
  const auto op = gu::type_op_of(n);
  if ((op != Ntype_op::Mux && op != Ntype_op::And) || !private_word(p, consumer)) {
    return {};
  }
  if (op == Ntype_op::Mux) {
    std::array<Pin, 3> in;
    if (!word_inputs(n, in) || in[0].is_const() || gu::bits_of(in[0]) != 1) {
      return {};
    }
    for (int i : {1, 2}) {
      if (in[i].is_const() && gu::const_of(in[i]).is_known_zero() && !in[3 - i].is_const() && same_word(p, in[3 - i])) {
        return Zero_gate{in[0], in[3 - i], i == 1};
      }
    }
  } else {
    std::array<Pin, 2> in;
    if (!word_inputs(n, in) || in[0].is_const() || in[1].is_const()) {
      return {};
    }
    for (int i : {0, 1}) {
      const auto mask = in[i].get_master_node();
      if (gu::type_op_of(mask) != Ntype_op::Sext || gu::is_unsign(in[i]) || !same_word(p, in[1 - i])) {
        continue;
      }
      const auto sel = gu::get_driver_of_sink_name(mask, "a"), length = gu::get_driver_of_sink_name(mask, "b");
      if (!sel.is_invalid() && !sel.is_const() && gu::bits_of(sel) == 1 && length.is_const() && gu::const_of(length).is_just_i64()
          && !gu::const_of(length).has_unknowns() && gu::const_of(length).to_just_i64() == 1) {
        return Zero_gate{sel, in[1 - i], true};
      }
    }
  }
  return {};
}

void replace_word(Node n, Node root, Ntype_op op, std::initializer_list<Pin> operands, Pin shape, unsigned stride = 1) {
  for (auto sink : n.inp_pins_snapshot()) {
    sink.del_sink();
  }
  gu::clear_proven(n);
  gu::set_type_op(n, op);
  hhds::Port_id pid = 0;
  for (auto operand : operands) {
    n.create_sink_pin(pid).connect_driver(operand);
    pid += stride;
  }
  const auto out = n.get_driver_pin(0);
  gu::is_unsign(shape) ? gu::set_ubits(out, gu::bits_of(shape)) : gu::set_sbits(out, gu::bits_of(shape));
  // Absorbed words have no other uses. Moving them to the root's region
  // only shortens incoming paths to that region.
  gu::has_color(root) ? gu::set_color(n, gu::color_of(root)) : gu::del_color(n);
}

int arrival(Pin pin, int& work, int depth = 0);

// Share the operation in s ? a*x : (t ? 0 : b*x). An early zero guard
// can gate x in parallel with the data mux. A late guard stays after the
// product, as does the zero guard on an addition (zero isn't absorbing).
bool share_guarded(hhds::Graph& graph, Node root) {
  std::array<Pin, 3> in;
  if (!word_inputs(root, in)) {
    return false;
  }
  for (int i : {1, 2}) {
    const auto plain = in[3 - i];
    if (plain.is_const() || gu::is_graph_input_pin(plain)) {
      continue;
    }
    const auto arithmetic = plain.get_master_node();
    const auto op = gu::type_op_of(arithmetic);
    if ((op != Ntype_op::Sum && op != Ntype_op::Mult) || !private_word(plain, root) || !word_cell(root)) {
      continue;
    }
    const auto gate = zero_gate(in[i], root);
    if (!gate || !private_word(gate->data, in[i].get_master_node()) || !same_word(gate->data, plain)) {
      continue;
    }
    const auto other = gate->data.get_master_node();
    // Addition uses pids 0,2. Pids 0,1 denote subtraction.
    const unsigned stride = op == Ntype_op::Sum ? 2 : 1;
    std::array<Pin, 2> a, b;
    if (gu::type_op_of(other) != op || !word_inputs(arithmetic, a, stride) || !word_inputs(other, b, stride) || a[0].is_const() || a[1].is_const()
        || b[0].is_const() || b[1].is_const()) {
      continue;
    }
    for (int x : {0, 1}) {
      for (int y : {0, 1}) {
        const auto left = a[1 - x], right = b[1 - y];
        if (a[x] != b[y] || left == right || !same_word(left, right)) {
          continue;
        }
        int work = 128;
        const int outer = arrival(in[0], work);
        const int common = arrival(a[x], work);
        const int first = arrival(left, work);
        const int varying = std::max(first, arrival(right, work));
        // Moving a late outer select in front of the arithmetic would
        // put the entire carry delay on the select path.
        if (outer < 0 || outer > std::max(common, varying) + 1) {
          return false;
        }
        const int inner = arrival(gate->select, work);
        const auto result = root.get_driver_pin(0);
        const auto always = gu::create_const(graph, *Dlop::create_integer(gate->active_high ? 1 : 0));
        const auto zero = gu::create_const(graph, *Dlop::create_integer(0));
        replace_word(other, root, Ntype_op::Mux, {in[0], i == 1 ? right : left, i == 1 ? left : right}, left);
        replace_word(in[i].get_master_node(), root, Ntype_op::Mux, {in[0], i == 1 ? gate->select : always, i == 1 ? always : gate->select}, gate->select);
        // A wider result may require extending the already-truncated
        // product. Keep the original intermediate in that case.
        if (op == Ntype_op::Mult && gu::bits_of(result) <= gu::bits_of(plain) && gu::bits_of(a[x]) <= gu::bits_of(result) && common >= 0 && inner >= 0
            && std::max(common, inner) <= varying) {
          replace_word(arithmetic, root, Ntype_op::Mux, {in[i], gate->active_high ? zero : a[x], gate->active_high ? a[x] : zero}, a[x]);
          replace_word(root, root, op, {plain, gate->data}, result);
        } else {
          replace_word(arithmetic, root, op, {a[x], gate->data}, plain, stride);
          replace_word(root, root, Ntype_op::Mux, {in[i], gate->active_high ? zero : plain, gate->active_high ? plain : zero}, result);
        }
        return true;
      }
    }
  }
  return false;
}

// Local gate levels before technology mapping. Treat registers as starts,
// wiring as free and a balanced carry as two levels per doubling. A cone
// outside the look-back budget is left in its original order.
int arrival(Pin pin, int& work, int depth) {
  if (pin.is_const() || gu::is_graph_input_pin(pin)) {
    return 0;
  }
  const auto node = pin.get_master_node();
  const auto op = gu::type_op_of(node);
  if (Ntype::is_loop_last(op)) {
    return op == Ntype_op::Sub ? -1 : 0;
  }
  if (depth >= 12) {
    return -1;
  }
  int latest = 0, width = 1, count = 0;
  for (auto sink : node.inp_sorted_pins()) {
    const auto driver = sink.get_driver_pin();
    if (--work < 0 || driver.is_invalid()) {
      return -1;
    }
    const int at = arrival(driver, work, depth + 1);
    if (at < 0) {
      return -1;
    }
    latest = std::max(latest, at);
    width = std::max(width, gu::bits_of(driver));
    ++count;
  }
  const int levels = std::bit_width(static_cast<unsigned>(width - 1));
  switch (op) {
    case Ntype_op::Get_mask:
    case Ntype_op::Set_mask:
    case Ntype_op::Concat  :
    case Ntype_op::Sext    : return latest;
    case Ntype_op::LT      :
    case Ntype_op::GT      :
    case Ntype_op::Sum     : return latest + 2 * levels + 1;
    case Ntype_op::Ror     :
    case Ntype_op::EQ      : return latest + levels + 1;
    case Ntype_op::Mux     : return latest + 2;
    case Ntype_op::And     :
    case Ntype_op::Or      :
    case Ntype_op::Xor     : return latest + static_cast<int>(std::bit_width(static_cast<unsigned>(std::max(0, count - 1))));
    case Ntype_op::Not     : return latest + 1;
    default                : return -1;
  }
}

bool move_late_guard(Node root) {
  std::array<Pin, 2> in;
  if (!word_inputs(root, in) || in[0].is_const()) {
    return false;
  }
  const auto gate = zero_gate(in[1], root);
  if (!gate || !word_cell(root) || gu::bits_of(root.get_driver_pin(0)) < 4) {
    return false;
  }
  int work = 128;
  const int a = arrival(in[0], work), b = arrival(gate->data, work), s = arrival(gate->select, work);
  if (a < 0 || b < 0 || s <= std::max(a, b) + 1) {
    return false;
  }
  // Only the subtrahend may be zero. Keep the same result stamp on both
  // the difference and the final mux so signed extension and wrap agree.
  const auto result = root.get_driver_pin(0);
  replace_word(in[1].get_master_node(), root, Ntype_op::Sum, {in[0], gate->data}, result);
  replace_word(root, root, Ntype_op::Mux, {gate->select, gate->active_high ? in[0] : in[1], gate->active_high ? in[1] : in[0]}, result);
  return true;
}
}  // namespace

bool reassociate_arithmetic(hhds::Graph& graph, Reassoc_stats& stats, Preparation_budget* budget) {
  std::vector<Node> muxes, sums;
  for (auto node : graph.body().nodes()) {
    if (!admit_preparation(budget, "reassoc-words")) {
      return false;
    }
    if (gu::type_op_of(node) == Ntype_op::Mux) {
      muxes.push_back(node);
    } else if (gu::type_op_of(node) == Ntype_op::Sum) {
      sums.push_back(node);
    }
  }
  for (auto mux : muxes) {
    stats.shared += share_guarded(graph, mux);
  }
  for (auto sum : sums) {
    stats.late += gu::type_op_of(sum) == Ntype_op::Sum && move_late_guard(sum);
  }
  return true;
}

bool reassociate_chains(hhds::Graph* graph, Reassoc_stats& stats, Preparation_budget* budget, const Reassoc_scope& scope, Reassoc_trees trees) {
  if (!graph) {
    return true;
  }
  return Reassociator{graph, stats, budget, scope, trees}.run();
}

}  // namespace livehd::synth
