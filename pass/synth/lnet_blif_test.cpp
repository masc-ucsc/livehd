// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "lnet_blif.hpp"

#include <gtest/gtest.h>

#include <array>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using livehd::synth::Lnet;

TEST(LnetBlif, LatchesAreABoundaryAndNamesArePositions) {
  Lnet net;
  const auto latch = net.add_latch("state[0]", '0');
  const auto a = net.add_input("a b"), b = net.add_input({});
  const auto g = net.add_lut({a, b}, Lnet::kAnd2);
  const auto h = net.add_lut({g, net.latch(latch).q}, Lnet::kXor2);
  net.add_output(net.add_lut({h}, Lnet::kNot), "y");
  net.add_output(a, "z");
  net.set_latch_input(latch, g);
  std::ostringstream out;
  livehd::synth::write_blif(net, "block", out);
  EXPECT_EQ(out.str(),
            ".model block\n.inputs \\\ni0 \\\ni1 \\\nq0\n.outputs \\\no0 \\\no1 \\\nd0\n"
            ".names i0 i1 n4\n11 1\n"
            ".names n4 q0 n5\n10 1\n01 1\n"
            ".names n5 n6\n0 1\n"
            ".names n6 o0\n1 1\n.names i0 o1\n1 1\n.names n4 d0\n1 1\n.end\n");
}

TEST(LnetBlif, ConstantsAppearWhereSomethingReadsThem) {
  Lnet net;
  const auto one = net.add_constant(true);
  net.add_constant(false);
  net.add_output(one, "high");
  net.add_output(Lnet::kConst0, "low");
  std::ostringstream out;
  livehd::synth::write_blif(net, "ties", out);
  EXPECT_EQ(out.str(),
            ".model ties\n.inputs\n.outputs \\\no0 \\\no1\n"
            ".names n0\n.names n1\n1\n.names n1 o0\n1 1\n.names n0 o1\n1 1\n.end\n");
}

std::string text_of(const Lnet& net) {
  std::ostringstream out;
  livehd::synth::write_blif(net, "m", out);
  return out.str();
}
Lnet read(const std::string& text) {
  std::istringstream in(text);
  return livehd::synth::read_blif(in);
}

TEST(LnetBlif, ReadsWhatItWrites) {
  Lnet net;
  std::vector<livehd::synth::Lid> in;
  for (int i = 0; i < 8; ++i) {
    in.push_back(net.add_input({}));
  }
  const auto one = net.add_constant(true);
  const std::array<uint64_t, 4> wide{0x0123456789ABCDEF, 0, ~uint64_t{0}, 0x8000000000000001};
  const auto a = net.add_lut({in[0], in[1], in[2]}, 0xE8), b = net.add_lut(in, wide), c = net.add_lut({a}, Lnet::kNot);
  for (const auto node : {a, b, c, in[7], one, Lnet::kConst0}) {
    net.add_output(node, {});
  }
  const auto copy = read(text_of(net));
  ASSERT_EQ(copy.inputs().size(), 8U);
  ASSERT_EQ(copy.outputs().size(), 6U);
  for (uint32_t x = 0; x < 256; ++x) {
    ASSERT_EQ(copy.eval(copy.outputs()[1].node, x), net.eval(b, x)) << x;
  }
  EXPECT_EQ(copy.outputs()[3].node, copy.inputs()[7].node);
  // Every constant is a node of its own in the file, so only the numbers of the nodes change.
  EXPECT_EQ(text_of(read(text_of(copy))), text_of(copy));

  Lnet latches;
  const auto k = latches.add_latch("r", '0');
  latches.set_latch_input(k, latches.add_lut({latches.latch(k).q, latches.add_input("i")}, Lnet::kXor2));
  const auto open = read(text_of(latches));
  EXPECT_EQ(open.inputs().size(), 2U);
  EXPECT_EQ(open.outputs().size(), 1U);
  EXPECT_TRUE(open.latches().empty());
}

TEST(LnetBlif, RefusesAnUnsetNextState) {
  Lnet net;
  net.add_latch("r", '0');
  EXPECT_THROW(text_of(net), std::runtime_error);
}

TEST(LnetBlif, RefusesOtherFiles) {
  const std::string head = ".model m\n.inputs a b\n.outputs y\n";
  EXPECT_NO_THROW(read(head + ".names a b y\n11 1\n.end\n"));
  EXPECT_NO_THROW(read(".model m\n.inputs a \\\nb\n.outputs y\n\n.names b y\n1 1\n.end\n"));
  for (const std::string bad : {
           ".names a b y\n11 1\n",                             // no .end
           ".end\n",                                           // y has no driver
           ".names a c y\n11 1\n.names a c\n1 1\n.end\n",      // c comes later
           ".names a y\n0 1\n.names b y\n1 1\n.end\n",         // two drivers
           ".names a b y\n1- 1\n.end\n",                       // a don't-care
           ".names a b y\n11 0\n.end\n",                       // where it is 0
           ".names a b y\n111 1\n.end\n",                      // too wide
           "11 1\n.names a y\n1 1\n.end\n",                    // a line of no table
           ".latch a y re b 0\n.end\n",                        // a register
           ".names a a a a a a a a a y\n111111111 1\n.end\n",  // nine inputs
       }) {
    EXPECT_THROW(read(head + bad), std::runtime_error) << bad;
  }
  EXPECT_THROW(read(""), std::runtime_error);
  EXPECT_THROW(read(".end\n"), std::runtime_error);
  EXPECT_THROW(read(".model m\n.end\n.model n\n.end\n"), std::runtime_error);
  EXPECT_THROW(read(".model m\n.end .latch\n"), std::runtime_error);
}

}  // namespace
