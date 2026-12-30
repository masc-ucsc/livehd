// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "dead_gates.hpp"

#include <format>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "cell.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/timing/bind_graph.hpp"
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
  hhds::Node_class flop(const Graph& g, const std::string& name) {
    auto dff = library.create_io("DFF");
    dff->add_input("D", 1);
    dff->add_input("CLK", 2);
    dff->add_output("Q", 3);
    return instance(g, "DFF", name);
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
  tmap::Dead_gates sweep(const Graph& top, bool registers = false) { return tmap::remove_dead_gates(library, *top, inputs, cells, registers); }
  static hhds::Pin_class constant(const Graph& g, int value) { return gu::create_const(*g, *Dlop::create_integer(value)); }
  // The cells by name, each with the drivers of its inputs: "g(NAND2x1 a b)".
  static std::map<std::string, std::string> nodes(const Graph& g) {
    std::map<std::string, std::string> found;
    for (auto node : g->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Sub) {
        auto& text = found[std::string(node.get_name())];
        text = node.get_subnode_io()->get_name();
        for (const auto& pin : node.inp_sorted_pins()) {
          const auto driver = pin.get_driver_pin();
          text += " ";
          text += driver.is_const() ? gu::const_of(driver).to_pyrope()
                                    : std::string(gu::is_graph_input_pin(driver) ? driver.get_pin_name() : driver.get_master_node().get_name());
        }
      }
    }
    return found;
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
    auto flop = this->flop(maker, "state");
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
  const auto done = d.sweep(d.top);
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
  EXPECT_EQ(d.sweep(d.top).gates, 0u);
}

TEST(DeadGates, ARegisterThatNothingObservesGoesWithWhatItReads) {
  for (const bool registers : {false, true}) {
    Hierarchy d(library_with_flop());
    const auto done = d.sweep(d.top, registers);
    EXPECT_EQ(done.registers, registers ? 1u : 0u);
    EXPECT_DOUBLE_EQ(done.register_area, registers ? 2 : 0);  // in both instances
    EXPECT_EQ(done.gates, registers ? 3u : 2u);
    EXPECT_EQ(d.names(d.maker), (registers ? std::set<std::string>{"shared", "last"} : std::set<std::string>{"shared", "last", "state", "next"}));
  }
}

// Registers that read each other, behind the last one that is read. A clock gate goes with its registers.
TEST(DeadGates, TheRegistersBehindAnOutputStay) {
  auto text = library_with_flop();
  text.insert(text.rfind('}'), R"lib(
cell(ICG) {
  area : 2;
  clock_gating_integrated_cell : latch_posedge;
  pin(CLK) { direction : input; capacitance : 1; clock : true; }
  pin(ENA) { direction : input; capacitance : 1; clock_gate_enable_pin : true; }
  pin(GCLK) { direction : output; clock_gate_out_pin : true; }
}
)lib");
  for (const bool instantiated : {false, true}) {
    Design d(text);
    auto icg = d.library.create_io("ICG");
    icg->add_input("CLK", 1);
    icg->add_input("ENA", 2);
    icg->add_output("GCLK", 3);
    const auto top = d.module("top", {"a", "en", "clk"}, {"o"});
    const auto clocked = [&](const std::string& name) {
      const auto gate = d.instance(top, "ICG", name);
      top->get_input_pin("clk").connect_sink(gate.create_sink_pin("CLK"));
      d.gate(top, "INVx1", name + "_enable", {top->get_input_pin("en")}).connect_sink(gate.create_sink_pin("ENA"));
      return gate.create_driver_pin("GCLK");
    };
    const auto live = clocked("live"), dead = clocked("dead");
    std::map<std::string, hhds::Node_class> flops;
    for (const auto* name : {"first", "last", "ring", "ring2"}) {
      flops.emplace(name, d.flop(top, name));
      (name[0] == 'r' ? dead : live).connect_sink(flops.at(name).create_sink_pin("CLK"));
    }
    const auto load = [&](const char* to, hhds::Pin_class from) { from.connect_sink(flops.at(to).create_sink_pin("D")); };
    const auto q = [&](const char* of) { return flops.at(of).create_driver_pin("Q"); };
    load("first", d.gate(top, "NAND2x1", "hold", {q("first"), top->get_input_pin("a")}));
    load("last", q("first"));
    q("last").connect_sink(top->get_output_pin("o"));
    load("ring", d.gate(top, "NAND2x1", "loop", {q("ring2"), q("last")}));
    load("ring2", q("ring"));
    if (instantiated) {
      flops.at("ring2").attr(attrs::user_cell).set({});
    }
    std::set<std::string> kept{"first", "last", "hold", "live", "live_enable"};
    if (instantiated) {
      kept.merge(std::set<std::string>{"ring", "ring2", "loop", "dead", "dead_enable"});
    }
    const auto done = d.sweep(top, true);
    EXPECT_EQ(d.names(top), kept);
    EXPECT_EQ(done.registers, instantiated ? 0u : 3u);
    EXPECT_DOUBLE_EQ(done.register_area, instantiated ? 0 : 4);
    EXPECT_EQ(done.gates, instantiated ? 0u : 2u);
  }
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
  EXPECT_EQ(d.sweep(d.top).gates, 1u);
  EXPECT_EQ(d.names(d.maker), (std::set<std::string>{"shared", "last", "first", "second", "state", "next"}));
  EXPECT_FALSE(d.names(d.top).contains("loose"));
}

