// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "unknown_choice.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/node_hash_map.h"
#include "aegraph.hpp"
#include "attr_carry.hpp"
#include "blast.hpp"
#include "lnet_ops.hpp"
#include "node_util.hpp"
#include "region_blast.hpp"

namespace livehd::synth {
namespace gu = livehd::graph_util;

namespace {

using Node = hhds::Node_class;
using Pin = hhds::Pin_class;

constexpr size_t kMaxInputs = 16;  // of one bit in a proof
constexpr size_t kMaxWriters = 4;  // of a priority mux
constexpr int kPricedBits = 64;
constexpr size_t kMaxTerms = 8;                    // of an Xor that reads a net, for a search of the value among them
constexpr uint64_t kMaxNodes = uint64_t{1} << 18;  // of one network

// Holds where bit 0 of `whole` is `value`, for all bits of the net at once, or bit by bit in the mask `each`.
struct Enable {
  Pin each, whole;
  bool value = true;
};

// Drives `data` where every enable holds. Without a pin the data is all ones.
struct Writer {
  std::vector<Enable> enables;
  Pin data;
  bool complement = false;
};

// The complement of `inverse`, else a priority mux of `order`, whose last writer needs no enable, else the value alone.
struct Choice {
  std::vector<Writer> order;
  Pin inverse;
};

struct Net {
  Node unknown;               // u & ?
  std::vector<Node> readers;  // the Xor cells that add it to the value
  std::vector<Pin> values;    // what all of them read besides it: the value is one of these. Empty in a wide Xor.
};

bool is_op(const Pin& pin, Ntype_op op) {
  return !pin.is_invalid() && !pin.is_const() && !gu::is_graph_input_pin(pin) && gu::type_op_of(pin.get_master_node()) == op;
}

std::vector<Pin> operands(const Node& node) {
  std::vector<Pin> pins;
  for (const auto& sink : node.inp_sorted_pins()) {
    pins.push_back(sink.get_driver_pin());
  }
  return pins;
}

Pin operand(const Pin& pin, std::string_view name) { return gu::get_driver_of_sink_name(pin.get_master_node(), name); }

// The operand of a slice that starts at bit 0 and holds at least `bits` bits.
Pin low_slice(const Pin& pin, int bits) {
  if (!is_op(pin, Ntype_op::Get_mask)) {
    return {};
  }
  const auto range = gu::bit_range(pin.get_master_node());
  return range && range->first == 0 && range->second >= bits ? operand(pin, "a") : Pin{};
}

// The pin whose bit 0 all of the low `bits` bits of `pin` repeat.
Pin repeated_bit(Pin pin, int bits) {
  if (const auto slice = low_slice(pin, bits); !slice.is_invalid()) {
    pin = slice;
  }
  if (is_op(pin, Ntype_op::Sext)) {
    const auto keep = operand(pin, "b");
    if (keep.is_const() && gu::const_of(keep).is_just_i64() && gu::const_of(keep).to_just_i64() == 1) {
      return operand(pin, "a");
    }
  }
  return !pin.is_const() && gu::bits_of(pin) == 1 && (bits == 1 || !gu::is_unsign(pin)) ? pin : Pin{};
}

// The pin behind inverters and extensions, where a value and its complement meet.
Pin base_of(Pin pin) {
  while (!pin.is_invalid() && !pin.is_const() && !gu::is_graph_input_pin(pin)) {
    auto next = low_slice(pin, 1);
    if (is_op(pin, Ntype_op::Not) || is_op(pin, Ntype_op::Sext)) {
      next = operand(pin, "a");
    } else if (next.is_invalid()) {
      next = inverted_bit_operand(pin.get_master_node());
    }
    if (next.is_invalid()) {
      break;
    }
    pin = next;
  }
  return pin;
}

// What `node` contributes to the bits of its output when it is `x & ?`: a free bit where its constants allow a one.
// Empty when a bit of it is `x` alone, or when it has no unknown constant.
std::vector<bool> free_bits(const Node& node) {
  std::vector<const Dlop*> constants;
  bool unknown = false;
  for (const auto& pin : operands(node)) {
    if (pin.is_const()) {
      constants.push_back(&gu::const_of(pin));
      if (!constants.back()->is_integer()) {
        return {};
      }
      unknown |= constants.back()->has_unknowns();
    }
  }
  const int bits = gu::bits_of(node.get_driver_pin(0));
  if (!unknown || bits <= 0) {
    return {};
  }
  std::vector<bool> free(static_cast<size_t>(bits));
  for (int b = 0; b < bits; ++b) {
    const auto open = [&](const Dlop* c) { return c->unknown_bit_test(b); };
    if (std::ranges::any_of(constants, [&](const Dlop* c) { return !open(c) && !c->bit_test(b); })) {
      continue;
    }
    if (std::ranges::none_of(constants, open)) {
      return {};
    }
    free[static_cast<size_t>(b)] = true;
  }
  return free;
}

// The net that `unknown` (`u & ?`) belongs to, when nothing but an Xor with one common value reads it.
std::optional<Net> shared_net(const Node& unknown) {
  Net net{.unknown = unknown, .readers = {}, .values = {}};
  const auto pin = unknown.get_driver_pin(0);
  for (const auto& edge : pin.out_edges()) {
    const auto reader = edge.sink.get_master_node();
    if (gu::is_graph_output_pin(edge.sink) || gu::type_op_of(reader) != Ntype_op::Xor || std::ranges::contains(net.readers, reader)) {
      return std::nullopt;
    }
    net.readers.push_back(reader);
  }
  if (net.readers.empty()) {
    return std::nullopt;
  }
  if (std::ranges::any_of(net.readers, [](const Node& reader) { return operands(reader).size() > kMaxTerms; })) {
    return net;
  }
  for (const auto& value : operands(net.readers.front())) {
    if (value != pin && !value.is_const() && gu::bits_of(value) > 0 && !std::ranges::contains(net.values, value)
        && std::ranges::all_of(net.readers, [&](const Node& reader) { return std::ranges::contains(operands(reader), value); })) {
      net.values.push_back(value);
    }
  }
  return net.values.empty() ? std::nullopt : std::optional(std::move(net));
}

// Every reading of a term of `value`, an Or of `enable & data`, as a writer. Which operand of an And is the data shows
// only in the proof.
void add_writers(const Pin& value, int bits, bool complement, std::vector<Writer>& writers) {
  const auto enable = [&](const Pin& pin) { return Enable{.each = pin, .whole = repeated_bit(pin, bits)}; };
  if (is_op(value, Ntype_op::Or)) {
    for (const auto& pin : operands(value.get_master_node())) {
      add_writers(pin, bits, complement, writers);
    }
  } else if (is_op(value, Ntype_op::And)) {
    const auto pins = operands(value.get_master_node());
    for (size_t data = 0; data < pins.size(); ++data) {
      if (bits > 1 && !repeated_bit(pins[data], bits).is_invalid()) {
        continue;
      }
      Writer writer{.enables = {}, .data = pins[data], .complement = complement};
      for (size_t i = 0; i < pins.size(); ++i) {
        if (i != data) {
          writer.enables.push_back(enable(pins[i]));
        }
      }
      writers.push_back(std::move(writer));
    }
  } else {
    if (is_op(value, Ntype_op::Mux)) {
      const auto pins = operands(value.get_master_node());
      if (pins.size() == 3 && gu::bits_of(pins[0]) == 1) {
        for (const bool arm : {false, true}) {
          const auto other = pins[arm ? 1 : 2];
          if (other.is_const() && gu::const_of(other).is_known_zero()) {
            writers.push_back({.enables = {{.each = {}, .whole = pins[0], .value = arm}}, .data = pins[arm ? 2 : 1], .complement = complement});
          }
        }
      }
    }
    writers.push_back({.enables = {enable(value)}, .data = {}, .complement = complement});
    writers.push_back({.enables = {}, .data = value, .complement = complement});
  }
}

// Whether a cell without arithmetic drives `pin`.
bool is_bitwise(const Pin& pin) {
  if (pin.is_const() || gu::is_graph_input_pin(pin)) {
    return false;
  }
  const auto node = pin.get_master_node();
  switch (gu::type_op_of(node)) {
    case Ntype_op::And     :
    case Ntype_op::Or      :
    case Ntype_op::Xor     :
    case Ntype_op::Not     :
    case Ntype_op::Mux     :
    case Ntype_op::Concat  : return true;
    case Ntype_op::Sext    : return operand(pin, "b").is_const();
    case Ntype_op::Get_mask:
    case Ntype_op::Set_mask: return gu::bit_range(node).has_value();
    default                : return !inverted_bit_operand(node).is_invalid();
  }
}

// Whether bitwise logic of a few cells derives `pin` from one of `cuts`, as the idle term of a pulled net does from its
// enables.
bool derives_from(const Pin& pin, const absl::flat_hash_set<Pin>& cuts) {
  constexpr size_t kMaxCells = 64;
  absl::flat_hash_set<Pin> seen{pin};
  std::vector<Pin> cone{pin};
  for (size_t i = 0; i < cone.size() && i < kMaxCells; ++i) {
    if (cuts.contains(cone[i])) {
      return true;
    }
    if (is_bitwise(cone[i])) {
      for (const auto& in : operands(cone[i].get_master_node())) {
        if (seen.insert(in).second) {
          cone.push_back(in);
        }
      }
    }
  }
  return false;
}

// The bits of a net in one network. Its inputs are the bits of `cuts` and of every cell that is no bitwise logic.
class Net_bits {
  const absl::flat_hash_set<Pin>& cuts_;
  Lnet_ops ops_;
  Wiring_blaster<Lid> wiring_;
  absl::node_hash_map<Pin, absl::btree_map<int, Lid>> bits_;
  absl::flat_hash_set<Pin> open_;
  const partition::Region_body region_{};
  const absl::flat_hash_set<Node> nodes_{};

