// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "enableopt.hpp"

#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"

namespace {
namespace gu = livehd::graph_util;

TEST(Enableopt, RemovesUnobservedHoldAndKeepsObservableState) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_enableopt_unwritten_latch");
  auto io = lib.create_io("unwritten_latch");
  io->add_input("en", 1);
  io->add_output("q", 2);
  auto graph = io->create_graph();
  auto hold = [&] {
    auto latch = gu::create_typed_node(*graph, Ntype_op::Latch);
    auto q = latch.create_driver_pin(0);
    gu::set_bits(q, 1);
    gu::set_unsign(q);
    q.connect_sink(gu::setup_sink_by_name(latch, "din"));
    graph->get_input_pin("en").connect_sink(gu::setup_sink_by_name(latch, "enable"));
    return latch;
  };
  auto unused = hold();
  auto observed = hold();
  auto q = observed.get_driver_pin(0);
  q.connect_sink(graph->get_output_pin("q"));
  Enableopt{}.do_trans(graph);
  EXPECT_TRUE(unused.is_invalid());
  ASSERT_FALSE(observed.is_invalid());
  EXPECT_EQ(graph->get_output_pin("q").get_driver_pin(), q);
  EXPECT_EQ(gu::get_driver_of_sink_name(observed, "din"), q);
}

TEST(Enableopt, ConsumesDeepPrivateHoldChain) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_enableopt_deep_hold");
  auto io = lib.create_io("deep_hold");
  io->add_input("en", 1);
  io->add_input("data", 2);
  io->add_output("q", 3);
  auto graph = io->create_graph();
  auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);
  auto q = flop.create_driver_pin(0);
  auto en = graph->get_input_pin("en");
  auto data = graph->get_input_pin("data");
  gu::setup_sink_by_name(flop, "enable").connect_driver(en);
  auto value = data;
  for (int i = 0; i < 2048; ++i) {
    auto mux = gu::create_typed_node(*graph, Ntype_op::Mux);
    mux.create_sink_pin(0).connect_driver(en);
    mux.create_sink_pin(1).connect_driver(q);
    mux.create_sink_pin(2).connect_driver(value);
    value = mux.create_driver_pin(0);
  }
  gu::setup_sink_by_name(flop, "din").connect_driver(value);
  q.connect_sink(graph->get_output_pin("q"));
  Enableopt{}.do_trans(graph);
  EXPECT_EQ(gu::get_driver_of_sink_name(flop, "din"), data);
  EXPECT_EQ(gu::get_driver_of_sink_name(flop, "enable"), en);
  for (auto node : graph->body().nodes()) {
    EXPECT_NE(gu::type_op_of(node), Ntype_op::Mux);
  }
}

TEST(Enableopt, SharedEnableClauseAndPrivateBranchFacts) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_enableopt_shared_control");
  auto io = lib.create_io("shared_control");
  io->add_input("a", 1);
  io->add_input("b", 2);
  io->add_input("data", 3);
  io->add_output("q", 4);
  auto graph = io->create_graph();
  auto zero = gu::create_const(*graph, *Dlop::create_integer(0));
  auto condition = [&](const char* name) {
    auto eq = gu::create_typed_node(*graph, Ntype_op::EQ);
    gu::append_sink_operand(eq, Ntype_op::EQ, 0).connect_driver(graph->get_input_pin(name));
    gu::append_sink_operand(eq, Ntype_op::EQ, 0).connect_driver(zero);
    return eq.create_driver_pin(0);
  };
  auto a = condition("a"), b = condition("b");
  auto either = gu::create_typed_node(*graph, Ntype_op::Or);
  gu::append_sink_operand(either, Ntype_op::Or, 0).connect_driver(a);
  gu::append_sink_operand(either, Ntype_op::Or, 0).connect_driver(b);
  std::vector<hhds::Node_class> states;
  for (int i = 0; i < 1024; ++i) {
    auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);
    auto q = flop.create_driver_pin(0);
    auto hold = gu::create_typed_node(*graph, Ntype_op::Mux);
    hold.create_sink_pin(0).connect_driver(b);
    hold.create_sink_pin(1).connect_driver(q);
    hold.create_sink_pin(2).connect_driver(graph->get_input_pin("data"));
    auto reset = gu::create_typed_node(*graph, Ntype_op::Mux);
    reset.create_sink_pin(0).connect_driver(a);
    reset.create_sink_pin(1).connect_driver(hold.create_driver_pin(0));
    reset.create_sink_pin(2).connect_driver(zero);
    gu::setup_sink_by_name(flop, "din").connect_driver(reset.create_driver_pin(0));
    gu::setup_sink_by_name(flop, "enable").connect_driver(either.create_driver_pin(0));
    states.push_back(flop);
  }
  states.front().get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  Enableopt{}.do_trans(graph);
  for (auto flop : states) {
    auto data = gu::get_driver_of_sink_name(flop, "din").get_master_node();
    ASSERT_EQ(gu::type_op_of(data), Ntype_op::Mux);
    EXPECT_EQ(data.get_sink_pin(1).get_driver_pin(), graph->get_input_pin("data"));
    EXPECT_EQ(data.get_sink_pin(2).get_driver_pin(), zero);
  }
}

