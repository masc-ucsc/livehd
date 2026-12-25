// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "bitwidth.hpp"

#include <algorithm>
#include <format>
#include <memory>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "diag.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "hlop/dlop.hpp"
#include "node_util.hpp"

namespace {

// An operand-free OR is the neutral zero value in the graph's formal and
// Verilog semantics. Deleting it without reconnecting its readers used to
// leave Sext's data input absent and inflate a five-bit mux to 32769 bits.
TEST(BitwidthInfer, EmptyZeroValuedOperatorsKeepTheirConsumersConnected) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_empty_zero_operators");
  for (const auto op : {Ntype_op::Or, Ntype_op::Sum, Ntype_op::Xor}) {
    auto io = lib.create_io("empty_" + std::string(Ntype::get_name(op)));
    io->add_input("sel", 1);
    io->set_bits("sel", 1);
    io->set_unsign("sel", true);
    io->add_input("data", 2);
    io->set_bits("data", 5);
    io->set_unsign("data", true);
    io->add_output("direct", 3);
    io->set_bits("direct", 5);
    io->add_output("extended", 4);
    io->set_bits("extended", 5);
    io->add_output("selected", 5);
    io->set_bits("selected", 5);
    auto g = io->create_graph();
    gu::set_ubits(g->get_input_pin("sel"), 1);
    gu::set_ubits(g->get_input_pin("data"), 5);
    const auto zero = gu::create_typed_node(*g, op, 5).create_driver_pin(0);
    zero.connect_sink(g->get_output_pin("direct"));
    auto sext = gu::create_typed_node(*g, Ntype_op::Sext, 5);
    zero.connect_sink(gu::setup_sink_by_name(sext, "a"));
    gu::create_const(*g, *Dlop::create_integer(5)).connect_sink(gu::setup_sink_by_name(sext, "b"));
    auto extended = sext.create_driver_pin(0);
    gu::set_sbits(extended, 5);
    extended.connect_sink(g->get_output_pin("extended"));
    auto mux = gu::create_typed_node(*g, Ntype_op::Mux, 5);
    g->get_input_pin("sel").connect_sink(mux.create_sink_pin(0));
    g->get_input_pin("data").connect_sink(mux.create_sink_pin(1));
    extended.connect_sink(mux.create_sink_pin(2));
    mux.create_driver_pin(0).connect_sink(g->get_output_pin("selected"));

    Bitwidth(10).do_trans(g);
    for (const auto port : {"direct", "extended"}) {
      const auto driver = g->get_output_pin(port).get_driver_pin();
      ASSERT_FALSE(driver.is_invalid()) << port;
      ASSERT_TRUE(driver.is_const()) << port;
      EXPECT_TRUE(gu::const_of(driver).is_known_zero()) << port;
    }
    const auto result = g->get_output_pin("selected").get_driver_pin();
    ASSERT_FALSE(result.is_invalid());
    EXPECT_EQ(gu::bits_of(result), 5);
    // Mux arms have numeric port ids; probe the connected pin directly.
    bool zero_arm = false;
    for (const auto sink : result.get_master_node().inp_sorted_pins()) {
      if (sink.get_port_id() == 2) {
        const auto driver = sink.get_driver_pin();
        zero_arm = driver.is_const() && gu::const_of(driver).is_known_zero();
      }
    }
    EXPECT_TRUE(zero_arm);
  }
}

TEST(BitwidthInfer, UnsizedShiftRecoversFromSignedCountRange) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_signed_count");
  auto io = lib.create_io("signed_count");
  io->add_input("count", 1);
  io->set_bits("count", 4);
  io->set_unsign("count", false);
  io->add_output("out", 2);
  io->set_bits("out", 8);
  auto g = io->create_graph();
  auto shift = gu::create_typed_node(*g, Ntype_op::SHL);
  gu::setup_sink_by_name(shift, "a").connect_driver(gu::create_const(*g, *Dlop::create_integer(1)));
  gu::setup_sink_by_name(shift, "b").connect_driver(g->get_input_pin("count"));
  auto out = shift.create_driver_pin(0);
  out.connect_sink(g->get_output_pin("out"));
  Bitwidth{10}.do_trans(g);
  EXPECT_FALSE(out.is_const());
  EXPECT_EQ(gu::bits_of(out), 8);
  EXPECT_TRUE(gu::is_unsign(out));
}

// A folded producer and an existing literal may intern to the same pin.
// Their arithmetic multiplicity must survive, including a second collision
// when 2 + 2 becomes an already-connected 4 (or 2 * 2 becomes 4).
TEST(BitwidthInfer, FoldedConstantsPreserveOperandMultiplicity) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_BitwidthInfer_multiplicity");
  int index = 0;
  for (const auto& [op, pid, expected] : {
           std::tuple{ Ntype_op::Xor, 0,  0},
           std::tuple{ Ntype_op::Sum, 0,  8},
           std::tuple{ Ntype_op::Sum, 1, -8},
           std::tuple{Ntype_op::Mult, 0, 16},
           std::tuple{  Ntype_op::LT, 0,  0},
           std::tuple{  Ntype_op::GT, 0,  1}
  }) {
    auto io = lib.create_io("multiplicity_" + std::to_string(index++));
    io->add_output("out", 1);
    auto g = io->create_graph();
    auto constant = [&](int value) { return gu::create_const(*g, *Dlop::create_integer(value)); };
    auto producer = gu::create_typed_node(*g, Ntype_op::SHL);
    constant(1).connect_sink(livehd::graph_util::setup_sink_pid(producer, 0));
    constant(1).connect_sink(livehd::graph_util::setup_sink_pid(producer, 1));
    auto consumer = gu::create_typed_node(*g, op);
    // MULTIPLICITY, in the one-driver-per-sink-pin spelling. The point of this
    // case is that a repeated/accumulated operand must not be collapsed, and
    // that used to be written as several drivers piled onto one sink pin. Each
    // operand now owns a CONSECUTIVE pid of the same bank, so setup_sink_pid is
    // called once per operand -- the multiplicity is in the pin count.
    constant(2).connect_sink(livehd::graph_util::setup_sink_pid(consumer, pid));
    producer.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(consumer, pid));
    if (op == Ntype_op::Sum || op == Ntype_op::Mult) {
      constant(4).connect_sink(livehd::graph_util::setup_sink_pid(consumer, pid));
    } else if (op == Ntype_op::LT || op == Ntype_op::GT) {
      constant(3).connect_sink(livehd::graph_util::setup_sink_pid(consumer, 1));
    }
    consumer.create_driver_pin(0).connect_sink(g->get_output_pin("out"));
    Bitwidth(10).do_trans(g);
    // One driver per sink pin: a graph output is driven by exactly one pin.
    auto out_drv = g->get_output_pin("out").get_driver_pin();
    ASSERT_FALSE(out_drv.is_invalid());
    auto output = out_drv;
    int64_t actual = 0;
    if (output.is_const()) {
      actual = gu::const_of(output).to_just_i64();
    } else {
      // Bitwidth need not fold the consumer (e.g. XOR uses a conservative
      // interval). Evaluate its remaining constant operands independently.
      ASSERT_TRUE(producer.is_invalid());
      int64_t lhs = op == Ntype_op::Mult ? 1 : 0;
      int64_t rhs = 0;
      const auto consumer_node = output.get_master_node();
      const auto consumer_op = gu::type_op_of(consumer_node);
      for (const auto& in_pin : consumer_node.inp_sorted_pins()) {
        const auto in_drv = in_pin.get_driver_pin();
        ASSERT_TRUE(in_drv.is_const());
        const auto value = gu::const_of(in_drv).to_just_i64();
        // BANK, not raw pid: an operand of a banked cell owns its own pid, so
        // "is this the b side" is a bank question (graph/cell.hpp).
        if (Ntype::sink_bank(consumer_op, in_pin.get_port_id()) == 1) {
          rhs += value;
        } else if (op == Ntype_op::Xor) {
          lhs ^= value;
        } else if (op == Ntype_op::Mult) {
          lhs *= value;
        } else {
          lhs += value;
        }
      }
      actual = op == Ntype_op::LT ? lhs < rhs : op == Ntype_op::GT ? lhs > rhs : lhs - rhs;
    }
    EXPECT_EQ(actual, expected) << index;
  }
}

