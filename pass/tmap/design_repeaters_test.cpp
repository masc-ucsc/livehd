// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_repeaters.hpp"

#include <format>
#include <map>
#include <string>

#include "cell.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/timing/bind_graph.hpp"
#include "pass/timing/engine.hpp"
#include "test_library.hpp"

namespace {
using namespace livehd;
namespace gu = livehd::graph_util;
namespace fast = timing::fast;
using Graph = std::shared_ptr<hhds::Graph>;

// Three strengths of a buffer, and a memory with a bus on each side.
std::string library_text() {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("BUFx2", 4, 2, {"A"}, {20}, 2, "A") + tmap::test::timed_cell("BUFx4", 8, 4, {"A"}, {20}, 1, "A") + R"(
    type(bus4) { base_type : array; data_type : bit; bit_width : 4; bit_from : 3; bit_to : 0; downto : true; }
    cell(Bank) { area : 20; memory() { type : ram; address_width : 2; word_width : 4; }
      pin(CLK) { direction : input; clock : true; }
      bus(D) { bus_type : bus4; direction : input; capacitance : 1;
        timing() { related_pin : CLK; timing_type : setup_rising;
          rise_constraint(scalar) { values("50"); } fall_constraint(scalar) { values("50"); } } }
      bus(Q) { bus_type : bus4; direction : output;
        timing() { related_pin : CLK; timing_type : rising_edge;
          cell_rise(t) { values("100, 100", "100, 100"); } cell_fall(t) { values("100, 100", "100, 100"); }
          rise_transition(t) { values("5, 5", "5, 5"); } fall_transition(t) { values("5, 5", "5, 5"); } } }
    }
  )");
  return text;
}

struct Design {
  hhds::GraphLibrary library;
  tmap::Match_library cells;
  timing::fast::Report_inputs inputs;
  Graph top;

