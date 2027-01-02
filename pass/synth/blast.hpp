// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <bit>

// The combinational cell translation shared by region mapping and satopt.
// The caller owns boundaries, scheduling, bit storage and failure policy.
#include <algorithm>
#include <climits>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <print>
#include <span>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/node_hash_map.h"
#include "affine_amount.hpp"
#include "arith.hpp"
#include "cell.hpp"
#include "dlop.hpp"
#include "node_util.hpp"
#include "pass_partition.hpp"
#include "source_state.hpp"
#include "synth_policy.hpp"

namespace livehd::synth {
namespace blast_gu = livehd::graph_util;

// The blaster's knobs (abc_cleanup.md section 5): the arithmetic
// architectures, and how registers cross a region's translation.
struct Blast_options {
  arith::Adder_kind adder = arith::Adder_kind::rca;
  std::optional<arith::Adder_kind> sum_adder;
  std::optional<arith::Adder_kind> multiplier_adder;
  std::optional<arith::Adder_kind> comparator_adder;
  // Region-local word operators feeding a measured, violating output. Explicit source choices still win.
  const absl::flat_hash_set<hhds::Node_class>* timing_cone = nullptr;
  int comparator_adder_min_width = 0;
  int sum_adder_min_width = 0;
  int block_size = 0;  // CSKA skip-block / CLA group width; 0 = auto from the operating width
  arith::Mult_kind multiplier = arith::Mult_kind::array;
  bool auto_product_test = false;
  bool reverse_barrel = false;
  // Decode the number a tree of Muxes picks a word by once for all bits, and OR the gated words.
  bool decoded_muxes = false;
  // Flops cross as latches (register mapping); false keeps every flop a native
  // boundary.
  bool map_register = true;
  // A crossing latch without a power-on value stores ~next_state: the QN-only
  // DFF encoding, exact only under a flow that preserves the latches.
  bool qn_encode = false;
  // Asynchronous-reset register cells for reset value v: -1 none, else that
  // cell's q_inverted (0/1). A register whose async reset the cells can
  // express crosses as a latch (reset left OUT of D, Seq_flop::async_reset);
  // otherwise it stays a native boundary.
  int8_t areset_cell[2] = {-1, -1};
  // Whether that cell's reset pin asserts at 0 (Dff_cell::reset_low): the
  // level an internally computed reset crosses at (Seq_flop::arst_po).
  bool areset_low[2] = {false, false};
  // The flow keeps every latch as crossed (why an async cell may be absent:
  // reported precisely in the reset-native diagnostic).
  bool areset_flow_ok = true;
  // The Liberty has an integrated clock-gate cell (Dff_selection::icg_ladder)
  // and the flow keeps every latch as crossed: a register clocked by a
  // recognized latch+AND clock gate crosses as a latch clocked by an ICG cell
  // (Region_blast::icgs) instead of staying a native flop.
  bool icg = false;
  // Why `icg` is off, for the derived-clock-native report: false = the flow may
  // reshape latches, true = the Liberty has no ICG cell (or no DFF cell).
  bool icg_flow_ok = true;
  bool missing_icg_lef = false;
  // synth.clock.derived: a register clocked by region-internal logic that is
  // not a recognized clock gate (a derived/gated clock, e.g. `clk & latch` with
  // no integrated clock-gate cell in the Liberty) still crosses as a latch, and
  // its DFF cell takes the clock from the mapped logic (Seq_flop::clk_po)
  // instead of staying a native flop that physical flows cannot place. Needs the
  // flow to keep every latch as crossed (icg_flow_ok); a negedge register stays
  // native.
  bool derived_clock = false;
  // The Liberty's transparent data-latch cells (Dff_selection::latch_ladder),
  // [enable active-low][0 plain, 1 reset-to-0, 2 reset-to-1]: -1 none, else
  // that pick's q_inverted (0/1). A level-sensitive Latch whose shape a cell
  // covers is still a native boundary for ABC (a level-sensitive latch never
  // crosses as an ABC latch), but the read-back mints one cell per bit
  // (Bbox::latch_map) instead of rebuilding the native Latch.
  int8_t latch_cell[2][3] = {
      {-1, -1, -1},
      {-1, -1, -1}
  };
  // The reset pin level of each reset latch pick (Dff_cell::reset_low): the
  // level a computed reset crosses at.
  bool latch_reset_low[2][3] = {
      {false, false, false},
      {false, false, false}
  };
  bool verbose = false;
  // From this width on, cells that only move bits are buses of their own (Region_blast::bboxes).
  int native_wiring_bits = 4096;
  // Targeted CLI choices beat source hints; global defaults do not.
  bool source_adder = true, source_multiplier = true, source_barrel = true, source_block = true;
  // Freeze inherited concrete defaults while a local explicit auto is tuned.
  std::optional<arith::Adder_kind> inherited_adder;
  std::optional<arith::Mult_kind> inherited_multiplier;
  std::optional<bool> inherited_barrel;