[[nodiscard]] bool has_unbounded_warning(const livehd::diag::Sink& sink) {
  for (const auto& d : sink.records()) {
    if (d.code == "bitwidth-unbounded") {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool has_diag_code(const livehd::diag::Sink& sink, std::string_view code) {
  for (const auto& d : sink.records()) {
    if (d.code == code) {
      return true;
    }
  }
  return false;
}

TEST(BitwidthRange, MinimalUnsignedWidths) {
  EXPECT_EQ(Bitwidth_range(0, 0).get_ubits(), 1);
  EXPECT_EQ(Bitwidth_range(0, 1).get_ubits(), 1);
  EXPECT_EQ(Bitwidth_range(0, 2).get_ubits(), 2);
  EXPECT_EQ(Bitwidth_range(0, 7).get_ubits(), 3);
  EXPECT_EQ(Bitwidth_range(0, 8).get_ubits(), 4);

  Bitwidth_range wide;
  wide.set_ubits_range(128);
  EXPECT_EQ(wide.get_ubits(), 128);
}

TEST(BitwidthRange, UnsignedUnknownKeepsPayloadWidthWhenMerged) {
  for (const auto& [literal, payload_bits] : {
           std::pair{      "0ub?", 1},
           std::pair{"0ub???????", 7}
  }) {
    const auto unknown = Dlop::from_pyrope(literal);
    Bitwidth_range range(*unknown);
    EXPECT_EQ(range.get_ubits(), payload_bits);

    Bitwidth_range declared;
    declared.set_ubits_range(payload_bits);
    range.set_wider_range(declared);
    EXPECT_EQ(range.get_ubits(), payload_bits) << literal << " gained a data bit when merged with its declared range";
  }
}

TEST(BitwidthRange, WideBoundsRemainStableWhenMerged) {
  for (int bits : {61, 62, 63, 64, 80, 128}) {
    Bitwidth_range unsign;
    unsign.set_ubits_range(bits);
    Bitwidth_range sign;
    sign.set_sbits_range(bits);
    for (int repeat = 0; repeat < 3; ++repeat) {
      EXPECT_EQ(unsign.get_ubits(), bits);
      EXPECT_EQ(unsign.get_sbits(), bits + 1);
      EXPECT_TRUE(unsign.get_max().eq_op(*Dlop::get_mask_value(bits))->is_known_true());
      EXPECT_TRUE(unsign.get_min().is_known_zero());
      EXPECT_EQ(sign.get_sbits(), bits);
      EXPECT_TRUE(sign.get_max().eq_op(*Dlop::get_mask_value(bits - 1))->is_known_true());
      EXPECT_TRUE(sign.get_min().eq_op(*Dlop::get_neg_mask_value(bits - 1))->is_known_true());
      unsign.set_wider_range(unsign);
      sign.set_wider_range(sign);
    }
  }
  Bitwidth_range mixed(*Dlop::create_integer(-1), *Dlop::get_mask_value(80));
  EXPECT_TRUE(mixed.get_min().eq_op(*Dlop::create_integer(-1))->is_known_true());
  EXPECT_EQ(mixed.get_sbits(), 81);
}

// A Sum fed by two graph inputs that carry NO declared width: bitwidth cannot
// derive a range, so the Sum driver pin stays unbounded (bits == 0) and
// report_unbounded() must surface a `bitwidth-unbounded` warning.
TEST(BitwidthUnbounded, WarnsOnUnboundedDriverPin) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_unbounded");
  gio->add_input("a", 1);  // no set_bits -> declared width stays 0
  gio->add_input("b", 2);
  gio->add_output("o", 3);
  auto g = gio->create_graph();

  auto sum = livehd::graph_util::create_typed_node(*g, Ntype_op::Sum);  // no bits
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(sum, 1));
  sum.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  auto& sink = livehd::diag::sink();
  sink.clear();
  sink.set_jsonl_path("off");
  sink.set_human_stderr(false);

  Bitwidth bw(/*max_iterations=*/3);
  bw.do_trans(g);

  EXPECT_TRUE(has_unbounded_warning(sink)) << "expected a bitwidth-unbounded warning for the unbounded Sum pin";
  sink.clear();
}

// A fully-typed design must NOT produce a bitwidth-unbounded warning.
TEST(BitwidthUnbounded, NoWarnWhenAllBounded) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_bounded");
  gio->add_input("a", 1);
  gio->set_bits("a", 8);
  gio->add_input("b", 2);
  gio->set_bits("b", 8);
  gio->add_output("o", 3);
  gio->set_bits("o", 8);
  auto g = gio->create_graph();

  auto sum = livehd::graph_util::create_typed_node(*g, Ntype_op::Sum, 8);
  livehd::graph_util::set_sbits(sum.create_driver_pin(0), 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(sum, 1));
  sum.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  auto& sink = livehd::diag::sink();
  sink.clear();
  sink.set_jsonl_path("off");
  sink.set_human_stderr(false);

  Bitwidth bw(/*max_iterations=*/3);
  bw.do_trans(g);

  EXPECT_FALSE(has_unbounded_warning(sink)) << "a fully-typed design must not warn about unbounded pins";
  sink.clear();
}

// The settled-range rewrite replaces replicated bits with Mux(bit, 0, mask)
// after inference has finished. The replacement must carry its own bound.
TEST(BitwidthUnbounded, BroadcastRewritePublishesItsWidth) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_broadcast");
  auto io = lib.create_io("broadcast");
  io->add_input("a", 1);
  io->set_bits("a", 8);
  io->set_unsign("a", true);
  io->add_output("o", 2);
  io->set_bits("o", 12);
  auto g = io->create_graph();
  auto bit = gu::create_typed_node(*g, Ntype_op::Get_mask);
  gu::connect_mask_operands(bit, g->get_input_pin("a"), 0, 1);
  auto broadcast = gu::create_typed_node(*g, Ntype_op::Or);
  for (int position = 0; position < 12; ++position) {
    auto shift = gu::create_typed_node(*g, Ntype_op::SHL);
    bit.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(shift, "a"));
    gu::create_const(*g, *Dlop::create_integer(position)).connect_sink(gu::setup_sink_by_name(shift, "b"));
    shift.create_driver_pin(0).connect_sink(gu::append_sink_operand(broadcast, Ntype_op::Or, 0));
  }
  broadcast.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  auto& sink = livehd::diag::sink();
  sink.clear();
  sink.set_jsonl_path("off");
  sink.set_human_stderr(false);

  Bitwidth(3).do_trans(g);

  const auto result = g->get_output_pin("o").get_driver_pin();
  ASSERT_FALSE(result.is_invalid());
  EXPECT_EQ(gu::type_op_of(result.get_master_node()), Ntype_op::Mux);
  EXPECT_EQ(gu::bits_of(result), 12);
  EXPECT_TRUE(gu::is_unsign(result));
  auto mux = result.get_master_node();
  EXPECT_EQ(mux.get_sink_pin(0).get_driver_pin(), bit.get_driver_pin(0));
  EXPECT_TRUE(gu::const_of(mux.get_sink_pin(1).get_driver_pin()).is_known_zero());
  EXPECT_EQ(gu::const_of(mux.get_sink_pin(2).get_driver_pin()).to_just_i64(), 0xfff);
  EXPECT_FALSE(has_unbounded_warning(sink));
  sink.clear();
}

TEST(BitwidthInfer, SignedProductKeepsCrossZeroRange) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_signed_product");
  gio->add_input("a", 1);
  gio->add_input("b", 2);
  for (auto name : {"a", "b"}) {
    gio->set_bits(name, 4);
    gio->set_unsign(name, false);
  }
  gio->add_output("o", 3);
  auto g = gio->create_graph();
  auto product = gu::create_typed_node(*g, Ntype_op::Mult);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(product, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(product, 0));
  product.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  Bitwidth(10).do_trans(g);
  EXPECT_FALSE(gu::is_unsign(product.get_driver_pin(0)));
  EXPECT_EQ(gu::bits_of(product.get_driver_pin(0)), 8);  // [-56,64], not [49,64]
}

// A body-less child (a blackbox stub, a Liberty cell) has an interface but no graph. Its declared output width
// still seeds the instance output: `~pcie_us.x` reached pass.formal unsized on litepci.
TEST(BitwidthInfer, BlackboxInstanceOutputSeedsItsReaders) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto stub = lib.create_io("bw_blackbox_stub");
  stub->add_input("i", 1);
  stub->set_bits("i", 1);
  stub->add_output("x", 2);
  stub->set_bits("x", 4);
  stub->set_unsign("x", true);
  auto gio = lib.create_io("bw_blackbox_reader");
  gio->add_input("a", 1);
  gio->set_bits("a", 1);
  gio->add_output("o", 2);
  auto g = gio->create_graph();
  auto inst = gu::create_typed_node(*g, Ntype_op::Sub);
  inst.set_subnode(stub);
  ASSERT_EQ(inst.get_subnode_graph(), nullptr);
  g->get_input_pin("a").connect_sink(inst.create_sink_pin("i"));
  auto inv = gu::create_typed_node(*g, Ntype_op::Not);
  inst.create_driver_pin("x").connect_sink(gu::setup_sink_pid(inv, 0));
  inv.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  Bitwidth(10).do_trans(g);
  EXPECT_EQ(gu::bits_of(inv.get_driver_pin(0)), 5);  // ~[0,15] = [-16,-1]: signed 5 bits
}

TEST(BitwidthInfer, MaskDoesNotFoldNonmonotoneInterval) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_nonmonotone_mask");
  gio->add_input("a", 1);
  gio->set_bits("a", 1);
  gio->set_unsign("a", true);
  gio->add_output("o", 2);
  gio->set_bits("o", 1);
  auto g = gio->create_graph();
  auto sum = gu::create_typed_node(*g, Ntype_op::Sum);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  auto one = gu::create_const(*g, *Dlop::create_integer(1));
  one.connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  auto mask = gu::create_typed_node(*g, Ntype_op::Get_mask);
  sum.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(mask, "a"));
  gu::connect_bit_range(mask, 0, 1);
  mask.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  Bitwidth(10).do_trans(g);
  EXPECT_FALSE(mask.is_invalid());
  EXPECT_EQ(gu::bits_of(mask.get_driver_pin(0)), 1);
  EXPECT_TRUE(gu::is_unsign(mask.get_driver_pin(0)));
}

// A Memory port address must be PROVEN inside [0, size), whichever front end
// built the graph: a 128-bit address into 8 entries is a compile error (the
// programmer masks or bounds it), not a run-time out-of-range read.
namespace {
std::shared_ptr<hhds::Graph> mem_graph_with_address(std::string_view name, uint32_t addr_bits, int64_t size) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io(name);
  gio->add_input("addr", 1);
  gio->set_bits("addr", addr_bits);
  gio->set_unsign("addr", true);
  gio->add_output("q", 2);
  gio->set_bits("q", 7);
  auto g = gio->create_graph();

  auto mem = livehd::graph_util::create_typed_node(*g, Ntype_op::Memory);
  g->get_input_pin("addr").connect_sink(livehd::graph_util::setup_sink_by_name(mem, "addr"));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(7)).connect_sink(livehd::graph_util::setup_sink_by_name(mem, "bits"));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(size)).connect_sink(livehd::graph_util::setup_sink_by_name(mem, "size"));
  auto q = mem.create_driver_pin(0);
  livehd::graph_util::set_bits(q, 7);
  q.connect_sink(g->get_output_pin("q"));
  return g;
}
}  // namespace

TEST(BitwidthMemory, WideDynamicAddressIsACompileError) {
  auto g = mem_graph_with_address("bw_mem_wide_address", 128, 8);

  auto& sink = livehd::diag::sink();
  sink.clear();
  sink.set_jsonl_path("off");
  sink.set_human_stderr(false);

  Bitwidth bw(/*max_iterations=*/10);
  EXPECT_THROW(bw.do_trans(g), std::runtime_error);
  EXPECT_TRUE(has_diag_code(sink, "mem-address-overflow"));
  EXPECT_FALSE(has_diag_code(sink, "mem-size-limit"));
  sink.clear();
}

TEST(BitwidthMemory, AddressThatFitsTheSizeIsAccepted) {
  auto g = mem_graph_with_address("bw_mem_fitting_address", 3, 8);

  auto& sink = livehd::diag::sink();
  sink.clear();
  sink.set_jsonl_path("off");
  sink.set_human_stderr(false);

  Bitwidth bw(/*max_iterations=*/10);
  bw.do_trans(g);
  EXPECT_FALSE(has_diag_code(sink, "mem-address-overflow"));
  sink.clear();
}

// State is a finite-width assignment boundary.  Its D expression may need an
// extra carry bit, but rerunning bitwidth must retain the already
// materialized Q width instead of silently widening the register.
TEST(BitwidthState, PrestampedFlopKeepsDeclaredWidth) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_flop_declared_width");
  gio->add_input("d", 1);
  gio->set_bits("d", 4);
  gio->set_unsign("d", true);
  gio->add_output("q", 2);
  gio->set_bits("q", 3);
  auto g = gio->create_graph();

  auto flop = livehd::graph_util::create_typed_node(*g, Ntype_op::Flop);
  g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_by_name(flop, "din"));
  auto q = flop.create_driver_pin(0);
  livehd::graph_util::set_ubits(q, 3);
  q.connect_sink(g->get_output_pin("q"));

  Bitwidth bw(/*max_iterations=*/10);
  bw.do_trans(g);
  EXPECT_EQ(livehd::graph_util::bits_of(flop.create_driver_pin(0)), 3) << "a pre-sized flop is a three-bit truncation boundary";
}

