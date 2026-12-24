// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace livehd::xag {

// The admission bound on a truth table: its inputs.
inline constexpr uint32_t max_logical_inputs = 16;

// The table's bit i is f(x), with x[j] = (i >> j) & 1.
struct Truth_table {
  uint32_t inputs = 0;
  std::vector<uint64_t> words;
  explicit Truth_table(uint32_t n = 0, bool value = false);
  bool get(uint32_t assignment) const;
  void set(uint32_t assignment, bool value);
  Truth_table complement() const;
  bool operator==(const Truth_table&) const = default;
};

bool valid_truth_table(const Truth_table& table);

// Word `word` of the table whose value is the input `input`.
constexpr uint64_t input_word(uint32_t input, size_t word) {
  constexpr std::array<uint64_t, 6> low{0xAAAAAAAAAAAAAAAAULL, 0xCCCCCCCCCCCCCCCCULL, 0xF0F0F0F0F0F0F0F0ULL,
                                        0xFF00FF00FF00FF00ULL, 0xFFFF0000FFFF0000ULL, 0xFFFFFFFF00000000ULL};
  if (input < low.size()) {
    return low[input];
  }
  return ((word >> (input - low.size())) & 1U) != 0 ? ~uint64_t{0} : 0;
}

}  // namespace livehd::xag
