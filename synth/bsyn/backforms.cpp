// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backforms.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>

#include "debug_env.hpp"
#include "truth.hpp"

namespace livehd::bsyn {
namespace {
constexpr size_t front_limit = 12;
constexpr size_t memo_limit = 1 << 17;  // functions kept between rounds
using Table = std::array<uint64_t, 8>;

bool at(const Table& t, unsigned row) { return (t[row / 64] >> (row % 64)) & 1; }
void set(Table& t, unsigned row) { t[row / 64] |= uint64_t{1} << (row % 64); }
Table flip(Table t, unsigned n) {
  for (unsigned i = 0; i < 8; ++i) {
    t[i] = i < std::max(1u, (1u << n) / 64) ? ~t[i] : 0;
  }
  if (n < 6) {
    t[0] &= (uint64_t{1} << (1u << n)) - 1;
  }
  return t;
}
// The rows of a table spread over the variables of `mask`, in order: 0, next(0), next(next(0)), ...
unsigned next(unsigned row, unsigned mask) { return (row - mask) & mask; }
bool depends(const Table& t, unsigned n, unsigned v) {
  const unsigned words = std::max(1u, (1u << n) / 64);
  for (unsigned i = 0; i < words; ++i) {
    if (v < 6 ? ((t[i] >> (1u << v)) ^ t[i]) & ~tmap::kVar[v] & (n < 6 ? (uint64_t{1} << (1u << n)) - 1 : ~uint64_t{0})
              : !(i >> (v - 6) & 1) && t[i] != t[i | 1u << (v - 6)]) {
      return true;
    }
  }
  return false;
}
// The variables of a mask, in order.
class Members {
  std::array<unsigned, tmap::kMaxGatePins + 1> at_{};
  unsigned count_ = 0;

public:
  explicit Members(unsigned mask) {
    for (; mask; mask &= mask - 1) {
      at_[count_++] = static_cast<unsigned>(std::countr_zero(mask));
    }
  }
  [[nodiscard]] unsigned size() const { return count_; }
  unsigned operator[](unsigned i) const { return at_[i]; }
  operator std::span<const unsigned>() const { return std::span(at_).first(count_); }
  void insert(unsigned place, unsigned value) {
    std::copy_backward(at_.begin() + place, at_.begin() + count_, at_.begin() + count_ + 1);
    at_[place] = value;
    ++count_;
  }
};
Members members(unsigned mask) { return Members(mask); }
// The leaves of the function around a split, with the new signal `n` after the last leaf it depends on, and its place.
std::pair<Members, unsigned> around(unsigned inside, unsigned n) {
  auto outer = members(((1u << n) - 1) & ~inside);
  const auto hole = static_cast<unsigned>(std::popcount(((1u << n) - 1) & ~inside & ((1u << (std::bit_width(inside) - 1)) - 1)));
  outer.insert(hole, n);
  return {outer, hole};
}
// A table over the variables it depends on, and which they are.
std::pair<Table, unsigned> reduce(const Table& t, unsigned n) {
  unsigned mask = 0;
  for (unsigned v = 0; v < n; ++v) {
    mask |= unsigned(depends(t, n, v)) << v;
  }
  Table out{};
  for (unsigned row = 0, from = 0; row < (1u << std::popcount(mask)); ++row, from = next(from, mask)) {
    if (at(t, from)) {
      set(out, row);
    }
  }
  return {out, mask};
}
}  // namespace

Deep_forms::Deep_forms(const Cell_choices& c, const tmap::Match_library& l, unsigned count, bool verify)
    : choices(c), lib(l), gates(count), check(verify || debug::env<"LHD_BSYN_CHECK">() != nullptr), memo(std::make_unique<std::array<Shard, 64>>()) {
  // A cell of p pins makes one signal of p.
  for (unsigned n = 2; n < least.size(); ++n) {
    least[n] = std::numeric_limits<double>::infinity();
    for (uint32_t i = 0; i < lib.size(); ++i) {
      if (const auto pins = lib.gate(i).pins; pins > 1) {
        least[n] = std::min(least[n], lib.gate(i).area + (pins < n ? least[n - pins + 1] : 0));
      }
    }
  }
  for (Drive d = 0; d < drives; ++d) {
    driving[d].resize(lib.size());
    for (uint32_t i = 0; i < lib.size(); ++i) {
      driving[d][i] = lib.gate(i).delay;
    }
  }
  for (Drive d = 1; lib.timed() && d < drives; ++d) {
    const float load = std::ldexp(lib.price_load_ff(), d);
    for (uint32_t i = 0; i < lib.size(); ++i) {
      const auto sizes = lib.sizes(i);
      if (sizes.front() != i) {
        continue;
      }
      Delays best;
      best.fill(std::numeric_limits<float>::infinity());
      for (const auto size : sizes) {
        for (unsigned k = 0; k < lib.gate(i).pins; ++k) {
          best[k] = std::min(best[k], lib.gate(size).loaded_delay(k, lib.price_slew_ps(), load));
        }
      }
      for (const auto size : sizes) {
        driving[d][size] = best;
      }
    }
  }
}

Deep_forms::Drive Deep_forms::drive_of(float load) const {
  const float unit = lib.price_load_ff();
  return !lib.timed() || !(unit > 0) || !(load > unit) ? Drive{0} : static_cast<Drive>(std::min<long>(drives - 1, std::lround(std::log2(load / unit))));
}

double Deep_forms::limit(Bound bound) const { return bound == unbounded ? std::numeric_limits<double>::infinity() : bound * lib.gate(lib.inverter()).area; }
Deep_forms::Bound Deep_forms::bounded(double area) const {
  const auto step = lib.gate(lib.inverter()).area;
  const auto steps = step > 0 ? std::ceil(area / step - 1e-9) : std::numeric_limits<double>::infinity();
  return steps < unbounded ? static_cast<Bound>(std::max(0.0, steps)) : unbounded;
}
Deep_forms::Bound Deep_forms::without(Bound bound, double area) const { return bound == unbounded ? unbounded : bounded(limit(bound) - area); }

template <typename Solve>
const Deep_forms::Subs& Deep_forms::known(const Table& f, unsigned n, Kind kind, Bound bound, Drive drive, const Solve& solve) {
  const Key key{f, static_cast<uint8_t>(n), kind, bound, drive};
  auto& shard = (*memo)[absl::HashOf(key) % memo->size()];
  {
    const std::scoped_lock lock(shard.guard);
    if (const auto found = shard.found.find(key); found != shard.found.end()) {
      return *found->second;
    }
  }
  // Two callers can solve one function at a time. They find the same forms, and the first one stays.
  auto subs = solve();
  subs.shrink_to_fit();
  auto made = std::make_unique<const Subs>(std::move(subs));
  const std::scoped_lock lock(shard.guard);
  return *shard.found.try_emplace(key, std::move(made)).first->second;
}

void Deep_forms::trim() {
  size_t count = 0;
  for (const auto& shard : *memo) {
    count += shard.found.size();
  }
  if (count > memo_limit) {
    for (auto& shard : *memo) {
      shard.found.clear();
    }
  }
}

void Deep_forms::price(Sub& sub, unsigned n, Drive drive) const {
  sub.area = 0;
  sub.depth.fill(0);
  std::vector<float> to_out(n + sub.steps.size(), -1);
  to_out[sub.out] = 0;
  for (size_t i = sub.steps.size(); i--;) {
    const auto& gate = lib.gate(sub.steps[i].gate);
    const auto& delay = driving[n + i == sub.out ? drive : 0][sub.steps[i].gate];
    sub.area += gate.area;
    for (unsigned k = 0; k < gate.pins; ++k) {
      auto& t = to_out[sub.steps[i].inputs[k]];
      t = std::max(t, to_out[n + i] + delay[k]);
    }
  }
  for (unsigned v = 0; v < n; ++v) {
    sub.depth[v] = std::max(0.f, to_out[v]);
  }
}

namespace {
bool covers(const auto& a, const auto& b, float time, double area) {
  if (a.area > b.area + area) {
    return false;
  }
  bool slower = false;
  for (size_t v = 0; v < a.depth.size(); ++v) {
    slower |= a.depth[v] > b.depth[v] + time;
  }
  return !slower;
}
}  // namespace

void Deep_forms::offer(Subs& front, Sub sub, unsigned n, Drive drive) const {
  if (sub.steps.size() > gates) {
    return;
  }
  price(sub, n, drive);
  if (std::ranges::any_of(front, [&](const Sub& other) { return covers(other, sub, 1e-4f, 1e-9); })) {
    return;
  }
  std::erase_if(front, [&](const Sub& other) { return covers(sub, other, 0, 0); });
  front.push_back(std::move(sub));
  if (front.size() > 3 * front_limit) {
    thin(front);
  }
}

void Deep_forms::offer(Subs& front, const Sub& root, std::span<const unsigned> root_leaves, unsigned hole, const Sub& inner,
                       std::span<const unsigned> inner_leaves, unsigned n, Drive drive, unsigned inside) const {
  if (root.steps.size() + inner.steps.size() > gates) {
    return;
  }
  Sub sum{.area = root.area + inner.area, .root = &root, .inner = &inner, .inside = inside};
  for (unsigned i = 0; i < root_leaves.size(); ++i) {
    if (i != hole) {
      sum.depth[root_leaves[i]] = root.depth[i];
    }
  }
  // A depth of zero can be a negative one that price() cut off, and then the sum is not what the joined cells cost.
  bool positive = root.depth[hole] > 0;
  for (unsigned i = 0; i < inner_leaves.size(); ++i) {
    auto& depth = sum.depth[inner_leaves[i]];
    depth = std::max(depth, root.depth[hole] + inner.depth[i]);
    positive &= inner.depth[i] > 0;
  }
  if (std::ranges::any_of(front, [&](const Sub& other) { return covers(other, sum, 1e-4f, 1e-9); })) {
    return;
  }
  if (!inside || !positive) {
    offer(front, join(root, root_leaves, hole, inner, inner_leaves, n), n, drive);
    return;
  }
  // price() adds up from the output on. That is the sum above for an inner function of one cell. With more of them the rounding
  // can differ.
  if (inner.steps.size() > 1) {
    const auto size = static_cast<unsigned>(inner_leaves.size());
    std::array<float, 2 * (tmap::kMaxGatePins + 1)> to_out;
    to_out.fill(-1);
    to_out[inner.out] = root.depth[hole];
    sum.area = root.area;
    for (size_t i = inner.steps.size(); i--;) {
      const auto& step = inner.steps[i];
      const auto& delay = driving[0][step.gate];
      sum.area += lib.gate(step.gate).area;
      for (unsigned k = 0; k < step.inputs.size(); ++k) {
        to_out[step.inputs[k]] = std::max(to_out[step.inputs[k]], to_out[size + i] + delay[k]);
      }
    }
    for (unsigned i = 0; i < size; ++i) {
      sum.depth[inner_leaves[i]] = std::max(0.f, to_out[i]);
    }
  }
  if (check) {
    auto joined = join(root, root_leaves, hole, inner, inner_leaves, n);
    price(joined, n, drive);
    if (joined.area != sum.area || joined.depth != sum.depth) {
      throw std::logic_error("bsyn check: a split has not the price of its cells");
    }
  }
  if (inner.steps.size() > 1 && std::ranges::any_of(front, [&](const Sub& other) { return covers(other, sum, 1e-4f, 1e-9); })) {
    return;
  }
  std::erase_if(front, [&](const Sub& other) { return covers(sum, other, 0, 0); });
  front.push_back(std::move(sum));
  if (front.size() > 3 * front_limit) {
    thin(front);
  }
}

void Deep_forms::settle(Subs& front, unsigned n) const {
  for (auto& sub : front) {
    if (sub.root) {
      const auto [outer, hole] = around(sub.inside, n);
      auto joined = join(*sub.root, outer, hole, *sub.inner, members(sub.inside), n);
      sub.steps = std::move(joined.steps);
      sub.out = joined.out;
      sub.root = sub.inner = nullptr;
    }
  }
}

// Near ties merge until the front fits. The tolerance doubles, so what differs most stays.
void Deep_forms::thin(Subs& front) const {
  const auto& inverter = lib.gate(lib.inverter());
  float time = inverter.delay[0] / 16;
  double area = inverter.area / 16;
  if (front.size() <= front_limit) {
    return;
  }
  // Smallest first, the earlier one of a tie in front.
  std::vector<std::pair<double, uint32_t>> order;
  for (const auto& sub : front) {
    order.emplace_back(sub.area, static_cast<uint32_t>(order.size()));
  }
  std::ranges::sort(order);
  while (order.size() > front_limit) {
    time *= 2;
    area *= 2;
    size_t fewer = 0;
    for (const auto& next : order) {
      if (std::ranges::none_of(std::span(order).first(fewer), [&](const auto& other) { return covers(front[other.second], front[next.second], time, area); })) {
        order[fewer++] = next;
      }
    }
    order.resize(fewer);
  }
  Subs left;
  left.reserve(3 * front_limit + 1);
  for (const auto& next : order) {
    left.push_back(std::move(front[next.second]));
  }
  front = std::move(left);
}

Deep_forms::Sub Deep_forms::join(const Sub& root, std::span<const unsigned> root_leaves, unsigned hole, const Sub& inner,
                                 std::span<const unsigned> inner_leaves, unsigned n) const {
  Sub out;
  out.steps.reserve(root.steps.size() + inner.steps.size());
  const auto put = [&](const Sub& from, std::span<const unsigned> leaves, unsigned gap, unsigned fill) {
    const auto base = n + static_cast<unsigned>(out.steps.size());
    const auto count = static_cast<unsigned>(leaves.size());
    const auto name = [&](unsigned ref) { return ref >= count ? base + ref - count : ref == gap ? fill : leaves[ref]; };
    for (auto step : from.steps) {
      std::ranges::transform(step.inputs, step.inputs.begin(), name);
      out.steps.push_back(std::move(step));
    }
    return name(from.out);
  };
  const auto fill = put(inner, inner_leaves, ~0u, 0);
  out.out = put(root, root_leaves, hole, fill);
  return out;
}

void Deep_forms::single(const Table& f, unsigned n, Drive drive, Subs& out) const {
  // The smallest strength stands for all of a cell. The selection tries the others, and one form per strength here would
  // multiply the forms of every function that has the cell inside.
  const auto add = [&](uint32_t gate, std::span<const uint8_t> leaf_pin, unsigned neg) {
    Sub sub;
    Step step{gate, std::vector<unsigned>(n)};
    for (unsigned leaf = 0; leaf < n; ++leaf) {
      unsigned ref = leaf;
      if (neg >> leaf & 1) {
        ref = n + static_cast<unsigned>(sub.steps.size());
        sub.steps.push_back({lib.inverter(), {leaf}});
      }
      step.inputs[leaf_pin[leaf]] = ref;
    }
    sub.steps.push_back(std::move(step));
    sub.out = n + static_cast<unsigned>(sub.steps.size()) - 1;
    offer(out, std::move(sub), n, drive);
  };
  if (n <= tmap::kMaxLeaves) {
    const auto truth = tmap::replicate(f[0], n);
    choices.singles(truth, n, [&](const Step& step) { offer(out, {.steps = {step}, .out = n}, n, drive); });
    for (const auto& m : lib.matches(truth, n)) {
      if (!m.tied()) {
        // The narrow index keeps only one match per phase. An area tie can select a faster sibling.
        add(lib.sizes(m.gate).front(), m.leaf_pin, m.neg);
      }
    }
    return;
  }
  if (!lib.has_grouped()) {
    return;
  }
  // Normalize the phase of each leaf before reading the disjoint groups.
  const unsigned rows = 1u << n;
  unsigned neg = 0;
  for (unsigned v = 0; v < n; ++v) {
    for (unsigned row = 0; row < rows; ++row) {
      if (!(row >> v & 1) && at(f, row) != at(f, row | 1u << v)) {
        neg |= unsigned(at(f, row)) << v;
        break;
      }
    }
  }
  Table plain{};
  for (unsigned row = 0; row < rows; ++row) {
    if (at(f, row ^ neg)) {
      set(plain, row);
    }
  }
  const auto shape = tmap::grouped_shape(std::span(plain).first(rows / 64), n);
  if (!shape) {
    return;
  }
  // The groups in canonical order, and every way to exchange those of one size.
  std::vector<std::vector<unsigned>> groups;
  const auto sizes = shape->truth >> 63 ? ~shape->truth : shape->truth;
  for (unsigned shift = 64, leaf = 0; shift;) {
    shift -= 4;
    const auto size = static_cast<unsigned>(sizes >> shift & 15);
    if (size) {
      auto& group = groups.emplace_back();
      for (unsigned i = 0; i < size; ++i) {
        group.push_back(shape->match.leaf_pin[leaf++]);
      }
    }
  }
  for (const auto& m : lib.matches(shape->truth, n)) {
    if (lib.sizes(m.gate).front() != m.gate) {
      continue;
    }
    std::vector<unsigned> at_group(groups.size());
    std::iota(at_group.begin(), at_group.end(), 0);
    do {
      bool same = true;
      for (unsigned g = 0; g < groups.size(); ++g) {
        same &= groups[g].size() == groups[at_group[g]].size();
      }
      if (!same) {
        continue;
      }
      std::array<uint8_t, tmap::kMaxGatePins> pin{};
      unsigned flips = 0, position = 0;
      for (const auto g : at_group) {
        for (const auto leaf : groups[g]) {
          pin[leaf] = m.leaf_pin[position];
          flips |= (((m.neg ^ shape->match.neg) >> position ^ neg >> leaf) & 1u) << leaf;
          ++position;
        }
      }
      add(m.gate, pin, flips);
    } while (std::ranges::next_permutation(at_group).found);
  }
}

void Deep_forms::split(const Table& f, unsigned n, Bound bound, Drive drive, Subs& out) {
  // The least area of a split with so many leaves behind the inner function.
  const auto needs = [&](unsigned inside) { return least[inside] + least[n - inside + 1]; };
  double smallest = std::numeric_limits<double>::infinity();
  for (unsigned inside = 2; inside < n; ++inside) {
    smallest = std::min(smallest, needs(inside));
  }
  if (smallest >= limit(bound)) {
    return;
  }
  // Among leaves that can trade places the early ones go behind the inner function.
  std::array<unsigned, tmap::kMaxGatePins> before{};
  for (unsigned b = 1; b < n; ++b) {
    for (unsigned a = 0; a < b; ++a) {
      bool same = true;
      for (unsigned row = 0; same && row < (1u << n); ++row) {
        same = (row >> a & 1) == (row >> b & 1) || at(f, row) == at(f, row ^ (1u << a | 1u << b));
      }
      before[b] |= same ? 1u << a : 0;
    }
  }
  const unsigned all = (1u << n) - 1;
  for (unsigned mask = 1; mask < all; ++mask) {
    if (std::popcount(mask) < 2 || needs(static_cast<unsigned>(std::popcount(mask))) >= limit(bound)
        || std::ranges::any_of(std::span<const unsigned>(members(mask)), [&](unsigned v) { return before[v] & ~mask; })) {
      continue;
    }
    // f reads the leaves of the mask through one signal when their assignments leave just two functions of the rest.
    const unsigned rest = all & ~mask, inside = 1u << std::popcount(mask), outside = 1u << std::popcount(rest);
    std::array<unsigned, 512> places;
    for (unsigned r = 0, place = 0; r < outside; ++r, place = next(place, rest)) {
      places[r] = place;
    }
    Table g{};
    unsigned other = 0;
    bool two = true;
    for (unsigned a = 1, row = next(0, mask); two && a < inside; ++a, row = next(row, mask)) {
      bool as_zero = true, as_other = other != 0;
      for (unsigned r = 0; r < outside && (as_zero || as_other); ++r) {
        const auto value = at(f, row | places[r]);
        as_zero &= value == at(f, places[r]);
        as_other = as_other && value == at(f, other | places[r]);
      }
      if (as_zero) {
        continue;
      }
      if (!other) {
        other = row;
      } else if (!as_other) {
        two = false;
      }
      set(g, a);
    }
    if (!two || !other) {
      continue;
    }
    const auto inner = members(mask);
    // Every netlist comes apart from its leaves one cell at a time, so the inner function is a cell, in either phase.
    const auto size = inner.size();
    const std::array<const Subs*, 2> inner_cells{&one(g, size), &one(flip(g, size), size)};
    if (inner_cells[0]->empty() && inner_cells[1]->empty()) {
      continue;
    }
    // The new signal takes the place after the last leaf it depends on.
    const auto [outer, hole] = around(mask, n);
    const auto m = outer.size();
    for (unsigned phase = 0; phase < 2; ++phase) {
      if (inner_cells[phase]->empty()) {
        continue;
      }
      const auto rest_bound = without(bound, std::ranges::min_element(*inner_cells[phase], {}, &Sub::area)->area);
      if (least[m] >= limit(rest_bound)) {
        continue;
      }
      Table h{};
      for (unsigned row = 0; row < (1u << m); ++row) {
        unsigned full = (row >> hole & 1) != phase ? other : 0;
        for (unsigned i = 0; i < m; ++i) {
          full |= i != hole && (row >> i & 1) ? 1u << outer[i] : 0;
        }
        if (at(f, full)) {
          set(h, row);
        }
      }
      for (const auto& root : solve(h, m, false, rest_bound, drive)) {
        for (const auto& sub : *inner_cells[phase]) {
          if (root.area + sub.area < limit(bound)) {
            offer(out, root, outer, hole, sub, inner, n, drive, mask);
          }
        }
      }
    }
  }
}

const Deep_forms::Subs& Deep_forms::one(const Table& f, unsigned n, Drive drive) {
  return known(f, n, cell, unbounded, drive, [&] {
    Subs front;
    single(f, n, drive, front);
    thin(front);
    return front;
  });
}

void Deep_forms::late(const Table& f, unsigned n, Bound bound, Drive drive, Subs& out) {
  const unsigned last = n - 1;
  std::array<Table, 2> part{};
  bool rising = true, falling = true;
  for (unsigned row = 0; row < (1u << last); ++row) {
    const bool low = at(f, row), high = at(f, row | 1u << last);
    if (low) {
      set(part[0], row);
    }
    if (high) {
      set(part[1], row);
    }
    rising &= !low || high;
    falling &= !high || low;
  }
  std::array<std::pair<Table, unsigned>, 2> sub{reduce(part[0], last), reduce(part[1], last)};
  if (!sub[0].second || !sub[1].second) {
    return;  // a constant side is a split already
  }
  const auto low_leaves = members(sub[0].second), high_leaves = members(sub[1].second);
  const auto nl = low_leaves.size(), nh = high_leaves.size();
  if (least[3] + least[nl] + least[nh] >= limit(bound)) {
    return;
  }
  // Rows of (last, low, high): the select, and for a function that only rises or falls the enable of one side.
  std::vector<Table> tops(1);
  for (unsigned row = 0; row < 8; ++row) {
    if ((row & 1) ? row >> 2 & 1 : row >> 1 & 1) {
      set(tops.back(), row);
    }
  }
  if (rising || falling) {
    Table t{};
    for (unsigned row = 0; row < 8; ++row) {
      const bool s = row & 1, low = row >> 1 & 1, high = row >> 2 & 1;
      if (rising ? low || (s && high) : high || (!s && low)) {
        set(t, row);
      }
    }
    tops.push_back(t);
  }
  for (const auto& top : tops) {
    for (unsigned phase = 0; phase < 4; ++phase) {
      Table h{};
      for (unsigned row = 0; row < 8; ++row) {
        if (at(top, row ^ phase << 1)) {
          set(h, row);
        }
      }
      const auto& roots = solve(h, 3, false, without(bound, least[nl] + least[nh]), drive);
      const auto& lows = solve(phase & 1 ? flip(sub[0].first, nl) : sub[0].first, nl, false, without(bound, least[3] + least[nh]));
      const auto& highs = solve(phase & 2 ? flip(sub[1].first, nh) : sub[1].first, nh, false, without(bound, least[3] + least[nl]));
      // First the low side: leaf n stands for the high side until it is filled in.
      Subs half;
      std::vector<unsigned> names{last, 0, n};
      for (const auto& root : roots) {
        for (const auto& low : lows) {
          if (root.area + low.area + least[nh] < limit(bound)) {
            offer(half, root, names, 1, low, low_leaves, n + 1, drive);
          }
        }
      }
      std::vector<unsigned> all(n + 1);
      std::iota(all.begin(), all.end(), 0);
      for (const auto& root : half) {
        for (const auto& high : highs) {
          if (root.area + high.area < limit(bound)) {
            offer(out, root, all, n, high, high_leaves, n, drive);
          }
        }
      }
    }
  }
}

const Deep_forms::Subs& Deep_forms::rooted(const Table& f, unsigned n, bool select, Bound bound, Drive drive) {
  return known(f, n, select ? direct_select : direct, bound, drive, [&] {
    Subs front;
    front.reserve(3 * front_limit + 1);
    front = one(f, n, drive);
    std::erase_if(front, [&](const Sub& sub) { return sub.area >= limit(bound); });
    if (n > 2) {
      split(f, n, bound, drive, front);
      if (select) {
        late(f, n, bound, drive, front);
      }
    }
    thin(front);
    settle(front, n);
    return front;
  });
}

const Deep_forms::Subs& Deep_forms::solve(const Table& f, unsigned n, bool select, Bound bound, Drive drive) {
  return known(f, n, select ? whole_select : whole, bound, drive, [&] {
    Subs front;
    const auto inverter = lib.gate(lib.inverter()).area;
    if (n == 1) {
      if (at(f, 1)) {
        front.push_back({.steps = {}, .out = 0});
      } else if (inverter < limit(bound)) {
        offer(front, {.steps = {{lib.inverter(), {0}}}, .out = 1}, 1, drive);
      }
    } else if (n && least[n] < limit(bound)) {
      front = rooted(f, n, select, bound, drive);
      for (auto sub : rooted(flip(f, n), n, select, without(bound, inverter), 0)) {
        if (sub.area + inverter >= limit(bound)) {
          continue;
        }
        sub.steps.push_back({lib.inverter(), {sub.out}});
        sub.out = n + static_cast<unsigned>(sub.steps.size()) - 1;
        offer(front, std::move(sub), n, drive);
      }
      thin(front);
    }
    return front;
  });
}

std::vector<std::vector<Step>> Deep_forms::forms(uint64_t truth, std::span<const uint64_t> high, std::span<const unsigned> order, float load, double below) {
  const auto n = static_cast<unsigned>(order.size());
  if (n < 2 || n > tmap::kMaxGatePins || high.size() != std::max(1u, (1u << n) / 64) - 1) {
    return {};
  }
  Table sorted{};
  for (unsigned row = 0; row < (1u << n); ++row) {
    unsigned from = 0;
    for (unsigned i = 0; i < n; ++i) {
      from |= (row >> i & 1) << order[i];
    }
    if (((from < 64 ? truth : high[from / 64 - 1]) >> (from % 64)) & 1) {
      set(sorted, row);
    }
  }
  const auto [table, mask] = reduce(sorted, n);
  const auto kept = members(mask);
  const auto k = kept.size();
  std::vector<std::vector<Step>> out;
  if (k < 2 || least[k] >= below) {
    return out;
  }
  for (const auto& sub : solve(table, k, true, std::isfinite(below) ? bounded(below) : unbounded, drive_of(load))) {
    if (sub.steps.empty() || sub.out != k + sub.steps.size() - 1 || sub.area >= below) {
      continue;
    }
    auto steps = sub.steps;
    for (auto& step : steps) {
      for (auto& ref : step.inputs) {
        ref = ref < k ? order[kept[ref]] : n + ref - k;
      }
    }
    out.push_back(std::move(steps));
  }
  return out;
}
}  // namespace livehd::bsyn