// Preserve the existing inference path for genuinely unsized state.
TEST(BitwidthState, UnsizedFlopInfersFromDin) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_flop_inferred_width");
  gio->add_input("d", 1);
  gio->set_bits("d", 4);
  gio->set_unsign("d", true);
  gio->add_output("q", 2);
  auto g = gio->create_graph();

  auto flop = livehd::graph_util::create_typed_node(*g, Ntype_op::Flop);
  g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_by_name(flop, "din"));
  flop.create_driver_pin(0).connect_sink(g->get_output_pin("q"));

  Bitwidth bw(/*max_iterations=*/10);
  bw.do_trans(g);
  EXPECT_EQ(livehd::graph_util::bits_of(flop.create_driver_pin(0)), 4) << "an unsized flop still inherits its D width";
}

struct Output_shift {
  std::shared_ptr<hhds::Graph> graph;
  hhds::Node_class shift;
};

Output_shift output_shift(const char* name, int output_bits, bool data_unsigned = true, int data_bits = 1024) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io(name);
  gio->add_input("data", 1);
  gio->set_bits("data", data_bits);
  gio->set_unsign("data", data_unsigned);
  gio->add_input("sel", 2);
  gio->set_bits("sel", 4);
  gio->set_unsign("sel", true);
  gio->add_output("o", 3);
  gio->set_bits("o", output_bits);
  gio->set_unsign("o", true);
  auto g = gio->create_graph();
  auto sra = livehd::graph_util::create_typed_node(*g, Ntype_op::SRA);
  g->get_input_pin("data").connect_sink(livehd::graph_util::setup_sink_by_name(sra, "a"));
  g->get_input_pin("sel").connect_sink(livehd::graph_util::setup_sink_by_name(sra, "b"));
  sra.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  return {g, sra};
}

TEST(BitwidthOutputs, NarrowUnsignedShiftAndKeepFullInput) {
  auto [g, sra] = output_shift("bw_output_shift_unsigned", 64);
  auto result = sra.create_driver_pin(0);
  // Start with a stale signed hint to ensure width and sign are set together.
  livehd::graph_util::set_sbits(result, 1024);
  Bitwidth bw(10);
  for (int i = 0; i < 2; ++i) {
    bw.do_trans(g);
    EXPECT_EQ(livehd::graph_util::bits_of(result), 64);
    EXPECT_TRUE(livehd::graph_util::is_unsign(result));
    EXPECT_EQ(g->get_io()->get_bits("data"), 1024);
    EXPECT_TRUE(g->get_io()->is_unsign("data"));
    EXPECT_EQ(g->get_io()->get_bits("o"), 64);
  }
}

TEST(BitwidthOutputs, NarrowSignedShiftWithoutChangingItsSign) {
  auto [g, sra] = output_shift("bw_output_shift_signed", 4, false, 16);
  auto result = sra.create_driver_pin(0);
  livehd::graph_util::set_ubits(result, 16);
  Bitwidth bw(10);
  bw.do_trans(g);
  EXPECT_EQ(livehd::graph_util::bits_of(result), 4);
  EXPECT_FALSE(livehd::graph_util::is_unsign(result));
  EXPECT_TRUE(g->get_io()->is_unsign("o")) << "the output declaration is independent of the producer sign";
}

TEST(BitwidthOutputs, WidestOutputWinsRegardlessOfConnectionOrder) {
  for (bool wide_first : {false, true}) {
    auto [g, sra] = output_shift(wide_first ? "bw_output_wide_first" : "bw_output_narrow_first", wide_first ? 128 : 64);
    g->get_io()->add_output("other", 4);
    g->get_io()->set_bits("other", wide_first ? 64 : 128);
    auto result = sra.create_driver_pin(0);
    result.connect_sink(g->get_output_pin("other"));
    Bitwidth bw(10);
    bw.do_trans(g);
    EXPECT_EQ(livehd::graph_util::bits_of(result), 128);
    EXPECT_TRUE(livehd::graph_util::is_unsign(result));
  }
}

TEST(BitwidthOutputs, InternalConsumerKeepsHighBits) {
  auto [g, sra] = output_shift("bw_output_internal_consumer", 8, true, 32);
  g->get_io()->add_output("high", 4);
  g->get_io()->set_bits("high", 8);
  auto high = livehd::graph_util::create_typed_node(*g, Ntype_op::SRA);
  auto result = sra.create_driver_pin(0);
  result.connect_sink(livehd::graph_util::setup_sink_by_name(high, "a"));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(24)).connect_sink(livehd::graph_util::setup_sink_by_name(high, "b"));
  high.create_driver_pin(0).connect_sink(g->get_output_pin("high"));
  Bitwidth bw(10);
  bw.do_trans(g);
  EXPECT_EQ(livehd::graph_util::bits_of(result), 32) << "high consumes bits that the narrow output does not observe";
  EXPECT_EQ(livehd::graph_util::bits_of(high.create_driver_pin(0)), 8);
}

TEST(BitwidthOutputs, UnsizedOutputDoesNotConstrainProducer) {
  auto [g, sra] = output_shift("bw_output_unsized", 8, true, 32);
  g->get_io()->add_output("unsized", 4);
  auto result = sra.create_driver_pin(0);
  result.connect_sink(g->get_output_pin("unsized"));
  Bitwidth bw(10);
  bw.do_trans(g);
  EXPECT_EQ(livehd::graph_util::bits_of(result), 32);
}

TEST(BitwidthOutputs, OutputLimitDoesNotWidenSmallRange) {
  auto [g, sra] = output_shift("bw_output_small_range", 64, true, 8);
  Bitwidth bw(10);
  bw.do_trans(g);
  auto result = sra.create_driver_pin(0);
  EXPECT_EQ(livehd::graph_util::bits_of(result), 8);
  EXPECT_TRUE(livehd::graph_util::is_unsign(result));
}

TEST(BitwidthInfer, GetMaskClearsStaleSignedHint) {
  auto [g, unused_shift] = output_shift("bw_signed_mask_landing", 16, true, 16);
  unused_shift.del_node();
  auto mask = livehd::graph_util::create_typed_node(*g, Ntype_op::Get_mask);
  g->get_input_pin("data").connect_sink(livehd::graph_util::setup_sink_by_name(mask, "a"));
  livehd::graph_util::connect_bit_range(mask, 0, 8);
  auto result = mask.create_driver_pin(0);
  livehd::graph_util::set_sbits(result, 8);
  result.connect_sink(g->get_output_pin("o"));
  Bitwidth bw(10);
  for (int i = 0; i < 2; ++i) {
    bw.do_trans(g);
    EXPECT_EQ(livehd::graph_util::bits_of(result), 8);
    EXPECT_TRUE(livehd::graph_util::is_unsign(result));
  }
}

TEST(BitwidthInfer, SextReinterpretsUnsignedMask) {
  auto [g, unused_shift] = output_shift("bw_mask_then_sext", 16, true, 16);
  unused_shift.del_node();
  auto mask = livehd::graph_util::create_typed_node(*g, Ntype_op::Get_mask);
  g->get_input_pin("data").connect_sink(livehd::graph_util::setup_sink_by_name(mask, "a"));
  // Bits [1,9): a LOW window [0,w) under a Sext keeping b <= w bits is
  // redundant and cprop's Sext fold (which bitwidth's rewrite applies) would
  // bypass it, leaving no mask pin to check.
  livehd::graph_util::connect_bit_range(mask, 1, 9);
  auto pattern = mask.create_driver_pin(0);
  livehd::graph_util::set_ubits(pattern, 8);
  auto sext = livehd::graph_util::create_typed_node(*g, Ntype_op::Sext);
  pattern.connect_sink(livehd::graph_util::setup_sink_by_name(sext, "a"));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(8)).connect_sink(livehd::graph_util::setup_sink_by_name(sext, "b"));
  auto result = sext.create_driver_pin(0);
  livehd::graph_util::set_sbits(result, 8);
  result.connect_sink(g->get_output_pin("o"));
  Bitwidth bw(10);
  for (int i = 0; i < 2; ++i) {
    bw.do_trans(g);
    EXPECT_EQ(livehd::graph_util::bits_of(pattern), 8);
    EXPECT_TRUE(livehd::graph_util::is_unsign(pattern));
    EXPECT_EQ(livehd::graph_util::bits_of(result), 8);
    EXPECT_FALSE(livehd::graph_util::is_unsign(result));
    EXPECT_FALSE(sext.is_invalid());
  }
}

// Exercise the per-op value-range processors directly. Frontends may stamp
// conservative widths on these nodes, but those annotations are caches rather
// than finite-width operation contracts and must not suppress inference.

[[nodiscard]] static std::shared_ptr<hhds::Graph> bounded_inputs(const char* name, int abits, int bbits) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io(name);
  gio->add_input("a", 1);
  gio->set_bits("a", abits);
  gio->add_input("b", 2);
  gio->set_bits("b", bbits);
  gio->add_output("o", 3);
  return gio->create_graph();
}

[[nodiscard]] static int32_t run_and_read_driver(const std::shared_ptr<hhds::Graph>& g, hhds::Node_class& op) {
  auto& sink = livehd::diag::sink();
  sink.clear();
  sink.set_jsonl_path("off");
  sink.set_human_stderr(false);

  Bitwidth bw(/*max_iterations=*/10);
  bw.do_trans(g);

  int32_t bits = livehd::graph_util::bits_of(op.create_driver_pin(0));
  sink.clear();
  return bits;
}

// Mult of u8 * u4: multiplication widens, so the inferred product width must
// exceed the wider 8-bit operand and stay bounded by the 8+4 magnitude sum.
TEST(BitwidthInfer, MultProductWidth) {
  auto g = bounded_inputs("bw_mult", 8, 4);
  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::Mult);  // no bits
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(op, 1));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  int32_t bits = run_and_read_driver(g, op);
  EXPECT_GT(bits, 8) << "process_mult must widen past the 8-bit operand";
  EXPECT_LE(bits, 13) << "process_mult width must stay within the 8+4 magnitude + sign envelope";
}

