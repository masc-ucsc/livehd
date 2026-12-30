// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "resize_engine.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>

#include "attrs.hpp"
#include "graph_library_singleton.hpp"
#include "growth_budget.hpp"
#include "gtest/gtest.h"
#include "legroute_test_frame.hpp"
#include "node_util.hpp"
#include "pass/opentimer/pass_opentimer.hpp"
#include "placement_technology.hpp"
#include "rapidjson/document.h"

namespace livehd::placement {
namespace {
namespace gu = graph_util;
TEST(ResizeAcceptance, RegroupPaysForDriveAndPreservesTiming) {
  Timing_feedback before;
  before.wns = 30;
  before.tns = 0;
  before.hold_wns = 10;
  before.time_unit_ps = 1;
  before.area = 100;
  auto after = before;
  EXPECT_FALSE(resize_accepts(before, after));
  EXPECT_FALSE(resize_accepts(before, after, -.05));
  EXPECT_TRUE(resize_accepts(before, after, .05));
  after.violations = 1;
  EXPECT_FALSE(resize_accepts(before, after, .05));
  after = before;
  after.area += 1;
  EXPECT_TRUE(resize_accepts(before, after, .05));
  EXPECT_FALSE(resize_accepts(before, after, .005));
  after = before;
  after.hold_wns = -1;
  EXPECT_FALSE(resize_accepts(before, after, .05));
  after = before;
  after.wns = -1;
  EXPECT_FALSE(resize_accepts(before, after, .05));
  before.wns = -1;
  EXPECT_FALSE(resize_accepts(before, after, .05));
}

// Small sky130 netlists with a controlled frame; every test runs the new engine
// on the persistent what-if timer of one Physical_session.
class Resize_engine : public ::testing::Test {
protected:
  hhds::GraphLibrary source, flat, stretched;
  std::shared_ptr<hhds::Graph> graph;
  Options options;
  std::unique_ptr<livehd::opentimer::Physical_session> session;
  double period_ns = 10;
  void SetUp() override {
    options.optimization_pending = true;  // These fixtures exercise post-placement sizing.
    options.route_handoff = false;        // Check edits on a legal placement.
    options.fp_place = options.final_cells = options.macro_snap = options.fp_auto = false;
    options.scale_macro_density = options.exact_macro_density = options.adaptive_density = options.routability = false;
    options.macro_overlap_weight = options.macro_jitter = 0;
    options.io_iterations = options.schedule_iterations = 0;
    options.halo_x = options.halo_y = 0;
    options.utilization = .5;
    options.density = .8;
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
    options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
    options.iterations = 10;
    options.macro_timing_interval = 0;
    options.bins = 8;
    options.resize_engine = "new";
    options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/" + ::testing::UnitTest::GetInstance()->current_test_info()->name();
    std::filesystem::create_directories(options.output_dir);
    const auto io = source.create_io("top");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    graph = io->create_graph();
    gu::set_bits(graph->get_input_pin("a"), 1);
  }
  hhds::Pin_class gate(const std::string& master, const std::string& name, hhds::Pin_class driver) {
    const auto out_name = master.find("__buf_") != std::string::npos ? "X" : "Y";
    auto io = source.find_io(master);
    if (!io) {
      io = source.create_io(master);
      io->add_input("A", 0);
      io->set_bits("A", 1);
      io->add_output(out_name, 0);
      io->set_bits(out_name, 1);
    }
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(io);
    n.set_name(name);
    n.create_sink_pin("A").connect_driver(driver);
    auto out = n.create_driver_pin(out_name);
    gu::set_bits(out, 1);
    return out;
  }
  void output(const std::string& name, unsigned position, hhds::Pin_class driver) {
    if (name != "y") {
      graph->get_io()->add_output(name, position);
      graph->get_io()->set_bits(name, 1);
    }
    graph->get_output_pin(name).connect_driver(driver);
  }
  Timing_feedback timing(const Result& state) {
    start_session();
    return session->evaluate(state.graph, state.parasitics);
  }
  void start_session() {
    if (!session) {
      const auto sdc = options.output_dir + "/clock.sdc";
      std::ofstream(sdc) << std::format(
          "create_clock -name virtual -period {}\nset_input_delay -clock virtual 0 [all_inputs]\nset_output_delay -clock virtual 0 "
          "[all_outputs]\n",
          period_ns);
      Eprp_var var;
      var.dict = {
          {"files", options.liberty + "," + sdc},
          {  "top",                       "top"},
          { "hier",                     "false"}
      };
      var.set_stage_labels(var.dict);
      session = std::make_unique<livehd::opentimer::Physical_session>(var);
      options.whatif = &session->whatif();
    }
  }
  // root at the left edge, `leaves` inverters at the right edge (x_right DBU).
  Result long_wires(unsigned leaves, int64_t x_right) {
    auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
    for (unsigned i = 0; i < leaves; ++i) {
      output(i == 0 ? std::string("y") : "y" + std::to_string(i), i, gate("sky130_fd_sc_hd__inv_1", "leaf" + std::to_string(i), root));
    }
    return stretch(x_right, flat, stretched);
  }
  Result stretch(int64_t x_right, hhds::GraphLibrary& first, hhds::GraphLibrary& final) {
    auto initial = place(*graph, first, options);
    auto frame = initial.floorplan;
    const auto site = frame.rows.front().site;
    frame.rows.clear();
    frame.die = {0, 0, static_cast<double>(x_right + 8740), 27200};
    for (unsigned i = 0; i < 10; ++i) {
      frame.rows.push_back({"ROW_" + std::to_string(i), site, 0, i * 2720, static_cast<unsigned>((x_right + 8740) / 460), 460, Ann_place::Orientation::N});
    }
    unsigned row = 0;
    for (auto& c : frame.components) {
      c.place.status = Ann_place::Status::PLACED;
      c.place.orientation = Ann_place::Orientation::N;
      c.place.x = c.name == "root" ? 460 : x_right;
      c.place.y = c.name == "root" ? 0 : (row++ % 10) * 2720;
    }
    for (auto& t : frame.terminals) {
      t.status = Ann_place::Status::FIXED;
      t.x = t.name == "a" ? 0 : x_right + 8740;
      t.y = 0;
    }
    options.previous = std::make_shared<physical::Floorplan>(frame);
    auto placed = place(*graph, final, options);
    options.previous.reset();
    return placed;
  }
  // A same-function drive variant `to` of `from` with its own area and LEF width
  // (timing copied), so the ladder has a larger and a smaller member.
  void add_variant(const std::string& from, const std::string& to, double area, double width_um) {
    const auto read = [](const std::string& path) {
      std::ifstream input(path);
      return std::string{std::istreambuf_iterator<char>(input), {}};
    };
    auto lib = read(options.liberty);
    const auto start = lib.find("cell (\"" + from + "\")");
    ASSERT_NE(start, std::string::npos);
    auto end = lib.find('{', start);
    int depth = 1;
    for (++end; depth && end < lib.size(); ++end) {
      depth += lib[end] == '{';
      depth -= lib[end] == '}';
    }
    auto cell = lib.substr(start, end - start);
    cell.replace(cell.find(from), from.size(), to);
    cell = std::regex_replace(cell, std::regex(R"(area\s*:\s*[0-9.]+)"), std::format("area : {}", area));
    lib.insert(lib.rfind('}'), cell);
    options.liberty = options.output_dir + "/variants.lib";
    std::ofstream(options.liberty) << lib;
    auto lef = read(options.lefs[1]);
    const auto begin = lef.find("MACRO " + from);
    const auto finish = lef.find("END " + from, begin) + 4 + from.size();
    auto macro = lef.substr(begin, finish - begin);
    for (size_t pos = macro.find(from); pos != std::string::npos; pos = macro.find(from, pos + to.size())) {
      macro.replace(pos, from.size(), to);
    }
    macro = std::regex_replace(macro, std::regex(R"(SIZE\s+[0-9.]+)"), std::format("SIZE {:.3f}", width_um));
    options.lefs.push_back(options.output_dir + "/variants.lef");
    std::ofstream(options.lefs.back()) << "VERSION 5.8 ;\n" << macro << "\nEND LIBRARY\n";
  }
  static unsigned count(const Result& r, std::string_view prefix) {
    unsigned value = 0;
    for (auto n : r.graph->body().nodes()) {
      value += n.get_name().starts_with(prefix);
    }
    return value;
  }
  static double ps(const Timing_feedback& f, std::optional<double> v) { return v.value_or(0) * f.time_unit_ps; }
  // Every output must still be a single inversion of a through identity cells.
  static void equivalent(const Result& state) {
    for (const auto& decl : state.graph->get_io()->get_output_pin_decls()) {
      auto driver = state.graph->get_output_pin(decl.name).get_driver_pin();
      unsigned inversions = 0;
      std::set<uint64_t> visited;
      while (!driver.get_master_node().is_input_node()) {
        auto n = driver.get_master_node();
        ASSERT_TRUE(visited.insert(n.get_debug_nid()).second);
        const auto io = n.get_subnode_io();
        ASSERT_TRUE(io);
        const std::string name(io->get_name());
        ASSERT_TRUE(name.starts_with("sky130_fd_sc_hd__buf_") || name.starts_with("sky130_fd_sc_hd__inv_")) << name;
        inversions += name.starts_with("sky130_fd_sc_hd__inv_");
        const auto p = n.get_sink_pin("A").get_driver_pins();
        ASSERT_EQ(p.size(), 1);
        driver = p.front();
      }
      EXPECT_EQ(inversions % 2, 1u);
      EXPECT_EQ(driver.get_pin_name(), "a");
    }
  }
};

TEST_F(Resize_engine, MetTimingAddsNoCellsDownsizesAndNeverWorsensSetup) {
  // A met critical inverter chain plus an oversized driver on a short path:
  // only the slack-rich driver is down-sized and no cell is added.
  add_variant("sky130_fd_sc_hd__buf_1", "sky130_fd_sc_hd__buf_8", 11.26, 2.760);
  auto p = graph->get_input_pin("a");
  for (unsigned i = 0; i < 12; ++i) {
    p = gate("sky130_fd_sc_hd__inv_1", "c" + std::to_string(i), p);
  }
  output("y", 0, gate("sky130_fd_sc_hd__inv_1", "chain_end", p));
  auto big = gate("sky130_fd_sc_hd__buf_8", "big", graph->get_input_pin("a"));
  output("y1", 1, gate("sky130_fd_sc_hd__inv_1", "leaf", big));
  auto placed = place(*graph, flat, options);
  ASSERT_TRUE(placed.gp_density_weight);
  const auto density_weight = placed.gp_density_weight;
  const auto probe = timing(placed);
  // Re-time with a period just above the chain delay: the chain is critical.
  const double chain = probe.at_pin("y").arrival.value_or(0) * probe.time_unit_ps;
  ASSERT_GT(chain, 50);
  session.reset();
  period_ns = (chain + 120) / 1000;
  const auto before = timing(placed);
  ASSERT_GT(ps(before, before.wns), 0);
  options.runtime_policy = std::make_shared<Mutation_policy>();
  options.runtime_policy->no_buffer_edits = true;
  auto result = resize_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  EXPECT_EQ(result.placed.gp_density_weight, density_weight);
  const auto after = timing(result.placed);
  SCOPED_TRACE(result.report);
  EXPECT_EQ(count(result.placed, "__place_rebuffer"), 0u);
  EXPECT_GE(ps(after, after.wns), ps(before, before.wns) - 1e-3);
  EXPECT_LT(after.area, before.area);
  for (auto n : result.placed.graph->body().nodes()) {
    if (n.get_name() == "big") {
      EXPECT_NE(n.get_subnode_io()->get_name(), "sky130_fd_sc_hd__buf_8");
    }
  }
  equivalent(result.placed);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_TRUE(report.IsObject());
  EXPECT_STREQ(report["engine"].GetString(), "new");
  EXPECT_EQ(report["rounds"].Size(), 1u);  // met timing: one round, then stop
}

TEST_F(Resize_engine, LongFailingWireGetsRepeatersSeededOnTheCutEdge) {
  options.resistance_ohm_um = 20;
  options.capacitance_ff_um = 1;
  period_ns = 1.2;
  auto placed = long_wires(1, 230000);
  options.runtime_policy = std::make_shared<Mutation_policy>();
  options.runtime_policy->no_sizing = true;
  for (auto node : placed.graph->body().nodes()) {
    if (node.get_name() == "root") {
      for (auto pin : node.out_sorted_pins()) {
        pin.attr(attrs::preroute_net_exclude).set();
      }
    }
  }
  const auto before = timing(placed);
  ASSERT_LT(ps(before, before.wns), 0);
  auto result = resize_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  const auto after = timing(result.placed);
  SCOPED_TRACE(result.report);
  EXPECT_GT(count(result.placed, "__place_rebuffer"), 0u);
  EXPECT_GT(ps(after, after.wns), ps(before, before.wns));
  EXPECT_GE(ps(after, after.tns), ps(before, before.tns));
  for (auto node : result.placed.graph->body().nodes()) {
    if (node.get_name().starts_with("__place_rebuffer")) {
      for (auto pin : node.out_sorted_pins()) {
        EXPECT_TRUE(gu::preroute_net_excluded(pin));
      }
    }
  }
  // Seeds land between the endpoints of the wire they cut (legalized nearby).
  for (const auto& c : result.placed.floorplan.components) {
    if (c.name.starts_with("__place_rebuffer")) {
      EXPECT_GT(c.place.x, 460 + 2000);
      EXPECT_LT(c.place.x, 230000 - 2000);
    }
  }
  equivalent(result.placed);
}

TEST_F(Resize_engine, AFasterTechnologyGetsTheSameRepeaters) {
  // Gates, wires and clock a hundred times faster. What a change has to gain is a share of the critical path delay, so every decision stays.
  options.resistance_ohm_um = 20;
  options.capacitance_ff_um = 1;
  period_ns = 1.2;
  std::ifstream input(options.liberty);
  std::string library{std::istreambuf_iterator<char>(input), {}};
  std::vector<std::map<std::string, std::string>> cells;  // name -> master
  // Long enough to need multiple repeaters even with a legal single cut on a shorter wire.
  constexpr int64_t far_end = 460000;
  double baseline_ps = 0;
  for (const bool fast : {false, true}) {
    hhds::GraphLibrary first, final;
    if (fast) {
      const std::string unit = "time_unit : \"1ns\"";
      library.replace(library.find(unit), unit.size(), "time_unit : \"10ps\"");
      options.liberty = options.output_dir + "/fast.lib";
      std::ofstream(options.liberty) << library;
      options.resistance_ohm_um /= 100;
      options.whatif = nullptr;
      session.reset();
    }
    auto placed = fast ? stretch(far_end, first, final) : long_wires(1, far_end);
    const auto before = timing(placed);
    if (fast) {
      EXPECT_NEAR(before.critical_path_ps() * 100, baseline_ps, 1);
    } else {
      baseline_ps = before.critical_path_ps();
      ASSERT_GT(baseline_ps, 0);
    }
    ASSERT_LT(ps(before, before.wns), 0);
    const auto result = resize_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
    SCOPED_TRACE(result.report);
    auto& masters = cells.emplace_back();
    for (const auto& c : result.placed.floorplan.components) {
      masters.emplace(c.name.str(), c.macro.str());
    }
    EXPECT_GT(count(result.placed, "__place_rebuffer"), 1u);
  }
  EXPECT_EQ(cells[0], cells[1]);
}

TEST_F(Resize_engine, ProvablyInfeasiblePathGetsNoBuffers) {
  // A short chain whose gate delays alone exceed the period: even ideal wires
  // and the strongest drives cannot meet it, so no cell may be spent on it.
  period_ns = .05;
  auto p = graph->get_input_pin("a");
  for (unsigned i = 0; i < 6; ++i) {
    p = gate("sky130_fd_sc_hd__inv_1", "g" + std::to_string(i), p);
  }
  output("y", 0, gate("sky130_fd_sc_hd__inv_1", "last", p));
  auto placed = place(*graph, flat, options);
  const auto before = timing(placed);
  ASSERT_LT(ps(before, before.wns), 0);
  ASSERT_EQ(before.violations, 0u);
  const auto plan = plan_resize(placed, options, before, *options.whatif, Resize_stage::placed);
  SCOPED_TRACE(plan.report);
  EXPECT_EQ(plan.buffers, 0u);
  rapidjson::Document report;
  report.Parse(plan.report.c_str());
  ASSERT_TRUE(report.IsObject());
  EXPECT_GT(report["timing"]["infeasible_paths"].GetUint(), 0u);
  EXPECT_EQ(report["timing"]["feasible_paths"].GetUint(), 0u);
  EXPECT_GE(plan.wns_after, plan.wns_before - 1e-3);  // what-if never accepts a worse state
  EXPECT_GE(plan.tns_after, plan.tns_before - 1e-2);
  EXPECT_EQ(options.whatif->mark(), 0u);  // plan leaves no pending what-if edit
}

TEST_F(Resize_engine, ElectricalFanoutTreeUsesVariableBranching) {
  // One weak driver, 24 far-away loads: a real max-capacitance violation that
  // only a fanout tree can fix; each level branches 2..8 ways.
  options.resistance_ohm_um = 10;
  options.capacitance_ff_um = 1;
  period_ns = 100;
  auto placed = long_wires(24, 150000);
  const auto before = timing(placed);
  ASSERT_GT(before.violations, 0u);
  auto result = resize_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  const auto after = timing(result.placed);
  SCOPED_TRACE(result.report);
  EXPECT_LT(after.violations, before.violations);
  EXPECT_GE(ps(after, after.wns), ps(before, before.wns) - 1e-3);
  std::map<std::string, unsigned> children;  // driver instance -> repeater loads
  for (auto n : result.placed.graph->body().nodes()) {
    if (!n.get_name().starts_with("__place_rebuffer")) {
      continue;
    }
    auto driver = n.get_sink_pin("A").get_driver_pin();
    while (gu::type_op_of(driver.get_master_node()) == Ntype_op::Get_mask) {
      driver = driver.get_master_node().get_sink_pin(0).get_driver_pin();
    }
    ++children[std::string(driver.get_master_node().get_name())];
  }
  ASSERT_FALSE(children.empty());
  for (const auto& [driver, n] : children) {
    EXPECT_LE(n, 8u) << driver;
  }
  EXPECT_GE(children["root"], 2u);
  equivalent(result.placed);
}

TEST_F(Resize_engine, FloorplanCheckpointsUseTheEngineOnRealTiming) {
  // FP plan with resize: the floorplan-stage checkpoints run the new engine on
  // the real incremental timer at overlapping GP coordinates.
  auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  for (unsigned i = 0; i < 6; ++i) {
    output(i ? "y" + std::to_string(i) : std::string("y"), i, gate("sky130_fd_sc_hd__inv_1", "macro" + std::to_string(i), root));
  }
  std::ifstream input(options.lefs[1]);
  std::string lef{std::istreambuf_iterator<char>(input), {}};
  const auto start = lef.find("MACRO sky130_fd_sc_hd__inv_1\n");
  ASSERT_NE(start, std::string::npos);
  lef.replace(lef.find("CLASS CORE", start), std::string("CLASS CORE").size(), "CLASS BLOCK");
  options.lefs[1] = options.output_dir + "/macro.lef";
  std::ofstream(options.lefs[1]) << lef;
  options.fp_place = options.final_cells = options.fp_colors = options.fp_resize = true;
  options.fp_minimum = 0;
  options.fp_iterations = 120;
  options.iterations = 40;
  options.fp_timing_interval = 50;
  options.halo_x = options.halo_y = .46;
  options.utilization = .1;
  options.resistance_ohm_um = 200;
  options.capacitance_ff_um = 20;
  period_ns = .3;
  for (auto n : graph->body().nodes()) {
    livehd::graph_util::Color_group::set(n, std::string("bank:color:1"));
  }
  unsigned checkpoints = 0;
  options.fp_evaluate = [&](const Result& state) {
    ++checkpoints;
    for (auto n : state.graph->body().nodes()) {
      if (n.get_name().starts_with("__place_rebuffer")) {
        EXPECT_TRUE(n.attr(attrs::place).has());
        EXPECT_TRUE(livehd::graph_util::Color_group::has(n));
      }
    }
    return timing(state);
  };
  start_session();
  hhds::GraphLibrary owner;
  const auto placed = place(*graph, owner, options);
  EXPECT_GT(checkpoints, 1u);
  equivalent(placed);
  check_legality(physical::read_lef(options.lefs), placed.floorplan, options.halo_x, options.halo_y);
  bool saw_engine = false;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(options.output_dir)) {
    if (!entry.path().filename().string().starts_with("fp_repair_")) {
      continue;
    }
    std::ifstream f(entry.path());
    const std::string text{std::istreambuf_iterator<char>(f), {}};
    rapidjson::Document report;
    report.Parse(text.c_str());
    ASSERT_TRUE(report.IsObject()) << entry.path();
    EXPECT_STREQ(report["engine"].GetString(), "new");
    saw_engine = true;
  }
  EXPECT_TRUE(saw_engine);
}

TEST_F(Resize_engine, SynthesisBufferChainIsBypassedForTheCriticalSink) {
  // A fanout "tree" built as a chain (each buffer drives a leaf and the next
  // buffer): the failing last leaf is re-driven from an earlier net of the
  // chain, which carries the same value. Rewiring only, no cell added.
  auto p = graph->get_input_pin("a");
  for (unsigned i = 0; i < 8; ++i) {
    p = gate("sky130_fd_sc_hd__buf_1", "b" + std::to_string(i), p);
    output(i ? "y" + std::to_string(i) : std::string("y"), i, gate("sky130_fd_sc_hd__inv_1", "leaf" + std::to_string(i), p));
  }
  output("y8", 8, gate("sky130_fd_sc_hd__inv_1", "last", p));
  auto placed = place(*graph, flat, options);
  const auto probe = timing(placed);
  const double last = probe.at_pin("y8").arrival.value_or(0) * probe.time_unit_ps;
  const double first = probe.at_pin("y1").arrival.value_or(0) * probe.time_unit_ps;
  ASSERT_GT(last - first, 300);
  session.reset();
  period_ns = (last - 150) / 1000;  // only the chain's end fails
  const auto before = timing(placed);
  ASSERT_LT(ps(before, before.wns), 0);
  ASSERT_EQ(before.violations, 0u);
  auto result = resize_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  const auto after = timing(result.placed);
  SCOPED_TRACE(result.report);
  EXPECT_EQ(count(result.placed, "__place_rebuffer"), 0u);
  EXPECT_GT(ps(after, after.wns), ps(before, before.wns) + 100);
  EXPECT_GE(ps(after, after.tns), ps(before, before.tns));
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_TRUE(report.IsObject());
  EXPECT_GT(report["rounds"][0]["plan"]["timing"]["bypass"]["accepted"].GetUint(), 0u);
  // Every buffer still drives something; every output keeps its function.
  for (auto n : result.placed.graph->body().nodes()) {
    if (n.get_name().starts_with("b")) {
      EXPECT_FALSE(n.get_driver_pin("X").out_edges().empty()) << n.get_name();
    }
  }
  equivalent(result.placed);
}

TEST_F(Resize_engine, SlackRichLongWireOnlyGetsTheRepeatersItsLimitsNeed) {
  // A 600 um wire with a real Liberty violation and ample slack: only the
  // limits matter, so the repair uses the longest legal repeater spacing. The
  // delay-optimal spacing for buf_1 at this RC (~140 um) would spend four.
  options.resistance_ohm_um = 10;
  options.capacitance_ff_um = 1;
  period_ns = 1000;
  auto placed = long_wires(1, 600000);
  const auto before = timing(placed);
  ASSERT_GT(before.violations, 0u);
  auto result = resize_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  const auto after = timing(result.placed);
  SCOPED_TRACE(result.report);
  EXPECT_LT(after.violations, before.violations);
  EXPECT_GE(ps(after, after.wns), ps(before, before.wns) - 1e-3);
  const auto repeaters = count(result.placed, "__place_rebuffer");
  EXPECT_GT(repeaters, 0u);
  EXPECT_LE(repeaters, 2u);
  equivalent(result.placed);
}

TEST(Resize_symmetry, InterchangeableInputsComeFromTheFunction) {
  const auto cell = [](std::vector<std::string> inputs, std::string function) {
    liberty::Comb_cell c;
    c.name = "c";
    c.inputs = std::move(inputs);
    c.output = "Y";
    c.function = std::move(function);
    return c;
  };
  using Groups = std::vector<std::vector<std::string>>;
  EXPECT_EQ(symmetric_inputs(cell({"A", "B"}, "!(A&B)")), (Groups{{"A", "B"}}));
  EXPECT_EQ(symmetric_inputs(cell({"A", "B"}, "A^B")), (Groups{{"A", "B"}}));
  EXPECT_EQ(symmetric_inputs(cell({"A1", "A2", "B1"}, "!((A1&A2)|B1)")), (Groups{{"A1", "A2"}}));
  EXPECT_EQ(symmetric_inputs(cell({"A", "B", "C"}, "(A&B)|(B&C)|(A&C)")), (Groups{{"A", "B", "C"}}));
  EXPECT_TRUE(symmetric_inputs(cell({"A0", "A1", "S"}, "(A0&!S)|(A1&S)")).empty());
  EXPECT_TRUE(symmetric_inputs(cell({"A", "B"}, "A&!B")).empty());
  EXPECT_TRUE(symmetric_inputs(cell({"A"}, "!A")).empty());
}

TEST_F(Resize_engine, PolishWithoutMovesChangesNothing) {
  auto p = graph->get_input_pin("a");
  for (unsigned i = 0; i < 6; ++i) {
    p = gate("sky130_fd_sc_hd__inv_1", "g" + std::to_string(i), p);
  }
  output("y", 0, gate("sky130_fd_sc_hd__inv_1", "last", p));
  auto placed = place(*graph, flat, options);
  const auto before = timing(placed);
  const auto cells = placed.floorplan.components.size();
  auto result = polish_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  SCOPED_TRACE(result.report);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_TRUE(report.IsObject());
  EXPECT_FALSE(report["accepted"].GetBool());
  EXPECT_EQ(report["commits"].Size(), 0u);
  EXPECT_EQ(result.placed.floorplan.components.size(), cells);
  EXPECT_NEAR(ps(*result.timing, result.timing->wns), ps(before, before.wns), 1e-6);
}

TEST_F(Resize_engine, PolishSwapsTheLateSignalOntoTheFasterInput) {
  // Two NAND2s, each with a late signal from an inverter chain and an early one
  // from the port, mirrored: whichever input pin is the faster one, one of the
  // gates has its late signal on the slower pin. A swap adds no cell or area.
  const auto nand = [&](const std::string& name, hhds::Pin_class a, hhds::Pin_class b) {
    auto io = source.find_io("sky130_fd_sc_hd__nand2_1");
    if (!io) {
      io = source.create_io("sky130_fd_sc_hd__nand2_1");
      io->add_input("A", 0);
      io->set_bits("A", 1);
      io->add_input("B", 1);
      io->set_bits("B", 1);
      io->add_output("Y", 0);
      io->set_bits("Y", 1);
    }
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(io);
    n.set_name(name);
    n.create_sink_pin("A").connect_driver(a);
    n.create_sink_pin("B").connect_driver(b);
    auto out = n.create_driver_pin("Y");
    gu::set_bits(out, 1);
    return out;
  };
  const auto chain = [&](const std::string& prefix) {
    auto p = graph->get_input_pin("a");
    for (unsigned i = 0; i < 8; ++i) {
      p = gate("sky130_fd_sc_hd__inv_1", prefix + std::to_string(i), p);
    }
    return p;
  };
  output("y", 0, gate("sky130_fd_sc_hd__inv_1", "end0", nand("n0", chain("ca"), graph->get_input_pin("a"))));
  output("y1", 1, gate("sky130_fd_sc_hd__inv_1", "end1", nand("n1", graph->get_input_pin("a"), chain("cb"))));
  auto placed = place(*graph, flat, options);
  const auto probe = timing(placed);
  const double worst = std::max(probe.at_pin("y").arrival.value_or(0), probe.at_pin("y1").arrival.value_or(0)) * probe.time_unit_ps;
  ASSERT_GT(worst, 100);
  session.reset();
  period_ns = (worst - 5) / 1000;
  const auto before = timing(placed);
  ASSERT_LT(ps(before, before.wns), 0);
  options.resize_pin_swap = true;
  const auto cells = placed.floorplan.components.size();
  auto result = polish_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  SCOPED_TRACE(result.report);
  const auto after = timing(result.placed);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_TRUE(report.IsObject());
  EXPECT_GT(report["plan"]["opt_in"]["swap"]["accepted"].GetUint(), 0u);
  EXPECT_TRUE(report["accepted"].GetBool());
  EXPECT_EQ(result.placed.floorplan.components.size(), cells);
  EXPECT_GE(ps(after, after.wns), ps(before, before.wns) - 1e-3);
  EXPECT_GE(ps(after, after.tns), ps(before, before.tns) - 1e-3);
  EXPECT_NEAR(after.area, before.area, 1e-9);
  // Each NAND still reads one chain and the port: only the pins traded places.
  unsigned swapped = 0;
  for (auto n : result.placed.graph->body().nodes()) {
    if (n.get_name() != "n0" && n.get_name() != "n1") {
      continue;
    }
    const auto a = n.get_sink_pin("A").get_driver_pin(), b = n.get_sink_pin("B").get_driver_pin();
    const bool a_port = a.get_master_node().is_input_node(), b_port = b.get_master_node().is_input_node();
    EXPECT_NE(a_port, b_port) << n.get_name();
    swapped += (n.get_name() == "n0") == a_port;
  }
  EXPECT_GT(swapped, 0u);
}

TEST_F(Resize_engine, PolishClonesTheDriverOfASpreadNetForItsFarSinks) {
  // One weak inverter at the left edge drives four leaves beside it and four
  // 200 um away. A copy next to the far leaves takes their load off the original.
  options.resistance_ohm_um = 10;
  options.capacitance_ff_um = .5;
  auto pre = gate("sky130_fd_sc_hd__buf_1", "pre", graph->get_input_pin("a"));
  auto g = gate("sky130_fd_sc_hd__inv_1", "g", pre);
  for (unsigned i = 0; i < 8; ++i) {
    output(i == 0 ? std::string("y") : "y" + std::to_string(i), i, gate("sky130_fd_sc_hd__inv_1", "leaf" + std::to_string(i), g));
  }
  output("tap", 8, gate("sky130_fd_sc_hd__inv_1", "tap_inv", pre));
  auto initial = place(*graph, flat, options);
  constexpr int64_t x_right = 200000;
  auto frame = initial.floorplan;
  const auto site = frame.rows.front().site;
  frame.rows.clear();
  frame.die = {0, 0, static_cast<double>(x_right + 8740), 27200};
  for (unsigned i = 0; i < 10; ++i) {
    frame.rows.push_back({"ROW_" + std::to_string(i), site, 0, i * 2720, static_cast<unsigned>((x_right + 8740) / 460), 460, Ann_place::Orientation::N});
  }
  for (auto& c : frame.components) {
    c.place.status = Ann_place::Status::PLACED;
    c.place.orientation = Ann_place::Orientation::N;
    const std::string name(c.name.view());
    const bool far = name.starts_with("leaf") && name.back() >= '4';
    const unsigned row = name.starts_with("leaf") ? (name.back() - '0') % 4 : name == "pre" ? 4u : 5u;
    c.place.x = far ? x_right : name.starts_with("leaf") ? 4600 : 460;
    c.place.y = row * 2720;
  }
  for (auto& t : frame.terminals) {
    t.status = Ann_place::Status::FIXED;
    t.x = 0;
    t.y = 0;
  }
  options.previous = std::make_shared<physical::Floorplan>(frame);
  auto placed = place(*graph, stretched, options);
  options.previous.reset();
  const auto probe = timing(placed);
  const double worst = probe.at_pin("y").arrival.value_or(0) * probe.time_unit_ps;
  ASSERT_GT(worst, 50);
  session.reset();
  period_ns = (worst - 20) / 1000;
  const auto before = timing(placed);
  ASSERT_LT(ps(before, before.wns), 0);
  options.resize_clone = true;
  // The two loads on pre fill a reset branch, even though PCRS treats the
  // path as data for timing. A third load from cloning g must be refused.
  placed.prects.reset_is_data = true;
  placed.prects.reset_pins.insert("pre:X");
  options.reset_fanout = 2;
  auto limited = polish_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  EXPECT_EQ(count(limited.placed, "__place_clone_g"), 0u) << limited.report;
  placed = std::move(limited.placed);
  options.reset_fanout = 3;
  auto result = polish_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  SCOPED_TRACE(result.report);
  const auto after = timing(result.placed);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_TRUE(report.IsObject());
  EXPECT_GT(report["plan"]["opt_in"]["clone"]["accepted"].GetUint(), 0u);
  EXPECT_TRUE(report["accepted"].GetBool());
  EXPECT_GT(count(result.placed, "__place_clone_g"), 0u);
  EXPECT_GE(ps(after, after.wns), ps(before, before.wns) - 1e-3);
  EXPECT_GT(ps(after, after.tns), ps(before, before.tns));
  // Every leaf is driven by g or by a copy of g, and every copy reads g's input
  // (each output is two inversions of a, so equivalent() does not apply).
  for (auto n : result.placed.graph->body().nodes()) {
    const std::string name(n.get_name());
    if (name.starts_with("leaf")) {
      const auto d = n.get_sink_pin("A").get_driver_pin().get_master_node();
      EXPECT_TRUE(d.get_name() == "g" || d.get_name().starts_with("__place_clone_g")) << name;
    } else if (name.starts_with("__place_clone_g")) {
      EXPECT_EQ(n.get_subnode_io()->get_name(), "sky130_fd_sc_hd__inv_1");
      EXPECT_EQ(n.get_sink_pin("A").get_driver_pin().get_master_node().get_name(), "pre");
    }
  }
}

TEST_F(Resize_engine, PolishAreaRecoveryDownsizesOnlyWithAWideMargin) {
  // An oversized driver of one nearby load on a short path is down-sized; the
  // critical chain keeps its cells, and setup never gets worse.
  add_variant("sky130_fd_sc_hd__buf_1", "sky130_fd_sc_hd__buf_8", 11.26, 2.760);
  auto p = graph->get_input_pin("a");
  for (unsigned i = 0; i < 12; ++i) {
    p = gate("sky130_fd_sc_hd__inv_1", "c" + std::to_string(i), p);
  }
  output("y", 0, gate("sky130_fd_sc_hd__inv_1", "chain_end", p));
  auto big = gate("sky130_fd_sc_hd__buf_8", "big", graph->get_input_pin("a"));
  output("y1", 1, gate("sky130_fd_sc_hd__inv_1", "leaf", big));
  auto initial = place(*graph, flat, options);
  auto frame = initial.floorplan;  // big and its load side by side: a short net
  const auto& row = frame.rows.front();
  for (auto& c : frame.components) {
    if (c.name == "big" || c.name == "leaf") {
      c.place.x = row.x + (c.name == "big" ? 920 : 920 * 4);
      c.place.y = row.y;
      c.place.orientation = row.orientation;
    }
  }
  options.previous = std::make_shared<physical::Floorplan>(frame);
  auto placed = place(*graph, stretched, options);
  options.previous.reset();
  const auto probe = timing(placed);
  const double chain = probe.at_pin("y").arrival.value_or(0) * probe.time_unit_ps;
  session.reset();
  period_ns = (chain + 40) / 1000;
  const auto before = timing(placed);
  options.resize_area_recovery = true;
  auto result = polish_placed(std::move(placed), options, [&](const Result& r) { return timing(r); });
  SCOPED_TRACE(result.report);
  const auto after = timing(result.placed);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_TRUE(report.IsObject());
  EXPECT_GT(report["plan"]["opt_in"]["area_recovery"]["downsized"].GetUint(), 0u);
  EXPECT_TRUE(report["accepted"].GetBool());
  EXPECT_LT(after.area, before.area);
  EXPECT_GE(ps(after, after.wns), ps(before, before.wns) - 1e-3);
  for (auto n : result.placed.graph->body().nodes()) {
    if (n.get_name() == "big") {
      EXPECT_EQ(n.get_subnode_io()->get_name(), "sky130_fd_sc_hd__buf_1");
    }
  }
  equivalent(result.placed);
}

TEST_F(Resize_engine, OtherMastersMoveNoCell) {
  add_variant("sky130_fd_sc_hd__buf_1", "sky130_fd_sc_hd__buf_8", 11.26, 2.760);
  auto first = gate("sky130_fd_sc_hd__buf_8", "first", graph->get_input_pin("a"));
  output("y", 0, gate("sky130_fd_sc_hd__inv_1", "leaf", gate("sky130_fd_sc_hd__buf_8", "big", first)));
  auto placed = place(*graph, flat, options);
  const auto component = [](const Result& r, std::string_view name) -> const physical::Component& {
    return *std::ranges::find_if(r.floorplan.components, [&](const auto& c) { return c.name == name; });
  };
  const auto before = timing(placed);
  for (const bool legal : {true, false}) {
    placed.cells_legal = legal;
    auto library = std::make_shared<hhds::GraphLibrary>();
    auto edited = copy_with_callees(*library, *placed.graph);
    const auto weaker = library->create_io("sky130_fd_sc_hd__buf_1");
    weaker->add_input("A", 0);
    weaker->set_bits("A", 1);
    weaker->add_output("X", 0);
    weaker->set_bits("X", 1);
    for (auto n : edited->body().nodes()) {
      if (n.get_name() == "big" || n.get_name() == "first") {
        n.set_subnode(weaker);
      }
    }
    const auto smaller = with_masters(placed, library, edited, options);
    EXPECT_EQ(count(placed, "big"), 1u);
    const auto was = component(placed, "big").place, now = component(smaller, "big").place;
    EXPECT_LT(now.width, was.width);
    EXPECT_EQ(now.y, was.y);
    EXPECT_EQ(now.x, legal ? was.x : was.x + (was.width - now.width) / 2);
    EXPECT_EQ(component(smaller, "leaf").place.x, component(placed, "leaf").place.x);
    EXPECT_EQ(component(smaller, "big").macro, "sky130_fd_sc_hd__buf_1");
    EXPECT_EQ(component(placed, "big").macro, "sky130_fd_sc_hd__buf_8");
    // The parasitics follow: every net is there and the timer accepts them.
    EXPECT_EQ(smaller.parasitics->nets.size(), placed.parasitics->nets.size());
    const auto after = timing(smaller);
    EXPECT_LT(after.area, before.area);
    EXPECT_TRUE(after.wns);
    equivalent(smaller);
    // One pin asks for the cell that drives its net, and only this cell is as it was.
    EXPECT_EQ(return_masters(placed, *edited, [](const Pin_label& pin) { return pin == Pin_label("leaf:A"); }), 1u);
    const auto partly = with_masters(placed, library, edited, options);
    EXPECT_EQ(component(partly, "big").macro, "sky130_fd_sc_hd__buf_8");
    EXPECT_EQ(component(partly, "big").place.x, was.x);
    EXPECT_EQ(component(partly, "first").macro, "sky130_fd_sc_hd__buf_1");
    EXPECT_GT(timing(partly).area, after.area);
  }
}

TEST_F(Resize_engine, OtherMastersBesideAnEstimatedMemory) {
  add_variant("sky130_fd_sc_hd__buf_1", "sky130_fd_sc_hd__buf_8", 11.26, 2.760);
  const auto big = gate("sky130_fd_sc_hd__buf_8", "big", graph->get_input_pin("a"));
  output("y", 0, gate("sky130_fd_sc_hd__buf_1", "leaf", big));
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  mem.set_name("ram");
  gu::Placement_block::set(mem, "ram");
  for (const unsigned pid : {1, 9, 6, 4, 7, 10}) {  // a read port for 1 bit x 1 entry
    mem.create_sink_pin(pid).connect_driver(gu::create_const(*graph, *Dlop::create_integer(1)));
  }
  mem.create_sink_pin(0).connect_driver(big);
  mem.create_sink_pin(2).connect_driver(graph->get_input_pin("a"));
  const auto placed = place(*graph, flat, options);
  auto library = std::make_shared<hhds::GraphLibrary>();
  auto edited = copy_with_callees(*library, *placed.graph);
  for (auto n : edited->body().nodes()) {
    if (n.get_name() == "big") {
      n.set_subnode(library->find_io("sky130_fd_sc_hd__buf_1"));
    }
  }
  const auto smaller = with_masters(placed, library, edited, options);
  EXPECT_EQ(return_crowded_masters(placed, *edited, options), 0u);
  EXPECT_EQ(resized_cells(placed, *edited, options).wider, 0u);
  auto checked = smaller;
  size_t moves = 0;
  EXPECT_FALSE(legroute_failure(realized_frame_plan(checked, options, moves), false).density_full_gcells);
  const auto net = [](const Result& r) { return *std::ranges::find(r.parasitics->nets, Pin_label("big:X"), [](const auto& n) { return n.driver; }); };
  const auto was = net(placed), now = net(smaller);
  ASSERT_EQ(now.nodes.size(), was.nodes.size());
  EXPECT_TRUE(std::ranges::any_of(now.nodes, [](const auto& n) { return n.pin == Pin_label("ram:in_0[0]"); }));
  EXPECT_NEAR(now.wire_length_um, was.wire_length_um, 3);  // the driver is as far from the memory as before
}

// The options of a run with only this technology.
Options options_with(const physical::Technology& tech) {
  Options options;
  options.liberty = std::string(std::getenv("TEST_TMPDIR")) + "/none.lib";
  std::ofstream(options.liberty) << "library(none) {}\n";
  auto technology = std::make_shared<Technology>(options.lefs, options.liberty, options.tie_masters);
  technology->lef = tech;
  options.technology_cache = technology;
  return options;
}

// A netlist without connections of its own: only the names and the masters of its cells count here, and the frame has the nets.
class Edited_masters {
public:
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph = library.create_io("top")->create_graph();
  Result placed;