TEST(DeadGates, AnInstanceWithoutAModelMayReadAnything) {
  Hierarchy d(library_with_flop());
  auto io = d.library.create_io("unknown");
  io->add_input("p", 1);
  io->set_bits("p", 1);
  d.top->get_input_pin("a").connect_sink(d.instance(d.top, "unknown", "u").create_sink_pin("p"));
  EXPECT_EQ(d.sweep(d.top).gates, 0u);
}

// Every cell of one unit of drive: a larger one has half the slope at twice the pin and the area.
std::string fold_library(const std::string& more = {}) {
  auto text = library_with_flop();
  using tmap::test::timed_cell;
  text.insert(text.rfind('}'), timed_cell("BUFx2", 4, 2, {"A"}, {20}, 2, "A") + timed_cell("NAND3x1", 3, 1, {"A", "B", "C"}, {20, 30, 40}, 4, "!(A&B&C)")
                                   + timed_cell("AND2x1", 3, 1, {"A", "B"}, {30, 40}, 4, "A&B") + timed_cell("NOR2x1", 2, 1, {"A", "B"}, {15, 25}, 4, "!(A|B)")
                                   + timed_cell("OR2x1", 3, 1, {"A", "B"}, {35, 45}, 4, "A|B") + timed_cell("XOR2x1", 5, 2, {"A", "B"}, {40, 40}, 4, "A^B")
                                   + timed_cell("AOI21x1", 3, 1, {"A", "B", "C"}, {30, 30, 30}, 4, "!((A&B)|C)")
                                   + timed_cell("MUX2x1", 6, 2, {"D0", "D1", "S"}, {50, 50, 60}, 4, "(S&D1)|(!S&D0)") + more);
  return text;
}

// `inner` with the inputs a, b and t, and the output y, twice in the top.
struct Twice : Design {
  Graph inner, top;
  std::vector<hhds::Node_class> instances;
  explicit Twice(const std::string& text) : Design(text) {
    inner = module("inner", {"a", "b", "t"}, {"y"});
    top = module("top", {"a", "b", "c", "clk"}, {"o0", "o1"});
    for (int i = 0; i < 2; ++i) {
      instances.push_back(instance(top, "inner", std::format("i{}", i)));
      top->get_input_pin("a").connect_sink(instances[i].create_sink_pin("a"));
      top->get_input_pin("b").connect_sink(instances[i].create_sink_pin("b"));
      instances[i].create_driver_pin("y").connect_sink(top->get_output_pin(std::format("o{}", i)));
    }
  }
  [[nodiscard]] hhds::Pin_class in(const char* port) const { return inner->get_input_pin(port); }
  void out(hhds::Pin_class pin) const { pin.connect_sink(inner->get_output_pin("y")); }
  void tie(hhds::Pin_class first, hhds::Pin_class second) {
    first.connect_sink(instances[0].create_sink_pin("t"));
    second.connect_sink(instances[1].create_sink_pin("t"));
  }
  void tie(int value) { tie(constant(top, value), constant(top, value)); }
};

