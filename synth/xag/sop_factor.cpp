// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sop_factor.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

namespace livehd::xag {
namespace {

// Covers a function between `low` and `high`. The result of each call is the function of the products it added.
class Cover_search {
public:
  Cover_search(uint32_t max_cubes, Budget& budget) : limit(max_cubes), work(budget) {}
  std::vector<Cube> cubes;
  bool failed = false;

  void words(const uint64_t* low, const uint64_t* high, uint32_t inputs, uint64_t* out) {
    if (inputs <= 6) {
      *out = word(*low, *high, inputs);
      return;
    }
    const size_t half = size_t{1} << (inputs - 7);
    if (!step(half)) {
      std::fill_n(out, 2 * half, 0);
      return;
    }
    const auto *low0 = low, *low1 = low + half, *high0 = high, *high1 = high + half;
    if (std::equal(low0, low0 + half, low1) && std::equal(high0, high0 + half, high1)) {
      words(low0, high0, inputs - 1, out);
      std::copy_n(out, half, out + half);
      return;
    }
    std::array<uint64_t, 32> need{}, may{}, both{};
    auto *f0 = out, *f1 = out + half;
    const auto first = cubes.size();
    for (size_t i = 0; i < half; ++i) {
      need[i] = low0[i] & ~high1[i];
    }
    words(need.data(), high0, inputs - 1, f0);
    const auto second = cubes.size();
    for (size_t i = 0; i < half; ++i) {
      need[i] = low1[i] & ~high0[i];
    }
    words(need.data(), high1, inputs - 1, f1);
    literals(first, second, cubes.size(), inputs - 1);
    for (size_t i = 0; i < half; ++i) {
      need[i] = (low0[i] & ~f0[i]) | (low1[i] & ~f1[i]);
      may[i] = high0[i] & high1[i];
    }
    words(need.data(), may.data(), inputs - 1, both.data());
    for (size_t i = 0; i < half; ++i) {
      f0[i] |= both[i];
      f1[i] |= both[i];
    }
  }

private:
  const uint32_t limit;
  Budget& work;

  bool step(uint64_t amount) {
    failed = failed || !work.spend(amount);
    return !failed;
  }
  void literals(size_t first, size_t second, size_t last, uint32_t input) {
    for (auto i = first; i < last; ++i) {
      (i < second ? cubes[i].zeros : cubes[i].ones) |= static_cast<uint16_t>(1U << input);
    }
  }
  uint64_t word(uint64_t low, uint64_t high, uint32_t inputs) {
    if (low == 0 || !step(1)) {
      return 0;
    }
    if (high == ~uint64_t{0}) {
      if (cubes.size() == limit) {
        failed = true;
        return 0;
      }
      cubes.emplace_back();
      return high;
    }
    uint64_t low0 = 0, low1 = 0, high0 = 0, high1 = 0;
    do {
      --inputs;  // the function is not constant, so one input is found
      const auto shift = 1U << inputs;
      const auto split = [&](uint64_t f, uint64_t& f0, uint64_t& f1) {
        f0 = f & ~input_word(inputs, 0);
        f1 = f & input_word(inputs, 0);
        f0 |= f0 << shift;
        f1 |= f1 >> shift;
      };
      split(low, low0, low1);
      split(high, high0, high1);
    } while (low0 == low1 && high0 == high1);
    const auto first = cubes.size();
    const auto f0 = word(low0 & ~high1, high0, inputs);
    const auto second = cubes.size();
    const auto f1 = word(low1 & ~high0, high1, inputs);
    literals(first, second, cubes.size(), inputs);
    const auto both = word((low0 & ~f0) | (low1 & ~f1), high0 & high1, inputs);
    return both | (f0 & ~input_word(inputs, 0)) | (f1 & input_word(inputs, 0));
  }
};

using Cubes = std::vector<Cube>;

Cube common(const Cubes& cover) {
  Cube all{0xFFFF, 0xFFFF};
  for (const auto& c : cover) {
    all.ones &= c.ones;
    all.zeros &= c.zeros;
  }
  return all;
}
bool holds(Cube c, Cube part) { return (c.ones & part.ones) == part.ones && (c.zeros & part.zeros) == part.zeros; }
Cube without(Cube c, Cube part) { return {static_cast<uint16_t>(c.ones & ~part.ones), static_cast<uint16_t>(c.zeros & ~part.zeros)}; }
Cube with(Cube c, Cube part) { return {static_cast<uint16_t>(c.ones | part.ones), static_cast<uint16_t>(c.zeros | part.zeros)}; }

// cover = divisor * quotient + rest, all as sets of products.
Cubes divide(const Cubes& cover, const Cubes& divisor, Cubes& rest) {
  Cubes quotient;
  for (size_t i = 0; i < divisor.size(); ++i) {
    Cubes part;
    for (const auto& c : cover) {
      if (holds(c, divisor[i])) {
        part.push_back(without(c, divisor[i]));
      }
    }
    std::ranges::sort(part);
    if (i == 0) {
      quotient = std::move(part);
    } else {
      Cubes both;
      std::ranges::set_intersection(quotient, part, std::back_inserter(both));
      quotient = std::move(both);
    }
  }
  Cubes used;
  for (const auto& q : quotient) {
    for (const auto& d : divisor) {
      used.push_back(with(q, d));
    }
  }
  std::ranges::sort(used);
  std::ranges::copy_if(cover, std::back_inserter(rest), [&](const Cube& c) { return !std::ranges::binary_search(used, c); });
  return quotient;
}

class Factored {
public:
  Factored(Xag& graph, std::span<const Id> inputs, const std::function<bool(Id)>& is_live) : g(graph), leaves(inputs), live(is_live) {}

