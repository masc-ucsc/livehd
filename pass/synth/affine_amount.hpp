// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// A dynamic word select `v[index]` lowers to a shift whose amount is
// `index*scale + bias`. Front ends spell it `(index << 5) + 32`; cprop's
// low-lane narrowing (pass/cprop/cprop_lowlane.cpp) respells the same value
// `Shl(Sum(index, 1), 5)` or `Or(Shl(Sum(index, c), 5), low)`. Every spelling
// is one CHAIN: each link has exactly one variable operand and constants
// elsewhere, from the narrow index out to the amount.
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

#include "node_util.hpp"

namespace livehd::synth {

// One link of the chain as its cell computes it (see Affine_chain::eval).
struct Affine_link {
  Ntype_op op;
  int64_t k;    // Sum: added constant; SHL: amount; Mult: factor; Or: constant;
                // And: trailing-zero count of the mask; Get_mask: kept low bits
  int bits;     // the link's output width
  bool unsign;  // the link's output sign
};

struct Affine_chain {
  hhds::Pin_class index;                                            // the one variable leaf
  std::vector<std::pair<hhds::Node_class, hhds::Pin_class>> links;  // index side first; links.back() drives the amount
  int64_t scale = 1;
  int64_t bias = 0;
  std::vector<Affine_link> ops;  // parallel to `links`

