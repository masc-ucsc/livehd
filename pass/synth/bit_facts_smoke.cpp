// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// bit_facts: which bits of a word-level value are provably 0, on graphs built by hand.
#include <string>
#include <vector>

#include "affine_amount.hpp"
#include "bit_facts.hpp"
#include "color_boundary.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"

namespace {
namespace gu = livehd::graph_util;
namespace bf = livehd::synth::bit_facts;

hhds::Pin_class constant(hhds::Graph& g, int64_t v) { return gu::create_const(g, *Dlop::create_integer(v)); }

std::shared_ptr<hhds::Graph> make_graph(const char* lib_name) {
  auto& lib = livehd::Hhds_graph_library::instance(lib_name);
  auto io = lib.create_io("top");
  io->add_input("d", 1);
  io->set_bits("d", 8);
  io->add_input("c", 2);
  io->set_bits("c", 1);
  io->add_output("o", 3);
  auto graph = io->create_graph();
  gu::set_ubits(graph->get_input_pin("d"), 8);
  gu::set_ubits(graph->get_input_pin("c"), 1);
  return graph;
}

hhds::Pin_class cell(hhds::Graph& g, Ntype_op op, int bits, std::initializer_list<hhds::Pin_class> inputs, const char* sink = "as") {
  auto node = gu::create_typed_node(g, op);
  for (const auto& in : inputs) {
    gu::setup_sink_by_name(node, sink).connect_driver(in);
  }
  auto out = node.create_driver_pin(0);
  gu::set_ubits(out, bits);
  return out;
}

std::vector<bool> expect(const char* msb_first) {  // 'z' = known zero
  std::vector<bool> v;
  for (const char* p = msb_first; *p != '\0'; ++p) {
    v.insert(v.begin(), *p == 'z');
  }
  return v;
}

TEST(BitFacts, ConstantWindowOfAValueIsZeroAboveTheWindow) {
  auto g = make_graph("lgdb_bit_facts_window");
  auto get = gu::create_get_mask(*g, g->get_input_pin("d"), 2, 5);
  auto pin = get.create_driver_pin(0);
  gu::set_ubits(pin, 3);
  // read 8 wide: bits 3..7 are above the 3-bit window
  EXPECT_EQ(bf::known_zero_bits(pin, 8), expect("zzzzz???"));
}

TEST(BitFacts, ProductAndSumKeepTheLowZerosOfTheirConstantFactors) {
  auto g = make_graph("lgdb_bit_facts_lowzeros");
  auto mult = cell(*g, Ntype_op::Mult, 13, {g->get_input_pin("d"), constant(*g, 32)});
  EXPECT_EQ(bf::known_zero_bits(mult, 13), expect("????????zzzzz"));
  auto sum = cell(*g, Ntype_op::Sum, 14, {mult, constant(*g, 32)});
  EXPECT_EQ(bf::known_zero_bits(sum, 14), expect("?????????zzzzz"));
}

TEST(BitFacts, OneBitConditionTimesAConstantIsZeroWhereTheConstantIs) {
  auto g = make_graph("lgdb_bit_facts_cond");
  auto mult = cell(*g, Ntype_op::Mult, 8, {g->get_input_pin("c"), constant(*g, 0x2a)});
  EXPECT_EQ(bf::known_zero_bits(mult, 8), expect("zz?z?z?z"));
}

TEST(BitFacts, HotmuxWithoutDefaultIsZeroWhereEveryValueIs) {
  auto g = make_graph("lgdb_bit_facts_hotmux");
  auto hot = gu::create_typed_node(*g, Ntype_op::Hotmux);
  g->get_input_pin("c").connect_sink(hot.create_sink_pin(0));
  constant(*g, 0x0c).connect_sink(hot.create_sink_pin(1));
  g->get_input_pin("c").connect_sink(hot.create_sink_pin(2));
  constant(*g, 0x06).connect_sink(hot.create_sink_pin(3));
  auto out = hot.create_driver_pin(0);
  gu::set_ubits(out, 8);
  EXPECT_EQ(bf::known_zero_bits(out, 8), expect("zzzz???z"));
}

TEST(BitFacts, DeclaredWidthOfAnUnsignedValueBoundsIt) {
  auto g = make_graph("lgdb_bit_facts_width");
  EXPECT_EQ(bf::known_zero_bits(g->get_input_pin("d"), 12), expect("zzzz????????"));
  EXPECT_EQ(bf::known_zero_bits(g->get_input_pin("c"), 3), expect("zz?"));
}

// A memory's enable port driven straight from a module input (a region boundary): read through what every
// instance of the module drives that input with, a bit is zero only when it is zero at all of them.
TEST(BitFacts, ADefinitionInputReadsThroughEveryInstance) {
  auto g = make_graph("lgdb_bit_facts_instances");
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bit_facts_instances");
  auto cio = lib.create_io("region");
  cio->add_input("e", 1);
  cio->set_bits("e", 4);
  cio->set_unsign("e", true);
  auto child = cio->create_graph();
  auto e = child->get_input_pin("e");
  gu::set_ubits(e, 4);
  const auto instance = [&](int64_t lanes) {
    auto inst = gu::create_typed_node(*g, Ntype_op::Sub);
    inst.set_subnode(cio);
    cell(*g, Ntype_op::Mult, 4, {g->get_input_pin("c"), constant(*g, lanes)}).connect_sink(inst.create_sink_pin(1));
    return inst;
  };
  const auto a = instance(0b0100);
  const auto b = instance(0b0110);
  EXPECT_EQ(bf::known_zero_bits(e, 4), expect("????"));  // no instance context: the input is unknown
  EXPECT_EQ(bf::known_zero_bits(e, 4, {a}), expect("z?zz"));
  EXPECT_EQ(bf::known_zero_bits(e, 4, {a, b}), expect("z??z"));
}

// ---- known ones, word selects and the color-boundary rewrites ----

std::string text(const bf::Known& k) {  // MSB first: '0' / '1' known, '?' not
  std::string out;
  for (size_t i = k.zero.size(); i-- > 0;) {
    out.push_back(k.zero[i] ? '0' : k.one[i] ? '1' : '?');
  }
  return out;
}

TEST(BitFacts, KnownOnesComeThroughOrAndAndConstantWindows) {
  auto g = make_graph("lgdb_bit_facts_ones");
  auto d = g->get_input_pin("d");
  auto v = cell(*g, Ntype_op::Or, 8, {cell(*g, Ntype_op::And, 8, {d, constant(*g, 0xF0)}), constant(*g, 0x05)});
  EXPECT_EQ(text(bf::known_bits(v, 8)), "????0101");
  auto get = gu::create_get_mask(*g, v, 0, 3);
  auto low = get.create_driver_pin(0);
  gu::set_ubits(low, 3);
  EXPECT_EQ(text(bf::known_bits(low, 4)), "0101");  // zero above the 3-bit window
}

// v[idx] over four 4-bit lanes, each `(x & 0b1000) | 0b0001`: whatever lane the index picks, bit 0 is 1 and bits 2..1
// are 0. The amount is the affine `idx * 4` of a word select.
TEST(BitFacts, AWordSelectKeepsWhatEveryLaneAgreesOn) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bit_facts_wordsel");
  auto io = lib.create_io("top");
  io->add_input("v", 1);
  io->set_bits("v", 16);
  io->add_input("idx", 2);
  io->set_bits("idx", 2);
  io->add_output("o", 3);
  auto g = io->create_graph();
  gu::set_ubits(g->get_input_pin("v"), 16);
  gu::set_ubits(g->get_input_pin("idx"), 2);
  auto packed = cell(*g, Ntype_op::Or, 16, {cell(*g, Ntype_op::And, 16, {g->get_input_pin("v"), constant(*g, 0x8888)}), constant(*g, 0x1111)});
  auto amount = cell(*g, Ntype_op::Mult, 4, {g->get_input_pin("idx"), constant(*g, 4)});
  auto shift = gu::create_typed_node(*g, Ntype_op::SRA);
  gu::setup_sink_by_name(shift, "a").connect_driver(packed);
  gu::setup_sink_by_name(shift, "b").connect_driver(amount);
  auto shifted = shift.create_driver_pin(0);
  gu::set_ubits(shifted, 16);
  auto get = gu::create_get_mask(*g, shifted, 0, 4);
  auto lane = get.create_driver_pin(0);
  gu::set_ubits(lane, 4);
  EXPECT_EQ(text(bf::known_bits(lane, 4)), "?001");
}

