// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "flatten.hpp"

#include <map>
#include <stdexcept>
#include <vector>

#include "gtest/gtest.h"
#include "node_util.hpp"

namespace livehd::partition {
namespace {
namespace gu = graph_util;

class FlattenAdmission : public ::testing::Test {
protected:
  hhds::GraphLibrary source;
  std::shared_ptr<hhds::Graph> top, child;
  std::shared_ptr<hhds::GraphIO> opaque;
  hhds::Node_class invert;

  static std::shared_ptr<hhds::Graph> make_graph(hhds::GraphLibrary& lib, const std::string& name) {
    auto io = lib.create_io(name);
    io->add_input("a", 1);
    io->add_output("y", 2);
    for (auto port : {"a", "y"}) {
      io->set_bits(port, 1);
      io->set_unsign(port, true);
    }
    auto graph = io->create_graph();
    gu::set_ubits(graph->get_input_pin("a"), 1);
    return graph;
  }
  static hhds::Pin_class instance(hhds::Graph& parent, const std::shared_ptr<hhds::GraphIO>& io) {
    auto node = gu::create_typed_node(parent, Ntype_op::Sub);
    node.set_subnode(io);
    parent.get_input_pin("a").connect_sink(node.create_sink_pin(1));
    auto result = node.create_driver_pin(2);
    gu::set_ubits(result, 1);
    return result;
  }
  void SetUp() override {
    child = make_graph(source, "child");
    invert = gu::create_typed_node(*child, Ntype_op::Not, 1);
    child->get_input_pin("a").connect_sink(invert.create_sink_pin(0));
    auto result = invert.create_driver_pin(0);
    gu::set_ubits(result, 1);
    result.connect_sink(child->get_output_pin("y"));
    opaque = source.create_io("opaque");
    opaque->add_input("a", 1);
    opaque->add_output("y", 2);
    opaque->set_bits("a", 1);
    opaque->set_bits("y", 1);
    instance(*child, opaque);
    top = make_graph(source, "top");
    instance(*top, child->get_io()).connect_sink(top->get_output_pin("y"));
    instance(*top, child->get_io());
  }
};

TEST_F(FlattenAdmission, BoundaryAdaptersRetainOccurrenceExclusion) {
  gu::set_ubits(top->get_input_pin("a"), 8);
  top->get_io()->set_bits("a", 8);
  for (auto node : top->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Sub) {
      node.attr(attrs::preroute_exclude).set();
    }
  }
  hhds::GraphLibrary destination;
  auto flat = flatten_hierarchy(top.get(), &destination, "protected_adapters");
  ASSERT_TRUE(flat);
  unsigned adapters = 0;
  for (auto node : flat->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Get_mask) {
      ++adapters;
      EXPECT_TRUE(node.attr(attrs::preroute_exclude).has());
    }
  }
  EXPECT_GT(adapters, 0U);
  EXPECT_FALSE(flat->get_input_node().attr(attrs::preroute_exclude).has());
  EXPECT_FALSE(child->get_input_node().attr(attrs::preroute_exclude).has());
}

// A constant on a narrower (here: 1-bit) instance input folds to its low bits instead of a Get_mask adapter: the
// adapter would be an uncolored node, a stray color-0 region of its own in a colored design (pass.partition warns).
TEST_F(FlattenAdmission, ConstantOnANarrowPortFoldsWithoutAnAdapter) {
  auto ctop = make_graph(source, "ctop");
  auto node = gu::create_typed_node(*ctop, Ntype_op::Sub);
  node.set_subnode(child->get_io());
  gu::create_const(*ctop, *Dlop::create_integer(3)).connect_sink(node.create_sink_pin(1));  // 2 bits into a 1-bit port
  auto result = node.create_driver_pin(2);
  gu::set_ubits(result, 1);
  result.connect_sink(ctop->get_output_pin("y"));
  hhds::GraphLibrary destination;
  auto flat = flatten_hierarchy(ctop.get(), &destination, "constant_port");
  ASSERT_TRUE(flat);
  bool saw_not = false;
  for (auto n : flat->body().nodes()) {
    EXPECT_NE(gu::type_op_of(n), Ntype_op::Get_mask);
    if (gu::type_op_of(n) == Ntype_op::Not) {
      saw_not = true;
      const auto in = n.inp_sorted_pins().front().get_driver_pin();
      ASSERT_TRUE(in.is_const());
      EXPECT_EQ(gu::const_of(in).to_just_i64(), 1);  // the port's low bit of 3
    }
  }
  EXPECT_TRUE(saw_not);
}