TEST(ConstantGates, AConstantInEveryInstanceLeavesASmallerCell) {
  Twice d(fold_library());
  d.out(d.gate(d.inner, "NAND3x1", "g0_NAND3x1", {d.in("a"), d.in("t"), d.in("b")}));
  d.tie(1);
  const auto done = d.sweep(d.top);
  EXPECT_EQ(done.folded, 1u);
  EXPECT_DOUBLE_EQ(done.folded_area, 2);  // one less in each of the two
  EXPECT_EQ(done.gates, 0u);
  // The name ends with that of the cell, as the writer of a region has it.
  EXPECT_EQ(d.nodes(d.inner), (std::map<std::string, std::string>{
                                  {"g0_NAND2x1", "NAND2x1 a b"}
  }));
  EXPECT_EQ(d.sweep(d.top).folded, 0u);
}

TEST(ConstantGates, AnotherInstanceKeepsTheGate) {
  for (const bool constant : {false, true}) {
    Twice d(fold_library());
    d.out(d.gate(d.inner, "NAND3x1", "g", {d.in("a"), d.in("t"), d.in("b")}));
    d.tie(d.constant(d.top, 1), constant ? d.constant(d.top, 0) : d.top->get_input_pin("c"));
    EXPECT_EQ(d.sweep(d.top).folded, 0u);
    EXPECT_EQ(d.nodes(d.inner), (std::map<std::string, std::string>{
                                    {"g", "NAND3x1 a t b"}
    }));
  }
}

TEST(ConstantGates, OneInputThatIsLeftIsABufferOrAnInverter) {
  for (const bool selected : {false, true}) {
    Twice d(fold_library());
    const auto mux = d.gate(d.inner, "MUX2x1", "mux", {d.in("a"), d.in("b"), d.in("t")});
    d.out(d.gate(d.inner, "XOR2x1", "xor", {mux, d.in("t")}));
    d.tie(selected);
    EXPECT_EQ(d.sweep(d.top).folded, 2u);
    EXPECT_EQ(d.nodes(d.inner), (selected ? std::map<std::string, std::string>{{"mux", "BUFx1 b"}, {"xor", "INVx1 mux"}}
                                          : std::map<std::string, std::string>{{"mux", "BUFx1 a"}, {"xor", "BUFx1 mux"}}));
  }
}

// What becomes a constant takes the gates with it that read it in another module, and those that were only there for it.
TEST(ConstantGates, AConstantGoesThroughTheModules) {
  Twice d(fold_library());
  d.out(d.gate(d.inner, "OR2x1", "or", {d.in("a"), d.in("t")}));
  auto maker = d.module("maker", {"b", "t"}, {"y"});
  const auto other = d.gate(maker, "INVx1", "inverter", {maker->get_input_pin("b")});
  d.gate(maker, "NOR2x1", "nor", {other, maker->get_input_pin("t")}).connect_sink(maker->get_output_pin("y"));
  const auto m = d.instance(d.top, "maker", "m");
  d.top->get_input_pin("b").connect_sink(m.create_sink_pin("b"));
  d.constant(d.top, 1).connect_sink(m.create_sink_pin("t"));
  d.tie(m.create_driver_pin("y"), m.create_driver_pin("y"));
  const auto done = d.sweep(d.top);
  EXPECT_EQ(done.gates, 2u);
  EXPECT_EQ(done.folded, 1u);
  EXPECT_TRUE(d.nodes(maker).empty());
  EXPECT_EQ(gu::const_of(maker->get_output_pin("y").get_driver_pin()).to_just_i64(), 0);
  EXPECT_EQ(d.nodes(d.inner), (std::map<std::string, std::string>{
                                  {"or", "BUFx1 a"}
  }));
}

