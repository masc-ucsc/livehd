// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "upass_constprop.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <print>
#include <set>
#include <span>
#include <unordered_map>

#include "battr.hpp"  // is_builtin_attr_name (reject `x.bits` for `x.[bits]`)
#include "cell.hpp"
#include "decl_facts.hpp"  // lookup() recovers the reinterpret input's declared width
#include "diag.hpp"
#include "hlop/memory_init.hpp"
#include "lnast_ntype.hpp"
#include "mask_eval.hpp"
#include "range_bits.hpp"  // classify_typecast + max/min_from_bits for uN()/sN() casts
#include "str_tools.hpp"
#include "upass_verifier.hpp"
#include "wrap_sat.hpp"  // wrap_to_signed/unsigned for signed()/unsigned() reinterpret

// Registered once here (not in the header) to avoid duplicate-registration
// errors when multiple TUs include upass_constprop.hpp.
static upass::uPass_plugin cprop("constprop", upass::uPass_wrapper<uPass_constprop>::get_upass, {"attributes", "typecheck"});

// Range metadata and the materialized tuple must describe the same sequence.
// Large ranges retain metadata for loop consumers without allocating a tuple.
static std::shared_ptr<Bundle> make_range_bundle(std::string_view name, const Dlop& start, const Dlop& end, const Dlop& step) {
  auto bundle = std::make_shared<Bundle>(std::string(name));
  bundle->set_attr("rng_s", start);
  bundle->set_attr("rng_e", end);
  bundle->set_attr("rng_step", step);
  if (!start.is_integer() || !end.is_integer() || !step.is_integer() || start.has_unknowns() || end.has_unknowns() || step.has_unknowns() || step.is_negative()
      || step.is_known_zero()) {
    return bundle;
  }
  const Dlop span = *end.sub_op(start);
  if (span.is_negative()) {
    bundle->set_value_kind(upass::Kind::tuple);
    return bundle;
  }
  const Dlop count = *span.div_op(step)->add_op(*Dlop::create_integer(1));
  if (!count.is_just_i64() || count.to_just_i64() > 4096) {
    return bundle;
  }
  bundle->set_value_kind(upass::Kind::tuple);
  Dlop value = start;
  for (int64_t pos = 0; pos < count.to_just_i64(); ++pos) {
    bundle->set(bundle_path::of_string(std::to_string(pos)), value);
    value = *value.add_op(step);
  }
  return bundle;
}

// Coerce one value to its text-form Dlop. Mirrors Pyrope's `string()` cast:
//   nil    → "nil"
//   string → as-is
//   int    → decimal text
// Returns invalid if `v` is invalid; the caller decides whether to bail or
// keep going.
static Dlop stringify_one(const Dlop& v) {
  if (v.is_invalid()) {
    return *Dlop::invalid();
  }
  if (v.is_nil()) {
    return *Dlop::from_string("nil");
  }
  if (v.is_string()) {
    return v;
  }
  // `string(bool)` renders the literal word, not the bool's signed all-ones
  // decimal ("-1"/"0"). A bool whose bit is UNKNOWN
  // (a compare over an `0sb?` operand) is neither word — spell it `0ub?` rather
  // than letting to_pyrope's Boolean branch claim "false".
  if (v.is_bool()) {
    if (v.has_unknowns()) {
      return *Dlop::from_string("0ub?");
    }
    return *Dlop::from_string(v.is_known_true() ? "true" : "false");
  }
  // Render the value to a string Dlop (the result feeds a TEXT concat in
  // stringify_concat_trivials — returning `v` itself would bit-concat). The
  // `string()` cast wants decimal text; to_decimal_string is width-safe for
  // >64-bit values, unlike std::to_string(to_i()) which overflows.
  return *Dlop::from_string(std::string(v.to_decimal_string()));
}

// Stringify each entry in `vals` and text-concat them. Returns nullopt if any
// entry is invalid (caller should bail and retry later); returns an empty string
// Dlop for an empty input. An entry with UNKNOWN bits is NOT a bail: `0sb?` is a
// concrete comptime value, it just renders as its Pyrope spelling (`0ub????`) —
// unlike `known_const_scalar`, which refuses unknowns because inlining them into
// hardware is LEC-breaking; text has no such hazard.
static std::optional<Dlop> stringify_concat_trivials(const std::vector<Dlop>& vals) {
  if (vals.empty()) {
    return *Dlop::from_string("");
  }
  Dlop acc;
  bool first = true;
  for (const auto& v : vals) {
    if (v.is_invalid()) {
      return std::nullopt;
    }
    auto s = stringify_one(v);
    if (s.is_invalid()) {
      return std::nullopt;
    }
    acc = first ? s : *acc.concat_op(s);
    first = false;
  }
  return acc;
}

// Render a comptime tuple/struct Bundle to its Pyrope textual form for
// `string(...)` / interpolation: "(3,4)", "(a=1,b=2)", nested "(1,(2,3))",
// empty "()". Returns nullopt when the bundle is null or any leaf is not a
// concrete comptime value — a runtime tuple has no string form, so the caller
// leaves the cast unfolded (and the verifier reports "not comptime-known").
// Mirrors stringify_concat_trivials: each piece is a String-typed Dlop so
// concat_op text-concatenates (returning the value itself would bit-concat).
static std::optional<Dlop> stringify_bundle(const std::shared_ptr<Bundle const>& b) {
  if (!b) {
    return std::nullopt;
  }
  Dlop acc = *Dlop::from_string("(");
  bool first = true;
  for (const auto& tl : b->top_levels()) {
    if (!first) {
      acc = *acc.concat_op(*Dlop::from_string(","));
    }
    first = false;
    if (tl.pos == -1) {  // a named field renders `name=value`
      acc = *acc.concat_op(*Dlop::from_string(std::string(tl.name)));
      acc = *acc.concat_op(*Dlop::from_string("="));
    }
    if (tl.leaf_count == 1 && !tl.has_leafs) {  // a bare scalar leaf
      if (tl.scalar.is_invalid()) {
        return std::nullopt;  // a runtime field cannot be stringified (an
                              // x-carrying one can: it spells as `0ub????`)
      }
      acc = *acc.concat_op(stringify_one(tl.scalar));
    } else {  // a sub-bundle: recurse into it
      const std::string seg = tl.pos == -1 ? std::string(tl.name) : std::to_string(tl.pos);
      auto sub = stringify_bundle(b->get_bundle(bundle_path::of_string(seg)));
      if (!sub.has_value()) {
        return std::nullopt;
      }
      acc = *acc.concat_op(*sub);
    }
  }
  acc = *acc.concat_op(*Dlop::from_string(")"));
  return acc;
}

// Group an MSB-first binary string (from Dlop::to_binary) into a power-of-two
// base, `bpd` bits per digit, dropping leading zeros. Used by the `:b`/`:o`/
// `:h`/`:x`/`:X` interpolation specs so they share one two's-complement bit view.
// An unknown bit (`?`, from an `0sb?`-carrying value) poisons its whole digit —
// a nibble with any unknown bit has no hex digit, so it renders `?` (Verilog's
// `%h` convention, spelled with Pyrope's `?`).
static std::string bits_to_grouped(std::string_view bits, int bpd, bool upper) {
  static constexpr std::string_view lo = "0123456789abcdef";
  static constexpr std::string_view hi = "0123456789ABCDEF";
  std::string_view digits = upper ? hi : lo;
  std::string padded;  // left-pad to a multiple of bpd
  if (int rem = static_cast<int>(bits.size()) % bpd; rem != 0) {
    padded.assign(static_cast<size_t>(bpd - rem), '0');
  }
  padded.append(bits);
  std::string out;
  for (size_t i = 0; i < padded.size(); i += static_cast<size_t>(bpd)) {
    unsigned v = 0;
    bool unk = false;
    for (int k = 0; k < bpd; ++k) {
      const char c = padded[i + static_cast<size_t>(k)];
      unk |= (c == '?');
      v = (v << 1) | (c == '1' ? 1U : 0U);
    }
    out.push_back(unk ? '?' : digits[v]);
  }
  // Leading-zero drop stops at the first `?` too (find_first_not_of('0')), so an
  // all-unknown value keeps every digit rather than collapsing to "0".
  auto first = out.find_first_not_of('0');
  return first == std::string::npos ? std::string("0") : out.substr(first);
}

// Render `v` per a std::format-style presentation spec for `"{expr:spec}"`
// interpolation (the `__fmt(value, 'spec')` cast emitted by prp2lnast). b/o/h/x/X
// share the two's-complement bit view (no prefix; matches std::format for
// non-negative values, e.g. 16 → "10000"/"20"/"10"); d (or empty) is signed
// decimal. Strings/nil keep their stringify_one rendering. Unsupported specs
// raise a compile error rather than silently mis-rendering.
// Enum identity tag of a bundle, or nullptr. The parse-time `__enumentry`
// LNAST tag (lower_enum_def) is stored as the bare "enumentry" attr leaf
// (attrs map); a scalar carrier round-trip through Bundle::set may
// intern it under positional layers ("0.enumentry") — accept both.
static const Dlop* enum_identity_of(const std::shared_ptr<Bundle const>& b) {
  if (!b) {
    return nullptr;
  }
  for (const auto& [k, ep] : b->get_attrs()) {
    if (Bundle::get_last_level(k) != "enumentry") {
      continue;
    }
    // Top-level identity only. Scalar-carrier canonicalization may intern the
    // tag under one or more positional layers ("0.__enumentry",
    // "0.0.__enumentry"); an ENTRY tag of an enum-TYPE bundle
    // ("Red.__enumentry") has a named prefix and is NOT this bundle's own.
    auto prefix = Bundle::get_all_but_last_level(k);
    bool zeros_only = true;
    std::string_view rest{prefix};
    while (!rest.empty() && zeros_only) {
      auto seg = Bundle::get_first_level(rest);
      zeros_only = (seg == "0");
      rest = Bundle::get_all_but_first_level(rest);
    }
    if (zeros_only && !ep.trivial.is_invalid()) {
      return &ep.trivial;
    }
  }
  return nullptr;
}

// A hierarchical enum PARENT carrier (`Animal.bird`) is a multi-entry bundle
// (its children navigate via `.eagle`); its own bare-bit encoding rides as the
// `enumval` attr (prp2lnast's `__enumval` tag). Leaf carriers have no such attr.
static bool enum_is_parent(const std::shared_ptr<Bundle const>& b) { return b && b->has_attr("enumval") && !b->get_attr("enumval").is_invalid(); }

// The own bit-encoding of an enum VALUE: the `enumval` attr for a hierarchical
// parent, else the lone scalar of a leaf carrier. Invalid when `b` is not an
// enum value or carries no extractable scalar (e.g. a multi-field payload).
static Dlop enum_scalar_of(const std::shared_ptr<Bundle const>& b) {
  if (enum_identity_of(b) == nullptr) {
    return Dlop();  // not an enum value
  }
  if (enum_is_parent(b)) {
    return b->get_attr("enumval");
  }
  // Leaf carrier: its lone scalar (scalar() safely yields nullopt for a
  // multi-field payload like `Rgb(c, init)` — those fold via compare_bundles_eq,
  // not the bare-bit path).
  if (auto s = b->scalar(); s.has_value()) {
    return *s;
  }
  return Dlop();
}

static std::string format_interp_value(const Dlop& v, std::string_view spec, const livehd::diag::Span& span = {}) {
  if (v.is_nil()) {
    return "nil";
  }
  if (v.is_string()) {
    upass::error(span, "string-interpolation format spec ':{}' cannot apply to a string value\n", spec);
  }
  // Grammar: `[width][b|o|h|x|X|d][s]` — rendered through the SHARED Dlop
  // formatting API (Slop-parity: to_decimal/to_hex/to_binary with digits+sep),
  // so comptime interpolation and the sim driver's runtime interpolation are
  // the same algorithm over the two value classes. `width` zero-pads (after
  // any sign), `s` groups digits '_'-separated every 4 (3 for decimal) from
  // the LSB: `{255:4x}` -> "00ff", `{255:bs}` -> "1111_1111",
  // `{1234567:ds}` -> "1_234_567". Bare `:d` (or no spec) is signed decimal.
  size_t i = 0, width = 0;
  while (i < spec.size() && spec[i] >= '0' && spec[i] <= '9') {
    width = width * 10 + static_cast<size_t>(spec[i] - '0');
    ++i;
  }
  char base = 'd';
  if (i < spec.size() && spec[i] != 's') {
    base = spec[i];
    ++i;
  }
  bool sep = false;
  if (i < spec.size() && spec[i] == 's') {
    sep = true;
    ++i;
  }
  const int w = static_cast<int>(width);
  std::string out;
  bool bad = i != spec.size();
  // An `0sb?`-carrying value is a comptime value like any other, it just has no
  // digit for the unknown bits. `:b` renders them straight through (Dlop's
  // to_binary already emits `?`); `:o`/`:h`/`:x`/`:X` poison the enclosing digit
  // via bits_to_grouped; `:d` has no positional rendering at all, so it falls
  // back to the value's Pyrope spelling (`0ub????`) — the same text a bare
  // `"{v}"` produces — and skips the pad/group cosmetics.
  const bool unk = v.has_unknowns();
  if (!bad) {
    switch (base) {
      case 'd': out = unk ? v.to_pyrope() : v.to_decimal(w, sep); break;
      case 'b': out = v.to_binary(w, sep); break;
      case 'h':
      case 'x': out = unk ? bits_to_grouped(v.to_binary(), 4, false) : v.to_hex(w, sep, false); break;
      case 'X': out = unk ? bits_to_grouped(v.to_binary(), 4, true) : v.to_hex(w, sep, true); break;
      case 'o':  // octal has no Slop/Dlop renderer; regroup the bit string
        out = bits_to_grouped(v.to_binary(), 3, false);
        break;
      default: bad = true;
    }
    // Shared width/separator cosmetics for the bit-regrouped bases (`:o` always,
    // `:h`/`:x`/`:X` on the unknown path); the Dlop renderers do their own.
    if (!bad && (base == 'o' || (unk && base != 'd' && base != 'b'))) {
      out = Dlop::pad_digits(std::move(out), w);
      if (sep) {
        out = Dlop::group_digits(std::move(out), 4);
      }
    }
  }
  if (bad) {
    upass::error(span, "unsupported string-interpolation format spec ':{}' (grammar: [width][b/o/h/x/X/d][s])\n", spec);
  }
  return out;
}

Dlop uPass_constprop::apply_range_mask(const Dlop& value, const Dlop& start, const Dlop& end) {
  // Bit-slice `value#[start..=end]` (and the open `value#[start..]` when `end`
  // is nil). Everything stays in Dlop arithmetic — no is_i/to_i, no int round-
  // trip, no width/limit guards (a nonsense range just yields a degenerate
  // mask). This handles arbitrary-precision values that would overflow int64.
  //
  // A concrete negative index/endpoint, or a descending range, is a USER error
  // (indices are non-negative; ranges increasing — there is NO distance-from-end
  // `#[]` indexing, use an open range `x#[lo..]`). Without this the negative
  // amount would hard-assert in Dlop::shln (src2>=0) — a segfault. EXCEPTION:
  // while folding a still-parametric template body (`x#[x.[bits]-1-i]` with `x`
  // unbound), an unbound param can transiently fold negative — stay silent there
  // and yield a degenerate empty slice (0). is_negative() reads the sign at any
  // width (an is_just_i64 gate would skip >62-bit values).
  auto neg_index_error = [&](std::string_view what) {
    if (!in_template_body()) {
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "negative-bit-index",
          .category = "type",
          .pass = "upass.constprop",
          .message = std::format("{} is not allowed", what),
          .span = lm->current_span(),
          .hint = "bit/array/cycle indices are non-negative and ranges increasing; "
                  "select to the end with an open range like `x#[lo..]`",
      });
    }
  };
  if (start.is_integer() && !start.has_unknowns() && start.is_negative()) {
    neg_index_error("a negative bit/array index");
    return *Dlop::create_integer(0);
  }
  // Open-ended `start..`: right-shift by `start` (upper bits packed LSB-first).
  if (end.is_nil()) {
    return *value.sra_op(start);
  }
  if (end.is_integer() && !end.has_unknowns() && end.is_negative()) {
    neg_index_error("a negative bit/array range endpoint");
    return *Dlop::create_integer(0);
  }
  // Closed `start..=end`: build a contiguous mask of (end-start+1) ones at
  // position `start`, then get_mask_op selects+packs those bits to bit 0.
  //   mask = ((1 << (end - start + 1)) - 1) << start
  auto one = Dlop::create_integer(1);
  auto width = end.sub_op(start)->add_op(*one);  // end - start + 1
  if (width->is_negative()) {
    neg_index_error("a descending bit/array range");
    return *Dlop::create_integer(0);  // negative-width (empty) slice — degenerate
  }
  if (!start.is_just_i64() || !end.is_just_i64() || end.to_just_i64() >= std::numeric_limits<int>::max()) {
    return Dlop{};
  }
  return livehd::eval_get_mask(value, static_cast<int>(start.to_just_i64()), static_cast<int>(end.to_just_i64() + 1));
}

uPass_constprop::uPass_constprop(std::shared_ptr<upass::Lnast_manager>& _lm) : uPass(_lm) {
  // The runner owns the shared symbol table and pushes the per-tree
  // function scope at run() start; nothing to set up here.
}

void uPass_constprop::end_run() {
  // A parked illegal-operation diagnostic that no `and`/`or`
  // ever discharged belongs to an operand that WAS evaluated. Report it now,
  // with the span captured at the illegal op, so the message/severity/location
  // are byte-identical to the old eager emit.
  for (auto& d : pending_illegal_) {
    if (d) {
      livehd::diag::sink().emit(std::move(*d));
    }
  }
  pending_illegal_.clear();
  poison_of_.clear();
  if (pending_unsigned_overflow_msg_) {
    throw std::runtime_error(*pending_unsigned_overflow_msg_);
  }
}

void uPass_constprop::defer_or_emit_illegal(std::string_view dst, livehd::diag::Diagnostic d) {
  // A NAMED destination is a statement, and statements are always evaluated
  // (02-basics.md, "Evaluation order") — report immediately, exactly as before.
  // Only a `%` tmp is an operand sub-expression an `and`/`or` may skip.
  if (dst.empty() || !Lnast::is_tmp(dst)) {
    livehd::diag::sink().emit(std::move(d));
    return;
  }
  pending_illegal_.emplace_back(std::move(d));
  poison_of_[std::string(dst)].insert(pending_illegal_.size() - 1);
}

void uPass_constprop::propagate_poison(std::string_view dst, upass::Src_span src) {
  if (poison_of_.empty() || dst.empty() || !Lnast::is_tmp(dst)) {
    return;  // nothing parked, or the result is a statement-level name
  }
  // Gather first, insert after: inserting `dst` can rehash the map and
  // invalidate an iterator held over the operand lookups.
  absl::flat_hash_set<size_t> ids;
  for (const auto& o : src) {
    if (o.name.empty()) {
      continue;
    }
    if (const auto it = poison_of_.find(std::string(o.name)); it != poison_of_.end()) {
      ids.insert(it->second.begin(), it->second.end());
    }
  }
  if (!ids.empty()) {
    auto& into = poison_of_[std::string(dst)];
    into.insert(ids.begin(), ids.end());
  }
}

void uPass_constprop::discharge_poison(upass::Src_span src, size_t from) {
  for (size_t j = from; j < src.size(); ++j) {
    if (src[j].name.empty()) {
      continue;
    }
    const auto it = poison_of_.find(std::string(src[j].name));
    if (it == poison_of_.end()) {
      continue;
    }
    // Retire the diagnostic outright; do NOT try to keep it alive for "some
    // other reader of this tmp".
    //
    // The poison propagates FORWARD (mod -> eq -> log_and -> log_or), so by the
    // time a short-circuit discharges, every tmp along the chain holds the id —
    // a "does anyone else still hold it?" refcount is therefore ALWAYS true and
    // would defeat the discharge entirely (measured: it re-reported all six
    // truth-table cases).
    //
    // One discharge is definitive because a parked id only ever rides a `%`
    // tmp, and those are single-use by construction: prp2lnast mints a fresh
    // tmp per expression node. A value a user can read twice has a NAME, and
    // defer_or_emit_illegal reports a named dst immediately rather than parking
    // it (errors/shortcircuit_named_stmt.prp pins that).
    for (const auto id : it->second) {
      if (id < pending_illegal_.size()) {
        pending_illegal_[id].reset();
      }
    }
  }
}

bool uPass_constprop::short_circuit_logical(std::string_view dst_name, upass::Src_span src, bool is_and) {
  if (dst_name.empty() || src.size() < 2) {
    return false;
  }
  for (size_t i = 0; i < src.size(); ++i) {
    const Dlop v = operand_value(src[i]);
    // HARD CONSTRAINT: stop at the first operand with no comptime value and
    // never look past it. That is real short-circuit semantics (an operand
    // after an evaluated one is itself evaluated), and it is also what keeps
    // clock gating intact: in `clk and enable` operand 0 is a runtime port, so
    // the scan breaks at i==0 and the node keeps exactly as before. Scanning
    // the whole list for a decisive operand instead would fold
    // `clk and <comptime false>` to a constant 0 and silently delete every ICG
    // (equiv/latch_icg.prp, sim/chained_clock_gates.prp, …).
    if (!is_numeric(v) || v.is_nil() || v.has_unknowns()) {
      return false;
    }
    const bool decisive = is_and ? v.is_known_false() : v.is_known_true();
    if (!decisive) {
      continue;
    }
    if (i + 1 >= src.size()) {
      return false;  // last operand: the plain left-fold already gives this answer
    }
    discharge_poison(src, i + 1);  // the skipped operands are not evaluated
    store_trivial(dst_name, *Dlop::from_pyrope(is_and ? "false" : "true"));
    return true;
  }
  return false;
}

void uPass_constprop::check_unsigned_positive_overflow(std::string_view lhs, const Dlop& value) {
  // Compiler temporaries can inherit an operand's declared facts while an
  // if-expression is being lowered.  Those facts are not a declaration on
  // the temporary: sibling arms may legally be wider, and the typed user
  // destination is checked after the arms merge.
  if (Lnast::is_tmp(lhs) || value.is_invalid() || value.is_nil() || value.is_string() || value.has_unknowns() || value.is_negative()) {
    return;
  }
  const auto umax = decl_unsigned_max_of(lhs);
  if (umax.is_invalid()) {
    return;
  }
  // A raised floor (`Signed(min=20, max=30)`) is not the plain [0, max]
  // unsigned declaration this check words its error for: leave it to the
  // bitwidth pass, which reports the one true declared range.
  if (const auto f = upass::decl_facts::lookup(st(), lm ? lm->get_lnast().get() : nullptr, lhs); f && f->range_min && f->range_min->is_positive()) {
    return;
  }
  const auto delta = value.sub_op(umax);
  if (!delta || delta->is_invalid() || delta->has_unknowns() || delta->is_known_zero() || !delta->is_positive()) {
    return;
  }

  auto msg = std::format("`{}` (value {}) does not fit its declared range [0, {}]", lhs, value.to_decimal_string(), umax.to_decimal_string());
  if (!pending_unsigned_overflow_msg_) {
    pending_unsigned_overflow_msg_ = msg;
  }
  livehd::diag::sink().emit(livehd::diag::Diagnostic{
      .severity = livehd::diag::Severity::error,
      .code = "bitwidth-overflow",
      .category = "bitwidth",
      .pass = "upass.constprop",
      .message = msg,
      .span = lm->current_span(),
      .hint = "widen the declared type, force fewer bits with a bit-select, or apply a wrap/saturate policy",
  });
}

namespace {
// Don't-care exemptions of the array element-store check, matching the scalar
// declaration rule (prp2lnast literal_scalar_kind: only `0sb?` and `0ub?` are
// typeless). A position past every stored word reads the sign extension.
constexpr int kSignBitPos = 1 << 24;

// `0sb?` (every bit '?') or `0ub?` (0 or 1): a single unknown bit, which a
// Bool takes. A partly known value such as `0ub1?` (2 or 3) is an integer.
bool is_single_unknown_bit(const Dlop& v) {
  if (!v.is_integer() || !v.unknown_bit_test(0)) {
    return false;
  }
  const bool sign_q = v.unknown_bit_test(kSignBitPos);
  if (!sign_q && v.is_negative()) {
    return false;
  }
  for (int p = 1; p < 128; ++p) {
    const bool q = v.unknown_bit_test(p);
    if (sign_q ? !q : (q || v.bit_test(p))) {
      return false;  // `0sb?` needs every bit '?'; `0ub?` every bit above 0 a known 0
    }
  }
  return true;
}
}  // namespace

void uPass_constprop::check_field_store_kind(std::string_view field_key, const Dlop& value) {
  // Value kind (string vs integer); skip nil/invalid/unknown values.
  if (value.is_invalid() || value.is_nil()) {
    return;
  }

  // Array element store `b[i] = v`: the declared element KIND/sign rides the
  // ROOT bundle's __elem_kind / __elem_min attrs (baked by the runner's array
  // declare). An element store must keep that kind. The scalar store path
  // (typecheck) already rejects a bool↔int change; arrays go through this
  // field-store path instead, so mirror it here (review cat 3):
  //   * a boolean into an int element (`[]u4` <- true)   → cast `u1(v)`/`unsigned(v)`
  //   * an int into a bool element     (`[]bool` <- 3)   → compare `v != 0`
  //   * a negative into an unsigned element (`[]u4` <- signed(true) == -1) →
  //     out of range (the value's derived range is unbounded, so the bitwidth
  //     element-fit check skips it; the folded value here is concrete).
  if (const auto root_dot = field_key.find('.'); root_dot != std::string_view::npos) {
    if (const auto rb = st().get_bundle(field_key.substr(0, root_dot)); rb) {
      if (const auto& ek = rb->get_attr("__elem_kind"); !ek.is_invalid() && ek.is_just_i64()) {
        const auto elem_kind = static_cast<upass::Kind>(ek.to_just_i64());
        const bool v_bool = value.is_bool();
        if (elem_kind == upass::Kind::integer && v_bool) {
          livehd::diag::sink().emit(livehd::diag::Diagnostic{
              .severity = livehd::diag::Severity::error,
              .code = "assign-type-mismatch",
              .category = "type",
              .pass = "upass.constprop",
              .message = std::format("array element `{}` is an integer but is written a boolean value "
                                     "(a variable's type cannot change)",
                                     field_key),
              .span = lm->current_span(),
              .hint = "cast the boolean explicitly, e.g. `U1(v)`",
          });
          return;
        }
        if (elem_kind == upass::Kind::boolean && value.is_integer() && !v_bool && !is_single_unknown_bit(value)) {
          livehd::diag::sink().emit(livehd::diag::Diagnostic{
              .severity = livehd::diag::Severity::error,
              .code = "assign-type-mismatch",
              .category = "type",
              .pass = "upass.constprop",
              .message = std::format("array element `{}` is a boolean but is written an integer value "
                                     "(a variable's type cannot change)",
                                     field_key),
              .span = lm->current_span(),
              .hint = "compare to make a boolean, e.g. `v != 0`",
          });
          return;
        }
        // A value whose sign bit is '?' (the don't-care `0sb?`) is not a
        // negative value: it fits an unsigned element (CL2 c). A known sign
        // bit of 1 (`0sb1?`, -2 or -1) is negative whatever its low bits.
        if (elem_kind == upass::Kind::integer && value.is_integer() && !v_bool && !value.unknown_bit_test(kSignBitPos) && value.is_negative()) {
          if (const auto& mn = rb->get_attr("__elem_min"); !mn.is_invalid() && !mn.is_negative()) {
            livehd::diag::sink().emit(livehd::diag::Diagnostic{
                .severity = livehd::diag::Severity::error,
                .code = "bitwidth-overflow",
                .category = "bitwidth",
                .pass = "upass.constprop",
                .message = std::format("array element `{}` (value {}) does not fit its declared range "
                                       "(the element type is unsigned)",
                                       field_key, value.to_decimal_string()),
                .span = lm->current_span(),
                .hint = "widen to a signed element type, or store a non-negative value",
            });
            return;
          }
        }
      }
    }
  }

  const bool v_str = value.is_string();
  const bool v_int = value.is_integer();
  if (v_str == v_int) {
    return;  // neither, or ambiguous — can't decide
  }
  const auto dot = field_key.rfind('.');
  if (dot == std::string_view::npos) {
    return;  // scalar dst: assign-type-mismatch lives in the scalar path
  }
  const auto b = st().get_bundle(field_key.substr(0, dot));
  if (!b) {
    return;
  }
  const Dlop& cur = b->get_trivial(bundle_path::of_string(std::string(field_key.substr(dot + 1))));
  if (cur.is_invalid() || cur.is_nil()) {
    return;  // field not yet established — nothing to compare against
  }
  const bool cur_str = cur.is_string();
  const bool cur_int = cur.is_integer();
  if (cur_str == cur_int) {
    return;  // field kind not comptime-known
  }
  if (v_str != cur_str) {
    livehd::diag::sink().emit(livehd::diag::Diagnostic{
        .severity = livehd::diag::Severity::error,
        .code = "assign-type-mismatch",
        .category = "type",
        .pass = "upass.constprop",
        .message = std::format("`{}` is {} but is written a {} value (a variable's type cannot change)", field_key, cur_str ? "a string" : "an integer",
                               v_str ? "string" : "integer"),
        .span = lm->current_span(),
        .hint = "keep the field's declared kind, or declare it with the intended type",
    });
  }
}

void uPass_constprop::set_function_registry(const std::vector<std::shared_ptr<Lnast>>& lnasts) {
  function_registry.clear();
  for (const auto& ln : lnasts) {
    if (!ln) {
      continue;
    }
    function_registry.emplace(std::string(ln->get_top_module_name()), ln);
  }
}

// An explicit non-nil store marks the field as SET for the unset-unused-field
// warning — the bundle entries cannot answer that question themselves: a
// runtime store leaves no comptime value behind, the derived bw range bails
// out past 62 bits (uPass_bitwidth::const_to_i64), and wire/reg stores are
// never bound at all. Two store shapes carry a field path: a dotted dst
// ("io.o = v", the detupled-wire form) and a tuple-keyed dst with comptime
// selectors (store(t,'f',v)). The `= nil` seed is the declaration itself, not
// a write — an explicit `t.f = nil` re-store keeps warning (nil never counts
// as set, matching the entry-side "trivial nil is unset" rule).
void uPass_constprop::record_field_write(std::string_view dst_name, upass::Src_span src) {
  if (src.empty() || dst_name.empty()) {
    return;
  }
  const auto& val = src.back();  // the stored value is the last operand
  if (val.name.empty()) {
    if (const auto s = val.bundle->scalar(); s && s->is_nil()) {
      return;  // nil store: declaration seed, not a set
    }
  }
  // Keyed by the UNIT the sweep reports for: an inline frame or a scratch
  // emit (the inliner's bindings) swaps the active tree, not the unit.
  const auto unit = lm->unit_lnast()->get_top_module_name();
  std::string path(dst_name);
  for (size_t i = 0; i + 1 < src.size(); ++i) {  // leading operands are selectors
    const auto& sel = src[i];
    // Unrolled loop indices and folded expressions can still be named
    // operands. Resolve them just as process_tuple_set does. A runtime or
    // partially known selector cannot identify an individual written lane.
    const auto sv = sel.name.empty() ? sel.bundle->scalar() : st().known_const_scalar(sel.name);
    if (!sv || sv->is_invalid() || sv->is_nil() || sv->has_unknowns()) {
      return;
    }
    path += '.';
    path += sv->to_field();
  }
  // Writing a whole aggregate sets its lanes even when the destination is
  // itself a field (e.g. binding an inlined call's array-valued input).
  if (src.size() == 1 && val.bundle && !val.bundle->is_scalar()) {
    for (const auto& [k, e] : val.bundle->non_attr_entries()) {
      st().field_touched.insert(Symbol_table::field_touch_key(unit, path + "." + k));
    }
  }
  if (path.find('.') != std::string::npos) {
    st().field_touched.insert(Symbol_table::field_touch_key(unit, path));
  }
}

// HLOP reductions return Boolean values. Pyrope bit operations expose an
// unsigned integer bit, including an unsigned unknown when it cannot fold.
static Dlop reduction_integer(const Dlop& value) {
  if (!value.is_bool()) {
    return value;
  }
  if (value.has_unknowns()) {
    return *Dlop::from_pyrope("0ub?");
  }
  return *Dlop::create_integer(value.is_known_true() ? 1 : 0);
}

upass::Vote uPass_constprop::process_store(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  // Route by src arity; the bodies walk the node
  // under the cursor (store payloads include subtree initializers that the
  // operand span carries only as placeholders).
  (void)dst;
  // First real write to a scalar output clears its read-before-write flag (the
  // raw nil seed was flagged `uninitialized` by the inliner). The inliner marks
  // the flag AFTER emitting the `= nil` seed store, so this clear is a no-op for
  // the seed itself and only fires on the body's first write.
  if (!dst_name.empty()) {
    st().uninitialized.erase(std::string(dst_name));
  }
  note_var_span(dst_name);            // store target, at its write line (covers the tuple_set path)
  record_field_write(dst_name, src);  // BEFORE the wire/reg skip: those stores are the ones constprop never binds
  // A store to a reg-declared name (scalar reg OR a `reg` memory/array) is a
  // next-state write consumed by tolg; constprop must not symbolically bind it
  // (reads see the flop's q, not the value written this cycle). process_assign
  // already skips a reg scalar after move_to_child — but the multi-operand path
  // (a memory index, or a chunked `mem[addr][chunk]<=` write) reaches
  // process_tuple_set, which would tuple-key the addr/din. A din that SSA-renamed
  // to a `___N` temp then trips the bundle's "no __ keys" invariant. Skip the
  // whole store for reg memories — tolg owns the memory's contents.
  //
  // A store to a wire is its single combinational driver, consumed by
  // tolg as the net's value; never symbolically bind it (reads are
  // position-independent runtime, resolved to the buffered net by tolg).
  const auto dst_mode = decl_mode_of(dst_name);
  if (dst_mode == upass::Mode::reg_kind || dst_mode == upass::Mode::wire_kind) {
    // A constant index past a `reg` array's declared extent is the same static
    // error as for a `mut` one (process_tuple_set), never a dropped write.
    if (src.size() == 2) {
      const auto& ix = src.front();
      const auto v = ix.name.empty() ? (ix.bundle ? ix.bundle->scalar() : std::nullopt)
                                     : (st().has_trivial(ix.name) ? std::optional<Dlop>(st().get_trivial(ix.name)) : std::nullopt);
      if (const auto root = st().get_bundle(dst_name);
          v && v->is_just_i64() && root && !root->get_attr("__elem_max").is_invalid() && root->get_attr("__array_size").is_just_i64()) {
        const int64_t pos = v->to_just_i64();
        const int64_t size = root->get_attr("__array_size").to_just_i64();
        if (size > 0 && (pos < 0 || pos >= size)) {
          livehd::diag::sink().emit(livehd::diag::Diagnostic{
              .severity = livehd::diag::Severity::error,
              .code = "array-index-out-of-range",
              .category = "type",
              .pass = "upass.constprop",
              .message = std::format("Pyrope array index {} is outside [0, {}) for `{}`", pos, size, dst_name),
              .span = lm->current_span(),
              .hint = "use an index within the array's declared extent",
          });
        }
      }
    }
    return classify_vote();
  }
  if (src.size() <= 1) {
    process_assign();
  } else {
    process_tuple_set();
  }
  return classify_vote();
}

