// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// The rules of the synthesis partition (color_synth.hpp), each on the smallest graph that shows it.

#include "color_synth.hpp"

#include <algorithm>
#include <initializer_list>
#include <map>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "color_common.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "node_util.hpp"

namespace {

namespace gu = livehd::graph_util;
using livehd::color::Color_opts;
using livehd::color::Color_synth;
using Pin = hhds::Pin_class;

// A graph under construction: every call returns the new node's output.
class Net {
public:
  explicit Net(const std::string& name) : io_(livehd::Hhds_graph_library::instance("lgdb_color_synth_" + name).create_io(name)) {}
  // Declare the ports before the first node.
  void input(const std::string& name, int bits) { inputs_.emplace_back(name, bits); }
  void outputs(int n) { n_out_ = n; }
  Pin in(const std::string& name) { return graph().get_input_pin(name); }
  void out(const Pin& p) { p.connect_sink(graph().get_output_pin("o" + std::to_string(next_out_++))); }

  hhds::Graph& graph() {
    if (!g_) {
      hhds::Port_id id = 1;
      for (const auto& [name, bits] : inputs_) {
        io_->add_input(name, id++);
      }
      for (int i = 0; i < n_out_; ++i) {
        io_->add_output("o" + std::to_string(i), id++);
      }
      g_ = io_->create_graph();
      for (const auto& [name, bits] : inputs_) {
        gu::set_ubits(g_->get_input_pin(name), bits);
      }
    }
    return *g_;
  }
  Pin node(Ntype_op op, int bits, std::initializer_list<std::pair<const char*, Pin>> in) {
    auto n = gu::create_typed_node(graph(), op);
    for (const auto& [sink, driver] : in) {
      driver.connect_sink(gu::setup_sink_by_name(n, sink));
    }
    auto p = n.create_driver_pin(0);
    gu::set_ubits(p, bits);
    return p;
  }
  Pin konst(int64_t v) { return gu::create_const(graph(), *Dlop::create_integer(v)); }
  Pin op2(Ntype_op op, int bits, const Pin& a, const Pin& b) {
    return node(op, bits,
                {
                    {"as", a},
                    {"as", b}
    });
  }
  Pin xor2(const Pin& a, const Pin& b, int bits = 8) { return op2(Ntype_op::Xor, bits, a, b); }
  Pin add(const Pin& a, const Pin& b, int bits) { return op2(Ntype_op::Sum, bits, a, b); }
  Pin mux(const Pin& sel, const Pin& a, const Pin& b, int bits) {
    auto n = gu::create_typed_node(graph(), Ntype_op::Mux);
    sel.connect_sink(n.create_sink_pin(0));
    a.connect_sink(n.create_sink_pin(1));
    b.connect_sink(n.create_sink_pin(2));
    auto p = n.create_driver_pin(0);
    gu::set_ubits(p, bits);
    return p;
  }
  Pin ram(const Pin& address, const Pin& data, const Pin& enable, int entries = 128) {
    auto n = gu::create_typed_node(graph(), Ntype_op::Memory);
    address.connect_sink(n.create_sink_pin(0));
    konst(16).connect_sink(n.create_sink_pin(1));
    data.connect_sink(n.create_sink_pin(3));
    enable.connect_sink(n.create_sink_pin(4));
    konst(entries).connect_sink(n.create_sink_pin(9));
    auto p = n.create_driver_pin(0);
    gu::set_ubits(p, 16);
    return p;
  }
  Pin flop(const Pin& din, int bits) {
    return node(Ntype_op::Flop, bits,
                {
                    {"din", din}
    });
  }
  // `n` distinct xor stages from `from`, each mixing in `with`.
  Pin chain(Pin from, const Pin& with, int n, int bits = 8) {
    for (int i = 0; i < n; ++i) {
      from = op2(i % 2 == 0 ? Ntype_op::Xor : Ntype_op::And, bits, from, with);
    }
    return from;
  }
  // These graphs are small, so each test but those of rule 6 keeps the small colors apart.
  void color(Color_opts opts = {}, uint64_t small_size = 0, uint64_t floor_size = 1024) {
    Color_synth(std::move(opts), {.small_size = small_size, .floor_size = floor_size}).label(&graph());
  }

private:
  std::shared_ptr<hhds::GraphIO> io_;
  std::shared_ptr<hhds::Graph> g_;
  std::vector<std::pair<std::string, int>> inputs_;
  int n_out_ = 1, next_out_ = 0;
};

int color_of(const Pin& p) { return gu::node_color_of(p.get_master_node()); }

}  // namespace

// Rule 1. A Sum over 12 bits is its own color and a narrower one is logic. The slice of the wall's output goes with it.
TEST(ColorSynth, WideAdderIsAWallWithItsSlices) {
  Net n("adder");
  n.input("a", 16);
  n.input("b", 16);
  n.outputs(2);
  const auto before = n.xor2(n.in("a"), n.in("b"), 16);
  const auto wide = n.add(before, n.in("b"), 13);
  auto slice = gu::create_get_mask(n.graph(), wide, 4, 8);
  auto low = slice.create_driver_pin(0);
  gu::set_ubits(low, 4);
  const auto after = n.xor2(low, n.in("a"), 4);
  n.out(after);
  const auto narrow = n.add(n.in("a"), n.in("b"), 12);
  const auto reader = n.xor2(narrow, n.in("b"), 12);
  n.out(reader);
  n.color();
  EXPECT_NE(color_of(wide), color_of(before));
  EXPECT_NE(color_of(wide), color_of(after));
  EXPECT_EQ(color_of(wide), color_of(low));
  EXPECT_EQ(color_of(narrow), color_of(reader));
}

