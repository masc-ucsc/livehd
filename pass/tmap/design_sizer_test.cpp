// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_sizer.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "cell.hpp"
#include "cell_netlist.hpp"
#include "design_fanout.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "pass/timing/critical_targets.hpp"
#include "retime.hpp"
#include "test_library.hpp"

namespace {
using namespace livehd;
namespace gu = livehd::graph_util;

// The sized test library with `extra` cells.
std::string sized_with(const std::string& extra, int unit_ps) {
  auto text = tmap::test::sized_library(unit_ps);
  text.insert(text.rfind('}'), extra);
  return text;
}

// The sized test library (INVx1/x2/x4: 10 ps + 4/2/1 ps per fF, 1/2/4 fF pins, area 1/2/4) over a mapped graph
// library, with one virtual clock: inputs launch at 0, outputs are checked at the period with 100 fF behind them.
struct Design {
  hhds::GraphLibrary library;
  std::string text;
  tmap::Match_library cells;
  timing::fast::Report_inputs inputs;

  // `unit_ps`: a technology with that many times the delays, and a period to match.
  explicit Design(double period, bool select = true, const std::string& extra = "", int unit_ps = 1)
      : text(sized_with(extra, unit_ps)), cells(tmap::test::timed_library_of(text)) {
    inputs.liberty_text = text;
    inputs.sdc_text = std::format("create_clock -name v -period {}\n", period);
    inputs.io_load_ff = 100;
    inputs.time_unit_ps = unit_ps;
    if (select) {
      inputs.critical_targets = timing::fast::Critical_target_policy{10, 100};
    }
  }
  std::shared_ptr<hhds::GraphIO> declare(const std::string& name) {
    for (uint32_t id = 0; id < cells.size(); ++id) {
      if (cells.gate(id).name == name) {
        return synth::declare_cell(library, cells.cells().type(id)).io;
      }
    }
    throw std::runtime_error("no cell " + name);
  }
  auto cell(hhds::Graph& g, const std::string& type, const std::string& name) {
    auto node = gu::create_typed_node(g, Ntype_op::Sub);
    node.set_subnode(declare(type));
    node.attr(hhds::attrs::name).set(name);
    return node;
  }
  // a -> first -> second -> y
  std::shared_ptr<hhds::Graph> chain(const std::string& first, const std::string& second) {
    auto top = library.create_io("top");
    top->add_input("a", 1);
    top->add_output("y", 2);
    auto g = top->create_graph();
    const auto u1 = cell(*g, first, "g0_" + first), u2 = cell(*g, second, "g1_" + second);
    g->get_input_pin("a").connect_sink(u1.create_sink_pin("A"));
    u1.create_driver_pin("Y").connect_sink(u2.create_sink_pin("A"));
    u2.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
    return g;
  }
};

// Separate paths a -> first -> INVx1 -> z, one for each entry of `first`. `tap`: the first cell drives an output port as well.
std::shared_ptr<hhds::Graph> lanes(Design& d, const std::vector<std::string>& first, bool tap = false) {
  const auto top = d.library.create_io("top");
  auto graph = top->create_graph();
  hhds::Port_id port = 1;
  const auto output = [&](const std::string& name) {
    top->add_output(name, port++);
    return graph->get_output_pin(name);
  };
  for (size_t i = 0; i < first.size(); ++i) {
    const auto name = std::format("a{}", i);
    top->add_input(name, port++);
    const auto lead = d.cell(*graph, first[i], std::format("first{}_", i)), last = d.cell(*graph, "INVx1", std::format("last{}_", i));
    for (const auto pin : first[i].starts_with("NAND2") ? std::vector{"A", "B"} : std::vector{"A"}) {
      graph->get_input_pin(name).connect_sink(lead.create_sink_pin(pin));
    }
    const auto net = lead.create_driver_pin("Y");
    net.connect_sink(last.create_sink_pin("A"));
    if (tap) {
      net.connect_sink(output(std::format("y{}", i)));
    }
    last.create_driver_pin("Y").connect_sink(output(std::format("z{}", i)));
  }
  return graph;
}
void limit_load(Design& d, std::string_view cell, double most) {
  auto& lib = d.inputs.liberty_text;
  lib.insert(lib.find('{', lib.find("pin(Y)", lib.find(std::format("cell({})", cell)))) + 1, std::format(" max_capacitance : {}; ", most));
}

std::string cell_of(hhds::Graph& g, std::string_view prefix) {
  for (auto node : g.body().nodes()) {
    if (node.get_name().starts_with(prefix)) {
      const auto io = node.get_subnode_io();
      return io ? std::string{io->get_name()} : std::string{};
    }
  }
  return "?";
}
// a -> one module after the other, each with the inverters `first` and `last` -> y. `strong`: the module with a larger last one.
void modules(Design& d, std::initializer_list<std::string> names, const std::string& strong = "") {
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_output("y", 2);
  const auto g = top->create_graph();
  auto prev = g->get_input_pin("a");
  for (const auto& name : names) {
    auto stage = d.library.create_io(name);
    stage->add_input("a", 1);
    stage->add_output("y", 2);
    const auto sg = stage->create_graph();
    const auto a = d.cell(*sg, "INVx1", "first");
    const auto b = d.cell(*sg, name == strong ? "INVx2" : "INVx1", "last");
    sg->get_input_pin("a").connect_sink(a.create_sink_pin("A"));
    a.create_driver_pin("Y").connect_sink(b.create_sink_pin("A"));
    b.create_driver_pin("Y").connect_sink(sg->get_output_pin("y"));
    auto node = gu::create_typed_node(*g, Ntype_op::Sub);
    node.set_subnode(stage);
    node.attr(hhds::attrs::name).set("u" + name);
    prev.connect_sink(node.create_sink_pin(1));
    prev = node.create_driver_pin(2);
  }
  prev.connect_sink(g->get_output_pin("y"));
}
double area_of(hhds::Graph& g, const tmap::Match_library& cells) {
  double sum = 0;
  for (auto node : g.body().nodes()) {
    const auto io = node.get_subnode_io();
    for (uint32_t id = 0; io && id < cells.size(); ++id) {
      sum += cells.gate(id).name == io->get_name() ? cells.gate(id).area : 0;
    }
  }
  return sum;
}
}  // namespace

TEST(DesignSizer, SizingOrderMatchesIndexedTargets) {
  Design d(300);
  const auto graph = d.chain("INVx1", "INVx1");
  timing::fast::Synth_timing timed(*graph, d.inputs);
  for (const int percent : {0, 50, 100}) {
    auto policy = *d.inputs.critical_targets;
    policy.max_cell_percent = percent;
    const auto indexed = timing::select_critical_targets(timed.engine(), timed.bound(), policy);
    const auto ranked = timing::rank_critical_cells(timed.engine(), timed.bound(), policy);
    EXPECT_EQ(ranked.population(), 2u);
    EXPECT_EQ(ranked.candidates(), 2u);
    EXPECT_EQ(ranked.population(), indexed.population());
    EXPECT_EQ(ranked.candidates(), indexed.candidates());
    ASSERT_EQ(ranked.cells().size(), indexed.cells().size());
    ASSERT_EQ(ranked.cells().size(), percent / 50u);
    for (size_t i = 0; i < ranked.cells().size(); ++i) {
      const auto& cell = indexed.cells()[i];
      EXPECT_EQ(indexed.find(indexed.instance_name(cell)), &cell);
      EXPECT_EQ(ranked.cells()[i].node, cell.node);
      EXPECT_EQ(ranked.cells()[i].slack_ps, cell.slack_ps);
      EXPECT_EQ(ranked.cells()[i].score, cell.score);
    }
  }
}

TEST(DesignSizer, ReuseCellsButRebindConstraintsAndCheckBothCorners) {
  Design d(300);
  const auto graph = d.chain("INVx1", "INVx1");
  d.inputs.library_cache = std::make_shared<timing::fast::Synth_library_cache>();
  timing::fast::Synth_timing first(*graph, d.inputs);
  d.inputs.sdc_text = "create_clock -name v -period 350\n";
  timing::fast::Synth_timing second(*graph, d.inputs);
  EXPECT_EQ(&first.bound().netlist->types(), &second.bound().netlist->types());
  EXPECT_NEAR(second.engine().wns() - first.engine().wns(), 50, 0.01);
  d.inputs.liberty_text += " ";
  timing::fast::Synth_timing changed(*graph, d.inputs);
  EXPECT_NE(&changed.bound().netlist->types(), &first.bound().netlist->types());
  d.inputs.hold_liberty_text = d.text;
  d.inputs.hold_corner_name = "early";
  timing::fast::Synth_timing hold(*graph, d.inputs);
  EXPECT_NE(&hold.bound().netlist->types(), &changed.bound().netlist->types());
  EXPECT_NEAR(first.engine().wns(), -124, 0.5);
  EXPECT_FALSE(hold.bound().netlist->types().model().default_arcs);
  d.inputs.model.default_arcs = true;
  timing::fast::Synth_timing every_arc(*graph, d.inputs);
  EXPECT_TRUE(every_arc.bound().netlist->types().model().default_arcs);
}

TEST(DesignSizer, AViolatingPathTakesTheSmallestSizeThatMeetsIt) {
  // 14 + 410 ps against 300: the last inverter drives 100 fF. x2 meets it (18 + 210); x4 would only add slack.
  Design d(300);
  const auto g = d.chain("INVx1", "INVx1");
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
  EXPECT_EQ(stats.population, 2u);
  EXPECT_EQ(stats.violating, 2u);
  EXPECT_NEAR(stats.wns_before_ps, 300 - 424, 0.5);
  EXPECT_NEAR(stats.wns_after_ps, 300 - 228, 0.5);
  EXPECT_EQ(stats.upsized, 1u);
  EXPECT_EQ(stats.downsized, 0u);
  EXPECT_DOUBLE_EQ(stats.area_after, stats.area_before + 1);
  EXPECT_EQ(cell_of(*g, "g0_"), "INVx1");
  EXPECT_EQ(cell_of(*g, "g1_"), "INVx2");
  bool renamed = false;
  for (auto node : g->body().nodes()) {
    renamed |= node.get_name() == "g1_INVx2";
  }
  EXPECT_TRUE(renamed);
}

TEST(DesignSizer, LocalSizingReordersTheWindowAndLeavesSlackAlone) {
  Design d(300);
  auto top = d.library.create_io("top");
  for (unsigned i = 0; i < 3; ++i) {
    top->add_input(std::format("a{}", i), i + 1);
    top->add_output(std::format("y{}", i), i + 4);
  }
  auto g = top->create_graph();
  for (unsigned i = 0; i < 3; ++i) {
    auto gate = d.cell(*g, i == 0 ? "INVx1" : "INVx4", std::format("path{}", i));
    g->get_input_pin(std::format("a{}", i)).connect_sink(gate.create_sink_pin("A"));
    gate.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
  }
  // A loses to load. B is already at maximum drive but launches late. C has plenty of slack.
  d.inputs.sdc_text += "set_input_delay -clock v 200 [get_ports a1]\n";
  const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
  EXPECT_FALSE(sized.reverted) << sized.lost;
  EXPECT_EQ(sized.paths_checked, 2u);
  EXPECT_EQ(sized.left_window, 1u);
  EXPECT_EQ(sized.entered_window, 1u);
  EXPECT_EQ(sized.upsized, 1u);
  EXPECT_EQ(sized.downsized, 0u);
  EXPECT_GT(sized.wns_after_ps, sized.wns_before_ps);
  EXPECT_EQ(cell_of(*g, "path1"), "INVx4");
  EXPECT_EQ(cell_of(*g, "path2"), "INVx4");
  timing::fast::Synth_timing fresh(*g, d.inputs);
  EXPECT_FLOAT_EQ(sized.wns_after_ps, fresh.engine().wns());
}

TEST(DesignSizer, FrozenSweepsReopenTheWindowWithoutTimingEveryStep) {
  for (const unsigned k : {1u, 2u, 4u}) {
    Design d(300);
    auto io = d.library.create_io("top");
    for (unsigned i = 0; i < 3; ++i) {
      io->add_input(std::format("a{}", i), i + 1);
      io->add_output(std::format("y{}", i), i + 4);
    }
    auto g = io->create_graph();
    for (unsigned i = 0; i < 3; ++i) {
      auto gate = d.cell(*g, i == 0 ? "INVx1" : "INVx4", std::format("path{}", i));
      g->get_input_pin(std::format("a{}", i)).connect_sink(gate.create_sink_pin("A"));
      gate.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
    }
    d.inputs.sdc_text += "set_input_delay -clock v 200 [get_ports a1]\n";
    const auto s = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true, .frozen_sweeps = k, .frozen_sample = true});
    EXPECT_EQ(s.left_window, 1u);
    EXPECT_EQ(s.entered_window, 1u);
    EXPECT_EQ(s.trials, 0u);
    EXPECT_EQ(s.frozen.moves, std::min(2u, k));
    EXPECT_EQ(s.frozen.evaluations, 1u);
    EXPECT_EQ(s.frozen.agree, 1u);
    EXPECT_EQ(s.frozen.rejected, 0u);
    EXPECT_EQ(cell_of(*g, "path0"), k == 1 ? "INVx2" : "INVx4");
    EXPECT_EQ(cell_of(*g, "path2"), "INVx4");
    timing::fast::Synth_timing fresh(*g, d.inputs);
    EXPECT_FLOAT_EQ(s.wns_after_ps, fresh.engine().wns());
  }
}

TEST(DesignSizer, CandidateSearchUsesLateEndpointsAndLeavesHandoffSeparate) {
  using Search = tmap::Candidate_sizing;
  const auto run = [](unsigned width, double period, Search search, bool realized = false) {
    Design d(period);
    auto top = d.library.create_io("top");
    auto graph = top->create_graph();
    for (unsigned i = 0; i < width; ++i) {
      const auto a = std::format("a{}", i), y = std::format("y{}", i);
      top->add_input(a, 2 * i + 1);
      top->add_output(y, 2 * i + 2);
      auto gate = d.cell(*graph, "INVx1", std::format("u{}", i));
      graph->get_input_pin(a).connect_sink(gate.create_sink_pin("A"));
      gate.create_driver_pin("Y").connect_sink(graph->get_output_pin(y));
    }
    auto result = tmap::size_design(d.library, "top", d.inputs, d.cells, {.realized = realized, .candidate = search});
    timing::fast::Synth_timing check(*graph, d.inputs);
    EXPECT_FLOAT_EQ(result.wns_after_ps, check.engine().wns());
    EXPECT_FLOAT_EQ(result.tns_after_ps, check.engine().tns());
    return result;
  };
  const auto paths = run(32, 300, Search::bounded);
  EXPECT_TRUE(paths.bounded_candidate);
  EXPECT_FALSE(paths.batch_candidate);
  EXPECT_EQ(paths.late_endpoints, 32u);
  EXPECT_GT(paths.paths_checked, 0u);
  EXPECT_EQ(paths.upsized, 32u);
  const auto dense = run(33, 300, Search::bounded);
  EXPECT_TRUE(dense.batch_candidate);
  EXPECT_EQ(dense.frozen.evaluations, 1u);
  EXPECT_EQ(dense.trials, 0u);
  EXPECT_EQ(dense.upsized, 33u);
  EXPECT_GE(dense.wns_after_ps, 0);
  const auto on_time = run(33, 420, Search::bounded);
  EXPECT_EQ(on_time.late_endpoints, 0u);
  EXPECT_EQ(on_time.trials, 0u);
  EXPECT_EQ(on_time.sweeps, 0u);
  EXPECT_FALSE(run(33, 300, Search::bounded, true).bounded_candidate);
  const auto small = run(33, 300, Search::automatic);
  EXPECT_FALSE(small.bounded_candidate);
  EXPECT_EQ(small.trials, run(33, 300, Search::full).trials);
}

TEST(DesignSizer, CandidateSearchCountsIndependentDriverChoices) {
  Design d(300);
  auto top = d.library.create_io("top"), word = d.library.create_io("word");
  word->add_input("a", 1);
  word->add_output("y", 2);
  auto body = word->create_graph();
  const auto gate = d.cell(*body, "INVx1", "shared");
  body->get_input_pin("a").connect_sink(gate.create_sink_pin("A"));
  gate.create_driver_pin("Y").connect_sink(body->get_output_pin("y"));
  auto graph = top->create_graph();
  for (unsigned i = 0; i < 48; ++i) {
    const auto a = std::format("a{}", i), y = std::format("y{}", i);
    top->add_input(a, 2 * i + 1);
    top->add_output(y, 2 * i + 2);
    auto inst = gu::create_typed_node(*graph, Ntype_op::Sub);
    inst.set_subnode(word);
    inst.attr(hhds::attrs::name).set(std::format("u{}", i));
    graph->get_input_pin(a).connect_sink(inst.create_sink_pin(1));
    inst.create_driver_pin(2).connect_sink(graph->get_output_pin(y));
  }
  const auto s = tmap::size_design(d.library, "top", d.inputs, d.cells, {.candidate = tmap::Candidate_sizing::bounded});
  EXPECT_EQ(s.late_endpoints, 48u);
  EXPECT_FALSE(s.batch_candidate);
  EXPECT_EQ(s.paths_checked, 1u);
  EXPECT_EQ(s.upsized, 1u);
  EXPECT_EQ(s.occurrences, 48u);
  EXPECT_GE(s.wns_after_ps, 0);
  timing::fast::Synth_timing check(*graph, d.inputs);
  EXPECT_FLOAT_EQ(s.wns_after_ps, check.engine().wns());
  EXPECT_FLOAT_EQ(s.tns_after_ps, check.engine().tns());
}

TEST(DesignSizer, AutomaticSearchCountsBoundPinsIndependentlyOfWorkLimit) {
  // A small definition can dominate sizing when timing expands it at
  // every occurrence. A tiny explicit budget must still select the same
  // algorithm, and running out of work cannot skip the timing check.
  Design d(300);
  auto top = d.library.create_io("top"), word = d.library.create_io("word");
  word->add_input("a", 1);
  word->add_output("y", 2);
  auto body = word->create_graph();
  auto input = body->get_input_pin("a");
  for (unsigned i = 0; i < 336; ++i) {
    auto gate = d.cell(*body, "INVx1", std::format("g{}", i));
    input.connect_sink(gate.create_sink_pin("A"));
    input = gate.create_driver_pin("Y");
  }
  input.connect_sink(body->get_output_pin("y"));
  top->add_input("a", 1);
  auto graph = top->create_graph();
  for (unsigned i = 0; i < 64; ++i) {
    const auto y = std::format("y{}", i);
    top->add_output(y, i + 2);
    auto inst = gu::create_typed_node(*graph, Ntype_op::Sub);
    inst.set_subnode(word);
    inst.attr(hhds::attrs::name).set(std::format("u{}", i));
    graph->get_input_pin("a").connect_sink(inst.create_sink_pin(1));
    inst.create_driver_pin(2).connect_sink(graph->get_output_pin(y));
  }
  const auto s = tmap::size_design(d.library, "top", d.inputs, d.cells, {.work = {.minimum = 1}, .candidate = tmap::Candidate_sizing::automatic});
  EXPECT_TRUE(s.bounded_candidate);
  EXPECT_TRUE(s.work_limited);
  EXPECT_EQ(s.work_limit, 1u);
  timing::fast::Synth_timing check(*graph, d.inputs);
  EXPECT_FLOAT_EQ(s.wns_after_ps, check.engine().wns());
  EXPECT_FLOAT_EQ(s.tns_after_ps, check.engine().tns());
}

TEST(DesignSizer, RejectedCandidateBatchesUseBoundedPathRepair) {
  for (bool deferred : {false, true}) {
    Design d(300, true,
             tmap::test::timed_cell("light", 1, 1, {"A", "B"}, {10, 10}, 4, "A|B") + tmap::test::timed_cell("heavy", 2, 2, {"A", "B"}, {300, 300}, 2, "A|B"));
    if (deferred) {
      d.inputs.virtual_input_buffer = "BUFx1";
      d.inputs.virtual_input_fanout = 64;
      d.inputs.virtual_data_limits
          = [](const auto& bound, const auto&) { return timing::fast::Report_inputs::Data_limits{.caps = std::vector<uint32_t>(bound.netlist->nets(), 64)}; };
    }
    auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_input("b", 2);
    auto graph = io->create_graph();
    for (unsigned i = 0; i < 33; ++i) {
      const auto name = std::format("y{}", i);
      io->add_output(name, i + 3);
      const auto gate = d.cell(*graph, "light", std::format("u{}", i));
      graph->get_input_pin("a").connect_sink(gate.create_sink_pin("A"));
      graph->get_input_pin("b").connect_sink(gate.create_sink_pin("B"));
      gate.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
    }
    const auto s = tmap::size_design(d.library, "top", d.inputs, d.cells, {.candidate = tmap::Candidate_sizing::bounded});
    EXPECT_TRUE(s.batch_candidate);
    EXPECT_GT(s.frozen.rejected, 0u);
    EXPECT_EQ(s.paths_checked, deferred ? 4u : 32u);
    EXPECT_EQ(s.upsized, 0u);
    EXPECT_FLOAT_EQ(s.wns_before_ps, s.wns_after_ps);
    EXPECT_FLOAT_EQ(s.tns_before_ps, s.tns_after_ps);
  }
}

TEST(DesignSizer, FrozenBatchRejectsABadSlopePredictionWithoutRebuilding) {
  // The stronger master has a better load slope but higher intrinsic delay.
  Design d(300, true,
           tmap::test::timed_cell("light", 1, 1, {"A", "B"}, {10, 10}, 4, "A|B") + tmap::test::timed_cell("heavy", 2, 2, {"A", "B"}, {300, 300}, 2, "A|B"));
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  io->add_input("b", 2);
  io->add_output("y", 3);
  auto g = io->create_graph();
  const auto gate = d.cell(*g, "light", "test");
  g->get_input_pin("a").connect_sink(gate.create_sink_pin("A"));
  g->get_input_pin("b").connect_sink(gate.create_sink_pin("B"));
  gate.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  const auto s = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true, .frozen_sweeps = 1});
  EXPECT_EQ(s.frozen.moves, 1u);
  EXPECT_EQ(s.frozen.screened, 1u);
  EXPECT_EQ(s.frozen.evaluations, 0u);
  EXPECT_FLOAT_EQ(s.wns_before_ps, s.wns_after_ps);
  EXPECT_EQ(cell_of(*g, "test"), "light");
}

TEST(DesignSizer, FrozenRetryIsolatesAHoldViolationAndKeepsTheOtherPath) {
  Design d(300);
  d.inputs.sdc_text += "set_output_delay -clock v -max 0 [all_outputs]\nset_output_delay -clock v -min -250 [get_ports y]\n";
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  io->add_input("b", 2);
  io->add_output("y", 3);
  io->add_output("z", 4);
  auto g = io->create_graph();
  for (const auto& [input, output] : {
           std::pair{"a", "y"},
           std::pair{"b", "z"}
  }) {
    auto gate = d.cell(*g, "INVx1", input);
    g->get_input_pin(input).connect_sink(gate.create_sink_pin("A"));
    gate.create_driver_pin("Y").connect_sink(g->get_output_pin(output));
  }
  const auto s = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true, .frozen_sweeps = 2});
  EXPECT_EQ(s.frozen.rejected, 1u);
  EXPECT_EQ(s.frozen.retries, 1u);
  EXPECT_EQ(cell_of(*g, "a"), "INVx1");
  EXPECT_EQ(cell_of(*g, "b"), "INVx2");
  EXPECT_FLOAT_EQ(s.wns_before_ps, s.wns_after_ps);
  EXPECT_GT(s.tns_after_ps, s.tns_before_ps);
  timing::fast::Synth_timing fresh(*g, d.inputs);
  EXPECT_FLOAT_EQ(s.tns_after_ps, fresh.engine().tns());
}