// The value of a cone of 1-bit Mux and Or cells.
bool value_of(const hhds::Pin_class& pin, const absl::flat_hash_map<hhds::Class_index, bool>& known) {
  if (pin.is_const()) {
    return !gu::const_of(pin).is_known_zero();
  }
  if (const auto it = known.find(pin.get_class_index()); it != known.end()) {
    return it->second;
  }
  const auto node = pin.get_master_node();
  if (gu::type_op_of(node) == Ntype_op::Mux) {
    return value_of(node.get_sink_pin(value_of(node.get_sink_pin(0).get_driver_pin(), known) ? 2 : 1).get_driver_pin(), known);
  }
  EXPECT_EQ(gu::type_op_of(node), Ntype_op::Or);
  bool any = false;
  for (auto sink : node.inp_sorted_pins()) {
    any |= value_of(sink.get_driver_pin(), known);
  }
  return any;
}

// An operand of an Or may be rewritten under "the others are 0", and so may the next one, but by then the first is not what
// it was: with `t2 = x0 ? x1 : x2`, `t1 = t2 ? x2 : x1` and the enable `t1 | x0`, the data `t1 | t2` became x1, which is wrong
// for x = 3'b100. Every pair of such muxes, as the data and in the enable.
TEST(Enableopt, OrOperandsAreRewrittenUnderWhatTheirSiblingsAreNow) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_enableopt_or_siblings");
  int design = 0;
  for (int code = 0; code < 3 * 3 * 3 * 4 * 4 * 4 * 5 * 5 * 2; ++code) {
    int rest = code;
    const auto pick = [&](int choices) {
      const int choice = rest % choices;
      rest /= choices;
      return choice;
    };
    auto io = lib.create_io("or_siblings" + std::to_string(design++));
    io->add_input("x", 1);
    auto graph = io->create_graph();
    std::vector<hhds::Pin_class> pins;
    for (int i = 0; i < 3; ++i) {  // a bit of a word is known to be 0 or 1
      pins.push_back(gu::create_get_mask(*graph, graph->get_input_pin("x"), i, i + 1).create_driver_pin(0));
      gu::set_ubits(pins.back(), 1);
    }
    const auto mux = [&](int choices) {
      auto node = gu::create_typed_node(*graph, Ntype_op::Mux);
      for (int port = 0; port < 3; ++port) {
        node.create_sink_pin(port).connect_driver(pins[pick(choices)]);
      }
      pins.push_back(node.create_driver_pin(0));
      gu::set_ubits(pins.back(), 1);
    };
    mux(3);
    mux(4);
    const auto either = [&](const std::vector<hhds::Pin_class>& operands) {
      auto node = gu::create_typed_node(*graph, Ntype_op::Or);
      for (const auto& operand : operands) {
        gu::append_sink_operand(node, Ntype_op::Or, 0).connect_driver(operand);
      }
      const auto out = node.create_driver_pin(0);
      gu::set_ubits(out, 1);
      return out;
    };
    const auto first = pins[pick(5)], second = pins[pick(5)];
    const auto enable = first == second ? first : either({first, second});
    const auto data = pick(2) != 0 ? either({pins[4], pins[3]}) : either({pins[3], pins[4]});
    std::vector<bool> before[2];
    const auto values = [&](const hhds::Pin_class& pin) {
      std::vector<bool> out;
      for (int x = 0; x < 8; ++x) {
        absl::flat_hash_map<hhds::Class_index, bool> known;
        for (int i = 0; i < 3; ++i) {
          known.emplace(pins[i].get_class_index(), (x >> i & 1) != 0);
        }
        out.push_back(value_of(pin, known));
      }
      return out;
    };
    before[0] = values(enable);
    before[1] = values(data);
    auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);
    gu::setup_sink_by_name(flop, "enable").connect_driver(enable);
    gu::setup_sink_by_name(flop, "din").connect_driver(data);
    gu::set_ubits(flop.create_driver_pin(0), 1);
    Enableopt{}.do_trans(graph);
    ASSERT_EQ(values(gu::get_driver_of_sink_name(flop, "enable")), before[0]);
    const auto after = values(gu::get_driver_of_sink_name(flop, "din"));
    for (int x = 0; x < 8; ++x) {
      ASSERT_TRUE(!before[0][x] || after[x] == before[1][x]) << "design " << code << " for x = " << x;
    }
  }
}

