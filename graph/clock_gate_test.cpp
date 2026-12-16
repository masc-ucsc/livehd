// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_gate.hpp"

#include "gtest/gtest.h"
#include "inline_sub.hpp"
#include "latch_contract.hpp"
#include "node_util.hpp"

namespace {
namespace gu = livehd::graph_util;
using livehd::clock_gate::classify_leaf;
using livehd::clock_gate::Leaf_kind;

namespace lc = livehd::latch_contract;

TEST(ClockCell, OptionalGateTruthTableAndIdentity) {
  hhds::GraphLibrary library;
  const auto io = library.create_io("gate");
  io->add_input("clk", 1);
  io->set_bits("clk", 1);
  auto graph = io->create_graph();
  const auto clk = graph->get_input_pin("clk");
  const lc::Design_clocks clocks(graph.get());
  for (int e : {-1, 0, 1}) {
    for (int p : {-1, 0, 1}) {
      SCOPED_TRACE(::testing::Message() << "E=" << e << " P=" << p);
      auto cell = gu::create_typed_node(*graph, Ntype_op::Clock_cell);
      clk.connect_sink(gu::setup_sink_by_name(cell, "clk_ref"));
      if (e >= 0) {
        gu::create_const(*graph, *Dlop::create_integer(e)).connect_sink(gu::setup_sink_by_name(cell, "en"));
      }
      if (p >= 0) {
        gu::create_const(*graph, *Dlop::create_integer(p)).connect_sink(gu::setup_sink_by_name(cell, "clock_gate_optional_enable"));
      }
      const auto cone = lc::clock_cell_cone(cell, clocks);
      ASSERT_TRUE(cone);
      EXPECT_EQ(cone->clock, clk);
      EXPECT_EQ(cone->optional_enables().size(), p < 0 ? 0u : 1u);
      EXPECT_EQ(cone->required_enables().size(), e == 0 ? 1u : 0u);
      for (auto mode : {lc::Optional_gate_mode::Apply, lc::Optional_gate_mode::Bypass}) {
        const auto actual = lc::clock_cell_enable(*graph, cell, mode);
        ASSERT_TRUE(actual.is_invalid() || actual.is_const());
        EXPECT_EQ(actual.is_invalid() || actual.is_known_true(), e != 0 && (p != 0 || mode == lc::Optional_gate_mode::Bypass));
      }
    }
  }
}

TEST(ClockCell, KeepRolesAcrossGatesAndCollapse) {
  hhds::GraphLibrary library;
  const auto io = library.create_io("roles");
  int index = 0;
  for (const auto* name : {"clk", "a", "b"}) {
    io->add_input(name, ++index);
    io->set_bits(name, 1);
  }
  auto graph = io->create_graph();
  const auto clk = graph->get_input_pin("clk");
  const auto a = graph->get_input_pin("a");
  const auto b = graph->get_input_pin("b");
  auto gate = [&](const auto& parent, const auto& required, const auto& optional) {
    auto cell = gu::create_typed_node(*graph, Ntype_op::Clock_cell);
    parent.connect_sink(gu::setup_sink_by_name(cell, "clk_ref"));
    required.connect_sink(gu::setup_sink_by_name(cell, "en"));
    optional.connect_sink(gu::setup_sink_by_name(cell, "clock_gate_optional_enable"));
    auto result = cell.create_driver_pin(0);
    gu::set_ubits(result, 1);
    return result;
  };
  const auto ab = gate(clk, a, b);
  const auto ba = gate(clk, b, a);
  const auto nested = gate(ab, b, a);
  const auto flop = gu::create_typed_node(*graph, Ntype_op::Flop, 1);
  ab.connect_sink(gu::setup_sink_by_name(flop, "clock_pin"));
  b.connect_sink(gu::setup_sink_by_name(flop, "enable"));
  const auto other = gu::create_typed_node(*graph, Ntype_op::Flop, 1);
  ba.connect_sink(gu::setup_sink_by_name(other, "clock_pin"));
  const std::vector definitions{graph};
  ASSERT_TRUE(livehd::clock_gate::collapse_clock_gates(definitions));
  EXPECT_EQ(gu::get_driver_of_sink_name(flop, "enable"), b);
  EXPECT_EQ(gu::get_driver_of_sink_name(flop, "clock_pin"), ab);
  EXPECT_EQ(gu::get_driver_of_sink_name(other, "clock_pin"), ba);
  const auto applied = lc::clock_cell_enable(*graph, ab.get_master_node(), lc::Optional_gate_mode::Apply);
  ASSERT_EQ(gu::type_op_of(applied.get_master_node()), Ntype_op::And);
  EXPECT_EQ(gu::bits_of(applied), 1);
  EXPECT_EQ(lc::clock_cell_enable(*graph, ab.get_master_node(), lc::Optional_gate_mode::Bypass), a);
  EXPECT_EQ(lc::clock_cell_enable(*graph, ba.get_master_node(), lc::Optional_gate_mode::Bypass), b);
  const auto cone = lc::clock_op_of(nested, lc::Design_clocks(graph.get()));
  ASSERT_TRUE(cone);
  EXPECT_EQ(cone->clock, clk);
  ASSERT_EQ(cone->required_enables().size(), 2u);
  EXPECT_EQ(cone->required_enables()[0], b);
  EXPECT_EQ(cone->required_enables()[1], a);
  ASSERT_EQ(cone->optional_enables().size(), 2u);
  EXPECT_EQ(cone->optional_enables()[0], a);
  EXPECT_EQ(cone->optional_enables()[1], b);

  for (bool cell_first : {false, true}) {
    const auto mask = gu::create_typed_node(*graph, Ntype_op::And, 1);
    (cell_first ? ab : a).connect_sink(gu::setup_sink_by_name(mask, "as"));
    (cell_first ? a : ab).connect_sink(gu::setup_sink_by_name(mask, "as"));
    const auto masked = lc::clock_op_of(mask.create_driver_pin(0), lc::Design_clocks(graph.get()));
    ASSERT_TRUE(masked);
    ASSERT_EQ(masked->optional_enables().size(), 1u);
    EXPECT_EQ(masked->optional_enables().front(), b);
    ASSERT_EQ(masked->required_enables().size(), 2u);
    EXPECT_EQ(masked->required_enables().front(), a);
    EXPECT_EQ(masked->required_enables().back(), a);
  }
}

TEST(ClockCell, InlineGateKeepsItsImmediateParentAndSamplingWindow) {
  for (bool same_window : {false, true}) {
    hhds::GraphLibrary library;
    const auto io = library.create_io("chain");
    int index = 0;
    for (const auto* name : {"clk", "parent", "child"}) {
      io->add_input(name, ++index);
      io->set_bits(name, 1);
    }
    auto graph = io->create_graph();
    const auto clk = graph->get_input_pin("clk");
    const auto parent = gu::create_typed_node(*graph, Ntype_op::Clock_cell, 1);
    clk.connect_sink(gu::setup_sink_by_name(parent, "clk_ref"));
    graph->get_input_pin("parent").connect_sink(gu::setup_sink_by_name(parent, "en"));
    const auto gated = parent.create_driver_pin(0);
    gu::set_ubits(gated, 1);
    const auto inv = gu::create_typed_node(*graph, Ntype_op::Not, 1);
    (same_window ? gated : clk).connect_sink(inv.create_sink_pin(0));
    const auto latch = gu::create_typed_node(*graph, Ntype_op::Latch, 1);
    inv.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(latch, "enable"));
    graph->get_input_pin("child").connect_sink(gu::setup_sink_by_name(latch, "din"));
    const auto gate = gu::create_typed_node(*graph, Ntype_op::And, 1);
    gated.connect_sink(gu::setup_sink_by_name(gate, "as"));
    latch.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(gate, "as"));
    const auto flop = gu::create_typed_node(*graph, Ntype_op::Flop, 1);
    gate.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(flop, "clock_pin"));
    ASSERT_EQ(lc::materialize_inline_clock_gates(graph.get(), "test"), same_window ? 1 : 0);
    if (same_window) {
      const auto sink = gu::get_driver_of_sink_name(flop, "clock_pin");
      EXPECT_EQ(gu::get_driver_of_sink_name(sink.get_master_node(), "clk_ref"), gated);
      const auto cone = lc::clock_op_of(sink, lc::Design_clocks(graph.get()));
      ASSERT_TRUE(cone);
      ASSERT_EQ(cone->required_enables().size(), 2u);
      EXPECT_EQ(cone->required_enables()[0], graph->get_input_pin("child"));
      EXPECT_EQ(cone->required_enables()[1], graph->get_input_pin("parent"));
    }
  }
}

