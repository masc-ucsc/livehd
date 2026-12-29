// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// Hand-written rules: bit counts and the questions asked of them.
//
//   if (s1) n = n + x1; if (s2) n = n + x2; ..   one Sum of gated terms       (guarded_sum)
//   v[0] + v[1] + ..                             Popcount(v)                  (popcount_sum)
//   the shift-and-mask count of a word           Popcount(v)                  (popcount_fields)
//   (v & (v - 1)) == 0                           Popcount(v) < 2              (popcount_below_two)
//   (v ^ (v - 1)) > (v - 1), v != 0 && ..        Popcount(v) == 1             (popcount_is_one, popcount_one_of)
//   if (v[9]) n = 9; if (v[8]) n = 8; ..         the lowest set bit, encoded   (first_one_index)
//
// Popcount is the one spelling of all of them. Synthesis adds a count in pairs, and a comparison with 0, 1 or 2 needs no
// count at all (pass/synth/blast.hpp); the simulator has an instruction for it.

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/inlined_vector.h"
#include "runtime/analyses.hpp"
#include "runtime/match.hpp"

using namespace livehd::aegraph;
using namespace livehd::aegraph::rt;

AEG_RULE_GROUP(count);

namespace {

// A shorter sum has nothing to gain from being a count, and a wider word than this is no register or bus.
constexpr size_t kMinCountedBits = 8;
constexpr size_t kMaxCountedBits = 1024;
constexpr size_t kMinIndexBits = 16;
constexpr int64_t kMaxWordBits = 4096;
// A register that adds under fewer conditions than this keeps its hold mux.
constexpr size_t kMinStateLinks = 4;

struct Window {
  Class_id source = kNoClass;
  int64_t lo = 0;
  int64_t hi = 0;
};
[[nodiscard]] std::optional<Window> window_of(Ctx& ctx, std::span<const Operand> ops) {
  if (ops.size() != 3 || ops[0].bank != 0 || ops[1].bank != 2 || ops[2].bank != 3) {
    return {};
  }
  const auto lo = ctx.small_int(ops[1].cls), hi = ctx.small_int(ops[2].cls);
  if (!lo || !hi || *lo < 0 || *hi <= *lo || *hi > kMaxLaneBit) {
    return {};
  }
  return Window{ops[0].cls, *lo, *hi};
}

// The first member of the class that is an e-node of `op`.
[[nodiscard]] const Enode* member_of(Ctx& ctx, Class_id cls, Ntype_op op) {
  const Enode* found = nullptr;
  ctx.each_member(cls, [&](Class_id member) {
    const auto* n = ctx.node_of(member);
    found = n != nullptr && n->op == op ? n : nullptr;
    return found != nullptr;
  });
  return found;
}
[[nodiscard]] std::optional<Window> slice_of(Ctx& ctx, Class_id cls) {
  const auto* n = member_of(ctx, cls, Ntype_op::Get_mask);
  return n != nullptr ? window_of(ctx, ctx.operands_of(*n)) : std::nullopt;
}

Class_id make_window(Ctx& ctx, Class_id x, int64_t lo, int64_t hi) {
  return ctx.make(Ntype_op::Get_mask, {
                                          Operand{0,             x},
                                          Operand{2, ctx.konst(lo)},
                                          Operand{3, ctx.konst(hi)}
  });
}
Class_id make_test(Ctx& ctx, Ntype_op op, Class_id x, int64_t k) {
  return ctx.make(op, {
                          Operand{                           0,            x},
                          Operand{op == Ntype_op::EQ ? 0U : 1U, ctx.konst(k)}
  });
}
Class_id make_popcount(Ctx& ctx, Class_id word, int64_t bits) {
  return ctx.make(Ntype_op::Popcount, {
                                          Operand{0,            word},
                                          Operand{1, ctx.konst(bits)}
  });
}

// Bit `at` of `word`, or zero unless `gate` (a 0/1 value) is one.
struct Counted_bit {
  Class_id gate = kNoClass;
  Class_id word = kNoClass;
  int64_t at = 0;
  auto operator<=>(const Counted_bit&) const = default;
};
[[nodiscard]] Counted_bit counted_bit(Ctx& ctx, Class_id cls) {
  const auto one_bit = [&](Class_id c) -> std::optional<Counted_bit> {
    const auto slice = slice_of(ctx, c);
    return slice && slice->hi == slice->lo + 1 ? std::optional(Counted_bit{kNoClass, slice->source, slice->lo}) : std::nullopt;
  };
  if (const auto bit = one_bit(cls)) {
    return *bit;
  }
  if (const auto* n = member_of(ctx, cls, Ntype_op::And); n != nullptr && n->n_operands == 2) {
    const auto ops = ctx.operands_of(*n);
    const Class_id a = ops[0].cls, b = ops[1].cls;
    const auto x = one_bit(a), y = one_bit(b);
    if (x && !y && ctx.bool01(b)) {
      return {b, x->word, x->at};
    }
    if (y && !x && ctx.bool01(a)) {
      return {a, y->word, y->at};
    }
  }
  return {kNoClass, cls, 0};
}

// The bits [0, width) of a counted word, lane by lane when it is the Concat that make_count builds.
void count_lanes(Ctx& ctx, Class_id word, int64_t width, std::vector<Counted_bit>& bits) {
  const auto add = [&](Class_id source, Class_id gate, int64_t lo, int64_t n) {
    for (int64_t i = 0; i < n; ++i) {
      bits.push_back({gate, source, lo + i});
    }
  };
  const auto slice_or_word = [&](Class_id cls, Class_id gate, int64_t n) {
    const auto slice = slice_of(ctx, cls);
    slice ? add(slice->source, gate, slice->lo, std::min(n, slice->hi - slice->lo)) : add(cls, gate, 0, n);
  };
  const auto lane = [&](Class_id cls, int64_t n) {
    if (n == 1 && ctx.bool01(cls)) {
      bits.push_back(counted_bit(ctx, cls));
      return;
    }
    // The gate of a lane is one bit, stretched.
    if (const auto* gated = member_of(ctx, cls, Ntype_op::And); gated != nullptr && gated->n_operands == 2) {
      const Class_id a = ctx.operands_of(*gated)[0].cls, b = ctx.operands_of(*gated)[1].cls;
      for (const auto& [mask, value] : {
               std::pair{a, b},
               std::pair{b, a}
      }) {
        const auto* sext = member_of(ctx, mask, Ntype_op::Sext);
        if (sext != nullptr && ctx.is_int(ctx.operands_of(*sext)[1].cls, 1) && ctx.bool01(ctx.operands_of(*sext)[0].cls)) {
          slice_or_word(value, ctx.operands_of(*sext)[0].cls, n);
          return;
        }
      }
    }
    slice_or_word(cls, kNoClass, n);
  };
  const auto* concat = member_of(ctx, word, Ntype_op::Concat);
  if (concat == nullptr) {
    lane(word, width);
    return;
  }
  const auto ops = ctx.operands_of(*concat);
  const std::vector<Operand> lanes(ops.begin(), ops.end());
  const auto before = bits.size();
  ctx.grant_fuel(lanes.size() * 8);
  int64_t sum = 0;
  for (size_t i = 0; i + 1 < lanes.size(); i += 2) {
    const auto n = ctx.small_int(lanes[i + 1].cls);
    if (!n || *n <= 0) {
      sum = -1;
      break;
    }
    lane(lanes[i].cls, *n);
    sum += *n;
  }
  if (sum != width) {
    bits.resize(before);
    add(word, kNoClass, 0, width);
  }
}

// Popcount over the bits. Neighbouring bits of a word stay one slice of it.
Class_id make_count(Ctx& ctx, std::vector<Counted_bit> bits) {
  std::ranges::sort(bits);
  struct Lane {
    Class_id value;
    int64_t width;
  };
  std::vector<Lane> lanes;  // from the least significant one
  for (size_t i = 0; i < bits.size();) {
    size_t j = i + 1;
    while (j < bits.size() && bits[j].gate == bits[i].gate && bits[j].word == bits[i].word && bits[j].at == bits[j - 1].at + 1) {
      ++j;
    }
    auto value = make_window(ctx, bits[i].word, bits[i].at, bits[j - 1].at + 1);
    if (bits[i].gate != kNoClass) {
      const auto gate = j == i + 1 ? bits[i].gate
                                   : ctx.make(Ntype_op::Sext, {
                                                                  Operand{0, bits[i].gate},
                                                                  Operand{1, ctx.konst(1)}
      });
      value = ctx.make(Ntype_op::And, {
                                          Operand{0,  gate},
                                          Operand{0, value}
      });
    }
    lanes.push_back({value, static_cast<int64_t>(j - i)});
    i = j;
  }
  if (lanes.size() == 1) {
    return make_popcount(ctx, lanes[0].value, lanes[0].width);
  }
  std::vector<Operand> ops;
  for (auto lane = lanes.rbegin(); lane != lanes.rend(); ++lane) {
    ops.push_back({static_cast<uint32_t>(ops.size()), lane->value});
    ops.push_back({static_cast<uint32_t>(ops.size()), ctx.konst(lane->width)});
  }
  return make_popcount(ctx, ctx.make(Ntype_op::Concat, ops), static_cast<int64_t>(bits.size()));
}

// ---- guarded sums ----

// Mux(select, hold, hold + added..) or the arms swapped. With a window the sum is cut to its low bits first.
struct Guarded_add {
  Class_id select = kNoClass;
  bool when = true;  // the value of `select` that adds
  Class_id hold = kNoClass;
  int64_t window = 0;  // 0: the exact sum
  absl::InlinedVector<Operand, 2> added;
};
[[nodiscard]] std::optional<Guarded_add> guarded_add(Ctx& ctx, std::span<const Operand> ops) {
  if (ops.size() != 3 || ops[0].bank != 0 || ops[1].bank != 1 || ops[2].bank != 2 || ctx.known(ops[0].cls) != nullptr) {
    return {};
  }
  for (const bool when : {true, false}) {
    Guarded_add link{ops[0].cls, when, ops[when ? 1 : 2].cls, 0, {}};
    auto sum = ops[when ? 2 : 1].cls;
    if (sum == link.hold || ctx.known(link.hold) != nullptr) {
      continue;
    }
    if (const auto slice = slice_of(ctx, sum); slice && slice->lo == 0) {
      const auto bits = unsigned_bits(ctx.eg(), link.hold);
      if (bits < 0 || bits > slice->hi) {
        continue;
      }
      link.window = slice->hi;
      sum = slice->source;
    }
    const auto* n = member_of(ctx, sum, Ntype_op::Sum);
    if (n == nullptr || ctx.eg().attrs_of(*n).has_color) {
      continue;
    }
    const auto summed = ctx.operands_of(*n);
    link.added.assign(summed.begin(), summed.end());
    const auto take = [&](const Operand& o) {
      const auto it = std::ranges::find(link.added, o);
      if (it == link.added.end()) {
        return false;
      }
      link.added.erase(it);
      return true;
    };
    bool held = take({0, link.hold});
    if (!held) {
      // The sum may have taken in the terms of the one it adds to.
      auto inner = link.hold;
      if (const auto slice = slice_of(ctx, inner); slice && slice->lo == 0 && link.window != 0 && slice->hi >= link.window) {
        inner = slice->source;
      }
      const auto* terms = member_of(ctx, inner, Ntype_op::Sum);
      held = terms != nullptr && std::ranges::all_of(ctx.operands_of(*terms), take);
    }
    if (held && !link.added.empty()) {
      return link;
    }
  }
  return {};
}

Class_id make_gated(Ctx& ctx, Class_id select, bool when, Class_id x) {
  if (ctx.bool01(select) && ctx.bool01(x)) {
    const auto gate = when ? select : make_test(ctx, Ntype_op::EQ, select, 0);
    return ctx.is_int(x, 1) ? gate
                            : ctx.make(Ntype_op::And, {
                                                          Operand{0, gate},
                                                          Operand{0,    x}
    });
  }
  const auto zero = ctx.konst(0);
  return ctx.make(Ntype_op::Mux, {
                                     Operand{0,          select},
                                     Operand{1, when ? zero : x},
                                     Operand{2, when ? x : zero}
  });
}

}  // namespace

