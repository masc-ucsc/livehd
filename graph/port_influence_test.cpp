// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// port_influence tables on hand-built graphs: state and instances are steps,
// blackboxes and property markers end a path, the answer is exact per output,
// and all the outputs of a definition cost one pass over it.

#include "port_influence.hpp"

#include <format>
#include <memory>
#include <stdexcept>
#include <vector>

#include "cell.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "node_util.hpp"

namespace gu = livehd::graph_util;
namespace pi = livehd::port_influence;

namespace {

using Pids = std::vector<hhds::Port_id>;

// `ins` -> a new `op` cell; returns its output.
hhds::Pin_class cell(hhds::Graph& g, Ntype_op op, const std::vector<hhds::Pin_class>& ins) {
  auto n = gu::create_typed_node(g, op);
  if (op == Ntype_op::Flop) {
    for (const auto& in : ins) {
      in.connect_sink(gu::setup_sink_by_name(n, "din"));
    }
  } else {
    for (const auto& in : ins) {
      in.connect_sink(n.create_sink_pin(0));  // an n-ary cell takes every operand on sink 0
    }
  }
  return n.create_driver_pin(0);
}

// child(a:0, b:1, c:2) -> (x:3 = a & b, y:4 = flop(b), k:5 = nothing)
std::shared_ptr<hhds::GraphIO> build_child(hhds::GraphLibrary& lib) {
  auto io = lib.create_io("child");
  io->add_input("a", 0);
  io->add_input("b", 1);
  io->add_input("c", 2);
  io->add_output("x", 3);
  io->add_output("y", 4);
  io->add_output("k", 5);
  auto g = io->create_graph();
  cell(*g, Ntype_op::And, {g->get_input_pin("a"), g->get_input_pin("b")}).connect_sink(g->get_output_pin("x"));
  cell(*g, Ntype_op::Flop, {g->get_input_pin("b")}).connect_sink(g->get_output_pin("y"));
  gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(g->get_output_pin("k"));
  return io;
}

}  // namespace

TEST(PortInfluence, StateIsAStepAndOutputsStaySeparate) {
  hhds::GraphLibrary lib;
  auto child = build_child(lib)->get_graph();
  pi::Cache cache;
  const auto& r = cache.of(child);
  EXPECT_EQ(r.inputs_of(3), (Pids{0, 1}));
  EXPECT_EQ(r.inputs_of(4), (Pids{1})) << "a flop passes its din on";
  EXPECT_EQ(r.inputs_of(5), Pids{});
}

TEST(PortInfluence, InstancesUseTheirDefinitionPerOutput) {
  hhds::GraphLibrary lib;
  auto child = build_child(lib);
  auto io = lib.create_io("parent");
  io->add_input("p", 0);
  io->add_input("q", 1);
  io->add_input("r", 2);
  io->add_output("ox", 3);
  io->add_output("oy", 4);
  auto g = io->create_graph();
  auto sub = gu::create_typed_node(*g, Ntype_op::Sub);
  sub.set_subnode(child);
  g->get_input_pin("p").connect_sink(sub.create_sink_pin(0));
  g->get_input_pin("q").connect_sink(sub.create_sink_pin(1));
  g->get_input_pin("r").connect_sink(sub.create_sink_pin(2));
  sub.create_driver_pin(3).connect_sink(g->get_output_pin("ox"));
  sub.create_driver_pin(4).connect_sink(g->get_output_pin("oy"));
  pi::Cache cache;
  const auto& r = cache.of(g);
  EXPECT_EQ(r.inputs_of(3), (Pids{0, 1}));
  EXPECT_EQ(r.inputs_of(4), (Pids{1})) << "only the read output's inputs count";
}

TEST(PortInfluence, BlackboxOutputsEndThePath) {
  hhds::GraphLibrary lib;
  auto box = lib.create_io("box");
  box->add_input("i", 0);
  box->add_output("o", 1);
  auto io = lib.create_io("parent_bb");
  io->add_input("a", 0);
  io->add_input("b", 1);
  io->add_output("y", 2);
  auto g = io->create_graph();
  auto sub = gu::create_typed_node(*g, Ntype_op::Sub);
  sub.set_subnode(box);
  g->get_input_pin("a").connect_sink(sub.create_sink_pin(0));
  cell(*g, Ntype_op::Or, {sub.create_driver_pin(1), g->get_input_pin("b")}).connect_sink(g->get_output_pin("y"));
  pi::Cache cache;
  EXPECT_EQ(cache.of(g).inputs_of(2), (Pids{1}));
}

