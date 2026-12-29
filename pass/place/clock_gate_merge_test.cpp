// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <utility>

#include "core/file_utils.hpp"
#include "gtest/gtest.h"
#include "inou/lefdef/mapped_graph.hpp"
#include "node_util.hpp"
#include "pass/timing/physical_rank.hpp"
#include "placement_technology.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "repair.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
namespace {
// The cells of the test library (inou/lefdef/tests/data) that the netlists below are made of.
constexpr const char *buffer_master = "sky130_fd_sc_hd__buf_1", *inverter_master = "sky130_fd_sc_hd__inv_1", *nand_master = "sky130_fd_sc_hd__nand2_1",
                     *latch_master = "sky130_fd_sc_hd__dlxtn_1", *flop_master = "sky130_fd_sc_hd__dfxtp_1", *gate_master = "sky130_fd_sc_hd__dlclkp_1";
class ClockGateMerge : public ::testing::Test {
protected:
  Options opts;
  std::vector<std::string> macro_libraries;
  void SetUp() override {
    const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR"));
    const std::string data = "inou/lefdef/tests/data/sky130hd";
    const auto splice = [&](const std::string& extension, const std::string& trailer) {
      auto base = file_utils::read_file(data + extension).value();
      base.insert(base.rfind(trailer), file_utils::read_file(data + "_seq" + extension + ".fragment").value());
      const auto path = root / ("cells" + extension);
      std::ofstream(path) << base;
      return path.string();
    };
    opts.output_dir = root.string();
    opts.liberty = splice(".lib", "}");
    opts.lefs = {data + ".tlef", splice(".lef", "END LIBRARY")};
    opts.tech_rc_file = (root / "wire.tcl").string();
    std::ofstream(opts.tech_rc_file) << "set_wire_rc -signal -layer met2\nset_wire_rc -clock -layer met3\n";
  }
  struct Run {
    Result placed;
    std::set<std::string> buffers;
    rapidjson::Document report;
    timing::fast::Physical_ranker::Options timing;
  };
  // The report, or only what it says about the trees: without the counts of what a trial kept from the ones before it.
  static std::string text_of(const Run& run, bool counts) {
    rapidjson::Document report;
    report.CopyFrom(run.report, report.GetAllocator());
    if (const auto search = report.FindMember("useful_skew"); !counts && search != report.MemberEnd() && search->value.IsObject()) {
      for (const char* count : {"incremental_trials", "full_evaluations", "grouping_reuses", "trunk_fit_reuses", "trunk_fits"}) {
        search->value.RemoveMember(count);
      }
    }
    rapidjson::StringBuffer text;
    rapidjson::Writer writer(text);
    report.Accept(writer);
    return text.GetString();
  }
  // Every tree is built with trials that keep what they do not change, with trials that start from nothing, and with a second thread.
  Run build(const physical::Floorplan& fp, double period, unsigned trials, double fraction = .05, const std::string& extra_sdc = {},
            const std::map<std::string, std::string>& colors = {}, const std::string& history = {}, const std::string& waveform = {}) {
    const auto once = [&](bool incremental, int threads) {
      opts.clock_incremental_trials = incremental;
      opts.threads = threads;
      return build_once(fp, period, trials, fraction, extra_sdc, colors, history, waveform);
    };
    auto run = once(true, 1);
    const auto whole = once(false, 1), threads = once(true, 2);
    EXPECT_EQ(text_of(whole, false), text_of(run, false));
    if (whole.report.HasMember("useful_skew")) {
      EXPECT_EQ(whole.report["useful_skew"]["incremental_trials"].GetUint(), 0u);
    }
    EXPECT_EQ(text_of(threads, true), text_of(run, true));
    for (const auto* other : {&whole, &threads}) {
      EXPECT_EQ(other->buffers, run.buffers);
      EXPECT_EQ(other->placed.floorplan.components, run.placed.floorplan.components);
      EXPECT_EQ(other->placed.floorplan.nets, run.placed.floorplan.nets);
    }
    return run;
  }
  Run build_once(physical::Floorplan fp, double period, unsigned trials, double fraction, const std::string& extra_sdc,
                 const std::map<std::string, std::string>& colors, const std::string& history, const std::string& waveform) {
    const auto& tech = opts.technology();
    Run out;
    auto& result = out.placed;
    result.fp_library = std::make_shared<hhds::GraphLibrary>();
    result.graph = physical::mapped_graph(*result.fp_library, fp, tech.lef);
    if (!colors.empty()) {
      for (auto node : result.graph->body().nodes()) {
        if (auto it = colors.find(std::string(node.get_name())); it != colors.end()) {
          graph_util::Color_group::set(node, it->second);
        }
      }
    }
    result.prects = prects_library(tech.cells);
    result.prects.clock_ports.insert("io_aclk");
    for (const auto& t : fp.terminals) {
      result.pin_locations[t.name] = {t.x, t.y};
    }
    for (const auto& c : fp.components) {
      const auto& m = tech.lef.macros.at(c.macro);
      for (const auto& [name, p] : m.pins) {
        if (p.use == "POWER" || p.use == "GROUND") {
          continue;
        }
        const auto [x, y] = placement_pin_offset(m, name, c.place.orientation, fp.dbu);
        result.pin_locations[physical::connection_label({c.name, name})] = {c.place.x + x, c.place.y + y};
      }
    }
    std::string sdc = std::string("create_clock -name io_aclk -period ") + std::to_string(period) + waveform
        + " [get_ports io_aclk]\nset_input_delay -clock io_aclk 2 [get_ports {en d0 d1 d2 d3 d4 d5 d6 d7}]\n"
          "set_output_delay -clock io_aclk 2 [all_outputs]\n";
    sdc += extra_sdc;
    timing::fast::Physical_ranker::Options timing;
    timing.liberty_texts = {tech.cells.contents};
    for (const auto& path : macro_libraries) {
      timing.liberty_texts.front() += "\n" + file_utils::read_file(path).value();
    }
    timing.sdc_text = sdc;
    out.timing = timing;
    opts.clock_gate_merge_trials = trials;
    opts.clock_skew_period_fraction = fraction;
    result.floorplan = std::move(fp);
    auto tree = build_clock_handoff(result, opts, macro_libraries, sdc, std::make_unique<timing::fast::Physical_ranker>(std::move(timing)), history);
    out.buffers = std::move(tree.buffers);
    size_t clock_nets = 0;
    for (const auto& net : result.floorplan.nets) {
      const auto drivers = std::ranges::count_if(net.connections, [&](const auto& pin) { return tree.drivers.contains({pin.instance, pin.pin}); });
      EXPECT_EQ(drivers, net.use == "CLOCK" ? 1 : 0) << net.name.str();
      clock_nets += net.use == "CLOCK";
    }
    EXPECT_EQ(clock_nets, tree.drivers.size());
    out.report.Parse(file_utils::read_file((std::filesystem::path(opts.output_dir) / "pcrs_clock.json").string()).value().c_str());
    return out;
  }
  static physical::Floorplan pair() { return physical::read_def("pass/place/tests/clock_gate_pair.def"); }
  // The compact platform fixture contains one buffer. Add a second characterized
  // size so that a launch or a trunk has a physically realizable timing move.
  void add_fast_buffer(const std::string& width) {
    auto lib = file_utils::read_file(opts.liberty).value();
    lib.insert(lib.rfind('}'), R"lib(cell(clock_fast) { area : 5.0;
    pin(A) { direction : input; capacitance : 0.002103; }
    pin(X) { direction : output; function : "A"; max_capacitance : 0.13;
      timing() { related_pin : "A"; timing_sense : positive_unate;
        cell_rise(scalar) { values("0.005"); } cell_fall(scalar) { values("0.005"); }
        rise_transition(scalar) { values("0.005"); } fall_transition(scalar) { values("0.005"); }
      }
    }
  })lib");
    auto lef = file_utils::read_file(opts.lefs.at(1)).value();
    const std::string master = buffer_master;
    const auto start = lef.find("MACRO " + master);
    ASSERT_NE(start, std::string::npos);
    auto extra = lef.substr(start, lef.find("END " + master, start) + 4 + master.size() - start);
    for (size_t i = 0; (i = extra.find(master, i)) != std::string::npos;) {
      extra.replace(i, master.size(), "clock_fast");
    }
    const std::string size = "SIZE 1.380";
    ASSERT_NE(extra.find(size), std::string::npos);
    extra.replace(extra.find(size), size.size(), "SIZE " + width);
    lef.insert(lef.rfind("END LIBRARY"), extra + "\n");
    std::ofstream(opts.liberty) << lib;
    std::ofstream(opts.lefs.at(1)) << lef;
  }
  // Constrain a launch output and an independent hold input. The geographically
  // local gate copy has a measurable benefit on this pair with distributed RC.
  static constexpr auto copy_sdc
      = "set_output_delay -max -clock io_aclk 5 [get_ports q0]\n"
        "set_input_delay -min -clock io_aclk 1.5 [get_ports d3]\n";
  static physical::Floorplan copy_fixture() {
    auto fp = pair();
    for (int i = 8; i < 32; ++i) {
      const auto name = "r" + std::to_string(i);
      auto flop = fp.components.at(2 + i % 4);
      flop.name = name;
      flop.place.x = (11 + (i % 4) * 18) * 460;
      flop.place.y = (4 + (i - 8) / 4) * 2720;
      fp.components.push_back(flop);
      std::ranges::find(fp.nets, "g0", &physical::Net::name)->connections.push_back({name, "CLK"});
      std::ranges::find(fp.nets, "d" + std::to_string(i % 8), &physical::Net::name)->connections.push_back({name, "D"});
      auto port = fp.terminals.back();
      port.name = port.net = "q" + std::to_string(i);
      fp.terminals.push_back(port);
      fp.nets.push_back({
          port.net, {{"PIN", port.name}, {name, "Q"}}
      });
    }
    return fp;
  }
};
TEST_F(ClockGateMerge, MeasuresLeafStarAfterItsMembersAreLegalized) {
  const auto path = std::filesystem::path(opts.output_dir) / "pcrs_clock.json";
  std::ofstream(path) << R"({"networks":[{"branches":[{"leaf":true,"children":["a:CK","b:CK","c:CK"]},)"
                         R"({"leaf":false,"children":["clock_buffer"]}],"gate_leaf_sinks":["a:CK"]}]})";
  Result placed;
  placed.floorplan.dbu = 1000;
  placed.pin_locations = {
      {"a:CK",       {0, 0}},
      {"b:CK",    {4000, 0}},
      {"c:CK", {2000, 2000}}
  };
  record_final_clock_leaf_geometry(placed, opts.output_dir);
  placed.pin_locations.at("c:CK").second = 6000;
  record_final_clock_leaf_geometry(placed, opts.output_dir);
  rapidjson::Document report;
  report.Parse(file_utils::read_file(path.string()).value().c_str());
  const auto& network = report["networks"][0];
  const auto& leaf = network["branches"][0]["final_placement"];
  EXPECT_DOUBLE_EQ(leaf["center_x_um"].GetDouble(), 2);
  EXPECT_DOUBLE_EQ(leaf["center_y_um"].GetDouble(), 3);
  EXPECT_DOUBLE_EQ(leaf["star_wire_um"].GetDouble(), 13);
  EXPECT_DOUBLE_EQ(leaf["max_member_distance_um"].GetDouble(), 5);
  EXPECT_FALSE(network["branches"][1].HasMember("final_placement"));
  EXPECT_DOUBLE_EQ(network["final_placement"]["star_wire_um"].GetDouble(), 0);
}