TEST(DesignSizer, FrozenVisitLimitStillValidatesEveryOccurrence) {
  Design d(300);
  auto io = d.library.create_io("top"), sub = d.library.create_io("sub");
  sub->add_input("a", 1);
  sub->add_output("y", 2);
  auto inner = sub->create_graph();
  const auto gate = d.cell(*inner, "INVx1", "shared");
  inner->get_input_pin("a").connect_sink(gate.create_sink_pin("A"));
  gate.create_driver_pin("Y").connect_sink(inner->get_output_pin("y"));
  io->add_input("a", 1);
  io->add_output("y", 2);
  io->add_output("z", 3);
  auto g = io->create_graph();
  for (const auto name : {"y", "z"}) {
    auto inst = gu::create_typed_node(*g, Ntype_op::Sub);
    inst.set_subnode(sub);
    inst.attr(hhds::attrs::name).set(name);
    g->get_input_pin("a").connect_sink(inst.create_sink_pin(1));
    inst.create_driver_pin(2).connect_sink(g->get_output_pin(name));
  }
  // The work ledger also charges the initial WNS, TNS and band queries.
  // Leave one unit after these queries, less than the two occurrences.
  const auto setup = tmap::size_design(d.library, "top", d.inputs, d.cells, {.admit = [] { return false; }, .local_logic = true, .frozen_sweeps = 4});
  ASSERT_TRUE(setup.stopped);
  ASSERT_EQ(setup.frozen.visits, 0u);
  const auto s = tmap::size_design(d.library, "top", d.inputs, d.cells, {.work = {.minimum = setup.timing_work + 1}, .local_logic = true, .frozen_sweeps = 4});
  EXPECT_TRUE(s.work_limited);
  EXPECT_EQ(s.frozen.visits, 1u);
  EXPECT_EQ(s.frozen.evaluations, 1u);
  EXPECT_EQ(s.upsized, 1u);
  EXPECT_EQ(s.occurrences, 2u);
  EXPECT_EQ(cell_of(*inner, "shared"), "INVx2");
  timing::fast::Synth_timing fresh(*g, d.inputs);
  EXPECT_FLOAT_EQ(s.wns_after_ps, fresh.engine().wns());
}

TEST(DesignSizer, FrozenHandoffSpendsOnlySlackOffTheCriticalPath) {
  Design d(900);
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  io->add_input("b", 2);
  io->add_output("y", 3);
  io->add_output("z", 4);
  auto g = io->create_graph();
  for (const auto& [input, output] : {
           std::pair{"a", "y"},
           std::pair{"b", "z"}
  }) {
    auto gate = d.cell(*g, "INVx4", input);
    g->get_input_pin(input).connect_sink(gate.create_sink_pin("A"));
    gate.create_driver_pin("Y").connect_sink(g->get_output_pin(output));
  }
  d.inputs.sdc_text += "set_input_delay -clock v 810 [get_ports a]\n";
  const auto s = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true, .frozen_sweeps = 2, .frozen_handoff = true});
  EXPECT_EQ(cell_of(*g, "a"), "INVx4");
  EXPECT_EQ(cell_of(*g, "b"), "INVx1");
  EXPECT_FLOAT_EQ(s.wns_before_ps, s.wns_after_ps);
  EXPECT_LT(s.area_after, s.area_before);
}

TEST(DesignSizer, AFrozenBatchMayCostAPathThatIsFarFromTheWorst) {
  // Stronger cells on the way to y load the driver that the way to z shares, which costs z 1 ps. That is no reason to refuse the batch
  // while z passes, or misses by much less than y. Only a clock of its own must not fail more for it.
  for (const std::string_view other : {"passes", "late", "clock_passes", "clock_late"}) {
    SCOPED_TRACE(other);
    Design d(60);
    d.inputs.io_load_ff = 40;
    const bool late = other.ends_with("late");
    if (other.starts_with("clock")) {
      d.inputs.sdc_text += std::format(
          "create_clock -name w -period {}\nset_output_delay -clock v 0 [get_ports y]\nset_output_delay -clock w 0 [get_ports z]\n", late ? 28 : 1000);
    } else if (late) {
      d.inputs.sdc_text += "set_output_delay -clock v 50 [get_ports z]\n";
    }
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_output("y", 2);
    io->add_output("z", 3);
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "INVx4", "root"), slow = d.cell(*graph, "INVx1", "slow_"), last = d.cell(*graph, "INVx1", "last_");
    graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    const auto net = root.create_driver_pin("Y");
    net.connect_sink(slow.create_sink_pin("A"));
    net.connect_sink(graph->get_output_pin("z"));
    slow.create_driver_pin("Y").connect_sink(last.create_sink_pin("A"));
    last.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true, .frozen_sweeps = 1});
    const bool shared = other != "clock_late";
    EXPECT_FALSE(sized.reverted) << sized.lost;
    EXPECT_EQ(sized.frozen.rejected, shared ? 0u : 1u);
    EXPECT_NE(cell_of(*graph, "last_"), "INVx1");
    EXPECT_EQ(cell_of(*graph, "slow_") != "INVx1", shared);
    timing::fast::Synth_timing fresh(*graph, d.inputs);
    EXPECT_FLOAT_EQ(sized.wns_after_ps, fresh.engine().wns());
  }
}

TEST(DesignSizer, AFrozenSweepGoesOnWhereTheCellCeilingEndedTheLastOne) {
  // Eight inverters in a row, 100 fF behind each. One may change in a sweep, and three batches of `sweeps` sweeps are allowed.
  for (const unsigned sweeps : {1u, 2u}) {
    SCOPED_TRACE(sweeps);
    Design d(300);
    d.inputs.critical_targets->max_cell_percent = 10;
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    const auto graph = io->create_graph();
    auto from = graph->get_input_pin("a");
    for (int i = 0; i < 8; ++i) {
      const auto y = std::format("y{}", i);
      io->add_output(y, static_cast<hhds::Port_id>(i + 2));
      const auto gate = d.cell(*graph, "INVx1", std::format("g{}", i));
      from.connect_sink(gate.create_sink_pin("A"));
      from = gate.create_driver_pin("Y");
      from.connect_sink(graph->get_output_pin(y));
    }
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true, .frozen_sweeps = sweeps});
    EXPECT_EQ(sized.frozen.epochs, 3u);
    EXPECT_EQ(sized.frozen.moves, 3 * sweeps);
    EXPECT_EQ(sized.upsized, 3 * sweeps);
  }
}

TEST(DesignSizer, LocalSizingRewardsOneOfTwoTiedEndpoints) {
  Design d(300);
  d.inputs.critical_targets->max_cell_percent = 50;
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_output("y", 2);
  top->add_output("z", 3);
  auto g = top->create_graph();
  for (const auto name : {"y", "z"}) {
    const auto gate = d.cell(*g, "INVx1", name);
    g->get_input_pin("a").connect_sink(gate.create_sink_pin("A"));
    gate.create_driver_pin("Y").connect_sink(g->get_output_pin(name));
  }
  // A refusal leaves a second eligible endpoint in the queue. Stop immediately.
  unsigned calls = 0;
  const auto refuse = [&] {
    ++calls;
    return false;
  };
  const auto stopped = tmap::size_design(d.library, "top", d.inputs, d.cells, {.admit = refuse, .local_logic = true});
  ASSERT_TRUE(stopped.stopped);
  EXPECT_EQ(calls, 1u);
  EXPECT_EQ(stopped.trials, 0u);
  const auto result = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
  ASSERT_FALSE(result.reverted);
  EXPECT_EQ(result.upsized, 1u);
  EXPECT_FLOAT_EQ(result.wns_before_ps, result.wns_after_ps);
  EXPECT_GT(result.tns_after_ps, result.tns_before_ps);
  EXPECT_EQ(result.left_window, 1u);
  timing::fast::Synth_timing fresh(*g, d.inputs);
  EXPECT_FLOAT_EQ(result.tns_after_ps, fresh.engine().tns());
}

TEST(DesignSizer, LocalSizingTriesSeveralCellsOfAPathBeforeTheStrengthsOfOne) {
  // a -> g0 -> g1 -> g2, with 100 fF behind the first two and 400 fF behind the last. The five strengths of the last one gain most.
  Design d(300, true, tmap::test::timed_cell("INVx8", 8, 8, {"A"}, {10}, .5, "!A") + tmap::test::timed_cell("INVx16", 16, 16, {"A"}, {10}, .25, "!A"));
  const auto io = d.library.create_io("top");
  io->add_input("a", 1);
  const auto graph = io->create_graph();
  auto from = graph->get_input_pin("a");
  int port = 2;
  for (int i = 0; i < 3; ++i) {
    const auto gate = d.cell(*graph, "INVx1", std::format("g{}", i));
    from.connect_sink(gate.create_sink_pin("A"));
    from = gate.create_driver_pin("Y");
    for (int load = 0; load < (i == 2 ? 4 : 1); ++load) {
      const auto name = std::format("y{}_{}", i, load);
      io->add_output(name, static_cast<hhds::Port_id>(port++));
      from.connect_sink(graph->get_output_pin(name));
    }
  }
  const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
  EXPECT_FALSE(sized.reverted) << sized.lost;
  EXPECT_EQ(sized.upsized, 3u);
}

TEST(DesignSizer, LocalSizingGoesOnWhileEquallyLatePathsImprove) {
  // The worst slack moves with the last of these paths. The deficit tells that the ones before it were worth their trials, and a
  // cell ceiling in between does not undo them.
  constexpr unsigned count = 80;
  for (const int share : {100, 10}) {
    SCOPED_TRACE(share);
    Design d(300);
    d.inputs.critical_targets->max_cell_percent = share;
    lanes(d, std::vector<std::string>(count, "INVx1"));
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
    EXPECT_FALSE(sized.reverted) << sized.lost;
    EXPECT_EQ(sized.upsized, share == 100 ? count : 2 * count / 10);
    EXPECT_LT(sized.trials, 10u);
    EXPECT_GT(sized.tns_after_ps, sized.tns_before_ps);
    EXPECT_EQ(sized.wns_after_ps > sized.wns_before_ps, share == 100);
  }
}

TEST(DesignSizer, AChangeThatDoesNotHelpLeavesTheOthersOfItsSet) {
  // Every stronger inverter loads the buffer on one of these paths past its limit.
  Design d(300);
  limit_load(d, "BUFx1", 1.5);
  const auto graph = lanes(d, {"INVx1", "BUFx1", "INVx1", "INVx1"});
  const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
  EXPECT_FALSE(sized.reverted) << sized.lost;
  EXPECT_EQ(sized.upsized, 3u);
  EXPECT_EQ(cell_of(*graph, "last0_"), "INVx2");  // most of what INVx4 would save
  EXPECT_EQ(cell_of(*graph, "last1_"), "INVx1");
  EXPECT_LT(sized.trials, 8u);
}

TEST(DesignSizer, TheFirstOfManyEqualPathsShowWhichCellToChange) {
  // The second cell of a path has the better estimate, but every stronger one loads the first cell past its limit.
  constexpr unsigned count = 64;
  Design d(700);
  limit_load(d, "NAND2x1", 101.5);
  lanes(d, std::vector<std::string>(count, "NAND2x1"), true);
  const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
  EXPECT_FALSE(sized.reverted) << sized.lost;
  EXPECT_EQ(sized.upsized, count);
  EXPECT_LT(sized.trials, count / 2);
  EXPECT_GE(sized.wns_after_ps, 0);
}

TEST(DesignSizer, LocalSizingSpendsLittleWhereTheWorstSlackCannotGain) {
  // Every clock is met, or the latest path has nothing left to try because its buffer cannot drive a stronger inverter.
  constexpr unsigned count = 80;
  for (const bool met : {false, true}) {
    SCOPED_TRACE(met);
    Design d(met ? 440 : 300);
    limit_load(d, "BUFx1", 1.5);
    std::vector<std::string> first(count, "INVx1");
    if (!met) {
      first.front() = "BUFx1";
    }
    lanes(d, first);
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
    EXPECT_FALSE(sized.reverted) << sized.lost;
    EXPECT_EQ(sized.wns_before_ps >= 0, met);
    EXPECT_GE(sized.paths_checked, 32u);
    EXPECT_LT(sized.upsized, count - 1);
  }
}

TEST(DesignSizer, OnlyAcceptedEditsAreTimedFromScratchAgain) {
  for (const bool helps : {false, true}) {
    SCOPED_TRACE(helps);
    Design d(300);
    if (!helps) {  // every stronger inverter loads the buffer in front of it past this limit
      auto& lib = d.inputs.liberty_text;
      lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(BUFx1)"))) + 1, " max_capacitance : 1.5; ");
    }
    d.chain("BUFx1", "INVx1");
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
    EXPECT_GT(sized.trials, 0u);
    EXPECT_EQ(sized.upsized, helps ? 1u : 0u);
    EXPECT_EQ(sized.evaluations, helps ? 2u : 1u);
  }
}

TEST(DesignSizer, LocalSizingWorksOnAPathThatIsOverALimitAlready) {
  // The edge at the input is slower than every inverter allows, so no strength ends that violation. A stronger first gate saves time
  // all the same, unless it puts one more pin over a limit.
  for (const bool loads_buffer : {false, true}) {
    SCOPED_TRACE(loads_buffer);
    Design d(loads_buffer ? 300 : 130);
    auto& lib = d.inputs.liberty_text;
    for (const std::string_view name : {"INVx1", "INVx2", "INVx4", "BUFx1"}) {
      lib.insert(lib.find('{', lib.find("pin(A)", lib.find(std::format("cell({})", name)))) + 1, " max_transition : 20; ");
    }
    d.inputs.sdc_text += "set_input_transition 50 [get_ports a]\n";
    if (loads_buffer) {
      lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(BUFx1)"))) + 1, " max_capacitance : 1.5; ");
    }
    const auto graph = loads_buffer ? d.chain("BUFx1", "INVx1") : d.chain("INVx1", "INVx4");
    const auto violations = [&] {
      timing::fast::Synth_timing timed(*graph, d.inputs);
      const auto& report = timed.engine().report();
      return std::pair{report.slew_violations, report.capacitance_violations};
    };
    const auto before = violations();
    ASSERT_GT(before.first, 0u);
    EXPECT_EQ(before.second, 0u);
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
    EXPECT_FALSE(sized.reverted) << sized.lost;
    EXPECT_EQ(sized.upsized, loads_buffer ? 0u : 1u);
    EXPECT_EQ(violations(), before);
  }
}

TEST(DesignSizer, APathTrialAddsLittleToAnExcess) {
  // The driver of the first path carries far more than it may. A stronger gate behind it would add 2.6% to that, which the last check
  // refuses together with the gain on the other path.
  Design d(30);
  auto& lib = d.inputs.liberty_text;
  lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(BUFx1)"))) + 1, " max_capacitance : 3; ");
  d.inputs.io_load_ff = 40;
  const auto io = d.library.create_io("top");
  io->add_input("a", 1);
  io->add_input("b", 2);
  io->add_output("y", 3);
  io->add_output("z", 4);
  io->add_output("w", 5);
  const auto graph = io->create_graph();
  const auto root = d.cell(*graph, "BUFx1", "root"), slow = d.cell(*graph, "INVx1", "slow"), free = d.cell(*graph, "INVx1", "free");
  graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
  graph->get_input_pin("b").connect_sink(free.create_sink_pin("A"));
  const auto net = root.create_driver_pin("Y");
  net.connect_sink(slow.create_sink_pin("A"));
  net.connect_sink(graph->get_output_pin("z"));
  slow.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
  free.create_driver_pin("Y").connect_sink(graph->get_output_pin("w"));
  d.inputs.critical_targets->window_percent = 100;
  const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true});
  EXPECT_FALSE(sized.reverted) << sized.lost;
  EXPECT_EQ(cell_of(*graph, "slow"), "INVx1");
  EXPECT_NE(cell_of(*graph, "free"), "INVx1");
}

TEST(DesignSizer, EveryClockKeepsItsWindowWhenEarlyAndLateArrivalsDiffer) {
  // The timer has no exact window then. The endpoints still tell the late paths: 432 ps from register to register, against 300 ps
  // on one clock, 420 on another and 2000 on the last.
  for (const unsigned frozen : {0u, 1u}) {
    SCOPED_TRACE(frozen);
    Design d(300);
    d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), R"(
      cell(FF) { area : 4; ff(IQ,IQN) { next_state : "D"; clocked_on : "CLK"; }
        pin(CLK) { direction : input; clock : true; capacitance : 1; }
        pin(D) { direction : input; capacitance : 100;
          timing() { related_pin : "CLK"; timing_type : setup_rising;
            rise_constraint(scalar) { values("0"); } fall_constraint(scalar) { values("0"); } } }
        pin(Q) { direction : output; function : "IQ";
          timing() { related_pin : "CLK"; timing_type : rising_edge;
            cell_rise(scalar) { values("20"); } cell_fall(scalar) { values("20"); }
            rise_transition(scalar) { values("5"); } fall_transition(scalar) { values("5"); } } } }
    )");
    const auto ff = d.library.create_io("FF");
    ff->add_input("CLK", 1);
    ff->add_input("D", 2);
    ff->add_output("Q", 3);
    const auto io = d.library.create_io("top");
    const auto graph = io->create_graph();
    d.inputs.sdc_text.clear();
    int port = 1;
    for (const auto& [name, period] : {
             std::pair{"late",  300},
             std::pair{"near",  420},
             std::pair{"slow", 2000}
    }) {
      io->add_input(name, port++);
      d.inputs.sdc_text += std::format(
          "create_clock -name {0} -period {1} [get_ports {0}]\nset_propagated_clock [get_clocks {0}]\n"
          "set_clock_latency -source -min 10 [get_clocks {0}]\nset_clock_latency -source -max 12 [get_clocks {0}]\n",
          name, period);
      const auto gate = d.cell(*graph, "INVx1", std::format("{}_gate", name));
      for (const bool last : {false, true}) {
        auto state = gu::create_typed_node(*graph, Ntype_op::Sub);
        state.set_subnode(ff);
        state.attr(hhds::attrs::name).set(std::format("{}_state{}", name, last ? 1 : 0));
        graph->get_input_pin(name).connect_sink(state.create_sink_pin("CLK"));
        if (last) {
          gate.create_driver_pin("Y").connect_sink(state.create_sink_pin("D"));
        } else {
          state.create_driver_pin("Q").connect_sink(gate.create_sink_pin("A"));
        }
      }
    }
    ASSERT_FALSE(timing::fast::Synth_timing(*graph, d.inputs).engine().setup_window(10));
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.local_logic = true, .frozen_sweeps = frozen});
    EXPECT_FALSE(sized.reverted) << sized.lost;
    EXPECT_EQ(sized.paths_checked, frozen ? 0u : 2u);
    EXPECT_EQ(sized.frozen.epochs > 0, frozen > 0);
    EXPECT_GT(sized.wns_after_ps, sized.wns_before_ps);
    EXPECT_NE(cell_of(*graph, "late_gate"), "INVx1");
    EXPECT_NE(cell_of(*graph, "near_gate"), "INVx1");
    EXPECT_EQ(cell_of(*graph, "slow_gate"), "INVx1");
  }
}

TEST(DesignSizer, CompetingMappingsReuseOnlyUnchangedDefinitions) {
  std::string first;
  const auto run = [&](std::string changed, double period, std::string_view seed, std::string* saved) {
    Design d(period);
    modules(d, {"one", "two", "three", "four"}, changed);
    return tmap::size_design(d.library, "top", d.inputs, d.cells, {.cross_boundary = true, .local_logic = true, .seed_plan = seed, .saved_plan = saved});
  };
  const auto base = run("", 300, "", &first);
  ASSERT_FALSE(first.empty());
  std::string next;
  const auto same = run("", 300, first, &next);
  EXPECT_EQ(same.searched, 0u);
  EXPECT_EQ(same.trials, 0u);
  EXPECT_EQ(same.reused, 8u);
  EXPECT_FLOAT_EQ(same.wns_after_ps, base.wns_after_ps);
  EXPECT_EQ(first, next);
  const auto edit = run("two", 300, first, &next);
  EXPECT_EQ(edit.reused, 6u);
  EXPECT_GT(edit.boundary, 0u);
  EXPECT_EQ(edit.searched, 2u + edit.boundary);
  EXPECT_EQ(run("", 301, first, &next).reused, 0u);
}

TEST(DesignSizer, ARefusedReplayLeavesNoPlanForTheNextMapping) {
  // The same stage behind a slow cell and behind a fast one, too late in both. The strength that the first mapping takes leaves the
  // second path shorter than hold allows, whether it comes from the plan or from a new search.
  const auto run = [](const std::string& front, const std::string& history, std::string_view seed, std::string& saved) {
    Design d(30, true, tmap::test::timed_cell("fast", 1, 1, {"I"}, {1}, 0, "I"));
    d.inputs.io_load_ff = 20;
    d.inputs.sdc_text += "set_output_delay -clock v -max 0 [all_outputs]\nset_output_delay -clock v -min -60 [all_outputs]\n";
    const auto stage = d.library.create_io("stage"), io = d.library.create_io("top");
    for (const auto& one : {stage, io}) {
      one->add_input("a", 1);
      one->add_output("y", 2);
    }
    const auto body = stage->create_graph(), graph = io->create_graph();
    const auto gate = d.cell(*body, "INVx1", "gate"), first = d.cell(*graph, front, "front");
    body->get_input_pin("a").connect_sink(gate.create_sink_pin("A"));
    gate.create_driver_pin("Y").connect_sink(body->get_output_pin("y"));
    auto inst = gu::create_typed_node(*graph, Ntype_op::Sub);
    inst.set_subnode(stage);
    inst.attr(hhds::attrs::name).set("u");
    graph->get_input_pin("a").connect_sink(first.create_sink_pin(front == "fast" ? "I" : "A"));
    first.create_driver_pin("Y").connect_sink(inst.create_sink_pin(1));
    inst.create_driver_pin(2).connect_sink(graph->get_output_pin("y"));
    return tmap::size_design(d.library, "top", d.inputs, d.cells, {.history = history, .local_logic = true, .seed_plan = seed, .saved_plan = &saved});
  };
  std::string first, again, next;
  EXPECT_FALSE(run("BUFx1", "", "", first).reverted);
  EXPECT_EQ(run("BUFx1", "", first, again).reused, 1u);
  EXPECT_EQ(again, first);  // it still fits this mapping
  const auto refused = run("fast", "", first, next);
  EXPECT_EQ(refused.lost, "hold");
  EXPECT_EQ(refused.reused, 0u);
  EXPECT_TRUE(next.empty());

  // The copy that an incremental run finds on disk goes too, but not one that the replay did not use.
  const auto file = testing::TempDir() + "/sizing/refused";
  std::string saved;
  run("BUFx1", file, "", saved);
  EXPECT_TRUE(std::filesystem::exists(file));
  run("fast", file, "", saved);
  EXPECT_FALSE(std::filesystem::exists(file));
  std::ofstream(file) << "of another build";
  run("fast", file, first, saved);
  EXPECT_TRUE(std::filesystem::exists(file));
}

TEST(DesignSizer, SkipDriveStrengthWithDifferentDeclaredPortIds) {
  // A pre-existing declaration can use placement numbering for either
  // pin. The next compatible size still closes timing on the actual graph.
  for (const auto& [input, output] : {
           std::pair{0, 0},
           std::pair{1, 0},
           std::pair{0, 2}
  }) {
    Design d(300);
    auto master = d.library.create_io("INVx2");
    master->add_input("A", input);
    master->set_bits("A", 1);
    master->add_output("Y", output);
    master->set_bits("Y", 1);
    const auto graph = d.chain("INVx1", "INVx1");
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
    EXPECT_EQ(cell_of(*graph, "g1_"), "INVx4");
    timing::fast::Synth_timing rebound(*graph, d.inputs);
    EXPECT_NEAR(rebound.engine().wns(), stats.wns_after_ps, 0.01);
  }
}

TEST(DesignSizer, AShareOfAFewCellsIsStillOneCell) {
  // Ten percent of two cells rounds to none. A nonzero share still changes one cell, and zero changes none.
  for (const int percent : {10, 0}) {
    Design d(300);
    d.inputs.critical_targets->max_cell_percent = percent;
    const auto g = d.chain("INVx1", "INVx1");
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
    EXPECT_EQ(stats.population, 2u);
    EXPECT_EQ(stats.upsized, percent ? 1u : 0u);
    EXPECT_EQ(cell_of(*g, "g1_"), percent ? "INVx2" : "INVx1");
    if (percent) {
      EXPECT_NEAR(stats.wns_after_ps, 300 - 228, 0.5);
    }
  }
}

TEST(DesignSizer, SharedDriverGainsOnlyWhenItsInvertersShrinkTogether) {
  // BUFx1 drives four INVx4 branches. Halving one load saves 8 ps on
  // the driver but costs 8 ps on that branch. Halving all four saves 24 ps.
  Design d(1);
  d.inputs.io_load_ff = 8;
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  for (int i = 0; i < 4; ++i) {
    top->add_output(std::format("y{}", i), i + 2);
  }
  auto g = top->create_graph();
  auto driver = d.cell(*g, "BUFx1", "g0_BUFx1");
  g->get_input_pin("a").connect_sink(driver.create_sink_pin("A"));
  auto net = driver.create_driver_pin("Y");
  for (int i = 0; i < 4; ++i) {
    auto branch = d.cell(*g, "INVx4", std::format("g{}_INVx4", i + 1));
    net.connect_sink(branch.create_sink_pin("A"));
    branch.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
  }
  const tmap::Design_size_options options{.delay_sweeps = 1, .area_sweeps = 0, .size_passing_path = true};
  d.inputs.critical_targets->max_cell_percent = 40;
  EXPECT_EQ(tmap::size_design(d.library, "top", d.inputs, d.cells, options).downsized, 0u);
  d.inputs.critical_targets->max_cell_percent = 100;
  const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, options);
  EXPECT_EQ(sized.downsized, 4u);
  EXPECT_NEAR(sized.wns_after_ps - sized.wns_before_ps, 24, 0.1);
  EXPECT_GE(sized.tns_after_ps, sized.tns_before_ps);
}

