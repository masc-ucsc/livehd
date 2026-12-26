// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "bus_name.hpp"

#include "gtest/gtest.h"

namespace bn = livehd::bus_name;

TEST(Bus_name, MintsVerilogStyle) {
  EXPECT_EQ(bn::bit("id_q", 3), "id_q[3]");
  EXPECT_EQ(bn::bit("a.b.q", 0), "a.b.q[0]");  // hierarchy separator unchanged
  EXPECT_EQ(bn::entry("mem", 12), "mem[12]");
  EXPECT_EQ(bn::entry_bit("mem", 2, 7), "mem[2][7]");  // outermost dimension first
  EXPECT_EQ(bn::bit("x[2]", 5), "x[2][5]");            // an already-bracketed base gains a dimension
}

TEST(Bus_name, ParseRoundTrip) {
  for (int64_t i : {0, 1, 9, 10, 15, 123456789}) {
    auto name = bn::bit("rr_state_internal.last_grant", i);
    auto p = bn::parse_bus_piece(name);
    ASSERT_TRUE(p.has_value()) << name;
    EXPECT_EQ(p->base, "rr_state_internal.last_grant");
    EXPECT_EQ(p->index, i);
    EXPECT_TRUE(p->suffix.empty());
  }
  // A Piece views its input: keep the minted name alive while it is used.
  const auto entry = bn::entry_bit("m", 3, 4);
  auto p = bn::parse_bus_piece(entry);
  ASSERT_TRUE(p.has_value());
  EXPECT_EQ(p->base, "m[3]");
  EXPECT_EQ(p->index, 4);
  auto q = bn::parse_bus_piece(p->base);
  ASSERT_TRUE(q.has_value());
  EXPECT_EQ(q->base, "m");
  EXPECT_EQ(q->index, 3);
}