TEST_F(ClockGateMerge, RecordsHowFarEachClockBufferMovedFromItsPlannedPose) {
  const auto path = std::filesystem::path(opts.output_dir) / "pcrs_clock.json";
  std::ofstream(path) << R"({"networks":[{"branches":[)"
                         R"({"instance":"buf0","leaf":true,"children":["a:CK"],"planned_x_dbu":1000,"planned_y_dbu":2000},)"
                         R"({"instance":"buf1","leaf":false,"children":["buf0"],"planned_x_dbu":5000,"planned_y_dbu":5000},)"
                         R"({"instance":"gone","leaf":false,"children":["buf1"],"planned_x_dbu":0,"planned_y_dbu":0}]}]})";
  Result placed;
  placed.floorplan.dbu = 1000;
  placed.pin_locations = {
      {"a:CK", {0, 0}}
  };
  placed.floorplan.components.push_back({"buf0", "BUF", {}});
  placed.floorplan.components.back().place.x = 1000 + 3000;  // 3 um right
  placed.floorplan.components.back().place.y = 2000 - 1000;  // 1 um down
  placed.floorplan.components.push_back({"buf1", "BUF", {}});
  placed.floorplan.components.back().place.x = 5000;
  placed.floorplan.components.back().place.y = 5000;  // did not move
  record_final_clock_leaf_geometry(placed, opts.output_dir);
  rapidjson::Document report;
  report.Parse(file_utils::read_file(path.string()).value().c_str());
  const auto& branches = report["networks"][0]["branches"];
  EXPECT_DOUBLE_EQ(branches[0]["moved_um"].GetDouble(), 4);
  EXPECT_DOUBLE_EQ(branches[1]["moved_um"].GetDouble(), 0);
  EXPECT_FALSE(branches[2].HasMember("moved_um"));  // a buffer the final netlist no longer has
  EXPECT_EQ(report["buffer_displacement"]["buffers_moved"].GetUint64(), 1u);
  EXPECT_DOUBLE_EQ(report["buffer_displacement"]["total_um"].GetDouble(), 4);
  EXPECT_DOUBLE_EQ(report["buffer_displacement"]["max_um"].GetDouble(), 4);
}
TEST_F(ClockGateMerge, AnInfeasibleDomainLeavesItsSinksOnTheNetAndIsReportedNotFatal) {
  // No clock driver can meet this transition: every domain is infeasible. The build still completes, the sinks keep their
  // original net, and the report names the reason for each domain instead of the run aborting.
  opts.clock_max_slew_ps = 0.001;
  const auto run = build(pair(), 10, 0);
  size_t infeasible = 0;
  for (const auto& network : run.report["networks"].GetArray()) {
    if (network.HasMember("infeasible")) {
      ++infeasible;
      EXPECT_TRUE(network["branches"].Empty());
      EXPECT_GT(std::string_view(network["infeasible"].GetString()).size(), 0u);
    }
  }
  EXPECT_GT(infeasible, 0u);
  EXPECT_TRUE(run.buffers.empty());
}
TEST_F(ClockGateMerge, RetainedGatePinsTheSourceCannotDriveJoinTheTree) {
  // Three latch clock gates fork at the clock port; each gate's clock pin is on the private net of one small buffer at
  // the die corner, so the three pins stay on that buffer (retained), 0.9 mm apart. That buffer cannot drive the wire even
  // without a tree ('no legal clock repeater chain from source'). The pins join the tree.
  auto fp = pair();
  fp.die = {0, 0, 1000000, 1000000};
  fp.rows.clear();
  for (int i = 0; i < 360; ++i) {
    fp.rows.push_back({"row" + std::to_string(i), "unithd", 0, i * 2720, 2100, 460, i % 2 ? physical::Orientation::FS : physical::Orientation::N});
  }
  const auto flop = fp.components.at(2);
  fp.components.clear();
  const auto place = [&](std::string name, std::string macro, int64_t x, int64_t y) {
    auto c = flop;
    c.name = name;
    c.macro = macro;
    c.place.x = x;
    c.place.y = y - y % 2720;
    c.place.orientation = (c.place.y / 2720) % 2 ? physical::Orientation::FS : physical::Orientation::N;
    fp.components.push_back(c);
  };
  std::erase_if(fp.nets, [](const physical::Net& n) { return !n.name.starts_with("d") && !n.name.starts_with("q") && n.name != "en"; });
  auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  for (auto& n : fp.nets) {
    std::erase_if(n.connections, [](const physical::Connection& c) { return c.instance != "PIN"; });
  }
  place("src", buffer_master, 10000, 10880);
  fp.nets.push_back({
      "io_aclk", {{"PIN", "io_aclk"}, {"src", "A"}}
  });
  fp.nets.push_back({"gck", {{"src", "X"}}});
  const std::array<std::pair<int64_t, int64_t>, 3> far{
      {{900000, 10880}, {10000, 900000}, {900000, 900000}}
  };
  for (int i = 0; i < 3; ++i) {
    const auto k = std::to_string(i);
    place("l" + k, latch_master, 20000 + 8000 * i, 16320);
    place("g" + k, nand_master, far[i].first, far[i].second);
    place("r" + k, flop_master, far[i].first + 4000, far[i].second);
    net("io_aclk").connections.push_back({"l" + k, "GATE_N"});
    net("gck").connections.push_back({"g" + k, "A"});
    net("en").connections.push_back({"l" + k, "D"});
    fp.nets.push_back({
        "e" + k, {{"l" + k, "Q"}, {"g" + k, "B"}}
    });
    fp.nets.push_back({
        "c" + k, {{"g" + k, "Y"}, {"r" + k, "CLK"}}
    });
    net("d" + k).connections.push_back({"r" + k, "D"});
    net("q" + k).connections.push_back({"r" + k, "Q"});
  }
  std::erase_if(fp.nets, [](const physical::Net& n) { return n.connections.size() < 2; });
  std::erase_if(fp.terminals, [&](const physical::Terminal& t) { return std::ranges::find(fp.nets, Name(t.net), &physical::Net::name) == fp.nets.end(); });
  const auto run = build(std::move(fp), 10, 0);
  ASSERT_EQ(run.report["discrete_clock_gates"].Size(), 3u);
  bool gated = false;
  for (const auto& network : run.report["networks"].GetArray()) {
    EXPECT_FALSE(network.HasMember("infeasible")) << network["source_net"].GetString() << ": " << network["infeasible"].GetString();
    if (network["source_net"] == "gck") {
      gated = true;
      EXPECT_FALSE(network["branches"].Empty());
    }
  }
  EXPECT_TRUE(gated);
}
TEST_F(ClockGateMerge, InfeasibleForkMovesOnlyTheMovableCellToAnElectricallyReachableSite) {
  auto fp = pair();
  fp.die.xh = 4'600'000;
  for (auto& row : fp.rows) {
    row.count = 10'000;
  }
  auto& gate = fp.components[0];
  auto& latch = fp.components[1];
  ASSERT_EQ(gate.name, "a");
  ASSERT_EQ(latch.name, "b");
  gate.macro = nand_master;
  gate.place.x = 4'140'000;
  latch.macro = latch_master;
  latch.place.status = physical::Status::FIXED;
  const auto fixed = latch.place;
  const auto far_x = gate.place.x;
  for (auto& net : fp.nets) {
    if (net.name == "io_aclk") {
      net.connections = {
          {"PIN", "io_aclk"},
          {  "a",       "A"},
          {  "b",  "GATE_N"}
      };
    } else if (net.name == "en") {
      net.connections = {
          {"PIN", "en"},
          {  "b",  "D"}
      };
    } else if (net.name == "g0") {
      net.connections.front() = {"a", "Y"};
      for (int i = 4; i < 8; ++i) {
        net.connections.push_back({"r" + std::to_string(i), "CLK"});
      }
    }
  }
  std::erase_if(fp.nets, [](const auto& net) { return net.name == "g1"; });
  fp.nets.push_back({
      "enable_latched", {{"b", "Q"}, {"a", "B"}}
  });
  ASSERT_TRUE(opts.clock_compact_gate_forks);  // on by default: the build fails or cuts the fork without it
  opts.accepted_chunk_plan = std::make_shared<const std::string>(R"({"chunks":[{"id":"core","box_dbu":[0,0,4600000,54400],"members":[]}]})");
  const auto run = build(std::move(fp), 10, 0);
  const auto& components = run.placed.floorplan.components;
  EXPECT_EQ(components[1].place.x, fixed.x);
  EXPECT_EQ(components[1].place.y, fixed.y);
  EXPECT_GT(components[0].place.x, fixed.x + 1000);
  EXPECT_LT(components[0].place.x, far_x);
  ASSERT_EQ(run.report["relocated_phase_cells"].Size(), 1u);
  EXPECT_STREQ(run.report["relocated_phase_cells"][0].GetString(), "a");
  for (const auto& network : run.report["networks"].GetArray()) {
    EXPECT_FALSE(network.HasMember("infeasible")) << network["source_net"].GetString();
  }
}

TEST_F(ClockGateMerge, RisingLaunchToInvertedCaptureUsesTheActualFallingEdge) {
  auto fp = pair();
  auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  fp.components.push_back({"phase", inverter_master, fp.components[2].place});
  std::erase(net("g0").connections, physical::Connection{"r0", "CLK"});
  net("io_aclk").connections.push_back({"phase", "A"});
  fp.nets.push_back({
      "opposite", {{"phase", "Y"}, {"r0", "CLK"}}
  });
  opts.clock_balance = true;
  opts.clock_time_inverted_capture = true;
  const std::string late = "set_input_delay -clock io_aclk 9 [get_ports d0]\n";
  const auto half = build(fp, 10, 0, .05, late);
  const auto short_high = build(fp, 10, 0, .05, late, {}, {}, " -waveform {0 3}");
  const auto& h = half.report["useful_skew"];
  const auto& s = short_high.report["useful_skew"];
  ASSERT_TRUE(h.HasMember("timed_inverted_captures"));
  ASSERT_TRUE(s.HasMember("timed_inverted_captures"));
  EXPECT_EQ(h["timed_inverted_captures"].GetUint64(), 1u);
  EXPECT_EQ(s["timed_inverted_captures"].GetUint64(), 1u);
  EXPECT_NEAR(h["unbalanced_setup_ps"].GetDouble() - s["unbalanced_setup_ps"].GetDouble(), 2000., .1);
  // Feedback from the inverted-clock flop launches on the opposite edge too.
  std::erase(net("d0").connections, physical::Connection{"r0", "D"});
  net("q0").connections.push_back({"r0", "D"});
  const auto feedback = build(std::move(fp), 10, 0);
  EXPECT_FALSE(feedback.report["useful_skew"].HasMember("timed_inverted_captures"));
}

TEST_F(ClockGateMerge, ASearchThatCannotRunSaysWhyInTheReport) {
  const auto run = build(pair(), 10, 2, .05, "set_clock_gating_check_nonsense 1 [get_ports en]\n");
  ASSERT_TRUE(run.report.HasMember("skipped_searches")) << "an unsupported SDC command must be reported";
  EXPECT_NE(std::string_view(run.report["skipped_searches"]["gate_merge"].GetString()).find("SDC"), std::string_view::npos);
  EXPECT_TRUE(run.report["gate_merge_trials"].Empty());
  const auto plain = build(pair(), 10, 0);
  EXPECT_FALSE(plain.report.HasMember("skipped_searches"));  // nothing was asked for
}
TEST_F(ClockGateMerge, ObservedEnableDutySelectsTheLowerCostLegalGate) {
  opts.clock_activity = {
      {"g0", .5},
      {"g1", .5}
  };
  const auto run = build(pair(), 10, 2);
  const auto& trials = run.report["gate_merge_trials"];
  ASSERT_EQ(trials.Size(), 2u);
  const auto& best = trials[0];
  EXPECT_STREQ(best["decision"].GetString(), "accepted");
  EXPECT_GT(best["normalized_cost_gain"].GetDouble(), trials[1]["normalized_cost_gain"].GetDouble());
  EXPECT_GT(best["saved_activity_weighted_cap_ff"].GetDouble(), 0.);
  EXPECT_GE(best["minimum_gating_slack_ps"].GetDouble(), 0.);
}

TEST_F(ClockGateMerge, SkipsBalanceWhenTheBaselineCannotScoreATrial) {
  opts.clock_balance = true;
  auto run = build(pair(), 10, 0, .05, "set_false_path -rise_from [get_ports en]\n");
  const auto& search = run.report["useful_skew"];
  EXPECT_STREQ(search["balance_decision"].GetString(), "unsupported_constraints");
  EXPECT_EQ(search["timed_plans"].GetUint(), 1u);
  EXPECT_FALSE(search.HasMember("balanced_setup_ps"));
  ASSERT_TRUE(search.HasMember("unsupported_checks"));
  EXPECT_TRUE(std::ranges::any_of(search["unsupported_checks"].GetArray(),
                                  [](const auto& reason) { return std::string_view(reason.GetString()).find("-rise_from") != std::string_view::npos; }));
}

TEST_F(ClockGateMerge, TheAutomaticBalanceIsForTreesThatNoCheckCanScore) {
  const std::string unscored = "set_false_path -rise_from [get_ports en]\n";
  opts.clock_balance = opts.clock_balance_unverified = true;
  const auto balanced = build(pair(), 10, 0, .05, unscored);
  opts.clock_balance = false;
  const auto automatic = build(pair(), 10, 0, .05, unscored);
  EXPECT_STREQ(automatic.report["useful_skew"]["balance_decision"].GetString(), "accepted_unverified");
  EXPECT_EQ(automatic.placed.floorplan.nets, balanced.placed.floorplan.nets);
  EXPECT_EQ(automatic.buffers, balanced.buffers);
  // Where timing can score the tree it stays as it was planned.
  const auto scored = build(pair(), 10, 0);
  opts.clock_balance_unverified = false;
  const auto plain = build(pair(), 10, 0);
  EXPECT_EQ(scored.report["useful_skew"]["timed_plans"].GetUint(), 1u);
  EXPECT_EQ(scored.placed.floorplan.nets, plain.placed.floorplan.nets);
  // Wanted arrivals ask for balancing.
  EXPECT_FALSE(opts.balances_clock());
  opts.clock_balance_unverified = true;
  EXPECT_FALSE(opts.balances_clock());
  opts.clock_arrival_targets["r0:CLK"] = {0., 25.};
  EXPECT_TRUE(opts.balances_clock());
}