// A copy whose source has no table binding of its own carries none of the
// source's declared facts: io ports are never table-backed, and a tuple-PORT
// field read arrives already rewritten to `store(%t, req.addr)` (uPass_ssa).
// Record where the copy came from, exactly as a tuple_get does, and forward an
// origin along a copy chain (`const q = inst.o`), so `u1(req.write)`,
// `req.addr.[bits]` or `const c = w; u1(c)` read the declared type through the
// tget_origin hop. Only an UNTYPED destination takes an origin: a typed one
// (`mut m:s8 = b`, a typed tuple leaf `r.x = a`) converts the value to its own
// type, and a reinterpret cast or `.[bits]` of it must read that type, never
// the source's -- so a copy OF a typed name (`%t = r.x`) takes that name
// itself as its origin. A user variable's stale origin is dropped on a copy
// from anything else; a compiler temp has one definition, except the temp of
// an `if`/`match` expression, written once per arm: a CONDITIONAL write keeps
// an origin only while every arm copies the same name (Symbol_table::
// origin_poisoned).
void uPass_constprop::note_copy_origin(std::string_view lhs, std::string_view rhs, bool rhs_table_backed) {
  if (!Lnast::is_tmp(lhs) && !own_declared_type_name(lhs).empty()) {
    drop_copy_origin(lhs);
    return;
  }
  std::string origin;
  if (const auto it = st().tget_origin.find(rhs); it != st().tget_origin.end()) {
    origin = it->second;
  } else if (!Lnast::is_tmp(rhs) && !rhs.starts_with("___")) {
    origin = own_declared_type_name(rhs);
  }
  if (origin.empty()) {
    if (const auto& unit = lm->unit_lnast(); !rhs_table_backed && unit && unit->io_meta().find(rhs) != nullptr) {
      origin = std::string(rhs);
    }
  }
  if (origin.empty()) {
    drop_copy_origin(lhs);
    return;
  }
  if (st().is_conditional_write(lhs)) {
    // A variable's value before the `if` is another arm; a temp has none.
    const auto it = st().tget_origin.find(lhs);
    if (st().origin_poisoned.contains(lhs) || (it == st().tget_origin.end() ? !Lnast::is_tmp(lhs) : it->second != origin)) {
      drop_copy_origin(lhs);  // arms disagree
      return;
    }
  } else {
    st().origin_poisoned.erase(std::string(lhs));
  }
  st().tget_origin.insert_or_assign(std::string(lhs), std::move(origin));
}

// A USER variable's copy origin dies with any write that is not a provenance
// copy (a constant, an expression, a typed destination). The SSA base name is
// dropped too: lane-width lookups fall back from `m___ssa_2` to `m`.
void uPass_constprop::drop_copy_origin(std::string_view lhs) {
  if (st().is_conditional_write(lhs)) {
    // One arm writes something else: no later arm restores an origin.
    st().origin_poisoned.emplace(lhs);
    st().tget_origin.erase(std::string(lhs));
  }
  if (Lnast::is_tmp(lhs) || lhs.starts_with("___")) {
    return;
  }
  st().tget_origin.erase(std::string(lhs));
  if (const auto p = lhs.find("___ssa_"); p != std::string_view::npos) {
    st().tget_origin.erase(std::string(lhs.substr(0, p)));
  }
}

std::string uPass_constprop::own_declared_type_name(std::string_view name) const {
  const auto* unit = lm->unit_lnast().get();
  auto typed = [&](std::string_view n) {
    const auto f = upass::decl_facts::lookup(st(), unit, n);
    return f && f->has_type_spec;
  };
  if (typed(name)) {
    return std::string(name);
  }
  if (const auto p = name.find("___ssa_"); p != std::string_view::npos && typed(name.substr(0, p))) {
    return std::string(name.substr(0, p));
  }
  return {};
}

// The bundle of `type T = (a:String, b:Signed)` holds its typed-only fields as
// positional slots, while their declared types are stated on `T.a` and `T.b`.
// Put the types on the slots: a value of the type binds its unnamed entries by
// them, also in a unit that only imports T.
std::shared_ptr<Bundle> uPass_constprop::typed_field_slots(std::string_view type_name, const std::shared_ptr<Bundle>& shape) {
  const auto names = st().tuple_slot_src.find(std::string(type_name));
  if (names == st().tuple_slot_src.end()) {
    return shape;
  }
  std::shared_ptr<Bundle> typed;
  for (const auto& [slot, field] : names->second) {
    const auto facts = st().pending_decl_facts.find(std::format("{}.{}", type_name, field));
    const auto path = bundle_path::of_string(slot);
    if (facts == st().pending_decl_facts.end() || !shape->has_trivial(path)) {
      continue;
    }
    auto entry = shape->get_entry(path);
    if (entry.kind != upass::Kind::unknown) {
      continue;
    }
    entry.kind = facts->second.kind;
    entry.decl_max = facts->second.decl_max;
    entry.decl_min = facts->second.decl_min;
    if (!typed) {
      typed = std::make_shared<Bundle>(*shape);
    }
    typed->set(path, std::move(entry));
  }
  return typed ? typed : shape;
}

void uPass_constprop::process_assign() {
  move_to_child();

  auto lhs_text = current_text();

  // A store to a reg-declared name is a next-state (din) write:
  // never bind it in the symbol table. Reads of the reg see the flop's q
  // (Verilog `<=` semantics), not the value written this cycle, so folding
  // the written value into later reads — or dropping the store because the
  // value "is known" — corrupts the state machine. tolg consumes the store.
  //
  // A store to a wire is its single combinational driver: tolg owns it
  // and reads are position-independent, so never bind it here (same as reg).
  const auto lhs_mode = decl_mode_of(lhs_text);
  if (lhs_mode == upass::Mode::reg_kind || lhs_mode == upass::Mode::wire_kind) {
    move_to_parent();
    return;
  }
  move_to_sibling();

  // Loop-migration (Step 1): a fresh write to lhs invalidates any prior
  // slot→ref map; a ref-alias (`A = ___t`) re-inherits it from the RHS below.
  st().tuple_slot_ref.erase(std::string(lhs_text));

  if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
    // RHS is a variable reference: alias the bundle in the symbol table.
    // Bundle aliasing (A = ___t1) is just pointer bookkeeping — the scalar
    // values it carries are propagated by process_tuple_get, not here.
    // Step 1: carry the slot→ref map across the alias so `A[i]` resolves.
    if (auto it = st().tuple_slot_ref.find(current_text()); it != st().tuple_slot_ref.end()) {
      // Copy out first: operator[] can rehash the flat_hash_map and move the
      // element `it` points at (heap-use-after-free otherwise).
      auto slots = it->second;
      st().tuple_slot_ref[std::string(lhs_text)] = std::move(slots);
    }
    // The same for the source names of bare-variable slots (a tuple TYPE's
    // typed-only fields, `type T = (a:String, b:Signed)`, are such slots).
    if (auto it = st().tuple_slot_src.find(std::string(current_text())); it != st().tuple_slot_src.end()) {
      auto srcs = it->second;
      st().tuple_slot_src[std::string(lhs_text)] = std::move(srcs);
    }
    auto rhs_bundle = current_bundle();
    note_copy_origin(lhs_text, current_text(), rhs_bundle != nullptr);
    if (lhs_mode == upass::Mode::type_kind && rhs_bundle) {
      rhs_bundle = typed_field_slots(lhs_text, rhs_bundle);
    }
    if (rhs_bundle) {
      // A set_mask over an array's packed bit view produces a scalar SSA temp,
      // followed by `store(array, temp)`. Preserve the destination's typed
      // positional shape and scatter that packed scalar back into its lanes;
      // aliasing the scalar bundle wholesale would erase the array after the
      // first bit-view write.
      if (const auto scalar = rhs_bundle->scalar(); scalar && scatter_positional_array(lhs_text, *scalar)) {
        move_to_parent();
        return;
      }
      // Type-shape preservation: when LHS is a *purely-named* bundle
      // (the shape declared by `mut foo:(x=…, y=…) = …` — no unnamed
      // slots) and RHS is a pure positional tuple, bind RHS unnamed
      // entries onto LHS's named slots in canonical (alphabetical) order.
      // This is what makes
      //   mut case1:(x=0, y=1) = (0, 1)
      //   case1 = (3, 4)        // → case1 becomes (x=3, y=4)
      // work.
      //
      // Skip the merge when LHS is mixed (named+unnamed, e.g. from
      // `mut tup0 = (0, y=1)`) — that's a plain initializer, not a typed
      // shape, and the user expects subsequent assignments to fully
      // replace. Also skip when RHS carries names of its own (full copy).
      auto existing = st().get_bundle(lhs_text);

      // Named-type default materialization. When LHS was declared with
      // a named type `ref(NAMED)` and has no value yet, use NAMED's resolved
      // bundle (its default field values + per-field types) as the base, then
      // overlay the init bundle: named init fields override by name; positional
      // init entries bind to NAMED's named slots in canonical order. NAMED may
      // be declared via `type T=(…)` or `const T=(…)` — both leave T's bundle in
      // the symbol table. Example:
      //   const v_type=(x:u3=nil, b:string="foo"); mut c:v_type=(x=3) → c={x:3, b:"foo"}.
      // An ENUM VALUE rhs (carries the parse-time __enumentry identity attr)
      // binds whole — never merged over the named type's defaults: for
      // `mut y:Color = Color.Red` the named type IS the enum-type bundle
      // (all entries), and overlaying the value onto it would turn y into
      // the whole enum table.
      if ((!existing || existing->non_attr_entries().empty()) && enum_identity_of(rhs_bundle) == nullptr) {
        if (const auto nt = decl_type_name_of(lhs_text); !nt.empty()) {
          auto base = st().get_bundle(nt);
          if (base && base.get() != rhs_bundle.get() && !base->non_attr_entries().empty()) {
            // A typed-only field (`type T = (a:String, b:Signed)`) is a POSITIONAL
            // slot of the type's bundle whose name only survives as the source
            // spelling of its declaring ref (Symbol_table::tuple_slot_src). A
            // positional init value needs those names to bind like a call
            // argument, so name the slots when the init carries positions.
            std::map<std::string, std::string> slot_names;
            const auto rhs_tops = rhs_bundle->top_levels();
            const bool init_has_positions = std::any_of(rhs_tops.begin(), rhs_tops.end(), [](const auto& tl) { return tl.pos >= 0; });
            if (init_has_positions) {
              if (const auto it = st().tuple_slot_src.find(nt); it != st().tuple_slot_src.end()) {
                slot_names = it->second;
              }
            }
            const auto slot_name_of = [&](std::string_view key) -> std::string {
              const auto it = slot_names.find(std::string(key));
              return it == slot_names.end() ? std::string(key) : it->second;
            };
            auto merged = std::make_shared<Bundle>(std::string(lhs_text));
            for (const auto& [bk, bep] : base->non_attr_entries()) {
              merged->set(bundle_path::of_string(slot_name_of(bk)), bep);  // the named type's default fields/values
            }
            std::vector<std::string> base_named;  // canonical-order named slots
            for (const auto& tl : base->top_levels()) {
              if (tl.pos < 0) {
                base_named.emplace_back(tl.name);
              } else if (const auto name = slot_name_of(std::to_string(tl.pos)); name != std::to_string(tl.pos)) {
                base_named.push_back(name);
              }
            }
            auto overlay = [&](const std::string& key, const Bundle::Entry& value) {
              const auto path = bundle_path::of_string(key);
              const auto& declared = merged->get_entry(path);
              auto entry = value;
              if (declared.kind != upass::Kind::unknown) {
                entry.kind = declared.kind;
              }
              if (!declared.decl_max.is_invalid()) {
                entry.decl_max = declared.decl_max;
              }
              if (!declared.decl_min.is_invalid()) {
                entry.decl_min = declared.decl_min;
              }
              if (declared.mode != upass::Mode::unknown) {
                entry.mode = declared.mode;
              }
              entry.comptime = entry.comptime || declared.comptime;
              merged->set(path, std::move(entry));
            };
            // Named init fields overlay by name; the positional ones bind like the
            // arguments of a call (06-functions.md "Argument naming", qa.md Q35):
            // a bare variable spelling a field, the lone field, or a value whose
            // type is unique among ALL the fields -- anything else must be named.
            std::vector<std::pair<std::size_t, Bundle::Entry>> positional;  // (position, value)
            absl::flat_hash_set<std::string> bound;                         // fields already bound by name
            for (const auto& [rk, rep] : rhs_bundle->non_attr_entries()) {
              bool numeric = !rk.empty();
              for (char ch : rk) {
                if (ch < '0' || ch > '9') {
                  numeric = false;
                  break;
                }
              }
              if (numeric) {
                positional.emplace_back(std::stoul(rk), rep);
              } else {  // named init field → overlay by name
                overlay(rk, rep);
                bound.insert(std::string(Bundle::get_first_level(rk)));
              }
            }
            if (!positional.empty() && base_named.empty()) {
              // A base with no named fields (`type T = (1, 2)`): bind by order.
              std::size_t pidx = 0;
              for (const auto& [pos, rep] : positional) {
                if (pidx < base_named.size()) {
                  overlay(base_named[pidx++], rep);
                } else {
                  overlay(std::to_string(pos), rep);
                }
              }
            } else if (!positional.empty()) {
              // A record-valued conditional may still be just the type's
              // positional shape when its parameter has no binding. Leave
              // the value unknown until the concrete walk can bind it.
              const bool only_shape
                  = !slot_names.empty() && std::all_of(positional.begin(), positional.end(), [](const auto& p) { return p.second.trivial.is_invalid(); });
              if (only_shape && in_template_body() && !lm->in_inline_frame() && current_text().starts_with("%")) {
                move_to_parent();
                return;
              }
              std::sort(positional.begin(), positional.end(), [](const auto& l, const auto& r) { return l.first < r.first; });
              const auto field_kind = [&](const std::string& f) { return merged->get_entry(bundle_path::of_string(f)).kind; };
              // An UNTYPED field could take any value, so no value is type-unique.
              const bool untyped
                  = std::any_of(base_named.begin(), base_named.end(), [&](const std::string& f) { return field_kind(f) == upass::Kind::unknown; });
              const auto src_of = [&](std::size_t pos) -> std::string {
                const auto it = st().tuple_slot_src.find(std::string(current_text()));
                if (it == st().tuple_slot_src.end()) {
                  return {};
                }
                const auto sit = it->second.find(std::to_string(pos));
                return sit == it->second.end() ? std::string{} : sit->second;
              };
              const auto value_kind = [&](const Bundle::Entry& e) {
                if (e.kind != upass::Kind::unknown) {
                  return e.kind;
                }
                if (e.trivial.is_string()) {
                  return upass::Kind::string;
                }
                if (e.trivial.is_bool()) {
                  return upass::Kind::boolean;
                }
                return e.trivial.is_integer() ? upass::Kind::integer : upass::Kind::unknown;
              };
              const auto fail = [&](const std::string& why) {
                livehd::diag::sink().emit(livehd::diag::Diagnostic{
                    .severity = livehd::diag::Severity::error,
                    .code = "tuple-unnamed-field",
                    .category = "name",
                    .pass = "upass.constprop",
                    .message = std::format("{} in the construction of `{}`: the value must be named (`field=value`)", why, nt),
                    .span = lm->current_span(),
                    .hint = "name the field, pass a variable whose name matches it, or give a value whose type "
                            "is unique among all the fields",
                });
                throw std::runtime_error("tuple-unnamed-field");
              };
              for (const auto& [pos, rep] : positional) {
                std::string target;
                if (const auto src = src_of(pos);
                    !src.empty() && !bound.contains(src) && std::find(base_named.begin(), base_named.end(), src) != base_named.end()) {
                  target = src;  // exception 2: a bare variable spelling a field
                } else if (base_named.size() == 1 && !bound.contains(base_named.front())) {
                  target = base_named.front();  // exception 1: a single field
                } else if (const auto k = value_kind(rep); k != upass::Kind::unknown && !untyped) {
                  std::size_t count = 0;  // exception 3: the value's type is unique among ALL the fields
                  for (const auto& f : base_named) {
                    if (field_kind(f) == k) {
                      target = f;
                      ++count;
                    }
                  }
                  if (count != 1 || bound.contains(target)) {
                    target.clear();
                  }
                }
                if (target.empty()) {
                  fail(base_named.size() == 1 ? "too many values" : "an unnamed value is ambiguous");
                }
                overlay(target, rep);
                bound.insert(target);
              }
            }
            st().set(lhs_text, merged);
            move_to_parent();
            return;
          }
        }
      }

      bool do_merge = false;
      // LHS named slots in canonical (alphabetical) order via top_levels().
      // Nested entries (`x.b`, `x.c`) collapse to one Top_level_entry by
      // construction, so no manual de-duplication is needed.
      std::vector<std::string> lhs_named_order;
      if (existing && existing.get() != rhs_bundle.get() && !existing->non_attr_entries().empty()) {
        bool lhs_has_unnamed = false;
        for (const auto& tl : existing->top_levels()) {
          if (tl.pos < 0) {
            lhs_named_order.emplace_back(tl.name);
          } else {
            lhs_has_unnamed = true;
            break;
          }
        }
        bool rhs_pure_positional = true;
        if (!lhs_has_unnamed && !lhs_named_order.empty()) {
          for (const auto& tl : rhs_bundle->top_levels()) {
            if (tl.pos < 0) {
              rhs_pure_positional = false;
              break;
            }
          }
        }
        do_merge = !lhs_has_unnamed && !lhs_named_order.empty() && rhs_pure_positional;
      }
      if (do_merge) {
        // RHS unnamed entries in numeric (canonical) order, walked by
        // looking them up at "0", "1", …
        auto merged = std::make_shared<Bundle>(std::string(lhs_text));
        // Start by copying LHS shape verbatim (incl. nil placeholders and
        // any nested sub-entries).
        for (const auto& [lhs_key, lhs_ep] : existing->non_attr_entries()) {
          merged->set(bundle_path::of_string(lhs_key), lhs_ep);
        }
        // Bind each RHS positional value to the next LHS named slot.
        size_t idx = 0;
        for (const auto& name : lhs_named_order) {
          auto pos_key = std::to_string(idx);
          if (!rhs_bundle->has_trivial(bundle_path::of_string(pos_key))) {
            break;
          }
          merged->set(bundle_path::of_string(name), rhs_bundle->get_trivial(bundle_path::of_string(pos_key)));
          ++idx;
        }
        // RHS positions beyond LHS shape append as unnamed slots after
        // the named ones — preserves "wider RHS appends new positions"
        // semantics, picking up where the named binding stopped.
        size_t append_pos = 0;
        for (;; ++append_pos) {
          auto pos_key = std::to_string(idx + append_pos);
          if (!rhs_bundle->has_trivial(bundle_path::of_string(pos_key))) {
            break;
          }
          merged->set(bundle_path::of_string(std::to_string(append_pos)), rhs_bundle->get_trivial(bundle_path::of_string(pos_key)));
        }
        st().set(lhs_text, merged);
      } else {
        st().set(lhs_text, rhs_bundle);
      }
      // Aliasing an inliner runtime-seed nil keeps the LHS a runtime placeholder
      // (not a genuine nil) — propagate the mark so the nil-operand check skips it.
      if (st().nil_seeded.contains(current_text())) {
        st().nil_seeded.insert(std::string(lhs_text));
      }
    } else if (st().has_trivial(current_text())) {
      // Scalar RHS (stored as trivial, not a bundle). Propagate the value so
      // subsequent uses of `lhs_text` resolve.
      const auto value = st().get_trivial(current_text());
      if (st().get_trivial(lhs_text).is_invalid()) {  // first VALUE write (a bake fact-only entry doesn't count)
        check_unsigned_positive_overflow(lhs_text, value);
      }
      store_trivial(lhs_text, value);
      // Propagate the inliner runtime-seed nil mark along the alias (see above).
      if (st().nil_seeded.contains(current_text())) {
        st().nil_seeded.insert(std::string(lhs_text));
      }
    } else if (st().has_trivial(lhs_text) && st().in_uncertain_scope()) {
      // A RUNTIME-rhs write inside an uncertain if-arm: the LHS can
      // no longer be claimed comptime-known. Setting nil makes readers see a
      // known-nil value (== short-circuits to nil; cassert nil discharges as
      // pass). Comptime writes get this via record_uncertain_modification, but
      // a runtime rhs never touched the varmap, so the stale pre-branch value
      // would otherwise leak through fold_ref/classify.
      st().set(lhs_text, Symbol_table::invalid_lconst);
    } else if (st().has_trivial(lhs_text) && st().is_enclosing_scope_var(lhs_text)) {
      // Loop / block accumulation — a CERTAIN nested block (an `if true {…}` or
      // a loop iteration) writing an ENCLOSING var with a runtime rhs. The
      // block body is copied verbatim (not SSA-versioned), so the stale
      // pre-block comptime value would leak: `if true { acc = acc + x }` reads
      // of acc fold to the pre-block constant, dropping the dependent store.
      // Unlike the uncertain case, acc HAS a definite runtime value (the
      // `acc = <ref>` store defines it), so CLEAR the stale trivial (empty
      // bundle → fold_ref returns nullopt, no scalar-value propagation) — reads
      // after the block emit the `acc` wire.
      st().set(lhs_text, std::make_shared<Bundle>(std::string(lhs_text)));
    } else if (st().has_trivial(lhs_text)) {
      // Straight-line same-scope redefinition by an unknown-RUNTIME ref (no
      // trivial, no bundle — an input port, an unfolded op temp, or an SSA
      // version name). "SSA versions them" is NOT sufficient to skip this: the
      // pre-branch carry-in `x = x___ssa_N` reassigns the BASE name (branch
      // writes/merges stay on base), and the base IS read inside the arms — a
      // stale declare-init trivial then feeds every in-arm RMW read
      // (`x#[0..=2] = x#[0..=2] | 1` folded its get_mask base to the init 0
      // and lowered the whole arm to the constant 1). The write REDEFINES the
      // name with a runtime value: kill the stale comptime trivial so reads
      // resolve to the wire.
      st().set(lhs_text, Symbol_table::invalid_lconst);
    }
  } else if (is_type(Lnast_ntype::Lnast_ntype_const)) {
    drop_copy_origin(lhs_text);
    Dlop v = current_pyrope_value();
    // Named-type skeleton materialization for a `nil` initializer.
    // `mut w:tn = nil` (tn = (a:u8=nil, b:string="")) should leave w carrying
    // tn's fields — the declaration COPIES the type, the nil overrides nothing.
    // Without this, the const path below stores only field "0"=nil, so a later
    // read of the declared-but-nil field `w.a` can't be told apart from a
    // genuine unknown-field error (and `w has 'a'` wrongly reports false). The
    // ref-RHS branch above already does this overlay for a tuple initializer;
    // here we handle the nil/default case. First write only (no value yet), bare
    // var, never over an enum-type base (an enum value is one entry, not the
    // table of entries).
    if (v.is_nil() && bundle_key::is_single_level(lhs_text) && st().get_trivial(lhs_text).is_invalid()) {
      if (const auto nt = decl_type_name_of(lhs_text); !nt.empty()) {
        auto existing = st().get_bundle(lhs_text);
        if (!existing || existing->non_attr_entries().empty()) {
          auto base = st().get_bundle(nt);
          if (base && !base->non_attr_entries().empty() && enum_identity_of(base) == nullptr) {
            auto merged = std::make_shared<Bundle>(std::string(lhs_text));
            for (const auto& [bk, bep] : base->non_attr_entries()) {
              merged->set(bundle_path::of_string(bk), bep);  // tn's default fields + per-field values
            }
            st().set(lhs_text, merged);
            move_to_parent();
            return;
          }
        }
      }
    }
    // Coerce a known-negative literal to its unsigned N-bit pattern
    // on the var's FIRST scalar write (the declaration's initializer), so
    // constprop's own folding of later reads sees the unsigned value. The
    // gate mirrors the attributes side: the value must sign-extend a KNOWN 1
    // past the declared width, and `!st().has_trivial` restricts it to the
    // first write so per-statement wrap/sat reassignments stay in control. An
    // UNKNOWN sign extension is the separate width-taking rule below.
    // Reinterpret a known-negative first-write literal to its
    // unsigned pattern via `v & max` (for uN, max is the N-bit all-ones mask).
    // No width/to_i. `is_negative()` is false for an unknown sign bit (`0sb?`),
    // which the width-taking fill below handles instead; a known-1 sign bit
    // (incl. interior-unknown patterns like `0sb1?01_?000`) is reinterpreted.
    if (const auto umax = decl_unsigned_max_of(lhs_text); !umax.is_invalid() && st().get_trivial(lhs_text).is_invalid() && v.is_negative()) {
      v = *v.and_op(umax);
    }
    // An UNKNOWN sign extension (`0sb?`, `0sb?1`) is the WIDTH-TAKING wildcard:
    // the `?` fills the destination's DECLARED width and stops there, so
    // `x:u48 = 0sb?` is exactly `x = 0ub` + 48 `?`. A variable with no declared
    // width (`mut z = 0sb?`) has no envelope to fill and stays the 1-bit signed
    // unknown it is written as. Unlike the known-negative reinterpret above this
    // fires on EVERY write, not just the first: an all-unknown value carries no
    // magnitude for a wrap/sat policy to clamp, so nothing is taken out from
    // under those.
    //
    // Without the fill the value keeps an unknown SIGN, which Dlop can only
    // bound conservatively (get_signed_bits() -> 65 for ANY sign-unknown value): every
    // net carrying an x-poison came out 65 bits wide, and a destination wider
    // than that read 0 above bit 64 instead of `?`.
    if (const auto umax = decl_unsigned_max_of(lhs_text); !umax.is_invalid() && !umax.has_unknowns() && v.is_integer()) {
      const int w = umax.get_payload_bits();  // uN's max is 2^N-1
      if (w > 0 && v.unknown_bit_test(w)) {
        v = *v.and_op(umax);
      }
    }
    if (st().get_trivial(lhs_text).is_invalid()) {
      check_unsigned_positive_overflow(lhs_text, v);
    }
    // Whole-var scalar (re)assignment replaces any prior tuple shape. A bare
    // `store_trivial` only writes field "0", so if `lhs_text` currently holds a
    // multi-field bundle (e.g. the match-local `t = (a=2,b=60)` released via the
    // synthesized `t = nil` after the match block) its other fields stay live and
    // `t` keeps reading as a tuple. Replace the bundle wholesale (st().set with a
    // bare-var key swaps the whole bundle) so `t == nil` sees nil. Bare-var LHS
    // only (no '.') — a field write like `t.0 = …` must keep the surrounding shape.
    if (bundle_key::is_single_level(lhs_text)) {  // backtick-aware: `` `a.b` `` is a bare var
      if (auto b = st().get_bundle(lhs_text); b && !b->is_empty() && !b->is_scalar()) {
        auto fresh = std::make_shared<Bundle>(std::string(lhs_text));
        fresh->set(v);
        st().set(lhs_text, fresh);
        move_to_parent();
        return;
      }
    }
    store_trivial(lhs_text, v);
  } else {
    // RHS is a compound expression (tuple_get, tuple_set, func_call, attr_get, attr_set, etc.)
    // Not yet handled by constprop.  Skip this assignment to avoid crashes.
    // TODO: Recursively process RHS expression and track the result.
  }

  move_to_parent();
}

void uPass_constprop::note_var_span(std::string_view var) {
  // Compiler temporaries (`___tN`) and the `%`/`$` internal namespaces carry no
  // user-visible declaration to point at.
  if (var.empty() || var[0] == '%' || var[0] == '$' || Lnast::is_tmp(var)) {
    return;
  }
  auto sp = lm->current_span();
  if (!sp.start_line) {
    return;  // no resolvable location here — a later touch may have one
  }
  var_spans_.try_emplace(std::string(var), std::move(sp));  // first resolvable touch wins
}

void uPass_constprop::process_declare() {
  // declare(ref(var), TYPE, const(mode), [value]). Record the declared
  // UNSIGNED width (uN, or int(max,min≥0)) so the var's first scalar write can
  // coerce a known-negative literal to its unsigned N-bit pattern (see the
  // const path of process_assign). Signed / none-typed decls are ignored.
  if (!move_to_child()) {
    return;
  }
  note_var_span(current_text());  // the declared var, at its declaration line
  // The runner's declare bake already wrote mode/type_name/decl
  // ranges onto the binding (declare_bare created it) — EXCEPT for a dotted
  // wire or mut leaf: its root may never have been declared, so the bake
  // drops the facts and no binding answers for the field. Retain these modes
  // so wire drivers and mutable defaults survive constant folding. The wire
  // fields also enumerate declarations for the unset-unused-field warning.
  if (const auto var = current_text(); !bundle_key::is_single_level(var) && var[0] != '%') {
    std::string path(var);
    if (move_to_sibling() && move_to_sibling() && is_type(Lnast_ntype::Lnast_ntype_const)) {
      if (current_text() == "wire") {
        declared_wire_fields_.insert(std::move(path));
      } else if (current_text() == "mut") {
        declared_mut_fields_.insert(std::move(path));
      }
    }
  }
  move_to_parent();
}

template <typename F>
void uPass_constprop::process_nary(F op) {
  move_to_child();
  auto var = current_text();
  move_to_sibling();
  Dlop r = current_prim_value();
  if (!is_numeric(r)) {
    move_to_parent();
    return;
  }
  while (move_to_sibling()) {
    auto operand = current_prim_value();
    if (!is_numeric(operand)) {
      move_to_parent();
      return;
    }
    op(r, operand);
  }
  move_to_parent();
  if (!r.is_invalid()) {
    store_trivial(var, r);
  }
}

template <typename F>
void uPass_constprop::process_binary(F op) {
  move_to_child();
  auto var = current_text();
  move_to_sibling();
  Dlop n1 = current_prim_value();
  move_to_sibling();
  Dlop n2 = current_prim_value();
  move_to_parent();
  if (!foldable(n1) || !foldable(n2)) {
    return;
  }
  Dlop r = op(n1, n2);
  if (!r.is_invalid()) {
    store_trivial(var, r);
  }
}

// Same shape as process_binary but does NOT pre-reject unknowns. Used for
// ops like lt/le/gt/ge whose Dlop implementations propagate unknowns to a
// 1-bit unknown result themselves — the constprop wrapper just hands the
// raw operands through.
template <typename F>
void uPass_constprop::process_binary_passthrough(F op) {
  move_to_child();
  auto var = current_text();
  move_to_sibling();
  Dlop n1 = current_prim_value();
  move_to_sibling();
  Dlop n2 = current_prim_value();
  move_to_parent();
  if (!is_numeric(n1) || !is_numeric(n2)) {
    return;
  }
  Dlop r = op(n1, n2);
  if (!r.is_invalid()) {
    store_trivial(var, r);
  }
}

template <typename F>
void uPass_constprop::process_unary(F op) {
  move_to_child();
  auto var = current_text();
  move_to_sibling();
  Dlop r = current_prim_value();
  move_to_parent();
  // Delegate to Dlop: only skip non-values (invalid/string). Unknown (`?`)
  // bits flow through — not_op et al. propagate them bit-precisely.
  if (!is_numeric(r)) {
    return;
  }
  op(r);
  if (!r.is_invalid()) {
    store_trivial(var, r);
  }
}

upass::Vote uPass_constprop::process_plus(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_nary(dst_name, src, [](Dlop& r, Dlop n) { r = r.add_op(n); }, /*report_nil=*/true);
}

upass::Vote uPass_constprop::process_minus(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_nary(dst_name, src, [](Dlop& r, Dlop n) { r = r.sub_op(n); }, /*report_nil=*/true);
}

upass::Vote uPass_constprop::process_mult(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  // mult_op grows the result width by the SUM of the operand widths. Dlop tracks
  // that width in an int16 64-bit-word count, so a product of two very wide
  // constants (e.g. `(1<<1100000) * (1<<1100000)`) overflows it to a negative
  // value -> reconstruct() converts that to a ~2^64 size -> Dlop::alloc spins
  // forever growing the pool (a >60s hang). Stay well under the overflow: when
  // the combined width would exceed kMaxFoldBits, leave `r` invalid so push_nary
  // skips the fold and keeps the Mult node structural (no comptime evaluation).
  // The bound is generous vs. any real constant fold (operands are tiny).
  constexpr long long kMaxFoldBits = 1 << 20;  // 1,048,576 bits, << the ~2.097M overflow
  return push_nary(
      dst_name, src,
      [](Dlop& r, Dlop n) {
        if (r.is_invalid()) {
          return;
        }
        if (static_cast<long long>(r.get_signed_bits()) + n.get_signed_bits() > kMaxFoldBits) {
          r = Dlop{};  // invalid -> store skipped, Mult kept structural
          return;
        }
        r = r.mult_op(n);
      },
      /*report_nil=*/true);
}

bool uPass_constprop::report_arith_nil(const Dlop& r) {
  // An arithmetic op that folds to a nil (Type::Nil) result is
  // an illegal/unsupported/degenerate operation on comptime operands (a nil
  // operand, an unsupported mix, a 0-width result, …). Report it and let the
  // template skip the store, so the garbage nil never propagates. The ABSTRACT
  // template-definition walk folds nil placeholders for unbound params, so it
  // is exempt — but a CONCRETE inline frame (params bound at a real call site,
  // lm->in_inline_frame()) is exactly where that deferred error must resurface,
  // so the exemption lifts there even though the body lnast is still a template.
  if (!r.is_nil() || (in_template_body() && !lm->in_inline_frame())) {
    return false;
  }
  livehd::diag::sink().emit(livehd::diag::Diagnostic{
      .severity = livehd::diag::Severity::error,
      .code = "nil-operation",
      .category = "type",
      .pass = "upass.constprop",
      .message = "illegal or unsupported operation: the result is nil",
      .span = lm->current_span(),
      .hint = "an operand is nil/uninitialized or the operation is undefined for these values",
  });
  return true;
}

bool uPass_constprop::report_nil_operand(upass::Src_span src) {
  // A nil operand reaching any operator other than `==`/`!=` is an
  // illegal use of nil: nil is the absence of a value (07-typesystem.md), valid
  // only as a direct-assignment RHS or inside an equality test. Reaching an
  // arithmetic/logic/shift/compare/reduce operator means an uninitialized or
  // illegal value flows into real computation → compile error (the op does not
  // fold). The ABSTRACT template-definition walk folds nil placeholders for
  // unbound params, so it is exempt; the real error resurfaces when the body is
  // realized at a CONCRETE call site (lm->in_inline_frame()), so the exemption
  // lifts there even though the body lnast is still flagged as a template.
  if (in_template_body() && !lm->in_inline_frame()) {
    return false;
  }
  for (const auto& o : src) {
    // Skip the inliner's synthesized `lhs = nil` runtime seeds: those nils are
    // placeholders for a runtime-valued call output (the body binds a real value
    // the ST can't fold), NOT a genuine illegal nil. They flow into ops legally;
    // tolg wires the real producer. A user's `const a = nil` is not seeded here.
    // EXCEPTION: a still-`uninitialized` scalar output seed (read in an op before
    // its first write) IS a genuine read-before-write — do not skip it.
    if (!o.name.empty() && st().nil_seeded.contains(o.name) && !st().uninitialized.contains(o.name)) {
      continue;
    }
    if (operand_value(o).is_nil()) {
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "nil-operand",
          .category = "type",
          .pass = "upass.constprop",
          .message = "nil used as an operand of a non-equality operation",
          .span = lm->current_span(),
          .hint = "nil is only valid in `==`/`!=` or a direct assignment; it cannot feed an arithmetic/logic/shift/compare/reduce "
                  "operator",
      });
      return true;
    }
  }
  return false;
}

upass::Vote uPass_constprop::process_div(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  // Division by a comptime-known zero is an illegal operation: Dlop::div_op
  // yields nil, and a nil reaching a constprop output must be REPORTED, not
  // silently folded (`1/0` otherwise compares ==0 AND ==1). Emit a clean
  // compile error rather than storing the nil.
  // Verilog defines `x / 0` as X (Icarus: all-x), and Dlop::div_op folds it
  // to unknown(): a Verilog-origin unit keeps that meaning instead of being
  // rejected (the Verilog -> Pyrope trip of a design whose divisor folded to
  // 0 failed here; random Pyrope fuzz, 2026-10-09).
  const bool verilog_x = lm && lm->get_lnast() && lm->get_lnast()->is_verilog_origin();
  if (verilog_x) {
    for (size_t i = 1; i < src.size(); ++i) {
      if (const Dlop d = operand_value(src[i]); d.is_integer() && !d.has_unknowns() && d.is_known_zero()) {
        store_trivial(dst_name, *Dlop::unknown());  // X whatever the dividend is
        return classify_vote();
      }
    }
  }
  for (size_t i = 1; i < src.size() && !verilog_x; ++i) {
    const Dlop d = operand_value(src[i]);
    if (d.is_integer() && !d.has_unknowns() && d.is_known_zero()) {
      // park it when this is an operand sub-expression — an
      // enclosing `and`/`or` may prove it is never evaluated. end_run reports
      // whatever is left.
      defer_or_emit_illegal(dst_name, livehd::diag::Diagnostic{
                                          .severity = livehd::diag::Severity::error,
                                          .code = "div-by-zero",
                                          .category = "type",
                                          .pass = "upass.constprop",
                                          .message = "division by zero is an illegal operation (the result is nil)",
                                          .span = lm->current_span(),
                                          .hint = "guard the divisor so it is non-zero at compile time",
                                      });
      return classify_vote();  // do not fold/store the nil
    }
  }
  return push_nary(dst_name, src, [](Dlop& r, Dlop n) { r = r.div_op(n); }, /*report_nil=*/true);
}