namespace {

// True when every link adds a constant power of two and no more than two add the same one: the bits of a number, put
// together. There is next to no carry to save, and as a chain the constants fold bit by bit.
[[nodiscard]] bool adds_digits(Ctx& ctx, std::span<const Guarded_add> links) {
  std::array<uint8_t, 64> height{};
  for (const auto& link : links) {
    const auto step = link.added.size() == 1 ? ctx.small_int(link.added.front().cls) : std::nullopt;
    const auto size = step ? (*step < 0 ? uint64_t{0} - static_cast<uint64_t>(*step) : static_cast<uint64_t>(*step)) : 0;
    if (!std::has_single_bit(size) || ++height[std::countr_zero(size)] > 2) {
      return false;
    }
  }
  return true;
}

}  // namespace

// `if (s) n = n + x` run after run: Mux(s2, h, h + x2) over h = Mux(s1, n, n + x1) is n + Mux(s1, 0, x1) + Mux(s2, 0, x2).
// The muxes hold one carry chain behind the other; the sum adds all terms at once. One conditional add stays as it is: its
// select may be late, and as a gate of the term it would have to pass the carries. A register with few such adds keeps its
// muxes too, which become its enable. The last link takes the whole run (Ctx::inner_link).
AEG_NATIVE_BIT_RULE(guarded_sum, simplify, 24, Ntype_op::Mux) {
  if (ctx.in_inner_link()) {
    // The analyses look a bounded number of muxes back. Asked about each link in turn, they know the range of the whole
    // run, and then no width of the running sum cuts anything.
    (void)facts_of(ctx.eg(), root.cls);
    (void)unsigned_bits(ctx.eg(), root.cls);
    return;
  }
  if (root.attrs.has_color || root.attrs.has_proven) {
    return;
  }
  auto link = guarded_add(ctx, root.ops);
  if (!link) {
    return;
  }
  const auto window = link->window;
  std::vector<Guarded_add> links;
  auto base = link->hold;
  links.push_back(std::move(*link));
  while (ctx.inner_link(base)) {
    ctx.grant_fuel(16);
    const auto* mux = member_of(ctx, base, Ntype_op::Mux);
    if (mux == nullptr || ctx.eg().attrs_of(*mux) != root.attrs) {
      break;
    }
    auto next = guarded_add(ctx, ctx.operands_of(*mux));
    // Below a window only the low bits count, so an inner sum may be cut at the same place or above it.
    if (!next || (next->window != 0 && (window == 0 || next->window < window))) {
      break;
    }
    base = next->hold;
    links.push_back(std::move(*next));
  }
  std::vector<Operand> terms;
  if (const auto* sum = member_of(ctx, base, Ntype_op::Sum); sum != nullptr && ctx.inner_link(base) && !ctx.eg().attrs_of(*sum).has_color) {
    const auto ops = ctx.operands_of(*sum);
    terms.assign(ops.begin(), ops.end());
  } else {
    if (links.size() < 2) {
      return;
    }
    auto held = base;
    if (const auto slice = slice_of(ctx, held)) {
      held = slice->source;
    }
    if (links.size() < kMinStateLinks && ctx.eg().is_state(held)) {
      return;
    }
    terms.push_back({0, base});
  }
  if (adds_digits(ctx, links)) {
    return;
  }
  ctx.grant_fuel(links.size() * 16);
  for (auto l = links.rbegin(); l != links.rend(); ++l) {
    for (const auto& x : l->added) {
      terms.push_back({x.bank, make_gated(ctx, l->select, l->when, x.cls)});
    }
  }
  const auto sum = ctx.make_bank(Ntype_op::Sum, std::move(terms));
  out.subsume(window != 0 ? make_window(ctx, sum, 0, window) : sum);
}