TEST(ConstantGates, OneNetOnTwoPins) {
  Twice d(fold_library());
  const auto x = d.gate(d.inner, "XOR2x1", "xor", {d.in("a"), d.in("t")});
  const auto n = d.gate(d.inner, "NAND2x1", "nand", {d.in("a"), d.in("t")});
  d.out(d.gate(d.inner, "NOR2x1", "nor", {x, n}));
  d.tie(d.top->get_input_pin("a"), d.top->get_input_pin("a"));
  const auto done = d.sweep(d.top);
  EXPECT_EQ(done.gates, 1u) << "a ^ a";
  EXPECT_EQ(d.nodes(d.inner), (std::map<std::string, std::string>{
                                  {"nand",    "INVx1 a"},
                                  { "nor", "INVx1 nand"}
  }));
}

TEST(ConstantGates, TheNewCellIsNotSlower) {
  // The inverter of the same strength, not the smallest one.
  Twice strong(fold_library());
  strong.out(strong.gate(strong.inner, "NAND2x2", "g", {strong.in("a"), strong.in("t")}));
  strong.tie(1);
  EXPECT_EQ(strong.sweep(strong.top).folded, 1u);
  EXPECT_EQ(strong.nodes(strong.inner).at("g"), "INVx2 a");
  using tmap::test::timed_cell;
  struct Case {
    std::string cell;  // OR2, slower or faster than each buffer
    bool folds;
  };
  for (const auto& [cell, folds] : {
           Case{timed_cell("ORx", 3,  1, {"A", "B"}, {21, 21}, 4, "A|B"),  true},
           Case{timed_cell("ORx", 3,  1, {"A", "B"}, {19, 21}, 4, "A|B"), false}, // the buffer takes longer
           Case{timed_cell("ORx", 3,  1, {"A", "B"}, {21, 21}, 3, "A|B"), false}, // with a load
           Case{timed_cell("ORx", 3, .5, {"A", "B"}, {21, 21}, 4, "A|B"), false}, // its pin is larger, 2 ps for a small gate in front of it
           Case{timed_cell("ORx", 3, .5, {"A", "B"}, {23, 23}, 4, "A|B"),  true},
           Case{timed_cell("ORx", 1,  1, {"A", "B"}, {21, 21}, 4, "A|B"), false}, // and so is the cell
  }) {
    Twice d(fold_library(cell));
    d.out(d.gate(d.inner, "ORx", "g", {d.in("a"), d.in("t")}));
    d.tie(0);
    EXPECT_EQ(d.sweep(d.top).folded, folds ? 1u : 0u) << cell;
    EXPECT_EQ(d.nodes(d.inner).at("g"), folds ? "BUFx1 a" : "ORx a t") << cell;
  }
}

// Pin A of the NAND2 is the fast one. It goes to the input that was fast before.
TEST(ConstantGates, PinsThatAreAlikeTradePlaces) {
  for (const bool swapped : {false, true}) {
    const auto [either, both] = swapped ? std::pair{30.0, 10.0} : std::pair{10.0, 30.0};
    Twice d(fold_library(tmap::test::timed_cell("OAIx", 3, 1, {"A", "B", "C"}, {either, either, both}, 4, "!((A|B)&C)")));
    d.out(d.gate(d.inner, "OAIx", "g", {d.in("a"), d.in("t"), d.in("b")}));
    d.tie(0);
    EXPECT_EQ(d.sweep(d.top).folded, 1u);
    EXPECT_EQ(d.nodes(d.inner).at("g"), swapped ? "NAND2x1 b a" : "NAND2x1 a b");
  }
}

TEST(ConstantGates, TheNewCellMayDriveAsMuch) {
  for (const int limit : {50, 200}) {
    auto text = fold_library(tmap::test::timed_cell("ORx", 5, 2, {"A", "B"}, {50, 50}, 4, "A|B"));
    const auto limited = [&](const std::string& cell, int most) {
      const std::string pin = "pin(Y) { direction : output;";
      text.insert(text.find(pin, text.find("cell(" + cell + ")")) + pin.size(), std::format(" max_capacitance : {};", most));
    };
    limited("ORx", 100);
    limited("BUFx1", limit);
    limited("BUFx2", 100);
    Twice d(text);
    d.out(d.gate(d.inner, "ORx", "g", {d.in("a"), d.in("t")}));
    d.tie(0);
    d.sweep(d.top);
    EXPECT_EQ(d.nodes(d.inner).at("g"), limit < 100 ? "BUFx2 a" : "BUFx1 a");
  }
}

