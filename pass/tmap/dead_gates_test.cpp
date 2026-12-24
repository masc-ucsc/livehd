// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "dead_gates.hpp"

#include <format>
#include <set>
#include <string>

#include "cell.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "test_library.hpp"

namespace {
using namespace livehd;
namespace gu = livehd::graph_util;
using Graph = std::shared_ptr<hhds::Graph>;

struct Design {
  hhds::GraphLibrary library;
  tmap::Match_library cells;
  timing::fast::Report_inputs inputs;

  explicit Design(const std::string& text) : cells(tmap::test::timed_library_of(text)) {
    inputs.liberty_text = text;
    inputs.sdc_text = "create_clock -name v -period 1000\n";
    inputs.time_unit_ps = 1;
  }
  Graph module(const std::string& name, std::initializer_list<std::string> ins, std::initializer_list<std::string> outs) {
    auto io = library.create_io(name);
    hhds::Port_id port = 1;
    for (const auto& in : ins) {
      io->add_input(in, port++);
      io->set_bits(in, 1);
    }
    for (const auto& out : outs) {
      io->add_output(out, port++);
      io->set_bits(out, 1);
    }
    return io->create_graph();
  }
  hhds::Node_class instance(const Graph& g, const std::string& module, const std::string& name) {
    auto node = gu::create_typed_node(*g, Ntype_op::Sub);
    node.set_subnode(library.find_io(module));
    node.attr(hhds::attrs::name).set(name);
    return node;
  }
  hhds::Pin_class gate(const Graph& g, const std::string& type, const std::string& name, std::initializer_list<hhds::Pin_class> from) {
    for (uint32_t id = 0; id < cells.size(); ++id) {
      if (cells.gate(id).name != type) {
        continue;
      }
      auto decl = synth::declare_cell(library, cells.cells().type(id));
      auto node = gu::create_typed_node(*g, Ntype_op::Sub);
      node.set_subnode(decl.io);
      node.attr(hhds::attrs::name).set(name);
      size_t i = 0;
      for (auto pin : from) {
        pin.connect_sink(node.create_sink_pin(decl.input_names[i++]));
      }
      auto out = node.create_driver_pin(decl.output_name);
      gu::set_ubits(out, 1);
      return out;
    }
    throw std::runtime_error("no cell " + type);
  }
  static std::set<std::string> names(const Graph& g) {
    std::set<std::string> found;
    for (auto node : g->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Sub) {
        found.emplace(node.get_name());
      }
    }
    return found;
  }
};

// `maker` computes `used` and `unused`, and a register no one reads. `reader` ignores its input `y`. Everything behind
// `y` goes, across both modules. The gate both outputs share stays, and so does the logic in front of the register.
struct Hierarchy : Design {
  Graph maker, reader, top;
  explicit Hierarchy(const std::string& text) : Design(text) {
    maker = module("maker", {"a", "b", "clk"}, {"used", "unused"});
    const auto a = maker->get_input_pin("a"), b = maker->get_input_pin("b");
    const auto shared = gate(maker, "NAND2x1", "shared", {a, b});
    gate(maker, "INVx1", "last", {shared}).connect_sink(maker->get_output_pin("used"));
    const auto first = gate(maker, "INVx1", "first", {b});
    gate(maker, "NAND2x1", "second", {shared, first}).connect_sink(maker->get_output_pin("unused"));
    auto dff = library.create_io("DFF");
    dff->add_input("D", 1);
    dff->add_input("CLK", 2);
    dff->add_output("Q", 3);
    auto flop = instance(maker, "DFF", "state");
    gate(maker, "INVx1", "next", {a}).connect_sink(flop.create_sink_pin("D"));
    maker->get_input_pin("clk").connect_sink(flop.create_sink_pin("CLK"));

    reader = module("reader", {"x", "y"}, {"z"});
    gate(reader, "INVx1", "inverter", {reader->get_input_pin("x")}).connect_sink(reader->get_output_pin("z"));

    top = module("top", {"a", "b", "clk"}, {"o0", "o1", "o2"});
    top->get_input_pin("a").connect_sink(top->get_output_pin("o2"));
    for (int i = 0; i < 2; ++i) {
      const auto m = instance(top, "maker", std::format("m{}", i)), r = instance(top, "reader", std::format("r{}", i));
      for (const auto* port : {"a", "b", "clk"}) {
        top->get_input_pin(port).connect_sink(m.create_sink_pin(port));
      }
      m.create_driver_pin("used").connect_sink(r.create_sink_pin("x"));
      m.create_driver_pin("unused").connect_sink(r.create_sink_pin("y"));
      r.create_driver_pin("z").connect_sink(top->get_output_pin(std::format("o{}", i)));
    }
  }
};

std::string library_with_flop() {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), R"lib(
cell(DFF) {
  area : 1;
  ff(IQ, IQN) { clocked_on : "CLK"; next_state : "D"; }
  pin(D) { direction : input; capacitance : 1; }
  pin(CLK) { direction : input; capacitance : 1; clock : true; }
  pin(Q) { direction : output; function : "IQ"; }
}
)lib");
  return text;
}

TEST(DeadGates, DeletesWhatAnotherModuleStoppedReading) {
  Hierarchy d(library_with_flop());
  const auto done = tmap::remove_dead_gates(*d.top, d.inputs);
  EXPECT_EQ(done.gates, 2u);
  EXPECT_EQ(d.names(d.maker), (std::set<std::string>{"shared", "last", "state", "next"}));
  EXPECT_EQ(d.names(d.reader), (std::set<std::string>{"inverter"}));
  // Both instances of the module lose them.
  double area = 0;
  for (uint32_t id = 0; id < d.cells.size(); ++id) {
    const auto& gate = d.cells.gate(id);
    area += gate.name == "INVx1" || gate.name == "NAND2x1" ? gate.area : 0;
  }
  EXPECT_DOUBLE_EQ(done.area, 2 * area);
  // The port is still driven.
  EXPECT_EQ(d.maker->get_output_pin("unused").get_driver_pins().size(), 1u);
  EXPECT_TRUE(d.maker->get_output_pin("unused").get_driver_pin().is_const());
  EXPECT_EQ(tmap::remove_dead_gates(*d.top, d.inputs).gates, 0u);
}

TEST(DeadGates, OneInstanceThatIsReadKeepsTheGate) {
  Hierarchy d(library_with_flop());
  auto output = d.top->get_output_pin("o2");
  output.del_sink(d.top->get_input_pin("a"));
  for (auto node : d.top->body().nodes()) {
    if (node.get_name() == "m1") {  // the same output of m0 is not read
      node.get_driver_pin("unused").connect_sink(output);
    }
  }
  d.gate(d.top, "INVx1", "loose", {d.top->get_input_pin("b")});
  EXPECT_EQ(tmap::remove_dead_gates(*d.top, d.inputs).gates, 1u);
  EXPECT_EQ(d.names(d.maker), (std::set<std::string>{"shared", "last", "first", "second", "state", "next"}));
  EXPECT_FALSE(d.names(d.top).contains("loose"));
}

TEST(DeadGates, AnInstanceWithoutAModelMayReadAnything) {
  Hierarchy d(library_with_flop());
  auto io = d.library.create_io("unknown");
  io->add_input("p", 1);
  io->set_bits("p", 1);
  d.top->get_input_pin("a").connect_sink(d.instance(d.top, "unknown", "u").create_sink_pin("p"));
  EXPECT_EQ(tmap::remove_dead_gates(*d.top, d.inputs).gates, 0u);
}
}  // namespace