  [[nodiscard]] bool opaque(const Pin& pin) const { return cuts_.contains(pin) || open_.contains(pin) || !is_bitwise(pin); }

public:
  Net_bits(Lnet& net, const absl::flat_hash_set<Pin>& cuts) : cuts_(cuts), ops_(net, Lnet_ops::Constants::lazy, kMaxNodes) {}

  Lnet_ops& ops() { return ops_; }

  Lid bit(const Pin& pin, int b) {
    if (!pin.is_const()) {
      const int bits = std::max(1, gu::bits_of(pin));
      if (b >= bits) {
        return gu::is_unsign(pin) ? ops_.zero() : bit(pin, bits - 1);
      }
    }
    auto& slots = bits_[pin];
    if (const auto it = slots.find(b); it != slots.end()) {
      return it->second;
    }
    if (pin.is_const()) {
      const auto& value = gu::const_of(pin);
      return slots[b] = value.unknown_bit_test(b) ? ops_.input({}) : ops_.konst(value.bit_test(b));
    }
    if (opaque(pin)) {
      return slots[b] = ops_.input({});
    }
    const auto node = pin.get_master_node();
    const auto read = [&](const Pin& p, int i) { return bit(p, i); };
    open_.insert(pin);
    if (const auto op = gu::type_op_of(node); op == Ntype_op::Concat || op == Ntype_op::Set_mask) {
      slots[b] = wiring_.bit(pin, b, read, [&] { return ops_.zero(); }, [](std::string_view) { throw Lnet_ops::Too_large{}; });
    } else {
      const auto refuse = [](const Node&, std::string_view, std::string_view, std::string_view, std::string_view = {}, const Pin& = Pin{},
                             std::string_view = {}) { throw Lnet_ops::Too_large{}; };
      const auto refuse_shift = [](const Node&, std::string_view, const Dlop&, const Pin&) { throw Lnet_ops::Too_large{}; };
      blast_comb(node, std::max(1, gu::bits_of(pin)), slots, ops_, read, {}, region_, nodes_, refuse, refuse_shift);
    }
    open_.erase(pin);
    return slots.at(b);
  }