  // Snapshot source semantics independently of mapping. Expanded memories use
  // their structural memory_module attribute; other special scopes are explicit.
  bool capture_state = false;
  State_scope state_scope = State_scope::logic;
};

// Both the native logical path and the direct XAG path start from the same
// width policy. Explicit per-node choices are resolved later in the blast.
inline void automatic_carries(Blast_options& options, int sum_min_width) {
  options.adder = arith::Adder_kind::rca;
  options.sum_adder = options.multiplier_adder = options.comparator_adder = arith::Adder_kind::brent;
  options.sum_adder_min_width = sum_min_width;
  options.comparator_adder_min_width = 8;
}

// Sparse wiring is shared as well as Boolean cells: resolving one demanded
// bit must agree on negative masks, concat windows, and sign extension.
template <class Bit>
class Wiring_blaster {
  struct Run {
    int lo, hi, base;
  };
  struct Alias {
    hhds::Pin_class base, value;
    std::vector<Run> runs;
    bool valid = false;
  };
  absl::node_hash_map<hhds::Node_class, Alias> aliases_;
  absl::node_hash_map<hhds::Node_class, std::vector<blast_gu::Concat_lane>> lanes_;
  absl::node_hash_map<hhds::Pin_class, absl::flat_hash_set<int>> active_;

public:
  template <class Read, class Zero, class Fail>
  Bit bit(const hhds::Pin_class& pin, int index, const Read& read, const Zero& zero, const Fail& fail) {
    namespace gu = livehd::graph_util;
    const auto node = pin.get_master_node();
    auto& active = active_[pin];
    if (!active.insert(index).second) {
      fail("combinational wiring cycle");
      return zero();
    }
    const auto finish = [&](Bit value) {
      active.erase(index);
      return value;
    };
    if (gu::type_op_of(node) == Ntype_op::Set_mask) {
      auto [it, fresh] = aliases_.try_emplace(node);
      auto& alias = it->second;
      if (fresh) {
        alias.base = gu::get_driver_of_sink_name(node, "a");
        alias.value = gu::get_driver_of_sink_name(node, "value");
        const auto mask_pin = livehd::graph_util::bit_range(node);
        if (!mask_pin.has_value()) {
          fail("set_mask needs constant lo/hi endpoints");
          return finish(zero());
        }
        const int width = gu::bits_of(pin);
        const int lo = mask_pin->first;
        const int hi = width > 0 ? std::min(mask_pin->second, width) : mask_pin->second;
        if (hi > lo) {
          alias.runs.push_back({lo, hi, 0});
        }
      }
      if (fresh) {
        alias.valid = true;
      }
      if (!alias.valid) {
        fail("set_mask needs constant lo/hi endpoints");
        return finish(zero());
      }
      for (const auto& run : alias.runs) {
        if (index >= run.lo && index < run.hi) {
          return finish(read(alias.value, run.base + index - run.lo));
        }
      }
      return finish(read(alias.base, index));
    }
    auto [it, fresh] = lanes_.try_emplace(node);
    if (fresh) {
      it->second = gu::concat_lanes(node);
    }
    const auto& lanes = it->second;
    if (fresh && !gu::concat_lane_violation(lanes).empty()) {
      it->second.clear();
    }
    if (lanes.empty()) {
      fail("malformed concat lane windows");
      return finish(zero());
    }
    for (const auto& lane : lanes) {
      if (index < lane.offset || index >= lane.offset + lane.width) {
        continue;
      }
      int b = index - lane.offset, real = std::max(1, gu::real_width(lane.value));
      return finish(lane.value.is_const() || b < real ? read(lane.value, b) : gu::is_unsign(lane.value) ? zero() : read(lane.value, real - 1));
    }
    return finish(zero());
  }
};

// A comparison that asks a Popcount only whether no, one or more bits are set. The word answers that without a count.
struct Small_count_test {
  hhds::Pin_class count;
  enum Is { none, any, one, at_most1, many } is;
};
inline std::optional<Small_count_test> small_count_test(const hhds::Node_class& node) {
  const auto op = blast_gu::type_op_of(node);
  if ((op != Ntype_op::EQ && op != Ntype_op::LT && op != Ntype_op::GT) || node.attr(livehd::attrs::synth_policy).has()) {
    return {};
  }
  hhds::Pin_class count;
  std::optional<int64_t> bound;
  bool count_first = false;
  int operands = 0;
  for (const auto& sink : node.inp_sorted_pins()) {
    const auto pin = sink.get_driver_pin();
    if (++operands > 2 || pin.is_invalid()) {
      return {};
    }
    if (pin.is_const()) {
      const auto& value = blast_gu::const_of(pin);
      if (value.has_unknowns() || !value.is_just_i64()) {
        return {};
      }
      bound = value.to_just_i64();
    } else if (!blast_gu::is_graph_input_pin(pin) && blast_gu::type_op_of(pin.get_master_node()) == Ntype_op::Popcount
               && !pin.get_master_node().attr(livehd::attrs::synth_policy).has()) {
      // A count kept in fewer bits than it needs is another value.
      if (const int width = blast_gu::bits_of(pin); width > 0 && width < 31 && (int64_t{1} << width) <= blast_gu::reduction_count(pin.get_master_node())) {
        return {};
      }
      count = pin;
      count_first = op == Ntype_op::EQ || Ntype::sink_bank(op, sink.get_port_id()) == 0;
    }
  }
  if (operands != 2 || count.is_invalid() || !bound) {
    return {};
  }
  if (op == Ntype_op::EQ) {
    if (*bound == 0) {
      return Small_count_test{count, Small_count_test::none};
    }
    return *bound == 1 ? std::optional(Small_count_test{count, Small_count_test::one}) : std::nullopt;
  }
  const bool below = (op == Ntype_op::LT) == count_first;  // count < bound, else count > bound
  const auto k = below ? *bound : *bound + 1;              // count < k, else count >= k
  if (k == 1) {
    return Small_count_test{count, below ? Small_count_test::none : Small_count_test::any};
  }
  return k == 2 ? std::optional(Small_count_test{count, below ? Small_count_test::at_most1 : Small_count_test::many}) : std::nullopt;
}

// What the operators of a region know of each other.
template <class Bit>
struct Region_view {
  // The bits the region builds of a node, and whether a pin is seen beyond the readers in the graph.
  std::function<int(const hhds::Node_class&)> width;
  std::function<bool(const hhds::Pin_class&)> observed;
  // A subtraction or equality test can share its bitwise XORs with a comparison.
  using Operands = std::pair<hhds::Pin_class, hhds::Pin_class>;
  absl::flat_hash_set<Operands> xor_pairs;
  // Products kept as two rows up to the only sum that reads them, which then needs no adder for the product itself. By the
  // output of the product.
  absl::flat_hash_map<hhds::Pin_class, std::array<std::vector<Bit>, 2>> rows;
  bool word_select = false;  // Muxes pick a word by its number: Blast_options::decoded_muxes makes a difference

  // Ignore bit-preserving signed casts only for sharing. The comparison
  // still reads the original signed operands and handles the sign bits.
  static hhds::Pin_class word(hhds::Pin_class pin) {
    if (pin.is_const() || blast_gu::type_op_of(pin.get_master_node()) != Ntype_op::Sext) {
      return pin;
    }
    const auto input = blast_gu::get_driver_of_sink_name(pin.get_master_node(), "a");
    const auto keep = blast_gu::get_driver_of_sink_name(pin.get_master_node(), "b");
    const auto bits = blast_gu::bits_of(pin);
    if (bits > 0 && !input.is_invalid() && !input.is_const() && blast_gu::bits_of(input) == bits && keep.is_const() && blast_gu::const_of(keep).is_just_i64()
        && !blast_gu::const_of(keep).has_unknowns() && blast_gu::const_of(keep).to_just_i64() == bits) {
      return input;
    }
    return pin;
  }

  void index_propagates(std::span<const hhds::Node_class> order) {
    struct Users {
      bool equality = false, data_xor = false;
      bool signed_order = false, unsigned_order = false;
    };
    absl::flat_hash_map<Operands, Users> users;
    for (const auto& node : order) {
      const auto op = blast_gu::type_op_of(node);
      if (op != Ntype_op::Sum && op != Ntype_op::EQ && op != Ntype_op::Xor && op != Ntype_op::LT && op != Ntype_op::GT) {
        continue;
      }
      hhds::Pin_class inputs[2];
      unsigned count = 0;
      for (auto pin : node.inp_sorted_pins()) {
        if (++count > 2) {
          break;
        }
        inputs[op == Ntype_op::Sum ? Ntype::sink_bank(op, pin.get_port_id()) : count - 1] = pin.get_driver_pin();
      }
      auto [a, b] = inputs;
      if (count != 2 || a.is_invalid() || b.is_invalid()) {
        continue;
      }
      if (op == Ntype_op::Sum) {
        xor_pairs.emplace(a, b);  // one input from each bank
        continue;
      }
      if (a.is_const() || b.is_const()) {
        continue;
      }
      const auto x = word(a), y = word(b);
      const auto reversed = users.find({y, x});
      auto& use = reversed != users.end() ? reversed->second : users[{x, y}];
      if (op == Ntype_op::EQ) {
        use.equality = true;
      } else if (op == Ntype_op::Xor) {
        use.data_xor = true;
      } else if (blast_gu::is_unsign(a) && blast_gu::is_unsign(b)) {
        use.unsigned_order = true;
      } else {
        use.signed_order = true;
      }
    }
    // Signed and unsigned comparisons can reuse the low carry tree and
    // equality's XORs. Avoid loading those XORs when they also drive data.
    for (const auto& [pair, use] : users) {
      if (use.equality && use.signed_order && use.unsigned_order && !use.data_xor) {
        xor_pairs.insert(pair);
      }
    }
  }

  [[nodiscard]] bool shares_propagates(hhds::Pin_class a, hhds::Pin_class b) const {
    if (xor_pairs.empty()) {
      return false;
    }
    const auto matches = [&](hhds::Pin_class x, hhds::Pin_class y) { return xor_pairs.contains({x, y}) || xor_pairs.contains({y, x}); };
    if (matches(a, b)) {
      return true;
    }
    const auto x = word(a), y = word(b);
    return (x != a || y != b) && matches(x, y);
  }