// A ring of registers: each input enters at one stage, so every output of the
// ring sees every input, and an output outside of it only its own.
TEST(PortInfluence, StateLoopReachesEveryStage) {
  hhds::GraphLibrary lib;
  auto io = lib.create_io("ring");
  constexpr int kStages = 5;
  for (int i = 0; i < kStages; ++i) {
    io->add_input(std::format("i{}", i), i);
    io->add_output(std::format("o{}", i), 100 + i);
  }
  io->add_input("lone", 50);
  io->add_output("olone", 150);
  auto g = io->create_graph();
  std::vector<hhds::Node_class> flops;
  for (int i = 0; i < kStages; ++i) {
    flops.push_back(gu::create_typed_node(*g, Ntype_op::Flop));
  }
  for (int i = 0; i < kStages; ++i) {
    const auto q = flops[i].create_driver_pin(0);
    q.connect_sink(g->get_output_pin(std::format("o{}", i)));
    cell(*g, Ntype_op::Or, {q, g->get_input_pin(std::format("i{}", i))}).connect_sink(gu::setup_sink_by_name(flops[(i + 1) % kStages], "din"));
  }
  g->get_input_pin("lone").connect_sink(g->get_output_pin("olone"));
  pi::Cache cache;
  const auto& r = cache.of(g);
  for (int i = 0; i < kStages; ++i) {
    EXPECT_EQ(r.inputs_of(100 + i), (Pids{0, 1, 2, 3, 4}));
  }
  EXPECT_EQ(r.inputs_of(150), (Pids{50}));
}

namespace {

// Output i reads the chain of inputs 0..i: every output has its own answer and
// shares its logic with all the later ones.
std::shared_ptr<hhds::Graph> build_chain(hhds::GraphLibrary& lib, int n) {
  auto io = lib.create_io(std::format("chain{}", n));
  for (int i = 0; i < n; ++i) {
    io->add_input(std::format("i{}", i), i);
    io->add_output(std::format("o{}", i), n + i);
  }
  auto g = io->create_graph();
  hhds::Pin_class prev = g->get_input_pin("i0");
  prev.connect_sink(g->get_output_pin("o0"));
  for (int i = 1; i < n; ++i) {
    prev = cell(*g, Ntype_op::Or, {prev, g->get_input_pin(std::format("i{}", i))});
    prev.connect_sink(g->get_output_pin(std::format("o{}", i)));
  }
  return g;
}

uint64_t chain_steps(int n) {
  hhds::GraphLibrary lib;
  auto g = build_chain(lib, n);
  uint64_t steps = 0;
  pi::Cache cache([&](uint64_t k) { steps += k; });
  const auto& r = cache.of(g);
  for (int i = 0; i < n; ++i) {
    const auto& ins = r.inputs_of(n + i);
    EXPECT_EQ(ins.size(), static_cast<size_t>(i + 1)) << "output " << i << " of " << n;
    EXPECT_TRUE(ins.empty() || ins.back() == static_cast<hhds::Port_id>(i));
  }
  return steps;
}

}  // namespace

// More outputs than one mask block holds, each with a different answer; and the
// work follows the size of the body, not outputs times logic.
TEST(PortInfluence, ManyOutputsCostOnePass) {
  const auto small = chain_steps(300);
  const auto large = chain_steps(1200);
  EXPECT_LT(small, 300U * 16);
  EXPECT_LT(large, 1200U * 64) << "a walk per output visits 720,000 cells here";
}

TEST(PortInfluence, AbandonedComputationKeepsNothing) {
  hhds::GraphLibrary lib;
  auto g = build_chain(lib, 40);
  int budget = 20;
  pi::Cache cache([&](uint64_t) {
    if (--budget == 0) {
      throw std::runtime_error("spent");
    }
  });
  EXPECT_THROW((void)cache.of(g), std::runtime_error);
  budget = 1'000'000;
  EXPECT_EQ(cache.of(g).inputs_of(79).size(), 40U) << "a second request computes the real answer";
}