TEST_F(ClockGateMerge, ALeafWithTimeToSpareBehindItWaitsForItsSlowPath) {
  // r6 is on the clock itself and the others are behind gates, so r6 captures first. Its input comes late.
  auto fp = pair();
  auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  std::erase(net("g1").connections, physical::Connection{"r6", "CLK"});
  net("io_aclk").connections.push_back({"r6", "CLK"});
  const auto arrival = [](const Run& run) {
    for (const auto& network : run.report["networks"].GetArray()) {
      for (const auto& leaf : network["branches"].GetArray()) {
        for (rapidjson::SizeType i = 0; leaf["leaf"].GetBool() && i < leaf["children"].Size(); ++i) {
          if (std::string_view(leaf["children"][i].GetString()) == "r6:CLK") {
            return leaf["estimated_sink_arrivals_ps"][i].GetDouble();
          }
        }
      }
    }
    return -1.;
  };
  const std::string late = "set_input_delay -max -clock io_aclk 10.15 [get_ports d6]\n";
  const auto plain = build(fp, 10, 0, .05, late);
  opts.clock_windows = true;
  const auto shared = build(fp, 10, 0, .05, late);
  const auto& search = shared.report["useful_skew"];
  EXPECT_STREQ(search["window_decision"].GetString(), "accepted");
  EXPECT_EQ(search["window_leaves"].GetUint(), 1u);
  EXPECT_GE(search["window_rounds"].GetUint(), 1u);
  EXPECT_LT(search["unbalanced_setup_ps"].GetDouble(), 0);
  EXPECT_GT(search["selected"]["worst_setup_ps"].GetDouble(), search["unbalanced_setup_ps"].GetDouble() + 1);
  EXPECT_GT(arrival(shared), arrival(plain) + 1);
  // The output behind r6 is as late as its input: a later clock would only move the failure there.
  const auto stuck = build(fp, 10, 0, .05, late + "set_output_delay -max -clock io_aclk 11 [get_ports q6]\n");
  EXPECT_STREQ(stuck.report["useful_skew"]["window_decision"].GetString(), "no_delay_needed");
  EXPECT_EQ(stuck.buffers, plain.buffers);
  // With the worst hold path of the design into r6 it can wait only where hold may get worse.
  const std::string early = late + "set_input_delay -min -clock io_aclk 0 [get_ports d6]\n";
  const auto kept = build(fp, 10, 0, .05, early);
  EXPECT_STREQ(kept.report["useful_skew"]["window_decision"].GetString(), "no_delay_needed");
  opts.clock_window_hold_loss = .5;
  const auto traded = build(fp, 10, 0, .05, early);
  opts.clock_window_hold_loss = 0;
  const auto& trade = traded.report["useful_skew"];
  EXPECT_STREQ(trade["window_decision"].GetString(), "accepted");
  EXPECT_GT(trade["selected"]["worst_setup_ps"].GetDouble(), trade["unbalanced_setup_ps"].GetDouble() + 1);
  EXPECT_LT(trade["selected"]["worst_hold_ps"].GetDouble(), kept.report["useful_skew"]["selected"]["worst_hold_ps"].GetDouble() - 1);
  // The path of a register back to itself is one that can limit the period, although no delay helps it.
  auto looped = fp;
  const auto of = [&](Name name) -> auto& { return *std::ranges::find(looped.nets, name, &physical::Net::name); };
  std::erase(of("d0").connections, physical::Connection{"r0", "D"});
  of("q0").connections.push_back({"r0", "D"});
  EXPECT_EQ(build(looped, 10, 0, .05, late).report["useful_skew"]["window_edges"].GetUint(), search["window_edges"].GetUint() + 1);
  // Without a hold check the report is still JSON.
  const auto unheld = build(fp, 10, 0, .05, late + "set_false_path -hold -from [get_clocks io_aclk] -to [get_clocks io_aclk]\n");
  ASSERT_TRUE(unheld.report.IsObject());
  EXPECT_STREQ(unheld.report["useful_skew"]["window_decision"].GetString(), "accepted");
  EXPECT_TRUE(unheld.report["useful_skew"]["window_hold_ps"].IsNull());
  // The searches that follow edit the tree with the delay. It is no shift of theirs, however small the one they may make.
  const std::string later = "set_input_delay -max -clock io_aclk 10.3 [get_ports d6]\n";
  const auto first_merge = [&](bool windows) {
    opts.clock_windows = windows;
    const auto run = build(fp, 10, 2, .005, later);
    EXPECT_STREQ(run.report["useful_skew"].HasMember("window_decision") ? run.report["useful_skew"]["window_decision"].GetString() : "off",
                 windows ? "accepted" : "off");
    return std::string{run.report["gate_merge_trials"][0]["decision"].GetString()};
  };
  EXPECT_EQ(first_merge(true), first_merge(false));
}

// The registers on the clock itself need it later for their late input. The same input then fails hold by as much more, and buffers repair that.
TEST_F(ClockGateMerge, AWaitTakesFromHoldWhatTheRepairIsWorth) {
  auto fp = pair();
  auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  std::erase(net("g1").connections, physical::Connection{"r6", "CLK"});
  net("io_aclk").connections.push_back({"r6", "CLK"});
  const auto place = std::ranges::find(fp.components, Name("r6"), &physical::Component::name)->place;
  for (int i = 0; i < 20; ++i) {
    const Name flop = "late" + std::to_string(i);
    fp.components.push_back({flop, flop_master, place});
    net("io_aclk").connections.push_back({flop, "CLK"});
    net("d6").connections.push_back({flop, "D"});
  }
  const std::string sdc = "set_input_delay -max -clock io_aclk 11.5 [get_ports d6]\nset_input_delay -min -clock io_aclk 0 [get_ports d6]\n";
  opts.clock_windows = true;
  opts.clock_window_hold_loss = .02;
  const auto run = [&](bool automatic, int others) {
    opts.clock_window_hold_auto = automatic;
    auto larger = fp;
    for (int i = 0; i < others; ++i) {  // cells that have no part in these paths
      larger.components.push_back({"other" + std::to_string(i), buffer_master, place});
    }
    return build(std::move(larger), 10, 0, .05, sdc);
  };
  const auto worst = [](const Run& r, const char* slack) { return r.report["useful_skew"]["selected"][slack].GetDouble(); };
  const auto fixed = run(false, 0), small = run(true, 0), large = run(true, 3000);
  EXPECT_FALSE(fixed.report["useful_skew"].HasMember("window_hold_share"));
  // The buffers would add more to a small design than the period is worth, and next to nothing to a large one.
  EXPECT_DOUBLE_EQ(small.report["useful_skew"]["window_hold_share"].GetDouble(), .02);
  EXPECT_EQ(small.buffers, fixed.buffers);
  EXPECT_GE(large.report["useful_skew"]["window_hold_share"].GetDouble(), .08);
  EXPECT_GT(worst(large, "worst_setup_ps"), worst(small, "worst_setup_ps") + 500);
  EXPECT_LT(worst(large, "worst_hold_ps"), worst(small, "worst_hold_ps") - 500);
}

// The leaf of a pin, and when the clock gets to the pin.
template <typename Run>
std::pair<int, double> leaf(const Run& run, std::string_view pin) {
  std::pair<int, double> found{-1, 0};
  int index = 0;
  for (const auto& network : run.report["networks"].GetArray()) {
    for (const auto& branch : network["branches"].GetArray()) {
      ++index;
      for (rapidjson::SizeType i = 0; branch["leaf"].GetBool() && i < branch["children"].Size(); ++i) {
        if (branch["children"][i].GetString() == pin) {
          found = {index, branch["estimated_sink_arrivals_ps"][i].GetDouble()};
        }
      }
    }
  }
  EXPECT_GT(found.first, 0) << pin;
  return found;
}

// r6 and r7 are on the clock itself, and with the clock gates on its only leaf. r7 launches a slow path into r6: no delay of the leaf helps.
TEST_F(ClockGateMerge, ALeafWithBothEndsOfASlowPathBecomesTwo) {
  auto fp = pair();
  auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  for (const Name flop : {"r6", "r7"}) {
    std::erase(net("g1").connections, physical::Connection{flop, "CLK"});
    net("io_aclk").connections.push_back({flop, "CLK"});
  }
  std::erase(net("d6").connections, physical::Connection{"r6", "D"});
  const auto place = std::ranges::find(fp.components, Name("r6"), &physical::Component::name)->place;
  std::string from = "q7";
  constexpr int stages = 48;
  for (int i = 0; i < stages; ++i) {
    const auto name = "slow" + std::to_string(i);
    fp.components.push_back({name, buffer_master, place});
    net(from).connections.push_back({name, "A"});
    from = "after_" + name;
    fp.nets.push_back({from, {{name, "X"}}});
  }
  net(from).connections.push_back({"r6", "D"});
  opts.clock_windows = true;
  const auto run = [&](double period) { return build(fp, period, 0); };
  const auto held = run(3);
  EXPECT_STREQ(held.report["useful_skew"]["window_decision"].GetString(), "no_delay_needed");
  EXPECT_FALSE(held.report["useful_skew"].HasMember("window_splits"));
  EXPECT_EQ(leaf(held, "r6:CLK").first, leaf(held, "r7:CLK").first);
  opts.clock_window_split = true;
  const auto parted = run(3);
  const auto& search = parted.report["useful_skew"];
  EXPECT_STREQ(search["window_decision"].GetString(), "accepted");
  // First r6 gets a leaf that can wait, then r7 one without the clock gates, which gets the clock before they do.
  EXPECT_EQ(search["window_splits"].GetUint(), 2u);
  EXPECT_EQ(search["window_leaves"].GetUint(), 1u);
  EXPECT_NE(leaf(parted, "r6:CLK").first, leaf(parted, "r7:CLK").first);
  EXPECT_NE(leaf(parted, "r7:CLK").first, leaf(parted, "a:CLK").first);
  EXPECT_LT(leaf(parted, "r7:CLK").second, leaf(parted, "a:CLK").second - 20);
  EXPECT_GT(leaf(parted, "r6:CLK").second, leaf(parted, "r7:CLK").second + 50);
  const double before = held.report["useful_skew"]["selected"]["worst_setup_ps"].GetDouble();
  EXPECT_LT(before, -50);
  EXPECT_GT(search["selected"]["worst_setup_ps"].GetDouble(), before + 50);
  // The new leaf may wait longer than any clock pin does now, up to the period that the slow path needs.
  const auto urgent = run(2);
  std::vector<double> arrivals;
  for (const auto& network : held.report["networks"].GetArray()) {
    for (const auto& branch : network["branches"].GetArray()) {
      for (rapidjson::SizeType i = 0; branch["leaf"].GetBool() && i < branch["children"].Size(); ++i) {
        arrivals.push_back(branch["estimated_sink_arrivals_ps"][i].GetDouble());
      }
    }
  }
  const auto [first, last] = std::ranges::minmax(arrivals);
  const double wait = urgent.report["useful_skew"]["window_max_ps"].GetDouble();
  EXPECT_GT(wait, last - first + 50);
  EXPECT_LE(wait, 2000 - urgent.report["useful_skew"]["unbalanced_setup_ps"].GetDouble());
  // A path that is fast enough needs no search, and nothing is divided.
  const auto relaxed = run(6);
  EXPECT_FALSE(relaxed.report["useful_skew"].HasMember("window_decision"));
  EXPECT_EQ(leaf(relaxed, "r6:CLK").first, leaf(relaxed, "r7:CLK").first);
}

// A register behind a clock gate drives a port late. It can only get the clock earlier when its gate does.
TEST_F(ClockGateMerge, TheGateInFrontOfALateLaunchLeavesItsLeaf) {
  auto fp = pair();
  auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  for (int i = 8; i < 48; ++i) {  // registers on the clock itself, for several leaves
    const auto name = "r" + std::to_string(i);
    auto flop = fp.components.at(2 + i % 4);
    flop.name = name;
    flop.place.x = (11 + (i % 4) * 18) * 460;
    flop.place.y = (4 + (i - 8) / 4) * 2720;
    fp.components.push_back(flop);
    net("io_aclk").connections.push_back({name, "CLK"});
    net("d" + std::to_string(i % 8)).connections.push_back({name, "D"});
  }
  opts.clock_leaf_fanout = 16;
  opts.clock_windows = true;
  const auto readers = [&](const Run& run) {
    size_t others = 0;
    for (int i = 8; i < 48; ++i) {
      others += leaf(run, "r" + std::to_string(i) + ":CLK").first == leaf(run, "a:CLK").first;
    }
    return others;
  };
  const std::string late = "set_output_delay -max -clock io_aclk 9.8 [get_ports q0]\n";
  const auto whole = build(fp, 10, 0, .05, late);
  opts.clock_window_split = true;
  const auto parted = build(fp, 10, 0, .05, late);
  EXPECT_GT(readers(whole), 0u);
  EXPECT_LT(whole.report["useful_skew"]["selected"]["worst_setup_ps"].GetDouble(), 0);
  EXPECT_GE(parted.report["useful_skew"]["window_splits"].GetUint(), 1u);
  EXPECT_EQ(readers(parted), 0u);
  EXPECT_LT(leaf(parted, "a:CLK").second, leaf(whole, "a:CLK").second);
  EXPECT_GT(parted.report["useful_skew"]["selected"]["worst_setup_ps"].GetDouble(), whole.report["useful_skew"]["selected"]["worst_setup_ps"].GetDouble() + 1);
}

