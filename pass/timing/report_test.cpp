// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "report.hpp"

#include <cmath>
#include <format>
#include <memory>
#include <vector>

#include "cell.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "test_library.hpp"

using namespace livehd::timing::fast;

TEST(TimingReport, APortOnlyRemapKeepsAnExistingPortTarget) {
  hhds::GraphLibrary graphs;
  auto io = graphs.create_io("top");
  io->add_input("clk", 1);
  io->add_input("in", 2);
  io->add_output("out", 3);
  auto ff = graphs.create_io("FF");
  ff->add_input("CLK", 1);
  ff->add_input("D", 2);
  ff->add_output("Q", 3);
  const auto g = io->create_graph();
  auto node = livehd::graph_util::create_typed_node(*g, Ntype_op::Sub);
  node.set_subnode(ff);
  node.set_name("a");
  g->get_input_pin("clk").connect_sink(node.create_sink_pin("CLK"));
  g->get_input_pin("in").connect_sink(node.create_sink_pin("D"));
  node.create_driver_pin("Q").connect_sink(g->get_output_pin("out"));
  Report_inputs inputs;
  inputs.liberty_text = test::library_text(1);
  inputs.sdc_text = "create_clock -period 100 [get_ports clk]\nset_input_delay 188 -clock clk [get_ports in]\nset_output_delay 0 -clock clk [get_ports out]\n";
  inputs.setup_periods["clk"] = 720;
  Synth_timing timer(*g, inputs);
  const auto ordinary = timer.clock_reach().at("clk");
  EXPECT_EQ(ordinary.paths.registers, 0);
  EXPECT_FLOAT_EQ(ordinary.paths.ports, 200);
  EXPECT_TRUE(ordinary.port_key.empty());
  const auto key = port_period_key("clk", timer.engine().constraints().clocks);
  inputs.setup_periods[key] = 270;
  timer.rebind(*g, inputs);
  const auto remapped = timer.clock_reach().at("clk");
  ASSERT_EQ(remapped.port_key, key);
  EXPECT_FLOAT_EQ(timer.engine().report().wns_ps, 70);
  inputs.setup_periods[remapped.port_key] = 180;
  timer.rebind(*g, inputs);
  EXPECT_FLOAT_EQ(timer.engine().report().wns_ps, -20);
}

TEST(TimingReport, AShorterPathGroupCanBorrowAtItsOwnClockPeriod) {
  Report_inputs inputs;
  inputs.liberty_text = test::library_text(1);
  inputs.liberty_text.insert(inputs.liberty_text.rfind('}'), R"(
cell(LOW) {
  latch(IQ,IQN) { enable : "!G"; data_in : "D"; }
  pin(G) { direction : input; }
  pin(D) { direction : input;
    timing() { related_pin : G; timing_type : setup_rising;
      rise_constraint(scalar) { values("2"); } fall_constraint(scalar) { values("2"); } } }
  pin(Q) { direction : output; function : "IQ";
    timing() { related_pin : D; timing_type : combinational; timing_sense : positive_unate;
      cell_rise(scalar) { values("8"); } cell_fall(scalar) { values("8"); } }
    timing() { related_pin : G; timing_type : falling_edge; timing_sense : positive_unate;
      cell_rise(scalar) { values("5"); } cell_fall(scalar) { values("5"); } } }
}
)");
  for (bool to_port : {false, true}) {
    hhds::GraphLibrary graphs;
    auto io = graphs.create_io("top");
    io->add_input("clk", 1);
    io->add_input("in", 2);
    io->add_output("out", 3);
    const auto g = io->create_graph();
    const auto ff = graphs.create_io("FF"), low = graphs.create_io("LOW");
    for (const auto& cell : {ff, low}) {
      cell->add_input(cell == ff ? "CLK" : "G", 1);
      cell->add_input("D", 2);
      cell->add_output("Q", 3);
    }
    const auto instance = [&](const auto& cell, const char* name) {
      auto node = livehd::graph_util::create_typed_node(*g, Ntype_op::Sub);
      node.set_subnode(cell);
      node.set_name(name);
      g->get_input_pin("clk").connect_sink(node.create_sink_pin(cell == ff ? "CLK" : "G"));
      return node;
    };
    const auto a = instance(ff, "a"), b = instance(ff, "b"), latch = instance(low, "latch");
    g->get_input_pin("in").connect_sink(a.create_sink_pin("D"));
    const auto launch = a.create_driver_pin("Q"), through = latch.create_driver_pin("Q");
    launch.connect_sink(latch.create_sink_pin("D"));
    (to_port ? launch : through).connect_sink(b.create_sink_pin("D"));
    (to_port ? through : b.create_driver_pin("Q")).connect_sink(g->get_output_pin("out"));
    inputs.sdc_text = std::format("create_clock -period 100 [get_ports clk]\nset_output_delay {} -clock clk [get_ports out]\n", to_port ? 0 : 60);
    Synth_timing timer(*g, inputs);
    const auto reach = timer.clock_reach().at("clk");
    // The latch opens halfway through the cycle. Q is max(5, 40 + 8 - T/2).
    // Capturing it needs 48 ps at the port, or 60 ps with 12 ps of FF setup.
    EXPECT_NEAR(reach.paths.ports, to_port ? 48 : 100, .2);
    EXPECT_NEAR(reach.paths.registers, to_port ? 52 : 60, .2);
    EXPECT_NEAR(reach.shortest_ps, to_port ? 52 : 100, .2);
    EXPECT_FLOAT_EQ(timer.engine().constraints().clocks.front().period_ps, 100);
  }
}

