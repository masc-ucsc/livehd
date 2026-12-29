// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Backend-agnostic combinational arithmetic expansion for pass.abc.
//
// Non-trivial cells (Sum, comparators) are expanded into a network of trivial
// gates here, then handed to ABC's normal optimize+map flow (the chosen adder
// only seeds the AIG; ABC is free to re-synthesize it). The builders speak an
// abstract `Ops` bit-algebra so they carry no ABC dependency and can be unit
// tested against a plain software bit model (see abc_arith_test.cpp). abc_map
// instantiates them with Bit = Abc_Obj_t* and an Ops that emits Hop nodes.
//
// `Ops` is any type exposing (Bit is a small copyable handle):
//     Bit zero();  Bit one();  Bit inv(Bit);
//     Bit and_(Bit, Bit);  Bit or_(Bit, Bit);  Bit xor_(Bit, Bit);
//
// All bit vectors are LSB-first and equal length (== the operating width W).
//
// Extending to new architectures (e.g. Han-Carlson, Sklansky) or new complex
// cells (the barrel shifter is next, see todo) means adding a builder here plus
// a dispatch arm in abc_map.cpp; nothing else changes.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace livehd::synth::arith {

enum class Adder_kind { rca, cska, cla, prefix, brent, sklansky };

inline std::optional<Adder_kind> parse_adder_kind(std::string_view s) {
  if (s == "rca") {
    return Adder_kind::rca;
  }
  if (s == "cska") {
    return Adder_kind::cska;
  }
  if (s == "cla") {
    return Adder_kind::cla;
  }
  if (s == "prefix") {
    return Adder_kind::prefix;
  }
  if (s == "brent") {
    return Adder_kind::brent;
  }
  if (s == "sklansky") {
    return Adder_kind::sklansky;
  }
  return std::nullopt;
}

// Combinational multiplier architecture (mirrors Adder_kind). `array` is the
// simple shift-and-add multiplier; `tree` sums partial products in balanced
// pairs. `csa` compresses three rows to two without propagating carries until
// the final addition. `tdm` (three-greedy / three-dimensional method) compresses
// the partial-product matrix column by column: each step full-adds the three
// earliest-arriving signals of a column (sum +2 levels, carry +1) until two
// remain, then one final addition. It uses signed Baugh-Wooley encoding at
// native operand widths, which is why it also gives a squarer. All reuse the
// selected adder for carry propagation.
// Dadda uses the same matrix with parallel, height-limited reduction stages.
enum class Mult_kind { array, tree, csa, tdm, dadda };

inline std::optional<Mult_kind> parse_mult_kind(std::string_view s) {
  if (s == "tree") {
    return Mult_kind::tree;
  }
  if (s == "array") {
    return Mult_kind::array;
  }
  if (s == "csa") {
    return Mult_kind::csa;
  }
  if (s == "dadda") {
    return Mult_kind::dadda;
  }
  if (s == "tdm" || s == "sn") {  // `sn` is the deprecated spelling
    return Mult_kind::tdm;
  }
  return std::nullopt;
}

// Default CSKA skip-block / CLA lookahead-group width derived from the adder
// width W: a few wide blocks for big adders, halves for medium, a single block
// for small ones. Always >= 1. (RCA ignores block size.)
inline int default_block_size(int w) {
  int bs = w > 16 ? w / 4 : (w > 8 ? w / 2 : w);
  return bs < 1 ? 1 : bs;
}

template <class Bit>
struct Add_result {
  std::vector<Bit> sum;
  Bit carry_out;
  Bit last_carry{};  // into the highest bit
};

// sum = a ^ b ^ cin ; cout = majority(a,b,cin) = (a&b) | (cin & (a^b)).
template <class Bit, class Ops>
inline void full_adder(Ops& ops, Bit a, Bit b, Bit cin, Bit& sum, Bit& cout) {
  Bit axb = ops.xor_(a, b);
  sum = ops.xor_(axb, cin);
  cout = ops.or_(ops.and_(a, b), ops.and_(cin, axb));
}

template <class Bit, class Ops>
inline std::vector<Bit> bv_invert(Ops& ops, const std::vector<Bit>& v) {
  std::vector<Bit> r;
  r.reserve(v.size());
  for (const auto& b : v) {
    r.push_back(ops.inv(b));
  }
  return r;
}

// Ripple-carry: one full-adder per bit, carry chained LSB -> MSB.
template <class Bit, class Ops>
inline Add_result<Bit> rca_add(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, Bit cin) {
  int w = static_cast<int>(a.size());
  Add_result<Bit> r;
  r.sum.resize(w);
  Bit carry = cin;
  for (int i = 0; i < w; ++i) {
    Bit s;
    Bit c;
    full_adder(ops, a[i], b[i], carry, s, c);
    r.sum[i] = s;
    r.last_carry = carry;
    carry = c;
  }
  r.carry_out = carry;
  return r;
}

// Carry-skip: blocks of block_size ripple internally; a block whose bits all
// propagate (p_i = a_i^b_i all 1) lets the incoming carry skip to the block
// output via `ripple_cout | (P_block & block_cin)`. Functionally identical to
// RCA (block_cout == ripple_cout); the skip OR is the structural distinction
// that seeds a faster carry path for ABC.
template <class Bit, class Ops>
inline Add_result<Bit> cska_add(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, Bit cin, int block_size) {
  int w = static_cast<int>(a.size());
  if (block_size < 1) {
    block_size = 1;
  }
  Add_result<Bit> r;
  r.sum.resize(w);
  Bit block_cin = cin;
  for (int base = 0; base < w; base += block_size) {
    int hi = std::min(base + block_size, w);
    Bit carry = block_cin;
    Bit pall{};  // value-init: inner loop always runs (hi>base), so this is overwritten before use; silences -Wmaybe-uninitialized
    bool first = true;
    for (int i = base; i < hi; ++i) {
      Bit p = ops.xor_(a[i], b[i]);
      Bit s;
      Bit c;
      full_adder(ops, a[i], b[i], carry, s, c);
      r.sum[i] = s;
      r.last_carry = carry;
      carry = c;
      pall = first ? p : ops.and_(pall, p);
      first = false;
    }
    // block carry-out = ripple carry-out OR (all-propagate AND block carry-in)
    block_cin = ops.or_(carry, ops.and_(pall, block_cin));
  }
  r.carry_out = block_cin;
  return r;
}