// r0 behind a clock gate captures a late input, and r6 beside the gate launches a late output: the gate gets a leaf of its own, and r0 waits.
// The trees of this search keep the wires of the nets they do not change, whether these depend on the other data nets or not.
TEST_F(ClockGateMerge, AGateWithALateCaptureBehindItGetsALeafOfItsOwn) {
  auto fp = pair();
  auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  for (const auto* flop : {"r1", "r2", "r3", "r6", "r7"}) {
    const physical::Connection clock{flop, "CLK"};
    std::erase(net("g0").connections, clock);
    std::erase(net("g1").connections, clock);
    net("io_aclk").connections.push_back(clock);
  }
  opts.clock_windows = opts.clock_window_split = true;
  for (const bool coupled : {false, true}) {
    opts.clock_rcx = coupled;
    const auto run = build(fp, 10, 0, .05,
                           "set_input_delay -max -clock io_aclk 10.6 [get_ports d0]\n"
                           "set_output_delay -max -clock io_aclk 9.45 [get_ports q6]\n");
    const auto& search = run.report["useful_skew"];
    EXPECT_EQ(search.HasMember("rcx_fallback_nets_total"), coupled);
    EXPECT_STREQ(search["window_decision"].GetString(), "accepted");
    EXPECT_GE(search["window_splits"].GetUint(), 1u);
    EXPECT_GE(search["window_leaves"].GetUint(), 1u);
    EXPECT_NE(leaf(run, "a:CLK").first, leaf(run, "r6:CLK").first);
    EXPECT_GT(leaf(run, "a:CLK").second, leaf(run, "r6:CLK").second + 50);
    EXPECT_GT(search["selected"]["worst_setup_ps"].GetDouble(), search["unbalanced_setup_ps"].GetDouble() + 100);
    EXPECT_EQ(search["full_evaluations"].GetUint(), 1u);
    EXPECT_EQ(search["incremental_trials"].GetUint(), search["window_rounds"].GetUint());
    // The two searches count like one planning session that makes all trees one after the other.
    EXPECT_EQ(search["grouping_reuses"].GetUint(), 27u);
    EXPECT_EQ(search["trunk_fits"].GetUint(), 94u);
  }
}

TEST_F(ClockGateMerge, BalancesThroughABufferAndADiscreteGate) {
  auto fp = pair();
  auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  auto& gate = *std::ranges::find(fp.components, Name("a"), &physical::Component::name);
  gate.macro = nand_master;
  fp.components.push_back({"feeder", buffer_master, fp.components[1].place});
  fp.components.push_back({"phase", inverter_master, fp.components[2].place});
  // r7 samples the enable on the opposite edge. r6 stays on the ungated
  // clock, alongside the input of the buffer serving the gate.
  std::erase(net("en").connections, physical::Connection{"a", "GATE"});
  net("q7").connections.push_back({"a", "B"});
  std::erase(net("g1").connections, physical::Connection{"r7", "CLK"});
  std::erase(net("g1").connections, physical::Connection{"r6", "CLK"});
  net("g0").connections.front() = {"a", "Y"};
  std::erase(net("io_aclk").connections, physical::Connection{"a", "CLK"});
  net("io_aclk").connections.push_back({"feeder", "A"});
  net("io_aclk").connections.push_back({"r6", "CLK"});
  fp.nets.push_back({
      "before_gate", {{"feeder", "X"}, {"a", "A"}, {"phase", "A"}}
  });
  fp.nets.push_back({
      "opposite", {{"phase", "Y"}, {"r7", "CLK"}}
  });

  auto run = build(std::move(fp), 10, 0);
  ASSERT_EQ(run.report["discrete_clock_gates"].Size(), 1u);
  opts.clock_balance = true;
  opts.clock_pad_limit_ps = -1;  // the balancing mechanism itself: pad each early arm up to the latest one
  opts.clock_arrival_targets["r0:CLK"] = {1000, 0};
  build_clock_handoff(run.placed, opts, {}, "create_clock -period 10 [get_ports io_aclk]", nullptr);
  rapidjson::Document report;
  report.Parse(file_utils::read_file((std::filesystem::path(opts.output_dir) / "pcrs_clock.json").string()).value().c_str());
  std::map<std::string, double> arrivals;
  for (const auto& network : report["networks"].GetArray()) {
    if (network["source_net"] == "before_gate") {
      EXPECT_TRUE(network["minimize_source_latency"].GetBool());
    }
    if (network["source_net"] != "io_aclk") {
      continue;
    }
    for (const auto& leaf : network["branches"].GetArray()) {
      if (leaf["leaf"].GetBool()) {
        for (rapidjson::SizeType i = 0; i < leaf["children"].Size(); ++i) {
          arrivals.emplace(leaf["children"][i].GetString(), leaf["estimated_sink_arrivals_ps"][i].GetDouble());
        }
      }
    }
  }
  EXPECT_GT(arrivals.at("r6:CLK") - arrivals.at("feeder:A"), 500);
}

// A memory has its timing model in a library of its own, and its LEF need not mark its clock pin. A plain gate that clocks only
// the memory is a clock gate all the same: without it the clock stops there, and the inputs of the memory have no check.
TEST_F(ClockGateMerge, AGateThatClocksOnlyAMemoryIsInTheTree) {
  const auto root = std::filesystem::path(opts.output_dir);
  opts.lefs.push_back((root / "ram.lef").string());
  std::ofstream(opts.lefs.back()) << R"(VERSION 5.8 ;
MACRO ram
  CLASS BLOCK ; ORIGIN 0 0 ; SIZE 13.8 BY 10.88 ; SYMMETRY X Y ;
  PIN ck DIRECTION INPUT ; USE SIGNAL ; PORT LAYER met2 ; RECT 1 1 1.4 1.4 ; END END ck
  PIN d DIRECTION INPUT ; USE SIGNAL ; PORT LAYER met2 ; RECT 3 1 3.4 1.4 ; END END d
  PIN q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER met2 ; RECT 5 1 5.4 1.4 ; END END q
END ram
END LIBRARY
)";
  macro_libraries = {(root / "ram.lib").string()};
  std::ofstream(macro_libraries.back()) << R"(library(ram) { time_unit : "1ns"; capacitive_load_unit(1, pf); cell(ram) { area : 150;
    memory() { type : ram; address_width : 1; word_width : 1; }
    pin(ck) { direction : input; clock : true; capacitance : 0.002; }
    pin(d) { direction : input; capacitance : 0.002;
      timing() { related_pin : "ck"; timing_type : setup_rising;
        rise_constraint(scalar) { values("0.1"); } fall_constraint(scalar) { values("0.1"); } } }
    pin(q) { direction : output;
      timing() { related_pin : "ck"; timing_type : rising_edge;
        cell_rise(scalar) { values("0.3"); } cell_fall(scalar) { values("0.3"); }
        rise_transition(scalar) { values("0.1"); } fall_transition(scalar) { values("0.1"); } } }
  } })";
  auto fp = pair();
  const auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  std::ranges::find(fp.components, Name("a"), &physical::Component::name)->macro = nand_master;
  fp.components.push_back({"phase", inverter_master, fp.components[2].place});
  fp.components.push_back({"ram", "ram", fp.components[2].place});
  auto& pose = fp.components.back().place;
  pose.x = 92000;
  pose.y = 27200;
  pose.status = physical::Status::FIXED;
  // r7 holds the enable from the opposite edge. The gate leaves its flops to the other one and clocks the memory.
  std::erase(net("en").connections, physical::Connection{"a", "GATE"});
  net("q7").connections.push_back({"a", "B"});
  std::erase(net("g1").connections, physical::Connection{"r7", "CLK"});
  std::erase(net("io_aclk").connections, physical::Connection{"a", "CLK"});
  net("io_aclk").connections.push_back({"a", "A"});
  net("io_aclk").connections.push_back({"phase", "A"});
  for (const Name flop : {"r0", "r1", "r2", "r3"}) {
    net("g1").connections.push_back({flop, "CLK"});
  }
  net("g0").connections = {
      {  "a",  "Y"},
      {"ram", "ck"}
  };
  net("q0").connections.push_back({"ram", "d"});
  fp.nets.push_back({
      "opposite", {{"phase", "Y"}, {"r7", "CLK"}}
  });
  const auto run = build(std::move(fp), 10, 0);
  ASSERT_EQ(run.report["discrete_clock_gates"].Size(), 1u);
  EXPECT_TRUE(run.placed.prects.published_clock_drivers.contains(Pin_label("a", "Y")));
  // The clock now has to pass the gate for the memory's own check to exist.
  timing::fast::Physical_ranker timer(run.timing);
  timer.propagate_clocks();
  const auto& tech = opts.technology();
  const auto rc = std::make_shared<const physical::Parasitics>(estimate_floorplan_rc(run.placed.floorplan, tech.lef, opts.net_wire(tech.lef)));
  const auto feedback = timer.evaluate(run.placed.graph, rc, {});
  const auto rank = feedback.find_rank(Pin_label("ram", "d"));
  ASSERT_TRUE(rank);
  EXPECT_TRUE(std::isfinite(rank->slack));
}

TEST_F(ClockGateMerge, SynthesisBuffersLeaveTheClockBeforeItsTreeIsPlanned) {
  // Synthesis left a buffer between the port and both gates and two in a row behind gate a. A constraint names the one behind
  // gate b, and one more drives an output port.
  auto fp = pair();
  const auto pose = fp.components[2].place;
  const auto insert = [&](const std::string& name, Name on, std::vector<physical::Connection> loads, const std::string& output) {
    fp.components.push_back({name, buffer_master, pose});
    auto& net = *std::ranges::find(fp.nets, on, &physical::Net::name);
    for (const auto& load : loads) {
      std::erase(net.connections, load);
    }
    net.connections.push_back({name, "A"});
    loads.push_back({name, "X"});
    fp.nets.push_back({output, loads});
  };
  insert("root", "io_aclk",
         {
             {"a", "CLK"},
             {"b", "CLK"}
  },
         "root_net");
  insert("near", "g0",
         {
             {"r0", "CLK"},
             {"r1", "CLK"},
             {"r2", "CLK"},
             {"r3", "CLK"}
  },
         "near_net");
  insert("far", "near_net",
         {
             {"r2", "CLK"},
             {"r3", "CLK"}
  },
         "far_net");
  insert("named", "g1",
         {
             {"r4", "CLK"},
             {"r5", "CLK"},
             {"r6", "CLK"},
             {"r7", "CLK"}
  },
         "named_net");
  auto port = fp.terminals.back();
  port.name = port.net = "clk_out";
  fp.terminals.push_back(port);
  insert("mirror", "io_aclk",
         {
             {"PIN", "clk_out"}
  },
         "clk_out");
  const std::string constraint = "set_false_path -through [get_pins named/X] -to [get_ports q4]\n";
  using Sinks = std::map<std::string, uint64_t>;
  const auto sources = [](const Run& run) {
    Sinks out;
    for (const auto& network : run.report["networks"].GetArray()) {
      out[network["source_instance"].GetString()] = network["sinks"].GetUint64();
    }
    return out;
  };
  const auto kept = build(fp, 10, 0, .05, constraint);
  EXPECT_FALSE(kept.report.HasMember("bypassed_buffers"));
  EXPECT_EQ(sources(kept), (Sinks{
                               {   "PIN", 2},
                               {  "root", 2},
                               {     "a", 1},
                               {  "near", 3},
                               {   "far", 2},
                               {     "b", 1},
                               { "named", 4},
                               {"mirror", 1}
  }));

  opts.clock_bypass_buffers = true;
  auto run = build(fp, 10, 0, .05, constraint);
  EXPECT_EQ(sources(run), (Sinks{
                              {   "PIN", 3},
                              {     "a", 4},
                              {     "b", 1},
                              { "named", 4},
                              {"mirror", 1}
  }));
  std::vector<std::string> gone;
  for (const auto& name : run.report["bypassed_buffers"].GetArray()) {
    gone.emplace_back(name.GetString());
  }
  EXPECT_EQ(gone, (std::vector<std::string>{"far", "near", "root"}));
  std::set<std::string> cells, nodes, nets;
  for (const auto& c : run.placed.floorplan.components) {
    cells.insert(c.name.str());
  }
  for (auto node : run.placed.graph->body().nodes()) {
    nodes.emplace(node.get_name());
  }
  for (const auto& net : run.placed.floorplan.nets) {
    nets.insert(net.name.str());
  }
  for (const std::string name : {"far", "near", "root"}) {
    EXPECT_FALSE(cells.contains(name) || nodes.contains(name) || nets.contains(name + "_net")) << name;
    EXPECT_FALSE(run.placed.pin_locations.contains(name + ":A") || run.placed.pin_locations.contains(name + ":X")) << name;
  }
  EXPECT_TRUE(cells.contains("named") && nodes.contains("named") && nets.contains("named_net"));
  EXPECT_TRUE(cells.contains("mirror") && nets.contains("clk_out"));
  // A later build starts from the same netlist, without anything left to take out.
  const auto again = build_clock_handoff(run.placed, opts, {}, "create_clock -period 10 [get_ports io_aclk]\n" + constraint, nullptr);
  EXPECT_EQ(again.buffers, run.buffers);
}

