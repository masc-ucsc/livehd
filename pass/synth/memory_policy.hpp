// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "memory_module.hpp"

namespace livehd::synth {

// What the enclosing module's Memory says; absent fields keep the values of a plain 1R1W array.
struct Sram_shape {
  uint64_t bits = 0, size = 0, wensize = 1;
  std::vector<bool> read_sync;  // per read port, in port order
  int writes = 0;
  bool gateable_clock = true;
  bool contents = false;  // powers on to something other than zero
  std::string refuse;     // why the memory has no macro realization
};

Sram_shape sram_shape(const hhds::Node_class& memory, bool drop_contents = false);

// Read-only decision shared by the synthesis partition and the memory lowering pass.
struct Memory_decision {
  uint64_t bits = 0, size = 0, ports = 0, wr_clocks = 0;
  bool inline_array = false;
  Memory_fold mode = Memory_fold::Auto;
  bool map = false;  // lowered to flops
  bool oversized = false;
  std::string reason;

  [[nodiscard]] bool macro() const { return !map && !inline_array; }
};

[[nodiscard]] Memory_decision memory_decision(const hhds::Node_class& mem, Memory_fold pass_mode, uint64_t max_bits, bool drop_init);
}  // namespace livehd::synth