// Carry-lookahead: within each block of block_size, every carry is computed
// directly (flattened) from the block carry-in and the per-bit generate/
// propagate (g_i=a_i&b_i, p_i=a_i^b_i), so the in-block carry path is shallow;
// block carries ripple between blocks (single-level CLA).
template <class Bit, class Ops>
inline Add_result<Bit> cla_add(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, Bit cin, int block_size) {
  int w = static_cast<int>(a.size());
  if (block_size < 1) {
    block_size = 1;
  }
  Add_result<Bit> r;
  r.sum.resize(w);
  Bit block_cin = cin;
  for (int base = 0; base < w; base += block_size) {
    int hi = std::min(base + block_size, w);
    int n = hi - base;
    std::vector<Bit> g(n);
    std::vector<Bit> p(n);
    for (int k = 0; k < n; ++k) {
      g[k] = ops.and_(a[base + k], b[base + k]);
      p[k] = ops.xor_(a[base + k], b[base + k]);
    }
    Bit carry = block_cin;  // carry into the current bit (c_k)
    for (int k = 0; k < n; ++k) {
      r.sum[base + k] = ops.xor_(p[k], carry);
      r.last_carry = carry;
      // c_{k+1} = g_k | (p_k & g_{k-1}) | ... | (p_k..p_1 & g_0) | (p_k..p_0 & block_cin)
      Bit acc = g[k];
      Bit prodp = p[k];
      for (int j = k - 1; j >= 0; --j) {
        acc = ops.or_(acc, ops.and_(prodp, g[j]));
        prodp = ops.and_(prodp, p[j]);
      }
      carry = ops.or_(acc, ops.and_(prodp, block_cin));
    }
    block_cin = carry;
  }
  r.carry_out = block_cin;
  return r;
}

// Parallel prefix: each doubling round combines disjoint generate/propagate
// intervals from the previous round. Carries depend on O(log W) gate levels,
// including non-power-of-two widths and a dynamic incoming carry. This is
// Boolean construction only; it does not call an optimizer or mapper.
template <class Bit, class Ops>
inline Add_result<Bit> prefix_add(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, Bit cin, bool sklansky = false) {
  const size_t w = a.size();
  Add_result<Bit> r;
  r.sum.resize(w);
  if (w == 0) {
    r.carry_out = cin;
    return r;
  }
  std::vector<Bit> p(w), g(w);
  for (size_t i = 0; i < w; ++i) {
    p[i] = ops.xor_(a[i], b[i]);
    g[i] = ops.and_(a[i], b[i]);
  }
  const auto bit_p = p;
  for (size_t distance = 1; distance < w; distance *= 2) {
    const auto old_p = p, old_g = g;
    for (size_t i = distance; i < w; ++i) {
      // Kogge-Stone combines every pair at this distance. Sklansky
      // broadcasts the last prefix of the low half to the high half.
      if (sklansky && !(i & distance)) {
        continue;
      }
      const size_t low = sklansky ? (i & ~(distance - 1)) - 1 : i - distance;
      g[i] = ops.or_(old_g[i], ops.and_(old_p[i], old_g[low]));
      p[i] = ops.and_(old_p[i], old_p[low]);
    }
  }
  for (size_t i = 0; i < w; ++i) {
    const auto carry = i == 0 ? cin : ops.or_(g[i - 1], ops.and_(p[i - 1], cin));
    r.sum[i] = ops.xor_(bit_p[i], carry);
    r.last_carry = carry;
  }
  r.carry_out = ops.or_(g.back(), ops.and_(p.back(), cin));
  return r;
}

// Brent-Kung: an up-sweep reduces adjacent generate/propagate groups, then
// a sparse down-sweep supplies the remaining prefixes. Unlike prefix_add's
// all-prefix doubling network, this uses O(W) prefix cells. Fold the dynamic
// carry-in into bit zero's generate; sums retain the original bit propagates.
// The earliest long carry, the root of the tree, is the one out of the highest power of two. `root` picks the carry out of that
// many bits instead: the lowest groups are the incomplete ones then.
template <class Bit, class Ops>
inline Add_result<Bit> brent_add(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, Bit cin, size_t root = 0) {
  const size_t w = a.size();
  Add_result<Bit> r;
  r.sum.resize(w);
  if (w == 0) {
    r.carry_out = cin;
    return r;
  }
  std::vector<Bit> p(w), g(w);
  for (size_t i = 0; i < w; ++i) {
    p[i] = ops.xor_(a[i], b[i]);
    g[i] = ops.and_(a[i], b[i]);
  }
  const auto bit_p = p;
  g[0] = ops.or_(g[0], ops.and_(p[0], cin));
  const auto empty = root == 0 ? 0 : std::bit_ceil(root) - root;  // places below bit zero
  const auto combine = [&](size_t hi, size_t lo) {
    if (lo >= empty) {
      g[hi - empty] = ops.or_(g[hi - empty], ops.and_(p[hi - empty], g[lo - empty]));
      p[hi - empty] = ops.and_(p[hi - empty], p[lo - empty]);
    }
  };
  const auto places = empty + w;
  size_t step = 2;
  for (; step / 2 < places; step *= 2) {
    for (size_t i = step - 1; i < places; i += step) {
      combine(i, i - step / 2);
    }
  }
  for (step /= 2; step >= 2; step /= 2) {
    for (size_t i = 3 * step / 2 - 1; i < places; i += step) {
      combine(i, i - step / 2);
    }
  }
  for (size_t i = 0; i < w; ++i) {
    r.last_carry = i == 0 ? cin : g[i - 1];
    r.sum[i] = ops.xor_(bit_p[i], r.last_carry);
  }
  r.carry_out = g.back();
  return r;
}

// Dispatch on the selected architecture. `a`, `b` equal length; `cin` the
// incoming carry (one() for the +1 of a two's-complement subtract). `root`: the carry out of that many bits matters most.
template <class Bit, class Ops>
inline Add_result<Bit> build_add(Adder_kind kind, int block_size, Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, Bit cin, size_t root = 0) {
  switch (kind) {
    case Adder_kind::cska  : return cska_add(ops, a, b, cin, block_size);
    case Adder_kind::cla   : return cla_add(ops, a, b, cin, block_size);
    case Adder_kind::prefix: return prefix_add(ops, a, b, cin);
    case Adder_kind::sklansky: return prefix_add(ops, a, b, cin, true);
    case Adder_kind::brent : return brent_add(ops, a, b, cin, root);
    case Adder_kind::rca   : break;
  }
  return rca_add(ops, a, b, cin);
}