  Lid enabled(const Writer& writer, int b) {
    auto all = ops_.one();
    for (const auto& enable : writer.enables) {
      const auto on = enable.whole.is_invalid() ? bit(enable.each, b) : bit(enable.whole, 0);
      all = ops_.and_(all, enable.value ? on : ops_.inv(on));
    }
    return all;
  }

  Lid data(const Writer& writer, int b) {
    const auto on = writer.data.is_invalid() ? ops_.one() : bit(writer.data, b);
    return writer.complement ? ops_.inv(on) : on;
  }

  Lid chosen(const Choice& choice, const Pin& value, int b) {
    if (!choice.inverse.is_invalid()) {
      return ops_.inv(bit(choice.inverse, b));
    }
    if (choice.order.empty()) {
      return bit(value, b);
    }
    auto net = data(choice.order.back(), b);
    for (size_t i = choice.order.size() - 1; i-- > 0;) {
      net = ops_.mux(enabled(choice.order[i], b), data(choice.order[i], b), net);
    }
    return net;
  }
};

// Whether `bit` is 0 for all values of its inputs. False when it reads more than kMaxInputs.
bool always_zero(const Lnet& net, Lid bit) {
  constexpr std::array<uint64_t, 6> kPattern{0xAAAAAAAAAAAAAAAAULL, 0xCCCCCCCCCCCCCCCCULL, 0xF0F0F0F0F0F0F0F0ULL,
                                             0xFF00FF00FF00FF00ULL, 0xFFFF0000FFFF0000ULL, 0xFFFFFFFF00000000ULL};
  absl::flat_hash_set<Lid> seen{bit};
  std::vector<Lid> cone{bit};
  for (size_t i = 0; i < cone.size(); ++i) {
    for (const auto in : net.fanins(cone[i])) {
      if (seen.insert(in).second) {
        cone.push_back(in);
      }
    }
  }
  std::ranges::sort(cone);  // fanins come first
  const auto total = static_cast<size_t>(std::ranges::count_if(cone, [&](Lid id) { return net.kind(id) == Lnet::Kind::source; }));
  if (total > kMaxInputs) {
    return false;
  }
  const size_t words = total > kPattern.size() ? size_t{1} << (total - kPattern.size()) : 1;
  absl::flat_hash_map<Lid, std::vector<uint64_t>> tables;
  size_t inputs = 0;
  for (const auto id : cone) {
    std::vector<uint64_t> table(words);
    if (net.kind(id) == Lnet::Kind::source) {
      for (size_t w = 0; w < words; ++w) {
        table[w] = inputs < kPattern.size() ? kPattern[inputs] : (w >> (inputs - kPattern.size()) & 1U) != 0 ? ~uint64_t{0} : 0;
      }
      ++inputs;
    } else if (net.kind(id) == Lnet::Kind::constant) {
      table.assign(words, net.fn(id));
    } else {
      const auto in = net.fanins(id);
      const auto &a = tables.at(in.front()), &b = tables.at(in.back());
      for (size_t w = 0; w < words; ++w) {
        table[w] = in.size() == 1 ? ~a[w] : net.fn(id) == Lnet::kAnd2 ? a[w] & b[w] : net.fn(id) == Lnet::kOr2 ? a[w] | b[w] : a[w] ^ b[w];
      }
    }
    tables.emplace(id, std::move(table));
  }
  return std::ranges::all_of(tables.at(bit), [](uint64_t word) { return word == 0; });
}

class Chooser {
  hhds::Graph& graph_;
  const Unknown_pricer& price_;
  std::vector<Node> dead_;

