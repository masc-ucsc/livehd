// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "cell.hpp"

#include "gtest/gtest.h"

TEST(Cell, InitialPinIsScopedToCellType) {
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Memory, "initial"), 11);
  EXPECT_EQ(Ntype::get_sink_name(Ntype_op::Memory, 11), "initial");
  for (auto op : {Ntype_op::Flop, Ntype_op::Latch}) {
    EXPECT_EQ(Ntype::get_sink_pid(op, "initial"), 1);
    EXPECT_EQ(Ntype::get_sink_name(op, 1), "initial");
  }
  // A fluid flop (fflop.v) has no payload reset value.
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Fflop, "initial"), hhds::Port_invalid);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Memory, "init"), hhds::Port_invalid);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::And, "initial"), hhds::Port_invalid);
}

// One fluid flop (graph/fflop.hpp): the a..f names sit at pid = letter - 'a'
// (get_sink_pid's fast path), and the cell has three named drivers.
TEST(Cell, FflopPins) {
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Fflop, "valid"), 0);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Fflop, "clock_pin"), 2);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Fflop, "din"), 3);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Fflop, "flush"), 5);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Fflop, "stop"), 6);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Fflop, "reset_pin"), 7);
  EXPECT_TRUE(Ntype::has_multiple_driver_pins(Ntype_op::Fflop));
  EXPECT_FALSE(Ntype::has_multiple_driver_pins(Ntype_op::Flop));
}

TEST(Cell, SameLeadingCharacterUsesCellTypeLookup) {
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Flop, "posclk"), 6);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Flop, "pipe_min"), 8);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Flop, "pipe_max"), 9);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Memory, "posclk"), 6);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Memory, "pipe_min"), hhds::Port_invalid);
  EXPECT_EQ(Ntype::get_sink_pid(Ntype_op::Latch, "pipe_max"), hhds::Port_invalid);
}
