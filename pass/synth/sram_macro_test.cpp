// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sram_macro.hpp"

#include <memory>
#include <string>
#include <vector>

#include "attrs.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "node_util.hpp"

namespace livehd::synth {
namespace {
namespace gu = livehd::graph_util;

// One write and one read port, two words of 8 bits.
struct Fixture {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph;

  explicit Fixture(const char* definition = "top") {
    const auto io = library.create_io(definition);
    hhds::Port_id id = 1;
    for (const auto* name : {"clk", "addr", "write", "read", "data"}) {
      io->add_input(name, id++);
      io->set_bits(name, std::string{name} == "data" ? 8 : 1);
      io->set_unsign(name, true);
    }
    io->add_output("q", id);
    io->set_bits("q", 8);
    io->set_unsign("q", true);
    graph = io->create_graph();
    auto memory = gu::create_typed_node(*graph, Ntype_op::Memory);
    const auto connect = [&](int port, const char* field, const hhds::Pin_class& value) {
      value.connect_sink(memory.create_sink_pin(port * Ntype::Memory_port_stride + Ntype::get_sink_pid(Ntype_op::Memory, field)));
    };
    const auto constant = [&](int value) { return gu::create_const(*graph, *Dlop::create_integer(value)); };
    connect(0, "bits", constant(8));
    connect(0, "size", constant(2));
    connect(0, "posclk", constant(1));
    connect(0, "clock_pin", graph->get_input_pin("clk"));
    connect(0, "type", constant(Ntype::Memory_type_mixed));
    connect(0, "din", graph->get_input_pin("data"));
    for (int port = 0; port < 2; ++port) {
      connect(port, "rdport", constant(port));
      connect(port, "addr", graph->get_input_pin("addr"));
      connect(port, "enable", graph->get_input_pin(port ? "read" : "write"));
    }
    auto word = memory.create_driver_pin(1);
    gu::set_ubits(word, 8);
    word.connect_sink(graph->get_output_pin("q"));
  }
};

// The steps between the mapping and the end time the netlist with the views, the end with the macros themselves.
TEST(SramMacro, AViewIsTheMacroThatReplacesTheModule) {
  Fixture f;
  std::vector<std::shared_ptr<hhds::Graph>> graphs{f.graph};
  const Sram_tech tech;
  EXPECT_TRUE(memory_views(graphs, tech).empty()) << "a memory that is still a node has no name to bind";
  EXPECT_TRUE(enclose_memories(graphs, 0).empty());
  ASSERT_EQ(graphs.size(), 2u);
  const auto memory = graphs.back();
  EXPECT_TRUE(memory->get_input_node().attr(attrs::memory_module).has());
  EXPECT_TRUE(enclose_memories(graphs, 0).empty());
  EXPECT_EQ(graphs.size(), 2u) << "each memory gets one module";

  const auto views = memory_views(graphs, tech);
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views.front().first, memory->get_name());
  EXPECT_TRUE(f.library.find_io(views.front().first)->get_graph()) << "a view must leave the body";
  EXPECT_EQ(memory_views(graphs, tech), views);

  const auto made = macro_memories(graphs, tech);
  EXPECT_EQ(made.liberties, views);
  EXPECT_FALSE(f.library.find_io(views.front().first)->get_graph());
}

// The macro of an edited design is found by name: its views, and its place in the last floorplan.
TEST(SramMacro, AMemoryKeepsItsNameWhenItsRegionGetsAnother) {
  const auto name_in = [](const char* region) {
    Fixture f(region);
    std::vector<std::shared_ptr<hhds::Graph>> graphs{f.graph};
    EXPECT_TRUE(enclose_memories(graphs, 0).empty());
    return std::string{graphs.back()->get_name()};
  };
  const auto name = name_in("top");
  EXPECT_EQ(name_in("top__a_0123456789abcdef"), name);
  EXPECT_EQ(name_in("top__a_fedcba9876543210"), name);
  EXPECT_EQ(name_in("top__a_fedcba9876543210_r1"), name);
  EXPECT_EQ(name_in("top__a_fedcba9876543210_r12"), name);
  // The memory of another definition is another memory.
  EXPECT_NE(name_in("top2__a_0123456789abcdef"), name);
  EXPECT_NE(name_in("top__a_first"), name);
  EXPECT_NE(name_in("top__a_0123456789abcdef0"), name);
  EXPECT_NE(name_in("top__a_0123456789abcdef_ram"), name);
  EXPECT_NE(name_in("top__a_0123456789abcdef_r0"), name);
  EXPECT_NE(name_in("top__a_0123456789abcdef_r1_copy"), name);
}

TEST(SramMacro, ASmallMemoryStaysWhereItIs) {
  Fixture f;
  std::vector<std::shared_ptr<hhds::Graph>> graphs{f.graph};
  Sram_tech tech;
  tech.min_bits = 17;
  const auto kept = enclose_memories(graphs, tech.min_bits);
  ASSERT_EQ(kept.size(), 1u);
  EXPECT_EQ(kept.front().second, "below synth.memory.max_bits");
  EXPECT_EQ(graphs.size(), 1u);
  // A module made for a lower limit has no view either.
  EXPECT_TRUE(enclose_memories(graphs, 16).empty());
  EXPECT_TRUE(memory_views(graphs, tech).empty());
  tech.min_bits = 16;
  EXPECT_EQ(memory_views(graphs, tech).size(), 1u);
}
}  // namespace
}  // namespace livehd::synth
