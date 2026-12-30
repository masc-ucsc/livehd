// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "flat_state.hpp"

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"

namespace livehd::synth {
namespace {

namespace gu = livehd::graph_util;

constexpr hhds::Port_id kClk = 1, kData = 2, kOut = 3;

std::shared_ptr<hhds::Graph> define(hhds::GraphLibrary& library, const std::string& name) {
  const auto io = library.create_io(name);
  io->add_input("clk", kClk);
  io->add_input("d", kData);
  io->add_output("o", kOut);
  for (const char* port : {"clk", "d", "o"}) {
    io->set_bits(port, 1);
    io->set_unsign(port, true);
  }
  return io->create_graph();
}

hhds::Pin_class instance(hhds::Graph& in, const hhds::Graph& of, const std::string& name, const hhds::Pin_class& data) {
  auto node = gu::create_typed_node(in, Ntype_op::Sub);
  node.set_subnode(of.get_io());
  node.attr(hhds::attrs::name).set(name);
  in.get_input_pin("clk").connect_sink(node.create_sink_pin(kClk));
  data.connect_sink(node.create_sink_pin(kData));
  auto out = node.create_driver_pin(kOut);
  gu::set_ubits(out, 1);
  return out;
}

struct Design {
  int other_nodes = 0;  // in front of the registers and instances
  std::string register_name = "state", instance_name = "lane";
  int64_t tied = 0;
};

// The names of the copies for `top`, whose first `holder` has a constant input and the second one a live input.
std::set<std::string> copies(const Design& design) {
  hhds::GraphLibrary library;
  const auto shift = [&](hhds::Graph& g) {
    for (int i = 0; i < design.other_nodes; ++i) {
      auto node = gu::create_typed_node(g, Ntype_op::Not);
      g.get_input_pin("d").connect_sink(node.create_sink_pin(0));
      gu::set_ubits(node.create_driver_pin(0), 1);
    }
  };
  const auto leaf = define(library, "leaf"), holder = define(library, "holder"), top = define(library, "top");
  shift(*leaf);
  auto reg = gu::create_typed_node(*leaf, Ntype_op::Flop, 1);
  gu::set_ubits(reg.create_driver_pin(0), 1);
  reg.attr(hhds::attrs::name).set(design.register_name);
  leaf->get_input_pin("d").connect_sink(gu::setup_sink_by_name(reg, "din"));
  leaf->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(reg, "clock_pin"));
  reg.create_driver_pin(0).connect_sink(leaf->get_output_pin("o"));

  shift(*holder);
  instance(*holder, *leaf, design.instance_name, holder->get_input_pin("d")).connect_sink(holder->get_output_pin("o"));

  shift(*top);
  auto both = gu::create_typed_node(*top, Ntype_op::Xor);
  instance(*top, *holder, "tied", gu::create_const(*top, *Dlop::create_integer(design.tied))).connect_sink(both.create_sink_pin(0));
  instance(*top, *holder, "live", top->get_input_pin("d")).connect_sink(both.create_sink_pin(1));
  gu::set_ubits(both.create_driver_pin(0), 1);
  both.create_driver_pin(0).connect_sink(top->get_output_pin("o"));

