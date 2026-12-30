// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_fanout.hpp"

#include <format>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "cell.hpp"
#include "cell_netlist.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "rapidjson/document.h"
#include "test_library.hpp"

namespace {
using namespace livehd;
namespace gu = livehd::graph_util;

// The sized test library (INVx1/x2/x4, BUFx1, NAND2) over a mapped hierarchy: one region drives a net that other
// regions read.
struct Design {
  hhds::GraphLibrary          library;
  tmap::Match_library         cells;
  timing::fast::Report_inputs inputs;

  // `unit_ps`: a technology with that many times the delays.
  explicit Design(int unit_ps = 1) : cells(tmap::test::timed_library_of(tmap::test::sized_library(unit_ps))) {
    inputs.liberty_text = tmap::test::sized_library(unit_ps);
    inputs.sdc_text     = "create_clock -name v -period 1000\n";
    inputs.io_load_ff   = 1;
    inputs.time_unit_ps = unit_ps;
  }
  auto cell(hhds::Graph& g, const std::string& type, const std::string& name) {
    for (uint32_t id = 0; id < cells.size(); ++id) {
      if (cells.gate(id).name == type) {
        auto node = gu::create_typed_node(g, Ntype_op::Sub);
        node.set_subnode(synth::declare_cell(library, cells.cells().type(id)).io);
        node.attr(hhds::attrs::name).set(name);
        return node;
      }
    }
    throw std::runtime_error("no cell " + type);
  }
  // A region reading `a` with `loads` inverters, one output each. With several lanes it reads the second bit of that bus.
  std::shared_ptr<hhds::GraphIO> reader(const std::string& name, int loads, int lanes = 1) {
    auto io = library.create_io(name);
    io->add_input("a", 1);
    io->set_bits("a", lanes);
    for (int i = 0; i < loads; ++i) {
      io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
    }
    auto g = io->create_graph();
    auto a = g->get_input_pin("a");
    if (lanes > 1) {
      a = gu::create_get_mask(*g, a, 1).create_driver_pin(0);
      gu::set_ubits(a, 1);
    }
    for (int i = 0; i < loads; ++i) {
      const auto u = cell(*g, "INVx1", std::format("g{}_INVx1", i));
      a.connect_sink(u.create_sink_pin("A"));
      u.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
    }
    return io;
  }
  // top: a -> [driver region: one inverter] -> `copies` instances of `region`; every reader output is a top output.
  // With `driven` false the readers take the top input itself.
  std::shared_ptr<hhds::Graph> top(const std::shared_ptr<hhds::GraphIO>& region, int loads, int copies, bool driven = true, int hops = 0) {
    auto dio = library.create_io("driver");
    dio->add_input("a", 1);
    dio->add_output("y", 2);
    auto dg = dio->create_graph();
    const auto inv = cell(*dg, "INVx1", "g0_INVx1");
    dg->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
    inv.create_driver_pin("Y").connect_sink(dg->get_output_pin("y"));

    auto io = library.create_io("top");
    io->add_input("a", 1);
    hhds::Port_id port = 2;
    for (int c = 0; c < copies; ++c) {
      for (int i = 0; i < loads; ++i) {
        io->add_output(std::format("y{}_{}", c, i), port++);
      }
    }
    auto g = io->create_graph();
    auto source = g->get_input_pin("a");
    if (driven) {
      auto d = gu::create_typed_node(*g, Ntype_op::Sub);
      d.set_subnode(dio);
      d.attr(hhds::attrs::name).set("d");
      source.connect_sink(d.create_sink_pin("a"));
      source = d.create_driver_pin("y");
    }
    if (hops) {
      auto wire = library.create_io("wire");
      wire->add_input("a", 1);
      wire->add_output("y", 2);
      auto body = wire->create_graph();
      body->get_input_pin("a").connect_sink(body->get_output_pin("y"));
      for (int i = 0; i < hops; ++i) {
        auto link = gu::create_typed_node(*g, Ntype_op::Sub);
        link.set_subnode(wire);
        link.attr(hhds::attrs::name).set(std::format("link{}", i));
        source.connect_sink(link.create_sink_pin("a"));
        source = link.create_driver_pin("y");
      }
    }
    for (int c = 0; c < copies; ++c) {
      auto r = gu::create_typed_node(*g, Ntype_op::Sub);
      r.set_subnode(region);
      r.attr(hhds::attrs::name).set(std::format("r{}", c));
      source.connect_sink(r.create_sink_pin("a"));
      for (int i = 0; i < loads; ++i) {
        r.create_driver_pin(std::format("y{}", i)).connect_sink(g->get_output_pin(std::format("y{}_{}", c, i)));
      }
    }
    return g;
  }
  static int buffers(hhds::Graph& g) {
    int count = 0;
    for (auto node : g.body().nodes()) {
      count += node.get_name().starts_with("xf") ? 1 : 0;
    }
    return count;
  }
  // The widest net of a region, in pins of its own cells.
  static size_t widest(hhds::Graph& g) {
    size_t most = 0;
    for (auto node : g.body().nodes()) {
      for (const auto& pin : node.out_pins()) {
        size_t count = 0;
        for ([[maybe_unused]] const auto& edge : pin.out_edges()) {
          ++count;
        }
        most = std::max(most, count);
      }
    }
    return most;
  }
};

TEST(DesignFanout, ColorBoundaryCountsPinsAndChecksEveryLevel) {
  using Region = tmap::Color_fanout::Region;
  tmap::Color_fanout edge;
  edge.source = {1, 7};
  for (int i = 0; i < 4; ++i) {
    edge.add(edge.source);
  }
  edge.add({2, 8});
  EXPECT_EQ(edge.root_loads(), 5u);  // includes a single remote pin
  EXPECT_TRUE(edge.valid(4, edge.plan(4)));
  for (int i = 0; i < 20; ++i) {
    edge.add({2, 8});
  }
  EXPECT_EQ(edge.root_loads(), 5u);
  auto tree = edge.plan(4);
  ASSERT_TRUE(edge.valid(4, tree));
  ASSERT_EQ(tree.size(), 5u);
  EXPECT_EQ(tree.front().owner, (Region{2, 8}));
  tree.front().owner = edge.source;
  EXPECT_FALSE(edge.valid(4, tree));
  // Another occurrence, even with the same color number, makes this a broadcast.
  edge.add({3, 8});
  tree = edge.plan(4);
  ASSERT_TRUE(edge.valid(4, tree));
  for (const auto& level : tree) {
    EXPECT_EQ(level.owner, edge.source);
  }
  tree.front().drivers = 5;  // 22 pins cannot fit
  EXPECT_FALSE(edge.valid(4, tree));
  tree = edge.plan(4);
  tree.back().loads++;
  EXPECT_FALSE(edge.valid(4, tree));
  tree = edge.plan(4);
  tree.front().owner = edge.destination;
  EXPECT_FALSE(edge.valid(4, tree));
}

TEST(DesignFanout, OneReaderIsolatesInsideAndBroadcastIsolatesAtDriver) {
  for (const int copies : {1, 2, 7}) {
    Design d;
    const auto reader = d.reader("reader", 3);
    const auto graph = d.top(reader, 3, copies);
    const tmap::Design_fanout_options policy{.timing = false, .color_edges = true};
    const auto before = tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy);
    EXPECT_EQ(before.over, copies > 1 ? 1u : 0u);
    EXPECT_FALSE(before.error.empty());
    EXPECT_EQ(before.broadcast, copies > 1 ? 1u : 0u);
    auto deferred = policy;
    deferred.virtual_all = true;
    const auto planned = tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, deferred);
    EXPECT_TRUE(planned.error.empty()) << planned.error;
    EXPECT_EQ(planned.virtual_buffers, copies == 1 ? 1u : copies == 2 ? 3u : 9u);
    EXPECT_EQ(planned.virtual_data, planned.virtual_buffers);
    EXPECT_EQ(planned.virtual_clock + planned.virtual_reset, 0u);
    const auto result = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy);
    EXPECT_GT(result.buffers, 0u);
    EXPECT_EQ(Design::buffers(*reader->get_graph()), copies == 1 ? 1 : 0);
    EXPECT_EQ(Design::buffers(*d.library.find_io("driver")->get_graph()), copies == 1 ? 0 : 1);
    const auto after = tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy);
    EXPECT_TRUE(after.error.empty()) << after.error;
    EXPECT_EQ(after.unresolved, 0u);
    EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).buffers, 0u);
  }
}

// The readers behind one input of a module stay together: whoever drives the module cannot tell them apart. With more of them than a
// stage is to have, their own module gets the buffers, as it does for a cap.
TEST(DesignFanout, WirePlanningKeepsReadersOfOneInputTogether) {
  const auto wns = [](hhds::Graph& graph, const Design& d) {
    timing::fast::Fanout_binding binding;
    return timing::fast::Synth_timing(graph, d.inputs, &binding).engine().wns();
  };
  for (const int readers : {20, 4}) {
    Design d;
    d.inputs.sdc_text = "create_clock -name v -period 1\nset_input_delay -clock v 0 [all_inputs]\nset_output_delay -clock v 0 [all_outputs]\n";
    d.inputs.wire.cap_ff_um = .1;
    d.inputs.wire.res_ohm_um = 1000;
    d.inputs.wire.reference_area_um2 = d.inputs.wire.reference_liberty_area = 1;
    const auto region = d.reader("reader", readers);
    const auto graph = d.top(region, readers, 40 / readers);
    const auto bound = [&](uint32_t cap, float window) {
      return tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, cap, {.color_edges = true, .wire_window = window}).buffers;
    };
    ASSERT_EQ(bound(48, 0), 1u);  // for the broadcast
    const auto outside = Design::buffers(*graph), inside = Design::buffers(*region->get_graph());
    const auto before = wns(*graph, d);
    EXPECT_GT(bound(48, .2F), 0u) << readers;
    EXPECT_EQ(Design::buffers(*graph) > outside, readers == 4);
    EXPECT_EQ(Design::buffers(*region->get_graph()) > inside, readers == 20);
    EXPECT_GT(wns(*graph, d), before) << readers;
    // The estimate counts whole inputs like the trees do, so the next pass has nothing to gain.
    EXPECT_EQ(bound(48, .2F), 0u) << readers;
    bound(4, .2F);
    EXPECT_EQ(tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, {.color_edges = true}).over, 0u) << readers;
  }
}

TEST(DesignFanout, VirtualBoundaryMatchesRealizedDelayAndAreaBelowCap) {
  for (const auto& [loads, copies] : {std::pair{1, 1}, {3, 1}, {2, 2}}) {
    Design d;
    d.inputs.sdc_text = "create_clock -name v -period 1\nset_input_delay -clock v 0 [all_inputs]\nset_output_delay -clock v 0 [all_outputs]\n";
    const auto graph = d.top(d.reader("reader", loads), loads, copies);
    const auto direct = timing::fast::Synth_timing(*graph, d.inputs).engine().wns();
    auto in = d.inputs;
    in.virtual_input_buffer = "BUFx1";
    in.virtual_order = timing::fast::Tree_order::slots;
    in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 16, 0); };
    const auto expected = loads * copies > 1 ? 1u : 0u;
    const auto estimate = timing::fast::Synth_timing(*graph, in).engine().wns();
    if (expected) {
      EXPECT_LT(estimate, direct);
    } else {
      EXPECT_EQ(estimate, direct);
    }
    const auto built = tmap::bound_design_fanout(d.library, "top", in, d.cells, 16, {.realize = true, .color_edges = true});
    EXPECT_EQ(built.buffers, expected);
    EXPECT_EQ(built.estimated_buffers, built.buffers);
    EXPECT_DOUBLE_EQ(built.estimated_tree_area, built.tree_area);
    EXPECT_FLOAT_EQ(estimate, timing::fast::Synth_timing(*graph, d.inputs).engine().wns());
    // Rebinding with the virtual model must not charge the physical stage a second time.
    EXPECT_EQ(timing::fast::Synth_timing(*graph, in).engine().virtual_buffer_count(), 0u);
  }
}

// A placement builds its trees from the positions and gives a color crossing no stage of its own. A design on its way there is timed without.
TEST(DesignFanout, APlacementAddsNoStageAtAColorCrossing) {
  Design d;
  d.inputs.sdc_text = "create_clock -name v -period 1\nset_input_delay -clock v 0 [all_inputs]\nset_output_delay -clock v 0 [all_outputs]\n";
  const auto graph = d.top(d.reader("reader", 3), 3, 1);
  const auto direct = timing::fast::Synth_timing(*graph, d.inputs).engine().wns();
  auto in = d.inputs;
  in.virtual_input_buffer = "BUFx1";
  for (const bool crossings : {true, false}) {
    SCOPED_TRACE(crossings);
    in.virtual_crossings = crossings;
    in.virtual_data_limits
        = [&, crossings](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 16, 0, crossings); };
    timing::fast::Synth_timing session(*graph, in);
    EXPECT_EQ(session.engine().virtual_buffer_count(), crossings ? 1u : 0u);
    EXPECT_EQ(session.engine().wns() < direct, crossings);
    EXPECT_EQ(tmap::check_design_fanout(*graph, in, d.cells, 16, {.color_edges = true, .virtual_all = true}).virtual_data, crossings ? 1u : 0u);
  }
}

TEST(DesignFanout, VirtualPairRealizesBothLevelsOnEveryReader) {
  Design d;
  auto& lib = d.inputs.liberty_text;
  const auto arc = lib.find("timing() {", lib.find("cell(INVx1)"));
  ASSERT_NE(arc, std::string::npos);
  lib.insert(arc + 10, " timing_sense : negative_unate; ");
  d.inputs.sdc_text = "create_clock -name v -period 1\nset_input_delay -clock v 0 [all_inputs]\nset_output_delay -clock v 0 [all_outputs]\n";
  const auto reader = d.reader("reader", 6);
  const auto graph = d.top(reader, 6, 1);
  auto in = d.inputs;
  in.virtual_input_buffer = "BUFx1";
  in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 3, 0); };
  const auto estimate = timing::fast::Synth_timing(*graph, in).engine().wns();
  EXPECT_EQ(Design::buffers(*reader->get_graph()), 0);
  const auto built = tmap::bound_design_fanout(d.library, "top", in, d.cells, 3, {.realize = true, .color_edges = true});
  EXPECT_EQ(built.inverters, 3u);
  EXPECT_EQ(built.buffers, built.estimated_buffers);
  EXPECT_DOUBLE_EQ(built.tree_area, built.estimated_tree_area);
  EXPECT_FLOAT_EQ(estimate, timing::fast::Synth_timing(*graph, d.inputs).engine().wns());
  EXPECT_LE(Design::widest(*reader->get_graph()), 3u);
  int found = 0;
  for (auto node : reader->get_graph()->body().nodes()) {
    if (!node.get_name().starts_with("g")) {
      continue;
    }
    ++found;
    auto source = node.get_sink_pin("A").get_driver_pin();
    for (int i = 0; i < 2; ++i) {
      const auto stage = source.get_master_node();
      ASSERT_NE(stage.get_name().find("_INV"), std::string_view::npos);
      source = stage.get_sink_pin("A").get_driver_pin();
    }
    EXPECT_EQ(source, reader->get_graph()->get_input_pin("a"));
  }
  EXPECT_EQ(found, 6);
}

TEST(DesignFanout, SharedDefinitionChargesEveryDriverAndReceiverOccurrence) {
  Design d;
  const auto reader = d.reader("reader", 2);
  const auto top = d.top(reader, 2, 3);
  const auto driver = d.library.find_io("driver");
  // One driver broadcasts to two readers. The other copy drives only one reader.
  // The shared driver definition gets a shield and the shared reader gets an entry.
  hhds::Pin_class third;
  for (auto node : top->body().nodes()) {
    if (node.get_name() == "r2") {
      third = node.get_sink_pin("a");
    }
  }
  ASSERT_TRUE(third.is_valid());
  third.del_sink(third.get_driver_pin());
  auto second = gu::create_typed_node(*top, Ntype_op::Sub);
  second.set_subnode(driver);
  second.attr(hhds::attrs::name).set("second");
  top->get_input_pin("a").connect_sink(second.create_sink_pin("a"));
  second.create_driver_pin("y").connect_sink(third);

  auto in = d.inputs;
  in.virtual_input_buffer = "BUFx1";
  in.virtual_input_fanout = 16;
  in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 16, 0); };
  const auto built = tmap::bound_design_fanout(d.library, "top", in, d.cells, 16, {.realize = true, .color_edges = true});
  EXPECT_EQ(Design::buffers(*driver->get_graph()), 1);
  EXPECT_EQ(Design::buffers(*reader->get_graph()), 1);
  EXPECT_EQ(built.estimated_buffers, 2u + 3u);
  EXPECT_EQ(timing::fast::Synth_timing(*top, in).engine().virtual_buffer_count(), 0u);
}

