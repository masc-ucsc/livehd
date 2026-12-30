// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "bit_order.hpp"

#include <algorithm>

#include "gtest/gtest.h"
#include "node_util.hpp"

namespace livehd::synth {
namespace {
namespace gu = graph_util;
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;

struct Words {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph = library.create_io("words")->create_graph();
  std::vector<Node> nodes;

  Node node(Ntype_op op, const std::vector<Pin>& operands, int width) {
    nodes.push_back(gu::create_typed_node(*graph, op));
    for (size_t i = 0; i < operands.size(); ++i) {
      operands[i].connect_sink(gu::setup_sink_pid(nodes.back(), static_cast<hhds::Port_id>(i)));
    }
    gu::set_ubits(nodes.back().create_driver_pin(0), width);
    return nodes.back();
  }
  Node slice(const Node& word, int lo, int hi) {
    nodes.push_back(gu::create_get_mask(*graph, word.create_driver_pin(0), lo, hi));
    gu::set_ubits(nodes.back().create_driver_pin(0), hi - lo);
    return nodes.back();
  }
  static void connect(const Node& from, const Node& to, int port) {
    from.create_driver_pin(0).connect_sink(gu::setup_sink_pid(to, static_cast<hhds::Port_id>(port)));
  }
};

size_t place(const Bit_order& order, const Node& node, int bit = -1) {
  const auto it = std::ranges::find_if(order.steps, [&](const auto& step) { return step.node == node && step.bit == bit; });
  EXPECT_NE(it, order.steps.end());
  return static_cast<size_t>(it - order.steps.begin());
}

// Bit 1 of `mask` is the test of its bit 0, through the operand `other`.
TEST(BitOrder, OnlyWordsThatWaitForEachOtherAreSplit) {
  Words w;
  const auto other = w.node(Ntype_op::Or, {}, 2);
  const auto mask = w.node(Ntype_op::And, {other.create_driver_pin(0)}, 2);
  const auto test = w.node(Ntype_op::Ror, {w.slice(mask, 0, 1).create_driver_pin(0)}, 1);
  const auto zero = gu::create_const(*w.graph, *Dlop::create_integer(0));
  w.nodes.push_back(gu::create_set_mask(*w.graph, zero, test.create_driver_pin(0), 1, 2));
  const auto shifted = w.nodes.back();
  gu::set_ubits(shifted.create_driver_pin(0), 2);
  Words::connect(shifted, other, 0);
  const auto reader = w.node(Ntype_op::Not, {mask.create_driver_pin(0)}, 2);

  const auto order = order_by_bits(w.nodes);
  EXPECT_TRUE(order.cyclic.empty());
  EXPECT_LT(place(order, mask, 0), place(order, test));
  EXPECT_LT(place(order, test), place(order, mask, 1));
  EXPECT_LT(place(order, mask, 1), place(order, reader));
}

TEST(BitOrder, ABitThatWaitsForItselfIsReportedWithItsReaders) {
  Words w;
  const auto a = w.node(Ntype_op::Or, {}, 4);
  const auto b = w.node(Ntype_op::And, {a.create_driver_pin(0)}, 4);
  Words::connect(b, a, 0);
  const auto reader = w.node(Ntype_op::Ror, {b.create_driver_pin(0)}, 1);
  const auto apart = w.node(Ntype_op::Or, {}, 1);

  const auto order = order_by_bits(w.nodes);
  EXPECT_EQ(order.cyclic, (std::vector{a, b, reader}));
  place(order, apart);
}

}  // namespace
}  // namespace livehd::synth