  struct Shape {
    Pin value;
    int bits = 0;
    bool is_signed = false;
  };

  struct Priced {
    Choice choice;
    double price = 0;
    size_t inputs = 0;

    [[nodiscard]] bool beats(const Priced& other) const {
      constexpr double kSame = 1e-9;
      return std::abs(price - other.price) > kSame * other.price ? price < other.price : inputs < other.inputs;
    }
  };

  // The bits both operands of the Xor need, and whether they extend by sign.
  static Shape shape_of(const Pin& value, const Pin& unknown) {
    const bool is_signed = !gu::is_unsign(value) || !gu::is_unsign(unknown);
    const auto need = [&](const Pin& pin) { return gu::bits_of(pin) + (is_signed && gu::is_unsign(pin) ? 1 : 0); };
    return {.value = value, .bits = std::max(need(value), need(unknown)), .is_signed = is_signed};
  }

  Priced priced(const Shape& net, Choice choice, const absl::flat_hash_set<Pin>& cuts) const {
    Lnet logic;
    Net_bits bits(logic, cuts);
    for (int b = 0; b < std::min(net.bits, kPricedBits); ++b) {
      logic.add_output(bits.chosen(choice, net.value, b), {});
    }
    const auto inputs = std::ranges::count_if(logic.inputs(), [&](const Lnet::Input& input) { return logic.fanout_count(input.node) > 0; });
    return {.choice = std::move(choice), .price = price_(logic), .inputs = static_cast<size_t>(inputs)};
  }