TEST(DesignFanout, ResetEntryUsesSlackAcrossAnInverterEvenBelowTheCap) {
  for (const bool reset : {false, true}) {
    for (const bool tight : {false, true}) {
      Design d;
      d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), tmap::test::timed_cell("BUFx4", 6, 1, {"A"}, {5}, .25, "A"));
      d.cells = tmap::test::timed_library_of(d.inputs.liberty_text);
      const auto reader = d.reader("reader", 12);
      const auto top = d.top(reader, 12, 1);
      if (reset) {
        gu::add_signal_roles(top->get_input_pin("a"), attrs::signal_reset);
      }
      auto& in = d.inputs;
      in.sdc_text = std::format("create_clock -name v -period {}\nset_input_delay -clock v 0 [all_inputs]\nset_output_delay -clock v 0 [all_outputs]\n",
                                tight ? 1 : 1000);
      in.virtual_input_buffer = "BUFx4";
      in.virtual_input_strengths = {"BUFx1", "BUFx4"};
      in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 24, 16); };
      const auto built = tmap::bound_design_fanout(d.library, "top", in, d.cells, 24, {.reset_max = 16, .realize = true, .color_edges = true});
      EXPECT_EQ(built.buffers, 1u);
      EXPECT_EQ(built.over, 0u);
      EXPECT_DOUBLE_EQ(built.tree_area, reset && !tight ? 2 : 6);
    }
  }
}

TEST(DesignFanout, WideReceiverPacksOnlyAwayFromTheWorstPath) {
  // Both paths miss the clock. Tighten an independent output to move
  // the wide crossing out of the critical window without changing its load.
  for (const bool critical : {true, false}) {
    Design d;
    const auto reader = d.reader("reader", 33);
    const auto graph = d.top(reader, 33, 1);
    d.library.find_io("top")->add_output("other", 40);
    const auto other = d.cell(*graph, "INVx1", "other_inv");
    graph->get_input_pin("a").connect_sink(other.create_sink_pin("A"));
    other.create_driver_pin("Y").connect_sink(graph->get_output_pin("other"));
    auto in = d.inputs;
    in.sdc_text = "create_clock -name v -period 1\nset_input_delay -clock v 0 [all_inputs]\nset_output_delay -clock v 0 [all_outputs]\n";
    if (!critical) {
      in.sdc_text += "set_output_delay -clock v 5000 [get_ports other]\n";
    }
    in.virtual_input_buffer = "BUFx1";
    in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 24, 0); };
    const auto stats = tmap::bound_design_fanout(d.library, "top", in, d.cells, 24, {.realize = true, .color_edges = true});
    EXPECT_LT(stats.estimated_wns_ps, 0);
    EXPECT_EQ(stats.over, 0u);
    EXPECT_EQ(stats.buffers, critical ? 7u : 2u);
    EXPECT_LE(Design::widest(*reader->get_graph()), 24u);
    EXPECT_TRUE(tmap::check_design_fanout(*graph, d.inputs, d.cells, 24, {.color_edges = true}).error.empty());
  }
}

TEST(DesignFanout, PackingCannotIncreaseTheLocalDriversLoadBudget) {
  Design d;
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  auto graph = io->create_graph();
  auto source = d.cell(*graph, "INVx1", "source");
  gu::set_color(source, 1);
  graph->get_input_pin("a").connect_sink(source.create_sink_pin("A"));
  const auto root = source.create_driver_pin("Y");
  // 30 local pins, three remote pins, and an unrelated late path.
  for (int i = 0; i < 34; ++i) {
    const auto name = std::format("y{}", i);
    io->add_output(name, i + 2);
    auto load = d.cell(*graph, "INVx1", std::format("load{}", i));
    gu::set_color(load, i < 30 ? 1 : 2);
    (i == 33 ? graph->get_input_pin("a") : root).connect_sink(load.create_sink_pin("A"));
    load.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
  }
  auto in = d.inputs;
  in.sdc_text
      = "create_clock -name v -period 1\nset_input_delay -clock v 0 [all_inputs]\nset_output_delay -clock v 0 [all_outputs]\n"
        "set_output_delay -clock v 5000 [get_ports y33]\n";
  in.virtual_input_buffer = "BUFx1";
  in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 24, 0); };
  const auto stats = tmap::bound_design_fanout(d.library, "top", in, d.cells, 24, {.realize = true, .color_edges = true});
  unsigned root_loads = 0;
  for ([[maybe_unused]] const auto& edge : root.out_edges()) {
    ++root_loads;
  }
  EXPECT_LE(root_loads, 6u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_TRUE(tmap::check_design_fanout(*graph, d.inputs, d.cells, 24, {.color_edges = true}).error.empty());
}

TEST(DesignFanout, LocalReaderLeavesAllSlotsOfTheRemoteEntryAvailable) {
  Design d;
  const auto io = d.library.create_io("top");
  io->add_input("a", 1);
  const auto graph = io->create_graph();
  auto source = d.cell(*graph, "INVx1", "source");
  gu::set_color(source, 1);
  graph->get_input_pin("a").connect_sink(source.create_sink_pin("A"));
  const auto root = source.create_driver_pin("Y");
  for (int i = 0; i < 54; ++i) {
    const auto name = std::format("y{}", i);
    io->add_output(name, i + 2);
    auto load = d.cell(*graph, "INVx1", std::format("load{}", i));
    gu::set_color(load, i == 0 ? 1 : 2);
    root.connect_sink(load.create_sink_pin("A"));
    load.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
  }
  auto in = d.inputs;
  in.virtual_input_buffer = "BUFx1";
  in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 24, 0); };
  const auto stats = tmap::bound_design_fanout(d.library, "top", in, d.cells, 24, {.realize = true, .color_edges = true});
  EXPECT_EQ(stats.estimated_buffers, 3u);  // one receiver entry and two children for 53 pins
  EXPECT_EQ(stats.buffers, 3u);
  unsigned root_loads = 0;
  for ([[maybe_unused]] const auto& edge : root.out_edges()) {
    ++root_loads;
  }
  EXPECT_EQ(root_loads, 2u);
  EXPECT_LE(Design::widest(*graph), 24u);
  EXPECT_EQ(tmap::check_design_fanout(*graph, d.inputs, d.cells, 24, {.color_edges = true}).over, 0u);
}

TEST(DesignFanout, FlatColorsReserveOneLoadForTheReceivingColor) {
  for (const int local : {0, 2, 6}) {
    Design d;
    auto io = d.library.create_io("top");
    io->add_input("a", 1);
    for (int i = 0; i < local + 3; ++i) {
      io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
    }
    auto graph = io->create_graph();
    auto source = d.cell(*graph, "INVx1", "source");
    gu::set_color(source, 1);
    graph->get_input_pin("a").connect_sink(source.create_sink_pin("A"));
    auto root = source.create_driver_pin("Y");
    for (int i = 0; i < local + 3; ++i) {
      auto load = d.cell(*graph, "INVx1", std::format("load{}", i));
      gu::set_color(load, i < local ? 1 : 2);
      root.connect_sink(load.create_sink_pin("A"));
      load.create_driver_pin("Y").connect_sink(graph->get_output_pin(std::format("y{}", i)));
    }
    const tmap::Design_fanout_options policy{.timing = false, .color_edges = true};
    EXPECT_FALSE(tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy).error.empty());
    if (local == 2) {
      // Only the three remote loads go through the entry. The driver
      // still sees both local loads and one buffer input.
      auto in = d.inputs;
      in.virtual_input_buffer = "BUFx1";
      in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 4, 0); };
      timing::fast::Synth_timing session(*graph, in);
      auto& engine = session.engine();
      EXPECT_EQ(engine.virtual_buffer_count(), 1u);
      for (uint32_t net = 0; net < engine.wire().net_virtual.size(); ++net) {
        if (engine.timed_as_tree(net)) {
          EXPECT_FLOAT_EQ(engine.net_load_ff(net, 0), 3.f);
        }
      }
    }
    tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy);
    const auto after = tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy);
    EXPECT_TRUE(after.error.empty()) << after.error;
    EXPECT_EQ(after.unresolved, 0u);
    int remote = 0;
    for (const auto& edge : root.out_edges()) {
      remote += gu::node_color_of(edge.sink.get_master_node()) == 2;
    }
    EXPECT_EQ(remote, 1);
    EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).buffers, 0u);
  }
}

TEST(DesignFanout, DeepBroadcastCountsBothReadersPastWireOnlyInstances) {
  Design d;
  const auto reader = d.reader("reader", 3);
  const auto graph = d.top(reader, 3, 2, true, 30);
  const tmap::Design_fanout_options policy{.timing = false, .color_edges = true};
  EXPECT_EQ(tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy).excess, 2u);
  tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy);
  const auto after = tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy);
  EXPECT_TRUE(after.error.empty()) << after.error;
  EXPECT_EQ(after.unresolved, 0u);
  EXPECT_EQ(Design::buffers(*reader->get_graph()), 0);
}

TEST(DesignFanout, ANetUnderTheCapIsUntouched) {
  Design d;
  const auto region = d.reader("reader", 2);
  d.top(region, 2, 2);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 0u);
  EXPECT_EQ(stats.buffers, 0u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 0);
}

TEST(DesignFanout, AWeakDriverUnderTheCapGetsEntryBuffers) {
  // 3 regions x 5 loads on the smallest inverter, under a cap of 16. The region of the loads does not see the driver;
  // the design does: 15 pins cost the inverter more than a buffer in front of each five.
  Design d;
  const auto region = d.reader("reader", 5);
  d.top(region, 5, 3);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16);
  EXPECT_EQ(stats.nets, 0u);
  EXPECT_EQ(stats.weak, 1u);
  EXPECT_EQ(stats.entries, 1u);
  EXPECT_EQ(stats.buffers, 1u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 1);
  // The driver now carries three buffers: nothing is left to gain.
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16);
  EXPECT_EQ(again.weak, 0u);
  EXPECT_EQ(again.buffers, 0u);
}

TEST(DesignFanout, EachRegionEntryOfAWideNetGetsOneBuffer) {
  // 3 regions x 3 loads = 9 loads on one inverter, never more than 3 in a region. The region is one definition: one
  // buffer serves its three occurrences, and the driver sees three pins.
  Design d;
  const auto region = d.reader("reader", 3);
  d.top(region, 3, 3);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.entries, 1u);
  EXPECT_EQ(stats.buffers, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 1);
  // Nothing is left to do.
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.nets, 0u);
  EXPECT_EQ(again.buffers, 0u);
}

TEST(DesignFanout, AnEntryPastTheCapGetsATree) {
  // 2 regions x 5 loads against a cap of 2: no net of a region's own cells is left with more than 2 loads.
  Design d;
  const auto region = d.reader("reader", 5);
  d.top(region, 5, 2);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 2);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.entries, 1u);
  EXPECT_EQ(stats.buffers, 4u);  // the entry, two branches, and one more under the branch of three
  EXPECT_LE(Design::widest(*region->get_graph()), 2u);
}

TEST(DesignFanout, ADeepTreeIsInverterPairsAndEveryLoadKeepsItsPolarity) {
  // The test library's inverter is half its buffer: two tree levels are a pair of inverter levels. Every load must
  // still sit behind an even number of them, whatever the count leaves over.
  for (const int loads : {5, 6, 7, 9, 13}) {
    Design d;
    const auto region = d.reader("reader", loads);
    d.top(region, loads, 2);
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 2);
    EXPECT_EQ(stats.entries, 1u) << loads;
    EXPECT_GT(stats.inverters, 0u) << loads;
    EXPECT_LE(Design::widest(*region->get_graph()), 2u) << loads;
    auto& g = *region->get_graph();
    int found = 0;
    for (auto node : g.body().nodes()) {
      if (!node.get_name().starts_with("g")) {
        continue;  // a tree cell
      }
      ++found;
      bool odd = false;
      auto from = node.get_sink_pin("A").get_driver_pin();
      for (int steps = 0; from.get_master_node().get_name().starts_with("xf"); ++steps) {
        ASSERT_LT(steps, 16) << loads;
        const auto via = from.get_master_node();
        odd ^= via.get_name().find("_INV") != std::string_view::npos;
        from = via.get_sink_pin("A").get_driver_pin();
      }
      EXPECT_FALSE(odd) << loads << " loads: " << node.get_name() << " reads the complement";
    }
    EXPECT_EQ(found, loads);
  }
}

TEST(DesignFanout, MoreRegionsThanTheCapGetATreeWhereTheParentDealsThemOut) {
  // The driver's region has one use, its output port; the parent wires that port to five region instances. Past the
  // cap of 4 the tree goes into the parent, on the instance output, under the entry buffer each region keeps.
  Design d;
  const auto region = d.reader("reader", 2);
  const auto top = d.top(region, 2, 5);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.drivers, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 1);  // the entry buffer each reader occurrence shares
  EXPECT_EQ(Design::buffers(*top), 2);
  EXPECT_LE(Design::widest(*top), 4u);
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.drivers, 0u);
  EXPECT_EQ(again.over, 0u);
}

TEST(DesignFanout, SharedDriverPacksMuxSelectsAcrossAllOccurrences) {
  // Every copy drives two 20-bit mux banks, but a different pair of output ports is connected in each copy.
  Design d;
  auto& lib = d.inputs.liberty_text;
  lib.insert(lib.rfind('}'), tmap::test::timed_cell("MUX2", 4, 1, {"A", "B", "S"}, {10, 10, 10}, 2, "(S&B)|(!S&A)"));
  d.cells = tmap::test::timed_library_of(lib);
  auto bank = d.library.create_io("bank");
  bank->add_input("sel", 1);
  for (int i = 0; i < 20; ++i) {
    bank->add_output(std::format("y{}", i), i + 2);
  }
  auto bg = bank->create_graph();
  for (int i = 0; i < 20; ++i) {
    auto mux = d.cell(*bg, "MUX2", std::format("mux{}", i));
    bg->get_input_pin("sel").connect_sink(mux.create_sink_pin("S"));
    gu::create_const(*bg, *Dlop::create_integer(0)).connect_sink(mux.create_sink_pin("A"));
    gu::create_const(*bg, *Dlop::create_integer(1)).connect_sink(mux.create_sink_pin("B"));
    mux.create_driver_pin("Y").connect_sink(bg->get_output_pin(std::format("y{}", i)));
  }
  auto driver = d.library.create_io("driver");
  driver->add_input("a", 1);
  for (int p = 0; p < 3; ++p) {
    driver->add_output(std::format("s{}", p), p + 2);
  }
  auto dg = driver->create_graph();
  auto buf = d.cell(*dg, "BUFx1", "select");
  dg->get_input_pin("a").connect_sink(buf.create_sink_pin("A"));
  auto sel = buf.create_driver_pin("Y");
  for (int p = 0; p < 3; ++p) {
    sel.connect_sink(dg->get_output_pin(std::format("s{}", p)));
  }
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  for (int i = 0; i < 120; ++i) {
    io->add_output(std::format("y{}", i), i + 2);
  }
  auto top = io->create_graph();
  int out = 0;
  for (int c = 0; c < 3; ++c) {
    auto source = gu::create_typed_node(*top, Ntype_op::Sub);
    source.set_subnode(driver);
    source.attr(hhds::attrs::name).set(std::format("d{}", c));
    top->get_input_pin("a").connect_sink(source.create_sink_pin("a"));
    for (int p = 0; p < 3; ++p) {
      if (p == c) {
        continue;
      }
      auto reader = gu::create_typed_node(*top, Ntype_op::Sub);
      reader.set_subnode(bank);
      reader.attr(hhds::attrs::name).set(std::format("b{}_{}", c, p));
      source.create_driver_pin(std::format("s{}", p)).connect_sink(reader.create_sink_pin("sel"));
      for (int i = 0; i < 20; ++i) {
        reader.create_driver_pin(std::format("y{}", i)).connect_sink(top->get_output_pin(std::format("y{}", out++)));
      }
    }
  }
  const tmap::Design_fanout_options policy{.timing = false, .color_edges = true};
  const auto before = tmap::check_design_fanout(*top, d.inputs, d.cells, 32, policy);
  EXPECT_EQ(before.over, 3u);
  EXPECT_EQ(before.excess, 24u);
  const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 32, policy);
  EXPECT_EQ(built.over, 0u);
  std::ostringstream audit;
  const auto after = tmap::audit_design_fanout(audit, *top, d.inputs, d.cells, 32, policy);
  EXPECT_TRUE(after.error.empty()) << after.error;
  EXPECT_EQ(after.unresolved, 0u);
  rapidjson::Document report;
  report.Parse(audit.str().c_str());
  ASSERT_FALSE(report.HasParseError());
  size_t selects = 0;
  for (const auto& net : report["nets"].GetArray()) {
    EXPECT_LE(net["loads"].GetUint(), 32u);
    for (const auto& sink : net["sinks"].GetArray()) {
      selects += std::string_view(sink["pin"].GetString()).ends_with(".S");
    }
  }
  EXPECT_EQ(selects, 120u);
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 32, policy).buffers, 0u);
}

