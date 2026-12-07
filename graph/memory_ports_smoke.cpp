// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include <vector>

#include "gtest/gtest.h"
#include "memory_ports.hpp"

namespace gu = livehd::graph_util;

// Reads and writes are numbered in port order; a port the classifier calls
// absent (a gap) is neither, and read ordinal r's data comes out of driver pin
// writes + r.
TEST(MemoryPorts, AccessesNumberReadsAndWritesInPortOrder) {
  const std::vector<char> ports{'r', '-', 'w', 'r', 'w', '-'};
  const auto accesses = gu::memory_accesses(ports, [](char p) {
    return p == 'r' ? gu::Memory_access::read : p == 'w' ? gu::Memory_access::write : gu::Memory_access::absent;
  });
  EXPECT_EQ(accesses.reads, (std::vector<size_t>{0, 3}));
  EXPECT_EQ(accesses.writes, (std::vector<size_t>{2, 4}));
  EXPECT_EQ(gu::memory_read_output(2, 0), 2u);
  EXPECT_EQ(gu::memory_read_output(2, 1), 3u);
}

// Two reads by three writes: row 0 is bits 0..2, row 1 bits 3..5.
TEST(MemoryPorts, ForwardingRowReadsItsBitsAndPrefix) {
  const auto matrix = Dlop::create_integer(0b010'011);  // row 0 = {1, 1, 0}, row 1 = {0, 1, 0}
  const gu::Memory_forwarding_row row0(*matrix, 3, 0);
  const gu::Memory_forwarding_row row1(*matrix, 3, 1);
  EXPECT_TRUE(row0.selects(0));
  EXPECT_TRUE(row0.selects(1));
  EXPECT_FALSE(row0.selects(2));
  EXPECT_EQ(row0.prefix(), 2);
  EXPECT_FALSE(row1.selects(0));
  EXPECT_TRUE(row1.selects(1));
  EXPECT_EQ(row1.prefix(), std::nullopt) << "a row that is not a prefix of the writes";
  for (int w = 0; w < 3; ++w) {
    EXPECT_FALSE(row0.unknown(w));
    EXPECT_FALSE(row1.unknown(w));
  }
}

// An unknown (x) cell is reported by unknown(), cell by cell.
TEST(MemoryPorts, ForwardingRowReportsAnUnknownCell) {
  const auto matrix = Dlop::from_pyrope("0ub?1");  // bit 0 = 1, bit 1 = x
  const gu::Memory_forwarding_row one_row(*matrix, 2, 0);
  EXPECT_FALSE(one_row.unknown(0));
  EXPECT_TRUE(one_row.selects(0));
  EXPECT_TRUE(one_row.unknown(1));
  const gu::Memory_forwarding_row second_read(*matrix, 1, 1);  // one write: read 1 is bit 1
  EXPECT_TRUE(second_read.unknown(0));
}