TEST_F(FlattenAdmission, ProtectedFeedthroughMarksOnlyItsNet) {
  auto alias = make_graph(source, "alias");
  alias->get_input_pin("a").connect_sink(alias->get_output_pin("y"));
  auto parent = make_graph(source, "alias_parent");
  parent->get_io()->add_input("unrelated", 3);
  parent->get_io()->set_bits("unrelated", 1);
  auto output = instance(*parent, alias->get_io());
  output.get_master_node().attr(attrs::preroute_exclude).set();
  output.connect_sink(parent->get_output_pin("y"));
  hhds::GraphLibrary destination;
  auto flat = flatten_hierarchy(parent.get(), &destination, "protected_alias");
  ASSERT_TRUE(flat);
  EXPECT_TRUE(gu::preroute_net_excluded(flat->get_input_pin("a")));
  EXPECT_FALSE(gu::preroute_net_excluded(flat->get_input_pin("unrelated")));
  EXPECT_FALSE(flat->get_input_node().attr(attrs::preroute_exclude).has());
  EXPECT_FALSE(gu::preroute_net_excluded(alias->get_input_pin("a")));
  EXPECT_EQ(flat->get_output_pin("y").get_driver_pin(), flat->get_input_pin("a"));
}

TEST_F(FlattenAdmission, SignalRolesSurviveInternalAndInputHierarchyAliases) {
  gu::add_signal_roles(child->get_input_pin("a"), attrs::signal_clock);
  gu::add_signal_roles(invert.get_driver_pin(0), attrs::signal_reset);
  invert.get_driver_pin(0).attr(attrs::preroute_net_exclude).set();
  hhds::GraphLibrary destination;
  auto flat = flatten_hierarchy(top.get(), &destination, "roles");
  ASSERT_TRUE(flat);
  EXPECT_EQ(gu::signal_roles_of(flat->get_input_pin("a")), attrs::signal_clock);
  auto output = flat->get_output_pin("y").get_driver_pin();
  EXPECT_EQ(gu::signal_roles_of(output), attrs::signal_reset);
  EXPECT_TRUE(gu::preroute_net_excluded(output));
  EXPECT_FALSE(gu::preroute_net_excluded(flat->get_input_pin("a")));
}

TEST_F(FlattenAdmission, PhysicalNamesRetainTransparentInstanceScopes) {
  invert.set_name("same_leaf");
  auto root = make_graph(source, "physical_root");
  auto left = instance(*root, child->get_io());
  auto right = instance(*root, child->get_io());
  left.get_master_node().set_name("__flat___left");
  right.get_master_node().set_name("__flat___right");
  left.connect_sink(root->get_output_pin("y"));
  hhds::GraphLibrary destination;
  const auto flat = flatten_hierarchy(root.get(), &destination, "physical", nullptr, false, {}, {}, true);
  ASSERT_TRUE(flat);
  std::vector<std::string> names;
  for (auto node : flat->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Not) {
      names.emplace_back(node.get_name());
    }
  }
  std::sort(names.begin(), names.end());
  EXPECT_EQ(names, (std::vector<std::string>{"__flat___left.same_leaf", "__flat___right.same_leaf"}));
}