// Arithmetic that only feeds other arithmetic stays with it: a multiply-accumulate is one color, two separate sums are not.
TEST(ColorSynth, ChainedArithmeticIsOneWall) {
  Net n("mac");
  n.input("a", 16);
  n.input("b", 16);
  n.input("c", 32);
  n.outputs(3);
  const auto product = n.op2(Ntype_op::Mult, 32, n.in("a"), n.in("b"));
  const auto sum = n.add(product, n.in("c"), 32);
  n.out(sum);
  const auto shared = n.add(n.in("a"), n.in("b"), 16);  // read by logic as well
  const auto next = n.add(shared, n.in("a"), 16);
  n.out(next);
  n.out(n.xor2(shared, n.in("b"), 16));
  n.color();
  EXPECT_EQ(color_of(product), color_of(sum));
  EXPECT_NE(color_of(shared), color_of(next));
}

// A product or sum too small to be a wall belongs to the wall it feeds when nothing else reads it.
TEST(ColorSynth, SmallArithmeticJoinsTheWallItFeeds) {
  Net n("blend");
  n.input("a", 4);
  n.input("b", 4);
  n.input("c", 4);
  n.input("d", 16);
  n.outputs(2);
  const auto inner = n.add(n.in("a"), n.in("c"), 5);
  const auto product = n.op2(Ntype_op::Mult, 9, inner, n.in("b"));
  const auto other = n.op2(Ntype_op::Mult, 8, n.in("a"), n.in("b"));
  const auto sum = n.add(n.add(product, other, 16), n.in("d"), 16);
  n.out(sum);
  n.out(n.xor2(other, n.in("c"), 8));
  n.color();
  EXPECT_EQ(color_of(product), color_of(sum));
  EXPECT_EQ(color_of(inner), color_of(product)) << "read by a product that is not a wall, but inside one";
  EXPECT_NE(color_of(other), color_of(sum)) << "read by other logic as well";
}

// A shift by `index * 8` picks a byte: a mux, colored with the logic around it. A shift by a free amount is a barrel.
TEST(ColorSynth, BarrelIsAWallAndWordSelectIsNot) {
  Net n("shift");
  n.input("d", 256);
  n.input("i", 5);
  n.input("s", 8);
  n.input("m", 16);
  n.outputs(2);
  const auto amount = n.node(Ntype_op::SHL, 8,
                             {
                                 {"a",  n.in("i")},
                                 {"b", n.konst(3)}
  });
  const auto word = n.node(Ntype_op::SRA, 256,
                           {
                               {"a", n.in("d")},
                               {"b",    amount}
  });
  const auto near_word = n.op2(Ntype_op::And, 256, word, n.in("m"));
  n.out(near_word);
  const auto barrel = n.node(Ntype_op::SRA, 256,
                             {
                                 {"a", n.in("d")},
                                 {"b", n.in("s")}
  });
  const auto near_barrel = n.op2(Ntype_op::And, 256, barrel, n.in("m"));
  n.out(near_barrel);
  n.color();
  EXPECT_EQ(color_of(word), color_of(near_word));
  EXPECT_NE(color_of(barrel), color_of(near_barrel));
}

// The memory owns the input cone even if its Liberty declaration has an asynchronous output.
TEST(ColorSynth, MemoryKeepsDataAndExcludesClock) {
  for (const bool liberty : {false, true}) {
    Net n(liberty ? "ram_liberty" : "ram_native");
    n.input("a", 8);
    auto& g = n.graph();
    const auto before = n.xor2(n.in("a"), n.konst(3));
    const auto clock = n.xor2(n.in("a"), n.konst(4), 1);
    auto ram = gu::create_typed_node(g, liberty ? Ntype_op::Sub : Ntype_op::Memory);
    if (liberty) {
      auto cell = livehd::Hhds_graph_library::instance("lgdb_color_synth_ram_liberty").create_io("opaque_ram");
      cell->add_input("A", 1);
      cell->add_input("CLK", 3);
      cell->add_output("Q", 2, false);
      ram.set_subnode(cell);
      ASSERT_FALSE(ram.is_loop_break());
    } else {
      n.konst(8).connect_sink(ram.create_sink_pin(1));
      n.konst(256).connect_sink(ram.create_sink_pin(9));
    }
    clock.connect_sink(ram.create_sink_pin(liberty ? 3 : 2));
    before.connect_sink(ram.create_sink_pin(liberty ? 1 : 0));
    const auto after = n.xor2(ram.create_driver_pin(liberty ? 2 : 0), n.konst(5));
    n.out(after);
    Color_opts opts;
    opts.memory_cells["opaque_ram"].insert("CLK");
    n.color(opts);
    EXPECT_EQ(color_of(before), gu::node_color_of(ram)) << liberty;
    EXPECT_NE(color_of(clock), gu::node_color_of(ram)) << liberty;
    EXPECT_NE(gu::node_color_of(ram), color_of(after)) << liberty;
    EXPECT_NE(color_of(before), color_of(after)) << liberty;
  }
}

// A combinational memory path includes its launch state and every input function,
// even across a wide adder and a mux. A sampled result starts a different path.
TEST(ColorSynth, MemoryInputConesStopAtRegisters) {
  Net n("memory_path");
  n.input("a", 16);
  n.input("b", 16);
  n.input("sel", 1);
  const auto launch = n.flop(n.in("a"), 16);
  const auto address = n.add(launch, n.in("b"), 16);
  const auto data = n.xor2(launch, n.in("b"), 16);
  const auto enable = n.xor2(n.in("sel"), n.konst(1), 1);
  const auto first = n.ram(address, data, enable);
  const auto select = n.mux(n.in("sel"), first, n.in("a"), 16);
  const auto second = n.ram(n.in("b"), select, n.in("sel"));
  const auto q = n.flop(second, 16);
  const auto third = n.ram(n.in("a"), q, n.in("sel"));
  n.out(third);
  n.color();
  for (const auto& p : {launch, address, data, enable, select, second}) {
    EXPECT_EQ(color_of(p), color_of(first));
  }
  EXPECT_NE(color_of(first), color_of(third));
  EXPECT_EQ(color_of(q), color_of(third));
}