  // The exact value the amount NET carries (its low `bits` bits) for an index
  // value `v`, every link computed and truncated to its own output width as
  // the cells do -- so a link may wrap, e.g. satopt's odc narrowing
  // `Get_mask(amount, 0, 10)` of an amount whose top value (1024) no output
  // observes. nullopt when a value leaves the modelled range or an
  // intermediate signed output would read negative.
  [[nodiscard]] std::optional<uint64_t> eval(uint64_t v) const {
    constexpr uint64_t kLimit = uint64_t{1} << 52;
    for (size_t i = 0; i < ops.size(); ++i) {
      const auto& l = ops[i];
      switch (l.op) {
        case Ntype_op::Sum:
          if (l.k < 0 && v < static_cast<uint64_t>(-l.k)) {
            return std::nullopt;
          }
          v = l.k < 0 ? v - static_cast<uint64_t>(-l.k) : v + static_cast<uint64_t>(l.k);
          break;
        case Ntype_op::SHL : v <<= l.k; break;
        case Ntype_op::Mult: v *= static_cast<uint64_t>(l.k); break;
        case Ntype_op::Or  : v |= static_cast<uint64_t>(l.k); break;
        case Ntype_op::And : v &= ~((uint64_t{1} << l.k) - 1); break;
        case Ntype_op::Get_mask:
          if (l.k < 64) {
            v &= (uint64_t{1} << l.k) - 1;
          }
          break;
        default: return std::nullopt;
      }
      if (v >= kLimit || l.bits <= 0) {
        return std::nullopt;
      }
      if (l.bits < 63) {
        const bool last = i + 1 == ops.size();
        if (!l.unsign && !last && v >= (uint64_t{1} << (l.bits - 1))) {
          return std::nullopt;  // a negative intermediate: not modelled
        }
        v &= (uint64_t{1} << l.bits) - 1;
      }
    }
    return v;
  }
};

// amount = index*scale + bias through Sum (added variable, constant terms),
// SHL (variable `a`, constant `b`), Mult (constant factors), Or (a constant
// that fits the variable's zero low bits), And(x, -2^k) (satopt's proven
// low-zero mask, an identity there) and Get_mask(x, 0, n) (a low
// truncation, e.g. satopt's odc narrowing; scale/bias read it as the
// identity, `eval` applies the wrap) links, at least one of them a
// stride (SHL or Mult): cprop folds `(i << 5) + 32` to `Shl(i + 1, 5)`, a
// one-link chain whose index is `i + 1`. nullopt for any other shape, a negative/overflowing
// scale or bias, or a graph input inside the chain.
inline std::optional<Affine_chain> affine_chain(const hhds::Pin_class& amount) {
  namespace gu = livehd::graph_util;
  const auto small_const = [](const hhds::Pin_class& p) -> std::optional<int64_t> {
    if (!p.is_const()) {
      return std::nullopt;
    }
    const auto& c = gu::const_of(p);
    if (c.has_unknowns() || !c.is_just_i64()) {
      return std::nullopt;
    }
    const auto v = c.to_just_i64();
    return v >= -(int64_t{1} << 40) && v <= (int64_t{1} << 40) ? std::optional<int64_t>{v} : std::nullopt;
  };
  struct Step {
    Ntype_op op;
    int64_t k;  // Sum: added constant; SHL: amount; Mult: factor; Or: constant
  };
  Affine_chain chain;
  std::vector<Step> steps;  // amount side first
  hhds::Pin_class cur = amount;
  bool stride = false;
  while (!cur.is_invalid() && !cur.is_const() && !gu::is_graph_input_pin(cur) && cur.get_port_id() == 0) {
    const auto node = cur.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op != Ntype_op::Sum && op != Ntype_op::SHL && op != Ntype_op::Mult && op != Ntype_op::Or && op != Ntype_op::And && op != Ntype_op::Get_mask) {
      break;
    }
    hhds::Pin_class var;
    int64_t k = op == Ntype_op::Mult ? 1 : 0;
    bool valid = true;
    bool has_k = false;  // SHL: constant amount; Get_mask: constant endpoints
    for (const auto& in : node.inp_sorted_pins()) {
      const auto drv = in.get_driver_pin();
      const auto pid = in.get_port_id();
      if (op == Ntype_op::Get_mask) {
        const auto range = gu::bit_range(node);
        valid = range && range->first == 0;
        if (!valid) {
          break;
        }
        var = gu::get_driver_of_sink_name(node, "a");
        k = range->second;
        has_k = true;
        break;
      }
      if (op == Ntype_op::SHL) {
        const auto c = pid == 0 || has_k ? std::nullopt : small_const(drv);
        if (pid == 0) {
          var = drv;
        } else if (c && op == Ntype_op::SHL && *c >= 0 && *c < 40) {
          k = *c;
          has_k = true;
        } else {
          valid = false;
        }
        continue;
      }
      if (const auto c = small_const(drv)) {
        if (op == Ntype_op::Sum) {
          k += Ntype::sink_bank(op, pid) == 1 ? -*c : *c;
        } else if (op == Ntype_op::Mult) {
          valid = valid && *c > 0 && k <= (int64_t{1} << 40) / *c;
          k *= *c;
        } else if (op == Ntype_op::And) {
          // Boundary proofs use a finite mask. It must agree with -2^tz
          // across the entire result, since eval only clears the low bits.
          const auto& mask = gu::const_of(drv);
          const int tz = mask.get_trailing_zeroes();
          const auto window = gu::mask_window_of(mask);
          valid = valid && k == 0 && tz > 0 && tz < 40 && (*c == -(int64_t{1} << tz) || (window && window->second >= gu::bits_of(cur)));
          k = tz;
        } else {
          valid = valid && *c >= 0 && k == 0;
          k = *c;
        }
      } else if (var.is_invalid() && (op != Ntype_op::Sum || Ntype::sink_bank(op, pid) == 0)) {
        var = drv;
      } else {
        valid = false;
      }
    }
    if (!valid || var.is_invalid() || var.is_const() || ((op == Ntype_op::SHL || op == Ntype_op::Get_mask) && !has_k)) {
      break;
    }
    steps.push_back({op, k});
    chain.links.emplace_back(node, cur);
    chain.ops.push_back({op, k, gu::bits_of(cur), gu::is_unsign(cur)});
    stride = stride || op == Ntype_op::SHL || op == Ntype_op::Mult;
    cur = var;
  }
  // A truncation on the index side narrows the index itself (`sel#[0..4]`):
  // its output is the index, never a link to the wider value behind it.
  while (!steps.empty() && steps.back().op == Ntype_op::Get_mask) {
    cur = chain.links.back().second;
    steps.pop_back();
    chain.links.pop_back();
    chain.ops.pop_back();
  }
  if (steps.empty() || !stride || cur.is_invalid() || cur.is_const()) {
    return std::nullopt;
  }
  chain.index = cur;
  std::reverse(chain.links.begin(), chain.links.end());
  std::reverse(chain.ops.begin(), chain.ops.end());
  // Index outward: value = index*scale + bias.
  for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
    const auto [op, k] = *it;
    if (op == Ntype_op::Sum) {
      chain.bias += k;
    } else if (op == Ntype_op::SHL) {
      chain.scale <<= k;
      chain.bias <<= k;
    } else if (op == Ntype_op::Mult) {
      chain.scale *= k;
      chain.bias *= k;
    } else if (op == Ntype_op::Get_mask) {
      // The identity for scale/bias; a wrap is Affine_chain::eval's.
    } else if (op == Ntype_op::And) {
      // An identity only when the variable part keeps those bits zero.
      const int64_t low = int64_t{1} << k;
      if ((chain.scale & (low - 1)) != 0 || (chain.bias & (low - 1)) != 0) {
        return std::nullopt;
      }
    } else {
      // Or adds only into zero bits: the constant must sit below every bit
      // the variable part (index*scale + bias) can set.
      const int64_t low = chain.scale & -chain.scale;  // largest power of two dividing scale
      if (k >= low || (chain.bias & (low - 1)) != 0 || (chain.bias & k) != 0) {
        return std::nullopt;
      }
      chain.bias += k;
    }
    if (chain.scale <= 0 || chain.bias < 0 || chain.scale > (int64_t{1} << 40) || chain.bias > (int64_t{1} << 50)) {
      return std::nullopt;
    }
  }
  return chain;
}

