// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "io_timing.hpp"

#include <filesystem>
#include <set>

#include "attrs.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "pass/partition/flatten.hpp"
#include "rapidjson/document.h"

namespace livehd::placement {
TEST(IoTiming, CrossingColorsAndSingleAutomaticRound) {
  hhds::GraphLibrary library;
  auto               inv = library.create_io("INVx1");
  inv->add_input("A", 1);
  inv->add_output("Y", 2);
  inv->set_bits("A", 1);
  inv->set_bits("Y", 1);
  std::vector<std::shared_ptr<hhds::GraphIO>> colors;
  for (int c = 1; c <= 2; ++c) {
    auto io = library.create_io("top__c" + std::to_string(c));
    io->add_input("a", 1);
    io->add_output("y", 2);
    io->set_bits("a", 1);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    graph->get_input_node().attr(attrs::synth_region).set(std::string(io->get_name()));
    graph->get_input_node().attr(attrs::synth_region_id).set(c);
    auto driver = graph->get_input_pin("a");
    graph_util::set_bits(driver, 1);
    for (int i = 0; i < 4; ++i) {
      auto n = graph_util::create_typed_node(*graph, Ntype_op::Sub);
      n.set_subnode(inv);
      n.set_name("inv" + std::to_string(i));
      n.attr(attrs::synth_region_id).set(c);
      driver.connect_sink(n.create_sink_pin("A"));
      driver = n.create_driver_pin("Y");
      graph_util::set_bits(driver, 1);
    }
    driver.connect_sink(graph->get_output_pin("y"));
    graph->commit();
    colors.push_back(io);
  }
  auto top_io = library.create_io("top");
  top_io->add_input("a", 1);
  top_io->add_output("y", 2);
  top_io->set_bits("a", 1);
  top_io->set_bits("y", 1);
  auto top    = top_io->create_graph();
  auto driver = top->get_input_pin("a");
  graph_util::set_bits(driver, 1);
  for (int i = 0; i < 3; ++i) {
    auto n = graph_util::create_typed_node(*top, Ntype_op::Sub);
    n.set_subnode(colors[i == 2 ? 1 : i]);
    n.set_name(i == 2 ? "right_copy" : i ? "right" : "left");
    driver.connect_sink(n.create_sink_pin("a"));
    driver = n.create_driver_pin("y");
    graph_util::set_bits(driver, 1);
  }
  driver.connect_sink(top->get_output_pin("y"));
  top->commit();
  Options options;
  options.liberty           = "inou/prp/tests/abc/timing.lib";
  options.lefs              = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.resistance_ohm_um = .1;
  options.capacitance_ff_um = .2;
  options.output_dir        = std::string(std::getenv("TEST_TMPDIR")) + "/io_flow";
  std::filesystem::remove_all(options.output_dir);
  auto       store        = std::make_shared<synth::Io_store>(options.output_dir + "/abc_cache", 1000);
  unsigned   timing_calls = 0;
  const auto evaluate     = [&](const Result& placed) {
    ++timing_calls;
    Timing_feedback timing;
    timing.time_unit_ps = 1;
    timing.delay        = 1000;
    for (auto n : placed.graph->body().nodes()) {
      if (auto io = n.get_subnode_io()) {
        for (const auto& p : io->get_input_pin_decls()) {
          timing.pin(std::string(n.get_name()) + ":" + p.name).arrival
              = std::string_view(n.get_name()).starts_with("right_copy.") ? 900 : 950;
        }
        for (const auto& p : io->get_output_pin_decls()) {
          timing.pin(std::string(n.get_name()) + ":" + p.name).required = 1000;
        }
      }
    }
    return timing;
  };
  Io_timing_flow flow(top,
                      options,
                      store,
                      {
                          {"library", options.liberty},
                          {  "delay",          "1000"}
  },
                      evaluate,
                      5);
  EXPECT_FALSE(flow.before_placement());
  hhds::GraphLibrary flat_library;
  Result             placed;
  placed.graph = partition::flatten_hierarchy(top.get(), &flat_library, "top", nullptr, false, {}, {}, true);
  ASSERT_NE(placed.graph, nullptr);
  placed.parasitics = std::make_shared<physical::Parasitics>();
  for (auto node : placed.graph->body().nodes()) {
    if (node.get_subnode_io()) {
      physical::Rc_net net;
      net.driver = std::string(node.get_name()) + ":Y";
      net.nodes  = {
          {                         net.driver, 1},
          {std::string(node.get_name()) + ":A", 1}
      };
      net.wire_length_um = 10;
      placed.parasitics->nets.push_back(std::move(net));
    }
  }
  // Per-color synthesis budgets can be negative even when the SDC-constrained
  // physical design meets setup. Such a stage must not remap or restart.
  auto met_options          = options;
  met_options.output_dir   += "/setup_met";
  auto           met_store  = std::make_shared<synth::Io_store>(met_options.output_dir + "/abc_cache", 1000);
  Io_timing_flow met(
      top,
      met_options,
      met_store,
      {
          {"library", options.liberty},
          {  "delay",          "1000"}
  },
      [&](const Result& state) {
        auto feedback = evaluate(state);
        feedback.wns  = 10;
        return feedback;
      },
      5);
  EXPECT_FALSE(met.after_stage(Placement_stage::final, placed));
  rapidjson::Document met_report;
  met_report.Parse(met.report().c_str());
  EXPECT_EQ(met_report["setup_met_stages"].GetUint(), 1U);
  EXPECT_EQ(met_report["restarts"].GetUint(), 0U);
  EXPECT_TRUE(met_report["colors"].Empty());
  auto completed = met.take_final_timing();
  ASSERT_TRUE(completed);
  EXPECT_EQ(completed->wns, 10);
  EXPECT_FALSE(met.take_final_timing());
  const auto calls_before_handoff = timing_calls;
  EXPECT_FALSE(met.after_stage(Placement_stage::final, placed, completed));
  EXPECT_EQ(timing_calls, calls_before_handoff);
  completed->ranking_only = true;
  EXPECT_FALSE(met.after_stage(Placement_stage::final, placed, completed));
  EXPECT_EQ(timing_calls, calls_before_handoff + 1);

  // Probe the saved GP measurement before the automatic remap below removes
  // the even inverter chains. A high trigger threshold keeps this source body
  // unchanged, so arrivals and wire lengths remain independently observable.
  auto probe_options                  = options;
  probe_options.macro_legalize_cells  = false;
  probe_options.output_dir           += "/gp_probe";
  auto           probe_store          = std::make_shared<synth::Io_store>(probe_options.output_dir + "/abc_cache", 1000);
  Io_timing_flow probe(top,
                       probe_options,
                       probe_store,
                       {
                           {"library", options.liberty},
                           {  "delay",          "1000"}
  },
                       evaluate,
                       100);
  const auto     calls_before_missing = timing_calls;
  EXPECT_THROW(probe.after_stage(Placement_stage::macro, placed), std::runtime_error);
  EXPECT_EQ(timing_calls, calls_before_missing);
  placed.macro_gp_timing = Macro_gp_timing{evaluate(placed), placed.parasitics, placed.pin_locations};
  placed.macro_gp_timing->timing.for_each_pin([&](const auto& name, const auto&) {
    auto& pin = placed.macro_gp_timing->timing.at_pin(name);
    if (pin.arrival) {
      pin.arrival = 850;
    }
  });
  placed.parasitics = std::make_shared<physical::Parasitics>(*placed.parasitics);
  for (auto& net : placed.parasitics->nets) {
    net.wire_length_um = net.driver.starts_with("right_copy.") ? 400 : 1000;
  }
  const auto calls_before_macro = timing_calls;
  EXPECT_FALSE(probe.after_stage(Placement_stage::macro, placed));
  EXPECT_EQ(timing_calls, calls_before_macro);
  EXPECT_FALSE(probe.take_final_timing());  // A pre-snap macro frame cannot seed final repair.
  EXPECT_EQ(probe_store->rows.at("top__c1").placed.inputs.at("a[0]"), 850);
  EXPECT_EQ(probe_store->global_wire.length_um.at(1), 10);
  // Ranking samples deliberately omit arrivals/required times. Resynthesis
  // must measure the saved GP RC frame once before harvesting its boundaries.
  placed.macro_gp_timing->timing.ranking_only = true;
  placed.macro_gp_timing->timing.make_detailed();
  const auto calls_before_ranked_macro = timing_calls;
  EXPECT_FALSE(probe.after_stage(Placement_stage::macro, placed));
  EXPECT_EQ(timing_calls, calls_before_ranked_macro + 1);
  EXPECT_EQ(probe_store->rows.at("top__c1").placed.inputs.at("a[0]"), 950);
  EXPECT_EQ(probe_store->global_wire.length_um.at(1), 10);
  EXPECT_FALSE(probe.after_stage(Placement_stage::final, placed));
  EXPECT_EQ(timing_calls, calls_before_macro + 2);
  EXPECT_EQ(probe_store->rows.at("top__c1").placed.inputs.at("a[0]"), 950);
  EXPECT_EQ(probe_store->global_wire.length_um.at(1), 800);
  EXPECT_EQ(probe_store->rows.at("top__c2").placed.wire.length_um.at(1), 700);
  rapidjson::Document occurrence_report;
  occurrence_report.Parse(probe.report().c_str());
  std::map<std::string, double> arrivals;
  for (const auto& row : occurrence_report["occurrence_timing"].GetArray()) {
    if (std::string_view(row["module"].GetString()) == "top__c2") {
      const std::string occurrence = row["instance"].GetString();
      arrivals[occurrence] = row["arrival_ps"]["a[0]"].GetDouble();
      const auto& wires = row["driven_wires"];
      ASSERT_EQ(wires.Size(), 1U);
      EXPECT_EQ(wires[0]["fanout"].GetUint(), 1U);
      EXPECT_EQ(wires[0]["nets"].GetUint(), 4U);
      EXPECT_DOUBLE_EQ(wires[0]["mean_length_um"].GetDouble(), occurrence == "right_copy" ? 400 : 1000);
    }
  }
  EXPECT_EQ(arrivals.at("right"), 950);
  EXPECT_EQ(arrivals.at("right_copy"), 900);
  EXPECT_EQ(probe_store->rows.at("top__c2").placed.inputs.at("a[0]"), 950);
  placed.parasitics = placed.macro_gp_timing->parasitics;
  placed.macro_gp_timing.reset();
  EXPECT_TRUE(flow.after_stage(Placement_stage::floorplan, placed));
  EXPECT_FALSE(flow.take_final_timing());  // A remapped source needs fresh placement/timing.
  EXPECT_EQ(store->wires.size(), 2);
  EXPECT_EQ(store->rows.at("top__c1").used.inputs.at("a[0]"), 950);
  EXPECT_EQ(store->rows.at("top__c2").used.inputs.at("a[0]"), 950);
  EXPECT_FALSE(flow.after_stage(Placement_stage::macro, placed));
  EXPECT_FALSE(flow.after_stage(Placement_stage::final, placed));
  rapidjson::Document report;
  report.Parse(flow.report().c_str());
  EXPECT_EQ(report["restarts"].GetUint(), 1);
  EXPECT_EQ(report["accepted"].GetUint(), 2);
  EXPECT_STREQ(report["restarted_stage"].GetString(), "fp");
}
}  // namespace livehd::placement