TEST(ColorSynth, SmallMemoryDoesNotJoinItsReaderOrWriter) {
  Net n("small_memory");
  n.input("a", 16);
  const auto data = n.chain(n.in("a"), n.konst(3), 4, 16);
  const auto fifo = n.ram(n.in("a"), data, n.konst(1), 64);
  const auto logic = n.xor2(fifo, n.in("a"), 16);
  const auto bank = n.ram(n.in("a"), logic, n.konst(1), 65);
  n.out(bank);
  n.color();
  EXPECT_NE(color_of(data), color_of(fifo));
  EXPECT_NE(color_of(fifo), color_of(bank));
  EXPECT_EQ(color_of(logic), color_of(bank));
  EXPECT_NE(color_of(data), color_of(bank));
}

TEST(ColorSynth, MemoryOverlapKeepsOnlyTheMostlySharedReader) {
  for (const bool mostly_shared : {true, false}) {
    Net n(mostly_shared ? "bank_shared" : "bank_independent");
    n.input("a", 16);
    n.input("b", 16);
    n.input("c", 16);
    n.outputs(2);
    // Each pin shares less than half of either cone. Only their combined
    // contribution can account for a majority of the other reader.
    const auto left = n.chain(n.in("a"), n.in("b"), 4, 16);
    const auto right = n.chain(n.in("b"), n.in("c"), 4, 16);
    const auto address = n.chain(left, n.in("c"), 8, 16);
    const auto data = n.chain(right, n.in("a"), 8, 16);
    const auto bank = n.ram(address, data, n.konst(1));
    const auto other = n.chain(n.xor2(left, right, 16), n.in("c"), mostly_shared ? 2 : 12, 16);
    n.out(bank);
    n.out(other);
    n.color();
    EXPECT_EQ(color_of(left), color_of(bank));
    EXPECT_EQ(color_of(right), color_of(bank));
    EXPECT_EQ(color_of(other) == color_of(bank), mostly_shared);
  }
}

TEST(ColorSynth, MemoryPolicyMatchesLowering) {
  Net n("memory_threshold");
  n.input("a", 16);
  const auto mem = n.ram(n.in("a"), n.in("a"), n.konst(1), 128).get_master_node();
  using livehd::synth::Memory_fold;
  Color_opts opts;
  EXPECT_TRUE(opts.macro(mem));
  opts.memory_max_bits = 2048;
  EXPECT_FALSE(opts.macro(mem));
  opts.memory_mode = Memory_fold::SramFit;
  EXPECT_TRUE(opts.macro(mem));
  opts.memory_mode = Memory_fold::Always;
  EXPECT_FALSE(opts.macro(mem));
  opts.memory_mode = Memory_fold::Never;
  EXPECT_TRUE(opts.macro(mem));
  opts.memory_mode = Memory_fold::SramFit;
  n.in("a").connect_sink(mem.create_sink_pin(Ntype::Memory_port_stride));
  EXPECT_TRUE(opts.macro(mem));
  n.in("a").connect_sink(mem.create_sink_pin(2 * Ntype::Memory_port_stride));
  EXPECT_FALSE(opts.macro(mem));
}

// Rules 2 and 3. A register goes with its data cone, and cones that share no logic never join, even one next to the other.
TEST(ColorSynth, RegistersFollowTheirDataAndDisjointConesStayApart) {
  Net n("cones");
  n.input("a", 8);
  n.input("b", 8);
  n.outputs(2);
  const auto d0 = n.chain(n.in("a"), n.konst(1), 3);
  const auto q0 = n.flop(d0, 8);
  const auto d1 = n.chain(n.in("b"), n.konst(2), 3);
  const auto q1 = n.flop(d1, 8);
  n.out(q0);
  n.out(q1);
  n.color();
  EXPECT_EQ(color_of(d0), color_of(q0));
  EXPECT_EQ(color_of(d1), color_of(q1));
  EXPECT_NE(color_of(q0), color_of(q1));
}

// Logic that only clock or reset pins observe is never a reason to join two data cones, and never splits the one it reads.
TEST(ColorSynth, ClockAndResetLogicStaysApart) {
  for (const std::string pin : {"reset_pin", "clock_pin"}) {
    Net n("control_" + pin);
    n.input("a", 8);
    n.input("b", 8);
    n.input("r", 1);
    n.outputs(2);
    // One reset expression that outweighs both data cones, and reads a value in the middle of the first one.
    const auto early = n.chain(n.in("a"), n.konst(1), 3);
    const auto d0 = n.chain(early, n.konst(7), 3);
    const auto d1 = n.chain(n.in("b"), n.konst(2), 3);
    const auto control = n.chain(n.chain(early, n.in("r"), 12), n.in("r"), 2, 1);
    const auto q0 = n.node(Ntype_op::Flop, 8,
                           {
                               {      "din",      d0},
                               {pin.c_str(), control}
    });
    const auto q1 = n.node(Ntype_op::Flop, 8,
                           {
                               {      "din",      d1},
                               {pin.c_str(), control}
    });
    n.out(q0);
    n.out(q1);
    n.color();
    EXPECT_EQ(color_of(d0), color_of(q0)) << pin;
    EXPECT_EQ(color_of(early), color_of(d0)) << pin;
    EXPECT_EQ(color_of(d1), color_of(q1)) << pin;
    EXPECT_NE(color_of(q0), color_of(q1)) << pin;
    EXPECT_NE(color_of(control), color_of(q0)) << pin;
    EXPECT_NE(color_of(control), color_of(q1)) << pin;
  }
}

