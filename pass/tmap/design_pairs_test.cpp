// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_pairs.hpp"

#include "cell.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "test_library.hpp"

namespace livehd::tmap {
namespace {
namespace gu = graph_util;

struct Example {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph;
  timing::fast::Report_inputs inputs;
  Match_library cells;

  explicit Example(const std::string& text) : cells(test::timed_library_of(text)) {
    inputs.liberty_text = text;
    inputs.sdc_text = "create_clock -name v -period 1000\nset_output_delay -clock v 0 [all_outputs]\n";
    inputs.io_load_ff = 1;
    inputs.time_unit_ps = 1;
    auto io = library.create_io("top");
    hhds::Port_id pid = 1;
    for (const auto* name : {"a", "b", "c", "d"}) {
      io->add_input(name, pid++);
    }
    io->add_output("x", pid++);
    io->add_output("y", pid);
    graph = io->create_graph();
  }

  void gate(std::string_view name, std::string_view out, std::vector<std::string> in) {
    for (uint32_t id = 0; id < cells.size(); ++id) {
      if (cells.gate(id).name == name) {
        auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
        auto decl = synth::declare_cell(library, cells.cells().type(id));
        node.set_subnode(decl.io);
        node.attr(hhds::attrs::name).set(std::string("old_") + std::string(out));
        for (size_t i = 0; i < in.size(); ++i) {
          graph->get_input_pin(in[i]).connect_sink(node.create_sink_pin(decl.input_names[i]));
        }
        auto pin = node.create_driver_pin(decl.output_name);
        gu::set_ubits(pin, 1);
        pin.connect_sink(graph->get_output_pin(out));
        return;
      }
    }
    FAIL() << name;
  }

