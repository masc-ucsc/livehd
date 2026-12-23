// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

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

}  // namespace livehd::xag
