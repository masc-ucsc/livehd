// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "bit_facts.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "affine_amount.hpp"
#include "node_util.hpp"

namespace livehd::synth::bit_facts {
namespace gu = livehd::graph_util;

namespace {
void shape(const hhds::Pin_class& from, const hhds::Pin_class& to) {
  gu::set_bits(to, std::max(gu::bits_of(from), 1));
  gu::is_unsign(from) ? gu::set_unsign(to) : gu::set_sign(to);
}

// Every value a shift amount can take, when they are few: a constant, the `index*scale + bias` of a word select over a
// narrow index (affine_amount.hpp), or any value of a narrow unsigned amount. A bit of `a >> amount` is known when the
// bit it would read is known the same for every one of them: every lane of a packed vector carries 0 there.
constexpr int kAmountIndexBits = 10;
constexpr int kMaxAmount = 1 << 24;
std::optional<std::vector<int>> amounts_of(const hhds::Pin_class& b, int depth = 0) {
  if (b.is_invalid() || depth > 4) {
    return std::nullopt;
  }
  if (b.is_const()) {
    const auto& c = gu::const_of(b);
    if (c.has_unknowns() || !c.is_just_i64() || c.to_just_i64() < 0 || c.to_just_i64() > kMaxAmount) {
      return std::nullopt;
    }
    return std::vector<int>{static_cast<int>(c.to_just_i64())};
  }
  std::vector<int> out;
  if (const auto chain = affine_chain(b)) {
    const int wi = gu::bits_of(chain->index);
    if (wi <= 0 || wi > kAmountIndexBits || !gu::is_unsign(chain->index)) {
      return std::nullopt;
    }
    for (uint64_t v = 0; v < (uint64_t{1} << wi); ++v) {
      const auto amount = chain->eval(v);
      if (!amount || *amount > static_cast<uint64_t>(kMaxAmount)) {
        return std::nullopt;
      }
      out.push_back(static_cast<int>(*amount));
    }
    return out;
  }
  if (gu::type_op_of(b.get_master_node()) == Ntype_op::Mux && !gu::is_graph_input_pin(b)) {
    for (const auto& sink : b.get_master_node().inp_sorted_pins()) {
      if (sink.get_port_id() == 0) {
        continue;
      }
      const auto arm = amounts_of(sink.get_driver_pin(), depth + 1);
      if (!arm) {
        return std::nullopt;
      }
      out.insert(out.end(), arm->begin(), arm->end());
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out.size() > 4096 ? std::nullopt : std::optional{out};
  }
  const int wb = gu::bits_of(b);
  if (wb <= 0 || wb > kAmountIndexBits || !gu::is_unsign(b)) {
    return std::nullopt;
  }
  for (int v = 0; v < (1 << wb); ++v) {
    out.push_back(v);
  }
  return out;
}
}  // namespace

namespace {
using Bits = std::vector<bool>;

Known nothing(int width) {
  const auto n = static_cast<size_t>(std::max(width, 0));
  return {.zero = Bits(n, false), .one = Bits(n, false)};
}

Known all_zero(int width) {
  auto k = nothing(width);
  k.zero.flip();
  return k;
}

// The bits [0, width) of a constant: a negative one has ones above its sign bit. A `?` is known to be nothing.
Known constant_bits(const Dlop& c, int width) {
  auto k = nothing(width);
  if (c.is_numeric()) {
    for (int i = 0; i < width; ++i) {
      if (!c.unknown_bit_test(i)) {
        (c.bit_test(i) ? k.one : k.zero)[static_cast<size_t>(i)] = true;
      }
    }
  }
  return k;
}

// Only the bits [0, width).
void resize(Known& k, int width) {
  k.zero.resize(static_cast<size_t>(width), false);
  k.one.resize(static_cast<size_t>(width), false);
}

// Up to `width` bits: above its own a value has zeros, or copies of its sign.
void extend(Known& k, int width, bool unsign) {
  const auto n = k.zero.size();
  const bool zero = n > 0 && (unsign || k.zero[n - 1]), one = n > 0 && !unsign && k.one[n - 1];
  k.zero.resize(std::max(n, static_cast<size_t>(width)), zero);
  k.one.resize(k.zero.size(), one);
}

// A value that is one of two others: known where both are, and alike.
void join(Known& a, const Known& b) {
  for (size_t i = 0; i < a.zero.size(); ++i) {
    a.zero[i] = a.zero[i] && b.zero[i];
    a.one[i] = a.one[i] && b.one[i];
  }
}

int low_zeros(const Known& k) { return static_cast<int>(std::ranges::find(k.zero, false) - k.zero.begin()); }

// sum += term, or sum -= term, which is sum + ~term + 1. Bit by bit: the carry into a bit is known when two of the three bits
// below it are, and alike.
void accumulate(Known& sum, const Known& term, bool subtract) {
  bool carry_zero = !subtract, carry_one = subtract;
  const auto &zero = subtract ? term.one : term.zero, &one = subtract ? term.zero : term.one;
  for (size_t i = 0; i < sum.zero.size(); ++i) {
    const bool az = sum.zero[i], ao = sum.one[i], bz = zero[i], bo = one[i];
    const bool known = (az || ao) && (bz || bo) && (carry_zero || carry_one);
    const bool odd = (ao != bo) != carry_one;
    sum.zero[i] = known && !odd;
    sum.one[i] = known && odd;
    const int zeros = az + bz + carry_zero, ones = ao + bo + carry_one;
    carry_zero = zeros >= 2;
    carry_one = ones >= 2;
  }
}

std::vector<hhds::Pin_class> operands(const hhds::Node_class& node) {
  std::vector<hhds::Pin_class> in;
  for (const auto& sink : node.inp_sorted_pins()) {
    for (const auto& d : sink.get_driver_pins()) {
      in.push_back(d);
    }
  }
  return in;
}

// How many bits hold the whole value: what is above them repeats the sign, or is 0. 0: nobody said.
int whole_width(const hhds::Pin_class& pin) {
  if (pin.is_const()) {
    return gu::const_of(pin).is_numeric() ? std::max(gu::const_of(pin).get_signed_bits(), 1) : 0;
  }
  return std::max(gu::bits_of(pin), 0);
}

// A condition: 0 or 1.
bool one_bit(const hhds::Pin_class& pin) {
  if (pin.is_const()) {
    const auto& c = gu::const_of(pin);
    return c.is_numeric() && !c.has_unknowns() && c.is_just_i64() && (c.to_just_i64() == 0 || c.to_just_i64() == 1);
  }
  return gu::bits_of(pin) == 1 && gu::is_unsign(pin);
}
}  // namespace

// Pins one question may look into. What it finds out is kept, so only what it was cut short in costs again.
constexpr int kVisitBudget = 4096;
constexpr int kMaxDepth = 128;
constexpr size_t kMaxInstances = 8;  // one inside the other
constexpr int kMaxWidth = 1 << 24;
constexpr int64_t kMaxProduct = int64_t{1} << 18;  // bits added up for one product

Facts::Facts(const hhds::Node_class& instance) { path_.push_back({instance, ++paths_}); }

Known Facts::known(const hhds::Pin_class& pin, int width) {
  budget_ = kVisitBudget;
  return value(pin, width);
}

// What the readers of `pin` see: its declared width cuts what the cell computes.
Known Facts::value(const hhds::Pin_class& pin, int width) {
  if (pin.is_invalid() || width <= 0) {
    return nothing(width);
  }
  if (pin.is_const()) {
    return constant_bits(gu::const_of(pin), width);
  }
  const int declared = gu::bits_of(pin);
  if (declared <= 0) {
    auto k = remembered(pin, width);
    k.one.assign(k.one.size(), false);  // nobody said how far this value goes, and what is above it may read as 0
    return k;
  }
  auto k = remembered(pin, std::min(width, declared));
  extend(k, width, gu::is_unsign(pin));
  return k;
}

Known Facts::remembered(const hhds::Pin_class& pin, int width) {
  const auto key = key_of(pin);
  int all = width;
  if (const auto it = memo_.find(key); it != memo_.end()) {
    if (it->second.zero.size() >= static_cast<size_t>(width)) {
      auto k = it->second;
      resize(k, width);
      return k;
    }
    all = std::max(width, gu::bits_of(pin));  // the next window of a wide value: work out all of it, once
  }
  if (budget_ <= 0 || depth_ >= kMaxDepth || !active_.insert(key).second) {
    cut_ = true;
    return nothing(width);
  }
  --budget_;
  ++depth_;
  const bool cut = std::exchange(cut_, false);
  auto k = compute(pin, all);
  if (!cut_) {
    memo_[key] = k;
  }
  cut_ |= cut;
  --depth_;
  active_.erase(key);
  resize(k, width);
  return k;
}

// The bits [0, width) of what drives `pin`, before its declared width cuts them. LiveHD values are integers: an unsigned one has
// zeros above its width, and a negative one has ones.
Known Facts::compute(const hhds::Pin_class& pin, int width) {
  if (gu::is_graph_input_pin(pin)) {
    // Inside an instance: what that instance drives the port with, read in the parent.
    const auto sink = path_.empty() || gu::bits_of(pin) <= 0 ? hhds::Pin_class{} : path_.back().instance.get_sink_pin(pin.get_port_id());
    if (sink.is_invalid()) {
      return nothing(width);
    }
    const auto inside = path_.back();
    path_.pop_back();
    auto k = value(sink.get_driver_pin(), width);
    path_.push_back(inside);
    return k;
  }
  const auto node = pin.get_master_node();
  const auto op = gu::type_op_of(node);
  switch (op) {
    case Ntype_op::And:
    case Ntype_op::Or:
    case Ntype_op::Xor: return bitwise(op, operands(node), width);
    case Ntype_op::Not: {
      const auto in = operands(node);
      auto k = in.size() == 1 ? value(in.front(), width) : nothing(width);
      std::swap(k.zero, k.one);
      return k;
    }
    case Ntype_op::Sum: {
      auto sum = all_zero(width);
      for (const auto& sink : node.inp_sorted_pins()) {
        const bool subtract = Ntype::sink_bank(Ntype_op::Sum, sink.get_port_id()) != 0;
        for (const auto& d : sink.get_driver_pins()) {
          accumulate(sum, value(d, width), subtract);
        }
      }
      return sum;
    }
    case Ntype_op::Mult: return product(operands(node), width);
    case Ntype_op::EQ  : return equal(operands(node), width);
    case Ntype_op::Ror : {
      auto k = all_zero(width);
      k.zero[0] = true;
      for (const auto& d : operands(node)) {
        const auto v = value(d, whole_width(d));
        k.one[0] = k.one[0] || std::ranges::find(v.one, true) != v.one.end();
        k.zero[0] = k.zero[0] && !v.zero.empty() && std::ranges::find(v.zero, false) == v.zero.end();
      }
      return k;
    }
    case Ntype_op::Mux: {
      hhds::Pin_class select;
      std::vector<hhds::Pin_class> arms;
      for (const auto& sink : node.inp_sorted_pins()) {
        if (const auto pid = static_cast<size_t>(sink.get_port_id()); pid == 0) {
          select = sink.get_driver_pin();
        } else {
          arms.resize(std::max(arms.size(), pid));
          arms[pid - 1] = sink.get_driver_pin();
        }
      }
      return one_of(select, arms, width);
    }
    case Ntype_op::Hotmux: {
      const auto in = gu::hotmux_inputs(node);
      std::vector<hhds::Pin_class> read;
      bool none = true;  // no control needs to be active: then it reads the last value, or 0
      for (const auto& [control, arm] : in.arms) {
        const auto active = one_bit(control) ? value(control, 1) : nothing(1);
        if (!active.zero[0]) {
          read.push_back(arm);
        }
        none = none && !active.one[0];
      }
      if (none && !in.fallback.is_invalid()) {
        read.push_back(in.fallback);
      }
      auto k = none && in.fallback.is_invalid() ? all_zero(width) : value(read.back(), width);
      for (const auto& arm : read) {
        join(k, value(arm, width));
      }
      return k;
    }
    case Ntype_op::Concat: {
      auto k = all_zero(width);
      const auto lanes = gu::concat_lanes(node);
      for (const auto& lane : lanes) {
        const int n = std::min(lane.width, width - lane.offset);
        if (n > 0) {
          const auto v = value(lane.value, n);
          std::copy(v.zero.begin(), v.zero.end(), k.zero.begin() + lane.offset);
          std::copy(v.one.begin(), v.one.end(), k.one.begin() + lane.offset);
        }
      }
      return lanes.empty() ? nothing(width) : k;
    }
    case Ntype_op::SHL:
    case Ntype_op::SRA     : return shift(gu::get_driver_of_sink_name(node, "a"), gu::get_driver_of_sink_name(node, "b"), width, op == Ntype_op::SHL);
    case Ntype_op::Get_mask: {  // a window of a, as a non-negative value
      const auto range = gu::bit_range(node);
      if (!range || range->second > kMaxWidth) {
        return nothing(width);
      }
      const auto [lo, hi] = *range;
      const auto a = value(gu::get_driver_of_sink_name(node, "a"), hi);
      auto k = all_zero(width);
      std::copy_n(a.zero.begin() + lo, std::min(width, hi - lo), k.zero.begin());
      std::copy_n(a.one.begin() + lo, std::min(width, hi - lo), k.one.begin());
      return k;
    }
    case Ntype_op::Set_mask: {  // a, with a window replaced by the low bits of value
      const auto range = gu::bit_range(node);
      if (!range || range->second > kMaxWidth) {
        return nothing(width);
      }
      const auto [lo, hi] = *range;
      auto k = value(gu::get_driver_of_sink_name(node, "a"), width);
      if (const int n = std::min(width, hi) - lo; n > 0) {
        const auto v = value(gu::get_driver_of_sink_name(node, "value"), n);
        std::copy(v.zero.begin(), v.zero.end(), k.zero.begin() + lo);
        std::copy(v.one.begin(), v.one.end(), k.one.begin() + lo);
      }
      return k;
    }
    case Ntype_op::Sext: {  // the low b bits of a, and copies of the highest of them
      const auto b = gu::get_driver_of_sink_name(node, "b");
      if (!b.is_const() || !gu::const_of(b).is_just_i64() || gu::const_of(b).to_just_i64() < 1) {
        return nothing(width);
      }
      auto k = value(gu::get_driver_of_sink_name(node, "a"), static_cast<int>(std::min<int64_t>(width, gu::const_of(b).to_just_i64())));
      extend(k, width, false);
      return k;
    }
    case Ntype_op::Sub: return instance_output(pin, width);
    default           : return nothing(width);  // registers, memories: what they hold is not a matter of structure
  }
}

Known Facts::bitwise(Ntype_op op, const std::vector<hhds::Pin_class>& in, int width) {
  if (in.empty()) {
    return nothing(width);
  }
  auto k = value(in.front(), width);
  for (size_t n = 1; n < in.size(); ++n) {
    const auto v = value(in[n], width);
    for (size_t i = 0; i < k.zero.size(); ++i) {
      const bool az = k.zero[i], ao = k.one[i], bz = v.zero[i], bo = v.one[i];
      switch (op) {
        case Ntype_op::And:
          k.zero[i] = az || bz;
          k.one[i] = ao && bo;
          break;
        case Ntype_op::Or:
          k.zero[i] = az && bz;
          k.one[i] = ao || bo;
          break;
        default: k.zero[i] = (az && bz) || (ao && bo); k.one[i] = (az && bo) || (ao && bz);
      }
    }
  }
  return k;
}

// a * b is the sum of the multiples of a that the bits of b ask for. An unknown bit of b may ask or not: only the zeros of its
// multiple are sure. So the low zeros of the factors add up (a word select `idx * 32` has five), and `cond * K`, as cprop spells
// `cond ? K : 0`, is zero where K is.
Known Facts::product(const Pins& in, int width) {
  auto k = nothing(width);
  if (in.empty()) {
    return k;
  }
  k = value(in.front(), width);
  for (size_t n = 1; n < in.size(); ++n) {
    auto a = std::move(k), b = value(in[n], width);
    if (std::ranges::count(a.zero, false) < std::ranges::count(b.zero, false)) {
      std::swap(a, b);
    }
    const int low = std::min(width, low_zeros(a) + low_zeros(b));
    if (std::ranges::count(b.zero, false) * width > kMaxProduct) {
      k = nothing(width);
      std::fill_n(k.zero.begin(), low, true);
      continue;
    }
    k = all_zero(width);
    for (int at = 0; at < width; ++at) {
      const auto i = static_cast<size_t>(at);
      if (b.zero[i]) {
        continue;
      }
      auto multiple = all_zero(width);
      std::copy(a.zero.begin(), a.zero.end() - at, multiple.zero.begin() + at);
      if (b.one[i]) {
        std::copy(a.one.begin(), a.one.end() - at, multiple.one.begin() + at);
      }
      accumulate(k, multiple, false);
    }
  }
  return k;
}

// 1 when all operands are the same number.
Known Facts::equal(const std::vector<hhds::Pin_class>& in, int width) {
  auto k = all_zero(width);
  k.zero[0] = false;
  int whole = 1;
  for (const auto& d : in) {
    const int w = whole_width(d);
    if (w <= 0) {
      return k;
    }
    whole = std::max(whole, w + 1);  // the bit above shows the difference between 7 and -1
  }
  Bits zero(static_cast<size_t>(whole), false), one = zero;
  bool complete = !in.empty();
  for (const auto& d : in) {
    const auto v = value(d, whole);
    for (size_t i = 0; i < zero.size(); ++i) {
      zero[i] = zero[i] || v.zero[i];
      one[i] = one[i] || v.one[i];
      complete = complete && (v.zero[i] || v.one[i]);
      k.zero[0] = k.zero[0] || (zero[i] && one[i]);
    }
  }
  k.one[0] = complete && !k.zero[0];
  return k;
}

// The arm that `select` names, among those its known bits leave. A number past the last arm reads a `?`: what all arms agree on
// is one of its values.
Known Facts::one_of(const hhds::Pin_class& select, const std::vector<hhds::Pin_class>& arms, int width) {
  std::vector<bool> taken(arms.size(), true);
  if (const int bits = whole_width(select);
      bits > 0 && bits <= kAmountIndexBits && (select.is_const() ? !gu::const_of(select).is_negative() : gu::is_unsign(select))) {
    const auto s = value(select, bits);
    std::vector<bool> possible(arms.size(), false);
    bool outside = false;  // no arm has this number
    for (size_t v = 0; v < (size_t{1} << bits); ++v) {
      bool fits = true;
      for (int b = 0; b < bits && fits; ++b) {
        fits = !(((v >> b) & 1U) != 0 ? s.zero : s.one)[static_cast<size_t>(b)];
      }
      if (fits) {
        v < arms.size() ? possible[v] = true : outside = true;
      }
    }
    if (!outside) {
      taken = std::move(possible);
    }
  }
  std::optional<Known> k;
  for (size_t a = 0; a < arms.size(); ++a) {
    if (taken[a]) {
      auto v = value(arms[a], width);
      k ? join(*k, v) : void(k = std::move(v));
    }
  }
  return k ? *std::move(k) : nothing(width);
}

Known Facts::shift(const hhds::Pin_class& a, const hhds::Pin_class& b, int width, bool left) {
  auto k = nothing(width);
  if (a.is_invalid() || b.is_invalid()) {
    return k;
  }
  const auto amounts = amounts_of(b);
  if (!amounts || amounts->empty() || static_cast<int64_t>(amounts->size()) * width > (int64_t{1} << 22)) {
    // By any amount: what comes in at one end is 0, and a run of zeros there only grows.
    if (left) {
      std::fill_n(k.zero.begin(), low_zeros(value(a, width)), true);
    } else if (const int whole = whole_width(a); whole > 0) {
      const auto v = value(a, whole + 1);  // with a copy of the sign
      size_t top = v.zero.size();
      while (top > 0 && v.zero[top - 1]) {
        --top;
      }
      if (top < v.zero.size()) {
        std::fill(k.zero.begin() + std::min<int64_t>(static_cast<int64_t>(top), width), k.zero.end(), true);
      }
    }
    return k;
  }
  // By one of a few amounts: a bit is known when what it reads is, and alike, for each of them. A left shift reads zeros below
  // bit 0, a right shift reads what is above.
  const auto v = value(a, left ? width : width + *std::ranges::max_element(*amounts));
  for (int i = 0; i < width; ++i) {
    bool zero = true, one = true;
    for (const int by : *amounts) {
      const int from = left ? i - by : i + by;
      zero = zero && (from < 0 || v.zero[static_cast<size_t>(from)]);
      one = one && from >= 0 && v.one[static_cast<size_t>(from)];
    }
    k.zero[static_cast<size_t>(i)] = zero;
    k.one[static_cast<size_t>(i)] = one;
  }
  return k;
}

// An instance output is what its definition drives it with.
Known Facts::instance_output(const hhds::Pin_class& pin, int width) {
  const auto node = pin.get_master_node();
  const auto callee = node.is_loop_subnode() ? nullptr : node.get_subnode_graph();
  const auto io = node.get_subnode_io();
  if (!callee || !io) {
    return nothing(width);
  }
  for (const auto& decl : io->get_output_pin_decls()) {
    if (decl.port_id != pin.get_port_id()) {
      continue;
    }
    const auto out = callee->get_output_pin(decl.name);
    if (decl.bits <= 0 || out.is_invalid()) {
      break;
    }
    if (path_.size() >= kMaxInstances) {
      cut_ = true;
      break;
    }
    const auto [it, fresh] = path_of_.try_emplace(std::tuple{path_.empty() ? 0U : path_.back().id, node.get_graph(), node}, paths_ + 1);
    paths_ += fresh ? 1 : 0;
    path_.push_back({node, it->second});
    auto k = value(out.get_driver_pin(), std::min(width, static_cast<int>(decl.bits)));
    path_.pop_back();
    extend(k, width, decl.unsign);
    return k;
  }
  return nothing(width);
}

std::vector<bool> known_zero_bits(const hhds::Pin_class& pin, int width) { return Facts{}.known(pin, width).zero; }

std::vector<bool> known_zero_bits(const hhds::Pin_class& pin, int width, const std::vector<hhds::Node_class>& instances) {
  if (instances.empty()) {
    return known_zero_bits(pin, width);
  }
  std::vector<bool> zero(static_cast<size_t>(std::max(width, 0)), true);
  for (const auto& instance : instances) {
    const auto k = Facts{instance}.known(pin, width);
    for (size_t i = 0; i < zero.size(); ++i) {
      zero[i] = zero[i] && k.zero[i];
    }
  }
  return zero;
}

Known known_bits(const hhds::Pin_class& pin, int width) { return Facts{}.known(pin, width); }

namespace {
// The constant with these bits. In a signed value the highest one goes on above the width, as in the value itself.
hhds::Pin_class constant_like(hhds::Graph& g, const hhds::Pin_class& driver, const std::vector<bool>& bits) {
  std::string text(bits.size(), '0');  // MSB first
  for (size_t i = 0; i < bits.size(); ++i) {
    if (bits[i]) {
      text[bits.size() - 1 - i] = '1';
    }
  }
  return gu::create_const(g, *Dlop::from_binary(text, gu::is_unsign(driver)));
}

hhds::Pin_class with_constant(hhds::Graph& g, Ntype_op op, const hhds::Pin_class& driver, const hhds::Pin_class& a, const std::vector<bool>& bits, int color) {
  auto node = gu::create_typed_node(g, op);
  if (color >= 0) {
    gu::set_color(node, color);
  }
  a.connect_sink(gu::setup_sink_by_name(node, "as"));
  constant_like(g, driver, bits).connect_sink(gu::setup_sink_by_name(node, "as"));
  auto out = node.create_driver_pin(0);
  shape(driver, out);
  return out;
}
}  // namespace

hhds::Pin_class known_pin(hhds::Graph& g, const hhds::Pin_class& driver, const Known& known) {
  std::vector<bool> keep(known.zero.size());
  for (size_t i = 0; i < keep.size(); ++i) {
    keep[i] = !known.zero[i] && !known.one[i];
  }
  if (std::ranges::find(keep, true) == keep.end()) {
    return constant_like(g, driver, known.one);
  }
  const auto value = mask_pin(g, driver, keep);
  return std::ranges::find(known.one, true) == known.one.end() ? value : with_constant(g, Ntype_op::Or, driver, value, known.one, -1);
}

hhds::Pin_class mask_pin(hhds::Graph& g, const hhds::Pin_class& driver, const std::vector<bool>& keep, int color) {
  return with_constant(g, Ntype_op::And, driver, driver, keep, color);
}

std::string mask_text(const std::vector<bool>& keep) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string out;
  for (size_t base = 0; base < keep.size(); base += 4) {
    int v = 0;
    for (size_t j = 0; j < 4 && base + j < keep.size(); ++j) {
      v |= (keep[base + j] ? 1 : 0) << j;
    }
    out.push_back(digits[v]);
  }
  return out;
}

}  // namespace livehd::synth::bit_facts