TEST(DesignFanout, ANetRepeatedOnManyPortsGetsATreeInTheDriversRegion) {
  // The driver's region repeats the net on 12 output ports, one per reader region of 2 loads: past the cap of 4 the
  // driver would see 12 entry pins. The ports are uses in the driver's region, so the tree goes there.
  Design d;
  const auto region = d.reader("reader", 2);
  constexpr int ports = 12;
  auto dio = d.library.create_io("fan");
  dio->add_input("a", 1);
  for (int i = 0; i < ports; ++i) {
    dio->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
  }
  auto dg = dio->create_graph();
  const auto inv = d.cell(*dg, "INVx1", "g0_INVx1");
  dg->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
  for (int i = 0; i < ports; ++i) {
    inv.create_driver_pin("Y").connect_sink(dg->get_output_pin(std::format("y{}", i)));
  }
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  hhds::Port_id port = 2;
  for (int c = 0; c < ports; ++c) {
    for (int i = 0; i < 2; ++i) {
      io->add_output(std::format("y{}_{}", c, i), port++);
    }
  }
  auto g = io->create_graph();
  auto f = gu::create_typed_node(*g, Ntype_op::Sub);
  f.set_subnode(dio);
  f.attr(hhds::attrs::name).set("f");
  g->get_input_pin("a").connect_sink(f.create_sink_pin("a"));
  for (int c = 0; c < ports; ++c) {
    auto r = gu::create_typed_node(*g, Ntype_op::Sub);
    r.set_subnode(region);
    r.attr(hhds::attrs::name).set(std::format("r{}", c));
    f.create_driver_pin(std::format("y{}", c)).connect_sink(r.create_sink_pin("a"));
    for (int i = 0; i < 2; ++i) {
      r.create_driver_pin(std::format("y{}", i)).connect_sink(g->get_output_pin(std::format("y{}_{}", c, i)));
    }
  }
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.drivers, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 1);  // the entry buffer each reader occurrence shares
  EXPECT_GE(Design::buffers(*dg), 3);
  EXPECT_LE(Design::widest(*dg), 4u);
  // Every port is still driven, through buffers only, from the inverter.
  for (int i = 0; i < ports; ++i) {
    auto from = dg->get_output_pin(std::format("y{}", i)).get_driver_pin();
    for (int steps = 0; from.get_master_node().get_name().starts_with("xf"); ++steps) {
      ASSERT_LT(steps, 8);
      EXPECT_EQ(from.get_master_node().get_name().find("_INV"), std::string_view::npos);
      from = from.get_master_node().get_sink_pin("A").get_driver_pin();
    }
    EXPECT_EQ(from.get_master_node().get_name(), "g0_INVx1") << i;
  }
  // The next pass finds nothing over the cap.
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.drivers, 0u);
  EXPECT_EQ(again.over, 0u);
}

// A region reading one bit of a two-bit input `a` with one inverter.
std::shared_ptr<hhds::GraphIO> bus_reader(Design& d, int bit_index = 0) {
  auto io = d.library.create_io(std::format("bus_reader{}", bit_index));
  io->add_input("a", 1);
  io->set_bits("a", 2);
  io->add_output("y", 2);
  auto g = io->create_graph();
  auto take = gu::create_get_mask(*g, g->get_input_pin("a"), bit_index);
  auto bit = take.create_driver_pin(0);
  gu::set_ubits(bit, 1);
  const auto u = d.cell(*g, "INVx1", "g0_INVx1");
  bit.connect_sink(u.create_sink_pin("A"));
  u.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  return io;
}
// Top outputs y<c> of `copies` bus readers that read `bus`.
void read_bus(hhds::Graph& g, const std::shared_ptr<hhds::GraphIO>& reader, const hhds::Pin_class& bus, int copies) {
  for (int c = 0; c < copies; ++c) {
    auto r = gu::create_typed_node(g, Ntype_op::Sub);
    r.set_subnode(reader);
    r.attr(hhds::attrs::name).set(std::format("r{}", c));
    bus.connect_sink(r.create_sink_pin("a"));
    r.create_driver_pin("y").connect_sink(g.get_output_pin(std::format("y{}", c)));
  }
}
// Each bus reader instance of `g`, by the driver of its input.
std::vector<hhds::Pin_class> reader_inputs(hhds::Graph& g) {
  std::vector<hhds::Pin_class> found;
  for (auto node : g.body().nodes()) {
    if (node.get_name().starts_with("r")) {
      found.push_back(node.get_sink_pin("a").get_driver_pin());
    }
  }
  return found;
}

TEST(DesignFanout, AConcatReadByMoreInstancesThanTheCapIsCopied) {
  // The driver's bit is lane 0 of a two-bit concat (the other lane a top input) that 6 bus readers read: past the cap
  // of 4 the concat is copied, each copy feeding a group of readers within the cap, all reading the same lanes.
  Design d;
  const auto reader = bus_reader(d);
  auto dio = d.library.create_io("driver");
  dio->add_input("a", 1);
  dio->add_output("y", 2);
  auto dg = dio->create_graph();
  const auto inv = d.cell(*dg, "INVx1", "g0_INVx1");
  dg->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
  inv.create_driver_pin("Y").connect_sink(dg->get_output_pin("y"));
  constexpr int copies = 6;
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  io->add_input("b", 2);
  for (int c = 0; c < copies; ++c) {
    io->add_output(std::format("y{}", c), static_cast<hhds::Port_id>(c + 3));
  }
  auto g = io->create_graph();
  auto drv = gu::create_typed_node(*g, Ntype_op::Sub);
  drv.set_subnode(dio);
  drv.attr(hhds::attrs::name).set("d");
  g->get_input_pin("a").connect_sink(drv.create_sink_pin("a"));
  auto cat = gu::create_typed_node(*g, Ntype_op::Concat);
  g->get_input_pin("b").connect_sink(gu::setup_sink_pid(cat, 0));  // the MSB lane
  gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 1));
  drv.create_driver_pin("y").connect_sink(gu::setup_sink_pid(cat, 2));  // the LSB lane: bit 0
  gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 3));
  auto bus = cat.create_driver_pin(0);
  gu::set_ubits(bus, 2);
  read_bus(*g, reader, bus, copies);

  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.splits, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_LE(Design::widest(*g), 4u);
  // Every reader reads a concat of the same two lanes: b, and the driver's bit through buffers only.
  const auto inputs = reader_inputs(*g);
  ASSERT_EQ(inputs.size(), static_cast<size_t>(copies));
  for (const auto& pin : inputs) {
    const auto node = pin.get_master_node();
    ASSERT_EQ(gu::type_op_of(node), Ntype_op::Concat);
    const auto lanes = gu::concat_lanes(node);
    ASSERT_EQ(lanes.size(), 2u);
    EXPECT_EQ(lanes[0].value, g->get_input_pin("b"));
    auto from = lanes[1].value;
    for (int steps = 0; from.get_master_node().get_name().starts_with("xf"); ++steps) {
      ASSERT_LT(steps, 8);
      EXPECT_EQ(from.get_master_node().get_name().find("_INV"), std::string_view::npos);
      from = from.get_master_node().get_sink_pin("A").get_driver_pin();
    }
    EXPECT_EQ(from, drv.get_driver_pin("y"));
  }
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.over, 0u);
  EXPECT_EQ(again.splits, 0u);
}

TEST(DesignFanout, ABusBitPastTheCapIsBufferedPerGroupOfReaders) {
  // A region drives a two-bit bus (two inverters) that 6 bus readers read bit 0 of: past the cap of 4 the bit is taken
  // out of the bus and set back in from a buffer of each group's own.
  Design d;
  const auto reader = bus_reader(d);
  auto dio = d.library.create_io("driver");
  dio->add_input("a", 1);
  dio->add_output("y", 2);
  dio->set_bits("y", 2);
  auto dg = dio->create_graph();
  auto cat = gu::create_typed_node(*dg, Ntype_op::Concat);
  for (int lane = 0; lane < 2; ++lane) {
    const auto inv = d.cell(*dg, "INVx1", std::format("g{}_INVx1", lane));
    dg->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
    inv.create_driver_pin("Y").connect_sink(gu::setup_sink_pid(cat, static_cast<hhds::Port_id>(2 * lane)));
    gu::create_const(*dg, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, static_cast<hhds::Port_id>(2 * lane + 1)));
  }
  auto packed = cat.create_driver_pin(0);
  gu::set_ubits(packed, 2);
  packed.connect_sink(dg->get_output_pin("y"));
  constexpr int copies = 6;
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  for (int c = 0; c < copies; ++c) {
    io->add_output(std::format("y{}", c), static_cast<hhds::Port_id>(c + 2));
  }
  auto g = io->create_graph();
  auto drv = gu::create_typed_node(*g, Ntype_op::Sub);
  drv.set_subnode(dio);
  drv.attr(hhds::attrs::name).set("d");
  g->get_input_pin("a").connect_sink(drv.create_sink_pin("a"));
  const auto bus = drv.create_driver_pin("y");
  read_bus(*g, reader, bus, copies);

  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.bit_splits, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_EQ(Design::buffers(*g), 2);
  EXPECT_LE(Design::widest(*g), 4u);
  // Every reader reads the bus with bit 0 set in from a buffer of the bus's own bit 0.
  const auto inputs = reader_inputs(*g);
  ASSERT_EQ(inputs.size(), static_cast<size_t>(copies));
  for (const auto& pin : inputs) {
    const auto set = pin.get_master_node();
    ASSERT_EQ(gu::type_op_of(set), Ntype_op::Set_mask);
    EXPECT_EQ(set.get_sink_pin(Ntype::get_sink_pid(Ntype_op::Set_mask, "a")).get_driver_pin(), bus);
    const auto buffer = set.get_sink_pin(Ntype::get_sink_pid(Ntype_op::Set_mask, "value")).get_driver_pin().get_master_node();
    ASSERT_TRUE(buffer.get_name().starts_with("xf"));
    EXPECT_EQ(buffer.get_name().find("_INV"), std::string_view::npos);
    const auto take = buffer.get_sink_pin("A").get_driver_pin().get_master_node();
    ASSERT_EQ(gu::type_op_of(take), Ntype_op::Get_mask);
    EXPECT_EQ(take.get_sink_pin(Ntype::get_sink_pid(Ntype_op::Get_mask, "a")).get_driver_pin(), bus);
  }
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.over, 0u);
}

// Where a bit of `pin` comes from, past buffers and the wiring that packs or splits buses.
std::pair<hhds::Pin_class, int> source_of(hhds::Pin_class pin, int bit) {
  for (int steps = 0; steps < 64; ++steps) {
    const auto node = pin.get_master_node();
    const auto from = [&](Ntype_op op, std::string_view name) { return node.get_sink_pin(Ntype::get_sink_pid(op, name)).get_driver_pin(); };
    if (node.get_name().starts_with("xf")) {
      pin = node.get_sink_pin("A").get_driver_pin();
      continue;
    }
    switch (const auto op = gu::type_op_of(node)) {
      case Ntype_op::Get_mask:
        bit += gu::bit_range(node)->first;
        pin = from(op, "a");
        continue;
      case Ntype_op::Set_mask: {
        const auto [lo, hi] = *gu::bit_range(node);
        const bool inside = bit >= lo && bit < hi;
        pin = from(op, inside ? "value" : "a");
        bit -= inside ? lo : 0;
        continue;
      }
      case Ntype_op::Concat: {
        const auto lanes = gu::concat_lanes(node);
        const auto lane = std::ranges::find_if(lanes, [&](const auto& l) { return bit >= l.offset && bit < l.offset + l.width; });
        if (lane == lanes.end()) {
          return {{}, bit};
        }
        pin = lane->value;
        bit -= lane->offset;
        continue;
      }
      default: return {pin, bit};
    }
  }
  return {{}, bit};
}

TEST(DesignFanout, ACopiedConcatCanHaveAnotherBitPastTheCap) {
  // Twelve readers of a concat read a bit that comes alone and one that comes on a bus. The first copies the concat, which moves readers to
  // the copies. The second is then set into what each reader reads by now.
  Design d;
  constexpr int copies = 12;
  auto rio = d.library.create_io("reader");
  rio->add_input("a", 1);
  rio->set_bits("a", 3);
  rio->add_output("y", 2);
  rio->add_output("z", 3);
  auto rg = rio->create_graph();
  for (int i = 0; i < 2; ++i) {
    auto bit = gu::create_get_mask(*rg, rg->get_input_pin("a"), i).create_driver_pin(0);
    gu::set_ubits(bit, 1);
    const auto u = d.cell(*rg, "INVx1", std::format("g{}_INVx1", i));
    bit.connect_sink(u.create_sink_pin("A"));
    u.create_driver_pin("Y").connect_sink(rg->get_output_pin(i ? "z" : "y"));
  }
  const auto source = [&](const char* name, int bits) {
    auto io = d.library.create_io(name);
    io->add_input("a", 1);
    io->add_output("y", 2);
    io->set_bits("y", bits);
    auto g = io->create_graph();
    auto packed = gu::create_typed_node(*g, Ntype_op::Concat);
    for (int lane = 0; lane < bits; ++lane) {
      const auto inv = d.cell(*g, "INVx1", std::format("g{}_INVx1", lane));
      g->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
      if (bits == 1) {
        inv.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
        packed.del_node();
        break;
      }
      inv.create_driver_pin("Y").connect_sink(gu::setup_sink_pid(packed, static_cast<hhds::Port_id>(2 * lane)));
      gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(packed, static_cast<hhds::Port_id>(2 * lane + 1)));
      if (lane + 1 == bits) {
        auto out = packed.create_driver_pin(0);
        gu::set_ubits(out, bits);
        out.connect_sink(g->get_output_pin("y"));
      }
    }
    return io;
  };
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  for (int c = 0; c < copies; ++c) {
    io->add_output(std::format("y{}", c), static_cast<hhds::Port_id>(2 * c + 2));
    io->add_output(std::format("z{}", c), static_cast<hhds::Port_id>(2 * c + 3));
  }
  auto g = io->create_graph();
  const auto instance = [&](const std::shared_ptr<hhds::GraphIO>& module, const std::string& name, const hhds::Pin_class& in) {
    auto node = gu::create_typed_node(*g, Ntype_op::Sub);
    node.set_subnode(module);
    node.attr(hhds::attrs::name).set(name);
    in.connect_sink(node.create_sink_pin("a"));
    return node;
  };
  const auto alone = instance(source("one", 1), "one", g->get_input_pin("a")).create_driver_pin("y");
  const auto pair = instance(source("two", 2), "two", g->get_input_pin("a")).create_driver_pin("y");
  auto cat = gu::create_typed_node(*g, Ntype_op::Concat);
  pair.connect_sink(gu::setup_sink_pid(cat, 0));  // the MSB lane: bits 1 and 2
  gu::create_const(*g, *Dlop::create_integer(2)).connect_sink(gu::setup_sink_pid(cat, 1));
  alone.connect_sink(gu::setup_sink_pid(cat, 2));  // the LSB lane: bit 0
  gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 3));
  auto bus = cat.create_driver_pin(0);
  gu::set_ubits(bus, 3);
  for (int c = 0; c < copies; ++c) {
    const auto r = instance(rio, std::format("r{}", c), bus);
    r.create_driver_pin("y").connect_sink(g->get_output_pin(std::format("y{}", c)));
    r.create_driver_pin("z").connect_sink(g->get_output_pin(std::format("z{}", c)));
  }

  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 2u);
  EXPECT_EQ(stats.splits, 2u);
  EXPECT_EQ(stats.bit_splits, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_LE(Design::widest(*g), 4u);
  const auto inputs = reader_inputs(*g);
  ASSERT_EQ(inputs.size(), static_cast<size_t>(copies));
  for (const auto& pin : inputs) {
    EXPECT_EQ(source_of(pin, 0), std::pair(alone, 0));
    EXPECT_EQ(source_of(pin, 1), std::pair(pair, 0));
    EXPECT_EQ(source_of(pin, 2), std::pair(pair, 1));
  }
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4).over, 0u);
}

