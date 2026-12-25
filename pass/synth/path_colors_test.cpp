// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "path_colors.hpp"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "inherit_colors.hpp"
#include "node_util.hpp"
#include "specialize.hpp"

namespace livehd::synth {
namespace {

namespace gu = livehd::graph_util;

constexpr hhds::Port_id kIn = 1, kOut = 2;
using Steps = std::vector<hhds::Hier_attr_step>;

hhds::Attr_key key_of(const hhds::Node_class& node) {
  return hhds::make_node_attr_key(static_cast<uint64_t>(node.get_debug_nid() & ~static_cast<hhds::Nid>(3)));
}

hhds::Hier_attr_step step(const hhds::Node_class& instance) {
  const auto site = instance.get_definition_index();
  return {site.gid, site.value, std::nullopt};
}

// `top` has the instances a and b of `mid`, and `mid` one instance of `leaf`, whose only node is an inverter.
struct Design {
  hhds::GraphLibrary library;
  std::vector<std::shared_ptr<hhds::Graph>> definitions;
  std::shared_ptr<hhds::Graph> top, mid, leaf;
  hhds::Node_class a, b, inner, gate;

  std::shared_ptr<hhds::Graph> define(const std::string& name) {
    auto io = library.create_io(name);
    io->add_input("i", kIn);
    io->add_output("o", kOut);
    io->set_bits("i", 4);
    io->set_bits("o", 4);
    definitions.push_back(io->create_graph());
    return definitions.back();
  }
  static hhds::Node_class node(hhds::Graph& graph, Ntype_op op, const hhds::Pin_class& input) {
    auto made = gu::create_typed_node(graph, op, 4);
    input.connect_sink(made.create_sink_pin(0));
    return made;
  }
  static hhds::Node_class instance(hhds::Graph& graph, const std::shared_ptr<hhds::Graph>& callee) {
    auto made = gu::create_typed_node(graph, Ntype_op::Sub);
    made.set_subnode(callee->get_io());
    graph.get_input_pin("i").connect_sink(made.create_sink_pin(kIn));
    gu::set_ubits(made.create_driver_pin(kOut), 4);
    return made;
  }
  Design() : top(define("top")), mid(define("mid")), leaf(define("leaf")) {
    gate = node(*leaf, Ntype_op::Not, leaf->get_input_pin("i"));
    gate.create_driver_pin(0).connect_sink(leaf->get_output_pin("o"));
    inner = instance(*mid, leaf);
    inner.get_driver_pin(kOut).connect_sink(mid->get_output_pin("o"));
    a = instance(*top, mid);
    b = instance(*top, mid);
    a.get_driver_pin(kOut).connect_sink(top->get_output_pin("o"));
    set(leaf, gate, {step(a), step(inner)}, 3);
    set(leaf, gate, {step(b), step(inner)}, 4);
  }

