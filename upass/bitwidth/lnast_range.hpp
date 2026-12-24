// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>

// ── Lnast_range — signed integer value-range lattice ─────────────────────────
//
// There are NO `+inf`/`-inf` flags: a range is either a concrete
// `[min, max]` or it is `unbounded` (no information). This is the "absent when
// unbounded" model — there is no half-bounded `(-inf, hi]` / `[lo, +inf)` state,
// because under the clean type model every declared envelope supplies BOTH
// bounds (`prim_type_int(max,min)`), so bare `max`-only / `min`-only constraints
// no longer arise.
//
// Bounds are int64_t today; any arithmetic that would exceed int64_t collapses
// to `unbounded` (the conservative top of the lattice). The remaining step
// is the mechanical swap of these bounds to exact arbitrary-precision `Dlop`
// (so >64-bit envelopes need no collapse); it is deferred until `lnast_to_lgraph`
// exists to consume the published ranges.
//
// Invariant: when `unbounded` is false, `min <= max`.
// Boolean / comparison results use the hardware u1 lattice point {0, 1}.
struct Lnast_range {
  int64_t min{0};
  int64_t max{0};
  bool unbounded{true};

  // ── Constructors / named factories ────────────────────────────────────────

  static constexpr Lnast_range make_unbounded() noexcept {
    Lnast_range r;
    r.unbounded = true;
    return r;
  }

  static constexpr Lnast_range constant(int64_t v) noexcept {
    Lnast_range r;
    r.min = v;
    r.max = v;
    r.unbounded = false;
    return r;
  }

  // The hardware u1: range [0, 1]. Used for boolean and comparison results
  // (true == 1, never the signed all-ones).
  static constexpr Lnast_range boolean() noexcept { return bounded(0, 1); }

  // Bit selection and reduction produce integer 0/1, distinct from bool.
  static constexpr Lnast_range unsigned_bit() noexcept { return bounded(0, 1); }

  // ── Predicates ────────────────────────────────────────────────────────────

  bool is_constant() const noexcept { return !unbounded && min == max; }
  bool is_unbounded() const noexcept { return unbounded; }

  // True when this range covers a strictly smaller set of values than `other`.
  // An unbounded side is never narrower than anything (so we return false).
  bool is_narrower_than(const Lnast_range& other) const noexcept {
    if (unbounded) {
      return false;
    }
    if (other.unbounded) {
      return true;
    }
    return min > other.min || max < other.max;
  }

  // True iff every value representable by `other` is also representable by
  // *this — i.e. set containment *this ⊇ other. This is the type-envelope fit
  // predicate: `envelope.contains(value_range)`. Sign-agnostic
  // (compares the signed bounds directly), so a non-negative 9-bit value like
  // 255 is contained by u8's [0,255] even though its signed width is 9. An
  // unbounded value range is never contained by a bounded envelope.
  bool contains(const Lnast_range& other) const noexcept {
    if (unbounded) {
      return true;  // (-inf,+inf) ⊇ anything
    }
    if (other.unbounded) {
      return false;  // bounded never contains unbounded
    }
    return min <= other.min && max >= other.max;
  }

  // True iff all representable values are ≥ 0.
  bool is_always_positive() const noexcept { return !unbounded && min >= 0; }
  // True iff all representable values are < 0.
  bool is_always_negative() const noexcept { return !unbounded && max < 0; }
  // True when the range spans negative values (i.e. two's complement signed).
  bool is_signed() const noexcept { return unbounded || min < 0; }

  // ── Signed bit-width ──────────────────────────────────────────────────────
  // Returns the minimum number of bits needed to represent [min, max] in two's
  // complement. Returns 64 (a conservative upper bound) for unbounded ranges.
  int64_t get_sbits() const noexcept {
    if (unbounded) {
      return 64;
    }
    return std::max(sbits_for(min), sbits_for(max));
  }

  // ── Lattice operations ────────────────────────────────────────────────────

  // join: widest range covering both — used for if/else mux join.
  Lnast_range join(const Lnast_range& b) const noexcept {
    if (unbounded || b.unbounded) {
      return make_unbounded();
    }
    return bounded(std::min(min, b.min), std::max(max, b.max));
  }