TEST_F(ClockGateMerge, ASynthesisBufferInFrontOfAPlainGateLeavesTheClock) {
  // The library names no clock pin on a plain gate: only the search for discrete gates finds the net behind the feeder.
  auto fp = pair();
  const auto net = [&](Name name) -> auto& { return *std::ranges::find(fp.nets, name, &physical::Net::name); };
  std::ranges::find(fp.components, Name("a"), &physical::Component::name)->macro = nand_master;
  fp.components.push_back({"feeder", buffer_master, fp.components[1].place});
  fp.components.push_back({"phase", inverter_master, fp.components[2].place});
  std::erase(net("en").connections, physical::Connection{"a", "GATE"});
  net("q7").connections.push_back({"a", "B"});
  std::erase(net("g1").connections, physical::Connection{"r7", "CLK"});
  net("g0").connections.front() = {"a", "Y"};
  std::erase(net("io_aclk").connections, physical::Connection{"a", "CLK"});
  net("io_aclk").connections.push_back({"feeder", "A"});
  net("io_aclk").connections.push_back({"phase", "A"});
  fp.nets.push_back({
      "before_gate", {{"feeder", "X"}, {"a", "A"}}
  });
  fp.nets.push_back({
      "opposite", {{"phase", "Y"}, {"r7", "CLK"}}
  });
  opts.clock_bypass_buffers = true;
  const auto run = build(std::move(fp), 10, 0);
  EXPECT_EQ(run.report["discrete_clock_gates"].Size(), 1u);
  ASSERT_TRUE(run.report.HasMember("bypassed_buffers"));
  ASSERT_EQ(run.report["bypassed_buffers"].Size(), 1u);
  EXPECT_STREQ(run.report["bypassed_buffers"][0].GetString(), "feeder");
}

TEST_F(ClockGateMerge, RebuildPreservesUnchangedIdentitiesAndReusesAnOverlappingLeaf) {
  auto run = build(pair(), 10, 0);
  auto& placed = run.placed;
  const auto old_buffers = run.buffers;
  const auto before = placed.floorplan;
  const auto rebuild = [&] { return build_clock_handoff(placed, opts, {}, "create_clock -period 10 [get_ports io_aclk]", nullptr); };
  const auto baseline = rebuild();
  EXPECT_EQ(baseline.buffers, old_buffers);
  size_t published = 0;
  EXPECT_TRUE(graph_util::visit_published_clock_drivers(*placed.graph, [&](const hhds::Pin_class&) { ++published; }));
  EXPECT_EQ(published, baseline.drivers.size());
  for (const auto& [instance, port] : baseline.drivers) {
    EXPECT_TRUE(placed.prects.published_clock_drivers.contains({instance, port}));
  }
  EXPECT_EQ(placed.floorplan.components, before.components);
  for (const auto& cell : placed.floorplan.components) {
    if (cell.name == "a" || cell.name == "b") {
      EXPECT_FALSE(baseline.buffers.contains(cell.name.str()));
    }
  }
  // Transfer one real flop from a's previous leaf to b's previous leaf.
  // Both old leaves still have a majority of their original members.
  physical::Net *source = nullptr, *target = nullptr;
  for (auto& net : placed.floorplan.nets) {
    for (const auto& pin : net.connections) {
      if (pin == physical::Connection{"r0", "CLK"}) {
        source = &net;
      }
      if (pin == physical::Connection{"r4", "CLK"}) {
        target = &net;
      }
    }
  }
  ASSERT_NE(source, nullptr);
  ASSERT_NE(target, nullptr);
  ASSERT_NE(source, target);
  std::erase(source->connections, physical::Connection{"r0", "CLK"});
  target->connections.push_back({"r0", "CLK"});
  hhds::Pin_class r0, r4;
  for (auto node : placed.graph->body().nodes()) {
    if (node.get_name() == "r0") {
      r0 = node.get_sink_pin("CLK");
    }
    if (node.get_name() == "r4") {
      r4 = node.get_sink_pin("CLK");
    }
  }
  ASSERT_FALSE(r0.is_invalid());
  ASSERT_FALSE(r4.is_invalid());
  graph_util::drop_drivers(r0);
  r0.connect_driver(r4.get_driver_pin());
  EXPECT_EQ(rebuild().buffers, old_buffers);
  size_t flops = 0;
  for (const auto& net : placed.floorplan.nets) {
    for (const auto& pin : net.connections) {
      if (pin.pin == "CLK" && pin.instance.view().starts_with("r")) {
        ++flops;
      }
    }
  }
  EXPECT_EQ(flops, 8u);
}

TEST_F(ClockGateMerge, SourceEditMatchesPreviousBranchesByDriverAndSurvivingPins) {
  const auto before = build(pair(), 10, 0);
  const auto history = std::filesystem::path(opts.output_dir) / "previous.json";
  std::filesystem::copy_file(std::filesystem::path(opts.output_dir) / "pcrs_clock.json", history);
  auto edited = pair();
  auto& a = *std::ranges::find(edited.nets, "g0", &physical::Net::name);
  auto& b = *std::ranges::find(edited.nets, "g1", &physical::Net::name);
  std::swap(a.name, b.name);
  std::erase(a.connections, physical::Connection{"r0", "CLK"});
  b.connections.push_back({"r0", "CLK"});
  EXPECT_NE(build(edited, 10, 0).buffers, before.buffers);
  const auto after = build(edited, 10, 0, .05, {}, {}, history.string());
  EXPECT_EQ(after.buffers, before.buffers);
  std::map<std::string, std::string> roots;
  for (const auto& network : before.report["networks"].GetArray()) {
    roots[network["source_instance"].GetString()] = network["root_buffer"].GetString();
  }
  for (const auto& network : after.report["networks"].GetArray()) {
    const std::string source = network["source_instance"].GetString();
    EXPECT_EQ(roots.at(source), network["root_buffer"].GetString());
    if (source == "a" || source == "b") {
      EXPECT_EQ(network["sinks"].GetUint64(), source == "a" ? 3u : 5u);
    }
  }
}

TEST_F(ClockGateMerge, ReducesJointDelayWhenACharacterizedStageWouldFailHold) {
  opts.clock_skew_rounds = 1;
  // Leave r4 between a half and a full buffer stage of slack above the automatic hold margin.
  const auto run = build(pair(), 5, 0, .4,
                         "set_input_delay -max -clock io_aclk 7 [get_ports d0]\n"
                         "set_input_delay -max -clock io_aclk 5.4 [get_ports d4]\n"
                         "set_input_delay -min -clock io_aclk 0.56 [get_ports d4]\n");
  const auto& search = run.report["useful_skew"];
  const auto& trials = search["trials"];
  ASSERT_EQ(trials.Size(), 2u);
  const auto& full = trials[0];
  const auto& half = trials[1];
  ASSERT_TRUE(full["joint_leaf_schedule"].GetBool());
  ASSERT_TRUE(half["joint_leaf_schedule"].GetBool());
  EXPECT_STREQ(full["decision"].GetString(), "endpoint_hold_margin");
  ASSERT_TRUE(full.HasMember("limiting_pin"));
  EXPECT_STREQ(full["limiting_pin"]["pin"].GetString(), "r4:D");
  EXPECT_STREQ(half["decision"].GetString(), "accepted");
  for (const auto* leaf : {"r0:CLK", "r4:CLK"}) {
    EXPECT_DOUBLE_EQ(half["delay_ps"][leaf].GetDouble(), full["delay_ps"][leaf].GetDouble() / 2);
  }
  EXPECT_GT(search["selected"]["worst_setup_ps"].GetDouble(), search["baseline"]["worst_setup_ps"].GetDouble());
  EXPECT_DOUBLE_EQ(search["selected"]["worst_hold_ps"].GetDouble(), search["baseline"]["worst_hold_ps"].GetDouble());
}

TEST_F(ClockGateMerge, StuckPortPathDoesNotBlockImprovingAnotherClockLeaf) {
  add_fast_buffer("1.380");
  auto fp = pair();
  auto blocked = fp.terminals.back();
  blocked.name = "fixed_out";
  blocked.net = "d0";
  fp.terminals.push_back(blocked);
  std::ranges::find(fp.nets, "d0", &physical::Net::name)->connections.push_back({"PIN", "fixed_out"});
  opts.clock_skew_rounds = 2;
  const auto run = build(std::move(fp), 5, 0, .45,
                         "set_output_delay -max -clock io_aclk 50 [get_ports fixed_out]\n"
                         "set_output_delay -max -clock io_aclk 8 [get_ports q4]\n");
  const auto& search = run.report["useful_skew"];
  ASSERT_FALSE(search["trials"].Empty());
  bool tried_second = false;
  for (const auto& trial : search["trials"].GetArray()) {
    tried_second |= std::string_view(trial["endpoint_pin"].GetString()) == "q4";
  }
  EXPECT_TRUE(tried_second);
  EXPECT_GT(search["accepted_rounds"].GetUint(), 0u);
  EXPECT_NEAR(search["selected"]["worst_setup_ps"].GetDouble(), search["baseline"]["worst_setup_ps"].GetDouble(), 0.01);
  EXPECT_GT(search["selected"]["setup_tns_ps"].GetDouble(), search["baseline"]["setup_tns_ps"].GetDouble());

  const auto bounded = build(pair(), 5, 0, 1e-6, "set_output_delay -max -clock io_aclk 8 [get_ports q4]\n");
  bool saw_bound = false;
  for (const auto& trial : bounded.report["useful_skew"]["trials"].GetArray()) {
    const std::string_view decision = trial["decision"].GetString();
    if (decision == "arrival_shift" || decision == "endpoint_hold_margin") {
      ASSERT_TRUE(trial.HasMember("limiting_pin"));
      const auto& limit = trial["limiting_pin"];
      EXPECT_GT(limit["pin"].GetStringLength(), 0u);
      EXPECT_GT(limit["excess_ps"].GetDouble(), 0);
      saw_bound = true;
    } else {
      EXPECT_FALSE(trial.HasMember("limiting_pin"));
    }
  }
  EXPECT_TRUE(saw_bound);
}

TEST_F(ClockGateMerge, GatedClockEntersRemoteHomeAtItsBufferAndLocalHomeAtItsSource) {
  opts.accepted_chunk_plan = std::make_shared<const std::string>(
      R"({"chunks":[{"id":"lower","box_dbu":[0,0,138000,7600],"members":[]},{"id":"upper","box_dbu":[0,7600,138000,54400],"members":[{"id":"moved","macro":false}]}]})");
  const auto run = build(pair(), 10, 0);
  unsigned checked = 0;
  for (const auto& net : run.report["networks"].GetArray()) {
    const auto name = std::string_view(net["source_net"].GetString());
    if (name != "g0" && name != "g1") {
      continue;
    }
    const auto& entries = net["chunk_entries"];
    ASSERT_EQ(entries.Size(), 1u);
    const auto& entry = entries[0];
    if (name == "g0") {
      EXPECT_STREQ(entry["chunk"].GetString(), "lower");
      EXPECT_STREQ(entry["instance"].GetString(), "a");
      EXPECT_STREQ(entry["output_pin"].GetString(), "GCLK");
    } else {
      EXPECT_STREQ(entry["chunk"].GetString(), "upper");
      EXPECT_TRUE(entry.HasMember("input_pin"));
      EXPECT_STREQ(net["source_chunk"].GetString(), "lower");
    }
    ++checked;
  }
  EXPECT_EQ(checked, 2u);
  // The accepted color assignment overrides the original lower-home position.
  const auto edited = build(pair(), 10, 0, .05,
                            {
  },
                            {{"r0", "moved"}});
  const auto& nets = edited.report["networks"].GetArray();
  const auto g0 = std::ranges::find_if(nets, [](const auto& net) { return std::string_view(net["source_net"].GetString()) == "g0"; });
  ASSERT_NE(g0, nets.end());
  EXPECT_EQ((*g0)["chunk_entries"].Size(), 2u);
  for (const auto& b : (*g0)["branches"].GetArray()) {
    if (b["leaf"].GetBool() && std::string_view(b["chunk"].GetString()) == "upper") {
      ASSERT_EQ(b["children"].Size(), 1u);
      EXPECT_STREQ(b["children"][0].GetString(), "r0:CLK");
    }
  }
}