namespace {
using livehd::physical::color_wire_length;
using livehd::physical::near_wire_length;
using livehd::physical::Net_reach;

// An inverter with `readers` more behind it, and `others` that are not connected.
struct Star {
  Netlist netlist;
  std::vector<uint32_t> context, sinks;
  uint32_t driver;

  Star(const Cell_types& types, unsigned readers, unsigned others, uint32_t other_color) : netlist(types) {
    const auto inv = types.find("INV");
    driver = netlist.pin(netlist.add_cell(inv), "Y");
    for (unsigned i = 0; i < readers; ++i) {
      sinks.push_back(netlist.pin(netlist.add_cell(inv), "A"));
      netlist.connect(driver, sinks.back());
    }
    context.assign(1 + readers, 0);
    for (unsigned i = 0; i < others; ++i) {
      netlist.add_cell(inv);
      context.push_back(other_color);
    }
    netlist.finalize();
  }
  double length(const livehd::physical::Unplaced_wire& wire) { return Star_estimate(netlist, wire, context).length(netlist, driver, sinks); }
};
}  // namespace

TEST(StarEstimate, OnlyTheReadersOfAWideNetAreSpreadOverTheColor) {
  const auto library = livehd::liberty::timing::parse(test::library_text(1));
  const std::vector<const livehd::liberty::timing::Library*> corner{&library};
  const auto types = Cell_types::build(corner, std::vector<std::string>{"c"});
  livehd::physical::Unplaced_wire wire;
  wire.cap_ff_um = wire.res_ohm_um = 1;
  wire.reference_area_um2 = 3;
  wire.reference_liberty_area = 3;
  const double packed = Star(types, 1, 398, 0).length(wire);
  EXPECT_DOUBLE_EQ(Star(types, 1, 1598, 0).length(wire), packed);

  wire.color = true;
  // One reader is a few cells away, whatever the size of the color. It is farther with fewer cells per area.
  EXPECT_DOUBLE_EQ(Star(types, 1, 398, 0).length(wire), 2.6 * std::sqrt(3));
  EXPECT_DOUBLE_EQ(Star(types, 1, 1598, 0).length(wire), 2.6 * std::sqrt(3));
  wire.utilization = .25;
  EXPECT_DOUBLE_EQ(Star(types, 1, 398, 0).length(wire), 2 * 2.6 * std::sqrt(3));
  wire.utilization = 1;
  // For twenty, four times the area doubles what is not next to the driver. Another color does not count.
  const double near = near_wire_length(20, 3, 1), spread = Star(types, 20, 1579, 0).length(wire) - near;
  EXPECT_NEAR(spread, .045 * 20 * std::sqrt(1600 * 3), 1e-9);
  EXPECT_NEAR(Star(types, 20, 6379, 0).length(wire) - near, 2 * spread, 1e-9);
  EXPECT_DOUBLE_EQ(Star(types, 20, 1579, 1).length(wire), color_wire_length(20, 21 * 3, 3, 1, Net_reach::color));

  // Two replacement cells can form a net with no original pins. Reusing the same indices after rollback
  // must switch colors too, and a crossing net counts each color once.
  Star trial(types, 1, 400, 1);
  auto& nl = trial.netlist;
  Star_estimate star(nl, wire, trial.context);
  const auto mark = nl.edit_mark();
  const auto replacement = [&](uint32_t from, uint32_t to) {
    const auto a = nl.append_cell(types.find("INV")), b = nl.append_cell(types.find("INV"));
    star.inherit_color(a, from);
    star.inherit_color(b, to);
    const auto length = star.length(nl, nl.pin(a, "Y"), std::vector{nl.pin(b, "A")});
    nl.edit_rollback(mark);
    return length;
  };
  EXPECT_DOUBLE_EQ(replacement(2, 3), near_wire_length(1, 3, 1));
  EXPECT_DOUBLE_EQ(replacement(0, 1), color_wire_length(1, 2 * 3, 3, 1, Net_reach::color));  // a color of two cells
  EXPECT_DOUBLE_EQ(replacement(0, 2), color_wire_length(1, 402 * 3, 3, 1, Net_reach::colors));

  // Rebinding the same hierarchy keeps the original color areas, even after the estimator goes away.
  Star baseline(types, 20, 1579, 0);
  wire.regions = Star_estimate(baseline.netlist, wire, baseline.context).regions();
  EXPECT_DOUBLE_EQ(Star(types, 20, 6379, 0).length(wire), near + spread);
  // A new color has no baseline. Measure the new hierarchy instead of indexing the old one.
  EXPECT_DOUBLE_EQ(Star(types, 20, 6379, 1).length(wire), color_wire_length(20, 21 * 3, 3, 1, Net_reach::color));
}