TEST_F(FlattenAdmission, LogicalNamesKeepTransparentScopesOnlyOnCollision) {
  // A netlist read back from an earlier run names its region wrappers `__flat___*`. Logical names drop them, which
  // would give two cells one name. The colliding cells keep their physical scope; a unique one keeps its logical name.
  invert.set_name("same_leaf");
  auto root = make_graph(source, "logical_root");
  auto left = instance(*root, child->get_io());
  auto right = instance(*root, child->get_io());
  left.get_master_node().set_name("__flat___left");
  right.get_master_node().set_name("__flat___right");
  left.connect_sink(root->get_output_pin("y"));
  const auto not_names = [](hhds::Graph& graph) {
    std::vector<std::string> names;
    for (auto node : graph.body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Not) {
        names.emplace_back(node.get_name());
      }
    }
    std::sort(names.begin(), names.end());
    return names;
  };
  hhds::GraphLibrary destination;
  const auto flat = flatten_hierarchy(root.get(), &destination, "logical");
  ASSERT_TRUE(flat);
  EXPECT_EQ(not_names(*flat), (std::vector<std::string>{"__flat___left.same_leaf", "__flat___right.same_leaf"}));

  auto single = make_graph(source, "logical_single");
  auto only = instance(*single, child->get_io());
  only.get_master_node().set_name("__flat___only");
  only.connect_sink(single->get_output_pin("y"));
  const auto alone = flatten_hierarchy(single.get(), &destination, "logical_alone");
  ASSERT_TRUE(alone);
  EXPECT_EQ(not_names(*alone), (std::vector<std::string>{"same_leaf"}));
}

TEST_F(FlattenAdmission, AnonymousPhysicalScopesAreTransparent) {
  // An unnamed instance (a pass.partition region wrapper) still gets a unique
  // physical scope, but spelled as a transparent component: the leaf keeps
  // its source name under logical_hier_name. A named one keeps its name.
  invert.set_name("same_leaf");
  auto root = make_graph(source, "anonymous_root");
  auto left = instance(*root, child->get_io());
  auto right = instance(*root, child->get_io());
  right.get_master_node().set_name("named");
  left.connect_sink(root->get_output_pin("y"));
  hhds::GraphLibrary destination;
  const auto flat = flatten_hierarchy(root.get(), &destination, "anonymous", nullptr, false, {}, {}, true);
  ASSERT_TRUE(flat);
  std::vector<std::string> names;
  for (auto node : flat->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Not) {
      names.emplace_back(node.get_name());
    }
  }
  std::sort(names.begin(), names.end());
  ASSERT_EQ(names.size(), 2);
  // The transparent scope only keeps region-local names apart: a leaf whose logical name is unique drops it, so
  // name-based references (an SDC get_pins/get_cells) see the source name.
  EXPECT_EQ(names[0], "named.same_leaf");
  EXPECT_EQ(names[1], "same_leaf");
  EXPECT_EQ(gu::logical_hier_name(names[1]), "same_leaf");
}

TEST_F(FlattenAdmission, OnlyTheScopeThisFlattenAddsIsDropped) {
  // A netlist read back for a second run names its cells with the region scopes of the first. They are source names
  // now: the new wrapper goes, the old scope stays, so the second run's cells are still found by name.
  invert.set_name("__flat___sub_52.g25");
  auto root = make_graph(source, "readback_root");
  instance(*root, child->get_io()).connect_sink(root->get_output_pin("y"));
  hhds::GraphLibrary destination;
  const auto once = flatten_hierarchy(root.get(), &destination, "readback", nullptr, false, {}, {}, true);
  ASSERT_TRUE(once);
  const auto name_in = [](hhds::Graph& graph) {
    for (auto node : graph.body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Not) {
        return std::string(node.get_name());
      }
    }
    return std::string();
  };
  EXPECT_EQ(name_in(*once), "__flat___sub_52.g25");
  // Flattening the flat graph again (an ECO) renames nothing.
  const auto twice = flatten_hierarchy(once.get(), &destination, "readback_again", nullptr, false, {}, {}, true);
  ASSERT_TRUE(twice);
  EXPECT_EQ(name_in(*twice), "__flat___sub_52.g25");
}