// A sum of single bits counts them. A shorter count among its terms, which a sum of fewer bits became, takes them in.
AEG_NATIVE_BIT_RULE(popcount_sum, simplify, 45, Ntype_op::Sum) {
  if (ctx.chain_inner(root.cls) || root.attrs.policy != 0) {
    return;
  }
  ctx.grant_fuel(root.ops.size() * 16);
  std::vector<Class_id> terms;
  std::vector<std::pair<Class_id, int64_t>> counts;
  std::vector<Operand> rest;
  size_t total = 0;
  for (const auto& o : root.ops) {
    if (ctx.known(o.cls) != nullptr) {
      rest.push_back(o);
      continue;
    }
    if (o.bank != 0) {
      return;
    }
    if (ctx.bool01(o.cls)) {
      terms.push_back(o.cls);
      ++total;
      continue;
    }
    const auto* n = member_of(ctx, o.cls, Ntype_op::Popcount);
    const auto bits = n != nullptr && n->n_operands == 2 && ctx.source_readers(o.cls) <= 1 ? ctx.small_int(ctx.operands_of(*n)[1].cls) : std::nullopt;
    if (!bits || *bits <= 0) {
      return;
    }
    counts.emplace_back(ctx.operands_of(*n)[0].cls, *bits);
    total += static_cast<size_t>(*bits);
  }
  if (total < kMinCountedBits || total > kMaxCountedBits || terms.size() + counts.size() < 2) {
    return;
  }
  std::vector<Counted_bit> bits;
  for (const auto cls : terms) {
    bits.push_back(counted_bit(ctx, cls));
  }
  for (const auto& [word, width] : counts) {
    count_lanes(ctx, word, width, bits);
  }
  rest.push_back({0, make_count(ctx, std::move(bits))});
  out.subsume(ctx.make_bank(Ntype_op::Sum, std::move(rest)));
}