TEST_F(ClockGateMerge, RebuildsTheLiveGraphOnlyWhenTheBufferedLayoutMeetsTiming) {
  physical::Floorplan control;
  for (unsigned run = 0; run < 3; ++run) {
    const bool loose = run == 2;
    auto out = build(pair(), loose ? 10 : 2.78, run == 0 ? 0 : 2);
    auto& result = out.placed;
    auto& fp = result.floorplan;
    const auto& json = out.report;
    const auto& buffers = out.buffers;
    ASSERT_FALSE(json.HasParseError());
    const auto trials = json["gate_merge_trials"].GetArray();
    if (run == 0) {
      EXPECT_TRUE(trials.Empty());
      EXPECT_EQ(buffers.size(), 3u);
      control = std::move(fp);
      continue;
    }
    ASSERT_EQ(trials.Size(), 2u);
    EXPECT_GT(json["before_gate_merge"]["setup_ps"].GetDouble(), 0);
    if (!loose) {
      EXPECT_EQ(fp.nets, control.nets);
      EXPECT_EQ(fp.components, control.components);
      for (const auto& t : trials) {
        EXPECT_STREQ(t["decision"].GetString(), "setup_regression");
        EXPECT_LT(t["setup_ps"].GetDouble(), 0);
      }
      continue;
    }
    ASSERT_STREQ(trials[1]["decision"].GetString(), "accepted");
    EXPECT_STREQ(trials[1]["keep"].GetString(), "b");
    EXPECT_GT(trials[1]["saved_area_um2"].GetDouble(), 0);
    EXPECT_EQ(buffers.size(), 2u);
    std::map<std::string, hhds::Node_class> nodes;
    for (auto node : result.graph->body().nodes()) {
      nodes.emplace(std::string(node.get_name()), node);
    }
    ASSERT_FALSE(nodes.contains("a"));
    for (const auto& n : fp.nets) {
      for (const auto& c : n.connections) {
        EXPECT_NE(c.instance.str(), "a");
      }
    }
    for (int i = 0; i < 8; ++i) {
      const auto clk = nodes.at("r" + std::to_string(i)).get_sink_pin("CLK").get_driver_pin();
      auto leaf = clk.get_master_node();
      ASSERT_TRUE(buffers.contains(std::string(leaf.get_name())));
      const auto inputs = leaf.get_subnode_io()->get_input_pin_decls();
      ASSERT_EQ(inputs.size(), 1u);
      EXPECT_EQ(leaf.get_sink_pin(inputs.front().name).get_driver_pin().get_master_node().get_name(), "b");
    }
  }
}
TEST_F(ClockGateMerge, CumulativeMergesRetireEarlierSurvivorsAndKeepTheOriginalArrivalBound) {
  auto fp = pair();
  // Split each gated domain in two. At the same height the four gates are
  // equally spaced, making the order of the three neighbouring pairs stable.
  const auto spacing = fp.components[1].place.x - fp.components[0].place.x;
  for (int i = 0; i < 2; ++i) {
    auto gate = fp.components[i];
    gate.name = i == 0 ? "c" : "d";
    gate.place.x += 2 * spacing;
    fp.components.push_back(gate);
    for (auto& net : fp.nets) {
      if (net.name == "io_aclk") {
        net.connections.push_back({gate.name, "CLK"});
      }
      if (net.name == "en") {
        net.connections.push_back({gate.name, "GATE"});
      }
    }
    auto old = std::ranges::find(fp.nets, i == 0 ? "g0" : "g1", &physical::Net::name);
    ASSERT_NE(old, fp.nets.end());
    physical::Net child{i == 0 ? "g2" : "g3", {{gate.name, "GCLK"}}};
    child.connections.insert(child.connections.end(), old->connections.end() - 2, old->connections.end());
    old->connections.resize(old->connections.size() - 2);
    fp.nets.push_back(std::move(child));
  }
  for (const auto& [fraction, budget, expected] : std::vector<std::tuple<double, unsigned, std::set<std::string>>>{
           { .05, 6,      {"c"}},
           {.008, 6, {"a", "c"}},
           { .05, 3, {"a", "d"}}
  }) {
    auto out = build(fp, 10, budget, fraction);
    const auto& trials = out.report["gate_merge_trials"];
    ASSERT_EQ(trials.Size(), budget);
    std::set<std::string> retired;
    double saved = 0;
    unsigned offsets = 0;
    for (const auto& trial : trials.GetArray()) {
      const std::string_view decision = trial["decision"].GetString();
      if (decision == "accepted") {
        retired.insert(trial["drop"].GetString());
        saved += trial["saved_area_um2"].GetDouble();
      }
      if (decision == "clock_offset") {
        ++offsets;
      }
    }
    EXPECT_EQ(retired.size(), 4 - expected.size());
    EXPECT_NEAR(saved, 21.2704 * retired.size(), 1e-4);
    EXPECT_EQ(offsets, fraction == .008 ? 2u : 0u);
    std::map<std::string, hhds::Node_class> nodes;
    for (auto node : out.placed.graph->body().nodes()) {
      nodes.emplace(std::string(node.get_name()), node);
    }
    std::set<std::string> drivers;
    for (int i = 0; i < 8; ++i) {
      const auto leaf = nodes.at("r" + std::to_string(i)).get_sink_pin("CLK").get_driver_pin().get_master_node();
      const auto pin = leaf.get_subnode_io()->get_input_pin_decls().front().name;
      drivers.emplace(leaf.get_sink_pin(pin).get_driver_pin().get_master_node().get_name());
    }
    EXPECT_EQ(drivers, expected);
    for (const auto& name : retired) {
      EXPECT_FALSE(nodes.contains(name));
    }
    for (const auto& n : out.placed.floorplan.nets) {
      for (const auto& c : n.connections) {
        EXPECT_FALSE(retired.contains(c.instance.str()));
      }
    }
  }
}
TEST_F(ClockGateMerge, AChosenTrunkCountsThePinsThatAMergeMoves) {
  // Two gates far from the clock port. The one that stays had one flop, and gets the seven of the other one: they pay for more stages.
  add_fast_buffer("4.140");
  opts.clock_fast_trunk = true;
  auto fp = pair();
  constexpr int64_t sites = 10000;
  fp.die.xh += sites * 460;
  for (auto& row : fp.rows) {
    row.count += sites;
  }
  for (auto& cell : fp.components) {
    cell.place.x += sites * 460;
  }
  auto& few = std::ranges::find(fp.nets, "g0", &physical::Net::name)->connections;
  auto& many = std::ranges::find(fp.nets, "g1", &physical::Net::name)->connections;
  many.insert(many.end(), few.begin() + 2, few.end());
  few.resize(2);
  const auto trunk = [](const Run& run) {
    std::vector<std::tuple<std::string, int64_t, int64_t>> stages;
    for (const auto& network : run.report["networks"].GetArray()) {
      if (std::string_view(network["source_instance"].GetString()) == "PIN") {
        for (const auto& b : network["branches"].GetArray()) {
          stages.emplace_back(b["master"].GetString(), b["planned_x_dbu"].GetInt64(), b["planned_y_dbu"].GetInt64());
        }
      }
    }
    return stages;
  };
  const std::string late = "set_input_delay -clock io_aclk 50 [get_ports {en d0 d1 d2 d3 d4 d5 d6 d7}]\n";
  const auto merged = build(fp, 100, 1, 1, late);
  const auto& trials = merged.report["gate_merge_trials"];
  ASSERT_EQ(trials.Size(), 1u);
  ASSERT_STREQ(trials[0]["decision"].GetString(), "accepted");
  ASSERT_STREQ(trials[0]["drop"].GetString(), "b");
  // The same gate, with all the flops from the start.
  few.insert(few.end(), many.begin() + 1, many.end());
  std::erase_if(fp.nets, [](const auto& net) { return net.name == "g1"; });
  for (auto& net : fp.nets) {
    std::erase_if(net.connections, [](const auto& pin) { return pin.instance == "b"; });
  }
  std::erase_if(fp.components, [](const auto& cell) { return cell.name == "b"; });
  EXPECT_EQ(trunk(merged), trunk(build(fp, 100, 0, 1, late)));
}
TEST_F(ClockGateMerge, WantedArrivalPreservesCharacterizedMacroInsertion) {
  // Give the fixture's eight sequential loads a hard macro clock-path model.
  auto lef = file_utils::read_file(opts.lefs.back()).value();
  const auto macro = lef.find("MACRO sky130_fd_sc_hd__dfxtp_1\n");
  ASSERT_NE(macro, std::string::npos);
  const auto cell_class = lef.find("CLASS CORE", macro);
  ASSERT_NE(cell_class, std::string::npos);
  lef.replace(cell_class, 10, "CLASS BLOCK");
  opts.lefs.back() = (std::filesystem::path(opts.output_dir) / "macro.lef").string();
  std::ofstream(opts.lefs.back()) << lef;

  auto lib = file_utils::read_file(opts.liberty).value();
  const auto cell = lib.find("cell (\"sky130_fd_sc_hd__dfxtp_1\")");
  ASSERT_NE(cell, std::string::npos);
  const std::string clock_pin = "pin (\"CLK\") {";
  const auto pin = lib.find(clock_pin, cell);
  ASSERT_NE(pin, std::string::npos);
  lib.insert(pin + clock_pin.size(), R"(timing() { timing_type : max_clock_tree_path; timing_sense : positive_unate;
                                          cell_rise(scalar) { values("0.5"); } })");
  opts.liberty = (std::filesystem::path(opts.output_dir) / "macro.lib").string();
  std::ofstream(opts.liberty) << lib;

  const auto skew = [&] {
    const auto run = build(pair(), 10, 0);
    for (const auto& network : run.report["networks"].GetArray()) {
      if (network["source_net"] == "g0") {
        return network["target_skew_ps"].GetDouble();
      }
    }
    ADD_FAILURE() << "missing gated macro clock";
    return 0.;
  };
  opts.clock_arrival_targets["r0:CLK"] = {500., 25.};
  const auto characterized = skew();
  opts.clock_arrival_targets["r0:CLK"] = {std::nullopt, 25.};
  EXPECT_DOUBLE_EQ(skew(), characterized);
  opts.clock_arrival_targets["r0:CLK"] = {0., 25.};
  EXPECT_GT(skew(), characterized + 300.);
}

TEST_F(ClockGateMerge, BalancingHonorsAZeroSinkOffsetBudget) {
  opts.clock_arrival_targets.emplace("r0:CLK", std::pair{500., 0.});
  auto nominal = build(pair(), 10, 0, 0);
  opts.clock_balance = true;
  auto candidate = build(pair(), 10, 0, 0);
  const auto& search = candidate.report["useful_skew"];
  ASSERT_TRUE(search.HasMember("balanced_setup_ps"));
  EXPECT_STREQ(search["balance_decision"].GetString(), "clock_offset");
  EXPECT_EQ(candidate.buffers, nominal.buffers);
  EXPECT_EQ(candidate.placed.floorplan.nets, nominal.placed.floorplan.nets);
}

TEST_F(ClockGateMerge, BalanceBoundsDropTheSinkOffsetBudget) {
  // synth.clock.tree.balance_bounds=hold|setup: the arrival offset bound (meant for useful skew) does not judge balancing.
  opts.clock_arrival_targets.emplace("r0:CLK", std::pair{500., 0.});
  opts.clock_balance = true;
  for (const uint8_t bounds : {uint8_t{1}, uint8_t{2}}) {
    opts.clock_balance_bounds = bounds;
    auto candidate = build(pair(), 10, 0, 0);
    const auto& search = candidate.report["useful_skew"];
    ASSERT_TRUE(search.HasMember("balance_decision"));
    EXPECT_STRNE(search["balance_decision"].GetString(), "clock_offset") << int(bounds);
  }
}

TEST_F(ClockGateMerge, RaisingASharedGateRemovesUngatedDistributionAheadOfIt) {
  opts.clock_gate_raise_trials = 1;
  auto run = build(pair(), 10, 2);
  const auto& trials = run.report["gate_leaf_trials"];
  ASSERT_EQ(trials.Size(), 1u);
  EXPECT_STREQ(trials[0]["operation"].GetString(), "raise_gate");
  ASSERT_STREQ(trials[0]["decision"].GetString(), "accepted");
  EXPECT_GT(trials[0]["saved_area_um2"].GetDouble(), 0);
  const std::string survivor = trials[0]["gate"].GetString();
  for (auto node : run.placed.graph->body().nodes()) {
    if (node.get_name() == survivor) {
      EXPECT_EQ(node.get_sink_pin("CLK").get_driver_pin(), run.placed.graph->get_input_pin("io_aclk"));
    }
  }
}
TEST_F(ClockGateMerge, NarrowPulseKeepsBufferedLeaves) {
  opts.clock_balance = true;
  const auto baseline = build(pair(), 10, 0, .05, {}, {}, {}, " -waveform {0 0.02}");
  opts.clock_gated_leaves = 2;
  const auto narrow = build(pair(), 10, 0, .05, {}, {}, {}, " -waveform {0 0.02}");
  const auto& trials = narrow.report["gate_leaf_trials"];
  ASSERT_EQ(trials.Size(), 1u);
  ASSERT_STREQ(trials[0]["decision"].GetString(), "pulse_width");
  const auto& pulse = trials[0]["pulse_checks"];
  EXPECT_LT(pulse["slack_ps"].GetDouble(), 0);
  EXPECT_STREQ(pulse["phase"].GetString(), "high");
  EXPECT_EQ(narrow.buffers.size(), baseline.buffers.size());
}