upass::Vote uPass_constprop::process_bit_and(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_nary(dst_name, src, [](Dlop& r, Dlop n) { r = r.and_op(n); });
}

upass::Vote uPass_constprop::process_bit_or(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_nary(dst_name, src, [](Dlop& r, Dlop n) { r = r.or_op(n); });
}

upass::Vote uPass_constprop::process_bit_not(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  // The typed form bit_not(x, N) (user ruling 26, an unsigned-typed operand)
  // flips only the low N bits; the plain form is -x - 1.
  int bits = 0;
  if (src.size() > 1) {
    const Dlop n = operand_value(src[1]);
    if (!n.is_integer() || n.has_unknowns() || !n.is_just_i64() || n.to_just_i64() <= 0 || n.to_just_i64() > std::numeric_limits<int>::max()) {
      return classify_vote();
    }
    bits = static_cast<int>(n.to_just_i64());
  }
  return push_unary(dst_name, src, [bits](Dlop& r) {
    r = r.not_op();
    if (bits > 0) {
      r = r.get_mask_op_opt(0, bits);
    }
  });
}

upass::Vote uPass_constprop::process_bit_xor(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_nary(dst_name, src, [](Dlop& r, Dlop n) { r = r.xor_op(n); });
}

upass::Vote uPass_constprop::process_mod(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  // Modulo by a comptime-known zero is illegal for the same reason as division:
  // Dlop::rem_op yields nil, and a nil reaching a constprop output must be
  // REPORTED, not silently folded. Mirror process_div's guard.
  // A Verilog-origin unit keeps Verilog's `x % 0` == X (see process_div).
  const bool verilog_x = lm && lm->get_lnast() && lm->get_lnast()->is_verilog_origin();
  if (verilog_x) {
    for (size_t i = 1; i < src.size(); ++i) {
      if (const Dlop d = operand_value(src[i]); d.is_integer() && !d.has_unknowns() && d.is_known_zero()) {
        store_trivial(dst_name, *Dlop::unknown());  // X whatever the dividend is
        return classify_vote();
      }
    }
  }
  for (size_t i = 1; i < src.size() && !verilog_x; ++i) {
    const Dlop d = operand_value(src[i]);
    if (d.is_integer() && !d.has_unknowns() && d.is_known_zero()) {
      defer_or_emit_illegal(dst_name, livehd::diag::Diagnostic{
                                          .severity = livehd::diag::Severity::error,
                                          .code = "mod-by-zero",
                                          .category = "type",
                                          .pass = "upass.constprop",
                                          .message = "modulo by zero is an illegal operation (the result is nil)",
                                          .span = lm->current_span(),
                                          .hint = "guard the divisor so it is non-zero at compile time",
                                      });
      return classify_vote();  // do not fold/store the nil
    }
  }
  return push_binary_passthrough(dst_name, src, [](Dlop n1, Dlop n2) -> Dlop { return *n1.rem_op(n2); }, /*report_nil=*/true);
}

upass::Vote uPass_constprop::process_shl(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  propagate_poison(dst_name, src);  // This hook bypasses the push_* templates
  // A negative shift amount would hard-assert in Dlop::shln (src2 >= 0), so
  // leave the shl unresolved instead of folding. The diagnostic lives in
  // upass.bitwidth (negative-shift), which sees the amount's derived range —
  // catching constants and possibly-negative runtime amounts alike.
  (void)dst;
  if (dst_name.empty() || src.size() < 2) {
    return classify_vote();
  }
  if (report_nil_operand(src)) {  // nil shift operand is illegal (07-typesystem.md)
    return classify_vote();
  }
  if (has_runtime_seed_operand(src)) {
    return keep_runtime_seed(dst_name);  // runtime comb result → keep structural, do not fold to nil
  }
  const std::string var{dst_name};
  Dlop n1 = operand_value(src[0]);
  if (!is_numeric(n1)) {
    return classify_vote();
  }
  // `a << (b0, b1, …)` one-hot construction (04-variables.md §<<): OR together
  // `a << bi` for every tuple element. A 1-tuple `(b,)` folds the same as the
  // scalar `b` via the path below, so only the MULTI-entry positional bundle
  // needs this branch (keying off entry count avoids the (0,)-is-scalar-shaped
  // ambiguity). `>>`/sra is intentionally NOT given this treatment.
  {
    std::shared_ptr<const Bundle> rb = src[1].name.empty() ? src[1].bundle : st().get_bundle(std::string(src[1].name));
    if (rb && rb->named_top_count() == 0 && rb->non_attr_entries().size() > 1) {
      Dlop acc = *Dlop::create_integer(0);
      bool ok = true;
      for (const auto& kv : rb->non_attr_entries()) {
        const Dlop& bit = kv.second.trivial;
        if (!bit.is_integer() || bit.has_unknowns() || bit.is_negative()) {
          ok = false;
          break;
        }
        acc = *acc.or_op(*n1.shl_op(bit));
      }
      if (ok) {
        store_trivial(var, acc);
      }
      return classify_vote();  // tuple RHS handled (folded, or left unresolved on an unknown bit)
    }
  }
  Dlop n2 = operand_value(src[1]);
  if (!is_numeric(n2)) {
    return classify_vote();
  }
  if (n2.is_integer() && n2.is_negative()) {
    return classify_vote();  // invalid (negative) shift — do not fold
  }
  Dlop r = *n1.shl_op(n2);
  if (!r.is_invalid()) {
    store_trivial(var, r);
  }
  return classify_vote();
}

upass::Vote uPass_constprop::process_sra(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  propagate_poison(dst_name, src);  // This hook bypasses the push_* templates
  // Same negative-amount rule as process_shl: leave the sra unresolved
  // instead of folding (Dlop::shrn hard-asserts on src2 < 0); the
  // negative-shift diagnostic lives in upass.bitwidth. A nil operand
  // (payload-less Dlop) likewise stays unresolved instead of asserting.
  (void)dst;
  if (dst_name.empty() || src.size() < 2) {
    return classify_vote();
  }
  if (report_nil_operand(src)) {  // nil shift operand is illegal (07-typesystem.md)
    return classify_vote();
  }
  if (has_runtime_seed_operand(src)) {
    return keep_runtime_seed(dst_name);  // runtime comb result → keep structural, do not fold to nil
  }
  const std::string var{dst_name};
  Dlop n1 = operand_value(src[0]);
  Dlop n2 = operand_value(src[1]);
  if (!is_numeric(n1) || !is_numeric(n2)) {
    return classify_vote();
  }
  if (n2.is_integer() && n2.is_negative()) {
    return classify_vote();
  }
  Dlop r = *n1.sra_op(n2);
  if (!r.is_invalid()) {
    store_trivial(var, r);
  }
  return classify_vote();
}

upass::Vote uPass_constprop::process_log_and(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  // Pyrope's type rule: `and` operands must already be bool — with bool
  // operands, bitwise AND equals logical AND; Dlop handles unknowns. A nil
  // operand is NOT an error here (nil_operand_error=false): `and`/`or` are the
  // cassert/attribute-discharge combinators (`cassert(x.[debug] and …)` over an
  // unset/deferred attr), so nil propagates (keeps) for the verifier to resolve.
  (void)dst;
  // Short-circuit (02-basics.md, "Evaluation order"): a decisive operand
  // settles the result and the operands after it are NOT evaluated, so an
  // illegal comptime op parked in them is discharged rather than reported.
  if (short_circuit_logical(dst_name, src, /*is_and=*/true)) {
    return classify_vote();
  }
  // Bool operands keep the Boolean tag through Dlop::and_op (0/1 bitwise == logical).
  return push_nary_passthrough(dst_name, src, [](Dlop n1, Dlop n2) -> Dlop { return *n1.and_op(n2); });
}

upass::Vote uPass_constprop::process_log_or(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  if (short_circuit_logical(dst_name, src, /*is_and=*/false)) {  // short-circuit, see process_log_and
    return classify_vote();
  }
  return push_nary_passthrough(dst_name, src, [](Dlop n1, Dlop n2) -> Dlop { return *n1.or_op(n2); });
}

upass::Vote uPass_constprop::process_log_not(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  // `not` operand must be bool: Dlop::lnot_op is the LOGICAL not (`x == false`,
  // the same EQ(x, 0) tolg lowers it to), never the bitwise not_op. nil stays
  // nil (the cassert escape hatch for unset attrs), so a nil operand is NOT an
  // error (nil_operand_error=false) — it propagates for the verifier.
  (void)dst;
  return push_unary(
      dst_name, src,
      [](Dlop& r) {
        if (r.is_nil()) {
          return;
        }
        r = *r.lnot_op();
      },
      /*nil_operand_error=*/false);
}

// Bundle-aware equality. Returns nullopt when constprop can't decide
// (unknown entries, attribute round-trip artefacts). Otherwise true/false.
//
// Pyrope tuple equality is order-insensitive on names: `(x=1,d=4) ==
// (d=4,x=1)` is true, since both bundles carry the same {name → value}
// mapping. After the bundle_sorted refactor, Bundle storage is already
// in canonical order (attributes → named alphabetical → unnamed by
// index), so name matching is direct and position matching falls out of
// the unnamed-by-index ordering. Nested paths (`b.c`) walk by exact key.
// A NAMED tuple never compares equal to an UNNAMED (positional) one even
// when the values line up — `(x=1,y=2) != (1,2)` — because their keys
// differ (named vs "0"/"1"); see tuple_simple5 / tuple_doc2. Canonical key
// shape detection:
//   - "__attr"          → attribute (covered by Bundle::is_attribute)
//   - "0", "1", …       → unnamed (first char is a digit)
//   - anything else     → named (bare name)

// Bundle == result is *three-valued*:
//   - std::nullopt        → can't decide (operand has unknowns)
//   - Dlop{create_bool}  → true / false (definite shape+value verdict)
//
// Tuple equality is purely structural value comparison: attributes
// (declared mut/const, type tags, user-set decorations) are NOT compared.
// `non_attr_entries()` already strips attribute keys from both sides, so
// only data fields participate. When both operands have concrete
// (no-unknowns) values at the same key and those values differ, the
// result is concrete `false` — there is no "nil-as-pass" softening for
// named-key mismatches. (Earlier versions returned nil so that
// `cassert m1 == t` would discharge as pass when m1 and t shared keys
// but values diverged; that masked real comparison failures and broke
// `match`/`case` folding because the resulting nil cond marked downstream
// arms as uncertain.)
static std::optional<Dlop> compare_bundles_eq(const std::shared_ptr<Bundle const>& a, const std::shared_ptr<Bundle const>& b,
                                              const livehd::diag::Span& span = {}) {
  // Walks `src` and inspects each entry in `other`. Returns:
  //   - 'f' definite false (key missing on the other side, or concrete
  //          values mismatch at a shared key)
  //   - 't' all entries matched concretely
  //   - '?' undecidable (invalid scalar, or eq returned unknowns)
  auto walk = [&span](const std::shared_ptr<Bundle const>& src, const std::shared_ptr<Bundle const>& other) -> char {
    char worst = 't';
    for (const auto& [k, ep] : src->non_attr_entries()) {
      if (ep.trivial.is_invalid()) {
        // Both sides agreeing a slot is undefined (e.g. the value-less
        // `mut c:u24` field of a payload type) is a match on that key, not
        // an undecidable — payload-enum compares would otherwise never fold.
        if (other->has_trivial(bundle_path::of_string(k)) && other->get_trivial(bundle_path::of_string(k)).is_invalid()) {
          continue;
        }
        worst = '?';
        continue;
      }
      if (!other->has_trivial(bundle_path::of_string(k))) {
        return 'f';
      }
      const Dlop& ov = other->get_trivial(bundle_path::of_string(k));
      if (ov.is_invalid()) {
        worst = '?';
        continue;
      }
      if (ov.same_repr(ep.trivial)) {
        continue;
      }
      // Pyrope forbids MIXING TYPES across a comparison (like `bool + int`):
      // comparing a KNOWN `bool` to a known non-bool (or string vs number) is a
      // COMPILE ERROR, not an implicit convert — write it explicitly, e.g.
      // `(x != 0) == b`. Gated on both-known + non-nil (nil = `x == nil` idiom;
      // an unknown cross-type compare falls through to eq_op's tri-state).
      if (!ov.is_nil() && !ep.trivial.is_nil() && !ov.has_unknowns() && !ep.trivial.has_unknowns()
          && (ov.is_bool() != ep.trivial.is_bool() || ov.is_string() != ep.trivial.is_string())) {
        upass::error(span, "uPass_constprop: comparison mixes types (bool vs int/string) — convert explicitly, e.g. `(x != 0) == b`\n");
      }
      const Dlop eq = *ov.eq_op(ep.trivial);
      if (eq.is_known_true()) {
        continue;
      }
      if (eq.is_known_false()) {
        return 'f';  // concrete value mismatch — definite inequality
      }
      worst = '?';
    }
    return worst;
  };

  const char ab = walk(a, b);
  if (ab == 'f') {
    return *Dlop::create_bool(false);
  }
  if (ab == '?') {
    return std::nullopt;
  }
  const char ba = walk(b, a);
  if (ba == 'f') {
    return *Dlop::create_bool(false);
  }
  if (ba == '?') {
    return std::nullopt;
  }
  return *Dlop::create_bool(true);
}

// Structural-only `a does b` check.
//
// `a does b` succeeds when a's tuple shape covers every non-attribute
// first-level entry in b:
//   - For every NAMED field in b (bare name), a must have any first-level
//     key with the same `name` — position is irrelevant. So
//     `(a=1,b=0) does (b=2,a=0)` is true even though `a` and `b` swap
//     positions on the two sides.
//   - For every UNNAMED entry in b (key starts with a digit, like `1`), a
//     must have an UNNAMED entry at the same position. A named slot at
//     that position does *not* satisfy the unnamed requirement, so
//     `(a=3) does (1)` is false (b has unnamed pos 0, a has only a named
//     field).
//
// Values are not compared here — this is the structural half of `does`.
// Bundle keys may be hierarchical (e.g. `foo.bar`); we look at the first
// level only, which is enough for the flat-tuple cases the comptime
// tests exercise. Nested-tuple structural matching can be added later.
static bool structural_does(const std::shared_ptr<Bundle const>& a, const std::shared_ptr<Bundle const>& b) {
  // Per top-level segment of b: a must have a matching top-level entry of
  // the same kind. top_levels() collapses nested keys (`foo.x`/`foo.y`)
  // into one entry, so each is checked once.
  // Per-field kind (07-typesystem.md): a string-typed field is NOT a superset
  // of an int-valued field of the same name. Derive a leaf's kind from its
  // typed Entry, falling back to the collapsed scalar's representation.
  auto leaf_kind = [](const std::shared_ptr<Bundle const>& bnd, std::string_view name, const Dlop& scalar) -> upass::Kind {
    const auto k = bnd->get_entry(bundle_path::of_string(name)).kind;
    if (k != upass::Kind::unknown) {
      return k;
    }
    if (!scalar.is_invalid() && !scalar.is_nil()) {
      if (scalar.is_string()) {
        return upass::Kind::string;
      }
      if (scalar.is_bool()) {
        return upass::Kind::boolean;
      }
      if (scalar.is_integer()) {
        return upass::Kind::integer;
      }
    }
    return upass::Kind::unknown;
  };
  for (const auto& tb : b->top_levels()) {
    if (tb.pos < 0) {
      if (!a->has_top_named(tb.name)) {
        return false;
      }
      const auto bk = leaf_kind(b, tb.name, tb.scalar);
      const auto ak = leaf_kind(a, tb.name, a->get_trivial(bundle_path::of_string(tb.name)));
      if (ak != upass::Kind::unknown && bk != upass::Kind::unknown && ak != bk) {
        return false;  // same-named field of an incompatible kind — not a superset
      }
    } else {
      if (!a->has_top_unnamed(tb.pos)) {
        return false;
      }
    }
  }
  return true;
}

// process_eq / process_ne with bundle awareness. Falls back to the scalar
// process_binary path when neither operand is a tracked bundle, so plain
// integer compares are unchanged.
//
// Result handling is tri-state to support unknowns (`0sb?` literals): the
// final stored value is `Dlop::create_bool(true)` for known-true (negated for
// ne), the matching `Dlop::create_bool(false)`, or a 1-bit unknown when the
// comparison itself is undecidable. Storing the 1-bit unknown lets a downstream
// `(v != 0) == 0sb?` cassert fold via Lconst::eq_op's structural-identity
// short-circuit.
template <bool Negate>
upass::Vote uPass_constprop::process_eq_ne_impl(std::string_view dst_name, upass::Src_span srcs) {
  // Resolve an operand to a bundle, a known scalar, or an invalid scalar:
  //   - bundle: a tracked tuple (multi-entry or non-scalar wrapper)
  //   - scalar: a known Dlop (default is invalid; never zero)
  // (Reading an undeclared/out-of-scope name is a prp2lnast compile error —
  // check_undefined_reads — so no undeclared-reads-as-nil folding here.)
  struct Operand {
    std::shared_ptr<Bundle const> bundle;
    Dlop scalar;
  };
  // True when THIS unit still has an unresolved import this round: an empty
  // bundle is then ambiguous (genuine empty tuple vs deferred import-dependent
  // value), so resolve() leaves it an invalid scalar (compare stays unknown,
  // deferred) instead of folding it as `()`. Mirrors harvest_pub_values' skip.
  const auto current_unit = std::string(lm->get_top_module_name());
  bool unit_import_pending = false;
  for (const auto& p : pending_imports_) {
    if (p.unit == current_unit) {
      unit_import_pending = true;
      break;
    }
  }
  auto resolve = [this, unit_import_pending](const upass::Operand& in) -> Operand {
    Operand o;
    if (!in.name.empty()) {
      const auto name = in.name;
      // cross-pass folds (wrap/sat narrowing, attr-get results, `is`)
      // land on the table now — no seam read.
      auto b = st().get_bundle(name);
      if (b && !b->is_scalar()) {
        o.bundle = b;
      } else if (b && b->is_scalar()) {
        // Single-entry bundle: flatten via Bundle::lone_trivial()
        // which returns the lone non-attr entry's value regardless of key
        // depth. Symbol_table::has_trivial keys by field "0" which fails to
        // match nested named keys like `first.second`, so for a tuple-of-
        // tuple-of-… single-entry bundle we'd otherwise miss the scalar
        // (`cassert x == 3` where `x = (first=(second=3))`).
        auto v = b->lone_trivial();
        if (!v.is_invalid()) {
          o.scalar = v;
        } else if (b->non_attr_entries().empty() && !unit_import_pending && b->get_value_kind() == upass::Kind::tuple) {
          // An EMPTY bundle is the empty tuple, NOT a scalar (Bundle::is_scalar
          // is true for size<=1, so a 0-entry tuple lands in this is_scalar
          // arm). Keep it as a bundle so compare_bundles_eq decides by shape:
          // `() == ()` is true, `() == (x)` / `[] == [3,4]` is false. Without
          // this it resolves to an invalid scalar and the compare stays unknown
          // (a `cassert([] != [3,4])` would silently never discharge).
          //
          // value_kind == tuple — POSITIVE evidence the name really holds an
          // aggregate: a `[]`/`()` type slot on its declare (upass_runner's
          // declare bake) or a tuple literal / `++` concat (typecheck's
          // process_tuple_add / process_tuple_concat).
          //
          // A RUNTIME scalar that merely lacks a recorded data leaf has the SAME
          // zero-data-leaf shape and must NOT fold. Two ways that happens:
          //   - a mode-less temp: `%t = io.fl`, a 1-bit packed-struct leaf (the
          //     bitwidth pass skips a dotted-name store — see upass_bitwidth
          //     write_bw's `.`-guard — so the leaf, and any copy, record no bw
          //     entry);
          //   - an UNTYPED declared var: `mut c = ack`, whose prim_type_none type
          //     slot bakes no "0" leaf either (upass_runner: has_entry_facts
          //     ignores mode), yet DOES carry a decl mode.
          // This guard used to be `get_mode() != unknown`, which answers "was this
          // name declared?", not "is this a tuple" — so it caught only the first
          // case and every untyped declared var still folded as `()`: `mut c = ack;
          // if c != 0 {x} else {y}` silently collapsed to `x` (and `c1 == c2` on two
          // distinct runtime signals folded TRUE, as `() == ()`), emitting wrong
          // hardware with no diagnostic. Both cases now stay an invalid scalar, so
          // the compare stays runtime.
          //
          // BUT only when THIS unit has no pending import: an empty bundle is
          // ALSO how a value that depends on a not-yet-resolved import looks on
          // a deferred round (e.g. `top_val = m.mid_val + 1` with `m` an
          // unresolved import) — folding it as the empty tuple would discharge
          // `cassert(top_val == 22)` as a concrete FALSE and hard-error before
          // the kernel can retry. Staying an invalid scalar keeps the compare
          // unknown (deferred); the converged round (import resolved, value now
          // a real scalar, no pending import) folds it correctly.
          o.bundle = b;
        }
      } else if (st().has_trivial(name)) {
        o.scalar = st().get_trivial(name);
      }
      // else: no concrete value yet — leave scalar invalid.
    } else {
      o.scalar = in.bundle ? in.bundle->lone_trivial() : Dlop();
    }
    return o;
  };

  if (dst_name.empty() || srcs.size() < 2) {
    return classify_vote();
  }
  // 1i comb-inliner: a runtime comb result (an inliner nil-seed) feeding `==`/
  // `!=` has no comptime value — keep the compare structural so tolg lowers it
  // to hardware, instead of folding it to a nil result (which then surfaces as a
  // nil-condition error in `if one(a) == 5 { … }`). Mark the result a runtime
  // placeholder too. A genuine nil value is not seeded and still folds below.
  if (has_runtime_seed_operand(srcs)) {
    return keep_runtime_seed(dst_name);
  }
  const std::string var{dst_name};

  // Enum equality (03-bundle.md "Hierarchical enumerates"): when BOTH operands
  // are enum VALUES, compare bare bit-encodings. A hierarchical parent equals
  // any descendant in its subtree — the parent's bits are a prefix of the
  // child's (`Animal.bird == Animal.bird.parrot`). Leaves/siblings and
  // ordinal/payload enums (never parents) keep EXACT equality, so this never
  // widens flat-enum equality; only the parent-vs-descendant case is new.
  {
    auto raw = [this](const upass::Operand& in) -> std::shared_ptr<Bundle const> { return in.name.empty() ? in.bundle : st().get_bundle(in.name); };
    const auto ea = raw(srcs[0]);
    const auto eb = raw(srcs[1]);
    if (enum_identity_of(ea) != nullptr && enum_identity_of(eb) != nullptr) {
      const Dlop av = enum_scalar_of(ea);
      const Dlop bv = enum_scalar_of(eb);
      if (av.is_integer() && bv.is_integer() && !av.has_unknowns() && !bv.has_unknowns()) {
        auto subset = [](const Dlop& x, const Dlop& y) { return x.and_op(y)->same_repr(x); };  // x ⊆ y
        const bool equal = av.same_repr(bv) || (enum_is_parent(ea) && subset(av, bv)) || (enum_is_parent(eb) && subset(bv, av));
        store_trivial(var, *Dlop::create_bool(Negate ? !equal : equal));
        return classify_vote();
      }
    }
  }

  Operand a = resolve(srcs[0]);
  Operand b = resolve(srcs[1]);

  // Equality is a value comparison, not representation identity. Even two
  // aliases of the same unknown pattern produce an unknown boolean.
  auto has_unknown = [](const Operand& value) {
    if (!value.bundle) {
      return !value.scalar.is_invalid() && value.scalar.has_unknowns();
    }
    for (const auto& [key, entry] : value.bundle->non_attr_entries()) {
      (void)key;
      if (!entry.trivial.is_invalid() && entry.trivial.has_unknowns()) {
        return true;
      }
    }
    return false;
  };
  if (has_unknown(a) || has_unknown(b)) {
    store_trivial(var, *Dlop::unknown_bool());
    return classify_vote();
  }

  // A known nil has the same equality semantics whether it came from a
  // literal, a variable, or an unset attribute. Runtime placeholders were
  // handled above; treating a named nil as indeterminate silently discharged
  // contradictory assertions such as `z == 5` and `z == 6`.
  const bool a_nil = !a.bundle && !a.scalar.is_invalid() && a.scalar.is_nil();
  const bool b_nil = !b.bundle && !b.scalar.is_invalid() && b.scalar.is_nil();
  if ((a_nil && (b.bundle || !b.scalar.is_invalid())) || (b_nil && (a.bundle || !a.scalar.is_invalid()))) {
    store_trivial(var, *Dlop::create_bool(Negate ? a_nil != b_nil : a_nil == b_nil));
    return classify_vote();
  }

  // Three outcomes the rest of the pass cares about: known-true, known-false,
  // or a 1-bit unknown. Bundles only produce known true/false; the scalar
  // path may produce unknowns when an operand has them.
  std::optional<Dlop> result;
  // Mixed bundle-vs-scalar: a multi-entry tuple can never structurally
  // equal a scalar, but a 1-entry tuple `(v,)` is equivalent to its scalar
  // `v`. Without this case `(1,2) != (1,)` (where Symbol_table::set wraps
  // the 1-tuple as a scalar at position 0) hits neither the bundle-eq
  // nor scalar-eq paths and stays unfolded.
  auto bundle_count_non_attr = [](const std::shared_ptr<Bundle const>& bnd) { return static_cast<int>(bnd->non_attr_entries().size()); };
  if (a.bundle && b.bundle) {
    // Same bundle object (whole-bundle alias, e.g. `mut y:Color = Color.Red`)
    // is equal by identity — even when entries carry undefined slots.
    if (a.bundle.get() == b.bundle.get()) {
      store_trivial(var, *Dlop::create_bool(!Negate));
      return classify_vote();
    }
    if (auto eq = compare_bundles_eq(a.bundle, b.bundle, lm->current_span()); eq.has_value()) {
      // Tri-state: nil propagates verbatim (the
      // structural-match-with-value-mismatch case discharges as pass via
      // cassert); concrete bool flips for Negate.
      if (eq->is_nil()) {
        result = *eq;
      } else if (eq->is_known_true()) {
        result = *Dlop::create_bool(!Negate);
      } else {
        result = *Dlop::create_bool(Negate);
      }
    }
  } else if (a.bundle && !b.scalar.is_invalid() && bundle_count_non_attr(a.bundle) != 1) {
    // A 0-entry (empty) or multi-entry tuple never structurally equals a lone
    // scalar; only a 1-entry tuple `(v,)` does (and it resolves to its scalar
    // above, so a.bundle is never a 1-tuple here). `!= 1` folds both ends.
    result = *Dlop::create_bool(Negate);
  } else if (b.bundle && !a.scalar.is_invalid() && bundle_count_non_attr(b.bundle) != 1) {
    result = *Dlop::create_bool(Negate);
  } else if (!a.bundle && !b.bundle && !a.scalar.is_invalid() && !b.scalar.is_invalid()) {
    // Pyrope forbids MIXING TYPES across a comparison: a known `bool` vs a known
    // int/string is a COMPILE ERROR — write the conversion explicitly (a bare
    // `true == foo#[0]` compares a boolean to `int(min=0,max=1)`). Gated on
    // both-known + non-nil so the `x == nil` idiom and unknown bit-pattern
    // compares (`(v!=0) == 0sb?`, handled by same_bits_ignore_type below) still
    // fold. Mirrors the tuple-path check in compare_bundles_eq.
    if (!a.scalar.is_nil() && !b.scalar.is_nil() && !a.scalar.has_unknowns() && !b.scalar.has_unknowns()
        && (a.scalar.is_bool() != b.scalar.is_bool() || a.scalar.is_string() != b.scalar.is_string())) {
      const std::string_view suggest = Negate ? "==" : "!=";
      livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                         .code = "compare-type-mismatch",
                                                         .category = "type",
                                                         .pass = "upass.constprop",
                                                         .message = "comparison mixes a bool with an int/string — types must match (no implicit convert)",
                                                         .span = lm->current_span(),
                                                         .hint = std::format("compare the integer side to zero to get a bool, e.g. `expr {} 0`", suggest)});
      throw std::runtime_error("comparison mixes a bool with an int/string");
    }
    // Unknowns were handled above. Identical known representations compare
    // equal; other known values use the numeric/string equality operation.
    if (a.scalar.same_repr(b.scalar)) {
      result = *Dlop::create_bool(!Negate);
    } else if (same_bits_ignore_type(a.scalar, b.scalar)) {
      // Type-agnostic structural identity (same bit pattern, differing Pyrope
      // type). NOTE: a strict "mixing types in a comparison is a compile error"
      // rule belongs here for the SCALAR path too, but enforcing it currently
      // breaks bit_select/bitreduce/cellmap_comb, which intentionally compare
      // bool-vs-int (and mix bool/int inside `^`/`|`), so the strict scalar +
      // all-operator typecheck is a separate pass. The mixed-type error IS
      // enforced for TUPLE comparisons (see the bundle `walk` above).
      result = *Dlop::create_bool(!Negate);
    } else {
      // Same type (both int / both string), or one side unknown: fold via eq_op.
      const Dlop eq = *a.scalar.eq_op(b.scalar);
      if (eq.is_known_true()) {
        result = *Dlop::create_bool(!Negate);
      } else if (eq.is_known_false()) {
        result = *Dlop::create_bool(Negate);
      } else if (eq.has_unknowns()) {
        result = eq;
      }
    }
  }

  if (result.has_value()) {
    store_trivial(var, *result);
  }
  return classify_vote();
}

upass::Vote uPass_constprop::process_ne(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  propagate_poison(dst_name, src);  // This hook bypasses the push_* templates
  (void)dst;
  return process_eq_ne_impl<true>(dst_name, src);
}
upass::Vote uPass_constprop::process_eq(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  propagate_poison(dst_name, src);  // This hook bypasses the push_* templates
  (void)dst;
  return process_eq_ne_impl<false>(dst_name, src);
}

upass::Vote uPass_constprop::process_lt(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_binary_compare(dst_name, src, [](Dlop x, Dlop y) -> Dlop { return *x.lt_op(y); });
}
upass::Vote uPass_constprop::process_le(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_binary_compare(dst_name, src, [](Dlop x, Dlop y) -> Dlop { return *x.le_op(y); });
}
upass::Vote uPass_constprop::process_gt(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_binary_compare(dst_name, src, [](Dlop x, Dlop y) -> Dlop { return *x.gt_op(y); });
}

upass::Vote uPass_constprop::process_ge(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_binary_compare(dst_name, src, [](Dlop x, Dlop y) -> Dlop { return *x.ge_op(y); });
}

void uPass_constprop::process_if() {
  // Observe the condition so the symbol table is populated before the runner
  // queries try_fold_ref(). The runner's process_if (Slice 7) performs the
  // actual dead-branch elimination based on the folded condition value.
  //
  // Two if shapes flow through here (see runner's process_if for the
  // structural distinction):
  //   * Scoped form  — (cond, stmts, [cond, stmts]…, [stmts]). Walked
  //     here as alternating cond/stmts pairs.
  //   * Flat form    — (cond, stmt, [stmt]…). Lowered from
  //     `s when c` / `s unless c`. when/unless conditions are required
  //     to be comptime-known: there is no codegen lowering for an
  //     unresolved gate, so a non-folded cond is reported as a build
  //     error by the verifier downstream. Constprop only needs to peek
  //     at the cond here; the runner handles drop / splice based on the
  //     folded value.
  if (!move_to_child()) {
    return;
  }

  while (true) {
    if (is_type(Lnast_ntype::Lnast_ntype_stmts)) {
      break;  // bare else-stmts: no condition
    }
    if (is_type(Lnast_ntype::Lnast_ntype_ref) || is_type(Lnast_ntype::Lnast_ntype_const)) {
      [[maybe_unused]] const auto cond_val = current_prim_value();
    }
    if (!move_to_sibling()) {
      break;
    }
    if (!move_to_sibling()) {
      break;
    }
  }

  move_to_parent();
}
// Block scope push/pop is RUNNER-owned now: the runner pushes the
// block scope (with the uncertain-arm marking) before dispatching
// process_stmts to any pass, and pops AFTER dispatching process_stmts_post,
// so the pub harvest below still observes the block scope's depth.
void uPass_constprop::process_stmts_post() {
  // When the FILE-scope block is about to pop (stack is exactly
  // [function, top-block]; nested arms/loops/inline frames sit deeper),
  // capture the folded value of every `pub` value export into the Lnast's
  // pub-values side channel. The kernel synthesizes the `<unit>.__pub`
  // wrapper from it — the symbol table is the only place a fully-folded
  // scalar lives (its const store is dropped from the materialized tree).
  //
  // Skipped when the unit is already published (a `<unit>.__pub` wrapper
  // rides the loaded ln: dir — re-elaborating a loaded post-upass tree
  // cannot re-fold values whose stores were dropped) and when THIS unit hit
  // an unresolved import (it defers wholesale; erroring on a pub value that
  // depends on the missing import would mask the defer).
  if (st().stack.size() == 2) {
    // "an unset field that is never used is a warning": at the file-scope
    // pop, any DECLARED named field that was never set and never used is dead
    // weight. "Set" and "used" are answered by st().field_touched — the
    // explicit read/write record (runner operand resolution + constprop
    // store/tuple_get hooks) — because the bundle entries cannot answer alone:
    // a runtime store leaves an invalid trivial behind, and the derived bw
    // range (kept below as an extra suppressor) bails out past 62 bits.
    const auto unit = std::string(lm->unit_lnast()->get_top_module_name());
    const auto touched = [&](const std::string& path) { return st().field_touched.contains(Symbol_table::field_touch_key(unit, path)); };
    const auto emit_unset_unused = [&](const std::string& path, const std::string& var) {
      // A deferred loop like 0..<n has no iterations until n is bound.
      // Check its fields when the body is specialized, with actual writes.
      if (in_template_body()) {
        return;
      }
      // Only named fields can carry this warning. A returned array
      // materializes as synthetic positional leaves (e.g. result.rows.2).
      // An indexed access touches the array without naming those leaves.
      if (bundle_path::is_decimal_segment(Bundle::get_last_level(path))) {
        return;
      }
      // Point at the field's declaration/first-touch line: current_span()
      // here has walked off the end of the block and would name the closing
      // brace. The per-field declare/seed store records the exact field
      // path; fall back to the enclosing var's span if only that was seen.
      livehd::diag::Span field_span;
      if (const auto sit = var_spans_.find(path); sit != var_spans_.end()) {
        field_span = sit->second;
      } else if (const auto vit = var_spans_.find(var); vit != var_spans_.end()) {
        field_span = vit->second;
      }
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::warning,
          .code = "unset-unused-field",
          .category = "type",
          .pass = "upass.constprop",
          .message = std::format("field `{}` is declared but never set and never used", path),
          .span = std::move(field_span),
          .hint = "drop the field, or give it a value",
      });
    };
    absl::flat_hash_set<std::string> warned;  // one report per path across both sources
    for (const auto* scope : st().stack) {
      for (const auto& [var, bundle] : scope->varmap) {
        if ((!var.empty() && var[0] == '%') || !bundle || bundle->get_mode() == upass::Mode::reg_kind || bundle->get_mode() == upass::Mode::wire_kind
            || bundle->get_mode() == upass::Mode::type_kind || !bundle->get_type_name().empty()) {
          // regs are runtime state; TYPE definitions (and named-type-shaped
          // values, whose nil fields are the declared-but-unset template
          // slots) are shapes, not values.
          continue;
        }
        // A slot bound to a RUNTIME signal stores a null bundle entry (the
        // binding lives in tuple_slot_ref, and the runner consumes its reads
        // before this pass sees them) — it is set by construction, never dead.
        const auto* slot_refs = [&]() -> const std::map<std::string, std::string>* {
          const auto it = st().tuple_slot_ref.find(var);
          return it == st().tuple_slot_ref.end() ? nullptr : &it->second;
        }();
        for (const auto& [k, ep] : bundle->non_attr_entries()) {
          const bool unset = ep.trivial.is_invalid() || ep.trivial.is_nil();
          if (k == "0" || !unset || !ep.bw_max.is_invalid()) {
            continue;
          }
          if (slot_refs != nullptr && slot_refs->contains(k)) {
            continue;
          }
          const std::string path = var + "." + k;
          if (touched(path) || !warned.insert(path).second) {
            continue;
          }
          emit_unset_unused(path, var);
        }
      }
    }
    // Detupled wire leaves (`declare(io.a,…,wire)`) never materialize a
    // bundle entry — constprop does not bind wire stores — so the loop above
    // cannot see them at all. Their declares are the enumeration instead: a
    // declared leaf never read and never written is exactly the warning.
    // Skipped when THIS unit hit an unresolved import (it defers wholesale;
    // the interrupted walk has not recorded all its touches yet).
    bool unit_deferred = false;
    for (const auto& p : pending_imports_) {
      if (p.unit == unit) {
        unit_deferred = true;
        break;
      }
    }
    if (!unit_deferred) {
      std::vector<std::string> unused(declared_wire_fields_.begin(), declared_wire_fields_.end());
      std::sort(unused.begin(), unused.end());  // deterministic report order
      for (const auto& path : unused) {
        if (touched(path) || !warned.insert(path).second) {
          continue;
        }
        emit_unset_unused(path, std::string(Bundle::get_first_level(path)));
      }
    }
    declared_wire_fields_.clear();  // per-unit state: the next file walk starts fresh
    declared_mut_fields_.clear();
  }
  if (st().stack.size() == 2 && !lm->get_lnast()->get_pub_list().empty()) {
    const auto unit = std::string(lm->get_top_module_name());
    // Already published: a loaded ln: dir carries the `<unit>.__pub` wrapper;
    // an in-invocation completed unit carries stamped pub_values_. Either way
    // a LATER round re-walks the materialized tree, where fully-folded const
    // stores no longer exist — re-harvesting would spuriously fail.
    bool skip = function_registry.contains(unit + ".__pub") || !lm->get_lnast()->get_pub_values().empty();
    if (!skip) {
      for (const auto& p : pending_imports_) {
        if (p.unit == unit) {
          skip = true;
          break;
        }
      }
    }
    if (!skip) {
      harvest_pub_values();
    }
  }
  // leave_scope is the runner's, after this hook returns.
}