TEST(BitFacts, KnownPinSpellsOutTheKnownBits) {
  auto g = make_graph("lgdb_bit_facts_known_pin");
  auto d = g->get_input_pin("d");
  auto v = cell(*g, Ntype_op::Or, 8, {cell(*g, Ntype_op::And, 8, {d, constant(*g, 0xF0)}), constant(*g, 0x05)});
  // Reading the rebuilt value tells the same facts through one And and one Or.
  auto rebuilt = bf::known_pin(*g, v, bf::known_bits(v, 8));
  EXPECT_EQ(gu::type_op_of(rebuilt.get_master_node()), Ntype_op::Or);
  EXPECT_EQ(text(bf::known_bits(rebuilt, 8)), "????0101");
  // Every bit known: the constant itself.
  auto all = cell(*g, Ntype_op::And, 8, {d, constant(*g, 0)});
  EXPECT_TRUE(bf::known_pin(*g, all, bf::known_bits(all, 8)).is_const());
}

// Color 1 computes an 8-bit value; color 2 reads only its low four bits. The reader is handed `value & 0x0F` (a
// color-1 cell), so color 1 exports four constant zeros; and the half of the value that is a known constant is read as
// one by color 2 through a cell of its own.
TEST(ColorBoundary, UnreadBitsAreClearedAndKnownBitsAreReadAsConstants) {
  auto g = make_graph("lgdb_color_boundary");
  auto d = g->get_input_pin("d");
  const auto colored = [](const hhds::Pin_class& p, int color) {
    gu::set_color(p.get_master_node(), color);
    return p;
  };
  // unread bits
  auto wide = colored(cell(*g, Ntype_op::Xor, 8, {d, constant(*g, 0xFF)}), 1);
  auto get = gu::create_get_mask(*g, wide, 0, 4);
  gu::set_color(get, 2);
  auto low = get.create_driver_pin(0);
  gu::set_ubits(low, 4);
  // known bits: (d & 0xF0) | 1, read whole by a color-2 Xor
  auto known = colored(cell(*g, Ntype_op::Or, 8, {colored(cell(*g, Ntype_op::And, 8, {d, constant(*g, 0xF0)}), 1), constant(*g, 1)}), 1);
  auto reader = colored(cell(*g, Ntype_op::Xor, 8, {known, low}), 2);
  reader.connect_sink(g->get_output_pin("o"));

  const auto stats = livehd::synth::trim_color_boundaries(g.get());
  // `wide` (four unread bits) and `known` (color 2 reads its four constant bits as constants, so asks color 1 for
  // the other four only)
  EXPECT_EQ(stats.unread_values, 2U);
  EXPECT_EQ(stats.unread_bits, 8U);
  EXPECT_EQ(stats.constant_values, 1U);
  EXPECT_EQ(stats.constant_bits, 4U);  // the four known bits of `known`; `wide` has none
  // the Get_mask now reads a color-1 And of the wide value
  const auto handed = gu::get_driver_of_sink_name(get, "a");
  EXPECT_NE(handed, wide);
  EXPECT_EQ(gu::type_op_of(handed.get_master_node()), Ntype_op::And);
  EXPECT_EQ(gu::color_of(handed.get_master_node()), 1);
  // the color-2 Xor reads the known value through color-2 cells
  bool rebuilt = false;
  for (const auto& in_pin : reader.get_master_node().inp_sorted_pins()) {
    for (const auto& drv : in_pin.get_driver_pins()) {
      if (drv != low) {
        EXPECT_NE(drv, known);
        EXPECT_EQ(gu::color_of(drv.get_master_node()), 2);
        EXPECT_EQ(text(bf::known_bits(drv, 8)), "????0001");
        rebuilt = true;
      }
    }
  }
  EXPECT_TRUE(rebuilt);
  // a second run finds nothing new
  const auto again = livehd::synth::trim_color_boundaries(g.get());
  EXPECT_EQ(again.unread_values, 0U);
  EXPECT_EQ(again.constant_values, 0U);
}