// Above the highest bit of its operands a signed sum only repeats its sign. That is the majority of both sign bits and the
// inverted carry into them, so no carry has to pass them. What compares the sign with the bit below it, as an overflow test
// does, then waits for one carry and for nothing else.
template <class Bit, class Ops>
inline std::vector<Bit> add_rows(Adder_kind kind, int block_size, Ops& ops, std::vector<Bit> a, std::vector<Bit> b, Bit cin) {
  const auto out_w = a.size();
  auto width = out_w;
  if constexpr (requires { a[0] == b[0]; }) {
    while (width > 1 && a[width - 1] == a[width - 2] && b[width - 1] == b[width - 2]) {
      --width;
    }
  }
  a.resize(width);
  b.resize(width);
  auto r = build_add(kind, block_size, ops, a, b, cin, width < out_w ? width - 1 : 0);
  if (width < out_w) {
    const auto x = a.back(), y = b.back();
    r.sum.resize(out_w, ops.or_(ops.and_(x, y), ops.and_(ops.inv(r.last_carry), ops.xor_(x, y))));
  }
  return std::move(r.sum);
}

// Whether `x - y` keeps y as it is, `~(y + ~x)`, or x, `x + ~y + 1`. With one answer for both orders `x - y`, `y - x` and
// `x < y` have the same propagate and generate signals and share most of their carry trees. The later signal keeps its value:
// a difference mostly names the earlier one first, and then needs no carry into the lowest bit. Only numbers order the signals
// the same way on every run, addresses do not.
template <class Bit, class Ops>
inline bool second_leads(Ops& ops, const std::vector<Bit>& x, const std::vector<Bit>& y) {
  if constexpr (std::is_integral_v<Bit>) {
    const auto constant = [&](Bit bit) { return bit == ops.zero() || bit == ops.one(); };
    for (size_t i = 0; i < std::min(x.size(), y.size()); ++i) {
      if (x[i] != y[i] && !constant(x[i]) && !constant(y[i])) {
        return x[i] < y[i];
      }
    }
  }
  return true;
}

// x - y for rows of one width.
template <class Bit, class Ops>
inline std::vector<Bit> subtract_rows(Adder_kind kind, int block_size, Ops& ops, const std::vector<Bit>& x, const std::vector<Bit>& y) {
  if (second_leads(ops, x, y)) {
    return bv_invert(ops, add_rows(kind, block_size, ops, y, bv_invert(ops, x), ops.zero()));
  }
  return add_rows(kind, block_size, ops, x, bv_invert(ops, y), ops.one());
}

// Terms of one weight share a column. An adder takes two or three of them, leaves their sum there and puts the carry into
// the next column. `level` is the depth of a term.
template <class Bit>
struct Column_term {
  Bit bit;
  uint32_t level;
};
template <class Bit>
using Term_column = std::vector<Column_term<Bit>>;

// Descending depth, stable ties: popping from the back selects the least
// deep signals in the same order as SN, including carries from the left.
template <class Bit>
inline void push_term(Term_column<Bit>& column, Bit bit, uint32_t level) {
  auto at = std::find_if(column.begin(), column.end(), [level](const auto& t) { return t.level < level; });
  column.insert(at, {bit, level});
}

// Leave at most two terms in each of the first `width` columns. A stage works on all columns at once and hands its carries to
// the next one, so no carry runs along the columns.
template <class Bit, class Ops>
inline void reduce_in_stages(Ops& ops, std::vector<Term_column<Bit>>& columns, size_t width) {
  using Term = Column_term<Bit>;
  // Plan backwards from two rows. In a stage, count the incoming carries
  // against the height limit but never feed them to a second compressor.
  size_t height = 0;
  for (const auto& column : columns) {
    height = std::max(height, column.size());
  }
  std::vector<size_t> targets;
  for (size_t h = 2; h < height; h += h / 2) {
    targets.push_back(h);
  }
  for (auto stage = targets.rbegin(); stage != targets.rend(); ++stage) {
    std::vector<Term_column<Bit>> next(width + 1);
    for (size_t i = 0; i < width; ++i) {
      auto& input = columns[i];
      auto& output = next[i];
      while (input.size() + output.size() > *stage) {
        const bool half = input.size() + output.size() == *stage + 1;
        const auto x = input.back();
        input.pop_back();
        const auto y = input.back();
        input.pop_back();
        const auto z = half ? Term{ops.zero(), 0} : input.back();
        if (!half) {
          input.pop_back();
        }
        auto sum = ops.zero(), carry = ops.zero();
        full_adder(ops, x.bit, y.bit, z.bit, sum, carry);
        // The third input passes one XOR less than the first two. A half adder has only that one XOR.
        const auto level = half ? y.level : std::max(y.level + 1, z.level);
        push_term(output, sum, level + 1);
        push_term(next[i + 1], carry, level);
      }
      for (const auto& term : input) {
        push_term(output, term.bit, term.level);
      }
    }
    columns.swap(next);
  }
}

// The same with the fewest adders: `add` takes the three shallowest terms of a column, from the first column on, until no
// column has more than two. Both rows add up to what the columns did, modulo 2^width.
template <class Bit, class Ops, class Adder>
inline std::array<std::vector<Bit>, 2> reduce_to_rows(Ops& ops, std::vector<Term_column<Bit>>& columns, size_t width, const Adder& add) {
  std::vector<Bit> row0(width, ops.zero()), row1(width, ops.zero());
  for (size_t i = 0; i < width; ++i) {
    auto& column = columns[i];
    while (column.size() > 2) {
      const auto pop = [&]() {
        auto t = column.back();
        column.pop_back();
        return t;
      };
      auto x = pop(), y = pop(), z = pop();
      // Complement all three inputs when a one is present. Complementing
      // both outputs restores the full-adder identity and exposes constants.
      bool complement = false;
      if constexpr (requires { x.bit == ops.one(); }) {
        complement = x.bit == ops.one() || y.bit == ops.one() || z.bit == ops.one();
      }
      if (complement) {
        x.bit = ops.inv(x.bit);
        y.bit = ops.inv(y.bit);
        z.bit = ops.inv(z.bit);
      }
      auto [sum, carry] = add(x, y, z);
      if (complement) {
        sum.bit = ops.inv(sum.bit);
        carry.bit = ops.inv(carry.bit);
      }
      push_term(column, sum.bit, sum.level);
      push_term(columns[i + 1], carry.bit, carry.level);
    }
    if (!column.empty()) {
      row0[i] = column[0].bit;
    }
    if (column.size() == 2) {
      row1[i] = column[1].bit;
    }
  }
  return {std::move(row0), std::move(row1)};
}