void uPass_constprop::harvest_pub_values() {
  const auto& ln = lm->get_lnast();

  // A pub value must fold to a comptime constant when its file is elaborated
  // (the LiveHD docs §1) — reject at the exporting side.
  auto fail = [&](std::string_view name, std::string_view why) {
    auto msg = std::format("pub `{}` of unit `{}` is not comptime-foldable ({})", name, ln->get_top_module_name(), why);
    livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                       .code = "pub-not-comptime",
                                                       .category = "type",
                                                       .pass = "upass.constprop",
                                                       .message = msg,
                                                       .hint = "a `pub const` initializer must fold to a comptime constant"});
    throw std::runtime_error(msg);
  };

  std::vector<std::pair<std::string, std::string>> leaves;
  for (const auto& p : ln->get_pub_list()) {
    if (p.kind == "type") {
      // A `pub type` alias exports NO value. Its range is STRUCTURAL and
      // already lives in this unit's own `declare(name, prim_type_int(max,min),
      // 'type')`, which consumers read through Lnast::pub_type_face
      // (call_resolver build_namespace, upass_runner imported_alias_range,
      // upass_ssa's io harvest). It used to be duplicated here as a packed
      // "MAX|MIN" string, which the importer then replayed as a `const` and
      // could not parse back — breaking `ln:` reuse of any package with a
      // `pub type`.
      continue;
    }
    if (p.kind != "value") {
      continue;  // lambda exports carry a tree url; nothing to fold
    }
    if (st().is_known_const(p.name)) {
      leaves.emplace_back(p.name, st().get_trivial(p.name).to_pyrope());
      continue;
    }
    if (st().has_bundle(p.name)) {
      const auto b = st().get_bundle(p.name);
      if (!b || b->non_attr_entries().empty()) {
        fail(p.name, "empty or unresolved bundle");
      }
      for (const auto& [key, ep] : b->non_attr_entries()) {
        const auto& v = ep.trivial;
        // A bit-PATTERN with `?` bits (an SV parameter carrying don't-cares —
        // instruction-encoding masks like `0ub???110?????0001011`) IS a
        // comptime constant: export the pattern verbatim. Only a genuinely
        // unresolved (invalid) value fails.
        if (v.is_invalid()) {
          fail(p.name, key == "0" ? "not a known constant" : std::format("field `{}` is not a known constant", key));
        }
        if (key == "0") {  // trivial scalar slot — export under the bare name
          leaves.emplace_back(p.name, v.to_pyrope());
        } else {
          leaves.emplace_back(absl::StrCat(p.name, ".", key), v.to_pyrope());
        }
      }
      continue;
    }
    fail(p.name, "no comptime value");
  }
  lm->get_lnast()->set_pub_values(std::move(leaves));
}

// ── Tuple Operations ─────────────────────────────────────────────────────────
//
// Layout reference (matches opt_lnast):
//   tuple_add:  ref(dst), [const|ref|assign(ref(key),const/ref(val))]...
//   tuple_get:  ref(dst), ref(src), (const|ref)(field)...
//   tuple_set:  ref(tuple), (const|ref)(field)..., (const|ref)(value)
//
// Bundle keys after the bundle_sorted refactor:
//   - named fields are the bare name ("foo")
//   - unnamed fields are the bare decimal index ("0", "1", …)
// The two key spaces are independent: a named slot does NOT consume an
// unnamed position. So the literal `(bar=true, 4)` stores {bar:true, 0:4},
// matching what `(4, bar=true)` (and bundle-built concat output) produces —
// Decision 4 (§1.4) of the plan: unnamed position = canonical vector index.

upass::Vote uPass_constprop::process_tuple_add(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  // Push-form wrapper: the body walks the node under the cursor (named-field
  // store subtrees don't ride the operand span).
  (void)dst_name;
  (void)dst;
  (void)src;

  // Build (or update in-place) a Bundle for the destination from each entry.
  // We reuse the existing Bundle object if one already exists so the pointer
  // stored in process_assign ("A = ___t1") stays stable.
  move_to_child();
  auto dvar = std::string(current_text());

  // Get or create the bundle for dst.
  auto bundle = st().get_bundle(dvar);
  if (!bundle) {
    bundle = std::make_shared<Bundle>(dvar);
    st().set(dvar, bundle);
  }
  // Loop-migration (Step 1): rebuild dst's slot→ref map from scratch (the
  // bundle is rebuilt from the entries below).
  st().tuple_slot_ref.erase(dvar);
  st().tuple_slot_src.erase(dvar);

  // When a field is itself a NESTED sub-tuple ref (`p = (lo=q, …)` where `q`
  // is a tuple), its bundle is copied under the field key, but `q`'s runtime
  // slot→ref entries (the carriers for `q`'s runtime leaves) live under `q`'s
  // own name and would be lost. Re-home them under `dvar` with the field as a
  // dotted prefix (`p.lo.hi` ← `q.hi`) so a later multi-segment read
  // `p.lo.hi` resolves to the runtime wire instead of erroring in tolg.
  auto propagate_sub_slot_refs = [&](const std::string& field, std::string_view src_var) {
    auto it = st().tuple_slot_ref.find(src_var);
    if (it == st().tuple_slot_ref.end()) {
      return;
    }
    // Copy the source entries before writing into tuple_slot_ref[dvar]: that
    // write can insert a NEW outer key, and tuple_slot_ref is an
    // absl::flat_hash_map (inline values), so the insert may rehash and MOVE
    // every value — invalidating both `it` and the `it->second` reference this
    // loop iterates over. A dangling sub_key then has a garbage size and the
    // StrCat below tries a multi-terabyte allocation → std::bad_alloc (seen on
    // Linux; macOS's allocator/layout happened to hide it).
    const std::map<std::string, std::string> entries = it->second;
    auto& dst_map = st().tuple_slot_ref[dvar];  // may rehash; safe now
    for (const auto& [sub_key, ref] : entries) {
      dst_map[absl::StrCat(field, ".", sub_key)] = ref;
    }
  };

  // Function-name detection helper: when a ref's text names a function in
  // the registry, store the qualified function name as a string Dlop into
  // the bundle slot so downstream method dispatch (x.method(...) where
  // method is a tuple field) can look it up via tuple_get + fcall.
  auto try_store_fn_name = [&](std::string_view key, std::string_view ref_text) -> bool {
    // A bound VALUE is never a function name, whatever its spelling: a port
    // (`comb m(sel:U8)` beside some `comb sel`), a declared variable or comptime
    // const, an SSA version or a tmp (a function-name ref is never renamed).
    const auto raw = lm->current_raw_text();
    if (Lnast::is_tmp(raw) || raw.find("___ssa_") != std::string_view::npos || st().has_known(ref_text) || lm->get_lnast()->io_meta().find(raw) != nullptr
        || st().tuple_slot_ref.contains(ref_text)) {
      return false;
    }
    // A field may refer to an enclosing/file-scope function, not just one
    // declared inside this module: walk `<scope>.<name>` up the caller's
    // LEXICAL prefix chain only. No global unique-suffix or bare file-unit
    // match — a value-position name must be in scope to mean a function.
    const std::string_view name = raw;
    std::string scoped;
    for (std::string_view unit = lm->get_top_module_name();;) {
      scoped.assign(unit);
      scoped.push_back('.');
      scoped.append(name);
      if (auto it = function_registry.find(scoped); it != function_registry.end() && it->second && !it->second->io_meta().empty()) {
        bundle->set(bundle_path::of_string(key), *Dlop::from_string(it->second->get_top_module_name()));
        return true;
      }
      const auto dot = unit.rfind('.');
      if (dot == std::string_view::npos) {
        return false;
      }
      unit = unit.substr(0, dot);
    }
  };

  int unnamed_pos = 0;  // advances only on unnamed entries
  while (move_to_sibling()) {
    if (is_type(Lnast_ntype::Lnast_ntype_const)) {
      bundle->set(bundle_path::of_string(std::to_string(unnamed_pos)), *Dlop::from_pyrope(current_text()));
      ++unnamed_pos;

    } else if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
      auto slot = std::to_string(unnamed_pos);
      const auto txt = current_text();
      if (const auto raw = lm->current_raw_text(); !Lnast::is_tmp(raw)) {
        // The source spelling (never an inline frame's `inl<N>_x`, nor the SSA
        // version suffix) of a bare-variable slot.
        std::string src_var(raw);
        if (const auto ssa = src_var.find("___ssa_"); ssa != std::string::npos) {
          src_var.resize(ssa);
        }
        st().tuple_slot_src[dvar][slot] = std::move(src_var);
      }
      if (!try_store_fn_name(slot, txt)) {
        // A parenthesized scalar `(expr)` lowers to a 1-element tuple_add. When
        // the element is an attributes-pass cross-pass fold (an `is`/`.[comptime]`
        // result — constprop never assigns it, so st().get_bundle()=null), store
        // that scalar so `!(p is yy)` folds over the 1-element bundle. Only
        // runner_fold_fn (NOT st().has_trivial), so constprop's own trivials keep
        // their original bundle-only behavior.
        auto sub = st().get_bundle(txt);
        std::optional<Dlop> xfold;
        if (!sub) {
          if (auto f = st().known_const_scalar(txt); f && !f->is_invalid()) {
            xfold = *f;
          }
        }
        if (xfold) {
          bundle->set(bundle_path::of_string(slot), *xfold);
        } else {
          bundle->set(bundle_path::of_string(slot), sub);
          // Loop-migration (Step 1): a RUNTIME scalar slot (no sub-bundle, no
          // comptime fold) — the bundle just stored null, so remember the
          // source ref. The runner rewrites a later `t[slot]` / `for x in t`
          // into a copy `dst = ref`. Comptime slots are left to the normal fold.
          if (!sub) {
            st().tuple_slot_ref[dvar][slot] = std::string(txt);
          } else {
            propagate_sub_slot_refs(slot, txt);  // nested sub-tuple: keep its runtime-leaf carriers
          }
        }
      }
      ++unnamed_pos;

    } else if (is_type(Lnast_ntype::Lnast_ntype_store)) {
      // Named field: assign(ref(key), const/ref(val)). Stored under the
      // bare name — named slots don't advance unnamed_pos.
      move_to_child();
      auto key = std::string(current_text());
      move_to_sibling();
      if (is_type(Lnast_ntype::Lnast_ntype_const)) {
        bundle->set(bundle_path::of_string(key), *Dlop::from_pyrope(current_text()));
      } else if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
        const auto txt = current_text();
        if (!try_store_fn_name(key, txt)) {
          auto sub = st().get_bundle(txt);
          bundle->set(bundle_path::of_string(key), sub);
          if (!sub) {
            st().tuple_slot_ref[dvar][key] = std::string(txt);  // Step 1: runtime named-slot ref
          } else {
            propagate_sub_slot_refs(key, txt);  // nested sub-tuple: keep its runtime-leaf carriers
          }
        }
      }
      move_to_parent();
    }
  }
  // Bundle was updated in-place; scalar values are propagated by process_tuple_get.
  move_to_parent();
  return classify_vote();
}

// Track `attr_set var typename 'TypeName'` so method dispatch can look up
// methods on the declared type when the instance bundle alone doesn't carry
// them. Layout: ref(var), const('typename'), const('TypeName').
void uPass_constprop::process_attr_set() {
  move_to_child();
  if (!is_type(Lnast_ntype::Lnast_ntype_ref)) {
    move_to_parent();
    return;
  }
  std::string var(current_text());
  if (!move_to_sibling()) {
    move_to_parent();
    return;
  }
  if (!is_type(Lnast_ntype::Lnast_ntype_const) || current_text() != "typename") {
    move_to_parent();
    return;
  }
  if (!move_to_sibling()) {
    move_to_parent();
    return;
  }
  move_to_parent();
  // The typename attr value rides the binding (attributes pass
  // set_binding_attr); provide_typename reads it back. Nothing to record.
  (void)var;
}

upass::Vote uPass_constprop::process_tuple_concat(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  // Push-form wrapper: the body walks the node under the cursor (named-field
  // store subtrees don't ride the operand span).
  (void)dst_name;
  (void)dst;
  (void)src;

  // Pyrope `++` semantics (matches the explicit `string(...)` cast for the
  // string case):
  //   - Build a Bundle via Bundle::concat over every operand. Trivial
  //     operands (int/string/nil) wrap as 1-element positional tuples first.
  //   - If any first-level entry of the result is a string trivial, fold
  //     the whole thing to a single text-concatenated string (this matches
  //     `string("hello", " world") == "hello world"` and
  //     `string(1, "2", 3) == "123"`). The collapse needs every entry to be
  //     a single-level trivial — a nested sub-bundle means we can't decide
  //     yet, so we keep the bundle.
  //   - Bail (no store) on unknowns / invalid operands; the value stays
  //     unresolved for this walk (the op emits verbatim, unfolded).
  //   - A leaf-overlap collision (Bundle::concat returns a conflict path) is
  //     a compile error — `++` never accumulates two values under one field.
  // Layout: ref(dvar), (const|ref)...

  // Snapshot the concat's source span before the cursor walks the operands
  // (prp2lnast stamps the tuple_concat node's SourceId) so the overlap
  // diagnostic below can point at the `a ++ b` / `(...a, ...)` site.
  livehd::diag::Span concat_span = lm->current_span();

  move_to_child();
  auto dvar = std::string(current_text());

  if (!move_to_sibling()) {
    move_to_parent();
    return classify_vote();
  }

  auto acc = std::make_shared<Bundle>(dvar);

  // carry each operand's RUNTIME field slot-refs into the result.
  // A spliced bundle's runtime fields (e.g. comb inputs `(...a, …)`) have no
  // comptime value, so they ride tuple_slot_ref; concat must propagate them or
  // a later `m.field` read dangles and the (comptime-only) tuple op leaks a
  // tuple_concat into tolg. Named fields keep their key; positional fields are
  // offset by the positionals already merged into acc before that operand.
  std::map<std::string, std::string> result_slot_ref;

  // Wrap a single trivial as a 1-entry positional bundle so Bundle::concat
  // appends it as a slot instead of mishandling the bare key.
  auto wrap_trivial = [&](const Dlop& val) -> std::shared_ptr<Bundle> {
    auto b = std::make_shared<Bundle>(dvar);
    b->set(bundle_path::of_string("0"), val);
    return b;
  };

  // Resolve one operand to a Bundle-shaped value. Returns nullptr on
  // unfoldable (caller bails). Empty bundles are returned as-is; Bundle::concat
  // treats them as identity.
  auto resolve_operand = [&]() -> std::shared_ptr<Bundle const> {
    if (is_type(Lnast_ntype::Lnast_ntype_const)) {
      Dlop val = *Dlop::from_pyrope(current_text());
      if (val.is_invalid()) {
        return nullptr;
      }
      return wrap_trivial(val);
    }
    if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
      // Prefer the bundle view: a tuple_add/tuple_concat producer stores its
      // result as a bundle. For names that only hold a trivial scalar (string
      // or int from a constprop store), fall back to wrapping as a 1-tuple.
      if (auto b = st().get_bundle(current_text())) {
        return b;
      }
      if (st().has_trivial(current_text())) {
        auto val = st().get_trivial(current_text());
        if (val.is_invalid() || val.has_unknowns()) {
          return nullptr;
        }
        return wrap_trivial(val);
      }
    }
    return nullptr;
  };

  do {
    const int base = static_cast<int>(acc->unnamed_top_count());  // positional offset for this operand
    std::string opname;
    if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
      opname = std::string(current_text());
    }
    auto op = resolve_operand();
    if (!op) {
      move_to_parent();
      return classify_vote();  // unfoldable; leave dst unchanged
    }
    std::string conflict;
    if (!acc->concat(op, &conflict)) {
      // Overlapping final field with no defined merge (03-bundle.md): both
      // sides non-nil and not provably the same comptime value. Diagnose
      // unless folding a deferred-template body (see in_template_body), where
      // unbound params make the overlap an optimization artifact.
      if (!in_template_body()) {
        livehd::diag::sink().emit(livehd::diag::Diagnostic{
            .severity = livehd::diag::Severity::error,
            .code = "tuple-concat-overlap",
            .category = "type",
            .pass = "upass.constprop",
            .message = std::format("tuple concat field `{}` overlaps: it already exists with a different value", conflict),
            .span = std::move(concat_span),
            .hint = "`++` (and `...`) merge an overlapping field only when one side is `nil` or "
                    "both sides hold the same comptime value",
        });
      }
      move_to_parent();
      return classify_vote();  // error reported; leave dst unresolved
    }
    // A tuple is all-named or all-unnamed (03-bundle.md): splicing a named and
    // an unnamed tuple (`(...p, ...a)`, `(...p, const e=5)`, `p ++ a`) is an
    // error. A template body folds with unbound params, so stay quiet there.
    if (!in_template_body() && acc->has_named_top() && acc->has_unnamed_top()) {
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "tuple-concat-mixed",
          .category = "type",
          .pass = "upass.constprop",
          .message = "a splice cannot mix named and unnamed tuples: the result must be all-named or all-unnamed",
          .span = std::move(concat_span),
          .hint = "splice only unnamed tuples together, or only named tuples together",
      });
      move_to_parent();
      return classify_vote();  // error reported; leave dst unresolved
    }
    // Carry this operand's runtime slot-refs into the result (named keys as-is,
    // positional keys offset by `base`). Read from the local-built map too so a
    // self-splice `acc = (...acc, …)` sees acc's prior runtime fields.
    if (!opname.empty()) {
      if (const auto it = st().tuple_slot_ref.find(opname); it != st().tuple_slot_ref.end()) {
        for (const auto& [slot, ref] : it->second) {
          const bool positional = !slot.empty() && slot.find_first_not_of("0123456789") == std::string::npos;
          result_slot_ref[positional ? std::to_string(base + std::stoi(slot)) : slot] = ref;
        }
      }
    }
  } while (move_to_sibling());

  move_to_parent();

  // Any-string → stringify all. Mirrors the `string()` cast rule. Aborts the
  // collapse if any first-level entry is a sub-bundle or carries unknowns —
  // the bundle stays unfolded.
  auto try_stringify = [&]() -> std::optional<Dlop> {
    std::vector<Dlop> entries;
    bool any_string = false;
    for (const auto& [k, ep] : acc->non_attr_entries()) {
      if (!Bundle::is_single_level(k)) {
        return std::nullopt;  // nested sub-bundle — don't try to stringify
      }
      const auto& v = ep.trivial;
      if (v.is_invalid()) {
        return std::nullopt;
      }
      if (v.is_string()) {
        any_string = true;
      }
      entries.push_back(v);
    }
    if (!any_string) {
      return std::nullopt;
    }
    return stringify_concat_trivials(entries);
  };

  if (auto folded = try_stringify(); folded.has_value()) {
    store_trivial(dvar, *folded);
    st().tuple_slot_ref.erase(dvar);
  } else {
    st().set(dvar, acc);
    st().tuple_slot_ref.erase(dvar);
    if (!result_slot_ref.empty()) {
      st().tuple_slot_ref[dvar] = std::move(result_slot_ref);
    }
  }
  return classify_vote();
}

// Distinguish a "tuple-shaped" bundle from the symbol-table wrapper used
// for plain scalars. `Symbol_table::set(name, Dlop)` stores scalars in a
// wrapper bundle keyed at position 0, which is *indistinguishable* from a
// real single-element tuple `(3)` in the bundle layer. We can't tell them
// apart without type info, so we stay conservative: a bundle counts as
// tuple-shaped only when it carries a named first-level key, or when it
// has two-or-more distinct first-level positional entries.
//
// Consequence: scalar-vs-scalar `does` (e.g. `i3 does b1`) stays
// unresolved instead of folding to a wrong answer based on type. The cost
// is that genuine single-element tuples like `(3) does ...` also stay
// unresolved; that's a small subset of the test surface and the right
// trade for correctness without type tracking.
static bool is_tuple_shaped(const std::shared_ptr<Bundle const>& b) {
  // O(1) via the bundle_sorted §3 side-indices: any named first-level slot
  // marks the bundle as tuple-shaped; otherwise we need at least two
  // distinct unnamed first-level positions.
  return b->has_named_top() || b->unnamed_top_count() >= 2;
}

// Returns true if the bundle has any first-level non-attribute key with a
// recognizable shape — named or positional. Used as the "weak" requirement
// for the other operand once we've already decided one side is clearly
// tuple-shaped: a bundle whose first-level keys are e.g. `0` (single
// positional) doesn't itself prove tuple-ness, but it's enough structure
// to compare against a known tuple.
static bool has_first_level_shape(const std::shared_ptr<Bundle const>& b) {
  // O(1) via §3 side-indices: any non-attribute first-level entry counts.
  return b->has_named_top() || b->has_unnamed_top();
}

// Decode a primitive type token (`U32`/`S8`/`Signed`/`Unsigned`/`Bool`/
// `String`) in `does`/`equals`/`case` operand position to its kind+envelope.
// prp2lnast leaves these as a bare ref (no read site) precisely so this decode
// can run. Returns nullopt for any other name. The built-in type words are
// reserved, so no variable can share the spelling (a backticked `` `U8` ``
// name keeps its backticks in the LNAST).
std::optional<uPass_constprop::Does_operand> uPass_constprop::decode_prim_type_token(std::string_view name) {
  Does_operand op;
  if (name == "Bool") {
    op.kind = Does_operand::Kind::boolean;
    op.min = *Dlop::create_integer(0);
    op.max = *Dlop::create_integer(1);
    return op;
  }
  if (name == "String") {
    op.kind = Does_operand::Kind::string;
    return op;
  }
  if (name == "Clock" || name == "Reset" || name == "Clear") {
    op.kind = name == "Clock" ? Does_operand::Kind::clock : name == "Clear" ? Does_operand::Kind::clear : Does_operand::Kind::reset;
    return op;
  }
  const bool is_u = (name == "Unsigned");
  const bool is_s = (name == "Signed");
  if (is_u || is_s) {
    op.kind = Does_operand::Kind::integer;
    op.max_inf = true;  // unsized → unbounded above
    if (is_u) {
      op.min = *Dlop::create_integer(0);  // unsigned floor
    } else {
      op.min_inf = true;  // signed → unbounded below
    }
    return op;
  }
  // Width sugar `U<N>` / `S<N>`: bounds from the bit count.
  if (name.size() >= 2 && name.size() <= 10 && (name[0] == 'U' || name[0] == 'S')
      && std::all_of(name.begin() + 1, name.end(), [](unsigned char ch) { return std::isdigit(ch); })) {
    const int n = std::stoi(std::string(name.substr(1)));
    op.kind = Does_operand::Kind::integer;
    const bool sugar_s = (name[0] == 'S');
    op.max = upass::max_from_bits(static_cast<uint32_t>(n), sugar_s);
    op.min = upass::min_from_bits(static_cast<uint32_t>(n), sugar_s);
    return op;
  }
  return std::nullopt;
}

std::shared_ptr<Bundle> uPass_constprop::single_positional_bundle(const Dlop& v) {
  auto b = std::make_shared<Bundle>("__does_scalar");
  b->set(bundle_path::of_string("0"), v);
  return b;
}

// Resolve the operand at the current cursor (a ref or const) for a type-aware
// `does`/`equals`. nullopt means "undecidable this walk" — the caller defers.
std::optional<uPass_constprop::Does_operand> uPass_constprop::resolve_does_operand() {
  Does_operand op;
  if (is_type(Lnast_ntype::Lnast_ntype_const)) {
    auto txt = current_text();
    if (txt == "nil") {
      op.kind = Does_operand::Kind::nil;
      return op;
    }
    if (txt == "true" || txt == "false") {
      op.kind = Does_operand::Kind::boolean;
      op.min = *Dlop::create_integer(0);
      op.max = *Dlop::create_integer(1);
      op.value = *Dlop::create_bool(txt == "true");
      op.has_value = true;
      return op;
    }
    auto v = Dlop::from_pyrope(txt);
    if (v->is_nil()) {
      op.kind = Does_operand::Kind::nil;
      return op;
    }
    if (v->is_string()) {
      op.kind = Does_operand::Kind::string;
      op.value = *v;
      op.has_value = true;
      return op;
    }
    if (v->is_bool()) {
      op.kind = Does_operand::Kind::boolean;
      op.min = *Dlop::create_integer(0);
      op.max = *Dlop::create_integer(1);
      op.value = *v;
      op.has_value = true;
      return op;
    }
    if (v->is_integer()) {
      // Literal `v` → the point envelope [v, v].
      op.kind = Does_operand::Kind::integer;
      op.max = *v;
      op.min = *v;
      op.value = *v;
      op.has_value = true;
      return op;
    }
    return std::nullopt;  // unknown-bit / undecidable literal
  }

  if (!is_type(Lnast_ntype::Lnast_ntype_ref)) {
    return std::nullopt;
  }
  auto name = current_text();
  // A real variable wins over a type-token spelling — Pyrope allows a variable
  // literally named `i3` (a 3-bit-signed type token) or `u8`. Gather the var's
  // state first: a bundle, a folded scalar value, and the combined type query.
  // Only when NONE of these identify a variable do we decode `name` as a
  // primitive type literal (`u32`/`int`/`bool`/…) — the operand form.
  auto bundle = current_ref_bundle();
  upass::uPass::Scalar_type_query q = scalar_type_query_of(name);
  // A tuple-shaped bundle (a named field, or ≥2 positional entries) is a real
  // tuple. A scalar-wrapper bundle (`mut a:u32=3` stores `a` as `{0:3}`, a lone
  // `(3)` single positional) is a scalar — its declared kind/envelope ride the
  // type query, not the bundle shape.
  const bool bundle_is_tuple = bundle && is_tuple_shaped(bundle);
  Dlop folded = *Dlop::invalid();
  if (bundle && !bundle_is_tuple && bundle->has_trivial(bundle_path::of_string("0"))) {
    folded = bundle->lone_trivial();
  } else if (st().has_trivial(name)) {
    folded = st().get_trivial(name);
  }
  const bool is_known_var = bundle || !folded.is_invalid() || q.kind != Io_kind::none;
  if (!is_known_var) {
    if (auto t = decode_prim_type_token(name)) {
      return t;
    }
  }
  // A `Clock`/`Reset`/`Clear` input is its own basic type, not a Bool.
  if (const auto* pe = lm->get_lnast()->io_meta().find(name); pe != nullptr && pe->sig != Io_sig::none) {
    op.kind = pe->sig == Io_sig::clock ? Does_operand::Kind::clock : pe->sig == Io_sig::clear ? Does_operand::Kind::clear : Does_operand::Kind::reset;
    return op;
  }
  if (bundle_is_tuple) {
    op.kind = Does_operand::Kind::tuple;
    op.bundle = bundle;
    op.name = std::string(name);
    return op;
  }
  return build_scalar_operand(q, folded);
}

// Build a scalar Does_operand from a declared type query (kind + integer
// envelope) plus an optional folded value. KIND comes from the query first
// (typecheck infers bool vs int even for un-annotated vars); when the query is
// silent it falls back to the value's own Dlop type. An un-annotated integer
// reads as an unbounded envelope (superset of any int). Stays kind=unknown
// when nothing is known (caller defers).
uPass_constprop::Does_operand uPass_constprop::build_scalar_operand(const upass::uPass::Scalar_type_query& q, const Dlop& folded) {
  Does_operand op;
  if (!folded.is_invalid()) {
    op.value = folded;
    op.has_value = true;
  }
  switch (q.kind) {
    case Io_kind::boolean:
      op.kind = Does_operand::Kind::boolean;
      op.min = *Dlop::create_integer(0);
      op.max = *Dlop::create_integer(1);
      return op;
    case Io_kind::string: op.kind = Does_operand::Kind::string; return op;
    case Io_kind::integer:
      op.kind = Does_operand::Kind::integer;
      if (q.annotated) {
        op.max_inf = !q.range_max.has_value();
        op.min_inf = !q.range_min.has_value();
        if (q.range_max) {
          op.max = *q.range_max;
        }
        if (q.range_min) {
          op.min = *q.range_min;
        }
      } else {
        // Un-annotated integer var → unbounded (superset of any int).
        op.max_inf = true;
        op.min_inf = true;
      }
      return op;
    case Io_kind::none: break;
  }
  // Kind unknown from the type passes — last resort: infer from the folded
  // value's own Dlop type (handles `nil`-valued vars). Stays kind=unknown
  // (→ the caller defers) when nothing is known.
  if (op.has_value) {
    if (folded.is_nil()) {
      op.kind = Does_operand::Kind::nil;
    } else if (folded.is_string()) {
      op.kind = Does_operand::Kind::string;
    } else if (folded.is_bool()) {
      op.kind = Does_operand::Kind::boolean;
      op.min = *Dlop::create_integer(0);
      op.max = *Dlop::create_integer(1);
    } else if (folded.is_integer()) {
      op.kind = Does_operand::Kind::integer;
      op.max_inf = true;  // untyped → unbounded
      op.min_inf = true;
    }
  }
  return op;
}

// Resolve one field of a bundle for the per-field type check. The
// declared type rides the dotted query (`bundle_name.field` — the same alias
// chase the typed-self does-check uses); a nested sub-bundle becomes a
// tuple operand. nullopt when the bundle has no resolvable name (e.g. a
// coerced literal) and the field carries no value.
std::optional<uPass_constprop::Does_operand> uPass_constprop::resolve_field_operand(std::string_view base, const Bundle& b, std::string_view field,
                                                                                    bool declared_only) {
  if (b.has_bundle(bundle_path::of_string(field))) {
    if (auto sub = b.get_bundle(bundle_path::of_string(field)); sub && !sub->is_scalar()) {
      Does_operand op;
      op.kind = Does_operand::Kind::tuple;
      op.bundle = sub;
      if (!base.empty()) {
        op.name = absl::StrCat(base, ".", field);
      }
      return op;
    }
  }
  upass::uPass::Scalar_type_query q;
  if (!base.empty() && base != "__does_scalar") {
    q = scalar_type_query_of(absl::StrCat(base, ".", field));
  }
  if (declared_only && q.kind == Io_kind::none) {
    return std::nullopt;  // untyped field — no type constraint to enforce
  }
  Dlop folded = b.has_trivial(bundle_path::of_string(field)) ? b.get_trivial(bundle_path::of_string(field)) : *Dlop::invalid();
  if (q.kind == Io_kind::none && folded.is_invalid()) {
    return std::nullopt;
  }
  return build_scalar_operand(q, folded);
}

// Tri-state kind+envelope `a does b` for two NON-tuple operands. nullopt =
// undecidable this walk.
std::optional<bool> uPass_constprop::scalar_does(const Does_operand& a, const Does_operand& b) {
  using Kind = Does_operand::Kind;
  // `x does nil` is true for any non-tuple x. nil on the LHS, or
  // tuple-vs-nil, is deferred (pinned as future behavior).
  if (b.kind == Kind::nil) {
    return true;  // a is non-tuple here (tuple path handled by the caller)
  }
  if (a.kind == Kind::nil) {
    return std::nullopt;  // nil does <concrete>: pinned — defer
  }
  if (a.kind == Kind::unknown || b.kind == Kind::unknown || a.kind == Kind::tuple || b.kind == Kind::tuple) {
    return std::nullopt;  // kind unset, or a scalar-wrapper bundle → can't decide
  }
  // Across kinds the kind is a difference flag → false (`int does bool`,
  // `string does int`, …).
  if (a.kind != b.kind) {
    return false;
  }
  if (a.kind == Kind::string || a.kind == Kind::boolean || a.kind == Kind::clock || a.kind == Kind::reset || a.kind == Kind::clear) {
    return true;  // same basic type of boolean/string/Clock/Reset/Clear → true
  }
  // Both integer: envelope superset `a.max>=b.max and a.min<=b.min`, with
  // ±∞ flags short-circuiting the finite Dlop compares.
  I(a.kind == Kind::integer);
  bool max_ok = a.max_inf || (!b.max_inf && a.max.ge_op(b.max)->is_known_true());
  bool min_ok = a.min_inf || (!b.min_inf && a.min.le_op(b.min)->is_known_true());
  return max_ok && min_ok;
}

// Tri-state `a does b` for any two resolved operands. Structural (tuple) path
// when a side is a real tuple (named field or ≥2 positional), coercing the
// other side — a real tuple as-is, a value-bearing scalar to a single-
// positional bundle (`(100,30) does 30`). A type-token / value-less operand
// against a tuple can't be coerced → undecidable. Otherwise the kind+envelope
// scalar rule decides.
std::optional<bool> uPass_constprop::compute_does(const Does_operand& a, const Does_operand& b) {
  const bool a_tuple = (a.kind == Does_operand::Kind::tuple) && is_tuple_shaped(a.bundle);
  const bool b_tuple = (b.kind == Does_operand::Kind::tuple) && is_tuple_shaped(b.bundle);
  if (a_tuple || b_tuple) {
    auto to_bundle = [](const Does_operand& o) -> std::shared_ptr<Bundle const> {
      if (o.kind == Does_operand::Kind::tuple) {
        return o.bundle;
      }
      if (o.has_value) {
        return single_positional_bundle(o.value);
      }
      return nullptr;
    };
    auto ba = to_bundle(a);
    auto bb = to_bundle(b);
    if (!ba || !bb || !has_first_level_shape(ba) || !has_first_level_shape(bb)) {
      return std::nullopt;
    }
    if (!structural_does(ba, bb)) {
      return false;  // shape: a must cover every top-level field of b
    }
    // Per-field types: for each top-level field of b that a also has,
    // `a.field does b.field`. A KNOWN field-type mismatch makes the whole
    // `does` false; an undecidable field is ignored (shape already matched —
    // this only adds rejection power, never removes it). `(a=1) does
    // (a:u32=…)` thus stops silently ignoring the `:u32`.
    for (const auto& tb : bb->top_levels()) {
      std::string key = tb.pos < 0 ? std::string(tb.name) : std::to_string(tb.pos);
      auto fa = resolve_field_operand(a.name, *ba, key, /*declared_only=*/true);
      auto fb = resolve_field_operand(b.name, *bb, key, /*declared_only=*/true);
      if (fa && fb) {
        if (auto r = compute_does(*fa, *fb); r && !*r) {
          return false;
        }
      }
    }
    return true;
  }
  return scalar_does(a, b);
}