// A fixed 420 ps path and a 410 ps inverter are in the 10% window.
// On the independent 110 ps path x2 (210 ps) fits, x1 (410 ps) does not.
tmap::Design_size_stats recover_beside_a_slow_path(float period, std::string& independent) {
  Design d(period);
  auto top = d.library.create_io("top");
  for (int i = 0; i < 3; ++i) {
    top->add_input(std::format("a{}", i), 1 + i);
    top->add_output(std::format("y{}", i), 4 + i);
  }
  auto g = top->create_graph();
  const std::array types{"BUFx1", "INVx1", "INVx4"};
  for (int i = 0; i < 3; ++i) {
    auto gate = d.cell(*g, types[i], std::format("g{}_{}", i, types[i]));
    g->get_input_pin(std::format("a{}", i)).connect_sink(gate.create_sink_pin("A"));
    gate.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
  }
  const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 1, .area_sweeps = 1, .size_passing_path = true});
  independent = cell_of(*g, "g2_");
  return sized;
}

TEST(DesignSizer, RecoverAreaOutsideWorstWindowEvenWhenEveryPathIsLate) {
  std::string independent;
  const auto sized = recover_beside_a_slow_path(1, independent);
  EXPECT_LT(sized.wns_before_ps, 0);
  EXPECT_GE(sized.wns_after_ps, sized.wns_before_ps);
  EXPECT_GE(sized.tns_after_ps, sized.tns_before_ps);
  EXPECT_EQ(independent, "INVx2");
}

TEST(DesignSizer, RecoverAreaBeyondTheGuardBandOfADesignThatPasses) {
  std::string independent;
  const auto sized = recover_beside_a_slow_path(430, independent);
  EXPECT_GE(sized.wns_before_ps, 0);
  EXPECT_LT(sized.wns_before_ps, 43);  // inside the band: the pass still works on the slowest path first
  EXPECT_GE(sized.wns_after_ps, sized.wns_before_ps);
  EXPECT_EQ(independent, "INVx2");
}

TEST(DesignSizer, RecoverAreaAgainstEachClocksOwnWindow) {
  Design d(1);
  d.inputs.sdc_text += R"(create_clock -name slow -period 300
set_input_delay -clock v 0 [get_ports a]
set_input_delay -clock slow 0 [get_ports b]
set_output_delay -clock v 0 [get_ports {y0 y1 y2}]
set_output_delay -clock slow 70 [get_ports y3]
set_output_delay -clock slow 0 [get_ports y4]
)";
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_input("b", 2);
  const std::array types{"BUFx1", "INVx1", "INVx4", "INVx4", "INVx4"};
  for (unsigned i = 0; i < types.size(); ++i) {
    top->add_output(std::format("y{}", i), i + 3);
  }
  auto g = top->create_graph();
  for (unsigned i = 0; i < types.size(); ++i) {
    auto gate = d.cell(*g, types[i], std::format("g{}_{}", i, types[i]));
    g->get_input_pin(i < 3 ? "a" : "b").connect_sink(gate.create_sink_pin("A"));
    gate.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
  }
  // One clock is unreachable. Its 420 ps path allows the 210 ps
  // inverter. The other clock needs 30 ps of slack, even on the output
  // whose external delay would leave 20 ps with that same inverter.
  const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 1, .area_sweeps = 1, .size_passing_path = true});
  EXPECT_GE(sized.wns_after_ps, sized.wns_before_ps);
  EXPECT_GE(sized.tns_after_ps, sized.tns_before_ps);
  EXPECT_EQ(cell_of(*g, "g2_"), "INVx2");
  EXPECT_EQ(cell_of(*g, "g3_"), "INVx4");
  EXPECT_EQ(cell_of(*g, "g4_"), "INVx2");
}

TEST(DesignSizer, TheCeilingCountsChangedCellsNotVisitedOnes) {
  // Eight chains of two buffers (one size in the library: 24 + 420 ps) and two of two inverters (14 + 410 ps) against
  // 100 ps: every cell is late and inside the window. The buffers rank first and cannot change. With a ceiling of two
  // of the 20 cells the sweep goes on to the inverters, and changes two of them.
  Design d(100);
  d.inputs.critical_targets->max_cell_percent = 10;
  auto top = d.library.create_io("top");
  for (int i = 0; i < 10; ++i) {
    top->add_input(std::format("a{}", i), 1 + i);
    top->add_output(std::format("y{}", i), 11 + i);
  }
  auto g = top->create_graph();
  for (int i = 0; i < 10; ++i) {
    const std::string type = i < 8 ? "BUFx1" : "INVx1";
    const auto u1 = d.cell(*g, type, std::format("c{}a_{}", i, type)), u2 = d.cell(*g, type, std::format("c{}b_{}", i, type));
    g->get_input_pin(std::format("a{}", i)).connect_sink(u1.create_sink_pin("A"));
    u1.create_driver_pin("Y").connect_sink(u2.create_sink_pin("A"));
    u2.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
  }
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 1, .area_sweeps = 0});
  EXPECT_EQ(stats.population, 20u);
  EXPECT_EQ(stats.candidates, 20u);
  EXPECT_EQ(stats.selected, 2u);
  EXPECT_EQ(stats.upsized, 2u);
  EXPECT_NE(cell_of(*g, "c8b_"), "INVx1");
  EXPECT_NE(cell_of(*g, "c9b_"), "INVx1");
  EXPECT_EQ(cell_of(*g, "c8a_"), "INVx1");
  EXPECT_EQ(cell_of(*g, "c9a_"), "INVx1");
  EXPECT_EQ(cell_of(*g, "c0b_"), "BUFx1");
  EXPECT_NEAR(stats.wns_after_ps, stats.wns_before_ps, 0.01);  // the buffers still set it
  EXPECT_GT(stats.tns_after_ps, stats.tns_before_ps + 100);
}

TEST(DesignSizer, SlackBeyondTheGuardBandIsTradedForArea) {
  // 11 + 110 ps against 480 with a 48 ps guard: x1 would leave 480 - 424 = 56... the last cell at x1 is 14 + 410,
  // at x2 18 + 210. Both clear the guard, so the smallest wins.
  Design d(480);
  const auto g = d.chain("INVx1", "INVx4");
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
  EXPECT_EQ(stats.violating, 0u);
  EXPECT_EQ(stats.downsized, 1u);
  EXPECT_EQ(cell_of(*g, "g1_"), "INVx1");
  EXPECT_GT(stats.wns_after_ps, 48);
}

TEST(DesignSizer, AreaRecoveryRespectsExplicitCellPermission) {
  for (bool enable : {false, true}) {
    Design d(480);
    d.inputs.critical_targets->size_explicit_cells = enable;
    const auto graph = d.chain("INVx1", "INVx4");
    auto named = graph->get_output_pin("y").get_driver_pin().get_master_node();
    named.attr(attrs::user_cell).set({});
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
    EXPECT_EQ(stats.downsized, enable ? 1u : 0u);
    EXPECT_EQ(cell_of(*graph, "g1_INVx4"), enable ? "INVx1" : "INVx4");
  }
}

TEST(DesignSizer, AreaOnlySweepMeasuresItsInitialViolation) {
  Design d(300);
  const auto g = d.chain("INVx1", "INVx1");
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0});
  EXPECT_NEAR(stats.wns_before_ps, -124, 0.5);
  EXPECT_NEAR(stats.tns_before_ps, stats.tns_after_ps, 0.01);
  EXPECT_FALSE(stats.reverted);
  EXPECT_EQ(cell_of(*g, "g1_"), "INVx1");
}

TEST(DesignSizer, AnAreaMoveStopsAtTheGuardBand) {
  // Against 450 the guard is 45 ps: x1 leaves 450 - 424 = 26, inside it; x2 leaves 222.
  Design d(450);
  const auto g = d.chain("INVx1", "INVx4");
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
  EXPECT_EQ(stats.downsized, 1u);
  EXPECT_EQ(cell_of(*g, "g1_"), "INVx2");
  EXPECT_NEAR(stats.wns_after_ps, 450 - 228, 0.5);
}

TEST(DesignSizer, TheOccurrencesOfOneDefinitionCellChangeTogether) {
  Design d(300);
  auto stage = d.library.create_io("stage");
  stage->add_input("a", 1);
  stage->add_output("y", 2);
  auto sg = stage->create_graph();
  {
    const auto u = d.cell(*sg, "INVx1", "g0_INVx1");
    sg->get_input_pin("a").connect_sink(u.create_sink_pin("A"));
    u.create_driver_pin("Y").connect_sink(sg->get_output_pin("y"));
  }
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_output("o0", 2);
  top->add_output("o1", 3);
  auto tg = top->create_graph();
  for (const auto& [name, out] : {
           std::pair{"s0", "o0"},
           std::pair{"s1", "o1"}
  }) {
    auto node = gu::create_typed_node(*tg, Ntype_op::Sub);
    node.set_subnode(stage);
    node.attr(hhds::attrs::name).set(name);
    tg->get_input_pin("a").connect_sink(node.create_sink_pin(1));
    node.create_driver_pin(2).connect_sink(tg->get_output_pin(out));
  }
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
  EXPECT_EQ(stats.population, 2u);
  EXPECT_EQ(stats.sizable, 1u);
  EXPECT_EQ(stats.upsized, 1u);
  EXPECT_EQ(stats.occurrences, 2u);
  EXPECT_EQ(cell_of(*sg, "g0_"), "INVx2");
  EXPECT_GE(stats.wns_after_ps, 0);
}

TEST(DesignSizer, NothingIsSelectedWithoutAPolicy) {
  Design d(300, false);
  const auto g = d.chain("INVx1", "INVx1");
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
  EXPECT_EQ(stats.trials, 0u);
  EXPECT_EQ(stats.upsized + stats.downsized, 0u);
  EXPECT_EQ(cell_of(*g, "g1_"), "INVx1");
}

TEST(DesignSizer, ARefusedAdmissionKeepsTheDesign) {
  Design d(300);
  const auto g = d.chain("INVx1", "INVx1");
  tmap::Design_size_options options;
  options.admit = [] { return false; };
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, options);
  EXPECT_TRUE(stats.stopped);
  EXPECT_EQ(stats.trials, 0u);
  EXPECT_EQ(cell_of(*g, "g1_"), "INVx1");
}

TEST(DesignSizer, WorkLimitFinishesTheCurrentEditAndKeepsCheckedGains) {
  const auto run = [](tmap::Timing_budget budget) {
    Design d(100);
    const auto g = d.chain("INVx1", "INVx1");
    return tmap::size_design(d.library, "top", d.inputs, d.cells, {.work = budget});
  };
  const auto unlimited = run({});
  EXPECT_FALSE(unlimited.work_limited);
  EXPECT_EQ(unlimited.work_limit, 0u);
  const auto limited = run({.per_pin = 4});
  EXPECT_TRUE(limited.work_limited);
  EXPECT_FALSE(limited.stopped);
  EXPECT_GT(limited.work_limit, 0u);
  EXPECT_GE(limited.timing_work, limited.work_limit);
  EXPECT_LT(limited.timing_work, unlimited.timing_work);
  EXPECT_GE(limited.wns_after_ps, limited.wns_before_ps);
  EXPECT_GT(limited.tns_after_ps, limited.tns_before_ps);

  const auto continued = run({.minimum = limited.work_limit});
  EXPECT_EQ(continued.timing_work, limited.timing_work);
  EXPECT_EQ(continued.wns_after_ps, limited.wns_after_ps);
  const auto floor = run({.per_pin = 4, .minimum = 2 * unlimited.timing_work});
  EXPECT_FALSE(floor.work_limited);
  EXPECT_EQ(floor.timing_work, unlimited.timing_work);
  EXPECT_EQ(floor.trials, unlimited.trials);
}

TEST(DesignSizer, ALateInputTakesTheFasterOfTwoPinsThatReadTheSameWay) {
  // NAND2: pin A is 20 ps faster than pin B. The inverted input is late (14 ps) and sits on B: 14 + 30 + 400 against
  // b on A at 10 + 400. After the trade the worst is b on B, 30 + 400; then x2 halves the 400.
  Design d(200);
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_input("b", 2);
  top->add_output("y", 3);
  auto g = top->create_graph();
  const auto inv = d.cell(*g, "INVx1", "g0_INVx1"), nand = d.cell(*g, "NAND2x1", "g1_NAND2x1");
  g->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
  g->get_input_pin("b").connect_sink(nand.create_sink_pin("A"));
  inv.create_driver_pin("Y").connect_sink(nand.create_sink_pin("B"));
  nand.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  const auto late = nand.get_sink_pin("B").get_driver_pin().get_class_index(), early = nand.get_sink_pin("A").get_driver_pin().get_class_index();
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
  EXPECT_NEAR(stats.wns_before_ps, 200 - 444, 0.5);
  EXPECT_EQ(stats.swapped, 1u);
  EXPECT_EQ(stats.upsized, 1u);
  EXPECT_TRUE(nand.get_sink_pin("A").get_driver_pin().get_class_index() == late);
  EXPECT_TRUE(nand.get_sink_pin("B").get_driver_pin().get_class_index() == early);
  EXPECT_EQ(cell_of(*g, "g1_"), "NAND2x2");
  EXPECT_NEAR(stats.wns_after_ps, 200 - 230, 0.5);
  // The graph is the netlist the timer judged.
  timing::fast::Synth_timing written(*g, d.inputs);
  EXPECT_NEAR(written.engine().wns(), stats.wns_after_ps, 0.01);
  EXPECT_NEAR(written.engine().tns(), stats.tns_after_ps, 0.01);
}

TEST(DesignSizer, ExplicitGateKeepsTheLateInputOnItsOriginalPin) {
  Design d(200);
  d.inputs.critical_targets->size_explicit_cells = true;
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_input("b", 2);
  top->add_output("y", 3);
  auto g = top->create_graph();
  const auto inv = d.cell(*g, "INVx1", "inv"), nand = d.cell(*g, "NAND2x1", "named");
  nand.attr(attrs::user_cell).set({});
  g->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
  g->get_input_pin("b").connect_sink(nand.create_sink_pin("A"));
  inv.create_driver_pin("Y").connect_sink(nand.create_sink_pin("B"));
  nand.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));

  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
  EXPECT_EQ(stats.swapped, 0u);
  EXPECT_EQ(stats.flipped, 0u);
  EXPECT_EQ(cell_of(*g, "named"), "NAND2x2");
  EXPECT_EQ(nand.get_sink_pin("B").get_driver_pin().get_master_node(), inv);
  EXPECT_EQ(nand.get_sink_pin("A").get_driver_pin(), g->get_input_pin("b"));
}

TEST(DesignSizer, ReplayCanStartWithAPinTrade) {
  // Neither cell has another size and there is no wire model: the replayed trade is the timer's first edit, and reads
  // a wire table that is still empty. Late on B: 20 + 4 * 1 + 30 + 400; after the trade b on B is the worst, 30 + 400.
  const tmap::Design_size_options opts{.history = testing::TempDir() + "/sizing/trade_first"};
  for (const bool replayed : {false, true}) {
    Design d(200, true, tmap::test::timed_cell("NOR2x1", 2, 1, {"A", "B"}, {10, 30}, 4, "!(A|B)"));
    auto top = d.library.create_io("top");
    top->add_input("a", 1);
    top->add_input("b", 2);
    top->add_output("y", 3);
    auto g = top->create_graph();
    const auto buf = d.cell(*g, "BUFx1", "g0_BUFx1"), nor = d.cell(*g, "NOR2x1", "g1_NOR2x1");
    g->get_input_pin("a").connect_sink(buf.create_sink_pin("A"));
    g->get_input_pin("b").connect_sink(nor.create_sink_pin("A"));
    buf.create_driver_pin("Y").connect_sink(nor.create_sink_pin("B"));
    nor.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
    const auto late = nor.get_sink_pin("B").get_driver_pin().get_class_index();
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, opts);
    EXPECT_EQ(stats.reused, replayed ? 1u : 0u);  // the buffer has nothing to size or trade
    EXPECT_EQ(stats.upsized, 0u);
    EXPECT_TRUE(nor.get_sink_pin("A").get_driver_pin().get_class_index() == late);
    EXPECT_NEAR(stats.wns_after_ps, 200 - 434, 0.5);
  }
}

TEST(DesignSizer, TwoPinsTradeOnlyWhenTheLateOneGains) {
  // The late input is already on the faster pin.
  Design d(200);
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_input("b", 2);
  top->add_output("y", 3);
  auto g = top->create_graph();
  const auto inv = d.cell(*g, "INVx1", "g0_INVx1"), nand = d.cell(*g, "NAND2x1", "g1_NAND2x1");
  g->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
  g->get_input_pin("b").connect_sink(nand.create_sink_pin("B"));
  inv.create_driver_pin("Y").connect_sink(nand.create_sink_pin("A"));
  nand.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  const auto late = nand.get_sink_pin("A").get_driver_pin().get_class_index();
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
  EXPECT_EQ(stats.swapped, 0u);
  EXPECT_TRUE(nand.get_sink_pin("A").get_driver_pin().get_class_index() == late);
}

// Two nets of the placement with a long stub that their drivers hardly see. A trade of pins keeps the wires, and with them what they
// hide. An estimate that takes their place hides nothing: the trade would cost more than it gains.
TEST(DesignSizer, ATradeOfPinsKnowsWhatTheWiresHide) {
  for (const bool estimated : {false, true}) {
    Design d(200, true, tmap::test::timed_cell("NOR2x1", 2, 1, {"A", "B"}, {10, 30}, 4, "!(A|B)"));
    d.inputs.sdc_text += "set_input_delay 35 -clock v [get_ports a]\n";
    d.inputs.wire.cap_ff_um = estimated ? 20 : 1e-6;
    d.inputs.wire.res_ohm_um = 1e-6;
    d.inputs.wire.fanout_um = {
        {1, 1.}
    };
    if (!estimated) {
      d.inputs.clock_plan = std::make_shared<timing::fast::Clock_plan>();  // the pass keeps the wires that the nets had
    }
    auto top = d.library.create_io("top");
    const std::array ports{"a", "b", "c", "e"};
    for (uint32_t i = 0; i < ports.size(); ++i) {
      top->add_input(ports[i], i + 1);
    }
    top->add_output("y", 5);
    const auto g = top->create_graph();
    const auto late = d.cell(*g, "NAND2x1", "late"), early = d.cell(*g, "NAND2x1", "early"), last = d.cell(*g, "NOR2x1", "last");
    for (uint32_t i = 0; i < ports.size(); ++i) {
      g->get_input_pin(ports[i]).connect_sink((i < 2 ? late : early).create_sink_pin(i % 2 ? "B" : "A"));
    }
    late.create_driver_pin("Y").connect_sink(last.create_sink_pin("B"));
    early.create_driver_pin("Y").connect_sink(last.create_sink_pin("A"));
    last.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
    auto placed = std::make_shared<physical::Parasitics>();
    for (const auto& [driver, reader] : {
             std::pair{ "late:Y", "last:B"},
             {"early:Y", "last:A"}
    }) {
      physical::Rc_net net;
      net.driver = driver;
      net.nodes = {
          {driver,   0},
          {reader,   0},
          {    "", 100}
      };
      net.edges = {
          {0, 1,    1},
          {0, 2, 5000}
      };
      placed->nets.push_back(net);
    }
    d.inputs.placed = placed;
    d.inputs.model.effective_load = true;
    // The late input arrives at 45 and the early one at 30, both 4 ps per fF of the load that they see later. The last gate drives the port.
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
    EXPECT_NEAR(stats.wns_before_ps, 200 - (45 + 30 + (estimated ? 480 : 400)), 20) << "the drivers see little of the 101 fF, or the test shows nothing";
    EXPECT_FALSE(stats.reverted) << stats.lost;
    EXPECT_EQ(stats.swapped, estimated ? 0u : 1u);
  }
}

TEST(SynthTiming, APrimaryInputFanoutIsTimedAsItsVirtualTree) {
  // One input reads 40 inverters (and another 8): until a realization builds the trees, an input net past the cap is
  // timed as its virtual tree, and the netlist keeps the loads on the port.
  Design d(1000, false);
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_input("b", 2);
  uint32_t pos = 3;
  auto g = top->create_graph();
  const auto fan = [&](std::string_view input, int loads) {
    for (int i = 0; i < loads; ++i) {
      const auto name = std::format("y_{}{}", input, i);
      top->add_output(name, pos++);
      const auto inv = d.cell(*g, "INVx1", std::format("g_{}{}", input, i));
      g->get_input_pin(input).connect_sink(inv.create_sink_pin("A"));
      inv.create_driver_pin("Y").connect_sink(g->get_output_pin(name));
    }
  };
  fan("a", 40);
  fan("b", 8);
  timing::fast::Synth_timing direct(*g, d.inputs);
  EXPECT_EQ(direct.engine().virtual_tree_nets(), 0u);
  d.inputs.virtual_input_buffer = "BUFx1";
  d.inputs.virtual_input_fanout = 16;
  timing::fast::Synth_timing modeled(*g, d.inputs);
  EXPECT_EQ(modeled.engine().virtual_tree_nets(), 1u);  // a (40 > 16); b (8) stays direct
  d.inputs.virtual_input_fanout = 64;
  timing::fast::Synth_timing under(*g, d.inputs);
  EXPECT_EQ(under.engine().virtual_tree_nets(), 0u);
}

namespace {
// a -> buffer -> inverter -> y: the buffer stands for one level of a fanout tree.
std::shared_ptr<hhds::Graph> buffered(Design& d, bool with_alias = false) {
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_output("y", 2);
  auto g = top->create_graph();
  const auto buffer = d.cell(*g, "BUFx1", "t0_BUFx1"), inv = d.cell(*g, "INVx1", "g1_INVx1");
  g->get_input_pin("a").connect_sink(buffer.create_sink_pin("A"));
  auto feed = buffer.create_driver_pin("Y");
  if (with_alias) {
    const auto alias = gu::create_typed_node(*g, Ntype_op::Or);
    alias.attr(hhds::attrs::name).set("alias");
    feed.connect_sink(alias.create_sink_pin(0));
    feed = alias.create_driver_pin(0);
    gu::set_ubits(feed, 1);
  }
  feed.connect_sink(inv.create_sink_pin("A"));
  inv.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  return g;
}
bool has(hhds::Graph& g, std::string_view prefix) {
  for (auto node : g.body().nodes()) {
    if (node.get_name().starts_with(prefix)) {
      return true;
    }
  }
  return false;
}
std::string driver_of(hhds::Graph& g, std::string_view cell, std::string_view pin) {
  for (auto node : g.body().nodes()) {
    if (node.get_name().starts_with(cell)) {
      const auto driver = node.get_sink_pin(pin).get_driver_pin();
      return driver.is_invalid() ? std::string{} : std::string{driver.get_master_node().get_name()};
    }
  }
  return "?";
}
}  // namespace

TEST(DesignSizer, ACriticalInputMovesAboveItsTreeBuffer) {
  // 20 + 410 ps against 300: the inverter reads the input itself and the buffer, left without a load, goes.
  Design d(300);
  const auto g = buffered(d);
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
  EXPECT_EQ(stats.hoisted, 1u);
  EXPECT_EQ(stats.removed, 1u);
  EXPECT_FALSE(has(*g, "t0_"));
  EXPECT_LT(stats.wns_after_ps, 300);
  EXPECT_GT(stats.wns_after_ps, stats.wns_before_ps + 20);
}

TEST(DesignSizer, ExplicitGatesKeepTheirNamesPinsAndFootprint) {
  auto other = tmap::test::timed_cell("Other", 1, 1, {"A"}, {1}, 0.1, "!A");
  other.insert(other.find('{') + 1, " cell_footprint : other;");
  for (bool enable : {false, true}) {
    Design d(180, true, other);
    d.inputs.critical_targets->size_explicit_cells = enable;
    const auto graph = buffered(d);
    for (auto node : graph->body().nodes()) {
      node.attr(attrs::user_cell).set({});
    }
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
    EXPECT_EQ(stats.upsized, enable ? 1u : 0u);
    EXPECT_EQ(stats.removed, 0u);
    EXPECT_EQ(cell_of(*graph, "g1_INVx1"), enable ? "INVx4" : "INVx1");
    EXPECT_EQ(driver_of(*graph, "g1_INVx1", "A"), "t0_BUFx1");
    EXPECT_EQ(cell_of(*graph, "t0_BUFx1"), "BUFx1");
    for (auto node : graph->body().nodes()) {
      EXPECT_TRUE(node.attr(attrs::user_cell).has());
    }
  }
}