// ---- counting by shifts and masks ----

namespace {

// A word seen as fields that do not overlap. A field is a weighted sum of input bits and fits below the next field, which
// makes the word the sum of its fields, each at its place. Shifts and masks move or drop whole fields; an addition adds the
// fields that meet. The word is not understood when an operation cuts a field, and then counts as an input of its own.
class Fields {
  using Bit = std::pair<Class_id, int64_t>;  // a word and a bit of it
  struct Field {
    int64_t lo = 0;
    std::vector<std::pair<Bit, int64_t>> terms;  // sorted by bit, weights not zero
    int64_t least = 0, most = 0;

    [[nodiscard]] int64_t end() const { return lo + std::bit_width(static_cast<uint64_t>(most)); }
  };
  using Word = std::vector<Field>;  // from the lowest field

  Ctx& ctx_;
  absl::flat_hash_map<Class_id, std::optional<Word>> known_;
  int left_ = 96;  // e-nodes to look at

  static void measure(Field& f) {
    f.least = f.most = 0;
    for (const auto& [bit, weight] : f.terms) {
      (weight < 0 ? f.least : f.most) += weight;
    }
  }

  // The word itself as the input. Nothing for a value that may be negative.
  [[nodiscard]] std::optional<Word> input(Class_id cls) const {
    const auto bits = unsigned_bits(ctx_.eg(), cls);
    if (bits < 0 || bits > kMaxWordBits) {
      return {};
    }
    Word word;
    for (int64_t i = 0; i < bits; ++i) {
      word.push_back({i, {{{cls, i}, 1}}, 0, 1});
    }
    return word;
  }

  // The fields inside [lo, hi), moved down by lo. Nothing when a field is cut.
  static std::optional<Word> cut(const Word& word, int64_t lo, int64_t hi) {
    Word kept;
    for (const auto& field : word) {
      if (field.lo >= hi || field.end() <= lo) {
        continue;
      }
      if (field.lo < lo || field.end() > hi) {
        return {};
      }
      kept.push_back(field);
      kept.back().lo -= lo;
    }
    return kept;
  }
  static std::optional<Word> masked(const Word& word, const Dlop& mask) {
    Word kept;
    for (const auto& field : word) {
      int64_t ones = 0;
      for (auto bit = field.lo; bit < field.end(); ++bit) {
        ones += mask.bit_test(static_cast<int>(bit)) ? 1 : 0;
      }
      if (ones != 0 && ones != field.end() - field.lo) {
        return {};
      }
      if (ones != 0) {
        kept.push_back(field);
      }
    }
    return kept;
  }

  // The number of ones among the low `bits` bits, for a word of single bits.
  static std::optional<Word> ones(const Word& word, int64_t bits) {
    Field count;
    for (const auto& field : word) {
      if (field.terms.size() != 1 || field.terms.front().second != 1) {
        return {};
      }
      if (field.lo < bits) {
        count.terms.push_back(field.terms.front());
      }
    }
    std::ranges::sort(count.terms);
    for (size_t i = 1; i < count.terms.size(); ++i) {
      if (count.terms[i].first == count.terms[i - 1].first) {
        return {};
      }
    }
    measure(count);
    return count.terms.empty() ? Word{} : Word{std::move(count)};
  }