  void cell(const std::string& name, const std::string& master) {
    auto io = library.find_io(master);
    if (!io) {
      io = library.create_io(master);
      io->add_input("A", 1);
      io->add_output("Y", 2, master.starts_with("reg"));  // a register starts a path of its own
    }
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(io);
    node.set_name(name);
    placed.floorplan.components.push_back({name, master, {}});
    nodes_[name] = node;
  }
  void net(std::vector<physical::Connection> pins) {
    placed.floorplan.nets.push_back({"n" + std::to_string(placed.floorplan.nets.size()), std::move(pins), {}, "SIGNAL"});
  }
  // The cells that a call gives back when these have another master before.
  std::set<std::string> returned(const std::set<std::string>& changed, const std::function<size_t(hhds::Graph&)>& call, const std::string& other = "other") {
    const auto io = library.find_io(other) ? library.find_io(other) : library.create_io(other);
    for (const auto& name : changed) {
      nodes_.at(name).set_subnode(io);
    }
    const auto count = call(*graph);
    std::set<std::string> back;
    for (const auto& name : changed) {
      auto& node = nodes_.at(name);
      const auto& was = std::ranges::find(placed.floorplan.components, std::string_view(name), [](const auto& c) { return c.name.view(); })->macro;
      if (node.get_subnode_io()->get_name() == was.view()) {
        back.insert(name);
      } else {
        node.set_subnode(library.find_io(was.view()));
      }
    }
    EXPECT_EQ(count, back.size());
    return back;
  }

private:
  std::map<std::string, hhds::Node_class> nodes_;
};

TEST(ReturnedMasters, AreTheNearestInFrontOfAPinThatGotWorse) {
  // a -> g0 -> g1 -> g2 -> r -> g3 -> y, and g0 drives `side` too.
  Edited_masters n;
  for (const auto* name : {"g0", "side", "g1", "g2", "r", "g3"}) {
    n.cell(name, std::string_view(name) == "r" ? "reg" : "gate");
  }
  n.net({
      {"PIN", "a"},
      { "g0", "A"}
  });
  n.net({
      {  "g0", "Y"},
      {  "g1", "A"},
      {"side", "A"}
  });
  n.net({
      {"g1", "Y"},
      {"g2", "A"}
  });
  n.net({
      {"g2", "Y"},
      { "r", "A"}
  });
  n.net({
      { "r", "Y"},
      {"g3", "A"}
  });
  n.net({
      { "g3", "Y"},
      {"PIN", "y"}
  });
  using Names = std::set<std::string>;
  const auto back = [&](const Names& changed, const Names& spoiled, bool whole_cones = false) {
    return n.returned(changed, [&](hhds::Graph& edited) {
      return return_masters(n.placed, edited, [&](const Pin_label& pin) { return spoiled.contains(std::string(pin.str())); }, whole_cones);
    });
  };
  EXPECT_EQ(back({"g0", "g2"}, {"r:A"}), Names{"g2"});          // it drives the net of the pin
  EXPECT_EQ(back({"g0"}, {"r:A"}), Names{"g0"});                // two gates further up
  EXPECT_EQ(back({"side"}, {"r:A"}), Names{"side"});            // a load on the way
  EXPECT_EQ(back({"g0", "g1", "side"}, {"r:A"}), Names{"g1"});  // no farther than the nearest
  EXPECT_EQ(back({"g0", "g1", "side", "g3"}, {"r:A"}, true), (Names{"g0", "g1", "side"}));
  EXPECT_EQ(back({"g3"}, {"g3:Y"}), Names{"g3"});
  EXPECT_EQ(back({"g0", "g1", "g3"}, {"g2:A", "y"}), (Names{"g1", "g3"}));  // each pin has a search of its own
  EXPECT_EQ(back({"g0", "g1"}, {"g1:A", "r:A"}), (Names{"g0", "g1"}));
  // Nothing in front of the pin: the search ends at the register, and every second cell goes back. Without a pin too.
  EXPECT_EQ(back({"g0", "g1", "g2"}, {"g3:A"}, true), (Names{"g0", "g2"}));
  EXPECT_EQ(back({"g0", "g1"}, {}), Names{"g0"});
  EXPECT_EQ(back({}, {"r:A"}), Names{});
}

TEST(ReturnedMasters, FitTheFreeSitesAndTheGrowthAllowance) {
  Legroute_test_frame f;
  for (const auto& [name, width] : {
           std::pair{"narrow", .1},
           std::pair{  "gate", .2},
           std::pair{ "other", .4}
  }) {
    auto& macro = f.tech.macros[name] = f.tech.macros.at("inv");
    macro.width = width;
  }
  auto options = options_with(f.tech);

  Edited_masters n;
  auto& frame = n.placed.floorplan;
  frame.dbu = f.fp.dbu;
  frame.die = f.fp.die;
  frame.tracks = f.fp.tracks;
  for (const auto* name : {"g0", "g1", "g2", "g3"}) {
    n.cell(name, "gate");
    auto& place = frame.components.back().place;
    place = {500, 0, 200, 250};
    place.status = Ann_place::Status::PLACED;
  }
  hhds::GraphLibrary before;
  n.placed.graph = copy_with_callees(before, *n.graph);
  using Names = std::set<std::string>;
  const Names all{"g0", "g1", "g2", "g3"};
  const auto crowded = [&](const std::string& other = "other") {
    return n.returned(all, [&](hhds::Graph& edited) { return return_crowded_masters(n.placed, edited, options); }, other);
  };
  EXPECT_EQ(crowded(), Names{});                        // nothing tells the room
  options.legroute_options.retained_tile_width = 2000;  // one gcell holds the row below
  const auto sites = [&](int count) {
    frame.rows = {
        {"row", "site", 0, 0, count, 50, Ann_place::Orientation::N}
    };
  };
  sites(16 + 9);  // the cells take 16 sites, and each wider one 4 more
  EXPECT_EQ(crowded(), (Names{"g2", "g3"}));
  sites(16);
  EXPECT_EQ(crowded(), all);
  EXPECT_EQ(crowded("narrow"), Names{});
  // What the placement holds in place takes its sites too.
  sites(16 + 9);
  frame.components.push_back(frame.components.front());
  frame.components.back().name = "fixed";
  frame.components.back().place.status = Ann_place::Status::FIXED;
  EXPECT_EQ(crowded(), (Names{"g1", "g2", "g3"}));
  frame.components.pop_back();

  // Each wider cell adds a quarter of the area.
  const auto unfunded = [&](const std::string& other = "other") {
    return n.returned(all, [&](hhds::Graph& edited) { return return_unfunded_masters(n.placed, edited, options); }, other);
  };
  EXPECT_EQ(unfunded(), Names{});  // there is no budget
  options.growth_budget = std::make_shared<Growth_budget>();
  options.growth_budget->baseline = physical_size(*n.placed.graph, f.tech);
  options.growth_budget->fraction = 0;
  options.growth_budget->electrical_fraction = .5;
  EXPECT_EQ(unfunded(), (Names{"g0", "g2"}));
  options.growth_budget->electrical_fraction = 0;
  EXPECT_EQ(unfunded(), all);
  options.growth_budget->baseline.area_um2 /= 2;  // spent already, but these only give some back
  EXPECT_EQ(unfunded("narrow"), Names{});
  EXPECT_EQ(n.returned(all,
                       [&](hhds::Graph& edited) {
                         const auto wider = resized_cells(n.placed, edited, options);
                         EXPECT_EQ(std::pair(wider.cells, wider.wider), std::pair(size_t{4}, size_t{4}));
                         return size_t{0};
                       }),
            Names{});
}

TEST(OtherMasters, LeaveACellOfTwoRowsOnItsSites) {
  Legroute_test_frame f(40, 2);
  for (const auto& [name, width, rows] : {
           std::tuple{ "slim", .1, 1},
           std::tuple{  "low", .2, 1},
           std::tuple{"slim2", .1, 2},
           std::tuple{ "tall", .2, 2},
           std::tuple{"wide2", .4, 2}
  }) {
    auto& macro = f.tech.macros[name] = f.tech.macros.at("inv");
    macro.width = width;
    macro.height *= rows;
  }
  auto options = options_with(f.tech);
  options.resistance_ohm_um = options.capacitance_ff_um = 1;
  Edited_masters n;
  auto& frame = n.placed.floorplan;
  frame.dbu = f.fp.dbu;
  frame.die = f.fp.die;
  frame.rows = f.fp.rows;
  const auto cell = [&](const std::string& name, const std::string& master, int64_t x) {
    n.cell(name, master);
    frame.components.back().place = f.fp.components[f.cell(master, x, 0)].place;
  };
  cell("left", "tall", 100);  // four sites, and three to the next cell
  cell("right", "tall", 450);
  cell("low", "low", 700);  // before the other cells of one row have their sites
  hhds::GraphLibrary before;
  n.placed.graph = copy_with_callees(before, *n.graph);
  n.placed.parasitics = std::make_shared<physical::Parasitics>();
  using Names = std::set<std::string>;
  const auto back = [&](const std::string& other) {
    return n.returned({"left", "right"}, [&](hhds::Graph& edited) { return return_misplaced_masters(n.placed, edited, options); }, other);
  };
  EXPECT_EQ(back("wide2"), Names{"left"});
  EXPECT_EQ(back("slim2"), Names{});

  auto library = std::make_shared<hhds::GraphLibrary>();
  auto edited = copy_with_callees(*library, *n.placed.graph);
  const auto slim = library->create_io("slim"), slim2 = library->create_io("slim2"), wide2 = library->create_io("wide2");
  for (auto node : edited->body().nodes()) {
    node.set_subnode(node.get_name() == "low" ? slim : node.get_name() == "left" ? slim2 : wide2);
  }
  const auto other = with_masters(n.placed, library, edited, options);
  const auto& cells = other.floorplan.components;
  EXPECT_EQ(std::pair(cells[0].place.x, cells[0].place.width), std::pair(int64_t{100}, int64_t{100}));
  EXPECT_EQ(std::pair(cells[1].place.x, cells[1].place.width), std::pair(int64_t{450}, int64_t{400}));
  EXPECT_EQ(std::pair(cells[2].place.x, cells[2].place.width), std::pair(int64_t{750}, int64_t{100}));  // keeps its center
}

TEST_F(Resize_engine, LegacyEngineStaysSelectable) {
  options.resize_engine = "legacy";
  add_variant("sky130_fd_sc_hd__buf_1", "sky130_fd_sc_hd__buf_8", 11.26, 2.760);
  auto big = gate("sky130_fd_sc_hd__buf_8", "big", graph->get_input_pin("a"));
  output("y", 0, gate("sky130_fd_sc_hd__inv_1", "leaf", big));
  auto placed = place(*graph, flat, options);
  const auto before = timing(placed);
  auto result = repair_buffers(std::move(placed), options, [&](const Result& r) { return timing(r); }, Repair_scope::sizing, before);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_TRUE(report.IsObject());
  EXPECT_FALSE(report.HasMember("engine"));
  EXPECT_TRUE(report.HasMember("trials"));
}
}  // namespace
}  // namespace livehd::placement