// Subtraction: `as` (pid 0) adds and `bs` (pid 1) subtracts. `bounded_inputs`
// leaves the decls SIGNED, so two 8-bit inputs each span [-128..127] and a-b
// spans [-255..255]: 9 signed bits.
//
// The node used to not survive at all. process_sum accumulated into a DEFAULT-CONSTRUCTED Dlop, which
// is Type::Invalid, and Dlop arithmetic returns nil for a non-numeric operand,
// so both bounds came out nil; Bitwidth_range then read the nil pair back as
// the range [0..0] and adjust_bw const-folded the whole adder to zero. Nothing
// hit it before because every front end stamps a width on its Sum nodes, which
// takes bw_pass's "pin already has bits" early-exit.
TEST(BitwidthInfer, SumSubtractSurvivesAndKeepsWidth) {
  auto g = bounded_inputs("bw_sum", 8, 8);
  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::Sum);  // no bits
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(op, 1));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  int32_t bits = run_and_read_driver(g, op);
  EXPECT_EQ(livehd::graph_util::type_op_of(op), Ntype_op::Sum) << "an unsized Sum must not be const-folded away";
  EXPECT_EQ(bits, 9) << "a-b over [-128..127] spans [-255..255], which is 9 signed bits";
}

// Addition widens too: `as` is a multi-driver sink, so both operands land on
// pid 0 and a+b over [-128..127] spans [-256..254] -- 9 signed bits.
TEST(BitwidthInfer, SumAddWidens) {
  auto g = bounded_inputs("bw_sum_add", 8, 8);
  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::Sum);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  int32_t bits = run_and_read_driver(g, op);
  EXPECT_EQ(livehd::graph_util::type_op_of(op), Ntype_op::Sum) << "an unsized Sum must not be const-folded away";
  EXPECT_EQ(bits, 9) << "a+b of two 8-bit signed values needs 9 signed bits";
}

// A CONSTANT operand must not block inference. Constants are driver pins on
// the CONST_NODE singleton, which no class traversal ever emits (hhds
// graph.hpp), so their range has to be seeded when they are met as an operand;
// before that seed existed process_sum and friends bailed and `x + 1` was
// uninferable even with x fully bounded.
TEST(BitwidthInfer, SumWithConstantOperand) {
  auto g = bounded_inputs("bw_sum_const", 8, 8);
  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::Sum);  // no bits
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(1)).connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  int32_t bits = run_and_read_driver(g, op);
  EXPECT_EQ(livehd::graph_util::type_op_of(op), Ntype_op::Sum) << "an unsized Sum must not be const-folded away";
  EXPECT_EQ(bits, 9) << "a+1 over [-128..127] spans [-127..128]: 9 signed bits";
}

// Same for Mult, which takes the other constant-blind path.
TEST(BitwidthInfer, MultWithConstantOperand) {
  auto g = bounded_inputs("bw_mult_const", 8, 8);
  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::Mult);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(2)).connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_GT(run_and_read_driver(g, op), 8) << "a*2 over [-128..127] spans [-256..254]: wider than 8 bits";
}

// ...and for Mux, whose data arms take the same lookup.
TEST(BitwidthInfer, MuxWithConstantArm) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_mux_const");
  gio->add_input("sel", 1);
  gio->set_bits("sel", 1);
  gio->add_input("d0", 2);
  gio->set_bits("d0", 8);
  gio->add_output("o", 3);
  auto g = gio->create_graph();

  auto mux = livehd::graph_util::create_typed_node(*g, Ntype_op::Mux);
  g->get_input_pin("sel").connect_sink(livehd::graph_util::setup_sink_pid(mux, 0));
  g->get_input_pin("d0").connect_sink(livehd::graph_util::setup_sink_pid(mux, 1));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(0)).connect_sink(livehd::graph_util::setup_sink_pid(mux, 2));
  mux.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_GE(run_and_read_driver(g, mux), 8) << "a mux with one constant arm must still infer the data-arm width";
}

// Slang can conservatively stamp a mux with the width of an enclosing
// expression.  Internal mux semantics are unbounded and its selector does not
// contribute to the result width, so two boolean-valued constant arms must
// replace that stale annotation with their exact [0..1] range.
TEST(BitwidthInfer, PrestampedMuxIsReinferredFromDataArms) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_mux_prestamped");
  gio->add_input("sel", 1);
  gio->set_bits("sel", 1);
  gio->add_output("o", 2);
  auto g = gio->create_graph();

  auto mux = livehd::graph_util::create_typed_node(*g, Ntype_op::Mux, 66);
  g->get_input_pin("sel").connect_sink(livehd::graph_util::setup_sink_pid(mux, 0));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(0)).connect_sink(livehd::graph_util::setup_sink_pid(mux, 1));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(1)).connect_sink(livehd::graph_util::setup_sink_pid(mux, 2));
  mux.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_EQ(run_and_read_driver(g, mux), 1) << "the mux range [0..1] is an unsigned one-bit value";
}

// Get_mask over a SIGNED input must keep every selected bit. `a` declared 3
// signed bits spans [-4..3]; masking with 0b111 zero-extends, so the result
// spans [0..7] and needs exactly 3 unsigned bits.
TEST(BitwidthInfer, GetMaskKeepsEverySelectedBitOfSignedInput) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_getmask_signed");
  gio->add_input("a", 1);
  gio->set_bits("a", 3);
  gio->set_unsign("a", false);  // signed: [-4..3]
  gio->add_output("o", 2);
  auto g = gio->create_graph();

  auto gm = livehd::graph_util::create_typed_node(*g, Ntype_op::Get_mask);  // no bits
  livehd::graph_util::setup_sink_by_name(gm, "a").connect_driver(g->get_input_pin("a"));
  livehd::graph_util::connect_bit_range(gm, 0, 3);
  gm.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_EQ(run_and_read_driver(g, gm), 3) << "a & 0b111 over [-4..3] spans [0..7]: u3";
}

// Same shape with an UNSIGNED declaration. A PORT's declared `bits` is the
// LITERAL bus width, so `input [2:0]` spans [0..7] -- masking with 0b111 is the
// identity and the result is still u3.
TEST(BitwidthInfer, GetMaskOverUnsignedInputKeepsWidth) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_getmask_unsigned");
  gio->add_input("a", 1);
  gio->set_bits("a", 3);
  gio->set_unsign("a", true);  // unsigned: [0..7]
  gio->add_output("o", 2);
  auto g = gio->create_graph();

  auto gm = livehd::graph_util::create_typed_node(*g, Ntype_op::Get_mask);
  livehd::graph_util::setup_sink_by_name(gm, "a").connect_driver(g->get_input_pin("a"));
  livehd::graph_util::connect_bit_range(gm, 0, 3);
  gm.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  Bitwidth bw(10);
  bw.do_trans(g);
  EXPECT_TRUE(gm.is_invalid());
  const auto drivers = g->get_output_pin("o").get_driver_pins();
  ASSERT_EQ(drivers.size(), 1);
  EXPECT_EQ(drivers.front(), g->get_input_pin("a"));
  EXPECT_EQ(gio->get_bits("a"), 3) << "the forwarded unsigned port still spans [0..7]: u3";
}

// The tup_in_port shape: `get_mask(a, 0b111) + 1` where `a` is 3 signed bits.
// The mask yields [0..7], so the sum spans [1..8] and needs u4.
TEST(BitwidthInfer, MaskedInputPlusOneKeepsCarry) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_mask_plus1");
  gio->add_input("a", 1);
  gio->set_bits("a", 3);
  gio->set_unsign("a", false);  // signed: [-4..3]
  gio->add_output("o", 2);
  auto g = gio->create_graph();

  auto gm = livehd::graph_util::create_typed_node(*g, Ntype_op::Get_mask);
  livehd::graph_util::setup_sink_by_name(gm, "a").connect_driver(g->get_input_pin("a"));
  livehd::graph_util::connect_bit_range(gm, 0, 3);

  auto sum = livehd::graph_util::create_typed_node(*g, Ntype_op::Sum);
  gm.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(1)).connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  sum.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  int32_t bits = run_and_read_driver(g, sum);
  EXPECT_EQ(livehd::graph_util::bits_of(gm.create_driver_pin(0)), 3) << "a & 0b111 over [-4..3] spans [0..7]";
  EXPECT_EQ(bits, 4) << "[0..7] + 1 spans [1..8], which needs u4";
}

// The full tup_in_port chain: Get_mask(a,0b111) -> Sext(.,5) -> +1. The mask
// yields [0..7], the Sext is a no-op on a non-negative source, so the sum still
// spans [1..8] and needs u4. process_sext BYPASSES and deletes a
// Sext whose source already fits `sign_max`; the sum must be sized from the
// surviving source either way.
TEST(BitwidthInfer, MaskThenSextThenPlusOneKeepsCarry) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_mask_sext_plus1");
  gio->add_input("a", 1);
  gio->set_bits("a", 3);
  gio->set_unsign("a", false);  // signed: [-4..3]
  gio->add_output("o", 2);
  auto g = gio->create_graph();

  auto gm = livehd::graph_util::create_typed_node(*g, Ntype_op::Get_mask);
  livehd::graph_util::setup_sink_by_name(gm, "a").connect_driver(g->get_input_pin("a"));
  livehd::graph_util::connect_bit_range(gm, 0, 3);

  auto sx = livehd::graph_util::create_typed_node(*g, Ntype_op::Sext);
  livehd::graph_util::setup_sink_by_name(sx, "a").connect_driver(gm.create_driver_pin(0));
  livehd::graph_util::setup_sink_by_name(sx, "b").connect_driver(livehd::graph_util::create_const(*g, *Dlop::create_integer(5)));

  auto sum = livehd::graph_util::create_typed_node(*g, Ntype_op::Sum);
  sx.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(1)).connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  sum.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  int32_t bits = run_and_read_driver(g, sum);
  EXPECT_EQ(bits, 4) << "[0..7] sign-extended then +1 spans [1..8]: u4";
}

// Reinterpret the complete signed 8-bit port as unsigned: [-128,127] maps
// into [0,255], so adding one needs nine unsigned bits. The bound must include
// 255, even though both 128 and 255 have the same significant-bit width.
TEST(BitwidthInfer, AllOnesMaskOverSignedPortKeepsFullRange) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_allones_mask");
  gio->add_input("x", 1);
  gio->set_bits("x", 8);
  gio->set_unsign("x", false);  // signed: [-128..127]
  gio->add_output("o", 2);
  auto g = gio->create_graph();

  auto gm = livehd::graph_util::create_typed_node(*g, Ntype_op::Get_mask);
  livehd::graph_util::setup_sink_by_name(gm, "a").connect_driver(g->get_input_pin("x"));
  livehd::graph_util::connect_bit_range(gm, 0, 8);

  auto sum = livehd::graph_util::create_typed_node(*g, Ntype_op::Sum);
  gm.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(1)).connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  sum.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  int32_t bits = run_and_read_driver(g, sum);
  EXPECT_EQ(bits, 9) << "[0..255] + 1 spans [1..256], which needs u9";
}