// `reset ? 1 : en` opens a latch whose data has the reset value under a mux on `reset`. That says nothing about a hold mux
// next to that mux: while reset is on and `en` is off the latch is open and has to keep loading its own value there.
TEST(Enableopt, AHoldMuxOutsideTheResetArmIsKept) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_enableopt_latch_override");
  auto io = lib.create_io("latch_override");
  for (const auto& [name, port] : {
           std::pair{"rst", 1},
           { "en", 2},
           {  "d", 3}
  }) {
    io->add_input(name, port);
  }
  io->add_output("q", 4);
  auto graph = io->create_graph();
  const auto rst = graph->get_input_pin("rst"), en = graph->get_input_pin("en"), d = graph->get_input_pin("d");
  auto latch = gu::create_typed_node(*graph, Ntype_op::Latch);
  auto q = latch.create_driver_pin(0);
  const auto mux = [&](hhds::Pin_class sel, hhds::Pin_class no, hhds::Pin_class yes) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Mux);
    node.create_sink_pin(0).connect_driver(sel);
    node.create_sink_pin(1).connect_driver(no);
    node.create_sink_pin(2).connect_driver(yes);
    return node;
  };
  const auto constant = [&](int value) { return gu::create_const(*graph, *Dlop::create_integer(value)); };
  auto inside = mux(en, q, d);
  auto reset = mux(rst, inside.create_driver_pin(0), constant(0));
  auto outside = mux(en, q, d);
  auto both = gu::create_typed_node(*graph, Ntype_op::Xor);
  gu::append_sink_operand(both, Ntype_op::Xor, 0).connect_driver(reset.create_driver_pin(0));
  gu::append_sink_operand(both, Ntype_op::Xor, 0).connect_driver(outside.create_driver_pin(0));
  gu::setup_sink_by_name(latch, "din").connect_driver(both.create_driver_pin(0));
  gu::setup_sink_by_name(latch, "enable").connect_driver(mux(rst, en, constant(1)).create_driver_pin(0));
  q.connect_sink(graph->get_output_pin("q"));
  Enableopt{}.do_trans(graph);
  EXPECT_TRUE(inside.is_invalid());
  ASSERT_FALSE(outside.is_invalid());
  EXPECT_EQ(outside.get_sink_pin(1).get_driver_pin(), q);
}