// One independently sized operand of an n-input Sum. Subtract operands
// contribute -value; signed operands extend from their own most significant bit.
template <class Bit>
struct Sum_operand {
  std::vector<Bit> bits;
  bool is_signed = false;
  bool subtract = false;
};

// A single modular n-input adder realization. Compress the columns to two rows
// and add those with the selected architecture.
// Width extension/truncation belongs here, so callers need not pad every input
// to the largest source width. Each output realization requests its own width.
template <class Bit, class Ops>
inline std::vector<Bit> build_sum(Adder_kind kind, int block_size, Ops& ops, const std::vector<Sum_operand<Bit>>& operands, int out_w) {
  if (out_w <= 0) {
    return {};
  }
  const auto negatives = std::ranges::count_if(operands, &Sum_operand<Bit>::subtract);
  // The common binary subtract needs only a carry-in, not a third row.
  if (operands.size() <= 2 && negatives <= 1) {
    std::vector<std::vector<Bit>> added, subtracted;
    for (const auto& operand : operands) {
      auto row = operand.bits;
      row.resize(out_w, operand.is_signed && !operand.bits.empty() ? operand.bits.back() : ops.zero());
      (operand.subtract ? subtracted : added).push_back(std::move(row));
    }
    while (added.size() + subtracted.size() < 2) {
      added.emplace_back(out_w, ops.zero());
    }
    return subtracted.empty() ? add_rows(kind, block_size, ops, added[0], added[1], ops.zero()) : subtract_rows(kind, block_size, ops, added[0], subtracted[0]);
  }
  std::vector<Term_column<Bit>> columns(out_w + 1);
  std::vector<bool> ones(out_w);  // the constant part of the sum
  const auto add_constant = [&](int at, bool minus) {
    for (; at < out_w; ++at) {
      ones[at] = !ones[at];
      if (ones[at] != minus) {
        break;  // no carry or borrow is left
      }
    }
  };
  for (const auto& operand : operands) {
    const int bits = static_cast<int>(operand.bits.size());
    for (int i = 0; i < (operand.is_signed && bits > 0 ? out_w : std::min(bits, out_w)); ++i) {
      auto bit = operand.bits[std::min(i, bits - 1)];
      if constexpr (requires { bit == ops.zero(); }) {
        if (bit == ops.zero()) {
          continue;
        }
        if (bit == ops.one()) {
          add_constant(i, operand.subtract);
          continue;
        }
      }
      if (operand.subtract) {  // -b = (1 - b) - 1
        bit = ops.inv(bit);
        add_constant(i, true);
      }
      push_term(columns[i], bit, 0);
    }
  }
  // A ripple carry stands for the smallest circuit.
  const bool smallest = kind == Adder_kind::rca;
  if (smallest && negatives > 0 && negatives < std::ssize(operands) && std::find(ones.begin() + 1, ones.end(), true) != ones.end()) {
    // The inverted bits of a narrow operand leave a constant one in every column above it. Adding up on its own what has to be
    // subtracted takes as many full adders and no constants.
    const auto total = [&](bool subtract) {
      std::vector<Sum_operand<Bit>> parts;
      for (const auto& operand : operands) {
        if (operand.subtract == subtract) {
          parts.push_back({operand.bits, operand.is_signed, false});
        }
      }
      if (parts.size() > 1) {
        parts = {{build_sum(kind, block_size, ops, parts, out_w), false, false}};
      }
      parts.front().subtract = subtract;
      return parts.front();
    };
    std::vector<Sum_operand<Bit>> both{total(false)};
    both.push_back(total(true));
    return build_sum(kind, block_size, ops, both, out_w);
  }
  // The final adder takes one more term of the first column.
  auto carry_in = ops.zero();
  if (ones[0]) {
    carry_in = ops.one();
    ones[0] = false;
  } else if (columns[0].size() > std::max<size_t>(2, columns[1].size())) {
    carry_in = columns[0].back().bit;
    columns[0].pop_back();
  }
  for (int i = 0; i < out_w; ++i) {
    if (ones[i]) {
      push_term(columns[i], ops.one(), 0);
    }
  }
  if (!smallest) {
    reduce_in_stages(ops, columns, out_w);
  }
  using Term = Column_term<Bit>;
  const auto [row0, row1] = reduce_to_rows(ops, columns, out_w, [&](const Term& x, const Term& y, const Term& z) {
    const auto level = std::max(y.level + 1, z.level);
    std::pair<Term, Term> out{{ops.zero(), level + 1}, {ops.zero(), level}};
    full_adder(ops, x.bit, y.bit, z.bit, out.first.bit, out.second.bit);
    return out;
  });
  return add_rows(kind, block_size, ops, row0, row1, carry_in);
}

// How many of `bits` are one: the single column of a multi-operand adder. It is reduced in stages, the shallowest bits
// first, and only the last two rows meet in an adder. Adding the counts of neighbouring groups in pairs takes as many full
// adders, but a carry chain in every level.
template <class Bit, class Ops>
inline std::vector<Bit> build_popcount(Adder_kind kind, int block_size, Ops& ops, const std::vector<Bit>& bits, int out_w) {
  const size_t width = std::bit_width(bits.size());
  std::vector<Term_column<Bit>> columns(width + 1);
  for (const auto& bit : bits) {
    if constexpr (requires { bit == ops.zero(); }) {
      if (bit == ops.zero()) {
        continue;
      }
    }
    columns[0].push_back({bit, 0});
  }
  reduce_in_stages(ops, columns, width);
  std::array<std::vector<Bit>, 2> rows;
  for (auto& row : rows) {
    row.assign(width, ops.zero());
  }
  for (size_t i = 0; i < width; ++i) {
    for (size_t j = 0; j < columns[i].size(); ++j) {
      rows[j][i] = columns[i][j].bit;
    }
  }
  auto count = width == 0 ? std::vector<Bit>{} : add_rows(kind, block_size, ops, rows[0], rows[1], ops.zero());
  count.resize(out_w, ops.zero());
  return count;
}