TEST(DesignFanout, PrimaryInputTreesCanStayVirtual) {
  Design d;
  d.inputs.virtual_input_buffer = "BUFx1";
  d.inputs.virtual_input_fanout = 4;
  const auto region = d.reader("reader", 3);
  d.top(region, 3, 3, false);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 0u);
  EXPECT_EQ(stats.buffers, 0u);
}

TEST(DesignFanout, PackedAndBalancedPlansReachTheNetlist) {
  // The single branch on a 24-way root drives two pins at 25 loads, seven
  // at 30 and nine at 32. At 32 the balanced tree is appreciably faster.
  // At 30 a 6 fF limit rules out the cheaper topology on electrical grounds.
  for (const auto& [loads, cap, limited, period, expected] : {
           std::tuple{24, 24, false,     1,  0},
           {25, 24, false,     1,  1},
           {30, 24, false,     1,  1},
           {30, 24,  true, 10000,  5},
           {32, 24, false,     1,  6},
           {32, 24, false, 10000,  1},
           {50,  4, false,     1, 16}
  }) {
    SCOPED_TRACE(std::format("loads={} cap={} limited={}", loads, cap, limited));
    Design d;
    if (limited) {
      auto& lib = d.inputs.liberty_text;
      lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(BUFx1)"))) + 1, " max_capacitance : 6; ");
      d.cells = tmap::test::timed_library_of(lib);
    }
    d.inputs.sdc_text = std::format("create_clock -name v -period {}\nset_output_delay -clock v 0 [all_outputs]\n", period);
    const auto graph = d.reader("top", loads)->get_graph();
    d.inputs.virtual_input_buffer = "BUFx1";
    d.inputs.virtual_input_fanout = cap;
    d.inputs.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, cap, 0); };
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, cap, {.realize = true});
    EXPECT_EQ(stats.estimated_buffers, unsigned(expected));
    EXPECT_EQ(stats.buffers, unsigned(expected));
    EXPECT_LE(Design::widest(*graph), unsigned(cap));
    EXPECT_EQ(stats.over, 0u);
    d.inputs.virtual_data_limits = {};
    d.inputs.virtual_input_buffer.clear();
    EXPECT_EQ(timing::fast::Synth_timing(*graph, d.inputs).engine().report().capacitance_violations, 0u);
  }
}

TEST(DesignFanout, SpendSlackOnRemovingBranchesBeforeDownsizing) {
  // Five small cells cost ten area units. The one branch of the packed
  // tree needs a twelve-unit driver to reach the seven remaining pins.
  for (const auto period : {1, 10000}) {
    Design d;
    auto& lib = d.inputs.liberty_text;
    lib.insert(lib.find('{', lib.find("pin(Y)", lib.find("cell(BUFx1)"))) + 1, " max_capacitance : 6; ");
    lib.insert(lib.rfind('}'), tmap::test::timed_cell("BUFx2", 12, 2, {"A"}, {50}, 2, "A"));
    d.cells = tmap::test::timed_library_of(lib);
    d.inputs.sdc_text = std::format("create_clock -name v -period {}\nset_output_delay -clock v 0 [all_outputs]\n", period);
    const auto graph = d.reader("top", 30)->get_graph();
    d.inputs.virtual_input_buffer = "BUFx1";
    d.inputs.virtual_input_strengths = {"BUFx2"};
    d.inputs.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 24, 0); };
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 24, {.realize = true});
    EXPECT_EQ(stats.buffers, period == 1 ? 5u : 1u);
    EXPECT_EQ(stats.estimated_buffers, stats.buffers);
    EXPECT_DOUBLE_EQ(stats.tree_area, period == 1 ? 10. : 12.);
    EXPECT_LE(Design::widest(*graph), 24u);
  }
}

TEST(DesignFanout, RealizedVirtualTreesKeepTheCapInAndAcrossRegions) {
  // Synthesis timed the wide net as a virtual tree. Each reading region then shows the driver one load, and no net
  // of the result is over the cap, for a primary input as for a cell.
  for (const bool driven : {true, false}) {
    for (const float period : {1.f, 100000.f}) {  // failing: the planned tree; relaxed: the fewest cells
      Design d;
      d.inputs.sdc_text = std::format("create_clock -name v -period {}\nset_output_delay -clock v 0 [all_outputs]\n", period);
      d.inputs.virtual_input_buffer = "BUFx1";
      d.inputs.virtual_input_fanout = 4;
      d.inputs.virtual_data_limits
          = [](const auto& bound, const auto&) { return timing::fast::Report_inputs::Data_limits{.caps = std::vector<uint32_t>(bound.netlist->nets(), 4)}; };
      const auto region = d.reader("reader", 7);
      const auto top = d.top(region, 7, 6, driven);
      EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4).buffers, 0u);  // stays virtual
      const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, {.realize = true});
      EXPECT_EQ(stats.nets, 1u);
      EXPECT_EQ(stats.over, 0u);
      EXPECT_GT(stats.estimated_buffers, 0u);
      EXPECT_GT(stats.tree_area, 0);
      size_t entries = 0;
      for ([[maybe_unused]] const auto& edge : region->get_graph()->get_input_pin("a").out_edges()) {
        ++entries;
      }
      EXPECT_EQ(entries, 1u);
      EXPECT_LE(Design::widest(*top), 4u);
      EXPECT_LE(Design::widest(*region->get_graph()), 4u);
      d.inputs.virtual_data_limits = {};
      std::ostringstream audit;
      EXPECT_EQ(tmap::audit_design_fanout(audit, *top, d.inputs, d.cells, 4, {}).over, 0u);
    }
  }
}

TEST(DesignFanout, RealizeKeepsADirectCrossingWithinItsLimits) {
  // An inverter of one color drives four readers of another. The trees are cells already, so only a net over the cap
  // needs one more stage. Without `direct_data` every crossing gets its entry buffer.
  for (const auto& [direct, cap] : {std::pair{true, 4u}, {false, 4u}, {true, 3u}}) {
    SCOPED_TRACE(std::format("direct {} cap {}", direct, cap));
    Design d;
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "INVx1", "g0_INVx1");
    gu::set_color(root, 1);
    graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    const auto out = root.create_driver_pin("Y");
    for (int i = 0; i < 4; ++i) {
      const auto name = std::format("y{}", i);
      io->add_output(name, static_cast<hhds::Port_id>(i + 2));
      const auto sink = d.cell(*graph, "INVx1", std::format("r{}", i));
      gu::set_color(sink, 2);
      out.connect_sink(sink.create_sink_pin("A"));
      sink.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
    }
    const tmap::Design_fanout_options realize{.realize = true, .color_edges = true, .direct_data = direct};
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, cap, realize);
    EXPECT_EQ(stats.buffers > 0, !direct || cap < 4);
    EXPECT_LE(Design::widest(*graph), cap);
    EXPECT_EQ(tmap::check_design_fanout(*graph, d.inputs, d.cells, cap, {.color_edges = true, .direct_data = true}).over, 0u);
  }
}

TEST(DesignFanout, ARegisterKeepsItsPlannedCrossings) {
  // A register with one strength drives two inverters of another color. Such a crossing gets an entry buffer after the cells were sized, as
  // the register cannot grow with its loads. A plan that timed these trees already gave it the stages that pay.
  for (const bool planned : {false, true}) {
    SCOPED_TRACE(planned);
    Design d;
    d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), R"(
      cell(FF) { area : 4; ff(IQ,IQN) { next_state : "D"; clocked_on : "CLK"; }
        pin(CLK) { direction : input; clock : true; }
        pin(D) { direction : input; }
        pin(Q) { direction : output; function : "IQ"; } }
    )");
    d.inputs.sdc_text = "create_clock -name clk -period 1000 [get_ports clk]\n";
    const auto ff = d.library.create_io("FF");
    ff->add_input("CLK", 1);
    ff->add_input("D", 2);
    ff->add_output("Q", 3);
    const auto io = d.library.create_io("top");
    io->add_input("clk", 1);
    io->add_input("a", 2);
    const auto graph = io->create_graph();
    const auto flop = gu::create_typed_node(*graph, Ntype_op::Sub);
    flop.set_subnode(ff);
    flop.attr(hhds::attrs::name).set("state");
    gu::set_color(flop, 1);
    graph->get_input_pin("clk").connect_sink(flop.create_sink_pin("CLK"));
    graph->get_input_pin("a").connect_sink(flop.create_sink_pin("D"));
    for (int i = 0; i < 2; ++i) {
      const auto name = std::format("y{}", i);
      io->add_output(name, static_cast<hhds::Port_id>(i + 3));
      const auto sink = d.cell(*graph, "INVx1", std::format("r{}", i));
      gu::set_color(sink, 2);
      flop.create_driver_pin("Q").connect_sink(sink.create_sink_pin("A"));
      sink.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
    }
    const tmap::Design_fanout_options policy{.timing = false, .color_edges = true, .direct_data = true, .planned_crossings = planned};
    EXPECT_EQ(tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy).error.empty(), planned);
    EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).buffers, planned ? 0u : 1u);
    EXPECT_TRUE(tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy).error.empty());
  }
}

TEST(DesignFanout, ANetAmongFinishedCellsStaysAsItIs) {
  // One inverter drives four loads in another module. That crossing would get a buffer at the entry.
  struct Case {
    timing::fast::Design_part settled;
    uint32_t cap;
    bool buffered;
  };
  for (const auto& [settled, cap, buffered] : {
           Case{{},                                   4, true },
           Case{{.modules = {"driver", "reader"}},    4, false},
           Case{{.modules = {"driver", "reader"}},    3, false}, // finished before this step, whatever its limit is now
           Case{{.modules = {"driver"}},              4, false}, // the other end changed: a crossing within the limit stays direct
           Case{{.modules = {"reader"}},              3, true },
           Case{{.modules = {"driver"}, .cells = {{"reader", {"g0_INVx1", "g1_INVx1", "g2_INVx1", "g3_INVx1"}}}}, 3, false},
           Case{{.modules = {"driver"}, .cells = {{"reader", {"g0_INVx1", "g1_INVx1", "g2_INVx1"}}}},          3, true }
  }) {
    SCOPED_TRACE(std::format("{} modules and cells of {} finished, cap {}", settled.modules.size(), settled.cells.size(), cap));
    Design d;
    const auto region = d.reader("reader", 4);
    d.top(region, 4, 1);
    const auto stats
        = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, cap, {.realize = true, .color_edges = true, .settled = &settled});
    EXPECT_EQ(stats.buffers > 0, buffered);
  }
}

TEST(DesignFanout, RealizeElectricalLoadBelowFanoutLimit) {
  // One port already exceeds the weak inverter's load limit. The timing plan includes a buffer
  // even though the fanout cap would allow the inverter to drive another fifteen sinks.
  for (const bool overloaded : {true, false}) {
    Design d;
    auto& lib = d.inputs.liberty_text;
    const auto output = lib.find("pin(Y)", lib.find("cell(INVx1)"));
    ASSERT_NE(output, std::string::npos);
    lib.insert(lib.find('{', output) + 1, " max_capacitance : 3; ");
    d.inputs.io_load_ff = overloaded ? 8 : 1;
    d.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
    d.inputs.virtual_input_buffer = "BUFx1";
    d.inputs.virtual_input_fanout = 16;
    d.inputs.virtual_data_limits
        = [](const auto& bound, const auto&) { return timing::fast::Report_inputs::Data_limits{.caps = std::vector<uint32_t>(bound.netlist->nets(), 16)}; };
    const auto io = d.reader("top", 1);
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16, {.realize = true, .color_edges = true});
    EXPECT_EQ(stats.estimated_buffers, overloaded ? 1u : 0u);
    EXPECT_EQ(stats.buffers, stats.estimated_buffers);
    EXPECT_EQ(stats.over, 0u);
    EXPECT_EQ(Design::widest(*io->get_graph()), 1u);
  }
}

// An inverter that drives `loads` inverters, one output port each. The first load is followed by `chain` more inverters.
static std::shared_ptr<hhds::Graph> fan_of(Design& d, int loads, int chain) {
  const auto io = d.library.create_io("top");
  io->add_input("a", 1);
  for (int i = 0; i < loads; ++i) {
    io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
  }
  const auto graph = io->create_graph();
  const auto root = d.cell(*graph, "INVx1", "root");
  graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
  for (int i = 0; i < loads; ++i) {
    auto from = root.create_driver_pin("Y");
    for (int c = 0; c <= (i == 0 ? chain : 0); ++c) {
      const auto sink = d.cell(*graph, "INVx1", std::format("r{}_{}", i, c));
      from.connect_sink(sink.create_sink_pin("A"));
      from = sink.create_driver_pin("Y");
    }
    from.connect_sink(graph->get_output_pin(std::format("y{}", i)));
  }
  return graph;
}

TEST(DesignFanout, PlannedBranchesBelowTheCapReachTheNetlist) {
  // Twenty loads are below the cap of 24, but their wires are so long that the plan has several branches. One buffer in front of all
  // the loads is not the tree that the mapping was timed with.
  for (const auto order : {timing::fast::Tree_order::balanced, timing::fast::Tree_order::shield}) {
    SCOPED_TRACE(static_cast<int>(order));
    Design d;
    d.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
    d.inputs.wire.cap_ff_um = .1;
    d.inputs.wire.res_ohm_um = 2000;
    d.inputs.wire.reference_area_um2 = d.inputs.wire.reference_liberty_area = 1;
    const auto graph = fan_of(d, 20, 0);
    const auto direct = timing::fast::Synth_timing(*graph, d.inputs).engine().wns();
    auto in = d.inputs;
    in.virtual_input_buffer = "BUFx1";
    in.virtual_input_fanout = 24;
    in.virtual_order = order;
    in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 24, 0); };
    const auto stats = tmap::bound_design_fanout(d.library, "top", in, d.cells, 24, {.realize = true});
    EXPECT_GE(stats.estimated_buffers, 2u);
    EXPECT_EQ(stats.buffers, stats.estimated_buffers);
    EXPECT_EQ(stats.nets, 0u);  // none was over the cap
    EXPECT_EQ(stats.over, 0u);
    EXPECT_GT(timing::fast::Synth_timing(*graph, d.inputs).engine().wns(), direct);
  }
}

TEST(DesignFanout, TheLoadsThatAPlanKeepsOnTheDriverStayThere) {
  // One load starts a long path. The plan leaves it next to the stage that carries the others, below the cap as above it. With 49
  // loads the others fill their branches: counted with them, it would end up behind the tree.
  for (const int loads : {12, 40, 49}) {
    SCOPED_TRACE(loads);
    Design d;
    d.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
    d.inputs.virtual_input_buffer = "BUFx1";
    d.inputs.virtual_input_fanout = 24;
    d.inputs.virtual_order = timing::fast::Tree_order::shield;
    d.inputs.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 24, 0); };
    const auto graph = fan_of(d, loads, 6);
    size_t kept = 0;
    {
      timing::fast::Synth_timing before(*graph, d.inputs);
      const auto& nl = *before.bound().netlist;
      for (uint32_t pin = 0; pin < nl.pins(); ++pin) {
        kept += !nl.is_driver(pin) && before.engine().virtual_root_sink(pin);
      }
    }
    EXPECT_GE(kept, 1u);
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 24, {.realize = true});
    EXPECT_GE(stats.buffers, 1u);
    EXPECT_EQ(stats.over, 0u);
    std::map<std::string, std::string> driver_of;
    for (auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Sub) {
        driver_of[std::string(node.get_name())] = std::string(node.get_sink_pin("A").get_driver_pin().get_master_node().get_name());
      }
    }
    EXPECT_EQ(driver_of.at("r0_0"), "root");
    size_t direct = 0;
    for (int i = 0; i < loads; ++i) {
      direct += driver_of.at(std::format("r{}_0", i)) == "root";
    }
    EXPECT_EQ(direct, kept);
    EXPECT_EQ(stats.buffers, stats.estimated_buffers);
  }
}