// A VARIABLE arithmetic right shift. `a` is a fixed constant-like range and the
// shift amount spans [1..4], so `a >> n` spans [a>>4 .. a>>1]. Shifting BOTH
// bounds by the smallest amount collapses the range to one point, and adjust_bw
// then const-folds the SRA away entirely -- which is what turned
// `packed_assign`'s array select into a constant.
TEST(BitwidthInfer, VariableSraKeepsRangeAndSurvives) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_sra_var");
  gio->add_input("n", 1);
  gio->set_bits("n", 3);
  gio->set_unsign("n", true);  // [0..7]
  gio->add_output("o", 2);
  auto g = gio->create_graph();

  // shift amount = (n & 3) + 1  -> [1..4], strictly positive
  auto nm = livehd::graph_util::create_typed_node(*g, Ntype_op::Get_mask);
  livehd::graph_util::setup_sink_by_name(nm, "a").connect_driver(g->get_input_pin("n"));
  livehd::graph_util::connect_bit_range(nm, 0, 2);
  auto amt = livehd::graph_util::create_typed_node(*g, Ntype_op::Sum);
  nm.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(amt, 0));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(1)).connect_sink(livehd::graph_util::setup_sink_pid(amt, 0));

  auto sra = livehd::graph_util::create_typed_node(*g, Ntype_op::SRA);
  livehd::graph_util::setup_sink_by_name(sra, "a").connect_driver(livehd::graph_util::create_const(*g, *Dlop::create_integer(9345)));
  livehd::graph_util::setup_sink_by_name(sra, "b").connect_driver(amt.create_driver_pin(0));
  sra.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  int32_t bits = run_and_read_driver(g, sra);
  EXPECT_EQ(livehd::graph_util::type_op_of(sra), Ntype_op::SRA) << "a variable-amount SRA spans a real range and must not be const-folded";
  EXPECT_GT(bits, 0);
}

// Not's value contract is ~x == -x-1 (see process_not), so Not over a {0,1}
// boolean spans {-1,-2}: 2 SIGNED bits, and NEVER zero. This lock exists
// because tolg's not1() used to spell LOGICAL negation as a bitwise Not with a
// hand-stamped 1-bit unsigned attr -- annotation truncation that only cgen's
// declared-width clip turned back into a boolean. When bitfuzz stripped the
// stamp, the honest [-2,-1] came back, `if (not_56)` went always-true, and a
// memory wrote on every cycle regardless of its enable
// (tests/equiv/comb_array_const_index_read). The fix is in tolg (EQ-against-0,
// the landed rule); do NOT "fix" it here by making Not of a boolean stay
// 1-bit -- that would re-introduce attrs-carry-semantics and break the
// documented ~x == -x-1 contract abc and the LEC encoder both rely on.
TEST(BitwidthInfer, NotOfBooleanIsTwoBitSignedNeverZero) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_not_bool");
  gio->add_input("a", 1);
  gio->set_bits("a", 8);
  gio->add_input("b", 2);
  gio->set_bits("b", 8);
  gio->add_output("o", 3);
  auto g = gio->create_graph();

  auto cmp = livehd::graph_util::create_typed_node(*g, Ntype_op::LT);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(cmp, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(cmp, 1));

  auto nt = livehd::graph_util::create_typed_node(*g, Ntype_op::Not);
  cmp.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(nt, 0));
  nt.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_EQ(run_and_read_driver(g, nt), 2) << "~{0,1} spans {-2,-1}: 2 signed bits";
  EXPECT_FALSE(livehd::graph_util::is_unsign(nt.create_driver_pin(0))) << "Not of a boolean is always negative -- it is NOT a logical negation";
}

// Or of two 1-bit SIGNED values. Each spans [-1..0] (get_sbits 1); the old
// process_bit_or pinned the result's max at 0, which is unsound. It must infer
// a bounded width instead.
TEST(BitwidthInfer, BitOrOfOneBitSignedValues) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_or_1bit_signed");
  gio->add_input("a", 1);
  gio->set_bits("a", 1);
  gio->set_unsign("a", false);  // signed 1 bit: [-1..0]
  gio->add_input("b", 2);
  gio->set_bits("b", 1);
  gio->set_unsign("b", false);
  gio->add_output("o", 3);
  auto g = gio->create_graph();

  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::Or);  // no bits
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_EQ(run_and_read_driver(g, op), 1) << "a|b over [-1..0] stays 1 signed bit";
}

// Bitwise XOR of u8 ^ u8: the result spans the wider operand's signed width.
TEST(BitwidthInfer, BitXorWidth) {
  auto g = bounded_inputs("bw_xor", 8, 8);
  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::Xor);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(op, 1));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_GT(run_and_read_driver(g, op), 0) << "process_bit_xor must infer a bounded width";
}

// Bitwise AND of u8 & u4: process_bit_and infers a bounded driver width.
TEST(BitwidthInfer, BitAndWidth) {
  auto g = bounded_inputs("bw_and", 8, 4);
  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::And);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(op, 1));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_GT(run_and_read_driver(g, op), 0) << "process_bit_and must infer a bounded width";
}

// A comparator (LT) produces the unsigned boolean {0, 1} regardless of its
// operands. It must NOT come back as the 1-bit signed {-1, 0}:
// booleans get shifted into position when a `match` is lowered to a one-hot
// selector, and a negative boolean sign-extends over the bits above it.
TEST(BitwidthInfer, ComparatorIsUnsignedBoolean) {
  auto g = bounded_inputs("bw_cmp", 8, 8);
  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::LT);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(op, 1));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_EQ(run_and_read_driver(g, op), 1) << "a boolean is [0..1]: u1";
  EXPECT_TRUE(livehd::graph_util::is_unsign(op.create_driver_pin(0))) << "a comparator result is non-negative; a signed {-1,0} boolean breaks `cmp << k`";
}

// The failure shape that made this matter: a boolean shifted into a one-hot
// position. Under the {0,1} convention `(a<b) << 2` spans [0..4]; under the
// signed {-1,0} one it spans [-4..0], whose sign extension sets every bit above
// bit 2 and destroys the one-hotness of the selector it is OR-ed into.
TEST(BitwidthInfer, ShiftedComparatorStaysNonNegative) {
  auto g = bounded_inputs("bw_cmp_shl", 8, 8);
  auto cmp = livehd::graph_util::create_typed_node(*g, Ntype_op::LT);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(cmp, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(cmp, 1));

  auto shl = livehd::graph_util::create_typed_node(*g, Ntype_op::SHL);
  livehd::graph_util::setup_sink_by_name(shl, "a").connect_driver(cmp.create_driver_pin(0));
  livehd::graph_util::setup_sink_by_name(shl, "b").connect_driver(livehd::graph_util::create_const(*g, *Dlop::create_integer(2)));
  shl.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  (void)run_and_read_driver(g, shl);
  EXPECT_TRUE(livehd::graph_util::is_unsign(shl.create_driver_pin(0))) << "a shifted boolean must stay non-negative";
}

TEST(BitwidthInfer, ZeroLeftShiftCountPreservesData) {
  namespace gu = livehd::graph_util;
  for (const auto value : {0, 1, -5}) {
    const auto name = "bw_shl_zero_" + std::to_string(value);
    auto g = bounded_inputs(name.c_str(), 8, 8);
    auto shl = gu::create_typed_node(*g, Ntype_op::SHL);
    gu::setup_sink_by_name(shl, "a").connect_driver(gu::create_const(*g, *Dlop::create_integer(value)));
    gu::setup_sink_by_name(shl, "b").connect_driver(gu::create_const(*g, *Dlop::create_integer(0)));
    shl.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
    Bitwidth bw(10);
    bw.do_trans(g);
    const auto drivers = g->get_output_pin("o").get_driver_pins();
    ASSERT_EQ(drivers.size(), 1);
    ASSERT_TRUE(drivers.front().is_const());
    EXPECT_EQ(gu::const_of(drivers.front()).to_just_i64(), value);
  }
  auto g = bounded_inputs("bw_shl_zero_variable", 8, 8);
  auto shl = gu::create_typed_node(*g, Ntype_op::SHL);
  gu::setup_sink_by_name(shl, "a").connect_driver(g->get_input_pin("a"));
  gu::setup_sink_by_name(shl, "b").connect_driver(gu::create_const(*g, *Dlop::create_integer(0)));
  shl.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  EXPECT_EQ(run_and_read_driver(g, shl), 8);
  EXPECT_FALSE(shl.is_invalid());
}

// Mux: sink 0 is the selector, sinks 1..N the data arms; the output unions
// the data arms' ranges. Two u8 data arms -> at least 8 bits.
TEST(BitwidthInfer, MuxUnionsDataArms) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_mux");
  gio->add_input("sel", 1);
  gio->set_bits("sel", 1);
  gio->add_input("d0", 2);
  gio->set_bits("d0", 8);
  gio->add_input("d1", 3);
  gio->set_bits("d1", 8);
  gio->add_output("o", 4);
  auto g = gio->create_graph();

  auto mux = livehd::graph_util::create_typed_node(*g, Ntype_op::Mux);  // no bits
  g->get_input_pin("sel").connect_sink(livehd::graph_util::setup_sink_pid(mux, 0));
  g->get_input_pin("d0").connect_sink(livehd::graph_util::setup_sink_pid(mux, 1));
  g->get_input_pin("d1").connect_sink(livehd::graph_util::setup_sink_pid(mux, 2));
  mux.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_GE(run_and_read_driver(g, mux), 8) << "process_mux must union the data-arm widths";
}

// Concat: sinks are interleaved (value, declared-width) pairs, MSB-first. The
// output range is a function of the DECLARED widths alone -- here 3+5 -- and
// not of the lane values, which are two SIGNED ports spanning [-4..3] and
// [-16..15]. Each lane occupies its own window, so the result is u8.
//
// The lane drivers are sized to FIT their windows (3 and 5) because a driver
// wider than its window is now an internal compile error, not a truncation --
// see graph_util::concat_lane_violation and process_concat. A driver may still
// be NARROWER than its window; it sign-extends into it.
//
// The two ways to get the width wrong both look plausible and both miscompile:
// folding the width CONSTANTS in as data operands (they are 3 and 5, so the
// result would look 4 bits wide), or re-deriving a lane's width from its
// driver's bits_of -- which is why the drivers here are deliberately NOT the
// same width as each other.
TEST(BitwidthInfer, ConcatWidthIsSumOfDeclaredLanes) {
  auto g = bounded_inputs("bw_concat", 3, 5);
  auto op = livehd::graph_util::create_typed_node(*g, Ntype_op::Concat);          // no bits
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(op, 0));  // lane 0 value (MSB lane)
  livehd::graph_util::create_const(*g, *Dlop::create_integer(3)).connect_sink(livehd::graph_util::setup_sink_pid(op, 1));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(op, 2));  // lane 1 value (LSB lane)
  livehd::graph_util::create_const(*g, *Dlop::create_integer(5)).connect_sink(livehd::graph_util::setup_sink_pid(op, 3));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  EXPECT_EQ(run_and_read_driver(g, op), 8) << "a concat is exactly the sum of its declared lane widths";
  EXPECT_TRUE(livehd::graph_util::is_unsign(op.create_driver_pin(0))) << "every lane is masked into its own window, so a concat result is never negative";
}