  // Whether `value` equals the value of the net on every bit where u is 0 and `when` holds.
  static bool proven(const Net& net, const Shape& shape, const absl::flat_hash_set<Pin>& cuts, const auto& value, const auto& when) {
    Lnet logic;
    Net_bits bits(logic, cuts);
    auto& ops = bits.ops();
    const auto free = free_bits(net.unknown);
    for (int b = 0; b < shape.bits; ++b) {
      auto on = ops.konst(static_cast<size_t>(b) < free.size() && free[static_cast<size_t>(b)]);  // u
      for (const auto& pin : operands(net.unknown)) {
        if (!pin.is_const()) {
          on = ops.and_(on, bits.bit(pin, b));
        }
      }
      const auto differs = ops.xor_(value(bits, b), bits.bit(shape.value, b));
      if (!always_zero(logic, ops.and_(ops.and_(ops.inv(on), when(bits, b)), differs))) {
        return false;
      }
    }
    return true;
  }

  static bool legal(const Net& net, const Shape& shape, const absl::flat_hash_set<Pin>& cuts, const Choice& choice) {
    return proven(
        net, shape, cuts, [&](Net_bits& bits, int b) { return bits.chosen(choice, shape.value, b); }, [](Net_bits& bits, int) { return bits.ops().one(); });
  }

  // The cheapest proven choice for the net when `net.value` is its value. Empty: the value alone.
  Choice choose(const Net& net, const Shape& shape) const {
    std::vector<Writer> writers;
    const auto slice = low_slice(shape.value, shape.bits);
    const auto& inside = slice.is_invalid() ? shape.value : slice;
    const bool complement = is_op(inside, Ntype_op::Not);
    add_writers(complement ? operand(inside, "a") : shape.value, shape.bits, complement, writers);

    absl::flat_hash_set<Pin> cuts, bare;
    const auto cut = [&](const Pin& pin, absl::flat_hash_set<Pin>& where) {
      if (const auto base = base_of(pin); !base.is_invalid() && !base.is_const() && base != shape.value) {
        where.insert(base);
      }
    };
    for (const auto& writer : writers) {
      auto& where = writer.enables.empty() || writer.data.is_invalid() ? bare : cuts;
      cut(writer.data, where);
      for (const auto& enable : writer.enables) {
        cut(enable.whole.is_invalid() ? enable.each : enable.whole, where);
      }
    }
    std::vector<Pin> apart;
    std::ranges::copy_if(bare, std::back_inserter(apart), [&](const Pin& pin) { return !derives_from(pin, cuts); });
    cuts.insert(apart.begin(), apart.end());

    if (writers.size() > kMaxInputs) {
      writers.clear();  // no proof covers them
    }
    std::erase_if(writers, [&](const Writer& writer) {
      return !proven(
          net, shape, cuts, [&](Net_bits& bits, int b) { return bits.data(writer, b); }, [&](Net_bits& bits, int b) { return bits.enabled(writer, b); });
    });
    std::vector<Choice> choices;
    for (const auto& writer : writers) {
      choices.push_back({.order = {writer}, .inverse = {}});
    }
    if (writers.size() > 1 && writers.size() <= kMaxWriters) {
      for (size_t last = writers.size(); last-- > 0;) {
        Choice choice;
        for (size_t i = 0; i < writers.size(); ++i) {
          if (i != last) {
            choice.order.push_back(writers[i]);
          }
        }
        choice.order.push_back(writers[last]);
        choices.push_back(std::move(choice));
      }
    }
    // u compares both sides of the net, or is the conflict of a pulled one.
    for (const auto& pin : operands(net.unknown)) {
      if (pin.is_const()) {
        continue;
      }
      choices.push_back({.order = {}, .inverse = pin});
      if (const auto base = base_of(pin); is_op(base, Ntype_op::Xor)) {
        for (const auto& side : operands(base.get_master_node())) {
          if (!side.is_const()) {
            choices.push_back({.order = {}, .inverse = side});
          }
        }
      }
    }

    std::optional<Priced> best;
    for (auto& choice : choices) {
      // When u is `~(value ^ inverse)`, both can be any function.
      if (!legal(net, shape, cuts, choice) && (choice.inverse.is_invalid() || !legal(net, shape, {shape.value, choice.inverse}, choice))) {
        continue;
      }
      if (!best) {
        best = priced(shape, {}, cuts);
      }
      if (auto candidate = priced(shape, std::move(choice), cuts); candidate.beats(*best)) {
        best = std::move(candidate);
      }
    }
    return best ? std::move(best->choice) : Choice{};
  }