TEST(DesignFanout, ABuiltTreeTakesTheTimeOfItsPlan) {
  // A net of a tree is as long as any other net with its number of loads, not as its share of the loads of the wide net. The loads of
  // that one are all over the color, so a part of them needs more than a part of its metal.
  for (const int chain : {0, 6}) {
    SCOPED_TRACE(chain);
    Design d;
    d.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
    d.inputs.wire.cap_ff_um = .1;
    d.inputs.wire.res_ohm_um = 20;
    d.inputs.wire.reference_area_um2 = d.inputs.wire.reference_liberty_area = 1;
    d.inputs.wire.color = true;
    const auto graph = fan_of(d, 65, chain);
    auto in = d.inputs;
    in.virtual_input_buffer = "BUFx1";
    in.virtual_input_fanout = 8;
    in.virtual_order = timing::fast::Tree_order::shield;
    in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 8, 0); };
    const auto direct = timing::fast::Synth_timing(*graph, d.inputs).engine().wns(), planned = timing::fast::Synth_timing(*graph, in).engine().wns();
    const auto stats = tmap::bound_design_fanout(d.library, "top", in, d.cells, 8, {.realize = true});
    EXPECT_EQ(stats.buffers, stats.estimated_buffers);
    EXPECT_GE(stats.buffers, 8u);
    EXPECT_GT(planned, direct);
    EXPECT_NEAR(timing::fast::Synth_timing(*graph, d.inputs).engine().wns(), planned, .02 * (1 - planned));
  }
}

TEST(DesignFanout, APlanIsBuiltAcrossModules) {
  // The driver is in one module and the loads are in others, few in some and many in one. The timer plans one tree for all of them. A buffer
  // for each module, with as many loads as the cap allows, is another tree. The net can also be one bit of the buses between the modules.
  for (const auto& [late, lanes] : {
           std::pair{false, 1},
           { true, 1},
           {false, 3},
           { true, 3}
  }) {
    SCOPED_TRACE(std::format("late {}, {} lanes", late, lanes));
    Design d;
    d.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
    if (late) {
      d.inputs.sdc_text += "set_output_delay -clock v 300 [get_ports z1_0]\n";  // this load stays on the driver
    }
    d.inputs.wire.cap_ff_um = .1;
    d.inputs.wire.res_ohm_um = 100;
    d.inputs.wire.reference_area_um2 = d.inputs.wire.reference_liberty_area = 1;
    const std::vector<int> sizes{1, 2, 3, 2, 3, 1, 4, 2, 29};
    auto drive = d.library.create_io("drive");
    drive->add_input("a", 1);
    drive->add_output("y", 2);
    drive->set_bits("y", lanes);
    {
      const auto g = drive->create_graph();
      const auto inv = d.cell(*g, "INVx4", "root");
      g->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
      auto y = inv.create_driver_pin("Y");
      if (lanes > 1) {
        const auto cat = gu::create_typed_node(*g, Ntype_op::Concat);
        for (int lane = 0; lane < lanes; ++lane) {
          (lane == 1 ? y : g->get_input_pin("a")).connect_sink(gu::setup_sink_pid(cat, static_cast<hhds::Port_id>(2 * lane)));
          gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, static_cast<hhds::Port_id>(2 * lane + 1)));
        }
        y = cat.create_driver_pin(0);
        gu::set_ubits(y, lanes);
      }
      y.connect_sink(g->get_output_pin("y"));
    }
    auto io = d.library.create_io("top");
    io->add_input("a", 1);
    hhds::Port_id port = 2;
    for (size_t m = 0; m < sizes.size(); ++m) {
      for (int i = 0; i < sizes[m]; ++i) {
        io->add_output(std::format("z{}_{}", m, i), port++);
      }
    }
    const auto graph = io->create_graph();
    auto from = gu::create_typed_node(*graph, Ntype_op::Sub);
    from.set_subnode(drive);
    from.attr(hhds::attrs::name).set("drive");
    graph->get_input_pin("a").connect_sink(from.create_sink_pin("a"));
    const auto net = from.create_driver_pin("y");
    std::vector<hhds::Pin_class> readers;
    for (size_t m = 0; m < sizes.size(); ++m) {
      auto inst = gu::create_typed_node(*graph, Ntype_op::Sub);
      inst.set_subnode(d.reader(std::format("reader{}", m), sizes[m], lanes));
      inst.attr(hhds::attrs::name).set(std::format("r{}", m));
      readers.push_back(inst.create_sink_pin("a"));
      net.connect_sink(readers.back());
      for (int i = 0; i < sizes[m]; ++i) {
        inst.create_driver_pin(std::format("y{}", i)).connect_sink(graph->get_output_pin(std::format("z{}_{}", m, i)));
      }
    }
    auto in = d.inputs;
    in.virtual_input_buffer = "BUFx1";
    in.virtual_input_fanout = 40;
    in.virtual_order = timing::fast::Tree_order::shield;
    in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 40, 0, false); };
    const auto direct = timing::fast::Synth_timing(*graph, d.inputs).engine().wns(), planned = timing::fast::Synth_timing(*graph, in).engine().wns();
    const auto stats = tmap::bound_design_fanout(d.library, "top", in, d.cells, 40, {.realize = true, .color_edges = true, .direct_data = true});
    const auto real = timing::fast::Synth_timing(*graph, d.inputs).engine().wns();
    EXPECT_EQ(stats.as_planned, 1u);
    EXPECT_EQ(stats.not_as_planned, 0u);
    EXPECT_NEAR(stats.buffers, stats.estimated_buffers, 1);  // the loads of a module cannot always fill a stage
    EXPECT_GT(planned, direct);
    EXPECT_NEAR(real, planned, .03 * (1 - planned));
    for (const auto& pin : readers) {
      for (int bit = 0; bit < lanes; ++bit) {
        EXPECT_EQ(source_of(pin.get_driver_pin(), bit), std::pair(net, bit));
      }
    }
  }
}

TEST(DesignFanout, APlanTakesTheStagesThatSuitTheWire) {
  // The cap allows one stage for all the loads, and stages with fewer of them are faster. The plan must be about as fast as the best of
  // the trees that a lower cap would build, and the netlist gets the same one.
  for (const double resistance : {1., 100.}) {
    SCOPED_TRACE(resistance);
    constexpr int loads = 30;
    constexpr uint32_t cap = 40;
    const auto design = [&](Design& d) {
      d.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
      d.inputs.wire.cap_ff_um = .1;
      d.inputs.wire.res_ohm_um = resistance;
      d.inputs.wire.reference_area_um2 = d.inputs.wire.reference_liberty_area = 1;
      d.inputs.wire.color = true;
      return fan_of(d, loads, 0);
    };
    const auto wns = [](const Design& d, hhds::Graph& graph) { return timing::fast::Synth_timing(graph, d.inputs).engine().wns(); };
    float best = -std::numeric_limits<float>::infinity();
    for (const uint32_t width : {2, 3, 4, 5, 6, 8, 10, 15, 40}) {
      Design d;
      const auto graph = design(d);
      tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, width, {.realize = true});
      best = std::max(best, wns(d, *graph));
    }
    Design d;
    const auto graph = design(d);
    auto in = d.inputs;
    in.virtual_input_buffer = "BUFx1";
    in.virtual_input_fanout = cap;
    in.virtual_order = timing::fast::Tree_order::shield;
    in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, cap, 0); };
    const auto planned = timing::fast::Synth_timing(*graph, in).engine().wns();
    const auto stats = tmap::bound_design_fanout(d.library, "top", in, d.cells, cap, {.realize = true});
    EXPECT_GE(planned, best - .02 * (1 - best));
    EXPECT_EQ(stats.buffers, stats.estimated_buffers);
    EXPECT_NEAR(wns(d, *graph), planned, .02 * (1 - planned));
    EXPECT_EQ(stats.nets, 0u);
    EXPECT_LT(Design::widest(*graph), size_t{loads});
  }
}

TEST(DesignFanout, ATreePlannedForASlowWireBelowTheCapIsBuiltForEveryDriver) {
  // The cap allows one net for all readers, but the timer plans buffers that shorten the way to them, and the search is timed with
  // these. The netlist gets them too, whether a port, one bit of a bus or a cell drives the net.
  enum class Driver { port, bit, bits, cell };
  for (const auto kind : {Driver::port, Driver::bit, Driver::bits, Driver::cell}) {
    for (const int readers : {40, 2}) {
      if (readers == 2 && kind == Driver::cell) {
        continue;
      }
      SCOPED_TRACE(std::format("driver {}, {} readers", static_cast<int>(kind), readers));
      Design d;
      d.inputs.sdc_text = "create_clock -name v -period 1\nset_input_delay -clock v 0 [all_inputs]\nset_output_delay -clock v 0 [all_outputs]\n";
      d.inputs.wire.cap_ff_um = .1;
      d.inputs.wire.res_ohm_um = readers == 40 ? 1000 : 40000;
      d.inputs.wire.reference_area_um2 = d.inputs.wire.reference_liberty_area = 1;
      const bool bus = kind == Driver::bit || kind == Driver::bits;
      const auto io = d.library.create_io("top");
      io->add_input("a", 1);
      io->set_bits("a", bus ? 3 : 1);
      const auto graph = io->create_graph();
      const auto input = [&] {
        if (!bus) {
          return graph->get_input_pin("a");
        }
        auto bit = gu::create_get_mask(*graph, graph->get_input_pin("a"), 1).create_driver_pin(0);
        gu::set_ubits(bit, 1);
        return bit;
      };
      auto source = input();
      if (kind == Driver::cell) {
        const auto root = d.cell(*graph, "INVx4", "root");
        source.connect_sink(root.create_sink_pin("A"));
        source = root.create_driver_pin("Y");
      }
      for (int i = 0; i < readers; ++i) {
        const auto name = std::format("y{}", i);
        io->add_output(name, static_cast<hhds::Port_id>(i + 2));
        const auto reader = d.cell(*graph, "INVx1", std::format("r{}", i));
        (kind == Driver::bits && i ? input() : source).connect_sink(reader.create_sink_pin("A"));
        reader.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
      }
      const auto wns = [&] { return timing::fast::Synth_timing(*graph, d.inputs).engine().wns(); };
      const auto direct = wns();
      auto in = d.inputs;
      in.virtual_input_buffer = "BUFx1";
      in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 48, 0); };
      const auto built = tmap::bound_design_fanout(d.library, "top", in, d.cells, 48, {.realize = true, .color_edges = true});
      ASSERT_EQ(built.estimated_buffers, readers == 40 ? 6u : 1u);
      EXPECT_EQ(built.buffers, built.estimated_buffers);
      EXPECT_EQ(built.over, 0u);
      if (readers == 40) {
        ASSERT_GT(built.estimated_wns_ps, direct);
        EXPECT_GT(wns() - direct, .9F * (built.estimated_wns_ps - direct));
        // The timer sees the tree, and has nothing more to plan.
        EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", in, d.cells, 48, {.realize = true, .color_edges = true}).buffers, 0u);
      }
    }
  }
}

TEST(DesignFanout, AWideNetShieldsItsDriverOnlyAboveItsLibertyLimit) {
  // Nine loads under a cap of three leave the inverter with three branch buffers. Its Liberty limit adds a stage
  // only when those three are over it.
  for (const unsigned limit : {4u, 2u}) {
    SCOPED_TRACE(limit);
    Design d;
    auto& lib = d.inputs.liberty_text;
    const auto output = lib.find("pin(Y)", lib.find("cell(INVx1)"));
    ASSERT_NE(output, std::string::npos);
    lib.insert(lib.find('{', output) + 1, std::format(" max_fanout : {}; ", limit));
    d.cells = tmap::test::timed_library_of(lib);
    d.inputs.virtual_input_buffer = "BUFx1";
    d.inputs.virtual_input_fanout = 3;
    d.inputs.virtual_data_limits
        = [](const auto& bound, const auto&) { return timing::fast::Report_inputs::Data_limits{.caps = std::vector<uint32_t>(bound.netlist->nets(), 3)}; };
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    for (int i = 0; i < 9; ++i) {
      io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
    }
    const auto graph = io->create_graph();
    const auto root = d.cell(*graph, "INVx1", "g0_INVx1");
    graph->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    const auto out = root.create_driver_pin("Y");
    for (int i = 0; i < 9; ++i) {
      const auto sink = d.cell(*graph, "INVx1", std::format("r{}", i));
      out.connect_sink(sink.create_sink_pin("A"));
      sink.create_driver_pin("Y").connect_sink(graph->get_output_pin(std::format("y{}", i)));
    }
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 3, {.realize = true, .color_edges = true});
    EXPECT_EQ(stats.over, 0u);
    EXPECT_EQ(stats.buffers, limit < 3 ? 4u : 3u);
    size_t kept = 0;
    for ([[maybe_unused]] const auto& edge : out.out_edges()) {
      ++kept;
    }
    EXPECT_EQ(kept, limit < 3 ? 1u : 3u);
  }
}

TEST(DesignFanout, ANetThroughARegionOfOnlyWiresIsFollowed) {
  // d -> wires -> six readers, and two readers beside it. The region in the middle holds no cell, so the binding has
  // no context for it: its output still stands for six loads.
  Design d;
  auto wires = d.library.create_io("wires");
  wires->add_input("a", 1);
  wires->add_output("y", 2);
  auto inside = wires->create_graph();
  inside->get_input_pin("a").connect_sink(inside->get_output_pin("y"));
  const auto region = d.reader("reader", 1);
  const auto top = d.top(region, 1, 8);
  hhds::Pin_class source;
  std::vector<hhds::Pin_class> readers;
  for (auto node : top->body().nodes()) {
    if (node.get_name() == "d") {
      source = node.get_driver_pin("y");
    } else if (node.get_name().starts_with("r")) {
      readers.push_back(node.get_sink_pin("a"));
    }
  }
  auto through = gu::create_typed_node(*top, Ntype_op::Sub);
  through.set_subnode(wires);
  through.attr(hhds::attrs::name).set("wires");
  source.connect_sink(through.create_sink_pin("a"));
  auto out = through.create_driver_pin("y");
  for (size_t i = 0; i < 6; ++i) {
    readers[i].del_sink(source);
    out.connect_sink(readers[i]);
  }
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4).over, 0u);
  std::ostringstream audit;
  EXPECT_EQ(tmap::audit_design_fanout(audit, *top, d.inputs, d.cells, 4, {}).over, 0u);
}

TEST(DesignFanout, APortOnANetOfTheLogicGetsABuffer) {
  // y: a net that logic reads too, one that only goes to ports, a constant and an input that passes through. z: the first net again.
  Design d;
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  io->add_output("y", 2);
  io->set_bits("y", 4);
  io->add_output("z", 3);
  io->add_output("w", 4);
  auto top = io->create_graph();
  auto first = d.cell(*top, "INVx1", "first"), second = d.cell(*top, "INVx1", "second");
  top->get_input_pin("a").connect_sink(first.create_sink_pin("A"));
  const auto shared = first.create_driver_pin("Y"), alone = second.create_driver_pin("Y");
  shared.connect_sink(second.create_sink_pin("A"));
  shared.connect_sink(top->get_output_pin("z"));
  alone.connect_sink(top->get_output_pin("w"));
  auto bus = gu::create_typed_node(*top, Ntype_op::Concat);
  hhds::Port_id pid = 0;
  for (const auto& bit : {top->get_input_pin("a"), gu::create_const(*top, *Dlop::create_integer(1)), alone, shared}) {
    bit.connect_sink(bus.create_sink_pin(pid++));
    gu::create_const(*top, *Dlop::create_integer(1)).connect_sink(bus.create_sink_pin(pid++));
  }
  auto value = bus.create_driver_pin(0);
  gu::set_ubits(value, 4);
  value.connect_sink(top->get_output_pin("y"));

  // The driver of each port bit, "cell" or "-", and the cell in front of a buffer behind it.
  const auto types = timing::fast::cell_types(d.inputs);
  const auto drivers = [&] {
    const auto bound = timing::fast::bind_hier(*top, *types);
    const auto& nl = *bound.netlist;
    std::map<std::string, std::string> result;
    const auto from = [&](uint32_t pin) {
      const auto net = nl.net_of(pin);
      return net == timing::fast::no_index ? timing::fast::no_index : nl.cell_of(nl.driver_of(net));
    };
    for (const auto& port : nl.ports()) {
      if (!port.input) {
        auto& text = result[port.name];
        auto cell = from(nl.pin(port.cell, 0U));
        for (; cell != timing::fast::no_index && bound.cell_node[cell].is_valid() && bound.name(cell).starts_with("xo_"); cell = from(nl.pin(cell, "A"))) {
          text += "buffer ";
        }
        text += cell == timing::fast::no_index ? "-" : bound.cell_node[cell].is_valid() ? std::string(bound.name(cell)) : "input";
      }
    }
    return result;
  };
  const std::map<std::string, std::string> direct{
      {   "w", "second"},
      {"y[0]",  "first"},
      {"y[1]", "second"},
      {"y[2]",      "-"},
      {"y[3]",  "input"},
      {   "z",  "first"}
  };
  ASSERT_EQ(drivers(), direct);
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4).outputs, 0u);
  EXPECT_EQ(drivers(), direct);
  const tmap::Design_fanout_options policy{.output_buffers = true};
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).outputs, 2u);
  auto buffered = direct;
  buffered["y[0]"] = buffered["z"] = "buffer first";
  EXPECT_EQ(drivers(), buffered);
  // Nothing but the port reads the new nets.
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).outputs, 0u);
  EXPECT_EQ(drivers(), buffered);
}

