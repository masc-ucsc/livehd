// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "place.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <print>
#include <random>
#include <set>
#include <sstream>
#include <tuple>

#include "attrs.hpp"
#include "chunk_handoff.hpp"
#include "core/diag.hpp"
#include "graph/graph_library_singleton.hpp"
#include "growth_budget.hpp"
#include "gtest/gtest.h"
#include "handoff_rows.hpp"
#include "inou/lefdef/lef_writer.hpp"
#include "inou/lefdef/mapped_graph.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/tests/policy.hpp"
#include "macro_tracks.hpp"
#include "memory_proxy.hpp"
#include "node_util.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/opentimer/pass_opentimer.hpp"
#include "place_test_fixture.hpp"
#include "placement_technology.hpp"
#include "post_route_size.hpp"
#include "power_grid.hpp"
#include "preroute.hpp"
#include "rapidjson/document.h"
#include "repair.hpp"
#include "resize_engine.hpp"
#include "row_occupancy.hpp"
#include "technology_rc.hpp"
namespace livehd::placement {
namespace gu = graph_util;

TEST(Placement, DeepLearningNeedsAutomaticBudgetAndDenseMacroDataflow) {
  Learn_phase phase;
  phase.iterations = 200;
  EXPECT_FALSE(phase.deepen(150000, 8, 28));  // Even an explicit 200 stays fixed.
  phase.automatic_iterations = true;
  EXPECT_FALSE(phase.deepen(149999, 8, 28));
  EXPECT_FALSE(phase.deepen(150000, 7, 21));
  EXPECT_FALSE(phase.deepen(150000, 8, 13));
  EXPECT_EQ(phase.iterations, 200);
  EXPECT_TRUE(phase.deepen(150000, 8, 14));
  EXPECT_EQ(phase.iterations, 1500);
  EXPECT_EQ(phase.affinity_macros, 8u);
  EXPECT_EQ(phase.affinity_pairs, 14u);
}

TEST(Placement, TimingSeedHashesLongPhysicalPinNames) {
  // Exercise RC identity with hierarchical pin names longer than the formatter's 256-byte buffer.
  for (const size_t length : {size_t{255}, size_t{256}, size_t{512}, size_t{4096}}) {
    SCOPED_TRACE(length);
    hhds::GraphLibrary source, placed;
    auto io = source.create_io("long_pin_names");
    io->add_input("a", 1);
    io->add_output("y", 2);
    io->set_bits("a", 1);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto master = source.create_io("sky130_fd_sc_hd__inv_1");
    master->add_input("A", 1);
    master->add_output("Y", 2);
    const std::string name(length, 'n');
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(master);
    node.set_name(name);
    auto input = graph->get_input_pin("a");
    gu::set_bits(input, 1);
    input.connect_sink(node.create_sink_pin("A"));
    auto output = node.create_driver_pin("Y");
    gu::set_bits(output, 1);
    output.connect_sink(graph->get_output_pin("y"));
    auto options = plain_options();
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
    options.timing_seed = true;
    options.output_dir = std::format("{}/long_pin_names_{}", std::getenv("TEST_TMPDIR"), length);
    const auto result = place(*graph, placed, options);
    ASSERT_NE(result.parasitics, nullptr);
    EXPECT_FALSE(result.parasitics->identity.empty());
    EXPECT_TRUE(result.pin_locations.contains(name + ":A"));
    EXPECT_TRUE(result.pin_locations.contains(name + ":Y"));
    ASSERT_EQ(result.floorplan.components.size(), 1U);
    EXPECT_EQ(result.floorplan.components.front().name, name);
    // Each net has one cell and one terminal. Check the pi sections with a physical length
    // derived independently from the LEF. A supplied position must switch both nets to real pin geometry.
    const auto tech = physical::read_lef(options.lefs);
    const auto& inv = tech.macros.at("sky130_fd_sc_hd__inv_1");
    const auto wire = technology_wire_rc(tech, "", "");
    const auto um = (2. / 3) * std::sqrt(2 * inv.width * inv.height / options.utilization);
    for (const auto& rc : result.parasitics->nets) {
      EXPECT_NEAR(rc.wire_length_um, um, 1e-8);
      ASSERT_EQ(rc.edges.size(), 1u);
      EXPECT_NEAR(rc.edges.front().resistance_ohm, um * (wire.horizontal_r + wire.vertical_r) / 2, 1e-8);
      ASSERT_EQ(rc.nodes.size(), 2u);
      for (const auto& n : rc.nodes) {
        EXPECT_NEAR(n.capacitance_ff, um * (wire.horizontal_c + wire.vertical_c) / 4, 1e-8);
        EXPECT_TRUE(result.pin_locations.contains(n.pin));
      }
    }
    auto pose = result.floorplan.components.front().place;
    pose.status = physical::Status::FIXED;
    node.attr(attrs::place).set(pose);
    hhds::GraphLibrary retained;
    const auto fixed = place(*graph, retained, options);
    for (const auto& rc : fixed.parasitics->nets) {
      std::vector<std::pair<std::string, std::pair<double, double>>> pins;
      for (const auto& n : rc.nodes) {
        if (!n.pin.empty()) {
          pins.emplace_back(n.pin.str(), fixed.pin_locations.at(n.pin));
        }
      }
      EXPECT_EQ(rc, steiner_rc(rc.driver.str(), pins, wire, fixed.floorplan.dbu));
    }
  }
}

TEST(Placement, ExperimentalBoundaryRefinementsRunOnlyAtTheFinalStage) {
  hhds::GraphLibrary source;
  auto io = source.create_io("busorder_stages");
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  for (int bit = 0; bit < 4; ++bit) {
    io->add_input(std::format("a[{}]", bit), bit);
    io->set_bits(std::format("a[{}]", bit), 1);
    io->add_output(std::format("y[{}]", bit), bit);
    io->set_bits(std::format("y[{}]", bit), 1);
  }
  auto graph = io->create_graph();
  for (int bit = 0; bit < 4; ++bit) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(inv);
    node.set_name(std::format("inv{}", bit));
    if (bit == 0) {
      node.attr(livehd::attrs::preroute_exclude).set();
    }
    auto input = graph->get_input_pin(std::format("a[{}]", bit));
    gu::set_bits(input, 1);
    node.create_sink_pin("A").connect_driver(input);
    auto output = node.create_driver_pin("Y");
    if (bit == 1) {
      output.attr(livehd::attrs::preroute_net_exclude).set();
    }
    gu::set_bits(output, 1);
    graph->get_output_pin(std::format("y[{}]", bit)).connect_driver(output);
  }
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.core = {0, 0, 55.2, 54.4};
  options.die = options.core;
  options.iterations = 20;
  options.bins = 4;
  options.density = .5;
  options.region.max_cells = 2;
  options.boundarypins.iterations = 20;
  options.retain_preroute_design = true;
  for (int mode : {0, 1, 2}) {
    // 0: bus order (boundary pins ordered and spaced, as synth.place.region.busorder sets); 1: boundary pins;
    // 2: pin alignment
    options.boundarypins.enabled = mode != 2;
    options.boundarypins.order = mode == 0;
    options.boundarypins.align = mode == 2;
    // 0: optimization pending, an ordinary call (never refines); 1: pending, the dedicated refine_regions call;
    // 2: terminal (nothing pending).
    for (int phase : {0, 1, 2}) {
      const bool terminal = phase == 2;
      for (auto stage : {Placement_stage::macro, Placement_stage::final}) {
        hhds::GraphLibrary placed;
        options.optimization_pending = !terminal;
        options.region_refine = phase == 1;
        options.completed_stage = stage;
        options.output_dir = std::format("{}/busorder_stages_{}_{}_{}", std::getenv("TEST_TMPDIR"), mode, phase, int(stage));
        std::filesystem::remove_all(options.output_dir);
        const auto result = place(*graph, placed, options);
        check_legality(physical::read_lef(options.lefs), result.floorplan);
        ASSERT_EQ(bool(result.preroute_design), stage == Placement_stage::final);
        if (result.preroute_design) {
          const auto& snapshot = *result.preroute_design;
          const auto bindings = bind_preroute(result.floorplan, *result.parasitics, snapshot);
          EXPECT_EQ(bindings.size(), result.parasitics->nets.size());
          EXPECT_EQ(snapshot.dont_touch_pins, (std::set<std::string>{"inv0:A", "inv0:Y", "inv1:Y"}));
          EXPECT_EQ(std::count_if(bindings.begin(), bindings.end(), [](const auto& binding) { return binding.dont_touch; }), 3);
          snapshot.design.validate();
          ASSERT_EQ(snapshot.pin_labels.size(), snapshot.design.pin2node.size());
          for (size_t p = 0; p < snapshot.pin_labels.size(); ++p) {
            const auto node = snapshot.design.pin2node[p];
            const auto pos = result.pin_locations.at(snapshot.pin_labels[p]);
            EXPECT_DOUBLE_EQ(pos.first, snapshot.design.node_x[node] + snapshot.design.pin_offset_x[p]);
            EXPECT_DOUBLE_EQ(pos.second, snapshot.design.node_y[node] + snapshot.design.pin_offset_y[p]);
          }
        }
        const auto report_path = options.output_dir + "/boundarypins/report.json";
        EXPECT_EQ(result.floorplan.components.size(), 4u);
        // The final stage refines in the terminal pass and in the dedicated region_refine call; an ordinary
        // optimization-pending call (first placement, timing round, resize trial) never does.
        const bool refined = stage == Placement_stage::final && phase != 0;
        EXPECT_EQ(std::filesystem::exists(report_path), refined);
        if (refined) {
          std::ifstream report_file(report_path);
          const std::string text((std::istreambuf_iterator<char>(report_file)), {});
          rapidjson::Document report;
          report.Parse(text.c_str());
          ASSERT_FALSE(report.HasParseError());
          ASSERT_GE(report["history"].Size(), 3u);
          EXPECT_STREQ(report["history"][report["history"].Size() - 1]["stage"].GetString(), "after_legalization");
          {
            // the settles keep the converged placement: seeded density weight, fillers in its free space, overflow
            // held (a restart at the initial weight collapsed it, overflow 5% -> 50%+)
            const auto& history = report["history"];
            const double before = history[0]["real_overflow"].GetDouble();
            for (rapidjson::SizeType i = 1; i < history.Size(); ++i) {
              const std::string_view sample = history[i]["stage"].GetString();
              if (sample == "settle" || sample == "iteration") {
                EXPECT_LE(history[i]["real_overflow"].GetDouble(), before + .1) << sample;
              }
            }
          }
        }
      }
    }
  }
}

// On a fixed core the plan rounds never end the run. The best measured round is
// kept, what the router could not fit is reported, and the regular terminal legalizer legalizes it. A generated
// core that may grow still restarts at a lower utilization.
TEST(Placement, LegrouteKeepsItsBestRoundOnAFixedCoreAndReportsTheRemainingOverflow) {
  hhds::GraphLibrary source;
  auto io = source.create_io("legroute_fixed_core");
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  constexpr int pairs = 12;
  for (int i = 0; i < pairs; ++i) {
    io->add_input("a" + std::to_string(i), i);
    io->set_bits("a" + std::to_string(i), 1);
    io->add_output("y" + std::to_string(i), i);
    io->set_bits("y" + std::to_string(i), 1);
  }
  auto graph = io->create_graph();
  auto seed = std::make_shared<physical::Floorplan>();
  for (int i = 0; i < pairs; ++i) {
    auto signal = graph->get_input_pin("a" + std::to_string(i));
    gu::set_bits(signal, 1);
    for (int side = 0; side < 2; ++side) {
      const auto name = std::format("inv{}_{}", i, side);
      auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
      node.set_subnode(inv);
      node.set_name(name);
      node.create_sink_pin("A").connect_driver(signal);
      signal = node.create_driver_pin("Y");
      gu::set_bits(signal, 1);
      Ann_place pose(side ? 40020 : 1380, i * 2720, 1380, 2720);
      pose.status = Ann_place::Status::PLACED;
      seed->components.push_back({name, "sky130_fd_sc_hd__inv_1", pose});
    }
    graph->get_output_pin("y" + std::to_string(i)).connect_driver(signal);
  }
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.core = options.die = {0, 0, 55.2, 43.52};
  options.density = .5;
  options.iterations = 0;
  options.bins = 4;
  options.optimization_pending = false;
  options.restart_seed = seed;
  options.legroute = true;
  options.legroute_plan.dense = false;  // Exercise comfort feedback and the explicit pre-growth probe.
  options.legroute_plan.rounds = 1;
  options.legroute_options.capacity_share = .01;  // every edge rounds down to zero tracks: nothing can be routed
  options.legroute_options.global_rounds = 1;
  options.legroute_options.clock_charge = false;
  options.snapshots = true;
  const auto read_json = [](const std::string& path) {
    std::ifstream input(path);
    const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    rapidjson::Document report;
    report.Parse(text.c_str());
    return report;
  };
  for (bool allow_increase_area : {false, true}) {  // an explicit die/core never grows, whatever the switch says
    SCOPED_TRACE(allow_increase_area);
    options.allow_increase_area = allow_increase_area;
    options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + (allow_increase_area ? "/legroute_fixed_a" : "/legroute_fixed_b");
    hhds::GraphLibrary placed_library;
    const auto placed = place(*graph, placed_library, options);
    EXPECT_NO_THROW(check_legality(options.technology().lef, placed.floorplan));
    EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/terminal_legalize.json"));
    const auto selection = read_json(options.output_dir + "/legroute_plan_selection.json");
    ASSERT_FALSE(selection.HasParseError());
    EXPECT_TRUE(selection["overflow_left"].GetBool());
    EXPECT_STREQ(selection["outcome"].GetString(), "continued_with_overflow");
    EXPECT_GT(selection["unrouted"].GetUint64(), 0u);
    EXPECT_EQ(selection["topology_disconnected"].GetUint64(), selection["unrouted"].GetUint64());
    EXPECT_EQ(selection["routing_residual"].GetUint64(), selection["residual"].GetUint64());
    EXPECT_EQ(selection["rounds_run"].GetUint(), 2u);  // round 0, one feedback slice, and the measure-only round 1
    ASSERT_TRUE(selection["overflow"]["horizontal"].HasMember("tracks"));
    ASSERT_TRUE(selection["layers"].IsArray());
    EXPECT_GT(selection["layers"].Size(), 1u);
    const auto round = read_json(options.output_dir + "/legroute_plan0/plan.json");
    ASSERT_FALSE(round.HasParseError());
    EXPECT_EQ(round["signals"].GetUint64(), 3u * pairs);
    EXPECT_GT(round["unrouted"].GetUint64(), 0u);
    EXPECT_DOUBLE_EQ(round["capacity_share"].GetDouble(), .01);
    EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/legroute_plan0/feedback.json"));
    EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/legroute_plan0/plan_failures.tsv"));
    rapidjson::Document qor;
    qor.Parse(placed.qor.c_str());
    ASSERT_FALSE(qor.HasParseError());
    EXPECT_TRUE(qor["legal"].GetBool());
    EXPECT_TRUE(qor["cells_legalized"].GetBool());
    ASSERT_TRUE(qor.HasMember("legroute"));
    EXPECT_TRUE(qor["legroute"]["overflow_left"].GetBool());
    EXPECT_EQ(qor["legroute"]["unrouted"].GetUint64(), selection["unrouted"].GetUint64());
    EXPECT_EQ(qor["legroute"]["selected_round"].GetUint(), selection["selected_round"].GetUint());
    // the pose the round measured: every signal IO on a net with a cell
    const auto measured = physical::read_def(options.output_dir + "/legroute_plan0/input.def");
    ASSERT_EQ(measured.terminals.size(), 2 * pairs);
    for (const auto& terminal : measured.terminals) {
      const auto net = std::ranges::find(measured.nets, terminal.net, &physical::Net::name);
      ASSERT_NE(net, measured.nets.end()) << terminal.name;
      EXPECT_TRUE(std::ranges::any_of(net->connections, [&](const auto& endpoint) { return endpoint.instance == "PIN" && endpoint.pin == terminal.name; }))
          << terminal.name;
      EXPECT_TRUE(std::ranges::any_of(net->connections, [](const auto& endpoint) { return endpoint.instance != "PIN"; })) << terminal.name;
    }
  }
  // With the router's full capacity the same placement fits: nothing is left to report. Its few cells fill their
  // gcells (density 1.0, over the 0.9 default limit), so the per-gcell density and pin limits are off here: this case
  // is about the routing fit. (Above they stay at their defaults: with plan.inflate=tile those full gcells are the
  // congested tiles of the feedback slice, since an unroutable net loads no tile.)
  const auto density_limits = options.legroute_options;
  options.legroute_options.capacity_share = 1;
  options.legroute_options.cell_density_limit = 0;
  options.legroute_options.internal_pin_limit = 0;
  options.legroute_options.external_pin_limit = 0;
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/legroute_fixed_fits";
  hhds::GraphLibrary fits_library;
  const auto fits = place(*graph, fits_library, options);
  EXPECT_NO_THROW(check_legality(options.technology().lef, fits.floorplan));
  const auto fit_selection = read_json(options.output_dir + "/legroute_plan_selection.json");
  ASSERT_FALSE(fit_selection.HasParseError());
  EXPECT_FALSE(fit_selection["overflow_left"].GetBool());
  EXPECT_STREQ(fit_selection["outcome"].GetString(), "fits");
  EXPECT_STREQ(fit_selection["stop_reason"].GetString(), "plan_pass");
  EXPECT_EQ(fit_selection["selected_round"].GetUint(), 0u);
  EXPECT_EQ(fit_selection["moved_cells"].GetUint64(), 0u);
  rapidjson::Document fit_qor;
  fit_qor.Parse(fits.qor.c_str());
  ASSERT_FALSE(fit_qor.HasParseError());
  EXPECT_FALSE(fit_qor["legroute"]["overflow_left"].GetBool());
  options.legroute_options.cell_density_limit = density_limits.cell_density_limit;
  options.legroute_options.internal_pin_limit = density_limits.internal_pin_limit;
  options.legroute_options.external_pin_limit = density_limits.external_pin_limit;
  // A generated core (no die, core or floorplan) that may grow restarts instead; with growth off it continues.
  options.core.clear();
  options.die.clear();
  options.utilization = .2;
  options.legroute_options.capacity_share = .01;
  options.allow_increase_area = true;
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/legroute_generated_grows";
  hhds::GraphLibrary grown_library;
  try {
    (void)place(*graph, grown_library, options);
    FAIL() << "a generated core with routing overflow left must ask for a larger core";
  } catch (const Placement_area_restart& restart) {
    EXPECT_DOUBLE_EQ(restart.utilization, options.utilization * options.area_step);
    EXPECT_EQ(restart.mesh_variant, 0u);
    EXPECT_TRUE(restart.routing);
  }
  EXPECT_STREQ(read_json(options.output_dir + "/legroute_plan_selection.json")["outcome"].GetString(), "area_restart");
  options.legroute_pre_growth = true;
  for (const auto share : {.01, 1.0}) {
    options.legroute_options.real_share = share;
    // Even with all tracks available the generated core has too many pins in one tile.
    // No timing feedback is available to justify moving its cells.
    options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + (share == 1 ? "/probe_pins" : "/probe_tracks");
    hhds::GraphLibrary probe_library;
    EXPECT_THROW((void)place(*graph, probe_library, options), Placement_area_restart);
    const auto selection = read_json(options.output_dir + "/legroute_plan_selection.json");
    ASSERT_FALSE(selection.HasParseError());
    const auto& probe = selection["pre_growth"];
    EXPECT_TRUE(probe["tried"].GetBool());
    EXPECT_FALSE(probe["avoided"].GetBool());
    EXPECT_TRUE(probe["initial"]["failed"].GetBool());
    if (share == 1) {
      EXPECT_GT(probe["initial"]["pin_full_gcells"].GetUint64(), 0u);
    }
    EXPECT_STREQ(selection["outcome"].GetString(), "area_restart");
  }
  options.legroute_pre_growth = false;
  options.legroute_options.real_share = 0;
  // Once legroute.area_restarts growths are used up, the best round continues with its overflow (no endless growth).
  options.legroute_area_restarts_used = options.legroute_area_restarts;
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/legroute_generated_used_up";
  hhds::GraphLibrary used_up_library;
  const auto used_up = place(*graph, used_up_library, options);
  EXPECT_NO_THROW(check_legality(options.technology().lef, used_up.floorplan));
  EXPECT_STREQ(read_json(options.output_dir + "/legroute_plan_selection.json")["outcome"].GetString(), "continued_with_overflow");
  options.legroute_area_restarts_used = 0;
  options.allow_increase_area = false;
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/legroute_generated_fixed";
  hhds::GraphLibrary kept_library;
  const auto kept = place(*graph, kept_library, options);
  EXPECT_NO_THROW(check_legality(options.technology().lef, kept.floorplan));
  EXPECT_STREQ(read_json(options.output_dir + "/legroute_plan_selection.json")["outcome"].GetString(), "continued_with_overflow");
}

TEST(Placement, GeneratedPlanningFrameDoesNotShrinkAfterResynthesis) {
  const auto chain = [](hhds::GraphLibrary& library, int count) {
    auto io = library.create_io("retained_generated_frame");
    auto inv = library.create_io("sky130_fd_sc_hd__inv_1");
    inv->add_input("A", 0);
    inv->add_output("Y", 0);
    io->add_input("a", 0);
    io->add_output("y", 0);
    io->set_bits("a", 1);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto signal = graph->get_input_pin("a");
    gu::set_bits(signal, 1);
    for (int i = 0; i < count; ++i) {
      auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
      node.set_subnode(inv);
      node.set_name("inv" + std::to_string(i));
      node.create_sink_pin("A").connect_driver(signal);
      signal = node.create_driver_pin("Y");
      gu::set_bits(signal, 1);
    }
    graph->get_output_pin("y").connect_driver(signal);
    return graph;
  };
  hhds::GraphLibrary original_library, remapped_library;
  const auto original = chain(original_library, 16);
  const auto remapped = chain(remapped_library, 4);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.iterations = 1;
  options.bins = 4;
  options.utilization = .5;
  options.density = .5;
  options.optimization_pending = true;
  options.legroute = true;
  options.legroute_plan.iterations = 50;
  options.legroute_plan.min_iterations = 50;
  options.placement_session = std::make_shared<Placement_session>();
  EXPECT_FALSE(options.placement_session->current_layout());
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/retained_generated_frame_initial";
  hhds::GraphLibrary initial_output;
  const auto initial = place(*original, initial_output, options);
  ASSERT_TRUE(options.placement_session->current_layout());
  const auto first = *options.placement_session->current_layout();

  options.utilization = .2;
  options.placement_area_resume = true;
  options.output_dir += "_grown";
  hhds::GraphLibrary grown_output;
  const auto grown = place(*original, grown_output, options);
  const auto retained = *options.placement_session->current_layout();
  EXPECT_GT(retained.xh, first.xh);
  EXPECT_GE(retained.yh, first.yh);
  const auto before = options.placement_session->spent_iterations();

  // The smaller mapped implementation keeps four physical identities and drops
  // twelve cells. It must continue the existing optimizer on the grown frame.
  options.restart_seed = std::make_shared<physical::Floorplan>(grown.floorplan);
  options.output_dir += "_remapped";
  hhds::GraphLibrary remapped_output;
  const auto result = place(*remapped, remapped_output, options);
  const auto after = *options.placement_session->current_layout();
  EXPECT_DOUBLE_EQ(after.xl, retained.xl);
  EXPECT_DOUBLE_EQ(after.yl, retained.yl);
  EXPECT_DOUBLE_EQ(after.site_width, retained.site_width);
  EXPECT_DOUBLE_EQ(after.row_height, retained.row_height);
  EXPECT_DOUBLE_EQ(after.xh, retained.xh);
  EXPECT_DOUBLE_EQ(after.yh, retained.yh);
  EXPECT_EQ(result.floorplan.rows, grown.floorplan.rows);
  EXPECT_EQ(result.floorplan.die, grown.floorplan.die);
  EXPECT_EQ(result.floorplan.components.size(), 4u);
  EXPECT_EQ(options.placement_session->cold_starts(), 1u);
  EXPECT_GE(options.placement_session->spent_iterations() - before, 50u);

  // An independent solve still chooses the smaller generated frame. An explicit
  // smaller frame is not silently enlarged to make retained rebind succeed.
  auto independent = options;
  independent.placement_session = std::make_shared<Placement_session>();
  independent.placement_area_resume = false;
  independent.restart_seed.reset();
  independent.output_dir += "_independent";
  hhds::GraphLibrary independent_output;
  const auto smaller = place(*remapped, independent_output, independent);
  const auto small = *independent.placement_session->current_layout();
  EXPECT_LT(small.xh, retained.xh);
  EXPECT_LT(small.yh, retained.yh);
  auto nonplan = independent;
  nonplan.legroute = false;
  nonplan.placement_session = options.placement_session;
  nonplan.output_dir += "_nonplan";
  hhds::GraphLibrary nonplan_output;
  const auto without_planning = place(*remapped, nonplan_output, nonplan);
  EXPECT_EQ(without_planning.floorplan.rows, smaller.floorplan.rows);
  EXPECT_EQ(without_planning.floorplan.die, smaller.floorplan.die);
  EXPECT_DOUBLE_EQ(options.placement_session->current_layout()->xh, retained.xh);
  auto explicit_frame = options;
  explicit_frame.core = explicit_frame.die = {small.xl / 1000, small.yl / 1000, small.xh / 1000, small.yh / 1000};
  explicit_frame.output_dir += "_explicit";
  hhds::GraphLibrary explicit_output;
  EXPECT_THROW(place(*remapped, explicit_output, explicit_frame), std::invalid_argument);
  EXPECT_DOUBLE_EQ(options.placement_session->current_layout()->xh, retained.xh);
}

// The plan rounds measure the raw global-placement pose (cells may overlap, off the rows); only the terminal
// legalizer moves cells onto sites, and every stage in between legalizes as it does without legroute.
TEST(Placement, LegroutePlanMeasuresTheRawPoseAndTheTerminalLegalizerLegalizesIt) {
  hhds::GraphLibrary source;
  auto io = source.create_io("legroute_raw_pose");
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto seed = std::make_shared<physical::Floorplan>();
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (int i = 0; i < 4; ++i) {
    const auto name = "inv" + std::to_string(i);
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(inv);
    node.set_name(name);
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin("Y");
    gu::set_bits(signal, 1);
    Ann_place pose(1401, 21, 1380, 2720);  // deliberately overlapping and off site/row
    pose.status = Ann_place::Status::PLACED;
    seed->components.push_back({name, "sky130_fd_sc_hd__inv_1", pose});
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.core = options.die = {0, 0, 55.2, 43.52};
  options.density = .5;
  options.iterations = 0;
  options.bins = 4;
  options.optimization_pending = false;
  options.restart_seed = seed;
  options.legroute = true;
  options.allow_increase_area = false;
  options.legroute_options.clock_charge = false;
  // the four stacked cells fill one gcell (density 1.0, over the 0.9 default): the per-gcell density and pin limits
  // are off so that round 0 is judged by its routing alone and the terminal legalizer does the spreading
  options.legroute_options.cell_density_limit = 0;
  options.legroute_options.internal_pin_limit = 0;
  options.legroute_options.external_pin_limit = 0;
  options.snapshots = true;
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/legroute_raw_pose";
  const auto tech = physical::read_lef(options.lefs);

  // An optimization-pending stage legalizes natively, with or without legroute: nothing is deferred.
  options.placement_session = std::make_shared<Placement_session>();
  auto intermediate_options = options;
  intermediate_options.optimization_pending = true;
  intermediate_options.iterations = 1;
  intermediate_options.output_dir += "_intermediate";
  hhds::GraphLibrary intermediate_library;
  const auto intermediate = place(*graph, intermediate_library, intermediate_options);
  EXPECT_NO_THROW(check_legality(tech, intermediate.floorplan));
  EXPECT_NO_THROW(check_placed_legality(intermediate, intermediate_options));
  rapidjson::Document intermediate_qor;
  intermediate_qor.Parse(intermediate.qor.c_str());
  ASSERT_FALSE(intermediate_qor.HasParseError());
  EXPECT_TRUE(intermediate_qor["legal"].GetBool());
  EXPECT_TRUE(intermediate_qor["cells_legalized"].GetBool());
  EXPECT_FALSE(intermediate_qor.HasMember("legroute"));  // the plan rounds belong to the terminal stage
  EXPECT_FALSE(std::filesystem::exists(intermediate_options.output_dir + "/legroute_plan0"));

  // The terminal stage: round 0 measures the overlapping seed pose as it is, then the cells are legalized.
  options.placement_session = std::make_shared<Placement_session>();
  hhds::GraphLibrary placed;
  const auto result = place(*graph, placed, options);
  const auto measured = physical::read_def(options.output_dir + "/legroute_plan0/input.def");
  ASSERT_EQ(measured.components.size(), 4u);
  for (const auto& cell : measured.components) {
    EXPECT_EQ(cell.place.x, 1401);
    EXPECT_EQ(cell.place.y, 21);
  }
  EXPECT_THROW(check_legality(tech, measured), std::runtime_error);
  EXPECT_NO_THROW(check_legality(tech, result.floorplan));
  std::ifstream input(options.output_dir + "/legroute_plan0/plan.json");
  const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  rapidjson::Document report;
  report.Parse(text.c_str());
  ASSERT_FALSE(report.HasParseError());
  EXPECT_STREQ(report["backend"].GetString(), "native");
  EXPECT_EQ(report["signals"].GetUint64(), 5u);
  EXPECT_EQ(report["unrouted"].GetUint64(), 0u);
  EXPECT_EQ(report["overflow_tracks"].GetUint64(), 0u);
  EXPECT_EQ(report["residual"].GetUint64(), 0u);
  EXPECT_FALSE(report["measure_only"].GetBool());
  EXPECT_FALSE(std::filesystem::exists(options.output_dir + "/legroute_plan1"));  // round 0 fits: no further round
  EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/terminal_legalize.json"));
  EXPECT_FALSE(std::filesystem::exists(options.output_dir + "/legroute.json"));
  rapidjson::Document qor;
  qor.Parse(result.qor.c_str());
  ASSERT_FALSE(qor.HasParseError());
  EXPECT_TRUE(qor["legal"].GetBool());
  ASSERT_TRUE(qor.HasMember("legroute"));
  EXPECT_FALSE(qor["legroute"]["overflow_left"].GetBool());
  EXPECT_EQ(qor["legroute"]["rounds_run"].GetUint(), 1u);
  EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/placement_session.json"));

  // Without legroute the same seed gives the same legal placement: a plan round that fits moves nothing.
  auto plain = options;
  plain.legroute = false;
  plain.placement_session = nullptr;
  plain.output_dir += "_plain";
  hhds::GraphLibrary plain_library;
  const auto unplanned = place(*graph, plain_library, plain);
  ASSERT_EQ(unplanned.floorplan.components.size(), result.floorplan.components.size());
  for (size_t i = 0; i < result.floorplan.components.size(); ++i) {
    EXPECT_EQ(unplanned.floorplan.components[i].place.x, result.floorplan.components[i].place.x);
    EXPECT_EQ(unplanned.floorplan.components[i].place.y, result.floorplan.components[i].place.y);
  }
}

TEST(Placement, OverlapFootprintLeavesMirroredMacroNotchAvailable) {
  physical::Technology tech;
  tech.dbu = 100;
  tech.sites["s"] = {1, 1, true};
  auto& macro = tech.macros["ram"];
  macro.klass = "BLOCK";
  macro.width = macro.height = 2;
  tech.overlap_layers.insert("outline");
  macro.obstructions = {
      {"outline", {0, 0, 2, 1}},
      {"outline", {0, 1, 1, 2}}
  };
  auto& cell = tech.macros["logic"];
  cell.klass = "CORE";
  cell.site = "s";
  cell.width = cell.height = 1;
  physical::Floorplan fp;
  fp.dbu = 100;
  fp.die = {0, 0, 400, 200};
  fp.rows = {
      {"r0", "s", 0,   0, 4, 100},
      {"r1", "s", 0, 100, 4, 100}
  };
  Ann_place block(0, 0, 200, 200);
  block.status = physical::Status::FIXED;
  block.orientation = physical::Orientation::FN;
  fp.components = {
      {"block", "ram", block}
  };
  const auto rows = unoccupied_rows(tech, fp);
  ASSERT_EQ(rows.size(), 2);
  ASSERT_TRUE(rows[1].free.contains(0));
  EXPECT_EQ(rows[1].free.at(0), 1);
  Ann_place logic(0, 100, 100, 100);
  logic.status = physical::Status::PLACED;
  fp.components.push_back({"gate", "logic", logic});
  EXPECT_NO_THROW(check_legality(tech, fp));
  fp.components.back().place.x = 100;
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
}
// The automatic halo keeps cells and movable macros away from a macro. Two macros that a floorplan fixes may stand closer.
TEST(Placement, FixedMacrosMayStandInsideEachOthersAutomaticHalo) {
  physical::Technology tech;
  tech.dbu = 100;
  tech.manufacturing_grid = .01;
  tech.sites["s"] = {1, 1, true};
  auto& ram = tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = ram.height = 2;
  auto& logic = tech.macros["logic"];
  logic.klass = "CORE";
  logic.site = "s";
  logic.width = logic.height = 1;
  physical::Floorplan fp;
  fp.dbu = 100;
  fp.die = {0, 0, 6000, 4000};
  for (int row = 0; row < 40; ++row) {
    fp.rows.push_back({"r" + std::to_string(row), "s", 0, row * 100, 60, 100});
  }
  const auto add = [&](const char* name, const char* master, int64_t x, int64_t size, physical::Status status) {
    Ann_place at(x, 2000, size, size);
    at.status = status;
    fp.components.push_back({name, master, at});
  };
  add("left", "ram", 2500, 200, physical::Status::FIXED);
  add("right", "ram", 2800, 200, physical::Status::FIXED);  // one site apart; the automatic halo is ten rows
  Options options;
  EXPECT_NO_THROW(check_legality(tech, fp, options));
  for (const size_t movable : {0, 1}) {
    fp.components[movable].place.status = physical::Status::PLACED;
    EXPECT_THROW(check_legality(tech, fp, options), std::runtime_error);
    fp.components[movable].place.status = physical::Status::FIXED;
  }
  // a requested halo holds between fixed macros too
  options.halo_x = options.halo_y = 2;
  EXPECT_THROW(check_legality(tech, fp, options), std::runtime_error);
  options.halo_x = options.halo_y = 0;
  EXPECT_NO_THROW(check_legality(tech, fp, options));
  options.halo_x = options.halo_y = -1;
  // the bodies may not overlap
  fp.components[1].place.x = 2600;
  EXPECT_THROW(check_legality(tech, fp, options), std::runtime_error);
  fp.components[1].place.x = 2800;
  // a cell stays out of the halo
  add("gate", "logic", 3900, 100, physical::Status::PLACED);
  EXPECT_THROW(check_legality(tech, fp, options), std::runtime_error);
  fp.components.back().place.x = 4000;
  EXPECT_NO_THROW(check_legality(tech, fp, options));
}
TEST(Placement, ResizeDetectsSpacingChangeAtAnUnchangedRectangle) {
  physical::Technology tech;
  tech.layers["M1"].width = .01;
  tech.layers["M1"].rules.loaded = true;
  tech.layers["M1"].rules.spacing.push_back({.03});
  physical::Floorplan fp;
  fp.dbu = 1000;
  const physical::Signal_metal_rules rules(tech, fp);
  physical::Macro a;
  a.width = a.height = .1;
  a.obstructions = {
      {"M1", {0, 0, .1, .1}, {physical::Obstruction_rule::spacing, 0.}}
  };
  auto b = a;
  Ann_place at(10, 20, 100, 100);
  EXPECT_TRUE(resize_route_keepouts(tech, rules, a, b, at, fp.dbu).empty());
  b.obstructions.front().obstruction_rule.microns = .03;
  const auto changes = resize_route_keepouts(tech, rules, a, b, at, fp.dbu);
  EXPECT_TRUE(std::ranges::any_of(changes, [](const auto& s) { return s.layer == "M1" && s.rect.overlaps({135, 25, 140, 35}); }));
}
TEST(Placement, RowLegalityAcceptsOnlyTechnologyPermittedHorizontalMirrors) {
  auto tech = physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  physical::Floorplan fp;
  const auto sw = std::llround(tech.sites.at("unithd").width * tech.dbu);
  const auto rh = std::llround(tech.sites.at("unithd").height * tech.dbu);
  const auto width = std::llround(tech.macros.at("sky130_fd_sc_hd__inv_1").width * tech.dbu);
  fp.rows.push_back({"r0", "unithd", 0, 0, 10, sw, Ann_place::Orientation::N});
  fp.rows.push_back({"r1", "unithd", 0, rh, 10, sw, Ann_place::Orientation::FS});
  for (int i = 0; i < 2; ++i) {
    physical::Component c;
    c.name = "c" + std::to_string(i);
    c.macro = "sky130_fd_sc_hd__inv_1";
    c.place = Ann_place(0, i * rh, width, rh);
    c.place.status = Ann_place::Status::PLACED;
    c.place.orientation = i ? Ann_place::Orientation::S : Ann_place::Orientation::FN;
    fp.components.push_back(c);
  }
  EXPECT_NO_THROW(check_legality(tech, fp));
  tech.macros.at("sky130_fd_sc_hd__inv_1").symmetry_y = false;
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
  tech.macros.at("sky130_fd_sc_hd__inv_1").symmetry_y = true;
  fp.components[0].place.orientation = Ann_place::Orientation::FS;
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
  fp.components[0].place.orientation = Ann_place::Orientation::W;
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
}
// A multi-row copy of a one-row cell in PG rail template t (pg_rails.hpp): the
// cell's PG shapes restacked so that local row edge e carries the cell's
// bottom-edge rail when e + t is even and its top-edge rail otherwise. t0 fits
// starts on N rows, t1 starts on FS rows.
physical::Macro row_template(const physical::Macro& cell, int t, int rows) {
  auto m = cell;
  const auto row = cell.height;
  m.height *= rows;
  for (auto& [name, pin] : m.pins) {
    if (pin.use != "POWER" && pin.use != "GROUND") {
      continue;
    }
    std::vector<physical::Shape> shapes;
    for (const auto& s : pin.shapes) {
      const bool top = std::abs((s.rect.yl + s.rect.yh) / 2 - row) < std::abs((s.rect.yl + s.rect.yh) / 2);
      for (int edge = 0; edge <= rows; ++edge) {
        if (((edge + t) % 2 == 1) == top) {
          auto copy = s;
          copy.rect = copy.rect.translated(0, edge * row - (top ? row : 0));
          shapes.push_back(copy);
        }
      }
    }
    pin.shapes = std::move(shapes);
  }
  return m;
}
physical::Macro two_row_template(const physical::Macro& cell, int t) { return row_template(cell, t, 2); }
TEST(Placement, RowLegalityChecksEveryBandOfTwoRowCells) {
  // A two-row CORE cell on the single-height core site is
  // legal at both start parities with the start row's orientation and the
  // rail template of that parity, and every row band it spans is checked.
  auto tech = physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  const auto sw = std::llround(tech.sites.at("unithd").width * tech.dbu);
  const auto rh = std::llround(tech.sites.at("unithd").height * tech.dbu);
  const auto& inv = tech.macros.at("sky130_fd_sc_hd__inv_1");
  tech.macros["two_row_cell"] = two_row_template(inv, 0);
  tech.macros["two_row_cell_t1"] = two_row_template(inv, 1);
  const auto width = std::llround(inv.width * tech.dbu);
  physical::Floorplan fp;
  for (int r = 0; r < 4; ++r) {
    fp.rows.push_back({"r" + std::to_string(r), "unithd", 0, r * rh, 20, sw, r % 2 ? Ann_place::Orientation::FS : Ann_place::Orientation::N});
  }
  const auto add = [&](const char* master, int64_t x, int64_t y, Ann_place::Orientation o) {
    physical::Component c;
    c.name = "c" + std::to_string(fp.components.size());
    c.macro = master;
    c.place = Ann_place(x, y, width, std::llround(tech.macros.at(master).height * tech.dbu));
    c.place.status = Ann_place::Status::PLACED;
    c.place.orientation = o;
    fp.components.push_back(c);
    return fp.components.size() - 1;
  };
  const auto even = add("two_row_cell", 0, 0, Ann_place::Orientation::N);
  add("two_row_cell_t1", 4 * sw, rh, Ann_place::Orientation::FS);
  EXPECT_NO_THROW(check_legality(tech, fp));
  // A single-row cell in the upper band of the even-start cell overlaps it.
  const auto upper = add("sky130_fd_sc_hd__inv_1", 0, rh, Ann_place::Orientation::FS);
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
  fp.components[upper].place.x = 10 * sw;
  EXPECT_NO_THROW(check_legality(tech, fp));
  // The orientation must be the start row's: FS on an N start is rejected.
  fp.components[even].place.orientation = Ann_place::Orientation::FS;
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
  fp.components[even].place.orientation = Ann_place::Orientation::N;
  // The top band must exist: a start on the last row leaves the core.
  fp.components[even].place.y = 3 * rh;
  fp.components[even].place.orientation = Ann_place::Orientation::FS;
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
}
TEST(Placement, LegalStageSnapshotsUsePhysicalRowsAndPreserveFixedMirrors) {
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("snapshot_rows");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (unsigned i = 0; i < 4; ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(inv);
    node.set_name("inv" + std::to_string(i));
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin("Y");
    gu::set_bits(signal, 1);
    if (i == 0) {
      Ann_place fixed(0, 0, 1380, 2720);
      fixed.status = Ann_place::Status::FIXED;
      fixed.orientation = Ann_place::Orientation::FN;
      node.attr(attrs::place).set(fixed);
    }
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/snapshot_rows";
  options.iterations = 0;
  options.snapshots = true;
  options.bins = 2;
  options.core = {0, 0, 2.76, 5.44};
  options.die = {0, 0, 5.52, 10.88};
  const auto tech = physical::read_lef(options.lefs);
  unsigned legal_checkpoints = 0;
  options.macro_timing_interval = 1;
  options.final_timing_start = 0;
  options.fp_evaluate = [&](const Result& checkpoint) {
    const auto& frame = checkpoint.floorplan;
    // GP keeps the original N orientations. A flipped movable cell proves
    // this callback observes the legal checkpoint, not just the final export.
    if (std::none_of(frame.components.begin(), frame.components.end(),
                     [](const auto& c) { return c.place.status == physical::Status::PLACED && c.place.orientation == physical::Orientation::FS; })) {
      return Timing_feedback{};
    }
    ++legal_checkpoints;
    EXPECT_NO_THROW(check_legality(tech, frame));
    for (const auto& c : frame.components) {
      if (c.name == "inv0") {
        EXPECT_EQ(c.place.status, physical::Status::FIXED);
        EXPECT_EQ(c.place.orientation, physical::Orientation::FN);
      }
      const auto& master = tech.macros.at(c.macro);
      for (const auto* pin : {"A", "Y"}) {
        const auto& rect = master.pins.at(pin).shapes.front().rect;
        const auto [ox, oy] = physical::orient_point((rect.xl + rect.xh) / 2, (rect.yl + rect.yh) / 2, master.width, master.height, c.place.orientation);
        const auto xy = checkpoint.pin_locations.at(c.name + ":" + pin);
        EXPECT_DOUBLE_EQ(xy.first, c.place.x + ox * tech.dbu);
        EXPECT_DOUBLE_EQ(xy.second, c.place.y + oy * tech.dbu);
      }
      const auto pose = std::find_if(checkpoint.parasitics->cells.begin(), checkpoint.parasitics->cells.end(), [&](const auto& p) { return p.name == c.name; });
      EXPECT_NE(pose, checkpoint.parasitics->cells.end());
      if (pose != checkpoint.parasitics->cells.end()) {
        EXPECT_EQ(pose->x, c.place.x);
        EXPECT_EQ(pose->y, c.place.y);
        EXPECT_EQ(pose->orientation, static_cast<unsigned>(c.place.orientation));
      }
    }
    for (const auto& terminal : frame.terminals) {
      const auto xy = checkpoint.pin_locations.at(terminal.name);
      EXPECT_DOUBLE_EQ(xy.first, terminal.x);
      EXPECT_DOUBLE_EQ(xy.second, terminal.y);
    }
    return Timing_feedback{};
  };
  const auto result = place(*graph, flat, options);
  EXPECT_GT(legal_checkpoints, 0U);
  for (const auto* stage : {"before_legalization.def", "after_legalization.def", "after_detailed.def"}) {
    const auto frame = physical::read_def(options.output_dir + "/" + stage);
    unsigned flipped = 0;
    for (const auto& cell : frame.components) {
      if (cell.name == "inv0") {
        EXPECT_EQ(cell.place.status, Ann_place::Status::FIXED);
        EXPECT_EQ(cell.place.orientation, Ann_place::Orientation::FN);
      } else if (std::string_view(stage) == "before_legalization.def") {
        EXPECT_EQ(cell.place.orientation, Ann_place::Orientation::N);
      } else {
        const auto row = static_cast<size_t>(cell.place.y / 2720);
        ASSERT_LT(row, frame.rows.size());
        EXPECT_EQ(cell.place.orientation, frame.rows[row].orientation);
        flipped += cell.place.orientation == Ann_place::Orientation::FS;
      }
    }
    if (std::string_view(stage) != "before_legalization.def") {
      EXPECT_GE(flipped, 2);
      EXPECT_NO_THROW(check_legality(tech, frame));
    }
    if (std::string_view(stage) == "after_detailed.def") {
      ASSERT_EQ(frame.components.size(), result.floorplan.components.size());
      for (const auto& cell : frame.components) {
        const auto final = std::find_if(result.floorplan.components.begin(), result.floorplan.components.end(),
                                        [&](const auto& candidate) { return candidate.name == cell.name; });
        ASSERT_NE(final, result.floorplan.components.end());
        // DEF does not carry LEF dimensions or require component order.
        EXPECT_EQ(cell.macro, final->macro);
        EXPECT_EQ(cell.place.x, final->place.x);
        EXPECT_EQ(cell.place.y, final->place.y);
        EXPECT_EQ(cell.place.orientation, final->place.orientation);
        EXPECT_EQ(cell.place.status, final->place.status);
      }
    }
  }
}
TEST(Placement, TerminalLegalizerIsLastAndPreservesItsExactOutput) {
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("terminal_rows");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (unsigned i = 0; i < 12; ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(inv);
    node.set_name("inv" + std::to_string(i));
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin("Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/terminal_rows";
  options.iterations = 0;
  options.snapshots = true;
  options.bins = 4;
  options.density = .5;
  options.utilization = .15;
  options.optimization_pending = false;
  options.terminal_legalize_options.critical_fraction = 0;
  bool later_callback = false;
  options.after_stage = [&](Placement_stage, const Result&) {
    later_callback = true;
    return true;
  };
  const auto result = place(*graph, flat, options);
  EXPECT_FALSE(later_callback);
  const auto tech = physical::read_lef(options.lefs);
  EXPECT_NO_THROW(check_legality(tech, result.floorplan));
  EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/before_legalization.def"));
  EXPECT_FALSE(std::filesystem::exists(options.output_dir + "/after_detailed.def"));
  const auto snapshot = physical::read_def(options.output_dir + "/after_legalization.def");
  ASSERT_EQ(snapshot.components.size(), result.floorplan.components.size());
  for (const auto& cell : snapshot.components) {
    const auto final = std::find_if(result.floorplan.components.begin(), result.floorplan.components.end(), [&](const auto& c) { return c.name == cell.name; });
    ASSERT_NE(final, result.floorplan.components.end());
    EXPECT_EQ(final->place.x, cell.place.x);
    EXPECT_EQ(final->place.y, cell.place.y);
    EXPECT_EQ(final->place.orientation, cell.place.orientation);
    EXPECT_EQ(final->place.status, physical::Status::PLACED);
  }
  std::ifstream file(options.output_dir + "/terminal_legalize.json");
  std::string text{std::istreambuf_iterator<char>(file), {}};
  rapidjson::Document report;
  report.Parse(text.c_str());
  ASSERT_FALSE(report.HasParseError());
  for (const auto& bin : report["bins"].GetArray()) {
    EXPECT_LE(bin["after_density"].GetDouble(), .8 + 1e-8);
  }
}

TEST(Placement, AFixedCoreTooDenseForThePaddingLegalizesWithoutIt) {
  // A core the cells fill to 90%: with four padding sites per side a 3-site inverter needs 11 sites and the
  // terminal legalizer refuses; a core that may not grow then legalizes without padding (and warns).
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("dense_rows");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (unsigned i = 0; i < 60; ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(inv);
    node.set_name("inv" + std::to_string(i));
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin("Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/dense_rows";
  options.iterations = 0;
  options.bins = 2;
  options.utilization = .9;
  options.density = .95;
  options.allow_increase_area = false;
  options.optimization_pending = false;
  options.legroute = false;
  options.terminal_legalize_options.critical_fraction = 0;
  options.terminal_legalize_options.padding_sites = 4;
  options.terminal_legalize_options.max_density = .99;
  Result result;
  ASSERT_NO_THROW(result = place(*graph, flat, options));
  EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan));
}

// A chain of library cells (12 by default) in which c1, c5, c9... are a
// two-row copy of inv_1 named `master` in rail template t0, given in its own
// LEF with its t1 rail twin `master`_t1, for full placement through the
// terminal legalizer. `variants` instantiates other A/Y masters (by cell
// index) whose LEF the caller supplies.
constexpr const char* kTwoRow = "two_row_cell";
const std::string kTwoRowTwin = std::string(kTwoRow) + "_t1";
struct Two_row_chain {
  std::vector<std::string> lefs{"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  hhds::GraphLibrary source;
  std::shared_ptr<hhds::Graph> graph;
  Options options = plain_options();
  // place() flattens into a caller-owned library that must not already hold
  // the design; every placement gets its own, alive as long as the chain.
  std::deque<hhds::GraphLibrary> placements;
  hhds::GraphLibrary& next_flat() { return placements.emplace_back(); }
  explicit Two_row_chain(const std::string& master, unsigned cells = 12, const std::map<unsigned, std::string>& variants = {}) {
    const auto tech = physical::read_lef(lefs);
    const auto& inv = tech.macros.at("sky130_fd_sc_hd__inv_1");
    const auto dir = std::string(std::getenv("TEST_TMPDIR")) + "/" + master;
    std::filesystem::create_directories(dir);
    std::ofstream(dir + "/two_row.lef") << physical::write_lef_macros(
        {
            {        master, two_row_template(inv, 0)},
            {master + "_t1", two_row_template(inv, 1)}
    },
        tech.dbu);
    auto io = source.create_io("two_rows");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    graph = io->create_graph();
    std::map<std::string, std::shared_ptr<hhds::GraphIO>> masters;
    const auto declare = [&](const std::string& name) {
      auto& cell = masters[name];
      if (!cell) {
        cell = source.create_io(name);
        cell->add_input("A", 0);
        cell->add_output("Y", 0);
      }
      return cell;
    };
    auto signal = graph->get_input_pin("a");
    gu::set_bits(signal, 1);
    for (unsigned i = 0; i < cells; ++i) {
      auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
      node.set_subnode(declare(variants.contains(i) ? variants.at(i) : i % 4 == 1 ? master : "sky130_fd_sc_hd__inv_1"));
      node.set_name("c" + std::to_string(i));
      node.create_sink_pin("A").connect_driver(signal);
      signal = node.create_driver_pin("Y");
      gu::set_bits(signal, 1);
    }
    graph->get_output_pin("y").connect_driver(signal);
    options.lefs = {lefs[0], lefs[1], dir + "/two_row.lef"};
    options.output_dir = dir + "/out";
    options.iterations = 0;
    options.bins = 4;
    options.density = .5;
    options.utilization = .15;
    options.optimization_pending = false;
    options.terminal_legalize_options.critical_fraction = 0;
  }
};

TEST(Placement, TwoRowCellsAreAnchoredBeforeTerminalLegalization) {
  // Movable two-row CORE cells go through the anchor
  // prepass, the unchanged terminal legalizer and release; the other final
  // legalizers refuse them.
  // Each start takes the PG rail template its row needs: t0 on N rows, its
  // twin t1 on FS rows, in the floorplan and the netlist alike.
  Two_row_chain chain(kTwoRow);
  auto& options = chain.options;
  options.row_access = physical::Row_access_convention{};
  options.multirow_templates[kTwoRow] = {
      {physical::Row_access::horizontal, physical::Row_access::vertical},
      kTwoRowTwin
  };
  options.multirow_templates[kTwoRowTwin] = {
      {physical::Row_access::horizontal, physical::Row_access::vertical},
      kTwoRow
  };
  const auto result = place(*chain.graph, chain.next_flat(), options);
  const auto all = physical::read_lef(options.lefs);
  EXPECT_NO_THROW(check_legality(all, result.floorplan));
  const auto rh = std::llround(all.sites.at("unithd").height * all.dbu);
  size_t two_row = 0;
  for (const auto& c : result.floorplan.components) {
    if (c.macro != kTwoRow && c.macro != kTwoRowTwin) {
      continue;
    }
    ++two_row;
    EXPECT_EQ(c.place.height, 2 * rh);
    EXPECT_EQ(c.place.status, physical::Status::PLACED);
    const auto row = std::find_if(result.floorplan.rows.begin(), result.floorplan.rows.end(), [&](const auto& r) { return r.y == c.place.y; });
    ASSERT_NE(row, result.floorplan.rows.end()) << c.name;
    EXPECT_EQ(c.place.orientation, row->orientation) << c.name;
  }
  EXPECT_EQ(two_row, 3U);
  rapidjson::Document qor;
  qor.Parse(result.qor.c_str());
  ASSERT_TRUE(qor.HasMember("multirow"));
  EXPECT_EQ(qor["multirow"]["cells"].GetUint64(), 3U);
  EXPECT_EQ(qor["multirow"]["even_starts"].GetUint64() + qor["multirow"]["odd_starts"].GetUint64(), 3U);
  EXPECT_STREQ(qor["multirow"]["row_access"].GetString(), "stand-in");
  EXPECT_NEAR(lef_hpwl_um(all, result.floorplan), qor["hpwl_um"].GetDouble(), 1e-6);

  // An odd start: reseed the two-row cells on core row 1. With zero GP
  // iterations the seed reaches the anchor prepass, which keeps them there in
  // the row's FS orientation; their pins follow the flip.
  const auto bottom = std::min_element(result.floorplan.rows.begin(), result.floorplan.rows.end(), [](const auto& a, const auto& b) { return a.y < b.y; })->y;
  auto seed = result.floorplan;
  for (auto& c : seed.components) {
    if (c.macro == kTwoRow || c.macro == kTwoRowTwin) {
      c.place.y = bottom + rh;
    }
  }
  auto odd_options = options;
  odd_options.restart_seed = std::make_shared<const physical::Floorplan>(seed);
  odd_options.output_dir += "/odd";
  const auto odd = place(*chain.graph, chain.next_flat(), odd_options);
  EXPECT_NO_THROW(check_legality(all, odd.floorplan));
  rapidjson::Document odd_qor;
  odd_qor.Parse(odd.qor.c_str());
  EXPECT_GE(odd_qor["multirow"]["odd_starts"].GetUint64(), 1U);
  EXPECT_EQ(odd_qor["multirow"]["rail_twins"].GetUint64(), odd_qor["multirow"]["odd_starts"].GetUint64());
  std::map<std::string, std::string> instances;  // the placed netlist's masters
  for (auto node : odd.graph->body().nodes()) {
    if (const auto io = node.get_subnode_io()) {
      instances[std::string(node.get_name())] = io->get_name();
    }
  }
  size_t flipped = 0;
  for (const auto& c : odd.floorplan.components) {
    if (c.macro == kTwoRow || c.macro == kTwoRowTwin) {
      const bool fs = c.place.orientation == physical::Orientation::FS;
      flipped += fs;
      EXPECT_EQ(c.macro, fs ? kTwoRowTwin : kTwoRow) << c.name;
      EXPECT_EQ(instances.at(c.name), c.macro) << c.name;
    }
  }
  EXPECT_GE(flipped, 1U);
  // Without a twin the FS starts are refused: every anchor starts on an N row.
  auto restricted = odd_options;
  restricted.multirow_templates[kTwoRow].rail_twin = "";
  restricted.output_dir += "_restricted";
  const auto even_only = place(*chain.graph, chain.next_flat(), restricted);
  EXPECT_NO_THROW(check_legality(all, even_only.floorplan));
  rapidjson::Document even_qor;
  even_qor.Parse(even_only.qor.c_str());
  EXPECT_EQ(even_qor["multirow"]["odd_starts"].GetUint64(), 0U);
  EXPECT_EQ(even_qor["multirow"]["rail_twins"].GetUint64(), 0U);
  EXPECT_NEAR(lef_hpwl_um(all, odd.floorplan), odd_qor["hpwl_um"].GetDouble(), 1e-6);
  // Every single-row path refuses them by name, each with its own reason.
  const auto previous = std::make_shared<const physical::Floorplan>(result.floorplan);
  const auto h2d = [](Options& o) {
    o.macro_mode = "h2d";
    o.macro_legalize_cells = true;
  };
  const std::vector<std::pair<std::function<void(Options&)>, std::string>> refusals{
      {             [](Options& o) { o.boundarypins.enabled = true; },                     "region mesh"},
      {               [](Options& o) { o.boundarypins.align = true; },                     "region mesh"},
      {[](Options& o) { o.satlegalize = o.satlegalize_route = true; }, "satlegalize treats multi-height"},
      {                   [](Options& o) { o.legalize_cells = true; },  "ECO legalization is single-row"},
      {                  [](Options& o) { o.changed_cells = {"c1"}; },  "ECO legalization is single-row"},
      {                    [&](Options& o) { o.previous = previous; },  "ECO legalization is single-row"},
      {                                                           h2d,           "macro placement stage"},
  };
  // Optimization pending defers the packing to finalize_placement: the placement itself is accepted.
  {
    auto o = options;
    o.optimization_pending = true;
    o.output_dir += "_pending";
    const auto pending = place(*chain.graph, chain.next_flat(), o);
    EXPECT_FALSE(pending.cells_legal);
    rapidjson::Document pending_qor;
    pending_qor.Parse(pending.qor.c_str());
    EXPECT_FALSE(pending_qor["cells_legalized"].GetBool());
  }
  for (const auto& [mutate, expected] : refusals) {
    auto o = options;
    mutate(o);
    try {
      (void)place(*chain.graph, chain.next_flat(), o);
      ADD_FAILURE() << "accepted two-row cells: " << expected;
    } catch (const std::invalid_argument& error) {
      const std::string what = error.what();
      EXPECT_NE(what.find("multi-row"), std::string::npos) << what;
      EXPECT_NE(what.find(expected), std::string::npos) << what;
    }
  }
}

TEST(Placement, DedicatedTallSitesUseTheBaseRowsFromTimingSeedThroughLegalization) {
  for (const unsigned first : {0u, 2u}) {
    SCOPED_TRACE(first);
    Two_row_chain chain("unused_tall", 4,
                        {
                            {first, "four_high"},
                            {    1,  "two_high"}
    });
    auto& options = chain.options;
    const auto base = physical::read_lef(chain.lefs);
    const auto& inv = base.macros.at("sky130_fd_sc_hd__inv_1");
    auto two = row_template(inv, 0, 2), four = row_template(inv, 0, 4);
    two.site = "double_site";
    four.site = "quad_site";
    const auto sites = options.output_dir + "_sites.lef";
    std::ofstream(sites) << R"(VERSION 5.8 ;
SITE double_site
 CLASS CORE ; SYMMETRY Y ; SIZE 0.46 BY 5.44 ;
END double_site
SITE quad_site
 CLASS CORE ; SYMMETRY Y ; SIZE 0.46 BY 10.88 ;
END quad_site
END LIBRARY
)";
    options.lefs.push_back(sites);
    const auto cells = options.output_dir + "_cells.lef";
    std::ofstream(cells) << physical::write_lef_macros(
        {
            { "two_high",  two},
            {"four_high", four}
    },
        base.dbu);
    options.lefs.push_back(cells);
    const auto tech = physical::read_lef(options.lefs);
    auto seed = options;
    seed.timing_seed = true;
    seed.output_dir += "_seed";
    const auto timed = place(*chain.graph, chain.next_flat(), seed);
    EXPECT_NE(timed.parasitics, nullptr);
    const auto placed = place(*chain.graph, chain.next_flat(), options);
    ASSERT_GE(placed.floorplan.rows.size(), 4u);
    for (const auto& row : placed.floorplan.rows) {
      EXPECT_EQ(row.site, "unithd");
    }
    EXPECT_NO_THROW(check_legality(tech, placed.floorplan));
    rapidjson::Document qor;
    qor.Parse(placed.qor.c_str());
    ASSERT_TRUE(qor.HasMember("multirow"));
    EXPECT_EQ(qor["multirow"]["cells"].GetUint64(), 2u);
  }
}

TEST(Placement, LibraryMultirowCellsDeferLegalizationToTheFinalStage) {
  Two_row_chain chain("library_double_height");
  auto& options = chain.options;
  auto macro = options;
  macro.completed_stage = Placement_stage::macro;
  macro.macro_legalize_cells = true;
  try {
    (void)place(*chain.graph, chain.next_flat(), macro);
    ADD_FAILURE() << "accepted library multi-row cells in macro-stage standard-cell legalization";
  } catch (const std::invalid_argument& error) {
    EXPECT_NE(std::string_view(error.what()).find("synth.place.macro.legalize_cells=false"), std::string_view::npos);
  }
  macro.macro_legalize_cells = false;
  EXPECT_NO_THROW((void)place(*chain.graph, chain.next_flat(), macro));

  const auto result = place(*chain.graph, chain.next_flat(), options);
  EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan));
  rapidjson::Document qor;
  qor.Parse(result.qor.c_str());
  ASSERT_TRUE(qor.HasMember("multirow"));
  EXPECT_EQ(qor["multirow"]["cells"].GetUint64(), 3U);
}

TEST(Placement, RouteHandoffSkipsAbacusForMixedCellHeights) {
  Two_row_chain chain("double_height", 6,
                      {
                          {2, "half_height"}
  });
  auto& options = chain.options;
  const auto tech = physical::read_lef(options.lefs);
  auto half = tech.macros.at("sky130_fd_sc_hd__inv_1");
  half.height /= 2;
  const auto half_lef = options.output_dir + "_half.lef";
  std::ofstream(half_lef) << physical::write_lef_macros(
      {
          {"half_height", half}
  },
      tech.dbu);
  options.lefs.push_back(half_lef);
  options.optimization_pending = true;
  options.route_handoff = Options{}.route_handoff;
  const auto placed = place(*chain.graph, chain.next_flat(), options);
  EXPECT_FALSE(placed.cells_legal);
  auto handoff = options;
  handoff.optimization_pending = false;
  handoff.restart_seed = std::make_shared<physical::Floorplan>(placed.floorplan);
  handoff.output_dir += "_handoff";
  const auto anchored = place(*chain.graph, chain.next_flat(), handoff);
  rapidjson::Document qor;
  qor.Parse(anchored.qor.c_str());
  ASSERT_TRUE(qor.HasMember("multirow"));
  EXPECT_EQ(qor["multirow"]["cells"].GetUint64(), 2U);
  EXPECT_FALSE(qor["cells_legalized"].GetBool());
  // Test a native row solve with just the unsupported half-height type.
  Two_row_chain fractional("unused_double_height", 3,
                           {
                               {1, "half_height"}
  });
  fractional.options.lefs.push_back(half_lef);
  fractional.options.optimization_pending = true;
  EXPECT_THROW((void)place(*fractional.graph, fractional.next_flat(), fractional.options), std::invalid_argument);
}

TEST(Placement, RouteHandoffKeepsMultirowAnchorsWhileMovingTies) {
  Two_row_chain chain("route_handoff_double_height");
  auto& options = chain.options;
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.route_handoff = true;
  const auto io = chain.graph->get_io();
  io->add_output("constant", 2);
  io->set_bits("constant", 1);
  gu::create_const(*chain.graph, *Dlop::create_integer(1)).connect_sink(chain.graph->get_output_pin("constant"));

  const auto result = place(*chain.graph, chain.next_flat(), options);
  EXPECT_FALSE(result.cells_legal);
  std::size_t anchored = 0;
  for (const auto& cell : result.floorplan.components) {
    if (cell.macro.starts_with("route_handoff_double_height")) {
      EXPECT_EQ(cell.place.status, physical::Status::PLACED) << cell.name;
      EXPECT_TRUE(std::ranges::any_of(result.floorplan.rows, [&](const auto& row) { return cell.place.y == row.y && (cell.place.x - row.x) % row.step == 0; }))
          << cell.name;
      ++anchored;
    }
  }
  EXPECT_EQ(anchored, 3U);
  EXPECT_TRUE(std::ranges::any_of(result.floorplan.components, [](const auto& cell) { return cell.name.starts_with("__place_tiehi"); }));
}

TEST(Placement, TwoRowPlacementsKeyTheCacheAndReuseItLegally) {
  const auto cache = std::string(std::getenv("TEST_TMPDIR")) + "/two_row_cache";
  const auto setup = [&](Two_row_chain& chain) {
    chain.options.row_access = physical::Row_access_convention{};
    chain.options.multirow_templates[kTwoRow] = {
        {physical::Row_access::horizontal, physical::Row_access::vertical},
        kTwoRowTwin
    };
    chain.options.multirow_templates[kTwoRowTwin] = {
        {physical::Row_access::horizontal, physical::Row_access::vertical},
        kTwoRow
    };
    chain.options.cache_dir = cache;
  };
  const auto environment = [&] {
    std::ifstream file(cache + "/placement.json");
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    rapidjson::Document doc;
    doc.Parse(text.c_str());
    return std::string(doc["environment"].GetString());
  };
  Two_row_chain chain(kTwoRow);
  setup(chain);
  const auto all = physical::read_lef(chain.options.lefs);
  size_t flipped = 0;  // two-row cells on FS starts over every run
  const auto expect_placed = [&](const Result& r, const char* what) {
    SCOPED_TRACE(what);
    EXPECT_NO_THROW(check_legality(all, r.floorplan));
    rapidjson::Document qor;
    qor.Parse(r.qor.c_str());
    EXPECT_NEAR(lef_hpwl_um(all, r.floorplan), qor["hpwl_um"].GetDouble(), 1e-6);
    std::map<std::string, std::string> instances;
    for (auto node : r.graph->body().nodes()) {
      if (const auto io = node.get_subnode_io()) {
        instances[std::string(node.get_name())] = io->get_name();
      }
    }
    for (const auto& c : r.floorplan.components) {
      if (c.macro == kTwoRow || c.macro == kTwoRowTwin) {
        const auto row = std::find_if(r.floorplan.rows.begin(), r.floorplan.rows.end(), [&](const auto& x) { return x.y == c.place.y; });
        ASSERT_NE(row, r.floorplan.rows.end()) << c.name;
        EXPECT_EQ(c.place.orientation, row->orientation) << c.name;
        // A restored placement still takes the template of its start row.
        const bool fs = row->orientation == physical::Orientation::FS;
        flipped += fs;
        EXPECT_EQ(c.macro, fs ? kTwoRowTwin : kTwoRow) << c.name;
        EXPECT_EQ(instances.at(c.name), c.macro) << c.name;
      }
    }
  };
  expect_placed(place(*chain.graph, chain.next_flat(), chain.options), "cold");
  const auto key = environment();
  expect_placed(place(*chain.graph, chain.next_flat(), chain.options), "warm");
  EXPECT_EQ(environment(), key);
  // A design edit keeps the key, but the cached reference would re-place it
  // through single-row ECO legalization: two-row cells place cold instead.
  Two_row_chain edited(kTwoRow, 14);
  setup(edited);
  const auto changed = place(*edited.graph, edited.next_flat(), edited.options);
  expect_placed(changed, "edited");
  EXPECT_EQ(environment(), key);
  rapidjson::Document qor;
  qor.Parse(changed.qor.c_str());
  EXPECT_FALSE(qor["eco"]["used"].GetBool());
  ASSERT_TRUE(qor.HasMember("multirow"));
  EXPECT_EQ(qor["multirow"]["cells"].GetUint64(), 4U);
  // The row-access convention and the templates are part of the key.
  auto renamed = chain.options;
  renamed.row_access->name = "owner";
  expect_placed(place(*chain.graph, chain.next_flat(), renamed), "renamed convention");
  const auto renamed_key = environment();
  EXPECT_NE(renamed_key, key);
  auto templated = chain.options;
  templated.multirow_templates["two_row_other"] = {
      {physical::Row_access::vertical, physical::Row_access::horizontal}
  };
  expect_placed(place(*chain.graph, chain.next_flat(), templated), "another template");
  const auto templated_key = environment();
  EXPECT_NE(templated_key, key);
  EXPECT_NE(templated_key, renamed_key);
}

TEST(Placement, ARestoredPlacementTakesTheRailTemplateOfItsRows) {
  // The netlist instantiates t0 only. A cold run anchors the twin on FS
  // starts; a warm run restores those poses from the cache and must derive
  // the twin again from the rows, in the floorplan and the netlist.
  Two_row_chain chain(kTwoRow, 40);
  auto& options = chain.options;
  options.row_access = physical::Row_access_convention{};
  for (const auto& [master, twin] : {
           std::pair{std::string(kTwoRow),          kTwoRowTwin},
           {         kTwoRowTwin, std::string(kTwoRow)}
  }) {
    options.multirow_templates[master] = {
        {physical::Row_access::horizontal, physical::Row_access::vertical},
        twin
    };
  }
  options.utilization = .4;
  options.output_dir += "_restored";
  options.cache_dir = std::string(std::getenv("TEST_TMPDIR")) + "/two_row_rail_cache";
  std::filesystem::create_directories(options.cache_dir);
  const auto all = physical::read_lef(options.lefs);
  const auto expect_templates = [&](const Result& r) {
    EXPECT_NO_THROW(check_legality(all, r.floorplan));
    std::map<std::string, std::string> instances;
    for (auto node : r.graph->body().nodes()) {
      if (const auto io = node.get_subnode_io()) {
        instances[std::string(node.get_name())] = io->get_name();
      }
    }
    size_t flipped = 0;
    for (const auto& c : r.floorplan.components) {
      if (c.macro == kTwoRow || c.macro == kTwoRowTwin) {
        const bool fs = c.place.orientation == physical::Orientation::FS;
        flipped += fs;
        EXPECT_EQ(c.macro, fs ? kTwoRowTwin : kTwoRow) << c.name;
        EXPECT_EQ(instances.at(c.name), c.macro) << c.name;
      }
    }
    return flipped;
  };
  const auto cold = place(*chain.graph, chain.next_flat(), options);
  ASSERT_GT(expect_templates(cold), 0U);
  const auto warm = place(*chain.graph, chain.next_flat(), options);
  rapidjson::Document qor;
  qor.Parse(warm.qor.c_str());
  EXPECT_TRUE(qor["incremental"]["hit"].GetBool());
  EXPECT_EQ(expect_templates(warm), expect_templates(cold));
  EXPECT_EQ(warm.floorplan.components, cold.floorplan.components);
}

TEST(Placement, LibraryTwoRowCellsCanPassThroughProvisionalEdits) {
  Two_row_chain chain("lib_two_row");
  auto& options = chain.options;
  options.route_handoff = true;
  options.optimization_pending = true;
  const auto initial = place(*chain.graph, chain.next_flat(), options);
  ASSERT_FALSE(initial.cells_legal);
  auto eco = options;
  eco.previous = std::make_shared<physical::Floorplan>(initial.floorplan);
  eco.changed_cells = {"c1"};
  eco.legalize_cells = true;
  eco.output_dir += "_eco";
  const auto edited = place(*chain.graph, chain.next_flat(), eco);
  EXPECT_FALSE(edited.cells_legal);
  options.optimization_pending = false;
  options.restart_seed = std::make_shared<physical::Floorplan>(edited.floorplan);
  options.output_dir += "_handoff";
  const auto anchored = place(*chain.graph, chain.next_flat(), options);
  rapidjson::Document qor;
  qor.Parse(anchored.qor.c_str());
  ASSERT_TRUE(qor.HasMember("multirow"));
  EXPECT_EQ(qor["multirow"]["cells"].GetUint64(), 3U);
  EXPECT_FALSE(qor["cells_legalized"].GetBool());
}

TEST(Placement, ResynthesisRestartSeedsCoordinatesWithoutLockingCellsOrMacros) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "restart_seed";
  std::filesystem::create_directories(root);
  std::ifstream lef_input("inou/lefdef/tests/data/sky130hd.lef");
  std::string lef{std::istreambuf_iterator<char>(lef_input), {}};
  // Use one tiny BLOCK master and two CORE cells so both movable paths run.
  lef.replace(lef.find("CLASS CORE"), std::string("CLASS CORE").size(), "CLASS BLOCK");
  const auto lef_path = (root / "macro.lef").string();
  std::ofstream(lef_path) << lef;
  hhds::GraphLibrary source;
  auto io = source.create_io("restart_seed");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (int i = 0; i < 3; ++i) {
    const auto master = i ? "sky130_fd_sc_hd__buf_1" : "sky130_fd_sc_hd__inv_1";
    auto cell_io = source.find_io(master);
    if (!cell_io) {
      cell_io = source.create_io(master);
      cell_io->add_input("A", 0);
      cell_io->add_output(i ? "X" : "Y", 0);
    }
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(cell_io);
    cell.set_name("cell" + std::to_string(i));
    cell.create_sink_pin("A").connect_driver(signal);
    signal = cell.create_driver_pin(i ? "X" : "Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", lef_path};
  options.output_dir = (root / "cold").string();
  options.core = {0, 0, 100, 100};
  options.iterations = 0;
  options.full = false;
  hhds::GraphLibrary cold_library;
  auto frame = place(*graph, cold_library, options).floorplan;
  ASSERT_EQ(frame.components.size(), 3);
  for (size_t i = 0; i < frame.components.size(); ++i) {
    auto& cell = frame.components[i];
    cell.place.x = 10000 + i * 20000;
    cell.place.y = 15000 + i * 10000;
    // A previous frame may have locked macros; its status is not inherited.
    cell.place.status = Ann_place::Status::FIXED;
  }
  const auto first = frame.components[0], second = frame.components[1];
  frame.components.pop_back();  // Simulates a newly created mapped cell.
  options.restart_seed = std::make_shared<physical::Floorplan>(frame);
  options.output_dir = (root / "restart").string();
  hhds::GraphLibrary restart_library;
  const auto seeded = place(*graph, restart_library, options);
  for (const auto& old : {first, second}) {
    const auto now
        = std::find_if(seeded.floorplan.components.begin(), seeded.floorplan.components.end(), [&](const auto& cell) { return cell.name == old.name; });
    ASSERT_NE(now, seeded.floorplan.components.end());
    EXPECT_EQ(now->place.x, old.place.x);
    EXPECT_EQ(now->place.y, old.place.y);
    EXPECT_NE(now->place.status, Ann_place::Status::FIXED);
    EXPECT_NE(now->place.status, Ann_place::Status::LOCKED);
  }
  std::ifstream report_file(options.output_dir + "/restart_seed.json");
  const std::string text{std::istreambuf_iterator<char>(report_file), {}};
  rapidjson::Document report;
  report.Parse(text.c_str());
  ASSERT_FALSE(report.HasParseError());
  EXPECT_TRUE(report["coordinates_only"].GetBool());
  EXPECT_EQ(report["reused_movable_cells"].GetUint64(), 2);
  EXPECT_EQ(report["reused_movable_macros"].GetUint64(), 1);
  EXPECT_EQ(report["new_movable_cells"].GetUint64(), 1);
  options.iterations = 20;
  options.output_dir = (root / "continue").string();
  hhds::GraphLibrary moving_library;
  const auto moved = place(*graph, moving_library, options);
  for (const auto& old : {first, second}) {
    const auto now
        = std::find_if(moved.floorplan.components.begin(), moved.floorplan.components.end(), [&](const auto& cell) { return cell.name == old.name; });
    ASSERT_NE(now, moved.floorplan.components.end());
    EXPECT_TRUE(now->place.x != old.place.x || now->place.y != old.place.y) << old.name;
  }

  // Resynthesis can change the automatically sized die. Old edge coordinates
  // must not become interior IO seeds in the new frame.
  auto resized_seed = std::make_shared<physical::Floorplan>(*options.restart_seed);
  for (auto& terminal : resized_seed->terminals) {
    terminal.x = resized_seed->die.xh;
    terminal.y = (resized_seed->die.yl + resized_seed->die.yh) / 2;
  }
  options.restart_seed = resized_seed;
  options.iterations = 0;
  options.core = {0, 0, 200, 200};
  options.output_dir = (root / "resized").string();
  hhds::GraphLibrary resized_library;
  const auto resized = place(*graph, resized_library, options);
  ASSERT_NE(resized.floorplan.die, frame.die);
  ASSERT_FALSE(resized.floorplan.terminals.empty());
  for (const auto& terminal : resized.floorplan.terminals) {
    const auto& die = resized.floorplan.die;
    EXPECT_TRUE(terminal.x == die.xl || terminal.x == die.xh || terminal.y == die.yl || terminal.y == die.yh)
        << terminal.name << " at " << terminal.x << "," << terminal.y;
  }

  // Project two distinct positions. Scaling an old track center to a
  // larger edge without snapping can leave a pin with no routing access.
  ASSERT_EQ(resized_seed->terminals.size(), 2U);
  auto& bottom = resized_seed->terminals.front();
  bottom.x = (resized_seed->die.xl + resized_seed->die.xh) / 2;
  bottom.y = resized_seed->die.yl;
  auto routed = options;
  routed.route_handoff = true;
  routed.output_dir = (root / "resized_tracks").string();
  hhds::GraphLibrary track_library;
  const auto snapped = place(*graph, track_library, routed);
  ASSERT_EQ(snapped.floorplan.terminals.size(), 2U);
  for (const auto& terminal : snapped.floorplan.terminals) {
    const bool vertical = terminal.name == bottom.name;
    EXPECT_EQ(vertical ? terminal.y : terminal.x, vertical ? snapped.floorplan.die.yl : snapped.floorplan.die.xh);
    ASSERT_EQ(terminal.shapes.size(), 1U);
    const auto& layer = terminal.shapes.front().layer;
    EXPECT_EQ(layer, vertical ? "met2" : "met1");
    const auto coordinate = vertical ? terminal.x : terminal.y;
    EXPECT_TRUE(std::ranges::any_of(snapped.floorplan.tracks,
                                    [&](const auto& track) {
                                      const auto delta = coordinate - track.start;
                                      return track.layer == layer && track.axis == (vertical ? "X" : "Y") && track.step > 0 && delta >= 0
                                             && delta % track.step == 0 && delta / track.step < track.count;
                                    }))
        << terminal.name << " at " << coordinate;
  }

  // Resynthesis can restart on exactly the same die with only the coordinates
  // of the assigned pins. The initial left/right layers do not describe a
  // bottom-edge pin, even if its coordinate is already on the correct track.
  auto same_die = std::make_shared<physical::Floorplan>(snapped.floorplan);
  for (auto& terminal : same_die->terminals) {
    terminal.shapes.clear();
  }
  routed.restart_seed = same_die;
  routed.output_dir = (root / "same_die").string();
  hhds::GraphLibrary same_library;
  const auto restarted = place(*graph, same_library, routed);
  ASSERT_EQ(restarted.floorplan.die, same_die->die);
  ASSERT_EQ(restarted.floorplan.terminals.size(), snapped.floorplan.terminals.size());
  for (size_t i = 0; i < same_die->terminals.size(); ++i) {
    const auto& pin = restarted.floorplan.terminals[i];
    const auto& old = snapped.floorplan.terminals[i];
    EXPECT_EQ(pin.name, old.name);
    EXPECT_EQ(pin.x, old.x);
    EXPECT_EQ(pin.y, old.y);
    ASSERT_EQ(pin.shapes.size(), 1U);
    EXPECT_EQ(pin.shapes.front().layer, old.shapes.front().layer);
  }

  // A macro solve supersedes the seed's cells but keeps its IOs (taken before
  // planning): the report counts them.
  options.restart_seed = std::make_shared<physical::Floorplan>(frame);
  options.core = {0, 0, 100, 100};
  options.macro_mode = "h2d";
  options.full = true;
  options.output_dir = (root / "macro_solved").string();
  hhds::GraphLibrary solved_library;
  place(*graph, solved_library, options);
  std::ifstream solved_file(options.output_dir + "/restart_seed.json");
  const std::string solved_text{std::istreambuf_iterator<char>(solved_file), {}};
  rapidjson::Document solved;
  solved.Parse(solved_text.c_str());
  ASSERT_FALSE(solved.HasParseError()) << solved_text;
  EXPECT_TRUE(solved["superseded_by_macro_solve"].GetBool()) << solved_text;
  EXPECT_EQ(solved["reused_movable_cells"].GetUint64(), 0U);
  EXPECT_EQ(solved["reused_ios"].GetUint64(), frame.terminals.size()) << solved_text;
  EXPECT_GT(frame.terminals.size(), 0U);
}
TEST(Placement, MacroCellWorkCanBeDeferredWithoutSkippingGpTimingOrFinalLegalization) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "macro_detail";
  std::filesystem::create_directories(root);
  std::ifstream lef_input("inou/lefdef/tests/data/sky130hd.lef");
  std::string lef{std::istreambuf_iterator<char>(lef_input), {}};
  lef.replace(lef.find("CLASS CORE"), std::string("CLASS CORE").size(), "CLASS BLOCK");
  const auto lef_path = (root / "macro.lef").string();
  std::ofstream(lef_path) << lef;
  hhds::GraphLibrary source;
  auto io = source.create_io("macro_detail");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (int i = 0; i < 3; ++i) {
    const auto master = i ? "sky130_fd_sc_hd__buf_1" : "sky130_fd_sc_hd__inv_1";
    auto cell_io = source.find_io(master);
    if (!cell_io) {
      cell_io = source.create_io(master);
      cell_io->add_input("A", 0);
      cell_io->add_output(i ? "X" : "Y", 0);
    }
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(cell_io);
    cell.set_name("cell" + std::to_string(i));
    livehd::graph_util::Color_group::set(cell, "macro_detail_group");
    cell.create_sink_pin("A").connect_driver(signal);
    signal = cell.create_driver_pin(i ? "X" : "Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  for (const auto& [detail, independent, legalize, terminal, fp] : {
           std::tuple{ true, false,  true, false, false},
           std::tuple{false, false,  true, false, false},
           std::tuple{false,  true,  true, false, false},
           std::tuple{false,  true, false, false, false},
           std::tuple{false,  true, false,  true, false},
           std::tuple{false,  true, false,  true,  true}
  }) {
    auto options = plain_options();
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", lef_path};
    options.output_dir = (root
                          / (fp            ? "fp_macro_only_terminal"
                             : terminal    ? "macro_only_terminal"
                             : !legalize   ? "macro_only"
                             : detail      ? "enabled"
                             : independent ? "independent"
                                           : "disabled"))
                             .string();
    options.core = {0, 0, 30, 30};
    options.density = .5;
    options.macro_filler_fraction = .125;
    options.macro_fill_cell_space = true;
    options.iterations = 20;
    options.bins = 2;
    options.fp_place = options.fp_colors = fp;
    options.fp_auto = false;
    options.fp_color_minimum = 0;
    options.fp_iterations = 20;
    options.fp_timing_interval = 10;
    options.macro_cell_density_weight = fp ? 2 : 0;
    options.local_density_bins = 8;
    options.snapshots = true;
    options.final_cells = true;
    options.macro_detailed_place = detail;
    options.macro_legalize_cells = legalize;
    options.optimization_pending = !terminal;
    options.final_independent_timing = independent;
    options.macro_timing_interval = 10;
    options.net_weights["cell0:Y"] = 2;
    options.final_timing_start = 0;  // Short fixture: exercise in-loop timing.
    bool macro_complete = false, checked_final_weights = false;
    double macro_weight = 0;
    unsigned macro_timing_calls = 0;
    unsigned source_releases = 0;
    options.fp_evaluate = [&](const Result& checkpoint) {
      if (!macro_complete) {
        ++macro_timing_calls;
      }
      if (macro_complete && !checked_final_weights) {
        EXPECT_DOUBLE_EQ(checkpoint.net_weights.at("cell0:Y"), independent ? 2 : macro_weight);
        checked_final_weights = true;
      }
      Timing_feedback timing;
      timing.pin("cell1:A").slack = -10;
      return timing;
    };
    physical::Floorplan macro_frame;
    options.after_stage = [&](Placement_stage stage, const Result& result) {
      EXPECT_EQ(source_releases, stage == Placement_stage::final ? 1U : 0U);
      if (stage == Placement_stage::final || (stage == Placement_stage::macro && legalize)) {
        EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan));
      }
      if (stage == Placement_stage::macro) {
        EXPECT_GE(macro_timing_calls, 2);  // In-loop timing remains enabled.
        EXPECT_EQ(bool(result.macro_gp_timing), !legalize);
        rapidjson::Document q;
        q.Parse(result.qor.c_str());
        EXPECT_EQ(q["cells_legalized"].GetBool(), legalize);
        EXPECT_DOUBLE_EQ(q["macro_filler_fraction"].GetDouble(), .125);
        EXPECT_TRUE(q["macro_fill_cell_space"].GetBool());
        if (!legalize && result.macro_gp_timing) {
          EXPECT_NE(result.macro_gp_timing->parasitics, nullptr);
        }
        macro_frame = result.floorplan;
        macro_weight = result.net_weights.at("cell0:Y");
        EXPECT_GT(macro_weight, 1);  // above the median-1 weight of rank criticality
        macro_complete = true;
      }
      return false;
    };
    hhds::GraphLibrary placed;
    const auto result = place(*graph, placed, options, [&] { ++source_releases; });
    EXPECT_EQ(source_releases, 1U);
    rapidjson::Document final_qor;
    final_qor.Parse(result.qor.c_str());
    EXPECT_DOUBLE_EQ(final_qor["macro_filler_fraction"].GetDouble(), 0);
    EXPECT_FALSE(final_qor["macro_fill_cell_space"].GetBool());
    EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan));
    ASSERT_FALSE(macro_frame.components.empty());
    EXPECT_TRUE(checked_final_weights);
    EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/macro/after_legalization.def"));
    EXPECT_EQ(std::filesystem::exists(options.output_dir + "/macro/after_detailed.def"), detail);
    EXPECT_EQ(std::filesystem::exists(options.output_dir + "/after_detailed.def"), !terminal);
    EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/after_legalization.def"));
    std::ifstream seed_file(options.output_dir + "/restart_seed.json");
    ASSERT_TRUE(seed_file);
    const std::string seed_text{std::istreambuf_iterator<char>(seed_file), {}};
    rapidjson::Document seed;
    seed.Parse(seed_text.c_str());
    ASSERT_FALSE(seed.HasParseError());
    EXPECT_TRUE(seed["coordinates_only"].GetBool());
    EXPECT_EQ(seed["reused_movable_cells"].GetUint64(), 2U);
    EXPECT_EQ(seed["reused_movable_macros"].GetUint64(), 0U);
    EXPECT_EQ(seed["new_movable_cells"].GetUint64(), 0U);
    if (fp) {
      const auto read_report = [&](const std::string& name) {
        std::ifstream file(options.output_dir + "/" + name);
        const std::string text{std::istreambuf_iterator<char>(file), {}};
        rapidjson::Document report;
        report.Parse(text.c_str());
        return report;
      };
      auto fp_report = read_report("macro/fp_place.json");
      ASSERT_FALSE(fp_report.HasParseError());
      EXPECT_TRUE(fp_report["fixed_targets_enabled"].GetBool());
      auto macro_gp = read_report("macro/gp_history.json");
      auto final_gp = read_report("gp_history.json");
      ASSERT_FALSE(macro_gp.HasParseError());
      ASSERT_FALSE(final_gp.HasParseError());
      EXPECT_DOUBLE_EQ(macro_gp["macro_cell_density_weight"].GetDouble(), 2);
      EXPECT_DOUBLE_EQ(final_gp["macro_cell_density_weight"].GetDouble(), 0);
    }
    const auto handoff = physical::read_def(options.output_dir + "/macro/fixed.def");
    EXPECT_EQ(handoff.components.size(), detail ? 3 : 1);
    EXPECT_EQ(result.floorplan.components.size(), 3);
    if (!detail) {
      EXPECT_TRUE(handoff.nets.empty());
    }
    const auto before = std::find_if(macro_frame.components.begin(), macro_frame.components.end(), [](const auto& c) { return c.name == "cell0"; });
    const auto after = std::find_if(result.floorplan.components.begin(), result.floorplan.components.end(), [](const auto& c) { return c.name == "cell0"; });
    ASSERT_NE(before, macro_frame.components.end());
    ASSERT_NE(after, result.floorplan.components.end());
    EXPECT_EQ(before->place.x, after->place.x);
    EXPECT_EQ(before->place.y, after->place.y);
    EXPECT_EQ(before->place.orientation, after->place.orientation);
  }
}
// The macro channel is a clear spacing between macro bodies, rounded up only to the manufacturing grid.
TEST(Placement, MacroChannelLegalityUsesManufacturingGridClearance) {
  auto tech = physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  physical::Macro block;
  block.klass = "BLOCK";
  block.width = 1.38;
  block.height = 2.72;
  tech.macros.emplace("channel_ram", block);
  const auto sw = std::llround(tech.sites.at("unithd").width * tech.dbu);
  const auto rh = std::llround(tech.sites.at("unithd").height * tech.dbu);
  physical::Floorplan fp;
  for (int r = 0; r < 6; ++r) {
    fp.rows.push_back({"r" + std::to_string(r), "unithd", 0, r * rh, 20, sw, r % 2 ? Ann_place::Orientation::FS : Ann_place::Orientation::N});
  }
  // Two bodies dx/dy DBU apart: side by side (stacked=false) or stacked.
  const auto pair = [&](bool stacked, int64_t gap) {
    fp.components.clear();
    for (int i = 0; i < 2; ++i) {
      physical::Component c;
      c.name = "m" + std::to_string(i);
      c.macro = "channel_ram";
      c.place = Ann_place(sw + (stacked ? 0 : i * (1380 + gap)), rh + (stacked ? i * (2720 + gap) : 0), 1380, 2720);
      c.place.status = Ann_place::Status::PLACED;
      fp.components.push_back(c);
    }
  };
  tech.manufacturing_grid = 0;  // one-DBU grid: 0.001 um is one DBU exactly
  for (const bool stacked : {true, false}) {
    pair(stacked, 1);
    EXPECT_NO_THROW(check_legality(tech, fp, 0, 0, .001, .001));
    pair(stacked, 0);
    EXPECT_THROW(check_legality(tech, fp, 0, 0, .001, .001), std::runtime_error);
    EXPECT_NO_THROW(check_legality(tech, fp));  // the low-level default still has no channel
  }
  // Halos still dominate when both exceed the channel.
  pair(true, 1);
  EXPECT_THROW(check_legality(tech, fp, .46, 2.72, .001, .001), std::runtime_error);
  pair(true, 2 * rh);
  EXPECT_NO_THROW(check_legality(tech, fp, .46, 2.72, .001, .001));
  // A larger y channel never forces a full row: 0.1 um stacked is legal at exactly 100 DBU.
  pair(true, 100);
  EXPECT_NO_THROW(check_legality(tech, fp, 0, 0, .001, .1));
  pair(true, 99);
  EXPECT_THROW(check_legality(tech, fp, 0, 0, .001, .1), std::runtime_error);
  // Options-level auto: no obstructed layer, so one manufacturing grid; touching macros are illegal.
  auto options = plain_options();
  options.halo_x = options.halo_y = 0;
  pair(true, 0);
  EXPECT_THROW(check_legality(tech, fp, options), std::runtime_error);
  pair(true, 1);
  EXPECT_NO_THROW(check_legality(tech, fp, options));
  auto& ram = tech.macros.at("channel_ram");
  ram.blocked_layers.insert("met1");
  ram.obstructions = {
      {"met1", {0, 0, ram.width, ram.height}, {physical::Obstruction_rule::spacing, 0}}
  };
  EXPECT_NO_THROW(check_legality(tech, fp, options));
  ram.obstructions.front().obstruction_rule.microns = .25;
  pair(true, 249);
  EXPECT_THROW(check_legality(tech, fp, options), std::runtime_error);
  pair(true, 250);
  EXPECT_NO_THROW(check_legality(tech, fp, options));
  // Explicit channels round up to the LEF manufacturing grid only.
  tech.manufacturing_grid = .005;
  options.macro_channel = std::pair{.001, .001};
  pair(true, 4);
  EXPECT_THROW(check_legality(tech, fp, options), std::runtime_error);
  pair(true, 5);
  EXPECT_NO_THROW(check_legality(tech, fp, options));
}
// Placement keeps two macros apart by the channel without rounding it to a row.
TEST(Placement, MacroChannelSeparatesPlacedMacros) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "macro_channel";
  std::filesystem::create_directories(root);
  const auto lef = root / "macros.lef";
  std::ofstream output(lef);
  output << "VERSION 5.8 ;\n";
  for (const auto* name : {"lower_ram", "upper_ram"}) {
    output << "MACRO " << name << R"(
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ;
 PIN A
 DIRECTION INPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END Y
 OBS LAYER met1 ; RECT 0 0 1.38 2.72 ; END
END )" << name
           << '\n';
  }
  output << "END LIBRARY\n";
  output.close();
  struct Case {
    const char* name;
    std::optional<std::pair<double, double>> channel;
    int64_t expected_dbu;
  };
  // auto: met1 obstruction, whose minimum spacing is 0.14 um; 0.001 rounds up to the 0.005 um grid.
  for (const auto& [name, channel, expected] : {
           Case{    "auto",          std::nullopt, 140},
           Case{"explicit", std::pair{.001, .001},   5}
  }) {
    hhds::GraphLibrary source;
    auto io = source.create_io("macro_channel");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto signal = graph->get_input_pin("a");
    gu::set_bits(signal, 1);
    for (const auto* master_name : {"lower_ram", "upper_ram"}) {
      auto master = source.create_io(master_name);
      master->add_input("A", 0);
      master->add_output("Y", 0);
      auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
      cell.set_subnode(master);
      cell.set_name(master_name);
      cell.create_sink_pin("A").connect_driver(signal);
      signal = cell.create_driver_pin("Y");
      gu::set_bits(signal, 1);
    }
    graph->get_output_pin("y").connect_driver(signal);
    auto options = plain_options();
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef.string()};
    options.output_dir = (root / name).string();
    // Six sites by three rows: the macros only separate in y, and any legal y gap is below one row.
    options.core = {0, 0, 2.76, 8.16};
    options.iterations = 100;
    options.bins = 8;
    options.macro_channel = channel;
    hhds::GraphLibrary placed;
    const auto result = place(*graph, placed, options);
    const auto tech = physical::read_lef(options.lefs);
    EXPECT_NO_THROW(check_legality(tech, result.floorplan, options)) << name;
    rapidjson::Document qor;
    qor.Parse(result.qor.c_str());
    ASSERT_TRUE(qor.HasMember("macro_channel")) << name;
    EXPECT_EQ(qor["macro_channel"]["x_dbu"].GetInt64(), expected) << name;
    EXPECT_EQ(qor["macro_channel"]["y_dbu"].GetInt64(), expected) << name;
    EXPECT_EQ(qor["macro_channel"]["auto"].GetBool(), !channel) << name;
    std::vector<Ann_place> macros;
    for (const auto& c : result.floorplan.components) {
      if (c.macro.ends_with("_ram")) {
        macros.push_back(c.place);
      }
    }
    ASSERT_EQ(macros.size(), 2u);
    const auto& a = macros[0];
    const auto& b = macros[1];
    const auto gap_x = std::max(b.x - (a.x + a.width), a.x - (b.x + b.width));
    const auto gap_y = std::max(b.y - (a.y + a.height), a.y - (b.y + b.height));
    const auto rh = std::llround(tech.sites.at("unithd").height * tech.dbu);
    // The core is too narrow for a side-by-side channel, so y separates them (stacked or diagonal).
    EXPECT_LE(gap_x, 0) << name;
    EXPECT_GE(gap_y, expected) << name;
    EXPECT_LT(gap_y, rh) << name;
  }
}
// macro.pdn=auto never turns a power-grid channel the core cannot hold into a failure. A vertical-like stack (the
// vertical power-grid profile comes from the policy LEF) needs 6.79 um between macros side by side and 35.94 um
// (any phase) / 23.94 um (aligned) between stacked ones. A wide and a tall macro in a 40 x 119 um core pass the
// necessary area/axis check at the gap level, yet with the gap channel they fit neither side by side nor stacked:
// macro legalization fails, auto retries with the aligned channel (where the pair can stack) and then the metal
// channel, and reports the degradation.
// Shrinking the core so neither PDN level can fit skips them without a legalization attempt. An explicit
// macro.pdn=gap keeps the requirement and fails with a message naming it.
TEST(Placement, MacroPdnAutoDegradesWhenTheChannelCannotBeLegalized) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "macro_pdn_degrade";
  std::filesystem::create_directories(root);
  const auto lef = root / "vertical_like.lef";
  std::ofstream output(lef);
  output << "VERSION 5.8 ;\nUNITS\n DATABASE MICRONS 2000 ;\nEND UNITS\nMANUFACTURINGGRID 0.005 ;\n";
  for (int i = 1; i <= 7; ++i) {
    const auto spacing = i == 7 ? .4 : (i >= 4 ? .27 : .07);
    output << std::format("LAYER metal{0}\n TYPE ROUTING ;\n DIRECTION {1} ;\n PITCH {2} ;\n WIDTH {3} ;\n SPACING {3} ;\nEND metal{0}\n", i,
                          i % 2 ? "HORIZONTAL" : "VERTICAL", 4 * spacing, spacing);
  }
  output << physical::fixture::properties(physical::fixture::vertical);
  output << "SITE vertical_row\n CLASS CORE ; SYMMETRY Y ; SIZE 0.19 BY 1.4 ;\nEND "
            "vertical_row\n";
  for (const auto& [name, w, h] : {
           std::tuple{"wide_ram", 24., 20.},
           std::tuple{"tall_ram",  6., 40.}
  }) {
    output << std::format(R"(MACRO {0}
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE {1} BY {2} ; SYMMETRY X Y ;
 PIN A
  DIRECTION INPUT ; PORT LAYER metal2 ; RECT 0.1 0.1 0.3 0.3 ; END
 END A
 PIN Y
  DIRECTION OUTPUT ; PORT LAYER metal2 ; RECT 0.5 0.1 0.7 0.3 ; END
 END Y
 PIN VDD
  DIRECTION INOUT ; USE POWER ; PORT LAYER metal4 ; RECT 3.64 2.1 3.92 {3} ; END
 END VDD
 PIN VSS
  DIRECTION INOUT ; USE GROUND ; PORT LAYER metal4 ; RECT 1.96 2.1 2.24 {3} ; END
 END VSS
 OBS LAYER metal1 ; RECT 0 0 {1} {2} ; LAYER metal2 ; RECT 0 0.5 {1} {2} ; LAYER metal3 ; RECT 0 0 {1} {2} ; END
END {0}
)",
                          name, w, h, h - 2.1);
  }
  output << "END LIBRARY\n";
  output.close();
  const auto run = [&](const std::string& name, const std::string& pdn, double core_h) {
    hhds::GraphLibrary source;
    auto io = source.create_io("macro_pdn");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto signal = graph->get_input_pin("a");
    gu::set_bits(signal, 1);
    for (const auto* master_name : {"wide_ram", "tall_ram"}) {
      auto master = source.create_io(master_name);
      master->add_input("A", 0);
      master->add_output("Y", 0);
      auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
      cell.set_subnode(master);
      cell.set_name(master_name);
      cell.create_sink_pin("A").connect_driver(signal);
      signal = cell.create_driver_pin("Y");
      gu::set_bits(signal, 1);
    }
    graph->get_output_pin("y").connect_driver(signal);
    auto options = plain_options();
    options.lefs = {lef.string()};
    options.output_dir = (root / name).string();
    options.core = {0, 0, 40, core_h};
    options.iterations = 100;
    options.bins = 8;
    options.macro_pdn = pdn;
    // The synthetic stack has no layer RC.
    options.resistance_ohm_um = 1;
    options.capacitance_ff_um = .2;
    hhds::GraphLibrary placed;
    auto result = place(*graph, placed, options);
    EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan, options)) << name;
    rapidjson::Document qor;
    qor.Parse(result.qor.c_str());
    return qor;
  };
  const auto levels = [](const rapidjson::Document& qor) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& a : qor["macro_pdn"]["attempts"].GetArray()) {
      out.emplace_back(a["level"].GetString(), a["result"].GetString());
    }
    return out;
  };
  using Attempts = std::vector<std::pair<std::string, std::string>>;
  {
    const auto qor = run("retry", "auto", 119);
    ASSERT_TRUE(qor.HasMember("macro_pdn"));
    EXPECT_STREQ(qor["macro_pdn"]["requested"].GetString(), "auto");
    EXPECT_TRUE(qor["macro_pdn"]["degraded"].GetBool());
    // The heuristic legalizer decides whether the aligned channel already stacks the pair; either way the gap level
    // failed first and a weaker level was kept.
    const std::string used = qor["macro_pdn"]["used_level"].GetString();
    EXPECT_TRUE(used == "align" || used == "off") << used;
    const auto tried = levels(qor);
    ASSERT_GE(tried.size(), 2u);
    EXPECT_EQ(tried.front(), (std::pair<std::string, std::string>{"gap", "legalization_failed"}));
    EXPECT_EQ(tried.back(), (std::pair<std::string, std::string>{used, "used"}));
    if (used == "align") {
      EXPECT_NEAR(qor["macro_channel"]["y_um"].GetDouble(), 23.94, 1e-6);
    } else {
      EXPECT_LT(qor["macro_channel"]["y_um"].GetDouble(), 1);  // the metal-spacing channel
    }
  }
  {
    // 40 x 70 um: even the aligned channel cannot stack them (and they never fit side by side with the PDN x channel).
    const auto qor = run("skip", "auto", 70);
    EXPECT_STREQ(qor["macro_pdn"]["used_level"].GetString(), "off");
    EXPECT_EQ(levels(qor), (Attempts{
                               {  "gap", "infeasible"},
                               {"align", "infeasible"},
                               {  "off",       "used"}
    }));
    EXPECT_FALSE(qor["macro_pdn"]["active"].GetBool());
  }
  {
    const auto qor = run("roomy", "auto", 200);  // the gap channel fits: no degradation
    EXPECT_STREQ(qor["macro_pdn"]["used_level"].GetString(), "gap");
    EXPECT_FALSE(qor["macro_pdn"]["degraded"].GetBool());
    EXPECT_EQ(levels(qor), (Attempts{
                               {"gap", "used"}
    }));
  }
  try {
    run("strict", "gap", 119);
    ADD_FAILURE() << "explicit macro.pdn=gap must not degrade";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("macro.pdn=gap channel"), std::string::npos) << error.what();
  }
}
// LEF CLASS BLOCK SOFT blocks only have to be placed inside the core: they may
// overlap each other and hard macros, and take no halo or macro channel.
TEST(Placement, SoftBlockLegalityIsCoreContainmentOnly) {
  auto tech = physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  physical::Macro block;
  block.width = 1.38;
  block.height = 2.72;
  block.klass = "BLOCK";
  tech.macros["ram"] = block;
  block.klass = "BLOCK SOFT";
  tech.macros["cluster"] = block;
  physical::Floorplan fp;
  const auto rh = std::llround(tech.sites.at("unithd").height * tech.dbu);
  const auto sw = std::llround(tech.sites.at("unithd").width * tech.dbu);
  for (int row = 0; row < 10; ++row) {
    fp.rows.push_back({"ROW_" + std::to_string(row), "unithd", 0, row * rh, 40, sw});
  }
  const auto add = [&](const char* name, const char* master, int64_t x, int64_t y) {
    Ann_place place(x, y, 1380, 2720);
    place.status = Ann_place::Status::PLACED;
    fp.components.push_back({name, master, place});
  };
  add("ram", "ram", 4600, 5440);
  add("soft0", "cluster", 4607, 5453);  // overlaps the macro, off the site/row grid
  add("soft1", "cluster", 4609, 5455);  // overlaps the other soft block
  EXPECT_NO_THROW(check_legality(tech, fp, 2, 2, 1, 1));
  fp.components.back().place.x = 40 * sw - 1379;  // one DBU outside the core
  EXPECT_THROW(check_legality(tech, fp, 0, 0), std::runtime_error);
  fp.components.back().place.x = 4609;
  fp.components.back().place.status = Ann_place::Status::UNPLACED;
  EXPECT_THROW(check_legality(tech, fp, 0, 0), std::runtime_error);
  // The soft master is not a hard macro, so it does not set the automatic channel.
  fp.components.back().place.status = Ann_place::Status::PLACED;
  add("ram2", "ram", 4600 + 1381, 5440);  // one DBU from the first macro: still a hard-macro channel violation
  EXPECT_THROW(check_legality(tech, fp, 0, 0, .1, .1), std::runtime_error);
}
// Soft blocks move in macro-planning GP with the hard macros, are not
// legalized, halo'd or channel-spaced, and are written placed inside the core.
TEST(Placement, SoftBlocksMoveInMacroPlanningWithoutLegalization) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "soft_blocks";
  std::filesystem::create_directories(root);
  const auto lef = root / "blocks.lef";
  std::ofstream output(lef);
  output << "VERSION 5.8 ;\n";
  for (const auto* name : {"ram0", "ram1", "cluster0", "cluster1", "cluster2"}) {
    const bool soft = std::string_view(name).starts_with("cluster");
    output << "MACRO " << name << "\n CLASS " << (soft ? "BLOCK SOFT" : "BLOCK") << " ; ORIGIN 0 0 ; SIZE "
           << (!soft                                  ? "1.38 BY 2.72"
               : std::string_view(name) == "cluster1" ? "7 BY 7"
                                                      : "2.5 BY 2.5")
           << " ; SYMMETRY X Y ;\n";
    // cluster2 defines its pins without geometry: its connections use the block center.
    if (std::string_view(name) == "cluster2") {
      output << " PIN A\n DIRECTION INPUT ;\n END A\n PIN Y\n DIRECTION OUTPUT ;\n END Y\n";
    } else {
      output << R"( PIN A
 DIRECTION INPUT ; PORT LAYER met1 ; RECT 0.1 0.1 0.2 0.2 ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; PORT LAYER met1 ; RECT 1.1 1.1 1.2 1.2 ; END
 END Y
)";
    }
    output << (soft ? "" : " OBS LAYER met1 ; RECT 0 0 1.38 2.72 ; END\n") << "END " << name << '\n';
  }
  output << "END LIBRARY\n";
  output.close();
  const auto build = [](hhds::GraphLibrary& source) {
    auto io = source.create_io("soft_blocks");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto signal = graph->get_input_pin("a");
    gu::set_bits(signal, 1);
    for (const auto* master_name : {"cluster0", "ram0", "cluster1", "ram1", "cluster2"}) {
      auto master = source.create_io(master_name);
      master->add_input("A", 0);
      master->add_output("Y", 0);
      auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
      cell.set_subnode(master);
      cell.set_name(master_name);
      cell.create_sink_pin("A").connect_driver(signal);
      signal = cell.create_driver_pin("Y");
      gu::set_bits(signal, 1);
    }
    graph->get_output_pin("y").connect_driver(signal);
    return graph;
  };
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef.string()};
  options.core = {0, 0, 9.2, 8.16};
  options.iterations = 100;
  options.bins = 8;
  options.halo_x = options.halo_y = 1;
  const auto tech = physical::read_lef(options.lefs);
  // The default macro stage row-legalizes movable cells, which cannot pack a soft block.
  {
    hhds::GraphLibrary source, placed;
    auto graph = build(source);
    options.output_dir = (root / "legalizing").string();
    EXPECT_THROW(place(*graph, placed, options), std::invalid_argument);
  }
  options.macro_legalize_cells = false;
  options.macro_detailed_place = false;
  options.output_dir = (root / "macro_only").string();
  hhds::GraphLibrary source, placed;
  auto graph = build(source);
  const auto result = place(*graph, placed, options);
  EXPECT_NO_THROW(check_legality(tech, result.floorplan, options));
  const auto sw = std::llround(tech.sites.at("unithd").width * tech.dbu);
  const auto rh = std::llround(tech.sites.at("unithd").height * tech.dbu);
  int soft = 0, off_grid = 0, overlaps_halo = 0;
  std::vector<Ann_place> rams;
  for (const auto& c : result.floorplan.components) {
    if (c.macro.starts_with("ram")) {
      rams.push_back(c.place);
    }
  }
  ASSERT_EQ(rams.size(), 2u);
  for (const auto& c : result.floorplan.components) {
    if (!c.macro.starts_with("cluster")) {
      continue;
    }
    ++soft;
    const auto& p = c.place;
    EXPECT_EQ(p.status, Ann_place::Status::PLACED) << c.name;
    EXPECT_EQ(p.width, c.macro == "cluster1" ? 7000 : 2500) << c.name;  // physical size, no halo padding
    EXPECT_GE(p.x, 0) << c.name;
    EXPECT_GE(p.y, 0) << c.name;
    EXPECT_LE(p.x + p.width, 9200) << c.name;
    EXPECT_LE(p.y + p.height, 8160) << c.name;
    off_grid += p.x % sw != 0 || p.y % rh != 0;
    for (const auto& r : rams) {
      // The 1 um macro halo keeps cells out, not soft blocks.
      overlaps_halo += p.x < r.x + r.width + 1000 && r.x - 1000 < p.x + p.width && p.y < r.y + r.height + 1000 && r.y - 1000 < p.y + p.height;
    }
  }
  EXPECT_EQ(soft, 3);
  EXPECT_GT(off_grid, 0);  // GP positions, not row-legalized
  // Anywhere in the 9.2 x 8.16 um core, the 7 x 7 um soft block covers [2.2, 7] x [1.16, 7], which no
  // 1.38 um wide macro with a 1 um halo can avoid: soft blocks take no halo or macro clearance.
  EXPECT_GE(overlaps_halo, 2);
}
// The staged final cell pass moves soft blocks in final GP like cells of their
// area, legalizes only the standard cells (and keeps the fixed hard macros),
// and writes each soft block at its final GP pose clamped inside the core.
TEST(Placement, SoftBlocksJoinFinalGpButSkipCellLegalization) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "soft_blocks_final";
  std::filesystem::create_directories(root);
  const auto lef = root / "blocks.lef";
  std::ofstream output(lef);
  output << "VERSION 5.8 ;\n";
  for (const auto* name : {"ram0", "cluster0", "cluster1"}) {
    const bool soft = std::string_view(name).starts_with("cluster");
    output << "MACRO " << name << "\n CLASS " << (soft ? "BLOCK SOFT" : "BLOCK") << " ; ORIGIN 0 0 ; SIZE " << (soft ? "3 BY 3" : "1.38 BY 2.72")
           << " ; SYMMETRY X Y ;\n"
           << R"( PIN A
 DIRECTION INPUT ; PORT LAYER met1 ; RECT 0.1 0.1 0.2 0.2 ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; PORT LAYER met1 ; RECT 1.1 1.1 1.2 1.2 ; END
 END Y
)" << (soft ? "" : " OBS LAYER met1 ; RECT 0 0 1.38 2.72 ; END\n")
           << "END " << name << '\n';
  }
  output << "END LIBRARY\n";
  output.close();
  hhds::GraphLibrary source, placed;
  auto io = source.create_io("soft_blocks_final");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  int index = 0;
  for (const auto* master_name : {"cluster0", "sky130_fd_sc_hd__buf_1", "ram0", "sky130_fd_sc_hd__buf_1", "cluster1"}) {
    const bool buffer = std::string_view(master_name).starts_with("sky130");
    auto master = source.find_io(master_name);
    if (!master) {
      master = source.create_io(master_name);
      master->add_input("A", 0);
      master->add_output(buffer ? "X" : "Y", 0);
    }
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(master);
    cell.set_name(std::string(buffer ? "buf" : master_name) + std::to_string(index++));
    cell.create_sink_pin("A").connect_driver(signal);
    signal = cell.create_driver_pin(buffer ? "X" : "Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.optimization_pending = false;  // the final cell pass ends in terminal legalization
  options.final_cells = true;
  options.density = .7;  // below the terminal legalizer's default 0.8 bin cap
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef.string()};
  options.core = {0, 0, 11.04, 10.88};
  options.iterations = 100;
  options.bins = 8;
  options.output_dir = (root / "final").string();
  const auto tech = physical::read_lef(options.lefs);
  const auto result = place(*graph, placed, options);
  EXPECT_NO_THROW(check_legality(tech, result.floorplan, options));
  const auto sw = std::llround(tech.sites.at("unithd").width * tech.dbu);
  const auto rh = std::llround(tech.sites.at("unithd").height * tech.dbu);
  int soft = 0, buffers = 0, rams = 0;
  for (const auto& c : result.floorplan.components) {
    const auto& p = c.place;
    if (c.macro.starts_with("cluster")) {
      ++soft;
      EXPECT_EQ(p.status, Ann_place::Status::PLACED) << c.name;
      EXPECT_EQ(p.width, 3000) << c.name;
      EXPECT_GE(p.x, 0) << c.name;
      EXPECT_GE(p.y, 0) << c.name;
      EXPECT_LE(p.x + p.width, 11040) << c.name;
      EXPECT_LE(p.y + p.height, 10880) << c.name;
    } else if (c.macro == "ram0") {
      ++rams;
      EXPECT_EQ(p.status, Ann_place::Status::FIXED);
    } else if (c.macro == "sky130_fd_sc_hd__buf_1") {
      ++buffers;
      EXPECT_EQ(p.x % sw, 0) << c.name;  // row-legalized standard cells
      EXPECT_EQ(p.y % rh, 0) << c.name;
    }
  }
  EXPECT_EQ(soft, 2);
  EXPECT_EQ(rams, 1);
  EXPECT_EQ(buffers, 2);
  rapidjson::Document qor;
  qor.Parse(result.qor.c_str());
  EXPECT_TRUE(qor["legal"].GetBool());
  // The staged macro pass deferred its cell legalization for the soft blocks.
  std::ifstream flow(options.output_dir + "/flow.json");
  rapidjson::Document report;
  report.Parse(std::string(std::istreambuf_iterator<char>(flow), {}).c_str());
  EXPECT_FALSE(report["macro_legalize_cells"].GetBool());
}
// The macro competition features are on by default since 2026-11 (user-approved); plain_options() pins them off.
TEST(Placement, MacroCompetitionFeaturesPreserveOptInDefaults) {
  const Options o;
  EXPECT_FALSE(o.macro_edge_snap.has_value());
  EXPECT_FALSE(o.macro_dead_space.has_value());
  EXPECT_FALSE(o.macro_channel.has_value());  // auto
  EXPECT_EQ(o.macro_refine_rounds, 0u);
  EXPECT_EQ(o.macro_refine_iterations, 30u);
  const auto& a = o.macro_anchor;
  EXPECT_FALSE(a.enabled);
  EXPECT_EQ(a.select, "edge+random");
  EXPECT_EQ(a.edge_weight, 4);
  EXPECT_EQ(a.random_weight, 1);
  EXPECT_EQ(a.random_fraction, .25);
  EXPECT_TRUE(a.edge_chain);
  EXPECT_FALSE(a.edge_gate);
  EXPECT_EQ(a.gate, 1);
  EXPECT_EQ(a.spring_length, .1);
  EXPECT_EQ(a.target_hysteresis, .5);
  EXPECT_EQ(a.start_overflow, .3);
  EXPECT_TRUE(a.final_targets);
  EXPECT_FALSE(a.swaps);
  EXPECT_TRUE(a.swap_jump);
  EXPECT_EQ(a.refresh_interval, 30);
  EXPECT_EQ(a.ramp, 3);
  EXPECT_EQ(a.settle, 20);
  EXPECT_EQ(a.max_refreshes, 40);
  EXPECT_EQ(a.milestones, (std::vector<double>{.15, .1}));
  EXPECT_EQ(a.dead_space_refreshes, 2);
  EXPECT_NO_THROW(validate_macro_anchor_options(a));
  const auto legacy = plain_options();
  EXPECT_FALSE(legacy.macro_edge_snap.has_value());
  EXPECT_FALSE(legacy.macro_dead_space.has_value());
  EXPECT_EQ(legacy.macro_refine_rounds, 0u);
  EXPECT_FALSE(legacy.macro_anchor.enabled);
}
// macro.edge_snap slides legalized macros across small slivers to the core edges.
TEST(Placement, MacroEdgeSnapMovesMacrosToCoreEdges) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "macro_edge_snap";
  std::filesystem::create_directories(root);
  const auto lef = root / "macros.lef";
  std::ofstream output(lef);
  output << "VERSION 5.8 ;\n";
  for (const auto* name : {"left_ram", "right_ram"}) {
    output << "MACRO " << name << R"(
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ;
 PIN A
 DIRECTION INPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END Y
 OBS LAYER met1 ; RECT 0 0 1.38 2.72 ; END
END )" << name
           << '\n';
  }
  output << "END LIBRARY\n";
  output.close();
  struct Run {
    int64_t worst_gap = 0;
    int64_t moved = 0;
    bool reported = false;
  };
  const auto run = [&](const char* name, std::optional<std::pair<double, double>> edge) {
    hhds::GraphLibrary source, placed;
    auto io = source.create_io("macro_edge_snap");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto signal = graph->get_input_pin("a");
    gu::set_bits(signal, 1);
    for (const auto* master_name : {"left_ram", "right_ram"}) {
      auto master = source.create_io(master_name);
      master->add_input("A", 0);
      master->add_output("Y", 0);
      auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
      cell.set_subnode(master);
      cell.set_name(master_name);
      cell.create_sink_pin("A").connect_driver(signal);
      signal = cell.create_driver_pin("Y");
      gu::set_bits(signal, 1);
    }
    graph->get_output_pin("y").connect_driver(signal);
    auto options = plain_options();
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef.string()};
    options.output_dir = (root / name).string();
    options.core = {0, 0, 16.56, 16.32};
    options.iterations = 100;
    options.bins = 8;
    options.macro_edge_snap = edge;
    const auto result = place(*graph, placed, options);
    const auto tech = physical::read_lef(options.lefs);
    EXPECT_NO_THROW(check_legality(tech, result.floorplan, options)) << name;
    Run r;
    for (const auto& c : result.floorplan.components) {
      if (c.macro.ends_with("_ram")) {
        const auto& p = c.place;
        const auto gx = std::min(p.x, 16560 - p.x - p.width);
        const auto gy = std::min(p.y, 16320 - p.y - p.height);
        r.worst_gap = std::max(r.worst_gap, std::min(gx, gy));  // each macro's nearest core edge
      }
    }
    rapidjson::Document qor;
    qor.Parse(result.qor.c_str());
    if (qor.HasMember("macro_edge_snap")) {
      r.reported = true;
      r.moved = qor["macro_edge_snap"]["moved_macros"].GetInt64();
      EXPECT_EQ(qor["macro_edge_snap"]["auto_x"].GetBool(), edge && edge->first < 0) << name;
    }
    return r;
  };
  const auto off = run("off", std::nullopt);
  EXPECT_FALSE(off.reported);
  // auto moves nothing in a core without cells; 20 um reaches every sliver.
  const auto automatic = run("auto", std::pair{-1.0, -1.0});
  EXPECT_TRUE(automatic.reported);
  EXPECT_EQ(automatic.moved, 0);
  const auto wide = run("wide", std::pair{20.0, 20.0});
  EXPECT_TRUE(wide.reported);
  EXPECT_GT(wide.moved, 0);
  // Every macro reaches a core edge; track alignment may shift its origin by less than one routing pitch.
  EXPECT_LE(wide.worst_gap, 460);
  EXPECT_LE(wide.worst_gap, off.worst_gap);
}
// macro.edge_snap=auto acts where the cells fill at least a fifth of the area beside the macros.
TEST(Placement, AutomaticEdgeSnapNeedsAFullCore) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "edge_snap_auto";
  const auto lefs = lefs_with_ram(root, 2.4, 2.016);
  const auto limits = [&](int buffers) {
    hhds::GraphLibrary source, placed;
    auto io = source.create_io("edge_snap_auto");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto signal = graph->get_input_pin("a");
    gu::set_bits(signal, 1);
    for (int i = 0; i <= buffers; ++i) {
      const std::string master_name = i == buffers / 2 ? "ram" : "B17";
      auto master = source.find_io(master_name);
      if (!master) {
        master = source.create_io(master_name);
        master->add_input("A", 0);
        master->add_output("Y", 0);
      }
      auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
      cell.set_subnode(master);
      cell.set_name("u" + std::to_string(i));
      cell.create_sink_pin("A").connect_driver(signal);
      signal = cell.create_driver_pin("Y");
      gu::set_bits(signal, 1);
    }
    graph->get_output_pin("y").connect_driver(signal);
    auto options = plain_options();
    options.lefs = lefs;
    options.output_dir = (root / std::to_string(buffers)).string();
    options.core = {0, 0, 4.8, 4.032};
    options.iterations = 100;
    options.bins = 8;
    options.macro_edge_snap = std::pair{-1.0, -1.0};
    const auto result = place(*graph, placed, options);
    EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan, options)) << buffers;
    rapidjson::Document qor;
    qor.Parse(result.qor.c_str());
    return std::pair{qor["macro_edge_snap"]["x_um"].GetDouble(), qor["macro_edge_snap"]["y_um"].GetDouble()};
  };
  // A buffer takes .0242 um2 of the 14.51 um2 beside the memory: 16.7% and 25%.
  EXPECT_EQ(limits(100), (std::pair{0., 0.}));
  EXPECT_EQ(limits(150), (std::pair{.48, .403}));
}
// macro.dead_space and macro.refine_rounds (on by default, off in plain_options()): off reports nothing, metric leaves placement
// unchanged, and collapse plus refinement keep the macro frame legal.
TEST(Placement, MacroDeadSpaceAndRefineAreOptIn) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "macro_dead_space";
  std::filesystem::create_directories(root);
  const auto lef = root / "macros.lef";
  std::ofstream output(lef);
  output << "VERSION 5.8 ;\n";
  for (const auto* name : {"a_ram", "b_ram", "c_ram"}) {
    output << "MACRO " << name << R"(
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ;
 PIN A
 DIRECTION INPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END Y
 OBS LAYER met1 ; RECT 0 0 1.38 2.72 ; END
END )" << name
           << '\n';
  }
  output << "END LIBRARY\n";
  output.close();
  struct Run {
    std::vector<Ann_place> macros;
    bool dead = false, refine = false;
    size_t refine_rounds = 0;
  };
  const auto run = [&](const char* name, const char* dead, unsigned rounds) {
    hhds::GraphLibrary source, placed;
    auto io = source.create_io("macro_dead_space");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto signal = graph->get_input_pin("a");
    gu::set_bits(signal, 1);
    for (const auto* master_name : {"a_ram", "b_ram", "c_ram"}) {
      auto master = source.create_io(master_name);
      master->add_input("A", 0);
      master->add_output("Y", 0);
      auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
      cell.set_subnode(master);
      cell.set_name(master_name);
      cell.create_sink_pin("A").connect_driver(signal);
      signal = cell.create_driver_pin("Y");
      gu::set_bits(signal, 1);
    }
    graph->get_output_pin("y").connect_driver(signal);
    auto options = plain_options();
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef.string()};
    options.output_dir = (root / name).string();
    options.core = {0, 0, 16.56, 16.32};
    options.iterations = 100;
    options.bins = 8;
    options.macro_edge_snap = std::pair{1.6, 1.6};
    options.macro_dead_space = parse_dead_space_options(dead);
    options.macro_refine_rounds = rounds;
    options.macro_refine_iterations = 10;
    const auto result = place(*graph, placed, options);
    const auto tech = physical::read_lef(options.lefs);
    EXPECT_NO_THROW(check_legality(tech, result.floorplan, options)) << name;
    Run r;
    for (const auto& c : result.floorplan.components) {
      if (c.macro.ends_with("_ram")) {
        r.macros.push_back(c.place);
      }
    }
    rapidjson::Document qor;
    qor.Parse(result.qor.c_str());
    r.dead = qor.HasMember("macro_dead_space");
    r.refine = qor.HasMember("macro_refine");
    if (r.dead) {
      const auto& d = qor["macro_dead_space"];
      EXPECT_GE(d["free_um2"].GetDouble(), d["dead_um2"].GetDouble()) << name;
      EXPECT_EQ(d["collapse"].GetBool(), std::string(dead) != "metric") << name;
    }
    if (r.refine) {
      r.refine_rounds = qor["macro_refine"]["history"].Size();
    }
    return r;
  };
  const auto off = run("off", "off", 0);
  EXPECT_FALSE(off.dead);
  EXPECT_FALSE(off.refine);
  const auto metric = run("metric", "metric", 0);
  EXPECT_TRUE(metric.dead);
  ASSERT_EQ(metric.macros.size(), off.macros.size());
  for (size_t i = 0; i < off.macros.size(); ++i) {
    EXPECT_EQ(metric.macros[i].x, off.macros[i].x);
    EXPECT_EQ(metric.macros[i].y, off.macros[i].y);
  }
  const auto refined = run("refine", "auto", 1);
  EXPECT_TRUE(refined.dead);
  EXPECT_TRUE(refined.refine);
  EXPECT_EQ(refined.refine_rounds, 1u);
}
// macro.anchor: legalized-target anchors during macro GP keep the final placement legal and report the final snap.
TEST(Placement, MacroAnchorsRefreshLegalTargetsDuringGp) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "macro_anchor";
  std::filesystem::create_directories(root);
  const auto lef = root / "macros.lef";
  std::ofstream output(lef);
  output << "VERSION 5.8 ;\n";
  for (const auto* name : {"left_ram", "right_ram"}) {
    output << "MACRO " << name << R"(
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ;
 PIN A
 DIRECTION INPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END Y
 OBS LAYER met1 ; RECT 0 0 1.38 2.72 ; END
END )" << name
           << '\n';
  }
  output << "END LIBRARY\n";
  output.close();
  const auto run = [&](const char* name, bool anchors, bool dead = false) {
    hhds::GraphLibrary source, placed;
    auto io = source.create_io("macro_anchor");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto signal = graph->get_input_pin("a");
    gu::set_bits(signal, 1);
    for (const auto* master_name : {"left_ram", "right_ram"}) {
      auto master = source.create_io(master_name);
      master->add_input("A", 0);
      master->add_output("Y", 0);
      auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
      cell.set_subnode(master);
      cell.set_name(master_name);
      cell.create_sink_pin("A").connect_driver(signal);
      signal = cell.create_driver_pin("Y");
      gu::set_bits(signal, 1);
    }
    graph->get_output_pin("y").connect_driver(signal);
    auto options = plain_options();
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef.string()};
    options.output_dir = (root / name).string();
    options.core = {0, 0, 16.56, 16.32};
    options.iterations = 120;
    options.bins = 8;
    options.macro_edge_snap = std::pair{1.6, 1.6};
    options.macro_anchor.enabled = anchors;
    options.macro_anchor.start_overflow = 1;  // first GP sample
    options.macro_anchor.refresh_interval = 20;
    options.macro_anchor.settle = 10;
    options.macro_anchor.swaps = true;
    options.macro_anchor.inflate = .04;
    if (dead) {
      // The dead-space collapse joins every target run (dead_space_refreshes=-1) through the shared chain.
      options.macro_dead_space = parse_dead_space_options("auto");
      options.macro_anchor.dead_space_refreshes = -1;
    }
    const auto result = place(*graph, placed, options);
    const auto tech = physical::read_lef(options.lefs);
    EXPECT_NO_THROW(check_legality(tech, result.floorplan, options)) << name;
    std::optional<std::filesystem::path> report;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(options.output_dir)) {
      if (entry.path().filename() == "macro_anchor.json") {
        report = entry.path();
      }
    }
    return report;
  };
  EXPECT_FALSE(run("off", false).has_value());
  const auto report = run("on", true);
  ASSERT_TRUE(report.has_value());
  std::ifstream in(*report);
  rapidjson::Document json;
  json.Parse(std::string(std::istreambuf_iterator<char>(in), {}).c_str());
  ASSERT_FALSE(json.HasParseError());
  EXPECT_EQ(json["macros"].GetInt(), 2);
  EXPECT_GE(json["refresh_count"].GetInt(), 1);
  EXPECT_TRUE(json["final_snap"]["measured"].GetBool());
  EXPECT_GE(json["final_snap"]["mean_um"].GetDouble(), 0);
  const auto dead = run("dead", true, true);
  ASSERT_TRUE(dead.has_value());
  std::ifstream dead_in(*dead);
  rapidjson::Document dead_json;
  dead_json.Parse(std::string(std::istreambuf_iterator<char>(dead_in), {}).c_str());
  ASSERT_FALSE(dead_json.HasParseError());
  ASSERT_GE(dead_json["refreshes"].Size(), 1u);
  EXPECT_TRUE(dead_json["refreshes"][0]["late"].GetBool());
}
TEST(Placement, GlobalMagnetStageExpandsMembersBeforeTheFixedMacroHandoff) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "global_magnet_stage";
  std::filesystem::create_directories(root);
  const auto lef = root / "macros.lef";
  std::ofstream output(lef);
  output << "VERSION 5.8 ;\n";
  for (const auto* name : {"red_ram", "blue_ram"}) {
    output << "MACRO " << name << R"(
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ;
 PIN A
 DIRECTION INPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END Y
END )" << name
           << '\n';
  }
  output << "END LIBRARY\n";
  output.close();
  hhds::GraphLibrary source;
  auto io = source.create_io("global_magnet_stage");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (const auto* name : {"red_ram", "blue_ram"}) {
    auto master = source.create_io(name);
    master->add_input("A", 0);
    master->add_output("Y", 0);
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(master);
    cell.set_name(name);
    livehd::graph_util::Color_group::set(cell, name);
    cell.create_sink_pin("A").connect_driver(signal);
    signal = cell.create_driver_pin("Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef.string()};
  options.output_dir = (root / "out").string();
  options.core = {0, 0, 50, 50};
  options.iterations = 100;
  options.final_iterations = 20;
  options.bins = 8;
  options.final_cells = true;
  options.macro_magnet.enabled = true;
  options.macro_magnet.settle_displacement = 1;
  options.macro_magnet.max_gap = 100;  // Admit the tiny fixture's initial IO-driven separation.
  options.macro_legalize_cells = options.macro_detailed_place = false;
  options.final_independent_timing = true;
  options.density_upper_bound = true;
  options.halo_x = .46;
  options.halo_y = 2.72;
  hhds::GraphLibrary placed;
  const auto result = place(*graph, placed, options);
  EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan, options));
  ASSERT_EQ(result.floorplan.components.size(), 2);
  for (const auto& component : result.floorplan.components) {
    EXPECT_EQ(component.place.status, physical::Status::FIXED);
  }
  const auto handoff = physical::read_def(options.output_dir + "/macro/fixed.def");
  ASSERT_EQ(handoff.components.size(), result.floorplan.components.size());
  for (size_t i = 0; i < handoff.components.size(); ++i) {
    EXPECT_EQ(handoff.components[i].name, result.floorplan.components[i].name);
    EXPECT_EQ(handoff.components[i].macro, result.floorplan.components[i].macro);
    EXPECT_EQ(handoff.components[i].place.x, result.floorplan.components[i].place.x);
    EXPECT_EQ(handoff.components[i].place.y, result.floorplan.components[i].place.y);
    EXPECT_EQ(handoff.components[i].place.orientation, result.floorplan.components[i].place.orientation);
    EXPECT_EQ(handoff.components[i].place.status, result.floorplan.components[i].place.status);
  }
  EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/magnet.json"));
  EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/macro_animation.html"));
  rapidjson::Document qor;
  qor.Parse(result.qor.c_str());
  ASSERT_TRUE(qor.HasMember("macro_magnet"));
  EXPECT_EQ(qor["macro_magnet"]["groups"].GetUint64(), 1);
  EXPECT_EQ(qor["macro_magnet"]["members"].GetUint64(), 2);
  options.final_cells = false;
  options.output_dir = (root / "macro_only").string();
  options.snapshots = false;
  int completed = 0;
  options.after_stage = [&](Placement_stage stage, const Result&) {
    EXPECT_EQ(stage, Placement_stage::macro);
    ++completed;
    return false;
  };
  hhds::GraphLibrary macro_only_library;
  const auto macro_only = place(*graph, macro_only_library, options);
  EXPECT_EQ(completed, 1);
  EXPECT_FALSE(std::filesystem::exists(options.output_dir + "/macro"));
  EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/macro_animation.html"));
  rapidjson::Document macro_report;
  macro_report.Parse(macro_only.qor.c_str());
  ASSERT_TRUE(macro_report.HasMember("macro_magnet"));
  EXPECT_EQ(macro_report["macro_magnet"]["members"].GetUint64(), 2);
  options.macro_magnet.enabled = false;
  options.optimization_pending = false;  // final-stage default must not enter a macro-only preview
  options.snapshots = true;
  options.output_dir = (root / "macro_only_no_magnet").string();
  std::filesystem::create_directories(options.output_dir);
  completed = 0;
  hhds::GraphLibrary ordinary_macro_library;
  const auto ordinary_macro = place(*graph, ordinary_macro_library, options);
  EXPECT_EQ(completed, 1);
  rapidjson::Document ordinary_qor;
  ordinary_qor.Parse(ordinary_macro.qor.c_str());
  ASSERT_FALSE(ordinary_qor.HasParseError());
  EXPECT_FALSE(ordinary_qor["cells_legalized"].GetBool());
  EXPECT_FALSE(ordinary_qor.HasMember("macro_magnet"));
  std::ifstream replay_file(options.output_dir + "/magnet.json");
  const std::string replay_text{std::istreambuf_iterator<char>(replay_file), {}};
  rapidjson::Document replay;
  replay.Parse(replay_text.c_str());
  ASSERT_FALSE(replay.HasParseError());
  EXPECT_FALSE(replay["enabled"].GetBool());
  EXPECT_TRUE(replay["groups"].Empty());
  ASSERT_FALSE(replay["motion_history"].Empty());
  EXPECT_EQ(replay["motion_history"][0]["physical_macro_count"].GetInt(), 2);
  EXPECT_FALSE(replay["motion_history"][0]["center_step_valid"].GetBool());
  EXPECT_EQ(replay["macro_stability"]["reference_iterations"].GetInt(), 50);
  bool saw_valid_motion = false;
  for (const auto& sample : replay["motion_history"].GetArray()) {
    saw_valid_motion |= sample["center_step_valid"].GetBool();
  }
  EXPECT_TRUE(saw_valid_motion);
  EXPECT_GT(replay["frames"].Size(), 1);
  EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/macro_animation.html"));
}
TEST(Placement, RepulsionControlsRejectUnsupportedH2dCombination) {
  hhds::GraphLibrary source, scratch;
  auto io = source.create_io("repulsion_validation");
  auto graph = io->create_graph();
  auto options = plain_options();
  options.macro_mode = "h2d";
  options.automatic_bins = true;
  EXPECT_THROW((void)place(*graph, scratch, options), std::invalid_argument);
}
TEST(Placement, TimingMaxWeightAboveNetWeightLimitIsRejectedUpFront) {
  hhds::GraphLibrary source, scratch;
  auto io = source.create_io("timing_weight_validation");
  auto graph = io->create_graph();
  auto options = plain_options();
  options.timing_max_weight = max_net_weight + 1;
  EXPECT_THROW((void)place(*graph, scratch, options), std::invalid_argument);
}
TEST(Placement, PartitionGridsAreValidatedUpFront) {
  hhds::GraphLibrary source, scratch;
  auto io = source.create_io("partition_validation");
  auto graph = io->create_graph();
  for (const auto& edit : std::vector<std::function<void(Options&)>>{
           [](Options& o) { o.region.max_cells = 0; },  // no region consumer enabled
           [](Options& o) { o.region.merge_um = -2; },
           [](Options& o) { o.route_bins = 1; },
           [](Options& o) { o.legalize_bins = 1025; },
       }) {
    auto options = plain_options();
    edit(options);
    EXPECT_THROW((void)place(*graph, scratch, options), std::invalid_argument);
  }
}
TEST(Placement, AStageSharesThePowerGridOfThePlacementThatItGoesOnFrom) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "shared_grid";
  std::filesystem::create_directories(root);
  hhds::GraphLibrary source;
  auto io = source.create_io("shared_grid");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
  node.set_name("cell");
  node.set_subnode(inv);
  gu::set_bits(graph->get_input_pin("a"), 1);
  node.create_sink_pin("A").connect_driver(graph->get_input_pin("a"));
  auto y = node.create_driver_pin("Y");
  gu::set_bits(y, 1);
  graph->get_output_pin("y").connect_driver(y);
  Ann_place place_of_cell(1380, 0, 1380, 2720);
  place_of_cell.status = Ann_place::Status::PLACED;
  node.attr(attrs::place).set(place_of_cell);
  auto frame = std::make_shared<physical::Floorplan>();
  frame->design = "shared_grid";
  frame->die = {0, 0, 4600, 2720};
  frame->rows.push_back({"row", "unithd", 0, 0, 10, 460, Ann_place::Orientation::N});
  frame->components.push_back({"cell", "sky130_fd_sc_hd__inv_1", place_of_cell});
  frame->terminals.push_back({"a", "a", "INPUT", 0, 1360, Ann_place::Orientation::N, Ann_place::Status::FIXED, {}});
  frame->terminals.push_back({"y", "y", "OUTPUT", 4600, 1360, Ann_place::Orientation::N, Ann_place::Status::FIXED, {}});
  physical::Wire rail{"ROUTED", {{"met1", 480, "FOLLOWPIN", {physical::Route_point{0, 0, {}}, physical::Route_point{4600, 0, {}}}, {}, false}}};
  frame->special_nets.push_back({"VGND", {}, std::vector<physical::Wire>{rail}, "GROUND"});
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.floorplan = (root / "input.def").string();
  physical::write_def(*frame, options.floorplan);
  options.iterations = 0;
  const auto run = [&](const std::string& name, const Options& o) {
    auto stage = o;
    stage.output_dir = (root / name).string();
    hhds::GraphLibrary flat;
    return place(*graph, flat, stage).floorplan;
  };
  const auto alone = run("alone", options);
  auto from_seed = options, from_previous = options;
  from_seed.restart_seed = frame;
  from_previous.previous = frame;
  for (const auto& [name, stage] : {
           std::pair{    "seed",     from_seed},
           std::pair{"previous", from_previous}
  }) {
    const auto placed = run(name, stage);
    EXPECT_EQ(placed.special_nets, alone.special_nets) << name;
    EXPECT_TRUE(placed.special_nets.at(0).wires.shares(frame->special_nets[0].wires)) << name;
  }
  EXPECT_FALSE(alone.special_nets.at(0).wires.shares(frame->special_nets[0].wires));
}
TEST(Placement, TechnologyClockPinsAreExcludedOnlyFromPlacementCost) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "clock_cost";
  std::filesystem::create_directories(root);
  std::ifstream input("inou/lefdef/tests/data/sky130hd.lef");
  std::string lef{std::istreambuf_iterator<char>(input), {}};
  const auto pin = lef.find("PIN A");
  ASSERT_NE(pin, std::string::npos);
  const auto use = lef.find("USE SIGNAL", pin);
  ASSERT_NE(use, std::string::npos);
  lef.replace(use, std::string("USE SIGNAL").size(), "USE CLOCK");
  const auto path = (root / "clock.lef").string();
  std::ofstream(path) << lef;
  const auto tech = physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", path});
  ASSERT_EQ(tech.macros.at("sky130_fd_sc_hd__inv_1").pins.at("A").use, "CLOCK");
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("clock_cost");
  io->add_input("clk", 0);
  io->set_bits("clk", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
  node.set_name("cell");
  node.set_subnode(inv);
  gu::set_bits(graph->get_input_pin("clk"), 1);
  node.create_sink_pin("A").connect_driver(graph->get_input_pin("clk"));
  auto y = node.create_driver_pin("Y");
  gu::set_bits(y, 1);
  graph->get_output_pin("y").connect_driver(y);
  physical::Floorplan fp;
  fp.design = "clock_cost";
  fp.dbu = tech.dbu;
  fp.die = {0, 0, 4600, 2720};
  fp.rows.push_back({"row", tech.sites.begin()->first, 0, 0, 10, 460, Ann_place::Orientation::N});
  Ann_place cell(1380, 0, 1380, 2720);
  cell.status = Ann_place::Status::FIXED;
  fp.components.push_back({"cell", "sky130_fd_sc_hd__inv_1", cell});
  fp.terminals.push_back({"clk", "clk", "INPUT", 0, 1360, Ann_place::Orientation::N, Ann_place::Status::FIXED, {}});
  fp.terminals.push_back({"y", "y", "OUTPUT", 4600, 1360, Ann_place::Orientation::N, Ann_place::Status::FIXED, {}});
  physical::write_def(fp, (root / "input.def").string());
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", path};
  options.floorplan = (root / "input.def").string();
  options.output_dir = (root / "placed").string();
  options.iterations = 0;
  const auto result = place(*graph, flat, options);
  const auto& rect = tech.macros.at("sky130_fd_sc_hd__inv_1").pins.at("Y").shapes.front().rect;
  const double expected = (std::abs(4600 - (1380 + (rect.xl + rect.xh) * .5 * tech.dbu)) + std::abs(1360 - (rect.yl + rect.yh) * .5 * tech.dbu)) / tech.dbu;
  rapidjson::Document qor;
  qor.Parse(result.qor.c_str());
  EXPECT_NEAR(qor["hpwl_um"].GetDouble(), expected, 1e-6);
  bool preserved = false;
  for (const auto& net : result.parasitics->nets) {
    if (net.driver == "clk") {
      for (const auto& point : net.nodes) {
        preserved |= point.pin == "cell:A";
      }
    }
  }
  EXPECT_TRUE(preserved);
  EXPECT_EQ(result.floorplan.nets.size(), 2);
  // With Liberty and an explicit mapped-reset root, every inverter segment is
  // excluded, even though the ordinary LEF marks all pins SIGNAL.
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.control_ports = "clk";
  options.output_dir = (root / "explicit_control").string();
  hhds::GraphLibrary reset_flat;
  const auto reset = place(*graph, reset_flat, options);
  qor.Parse(reset.qor.c_str());
  EXPECT_EQ(qor["hpwl_um"].GetDouble(), 0);
  EXPECT_EQ(reset.floorplan.nets.size(), 2);
  EXPECT_EQ(reset.floorplan.components.size(), result.floorplan.components.size());
  // Automatic metadata on an internal signal works without any port override
  // and survives the private flattening used by placement.
  gu::add_signal_roles(y, attrs::signal_reset);
  options.control_ports.clear();
  options.output_dir = (root / "metadata_control").string();
  hhds::GraphLibrary metadata_flat;
  const auto automatic = place(*graph, metadata_flat, options);
  EXPECT_TRUE(automatic.prects.pins.contains("cell:Y"));
  EXPECT_FALSE(automatic.prects.override_controls);
  qor.Parse(automatic.qor.c_str());
  EXPECT_EQ(qor["hpwl_um"].GetDouble(), 0);
  EXPECT_EQ(automatic.floorplan.nets, reset.floorplan.nets);
  // PCRS will build its tree from these physical locations. The synthesized
  // inverter belongs with its load, while the incoming clock port stays masked.
  y.attr(attrs::signal_roles).set(attrs::signal_clock);
  for (bool keep : {false, true}) {
    auto mapped = options;
    mapped.clock_tree = true;
    mapped.clock_tree_nets = keep;
    mapped.retain_preroute_design = true;
    mapped.output_dir = (root / (keep ? "clock_leaf" : "masked_clock_leaf")).string();
    hhds::GraphLibrary mapped_flat;
    const auto placed = place(*graph, mapped_flat, mapped);
    ASSERT_TRUE(placed.preroute_design);
    const auto& snapshot = *placed.preroute_design;
    const auto& design = snapshot.design;
    ASSERT_EQ(design.net_mask.size(), 2u);
    for (size_t net = 0; net < design.net_mask.size(); ++net) {
      const auto& driver = snapshot.pin_labels.at(design.flat_net2pin.at(design.flat_net2pin_start.at(net)));
      EXPECT_EQ(bool(design.net_mask[net]), keep && driver == "cell:Y") << driver;
    }
  }
}
TEST(Placement, TimingCheckpointsCarryConnectivityForAutomaticResetCuts) {
  for (unsigned mode = 0; mode < 8; ++mode) {
    const bool floorplan = mode & 1;
    hhds::GraphLibrary source, flat;
    auto io = source.create_io("checkpoint_controls");
    for (const auto& [name, port] : std::vector<std::pair<std::string, unsigned>>{
             {    "clk", 0},
             {"trigger", 1},
             {   "data", 2}
    }) {
      io->add_input(name, port);
      io->set_bits(name, 1);
    }
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    for (const auto* name : {"clk", "trigger", "data"}) {
      gu::set_bits(graph->get_input_pin(name), 1);
    }
    const auto cell = [&](const std::string& name, const std::string& master, const std::vector<std::pair<std::string, hhds::Pin_class>>& inputs,
                          const std::string& output) {
      auto type = source.create_io(master);
      for (size_t i = 0; i < inputs.size(); ++i) {
        type->add_input(inputs[i].first, i);
        type->set_bits(inputs[i].first, 1);
      }
      type->add_output(output, 0);
      type->set_bits(output, 1);
      auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
      node.set_subnode(type);
      node.set_name(name);
      for (const auto& [pin, driver] : inputs) {
        node.create_sink_pin(pin).connect_driver(driver);
      }
      auto pin = node.create_driver_pin(output);
      gu::set_bits(pin, 1);
      return pin;
    };
    auto reset = cell("reset_stage", "sky130_fd_sc_hd__dfxtp_1",
                      {
                          {"CLK",     graph->get_input_pin("clk")},
                          {  "D", graph->get_input_pin("trigger")}
    },
                      "Q");
    gu::add_signal_roles(reset, attrs::signal_reset);
    auto y = cell("mix", "sky130_fd_sc_hd__nand2_1",
                  {
                      {"A", graph->get_input_pin("data")},
                      {"B",                        reset}
    },
                  "Y");
    graph->get_output_pin("y").connect_driver(y);
    auto options = plain_options();
    options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
    options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + (floorplan ? "/checkpoint_fp" : "/checkpoint_final");
    options.output_dir += std::to_string(mode);
    options.control_ports = mode & 2 ? "clk" : "";
    std::filesystem::create_directories(options.output_dir);
    const auto sdc = options.output_dir + "/timing.sdc";
    std::ofstream(sdc) << "create_clock -name clk -period 10 [get_ports clk]\n"
                          "set_input_delay -clock clk 0 [all_inputs]\nset_output_delay -clock clk 0 [all_outputs]\n";
    Eprp_var timing_options;
    timing_options.dict = {
        {"files", options.liberty + "," + sdc},
        {  "top",       "checkpoint_controls"},
        { "hier",                     "false"}
    };
    timing_options.set_stage_labels(timing_options.dict);
    opentimer::Physical_session timer(timing_options);
    const auto tech = physical::read_lef(options.lefs);
    options.fp_pin_adjust = floorplan;
    options.fp_place = floorplan;
    options.fp_auto = false;
    options.fp_iterations = 2;
    options.iterations = 2;
    options.bins = 4;
    options.fp_resize = false;
    options.fp_timing_interval = options.macro_timing_interval = 1;
    options.final_timing_start = 0;  // Short fixture: exercise in-loop timing.
    unsigned calls = 0, ranking_calls = 0, floorplan_stages = 0;
    const auto check_controls = [&](const Prects_networks& controls) {
      EXPECT_TRUE(controls.timing_cuts.contains("reset_stage:Q"));
      EXPECT_TRUE(controls.timing_cuts.contains("mix:B"));
      EXPECT_FALSE(controls.timing_cuts.contains("clk"));
      EXPECT_FALSE(controls.timing_cuts.contains("mix:A"));
    };
    const auto check = [&](const Result& state) {
      EXPECT_EQ(state.floorplan.nets.size(), 5);
      const auto controls = prects_networks(tech, state.floorplan, state.prects);
      check_controls(controls);
      return controls;
    };
    options.fp_evaluate = [&](const Result& state) {
      ++calls;
      const auto controls = check(state);
      auto timing = timer.evaluate(state.graph, state.parasitics, controls.timing_cuts);
      EXPECT_TRUE(timing.at_pin("mix:A").arrival);
      EXPECT_FALSE(timing.at_pin("mix:B").arrival);
      EXPECT_TRUE(timing.at_pin("reset_stage:CLK").clock);
      return prects_data_timing(timing, controls);
    };
    if (mode & 4) {
      options.gp_rank = [&](const Ranking_view& state) {
        ++calls;
        ++ranking_calls;
        check_controls(state.controls);
        auto timing = timer.evaluate(state.graph, state.parasitics, state.controls.timing_cuts);
        EXPECT_TRUE(timing.at_pin("mix:A").arrival);
        EXPECT_FALSE(timing.at_pin("mix:B").arrival);
        EXPECT_TRUE(timing.at_pin("reset_stage:CLK").clock);
        return prects_data_timing(timing, state.controls);
      };
    }
    options.after_stage = [&](Placement_stage stage, const Result& state) {
      check(state);
      floorplan_stages += stage == Placement_stage::floorplan;
      return false;
    };
    const auto result = place(*graph, flat, options);
    EXPECT_GT(calls, 0);
    if (mode & 4) {
      EXPECT_GT(ranking_calls, 0U);
    }
    EXPECT_EQ(floorplan_stages, floorplan ? 1 : 0);
    EXPECT_EQ(result.floorplan.nets.size(), 5);
  }
}
TEST(Placement, AlwaysTransparentLatchAliasesPreservePackedInputsAndSource) {
  // Missing gate, active-high true and active-low false all store no state.
  // Dynamic/closed gates and resettable latches must still require mapping.
  for (unsigned mode = 0; mode < 6; ++mode) {
    hhds::GraphLibrary source, flat;
    auto io = source.create_io("top");
    io->add_input("a", 0);
    io->set_bits("a", 2);
    io->add_input("net_1", 1);  // Collides with a generated internal net name.
    io->set_bits("net_1", 1);
    io->add_input("snapshot_net_0", 2);  // Also reserve snapshot-only internal names.
    io->set_bits("snapshot_net_0", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto a = graph->get_input_pin("a");
    gu::set_bits(a, 2);
    gu::set_bits(graph->get_input_pin("net_1"), 1);
    auto latch = gu::create_typed_node(*graph, Ntype_op::Latch);
    latch.set_name("combinational_reg");
    gu::setup_sink_by_name(latch, "din").connect_driver(a);
    auto q = latch.create_driver_pin(0);
    gu::set_bits(q, 2);
    gu::add_signal_roles(q, attrs::signal_reset);
    const auto constant = [&](int value) { return gu::create_const(*graph, *Dlop::create_integer(value)); };
    if (mode) {
      gu::setup_sink_by_name(latch, "enable")
          .connect_driver(mode == 3 ? gu::create_get_mask(*graph, a, 0).get_driver_pin(0) : constant(mode == 2 || mode == 4 ? 0 : 1));
    }
    if (mode == 2) {
      gu::setup_sink_by_name(latch, "posclk").connect_driver(constant(0));
    }
    if (mode == 5) {
      gu::setup_sink_by_name(latch, "reset_pin").connect_driver(gu::create_get_mask(*graph, a, 0).get_driver_pin(0));
    }
    auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
    inv->add_input("A", 0);
    inv->add_output("Y", 0);
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(inv);
    cell.set_name("invert_high_bit");
    cell.create_sink_pin("A").connect_driver(gu::create_get_mask(*graph, q, 1).get_driver_pin(0));
    auto y = cell.create_driver_pin("Y");
    gu::set_bits(y, 1);
    graph->get_output_pin("y").connect_driver(y);
    auto options = plain_options();
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
    options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/transparent_" + std::to_string(mode);
    options.iterations = mode == 0 ? 0 : 2;
    options.snapshots = true;
    options.bins = 8;
    if (mode >= 3) {
      EXPECT_THROW((void)place(*graph, flat, options), std::runtime_error) << mode;
    } else {
      const auto result = place(*graph, flat, options);
      ASSERT_EQ(result.floorplan.components.size(), 1);
      EXPECT_TRUE(result.prects.ports.contains("a[0]"));
      EXPECT_TRUE(result.prects.ports.contains("a[1]"));
      bool connected = false;
      for (const auto& net : result.parasitics->nets) {
        if (net.driver == "a[1]") {
          for (const auto& pin : net.nodes) {
            connected |= pin.pin == "invert_high_bit:A";
          }
        }
      }
      EXPECT_TRUE(connected) << mode;
      std::set<std::string> names;
      for (const auto& net : result.floorplan.nets) {
        EXPECT_TRUE(names.insert(net.name).second);
      }
      for (const auto& terminal : result.floorplan.terminals) {
        if (terminal.direction == "INPUT") {
          EXPECT_EQ(terminal.net, terminal.name);
        }
      }
      for (const auto* stage : {"before_legalization.def", "after_legalization.def", "after_detailed.def"}) {
        const auto snapshot_path = options.output_dir + "/" + stage;
        ASSERT_TRUE(std::filesystem::is_regular_file(snapshot_path)) << snapshot_path;
        const auto snapshot = physical::read_def(snapshot_path);
        std::set<std::string> snapshot_names;
        for (const auto& net : snapshot.nets) {
          EXPECT_FALSE(net.name.empty());
          EXPECT_TRUE(snapshot_names.insert(net.name).second) << net.name;
        }
        for (const auto& terminal : snapshot.terminals) {
          EXPECT_FALSE(terminal.net.empty()) << terminal.name;
        }
        for (const auto* unused : {"a[0]", "net_1", "snapshot_net_0"}) {
          const auto terminal = std::find_if(snapshot.terminals.begin(), snapshot.terminals.end(), [&](const auto& pin) { return pin.name == unused; });
          ASSERT_NE(terminal, snapshot.terminals.end());
          EXPECT_EQ(terminal->net, unused);
          const auto net = std::find_if(snapshot.nets.begin(), snapshot.nets.end(), [&](const auto& n) { return n.name == unused; });
          ASSERT_NE(net, snapshot.nets.end());
          ASSERT_EQ(net->connections.size(), 1);
          EXPECT_EQ(net->connections.front().instance, "PIN");
          EXPECT_EQ(net->connections.front().pin, unused);
        }
      }
      for (auto status : {physical::Status::PLACED, physical::Status::FIXED}) {
        auto imported = result.floorplan;
        for (auto& terminal : imported.terminals) {
          terminal.status = status;
          if (terminal.name == "a[0]" || terminal.name == "net_1" || terminal.name == "snapshot_net_0") {
            const auto old_name = terminal.net;
            terminal.net = "imported_" + terminal.name;
            for (auto& net : imported.nets) {
              if (net.name == old_name) {
                net.name = terminal.net;
              }
            }
          }
        }
        const auto path = options.output_dir + "/imported_" + std::to_string(static_cast<unsigned>(status)) + ".def";
        physical::write_def(imported, path);
        auto repeat = options;
        repeat.previous = std::make_shared<physical::Floorplan>(physical::read_def(path));
        repeat.snapshots = false;
        repeat.iterations = 0;
        repeat.output_dir = options.output_dir + "/repeat_" + std::to_string(static_cast<unsigned>(status));
        hhds::GraphLibrary repeated_library;
        const auto repeated = place(*result.graph, repeated_library, repeat);
        for (const auto* unused : {"a[0]", "net_1", "snapshot_net_0"}) {
          const auto terminal
              = std::find_if(repeated.floorplan.terminals.begin(), repeated.floorplan.terminals.end(), [&](const auto& pin) { return pin.name == unused; });
          ASSERT_NE(terminal, repeated.floorplan.terminals.end());
          EXPECT_EQ(terminal->net, unused);
          const auto net = std::find_if(repeated.floorplan.nets.begin(), repeated.floorplan.nets.end(), [&](const auto& n) { return n.name == unused; });
          ASSERT_NE(net, repeated.floorplan.nets.end());
          ASSERT_EQ(net->connections.size(), 1);
          EXPECT_EQ(net->connections.front().instance, "PIN");
          EXPECT_EQ(net->connections.front().pin, unused);
        }
      }
      for (auto node : result.graph->body().nodes()) {
        EXPECT_NE(gu::type_op_of(node), Ntype_op::Latch);
      }
    }
    EXPECT_EQ(gu::type_op_of(latch), Ntype_op::Latch);
    EXPECT_EQ(gu::get_driver_of_sink_name(latch, "din"), a);
  }
}
TEST(Placement, SnapshotsPreserveUnconnectedInputNets) {
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("snapshot_ports");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_input("unused", 1);
  io->set_bits("unused", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
  cell.set_subnode(inv);
  cell.set_name("invert");
  cell.create_sink_pin("A").connect_driver(graph->get_input_pin("a"));
  auto y = cell.create_driver_pin("Y");
  gu::set_bits(y, 1);
  graph->get_output_pin("y").connect_driver(y);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/snapshot_unconnected";
  options.iterations = 40;
  options.bins = 8;
  options.snapshots = true;
  ASSERT_NO_THROW(place(*graph, flat, options));
  for (const auto* name : {"before_legalization.def", "after_legalization.def", "after_detailed.def"}) {
    const auto frame = physical::read_def(options.output_dir + "/" + name);
    ASSERT_EQ(frame.terminals.size(), 3);
    for (const auto& terminal : frame.terminals) {
      ASSERT_FALSE(terminal.net.empty());
      const auto net = std::ranges::find(frame.nets, terminal.net, &physical::Net::name);
      ASSERT_NE(net, frame.nets.end());
      EXPECT_TRUE(std::ranges::any_of(net->connections, [&](const auto& endpoint) { return endpoint.instance == "PIN" && endpoint.pin == terminal.name; }));
      if (terminal.name == "unused") {
        EXPECT_EQ(net->connections.size(), 1);
      }
    }
  }
}

TEST(Placement, GeneratedDefInstancesDoNotShadowPorts) {
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("port_collision");
  io->add_input("input_signal", 0);
  io->set_bits("input_signal", 1);
  io->add_output("result", 0);
  io->set_bits("result", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto driver = graph->get_input_pin("input_signal");
  for (const auto* name : {"result__inst", "result"}) {
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(inv);
    cell.set_name(name);
    cell.create_sink_pin("A").connect_driver(driver);
    driver = cell.create_driver_pin("Y");
    gu::set_bits(driver, 1);
  }
  graph->get_output_pin("result").connect_driver(driver);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/port_collision";
  ASSERT_NO_THROW(place(*graph, flat, options));
  const auto frame = physical::read_def(options.output_dir + "/out.def");
  const auto renamed = std::ranges::find_if(frame.components, [](const auto& component) { return component.name == "result__inst_"; });
  ASSERT_NE(renamed, frame.components.end());
  EXPECT_TRUE(std::ranges::any_of(frame.components, [](const auto& component) { return component.name == "result__inst"; }));
  const auto terminal = std::ranges::find_if(frame.terminals, [](const auto& pin) { return pin.name == "result"; });
  ASSERT_NE(terminal, frame.terminals.end());
  const auto net = std::ranges::find(frame.nets, terminal->net, &physical::Net::name);
  ASSERT_NE(net, frame.nets.end());
  EXPECT_TRUE(std::ranges::any_of(net->connections, [&](const auto& endpoint) { return endpoint.instance == renamed->name && endpoint.pin == "Y"; }));
}

TEST(Placement, MappedBusGraphLegalityRcAndReuse) {
  hhds::GraphLibrary source;
  auto io = source.create_io("top");
  io->add_input("a", 0);
  io->set_bits("a", 2);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto nand = source.create_io("sky130_fd_sc_hd__nand2_1");
  nand->add_input("A", 0);
  nand->add_input("B", 1);
  nand->add_output("Y", 0);
  auto n = graph->create_node();
  gu::set_type_op(n, Ntype_op::Sub);
  n.set_subnode(nand);
  n.set_name("logic.nand");
  auto a = graph->get_input_pin("a");
  gu::set_bits(a, 2);
  n.create_sink_pin("A").connect_driver(gu::create_get_mask(*graph, a, 0).get_driver_pin(0));
  n.create_sink_pin("B").connect_driver(gu::create_get_mask(*graph, a, 1).get_driver_pin(0));
  auto output = n.create_driver_pin("Y");
  gu::set_bits(output, 1);
  auto b = graph->create_node();
  gu::set_type_op(b, Ntype_op::Sub);
  b.set_subnode(inv);
  b.set_name("logic.inv");
  b.create_sink_pin("A").connect_driver(output);
  auto y = b.create_driver_pin("Y");
  gu::set_bits(y, 1);
  graph->get_output_pin("y").connect_driver(y);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR"));
  options.output_dir = (root / "place").string();
  options.cache_dir = (root / "cache").string();
  options.iterations = 30;
  options.bins = 8;
  options.core_margin = 0;  // the frame checks below move rows against a die that equals the core
  hhds::GraphLibrary first;
  const auto placed = place(*graph, first, options);
  {
    // ORFS CORE_MARGIN: 1 um rounds up to whole sites (460) and rows (2720) on every side of the core.
    auto margin = options;
    margin.core_margin = 1.0;
    margin.cache_dir.clear();
    margin.output_dir = (root / "margin").string();
    hhds::GraphLibrary with_margin;
    const auto framed = place(*graph, with_margin, margin);
    const auto& rows = framed.floorplan.rows;
    ASSERT_FALSE(rows.empty());
    EXPECT_EQ(rows.front().x, 1380);
    EXPECT_EQ(rows.front().y, 2720);
    EXPECT_EQ(framed.floorplan.die.xl, 0);
    EXPECT_EQ(framed.floorplan.die.yl, 0);
    EXPECT_EQ(framed.floorplan.die.xh - (rows.front().x + rows.front().count * rows.front().step), 1380);
    EXPECT_EQ(framed.floorplan.die.yh - (rows.back().y + 2720), 2720);
    EXPECT_EQ(placed.floorplan.rows.front().x, 0);  // core_margin=0: the die is the core
    auto bad_margin = margin;
    bad_margin.core_margin = -2;
    hhds::GraphLibrary rejected;
    EXPECT_THROW(place(*graph, rejected, bad_margin), std::invalid_argument);
  }
  EXPECT_EQ(placed.floorplan.components.size(), 2);
  EXPECT_EQ(placed.floorplan.terminals.size(), 3);
  {
    // Pin-only FP still runs when no macro/hierarchy qualifies and STA is off.
    auto pins = options;
    pins.cache_dir.clear();
    pins.output_dir = (root / "pin_only").string();
    pins.fp_place = pins.fp_pin_adjust = pins.final_cells = true;
    pins.fp_colors = false;
    pins.fp_pin_interval = 5;
    pins.io_iterations = pins.fp_iterations = pins.iterations = 20;
    // Automatic imported PLACED terminals must remain movable when opted in.
    const auto pin_input = root / "movable_pins.def";
    physical::write_def(placed.floorplan, pin_input.string());
    pins.floorplan = pin_input.string();
    auto forbidden = pins;
    forbidden.fp_pin_adjust = false;
    hhds::GraphLibrary rejected_library;
    EXPECT_THROW(place(*graph, rejected_library, forbidden), std::runtime_error);
    hhds::GraphLibrary pin_library;
    const auto result = place(*graph, pin_library, pins);
    std::ifstream report_file(pins.output_dir + "/macro/fp_place.json");
    const std::string text{std::istreambuf_iterator<char>(report_file), {}};
    rapidjson::Document report;
    report.Parse(text.c_str());
    ASSERT_FALSE(report.HasParseError());
    EXPECT_TRUE(report["candidates"].Empty());
    EXPECT_GT(report["fp_iterations"].GetInt(), 0);
    EXPECT_GE(report["pin_updates"].GetUint64(), 2);
    EXPECT_EQ(report["timing_sta_calls"].GetUint(), 0);
    for (const auto& terminal : result.floorplan.terminals) {
      EXPECT_EQ(terminal.status, physical::Status::PLACED);
      const auto point
          = std::find_if(result.parasitics->terminals.begin(), result.parasitics->terminals.end(), [&](const auto& p) { return p.name == terminal.name; });
      ASSERT_NE(point, result.parasitics->terminals.end());
      EXPECT_EQ(point->x, terminal.x);
      EXPECT_EQ(point->y, terminal.y);
    }
  }
  {
    // A supplied frame is authoritative even above the soft density target.
    auto frame = placed.floorplan;
    for (auto& terminal : frame.terminals) {
      terminal.status = physical::Status::FIXED;
    }
    const auto frame_path = root / "soft_density.def";
    physical::write_def(frame, frame_path.string());
    auto soft = options;
    soft.cache_dir.clear();
    soft.floorplan = frame_path.string();
    soft.output_dir = (root / "soft_density").string();
    soft.utilization = .9;
    soft.density = .01;
    soft.iterations = 1;
    soft.full = false;
    hhds::GraphLibrary soft_library;
    const auto result = place(*graph, soft_library, soft);
    EXPECT_EQ(result.floorplan.die.xh, frame.die.xh);
    EXPECT_EQ(result.floorplan.die.yh, frame.die.yh);
    EXPECT_EQ(result.floorplan.components.size(), 2);
    // Exercise an explicit filler opt-out on a very sparse fixed-IO frame.
    const auto original_rows = frame.rows;
    for (int block = 1; block < 1000; ++block) {
      for (auto row : original_rows) {
        row.name += "_" + std::to_string(block);
        row.y += std::llround(block * frame.die.yh);
        frame.rows.push_back(std::move(row));
      }
    }
    for (auto& row : frame.rows) {
      row.count *= 1000;
    }
    frame.die.xh *= 1000;
    frame.die.yh *= 1000;
    physical::write_def(frame, frame_path.string());
    soft.output_dir = (root / "no_virtual_fillers").string();
    soft.density = .8;
    soft.virtual_fillers = false;
    hhds::GraphLibrary sparse_library;
    const auto sparse = place(*graph, sparse_library, soft);
    EXPECT_EQ(sparse.floorplan.components.size(), 2);
    EXPECT_EQ(sparse.floorplan.die.xh, frame.die.xh);
    // Internal density particles can model this whitespace without creating
    // physical cells or exceeding a bounded particle count.
    soft.virtual_fillers = true;
    soft.virtual_filler_max_count = 64;
    soft.virtual_filler_fraction = 1.5;
    soft.output_dir = (root / "bounded_virtual_fillers").string();
    hhds::GraphLibrary virtual_library;
    const auto virtual_result = place(*graph, virtual_library, soft);
    EXPECT_EQ(virtual_result.floorplan.components.size(), 2);
    EXPECT_EQ(virtual_result.floorplan.die, sparse.floorplan.die);
    rapidjson::Document virtual_qor;
    virtual_qor.Parse(virtual_result.qor.c_str());
    ASSERT_FALSE(virtual_qor.HasParseError());
    EXPECT_TRUE(virtual_qor["virtual_fillers"].GetBool());
    EXPECT_EQ(std::count_if(virtual_qor.MemberBegin(), virtual_qor.MemberEnd(), [](const auto& member) { return member.name == "virtual_fillers"; }), 1);
    // Without a count of its own the solver gets enough particles for the grid that it refines.
    auto refined = soft;
    refined.virtual_filler_max_count = 0;
    refined.virtual_filler_fraction = 1;
    refined.auto_bins = true;
    refined.bins = 8;
    refined.bin_max = 64;
    refined.iterations = 20;
    refined.output_dir = (root / "refined_virtual_fillers").string();
    hhds::GraphLibrary refined_library;
    (void)place(*graph, refined_library, refined);
    std::ifstream refined_file(refined.output_dir + "/gp_history.json");
    const std::string refined_text{std::istreambuf_iterator<char>(refined_file), {}};
    rapidjson::Document refined_gp;
    refined_gp.Parse(refined_text.c_str());
    ASSERT_FALSE(refined_gp.HasParseError());
    ASSERT_EQ(refined_gp["bins_x"].GetInt() * refined_gp["bins_y"].GetInt(), 64 * 64);
    EXPECT_GE(refined_gp["virtual_filler_count"].GetInt(), 64 * 64 - 1);
    auto invalid = soft;
    invalid.virtual_filler_max_count = -1;
    EXPECT_THROW(place(*graph, virtual_library, invalid), std::invalid_argument);
  }
  {
    auto core_only = options;
    core_only.halo_x = core_only.halo_y = 1000;
    core_only.cache_dir.clear();
    core_only.output_dir = (root / "core_halo").string();
    core_only.snapshots = true;
    hhds::GraphLibrary untouched;
    const auto same = place(*graph, untouched, core_only);
    EXPECT_EQ(same.floorplan.components, placed.floorplan.components);
    EXPECT_EQ(same.floorplan.die, placed.floorplan.die);
    for (const auto* name : {"before_legalization.def", "after_legalization.def", "after_detailed.def"}) {
      const auto frame = physical::read_def(core_only.output_dir + "/" + name);
      EXPECT_EQ(frame.components.size(), 2);
      EXPECT_EQ(frame.terminals.size(), 3);
      EXPECT_FALSE(frame.nets.empty());
    }
    std::ifstream snapshot(root / "core_halo/gp.json");
    ASSERT_TRUE(snapshot.good());
    const std::string text{std::istreambuf_iterator<char>(snapshot), {}};
    rapidjson::Document json;
    json.Parse(text.c_str());
    ASSERT_FALSE(json.HasParseError());
    EXPECT_STREQ(json["stage"].GetString(), "global_placement_before_legalization");
    ASSERT_EQ(json["nodes"].Size(), 2);
    std::set<std::string> snapshot_names;
    for (const auto& node : json["nodes"].GetArray()) {
      snapshot_names.insert(node[0].GetString());
      EXPECT_TRUE(std::isfinite(node[1].GetDouble()));
      EXPECT_TRUE(std::isfinite(node[2].GetDouble()));
    }
    EXPECT_EQ(snapshot_names, (std::set<std::string>{"logic.inv", "logic.nand"}));
  }
  {
    auto spread = options;
    spread.cache_dir.clear();
    spread.output_dir = (root / "local_spread").string();
    spread.dynamic_bins = true;
    spread.bin_max = spread.local_density_bins = 32;
    spread.local_density_weight = 8;
    spread.local_density_target = .05;
    hhds::GraphLibrary spread_library;
    const auto result = place(*graph, spread_library, spread);
    EXPECT_EQ(result.floorplan.components.size(), placed.floorplan.components.size());
    EXPECT_NE(result.qor.find("\"legal\":true"), std::string::npos);
    std::ifstream spread_report(spread.output_dir + "/gp_history.json");
    const std::string spread_text{std::istreambuf_iterator<char>(spread_report), {}};
    rapidjson::Document spread_json;
    spread_json.Parse(spread_text.c_str());
    ASSERT_FALSE(spread_json.HasParseError());
    EXPECT_EQ(spread_json["local_density_target"].GetDouble(), .05);
    EXPECT_EQ(spread_json["local_density_weight"].GetDouble(), 8);
    auto invalid = spread;
    invalid.local_density_target = -.2;
    EXPECT_THROW(place(*graph, spread_library, invalid), std::invalid_argument);
  }
  EXPECT_FALSE(placed.parasitics->nets.empty());
  EXPECT_TRUE(std::filesystem::exists(root / "place/out.def"));
  double cap = 0;
  for (const auto& net : placed.parasitics->nets) {
    for (const auto& node : net.nodes) {
      cap += node.capacitance_ff;
    }
  }
  EXPECT_GT(cap, 0);
  hhds::GraphLibrary second;
  const auto warm = place(*graph, second, options);
  EXPECT_NE(warm.qor.find("\"hit\":true"), std::string::npos);
  EXPECT_EQ(placed.floorplan.components, warm.floorplan.components);
  EXPECT_EQ(placed.parasitics->identity, warm.parasitics->identity);
  // Supply a real DEF floorplan with fixed instances and IO; they must remain
  // identical while the remaining cells are placed around them.
  auto fixed = placed.floorplan;
  fixed.components.front().place.status = Ann_place::Status::FIXED;
  for (auto& terminal : fixed.terminals) {
    terminal.status = Ann_place::Status::FIXED;
  }
  fixed.terminals.front().x = 0;
  fixed.terminals.front().y = 1360;  // zero-area IO on the edge, halfway through a row
  physical::write_def(fixed, (root / "floorplan.def").string());
  Options imported = options;
  imported.floorplan = (root / "floorplan.def").string();
  imported.cache_dir.clear();
  hhds::GraphLibrary with_floorplan;
  const auto constrained = place(*graph, with_floorplan, imported);
  const auto& original = fixed.components.front();
  const auto found
      = std::find_if(constrained.floorplan.components.begin(), constrained.floorplan.components.end(), [&](const auto& c) { return c.name == original.name; });
  ASSERT_NE(found, constrained.floorplan.components.end());
  EXPECT_EQ(found->place, original.place);
  EXPECT_EQ(constrained.floorplan.terminals, fixed.terminals);
  auto bad = fixed;
  bad.rows.back().y += 2720;
  physical::write_def(bad, (root / "gap.def").string());
  imported.floorplan = (root / "gap.def").string();
  hhds::GraphLibrary invalid;
  EXPECT_THROW(place(*graph, invalid, imported), std::runtime_error);
  // A DIEAREA margin around the rows: generated IO slots sit on the die edge,
  // not on the core boundary.
  auto margin = placed.floorplan;
  margin.components.clear();
  margin.terminals.clear();
  margin.nets.clear();
  for (auto& row : margin.rows) {
    row.x += 4600;
    row.y += 5440;
  }
  margin.die.xh += 2 * 4600;
  margin.die.yh += 2 * 5440;
  physical::write_def(margin, (root / "margin.def").string());
  imported.floorplan = (root / "margin.def").string();
  hhds::GraphLibrary with_margin;
  const auto padded = place(*graph, with_margin, imported);
  ASSERT_EQ(padded.floorplan.terminals.size(), 3);
  for (const auto& t : padded.floorplan.terminals) {
    const auto& die = padded.floorplan.die;
    EXPECT_TRUE(t.x == die.xl || t.x == die.xh || t.y == die.yl || t.y == die.yh) << t.name << " at " << t.x << "," << t.y;
  }
  first.save((root / "graph").string());
  hhds::GraphLibrary reloaded;
  reloaded.load((root / "graph").string());
  auto body = reloaded.find_io("top")->get_graph();
  int count = 0;
  for (auto node : body->body().nodes()) {
    if (node.get_subnode_io()) {
      EXPECT_TRUE(node.attr(attrs::place).has());
      ++count;
    }
  }
  EXPECT_EQ(count, 2);
  options.full = false;
  options.cache_dir.clear();
  hhds::GraphLibrary gp;
  const auto approximate = place(*graph, gp, options);
  EXPECT_FALSE(std::filesystem::exists(root / "place/out.def"));
  EXPECT_TRUE(approximate.parasitics->approximate);
}
TEST(Placement, SignedWiringExtendsMsb) {
  // y (2 bits) = signed a[1]: y[1] must be a[1] again, not a tie cell nor a
  // bit past a's width.
  hhds::GraphLibrary source;
  auto io = source.create_io("top");
  io->add_input("a", 0);
  io->set_bits("a", 2);
  io->add_output("y", 0);
  io->set_bits("y", 2);
  io->add_output("z", 1);
  io->set_bits("z", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto a = graph->get_input_pin("a");
  gu::set_bits(a, 2);
  auto msb = gu::create_get_mask(*graph, a, 1).get_driver_pin(0);
  gu::set_bits(msb, 1);
  gu::set_sign(msb);
  graph->get_output_pin("y").connect_driver(msb);
  auto n = graph->create_node();
  gu::set_type_op(n, Ntype_op::Sub);
  n.set_subnode(inv);
  n.set_name("inv");
  n.create_sink_pin("A").connect_driver(gu::create_get_mask(*graph, a, 0).get_driver_pin(0));
  auto z = n.create_driver_pin("Y");
  gu::set_bits(z, 1);
  graph->get_output_pin("z").connect_driver(z);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = (std::filesystem::path(std::getenv("TEST_TMPDIR")) / "signed").string();
  options.iterations = 30;
  options.bins = 8;
  hhds::GraphLibrary flat;
  const auto placed = place(*graph, flat, options);
  std::map<std::string, std::string> net_of;
  for (const auto& t : placed.floorplan.terminals) {
    net_of[t.name] = t.net;
  }
  EXPECT_EQ(net_of.at("y[0]"), net_of.at("a[1]"));
  EXPECT_EQ(net_of.at("y[1]"), net_of.at("a[1]"));
  EXPECT_EQ(placed.floorplan.components.size(), 1);  // no tie cell
}
// nand(a[0], 1) -> inv -> y, plus a constant output k: the tie cell drives both
// a cell input and a top output that keeps its logical constant. Without
// constants, the same top uses a[1] for both instead (no tie cell needed).
// With unknown_k the output k is an undriven (unknown, `0ub?`) constant instead of a 1.
static std::shared_ptr<hhds::Graph> tie_graph(hhds::GraphLibrary& source, bool constants = true, bool unknown_k = false) {
  auto io = source.create_io("tie_top");
  io->add_input("a", 0);
  io->set_bits("a", 2);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  io->add_output("k", 1);
  io->set_bits("k", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto nand = source.create_io("sky130_fd_sc_hd__nand2_1");
  nand->add_input("A", 0);
  nand->add_input("B", 1);
  nand->add_output("Y", 0);
  auto a = graph->get_input_pin("a");
  gu::set_bits(a, 2);
  auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
  n.set_subnode(nand);
  n.set_name("nand");
  n.create_sink_pin("A").connect_driver(gu::create_get_mask(*graph, a, 0).get_driver_pin(0));
  const auto one = [&] { return constants ? gu::create_const(*graph, *Dlop::create_integer(1)) : gu::create_get_mask(*graph, a, 1).get_driver_pin(0); };
  n.create_sink_pin("B").connect_driver(one());
  auto mid = n.create_driver_pin("Y");
  gu::set_bits(mid, 1);
  auto b = gu::create_typed_node(*graph, Ntype_op::Sub);
  b.set_subnode(inv);
  b.set_name("inv");
  b.create_sink_pin("A").connect_driver(mid);
  auto y = b.create_driver_pin("Y");
  gu::set_bits(y, 1);
  graph->get_output_pin("y").connect_driver(y);
  graph->get_output_pin("k").connect_driver(unknown_k ? gu::create_const(*graph, *Dlop::from_pyrope("0ub?")) : one());
  return graph;
}
TEST(Placement, AFixedFrameFullerThanTheTargetDensityRaisesTheTarget) {
  // Half full against a 0.1 target: no placement reaches it. The target becomes just above what the frame holds
  // (1.15 x, at most held plus a quarter of the room left), and density is never traded for area.
  hhds::GraphLibrary source, placed;
  auto graph = tie_graph(source, false);
  auto o = plain_options();
  o.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  o.core = o.die = {0, 0, 5.52, 2.72};
  o.bins = 2;
  o.density = .1;
  o.iterations = 200;
  o.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/raised_density";
  const auto result = place(*graph, placed, o);
  EXPECT_NO_THROW(check_legality(physical::read_lef(o.lefs), result.floorplan));
  rapidjson::Document qor;
  qor.Parse(result.qor.c_str());
  ASSERT_FALSE(qor.HasParseError());
  EXPECT_DOUBLE_EQ(qor["gp_target_density"].GetDouble(), 1.15 * .5);
  EXPECT_EQ(result.floorplan.die.xh, 5520);
  // A sparse frame keeps its target, however low.
  o.core = o.die = {0, 0, 55.2, 27.2};
  o.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/kept_density";
  hhds::GraphLibrary sparse;
  qor.Parse(place(*graph, sparse, o).qor.c_str());
  ASSERT_FALSE(qor.HasParseError());
  EXPECT_DOUBLE_EQ(qor["gp_target_density"].GetDouble(), .1);
}

TEST(Placement, AFullFixedFrameLegalizesWithTheRaisedDensity) {
  hhds::GraphLibrary source, placed;
  auto graph = tie_graph(source, false);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.core = options.die = {0, 0, 2.76, 2.72};
  options.bins = 2;
  options.legalize_bins = 1;
  options.density = .1;
  options.iterations = 200;
  options.optimization_pending = false;
  options.terminal_legalize_options.padding_sites = 0;
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/full_fixed_frame";
  const auto result = place(*graph, placed, options);
  EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan));
  rapidjson::Document qor;
  qor.Parse(result.qor.c_str());
  ASSERT_FALSE(qor.HasParseError());
  EXPECT_GT(qor["gp_target_density"].GetDouble(), .99);
}

TEST(Placement, ATrialInsideTheRunsOwnFrameKeepsTheDensityItWasPlacedWith) {
  // A frame the run generated, handed back as a floorplan for an incremental trial, is still this run's frame: the
  // target and the hard bin cap the trial asks for stay as asked. The same file as an imported floorplan is a frame
  // the run did not size, and resolves its target from what it holds.
  hhds::GraphLibrary source, placed;
  auto graph = tie_graph(source, false);
  auto o = plain_options();
  o.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  o.bins = 2;
  o.utilization = .5;
  o.density = .5;
  o.iterations = 200;
  const std::string dir = std::string(std::getenv("TEST_TMPDIR")) + "/own_frame";
  o.output_dir = dir + "/reference";
  const auto reference = place(*graph, placed, o);
  rapidjson::Document qor;
  qor.Parse(reference.qor.c_str());
  ASSERT_FALSE(qor.HasParseError());
  EXPECT_DOUBLE_EQ(qor["gp_target_density"].GetDouble(), .5);

  auto frame = reference.floorplan;
  frame.components.clear();
  for (auto& port : frame.terminals) {
    port.status = physical::Status::FIXED;
  }
  std::filesystem::create_directories(dir);
  physical::write_def(frame, dir + "/floorplan.def");
  const auto target = [&](bool own, const char* label) {
    auto trial = o;
    trial.floorplan = dir + "/floorplan.def";
    trial.own_frame = own;
    trial.density = .1;  // far below what the frame holds: only a frame the run did not size raises it
    trial.output_dir = dir + "/" + label;
    hhds::GraphLibrary again;
    rapidjson::Document result;
    result.Parse(place(*graph, again, trial).qor.c_str());
    EXPECT_FALSE(result.HasParseError());
    return result["gp_target_density"].GetDouble();
  };
  EXPECT_DOUBLE_EQ(target(true, "own"), .1);
  EXPECT_GT(target(false, "imported"), .1);
}

TEST(Placement, ASeedFileIsTheRestartSeedOfTheRun) {
  // synth.place.start_map (a forked region starts from its parent's placement): the positions are initial coordinates
  // of the movable cells, applied as a restart seed is, so they are not replaced by the default start of an
  // unplaced cell or by the prototype placement of a fresh design. A name the netlist does not have is ignored.
  hhds::GraphLibrary source, placed, seeded;
  auto graph = tie_graph(source, false);
  auto o = plain_options();
  o.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  o.bins = 2;
  o.iterations = 200;
  const std::string dir = std::string(std::getenv("TEST_TMPDIR")) + "/seed_file";
  o.output_dir = dir + "/reference";
  const auto reference = place(*graph, placed, o);
  EXPECT_FALSE(std::filesystem::exists(o.output_dir + "/restart_seed.json"));
  size_t movable = 0;
  {
    std::ofstream seed(dir + "/seed.tsv");
    for (const auto& c : reference.floorplan.components) {
      if (c.place.status != physical::Status::FIXED && c.place.status != physical::Status::LOCKED) {
        seed << c.name << '\t' << c.place.x << '\t' << c.place.y << '\n';
        ++movable;
      }
    }
    seed << "not_in_the_netlist\t10\t10\n";
  }
  ASSERT_GT(movable, 0u);
  o.seed_file = dir + "/seed.tsv";
  o.output_dir = dir + "/seeded";
  const auto result = place(*graph, seeded, o);
  EXPECT_NO_THROW(check_legality(physical::read_lef(o.lefs), result.floorplan));
  std::ifstream report_file(o.output_dir + "/restart_seed.json");
  const std::string text{std::istreambuf_iterator<char>(report_file), {}};
  rapidjson::Document report;
  report.Parse(text.c_str());
  ASSERT_FALSE(report.HasParseError()) << text;
  EXPECT_EQ(report["reused_movable_cells"].GetUint64(), movable);
  EXPECT_EQ(report["new_movable_cells"].GetUint64(), 0u);

  // A repair or resynthesis trial inherits the command's start map but
  // must use the accepted placement, including every unaffected cell.
  o.previous = std::make_shared<physical::Floorplan>(result.floorplan);
  o.iterations = 0;
  o.output_dir = dir + "/trial";
  {
    std::ofstream stale(o.seed_file);
    for (const auto& c : result.floorplan.components) {
      stale << c.name << "\t0\t0\n";
    }
  }
  hhds::GraphLibrary trial;
  const auto replay = place(*graph, trial, o);
  EXPECT_FALSE(std::filesystem::exists(o.output_dir + "/restart_seed.json"));
  EXPECT_EQ(replay.floorplan.components, result.floorplan.components);
}

struct Tie_fixture {
  std::string name;
  std::vector<std::pair<std::string, bool>> outputs;
  double width = 0.92;
  bool physical = true, disabled = false, geometry = true, symmetric = true;
};
static Options tie_options(const std::string& label, const std::vector<Tie_fixture>& cells) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR")) / ("constant_" + label);
  std::filesystem::create_directories(dir);
  std::ofstream lib(dir / "ties.lib"), lef(dir / "ties.lef");
  lib << "library(test) {\n";
  lef << "VERSION 5.8 ;\n";
  for (const auto& cell : cells) {
    lib << "cell(" << cell.name << ") {\n";
    if (cell.disabled) {
      lib << "dont_use : true;\n";
    }
    if (cell.physical) {
      lef << "MACRO " << cell.name << "\n CLASS CORE ;\n SIZE " << cell.width << " BY 2.72 ;\n SYMMETRY " << (cell.symmetric ? "X Y" : "Y")
          << " ;\n SITE unithd ;\n";
    }
    for (const auto& [pin, value] : cell.outputs) {
      lib << "pin(" << pin << ") { direction:output; function:\"" << (value ? '1' : '0') << "\"; }\n";
      if (cell.physical) {
        lef << " PIN " << pin << "\n DIRECTION OUTPUT ;\n USE SIGNAL ;\n";
        if (cell.geometry) {
          lef << " PORT\n LAYER met1 ;\n RECT 0.1 0.1 0.2 0.2 ;\n END\n";
        }
        lef << " END " << pin << '\n';
      }
    }
    lib << "}\n";
    if (cell.physical) {
      lef << "END " << cell.name << '\n';
    }
  }
  lib << "}\n";
  lef << "END LIBRARY\n";
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", (dir / "ties.lef").string()};
  options.liberty = (dir / "ties.lib").string();
  options.output_dir = (dir / "out").string();
  options.iterations = 0;
  options.bins = 8;
  return options;
}
static std::shared_ptr<hhds::Graph> both_constants(hhds::GraphLibrary& source) {
  auto graph = tie_graph(source);
  graph->get_io()->add_output("low", 2);
  graph->get_io()->set_bits("low", 1);
  graph->get_output_pin("low").connect_driver(gu::create_const(*graph, *Dlop::create_integer(0)));
  return graph;
}
TEST(Placement, GrowthReportShowsMaterializedConstantsAndDoesNotChargeThem) {
  hhds::GraphLibrary source, flat;
  const auto graph = both_constants(source);
  auto options = tie_options("constant_growth", {
                                                    {"HIGH",  {{"H", true}}},
                                                    { "LOW", {{"L", false}}}
  });
  initialize_growth_budget(*graph, options);
  const auto placed = place(*graph, flat, options);
  rapidjson::Document qor;
  qor.Parse(placed.qor.c_str());
  ASSERT_FALSE(qor.HasParseError());
  const auto& growth = qor["growth_budget"];
  EXPECT_EQ(growth["baseline_cells"].GetUint64(), 2U);
  EXPECT_EQ(growth["baseline_constant_cells"].GetUint64(), 0U);
  EXPECT_EQ(growth["cells"].GetUint64(), 5U);
  EXPECT_EQ(growth["constant_cells"].GetUint64(), 3U);
  EXPECT_GT(growth["constant_area_um2"].GetDouble(), 0);
  EXPECT_LT(growth["constant_area_um2"].GetDouble(), growth["area_um2"].GetDouble());
  EXPECT_TRUE(growth["within_budget"].GetBool());  // the tie cells placement minted are not repair growth
}
// With no usable tie master (characterized but absent from the
// LEF) placement refuses by default; the opt-in leaves the constants logical. No tie cell
// is placed. Cell inputs and top outputs keep their values through DEF and graph import.
TEST(Placement, IgnoreTieLeavesConstantsLogicalWithoutAUsableMaster) {
  hhds::GraphLibrary source;
  const auto graph = both_constants(source);
  auto options = tie_options("ignore_tie", {
                                               {"absent_high",  {{"H", true}}, 0.46, false},
                                               { "absent_low", {{"L", false}}, 0.46, false},
  });
  try {
    hhds::GraphLibrary flat;
    (void)place(*graph, flat, options);
    ADD_FAILURE() << "expected the missing tie master to refuse placement";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("synth.place.debug_allow_no_tie_cell"), std::string::npos) << e.what();
  }
  options.ignore_tie = true;
  hhds::GraphLibrary flat;
  const auto placed = place(*graph, flat, options);
  EXPECT_EQ(placed.floorplan.components.size(), 2u);  // nand and inv only
  std::map<std::string, int> tie_of;
  for (const auto& net : placed.floorplan.nets) {
    for (const auto& pin : net.connections) {
      if (pin.instance == "nand" && pin.pin == "B") {
        EXPECT_EQ(net.connections.size(), 1u);
        EXPECT_EQ(net.tie, 1);
      }
      if (pin.instance == "PIN") {
        tie_of[pin.pin] = net.tie;
      }
    }
  }
  EXPECT_EQ(tie_of.at("k"), 1);
  EXPECT_EQ(tie_of.at("low"), 0);
  EXPECT_EQ(tie_of.at("y"), -1);
  const auto def = std::filesystem::path(options.output_dir) / "ignore_tie_roundtrip.def";
  physical::write_def(placed.floorplan, def.string());
  const auto reread = physical::read_def(def.string());
  EXPECT_EQ(reread.nets, placed.floorplan.nets);
  hhds::GraphLibrary imported;
  const auto rebuilt = physical::mapped_graph(imported, reread, physical::read_lef(options.lefs), nullptr);
  const auto inv = rebuilt->get_output_pin("y").get_driver_pin().get_master_node();
  const auto nand = inv.get_sink_pin("A").get_driver_pin().get_master_node();
  ASSERT_FALSE(nand.attr(livehd::attrs::physical_open_inputs).has());
  const auto input = nand.get_sink_pin("B").get_driver_pins();
  ASSERT_EQ(input.size(), 1u);
  ASSERT_TRUE(input.front().is_const());
  EXPECT_FALSE(input.front().const_value()->is_known_zero());
  for (const auto& [port, value] : {
           std::pair{  "k", 1},
           std::pair{"low", 0}
  }) {
    const auto drivers = rebuilt->get_output_pin(port).get_driver_pins();
    ASSERT_EQ(drivers.size(), 1u) << port;
    ASSERT_TRUE(drivers.front().is_const()) << port;
    EXPECT_EQ(drivers.front().const_value()->is_known_zero(), value == 0) << port;
  }
}
TEST(Placement, ConstantDriversUseLibertyPolarityAndPhysicalCandidates) {
  hhds::GraphLibrary source, flat;
  const auto graph = both_constants(source);
  const auto options = tie_options("separate", {
                                                   {"disabled", {{"p", true}}, 0.46, true, true},
                                                   {"absent_lef", {{"p", true}}, 0.46, false},
                                                   {"absent_geometry", {{"p", true}}, 0.46, true, false, false},
                                                   {"z_high", {{"p", true}}},
                                                   {"a_high", {{"upper", true}}},
                                                   {"low_driver", {{"lower", false}}},
  });
  const auto placed = place(*graph, flat, options);
  for (const auto& c : placed.floorplan.components) {
    if (c.name.starts_with("__place_tiehi") || c.name.starts_with("__place_tielo")) {
      const bool high = c.name.starts_with("__place_tiehi");
      EXPECT_EQ(c.macro, high ? "a_high" : "low_driver");
      const auto io = flat.find_io(c.macro);
      ASSERT_TRUE(io);
      ASSERT_EQ(io->get_output_pin_decls().size(), 1);
      EXPECT_EQ(io->get_output_pin_decls().front().name, high ? "upper" : "lower");
    }
  }
  // Each tie must drive both the physical DEF and the logical graph with the
  // actual library pin. Re-placement and ECO must reuse each instance once.
  for (bool eco : {false, true}) {
    auto next = options;
    if (eco) {
      next.previous = std::make_shared<physical::Floorplan>(placed.floorplan);
    }
    hhds::GraphLibrary again;
    const auto result = place(*placed.graph, again, next);
    for (bool value : {false, true}) {
      const std::string instance = value ? "__place_tiehi" : "__place_tielo";
      EXPECT_EQ(
          std::count_if(result.floorplan.components.begin(), result.floorplan.components.end(), [&](const auto& c) { return c.name.starts_with(instance); }),
          value ? 2 : 1);
      bool connected = false;
      for (const auto& net : result.floorplan.nets) {
        for (const auto& pin : net.connections) {
          if (pin.instance.starts_with(instance)) {
            EXPECT_EQ(pin.pin, value ? "upper" : "lower");
            connected = true;
          }
        }
      }
      EXPECT_TRUE(connected);
    }
  }
  EXPECT_FALSE(source.find_io("a_high"));  // Only the private physical library changes.
}
// Imported constant masters are physical netlist cells, rather than logical
// constants. A geometry-only replay must be able to retain their shared nets.
static std::shared_ptr<hhds::Graph> shared_imported_ties(hhds::GraphLibrary& source) {
  auto io = source.create_io("shared_ties");
  for (const auto* name : {"high_a", "high_b", "low_a", "low_b", "high_loaded", "low_loaded"}) {
    io->add_output(name, io->get_output_pin_decls().size());
    io->set_bits(name, 1);
  }
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  for (bool high : {false, true}) {
    auto master = source.create_io(high ? "TIEHI" : "TIELO");
    master->add_output(high ? "H" : "L", 0);
    master->set_bits(high ? "H" : "L", 1);
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(master);
    node.set_name(high ? "shared_high" : "shared_low");
    auto driver = node.create_driver_pin(high ? "H" : "L");
    gu::set_bits(driver, 1);
    graph->get_output_pin(high ? "high_a" : "low_a").connect_driver(driver);
    graph->get_output_pin(high ? "high_b" : "low_b").connect_driver(driver);
    auto load = gu::create_typed_node(*graph, Ntype_op::Sub);
    load.set_subnode(inv);
    load.set_name(high ? "high_load" : "low_load");
    load.create_sink_pin("A").connect_driver(driver);
    auto output = load.create_driver_pin("Y");
    gu::set_bits(output, 1);
    graph->get_output_pin(high ? "high_loaded" : "low_loaded").connect_driver(output);
  }
  return graph;
}
TEST(Placement, PreserveImportedSharedTieMastersAndGraphPhysicalEndpoints) {
  hhds::GraphLibrary source;
  const auto graph = shared_imported_ties(source);
  auto options = tie_options("preserve_imported", {
                                                      {"TIEHI",  {{"H", true}}},
                                                      {"TIELO", {{"L", false}}}
  });
  options.preserve_imported_ties = true;
  options.cache_dir = options.output_dir + "/cache";
  const std::map<std::string, std::string> expected_masters{
      {"shared_high",                  "TIEHI"},
      { "shared_low",                  "TIELO"},
      {  "high_load", "sky130_fd_sc_hd__inv_1"},
      {   "low_load", "sky130_fd_sc_hd__inv_1"}
  };
  using Endpoints = std::set<std::pair<std::string, std::string>>;
  const std::multiset<Endpoints> expected_nets{
      {{"shared_high", "H"}, {"PIN", "high_a"}, {"PIN", "high_b"}, {"high_load", "A"}},
      {{"shared_low", "L"}, {"PIN", "low_a"}, {"PIN", "low_b"}, {"low_load", "A"}},
      {{"high_load", "Y"}, {"PIN", "high_loaded"}},
      {{"low_load", "Y"}, {"PIN", "low_loaded"}}
  };
  const auto check = [&](const Result& placed) {
    std::map<std::string, std::string> masters;
    for (const auto& c : placed.floorplan.components) {
      masters.emplace(c.name, c.macro);
    }
    EXPECT_EQ(masters, expected_masters);
    std::multiset<Endpoints> nets;
    for (const auto& net : placed.floorplan.nets) {
      Endpoints endpoints;
      for (const auto& pin : net.connections) {
        endpoints.emplace(pin.instance, pin.pin);
      }
      nets.insert(endpoints);
    }
    EXPECT_EQ(nets, expected_nets);
    for (bool high : {false, true}) {
      for (const auto* output : {high ? "high_a" : "low_a", high ? "high_b" : "low_b"}) {
        const auto drivers = placed.graph->get_output_pin(output).get_driver_pins();
        ASSERT_EQ(drivers.size(), 1);
        EXPECT_EQ(drivers.front().get_master_node().get_name(), high ? "shared_high" : "shared_low");
        EXPECT_EQ(drivers.front().get_port_id(), 0);
        EXPECT_EQ(drivers.front().get_master_node().get_subnode_io()->get_name(), high ? "TIEHI" : "TIELO");
      }
    }
    for (auto node : placed.graph->body().nodes()) {
      if (node.get_name() != "high_load" && node.get_name() != "low_load") {
        continue;
      }
      for (auto pin : node.inp_pins()) {
        const auto drivers = pin.get_driver_pins();
        ASSERT_EQ(drivers.size(), 1);
        EXPECT_EQ(drivers.front().get_master_node().get_name(), node.get_name() == "high_load" ? "shared_high" : "shared_low");
      }
    }
    rapidjson::Document qor;
    qor.Parse(placed.qor.c_str());
    EXPECT_TRUE(qor["preserve_imported_ties"].GetBool());
  };
  hhds::GraphLibrary flat;
  const auto first = place(*graph, flat, options);
  check(first);
  // Shared sources must not follow whichever single user happens to be last.
  // A timing snapshot and a warm placement retain the same exact topology.
  auto retained = options;
  retained.previous = std::make_shared<physical::Floorplan>(first.floorplan);
  retained.retain_placement = true;
  hhds::GraphLibrary kept;
  const auto snapshot = place(*first.graph, kept, retained);
  check(snapshot);
  for (const auto& c : snapshot.floorplan.components) {
    const auto old = std::find_if(first.floorplan.components.begin(), first.floorplan.components.end(), [&](const auto& x) { return x.name == c.name; });
    ASSERT_NE(old, first.floorplan.components.end());
    EXPECT_EQ(c.place.x, old->place.x);
    EXPECT_EQ(c.place.y, old->place.y);
  }
  hhds::GraphLibrary warm;
  check(place(*graph, warm, options));
  const auto environment = [&] {
    std::ifstream file(options.cache_dir + "/placement.json");
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    rapidjson::Document doc;
    doc.Parse(text.c_str());
    return std::string(doc["environment"].GetString());
  };
  const auto preserved_key = environment();
  options.preserve_imported_ties = false;
  hhds::GraphLibrary split_library;
  const auto split = place(*graph, split_library, options);
  EXPECT_NE(environment(), preserved_key);
  EXPECT_EQ(split.floorplan.components.size(), 8);
  EXPECT_EQ(split.floorplan.nets.size(), 8);
  for (const auto& net : split.floorplan.nets) {
    EXPECT_EQ(net.connections.size(), 2);
  }
}
TEST(Placement, PreserveSharedTieDoesNotLocalizeItsOtherSingleLoadOutput) {
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("dual_tie");
  for (const auto* name : {"high_a", "high_b", "low"}) {
    io->add_output(name, io->get_output_pin_decls().size());
    io->set_bits(name, 1);
  }
  auto graph = io->create_graph();
  auto master = source.create_io("DUAL_TIE");
  master->add_output("H", 0);
  master->add_output("L", 1);
  master->set_bits("H", 1);
  master->set_bits("L", 1);
  auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
  node.set_subnode(master);
  node.set_name("shared");
  auto high = node.create_driver_pin("H");
  auto low = node.create_driver_pin("L");
  gu::set_bits(high, 1);
  gu::set_bits(low, 1);
  graph->get_output_pin("high_a").connect_driver(high);
  graph->get_output_pin("high_b").connect_driver(high);
  graph->get_output_pin("low").connect_driver(low);
  auto options = tie_options("preserve_dual", {
                                                  {"DUAL_TIE", {{"H", true}, {"L", false}}}
  });
  options.preserve_imported_ties = true;
  options.snapshots = true;
  const auto result = place(*graph, flat, options);
  ASSERT_EQ(result.floorplan.components.size(), 1);
  EXPECT_EQ(result.floorplan.components.front().name, "shared");
  EXPECT_EQ(result.floorplan.components.front().macro, "DUAL_TIE");
  const auto snapshot = physical::read_def(options.output_dir + "/after_detailed.def");
  ASSERT_EQ(snapshot.components.size(), 1);
  // No one-load localization may move the shared cell after detailed placement.
  EXPECT_EQ(result.floorplan.components.front().place.x, snapshot.components.front().place.x);
  EXPECT_EQ(result.floorplan.components.front().place.y, snapshot.components.front().place.y);
  EXPECT_EQ(result.floorplan.nets.size(), 2);
}
TEST(Placement, PreserveImportedTiesStillMaterializesLogicalConstantsPerLoad) {
  hhds::GraphLibrary source, flat;
  auto options = tie_options("preserve_logical", {
                                                     {"TIEHI",  {{"H", true}}},
                                                     {"TIELO", {{"L", false}}}
  });
  options.preserve_imported_ties = true;
  const auto placed = place(*both_constants(source), flat, options);
  EXPECT_EQ(std::count_if(placed.floorplan.components.begin(), placed.floorplan.components.end(),
                          [](const auto& cell) { return cell.name.starts_with("__place_tiehi"); }),
            2);
  EXPECT_EQ(std::count_if(placed.floorplan.components.begin(), placed.floorplan.components.end(),
                          [](const auto& cell) { return cell.name.starts_with("__place_tielo"); }),
            1);
  for (const auto& net : placed.floorplan.nets) {
    const bool tie = std::any_of(net.connections.begin(), net.connections.end(), [](const auto& pin) { return pin.instance.starts_with("__place_tie"); });
    if (tie) {
      EXPECT_EQ(net.connections.size(), 2);
    }
  }
}
TEST(Placement, RetainedOriginalNetlistRecreatesSavedTieCells) {
  hhds::GraphLibrary source, flat;
  const auto graph = both_constants(source);
  auto options = tie_options("retain_ties", {
                                                {"tie_lo", {{"lo", false}}},
                                                {"tie_hi",  {{"hi", true}}}
  });
  const auto placed = place(*graph, flat, options);
  options.previous = std::make_shared<physical::Floorplan>(placed.floorplan);
  options.retain_placement = true;
  hhds::GraphLibrary retained;
  const auto result = place(*graph, retained, options);
  ASSERT_EQ(result.floorplan.components.size(), placed.floorplan.components.size());
  for (const auto& cell : result.floorplan.components) {
    const auto old = std::find_if(placed.floorplan.components.begin(), placed.floorplan.components.end(), [&](const auto& c) { return c.name == cell.name; });
    ASSERT_NE(old, placed.floorplan.components.end());
    EXPECT_EQ(cell.macro, old->macro);
    EXPECT_EQ(cell.place.x, old->place.x);
    EXPECT_EQ(cell.place.y, old->place.y);
    EXPECT_EQ(cell.place.orientation, old->place.orientation);
  }
  auto missing = std::make_shared<physical::Floorplan>(placed.floorplan);
  std::erase_if(missing->components, [](const auto& cell) { return cell.name.starts_with("__place_tiehi"); });
  options.previous = missing;
  hhds::GraphLibrary rejected;
  EXPECT_THROW(place(*graph, rejected, options), std::runtime_error);
}
// An unknown (X) constant that reaches a mapped cell input is a synthesis don't-care
// (`assign y = 'x` in the RTL). The default refuses it by name; unknown_const_zero ties it
// low (a legal refinement) through the usual tie cell and counts what it tied.
TEST(Placement, UnknownConstantIsRefusedUnlessTiedLowByOption) {
  const auto build = [](hhds::GraphLibrary& source) {
    auto io = source.create_io("x_top");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
    inv->add_input("A", 0);
    inv->add_output("Y", 0);
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(inv);
    n.set_name("inv");
    n.create_sink_pin("A").connect_driver(gu::create_const(*graph, *Dlop::from_pyrope("0ub?")));
    auto y = n.create_driver_pin("Y");
    gu::set_bits(y, 1);
    graph->get_output_pin("y").connect_driver(y);
    return graph;
  };
  const auto options = tie_options("unknown", {
                                                  {"tie_lo", {{"lo", false}}},
                                                  {"tie_hi",  {{"hi", true}}}
  });
  {
    hhds::GraphLibrary source, flat;
    const auto graph = build(source);
    try {
      (void)place(*graph, flat, options);
      FAIL() << "an unknown constant reached a physical net without the opt-in";
    } catch (const std::runtime_error& e) {
      EXPECT_NE(std::string(e.what()).find("unknown constant"), std::string::npos) << e.what();
    }
  }
  hhds::GraphLibrary source, flat;
  const auto graph = build(source);
  auto tied = options;
  tied.unknown_const_zero = true;
  const auto placed = place(*graph, flat, tied);
  EXPECT_EQ(placed.unknown_const_tied, 1);
  EXPECT_EQ(
      std::count_if(placed.floorplan.components.begin(), placed.floorplan.components.end(), [](const auto& c) { return c.name.starts_with("__place_tielo"); }),
      1);
}
// The same don't-care on a TOP-LEVEL output rather than a cell input: an undriven output port
// (the OpenROAD flow resolves it with `setundef -zero` before its tie cells). It is refused by
// default and gets the low tie cell under unknown_const_zero.
TEST(Placement, UnknownConstantOnATopOutputIsRefusedUnlessTiedLow) {
  hhds::GraphLibrary source;
  auto graph = tie_graph(source, true, true);
  auto options = plain_options();
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/unknown_constant_output";
  options.iterations = 20;
  options.bins = 8;
  hhds::GraphLibrary refused;
  try {
    (void)place(*graph, refused, options);
    ADD_FAILURE() << "an unknown constant on a physical net was accepted";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("unknown constant"), std::string::npos) << e.what();
  }
  options.unknown_const_zero = true;
  hhds::GraphLibrary tied;
  const auto placed = place(*graph, tied, options);
  EXPECT_EQ(placed.unknown_const_tied, 1);
  const bool low
      = std::any_of(placed.floorplan.components.begin(), placed.floorplan.components.end(), [](const auto& c) { return c.name.starts_with("__place_tielo"); });
  EXPECT_TRUE(low) << "the unknown output bit should be driven by the low tie cell";
}
TEST(Placement, DualConstantDriverDeclaresAndPreservesAllLibraryOutputs) {
  hhds::GraphLibrary source, flat;
  const auto graph = both_constants(source);
  const auto options = tie_options("dual", {
                                               {"supply_pair", {{"plus", true}, {"minus", false}}}
  });
  const auto placed = place(*graph, flat, options);
  ASSERT_EQ(flat.find_io("supply_pair")->get_output_pin_decls().size(), 2);
  for (bool value : {false, true}) {
    const std::string instance = value ? "__place_tiehi" : "__place_tielo";
    bool connected = false;
    for (const auto& net : placed.floorplan.nets) {
      for (const auto& pin : net.connections) {
        if (pin.instance.starts_with(instance)) {
          EXPECT_EQ(pin.pin, value ? "plus" : "minus");
          connected = true;
        }
      }
    }
    EXPECT_TRUE(connected);
  }
}
TEST(Placement, MissingConstantModelNeverGuessesFromLefOrPinName) {
  for (bool empty_library : {false, true}) {
    hhds::GraphLibrary source, flat;
    const auto graph = both_constants(source);
    auto options = tie_options("missing_" + std::to_string(empty_library), {
                                                                               {"only_high", {{"not_a_conventional_pin", true}}}
    });
    if (empty_library) {
      options.liberty.clear();
    }
    try {
      (void)place(*graph, flat, options);
      FAIL() << "Missing constant-0 model accepted";
    } catch (const std::runtime_error& e) {
      EXPECT_NE(std::string(e.what()).find("constant-0"), std::string::npos) << e.what();
    }
  }
}
// The generated N/FS rows are decided from the mapped cells alone; a tie
// master without SYMMETRY X must not land in (or be offered) an FS row.
TEST(Placement, ConstantDriverWithoutSymmetryXAvoidsFlippedRows) {
  const auto all_n = [](const physical::Floorplan& fp) {
    return std::all_of(fp.rows.begin(), fp.rows.end(), [](const auto& r) { return r.orientation == Ann_place::Orientation::N; });
  };
  {  // Only a non-flippable tie: generated rows fall back to all-N.
    hhds::GraphLibrary source, flat;
    const auto graph = tie_graph(source);
    const auto options = tie_options("flipless_only", {
                                                          {"flipless_high", {{"p", true}}, 0.46, true, false, true, false}
    });
    const auto placed = place(*graph, flat, options);
    EXPECT_TRUE(all_n(placed.floorplan));
    for (const auto& c : placed.floorplan.components) {
      EXPECT_EQ(c.place.orientation, Ann_place::Orientation::N) << c.name;
    }
  }
  hhds::GraphLibrary sym_source, sym_flat;
  const auto sym_graph = tie_graph(sym_source);
  const auto sym_options = tie_options("flipless_smaller", {
                                                               {"flipless_high", {{"p", true}}, 0.46, true, false, true, false},
                                                               {"flippable_high", {{"p", true}}},
  });
  {  // A larger X-symmetric tie outranks a smaller non-flippable one; rows still alternate.
    const auto placed = place(*sym_graph, sym_flat, sym_options);
    EXPECT_FALSE(all_n(placed.floorplan));
    const auto tie = std::find_if(placed.floorplan.components.begin(), placed.floorplan.components.end(),
                                  [](const auto& c) { return c.name.starts_with("__place_tiehi"); });
    ASSERT_NE(tie, placed.floorplan.components.end());
    EXPECT_EQ(tie->macro, "flippable_high");
    // A user floorplan with FS rows cannot take the non-flippable tie at all.
    auto frame = placed.floorplan;
    frame.components.clear();
    frame.terminals.clear();
    frame.nets.clear();
    const auto def = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "flipless_rows.def";
    physical::write_def(frame, def.string());
    hhds::GraphLibrary source, flat;
    const auto graph = tie_graph(source);
    auto options = tie_options("flipless_def", {
                                                   {"flipless_high", {{"p", true}}, 0.46, true, false, true, false}
    });
    options.floorplan = def.string();
    try {
      (void)place(*graph, flat, options);
      FAIL() << "non-X-symmetric tie accepted for FS rows";
    } catch (const std::runtime_error& e) {
      EXPECT_NE(std::string(e.what()).find("constant-1"), std::string::npos) << e.what();
    }
  }
  {  // A cached N/FS frame from a tie-free run is still regenerable: an edit that
     // now needs the non-flippable tie falls back to all-N, exactly as cold.
    auto options = tie_options("flipless_cached", {
                                                      {"flipless_high", {{"p", true}}, 0.46, true, false, true, false}
    });
    options.cache_dir = options.output_dir + "/cache";
    hhds::GraphLibrary first_source, first_flat;
    const auto first = place(*tie_graph(first_source, false), first_flat, options);
    ASSERT_FALSE(all_n(first.floorplan));
    ASSERT_TRUE(std::filesystem::is_regular_file(options.cache_dir + "/floorplan.def"));
    hhds::GraphLibrary source, flat;
    const auto placed = place(*tie_graph(source), flat, options);
    EXPECT_TRUE(all_n(placed.floorplan));
    bool tie = false;
    for (const auto& c : placed.floorplan.components) {
      EXPECT_EQ(c.place.orientation, Ann_place::Orientation::N) << c.name;
      tie |= c.name.starts_with("__place_tiehi");
    }
    EXPECT_TRUE(tie);
  }
}
TEST(Placement, ReplaceKeepsLocalTiesForConstantOutput) {
  hhds::GraphLibrary source;
  auto graph = tie_graph(source);
  auto options = plain_options();
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/tie";
  options.iterations = 20;
  options.bins = 8;
  hhds::GraphLibrary first;
  const auto placed = place(*graph, first, options);
  // Timing/repair/resynth rounds retain the local sources in the placed graph.
  for (const bool eco : {false, true}) {
    auto again = options;
    if (eco) {
      again.previous = std::make_shared<physical::Floorplan>(placed.floorplan);
    }
    hhds::GraphLibrary second;
    const auto replaced = place(*placed.graph, second, again);
    unsigned ties = 0;
    for (const auto& c : replaced.floorplan.components) {
      ties += c.name.starts_with("__place_tiehi");
    }
    EXPECT_EQ(ties, 2) << "eco=" << eco;
    std::string k_net;
    for (const auto& t : replaced.floorplan.terminals) {
      if (t.name == "k") {
        k_net = t.net;
      }
    }
    // Constant users retain separate local drivers across repeated/ECO runs.
    bool shared = false;
    for (const auto& net : replaced.floorplan.nets) {
      if (net.name != k_net) {
        continue;
      }
      for (const auto& c : net.connections) {
        shared |= c.instance == "nand" && c.pin == "B";
      }
    }
    EXPECT_FALSE(shared) << "eco=" << eco;
  }
}
TEST(Placement, PreviousFrameKeepsIoPositionsAndSlotsNewOnes) {
  hhds::GraphLibrary source;
  auto graph = tie_graph(source);
  auto options = plain_options();
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/io_frame";
  options.iterations = 20;
  options.bins = 8;
  hhds::GraphLibrary first;
  const auto placed = place(*graph, first, options);
  // Previous frame (as a resynth trial passes it): swap two PLACED pins and drop
  // one, which then counts as a new top-level port.
  auto frame = placed.floorplan;
  ASSERT_EQ(frame.terminals.size(), 4);
  std::map<std::string, physical::Terminal*> by_name;
  for (auto& t : frame.terminals) {
    by_name[t.name] = &t;
  }
  ASSERT_NE(by_name.at("a[0]")->status, Ann_place::Status::FIXED);
  std::swap(by_name.at("a[0]")->x, by_name.at("y")->x);
  std::swap(by_name.at("a[0]")->y, by_name.at("y")->y);
  std::erase_if(frame.terminals, [](const auto& t) { return t.name == "k"; });
  options.previous = std::make_shared<physical::Floorplan>(frame);
  hhds::GraphLibrary second;
  const auto replaced = place(*graph, second, options);
  ASSERT_EQ(replaced.floorplan.terminals.size(), 4);
  const auto& die = replaced.floorplan.die;
  for (const auto& t : replaced.floorplan.terminals) {
    const auto old = std::find_if(frame.terminals.begin(), frame.terminals.end(), [&](const auto& p) { return p.name == t.name; });
    if (old != frame.terminals.end()) {
      EXPECT_EQ(t.x, old->x) << t.name;
      EXPECT_EQ(t.y, old->y) << t.name;
      continue;
    }
    EXPECT_EQ(t.name, "k");
    EXPECT_TRUE(t.x == die.xl || t.x == die.xh || t.y == die.yl || t.y == die.yh) << t.x << "," << t.y;
    for (const auto& p : frame.terminals) {
      EXPECT_FALSE(p.x == t.x && p.y == t.y) << "new pin k on top of " << p.name;
    }
  }
}
TEST(Placement, FixedDieAndCoreSnapInwardAndKeepPinsOnTheDie) {
  hhds::GraphLibrary source;
  auto graph = tie_graph(source);
  auto options = plain_options();
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/fixed_frame";
  options.iterations = 20;
  options.bins = 8;
  // utilization/aspect are ignored once a frame is given: the 0.46 x 2.72 um site grid snaps the
  // 2..38.01 x 2..37.9 um core inward to x 2.3..37.72 (77 sites) and y 2.72..35.36 (12 rows).
  options.die = {0, 0, 40, 40};
  options.core = {2, 2, 38.01, 37.9};
  hhds::GraphLibrary first;
  const auto placed = place(*graph, first, options);
  const auto& fp = placed.floorplan;
  EXPECT_EQ(fp.die.xl, 0);
  EXPECT_EQ(fp.die.yl, 0);
  EXPECT_EQ(fp.die.xh, 40000);
  EXPECT_EQ(fp.die.yh, 40000);
  ASSERT_EQ(fp.rows.size(), 12);
  EXPECT_EQ(fp.rows.front().x, 2300);
  EXPECT_EQ(fp.rows.front().y, 2720);
  EXPECT_EQ(fp.rows.front().count, 77);
  EXPECT_EQ(fp.rows.back().y, 2720 + 11 * 2720);
  ASSERT_EQ(fp.terminals.size(), 4);
  for (const auto& t : fp.terminals) {
    EXPECT_TRUE(t.x == fp.die.xl || t.x == fp.die.xh || t.y == fp.die.yl || t.y == fp.die.yh) << t.name;
  }
  {  // The staged macro/cell passes feed their own frame back as an imported floorplan while the
     // original die/core options stay set: the imported frame wins and the run must not refuse.
    auto frame = fp;
    frame.components.clear();
    frame.terminals.clear();
    frame.nets.clear();
    const auto def = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "fixed_frame_import.def";
    physical::write_def(frame, def.string());
    auto staged = options;
    staged.floorplan = def.string();
    staged.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/fixed_frame_staged";
    hhds::GraphLibrary again;
    const auto restaged = place(*graph, again, staged);
    EXPECT_EQ(restaged.floorplan.rows.size(), fp.rows.size());
    EXPECT_EQ(restaged.floorplan.rows.front().x, fp.rows.front().x);
  }
  // A lone die doubles as the core; the same cells fit, so only the frame changes.
  options.core.clear();
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/fixed_die_only";
  hhds::GraphLibrary second;
  const auto die_only = place(*graph, second, options);
  EXPECT_EQ(die_only.floorplan.rows.front().x, 0);
  EXPECT_EQ(die_only.floorplan.rows.front().count, 86);
  EXPECT_EQ(die_only.floorplan.rows.size(), 14);
  // The frame is validated up front: a core outside the die and a core too small for the cells.
  options.die = {0, 0, 40, 40};
  options.core = {2, 2, 60, 38};
  hhds::GraphLibrary third;
  EXPECT_ANY_THROW(place(*graph, third, options));
  options.core = {2, 2, 3, 3};
  hhds::GraphLibrary fourth;
  EXPECT_ANY_THROW(place(*graph, fourth, options));
}
TEST(Placement, TimingSnapshotRetainsUnlegalizedGeometryAndPhysicalRc) {
  hhds::GraphLibrary source, first, imported;
  auto graph = tie_graph(source);
  auto options = plain_options();
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/timing_snapshot";
  options.iterations = 20;
  options.bins = 8;
  const auto placed = place(*graph, first, options);
  auto frame = placed.floorplan;
  ASSERT_GT(frame.components.size(), 1);
  frame.components[1].place.x = frame.components[0].place.x;
  frame.components[1].place.y = frame.components[0].place.y;
  frame.components[0].place.x += 1;  // Deliberately off-grid: timing never repairs it.
  options.previous = std::make_shared<physical::Floorplan>(frame);
  options.retain_placement = true;
  const auto snapshot = place(*placed.graph, imported, options);
  ASSERT_EQ(snapshot.floorplan.components.size(), frame.components.size());
  for (const auto& cell : snapshot.floorplan.components) {
    const auto old = std::find_if(frame.components.begin(), frame.components.end(), [&](const auto& c) { return c.name == cell.name; });
    ASSERT_NE(old, frame.components.end());
    EXPECT_EQ(cell.macro, old->macro);
    EXPECT_EQ(cell.place, old->place);
  }
  EXPECT_NE(snapshot.qor.find("\"mode\":\"timing_snapshot\""), std::string::npos);
  EXPECT_NE(snapshot.qor.find("\"legal\":false"), std::string::npos);
  ASSERT_TRUE(snapshot.parasitics);
  EXPECT_TRUE(std::any_of(snapshot.parasitics->nets.begin(), snapshot.parasitics->nets.end(), [](const auto& net) {
    return std::any_of(net.nodes.begin(), net.nodes.end(), [](const auto& node) { return node.capacitance_ff > 0; });
  }));
  options.previous.reset();
  hhds::GraphLibrary invalid;
  EXPECT_THROW((void)place(*placed.graph, invalid, options), std::invalid_argument);
}

TEST(Placement, MovableHardMacrosPreserveNonintegralDimensionsAndPins) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "mixed_hard_macros";
  std::filesystem::create_directories(dir);
  {
    std::ofstream lef(dir / "macros.lef");
    lef << R"(VERSION 5.8 ;
MACRO mixed_ram_a
 CLASS BLOCK ; SIZE 1.03 BY 17.01 ; SYMMETRY X Y ;
 PIN A
  DIRECTION INPUT ; USE SIGNAL ;
  PORT LAYER met1 ; RECT 0 0.1 0.1 0.2 ; END
 END A
 PIN Z
  DIRECTION OUTPUT ; USE SIGNAL ;
  PORT LAYER met1 ; RECT 0.93 0.1 1.03 0.2 ; END
 END Z
END mixed_ram_a
MACRO mixed_ram_b
 CLASS BLOCK ; SIZE 2.11 BY 16.41 ; SYMMETRY X Y ;
 PIN A
  DIRECTION INPUT ; USE SIGNAL ;
  PORT LAYER met1 ; RECT 0 0.1 0.1 0.2 ; END
 END A
 PIN Z
  DIRECTION OUTPUT ; USE SIGNAL ;
  PORT LAYER met1 ; RECT 2.01 0.1 2.11 0.2 ; END
 END Z
END mixed_ram_b
END LIBRARY
)";
  }
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("mixed");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (const auto& [master, instance] : std::vector<std::pair<std::string, std::string>>{
           {           "mixed_ram_a", "ram0"},
           {           "mixed_ram_b", "ram1"},
           {"sky130_fd_sc_hd__inv_1",  "inv"}
  }) {
    auto cell_io = source.create_io(master);
    cell_io->add_input("A", 0);
    const std::string output = instance == "inv" ? "Y" : "Z";
    cell_io->add_output(output, 0);
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_name(instance);
    node.set_subnode(cell_io);
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin(output);
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", (dir / "macros.lef").string()};
  options.output_dir = (dir / "out").string();
  options.cache_dir = (dir / "cache").string();
  options.iterations = 20;
  options.bins = 8;
  options.utilization = 0.02;  // enough rows that a macro origin can land on an odd (FS) row
  const auto result = place(*graph, flat, options);
  ASSERT_EQ(result.floorplan.components.size(), 3);
  for (const auto& c : result.floorplan.components) {
    if (c.name == "ram0" || c.name == "ram1") {
      const bool first = c.name == "ram0";
      EXPECT_EQ(c.place.width, first ? 1030 : 2110);
      EXPECT_EQ(c.place.height, first ? 17010 : 16410);
      EXPECT_EQ(c.place.orientation, Ann_place::Orientation::N);
      const auto pin = result.pin_locations.at(c.name + ":Z");
      EXPECT_DOUBLE_EQ(pin.first, c.place.x + (first ? 980 : 2060));
      EXPECT_DOUBLE_EQ(pin.second, c.place.y + 150);
    }
  }
  const auto tech = physical::read_lef(options.lefs);
  EXPECT_NO_THROW(check_legality(tech, result.floorplan));
  EXPECT_NO_THROW(physical::verify_def_roundtrip(result.floorplan, physical::read_def((dir / "out/out.def").string())));
  // A warm cache hit locks the macros: they must keep N (not the row's FS)
  // and the same pins as the cold run.
  hhds::GraphLibrary again;
  const auto warm = place(*graph, again, options);
  EXPECT_NE(warm.qor.find("\"hit\":true"), std::string::npos);
  EXPECT_EQ(result.floorplan.components, warm.floorplan.components);
  for (const auto* name : {"ram0:Z", "ram1:Z"}) {
    EXPECT_EQ(result.pin_locations.at(name), warm.pin_locations.at(name)) << name;
  }
}
TEST(Placement, AutomaticHaloUsesPlacementRowHeightAndPreservesOverrides) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "automatic_halo";
  std::filesystem::create_directories(dir);
  std::ifstream technology("inou/lefdef/tests/data/sky130hd.tlef");
  std::stringstream technology_text;
  technology_text << technology.rdbuf();
  auto technology_lef = technology_text.str();
  const auto grid = technology_lef.find("MANUFACTURINGGRID 0.005");
  ASSERT_NE(grid, std::string::npos);
  technology_lef.replace(grid, std::string("MANUFACTURINGGRID 0.005").size(), "MANUFACTURINGGRID 0.001");
  const auto tech_lef = dir / "tech.lef";
  std::ofstream(tech_lef) << technology_lef;
  hhds::GraphLibrary source;
  auto io = source.create_io("automatic_halo");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto cell = source.create_io("halo_cell"), ram = source.create_io("halo_ram");
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (const auto& master : {ram, cell}) {
    master->add_input("A", 0);
    master->add_output("Y", 0);
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(master);
    node.set_name(std::string(master->get_name()));
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin("Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  for (const auto& [name, width, height] : {
           std::tuple{    "staggered", .054,  .270},
           std::tuple{"vertical", .190, 1.400},
           std::tuple{ "sky130hd", .460, 2.720}
  }) {
    SCOPED_TRACE(name);
    const auto lef = dir / (std::string(name) + ".lef");
    std::ofstream(lef) << std::format(R"(VERSION 5.8 ;
SITE aaa_unused
 CLASS CORE ; SIZE 0.001 BY 0.001 ;
END aaa_unused
SITE halo_site
 CLASS CORE ; SIZE {} BY {} ; SYMMETRY Y ;
END halo_site
MACRO halo_cell
 CLASS CORE ; SITE halo_site ; SIZE {} BY {} ; SYMMETRY X Y ;
 PIN A
 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER met1 ; RECT 0 0 {} {} ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER met1 ; RECT 0 0 {} {} ; END
 END Y
END halo_cell
MACRO halo_ram
 CLASS BLOCK ; SIZE {} BY {} ; SYMMETRY X Y ;
 PIN A
 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER met1 ; RECT 0 0 {} {} ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER met1 ; RECT 0 0 {} {} ; END
 END Y
END halo_ram
END LIBRARY
)",
                                      width, height, 2 * width, height, width, height, width, height, 3 * height, 4 * height, width, height, 3 * height,
                                      4 * height);
    for (auto node : graph->body().nodes()) {
      if (node.get_subnode_io() == ram) {
        Ann_place pose(std::llround(20 * height / width) * std::llround(width * 1000), std::llround(20 * height * 1000), std::llround(3 * height * 1000),
                       std::llround(4 * height * 1000));
        pose.status = physical::Status::FIXED;
        node.attr(attrs::place).set(pose);
      }
    }
    auto options = plain_options();
    options.lefs = {tech_lef.string(), lef.string()};
    options.halo_x = options.halo_y = -1;
    options.iterations = 0;
    options.density = .5;
    options.bins = 4;
    options.core = {0, 0, 60 * height, 60 * height};
    options.output_dir = (dir / name).string();
    options.cache_dir = (dir / (std::string(name) + "_cache")).string();
    const auto run = [&](const Options& run_options, double x, double y) {
      hhds::GraphLibrary flat;
      auto placed = place(*graph, flat, run_options);
      rapidjson::Document qor;
      qor.Parse(placed.qor.c_str());
      EXPECT_DOUBLE_EQ(qor["halo"]["x_um"].GetDouble(), x);
      EXPECT_DOUBLE_EQ(qor["halo"]["y_um"].GetDouble(), y);
      EXPECT_EQ(qor["halo"]["x_dbu"].GetInt64(), std::llround(std::ceil(x / width - 1e-9) * width * 1000));
      EXPECT_EQ(qor["halo"]["y_dbu"].GetInt64(), std::llround(std::ceil(y / height - 1e-9) * height * 1000));
      EXPECT_NO_THROW(check_placed_legality(placed, run_options));
      return qor["incremental"]["hit"].GetBool();
    };
    EXPECT_FALSE(run(options, 10 * height, 10 * height));
    EXPECT_TRUE(run(options, 10 * height, 10 * height));
    options.halo_x = options.halo_y = 0;
    EXPECT_FALSE(run(options, 0, 0));
    options.halo_x = 2 * height;
    options.halo_y = height;
    EXPECT_FALSE(run(options, 2 * height, height));
    options.halo_x = options.halo_y = -1;
    options.cell_halo = std::pair{11 * height, 0.};
    hhds::GraphLibrary invalid;
    EXPECT_THROW(place(*graph, invalid, options), std::invalid_argument);
    options.cell_halo = std::pair{0., 0.};
    options.final_cells = true;
    options.optimization_pending = false;
    EXPECT_FALSE(run(options, 0, 0));
    rapidjson::Document flow;
    std::ifstream file(options.output_dir + "/flow.json");
    std::stringstream text;
    text << file.rdbuf();
    flow.Parse(text.str().c_str());
    ASSERT_TRUE(flow.HasMember("macro_halo_um"));
    EXPECT_DOUBLE_EQ(flow["macro_halo_um"][0].GetDouble(), 10 * height);
    EXPECT_DOUBLE_EQ(flow["macro_halo_um"][1].GetDouble(), 10 * height);
  }
}
TEST(Placement, MacroHaloSpacingPinsCacheAndEco) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "halos";
  std::filesystem::create_directories(dir);
  std::ofstream(dir / "ram.lef") << R"(VERSION 5.8 ;
MACRO halo_ram
 CLASS BLOCK ; SIZE 3.17 BY 5.19 ; SYMMETRY X Y ;
 PIN A
  DIRECTION INPUT ; USE SIGNAL ;
  PORT LAYER met1 ; RECT 0 0.1 0.1 0.2 ; END
 END A
 PIN Z
  DIRECTION OUTPUT ; USE SIGNAL ;
  PORT LAYER met1 ; RECT 3.07 0.1 3.17 0.2 ; END
 END Z
END halo_ram
END LIBRARY
)";
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("halo_top");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  auto ram = source.create_io("halo_ram");
  ram->add_input("A", 0);
  ram->add_output("Z", 0);
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  for (int i = 0; i < 4; ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_name(std::string(i < 2 ? "ram" : "inv") + std::to_string(i));
    node.set_subnode(i < 2 ? ram : inv);
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin(i < 2 ? "Z" : "Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto o = plain_options();
  o.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", (dir / "ram.lef").string()};
  o.output_dir = (dir / "out").string();
  o.cache_dir = (dir / "cache").string();
  o.utilization = .03;
  o.iterations = 20;
  o.bins = 8;
  o.halo_x = 1.1;
  o.halo_y = .75;
  const auto tech = physical::read_lef(o.lefs);
  const auto check = [&](const Result& r) {
    EXPECT_NO_THROW(check_legality(tech, r.floorplan, o.halo_x, o.halo_y));
    for (const auto& a : r.floorplan.components) {
      if (a.macro != "halo_ram") {
        continue;
      }
      EXPECT_EQ(a.place.width, 3170);
      EXPECT_EQ(a.place.height, 5190);
      const auto pin = r.pin_locations.at(a.name + ":Z");
      EXPECT_EQ(pin.first, a.place.x + 3120);
      EXPECT_EQ(pin.second, a.place.y + 150);
      for (const auto& b : r.floorplan.components) {
        if (a.name == b.name) {
          continue;
        }
        const int x = 1380 * (b.macro == "halo_ram" ? 2 : 1);
        const int y = 2720 * (b.macro == "halo_ram" ? 2 : 1);
        EXPECT_TRUE(a.place.x + a.place.width + x <= b.place.x || b.place.x + b.place.width + x <= a.place.x || a.place.y + a.place.height + y <= b.place.y
                    || b.place.y + b.place.height + y <= a.place.y);
      }
    }
  };
  const auto placed = place(*graph, flat, o);
  check(placed);
  EXPECT_NO_THROW(physical::verify_def_roundtrip(placed.floorplan, physical::read_def((dir / "out/out.def").string())));
  rapidjson::Document qor;
  qor.Parse(placed.qor.c_str());
  EXPECT_EQ(qor["halo"]["macros"].GetUint64(), 2);
  EXPECT_EQ(qor["halo"]["x_dbu"].GetInt64(), 1380);
  EXPECT_EQ(qor["halo"]["y_dbu"].GetInt64(), 2720);
  hhds::GraphLibrary warm_library;
  const auto warm = place(*graph, warm_library, o);
  EXPECT_NE(warm.qor.find("\"hit\":true"), std::string::npos);
  EXPECT_EQ(placed.floorplan.components, warm.floorplan.components);
  // Changing clearance must invalidate reuse, even though mapping is unchanged.
  o.halo_x = 2.1;
  hhds::GraphLibrary changed_library;
  const auto changed = place(*graph, changed_library, o);
  EXPECT_NE(changed.qor.find("\"hit\":false"), std::string::npos);
  EXPECT_NO_THROW(check_legality(tech, changed.floorplan, o.halo_x, o.halo_y));
  // Move a standard cell into only a macro's halo (no physical overlap).
  auto illegal = placed.floorplan;
  auto& a = *std::find_if(illegal.components.begin(), illegal.components.end(), [](const auto& c) { return c.name == "ram0"; });
  auto& b = *std::find_if(illegal.components.begin(), illegal.components.end(), [](const auto& c) { return c.name == "inv2"; });
  b.place.x = a.place.x - 1380;
  b.place.y = a.place.y;
  b.place.orientation = illegal.rows.at((b.place.y - illegal.rows.front().y) / 2720).orientation;
  EXPECT_NO_THROW(check_legality(tech, illegal));
  EXPECT_THROW(check_legality(tech, illegal, 1.1, .75), std::runtime_error);
  o.previous = std::make_shared<physical::Floorplan>(illegal);
  o.cache_dir.clear();
  o.halo_x = 1.1;
  o.legalize_cells = true;
  o.changed_cells = {"inv2"};
  hhds::GraphLibrary eco_library;
  const auto eco = place(*graph, eco_library, o);
  check(eco);
}
TEST(Placement, EcoBufferRemainsInSoftMaskChannel) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "soft_mask_eco";
  std::filesystem::create_directories(root);
  std::ofstream(root / "masks.lef") << R"(VERSION 5.8 ;
MACRO hard_mask
 CLASS BLOCK ; SIZE 3.68 BY 10.88 ;
END hard_mask
MACRO soft_mask
 CLASS BLOCK ; SIZE 5.52 BY 10.88 ;
END soft_mask
END LIBRARY
)";
  hhds::GraphLibrary source, placed;
  auto io = source.create_io("mask_eco");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto buf = source.create_io("sky130_fd_sc_hd__buf_1");
  buf->add_input("A", 0);
  buf->add_output("X", 0);
  physical::Floorplan frame;
  frame.design = "mask_eco";
  frame.dbu = 1000;
  frame.die = {0, 0, 12880, 10880};
  for (int row = 0; row < 4; ++row) {
    frame.rows.push_back({"row" + std::to_string(row), "unithd", 0, row * 2720, 28, 460, row % 2 ? physical::Orientation::FS : physical::Orientation::N});
  }
  for (const auto& [name, master, x, width] : std::vector<std::tuple<std::string, std::string, int, int>>{
           {"__lhd_frame_mask_hard_0", "hard_mask",    0, 3680},
           {"__lhd_frame_mask_soft_0", "soft_mask", 3680, 5520},
           {"__lhd_frame_mask_hard_1", "hard_mask", 9200, 3680}
  }) {
    auto type = source.find_io(master);
    if (!type) {
      type = source.create_io(master);
    }
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(type);
    n.set_name(name);
    Ann_place pose(x, 0, width, 10880);
    pose.status = physical::Status::FIXED;
    n.attr(attrs::place).set(pose);
    frame.components.push_back({name, master, pose});
  }
  auto buffer = gu::create_typed_node(*graph, Ntype_op::Sub);
  buffer.set_subnode(buf);
  buffer.set_name("new_repeater");
  auto input = graph->get_input_pin("a");
  gu::set_bits(input, 1);
  buffer.create_sink_pin("A").connect_driver(input);
  auto output = buffer.create_driver_pin("X");
  gu::set_bits(output, 1);
  graph->get_output_pin("y").connect_driver(output);
  Ann_place seed(4600, 0, 1840, 2720);
  seed.status = physical::Status::PLACED;
  buffer.attr(attrs::place).set(seed);
  auto o = plain_options();
  o.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", (root / "masks.lef").string()};
  o.output_dir = (root / "placed").string();
  o.iterations = 0;
  o.bins = 2;
  o.previous = std::make_shared<physical::Floorplan>(frame);
  o.legalize_cells = true;
  o.changed_cells = {"new_repeater"};
  const auto result = place(*graph, placed, o);
  const auto tech = physical::read_lef(o.lefs);
  EXPECT_NO_THROW(check_legality(tech, result.floorplan));
  const auto found
      = std::find_if(result.floorplan.components.begin(), result.floorplan.components.end(), [](const auto& c) { return c.name == "new_repeater"; });
  ASSERT_NE(found, result.floorplan.components.end());
  EXPECT_EQ(found->place.x, seed.x);
  EXPECT_EQ(found->place.y, seed.y);
  EXPECT_NE(result.qor.find("\"single_cell\":true"), std::string::npos);
  for (const auto& old : frame.components) {
    const auto current
        = std::find_if(result.floorplan.components.begin(), result.floorplan.components.end(), [&](const auto& c) { return c.name == old.name; });
    ASSERT_NE(current, result.floorplan.components.end());
    EXPECT_EQ(*current, old);
  }
  auto hard = result.floorplan;
  for (auto& c : hard.components) {
    if (c.name == "__lhd_frame_mask_soft_0") {
      c.name = "__lhd_frame_mask_hard_2";
    }
  }
  EXPECT_THROW(check_legality(tech, hard), std::runtime_error);
}

// An edit on wished positions can leave a pile of cells. The new ones go to a bin with room for them. The others stay where global
// placement wants them, unless their bin cannot hold them all.
TEST(Placement, WishedSpreadMovesTheNewCells) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "wished_spread";
  // Buffers on one spot, the first `old` of them from the previous placement. Returns how many old and new ones moved.
  const auto run = [&](int cells, int old) {
    hhds::GraphLibrary source, placed;
    auto io = source.create_io("wished_pile");
    io->add_input("a", 0);
    io->add_output("y", 0);
    io->set_bits("a", 1);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto buf = source.create_io("B17");
    buf->add_input("A", 0);
    buf->add_output("Y", 0);
    physical::Floorplan frame;
    frame.design = "wished_pile";
    frame.dbu = 1000;
    frame.die = {0, 0, 126 * 48, 24 * 168};
    for (int row = 0; row < 24; ++row) {
      frame.rows.push_back({"row" + std::to_string(row), "reed", 0, row * 168, 126, 48, row % 2 ? physical::Orientation::FS : physical::Orientation::N});
    }
    auto o = plain_options();
    o.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef"};
    o.output_dir = (root / std::format("{}_{}", cells, old)).string();
    std::filesystem::create_directories(o.output_dir);
    o.iterations = 0;
    o.bins = 2;
    o.density = .8;
    o.legalize_cells = true;
    o.wished = true;
    auto driver = graph->get_input_pin("a");
    gu::set_bits(driver, 1);
    for (int i = 0; i < cells; ++i) {
      auto b = gu::create_typed_node(*graph, Ntype_op::Sub);
      b.set_subnode(buf);
      o.changed_cells.push_back("b" + std::to_string(i));
      b.set_name(o.changed_cells.back());
      b.create_sink_pin("A").connect_driver(driver);
      driver = b.create_driver_pin("Y");
      gu::set_bits(driver, 1);
      Ann_place seed(480, 168, 144, 168);
      seed.status = physical::Status::PLACED;
      b.attr(attrs::place).set(seed);
      if (i < old) {
        frame.components.push_back({o.changed_cells.back(), "B17", seed});
      }
    }
    graph->get_output_pin("y").connect_driver(driver);
    o.previous = std::make_shared<physical::Floorplan>(frame);
    const auto result = place(*graph, placed, o);
    std::pair<int, int> moved;
    for (const auto& c : result.floorplan.components) {
      if (c.name.view().starts_with("b") && (c.place.x != 480 || c.place.y != 168)) {
        ++(std::stoi(std::string(c.name.view().substr(1))) < old ? moved.first : moved.second);
      }
    }
    return moved;
  };
  // A bin of eight rows holds 74 of these cells, and 59 at the target density.
  EXPECT_EQ(run(70, 70), std::pair(0, 0));
  EXPECT_EQ(run(70, 0), std::pair(0, 11));
  EXPECT_EQ(run(70, 60), std::pair(0, 10));
  EXPECT_EQ(run(120, 120), std::pair(46, 0));
}

// A macro that does not fit into the wanted shape changes the shape of a generated core, not its utilization.
TEST(Placement, AMacroLimitsTheShapeOfAGeneratedCore) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "core_shape";
  hhds::GraphLibrary source;
  auto io = source.create_io("core_shape");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  gu::set_bits(graph->get_input_pin("a"), 1);
  auto ram = source.create_io("ram");
  ram->add_input("A", 0);
  ram->add_output("Y", 0);
  auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
  cell.set_subnode(ram);
  cell.set_name("ram");
  cell.create_sink_pin("A").connect_driver(graph->get_input_pin("a"));
  auto out = cell.create_driver_pin("Y");
  gu::set_bits(out, 1);
  graph->get_output_pin("y").connect_driver(out);
  auto o = plain_options();
  o.lefs = lefs_with_ram(root, 1.2, 6.048);
  o.output_dir = root.string();
  o.iterations = 20;
  o.bins = 8;
  for (const auto& [aspect, width] : {
           std::pair{ 3., 2.4},
           { 1., 2.4},
           {.25, 1.9}
  }) {
    o.aspect = aspect;
    hhds::GraphLibrary placed;
    const auto rows = place(*graph, placed, o).floorplan.rows;
    ASSERT_FALSE(rows.empty());
    const double wide = rows.front().count * .048, high = double(rows.size()) * .168;
    EXPECT_NEAR(wide, width, .06) << aspect;
    EXPECT_NEAR(wide * high, 1.2 * 6.048 / o.utilization, .6) << aspect;
    EXPECT_GE(high, 6.048) << aspect;
  }

  // The automatic search must also leave room to pack the padded footprint.
  o.aspect = 1;
  o.halo_x = .48;
  o.halo_y = .504;
  o.area_search = true;
  hhds::GraphLibrary placed;
  const auto rows = place(*graph, placed, o).floorplan.rows;
  ASSERT_FALSE(rows.empty());
  const double core_area = rows.front().count * .048 * rows.size() * .168;
  EXPECT_GE(core_area + 1e-9, (1.2 + 2 * o.halo_x) * (6.048 + 2 * o.halo_y) / o.utilization);
}

// After an edit the core and the memories stay where the last placement has them. A version that would fill this core clearly more gets
// its own.
TEST(Placement, AnEditedDesignKeepsItsCoreAndItsMemories) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "kept_floorplan";
  auto o = plain_options();
  o.lefs = lefs_with_ram(root, 2.4, 2.016);
  o.final_cells = true;
  o.macro_legalize_cells = false;
  o.iterations = 60;
  o.bins = 8;
  const auto run = [&](const std::string& name, int cells, std::shared_ptr<const physical::Floorplan> last, const std::function<void(Options&)>& change = {}) {
    hhds::GraphLibrary source, placed;
    auto io = source.create_io("kept");
    io->add_input("a", 0);
    io->add_output("y", 0);
    io->set_bits("a", 1);
    io->set_bits("y", 1);
    auto graph = io->create_graph();
    auto driver = graph->get_input_pin("a");
    gu::set_bits(driver, 1);
    for (int i = 0; i < cells + 2; ++i) {
      const bool ram = i == 100 || i == 200;
      const char* master = ram ? "ram" : "B17";
      auto cell_io = source.find_io(master);
      if (!cell_io) {
        cell_io = source.create_io(master);
        cell_io->add_input("A", 0);
        cell_io->add_output("Y", 0);
      }
      auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
      cell.set_subnode(cell_io);
      cell.set_name((ram ? "ram" : "b") + std::to_string(i));
      cell.create_sink_pin("A").connect_driver(driver);
      driver = cell.create_driver_pin("Y");
      gu::set_bits(driver, 1);
    }
    graph->get_output_pin("y").connect_driver(driver);
    auto options = o;
    options.output_dir = (root / name).string();
    options.restart_seed = last;
    options.keep_floorplan = last != nullptr;
    if (change) {
      change(options);
    }
    auto result = place(*graph, placed, options);
    check_legality(options.technology().lef, result.floorplan);
    std::map<std::string, std::pair<int64_t, int64_t>> rams;
    for (const auto& c : result.floorplan.components) {
      if (c.name.view().starts_with("ram")) {
        rams.emplace(c.name.str(), std::pair{c.place.x, c.place.y});
      }
    }
    EXPECT_EQ(rams.size(), 2u);
    return std::tuple{result.floorplan, rams, result.kept_macros};
  };
  const auto [first, places, none] = run("first", 300, nullptr);
  EXPECT_FALSE(none);
  EXPECT_NE(std::get<0>(run("alone", 312, nullptr)).die, first.die);
  const auto last = std::make_shared<const physical::Floorplan>(first);
  const auto [edited, same_places, kept] = run("edited", 312, last);
  EXPECT_TRUE(kept);
  EXPECT_EQ(edited.die, first.die);
  EXPECT_EQ(edited.rows.size(), first.rows.size());
  EXPECT_EQ(same_places, places);
  const auto [grown, other_places, moved] = run("grown", 500, last);
  EXPECT_FALSE(moved);
  EXPECT_GT(grown.die.xh * grown.die.yh, 1.1 * first.die.xh * first.die.yh);

  // Also when the finished placement has no rows below its memories.
  auto cut = std::make_shared<physical::Floorplan>(first);
  cut->rows = cut_macro_rows(first, o.technology().lef, 0, 0, 0);
  EXPECT_NE(cut->rows.size(), first.rows.size());
  const auto [routed, routed_places, routed_kept] = run("routed", 312, cut);
  EXPECT_TRUE(routed_kept);
  EXPECT_EQ(routed.die, first.die);
  EXPECT_EQ(routed_places, places);

  // And when the user fixes one of the memories.
  auto frame = first;
  std::erase_if(frame.components, [](const auto& c) { return c.name.str() != "ram100"; });
  ASSERT_EQ(frame.components.size(), 1u);
  frame.components.front().place.status = Ann_place::Status::FIXED;
  for (auto& terminal : frame.terminals) {
    terminal.status = Ann_place::Status::FIXED;
  }
  frame.nets.clear();
  const auto fixed = (root / "fixed.def").string();
  physical::write_def(frame, fixed);
  const auto [pinned, pinned_places, pinned_kept] = run("pinned", 312, last, [&](Options& options) { options.floorplan = fixed; });
  EXPECT_TRUE(pinned_kept);
  EXPECT_EQ(pinned_places, places);

  // Places that somebody chose go before those of the last run, whatever size the core has now.
  auto chosen = std::make_shared<std::vector<Macro_pose>>();
  for (const auto& [name, at] : places) {
    chosen->push_back({name, "ram", "N", double(at.first) / first.dbu, double(at.second) / first.dbu});
  }
  const auto choose = [&](Options& options) { options.macro_replay_poses = chosen; };
  const auto [own, own_places, own_kept] = run("own", 500, last, choose);
  EXPECT_FALSE(own_kept);
  EXPECT_GT(own.die.xh * own.die.yh, 1.1 * first.die.xh * first.die.yh);
  EXPECT_EQ(own_places, places);
}

// The buffers of a net that crosses a macro start in the middle of it, where none of them can stay. They go beside it at once, because
// the next steps size the design and plan its clock tree for these positions.
TEST(Placement, WishedCellsLeaveAMacro) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "wished_macro";
  hhds::GraphLibrary source, placed;
  auto io = source.create_io("wished_macro");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  physical::Floorplan frame;
  frame.design = "wished_macro";
  frame.dbu = 1000;
  frame.die = {0, 0, 126 * 48, 24 * 168};
  for (int row = 0; row < 24; ++row) {
    frame.rows.push_back({"row" + std::to_string(row), "reed", 0, row * 168, 126, 48, row % 2 ? physical::Orientation::FS : physical::Orientation::N});
  }
  auto o = plain_options();
  o.lefs = lefs_with_ram(root, 2.4, 2.016);
  o.output_dir = root.string();
  o.iterations = 0;
  o.bins = 2;
  o.density = .8;
  o.legalize_cells = true;
  o.wished = true;
  auto driver = graph->get_input_pin("a");
  gu::set_bits(driver, 1);
  const Ann_place ram(1824, 1008, 2400, 2016);
  for (int i = 0; i <= 20; ++i) {
    const char* master = i < 20 ? "B17" : "ram";
    auto cell_io = source.find_io(master);
    if (!cell_io) {
      cell_io = source.create_io(master);
      cell_io->add_input("A", 0);
      cell_io->add_output("Y", 0);
    }
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(cell_io);
    cell.set_name(i < 20 ? "b" + std::to_string(i) : "ram");
    cell.create_sink_pin("A").connect_driver(driver);
    driver = cell.create_driver_pin("Y");
    gu::set_bits(driver, 1);
    auto seed = i < 20 ? Ann_place(2400 + 48 * i, 2016, 144, 168) : ram;
    seed.status = i < 20 ? physical::Status::PLACED : physical::Status::FIXED;
    cell.attr(attrs::place).set(seed);
    if (i < 20) {
      o.changed_cells.push_back("b" + std::to_string(i));
    } else {
      frame.components.push_back({"ram", "ram", seed});
    }
  }
  graph->get_output_pin("y").connect_driver(driver);
  o.previous = std::make_shared<physical::Floorplan>(frame);
  const auto result = place(*graph, placed, o);
  ASSERT_EQ(result.floorplan.components.size(), 21u);
  for (const auto& c : result.floorplan.components) {
    if (c.name.view() == "ram") {
      EXPECT_EQ(c.place.x, ram.x);
      EXPECT_EQ(c.place.y, ram.y);
    } else {
      EXPECT_FALSE(c.place.x < ram.x + ram.width && c.place.x + c.place.width > ram.x && c.place.y < ram.y + ram.height && c.place.y + c.place.height > ram.y)
          << c.name.view() << ' ' << c.place.x << ' ' << c.place.y;
    }
  }
}

// Two memories leave a channel that their margins close. The constant inputs in it all have the same nearest free spot, at its end, where
// their tie cells stand side by side, one for a row of inputs. Once they have a place that a routing plan has seen, they keep it.
TEST(Placement, TheTieCellsOfAClosedChannelDoNotShareASite) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "closed_channel";
  std::filesystem::create_directories(root);
  constexpr int tied_rows = 24, row_inputs = 16, inputs = tied_rows * row_inputs;
  {
    std::ofstream lef(root / "ram.lef");
    lef << "VERSION 5.8 ;\nMACRO ram\n CLASS BLOCK ; ORIGIN 0 0 ; SIZE 2.4 BY 2.016 ; SYMMETRY X Y ;\n";
    for (int i = 0; i < inputs; ++i) {
      const double x = 2.4 - .048 * (i % row_inputs), y = .2 + .06 * (i / row_inputs);
      lef << std::format(" PIN D[{0}]\n  DIRECTION INPUT ; PORT LAYER M4 ; RECT {1:.3f} {2:.3f} {3:.3f} {4:.3f} ; END\n END D[{0}]\n", i, x - .024, y, x,
                         y + .024);
    }
    lef << "END ram\nEND LIBRARY\n";
  }
  hhds::GraphLibrary source;
  auto io = source.create_io("closed_channel");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  gu::set_bits(graph->get_input_pin("a"), 1);
  physical::Floorplan frame;
  frame.design = "closed_channel";
  frame.dbu = 1000;
  frame.die = {0, 0, 168 * 48, 32 * 168};
  for (int row = 0; row < 32; ++row) {
    frame.rows.push_back({"row" + std::to_string(row), "reed", 0, row * 168, 168, 48, row % 2 ? physical::Orientation::FS : physical::Orientation::N});
  }
  const auto add = [&](const std::string& name, const std::shared_ptr<hhds::GraphIO>& cell_io, Ann_place place) {
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(cell_io);
    cell.set_name(name);
    place.status = physical::Status::FIXED;
    cell.attr(attrs::place).set(place);
    frame.components.push_back({name, std::string(cell_io->get_name()), place});
    return cell;
  };
  auto buffer_io = source.create_io("B17");
  buffer_io->add_input("A", 0);
  buffer_io->add_output("Y", 0);
  auto buffer = add("buffer", buffer_io, Ann_place(0, 30 * 168, 144, 168));
  buffer.create_sink_pin("A").connect_driver(graph->get_input_pin("a"));
  gu::set_bits(buffer.create_driver_pin("Y"), 1);
  graph->get_output_pin("y").connect_driver(buffer.get_driver_pin("Y"));
  auto ram_io = source.create_io("ram");
  ram_io->add_input("D", 0);
  ram_io->set_bits("D", inputs);
  for (int i = 0; i < 2; ++i) {
    auto ram = add("ram" + std::to_string(i), ram_io, Ann_place(960 + i * 3072, 1680, 2400, 2016));  // twice the margin between them
    gu::create_const(*graph, *Dlop::create_integer(i ? 0 : -1)).connect_sink(ram.create_sink_pin("D"));
  }
  auto o = plain_options();
  o.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef", (root / "ram.lef").string()};
  o.liberty = "tech/lhdfake2n/base/cells.lib";
  o.output_dir = root.string();
  o.iterations = 0;
  o.bins = 2;
  o.halo_x = o.halo_y = .336;
  o.wished = true;
  const auto run = [&](const physical::Floorplan& last) {
    hhds::GraphLibrary placed;
    auto options = o;
    options.previous = std::make_shared<physical::Floorplan>(last);
    return place(*graph, placed, options).floorplan;
  };
  const auto ties = [](physical::Floorplan& fp) {
    std::vector<physical::Component*> cells;
    for (auto& c : fp.components) {
      if (c.name.view().starts_with("__place_tie")) {
        cells.push_back(&c);
      }
    }
    return cells;
  };
  auto far = run(frame);
  ASSERT_EQ(ties(far).size(), 2u * tied_rows);
  EXPECT_EQ(std::ranges::count_if(far.nets, [&](const auto& net) { return net.connections.size() == 1u + row_inputs; }), 2 * tied_rows);
  for (auto* tie : ties(far)) {
    tie->place.x = tie->place.y = 0;
  }
  auto first = run(far);
  std::set<std::pair<int64_t, int64_t>> sites;
  for (const auto* tie : ties(first)) {
    const auto& p = tie->place;
    EXPECT_TRUE(sites.emplace(p.x, p.y).second) << tie->name.view() << ' ' << p.x << ' ' << p.y;
    for (const auto& ram : frame.components) {
      if (const auto& m = ram.place; ram.macro.view() == "ram") {
        EXPECT_FALSE(p.x < m.x + m.width + 336 && p.x + p.width > m.x - 336 && p.y < m.y + m.height + 336 && p.y + p.height > m.y - 336)
            << tie->name.view() << ' ' << p.x << ' ' << p.y;
      }
    }
    // At one of the ends of the channel, or right of the second memory. The middle of a row of inputs is that much further left.
    EXPECT_LE(p.x < 5000 ? std::abs(p.x - 3360) : std::abs(p.x - 6768), 480 + 48 * row_inputs / 2) << tie->name.view();
  }
  EXPECT_EQ(run(first).components, first.components);

  // Three rows further away is near enough.
  auto edited = first;
  auto& moved = ties(edited)[0]->place;
  moved.y += moved.y < 2688 ? -3 * 168 : 3 * 168;
  EXPECT_EQ(run(edited).components, edited.components);

  // The option that keeps imported ties as they are leaves these ones no farther away.
  o.preserve_imported_ties = true;
  EXPECT_EQ(run(far).components, first.components);
}

// While the cells move, their constant inputs need no tie cells. Those that end up side by side then share one.
TEST(Placement, CellsShareTieCellsOnceTheyHavePlaces) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "shared_ties";
  std::filesystem::create_directories(root);
  hhds::GraphLibrary source;
  const auto io = source.create_io("shared_ties");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->add_output("k", 1);
  for (const auto* port : {"a", "y", "k"}) {
    io->set_bits(port, 1);
  }
  const auto graph = io->create_graph();
  gu::set_bits(graph->get_input_pin("a"), 1);
  physical::Floorplan frame;
  frame.design = "shared_ties";
  frame.dbu = 1000;
  frame.die = {0, 0, 200 * 48, 60 * 168};
  for (int row = 0; row < 60; ++row) {
    frame.rows.push_back({"row" + std::to_string(row), "reed", 0, row * 168, 200, 48, row % 2 ? physical::Orientation::FS : physical::Orientation::N});
  }
  auto last = graph->get_input_pin("a");
  std::map<std::string, int> expected;  // the constant of input B of each cell
  const auto gate = [&](const char* master, int value, int site, int row) {
    auto cell_io = source.find_io(master);
    if (!cell_io) {
      cell_io = source.create_io(master);
      cell_io->add_input("A", 0);
      cell_io->add_input("B", 1);
      cell_io->add_output("Y", 0);
    }
    const auto name = "gate" + std::to_string(expected.size());
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(cell_io);
    cell.set_name(name);
    cell.create_sink_pin("A").connect_driver(last);
    cell.create_sink_pin("B").connect_driver(gu::create_const(*graph, *Dlop::create_integer(value)));
    last = cell.create_driver_pin("Y");
    gu::set_bits(last, 1);
    expected.emplace(name, value);
    Ann_place place(site * 48, row * 168, 4 * 48, 168);
    place.status = physical::Status::FIXED;
    place.orientation = frame.rows[row].orientation;
    frame.components.push_back({name, master, place});
  };
  for (int i = 0; i < 20; ++i) {
    gate("AND2", 1, 10 + 8 * (i % 5), 4 + i / 5);  // more than one tie cell may drive
  }
  gate("OR2", 0, 12, 10);  // among them, but it needs the other value
  for (int i = 0; i < 3; ++i) {
    gate("AND2", 1, 150 + 8 * i, 45);  // far from the others
  }
  graph->get_output_pin("y").connect_driver(last);
  gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(graph->get_output_pin("k"));

  auto o = plain_options();
  o.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef"};
  o.liberty = "tech/lhdfake2n/base/cells.lib";
  o.output_dir = root.string();
  o.iterations = 0;
  o.bins = 2;
  o.floorplan = (root / "frame.def").string();
  physical::write_def(frame, o.floorplan);
  o.restart_seed = std::make_shared<physical::Floorplan>(frame);
  o.cell_constants = Cell_constants::logical;
  hhds::GraphLibrary flat;
  const auto moving = place(*graph, flat, o);
  EXPECT_EQ(moving.floorplan.components.size(), expected.size() + 1);  // the port has its tie cell
  size_t logical = 0;
  for (const auto& net : moving.floorplan.nets) {
    if (net.tie >= 0) {
      ++logical;
      ASSERT_EQ(net.connections.size(), 1U);
      EXPECT_EQ(net.tie, expected.at(net.connections.front().instance.str()));
    }
  }
  EXPECT_EQ(logical, expected.size());

  auto finish = o;
  finish.cell_constants = Cell_constants::shared;
  const auto finished = finalize_placement(moving, finish, [](const Result&) { return Timing_feedback{}; });  // it owns the graph
  const auto& result = finished.placed;
  std::map<std::string, Ann_place> places;
  for (const auto& c : result.floorplan.components) {
    places.emplace(c.name.str(), c.place);
  }
  std::string ties;
  for (const auto& [name, place] : places) {
    ties += std::format("{} {} {}\n", name, place.x, place.y);
  }
  // The port, two for the first cells, one for the other value and one for the far cells.
  EXPECT_EQ(places.size(), expected.size() + 5) << ties;
  std::map<std::string, std::vector<std::string>> loads;
  for (auto node : result.graph->body().nodes()) {
    const std::string name(node.get_name());
    if (!expected.contains(name)) {
      continue;
    }
    const auto drivers = node.get_sink_pin("B").get_driver_pins();
    ASSERT_EQ(drivers.size(), 1U);
    ASSERT_FALSE(drivers.front().is_const()) << name;
    const auto tie = drivers.front().get_master_node();
    EXPECT_EQ(tie.get_subnode_io()->get_name(), expected.at(name) ? "T1" : "T0") << name;
    loads[std::string(tie.get_name())].push_back(name);
  }
  EXPECT_EQ(loads.size(), 4U);
  for (const auto& [tie, users] : loads) {
    EXPECT_LE(users.size(), 16U) << tie;
    const auto& at = places.at(tie);
    for (const auto& user : users) {
      EXPECT_LE(std::abs(places.at(user).x - at.x) + std::abs(places.at(user).y - at.y), 20 * 168) << tie << ' ' << user;
    }
    const auto net = std::ranges::find_if(
        result.floorplan.nets, [&](const auto& n) { return std::ranges::any_of(n.connections, [&](const auto& pin) { return pin.instance == tie; }); });
    ASSERT_NE(net, result.floorplan.nets.end());
    EXPECT_EQ(net->connections.size(), 1 + users.size()) << tie;
    EXPECT_EQ(net->tie, -1);
  }
}

// Somebody else edits a copy of the placed netlist. Its other cells stay where they are.
TEST(Placement, AnEditedNetlistIsFittedInAroundTheOthers) {
  hhds::GraphLibrary source, first, copy;
  const auto io = source.create_io("edited");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  const auto graph = io->create_graph();
  const auto buffer = [](hhds::GraphLibrary& library, const char* master) {
    auto cell = library.find_io(master);
    if (!cell) {
      cell = library.create_io(master);
      cell->add_input("A", 0);
      cell->add_output("Y", 0);
      cell->set_bits("A", 1);
      cell->set_bits("Y", 1);
    }
    return cell;
  };
  auto o = plain_options();
  o.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef"};
  o.output_dir = (std::filesystem::path(std::getenv("TEST_TMPDIR")) / "edited").string();
  std::filesystem::create_directories(o.output_dir);
  o.iterations = 0;
  o.bins = 2;
  o.legalize_cells = true;
  physical::Floorplan frame;
  frame.design = "edited";
  frame.dbu = 1000;
  frame.die = {0, 0, 126 * 48, 4 * 168};
  for (int row = 0; row < 4; ++row) {
    frame.rows.push_back({"row" + std::to_string(row), "reed", 0, row * 168, 126, 48, row % 2 ? physical::Orientation::FS : physical::Orientation::N});
  }
  // Sixteen buffers of three sites on two rows, with nine sites between their left edges.
  auto driver = graph->get_input_pin("a");
  gu::set_bits(driver, 1);
  for (int i = 0; i < 16; ++i) {
    auto b = gu::create_typed_node(*graph, Ntype_op::Sub);
    b.set_subnode(buffer(source, "B17"));
    b.set_name("b" + std::to_string(i));
    b.create_sink_pin("A").connect_driver(driver);
    driver = b.create_driver_pin("Y");
    gu::set_bits(driver, 1);
    Ann_place at((i % 8) * 9 * 48, i / 8 * 168, 144, 168);
    at.status = physical::Status::PLACED;
    at.orientation = i / 8 ? physical::Orientation::FS : physical::Orientation::N;
    b.attr(attrs::place).set(at);
    frame.components.push_back({std::string(b.get_name()), "B17", at});
  }
  graph->get_output_pin("y").connect_driver(driver);
  o.previous = std::make_shared<physical::Floorplan>(frame);
  const auto state = place(*graph, first, o);
  const auto places = [](const Result& r) {
    std::map<std::string, std::tuple<int64_t, int64_t, std::string>> at;
    for (const auto& c : r.floorplan.components) {
      if (c.name.view().starts_with("b") || c.name.view().starts_with("n")) {
        at.emplace(std::string(c.name), std::tuple{c.place.x, c.place.y, std::string(c.macro)});
      }
    }
    return at;
  };
  const auto before = places(state);
  ASSERT_EQ(before.size(), 16u);

  // b5 gets a wider master, a new cell goes between b2 and b3, and b9 goes away.
  auto edited = copy_with_callees(copy, *state.graph);
  std::map<std::string, hhds::Node_class> cells;
  for (auto node : edited->body().nodes()) {
    cells.emplace(std::string(node.get_name()), node);
  }
  cells.at("b5").set_subnode(buffer(copy, "B99"));
  auto added = gu::create_typed_node(*edited, Ntype_op::Sub);
  added.set_subnode(buffer(copy, "B00"));
  added.set_name("n0");
  Ann_place middle((2 * 9 + 6) * 48, 0, 96, 168);
  middle.status = physical::Status::PLACED;
  added.attr(attrs::place).set(middle);
  const auto feed = [&](const char* reader, hhds::Pin_class from) {
    auto pin = cells.at(reader).get_sink_pin("A");
    pin.del_sink(pin.get_driver_pin());
    pin.connect_driver(from);
  };
  added.create_sink_pin("A").connect_driver(cells.at("b2").get_driver_pin("Y"));
  auto out = added.create_driver_pin("Y");
  gu::set_bits(out, 1);
  feed("b3", out);
  feed("b10", cells.at("b8").get_driver_pin("Y"));
  cells.at("b9").del_node();

  unsigned timed = 0;
  const auto trial = place_edited(
      state, o, *edited,
      [&](const Result& r) {
        ++timed;
        Timing_feedback timing;
        timing.wns = double(r.floorplan.components.size());
        return timing;
      },
      o.output_dir + "/trial", o.output_dir + "/trial.def");
  EXPECT_EQ(trial.rejected, "");
  EXPECT_EQ(timed, 1u);
  EXPECT_EQ(trial.timing.wns, double(trial.placed.floorplan.components.size()));
  auto after = places(trial.placed);
  EXPECT_EQ(places(state), before);
  EXPECT_FALSE(after.contains("b9"));
  ASSERT_TRUE(after.contains("n0"));
  EXPECT_EQ(std::get<2>(after.at("b5")), "B99");
  EXPECT_EQ(after.size(), 16u);
  EXPECT_LE(std::abs(std::get<0>(after.at("n0")) - middle.x), 48);
  after.erase("n0");
  std::get<2>(after.at("b5")) = "B17";
  for (const auto& [name, at] : after) {
    EXPECT_EQ(at, before.at(name)) << name;
  }
  check_legality(o.technology().lef, trial.placed.floorplan);
}

TEST(Placement, MultiCellEcoGapSearchMatchesExhaustiveSites) {
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("eco_gap_search");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  physical::Floorplan frame;
  frame.design = "eco_gap_search";
  frame.dbu = 1000;
  constexpr int64_t sw = 460, rh = 2720, width = 3 * sw;
  frame.die = {0, 0, 30 * sw, 6 * rh};
  const auto add_cell = [&](const std::string& name, const Ann_place& p) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_name(name);
    n.set_subnode(inv);
    n.attr(attrs::place).set(p);
    n.create_sink_pin("A").connect_driver(signal);
    signal = n.create_driver_pin("Y");
    gu::set_bits(signal, 1);
  };
  std::vector<Ann_place> obstacles;
  for (int row = 0; row < 6; ++row) {
    const auto orientation = row % 2 ? Ann_place::Orientation::FS : Ann_place::Orientation::N;
    frame.rows.push_back({"R" + std::to_string(row), "unithd", 0, row * rh, 30, sw, orientation});
    for (int column : {0, 8, 16}) {
      const auto name = std::format("old_{}_{}", row, column);
      Ann_place p(column * sw, row * rh, width, rh);
      p.orientation = orientation;
      p.status = Ann_place::Status::PLACED;
      add_cell(name, p);
      frame.components.push_back({name, "sky130_fd_sc_hd__inv_1", p});
      obstacles.push_back(p);
    }
  }
  std::map<std::string, Ann_place> expected;
  for (int i = 0; i < 7; ++i) {
    const auto name = "new_" + std::to_string(i);
    Ann_place seed(8 * sw, 2 * rh + (i % 2 ? rh / 2 : 0), width, rh);
    seed.status = Ann_place::Status::PLACED;
    add_cell(name, seed);
    // Independent oracle: enumerate every legal site, rather than gaps.
    double best = std::numeric_limits<double>::infinity();
    Ann_place chosen;
    for (const auto& row : frame.rows) {
      for (int64_t x = row.x; x + width <= row.x + row.count * sw; x += sw) {
        if (std::any_of(obstacles.begin(), obstacles.end(),
                        [&](const auto& p) { return x < p.x + p.width && x + width > p.x && row.y < p.y + p.height && row.y + rh > p.y; })) {
          continue;
        }
        const double distance = std::abs(double(x - seed.x)) + std::abs(double(row.y - seed.y));
        if (distance < best) {
          best = distance;
          chosen = seed;
          chosen.x = x;
          chosen.y = row.y;
          chosen.orientation = row.orientation;
        }
      }
    }
    ASSERT_TRUE(std::isfinite(best));
    expected.emplace(name, chosen);
    obstacles.push_back(chosen);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/eco_gap_search";
  options.previous = std::make_shared<physical::Floorplan>(frame);
  options.legalize_cells = true;
  options.iterations = 10;
  options.bins = 8;
  const auto result = place(*graph, flat, options);
  EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan));
  EXPECT_NE(result.qor.find("\"single_cell\":true"), std::string::npos);
  rapidjson::Document untraced_qor;
  untraced_qor.Parse(result.qor.c_str());
  ASSERT_FALSE(untraced_qor.HasParseError());
  EXPECT_FALSE(untraced_qor["eco"].HasMember("trace"));
  // Trace only exact edited names; unchanged and nonexistent names produce no
  // entries. Observation must preserve the whole deterministic legalization.
  options.eco_trace_cells = {"new_0", "new_4", "old_0_0", "missing"};
  options.output_dir += "_traced";
  hhds::GraphLibrary traced_library;
  const auto traced = place(*graph, traced_library, options);
  EXPECT_EQ(traced.floorplan.components, result.floorplan.components);
  EXPECT_EQ(traced.floorplan.terminals, result.floorplan.terminals);
  rapidjson::Document traced_qor;
  traced_qor.Parse(traced.qor.c_str());
  ASSERT_FALSE(traced_qor.HasParseError());
  const auto& trace = traced_qor["eco"]["trace"];
  ASSERT_TRUE(trace.IsArray());
  ASSERT_EQ(trace.Size(), 2);
  for (rapidjson::SizeType i = 0; i < trace.Size(); ++i) {
    const int n = i == 0 ? 0 : 4;
    const auto name = "new_" + std::to_string(n);
    const auto& entry = trace[i];
    EXPECT_EQ(entry["name"].GetString(), name);
    EXPECT_STREQ(entry["master"].GetString(), "sky130_fd_sc_hd__inv_1");
    EXPECT_EQ(entry["edit_order"].GetUint64(), static_cast<uint64_t>(n));
    EXPECT_EQ(entry["seed_dbu"][0].GetInt64(), 8 * sw);
    EXPECT_EQ(entry["seed_dbu"][1].GetInt64(), 2 * rh);
    const auto& chosen = expected.at(name);
    EXPECT_EQ(entry["chosen_dbu"][0].GetInt64(), chosen.x);
    EXPECT_EQ(entry["chosen_dbu"][1].GetInt64(), chosen.y);
    EXPECT_EQ(entry["row_index"].GetUint64(), static_cast<uint64_t>(chosen.y / rh));
    EXPECT_EQ(entry["row_y_dbu"].GetInt64(), chosen.y);
    EXPECT_LE(entry["gap_dbu"][0].GetInt64(), chosen.x);
    EXPECT_GE(entry["gap_dbu"][1].GetInt64(), chosen.x + width);
    EXPECT_DOUBLE_EQ(entry["displacement_um"].GetDouble(), (std::abs(double(chosen.x - 8 * sw)) + std::abs(double(chosen.y - 2 * rh))) / 1000);
  }
  for (const auto& c : result.floorplan.components) {
    if (const auto it = expected.find(c.name); it != expected.end()) {
      EXPECT_EQ(c.place, it->second) << c.name;
    } else {
      const auto original = std::find_if(frame.components.begin(), frame.components.end(), [&](const auto& p) { return p.name == c.name; });
      ASSERT_NE(original, frame.components.end());
      EXPECT_EQ(c.place, original->place) << c.name;
    }
  }
}

TEST(Placement, EcoConnectivityMatchesExhaustivePinHpwlAndKeepsOtherGeometry) {
  const auto directory = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "eco_connectivity";
  std::filesystem::create_directories(directory);
  const auto lef = (directory / "cells.lef").string();
  std::ofstream(lef) << R"(VERSION 5.8 ;
MACRO eco_buf
 CLASS CORE ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ; SITE unithd ;
 PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER li1 ; RECT .09 .19 .11 .21 ; END END A
 PIN B DIRECTION INPUT ; USE SIGNAL ; PORT LAYER li1 ; RECT .99 1.99 1.01 2.01 ; END END B
 PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER li1 ; RECT 1.19 .39 1.21 .41 ; END END Y
END eco_buf
MACRO eco_clock
 CLASS CORE ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ; SITE unithd ;
 PIN C DIRECTION INPUT ; USE CLOCK ; PORT LAYER li1 ; RECT .09 .19 .11 .21 ; END END C
END eco_clock
MACRO eco_block
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE 36.8 BY 272 ; SYMMETRY X Y ;
END eco_block
END LIBRARY
)";
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef};
  options.iterations = 0;
  options.output_dir = (directory / "default").string();
  options.legalize_cells = true;
  options.net_weights = {
      {"new_1:Y", 3}
  };
  const auto tech = physical::read_lef(options.lefs);
  constexpr int64_t sw = 460, rh = 2720, width = 3 * sw;
  physical::Floorplan frame;
  frame.design = "eco_cost";
  frame.dbu = 1000;
  frame.die = {0, 0, 100 * sw, 100 * rh};
  for (int row = 0; row < 100; ++row) {
    frame.rows.push_back({"r" + std::to_string(row), "unithd", 0, row * rh, 100, sw, row % 2 ? Ann_place::Orientation::FS : Ann_place::Orientation::N});
  }
  frame.terminals = {
      {  "a",   "a",  "INPUT", 0,       0, Ann_place::Orientation::N, Ann_place::Status::FIXED, {}},
      {"clk", "clk",  "INPUT", 0, 10 * rh, Ann_place::Orientation::N, Ann_place::Status::FIXED, {}},
      {  "y",   "y", "OUTPUT", 0, 25 * rh, Ann_place::Orientation::N, Ann_place::Status::FIXED, {}}
  };
  hhds::GraphLibrary source, default_library;
  auto io = source.create_io("eco_cost");
  io->add_input("a", 0);
  io->add_input("clk", 1);
  io->add_output("y", 0);
  for (const auto* port : {"a", "clk", "y"}) {
    io->set_bits(port, 1);
  }
  auto graph = io->create_graph();
  auto cell_io = source.create_io("eco_buf");
  cell_io->add_input("A", 0);
  cell_io->add_input("B", 1);
  cell_io->add_output("Y", 0);
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  std::map<std::string, Ann_place> seeds;
  const auto add = [&](const std::string& name, Ann_place p) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_name(name);
    node.set_subnode(cell_io);
    node.attr(attrs::place).set(p);
    // Two pins on this cell share a net: excluding just one is incorrect.
    node.create_sink_pin("A").connect_driver(signal);
    node.create_sink_pin("B").connect_driver(signal);
    signal = node.create_driver_pin("Y");
    gu::set_bits(signal, 1);
    seeds.emplace(name, p);
  };
  Ann_place old(0, 0, width, rh);
  old.status = Ann_place::Status::PLACED;
  add("old", old);
  frame.components.push_back({"old", "eco_buf", old});
  for (int i = 0; i < 6; ++i) {
    Ann_place seed((i % 2 ? 50 : 47) * sw, (20 + i) * rh + (i % 2 ? rh / 2 : 0), width, rh);
    seed.status = Ann_place::Status::PLACED;
    add("new_" + std::to_string(i), seed);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto block_io = source.create_io("eco_block");
  auto block = gu::create_typed_node(*graph, Ntype_op::Sub);
  block.set_subnode(block_io);
  block.set_name("block");
  Ann_place obstacle(10 * sw, 0, 80 * sw, 100 * rh);
  obstacle.status = Ann_place::Status::FIXED;
  block.attr(attrs::place).set(obstacle);
  frame.components.push_back({"block", "eco_block", obstacle});
  auto clock_io = source.create_io("eco_clock");
  clock_io->add_input("C", 0);
  auto clock = gu::create_typed_node(*graph, Ntype_op::Sub);
  clock.set_subnode(clock_io);
  clock.set_name("new_clock");
  Ann_place clock_seed(sw / 2, 10 * rh, width, rh);
  clock_seed.status = Ann_place::Status::PLACED;
  clock.attr(attrs::place).set(clock_seed);
  auto clk = graph->get_input_pin("clk");
  gu::set_bits(clk, 1);
  clock.create_sink_pin("C").connect_driver(clk);
  options.previous = std::make_shared<physical::Floorplan>(frame);
  const auto default_result = place(*graph, default_library, options);
  options.eco_connectivity_weight = 0;
  options.output_dir = (directory / "zero").string();
  hhds::GraphLibrary zero_library;
  const auto zero = place(*graph, zero_library, options);
  EXPECT_EQ(default_result.floorplan.components, zero.floorplan.components);
  EXPECT_EQ(default_result.floorplan.terminals, zero.floorplan.terminals);
  rapidjson::Document zero_qor;
  zero_qor.Parse(zero.qor.c_str());
  EXPECT_FALSE(zero_qor["eco"].HasMember("connectivity"));

  // Independent oracle enumerates every legal row/site and computes complete
  // pin HPWL, including candidate row reflection and both same-cell inputs.
  using End = std::pair<std::string, std::string>;
  std::vector<std::vector<End>> nets;
  for (int i = 0; i < 6; ++i) {
    const auto name = "new_" + std::to_string(i);
    nets.push_back({
        {i ? "new_" + std::to_string(i - 1) : "old", "Y"},
        {                                      name, "A"},
        {                                      name, "B"}
    });
  }
  nets.push_back({
      {"new_5", "Y"},
      {  "PIN", "y"}
  });
  const auto pin_hpwl = [&](const auto& net, const auto& poses) {
    double xl = std::numeric_limits<double>::infinity(), yl = xl, xh = -xl, yh = -xl;
    for (const auto& [name, pin] : net) {
      double x = 0, y = 25 * rh;
      if (name != "PIN") {
        const auto& p = poses.at(name);
        const auto& m = tech.macros.at("eco_buf");
        const auto& r = m.pins.at(pin).shapes.front().rect;
        const auto xy = physical::orient_point((r.xl + r.xh) / 2, (r.yl + r.yh) / 2, m.width, m.height, p.orientation);
        x = p.x + xy.first * 1000;
        y = p.y + xy.second * 1000;
      }
      xl = std::min(xl, x);
      xh = std::max(xh, x);
      yl = std::min(yl, y);
      yh = std::max(yh, y);
    }
    return (xh - xl + yh - yl) * (net.front().first == "new_1" ? 3 : 1);
  };
  options.eco_connectivity_weight = 2;
  options.output_dir = (directory / "connected").string();
  hhds::GraphLibrary connected_library;
  const auto connected = place(*graph, connected_library, options);
  EXPECT_NO_THROW(check_legality(tech, connected.floorplan));
  std::map<std::string, Ann_place> zero_poses, connected_poses;
  for (const auto& c : zero.floorplan.components) {
    zero_poses.emplace(c.name, c.place);
  }
  for (const auto& c : connected.floorplan.components) {
    connected_poses.emplace(c.name, c.place);
    if (!c.name.starts_with("new_") || c.name == "new_clock") {
      EXPECT_EQ(c.place, zero_poses.at(c.name)) << c.name;
    }
  }
  auto poses = seeds;
  std::vector<Ann_place> occupied{old, obstacle};
  for (int i = 0; i < 6; ++i) {
    const auto name = "new_" + std::to_string(i);
    const auto seed = seeds.at(name);
    double best = std::numeric_limits<double>::infinity();
    for (const auto& row : frame.rows) {
      for (int64_t x = 0; x + width <= 100 * sw; x += sw) {
        if (std::any_of(occupied.begin(), occupied.end(),
                        [&](const auto& p) { return x < p.x + p.width && x + width > p.x && row.y < p.y + p.height && row.y + rh > p.y; })) {
          continue;
        }
        auto candidate = seed;
        candidate.x = x;
        candidate.y = row.y;
        candidate.orientation = row.orientation;
        poses[name] = candidate;
        double cost = std::abs(double(x - seed.x)) + std::abs(double(row.y - seed.y));
        for (const auto& net : nets) {
          if (std::any_of(net.begin(), net.end(), [&](const auto& p) { return p.first == name; })) {
            cost += 2 * pin_hpwl(net, poses);
          }
        }
        best = std::min(best, cost);
      }
    }
    ASSERT_TRUE(std::isfinite(best));
    // Several sites can share the same convex minimum. Check the primary
    // objective using actual prior choices instead of prescribing a tie site.
    const auto actual = connected_poses.at(name);
    poses[name] = actual;
    double actual_cost = std::abs(double(actual.x - seed.x)) + std::abs(double(actual.y - seed.y));
    for (const auto& net : nets) {
      if (std::any_of(net.begin(), net.end(), [&](const auto& p) { return p.first == name; })) {
        actual_cost += 2 * pin_hpwl(net, poses);
      }
    }
    EXPECT_NEAR(actual_cost, best, 1e-7) << name;
    occupied.push_back(actual);
  }
  // No active HPWL term: retain legacy round-half-up, rather than floor.
  EXPECT_EQ(connected_poses.at("new_clock").x, sw);
  EXPECT_EQ(connected_poses.at("new_clock").y, 10 * rh);
  EXPECT_EQ(connected.floorplan.terminals, zero.floorplan.terminals);
  double before = 0, after = 0;
  for (const auto& net : nets) {
    before += pin_hpwl(net, zero_poses);
    after += pin_hpwl(net, connected_poses);
  }
  EXPECT_LT(after, before / 2);
  rapidjson::Document qor;
  qor.Parse(connected.qor.c_str());
  const auto& telemetry = qor["eco"]["connectivity"];
  EXPECT_EQ(telemetry["nets"].GetUint64(), 7);
  EXPECT_EQ(telemetry["dirty_pins"].GetUint64(), 18);
  EXPECT_GT(telemetry["candidate_sites"].GetUint64(), 0);
}

TEST(Placement, LegalityRejectsOverlapAndOffGrid) {
  auto tech = physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  physical::Floorplan fp;
  fp.rows.push_back({"row", "unithd", 0, 0, 20, 460});
  Ann_place p(0, 0, 1380, 2720);
  p.status = Ann_place::Status::PLACED;
  fp.components.push_back({"a", "sky130_fd_sc_hd__inv_1", p});
  EXPECT_NO_THROW(check_legality(tech, fp));
  fp.components.push_back({"b", "sky130_fd_sc_hd__inv_1", p});
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
  fp.components.pop_back();
  fp.components[0].place.x = 1;
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
  fp.components[0].place.x = 0;
  fp.rows.push_back({"row1", "unithd", 0, 2720, 20, 460, Ann_place::Orientation::FS});
  auto upper = p;
  upper.y = 2720;
  upper.orientation = Ann_place::Orientation::FS;
  fp.components.push_back({"c", "sky130_fd_sc_hd__inv_1", upper});  // same x, next row
  EXPECT_NO_THROW(check_legality(tech, fp));
  upper.x = 920;  // two sites into c
  fp.components.push_back({"d", "sky130_fd_sc_hd__inv_1", upper});
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
}

TEST(Placement, HardBlockageRowIndexKeepsExactVerticalGeometryAndNestedIntervals) {
  physical::Technology tech;
  tech.dbu = 1;
  tech.sites["s"] = {1, 10, true};
  tech.macros["m"].klass = "BLOCK";
  physical::Floorplan fp;
  fp.rows.push_back({"row", "s", -20, -10, 40, 1});
  Ann_place pose(-5, -9, 2, 2);
  pose.status = Ann_place::Status::PLACED;
  fp.components.push_back({"a", "m", pose});
  // A common row band does not imply overlap for an unaligned macro body.
  fp.blockages = {
      {false, {}, {{-5, -5, -3, -1}}}
  };
  EXPECT_NO_THROW(check_legality(tech, fp));
  // The nearest interval ends before the cell; an earlier enclosing interval
  // must still be found by the prefix maximum of all preceding right edges.
  fp.blockages.front().rectangles = {
      {-15, -10, -4, -8},
      {-10, -10, -9, -8}
  };
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
  fp.blockages.front().soft = true;
  EXPECT_NO_THROW(check_legality(tech, fp));
  fp.blockages.front().soft = false;
  fp.components.front().place.status = Ann_place::Status::FIXED;
  EXPECT_NO_THROW(check_legality(tech, fp));
}

TEST(Placement, ChunkMacroHandoffMeasuresTheAssembledGpOnce) {
  const auto root = std::filesystem::path(testing::TempDir()) / "chunk_macro_timing";
  hhds::GraphLibrary source, placed;
  auto io = source.create_io("chunk_macro_timing");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto driver = graph->get_input_pin("a");
  gu::set_bits(driver, 1);
  for (int i = 0; i < 128; ++i) {
    const char* master = i % 64 == 32 ? "ram" : "B17";
    auto type = source.find_io(master);
    if (!type) {
      type = source.create_io(master);
      type->add_input("A", 0);
      type->add_output("Y", 0);
    }
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(type);
    cell.set_name("cell" + std::to_string(i));
    gu::Color_group::set(cell, i < 64 ? "left" : "right");
    cell.create_sink_pin("A").connect_driver(driver);
    driver = cell.create_driver_pin("Y");
    gu::set_bits(driver, 1);
  }
  graph->get_output_pin("y").connect_driver(driver);
  auto options = plain_options();
  options.lefs = lefs_with_ram(root, 2.4, 2.016);
  options.output_dir = root.string();
  options.fp_chunks = true;
  options.chunk_target = 2;
  options.macro_legalize_cells = false;
  options.macro_timing_interval = 0;
  options.bins = 8;
  options.iterations = 20;
  unsigned measurements = 0, handoffs = 0;
  options.fp_evaluate = [&](const Result& frame) {
    ++measurements;
    EXPECT_NE(frame.parasitics, nullptr);
    return Timing_feedback{};
  };
  options.after_stage = [&](Placement_stage stage, const Result& result) {
    if (stage == Placement_stage::macro) {
      ++handoffs;
      EXPECT_TRUE(result.macro_gp_timing.has_value());
    }
    return false;
  };
  const auto result = place(*graph, placed, options);
  EXPECT_EQ(measurements, 1u);
  EXPECT_EQ(handoffs, 1u);
  ASSERT_TRUE(result.macro_gp_timing);
  EXPECT_NE(result.macro_gp_timing->parasitics, nullptr);
  EXPECT_FALSE(result.macro_gp_timing->pin_locations.empty());
  std::ifstream input(root / "chunk_refinement.json");
  const std::string text{std::istreambuf_iterator<char>(input), {}};
  EXPECT_NE(text.find(R"("placement_scope":"per_chunk")"), std::string::npos);
}

TEST(Placement, ChangingChunkTargetInvalidatesPlacementCache) {
  hhds::GraphLibrary source;
  auto io = source.create_io("chunk_cache");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto buffer = source.create_io("B17");
  buffer->add_input("A", 0);
  buffer->add_output("Y", 0);
  auto driver = graph->get_input_pin("a");
  gu::set_bits(driver, 1);
  for (int i = 0; i < 32; ++i) {
    auto cell = gu::create_typed_node(*graph, Ntype_op::Sub);
    cell.set_subnode(buffer);
    cell.set_name("b" + std::to_string(i));
    gu::Color_group::set(cell, i < 16 ? "left" : "right");
    cell.create_sink_pin("A").connect_driver(driver);
    driver = cell.create_driver_pin("Y");
    gu::set_bits(driver, 1);
  }
  graph->get_output_pin("y").connect_driver(driver);
  auto options = plain_options();
  options.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef"};
  options.output_dir = testing::TempDir() + "chunk_cache";
  options.cache_dir = options.output_dir + "/cache";
  std::filesystem::create_directories(options.output_dir);
  options.fp_chunks = true;
  options.iterations = 4;
  options.bins = 8;
  const auto run = [&](int target) {
    hhds::GraphLibrary placed;
    options.chunk_target = target;
    const auto result = place(*graph, placed, options);
    rapidjson::Document qor;
    qor.Parse(result.qor.c_str());
    return qor["incremental"]["hit"].GetBool();
  };
  EXPECT_FALSE(run(0));
  EXPECT_TRUE(run(0));
  EXPECT_FALSE(run(2));
  std::ifstream input(options.output_dir + "/chunk_refinement.json");
  ASSERT_TRUE(input);
  const std::string text{std::istreambuf_iterator<char>(input), {}};
  rapidjson::Document report;
  report.Parse(text.c_str());
  ASSERT_TRUE(report.IsObject());
  ASSERT_TRUE(report.HasMember("stage") && report["stage"].IsString());
  ASSERT_TRUE(report.HasMember("placement_scope") && report["placement_scope"].IsString());
  EXPECT_STREQ(report["stage"].GetString(), "chunk_seed_refinement");
  EXPECT_STREQ(report["placement_scope"].GetString(), "whole_design");
  EXPECT_TRUE(run(2));
}

TEST(Placement, IncrementalWindowKeepsDistantBlocksAndSeedsNewCells) {
  hhds::GraphLibrary source;
  auto io = source.create_io("eco");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  for (unsigned i = 0; i < 4; ++i) {
    io->add_output("y" + std::to_string(i), i);
    io->set_bits("y" + std::to_string(i), 1);
  }
  auto graph = io->create_graph();
  gu::set_bits(graph->get_input_pin("a"), 1);
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  physical::Floorplan frame;
  frame.design = "eco";
  frame.dbu = 1000;
  frame.die = {0, 0, 46000, 32640};
  for (int row = 0; row < 12; ++row) {
    frame.rows.push_back({"R" + std::to_string(row), "unithd", 0, row * 2720, 100, 460, Ann_place::Orientation::N});
  }
  std::vector<hhds::Pin_class> outputs;
  for (unsigned i = 0; i < 4; ++i) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(inv);
    n.set_name("n" + std::to_string(i));
    n.attr(attrs::color).set(i + 1);
    livehd::graph_util::Placement_block::set(n, "block" + std::to_string(i));
    Ann_place p(i ? i * 12000 : 1380, i ? i * 8160 : 0, 1380, 2720);
    p.status = Ann_place::Status::PLACED;
    // x must be a whole number of sites.
    p.x = p.x / 460 * 460;
    n.attr(attrs::place).set(p);
    frame.components.push_back({std::string(n.get_name()), "sky130_fd_sc_hd__inv_1", p});
    n.create_sink_pin("A").connect_driver(graph->get_input_pin("a"));
    auto out = n.create_driver_pin("Y");
    gu::set_bits(out, 1);
    graph->get_output_pin("y" + std::to_string(i)).connect_driver(out);
    outputs.push_back(out);
  }
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/eco";
  options.cache_dir = options.output_dir + "/cache";
  options.previous = std::make_shared<physical::Floorplan>(frame);
  options.iterations = 10;
  options.bins = 8;
  hhds::GraphLibrary initial_lib;
  const auto initial = place(*graph, initial_lib, options);
  physical::write_def(initial.floorplan, options.output_dir + "/initial.def");
  EXPECT_EQ(initial.floorplan.components, frame.components) << initial.qor;
  auto inserted = gu::create_typed_node(*graph, Ntype_op::Sub);
  inserted.set_subnode(inv);
  inserted.set_name("inserted");
  inserted.attr(attrs::color).set(1);
  livehd::graph_util::Placement_block::set(inserted, "block0");
  inserted.create_sink_pin("A").connect_driver(outputs.front());
  auto out = inserted.create_driver_pin("Y");
  gu::set_bits(out, 1);
  gu::drop_drivers(graph->get_output_pin("y0"));
  graph->get_output_pin("y0").connect_driver(out);
  options.previous.reset();
  hhds::GraphLibrary updated_lib;
  const auto updated = place(*graph, updated_lib, options);
  EXPECT_EQ(updated.floorplan.die, initial.floorplan.die);
  ASSERT_EQ(updated.floorplan.terminals.size(), initial.floorplan.terminals.size());
  for (size_t i = 0; i < initial.floorplan.terminals.size(); ++i) {
    const auto& before = initial.floorplan.terminals[i];
    const auto& after = updated.floorplan.terminals[i];
    EXPECT_EQ(after.name, before.name);
    EXPECT_EQ(after.x, before.x);
    EXPECT_EQ(after.y, before.y);
    EXPECT_EQ(after.shapes, before.shapes);
    EXPECT_EQ(after.orientation, before.orientation);
    EXPECT_EQ(after.status, before.status);
  }
  for (const auto& c : updated.floorplan.components) {
    if (c.name == "n0" || c.name == "inserted") {
      continue;
    }
    const auto before = std::find_if(initial.floorplan.components.begin(), initial.floorplan.components.end(), [&](const auto& p) { return p.name == c.name; });
    ASSERT_NE(before, initial.floorplan.components.end());
    EXPECT_EQ(c.place, before->place);
  }
  rapidjson::Document json;
  json.Parse(updated.qor.c_str());
  EXPECT_TRUE(json["eco"]["used"].GetBool());
  EXPECT_EQ(json["incremental"]["reused_blocks"].GetUint(), 3);
  EXPECT_LT(json["eco"]["window_dbu"][2].GetDouble(), frame.die.xh);
  EXPECT_LE(json["eco"]["moved_cells"].GetUint(), 2);
}
TEST(Placement, IncrementalNewMemoryUnlocksCachedCellsUnderItsProxy) {
  // A memory added to a cached design packs its FIXED proxy at the lower-left
  // first fit, over cache-locked cells. The whole-core ECO window must release
  // the cache locks instead of failing with overlapping cells.
  hhds::GraphLibrary source;
  auto io = source.create_io("eco_mem");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  gu::set_bits(graph->get_input_pin("a"), 1);
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto chain = graph->get_input_pin("a");
  for (int i = 0; i < 24; ++i) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(inv);
    n.set_name("c" + std::to_string(i));
    livehd::graph_util::Placement_block::set(n, "chain");
    n.create_sink_pin("A").connect_driver(chain);
    chain = n.create_driver_pin("Y");
    gu::set_bits(chain, 1);
  }
  graph->get_output_pin("y").connect_driver(chain);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/eco_mem";
  options.cache_dir = options.output_dir + "/cache";
  options.iterations = 20;
  options.bins = 8;
  hhds::GraphLibrary initial_lib;
  const auto initial = place(*graph, initial_lib, options);
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  mem.set_name("ram");
  livehd::graph_util::Placement_block::set(mem, "ram");
  for (const unsigned pid : {1, 9, 6, 4, 7, 10}) {  // 1-bit x 1-entry read port, enable on
    mem.create_sink_pin(pid).connect_driver(gu::create_const(*graph, *Dlop::create_integer(1)));
  }
  mem.create_sink_pin(0).connect_driver(graph->get_input_pin("a"));
  mem.create_sink_pin(2).connect_driver(graph->get_input_pin("a"));
  hhds::GraphLibrary updated_lib;
  const auto updated = place(*graph, updated_lib, options);
  rapidjson::Document json;
  json.Parse(updated.qor.c_str());
  EXPECT_TRUE(json["eco"]["used"].GetBool()) << updated.qor;
  // The released cells may move, so none of the blocks counts as reused.
  EXPECT_TRUE(json["eco"]["released_locks"].GetBool()) << updated.qor;
  EXPECT_EQ(json["incremental"]["reused_blocks"].GetUint(), 0) << updated.qor;
  EXPECT_TRUE(std::any_of(updated.floorplan.components.begin(), updated.floorplan.components.end(), [](const auto& c) { return c.name == "ram"; }));
  EXPECT_EQ(updated.floorplan.components.size(), initial.floorplan.components.size() + 2);  // ram + its enable tie
}
TEST(Placement, ZeroWireTimingIsIndependentOfPinGeometry) {
  std::vector<std::pair<std::string, std::pair<double, double>>> pins;
  for (int i = 0; i < 1600; ++i) {
    pins.push_back({
        "pin" + std::to_string(i), {double(i), double(i % 7)}
    });
  }
  bool approximate = false;
  const auto before = steiner_rc("pin700", pins, Wire_rc{0, 0, 0, 0, "ideal"}, 1, &approximate);
  for (auto& pin : pins) {
    pin.second = {0, 0};
  }
  const auto after = steiner_rc("pin700", pins, Wire_rc{0, 0, 0, 0, "ideal"}, 1, &approximate);
  EXPECT_FALSE(approximate);
  ASSERT_EQ(before.nodes.size(), pins.size() + 1);
  ASSERT_EQ(before.nodes.size(), after.nodes.size());
  ASSERT_EQ(before.edges.size(), pins.size());
  ASSERT_EQ(before.edges.size(), after.edges.size());
  EXPECT_EQ(before.wire_length_um, 0);
  for (size_t i = 0; i < before.nodes.size(); ++i) {
    EXPECT_EQ(before.nodes[i].pin, after.nodes[i].pin);
    EXPECT_EQ(before.nodes[i].capacitance_ff, 0);
  }
  for (size_t i = 0; i < before.edges.size(); ++i) {
    EXPECT_EQ(before.edges[i].from, after.edges[i].from);
    EXPECT_EQ(before.edges[i].to, after.edges[i].to);
    EXPECT_EQ(before.edges[i].resistance_ohm, 0);
    EXPECT_EQ(after.edges[i].resistance_ohm, 0);
  }
}
TEST(Placement, HighFanoutSteinerRcIsConnectedAcyclicAndChargesOnlyRetainedWire) {
  // Independent graph invariants: spatial FLUTE groups and their connector
  // can share several geometric junctions, so deduplicating edges is not
  // sufficient to make their union a tree.
  for (const auto& [width, height] : {
           std::pair{  32, 40},
           std::pair{  61, 18},
           std::pair{ 400,  4},
           std::pair{1201,  1},
           std::pair{ 512,  2}
  }) {
    const bool dense_visibility = width == 512;
    SCOPED_TRACE(std::format("{}x{}", width, height));
    std::vector<std::pair<std::string, std::pair<double, double>>> pins;
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        pins.push_back({
            "pin" + std::to_string(pins.size()), {double((x + (dense_visibility && y == 0 ? 512 : 0)) * 10), double(y * 10)}
        });
      }
    }
    bool approximate = false;
    const auto rc = steiner_rc(pins.front().first, pins, Wire_rc{1, 2, 1, 2, "test"}, 1, &approximate);
    // A very wide, shallow grid also exposes many peers across its rows.
    EXPECT_EQ(approximate, dense_visibility || width == 400);
    ASSERT_EQ(rc.edges.size() + 1, rc.nodes.size());
    std::vector<unsigned> parent(rc.nodes.size()), degree(rc.nodes.size());
    std::iota(parent.begin(), parent.end(), 0);
    const auto root = [&](unsigned n) {
      while (parent[n] != n) {
        n = parent[n];
      }
      return n;
    };
    double wire_resistance = 0, wire_capacitance = 0;
    for (const auto& edge : rc.edges) {
      ASSERT_LT(edge.from, rc.nodes.size());
      ASSERT_LT(edge.to, rc.nodes.size());
      const auto a = root(edge.from), b = root(edge.to);
      ASSERT_NE(a, b) << "cycle at " << edge.from << " -> " << edge.to;
      parent[a] = b;
      ++degree[edge.from];
      ++degree[edge.to];
      if (edge.from >= pins.size() && edge.to >= pins.size()) {
        wire_resistance += edge.resistance_ohm;
      }
    }
    for (size_t i = 0; i < rc.nodes.size(); ++i) {
      EXPECT_EQ(root(i), root(0));
      wire_capacitance += rc.nodes[i].capacitance_ff;
      if (i < pins.size()) {
        EXPECT_EQ(rc.nodes[i].pin, pins[i].first);
        EXPECT_EQ(degree[i], 1);
        EXPECT_EQ(rc.nodes[i].capacitance_ff, 0);
      }
    }
    EXPECT_NEAR(wire_capacitance, 2 * wire_resistance, 1e-8 * wire_capacitance);
    EXPECT_NEAR(rc.wire_length_um, wire_capacitance / 2, 1e-8 * wire_capacitance);
  }
}
TEST(Placement, HierarchicalSteinerSharedJunctionCycleRegression) {
  std::mt19937 rng(17);
  std::vector<std::pair<std::string, std::pair<double, double>>> pins;
  for (int sample = 0; sample <= 14; ++sample) {
    const auto count = sample == 0 ? 1501u : 1001 + rng() % 2000;
    pins.clear();
    for (unsigned i = 0; i < count; ++i) {
      const double x = sample == 0 ? 1000 * i : 1000 * (rng() % 200);
      const double y = sample == 0 ? 1000 * (i % 3) : 1000 * (rng() % 200);
      pins.push_back({
          "pin" + std::to_string(i), {x, y}
      });
    }
  }
  ASSERT_EQ(pins.size(), 2771);
  bool approximate = false;
  const auto rc = steiner_rc("pin0", pins, Wire_rc{1, 2, 1, 2, "test"}, 1000, &approximate);
  EXPECT_FALSE(approximate);
  // This placement formerly produced a cycle in the spatial group union.
  // The driver-aware tree must retain connectivity and charge accounting.
  ASSERT_EQ(rc.edges.size() + 1, rc.nodes.size());
  std::vector<unsigned> parents(rc.nodes.size()), degree(rc.nodes.size());
  std::iota(parents.begin(), parents.end(), 0);
  const auto root = [&](unsigned n) {
    while (parents[n] != n) {
      n = parents[n];
    }
    return n;
  };
  double resistance = 0, capacitance = 0;
  for (const auto& edge : rc.edges) {
    const auto a = root(edge.from), b = root(edge.to);
    ASSERT_NE(a, b);
    parents[a] = b;
    ++degree[edge.from];
    ++degree[edge.to];
    if (edge.from >= pins.size() && edge.to >= pins.size()) {
      resistance += edge.resistance_ohm;
    }
  }
  for (size_t i = 0; i < rc.nodes.size(); ++i) {
    EXPECT_EQ(root(i), root(0));
    capacitance += rc.nodes[i].capacitance_ff;
    if (i < pins.size()) {
      EXPECT_EQ(degree[i], 1);
      EXPECT_EQ(rc.nodes[i].pin, pins[i].first);
    }
  }
  EXPECT_NEAR(capacitance, 2 * resistance, 1e-8 * capacitance);
}
TEST(Placement, HighFanoutDriverAwareRcRemainsATree) {
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("top");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  gu::set_bits(graph->get_input_pin("a"), 1);
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->set_bits("A", 1);
  inv->add_output("Y", 0);
  inv->set_bits("Y", 1);
  auto root = gu::create_typed_node(*graph, Ntype_op::Sub);
  root.set_subnode(inv);
  root.set_name("root");
  root.create_sink_pin("A").connect_driver(graph->get_input_pin("a"));
  auto driver = root.create_driver_pin("Y");
  gu::set_bits(driver, 1);
  for (int i = 0; i < 1001; ++i) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(inv);
    n.set_name("leaf_" + std::to_string(i));
    n.create_sink_pin("A").connect_driver(driver);
    if (i == 0) {
      auto out = n.create_driver_pin("Y");
      gu::set_bits(out, 1);
      graph->get_output_pin("y").connect_driver(out);
    }
  }
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.iterations = 0;
  options.bins = 8;
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/fanout";
  const auto result = place(*graph, flat, options);
  EXPECT_FALSE(result.parasitics->approximate);
  bool high_fanout = false;
  for (const auto& net : result.parasitics->nets) {
    EXPECT_EQ(net.edges.size() + 1, net.nodes.size());
    high_fanout |= net.nodes.size() > 2000;
  }
  EXPECT_TRUE(high_fanout);
}
TEST(Placement, MemoryProxyPinsReachImportedTracksWithoutWidening) {
  physical::Technology tech;
  tech.dbu = 1000;
  tech.sites["core"] = {0.054, 0.270, true};
  tech.layers["V"].direction = "VERTICAL";
  tech.layers["V"].width = 0.018;
  tech.layers["V"].pitch_x = tech.layers["V"].pitch_y = 0.036;
  tech.layers["H"].direction = "HORIZONTAL";
  tech.layers["H"].width = 0.018;
  tech.layers["H"].pitch_x = tech.layers["H"].pitch_y = 0.036;
  auto& macro = tech.macros["memory"];
  macro.klass = "BLOCK";
  macro.virtual_proxy = true;
  macro.width = macro.height = 3.361;
  for (int i = 0; i < 4; ++i) {
    const double center = macro.width * (i + 1) / 5;
    macro.pins[std::to_string(i)] = {"OUTPUT", "SIGNAL", {{"V", {center - .009, 0, center + .009, .018}}}};
  }
  macro.pins["left"] = {"INPUT", "SIGNAL", {{"H", {0, .364, .018, .382}}}};
  macro.pins["left2"] = {"INPUT", "SIGNAL", {{"H", {0, 1.364, .018, 1.382}}}};
  macro.pins["left3"] = {"INPUT", "SIGNAL", {{"H", {0, 2.364, .018, 2.382}}}};
  macro.pins["right"] = {"INPUT", "SIGNAL", {{"H", {3.343, .831, 3.361, .849}}}};
  physical::Floorplan fp;
  fp.dbu = tech.dbu;
  fp.die = {0, 0, 10800, 8100};
  for (int i = 0; i < 30; ++i) {
    fp.rows.push_back({std::to_string(i), "core", 0, i * 270, 200, 54, physical::Orientation::N});
  }
  // Imported pitches intentionally differ from the LEF defaults.
  fp.tracks = {
      {"X", "V",    9, 270,   40},
      {"Y", "H",  200,   5, 2000},
      {"Y", "H", 1000,   5, 2000}
  };
  align_memory_proxy_pins(tech, fp);
  Ann_place p(0, 0, 3361, 3361);
  p.status = Ann_place::Status::PLACED;
  std::vector<physical::Component> cells{
      {"ram", "memory", p}
  };
  ASSERT_NO_THROW(legalize_macro_tracks(tech, fp, cells, 0, 0, true));
  EXPECT_DOUBLE_EQ(macro.width, 3.361);
  std::vector<double> data_centers;
  for (const auto& [name, pin] : macro.pins) {
    const auto& shape = pin.shapes.front();
    const auto& r = shape.rect;
    EXPECT_NEAR(r.xh - r.xl, .018, 1e-12);
    EXPECT_NEAR(r.yh - r.yl, .018, 1e-12);
    EXPECT_GE(r.xl, 0);
    EXPECT_GE(r.yl, 0);
    EXPECT_LE(r.xh, macro.width);
    EXPECT_LE(r.yh, macro.height);
    const bool x = shape.layer == "V";
    const auto origin = x ? cells.front().place.x : cells.front().place.y;
    const double low = origin + (x ? r.xl : r.yl) * tech.dbu;
    const double high = origin + (x ? r.xh : r.yh) * tech.dbu;
    bool accessible = false;
    for (const auto& pattern : fp.tracks) {
      if (pattern.layer != shape.layer || pattern.axis != (x ? "X" : "Y")) {
        continue;
      }
      const auto index = std::llround(((low + high) / 2 - pattern.start) / pattern.step);
      const auto track = pattern.start + index * pattern.step;
      accessible |= index >= 0 && index < pattern.count && track > low && track < high;
    }
    EXPECT_TRUE(accessible) << name;
    if (x) {
      data_centers.push_back((r.xl + r.xh) / 2 * tech.dbu);
    }
  }
  std::sort(data_centers.begin(), data_centers.end());
  for (size_t i = 1; i < data_centers.size(); ++i) {
    EXPECT_GE(data_centers[i] - data_centers[i - 1], 40);
  }
  cells.front().place.status = Ann_place::Status::FIXED;
  EXPECT_NO_THROW(legalize_macro_tracks(tech, fp, cells, 0, 0, false));
  fp.tracks.front().step = std::numeric_limits<int64_t>::max();
  fp.tracks.front().start = 1;
  EXPECT_THROW(align_memory_proxy_pins(tech, fp), std::runtime_error);
}

TEST(Placement, WideMemorySharesDataPinsAcrossOppositeEdges) {
  hhds::GraphLibrary source;
  auto io = source.create_io("wide_memory");
  io->add_input("data", 0);
  io->set_bits("data", 256);
  auto graph = io->create_graph();
  auto data = graph->get_input_pin("data");
  gu::set_bits(data, 256);
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  const auto constant
      = [&](hhds::Port_id port, int value) { mem.create_sink_pin(port).connect_driver(gu::create_const(*graph, *Dlop::create_integer(value))); };
  constant(1, 256);
  constant(9, 2);
  for (unsigned port = 0; port < 3; ++port) {
    const auto base = port * Ntype::Memory_port_stride;
    constant(base, 0);
    mem.create_sink_pin(base + 3).connect_driver(data);
  }
  const std::string liberty = "inou/lefdef/tests/data/sky130hd.lib";
  const auto flop = liberty::smallest_flop_area(liberty);
  ASSERT_TRUE(flop);
  physical::Technology tech;
  const double side = std::ceil(std::sqrt(512 * *flop * std::pow(1.1, 3)) * tech.dbu) / tech.dbu;
  const double pitch = std::round(side * tech.dbu / 600) / tech.dbu;
  tech.routing_layers = {"V", "H"};
  tech.layers["V"] = {.width = pitch / 2, .direction = "VERTICAL", .pitch_x = pitch};
  tech.layers["H"] = {.width = pitch / 2, .direction = "HORIZONTAL", .pitch_y = pitch};
  const auto masters = memory_proxies(*graph, tech, liberty, {});
  ASSERT_EQ(masters.size(), 1U);
  physical::Floorplan fp;
  fp.dbu = tech.dbu;
  ASSERT_NO_THROW(align_memory_proxy_pins(tech, fp));
  const auto& macro = tech.macros.at(masters.begin()->second);
  EXPECT_DOUBLE_EQ(macro.width, side);
  EXPECT_DOUBLE_EQ(macro.height, side);
  std::set<double> bottom, top;
  for (const auto& [name, pin] : macro.pins) {
    const auto& shape = pin.shapes.front();
    if (shape.layer == "V") {
      EXPECT_TRUE(shape.rect.yl == 0 || shape.rect.yh == macro.height) << name;
      const double track = (shape.rect.xl + shape.rect.xh) / (2 * pitch);
      EXPECT_NEAR(track, std::round(track), 1e-7) << name;
      (shape.rect.yl == 0 ? bottom : top).insert(std::round(track));
    }
  }
  EXPECT_EQ(bottom.size(), 384U);
  EXPECT_EQ(top.size(), 384U);
}

TEST(Placement, MemoryProxyPinsStayOnSignalRoutingLayers) {
  hhds::GraphLibrary source;
  auto io = source.create_io("backside_memory");
  io->add_input("data", 0);
  io->set_bits("data", 8);
  auto graph = io->create_graph();
  auto data = graph->get_input_pin("data");
  gu::set_bits(data, 8);
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  const auto constant
      = [&](hhds::Port_id port, int value) { mem.create_sink_pin(port).connect_driver(gu::create_const(*graph, *Dlop::create_integer(value))); };
  constant(1, 8);
  constant(9, 4);
  constant(0, 0);
  mem.create_sink_pin(3).connect_driver(data);
  // A backside stack listed first in the LEF: the cells' signal pins are on M1.
  physical::Technology tech;
  tech.routing_layers = {"BH", "BV", "M1", "M2", "M3"};
  for (const auto& name : tech.routing_layers) {
    const bool vertical = name == "BV" || name == "M1" || name == "M3";
    tech.layers[name] = {.width = .02, .direction = vertical ? "VERTICAL" : "HORIZONTAL", .pitch_x = vertical ? .04 : 0, .pitch_y = vertical ? 0 : .04};
  }
  auto& cell = tech.macros["INV"];
  cell.klass = "CORE";
  cell.width = cell.height = .2;
  cell.pins["A"] = {"INPUT", "SIGNAL", {{"M1", {.08, .08, .1, .1}}}};
  cell.pins["VDD"] = {"INOUT", "POWER", {{"BH", {0, 0, .2, .02}}}};
  EXPECT_EQ(physical::routing_stack_base(tech), 2U);
  const std::string liberty = "inou/lefdef/tests/data/sky130hd.lib";
  const auto layers_of = [&](std::string_view route_layers) {
    auto copy = tech;
    const auto masters = memory_proxies(*graph, copy, liberty, route_layers);
    EXPECT_EQ(masters.size(), 1U);
    std::set<std::string> used;
    for (const auto& [name, pin] : copy.macros.at(masters.begin()->second).pins) {
      for (const auto& shape : pin.shapes) {
        used.insert(shape.layer);
      }
    }
    return used;
  };
  // Without route.layers or a profile: the stack from the cell-pin metal up, never the backside metals.
  EXPECT_EQ(layers_of({}), (std::set<std::string>{"M1", "M2"}));
  // route.layers bounds the pins too.
  EXPECT_EQ(layers_of("M2:M3"), (std::set<std::string>{"M2", "M3"}));
}

TEST(Placement, ManyPortMemoryUsesFiniteGeometryAndFitsItsEdgePins) {
  hhds::GraphLibrary source;
  auto io = source.create_io("multiport");
  constexpr unsigned read_ports = 1024;
  for (unsigned port = 0; port < read_ports; ++port) {
    const auto name = std::to_string(port);
    io->add_output(name, port);
    io->set_bits(name, 8);
  }
  auto graph = io->create_graph();
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  auto zero = gu::create_const(*graph, *Dlop::create_integer(0));
  const auto constant
      = [&](hhds::Port_id port, int value) { mem.create_sink_pin(port).connect_driver(gu::create_const(*graph, *Dlop::create_integer(value))); };
  constant(1, 8);
  constant(9, 32);
  for (unsigned port = 0; port < read_ports; ++port) {
    mem.create_sink_pin(port * Ntype::Memory_port_stride).connect_driver(zero);
    auto dout = mem.create_driver_pin(port);
    gu::set_bits(dout, 8);
    dout.connect_sink(graph->get_output_pin(std::to_string(port)));
  }
  auto tech = physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  const auto masters = memory_proxies(*graph, tech, "inou/lefdef/tests/data/sky130hd.lib", {});
  ASSERT_EQ(masters.size(), 1U);
  const auto& macro = tech.macros.at(masters.begin()->second);
  EXPECT_EQ(macro.pins.size(), read_ports * 9);
  EXPECT_LT(macro.width * tech.dbu, std::numeric_limits<int>::max() / 8.0);
  physical::Floorplan fp;
  fp.dbu = tech.dbu;
  EXPECT_NO_THROW(align_memory_proxy_pins(tech, fp));
}

TEST(Placement, GeneratedFrameFitsWidePortsAndKeepsInitializedFlop) {
  hhds::GraphLibrary source;
  auto io = source.create_io("native_state");
  io->add_input("clk", 0);
  io->set_bits("clk", 1);
  io->add_input("d", 1);
  io->set_bits("d", 1);
  io->add_input("debug", 2);
  io->set_bits("debug", 128);
  io->add_output("q", 0);
  io->set_bits("q", 1);
  auto graph = io->create_graph();
  for (const auto& d : io->get_input_pin_decls()) {
    gu::set_bits(graph->get_input_pin(d.name), d.bits);
  }
  auto ff = gu::create_typed_node(*graph, Ntype_op::Flop);
  ff.set_name("reg_state");
  graph->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(ff, "clock_pin"));
  graph->get_input_pin("d").connect_sink(gu::setup_sink_by_name(ff, "din"));
  gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(ff, "initial"));
  auto q = ff.create_driver_pin(0);
  gu::set_bits(q, 1);
  graph->get_output_pin("q").connect_driver(q);

  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/initialized_io";
  options.iterations = 12;
  options.bins = 8;
  hhds::GraphLibrary flat;
  const auto placed = place(*graph, flat, options);
  EXPECT_EQ(placed.floorplan.terminals.size(), 131U);
  ASSERT_EQ(placed.floorplan.components.size(), 1U);
  EXPECT_TRUE(placed.floorplan.components.front().macro.starts_with("__livehd_initialized_flop_"));
  const auto state = placed.graph->get_output_pin("q").get_driver_pin().get_master_node();
  ASSERT_EQ(gu::type_op_of(state), Ntype_op::Flop);
  EXPECT_TRUE(gu::const_of(gu::get_driver_of_sink_name(state, "initial")).bit_test(0));
}

TEST(Placement, ThreePortMemorySquareGeometryAndClockBoundaryTiming) {
  hhds::GraphLibrary source;
  auto io = source.create_io("memory_top");
  unsigned next_port = 0;
  for (const auto* name : {"clk", "wa", "ra", "rb", "din", "en"}) {
    io->add_input(name, next_port++);
    io->set_bits(name, std::string_view(name) == "din" ? 4 : std::string_view(name).ends_with("a") || std::string_view(name) == "rb" ? 3 : 1);
  }
  io->add_output("y", 0);
  io->set_bits("y", 4);
  io->add_output("z", 1);
  io->set_bits("z", 4);
  auto graph = io->create_graph();
  for (const auto& d : io->get_input_pin_decls()) {
    gu::set_bits(graph->get_input_pin(d.name), d.bits);
  }
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  mem.set_name("ram");
  const auto constant = [&](unsigned pid, int value) { mem.create_sink_pin(pid).connect_driver(gu::create_const(*graph, *Dlop::create_integer(value))); };
  constant(1, 4);
  constant(9, 8);
  constant(6, 1);
  for (unsigned port = 0; port < 3; ++port) {
    const auto base = port * Ntype::Memory_port_stride;
    mem.create_sink_pin(base).connect_driver(graph->get_input_pin(port == 0 ? "wa" : port == 1 ? "ra" : "rb"));
    mem.create_sink_pin(base + 2).connect_driver(graph->get_input_pin("clk"));
    mem.create_sink_pin(base + 4).connect_driver(port == 1 ? gu::create_const(*graph, *Dlop::create_integer(1)) : graph->get_input_pin("en"));
    constant(base + 7, 1);
    constant(base + 10, port != 0);
  }
  mem.create_sink_pin(3).connect_driver(graph->get_input_pin("din"));
  auto q = mem.create_driver_pin(1);
  gu::set_bits(q, 4);
  graph->get_output_pin("y").connect_driver(q);
  auto r = mem.create_driver_pin(2);
  gu::set_bits(r, 4);
  graph->get_output_pin("z").connect_driver(r);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/memory";
  options.iterations = 20;
  options.bins = 8;
  hhds::GraphLibrary flat;
  auto placed = place(*graph, flat, options);
  ASSERT_EQ(placed.floorplan.components.size(), 2);
  const auto found
      = std::find_if(placed.floorplan.components.begin(), placed.floorplan.components.end(), [](const auto& component) { return component.name == "ram"; });
  ASSERT_NE(found, placed.floorplan.components.end());
  const auto& c = *found;
  const auto flop = liberty::smallest_flop_area(options.liberty);
  ASSERT_TRUE(flop);
  const auto expected = std::ceil(std::sqrt(32 * *flop * 1.1 * 1.1 * 1.1) * placed.floorplan.dbu);
  EXPECT_EQ(c.place.width, expected);
  EXPECT_EQ(c.place.height, expected);
  auto lefs = options.lefs;
  lefs.push_back(options.output_dir + "/memory_proxies.lef");
  const auto tech = physical::read_lef(lefs);
  const auto& macro = tech.macros.at(c.macro);
  for (const auto& [name, pin] : macro.pins) {
    const auto& rect = pin.shapes.front().rect;
    if (name.starts_with("out_") || name.starts_with("in_3[")) {
      EXPECT_EQ(rect.yl, 0);
    }
    if (name.starts_with("in_0[") || name.starts_with("in_16[") || name.starts_with("in_32[")) {
      EXPECT_EQ(rect.xl, 0);
    }
  }
  // Public placed APIs regenerate proxy geometry even though its generated LEF
  // is not an external input. The original physical frame remains unchanged.
  auto frozen = placed;
  for (auto& component : frozen.floorplan.components) {
    if (component.name == "ram") {
      component.place.status = Ann_place::Status::FIXED;
    }
  }
  auto halo_options = options;
  halo_options.cell_halo = std::pair{0., 0.};
  halo_options = final_cell_options(halo_options);
  EXPECT_NO_THROW(check_placed_legality(frozen, halo_options));
  auto invalid_proxy = frozen;
  for (auto& component : invalid_proxy.floorplan.components) {
    if (component.name == "ram") {
      component.place.x = -1;
    }
  }
  EXPECT_THROW(check_placed_legality(invalid_proxy, halo_options), std::runtime_error);
  const auto recovered_proxy = repair_buffers(std::move(frozen), halo_options, [](const Result&) { return Timing_feedback{}; }, Repair_scope::forest);
  EXPECT_EQ(recovered_proxy.placed.floorplan.components.size(), placed.floorplan.components.size());
  std::ofstream(options.output_dir + "/clock.sdc") << "create_clock -name virtual -period 10\nset_input_delay -clock virtual 2 "
                                                      "[all_inputs]\nset_output_delay -clock virtual 0 [all_outputs]\n";
  Eprp_var var;
  var.graphs = {placed.graph};
  var.physical_rc = placed.parasitics;
  var.dict["files"] = options.liberty + "," + options.output_dir + "/clock.sdc";
  var.dict["top"] = "memory_top";
  var.dict["hier"] = "false";
  var.dict["qor"] = options.output_dir + "/timing.json";
  var.dict["cache_dir"] = options.output_dir + "/sta_cache";
  var.set_stage_labels(var.dict);
  ASSERT_NO_THROW(Pass_opentimer::time_work(var));
  std::ifstream timing(options.output_dir + "/timing.json");
  std::string contents{std::istreambuf_iterator<char>(timing), {}};
  rapidjson::Document json;
  json.Parse(contents.c_str());
  ASSERT_FALSE(json.HasParseError());
  const auto& design = json["designs"][0];
  ASSERT_TRUE(design.HasMember("memory_timing_model"));
  EXPECT_STREQ(design["memory_timing_model"].GetString(), "clock_boundary_zero_internal_delay");
  EXPECT_GT(design["parasitics"]["nets"].GetUint(), 0);
  ASSERT_NO_THROW(Pass_opentimer::time_work(var));  // warm replay must validate geometry too
  for (auto node : placed.graph->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Memory) {
      auto geometry = node.attr(attrs::place).get();
      ++geometry.width;
      node.attr(attrs::place).set(geometry);
    }
  }
  EXPECT_THROW(Pass_opentimer::time_work(var), std::runtime_error);
  // Native memory launches stay at 0 despite a 2 ns [all_inputs] delay; the
  // critical path starts at an input, so check the memory output pins.
  ASSERT_TRUE(design.HasMember("physical_pins"));
  unsigned mem_outs = 0;
  for (const auto& p : design["physical_pins"].GetArray()) {
    if (std::string_view(p["pin"].GetString()).starts_with("ram:out_")) {
      ++mem_outs;
      ASSERT_TRUE(p.HasMember("arrival"));
      EXPECT_EQ(p["arrival"].GetDouble(), 0);
    }
  }
  EXPECT_EQ(mem_outs, 8);
}
TEST(Placement, MemoryReadWiderThanPortExtends) {
  // y (8 bits) = unsigned 4-bit read: y[4..7] tie low. z (6 bits) = signed
  // 4-bit read: z[4..5] repeat the read MSB. No proxy pin past the width.
  hhds::GraphLibrary source;
  auto io = source.create_io("wide_read");
  unsigned pid = 0;
  for (const auto* name : {"clk", "wa", "ra", "din"}) {
    io->add_input(name, pid++);
    io->set_bits(name, std::string_view(name) == "clk" ? 1 : std::string_view(name) == "din" ? 4 : 3);
  }
  io->add_output("y", 0);
  io->set_bits("y", 8);
  io->add_output("z", 1);
  io->set_bits("z", 6);
  auto graph = io->create_graph();
  for (const auto& d : io->get_input_pin_decls()) {
    gu::set_bits(graph->get_input_pin(d.name), d.bits);
  }
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  mem.set_name("ram");
  const auto constant = [&](unsigned p, int value) { mem.create_sink_pin(p).connect_driver(gu::create_const(*graph, *Dlop::create_integer(value))); };
  constant(1, 4);
  constant(9, 8);
  constant(6, 1);
  for (unsigned port = 0; port < 3; ++port) {
    const auto base = port * Ntype::Memory_port_stride;
    mem.create_sink_pin(base).connect_driver(graph->get_input_pin(port == 0 ? "wa" : "ra"));
    mem.create_sink_pin(base + 2).connect_driver(graph->get_input_pin("clk"));
    constant(base + 4, 1);
    constant(base + 7, 1);
    constant(base + 10, port != 0);
  }
  mem.create_sink_pin(3).connect_driver(graph->get_input_pin("din"));
  auto q = mem.create_driver_pin(1);
  gu::set_bits(q, 4);
  graph->get_output_pin("y").connect_driver(q);
  auto r = mem.create_driver_pin(2);
  gu::set_bits(r, 4);
  gu::set_sign(r);
  graph->get_output_pin("z").connect_driver(r);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/wide_read";
  options.iterations = 20;
  options.bins = 8;
  hhds::GraphLibrary flat;
  const auto placed = place(*graph, flat, options);
  std::map<std::string, std::string> net_of;
  for (const auto& t : placed.floorplan.terminals) {
    net_of[t.name] = t.net;
  }
  std::map<std::string, std::vector<std::string>> members;
  for (const auto& net : placed.floorplan.nets) {
    for (const auto& c : net.connections) {
      members[net.name].push_back(c.instance + ":" + c.pin);
    }
  }
  const auto drives = [&](const std::string& terminal, const std::string& pin) {
    const auto& m = members[net_of.at(terminal)];
    return std::find(m.begin(), m.end(), pin) != m.end();
  };
  for (int b = 0; b < 4; ++b) {
    EXPECT_TRUE(drives(std::format("y[{}]", b), std::format("ram:out_1[{}]", b)));
  }
  std::set<std::string> local_lows;
  for (int b = 4; b < 8; ++b) {
    const auto& net = members.at(net_of.at(std::format("y[{}]", b)));
    ASSERT_EQ(net.size(), 2);
    EXPECT_TRUE(net.front().starts_with("__place_tielo"));
    EXPECT_TRUE(net.front().ends_with(":LO"));
    local_lows.insert(net.front());
  }
  EXPECT_EQ(local_lows.size(), 4);
  EXPECT_EQ(net_of.at("z[4]"), net_of.at("z[3]"));
  EXPECT_EQ(net_of.at("z[5]"), net_of.at("z[3]"));
  EXPECT_TRUE(drives("z[5]", "ram:out_2[3]"));
}
TEST(Placement, H2dHierarchyHaloAndMacroCache) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "h2d_hierarchy";
  std::filesystem::create_directories(dir);
  std::ofstream(dir / "ram.lef") << R"(VERSION 5.8 ;
MACRO h2d_ram
 CLASS BLOCK ; SIZE 3.17 BY 5.19 ; SYMMETRY X Y ;
 PIN A
  DIRECTION INPUT ; USE SIGNAL ;
  PORT LAYER met1 ; RECT 0 0.1 0.1 0.2 ; END
 END A
 PIN Z
  DIRECTION OUTPUT ; USE SIGNAL ;
  PORT LAYER met1 ; RECT 3.07 0.1 3.17 0.2 ; END
 END Z
END h2d_ram
END LIBRARY
)";
  hhds::GraphLibrary source;
  auto ram = source.create_io("h2d_ram");
  ram->add_input("A", 0);
  ram->add_output("Z", 0);
  ram->set_bits("A", 1);
  ram->set_bits("Z", 1);
  auto branch = source.create_io("branch");
  branch->add_input("a", 0);
  branch->add_output("z", 0);
  branch->set_bits("a", 1);
  branch->set_bits("z", 1);
  auto body = branch->create_graph();
  auto signal = body->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (int i = 0; i < 2; ++i) {
    auto node = gu::create_typed_node(*body, Ntype_op::Sub);
    node.set_name("ram" + std::to_string(i));
    node.set_subnode(ram);
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin("Z");
    gu::set_bits(signal, 1);
  }
  body->get_output_pin("z").connect_driver(signal);
  auto top = source.create_io("h2d_top");
  top->add_input("a", 0);
  top->add_output("z", 0);
  top->set_bits("a", 1);
  top->set_bits("z", 1);
  auto graph = top->create_graph();
  signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (int i = 0; i < 2; ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_name("u" + std::to_string(i));
    node.set_subnode(branch);
    node.create_sink_pin("a").connect_driver(signal);
    signal = node.create_driver_pin("z");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("z").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", (dir / "ram.lef").string()};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.output_dir = (dir / "out").string();
  options.cache_dir = (dir / "cache").string();
  options.utilization = .03;
  options.density = .5;
  options.iterations = 10;
  options.bins = 8;
  options.halo_x = 1;
  options.halo_y = 1;
  options.macro_mode = "h2d";
  options.macro_parameters.K = 2;
  options.macro_parameters.iters_per_outer = 5;
  options.macro_parameters.bins = 8;
  options.macro_parameters.evals = 4;
  options.macro_parameters.seed_sa_evals = 4;
  hhds::GraphLibrary flat;
  const auto first = place(*graph, flat, options);
  auto tech = physical::read_lef(options.lefs);
  EXPECT_NO_THROW(check_legality(tech, first.floorplan, 1, 1));
  ASSERT_EQ(first.floorplan.components.size(), 4);
  for (const auto& c : first.floorplan.components) {
    EXPECT_EQ(c.place.status, physical::Status::FIXED);
    EXPECT_EQ(c.place.width, 3170);
    EXPECT_EQ(c.place.height, 5190);
  }
  auto read = [&](const char* name) {
    std::ifstream in(options.output_dir + "/" + name);
    return std::string{std::istreambuf_iterator<char>(in), {}};
  };
  rapidjson::Document report;
  report.Parse(read("macro_topology.json").c_str());
  ASSERT_FALSE(report.HasParseError());
  EXPECT_FALSE(report["cache_hit"].GetBool());
  ASSERT_EQ(report["groups"].Size(), 2);
  for (const auto& g : report["groups"].GetArray()) {
    EXPECT_EQ(g["members"].Size(), 2);
  }
  EXPECT_TRUE(std::filesystem::is_regular_file(options.output_dir + "/h2d.png"));
  hhds::GraphLibrary warm_flat;
  auto warm = place(*graph, warm_flat, options);
  EXPECT_EQ(first.floorplan.components, warm.floorplan.components);
  report.Parse(read("macro_topology.json").c_str());
  ASSERT_FALSE(report.HasParseError());
  EXPECT_TRUE(report["cache_hit"].GetBool());
  options.macro_parameters.seed += 1;
  hhds::GraphLibrary changed;
  auto rerun = place(*graph, changed, options);
  (void)rerun;
  report.Parse(read("macro_topology.json").c_str());
  ASSERT_FALSE(report.HasParseError());
  EXPECT_FALSE(report["cache_hit"].GetBool());
  // Auto's active estimator is part of the restored macro report, including
  // when a macros-only final pass has no movable cells to run GP on.
  options.route_model = "auto";
  options.macro_parameters.routability = true;
  options.macro_route.policy.switch_overflow = 1000000;
  options.macro_parameters.iters_per_outer = 25;
  options.cache_dir = (dir / "auto_cache").string();
  hhds::GraphLibrary auto_flat;
  const auto auto_first = place(*graph, auto_flat, options);
  report.Parse(read("macro_topology.json").c_str());
  ASSERT_FALSE(report.HasParseError());
  ASSERT_STREQ(report["route_model"].GetString(), "rsmt");
  rapidjson::Document route_options;
  route_options.Parse(read("route_options.json").c_str());
  ASSERT_FALSE(route_options.HasParseError());
  EXPECT_TRUE(route_options["stages"]["macro"]["feedback_enabled"].GetBool());
  EXPECT_FALSE(route_options["stages"]["final"]["feedback_enabled"].GetBool());
  const auto route_overflow = report["rudy_overflow"].GetDouble();
  const auto merit = report["merit"].GetDouble();
  hhds::GraphLibrary auto_warm_flat;
  const auto auto_warm = place(*graph, auto_warm_flat, options);
  EXPECT_EQ(auto_first.floorplan.components, auto_warm.floorplan.components);
  report.Parse(read("macro_topology.json").c_str());
  ASSERT_FALSE(report.HasParseError());
  EXPECT_TRUE(report["cache_hit"].GetBool());
  EXPECT_STREQ(report["route_model"].GetString(), "rsmt");
  EXPECT_DOUBLE_EQ(report["rudy_overflow"].GetDouble(), route_overflow);
  EXPECT_DOUBLE_EQ(report["merit"].GetDouble(), merit);
  // A Rudy probe can also latch RSMT. Both the cold report and restored
  // topology must score that active model, not the requested Rudy policy.
  options.route_model = "rudy";
  options.macro_route.policy.probe = true;
  options.macro_route.policy.target_overflow = 0;
  options.macro_parameters.iters_per_outer = 100;
  options.macro_parameters.route_cap_h = 1e-8;
  options.macro_parameters.route_cap_v = 1e-8;
  options.density = .9;
  options.cache_dir = (dir / "probe_cache").string();
  hhds::GraphLibrary probe_flat;
  const auto probe_first = place(*graph, probe_flat, options);
  report.Parse(read("macro_topology.json").c_str());
  ASSERT_FALSE(report.HasParseError());
  EXPECT_FALSE(report["cache_hit"].GetBool());
  ASSERT_STREQ(report["route_model"].GetString(), "rsmt");
  const auto probe_overflow = report["rudy_overflow"].GetDouble();
  const auto probe_merit = report["merit"].GetDouble();
  hhds::GraphLibrary probe_warm_flat;
  const auto probe_warm = place(*graph, probe_warm_flat, options);
  EXPECT_EQ(probe_first.floorplan.components, probe_warm.floorplan.components);
  report.Parse(read("macro_topology.json").c_str());
  ASSERT_FALSE(report.HasParseError());
  EXPECT_TRUE(report["cache_hit"].GetBool());
  EXPECT_STREQ(report["route_model"].GetString(), "rsmt");
  EXPECT_DOUBLE_EQ(report["rudy_overflow"].GetDouble(), probe_overflow);
  EXPECT_DOUBLE_EQ(report["merit"].GetDouble(), probe_merit);
  options.macro_route.policy.probe = false;
  options.macro_route.policy.target_overflow = 1e-9;
  options.macro_parameters.iters_per_outer = 25;
  options.macro_parameters.route_cap_h = 0;
  options.macro_parameters.route_cap_v = 0;
  options.density = .5;
  options.route_model = "rudy";
  options.macro_parameters.routability = false;
  // The plain flow keeps each hierarchy instance's color separate even when
  // both instances use the same SRAM master and local color number.
  for (auto node : body->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Sub) {
      livehd::graph_util::Color_group::set(node, std::string("bank:color:1"));
    }
  }
  options.macro_mode = "none";
  options.cache_dir = (dir / "plain_cache").string();
  options.macro_align_weight = 25;
  options.macro_align_sigma = .25;
  options.macro_align_start = 0;
  options.macro_align_full = 20;
  options.macro_snap = true;
  options.iterations = 40;
  options.io_iterations = 10;
  hhds::GraphLibrary aligned_flat;
  const auto aligned = place(*graph, aligned_flat, options);
  EXPECT_NO_THROW(check_legality(tech, aligned.floorplan, 1, 1));
  report.Parse(read("alignment.json").c_str());
  ASSERT_FALSE(report.HasParseError());
  ASSERT_EQ(report["macros"].Size(), 4);
  std::map<int, unsigned> classes;
  std::map<int, std::string> colors;
  for (const auto& macro : report["macros"].GetArray()) {
    const int id = macro["class"].GetInt();
    ASSERT_GE(id, 0);
    ++classes[id];
    colors[id] = macro["color"].GetString();
  }
  ASSERT_EQ(classes.size(), 2);
  for (const auto& [id, count] : classes) {
    (void)id;
    EXPECT_EQ(count, 2);
  }
  EXPECT_NE(colors.begin()->second, colors.rbegin()->second);
  // Global GP alignment groups the same master across colors and hierarchy,
  // while the end-of-GP snap still retains its original hierarchy classes.
  options.macro_align_global = true;
  hhds::GraphLibrary global_flat;
  const auto global = place(*graph, global_flat, options);
  EXPECT_NO_THROW(check_legality(tech, global.floorplan, 1, 1));
  report.Parse(read("alignment.json").c_str());
  ASSERT_TRUE(report["global_same_master"].GetBool());
  classes.clear();
  for (const auto& macro : report["macros"].GetArray()) {
    ++classes[macro["class"].GetInt()];
  }
  ASSERT_EQ(classes.size(), 1);
  EXPECT_EQ(classes.begin()->second, 4);
}

TEST(Placement, PlacementColorsUseLibertyRolesAndPinsMoveWithoutSta) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "fp_color_adapter";
  std::filesystem::create_directories(dir);
  {
    std::ofstream lef(dir / "ram.lef");
    lef << "VERSION 5.8 ;\nMACRO RAM\n CLASS BLOCK ; SIZE 5 BY 5 ; SYMMETRY X Y ;\n";
    for (const auto* pin : {"P", "X", "Y", "E", "Z"}) {
      lef << " PIN " << pin << "\n DIRECTION " << (std::string(pin) == "Z" ? "OUTPUT" : "INPUT")
          << " ; USE SIGNAL ;\n PORT LAYER met1 ; RECT 0 0.1 0.1 0.2 ; END\n END " << pin << '\n';
    }
    lef << "END RAM\nEND LIBRARY\n";
    std::ofstream lib(dir / "ram.lib");
    lib << R"(library(ram) { cell(RAM) {
      memory() { type: ram; address_width: 1; word_width: 1; }
      pin(P) { direction: input; clock: true; }
      pin(X) { direction: input; }
      pin(Y) { direction: input; memory_write() { address: X; } }
      pin(E) { direction: input; }
      pin(Z) { direction: output; memory_read() { address: X; } }
    } })";
    std::ifstream cells("inou/lefdef/tests/data/sky130hd.lib");
    lib << cells.rdbuf();
  }
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("fp_colors");
  io->add_input("clk", 1);
  io->set_bits("clk", 1);
  io->add_input("in", 0);
  io->set_bits("in", 1);
  for (int i = 0; i < 2; ++i) {
    io->add_output("out" + std::to_string(i), i);
    io->set_bits("out" + std::to_string(i), 1);
  }
  auto graph = io->create_graph();
  auto input = graph->get_input_pin("in");
  gu::set_bits(input, 1);
  auto inv_io = source.create_io("sky130_fd_sc_hd__inv_1");
  inv_io->add_input("A", 0);
  inv_io->add_output("Y", 0);
  auto ram_io = source.create_io("RAM");
  for (const auto* pin : {"P", "X", "Y", "E"}) {
    ram_io->add_input(pin, ram_io->get_input_pin_decls().size());
  }
  ram_io->add_output("Z", 0);
  const auto inverter = [&](const std::string& name, hhds::Pin_class from) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(inv_io);
    n.set_name(name);
    livehd::graph_util::Color_group::set(n, "synthesis-kept");
    n.create_sink_pin("A").connect_driver(from);
    auto output = n.create_driver_pin("Y");
    gu::set_bits(output, 1);
    return output;
  };
  // The clock must have a distinct source; a data branch of the same physical
  // buffered clock is intentionally excluded from all placement edges.
  auto clock_input = graph->get_input_pin("clk");
  gu::set_bits(clock_input, 1);
  const auto clock = inverter("clock_logic", clock_input), enable = inverter("enable_logic", input);
  const auto constant_data = inverter("constant_buffer2", inverter("constant_buffer1", gu::create_const(*graph, *Dlop::create_integer(0))));
  for (int i = 0; i < 2; ++i) {
    const auto name = "ram" + std::to_string(i);
    auto pre = inverter(name + "_input", input);
    auto ram = gu::create_typed_node(*graph, Ntype_op::Sub);
    ram.set_subnode(ram_io);
    ram.set_name(name);
    livehd::graph_util::Color_group::set(ram, "synthesis-kept");
    ram.create_sink_pin("P").connect_driver(clock);
    ram.create_sink_pin("E").connect_driver(enable);
    ram.create_sink_pin("X").connect_driver(pre);
    ram.create_sink_pin("Y").connect_driver(constant_data);
    auto q = ram.create_driver_pin("Z");
    gu::set_bits(q, 1);
    auto post = inverter(name + "_output", q);
    graph->get_output_pin("out" + std::to_string(i)).connect_driver(post);
  }
  auto o = plain_options();
  o.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", (dir / "ram.lef").string()};
  o.liberty = (dir / "ram.lib").string();
  o.output_dir = (dir / "out").string();
  o.fp_place = o.fp_colors = o.fp_pin_adjust = true;
  o.macro_pin_adjust = true;
  o.macro_cell_density_weight = 2;
  o.macro_density_pull_weight = .1;
  o.local_density_bins = 32;
  o.macro_pin_interval = 5;
  for (const auto* color_source : {"placement", "memory_first"}) {
    o.fp_anchor_macros_only = true;
    o.fp_color_source = color_source;
    o.fp_color_minimum = 0;
    o.fp_iterations = 40;
    o.iterations = 20;
    o.io_iterations = 10;
    o.fp_pin_interval = 5;
    o.bins = 8;
    o.utilization = .05;
    hhds::GraphLibrary run_flat;
    const auto result = place(*graph, run_flat, o);
    EXPECT_NO_THROW(check_legality(physical::read_lef(o.lefs), result.floorplan));
    const auto read_json = [&](const std::string& name) {
      std::ifstream file(dir / "out" / name);
      const std::string text{std::istreambuf_iterator<char>(file), {}};
      rapidjson::Document doc;
      doc.Parse(text.c_str());
      return doc;
    };
    auto colors = read_json("fp_placement_colors.json");
    ASSERT_FALSE(colors.HasParseError());
    ASSERT_EQ(colors["colors"].Size(), 2);
    for (const auto& c : colors["colors"].GetArray()) {
      EXPECT_EQ(c["macros"].GetInt(), 1);
      EXPECT_EQ(c["members"].GetUint64(), o.fp_color_source == "memory_first" ? 2 : 3);
    }
    auto report = read_json("fp_place.json");
    ASSERT_FALSE(report.HasParseError());
    EXPECT_TRUE(report["distance_attraction"].GetBool());
    EXPECT_TRUE(report["fixed_anchor_macros_only"].GetBool());
    EXPECT_EQ(report["attraction_outside"].GetDouble(), 4);
    EXPECT_GT(report["fp_attraction_coefficient"].GetDouble(), 0);
    EXPECT_GT(report["macro_attraction_coefficient"].GetDouble(), 0);
    EXPECT_EQ(report["macro_attraction_calibration_iteration"].GetInt(), 0);
    EXPECT_GE(report["pin_updates"].GetUint64(), 2);
    EXPECT_GE(report["macro_pin_updates"].GetUint64(), 1);
    EXPECT_GT(report["fp_iterations"].GetInt(), 0);
    EXPECT_EQ(report["fp_macro_cell_density_seconds"].GetDouble(), 0);
    EXPECT_EQ(report["fp_macro_cell_density_force"].GetDouble(), 0);
    EXPECT_EQ(report["fp_macro_density_pull_seconds"].GetDouble(), 0);
    EXPECT_EQ(report["fp_macro_density_pull_force"].GetDouble(), 0);
    auto macro_history = read_json("gp_history.json");
    ASSERT_FALSE(macro_history.HasParseError());
    EXPECT_EQ(macro_history["macro_cell_density_weight"].GetDouble(), o.macro_cell_density_weight);
    EXPECT_EQ(macro_history["macro_cell_density_reach"].GetDouble(), 2);
    EXPECT_GT(macro_history["macro_cell_density_screening_length_dbu"].GetDouble(), 0);
    EXPECT_GT(macro_history["macro_cell_density_coefficient"].GetDouble(), 0);
    EXPECT_GT(macro_history["macro_cell_density_seconds"].GetDouble(), 0);
    EXPECT_GT(macro_history["macro_density_pull_seconds"].GetDouble(), 0);
    for (auto node : graph->body().nodes()) {
      if (livehd::graph_util::Color_group::has(node)) {
        EXPECT_EQ(livehd::graph_util::Color_group::text(node), "synthesis-kept");
      }
    }
    for (const auto& t : result.floorplan.terminals) {
      const auto it = std::find_if(result.parasitics->terminals.begin(), result.parasitics->terminals.end(), [&](const auto& p) { return p.name == t.name; });
      ASSERT_NE(it, result.parasitics->terminals.end());
      EXPECT_EQ(it->x, t.x);
      EXPECT_EQ(it->y, t.y);
    }
  }
  // Two identical runs without a timing callback place identically.
  std::optional<physical::Floorplan> off_frame;
  for (unsigned run = 0; run < 2; ++run) {
    auto plain = o;
    plain.output_dir = (dir / ("repeat_" + std::to_string(run))).string();
    hhds::GraphLibrary plain_flat;
    const auto result = place(*graph, plain_flat, plain);
    EXPECT_NO_THROW(check_legality(physical::read_lef(plain.lefs), result.floorplan));
    EXPECT_EQ(result.floorplan.nets.size(), result.parasitics->nets.size());
    if (!off_frame) {
      off_frame = result.floorplan;
    } else {
      ASSERT_EQ(off_frame->components.size(), result.floorplan.components.size());
      for (size_t n = 0; n < off_frame->components.size(); ++n) {
        EXPECT_EQ(off_frame->components[n].place, result.floorplan.components[n].place);
      }
    }
  }
  // Automatic IO uses its plain preview, independently of macro GP pressure.
  {
    auto io_options = o;
    io_options.fp_place = false;
    io_options.fp_auto = false;
    io_options.macro_pin_adjust = false;
    io_options.output_dir = (dir / "io_without_pressure").string();
    io_options.macro_cell_density_weight = io_options.macro_density_pull_weight = 0;
    hhds::GraphLibrary plain_flat;
    const auto plain_io = place(*graph, plain_flat, io_options);
    io_options.output_dir = (dir / "io_with_pressure").string();
    io_options.macro_cell_density_weight = o.macro_cell_density_weight;
    io_options.macro_density_pull_weight = o.macro_density_pull_weight;
    hhds::GraphLibrary pressure_flat;
    const auto pressure_io = place(*graph, pressure_flat, io_options);
    ASSERT_EQ(plain_io.floorplan.terminals.size(), pressure_io.floorplan.terminals.size());
    for (size_t i = 0; i < plain_io.floorplan.terminals.size(); ++i) {
      const auto& plain = plain_io.floorplan.terminals[i];
      const auto& pressure = pressure_io.floorplan.terminals[i];
      EXPECT_EQ(plain.name, pressure.name);
      EXPECT_EQ(plain.x, pressure.x);
      EXPECT_EQ(plain.y, pressure.y);
    }
  }
  // Without FP, macro GP still owns IO movement. A fixed macro/IO handoff
  // suppresses that callback in the final cell solve, even with the flag set.
  o.fp_place = o.fp_colors = o.fp_pin_adjust = false;
  o.fp_auto = false;
  o.output_dir = (dir / "macro_only").string();
  o.floorplan = (dir / "out/out.def").string();
  const auto macro_only = place(*graph, flat, o);
  EXPECT_TRUE(std::filesystem::exists(dir / "macro_only/macro_pins.jsonl"));
  EXPECT_FALSE(std::filesystem::exists(dir / "macro_only/fp_pins.jsonl"));
  auto frame = macro_only.floorplan;
  const auto tech = physical::read_lef(o.lefs);
  for (auto& c : frame.components) {
    if (!tech.macros.at(c.macro).klass.starts_with("CORE")) {
      c.place.status = physical::Status::FIXED;
    }
  }
  for (auto& t : frame.terminals) {
    t.status = physical::Status::FIXED;
  }
  o.floorplan = (dir / "fixed.def").string();
  physical::write_def(frame, o.floorplan);
  o.output_dir = (dir / "final").string();
  hhds::GraphLibrary final_flat;
  const auto final = place(*graph, final_flat, o);
  EXPECT_FALSE(std::filesystem::exists(dir / "final/macro_pins.jsonl"));
  {
    std::ifstream history_file(dir / "final/gp_history.json");
    const std::string text{std::istreambuf_iterator<char>(history_file), {}};
    rapidjson::Document report;
    report.Parse(text.c_str());
    ASSERT_FALSE(report.HasParseError());
    EXPECT_EQ(report["macro_cell_density_weight"].GetDouble(), 0);
    EXPECT_EQ(report["macro_cell_density_seconds"].GetDouble(), 0);
    EXPECT_EQ(report["macro_density_pull_weight"].GetDouble(), 0);
    EXPECT_EQ(report["macro_density_pull_seconds"].GetDouble(), 0);
    EXPECT_EQ(report["local_density_grid_seconds"].GetDouble(), 0);
  }
  for (const auto& t : final.floorplan.terminals) {
    const auto it = std::find_if(frame.terminals.begin(), frame.terminals.end(), [&](const auto& p) { return p.name == t.name; });
    ASSERT_NE(it, frame.terminals.end());
    EXPECT_EQ(t.x, it->x);
    EXPECT_EQ(t.y, it->y);
    EXPECT_EQ(t.status, physical::Status::FIXED);
  }
  o.floorplan.clear();
  o.fp_place = o.fp_colors = true;
  o.analyze_colors_only = true;
  o.final_cells = false;
  o.fp_evaluate = [](const Result&) -> Timing_feedback { throw std::runtime_error("analysis invoked STA"); };
  o.after_stage = [](Placement_stage, const Result&) {
    ADD_FAILURE() << "color analysis invoked a stage callback";
    return false;
  };
  o.output_dir = (dir / "analysis").string();
  hhds::GraphLibrary analysis_flat;
  const auto analysis = place(*graph, analysis_flat, o);
  EXPECT_TRUE(std::filesystem::exists(dir / "analysis/fp_placement_colors.json"));
  EXPECT_FALSE(std::filesystem::exists(dir / "analysis/fp_gp.json"));
  EXPECT_FALSE(std::filesystem::exists(dir / "analysis/gp_history.json"));
  EXPECT_GE(analysis.floorplan.components.size(), 6);
  EXPECT_EQ(analysis.parasitics, nullptr);
  EXPECT_FALSE(analysis.graph->get_input_node().attr(attrs::placement_rc).has());
}
TEST(Placement, ProxyMemoryColorsExcludeSharedClockAndResetLogic) {
  hhds::GraphLibrary source, flat;
  const auto io = source.create_io("proxy_colors");
  io->add_input("in", 0);
  io->set_bits("in", 1);
  for (unsigned i = 0; i < 2; ++i) {
    io->add_output("out" + std::to_string(i), i);
    io->set_bits("out" + std::to_string(i), 1);
  }
  auto graph = io->create_graph();
  auto input = graph->get_input_pin("in");
  gu::set_bits(input, 1);
  const auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  const auto control = [&](const char* name) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(inv);
    n.set_name(name);
    n.create_sink_pin("A").connect_driver(input);
    auto pin = n.create_driver_pin("Y");
    gu::set_bits(pin, 1);
    return pin;
  };
  const auto clock = control("shared_clock"), reset = control("shared_reset");
  for (unsigned i = 0; i < 2; ++i) {
    auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
    mem.set_name("ram" + std::to_string(i));
    for (auto [pid, value] : std::vector<std::pair<unsigned, int>>{
             { 1, 1},
             { 9, 2},
             { 4, 1},
             { 7, 1},
             {10, 1}
    }) {
      mem.create_sink_pin(pid).connect_driver(gu::create_const(*graph, *Dlop::create_integer(value)));
    }
    mem.create_sink_pin(0).connect_driver(input);
    mem.create_sink_pin(2).connect_driver(clock);
    mem.create_sink_pin(14).connect_driver(reset);
    auto q = mem.create_driver_pin(0);
    gu::set_bits(q, 1);
    graph->get_output_pin("out" + std::to_string(i)).connect_driver(q);
  }
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/proxy_colors";
  options.fp_place = options.fp_colors = true;
  options.fp_color_source = "placement";
  options.fp_color_minimum = 0;
  options.bins = 8;
  options.fp_iterations = options.iterations = options.io_iterations = 20;
  options.utilization = .05;
  const auto placed = place(*graph, flat, options);
  std::ifstream input_report(options.output_dir + "/fp_placement_colors.json");
  const std::string text{std::istreambuf_iterator<char>(input_report), {}};
  rapidjson::Document report;
  report.Parse(text.c_str());
  ASSERT_FALSE(report.HasParseError());
  ASSERT_EQ(report["colors"].Size(), 2);
  for (const auto& c : report["colors"].GetArray()) {
    EXPECT_EQ(c["members"].GetUint64(), 1);
    EXPECT_EQ(c["macros"].GetInt(), 1);
  }
  EXPECT_EQ(placed.floorplan.components.size(), 6);  // Two macros, two controls, and one enable tie per macro.
  EXPECT_EQ(
      std::count_if(placed.floorplan.components.begin(), placed.floorplan.components.end(), [](const auto& c) { return c.macro == "sky130_fd_sc_hd__inv_1"; }),
      2);
}
TEST(Placement, TimingPrioritySurvivesAbacusAndDetail) {
  namespace dp = DreamPlace::native;
  dp::Design d;
  d.layout = {0, 0, 12, 2, 1, 1};
  d.num_movable = 3;
  d.node_x = {4, 4, 8};
  d.node_y = {0, 0, 1};
  d.node_size_x = {2, 2, 2};
  d.node_size_y = {1, 1, 1};
  d.pin2node = {0, 2, 1, 2};
  d.pin_offset_x = {1, 1, 1, 1};
  d.pin_offset_y = {.5, .5, .5, .5};
  d.flat_net2pin = {0, 1, 2, 3};
  d.flat_net2pin_start = {0, 2, 4};
  d.build_maps();
  d.node_legalize_weights = {100, 1, 1};
  d.node_legalize_anchor_x = d.node_x;
  d.node_legalize_anchor_y = d.node_y;
  dp::detail::legalize(d, 2, 2);
  ASSERT_TRUE(dp::is_legal(d));
  EXPECT_DOUBLE_EQ(d.node_x[0], 4);
  EXPECT_DOUBLE_EQ(d.node_y[0], 0);
  dp::detail::detailed_place(d, 2, 2, 1);
  EXPECT_TRUE(dp::is_legal(d));
  EXPECT_DOUBLE_EQ(d.node_x[0], 4);
  EXPECT_DOUBLE_EQ(d.node_y[0], 0);
}

TEST(Placement, TimingLegalizationRejectsInvalidWeightArrays) {
  DreamPlace::native::Design d;
  d.layout = {0, 0, 4, 1, 1, 1};
  d.num_movable = 1;
  d.node_x = {0};
  d.node_y = {0};
  d.node_size_x = {1};
  d.node_size_y = {1};
  d.flat_net2pin_start = {0};
  d.build_maps();
  d.node_legalize_weights = {1, 2};
  EXPECT_THROW(d.validate(), std::invalid_argument);
  d.node_legalize_weights = {std::numeric_limits<double>::infinity()};
  EXPECT_THROW(d.validate(), std::invalid_argument);
}

}  // namespace livehd::placement

namespace livehd::placement {
TEST(Placement, SharedCharacterizedTiesSplitEveryPhysicalBitAndPersist) {
  hhds::GraphLibrary source, flat;
  auto graph = both_constants(source);
  auto tie_io = source.create_io("source_cell");
  tie_io->add_output("power", 0);
  tie_io->set_bits("power", 1);
  auto tie = gu::create_typed_node(*graph, Ntype_op::Sub);
  tie.set_subnode(tie_io);
  tie.set_name("ordinary_imported_instance");
  auto high = tie.create_driver_pin("power");
  gu::set_bits(high, 1);
  for (auto node : graph->body().nodes()) {
    if (node.get_name() == "nand") {
      for (const auto& name : {"A", "B"}) {
        auto sink = node.create_sink_pin(name);
        gu::drop_drivers(sink);
        sink.connect_driver(high);
      }
    }
  }
  graph->get_io()->set_bits("k", 2);
  gu::drop_drivers(graph->get_output_pin("k"));
  graph->get_output_pin("k").connect_driver(gu::create_const(*graph, *Dlop::from_pyrope("0ub11")));
  auto options = tie_options("local_shared_bits", {
                                                      {"source_cell",   {{"power", true}}},
                                                      {"ground_cell", {{"ground", false}}}
  });
  options.cache_dir = options.output_dir + "/cache";
  const auto first = place(*graph, flat, options);
  const auto check = [&](const Result& placed) {
    unsigned high_count = 0, low_count = 0;
    std::set<std::string> names;
    for (const auto& cell : placed.floorplan.components) {
      if (cell.macro != "source_cell" && cell.macro != "ground_cell") {
        continue;
      }
      names.insert(cell.name);
      high_count += cell.macro == "source_cell";
      low_count += cell.macro == "ground_cell";
      unsigned nets = 0;
      for (const auto& net : placed.floorplan.nets) {
        if (!net.connections.empty() && net.connections.front().instance == cell.name) {
          ++nets;
          EXPECT_EQ(net.connections.size(), 2) << cell.name;
          EXPECT_EQ(net.connections.front().pin, cell.macro == "source_cell" ? "power" : "ground");
        }
      }
      EXPECT_EQ(nets, 1) << cell.name;
    }
    EXPECT_EQ(high_count, 4);
    EXPECT_EQ(low_count, 1);
    check_legality(physical::read_lef(options.lefs), placed.floorplan);
    return names;
  };
  const auto names = check(first);
  for (bool cached_original : {false, true}) {
    hhds::GraphLibrary again;
    auto next = options;
    if (!cached_original) {
      next.previous = std::make_shared<physical::Floorplan>(first.floorplan);
      next.legalize_cells = true;
    }
    const auto repeated = place(cached_original ? *graph : *first.graph, again, next);
    EXPECT_EQ(check(repeated), names);
  }
}
}  // namespace livehd::placement

namespace livehd::placement {
TEST(Placement, TimingPriorityHandlesDenseFragmentedRowsAndFixedObstacles) {
  namespace dp = DreamPlace::native;
  dp::Design d;
  d.layout = {0, 0, 12, 2, 1, 1};
  d.num_movable = 6;
  d.node_x = {4, 4, 4, 4, 4, 4, 2, 6, 10, 2, 6, 10};
  d.node_y = {0, 0, 0, 1, 1, 1, 0, 0, 0, 1, 1, 1};
  d.node_size_x.assign(d.node_x.size(), 2);
  d.node_size_y.assign(d.node_x.size(), 1);
  d.flat_net2pin_start = {0};
  d.build_maps();
  d.node_legalize_weights.assign(d.node_x.size(), 1);
  d.node_legalize_weights[0] = 100;
  d.node_legalize_anchor_x = d.node_x;
  d.node_legalize_anchor_y = d.node_y;
  const auto before_x = d.node_x, before_y = d.node_y;
  dp::detail::legalize(d, 2, 2);
  EXPECT_TRUE(dp::is_legal(d));
  EXPECT_DOUBLE_EQ(d.node_x[0], 4);
  EXPECT_DOUBLE_EQ(d.node_y[0], 0);
  for (size_t i = d.num_movable; i < d.node_x.size(); ++i) {
    EXPECT_EQ(d.node_x[i], before_x[i]);
    EXPECT_EQ(d.node_y[i], before_y[i]);
  }
}

TEST(Placement, BeforeLegalizeReceivesPhysicalHaloCoordinatesAndPreservesAnchors) {
  namespace dp = DreamPlace::native;
  dp::Design d;
  d.layout = {0, 0, 12, 4, 1, 1};
  d.num_movable = 1;
  d.node_x = {5, 1};
  d.node_y = {1, 1};
  d.node_size_x = {1, 2};
  d.node_size_y = {1, 1};
  d.node_macro = {0, 1};
  d.node_halo_x = d.node_halo_y = {0, 1};
  d.flat_net2pin_start = {0};
  d.build_maps();
  dp::Options options;
  options.max_iterations = 0;
  options.add_fillers = false;
  options.detailed_place = false;
  options.bins_x = options.bins_y = 2;
  unsigned calls = 0;
  options.before_legalize = [&](dp::Design& snapshot) {
    ++calls;
    EXPECT_EQ(snapshot.node_x[1], 1);
    EXPECT_EQ(snapshot.node_y[1], 1);
    EXPECT_EQ(snapshot.node_size_x[1], 2);
    EXPECT_EQ(snapshot.node_size_y[1], 1);
    snapshot.node_legalize_weights = {10, 1};
    snapshot.node_legalize_anchor_x = snapshot.node_x;
    snapshot.node_legalize_anchor_y = snapshot.node_y;
  };
  const auto result = dp::place(d, options);
  EXPECT_TRUE(result.legal);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(d.node_legalize_anchor_x, (std::vector<double>{5, 1}));
  EXPECT_EQ(d.node_legalize_anchor_y, (std::vector<double>{1, 1}));
  EXPECT_EQ(d.node_x[1], 1);
  EXPECT_EQ(d.node_y[1], 1);
}

TEST(Placement, MacroRankingUpdatesOnlyAtDensityMilestones) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "macro_ranking_milestones";
  std::filesystem::create_directories(root);
  std::ifstream input("inou/lefdef/tests/data/sky130hd.lef");
  std::string lef{std::istreambuf_iterator<char>(input), {}};
  lef.replace(lef.find("CLASS CORE"), std::string("CLASS CORE").size(), "CLASS BLOCK");
  const auto path = (root / "macro.lef").string();
  std::ofstream(path) << lef;
  hhds::GraphLibrary source, placed_library;
  auto graph = tie_graph(source, false);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", path};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.output_dir = (root / "out").string();
  options.core = {0, 0, 30, 30};
  options.bins = 2;
  options.iterations = options.min_iterations = 120;
  options.macro_timing_interval = 10;
  unsigned ranking_calls = 0;
  options.fp_evaluate = [](const Result&) { return Timing_feedback{}; };
  options.gp_rank = [&](const Ranking_view&) {
    ++ranking_calls;
    Timing_feedback feedback;
    feedback.ranking_only = true;
    feedback.pin("inv:A").slack = -10;
    return feedback;
  };
  const auto placed = place(*graph, placed_library, options);
  EXPECT_GT(ranking_calls, 0U);
  EXPECT_LE(ranking_calls, 2U);
  EXPECT_NO_THROW(check_legality(options.technology().lef, placed.floorplan));
  std::ifstream trace(options.output_dir + "/macro_timing.jsonl");
  ASSERT_TRUE(trace);
  unsigned samples = 0;
  for (std::string line; std::getline(trace, line);) {
    rapidjson::Document sample;
    sample.Parse(line.c_str());
    ASSERT_FALSE(sample.HasParseError());
    EXPECT_TRUE(sample["ranking_only"].GetBool());
    EXPECT_LE(sample["overflow"].GetDouble(), .2);
    ++samples;
  }
  EXPECT_EQ(samples, ranking_calls);

  options.output_dir += "_handoff";
  options.macro_legalize_cells = false;
  options.after_stage = [](Placement_stage, const Result&) { return false; };
  hhds::GraphLibrary handoff_library;
  const auto handoff = place(*graph, handoff_library, options);
  ASSERT_TRUE(handoff.macro_gp_timing);
  EXPECT_FALSE(handoff.macro_gp_timing->pin_locations.empty());
  EXPECT_NE(handoff.macro_gp_timing->parasitics, nullptr);
}

TEST(Placement, WarmAreaRecoveryRanksPeriodicallyAfterDensityMilestonesAreConsumed) {
  hhds::GraphLibrary source, initial_library, resumed_library;
  const auto graph = tie_graph(source, false);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/warm_area_timing_milestones";
  options.core = {0, 0, 30, 30};
  options.bins = 2;
  options.iterations = options.min_iterations = 50;
  options.final_timing_start = 0;
  options.macro_timing_interval = 5;
  options.legroute = true;
  options.legroute_plan.iterations = 50;
  options.legroute_plan.min_iterations = 50;
  options.legroute_plan.timing_interval = 5;
  options.placement_session = std::make_shared<Placement_session>();
  unsigned rankings = 0;
  options.fp_evaluate = [](const Result&) { return Timing_feedback{}; };
  options.gp_rank = [&](const Ranking_view& state) {
    EXPECT_NE(state.graph, nullptr);
    EXPECT_NE(state.parasitics, nullptr);
    ++rankings;
    Timing_feedback feedback;
    feedback.ranking_only = true;
    feedback.pin("inv:A").slack = -10;
    return feedback;  // Criticality feedback does not require a WNS result.
  };
  const auto initial = place(*graph, initial_library, options);
  ASSERT_TRUE(options.placement_session->live());
  ASSERT_GT(rankings, 0u);
  ASSERT_LE(rankings, 4u);  // at the density milestones and at the stage's legal pose, not periodically
  // The stage's legal pose rebinds the optimizer; put it back in the state a solve leaves that consumed both
  // density milestones, which is what the warm recovery below must not depend on.
  auto before = options.placement_session->snapshot();
  before.optimizer.convergence.checkpoint_milestone = 2;
  options.placement_session->restore(before);
  const auto spent = options.placement_session->spent_iterations();
  rankings = 0;
  options.core = {0, 0, 40, 40};
  options.output_dir += "_resumed";
  options.placement_area_resume = true;
  options.restart_seed = std::make_shared<physical::Floorplan>(initial.floorplan);
  const auto resumed = place(*graph, resumed_library, options);
  const auto after = options.placement_session->snapshot();
  EXPECT_GE(rankings, 10u);
  // the grown core gets at least the plan budget and at most 400 steps (it stops at the overflow goal)
  EXPECT_GE(options.placement_session->spent_iterations() - spent, 50u);
  EXPECT_LE(options.placement_session->spent_iterations() - spent, 400u);
  EXPECT_EQ(options.placement_session->cold_starts(), 1u);
  EXPECT_EQ(after.identities, before.identities);
  EXPECT_GT(after.physical.layout.xh, before.physical.layout.xh);
  EXPECT_GT(after.physical.layout.yh, before.physical.layout.yh);
  EXPECT_EQ(resumed.floorplan.components.size(), initial.floorplan.components.size());
  EXPECT_FALSE(after.optimizer.convergence.timing_observed);
}

TEST(Placement, ACachedPlacementStandsForEveryByteOfItsFrame) {
  hhds::GraphLibrary source, frame_library;
  auto graph = tie_graph(source, false);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/whole_frame";
  options.iterations = 10;
  options.bins = 4;
  auto frame = place(*graph, frame_library, options).floorplan;
  frame.components.clear();
  frame.nets.clear();
  for (auto& terminal : frame.terminals) {
    terminal.status = physical::Status::FIXED;
  }
  options.floorplan = options.output_dir + "/frame.def";
  options.cache_dir = options.output_dir + "/cache";
  const auto reused = [&](const char* last) {
    physical::write_def(frame, options.floorplan);
    std::ofstream(options.floorplan, std::ios::app) << std::string(200000, '#') << '\n' << last << '\n';  // more than is read at once
    hhds::GraphLibrary flat;
    return place(*graph, flat, options).qor.contains("\"hit\":true");
  };
  EXPECT_FALSE(reused("# one"));
  EXPECT_TRUE(reused("# one"));
  EXPECT_FALSE(reused("# two"));
}

TEST(Placement, ObservationalGpSamplingPreservesPlacementAndTimingSchedule) {
  hhds::GraphLibrary source, baseline_library, observed_library;
  auto graph = tie_graph(source, false);
  auto options = plain_options();
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/gp_observation_baseline";
  options.iterations = options.min_iterations = 40;
  options.bins = 4;
  options.threads = 1;
  options.final_timing_start = 20;
  options.macro_timing_interval = 10;
  unsigned timing_calls = 0;
  options.fp_evaluate = [&](const Result&) {
    ++timing_calls;
    Timing_feedback timing;
    timing.time_unit_ps = 1;
    timing.delay = 10;
    timing.wns = -1;
    timing.tns = -2;
    return timing;
  };
  const auto baseline = place(*graph, baseline_library, options);
  const auto baseline_calls = timing_calls;
  timing_calls = 0;
  options.output_dir += "_observed";
  options.gp_observer_interval = 10;
  std::vector<int> iterations;
  options.gp_observer = [&](const Result& snapshot, const Gp_observation& sample) {
    iterations.push_back(sample.iteration);
    EXPECT_TRUE(snapshot.parasitics);
    EXPECT_FALSE(snapshot.floorplan.components.empty());
    EXPECT_DOUBLE_EQ(sample.macro_scale, 1);
    EXPECT_DOUBLE_EQ(sample.route_overflow, sample.opaque_route_overflow);
    EXPECT_GE(sample.hpwl_um, 0);
  };
  const auto observed = place(*graph, observed_library, options);
  EXPECT_EQ(iterations, (std::vector<int>{10, 20, 30, 40}));
  EXPECT_EQ(timing_calls, baseline_calls);
  EXPECT_EQ(observed.net_weights, baseline.net_weights);
  ASSERT_EQ(observed.floorplan.components.size(), baseline.floorplan.components.size());
  for (size_t i = 0; i < baseline.floorplan.components.size(); ++i) {
    const auto& a = baseline.floorplan.components[i];
    const auto& b = observed.floorplan.components[i];
    EXPECT_EQ(a.name, b.name);
    EXPECT_EQ(a.place.x, b.place.x);
    EXPECT_EQ(a.place.y, b.place.y);
    EXPECT_EQ(a.place.orientation, b.place.orientation);
  }
  options.macro_transparency.cycles = 1;
  options.macro_transparency.warmup = 10;
  options.macro_transparency.period = 10;
  std::vector<double> scales;
  options.gp_observer = [&](const Result&, const Gp_observation& sample) { scales.push_back(sample.macro_scale); };
  hhds::GraphLibrary cycled_library;
  place(*graph, cycled_library, options);
  EXPECT_EQ(scales, (std::vector<double>{1, 0, 1, 1}));
  options.macro_transparency = {};
  struct Stop {};
  iterations.clear();
  options.gp_observer = [&](const Result&, const Gp_observation& sample) {
    iterations.push_back(sample.iteration);
    if (sample.iteration == 20) {
      throw Stop{};
    }
  };
  hhds::GraphLibrary stopped;
  EXPECT_THROW(place(*graph, stopped, options), Stop);
  EXPECT_EQ(iterations, (std::vector<int>{10, 20}));
}

TEST(Placement, OriginalDefBlockagesRemainPhysicalConstraintsWithoutSignalInstances) {
  hhds::GraphLibrary source, initial_library, placed_library;
  auto graph = tie_graph(source, false);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/original_blockages_seed";
  options.iterations = 0;
  options.bins = 4;
  options.core = options.die = {0, 0, 18.4, 10.88};
  auto seed = place(*graph, initial_library, options);
  ASSERT_EQ(seed.floorplan.components.size(), 2);
  const auto tech = physical::read_lef(options.lefs);
  const double middle = 9200, top = 10880, row_height = 2720;
  for (auto& c : seed.floorplan.components) {
    if (c.name == "nand") {
      c.place.x = middle;
      c.place.y = 0;
      c.place.orientation = physical::Orientation::N;
      c.place.status = physical::Status::FIXED;
    }
  }
  seed.floorplan.blockages = {
      {false,     {},                    {{0, 0, middle, top}}},
      { true, "nand", {{middle, top - row_height, 18400, top}}}
  };
  const auto path = std::string(std::getenv("TEST_TMPDIR")) + "/original_blockages.def";
  physical::write_def(seed.floorplan, path);
  options.floorplan = path;
  options.output_dir += "_gp";
  options.snapshots = true;
  options.iterations = options.min_iterations = 20;
  options.gp_observer_interval = 10;
  options.fp_pin_adjust = options.macro_pin_adjust = true;
  unsigned observations = 0;
  options.gp_observer = [&](const Result& snapshot, const Gp_observation&) {
    ++observations;
    EXPECT_EQ(snapshot.floorplan.blockages, seed.floorplan.blockages);
    EXPECT_EQ(snapshot.floorplan.components.size(), 2);
    EXPECT_EQ(snapshot.floorplan.terminals.size(), seed.floorplan.terminals.size());
    EXPECT_EQ(snapshot.parasitics->cells.size(), 2);
    for (const auto& c : snapshot.floorplan.components) {
      EXPECT_TRUE(c.name == "inv" || c.name == "nand");
    }
  };
  const auto placed = place(*graph, placed_library, options);
  EXPECT_EQ(observations, 2);
  rapidjson::Document gp;
  const auto gp_path = options.output_dir + "/gp.json";
  std::ifstream gp_file(gp_path);
  const std::string gp_text((std::istreambuf_iterator<char>(gp_file)), {});
  gp.Parse(gp_text.c_str());
  ASSERT_FALSE(gp.HasParseError());
  ASSERT_EQ(gp["nodes"].Size(), 2);
  EXPECT_EQ(placed.floorplan.blockages, seed.floorplan.blockages);
  ASSERT_EQ(placed.floorplan.components.size(), 2);
  EXPECT_NO_THROW(check_legality(tech, placed.floorplan));
  for (const auto& c : placed.floorplan.components) {
    EXPECT_GE(c.place.x, middle);
  }
  auto changed = placed.floorplan;
  const auto moving = std::find_if(changed.components.begin(), changed.components.end(), [](const auto& c) { return c.name == "inv"; });
  ASSERT_NE(moving, changed.components.end());
  moving->place.x = 0;
  moving->place.y = 0;
  moving->place.orientation = physical::Orientation::N;
  EXPECT_THROW(check_legality(tech, changed), std::runtime_error);
  moving->place.x = middle;
  moving->place.y = top - row_height;
  moving->place.orientation = physical::Orientation::FS;
  EXPECT_NO_THROW(check_legality(tech, changed));  // Soft restrictions allow final row packing/repair.
  auto eco = options;
  auto previous = std::make_shared<physical::Floorplan>(placed.floorplan);
  const auto edited = std::find_if(previous->components.begin(), previous->components.end(), [](const auto& c) { return c.name == "inv"; });
  ASSERT_NE(edited, previous->components.end());
  edited->place.x = edited->place.y = 0;
  edited->place.orientation = physical::Orientation::N;
  eco.previous = previous;
  eco.changed_cells = {"inv"};
  eco.legalize_cells = true;
  eco.gp_observer = {};
  eco.output_dir += "_eco";
  hhds::GraphLibrary eco_library;
  const auto repaired = place(*graph, eco_library, eco);
  EXPECT_NO_THROW(check_legality(tech, repaired.floorplan));
  EXPECT_EQ(repaired.floorplan.blockages, placed.floorplan.blockages);
  for (const auto& c : repaired.floorplan.components) {
    EXPECT_GE(c.place.x, middle);
  }
  options.macro_transparency.always = true;
  hhds::GraphLibrary transparent_library;
  EXPECT_THROW(place(*graph, transparent_library, options), std::invalid_argument);
}

TEST(Placement, SegmentedImportedRowsConstrainPlacementSnapshotsAndEco) {
  hhds::GraphLibrary source, seed_library;
  auto graph = tie_graph(source, false);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  const auto root = std::string(std::getenv("TEST_TMPDIR")) + "/segmented_import";
  options.density = .5;
  options.output_dir = root + "/seed";
  options.iterations = 0;
  options.bins = 4;
  options.core = options.die = {0, 0, 18.4, 10.88};
  auto seed = place(*graph, seed_library, options);
  const auto tech = physical::read_lef(options.lefs);
  auto frame = seed.floorplan;
  const auto first = frame.rows.front();
  auto left = first, right = first;
  left.name = "left";
  left.count = 10;
  right.name = "right";
  right.x += 30 * first.step;
  right.count = 10;
  // A hole within one row and a completely missing row both remain forbidden.
  frame.rows = {right, frame.rows[3], left, frame.rows[2]};
  frame.blockages = {
      {false, {}, {{13800, 8160, 18400, 10880}}}
  };
  for (auto& terminal : frame.terminals) {
    terminal.status = physical::Status::FIXED;
  }
  options.floorplan = root + "/segments.def";
  physical::write_def(frame, options.floorplan);
  options.iterations = options.min_iterations = 20;
  options.snapshots = true;
  options.gp_observer_interval = 10;
  unsigned observed = 0;
  options.gp_observer = [&](const Result& snapshot, const Gp_observation&) {
    ++observed;
    EXPECT_EQ(snapshot.floorplan.rows, frame.rows);
    EXPECT_EQ(snapshot.floorplan.blockages, frame.blockages);
    EXPECT_EQ(snapshot.floorplan.components.size(), 2);
    EXPECT_EQ(snapshot.parasitics->cells.size(), 2);
  };
  options.retain_preroute_design = true;
  options.after_stage = [&](Placement_stage, const Result& result) {
    EXPECT_EQ(result.floorplan.rows, frame.rows);
    EXPECT_EQ(result.floorplan.blockages, frame.blockages);
    return false;
  };
  for (bool terminal : {false, true}) {
    hhds::GraphLibrary placed_library;
    options.optimization_pending = !terminal;
    options.output_dir = root + (terminal ? "/terminal" : "/native");
    auto placed = place(*graph, placed_library, options);
    EXPECT_NO_THROW(check_legality(tech, placed.floorplan));
    EXPECT_EQ(placed.floorplan.rows, frame.rows);
    EXPECT_EQ(placed.floorplan.blockages, frame.blockages);
    EXPECT_EQ(placed.floorplan.components.size(), 2);
    ASSERT_NE(placed.preroute_design, nullptr);
    EXPECT_NO_THROW(placed.preroute_design->design.validate());
    EXPECT_EQ(bind_preroute(placed.floorplan, *placed.parasitics, *placed.preroute_design).size(), placed.parasitics->nets.size());
    for (const auto& file : {"out.def", "before_legalization.def", "after_legalization.def"}) {
      auto exported = physical::read_def(options.output_dir + "/" + file);
      EXPECT_EQ(exported.rows, frame.rows);
      EXPECT_EQ(exported.blockages, frame.blockages);
    }
    if (terminal) {
      auto previous = std::make_shared<physical::Floorplan>(placed.floorplan);
      for (auto& cell : previous->components) {
        cell.place.x = 9200;
        cell.place.y = 2720;
      }
      auto eco = options;
      eco.previous = previous;
      eco.floorplan.clear();
      eco.gp_observer = {};
      eco.after_stage = {};
      eco.changed_cells = {"inv", "nand"};
      eco.legalize_cells = true;
      eco.output_dir = root + "/eco";
      hhds::GraphLibrary eco_library;
      const auto repaired = place(*graph, eco_library, eco);
      EXPECT_NO_THROW(check_legality(tech, repaired.floorplan));
      EXPECT_EQ(repaired.floorplan.rows, frame.rows);
      EXPECT_EQ(repaired.floorplan.blockages, frame.blockages);
    }
  }
  EXPECT_GT(observed, 0);
}

TEST(Placement, TieLocalizationRespectsHardDefExclusionsAfterNativeLegalization) {
  hhds::GraphLibrary source, seed_library, placed_library;
  auto graph = tie_graph(source);
  for (auto node : graph->body().nodes()) {
    if (node.get_name() == "nand") {
      Ann_place fixed(9200, 0, 1840, 2720);
      fixed.status = physical::Status::FIXED;
      node.attr(attrs::place).set(fixed);
    }
  }
  auto options = plain_options();
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/tie_hard_mask_seed";
  options.core = options.die = {0, 0, 55.2, 5.44};
  options.iterations = 0;
  options.bins = 4;
  auto seed = place(*graph, seed_library, options);
  seed.floorplan.blockages = {
      {false, {}, {{0, 0, 36800, 2720}}}
  };
  for (auto& port : seed.floorplan.terminals) {
    port.status = physical::Status::FIXED;
  }
  const auto path = std::string(std::getenv("TEST_TMPDIR")) + "/tie_hard_mask.def";
  physical::write_def(seed.floorplan, path);
  options.floorplan = path;
  options.output_dir += "_blocked";
  const auto placed = place(*graph, placed_library, options);
  const auto tech = physical::read_lef(options.lefs);
  EXPECT_NO_THROW(check_legality(tech, placed.floorplan));
  unsigned ties = 0;
  for (const auto& cell : placed.floorplan.components) {
    if (cell.macro == "sky130_fd_sc_hd__conb_1") {
      ++ties;
      EXPECT_TRUE(cell.place.y >= 2720 || cell.place.x >= 36800);
    }
  }
  EXPECT_GT(ties, 0);
}

TEST(Placement, FreshLegalizationTimingRanksPositiveSlackPaths) {
  hhds::GraphLibrary source, flat;
  auto graph = tie_graph(source, false);
  auto options = plain_options();
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/positive_legalization_slack";
  options.iterations = 0;
  options.snapshots = true;
  options.macro_timing_interval = 1;
  options.final_timing_start = 0;  // Short fixture: exercise in-loop timing.
  options.legalize_timing_strength = 20;
  options.legalize_timing_threshold = .5;
  unsigned calls = 0;
  options.fp_evaluate = [&](const Result& snapshot) {
    ++calls;
    if (calls == 1) {
      // The saved zero-GP frame must precede fresh E/F timing feedback, so
      // controls can replay exactly the coordinates that the legalizer sees.
      const auto path = options.output_dir + "/before_legalization.def";
      EXPECT_TRUE(std::filesystem::is_regular_file(path));
      if (std::filesystem::is_regular_file(path)) {
        const auto saved = physical::read_def(path);
        EXPECT_EQ(saved.components.size(), snapshot.floorplan.components.size());
        for (size_t i = 0; i < std::min(saved.components.size(), snapshot.floorplan.components.size()); ++i) {
          EXPECT_EQ(saved.components[i].name, snapshot.floorplan.components[i].name);
          EXPECT_EQ(saved.components[i].place.x, snapshot.floorplan.components[i].place.x);
          EXPECT_EQ(saved.components[i].place.y, snapshot.floorplan.components[i].place.y);
        }
      }
    }
    EXPECT_TRUE(snapshot.parasitics);
    EXPECT_FALSE(snapshot.pin_locations.empty());
    Timing_feedback timing;
    timing.pin("nand:B").slack = .1;
    timing.pin("inv:A").slack = .9;
    timing.pin("nand:clock").slack = -100;
    timing.pin("nand:clock").clock = true;
    timing.wns = .1;
    timing.tns = 0;
    return timing;
  };
  const auto result = place(*graph, flat, options);
  EXPECT_GE(calls, 3);  // Exact final-GP snapshot, post-legalization and post-detail.
  EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan));
  std::ifstream report(options.output_dir + "/legalize_priorities.tsv");
  ASSERT_TRUE(report);
  std::string header, name;
  std::getline(report, header);
  std::map<std::string, double> weights;
  double slack, criticality, weight, x, y;
  while (report >> name >> slack >> criticality >> weight >> x >> y) {
    weights[name] = weight;
  }
  EXPECT_EQ(weights.at("nand"), 21);
  EXPECT_EQ(weights.at("inv"), 1);
}
}  // namespace livehd::placement

namespace livehd::placement {
TEST(Placement, ConstantSourcesLegalizeAfterTheirFunctionalUsers) {
  namespace dp = DreamPlace::native;
  dp::Design d;
  d.layout = {0, 0, 8, 1, 1, 1};
  d.num_movable = 2;
  d.node_x = {2, 2};
  d.node_y = {0, 0};
  d.node_size_x = {2, 2};
  d.node_size_y = {1, 1};
  d.flat_net2pin_start = {0};
  d.build_maps();
  // The tie deliberately precedes its user in the node array, and no timing
  // weights are supplied. Function semantics still give the user first choice.
  d.node_legalize_last = {1, 0};
  dp::detail::legalize(d, 2, 2);
  EXPECT_TRUE(dp::is_legal(d));
  // Abacus can settle the cluster while retaining the spatial order chosen
  // when the user claimed the original competing site before the source.
  EXPECT_GT(d.node_x[1], d.node_x[0]);
  d.node_legalize_last = {1};
  EXPECT_THROW(d.validate(), std::invalid_argument);
}
}  // namespace livehd::placement

namespace livehd::placement {
TEST(Placement, RemovingFirstConstantUserKeepsOtherTieIdentities) {
  hhds::GraphLibrary source, flat;
  auto graph = tie_graph(source);
  auto options = tie_options("stable_removed_user", {
                                                        {"high_cell", {{"high", true}}}
  });
  options.cache_dir = options.output_dir + "/cache";
  const auto first = place(*graph, flat, options);
  const auto nand_source = [](const Result& placed) {
    for (const auto& net : placed.floorplan.nets) {
      if (net.connections.size() == 2 && net.connections[1].instance == "nand" && net.connections[1].pin == "B") {
        return net.connections[0].instance.str();
      }
    }
    return std::string{};
  };
  const auto before = nand_source(first);
  ASSERT_FALSE(before.empty());
  auto output = graph->get_output_pin("k");
  gu::drop_drivers(output);
  output.connect_driver(gu::create_get_mask(*graph, graph->get_input_pin("a"), 0).get_driver_pin(0));
  hhds::GraphLibrary edited;
  const auto result = place(*graph, edited, options);
  EXPECT_EQ(nand_source(result), before);
  EXPECT_EQ(result.floorplan.components.size(), 3);
}

TEST(Placement, DeferredLegalizationMetadataSurvivesFillerTimingCheckpoints) {
  namespace dp = DreamPlace::native;
  dp::Design d;
  d.layout = {0, 0, 20, 4, 1, 1};
  d.num_movable = 2;
  d.node_x = {2, 10};
  d.node_y = {0, 2};
  d.node_size_x = d.node_size_y = {1, 1};
  d.node_legalize_last = {1, 0};
  d.pin2node = {0, 1};
  d.pin_offset_x = d.pin_offset_y = {.5, .5};
  d.flat_net2pin = {0, 1};
  d.flat_net2pin_start = {0, 2};
  d.build_maps();
  dp::Options options;
  options.max_iterations = 2;
  options.bins_x = options.bins_y = 2;
  options.add_fillers = true;
  options.target_density = .5;
  options.detailed_place = false;
  options.checkpoint_interval = 1;
  unsigned calls = 0;
  options.checkpoint = [&](const dp::Design& snapshot, int) {
    ++calls;
    EXPECT_NO_THROW(snapshot.validate());
    EXPECT_EQ(snapshot.node_x.size(), 2);
    EXPECT_EQ(snapshot.node_legalize_last, (std::vector<uint8_t>{1, 0}));
    return dp::GpUpdate{};
  };
  const auto result = dp::place(d, options);
  EXPECT_GT(calls, 0);
  EXPECT_GT(result.filler_count, 0);
  EXPECT_TRUE(result.legal);
  EXPECT_EQ(d.node_legalize_last, (std::vector<uint8_t>{1, 0}));
}
}  // namespace livehd::placement

namespace livehd::placement {
TEST(Placement, UnplacedImportedPinsInitializeAndMoveInFpAndMacroStages) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "unplaced_io_stages";
  std::filesystem::create_directories(root);
  {
    std::ofstream lef(root / "macro.lef");
    lef << "VERSION 5.8 ;\nMACRO io_macro\n CLASS BLOCK ; SIZE 4 BY 4 ; SYMMETRY X Y ;\n";
    for (const auto* name : {"A", "B", "Y"}) {
      lef << " PIN " << name << "\n DIRECTION " << (std::string_view(name) == "Y" ? "OUTPUT" : "INPUT")
          << " ; USE SIGNAL ;\n PORT LAYER met1 ; RECT 0.1 0.1 0.2 0.2 ; END\n END " << name << '\n';
    }
    lef << "END io_macro\nEND LIBRARY\n";
  }
  hhds::GraphLibrary source, initial_library;
  auto graph = tie_graph(source, false);
  const auto macro = source.create_io("io_macro");
  macro->add_input("A", 0);
  macro->add_input("B", 1);
  macro->add_output("Y", 0);
  for (auto node : graph->body().nodes()) {
    if (node.get_name() == "nand") {
      node.set_subnode(macro);
    }
  }
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", (root / "macro.lef").string()};
  options.output_dir = (root / "initial").string();
  options.iterations = 0;
  options.bins = 8;
  options.utilization = .1;
  const auto baseline = place(*graph, initial_library, options);
  auto frame = baseline.floorplan;
  physical::Terminal fixed;
  for (auto& pin : frame.terminals) {
    if (pin.name == "y") {
      pin.status = physical::Status::FIXED;
      fixed = pin;
    } else {
      pin.status = physical::Status::PLACED;
      pin.shapes.clear();
    }
  }
  const auto positioned_def = root / "positioned.def";
  const auto unplaced_def = root / "unplaced.def";
  physical::write_def(frame, positioned_def.string());
  {
    std::ifstream input(positioned_def);
    std::ofstream output(unplaced_def);
    std::string line;
    bool pins = false;
    while (std::getline(input, line)) {
      if (line.starts_with("PINS ")) {
        pins = true;
      }
      if (line == "END PINS") {
        pins = false;
      }
      if (pins && line.starts_with("- ")) {
        if (const auto placement = line.find(" + PLACED "); placement != std::string::npos) {
          line.erase(placement);
          line += " ;";
        }
      }
      output << line << '\n';
    }
  }
  const auto imported = physical::read_def(unplaced_def.string());
  for (const auto& pin : imported.terminals) {
    if (pin.name != "y") {
      ASSERT_EQ(pin.status, physical::Status::UNPLACED);
      ASSERT_TRUE(pin.shapes.empty());
    }
  }
  options.floorplan = unplaced_def.string();
  {
    hhds::GraphLibrary refused;
    EXPECT_THROW(place(*graph, refused, options), std::runtime_error);
  }
  for (bool macro_stage : {false, true}) {
    auto run = options;
    run.output_dir = (root / (macro_stage ? "macro" : "fp")).string();
    run.fp_place = run.fp_pin_adjust = !macro_stage;
    run.fp_auto = false;
    run.macro_pin_adjust = macro_stage;
    run.iterations = run.fp_iterations = run.io_iterations = 2;
    run.fp_pin_interval = run.macro_pin_interval = 1;
    hhds::GraphLibrary placed_library;
    const auto result = place(*graph, placed_library, run);
    EXPECT_NO_THROW(check_legality(physical::read_lef(run.lefs), result.floorplan));
    EXPECT_EQ(result.floorplan.nets, baseline.floorplan.nets);
    for (const auto& pin : result.floorplan.terminals) {
      if (pin.name == "y") {
        EXPECT_EQ(pin.x, fixed.x);
        EXPECT_EQ(pin.y, fixed.y);
        EXPECT_EQ(pin.status, physical::Status::FIXED);
      } else {
        EXPECT_EQ(pin.status, physical::Status::PLACED);
        EXPECT_FALSE(pin.shapes.empty());
        EXPECT_TRUE(pin.x == result.floorplan.die.xl || pin.x == result.floorplan.die.xh || pin.y == result.floorplan.die.yl
                    || pin.y == result.floorplan.die.yh);
      }
    }
    std::ifstream trace(run.output_dir + (macro_stage ? "/macro_pins.jsonl" : "/fp_pins.jsonl"));
    ASSERT_TRUE(trace);
    std::string line;
    unsigned updates = 0;
    while (std::getline(trace, line)) {
      rapidjson::Document sample;
      sample.Parse(line.c_str());
      ASSERT_FALSE(sample.HasParseError());
      if (sample["moved"].GetUint()) {
        ++updates;
      }
    }
    EXPECT_GT(updates, 0);
  }
}
}  // namespace livehd::placement

namespace livehd::placement {
namespace {
// A fixed inverter drives both inputs of a macro whose pins ask for one phase of the met2 tracks and one of the met1 tracks.
struct Track_ram {
  std::filesystem::path dir;
  hhds::GraphLibrary source;
  std::shared_ptr<hhds::Graph> graph;
  physical::Floorplan fp;
  Options options = plain_options();

  explicit Track_ram(const std::string& test, const std::string& instance = "ram") : dir(std::filesystem::path(std::getenv("TEST_TMPDIR")) / test) {
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "ram.lef") << R"(VERSION 5.8 ;
MACRO track_ram
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE 4 BY 5.1 ; SYMMETRY X Y ;
 PIN A
 DIRECTION INPUT ; USE SIGNAL ;
 PORT LAYER met2 ; RECT 0.16 0.1 0.30 0.5 ; END
 END A
 PIN B
 DIRECTION INPUT ; USE SIGNAL ;
 PORT LAYER met2 ; RECT 0.62 0.1 0.76 0.5 ; END
 END B
 PIN Y
 DIRECTION OUTPUT ; USE SIGNAL ;
 PORT LAYER met1 ; RECT 3.0 0.10 3.5 0.24 ; END
 END Y
END track_ram
END LIBRARY
)";
    auto io = source.create_io("macro_track_actual");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    graph = io->create_graph();
    auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
    inv->add_input("A", 0);
    inv->add_output("Y", 0);
    auto fixed = gu::create_typed_node(*graph, Ntype_op::Sub);
    fixed.set_subnode(inv);
    fixed.set_name("fixed");
    fixed.create_sink_pin("A").connect_driver(graph->get_input_pin("a"));
    auto signal = fixed.create_driver_pin("Y");
    gu::set_bits(signal, 1);
    Ann_place anchor(0, 0, 1380, 2720);
    anchor.status = Ann_place::Status::FIXED;
    anchor.orientation = Ann_place::Orientation::FN;
    fixed.attr(attrs::place).set(anchor);
    auto ram = source.create_io("track_ram");
    ram->add_input("A", 0);
    ram->add_input("B", 1);
    ram->add_output("Y", 0);
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(ram);
    node.set_name(instance);
    node.create_sink_pin("A").connect_driver(signal);
    node.create_sink_pin("B").connect_driver(signal);
    auto output = node.create_driver_pin("Y");
    gu::set_bits(output, 1);
    graph->get_output_pin("y").connect_driver(output);
    fp.design = "macro_track_actual";
    fp.dbu = 1000;
    fp.die = {0, 0, 46000, 81600};
    for (int row = 0; row < 30; ++row) {
      fp.rows.push_back({"r" + std::to_string(row), "unithd", 0, row * 2720, 100, 460, row % 2 ? physical::Orientation::FS : physical::Orientation::N});
    }
    fp.tracks = {
        {"X", "met2",  90, 100, 460},
        {"Y", "met1", 120, 240, 340}
    };
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", (dir / "ram.lef").string()};
    options.floorplan = (dir / "frame.def").string();
    options.output_dir = (dir / "out").string();
    options.iterations = 0;
    options.bins = 8;
  }
  Result run() {
    physical::write_def(fp, options.floorplan);
    libraries.push_back(std::make_unique<hhds::GraphLibrary>());
    return place(*graph, *libraries.back(), options);
  }
  static physical::Component ram(const Result& placed) {
    const auto found = std::ranges::find(placed.floorplan.components, "track_ram", &physical::Component::macro);
    EXPECT_NE(found, placed.floorplan.components.end());
    return found == placed.floorplan.components.end() ? physical::Component{} : *found;
  }

private:
  std::vector<std::unique_ptr<hhds::GraphLibrary>> libraries;
};
}  // namespace
TEST(Placement, ActualMacroPlacementKeepsPinTrackPhaseAndWarmFrame) {
  Track_ram design("macro_track_actual");
  design.options.cache_dir = (design.dir / "cache").string();
  const auto first = design.run();
  EXPECT_NO_THROW(check_legality(physical::read_lef(design.options.lefs), first.floorplan));
  const auto macro = design.ram(first);
  EXPECT_EQ((macro.place.x + 230 - 90) % 460, 0);
  EXPECT_EQ((macro.place.y + 170 - 120) % 340, 0);
  EXPECT_EQ(macro.place.x % 5, 0);
  EXPECT_EQ(macro.place.y % 5, 0);
  EXPECT_EQ(first.pin_locations.at("ram:A").first, macro.place.x + 230);
  const auto warm = design.run();
  EXPECT_EQ(first.floorplan.components, warm.floorplan.components);
}
// macro.fixed_access=any keeps a macro where the given floorplan fixed it. A pose that this flow saved has to meet the tracks.
TEST(Placement, OnlyAMacroThatTheFloorplanFixesMayMissTheTracks) {
  const Macro_pose beside{"ram", "track_ram", "N", 9.2, 13.6};
  for (const bool handoff : {false, true}) {
    Track_ram design(handoff ? "macro_off_tracks_handoff" : "macro_off_tracks");
    design.options.route_handoff = handoff;
    design.options.fixed_macro_off_track = true;
    design.options.fixed_macro_poses = std::make_shared<const std::vector<Macro_pose>>(1, beside);
    EXPECT_THROW(design.run(), std::runtime_error);

    Ann_place place(9200, 13600, 4000, 5100);
    place.status = Ann_place::Status::FIXED;
    design.fp.components.push_back({"ram", "track_ram", place});
    for (const bool saved : {true, false}) {
      if (!saved) {
        design.options.fixed_macro_poses.reset();
      }
      diag::sink().clear();  // it keeps one of two equal messages
      const auto placed = design.run();
      EXPECT_EQ(design.ram(placed).place.x, 9200);
      EXPECT_EQ(design.ram(placed).place.y, 13600);
      const auto warned = std::ranges::count(diag::sink().records(), "macro-pin-off-tracks", &diag::Diagnostic::code);
      EXPECT_EQ(warned, 1) << handoff << saved;  // whatever the router behind it
    }
    design.options.fixed_macro_off_track = false;
    EXPECT_THROW(design.run(), std::runtime_error);
  }
}
// The nets of a floorplan name a macro as its COMPONENTS section does, also where the netlist separates the name differently.
TEST(Placement, ImportedNetsFollowTheBindingOfTheirMacro) {
  Track_ram design("macro_net_binding", "bank_0_ram");
  Ann_place place(9520, 13890, 4000, 5100);  // on the tracks
  place.status = Ann_place::Status::FIXED;
  design.fp.components.push_back({"bank[0].ram", "track_ram", place});
  design.fp.nets = {
      {   "a",                               {{"PIN", "a"}, {"fixed", "A"}}},
      {"n[1]", {{"fixed", "Y"}, {"bank[0].ram", "A"}, {"bank[0].ram", "B"}}},
      {   "y",                         {{"bank[0].ram", "Y"}, {"PIN", "y"}}}
  };
  design.options.unresolved_def_nets = std::make_shared<const std::vector<physical::Net>>();
  const auto placed = design.run();
  EXPECT_EQ(design.ram(placed).place.x, 9520);
  std::set<std::string> names;
  for (const auto& net : placed.floorplan.nets) {
    names.insert(net.name.str());
  }
  EXPECT_EQ(names, (std::set<std::string>{"a", "n[1]", "y"}));  // the names of the file come back with the result
}
TEST(Placement, LegalityClipsFixedMacroHalosAtCoreBoundary) {
  auto tech = physical::read_lef({"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"});
  auto macro = tech.macros.at("sky130_fd_sc_hd__inv_1");
  macro.klass = "BLOCK";
  tech.macros.emplace("boundary_macro", macro);
  const int64_t sw = 460, rh = 2720, width = 20 * sw, height = 4 * rh;
  physical::Floorplan fp;
  for (int row = 0; row < 4; ++row) {
    fp.rows.push_back({"r" + std::to_string(row), "unithd", 0, row * rh, 20, sw, Ann_place::Orientation::N});
  }
  Ann_place body(0, 0, 4 * sw, rh);
  body.status = Ann_place::Status::FIXED;
  fp.components.push_back({"macro", "boundary_macro", body});
  for (auto status : {Ann_place::Status::FIXED, Ann_place::Status::LOCKED}) {
    for (auto x : {int64_t{0}, width - body.width}) {
      for (auto y : {int64_t{0}, height - body.height}) {
        fp.components[0].place = body;
        fp.components[0].place.status = status;
        fp.components[0].place.x = x;
        fp.components[0].place.y = y;
        EXPECT_NO_THROW(check_legality(tech, fp, .46, 2.72));
      }
    }
  }
  fp.components[0].place = body;
  Ann_place cell(body.width, 0, 3 * sw, rh);
  cell.status = Ann_place::Status::PLACED;
  fp.components.push_back({"cell", "sky130_fd_sc_hd__inv_1", cell});
  EXPECT_NO_THROW(check_legality(tech, fp));
  EXPECT_THROW(check_legality(tech, fp, .46, 2.72), std::runtime_error);
  fp.components[1].place.x += sw;  // clear the interior halo exactly
  EXPECT_NO_THROW(check_legality(tech, fp, .46, 2.72));
  fp.components[0].place.x = -1;  // clipping must not hide an invalid physical body
  EXPECT_THROW(check_legality(tech, fp, .46, 2.72), std::runtime_error);
  fp.components[0].place = body;
  fp.components[0].place.status = Ann_place::Status::PLACED;
  EXPECT_THROW(check_legality(tech, fp, .46, 2.72), std::runtime_error);
}
}  // namespace livehd::placement

namespace livehd::placement {
TEST(Placement, CellHaloSeparatesFinalClearanceFromMacroSpacingAndCache) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "cell_halo";
  std::filesystem::create_directories(dir);
  std::ofstream(dir / "macro.lef") << R"(VERSION 5.8 ;
MACRO halo_macro
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ;
 PIN A
 DIRECTION INPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END A
 PIN Y
 DIRECTION OUTPUT ; PORT LAYER li1 ; RECT 0.1 0.1 1.2 2.6 ; END
 END Y
END halo_macro
END LIBRARY
)";
  hhds::GraphLibrary source;
  auto io = source.create_io("cell_halo");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto macro = source.create_io("halo_macro"), inv = source.create_io("sky130_fd_sc_hd__inv_1");
  for (const auto& master : {macro, inv}) {
    master->add_input("A", 0);
    master->add_output("Y", 0);
  }
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  physical::Floorplan frame;
  frame.design = "cell_halo";
  frame.dbu = 1000;
  frame.die = {0, 0, 27600, 27200};
  for (int row = 0; row < 10; ++row) {
    frame.rows.push_back({"r" + std::to_string(row), "unithd", 0, row * 2720, 60, 460, row % 2 ? physical::Orientation::FS : physical::Orientation::N});
  }
  for (int i = 0; i < 3; ++i) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(i == 1 ? inv : macro);
    const auto name = i == 1 ? std::string("dirty") : "macro" + std::to_string(i);
    n.set_name(name);
    n.create_sink_pin("A").connect_driver(signal);
    signal = n.create_driver_pin("Y");
    gu::set_bits(signal, 1);
    Ann_place p(i == 0 ? 4600 : i == 1 ? 6440 : 13800, 5440, 1380, 2720);
    p.status = i == 1 ? Ann_place::Status::PLACED : Ann_place::Status::FIXED;
    n.attr(attrs::place).set(p);
    if (i != 1) {
      frame.components.push_back({name, "halo_macro", p});
    }
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", (dir / "macro.lef").string()};
  options.halo_x = options.halo_y = 2.72;
  options.previous = std::make_shared<physical::Floorplan>(frame);
  options.changed_cells = {"dirty"};
  options.legalize_cells = true;
  options.iterations = 0;
  options.bins = 8;
  options.output_dir = (dir / "inherited").string();
  hhds::GraphLibrary inherited_library;
  const auto inherited = place(*graph, inherited_library, options);
  rapidjson::Document inherited_qor;
  inherited_qor.Parse(inherited.qor.c_str());
  EXPECT_NEAR(inherited_qor["macro_reserved_area_um2"].GetDouble(), 2 * (1.38 + 2 * 2.76) * (2.72 + 2 * 2.72), 1e-8);
  // A neighboring worker occupies the bottom left corner, including
  // a strip of the first macro's halo. Count that strip only once.
  auto local_frame = std::make_shared<physical::Floorplan>(frame);
  local_frame->blockages.push_back({false, {}, {{0, 0, 2300, 5440}}});
  auto local_options = options;
  local_options.previous = local_frame;
  local_options.legroute_options.exclusions_block_routing = true;
  local_options.output_dir = (dir / "local").string();
  hhds::GraphLibrary local_library;
  const auto local = place(*graph, local_library, local_options);
  rapidjson::Document local_qor;
  local_qor.Parse(local.qor.c_str());
  const double local_core = 27.6 * 27.2 - 2.3 * 5.44;
  const double local_reserved = inherited_qor["macro_reserved_area_um2"].GetDouble() - 0.46 * 2.72;
  EXPECT_NEAR(local_qor["core_area_um2"].GetDouble(), local_core, 1e-8);
  EXPECT_NEAR(local_qor["macro_reserved_area_um2"].GetDouble(), local_reserved, 1e-8);
  EXPECT_NEAR(local_qor["cell_available_area_um2"].GetDouble(), local_core - local_reserved, 1e-8);
  EXPECT_NEAR(local_qor["cell_density"].GetDouble(), local_qor["cell_area_um2"].GetDouble() / (local_core - local_reserved), 1e-8);
  EXPECT_FALSE(inherited_qor.HasMember("cell_halo"));
  EXPECT_FALSE(inherited_qor.HasMember("macro_halo"));
  const auto inherited_context = final_cell_options(options);
  EXPECT_EQ(inherited_context.cell_stage, options.cell_stage);
  EXPECT_EQ(inherited_context.fp_place, options.fp_place);
  EXPECT_EQ(inherited_context.final_cells, options.final_cells);
  EXPECT_EQ(inherited_context.macro_mode, options.macro_mode);
  options.cell_halo = std::pair{2.72, 2.72};
  options = final_cell_options(options);
  options.output_dir = (dir / "equal").string();
  hhds::GraphLibrary equal_library;
  const auto equal = place(*graph, equal_library, options);
  EXPECT_EQ(inherited.floorplan.components, equal.floorplan.components);
  EXPECT_EQ(inherited.floorplan.terminals, equal.floorplan.terminals);
  options.cell_halo = std::pair{0., 0.};
  options.output_dir = (dir / "zero").string();
  hhds::GraphLibrary zero_library;
  const auto zero = place(*graph, zero_library, options);
  const auto dirty = std::find_if(zero.floorplan.components.begin(), zero.floorplan.components.end(), [](const auto& c) { return c.name == "dirty"; });
  ASSERT_NE(dirty, zero.floorplan.components.end());
  EXPECT_EQ(dirty->place.x, 6440);
  EXPECT_EQ(dirty->place.y, 5440);
  const auto technology = physical::read_lef(options.lefs);
  EXPECT_NO_THROW(check_legality(technology, zero.floorplan, options));
  auto requested_cell_options = options;
  requested_cell_options.cell_stage = false;
  EXPECT_NO_THROW(check_placed_legality(zero, requested_cell_options));
  EXPECT_THROW(check_legality(technology, zero.floorplan, requested_cell_options), std::runtime_error);
  EXPECT_THROW(check_legality(technology, zero.floorplan, 2.72, 2.72), std::runtime_error);
  for (const auto& c : zero.floorplan.components) {
    if (c.macro == "halo_macro") {
      const auto old = std::find_if(frame.components.begin(), frame.components.end(), [&](const auto& x) { return x.name == c.name; });
      ASSERT_NE(old, frame.components.end());
      EXPECT_EQ(c.place, old->place);
    }
  }
  rapidjson::Document qor;
  qor.Parse(zero.qor.c_str());
  EXPECT_TRUE(qor["cell_halo"]["active"].GetBool());
  EXPECT_EQ(qor["halo"]["x_um"].GetDouble(), 0);
  EXPECT_EQ(qor["macro_halo"]["x_dbu"].GetInt64(), 2760);
  EXPECT_NEAR(qor["macro_reserved_area_um2"].GetDouble(), 2 * 1.38 * 2.72, 1e-8);
  EXPECT_LT(qor["cell_density"].GetDouble(), inherited_qor["cell_density"].GetDouble());
  // A smaller cell exclusion cannot permit macros to violate their requested spacing.
  auto bad = zero.floorplan;
  bad.components.clear();
  bad.components = frame.components;
  bad.components[1].place.x = 9200;
  EXPECT_NO_THROW(check_legality(technology, bad));
  EXPECT_THROW(check_legality(technology, bad, options), std::runtime_error);
  auto bad_repair = zero;
  bad_repair.floorplan = bad;
  EXPECT_THROW(repair_buffers(std::move(bad_repair), options, [](const Result&) { return Timing_feedback{}; }), std::runtime_error);
  options.previous = std::make_shared<physical::Floorplan>(bad);
  hhds::GraphLibrary bad_library;
  EXPECT_THROW(place(*graph, bad_library, options), std::runtime_error);
  options.previous.reset();
  options.floorplan = (dir / "frame.def").string();
  physical::write_def(frame, options.floorplan);
  options.legalize_cells = false;
  options.cache_dir = (dir / "cache").string();
  options.output_dir = (dir / "cached").string();
  hhds::GraphLibrary cold_library, warm_library, changed_library;
  const auto cold = place(*graph, cold_library, options);
  const auto warm = place(*graph, warm_library, options);
  EXPECT_EQ(cold.floorplan.components, warm.floorplan.components);
  rapidjson::Document warm_qor;
  warm_qor.Parse(warm.qor.c_str());
  EXPECT_TRUE(warm_qor["incremental"]["hit"].GetBool());
  options.cell_halo = std::pair{.46, 0.};
  const auto changed = place(*graph, changed_library, options);
  rapidjson::Document changed_qor;
  changed_qor.Parse(changed.qor.c_str());
  EXPECT_FALSE(changed_qor["incremental"]["hit"].GetBool());
  // Explicit context is required for mixed one-pass/previous macro ambiguity.
  options.cell_stage = false;
  options.final_cells = false;
  hhds::GraphLibrary ambiguous_library;
  EXPECT_THROW(place(*graph, ambiguous_library, options), std::invalid_argument);
  options.final_cells = true;
  options.cache_dir.clear();
  options.output_dir = (dir / "staged").string();
  hhds::GraphLibrary staged_library;
  const auto staged = place(*graph, staged_library, options);
  rapidjson::Document staged_qor;
  staged_qor.Parse(staged.qor.c_str());
  EXPECT_TRUE(staged_qor["cell_halo"]["active"].GetBool());
  EXPECT_FALSE(std::filesystem::exists(options.output_dir + "/fp_place.json"));
  std::ifstream macro_report(options.output_dir + "/macro/qor.json");
  rapidjson::Document macro_qor;
  const std::string macro_text{std::istreambuf_iterator<char>(macro_report), {}};
  macro_qor.Parse(macro_text.c_str());
  ASSERT_FALSE(macro_qor.HasParseError());
  EXPECT_FALSE(macro_qor["cell_halo"]["active"].GetBool());
  EXPECT_EQ(macro_qor["halo"]["x_um"].GetDouble(), 2.72);
  options.full = false;
  hhds::GraphLibrary gp_only_library;
  EXPECT_THROW(place(*graph, gp_only_library, options), std::invalid_argument);
  options.full = true;
  for (const auto& pair : {
           std::pair{          3.,                                      0.},
           std::pair{          0.,                                      3.},
           std::pair{         -1.,                                      0.},
           std::pair{          0., std::numeric_limits<double>::infinity()},
           std::pair{std::nan(""),                                      0.}
  }) {
    options.cell_halo = pair;
    hhds::GraphLibrary invalid_library;
    EXPECT_THROW(place(*graph, invalid_library, options), std::invalid_argument);
  }
}
}  // namespace livehd::placement

namespace livehd::placement {
TEST(Placement, UnsetCellHaloPreservesStatefulCallbackAcrossCalls) {
  // A callback can own mutable state without capturing an external reference.
  // Default single-pass placement must invoke that exact stored callable.
  struct Observer {
    unsigned calls = 0;
    bool operator()(Placement_stage stage, const Result& result) {
      EXPECT_EQ(stage, Placement_stage::final);
      EXPECT_FALSE(result.floorplan.components.empty());
      const auto stored = result.graph->get_input_node().attr(attrs::placement_rc);
      EXPECT_TRUE(stored.has());
      if (stored.has()) {
        const auto rc = physical::deserialize_parasitics_exact(stored.get());
        EXPECT_EQ(rc.identity, result.parasitics->identity);
        EXPECT_EQ(rc.cells, result.parasitics->cells);
        EXPECT_EQ(rc.terminals, result.parasitics->terminals);
        EXPECT_EQ(rc.nets, result.parasitics->nets);
        EXPECT_EQ(rc.timing_cuts, result.parasitics->timing_cuts);
      }
      ++calls;
      return false;
    }
  };
  hhds::GraphLibrary source, first_library, second_library;
  auto io = source.create_io("callback_identity");
  io->add_input("a", 0);
  io->add_output("y", 0);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto master = source.create_io("sky130_fd_sc_hd__inv_1");
  master->add_input("A", 0);
  master->add_output("Y", 0);
  auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
  node.set_name("inv");
  node.set_subnode(master);
  auto input = graph->get_input_pin("a");
  gu::set_bits(input, 1);
  node.create_sink_pin("A").connect_driver(input);
  auto output = node.create_driver_pin("Y");
  gu::set_bits(output, 1);
  graph->get_output_pin("y").connect_driver(output);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/callback_identity";
  options.iterations = 0;
  options.bins = 8;
  options.after_stage = Observer{};
  ASSERT_FALSE(options.cell_halo);
  ASSERT_NE(options.after_stage.target<Observer>(), nullptr);
  const auto first = place(*graph, first_library, options);
  EXPECT_EQ(options.after_stage.target<Observer>()->calls, 1);
  options.output_dir += "_second";
  const auto second = place(*graph, second_library, options);
  EXPECT_EQ(options.after_stage.target<Observer>()->calls, 2);
  options.halo_x = options.halo_y = -1;
  hhds::GraphLibrary automatic_library;
  EXPECT_NO_THROW(place(*graph, automatic_library, options));
  EXPECT_EQ(options.after_stage.target<Observer>()->calls, 3);
  EXPECT_EQ(first.floorplan.components, second.floorplan.components);
  options.timing_seed = true;
  options.output_dir += "_seed";
  hhds::GraphLibrary seed_library;
  const auto seed = place(*graph, seed_library, options);
  ASSERT_NE(seed.parasitics, nullptr);
  EXPECT_FALSE(seed.graph->get_input_node().attr(attrs::placement_rc).has());
  EXPECT_EQ(options.after_stage.target<Observer>()->calls, 3);
  options.timing_seed = false;
  options.persist_parasitics = false;
  options.output_dir += "_transient";
  unsigned transient_calls = 0;
  options.after_stage = [&](Placement_stage, const Result& result) {
    ++transient_calls;
    EXPECT_NE(result.parasitics, nullptr);
    EXPECT_FALSE(result.graph->get_input_node().attr(attrs::placement_rc).has());
    return false;
  };
  hhds::GraphLibrary transient_library;
  const auto transient = place(*first.graph, transient_library, options);
  EXPECT_EQ(transient_calls, 1);
  EXPECT_FALSE(transient.graph->get_input_node().attr(attrs::placement_rc).has());
  EXPECT_TRUE(first.graph->get_input_node().attr(attrs::placement_rc).has());
  options.persist_parasitics = true;
  options.output_dir += "_persisted";
  options.after_stage = Observer{};
  hhds::GraphLibrary persisted_library;
  const auto persisted = place(*transient.graph, persisted_library, options);
  EXPECT_EQ(options.after_stage.target<Observer>()->calls, 1);
  EXPECT_TRUE(persisted.graph->get_input_node().attr(attrs::placement_rc).has());
  EXPECT_FALSE(transient.graph->get_input_node().attr(attrs::placement_rc).has());

  // A geometric placement may have LEF geometry but no characterized wire RC.
  const auto no_rc_lef = std::string(std::getenv("TEST_TMPDIR")) + "/no_wire_rc.tlef";
  {
    std::ifstream in("inou/lefdef/tests/data/sky130hd.tlef");
    std::ofstream out(no_rc_lef);
    std::string line;
    while (std::getline(in, line)) {
      if (line.find("RESISTANCE RPERSQ") == std::string::npos && line.find("CAPACITANCE CPERSQDIST") == std::string::npos) {
        out << line << '\n';
      }
    }
  }
  options.lefs = {no_rc_lef, "inou/lefdef/tests/data/sky130hd.lef"};
  options.technology_cache.reset();
  options.output_dir += "_no_rc";
  options.after_stage = {};
  options.resistance_ohm_um = options.capacitance_ff_um = -1;
  hhds::GraphLibrary missing_rc_library;
  EXPECT_THROW(place(*graph, missing_rc_library, options), std::runtime_error);
  options.allow_missing_wire_rc = true;
  hhds::GraphLibrary geometric_library;
  const auto geometric = place(*first.graph, geometric_library, options);
  EXPECT_EQ(geometric.parasitics, nullptr);
  EXPECT_FALSE(geometric.graph->get_input_node().attr(attrs::placement_rc).has());
  EXPECT_NE(geometric.qor.find("\"timing_model\":\"none\""), std::string::npos);
}
}  // namespace livehd::placement

TEST(Placement, RoutePoliciesResolveStagesAndRejectInconsistentLevels) {
  livehd::placement::Options options;
  options.route_model = "auto";
  options.macro_route.model = "rudy";
  options.final_route.policy.switch_overflow = .02;
  options.final_route.policy.target_overflow = .005;
  const auto macro = livehd::placement::resolve_route_policy(options, options.macro_route);
  const auto final = livehd::placement::resolve_route_policy(options, options.final_route);
  EXPECT_EQ(macro.model, DreamPlace::native::RouteModel::rudy);
  EXPECT_EQ(final.model, DreamPlace::native::RouteModel::automatic);
  EXPECT_DOUBLE_EQ(final.switch_overflow, .02);
  EXPECT_DOUBLE_EQ(final.target_overflow, .005);
  options.final_route.policy.target_overflow = .03;
  EXPECT_THROW(livehd::placement::resolve_route_policy(options, options.final_route), std::invalid_argument);
  options.final_route.policy.target_overflow = std::numeric_limits<double>::infinity();
  EXPECT_THROW(livehd::placement::resolve_route_policy(options, options.final_route), std::invalid_argument);
  options.final_route.policy.target_overflow = 0;
  options.final_route.model = "off";
  EXPECT_EQ(livehd::placement::resolve_route_policy(options, options.final_route).model, DreamPlace::native::RouteModel::off);
  options.final_route.model = "unknown";
  EXPECT_THROW(livehd::placement::resolve_route_policy(options, options.final_route), std::invalid_argument);
}

namespace livehd::placement {
TEST(Placement, RouteGridUsesFreshTimingAndSamePhysicalSnapshotWithSatOffOrOn) {
  std::string baseline;
  for (bool sat : {false, true}) {
    hhds::GraphLibrary source, flat;
    auto graph = tie_graph(source, false);
    auto options = plain_options();
    options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
    options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + (sat ? "/route_grid_on" : "/route_grid_off");
    options.iterations = 0;
    options.bins = 4;
    options.snapshots = true;
    options.routability = true;
    options.route_model = "rsmt";
    options.macro_timing_interval = 1;
    options.final_timing_start = 0;  // Short fixture: exercise in-loop timing.
    options.satlegalize = sat;
    options.satlegalize_options.route_grid = true;
    options.satlegalize_options.max_cells = 65536;
    options.satlegalize_options.max_windows = 1;
    options.satlegalize_options.max_pairs = 4;
    unsigned calls = 0;
    options.fp_evaluate = [&](const Result&) {
      ++calls;
      if (calls == 1) {
        EXPECT_FALSE(std::filesystem::exists(options.output_dir + "/sat_route_grid.json"));
      }
      Timing_feedback timing;
      timing.pin("nand:B").slack = .1;
      timing.pin("inv:A").slack = .9;
      timing.wns = .1;
      timing.tns = 0;
      timing.hold_wns = .2;
      return timing;
    };
    const auto result = place(*graph, flat, options);
    EXPECT_GE(calls, 3);
    EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan));
    std::ifstream file(options.output_dir + "/sat_route_grid.json");
    ASSERT_TRUE(file);
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    rapidjson::Document document;
    document.Parse(text.c_str());
    ASSERT_FALSE(document.HasParseError());
    EXPECT_STREQ(document["model"].GetString(), "rsmt");
    EXPECT_EQ(document["bins_x"].GetInt(), 4);
    EXPECT_EQ(document["bins_y"].GetInt(), 4);
    EXPECT_EQ(document["horizontal"].Size(), 16);
    EXPECT_EQ(document["vertical"].Size(), 16);
    EXPECT_EQ(document["pin_utilization"].Size(), 16);
    EXPECT_EQ(document["geometry_topology_fnv1a64"].GetStringLength(), 16);
    EXPECT_EQ(document["net_weights_fnv1a64"].GetStringLength(), 16);
    if (sat) {
      EXPECT_EQ(text, baseline);
    } else {
      baseline = text;
    }
  }
}
// A user DEF may import a FIXED CORE cell already flipped on an FS row. Its
// native pin offsets are built in FS, so installing the unchanged SAT frame
// (which re-applies every cell orientation) must not flip them a second time:
// with nothing accepted, detailed placement must see exactly the SAT-off pins.
TEST(Placement, SatInstallKeepsImportedFlippedCorePins) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "fs_import";
  std::filesystem::create_directories(root);
  const std::vector<std::string> lefs{"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  const auto tech = physical::read_lef(lefs);
  hhds::GraphLibrary source;
  auto io = source.create_io("fs_import");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (const char* name : {"fixed", "m0", "m1", "m2"}) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(inv);
    node.set_name(name);
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin("Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  const int64_t sw = 460, rh = 2720;
  physical::Floorplan fp;
  fp.design = "fs_import";
  fp.dbu = tech.dbu;
  fp.die = {0, 0, 20 * sw, 4 * rh};
  for (int row = 0; row < 4; ++row) {
    const auto orientation = row % 2 ? Ann_place::Orientation::FS : Ann_place::Orientation::N;
    fp.rows.push_back({"row" + std::to_string(row), "unithd", 0, row * rh, 20, sw, orientation});
  }
  Ann_place fixed(2 * sw, 3 * rh, 3 * sw, rh);
  fixed.status = Ann_place::Status::FIXED;
  fixed.orientation = Ann_place::Orientation::FS;
  fp.components.push_back({"fixed", "sky130_fd_sc_hd__inv_1", fixed});
  fp.terminals.push_back({"a", "a", "INPUT", 0, 3 * rh + rh / 2, Ann_place::Orientation::N, Ann_place::Status::FIXED, {}});
  fp.terminals.push_back({"y", "y", "OUTPUT", 20 * sw, rh / 2, Ann_place::Orientation::N, Ann_place::Status::FIXED, {}});
  physical::write_def(fp, (root / "input.def").string());
  const auto& master = tech.macros.at("sky130_fd_sc_hd__inv_1");
  const auto lef_pin = [&](const std::string& pin) {
    const auto [x, y] = physical::oriented_center(master, master.pins.at(pin).shapes.front().rect, Ann_place::Orientation::FS);
    return std::pair{fixed.x + x * tech.dbu, fixed.y + y * tech.dbu};
  };
  std::vector<double> kernels[2];
  std::vector<physical::Component> components[2];
  for (bool sat : {false, true}) {
    auto options = plain_options();
    options.lefs = lefs;
    options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
    options.floorplan = (root / "input.def").string();
    options.output_dir = (root / (sat ? "sat" : "plain")).string();
    options.iterations = 20;
    options.bins = 4;
    options.macro_timing_interval = 1;
    options.final_timing_start = 0;
    options.satlegalize = sat;
    options.region_sat = sat;  // the dedicated SAT call (an ordinary pending call never runs the SAT pass)
    options.fp_evaluate = [&](const Result& r) {
      for (const char* pin : {"A", "Y"}) {
        if (const auto found = r.pin_locations.find(std::string("fixed:") + pin); found != r.pin_locations.end()) {
          EXPECT_NEAR(found->second.first, lef_pin(pin).first, 1e-6) << pin;
          EXPECT_NEAR(found->second.second, lef_pin(pin).second, 1e-6) << pin;
        }
      }
      Timing_feedback timing;
      timing.wns = timing.tns = 0;
      return timing;
    };
    hhds::GraphLibrary placed;
    const auto result = place(*graph, placed, options);
    EXPECT_NO_THROW(check_legality(tech, result.floorplan));
    components[sat] = result.floorplan.components;
    const auto read = [&](const char* name) {
      std::ifstream file(options.output_dir + "/" + name);
      const std::string text{std::istreambuf_iterator<char>(file), {}};
      rapidjson::Document json;
      json.Parse(text.c_str());
      EXPECT_FALSE(json.HasParseError()) << name;
      return json;
    };
    if (sat) {
      EXPECT_EQ(read("satlegalize.json")["accepted"].GetUint(), 0u);
    }
    const auto history = read("gp_history.json");
    ASSERT_FALSE(history["detailed_kernels"].Empty());
    for (const auto& kernel : history["detailed_kernels"].GetArray()) {
      kernels[sat].push_back(kernel["weighted_hpwl_before"].GetDouble());
      kernels[sat].push_back(kernel["weighted_hpwl_after"].GetDouble());
    }
  }
  EXPECT_EQ(kernels[1], kernels[0]);
  EXPECT_EQ(components[1], components[0]);
  const auto imported = std::find_if(components[1].begin(), components[1].end(), [](const auto& c) { return c.name == "fixed"; });
  ASSERT_NE(imported, components[1].end());
  EXPECT_EQ(imported->place.orientation, Ann_place::Orientation::FS);
  EXPECT_EQ(imported->place.status, Ann_place::Status::FIXED);
}
TEST(Placement, RelativeFillerChargeScalesInPreliminaryAndFinalGp) {
  hhds::GraphLibrary source;
  const auto graph = tie_graph(source, false);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.fp_place = options.fp_pin_adjust = true;
  options.io_iterations = 2;
  options.fp_pin_interval = 1;
  options.fp_iterations = options.iterations = 2;
  options.bins = 4;
  options.density = .5;
  std::array<double, 2> previous_area{};
  for (int scale : {1, 2}) {
    hhds::GraphLibrary placed;
    options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/relative_fp_fillers_" + std::to_string(scale);
    options.core = {0, 0, scale * 55.2, 54.4};
    options.die = options.core;
    const auto result = place(*graph, placed, options);
    EXPECT_NO_THROW(check_legality(physical::read_lef(options.lefs), result.floorplan));
    const auto read = [&](const char* name) {
      std::ifstream file(options.output_dir + "/" + name);
      const std::string text((std::istreambuf_iterator<char>(file)), {});
      rapidjson::Document json;
      json.Parse(text.c_str());
      return json;
    };
    auto fp = read("fp_place.json"), gp = read("gp_history.json"), budget = read("virtual_filler_budget.json");
    ASSERT_FALSE(fp.HasParseError());
    ASSERT_FALSE(gp.HasParseError());
    ASSERT_FALSE(budget.HasParseError());
    EXPECT_DOUBLE_EQ(budget["fraction"].GetDouble(), 1);
    EXPECT_DOUBLE_EQ(budget["requested_charge_area_um2"].GetDouble(), budget["available_charge_area_um2"].GetDouble());
    EXPECT_GT(fp["fp_virtual_filler_count"].GetInt(), 0);
    EXPECT_GT(gp["virtual_filler_count"].GetInt(), 0);
    const std::array<double, 2> areas{fp["fp_virtual_filler_area_um2"].GetDouble(), gp["virtual_filler_area_um2"].GetDouble()};
    for (size_t stage = 0; stage < areas.size(); ++stage) {
      EXPECT_GT(areas[stage], previous_area[stage]);
    }
    previous_area = areas;
  }
}

}  // namespace livehd::placement

namespace livehd::placement {
TEST(Placement, CutRowsRequireActualSiteCoverageAndUseSegmentOrientations) {
  physical::Technology tech;
  tech.sites["s"] = {.010, .010, true};
  auto& cell = tech.macros["cell"];
  cell.width = cell.height = .010;
  cell.site = "s";
  cell.klass = "CORE";
  cell.symmetry_y = true;
  physical::Floorplan fp;
  fp.die = {0, 0, 100, 20};
  fp.rows = {
      { "r0_left", "s",  0,  0,  3, 10,  physical::Orientation::N},
      {"r0_right", "s", 60,  0,  4, 10,  physical::Orientation::N},
      {      "r1", "s",  0, 10, 10, 10, physical::Orientation::FS}
  };
  Ann_place p(80, 0, 10, 10);
  p.status = physical::Status::PLACED;
  fp.components.push_back({"c", "cell", p});
  EXPECT_NO_THROW(check_legality(tech, fp));
  fp.components[0].place.x = 40;
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
  fp.components[0].place.x = 80;
  fp.components[0].place.y = 10;
  fp.components[0].place.orientation = physical::Orientation::S;
  EXPECT_NO_THROW(check_legality(tech, fp));
  fp.components[0].place.orientation = physical::Orientation::N;
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
  fp.components[0].place.orientation = physical::Orientation::FS;
  std::reverse(fp.rows.begin(), fp.rows.end());
  EXPECT_NO_THROW(check_legality(tech, fp));
  fp.components[0].place.width = fp.components[0].place.height = 0;  // raw DEF, dimensions come from LEF
  EXPECT_NO_THROW(check_legality(tech, fp));
  auto duplicate = fp.components[0];
  duplicate.name = "overlap";
  fp.components.push_back(duplicate);
  EXPECT_THROW(check_legality(tech, fp), std::runtime_error);
}
TEST(Placement, HandoffTapsAreFixedPhysicalOnlyTerminalObstacles) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "handoff_taps";
  std::filesystem::create_directories(dir);
  // Synthetic well tap on the fixture's site.
  const auto lef = dir / "tap.lef";
  std::ofstream(lef) << "VERSION 5.8 ;\n" << physical::fixture::properties(physical::fixture::staggered) << R"(MACRO row_anchor
 CLASS CORE WELLTAP ; ORIGIN 0 0 ; SIZE 0.92 BY 2.72 ;
 SYMMETRY X Y ; SITE unithd ;
END row_anchor
MACRO handoff_ram
 CLASS BLOCK ; ORIGIN 0 0 ; SIZE 9.2 BY 5.44 ; SYMMETRY X Y ;
END handoff_ram
END LIBRARY
)";
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("handoff_taps");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto ram = source.create_io("handoff_ram");
  auto memory = gu::create_typed_node(*graph, Ntype_op::Sub);
  memory.set_subnode(ram);
  memory.set_name("ram");
  Ann_place macro_place(20240, 21760, 9200, 5440);
  macro_place.status = physical::Status::FIXED;
  memory.attr(attrs::place).set(macro_place);
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (unsigned i = 0; i < 12; ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(inv);
    node.set_name("inv" + std::to_string(i));
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin("Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef.string()};
  options.core = {0, 0, 55.2, 54.4};
  options.die = options.core;
  options.output_dir = (dir / "out").string();
  options.density = .5;
  options.final_cells = true;
  options.halo_x = options.halo_y = 4;
  options.iterations = 0;
  options.bins = 4;
  options.optimization_pending = false;  // handoff taps need fresh terminal legalization
  options.handoff_taps = options.snapshots = true;
  options.terminal_legalize_options.critical_fraction = 0;
  const auto result = place(*graph, flat, options);
  const auto tech = physical::read_lef(options.lefs);
  EXPECT_NO_THROW(check_legality(tech, result.floorplan, options));
  size_t taps = 0;
  for (const auto& c : result.floorplan.components) {
    if (c.macro == "row_anchor") {
      EXPECT_EQ(c.place.status, physical::Status::LOCKED);
      ++taps;
    }
  }
  EXPECT_GT(taps, 40);
  // The halo contributes placement-only nodes before the terminal suffix.
  // RC must see exactly the signal coordinates exported with the grid.
  unsigned checked = 0;
  for (const auto& t : result.floorplan.terminals) {
    if (t.use != "POWER" && t.use != "GROUND") {
      const auto& pos = result.pin_locations.at(t.name);
      EXPECT_EQ(pos.first, t.x);
      EXPECT_EQ(pos.second, t.y);
      ++checked;
    }
  }
  EXPECT_EQ(checked, 2u);
  EXPECT_EQ(result.floorplan.components.size(), 13 + taps);
  EXPECT_GT(result.floorplan.rows.size(), 20);
  auto imported_options = options;
  imported_options.handoff_taps = false;
  EXPECT_NO_THROW(check_legality(tech, result.floorplan, imported_options));
  // Read the physical handoff back against the original graph, which has no
  // tap nodes. The cells reserve their sites without adding DEF blockages.
  imported_options.core.clear();
  imported_options.die.clear();
  imported_options.preserve_imported_io = true;
  imported_options.floorplan = (dir / "fixed.def").string();
  imported_options.output_dir = (dir / "replayed").string();
  physical::write_def(result.floorplan, imported_options.floorplan);
  hhds::GraphLibrary replay_library;
  const auto replay = place(*graph, replay_library, imported_options);
  EXPECT_NO_THROW(check_legality(tech, replay.floorplan, imported_options));
  EXPECT_EQ(replay.floorplan.components.size(), result.floorplan.components.size());
  EXPECT_EQ(replay.floorplan.blockages, result.floorplan.blockages);
  for (auto cell : result.floorplan.components) {
    if (cell.macro == "row_anchor") {
      cell.place.status = physical::Status::FIXED;
      EXPECT_NE(std::ranges::find(replay.floorplan.components, cell), replay.floorplan.components.end());
    }
  }
  // A timing snapshot of the imported placement must keep its physical-only cells too.
  auto retained = imported_options;
  retained.floorplan.clear();
  retained.previous = std::make_shared<physical::Floorplan>(replay.floorplan);
  retained.retain_placement = true;
  retained.output_dir = (dir / "retained").string();
  hhds::GraphLibrary retained_library;
  const auto timing = place(*replay.graph, retained_library, retained);
  EXPECT_EQ(timing.floorplan.components, replay.floorplan.components);
  EXPECT_EQ(timing.floorplan.blockages, replay.floorplan.blockages);
  EXPECT_EQ(timing.floorplan.rows, replay.floorplan.rows);
  auto extra = std::make_shared<physical::Floorplan>(replay.floorplan);
  const auto logic = std::ranges::find_if(extra->components, [](const auto& c) { return c.macro != "row_anchor"; });
  ASSERT_NE(logic, extra->components.end());
  extra->components.push_back(*logic);
  extra->components.back().name = "unmapped";
  extra->components.back().place.status = physical::Status::FIXED;
  retained.previous = extra;
  hhds::GraphLibrary invalid;
  EXPECT_THROW(place(*replay.graph, invalid, retained), std::runtime_error);
  auto overlapping = result.floorplan;
  auto tap = std::find_if(overlapping.components.begin(), overlapping.components.end(), [](const auto& c) { return c.macro == "row_anchor"; });
  ASSERT_NE(tap, overlapping.components.end());
  auto second_tap = std::find_if(std::next(tap), overlapping.components.end(), [](const auto& c) { return c.macro == "row_anchor"; });
  ASSERT_NE(second_tap, overlapping.components.end());
  second_tap->place = tap->place;
  EXPECT_THROW(check_legality(tech, overlapping, imported_options), std::runtime_error);
  tap->place.x = macro_place.x;
  tap->place.y = macro_place.y;
  EXPECT_THROW(check_legality(tech, overlapping, imported_options), std::runtime_error);
  const auto snapshot = physical::read_def(options.output_dir + "/after_legalization.def");
  EXPECT_EQ(snapshot.components.size(), result.floorplan.components.size());
  EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/handoff_taps.json"));
}
// vertical provides only power-grid/handoff policy (no routing policy): its
// taps must still resolve when the policy is supplied in the LEF.
TEST(Placement, HandoffTapsResolveAPowerGridOnlyProfile) {
  const auto dir = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "handoff_taps_vertical";
  std::filesystem::create_directories(dir);
  const auto lef = dir / "tap.lef";
  std::ofstream(lef) << "VERSION 5.8 ;\n" << physical::fixture::properties(physical::fixture::vertical) << R"(SITE vertical_row
 CLASS CORE ; SYMMETRY Y ; SIZE 0.19 BY 1.4 ;
END vertical_row
MACRO small_anchor
 CLASS CORE WELLTAP ; ORIGIN 0 0 ; SIZE 0.46 BY 2.72 ;
 SYMMETRY X Y ; SITE unithd ;
END small_anchor
END LIBRARY
)";
  hhds::GraphLibrary source, flat;
  auto io = source.create_io("handoff_taps_vertical");
  io->add_input("a", 0);
  io->set_bits("a", 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto inv = source.create_io("sky130_fd_sc_hd__inv_1");
  inv->add_input("A", 0);
  inv->add_output("Y", 0);
  auto signal = graph->get_input_pin("a");
  gu::set_bits(signal, 1);
  for (unsigned i = 0; i < 8; ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(inv);
    node.set_name("inv" + std::to_string(i));
    node.create_sink_pin("A").connect_driver(signal);
    signal = node.create_driver_pin("Y");
    gu::set_bits(signal, 1);
  }
  graph->get_output_pin("y").connect_driver(signal);
  auto options = plain_options();
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef", lef.string()};
  options.core = {0, 0, 27.6, 27.2};
  options.die = options.core;
  options.density = .5;
  options.final_cells = true;
  options.iterations = 0;
  options.bins = 4;
  options.optimization_pending = false;
  options.handoff_taps = true;
  options.terminal_legalize_options.critical_fraction = 0;
  options.output_dir = (dir / "out").string();
  Result result;
  ASSERT_NO_THROW(result = place(*graph, flat, options));  // auto-detects vertical from the site
  EXPECT_TRUE(std::ranges::any_of(result.floorplan.components, [](const auto& c) { return c.macro == "small_anchor"; }));
}
}  // namespace livehd::placement

TEST(Placement, SteinerRcSharedTopologyPreservesLengthAndCharge) {
  const std::vector<std::pair<std::string, std::pair<double, double>>> pins{
      {    "driver",    {0, 0}},
      {         "a",  {100, 0}},
      {         "b", {50, 100}},
      {"coincident",    {0, 0}}
  };
  const auto rc = livehd::placement::steiner_rc("driver", pins, {2, 3, 4, 5, "test"}, 1000);
  ASSERT_EQ(rc.nodes.size(), 8);
  EXPECT_EQ(rc.edges.size(), 7);
  EXPECT_NEAR(rc.wire_length_um, .2, 1e-12);
  double capacitance = 0, resistance = 0;
  for (const auto& node : rc.nodes) {
    capacitance += node.capacitance_ff;
  }
  for (const auto& edge : rc.edges) {
    resistance += edge.resistance_ohm;
  }
  EXPECT_NEAR(capacitance, .8, 1e-12);
  EXPECT_NEAR(resistance, .6 + 4e-9, 1e-12);
}

TEST(Placement, ExternalClockCrossesEachCutNearItsLocalSinks) {
  namespace ph = livehd::physical;
  using namespace livehd::placement;
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "clock_cuts";
  std::filesystem::create_directories(root);
  ph::Technology tech;
  tech.sites["site"].height = .2;
  tech.layers["rail"].direction = "HORIZONTAL";
  tech.macros["sink"].klass = "CORE";
  ph::Floorplan fp;
  fp.design = "clock_cuts";
  fp.dbu = 100;
  fp.die = {0, 0, 3000, 1000};
  fp.rows.push_back({"row", "site", 0, 100, 300, 10});
  fp.tracks.push_back({"Y", "rail", 0, 101, 10});
  fp.terminals.push_back({"source", "source", "INPUT", 0, 100, ph::Orientation::N, ph::Status::FIXED, {{"rail", {0, -2, 20, 2}}}, "CLOCK"});
  auto& clock = fp.nets.emplace_back();
  clock.name = "source";
  clock.connections.push_back({"PIN", "source"});
  Chunk_plan plan;
  std::map<livehd::Name, int> homes;
  for (int i = 0; i < 3; ++i) {
    const auto name = "flop" + std::to_string(i);
    Ann_place pos(500 + 1000 * i, 400 + 200 * i, 10, 20);
    pos.status = ph::Status::PLACED;
    fp.components.push_back({name, "sink", pos});
    clock.connections.push_back({name, "clock"});
    homes.emplace(name, i);
    plan.chunks.emplace_back().box = {1000. * i, 0, 1000. * (i + 1), 1000};
  }
  write_chunk_frames(root, tech, fp, plan, homes, {true}, {}, nullptr, nullptr);
  std::map<int64_t, std::vector<int64_t>> contacts;
  for (int i = 0; i < 3; ++i) {
    const auto worker = ph::read_def((root / std::to_string(i) / "out.def").string());
    for (const auto& t : worker.terminals) {
      EXPECT_EQ(t.use, "CLOCK");
      contacts[t.x].push_back(t.y);
    }
  }
  EXPECT_EQ(contacts[0], std::vector<int64_t>({100}));
  EXPECT_EQ(contacts[1000], std::vector<int64_t>({500, 500}));
  EXPECT_EQ(contacts[2000], std::vector<int64_t>({700, 700}));
}

TEST(Placement, CutPinsUseAnAlternatePathBeforeFillingASharedEdge) {
  namespace ph = livehd::physical;
  using namespace livehd::placement;
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "cut_capacity";
  ph::Technology tech;
  tech.sites["site"].height = .2;
  tech.layers["across"].direction = "HORIZONTAL";
  tech.layers["up"].direction = "VERTICAL";
  tech.macros["cell"].klass = "CORE";
  ph::Floorplan fp;
  fp.design = "cuts";
  fp.dbu = 100;
  fp.die = {0, 0, 2000, 2000};
  fp.rows.push_back({"low", "site", 0, 100, 200, 10});
  fp.rows.push_back({"high", "site", 0, 1100, 200, 10});
  fp.tracks.push_back({"Y", "across", 0, 21, 100});
  fp.tracks.push_back({"X", "up", 0, 21, 100});
  fp.terminals.push_back({"left", "left", "INPUT", 0, 100, ph::Orientation::N, ph::Status::FIXED, {{"across", {0, -2, 20, 2}}}, "SIGNAL"});
  fp.terminals.push_back({"bottom", "bottom", "INPUT", 100, 0, ph::Orientation::N, ph::Status::FIXED, {{"up", {-2, 0, 2, 20}}}, "SIGNAL"});
  Chunk_plan plan;
  std::map<livehd::Name, int> homes;
  for (int i = 0; i < 4; ++i) {
    const auto name = "cell" + std::to_string(i);
    double x = (i % 2) * 1000, y = (i / 2) * 1000;
    Ann_place pos(x + 500, y + 400, 10, 20);
    pos.status = ph::Status::PLACED;
    fp.components.push_back({name, "cell", pos});
    homes.emplace(name, i);
    plan.chunks.emplace_back().box = {x, y, x + 1000, y + 1000};
  }
  // Nine tracks between the bottom two workers. Six nets can cross
  // directly. The seventh can reach worker 1 through the upper pair.
  for (int i = 0; i < 7; ++i) {
    auto& net = fp.nets.emplace_back();
    net.name = "signal" + std::to_string(i);
    net.connections.push_back({"cell0", "out" + std::to_string(i)});
    net.connections.push_back({"cell1", "in" + std::to_string(i)});
  }
  write_chunk_frames(root, tech, fp, plan, homes, std::vector<bool>(7), {}, nullptr, nullptr);
  const auto lower = ph::read_def((root / "0/out.def").string());
  EXPECT_EQ(std::ranges::count_if(lower.terminals, [](const auto& t) { return t.x == 1000; }), 6);
  for (int i : {2, 3}) {
    auto transit = ph::read_def((root / std::to_string(i) / "out.def").string());
    EXPECT_EQ(transit.terminals.size(), 2u);
    EXPECT_EQ(transit.nets.size(), 1u);
  }
}

TEST(Placement, FixedCrossingsCoverBothHalfTracksAndRequireOppositeSides) {
  namespace ph = livehd::physical;
  using namespace livehd::placement;
  ph::Floorplan fp;
  fp.design = "seams";
  fp.dbu = 100;
  fp.die = {0, 0, 500, 500};
  ph::Technology tech;
  tech.layers["lower"].direction = "HORIZONTAL";
  tech.layers["upper"].direction = "VERTICAL";
  tech.layers["lower"].width = tech.layers["upper"].width = .1;
  Chunk_terminals pins(3);
  pins[0]["external"] = {0, 0, false};
  pins[0]["a"] = {100, 50, false, false, false, "lower", {}, {{"lower", {-30, -5, 0, 5}}}};
  pins[1]["a"] = {100, 50, false, true, false, "lower", {}, {{"lower", {0, -5, 40, 5}}}};
  pins[1]["b"] = {250, 200, true, false, false, "upper", {}, {{"upper", {-5, -40, 5, 0}}}};
  pins[2]["b"] = {250, 200, true, true, false, "upper", {}, {{"upper", {-5, 0, 5, 40}}}};
  auto routes = route_chunk_crossings(tech, fp, pins);
  ASSERT_EQ(routes.nets.size(), 2u);
  EXPECT_EQ(routes.terminals.size(), 4u);
  const auto& wire = routes.nets.front().wires.front();
  EXPECT_EQ(wire.type, "FIXED");
  const auto& path = wire.paths.front().steps;
  ASSERT_EQ(path.size(), 3u);
  EXPECT_EQ(std::get<ph::Route_point>(path[0]).x, 70);
  EXPECT_EQ(std::get<ph::Route_point>(path[1]).x, 100);
  EXPECT_EQ(std::get<ph::Route_point>(path[2]).x, 140);
  EXPECT_EQ(routes.nets.back().use, "CLOCK");
  pins[2]["b"].shapes = pins[1]["b"].shapes;
  EXPECT_THROW(route_chunk_crossings(tech, fp, pins), std::invalid_argument);
}

TEST(Placement, CrossingVerifierFindsBrokenTransitBetweenTwoConnectedSeams) {
  using namespace livehd::placement;
  namespace ph = livehd::physical;
  ph::Technology tech;
  tech.routing_layers = {"lower"};
  tech.layers["lower"].width = .02;
  auto& master = tech.macros["cell"];
  master.width = master.height = .2;
  master.pins["p"].shapes = {
      {"lower", {.09, .09, .11, .11}}
  };
  ph::Floorplan parent;
  parent.nets.emplace_back().name = "signal";
  for (auto [name, x] : {
           std::pair{"source",    0},
           {  "sink", 1000}
  }) {
    Ann_place pose(x, 0, 200, 200);
    pose.status = ph::Status::PLACED;
    parent.components.push_back({name, "cell", pose});
    parent.nets.front().connections.push_back({name, "p"});
  }
  const auto wire = [](int a, int b) { return ph::Wire{"FIXED", {{"lower", {}, {}, {ph::Route_point{a, 100, 0}, ph::Route_point{b, 100, 0}}}}}; };
  ph::Floorplan crossings;
  Chunk_routes routes;
  for (auto [pin, x] : {
           std::pair{ "left", 350},
           {"right", 850}
  }) {
    auto& bridge = crossings.nets.emplace_back();
    bridge.name = pin;
    bridge.wires.push_back(wire(x - 50, x + 50));
    routes.net_by_contact[pin] = 0;
  }
  routes.wires[0] = {wire(100, 350), wire(350, 500), wire(700, 850), wire(850, 1100)};
  auto broken = routes.verify(tech, parent, crossings);
  EXPECT_EQ(broken.checked, 1u);
  EXPECT_TRUE(broken.opens.contains("signal"));
  routes.wires[0].push_back(wire(500, 700));
  EXPECT_TRUE(routes.verify(tech, parent, crossings).opens.empty());
  auto edge = std::move(routes).boundary_frame(parent, crossings);
  ASSERT_EQ(edge.nets.size(), 1u);
  EXPECT_EQ(edge.nets.front().wires.size(), 7u);  // Five worker pieces and two fixed bars.
  EXPECT_EQ(edge.components.size(), 2u);
  EXPECT_TRUE(ph::check_route_connectivity(tech, edge, edge.nets.front()).connected);
  EXPECT_TRUE(parent.nets.front().wires.empty());
}

TEST(Placement, BoundaryCheckRetainsOnlySupplyPathsNearEitherSideOfTheCut) {
  using namespace livehd::placement;
  namespace ph = livehd::physical;
  namespace fs = std::filesystem;
  const auto root = fs::path(std::getenv("TEST_TMPDIR")) / "supply_cut";
  fs::create_directories(root);
  std::ofstream(root / "connections.tsv") << "terminal\tdriver\treceiver\tx_dbu\ty_dbu\tlayer\n";
  ph::Technology tech;
  tech.routing_layers = {"rail"};
  auto& layer = tech.layers["rail"];
  layer.direction = "HORIZONTAL";
  layer.width = .02;
  layer.rules.loaded = true;
  layer.rules.spacing.push_back({.03});
  ph::Floorplan parent;
  parent.design = "paired";
  parent.die = {0, 0, 2000, 1000};
  std::vector<fs::path> inputs;
  for (int i : {0, 1}) {
    const auto folder = root / std::to_string(i);
    fs::create_directories(folder);
    std::ofstream(folder / "ports.tsv") << "net_index\tnet\tterminal\tdirection\tx_dbu\ty_dbu\tclock\n";
    ph::Floorplan worker = parent;
    worker.die = {1000. * i, 0, 1000. * (i + 1), 1000};
    auto& supply = worker.special_nets.emplace_back();
    supply.name = "supply";
    supply.use = "POWER";
    const auto stripe = [](int a, int b) {
      return ph::Route_path{
          "rail", 20, "STRIPE", {ph::Route_point{a, 500, {}}, ph::Route_point{b, 500, {}}}
      };
    };
    // One path on each side is within spacing of the other worker.
    supply.wires.push_back({
        "FIXED", {stripe(1000 * i + 200, 1000 * i + 400), i ? stripe(1010, 1100) : stripe(900, 990)}
    });
    inputs.emplace_back(folder / "worker.def");
    ph::write_def(worker, inputs.back().string());
  }
  Chunk_routes routes;
  join_chunk_frames(tech, parent, root, inputs, &routes);
  EXPECT_EQ(routes.supply_islands.at("supply"), 2u);
  EXPECT_TRUE(routes.supply_shorts.empty());
  const auto edge = std::move(routes).boundary_frame(parent, {});
  EXPECT_TRUE(parent.special_nets.empty());
  ASSERT_EQ(edge.special_nets.size(), 1u);
  const auto shapes = ph::route_geometry(tech, edge, edge.special_nets.front(), true);
  ASSERT_EQ(shapes.size(), 2u);
  EXPECT_EQ(shapes[0].rect.xh, 990);
  EXPECT_EQ(shapes[1].rect.xl, 1010);

  // Join two flush ends. Changing just the second supply name and
  // polarity turns that same contact into a short.
  for (size_t i = 0; i < inputs.size(); ++i) {
    auto fp = ph::read_def(inputs[i].string());
    auto& steps = fp.special_nets.front().wires.edit().front().paths.back().steps;
    std::get<ph::Route_point>(steps[1 - i]).x = 1000;
    ph::write_def(fp, inputs[i].string());
  }
  join_chunk_frames(tech, parent, root, inputs, &routes);
  EXPECT_EQ(routes.supply_islands.at("supply"), 1u);
  EXPECT_EQ(routes.supply_workers.at("supply"), inputs.size());
  EXPECT_TRUE(routes.supply_shorts.empty());
  auto other = ph::read_def(inputs.back().string());
  other.special_nets.front().name = "return";
  other.special_nets.front().use = "GROUND";
  ph::write_def(other, inputs.back().string());
  join_chunk_frames(tech, parent, root, inputs, &routes);
  ASSERT_EQ(routes.supply_shorts.size(), 1u);
  EXPECT_EQ(routes.supply_workers.at("supply"), 1u);
  EXPECT_EQ(routes.supply_workers.at("return"), 1u);
  const auto& issue = routes.supply_shorts.front();
  EXPECT_EQ(issue.first_worker, 0u);
  EXPECT_EQ(issue.second_worker, 1u);
  EXPECT_EQ(issue.layer, "rail");
  EXPECT_EQ(issue.contact.xl, 1000);
  EXPECT_EQ(issue.contact.xh, 1000);
}

TEST(Placement, ChipGridKeepsOneCopyOfACommonViaAndBindsLocalCells) {
  using namespace livehd::placement;
  namespace ph = livehd::physical;
  namespace fs = std::filesystem;
  const auto root = fs::path(std::getenv("TEST_TMPDIR")) / "shared_supply";
  fs::create_directories(root);
  std::ofstream(root / "connections.tsv") << "terminal\tdriver\treceiver\tx_dbu\ty_dbu\tlayer\n";
  ph::Technology tech;
  tech.routing_layers = {"rail", "strap"};
  for (const auto& name : tech.routing_layers) {
    auto& layer = tech.layers[name];
    layer.width = .02;
    layer.direction = name == "rail" ? "HORIZONTAL" : "VERTICAL";
    layer.rules.loaded = true;
    layer.rules.spacing.push_back({.03});
  }
  tech.cut_layers["cut"].spacing = {.02};
  ph::Floorplan chip;
  chip.design = "domains";
  chip.die = {0, 0, 2000, 1000};
  chip.vias.push_back({
      "pair", {{"rail", {-12, -12, 12, 12}}, {"cut", {-4, -4, 4, 4}}, {"strap", {-12, -12, 12, 12}}}
  });
  Pg_profile profile;
  profile.nets = {"positive", "negative"};
  for (int i : {0, 1}) {
    auto& supply = chip.special_nets.emplace_back();
    supply.name = profile.nets[i];
    supply.use = i ? "GROUND" : "POWER";
    profile.pin_names[i] = {profile.nets[i]};
    tech.macros["logic"].pins[profile.nets[i]].use = supply.use.str();
    const int y = 200 + 500 * i;
    supply.wires.push_back({
        "ROUTED",
        {{"rail", 20, "FOLLOWPIN", {ph::Route_point{0, y, {}}, ph::Route_point{2000, y, {}}}},
          {"rail", 0, "STRIPE", {ph::Route_point{1000, y, {}}, ph::Route_via{"pair"}}}}
    });
  }
  std::vector<fs::path> inputs;
  for (int i : {0, 1}) {
    ph::Floorplan fp;
    fp.design = chip.design;
    fp.die = {i * 1000., 0, (i + 1) * 1000., 1000};
    auto grid = fp;
    project_chunk_grid(tech, chip, grid);
    const auto& paths = grid.special_nets.front().wires[0].paths;
    ASSERT_EQ(paths.size(), 2u);
    EXPECT_EQ(std::get<ph::Route_point>(paths[0].steps.front()).x, fp.die.xl);
    EXPECT_EQ(std::get<ph::Route_point>(paths[0].steps.back()).x, fp.die.xh);
    EXPECT_EQ(paths[1], chip.special_nets.front().wires[0].paths[1]);
    auto trial = fp;
    trial.components.push_back({"stage", "logic"});
    const auto placed = apply_chunk_grid(tech, grid, trial, profile);
    ASSERT_EQ(placed.special_nets[1].connections.size(), 1u);
    EXPECT_EQ(placed.special_nets[1].connections[0].instance, "stage");
    const auto folder = root / std::to_string(i);
    fs::create_directories(folder);
    std::ofstream(folder / "ports.tsv") << "net_index\tnet\tterminal\tdirection\tx_dbu\ty_dbu\tclock\n";
    inputs.emplace_back(folder / "worker.def");
    ph::write_def(grid, inputs.back().string());
    const Chunk_frame packet(inputs.back().string());
    const auto seed = packet.read(inputs.back().string(), nullptr);
    EXPECT_TRUE(seed.special_nets.empty());
    EXPECT_TRUE(seed.vias.empty());
    // Final legalization starts with the unpowered intermediate DEF,
    // then a cone edit reads back the powered result.
    const auto intermediate = (folder / "input.def").string();
    ph::write_def(trial, intermediate);
    const auto delivered = apply_chunk_grid(tech, packet.supply, packet.read(intermediate, nullptr), profile);
    EXPECT_EQ(delivered.vias, placed.vias);
    EXPECT_EQ(delivered.special_nets, placed.special_nets);
    const auto powered = (folder / "powered.def").string();
    ph::write_def(delivered, powered);
    const auto eco = packet.read(powered, nullptr);
    EXPECT_EQ(eco.special_nets, delivered.special_nets);
    EXPECT_NO_THROW(packet.check_supply(eco));
    EXPECT_THROW(packet.check_supply(seed), std::invalid_argument);
    auto edited = eco;
    edited.special_nets.front().wires.edit().front().paths.pop_back();
    EXPECT_THROW(packet.check_supply(edited), std::invalid_argument);
  }
  ph::Floorplan parent;
  parent.design = chip.design;
  parent.die = chip.die;
  Chunk_routes routes;
  join_chunk_frames(tech, parent, root, inputs, &routes);
  EXPECT_TRUE(routes.supply_shorts.empty());
  for (const auto& supply : profile.nets) {
    EXPECT_EQ(routes.supply_islands.at(supply), 1u);
    size_t count = 0;
    for (const auto& wire : routes.supplies.at(supply).wires) {
      count += wire.paths.size();
    }
    EXPECT_EQ(count, 3u);
  }
}

TEST(Placement, WorkerTimingJoinsOnlyMatchingTerminalsAndKeepsTheLocalLoads) {
  using namespace livehd::placement;
  using namespace livehd::physical;
  Floorplan frame;
  frame.dbu = 100;
  Net_wire_rc wires;
  wires.signal.horizontal_c = 2;
  wires.signal.horizontal_r = 3;
  Parasitics a, b, chip;
  a.nets.push_back({
      "gate:Y", {{"gate:Y", 1}, {"cut", 2}},
       {{0, 1, 5}},
       1
  });
  b.nets.push_back({
      "cut", {{"cut", 3}, {"gate:A", 4}},
       {{0, 1, 6}},
       2
  });
  b.nets.push_back({
      "gate:Y", {{"gate:Y", 5}, {"other:A", 6}},
       {{0, 1, 7}},
       1
  });
  chip.nets.push_back({
      "worker0.gate:Y", {{"worker0.gate:Y", 0}, {"worker1.gate:A", 0}},
       {{0, 1, 1}},
       10
  });
  chip.nets.push_back({
      "worker1.gate:Y", {{"worker1.gate:Y", 0}, {"worker1.other:A", 0}},
       {{0, 1, 1}},
       10
  });
  a.virtual_default = b.virtual_default = {"repeater", 4};
  a.virtual_roots["gate:Y"] = {"stronger", 8};
  frame.terminals.emplace_back().name = "reset";
  a.timing_cuts = {"reset", "gate:A", "cut"};
  std::vector<std::filesystem::path> files;
  for (const auto* local : {&a, &b}) {
    files.emplace_back(std::format("{}/worker_{}.rc", std::getenv("TEST_TMPDIR"), files.size()));
    std::ofstream(files.back()) << serialize_parasitics(*local);
  }
  Chunk_terminals contacts(2);
  contacts[0]["cut"] = {100, 20, false};
  for (int gap : {0, 100}) {
    auto rc = chip;
    contacts[1]["cut"] = {100 + gap, 20, false};
    auto planning = chip;
    join_chunk_rc(planning, frame, wires, contacts, files, true);
    ASSERT_TRUE(planning.has_virtual_buffers());
    EXPECT_TRUE(planning.virtual_roots.contains("worker0.gate:Y"));
    auto stats = join_chunk_rc(rc, frame, wires, contacts, files);
    EXPECT_FALSE(rc.has_virtual_buffers());
    EXPECT_EQ(rc.timing_cuts, (std::set<std::string>{"reset", "worker0.gate:A"}));
    EXPECT_EQ(stats.local, 1u);
    EXPECT_EQ(stats.joined, 1u);
    EXPECT_EQ(stats.fallback, 0u);
    EXPECT_EQ(stats.estimated_links, gap ? 1u : 0u);
    const auto& net = rc.nets.front();
    ASSERT_EQ(net.nodes.size(), 4u);
    EXPECT_TRUE(net.nodes[1].pin.empty());
    EXPECT_TRUE(net.nodes[2].pin.empty());
    EXPECT_DOUBLE_EQ(net.nodes[1].capacitance_ff, gap ? 3. : 2.);
    EXPECT_DOUBLE_EQ(net.nodes[2].capacitance_ff, gap ? 4. : 3.);
    EXPECT_DOUBLE_EQ(net.edges.back().resistance_ohm, gap ? 3. : 0.);
    EXPECT_DOUBLE_EQ(net.wire_length_um, gap ? 4. : 3.);
    EXPECT_NO_THROW(validate_rc_tree(net));
    EXPECT_DOUBLE_EQ(rc.nets.back().edges.front().resistance_ohm, 7.);
  }
  chip.nets.front().nodes.back().pin = "worker1.changed:A";
  auto stats = join_chunk_rc(chip, frame, wires, contacts, files);
  EXPECT_EQ(stats.fallback, 1u);
  EXPECT_EQ(chip.nets.front().nodes.size(), 2u);
  EXPECT_THROW(join_chunk_rc(chip, frame, wires, contacts, {}), std::invalid_argument);
}

TEST(Placement, SteinerRcUsesNamedDriverRegardlessOfPinOrder) {
  std::mt19937 random(817);
  std::vector<std::pair<std::string, std::pair<double, double>>> pins{
      {"driver", {0, 0}}
  };
  for (size_t i = 0; i < 40; ++i) {
    const double x = random() % 1000, y = random() % 1000;
    pins.push_back({
        "sink" + std::to_string(i), {x, y}
    });
  }
  const auto before = livehd::placement::steiner_rc("driver", pins, {1, 2, 1, 2, "test"}, 1000);
  std::rotate(pins.begin(), pins.begin() + 1, pins.end());
  const auto after = livehd::placement::steiner_rc("driver", pins, {1, 2, 1, 2, "test"}, 1000);
  EXPECT_EQ(before.wire_length_um, after.wire_length_um);
  EXPECT_EQ(before.nodes.size(), after.nodes.size());
  EXPECT_EQ(before.edges.size(), after.edges.size());
  EXPECT_THROW(livehd::placement::steiner_rc("absent", pins, {1, 2, 1, 2, "test"}, 1000), std::invalid_argument);
}