// ---- an amount with several indexes ------------------------------------------------

// `a[i][j].f`, a signed index or an array that counts down: amount = sum of index*scale, plus bias, as integers.
struct Affine_term {
  hhds::Pin_class index;
  int64_t scale = 1;
};

struct Affine_sum {
  std::vector<Affine_term> terms;  // each index once
  int64_t bias = 0;
};

namespace affine_detail {

using Wide = __int128;
constexpr Wide kMaxFactor = Wide{1} << 40;
constexpr int kMaxBits = 80;     // of an index
constexpr size_t kMaxTerms = 4;  // of a sum
constexpr int kMaxCells = 64;    // behind an amount
struct Range {
  Wide low = 0, high = 0;
};

// The values a pin can carry.
inline std::optional<Range> range_of(const hhds::Pin_class& pin) {
  const int bits = graph_util::bits_of(pin);
  if (bits <= 0 || bits > kMaxBits) {
    return std::nullopt;
  }
  return graph_util::is_unsign(pin) ? Range{0, (Wide{1} << bits) - 1} : Range{-(Wide{1} << (bits - 1)), (Wide{1} << (bits - 1)) - 1};
}

struct Form {
  std::vector<std::pair<hhds::Pin_class, Wide>> terms;
  Wide bias = 0;

  [[nodiscard]] Range range() const {
    Range sum{bias, bias};
    for (const auto& [index, scale] : terms) {
      const auto values = *range_of(index);
      sum.low += scale * (scale < 0 ? values.high : values.low);
      sum.high += scale * (scale < 0 ? values.low : values.high);
    }
    return sum;
  }
  // The low bits that are 0 for every index.
  [[nodiscard]] int zeros() const {
    int low = kMaxBits;
    const auto limit = [&](Wide value) {
      for (int b = 0; b < low; ++b) {
        if ((value >> b & 1) != 0) {
          low = b;
        }
      }
    };
    limit(bias);
    for (const auto& term : terms) {
      limit(term.second);
    }
    return low;
  }
  [[nodiscard]] bool add(const Form& other, Wide factor) {
    bias += other.bias * factor;
    for (const auto& [index, scale] : other.terms) {
      const auto same = std::ranges::find(terms, index, &std::pair<hhds::Pin_class, Wide>::first);
      if (same == terms.end()) {
        terms.emplace_back(index, scale * factor);
      } else if ((same->second += scale * factor) == 0) {
        terms.erase(same);
      }
    }
    const auto small = [](Wide value) { return value <= kMaxFactor && value >= -kMaxFactor; };
    return terms.size() <= kMaxTerms && small(bias) && std::ranges::all_of(terms, [&](const auto& term) { return small(term.second); });
  }
};

class Reader {
  int cells_ = 0;