  std::vector<std::shared_ptr<hhds::Graph>> definitions{top, holder, leaf};
  const auto stats = fold_flat_state(definitions, "top", nullptr);
  EXPECT_TRUE(stats && stats->folded_bits == 1);
  std::set<std::string> names;
  for (const auto& graph : definitions) {
    if (graph != top && graph != holder && graph != leaf) {
      names.emplace(graph->get_name());
    }
  }
  return names;
}

// The synthesis caches find the regions of a copy by its name.
TEST(FlatState, TheNameOfACopyTellsItsFactsAndSurvivesOtherEdits) {
  const auto base = copies({});
  ASSERT_EQ(base.size(), 2U);
  EXPECT_TRUE(base.begin()->starts_with("holder__f")) << *base.begin();
  EXPECT_TRUE(base.rbegin()->starts_with("leaf__f")) << *base.rbegin();
  EXPECT_EQ(copies({.other_nodes = 3}), base);

  const auto expect_new = [&](const Design& design) {
    for (const auto& name : copies(design)) {
      EXPECT_FALSE(base.contains(name)) << name;
    }
  };
  expect_new({.register_name = "other"});
  expect_new({.tied = 1});
  const auto moved = copies({.instance_name = "other"});
  EXPECT_NE(*moved.begin(), *base.begin());
  EXPECT_EQ(*moved.rbegin(), *base.rbegin()) << "the leaf is the same";
}

// `o = r | ~(d & k)` over the register r of an instance: the state bits folded.
uint64_t folded_beside(const Dlop& k) {
  hhds::GraphLibrary library;
  const auto leaf = define(library, "leaf"), top = define(library, "top");
  auto reg = gu::create_typed_node(*leaf, Ntype_op::Flop, 1);
  gu::set_ubits(reg.create_driver_pin(0), 1);
  leaf->get_input_pin("d").connect_sink(gu::setup_sink_by_name(reg, "din"));
  leaf->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(reg, "clock_pin"));
  reg.create_driver_pin(0).connect_sink(leaf->get_output_pin("o"));

  const auto cell = [&](Ntype_op op, const hhds::Pin_class& a, const hhds::Pin_class& b) {
    auto node = gu::create_typed_node(*top, op, 1);
    a.connect_sink(gu::setup_sink_pid(node, 0));
    b.connect_sink(gu::setup_sink_pid(node, 0));
    return node.get_driver_pin(0);
  };
  const auto masked = cell(Ntype_op::And, top->get_input_pin("d"), gu::create_const(*top, k));
  const auto inverted = cell(Ntype_op::Xor, masked, gu::create_const(*top, *Dlop::create_integer(1)));
  cell(Ntype_op::Or, instance(*top, *leaf, "lane", top->get_input_pin("d")), inverted).connect_sink(top->get_output_pin("o"));

  std::vector<std::shared_ptr<hhds::Graph>> definitions{top, leaf};
  const auto stats = fold_flat_state(definitions, "top", nullptr);
  EXPECT_TRUE(stats);
  return stats ? stats->folded_bits : 0;
}

// With k = 0 the output is 1 and hides r. A ? may become 1, and then only r = 1 makes the output 1.
TEST(FlatState, AnUnknownBitHidesNoRegister) {
  EXPECT_EQ(folded_beside(*Dlop::create_integer(0)), 1U);
  EXPECT_EQ(folded_beside(*Dlop::from_binary("0?", false)), 0U);
}

// Nothing has to cross an instance: a register of two bits that loads `d & 1`.
TEST(FlatState, ADesignOfOneModuleLosesItsConstantBitsToo) {
  hhds::GraphLibrary library;
  const auto top = define(library, "top");
  gu::set_ubits(top->get_input_pin("d"), 1);
  auto masked = gu::create_typed_node(*top, Ntype_op::And, 2);
  top->get_input_pin("d").connect_sink(gu::setup_sink_pid(masked, 0));
  gu::create_const(*top, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(masked, 0));
  auto reg = gu::create_typed_node(*top, Ntype_op::Flop, 1);
  gu::set_ubits(reg.create_driver_pin(0), 2);
  masked.get_driver_pin(0).connect_sink(gu::setup_sink_by_name(reg, "din"));
  top->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(reg, "clock_pin"));
  reg.create_driver_pin(0).connect_sink(top->get_output_pin("o"));

  std::vector<std::shared_ptr<hhds::Graph>> definitions{top};
  const auto stats = fold_flat_state(definitions, "top", nullptr);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->folded_bits, 1U);
  EXPECT_EQ(definitions.size(), 1U);
  int bits = 0;
  for (auto node : top->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Flop) {
      bits += gu::bits_of(node.get_driver_pin(0));
    }
  }
  EXPECT_EQ(bits, 1);
}