// Fold `dst = does(l, r)`. Cursor is on the does node's first child (dst ref);
// reads l and r as Does_operands and stores the boolean result. Leaves the
// result unresolved when a side is undecidable.
//
// On exit the cursor is left on whichever child we last visited; the caller
// (process_func_does) is responsible for `move_to_parent`.
void uPass_constprop::fold_does(const std::string& dst) {
  if (!move_to_sibling()) {
    return;
  }
  auto a = resolve_does_operand();
  if (!move_to_sibling()) {
    return;
  }
  auto b = resolve_does_operand();
  if (!a || !b) {
    return;
  }
  if (auto r = compute_does(*a, *b)) {
    store_trivial(dst, *Dlop::create_bool(*r));
  }
}

// Per-first-level summary used by fold_case / fold_has: groups a bundle's flat
// (single-level) entries by their first-level key, marking sub-bundle entries
// (multi-level keys like `a.0`) so the comparison can distinguish a scalar
// `a=1` from a nested `a=(1,2)`.
struct Bundle_flat_entry {
  std::string_view name;  // empty for unnamed positional
  int pos = -1;
  Dlop value;  // valid only when !is_sub_bundle
  bool is_sub_bundle = false;
};

static std::vector<Bundle_flat_entry> collect_first_level(const std::shared_ptr<Bundle const>& b) {
  // Per top-level segment of b's non-attr data, materialize a
  // Bundle_flat_entry. top_levels() already groups by first-level
  // segment and reports scalar (collapsed when leaf_count == 1) and
  // has_leafs, so this is now a straight projection.
  std::vector<Bundle_flat_entry> entries;
  for (const auto& tl : b->top_levels()) {
    Bundle_flat_entry n;
    if (tl.pos < 0) {
      n.name = tl.name;  // bare name in canonical storage
    } else {
      n.pos = tl.pos;
    }
    n.is_sub_bundle = tl.has_leafs;
    if (tl.has_leafs) {
      n.value = Dlop::invalid();
    } else {
      n.value = tl.scalar;
    }
    entries.emplace_back(std::move(n));
  }
  return entries;
}

// Recursive structural case-match: does subject bundle `subj` match pattern
// `pat`? Returns 1 = match, 0 = definite mismatch, -1 = defer (undecidable this
// walk). Same contract as the top-level fold_case loop, extended to nested
// shapes: every pattern key must exist in the subject (subset match), a `nil`
// pattern field or unknown (`0sb?`/`?`) pattern bits are wildcards, and a nested
// sub-bundle pattern field recurses into the subject's sub-bundle. Value-only —
// declared field-type checks are applied at the top level by fold_case.
static int match_case_value(const std::shared_ptr<Bundle const>& subj, const std::shared_ptr<Bundle const>& pat) {
  if (!subj || !pat) {
    return -1;
  }
  const auto subj_flat = collect_first_level(subj);
  const auto pat_flat = collect_first_level(pat);
  bool defer = false;
  for (const auto& re : pat_flat) {
    const Bundle_flat_entry* lmatch = nullptr;
    for (const auto& le : subj_flat) {
      const bool hit = re.name.empty() ? (le.name.empty() && le.pos == re.pos) : (le.name == re.name);
      if (hit) {
        lmatch = &le;
        break;
      }
    }
    if (lmatch == nullptr) {
      return 0;  // pattern key absent in subject
    }
    if (re.is_sub_bundle) {
      if (!lmatch->is_sub_bundle) {
        if (lmatch->value.is_invalid()) {
          defer = true;
          continue;
        }
        return 0;  // a concrete scalar subject can never match a tuple pattern
      }
      const std::string key = re.name.empty() ? std::to_string(re.pos) : std::string(re.name);
      const int r = match_case_value(subj->get_bundle(bundle_path::of_string(key)), pat->get_bundle(bundle_path::of_string(key)));
      if (r == 0) {
        return 0;
      }
      if (r < 0) {
        defer = true;
      }
      continue;
    }
    if (lmatch->is_sub_bundle || lmatch->value.is_invalid() || re.value.is_invalid()) {
      defer = true;
      continue;
    }
    if (re.value.is_nil()) {
      continue;  // nil pattern field = full wildcard
    }
    if (lmatch->value.same_repr(re.value)) {
      continue;
    }
    const Dlop eq = *lmatch->value.eq_op(re.value);
    if (eq.is_known_false()) {
      return 0;  // defined-bit mismatch
    }
    if (eq.is_known_true()) {
      continue;
    }
    if (re.value.has_unknowns()) {
      continue;  // disagreement only in the pattern's wildcard bits
    }
    defer = true;  // subject itself undecidable
  }
  return defer ? -1 : 1;
}

// Fold `dst = has(l, key)`. Cursor is on the const("has") marker.
//
// Semantics for `bundle has key`:
//   - String key `'name'`: bundle must have a first-level named entry
//     matching `name`.
//   - Integer key `N`: bundle must have any first-level unnamed entry at
//     position N.
// Returns Dlop::create_bool(true) for present, Dlop::create_bool(false) for absent.
void uPass_constprop::fold_has(const std::string& dst) {
  if (!move_to_sibling()) {
    return;
  }
  std::shared_ptr<Bundle const> b;
  std::string lhs;
  if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
    lhs = std::string(current_text());
    b = st().get_bundle(lhs);
  }
  // A kept call (`const r = sub(a=1)`, a Sub instance): its fields are exactly the callee's declared outputs, which
  // the handle's bundle does not hold (it would answer a false `r has "o"`).
  const auto outs = lhs.empty() ? st().sub_output_names.end() : st().sub_output_names.find(lhs);
  if (!b && outs == st().sub_output_names.end()) {
    return;
  }
  if (!move_to_sibling()) {
    return;
  }
  Dlop key_val;
  if (is_type(Lnast_ntype::Lnast_ntype_const)) {
    key_val = Dlop::from_pyrope(current_text());
  } else if (is_type(Lnast_ntype::Lnast_ntype_ref) && st().has_trivial(current_text())) {
    key_val = st().get_trivial(current_text());
  }
  if (key_val.is_invalid()) {
    return;
  }
  if (outs != st().sub_output_names.end()) {
    if (!key_val.is_string()) {
      return;  // an instance's fields are named: leave a positional key to the usual error
    }
    const std::string s = strip_pyrope_quotes(key_val.to_pyrope());
    const auto unquote
        = [](std::string_view name) { return name.size() >= 2 && name.front() == '`' && name.back() == '`' ? name.substr(1, name.size() - 2) : name; };
    const bool found = std::ranges::any_of(outs->second, [&](const std::string& o) {
      const auto on = unquote(o);
      return on == s || (on.size() > s.size() && on.starts_with(s) && on[s.size()] == '.');
    });
    store_trivial(dst, Dlop::create_bool(found));
    return;
  }

  auto entries = collect_first_level(b);

  bool found = false;
  if (key_val.is_string()) {
    // String literals round-trip through `'foo'` — strip the quotes to get
    // the bare name used as the canonical key.
    const std::string s = strip_pyrope_quotes(key_val.to_pyrope());
    for (const auto& e : entries) {
      if ((e.name == s)) {
        found = true;
        break;
      }
    }
  } else if (!key_val.is_nil() && !key_val.has_unknowns() && key_val.is_just_i64()) {
    // is_just_i64 guards the conversion (a >62-bit key falls to the defer
    // branch below — it could never match an entry position anyway).
    const int target = key_val.to_just_i64();
    for (const auto& e : entries) {
      if (e.pos == target) {
        found = true;
        break;
      }
    }
  } else {
    return;  // nil/unknown key — defer
  }

  store_trivial(dst, Dlop::create_bool(found));
}

// Fold `dst = case(l, r)`. Cursor is on the `case` marker child. Walks
// forward to read the subject (l) and pattern (r), evaluates the
// case-match predicate, and stores the result in the symbol table.
//
// Semantics for `L case R` (pyrope tuple pattern matching):
//   - Structural: every first-level key in R (named or positional) must
//     exist in L. If any R-key is absent in L → known-false (concrete).
//   - Values: at each R-key, R's value must match L's value at that key,
//     where R's `0sb?` / any has_unknowns() literal is a wildcard.
//     - All matched → known-true.
//     - Concrete mismatch on a named R-entry → nil (treated as a
//       runtime-deferred outcome). cassert/verifier counts nil as pass;
//       the if-processor treats nil as uncertain so match-expanded bodies
//       still get visited at comptime.
//     - Concrete mismatch on a purely-positional R (eq-like shape) →
//       known-false, so scalar match arms (e.g. `match sel { case 0b00
//       {…} }`) still let dead-branch elimination prune the arm.
//   - Sub-bundles or undecidable comparisons (unknowns on the L side) →
//     leave dst unfolded (undecidable this walk).
//
// Cursor is left on whichever child we last visited; the caller
// (process_func_case) restores via `move_to_parent`.
void uPass_constprop::fold_case(const std::string& dst) {
  // Resolve the operand at the current cursor to a flat-entry list. Refs to
  // tracked bundles use the existing collect_first_level helper. Dlop
  // literals and scalar refs degrade to a single unnamed scalar entry so
  // `sel case 0b10` (scalar vs scalar literal) folds the same way as the
  // bundle/bundle path. Returns nullopt when the value isn't decidable yet
  // (undeclared ref / no trivial value) so we can defer.
  // Out-param `b` captures the operand's bundle (for the per-field type check);
  // left null for scalar/const operands.
  auto resolve_flat = [this](std::shared_ptr<Bundle const>& b, std::string& nm) -> std::optional<std::vector<Bundle_flat_entry>> {
    if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
      nm = std::string(current_text());  // table name for the per-field declared-type query
      if (auto bun = current_ref_bundle()) {
        b = bun;
        return collect_first_level(bun);
      }
      auto name = current_text();
      if (st().has_trivial(name)) {
        Bundle_flat_entry e;
        e.pos = 0;
        e.value = st().get_trivial(name);
        return std::vector<Bundle_flat_entry>{std::move(e)};
      }
      return std::nullopt;
    }
    if (is_type(Lnast_ntype::Lnast_ntype_const)) {
      Bundle_flat_entry e;
      e.pos = 0;
      e.value = *Dlop::from_pyrope(current_text());
      return std::vector<Bundle_flat_entry>{std::move(e)};
    }
    return std::nullopt;
  };

  std::shared_ptr<Bundle const> lhs_bundle;  // subject
  std::shared_ptr<Bundle const> rhs_bundle;  // pattern
  std::string lhs_name;
  std::string rhs_name;
  if (!move_to_sibling()) {
    return;
  }
  auto lhs_opt = resolve_flat(lhs_bundle, lhs_name);
  if (!move_to_sibling()) {
    return;
  }
  auto rhs_opt = resolve_flat(rhs_bundle, rhs_name);
  if (!lhs_opt || !rhs_opt) {
    return;
  }

  auto lhs_flat = std::move(*lhs_opt);
  auto rhs_flat = std::move(*rhs_opt);

  // `case` is a structural value-match. Attributes (mut/const, type
  // tags, decorations) are stripped by collect_first_level via
  // top_levels(), so only data fields participate — exactly the same
  // contract as `==`. For each rhs entry we find the matching lhs entry
  // and compare values; rhs wildcards (`0sb?`, etc.) make that entry
  // pass trivially. A concrete value mismatch at any rhs entry is a
  // definite false (no "nil softening" — that masked real failures and
  // poisoned downstream `if` cond folding).
  bool defer = false;
  for (const auto& re : rhs_flat) {
    // A scalar pattern entry with no value yet (not a sub-bundle) is undecidable.
    if (re.value.is_invalid() && !re.is_sub_bundle) {
      defer = true;
      continue;
    }

    const Bundle_flat_entry* lmatch = nullptr;
    if (!re.name.empty()) {
      for (const auto& le : lhs_flat) {
        if ((le.name == re.name)) {
          lmatch = &le;
          break;
        }
      }
    } else {
      for (const auto& le : lhs_flat) {
        if (le.name.empty() && le.pos == re.pos) {
          lmatch = &le;
          break;
        }
      }
    }

    if (lmatch == nullptr) {
      store_trivial(dst, *Dlop::create_bool(false));
      return;
    }

    // Typed `case`: when both sides carry a declared field type, the
    // pattern type must be satisfied — `subject.field does pattern.field`. A
    // KNOWN type mismatch (e.g. subject `a:u32` vs pattern `a:bool`) is a
    // definite false even if the values would match a wildcard.
    if (lhs_bundle && rhs_bundle) {
      std::string key = re.name.empty() ? std::to_string(re.pos) : std::string(re.name);
      auto fa = resolve_field_operand(lhs_name, *lhs_bundle, key, /*declared_only=*/true);
      auto fb = resolve_field_operand(rhs_name, *rhs_bundle, key, /*declared_only=*/true);
      if (fa && fb) {
        if (auto r = compute_does(*fa, *fb); r && !*r) {
          store_trivial(dst, *Dlop::create_bool(false));
          return;
        }
      }
    }

    // Nested pattern field: recurse into the sub-bundles (match_case_value
    // applies the same subset/wildcard rules at every level). A concrete scalar
    // subject can never match a tuple pattern → definite false.
    if (re.is_sub_bundle) {
      const std::string key = re.name.empty() ? std::to_string(re.pos) : std::string(re.name);
      if (!lmatch->is_sub_bundle) {
        if (lmatch->value.is_invalid()) {
          defer = true;
          continue;
        }
        store_trivial(dst, *Dlop::create_bool(false));
        return;
      }
      const int r = match_case_value(lhs_bundle ? lhs_bundle->get_bundle(bundle_path::of_string(key)) : nullptr,
                                     rhs_bundle ? rhs_bundle->get_bundle(bundle_path::of_string(key)) : nullptr);
      if (r == 0) {
        store_trivial(dst, *Dlop::create_bool(false));
        return;
      }
      if (r < 0) {
        defer = true;
      }
      continue;
    }

    if (lmatch->is_sub_bundle || lmatch->value.is_invalid()) {
      defer = true;
      continue;
    }

    // A `nil` pattern field is a full value wildcard (07-typesystem.md): it
    // matches any subject value.
    if (re.value.is_nil()) {
      continue;
    }

    if (lmatch->value.same_repr(re.value)) {
      continue;
    }

    // eq_op is three-valued and masks the pattern's unknown (`?`) bits, so a
    // PARTIALLY-defined pattern (`0ub10??`) still enforces its DEFINED bits —
    // unlike a blanket `has_unknowns() → continue`, which would skip the whole
    // field-check and wrongly match on a defined-bit disagreement.
    const Dlop eq_result = *lmatch->value.eq_op(re.value);
    if (eq_result.is_known_false()) {  // defined-bit mismatch
      store_trivial(dst, *Dlop::create_bool(false));
      return;
    }
    if (eq_result.is_known_true()) {
      continue;
    }
    // Unknown eq result: the only disagreement is in the pattern's wildcard
    // positions → a fully/partially masked pattern matches.
    if (re.value.has_unknowns()) {
      continue;
    }
    defer = true;  // subject itself undecidable
  }

  if (defer) {
    return;
  }

  store_trivial(dst, *Dlop::create_bool(true));
}

std::optional<Dlop> uPass_constprop::resolve_current_scalar() const {
  if (is_type(Lnast_ntype::Lnast_ntype_const)) {
    return *Dlop::from_pyrope(current_text());
  }
  if (is_type(Lnast_ntype::Lnast_ntype_ref) && st().has_trivial(current_text())) {
    return st().get_trivial(current_text());
  }
  return std::nullopt;
}

std::optional<std::vector<uPass_constprop::Call_actual>> uPass_constprop::collect_call_actuals() {
  // Delegated to the resolver (pure code motion); constprop supplies
  // its scalar folding for value operands.
  return upass::call_resolver::collect_call_actuals(*lm, st(), function_registry, [this]() { return resolve_current_scalar(); });
}

// Marker pseudo-function handlers. The runner has already moved the cursor
// onto the func_<name> node; each fold_* helper expects the cursor to be on
// a sibling whose next-sibling is the first argument, which `move_to_child`
// (landing on dst-ref) satisfies.
upass::Vote uPass_constprop::process_func_does(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  // Push-form wrapper: the body still walks the node under the cursor
  // (subtree operands — named-field stores / does-operands — don't ride the
  // operand span; dispatch_push saves/restores the cursor).
  (void)dst_name;
  (void)dst;
  (void)src;

  move_to_child();
  std::string dvar(current_text());
  fold_does(dvar);
  move_to_parent();
  return classify_vote();
}

upass::Vote uPass_constprop::process_func_equals(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  // Push-form wrapper (cursor body — see process_func_does).
  (void)dst_name;
  (void)dst;
  (void)src;
  // `a equals b` ≡ `(a does b) and (b does a)`, types included. For two
  // tuples this reduces to structural_equals (same set of top-level keys);
  // for scalars it means identical kind+envelope. Undecidable on either side
  // leaves the result unresolved.
  move_to_child();
  std::string dvar(current_text());
  if (!move_to_sibling()) {
    move_to_parent();
    return classify_vote();
  }
  auto a = resolve_does_operand();
  if (!move_to_sibling()) {
    move_to_parent();
    return classify_vote();
  }
  auto b = resolve_does_operand();
  move_to_parent();
  if (!a || !b) {
    return classify_vote();
  }
  auto ab = compute_does(*a, *b);
  auto ba = compute_does(*b, *a);
  if (ab && ba) {
    store_trivial(dvar, *Dlop::create_bool(*ab && *ba));
  }
  return classify_vote();
}

upass::Vote uPass_constprop::process_func_has(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  // Push-form wrapper: the body still walks the node under the cursor
  // (subtree operands — named-field stores / does-operands — don't ride the
  // operand span; dispatch_push saves/restores the cursor).
  (void)dst_name;
  (void)dst;
  (void)src;

  move_to_child();
  std::string dvar(current_text());
  fold_has(dvar);
  move_to_parent();
  return classify_vote();
}

upass::Vote uPass_constprop::process_func_case(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  // Push-form wrapper: the body still walks the node under the cursor
  // (subtree operands — named-field stores / does-operands — don't ride the
  // operand span; dispatch_push saves/restores the cursor).
  (void)dst_name;
  (void)dst;
  (void)src;

  move_to_child();
  std::string dvar(current_text());
  fold_case(dvar);
  move_to_parent();
  return classify_vote();
}

// Append a tuple/bundle pin's entries to `out` in positional field order
// (bundle_value is keyed by the flat index "0","1",…). Returns false if a key
// is not a plain index or a value isn't a foldable scalar.
static bool ordered_bundle_scalars(const std::unordered_map<std::string, Dlop>& bv, std::vector<Dlop>& out) {
  std::vector<std::pair<int, const Dlop*>> ordered;
  ordered.reserve(bv.size());
  for (const auto& [k, v] : bv) {
    int idx = 0;
    const auto* b = k.data();
    const auto* e = b + k.size();
    auto [p, ec] = std::from_chars(b, e, idx);
    if (ec != std::errc{} || p != e || v.is_invalid() || v.is_string() || v.has_unknowns()) {
      return false;
    }
    ordered.emplace_back(idx, &v);
  }
  std::sort(ordered.begin(), ordered.end(), [](const auto& l, const auto& r) { return l.first < r.first; });
  for (const auto& [idx, v] : ordered) {
    out.emplace_back(*v);
  }
  return true;
}

bool uPass_constprop::try_eval_sum_cell_call(std::string_view dst, const std::vector<Call_actual>& actuals) {
  // Sum cell is not a plain positional add: pin a (pid 0) adds, pin b (pid 1)
  // subtracts (`__sum(a=10, b=3)` == 7). Each pin may carry a tuple of values
  // (`__sum(a=(1,2))` == 3). Collect the two pin groups and delegate to
  // Dlop::sum_op (add-all-a, subtract-all-b), which owns the cell semantics.
  std::vector<spool_ptr<Dlop>> a_vals, b_vals;
  for (std::size_t i = 0; i < actuals.size(); ++i) {
    const auto& a = actuals[i];
    hhds::Port_id pid = a.is_named ? Ntype::get_sink_pid(Ntype_op::Sum, a.name) : static_cast<hhds::Port_id>(i);
    if (pid != 0 && pid != 1) {
      return false;  // Sum only has the add (a) and subtract (b) pins
    }
    auto& group = (pid == 0) ? a_vals : b_vals;
    std::vector<Dlop> vals;
    if (a.is_bundle) {
      if (!ordered_bundle_scalars(a.bundle_value, vals)) {
        return false;
      }
    } else if (a.value.is_invalid() || a.value.is_string() || a.value.has_unknowns()) {
      return false;
    } else {
      vals.push_back(a.value);
    }
    for (const auto& v : vals) {
      group.emplace_back(Dlop::clone(v));
    }
  }

  auto folded = Dlop::sum_op(std::span<const spool_ptr<Dlop>>(a_vals), std::span<const spool_ptr<Dlop>>(b_vals));
  if (!folded || folded->is_invalid()) {
    return false;
  }
  store_trivial(dst, folded);
  return true;
}

bool uPass_constprop::try_eval_mux_cell_call(std::string_view dst, std::string_view op, const std::vector<Call_actual>& actuals) {
  // Unlimited-sink multiplexer / LUT cells. Pins are named (`s` = selector for
  // mux, `p1`..`pN` = ordered values; `p0`/`p1` = table/addr for lut; `p0`..`pN`
  // = the interleaved (control, value) pairs of a hotmux) or positional. Map
  // every actual onto its pid, then delegate to the matching Dlop kernel —
  // which itself handles unknown selector/control/address bits (three-valued
  // ternary merge), so unknowns are passed through rather than pre-filtered.
  const Ntype_op nop = Ntype::get_op(op);

  std::vector<const Dlop*> by_pid;  // indexed by sink pid (pid 0 = sel/table)
  for (std::size_t i = 0; i < actuals.size(); ++i) {
    const auto& a = actuals[i];
    if (a.is_bundle || a.value.is_invalid() || a.value.is_string()) {
      return false;  // unresolved / non-scalar actual: defer the fold
    }
    hhds::Port_id pid;
    if (a.is_named) {
      pid = Ntype::get_sink_pid(nop, a.name);
      if (pid == hhds::Port_invalid) {
        return false;
      }
    } else {
      pid = static_cast<hhds::Port_id>(i);
    }
    if (pid >= by_pid.size()) {
      by_pid.resize(pid + 1, nullptr);
    }
    by_pid[pid] = &a.value;
  }

  // Every pid slot must be filled (contiguous from 0).
  for (const auto* p : by_pid) {
    if (p == nullptr) {
      return false;
    }
  }

  spool_ptr<Dlop> folded;
  if (op == "lut") {
    if (by_pid.size() != 2) {
      return false;
    }
    folded = Dlop::lut_op(*by_pid[0], *by_pid[1]);
  } else if (op == "hotmux") {
    // hotmux: EVERY pid is a cell pin — interleaved (control, value) pairs with
    // an optional trailing default. The builtin therefore spells the cell it
    // names, rather than the packed one-hot selector it used to take.
    if (by_pid.size() < 2) {
      return false;
    }
    std::vector<spool_ptr<Dlop>> pins;
    pins.reserve(by_pid.size());
    for (const auto* p : by_pid) {
      pins.emplace_back(Dlop::clone(*p));
    }
    folded = Dlop::hotmux_op(std::span<const spool_ptr<Dlop>>(pins));
  } else {
    // mux: pid 0 is the selector, pid 1..N the ordered values.
    if (by_pid.size() < 2) {
      return false;
    }
    std::vector<spool_ptr<Dlop>> values;
    values.reserve(by_pid.size() - 1);
    for (std::size_t i = 1; i < by_pid.size(); ++i) {
      values.emplace_back(Dlop::clone(*by_pid[i]));
    }
    folded = Dlop::mux_op(*by_pid[0], std::span<const spool_ptr<Dlop>>(values));
  }

  if (!folded || folded->is_invalid()) {
    return false;
  }
  store_trivial(dst, folded);
  return true;
}

// A concat lane must FIT its declared window: Dlop::concat_op debug-asserts it
// ("concat_op lane does not fit its declared width"), so an over-wide lane
// would ABORT a -c dbg build instead of leaving the node unfolded. The kernel
// measures the BASE plane's signed width; Dlop::get_payload_bits() is that
// count minus the zero sign slot of a non-negative lane, only ever rounded UP
// for unknowns, so this test is always at least as strict as the assert — it
// may decline a fold the kernel would have accepted, never the reverse. A
// negative lane spends its top bit on the sign (that is how -1 lands as 0b111
// in a 3-bit window).
static bool concat_lane_fits(const Dlop& v, int bits) { return v.get_payload_bits() <= bits; }

bool uPass_constprop::check_gate_call_binding(std::string_view fname, const std::vector<Call_actual>& actuals) {
  if (fname.size() < 3 || fname[0] != '_' || fname[1] != '_') {
    return false;
  }
  const auto nop = Ntype::get_op(fname.substr(2));
  // Only the pin-addressed gates: `__memory(cfg)` takes one config tuple, and
  // the other `__` callees (`__fmt`, `__readmemh`, ...) are compiler intrinsics.
  if (nop == Ntype_op::Invalid || nop == Ntype_op::Memory || nop == Ntype_op::Sub || nop == Ntype_op::IO || nop == Ntype_op::AttrSet) {
    return false;
  }
  const auto pins = Ntype::sink_names(nop);
  std::string list;
  for (const auto& pin : pins) {
    list += list.empty() ? pin : ", " + pin;
  }
  for (const auto& a : actuals) {
    if (a.is_named) {
      if (Ntype::is_sink_name(nop, a.name)
          || (Ntype::is_unlimited_sink(nop) && !a.name.empty() && a.name.find_first_not_of("0123456789") == std::string::npos)) {
        continue;
      }
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "fcall-unknown-arg",
          .category = "name",
          .pass = "upass.constprop",
          .message = std::format("unknown argument `{}` in call to `{}`: not a pin of the cell", a.name, fname),
          .span = lm->current_span(),
          .hint = std::format("the pins of `{}` are {} (graph/cell.cpp)", fname, list),
      });
      return true;
    }
    // Positional: the naming exceptions are a single-pin gate, or a bare
    // variable whose name is a pin. (Type-unique matching needs declared types.)
    if (Ntype::has_single_sink(nop) && actuals.size() == 1) {
      continue;
    }
    if (!a.var_name.empty() && Ntype::is_sink_name(nop, a.var_name)) {
      continue;
    }
    livehd::diag::sink().emit(livehd::diag::Diagnostic{
        .severity = livehd::diag::Severity::error,
        .code = "fcall-unnamed-arg",
        .category = "name",
        .pass = "upass.constprop",
        .message = std::format("every argument of the basic gate `{}` must be named with its pin name ({}): an unnamed "
                               "argument is ambiguous",
                               fname, list),
        .span = lm->current_span(),
        .hint = std::format("write `{}({}=...)`; a gate is an ordinary call", fname, pins.empty() ? "pin" : pins.front()),
    });
    return true;
  }
  return false;
}

bool uPass_constprop::try_eval_cell_call(std::string_view dst, std::string_view fname, const std::vector<Call_actual>& actuals) {
  // `__name(...)` direct cell-op call. Strip the `__` prefix and dispatch
  // against the Ntype_op kernel set. Operands are positional and follow the
  // pin order from cell.cpp (see also the LiveHD docs).
  if (fname.size() < 3 || fname[0] != '_' || fname[1] != '_') {
    return false;
  }
  std::string_view op(fname.data() + 2, fname.size() - 2);

  // Multiplexer / LUT cells (unlimited-sink) are addressed by pin name
  // (`s`, `p1`, `p2`, …) rather than positionally, and their Dlop kernels
  // fold even with unknown bits in the selector/address (three-valued ternary
  // merge). Route them through a dedicated handler that maps named pins to pid
  // positions and delegates to the matching Dlop static op.
  if (op == "mux" || op == "hotmux" || op == "lut") {
    return try_eval_mux_cell_call(dst, op, actuals);
  }
  // Sum needs pin-aware folding (a adds, b subtracts) — handled separately.
  if (op == "sum") {
    return try_eval_sum_cell_call(dst, actuals);
  }

  // Build the positional operand list the per-op kernels below expect.
  // Actuals arrive either named (`__div(a=…, b=…)`) or as a single repeated
  // pin carrying a tuple (`__mult(a=(7,1))`). Inputs must be foldable (no
  // unknown bits) — the per-op kernels assume known operands; the
  // mux/hotmux/lut path above is the one that folds unknowns.
  const Ntype_op nop = Ntype::get_op(op);
  std::vector<Dlop> args;
  if (actuals.size() == 1 && actuals[0].is_bundle) {
    // Repeated single-pin tuple (`__mult(a=(7,1))`, `__and(a=(x,y))`, …): the
    // tuple's ordered entries are the operands.
    if (!ordered_bundle_scalars(actuals[0].bundle_value, args)) {
      return false;
    }
  } else {
    // Scalar pins, named or positional. Order by sink pid (cell.cpp pin
    // order) and pack densely: selections use a=0, lo=2, hi=3, value=4.
    std::vector<std::pair<hhds::Port_id, const Dlop*>> slots;
    slots.reserve(actuals.size());
    for (std::size_t i = 0; i < actuals.size(); ++i) {
      const auto& a = actuals[i];
      if (a.is_bundle || a.value.is_invalid() || a.value.is_string() || a.value.has_unknowns()) {
        return false;
      }
      hhds::Port_id pid;
      if (a.is_named) {
        if (nop == Ntype_op::Invalid) {
          return false;
        }
        pid = Ntype::get_sink_pid(nop, a.name);
        if (pid == hhds::Port_invalid) {
          return false;
        }
      } else {
        pid = static_cast<hhds::Port_id>(i);
      }
      slots.emplace_back(pid, &a.value);
    }
    std::stable_sort(slots.begin(), slots.end(), [](const auto& l, const auto& r) { return l.first < r.first; });
    for (const auto& [pid, v] : slots) {
      args.emplace_back(*v);
    }
  }

  auto need_n = [&](std::size_t n) -> bool { return args.size() == n; };
  auto need_min = [&](std::size_t n) -> bool { return args.size() >= n; };

  Dlop result;
  bool matched = false;

  if (op == "mult") {
    if (need_min(1)) {
      Dlop r = args[0];
      for (std::size_t i = 1; i < args.size(); ++i) {
        r = r.mult_op(args[i]);
      }
      result = r;
      matched = true;
    }
  } else if (op == "div") {
    if (need_n(2)) {
      result = *args[0].div_op(args[1]);
      matched = true;
    }
  } else if (op == "rem") {
    // "rem", the Ntype_op::Rem cell name -- NOT "mod". Every other branch here
    // is a cell name (see Ntype::get_op above, which resolves named pins), so a
    // stale "mod" spelling would leave `__rem(a,b)` matching no kernel and
    // silently unfolded.
    if (need_n(2)) {
      result = *args[0].rem_op(args[1]);
      matched = true;
    }
  } else if (op == "and") {
    if (need_min(1)) {
      Dlop r = args[0];
      for (std::size_t i = 1; i < args.size(); ++i) {
        r = r.and_op(args[i]);
      }
      result = r;
      matched = true;
    }
  } else if (op == "or") {
    if (need_min(1)) {
      Dlop r = args[0];
      for (std::size_t i = 1; i < args.size(); ++i) {
        r = r.or_op(args[i]);
      }
      result = r;
      matched = true;
    }
  } else if (op == "xor") {
    if (need_min(1)) {
      Dlop r = args[0];
      for (std::size_t i = 1; i < args.size(); ++i) {
        r = r.xor_op(args[i]);
      }
      result = r;
      matched = true;
    }
  } else if (op == "not") {
    if (need_n(1)) {
      result = args[0].not_op();
      matched = true;
    }
  } else if (op == "ror") {
    if (need_n(1)) {
      result = reduction_integer(*args[0].ror_op());
      matched = true;
    }
  } else if (op == "rand") {
    if (need_n(1)) {
      result = reduction_integer(*args[0].rand_op());
      matched = true;
    }
  } else if (op == "rxor") {
    if (need_n(1)) {
      result = reduction_integer(*args[0].rxor_op());
      matched = true;
    }
  } else if (op == "sext") {
    // Pin a: value, pin b: sign-bit position (passed through as a Dlop).
    if (need_n(2)) {
      result = args[0].sext_op(args[1]);
      matched = true;
    }
  } else if (op == "get_mask") {
    if ((need_n(2) || need_n(3)) && args[1].is_just_i64() && (need_n(2) || args[2].is_just_i64())) {
      const auto lower = args[1].to_just_i64();
      if (lower < 0 || lower >= std::numeric_limits<int>::max()) {
        return false;
      }
      const auto upper = need_n(2) ? lower + 1 : args[2].to_just_i64();
      if (upper <= lower || upper > std::numeric_limits<int>::max()) {
        return false;
      }
      const int lo = static_cast<int>(lower), hi = static_cast<int>(upper);
      result = livehd::eval_get_mask(args[0], lo, hi);
      matched = true;
    }
  } else if (op == "set_mask") {
    // Named cell operands are sorted by graph pin: a, lo, hi, value.
    if ((need_n(3) || need_n(4)) && args[1].is_just_i64() && (need_n(3) || args[2].is_just_i64())) {
      const auto lo = args[1].to_just_i64();
      if (lo < 0 || lo >= std::numeric_limits<int>::max()) {
        return false;
      }
      const auto hi = need_n(3) ? lo + 1 : args[2].to_just_i64();
      if (lo < 0 || hi <= lo || hi > std::numeric_limits<int>::max()) {
        return false;
      }
      result = livehd::eval_set_mask(args[0], args.back(), static_cast<int>(lo), static_cast<int>(hi));
      matched = true;
    }
  } else if (op == "lt") {
    if (need_n(2)) {
      result = *args[0].lt_op(args[1]);
      matched = true;
    }
  } else if (op == "gt") {
    if (need_n(2)) {
      result = *args[0].gt_op(args[1]);
      matched = true;
    }
  } else if (op == "le") {
    if (need_n(2)) {
      result = *args[0].le_op(args[1]);
      matched = true;
    }
  } else if (op == "ge") {
    if (need_n(2)) {
      result = *args[0].ge_op(args[1]);
      matched = true;
    }
  } else if (op == "eq") {
    if (need_n(2)) {
      result = *args[0].eq_op(args[1]);
      matched = true;
    }
  } else if (op == "ne") {
    if (need_n(2)) {
      auto eq = args[0].eq_op(args[1]);
      result = eq->not_op();
      matched = true;
    }
  } else if (op == "shl") {
    if (need_n(2)) {
      result = *args[0].shl_op(args[1]);
      matched = true;
    }
  } else if (op == "sra") {
    if (need_n(2)) {
      result = *args[0].sra_op(args[1]);
      matched = true;
    }
  } else if (op == "concat") {
    // The Concat cell's sinks are INTERLEAVED (value, width) pairs at pids
    // 2i / 2i+1, and `args` is already packed in pid order — so args[2i] is a
    // lane and args[2i+1] its DECLARED window width. A left-fold like `and`/
    // `or` above would assemble every width as if it were a lane, and the
    // binary Dlop::concat_op sizes by SIGNIFICANT bits, which is exactly what a
    // concat window may not be sized by. Hence the n-ary kernel.
    //
    // A width that is not a positive comptime integer leaves the call
    // unfolded rather than guessing: narrowing one window shifts every lane
    // above it.
    if (need_min(2) && (args.size() % 2) == 0) {
      std::vector<Dlop::Concat_lane> lanes;
      lanes.reserve(args.size() / 2);
      for (std::size_t i = 0; i + 1 < args.size(); i += 2) {
        const Dlop& w = args[i + 1];
        if (!w.is_integer() || !w.is_just_i64()) {
          lanes.clear();
          break;
        }
        const auto n = w.to_just_i64();
        if (n <= 0 || n > std::numeric_limits<int>::max() || !concat_lane_fits(args[i], static_cast<int>(n))) {
          lanes.clear();
          break;
        }
        lanes.push_back(Dlop::Concat_lane{&args[i], static_cast<int>(n)});
      }
      if (!lanes.empty()) {
        if (auto r = Dlop::concat_op(std::span<const Dlop::Concat_lane>(lanes.data(), lanes.size())); r && !r->is_invalid()) {
          result = *r;
          matched = true;
        }
      }
    }
  } else {
    // mux / hotmux / lut handled earlier in try_eval_mux_cell_call.
    return false;
  }

  if (!matched || result.is_invalid()) {
    return false;
  }
  store_trivial(dst, result);
  return true;
}