  // meet: intersection — used for explicit constraints.
  // If the intersection is empty, returns unbounded (conservative fallback).
  Lnast_range meet(const Lnast_range& b) const noexcept {
    if (unbounded) {
      return b;
    }
    if (b.unbounded) {
      return *this;
    }
    int64_t lo = std::max(min, b.min);
    int64_t hi = std::min(max, b.max);
    if (lo > hi) {
      return make_unbounded();  // empty intersection → conservative
    }
    return bounded(lo, hi);
  }

  // ── Bitwise (soundness: a naive range-UNION would neither
  //    bound `a&b` from below nor `a|b`/`a^b` from above — `0x55|0xaa=0xff`
  //    escaped [0x55,0xaa]) ─────────────────────────────────────────────────

  // Smallest all-ones mask covering v (v >= 0): 0→0, 5→7, 0xaa→0xff.
  // Both operands bounded but one may be negative: every bitwise result of two
  // values that fit k signed bits fits k signed bits too. Unbounded used to
  // skip the declared-fit check, so `o:U5 = (-i3 >> i3) | x` compiled while
  // `o:U5 = -i3 >> i3` was rejected (random Pyrope fuzz, 2026-10-09).
  static Lnast_range signed_cover(const Lnast_range& a, const Lnast_range& b) noexcept {
    if (a.unbounded || b.unbounded) {
      return make_unbounded();
    }
    const auto sbits = [](int64_t v) {
      int k = 1;
      while (k < 63 && (v < -(int64_t{1} << (k - 1)) || v > (int64_t{1} << (k - 1)) - 1)) {
        ++k;
      }
      return k;
    };
    const int k = std::max({sbits(a.min), sbits(a.max), sbits(b.min), sbits(b.max)});
    if (k >= 63) {
      return make_unbounded();
    }
    return bounded(-(int64_t{1} << (k - 1)), (int64_t{1} << (k - 1)) - 1);
  }

  static constexpr int64_t ones_cover(int64_t v) noexcept {
    uint64_t u = static_cast<uint64_t>(v);
    u |= u >> 1;
    u |= u >> 2;
    u |= u >> 4;
    u |= u >> 8;
    u |= u >> 16;
    u |= u >> 32;
    return static_cast<int64_t>(u);
  }

  // a & b: for non-negatives, 0 <= a&b <= min(max_a, max_b). Any possible
  // negative operand → unbounded (sign-extension makes the bound unsafe).
  Lnast_range band(const Lnast_range& b) const noexcept {
    if (!unbounded && !b.unbounded && is_constant() && b.is_constant()) {
      return constant(min & b.min);  // single points fold exactly (any sign)
    }
    // A non-negative operand bounds the result on its own: `x & y` keeps only
    // bits x has, whatever y is (any sign, even unknown).
    const bool a_nonneg = !unbounded && min >= 0;
    const bool b_nonneg = !b.unbounded && b.min >= 0;
    if (a_nonneg && b_nonneg) {
      return bounded(0, std::min(max, b.max));
    }
    if (a_nonneg || b_nonneg) {
      return bounded(0, a_nonneg ? max : b.max);
    }
    return signed_cover(*this, b);
  }

  // a | b: for non-negatives, max(min_a, min_b) <= a|b <= min(ones-cover of the
  // wider operand's max, max_a + max_b) (OR never sets a bit above either operand's
  // top bit, and never exceeds the sum).
  Lnast_range bor(const Lnast_range& b) const noexcept {
    if (!unbounded && !b.unbounded && is_constant() && b.is_constant()) {
      return constant(min | b.min);  // single points fold exactly (any sign)
    }
    if (unbounded || b.unbounded) {
      return make_unbounded();
    }
    if (min < 0 || b.min < 0) {
      return signed_cover(*this, b);
    }
    // For non-negatives a|b <= a+b as well, which keeps a bound that is not a power
    // of two (`((r%6) << 1) | lane` stays within [0, 11], not [0, 15]).
    int64_t hi = ones_cover(std::max(max, b.max));
    int64_t sum;
    if (!add_overflow(max, b.max, sum)) {
      hi = std::min(hi, sum);
    }
    return bounded(std::max(min, b.min), hi);
  }