// A sparse pack may have a wide declared lane but a much tighter settled
// value range. Lowering it to SHL must keep that range for narrow consumers.
TEST(BitwidthInfer, SparseConcatShiftPreservesSettledLaneBound) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_sparse_concat_shift");
  auto io = lib.create_io("sparse_concat_shift");
  io->add_input("bit", 1);
  io->set_bits("bit", 1);
  io->set_unsign("bit", true);
  io->add_input("data", 2);
  io->set_bits("data", 8);
  io->set_unsign("data", true);
  io->add_output("out", 3);
  io->set_bits("out", 12);
  auto g = io->create_graph();
  auto constant = [&](int value) { return gu::create_const(*g, *Dlop::create_integer(value)); };
  auto packed = gu::create_typed_node(*g, Ntype_op::Concat);
  g->get_input_pin("bit").connect_sink(gu::setup_sink_pid(packed, 0));
  constant(41).connect_sink(gu::setup_sink_pid(packed, 1));
  constant(0).connect_sink(gu::setup_sink_pid(packed, 2));
  constant(3).connect_sink(gu::setup_sink_pid(packed, 3));
  auto outer = gu::create_typed_node(*g, Ntype_op::Concat);
  packed.create_driver_pin(0).connect_sink(gu::setup_sink_pid(outer, 0));
  constant(4).connect_sink(gu::setup_sink_pid(outer, 1));
  g->get_input_pin("data").connect_sink(gu::setup_sink_pid(outer, 2));
  constant(8).connect_sink(gu::setup_sink_pid(outer, 3));
  outer.create_driver_pin(0).connect_sink(g->get_output_pin("out"));
  ASSERT_NO_THROW(Bitwidth{10}.do_trans(g));
  const auto out = g->get_output_pin("out").get_driver_pin();
  ASSERT_FALSE(out.is_invalid());
  EXPECT_EQ(gu::bits_of(out), 12);
  bool shifted = false;
  for (auto node : g->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Concat) {
      EXPECT_TRUE(gu::concat_lane_violation(gu::concat_lanes(node)).empty());
    } else if (gu::type_op_of(node) == Ntype_op::SHL) {
      shifted = true;
      EXPECT_EQ(gu::bits_of(node.create_driver_pin(0)), 4);
    }
  }
  EXPECT_TRUE(shifted);
}

TEST(BitwidthInfer, LeadingZeroConcatLanesPreserveValueBound) {
  namespace gu = livehd::graph_util;
  for (int zero_lanes : {1, 2}) {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_leading_zero_concat_" + std::to_string(zero_lanes));
    auto io = lib.create_io("leading_zero_concat");
    io->add_input("high", 1);
    io->set_bits("high", 24);
    io->set_unsign("high", true);
    io->add_input("low", 2);
    io->set_bits("low", 1);
    io->set_unsign("low", true);
    io->add_output("out", 3);
    io->set_bits("out", 26);
    auto graph = io->create_graph();
    const auto constant = [&](int value) { return gu::create_const(*graph, *Dlop::create_integer(value)); };
    auto inner = gu::create_typed_node(*graph, Ntype_op::Concat);
    uint32_t port = 0;
    for (int i = 0; i < zero_lanes; ++i) {
      constant(0).connect_sink(inner.create_sink_pin(port++));
      constant(i + 1).connect_sink(inner.create_sink_pin(port++));
    }
    graph->get_input_pin("high").connect_sink(inner.create_sink_pin(port++));
    constant(24).connect_sink(inner.create_sink_pin(port++));
    graph->get_input_pin("low").connect_sink(inner.create_sink_pin(port++));
    constant(1).connect_sink(inner.create_sink_pin(port++));
    auto outer = gu::create_typed_node(*graph, Ntype_op::Concat);
    inner.create_driver_pin(0).connect_sink(outer.create_sink_pin(0));
    constant(25).connect_sink(outer.create_sink_pin(1));
    graph->get_input_pin("low").connect_sink(outer.create_sink_pin(2));
    constant(1).connect_sink(outer.create_sink_pin(3));
    outer.create_driver_pin(0).connect_sink(graph->get_output_pin("out"));
    ASSERT_NO_THROW(Bitwidth{10}.do_trans(graph));
    EXPECT_EQ(gu::bits_of(inner.create_driver_pin(0)), 25);
    EXPECT_EQ(gu::bits_of(graph->get_output_pin("out").get_driver_pin()), 26);
    for (auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Concat) {
        EXPECT_TRUE(gu::concat_lane_violation(gu::concat_lanes(node)).empty());
      }
    }
  }
}

// Padding inside a concat fixes the positions above it. Only the top lane's
// proven zero extension may disappear; a negative top lane needs its full
// two's-complement window because the packed result itself is unsigned.
TEST(BitwidthInfer, ConcatNarrowsOnlyProvenTopPadding) {
  namespace gu = livehd::graph_util;
  for (bool signed_high : {false, true}) {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_concat_top_" + std::to_string(signed_high));
    SCOPED_TRACE(signed_high);
    auto io = lib.create_io("top_padding");
    io->add_input("high", 1);
    io->set_bits("high", 2);
    io->set_unsign("high", !signed_high);
    io->add_input("low", 2);
    io->set_bits("low", 3);
    io->set_unsign("low", true);
    io->add_output("out", 3);
    auto graph = io->create_graph();
    auto concat = gu::create_typed_node(*graph, Ntype_op::Concat);
    const auto constant = [&](int port, int value) { gu::create_const(*graph, *Dlop::create_integer(value)).connect_sink(concat.create_sink_pin(port)); };
    graph->get_input_pin("high").connect_sink(concat.create_sink_pin(0));
    constant(1, 8);
    constant(2, 0);
    constant(3, 40);
    graph->get_input_pin("low").connect_sink(concat.create_sink_pin(4));
    constant(5, 7);
    concat.create_driver_pin(0).connect_sink(graph->get_output_pin("out"));
    ASSERT_NO_THROW(Bitwidth{10}.do_trans(graph));
    const auto driver = graph->get_output_pin("out").get_driver_pin();
    EXPECT_EQ(gu::bits_of(driver), signed_high ? 55 : 49);
    EXPECT_TRUE(gu::is_unsign(driver));
    gu::debug_check_pin_hint(driver);
    const auto lanes = gu::concat_lanes(concat);
    ASSERT_EQ(lanes.size(), 3);
    EXPECT_EQ(lanes[0].width, 8);
    EXPECT_EQ(lanes[0].offset, 47);
    EXPECT_EQ(lanes[1].width, 40);
    EXPECT_EQ(lanes[1].offset, 7);
    EXPECT_EQ(lanes[2].width, 7);
  }
}

TEST(BitwidthInfer, OversizedConcatLaneReportsError) {
  auto g = bounded_inputs("bw_concat_invalid", 8, 1);
  auto select = livehd::graph_util::create_typed_node(*g, Ntype_op::Get_mask);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_by_name(select, "a"));
  livehd::graph_util::connect_bit_range(select, 0, 4);
  auto concat = livehd::graph_util::create_typed_node(*g, Ntype_op::Concat);
  select.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(concat, 0));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(2)).connect_sink(livehd::graph_util::setup_sink_pid(concat, 1));
  concat.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  EXPECT_THROW((void)run_and_read_driver(g, concat), std::runtime_error);
}

// A lane driver whose STAMP honours its window but whose inferred range is wider (a sum stamped at the lane
// width: the real value fits, the monotone range does not know) is read through Get_mask(v, 0, window) instead of
// failing the Concat contract. A driver that was already too wide on entry still reports the error (test above).
TEST(BitwidthInfer, StampedLaneDriverWiderByInferenceIsMasked) {
  namespace gu = livehd::graph_util;
  auto g = bounded_inputs("bw_concat_stamped_lane", 8, 8);
  auto sum = gu::create_typed_node(*g, Ntype_op::Sum);
  g->get_input_pin("a").connect_sink(gu::setup_sink_pid(sum, 0));
  g->get_input_pin("b").connect_sink(gu::setup_sink_pid(sum, 0));
  auto sum_out = sum.create_driver_pin(0);
  gu::set_ubits(sum_out, 8);  // declared to fit the 8-bit window; inference says 9
  auto concat = gu::create_typed_node(*g, Ntype_op::Concat);
  sum_out.connect_sink(gu::setup_sink_pid(concat, 0));
  gu::create_const(*g, *Dlop::create_integer(8)).connect_sink(gu::setup_sink_pid(concat, 1));
  concat.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  EXPECT_NO_THROW((void)run_and_read_driver(g, concat));
  const auto lanes = gu::concat_lanes(concat);
  ASSERT_EQ(lanes.size(), 1u);
  EXPECT_TRUE(gu::concat_lane_violation(lanes).empty());
  EXPECT_EQ(gu::type_op_of(lanes.front().value.get_master_node()), Ntype_op::Get_mask) << "the lane reads its driver through a window mask";
}

TEST(BitwidthInfer, LaneFitSurvivesAssignmentBypass) {
  namespace gu = livehd::graph_util;
  for (const bool stamp_operand : {true, false}) {
    auto g = bounded_inputs(stamp_operand ? "bw_concat_bypass_stamped" : "bw_concat_bypass_unstamped", 8, 8);
    auto sum = gu::create_typed_node(*g, Ntype_op::Sum);
    g->get_input_pin("a").connect_sink(gu::setup_sink_pid(sum, 0));
    g->get_input_pin("b").connect_sink(gu::setup_sink_pid(sum, 0));
    auto sum_out = sum.create_driver_pin(0);
    if (stamp_operand) {
      gu::set_ubits(sum_out, 8);
    }
    auto buffer = gu::create_typed_node(*g, Ntype_op::Or);
    sum_out.connect_sink(gu::setup_sink_pid(buffer, 0));
    auto buffer_out = buffer.create_driver_pin(0);
    gu::set_ubits(buffer_out, 8);
    auto concat = gu::create_typed_node(*g, Ntype_op::Concat);
    buffer_out.connect_sink(gu::setup_sink_pid(concat, 0));
    gu::create_const(*g, *Dlop::create_integer(8)).connect_sink(gu::setup_sink_pid(concat, 1));
    concat.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
    EXPECT_NO_THROW((void)run_and_read_driver(g, concat)) << (stamp_operand ? "stamped" : "unstamped") << " operand";
    const auto lanes = gu::concat_lanes(concat);
    ASSERT_EQ(lanes.size(), 1u);
    EXPECT_TRUE(gu::concat_lane_violation(lanes).empty());
    EXPECT_EQ(gu::type_op_of(lanes.front().value.get_master_node()), Ntype_op::Get_mask) << "the bypassed lane reads its new driver through a window mask";
  }
}