// Two instances of a memory of four bits. One of them stores the constant 2 in the two low bits of every word.
TEST(FlatState, AMemoryLosesTheColumnsThatAreConstantInItsInstance) {
  hhds::GraphLibrary library;
  const auto ports = [&](const std::string& name) {
    const auto io = library.create_io(name);
    io->add_input("clk", kClk);
    io->add_input("d", kData);
    io->add_output("o", kOut);
    for (const auto& [port, bits] : {
             std::pair{"clk", 1U},
             {  "d", 4U},
             {  "o", 4U}
    }) {
      io->set_bits(port, bits);
      io->set_unsign(port, true);
    }
    auto graph = io->create_graph();
    gu::set_ubits(graph->get_input_pin("d"), 4);
    return graph;
  };
  const auto leaf = ports("leaf"), top = ports("top");
  auto mem = gu::create_typed_node(*leaf, Ntype_op::Memory);
  mem.attr(hhds::attrs::name).set("words");
  const auto connect = [&](int port, const char* field, const hhds::Pin_class& value) {
    value.connect_sink(mem.create_sink_pin(port * Ntype::Memory_port_stride + Ntype::get_sink_pid(Ntype_op::Memory, field)));
  };
  const auto number = [](hhds::Graph& g, int64_t v) { return gu::create_const(g, *Dlop::create_integer(v)); };
  connect(0, "bits", number(*leaf, 4));
  connect(0, "size", number(*leaf, 2));
  connect(0, "type", number(*leaf, Ntype::Memory_type_async));
  connect(0, "clock_pin", leaf->get_input_pin("clk"));
  connect(0, "din", leaf->get_input_pin("d"));
  for (int port = 0; port < 2; ++port) {  // the write port, the read port
    connect(port, "rdport", number(*leaf, port));
    auto address = gu::create_get_mask(*leaf, leaf->get_input_pin("d"), 3, 4).create_driver_pin(0);
    gu::set_ubits(address, 1);
    connect(port, "addr", address);
  }
  auto word = mem.create_driver_pin(1);
  gu::set_ubits(word, 4);
  word.connect_sink(leaf->get_output_pin("o"));

  auto lanes = gu::create_typed_node(*top, Ntype_op::Concat);
  auto high = gu::create_get_mask(*top, top->get_input_pin("d"), 2, 4).create_driver_pin(0);
  gu::set_ubits(high, 2);
  high.connect_sink(lanes.create_sink_pin(0));
  number(*top, 2).connect_sink(lanes.create_sink_pin(1));
  number(*top, 2).connect_sink(lanes.create_sink_pin(2));
  number(*top, 2).connect_sink(lanes.create_sink_pin(3));
  auto tied = lanes.create_driver_pin(0);
  gu::set_ubits(tied, 4);
  auto both = gu::create_typed_node(*top, Ntype_op::Xor);
  std::vector<hhds::Node_class> instances;
  for (const auto& data : {tied, top->get_input_pin("d")}) {
    auto out = instance(*top, *leaf, instances.empty() ? "tied" : "live", data);
    gu::set_ubits(out, 4);
    out.connect_sink(gu::setup_sink_by_name(both, "as"));
    instances.push_back(out.get_master_node());
  }
  gu::set_ubits(both.create_driver_pin(0), 4);
  both.get_driver_pin(0).connect_sink(top->get_output_pin("o"));

  std::vector<std::shared_ptr<hhds::Graph>> definitions{top, leaf};
  const auto stats = fold_flat_state(definitions, "top", nullptr);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->memory_columns, 2U);
  EXPECT_EQ(stats->copies, 1U);
  EXPECT_EQ(instances[1].get_subnode_graph().get(), leaf.get());
  EXPECT_EQ(leaf->get_output_pin("o").get_driver_pin(), word) << "the definition of the live instance is as it was";
  const auto copy = instances[0].get_subnode_graph();
  ASSERT_NE(copy.get(), leaf.get());
  int windows = 0;
  for (auto node : copy->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Memory) {
      for (const auto& edge : node.get_driver_pin(1).out_edges()) {
        const auto range = gu::bit_range(edge.sink.get_master_node());
        ASSERT_TRUE(range);
        EXPECT_EQ(range->first, 2);
        ++windows;
      }
    }
  }
  EXPECT_EQ(windows, 1);
}

}  // namespace
}  // namespace livehd::synth