// A reset that one register reads is still apart from its data. Wiring alone is not logic: it makes no color.
TEST(ColorSynth, APrivateResetIsApartUnlessItIsWiring) {
  Net n("private_reset");
  n.input("a", 8);
  n.input("r", 8);
  n.outputs(2);
  const auto d0 = n.chain(n.in("a"), n.konst(1), 3), d1 = n.chain(n.in("a"), n.konst(2), 3);
  const auto logic = n.op2(Ntype_op::And, 1, n.in("r"), n.in("a"));
  const auto wire = n.node(Ntype_op::Get_mask, 1,
                           {
                               { "a",  n.in("r")},
                               {"lo", n.konst(2)},
                               {"hi", n.konst(3)}
  });
  const auto q0 = n.node(Ntype_op::Flop, 8,
                         {
                             {      "din",    d0},
                             {"reset_pin", logic}
  });
  const auto q1 = n.node(Ntype_op::Flop, 8,
                         {
                             {      "din",   d1},
                             {"reset_pin", wire}
  });
  n.out(q0);
  n.out(q1);
  n.color();
  EXPECT_NE(color_of(logic), color_of(q0));
  EXPECT_EQ(color_of(wire), color_of(q1));
}

// A reset that data reads too is a boundary: two cones with a term of the same reset do not join over its logic.
TEST(ColorSynth, AResetReadAsDataJoinsNothing) {
  Net n("mixed_reset");
  n.input("a", 1);
  n.input("b", 1);
  n.input("r", 1);
  n.outputs(3);
  const auto reset = n.chain(n.in("r"), n.in("a"), 12, 1);
  const auto d0 = n.xor2(n.xor2(n.in("a"), reset, 1), n.in("b"), 1);
  const auto d1 = n.op2(Ntype_op::And, 1, n.op2(Ntype_op::Or, 1, n.in("b"), reset), n.in("a"));
  const auto q0 = n.node(Ntype_op::Flop, 1,
                         {
                             {"din", d0}
  });
  const auto q1 = n.node(Ntype_op::Flop, 1,
                         {
                             {"din", d1}
  });
  const auto q2 = n.node(Ntype_op::Flop, 1,
                         {
                             {      "din", n.in("b")},
                             {"reset_pin",     reset}
  });
  n.out(q0);
  n.out(q1);
  n.out(q2);
  n.color();
  EXPECT_NE(color_of(q0), color_of(q1));
  EXPECT_NE(color_of(reset), color_of(q0));
  EXPECT_NE(color_of(reset), color_of(q1));
}

// What is left of the reset logic is one color, and the clock logic of several colors another, however little their parts
// share. The clock gate of one color stays there: the mapper merges it with its registers.
TEST(ColorSynth, ResetLogicIsOneColor) {
  Net n("one_reset");
  n.input("a", 8);
  n.input("r", 4);
  n.outputs(5);
  std::vector<Pin> resets, flops;
  const auto clock = n.xor2(n.in("r"), n.in("a"), 1);
  for (int i = 0; i < 2; ++i) {
    const auto d = n.chain(n.in("a"), n.konst(i + 1), 3);
    resets.push_back(n.op2(i == 0 ? Ntype_op::And : Ntype_op::Or, 1, n.in("r"), n.in("a")));
    flops.push_back(n.node(Ntype_op::Flop, 8,
                           {
                               {      "din",             d},
                               {"clock_pin",         clock},
                               {"reset_pin", resets.back()}
    }));
    n.out(flops.back());
  }
  const auto early = n.chain(n.in("a"), n.konst(3), 3);
  const auto own = n.op2(Ntype_op::And, 1, n.in("r"), n.konst(1));
  const auto q = n.node(Ntype_op::Flop, 8,
                        {
                            {"din", n.chain(early, n.konst(5), 3)},
                            {"clock_pin", own}
  });
  n.out(q);
  // A clock that reads the logic of another color would lead a path back to it.
  const auto tapped = n.op2(Ntype_op::Or, 1, early, n.konst(1));
  const auto p = n.node(Ntype_op::Flop, 8,
                        {
                            {"din", n.chain(n.in("r"), n.konst(9), 3)},
                            {"clock_pin", tapped}
  });
  n.out(p);
  n.color();
  EXPECT_EQ(color_of(resets[0]), color_of(resets[1]));
  EXPECT_NE(color_of(resets[0]), color_of(clock));
  for (const auto& f : {flops[0], flops[1], q, p}) {
    EXPECT_NE(color_of(resets[0]), color_of(f));
    EXPECT_NE(color_of(clock), color_of(f));
  }
  EXPECT_EQ(color_of(own), color_of(q));
  EXPECT_NE(color_of(q), color_of(p));
  EXPECT_EQ(color_of(tapped), color_of(clock));
}

// A clock gate is its enable latch and an AND: one cell, so one color, whatever the registers behind it are in.
TEST(ColorSynth, AClockGateStaysWithItsLatch) {
  Net n("clock_gate");
  n.input("a", 8);
  n.input("b", 8);
  n.input("en", 1);
  n.input("clk", 1);
  n.outputs(2);
  const auto low = n.op2(Ntype_op::Xor, 1, n.in("clk"), n.konst(1));
  const auto latch = n.node(Ntype_op::Latch, 1,
                            {
                                {"din", n.chain(n.in("en"), n.in("a"), 4, 1)},
                                {"clock_pin", low}
  });
  const auto gate = n.op2(Ntype_op::And, 1, n.in("clk"), latch);
  const auto q0 = n.node(Ntype_op::Flop, 8,
                         {
                             {"din", n.chain(n.in("a"), n.konst(1), 3)},
                             {"clock_pin", gate}
  });
  const auto q1 = n.node(Ntype_op::Flop, 8,
                         {
                             {"din", n.chain(n.in("b"), n.konst(2), 3)},
                             {"clock_pin", gate}
  });
  n.out(q0);
  n.out(q1);
  n.color();
  EXPECT_NE(color_of(q0), color_of(q1));
  EXPECT_EQ(color_of(gate), color_of(latch));
  EXPECT_NE(color_of(gate), color_of(q0));
}