TEST(DesignSizer, ReplayDistinguishesExplicitAndMappedCellsWithIdenticalNames) {
  auto other = tmap::test::timed_cell("Other", 1, 1, {"A"}, {1}, 0.1, "!A");
  other.insert(other.find('{') + 1, " cell_footprint : other;");
  const tmap::Design_size_options options{.history = testing::TempDir() + "/sizing/explicit"};
  for (bool named : {true, false}) {
    Design d(180, true, other);
    d.inputs.critical_targets->size_explicit_cells = true;
    const auto graph = d.chain("INVx1", "INVx1");
    if (named) {
      graph->get_output_pin("y").get_driver_pin().get_master_node().attr(attrs::user_cell).set({});
    }
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, options);
    EXPECT_EQ(stats.reused, 0u);
    EXPECT_EQ(cell_of(*graph, "g1_"), named ? "INVx4" : "Other");
  }
}

TEST(DesignSizer, MappedReaderCannotBypassExplicitBuffer) {
  for (bool enable : {false, true}) {
    Design d(300);
    d.inputs.critical_targets->size_explicit_cells = enable;
    const auto graph = buffered(d);
    for (auto node : graph->body().nodes()) {
      if (node.get_name() == "t0_BUFx1") {
        node.attr(attrs::user_cell).set({});
      }
    }
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
    EXPECT_EQ(stats.upsized, 1u);
    EXPECT_EQ(stats.hoisted, 0u);
    EXPECT_EQ(driver_of(*graph, "g1_", "A"), "t0_BUFx1");
  }
}

TEST(DesignSizer, MappedReaderCannotBypassImmovableBuffer) {
  for (auto status : {Ann_place::Status::FIXED, Ann_place::Status::LOCKED}) {
    Design d(300);
    d.inputs.critical_targets->size_explicit_cells = true;
    const auto graph = buffered(d);
    Ann_place pose;
    pose.status = status;
    for (const auto& edge : graph->get_input_pin("a").out_edges()) {
      edge.sink.get_master_node().attr(attrs::place).set(pose);
    }
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
    EXPECT_EQ(stats.hoisted, 0u);
    EXPECT_EQ(driver_of(*graph, "g1_", "A"), "t0_BUFx1");
  }
}

TEST(DesignSizer, RegisterResizeRequiresMovableCellAndCompatiblePortIds) {
  for (std::string_view scenario : {"movable", "fixed", "locked", "reordered", "reordered_target", "tree", "single_strength"}) {
    SCOPED_TRACE(scenario);
    const bool tree = scenario == "tree" || scenario == "single_strength";
    Design d(2000);
    d.inputs.io_load_ff = 1;
    d.inputs.sdc_text = "create_clock -name clk -period 2000 [get_ports clk]\n";
    std::vector<liberty::Dff_cell> ladder;
    for (const bool strong : {false, true}) {
      liberty::Dff_cell cell;
      cell.name = strong ? "FF2" : "FF1";
      cell.d_pin = "D";
      cell.clk_pin = "CLK";
      cell.q_pin = "Q";
      ladder.push_back(cell);
      d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), std::format(R"(
        cell({}) {{ area : {}; ff(IQ,IQN) {{ next_state : "D"; clocked_on : "CLK"; }}
          pin(CLK) {{ direction : input; clock : true; }}
          pin(D) {{ direction : input; }}
          pin(Q) {{ direction : output; function : "IQ"; max_capacitance : {}; }} }}
      )",
                                                                                 cell.name, strong ? 5 : 4, strong ? 4 : 1.5));
      if (scenario == (strong ? "reordered_target" : "reordered")) {
        auto io = d.library.create_io(cell.name);
        io->add_input("CLK", 1);
        io->add_input("D", 2);
        io->add_output("Q", 3);
      }
    }
    auto io = d.library.create_io("top");
    io->add_input("clk", 1);
    io->add_input("a", 2);
    auto g = io->create_graph();
    auto flop = gu::create_typed_node(*g, Ntype_op::Sub);
    flop.set_subnode(liberty::create_dff_io(d.library, ladder.front()));
    flop.attr(hhds::attrs::name).set("state");
    if (scenario == "fixed" || scenario == "locked") {
      Ann_place pose;
      pose.status = scenario == "fixed" ? Ann_place::Status::FIXED : Ann_place::Status::LOCKED;
      flop.attr(attrs::place).set(pose);
    }
    g->get_input_pin("clk").connect_sink(flop.create_sink_pin("CLK"));
    g->get_input_pin("a").connect_sink(flop.create_sink_pin("D"));
    auto buffer = d.cell(*g, "BUFx1", "isolate");
    flop.create_driver_pin("Q").connect_sink(buffer.create_sink_pin("A"));
    for (int i = 0; i < 2; ++i) {
      const auto name = std::format("y{}", i);
      io->add_output(name, i + 3);
      auto gate = d.cell(*g, tree ? "INVx1" : "NAND2x1", name);
      gu::set_color(gate, i + 1);
      buffer.create_driver_pin("Y").connect_sink(gate.create_sink_pin("A"));
      if (!tree) {
        g->get_input_pin("a").connect_sink(gate.create_sink_pin("B"));
      }
      gate.create_driver_pin("Y").connect_sink(g->get_output_pin(name));
    }
    const auto id = buffer.get_definition_index();
    const std::array stages{
        std::pair{id.gid, id.value}
    };
    if (scenario == "single_strength") {
      ladder.pop_back();
    }
    const std::array ladders{ladder};
    const auto stats = tmap::size_design(
        d.library, "top", d.inputs, d.cells,
        {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 4, .cross_boundary = true, .realized_cells = stages, .register_ladders = ladders});
    const bool movable = scenario == "movable" || scenario == "tree";
    EXPECT_EQ(stats.registers, movable ? 1U : 0U);
    EXPECT_EQ(stats.dissolved, movable ? 1U : 0U);
    EXPECT_EQ(cell_of(*g, "state"), movable ? "FF2" : "FF1");
    if (scenario == "tree") {
      const tmap::Design_fanout_options published{.timing = false, .color_edges = true, .direct_data = true, .register_ladders = ladders};
      EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, published).buffers, 0u);
      EXPECT_TRUE(tmap::check_design_fanout(*g, d.inputs, d.cells, 4, published).error.empty());
    }
  }
}

TEST(DesignSizer, ARegisterThatLaunchesASlowPathGetsAStrongerCell) {
  // Two registers with the same gate behind them. One path ends at a port with 100 fF and misses the clock by 6 ps.
  Design d(130);
  d.inputs.sdc_text = "create_clock -name clk -period 130 [get_ports clk]\n";
  std::vector<liberty::Dff_cell> ladder;
  for (const auto& [name, area, slope] : {
           std::tuple{"FF1", 4, 4},
           std::tuple{"FF2", 5, 1}
  }) {
    liberty::Dff_cell cell;
    cell.name = name;
    cell.d_pin = "D";
    cell.clk_pin = "CLK";
    cell.q_pin = "Q";
    ladder.push_back(cell);
    const auto row = std::format("10, {}", 10 + 100 * slope);
    d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), std::format(R"(
      cell({0}) {{ area : {1}; ff(IQ,IQN) {{ next_state : "D"; clocked_on : "CLK"; }}
        pin(CLK) {{ direction : input; clock : true; capacitance : 1; }}
        pin(D) {{ direction : input; capacitance : 1; }}
        pin(Q) {{ direction : output; function : "IQ"; timing() {{ related_pin : "CLK"; timing_type : rising_edge;
          cell_rise(t) {{ values("{2}", "{2}"); }} cell_fall(t) {{ values("{2}", "{2}"); }}
          rise_transition(t) {{ values("5, 5", "5, 5"); }} fall_transition(t) {{ values("5, 5", "5, 5"); }} }} }} }}
    )",
                                                                               name, area, row));
  }
  auto io = d.library.create_io("top");
  io->add_input("clk", 1);
  io->add_input("a", 2);
  io->add_output("y", 3);
  auto g = io->create_graph();
  const auto dff = liberty::create_dff_io(d.library, ladder.front());
  const auto flop = [&](const char* name) {
    auto node = gu::create_typed_node(*g, Ntype_op::Sub);
    node.set_subnode(dff);
    node.attr(hhds::attrs::name).set(name);
    g->get_input_pin("clk").connect_sink(node.create_sink_pin("CLK"));
    return node;
  };
  const auto slow = flop("slow"), fast = flop("fast");
  const auto last = d.cell(*g, "INVx4", "g0_INVx4"), middle = d.cell(*g, "INVx4", "g1_INVx4");
  g->get_input_pin("a").connect_sink(slow.create_sink_pin("D"));
  slow.create_driver_pin("Q").connect_sink(last.create_sink_pin("A"));
  last.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  fast.create_driver_pin("Q").connect_sink(middle.create_sink_pin("A"));
  middle.create_driver_pin("Y").connect_sink(fast.create_sink_pin("D"));
  const std::array ladders{ladder};
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.area_sweeps = 0, .cross_boundary = true, .register_ladders = ladders});
  EXPECT_FLOAT_EQ(stats.wns_before_ps, -6);
  EXPECT_FLOAT_EQ(stats.wns_after_ps, 6);
  EXPECT_EQ(stats.registers, 1u);
  EXPECT_EQ(cell_of(*g, "slow"), "FF2");
  EXPECT_EQ(cell_of(*g, "fast"), "FF1");
}

TEST(DesignSizer, RegisterRelationExhaustsPowerOnAndResetValues) {
  liberty::Dff_cell ff;
  EXPECT_TRUE(tmap::prove_register_move(ff, 6));
  EXPECT_TRUE(tmap::prove_register_move(ff, 9));
  EXPECT_FALSE(tmap::prove_register_move(ff, 8));
  ff.reset0_pin = "CLR";
  EXPECT_TRUE(tmap::prove_register_move(ff, 6));
  EXPECT_FALSE(tmap::prove_register_move(ff, 9));
  ff.power_on = 1;
  EXPECT_FALSE(tmap::prove_register_move(ff, 6));
  ff.reset0_pin.clear();
  EXPECT_TRUE(tmap::prove_register_move(ff, 9));
  ff.latch = true;
  EXPECT_FALSE(tmap::prove_register_move(ff, 9));
}

TEST(DesignSizer, RegisterMovePreservesStateNamesAndOtherReaders) {
  for (auto trial : {0, 1, 2, 3, 4, 5, 6}) {
    const bool protect = trial == 1;
    const bool backward = trial == 2 || trial == 3;
    const bool invalid_initial = trial == 3;
    const bool balanced = trial == 4;
    // At a period of 50 ns the 30 ps of the gate are noise. A move that gains no more is refused, and an output that is 5 ps late
    // needs none where the clock may move instead.
    const bool small_gain = trial == 5, small_miss = trial == 6;
    Design d(80, true, tmap::test::timed_cell("Mix", 2, 1, {"A", "B"}, {30, 30}, 1, "A^B"));
    d.inputs.sdc_text
        = "create_clock -name clk -period 80 [get_ports clk]\nset_input_delay -clock clk 0 [get_ports {a b}]\nset_output_delay -clock clk 0 [all_outputs]\n";
    if (backward) {
      d.inputs.sdc_text
          = "create_clock -name clk -period 80 [get_ports clk]\nset_input_delay -clock clk 45 [get_ports {a b}]\nset_output_delay -clock clk 0 [all_outputs]\n";
    }
    d.inputs.io_load_ff = 1;
    d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), R"(
      cell(Reg) { area : 4; ff(IQ,IQN) { next_state : "D"; clocked_on : "CLK"; }
        pin(CLK) { direction : input; clock : true; capacitance : 1; }
        pin(D) { direction : input; capacitance : 1;
          timing() { related_pin : "CLK"; timing_type : setup_rising;
            rise_constraint(scalar) { values("1"); } fall_constraint(scalar) { values("1"); } }
          timing() { related_pin : "CLK"; timing_type : hold_rising;
            rise_constraint(scalar) { values("1"); } fall_constraint(scalar) { values("1"); } } }
        pin(Q) { direction : output; function : "IQ"; timing() { related_pin : "CLK"; timing_type : rising_edge;
          cell_rise(t) { values("10, 10", "10, 10"); } cell_fall(t) { values("10, 10", "10, 10"); }
          rise_transition(t) { values("5, 5", "5, 5"); } fall_transition(t) { values("5, 5", "5, 5"); } } } }
    )");
    auto io = d.library.create_io("top");
    io->add_input("clk", 1);
    io->add_input("a", 2);
    io->add_input("b", 3);
    io->add_output("y", 4);
    io->add_output("z", 5);
    auto g = io->create_graph();
    const liberty::Dff_cell ff{.name = "Reg", .d_pin = "D", .clk_pin = "CLK", .q_pin = "Q", .power_on = invalid_initial ? 1 : -1};
    const auto decl = liberty::create_dff_io(d.library, ff);
    const auto mix = d.cell(*g, "Mix", "join");
    const auto bit = [&](const char* name) {
      auto reg = gu::create_typed_node(*g, Ntype_op::Sub);
      reg.set_subnode(decl);
      reg.attr(hhds::attrs::name).set(name);
      const auto inv = d.cell(*g, "INVx1", std::string("drive_") + name);
      g->get_input_pin(name).connect_sink(inv.create_sink_pin("A"));
      inv.create_driver_pin("Y").connect_sink(reg.create_sink_pin("D"));
      g->get_input_pin("clk").connect_sink(reg.create_sink_pin("CLK"));
      return reg.create_driver_pin("Q");
    };
    const auto a = bit("a"), b = bit("b");
    if (protect) {
      mix.attr(attrs::user_cell).set({});
    }
    b.connect_sink(g->get_output_pin("z"));
    auto q = mix.create_driver_pin("Y");
    if (backward) {
      const auto input = a.get_master_node().get_sink_pin("D");
      const auto x = input.get_driver_pin();
      input.del_sink(x);
      x.connect_sink(mix.create_sink_pin("A"));
      b.get_master_node().get_sink_pin("D").get_driver_pin().connect_sink(mix.create_sink_pin("B"));
      q.connect_sink(input);
      q = a;
    } else {
      a.connect_sink(mix.create_sink_pin("A"));
      b.connect_sink(mix.create_sink_pin("B"));
    }
    for (unsigned i = 0; i < (backward ? 1u : 4u); ++i) {
      const auto inv = d.cell(*g, "INVx1", std::format("after_{}", i));
      q.connect_sink(inv.create_sink_pin("A"));
      q = inv.create_driver_pin("Y");
    }
    q.connect_sink(g->get_output_pin("y"));
    if (balanced) {
      // Late inputs leave the D pins .05 ps more than the output. A move could gain half of that, which is noise.
      timing::fast::Synth_timing timer(*g, d.inputs);
      const auto& netlist = *timer.bound().netlist;
      float data = 1e9f, out = 1e9f;
      for (const auto pin : timer.engine().endpoint_pins()) {
        auto& slack = netlist.types().type(netlist.type_of(netlist.cell_of(pin))).sequential ? data : out;
        slack = std::min(slack, timer.engine().endpoint_setup_slack(pin));
      }
      d.inputs.sdc_text = std::format(
          "create_clock -name clk -period 80 [get_ports clk]\nset_input_delay -clock clk {} [get_ports {{a b}}]\nset_output_delay -clock clk 0 [all_outputs]\n",
          data - out - .05);
    }
    if (small_gain || small_miss) {
      const auto constrain = [&](float delay) {
        d.inputs.sdc_text = std::format("create_clock -name clk -period 50000 [get_ports clk]\nset_output_delay -clock clk {} [all_outputs]\n", delay);
      };
      constrain(0);
      timing::fast::Synth_timing timer(*g, d.inputs);
      constrain(timer.engine().wns() + (small_gain ? 200 : 5));
    }
    const std::array ladders{std::vector{ff}};
    const auto moved = tmap::retime_pipeline(*g, d.inputs, d.cells, ladders, 8, small_miss);
    if (balanced || small_gain || small_miss) {
      EXPECT_LT(moved.before, 0);
      EXPECT_TRUE(moved.module.empty());
      EXPECT_EQ(moved.trials, small_gain ? 1u : 0u);
    } else if (invalid_initial) {
      EXPECT_TRUE(moved.module.empty());
      EXPECT_EQ(moved.trials, 0u);
      EXPECT_EQ(driver_of(*g, "after_0", "A"), "a");
    } else if (protect) {
      EXPECT_TRUE(moved.module.empty());
      EXPECT_EQ(moved.trials, 0u);
      EXPECT_EQ(driver_of(*g, "after_0", "A"), "join");
    } else {
      EXPECT_EQ(moved.trials, 1u);
      EXPECT_GT(moved.after, moved.before);
      EXPECT_EQ(moved.left, "a");
      EXPECT_EQ(moved.right, "b");
      EXPECT_EQ(moved.backward, backward);
      EXPECT_EQ(driver_of(*g, "after_0", "A"), backward ? "join" : "a");
      EXPECT_EQ(driver_of(*g, "join", "B"), backward ? "b" : "drive_b");
    }
  }
}

TEST(DesignSizer, ThePlacedCellsKeepTheirNames) {
  for (const bool placed : {false, true}) {
    Design d(100);
    d.inputs.io_load_ff = 40;
    if (placed) {
      d.inputs.wire.places = std::make_shared<physical::Places>();
    }
    const auto graph = d.chain("INVx1", "INVx1");
    tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
    EXPECT_EQ(cell_of(*graph, "g1_"), "INVx4");
    EXPECT_TRUE(has(*graph, placed ? "g1_INVx1" : "g1_INVx4"));
  }
}

// The placement plans a buffer behind a driver that is too weak for its net, and that buffer is fast. A reader that shrinks takes the
// net under the driver's limit: the buffer goes and the weak driver has all the loads. A trial has to see that. Otherwise the whole
// pass is lost when the design is timed from scratch, with the area that other cells gave.
TEST(DesignSizer, AReaderThatShrinksMustNotCostItsNetTheTree) {
  auto weak = tmap::test::timed_cell("NOR2x1", 2, 1, {"A", "B"}, {10, 10}, 4, "!(A|B)");
  const std::string output = "pin(Y) { direction : output;";
  weak.insert(weak.find(output) + output.size(), " max_capacitance : 8;");
  Design d(50, true, weak + tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 0.25, "A"));
  d.inputs.io_load_ff = 1;
  d.inputs.wire.cap_ff_um = d.inputs.wire.res_ohm_um = 1e-6;
  d.inputs.wire.fanout_um = {
      {1, 1.}
  };
  auto placed = std::make_shared<physical::Parasitics>();
  placed->virtual_default = {"BUFx4", 16};
  d.inputs.placed = placed;
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_input("b", 2);
  top->add_input("c", 3);
  constexpr unsigned kReaders = 5;  // 1 fF each, and 4 fF of the inverter: 20 ps to a reader with the buffer, 34 ps without
  for (unsigned i = 0; i < kReaders + 2; ++i) {
    top->add_output(std::format("y{}", i), 4 + i);
  }
  const auto g = top->create_graph();
  const auto root = d.cell(*g, "NOR2x1", "root"), reader = d.cell(*g, "INVx4", "reader"), other = d.cell(*g, "INVx4", "other");
  g->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
  g->get_input_pin("b").connect_sink(root.create_sink_pin("B"));
  g->get_input_pin("c").connect_sink(other.create_sink_pin("A"));
  other.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", kReaders)));
  root.create_driver_pin("Y").connect_sink(reader.create_sink_pin("A"));
  reader.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", kReaders + 1)));
  for (unsigned i = 0; i < kReaders; ++i) {
    const auto leaf = d.cell(*g, "BUFx1", std::format("leaf{}", i));
    root.create_driver_pin("Y").connect_sink(leaf.create_sink_pin("A"));
    leaf.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
  }
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
  EXPECT_FALSE(stats.reverted) << stats.lost;
  EXPECT_GE(stats.wns_after_ps, 0);
  EXPECT_EQ(cell_of(*g, "reader"), "INVx4");
  EXPECT_EQ(cell_of(*g, "other"), "INVx1");
}

// The net that a buffer leaves behind has other loads than any net of the placement, so its wire is an estimate, and a slow one. A tree
// would hide that, but the placement plans none for the wire that it finds there. The buffer may only go when the net does without a tree.
TEST(DesignSizer, ABufferStaysWhenItsNetWouldNeedATree) {
  Design d(80, true, tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 0.25, "A"));
  d.inputs.io_load_ff = 1;
  d.inputs.wire.cap_ff_um = 1e-6;
  d.inputs.wire.res_ohm_um = 1000;
  d.inputs.wire.fanout_um = {
      {1, 1.}
  };
  constexpr unsigned kReaders = 4;
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  for (unsigned i = 0; i < kReaders; ++i) {
    top->add_output(std::format("y{}", i), 2 + i);
  }
  const auto g = top->create_graph();
  const auto driver = d.cell(*g, "INVx4", "driver"), buffer = d.cell(*g, "BUFx1", "buffer");
  g->get_input_pin("a").connect_sink(driver.create_sink_pin("A"));
  driver.create_driver_pin("Y").connect_sink(buffer.create_sink_pin("A"));
  auto places = std::make_shared<physical::Places>();
  places->cells = {
      {"driver",  {0, 0}},
      {"buffer", {20, 0}}
  };
  // The wires of the placement: 1 ohm to every pin.
  auto placed = std::make_shared<physical::Parasitics>();
  placed->virtual_default = {"BUFx4", 16};
  physical::Rc_net to_buffer, from_buffer;
  to_buffer.driver = "driver:Y";
  to_buffer.nodes = {
      {"driver:Y", 0},
      {"buffer:A", 0}
  };
  to_buffer.edges = {
      {0, 1, 1}
  };
  from_buffer.driver = "buffer:Y";
  from_buffer.nodes = {
      {"buffer:Y", 0}
  };
  for (unsigned i = 0; i < kReaders; ++i) {
    const auto name = std::format("reader{}", i);
    const auto reader = d.cell(*g, "INVx1", name);
    buffer.create_driver_pin("Y").connect_sink(reader.create_sink_pin("A"));
    reader.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
    places->cells.emplace(name, physical::Place{20, 0});
    from_buffer.nodes.push_back({name + ":A", 0});
    from_buffer.edges.push_back({0, i + 1, 1});
  }
  placed->nets = {to_buffer, from_buffer};
  d.inputs.placed = placed;
  d.inputs.wire.places = places;
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
  EXPECT_FALSE(stats.reverted) << stats.lost;
  EXPECT_EQ(cell_of(*g, "buffer"), "BUFx1");
  EXPECT_EQ(stats.removed + stats.dissolved, 0u);
}

// The root is too weak for its net, so the placement plans a tree there. The loads of the buffer would join that tree and slow down the
// urgent reader. A trial has to see that. Otherwise the whole pass is lost when the design is timed from scratch.
TEST(DesignSizer, LoadsThatJoinATreeAreNotFree) {
  auto weak = tmap::test::timed_cell("NOR2x1", 2, 1, {"A", "B"}, {10, 10}, 4, "!(A|B)");
  const std::string output = "pin(Y) { direction : output;";
  weak.insert(weak.find(output) + output.size(), " max_capacitance : 8;");
  Design d(139, true,
           weak + tmap::test::timed_cell("OR2x1", 2, 1, {"A", "B"}, {100, 100}, 4, "(A|B)") + tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 2, "A"));
  d.inputs.io_load_ff = 1;
  d.inputs.wire.cap_ff_um = d.inputs.wire.res_ohm_um = 1e-6;
  d.inputs.wire.fanout_um = {
      {1, 1.}
  };
  auto placed = std::make_shared<physical::Parasitics>();
  placed->virtual_default = {"BUFx4", 16};
  d.inputs.placed = placed;
  constexpr unsigned kNear = 8, kBehind = 6;
  auto top = d.library.create_io("top");
  for (unsigned i = 0; i < 4; ++i) {
    top->add_input(std::string(1, static_cast<char>('a' + i)), 1 + i);
  }
  for (unsigned i = 0; i < kNear + kBehind + 2; ++i) {
    top->add_output(std::format("y{}", i), 5 + i);
  }
  const auto g = top->create_graph();
  unsigned outputs = 0;
  const auto to_port = [&](auto& cell) { cell.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", outputs++))); };
  const auto root = d.cell(*g, "NOR2x1", "root"), urgent = d.cell(*g, "OR2x1", "urgent"), buffer = d.cell(*g, "BUFx1", "buffer"),
             other = d.cell(*g, "INVx4", "other");
  g->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
  g->get_input_pin("b").connect_sink(root.create_sink_pin("B"));
  g->get_input_pin("c").connect_sink(urgent.create_sink_pin("B"));
  g->get_input_pin("d").connect_sink(other.create_sink_pin("A"));
  root.create_driver_pin("Y").connect_sink(urgent.create_sink_pin("A"));
  root.create_driver_pin("Y").connect_sink(buffer.create_sink_pin("A"));
  to_port(urgent);
  to_port(other);
  for (unsigned i = 0; i < kNear + kBehind; ++i) {
    const auto reader = d.cell(*g, "INVx1", std::format("reader{}", i));
    (i < kNear ? root : buffer).create_driver_pin("Y").connect_sink(reader.create_sink_pin("A"));
    to_port(reader);
  }
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
  EXPECT_GE(stats.wns_before_ps, 0);
  EXPECT_FALSE(stats.reverted) << stats.lost;
  EXPECT_GE(stats.wns_after_ps, 0);
  EXPECT_EQ(cell_of(*g, "buffer"), "BUFx1");
  EXPECT_EQ(cell_of(*g, "other"), "INVx1");
}