TEST(ClockCell, FillBypassIsLocalToStorageInputs) {
  namespace cg = livehd::clock_gate;
  for (auto mode : {cg::Fill_mode::Off, cg::Fill_mode::Keep, cg::Fill_mode::Bypass, cg::Fill_mode::Split, cg::Fill_mode::Bits}) {
    hhds::GraphLibrary library;
    const auto io = library.create_io("stores");
    io->add_input("select", 1);
    io->set_bits("select", 1);
    io->add_input("data", 2);
    io->set_bits("data", 8);
    io->add_output("observed", 3);
    io->set_bits("observed", 8);
    auto g = io->create_graph();
    const auto select = g->get_input_pin("select");
    const auto data = g->get_input_pin("data");
    auto number = [&](int n) { return gu::create_const(*g, *Dlop::create_integer(n)); };
    auto choice = [&](int bits) {
      auto mux = gu::create_typed_node(*g, Ntype_op::Mux, bits);
      mux.create_sink_pin(0).connect_driver(select);
      mux.create_sink_pin(1).connect_driver(gu::create_const(*g, *Dlop::unknown(bits)));
      mux.create_sink_pin(2).connect_driver(data);
      return mux.get_driver_pin(0);
    };
    const auto word = choice(8);
    word.connect_sink(g->get_output_pin("observed"));
    const auto latch = gu::create_typed_node(*g, Ntype_op::Latch, 8);
    word.connect_sink(gu::setup_sink_by_name(latch, "din"));
    select.connect_sink(gu::setup_sink_by_name(latch, "enable"));
    const auto bulk = choice(32);
    auto memory = [&](int type) {
      auto mem = gu::create_typed_node(*g, Ntype_op::Memory);
      number(type).connect_sink(gu::setup_sink_by_name(mem, "type"));
      number(8).connect_sink(gu::setup_sink_by_name(mem, "bits"));
      number(4).connect_sink(gu::setup_sink_by_name(mem, "size"));
      bulk.connect_sink(gu::setup_sink_by_name(mem, "update"));
      select.connect_sink(gu::setup_sink_by_name(mem, "update_enable"));
      for (int port = 0; port < 3; ++port) {
        auto sink
            = [&](std::string_view name) { return gu::setup_sink_pid(mem, Ntype::Memory_port_stride * port + Ntype::get_sink_pid(Ntype_op::Memory, name)); };
        number(port).connect_sink(sink("addr"));
        number(port == 1 ? Ntype::Memory_rdport_async : Ntype::Memory_rdport_write).connect_sink(sink("rdport"));
        select.connect_sink(sink("enable"));
        word.connect_sink(sink("din"));
      }
      return mem;
    };
    const auto async = memory(0);
    const auto sync = memory(1);
    const auto array = memory(2);
    cg::translate_fills(*g, mode);
    EXPECT_EQ(g->get_output_pin("observed").get_driver_pin(), word);
    EXPECT_EQ(gu::get_driver_of_sink_name(latch, "din"), mode == cg::Fill_mode::Off ? word : data);
    EXPECT_EQ(gu::get_driver_of_sink_name(latch, "enable"), select);
    for (auto mem : {async, sync, array}) {
      const bool bypass = mem != array && mode != cg::Fill_mode::Off;
      EXPECT_EQ(gu::get_driver_of_sink_name(mem, "update"), bypass ? data : bulk);
      EXPECT_EQ(gu::get_driver_of_sink_name(mem, "update_enable"), select);
      for (int port = 0; port < 3; ++port) {
        auto driver = [&](std::string_view name) { return gu::drv_at(mem, Ntype::Memory_port_stride * port + Ntype::get_sink_pid(Ntype_op::Memory, name)); };
        EXPECT_EQ(driver("din"), bypass && port != 1 ? data : word);
        EXPECT_EQ(driver("enable"), select);
        EXPECT_EQ(gu::const_of(driver("addr")).to_just_i64(), port);
      }
    }
    for (auto node : g->body().nodes()) {
      EXPECT_NE(gu::type_op_of(node), Ntype_op::Clock_cell);
    }
  }
}