TEST_F(ClockGateMerge, PlansPrivateGatesBeforeBalancingParent) {
  opts.clock_balance = true;
  const auto baseline = build(pair(), 10, 0);
  EXPECT_TRUE(baseline.report["gate_leaf_trials"].Empty());
  opts.clock_gated_leaves = 2;
  const auto local = build(pair(), 10, 0);
  const auto& trials = local.report["gate_leaf_trials"];
  ASSERT_EQ(trials.Size(), 1u);
  EXPECT_EQ(trials[0]["gates"].Size(), 2u);
  for (const auto& trial : trials.GetArray()) {
    EXPECT_STREQ(trial["operation"].GetString(), "planned_gate_leaf");
    const auto& pulse = trial["pulse_checks"];
    ASSERT_FALSE(pulse.HasMember("missing")) << (pulse.HasMember("missing") ? pulse["missing"].GetString() : "");
    EXPECT_GE(pulse["checks"].GetUint64(), 10u);
    EXPECT_GT(pulse["slack_ps"].GetDouble(), 0);
    ASSERT_STREQ(trial["decision"].GetString(), "accepted");
  }
  EXPECT_LT(local.buffers.size(), baseline.buffers.size());
  std::set<std::string> direct;
  for (const auto& network : local.report["networks"].GetArray()) {
    if (!network.HasMember("gate_leaf_sinks")) {
      continue;
    }
    const auto& arrivals = network["estimated_direct_sink_arrivals_ps"];
    ASSERT_EQ(arrivals.MemberCount(), 4u);
    for (const auto& pin : network["gate_leaf_sinks"].GetArray()) {
      EXPECT_TRUE(direct.emplace(pin.GetString()).second);
      EXPECT_GE(arrivals[pin.GetString()].GetDouble(), 0.);
    }
  }
  ASSERT_EQ(direct.size(), 8u);
  for (auto node : local.placed.graph->body().nodes()) {
    if (!node.get_name().starts_with("r")) {
      continue;
    }
    const auto gate = node.get_sink_pin("CLK").get_driver_pin().get_master_node().get_name();
    ASSERT_TRUE(gate == "a" || gate == "b");
    const auto& nets = local.placed.floorplan.nets;
    const auto net = std::ranges::find(nets, gate == "a" ? "g0" : "g1", &physical::Net::name);
    ASSERT_NE(net, nets.end());
    EXPECT_EQ(net->connections.size(), 5u);
    EXPECT_TRUE(direct.contains(std::string(node.get_name()) + ":CLK"));
    EXPECT_NE(std::ranges::find(net->connections, physical::Connection{std::string(node.get_name()), "CLK"}), net->connections.end());
  }

  const auto locked = build(pair(), 10, 0, .001);
  ASSERT_EQ(locked.report["gate_leaf_trials"].Size(), 1u);
  for (const auto& trial : locked.report["gate_leaf_trials"].GetArray()) {
    EXPECT_STREQ(trial["decision"].GetString(), "clock_offset");
  }
  EXPECT_EQ(locked.buffers, baseline.buffers);
  EXPECT_EQ(locked.placed.floorplan.nets, baseline.placed.floorplan.nets);
  auto fixed = pair();
  for (auto& cell : fixed.components) {
    if (cell.name == "a" || cell.name == "b") {
      cell.place.status = physical::Status::FIXED;
    }
  }
  const auto protected_gates = build(std::move(fixed), 10, 0);
  EXPECT_TRUE(protected_gates.report["gate_leaf_trials"].Empty());
  opts.clock_source_fanout = 2;
  const auto distant = build(pair(), 10, 0);
  EXPECT_TRUE(distant.report["gate_leaf_trials"].Empty());
}

TEST_F(ClockGateMerge, GateDirectlyDrivesFlopsAfterMergeWhenArrivalAndElectricalLimitsAllowIt) {
  opts.clock_gate_leaf_trials = 1;
  auto run = build(pair(), 10, 2);
  const auto& leaves = run.report["gate_leaf_trials"];
  ASSERT_EQ(leaves.Size(), 1u);
  ASSERT_STREQ(leaves[0]["decision"].GetString(), "accepted");
  EXPECT_GT(leaves[0]["saved_area_um2"].GetDouble(), 0);
  EXPECT_EQ(run.buffers.size(), 1u);
  size_t direct_pins = 0;
  for (const auto& network : run.report["networks"].GetArray()) {
    if (!network.HasMember("gate_leaf_sinks")) {
      continue;
    }
    const auto& arrivals = network["estimated_direct_sink_arrivals_ps"];
    for (const auto& pin : network["gate_leaf_sinks"].GetArray()) {
      EXPECT_GE(arrivals[pin.GetString()].GetDouble(), 0.);
      ++direct_pins;
    }
    EXPECT_EQ(arrivals.MemberCount(), network["gate_leaf_sinks"].Size());
  }
  EXPECT_GT(direct_pins, 0u);
  for (auto node : run.placed.graph->body().nodes()) {
    if (node.get_name().starts_with("r")) {
      EXPECT_EQ(node.get_sink_pin("CLK").get_driver_pin().get_master_node().get_name(), "b");
    }
  }
  const auto& nets = run.placed.floorplan.nets;
  const auto net = std::ranges::find(nets, "g1", &physical::Net::name);
  ASSERT_NE(net, nets.end());
  EXPECT_EQ(net->connections.size(), 9u);
  for (int i = 0; i < 8; ++i) {
    EXPECT_NE(std::ranges::find(net->connections, physical::Connection{"r" + std::to_string(i), "CLK"}), net->connections.end());
  }
  // Independently test the direct-drive guard on a pre-existing eight-flop gate.
  auto one = pair();
  auto a = std::ranges::find(one.nets, "g0", &physical::Net::name);
  auto b = std::ranges::find(one.nets, "g1", &physical::Net::name);
  b->connections.insert(b->connections.end(), a->connections.begin() + 1, a->connections.end());
  one.nets.erase(a);
  for (auto& n : one.nets) {
    std::erase_if(n.connections, [](const auto& p) { return p.instance == "a"; });
  }
  std::erase_if(one.components, [](const auto& c) { return c.name == "a"; });
  auto locked = build(one, 10, 0, .001);
  ASSERT_EQ(locked.report["gate_leaf_trials"].Size(), 1u);
  EXPECT_STREQ(locked.report["gate_leaf_trials"][0]["decision"].GetString(), "clock_offset");
  EXPECT_EQ(locked.buffers.size(), 2u);
  // The reference buffer uses one gate output load. Driving all eight flops
  // would violate this variant's per-output Liberty fanout limit.
  auto lib = file_utils::read_file(opts.liberty).value();
  const auto gate = lib.find("cell (\"sky130_fd_sc_hd__dlclkp_1\")");
  ASSERT_NE(gate, std::string::npos);
  const auto output = lib.find("pin (\"GCLK\")", gate);
  ASSERT_NE(output, std::string::npos);
  lib.insert(lib.find('{', output) + 1, "\n max_fanout : 4;\n");
  opts.liberty = (std::filesystem::path(opts.output_dir) / "limit.lib").string();
  std::ofstream(opts.liberty) << lib;
  opts.technology_cache.reset();
  auto limited = build(one, 10, 0);
  ASSERT_EQ(limited.report["gate_leaf_trials"].Size(), 1u);
  EXPECT_STREQ(limited.report["gate_leaf_trials"][0]["decision"].GetString(), "infeasible_clock_tree");
  EXPECT_EQ(limited.buffers.size(), 2u);
}
TEST_F(ClockGateMerge, DefaultClockCapBoundsTheGateAndAllTreeStages) {
  opts.clock_gate_leaf_trials = 1;
  opts.clock_gate_clone_trials = 2;
  const auto run = build(copy_fixture(), 10, 0, 1, copy_sdc);
  size_t clocks = 0;
  for (const auto& net : run.placed.floorplan.nets) {
    if (net.use == "CLOCK") {
      ++clocks;
      EXPECT_LE(net.connections.size(), 1u + 8u) << net.name.str();
    }
  }
  EXPECT_GT(clocks, 4u);
}

TEST_F(ClockGateMerge, PartitionsDistantPrivateSinksBeforeParentFit) {
  opts.clock_balance = true;
  opts.clock_source_fanout = opts.clock_leaf_fanout = 4;
  auto fp = pair();
  auto& net = *std::ranges::find(fp.nets, "g0", &physical::Net::name);
  for (int i = 4; i < 8; ++i) {
    const auto name = "r" + std::to_string(i);
    net.connections.push_back({name, "CLK"});
    auto& flop = *std::ranges::find(fp.components, name, &physical::Component::name);
    flop.place.x += 138 * 460;
    flop.place.y += 10 * 2720;
  }
  std::erase_if(fp.components, [](const auto& c) { return c.name == "b"; });
  std::erase_if(fp.nets, [](const auto& n) { return n.name == "g1"; });
  for (auto& n : fp.nets) {
    std::erase_if(n.connections, [](const auto& pin) { return pin.instance == "b"; });
  }
  const auto baseline = build(fp, 10, 0, 1, copy_sdc);
  opts.clock_gated_leaves = 1;
  auto run = build(fp, 10, 0, 1, copy_sdc);
  const auto trials = run.report["gate_partition_trials"].GetArray();
  ASSERT_EQ(trials.Size(), 2u);
  const auto winner = std::ranges::find_if(trials, [](const auto& t) { return std::string_view(t["decision"].GetString()) == "accepted"; });
  ASSERT_NE(winner, trials.end()) << trials[0]["decision"].GetString() << " " << trials[1]["decision"].GetString();
  const std::string copy = (*winner)["copy"].GetString();
  EXPECT_TRUE((*winner)["direct_residual"].GetBool());
  EXPECT_GT((*winner)["control_load_ff"].GetDouble(), 0);
  EXPECT_LT(run.buffers.size(), baseline.buffers.size());
  std::map<std::string, hhds::Node_class> nodes;
  for (auto node : run.placed.graph->body().nodes()) {
    nodes.emplace(node.get_name(), node);
  }
  ASSERT_TRUE(nodes.contains(copy));
  for (const auto& pin : {"CLK", "GATE"}) {
    EXPECT_EQ(nodes.at(copy).get_sink_pin(pin).get_driver_pin(), nodes.at("a").get_sink_pin(pin).get_driver_pin());
  }
  std::set<std::string> members;
  for (const auto& network : run.report["networks"].GetArray()) {
    if (!network.HasMember("gate_leaf_sinks")) {
      continue;
    }
    const std::string name = network["source_instance"].GetString();
    const auto& nets = run.placed.floorplan.nets;
    const auto found = std::ranges::find(nets, network["source_net"].GetString(), &physical::Net::name);
    ASSERT_NE(found, nets.end());
    ASSERT_EQ(found->connections.size(), 5u);
    EXPECT_EQ(network["estimated_direct_sink_arrivals_ps"].MemberCount(), 4u);
    EXPECT_TRUE(network["branches"].Empty());
    for (const auto& sink : network["gate_leaf_sinks"].GetArray()) {
      const std::string label = sink.GetString();
      const auto flop = label.substr(0, label.find(':'));
      EXPECT_TRUE(members.emplace(label).second);
      EXPECT_EQ(name, flop < "r4" ? "a" : copy);
      EXPECT_EQ(nodes.at(flop).get_sink_pin("CLK").get_driver_pin().get_master_node().get_name(), name);
      EXPECT_NE(std::ranges::find(found->connections, physical::Connection{flop, "CLK"}), found->connections.end());
    }
  }
  EXPECT_EQ(members.size(), 8u);
  const auto locked = build(fp, 10, 0, 0, copy_sdc);
  for (const auto& t : locked.report["gate_partition_trials"].GetArray()) {
    EXPECT_STREQ(t["decision"].GetString(), "clock_offset");
  }
  // The refused copies leave no trace. The tree itself depends on the arrival budget, so compare under the same one.
  opts.clock_gated_leaves = 0;
  const auto untried = build(fp, 10, 0, 0, copy_sdc);
  opts.clock_gated_leaves = 1;
  EXPECT_EQ(locked.placed.floorplan.nets, untried.placed.floorplan.nets);
  EXPECT_EQ(locked.placed.floorplan.components, untried.placed.floorplan.components);
  auto& obstacle = fp.blockages.emplace_back();
  obstacle.rectangles.push_back({0, 0, 138000, 54400});
  const auto blocked = build(fp, 10, 0, 1, copy_sdc);
  for (const auto& t : blocked.report["gate_partition_trials"].GetArray()) {
    EXPECT_STREQ(t["decision"].GetString(), "no_gate_site");
  }
  EXPECT_EQ(blocked.placed.floorplan.nets, baseline.placed.floorplan.nets);
}

