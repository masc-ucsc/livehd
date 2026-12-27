// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "growth_budget.hpp"

#include "gtest/gtest.h"
#include "node_util.hpp"

namespace livehd::placement {
namespace {
auto instance(hhds::Graph& graph, const std::shared_ptr<hhds::GraphIO>& io) {
  auto node = graph_util::create_typed_node(graph, Ntype_op::Sub);
  node.set_subnode(io);
  return node;
}
TEST(GrowthBudget, SharedNestedColorsUseTheWholeDesignBudget) {
  physical::Technology tech;
  tech.macros["INV"].klass = "CORE";
  tech.macros["INV"].width = tech.macros["INV"].height = 1;
  hhds::GraphLibrary source, candidate;
  const auto inv = source.create_io("INV");
  const auto color = source.create_io("color")->create_graph();
  for (int i = 0; i < 2; ++i) {
    instance(*color, inv);
  }
  const auto wrapper = source.create_io("wrapper")->create_graph();
  for (int i = 0; i < 2; ++i) {
    instance(*wrapper, color->get_io());
  }
  const auto top = source.create_io("top")->create_graph();
  for (int i = 0; i < 2; ++i) {
    instance(*top, wrapper->get_io());
  }
  for (int i = 0; i < 292; ++i) {
    instance(*top, inv);
  }
  Growth_budget budget{physical_size(*top, tech)};
  ASSERT_EQ(budget.baseline.cells, 300U);
  ASSERT_DOUBLE_EQ(budget.baseline.area_um2, 300);
  const auto replacement = candidate.create_io("color")->create_graph();
  const auto replacement_inv = candidate.create_io("INV");
  for (int i = 0; i < 4; ++i) {
    instance(*replacement, replacement_inv);
  }
  // Doubling one color is legal when its four occurrences fit the shared 3%.
  auto proposed = physical_size(*top, tech, replacement.get());
  EXPECT_EQ(proposed.cells, 308U);
  EXPECT_TRUE(budget.allows(proposed));
  EXPECT_TRUE(budget.allows(proposed));  // Querying does not spend headroom.
  instance(*replacement, replacement_inv);
  proposed = physical_size(*top, tech, replacement.get());
  EXPECT_EQ(proposed.cells, 312U);
  EXPECT_FALSE(budget.allows(proposed));
  EXPECT_EQ(physical_size(*top, tech).cells, 300U);
}
TEST(GrowthBudget, SizingIsAdmittedAgainstItsShareSoBufferTreesKeepHeadroom) {
  Growth_budget budget;
  budget.baseline.cells = 1000;
  budget.baseline.area_um2 = 1000;
  budget.fraction = .10;
  Physical_size at_five;  // 5% growth in cells and area
  at_five.cells = 1050;
  at_five.area_um2 = 1050;
  Physical_size at_seven = at_five;  // 7%: above the sizing share (6%), below the whole allowance
  at_seven.cells = 1070;
  at_seven.area_um2 = 1070;
  EXPECT_TRUE(budget.allows(at_five));
  EXPECT_TRUE(budget.allows(at_five, sizing_growth_share));
  EXPECT_TRUE(budget.allows(at_seven));
  EXPECT_FALSE(budget.allows(at_seven, sizing_growth_share)) << "sizing must stop before the allowance is gone";
}
TEST(GrowthBudget, MasterSwapsRespectAreaAndMacrosCannotSubsidizeGrowth) {
  physical::Technology tech;
  for (const auto* name : {"INV", "BIG"}) {
    tech.macros[name].klass = "CORE";
    tech.macros[name].width = std::string_view(name) == "BIG" ? 2 : 1;
    tech.macros[name].height = 1;
  }
  tech.macros["RAM"].klass = "BLOCK";
  tech.macros["RAM"].width = tech.macros["RAM"].height = 1000;
  hhds::GraphLibrary library;
  const auto inv = library.create_io("INV");
  const auto top = library.create_io("top")->create_graph();
  const auto changed = instance(*top, inv);
  for (int i = 1; i < 10; ++i) {
    instance(*top, inv);
  }
  instance(*top, library.create_io("RAM"));
  Growth_budget budget{physical_size(*top, tech)};
  EXPECT_EQ(budget.baseline.cells, 10U);
  EXPECT_DOUBLE_EQ(budget.baseline.area_um2, 10);
  const auto candidate = physical_size(*top, tech, top.get(),
                                       {
                                           {changed.get_debug_nid(), "BIG"}
  });
  EXPECT_EQ(candidate.cells, 10U);
  EXPECT_DOUBLE_EQ(candidate.area_um2, 11);
  EXPECT_FALSE(budget.allows(candidate));
  EXPECT_EQ(changed.get_subnode_io()->get_name(), "INV");
}
TEST(GrowthBudget, OnlyRepeatersMayAlsoGrowWithTheMacros) {
  physical::Technology tech;
  tech.macros["BUF"] = {.width = 1, .height = 1, .klass = "CORE"};
  tech.macros["RAM"] = {.width = 10, .height = 20, .klass = "BLOCK"};
  tech.macros["PAD"] = {.width = 100, .height = 100, .klass = "PAD"};
  hhds::GraphLibrary library;
  const auto buf = library.create_io("BUF");
  const auto bank_io = library.create_io("bank");
  const auto bank = bank_io->create_graph();
  instance(*bank, library.create_io("RAM"));
  for (int i = 0; i < 10; ++i) {
    instance(*bank, buf);
  }
  const auto top = library.create_io("top")->create_graph();
  instance(*top, bank_io);
  instance(*top, bank_io);
  instance(*top, library.create_io("PAD"));
  Growth_budget budget{.baseline = physical_size(*top, tech), .fraction = .05, .electrical_fraction = .3};
  EXPECT_DOUBLE_EQ(budget.baseline.area_um2, 20);
  EXPECT_DOUBLE_EQ(budget.baseline.macro_um2, 400);
  EXPECT_DOUBLE_EQ(budget.repeater_fraction(), .3 + .05 * 400 / 20);
  for (int i = 0; i < 27; ++i) {  // 20 * (1 + .05 + .3 + 1) = 47 cells
    instance(*top, buf);
  }
  EXPECT_FALSE(budget.allows(physical_size(*top, tech)));
  budget.electrical = true;
  EXPECT_TRUE(budget.allows(physical_size(*top, tech)));
  instance(*top, buf);
  EXPECT_FALSE(budget.allows(physical_size(*top, tech)));
  EXPECT_DOUBLE_EQ((Growth_budget{.electrical_fraction = .3}.repeater_fraction()), .3);
}
TEST(GrowthBudget, ResetAndRailTreeBuffersAreNotGrowth) {
  physical::Technology tech;
  tech.macros["BUF"].klass = "CORE";
  tech.macros["BUF"].width = tech.macros["BUF"].height = 1;
  hhds::GraphLibrary library;
  const auto buf = library.create_io("BUF");
  const auto top = library.create_io("top")->create_graph();
  for (int i = 0; i < 10; ++i) {
    instance(*top, buf);
  }
  const Growth_budget budget{physical_size(*top, tech)};
  // The placement trees (the reset tree under synth.fanout.reset_max) mint
  // these names, flattened with or without a hierarchy prefix.
  for (const auto* name : {"__place_rsttree0", "u0.__place_rsttree3"}) {
    instance(*top, buf).set_name(name);
  }
  EXPECT_EQ(physical_size(*top, tech).cells, 10U);
  EXPECT_DOUBLE_EQ(physical_size(*top, tech).area_um2, 10);
  instance(*top, buf).set_name("g_place_rsttree");  // any other new cell is growth
  EXPECT_EQ(physical_size(*top, tech).cells, 11U);
  EXPECT_FALSE(budget.allows(physical_size(*top, tech)));
}
TEST(GrowthBudget, ClockTreeBuffersLeaveTheAllowanceToTheSignals) {
  physical::Technology tech;
  tech.macros["BUF"].klass = "CORE";
  tech.macros["BUF"].width = tech.macros["BUF"].height = 1;
  hhds::GraphLibrary library;
  const auto buf = library.create_io("BUF");
  const auto color = library.create_io("color")->create_graph();
  instance(*color, buf);
  const auto top = library.create_io("top")->create_graph();
  instance(*top, color->get_io());
  instance(*top, color->get_io());
  const Growth_budget budget{physical_size(*top, tech)};
  // The mark tells them apart, not the name: the tree sits in a color that is used twice.
  for (int i = 0; i < 5; ++i) {
    instance(*color, buf).attr(attrs::pcrs_clock_buffer).set({});
  }
  auto size = physical_size(*top, tech);
  EXPECT_EQ(size.cells, 2U);
  EXPECT_EQ(size.clock_cells, 10U);
  EXPECT_DOUBLE_EQ(size.clock_um2, 10);
  EXPECT_DOUBLE_EQ(budget.charged_area(size), 2);
  EXPECT_TRUE(budget.allows(size));
  instance(*top, buf).set_name("__pcrs_clk_0");
  EXPECT_FALSE(budget.allows(physical_size(*top, tech)));
}
TEST(GrowthBudget, TieCellsAreCountedThroughSharedHierarchyAndNeverCharged) {
  physical::Technology tech;
  for (const auto* name : {"BUF", "TIE"}) {
    tech.macros[name].klass = "CORE";
    tech.macros[name].width = tech.macros[name].height = 1;
  }
  hhds::GraphLibrary library;
  const auto buf = library.create_io("BUF"), tie = library.create_io("TIE");
  const auto color = library.create_io("color")->create_graph();
  instance(*color, buf).set_name("__place_tiehi_not_a_constant");
  instance(*color, tie).set_name("arbitrary_constant_name");
  const auto top = library.create_io("top")->create_graph();
  instance(*top, color->get_io());
  instance(*top, color->get_io());
  const std::set<std::string> constants{"TIE"};
  const auto baseline = physical_size(*top, tech, nullptr, {}, &constants);
  EXPECT_EQ(baseline.cells, 4U);
  EXPECT_EQ(baseline.constant_cells, 2U);
  EXPECT_DOUBLE_EQ(baseline.area_um2, 4);
  EXPECT_DOUBLE_EQ(baseline.constant_um2, 2);
  const Growth_budget budget{baseline};
  instance(*top, tie);
  const auto candidate = physical_size(*top, tech, nullptr, {}, &constants);
  EXPECT_EQ(candidate.cells, 5U);
  EXPECT_EQ(candidate.constant_cells, 3U);
  // Placement mints tie cells for the constant pins after the baseline: that is not growth.
  EXPECT_TRUE(budget.allows(candidate));
  EXPECT_DOUBLE_EQ(budget.charged_area(candidate), 2);
  instance(*top, buf);
  const auto grown = physical_size(*top, tech, nullptr, {}, &constants);
  EXPECT_EQ(grown.charged_cells(), 3U);
  EXPECT_FALSE(budget.allows(grown));
}
TEST(GrowthBudget, OnlyTheLeafNamesATreeBufferAndUpsizingIsGrowth) {
  physical::Technology tech;
  for (const auto* name : {"BUF", "BUF4"}) {
    tech.macros[name].klass = "CORE";
    tech.macros[name].width = std::string_view(name) == "BUF4" ? 4 : 1;
    tech.macros[name].height = 1;
  }
  hhds::GraphLibrary library;
  const auto buf = library.create_io("BUF");
  const auto top = library.create_io("top")->create_graph();
  for (int i = 0; i < 100; ++i) {
    instance(*top, buf);
  }
  Growth_budget budget{physical_size(*top, tech)};
  budget.tree_master_um2 = 1;
  // A repair buffer named after a tree buffer, and a tree prefix inside a
  // hierarchy segment, are ordinary cells.
  for (const auto* name : {"__place_rebuffer___place_rsttree0_1_0", "__place_rsttree0.u_mem.q", "a.b___place_rsttree"}) {
    auto candidate = physical_size(*top, tech);
    const auto cell = instance(*top, buf);
    cell.set_name(name);
    EXPECT_EQ(physical_size(*top, tech).cells, candidate.cells + 1) << name;
    cell.del_node();
  }
  const auto tree = instance(*top, buf);
  tree.set_name("u0.__place_rsttree0_2");
  auto size = physical_size(*top, tech);
  EXPECT_EQ(size.cells, 100U);
  EXPECT_EQ(size.tree_cells, 1U);
  EXPECT_DOUBLE_EQ(budget.charged_area(size), 100);
  // Upsizing it (a repair proposal) charges the area above the minted BUF:
  // 3 um2 fits the 3% budget, a second one does not.
  size = physical_size(*top, tech, top.get(),
                       {
                           {tree.get_debug_nid(), "BUF4"}
  });
  EXPECT_DOUBLE_EQ(budget.charged_area(size), 103);
  EXPECT_TRUE(budget.allows(size));
  const auto second = instance(*top, buf);
  second.set_name("__place_rsttree1_0");
  size = physical_size(*top, tech, top.get(),
                       {
                           {  tree.get_debug_nid(), "BUF4"},
                           {second.get_debug_nid(), "BUF4"}
  });
  EXPECT_EQ(size.cells, 100U);
  EXPECT_DOUBLE_EQ(budget.charged_area(size), 106);
  EXPECT_FALSE(budget.allows(size));
}
}  // namespace
}  // namespace livehd::placement