  static std::optional<Word> added(const std::vector<std::pair<Word, bool>>& operands) {
    std::vector<std::pair<Field, bool>> fields;  // and whether it is subtracted
    for (const auto& [word, subtract] : operands) {
      for (const auto& field : word) {
        fields.emplace_back(field, subtract);
      }
    }
    std::ranges::stable_sort(fields, [](const auto& a, const auto& b) { return a.first.lo < b.first.lo; });
    Word sum;
    for (size_t i = 0; i < fields.size();) {
      Field merged;
      merged.lo = fields[i].first.lo;
      auto end = merged.lo;
      do {  // take what overlaps, and one more field for a carry or a borrow that leaves
        const auto& [field, subtract] = fields[i];
        const auto shift = field.lo - merged.lo;
        if (shift > 32) {
          return {};
        }
        for (const auto& [bit, weight] : field.terms) {
          merged.terms.emplace_back(bit, (subtract ? -weight : weight) * (int64_t{1} << shift));
        }
        end = std::max(end, field.end());
        std::ranges::sort(merged.terms);
        size_t kept = 0;
        for (size_t j = 0; j < merged.terms.size();) {
          auto term = merged.terms[j];
          for (++j; j < merged.terms.size() && merged.terms[j].first == term.first; ++j) {
            term.second += merged.terms[j].second;
          }
          if (term.second != 0) {
            merged.terms[kept++] = term;
          }
        }
        merged.terms.resize(kept);
        measure(merged);
        if (merged.most >= int64_t{1} << 48) {
          return {};
        }
        ++i;
      } while (i < fields.size() && (fields[i].first.lo < end || merged.least < 0 || merged.end() > fields[i].first.lo));
      if (merged.least < 0) {
        return {};
      }
      if (!merged.terms.empty()) {
        sum.push_back(std::move(merged));
      }
    }
    return sum;
  }

public:
  explicit Fields(Ctx& ctx) : ctx_(ctx) {}

  std::optional<Word> of(Class_id cls) {
    if (const auto it = known_.find(cls); it != known_.end()) {
      return it->second;
    }
    std::optional<Word> word;
    if (--left_ > 0) {
      ctx_.grant_fuel(8);
      word = look(cls);
    }
    if (!word) {
      word = input(cls);
    }
    known_.insert_or_assign(cls, word);
    return word;
  }

  std::optional<Word> look(Class_id cls) {
    // Where a field of the source would be cut, the bits of the source are the input instead.
    const auto part = [&](Class_id source, const auto& take) -> std::optional<Word> {
      if (const auto word = of(source)) {
        if (auto taken = take(*word)) {
          return taken;
        }
      }
      const auto word = input(source);
      return word ? take(*word) : std::nullopt;
    };
    if (const auto slice = slice_of(ctx_, cls)) {
      return part(slice->source, [&](const Word& w) { return cut(w, slice->lo, slice->hi); });
    }
    if (const auto* n = member_of(ctx_, cls, Ntype_op::And); n != nullptr && n->n_operands == 2) {
      const Class_id a = ctx_.operands_of(*n)[0].cls, b = ctx_.operands_of(*n)[1].cls;
      const auto* mask = ctx_.known(a) != nullptr ? ctx_.known(a) : ctx_.known(b);
      if (mask == nullptr || !mask->is_integer() || mask->is_negative()) {
        return {};
      }
      const Dlop bits = *mask;
      return part(ctx_.known(a) != nullptr ? b : a, [&](const Word& w) { return masked(w, bits); });
    }
    if (const auto* n = member_of(ctx_, cls, Ntype_op::SRA); n != nullptr && n->n_operands == 2) {
      const auto amount = ctx_.small_int(ctx_.operands_of(*n)[1].cls);
      if (!amount || *amount < 0 || *amount > kMaxWordBits) {
        return {};
      }
      return part(ctx_.operands_of(*n)[0].cls, [&](const Word& w) { return cut(w, *amount, kMaxLaneBit); });
    }
    if (const auto* n = member_of(ctx_, cls, Ntype_op::Popcount); n != nullptr && n->n_operands == 2) {
      const auto bits = ctx_.small_int(ctx_.operands_of(*n)[1].cls);
      const auto source = ctx_.operands_of(*n)[0].cls;
      return bits ? part(source, [&](const Word& w) { return ones(w, *bits); }) : std::nullopt;
    }
    if (const auto* n = member_of(ctx_, cls, Ntype_op::Sum); n != nullptr && n->n_operands <= 4) {
      const auto ops = ctx_.operands_of(*n);
      const std::vector<Operand> terms(ops.begin(), ops.end());
      std::vector<std::pair<Word, bool>> words;
      for (const auto& o : terms) {
        auto word = ctx_.known(o.cls) != nullptr ? std::nullopt : of(o.cls);
        if (!word) {
          return {};
        }
        words.emplace_back(std::move(*word), o.bank != 0);
      }
      return added(words);
    }
    return {};
  }