TEST(StarEstimate, ANetReachesOverItsColorsOrTheDesignAtAPort) {
  const auto library = livehd::liberty::timing::parse(test::library_text(1));
  const std::vector<const livehd::liberty::timing::Library*> corner{&library};
  const auto types = Cell_types::build(corner, std::vector<std::string>{"c"});
  livehd::physical::Unplaced_wire wire;
  wire.cap_ff_um = 2;
  wire.res_ohm_um = 5;
  wire.reference_area_um2 = wire.reference_liberty_area = 3;
  wire.color = true;

  // Color 0 has 100 cells, color 1 has 900, and the port drives four cells of color 0.
  const auto inv = types.find("INV");
  Netlist nl(types);
  std::vector<uint32_t> context, sinks, inside, across;
  for (unsigned i = 0; i < 1000; ++i) {
    nl.add_cell(inv);
    context.push_back(i >= 100);
  }
  const auto port = nl.pin(nl.add_cell(Cell_types::input_port_type), 0U);
  const auto connect = [&](uint32_t driver, unsigned first, unsigned count, std::vector<uint32_t>& readers) {
    for (unsigned i = first; i < first + count; ++i) {
      readers.push_back(nl.pin(i, "A"));
      nl.connect(driver, readers.back());
    }
  };
  const auto inner = nl.pin(0, "Y"), crossing = nl.pin(1, "Y");
  connect(port, 1, 4, sinks);
  connect(inner, 5, 20, inside);
  connect(crossing, 95, 10, across);
  nl.finalize();
  Star_estimate star(nl, wire, context);
  EXPECT_DOUBLE_EQ(star.length(nl, inner, inside), color_wire_length(20, 100 * 3, 3, 1, Net_reach::color));
  EXPECT_DOUBLE_EQ(star.length(nl, crossing, across), color_wire_length(10, 1000 * 3, 3, 1, Net_reach::colors));
  const double length = star.length(nl, port, sinks);
  EXPECT_DOUBLE_EQ(length, color_wire_length(4, 1000 * 3, 3, 1, Net_reach::port));

  // A macro stretches the net of a port, not the one between cells.
  wire.macros.insert("XOR2");
  Netlist with(types);
  for (unsigned i = 0; i < 100; ++i) {
    with.add_cell(inv);
  }
  with.add_cell(types.find("XOR2"));
  const auto in = with.pin(with.add_cell(Cell_types::input_port_type), 0U);
  with.connect(in, with.pin(1, "A"));
  with.finalize();
  wire.master_area_um2 = {{"INV", 3}, {"XOR2", 5000}};
  Star_estimate around(with, wire);
  EXPECT_DOUBLE_EQ(around.length(with, with.pin(0, "Y"), std::vector{with.pin(2, "A")}), near_wire_length(1, 3, 1));
  EXPECT_DOUBLE_EQ(around.length(with, in, std::vector{with.pin(1, "A")}), color_wire_length(1, 100 * 3 + 5000, 3, 1, Net_reach::port));

  // The driver sees all of the metal. The way to each reader is one of sqrt(n) that make up the net.
  std::vector<float> cap(1), resistance(4);
  star.net(nl, port, sinks, cap, resistance);
  EXPECT_FLOAT_EQ(cap[0], 2 * length);
  for (const auto r : resistance) {
    EXPECT_FLOAT_EQ(r, .001 * 5 * length / 2);
  }

  // The same for the total length of packed wires.
  wire.color = false;
  wire.fanout_um[4] = length;
  Star_estimate packed(nl, wire, context);
  packed.net(nl, port, sinks, cap, resistance);
  EXPECT_FLOAT_EQ(cap[0], 2 * length);
  EXPECT_FLOAT_EQ(resistance[0], .001 * 5 * length / 2);
}

