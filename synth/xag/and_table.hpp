// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace livehd::xag {

// Every function of four inputs, and the cheapest ways to split each one into two smaller ones. Bit x of a function is
// its value for the input assignment x. Complements are free: a function and its complement have one entry, the one that
// is 0 for the assignment 0. An AND costs one gate and an XOR the three ANDs that build it.
class And_table {
public:
  static constexpr std::array<uint16_t, 4> variable{0xAAAA, 0xCCCC, 0xF0F0, 0xFF00};
  static constexpr uint16_t normal(uint16_t f) { return (f & 1U) != 0 ? static_cast<uint16_t>(~f) : f; }

  // The function, or its complement, is `a & b`, or `a ^ b` of two normal functions.
  struct Split {
    uint16_t a = 0, b = 0;
    bool exclusive = false;
    [[nodiscard]] uint16_t value() const { return exclusive ? a ^ b : a & b; }
    bool operator==(const Split&) const = default;
  };
  static constexpr uint32_t max_splits = 8;

  // Built on the first call and shared.
  static const And_table& get();
  // The gates of the smallest tree over the inputs. 0: a constant or one input.
  [[nodiscard]] uint32_t cost(uint16_t f) const { return cost_[row(normal(f))]; }
  // Splits of the normal function `f`, the ones of its smallest trees first and then those of one more gate. Both parts
  // cost less than `f`. None for a constant or an input.
  [[nodiscard]] std::span<const Split> splits(uint16_t f) const { return {&splits_[row(f) * max_splits], count_[row(f)]}; }

private:
  static constexpr size_t functions = 1U << 15U;
  static constexpr size_t row(uint16_t normal_function) { return static_cast<size_t>(normal_function) >> 1U; }
  And_table();
  std::vector<uint8_t> cost_, count_;
  std::vector<Split> splits_;
};

}  // namespace livehd::xag