TEST(ClockCell, TranslateWholeWordsWithoutChangingRequiredHolds) {
  namespace cg = livehd::clock_gate;
  for (auto mode : {cg::Fill_mode::Off, cg::Fill_mode::Keep, cg::Fill_mode::Bypass, cg::Fill_mode::Split}) {
    hhds::GraphLibrary library;
    const auto io = library.create_io("payload");
    int index = 0;
    for (const auto* name : {"clk", "advance", "valid", "rst", "d"}) {
      io->add_input(name, ++index);
      io->set_bits(name, std::string_view(name) == "d" ? 8 : 1);
    }
    io->add_output("observed", ++index);
    auto g = io->create_graph();
    const auto clk = g->get_input_pin("clk");
    const auto advance = g->get_input_pin("advance");
    const auto valid = g->get_input_pin("valid");
    const auto rst = g->get_input_pin("rst");
    const auto d = g->get_input_pin("d");
    auto select = [&](auto lo, auto hi) {
      auto mux = gu::create_typed_node(*g, Ntype_op::Mux);
      mux.create_sink_pin(0).connect_driver(valid);
      mux.create_sink_pin(1).connect_driver(lo);
      mux.create_sink_pin(2).connect_driver(hi);
      auto y = mux.create_driver_pin(0);
      gu::set_ubits(y, 8);
      return y;
    };
    auto state = [&](auto input) {
      auto flop = gu::create_typed_node(*g, Ntype_op::Flop);
      gu::set_ubits(flop.create_driver_pin(0), 8);
      gu::setup_sink_by_name(flop, "clock_pin").connect_driver(clk);
      gu::setup_sink_by_name(flop, "enable").connect_driver(advance);
      gu::setup_sink_by_name(flop, "reset_pin").connect_driver(rst);
      gu::setup_sink_by_name(flop, "din").connect_driver(input);
      return flop;
    };
    const auto x = gu::create_const(*g, *Dlop::unknown(8));
    const auto whole = select(x, d);
    whole.connect_sink(g->get_output_pin("observed"));
    const auto a = state(whole);
    const auto b = state(whole);
    const auto short_word = select(gu::create_const(*g, *Dlop::unknown(7)), d);
    const auto partial = state(short_word);
    const auto sign_choice = select(gu::create_const(*g, *Dlop::from_pyrope("0sb?")), d);
    const auto sign_register = state(sign_choice);
    gu::set_sbits(sign_register.get_driver_pin(0), 8);
    const auto signed_word = select(d, gu::fit_to_port(*g, x, 8, true));
    const auto payload = state(signed_word);
    gu::set_sbits(payload.get_driver_pin(0), 8);
    const auto correlated = select(gu::fit_to_port(*g, x, 7, true), d);
    const auto narrow = state(correlated);
    const auto short_cast = gu::fit_to_port(*g, whole, 7, true);
    const auto cast_register = state(short_cast);
    const auto padded = select(gu::fit_to_port(*g, gu::create_const(*g, *Dlop::unknown(7)), 8, true), d);
    const auto known_top = state(padded);
    auto hot = [&](bool multi) {
      auto mux = gu::create_typed_node(*g, Ntype_op::Hotmux);
      mux.create_sink_pin(0).connect_driver(valid);
      mux.create_sink_pin(1).connect_driver(x);
      if (multi) {
        mux.create_sink_pin(2).connect_driver(gu::create_const(*g, *Dlop::create_integer(0)));
        mux.create_sink_pin(3).connect_driver(d);
        mux.create_sink_pin(4).connect_driver(x);
      }
      auto y = mux.create_driver_pin(0);
      gu::set_ubits(y, 8);
      return y;
    };
    const auto implicit_default = hot(false);
    const auto multi_arm = hot(true);
    const auto implicit_reg = state(implicit_default);
    const auto multi_reg = state(multi_arm);
    const auto falling = state(whole);
    gu::setup_sink_by_name(falling, "posclk").connect_driver(gu::create_const(*g, *Dlop::create_integer(0)));
    cg::translate_fills(*g, mode);
    EXPECT_EQ(g->get_output_pin("observed").get_driver_pin(), whole);
    EXPECT_EQ(gu::get_driver_of_sink_name(partial, "din"), short_word);
    EXPECT_EQ(gu::get_driver_of_sink_name(partial, "clock_pin"), clk);
    EXPECT_EQ(gu::get_driver_of_sink_name(sign_register, "din"), sign_choice);
    EXPECT_EQ(gu::get_driver_of_sink_name(sign_register, "clock_pin"), clk);
    EXPECT_EQ(gu::get_driver_of_sink_name(narrow, "din"), correlated);
    EXPECT_EQ(gu::get_driver_of_sink_name(narrow, "clock_pin"), clk);
    EXPECT_EQ(gu::get_driver_of_sink_name(cast_register, "din"), short_cast);
    EXPECT_EQ(gu::get_driver_of_sink_name(cast_register, "clock_pin"), clk);
    EXPECT_EQ(gu::get_driver_of_sink_name(known_top, "din"), padded);
    EXPECT_EQ(gu::get_driver_of_sink_name(known_top, "clock_pin"), clk);
    EXPECT_EQ(gu::get_driver_of_sink_name(implicit_reg, "din"), implicit_default);
    EXPECT_EQ(gu::get_driver_of_sink_name(multi_reg, "din"), multi_arm);
    EXPECT_EQ(gu::get_driver_of_sink_name(implicit_reg, "clock_pin"), clk);
    EXPECT_EQ(gu::get_driver_of_sink_name(multi_reg, "clock_pin"), clk);
    EXPECT_EQ(gu::get_driver_of_sink_name(payload, "din"), mode == cg::Fill_mode::Off ? signed_word : d);
    EXPECT_EQ(gu::get_driver_of_sink_name(payload, "enable"), advance);
    EXPECT_EQ(gu::get_driver_of_sink_name(payload, "clock_pin") == clk, mode == cg::Fill_mode::Off || mode == cg::Fill_mode::Bypass);
    EXPECT_EQ(gu::get_driver_of_sink_name(falling, "clock_pin"), clk);
    EXPECT_EQ(gu::get_driver_of_sink_name(falling, "din"), mode == cg::Fill_mode::Off ? whole : d);
    for (auto flop : {a, b}) {
      EXPECT_EQ(gu::get_driver_of_sink_name(flop, "enable"), advance);
      EXPECT_EQ(gu::get_driver_of_sink_name(flop, "din"), mode == cg::Fill_mode::Off ? whole : d);
    }
    const auto gate = gu::get_driver_of_sink_name(a, "clock_pin");
    if (mode == cg::Fill_mode::Split) {
      const auto other = gu::get_driver_of_sink_name(b, "clock_pin");
      ASSERT_NE(other, gate);
      const auto p = gu::get_driver_of_sink_name(gate.get_master_node(), "clock_gate_optional_enable");
      ASSERT_FALSE(p.is_invalid());
      EXPECT_EQ(gu::get_driver_of_sink_name(other.get_master_node(), "clock_gate_optional_enable"), p);
      const auto name = gu::wire_name(a.get_driver_pin(0));
      const std::string_view one[]{name};
      ASSERT_TRUE(cg::bypass_optional_group(*g, one));
      EXPECT_EQ(gu::get_driver_of_sink_name(a, "clock_pin"), clk);
      EXPECT_EQ(gu::get_driver_of_sink_name(a, "enable"), advance);
      EXPECT_EQ(gu::get_driver_of_sink_name(b, "clock_pin"), other);
      EXPECT_EQ(gu::get_driver_of_sink_name(other.get_master_node(), "clock_gate_optional_enable"), p);
      continue;
    }
    EXPECT_EQ(gu::get_driver_of_sink_name(b, "clock_pin"), gate);
    if (mode != cg::Fill_mode::Keep) {
      EXPECT_EQ(gate, clk);
      continue;
    }
    ASSERT_EQ(gu::type_op_of(gate.get_master_node()), Ntype_op::Clock_cell);
    const auto optional = gu::get_driver_of_sink_name(gate.get_master_node(), "clock_gate_optional_enable");
    ASSERT_FALSE(optional.is_invalid());
    auto check_reset = [&](const auto& term, const auto& guard) {
      ASSERT_EQ(gu::type_op_of(term.get_master_node()), Ntype_op::Or);
      auto ins = gu::inp_drivers_of(term.get_master_node(), "as");
      ASSERT_EQ(ins.size(), 2u);
      EXPECT_TRUE((ins[0] == guard && ins[1] == rst) || (ins[1] == guard && ins[0] == rst));
    };
    check_reset(optional, valid);
    const std::vector defs{g};
    ASSERT_TRUE(cg::infer_clock_gates(defs, {.min_bits = 16}));
    const auto merged = gu::get_driver_of_sink_name(a, "clock_pin").get_master_node();
    ASSERT_EQ(gu::type_op_of(merged), Ntype_op::Clock_cell);
    EXPECT_EQ(gu::get_driver_of_sink_name(merged, "clk_ref"), clk);
    EXPECT_EQ(gu::get_driver_of_sink_name(merged, "clock_gate_optional_enable"), optional);
    check_reset(gu::get_driver_of_sink_name(merged, "en"), advance);
    EXPECT_TRUE(gu::get_driver_of_sink_name(a, "enable").is_invalid());
    const auto an = gu::wire_name(a.get_driver_pin(0)), bn = gu::wire_name(b.get_driver_pin(0));
    const std::string_view both[]{an, bn}, duplicate[]{an, an};
    EXPECT_FALSE(cg::bypass_optional_group(*g, duplicate));
    EXPECT_FALSE(cg::bypass_optional_group(*g, std::span(both).first(1)));
    EXPECT_EQ(gu::get_driver_of_sink_name(merged, "clock_gate_optional_enable"), optional);
    EXPECT_TRUE(cg::bypass_optional_group(*g, both));
    EXPECT_TRUE(gu::get_driver_of_sink_name(merged, "clock_gate_optional_enable").is_invalid());
    check_reset(gu::get_driver_of_sink_name(merged, "en"), advance);
    EXPECT_FALSE(cg::bypass_optional_group(*g, both));
  }
}