// The search times such a port with the buffer that it gets when the trees are built: the net of the logic has the input of the buffer for a
// load, and the port is later by the buffer.
TEST(DesignFanout, APortIsTimedWithTheBufferThatItGets) {
  for (const auto& [load, strength] : {
           std::pair{ 2, "BUFx1"},
           {40, "BUFx4"}
  }) {
    SCOPED_TRACE(load);
    Design d;
    auto text = tmap::test::sized_library();
    text.insert(text.rfind('}'), tmap::test::timed_cell("BUFx4", 8, 4, {"A"}, {20}, 1, "A"));
    d.cells = tmap::test::timed_library_of(text);
    d.inputs.liberty_text = text;
    d.inputs.sdc_text = std::format(
        "create_clock -name v -period 1\nset_input_delay 0 -clock v [all_inputs]\nset_output_delay 0 -clock v [all_outputs]\n"
        "set_load {} [get_ports y]\nset_load 1 [get_ports {{z w}}]\n",
        load);
    auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_output("y", 2);
    io->add_output("z", 3);
    io->add_output("w", 4);
    auto top = io->create_graph();
    auto first = d.cell(*top, "INVx1", "first"), second = d.cell(*top, "INVx1", "second");
    top->get_input_pin("a").connect_sink(first.create_sink_pin("A"));
    first.create_driver_pin("Y").connect_sink(second.create_sink_pin("A"));
    first.create_driver_pin("Y").connect_sink(top->get_output_pin("y"));
    second.create_driver_pin("Y").connect_sink(top->get_output_pin("z"));
    second.create_driver_pin("Y").connect_sink(top->get_output_pin("w"));  // nothing but ports: they keep their driver

    auto in = d.inputs;
    in.virtual_input_buffer = "BUFx1";
    in.virtual_input_fanout = 16;
    in.virtual_input_strengths = {"BUFx1", "BUFx4"};
    in.virtual_order = timing::fast::Tree_order::shield;
    in.virtual_data_limits = [&](const auto& bound, const auto& binding) { return tmap::virtual_data_limits(bound, binding, d.cells, 16, 0); };
    const auto times = [&](const timing::fast::Report_inputs& inputs) {
      timing::fast::Synth_timing session(*top, inputs);
      const auto& netlist = *session.bound().netlist;
      std::map<std::string, float> late;
      for (const auto& port : netlist.ports()) {
        const auto* stage = session.output_stage(port.cell);
        EXPECT_EQ(stage != nullptr, inputs.virtual_outputs && port.name == "y") << port.name;
        if (stage) {
          EXPECT_EQ(netlist.types().type(stage->type).name, strength);
          EXPECT_FLOAT_EQ(stage->load_ff, float(load));
        }
        if (!port.input) {
          late[port.name] = session.engine().slack(netlist.first_pin(port.cell));
        }
      }
      return late;
    };
    const auto direct = times(in);
    in.virtual_outputs = true;
    const auto model = times(in);
    EXPECT_NE(model, direct);
    const auto built = tmap::bound_design_fanout(d.library, "top", in, d.cells, 16, {.realize = true, .output_buffers = true});
    EXPECT_EQ(built.outputs, 1u);
    in.virtual_outputs = false;
    const auto netlist = times(in);
    for (const auto& [port, slack] : netlist) {
      EXPECT_FLOAT_EQ(model.at(port), slack) << port;
    }
    in.virtual_outputs = true;
    const timing::fast::Synth_timing after(*top, in);
    const auto& cells = *after.bound().netlist;
    for (const auto& port : cells.ports()) {
      EXPECT_EQ(after.output_stage(port.cell), nullptr) << port.name;  // it has one now
      if (port.name == "y") {
        EXPECT_EQ(cells.types().type(cells.type_of(cells.cell_of(cells.driver_of(cells.net_of(cells.first_pin(port.cell)))))).name, strength);
      }
    }
  }
}

// A stronger buffer has to pay for its area: 20% of the delay for all of it.
TEST(DesignFanout, TheBufferOfAPortIsNoLargerThanItsLoadNeeds) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("BUFx2", 4, 2, {"A"}, {20}, 2, "A") + tmap::test::timed_cell("BUFx4", 8, 4, {"A"}, {20}, 1, "A"));
  timing::fast::Report_inputs inputs;
  inputs.liberty_text = text;
  inputs.time_unit_ps = 1;
  const auto types = timing::fast::cell_types(inputs);
  const std::vector<uint32_t> strengths{types->find("BUFx4"), types->find("BUFx1"), types->find("BUFx2")};
  const auto front = types->find("INVx4");  // 1 ps for each fF
  const auto chosen = [&](float load) {
    const auto stage = timing::fast::output_stage(*types, front, types->find_pin(front, "Y"), strengths, load);
    return stage ? std::string(types->type(stage->type).name) : std::string("none");
  };
  // Behind 10 ps: 20 + 1 + 4 L, 20 + 2 + 2 L and 20 + 4 + L.
  EXPECT_EQ(chosen(1), "BUFx1");   // 35, 34 and 35 ps
  EXPECT_EQ(chosen(5), "BUFx2");   // 51, 42 and 39 ps
  EXPECT_EQ(chosen(20), "BUFx4");  // 111, 72 and 54 ps
  EXPECT_FALSE(timing::fast::output_stage(*types, front, types->find_pin(front, "Y"), {}, 5));
}

TEST(DesignFanout, APortOnAWeakInputThatMissesSetupGetsABuffer) {
  // The input goes to the port y as it is and to z through an inverter. INVx1 in front of it takes 4 ps for each fF: 178 ps to z.
  const std::string weak = "set_driving_cell -lib_cell INVx1 -pin Y [get_ports a]\n";
  const auto buffers = [](int period, const std::string& drive, const tmap::Design_fanout_options& policy, double load = 40, int unit = 1) {
    Design d(unit);
    d.inputs.sdc_text = std::format(
        "create_clock -name v -period {}\nset_input_delay 0 -clock v [all_inputs]\nset_output_delay 0 -clock v [all_outputs]\n"
        "set_load {} [get_ports y]\nset_load 1 [get_ports z]\n{}",
        period, load, drive);
    auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_output("y", 2);
    io->add_output("z", 3);
    auto top = io->create_graph();
    auto first = d.cell(*top, "INVx1", "first");
    top->get_input_pin("a").connect_sink(first.create_sink_pin("A"));
    top->get_input_pin("a").connect_sink(top->get_output_pin("y"));
    first.create_driver_pin("Y").connect_sink(top->get_output_pin("z"));
    const auto added = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).outputs;
    EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).outputs, 0u);  // the input no longer drives the port
    size_t cells = 0;
    for (auto node : top->body().nodes()) {
      cells += node.get_name().starts_with("xo_") ? 1 : 0;
    }
    EXPECT_EQ(cells, added);
    return added;
  };
  EXPECT_EQ(buffers(170, weak, {.weak_inputs = true}), 1u);
  EXPECT_EQ(buffers(200, weak, {.weak_inputs = true}), 0u);  // in time
  EXPECT_EQ(buffers(10, "", {.weak_inputs = true}), 0u);     // late, but nothing slows down in front of the input
  EXPECT_EQ(buffers(170, weak, {}), 0u);
  EXPECT_EQ(buffers(170, weak, {.output_buffers = true}), 0u);  // that is about the nets of cells
  // The buffer's input is 1 fF. What it takes off the port has to be a share of the path, which takes about 32 here.
  for (const int unit : {1, 100}) {
    SCOPED_TRACE(unit);
    EXPECT_EQ(buffers(20, weak, {.weak_inputs = true}, 1.01, unit), 1u);    // .04
    EXPECT_EQ(buffers(20, weak, {.weak_inputs = true}, 1.0005, unit), 0u);  // .002
  }
}

TEST(DesignFanout, PrimaryInputSharesOneBudgetAcrossOccurrences) {
  for (int copies : {3, 4, 5, 9}) {
    Design d;
    const auto region = d.reader("reader", 1);
    const auto top = d.top(region, 1, copies, false);
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
    EXPECT_EQ(stats.inputs, copies > 4 ? 1u : 0u);
    EXPECT_EQ(stats.over, 0u);
    EXPECT_EQ(stats.buffers == 0, copies <= 4);
    EXPECT_LE(Design::widest(*top), 4u);
    const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
    EXPECT_EQ(again.nets, 0u);
    EXPECT_EQ(again.buffers, 0u);
  }
}

TEST(DesignFanout, SharedMacroBusBitCrossesOneBoundaryBelowCap) {
  Design d;
  d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), R"(
    type(bus2) { base_type : array; data_type : bit; bit_width : 2; bit_from : 1; bit_to : 0; downto : true; }
    cell(Bank) { area : 20; memory() { type : ram; address_width : 2; word_width : 1; }
      pin(CLK) { direction : input; clock : true; }
      bus(A) { bus_type : bus2; direction : input; capacitance : 1;
        timing() { related_pin : CLK; timing_type : setup_rising;
          rise_constraint(scalar) { values("50"); } fall_constraint(scalar) { values("50"); } } }
      pin(Q) { direction : output; }
    }
  )");
  auto bank = d.library.create_io("Bank");
  bank->add_input("CLK", 1);
  bank->add_input("A", 2);
  bank->set_bits("A", 2);
  bank->add_output("Q", 3);
  auto top = d.library.create_io("top");
  top->add_input("a", 1);
  top->add_input("b", 2);
  top->add_input("clk", 3);
  auto graph = top->create_graph();
  auto driver = d.cell(*graph, "INVx1", "inv");
  driver.attr(attrs::color).set(1);
  graph->get_input_pin("a").connect_sink(driver.create_sink_pin("A"));
  auto cat = gu::create_typed_node(*graph, Ntype_op::Concat);
  graph->get_input_pin("b").connect_sink(gu::setup_sink_pid(cat, 0));
  gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 1));
  driver.create_driver_pin("Y").connect_sink(gu::setup_sink_pid(cat, 2));
  gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 3));
  auto bus = cat.create_driver_pin(0);
  gu::set_ubits(bus, 2);
  for (int i = 0; i < 3; ++i) {
    auto mem = gu::create_typed_node(*graph, Ntype_op::Sub);
    mem.set_subnode(bank);
    mem.attr(attrs::color).set(2);
    mem.attr(hhds::attrs::name).set(std::format("bank{}", i));
    graph->get_input_pin("clk").connect_sink(mem.create_sink_pin("CLK"));
    bus.connect_sink(mem.create_sink_pin("A"));
  }
  const tmap::Design_fanout_options policy{.timing = false, .color_edges = true};
  const auto before = tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy);
  EXPECT_EQ(before.over, 0u);
  ASSERT_NE(before.error.find("multiple loads"), std::string::npos) << before.error;
  const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy);
  EXPECT_EQ(built.buffers, 1u);
  const auto after = tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy);
  EXPECT_TRUE(after.error.empty()) << after.error;
  EXPECT_EQ(after.unresolved, 0u);
  EXPECT_EQ(cat.get_sink_pin(0).get_driver_pin(), graph->get_input_pin("b"));
  EXPECT_NE(cat.get_sink_pin(2).get_driver_pin(), driver.get_driver_pin("Y"));
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).buffers, 0u);
}

TEST(DesignFanout, AFlatColorSharesOneEntryAcrossItsReadsOfABusBit) {
  // Three loads of another color in the same module read a bit of a bus, each through its own extract. No input port tells
  // that it is one bit.
  Design d;
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  io->add_input("b", 2);
  auto graph = io->create_graph();
  auto source = d.cell(*graph, "INVx1", "source");
  gu::set_color(source, 1);
  graph->get_input_pin("a").connect_sink(source.create_sink_pin("A"));
  auto cat = gu::create_typed_node(*graph, Ntype_op::Concat);
  graph->get_input_pin("b").connect_sink(gu::setup_sink_pid(cat, 0));
  gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 1));
  source.create_driver_pin("Y").connect_sink(gu::setup_sink_pid(cat, 2));
  gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 3));
  auto bus = cat.create_driver_pin(0);
  gu::set_ubits(bus, 2);
  std::vector<hhds::Pin_class> loads;
  for (int i = 0; i < 3; ++i) {
    const auto name = std::format("y{}", i);
    io->add_output(name, static_cast<hhds::Port_id>(i + 3));
    auto bit = gu::create_get_mask(*graph, bus, 0).create_driver_pin(0);
    gu::set_ubits(bit, 1);
    auto load = d.cell(*graph, "INVx1", std::format("load{}", i));
    gu::set_color(load, 2);
    loads.push_back(load.create_sink_pin("A"));
    bit.connect_sink(loads.back());
    load.create_driver_pin("Y").connect_sink(graph->get_output_pin(name));
  }
  const tmap::Design_fanout_options policy{.timing = false, .color_edges = true};
  const auto before = tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy);
  ASSERT_NE(before.error.find("multiple loads"), std::string::npos) << before.error;
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).buffers, 1u);
  const auto after = tmap::check_design_fanout(*graph, d.inputs, d.cells, 4, policy);
  EXPECT_TRUE(after.error.empty()) << after.error;
  EXPECT_EQ(after.unresolved, 0u);
  const auto entry = loads.front().get_driver_pin();
  for (const auto& load : loads) {
    EXPECT_EQ(load.get_driver_pin(), entry);
  }
  EXPECT_EQ(gu::node_color_of(entry.get_master_node()), 2);  // the buffer belongs to the color it feeds
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).buffers, 0u);
}

TEST(DesignFanout, ABitThatComesBackThroughAPortIsAnotherInput) {
  // The module of a driver reads its bit in another color: beside the driver, and through two of its own ports that the
  // parent connects to its output. One load on each needs no buffer. A second load on any of them needs one, there.
  for (const int repeated : {-1, 0, 1, 2}) {
    SCOPED_TRACE(repeated);
    Design d;
    auto io = d.library.create_io("region");
    io->add_input("a", 1);
    io->add_input("back", 2);
    io->add_input("again", 3);
    io->add_output("q", 4);
    auto top_io = d.library.create_io("top");
    top_io->add_input("a", 1);
    std::vector<int> reads{0, 1, 2};
    if (repeated >= 0) {
      reads.push_back(repeated);
    }
    for (size_t i = 0; i < reads.size(); ++i) {
      io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 5));
      top_io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
    }
    auto graph = io->create_graph();
    gu::set_color(graph->get_input_node(), 2);
    auto source = d.cell(*graph, "INVx1", "source");
    gu::set_color(source, 1);
    graph->get_input_pin("a").connect_sink(source.create_sink_pin("A"));
    const auto bit = source.create_driver_pin("Y");
    bit.connect_sink(graph->get_output_pin("q"));
    const std::array inputs{bit, graph->get_input_pin("back"), graph->get_input_pin("again")};
    std::vector<hhds::Pin_class> loads;
    for (size_t i = 0; i < reads.size(); ++i) {
      auto load = d.cell(*graph, "INVx1", std::format("load{}", i));
      gu::set_color(load, 2);
      loads.push_back(load.create_sink_pin("A"));
      inputs[reads[i]].connect_sink(loads.back());
      load.create_driver_pin("Y").connect_sink(graph->get_output_pin(std::format("y{}", i)));
    }
    auto top = top_io->create_graph();
    auto region = gu::create_typed_node(*top, Ntype_op::Sub);
    region.set_subnode(io);
    region.attr(hhds::attrs::name).set("r");
    top->get_input_pin("a").connect_sink(region.create_sink_pin("a"));
    for (const auto* port : {"back", "again"}) {
      region.create_driver_pin("q").connect_sink(region.create_sink_pin(port));
    }
    for (size_t i = 0; i < reads.size(); ++i) {
      const auto name = std::format("y{}", i);
      region.create_driver_pin(name).connect_sink(top->get_output_pin(name));
    }
    const tmap::Design_fanout_options policy{.timing = false, .color_edges = true};
    const auto before = tmap::check_design_fanout(*top, d.inputs, d.cells, 8, policy);
    EXPECT_EQ(before.error.contains("multiple loads"), repeated >= 0) << before.error;
    EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 8, policy).buffers, repeated < 0 ? 0u : 1u);
    const auto after = tmap::check_design_fanout(*top, d.inputs, d.cells, 8, policy);
    EXPECT_TRUE(after.error.empty()) << after.error;
    EXPECT_EQ(after.unresolved, 0u);
    for (size_t i = 0; i < 3; ++i) {
      const auto from = loads[i].get_driver_pin();
      if (static_cast<int>(i) == repeated) {
        EXPECT_EQ(from, loads.back().get_driver_pin());
        EXPECT_NE(from, inputs[i]);
      } else {
        EXPECT_EQ(from, inputs[i]);
      }
    }
  }
}

