// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace livehd::sim {
using Native_function = void (*)(uint64_t*, void**);

// The native word image uses narrow byte-aligned lanes or whole-word lanes.
// Small arrays can share one packed integer even when a lane is not byte-aligned.
struct Native_array_layout {
  uint32_t bits;
  uint64_t entries;
  uint32_t storage_bits;
  bool packed;

  constexpr Native_array_layout(uint32_t width, uint64_t depth)
      : bits(std::max(width, 1U))
      , entries(std::max<uint64_t>(depth, 1))
      , storage_bits(bits <= 8    ? 8
                     : bits <= 16 ? 16
                     : bits <= 32 ? 32
                                  : ((bits + 63) / 64) * 64)
      , packed(storage_bits != bits && entries <= 128 / bits) {}

  constexpr uint32_t stride_bits() const { return packed ? bits : storage_bits; }
  constexpr uint64_t bit_offset(uint64_t entry) const { return entry * stride_bits(); }
  constexpr size_t words() const { return (bit_offset(entries) + 63) / 64; }
};

// The version of the rule above. `sim::write_dut` records it, and each memory's layout computed by
// the rule, in <stem>.dut.json, and a checkpoint's meta.json records it too (sim/formats/dut.md,
// sim/formats/ckpt.md); readers take the layout from there and refuse a version they do not know.
// Any change to Native_array_layout must bump it.
inline constexpr uint64_t native_layout_version = 1;

// Native, same-target object ABI. Only the descriptor is exported. Its entry
// function and sparse initialization table have object-local linkage. Mutable
// storage is allocated by the runtime per instance, never in process globals.
inline constexpr uint64_t native_state_abi = 1;
struct Native_initial_word {
  uint64_t word;
  uint64_t value;
};
struct Native_state_image {
  uint64_t abi;
  uint64_t words;
  uint64_t public_words;
  uint64_t initial_count;
  const Native_initial_word* initial;
  Native_function entry;
};
}  // namespace livehd::sim