TEST(DesignSizer, TimingAliasIsNotADirectBufferEdge) {
  Design d(300);
  const auto g = buffered(d, true);
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.area_sweeps = 0, .max_fanout = 16});
  EXPECT_LT(stats.wns_before_ps, 0);
  EXPECT_EQ(stats.hoisted, 0u);
  EXPECT_EQ(driver_of(*g, "g1_", "A"), "alias");
}

TEST(DesignSizer, BypassingTheLastLoadRetiresTheTreeCell) {
  // The target moves onto the stem first, deleting the branch. The timer
  // can still move the branch's own input to reduce the load on the side
  // path. Replaying that second move must not dereference the dead branch.
  Design d(300);
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_output("y", 2);
  top->add_output("z", 3);
  auto g = top->create_graph();
  const auto stem = d.cell(*g, "BUFx1", "stem"), branch = d.cell(*g, "BUFx1", "branch");
  const auto target = d.cell(*g, "INVx1", "target"), side = d.cell(*g, "INVx1", "side");
  g->get_input_pin("a").connect_sink(stem.create_sink_pin("A"));
  auto feed = stem.create_driver_pin("Y");
  feed.connect_sink(branch.create_sink_pin("A"));
  feed.connect_sink(side.create_sink_pin("A"));
  branch.create_driver_pin("Y").connect_sink(target.create_sink_pin("A"));
  target.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  side.create_driver_pin("Y").connect_sink(g->get_output_pin("z"));
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 1, .area_sweeps = 0, .max_fanout = 16});
  EXPECT_EQ(stats.removed, 1u);
  EXPECT_FALSE(has(*g, "branch"));
  EXPECT_EQ(driver_of(*g, "target", "A"), "stem");
}

TEST(DesignSizer, ComposeInputPhasesAndSizeEachRemainingDriver) {
  Design d(95);  // the slack of 7 ps is inside the guard band
  d.inputs.io_load_ff = 5;
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_output("y", 2);
  top->add_output("z", 3);
  auto g = top->create_graph();
  const auto stem = d.cell(*g, "BUFx1", "stem"), fork = d.cell(*g, "INVx4", "fork");
  const auto neg = d.cell(*g, "BUFx1", "neg"), pos = d.cell(*g, "INVx1", "pos");
  g->get_input_pin("a").connect_sink(stem.create_sink_pin("A"));
  stem.create_driver_pin("Y").connect_sink(fork.create_sink_pin("A"));
  auto feed = fork.create_driver_pin("Y");
  feed.connect_sink(neg.create_sink_pin("A"));
  feed.connect_sink(pos.create_sink_pin("A"));
  neg.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  pos.create_driver_pin("Y").connect_sink(g->get_output_pin("z"));
  const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, {.realize = true, .shield_window = 0.1f});
  EXPECT_TRUE(built.data_chain);
  EXPECT_EQ(built.buffers, 0u);
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                       {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 4, .setup_guard = 0, .size_passing_path = true});
  EXPECT_EQ(stats.removed, 2u);
  EXPECT_EQ(stats.flipped, 2u);
  EXPECT_FALSE(has(*g, "stem"));
  EXPECT_FALSE(has(*g, "fork"));
  EXPECT_EQ(cell_of(*g, "neg"), "INVx2");
  EXPECT_EQ(cell_of(*g, "pos"), "BUFx1");
  EXPECT_GT(stats.wns_after_ps, stats.wns_before_ps);
  EXPECT_LT(stats.area_after, stats.area_before);
}

TEST(DesignSizer, FoldedInputKeepsItsLoadBudgetDuringDelaySizing) {
  Design d(100);
  const auto graph = d.chain("INVx2", "BUFx1");
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.area_sweeps = 0, .max_fanout = 4, .setup_guard = 0, .size_passing_path = true});
  EXPECT_EQ(stats.removed, 1u);
  EXPECT_EQ(cell_of(*graph, "g1_"), "INVx2");
  EXPECT_GT(stats.wns_after_ps, stats.wns_before_ps);
}

TEST(DesignSizer, InversionTransferRespectsUpstreamLibertyLimit) {
  for (const bool limited : {false, true}) {
    Design d(2000);
    d.inputs.io_load_ff = 1;
    if (limited) {
      auto& lib = d.inputs.liberty_text;
      lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(NAND2x1)"))) + 1, " max_fanout : 1; ");
      d.cells = tmap::test::timed_library_of(lib);
    }
    auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_input("b", 2);
    auto graph = io->create_graph();
    const auto src = d.cell(*graph, "NAND2x1", "src"), fork = d.cell(*graph, "INVx2", "fork");
    graph->get_input_pin("a").connect_sink(src.create_sink_pin("A"));
    graph->get_input_pin("b").connect_sink(src.create_sink_pin("B"));
    src.create_driver_pin("Y").connect_sink(fork.create_sink_pin("A"));
    const auto feed = fork.create_driver_pin("Y");
    for (int i = 0; i < 2; ++i) {
      const auto name = std::format("y{}", i);
      io->add_output(name, 3 + i);
      const auto leaf = d.cell(*graph, "INVx1", std::format("leaf{}", i));
      feed.connect_sink(leaf.create_sink_pin("A"));
      leaf.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
    }
    const auto stats
        = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 4, .size_passing_path = true});
    EXPECT_EQ(stats.flipped, limited ? 0u : 2u);
    EXPECT_EQ(has(*graph, "fork"), limited);
  }
}

TEST(DesignSizer, PreserveControlsAndUncompensatedEdges) {
  for (const std::string_view scenario : {"clock", "reset", "boundary", "output", "fanout", "sdc"}) {
    SCOPED_TRACE(scenario);
    Design d(2000);
    d.inputs.io_load_ff = 5;
    const auto g = d.chain("INVx2", "BUFx1");
    const auto input = g->get_input_pin("a");
    const auto fork = input.out_edges().front().sink.get_master_node();
    const auto feed = fork.get_driver_pin("Y");
    if (scenario == "clock" || scenario == "reset") {
      gu::add_signal_roles(input, scenario == "clock" ? attrs::signal_clock : attrs::signal_reset);
    } else if (scenario == "boundary") {
      gu::set_color(feed.out_edges().front().sink.get_master_node(), 7);
    } else if (scenario == "output") {
      d.library.find_io("top")->add_output("other", 3);
      feed.connect_sink(g->get_output_pin("other"));
    } else {
      d.library.find_io("top")->add_output("other", 3);
      d.library.find_io("top")->add_output("side", 4);
      const auto pos = d.cell(*g, "INVx1", "pos"), side = d.cell(*g, "INVx1", "side");
      feed.connect_sink(pos.create_sink_pin("A"));
      pos.create_driver_pin("Y").connect_sink(g->get_output_pin("other"));
      input.connect_sink(side.create_sink_pin("A"));
      side.create_driver_pin("Y").connect_sink(g->get_output_pin("side"));
      if (scenario == "sdc") {
        d.inputs.sdc_text += "set_max_fanout 2 [current_design]\n";
      }
    }
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                         {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = scenario == "fanout" ? 2u : 4u, .size_passing_path = true});
    EXPECT_EQ(stats.flipped, 0u);
    EXPECT_TRUE(cell_of(*g, "g0_").starts_with("INV"));
    if (scenario == "clock" || scenario == "reset" || scenario == "boundary") {
      EXPECT_EQ(stats.removed, 0u);
    }
  }
}

TEST(DesignSizer, WithoutACapTheTreeStays) {
  Design d(300);
  const auto g = buffered(d);
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells);
  EXPECT_EQ(stats.hoisted, 0u);
  EXPECT_TRUE(has(*g, "t0_"));
}

TEST(DesignSizer, ABufferOutsideTheWindowIsDissolved) {
  // 2000 ps: every cell clears the 200 ps guard band, and the buffer's one load fits on the input.
  Design d(2000);
  const auto g = buffered(d);
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
  EXPECT_EQ(stats.dissolved, 1u);
  EXPECT_EQ(stats.removed, 1u);
  EXPECT_FALSE(has(*g, "t0_"));
  EXPECT_GT(stats.wns_after_ps, 200);
}

TEST(DesignSizer, FinalRecoveryProtectsTheAchievedDelayEvenOnARelaxedClock) {
  // A 420 ps critical path. At 10%, the other path can take 378 ps:
  // x2 (210 ps) fits but x1 (410 ps) does not. At 60%, only x4 fits.
  for (const double margin : {0., 10., 60., 100.}) {
    SCOPED_TRACE(margin);
    Design d(2000);
    const auto io = d.library.create_io("top");
    const auto g = io->create_graph();
    for (int i = 0; i < 2; ++i) {
      const auto a = std::format("a{}", i), y = std::format("y{}", i);
      io->add_input(a, i + 1);
      io->add_output(y, i + 3);
      const auto gate = d.cell(*g, i ? "INVx4" : "BUFx1", std::format("g{}_cell", i));
      g->get_input_pin(a).connect_sink(gate.create_sink_pin("A"));
      gate.create_driver_pin("Y").connect_sink(g->get_output_pin(y));
    }
    const auto result = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 0, .recovery_margin_percent = margin});
    EXPECT_FALSE(result.reverted);
    EXPECT_EQ(result.downsized, margin == 10 ? 1u : 0u);
    EXPECT_EQ(cell_of(*g, "g1_"), margin == 10 ? "INVx2" : "INVx4");
    EXPECT_FLOAT_EQ(result.wns_after_ps, result.wns_before_ps);
  }
}

TEST(DesignSizer, FinalRecoveryCollapsesOnlyLegalDataBranches) {
  // A late 420 ps path beside a shorter data tree. The four loads fit
  // directly on its driver except when a lower limit or boundary intervenes.
  for (const std::string_view scenario :
       {"direct", "flat", "fanout", "sdc", "liberty", "capacitance", "crossing", "explicit", "clock", "reset", "hold", "masked_hold"}) {
    SCOPED_TRACE(scenario);
    Design d(380);
    const bool hold = scenario == "hold" || scenario == "masked_hold";
    if (scenario == "sdc") {
      d.inputs.sdc_text += "set_max_fanout 2 [current_design]\n";
    } else if (hold) {
      // Removing both levels shortens the path from 288 to 252 ps. A
      // separate -50 ps hold miss at y would hide that new -23 ps miss
      // from a check of the clock's worst hold slack alone.
      d.inputs.sdc_text += "set_output_delay -clock v -max 0 [all_outputs]\nset_output_delay -clock v -min -275 [get_ports {z0 z1 z2 z3}]\n";
      if (scenario == "masked_hold") {
        d.inputs.sdc_text += "set_output_delay -clock v -min -470 [get_ports y]\n";
      }
    } else if (scenario == "liberty" || scenario == "capacitance") {
      auto& lib = d.inputs.liberty_text;
      lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(INVx1)"))) + 1, scenario == "liberty" ? " max_fanout : 2; " : " max_capacitance : 2; ");
      d.cells = tmap::test::timed_library_of(lib);
    }
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_input("b", 2);
    io->add_output("y", 3);
    const auto g = io->create_graph();
    const auto slow = d.cell(*g, "BUFx1", "slow");
    g->get_input_pin("a").connect_sink(slow.create_sink_pin("A"));
    slow.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
    const auto driver = d.cell(*g, "INVx1", "source");
    g->get_input_pin("b").connect_sink(driver.create_sink_pin("A"));
    const auto parent = driver.create_driver_pin("Y");
    if (scenario == "reset" || scenario == "clock") {
      gu::add_signal_roles(parent, scenario == "reset" ? attrs::signal_reset : attrs::signal_clock);
    }
    const auto root = d.cell(*g, "BUFx1", "root");
    parent.connect_sink(root.create_sink_pin("A"));
    const auto fork = root.create_driver_pin("Y");
    for (int i = 0; i < 2; ++i) {
      const auto stage = d.cell(*g, "BUFx1", std::format("stage{}", i));
      if (scenario == "crossing") {
        gu::set_color(stage, 7);
      } else if (scenario == "explicit") {
        stage.attr(attrs::user_cell).set({});
      }
      fork.connect_sink(stage.create_sink_pin("A"));
      const auto branch = stage.create_driver_pin("Y");
      for (int j = 0; j < 2; ++j) {
        const auto n = 2 * i + j;
        const auto name = std::format("z{}", n);
        io->add_output(name, 4 + n);
        const auto leaf = d.cell(*g, hold ? "INVx2" : "INVx4", std::format("g{}_leaf", n));
        branch.connect_sink(leaf.create_sink_pin("A"));
        leaf.create_driver_pin("Y").connect_sink(g->get_output_pin(name));
      }
    }
    const auto cap = scenario == "flat" ? 0u : scenario == "fanout" ? 2u : 4u;
    const auto result
        = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = cap, .recovery_margin_percent = 10});
    EXPECT_EQ(result.reverted, hold) << result.lost;
    EXPECT_TRUE(has(*g, "slow"));
    EXPECT_LT(result.wns_before_ps, 0);
    EXPECT_FLOAT_EQ(result.wns_after_ps, result.wns_before_ps);
    EXPECT_FLOAT_EQ(result.tns_after_ps, result.tns_before_ps);
    EXPECT_DOUBLE_EQ(result.area_after, area_of(*g, d.cells));
    if (scenario == "direct" || scenario == "flat") {
      EXPECT_EQ(result.dissolved, 3u);
      EXPECT_EQ(result.downsized, 4u);
      for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(driver_of(*g, std::format("g{}_", i), "A"), "source");
      }
    } else if (hold) {
      EXPECT_EQ(result.lost, "hold");
      if (scenario == "masked_hold") {
        timing::fast::Synth_timing timed(*g, d.inputs);
        EXPECT_NEAR(timed.engine().report().clocks.front().hold_wns_ps, -50, .01f);
      }
      EXPECT_TRUE(has(*g, "root"));
      EXPECT_TRUE(has(*g, "stage0"));
      EXPECT_TRUE(has(*g, "stage1"));
    } else if (scenario == "clock" || scenario == "reset" || scenario == "crossing") {
      EXPECT_EQ(result.dissolved, 0u);
    } else {
      EXPECT_LE(result.dissolved, 1u);
      EXPECT_TRUE(has(*g, "stage0"));
      EXPECT_TRUE(has(*g, "stage1"));
    }
    EXPECT_EQ(timing::fast::Synth_timing(*g, d.inputs).engine().report().capacitance_violations, 0u);
  }
}

TEST(DesignSizer, OnlyTheBufferThatMakesAPathLateStays) {
  // Four times an inverter with one load of its own and a tree buffer for six more. Without the buffer it drives all seven,
  // and its own load waits 20 ps longer. Only the path through z1, 12 ps beyond the guard band, has no time for that.
  Design d(2000);
  d.inputs.sdc_text += "set_output_delay 1360 -clock v [get_ports z1]\n";
  const auto io = d.library.create_io("top");
  const auto g = io->create_graph();
  hhds::Port_id port = 1;
  const auto leaf = [&](const auto& from, const std::string& name) {
    const auto inv = d.cell(*g, "INVx1", "g_" + name);
    from.connect_sink(inv.create_sink_pin("A"));
    io->add_output(name, port++);
    inv.create_driver_pin("Y").connect_sink(g->get_output_pin(name));
  };
  for (int i = 0; i < 4; ++i) {
    io->add_input(std::format("a{}", i), port++);
    const auto root = d.cell(*g, "INVx1", std::format("r{}", i)), buffer = d.cell(*g, "BUFx1", std::format("t{}", i));
    g->get_input_pin(std::format("a{}", i)).connect_sink(root.create_sink_pin("A"));
    const auto net = root.create_driver_pin("Y"), branch = buffer.create_driver_pin("Y");
    leaf(net, std::format("z{}", i));
    net.connect_sink(buffer.create_sink_pin("A"));
    for (int j = 0; j < 6; ++j) {
      leaf(branch, std::format("y{}_{}", i, j));
    }
  }
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 1, .max_fanout = 16});
  EXPECT_EQ(stats.dissolved, 3u);
  EXPECT_EQ(stats.trials, 2u);  // all four at once, then without the one that made its path late
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(has(*g, std::format("t{}", i)), i == 1) << i;
  }
  EXPECT_NEAR(stats.wns_after_ps, 212, .5);
}

TEST(DesignSizer, ABufferWhoseLoadsPassTheCapStays) {
  // The input carries the buffer and two more loads: with a cap of two the buffer's load does not fit there.
  Design d(2000);
  const auto g = buffered(d);
  for (const auto& [name, pos] : {
           std::pair{"z", 3},
           std::pair{"w", 4}
  }) {
    d.library.find_io("top")->add_output(name, pos);
    const auto side = d.cell(*g, "INVx1", std::format("g{}_INVx1", pos));
    g->get_input_pin("a").connect_sink(side.create_sink_pin("A"));
    side.create_driver_pin("Y").connect_sink(g->get_output_pin(name));
  }
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 2});
  EXPECT_EQ(stats.dissolved, 0u);
  EXPECT_TRUE(has(*g, "t0_"));
}

TEST(DesignSizer, ResetCapPreventsDissolvingABuffer) {
  Design d(2000);
  const auto g = buffered(d);
  const auto root = g->get_input_pin("a");
  gu::add_signal_roles(root, attrs::signal_reset);
  const auto stage = root.out_edges().front().sink.get_master_node().get_driver_pin("Y");
  for (const auto& [source, name, pos] : {
           std::tuple{ root, "z", 3},
           std::tuple{stage, "w", 4}
  }) {
    d.library.find_io("top")->add_output(name, pos);
    const auto side = d.cell(*g, "INVx1", std::format("g{}_INVx1", pos));
    source.connect_sink(side.create_sink_pin("A"));
    side.create_driver_pin("Y").connect_sink(g->get_output_pin(name));
  }
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16, .reset_max = 2});
  EXPECT_EQ(stats.dissolved, 0u);
  EXPECT_TRUE(has(*g, "t0_"));
}

// The loads of a clock net answer to the clock caps (the stages under a gate, the leaves), which are not the
// data cap: the sizer hands no load to a clock net, however much room the data cap would leave.
TEST(DesignSizer, AClockNetTakesNoLoadFromADissolvedBuffer) {
  for (const uint32_t reset_max : {0u, 8u}) {
    Design d(2000);
    const auto g = buffered(d);
    gu::add_signal_roles(g->get_input_pin("a"), attrs::signal_clock);
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16, .reset_max = reset_max});
    EXPECT_EQ(stats.dissolved, 0u) << reset_max;
    EXPECT_TRUE(has(*g, "t0_")) << reset_max;
  }
}

TEST(DesignSizer, AReceiverAbsorbsALoneInverterWithItsTwin) {
  // a -> INV -> XOR2.A, b -> XOR2.B: the XOR2 becomes an XNOR2 reading a, and the inverter goes.
  const std::string gates
      = tmap::test::timed_cell("XOR2x1", 2, 1, {"A", "B"}, {15, 15}, 4, "(A^B)") + tmap::test::timed_cell("XNOR2x1", 2, 1, {"A", "B"}, {15, 15}, 4, "!(A^B)");
  Design d(300, true, gates);
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_input("b", 2);
  top->add_output("y", 3);
  auto g = top->create_graph();
  const auto inv = d.cell(*g, "INVx1", "n0_INVx1"), gate = d.cell(*g, "XOR2x1", "g1_XOR2x1");
  g->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
  inv.create_driver_pin("Y").connect_sink(gate.create_sink_pin("A"));
  g->get_input_pin("b").connect_sink(gate.create_sink_pin("B"));
  gate.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16});
  EXPECT_EQ(stats.flipped, 1u);
  EXPECT_FALSE(has(*g, "n0_"));
  EXPECT_EQ(cell_of(*g, "g1_"), "XNOR2x1");
  for (const auto pin : {"A", "B"}) {
    EXPECT_NE(driver_of(*g, "g1_", pin), "n0_INVx1");
  }
}

TEST(DesignSizer, ReuseSizesOnlyWithTheSameTimerAndAnIntactPlan) {
  const tmap::Design_size_options opts{.history = testing::TempDir() + "/sizing/chain"};
  const auto size = [&](double period, bool default_arcs = false) {
    Design d(period);
    d.inputs.model.default_arcs = default_arcs;
    const auto graph = d.chain("INVx1", "INVx1");
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, opts);
    EXPECT_EQ(cell_of(*graph, "g1_"), period == 300 ? "INVx2" : "INVx1");
    timing::fast::Synth_timing written(*graph, d.inputs);
    EXPECT_NEAR(written.engine().wns(), stats.wns_after_ps, 0.01);
    return stats;
  };
  EXPECT_GT(size(300).trials, 0u);
  const auto same = size(300);
  EXPECT_EQ(same.trials, 0u);
  EXPECT_EQ(same.searched, 0u);
  EXPECT_EQ(same.reused, 2u);
  EXPECT_EQ(size(300, true).reused, 0u) << "a timer that counts other arcs";
  EXPECT_EQ(size(600).reused, 0u);
  std::ofstream(opts.history) << "truncated";
  EXPECT_EQ(size(600).reused, 0u);
}

TEST(DesignSizer, ReplayTracksPerNetVirtualFanout) {
  const tmap::Design_size_options opts{.history = testing::TempDir() + "/sizing/virtual"};
  const auto size = [&](uint32_t limit) {
    Design d(300);
    d.chain("INVx1", "INVx1");
    d.inputs.virtual_input_buffer = "BUFx1";
    d.inputs.virtual_data_limits = [limit](const auto& bound, const auto&) {
      return timing::fast::Report_inputs::Data_limits{.caps = std::vector<uint32_t>(bound.netlist->nets(), limit)};
    };
    return tmap::size_design(d.library, "top", d.inputs, d.cells, opts);
  };
  EXPECT_EQ(size(8).reused, 0u);
  EXPECT_EQ(size(8).reused, 2u);
  EXPECT_EQ(size(4).reused, 0u);
}

TEST(DesignSizer, ReplayRemovesTheDissolvedBuffer) {
  const tmap::Design_size_options opts{.max_fanout = 16, .history = testing::TempDir() + "/sizing/dissolve"};
  for (bool warm : {false, true}) {
    Design d(2000);
    const auto graph = buffered(d);
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, opts);
    EXPECT_EQ(stats.dissolved, 1u);
    EXPECT_EQ(stats.removed, 1u);
    EXPECT_FALSE(has(*graph, "t0_"));
    EXPECT_EQ(stats.searched == 0, warm);
    EXPECT_EQ(stats.trials == 0, warm);
  }
}

TEST(DesignSizer, ReplayRemovesTheBypassedBuffer) {
  const tmap::Design_size_options opts{.max_fanout = 16, .history = testing::TempDir() + "/sizing/tree"};
  for (bool warm : {false, true}) {
    Design d(300);
    const auto graph = buffered(d);
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, opts);
    EXPECT_EQ(stats.hoisted, 1u);
    EXPECT_EQ(stats.removed, 1u);
    EXPECT_FALSE(has(*graph, "t0_"));
    EXPECT_EQ(stats.searched == 0, warm);
    EXPECT_EQ(stats.trials == 0, warm);
  }
}