TEST(DesignFanout, RepeatedFlopBitCountsAllPhysicalReadersByColor) {
  // Four groups of 25 readers give one scalar flop 100 loads at cap 12. The eight-bit case
  // repeats Q through a bus to four consumers and checks a 3+1 color split.
  for (const int lanes : {1, 8, 25}) {
    const uint32_t cap = lanes == 25 ? 12 : 4;
    for (const bool crossing : {false, true}) {
      Design d;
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
      io->add_input("d", 2);
      for (int i = 0; i < 4 * lanes; ++i) {
        io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(3 + i));
      }
      auto graph = io->create_graph();
      auto flop = gu::create_typed_node(*graph, Ntype_op::Sub);
      flop.set_subnode(ff);
      flop.attr(hhds::attrs::name).set("state");
      flop.attr(attrs::color).set(1);
      graph->get_input_pin("clk").connect_sink(flop.create_sink_pin("CLK"));
      graph->get_input_pin("d").connect_sink(flop.create_sink_pin("D"));
      auto q = flop.create_driver_pin("Q");
      gu::set_ubits(q, 1);
      auto bus = q;
      if (lanes == 8) {
        auto cat = gu::create_typed_node(*graph, Ntype_op::Concat);
        for (int i = 0; i < lanes; ++i) {
          q.connect_sink(gu::setup_sink_pid(cat, static_cast<hhds::Port_id>(2 * i)));
          gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, static_cast<hhds::Port_id>(2 * i + 1)));
        }
        bus = cat.create_driver_pin(0);
        gu::set_ubits(bus, lanes);
      }
      for (int i = 0; i < 4 * lanes; ++i) {
        auto input = bus;
        if (lanes == 8) {
          auto take = gu::create_get_mask(*graph, bus, i % lanes);
          input = take.create_driver_pin(0);
          gu::set_ubits(input, 1);
        }
        auto cell = d.cell(*graph, "INVx1", std::format("r{}", i));
        cell.attr(attrs::color).set(crossing && i >= 3 * lanes ? 2 : 1);
        input.connect_sink(cell.create_sink_pin("A"));
        cell.create_driver_pin("Y").connect_sink(graph->get_output_pin(std::format("y{}", i)));
      }
      std::ostringstream before, after;
      const auto audit = tmap::audit_design_fanout(before, *graph, d.inputs, d.cells, cap, {.timing = false});
      EXPECT_EQ(audit.excess, 4u * lanes - cap);
      EXPECT_EQ(audit.unresolved, 0u);
      rapidjson::Document report;
      report.Parse(before.str().c_str());
      ASSERT_FALSE(report.HasParseError()) << before.str();
      int readers[3] = {};
      for (const auto& net : report["nets"].GetArray()) {
        if (std::string_view(net["driver"].GetString()) == "state.Q") {
          for (const auto& sink : net["sinks"].GetArray()) {
            ++readers[sink["color"].GetInt()];
          }
        }
      }
      EXPECT_EQ(readers[1], (crossing ? 3 : 4) * lanes);
      EXPECT_EQ(readers[2], crossing ? lanes : 0);
      const auto trees = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, cap, {.timing = false});
      EXPECT_EQ(trees.nets, lanes > 1 ? 1u : 0u);
      if (lanes == 25) {
        EXPECT_GE(trees.buffers, 8u);  // Each buffer adds at most 11 slots.
      }
      const auto result = tmap::audit_design_fanout(after, *graph, d.inputs, d.cells, cap, {.timing = false});
      EXPECT_EQ(result.over, 0u) << after.str();
      EXPECT_EQ(result.unresolved, 0u);
    }
  }
}

TEST(DesignFanout, FlipFlopOutputsHaveSeparateBudgetsAndKeepTheirPhase) {
  // Same state, two physical drivers. Each side independently exercises cap-1, cap and cap+1.
  for (int q_loads : {3, 4, 5}) {
    SCOPED_TRACE(q_loads);
    Design d;
    d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), R"(
      cell(FF2) { area : 4; ff(IQ,IQN) { next_state : "D"; clocked_on : "CLK"; }
        pin(CLK) { direction : input; clock : true; }
        pin(D) { direction : input; }
        pin(Q) { direction : output; function : "IQ"; }
        pin(QN) { direction : output; function : "IQN"; } }
    )");
    auto ff = d.library.create_io("FF2");
    ff->add_input("CLK", 1);
    ff->add_input("D", 2);
    ff->add_output("Q", 3);
    ff->add_output("QN", 4);
    auto io = d.library.create_io("top");
    io->add_input("clk", 1);
    io->add_input("d", 2);
    for (int i = 0; i < 8; ++i) {
      io->add_output(std::format("y{}", i), i + 3);
    }
    auto graph = io->create_graph();
    auto flop = gu::create_typed_node(*graph, Ntype_op::Sub);
    flop.set_subnode(ff);
    flop.attr(hhds::attrs::name).set("state");
    graph->get_input_pin("clk").connect_sink(flop.create_sink_pin("CLK"));
    graph->get_input_pin("d").connect_sink(flop.create_sink_pin("D"));
    const auto q = flop.create_driver_pin("Q"), qn = flop.create_driver_pin("QN");
    gu::set_ubits(q, 1);
    gu::set_ubits(qn, 1);
    for (int i = 0; i < 8; ++i) {
      auto reader = d.cell(*graph, "INVx1", std::format("r{}", i));
      (i < q_loads ? q : qn).connect_sink(reader.create_sink_pin("A"));
      reader.create_driver_pin("Y").connect_sink(graph->get_output_pin(std::format("y{}", i)));
    }
    std::ostringstream before, after;
    const auto audit = tmap::audit_design_fanout(before, *graph, d.inputs, d.cells, 4, {.timing = false});
    EXPECT_EQ(audit.excess, q_loads == 4 ? 0u : 1u) << before.str();
    EXPECT_EQ(audit.unresolved, 0u);
    const auto trees = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, {.timing = false});
    EXPECT_EQ(trees.nets, q_loads == 4 ? 0u : 1u);
    EXPECT_LE(q.out_edges().size(), 4u);
    EXPECT_LE(qn.out_edges().size(), 4u);
    const auto repaired = tmap::audit_design_fanout(after, *graph, d.inputs, d.cells, 4, {.timing = false});
    EXPECT_EQ(repaired.over, 0u) << after.str();
    EXPECT_EQ(repaired.unresolved, 0u);
    for (int i = 0; i < 8; ++i) {
      const auto reader = graph->get_output_pin(std::format("y{}", i)).get_driver_pin().get_master_node();
      auto from = reader.get_sink_pin("A").get_driver_pin();
      bool inverted = false;
      for (int depth = 0; from.get_master_node() != flop; ++depth) {
        ASSERT_LT(depth, 8);
        const auto via = from.get_master_node();
        const auto type = via.get_subnode_io()->get_name();
        ASSERT_TRUE(type.starts_with("INV") || type.starts_with("BUF")) << type;
        inverted ^= type.starts_with("INV");
        from = via.get_sink_pin("A").get_driver_pin();
      }
      EXPECT_EQ(inverted ^ (from == qn), i >= q_loads) << i;
    }
  }
}

TEST(DesignFanout, ClockBufferDrivesFiveColorsThroughAWiderOutput) {
  const std::map<int, int> readers{
      {1,  1},
      {2,  6},
      {3, 14},
      {4,  5},
      {5,  2}
  };
  for (const auto& [clock, timed] : {
           std::pair{false, false},
           {false,  true},
           { true, false}
  }) {
    SCOPED_TRACE(std::format("clock={} timed={}", clock, timed));
    Design d;
    // The only identity cell has a clock name even when it carries data.
    auto& lib = d.inputs.liberty_text;
    lib.replace(lib.find("BUFx1"), 5, "CLKBUFx1");
    d.cells = tmap::test::timed_library_of(lib);
    auto driver = d.library.create_io("driver");
    driver->add_input("a", 1);
    driver->add_output("y", 2);
    driver->set_bits("y", 2);
    driver->set_unsign("y", true);
    auto body = driver->create_graph();
    auto stage = d.cell(*body, "CLKBUFx1", "branch");
    body->get_input_pin("a").connect_sink(stage.create_sink_pin("A"));
    auto q = stage.create_driver_pin("Y");
    gu::set_ubits(q, 1);
    q.connect_sink(body->get_output_pin("y"));

    auto io = d.library.create_io("top");
    io->add_input("a", 1);
    for (int i = 0; i < 28; ++i) {
      io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
    }
    auto top = io->create_graph();
    auto inst = gu::create_typed_node(*top, Ntype_op::Sub);
    inst.set_subnode(driver);
    inst.attr(hhds::attrs::name).set("d");
    auto source = top->get_input_pin("a");
    if (clock) {
      gu::add_signal_roles(source, attrs::signal_clock);
    }
    source.connect_sink(inst.create_sink_pin("a"));
    auto bus = inst.create_driver_pin("y");
    gu::set_ubits(bus, 2);
    int index = 0;
    for (const auto& [color, loads] : readers) {
      for (int i = 0; i < loads; ++i, ++index) {
        auto bit = gu::create_get_mask(*top, bus, 0).create_driver_pin(0);
        gu::set_ubits(bit, 1);
        auto cell = d.cell(*top, "INVx1", std::format("r{}", index));
        gu::set_color(cell, color);
        bit.connect_sink(cell.create_sink_pin("A"));
        cell.create_driver_pin("Y").connect_sink(top->get_output_pin(std::format("y{}", index)));
      }
    }
    const tmap::Design_fanout_options policy{.timing = timed, .realize = timed, .clock_max = 12, .color_edges = true};
    const auto before = tmap::check_design_fanout(*top, d.inputs, d.cells, 24, policy);
    ASSERT_EQ(before.over, 1u) << before.error;
    ASSERT_EQ(before.excess, clock ? 16u : 4u) << before.error;
    ASSERT_TRUE(before.error.starts_with(clock ? "clock driver" : "data driver")) << before.error;
    const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 24, policy);
    EXPECT_EQ(built.over, 0u);
    EXPECT_EQ(built.bit_splits, 1u);
    std::ostringstream out;
    const auto after = tmap::audit_design_fanout(out, *top, d.inputs, d.cells, 24, policy);
    EXPECT_EQ(after.unresolved, 0u);
    EXPECT_TRUE(after.error.empty()) << after.error;
    EXPECT_EQ(after.over, 0u);
    rapidjson::Document report;
    report.Parse(out.str().c_str());
    ASSERT_FALSE(report.HasParseError());
    EXPECT_EQ(report["undriven"].GetUint(), 0u);
    EXPECT_EQ(report["multiple_driver"].GetUint(), 0u);
    std::map<int, int> connected;
    for (const auto& net : report["nets"].GetArray()) {
      if (std::string_view(net["type"].GetString()) != "CLKBUFx1") {
        continue;
      }
      EXPECT_STREQ(net["role"].GetString(), clock ? "clock" : "data");
      EXPECT_EQ(net["limit"].GetUint(), clock ? 12u : 24u);
      for (const auto& sink : net["sinks"].GetArray()) {
        if (std::string_view(sink["pin"].GetString()).starts_with("r")) {
          ++connected[sink["color"].GetInt()];
        }
      }
    }
    EXPECT_EQ(connected, readers);
    EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 24, policy).buffers, 0u);
  }
}

TEST(DesignFanout, OverloadedBroadcastStageUsesSharedReceiverEntries) {
  Design d;
  const auto reader = d.reader("reader", 3);
  const auto top = d.top(reader, 3, 2, false);
  const auto source = top->get_input_pin("a");
  std::vector<hhds::Pin_class> sinks;
  for (const auto& edge : source.out_edges()) {
    sinks.push_back(edge.sink);
  }
  auto branch = d.cell(*top, "BUFx1", "branch");
  source.connect_sink(branch.create_sink_pin("A"));
  auto out = branch.create_driver_pin("Y");
  gu::set_ubits(out, 1);
  for (auto sink : sinks) {
    sink.del_sink(source);
    out.connect_sink(sink);
  }
  const tmap::Design_fanout_options policy{.timing = false, .color_edges = true};
  EXPECT_EQ(tmap::check_design_fanout(*top, d.inputs, d.cells, 4, policy).excess, 2u);
  const auto repaired = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy);
  EXPECT_EQ(repaired.entries, 1u);
  EXPECT_EQ(Design::buffers(*reader->get_graph()), 1);
  EXPECT_EQ(tmap::check_design_fanout(*top, d.inputs, d.cells, 4, policy).over, 0u);
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).buffers, 0u);
}

TEST(DesignFanout, SignExtensionDistributesItsRepeatedBitAcrossBranches) {
  Design d;
  constexpr int width = 26;
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  for (int i = 0; i < width; ++i) {
    io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
  }
  auto g = io->create_graph();
  auto root = d.cell(*g, "BUFx1", "source");
  g->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
  auto q = root.create_driver_pin("Y");
  gu::set_ubits(q, 1);
  auto ext = gu::create_typed_node(*g, Ntype_op::Sext);
  q.connect_sink(gu::setup_sink_by_name(ext, "a"));
  gu::create_const(*g, *Dlop::create_integer(0)).connect_sink(gu::setup_sink_by_name(ext, "b"));
  auto word = ext.create_driver_pin(0);
  gu::set_sbits(word, width);
  for (int i = 0; i < width; ++i) {
    auto take = gu::create_get_mask(*g, word, i).create_driver_pin(0);
    gu::set_ubits(take, 1);
    auto cell = d.cell(*g, "INVx1", std::format("r{}", i));
    take.connect_sink(cell.create_sink_pin("A"));
    cell.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
  }
  const tmap::Design_fanout_options policy{.timing = false, .color_edges = true};
  EXPECT_EQ(tmap::check_design_fanout(*g, d.inputs, d.cells, 4, policy).excess, width - 4);
  const auto trees = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy);
  EXPECT_EQ(trees.over, 0u);
  const auto audit = tmap::check_design_fanout(*g, d.inputs, d.cells, 4, policy);
  EXPECT_EQ(audit.unresolved, 0u);
  EXPECT_EQ(audit.over, 0u) << audit.error;
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, policy).buffers, 0u);
}

TEST(DesignFanout, CountShiftedReadersAlongsideDirectLoads) {
  for (const auto op : {Ntype_op::SHL, Ntype_op::SRA, Ntype_op::Sext}) {
    Design d;
    auto io = d.library.create_io("top");
    io->add_input("a", 1);
    for (int i = 0; i < 5; ++i) {
      io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
    }
    auto g = io->create_graph();
    auto root = d.cell(*g, "BUFx1", "source");
    g->get_input_pin("a").connect_sink(root.create_sink_pin("A"));
    auto q = root.create_driver_pin("Y");
    gu::set_ubits(q, 1);
    auto cat = gu::create_typed_node(*g, Ntype_op::Concat);
    q.connect_sink(gu::setup_sink_pid(cat, 0));
    gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 1));
    gu::create_const(*g, *Dlop::create_integer(0)).connect_sink(gu::setup_sink_pid(cat, 2));
    gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 3));
    auto bus = cat.create_driver_pin(0);
    gu::set_ubits(bus, 2);
    auto shift = gu::create_typed_node(*g, op);
    bus.connect_sink(gu::setup_sink_pid(shift, Ntype::get_sink_pid(op, "a")));
    gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(shift, Ntype::get_sink_pid(op, "b")));
    auto word = shift.create_driver_pin(0);
    gu::set_ubits(word, op == Ntype_op::SRA ? 1 : 3);
    for (int i = 0; i < 5; ++i) {
      auto in = q;
      if (i >= 3) {
        const int bit = op == Ntype_op::SRA ? 0 : op == Ntype_op::Sext ? i - 2 : 2;
        in = gu::create_get_mask(*g, word, bit).create_driver_pin(0);
        gu::set_ubits(in, 1);
      }
      auto cell = d.cell(*g, "INVx1", std::format("r{}", i));
      in.connect_sink(cell.create_sink_pin("A"));
      cell.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
    }
    std::ostringstream before, after;
    EXPECT_EQ(tmap::audit_design_fanout(before, *g, d.inputs, d.cells, 4, {.timing = false}).excess, 1u);
    const auto trees = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, {.timing = false});
    EXPECT_EQ(trees.over, 0u);
    EXPECT_EQ(tmap::audit_design_fanout(after, *g, d.inputs, d.cells, 4, {.timing = false}).over, 0u);
  }
}