  Xsignal build(Cubes cover) {
    if (cover.empty()) {
      return g.constant(false);
    }
    if (cover.size() == 1) {
      return product(cover[0]);
    }
    if (const auto shared = common(cover); shared != Cube{}) {
      for (auto& c : cover) {
        c = without(c, shared);
      }
      return g.land(product(shared), build(std::move(cover)));
    }
    std::array<uint32_t, 32> readers{};
    for (const auto& c : cover) {
      for (uint32_t i = 0; i < 16; ++i) {
        readers[i] += (c.ones >> i) & 1U;
        readers[16 + i] += (c.zeros >> i) & 1U;
      }
    }
    const auto most = static_cast<uint32_t>(std::ranges::max_element(readers) - readers.begin());
    if (readers[most] < 2) {
      std::vector<Xsignal> sum;
      for (const auto& c : cover) {
        sum.push_back(~product(c));
      }
      return ~tree(std::move(sum));
    }
    // The products that share the most frequent literal, without what they share, are the divisor.
    Cube literal;
    (most < 16 ? literal.ones : literal.zeros) = static_cast<uint16_t>(1U << (most % 16));
    Cubes rest;
    auto divisor = divide(cover, {literal}, rest);
    const auto whole = divisor;
    const auto shared = common(divisor);
    for (auto& c : divisor) {
      c = without(c, shared);
    }
    Cubes left;
    auto quotient = divide(cover, divisor, left);
    if (quotient.empty()) {
      const auto a = g.land(product(literal), build(whole));
      return rest.empty() ? a : g.lor(a, build(std::move(rest)));
    }
    const auto a = build(std::move(divisor)), b = build(std::move(quotient));
    const auto both = g.land(a, b);
    return left.empty() ? both : g.lor(both, build(std::move(left)));
  }

private:
  Xag& g;
  std::span<const Id> leaves;
  const std::function<bool(Id)>& live;

  Xsignal product(Cube c) {
    std::vector<Xsignal> literals;
    for (uint32_t i = 0; i < leaves.size(); ++i) {
      if (((c.ones >> i) & 1U) != 0) {
        literals.push_back({leaves[i], false});
      }
      if (((c.zeros >> i) & 1U) != 0) {
        literals.push_back({leaves[i], true});
      }
    }
    return tree(std::move(literals));
  }
  // The AND of the signals. Two of them that a live gate joins already come first, and of those the deepest gate, which
  // can be the end of a chain. Then the earliest two.
  Xsignal tree(std::vector<Xsignal> parts) {
    if (parts.empty()) {
      return g.constant(true);
    }
    const auto level = [&](Xsignal s) { return g.node(s.id).level; };
    while (parts.size() > 1) {
      std::ranges::stable_sort(parts, {}, level);
      size_t x = 0, y = 1;
      std::optional<Xsignal> gate;
      for (size_t i = 0; i < parts.size(); ++i) {
        for (size_t j = i + 1; j < parts.size(); ++j) {
          if (const auto there = g.find_and(parts[i], parts[j]); there && live(there->id) && (!gate || level(*there) > level(*gate))) {
            gate = there;
            x = i;
            y = j;
          }
        }
      }
      parts[x] = gate ? *gate : g.land(parts[x], parts[y]);
      parts.erase(parts.begin() + static_cast<ptrdiff_t>(y));
    }
    return parts[0];
  }
};

}  // namespace

std::optional<std::vector<Cube>> irredundant_cover(const Truth_table& table, uint32_t max_cubes, Budget& work) {
  if (!valid_truth_table(table) || table.inputs > 12) {
    return std::nullopt;
  }
  auto words = table.words;
  for (auto bits = 1U << table.inputs; bits < 64; bits *= 2) {
    words[0] |= words[0] << bits;
  }
  std::vector<uint64_t> covered(words.size());
  Cover_search search(max_cubes, work);
  search.words(words.data(), words.data(), std::max(table.inputs, 6U), covered.data());
  return search.failed ? std::nullopt : std::optional(std::move(search.cubes));
}

Xsignal build_factored(Xag& graph, std::span<const Cube> cover, std::span<const Id> leaves, const std::function<bool(Id)>& live) {
  return Factored(graph, leaves, live).build({cover.begin(), cover.end()});
}

}  // namespace livehd::xag