TEST(Bus_name, DeclaredRegisterBounds) {
  for (const int32_t lsb : {1'000'000'000, -INT32_MAX}) {
    for (int i = 0; i < 8; ++i) {
      const auto name = bn::bit("q", bn::declared_index(lsb, i)) + ".IQ";
      const auto piece = bn::parse_register_piece(name, true);
      ASSERT_TRUE(piece) << name;
      EXPECT_EQ(bn::ordinal_of(lsb, piece->index), i);
    }
  }
  EXPECT_FALSE(bn::parse_register_piece("q[2147483648]"));
  EXPECT_FALSE(bn::parse_register_piece("q[0100000000]"));
}

TEST(Bus_name, ModelSuffix) {
  // A Liberty cell model inlined under the per-bit instance: `x[3].flop_16`.
  EXPECT_FALSE(bn::parse_bus_piece("x[3].flop_16").has_value());
  auto p = bn::parse_bus_piece("top.x[3].flop_16", true);
  ASSERT_TRUE(p.has_value());
  EXPECT_EQ(p->base, "top.x");
  EXPECT_EQ(p->index, 3);
  EXPECT_EQ(p->suffix, "flop_16");
  auto iq = bn::parse_bus_piece("x[0].IQ", true);
  ASSERT_TRUE(iq.has_value());
  EXPECT_EQ(iq->suffix, "IQ");
  // Only ONE trailing segment, directly after the index.
  EXPECT_FALSE(bn::parse_bus_piece("x[3].u.flop_16", true).has_value());
  EXPECT_FALSE(bn::parse_bus_piece("x[3]_flop_16", true).has_value());
  EXPECT_FALSE(bn::parse_bus_piece("x[3].", true).has_value());
}

TEST(Bus_name, CellStateOwner) {
  EXPECT_EQ(bn::cell_state_owner("u.pop_valid.flop_16").value_or("-"), "u.pop_valid");
  EXPECT_EQ(bn::cell_state_owner("pop_valid_cgen1.flop_16").value_or("-"), "pop_valid");  // cgen uniquifier undone
  EXPECT_EQ(bn::cell_state_owner("u.z__inst.IQ").value_or("-"), "u.z");                   // placement's rename undone
  EXPECT_EQ(bn::cell_state_owner("z__inst").value_or("-"), "z");
  EXPECT_EQ(bn::cell_state_owner("q.IQ").value_or("-"), "q");
  EXPECT_EQ(bn::cell_state_owner("x_cgen.IQ").value_or("-"), "x_cgen");  // no digits: a real name
  EXPECT_FALSE(bn::cell_state_owner("q").has_value());
  EXPECT_FALSE(bn::cell_state_owner("q.").has_value());
  EXPECT_FALSE(bn::cell_state_owner("x.y[3]").has_value());  // a bus piece is parse_bus_piece's
}

TEST(Bus_name, MemoryStorage) {
  // cgen's wrapper storage and its inline packed register name the source memory.
  auto w = bn::parse_memory_storage("lane.__lhdmem_h6d656d_e.data");
  ASSERT_TRUE(w.has_value());
  EXPECT_EQ(w->prefix, "lane.");
  EXPECT_EQ(w->source, "mem");
  auto dotted = bn::parse_memory_storage("__lhdmem_h612e62_e_3_data");  // `a.b`, uniquified instance
  ASSERT_TRUE(dotted.has_value());
  EXPECT_EQ(dotted->prefix, "");
  EXPECT_EQ(dotted->source, "a.b");
  EXPECT_EQ(bn::parse_memory_storage("x___lhdmem_h71_e_data", '_').value_or(bn::Memory_storage{}).source, "q");
  for (const char* s : {"mem", "__lhdmem_h6d656d_e", "__lhdmem_h6d656d_e.rd_dout_0", "__lhdmem_h6d6_e.data", "__lhdmem_hzz_e.data", "__lhdmem_h_e.data",
                        "__lhdmem_h6d_e_x_data", "__lhdmem_h6d_e.data[0]"}) {
    EXPECT_FALSE(bn::parse_memory_storage(s).has_value()) << s;
  }
}

TEST(Bus_name, MemoryInstance) {
  // A name below the wrapper is spelled with the source memory: the storage cells of a memory lowered to registers.
  EXPECT_EQ(bn::decode_memory_instance("lane.__lhdmem_h6d656d_e._mem[3][5]").value_or(""), "lane.mem._mem[3][5]");
  EXPECT_EQ(bn::decode_memory_instance("__lhdmem_h612e62_e_3._mem[0].flop_16").value_or(""), "a.b._mem[0].flop_16");
  EXPECT_EQ(bn::decode_memory_instance("x___lhdmem_h71_e__mem[1]", '_').value_or(""), "x_q__mem[1]");
  // The wrapper itself and its own state are parse_memory_storage's, and a broken encoding is no wrapper.
  for (const char* s :
       {"mem._mem[3]", "__lhdmem_h6d656d_e", "__lhdmem_h6d656d_e_data", "__lhdmem_h6d6_e._mem[0]", "__lhdmem_hzz_e._mem[0]", "__lhdmem_h6d_e."}) {
    EXPECT_FALSE(bn::decode_memory_instance(s).has_value()) << s;
  }
}

TEST(Bus_name, RejectsNonStandard) {
  for (const char* s : {"x", "x_3", "[3]", "x[]", "x[03]", "x[-1]", "x[3:0]", "x[a]", "x[3]y", "x[1234567890]", "x3]"}) {
    EXPECT_FALSE(bn::parse_bus_piece(s).has_value()) << s;
    EXPECT_FALSE(bn::parse_bus_piece(s, true).has_value()) << s;
  }
}

TEST(Bus_name, FlattenedSeparator) {
  // LEC's canonical key flattens '.' to '_': `a.x[3].flop_16` -> `a_x[3]_flop_16`.
  auto p = bn::parse_bus_piece("a_x[3]_flop_16", true, '_');
  ASSERT_TRUE(p.has_value());
  EXPECT_EQ(p->base, "a_x");
  EXPECT_EQ(p->index, 3);
  EXPECT_EQ(p->suffix, "flop_16");
  EXPECT_FALSE(bn::parse_bus_piece("a_x[3]_u.q", true, '_').has_value());
  EXPECT_FALSE(bn::parse_bus_piece("a_x[3]flop", true, '_').has_value());
}