  // a ^ b: for non-negatives, 0 <= a^b <= ones-cover of the wider max.
  Lnast_range bxor(const Lnast_range& b) const noexcept {
    if (!unbounded && !b.unbounded && is_constant() && b.is_constant()) {
      return constant(min ^ b.min);  // single points fold exactly (any sign)
    }
    if (unbounded || b.unbounded) {
      return make_unbounded();
    }
    if (min < 0 || b.min < 0) {
      return signed_cover(*this, b);
    }
    return bounded(0, ones_cover(std::max(max, b.max)));
  }

  // ~x = -x - 1, exactly: range flips to [-max-1, -min-1].
  Lnast_range bnot() const noexcept {
    if (unbounded) {
      return make_unbounded();
    }
    return bounded(-max - 1, -min - 1);
  }

  // The typed `~` of an unsigned `bits`-wide value (user ruling 26): only the
  // low `bits` bits flip, `(~x) mod 2^bits`. An operand inside [0, 2^bits - 1]
  // (every unsigned-typed one) maps exactly to [2^bits-1-max, 2^bits-1-min];
  // anything else lands somewhere in the window. Too wide for an i64: unbounded.
  Lnast_range bnot_bits(int64_t bits) const noexcept {
    if (bits <= 0 || bits >= 63) {
      return make_unbounded();
    }
    const int64_t ones = (int64_t{1} << bits) - 1;
    if (!unbounded && min >= 0 && max <= ones) {
      return bounded(ones - max, ones - min);
    }
    return bounded(0, ones);
  }

  // ── Arithmetic ────────────────────────────────────────────────────────────

  Lnast_range add(const Lnast_range& b) const noexcept {
    if (unbounded || b.unbounded) {
      return make_unbounded();
    }
    int64_t lo, hi;
    if (add_overflow(min, b.min, lo) || add_overflow(max, b.max, hi)) {
      return make_unbounded();
    }
    return bounded(lo, hi);
  }

  Lnast_range sub(const Lnast_range& b) const noexcept {
    if (unbounded || b.unbounded) {
      return make_unbounded();
    }
    // [a.min - b.max, a.max - b.min]
    int64_t lo, hi;
    if (sub_overflow(min, b.max, lo) || sub_overflow(max, b.min, hi)) {
      return make_unbounded();
    }
    return bounded(lo, hi);
  }

  Lnast_range mul(const Lnast_range& b) const noexcept {
    if (unbounded || b.unbounded) {
      return make_unbounded();
    }
    using i128 = __int128;
    i128 c0 = (i128)min * b.min;
    i128 c1 = (i128)min * b.max;
    i128 c2 = (i128)max * b.min;
    i128 c3 = (i128)max * b.max;
    i128 lo = std::min({c0, c1, c2, c3});
    i128 hi = std::max({c0, c1, c2, c3});
    constexpr i128 kMin = (i128)std::numeric_limits<int64_t>::min();
    constexpr i128 kMax = (i128)std::numeric_limits<int64_t>::max();
    if (lo < kMin || hi > kMax) {
      return make_unbounded();
    }
    return bounded((int64_t)lo, (int64_t)hi);
  }

  Lnast_range neg() const noexcept {
    if (unbounded) {
      return make_unbounded();
    }
    if (min == std::numeric_limits<int64_t>::min()) {
      return make_unbounded();  // INT64_MIN negation overflow
    }
    return bounded(-max, -min);
  }