// Restoring division. Operands have equal width; their signedness is
// independent, so a mixed signed/unsigned expression keeps its numeric values.
// Each step subtracts the divisor from the shifted partial remainder and keeps
// that subtraction only if it did not borrow. The extra remainder bit prevents
// overflow when the divisor occupies the full input width.
template <class Bit, class Ops>
inline std::vector<Bit> build_div(Adder_kind kind, int block_size, Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, bool a_signed, bool b_signed,
                                  bool remainder = false) {
  const int w = static_cast<int>(a.size());
  if (w == 0) {
    return {};
  }
  const auto select = [&](Bit sel, Bit yes, Bit no) { return ops.or_(ops.and_(sel, yes), ops.and_(ops.inv(sel), no)); };
  const auto conditional_negate = [&](const std::vector<Bit>& value, Bit negative) {
    std::vector<Bit> toggled;
    toggled.reserve(value.size());
    for (auto bit : value) {
      toggled.push_back(ops.xor_(bit, negative));
    }
    return build_add(kind, block_size, ops, toggled, std::vector<Bit>(value.size(), ops.zero()), negative).sum;
  };
  const Bit aneg = a_signed ? a.back() : ops.zero();
  const Bit bneg = b_signed ? b.back() : ops.zero();
  const auto dividend = conditional_negate(a, aneg);
  auto divisor = conditional_negate(b, bneg);
  divisor.push_back(ops.zero());
  const auto inverse = bv_invert(ops, divisor);
  std::vector<Bit> rem(w + 1, ops.zero());
  std::vector<Bit> quotient(w, ops.zero());
  for (int i = w; i-- > 0;) {
    for (int j = w; j > 0; --j) {
      rem[j] = rem[j - 1];
    }
    rem[0] = dividend[i];
    auto diff = build_add(kind, block_size, ops, rem, inverse, ops.one());
    quotient[i] = diff.carry_out;
    for (int j = 0; j <= w; ++j) {
      rem[j] = select(diff.carry_out, diff.sum[j], rem[j]);
    }
  }
  if (remainder) {
    rem.resize(w);
    // Truncated remainder follows the dividend's sign, independent of the
    // divisor's sign. A zero divisor retains the dividend (SMT bv{s,u}rem).
    return conditional_negate(rem, aneg);
  }
  // Division by zero yields all ones in the unsigned machine, and +/-1
  // after restoring the dividend sign, as in SMT bit-vector division.
  return conditional_negate(quotient, ops.xor_(aneg, bneg));
}

template <class Bit, class Ops>
inline std::vector<Bit> build_rem(Adder_kind kind, int block_size, Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, bool a_signed,
                                  bool b_signed) {
  return build_div(kind, block_size, ops, a, b, a_signed, b_signed, true);
}

// a < b: the carry out of the difference of a and b. For prefix a balanced tree finds that one carry and no other. Signed
// callers may repeat the sign in a guard bit, and an unsigned operand among signed ones has a zero there.
template <class Bit, class Ops>
inline Bit build_lt(Adder_kind kind, int block_size, Ops& ops, std::vector<Bit> a, std::vector<Bit> b, bool is_unsigned, bool standalone = false) {
  if (a.empty()) {
    return ops.zero();
  }
  const bool b_leads = second_leads(ops, a, b);
  if (!is_unsigned) {
    // Signed numbers have the order of unsigned ones with the sign bits inverted, so only the top bit has other signals.
    if constexpr (requires { a[0] == b[0]; }) {
      while (a.size() > 1 && a.back() == a[a.size() - 2] && b.back() == b[b.size() - 2]) {
        a.pop_back();
        b.pop_back();
      }
    }
    a.back() = ops.inv(a.back());
    b.back() = ops.inv(b.back());
  }
  const auto& lead = b_leads ? b : a;
  const auto other = bv_invert(ops, b_leads ? a : b);
  // A comparison can reuse the XOR propagates of a nearby subtraction or equality.
  // On its own the Brent-Kung tree needs just the up-sweep. An inclusive
  // propagate (OR) is sufficient since both inputs high already generate.
  const bool carry_only = standalone && kind == Adder_kind::brent;
  if (kind != Adder_kind::prefix && !carry_only) {
    const auto carry = build_add(kind, block_size, ops, lead, other, b_leads ? ops.zero() : ops.one()).carry_out;
    return b_leads ? carry : ops.inv(carry);
  }
  struct Group {
    Bit generate, propagate;
  };
  std::vector<Group> level;
  level.reserve(lead.size());
  for (size_t i = 0; i < lead.size(); ++i) {
    if (carry_only && i == 0) {
      // Fold the incoming carry (one for a - b, zero for b + ~a).
      level.push_back({b_leads ? ops.and_(lead[i], other[i]) : ops.or_(lead[i], other[i]), ops.zero()});
    } else {
      level.push_back({ops.and_(lead[i], other[i]), carry_only ? ops.or_(lead[i], other[i]) : ops.xor_(lead[i], other[i])});
    }
  }
  while (level.size() > 1) {
    std::vector<Group> next;
    next.reserve((level.size() + 1) / 2);
    for (size_t i = 0; i < level.size(); i += 2) {
      if (i + 1 == level.size()) {
        next.push_back(level[i]);
      } else {
        const auto lo = level[i], hi = level[i + 1];
        next.push_back({ops.or_(hi.generate, ops.and_(hi.propagate, lo.generate)), ops.and_(hi.propagate, lo.propagate)});
      }
    }
    level = std::move(next);
  }
  return b_leads ? level.front().generate : ops.inv(ops.or_(level.front().generate, level.front().propagate));
}