// The repeaters of a long wire say how much of it is theirs. The rest of their nets is estimated like any other.
TEST(StarEstimate, ARepeatedWireIsAsLongAsItsSpans) {
  const auto library = livehd::liberty::timing::parse(test::library_text(1));
  const std::vector<const livehd::liberty::timing::Library*> corner{&library};
  const auto types = Cell_types::build(corner, std::vector<std::string>{"c"});
  livehd::physical::Unplaced_wire wire;
  wire.cap_ff_um = 2;
  wire.res_ohm_um = 5;
  wire.reference_area_um2 = wire.reference_liberty_area = 3;
  wire.color = true;
  wire.macros.insert("XOR2");
  wire.master_area_um2 = {
      { "INV",    3},
      { "BUF",    3},
      {"XOR2", 5000}
  };

  // gate -> (another gate, a repeater 40 um away) -> a repeater 30 um on -> 20 um -> the macro
  Netlist nl(types);
  const auto gate = nl.add_cell(types.find("INV")), other = nl.add_cell(types.find("INV"));
  const auto one = nl.add_cell(types.find("BUF")), two = nl.add_cell(types.find("BUF")), macro = nl.add_cell(types.find("XOR2"));
  const auto next_to = nl.add_cell(types.find("BUF"));
  const auto link = [&](uint32_t from, uint32_t to) { nl.connect(nl.pin(from, "Y"), nl.pin(to, "A")); };
  link(gate, other);
  link(gate, one);
  link(one, two);
  link(two, macro);
  link(macro, next_to);
  EXPECT_FALSE(nl.has_wire_spans());
  nl.set_wire_span(one, {40, 0, true});
  nl.set_wire_span(two, {30, 20, true});
  nl.finalize();
  EXPECT_FALSE(nl.wire_span(gate).repeater);
  EXPECT_FALSE(nl.wire_span(macro).repeater);
  EXPECT_TRUE(nl.wire_span(two).repeater);

  Star_estimate star(nl, wire);
  const auto a = [&](uint32_t cell) { return nl.pin(cell, "A"); };
  const auto y = [&](uint32_t cell) { return nl.pin(cell, "Y"); };
  EXPECT_TRUE(star.far(nl, a(macro)));
  EXPECT_FALSE(star.far(nl, a(two)));
  const double between = color_wire_length(1, 5 * 3, 3, 1, Net_reach::color);  // two of the five cells
  const auto lengths = [&](uint32_t driver, const std::vector<uint32_t>& sinks) {
    const auto metal = star.metal(nl, driver, sinks);
    std::vector<double> result{metal.total()};
    for (const auto sink : sinks) {
      result.push_back(star.way(nl, metal, sink));
    }
    return result;
  };
  EXPECT_EQ(lengths(y(gate), {a(other), a(one)}), (std::vector<double>{between + 40, between, 40}));
  EXPECT_EQ(lengths(y(one), {a(two)}), (std::vector<double>{30, 30}));
  EXPECT_EQ(lengths(y(two), {a(macro)}), (std::vector<double>{20, 20}));  // not the size of the macro on top
  EXPECT_GT(lengths(y(macro), {a(next_to)})[0], 40);                      // that is what a pin of the macro has without repeaters
  nl.set_wire_span(two, {30, 0, true});
  EXPECT_EQ(lengths(y(two), {a(macro)}), (std::vector<double>{0, 0}));  // the last one can be right at the macro

  // The timer has the metal of the net, and the resistance of each way.
  std::vector<float> cap(1), resistance(2);
  star.net(nl, y(gate), std::vector{a(other), a(one)}, cap, resistance);
  EXPECT_FLOAT_EQ(cap[0], 2 * (between + 40));
  EXPECT_FLOAT_EQ(resistance[0], .001 * 5 * between);
  EXPECT_FLOAT_EQ(resistance[1], .001 * 5 * 40);

  // With places the wire is as long as there.
  const std::vector<livehd::physical::Place> places{
      {0, 0},
      {1, 1},
      {3, 4},
      {5, 6},
      {7, 8},
      {9, 9}
  };
  Star_estimate placed(nl, wire, {}, places);
  EXPECT_DOUBLE_EQ(placed.length(nl, y(one), std::vector{a(two)}), 2 + 2);
}