// Resolve a live `import("…")` call against the function registry
// (the LiveHD docs §1/§2). The cursor sits on the const
// "import" callee; the next sibling is the const import string.
//
//   import("unit")        — the whole pub tuple: bind `dst` to a namespace
//                           bundle (value leaves + lambda tree-name strings,
//                           each lambda field carrying a `__pub` kind attr).
//   import("ln:u.tree")   — direct tree ref: bind `dst` to the tree-name
//                           string 'u.tree' (the fcall-ref-const lambda-value
//                           form; `equals` compares these strings — tree-url
//                           identity).
//   import("lg:graph")    — black-box graph ref (the call sites are lowered
//                           at tolg); bound as the string 'lg:graph'.
//
// Resolution consults only the registry (completed in-invocation units +
// loaded ln: forests). A miss records a pending import — pass.upass either
// errors (standalone) or defers the file to the kernel's iterate loop.
void uPass_constprop::process_import_call(const std::string& dst) {
  // Delegated to the resolver; constprop supplies its bookkeeping
  // (pending-import recording for the kernel's whole-file retry, and its
  // store_trivial for scalar url binds).
  upass::call_resolver::process_import_call(
      *lm, st(), function_registry, ambiguous_units_,
      [this](const std::string& text) {
        st().import_pending = true;
        pending_imports_.push_back({std::string(lm->get_top_module_name()), text});
      },
      [this](std::string_view name, const Dlop& v) { store_trivial(name, v); }, dst);
}

void uPass_constprop::fold_std_clog2(std::string_view dst, const std::optional<std::vector<Call_actual>>& actuals) {
  // `std.clog2(x)` (docs 13-stdlib "Built-in `std` namespace"): Verilog
  // `$clog2`, the smallest n with (1 << n) >= x, so std.clog2(1) == 0. Comptime
  // only: it sizes types, it is not a priority encoder.
  const auto fail = [&](std::string_view code, std::string msg, std::string_view hint) {
    livehd::diag::sink().emit(livehd::diag::Diagnostic{
        .severity = livehd::diag::Severity::error,
        .code = std::string{code},
        .category = "type",
        .pass = "upass.constprop",
        .message = std::move(msg),
        .span = lm->current_span(),
        .hint = std::string{hint},
    });
  };
  if (!actuals.has_value() || actuals->size() != 1 || (*actuals)[0].is_named || (*actuals)[0].is_bundle) {
    fail("std-clog2-arity", "`std.clog2(x)` takes exactly one positional argument", "write `std.clog2(N)`");
    return;
  }
  const auto& a = (*actuals)[0];
  if (a.value.is_invalid()) {
    // An unbound generic of a template body is not a value yet; the call is
    // judged again where the body is realized.
    if (in_template_body() && !lm->in_inline_frame()) {
      return;
    }
    const auto what
        = a.var_name.empty() || Lnast::is_tmp(a.var_name) ? std::string{"the argument"} : std::format("`{}`", upass::Lnast_manager::user_name(a.var_name));
    fail("std-clog2-not-comptime", std::format("`std.clog2(x)` needs a positive comptime integer; {} is not a compile-time value", what),
         "`std.clog2` sizes types at compile time: size from a literal, a `comptime const`, or a generic parameter");
    return;
  }
  const auto& x = a.value;
  const auto r = upass::std_clog2(x);
  if (!r) {
    fail("std-clog2-domain", std::format("`std.clog2(x)` needs a positive comptime integer, got {}", x.is_integer() ? x.to_decimal_string() : x.to_pyrope()),
         "`std.clog2` is Verilog `$clog2`, defined for x >= 1 (`std.clog2(1) == 0`)");
    return;
  }
  store_trivial(dst, *r);
}

void uPass_constprop::process_func_call() {
  // Layout: ref(dst), ref(func_name), (const|ref)(arg)...
  // Now strictly the ref-form (built-in typecast callables and user funcs).
  // Pseudo-functions `does/in/has/case/break/continue/return` arrive as
  // dedicated ntypes (process_func_does/in/has/...). The remaining const-form
  // shapes (e.g. `import`) fall through and are left unfolded.
  move_to_child();
  std::string dst(current_text());
  if (!move_to_sibling()) {
    move_to_parent();
    return;
  }

  if (!is_type(Lnast_ntype::Lnast_ntype_ref)) {
    // Dlop-form callee (`import`, `step` — see prp2lnast's make_call;
    // `implies` no longer reaches here, it lowers to `!a or b` in prp2lnast).
    //
    // A live `import("…")` resolves here (dead branches never
    // dispatch, so liveness is exactly "we got here"): the tuple form binds
    // a pub-namespace bundle, the `ln:` url form a lambda tree-name string.
    // Unresolved → recorded for pass.upass (error or kernel defer).
    if (lm->current_raw_text() == "import") {
      process_import_call(dst);
      move_to_parent();
      return;
    }
    // `a..=b step s`: the step amount must be a positive integer (ranges only
    // ascend — see the descending-range check in process_range). It overrides
    // range's baseline `rng_step` (1, stamped in process_range). Build a new
    // value so both iteration and tuple consumers see the stride, and the
    // original range remains unchanged.
    // Layout: ref(dst), const("step"), (const|ref)(range), (const|ref)(amount).
    if (lm->current_raw_text() == "step") {
      if (move_to_sibling()) {  // child2: the range ref
        std::string range_src(current_text());
        if (move_to_sibling()) {  // child3: the step amount
          Dlop amount = current_prim_value();
          // is_integer() first: nil/string would otherwise slip into the sign
          // checks. is_negative/is_known_zero work at any width (no 64-bit cap).
          if (amount.is_integer() && !amount.has_unknowns() && (amount.is_negative() || amount.is_known_zero())) {
            livehd::diag::sink().emit(livehd::diag::Diagnostic{
                .severity = livehd::diag::Severity::error,
                .code = "invalid-range-step",
                .category = "type",
                .pass = "upass.constprop",
                .message = std::format("range step must be a positive integer (got {})", amount.to_decimal_string()),
                .span = lm->current_span(),
                .hint = "ranges only ascend; use a positive step, e.g. `0..=10 step 2`",
            });
          } else if (amount.is_integer() && !amount.has_unknowns()) {
            if (auto rb = st().get_bundle(range_src); rb && !rb->get_attr("rng_s").is_invalid()) {
              st().set(dst, make_range_bundle(dst, rb->get_attr("rng_s"), rb->get_attr("rng_e"), amount));
            }
          }
        }
      }
    }
    move_to_parent();
    return;
  }
  // Read the callee identifier RAW. It is a global function name (a builtin
  // typecast like `string`/`int`/`u8`, a cell op `__sum`, or a registry comb),
  // not a local variable, so it must not pick up the inline-frame rename:
  // current_text() would turn `string` into `inlN_string` while folding an
  // inlined body, and none of the casts/cell-ops below would match — leaving
  // the result tmp unfolded (e.g. an inlined `cputs("…{x}")`'s string() arg).
  std::string fname(lm->current_raw_text());
  const auto cast_type = upass::decl_facts::resolve_typecast(st(), lm->get_lnast().get(), fname, current_text());

  // `wrap`/`sat` narrowing call: copy the `v=` arg value through to
  // the dst tmp. The following `store(lhs, dst)` then carries it to lhs. When
  // narrowing actually changes the value, attributes publishes the narrowed
  // result via runner_fold_fn (which current_prim_value consults first), so
  // this copy-through only matters for the no-op-narrowing case. bitwidth
  // exempts lhs from the overflow check. Codegen (T6) emits get_mask / mux.
  if (fname == "wrap" || fname == "sat") {
    // Attributes dispatches FIRST and binds the NARROWED value on the
    // dst tmp's table slot; never clobber it with the raw `v=` copy-through
    // (the copy only matters for the no-op-narrowing case, where the dst is
    // still unbound here).
    if (st().get_trivial(dst).is_invalid()) {
      if (auto acts = collect_call_actuals()) {
        for (const auto& a : *acts) {
          if (a.is_named && a.name == "v" && !a.value.is_invalid()) {
            store_trivial(dst, a.value);
            break;
          }
        }
      }
    }
    move_to_parent();
    return;
  }

  auto actuals = collect_call_actuals();

  if (fname == "__readmemh" || fname == "__readmemb") {
    // The 2nd actual is the front end's `@readmem…` source-dir descriptor
    // (prp2lnast appends it to `std.readmemh(...)`). `__readmemh` is reachable
    // from source as a bare cell call, so a missing/bogus descriptor is a user
    // error, not an internal invariant: decode it up front and fold only on
    // a valid one.
    std::optional<hlop::Memory_image> source;
    if (actuals && actuals->size() == 2 && !(*actuals)[1].is_named && !(*actuals)[1].is_bundle && (*actuals)[1].value.is_string()) {
      source = hlop::memory_image((*actuals)[1].value.to_string());
    }
    if (!source || (*actuals)[0].is_named || (*actuals)[0].is_bundle || !(*actuals)[0].value.is_string() || (*actuals)[0].value.to_string().empty()) {
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "readmem-filename",
          .category = "type",
          .pass = "upass.constprop",
          .message = "std.readmemh/readmemb requires one nonempty comptime string filename",
          .span = lm->current_span(),
          .hint = "use reg mem:[DEPTH]uWIDTH = std.readmemh(\"image.hex\")",
      });
    } else {
      auto path = std::filesystem::path((*actuals)[0].value.to_string());
      if (path.is_relative()) {
        path = std::filesystem::path(source->path) / path;
      }
      path = std::filesystem::absolute(path).lexically_normal();
      store_trivial(dst, *Dlop::create_string(hlop::memory_image_command(fname == "__readmemh" ? 16 : 2, path.string())));
    }
    move_to_parent();
    return;
  }

  if (fname == upass::std_clog2_callee) {
    fold_std_clog2(dst, actuals);
    move_to_parent();
    return;
  }

  // String-interpolation format directive `__fmt(value, 'spec')`: render
  // `value` per a std::format-style presentation spec (b/o/x/X/d) into a
  // string Dlop. Emitted by prp2lnast for `"{expr:spec}"` chunks and then
  // concatenated by the enclosing `string(...)` call. Defer (leave dst unset)
  // when the value isn't comptime-known yet.
  if (fname == "__fmt") {
    if (actuals.has_value() && actuals->size() == 2 && !(*actuals)[0].is_named && !(*actuals)[1].is_named) {
      const Dlop& val = (*actuals)[0].value;
      const Dlop& spec = (*actuals)[1].value;
      // A STRING value stays unfolded: a runtime DUT field interpolated in a
      // `test` block reaches here as a string placeholder — the sim driver
      // renders it (Slop::to_hex/...), and tolg skips %-test combs, so
      // leaving the call is harmless (vs erroring on a formattable value).
      // A value with UNKNOWN bits DOES fold: `0sb?` is comptime-known, and
      // format_interp_value renders its unknown digits as `?`.
      if (!val.is_invalid() && !val.is_string() && spec.is_string()) {
        store_trivial(dst, *Dlop::from_string(format_interp_value(val, spec.to_string(), lm->current_span())));
      }
    }
    move_to_parent();
    return;
  }

  // docs 04-variables "Range": `tuple(range)` materializes the range as an
  // unnamed tuple; `range(int)` decodes a one-hot integer (bit i set <=> i is
  // in the range; a uniform stride is a stepped range). A tuple cannot be cast
  // to a range, and `range` takes exactly one integer.
  if (fname == "range" || fname == "tuple") {
    const auto cast_error = [&](std::string msg, std::string hint) {
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "range-tuple-cast",
          .category = "type",
          .pass = "upass.constprop",
          .message = std::move(msg),
          .span = lm->current_span(),
          .hint = std::move(hint),
      });
    };
    if (!actuals.has_value() || actuals->size() != 1 || (*actuals)[0].is_named) {
      if (actuals.has_value()) {
        cast_error(std::format("`{}(...)`: typecast not allowed with {} arguments", fname, actuals->size()),
                   fname == "range" ? "`range(x)` takes one one-hot integer" : "`tuple(x)` takes one range or tuple");
      }
      move_to_parent();
      return;
    }
    const auto arg = (*actuals)[0];
    const auto src = arg.var_name.empty() ? nullptr : st().get_bundle(arg.var_name);
    const bool src_is_range = src && !src->get_attr("rng_s").is_invalid();
    if (fname == "tuple") {
      if (src_is_range) {
        auto nb = std::make_shared<Bundle>(dst);
        for (const auto& [k, ep] : src->non_attr_entries()) {
          nb->set(bundle_path::of_string(k), ep.trivial);
        }
        if (nb->unnamed_top_count() > 0) {
          nb->set_value_kind(upass::Kind::tuple);
          st().set(dst, nb);
        }
      } else if (src && is_tuple_shaped(src)) {
        st().set(dst, src);
      } else if (!arg.value.is_invalid()) {
        store_trivial(dst, arg.value);
      }
      move_to_parent();
      return;
    }
    // range(int)
    if (src_is_range) {
      st().set(dst, src);  // already a range
    } else if (src && is_tuple_shaped(src)) {
      cast_error("`range(...)`: a tuple cannot be cast to a range", "only an integer (one-hot encoding) casts to a range; write the range `a..=b` directly");
    } else if (!arg.value.is_invalid()) {
      const Dlop& v = arg.value;
      if (!v.is_integer() || v.has_unknowns() || v.is_negative() || v.is_known_zero()) {
        cast_error(std::format("`range({})`: needs a positive one-hot integer", v.to_pyrope()),
                   "a range casts from a non-negative integer whose set bits are the range's elements (`0ub01_1100` is `2..=4`)");
      } else {
        std::vector<int64_t> bits;
        const int width = v.get_signed_bits() + 1;
        for (int i = 0; i < width && width <= 4096; ++i) {
          if (v.bit_test(i)) {
            bits.push_back(i);
          }
        }
        const int64_t step = bits.size() > 1 ? bits[1] - bits[0] : 1;
        bool uniform = !bits.empty();
        for (size_t i = 1; i < bits.size(); ++i) {
          uniform = uniform && (bits[i] - bits[i - 1] == step);
        }
        if (!uniform) {
          cast_error(std::format("`range({})`: the set bits do not form a range", v.to_pyrope()),
                     "a one-hot integer is a range only when its set bits are evenly spaced");
        } else {
          st().set(dst, make_range_bundle(dst, *Dlop::create_integer(bits.front()), *Dlop::create_integer(bits.back()), *Dlop::create_integer(step)));
        }
      }
    }
    move_to_parent();
    return;
  }

  // Direct cell-op call: `__sum(a, b)`, `__hotmux(c0, v0, c1, v1, …)`, … —
  // every Ntype_op cell can surface in Pyrope as `__name(...)` and gets
  // folded here when all actuals are comptime-known. See cell.hpp for the
  // canonical names.
  if (actuals.has_value() && check_gate_call_binding(fname, *actuals)) {
    move_to_parent();
    return;
  }
  if (actuals.has_value() && try_eval_cell_call(dst, fname, *actuals)) {
    move_to_parent();
    return;
  }

  // Enumerate known typecast dispatch (shared name classifier so the runtime
  // hardware lowering in upass.runner stays in lock-step — see range_bits.hpp).
  enum class Cast { none, to_signed, to_uint, to_string, to_sized, to_bool };
  Cast kind = Cast::none;
  bool sized_sig = false;  // true for sN, false for uN
  int sized_bits = 0;
  if (const auto& tc = cast_type) {
    switch (tc->kind) {
      case upass::Typecast_kind::to_signed: kind = Cast::to_signed; break;
      case upass::Typecast_kind::to_uint  : kind = Cast::to_uint; break;
      case upass::Typecast_kind::to_string: kind = Cast::to_string; break;
      case upass::Typecast_kind::to_bool  : kind = Cast::to_bool; break;
      case upass::Typecast_kind::to_sized:
        kind = Cast::to_sized;
        sized_sig = tc->sized_signed;
        sized_bits = tc->sized_bits;
        break;
    }
  }
  if (kind == Cast::none) {
    // Enum string-cast `E("a")` / hierarchical `E3("l1.l1b")`: `fname` is the
    // enum type and the lone positional string actual is a (possibly dotted)
    // member path. Resolve it against the enum bundle exactly as a `.`-access
    // (process_tuple_get) does — bind dst to the leaf carrier so its
    // `__enumentry` identity + scalar survive for ==/string()/in. Works in any
    // position (inline, reassignment, declaration), unlike the runner's
    // construction splice which only fires on a declaration RHS.
    if (actuals.has_value() && actuals->size() == 1 && !(*actuals)[0].is_named && (*actuals)[0].value.is_string()) {
      const std::string member = strip_pyrope_quotes((*actuals)[0].value.to_pyrope());
      const std::string key = fname + "." + member;  // member may itself contain '.'
      if (st().has_bundle(key)) {
        if (auto sub = st().get_bundle(key); enum_identity_of(sub) != nullptr) {
          st().set(dst, sub);
          move_to_parent();
          return;
        }
      }
    }
    move_to_parent();
    return;
  }

  std::vector<Dlop> args;
  if (!actuals.has_value()) {
    move_to_parent();
    return;
  }
  args.reserve(actuals->size());
  for (const auto& actual : *actuals) {
    if (actual.is_named) {
      move_to_parent();
      return;
    }
    // An enum-value actual stringifies as its identity name ("Color.Red"),
    // never its raw encoding — `string(E3.l1)` and `"{y}"` interpolation.
    if (kind == Cast::to_string && !actual.var_name.empty()) {
      if (const auto* id = enum_identity_of(st().get_bundle(actual.var_name)); id != nullptr) {
        args.push_back(*id);
        continue;
      }
    }
    // A comptime TUPLE/struct operand stringifies to its Pyrope textual form
    // (`(3,4)`, `(a=1,b=2)`, empty `()`). The docs: `format`/`string` converts
    // any tuple to a string, and `"{t}"` interpolation lowers to this string()
    // concat. A scalar has a valid `actual.value` and takes the value path
    // below; only a non-scalar (tuple) or a runtime value lands here, and
    // stringify_bundle yields nullopt for the latter (then we bail like before).
    if (kind == Cast::to_string && actual.value.is_invalid() && !actual.var_name.empty()) {
      const auto bundle = st().get_bundle(actual.var_name);
      if (lm->get_lnast()->is_test() && bundle && !bundle->has_named_top() && bundle->unnamed_top_count() == 0) {
        move_to_parent();
        return;  // a runtime scalar can have an empty elaboration bundle
      }
      if (auto s = stringify_bundle(bundle); s.has_value()) {
        args.push_back(*s);
        continue;
      }
    }
    // A hierarchical enum PARENT (`int(Animal.bird)`) has no lone scalar — its
    // own bit-encoding lives in the `enumval` attr. Recover it for numeric casts.
    if (actual.value.is_invalid() && kind != Cast::to_string && !actual.var_name.empty()) {
      if (Dlop ev = enum_scalar_of(st().get_bundle(actual.var_name)); !ev.is_invalid()) {
        args.push_back(ev);
        continue;
      }
    }
    if (actual.value.is_invalid()) {
      move_to_parent();
      return;
    }
    args.push_back(actual.value);
  }
  // A `signed`/`unsigned` REINTERPRET needs the originating variable's declared
  // width (it operates only on a fully-typed input); capture its name now (the
  // value-only `args` pipeline below drops it).
  const std::string cast_arg_var = (actuals->size() == 1 && !(*actuals)[0].is_named) ? (*actuals)[0].var_name : std::string{};
  move_to_parent();

  // Parse a scalar from either a string (re-parse its textual content) or an
  // already-numeric Dlop. Returns invalid on parse failure.
  // `to_pyrope()` on a string renders as `'content'`; strip the single-quote
  // wrappers before re-parsing so `Dlop::from_pyrope("3")` (an int) is
  // produced rather than `Dlop::from_pyrope("'3'")` (a string round-trip).
  auto to_scalar = [](const Dlop& a) -> Dlop {
    if (!a.is_string()) {
      return a;
    }
    try {
      return *Dlop::from_pyrope(strip_pyrope_quotes(a.to_pyrope()));
    } catch (...) {
      return *Dlop::invalid();
    }
  };

  Dlop result;
  int reinterpret_bits = 0;       // signed/unsigned reinterpret: the recovered input width
  bool reinterpret_sign = false;  // and its new sign tag (for the typespec stamp below)
  if (kind == Cast::to_string) {
    auto stringified = stringify_concat_trivials(args);
    if (!stringified.has_value()) {
      return;  // unknown bits in some arg — leave dst unset (unresolved this walk)
    }
    result = *stringified;
  } else {
    if (args.size() != 1) {
      return;
    }  // unsupported arity
    // docs 04-variables "Boolean": a string input is valid only for ("0", "1",
    // "-1", "true", "TRUE", "t", "false", "FALSE", "f"); anything else raises
    // an assertion failure. "Integer or Signed": the string must be a validly
    // formatted Pyrope number, or an assertion is raised.
    const bool arg_is_string = args.front().is_string();
    Dlop v;
    if (arg_is_string && kind == Cast::to_bool) {
      const std::string text = strip_pyrope_quotes(args.front().to_pyrope());
      if (text == "1" || text == "-1" || text == "true" || text == "TRUE" || text == "t") {
        v = *Dlop::create_bool(true);
      } else if (text == "0" || text == "false" || text == "FALSE" || text == "f") {
        v = *Dlop::create_bool(false);
      } else {
        livehd::diag::sink().emit(livehd::diag::Diagnostic{
            .severity = livehd::diag::Severity::error,
            .code = "cast-bad-string",
            .category = "type",
            .pass = "upass.constprop",
            .message = std::format("`{}(\"{}\")`: the string is not a boolean spelling", fname, text),
            .span = lm->current_span(),
            .hint = "a string casts to Bool only as \"0\", \"1\", \"-1\", \"true\", \"TRUE\", \"t\", \"false\", \"FALSE\" or \"f\"",
        });
        return;
      }
    } else {
      v = to_scalar(args.front());
    }
    if (arg_is_string && (kind == Cast::to_sized) && (v.is_invalid() || v.is_string())) {
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "cast-bad-string",
          .category = "type",
          .pass = "upass.constprop",
          .message = std::format("`{}({})`: the string is not a valid Pyrope number", fname, args.front().to_pyrope()),
          .span = lm->current_span(),
          .hint = "an integer cast of a string needs a validly formatted Pyrope number (e.g. \"12\", \"0x1f\")",
      });
      return;
    }
    if (v.is_invalid()) {
      return;
    }
    if (kind == Cast::to_uint || kind == Cast::to_signed) {
      // `signed`/`unsigned` REINTERPRET (Verilog $signed/$unsigned): keep the
      // input's bits and width, flip only the sign tag. Operates ONLY on a
      // fully-typed input (a known bit width). A `uN` value reinterpreted signed
      // reads bit N-1 as a sign (0xFF:u8 -> -1:s8); a negative `sN` value
      // reinterpreted unsigned wraps to its magnitude (-1:s8 -> 255:u8).
      const bool want_signed = (kind == Cast::to_signed);
      if (v.is_string()) {
        result = Dlop::nil();
      } else if (v.is_bool() && !v.has_unknowns()) {
        // a bool is a 1-bit value: unsigned(bool) -> {0,1}; signed(bool) -> {0,-1}.
        result = *Dlop::from_pyrope(v.is_known_true() ? (want_signed ? "-1" : "1") : "0");
        reinterpret_bits = 1;
        reinterpret_sign = want_signed;
      } else if (v.is_bool()) {
        // A bool with unknown bits (a compare over a poison/X-init value —
        // e.g. a cone statement reading a net whose driver emits later):
        // the reinterpret is a 1-bit unknown, not a type error.
        result = *Dlop::from_pyrope(want_signed ? "0sb?" : "0ub?");
        reinterpret_bits = 1;
        reinterpret_sign = want_signed;
      } else {
        uint32_t W = 0;
        if (!cast_arg_var.empty()) {
          if (auto f = upass::decl_facts::lookup(st(), lm->get_lnast().get(), cast_arg_var); f) {
            W = f->bits;
          }
        }
        if (W == 0 && !cast_arg_var.empty() && enum_identity_of(st().get_bundle(cast_arg_var)) != nullptr) {
          // Enum values have a concrete integer encoding even when no sized
          // annotation was written. Include its sign bit so signed(Enum.x)
          // preserves a positive encoding; explicitly sized entries use the
          // declared width above.
          W = static_cast<uint32_t>(std::max<int64_t>(1, v.get_signed_bits()));
        }
        if (W == 0 && v.has_unknowns()) {
          // A value with unknown bits (a compare/expression over a poison/X
          // init — e.g. a relocated cone statement reading a net whose driver
          // emits later): its ?-pattern already has a definite width, so
          // reinterpret within it instead of erroring — the unknowns stay
          // unknowns either way.
          W = static_cast<uint32_t>(std::max<int64_t>(1, v.get_payload_bits()));
        }
        if (W == 0) {
          livehd::diag::sink().emit(livehd::diag::Diagnostic{
              .severity = livehd::diag::Severity::error,
              .code = "cast-not-typed",
              .category = "type",
              .pass = "upass.constprop",
              .message = std::format("`{}(...)` reinterpret needs a fully-typed input (a known bit width)", fname),
              .span = lm->current_span(),
              .hint = "give the operand a sized type (`:U<N>`/`:S<N>`) before reinterpreting its sign",
          });
          return;
        }
        result = want_signed ? upass::bitwidth::wrap_to_signed(v, W) : upass::bitwidth::wrap_to_unsigned(v, W);
        reinterpret_bits = static_cast<int>(W);
        reinterpret_sign = want_signed;
      }
    } else if (kind == Cast::to_bool) {
      // `bool(int)` == (v != 0); `bool(true/false)` is identity. Per
      // 04-variables.md a typecast from an undefined (`?`) or `nil` value is a
      // cast error. (A string operand was already re-parsed by to_scalar above.)
      if (v.is_bool()) {
        result = v;
      } else if (v.has_unknowns() || v.is_nil()) {
        livehd::diag::sink().emit(livehd::diag::Diagnostic{
            .severity = livehd::diag::Severity::error,
            .code = "cast-undefined-bool",
            .category = "type",
            .pass = "upass.constprop",
            .message = std::format("`{}(...)` of an undefined/nil value has no boolean meaning", fname),
            .span = lm->current_span(),
            .hint = "a boolean cast needs a defined value; compare explicitly (`x != 0`) instead",
        });
        return;
      } else {
        result = *Dlop::create_bool(!v.is_known_zero());
      }
    } else {
      // sized constructor `uN(v)` / `sN(v)`: a CHECKED cast — the value must
      // provably FIT the target envelope. Overflow is a COMPILE ERROR (use
      // `wrap`/`sat` to drop bits), never a silent truncation.
      if (v.is_string()) {
        result = Dlop::nil();
      } else if (v.is_bool() && !v.has_unknowns()) {
        // bool → sized, per the target signedness: `s8(true) == -1` (1-bit
        // signed all-ones, like `int`), `u8(true) == 1` (unsigned magnitude).
        result = *Dlop::from_pyrope(v.is_known_true() ? (sized_sig ? "-1" : "1") : "0");
      } else {
        const Dlop tmax = upass::max_from_bits(static_cast<uint32_t>(sized_bits), sized_sig);
        const Dlop tmin = upass::min_from_bits(static_cast<uint32_t>(sized_bits), sized_sig);
        if (v.gt_op(tmax)->is_known_true() || v.lt_op(tmin)->is_known_true()) {
          livehd::diag::sink().emit(livehd::diag::Diagnostic{
              .severity = livehd::diag::Severity::error,
              .code = "cast-overflow",
              .category = "type",
              .pass = "upass.constprop",
              .message = std::format("value {} does not fit the `{}` cast range [{}, {}]", v.to_decimal_string(), fname, tmin.to_decimal_string(),
                                     tmax.to_decimal_string()),
              .span = lm->current_span(),
              .hint = "a sized cast (`U<N>`/`S<N>`) is checked, not truncating; use a `wrap` or `sat` "
                      "prefix to drop bits intentionally",
          });
          return;  // dst left unbound (the call site is now an error)
        }
        result = v;  // fits → value-preserving
      }
    }
  }

  store_trivial(dst, result);

  // A sized cast (`u8(1)`) OR a signed/unsigned reinterpret TYPES its result —
  // not a bare literal — so the generics inference and `.[max]` reads key on the
  // declared envelope. Stamp the dst entry's declared range (width + sign).
  int type_bits = 0;
  bool type_sign = false;
  if (kind == Cast::to_sized && sized_bits > 0) {
    type_bits = sized_bits;
    type_sign = sized_sig;
  } else if ((kind == Cast::to_signed || kind == Cast::to_uint) && reinterpret_bits > 0) {
    type_bits = reinterpret_bits;
    type_sign = reinterpret_sign;
  }
  // Not under an uncertain if-arm: one arm's bit-select force / sized cast
  // must not become the target's DECLARED envelope (a sibling arm's wider
  // legal write would then fail the declared-fit check).
  if (type_bits > 0 && !result.is_string() && !result.is_nil() && !st().in_uncertain_scope()) {
    if (auto b = st().get_bundle_for_write(dst); b && (b->is_empty() || b->has_trivial(bundle_path::of_string("0")))) {
      Bundle::Entry e = b->get_entry(bundle_path::of_string("0"));
      e.immutable = false;
      e.kind = upass::Kind::integer;
      e.decl_max = upass::max_from_bits(static_cast<uint32_t>(type_bits), type_sign);
      e.decl_min = upass::min_from_bits(static_cast<uint32_t>(type_bits), type_sign);
      b->set(bundle_path::of_string("0"), std::move(e));
    }
  }
  // A `bool(...)` result is boolean-kinded, not an integer literal — stamp the
  // bundle value kind so `z:bool = bool(x)` is a bool==bool bind (typecheck
  // reads value_kind first), not an int↔bool mismatch.
  if (kind == Cast::to_bool && result.is_bool()) {
    if (auto b = st().get_bundle_for_write(dst); b) {
      b->set_value_kind(upass::Kind::boolean);
    }
  }
}

void uPass_constprop::process_range() {
  // Layout: ref(dst), (const|ref)(start), (const|ref)(end)
  // Resolve start/end and stash on dst's binding attrs. When either side
  // is unknown, leave the entry absent (unresolved this walk). For
  // `x[a..]` / `x[..]`, prp2lnast emits the open end as the literal pyrope
  // `nil`, which round-trips as a string Dlop — process_tuple_get treats
  // that sentinel as "to source's last index".
  //
  // For closed `lo..=hi` ranges with concrete integer bounds, also
  // materialize a positional tuple bundle so `cassert (2..=4) == (2,3,4)`
  // folds via compare_bundles_eq.
  move_to_child();
  auto dst = std::string(current_text());

  if (!move_to_sibling()) {
    move_to_parent();
    return;
  }
  Dlop start = current_prim_value();
  if (!move_to_sibling()) {
    move_to_parent();
    return;
  }
  Dlop end = current_prim_value();
  move_to_parent();

  if (start.is_invalid() || end.is_invalid()) {
    return;
  }

  // Pyrope ranges must ascend (04-variables.md): a descending range is a
  // compile error ("5 never reaches 0" — `5..=0` can't count up to its end).
  // `..<` / `..+` lower to an inclusive end before this node, so every
  // descending source form lands here as end < start. is_integer() is the
  // load-bearing gate: the open-end sentinel (`x[a..]` → nil end) and string
  // bounds must not reach the subtraction, and nil reads as 0 — which would
  // flag every `a..` with a > 0. Skip deferred-template
  // bodies (in_template_body): there unbound params can fold a bogus
  // descending range as an optimization artifact, not a user mistake — the
  // genuine error still surfaces when the body is realized at a call site.
  //
  // An EMPTY exclusive range (`first..<first`, `first..+0`) lowers to
  // end == start-1 — a valid zero-element range, not a descending one (e.g.
  // `for i in 0..<n` with n==0 → range(0,-1) iterates zero times). Only
  // end <= start-2 is truly descending (`5..=0` → delta -5), so gate on
  // `(end - start) + 1 < 0` rather than `(end - start) < 0`.
  if (start.is_integer() && end.is_integer() && !start.has_unknowns() && !end.has_unknowns()
      && end.sub_op(start)->add_op(*Dlop::create_integer(1))->is_negative()) {
    if (!in_template_body()) {
      livehd::diag::Span span = lm->current_span();
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "invalid-descending-range",
          .category = "type",
          .pass = "upass.constprop",
          .message = std::format("invalid descending range: {} never reaches {} (only ascending ranges are allowed)", start.to_decimal_string(),
                                 end.to_decimal_string()),
          .span = std::move(span),
          .hint = "swap the bounds so the range ascends, e.g. `0..=5`",
      });
    }
    return;  // do not register the bounds — downstream folds would be nonsense
  }

  st().set(dst, make_range_bundle(dst, start, end, *Dlop::create_integer(1)));
}