TEST(ClockGateInference, FactorsNestedEnablesButNeverResetInactivity) {
  for (bool active_low : {false, true}) {
    for (bool common : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "active_low=" << active_low << " common=" << common);
      hhds::GraphLibrary library;
      const auto io = library.create_io("domain");
      int index = 0;
      for (const auto* name : {"clk", "rst", "a", "b", "c"}) {
        io->add_input(name, index++);
        io->set_bits(name, 1);
      }
      const auto graph = io->create_graph();
      const auto clk = graph->get_input_pin("clk");
      const auto rst = graph->get_input_pin("rst");
      const auto a = graph->get_input_pin("a");
      const auto binary = [&](Ntype_op op, const auto& lhs, const auto& rhs) {
        const auto node = gu::create_typed_node(*graph, op, 1);
        lhs.connect_sink(gu::setup_sink_pid(node, 0));
        rhs.connect_sink(gu::setup_sink_pid(node, 0));
        const auto pin = node.create_driver_pin(0);
        gu::set_ubits(pin, 1);
        return pin;
      };
      const auto inactive = active_low ? rst : binary(Ntype_op::EQ, rst, gu::create_const(*graph, *Dlop::create_integer(0)));
      std::vector<hhds::Node_class> flops;
      for (const auto* name : {"b", "c"}) {
        const auto residual = graph->get_input_pin(name);
        const auto nested = common ? binary(Ntype_op::And, residual, a) : residual;
        const auto enable = binary(Ntype_op::And, inactive, nested);
        auto flop = gu::create_typed_node(*graph, Ntype_op::Flop, 8);
        gu::set_ubits(flop.create_driver_pin(0), 8);
        clk.connect_sink(gu::setup_sink_by_name(flop, "clock_pin"));
        rst.connect_sink(gu::setup_sink_by_name(flop, "reset_pin"));
        if (active_low) {
          gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(flop, "negreset"));
        }
        enable.connect_sink(gu::setup_sink_by_name(flop, "enable"));
        flops.push_back(flop);
      }
      const std::vector definitions{graph};
      const auto stats = livehd::clock_gate::infer_clock_gates(definitions, {.min_bits = 16});
      ASSERT_TRUE(stats.has_value());
      EXPECT_EQ(stats->gates, common ? 1u : 0u);
      for (size_t i = 0; i < flops.size(); ++i) {
        const auto clock = gu::get_driver_of_sink_name(flops[i], "clock_pin");
        if (!common) {
          EXPECT_EQ(clock, clk);
          continue;
        }
        EXPECT_EQ(gu::get_driver_of_sink_name(flops[i], "enable"), graph->get_input_pin(i == 0 ? "b" : "c"));
        ASSERT_EQ(gu::type_op_of(clock.get_master_node()), Ntype_op::Clock_cell);
        const auto gate = gu::get_driver_of_sink_name(clock.get_master_node(), "en");
        ASSERT_EQ(gu::type_op_of(gate.get_master_node()), Ntype_op::Or);
        auto terms = gu::inp_drivers_of(gate.get_master_node(), "as");
        ASSERT_EQ(terms.size(), 2u);
        if (terms[1] == a) {
          std::swap(terms[0], terms[1]);
        }
        EXPECT_EQ(terms[0], a);
        if (active_low) {
          const auto inv = terms[1].get_master_node();
          ASSERT_EQ(gu::type_op_of(inv), Ntype_op::EQ);
          const auto inputs = gu::inp_sink_drivers(inv);
          ASSERT_EQ(inputs.size(), 2u);
          EXPECT_TRUE((inputs[0].driver == rst && inputs[1].driver.is_known_false()) || (inputs[1].driver == rst && inputs[0].driver.is_known_false()));
        } else {
          EXPECT_EQ(terms[1], rst);
        }
      }
    }
  }
}