TEST(DesignSizer, ReplayGoesOnBesideAnOperationThatNoLongerFits) {
  // The buffer of B hands its two loads to the net of A. An edit then gives that net more loads in A, and there is no room
  // for them. The buffer stays and the cells on its nets are searched again. The record of the others holds.
  const tmap::Design_size_options opts{.max_fanout = 4, .history = testing::TempDir() + "/sizing/unfit"};
  enum class Run { first, edited, again };
  for (const auto run : {Run::first, Run::edited, Run::again}) {
    Design d(2000);
    const uint32_t loads = run == Run::first ? 1 : 3;
    const auto a = d.library.create_io("A"), b = d.library.create_io("B"), top = d.library.create_io("top");
    a->add_input("i", 1);
    a->add_output("o", 2);
    for (uint32_t k = 0; k < loads; ++k) {
      a->add_output(std::format("o{}", k), 3 + k);
      top->add_output(std::format("ya{}", k), 6 + k);
    }
    const auto ga = a->create_graph();
    const auto drive = d.cell(*ga, "INVx2", "drive");
    ga->get_input_pin("i").connect_sink(drive.create_sink_pin("A"));
    const auto net = drive.create_driver_pin("Y");
    net.connect_sink(ga->get_output_pin("o"));
    for (uint32_t k = 0; k < loads; ++k) {
      const auto load = d.cell(*ga, "INVx1", std::format("load{}", k));
      net.connect_sink(load.create_sink_pin("A"));
      load.create_driver_pin("Y").connect_sink(ga->get_output_pin(std::format("o{}", k)));
    }
    b->add_input("i", 1);
    b->add_input("j", 2);
    const auto gb = b->create_graph();
    const auto tree = d.cell(*gb, "BUFx1", "tree");
    gb->get_input_pin("i").connect_sink(tree.create_sink_pin("A"));
    for (const auto* name : {"left", "right", "beside"}) {
      b->add_output(name, 3 + (name[0] == 'r') + 2 * (name[0] == 'b'));
      const auto cell = d.cell(*gb, name[0] == 'b' ? "INVx4" : "INVx1", name);
      (name[0] == 'b' ? gb->get_input_pin("j") : tree.create_driver_pin("Y")).connect_sink(cell.create_sink_pin("A"));
      cell.create_driver_pin("Y").connect_sink(gb->get_output_pin(name));
    }
    top->add_input("a", 1);
    top->add_input("b", 2);
    const auto gt = top->create_graph();
    const auto instance = [&](const auto& io, const char* name) {
      auto node = gu::create_typed_node(*gt, Ntype_op::Sub);
      node.set_subnode(io);
      node.attr(hhds::attrs::name).set(std::string(name));
      return node;
    };
    const auto ua = instance(a, "ua"), ub = instance(b, "ub");
    gt->get_input_pin("a").connect_sink(ua.create_sink_pin(1));
    ua.create_driver_pin(2).connect_sink(ub.create_sink_pin(1));
    gt->get_input_pin("b").connect_sink(ub.create_sink_pin(2));
    for (uint32_t k = 0; k < loads; ++k) {
      ua.create_driver_pin(3 + k).connect_sink(gt->get_output_pin(std::format("ya{}", k)));
    }
    for (uint32_t k = 0; k < 3; ++k) {
      top->add_output(std::format("yb{}", k), 10 + k);
      ub.create_driver_pin(3 + k).connect_sink(gt->get_output_pin(std::format("yb{}", k)));
    }
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, opts);
    EXPECT_FALSE(stats.reverted);
    EXPECT_EQ(cell_of(*gb, "beside"), "INVx1");
    EXPECT_EQ(has(*gb, "tree"), run != Run::first);
    EXPECT_EQ(stats.reused, run == Run::first ? 0u : run == Run::edited ? 4u : 8u);
    EXPECT_EQ(stats.boundary, run == Run::edited ? 3u : 0u);  // the buffer and its loads
    EXPECT_EQ(stats.searched, run == Run::first ? 6u : run == Run::edited ? 7u : 0u);
  }
}

TEST(DesignSizer, ReopenOnlyTheFirstCellAcrossAChangedBoundary) {
  // A -> B -> C. Change the cell driving the output of A. Even though B has
  // two cells, the only one to reopen is its first, never C.
  for (bool cross : {false, true}) {
    const tmap::Design_size_options opts{.history = testing::TempDir() + (cross ? "/sizing/cross" : "/sizing/local"), .cross_boundary = cross};
    for (bool edit : {false, true}) {
      Design d(300);
      modules(d, {"A", "B", "C"}, edit ? "A" : "");
      const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, opts);
      EXPECT_EQ(stats.reused, edit ? 4u : 0u);
      EXPECT_EQ(stats.boundary, edit && cross ? 1u : 0u);
      EXPECT_EQ(stats.searched, edit ? (cross ? 3u : 2u) : 6u);
      EXPECT_EQ(stats.upsized, 1u);
      EXPECT_GE(stats.wns_after_ps, 0);
    }
  }
}

TEST(DesignSizer, AFinishedModuleKeepsItsCells) {
  // The inverter that drives the output has to grow. It is in B.
  for (const std::string name : {"", "A", "B"}) {
    SCOPED_TRACE(name);
    Design d(300);
    modules(d, {"A", "B"});
    timing::fast::Design_part finished;
    if (!name.empty()) {
      finished.modules.insert(name);
    }
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.realized = true, .settled = &finished});
    EXPECT_EQ(stats.searched, name.empty() ? 4u : 2u);
    EXPECT_EQ(stats.wns_after_ps >= 0, name != "B");
    for (const auto* cell : {"first", "last"}) {
      EXPECT_TRUE(name.empty() || cell_of(*d.library.find_io(name)->get_graph(), cell) == "INVx1") << cell;
    }
    EXPECT_FALSE(stats.reverted);
  }
}

TEST(DesignSizer, ASingleCellCanBeFinished) {
  for (const std::string name : {"first", "last"}) {
    SCOPED_TRACE(name);
    Design d(300);
    modules(d, {"A", "B"});
    const timing::fast::Design_part finished{
        .cells = {{"B", {name}}}
    };
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.realized = true, .settled = &finished});
    EXPECT_EQ(stats.searched, 3u);
    EXPECT_EQ(stats.wns_after_ps >= 0, name != "last");
    EXPECT_EQ(cell_of(*d.library.find_io("B")->get_graph(), name), "INVx1");
  }
}

TEST(DesignSizer, AFinishedModuleKeepsItsBuffers) {
  // The buffer in B has one load, and the net in front of it has room for that one.
  for (const bool finished : {false, true}) {
    Design d(2000);
    const auto a = d.library.create_io("A"), b = d.library.create_io("B"), top = d.library.create_io("top");
    for (const auto& io : {a, b, top}) {
      io->add_input("i", 1);
      io->add_output("o", 2);
    }
    const auto drive = d.cell(*a->create_graph(), "INVx2", "drive");
    a->get_graph()->get_input_pin("i").connect_sink(drive.create_sink_pin("A"));
    drive.create_driver_pin("Y").connect_sink(a->get_graph()->get_output_pin("o"));
    const auto gb = b->create_graph();
    const auto tree = d.cell(*gb, "BUFx1", "tree"), load = d.cell(*gb, "INVx1", "load");
    gb->get_input_pin("i").connect_sink(tree.create_sink_pin("A"));
    tree.create_driver_pin("Y").connect_sink(load.create_sink_pin("A"));
    load.create_driver_pin("Y").connect_sink(gb->get_output_pin("o"));
    const auto gt = top->create_graph();
    auto prev = gt->get_input_pin("i");
    for (const auto& io : {a, b}) {
      auto node = gu::create_typed_node(*gt, Ntype_op::Sub);
      node.set_subnode(io);
      node.attr(hhds::attrs::name).set("u" + std::string(io->get_name()));
      prev.connect_sink(node.create_sink_pin(1));
      prev = node.create_driver_pin(2);
    }
    prev.connect_sink(gt->get_output_pin("o"));
    const timing::fast::Design_part settled = finished ? timing::fast::Design_part{.modules = {"B"}} : timing::fast::Design_part{};
    const auto stats
        = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 4, .cross_boundary = true, .realized = true, .settled = &settled});
    EXPECT_FALSE(stats.reverted);
    EXPECT_EQ(has(*gb, "tree"), finished);
  }
}

TEST(DesignSizer, PassingPathSizingRespectsSelectionCeiling) {
  for (const bool enabled : {false, true}) {
    Design d(450);  // the path takes 424 ps, so the slack is inside the guard band
    d.inputs.critical_targets->max_cell_percent = enabled ? 100 : 0;
    const auto graph = d.chain("INVx1", "INVx1");
    const auto stats
        = tmap::size_design(d.library, "top", d.inputs, d.cells, {.area_sweeps = 0, .max_fanout = 16, .setup_guard = 0, .size_passing_path = true});
    EXPECT_GT(stats.wns_before_ps, 0);
    EXPECT_EQ(stats.wns_after_ps > stats.wns_before_ps, enabled);
    EXPECT_EQ(cell_of(*graph, "g1_"), enabled ? "INVx4" : "INVx1");
  }
}

TEST(DesignSizer, TheLeastGainIsAShareOfTheCriticalPath) {
  // INVx2 in place of the last INVx1 halves its 4 L but costs the first inverter 1. The path takes about 23.
  for (const auto& [load, gains] : {
           std::pair{ .51,  true}, // .02, the tenth part of a percent
           std::pair{.5004, false}
  }) {
    for (const int unit : {1, 100}) {
      SCOPED_TRACE(std::format("load {} at {} ps", load, unit));
      Design d(20, true, "", unit);
      d.inputs.io_load_ff = load;
      const auto graph = d.chain("INVx4", "INVx1");
      const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.area_sweeps = 0, .max_fanout = 16, .setup_guard = 0});
      EXPECT_LT(stats.wns_before_ps, 0);
      EXPECT_EQ(cell_of(*graph, "g1_"), gains ? "INVx2" : "INVx1") << stats.wns_before_ps << " " << stats.wns_after_ps;
    }
  }
}

TEST(DesignSizer, SweepsGoOnWhileTheyGainAShareOfTheCriticalPath) {
  // Four paths of 50 to 48.8, and a sweep changes one cell. Each gains .4, up to the next path. When a search sets the longer period no
  // cell is in the critical window, and the sweep has to find the slowest path by itself.
  for (const double period : {52., 100.}) {
    for (const int unit : {1, 100}) {
      SCOPED_TRACE(std::format("period {} at {} ps", period, unit));
      Design d(period, true, "", unit);
      if (period > 60) {
        d.inputs.setup_periods["v"] = period * unit;
      }
      d.inputs.critical_targets->max_cell_percent = 25;
      const auto top = d.library.create_io("top");
      for (int i = 0; i < 4; ++i) {
        top->add_input(std::format("a{}", i), 1 + i);
        top->add_output(std::format("y{}", i), 5 + i);
        d.inputs.sdc_text += std::format("set_load {} [get_ports y{}]\n", 10 - .1 * i, i);
      }
      const auto graph = top->create_graph();
      for (int i = 0; i < 4; ++i) {
        const auto inv = d.cell(*graph, "INVx1", std::format("g{}_INVx1", i));
        graph->get_input_pin(std::format("a{}", i)).connect_sink(inv.create_sink_pin("A"));
        inv.create_driver_pin("Y").connect_sink(graph->get_output_pin(std::format("y{}", i)));
      }
      const auto stats
          = tmap::size_design(d.library, "top", d.inputs, d.cells, {.area_sweeps = 0, .max_fanout = 16, .setup_guard = 0, .size_passing_path = true});
      EXPECT_GT(stats.wns_before_ps, 0);
      EXPECT_EQ(stats.upsized, 4u);
      EXPECT_GE(stats.sweeps, 4u);
    }
  }
}

TEST(DesignSizer, TiedPassingOutputsImproveTogether) {
  Design d(430);  // 410 ps
  const auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_output("y", 2);
  top->add_output("z", 3);
  const auto graph = top->create_graph();
  for (const auto* name : {"y", "z"}) {
    const auto inv = d.cell(*graph, "INVx1", std::string(name) + "_INVx1");
    graph->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
    inv.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
  }
  const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells, {.area_sweeps = 0, .max_fanout = 16, .setup_guard = 0, .size_passing_path = true});
  EXPECT_GT(stats.wns_after_ps, stats.wns_before_ps);
  EXPECT_EQ(cell_of(*graph, "y_"), "INVx4");
  EXPECT_EQ(cell_of(*graph, "z_"), "INVx4");
}

TEST(DesignSizer, FinalBufferFollowsThePortLoadEvenWithSlackToSpare) {
  // The stronger cells cost more input capacitance on the preceding
  // inverter. At 10 fF the middle drive gives the earliest output.
  const auto extra = tmap::test::timed_cell("BUFx2", 4, 2, {"A"}, {20}, 2, "A") + tmap::test::timed_cell("BUFx4", 8, 7, {"A"}, {20}, 1, "A");
  for (const auto& [load, cell, delay] : {
           std::tuple{  1, "BUFx1",  38},
           std::tuple{ 10, "BUFx2",  58},
           std::tuple{100, "BUFx4", 158}
  }) {
    SCOPED_TRACE(load);
    Design d(2000, true, extra);
    d.inputs.sdc_text += std::format("set_load {} [get_ports y]\n", load);
    const auto g = d.chain("INVx1", "BUFx1");
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.size_output_buffers = true});
    EXPECT_FALSE(sized.reverted);
    EXPECT_NEAR(sized.wns_after_ps, 2000 - delay, .1);
    EXPECT_EQ(cell_of(*g, "g1_"), cell);
  }
}

TEST(DesignSizer, FastOutputIsolationStaysWhereThePathNeedsIt) {
  // The path takes 58 ps alone and 21 ps with the output isolated. With time to spare a stronger inverter does it for less.
  // BSYN's final sizing keeps the faster stage even if the direct connection also meets the requested period.
  for (const auto& [period, area, size_output, stays] : {
           std::tuple{ 23, false, false,  true},
           std::tuple{ 62, false, false, false},
           std::tuple{ 62, false,  true,  true},
           std::tuple{200,  true, false, false}
  }) {
    Design d(period, true, tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 0.25, "A"));
    d.inputs.io_load_ff = 12;
    d.inputs.sdc_text += "set_output_delay -clock v 0 [all_outputs]\n";
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_output("y", 2);
    const auto graph = io->create_graph();
    const auto inv = d.cell(*graph, "INVx1", "g0_INVx1");
    graph->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
    inv.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
    const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16,
                                                 {.realize = true, .color_edges = true, .area_priority = area, .shield_window = 0.1f});
    ASSERT_EQ(built.buffers, area ? 0u : 1u);
    if (!area) {
      const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                           {.delay_sweeps = 0,
                                            .area_sweeps = 0,
                                            .max_fanout = 16,
                                            .realized_cells = built.realized_cells,
                                            .size_passing_path = true,
                                            .size_output_buffers = size_output});
      EXPECT_EQ(has(*graph, "xf"), stays);
      EXPECT_GE(sized.wns_after_ps, stays ? sized.wns_before_ps : 0.1f * period);
      EXPECT_LE(sized.area_after, sized.area_before);
    }
  }
}

TEST(DesignSizer, AreaRecoveryBypassesOnlyTheNoncriticalOutput) {
  for (const bool recover : {false, true}) {
    Design d(300, true, tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 0.25, "A"));
    d.inputs.io_load_ff = 12;
    d.inputs.sdc_text += "set_input_delay -clock v 100 [get_ports b]\nset_output_delay -clock v 0 [all_outputs]\n";
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_input("b", 2);
    io->add_output("y", 3);
    io->add_output("z", 4);
    const auto graph = io->create_graph();
    for (const auto& [input, output] : {
             std::pair{"a", "y"},
             std::pair{"b", "z"}
    }) {
      const auto inv = d.cell(*graph, "INVx1", std::string(input) + "_INVx1");
      const auto buf = d.cell(*graph, "BUFx4", std::string(output) + "_BUFx4");
      graph->get_input_pin(input).connect_sink(inv.create_sink_pin("A"));
      inv.create_driver_pin("Y").connect_sink(buf.create_sink_pin("A"));
      buf.create_driver_pin("Y").connect_sink(graph->get_output_pin(output));
    }
    const auto sized
        = tmap::size_design(d.library, "top", d.inputs, d.cells,
                            {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 16, .realized = true, .area_priority = recover, .size_output_buffers = true});
    EXPECT_FALSE(sized.reverted);
    EXPECT_EQ(has(*graph, "y_"), !recover);
    EXPECT_TRUE(has(*graph, "z_"));
    EXPECT_NEAR(sized.wns_after_ps, sized.wns_before_ps, .01);
    EXPECT_EQ(sized.area_after < sized.area_before, recover);
  }
}

TEST(DesignSizer, SharedOutputLoadCanSpendExcessSlackOnInternalReaders) {
  // The isolated port arrives at 25 ps, the other path at 76 ps.
  // Connecting the load directly gives 62 and 120 ps. Even the largest
  // driver cannot recover 76 ps, though the port alone would qualify.
  for (const auto& [period, sweeps, bypass] : {
           std::tuple{130, 1u, false},
           std::tuple{300, 0u, false},
           std::tuple{300, 1u,  true}
  }) {
    SCOPED_TRACE(std::format("period {} sweeps {}", period, sweeps));
    Design d(period, true, tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 0.25, "A"));
    d.inputs.io_load_ff = 12;
    d.inputs.sdc_text += "set_output_delay -clock v 0 [all_outputs]\n";
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_output("y", 2);
    io->add_output("z", 3);
    const auto graph = io->create_graph();
    const auto source = d.cell(*graph, "INVx1", "g0_INVx1");
    const auto buf = d.cell(*graph, "BUFx4", "g1_BUFx4");
    const auto reader = d.cell(*graph, "INVx1", "g2_INVx1");
    graph->get_input_pin("a").connect_sink(source.create_sink_pin("A"));
    const auto net = source.create_driver_pin("Y");
    net.connect_sink(buf.create_sink_pin("A"));
    net.connect_sink(reader.create_sink_pin("A"));
    buf.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
    reader.create_driver_pin("Y").connect_sink(graph->get_output_pin("z"));
    const auto sized
        = tmap::size_design(d.library, "top", d.inputs, d.cells,
                            {.delay_sweeps = 0, .area_sweeps = sweeps, .max_fanout = 16, .realized = true, .area_priority = true, .size_output_buffers = true});
    EXPECT_FALSE(sized.reverted);
    EXPECT_EQ(has(*graph, "g1_"), !bypass);
    EXPECT_NEAR(sized.wns_before_ps, period - 76, .01);
    EXPECT_NEAR(sized.wns_after_ps, period - (bypass ? 120 : 76), .01);
    EXPECT_EQ(sized.area_before - sized.area_after, bypass ? 3 : 0);
  }
}

TEST(DesignSizer, ADesignWithTimeToSpareRecoversArea) {
  // With 200 ps the slack is just short of the guard band of 20. The path gets faster first, and an area sweep then takes
  // back what it has beyond the band.
  struct Scenario {
    int period;
    uint32_t area_sweeps;
    std::string first, second;
  };
  for (const auto& [period, area_sweeps, first, second] :
       {Scenario{200, 0, "INVx4", "INVx4"}, Scenario{200, 2, "INVx1", "INVx2"}, Scenario{1000, 2, "INVx1", "INVx1"}}) {
    Design d(period);
    d.inputs.io_load_ff = 40;
    const auto graph = d.chain("INVx2", "INVx1");  // 12 and 170 ps
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                         {.area_sweeps = area_sweeps, .max_fanout = 16, .setup_guard = 0, .size_passing_path = true});
    const bool faster = period == 200;
    EXPECT_GT(stats.wns_before_ps, 0);
    EXPECT_EQ(stats.wns_after_ps > stats.wns_before_ps, faster);
    EXPECT_GE(stats.wns_after_ps, period / 10.0);
    EXPECT_EQ(stats.area_after < stats.area_before, !faster);
    EXPECT_EQ(cell_of(*graph, "g0_"), first);
    EXPECT_EQ(cell_of(*graph, "g1_"), second);
  }
}

TEST(DesignSizer, RecoveredAreaCostsNoEndpointItsPeriod) {
  // The weaker gate takes 3 fF off the net of y1 and adds 1 fF to the net of y0. Both endpoints are in the guard band of 10 ps, and
  // together they gain. y0 pays 4 ps for that, which it can do only while it still meets the period afterwards.
  const auto gate = [](std::string_view name, int area, int a, int b) {
    std::string timing;
    for (const char pin : {'A', 'B'}) {
      timing += std::format("timing() {{ related_pin : \"{}\";", pin);
      for (const auto* table : {"cell_rise", "cell_fall", "rise_transition", "fall_transition"}) {
        timing += std::format(" {}(scalar) {{ values(\"10\"); }}", table);
      }
      timing += " }\n";
    }
    return std::format(
        "cell({}) {{ area : {};\npin(A) {{ direction : input; capacitance : {}; }}\npin(B) {{ direction : input; capacitance : {}; }}\n"
        "pin(Y) {{ direction : output; function : \"!(A|B)\";\n{} }} }}\n",
        name, area, a, b, timing);
  };
  for (const auto& [spare, kept] : {
           std::pair{-14,  true},
           std::pair{  2,  true},
           std::pair{  6, false}
  }) {
    Design d(100, true, gate("NOR2x1", 2, 2, 1) + gate("NOR2x2", 4, 1, 4));
    d.inputs.io_load_ff = 10;
    d.inputs.sdc_text += std::format(
        "set_output_delay -clock v {} [get_ports y0]\nset_output_delay -clock v 30 [get_ports y1]\n"
        "set_output_delay -clock v -200 [get_ports {{y2 y3}}]\n",
        46 - spare);
    auto top = d.library.create_io("top");
    for (int i = 0; i < 3; ++i) {
      top->add_input(std::format("a{}", i), 1 + i);
    }
    for (int i = 0; i < 4; ++i) {
      top->add_output(std::format("y{}", i), 4 + i);
    }
    const auto graph = top->create_graph();
    std::vector<decltype(graph->get_input_pin("a0"))> nets;
    for (int i = 0; i < 3; ++i) {
      const auto first = d.cell(*graph, "INVx1", std::format("first{}", i));
      graph->get_input_pin(std::format("a{}", i)).connect_sink(first.create_sink_pin("A"));
      nets.push_back(first.create_driver_pin("Y"));
    }
    const auto pair = d.cell(*graph, "NOR2x2", "pair"), other = d.cell(*graph, "INVx4", "other");
    nets[0].connect_sink(graph->get_output_pin("y0"));
    nets[0].connect_sink(pair.create_sink_pin("A"));
    nets[1].connect_sink(graph->get_output_pin("y1"));
    nets[1].connect_sink(pair.create_sink_pin("B"));
    nets[2].connect_sink(other.create_sink_pin("A"));
    pair.create_driver_pin("Y").connect_sink(graph->get_output_pin("y2"));
    other.create_driver_pin("Y").connect_sink(graph->get_output_pin("y3"));
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 2, .area_priority = true});
    EXPECT_NEAR(sized.wns_before_ps, std::min(spare, 4), 0.01);
    EXPECT_FALSE(sized.reverted) << spare;
    EXPECT_NEAR(sized.tns_after_ps, sized.tns_before_ps, 0.01) << spare;
    EXPECT_EQ(cell_of(*graph, "pair"), kept ? "NOR2x2" : "NOR2x1") << spare;
    EXPECT_EQ(cell_of(*graph, "other"), "INVx1") << spare;
  }
}

TEST(DesignSizer, TheCellsOfAPlacedClockTreeKeepTheirStrengths) {
  // clk -> tree -> register -> gate -> y. A propagated clock gives the tree the slack of the path that the register launches, so an
  // area sweep would take a weaker cell there as well as in the path.
  Design d(2000, true, tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 0.25, "A"));
  d.inputs.io_load_ff = 4;
  d.inputs.sdc_text = "create_clock -name clk -period 2000 [get_ports clk]\nset_output_delay -clock clk 0 [get_ports y]\n";
  d.inputs.physical_clock_tree = true;
  d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), R"(
    cell(FF) { area : 4; ff(IQ,IQN) { next_state : "D"; clocked_on : "CLK"; }
      pin(CLK) { direction : input; clock : true; capacitance : 1; }
      pin(D) { direction : input; capacitance : 1; }
      pin(Q) { direction : output; function : "IQ";
        timing() { related_pin : "CLK"; timing_type : rising_edge;
          cell_rise(scalar) { values("20"); } cell_fall(scalar) { values("20"); }
          rise_transition(scalar) { values("5"); } fall_transition(scalar) { values("5"); } } } }
  )");
  const auto ff = d.library.create_io("FF");
  ff->add_input("CLK", 1);
  ff->add_input("D", 2);
  ff->add_output("Q", 3);
  const auto io = d.library.create_io("top");
  io->add_input("clk", 1);
  io->add_input("a", 2);
  io->add_output("y", 3);
  const auto graph = io->create_graph();
  auto state = gu::create_typed_node(*graph, Ntype_op::Sub);
  state.set_subnode(ff);
  state.attr(hhds::attrs::name).set("state");
  const auto tree = d.cell(*graph, "BUFx4", "tree"), gate = d.cell(*graph, "BUFx4", "gate");
  graph->get_input_pin("clk").connect_sink(tree.create_sink_pin("A"));
  tree.create_driver_pin("Y").connect_sink(state.create_sink_pin("CLK"));
  graph->get_input_pin("a").connect_sink(state.create_sink_pin("D"));
  state.create_driver_pin("Q").connect_sink(gate.create_sink_pin("A"));
  gate.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
  const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 2, .area_priority = true});
  EXPECT_EQ(sized.downsized, 1u);
  EXPECT_EQ(cell_of(*graph, "gate"), "BUFx1");
  EXPECT_EQ(cell_of(*graph, "tree"), "BUFx4");
}

