// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <optional>

#include "lnast_ranges.hpp"

namespace upass {

inline Bounded_integer bounded_integer(const Dlop& min, const Dlop& max) {
  return {min, max, static_cast<uint32_t>(std::max<int64_t>(1, range_bits(max, min))), min.is_negative()};
}

inline Bounded_integer integer_envelope(uint32_t bits, bool sign) {
  return {min_from_bits(bits, sign), max_from_bits(bits, sign), bits, sign};
}

inline const Dlop& lower_bound(const Dlop& a, const Dlop& b) { return a.lt_op(b)->is_known_true() ? a : b; }
inline const Dlop& upper_bound(const Dlop& a, const Dlop& b) { return a.gt_op(b)->is_known_true() ? a : b; }

inline Bounded_integer join_integer_ranges(const Bounded_integer& a, const Bounded_integer& b) {
  return bounded_integer(lower_bound(a.min, b.min), upper_bound(a.max, b.max));
}

// Arbitrary-width interval transfer. The result bounds every value possible
// from the operands and is absent when the shared integer type ceiling would
// be exceeded. Keeping Dlop bounds also distinguishes a large but finite shift
// amount from the machine-sized range lattice's unbounded sentinel.
inline std::optional<Bounded_integer> integer_transfer(Lnast_ntype::Lnast_ntype_int op,
                                                        const Bounded_integer& a, const Bounded_integer& b) {
  const auto limit = livehd::kMaxIntTypeWidth;
  const auto zero = *Dlop::create_integer(0);
  const auto one = *Dlop::create_integer(1);
  const auto bounded = [limit](const Dlop& lo, const Dlop& hi) -> std::optional<Bounded_integer> {
    if (!lo.is_integer() || !hi.is_integer() || lo.has_unknowns() || hi.has_unknowns()) {
      return std::nullopt;
    }
    auto range = bounded_integer(lo, hi);
    return range.bits <= limit ? std::optional{std::move(range)} : std::nullopt;
  };
  using N = Lnast_ntype;
  switch (op) {
    case N::Lnast_ntype_plus: return bounded(*a.min.add_op(b.min), *a.max.add_op(b.max));
    case N::Lnast_ntype_minus: return bounded(*a.min.sub_op(b.max), *a.max.sub_op(b.min));
    case N::Lnast_ntype_mult: {
      if (a.bits + b.bits > limit + 1) {
        return std::nullopt;
      }
      const auto ll = a.min.mult_op(b.min);
      const auto lh = a.min.mult_op(b.max);
      const auto hl = a.max.mult_op(b.min);
      const auto hh = a.max.mult_op(b.max);
      return bounded(lower_bound(lower_bound(*ll, *lh), lower_bound(*hl, *hh)),
                     upper_bound(upper_bound(*ll, *lh), upper_bound(*hl, *hh)));
    }
    case N::Lnast_ntype_bit_and:
      if (!a.is_signed || !b.is_signed) {
        const auto& hi = !a.is_signed && !b.is_signed ? lower_bound(a.max, b.max) : a.is_signed ? b.max : a.max;
        return bounded(zero, hi);
      }
      [[fallthrough]];
    case N::Lnast_ntype_bit_or:
    case N::Lnast_ntype_bit_xor: {
      const bool sign = a.is_signed || b.is_signed;
      const auto bits = std::max(a.bits + (sign && !a.is_signed), b.bits + (sign && !b.is_signed));
      return bits <= limit ? std::optional{integer_envelope(bits, sign)} : std::nullopt;
    }
    case N::Lnast_ntype_div:
    case N::Lnast_ntype_mod: {
      const auto dividend = a.is_signed ? *a.min.neg_op() : zero;
      auto magnitude = upper_bound(dividend, a.max);
      if (N::is_mod(op)) {
        const auto divisor = b.is_signed ? *b.min.neg_op() : zero;
        const auto rem_max = upper_bound(divisor, b.max).sub_op(one);
        magnitude = upper_bound(zero, lower_bound(magnitude, *rem_max));
      }
      const auto negative = a.is_signed || (N::is_div(op) && b.is_signed);
      const auto high = a.max.is_negative() && (!b.is_signed || N::is_mod(op)) ? zero : magnitude;
      return bounded(negative ? *magnitude.neg_op() : zero, high);
    }
    case N::Lnast_ntype_shl:
    case N::Lnast_ntype_sra: {
      const auto min_count = b.min.is_negative() ? zero : b.min;
      const auto max_count = b.min.is_negative() ? max_from_bits(b.bits, false) : b.max;
      const auto maximum = *Dlop::create_integer(limit);
      if (N::is_shl(op)) {
        if (a.min.is_known_zero() && a.max.is_known_zero()) {
          return bounded(zero, zero);
        }
        if (max_count.gt_op(*Dlop::create_integer(limit - a.bits))->is_known_true()) {
          return std::nullopt;
        }
        return bounded(*a.min.shl_op(a.min.is_negative() ? max_count : min_count),
                       *a.max.shl_op(a.max.is_negative() ? min_count : max_count));
      }
      const auto lo_shift = lower_bound(a.is_signed ? min_count : max_count, maximum);
      const auto hi_shift = lower_bound(a.max.is_negative() ? max_count : min_count, maximum);
      return bounded(*a.min.sra_op(lo_shift), *a.max.sra_op(hi_shift));
    }
    default: return std::nullopt;
  }
}

}  // namespace upass