TEST(Enableopt, SharedIndexedMuxKeepsEveryArm) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_enableopt_shared_indexed");
  auto io = lib.create_io("shared_indexed");
  io->add_input("index", 1);
  io->add_output("q", 2);
  auto graph = io->create_graph();
  auto index = graph->get_input_pin("index");
  auto mux = gu::create_typed_node(*graph, Ntype_op::Mux);
  mux.create_sink_pin(0).connect_driver(index);
  for (int i = 0; i < 1024; ++i) {
    mux.create_sink_pin(i + 1).connect_driver(gu::create_const(*graph, *Dlop::create_integer(i)));
  }
  auto data = mux.create_driver_pin(0);
  std::vector<hhds::Node_class> states;
  for (int i = 0; i < 1024; ++i) {
    auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);
    gu::setup_sink_by_name(flop, "enable").connect_driver(index);
    gu::setup_sink_by_name(flop, "din").connect_driver(data);
    states.push_back(flop);
  }
  states.front().create_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  Enableopt{}.do_trans(graph);
  for (auto flop : states) {
    EXPECT_EQ(gu::get_driver_of_sink_name(flop, "din"), data);
    EXPECT_EQ(gu::get_driver_of_sink_name(flop, "enable"), index);
  }
  EXPECT_EQ(mux.inp_pins_snapshot().size(), 1025u);
}

// An always-open latch (no enable pin: every path writes it, the shape of a
// full `case` inside an `always @*`) stores nothing, so it is a wire even when
// its D cone is SHARED with another reader. The private-region walk used for
// hold muxes answers "unknown" at the first multi-consumer pin, which left all
// three such latches in lhdsuite's picorv32 and made `lhd sim` refuse it.
TEST(Enableopt, AlwaysOpenLatchWithSharedConeBecomesWire) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_enableopt_open_latch_shared");
  auto io = lib.create_io("open_latch_shared");
  io->add_input("a", 1);
  io->add_input("b", 2);
  io->add_output("q", 3);
  io->add_output("other", 4);
  auto graph = io->create_graph();
  auto shared = gu::create_typed_node(*graph, Ntype_op::And);
  gu::append_sink_operand(shared, Ntype_op::And, 0).connect_driver(graph->get_input_pin("a"));
  gu::append_sink_operand(shared, Ntype_op::And, 0).connect_driver(graph->get_input_pin("b"));
  auto data = shared.create_driver_pin(0);
  data.connect_sink(graph->get_output_pin("other"));  // the second consumer
  auto latch = gu::create_typed_node(*graph, Ntype_op::Latch);
  gu::setup_sink_by_name(latch, "din").connect_driver(data);
  latch.create_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  Enableopt{}.do_trans(graph);
  EXPECT_TRUE(latch.is_invalid()) << "an always-open latch over a shared cone is still a wire";
  EXPECT_EQ(graph->get_output_pin("q").get_driver_pin(), data);
}

// ...but a REAL din -> Q combinational path must keep the cell: the wire would
// close a combinational cycle. The path runs through a shared pin here, which
// is exactly where the private-region walk stops looking.
TEST(Enableopt, AlwaysOpenLatchFeedingItselfThroughSharedConeIsKept) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_enableopt_open_latch_loop");
  auto io = lib.create_io("open_latch_loop");
  io->add_input("a", 1);
  io->add_output("q", 2);
  io->add_output("other", 3);
  auto graph = io->create_graph();
  auto latch = gu::create_typed_node(*graph, Ntype_op::Latch);
  auto q = latch.create_driver_pin(0);
  auto shared = gu::create_typed_node(*graph, Ntype_op::Xor);
  gu::append_sink_operand(shared, Ntype_op::Xor, 0).connect_driver(graph->get_input_pin("a"));
  gu::append_sink_operand(shared, Ntype_op::Xor, 0).connect_driver(q);
  auto data = shared.create_driver_pin(0);
  data.connect_sink(graph->get_output_pin("other"));  // the second consumer
  gu::setup_sink_by_name(latch, "din").connect_driver(data);
  q.connect_sink(graph->get_output_pin("q"));
  Enableopt{}.do_trans(graph);
  ASSERT_FALSE(latch.is_invalid());
  EXPECT_EQ(gu::type_op_of(latch), Ntype_op::Latch);
  EXPECT_EQ(gu::get_driver_of_sink_name(latch, "din"), data);
}
}  // namespace
