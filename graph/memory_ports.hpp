// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "cell.hpp"
#include "hlop/dlop.hpp"

namespace livehd::graph_util {

enum class Memory_access { absent, read, write };

struct Memory_accesses {
  std::vector<size_t> reads, writes;
};

// The per-matrix read and write ordinals are independent of the physical
// blocks used to encode accesses. A clock-only or unused block has neither.
template <class Ports, class Classify>
Memory_accesses memory_accesses(const Ports& ports, Classify classify) {
  Memory_accesses order;
  for (size_t i = 0; i < ports.size(); ++i) {
    switch (classify(ports[i])) {
      case Memory_access::read  : order.reads.push_back(i); break;
      case Memory_access::write : order.writes.push_back(i); break;
      case Memory_access::absent: break;
    }
  }
  return order;
}

// Memory outputs follow the write slots even when read and write accesses
// are interleaved in the cell's input blocks.
constexpr hhds::Port_id memory_read_output(int writes, int read_ordinal) { return static_cast<hhds::Port_id>(writes + read_ordinal); }

// One read's row of a (read x write) matrix, `fwd` or `undef`: the cell for
// read ordinal r and write ordinal w is bit r * writes + w.
class Memory_forwarding_row {
public:
  Memory_forwarding_row(const Dlop& matrix, int writes, int read_ordinal) : matrix_(matrix), first_(read_ordinal * writes), writes_(writes) {}

  bool selects(int write_ordinal) const { return matrix_.bit_test(first_ + write_ordinal); }

  // The cell is unknown (x): not a policy, so a caller that needs one refuses it.
  bool unknown(int write_ordinal) const { return matrix_.unknown_bit_test(first_ + write_ordinal); }

  std::optional<int> prefix() const {
    int count = 0;
    while (count < writes_ && selects(count)) {
      ++count;
    }
    for (int i = count; i < writes_; ++i) {
      if (selects(i)) {
        return std::nullopt;
      }
    }
    return count;
  }

private:
  const Dlop& matrix_;
  int first_;
  int writes_;
};

}  // namespace livehd::graph_util
