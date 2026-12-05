// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <expected>
#include <limits>

#include "lnast.hpp"
#include "range_bits.hpp"

namespace upass {

struct Integer_bound {
  enum class Kind { open, symbolic, constant, invalid };
  Kind kind = Kind::open;
  Dlop value;
};

inline Integer_bound integer_bound(const Lnast& ln, const Lnast_nid& nid) {
  if (nid.is_invalid()) {
    return {};
  }
  const auto name = ln.get_name(nid);
  if (Lnast_ntype::is_ref(ln.get_type(nid))) {
    return {.kind = Integer_bound::Kind::symbolic, .value = {}};
  }
  if (!Lnast_ntype::is_const(ln.get_type(nid))) {
    return {.kind = Integer_bound::Kind::invalid, .value = {}};
  }
  if (name == "nil") {
    return {};
  }
  if (const auto value = Dlop::from_pyrope(name); value && value->is_integer() && !value->has_unknowns()) {
    return {.kind = Integer_bound::Kind::constant, .value = *value};
  }
  return {.kind = Integer_bound::Kind::invalid, .value = {}};
}

struct Bounded_integer {
  Dlop     min;
  Dlop     max;
  uint32_t bits;
  bool     is_signed;

  bool has_full_range() const {
    return min.eq_op(min_from_bits(bits, is_signed))->is_known_true()
           && max.eq_op(max_from_bits(bits, is_signed))->is_known_true();
  }
};

// prim_type_int stores max first. A missing, symbolic, or malformed bound
// remains distinguishable from an exact compile-time range.
struct Integer_range {
  Integer_bound min, max;

  std::optional<Bounded_integer> bounded() const {
    if (min.kind != Integer_bound::Kind::constant || max.kind != Integer_bound::Kind::constant
        || max.value.lt_op(min.value)->is_known_true()) {
      return std::nullopt;
    }
    return Bounded_integer{min.value, max.value, static_cast<uint32_t>(std::max<int64_t>(1, range_bits(max.value, min.value))),
                           min.value.is_negative()};
  }
};

inline Integer_range integer_range(const Lnast& ln, const Lnast_nid& type) {
  if (type.is_invalid() || ln.get_type(type) != Lnast_ntype::Lnast_ntype_prim_type_int) {
    return {};
  }
  const auto max = ln.get_first_child(type);
  const auto min = max.is_invalid() ? max : ln.get_sibling_next(max);
  return {integer_bound(ln, min), integer_bound(ln, max)};
}

struct Selection_window {
  uint32_t lo;
  uint32_t hi;  // exclusive
};

enum class Selection_error { symbolic, invalid };

// Decode the constant half-open window shared by get_mask and set_mask. The
// writer may also receive a lone index from an IR form that permits it.
inline std::expected<Selection_window, Selection_error> selection_window(const Lnast& ln, Lnast_nid lo, Lnast_nid hi,
                                                                          bool single_index = false) {
  const auto low = integer_bound(ln, lo);
  const auto high = integer_bound(ln, hi);
  if (low.kind == Integer_bound::Kind::symbolic || high.kind == Integer_bound::Kind::symbolic) {
    return std::unexpected(Selection_error::symbolic);
  }
  if (low.kind != Integer_bound::Kind::constant || !low.value.is_just_i64()) {
    return std::unexpected(Selection_error::invalid);
  }
  const auto l = low.value.to_just_i64();
  if (l < 0 || l >= std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(Selection_error::invalid);
  }
  if (hi.is_invalid() && single_index) {
    return Selection_window{static_cast<uint32_t>(l), static_cast<uint32_t>(l + 1)};
  }
  if (high.kind != Integer_bound::Kind::constant || !high.value.is_just_i64()) {
    return std::unexpected(Selection_error::invalid);
  }
  const auto h = high.value.to_just_i64();
  if (h <= l || h > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(Selection_error::invalid);
  }
  return Selection_window{static_cast<uint32_t>(l), static_cast<uint32_t>(h)};
}

}  // namespace upass
