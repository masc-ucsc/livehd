// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// Type mapping + the single materialize-conversion seam.
// LNAST is infinite-precision integer semantics: a lowered value always sits
// in the range of its slang type, so widening is free and only truncation /
// sign-reinterpretation emit nodes. CIRCT's materializeConversion is the
// model: resize first (extension kind picked by SOURCE signedness), then
// domain - here "domain" collapses to the signed/unsigned reinterpret.

#include "hlop/dlop.hpp"
#include "iassert.hpp"
#include "slang/ast/types/AllTypes.h"
#include "slang_context.hpp"

// Fixed hardware aggregates have a deterministic internal bitstream layout:
// declaration order from MSB to LSB, including unpacked array elements.
// Reject dynamic and non-hardware leaves rather than inventing a width.
bool Slang_context::bit_layout_type(const slang::ast::Type& t) {
  const auto& ct = t.getCanonicalType();
  if (ct.isIntegral()) {
    return true;
  }
  if (ct.kind == slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
    return bit_layout_type(ct.as<slang::ast::FixedSizeUnpackedArrayType>().elementType);
  }
  if (ct.kind == slang::ast::SymbolKind::UnpackedStructType) {
    for (const auto& f : ct.as<slang::ast::UnpackedStructType>().membersOfType<slang::ast::FieldSymbol>()) {
      if (!bit_layout_type(f.getType())) {
        return false;
      }
    }
    return ct.getBitstreamWidth() > 0;
  }
  return false;
}

bool Slang_context::held_as_bits(const slang::ast::ValueSymbol& sym) const {
  const auto& t = sym.getType();
  return flat_array_syms_.contains(&sym) || (t.isStruct() && !t.isIntegral() && bit_layout_type(t));
}

bool Slang_context::is_memory_array(const slang::ast::ValueSymbol& sym) const {
  return sym.getType().getCanonicalType().isUnpackedArray() && !flat_port_syms_.contains(&sym) && !flat_array_syms_.contains(&sym);
}

int64_t Slang_context::field_bit_offset(const slang::ast::Type& t, const slang::ast::FieldSymbol& field) {
  const auto& ct = t.getCanonicalType();
  if (ct.isIntegral()) {
    return static_cast<int64_t>(field.bitOffset);
  }
  int64_t off = static_cast<int64_t>(ct.getBitstreamWidth());
  for (const auto& f : ct.as<slang::ast::UnpackedStructType>().membersOfType<slang::ast::FieldSymbol>()) {
    off -= tinfo(f.getType()).bits;
    if (&f == &field) {
      return off;
    }
  }
  I(false);
  return 0;
}

Slang_context::Tinfo Slang_context::tinfo(const slang::ast::Type& t) {
  Tinfo ti;
  ti.bits = static_cast<int>(bit_layout_type(t) ? t.getBitstreamWidth() : t.getBitWidth());
  ti.is_signed = t.isSigned();
  if (ti.bits <= 0) {
    ti.bits = 1;  // non-numeric types reach here only on already-diagnosed paths
  }
  return ti;
}

std::string Slang_context::mask_text(int bits) const { return std::string(Dlop::get_mask_value(bits)->to_pyrope()); }

std::string Slang_context::int_max_str(int bits, bool is_signed) const {
  if (bits <= 0) {
    bits = 1;
  }
  if (!is_signed) {
    return std::string(Dlop::get_mask_value(bits)->to_pyrope());  // 2^bits - 1
  }
  // signed max = 2^(bits-1) - 1; a 1-bit signed maxes at 0 (range {-1,0}).
  return std::string(Dlop::get_mask_value(bits - 1)->to_pyrope());
}

std::string Slang_context::int_min_str(int bits, bool is_signed) const {
  if (!is_signed) {
    return "0";
  }
  if (bits <= 0) {
    bits = 1;
  }
  // signed min = -2^(bits-1); exact even past 64 bits.
  return std::string(Dlop::get_neg_mask_value(bits - 1)->to_pyrope());
}

void Slang_context::emit_prim_type_int(const Lnast_nid& parent, int bits, bool is_signed) {
  auto& ln = *builder_.lnast;
  auto ty = ln.add_child(parent, Lnast_ntype::create_prim_type_int());
  ln.add_child(ty, Lnast_node::create_const(int_max_str(bits, is_signed)));
  ln.add_child(ty, Lnast_node::create_const(int_min_str(bits, is_signed)));
}

