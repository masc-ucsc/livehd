// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "and_table.hpp"

#include <algorithm>
#include <initializer_list>
#include <utility>

namespace livehd::xag {
namespace {

// An order of the inputs and a complement of some of them. The functions that these turns make of one function are its
// class: only one member of a class is searched.
class Turns {
public:
  static constexpr size_t size = 24 * 16;
  Turns() {
    std::array<std::array<uint32_t, 4>, 24> orders{};
    std::array<uint32_t, 4> order{0, 1, 2, 3};
    for (auto& entry : orders) {
      entry = order;
      std::next_permutation(order.begin(), order.end());
    }
    const auto moved = [](const std::array<uint32_t, 4>& by, uint32_t x) {
      uint32_t y = 0;
      for (uint32_t i = 0; i < 4; ++i) {
        y |= ((x >> by[i]) & 1U) << i;
      }
      return y;
    };
    for (size_t t = 0; t < size; ++t) {
      const auto& by = orders[t / 16];
      const auto flip = static_cast<uint32_t>(t % 16);
      for (uint32_t x = 0; x < 16; ++x) {
        // Bit `moved ^ flip` of a function becomes bit x of the turned one.
        const auto from = moved(by, x) ^ flip;
        for (uint32_t half = 0; half < 16; ++half) {
          if (((half >> (from % 4)) & 1U) != 0) {
            parts_[t][from / 4][half] |= static_cast<uint16_t>(1U << x);
          }
        }
      }
      std::array<uint32_t, 4> back{};
      for (uint32_t i = 0; i < 4; ++i) {
        back[by[i]] = i;
      }
      const auto undo = static_cast<size_t>(std::ranges::find(orders, back) - orders.begin());
      inverse_[t] = 16 * undo + moved(back, flip);
    }
  }
  [[nodiscard]] uint16_t turn(size_t t, uint16_t f) const {
    const auto& p = parts_[t];
    return p[0][f & 15U] | p[1][(f >> 4U) & 15U] | p[2][(f >> 8U) & 15U] | p[3][f >> 12U];
  }
  [[nodiscard]] size_t inverse(size_t t) const { return inverse_[t]; }

private:
  std::array<std::array<std::array<uint16_t, 16>, 4>, size> parts_{};
  std::array<size_t, size> inverse_{};
};

}  // namespace

const And_table& And_table::get() {
  static const And_table table;
  return table;
}

And_table::And_table() : cost_(functions, 255), count_(functions), splits_(functions * max_splits) {
  const Turns turns;
  // By cost: the first function found of each class, and all functions.
  std::array<std::vector<uint16_t>, 16> classes, members;
  std::vector<uint16_t> origin(functions), by(functions);  // the class of a function and the turn that leads to it
  size_t known = 0;
  const auto add = [&](uint16_t f, uint32_t cost) {
    f = normal(f);
    if (cost_[row(f)] != 255) {
      return;
    }
    classes[cost].push_back(f);
    for (size_t t = 0; t < Turns::size; ++t) {
      const auto g = normal(turns.turn(t, f));
      if (auto& c = cost_[row(g)]; c == 255) {
        c = static_cast<uint8_t>(cost);
        origin[row(g)] = f;
        by[row(g)] = static_cast<uint16_t>(t);
        members[cost].push_back(g);
        ++known;
      }
    }
  };
  add(0, 0);
  members[0].clear();  // a constant is no part of a split
  classes[0].clear();
  add(variable[0], 0);
  // One part of a split can be the function that stands for its class, because a turn moves both parts alike.
  const auto pairs = [&](uint32_t cost, uint32_t gate, auto&& each) {
    for (uint32_t i = 0; 2 * i + gate <= cost; ++i) {
      for (const auto a : classes[i]) {
        for (const auto b : members[cost - gate - i]) {
          if (a != b) {
            each(a, b);
          }
        }
      }
    }
  };
  constexpr auto low = [](uint16_t f) { return static_cast<uint16_t>(~f); };
  uint32_t last = 0;
  while (known < functions) {
    ++last;
    pairs(last, 1, [&](uint16_t a, uint16_t b) {
      for (const auto f : {a & b, a & low(b), low(a) & b, low(a) & low(b)}) {
        add(static_cast<uint16_t>(f), last);
      }
    });
    pairs(last, 3, [&](uint16_t a, uint16_t b) { add(a ^ b, last); });
  }
  const auto turned = [&](Split split, size_t t) {
    split.a = turns.turn(t, split.a);
    split.b = turns.turn(t, split.b);
    if (split.exclusive) {
      split.a = normal(split.a);
      split.b = normal(split.b);
    }
    if (split.b < split.a) {
      std::swap(split.a, split.b);
    }
    return split;
  };
  // The turns that leave the function of a class as it is. They lead from one split of it to others: each input of an
  // AND of four can be the last one.
  std::vector<std::vector<size_t>> symmetries(functions);
  for (const auto& same_cost : classes) {
    for (const auto f : same_cost) {
      for (size_t t = 0; t < Turns::size; ++t) {
        if (normal(turns.turn(t, f)) == f) {
          symmetries[row(f)].push_back(t);
        }
      }
    }
  }
  const auto keep = [&](const Split& split, uint32_t cost) {
    const auto f = normal(split.value());
    const auto at = row(f);
    const uint32_t least = cost_[at];
    if (f == 0 || (cost != least && cost != least + 1) || cost_[row(normal(split.a))] >= least || cost_[row(normal(split.b))] >= least) {
      return;
    }
    const auto to = row(origin[at]);
    auto* const first = &splits_[to * max_splits];
    auto& count = count_[to];
    if (count == max_splits) {
      return;
    }
    const auto one = turned(split, turns.inverse(by[at]));
    if (std::find(first, first + count, one) != first + count) {
      return;
    }
    for (const auto t : symmetries[to]) {
      const auto other = turned(one, t);
      if (count < max_splits && std::find(first, first + count, other) == first + count) {
        first[count++] = other;
      }
    }
  };
  for (uint32_t cost = 1; cost <= last + 1; ++cost) {
    pairs(cost, 1, [&](uint16_t a, uint16_t b) {
      for (const auto& [x, y] : {
               std::pair{     a,      b},
               {     a, low(b)},
               {low(a),      b},
               {low(a), low(b)}
      }) {
        keep({x, y, false}, cost);
      }
    });
    if (cost >= 3) {
      pairs(cost, 3, [&](uint16_t a, uint16_t b) { keep({a, b, true}, cost); });
    }
  }
  for (size_t at = 1; at < functions; ++at) {
    const auto f = static_cast<uint16_t>(at << 1U);
    if (origin[at] == f) {
      continue;
    }
    const auto from = row(origin[at]);
    count_[at] = count_[from];
    for (uint32_t i = 0; i < count_[at]; ++i) {
      splits_[at * max_splits + i] = turned(splits_[from * max_splits + i], by[at]);
    }
  }
}

}  // namespace livehd::xag