TEST_F(FlattenAdmission, RenamedLeafKeepsTheBlockOfItsRegion) {
  // "shared" is in both regions and keeps the region's scope; "only" is unique and loses it. Both are cells of one
  // region, and placement reads the region of a cell without a block off its scope: the renamed one records it.
  invert.set_name("shared");
  for (auto node : child->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Sub) {
      node.set_name("only");
    }
  }
  auto second = make_graph(source, "second");
  auto twin = gu::create_typed_node(*second, Ntype_op::Not, 1);
  twin.set_name("shared");
  second->get_input_pin("a").connect_sink(twin.create_sink_pin(0));
  auto out = twin.create_driver_pin(0);
  gu::set_ubits(out, 1);
  out.connect_sink(second->get_output_pin("y"));
  auto root = make_graph(source, "region_root");
  instance(*root, child->get_io()).connect_sink(root->get_output_pin("y"));
  instance(*root, second->get_io());
  hhds::GraphLibrary destination;
  const auto flat = flatten_hierarchy(root.get(), &destination, "regions", nullptr, false, {}, {}, true);
  ASSERT_TRUE(flat);
  std::set<std::string> scopes;
  std::string block;
  for (auto node : flat->body().nodes()) {
    const std::string name(node.get_name());
    if (name == "only") {
      block = gu::Placement_block::text(node);
    } else if (gu::type_op_of(node) == Ntype_op::Not) {
      EXPECT_FALSE(gu::Placement_block::has(node)) << name;
      scopes.insert(name.substr(0, name.rfind('.')) + ":0");
    }
  }
  EXPECT_EQ(scopes.size(), 2u);
  EXPECT_TRUE(scopes.contains(block)) << block;
}

TEST_F(FlattenAdmission, AnonymousScopeStaysWhenTheLogicalNameIsTaken) {
  // Two anonymous wrappers with the same leaf, and a leaf named like a port: each keeps its physical scope.
  invert.set_name("y");
  auto root = make_graph(source, "taken_root");
  auto left = instance(*root, child->get_io());
  auto right = instance(*root, child->get_io());
  left.connect_sink(root->get_output_pin("y"));
  (void)right;
  hhds::GraphLibrary destination;
  const auto flat = flatten_hierarchy(root.get(), &destination, "taken", nullptr, false, {}, {}, true);
  ASSERT_TRUE(flat);
  std::vector<std::string> names;
  for (auto node : flat->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Not) {
      names.emplace_back(node.get_name());
    }
  }
  ASSERT_EQ(names.size(), 2);
  for (const auto& name : names) {
    EXPECT_TRUE(name.starts_with(gu::transparent_instance_prefix) && name.ends_with(".y")) << name;
  }
}

TEST_F(FlattenAdmission, SynthesisColorGroupsAreScopedPerPhysicalInstance) {
  for (auto node : child->body().nodes()) {
    if (!gu::is_builtin_node(node)) {
      gu::Color_group::set(node, "unit:color:1");
      gu::Placement_block::set(node, "datapath");
    }
  }
  unsigned index = 0;
  for (auto node : top->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Sub) {
      node.set_name(index++ ? "right" : "left");
    }
  }
  hhds::GraphLibrary destination;
  const auto flat = flatten_hierarchy(top.get(), &destination, "physical_colors", nullptr, false, {}, {}, true);
  ASSERT_TRUE(flat);
  std::map<std::string, unsigned> groups;
  for (auto node : flat->body().nodes()) {
    if (livehd::graph_util::Color_group::has(node)) {
      ++groups[std::string(gu::Color_group::text(node))];
      EXPECT_EQ(gu::Placement_block::text(node), "datapath");
    }
  }
  ASSERT_NE(gu::Placement_block::table_of(flat.get()), nullptr);
  EXPECT_EQ(gu::Placement_block::table_of(flat.get())->size(), 1u);
  EXPECT_EQ(groups.size(), 2);
  EXPECT_EQ(groups["left.unit:color:1"], 2);
  EXPECT_EQ(groups["right.unit:color:1"], 2);
  EXPECT_EQ(livehd::graph_util::Color_group::text(invert), "unit:color:1");
}