std::string Slang_context::trunc_to(const std::string& v, int bits) {
  // A value already proven to sit in [0, 2^bits-1] cannot lose a bit here, and
  // LNAST is infinite-precision integer semantics — so the mask is a pure no-op
  // node. Dropping it at creation keeps the double `x#[0..=31]#[0..=31]` (a
  // sized read feeding a same-width assignment/concat lane) out of every
  // downstream pass, not just out of the emitted Pyrope.
  if (builder_.fits_unsigned(v, bits)) {
    return v;
  }
  if (bits <= 1) {
    auto r = builder_.create_bit_and_stmts(v, "1");
    builder_.note_unsigned_bits(r, 1);
    return r;
  }
  return builder_.create_get_mask_stmts(v, "0", std::to_string(bits));
}

std::string Slang_context::extract_field(const std::string& v, int64_t lo, int bits) {
  if (lo <= 0) {
    return trunc_to(v, bits);
  }
  return builder_.create_get_mask_stmts(v, std::to_string(lo), std::to_string(lo + bits));
}

std::string Slang_context::materialize_conversion(const std::string& v, int from_bits, bool from_signed, int to_bits, bool to_signed,
                                                  std::optional<int> effective_bits) {
  I(!v.empty());
  if (to_bits <= 0) {
    return v;
  }

  if (to_bits < from_bits) {
    // Slang proves the value already fits in the destination width for the
    // width-trunc linter. LNAST carries that mathematical integer directly, so
    // an unsigned value (or any value staying signed) needs no mask when no bit
    // can actually be dropped. A signed -> unsigned conversion still needs its
    // two's-complement pattern materialized, even when the signed value's
    // effective width is small.
    if (effective_bits) {
      const bool fits_same_sign = from_signed == to_signed && *effective_bits <= to_bits;
      // An N-bit unsigned value needs fewer than N effective bits to fit the
      // positive half of an N-bit signed destination. Equality can set the new
      // sign bit and therefore needs the normal truncate+reinterpret path.
      const bool fits_unsigned_to_signed = !from_signed && to_signed && *effective_bits < to_bits;
      if (fits_same_sign || fits_unsigned_to_signed) {
        return v;
      }
    }
    // Truncate: keep the low to_bits of the two's-complement pattern...
    auto masked = trunc_to(v, to_bits);
    if (!to_signed) {
      return masked;
    }
    // ...and reinterpret the top kept bit as the sign when the target is signed.
    return builder_.create_sext_stmts(masked, std::to_string(to_bits - 1));
  }

  if (from_signed == to_signed) {
    return v;  // widening (or same width) preserves the value in integer semantics
  }

  if (!from_signed && to_signed) {
    // unsigned -> signed: only a same-width reinterpret can flip the value.
    if (to_bits == from_bits) {
      return builder_.create_sext_stmts(v, std::to_string(to_bits - 1));
    }
    return v;  // widening: a non-negative integer is already a signed integer
  }

  // signed -> unsigned (to_bits >= from_bits here; the narrowing case is handled
  // above). Reinterpret the source's bits as unsigned at its OWN width, giving a
  // non-negative value; widening to the larger to_bits is then a zero-extend
  // (automatic in unbounded-integer semantics). Masking to to_bits instead would
  // SIGN-extend the signed source (get_mask replicates the sign bit past
  // from_bits) — wrong, e.g. a signed 4'b1000 (-8) in an unsigned context is 8,
  // not 24. This is the Verilog rule that an unsigned expression treats a signed
  // operand as unsigned for width extension (1800 §11.8.2).
  return trunc_to(v, from_bits);
}

std::string Slang_context::to_pattern(const std::string& v, int bits, bool is_signed) {
  if (!is_signed) {
    return v;
  }
  return trunc_to(v, bits);
}

std::string Slang_context::fit_wrap(const std::string& v, int bits, bool is_signed) {
  auto masked = trunc_to(v, bits);
  if (!is_signed) {
    return masked;
  }
  return builder_.create_sext_stmts(masked, std::to_string(bits - 1));
}