// `d >> (i * 8 + 8)` in color 2 while the amount is computed in color 1: the shift gets its own copy of the index
// arithmetic, so it reads the index and the mapper builds a byte mux instead of a barrel over an unknown amount.
TEST(ColorBoundary, WordSelectAmountsAreCopiedIntoTheReadingColor) {
  auto g = make_graph("lgdb_color_amount");
  auto d = g->get_input_pin("d");
  const auto colored = [](const hhds::Pin_class& p, int color) {
    gu::set_color(p.get_master_node(), color);
    return p;
  };
  const auto shift = [&](Ntype_op op, int bits, const hhds::Pin_class& a, const hhds::Pin_class& b) {
    auto node = gu::create_typed_node(*g, op);
    a.connect_sink(gu::setup_sink_by_name(node, "a"));
    b.connect_sink(gu::setup_sink_by_name(node, "b"));
    auto out = node.create_driver_pin(0);
    gu::set_ubits(out, bits);
    return out;
  };
  const auto index = colored(cell(*g, Ntype_op::Xor, 2, {d, constant(*g, 3)}), 1);
  const auto scaled = colored(shift(Ntype_op::SHL, 5, index, constant(*g, 3)), 1);
  const auto amount = colored(cell(*g, Ntype_op::Sum, 6, {scaled, constant(*g, 8)}), 1);
  const auto one = colored(shift(Ntype_op::SRA, 8, d, amount), 2);
  const auto two = colored(shift(Ntype_op::SRA, 8, one, amount), 2);
  const auto same = colored(shift(Ntype_op::SRA, 8, d, amount), 1);
  colored(cell(*g, Ntype_op::Xor, 8, {two, same}), 2).connect_sink(g->get_output_pin("o"));

  const auto stats = livehd::synth::trim_color_boundaries(g.get());
  EXPECT_EQ(stats.amount_cells, 2U);  // both color-2 shifts share one copy of the two cells
  const auto by = [](const hhds::Pin_class& p) { return gu::get_driver_of_sink_name(p.get_master_node(), "b"); };
  EXPECT_EQ(by(same), amount);
  EXPECT_NE(by(one), amount);
  EXPECT_EQ(by(one), by(two));
  const auto chain = livehd::synth::affine_chain(by(one));
  ASSERT_TRUE(chain);
  EXPECT_EQ(chain->index, index);
  EXPECT_EQ(chain->scale, 8);
  EXPECT_EQ(chain->bias, 8);
  for (const auto& link : chain->links) {
    EXPECT_EQ(gu::color_of(link.first), 2);
  }
  EXPECT_EQ(livehd::synth::trim_color_boundaries(g.get()).amount_cells, 0U);
}