TEST(DesignSizer, ReportsTheReachOfTheClocks) {
  // Asked for 1 ps, and sized for a period it either meets or misses.
  using Reach = tmap::Design_size_options::Reach;
  const auto reached = [](float period_ps, Reach measure) {
    Design d(1);
    d.chain("INVx1", "INVx1");
    d.inputs.setup_periods["v"] = period_ps;
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 0, .measure_clocks = measure});
    EXPECT_EQ(sized.wns_after_ps >= 0, period_ps == 2000);
    return sized.clocks;
  };
  for (const auto period : {200.F, 2000.F}) {
    EXPECT_TRUE(reached(period, Reach::none).empty());
    EXPECT_EQ(reached(period, Reach::met).empty(), period == 200);
    const auto clocks = reached(period, Reach::always);
    ASSERT_TRUE(clocks.contains("v"));
    EXPECT_FLOAT_EQ(clocks.at("v").requested_ps, 1);
    EXPECT_GT(clocks.at("v").shortest_ps, 200);
    EXPECT_LT(clocks.at("v").shortest_ps, 2000);
  }
}

TEST(DesignSizer, NoOutputIsolationOffTheWorstPathWhenSetupAlreadyPasses) {
  // a -> INVx1 -> y drives 12 fF: 58 ps direct, 21 ps through a BUFx4. The other path has nothing to isolate. When
  // it is the slower one (four inverters and a buffer, 63 ps) the buffer on y would not make the design any faster.
  for (const bool other_is_worst : {true, false}) {
    Design d(200, true, tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 0.25, "A"));
    d.inputs.io_load_ff = 12;
    d.inputs.sdc_text += "set_output_delay -clock v 0 [all_outputs]\n";
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_input("b", 2);
    io->add_output("y", 3);
    io->add_output("z", 4);
    const auto graph = io->create_graph();
    const auto inv = d.cell(*graph, "INVx1", "g0_INVx1");
    graph->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
    inv.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
    auto from = graph->get_input_pin("b");
    for (int i = 0; other_is_worst && i < 4; ++i) {
      const auto stage = d.cell(*graph, "INVx1", std::format("s{}_INVx1", i));
      from.connect_sink(stage.create_sink_pin("A"));
      from = stage.create_driver_pin("Y");
    }
    const auto last = d.cell(*graph, "BUFx4", "s4_BUFx4");
    from.connect_sink(last.create_sink_pin("A"));
    last.create_driver_pin("Y").connect_sink(graph->get_output_pin("z"));
    const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16, {.realize = true, .color_edges = true, .shield_window = 0.1f});
    EXPECT_GT(built.estimated_wns_ps, 0);
    EXPECT_EQ(built.buffers, other_is_worst ? 0u : 1u);
    EXPECT_EQ(has(*graph, "xf"), !other_is_worst);
  }
}

TEST(DesignSizer, AHeavyPortIsIsolatedAndTheUrgentLoadStaysOnTheDriver) {
  // Each INVx1 root drives a port of 12 fF and a chain to a second port. No path meets the 1 ps period. One chain is
  // 2 ps slower than the other: both are within a tenth of the worst path, though not within a tenth of the period.
  Design d(1, true, tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 0.25, "A"));
  d.inputs.io_load_ff = 12;
  d.inputs.sdc_text += "set_output_delay -clock v 0 [all_outputs]\n";
  const auto io = d.library.create_io("top");
  for (int i = 0; i < 2; ++i) {
    io->add_input(std::format("a{}", i), 3 * i + 1);
    io->add_output(std::format("y{}", i), 3 * i + 2);
    io->add_output(std::format("z{}", i), 3 * i + 3);
  }
  const auto graph = io->create_graph();
  for (int i = 0; i < 2; ++i) {
    const auto root = d.cell(*graph, "INVx1", std::format("root{}", i));
    graph->get_input_pin(std::format("a{}", i)).connect_sink(root.create_sink_pin("A"));
    auto from = root.create_driver_pin("Y");
    from.connect_sink(graph->get_output_pin(std::format("y{}", i)));
    for (int j = 0; j < 3; ++j) {
      const auto stage = d.cell(*graph, i == 1 && j == 1 ? "INVx2" : "INVx1", std::format("s{}_{}", i, j));
      from.connect_sink(stage.create_sink_pin("A"));
      from = stage.create_driver_pin("Y");
    }
    from.connect_sink(graph->get_output_pin(std::format("z{}", i)));
  }
  const auto before = timing::fast::Synth_timing(*graph, d.inputs).engine().wns();
  const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16, {.realize = true, .color_edges = true, .shield_window = 0.1f});
  EXPECT_EQ(built.buffers, 4u);  // one per root, one per chain end
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(driver_of(*graph, std::format("s{}_0", i), "A"), std::format("root{}", i));
    EXPECT_TRUE(graph->get_output_pin(std::format("y{}", i)).get_driver_pin().get_master_node().get_name().starts_with("xf"));
  }
  EXPECT_GT(timing::fast::Synth_timing(*graph, d.inputs).engine().wns(), before + 40);
}

TEST(DesignSizer, EveryBufferOfAnUrgentInputGoesWhenItsLoadsFitTheCap) {
  // Two buffers split four loads of an input. The input drives all four within the cap once both are gone, and the
  // second one goes only if the first no longer counts as a load.
  for (const unsigned cap : {4u, 3u}) {
    Design d(1);
    d.inputs.io_load_ff = 1;
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    const auto graph = io->create_graph();
    for (int i = 0; i < 2; ++i) {
      const auto buffer = d.cell(*graph, "BUFx1", std::format("b{}", i));
      graph->get_input_pin("a").connect_sink(buffer.create_sink_pin("A"));
      const auto out = buffer.create_driver_pin("Y");
      for (int j = 0; j < 2; ++j) {
        const auto name = std::format("y{}", 2 * i + j);
        io->add_output(name, 2 * i + j + 2);
        const auto leaf = d.cell(*graph, "INVx1", std::format("leaf{}", 2 * i + j));
        out.connect_sink(leaf.create_sink_pin("A"));
        leaf.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
      }
    }
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 1, .max_fanout = cap, .setup_guard = 0});
    EXPECT_EQ(sized.dissolved, cap == 4 ? 2u : 1u);
    EXPECT_EQ(has(*graph, "b"), cap == 3);
    EXPECT_GE(sized.wns_after_ps, sized.wns_before_ps);
  }
}

// After the trees are built, a pin that is far beyond its limit in any case is no reason to give up the sizing for the little that a
// stronger reader adds to it. For a pin that is closer to its limit the same load is a large part of the excess.
TEST(DesignSizer, ALittleMoreLoadOnAPinBeyondItsLimit) {
  for (const double port_ff : {100., 1000.}) {
    SCOPED_TRACE(port_ff);
    // No other strength of the driver could carry the load.
    Design d(100, true, tmap::test::timed_cell("AND2x1", 3, 1, {"A", "B"}, {10, 10}, .01, "A&B"));
    auto& lib = d.inputs.liberty_text;
    lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(AND2x1)"))) + 1, " max_capacitance : 3; ");
    d.inputs.io_load_ff = port_ff;
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_input("b", 2);
    io->add_output("y", 3);
    io->add_output("z", 4);
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "AND2x1", "g0_AND2x1");
    graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    graph->get_input_pin("b").connect_sink(root.create_sink_pin("B"));
    const auto out = root.create_driver_pin("Y");
    out.connect_sink(graph->get_output_pin("z"));
    const auto reader = d.cell(*graph, "INVx1", "g1_INVx1");
    out.connect_sink(reader.create_sink_pin("A"));
    reader.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 2, .area_sweeps = 0, .max_fanout = 48, .realized = true});
    EXPECT_EQ(sized.lost, port_ff == 100 ? "electrical" : "");
    EXPECT_EQ(cell_of(*graph, "g1_"), port_ff == 100 ? "INVx1" : "INVx4");
  }
}

TEST(DesignSizer, DirectDriveCompetesWithTheVirtualStageBeforeRealization) {
  for (const std::string_view scenario : {"capacitance", "fanout", "upstream", "expensive"}) {
    SCOPED_TRACE(scenario);
    Design d(2000);
    auto& lib = d.inputs.liberty_text;
    const auto restrict_output = [&](std::string_view name, std::string_view limit) {
      lib.insert(lib.find('{', lib.find("pin(Y)", lib.find(std::format("cell({})", name)))) + 1, limit);
    };
    restrict_output("INVx1", scenario == "fanout" ? " max_fanout : 1; " : " max_capacitance : 1; ");
    if (scenario == "expensive") {
      restrict_output("INVx2", " max_capacitance : 1; ");
    }
    d.cells = tmap::test::timed_library_of(lib);
    d.inputs.io_load_ff = 1;
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "INVx1", "g0_INVx1");
    auto input = graph->get_input_pin("a");
    if (scenario == "upstream") {
      const auto prior = d.cell(*graph, "INVx1", "prior");
      input.connect_sink(prior.create_sink_pin("A"));
      input = prior.create_driver_pin("Y");
    }
    input.connect_sink(root.create_sink_pin("A"));
    const auto out = root.create_driver_pin("Y");
    for (int i = 0; i < 4; ++i) {
      const auto name = std::format("y{}", i);
      io->add_output(name, i + 2);
      const auto sink = d.cell(*graph, "INVx1", std::format("r{}", i));
      out.connect_sink(sink.create_sink_pin("A"));
      sink.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
    }
    d.inputs.virtual_input_buffer = "BUFx1";
    d.inputs.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 4, 0); };
    ASSERT_EQ(timing::fast::Synth_timing(*graph, d.inputs).engine().virtual_buffer_count(), 1u);
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 4});
    const bool direct = scenario == "capacitance" || scenario == "fanout";
    EXPECT_EQ(cell_of(*graph, "g0_"), direct ? "INVx2" : "INVx1");
    EXPECT_EQ(sized.upsized, direct ? 1u : 0u);
    EXPECT_FALSE(has(*graph, "xf"));
    const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, {.realize = true});
    EXPECT_EQ(built.buffers, direct ? 0u : 1u);
  }
}

// Layers of gates with random readers. A few drivers of each layer have most of the next one behind them, so their nets need buffer trees.
std::shared_ptr<hhds::Graph> wide_layers(Design& d, unsigned seed, int layers, int width) {
  std::mt19937 random(seed);
  const auto upto = [&](size_t n) { return static_cast<size_t>(random() % n); };
  const auto io = d.library.create_io("top");
  hhds::Port_id port = 1;
  for (int i = 0; i < width; ++i) {
    io->add_input(std::format("a{}", i), port++);
  }
  for (int i = 0; i < width; ++i) {
    io->add_output(std::format("y{}", i), port++);
  }
  const auto graph = io->create_graph();
  std::vector<hhds::Pin_class> front;
  for (int i = 0; i < width; ++i) {
    front.push_back(graph->get_input_pin(std::format("a{}", i)));
  }
  for (int layer = 0; layer < layers; ++layer) {
    std::vector<hhds::Pin_class> next;
    const auto pick = [&] { return front[upto(3) ? upto(3) : upto(front.size())]; };
    for (int i = 0; i < width; ++i) {
      const bool two = upto(2);
      const auto gate = d.cell(*graph, two ? "NAND2x1" : "INVx1", std::format("g{}_{}_", layer, i));
      pick().connect_sink(gate.create_sink_pin("A"));
      if (two) {
        pick().connect_sink(gate.create_sink_pin("B"));
      }
      next.push_back(gate.create_driver_pin("Y"));
    }
    front = std::move(next);
  }
  for (int i = 0; i < width; ++i) {
    front[i].connect_sink(graph->get_output_pin(std::format("y{}", i)));
  }
  return graph;
}

TEST(DesignSizer, TheSizesOfADesignWithPlannedTreesStay) {
  // A trial has to load the buffer in front of the cell that it resizes, and the evaluation of the whole design has to keep the trees that
  // the trials were timed with. Otherwise the sweeps gain what the design does not have, and all the sizes go back at the end.
  for (unsigned seed = 1; seed <= 20; ++seed) {
    SCOPED_TRACE(seed);
    Design d(150);
    d.inputs.io_load_ff = 4;
    d.inputs.sdc_text += "set_output_delay -clock v 0 [all_outputs]\n";
    const auto graph = wide_layers(d, seed, 6, 40);
    d.inputs.virtual_input_buffer = "BUFx1";
    d.inputs.virtual_order = timing::fast::Tree_order::shield;
    d.inputs.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 6, 0); };
    ASSERT_GT(timing::fast::Synth_timing(*graph, d.inputs).engine().virtual_buffer_count(), 5u);
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 6});
    EXPECT_FALSE(sized.reverted) << sized.refusal();
    EXPECT_GT(sized.wns_after_ps, sized.wns_before_ps);
    // The netlist keeps the trees. Only the order of equal loads can differ.
    timing::fast::Synth_timing again(*graph, d.inputs);
    EXPECT_NEAR(again.engine().wns(), sized.wns_after_ps, .5);
    EXPECT_NEAR(again.engine().tns(), sized.tns_after_ps, -.02 * sized.tns_after_ps);
  }
}

TEST(DesignSizer, ADirectDriveThatBreaksHoldGoesBackAlone) {
  // As above, a stronger driver needs no stage in front of its four loads. With `early`, their data must then stay for longer than the
  // direct path takes. That edit goes back, and the late path to z, on another clock, keeps the size it got before.
  for (const bool early : {false, true}) {
    SCOPED_TRACE(early);
    Design d(20);
    auto& lib = d.inputs.liberty_text;
    lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(INVx1)"))) + 1, " max_fanout : 1; ");
    d.cells = tmap::test::timed_library_of(lib);
    d.inputs.io_load_ff = 1;
    d.inputs.sdc_text += std::format(
        "create_clock -name w -period 200\nset_output_delay -clock v 0 [get_ports z]\nset_output_delay -clock w -max 0 [get_ports {{y0 y1 y2 y3}}]\n"
        "set_output_delay -clock w -min -{} [get_ports {{y0 y1 y2 y3}}]\n",
        early ? 50 : 0);
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_input("b", 2);
    io->add_output("z", 3);
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "INVx1", "root_"), late = d.cell(*graph, "INVx1", "late_"), last = d.cell(*graph, "INVx1", "last_");
    graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    graph->get_input_pin("b").connect_sink(late.create_sink_pin("A"));
    late.create_driver_pin("Y").connect_sink(last.create_sink_pin("A"));
    last.create_driver_pin("Y").connect_sink(graph->get_output_pin("z"));
    const auto out = root.create_driver_pin("Y");
    for (int i = 0; i < 4; ++i) {
      const auto name = std::format("y{}", i);
      io->add_output(name, i + 4);
      const auto sink = d.cell(*graph, "INVx1", std::format("r{}", i));
      out.connect_sink(sink.create_sink_pin("A"));
      sink.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
    }
    d.inputs.virtual_input_buffer = "BUFx1";
    d.inputs.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 4, 0); };
    ASSERT_EQ(timing::fast::Synth_timing(*graph, d.inputs).engine().virtual_buffer_count(), 1u);
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 4});
    EXPECT_EQ(sized.lost, "");
    EXPECT_FALSE(sized.reverted);
    EXPECT_LT(sized.wns_before_ps, sized.wns_after_ps);
    EXPECT_NE(cell_of(*graph, "late_"), "INVx1");
    EXPECT_EQ(cell_of(*graph, "root_"), early ? "INVx1" : "INVx2");
    EXPECT_EQ(timing::fast::Synth_timing(*graph, d.inputs).engine().virtual_buffer_count(), early ? 1u : 0u);
  }
}

TEST(DesignSizer, RealizationCombinesDriverSizingAndBypassBeforeAnySweep) {
  for (const std::string_view scenario : {"fanout", "load", "liberty", "boundary", "cross", "broadcast", "sdc", "reset", "clock"}) {
    SCOPED_TRACE(scenario);
    const unsigned cap = scenario == "fanout" ? 2 : 4;
    Design d(2000);
    auto& lib = d.inputs.liberty_text;
    lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(INVx1)"))) + 1, scenario == "liberty" ? " max_fanout : 2; " : " max_capacitance : 2; ");
    d.cells = tmap::test::timed_library_of(lib);
    d.inputs.io_load_ff = 1;
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "INVx1", "g0_INVx1");
    graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    const auto out = root.create_driver_pin("Y");
    const bool protected_net = scenario == "sdc" || scenario == "reset" || scenario == "clock";
    const bool cross = scenario == "cross" || scenario == "broadcast" || protected_net;
    for (int i = 0; i < 4; ++i) {
      const auto name = std::format("y{}", i);
      io->add_output(name, i + 2);
      const auto sink = d.cell(*graph, "INVx1", std::format("r{}", i));
      if (scenario == "boundary" || cross) {
        gu::set_color(sink, scenario == "broadcast" ? 7 + i : 7);
      }
      out.connect_sink(sink.create_sink_pin("A"));
      sink.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
    }
    auto virtuals = d.inputs;
    virtuals.virtual_input_buffer = "BUFx1";
    virtuals.virtual_input_fanout = cap;
    virtuals.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, cap, 0); };
    const auto built = tmap::bound_design_fanout(d.library, "top", virtuals, d.cells, cap, {.realize = true, .color_edges = true});
    ASSERT_GT(built.buffers, 0u);
    // Present the same realized branch to cleanup under each constraint.
    if (scenario == "sdc") {
      d.inputs.sdc_text += "set_max_fanout 2 [current_design]\n";
    } else if (scenario == "reset" || scenario == "clock") {
      gu::add_signal_roles(out, scenario == "clock" ? attrs::signal_clock : attrs::signal_reset);
    }
    const auto sized
        = tmap::size_design(d.library, "top", d.inputs, d.cells,
                            {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = cap, .cross_boundary = cross, .realized_cells = built.realized_cells});
    EXPECT_EQ(sized.sweeps, 0u);
    EXPECT_DOUBLE_EQ(sized.area_after, area_of(*graph, d.cells));
    EXPECT_EQ(timing::fast::Synth_timing(*graph, d.inputs).engine().report().capacitance_violations, 0u);
    EXPECT_EQ(tmap::check_design_fanout(*graph, d.inputs, d.cells, cap, {.color_edges = true}).over, 0u);
    if (scenario == "load" || scenario == "liberty" || (cross && !protected_net)) {
      EXPECT_EQ(cell_of(*graph, "g0_"), "INVx2");
      EXPECT_FALSE(has(*graph, "xf"));
      EXPECT_EQ(sized.dissolved, built.buffers);
    } else {
      EXPECT_TRUE(has(*graph, "xf"));
    }
    if (cross && !protected_net) {
      const tmap::Design_fanout_options published{.timing = false, .color_edges = true, .direct_data = true};
      EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, cap, published).buffers, 0u);
      EXPECT_TRUE(tmap::check_design_fanout(*graph, d.inputs, d.cells, cap, published).error.empty());
      EXPECT_GT(tmap::check_design_fanout(*graph, d.inputs, d.cells, cap - 1, published).over, 0u);
    }
  }
}

TEST(DesignSizer, IndependentRealizedBranchesShareOneEndpointCheck) {
  Design d(2000);
  d.inputs.io_load_ff = 1;
  const auto io = d.library.create_io("top");
  const auto graph = io->create_graph();
  for (unsigned i = 0; i < 8; ++i) {
    const auto name = std::format("in{}", i), port = std::format("out{}", i);
    io->add_input(name, i + 1);
    io->add_output(port, i + 9);
    const auto driver = d.cell(*graph, "INVx4", std::format("driver{}", i));
    const auto stage = d.cell(*graph, "BUFx1", std::format("stage{}", i));
    const auto sink = d.cell(*graph, "INVx1", std::format("sink{}", i));
    graph->get_input_pin(name).connect_sink(driver.create_sink_pin("A"));
    driver.create_driver_pin("Y").connect_sink(stage.create_sink_pin("A"));
    stage.create_driver_pin("Y").connect_sink(sink.create_sink_pin("A"));
    sink.create_driver_pin("Y").connect_sink(graph->get_output_pin(port));
  }
  const auto result = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                        {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 4, .cross_boundary = true, .realized = true, .joint_timing = true});
  EXPECT_FALSE(result.reverted);
  EXPECT_EQ(result.bypass_batches, 1u);
  EXPECT_EQ(result.batched_bypasses, 8u);
  EXPECT_EQ(result.removed, 8u);
  EXPECT_GE(result.wns_after_ps, result.wns_before_ps);
  for (unsigned i = 0; i < 8; ++i) {
    EXPECT_FALSE(has(*graph, std::format("stage{}", i)));
  }
}

TEST(DesignSizer, RecheckOtherCriticalBranchesWhenOneBypassFailsHold) {
  Design d(45);
  d.inputs.io_load_ff = 1;
  d.inputs.sdc_text += "set_input_delay -clock v 2 [get_ports a]\n"
                       "set_output_delay -clock v -max 0 [all_outputs]\n"
                       "set_output_delay -clock v -min -35 [get_ports y]\n";
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  io->add_input("b", 2);
  io->add_output("y", 3);
  io->add_output("z", 4);
  auto g = io->create_graph();
  for (const auto& [input, output] : {
           std::pair{"a", "y"},
           std::pair{"b", "z"}
  }) {
    const auto driver = d.cell(*g, "INVx4", std::format("driver{}", input));
    const auto buf = d.cell(*g, "BUFx1", std::format("buf{}", input));
    const auto sink = d.cell(*g, "INVx1", std::format("sink{}", input));
    g->get_input_pin(input).connect_sink(driver.create_sink_pin("A"));
    driver.create_driver_pin("Y").connect_sink(buf.create_sink_pin("A"));
    buf.create_driver_pin("Y").connect_sink(sink.create_sink_pin("A"));
    sink.create_driver_pin("Y").connect_sink(g->get_output_pin(output));
  }
  const auto result = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                        {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 4, .cross_boundary = true, .realized = true, .joint_timing = true});
  EXPECT_EQ(result.subset_reason, "hold");
  EXPECT_FALSE(result.reverted);
  EXPECT_EQ(result.removed, 1u);
  EXPECT_TRUE(has(*g, "bufa"));
  EXPECT_FALSE(has(*g, "bufb"));
  EXPECT_FLOAT_EQ(result.wns_before_ps, result.wns_after_ps);
  EXPECT_GT(result.tns_after_ps, result.tns_before_ps);
}

TEST(DesignSizer, AShortPathMayMissHoldByAShareOfTheLongestOne) {
  // Stronger cells bring the path from 184 ps down to 76. Its value has to stay for `hold` ps after the edge. Clocks are ideal
  // here, so a small miss is left to the clock tree. A large one takes the sizing back.
  for (const int hold : {50, 80, 100}) {
    for (const bool joint : {false, true}) {
      Design d(100);
      d.inputs.io_load_ff = 40;
      d.inputs.sdc_text += std::format("set_output_delay -clock v -max 0 [all_outputs]\nset_output_delay -clock v -min -{} [all_outputs]\n", hold);
      const auto graph = d.chain("INVx1", "INVx1");
      const auto sized
          = tmap::size_design(d.library, "top", d.inputs, d.cells, {.max_fanout = 16, .cross_boundary = true, .realized = true, .joint_timing = joint});
      EXPECT_EQ(sized.lost, hold == 100 ? "hold" : "") << hold;
      EXPECT_EQ(sized.reverted, hold == 100) << hold;
      EXPECT_EQ(sized.refusal(), hold == 100 ? ", reverted: hold at WNS 24.000 ps TNS 0.000 ps" : "") << hold;
      EXPECT_EQ(cell_of(*graph, "g1_"), hold == 100 ? "INVx1" : "INVx4") << hold;
    }
  }
}