TEST(ClockGateLeaf, TracesTheSampledClockAndTheGatedOutput) {
  hhds::GraphLibrary library;
  const auto io = library.create_io("gate");
  io->add_input("clock", 0);
  io->add_input("enable", 1);
  io->add_output("gated", 2);
  for (const auto* port : {"clock", "enable", "gated"}) {
    io->set_bits(port, 1);
  }
  const auto graph = io->create_graph();
  const auto clock = graph->get_input_pin("clock");
  const auto enable = graph->get_input_pin("enable");
  const auto invert = gu::create_typed_node(*graph, Ntype_op::Not, 1);
  clock.connect_sink(invert.create_sink_pin(0));
  const auto latch = gu::create_typed_node(*graph, Ntype_op::Latch, 1);
  auto control = gu::setup_sink_by_name(latch, "enable");
  invert.create_driver_pin(0).connect_sink(control);
  enable.connect_sink(gu::setup_sink_by_name(latch, "din"));
  const auto gate = gu::create_typed_node(*graph, Ntype_op::And, 1);
  clock.connect_sink(gu::setup_sink_by_name(gate, "as"));
  const auto signed_q = gu::fit_to_port(*graph, latch.create_driver_pin(0), 1, true);
  signed_q.connect_sink(gu::setup_sink_by_name(gate, "as"));
  const auto gated = gate.create_driver_pin(0);
  const auto output = graph->get_output_pin("gated");
  const auto low = gu::create_get_mask(*graph, gated, 0, 1).create_driver_pin(0);
  gu::set_ubits(low, 1);
  low.connect_sink(output);
  EXPECT_EQ(classify_leaf(*graph), Leaf_kind::latch);

  control.del_sink();
  enable.connect_sink(control);
  EXPECT_EQ(classify_leaf(*graph), Leaf_kind::none);
  control.del_sink();
  clock.connect_sink(control);
  output.del_sink();
  const auto high = gu::create_get_mask(*graph, gated, 1, 2).create_driver_pin(0);
  gu::set_ubits(high, 1);
  high.connect_sink(output);
  EXPECT_EQ(classify_leaf(*graph), Leaf_kind::none);
  output.del_sink();
  gated.connect_sink(output);
  EXPECT_EQ(classify_leaf(*graph), Leaf_kind::latch);

  const auto extra = gu::create_typed_node(*graph, Ntype_op::Flop, 1);
  clock.connect_sink(gu::setup_sink_by_name(extra, "clock_pin"));
  enable.connect_sink(gu::setup_sink_by_name(extra, "din"));
  EXPECT_EQ(classify_leaf(*graph), Leaf_kind::none);
}
}  // namespace