// `d << ((lane << 6) + (at << 3))`: two values make the amount, so it is no word select, and color 2 keeps its barrel. The
// three low bits are zero all the same. A barrel that does not know it has eight stages instead of five.
TEST(ColorBoundary, AShiftKnowsTheConstantBitsOfAnAmountFromAnotherColor) {
  auto g = make_graph("lgdb_color_barrel");
  auto d = g->get_input_pin("d");
  const auto colored = [](const hhds::Pin_class& p, int color) {
    gu::set_color(p.get_master_node(), color);
    return p;
  };
  const auto shift = [&](int bits, const hhds::Pin_class& a, const hhds::Pin_class& b, int color) {
    auto node = gu::create_typed_node(*g, Ntype_op::SHL);
    a.connect_sink(gu::setup_sink_by_name(node, "a"));
    b.connect_sink(gu::setup_sink_by_name(node, "b"));
    auto out = node.create_driver_pin(0);
    gu::set_ubits(out, bits);
    return colored(out, color);
  };
  const auto lane = colored(cell(*g, Ntype_op::And, 2, {d, constant(*g, 3)}), 1);
  const auto at = colored(cell(*g, Ntype_op::Xor, 3, {lane, constant(*g, 5)}), 1);
  const auto amount = colored(cell(*g, Ntype_op::Sum, 8, {shift(8, lane, constant(*g, 6), 1), shift(6, at, constant(*g, 3), 1)}), 1);
  ASSERT_FALSE(livehd::synth::affine_chain(amount));
  const auto out = shift(8, d, amount, 2);
  out.connect_sink(g->get_output_pin("o"));

  const auto by = [&] { return gu::get_driver_of_sink_name(out.get_master_node(), "b"); };
  EXPECT_EQ(livehd::synth::trim_color_boundaries(g.get()).constant_bits, 4U);  // the low three, and the 1 that `^ 5` puts above the lane
  EXPECT_NE(by(), amount);
  EXPECT_EQ(gu::color_of(by().get_master_node()), 2);
  EXPECT_EQ(text(bf::known_bits(by(), 8)), "??1??000");
  EXPECT_EQ(livehd::synth::trim_color_boundaries(g.get()).constant_values, 0U);
}

// The inverse of a write mask is made in one color and gates the old contents in another. It is one, and as a Not negative, where
// the mask cannot be set; the reader has to see that, or it keeps a gate per bit for a hold that never ends.
TEST(ColorBoundary, TheInverseOfAMaskIsKnownInTheColorThatReadsIt) {
  auto g = make_graph("lgdb_color_inverse");
  const auto colored = [](const hhds::Pin_class& p, int color) {
    gu::set_color(p.get_master_node(), color);
    return p;
  };
  const auto mask = colored(cell(*g, Ntype_op::Mult, 7, {g->get_input_pin("c"), constant(*g, 0x44)}), 1);
  const auto inverse = colored(cell(*g, Ntype_op::Not, 8, {mask}, "a"), 1);
  gu::set_sbits(inverse, 8);
  const auto held = colored(cell(*g, Ntype_op::And, 8, {g->get_input_pin("d"), inverse}), 2);
  held.connect_sink(g->get_output_pin("o"));

  EXPECT_EQ(livehd::synth::trim_color_boundaries(g.get()).constant_bits, 6U);
  hhds::Pin_class by;
  for (const auto& in : gu::inp_drivers_of(held.get_master_node(), "as")) {
    by = in == g->get_input_pin("d") ? by : in;
  }
  ASSERT_FALSE(by.is_invalid());
  EXPECT_NE(by, inverse);
  EXPECT_EQ(gu::color_of(by.get_master_node()), 2);
  EXPECT_EQ(text(bf::known_bits(by, 8)), "1?111?11");
  EXPECT_EQ(livehd::synth::trim_color_boundaries(g.get()).constant_values, 0U);
}

}  // namespace
