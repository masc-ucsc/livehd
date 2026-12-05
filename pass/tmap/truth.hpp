// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Truth tables of at most six variables in one word: bit x is f(x), variable i
// is bit i of x, and a function of fewer variables is replicated to 64 bits (it
// does not depend on the higher ones). The same convention as synth::Lnet and
// synth::Cell_type.
#include <array>
#include <cstdint>

namespace livehd::tmap {

inline constexpr unsigned kMaxLeaves = 6;

inline constexpr std::array<uint64_t, 6> kVar = {0xAAAAAAAAAAAAAAAAULL,
                                                 0xCCCCCCCCCCCCCCCCULL,
                                                 0xF0F0F0F0F0F0F0F0ULL,
                                                 0xFF00FF00FF00FF00ULL,
                                                 0xFFFF0000FFFF0000ULL,
                                                 0xFFFFFFFF00000000ULL};

// f with variable i complemented.
[[nodiscard]] constexpr uint64_t flip_var(uint64_t t, unsigned i) {
  const unsigned s = 1U << i;
  return ((t & kVar[i]) >> s) | ((t & ~kVar[i]) << s);
}

// f with variables i < j exchanged.
[[nodiscard]] constexpr uint64_t swap_vars(uint64_t t, unsigned i, unsigned j) {
  const uint64_t a = t & kVar[i] & ~kVar[j];  // x_i = 1, x_j = 0
  const uint64_t b = t & ~kVar[i] & kVar[j];  // x_i = 0, x_j = 1
  const unsigned s = (1U << j) - (1U << i);
  return (t & ~(kVar[i] ^ kVar[j])) | (a << s) | (b >> s);
}

[[nodiscard]] constexpr bool depends_on(uint64_t t, unsigned i) { return (((t >> (1U << i)) ^ t) & ~kVar[i]) != 0; }

// The low 2^k bits of t, repeated.
[[nodiscard]] constexpr uint64_t replicate(uint64_t t, unsigned k) {
  for (unsigned i = k; i < 6; ++i) {
    const unsigned w  = 1U << i;
    t                &= (uint64_t{1} << w) - 1;
    t                |= t << w;
  }
  return t;
}

}  // namespace livehd::tmap