// An output port observes data: logic that drives one is no reset logic, even when a reset pin is its only other reader.
TEST(ColorSynth, AResetThatIsAnOutputIsData) {
  Net n("reset_output");
  n.input("a", 1);
  n.input("b", 1);
  n.outputs(2);
  const auto shared = n.chain(n.in("a"), n.in("b"), 4, 1);
  const auto reset = n.op2(Ntype_op::And, 1, shared, n.in("b"));
  const auto d = n.op2(Ntype_op::Or, 1, shared, n.in("a"));
  const auto q = n.node(Ntype_op::Flop, 1,
                        {
                            {      "din",     d},
                            {"reset_pin", reset}
  });
  n.out(reset);
  n.out(q);
  n.color();
  EXPECT_EQ(color_of(reset), color_of(shared));
  EXPECT_EQ(color_of(q), color_of(shared));
}

// A register that only stores a shared reset is not a color with nothing but itself in it.
TEST(ColorSynth, ARegisterOfAResetHasLogicInItsColor) {
  Net n("stored_reset");
  n.input("a", 1);
  n.input("b", 1);
  n.outputs(3);
  const auto reset = n.chain(n.in("a"), n.in("b"), 6, 1);
  const auto q0 = n.node(Ntype_op::Flop, 1,
                         {
                             {"din", reset}
  });
  const auto q1 = n.node(Ntype_op::Flop, 1,
                         {
                             {"din", reset}
  });
  const auto q2 = n.node(Ntype_op::Flop, 1,
                         {
                             {"din", n.xor2(n.in("a"), n.in("b"), 1)},
                             {"reset_pin", reset}
  });
  n.out(q0);
  n.out(q1);
  n.out(q2);
  n.color();
  EXPECT_EQ(color_of(q0), color_of(reset));
  EXPECT_EQ(color_of(q1), color_of(reset));
}

// One bit of a data word used as a reset leaves the word data: the cones that share it still join.
TEST(ColorSynth, AWordWithAResetBitIsData) {
  const auto colors = [](bool bit_resets) {
    Net n(bit_resets ? "word_reset" : "word_only");
    n.input("a", 8);
    n.input("b", 8);
    n.outputs(3);
    const auto word = n.chain(n.in("a"), n.in("b"), 12);
    const auto bit = n.node(Ntype_op::SRA, 1,
                            {
                                {"a",       word},
                                {"b", n.konst(2)}
    });
    const auto q0 = n.node(Ntype_op::Flop, 8,
                           {
                               {"din", n.xor2(word, n.in("a"))}
    });
    const auto q1 = n.node(Ntype_op::Flop, 8,
                           {
                               {"din", n.xor2(word, n.in("b"))}
    });
    const auto q2 = bit_resets ? n.node(Ntype_op::Flop, 8,
                                        {
                                            {      "din", n.in("b")},
                                            {"reset_pin",       bit}
    })
                               : n.node(Ntype_op::Flop, 1, {{"din", bit}});
    n.out(q0);
    n.out(q1);
    n.out(q2);
    n.color();
    return color_of(q0) == color_of(q1);
  };
  EXPECT_TRUE(colors(false));
  EXPECT_TRUE(colors(true));
}

// Rule 6. A small color joins the neighbor it exchanges the most bits with, also across a register.
TEST(ColorSynth, ASmallColorJoinsItsClosestNeighbor) {
  for (const bool join : {false, true}) {
    Net n(join ? "small_joined" : "small_apart");
    n.input("a", 8);
    n.input("b", 8);
    n.input("c", 8);
    n.outputs(2);
    const auto big0 = n.flop(n.chain(n.in("a"), n.in("b"), 12), 8);
    const auto big1 = n.flop(n.chain(n.in("b"), n.in("c"), 12), 8);
    const auto bit = n.op2(Ntype_op::And, 1, big1, n.konst(1));
    const auto tiny = n.flop(n.op2(Ntype_op::And, 8, big0, bit), 8);  // eight bits from big0, one from big1
    n.out(tiny);
    n.out(big1);
    n.color({}, join ? 32 : 0);
    EXPECT_NE(color_of(big0), color_of(big1));
    EXPECT_EQ(color_of(tiny) == color_of(big0), join);
    EXPECT_NE(color_of(tiny), color_of(big1));
  }
}