  // What the cell computes before its result is cut to the width of its output.
  std::optional<Form> cell(const hhds::Node_class& node) {
    namespace gu = graph_util;
    const auto op = gu::type_op_of(node);
    Form sum;
    if (op == Ntype_op::Sum) {
      for (const auto& in : node.inp_sorted_pins()) {
        const auto operand = read(in.get_driver_pin());
        if (!operand || !sum.add(*operand, Ntype::sink_bank(op, in.get_port_id()) == 1 ? -1 : 1)) {
          return std::nullopt;
        }
      }
      return sum;
    }
    if (op == Ntype_op::Concat) {
      for (const auto& lane : gu::concat_lanes(node)) {
        const auto value = read(lane.value);
        if (!value || value->range().low < 0 || lane.offset > 40 || !sum.add(*value, Wide{1} << lane.offset)) {
          return std::nullopt;
        }
      }
      return sum;
    }
    if (op == Ntype_op::Mult || op == Ntype_op::Or || op == Ntype_op::And) {
      std::vector<Form> operands;
      const Dlop* mask = nullptr;
      for (const auto& in : node.inp_sorted_pins()) {
        const auto pin = in.get_driver_pin();
        if (op == Ntype_op::And && pin.is_const() && mask == nullptr) {
          mask = &gu::const_of(pin);
          continue;
        }
        auto operand = read(pin);
        if (!operand) {
          return std::nullopt;
        }
        operands.push_back(std::move(*operand));
      }
      if (op == Ntype_op::Mult) {  // by constants
        sum.bias = 1;
        for (const auto& operand : operands) {
          const auto& [factor, value] = operand.terms.empty() ? std::pair{operand, sum} : std::pair{sum, operand};
          Form product;
          if (!factor.terms.empty() || !product.add(value, factor.bias)) {
            return std::nullopt;
          }
          sum = std::move(product);
        }
        return sum;
      }
      if (op == Ntype_op::And) {  // that clears no bit
        if (operands.size() != 1 || mask == nullptr || mask->has_unknowns() || operands.front().range().low < 0) {
          return std::nullopt;
        }
        for (int b = operands.front().zeros(); b < kMaxBits && (operands.front().range().high >> b) != 0; ++b) {
          if (!mask->bit_test(b)) {
            return std::nullopt;
          }
        }
        return operands.front();
      }
      // An Or adds where the bits of one operand end below those of the next.
      std::ranges::stable_sort(operands, {}, [](const Form& operand) { return operand.zeros(); });
      for (size_t i = 0; i < operands.size(); ++i) {
        const auto range = operands[i].range();
        if (range.low < 0 || (i + 1 < operands.size() && (range.high >> operands[i + 1].zeros()) != 0) || !sum.add(operands[i], 1)) {
          return std::nullopt;
        }
      }
      return sum;
    }
    if (op != Ntype_op::SHL && op != Ntype_op::Get_mask && op != Ntype_op::Sext && op != Ntype_op::Not) {
      return std::nullopt;
    }
    const auto value = read(gu::get_driver_of_sink_name(node, "a"));
    if (!value) {
      return std::nullopt;
    }
    const auto [low, high] = value->range();
    if (op == Ntype_op::Not) {
      sum.bias = -1;
      return sum.add(*value, -1) ? std::optional(sum) : std::nullopt;
    }
    if (op == Ntype_op::Get_mask) {
      const auto bits = gu::bit_range(node);
      return bits && bits->first == 0 && low >= 0 && (bits->second >= kMaxBits || (high >> bits->second) == 0) ? value : std::nullopt;
    }
    const auto count = gu::get_driver_of_sink_name(node, "b");
    if (!count.is_const() || gu::const_of(count).has_unknowns() || !gu::const_of(count).is_just_i64()) {
      return std::nullopt;
    }
    const auto k = gu::const_of(count).to_just_i64();
    if (op == Ntype_op::SHL) {
      return k >= 0 && k <= 40 && sum.add(*value, Wide{1} << k) ? std::optional(sum) : std::nullopt;
    }
    return k >= 1 && (k > kMaxBits || (low >= -(Wide{1} << (k - 1)) && high < (Wide{1} << (k - 1)))) ? value : std::nullopt;
  }

public:
  std::optional<Form> read(const hhds::Pin_class& pin) {
    namespace gu = graph_util;
    Form form;
    if (pin.is_const()) {
      const auto& value = gu::const_of(pin);
      if (value.has_unknowns() || !value.is_just_i64()) {
        return std::nullopt;
      }
      form.bias = value.to_just_i64();
      return form.bias <= kMaxFactor && form.bias >= -kMaxFactor ? std::optional(form) : std::nullopt;
    }
    const auto values = range_of(pin);
    if (!values) {
      return std::nullopt;
    }
    if (!gu::is_graph_input_pin(pin) && pin.get_port_id() == 0 && ++cells_ <= kMaxCells) {
      if (auto whole = cell(pin.get_master_node())) {
        if (const auto [low, high] = whole->range(); low >= values->low && high <= values->high) {
          return whole;
        }
      }
    }
    form.terms.emplace_back(pin, 1);
    return form;
  }
};

}  // namespace affine_detail