  // Integer division. For any integer divisor d with |d| >= 1,
  // |a / d| <= |a|, so the quotient fits the dividend's magnitude. (d == 0 is
  // undefined; we don't model it.) Non-negative dividend with strictly-positive
  // divisor stays in [0, a.max].
  Lnast_range div(const Lnast_range& b) const noexcept {
    if (unbounded) {
      return make_unbounded();
    }
    // Two known endpoints fold the quotient exactly (mirrors band/bor/bxor);
    // the loose [-|a|,|a|] bound below otherwise rejects e.g. (-9)/3 against a
    // declared int(-3,3). Guard the INT64_MIN/-1 overflow corner.
    if (!b.unbounded && is_constant() && b.is_constant() && b.min != 0 && !(min == std::numeric_limits<int64_t>::min() && b.min == -1)) {
      return constant(min / b.min);  // truncated integer division, any sign
    }
    // A divisor range that excludes 0: truncating division is monotone in each
    // operand over each sign region, so the extremes sit at the four corners
    // (`u5 / 17` is [0, 1], not [0, 31]). The INT64_MIN / -1 corner overflows.
    if (!b.unbounded && (b.min > 0 || b.max < 0)) {
      if (min == std::numeric_limits<int64_t>::min() && b.min <= -1 && b.max >= -1) {
        return make_unbounded();
      }
      const int64_t c[4] = {min / b.min, min / b.max, max / b.min, max / b.max};
      return bounded(*std::min_element(c, c + 4), *std::max_element(c, c + 4));
    }
    int64_t m;
    if (!magnitude(m)) {
      return make_unbounded();  // INT64_MIN — can't take |.|
    }
    // A divisor range that includes 0 changes nothing here: x / 0 has no value
    // (Dlop yields invalid) and is not modeled, and every defined quotient of a
    // non-negative dividend by a non-negative divisor is in [0, a.max]. Keying
    // this on b.min >= 1 put a u25 / u15 quotient at [-2^25+1, ...] and failed
    // its own declared unsigned range (fixme_hier_test's leaf2).
    if (min >= 0 && !b.unbounded && b.min >= 0) {
      return bounded(0, max);
    }
    return bounded(-m, m);
  }

  // Integer remainder. |a % d| < |d| and |a % d| <= |a|; the sign
  // follows the dividend (truncated semantics). Falls back to the dividend's
  // magnitude when the divisor is unknown.
  Lnast_range mod(const Lnast_range& b) const noexcept {
    if (!unbounded && !b.unbounded && is_constant() && b.is_constant() && b.min != 0 && !(min == std::numeric_limits<int64_t>::min() && b.min == -1)) {
      return constant(min % b.min);
    }
    int64_t bound;
    const bool bounded_dividend = !unbounded && magnitude(bound);
    int64_t divisor;
    if (!b.unbounded && b.magnitude(divisor) && divisor != 0) {
      bound = bounded_dividend ? std::min(bound, divisor - 1) : divisor - 1;
    } else if (!bounded_dividend || (b.is_constant() && b.min == 0)) {
      return make_unbounded();
    }
    return bounded(!unbounded && min >= 0 ? 0 : -bound, !unbounded && max <= 0 ? 0 : bound);
  }

  // Sign-extend to a signed value whose sign bit sits at position `sign_bit`
  // (0-indexed). The result lies in [-2^sign_bit, 2^sign_bit - 1].
  // sign_bit < 0 or too wide → unbounded.
  static Lnast_range sext_to(int64_t sign_bit) noexcept {
    if (sign_bit < 0 || sign_bit >= 63) {
      return make_unbounded();
    }
    const int64_t lo = -(int64_t{1} << sign_bit);
    const int64_t hi = (int64_t{1} << sign_bit) - 1;
    return bounded(lo, hi);
  }

  // Every pattern of the bits that hold this range is one of its values (a U8,
  // an S5; not `Unsigned(max=4)`, whose 3 bits also hold 5 to 7).
  bool is_bit_window() const noexcept {
    const auto window = bit_window();
    return !unbounded && min == window.min && max == window.max;
  }
  // Every value of the bits that hold this range.
  Lnast_range bit_window() const noexcept {
    if (unbounded) {
      return *this;
    }
    int bits = 0;
    while (bits < 62 && ((max >> bits) > 0 || (min >> bits) < -1)) {
      ++bits;
    }
    return min < 0 ? sext_to(bits) : bounded(0, (int64_t{1} << bits) - 1);
  }

