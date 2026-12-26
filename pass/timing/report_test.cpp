// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "report.hpp"

#include <cmath>
#include <memory>
#include <vector>

#include "gtest/gtest.h"
#include "test_library.hpp"

using namespace livehd::timing::fast;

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