TEST(DesignFanout, DriverOwnsColorCeilingAcrossFiveReaders) {
  for (const bool driver : {false, true}) {
    Design d;
    const auto region = d.reader("reader", 1);
    d.top(region, 1, 5);
    auto owner = d.library.find_io(driver ? "driver" : "reader")->get_graph();
    owner->get_input_node().attr(attrs::synth_policy).set(R"({"fanout.max":{"value":3,"rank":3}})");
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 8, {.timing = false});
    EXPECT_EQ(stats.nets, driver ? 1u : 0u);
    EXPECT_EQ(stats.buffers > 0, driver);
    EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 8, {.timing = false}).nets, 0u);
  }
}

TEST(DesignFanout, PrimaryInputCanUseOneSharedDefinitionEntry) {
  Design d;
  const auto region = d.reader("reader", 3);
  d.top(region, 3, 3, false);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.inputs, 1u);
  EXPECT_EQ(stats.entries, 1u);
  EXPECT_EQ(stats.buffers, 1u);
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4).nets, 0u);
}

TEST(DesignFanout, ResetRoleCrossesRegionsAndInversionEvenWithoutTiming) {
  for (const bool timed : {true, false}) {
    for (const uint32_t data_max : {0u, 8u}) {
      Design d;
      const auto region = d.reader("reader", 1);
      const auto top = d.top(region, 1, 7);
      // A synchronous reset can end at ordinary logic. Its role may be attached on the other side of an inverter.
      gu::add_signal_roles(top->get_input_pin("a"), attrs::signal_reset);
      if (!timed) {
        d.inputs.sdc_text = "not a timing constraint";
      }
      const tmap::Design_fanout_options policy{.reset_max = 3, .timing = timed};
      const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, data_max, policy);
      EXPECT_EQ(stats.resets, 1u);
      EXPECT_EQ(stats.inputs, 0u);
      EXPECT_EQ(stats.over, 0u);
      EXPECT_GT(stats.buffers, 0u);
      EXPECT_LE(Design::widest(*top), 3u);
      EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, data_max, policy).nets, 0u);
    }
  }
}

TEST(DesignFanout, SeparatePrimaryClockAndDataTrees) {
  for (bool defer_data : {false, true}) {
    Design d;
    // The data buffer has less area and delay, and exactly the same pin names.
    auto& lib = d.inputs.liberty_text;
    lib.insert(lib.rfind('}'), tmap::test::timed_cell("tree_CLKBUF_2", 8, 1, {"A"}, {30}, 6, "A"));
    d.cells = tmap::test::timed_library_of(lib);
    const auto io = d.library.create_io("top");
    io->add_input("a", 1);
    io->add_input("clk", 2);
    for (int i = 0; i < 16; ++i) {
      io->add_output(std::format("y{}", i), i + 3);
    }
    const auto top = io->create_graph();
    const auto clk = top->get_input_pin("clk"), data = top->get_input_pin("a");
    gu::add_signal_roles(clk, attrs::signal_clock);
    for (int i = 0; i < 16; ++i) {
      auto read = d.cell(*top, "NAND2x1", std::format("r{}", i));
      clk.connect_sink(read.create_sink_pin("A"));
      data.connect_sink(read.create_sink_pin("B"));
      read.create_driver_pin("Y").connect_sink(top->get_output_pin(std::format("y{}", i)));
    }
    const tmap::Design_fanout_options policy{.timing = false, .clock_max = 3, .virtual_all = defer_data};
    const auto built = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 3, policy);
    EXPECT_GT(built.buffers, 3u);
    EXPECT_LE(clk.out_edges().size(), 3u);
    EXPECT_EQ(data.out_edges().size() == 16, defer_data);
    for (auto node : top->body().nodes()) {
      if (node.get_name().starts_with("xf")) {
        const bool on_clock = gu::signal_roles_of(node.get_driver_pin("Y")) & attrs::signal_clock;
        EXPECT_EQ(node.get_subnode_io()->get_name(), on_clock ? "tree_CLKBUF_2" : "BUFx1");
      }
    }
  }
}

TEST(DesignFanout, GatedClockAcrossRegionsLeavesThePrimaryClockWhole) {
  // The reader definition is instantiated on the gated clock and on the primary clock. With two flops per reader an
  // entry buffer inside it would put a cell on the primary clock too: the gated tree has to stay in the top.
  for (const unsigned flops : {1u, 2u}) {
    for (const unsigned count : {7u, 8u, 9u, 65u}) {
      SCOPED_TRACE(std::format("{} flops x {} readers", flops, count));
      Design d;
      d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), tmap::test::timed_cell("tree_CLKBUF_2", 8, 1, {"A"}, {30}, 6, "A"));
      d.cells = tmap::test::timed_library_of(d.inputs.liberty_text);
      d.inputs.liberty_text.insert(d.inputs.liberty_text.rfind('}'), R"(
        cell(ICG) { area : 2; clock_gating_integrated_cell : latch_posedge;
          latch(IQ, IQN) { enable : "!CK"; data_in : "EN"; }
          pin(CK) { direction : input; clock_gate_clock_pin : true; }
          pin(EN) { direction : input; clock_gate_enable_pin : true; }
          pin(GCK) { direction : output; clock_gate_out_pin : true; function : "CK & IQ"; } }
        cell(FF) { area : 4; ff(IQ,IQN) { next_state : "D"; clocked_on : "CLK"; }
          pin(CLK) { direction : input; clock : true; }
          pin(D) { direction : input; }
          pin(Q) { direction : output; function : "IQ"; } }
      )");
      auto icg = d.library.create_io("ICG");
      icg->add_input("CK", 1);
      icg->add_input("EN", 2);
      icg->add_output("GCK", 3);
      auto ff = d.library.create_io("FF");
      ff->add_input("CLK", 1);
      ff->add_input("D", 2);
      ff->add_output("Q", 3);
      auto reader = d.library.create_io("reader");
      reader->add_input("clk", 1);
      for (unsigned f = 0; f < flops; ++f) {
        reader->add_output(std::format("q{}", f), static_cast<hhds::Port_id>(f + 2));
      }
      auto leaf = reader->create_graph();
      for (unsigned f = 0; f < flops; ++f) {
        auto state = gu::create_typed_node(*leaf, Ntype_op::Sub);
        state.set_subnode(ff);
        state.attr(hhds::attrs::name).set(std::format("s{}", f));
        leaf->get_input_pin("clk").connect_sink(state.create_sink_pin("CLK"));
        gu::create_const(*leaf, *Dlop::create_integer(0)).connect_sink(state.create_sink_pin("D"));
        auto q = state.create_driver_pin("Q");
        gu::set_ubits(q, 1);
        q.connect_sink(leaf->get_output_pin(std::format("q{}", f)));
      }

      auto io = d.library.create_io("top");
      io->add_input("clk", 1);
      io->add_input("en", 2);
      hhds::Port_id port = 3;
      for (unsigned i = 0; i < 2 * count; ++i) {
        for (unsigned f = 0; f < flops; ++f) {
          io->add_output(std::format("y{}_{}", i, f), port++);
        }
      }
      auto top = io->create_graph();
      auto gate = gu::create_typed_node(*top, Ntype_op::Sub);
      gate.set_subnode(icg);
      gate.attr(hhds::attrs::name).set("gate");
      auto primary = top->get_input_pin("clk");
      primary.connect_sink(gate.create_sink_pin("CK"));
      top->get_input_pin("en").connect_sink(gate.create_sink_pin("EN"));
      auto gated = gate.create_driver_pin("GCK");
      gu::set_ubits(gated, 1);
      for (unsigned i = 0; i < 2 * count; ++i) {
        auto r = gu::create_typed_node(*top, Ntype_op::Sub);
        r.set_subnode(reader);
        r.attr(hhds::attrs::name).set(std::format("r{}", i));
        (i < count ? gated : primary).connect_sink(r.create_sink_pin("clk"));
        for (unsigned f = 0; f < flops; ++f) {
          auto output = r.create_driver_pin(std::format("q{}", f));
          gu::set_ubits(output, 1);
          output.connect_sink(top->get_output_pin(std::format("y{}_{}", i, f)));
        }
      }
      const tmap::Design_fanout_options policy{.icg_fanout = 8, .timing = false};
      EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 2, {.timing = false}).buffers, 0u);
      const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 0, policy);
      EXPECT_EQ(stats.buffers > 0, count * flops > 8);
      EXPECT_EQ(stats.inverters, 0u);
      EXPECT_EQ(stats.over, 0u);
      // The primary clock still reaches its readers, and inside the shared definition every flop, directly.
      EXPECT_EQ(primary.out_edges().size(), count + 1);
      EXPECT_EQ(Design::buffers(*leaf), 0);
      EXPECT_EQ(leaf->get_input_pin("clk").out_edges().size(), flops);
      // Every stage of the gated clock drives at most icg_fanout flops or tree cells.
      const auto stage_loads = [&](const hhds::Pin_class& pin) {
        size_t loads = 0;
        for (const auto& edge : pin.out_edges()) {
          loads += edge.sink.get_master_node().get_name().starts_with("xf") ? 1 : flops;
        }
        return loads;
      };
      EXPECT_LE(stage_loads(gated), 8u);
      for (auto node : top->body().nodes()) {
        if (node.get_name().starts_with("xf")) {
          EXPECT_EQ(node.get_subnode_io()->get_name(), "tree_CLKBUF_2");
          for (const auto& pin : node.out_pins()) {
            EXPECT_LE(stage_loads(pin), 8u) << node.get_name();
          }
        }
      }
      std::ostringstream out;
      EXPECT_EQ(tmap::audit_design_fanout(out, *top, d.inputs, d.cells, 0, policy).over, 0u);
      EXPECT_NE(out.str().find(R"("kind":"icg","role":"clock")"), std::string::npos);
      EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 0, policy).buffers, 0u);
    }
  }
}

TEST(DesignFanout, ADataNetFeedingAClockInverterKeepsItsDataCap) {
  // One driver: 20 data loads and an inverter whose output clocks two flops. Only the inverter's output is a clock;
  // the driver's own net keeps the data cap even when derived clocks are left whole (icg_fanout 0), also when the
  // mapper tagged the inverter's output as a clock.
  for (const bool tagged : {false, true}) {
    Design d;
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
    constexpr int data_loads = 20;
    auto io = d.library.create_io("top");
    io->add_input("a", 1);
    hhds::Port_id port = 2;
    for (int i = 0; i < data_loads; ++i) {
      io->add_output(std::format("y{}", i), port++);
    }
    for (int f = 0; f < 2; ++f) {
      io->add_output(std::format("q{}", f), port++);
    }
    auto top = io->create_graph();
    const auto driver = d.cell(*top, "INVx1", "drv");
    top->get_input_pin("a").connect_sink(driver.create_sink_pin("A"));
    auto net = driver.create_driver_pin("Y");
    for (int i = 0; i < data_loads; ++i) {
      const auto load = d.cell(*top, "INVx1", std::format("l{}", i));
      net.connect_sink(load.create_sink_pin("A"));
      load.create_driver_pin("Y").connect_sink(top->get_output_pin(std::format("y{}", i)));
    }
    const auto clock_inverter = d.cell(*top, "INVx1", "ckinv");
    net.connect_sink(clock_inverter.create_sink_pin("A"));
    auto clock = clock_inverter.create_driver_pin("Y");
    if (tagged) {
      gu::add_signal_roles(clock, attrs::signal_clock);
    }
    for (int f = 0; f < 2; ++f) {
      auto state = gu::create_typed_node(*top, Ntype_op::Sub);
      state.set_subnode(ff);
      state.attr(hhds::attrs::name).set(std::format("s{}", f));
      clock.connect_sink(state.create_sink_pin("CLK"));
      gu::create_const(*top, *Dlop::create_integer(0)).connect_sink(state.create_sink_pin("D"));
      auto q = state.create_driver_pin("Q");
      gu::set_ubits(q, 1);
      q.connect_sink(top->get_output_pin(std::format("q{}", f)));
    }
    const tmap::Design_fanout_options policy{.icg_fanout = 0, .timing = false};
    std::ostringstream before;
    EXPECT_GT(tmap::audit_design_fanout(before, *top, d.inputs, d.cells, 16, policy).over, 0u);
    rapidjson::Document report;
    report.Parse(before.str().c_str());
    ASSERT_FALSE(report.HasParseError()) << before.str();
    std::map<std::string, std::string> role;
    for (const auto& entry : report["nets"].GetArray()) {
      role[entry["driver"].GetString()] = entry["role"].GetString();
    }
    EXPECT_EQ(role["drv.Y"], "data");
    EXPECT_EQ(role["ckinv.Y"], "clock");

    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16, policy);
    EXPECT_EQ(stats.nets, 1u);
    EXPECT_GT(stats.buffers, 0u);
    EXPECT_EQ(stats.over, 0u);
    EXPECT_LE(net.out_edges().size(), 16u);
    EXPECT_LE(Design::widest(*top), 16u);
    EXPECT_EQ(clock.out_edges().size(), 2u);  // the derived clock is left to CTS
    std::ostringstream after;
    EXPECT_EQ(tmap::audit_design_fanout(after, *top, d.inputs, d.cells, 16, policy).over, 0u) << after.str();
  }
}

TEST(DesignFanout, FalsePathAloneDoesNotChooseResetPolicy) {
  for (const uint8_t role : {uint8_t{0}, attrs::signal_reset, attrs::signal_clock}) {
    Design d;
    const auto region = d.reader("reader", 1);
    d.top(region, 1, 5, false);
    // The tag is inside an instantiated definition, the primary input is outside.
    gu::add_signal_roles(region->get_graph()->get_input_pin("a"), role);
    d.inputs.sdc_text += "set_false_path -from [get_ports a]\n";
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4, {.reset_max = 8});
    EXPECT_EQ(stats.inputs, role == 0 ? 1u : 0u);
    EXPECT_EQ(stats.buffers > 0, role == 0);
    EXPECT_EQ(stats.over, 0u);
  }
}

TEST(DesignFanout, PrimaryBusSplitsOnlyTheOverloadedLane) {
  Design d;
  const auto reader = bus_reader(d);
  auto io = d.library.create_io("top");
  io->add_input("data", 1);
  io->set_bits("data", 2);
  constexpr int copies = 5;
  for (int c = 0; c < copies; ++c) {
    io->add_output(std::format("y{}", c), static_cast<hhds::Port_id>(c + 2));
  }
  auto g = io->create_graph();
  const auto bus = g->get_input_pin("data");
  read_bus(*g, reader, bus, copies);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.inputs, 1u);
  EXPECT_EQ(stats.bit_splits, 1u);
  EXPECT_EQ(stats.buffers, 2u);
  EXPECT_EQ(stats.over, 0u);
  for (const auto& pin : reader_inputs(*g)) {
    const auto node = pin.get_master_node();
    ASSERT_EQ(gu::type_op_of(node), Ntype_op::Set_mask);
    EXPECT_EQ(node.get_sink_pin(Ntype::get_sink_pid(Ntype_op::Set_mask, "a")).get_driver_pin(), bus);
    ASSERT_TRUE(gu::bit_range(node));
    EXPECT_EQ(gu::bit_range(node)->first, 0);
  }
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4).nets, 0u);
}

TEST(DesignFanout, ACapBelowTwoDisables) {
  Design d;
  const auto region = d.reader("reader", 3);
  d.top(region, 3, 3);
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 1).buffers, 0u);
}

TEST(DesignFanout, PrimaryBusLanesNeedDifferentSplitsAndSeveralLevels) {
  Design d;
  const auto low = bus_reader(d), high = bus_reader(d, 1);
  auto io = d.library.create_io("top");
  io->add_input("data", 1);
  io->set_bits("data", 2);
  auto g = io->create_graph();
  // A shared set of cut points leaves all five high-bit loads on the same branch.
  for (int i = 0; i < 22; ++i) {
    const auto name = std::format("y{}", i);
    io->add_output(name, static_cast<hhds::Port_id>(i + 2));
    auto reader = gu::create_typed_node(*g, Ntype_op::Sub);
    reader.set_subnode(i < 17 ? low : high);
    reader.attr(hhds::attrs::name).set(std::format("r{}", i));
    g->get_input_pin("data").connect_sink(reader.create_sink_pin("a"));
    reader.create_driver_pin("y").connect_sink(g->get_output_pin(name));
  }
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.inputs, 2u);
  EXPECT_EQ(stats.bit_splits, 2u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_EQ(stats.buffers, 9u);  // 17 -> 5 -> 2 and 5 -> 2
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.nets, 0u);
  EXPECT_EQ(again.buffers, 0u);
}
}  // namespace