void uPass_constprop::process_tuple_get() {
  // Read: dst = src[field]
  // Build the symbol-table key as "src.field" and propagate the stored value.
  move_to_child();
  auto dst = std::string(current_text());

  move_to_sibling();
  auto src = std::string(current_text());              // source tuple variable
  auto src_raw = std::string(lm->current_raw_text());  // un-renamed source (inline-frame free vars)
  note_var_span(src);                                  // read source var, at this access line

  if (!move_to_sibling()) {
    move_to_parent();
    return;  // no field — nothing to propagate
  }

  // A test-block instance handle (`mut d = dut`; Symbol_table::instance_handles)
  // is not a tuple: `d.o` reads the design at run time. Nothing folds, and a
  // name that is not a port may still be its state (`d.r`), which the sim
  // driver resolves. The runner stashed the ports' declared facts.
  if (st().instance_handles.contains(src)) {
    move_to_parent();
    return;
  }

  // Range-indexed tuple_get on a string folds inline (`x[1..=2]` / `x[1..]`).
  // Same path also handles integer source for bit-slicing (`b[0..<4]`):
  // detect: exactly one field operand which is a ref bound by a prior
  // `range` LNAST node.
  if (is_type(Lnast_ntype::Lnast_ntype_ref) && is_last_child()) {
    const auto range_b = st().get_bundle(current_text());
    if (range_b && !range_b->get_attr("rng_s").is_invalid() && st().has_trivial(src)) {
      const auto& src_val = st().get_trivial(src);
      const Dlop start = range_b->get_attr("rng_s");
      const Dlop end_lc = range_b->get_attr("rng_e");
      if (src_val.is_string() && start.is_just_i64()) {
        const auto start_idx = static_cast<size_t>(start.to_just_i64());
        std::string body = strip_pyrope_quotes(src_val.to_pyrope());
        size_t len = body.size();
        bool open = end_lc.is_nil();  // open-end sentinel for `x[a..]`
        if (!open && !end_lc.is_just_i64()) {
          move_to_parent();
          return;
        }
        size_t end_i = open ? (len == 0 ? 0 : len - 1) : static_cast<size_t>(end_lc.to_just_i64());
        if (start_idx <= len && end_i + 1 <= len && start_idx <= end_i + 1) {
          store_trivial(dst, Dlop::from_string(body.substr(start_idx, end_i - start_idx + 1)));
          move_to_parent();
          return;
        }
      }
      // Integer bit-slice via the same range→value synthesis used by get_mask.
      // Delegate to Dlop (get_mask_op): unknown source bits are sliced
      // bit-precisely, so only non-values (invalid/string) are skipped.
      if (is_numeric(src_val)) {
        const Dlop result = apply_range_mask(src_val, start, end_lc);
        if (!result.is_invalid()) {
          store_trivial(dst, result);
          move_to_parent();
          return;
        }
      }
    }
  }

  // Accumulate field path: each child after src appends ".field" to the key.
  // LNAST const text is the pyrope-syntactic form (`"0"`, `"'b'"`, `"\"hi\""`),
  // not the field name. Parse and use Dlop::to_field() so integers render
  // as their decimal and strings drop their surrounding quotes — making
  // `t[0]`, `t['b']` and `t["foo"]` resolve uniformly to the bare-name
  // stored key in the bundle.
  std::string key = src;
  std::string first_seg;        // first (top-level) field segment, canonicalized
  bool first_is_index = false;  // numeric (positional) vs named
  bool first_captured = false;
  do {
    std::string seg;
    if (is_type(Lnast_ntype::Lnast_ntype_const)) {
      auto v = Dlop::from_pyrope(current_text());
      if (!v || v->is_invalid()) {
        move_to_parent();
        return;
      }
      seg = v->to_field();
    } else if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
      // Runtime index: must be a known constant to fold statically.
      const auto idx = st().get_trivial(current_text());
      if (idx.is_invalid() || idx.is_nil() || idx.has_unknowns()) {
        // A runtime entry read of a 1-D array keeps the element's declared
        // type (a `[N]Bool` entry is a Bool, a `[N]U1` entry a U1), as a
        // constant index does (CL2 f: `U1(q[i])` had no typed operand).
        if (!first_captured && is_last_child()) {
          note_array_entry_read(dst, src);
        }
        move_to_parent();
        return;  // can't fold unknown index — leave runtime accesses unchecked
      }
      seg = idx.to_field();  // decimal for integers (any width), bare name for strings
    } else {
      move_to_parent();
      return;  // unhandled field type
    }
    // Positional iff the canonical key is a decimal (`t[0]` → "0"); a name like
    // `t.b` canonicalizes to "b" (NOT a digit) even though a 1-char literal
    // parses as a char-integer. The bundle key is the discriminator.
    const bool seg_is_index = !seg.empty() && seg.find_first_not_of("0123456789") == std::string::npos;
    if (!first_captured) {
      first_seg = seg;
      first_is_index = seg_is_index;
      first_captured = true;
    }
    key += '.';
    key += seg;
  } while (!is_last_child() && move_to_sibling());

  move_to_parent();

  // A constant-index lane of a 1-D array has the element's type exactly as a
  // runtime index does (a register or port lane holds no folded value whose
  // facts could carry it).
  if (first_captured && first_is_index && key.size() == src.size() + 1 + first_seg.size()) {
    note_array_entry_read(dst, src);
  }

  // Bundle-access check: the (comptime-known) top-level key must be a valid
  // index/field of `src`'s bundle; an all-index nested path (`b[2][10]`)
  // must also resolve through every inner dimension.
  if (first_captured) {
    check_tuple_access(src, first_seg, first_is_index);
    if (key.size() > src.size() + 1) {
      check_nested_tuple_access(src, key.substr(src.size() + 1));  // the field path, sans "src."
    }
    // Feeds the unset-unused-field warning ("was read" evidence), keyed by
    // the UNIT the sweep reports for (an inline frame reads its callee tree).
    st().field_touched.insert(Symbol_table::field_touch_key(lm->unit_lnast()->get_top_module_name(), key));
  }

  // For a NAMED access, capture src's bundle so we can tell "absent named field
  // on a resolved tuple" apart from the single-output-callee scalar fallback
  // further below. A bundle with a NAMED top-level field is a tuple even when
  // that is its only field (`(const x = a)`, a one-member import namespace):
  // its absent fields are absent. A single-output callee result is
  // positional, never named.
  const auto src_bundle = (first_captured && !first_is_index) ? st().get_bundle(src) : nullptr;
  const bool named_field_absent
      = src_bundle && !src_bundle->is_empty() && (!src_bundle->is_scalar() || src_bundle->has_named_top()) && !src_bundle->has_top_named(first_seg);

  // A Sub instance result (`const c = inc(a=x)`) holds no value here, but its
  // fields are exactly the callee's outputs (Symbol_table::sub_output_names):
  // any other name is absent at the read, even where nothing uses the value.
  if (first_captured && !first_is_index && !named_field_absent) {
    // A field names an output, a tuple output's leaf (`out.tag`) or a level
    // above flattened leaves (`cmd` of `cmd.op`).
    const auto dotted_prefix
        = [](std::string_view outer, std::string_view inner) { return inner.size() > outer.size() && inner.starts_with(outer) && inner[outer.size()] == '.'; };
    const auto unquote
        = [](std::string_view name) { return name.size() >= 2 && name.front() == '`' && name.back() == '`' ? name.substr(1, name.size() - 2) : name; };
    const auto fseg = unquote(first_seg);
    // A call bound to one name is its value (owner ruling 2026-12-02): when the
    // one output W is a tuple, `p` IS that tuple, so the instance spelling `p.W`
    // is an error (owner 2026-12-02: no alias) unless W is also a field of it.
    if (const auto on = st().sub_output_names.find(src); on != st().sub_output_names.end()) {
      std::string wrapper;
      bool one = true;
      bool unwrapped = false;
      for (const auto& o : on->second) {
        const auto uo = unquote(o);
        const auto dot = uo.find('.');
        if (dot == std::string_view::npos) {
          continue;
        }
        const auto top = std::string(uo.substr(0, dot));
        if (!wrapper.empty() && wrapper != top) {
          one = false;
        }
        wrapper = top;
      }
      // Only a read of the field `W` itself can be the error: skip the rest (quadratic in the outputs) for every other
      // field, it was 5% of minion's compile.
      const bool reads_wrapper = !wrapper.empty() && fseg == wrapper;
      const std::string prefix = reads_wrapper ? wrapper + "." : std::string{};
      // An undotted entry is the runner's unwrapped alias of `W.<entry>` only when
      // that leaf exists; otherwise it is a real output (several outputs).
      for (const auto& o : on->second) {
        if (!reads_wrapper || !one) {
          break;
        }
        const auto uo = unquote(o);
        if (uo.find('.') != std::string_view::npos) {
          continue;
        }
        const bool alias = std::any_of(on->second.begin(), on->second.end(), [&](const std::string& o2) {
          const auto u2 = unquote(o2);
          return u2.size() == prefix.size() + uo.size() && u2.starts_with(prefix) && u2.ends_with(uo);
        });
        if (alias) {
          unwrapped = true;
        } else {
          one = false;
        }
      }
      const bool wrapper_is_field
          = reads_wrapper && std::any_of(on->second.begin(), on->second.end(), [&](const std::string& o) { return unquote(o) == wrapper; });
      if (one && unwrapped && reads_wrapper && !wrapper_is_field) {
        const std::string& shown = src_raw.empty() ? src : src_raw;
        livehd::diag::sink().emit(livehd::diag::Diagnostic{
            .severity = livehd::diag::Severity::error,
            .code = "call-value-field",
            .category = "type",
            .pass = "upass.constprop",
            .message = std::format("`{}` is the value of its call: the tuple its one output `{}` returns, which has no field `{}`", shown, wrapper, wrapper),
            .span = lm->current_span(),
            .hint = std::format("drop `.{}`: read `{}.<field>` (a call bound to one name is its value, 06-functions "
                                "\"Binding return values\")",
                                wrapper, shown),
        });
        // No nil result: a speculative pass may roll the diagnostic back, and a
        // nil left behind would surface as an unrelated error (negative shift).
      }
    }
    if (const auto on = st().sub_output_names.find(src);
        on != st().sub_output_names.end() && std::none_of(on->second.begin(), on->second.end(), [&](const std::string& o) {
          return unquote(o) == fseg || dotted_prefix(fseg, o) || dotted_prefix(o, fseg);
        })) {
      std::string outs;
      for (const auto& o : on->second) {
        absl::StrAppend(&outs, outs.empty() ? "" : ", ", unquote(o));
      }
      // A compiler-temp handle is an unnamed call result (a destructure slot
      // that matches no output): name the call and the `slot=field` rename.
      const auto cit = Lnast::is_tmp(src) ? st().call_result_callee.find(src) : st().call_result_callee.end();
      const bool by_call = cit != st().call_result_callee.end();
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "unknown-field",
          .category = "type",
          .pass = "upass.constprop",
          .message = by_call ? std::format("unknown field `{}` on the result of `{}(…)`", first_seg, cit->second)
                             : std::format("unknown field `{}` on instance `{}`", first_seg, src_raw.empty() ? src : src_raw),
          .span = lm->current_span(),
          .hint = by_call ? std::format("the result of `{}(…)` has fields: {}. A destructure slot binds the same-named "
                                        "field; rename it with `({}=<field>, …)` or read `.<field>` (no by-position binding)",
                                        cit->second, outs, first_seg)
                          : std::format("the instance's fields are its outputs: {}", outs),
      });
      store_trivial(dst, *Dlop::nil());
      return;
    }
  }

  // A lane of a Sub instance's single ARRAY output (`h[0]` of `-> (rows:[2]U8)`):
  // never the handle's own whole-port scalar slot, whose facts (the packed
  // port's range) `h.0` used to pick up. Keep the runtime value, like any other
  // lane; lnast.tolg reads the lane and upass.bitwidth bounds it by the element
  // type (Symbol_table::sub_array_output_elems).
  if (first_captured && first_is_index && st().sub_array_output_elems.contains(src)) {
    if (st().has_trivial(src)) {
      store_trivial(dst, st().get_trivial(src));
    }
    return;
  }

  // Enum entry read (`Mammal.rat`, `Color.Red`): alias the CARRIER bundle —
  // its `__enumentry` identity attr is what enum-aware `in` / `string()` /
  // interpolation read. The trivial path below would copy only the raw
  // encoding and lose the identity (one-hot values collide across enums).
  if (st().has_bundle(key)) {
    if (auto sub_bundle = st().get_bundle(key); enum_identity_of(sub_bundle) != nullptr) {
      bool local_changed = !st().has_bundle(dst) || st().get_bundle(dst) != sub_bundle;
      if (local_changed) {
        st().set(dst, sub_bundle);
      }
      return;
    }
  }

  // Propagate trivial value if available; fall back to bundle propagation.
  if (st().has_trivial(key)) {
    store_trivial(dst, st().get_trivial(key));
    // Remember the extraction origin: a later `type_spec(tmp, T)` /
    // `declare(tmp, …, mode)` (typed tuple-literal field) back-flows its
    // facts to the source field via this (runner bake reads tget_origin).
    st().tget_origin.insert_or_assign(dst, key);
    // Extraction rides the field's typed facts onto the read tmp,
    // mirroring construction's wholesale entry copies, so a bundle-backed
    // lookup_type_info answers for `t.a`-style reads (`.[bits]` derivation).
    if (auto sb = st().get_bundle(src); sb && key.size() > src.size() + 1) {
      const auto fpath = std::string_view(key).substr(src.size() + 1);
      // An extracted scalar keeps resolved field attributes when it is later
      // aliased. Copy inherited user metadata first, then field overrides.
      // An array's SHAPE attrs (`__array_size`, `__elem_max`, ...) describe the
      // aggregate, never one of its scalars: an element read that carried them
      // looked like a shape-only array to later packing/typespec checks.
      if (auto db = st().get_bundle_for_write(dst); db) {
        for (const auto& [attr, entry] : sb->get_attrs()) {
          const auto prefix = Bundle::get_all_but_last_level(attr);
          const auto name = Bundle::get_last_level(attr);
          if (battr::is_array_shape_attr(name)) {
            continue;
          }
          if (prefix.empty() && (!battr::is_builtin_attr_name(name) || battr::is_sticky(name))) {
            if (db->get_attr(name).is_invalid()) {
              db->set_attr(name, entry.trivial);
            }
          }
        }
        for (const auto& [attr, entry] : sb->get_attrs()) {
          if (Bundle::get_all_but_last_level(attr) == fpath) {
            db->set_attr(Bundle::get_last_level(attr), entry.trivial);
          }
        }
      }
      Bundle::Entry fe = sb->get_entry(bundle_path::of_string(fpath));
      if (first_is_index && fe.decl_max.is_invalid() && !sb->get_attr("__elem_max").is_invalid()) {
        // A `[N]Bool` lane reads as a Bool (its [0,1] envelope is only the
        // array marker), never as a 1-bit integer (CL2 f).
        if (upass::decl_facts::array_elem_is_bool(*sb)) {
          if (fe.kind == upass::Kind::unknown) {
            fe.kind = upass::Kind::boolean;
          }
        } else {
          fe.kind = upass::Kind::integer;
          fe.decl_max = sb->get_attr("__elem_max");
          fe.decl_min = sb->get_attr("__elem_min");
        }
      }
      const bool facts
          = fe.kind != upass::Kind::unknown || fe.mode != upass::Mode::unknown || !fe.decl_max.is_invalid() || !fe.decl_min.is_invalid() || fe.comptime;
      if (facts) {
        if (auto db = st().get_bundle_for_write(dst); db && db->has_trivial(bundle_path::of_string("0"))) {
          Bundle::Entry e = db->get_entry(bundle_path::of_string("0"));
          e.immutable = false;
          if (e.kind == upass::Kind::unknown) {
            e.kind = fe.kind;
          }
          if (e.mode == upass::Mode::unknown) {
            e.mode = fe.mode;
          }
          if (e.decl_max.is_invalid()) {
            e.decl_max = fe.decl_max;
          }
          if (e.decl_min.is_invalid()) {
            e.decl_min = fe.decl_min;
          }
          e.comptime = e.comptime || fe.comptime;
          db->set(bundle_path::of_string("0"), std::move(e));
        }
      }
    }
  } else if (st().has_bundle(key)) {
    auto sub_bundle = st().get_bundle(key);
    if (sub_bundle) {
      bool local_changed = !st().has_bundle(dst) || st().get_bundle(dst) != sub_bundle;
      if (local_changed) {
        st().set(dst, sub_bundle);
      }
      st().tget_origin.insert_or_assign(dst, key);  // See the trivial branch
    }
  } else if (named_field_absent) {
    // A deferred loop may initialize every lane of an array of tuples.
    // During the template walk only explicit writes (a[0].bits = ...) are
    // visible. The partial lane is not a field declaration. Resolve its
    // siblings when the loop has run in the specialized body.
    if (in_template_body() && !lm->in_inline_frame()) {
      if (const auto it = st().tget_origin.find(src); it != st().tget_origin.end()) {
        const auto lane = std::string_view(it->second).substr(it->second.rfind('.') + 1);
        if (!lane.empty() && lane.find_first_not_of("0123456789") == std::string_view::npos) {
          return;
        }
      }
    }
    // Reading a named field that does not exist on a resolved
    // tuple is a COMPILE ERROR (03-bundle.md; `has` is the sanctioned
    // existence probe, not `field == nil`). `src_bundle` is the authoritative
    // field-set: it carries every declared field — including typed-but-nil ones
    // materialized from a `:type` declaration (see the named-type skeleton copy
    // in process_assign) — so a missing top-level named segment is genuinely
    // absent (the `mut c` shorthand stores a positional entry, so `x.c` on
    // `(a=1, b=(c=2), 10)` correctly errors; use `x.2`).
    //
    // A compiler-temp source names nobody: say what it holds instead. A temp
    // recorded as a call result (`(y, x) = dox(a=3)` reads `%y_0.y`) names
    // the call, lists the result's fields, and points at the `slot=field`
    // rename (qa.md §8). Any other temp (`(p=a, q=3).r`) is an inline tuple
    // expression — no call, no destructure — so no rename hint.
    std::string message;
    std::string hint;
    if (Lnast::is_tmp(src)) {
      std::string fields;
      for (const auto& tl : src_bundle->top_levels()) {
        if (tl.pos < 0 && !tl.name.empty()) {
          absl::StrAppend(&fields, fields.empty() ? "" : ", ", tl.name);
        }
      }
      if (fields.empty()) {
        fields = "(none named)";
      }
      if (const auto cit = st().call_result_callee.find(src); cit != st().call_result_callee.end()) {
        message = std::format("unknown field `{}` on the result of `{}(…)`", first_seg, cit->second);
        hint = std::format(
            "the result of `{}(…)` has fields: {}. A destructure slot binds the same-named field; rename it "
            "with `({}=<field>, …)` or read `.<field>` (no by-position binding)",
            cit->second, fields, first_seg);
      } else {
        message = std::format("unknown field `{}` on the tuple expression", first_seg);
        hint = std::format(
            "the tuple expression has fields: {} — check existence with `<tuple> has '{}'` "
            "(reading an absent field is a compile error)",
            fields, first_seg);
      }
    } else {
      message = std::format("unknown field `{}` on tuple `{}`", first_seg, src);
      hint = std::format(
          "`{}` has no field `{}` — check existence with `{} has '{}'` "
          "(reading an absent field is a compile error)",
          src, first_seg, src, first_seg);
    }
    livehd::diag::sink().emit(livehd::diag::Diagnostic{
        .severity = livehd::diag::Severity::error,
        .code = "unknown-field",
        .category = "type",
        .pass = "upass.constprop",
        .message = std::move(message),
        .span = lm->current_span(),
        .hint = std::move(hint),
    });
    store_trivial(dst, *Dlop::nil());
  } else if (st().has_trivial(src)) {
    // A NAMED field read on a bare scalar with no such field. The one legal
    // case is the single-output callee unwrap (`comb f()->(res){…}` stored as a
    // trivial scalar, then `f().res` reads that scalar). But a BUILTIN ATTRIBUTE
    // name here (`x.bits`, `x.max`, `x.sign`, …) is the `.bits`-for-`.[bits]`
    // mistake: a scalar integer has attributes (read with `.[name]`), never
    // dot-fields. Reject it with a pointed hint instead of silently returning
    // the scalar value (which made `res <<= x.bits` quietly compute garbage).
    // A single-output instance handle whose one output IS named like a
    // built-in attribute (`-> (out:U2)`, then `q.out`) reads that output.
    const auto so = st().single_output_port.find(src);
    const bool output_field = so != st().single_output_port.end() && so->second == first_seg;
    if (!first_is_index && !output_field && battr::is_builtin_attr_name(first_seg)) {
      // Prefer the un-renamed source name for the message (`x`, not `inl1_x`).
      const std::string& shown = src_raw.empty() ? src : src_raw;
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "unknown-field",
          .category = "type",
          .pass = "upass.constprop",
          .message = std::format("`{}` has no field `{}` (a scalar has no fields)", shown, first_seg),
          .span = lm->current_span(),
          .hint = std::format("`{}` is a built-in attribute — read it with `{}.[{}]`, not `{}.{}`", first_seg, shown, first_seg, shown, first_seg),
      });
      store_trivial(dst, *Dlop::nil());
      return;
    }
    // Single-output callee fallback: an inliner result like
    // `comb f(...) -> (res:T) { res = ... }` is stored as a trivial scalar
    // on the caller's dst (so `x == 2` works). The dotted form `x.res`
    // then asks for `x.res` which doesn't exist as a key; fall back to
    // the source's trivial value so the named-field reader and the bare
    // scalar reader converge on the same answer.
    store_trivial(dst, st().get_trivial(src));
  }
}

void uPass_constprop::note_array_entry_read(const std::string& dst, const std::string& src) {
  const auto sb = st().get_bundle(src);
  if (sb && !sb->get_attr("__elem_max").is_invalid()) {
    if (upass::decl_facts::is_1d_array_bundle(*sb)) {
      st().tget_array_elem.insert_or_assign(dst, src);
    }
    return;
  }
  const auto* ln = lm->get_lnast() ? lm->get_lnast().get() : nullptr;
  if (ln != nullptr && upass::decl_facts::is_1d_scalar_array_port(ln->io_meta().find(src))) {
    st().tget_array_elem.insert_or_assign(dst, src);  // an array port (also a rolled loop body's array)
  }
}

void uPass_constprop::check_tuple_access(const std::string& base, const std::string& seg, bool is_index) {
  // Only POSITIONAL access is checked. A NAMED access of an absent field reads
  // as `nil` (a legal existence probe — e.g. `tup0['y'] == nil`), and typed
  // tuples name positional fields through their type (not the raw shape), so a
  // missing-named-field read is NOT an error here.
  if (!is_index) {
    return;
  }
  auto base_b = st().get_bundle(base);
  if (!base_b) {
    return;
  }
  int idx = 0;
  auto [p, ec] = std::from_chars(seg.data(), seg.data() + seg.size(), idx);
  if (ec != std::errc{}) {
    return;  // unparseable index — skip
  }
  // Record arrays keep their element ranges on individual fields. The
  // array dimension belongs to the container, including after a copy.
  if (!base_b->get_attr("__array_dim_pending").is_invalid()) {
    // A DECLARED array whose extent does not fold yet (`mut m:[N]u4 = 0` in a
    // generic template, before N is bound): its lanes are not the entries
    // written so far, so there is nothing to check until the dim folds.
    return;
  }
  const auto& declared_size = base_b->get_attr("__array_size");
  if (declared_size.is_just_i64() && declared_size.to_just_i64() > 0) {
    const int64_t size = declared_size.to_just_i64();
    if (idx < 0 || idx >= size) {
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "array-index-out-of-range",
          .category = "type",
          .pass = "upass.constprop",
          .message = std::format("Pyrope array index {} is outside [0, {}) for `{}`", idx, size, base),
          .span = lm->current_span(),
          .hint = "use an index within the array's declared extent",
      });
    }
    return;
  }
  // Any other value: skip unless its shape is resolved. A null/empty bundle
  // means the shape isn't built yet at this point in the walk (flagging now
  // would be a false positive); a bare scalar is `x[0]` sugar / a
  // single-output fallback. A DECLARED array (above) is judged by its declared
  // extent whatever it holds -- a `reg` array's lanes are not entries here.
  if (base_b->is_empty() || base_b->is_scalar()) {
    return;
  }
  const size_t n_unnamed = base_b->unnamed_top_count();
  const size_t n_named = base_b->named_top_count();
  if (n_unnamed == 0 && n_named == 0) {
    return;  // no resolved top-level fields — nothing to check
  }
  // Positional access is valid ONLY for unnamed entries: a named tuple is
  // name-access only (`(b=1, c=2)[0]` is an error — use `.b`).
  if (n_unnamed == 0) {
    livehd::diag::sink().emit(livehd::diag::Diagnostic{
        .severity = livehd::diag::Severity::error,
        .code = "index-out-of-bounds",
        .category = "type",
        .pass = "upass.constprop",
        .message = std::format("tuple `{}` is name-access only; positional index `{}` is not allowed", base, idx),
        .span = lm->current_span(),
        .hint = "access named fields by name (e.g. `t.field`)",
    });
    return;
  }
  if (!base_b->has_top_unnamed(idx)) {
    livehd::diag::sink().emit(livehd::diag::Diagnostic{
        .severity = livehd::diag::Severity::error,
        .code = "index-out-of-bounds",
        .category = "type",
        .pass = "upass.constprop",
        .message = std::format("out of bounds access: index {} on tuple `{}` of size {}", idx, base, n_unnamed),
        .span = lm->current_span(),
        .hint = std::format("valid index range is [0, {}]", n_unnamed - 1),
    });
  }
}

void uPass_constprop::check_nested_tuple_access(const std::string& base, const std::string& key) {
  // Inner-dimension bounds for ALL-INDEX paths (`b[2][10]` on b:[4][8]u8 —
  // dim 0 is covered by check_tuple_access). A path with any NAMED segment
  // stays a legal nil-probe, and a single segment was already checked.
  if (key.find('.') == std::string::npos) {
    return;
  }
  for (const char c : key) {
    if (c != '.' && (c < '0' || c > '9')) {
      return;
    }
  }
  const auto b = st().get_bundle(base);
  if (!b || b->is_empty() || b->is_scalar()) {
    return;
  }
  // Segment-wise resolution: each prefix must be a leaf slot or an interior
  // level (some leaf extends it). A leaf reached early admits only a
  // trailing chain of [0]s (`x[0]` on a scalar is the scalar — sugar).
  std::vector<std::string_view> segs;
  {
    std::string_view rest(key);
    for (size_t pos = 0; pos <= rest.size();) {
      const size_t dot = rest.find('.', pos);
      segs.emplace_back(rest.substr(pos, dot == std::string_view::npos ? std::string_view::npos : dot - pos));
      if (dot == std::string_view::npos) {
        break;
      }
      pos = dot + 1;
    }
  }
  const auto is_interior = [&](std::string_view p) {
    for (const auto& [k, e] : b->non_attr_entries()) {
      if (k.size() > p.size() + 1 && std::string_view(k).compare(0, p.size(), p) == 0 && k[p.size()] == '.') {
        return true;
      }
    }
    return false;
  };
  std::string cur;
  for (size_t i = 0; i < segs.size(); ++i) {
    if (!cur.empty()) {
      cur += '.';
    }
    cur += segs[i];
    if (b->has_trivial(bundle_path::of_string(cur))) {
      // A leaf: any remaining segments must be the [0]-on-scalar sugar.
      for (size_t j = i + 1; j < segs.size(); ++j) {
        if (segs[j] != "0") {
          goto out_of_bounds;
        }
      }
      return;
    }
    if (is_interior(cur)) {
      continue;
    }
    if (i == 0) {
      return;  // dim-0 doesn't resolve — check_tuple_access owns that diagnostic
    }
    goto out_of_bounds;
  }
  return;  // full path is an interior level — the read extracts a sub-array
out_of_bounds:
  std::string bracket_path;
  for (const char c : key) {
    if (c == '.') {
      bracket_path += "][";
    } else {
      bracket_path += c;
    }
  }
  livehd::diag::sink().emit(livehd::diag::Diagnostic{
      .severity = livehd::diag::Severity::error,
      .code = "index-out-of-bounds",
      .category = "type",
      .pass = "upass.constprop",
      .message = std::format("out of bounds access: `{}[{}]` does not exist", base, bracket_path),
      .span = lm->current_span(),
      .hint = "every index must be inside its dimension's declared size",
  });
}

void uPass_constprop::process_tuple_set() {
  // Update a single field inside an existing tuple bundle.
  // Layout: ref(tuple), field_path..., value
  // We handle the simple one-field case: tuple.field = value.
  //
  // IMPORTANT: Attribute assignments (e.g. x["__bits"] = 2, x["__signed"] = 1)
  // must be skipped. The "__attr" spelling is LNAST-level text; Bundle storage
  // keeps attributes in a separate bare-name attr map, and attribute
  // annotations are not values that constprop propagates.
  //
  // The tuple_set node is the def-bearing statement: it carries the SourceId
  // (the field-path/value children are refs/consts and carry none). The
  // sibling walk below leaves the cursor INVALID, so a diagnostic emitted from
  // the value-store section (check_field_store_kind, ...) would resolve a null
  // span. Capture the node here and restore the cursor to it before the stores.
  const auto set_nid = lm->get_current_nid();
  move_to_child();
  auto tuple_var = std::string(current_text());

  if (is_last_child()) {
    move_to_parent();
    return;
  }

  // Collect all children after the tuple ref into a (text, is_ref) list.
  // The last child is the value; everything before it is the field path.
  // Capturing `is_ref` matters for the value: a ref's text is a variable name
  // (look it up in the symbol table), not a literal — `Dlop::from_pyrope`
  // happily accepts unparseable text as a string, so without the type tag we
  // would store the raw ref name (e.g. `___3`) as a string Dlop.
  struct Child {
    std::string text;
    bool is_ref;
  };
  std::vector<Child> path_and_val;
  while (move_to_sibling()) {
    path_and_val.push_back({std::string(current_text()), is_type(Lnast_ntype::Lnast_ntype_ref)});
  }
  if (path_and_val.size() < 2) {
    // Need at least one field and one value.
    move_to_parent();
    return;
  }

  // `__enumentry` is the parse-time enum identity tag (prp2lnast's
  // lower_enum_def): land it as a real attr leaf on the carrier bundle so
  // enum-aware `in` / `string()` / interpolation read it back. All OTHER
  // `__attr` writes stay skipped below (they belong to the attributes pass).
  if (path_and_val.size() == 2 && path_and_val[0].text == "__enumentry" && !path_and_val[1].is_ref) {
    auto bundle = bundle_key::is_single_level(tuple_var) ? st().get_bundle_for_write(tuple_var) : st().get_bundle(tuple_var);
    if (!bundle) {
      bundle = std::make_shared<Bundle>(tuple_var);
      st().set(tuple_var, bundle);
    }
    bundle->set_attr("enumentry", *Dlop::from_pyrope(path_and_val[1].text));
    move_to_parent();
    return;
  }

  // `__enumval` is the parse-time own bit-encoding of a hierarchical enum
  // PARENT carrier (a child-navigable bundle whose own scalar would otherwise
  // be ambiguous). Land it as an attr so enum_scalar_of reads it for
  // int()/==/in (03-bundle.md "Hierarchical enumerates").
  if (path_and_val.size() == 2 && path_and_val[0].text == "__enumval" && !path_and_val[1].is_ref) {
    auto bundle = bundle_key::is_single_level(tuple_var) ? st().get_bundle_for_write(tuple_var) : st().get_bundle(tuple_var);
    if (!bundle) {
      bundle = std::make_shared<Bundle>(tuple_var);
      st().set(tuple_var, bundle);
    }
    bundle->set_attr("enumval", *Dlop::from_pyrope(path_and_val[1].text));
    move_to_parent();
    return;
  }

  // Skip attribute assignments (e.g. x["__bits"] = 2).
  // Any field component that begins with "__" and whose third char is not '_'
  // is a Pyrope bitwidth/signed attribute — not a propagatable value.
  for (std::size_t i = 0; i + 1 < path_and_val.size(); ++i) {
    const auto& f = path_and_val[i].text;
    if (f.size() > 2 && f[0] == '_' && f[1] == '_' && f[2] != '_') {
      move_to_parent();
      return;
    }
  }

  // Resolve each path element to its final field text. A path element may be:
  //   - const: literal field text (e.g. `0`, `a`) — use as-is.
  //   - ref:   variable whose value names the field (`sing_tup[key] = e`).
  //            Resolve through the symbol table; a trivial string yields its
  //            content (no quotes), a trivial int its decimal text. If the
  //            ref has no trivial yet, fall back to the variable name (it
  //            stays unresolved as a literal path element for this walk).
  std::vector<std::string> path;
  path.reserve(path_and_val.size() - 1);
  for (std::size_t i = 0; i + 1 < path_and_val.size(); ++i) {
    std::string elem = path_and_val[i].text;
    if (path_and_val[i].is_ref) {
      // Only a FULLY known selector names one field. An unknown-carrying
      // binding (`%t = i + 0`, the runner's `idx - lo` index-range rebase)
      // is a runtime selector: its to_field() would name one arbitrary lane
      // and leave every other lane's stale constant behind.
      if (st().is_known_const(elem)) {
        // to_field() unwraps a string trivial to its content (no quotes) and
        // renders an int trivial as its decimal text — exactly the field-name
        // shape we want for `tuple[ref] = …`.
        elem = st().get_trivial(elem).to_field();
      } else {
        // A runtime selector can overwrite ANY leaf. Treating its ref name as
        // a named field leaves stale positional constants behind: after
        // `a[0]=0; a[index]=value`, a later `a[0]` must not fold to zero.
        // Invalidate values, retaining the declared shape and type attributes;
        // Symbol_table::set also records conditional writes and performs COW
        // so snapshots aliased before this store retain their old contents.
        std::vector<std::string> leaves;
        if (auto root = st().get_bundle(tuple_var)) {
          for (const auto& [leaf, entry] : root->non_attr_entries()) {
            (void)entry;
            leaves.emplace_back(leaf);
          }
        }
        for (const auto& leaf : leaves) {
          st().set(tuple_var + "." + leaf, Symbol_table::invalid_lconst);
        }
        st().tuple_slot_ref.erase(tuple_var);
        move_to_parent();
        return;
      }
    } else {
      // const field selector: the LNAST const text is the pyrope-syntactic
      // form (`'one'`, `"foo"`, `0`). Canonicalize to the bare bundle key the
      // read path (process_tuple_get) uses, so a string selector `t['one']=v`
      // lands on the SAME key as `t.one`/a read `t['one']`. Keep raw on parse
      // failure (covers internal `__`-attr keys, already filtered above).
      if (auto v = Dlop::from_pyrope(elem); v && !v->is_invalid()) {
        elem = v->to_field();
      }
    }
    path.push_back(std::move(elem));
  }

  // Decide between the flat-key path (numeric or dotted positional) and
  // the named path (single non-numeric name → bare-name key so downstream
  // Bundle::concat treats this entry as a named slot, matching what
  // tuple_add emits for `(name=val, …)`).
  auto is_decimal = [](const std::string& s) {
    if (s.empty()) {
      return false;
    }
    for (char c : s) {
      if (!std::isdigit(static_cast<unsigned char>(c))) {
        return false;
      }
    }
    return true;
  };

  bool use_named_positional = path.size() == 1 && !is_decimal(path[0]) && !path[0].empty();

  // Re-anchor the read cursor on the tuple_set node (the sibling walk left it
  // invalid) so the kind/overflow checks below resolve a real source span.
  // Harmless for the early-return branches above: move_to_parent() restores
  // from nid_stack, not from current_nid.
  lm->move_to_nid(set_nid);

  const auto& val_child = path_and_val.back();
  auto resolve_value = [&]() -> std::optional<Dlop> {
    if (val_child.is_ref) {
      if (st().has_trivial(val_child.text)) {
        return st().get_trivial(val_child.text);
      }
      return std::nullopt;
    }
    Dlop v = *Dlop::from_pyrope(val_child.text);
    if (v.is_invalid()) {
      return std::nullopt;
    }
    return v;
  };

  if (use_named_positional) {
    // Place the entry into tuple_var's bundle under the bare name. Named
    // and unnamed slots live in separate key spaces after the bundle_sorted
    // refactor — no position prefix to compute or reuse. Mutated in place
    // below, so take the COW (un-shared) slot — a plain get_bundle would
    // leak the write into whole-bundle-assignment aliases (`p2 = p1`).
    auto bundle = bundle_key::is_single_level(tuple_var) ? st().get_bundle_for_write(tuple_var) : st().get_bundle(tuple_var);
    if (!bundle) {
      bundle = std::make_shared<Bundle>(tuple_var);
      st().set(tuple_var, bundle);
    }
    const std::string& name = path[0];

    auto v = resolve_value();
    if (v) {
      check_field_store_kind(tuple_var + "." + name, *v);            // field write must keep its kind (cat 3)
      check_unsigned_positive_overflow(tuple_var + "." + name, *v);  // ... and fit its declared range (cat 3)
      // Update bundle in place; scalar values are propagated by tuple_get.
      bundle->set(bundle_path::of_string(name), *v);
    } else if (val_child.is_ref && bundle->has_named_top() && !bundle->has_top_named(name) && bundle_key::is_single_level(name)
               && bundle_key::is_single_level(tuple_var)) {
      // Only inferred mutable records can grow. A ref formal (e.g. a
      // method's self) may have no shape yet, and a dotted lane path is
      // already a flattened key. Never install placeholders on either.
      const auto facts = upass::decl_facts::lookup(st(), lm->get_lnast().get(), tuple_var);
      if (facts && facts->mode == upass::Mode::mut_kind && !facts->has_type_spec) {
        const auto sub = st().get_bundle(val_child.text);
        bundle->set(bundle_path::of_string(name), sub);
        if (!sub) {
          st().tuple_slot_ref[tuple_var][name] = val_child.text;
        }
      }
    }
    move_to_parent();
    return;
  }

  std::string field;
  for (const auto& p : path) {
    field += '.';
    field += p;
  }

  // Pyrope arrays are bounds checked. Catch a statically known bad element
  // store in constprop because error-only compilation intentionally stops
  // before tolg; the runtime counterpart is emitted by tolg for a dynamic
  // selector. Plain tuples and named bundles remain outside this rule.
  if (path.size() == 1) {
    auto root = st().get_bundle(tuple_var);
    auto idx = Dlop::from_pyrope(path.front());
    if (root && !root->has_named_top() && !root->get_attr("__elem_max").is_invalid() && idx && idx->is_just_i64()) {
      const int64_t pos = idx->to_just_i64();
      const auto& declared_size = root->get_attr("__array_size");
      // `[]T` is an inferred/growable array declaration. Its baked size is
      // zero until stores or an initializer establish the shape, so zero is
      // not a valid upper bound. Only an explicit positive extent is a static
      // bounds contract here.
      const int64_t size = declared_size.is_just_i64() ? declared_size.to_just_i64() : -1;
      if (size <= 0) {
        // The ordinary tuple-set path below grows the inferred positional
        // shape and still applies the element type checks.
      } else if (pos < 0 || pos >= size) {
        livehd::diag::sink().emit(livehd::diag::Diagnostic{
            .severity = livehd::diag::Severity::error,
            .code = "array-index-out-of-range",
            .category = "type",
            .pass = "upass.constprop",
            .message = std::format("Pyrope array index {} is outside [0, {}) for `{}`", pos, size, tuple_var),
            .span = lm->current_span(),
            .hint = "use an index within the array's declared extent",
        });
        move_to_parent();
        return;
      }
    }
  }
  auto key = tuple_var + field;

  // A RUNTIME store must INVALIDATE the slot. Unlike a scalar, an element /
  // field key is never SSA-versioned — `d[0]` writes and reads the one key
  // `d.0` — so leaving the previous comptime content in place lets a later read
  // fold to it and DELETE the write:
  //
  //     mut d:[2]u3 = 5
  //     d[0] = a            // runtime: nothing was recorded for `d.0`
  //     o   = d[0]          // folded to 5 — the emitted netlist has no read
  //                         // port on `d` at all
  //
  // That is a silent miscompile, and not a corner case: the Pyrope writer
  // emits a whole-array copy as N CONST-INDEXED per-entry stores (Pyrope has no
  // runtime whole-array assignment), so `q[i] = d[i]` over a comb array is the
  // ordinary shape — minion's `minion_dcache_replay_queue` lost its whole
  // `uc_load_id_q <= uc_load_id_d` this way, every write port's din a constant.
  auto invalidate_key = [&]() { st().set(key, Symbol_table::invalid_lconst); };
  if (val_child.is_ref) {
    if (const auto value = st().comptime_scalar(val_child.text)) {
      check_field_store_kind(key, *value);
      check_unsigned_positive_overflow(key, *value);
      store_trivial(key, *value);
    } else if (auto bundle = st().get_bundle(val_child.text); bundle && !bundle->is_trivial_scalar()) {
      // A positional bundle can have a scalar at slot zero. Store the entire
      // bundle so a row assignment such as `points[i] = [x, y]` keeps both lanes.
      for (const auto& [leaf, entry] : bundle->non_attr_entries()) {
        const auto leaf_key = absl::StrCat(key, ".", leaf);
        check_field_store_kind(leaf_key, entry.trivial);
        check_unsigned_positive_overflow(leaf_key, entry.trivial);
      }
      st().set(key, bundle);
    } else {
      invalidate_key();
    }
  } else {
    Dlop val = *Dlop::from_pyrope(val_child.text);
    if (!val.is_invalid()) {
      check_field_store_kind(key, val);            // field/array write must keep its kind (cat 3)
      check_unsigned_positive_overflow(key, val);  // ... and fit its declared range (cat 3)
      store_trivial(key, val);
    } else {
      invalidate_key();
    }
  }
  move_to_parent();
}