// Logical left shift `a << amount`, result truncated to `out_w` bits (out_w is
// the bitwidth-resolved result width, already grown to hold the shift — the
// cvc5 LEC encodes SHL the same way: fit `a` to W, BITVECTOR_SHL at W). `a` is
// LSB-first; `amount` is the LSB-first shift-count bit vector, read UNSIGNED (a
// shift count is a bit position; the negative-shift diagnostic lives in
// upass.bitwidth, so any amount reaching here is non-negative). Built as a
// barrel / log-shifter: one 2:1-mux level per amount bit k conditionally shifts
// the running data by 2^k. A shift of 2^k >= out_w pushes the value entirely
// out of the truncated result (=> 0), so high amount bits correctly force a 0
// result. Needs only zero/inv/and_/or_ from Ops (mux built inline). A constant
// amount works too (the muxes fold), but abc_map wires constants directly.
template <class Bit, class Ops>
inline std::vector<Bit> build_shl(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& amount, int out_w, bool reverse = false) {
  std::vector<Bit> data(out_w);
  int aw = static_cast<int>(a.size());
  for (int i = 0; i < out_w; ++i) {
    data[i] = i < aw ? a[i] : ops.zero();  // a, zero-extended to the result width
  }
  int nb = static_cast<int>(amount.size());
  for (int stage = 0; stage < nb; ++stage) {
    const int k = reverse ? nb - 1 - stage : stage;
    // sh = 2^k, capped to out_w (any shift >= out_w shifts everything out). The
    // k >= 31 guard keeps 1<<k from overflowing int before the >= out_w compare.
    int sh = (k >= 31 || (int64_t{1} << k) >= out_w) ? out_w : static_cast<int>(int64_t{1} << k);
    Bit sel = amount[k];
    Bit nsel = ops.inv(sel);
    std::vector<Bit> next(out_w);
    for (int i = 0; i < out_w; ++i) {
      Bit shifted = (i - sh) >= 0 ? data[i - sh] : ops.zero();             // i-sh < out_w always (sh >= 1)
      next[i] = ops.or_(ops.and_(sel, shifted), ops.and_(nsel, data[i]));  // sel ? shifted : data
    }
    data = std::move(next);
  }
  return data;
}

// Right shift `a >> amount`, operating at the full width W == a.size(), with
// `fill` shifted in from the top of every bit pulled past the MSB. Logical right
// shift passes fill = zero(); arithmetic (sign-replicating) right shift passes
// fill = a[W-1] (the sign bit). `a` is LSB-first; `amount` is the LSB-first
// shift-count bit vector, read UNSIGNED (a shift count is a bit position). Built
// as a barrel / log-shifter mirroring build_shl: one 2:1-mux level per amount bit
// k conditionally shifts the running data DOWN by 2^k. A shift of 2^k >= W pulls
// every bit past the MSB (=> all fill), so high amount bits correctly force an
// all-fill result. Data and count vectors may have different widths: the caller
// retains every count bit and requests only the observed output prefix. Needs only
// zero/inv/and_/or_ from Ops (mux built inline).
template <class Bit, class Ops>
inline std::vector<Bit> build_shr_prefix(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& amount, Bit fill, int out_w, bool reverse = false) {
  const int w = static_cast<int>(a.size());
  const int nb = static_cast<int>(amount.size());
  out_w = std::clamp(out_w, 0, w);

  // Work backwards from the demanded low prefix. At stage k, producing N bits
  // after a possible shift by 2^k needs only N+2^k bits from the preceding
  // stage (clamped to W). For a narrow slice of a very wide shifted bus this
  // avoids constructing every unused high output while preserving the exact
  // full-width barrel-shifter semantics.
  std::vector<int> need(static_cast<size_t>(nb) + 1);
  need[static_cast<size_t>(nb)] = out_w;
  for (int stage = nb - 1; stage >= 0; --stage) {
    const int k = reverse ? nb - 1 - stage : stage;
    const int sh = (k >= 31 || (int64_t{1} << k) >= w) ? w : static_cast<int>(int64_t{1} << k);
    need[static_cast<size_t>(stage)] = sh >= w ? need[static_cast<size_t>(stage + 1)] : std::min(w, need[static_cast<size_t>(stage + 1)] + sh);
  }

  std::vector<Bit> data(a.begin(), a.begin() + need[0]);
  for (int stage = 0; stage < nb; ++stage) {
    const int k = reverse ? nb - 1 - stage : stage;
    // sh = 2^k, capped to w (any shift >= w pulls everything past the MSB). The
    // k >= 31 guard keeps 1<<k from overflowing int before the >= w compare.
    int sh = (k >= 31 || (int64_t{1} << k) >= w) ? w : static_cast<int>(int64_t{1} << k);
    Bit sel = amount[k];
    Bit nsel = ops.inv(sel);
    std::vector<Bit> next(need[static_cast<size_t>(stage + 1)]);
    for (int i = 0; i < static_cast<int>(next.size()); ++i) {
      Bit shifted = (i + sh) < w ? data[i + sh] : fill;                    // bit i takes bit i+sh, or fill past the top
      next[i] = ops.or_(ops.and_(sel, shifted), ops.and_(nsel, data[i]));  // sel ? shifted : data
    }
    data = std::move(next);
  }
  return data;
}

template <class Bit, class Ops>
inline std::vector<Bit> build_shr(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& amount, Bit fill) {
  return build_shr_prefix(ops, a, amount, fill, static_cast<int>(a.size()));
}

// Low `out_w` bits of a >> (index*scale + bias). This is the packed-array
// select form produced by front ends for a dynamic word extraction. Selecting
// directly among the possible source words costs roughly out_w*2^index_width
// muxes instead of width*amount_width for a full generic barrel shifter.
// Callers bound index_width before using this builder.
//
// build_table_shr_prefix is the same selection with the amount of each index
// value given explicitly (`amounts[v]`, one per index value), so an amount
// chain that wraps (a truncated `index*scale + bias`) selects exactly what the
// barrel over the truncated amount net would.
template <class Bit, class Ops>
inline std::vector<Bit> build_table_shr_prefix(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& index, Bit fill,
                                               const std::vector<uint64_t>& amounts, int out_w) {
  const int w = static_cast<int>(a.size());
  out_w = std::clamp(out_w, 0, w);
  const size_t choices = size_t{1} << index.size();
  std::vector<Bit> result(static_cast<size_t>(out_w));
  for (int bit = 0; bit < out_w; ++bit) {
    std::vector<Bit> level(choices);
    for (size_t v = 0; v < choices; ++v) {
      const uint64_t amt = v < amounts.size() ? amounts[v] : static_cast<uint64_t>(w);
      level[v] = amt < static_cast<uint64_t>(w - bit) ? a[static_cast<size_t>(bit) + amt] : fill;
    }
    for (size_t k = 0; k < index.size(); ++k) {
      const Bit sel = index[k];
      const Bit nsel = ops.inv(sel);
      std::vector<Bit> next(level.size() / 2);
      for (size_t j = 0; j < next.size(); ++j) {
        next[j] = ops.or_(ops.and_(sel, level[2 * j + 1]), ops.and_(nsel, level[2 * j]));
      }
      level = std::move(next);
    }
    result[static_cast<size_t>(bit)] = level[0];
  }
  return result;
}