// The sum behind a shift amount. A cell whose output may drop a bit of its result is an index itself, so the sum always has the
// value of the amount. The distance between two positions can have no term left. nullopt for a constant and beyond the limits above.
inline std::optional<Affine_sum> affine_sum(const hhds::Pin_class& amount) {
  if (amount.is_invalid() || amount.is_const()) {
    return std::nullopt;
  }
  const auto form = affine_detail::Reader{}.read(amount);
  if (!form) {
    return std::nullopt;
  }
  Affine_sum sum{.terms = {}, .bias = static_cast<int64_t>(form->bias)};
  for (const auto& [index, scale] : form->terms) {
    sum.terms.push_back({index, static_cast<int64_t>(scale)});
  }
  return sum;
}

// An amount and the index values that give it, one for each term of the sum.
struct Affine_point {
  int64_t amount = 0;
  std::vector<int64_t> indexes;
};

// Every index that shifts by less than `limit`, by ascending amount. A shift reads its amount as an unsigned number, so an index
// that makes the sum negative is not among them. nullopt for more than `max_points`, or when the amount has too few bits to keep a
// negative sum apart.
inline std::optional<std::vector<Affine_point>> affine_points(const hhds::Pin_class& amount, const Affine_sum& sum, int64_t limit, size_t max_points) {
  using affine_detail::Wide;
  affine_detail::Form form;
  for (const auto& term : sum.terms) {
    form.terms.emplace_back(term.index, term.scale);
  }
  form.bias = sum.bias;
  const int bits = graph_util::bits_of(amount);
  if (form.range().low < 0 && (Wide{1} << (bits - 1)) < limit) {
    return std::nullopt;
  }
  // The coarsest term first: the range of the others then bounds it.
  std::vector<size_t> order(sum.terms.size());
  std::iota(order.begin(), order.end(), size_t{0});
  std::ranges::stable_sort(order, std::ranges::greater{}, [&](size_t k) { return std::abs(sum.terms[k].scale); });
  std::vector<Affine_point> points;
  std::vector<int64_t> indexes(sum.terms.size());
  const auto visit = [&](auto& self, size_t at, Wide reached) -> bool {
    if (at == order.size()) {
      if (reached >= 0 && reached < limit) {
        points.push_back({static_cast<int64_t>(reached), indexes});
      }
      return points.size() <= max_points;
    }
    affine_detail::Form rest;
    for (size_t k = at + 1; k < order.size(); ++k) {
      rest.terms.push_back(form.terms[order[k]]);
    }
    const auto others = rest.range();
    const Wide scale = sum.terms[order[at]].scale;
    const auto values = *affine_detail::range_of(sum.terms[order[at]].index);
    // low <= scale*value <= high
    Wide low = -reached - others.high, high = limit - 1 - reached - others.low;
    if (scale < 0) {
      std::swap(low, high);
    }
    const auto floor = [](Wide a, Wide b) { return a / b - (a % b != 0 && (a < 0) != (b < 0) ? 1 : 0); };
    const auto first = std::max(values.low, -floor(-low, scale)), last = std::min(values.high, floor(high, scale));
    if (last - first >= static_cast<Wide>(max_points)) {
      return false;
    }
    for (Wide value = first; value <= last; ++value) {
      indexes[order[at]] = static_cast<int64_t>(value);
      if (!self(self, at + 1, reached + scale * value)) {
        return false;
      }
    }
    return true;
  };
  if (!visit(visit, 0, sum.bias)) {
    return std::nullopt;
  }
  std::ranges::stable_sort(points, {}, &Affine_point::amount);
  return points;
}

}  // namespace livehd::synth