// A word-level loop through an instance makes the first walk meet the And before the driver of its operand. The
// And must wait for that operand instead of keeping the width of the mask, which is wider than the lane.
TEST(BitwidthInfer, AndWaitsForAnOperandWithoutWidth) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto child = lib.create_io("bw_and_loop_child");
  child->add_input("a", 1);
  child->set_bits("a", 10);
  child->set_unsign("a", true);
  child->add_output("o", 2);
  child->set_bits("o", 10);
  child->set_unsign("o", true);
  (void)child->create_graph();
  auto g = bounded_inputs("bw_and_loop", 5, 1);
  g->get_io()->set_unsign("a", true);
  auto both = gu::create_typed_node(*g, Ntype_op::And);  // stored before the driver of its operand
  auto concat = gu::create_typed_node(*g, Ntype_op::Concat);
  auto sub = gu::create_typed_node(*g, Ntype_op::Sub);
  sub.set_subnode(child);
  auto low = gu::create_typed_node(*g, Ntype_op::Get_mask);
  sub.create_driver_pin("o").connect_sink(gu::setup_sink_by_name(low, "a"));
  gu::connect_bit_range(low, 0, 5);
  low.create_driver_pin(0).connect_sink(gu::setup_sink_pid(both, 0));
  gu::create_const(*g, *Dlop::from_pyrope("0xfffffffc1f")).connect_sink(gu::setup_sink_pid(both, 0));
  g->get_input_pin("a").connect_sink(gu::setup_sink_pid(concat, 0));
  gu::create_const(*g, *Dlop::create_integer(5)).connect_sink(gu::setup_sink_pid(concat, 1));
  both.create_driver_pin(0).connect_sink(gu::setup_sink_pid(concat, 2));
  gu::create_const(*g, *Dlop::create_integer(5)).connect_sink(gu::setup_sink_pid(concat, 3));
  concat.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(sub, "a"));
  concat.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  Bitwidth bw(3);
  EXPECT_NO_THROW(bw.do_trans(g));
  const auto lanes = gu::concat_lanes(concat);
  ASSERT_EQ(lanes.size(), 2u);
  EXPECT_TRUE(gu::concat_lane_violation(lanes).empty());
}

TEST(BitwidthInfer, LaneFitIsPerLaneNotPerDriver) {
  namespace gu = livehd::graph_util;
  auto g = bounded_inputs("bw_concat_per_lane_fit", 8, 8);
  auto sum = gu::create_typed_node(*g, Ntype_op::Sum);
  g->get_input_pin("a").connect_sink(gu::setup_sink_pid(sum, 0));
  g->get_input_pin("b").connect_sink(gu::setup_sink_pid(sum, 0));
  auto sum_out = sum.create_driver_pin(0);
  gu::set_ubits(sum_out, 8);
  auto concat = gu::create_typed_node(*g, Ntype_op::Concat);
  sum_out.connect_sink(gu::setup_sink_pid(concat, 0));
  gu::create_const(*g, *Dlop::create_integer(8)).connect_sink(gu::setup_sink_pid(concat, 1));
  sum_out.connect_sink(gu::setup_sink_pid(concat, 2));
  gu::create_const(*g, *Dlop::create_integer(4)).connect_sink(gu::setup_sink_pid(concat, 3));
  concat.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  EXPECT_THROW((void)run_and_read_driver(g, concat), std::runtime_error) << "the 4-bit lane's driver was already 8 bits wide on entry";
}

TEST(BitwidthMasks, DropsOnlyFiniteLowMaskIdentities) {
  namespace gu = livehd::graph_util;
  int id = 0;
  for (auto op : {Ntype_op::Get_mask, Ntype_op::And}) {
    for (auto mask : {15, 31, 12, 5}) {
      for (bool signed_input : {false, true}) {
        if (op == Ntype_op::Get_mask && mask == 5) {
          continue;
        }  // sparse bitwise AND only
        auto name = "bw_mask_identity_" + std::to_string(id++);
        auto g = bounded_inputs(name.c_str(), 4, 1);
        g->get_io()->set_unsign("a", !signed_input);
        auto node = gu::create_typed_node(*g, op);
        auto src = g->get_input_pin("a");
        auto constant = gu::create_const(*g, *Dlop::create_integer(mask));
        if (op == Ntype_op::Get_mask) {
          src.connect_sink(gu::setup_sink_by_name(node, "a"));
          const auto [lo, hi] = gu::const_of(constant).get_mask_range();
          gu::connect_bit_range(node, lo, hi);
        } else {
          src.connect_sink(livehd::graph_util::setup_sink_pid(node, 0));
          constant.connect_sink(livehd::graph_util::setup_sink_pid(node, 0));
        }
        node.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
        Bitwidth bw(10);
        bw.do_trans(g);
        const bool identity = !signed_input && (mask == 15 || mask == 31);
        EXPECT_EQ(node.is_invalid(), identity) << name;
        if (identity) {
          const auto drivers = g->get_output_pin("o").get_driver_pins();
          ASSERT_EQ(drivers.size(), 1);
          EXPECT_EQ(drivers.front(), src);
        }
      }
    }
  }
}

TEST(BitwidthMasks, KeepsDeclaredWidthAndDuplicateConsumers) {
  namespace gu = livehd::graph_util;
  for (bool duplicate : {false, true}) {
    auto g = bounded_inputs(duplicate ? "bw_mask_duplicate" : "bw_mask_declared", 4, 1);
    g->get_io()->set_unsign("a", true);
    auto src = g->get_input_pin("a");
    auto node = gu::create_typed_node(*g, Ntype_op::Get_mask);
    src.connect_sink(gu::setup_sink_by_name(node, "a"));
    livehd::graph_util::connect_bit_range(node, 0, 4);
    if (duplicate) {
      auto sum = gu::create_typed_node(*g, Ntype_op::Sum);
      src.connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
      node.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
      sum.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
    } else {
      g->get_io()->set_bits("o", 8);
      node.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
    }
    Bitwidth bw(10);
    bw.do_trans(g);
    EXPECT_FALSE(node.is_invalid());
  }
}

TEST(BitwidthMasks, KeepsInstancePortWidth) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto child = lib.create_io("bw_mask_child");
  child->add_input("a", 1);
  child->set_bits("a", 8);
  child->add_output("o", 2);
  child->set_bits("o", 8);
  auto body = child->create_graph();
  body->get_input_pin("a").connect_sink(body->get_output_pin("o"));
  auto g = bounded_inputs("bw_mask_instance", 4, 1);
  g->get_io()->set_unsign("a", true);
  auto node = gu::create_typed_node(*g, Ntype_op::Get_mask);
  g->get_input_pin("a").connect_sink(gu::setup_sink_by_name(node, "a"));
  livehd::graph_util::connect_bit_range(node, 0, 4);
  auto sub = gu::create_typed_node(*g, Ntype_op::Sub);
  sub.set_subnode(child);
  node.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_by_name(sub, "a"));
  sub.create_driver_pin("o").connect_sink(g->get_output_pin("o"));
  Bitwidth bw(10);
  bw.do_trans(g);
  EXPECT_FALSE(node.is_invalid());
}

}  // namespace

TEST(BitwidthInfer, SignedDivisionRetainsMinimumOverMinusOne) {
  using namespace livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  for (int width : {5, 65}) {
    auto gio = lib.create_io("bw_div_signed_" + std::to_string(width));
    gio->add_input("a", 1);
    gio->set_bits("a", width);
    gio->set_unsign("a", false);
    gio->add_input("b", 2);
    gio->set_bits("b", 3);
    gio->set_unsign("b", false);
    gio->add_output("o", 3);
    gio->set_bits("o", width + 1);
    gio->set_unsign("o", false);
    auto g = gio->create_graph();
    auto div = create_typed_node(*g, Ntype_op::Div);
    g->get_input_pin("a").connect_sink(setup_sink_by_name(div, "a"));
    g->get_input_pin("b").connect_sink(setup_sink_by_name(div, "b"));
    set_sbits(div.create_driver_pin(0), width);  // stale frontend estimate
    div.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
    EXPECT_EQ(run_and_read_driver(g, div), width + 1);
    EXPECT_FALSE(is_unsign(div.create_driver_pin(0)));
  }
}

TEST(BitwidthInfer, DivisionByLargeConstantNarrowsQuotient) {
  using namespace livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_div_narrow");
  gio->add_input("a", 1);
  gio->set_bits("a", 5);
  gio->set_unsign("a", true);
  gio->add_output("o", 2);
  gio->set_bits("o", 1);
  auto g = gio->create_graph();
  auto div = create_typed_node(*g, Ntype_op::Div);
  g->get_input_pin("a").connect_sink(setup_sink_by_name(div, "a"));
  create_const(*g, *Dlop::create_integer(17)).connect_sink(setup_sink_by_name(div, "b"));
  set_ubits(div.create_driver_pin(0), 5);
  div.create_driver_pin(0).connect_sink(g->get_output_pin("o"));
  EXPECT_EQ(run_and_read_driver(g, div), 1);
  EXPECT_TRUE(is_unsign(div.create_driver_pin(0)));
}

TEST(BitwidthMemory, BackwardAddressSeedPreservesUnsignedConcat) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_memory_concat_address");
  gio->add_input("a", 1);
  gio->set_bits("a", 2);
  gio->set_unsign("a", true);
  gio->add_input("b", 2);
  gio->set_bits("b", 1);
  gio->set_unsign("b", true);
  gio->add_output("q", 3);
  gio->set_bits("q", 1);
  gio->set_unsign("q", true);
  auto g = gio->create_graph();
  // Memory is a traversal cut, so it can seed addr before its producer runs.
  auto memory = gu::create_typed_node(*g, Ntype_op::Memory);
  auto addr = gu::create_typed_node(*g, Ntype_op::Concat, 3);
  gu::set_ubits(addr.create_driver_pin(0), 3);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(addr, 0));
  gu::create_const(*g, *Dlop::create_integer(2)).connect_sink(livehd::graph_util::setup_sink_pid(addr, 1));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(addr, 2));
  gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(livehd::graph_util::setup_sink_pid(addr, 3));
  addr.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(memory, "addr"));
  gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(memory, "bits"));
  gu::create_const(*g, *Dlop::create_integer(8)).connect_sink(gu::setup_sink_by_name(memory, "size"));
  gu::set_ubits(memory.create_driver_pin(0), 1);
  memory.create_driver_pin(0).connect_sink(g->get_output_pin("q"));
  Bitwidth(10).do_trans(g);
  EXPECT_TRUE(gu::is_unsign(addr.create_driver_pin(0)));
  EXPECT_EQ(gu::bits_of(addr.create_driver_pin(0)), 3);
}

