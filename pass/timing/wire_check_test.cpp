// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "wire_check.hpp"

#include <memory>
#include <sstream>
#include <string>
#include <string_view>

#include "attrs.hpp"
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
// d -> a(BUF) -> b, c, e (INV) -> y, z, w
struct Design {
  lt::Library library = lt::parse(fast::test::library_text(1.0));
  fast::Cell_types types;
  hhds::GraphLibrary graphs;
  std::shared_ptr<hhds::Graph> top;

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
    io->add_output("w", 4);
    top = io->create_graph();
    const auto make = [&](const std::shared_ptr<hhds::GraphIO>& of, std::string_view name, int region) {
      auto node = gu::create_typed_node(*top, Ntype_op::Sub);
      node.set_subnode(of);
      node.set_name(name);
      node.attr(livehd::attrs::synth_region_id).set(region);
      return node;
    };
    const auto a = make(buf, "a", 1);
    top->get_input_pin("d").connect_sink(a.create_sink_pin("A"));
    for (const auto& [name, port] : {std::pair{"b", "y"}, {"c", "z"}, {"e", "w"}}) {
      const auto reader = make(inv, name, 2);
      a.create_driver_pin("Y").connect_sink(reader.create_sink_pin("A"));
      reader.create_driver_pin("Y").connect_sink(top->get_output_pin(port));
    }
  }
};

// A star of 1 kohm to each reader, without metal capacitance.
ph::Rc_net star(std::string_view driver, std::initializer_list<std::string_view> readers, double um) {
  ph::Rc_net net;
  net.driver = driver;
  net.nodes.push_back({driver, 0});
  for (const auto reader : readers) {
    net.nodes.push_back({reader, 0});
    net.edges.push_back({0, static_cast<unsigned>(net.nodes.size() - 1), 1000});
  }
  net.wire_length_um = um;
  return net;
}

ph::Unplaced_wire estimate() {
  ph::Unplaced_wire wire;
  wire.cap_ff_um = .5;
  wire.res_ohm_um = 100;
  wire.fanout_um = {{1, 2}, {3, 6}};
  return wire;
}
}  // namespace

TEST(WireCheck, ComparesTheNetsOfThePlacementByTheirFanout) {
  Design design;
  auto placed = std::make_shared<ph::Parasitics>();
  placed->nets = {star("a:Y", {"b:A", "c:A", "e:A"}, 11), star("b:Y", {"y"}, 3), star("c:Y", {"z"}, 5)};
  std::ostringstream rows;
  const auto check = fast::check_wires(*design.top, design.types, estimate(), placed, &rows);
  const auto &one = check.rows[0], &three = check.rows[2];
  EXPECT_EQ(one.nets, 2u) << "the input and the last output have no placed wire";
  EXPECT_DOUBLE_EQ(one.estimated_um, 2 * 2);
  EXPECT_DOUBLE_EQ(one.placed_um, 3 + 5);
  EXPECT_EQ(three.nets, 1u);
  EXPECT_DOUBLE_EQ(three.estimated_um, 6);
  EXPECT_DOUBLE_EQ(three.placed_um, 11);
  EXPECT_NEAR(three.placed_ps, 2, 1e-6) << "1 kohm to the 2 fF of a pin";
  EXPECT_GT(three.estimated_ps, 0);
  EXPECT_EQ(check.total().nets, 3u);
  EXPECT_DOUBLE_EQ(check.total().placed_um, 19);
  EXPECT_TRUE(check.json().starts_with(R"({"nets":3,)")) << check.json();
  EXPECT_NE(check.json().find(R"({"from":3,"nets":1,"estimated_um":6.0,"placed_um":11.0,)"), std::string::npos) << check.json();
  // One line a net after the header, with the regions that the cells still name.
  EXPECT_NE(rows.str().find("\na:Y\t3\t2\t"), std::string::npos) << rows.str();
}

TEST(WireCheck, WithoutAnEstimateThereIsNothingToCompare) {
  Design design;
  auto placed = std::make_shared<ph::Parasitics>();
  placed->nets = {star("b:Y", {"y"}, 3)};
  EXPECT_EQ(fast::check_wires(*design.top, design.types, {}, placed).total().nets, 0u);
}