// An extracted technology adds the vias of a way, those of each further branching level, and the metal at the pins.
TEST(StarEstimate, ACalibratedWireCountsViasAndPinAccess) {
  const auto library = livehd::liberty::timing::parse(test::library_text(1));
  const std::vector<const livehd::liberty::timing::Library*> corner{&library};
  const auto types = Cell_types::build(corner, std::vector<std::string>{"c"});
  livehd::physical::Unplaced_wire wire;
  wire.cap_ff_um = 2;
  wire.res_ohm_um = 5;
  wire.reference_area_um2 = wire.reference_liberty_area = 3;
  Star net(types, 4, 0, 0);
  const double plain = net.length(wire);
  wire.way_ohm = 30;
  wire.turn_ohm = 10;
  wire.access_um = .5;
  wire.turn_length = .25;
  const double length = net.length(wire);
  EXPECT_DOUBLE_EQ(length, plain * 1.25 + 2 * .5);  // two ways, with one branching level after the first
  std::vector<float> cap(1), resistance(4);
  Star_estimate(net.netlist, wire, net.context).net(net.netlist, net.driver, net.sinks, cap, resistance);
  EXPECT_FLOAT_EQ(cap[0], 2 * length);
  EXPECT_FLOAT_EQ(resistance[0], .001 * (5 * length / 2 + 30 + 10));
}