  // The product behind `pin`, through slices that start at bit zero. Null when it has its own adder.
  auto find(hhds::Pin_class pin) {
    auto at = rows.find(pin);
    while (at == rows.end() && !rows.empty() && !pin.is_const() && graph_util::type_op_of(pin.get_master_node()) == Ntype_op::Get_mask) {
      const auto range = graph_util::bit_range(pin.get_master_node());
      if (!range || range->first != 0) {
        break;
      }
      pin = graph_util::get_driver_of_sink_name(pin.get_master_node(), "a");
      at = rows.find(pin);
    }
    return at;
  }
};

// `first_bit`: And, Or, Xor, Not, Mux and Get_mask can leave out the bits below it (bit_order.hpp).
template <class Ops, class ReadBit, class Slots, class Refuse, class RefuseShift>
void blast_comb(const hhds::Node_class& n, int out_bits, Slots& slots, Ops& ops, const ReadBit& abc_bit, const Blast_options& defaults,
                const livehd::partition::Region_body& rb, const absl::flat_hash_set<hhds::Node_class>& region, const Refuse& refuse,
                const RefuseShift& refuse_shift_amount, bool preserve_output = false, Region_view<decltype(ops.zero())>* view = nullptr, int first_bit = 0) {
  // Resolve optional choices from the original options: copying disengaged
  // optional payloads before value_or triggers GCC's uninitialized analysis.
  auto sum_adder = defaults.sum_adder.value_or(defaults.adder);
  auto comparator_adder = defaults.comparator_adder.value_or(defaults.adder);
  auto multiplier_adder = defaults.multiplier_adder.value_or(defaults.adder);
  auto opts_ = defaults;
  if (defaults.timing_cone && defaults.timing_cone->contains(n)) {
    opts_.sum_adder_min_width = opts_.comparator_adder_min_width = 0;
  }
  const auto policy_attribute = n.attr(livehd::attrs::synth_policy);
  const auto node_policy = policy_attribute.has() ? livehd::synth_attr::read(policy_attribute.get()) : livehd::synth_attr::Policy{};
  if (defaults.inherited_adder && livehd::synth_attr::get(node_policy, "adder") != "auto") {
    opts_.adder = *defaults.inherited_adder;
    sum_adder = comparator_adder = multiplier_adder = opts_.adder;
    opts_.sum_adder_min_width = opts_.comparator_adder_min_width = 0;
  }
  if (defaults.inherited_multiplier && livehd::synth_attr::get(node_policy, "multiplier") != "auto") {
    opts_.multiplier = *defaults.inherited_multiplier;
  }
  if (defaults.inherited_barrel && livehd::synth_attr::get(node_policy, "barrel") != "auto") {
    opts_.reverse_barrel = *defaults.inherited_barrel;
  }
  if (policy_attribute.has()) {
    const auto adder = livehd::synth_attr::get(node_policy, "adder");
    if (opts_.source_adder && !adder.empty() && adder != "auto") {
      opts_.adder = *arith::parse_adder_kind(adder);
      sum_adder = comparator_adder = multiplier_adder = opts_.adder;
      opts_.sum_adder_min_width = opts_.comparator_adder_min_width = 0;
    }
    const auto mult = livehd::synth_attr::get(node_policy, "multiplier");
    if (opts_.source_multiplier && !mult.empty() && mult != "auto") {
      opts_.multiplier = *arith::parse_mult_kind(mult);
    }
    const auto barrel = livehd::synth_attr::get(node_policy, "barrel");
    if (opts_.source_barrel && !barrel.empty() && barrel != "auto") {
      opts_.reverse_barrel = barrel == "reverse";
    }
    if (auto b = node_policy.find("block_size"); opts_.source_block && b != node_policy.end()) {
      opts_.block_size = std::stoi(b->second.value);
    }
  }
  namespace gu = livehd::graph_util;
  using Bit = decltype(ops.zero());
  const auto op = gu::type_op_of(n);
  const auto out_pin = n.create_driver_pin(0);
  const auto abc_const0 = [&] { return ops.zero(); };
  const auto abc_const1 = [&] { return ops.one(); };
  const auto abc_const_bit = [&](bool v) { return v ? ops.one() : ops.zero(); };
  const auto abc_not = [&](Bit a) { return ops.inv(a); };
  const auto abc_bin = [&](Bit a, Bit b, char kind) { return kind == '&' ? ops.and_(a, b) : kind == '|' ? ops.or_(a, b) : ops.xor_(a, b); };
  const auto reduce = [&](std::vector<Bit>& level, char kind) {
    return level.empty() ? abc_const_bit(kind == '&') : arith::balanced_reduce(level, [&](Bit x, Bit y) { return abc_bin(x, y, kind); });
  };
  const auto abc_mux = [&](Bit sel, Bit t, Bit f) { return ops.or_(ops.and_(sel, t), ops.and_(ops.inv(sel), f)); };
  const auto real_width = [](const hhds::Pin_class& p) { return std::max(1, gu::real_width(p)); };
  const auto eff_width
      = [&](const hhds::Pin_class& p) { return p.is_const() ? std::max(1, static_cast<int>(gu::const_of(p).get_signed_bits())) : real_width(p); };
  // A constant pin carries no `pin_signed` attr, so `is_unsign` always says
  // "unsigned" for it, while abc_bit reads a NEGATIVE literal in two's
  // complement (sign-extending it): ask the value of a constant instead.
  const auto can_be_negative = [](const hhds::Pin_class& p) { return p.is_const() ? gu::const_of(p).is_negative() : !gu::is_unsign(p); };
  const auto abc_eff_bit = [&](const hhds::Pin_class& p, int i) {
    if (p.is_const() || i < eff_width(p)) {
      return abc_bit(p, i);
    }
    return gu::is_unsign(p) ? ops.zero() : abc_bit(p, eff_width(p) - 1);
  };
  if (op == Ntype_op::Not) {
    hhds::Pin_class a;
    for (const auto& in_pin : n.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      a = in_drv;
    }
    for (int b = first_bit; b < out_bits; ++b) {
      slots[b] = abc_not(abc_bit(a, b));
    }
  } else if (op == Ntype_op::Rxor || op == Ntype_op::Popcount) {
    const auto input = gu::get_driver_of_sink_name(n, "a");
    const int count = gu::reduction_count(n);
    if (op == Ntype_op::Popcount && view && !preserve_output && !view->observed(out_pin)) {
      const auto edges = out_pin.out_edges();
      if (edges.begin() != edges.end() && std::ranges::all_of(edges, [&](const auto& e) {
            const auto reader = e.sink.get_master_node();
            return region.contains(reader) && small_count_test(reader).has_value();
          })) {
        return;  // every reader looks at the word itself
      }
    }
    std::vector<Bit> level;
    for (int bit = 0; bit < count; ++bit) {
      level.push_back(abc_eff_bit(input, bit));
    }
    if (op == Ntype_op::Rxor) {
      slots[0] = level.empty() ? abc_const_bit(false) : reduce(level, '^');
      for (int bit = 1; bit < out_bits; ++bit) {
        slots[bit] = abc_const_bit(false);
      }
    } else {
      const auto kind = out_bits >= opts_.sum_adder_min_width ? sum_adder : opts_.adder;
      const auto ones = arith::build_popcount(kind, opts_.block_size, ops, level, out_bits);
      for (int bit = 0; bit < out_bits; ++bit) {
        slots[bit] = ones[bit];
      }
    }
  } else if (op == Ntype_op::Ror) {
    std::vector<Bit> level;
    for (const auto& in_pin : n.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      // eff_width, not real_width: a constant operand has no `bits` attr and
      // would contribute only its bit 0 (`|{x, 8'h80}` mapped to `|x`).
      for (int b = 0; b < eff_width(in_drv); ++b) {
        level.push_back(abc_eff_bit(in_drv, b));
      }
    }
    slots[0] = reduce(level, '|');
    for (int b = 1; b < out_bits; ++b) {
      slots[b] = abc_const_bit(false);
    }
  } else if (op == Ntype_op::And || op == Ntype_op::Or || op == Ntype_op::Xor) {
    char kind = op == Ntype_op::And ? '&' : (op == Ntype_op::Or ? '|' : '^');
    std::vector<hhds::Pin_class> ins;
    for (const auto& in_pin : n.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      ins.push_back(in_drv);
    }
    for (int b = first_bit; b < out_bits; ++b) {
      std::vector<Bit> level;
      level.reserve(ins.size());
      for (const auto& d : ins) {
        level.push_back(abc_bit(d, b));
      }
      slots[b] = level.empty() ? abc_const_bit(false) : reduce(level, kind);
    }
  } else if (op == Ntype_op::Hotmux) {
    const auto inputs = gu::hotmux_inputs(n);
    std::vector<Bit> controls;
    controls.reserve(inputs.arms.size());
    for (const auto& [control, value] : inputs.arms) {
      std::vector<Bit> predicate;
      for (int bit = 0; bit < eff_width(control); ++bit) {
        predicate.push_back(abc_bit(control, bit));
      }
      controls.push_back(reduce(predicate, '|'));
    }
    auto none = abc_const1();
    if (!inputs.fallback.is_invalid()) {
      // Build the default predicate only at mapping time, with balanced depth.
      std::vector<Bit> level;
      for (auto control : controls) {
        level.push_back(abc_not(control));
      }
      none = reduce(level, '&');
    }
    for (int b = 0; b < out_bits; ++b) {
      std::vector<Bit> products;
      for (size_t i = 0; i < inputs.arms.size(); ++i) {
        if (controls[i] != abc_const0()) {
          products.push_back(abc_bin(controls[i], abc_bit(inputs.arms[i].second, b), '&'));
        }
      }
      if (!inputs.fallback.is_invalid() && none != abc_const0()) {
        products.push_back(abc_bin(none, abc_bit(inputs.fallback, b), '&'));
      }
      slots[b] = reduce(products, '|');
    }
  } else if (op == Ntype_op::Mux) {
    struct Inputs {
      hhds::Pin_class sel;
      absl::btree_map<int, hhds::Pin_class> data;  // pid-1 (value) -> driver; ordered so the OR-tree is deterministic
      bool two_arms() const { return data.size() == 2 && data.contains(0) && data.contains(1); }
    };
    const auto inputs_of = [](const hhds::Node_class& mux) {
      Inputs in;
      for (const auto& in_pin : mux.inp_sorted_pins()) {
        if (const auto pid = in_pin.get_port_id(); pid == 0) {
          in.sel = in_pin.get_driver_pin();
        } else {
          in.data[static_cast<int>(pid) - 1] = in_pin.get_driver_pin();
        }
      }
      return in;
    };
    // A two-arm Mux is a condition, as in cgen's `if (sel)`: a wide
    // predicate such as `a & 0x80` selects the true arm when ANY bit is set.
    // Comparing that selector to the integer 1 drops both arms for 0x80.
    const auto condition_of = [&](const hhds::Pin_class& sel) {
      if (sel.is_const() && !gu::const_of(sel).has_unknowns()) {
        return abc_const_bit(!gu::const_of(sel).is_known_zero());
      }
      std::vector<Bit> bits;
      for (int sb = 0; sb < std::max(1, static_cast<int>(gu::bits_of(sel))); ++sb) {
        bits.push_back(abc_bit(sel, sb));
      }
      return reduce(bits, '|');
    };
    // What the Mux selects while each of these bits has the value beside it. An arm that no selector value reaches is not
    // listed: it may be a syntactic self-hold or an invalid one that refers to itself, so its data must not be demanded.
    using When = std::vector<std::pair<Bit, bool>>;
    std::vector<std::pair<hhds::Pin_class, When>> arms;
    const auto in = inputs_of(n);
    if (in.two_arms()) {
      const auto condition = condition_of(in.sel);
      // The Mux that reads `pin`, when that is all that sees it and both have two arms.
      const auto next_in_tree = [&](const hhds::Pin_class& pin) -> hhds::Node_class {
        const auto two_arms = [&](const hhds::Pin_class& out) {
          const auto mux = out.get_master_node();
          return gu::type_op_of(mux) == Ntype_op::Mux && region.contains(mux) && gu::bits_of(out) == gu::bits_of(out_pin) && inputs_of(mux).two_arms();
        };
        if (pin.is_const() || view->observed(pin) || !two_arms(pin)) {
          return {};
        }
        hhds::Node_class reader;
        for (const auto& e : pin.out_edges()) {
          if (!reader.is_invalid() || e.sink.get_port_id() == 0) {
            return {};
          }
          reader = e.sink.get_master_node();
        }
        return !reader.is_invalid() && two_arms(reader.create_driver_pin(0)) ? reader : hhds::Node_class{};
      };
      if (view && next_in_tree(out_pin).is_invalid()) {
        // The last Mux of a tree. As many conditions as the number of an arm has bits: they are that number.
        absl::flat_hash_set<Bit> number;
        When when;
        // A priority chain can be arbitrarily deep. Stop before recursion and copies of the path dominate the blast.
        constexpr size_t kMaxDecodeDepth = sizeof(size_t) * CHAR_BIT;
        bool too_deep = false;
        const auto gather = [&](auto& self, const Inputs& mux, Bit bit) -> void {
          if (when.size() == kMaxDecodeDepth) {
            too_deep = true;
            return;
          }
          const bool constant = bit == abc_const0() || bit == abc_const1();
          if (!constant) {
            number.insert(bit);
          }
          for (const bool value : {false, true}) {
            if (too_deep) {
              return;
            }
            if (constant && value != (bit == abc_const1())) {
              continue;
            }
            const auto& pin = mux.data.at(value);
            when.emplace_back(bit, value);
            if (next_in_tree(pin).is_invalid()) {
              arms.emplace_back(pin, when);
            } else {
              const auto below = inputs_of(pin.get_master_node());
              self(self, below, condition_of(below.sel));
            }
            when.pop_back();
          }
        };
        gather(gather, in, condition);
        const bool word_select = !too_deep && arms.size() >= 4 && number.size() <= static_cast<size_t>(std::bit_width(arms.size() - 1));
        view->word_select |= word_select;
        if (!word_select || !opts_.decoded_muxes) {
          arms.clear();
        }
      }
      if (arms.empty()) {
        for (int b = first_bit; b < out_bits; ++b) {
          slots[b] = condition == abc_const0()   ? abc_bit(in.data.at(0), b)
                     : condition == abc_const1() ? abc_bit(in.data.at(1), b)
                                                 : abc_mux(condition, abc_bit(in.data.at(1), b), abc_bit(in.data.at(0), b));
        }
        return;
      }
    } else {
      const int width = eff_width(in.sel);
      for (const auto& [v, drv] : in.data) {
        // Arm numbers are zero-extended to the selector width.
        auto index = static_cast<unsigned>(v);
        When when;
        bool never = width < std::numeric_limits<unsigned>::digits && index >> width != 0;  // a number that the selector cannot have
        for (int sb = 0; sb < width && !never; ++sb) {
          const bool value = (index & 1U) != 0;
          index >>= 1;
          const auto bit = abc_bit(in.sel, sb);
          if (bit == abc_const0() || bit == abc_const1()) {
            never = value != (bit == abc_const1());
          } else {
            when.emplace_back(bit, value);
          }
        }
        if (!never) {
          arms.emplace_back(drv, std::move(when));
        }
      }
    }
    std::vector<std::optional<Bit>> hits(arms.size());  // all conditions of an arm hold
    for (int b = first_bit; b < out_bits; ++b) {
      std::vector<Bit> products;
      products.reserve(arms.size());
      for (size_t i = 0; i < arms.size(); ++i) {
        if (!hits[i]) {
          std::vector<Bit> literals;
          for (const auto& [bit, value] : arms[i].second) {
            literals.push_back(value ? bit : abc_not(bit));
          }
          hits[i] = reduce(literals, '&');
        }
        if (*hits[i] != abc_const0()) {
          const auto term = abc_bit(arms[i].first, b);
          products.push_back(abc_bin(term, *hits[i], '&'));
        }
      }
      slots[b] = reduce(products, '|');
    }
  } else if (op == Ntype_op::Get_mask) {
    // out[j] = a[positions[j]] where positions = mask-selected source bits.
    auto a_drv = gu::get_driver_of_sink_name(n, "a");
    if (view && view->find(a_drv) != view->rows.end()) {
      return;  // the sum behind it reads the rows
    }
    const auto m_drv = livehd::graph_util::bit_range(n);
    if (!m_drv.has_value()) {
      refuse(n, "unsupported-cell", "unsupported", "get_mask requires constant lo/hi endpoints for technology mapping", {},
             gu::get_driver_of_sink_name(n, "lo"), "endpoint driven here");
    } else {
      const auto [lo, hi] = *m_drv;
      const int span = hi - lo;
      for (int b = first_bit; b < out_bits; ++b) {
        slots[b] = b < span ? abc_bit(a_drv, lo + b) : abc_const_bit(false);
      }
    }
  } else if (op == Ntype_op::Set_mask) {
    // Pure wiring, resolved lazily by abc_bit above. Do not materialize every
    // bit of a wide sparse-update bus here.
    const auto m_drv = livehd::graph_util::bit_range(n);
    if (!m_drv.has_value()) {
      refuse(n, "unsupported-cell", "unsupported", "set_mask requires constant lo/hi endpoints for technology mapping", {},
             gu::get_driver_of_sink_name(n, "lo"), "endpoint driven here");
    }
  } else if (op == Ntype_op::Sext) {
    // The Sext cell's `b` is the KEPT BIT COUNT, so the sign bit sits at
    // `keep-1` -- the same convention inou/cgen emits (`$signed(a[keep-1:0])`)
    // and pass/lec/encode proves against. out[i] = a[min(i, keep-1)].
    auto a_drv = gu::get_driver_of_sink_name(n, "a");
    auto b_drv = gu::get_driver_of_sink_name(n, "b");
    if (!b_drv.is_const()) {
      refuse(n, "unsupported-cell", "unsupported", "sext has a non-constant bit position, which cannot be technology-mapped", {}, b_drv,
             "bit position driven here");
    } else if (int keep = static_cast<int>(gu::const_of(b_drv).to_just_i64()); keep < 1) {
      refuse(n, "unsupported-cell", "unsupported", "sext keeps a non-positive number of bits, which has no gate-level meaning", {}, b_drv,
             "kept bit count driven here");
    } else {
      const int sign_bit = keep - 1;
      for (int b = 0; b < out_bits; ++b) {
        slots[b] = abc_bit(a_drv, std::min(b, sign_bit));
      }
    }
  } else if (op == Ntype_op::Sum) {
    std::vector<arith::Sum_operand<Bit>> operands;
    for (const auto& in_pin : n.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      if (view) {
        if (auto product = view->find(in_drv); product != view->rows.end()) {
          for (auto& row : product->second) {
            operands.push_back({std::move(row), false, Ntype::sink_bank(op, in_pin.get_port_id()) == 1});
          }
          view->rows.erase(product);
          continue;
        }
      }
      // Every operand has its OWN sink pid; the add/subtract bank is the pid's
      // PARITY (Ntype::sink_bank, graph/cell.hpp).
      arith::Sum_operand<Bit> operand;
      operand.is_signed = !gu::is_unsign(in_drv);
      operand.subtract = Ntype::sink_bank(op, in_pin.get_port_id()) == 1;
      const int width = in_drv.is_const() ? out_bits : std::min(real_width(in_drv), out_bits);
      operand.bits.reserve(width);
      for (int i = 0; i < width; ++i) {
        operand.bits.push_back(abc_bit(in_drv, i));
      }
      operands.push_back(std::move(operand));
    }
    const int bs = opts_.block_size > 0 ? opts_.block_size : arith::default_block_size(out_bits);
    const auto kind = out_bits >= opts_.sum_adder_min_width ? sum_adder : opts_.adder;
    auto acc = arith::build_sum(kind, bs, ops, operands, out_bits);
    for (int b = 0; b < out_bits; ++b) {
      slots[b] = acc[b];
    }
  } else if (const auto test = small_count_test(n); test && region.contains(test->count.get_master_node())) {
    const auto counter = test->count.get_master_node();
    const auto input = gu::get_driver_of_sink_name(counter, "a");
    std::vector<Bit> bits;
    for (int bit = 0; bit < gu::reduction_count(counter); ++bit) {
      bits.push_back(abc_eff_bit(input, bit));
    }
    const auto ones = arith::build_any_many(ops, bits);
    const auto none = ops.inv(ones.any), few = ops.inv(ones.many);
    switch (test->is) {
      case Small_count_test::none    : slots[0] = none; break;
      case Small_count_test::any     : slots[0] = ones.any; break;
      case Small_count_test::one     : slots[0] = ops.and_(ones.any, few); break;
      case Small_count_test::at_most1: slots[0] = few; break;
      case Small_count_test::many    : slots[0] = ones.many; break;
    }
    for (int b = 1; b < out_bits; ++b) {
      slots[b] = abc_const_bit(false);
    }
  } else if (op == Ntype_op::LT || op == Ntype_op::GT) {
    // Every cross-bank pair must satisfy the relation. Comparing just the
    // last driver of each bank makes the result depend on operand order.
    std::vector<hhds::Pin_class> lhs, rhs;
    for (const auto& sink : n.inp_sorted_pins()) {
      (Ntype::sink_bank(op, sink.get_port_id()) == 0 ? lhs : rhs).push_back(sink.get_driver_pin());
    }
    if (lhs.empty() || rhs.empty()) {
      refuse(n, "invalid-compare", "unsupported", "LT/GT requires an operand in each bank", "check the comparison's input banks");
      return;
    }
    std::vector<Bit> predicates;
    for (auto a : lhs) {
      for (auto b : rhs) {
        const bool a_unsigned = !can_be_negative(a), b_unsigned = !can_be_negative(b);
        const bool uns = a_unsigned && b_unsigned;
        // In mixed comparisons extend unsigned magnitudes with a zero
        // before the signed builder flips both sign bits.
        const int w = uns ? std::max(eff_width(a), eff_width(b)) : std::max(eff_width(a) + int(a_unsigned), eff_width(b) + int(b_unsigned)) + 1;
        const int bs = opts_.block_size > 0 ? opts_.block_size : arith::default_block_size(w);
        std::vector<Bit> av(w), bv(w);
        for (int i = 0; i < w; ++i) {
          av[i] = abc_eff_bit(a, i);
          bv[i] = abc_eff_bit(b, i);
        }
        const auto kind = w >= opts_.comparator_adder_min_width ? comparator_adder : opts_.adder;
        const bool standalone = view && !view->shares_propagates(a, b);
        if (op == Ntype_op::GT) {
          av.swap(bv);
        }
        predicates.push_back(arith::build_lt(kind, bs, ops, std::move(av), std::move(bv), uns, standalone));
      }
    }
    slots[0] = reduce(predicates, '&');
    for (int b = 1; b < out_bits; ++b) {
      slots[b] = abc_const0();
    }
  } else if (op == Ntype_op::EQ) {
    // 1-bit result; n-ary all-equal (operands on pid 0). Compare at
    // max(width)+1 so sign-extension differences are caught.
    std::vector<hhds::Pin_class> ds;
    for (const auto& in_pin : n.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      ds.push_back(in_drv);
    }
    if (ds.size() <= 1) {
      slots[0] = abc_const_bit(true);
    } else {
      // A constant operand usually carries NO bits attribute (bits_of == 0):
      // size it from its VALUE (eff_width), or an all-constant compare -- the
      // shape mem_lower builds for a constant-address port -- degenerates to
      // a 1-bit (parity) compare and every EQ against a constant wider than
      // its other operand only checks the low bits (x[3:0] == 8'd100 mapped
      // to x == 4). Soundness fix, LEC-verified on the multi-write tile.
      int w = 0;
      for (const auto& d : ds) {
        w = std::max(w, d.is_const() ? eff_width(d) : gu::bits_of(d));
      }
      ++w;
      std::vector<std::vector<Bit>> operands(ds.size());
      for (size_t k = 0; k < ds.size(); ++k) {
        operands[k].resize(w);
        for (int i = 0; i < w; ++i) {
          operands[k][i] = abc_bit(ds[k], i);
        }
      }
      slots[0] = arith::build_eq(ops, operands);
    }
    for (int b = 1; b < out_bits; ++b) {
      slots[b] = abc_const_bit(false);
    }
  } else if (op == Ntype_op::SHL) {
    // Logical left shift, in a single combinational cone. pid 0 = value `a`,
    // pid 1 = shift amount `b` (both single-driver; the old one-hot multi-shift
    // `n<<(b0,b1,…)` form was removed). The cvc5 LEC encodes SHL identically
    // (fit `a` to the result width, shift unsigned). A CONSTANT amount becomes
    // pure bit re-wiring; a RUNTIME amount becomes a barrel/log shifter
    // (arith::build_shl). `a` is sign/zero extended to out_bits by abc_bit,
    // matching the LEC's fit-to-W.
    hhds::Pin_class a_d;
    hhds::Pin_class b_d;
    for (const auto& in_pin : n.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      if (in_pin.get_port_id() == 0) {
        a_d = in_drv;
      } else if (in_pin.get_port_id() == 1) {
        b_d = in_drv;
      }
    }
    std::vector<Bit> av(out_bits);
    for (int i = 0; i < out_bits; ++i) {
      av[i] = abc_bit(a_d, i);
    }
    std::vector<Bit> sh;  // empty => no amount (result == a)
    if (!b_d.is_invalid()) {
      if (b_d.is_const()) {
        const auto& amt_c = gu::const_of(b_d);
        if (amt_c.has_unknowns() || amt_c.is_negative()) {
          // Unknown and negative are DIFFERENT failures and get different
          // reports. An unknown (`?`) amount is a value that was never given
          // a definite assignment -- ABC has no X, so the shift cannot be
          // mapped. A NEGATIVE amount is a livehd bug: no hardware shift
          // takes one, and upass.bitwidth rejects it upstream, so one
          // reaching synthesis means an earlier pass folded/lowered it wrong.
          // Neither case touches a RUNTIME amount, which is fully supported
          // (it becomes the barrel shifter built below).
          refuse_shift_amount(n, "shl", amt_c, b_d);
        } else {
          // Clean non-negative integer: out[i] = a[i-amt], 0 below. A value too
          // big for i64 (or simply >= out_bits) shifts everything out -> 0.
          int64_t amt = amt_c.is_just_i64() ? amt_c.to_just_i64() : static_cast<int64_t>(out_bits);
          sh.resize(out_bits);
          for (int i = 0; i < out_bits; ++i) {
            sh[i] = (i - amt >= 0) ? av[static_cast<int>(i - amt)] : abc_const_bit(false);
          }
        }
      } else {
        int bw = gu::bits_of(b_d);
        if (bw <= 0) {
          bw = 1;
        }
        std::vector<Bit> bv(bw);
        for (int i = 0; i < bw; ++i) {
          bv[i] = abc_bit(b_d, i);  // unsigned shift count
        }
        sh = arith::build_shl(ops, av, bv, out_bits, opts_.reverse_barrel);
      }
    }
    for (int b = 0; b < out_bits; ++b) {
      slots[b] = sh.empty() ? av[b] : sh[b];
    }
  } else if (op == Ntype_op::SRA) {
    // Right shift: pid 0 = value `a` (single), pid 1 = shift amount `b`
    // (single). Arithmetic (sign-replicating) when `a` is signed, logical
    // otherwise — mirroring Verilog `>>>` and the cvc5 LEC (BITVECTOR_ASHR vs
    // BITVECTOR_LSHR). A right shift pulls bits DOWN from higher positions, so
    // the value must be at its FULL width before shifting. Keep every amount
    // bit: the count is self-determined, and high bits mean overshift rather
    // than wrapping back to a small count. Unlike the SMT encoder, the bit
    // builder can use different data/count widths, so only `a` is extended to
    // cw = max(operand_width, output_width), and
    // the low out_bits become the result. A CONSTANT amount becomes pure bit
    // re-wiring; a RUNTIME amount a combinational barrel shifter (build_shr).
    hhds::Pin_class a_d;
    hhds::Pin_class b_d;
    for (const auto& in_pin : n.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      if (in_pin.get_port_id() == 0) {
        if (a_d.is_invalid()) {
          a_d = in_drv;
        }
      } else if (in_pin.get_port_id() == 1) {
        if (b_d.is_invalid()) {
          b_d = in_drv;  // first amount driver, matching the LEC's pid(1)[0]
        }
      }
    }
    bool a_sign = can_be_negative(a_d);              // `2'sb10 >>> n` fills with its sign too
    int a_width = eff_width(a_d);                    // operand width as the LEC reads it (port=bits_of, internal=real_width)
    int out_w = real_width(out_pin);                 // result magnitude width (LEC W)
    int cw = std::max(a_width, std::max(out_w, 1));  // shift at the wider of the two
    int demand_w = out_w;
    bool sliced_demand = false;
    // Constant slices and AND masks are wiring. If every in-region consumer only
    // selects a narrow prefix of this shift, build just the barrel-shifter
    // window that can affect those selected bits. A region output or any
    // other consumer conservatively demands the full result.
    if (!preserve_output && std::none_of(rb.outputs.begin(), rb.outputs.end(), [&](const auto& port) { return port.src_driver == out_pin; })) {
      int selected_hi = 0;
      bool all_slices = true;
      bool saw_use = false;
      for (const auto& e : out_pin.out_edges()) {
        auto sink_node = e.sink.get_master_node();
        if (!region.contains(sink_node)) {
          all_slices = false;
          break;
        }
        // mask_unread_color_outputs inserts an AND in the producer's
        // region when the actual slice is across a color boundary.
        if (gu::type_op_of(sink_node) == Ntype_op::And) {
          int hi = out_w;
          for (const auto& in : sink_node.inp_sorted_pins()) {
            const auto drv = in.get_driver_pin();
            if (drv.is_const()) {
              const auto& mask = gu::const_of(drv);
              if (!mask.has_unknowns() && !mask.is_negative()) {
                hi = std::min(hi, mask.get_payload_bits());
              }
            }
          }
          selected_hi = std::max(selected_hi, hi);
          saw_use = true;
          continue;
        }
        if (gu::type_op_of(sink_node) != Ntype_op::Get_mask) {
          all_slices = false;
          break;
        }
        const auto mask_drv = livehd::graph_util::bit_range(sink_node);
        if (!mask_drv.has_value()) {
          all_slices = false;
          break;
        }
        const auto& mask = livehd::graph_util::mask_window_const(mask_drv->first, mask_drv->second);
        if (mask.is_negative()) {
          all_slices = false;
          break;
        }
        const int wanted = std::max(0, real_width(sink_node.create_driver_pin(0)));
        int found = 0;
        int hi = 0;
        for (int bit = 0; bit < static_cast<int>(mask.get_signed_bits()) && found < wanted; ++bit) {
          if (mask.bit_test(bit)) {
            hi = bit + 1;
            ++found;
          }
        }
        selected_hi = std::max(selected_hi, hi);
        saw_use = true;
      }
      if (all_slices && saw_use && selected_hi > 0 && selected_hi < out_w) {
        demand_w = selected_hi;
        sliced_demand = true;
      }
    }
    if (sliced_demand && opts_.verbose) {
      std::print("[pass.abc] region '{}': right-shift demand reduced from {} to {} bits\n", rb.module_name, out_w, demand_w);
    }
    std::vector<Bit> av(cw);
    for (int i = 0; i < cw; ++i) {
      av[i] = abc_eff_bit(a_d, i);  // a, sign/zero-extended (past its effective width) to the shift width cw
    }
    Bit fill = a_sign ? av[cw - 1] : abc_const_bit(false);  // sign bit (arith) or 0 (logical)
    std::vector<Bit> res;                                   // cw-wide shifted value
    if (b_d.is_const()) {
      const auto& amt_c = gu::const_of(b_d);
      if (amt_c.has_unknowns() || amt_c.is_negative()) {
        refuse_shift_amount(n, "sra", amt_c, b_d);  // see the SHL arm for why the two cases are reported apart
      } else {
        int64_t amt = amt_c.is_just_i64() ? amt_c.to_just_i64() : static_cast<int64_t>(cw);
        res.resize(demand_w);
        for (int i = 0; i < demand_w; ++i) {
          res[i] = (amt < cw && i + amt < cw) ? av[static_cast<int>(i + amt)] : fill;  // amt >= cw => all fill
        }
      }
    } else {
      int nb = eff_width(b_d);  // all self-determined amount bits participate in overshift detection
      std::vector<Bit> bv(nb);
      for (int i = 0; i < nb; ++i) {
        bv[i] = abc_bit(b_d, i);  // unsigned shift count (i < eff width, so the real bit)
      }
      // Recognize amount = f(index) for an affine index*scale + bias chain.
      // This is the canonical packed dynamic word-select lowering. With a
      // narrow demanded prefix, select directly among source words rather
      // than building a full-width barrel.
      //
      // The affine form needs a NARROW demand, not specifically a sliced one: a
      // shift whose own result is already narrower than its operand (a ware
      // module narrows its output port to the demanded width, so its consumer
      // is a module port, never an in-region Get_mask) is the same word select.
      const bool narrow_demand = sliced_demand || demand_w < cw;
      hhds::Pin_class index;
      std::vector<uint64_t> amounts;  // the amount net's value for each index value
      if (narrow_demand) {
        // index*scale + bias in any spelling (affine_amount.hpp), every link
        // in this region and the index read as a non-negative value.
        if (const auto chain = affine_chain(b_d); chain && gu::is_unsign(chain->index)) {
          const int iw = eff_width(chain->index);
          bool valid = iw > 0 && iw <= 16
                       && (uint64_t{1} << iw) * static_cast<uint64_t>(demand_w) < static_cast<uint64_t>(cw) * static_cast<uint64_t>(std::max(nb, 1));
          for (size_t i = 0; valid && i < chain->links.size(); ++i) {
            valid = region.contains(chain->links[i].first);
          }
          // The two lowerings must agree, because only a COST heuristic picks
          // between them. The generic barrel reads the amount as the nb-bit
          // net it is, so each index value's table entry is the EXACT value
          // of that net: every link computed and truncated to its own width
          // (a wrapping link, like satopt's odc narrowing of the amount, stays
          // a wrap), then the low nb bits the barrel reads.
          for (uint64_t v = 0; valid && v < (uint64_t{1} << iw); ++v) {
            const auto amt = chain->eval(v);
            valid = amt.has_value();
            if (valid) {
              amounts.push_back(nb < 63 ? (*amt & ((uint64_t{1} << nb) - 1)) : *amt);
            }
          }
          if (valid) {
            index = chain->index;
          } else {
            amounts.clear();
          }
        }
      }
      if (!amounts.empty()) {
        const int index_w = eff_width(index);
        std::vector<Bit> iv(index_w);
        for (int i = 0; i < index_w; ++i) {
          iv[i] = abc_bit(index, i);
        }
        res = arith::build_table_shr_prefix(ops, av, iv, fill, amounts, demand_w);
        if (opts_.verbose) {
          std::print("[pass.abc] region '{}': affine right shift selected ({} output bits, {}-bit index)\n", rb.module_name, demand_w, index_w);
        }
      } else {
        res = arith::build_shr_prefix(ops, av, bv, fill, demand_w, opts_.reverse_barrel);
      }
    }
    // result = low out_w bits of the cw-wide shift. The bit(s) above the
    // magnitude width follow the RESULT's sign, which Verilog takes from the
    // LEFT operand (the amount never counts): the LEC's SRA arm carries
    // `out_signed |= a.is_signed` and sign-extends the W-bit result into a
    // wider consumer/port, and cgen emits `$signed(a) >>> n`, which
    // sign-fills. tolg's bind_result stamps the pin unsigned even for an
    // arithmetic shift, so the "spare" slot is NOT always 0 -- padding it
    // with const0 zero-extended a negative result (abc_mathops __c5: c = -8,
    // n = 0 read 8 instead of 24 on the 5-bit region boundary). Replicate
    // the top kept bit for a signed operand; a logical shift still pads 0.
    Bit pad = abc_const_bit(false);
    if (a_sign && out_w > 0 && out_w <= static_cast<int>(res.size())) {
      pad = res[out_w - 1];
    }
    for (int b = 0; b < out_bits; ++b) {
      slots[b] = (b < out_w && b < static_cast<int>(res.size())) ? res[b] : pad;
    }
  } else if (op == Ntype_op::Div || op == Ntype_op::Rem) {
    const auto a = gu::get_driver_of_sink_name(n, "a");
    const auto b = gu::get_driver_of_sink_name(n, "b");
    // eff_width, NOT real_width: a constant driver carries no `bits` attr, so
    // real_width clamps it to 1 and the `i < width` loop below would silently
    // drop its high bits (`x / 300` mapped as `x / (300 & 0xF)` = `x / 12`).
    // Same soundness fix the EQ/LT arms already carry.
    const int width = std::max({eff_width(a), eff_width(b), real_width(out_pin), 1});
    const int bs = opts_.block_size > 0 ? opts_.block_size : arith::default_block_size(width);
    std::vector<Bit> av(width), bv(width);
    for (int i = 0; i < width; ++i) {
      av[i] = abc_eff_bit(a, i);
      bv[i] = abc_eff_bit(b, i);
    }
    // Handing build_div a two's-complement -2 with b_signed=false divides by
    // 2^w-2 and returns 0 for every input.
    const auto result = op == Ntype_op::Rem ? arith::build_rem(opts_.adder, bs, ops, av, bv, can_be_negative(a), can_be_negative(b))
                                            : arith::build_div(opts_.adder, bs, ops, av, bv, can_be_negative(a), can_be_negative(b));
    for (int i = 0; i < out_bits; ++i) {
      slots[i] = i < width ? result[i] : (gu::is_unsign(out_pin) ? abc_const_bit(false) : result.back());
    }
  } else if (op == Ntype_op::Mult) {
    // n-ary product of every input driver (all on pid 0), at width out_bits
    // (the bitwidth-resolved result width). Each operand is sign/zero-extended
    // to out_bits by abc_bit and the running product is kept mod 2^out_bits, so
    // the low out_bits are correct for signed and unsigned operands alike —
    // matching the LEC (fit each operand to W, then BITVECTOR_MULT). A simple
    // single-cycle array multiplier (build_mul) reuses the selected adder for
    // partial-product accumulation. An empty product is 1 (LEC convention).
    std::vector<hhds::Pin_class> ds;
    for (const auto& in_pin : n.inp_sorted_pins()) {
      const auto in_drv = in_pin.get_driver_pin();
      ds.push_back(in_drv);
    }
    int out_w = std::min(out_bits, real_width(out_pin));  // the bits anyone reads: the product is mod 2^out_w
    int bs = opts_.block_size > 0 ? opts_.block_size : arith::default_block_size(out_w);
    auto extend = [&](const hhds::Pin_class& d) {
      std::vector<Bit> v(out_w);
      for (int i = 0; i < out_w; ++i) {
        v[i] = abc_eff_bit(d, i);  // operand fit to out_w at its effective width (no stray internal spare bit)
      }
      return v;
    };
    // One constant factor: the product mod 2^out_w is a sum of shifted copies of
    // the other factor, one per set bit (a power of two is pure wiring). Doing it
    // here, ahead of the architecture dispatch, keeps every multiplier choice
    // (array/tree/csa/sn) and both mappers from building a generic compressor
    // network around constant partial-product rows.
    std::optional<std::vector<Bit>> constant_product;
    if (ds.size() == 2 && out_w > 0 && out_w <= 62) {
      const int ck = ds[0].is_const() ? 0 : (ds[1].is_const() ? 1 : -1);
      if (ck >= 0 && !ds[1 - ck].is_const()) {
        const auto& cv = gu::const_of(ds[ck]);
        if (!cv.has_unknowns() && cv.is_just_i64()) {
          // Non-adjacent form of the factor mod 2^out_w: the fewest +/- shifted
          // copies of the other operand (0x7F is 128 - 1, not seven rows).
          const uint64_t mask = (uint64_t{1} << out_w) - 1;
          int64_t v = static_cast<int64_t>(static_cast<uint64_t>(cv.to_just_i64()) & mask);
          const auto other = extend(ds[1 - ck]);
          std::vector<arith::Sum_operand<Bit>> terms;
          for (int j = 0; v != 0 && j < out_w; ++j, v >>= 1) {
            if ((v & 1) == 0) {
              continue;
            }
            const int digit = 2 - static_cast<int>(v & 3);  // +1 when ...01, -1 when ...11
            v -= digit;
            arith::Sum_operand<Bit> term;
            term.subtract = digit < 0;
            term.bits.assign(out_w, abc_const_bit(false));
            for (int i = 0; i + j < out_w; ++i) {
              term.bits[i + j] = other[i];
            }
            terms.push_back(std::move(term));
          }
          if (terms.empty()) {
            constant_product = std::vector<Bit>(out_w, abc_const_bit(false));
          } else if (terms.size() == 1 && !terms[0].subtract) {
            constant_product = std::move(terms[0].bits);
          } else {
            constant_product = arith::build_sum(multiplier_adder, bs, ops, terms, out_w);
          }
        }
      }
    }
    std::vector<Bit> acc;
    if (ds.empty()) {
      acc.assign(out_w, abc_const_bit(false));
      if (out_w > 0) {
        acc[0] = abc_const_bit(true);  // empty product == 1
      }
    } else if (constant_product) {
      acc = std::move(*constant_product);
    } else {
      if ((opts_.multiplier == arith::Mult_kind::tdm || opts_.multiplier == arith::Mult_kind::dadda) && ds.size() > 1) {
        const auto native_bits = [&](const hhds::Pin_class& d) {
          std::vector<Bit> v(std::min(eff_width(d), out_w));
          for (size_t i = 0; i < v.size(); ++i) {
            v[i] = abc_eff_bit(d, i);
          }
          return v;
        };
        // A row of the matrix costs an adder. A factor written out to the width of the result, a zero or sign extension,
        // has as many rows as it has bits of its own: the rest are copies of one bit. When the factor reaches the top of
        // the result it means the same read as signed, since the two values differ by a multiple of 2^out_w.
        bool same_value = true;
        const auto factor = [&](const hhds::Pin_class& d, bool& is_signed) {
          auto v = native_bits(d);
          is_signed = can_be_negative(d);
          same_value = same_value && eff_width(d) <= out_w;
          if constexpr (requires(Bit x) { x == x; }) {
            if (v.back() == ops.zero()) {
              while (v.size() > 1 && v.back() == ops.zero()) {
                v.pop_back();
              }
              is_signed = false;
            } else if (is_signed || static_cast<int>(v.size()) >= out_w) {
              const auto written = v.size();
              while (v.size() > 1 && v.back() == v[v.size() - 2]) {
                v.pop_back();
              }
              if (v.size() < written && !is_signed) {
                is_signed = true;
                same_value = false;
              }
            }
          }
          return v;
        };
        bool acc_signed = false;
        acc = factor(ds[0], acc_signed);
        // x * x: the squarer places each symmetric partial product once.
        const bool squared = ds.size() == 2 && ds[0] == ds[1];
        // The only sum that reads the product can add its two rows instead. The sum must not see beyond the bits that
        // reach it unchanged, unless they are the whole product.
        if (view && opts_.multiplier == arith::Mult_kind::dadda && !preserve_output && ds.size() == 2 && !ds[0].is_const() && !ds[1].is_const()
            && !policy_attribute.has()) {
          const auto only_reader = [&](const hhds::Pin_class& pin) {
            hhds::Pin_class reader;
            for (const auto& e : pin.out_edges()) {
              if (!reader.is_invalid() || !region.contains(e.sink.get_master_node())) {
                return hhds::Pin_class{};
              }
              reader = e.sink;
            }
            return view->observed(pin) ? hhds::Pin_class{} : reader;
          };
          int known = out_w;
          auto reader = only_reader(out_pin);
          bool sliced = false;
          while (!reader.is_invalid() && gu::type_op_of(reader.get_master_node()) == Ntype_op::Get_mask) {
            const auto slice = reader.get_master_node();
            const auto range = gu::bit_range(slice);
            const auto bits = slice.create_driver_pin(0);
            if (reader.get_port_id() != 0 || !range || range->first != 0) {
              reader = {};
              break;
            }
            sliced = true;
            known = std::min({known, range->second, real_width(bits)});
            reader = only_reader(bits);
          }
          if (!reader.is_invalid() && gu::type_op_of(reader.get_master_node()) == Ntype_op::Sum) {
            const int need = view->width(reader.get_master_node());
            bool rhs_signed = false;
            auto rhs = factor(ds[1], rhs_signed);
            const bool signed_product = acc_signed || rhs_signed;
            const auto exact = static_cast<int>(acc.size() + rhs.size()) + (acc_signed != rhs_signed);
            const bool whole = same_value && !sliced && exact <= known && signed_product != gu::is_unsign(out_pin);
            if (need <= known || whole) {
              view->rows.emplace(out_pin, arith::matrix_rows(opts_.multiplier, ops, std::move(acc), std::move(rhs), acc_signed, rhs_signed, squared,
                                                             static_cast<size_t>(need)));
              return;
            }
          }
        }
        for (size_t k = 1; k < ds.size(); ++k) {
          bool rhs_signed = false;
          const auto rhs = factor(ds[k], rhs_signed);
          // A full-width unsigned intermediate keeps a zero sign guard when
          // multiplied by another signed operand; each stage remains modulo W.
          acc = arith::build_mul(opts_.multiplier, multiplier_adder, bs, ops, acc, rhs, out_w, acc_signed, rhs_signed, squared);
          acc_signed = acc_signed || rhs_signed;
        }
      } else {
        acc = extend(ds[0]);
        for (size_t k = 1; k < ds.size(); ++k) {
          acc = arith::build_mul(opts_.multiplier, multiplier_adder, bs, ops, acc, extend(ds[k]), out_w);
        }
      }
    }
    // low out_w bits are the product; the spare bit(s) above the magnitude
    // width are 0 (an unsigned product is non-negative; a signed product has
    // out_w == bits_of so there are no spare bits to fill).
    for (int b = 0; b < out_bits; ++b) {
      slots[b] = (b < out_w && b < static_cast<int>(acc.size())) ? acc[b] : abc_const_bit(false);
    }
  } else {
    refuse(n, "unsupported-cell", "unsupported", std::format("cell '{}' has no combinational bit-blast yet", Ntype::get_name(op)),
           "supported: and/or/xor/ror/not/mux/hotmux/sum/mult/div/rem/lt/gt/eq/get_mask/set_mask/sext/shl/sra/const; concat is pure "
           "wiring, resolved per demanded bit");
  }
}
}  // namespace livehd::synth
