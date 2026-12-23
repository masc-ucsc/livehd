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

  wire.block = true;
  const double block = Chain(types, 398, 0).length(wire);
  EXPECT_DOUBLE_EQ(block, .158 * std::sqrt(400 * 3 / .5));
  EXPECT_DOUBLE_EQ(Chain(types, 1598, 0).length(wire), 2 * block);  // four times the area, twice the side
  EXPECT_DOUBLE_EQ(Chain(types, 1598, 1).length(wire), packed);     // another color does not stretch this one

  // Two replacement cells can form a net with no original pins. Reusing the same indices after rollback
  // must switch colors too, and a crossing net counts each color once.
  Chain trial(types, 400, 1);
  auto& nl = trial.netlist;
  Star_estimate star(nl, wire, trial.context);
  const auto mark = nl.edit_mark();
  const auto replacement = [&](uint32_t from, uint32_t to) {
    const auto a = nl.append_cell(types.find("INV")), b = nl.append_cell(types.find("INV"));
    star.inherit_block(a, from);
    star.inherit_block(b, to);
    const auto length = star.length(nl, nl.pin(a, "Y"), std::vector{nl.pin(b, "A")});
    nl.edit_rollback(mark);
    return length;
  };
  EXPECT_DOUBLE_EQ(replacement(2, 3), block);
  EXPECT_DOUBLE_EQ(replacement(0, 1), packed);
  EXPECT_DOUBLE_EQ(replacement(0, 2), livehd::physical::block_wire_length(1, 402 * 3));
}
