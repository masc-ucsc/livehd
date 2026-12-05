// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

// The character searches every Liberty scan is made of. A library is mostly
// quoted tables of numbers, so nearly every byte of it goes through "the next
// quote or backslash": these look at eight bytes at a time.
namespace livehd::liberty {

namespace text_scan_detail {
constexpr uint64_t kOnes = 0x0101010101010101ULL;
constexpr uint64_t kHigh = 0x8080808080808080ULL;
// The high bit of every byte of `word` equal to `c`. Exact up to and including
// the lowest such byte (a borrow can only mark a byte above a real match).
constexpr uint64_t equal_bytes(uint64_t word, char c) {
  const uint64_t x = word ^ (kOnes * static_cast<unsigned char>(c));
  return (x - kOnes) & ~x & kHigh;
}
}  // namespace text_scan_detail

// The first of the characters `Cs` at or after `from`, npos when there is none.
template <char... Cs>
inline size_t find_any(std::string_view text, size_t from) {
  const char* const data = text.data();
  const size_t      size = text.size();
  size_t            at   = from;
  if constexpr (std::endian::native == std::endian::little) {
    for (; at + 8 <= size; at += 8) {
      uint64_t word;
      std::memcpy(&word, data + at, 8);
      if (const uint64_t hit = (text_scan_detail::equal_bytes(word, Cs) | ...); hit != 0) {
        return at + (static_cast<size_t>(std::countr_zero(hit)) >> 3U);
      }
    }
  }
  for (; at < size; ++at) {
    if (const char c = data[at]; ((c == Cs) || ...)) {
      return at;
    }
  }
  return std::string_view::npos;
}

}  // namespace livehd::liberty