TEST(ConstantGates, ACellOfTheSourceStaysAndSoDoesWhatReadsIt) {
  Twice d(fold_library());
  const auto kept = d.gate(d.inner, "AND2x1", "kept", {d.in("a"), d.in("t")});
  kept.get_master_node().attr(attrs::user_cell).set({});
  d.out(d.gate(d.inner, "OR2x1", "or", {d.in("b"), kept}));
  d.tie(0);
  EXPECT_EQ(d.sweep(d.top).folded, 0u);
  EXPECT_EQ(d.nodes(d.inner), (std::map<std::string, std::string>{
                                  {"kept",   "AND2x1 a t"},
                                  {  "or", "OR2x1 b kept"}
  }));
}

TEST(ConstantGates, TheGatesOfAClockStay) {
  Twice d(fold_library());
  auto flop = d.flop(d.inner, "flop");
  const auto enable = d.gate(d.inner, "OR2x1", "enable", {d.in("b"), d.in("t")});
  d.gate(d.inner, "AND2x1", "clock", {d.in("a"), enable}).connect_sink(flop.create_sink_pin("CLK"));
  d.gate(d.inner, "OR2x1", "data", {d.in("b"), d.in("t")}).connect_sink(flop.create_sink_pin("D"));
  d.out(flop.create_driver_pin("Q"));
  d.tie(1);
  const auto done = d.sweep(d.top);
  EXPECT_EQ(done.gates, 1u);
  EXPECT_EQ(d.nodes(d.inner), (std::map<std::string, std::string>{
                                  { "clock", "AND2x1 a enable"},
                                  {"enable",       "OR2x1 b t"},
                                  {  "flop",     "DFF 1 clock"}
  }));
}

// The value of every output of a design of gates, for 64 random values of the inputs.
std::map<std::string, uint64_t> outputs(Design& d, const Graph& top, std::map<std::string, uint64_t> inputs) {
  const auto types = timing::fast::cell_types(d.inputs);
  const auto bound = timing::fast::bind_hier(*top, *types);
  const auto& nl = *bound.netlist;
  std::map<uint32_t, std::string> ports;
  for (const auto& port : nl.ports()) {
    ports[port.cell] = port.name;
  }
  std::map<uint32_t, uint64_t> values;  // by driver
  const auto of = [&](auto&& self, uint32_t sink) -> uint64_t {
    if (const auto it = nl.constants().find(sink); it != nl.constants().end()) {
      return it->second ? ~uint64_t{0} : 0;
    }
    const auto driver = nl.driver_of(nl.net_of(sink)), cell = nl.cell_of(driver), type = nl.type_of(cell);
    if (type == timing::fast::Cell_types::input_port_type) {
      return inputs.at(ports.at(cell));
    }
    if (const auto it = values.find(driver); it != values.end()) {
      return it->second;
    }
    std::vector<uint64_t> in;
    for (const auto local : types->type(type).logic_inputs) {
      in.push_back(self(self, nl.pin(cell, local)));
    }
    uint64_t value = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
      unsigned row = 0;
      for (size_t i = 0; i < in.size(); ++i) {
        row |= static_cast<unsigned>(in[i] >> bit & 1U) << i;
      }
      value |= (*types->pin(type, nl.local_of(driver)).function >> row & 1U) << bit;
    }
    return values[driver] = value;
  };
  std::map<std::string, uint64_t> result;
  for (const auto& port : nl.ports()) {
    if (!port.input) {
      result[port.name] = of(of, nl.pin(port.cell, 0));
    }
  }
  return result;
}