// A stall condition is built a term at a time. Each prefix also selects a different wide result.
// Cutting the enable at every reader forces the mapper to optimize it in pieces.
TEST(ColorSynth, SharedEnableStaysTogetherAcrossDataReaders) {
  for (const char* pin : {"enable", "en", "clock_gate_optional_enable"}) {
    Net n(std::string("enable_taps_") + pin);
    n.input("a", 32);
    n.input("b", 32);
    n.input("start", 1);
    constexpr int stages = 8;
    n.outputs(stages + 1);
    auto en = n.in("start");
    std::vector<Pin> terms;
    std::set<int> data_colors;
    std::vector<Pin> data;
    for (int i = 0; i < stages; ++i) {
      const auto word = n.flop(n.chain(n.in("a"), n.konst(100 + i), 10, 32), 32);
      const auto match = n.op2(Ntype_op::EQ, 1, word, n.in("b"));
      en = n.op2(Ntype_op::And, 1, en, match);
      terms.push_back(en);
      data.push_back(word);
      n.out(n.flop(n.mux(en, n.chain(word, n.in("b"), 12, 32), n.in("b"), 32), 32));
    }
    if (std::string_view(pin) == "enable") {
      n.out(n.node(Ntype_op::Flop, 32,
                   {
                       {   "din", n.in("a")},
                       {"enable",        en}
      }));
    } else {
      const auto clock = n.node(Ntype_op::Clock_cell, 1,
                                {
                                    {pin, en}
      });
      n.out(n.node(Ntype_op::Flop, 32,
                   {
                       {"clock_pin",     clock},
                       {      "din", n.in("a")}
      }));
    }
    n.color({}, 512);
    for (const auto& p : terms) {
      EXPECT_EQ(color_of(p), color_of(en));
    }
    for (const auto& p : data) {
      data_colors.insert(color_of(p));
    }
    EXPECT_EQ(data_colors.size(), stages);
  }
}

// Individually small groups can choose one another simultaneously. The accumulated size must be checked
// at each union, including when packing islands with no neighbors.
TEST(ColorSynth, BoundedSmallColorPacking) {
  for (bool connected : {false, true}) {
    Net n(connected ? "linked" : "islands");
    n.input("a", 32);
    n.outputs(64);
    std::vector<Pin> words;
    auto word = n.in("a");
    for (int i = 0; i < 64; ++i) {
      word = n.flop(n.chain(connected ? word : n.in("a"), n.konst(100 + i), 2, 32), 32);
      words.push_back(word);
      n.out(word);
    }
    n.color({}, 512);
    std::map<int, int> count;
    for (const auto& p : words) {
      ++count[color_of(p)];
    }
    for (const auto& [id, size] : count) {
      EXPECT_LE(size, 8) << id;
    }
    EXPECT_LT(count.size(), words.size());
  }
}

// A larger design has more colors, not larger ones. Small colors have a budget of their own.
TEST(ColorSynth, ColorsDoNotGrowWithTheDesign) {
  const auto largest = [](int chains, livehd::color::Synth_rules rules, const std::string& name) {
    Net n(name);
    n.input("a", 32);
    n.outputs(chains);
    std::vector<Pin> words;
    for (int i = 0; i < chains; ++i) {
      words.push_back(n.flop(n.chain(n.in("a"), n.konst(100 + i), 2, 32), 32));  // about 128 units
      n.out(words.back());
    }
    Color_synth({}, rules).label(&n.graph());
    std::map<int, int> count;
    for (const auto& p : words) {
      ++count[color_of(p)];
    }
    return std::ranges::max(count | std::views::values);
  };
  const livehd::color::Synth_rules free{.small_size = 512, .floor_size = 1024, .color_size = UINT64_MAX, .group_size = UINT64_MAX};
  EXPECT_GT(largest(200, free, "a_tenth"), 8) << "a tenth of this design";
  auto bounded = free;
  bounded.color_size = 1024;
  EXPECT_LE(largest(200, bounded, "bounded"), 8);
  auto groups = free;
  groups.group_size = 512;
  EXPECT_LE(largest(200, groups, "groups"), 4);
}

// Islands go together by instance, so an edit in one instance cannot move those of another. A few go with the instance around.
TEST(ColorSynth, IslandsStayWithTheirInstance) {
  std::vector<std::pair<size_t, size_t>> sizes;
  for (const int more : {0, 3}) {  // words that an edit adds to the first instance
    const std::vector<std::pair<std::string_view, int>> instances{
        {      "a.", 9 + more},
        {      "b.",        9},
        {"b.small.",        1},
        {      "c.",        9}
    };
    Net n("instances_" + std::to_string(more));
    n.input("a", 32);
    n.outputs(28 + more);
    absl::flat_hash_map<hhds::Class_index, std::string_view> path_of;
    std::vector<std::pair<std::string_view, Pin>> words;
    for (const auto& [path, count] : instances) {
      for (int i = 0; i < count; ++i) {
        const auto value = n.konst(100 + static_cast<int>(words.size()));
        const auto one = n.op2(Ntype_op::Xor, 32, n.in("a"), value), two = n.op2(Ntype_op::And, 32, one, value);
        words.emplace_back(path, n.flop(two, 32));
        n.out(words.back().second);
        for (const auto& p : {one, two, words.back().second}) {
          path_of.emplace(p.get_master_node().get_class_index(), path);
        }
      }
    }
    Color_opts opts;
    opts.instance = [&](const hhds::Node_class& node) {
      const auto at = path_of.find(node.get_class_index());
      return at == path_of.end() ? std::string_view{} : at->second;
    };
    Color_synth(std::move(opts), {.small_size = 512, .floor_size = 1024}).label(&n.graph());
    std::map<std::string_view, std::set<int>> colors;
    for (const auto& [path, word] : words) {
      colors[path].insert(color_of(word));
    }
    for (const auto c : colors["b."]) {
      EXPECT_FALSE(colors["a."].contains(c) || colors["c."].contains(c)) << c;
    }
    EXPECT_TRUE(std::ranges::includes(colors["b."], colors["b.small."]));
    sizes.emplace_back(colors["b."].size(), colors["c."].size());
  }
  EXPECT_EQ(sizes.front(), sizes.back());
}