TEST(BitwidthMemory, WriteDataDoesNotWidenSharedMaskedExpression) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto io = lib.create_io("memory_masked_write_range");
  io->add_input("data", 1);
  io->set_bits("data", 32);
  io->set_unsign("data", true);
  io->add_input("select", 2);
  io->set_bits("select", 1);
  io->set_unsign("select", true);
  io->add_output("q", 3);
  io->set_bits("q", 16);
  io->add_output("read", 4);
  io->set_bits("read", 32);
  auto g = io->create_graph();
  auto constant = [&](int value) { return gu::create_const(*g, *Dlop::create_integer(value)); };
  // A memory is a traversal cut and sees its write-data expression first.
  auto memory = gu::create_typed_node(*g, Ntype_op::Memory);
  constant(32).connect_sink(gu::setup_sink_by_name(memory, "bits"));
  constant(16).connect_sink(gu::setup_sink_by_name(memory, "size"));
  constant(0).connect_sink(gu::setup_sink_by_name(memory, "addr"));
  gu::set_ubits(memory.create_driver_pin(0), 32);
  memory.create_driver_pin(0).connect_sink(g->get_output_pin("read"));
  auto mask = gu::create_typed_node(*g, Ntype_op::Get_mask);
  g->get_input_pin("data").connect_sink(gu::setup_sink_by_name(mask, "a"));
  gu::connect_bit_range(mask, 0, 8);
  mask.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(memory, "din"));
  auto mux = gu::create_typed_node(*g, Ntype_op::Mux);
  g->get_input_pin("select").connect_sink(livehd::graph_util::setup_sink_pid(mux, 0));
  constant(0).connect_sink(livehd::graph_util::setup_sink_pid(mux, 1));
  mask.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(mux, 2));
  auto concat = gu::create_typed_node(*g, Ntype_op::Concat);
  constant(165).connect_sink(livehd::graph_util::setup_sink_pid(concat, 0));
  constant(8).connect_sink(livehd::graph_util::setup_sink_pid(concat, 1));
  mux.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(concat, 2));
  constant(8).connect_sink(livehd::graph_util::setup_sink_pid(concat, 3));
  concat.create_driver_pin(0).connect_sink(g->get_output_pin("q"));
  Bitwidth(10).do_trans(g);
  EXPECT_EQ(gu::bits_of(mux.create_driver_pin(0)), 8);
  EXPECT_TRUE(gu::concat_lane_violation(gu::concat_lanes(concat)).empty());
}

// `x % 5` marked rem_wraps_once becomes a compare and a subtract per wrap the
// bits of x allow, after the address it feeds was judged: none with 2 bits, one
// with 3, two with 4 (10 to 15 also reduce). The mark is a hint, so with 5 bits
// the cell stays. The 5-entry memory is proven in every case.
TEST(BitwidthMemory, RemainderThatWrapsOnceIsLowered) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_wrap_once");
  for (const int bits : {2, 3, 4, 5}) {
    auto io = lib.create_io(std::format("wrap_once_{}", bits));
    io->add_input("x", 1);
    io->set_bits("x", bits);
    io->set_unsign("x", true);
    io->add_output("q", 2);
    io->set_bits("q", 8);
    auto g = io->create_graph();
    const auto constant = [&](int value) { return gu::create_const(*g, *Dlop::create_integer(value)); };
    auto rem = gu::create_typed_node(*g, Ntype_op::Rem);
    rem.attr(livehd::attrs::rem_wraps_once).set(uint32_t{1});
    g->get_input_pin("x").connect_sink(gu::setup_sink_by_name(rem, "a"));
    constant(5).connect_sink(gu::setup_sink_by_name(rem, "b"));
    gu::set_ubits(rem.create_driver_pin(0), bits);
    auto memory = gu::create_typed_node(*g, Ntype_op::Memory);
    auto addr = gu::setup_sink_by_name(memory, "addr");
    rem.create_driver_pin(0).connect_sink(addr);
    constant(8).connect_sink(gu::setup_sink_by_name(memory, "bits"));
    constant(5).connect_sink(gu::setup_sink_by_name(memory, "size"));
    gu::set_ubits(memory.create_driver_pin(0), 8);
    memory.create_driver_pin(0).connect_sink(g->get_output_pin("q"));
    Bitwidth(10).do_trans(g);
    EXPECT_TRUE(memory.attr(livehd::attrs::mem_address_proven).has()) << bits;
    EXPECT_FALSE(memory.attr(livehd::attrs::mem_address_declared).has()) << bits;
    const auto count = [&](Ntype_op op) { return std::ranges::count_if(g->body().nodes(), [&](const auto& n) { return gu::type_op_of(n) == op; }); };
    EXPECT_EQ(count(Ntype_op::Rem), bits == 5 ? 1 : 0) << bits;
    EXPECT_EQ(count(Ntype_op::Sum), bits == 4 ? 2 : bits == 3 ? 1 : 0) << bits;
    EXPECT_EQ(addr.get_driver_pin() == g->get_input_pin("x"), bits == 2);
  }
}

// P7: the post-convergence window rewrite pushes Get_mask(And(x, c), [0,2))
// through the private And. Its constant operand c is the '?' literal
// 0ub????, also read whole by `all`. The rewrite used to mint `0ub??` for c's
// window -- one new literal per consumer window, drawn independently of c.
// c must stay the only '?' constant, and the narrowed And must read it.
TEST(BitwidthRewrite, WindowOfUnknownLiteralKeepsTheLiteral) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_literal_window");
  auto io = lib.create_io("literal_window");
  io->add_input("x", 1);
  io->set_bits("x", 8);
  io->add_output("lo", 2);
  io->set_bits("lo", 2);
  io->add_output("all", 3);
  io->set_bits("all", 4);
  auto g = io->create_graph();
  const auto c = gu::create_const(*g, *Dlop::from_pyrope("0ub????"));
  c.connect_sink(g->get_output_pin("all"));
  auto conj = gu::create_typed_node(*g, Ntype_op::And);
  gu::setup_sink_by_name(conj, "as").connect_driver(g->get_input_pin("x"));
  gu::setup_sink_by_name(conj, "as").connect_driver(c);
  gu::create_get_mask(*g, conj.create_driver_pin(0), 0, 2).create_driver_pin(0).connect_sink(g->get_output_pin("lo"));
  Bitwidth(10).do_trans(g);

  EXPECT_TRUE(g->get_output_pin("all").get_driver_pin() == c);
  std::vector<hhds::Pin_class> unknowns;
  bool c_is_read_by_logic = false;
  for (auto n : g->body().nodes()) {
    for (auto sink : n.inp_sorted_pins()) {
      const auto d = sink.get_driver_pin();
      if (d == c) {
        c_is_read_by_logic = true;
      }
      if (d.is_const() && gu::const_of(d).has_unknowns() && std::ranges::find(unknowns, d) == unknowns.end()) {
        unknowns.push_back(d);
      }
    }
  }
  const auto lo = g->get_output_pin("lo").get_driver_pin();
  ASSERT_FALSE(lo.is_invalid());
  ASSERT_FALSE(lo.is_const()) << "the window was minted as " << gu::const_of(lo).to_pyrope();
  // The window must have been pushed through the private And (not skipped):
  // the 4-bit literal does not fit 2 bits, so the new And reads Get_mask(c).
  const auto narrowed = lo.get_master_node();
  ASSERT_EQ(gu::type_op_of(narrowed), Ntype_op::And) << "the window rewrite did not push Get_mask through the And";
  EXPECT_EQ(gu::bits_of(lo), 2);
  bool reads_window_of_c = false;
  for (auto sink : narrowed.inp_sorted_pins()) {
    const auto d = sink.get_driver_pin();
    EXPECT_FALSE(d == c) << "a 4-bit '?' literal must be read through a 2-bit Get_mask";
    if (d.is_const()) {
      continue;
    }
    const auto m = d.get_master_node();
    if (!m.is_invalid() && gu::type_op_of(m) == Ntype_op::Get_mask && gu::get_driver_of_sink_name(m, "a") == c) {
      reads_window_of_c = true;
    }
  }
  EXPECT_TRUE(reads_window_of_c) << "the narrowed And must read Get_mask(c,[0,2)), not a minted 0ub??";
  ASSERT_EQ(unknowns.size(), 1u) << "a '?' constant was minted for c's window";
  EXPECT_TRUE(unknowns.front() == c);
  EXPECT_TRUE(c_is_read_by_logic) << "the narrowed logic must read c itself";
}

// P2 class: a Mux selector is an INDEX over the data arm PORT IDS, so a
// gapped Mux on pins 0,2,3 can select pin 3 with selector 2. Sizing the
// selector by the connected-arm count gave [0..1] -- a 1-bit stamp on a
// selector that no other driver range widens (here a self-holding flop),
// which truncates selector 2 to 0 (the disconnected arm).
TEST(BitwidthInfer, GappedMuxSelectorSpansHighestArmPort) {
  namespace gu = livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_bitwidth_test");
  auto gio = lib.create_io("bw_gapped_mux_selector");
  gio->add_input("d1", 1);
  gio->set_bits("d1", 8);
  gio->add_input("d2", 2);
  gio->set_bits("d2", 8);
  gio->add_output("o", 3);
  auto g = gio->create_graph();

  auto flop = gu::create_typed_node(*g, Ntype_op::Flop);
  auto q = flop.create_driver_pin(0);
  q.connect_sink(gu::setup_sink_by_name(flop, "din"));
  auto mux = gu::create_typed_node(*g, Ntype_op::Mux);
  q.connect_sink(gu::setup_sink_pid(mux, 0));
  g->get_input_pin("d1").connect_sink(gu::setup_sink_pid(mux, 2));
  g->get_input_pin("d2").connect_sink(gu::setup_sink_pid(mux, 3));
  mux.create_driver_pin(0).connect_sink(g->get_output_pin("o"));

  Bitwidth(10).do_trans(g);
  EXPECT_GE(gu::bits_of(flop.create_driver_pin(0)), 2) << "selector 2 (pin 3) must stay representable";
}