  // Logical shift left. The result envelope must cover EVERY shift in
  // [amt.min, amt.max]: a negative endpoint shifted by MORE gets more
  // negative, a positive one larger — evaluate both value endpoints at both
  // extreme shifts. Conservative: returns unbounded when b is not
  // bounded-positive or any candidate overflows int64.
  Lnast_range shl(const Lnast_range& amt) const noexcept {
    if (unbounded || amt.unbounded || amt.min < 0) {
      return make_unbounded();
    }
    if (amt.min > 62 || amt.max > 62) {
      return make_unbounded();
    }
    using i128 = __int128;
    const i128 c[4] = {(i128)min << amt.min, (i128)min << amt.max, (i128)max << amt.min, (i128)max << amt.max};
    i128 lo = c[0];
    i128 hi = c[0];
    for (int i = 1; i < 4; ++i) {
      lo = c[i] < lo ? c[i] : lo;
      hi = c[i] > hi ? c[i] : hi;
    }
    constexpr i128 kMin = (i128)std::numeric_limits<int64_t>::min();
    constexpr i128 kMax = (i128)std::numeric_limits<int64_t>::max();
    if (lo < kMin || hi > kMax) {
      return make_unbounded();
    }
    return bounded((int64_t)lo, (int64_t)hi);
  }

  // Arithmetic shift right. Same both-endpoints-at-both-extreme-shifts rule
  // as shl: the old form shifted BOTH endpoints by amt.min only, so
  // `2047 >>> [0..10]` stamped [2047,2047] while the folded value was 1 — a
  // false "does not fit its declared range" error (the VIAluFixPoint /
  // ExeUnitImp_13 regen-.v re-read cluster). Conservative when b is unknown.
  Lnast_range sra(const Lnast_range& amt) const noexcept {
    if (unbounded || amt.unbounded || amt.min < 0) {
      return make_unbounded();
    }
    const int64_t s_lo = amt.min > 63 ? 63 : amt.min;
    const int64_t s_hi = amt.max > 63 ? 63 : amt.max;
    const int64_t c[4] = {min >> s_lo, min >> s_hi, max >> s_lo, max >> s_hi};
    int64_t lo = c[0];
    int64_t hi = c[0];
    for (int i = 1; i < 4; ++i) {
      lo = std::min(lo, c[i]);
      hi = std::max(hi, c[i]);
    }
    return bounded(lo, hi);
  }

private:
  // ── Helpers ───────────────────────────────────────────────────────────────

  static constexpr Lnast_range bounded(int64_t lo, int64_t hi) noexcept {
    Lnast_range r;
    r.min = lo;
    r.max = hi;
    r.unbounded = false;
    return r;
  }

  // Largest |endpoint| of a bounded range, into `out`. Returns false if either
  // endpoint is INT64_MIN (whose magnitude overflows int64_t).
  bool magnitude(int64_t& out) const noexcept {
    constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
    if (min == kMin || max == kMin) {
      return false;
    }
    out = std::max(min < 0 ? -min : min, max < 0 ? -max : max);
    return true;
  }

  // Minimum signed bits to represent the value v in two's complement.
  static constexpr int64_t sbits_for(int64_t v) noexcept {
    if (v >= 0) {
      return static_cast<int64_t>(std::bit_width(static_cast<uint64_t>(v))) + 1;
    }
    return static_cast<int64_t>(std::bit_width(static_cast<uint64_t>(-v - 1))) + 1;
  }

  static bool add_overflow(int64_t a, int64_t b, int64_t& result) noexcept {
    using i128 = __int128;
    i128 r = (i128)a + b;
    if (r < std::numeric_limits<int64_t>::min() || r > std::numeric_limits<int64_t>::max()) {
      return true;
    }
    result = (int64_t)r;
    return false;
  }

  static bool sub_overflow(int64_t a, int64_t b, int64_t& result) noexcept {
    using i128 = __int128;
    i128 r = (i128)a - b;
    if (r < std::numeric_limits<int64_t>::min() || r > std::numeric_limits<int64_t>::max()) {
      return true;
    }
    result = (int64_t)r;
    return false;
  }
};