// A small design is one color when it fits the least budget: its pieces have logic in common that no mapper run would see.
TEST(ColorSynth, ASmallDesignFitsOneColor) {
  std::map<uint64_t, size_t> colors;
  for (const uint64_t floor : {uint64_t{1024}, livehd::color::Synth_rules{}.floor_size}) {
    Net n("small_" + std::to_string(floor));
    n.input("a", 32);
    n.outputs(24);
    std::vector<Pin> words;
    for (int i = 0; i < 24; ++i) {
      words.push_back(n.flop(n.chain(n.in("a"), n.konst(100 + i), 2, 32), 32));
      n.out(words.back());
    }
    n.color({}, livehd::color::Synth_rules{}.small_size, floor);
    std::set<int> seen;
    for (const auto& p : words) {
      seen.insert(color_of(p));
    }
    colors[floor] = seen.size();
  }
  EXPECT_GT(colors.begin()->second, 1U);
  EXPECT_EQ(colors.rbegin()->second, 1U);
}

// Walls and the reset color are never joined, and what only touches those is one color.
TEST(ColorSynth, SmallColorsLeaveWallsAndResetsAlone) {
  Net n("small_walls");
  n.input("a", 16);
  n.input("b", 16);
  n.input("r", 2);
  n.outputs(3);
  const auto sum0 = n.add(n.in("a"), n.in("b"), 16);
  const auto sum1 = n.add(n.in("a"), n.konst(3), 16);
  const auto reset = n.op2(Ntype_op::And, 1, n.in("r"), n.in("a"));
  const auto q0 = n.node(Ntype_op::Flop, 2,
                         {
                             {"din", n.op2(Ntype_op::And, 2, sum0, n.in("a"))},
                             {"reset_pin", reset}
  });
  const auto q1 = n.node(Ntype_op::Flop, 2,
                         {
                             {"din", n.op2(Ntype_op::Or, 2, sum1, n.in("b"))},
                             {"reset_pin", reset}
  });
  const auto q2 = n.flop(n.op2(Ntype_op::Xor, 2, n.in("r"), n.in("b")), 2);
  n.out(q0);
  n.out(q1);
  n.out(q2);
  n.color({}, 32);
  EXPECT_EQ(color_of(q0), color_of(q1));
  EXPECT_EQ(color_of(q0), color_of(q2));
  std::set<int> apart{color_of(sum0), color_of(sum1), color_of(reset), color_of(q0)};
  EXPECT_EQ(apart.size(), 4u);
}

// The select, the arms and the mux are one color; the logic after a multi-bit mux is another; a one-bit mux is no cut.
TEST(ColorSynth, DataMuxOutputEndsACone) {
  Net n("mux");
  n.input("a", 8);
  n.input("b", 8);
  n.input("s", 1);
  n.outputs(2);
  const auto sel = n.xor2(n.in("s"), n.konst(1), 1);
  const auto arm = n.xor2(n.in("a"), n.in("b"));
  const auto inner = n.mux(n.in("s"), n.in("a"), n.in("b"), 8);
  const auto data = n.mux(sel, arm, inner, 8);
  const auto after = n.chain(data, n.in("a"), 4);
  n.out(after);
  const auto bit = n.mux(sel, n.in("s"), n.konst(0), 1);
  const auto after_bit = n.xor2(bit, n.in("s"), 1);
  n.out(after_bit);
  n.color();
  EXPECT_EQ(color_of(arm), color_of(data));
  EXPECT_EQ(color_of(inner), color_of(data)) << "a mux feeding a mux's arm is one selection tree";
  EXPECT_NE(color_of(data), color_of(after));
  EXPECT_EQ(color_of(bit), color_of(after_bit));
}

// Two endpoints that share most of their logic are one color with it. Endpoints that share little keep their own, and
// the shared part is a third color that both read.
TEST(ColorSynth, OverlapDecidesWhatJoins) {
  for (const bool mostly_shared : {true, false}) {
    Net n(mostly_shared ? "overlap_most" : "overlap_little");
    n.input("a", 8);
    n.input("b", 8);
    n.input("c", 8);
    n.outputs(2);
    const auto shared = n.chain(n.in("a"), n.in("b"), mostly_shared ? 12 : 2);
    const auto left = n.chain(shared, n.in("c"), mostly_shared ? 2 : 12);
    const auto right = n.chain(shared, n.konst(9), mostly_shared ? 2 : 12);
    n.out(left);
    n.out(right);
    n.color();
    if (mostly_shared) {
      EXPECT_EQ(color_of(left), color_of(right));
      EXPECT_EQ(color_of(left), color_of(shared));
    } else {
      EXPECT_NE(color_of(left), color_of(right));
      EXPECT_NE(color_of(left), color_of(shared));
      EXPECT_NE(color_of(right), color_of(shared));
    }
  }
}

// No path leaves a color and comes back to it, or a long path would be mapped in slices that cannot see each other.
TEST(ColorSynth, ColorsFormNoCycle) {
  Net n("acyclic");
  n.input("a", 8);
  n.input("b", 8);
  n.outputs(6);
  std::vector<Pin> live{n.in("a"), n.in("b")};
  for (int i = 0; i < 60; ++i) {  // a fixed but irregular mesh of reconvergent logic
    live.push_back(n.chain(live[(i * 7 + 3) % live.size()], live[(i * 5 + 1) % live.size()], 1 + i % 4));
  }
  for (int i = 0; i < 6; ++i) {
    n.out(live[live.size() - 1 - static_cast<size_t>(i) * 3]);
  }
  n.color();
  std::vector<hhds::Node_class> work_nodes;  // dead logic rides along with its driver: follow the live one only
  for (const auto& sink : n.graph().get_output_node().inp_sorted_pins()) {
    work_nodes.push_back(sink.get_driver_pin().get_master_node());
  }
  absl::flat_hash_set<hhds::Node_class> live_nodes(work_nodes.begin(), work_nodes.end());
  while (!work_nodes.empty()) {
    const auto node = work_nodes.back();
    work_nodes.pop_back();
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        if (!driver.is_const() && livehd::color::is_partitionable(driver.get_master_node()) && live_nodes.insert(driver.get_master_node()).second) {
          work_nodes.push_back(driver.get_master_node());
        }
      }
    }
  }
  std::map<int, std::map<int, bool>> reads;  // color -> the colors it reaches
  for (auto node : n.graph().body().nodes(hhds::Node_order::forward)) {
    if (!live_nodes.contains(node)) {
      continue;
    }
    for (const auto& e : node.out_edges()) {
      const int from = gu::node_color_of(node), to = gu::node_color_of(e.sink.get_master_node());
      if (from != to && live_nodes.contains(e.sink.get_master_node())) {
        reads[from][to] = true;
      }
    }
  }
  for (const auto& start : reads) {
    std::vector<int> work{start.first};
    std::map<int, bool> seen;
    while (!work.empty()) {
      const int c = work.back();
      work.pop_back();
      for (const auto& next : reads[c]) {
        ASSERT_NE(next.first, start.first) << "a path returns to color " << start.first;
        if (!seen[next.first]) {
          seen[next.first] = true;
          work.push_back(next.first);
        }
      }
    }
  }
}