TEST(ConstantGates, RandomDesignsKeepEveryOutput) {
  std::mt19937_64 rng(5);
  const auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };
  const std::vector<std::pair<std::string, unsigned>> kinds{
      {  "INVx1", 1},
      {  "INVx2", 1},
      {  "BUFx1", 1},
      {"NAND2x1", 2},
      {"NAND2x2", 2},
      {"NAND3x1", 3},
      { "AND2x1", 2},
      { "NOR2x1", 2},
      {  "OR2x1", 2},
      { "XOR2x1", 2},
      {"AOI21x1", 3},
      { "MUX2x1", 3}
  };
  size_t gates = 0, folded = 0;
  for (int round = 0; round < 1000; ++round) {
    SCOPED_TRACE(round);
    Design d(fold_library());
    // Three modules in a row. Each is there twice, and reads the inputs of the design, constants and what the one before made.
    const auto top = d.module("top", {"a", "b", "c", "d"}, {"o0", "o1", "o2", "o3", "o4", "o5"});
    const std::vector<hhds::Pin_class> ports{top->get_input_pin("a"), top->get_input_pin("b"), top->get_input_pin("c"), top->get_input_pin("d")};
    auto made = ports;
    std::vector<Graph> modules;
    for (int m = 0; m < 3; ++m) {
      const auto g = d.module(std::format("m{}", m), {"p", "q", "r", "s"}, {"x", "y", "z"});
      std::vector<hhds::Pin_class> signals{g->get_input_pin("p"), g->get_input_pin("q"), g->get_input_pin("r"), g->get_input_pin("s")};
      for (size_t n = 0; n < 3 + pick(6); ++n) {
        const auto& [type, inputs] = kinds[pick(kinds.size())];
        std::vector<hhds::Pin_class> from;
        for (unsigned i = 0; i < inputs; ++i) {
          from.push_back(pick(12) ? signals[pick(signals.size())] : d.constant(g, static_cast<int>(pick(2))));
        }
        auto out = inputs == 1   ? d.gate(g, type, std::format("g{}", n), {from[0]})
                   : inputs == 2 ? d.gate(g, type, std::format("g{}", n), {from[0], from[1]})
                                 : d.gate(g, type, std::format("g{}", n), {from[0], from[1], from[2]});
        if (pick(20) == 0) {
          out.get_master_node().attr(attrs::user_cell).set({});
        }
        signals.push_back(out);
      }
      for (const auto* out : {"x", "y", "z"}) {
        signals[signals.size() - 1 - pick(4)].connect_sink(g->get_output_pin(out));
      }
      modules.push_back(g);
      auto next = ports;
      const bool same = pick(2);  // both instances get the same constants
      std::array<size_t, 4> choice{};
      for (int i = 0; i < 2; ++i) {
        const auto node = d.instance(top, std::format("m{}", m), std::format("m{}_{}", m, i));
        for (size_t p = 0; p < 4; ++p) {
          if (i == 0 || !same) {
            choice[p] = pick(5);
          }
          const auto from = choice[p] < 2 ? d.constant(top, static_cast<int>(choice[p])) : made[pick(made.size())];
          from.connect_sink(node.create_sink_pin(std::array{"p", "q", "r", "s"}[p]));
        }
        for (const auto* out : {"x", "y", "z"}) {
          next.push_back(node.create_driver_pin(out));
        }
      }
      made = next;
    }
    for (int o = 0; o < 6; ++o) {
      made[ports.size() + static_cast<size_t>(o)].connect_sink(top->get_output_pin(std::format("o{}", o)));
    }
    const std::map<std::string, uint64_t> inputs{
        {"a", rng()},
        {"b", rng()},
        {"c", rng()},
        {"d", rng()}
    };
    const auto before = outputs(d, top, inputs);
    const auto done = d.sweep(top);
    gates += done.gates;
    folded += done.folded;
    ASSERT_EQ(outputs(d, top, inputs), before);
    const auto again = d.sweep(top);
    EXPECT_EQ(again.gates + again.folded, 0u) << "one step finds everything";
  }
  EXPECT_GT(gates, 2000u);
  EXPECT_GT(folded, 1000u);
}
}  // namespace