  // ---- the chosen logic ----

  Pin cell(Ntype_op op, std::initializer_list<Pin> inputs, int bits, const Node& source) {
    const auto node = gu::create_typed_node(graph_, op, bits);
    for (hhds::Port_id port = 0; const auto& pin : inputs) {
      pin.connect_sink(gu::setup_sink_pid(node, op == Ntype_op::Mux ? port++ : 0));
    }
    gu::carry_srcid(source, node);
    return node.get_driver_pin(0);
  }

  Pin low_bits(const Pin& pin, int bits, const Node& source) {
    const auto node = gu::create_get_mask(graph_, pin, 0, bits);
    gu::carry_srcid(source, node);
    const auto out = node.create_driver_pin(0);
    gu::set_ubits(out, bits);
    return out;
  }

  // The low `bits` bits of `pin`, unsigned.
  Pin fit(const Pin& pin, int bits, const Node& source) {
    const bool fits = pin.is_const() ? !gu::const_of(pin).is_negative() && gu::intrinsic_const_width(gu::const_of(pin)) <= static_cast<uint32_t>(bits)
                                     : gu::is_unsign(pin) && gu::bits_of(pin) <= bits;
    return fits ? pin : low_bits(pin, bits, source);
  }

  Pin inverted(const Pin& pin, int bits, const Node& source) {
    const auto out = cell(Ntype_op::Not, {fit(pin, bits, source)}, bits + 1, source);
    gu::set_sign(out);
    return low_bits(out, bits, source);
  }

  Pin all_of(const std::vector<Pin>& pins, int bits, const Node& source) {
    auto out = pins.front();
    for (size_t i = 1; i < pins.size(); ++i) {
      out = cell(Ntype_op::And, {out, pins[i]}, bits, source);
    }
    return out;
  }

  Pin data(const Writer& writer, int bits, const Node& source) {
    const auto pin = writer.data.is_invalid() ? gu::create_const(graph_, gu::mask_window_const(0, bits)) : fit(writer.data, bits, source);
    return writer.complement ? inverted(pin, bits, source) : pin;
  }

  Pin build(const Choice& choice, const Shape& net, const Node& source) {
    const auto out = choice.inverse.is_invalid() ? mux(choice, net.bits, source) : inverted(choice.inverse, net.bits, source);
    if (!net.is_signed) {
      return out;
    }
    const auto node = gu::create_typed_node(graph_, Ntype_op::Sext);
    gu::setup_sink_by_name(node, "a").connect_driver(out);
    gu::setup_sink_by_name(node, "b").connect_driver(gu::create_const(graph_, *Dlop::create_integer(net.bits)));
    gu::carry_srcid(source, node);
    const auto extended = node.create_driver_pin(0);
    gu::set_sbits(extended, net.bits);
    return extended;
  }