template <class Bit, class Ops>
inline std::vector<Bit> build_affine_shr_prefix(Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& index, Bit fill, int64_t scale, int64_t bias,
                                                int out_w) {
  std::vector<uint64_t> amounts(size_t{1} << index.size());
  for (size_t v = 0; v < amounts.size(); ++v) {
    const int64_t amt = bias + scale * static_cast<int64_t>(v);
    amounts[v] = amt < 0 ? static_cast<uint64_t>(a.size()) : static_cast<uint64_t>(amt);
  }
  return build_table_shr_prefix(ops, a, index, fill, amounts, out_w);
}

// SN-style multiplication: Baugh-Wooley signed partial products, a column
// compressor selecting the three shallowest signals, then one selected adder.
// The construction follows ABC's SN default (snBlast.h / Wlc_BlastReduceMatrix),
// including its seven-AND full adder and sum/carry scheduling levels. Inputs
// retain their native widths; signed extension happens only after multiplication.
// Mixed signedness is handled by adding a zero sign bit to the unsigned input.
// The two rows add up to the product modulo 2^out_w. Without `out_w` they have the width of the exact product.
template <class Bit, class Ops>
inline std::array<std::vector<Bit>, 2> matrix_rows(Mult_kind kind, Ops& ops, std::vector<Bit> a, std::vector<Bit> b, bool a_signed, bool b_signed, bool squared,
                                                   size_t out_w = 0) {
  const bool signed_matrix = a_signed || b_signed;
  if (signed_matrix && !a_signed) {
    a.push_back(ops.zero());
  }
  if (signed_matrix && !b_signed) {
    b.push_back(ops.zero());
  }
  const size_t aw = a.size(), bw = b.size(), exact = aw + bw, width = out_w ? out_w : exact;
  std::vector<Term_column<Bit>> columns(width + 1);
  // `squared`: a and b are the same value, so pp(i,j) == pp(j,i). The pair is
  // 2*pp(i,j) = pp(i,j) one column higher: place each off-diagonal term once.
  // Baugh-Wooley inverts both copies identically, so the matrix constants below
  // are unchanged and the matrix shrinks from aw*aw to aw*(aw+1)/2 terms.
  for (size_t i = 0; i < aw; ++i) {
    for (size_t j = squared ? i : 0; j < bw; ++j) {
      const auto column = squared && j > i ? i + j + 1 : i + j;
      if (column >= width) {
        break;
      }
      auto pp = ops.and_(a[i], b[j]);
      if (signed_matrix && ((i + 1 == aw) != (j + 1 == bw))) {
        pp = ops.inv(pp);
      }
      push_term(columns[column], pp, 0);
    }
  }
  if (signed_matrix) {
    // The inverted terms are off by 2^(aw-1) + 2^(bw-1) - 2^(exact-1): the last one is a run of ones up to the top.
    for (const auto column : {aw - 1, bw - 1}) {
      if (column < width) {
        push_term(columns[column], ops.one(), 0);
      }
    }
    for (size_t column = exact - 1; column < width; ++column) {
      push_term(columns[column], ops.one(), 0);
    }
  }
  if (kind == Mult_kind::dadda) {
    reduce_in_stages(ops, columns, width);
  }
  using Term = Column_term<Bit>;
  return reduce_to_rows(ops, columns, width, [&](const Term& x, const Term& y, const Term& z) {
    const auto level = std::max({x.level, y.level, z.level});
    const auto ab = ops.and_(x.bit, y.bit);
    const auto nab = ops.and_(ops.inv(x.bit), ops.inv(y.bit));
    const auto parity = ops.and_(ops.inv(ab), ops.inv(nab));
    const auto pc = ops.and_(parity, z.bit);
    const auto npc = ops.and_(ops.inv(parity), ops.inv(z.bit));
    const auto sum = ops.and_(ops.inv(pc), ops.inv(npc));
    return std::pair<Term, Term>{{sum, level + 2}, {ops.or_(ab, pc), level + 1}};
  });
}

// For an unsigned product tested against 2^cut, any partial product in
// column cut or above suffices. Below cut, keep the carries that leave the
// matrix and the final carry out. No high sum bits need to be synthesized.
template <class Bit, class Ops>
inline Bit product_overflow(Adder_kind adder, int block_size, Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, size_t cut) {
  if (cut >= a.size() + b.size() || a.empty() || b.empty()) {
    return ops.zero();
  }
  std::vector<std::vector<Bit>> columns(cut + 1);
  auto& high = columns.back();
  // Each row's high partial products need just one AND with a shared suffix OR.
  auto suffix = ops.zero();
  size_t start = b.size();
  for (size_t i = 0; i < a.size(); ++i) {
    while (start && i + start > cut) {
      suffix = ops.or_(suffix, b[--start]);
    }
    if (start < b.size()) {
      high.push_back(ops.and_(a[i], suffix));
    }
    for (size_t j = 0; j < start; ++j) {
      columns[i + j].push_back(ops.and_(a[i], b[j]));
    }
  }
  std::vector<Bit> x(cut, ops.zero()), y(cut, ops.zero());
  for (size_t i = 0; i < cut; ++i) {
    auto& col = columns[i];
    // Consume oldest terms first so independent triples compress in parallel.
    size_t head = 0;
    while (col.size() - head >= 3) {
      Bit sum, carry;
      full_adder(ops, col[head], col[head + 1], col[head + 2], sum, carry);
      head += 3;
      col.push_back(sum);
      columns[i + 1].push_back(carry);
    }
    if (head < col.size()) {
      x[i] = col[head++];
    }
    if (head < col.size()) {
      y[i] = col[head];
    }
  }
  if (cut) {
    high.push_back(build_add(adder, block_size, ops, x, y, ops.zero()).carry_out);
  }
  for (size_t i = 0; i + 1 < high.size(); i += 2) {
    high.push_back(ops.or_(high[i], high[i + 1]));
  }
  return high.back();
}

