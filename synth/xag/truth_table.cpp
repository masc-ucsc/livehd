// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "truth_table.hpp"

#include <stdexcept>

namespace livehd::xag {

Truth_table::Truth_table(uint32_t n, bool value) : inputs(n) {
  if (n > max_logical_inputs) {
    throw std::invalid_argument("truth table exceeds the supported 16 inputs");
  }
  const uint32_t bits = uint32_t{1} << n;
  words.assign((bits + 63) / 64, value ? ~uint64_t{0} : 0);
  if (value && bits < 64) {
    words.back() &= (uint64_t{1} << bits) - 1;
  }
}

bool Truth_table::get(uint32_t x) const { return ((words.at(x / 64) >> (x % 64)) & 1) != 0; }

void Truth_table::set(uint32_t x, bool value) {
  auto& w = words.at(x / 64);
  const auto mask = uint64_t{1} << (x % 64);
  w = value ? w | mask : w & ~mask;
}

Truth_table Truth_table::complement() const {
  Truth_table result(inputs, true);
  for (size_t i = 0; i < words.size(); ++i) {
    result.words[i] ^= words[i];
  }
  return result;
}

bool valid_truth_table(const Truth_table& t) {
  if (t.inputs > max_logical_inputs || t.words.size() != ((1U << t.inputs) + 63) / 64) {
    return false;
  }
  const auto bits = 1U << t.inputs;
  return bits >= 64 || (t.words[0] >> bits) == 0;
}

}  // namespace livehd::xag