  Pin mux(const Choice& choice, int bits, const Node& source) {
    auto out = data(choice.order.back(), bits, source);
    for (size_t i = choice.order.size() - 1; i-- > 0;) {
      const auto& writer = choice.order[i];
      auto on = data(writer, bits, source);
      std::vector<Pin> select;
      if (std::ranges::none_of(writer.enables, [](const Enable& enable) { return enable.whole.is_invalid(); })) {
        for (const auto& enable : writer.enables) {
          select.push_back(fit(enable.whole, 1, source));
        }
        if (!writer.enables.front().value) {  // the only enable of its writer
          std::swap(on, out);
        }
        out = cell(Ntype_op::Mux, {all_of(select, 1, source), out, on}, bits, source);
      } else {
        for (const auto& enable : writer.enables) {
          select.push_back(fit(enable.each, bits, source));
        }
        const auto mask = all_of(select, bits, source);
        out = cell(Ntype_op::Or, {cell(Ntype_op::And, {mask, on}, bits, source), cell(Ntype_op::And, {inverted(mask, bits, source), out}, bits, source)}, bits,
                   source);
      }
    }
    return out;
  }

  // Reads the net from `chosen` instead of `value ^ unknown`. Without them the ? is 0.
  void replace(const Net& net, const Pin& value, const Pin& chosen) {
    const auto unknown = net.unknown.get_driver_pin(0);
    for (const auto& reader : net.readers) {
      const auto pins = operands(reader);
      if (pins.size() > 2) {
        for (const auto& sink : reader.inp_pins_snapshot()) {
          if (const auto driver = sink.get_driver_pin(); driver == unknown || (driver == value && !chosen.is_invalid())) {
            sink.del_sink(driver);
            if (driver != unknown) {
              chosen.connect_sink(sink);
            }
          }
        }
        continue;
      }
      auto out = !chosen.is_invalid() ? chosen : pins.front() == unknown ? pins.back() : pins.front();
      const auto sinks = gu::consumer_sinks(reader);
      if (gu::closes_loop_self_edge(out, sinks)) {
        out = low_bits(out, gu::bits_of(out), reader);
      }
      for (const auto& sink : sinks) {
        gu::drop_drivers(sink);
        out.connect_sink(sink);
      }
      gu::drop_drivers(reader);
      dead_.push_back(reader);
    }
    dead_.push_back(net.unknown);
    if (!chosen.is_invalid()) {
      dead_.push_back(value.get_master_node());
    }
  }

public:
  Chooser(hhds::Graph& graph, const Unknown_pricer& price) : graph_(graph), price_(price) {}

  Unknown_choice_stats run() {
    std::vector<Node> unknowns;
    for (const auto& node : graph_.body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::And && std::ranges::contains(free_bits(node), true)) {
        unknowns.push_back(node);
      }
    }
    Unknown_choice_stats stats;
    for (const auto& node : unknowns) {
      const auto net = shared_net(node);
      if (!net) {
        continue;
      }
      Pin value, chosen;
      Choice choice;
      for (const auto& candidate : net->values) {
        const auto shape = shape_of(candidate, node.get_driver_pin(0));
        try {
          choice = choose(*net, shape);
        } catch (const Lnet_ops::Too_large&) {
          choice = {};
        }
        if (!choice.order.empty() || !choice.inverse.is_invalid()) {
          value = candidate;
          chosen = build(choice, shape, net->readers.front());
          break;
        }
      }
      ++stats.nets;
      ++(!choice.inverse.is_invalid() ? stats.inverse : choice.order.empty() ? stats.zero : choice.order.size() == 1 ? stats.data : stats.mux);
      replace(*net, value, chosen);
    }
    for (const auto& node : dead_) {
      (void)aegraph::remove_dead_chain(node);
    }
    return stats;
  }
};

}  // namespace

double gate_price(const Lnet& net) {
  const auto gates = strash(net, {.xor_nodes = false, .admit = {}});
  if (!gates) {
    return 0;
  }
  double area = 0;
  std::vector<int> depth(gates->size());
  for (Lid id = 0; id < gates->size(); ++id) {
    const int gate = gates->fanin_count(id) == 2 ? 1 : 0;
    for (const auto in : gates->fanins(id)) {
      depth[id] = std::max(depth[id], depth[in] + gate);
    }
    area += gate;
  }
  return area * *std::ranges::max_element(depth);
}

Unknown_choice_stats choose_unknown_nets(hhds::Graph& graph, const Unknown_pricer& price) { return Chooser(graph, price).run(); }

}  // namespace livehd::synth