// ── Bitwidth Insensitive Reduce ──────────────────────────────────────────────
//
// Each reduction op reads its single operand and stores the result of the
// matching Dlop op. The Dlop op already encodes the right unknown handling:
// rand_op/rxor_op return a 1-bit unknown when the input has unknowns, and
// ror_op (binary form, called with v on both sides) folds true if any bit is
// set — which is what red_or wants for the unknown-friendly case too.
template <typename F>
void uPass_constprop::process_reduction(F op) {
  move_to_child();
  auto var = current_text();
  move_to_sibling();
  const auto input = current_prim_value();
  move_to_parent();
  if (input.is_invalid() || input.is_string()) {
    return;
  }
  Dlop r = op(input);
  if (!r.is_invalid()) {
    store_trivial(var, r);
  }
}

// Reductions intrinsically produce u1, so signed()/unsigned() can reinterpret
// the result even after it folds to an ordinary integer constant.
static void stamp_reduction_type(Symbol_table& table, std::string_view dst) {
  if (table.in_uncertain_scope()) {
    return;
  }
  if (auto b = table.get_bundle_for_write(dst); b && (b->is_empty() || b->has_trivial(bundle_path::of_string("0")))) {
    auto e = b->get_entry(bundle_path::of_string("0"));
    e.kind = upass::Kind::integer;
    e.decl_min = *Dlop::create_integer(0);
    e.decl_max = *Dlop::create_integer(1);
    b->set(bundle_path::of_string("0"), std::move(e));
  }
}

upass::Vote uPass_constprop::process_red_or(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  auto vote = push_reduction(dst_name, src, [](const Dlop& v) -> Dlop { return reduction_integer(*v.ror_op()); });
  stamp_reduction_type(st(), dst_name);
  return vote;
}

upass::Vote uPass_constprop::process_red_and(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  auto vote = push_reduction(dst_name, src, [](const Dlop& v) -> Dlop { return reduction_integer(*v.rand_op()); });
  stamp_reduction_type(st(), dst_name);
  return vote;
}

upass::Vote uPass_constprop::process_red_xor(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  auto vote = push_reduction(dst_name, src, [](const Dlop& v) -> Dlop { return reduction_integer(*v.rxor_op()); });
  stamp_reduction_type(st(), dst_name);
  return vote;
}

// popcount (`a#+[..]`): number of set bits, returned as an integer Dlop.
// Dlop::popcount_op handles the unknown-bit and negative/unknown-sign cases.
upass::Vote uPass_constprop::process_popcount(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  (void)dst;
  return push_reduction(dst_name, src, [](const Dlop& v) -> Dlop { return *v.popcount_op(); });
}

// ── Bit Manipulation ─────────────────────────────────────────────────────────

// ── Emit classification (Slice 1 drop + fold rules) ─────────────────────────
//
// See upass.md §2.4. Called by the runner AFTER process_* has populated the
// symbol table for this node, so the LHS entry — if any — reflects the
// value this statement just computed.
//
// Rule: drop this statement iff
//   - LHS (first child) is a ref, and
//   - the symbol table holds a concrete Dlop for LHS (known, no unknowns).
// Otherwise emit.
upass::Emit_decision uPass_constprop::classify_statement_impl() {
  // Peek at the first child (LHS/dst) without disturbing cursor state.
  // cassert is dispatched through the same path but has no dst — its
  // single child is an operand; always emit so it reaches the verifier.
  if (is_type(Lnast_ntype::Lnast_ntype_cassert)) {
    return upass::Emit_decision::emit_node();
  }

  bool got_child = move_to_child();
  bool lhs_is_ref = got_child && is_type(Lnast_ntype::Lnast_ntype_ref);
  std::string lhs_text{lhs_is_ref ? current_text() : std::string_view{}};
  move_to_parent();

  if (!lhs_is_ref || lhs_text.empty()) {
    return upass::Emit_decision::emit_node();
  }

  // Writes to reg-declared names are next-state din writes; the
  // write itself is the payload (process_assign never binds them, so the ST
  // can't hold a value — this guard is belt-and-braces against stale state).
  // A wire's store is its single combinational driver: always keep it
  // (tolg wires the net from it); never drop as a "known const".
  const auto lhs_mode = decl_mode_of(lhs_text);
  if (lhs_mode == upass::Mode::reg_kind || lhs_mode == upass::Mode::wire_kind) {
    return upass::Emit_decision::emit_node();
  }

  // Drop iff the ST holds a fully-known value. is_known_const() encapsulates
  // has_trivial + is_invalid + has_unknowns in one call. A var modified under
  // an uncertain if-arm is invalidated on scope-exit (Symbol_table::leave_scope
  // sets its trivial invalid — it is runtime-divergent, a mux of the arm writes
  // and the pre-if binding tolg's lower_if merges), so is_known_const is false
  // here and its stores are kept by this check.
  if (!st().is_known_const(lhs_text)) {
    return upass::Emit_decision::emit_node();
  }

  // Keep every store to an io OUTPUT of this unit. The output is the unit's
  // boundary contract: nothing inside the tree reads it, so no demand-driven
  // re-emit ever fires for it — dropping a comptime output store leaves the
  // port undriven (cgen emits an all-unknown poison const). This also keeps
  // const/runtime if-arm writes to outputs, which tolg merges into the mux:
  //   comb f(s:bool) -> (o:u2) { if s { o = 2 } else { o = 1 } }
  // previously lost BOTH arm stores (o poison) because each arm's value was
  // comptime at process time. A genuinely-dead duplicate store is swept by
  // LGraph cprop/DCE downstream, so this never pessimizes the final graph.
  if (is_io_output(lhs_text)) {
    return upass::Emit_decision::emit_node();
  }

  // Keep a comptime-const store made inside an uncertain (runtime) if-arm: it is
  // one arm of a mux that tolg's lower_if merges, so all the arm writes must
  // survive even when this arm's value happens to be a compile-time constant.
  // Without this, `o = if c {a} elif d {b} else {0}` dropped the `else` arm's
  // `___tmp = 0` store (the tmp was known-const at process time, and a tmp is
  // not an io output), so the if-expression folded to the else constant and the
  // runtime arms vanished. A runtime-rhs arm write is already kept by the
  // is_known_const check above; this covers the comptime-rhs arm write. (A
  // genuinely-dead duplicate is swept by LGraph cprop/DCE, so never pessimizes.)
  if (st().in_uncertain_scope()) {
    return upass::Emit_decision::emit_node();
  }

  // RHS-aware guard: keep a 2-child `store(lhs, rhs)` whose RHS is a ref that
  // is NOT a genuine folded constant — i.e. either has no comptime value (a
  // runtime producer) or holds `nil` (an unset/poison marker). process_assign
  // cannot propagate such a RHS, so `lhs` keeps whatever it held before, and
  // the is_known_const check above may be true only because of a *stale* value
  // this very store was meant to overwrite. Dropping the store then loses the
  // write. This is the comb-inliner bug: the inliner seeds a scalar output
  // `<tag>out = nil`, the body assigns it a runtime value (`store(<tag>out,
  // ___mult)`, ___mult = `a*b` over module inputs), so both stay nil; the seed
  // is then aliased down the epilogue chain (`___ret = <tag>out`) and into the
  // caller's `store(out, ___ret)` (out a reg/boundary write). is_nil() passes
  // is_known_const (it is neither invalid nor unknown, to_pyrope() `0`), so
  // every link looked "known" and was dropped — leaving the output undriven
  // (`out = 0`). Keeping the store wherever the RHS is nil-flavored or
  // runtime preserves the chain so the real value lands. A genuine non-nil
  // folded RHS is faithfully recovered by fold_ref at the consumer, so
  // dropping it stays safe (and comptime nil==nil folding is untouched: that
  // happens in fold_ref, not here).
  {
    const auto here = lm->save_cursor();
    bool keep = false;
    if (lm->current_num_children() == 2 && move_to_child() && move_to_sibling() && is_type(Lnast_ntype::Lnast_ntype_ref)) {
      const auto rhs = current_text();
      keep = !st().is_known_const(rhs) || (st().has_trivial(rhs) && st().get_trivial(rhs).is_nil());
    }
    lm->restore_cursor(here);
    if (keep) {
      return upass::Emit_decision::emit_node();
    }
  }

  // Bundle-shape guard. is_known_const returns true as soon as the bundle's
  // position-0 entry is a concrete Dlop, but that's also true for:
  //   - multi-entry tuples: `(1,2)` — two non-attribute entries
  //   - single-entry named tuples: `(c=2)` — one entry but keyed `c`,
  //     not `0`; inlining as a scalar loses the name
  // fold_ref returns only the position-0 trivial, so dropping the producer
  // and substituting via fold_ref would silently truncate `(1,2)` → `1`
  // or convert `(c=2)` → `2`. Keep the stmt unless the bundle is a
  // *trivial* scalar (exactly one anonymous `0` entry), where fold_ref's
  // inline is faithful.
  if (auto b = st().get_bundle(lhs_text); b && !b->is_trivial_scalar()) {
    return upass::Emit_decision::emit_node();
  }

  // Keep a comptime init store for a `mut` var. If the mut is later
  // reassigned with a runtime value inside a comptime-eliminated block (an
  // `if true {…}` arm or an unrolled loop iteration), the body is copied
  // verbatim (not SSA-versioned), so the in-block read emits a bare `acc` whose
  // only driver is this init — dropping it leaves `acc` undriven and the
  // accumulation lost (`mut acc=0; if true{acc=acc+a}; z=acc` → z = a relies on
  // the kept `acc=0`). A mut that stays comptime keeps a dead init that
  // cprop/DCE removes, so this never pessimizes the final graph.
  if (decl_mode_of(lhs_text) == upass::Mode::mut_kind) {
    return upass::Emit_decision::emit_node();
  }

  return upass::Emit_decision::drop();
}

// fold_ref deleted — the runner reads Symbol_table::known_const_scalar directly.

upass::Vote uPass_constprop::process_sext(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  propagate_poison(dst_name, src);  // This hook bypasses the push_* templates
  // Sign-extend: [sext: ref(dst), ref_or_const(src), const(sign_bit_pos)]
  // The third operand is the sign bit's INDEX, not a width: `sext_op(from_bit)`
  // reads bit `from_bit` of src and replaces every bit above it with that bit
  // (Blop::sext64, `(src >> from_bit) & 1`), so the result lies in
  // [-2^from_bit, 2^from_bit-1]. A producer sign-extending an N-bit value
  // therefore passes N-1. Delegate to Dlop: src may carry unknown bits
  // (sext_op sign-extends the unknown sign too); skip only non-values. The
  // position must be concrete.
  (void)dst;
  if (dst_name.empty() || src.size() < 2) {
    return classify_vote();
  }
  if (has_runtime_seed_operand(src)) {
    return keep_runtime_seed(dst_name);  // same guard as process_get_mask: a nil-seed has no comptime value
  }
  const auto val = operand_value(src[0]);
  const auto nbits_lc = operand_value(src[1]);
  if (is_numeric(val) && nbits_lc.is_integer() && !nbits_lc.has_unknowns()) {
    store_trivial(dst_name, val.sext_op(nbits_lc));
  }
  return classify_vote();
}

bool uPass_constprop::is_bitselectable_operand(const upass::Operand& o) {
  // A comptime string value is definitely not bit-selectable.
  if (operand_value(o).is_string()) {
    return false;
  }
  std::shared_ptr<const Bundle> b = o.name.empty() ? o.bundle : st().get_bundle(o.name);
  if (b) {
    if (!b->get_attr("rng_s").is_invalid()) {
      return true;  // a range base reduces to its one-hot integer encoding
    }
    if (enum_identity_of(b) != nullptr) {
      return false;  // enum value
    }
    if (b->has_named_top() || b->unnamed_top_count() > 1) {
      // A typed positional array has a packed bit-view for get/set-mask, but
      // Pyrope reductions still require an integer/bool operand. Returning
      // false here records the get-mask temporary for that later reduction
      // diagnostic; process_get_mask independently packs a legal array slice.
      return false;
    }
    if (b->get_value_kind() == upass::Kind::string) {
      return false;
    }
  }
  return true;  // integer / boolean / runtime (kind unknown) → ok
}

// The DECLARED lane width of a typed positional array bundle, or nullopt when
// `b` is not one (named top, empty, untyped) or its element envelope does not
// yield a usable width. ONE derivation shared by the read (bitview) and the
// write (scatter) side, which must agree on the lane geometry bit for bit.
static std::optional<int> positional_array_elem_bits(const Bundle* b) {
  if (b == nullptr || b->has_named_top() || b->unnamed_top_count() == 0 || b->get_attr("__elem_max").is_invalid()) {
    return std::nullopt;
  }
  const auto& elem_max = b->get_attr("__elem_max");
  const auto& elem_min = b->get_attr("__elem_min");
  if (!elem_max.is_integer() || !elem_min.is_integer()) {
    return std::nullopt;
  }
  // `get_signed_bits()` counts the sign slot, so a non-negative envelope states one
  // bit more than the lane holds. A signed envelope needs the wider of the two.
  const int64_t elem_bits = elem_min.is_negative()     ? std::max<int64_t>(elem_max.get_signed_bits(), elem_min.get_signed_bits())
                            : elem_max.is_known_zero() ? 0
                                                       : static_cast<int64_t>(elem_max.get_payload_bits());
  if (elem_bits <= 0 || elem_bits > std::numeric_limits<int>::max()) {
    return std::nullopt;
  }
  return static_cast<int>(elem_bits);
}

std::optional<Dlop> uPass_constprop::positional_array_bitview(const upass::Operand& o) {
  std::shared_ptr<const Bundle> b = o.name.empty() ? o.bundle : st().get_bundle(o.name);
  const auto ebits = positional_array_elem_bits(b.get());
  if (!ebits) {
    return std::nullopt;
  }
  const int elem_bits = *ebits;

  struct Lane {
    Dlop value;
    int bits;
  };
  std::vector<Lane> lanes;
  lanes.reserve(b->unnamed_top_count());
  const Dlop lane_mask = *Dlop::get_mask_value(elem_bits);
  for (size_t pos = 0; pos < b->unnamed_top_count(); ++pos) {
    const auto key = std::to_string(pos);
    const auto path = bundle_path::of_string(key);
    if (!b->has_trivial(path)) {
      return std::nullopt;
    }
    const Dlop& raw = b->get_trivial(path);
    if (!is_numeric(raw)) {
      return std::nullopt;
    }
    // Masking is essential for positive values: Dlop keeps a spare sign bit,
    // but an array lane occupies exactly its declared width.
    lanes.push_back(Lane{*raw.and_op(lane_mask), elem_bits});
  }

  // concat_op is MSB-first while positional array element 0 is the LSB lane.
  std::vector<Dlop::Concat_lane> dl;
  dl.reserve(lanes.size());
  for (auto it = lanes.rbegin(); it != lanes.rend(); ++it) {
    dl.push_back(Dlop::Concat_lane{&it->value, it->bits});
  }
  auto packed = Dlop::concat_op(std::span<const Dlop::Concat_lane>(dl.data(), dl.size()));
  if (!packed || packed->is_invalid()) {
    return std::nullopt;
  }
  return *packed;
}

bool uPass_constprop::scatter_positional_array(std::string_view name, const Dlop& packed) {
  // This helper rewrites a whole symbol-table bundle. A dotted leaf is already
  // a scalar subobject; asking get_bundle_for_write for it violates that API's
  // bare-variable contract and, more importantly, cannot be an array-shaped
  // destination itself.
  if (!bundle_key::is_single_level(name)) {  // backtick-aware: `` `a.b` `` is a bare var
    return false;
  }
  auto b = st().get_bundle_for_write(name);
  const auto ebits = positional_array_elem_bits(b.get());
  if (!ebits) {
    return false;
  }
  // This IS a whole-variable write, but it reaches the bundle directly instead
  // of through Symbol_table::set -- so nothing else records it, and the
  // arm-exit invalidation (Symbol_table::leave_scope) never fires for it. Under
  // an uncertain if-arm that is a MISCOMPILE, not a missed optimization: the
  // lanes written here keep the arm's constants after the arm closes, and the
  // next whole read of the array folds to them as if the arm had certainly run.
  // Minion's `if (tenb_flush) v = '0;` followed by a later `v[i][j] = 1'b0;`
  // lowered that read-modify-write's BASE operand to the constant 0 -- wiping
  // every bit the arm had not written (lhdsuite vpu_tensorfma, LEC-REFUTED
  // against its own Verilog). Only a CONSTANT rhs reaches here (a runtime rhs
  // has no scalar() and takes the plain st().set path, which records), so this
  // is exactly the case Symbol_table::set would otherwise have covered.
  // No-op when no enclosing scope is uncertain.
  st().note_uncertain_write(name);
  const int elem_bits = *ebits;
  const Dlop lane_mask = *Dlop::get_mask_value(elem_bits);
  for (size_t pos = 0; pos < b->unnamed_top_count(); ++pos) {
    const auto key = std::to_string(pos);
    const auto path = bundle_path::of_string(key);
    Dlop shifted = pos == 0 ? packed : *packed.sra_op(*Dlop::create_integer(static_cast<int64_t>(pos) * elem_bits));
    Dlop lane = *shifted.and_op(lane_mask);
    Bundle::Entry e = b->value_entry(path, false, lane);
    b->set(path, std::move(e));
  }
  return true;
}

// A reduction (`foo#|/&/^/+`) requires an integer/boolean foo. process_get_mask
// recorded this get_mask result's name in non_int_bitsel_ when its source was a
// string / enum / tuple / array; emit a clean compile error here (the reduction
// node only carries the get_mask tmp, never foo). Template bodies are exempt —
// an unbound param resolves to a real value when the body is realized.
bool uPass_constprop::report_reduction_nonint(upass::Src_span src) {
  if (in_template_body()) {
    return false;
  }
  if (src.empty() || src[0].name.empty() || !non_int_bitsel_.contains(std::string(src[0].name))) {
    return false;
  }
  livehd::diag::sink().emit(livehd::diag::Diagnostic{
      .severity = livehd::diag::Severity::error,
      .code = "reduce-non-integer",
      .category = "type",
      .pass = "upass.constprop",
      .message = "bit reduction (`#|`/`#&`/`#^`/`#+`) requires an integer or boolean operand",
      .span = lm->current_span(),
      .hint = "reductions operate on the bits of an integer/bool; an enum, string, tuple, or array has no bit reduction",
  });
  return true;
}

upass::Vote uPass_constprop::process_get_mask(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  propagate_poison(dst_name, src);  // This hook bypasses the push_* templates
  // Layout: dst, value, lo, [hi]; missing hi selects one bit.
  (void)dst;
  if (dst_name.empty() || src.size() < 2) {
    return classify_vote();
  }
  const std::string var{dst_name};
  if (operand_value(src[0]).is_string()) {
    livehd::diag::sink().emit(livehd::diag::Diagnostic{
        .severity = livehd::diag::Severity::error,
        .code = "string-bit-selection",
        .category = "type",
        .pass = "upass.constprop",
        .message = "strings are opaque and have no bit vector",
        .span = lm->current_span(),
        .hint = "bit selection and reductions require a numeric value or an ordered packed aggregate",
    });
    return classify_vote();
  }
  // This hook bypasses the push_* templates, so it repeats their runtime-
  // placeholder guard: an inliner nil-seed (or an alias of one) has NO comptime
  // value. Folding it made the select itself nil -- the statement was dropped
  // and its consumer kept a dangling temp, or a compare over it folded to a
  // constant with no diagnostic. Keep the select structural instead.
  if (has_runtime_seed_operand(src)) {
    return keep_runtime_seed(dst_name);
  }
  // A bit selection / reduction needs an integer or boolean `foo`. Record a
  // string / enum / tuple / array source so a reduction over this result can
  // emit a clean type error (the reduction node only sees this tmp, not foo).
  // An integer, boolean, range base, or runtime value (kind unknown) is fine.
  if (!is_bitselectable_operand(src[0])) {
    non_int_bitsel_.insert(var);
  }
  // A range BASE (`(1..=3)#[..]`) converts to its one-hot integer
  // (04-variables.md): the contiguous mask ((1<<(hi-lo+1))-1)<<lo. Without
  // this, operand_value would read the range's materialized field "0" (==lo)
  // and fold the select to that scalar. Only closed, non-negative ranges have
  // a finite encoding; open/negative bases fall through to operand_value.
  Dlop value;
  if (src[0].bundle && !src[0].bundle->get_attr("rng_s").is_invalid()) {
    const Dlop rs = src[0].bundle->get_attr("rng_s");
    const Dlop re = src[0].bundle->get_attr("rng_e");
    if (rs.is_integer() && !rs.has_unknowns() && !rs.is_negative() && re.is_integer() && !re.has_unknowns() && !re.is_negative()) {
      auto one = Dlop::create_integer(1);
      auto width = re.sub_op(rs)->add_op(*one);  // hi - lo + 1
      if (!width->is_negative()) {
        value = *one->shl_op(*width)->sub_op(*one)->shl_op(rs);  // ((1<<w)-1)<<lo
      }
    }
  }
  if (value.is_invalid()) {
    if (auto packed = positional_array_bitview(src[0])) {
      value = *packed;
    } else {
      value = operand_value(src[0]);
    }
  }

  const Dlop lo = operand_value(src[1]);
  Dlop hi = src.size() >= 3 ? operand_value(src[2]) : *lo.add_op(*Dlop::create_integer(1));
  if (hi.is_nil() && is_numeric(value)) {
    hi = *Dlop::create_integer(value.get_signed_bits());
  }
  if (!is_numeric(value) || !lo.is_integer() || !hi.is_integer() || !lo.is_just_i64() || !hi.is_just_i64() || lo.has_unknowns() || hi.has_unknowns()
      || lo.to_just_i64() < 0 || hi.to_just_i64() < lo.to_just_i64() || hi.to_just_i64() > std::numeric_limits<int>::max()) {
    return classify_vote();
  }
  store_trivial(var, livehd::eval_get_mask(value, static_cast<int>(lo.to_just_i64()), static_cast<int>(hi.to_just_i64())));
  return classify_vote();
}

upass::Vote uPass_constprop::process_set_mask(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  propagate_poison(dst_name, src);  // This hook bypasses the push_* templates
  // Layout: dst, input, value, lo, [hi]; missing hi replaces one bit.
  (void)dst;
  if (dst_name.empty() || src.size() < 3) {
    return classify_vote();
  }
  const std::string var{dst_name};
  Dlop input_val;
  if (auto packed = positional_array_bitview(src[0])) {
    input_val = *packed;
  } else {
    input_val = operand_value(src[0]);
  }

  // A declared vector initialized with nil can be built by partial writes.
  // Start with unknown bits, never zero-fill unwritten lanes. Once all lanes
  // are written the value becomes a concrete constant for subsequent casserts.
  const auto base_type = upass::decl_facts::lookup_operand(st(), lm->get_lnast().get(), src[0].name);
  if (input_val.is_nil() && base_type && base_type->bits > 0 && base_type->bits <= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    input_val = *Dlop::unknown_positive(static_cast<int>(base_type->bits));
  }

  // A set_mask whose fold cannot complete still REDEFINES dst with a RUNTIME
  // value: clear any stale trivial on the way out, or the NEXT foldable
  // set_mask (or read) of the same name folds over the pre-write constant and
  // silently DROPS this write. The slang+upass_ssa path chains in-arm partial
  // writes through the BASE name (branch writes stay on base for the mux
  // merge), so `o = '0; if (!sel) begin o[7:0] = a; o[15:12] = 4'hF; end`
  // folded the arm to 0xF000 — `a` vanished (prp2lnast is immune only because
  // its set_masks chain through fresh SSA temps). st().set also records the
  // modification for the uncertain-arm invalidation, which such an in-arm
  // write needs anyway.
  auto decline_runtime_redefine = [&]() {
    if (st().has_trivial(var)) {
      st().set(var, Symbol_table::invalid_lconst);
    }
    return classify_vote();
  };

  const Dlop new_val = operand_value(src[1]);
  const Dlop lo = operand_value(src[2]);
  const Dlop hi = src.size() >= 4 ? operand_value(src[3]) : *lo.add_op(*Dlop::create_integer(1));
  if (!is_numeric(input_val) || !is_numeric(new_val) || !lo.is_integer() || !hi.is_integer() || !lo.is_just_i64() || !hi.is_just_i64() || lo.has_unknowns()
      || hi.has_unknowns() || lo.to_just_i64() < 0 || hi.to_just_i64() < lo.to_just_i64() || hi.to_just_i64() > std::numeric_limits<int>::max()) {
    return decline_runtime_redefine();
  }
  Dlop result = livehd::eval_set_mask(input_val, new_val, static_cast<int>(lo.to_just_i64()), static_cast<int>(hi.to_just_i64()));
  if (base_type && base_type->bits > 0) {
    if (base_type->kind == upass::decl_facts::Num::signed_int) {
      result = upass::bitwidth::wrap_to_signed(result, base_type->bits);
    } else if (base_type->kind == upass::decl_facts::Num::unsigned_int) {
      // Partial writes to a typed unsigned scalar (including an array
      // element read through a temporary) have no unknown sign extension.
      // Keep unwritten in-range bits unknown, but stop at its declared width.
      result = *result.and_op(*Dlop::get_mask_value(base_type->bits));
    }
  }
  if (!scatter_positional_array(var, result)) {
    store_trivial(var, result);
  }
  return classify_vote();
}

// ── concat ───────────────────────────────────────────────────────────────────
//
// Layout: ref(dst), then INTERLEAVED (value, width) pairs, MSB-first — so the
// LANES are src[0], src[2], … and their window WIDTHS src[1], src[3], ….
// Reading the span as a flat lane list is the trap: every width would be
// assembled as if it were a lane.
//
// The width rides as a sibling operand instead of being read off the value
// because it is not recoverable from one: `0ub0010` and `0ub10` are the same
// Dlop at two declared widths, and narrowing one lane shifts every lane ABOVE
// it. So this fold never sizes a window — it folds only once every width is
// already BOUND to a positive comptime integer, and otherwise leaves the node
// alone (the runner binds the `nil`s at emit time from the lane's declared
// type; upass.tolg owns the `concat-untyped-lane` error when nothing could).
//
// An ORDERED POSITIONAL tuple/array lane splices its fields into the layout
// (field 0 LEAST significant — `X#[..]` puts entry 0 at bit 0, so the fields go
// into this MSB-first lane list reversed), each field carrying its own window —
// that is what makes `(..., my_array)#[..]` legal. A multi-field named bundle
// has no bit order and is rejected by the runner; callers spell its fields as
// separate entries.
// Here the positional splice is a FOLD-TIME expansion only: it feeds Dlop's n-ary
// concat_op, it does not re-shape the LNAST node. Re-shaping would need to
// insert operands in the MIDDLE of the node's child list, and the pinned HHDS
// has no such primitive — `Tree::insert_next_sibling` appends at the end
// regardless of the anchor (measured on this tree: inserting after child 2 of
// 5 lands the new node last). A RUNTIME tuple lane therefore still reaches
// upass.tolg un-expanded and is reported there; widening the operand list
// belongs at the runner's emit-time concat seam, which already rewrites the
// width operands in place.
upass::Vote uPass_constprop::process_concat(std::string_view dst_name, Bundle& dst, upass::Src_span src) {
  propagate_poison(dst_name, src);  // This hook bypasses the push_* templates
  (void)dst;
  if (dst_name.empty() || src.empty() || (src.size() % 2) != 0) {
    return classify_vote();  // no dst, or a lane with no width operand: fail closed
  }
  // Deliberately NOT report_nil_operand: an unbound width IS the `nil`
  // sentinel, so the generic check would report every not-yet-typed lane as an
  // illegal nil. A nil LANE is upass.typecheck's require_concat, which walks
  // only the even operands and so can tell the two apart.
  if (has_runtime_seed_operand(src)) {
    return keep_runtime_seed(dst_name);  // a lane is a runtime comb result → stay structural
  }

  struct Fold_lane {
    Dlop value;
    int bits{0};
  };
  std::vector<Fold_lane> lanes;
  lanes.reserve(src.size() / 2);

  // A BOUND width: a positive comptime integer. The `nil` sentinel, a
  // non-positive width, and an X-carrying width all read as "not bound yet" —
  // never as a guess, because a wrong window silently relocates every lane
  // above it.
  auto bound_width = [&](const upass::Operand& o) -> std::optional<int> {
    const Dlop w = operand_value(o);
    if (!foldable(w) || !w.is_integer() || !w.is_just_i64()) {
      return std::nullopt;
    }
    const auto n = w.to_just_i64();
    if (n <= 0 || n > std::numeric_limits<int>::max()) {
      return std::nullopt;
    }
    return static_cast<int>(n);
  };

  for (std::size_t i = 0; i < src.size(); i += 2) {
    const auto& vo = src[i];      // lane value
    const auto& wo = src[i + 1];  // that lane's window width

    std::shared_ptr<const Bundle> b = vo.name.empty() ? vo.bundle : st().get_bundle(vo.name);
    const bool is_tuple = b && (b->has_named_top() || b->unnamed_top_count() > 1);
    if (is_tuple) {
      // A tuple occupies no single window, so its own width operand must still
      // be the unbound `nil`; a bound one would state a layout the fields do
      // not have.
      if (bound_width(wo) || vo.name.empty()) {
        return classify_vote();
      }
      // Bundle iteration is CANONICAL (named alphabetically, then unnamed by
      // position) — only the positional order coincides with the source's
      // explicit order. Splicing a MULTI-FIELD named tuple would turn its
      // alphabetical key order into layout, so the runner rejects it. A
      // one-field named tuple is unambiguous and may fold here.
      if (b->has_named_top() && b->named_top_count() + b->unnamed_top_count() > 1) {
        return classify_vote();
      }
      uint32_t array_elem_bits = 0;
      const auto& elem_max = b->get_attr("__elem_max");
      const auto& elem_min = b->get_attr("__elem_min");
      if (elem_max.is_integer() && elem_min.is_integer()) {
        array_elem_bits = elem_min.is_negative() ? static_cast<uint32_t>(std::max<int64_t>(elem_max.get_signed_bits(), elem_min.get_signed_bits()))
                                                 : (static_cast<uint32_t>(elem_max.get_payload_bits()));
      }
      // Collected separately so the whole lane can be appended REVERSED: the
      // enclosing lane list is MSB-first (Verilog `{a,b}` order, which is what
      // inou.slang also produces), while a spliced tuple/array puts its field 0
      // at the BOTTOM of its own window (docs/pyrope/10-internals.md, "Bit
      // selection and packing"). Same flip upass.tolg's array expansion does.
      std::vector<Fold_lane> tuple_lanes;
      for (const auto& tl : b->top_levels()) {
        if (tl.has_leafs || tl.leaf_count != 1 || (tl.pos < 0 && tl.name.empty())) {
          return classify_vote();  // nested or malformed field: no single window
        }
        // Same rule as a scalar lane: the window is the field's DECLARED
        // width, never its value's magnitude.
        const std::string key = tl.pos >= 0 ? std::to_string(tl.pos) : std::string(tl.name);
        const auto f = upass::decl_facts::lookup(st(), lm->get_lnast().get(), absl::StrCat(vo.name, ".", key));
        const uint32_t field_bits = f ? f->bits : array_elem_bits;
        if (field_bits == 0 || field_bits > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
          return classify_vote();  // undeclared field: nothing here may guess a width
        }
        if (!is_numeric(tl.scalar) || !concat_lane_fits(tl.scalar, static_cast<int>(field_bits))) {
          return classify_vote();  // over-wide field: decline rather than trip concat_op's fit assert
        }
        tuple_lanes.push_back(Fold_lane{tl.scalar, static_cast<int>(field_bits)});
      }
      lanes.insert(lanes.end(), tuple_lanes.rbegin(), tuple_lanes.rend());
      continue;
    }

    auto w = bound_width(wo);
    if (!w) {
      // The width operand is still the `nil` sentinel: prp2lnast emits every
      // window unbound because it has no type information, and upass.tolg is
      // what normally binds them from the lane's declared type. Fold anyway
      // when the lane NAMES something declared — same rule, same declared
      // facts, just applied early — so a comptime packing such as
      // `cassert((a, b)#[..] == 0ub0000_0001_0101)` resolves during
      // elaboration instead of surviving as a graph node no `cassert` can
      // read. A lane with no declared width is still left alone: guessing one
      // would silently relocate every lane above it.
      if (!vo.name.empty()) {
        if (const auto f = upass::decl_facts::lookup(st(), lm->get_lnast().get(), vo.name);
            f && f->bits > 0 && f->bits <= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
          w = static_cast<int>(f->bits);
        }
      }
      if (!w) {
        return classify_vote();  // width still `nil` — leave the node for tolg
      }
    }
    // is_numeric, not foldable: unknowns are per-lane and POSITIONAL in
    // concat_op (a lane's x-bits land in that lane's window and nowhere else),
    // so an X-carrying lane still folds precisely.
    const Dlop v = operand_value(vo);
    if (!is_numeric(v) || !concat_lane_fits(v, *w)) {
      return classify_vote();  // over-wide lane: decline rather than trip concat_op's fit assert
    }
    lanes.push_back(Fold_lane{v, *w});
  }

  if (lanes.empty()) {
    return classify_vote();
  }
  // The N-ARY form, never the binary `a.concat_op(b)` member: that one sizes
  // each operand by its SIGNIFICANT bits, so it cannot express `{a:u4, b:u2}`
  // when `a` happens to hold 1. `lanes` is complete and never touched again,
  // so the borrowed value pointers stay valid for the call.
  std::vector<Dlop::Concat_lane> dl;
  dl.reserve(lanes.size());
  for (const auto& l : lanes) {
    dl.push_back(Dlop::Concat_lane{&l.value, l.bits});
  }
  auto r = Dlop::concat_op(std::span<const Dlop::Concat_lane>(dl.data(), dl.size()));
  if (!r || r->is_invalid()) {
    return classify_vote();
  }
  store_trivial(dst_name, *r);
  return classify_vote();
}