  // The bits the word counts, when that is all it is.
  static std::vector<Counted_bit> counted(const std::optional<Word>& word) {
    std::vector<Counted_bit> bits;
    if (word && word->size() == 1 && word->front().lo == 0) {
      for (const auto& [bit, weight] : word->front().terms) {
        if (weight != 1) {
          return {};
        }
        bits.push_back({kNoClass, bit.first, bit.second});
      }
    }
    return bits;
  }
};

// The word that `cls` takes a constant window, mask or shift of, and by how much it moves down.
[[nodiscard]] std::pair<Class_id, int64_t> moved_from(Ctx& ctx, Class_id cls) {
  int64_t shift = 0;
  for (int depth = 0; depth < 4; ++depth) {
    if (const auto slice = slice_of(ctx, cls)) {
      cls = slice->source;
      shift += slice->lo;
    } else if (const auto* n = member_of(ctx, cls, Ntype_op::And); n != nullptr && n->n_operands == 2) {
      const auto a = ctx.operands_of(*n)[0].cls, b = ctx.operands_of(*n)[1].cls;
      if ((ctx.known(a) != nullptr) == (ctx.known(b) != nullptr)) {
        break;
      }
      cls = ctx.known(a) != nullptr ? b : a;
    } else if (const auto* s = member_of(ctx, cls, Ntype_op::SRA); s != nullptr && s->n_operands == 2 && ctx.small_int(ctx.operands_of(*s)[1].cls)) {
      shift += *ctx.small_int(ctx.operands_of(*s)[1].cls);
      cls = ctx.operands_of(*s)[0].cls;
    } else {
      break;
    }
  }
  return {cls, shift};
}

}  // namespace

// The count of a word by shifts and masks, whatever its masks look like and however wide the word is:
//   v = v - ((v >> 1) & 0x55..); v = (v & 0x33..) + ((v >> 2) & 0x33..); v = (v + (v >> 4)) & 0x0f..; v += v >> 8; .. v & 0x7f
// Its last step adds two parts of one word, or counts already found in them. That is what is looked for; `Fields` then
// follows the bits.
AEG_NATIVE_BIT_RULE(popcount_fields, simplify, 46, Ntype_op::Sum, Ntype_op::And, Ntype_op::Get_mask) {
  if (root.attrs.policy != 0 || ctx.eg().is_state(root.cls)) {
    return;
  }
  auto sum = root.cls;
  if (root.op != Ntype_op::Sum) {
    if (root.op == Ntype_op::And && (root.ops.size() != 2 || (ctx.known(root.ops[0].cls) == nullptr) == (ctx.known(root.ops[1].cls) == nullptr))) {
      return;
    }
    sum = root.ops[root.op == Ntype_op::And && ctx.known(root.ops[0].cls) != nullptr ? 1 : 0].cls;
    if (const auto slice = slice_of(ctx, sum); slice && slice->lo == 0) {
      sum = slice->source;
    }
  }
  const auto* n = member_of(ctx, sum, Ntype_op::Sum);
  if (n == nullptr || n->n_operands != 2) {
    return;
  }
  const auto ops = ctx.operands_of(*n);
  if (ops[0].bank != 0 || ops[1].bank != 0) {
    return;
  }
  const Class_id a = ops[0].cls, b = ops[1].cls;
  const auto [from, down] = moved_from(ctx, a);
  const auto [other, by] = moved_from(ctx, b);
  const bool halves = from == other && down != by;
  const auto counts_alone = [&](Class_id cls) { return member_of(ctx, cls, Ntype_op::Popcount) != nullptr && ctx.source_readers(cls) <= 1; };
  const bool counts = counts_alone(a) || counts_alone(b);
  if (!halves && !counts) {
    return;
  }
  Fields fields(ctx);
  auto bits = Fields::counted(fields.of(root.cls));
  if (bits.size() >= kMinCountedBits) {
    out.subsume(make_count(ctx, std::move(bits)));
  }
}

// ---- powers of two ----

namespace {

// `t` is v - 1, exact or cut to the width of v. Returns the bits of v.
[[nodiscard]] int64_t is_one_less(Ctx& ctx, Class_id t, Class_id v) {
  const auto bits = unsigned_bits(ctx.eg(), v);
  if (bits <= 0 || bits > kMaxWordBits) {
    return 0;
  }
  int64_t width = bits;
  if (const auto slice = slice_of(ctx, t)) {
    if (slice->lo != 0 || slice->hi < bits) {
      return 0;
    }
    t = slice->source;
    width = slice->hi;
  }
  const auto* n = member_of(ctx, t, Ntype_op::Sum);
  if (n == nullptr || n->n_operands != 2) {
    return 0;
  }
  const auto ops = ctx.operands_of(*n);
  return ops[0].bank == 0 && ops[0].cls == v && ops[1].bank == 1 && ctx.is_int(ops[1].cls, 1) ? width : 0;
}

// The word behind `Popcount(v, n) < 2`, for a word that is not zero: {v, n}.
[[nodiscard]] std::optional<std::pair<Class_id, int64_t>> below_two(Ctx& ctx, Class_id cls) {
  const auto* n = member_of(ctx, cls, Ntype_op::LT);
  if (n == nullptr || n->n_operands != 2) {
    return {};
  }
  const Class_id count = ctx.operands_of(*n)[0].cls, bound = ctx.operands_of(*n)[1].cls;
  if (!ctx.is_int(bound, 2)) {
    return {};
  }
  const auto* ones = member_of(ctx, count, Ntype_op::Popcount);
  if (ones == nullptr || ones->n_operands != 2) {
    return {};
  }
  const Class_id word = ctx.operands_of(*ones)[0].cls;
  const auto bits = ctx.small_int(ctx.operands_of(*ones)[1].cls);
  return bits ? std::optional(std::pair{word, *bits}) : std::nullopt;
}

// `cls` says that the returned word is not zero.
[[nodiscard]] Class_id nonzero_word(Ctx& ctx, Class_id cls) {
  if (const auto* any = member_of(ctx, cls, Ntype_op::Ror); any != nullptr && any->n_operands == 1) {
    return ctx.operands_of(*any)[0].cls;
  }
  const auto zero = ctx.eq_against(cls, 0);
  const auto word = zero ? ctx.eq_against(*zero, 0) : std::nullopt;
  return word.value_or(kNoClass);
}

}  // namespace