  // A memory of `side` um on each side takes nearly all of the area. The pin of a net can be anywhere on it.
  explicit Design(double side, double period = 1) : cells(tmap::test::timed_library_of(library_text())) {
    inputs.liberty_text = library_text();
    inputs.sdc_text = std::format(
        "create_clock -name v -period {} [get_ports clk]\nset_input_delay 0 -clock v [get_ports d]\nset_output_delay 0 -clock v [all_outputs]\n", period);
    inputs.time_unit_ps = 1;
    inputs.wire.cap_ff_um = .1;
    inputs.wire.res_ohm_um = 100;
    inputs.wire.reference_area_um2 = inputs.wire.reference_liberty_area = 1;
    inputs.wire.color = true;
    inputs.wire.macros.insert("Bank");
    for (uint32_t id = 0; id < cells.size(); ++id) {
      inputs.wire.master_area_um2[cells.gate(id).name] = cells.gate(id).area;
    }
    inputs.wire.master_area_um2["Bank"] = side * side;

    auto bank = library.create_io("Bank");
    bank->add_input("CLK", 1);
    bank->add_input("D", 2);
    bank->set_bits("D", 4);
    bank->add_output("Q", 3);
    bank->set_bits("Q", 4);
    auto io = library.create_io("top");
    io->add_input("clk", 1);
    io->add_input("d", 2);
    io->set_bits("d", 4);
    io->add_output("y", 3);
    io->set_bits("y", 4);
    io->add_output("z", 4);
    top = io->create_graph();
    top->get_input_pin("clk").connect_sink(memory("bank").create_sink_pin("CLK"));
  }
  hhds::Node_class memory(const std::string& name) {
    auto node = gu::create_typed_node(*top, Ntype_op::Sub);
    node.set_subnode(library.find_io("Bank"));
    node.attr(hhds::attrs::name).set(name);
    return node;
  }
  hhds::Node_class instance(const std::string& name) {
    for (auto node : top->body().nodes()) {
      if (gu::has_name(node) && gu::node_name_of(node) == name) {
        return node;
      }
    }
    throw std::runtime_error("no " + name);
  }
  hhds::Pin_class gate(const std::string& type, const std::string& name, std::initializer_list<hhds::Pin_class> from) {
    for (uint32_t id = 0; id < cells.size(); ++id) {
      if (cells.gate(id).name != type) {
        continue;
      }
      auto decl = synth::declare_cell(library, cells.cells().type(id));
      auto node = gu::create_typed_node(*top, Ntype_op::Sub);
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
  hhds::Pin_class bit(const hhds::Pin_class& bus, int index) {
    auto value = gu::create_get_mask(*top, bus, index, index + 1).create_driver_pin(0);
    gu::set_ubits(value, 1);
    return value;
  }
  // d -> the memory, with bit 2 through a gate. The memory -> y, with bit 1 through two gates and bit 3 to the gate of z too.
  void connect() {
    auto bank = instance("bank");
    const auto d = top->get_input_pin("d");
    auto word = gu::create_typed_node(*top, Ntype_op::Concat);
    const auto put = [&](hhds::Port_id lane, const hhds::Pin_class& value, int width) {
      value.connect_sink(gu::setup_sink_pid(word, 2 * lane));
      gu::create_const(*top, *Dlop::create_integer(width)).connect_sink(gu::setup_sink_pid(word, 2 * lane + 1));
    };
    put(0, bit(d, 3), 1);
    put(1, gate("INVx1", "in", {bit(d, 2)}), 1);
    auto low = gu::create_get_mask(*top, d, 0, 2).create_driver_pin(0);
    gu::set_ubits(low, 2);
    put(2, low, 2);
    auto bus = word.create_driver_pin(0);
    gu::set_ubits(bus, 4);
    bus.connect_sink(bank.create_sink_pin("D"));

    const auto q = bank.create_driver_pin("Q");
    gu::set_ubits(q, 4);
    q.connect_sink(top->get_output_pin("y"));
    gate("NAND2x1", "out", {gate("INVx1", "first", {bit(q, 1)}), bit(q, 3)}).connect_sink(top->get_output_pin("z"));
  }
  tmap::Repeater_stats repeat(const tmap::Repeater_options& options = {}) { return tmap::add_repeaters(library, "top", inputs, cells, options); }
};

// What drives every pin that is not a repeater, through the repeaters. The metal in front of each such pin, and the buffers there.
struct Nets {
  std::map<std::string, std::string> source;
  std::map<std::string, double> way;
  std::map<std::string, unsigned> buffers;
  double wns = 0, metal = 0;

  explicit Nets(Design& d) {
    fast::Synth_timing timing(*d.top, d.inputs);
    const auto& bound = timing.bound();
    const auto& netlist = *bound.netlist;
    wns = timing.engine().wns();
    fast::Star_estimate star(netlist, d.inputs.wire, bound.cell_context);
    std::map<uint32_t, std::string> ports;
    for (const auto& port : netlist.ports()) {
      ports[port.cell] = port.name;
    }
    const auto name = [&](uint32_t pin) {
      const auto cell = netlist.cell_of(pin);
      return ports.contains(cell) ? "port " + ports.at(cell) : std::format("{}:{}", bound.name(cell), netlist.pin_type(pin).name);
    };
    for (uint32_t net = 0; net < netlist.nets(); ++net) {
      const auto sinks = netlist.sinks_of(net);
      const auto driver = netlist.driver_of(net);
      const auto wires = star.metal(netlist, driver, sinks);
      metal += wires.total();
      for (const auto sink : sinks) {
        if (netlist.wire_span(netlist.cell_of(sink)).repeater) {
          continue;
        }
        const auto end = name(sink);
        auto from = driver;
        double um = star.way(netlist, wires, sink);
        unsigned count = 0;
        while (netlist.wire_span(netlist.cell_of(from)).repeater) {
          const auto in = netlist.pin(netlist.cell_of(from), "A");
          const auto before = netlist.net_of(in);
          from = netlist.driver_of(before);
          um += star.way(netlist, star.metal(netlist, from, netlist.sinks_of(before)), in);
          ++count;
        }
        source[end] = name(from);
        way[end] = um;
        buffers[end] = count;
      }
    }
  }
};

TEST(Repeaters, CutTheWiresOfAMacroAndOfThePorts) {
  Design d(1600);
  d.connect();
  const Nets before(d);
  EXPECT_EQ(before.source.at("bank:D[2]"), "in:Y");
  EXPECT_EQ(before.source.at("port y[1]"), "bank:Q[1]");
  EXPECT_GT(before.way.at("bank:D[0]"), 400);
  const auto added = d.repeat();
  EXPECT_GE(added.wires, 8u);
  EXPECT_GT(added.longest, 2u);
  const Nets after(d);
  EXPECT_EQ(after.source, before.source);
  EXPECT_GT(after.wns, .3 * before.wns);
  uint32_t buffers = 0;
  for (const auto& [end, um] : before.way) {
    if (end.ends_with("CLK")) {
      EXPECT_EQ(after.buffers.at(end), 0u);  // the clock is not a wire of this step
    }
    // The wire is as long as it was. The readers around a buffer are a few um from it.
    EXPECT_NEAR(after.way.at(end), um, .02 * um + 5) << end;
    buffers += after.buffers.at(end);
  }
  EXPECT_GE(buffers, added.buffers);  // a chain in front of several readers counts for each of them
  // Only a pin with readers in different places has more metal: a wire to each place.
  EXPECT_GE(after.metal, .98 * before.metal);
  EXPECT_LE(after.metal, 1.2 * before.metal);

  // They stay as they are.
  const auto again = d.repeat();
  EXPECT_EQ(again.wires, 0u);
  EXPECT_EQ(again.buffers, 0u);
  EXPECT_FLOAT_EQ(Nets(d).wns, after.wns);
}

TEST(Repeaters, AShortWireNeedsNone) {
  Design d(20);
  d.connect();
  EXPECT_EQ(d.repeat().buffers, 0u);
}

TEST(Repeaters, APathWithTimeToSpareGetsThemOnlyForALimit) {
  Design slow(1600, 100000);
  slow.connect();
  ASSERT_GT(Nets(slow).wns, 0);
  EXPECT_EQ(slow.repeat().buffers, 0u);

  // The gate in front of the memory may not drive that much metal.
  Design limited(1600, 100000);
  const std::string cell = "cell(INVx1)";
  auto& text = limited.inputs.liberty_text;
  const auto output = text.find("direction : output;", text.find(cell));
  text.insert(output, "max_capacitance : 30; ");
  limited.connect();
  const auto added = limited.repeat();
  EXPECT_GT(added.buffers, 0u);
  const Nets after(limited);
  EXPECT_GT(after.buffers.at("bank:D[2]"), 0u);
  EXPECT_EQ(after.buffers.at("bank:D[0]"), 0u);
  EXPECT_GT(after.wns, 0);
}

TEST(Repeaters, ASignedWordKeepsItsSign) {
  Design d(1600);
  auto bank = d.instance("bank");
  d.top->get_input_pin("d").connect_sink(bank.create_sink_pin("D"));
  const auto q = bank.create_driver_pin("Q");
  gu::set_sbits(q, 4);
  const auto sign = d.bit(q, 3);
  d.gate("NAND2x1", "out", {d.gate("NAND2x1", "first", {d.bit(q, 0), d.bit(q, 1)}), d.gate("NAND2x1", "second", {d.bit(q, 2), sign})})
      .connect_sink(d.top->get_output_pin("z"));
  const Nets before(d);
  EXPECT_GT(d.repeat().buffers, 0u);
  const Nets after(d);
  EXPECT_EQ(after.source, before.source);
  EXPECT_GT(after.buffers.at("second:B"), 0u);
  const auto word = gu::get_driver_of_sink_name(sign.get_master_node(), "a");
  EXPECT_EQ(gu::type_op_of(word.get_master_node()), Ntype_op::Sext);
  EXPECT_FALSE(gu::is_unsign(word));
}

TEST(Repeaters, NeedAWireEstimateAndABuffer) {
  Design d(1600);
  d.connect();
  auto placed = d.inputs;
  placed.wire.places = std::make_shared<const physical::Places>();
  EXPECT_EQ(tmap::add_repeaters(d.library, "top", placed, d.cells).buffers, 0u);
  auto ideal = d.inputs;
  ideal.wire.res_ohm_um = 0;
  EXPECT_EQ(tmap::add_repeaters(d.library, "top", ideal, d.cells).buffers, 0u);
  auto text = tmap::test::sized_library();
  text.erase(text.find("  cell(BUFx1)"), text.find("  cell(NAND2x1)") - text.find("  cell(BUFx1)"));
  const auto bare = tmap::test::timed_library_of(text);
  EXPECT_EQ(tmap::add_repeaters(d.library, "top", d.inputs, bare).buffers, 0u);
  EXPECT_THROW(tmap::add_repeaters(d.library, "other", d.inputs, d.cells), std::runtime_error);
}
}  // namespace
