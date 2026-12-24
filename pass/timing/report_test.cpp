// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "report.hpp"

#include <cmath>
#include <vector>

#include "gtest/gtest.h"
#include "test_library.hpp"

using namespace livehd::timing::fast;

namespace {
// Two inverters in a row, and `others` unconnected ones.
struct Chain {
  Netlist netlist;
  std::vector<uint32_t> context;
  uint32_t driver, sink;

  Chain(const Cell_types& types, unsigned others, uint32_t other_color) : netlist(types) {
    const auto inv = types.find("INV");
    const auto a = netlist.add_cell(inv), b = netlist.add_cell(inv);
    driver = netlist.pin(a, "Y");
    sink = netlist.pin(b, "A");
    netlist.connect(driver, sink);
    context.assign(2, 0);
    for (unsigned i = 0; i < others; ++i) {
      netlist.add_cell(inv);
      context.push_back(other_color);
    }
    netlist.finalize();
  }
  double length(const livehd::physical::Unplaced_wire& wire) {
    return Star_estimate(netlist, wire, context).length(netlist, driver, std::vector{sink});
  }
};
}  // namespace

TEST(StarEstimate, TheNetsOfAColorStretchWithItsArea) {
  const auto library = livehd::liberty::timing::parse(test::library_text(1));
  const std::vector<const livehd::liberty::timing::Library*> corner{&library};
  const auto types = Cell_types::build(corner, std::vector<std::string>{"c"});
  livehd::physical::Unplaced_wire wire;
  wire.cap_ff_um = wire.res_ohm_um = 1;
  wire.reference_area_um2 = 3;
  wire.reference_liberty_area = 3;
  const double packed = Chain(types, 398, 0).length(wire);
  EXPECT_DOUBLE_EQ(Chain(types, 1598, 0).length(wire), packed);

  wire.color = true;
  const double color = Chain(types, 398, 0).length(wire);
  EXPECT_DOUBLE_EQ(color, .158 * std::sqrt(400 * 3 / .5));
  EXPECT_DOUBLE_EQ(Chain(types, 1598, 0).length(wire), 2 * color);  // four times the area, twice the side
  EXPECT_DOUBLE_EQ(Chain(types, 1598, 1).length(wire), packed);     // another color does not stretch this one

  // Two replacement cells can form a net with no original pins. Reusing the same indices after rollback
  // must switch colors too, and a crossing net counts each color once.
  Chain trial(types, 400, 1);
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
  using livehd::physical::color_wire_length;
  EXPECT_DOUBLE_EQ(replacement(2, 3), color_wire_length(1, 402 * 3));  // never more than the design
  EXPECT_DOUBLE_EQ(replacement(0, 1), packed);
  EXPECT_DOUBLE_EQ(replacement(0, 2), color_wire_length(1, 402 * 3));

  // Rebinding the same hierarchy keeps the original color areas, even after the estimator goes away.
  Chain baseline(types, 398, 0);
  wire.regions = Star_estimate(baseline.netlist, wire, baseline.context).regions();
  EXPECT_DOUBLE_EQ(Chain(types, 1598, 0).length(wire), color);
  // A new color has no baseline. Measure the new hierarchy instead of indexing the old one.
  EXPECT_DOUBLE_EQ(Chain(types, 1598, 1).length(wire), packed);
}

TEST(StarEstimate, TheRegionOfANetIsTwiceItsColorOrTheDesignAtAPort) {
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
  std::vector<uint32_t> context, sinks;
  for (unsigned i = 0; i < 1000; ++i) {
    nl.add_cell(inv);
    context.push_back(i >= 100);
  }
  const auto port = nl.pin(nl.add_cell(Cell_types::input_port_type), 0U);
  for (unsigned i = 1; i < 5; ++i) {
    sinks.push_back(nl.pin(i, "A"));
  }
  for (const auto sink : sinks) {
    nl.connect(port, sink);
  }
  const auto inner = nl.pin(0, "Y"), reader = nl.pin(5, "A");
  nl.connect(inner, reader);
  nl.finalize();
  Star_estimate star(nl, wire, context);
  using livehd::physical::color_wire_length;
  EXPECT_DOUBLE_EQ(star.length(nl, inner, std::vector{reader}), color_wire_length(1, 200 * 3));
  const double length = star.length(nl, port, sinks);
  EXPECT_DOUBLE_EQ(length, color_wire_length(4, 1000 * 3));

  // A region of joined colors counts with a part of its area, but only for the nets inside it. The areas of a baseline have
  // the share already.
  const std::vector<float> share{.25F, 1};
  Star_estimate joined(nl, wire, context, share);
  EXPECT_DOUBLE_EQ(joined.length(nl, inner, std::vector{reader}), color_wire_length(1, 50 * 3));
  EXPECT_DOUBLE_EQ(joined.length(nl, port, sinks), length);
  wire.regions = joined.regions();
  EXPECT_DOUBLE_EQ(Star_estimate(nl, wire, context, share).length(nl, inner, std::vector{reader}), color_wire_length(1, 50 * 3));
  wire.regions.reset();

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
  EXPECT_DOUBLE_EQ(around.length(with, with.pin(0, "Y"), std::vector{with.pin(2, "A")}), color_wire_length(1, 100 * 3));
  EXPECT_DOUBLE_EQ(around.length(with, in, std::vector{with.pin(1, "A")}), color_wire_length(1, 100 * 3 + 5000));

  // The driver sees all of the metal. Every sink is behind the mean distance and its own pin.
  std::vector<float> cap(1), delay(4);
  star.net(nl, port, sinks, cap, delay);
  EXPECT_FLOAT_EQ(cap[0], 2 * length);
  const double distance = length / 2, pin = types.pin_cap(inv, nl.local_of(sinks[0]), 0, 0);
  for (const auto d : delay) {
    EXPECT_FLOAT_EQ(d, .001 * 5 * distance * (pin + .5 * 2 * distance));
  }

  // With packed wires the same total length divides evenly among the four branches.
  wire.color = false;
  wire.fanout_um[4] = length;
  Star_estimate packed(nl, wire, context);
  packed.net(nl, port, sinks, cap, delay);
  EXPECT_FLOAT_EQ(cap[0], 2 * length);
  const double branch = length / 4;
  for (const auto d : delay) {
    EXPECT_FLOAT_EQ(d, .001 * 5 * branch * (pin + .5 * 2 * branch));
  }
}
