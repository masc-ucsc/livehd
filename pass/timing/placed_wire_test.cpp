// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "placed_wire.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "cell.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "test_library.hpp"

namespace fast = livehd::timing::fast;
namespace gu = livehd::graph_util;
namespace lt = livehd::liberty::timing;
namespace ph = livehd::physical;

namespace {
// d -> a(BUF) -> b(INV), c(INV) -> y, z
struct Design {
  lt::Library library = lt::parse(fast::test::library_text(1.0));
  fast::Cell_types types;
  hhds::GraphLibrary graphs;
  std::shared_ptr<hhds::Graph> top;
  fast::Bound_graph bound;

  Design() {
    const lt::Library* pointers[] = {&library};
    const std::string names[] = {"typ"};
    types = fast::Cell_types::build(pointers, names);
    const auto cell = [&](std::string_view name) {
      auto io = graphs.create_io(std::string(name));
      io->add_input("A", 1);
      io->add_output("Y", 2);
      return io;
    };
    const auto buf = cell("BUF"), inv = cell("INV");
    auto io = graphs.create_io("top");
    io->add_input("d", 1);
    io->add_output("y", 2);
    io->add_output("z", 3);
    top = io->create_graph();
    const auto make = [&](const std::shared_ptr<hhds::GraphIO>& of, std::string_view name) {
      auto node = gu::create_typed_node(*top, Ntype_op::Sub);
      node.set_subnode(of);
      node.set_name(name);
      return node;
    };
    const auto a = make(buf, "a"), b = make(inv, "b"), c = make(inv, "c");
    top->get_input_pin("d").connect_sink(a.create_sink_pin("A"));
    a.create_driver_pin("Y").connect_sink(b.create_sink_pin("A"));
    a.create_driver_pin("Y").connect_sink(c.create_sink_pin("A"));
    b.create_driver_pin("Y").connect_sink(top->get_output_pin("y"));
    c.create_driver_pin("Y").connect_sink(top->get_output_pin("z"));
    bound = fast::bind_graph(*top, types);
  }

  uint32_t pin(std::string_view cell, std::string_view name) const {
    const fast::Bound_names names(bound);
    return bound.netlist->pin(names.cell(cell), name);
  }
  fast::Wire_model wires() const {
    fast::Wire_model wire;
    wire.net_cap_ff.assign(bound.netlist->nets(), 7);
    wire.sink_delay_ps.assign(bound.netlist->pins(), 9);
    wire.sink_slew_ps.assign(bound.netlist->pins(), 9);
    return wire;
  }
};

// a:Y - (1 kohm) - junction with 4 fF - (2 kohm) - b:A, and - (3 kohm) - the last reader.
ph::Rc_net tree(std::string_view last) {
  ph::Rc_net net;
  net.driver = "a:Y";
  net.nodes = {
      {"a:Y", 0},
      {{}, 4},
      {"b:A", 0},
      {last, 1},
  };
  net.edges = {
      {0, 1, 1000},
      {1, 2, 2000},
      {1, 3, 3000},
  };
  return net;
}
}  // namespace

TEST(PlacedWire, ANetWithItsPlacedReadersGetsTheirDelays) {
  Design design;
  auto placed = std::make_shared<ph::Parasitics>();
  placed->nets = {tree("c:A")};
  auto wire = design.wires();
  wire.sink_res_kohm.assign(design.bound.netlist->pins(), 3);
  fast::Placed_wires(design.bound, placed).apply(wire);
  const auto b = design.pin("b", "A"), c = design.pin("c", "A"), d = design.pin("a", "A");
  // The engine adds the 2 fF of each pin itself. The way to b has all of the 9 fF behind its first part.
  EXPECT_FLOAT_EQ(wire.net_cap_ff[design.bound.netlist->net_of(b)], 5);
  EXPECT_FLOAT_EQ(wire.sink_delay_ps[b], 1 * 9 + 2 * 2);
  EXPECT_FLOAT_EQ(wire.sink_delay_ps[c], 1 * 9 + 3 * 3);
  EXPECT_FLOAT_EQ(wire.sink_res_kohm[b], fast::Wire_model::from_delay) << "the engine takes it from the delay";
  EXPECT_FLOAT_EQ(wire.sink_delay_ps[d], 9) << "the placement does not have this net";
  EXPECT_FLOAT_EQ(wire.sink_res_kohm[d], 3);
}

TEST(PlacedWire, ANetWithOtherReadersKeepsTheEstimate) {
  Design design;
  const auto b = design.pin("b", "A");
  auto placed = std::make_shared<ph::Parasitics>();
  auto without = tree("c:A");
  without.nodes.pop_back();
  without.edges.pop_back();
  placed->nets = {without};
  auto wire = design.wires();
  fast::Placed_wires(design.bound, placed).apply(wire);
  EXPECT_FLOAT_EQ(wire.sink_delay_ps[b], 9) << "c came later";

  placed = std::make_shared<ph::Parasitics>();
  placed->nets = {tree("a:A")};
  fast::Placed_wires(design.bound, placed).apply(wire);
  EXPECT_FLOAT_EQ(wire.sink_delay_ps[b], 9) << "a:A is on another net now";
}

TEST(PlacedWire, VirtualTreesAndCutsAreFoundByName) {
  Design design;
  auto placed = std::make_shared<ph::Parasitics>();
  fast::Placed_wires none(design.bound, placed);
  auto wire = design.wires();
  none.add_virtual_trees(wire);
  EXPECT_TRUE(wire.net_virtual.empty());

  placed->virtual_roots["a:Y"] = {"BUF", 5};
  placed->virtual_roots["gone:Y"] = {"BUF", 5};
  placed->timing_cuts = {"b:Y", "gone:Y"};
  const fast::Placed_wires wires(design.bound, placed);
  wires.add_virtual_trees(wire);
  const auto& netlist = *design.bound.netlist;
  const auto net = netlist.net_of(design.pin("a", "Y"));
  ASSERT_EQ(wire.net_virtual.size(), netlist.nets());
  EXPECT_EQ(wire.net_virtual[net].buffer_type, design.types.find("BUF"));
  EXPECT_EQ(wire.net_virtual[net].fanout, 5u);
  EXPECT_EQ(std::ranges::count_if(wire.net_virtual, [](const auto& tree) { return tree.buffer_type != fast::no_index; }), 1);
  EXPECT_EQ(wires.cut_pins(), std::vector<uint32_t>{design.pin("b", "Y")});
}