// The same decode written twice is one value: both copies and the logic reading them are one color, as if it were
// written once.
TEST(ColorSynth, EqualLogicCountsOnce) {
  Net n("twins");
  n.input("a", 8);
  n.input("b", 8);
  n.outputs(2);
  const auto one = n.chain(n.in("a"), n.in("b"), 12);
  const auto two = n.chain(n.in("a"), n.in("b"), 12);
  const auto left = n.xor2(one, n.konst(1));
  const auto right = n.xor2(two, n.konst(2));
  n.out(left);
  n.out(right);
  n.color();
  EXPECT_EQ(color_of(one), color_of(two));
  EXPECT_EQ(color_of(left), color_of(right));
  EXPECT_EQ(color_of(one), color_of(left));
}

// A register may read logic that comes later in node order: it is live, and it is the register's own cone.
TEST(ColorSynth, LogicBehindARegisterCreatedFirstIsLive) {
  Net n("early_reg");
  n.input("a", 8);
  n.outputs(1);
  auto reg = gu::create_typed_node(n.graph(), Ntype_op::Flop);
  auto q = reg.create_driver_pin(0);
  gu::set_ubits(q, 8);
  n.out(q);
  const auto other = n.chain(n.in("a"), n.konst(7), 3);  // unread
  const auto d = n.chain(n.in("a"), n.konst(3), 5);
  d.connect_sink(gu::setup_sink_by_name(reg, "din"));
  n.color();
  EXPECT_EQ(color_of(d), gu::node_color_of(reg));
  EXPECT_NE(color_of(other), 0) << "dead logic still has a color, so nothing is left for the partitioner to guess";
}

// A select nobody reads (compile keeps it for its exclusivity obligation) shares the decode with live logic, and must
// not change its color.
TEST(ColorSynth, DeadLogicShapesNoColor) {
  const auto same_color = [](bool dead) {
    Net n(dead ? "dead_on" : "dead_off");
    n.input("a", 8);
    n.outputs(1);
    const auto decode = n.chain(n.in("a"), n.konst(3), 2);
    const auto reader = n.chain(decode, n.konst(5), 8);
    n.out(reader);
    if (dead) {
      (void)n.chain(decode, n.konst(6), 9);
    }
    n.color();
    return color_of(decode) == color_of(reader);
  };
  EXPECT_TRUE(same_color(false));
  EXPECT_TRUE(same_color(true));
}

// Colors the source named win outright, under their exact id.
TEST(ColorSynth, SourceColorsAreKept) {
  Net n("seeded");
  n.input("a", 8);
  n.outputs(1);
  const auto before = n.xor2(n.in("a"), n.konst(1));
  const auto named = n.xor2(before, n.konst(2));
  const auto after = n.xor2(named, n.konst(4));
  n.out(after);
  gu::set_color(named.get_master_node(), 7);
  livehd::color::set_coloring_info(&n.graph(), R"({"schema_version":1,"algorithm":"block-attr","params":{}})");
  ASSERT_TRUE(livehd::color::has_seeded_coloring(&n.graph()));
  n.color();
  EXPECT_EQ(color_of(named), 7);
  EXPECT_GT(color_of(before), 7);
  EXPECT_GT(color_of(after), 7);
  EXPECT_NE(color_of(before), color_of(after));
}

// An edit in one place leaves the grouping everywhere else as it was, whatever the size of the edit.
TEST(ColorSynth, ARemoteEditMovesNothing) {
  const auto groups = [](int edit) {
    Net n("stable_" + std::to_string(edit));
    n.input("a", 8);
    n.input("b", 8);
    n.input("c", 8);
    n.outputs(5);
    std::vector<Pin> watched;
    const auto keep = [&](const Pin& p) {
      watched.push_back(p);
      return p;
    };
    n.out(n.chain(n.in("c"), n.konst(5), 1 + edit));  // the edited logic, ahead of everything in node order
    const auto shared = keep(n.chain(n.in("a"), n.in("b"), 6));
    n.out(keep(n.chain(shared, n.konst(3), 2)));
    n.out(keep(n.chain(shared, n.konst(4), 3)));
    n.out(keep(n.flop(keep(n.chain(shared, n.konst(6), 30)), 8)));
    n.out(keep(n.add(shared, n.in("b"), 16)));
    n.color();
    std::map<int, int> first;
    std::vector<int> out;
    for (size_t i = 0; i < watched.size(); ++i) {
      out.push_back(first.try_emplace(color_of(watched[i]), static_cast<int>(i)).first->second);
    }
    return out;
  };
  const auto base = groups(0);
  for (const int edit : {1, 2, 40, 400}) {
    EXPECT_EQ(groups(edit), base) << edit;
  }
}