  void check(const std::string& name, bool shared, const std::string& output = "Z0") const {
    const auto x = graph->get_output_pin("x").get_driver_pin();
    const auto y = graph->get_output_pin("y").get_driver_pin();
    ASSERT_FALSE(x.is_invalid() || y.is_invalid());
    EXPECT_NE(x, y);
    EXPECT_EQ(x.get_master_node() == y.get_master_node(), shared);
    if (shared) {
      EXPECT_EQ(x.get_master_node().get_subnode_io()->get_name(), name);
      EXPECT_EQ(x, x.get_master_node().get_driver_pin(output));
      EXPECT_EQ(gu::bits_of(x), 1);
      EXPECT_EQ(gu::bits_of(y), 1);
    }
  }
};

std::string two_outputs(const std::string& name, const std::vector<std::string>& pins, std::string f0, std::string f1, std::string flags = {}) {
  auto text = test::cell(name, 1, pins, f0);
  text.replace(text.find("pin(Y)"), 6, "pin(Z0)");
  text.insert(text.rfind('}'), "pin(Z1) { direction : output; function : \"" + f1 + "\"; }\n" + flags);
  return text;
}

TEST(DesignPairs, TwoIndependentLanesAndTwoSharedInputs) {
  for (int trial = 0; trial < 4; ++trial) {
    const bool shared = trial >= 2;
    const auto pins = shared ? std::vector<std::string>{"A", "B"} : std::vector<std::string>{"A", "B", "C", "D"};
    const auto expr = shared ? "!(A|B)" : trial ? "!(C|D)" : "!(C&D)";
    const auto name = shared ? "both" : trial ? "NR2MB2" : "ND2MB2";
    std::string text = test::rich_library();
    text.insert(text.rfind('}'), two_outputs(name, pins, trial == 1 ? "!(A|B)" : "!(A&B)", expr));
    Example e(text);
    e.gate(trial == 1 ? "NOR2" : "NAND2", "x", {"a", "b"});
    e.gate(trial ? "NOR2" : "NAND2", "y", trial == 2 ? std::vector<std::string>{"b", "a"} : std::vector<std::string>{"c", "d"});
    const auto stats = pack_design_pairs(e.library, "top", e.inputs, e.cells, {.timing = false});
    EXPECT_EQ(stats.logic, trial == 3 ? 0u : 1u);
    e.check(name, trial != 3);
    if (trial == 3) {
      continue;
    }
    const auto node = e.graph->get_output_pin("x").get_driver_pin().get_master_node();
    for (unsigned row = 0; row < 16; ++row) {
      unsigned bound = 0;
      for (unsigned i = 0; i < pins.size(); ++i) {
        const auto driver = node.get_sink_pin(pins[i]).get_driver_pin();
        const auto source = gu::pin_name_of(driver).front() - 'a';
        bound |= ((row >> source) & 1U) << i;
      }
      EXPECT_EQ(((*liberty::function_truth(trial == 1 ? "!(A|B)" : "!(A&B)", pins)) >> bound) & 1U, trial == 1 ? (row & 3) == 0 : (row & 3) != 3);
      EXPECT_EQ(((*liberty::function_truth(expr, pins)) >> bound) & 1U, shared ? (row & 3) == 0 : trial ? (row & 12) == 0 : (row & 12) != 12);
    }
  }
}

TEST(DesignPairs, SharedPinMustMatchBothLanesAfterPermutation) {
  for (bool common : {false, true}) {
    auto text = test::rich_library();
    text.insert(text.rfind('}'), two_outputs("shared", {"A", "B", "C"}, "!(A&B)", "!(B|C)"));
    Example e(text);
    e.gate("NAND2", "x", {"b", "a"});
    e.gate("NOR2", "y", {"c", common ? "b" : "d"});
    const auto stats = pack_design_pairs(e.library, "top", e.inputs, e.cells, {.timing = false});
    EXPECT_EQ(stats.logic, common ? 1u : 0u);
    e.check("shared", common);
    if (common) {
      const auto node = e.graph->get_output_pin("x").get_driver_pin().get_master_node();
      EXPECT_EQ(node.get_sink_pin("A").get_driver_pin(), e.graph->get_input_pin("a"));
      EXPECT_EQ(node.get_sink_pin("B").get_driver_pin(), e.graph->get_input_pin("b"));
      EXPECT_EQ(node.get_sink_pin("C").get_driver_pin(), e.graph->get_input_pin("c"));
      EXPECT_EQ(e.graph->get_input_pin("b").out_edges().size(), 1u);
    }
  }
}

TEST(DesignPairs, ExplicitBufferCannotBePackedIntoAFork) {
  auto text = test::rich_library();
  text.insert(text.rfind('}'), two_outputs("fork", {"I"}, "I", "I"));
  Example e(text);
  e.gate("BUF", "x", {"a"});
  e.gate("BUF", "y", {"a"});
  auto named = e.graph->get_output_pin("x").get_driver_pin().get_master_node();
  named.attr(attrs::user_cell).set({});
  const auto stats = pack_design_pairs(e.library, "top", e.inputs, e.cells, {.timing = false});
  EXPECT_EQ(stats.buffers, 0u);
  e.check("fork", false);
}

TEST(DesignPairs, SameAndOppositePhaseUseOneParentLoad) {
  for (unsigned trial = 0; trial < 6; ++trial) {
    auto text = test::rich_library();
    text.insert(text.rfind('}'), two_outputs("fork", {"I"}, trial == 1 ? "!I" : "I", "I",
                                             trial == 2   ? "dont_use : true;"
                                             : trial == 3 ? "is_isolation_cell : true;"
                                                          : ""));
    Example e(text);
    e.gate("BUF", "x", {"a"});
    e.gate(trial == 1 ? "INV" : "BUF", "y", {trial == 4 ? "b" : "a"});
    const auto stats = pack_design_pairs(e.library, "top", e.inputs, e.cells, {.timing = false, .available = [&](const auto&) { return trial != 5; }});
    EXPECT_EQ(stats.buffers, trial < 2 ? 1U : 0U);
    e.check("fork", trial < 2, trial == 1 ? "Z1" : "Z0");
    EXPECT_EQ(e.graph->get_input_pin("a").out_edges().size(), trial < 2 || trial == 4 ? 1U : 2U);
  }
}

TEST(DesignPairs, BothPhysicalOutputsMustMeetTheirOwnFanoutLimits) {
  for (bool second_fits : {false, true}) {
    auto text = test::rich_library();
    auto fork = two_outputs("fork", {"I"}, "I", "I");
    fork.insert(fork.find("pin(Z0) {") + 9, "max_fanout : 1; ");
    fork.insert(fork.find("pin(Z1) {") + 9, second_fits ? "max_fanout : 2; " : "max_fanout : 1; ");
    text.insert(text.rfind('}'), fork);
    Example e(text);
    e.gate("BUF", "x", {"a"});
    e.gate("BUF", "y", {"a"});
    e.graph->get_io()->add_output("side", 7);
    e.graph->get_output_pin("side").connect_driver(e.graph->get_output_pin("x").get_driver_pin());
    const auto stats = pack_design_pairs(e.library, "top", e.inputs, e.cells, {.timing = false});
    EXPECT_EQ(stats.buffers, second_fits ? 1U : 0U);
    e.check("fork", second_fits, "Z1");
    EXPECT_EQ(e.graph->get_output_pin("x").get_driver_pin(), e.graph->get_output_pin("side").get_driver_pin());
  }
}

TEST(DesignPairs, TimedForkRequiresBothArcsAndRollsBackBothLanesOnRegression) {
  for (unsigned trial = 0; trial < 3; ++trial) {
    auto text = test::sized_library();
    auto fork = test::timed_cell("fork", 1, 1, {"I"}, {1}, 0, "I");
    auto other = trial == 1 ? test::cell("other", 1, {"I"}, "I") : test::timed_cell("other", 1, 1, {"I"}, {trial == 2 ? 500. : 1.}, 0, "I");
    fork.replace(fork.find("pin(Y)"), 6, "pin(Z0)");
    other.replace(other.find("pin(Y)"), 6, "pin(Z1)");
    fork.replace(fork.rfind('}'), std::string::npos, other.substr(other.find("pin(Z1)")));
    text.insert(text.rfind('}'), fork);
    Example e(text);
    e.gate("BUFx1", "x", {"a"});
    e.gate("BUFx1", "y", {"a"});
    auto stats = pack_design_pairs(e.library, "top", e.inputs, e.cells, {});
    EXPECT_EQ(stats.buffers, trial == 0 ? 1U : 0U);
    EXPECT_EQ(stats.reverted, trial == 2);
    if (stats.reverted) {
      EXPECT_EQ(stats.lost, "setup");
      EXPECT_FLOAT_EQ(stats.wns, 500);  // with the pair
    }
    e.check("fork", trial == 0);
    EXPECT_EQ(e.graph->get_input_pin("a").out_edges().size(), trial == 0 ? 1U : 2U);
  }
}
}  // namespace
}  // namespace livehd::tmap