// (v & (v - 1)) == 0: at most one bit is set. Clearing the lowest bit takes a borrow through the whole word.
AEG_NATIVE_BIT_RULE(popcount_below_two, alt, 34, Ntype_op::EQ) {
  if (root.ops.size() != 2) {
    return;
  }
  const bool first = ctx.is_int(root.ops[0].cls, 0);
  if (!first && !ctx.is_int(root.ops[1].cls, 0)) {
    return;
  }
  const auto* n = member_of(ctx, root.ops[first ? 1 : 0].cls, Ntype_op::And);
  if (n == nullptr || n->n_operands != 2) {
    return;
  }
  const Class_id a = ctx.operands_of(*n)[0].cls, b = ctx.operands_of(*n)[1].cls;
  for (const auto& [v, t] : {
           std::pair{a, b},
           std::pair{b, a}
  }) {
    if (is_one_less(ctx, t, v) > 0) {
      out.add(make_test(ctx, Ntype_op::LT, make_popcount(ctx, v, unsigned_bits(ctx.eg(), v)), 2));
      return;
    }
  }
}

// (v ^ (v - 1)) > (v - 1): exactly one bit is set. The left side is ones up to the lowest bit of v.
AEG_NATIVE_BIT_RULE(popcount_is_one, alt, 34, Ntype_op::GT, Ntype_op::LT) {
  if (root.ops.size() != 2 || root.ops[0].bank != 0 || root.ops[1].bank != 1) {
    return;
  }
  const Class_id larger = root.ops[root.op == Ntype_op::GT ? 0 : 1].cls, t = root.ops[root.op == Ntype_op::GT ? 1 : 0].cls;
  const auto* n = member_of(ctx, larger, Ntype_op::Xor);
  if (n == nullptr || n->n_operands != 2) {
    return;
  }
  const Class_id a = ctx.operands_of(*n)[0].cls, b = ctx.operands_of(*n)[1].cls;
  if ((a == t) == (b == t)) {
    return;
  }
  const auto v = a == t ? b : a;
  if (is_one_less(ctx, t, v) > 0) {
    out.add(make_test(ctx, Ntype_op::EQ, make_popcount(ctx, v, unsigned_bits(ctx.eg(), v)), 1));
  }
}

// v != 0 && (v & (v - 1)) == 0, among any other conditions.
AEG_NATIVE_BIT_RULE(popcount_one_of, alt, 33, Ntype_op::And) {
  if (root.ops.size() < 2 || root.ops.size() > 16) {
    return;
  }
  ctx.grant_fuel(root.ops.size() * 16);
  for (size_t i = 0; i < root.ops.size(); ++i) {
    const auto few = below_two(ctx, root.ops[i].cls);
    if (!few) {
      continue;
    }
    for (size_t j = 0; j < root.ops.size(); ++j) {
      if (j == i || nonzero_word(ctx, root.ops[j].cls) != few->first || unsigned_bits(ctx.eg(), few->first) > few->second) {
        continue;
      }
      std::vector<Operand> rest;
      for (size_t k = 0; k < root.ops.size(); ++k) {
        if (k != i && k != j) {
          rest.push_back(root.ops[k]);
        }
      }
      rest.push_back({0, make_test(ctx, Ntype_op::EQ, make_popcount(ctx, few->first, few->second), 1)});
      out.add(ctx.make_bank(Ntype_op::And, std::move(rest)));
      return;
    }
  }
}

// ---- the first set bit ----