TEST_F(FlattenAdmission, PrerouteExclusionIsScopedToProtectedOccurrences) {
  invert.set_name("leaf");
  auto root = make_graph(source, "protected_root");
  auto left = instance(*root, child->get_io());
  auto right = instance(*root, child->get_io());
  left.get_master_node().set_name("left");
  right.get_master_node().set_name("right");
  left.connect_sink(root->get_output_pin("y"));
  left.get_master_node().attr(attrs::preroute_exclude).set();
  for (const bool definition : {false, true}) {
    if (definition) {
      child->get_input_node().attr(attrs::preroute_exclude).set();
    }
    hhds::GraphLibrary destination;
    const auto flat = flatten_hierarchy(root.get(), &destination, "protected_flat", nullptr, false, {}, {}, true);
    ASSERT_TRUE(flat);
    std::map<std::string, bool> leaves;
    for (auto node : flat->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Not) {
        leaves.emplace(std::string(node.get_name()), node.attr(attrs::preroute_exclude).has());
      }
    }
    EXPECT_EQ(leaves, (std::map<std::string, bool>{
                          { "left.leaf",       true},
                          {"right.leaf", definition}
    }));
    EXPECT_FALSE(invert.attr(attrs::preroute_exclude).has());
    EXPECT_FALSE(right.get_master_node().attr(attrs::preroute_exclude).has());
  }
}

TEST_F(FlattenAdmission, WideInputsKeepTheirPortsAndInstanceIdentity) {
  constexpr unsigned count = 4096;
  auto wide = make_graph(source, "wide_top");
  auto join = gu::create_typed_node(*wide, Ntype_op::Or, 1);
  std::vector<hhds::Pin_class> inputs;
  std::vector<hhds::Node_class> producers;
  for (unsigned i = 0; i < count; ++i) {
    inputs.push_back(join.create_sink_pin(i + 1));
  }
  for (unsigned i = 0; i < count; ++i) {
    auto output = instance(*wide, opaque);
    producers.push_back(output.get_master_node());
    output.connect_sink(inputs[i]);
  }
  join.create_driver_pin(0).connect_sink(wide->get_output_pin("y"));

  hhds::GraphLibrary destination;
  Flat_origin_map origins;
  auto flat = flatten_hierarchy(wide.get(), &destination, "flat_wide", &origins);
  ASSERT_TRUE(flat);
  auto result = flat->get_output_pin("y").get_driver_pin().get_master_node();
  ASSERT_EQ(gu::type_op_of(result), Ntype_op::Or);
  for (unsigned i = 0; i < count; ++i) {
    auto output = result.get_sink_pin(i + 1).get_driver_pin();
    ASSERT_FALSE(output.is_invalid());
    EXPECT_EQ(output.get_port_id(), 2U);
    auto producer = output.get_master_node();
    EXPECT_EQ(origins.at(producer).src_node, producers[i]);
    EXPECT_EQ(producer.get_sink_pin(1).get_driver_pin(), flat->get_input_pin("a"));
  }
}

