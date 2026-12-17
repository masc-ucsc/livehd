// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <gtest/gtest.h>

#include "synth/ware/identity.hpp"

namespace livehd::ware {
TEST(Ware_identity, Round_trip) {
  const auto name = instance_name("csa", 3, 17, 42);
  EXPECT_EQ(name, "_g_csa_r3_c17_42");
  for (const auto& path : {name, "_g_mult_0." + name, "top/u1/" + name, "\\" + name}) {
    const auto id = identify(path);
    ASSERT_TRUE(id) << path;
    EXPECT_EQ(id->role, "csa");
    EXPECT_EQ(id->row, 3U);
    EXPECT_EQ(id->column, 17U);
  }
}

TEST(Ware_identity, Rejects_other_names) {
  // The last is the instance of a whole block, not one of its cells.
  for (const auto* name : {"", "u1", "x_mem[3][1]", "_g_", "_g_csa_r3_c17", "_g_csa_r3_cx_4", "_g_csa_r3_c17_", "_g_mult_0", "_g_add_c1f00c12_3"}) {
    EXPECT_FALSE(identify(name)) << name;
  }
}
}  // namespace livehd::ware