  void set(const std::shared_ptr<hhds::Graph>& graph, const hhds::Node_class& at, Steps steps, int32_t color) const {
    hhds::AttrRef<attrs::hier_color_t>{graph.get(), key_of(at), top->get_gid(), std::move(steps)}.set(color);
  }
  [[nodiscard]] std::optional<int32_t> color(const std::shared_ptr<hhds::Graph>& graph, const hhds::Node_class& at, Steps steps) const {
    const hhds::AttrRef<attrs::hier_color_t> ref{graph.get(), key_of(at), top->get_gid(), std::move(steps)};
    return ref.has() ? std::optional{ref.get()} : std::nullopt;
  }
  [[nodiscard]] std::vector<std::shared_ptr<hhds::Graph>> roots() const { return {top}; }
};

hhds::Node_class only(const std::shared_ptr<hhds::Graph>& graph, Ntype_op op) {
  hhds::Node_class found;
  for (const auto node : graph->body().nodes()) {
    if (gu::type_op_of(node) == op) {
      EXPECT_TRUE(found.is_invalid());
      found = node;
    }
  }
  return found;
}

TEST(Path_colors, NothingChangesWithoutAPass) {
  Design d;
  const Path_colors colors(d.definitions, d.roots());
  EXPECT_FALSE(d.color(d.leaf, d.gate, {step(d.a), step(d.inner)}));
  ASSERT_TRUE(gu::has_color(d.gate));
  EXPECT_GT(gu::color_of(d.gate), 4);  // no color of the design
  colors.restore(d.definitions, d.roots());
  EXPECT_FALSE(gu::has_color(d.gate));
  EXPECT_EQ(d.color(d.leaf, d.gate, {step(d.a), step(d.inner)}), 3);
  EXPECT_EQ(d.color(d.leaf, d.gate, {step(d.b), step(d.inner)}), 4);
}

// Passes merge the nodes of one color. Here that takes the same color on every path.
TEST(Path_colors, NodesThatPartOnAnyPathHaveDifferentClasses) {
  for (const int32_t on_b : {4, 5}) {
    Design d;
    const auto other = Design::node(*d.leaf, Ntype_op::Not, d.gate.get_driver_pin(0));
    d.set(d.leaf, other, {step(d.a), step(d.inner)}, 3);
    d.set(d.leaf, other, {step(d.b), step(d.inner)}, on_b);
    const Path_colors colors(d.definitions, d.roots());
    EXPECT_EQ(gu::color_of(d.gate) == gu::color_of(other), on_b == 4);
    colors.restore(d.definitions, d.roots());
    EXPECT_EQ(d.color(d.leaf, other, {step(d.b), step(d.inner)}), on_b);
  }
}

// What a pass makes next to a node has the color of that node, on every path.
TEST(Path_colors, ANewNodeTakesTheColorsOfItsNeighbor) {
  Design d;
  const Path_colors colors(d.definitions, d.roots());
  const auto made = Design::node(*d.leaf, Ntype_op::Not, d.gate.get_driver_pin(0));
  gu::inherit_colors(*d.leaf, nullptr);
  colors.restore(d.definitions, d.roots());
  EXPECT_EQ(d.color(d.leaf, made, {step(d.a), step(d.inner)}), 3);
  EXPECT_EQ(d.color(d.leaf, made, {step(d.b), step(d.inner)}), 4);
}

// A pass gives instance b definitions of its own. The copies have the colors of b and not the ones of a.
TEST(Path_colors, ACopyOfADefinitionKeepsTheColorsOfItsInstance) {
  Design d;
  const Path_colors colors(d.definitions, d.roots());
  const auto mid = specialize::clone_definition(d.definitions, d.mid, "mid__copy");
  const auto leaf = specialize::clone_definition(d.definitions, d.leaf, "leaf__copy");
  d.b.set_subnode(mid->get_io());
  const auto inner = only(mid, Ntype_op::Sub);
  inner.set_subnode(leaf->get_io());
  colors.restore(d.definitions, d.roots());
  const auto gate = only(leaf, Ntype_op::Not);
  EXPECT_EQ(d.color(leaf, gate, {step(d.b), step(inner)}), 4);
  EXPECT_EQ(d.color(d.leaf, d.gate, {step(d.a), step(d.inner)}), 3);
  EXPECT_FALSE(d.color(d.leaf, d.gate, {step(d.b), step(d.inner)}));  // no longer a path
}

// The colors of the top stay, and an instance that a pass made has none below it.
TEST(Path_colors, ANewInstanceHasNoColors) {
  Design d;
  gu::set_color(d.a, 7);
  const Path_colors colors(d.definitions, d.roots());
  const auto c = Design::instance(*d.top, d.mid);
  colors.restore(d.definitions, d.roots());
  EXPECT_EQ(gu::color_of(d.a), 7);
  EXPECT_FALSE(d.color(d.leaf, d.gate, {step(c), step(d.inner)}));
  EXPECT_EQ(d.color(d.leaf, d.gate, {step(d.a), step(d.inner)}), 3);
}

// `mid` is a definition both instances share, so it is colored once, together with the leaf inside it.
struct Shared : Design {
  hhds::Node_class own;

  Shared() {
    leaf->attr_clear(attrs::hier_color);
    own = node(*mid, Ntype_op::Not, mid->get_input_pin("i"));
    gu::set_color(own, 5);
    gu::set_color(a, 5);  // the same number in another definition
    hhds::AttrRef<attrs::hier_color_t>{leaf.get(), key_of(gate), mid->get_gid(), {step(inner)}}.set(6);
  }
};

TEST(Path_colors, ASharedDefinitionKeepsItsOwnColors) {
  Shared d;
  const Path_colors colors(d.definitions, d.roots());
  const auto made = Design::node(*d.leaf, Ntype_op::Not, d.gate.get_driver_pin(0));
  const auto beside = Design::node(*d.mid, Ntype_op::Not, d.own.get_driver_pin(0));
  gu::inherit_colors(*d.leaf, nullptr);
  gu::inherit_colors(*d.mid, nullptr);
  colors.restore(d.definitions, d.roots());
  const auto below = [&](const hhds::Node_class& at) {
    const hhds::AttrRef<attrs::hier_color_t> ref{d.leaf.get(), key_of(at), d.mid->get_gid(), {step(d.inner)}};
    return ref.has() ? ref.get() : 0;
  };
  EXPECT_EQ(gu::color_of(d.own), 5);
  EXPECT_EQ(gu::color_of(beside), 5);
  EXPECT_EQ(gu::color_of(d.a), 5);
  EXPECT_EQ(below(d.gate), 6);
  EXPECT_EQ(below(made), 6);
  EXPECT_FALSE(d.color(d.leaf, d.gate, {step(d.a), step(d.inner)}));  // no path goes through a shared definition
}

TEST(Path_colors, ACopyOfASharedDefinitionIsColoredOnItsOwn) {
  Shared d;
  const Path_colors colors(d.definitions, d.roots());
  const auto mid = specialize::clone_definition(d.definitions, d.mid, "mid__copy");
  d.b.set_subnode(mid->get_io());
  const auto inner = only(mid, Ntype_op::Sub);
  colors.restore(d.definitions, d.roots());
  EXPECT_EQ(gu::color_of(only(mid, Ntype_op::Not)), 5);
  for (const auto& [root, at] : {std::pair{d.mid, d.inner}, std::pair{mid, inner}}) {
    const hhds::AttrRef<attrs::hier_color_t> ref{d.leaf.get(), key_of(d.gate), root->get_gid(), {step(at)}};
    ASSERT_TRUE(ref.has());
    EXPECT_EQ(ref.get(), 6);
  }
}

}  // namespace
}  // namespace livehd::synth