// Unsigned array multiplier `a * b`, result truncated to out_w bits: the sum of
// shifted partial products pp_k = (b_k ? a : 0) << k, accumulated with the chosen
// adder architecture (one add per b bit). Both operands are pre-extended to out_w
// by the caller (sign-extended for a signed operand, zero-extended otherwise), so
// the product is computed mod 2^out_w and its low out_w bits are correct for
// signed and unsigned operands alike — exactly what the cvc5 LEC encodes
// (fit each operand to W, then BITVECTOR_MULT, which is mod 2^W). The `kind`
// selects serial or balanced partial-product summation; `adder`/`block_size`
// pick the architecture of the internal partial-product additions.
template <class Bit, class Ops>
inline std::vector<Bit> build_mul(Mult_kind kind, Adder_kind adder, int block_size, Ops& ops, const std::vector<Bit>& a, const std::vector<Bit>& b, int out_w,
                                  bool a_signed = false, bool b_signed = false, bool squared = false) {
  if (kind == Mult_kind::tdm || kind == Mult_kind::dadda) {
    if (out_w <= 0) {
      return {};
    }
    if (a.empty() || b.empty()) {
      return std::vector<Bit>(out_w, ops.zero());
    }
    // Mixed signs: the matrix gives the unsigned factor a sign bit.
    const auto exact = a.size() + b.size() + (a_signed != b_signed);
    auto rows = matrix_rows(kind, ops, a, b, a_signed, b_signed, squared && a.size() == b.size() && a_signed == b_signed, std::min<size_t>(out_w, exact));
    auto result = build_add(adder, block_size, ops, rows[0], rows[1], ops.zero()).sum;
    const auto fill = (a_signed || b_signed) ? result.back() : ops.zero();
    result.resize(out_w, fill);
    return result;
  }
  std::vector<std::vector<Bit>> rows;
  int aw = static_cast<int>(a.size());
  int bw = static_cast<int>(b.size());
  std::vector<Bit> acc(out_w, ops.zero());
  for (int k = 0; k < bw && k < out_w; ++k) {
    // partial product k = (b[k] ? a : 0) shifted up by k, within out_w bits
    std::vector<Bit> pp(out_w);
    for (int i = 0; i < out_w; ++i) {
      int j = i - k;
      pp[i] = (j >= 0 && j < aw) ? ops.and_(b[k], a[j]) : ops.zero();
    }
    if (kind != Mult_kind::array) {
      rows.push_back(std::move(pp));
    } else {
      acc = build_add(adder, block_size, ops, acc, pp, ops.zero()).sum;
    }
  }
  if (kind == Mult_kind::csa) {
    std::vector<Sum_operand<Bit>> operands;
    operands.reserve(rows.size());
    for (auto& row : rows) {
      operands.push_back({std::move(row), false, false});
    }
    return build_sum(adder, block_size, ops, operands, out_w);
  }
  while (rows.size() > 1) {
    std::vector<std::vector<Bit>> next;
    for (size_t i = 0; i < rows.size(); i += 2) {
      next.push_back(i + 1 == rows.size() ? std::move(rows[i]) : build_add(adder, block_size, ops, rows[i], rows[i + 1], ops.zero()).sum);
    }
    rows = std::move(next);
  }
  return rows.empty() ? acc : rows.front();
}

// Fold a nonempty vector in place. Each level exposes groups of adjacent
// inputs for the mapper to cover with wider gates.
template <class Bit, class Combine>
inline Bit balanced_reduce(std::vector<Bit>& level, Combine combine) {
  for (size_t n = level.size(); n > 1; n = (n + 1) / 2) {
    for (size_t i = 0; i < n; i += 2) {
      level[i / 2] = i + 1 == n ? level[i] : combine(level[i], level[i + 1]);
    }
  }
  return level.front();
}

// Whether any of `bits` is one, and whether more than one is. That is what a power-of-two test asks, and it needs no carry.
// Lay the bits out as a grid: two of them differ in their row or in their column, so more than one is set exactly when more
// than one row or more than one column holds a one. Four lines or fewer are compared directly.
template <class Bit>
struct Any_many {
  Bit any, many;
};
template <class Bit, class Ops>
inline Any_many<Bit> build_any_many(Ops& ops, const std::vector<Bit>& bits) {
  if (bits.size() <= 4) {
    Any_many<Bit> all{ops.zero(), ops.zero()};
    for (size_t i = 0; i < bits.size(); i += 2) {
      const bool pair = i + 1 < bits.size();
      const auto any = pair ? ops.or_(bits[i], bits[i + 1]) : bits[i];
      const auto many = ops.or_(all.many, ops.and_(all.any, any));
      all = {ops.or_(all.any, any), pair ? ops.or_(many, ops.and_(bits[i], bits[i + 1])) : many};
    }
    return all;
  }
  size_t columns = 1;
  while (columns * columns < bits.size()) {
    columns *= 2;
  }
  std::vector<std::vector<Bit>> row((bits.size() + columns - 1) / columns), column(columns);
  for (size_t i = 0; i < bits.size(); ++i) {
    row[i / columns].push_back(bits[i]);
    column[i % columns].push_back(bits[i]);
  }
  const auto lines = [&](std::vector<std::vector<Bit>>& groups) {
    std::vector<Bit> ored;
    for (auto& group : groups) {
      ored.push_back(balanced_reduce(group, [&](Bit x, Bit y) { return ops.or_(x, y); }));
    }
    return build_any_many(ops, ored);
  };
  const auto rows = lines(row), cols = lines(column);
  return {rows.any, ops.or_(rows.many, cols.many)};
}

// All operands equal the first, bitwise (n-ary ==). Operands equal length.
template <class Bit, class Ops>
inline Bit build_eq(Ops& ops, const std::vector<std::vector<Bit>>& operands) {
  if (operands.size() <= 1 || operands[0].empty()) {
    return ops.one();
  }
  std::vector<Bit> equal;
  equal.reserve(operands[0].size() * (operands.size() - 1));
  for (size_t k = 1; k < operands.size(); ++k) {
    for (size_t b = 0; b < operands[0].size(); ++b) {
      equal.push_back(ops.inv(ops.xor_(operands[k][b], operands[0][b])));
    }
  }
  return balanced_reduce(equal, [&](Bit x, Bit y) { return ops.and_(x, y); });
}

}  // namespace livehd::synth::arith