TEST_F(FlattenAdmission, RefusalDuringExpansionWiringAndCompletionPreservesSources) {
  const auto gids = source.all_gids();
  const auto driver = top->get_output_pin("y").get_driver_pin();
  for (auto stop : {"flatten-run", "flatten-run-step", "flatten-make_ctx-step", "flatten-create_nodes-step", "flatten-opaque-port", "flatten-opaque-copy",
                    "flatten-opaque-copied", "flatten-resolve_driver", "flatten-resolve_output_of", "flatten-apply_port_shape", "flatten-wire_edges-step",
                    "flatten-wire_top_outputs-step", "flatten-complete_bbox_outputs-step", "flatten-complete"}) {
    SCOPED_TRACE(stop);
    hhds::GraphLibrary output;
    Flat_origin_map origins;
    bool refused = false;
    const Admission admission = [&](std::string_view stage, uint64_t) {
      EXPECT_FALSE(refused);
      if (stage == stop) {
        refused = true;
        return false;
      }
      return true;
    };
    EXPECT_FALSE(flatten_hierarchy(top.get(), &output, "flat", &origins, false, {}, admission));
    EXPECT_TRUE(refused);
    EXPECT_EQ(source.all_gids(), gids);
    EXPECT_EQ(top->get_output_pin("y").get_driver_pin(), driver);
    EXPECT_EQ(child->get_output_pin("y").get_driver_pin(), invert.get_driver_pin(0));
    EXPECT_FALSE(opaque->get_graph());
    // output/origins deliberately die together: neither partial object is a result.
  }
  hhds::GraphLibrary retry;
  Flat_origin_map origins;
  uint64_t opaque_ports = 0;
  const Admission admission = [&](std::string_view stage, uint64_t work) {
    if (stage == "flatten-opaque-port") {
      opaque_ports += work;
    }
    return true;
  };
  auto flat = flatten_hierarchy(top.get(), &retry, "flat", &origins, false, {}, admission);
  ASSERT_TRUE(flat);
  EXPECT_EQ(opaque_ports, 2U);  // shared declaration admitted once, despite two instances
  auto result = flat->get_output_pin("y").get_driver_pin().get_master_node();
  ASSERT_EQ(gu::type_op_of(result), Ntype_op::Not);
  EXPECT_EQ(result.get_sink_pin(0).get_driver_pin(), flat->get_input_pin("a"));
  EXPECT_EQ(origins.size(), 4U);  // two independent NOTs and two opaque instances
  unsigned nots = 0, boxes = 0;
  for (auto node : flat->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Not) {
      ++nots;
      EXPECT_EQ(node.get_sink_pin(0).get_driver_pin(), flat->get_input_pin("a"));
      EXPECT_EQ(origins.at(node).src_node, invert);
    } else if (gu::type_op_of(node) == Ntype_op::Sub) {
      ++boxes;
      EXPECT_EQ(node.get_subnode_io(), retry.find_io("opaque"));
      EXPECT_FALSE(node.try_get_driver_pin(2).is_invalid());
    }
  }
  EXPECT_EQ(nots, 2U);
  EXPECT_EQ(boxes, 2U);
  hhds::GraphLibrary exceptional;
  EXPECT_THROW((void)flatten_hierarchy(top.get(), &exceptional, "flat", nullptr, false, {},
                                       [](std::string_view, uint64_t) -> bool { throw std::runtime_error("caller error"); }),
               std::runtime_error);
}

TEST_F(FlattenAdmission, RepeatedHierarchyChargesEveryInstanceAndStopsBeforeFullExpansion) {
  // A small definition DAG expands into 32 copies of the child. Work must be
  // charged per occurrence, not only once per distinct definition.
  auto root = child;
  for (unsigned depth = 0; depth < 5; ++depth) {
    auto parent = make_graph(source, "level" + std::to_string(depth));
    auto left = instance(*parent, root->get_io());
    auto right = instance(*parent, root->get_io());
    auto both = gu::create_typed_node(*parent, Ntype_op::And, 1);
    left.connect_sink(both.create_sink_pin(0));
    right.connect_sink(both.create_sink_pin(1));
    auto result = both.create_driver_pin(0);
    gu::set_ubits(result, 1);
    result.connect_sink(parent->get_output_pin("y"));
    root = parent;
  }
  hhds::GraphLibrary full;
  Flat_origin_map origins;
  uint64_t full_steps = 0, construction_steps = 0;
  ASSERT_TRUE(flatten_hierarchy(root.get(), &full, "flat", &origins, false, {}, [&](std::string_view stage, uint64_t work) {
    if (stage == "flatten-wire_edges" && !construction_steps) {
      construction_steps = full_steps;
    }
    full_steps += work;
    return true;
  }));
  ASSERT_EQ(origins.size(), 32U * 2U + 31U);
  ASSERT_GT(full_steps, 100U);
  hhds::GraphLibrary limited;
  Flat_origin_map partial;
  ASSERT_GT(construction_steps, 50U);
  uint64_t remaining = construction_steps / 2;
  bool refused = false;
  EXPECT_FALSE(flatten_hierarchy(root.get(), &limited, "flat", &partial, false, {}, [&](std::string_view, uint64_t work) {
    EXPECT_FALSE(refused);
    if (work > remaining) {
      refused = true;
      return false;
    }
    remaining -= work;
    return true;
  }));
  EXPECT_TRUE(refused);
  EXPECT_LT(partial.size(), origins.size());
}
}  // namespace
}  // namespace livehd::partition