// A run of `v[0] ? 0 : v[1] ? 1 : ..`, over distinct bits of one word and constants only, encodes the first bit that is set.
// With the bits in the order of the run, h & -h keeps that bit alone, and each bit of the result is an OR of some of its
// bits. The muxes pass every bit of the word in turn; one carry finds the first one.
AEG_NATIVE_BIT_RULE(first_one_index, simplify, 23, Ntype_op::Mux) {
  if (ctx.in_chain_inner() || root.attrs.has_proven || root.attrs.has_color) {
    return;
  }
  Class_id word = kNoClass;
  bool on_zero = false;  // the run looks for the first bit that is not set
  int64_t fallback = 0;
  std::vector<int64_t> at, value;  // in the order of the run
  absl::InlinedVector<Operand, 3> mux(root.ops.begin(), root.ops.end());
  // The bit that `test` looks at, and whether it is true on a zero.
  const auto tested = [&](Class_id test) -> std::optional<std::pair<Window, bool>> {
    const auto inner = ctx.eq_against(test, 0);
    const auto bit = slice_of(ctx, inner.value_or(test));
    return bit && bit->hi == bit->lo + 1 ? std::optional(std::pair{*bit, inner.has_value()}) : std::nullopt;
  };
  for (bool more = true; more;) {
    if (mux.size() != 3 || mux[0].bank != 0 || mux[1].bank != 1 || mux[2].bank != 2 || at.size() >= kMaxCountedBits) {
      return;
    }
    ctx.grant_fuel(16);
    const auto select = tested(mux[0].cls);
    if (!select) {
      return;
    }
    const auto& [bit, zero] = *select;
    const auto low = ctx.small_int(mux[1].cls), high = ctx.small_int(mux[2].cls);
    if (!low && !high) {
      return;
    }
    // The constant arm is the hit. Of two constants, the last pair, either may be.
    const bool hit_low = high ? low && !at.empty() && zero != on_zero : true;
    if (at.empty()) {
      word = bit.source;
      on_zero = zero != hit_low;
    }
    if (word != bit.source || on_zero != (zero != hit_low)) {
      return;
    }
    at.push_back(bit.lo);
    value.push_back(hit_low ? *low : *high);
    const auto rest = mux[hit_low ? 2 : 1].cls;
    if (const auto last = ctx.small_int(rest)) {
      fallback = *last;
      more = false;
    } else if (const auto end = tested(rest); end && end->first.source == word) {  // the bit stands for bit ? 1 : 0
      at.push_back(end->first.lo);
      fallback = end->second == on_zero ? 0 : 1;
      value.push_back(1 - fallback);
      more = false;
    } else {
      const auto* n = member_of(ctx, rest, Ntype_op::Mux);
      if (n == nullptr || ctx.source_readers(rest) > 1 || ctx.eg().attrs_of(*n) != root.attrs) {
        return;
      }
      const auto ops = ctx.operands_of(*n);
      mux.assign(ops.begin(), ops.end());
    }
  }
  const auto n = at.size();
  auto sorted = at;
  std::ranges::sort(sorted);
  if (n < kMinIndexBits || std::ranges::adjacent_find(sorted) != sorted.end() || fallback < 0 || std::ranges::any_of(value, [](int64_t v) { return v < 0; })) {
    return;
  }
  ctx.grant_fuel(n * 16);
  // The bits in the order of the run, the first one lowest.
  std::vector<Operand> lanes;
  for (size_t end = n; end > 0;) {
    size_t begin = end - 1;
    while (begin > 0 && at[begin - 1] + 1 == at[begin]) {
      --begin;
    }
    lanes.push_back({static_cast<uint32_t>(lanes.size()), make_window(ctx, word, at[begin], at[end - 1] + 1)});
    lanes.push_back({static_cast<uint32_t>(lanes.size()), ctx.konst(static_cast<int64_t>(end - begin))});
    end = begin;
  }
  auto h = lanes.size() == 2 ? lanes[0].cls : ctx.make(Ntype_op::Concat, lanes);
  const auto bits = static_cast<int64_t>(n);
  if (on_zero) {
    h = make_window(ctx,
                    ctx.make(Ntype_op::Not,
                             {
                                 Operand{0, h}
    }),
                    0, bits);
  }
  const auto first = ctx.make(Ntype_op::And, {
                                                 Operand{0, h},
                                                 Operand{0, make_window(ctx, ctx.make(Ntype_op::Sum, {Operand{1, h}}), 0, bits)}
  });
  const auto none = make_test(ctx, Ntype_op::EQ, h, 0);
  auto all = static_cast<uint64_t>(fallback);
  for (const auto v : value) {
    all |= static_cast<uint64_t>(v);
  }
  std::vector<Operand> digits;
  for (int k = std::bit_width(all) - 1; k >= 0; --k) {
    std::string mask;  // the hits whose value has this bit, the last one first
    for (size_t i = n; i-- > 0;) {
      mask += (value[i] >> k & 1) != 0 ? '1' : '0';
    }
    std::vector<Operand> either;
    if (mask.find('1') != std::string::npos) {
      const auto some = ctx.make(Ntype_op::And, {
                                                    Operand{0, first},
                                                    Operand{0, ctx.konst(*Dlop::from_binary(mask, true))}
      });
      either.push_back({
          0, ctx.make(Ntype_op::Ror, {Operand{0, some}}
            )
      });
    }
    if ((fallback >> k & 1) != 0) {
      either.push_back({0, none});
    }
    digits.push_back({static_cast<uint32_t>(digits.size()), ctx.make_bank(Ntype_op::Or, std::move(either))});
    digits.push_back({static_cast<uint32_t>(digits.size()), ctx.konst(1)});
  }
  if (!digits.empty()) {
    out.subsume(ctx.make(Ntype_op::Concat, digits));
  }
}