// With places every reader has the resistance of its own way, and the net the length of a tree over them.
TEST(StarEstimate, APlacedNetIsAsLongAsThere) {
  const auto library = livehd::liberty::timing::parse(test::library_text(1));
  const std::vector<const livehd::liberty::timing::Library*> corner{&library};
  const auto types = Cell_types::build(corner, std::vector<std::string>{"c"});
  livehd::physical::Unplaced_wire wire;
  wire.cap_ff_um = 2;
  wire.res_ohm_um = 5;
  wire.reference_area_um2 = wire.reference_liberty_area = 3;
  wire.color = true;
  Star net(types, 2, 0, 0);
  const std::vector<livehd::physical::Place> places{
      {0,  0},
      {3,  4},
      {9, -1}
  };
  Star_estimate star(net.netlist, wire, net.context, places);
  EXPECT_DOUBLE_EQ(star.length(net.netlist, net.driver, net.sinks), 9 + 5);
  std::vector<float> cap(1), resistance(2);
  star.net(net.netlist, net.driver, net.sinks, cap, resistance);
  EXPECT_FLOAT_EQ(cap[0], 2 * 14);
  EXPECT_FLOAT_EQ(resistance[0], .001 * 5 * 7);
  EXPECT_FLOAT_EQ(resistance[1], .001 * 5 * 10);
  // A replacement is where the original was.
  const auto extra = net.netlist.append_cell(types.find("INV"));
  star.inherit_color(extra, 2);
  EXPECT_DOUBLE_EQ(star.length(net.netlist, net.driver, std::vector{net.sinks[0], net.netlist.pin(extra, "A")}), 9 + 5);
}

// A sizing trial has to see what the next full evaluation will: a larger pin slows the wire down for all readers, and most for itself.
TEST(StarEstimate, AResizedLoadIsTimedAsItsNewEstimate) {
  const auto library = livehd::liberty::timing::parse(test::library_text(1));
  const std::vector<const livehd::liberty::timing::Library*> corner{&library};
  const auto types = Cell_types::build(corner, std::vector<std::string>{"c"});
  const auto small = types.find("INV"), large = types.find("INV2");
  for (const bool color : {false, true}) {
    livehd::physical::Unplaced_wire wire;
    wire.cap_ff_um = .5;
    wire.res_ohm_um = 400;
    wire.reference_area_um2 = wire.reference_liberty_area = 3;
    wire.fanout_um = {{1, 1}, {4, 2}};  // whatever the size of the cells
    wire.color = color;

    Netlist nl(types);
    nl.add_input_port("clk");
    const auto in = nl.add_input_port("in"), root = nl.add_cell(small);
    nl.connect(nl.pin(in, 0U), nl.pin(root, "A"));
    std::vector<uint32_t> loads;
    for (unsigned i = 0; i < 4; ++i) {
      loads.push_back(nl.add_cell(small));
      nl.connect(nl.pin(root, "Y"), nl.pin(loads.back(), "A"));
    }
    nl.finalize();
    wire.regions = Star_estimate(nl, wire).regions();
    Constraints constraints;
    constraints.clocks.push_back({"clk", "clk", 1000, 0, 0});
    const auto timed = [&](Netlist& netlist) {
      auto engine = std::make_unique<Engine>(netlist, constraints);
      engine->set_wire(star_wire(netlist, wire));
      engine->evaluate();
      return engine;
    };
    const auto arrivals = [&](const Engine& engine) {
      std::vector<float> out;
      for (uint32_t pin = 0; pin < nl.pins(); ++pin) {
        out.push_back(engine.arrival(pin, 0, 0));
        out.push_back(engine.arrival(pin, 0, 1));
      }
      return out;
    };

    auto engine = timed(nl);
    const auto wire_part = [&](uint32_t load) { return engine->arrival(nl.pin(load, "A"), 0, 0) - engine->arrival(nl.pin(root, "Y"), 0, 0); };
    const auto before = arrivals(*engine);
    const auto small_part = wire_part(loads[0]);
    EXPECT_EQ(wire_part(loads[1]), small_part);
    const auto mark = engine->mark();
    engine->resize_cell(loads[1], large);
    (void)engine->wns();  // settles the edit
    const auto edited = arrivals(*engine);
    EXPECT_GT(wire_part(loads[0]), 1.02F * small_part);
    EXPECT_GT(wire_part(loads[1]), wire_part(loads[0]));

    auto copy = nl;
    const auto fresh = arrivals(*timed(copy));
    for (size_t i = 0; i < fresh.size(); ++i) {
      if (std::isfinite(fresh[i]) || std::isfinite(edited[i])) {
        EXPECT_NEAR(edited[i], fresh[i], 1e-3) << "pin " << i / 2 << " color " << color;
      }
    }
    engine->rollback(mark);
    EXPECT_EQ(arrivals(*engine), before);
  }
}