TEST_F(ClockGateMerge, LocalCopyPreservesOtherClockLeaves) {
  // This case needs exactly two leaves on the 28-flop gate to exercise last_gate_leaf.
  opts.clock_source_fanout = opts.clock_leaf_fanout = 24;
  auto fp = copy_fixture();
  auto control = build(fp, 10, 0, .05, copy_sdc);
  opts.clock_gate_clone_trials = 2;
  auto trial = build(fp, 10, 0, 1, copy_sdc);
  const auto attempts = trial.report["gate_clone_trials"].GetArray();
  ASSERT_EQ(attempts.Size(), 2u);
  ASSERT_STREQ(attempts[0]["decision"].GetString(), "accepted");
  EXPECT_STREQ(attempts[1]["decision"].GetString(), "last_gate_leaf");
  const std::string retired = attempts[0]["leaf"].GetString();
  const auto nodes = [](Run& run) {
    std::map<std::string, hhds::Node_class> result;
    for (auto node : run.placed.graph->body().nodes()) {
      result.emplace(node.get_name(), node);
    }
    return result;
  };
  const auto previous = nodes(control);
  const auto current = nodes(trial);
  ASSERT_FALSE(current.contains(retired));
  EXPECT_FALSE(trial.buffers.contains(retired));
  const auto& networks = trial.report["networks"].GetArray();
  const auto copy = std::ranges::find_if(networks, [](const auto& n) { return n.HasMember("cloned_from"); });
  ASSERT_NE(copy, networks.end());
  const std::string name = (*copy)["source_instance"].GetString();
  EXPECT_STREQ((*copy)["source_master"].GetString(), gate_master);
  auto clone = current.at(name);
  for (const auto& pin : {"CLK", "GATE"}) {
    EXPECT_EQ(clone.get_sink_pin(pin).get_driver_pin(), current.at("a").get_sink_pin(pin).get_driver_pin());
  }
  const auto& nets = trial.placed.floorplan.nets;
  const auto direct = std::ranges::find(nets, (*copy)["source_net"].GetString(), &physical::Net::name);
  ASSERT_NE(direct, nets.end());
  EXPECT_EQ(direct->use, "CLOCK");
  std::set<std::string> moved;
  for (const auto& pin : (*copy)["gate_leaf_sinks"].GetArray()) {
    moved.insert(pin.GetString());
  }
  EXPECT_EQ(direct->connections.size(), moved.size() + 1);
  EXPECT_EQ(moved.size(), attempts[0]["sinks"].GetUint());
  for (int i = 0; i < 32; ++i) {
    const auto flop = "r" + std::to_string(i);
    const auto old = previous.at(flop).get_sink_pin("CLK").get_driver_pin().get_master_node().get_name();
    const auto now = current.at(flop).get_sink_pin("CLK").get_driver_pin().get_master_node().get_name();
    if (old == retired) {
      EXPECT_EQ(now, name);
      EXPECT_TRUE(moved.contains(flop + ":CLK"));
      EXPECT_NE(std::ranges::find(direct->connections, physical::Connection{flop, "CLK"}), direct->connections.end());
    } else {
      EXPECT_EQ(now, old);
      EXPECT_FALSE(moved.contains(flop + ":CLK"));
    }
  }
  const auto locked = build(fp, 10, 0, 0, copy_sdc);
  for (const auto& t : locked.report["gate_clone_trials"].GetArray()) {
    EXPECT_STREQ(t["decision"].GetString(), "clock_offset");
  }
  EXPECT_EQ(locked.placed.floorplan.nets, control.placed.floorplan.nets);
  EXPECT_EQ(locked.placed.floorplan.components, control.placed.floorplan.components);
  // The enable driver already serves two clock gates. A third input exceeds
  // its Liberty fanout even if the new gate could drive its own flop group.
  auto lib = file_utils::read_file(opts.liberty).value();
  const auto inv = lib.find("cell (\"sky130_fd_sc_hd__inv_1\")");
  ASSERT_NE(inv, std::string::npos);
  const auto output = lib.find("pin (\"Y\")", inv);
  ASSERT_NE(output, std::string::npos);
  lib.insert(lib.find('{', output) + 1, "\n max_fanout : 2;\n");
  opts.liberty = (std::filesystem::path(opts.output_dir) / "enable_limit.lib").string();
  std::ofstream(opts.liberty) << lib;
  opts.technology_cache.reset();
  auto cell = fp.components.front();
  cell.name = "enable_inv";
  cell.macro = inverter_master;
  cell.place.x = 4600;
  fp.components.push_back(cell);
  std::ranges::find(fp.nets, "en", &physical::Net::name)->connections = {
      {    "PIN", "en"},
      {cell.name,  "A"}
  };
  fp.nets.push_back({
      "gates_en", {{cell.name, "Y"}, {"a", "GATE"}, {"b", "GATE"}}
  });
  auto limited = build(fp, 10, 0, 1, copy_sdc);
  const auto events = limited.report["gate_clone_trials"].GetArray();
  ASSERT_EQ(events.Size(), 2u);
  for (const auto& event : events) {
    EXPECT_STREQ(event["decision"].GetString(), "clone_input_fanout");
  }
}
TEST_F(ClockGateMerge, ElectricallyLimitedCopyUsesOnlyAnEquivalentAllowedGateMaster) {
  const std::string old = gate_master;
  const std::string good = "larger_gate", wrong = "different_latch";
  auto lib = file_utils::read_file(opts.liberty).value();
  auto lef = file_utils::read_file(opts.lefs[1]).value();
  const auto at = lib.find("cell (\"" + old + "\")");
  const auto end = lib.find("cell (\"sky130_fd_sc_hd__sdlclkp", at);
  ASSERT_NE(at, std::string::npos);
  ASSERT_NE(end, std::string::npos);
  auto strong = lib.substr(at, end - at);
  strong.replace(strong.find(old), old.size(), good);
  auto different = strong;
  different.replace(different.find(good), good.size(), wrong);
  const auto row = different.find("L L : - : L");
  ASSERT_NE(row, std::string::npos);
  different.replace(row, 11, "L L : - : H");
  lib.insert(end, strong + different);
  const auto output = lib.find("pin (\"GCLK\")", at);
  lib.insert(lib.find('{', output) + 1, "\n max_fanout : 4;\n");
  const auto header = lef.find("MACRO " + old), tail = lef.find("END " + old, header);
  ASSERT_NE(header, std::string::npos);
  ASSERT_NE(tail, std::string::npos);
  const auto macro = lef.substr(header, tail + old.size() + 4 - header);
  for (const auto& name : {good, wrong}) {
    auto extra = macro;
    extra.replace(extra.rfind(old), old.size(), name);
    extra.replace(extra.find(old), old.size(), name);
    lef.insert(lef.rfind("END LIBRARY"), extra + "\n");
  }
  opts.liberty = opts.output_dir + "/clones.lib";
  opts.lefs[1] = opts.output_dir + "/clones.lef";
  std::ofstream(opts.liberty) << lib;
  std::ofstream(opts.lefs[1]) << lef;
  opts.clock_gate_clone_trials = 1;
  // With leaves of 12 sinks the copy saves a buffer.
  const auto source_fanout = std::exchange(opts.clock_source_fanout, 12), leaf_fanout = std::exchange(opts.clock_leaf_fanout, 12);
  auto fp = copy_fixture();
  auto trial = build(fp, 10, 0, 1, copy_sdc);
  const auto attempts = trial.report["gate_clone_trials"].GetArray();
  ASSERT_GT(attempts.Size(), 0u);
  const auto& event = attempts[0];
  ASSERT_STREQ(event["decision"].GetString(), "accepted");
  ASSERT_STREQ(event["master"].GetString(), good.c_str());
  std::string instance = event["instance"].GetString();
  bool bound = false;
  for (auto node : trial.placed.graph->body().nodes()) {
    if (node.get_name() == instance) {
      bound = true;
      EXPECT_EQ(node.get_subnode_io()->get_name(), good);
    }
  }
  EXPECT_TRUE(bound);
  auto cell = std::ranges::find(trial.placed.floorplan.components, instance, &physical::Component::name);
  ASSERT_NE(cell, trial.placed.floorplan.components.end());
  EXPECT_EQ(cell->macro.str(), good);
  for (bool lock_size : {true, false}) {
    opts.runtime_policy = std::make_shared<Mutation_policy>();
    opts.runtime_policy->no_sizing = lock_size;
    if (!lock_size) {
      opts.resize_dont_use = {good};
    }
    auto blocked = build(fp, 10, 0, 1, copy_sdc);
    const auto events = blocked.report["gate_clone_trials"].GetArray();
    ASSERT_GT(events.Size(), 0u);
    for (const auto& e : events) {
      EXPECT_STREQ(e["decision"].GetString(), "clone_drive_limit");
    }
  }
  // Both equivalent cells now meet the same load. A zero arrival budget
  // rejects the original size; the alternative must receive a separate STA trial.
  opts.runtime_policy.reset();
  opts.resize_dont_use.clear();
  opts.clock_source_fanout = source_fanout;
  opts.clock_leaf_fanout = leaf_fanout;
  opts.clock_gate_clone_trials = 12;
  opts.liberty = opts.output_dir + "/clone_timing.lib";
  lib.erase(lib.find("max_fanout : 4;", output), std::string("max_fanout : 4;").size());
  std::ofstream(opts.liberty) << lib;
  auto retries = build(fp, 10, 0, 0);
  std::set<std::string> measured;
  for (const auto& e : retries.report["gate_clone_trials"].GetArray()) {
    if (e.HasMember("setup_ps")) {
      measured.emplace(e["master"].GetString());
      EXPECT_STREQ(e["decision"].GetString(), "clock_offset");
    }
  }
  EXPECT_EQ(measured, (std::set<std::string>{old, good}));
  // Before parent construction the same equivalence filter applies. There
  // are more than two groups, so the donor needs a residual tree. Its
  // full fanout must survive every rejected location and drive.
  opts.clock_gate_clone_trials = 0;
  opts.clock_balance = true;
  opts.clock_gated_leaves = 1;
  const auto partition_masters = [&]() {
    const auto run = build(fp, 10, 0, 0, copy_sdc);
    std::set<std::string> masters;
    for (const auto& t : run.report["gate_partition_trials"].GetArray()) {
      EXPECT_FALSE(t["direct_residual"].GetBool());
      EXPECT_STRNE(t["master"].GetString(), wrong.c_str());
      if (t.HasMember("setup_ps")) {
        EXPECT_STREQ(t["decision"].GetString(), "clock_offset");
        EXPECT_TRUE(t.HasMember("limiting_pin"));
        masters.emplace(t["master"].GetString());
      }
    }
    for (const auto& network : run.report["networks"].GetArray()) {
      if (std::string_view(network["source_instance"].GetString()) == "a") {
        EXPECT_EQ(network["sinks"].GetUint(), 28u);
        EXPECT_FALSE(network["branches"].Empty());
      }
    }
    return masters;
  };
  EXPECT_EQ(partition_masters(), (std::set<std::string>{old, good}));
  opts.runtime_policy = std::make_shared<Mutation_policy>();
  opts.runtime_policy->no_sizing = true;
  EXPECT_EQ(partition_masters(), (std::set<std::string>{old}));
  opts.runtime_policy->no_resynthesis = true;
  EXPECT_TRUE(partition_masters().empty());
}
TEST_F(ClockGateMerge, UnrelatedInternalExceptionRemainsEffectiveAndReferencedGatesSurvive) {
  auto unrelated = build(pair(), 10, 2, .05, "set_false_path -to [get_pins r0/D]\n");
  ASSERT_EQ(unrelated.report["gate_merge_trials"].Size(), 2u);
  EXPECT_EQ(unrelated.buffers.size(), 2u);
  auto protected_gate = build(pair(), 10, 2, .05, "set_false_path -to [get_pins a/GATE]\n");
  EXPECT_TRUE(protected_gate.report["gate_merge_trials"].Empty());
  EXPECT_EQ(protected_gate.buffers.size(), 3u);
  // The queries are quiet before CTS; the ECO changes the resolved command
  // after buffering even though the script never names a gate instance.
  auto conditional = build(pair(), 10, 2, .05, "if {[llength [get_cells -quiet __pcrs_clk_*]] == 3} {set_output_delay -clock io_aclk 1 [get_ports q0]}\n");
  ASSERT_EQ(conditional.report["gate_merge_trials"].Size(), 2u);
  for (const auto& trial : conditional.report["gate_merge_trials"].GetArray()) {
    EXPECT_STREQ(trial["decision"].GetString(), "constraint_targets_changed");
  }
  EXPECT_EQ(conditional.buffers.size(), 3u);
}
}  // namespace
}  // namespace livehd::placement