TEST(DesignSizer, AClockWithSlackToSpareLendsSomeToTheOneThatFails) {
  // One driver for a slow path to y, on the clock v that fails, and a short path to z, on the clock w. Stronger cells on the slow
  // path load the driver, so the short one gets slower. It may, unless it fails as well.
  for (const bool joint : {false, true}) {
    for (const int other : {1000, 28}) {
      if (joint && other == 28) {
        continue;  // this one drops the first inverter, and then nothing gets slower
      }
      SCOPED_TRACE(std::format("joint {} other {}", joint, other));
      Design d(60);
      d.inputs.io_load_ff = 40;
      d.inputs.sdc_text
          += std::format("create_clock -name w -period {}\nset_output_delay -clock v 0 [get_ports y]\nset_output_delay -clock w 0 [get_ports z]\n", other);
      const auto io = d.library.create_io("top");
      io->add_input("a", 1);
      io->add_output("y", 2);
      io->add_output("z", 3);
      const auto g = io->create_graph();
      const auto root = d.cell(*g, "INVx4", "root"), slow = d.cell(*g, "INVx1", "slow_"), last = d.cell(*g, "INVx1", "last_");
      g->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
      const auto branch = root.create_driver_pin("Y");
      branch.connect_sink(slow.create_sink_pin("A"));
      branch.connect_sink(g->get_output_pin("z"));
      slow.create_driver_pin("Y").connect_sink(last.create_sink_pin("A"));
      last.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
      const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                           joint ? tmap::Design_size_options{.max_fanout = 16, .cross_boundary = true, .realized = true, .joint_timing = true}
                                                 : tmap::Design_size_options{.local_logic = true});
      EXPECT_EQ(sized.lost, other == 1000 ? "" : "setup");
      EXPECT_EQ(sized.reverted, other != 1000);
      EXPECT_EQ(cell_of(*g, "last_"), other == 1000 ? "INVx4" : "INVx1");
    }
  }
}

TEST(DesignSizer, TheJointPassSpendsTheSlackOfADesignThatPasses) {
  // The buffer keeps two loads away from the first gate. Without it the longest path takes 4 of 1000 ps more and still meets the clock
  // by far, so the area counts.
  Design d(1000);
  const auto io = d.library.create_io("top");
  io->add_input("a", 1);
  const auto graph = io->create_graph();
  const auto root = d.cell(*graph, "INVx1", "root"), shield = d.cell(*graph, "BUFx1", "shield");
  graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
  root.create_driver_pin("Y").connect_sink(shield.create_sink_pin("A"));
  int port = 2;
  for (const auto& [name, from, gates] : {
           std::tuple{"long",   root, 4},
           std::tuple{ "one", shield, 1},
           std::tuple{ "two", shield, 1}
  }) {
    auto net = from.create_driver_pin("Y");
    for (int i = 0; i < gates; ++i) {
      const auto gate = d.cell(*graph, "INVx1", std::format("{}{}", name, i));
      net.connect_sink(gate.create_sink_pin("A"));
      net = gate.create_driver_pin("Y");
    }
    io->add_output(std::format("y_{}", name), port++);
    net.connect_sink(graph->get_output_pin(std::format("y_{}", name)));
  }
  const auto sized
      = tmap::size_design(d.library, "top", d.inputs, d.cells,
                          {.max_fanout = 16, .setup_guard = 0, .cross_boundary = true, .realized = true, .size_passing_path = true, .joint_timing = true});
  EXPECT_FALSE(sized.reverted) << sized.lost;
  EXPECT_TRUE(sized.subset_reason.empty()) << sized.subset_reason;
  EXPECT_EQ(cell_of(*graph, "shield"), "?");
  EXPECT_LT(sized.area_after, sized.area_before);
  EXPECT_NEAR(sized.wns_before_ps - sized.wns_after_ps, 4, .5);
}

TEST(DesignSizer, AShortPathThatMissesHoldAlreadyDoesNotStopThePathBesideIt) {
  // root drives the first gate of a slow path to y and the port z, whose value should stay for 1 ps longer than it does. A stronger
  // root is faster for both. The clock tree is still to come, so a small part of the slow path more is no reason to give that up.
  for (const bool joint : {false, true}) {
    SCOPED_TRACE(joint);
    Design d(30);
    d.inputs.io_load_ff = 4;
    d.inputs.sdc_text += "set_output_delay -clock v 300 [get_ports y]\nset_output_delay -clock v -max 0 [get_ports z]\n"
                         "set_output_delay -clock v -min -31 [get_ports z]\n";
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_output("y", 2);
    io->add_output("z", 3);
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "INVx1", "root"), slow = d.cell(*graph, "INVx1", "slow");
    graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    const auto net = root.create_driver_pin("Y");
    net.connect_sink(slow.create_sink_pin("A"));
    net.connect_sink(graph->get_output_pin("z"));
    slow.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
    const auto hold = [&] { return timing::fast::Synth_timing(*graph, d.inputs).engine().report().clocks.front().hold_wns_ps; };
    const auto before = hold();
    EXPECT_NEAR(before, -1, .01);
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                         joint ? tmap::Design_size_options{.max_fanout = 16, .cross_boundary = true, .realized = true, .joint_timing = true}
                                               : tmap::Design_size_options{.local_logic = true});
    EXPECT_FALSE(sized.reverted) << sized.lost;
    EXPECT_NE(cell_of(*graph, "root"), "INVx1");
    EXPECT_GT(sized.wns_after_ps, sized.wns_before_ps);
    EXPECT_LT(hold(), before);
  }
}

TEST(DesignSizer, AGateOverItsLimitGetsABufferOrAStrongerDriver) {
  // The trees of this netlist are cells already, so no virtual plan protects the weak gate on the output load.
  for (const std::string_view scenario : {"legal", "stronger", "slew", "buffer", "large_buffer"}) {
    SCOPED_TRACE(scenario);
    Design d(2000, true, tmap::test::timed_cell("BUFx4", 3, 2, {"A"}, {20}, 1, "A"));
    auto& lib = d.inputs.liberty_text;
    const auto limit = [&](std::string_view name, std::string_view text) {
      lib.insert(lib.find('{', lib.find("pin(Y)", lib.find(std::format("cell({})", name)))) + 1, text);
    };
    if (scenario == "slew") {
      // 13 ps at 8 fF and 6 ps at the input of a buffer.
      limit("INVx1", " max_transition : 10; ");
      const std::string flat = "transition(t) { values(\"5, 5\", \"5, 5\"); }";
      for (int edge = 0; edge < 2; ++edge) {
        lib.replace(lib.find(flat, lib.find("cell(INVx1)")), flat.size(), "transition(t) { values(\"5, 105\", \"5, 105\"); }");
      }
    } else {
      limit("INVx1", " max_capacitance : 3; ");
    }
    if (scenario != "stronger") {
      limit("INVx2", " max_capacitance : 3; ");
      limit("INVx4", " max_capacitance : 3; ");
    }
    if (scenario == "large_buffer") {
      limit("BUFx1", " max_capacitance : 3; ");
    }
    d.cells = tmap::test::timed_library_of(lib);
    d.inputs.io_load_ff = scenario == "legal" ? 2 : 8;
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_output("y", 2);
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "INVx1", "g0_INVx1");
    graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    root.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
    const auto violations = [&] {
      timing::fast::Synth_timing timed(*graph, d.inputs);
      return timed.engine().report().capacitance_violations + timed.engine().report().slew_violations;
    };
    EXPECT_EQ(violations() > 0, scenario != "legal");
    const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16, {.realize = true, .color_edges = true, .area_priority = true});
    EXPECT_EQ(built.buffers, scenario == "legal" ? 0u : 1u);
    EXPECT_EQ(violations(), 0u);
    if (built.buffers) {
      EXPECT_EQ(cell_of(*graph, "xf"), scenario == "large_buffer" ? "BUFx4" : "BUFx1");
    }
    tmap::size_design(d.library, "top", d.inputs, d.cells,
                      {.delay_sweeps = 0, .area_sweeps = 2, .max_fanout = 16, .realized_cells = built.realized_cells, .area_priority = true});
    EXPECT_EQ(violations(), 0u);
    // The stronger inverter costs less than the weak one with a buffer.
    EXPECT_EQ(cell_of(*graph, "g0_"), scenario == "stronger" ? "INVx2" : "INVx1");
    EXPECT_EQ(has(*graph, "xf"), scenario != "legal" && scenario != "stronger");
  }
}

// Lets the output of `cell` drive no more than that, in fF.
void limit_load(std::string& liberty, std::string_view cell, double most) {
  liberty.insert(liberty.find('{', liberty.find("pin(Y)", liberty.find(std::format("cell({})", cell)))) + 1, std::format(" max_capacitance : {}; ", most));
}

TEST(DesignSizer, ADriverOverItsLimitTakesTheSmallestStrengthThatEndsIt) {
  struct Scenario {
    double load;
    float margin;
    std::string first, second;
    bool met;
  };
  for (const auto& [load, margin, first, second, met] : {
           Scenario{  3,    0, "INVx1", "INVx1",  true}, // at the limit
           Scenario{  3, .25f, "INVx1", "INVx2",  true}, // which leaves no room
           Scenario{  4,    0, "INVx1", "INVx2",  true},
           Scenario{  8,    0, "INVx2", "INVx4",  true}, // the input of the stronger one is more than the weak one in front of it can drive
           Scenario{100,    0, "INVx2", "INVx4", false}, // none is enough, and the strongest comes closest
  }) {
    SCOPED_TRACE(std::format("{} fF, margin {}", load, margin));
    Design d(1000);
    limit_load(d.inputs.liberty_text, "INVx1", 3);
    limit_load(d.inputs.liberty_text, "INVx2", 5);
    limit_load(d.inputs.liberty_text, "INVx4", 20);
    d.inputs.io_load_ff = static_cast<float>(load);
    d.inputs.limit_margin = margin;
    const auto graph = d.chain("INVx1", "INVx1");
    tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 0});
    EXPECT_EQ(cell_of(*graph, "g1_"), "INVx1");  // only when it is asked for
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 0, .meet_limits = true});
    EXPECT_EQ(cell_of(*graph, "g0_"), first);
    EXPECT_EQ(cell_of(*graph, "g1_"), second);
    EXPECT_EQ(sized.upsized, (first == "INVx1" ? 0u : 1u) + (second == "INVx1" ? 0u : 1u));
    d.inputs.limit_margin = 0;
    timing::fast::Synth_timing timed(*graph, d.inputs);
    EXPECT_EQ(timed.engine().report().capacitance_violations == 0, met);
  }
}

TEST(DesignSizer, ACellInPlaceKeepsItsKindOfRow) {
  for (const bool in_place : {false, true}) {
    Design d(1000);
    limit_load(d.inputs.liberty_text, "INVx1", 4);
    d.inputs.io_load_ff = 5;
    const auto graph = d.chain("INVx1", "INVx1");
    tmap::Design_size_options options{.delay_sweeps = 0, .area_sweeps = 0, .meet_limits = true};
    if (in_place) {
      options.row = [](std::string_view master) { return std::string(master == "INVx2" ? "tall" : "base"); };
    }
    tmap::size_design(d.library, "top", d.inputs, d.cells, options);
    EXPECT_EQ(cell_of(*graph, "g0_"), "INVx1");
    EXPECT_EQ(cell_of(*graph, "g1_"), in_place ? "INVx4" : "INVx2");
  }
}

TEST(DesignSizer, TheWorstPathDoesNotPayForALimit) {
  // Behind `root`, `late` drives the port and `weak` four gates, one more than it may. A stronger one is more load for `root`.
  for (const int period : {1000, 50}) {
    SCOPED_TRACE(period);
    Design d(period);
    limit_load(d.inputs.liberty_text, "INVx1", 3);
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_output("y", 2);
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "INVx4", "root"), late = d.cell(*graph, "INVx4", "late"), weak = d.cell(*graph, "INVx1", "weak");
    graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    root.create_driver_pin("Y").connect_sink(late.create_sink_pin("A"));
    root.create_driver_pin("Y").connect_sink(weak.create_sink_pin("A"));
    late.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
    for (int i = 0; i < 4; ++i) {
      weak.create_driver_pin("Y").connect_sink(d.cell(*graph, "INVx1", std::format("reader{}", i)).create_sink_pin("A"));
    }
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 0, .meet_limits = true});
    EXPECT_EQ(cell_of(*graph, "weak"), period == 50 ? "INVx1" : "INVx2");
    EXPECT_EQ(sized.wns_after_ps < sized.wns_before_ps, period != 50);  // it has some to spare
    EXPECT_GE(std::min(0.f, sized.wns_after_ps), std::min(0.f, sized.wns_before_ps));
  }
}

TEST(DesignSizer, ARegisterOverItsLimitGetsAStrongerCellAndTheClockTreeDoesNot) {
  // clk -> tree -> register -> gate -> y. The buffer of the tree, the register and the gate are all over their limits.
  Design d(2000, true, tmap::test::timed_cell("BUFx4", 3, 1, {"A"}, {4}, 0.25, "A"));
  limit_load(d.inputs.liberty_text, "BUFx1", .5);
  d.inputs.io_load_ff = 4;
  d.inputs.sdc_text = "create_clock -name clk -period 2000 [get_ports clk]\nset_output_delay -clock clk 0 [get_ports y]\n";
  d.inputs.physical_clock_tree = true;
  std::vector<liberty::Dff_cell> ladder;
  for (const auto& [name, area, most] : {
           std::tuple{"FF1", 4,  .5},
           std::tuple{"FF4", 6, 4.0},
           std::tuple{"FF2", 5, 2.0}
  }) {
    liberty::Dff_cell cell;
    cell.name = name;
    cell.d_pin = "D";
    cell.clk_pin = "CLK";
    cell.q_pin = "Q";
    ladder.push_back(cell);
    d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), std::format(R"(
      cell({}) {{ area : {}; ff(IQ,IQN) {{ next_state : "D"; clocked_on : "CLK"; }}
        pin(CLK) {{ direction : input; clock : true; capacitance : 1; }}
        pin(D) {{ direction : input; capacitance : 1; }}
        pin(Q) {{ direction : output; function : "IQ"; max_capacitance : {}; timing() {{ related_pin : "CLK"; timing_type : rising_edge;
          cell_rise(scalar) {{ values("20"); }} cell_fall(scalar) {{ values("20"); }}
          rise_transition(scalar) {{ values("5"); }} fall_transition(scalar) {{ values("5"); }} }} }} }}
    )",
                                                                               name, area, most));
  }
  const auto io = d.library.create_io("top");
  io->add_input("clk", 1);
  io->add_input("a", 2);
  io->add_output("y", 3);
  const auto graph = io->create_graph();
  auto state = gu::create_typed_node(*graph, Ntype_op::Sub);
  state.set_subnode(liberty::create_dff_io(d.library, ladder.front()));
  state.attr(hhds::attrs::name).set("state");
  const auto tree = d.cell(*graph, "BUFx1", "tree"), gate = d.cell(*graph, "BUFx1", "gate");
  graph->get_input_pin("clk").connect_sink(tree.create_sink_pin("A"));
  tree.create_driver_pin("Y").connect_sink(state.create_sink_pin("CLK"));
  graph->get_input_pin("a").connect_sink(state.create_sink_pin("D"));
  state.create_driver_pin("Q").connect_sink(gate.create_sink_pin("A"));
  gate.create_driver_pin("Y").connect_sink(graph->get_output_pin("y"));
  const std::array ladders{ladder};
  const auto sized
      = tmap::size_design(d.library, "top", d.inputs, d.cells, {.delay_sweeps = 0, .area_sweeps = 0, .register_ladders = ladders, .meet_limits = true});
  EXPECT_EQ(sized.registers, 1u);
  EXPECT_EQ(cell_of(*graph, "state"), "FF2");
  EXPECT_EQ(cell_of(*graph, "gate"), "BUFx4");
  EXPECT_EQ(cell_of(*graph, "tree"), "BUFx1");
  // Without a move it can only take a register that fits its row.
  state.set_subnode(liberty::create_dff_io(d.library, ladder.front()));
  tmap::Design_size_options in_place{.delay_sweeps = 0, .area_sweeps = 0, .register_ladders = ladders, .meet_limits = true};
  in_place.row = [](std::string_view master) { return std::string(master == "FF2" ? "tall" : "base"); };
  tmap::size_design(d.library, "top", d.inputs, d.cells, in_place);
  EXPECT_EQ(cell_of(*graph, "state"), "FF4");
}

TEST(DesignSizer, RegisterCanDriveRemoteLogicButKeepsTreeIsolation) {
  for (const std::string_view scenario : {"logic", "tree", "missing_entry"}) {
    SCOPED_TRACE(scenario);
    const bool tree = scenario != "logic";
    Design d(2000);
    d.inputs.io_load_ff = 1;
    d.inputs.sdc_text = "create_clock -name clk -period 2000 [get_ports clk]\n";
    d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), R"(
      cell(FF) { area : 4; ff(IQ,IQN) { next_state : "D"; clocked_on : "CLK"; }
        pin(CLK) { direction : input; clock : true; }
        pin(D) { direction : input; }
        pin(Q) { direction : output; function : "IQ"; } }
    )");
    auto ff = d.library.create_io("FF");
    ff->add_input("CLK", 1);
    ff->add_input("D", 2);
    ff->add_output("Q", 3);
    auto io = d.library.create_io("top");
    io->add_input("clk", 1);
    io->add_input("a", 2);
    auto graph = io->create_graph();
    auto flop = gu::create_typed_node(*graph, Ntype_op::Sub);
    flop.set_subnode(ff);
    flop.attr(hhds::attrs::name).set("state");
    graph->get_input_pin("clk").connect_sink(flop.create_sink_pin("CLK"));
    graph->get_input_pin("a").connect_sink(flop.create_sink_pin("D"));
    const auto q = flop.create_driver_pin("Q");
    const auto isolator = scenario == "missing_entry" ? hhds::Node_class{} : d.cell(*graph, "BUFx1", "isolate");
    if (!isolator.is_invalid()) {
      q.connect_sink(isolator.create_sink_pin("A"));
    }
    for (int i = 0; i < 2; ++i) {
      auto sink = d.cell(*graph, tree ? "INVx1" : "NAND2x1", std::format("gate{}", i));
      gu::set_color(sink, scenario == "missing_entry" ? 1 : i + 1);
      (isolator.is_invalid() ? q : isolator.create_driver_pin("Y")).connect_sink(sink.create_sink_pin("A"));
      if (!tree) {
        graph->get_input_pin("a").connect_sink(sink.create_sink_pin("B"));
      }
      const auto name = std::format("y{}", i);
      io->add_output(name, i + 3);
      sink.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
    }
    if (scenario == "missing_entry") {
      // A receiver can first need its entry buffer after sizing has grown its branches.
      const tmap::Design_fanout_options published{.timing = false, .color_edges = true, .direct_data = true};
      EXPECT_GT(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, published).buffers, 0u);
      EXPECT_TRUE(tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, published).error.empty());
      continue;
    }
    const auto id = isolator.get_definition_index();
    const std::array stages{
        std::pair{id.gid, id.value}
    };
    const auto stats = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                         {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 4, .cross_boundary = true, .realized_cells = stages});
    EXPECT_EQ(stats.dissolved, tree ? 0u : 1u);
    EXPECT_EQ(has(*graph, "isolate"), tree);
  }
}

TEST(DesignSizer, SharedEntryBypassChecksEveryDriver) {
  for (bool overloaded : {false, true}) {
    Design d(2000);
    d.inputs.io_load_ff = 1;
    auto reader = d.library.create_io("reader");
    reader->add_input("a", 1);
    reader->add_output("y", 2);
    reader->add_output("z", 3);
    auto sub = reader->create_graph();
    auto entry = d.cell(*sub, "BUFx1", "entry");
    sub->get_input_pin("a").connect_sink(entry.create_sink_pin("A"));
    for (auto port : {"y", "z"}) {
      auto sink = d.cell(*sub, "INVx1", port);
      entry.create_driver_pin("Y").connect_sink(sink.create_sink_pin("A"));
      sink.create_driver_pin("Y").connect_sink(sub->get_output_pin(port));
    }
    const auto id = entry.get_definition_index();
    const std::array stages{
        std::pair{id.gid, id.value}
    };
    auto top = d.library.create_io("top");
    top->add_input("a", 1);
    auto graph = top->create_graph();
    int pid = 2;
    for (auto name : {"first", "second"}) {
      auto source = d.cell(*graph, "INVx2", std::format("source_{}", name));
      graph->get_input_pin("a").connect_sink(source.create_sink_pin("A"));
      auto inst = gu::create_typed_node(*graph, Ntype_op::Sub);
      inst.set_subnode(reader);
      inst.attr(hhds::attrs::name).set(name);
      source.create_driver_pin("Y").connect_sink(inst.create_sink_pin(1));
      for (int pin : {2, 3}) {
        const auto port = std::format("{}_{}", name, pin);
        top->add_output(port, pid++);
        inst.create_driver_pin(pin).connect_sink(graph->get_output_pin(port));
      }
      if (overloaded && std::string_view{name} == "second") {
        top->add_output("extra", pid++);
        source.create_driver_pin("Y").connect_sink(graph->get_output_pin("extra"));
      }
    }
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                         {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 2, .cross_boundary = true, .realized_cells = stages});
    EXPECT_EQ(sized.dissolved, overloaded ? 0u : 1u);
    EXPECT_EQ(has(*sub, "entry"), overloaded);
    EXPECT_EQ(tmap::check_design_fanout(*graph, d.inputs, d.cells, 2, {.color_edges = true, .direct_data = true}).over, 0u);
  }
}

TEST(DesignSizer, ABypassIsPricedWithTheWireItLeaves) {
  // A buffer and its four loads, next to their driver in a large region or in a small region of their own. The wires in the small one are short.
  // Without the buffer each load there has a longer wire to the driver than the buffer had, and that costs more than the buffer.
  for (const bool remote : {false, true}) {
    SCOPED_TRACE(remote ? "remote" : "local");
    Design d(100, true, tmap::test::timed_cell("LARGE", 1000, 1, {"A", "B"}, {10, 10}, 4, "A|B"));
    d.inputs.io_load_ff = 1;
    d.inputs.wire.color = true;
    d.inputs.wire.cap_ff_um = .01;
    d.inputs.wire.res_ohm_um = 40000;
    d.inputs.wire.reference_area_um2 = d.inputs.wire.reference_liberty_area = 1;
    const auto top = d.library.create_io("top");
    top->add_input("a", 1);
    top->add_output("z", 2);
    const auto graph = top->create_graph();
    const auto large = d.cell(*graph, "LARGE", "large"), source = d.cell(*graph, "INVx1", "source");
    graph->get_input_pin("a").connect_sink(large.create_sink_pin("A"));
    graph->get_input_pin("a").connect_sink(large.create_sink_pin("B"));
    large.create_driver_pin("Y").connect_sink(graph->get_output_pin("z"));
    graph->get_input_pin("a").connect_sink(source.create_sink_pin("A"));
    const auto loads = [&](hhds::Graph& g, const hhds::Pin_class& from) {
      const auto entry = d.cell(g, "BUFx1", "entry");
      from.connect_sink(entry.create_sink_pin("A"));
      for (int i = 0; i < 4; ++i) {
        const auto load = d.cell(g, "INVx1", std::format("load{}", i));
        entry.create_driver_pin("Y").connect_sink(load.create_sink_pin("A"));
        load.create_driver_pin("Y").connect_sink(g.get_output_pin(std::format("y{}", i)));
      }
      const auto id = entry.get_definition_index();
      return std::array{std::pair{id.gid, id.value}};
    };
    const auto reader = d.library.create_io("reader");
    reader->add_input("a", 1);
    for (int i = 0; i < 4; ++i) {
      top->add_output(std::format("y{}", i), i + 3);
      reader->add_output(std::format("y{}", i), i + 2);
    }
    const auto inner = reader->create_graph();
    const auto stages = remote ? loads(*inner, inner->get_input_pin("a")) : loads(*graph, source.create_driver_pin("Y"));
    if (remote) {
      auto inst = gu::create_typed_node(*graph, Ntype_op::Sub);
      inst.set_subnode(reader);
      inst.attr(hhds::attrs::name).set("reader");
      source.create_driver_pin("Y").connect_sink(inst.create_sink_pin(1));
      for (int i = 0; i < 4; ++i) {
        inst.create_driver_pin(i + 2).connect_sink(graph->get_output_pin(std::format("y{}", i)));
      }
    }
    const auto sized = tmap::size_design(d.library, "top", d.inputs, d.cells,
                                         {.delay_sweeps = 0, .area_sweeps = 0, .max_fanout = 4, .cross_boundary = true, .realized_cells = stages});
    EXPECT_TRUE(sized.lost.empty()) << sized.lost;
    EXPECT_EQ(sized.dissolved, remote ? 0U : 1U);
    EXPECT_EQ(has(remote ? *inner : *graph, "entry"), remote);
  }
}
