// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pass/route/pin_windows.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <tuple>

#include "gtest/gtest.h"
#include "inou/lefdef/physical.hpp"
#include "pass/route/window_choices.hpp"
#include "pass/route/window_choices_solver.hpp"

namespace {
namespace ph = livehd::physical;
namespace rt = livehd::routing;
namespace fs = std::filesystem;

void write_rows_and_tracks(std::ostream& out) {
  out << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN window ;\n"
      << "UNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 30360 10880 ) ;\n";
  for (int r = 0; r < 4; ++r) {
    out << "ROW row" << r << " unithd 0 " << 2720 * r << (r % 2 ? " FS" : " N") << " DO 66 BY 1 STEP 460 0 ;\n";
  }
  for (auto [layer, offset, pitch] : {
           std::tuple{ "li1",  230,  460},
           {"met1",  170,  340},
           {"met2",  230,  460},
           {"met3",  340,  680},
           {"met4",  460,  920},
           {"met5", 1700, 3400}
  }) {
    for (char axis : {'X', 'Y'}) {
      out << "TRACKS " << axis << ' ' << offset << " DO " << ((axis == 'X' ? 30360 : 10880) - offset) / pitch + 1 << " STEP " << pitch << " LAYER " << layer
          << " ;\n";
    }
  }
}

TEST(WindowChoiceSolver, LearnsExactMultiRouteNogoods) {
  struct Option {
    livehd::routing::detail::Window_score score;
    std::set<size_t> conflicts;
    bool disabled = false;
  };
  using Domain = std::vector<size_t>;
  std::vector<Option> options{
      {{{1, 0, 0, 0}}, {}, false},
      {{{0, 0, 0, 0}}, {}, false},
      {{{1, 0, 0, 0}}, {}, false},
      {{{0, 0, 0, 0}}, {}, false},
      {{{1, 0, 0, 0}}, {}, false},
      {{{0, 0, 0, 0}}, {}, false},
      {{{1, 0, 0, 0}}, {}, false},
      {{{0, 0, 0, 0}}, {}, false},
  };
  const std::vector<Domain> domains{
      {0, 1},
      {2, 3},
      {4, 5},
      {6, 7}
  };
  const std::vector<livehd::routing::detail::Window_nogood> nogoods{{{1, 3, 5}}};
  size_t states = 0;
  const auto picked = livehd::routing::detail::assign_window_choices(domains, options, nogoods, states);
  ASSERT_TRUE(picked);
  EXPECT_GT(states, 0u);
  EXPECT_FALSE((*picked)[0] == 1 && (*picked)[1] == 3 && (*picked)[2] == 5);
  EXPECT_EQ(std::count_if(picked->begin(), picked->begin() + 3, [](size_t v) { return v % 2 == 1; }), 2);
  EXPECT_EQ((*picked)[3], 7u);
}

TEST(WindowChoiceSolver, RanksSetupAndHoldUrgencyByWorstPinSlack) {
  struct Slack {
    std::string pin;
    double slack_ps;
    std::optional<double> hold_slack_ps;
  };
  const std::vector<std::string> pins{"a:Y", "b:A"};
  // The same path in a technology a hundred times as fast has the same priorities.
  for (const double scale : {1., .01}) {
    const std::vector<Slack> slacks{
        {"a:Y", -2.4 * scale,   8.0 * scale},
        {"b:A",  6.0 * scale, -18.1 * scale}
    };
    const auto risks = livehd::routing::detail::make_window_pin_timing_risks(slacks);
    EXPECT_EQ(risks.at("a:Y"), 133);
    EXPECT_EQ(livehd::routing::detail::window_timing_risk(pins, risks, false), 1000);
    EXPECT_EQ(livehd::routing::detail::window_timing_risk(pins, risks, true), 1000);
  }
  const auto noncritical_risks = livehd::routing::detail::make_window_pin_timing_risks(std::vector<Slack>{
      {"a:Y", 3.0, 1.0}
  });
  EXPECT_EQ(livehd::routing::detail::window_timing_risk(std::vector<std::string>{"a:Y"}, noncritical_risks, false), 0);
  EXPECT_EQ(livehd::routing::detail::window_timing_risk(std::vector<std::string>{"a:Y"}, noncritical_risks, true), 1);

  const auto extreme_risks = livehd::routing::detail::make_window_pin_timing_risks(std::vector<Slack>{
      {"a:Y", -std::numeric_limits<double>::max(),                                      0.0},
      {"b:A",                                 0.0, -std::numeric_limits<double>::infinity()}
  });
  EXPECT_EQ(extreme_risks.at("a:Y"), 1000);
  EXPECT_EQ(extreme_risks.at("a:Y"), extreme_risks.at("b:A"));
  EXPECT_LE(extreme_risks.at("a:Y"), std::numeric_limits<int64_t>::max() / static_cast<int64_t>(livehd::routing::detail::window_choice_state_limit));
}

TEST(WindowChoiceSolver, RanksPassingPinsInsideTimingMargin) {
  struct Slack {
    std::string pin;
    double slack_ps;
    std::optional<double> hold_slack_ps;
  };
  for (const double scale : {1., .01}) {
    const auto urgency = livehd::routing::detail::make_window_pin_timing_urgencies(
        std::vector<Slack>{
            {"critical:Q",  20.0 * scale,  40.0 * scale},
            {    "near:Q",  65.2 * scale,  85.2 * scale},
            {    "safe:Q", 140.0 * scale, 180.0 * scale}
    },
        100 * scale);
    EXPECT_EQ(urgency.at("critical:Q").setup, 100);
    EXPECT_EQ(urgency.at("near:Q").setup, 55);
    EXPECT_EQ(urgency.at("safe:Q").setup, 0);
    EXPECT_EQ(urgency.at("critical:Q").hold, 100);
    EXPECT_EQ(urgency.at("near:Q").hold, 55);
    EXPECT_EQ(urgency.at("safe:Q").hold, 0);
  }

  EXPECT_TRUE(livehd::routing::detail::make_window_pin_timing_urgencies(
                  std::vector<Slack>{
                      {"critical:Q", -10.0, std::nullopt}
  },
                  0)
                  .empty());
}

TEST(PinWindows, JointChoiceDiscardsIncompatibleWiresAndRestoresAccess) {
  const auto dir = fs::path(std::getenv("TEST_TMPDIR")) / "joint";
  fs::create_directories(dir);
  rt::Frame frame;
  frame.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  frame.input_def = (dir / "input.def").string();
  frame.output_def = (dir / "complete.def").string();
  {
    std::ofstream out(frame.input_def);
    write_rows_and_tracks(out);
    out << "COMPONENTS 4 ;\n- a sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\n"
        << "- b sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\n"
        << "- c sky130_fd_sc_hd__inv_1 + PLACED ( 4600 8160 ) FS ;\n"
        << "- d sky130_fd_sc_hd__inv_1 + PLACED ( 20240 8160 ) FS ;\nEND COMPONENTS\n"
        << "NETS 2 ;\n- lower ( a Y ) ( b A ) ;\n- upper ( c Y ) ( d A ) ;\nEND NETS\nEND DESIGN\n";
  }
  rt::Settings settings;
  settings.verify = true;
  const auto routed = rt::route_frame(frame, settings);
  ASSERT_TRUE(routed.findings.empty());
  ASSERT_EQ(routed.access.size(), 2u);
  const auto complete = ph::read_def(frame.output_def);
  auto base = complete;
  base.nets[0].wires.clear();
  auto wrong = complete;
  wrong.nets[0].wires = {complete.nets[1].wires.front()};
  wrong.nets[0].wires.edit().front().paths.resize(1);
  rt::Window_choices choices;
  rt::collect_window_choices(choices, base, wrong, {"lower"}, {});
  rt::collect_window_choices(choices, base, complete, {"lower"}, routed.access);
  const std::vector<rt::Blocked_pin> opens{
      {"lower", "b", "b/A", 20240, 2720}
  };
  frame.output_def = (dir / "candidate.def").string();
  const auto limited = rt::combine_window_choices(choices, base, frame, settings, opens, 1);
  EXPECT_EQ(limited.checks, 1);
  EXPECT_TRUE(limited.changed.empty());
  const auto closed = rt::combine_window_choices(choices, base, frame, settings, opens, 4);
  EXPECT_GT(closed.checks, 1);
  EXPECT_EQ(closed.changed, (std::set<std::string>{"lower"}));
  EXPECT_TRUE(closed.checked.findings.empty());
  ASSERT_EQ(closed.checked.access.size(), 1u);
  EXPECT_EQ(closed.checked.access.front().net, "lower");
  EXPECT_EQ(ph::read_def(frame.output_def).nets, complete.nets);

  // Removing a redundant copy lowers the wire proxy on a net with negative setup slack.
  auto longer = complete;
  const auto duplicate = longer.nets[0].wires.front();
  longer.nets[0].wires.push_back(duplicate);
  frame.pin_slack = {
      {"b:A",  -10},
      {"d:A", -200}
  };
  rt::Window_choices timing_choices;
  rt::collect_window_choices(timing_choices, longer, complete, {"lower"}, routed.access);
  const auto outside_margin = rt::combine_window_choices(timing_choices, longer, frame, settings, {}, 4, 100);
  EXPECT_EQ(outside_margin.checks, 0);
  EXPECT_TRUE(outside_margin.changed.empty());
  const auto improved = rt::combine_window_choices(timing_choices, longer, frame, settings, {}, 4, 250);
  EXPECT_EQ(improved.checks, 1);
  EXPECT_EQ(improved.changed, (std::set<std::string>{"lower"}));
  EXPECT_TRUE(improved.checked.findings.empty());

  rt::Frame inspect;
  inspect.input_def = frame.output_def;
  inspect.lefs = frame.lefs;
  auto verify = rt::fixed_route_verifier(inspect, settings);
  EXPECT_TRUE(verify().findings.empty());
  ph::write_def(wrong, inspect.input_def);
  const auto invalid = verify();
  EXPECT_FALSE(invalid.verify_findings.empty());
  EXPECT_EQ(invalid.stats, rt::verify_frame(inspect, settings).stats);
  ph::write_def(complete, inspect.input_def);
  const auto repaired = verify();
  EXPECT_TRUE(repaired.findings.empty());
  EXPECT_TRUE(repaired.verify_findings.empty());
  EXPECT_EQ(repaired.stats, rt::verify_frame(inspect, settings).stats);
}

class PinWindowTerminalLimit : public ::testing::TestWithParam<int> {};

TEST_P(PinWindowTerminalLimit, AClosedWindowPreservesSitesAndFixedWires) {
  const auto dir = fs::path(std::getenv("TEST_TMPDIR")) / std::to_string(GetParam());
  fs::create_directories(dir);
  rt::Frame frame;
  frame.input_def = (dir / "frame.def").string();
  frame.output_def = (dir / "routed.def").string();
  frame.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  {
    std::ofstream out(frame.input_def);
    write_rows_and_tracks(out);
    out << "COMPONENTS 4 ;\n- a sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\n"
        << "- b sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\n"
        << "- c sky130_fd_sc_hd__inv_1 + PLACED ( 4600 8160 ) FS ;\n"
        << "- d sky130_fd_sc_hd__inv_1 + PLACED ( 20240 8160 ) FS ;\nEND COMPONENTS\n"
        << "NETS 2 ;\n- open ( a Y ) ( b A ) ;\n- adjacent ( d Y ) ( c A ) ;\nEND NETS\nEND DESIGN\n";
  }
  // Route the neighbor first. Its metal becomes immutable input to the next pass.
  rt::Settings first;
  first.only = (dir / "first.nets").string();
  std::ofstream(first.only) << "adjacent\n";
  rt::route_frame(frame, first);
  auto before = ph::read_def(frame.output_def);
  ASSERT_FALSE(before.nets[1].wires.empty());
  frame.floorplan = std::make_shared<const ph::Floorplan>(before);
  rt::Settings settings;
  settings.verify = true;
  rt::Outcome outcome;
  outcome.stats = R"({"expansions":0})";
  outcome.findings["verify_nets_without_wires"] = 1;
  outcome.blocked_pins = {
      {"open", "b", "b/A", 20240, 2720}
  };
  const auto tech = ph::read_lef(frame.lefs);
  rt::repair_pin_windows(frame, settings, tech, 0, outcome);
  EXPECT_EQ(outcome.blocked_pins.size(), 1u);
  settings.work_limit = 1;
  outcome.stats = R"({"expansions":1})";
  rt::repair_pin_windows(frame, settings, tech, 1, outcome);
  EXPECT_EQ(outcome.blocked_pins.size(), 1u);
  EXPECT_FALSE(fs::exists(dir / "post_window.json"));
  settings.work_limit = 0;
  settings.verify_report = (dir / "findings.tsv").string();
  rt::repair_pin_windows(frame, settings, tech, 1, outcome, 0, GetParam());
  std::ifstream report(dir / "post_window.json");
  const std::string summary{std::istreambuf_iterator<char>(report), {}};
  EXPECT_EQ(summary.find("\"terminal_window_sites\":1") != std::string::npos, GetParam() >= 2);
  EXPECT_TRUE(fs::is_regular_file(settings.verify_report));
  EXPECT_TRUE(outcome.blocked_pins.empty());
  EXPECT_TRUE(outcome.findings.empty());
  auto after = ph::read_def(frame.output_def);
  EXPECT_EQ(after.components, before.components);
  EXPECT_FALSE(after.nets[0].wires.empty());
  EXPECT_TRUE(after.nets[1].wires == before.nets[1].wires);
}
INSTANTIATE_TEST_SUITE_P(DisabledBelowAndAtLimit, PinWindowTerminalLimit, ::testing::Values(0, 1, 2));

class PinWindowBatch : public ::testing::TestWithParam<bool> {};

TEST_P(PinWindowBatch, AVerifiedPartialBatchRetainsTheOtherOpen) {
  const auto dir = fs::path(std::getenv("TEST_TMPDIR")) / (GetParam() ? "endpoints" : "batch");
  fs::create_directories(dir);
  rt::Frame frame;
  frame.output_def = (dir / "routed.def").string();
  frame.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  {
    std::ofstream out(frame.output_def);
    write_rows_and_tracks(out);
    out << "COMPONENTS 4 ;\n- a sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\n"
        << "- b sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\n"
        << "- c sky130_fd_sc_hd__inv_1 + PLACED ( 4600 8160 ) FS ;\n"
        << "- d sky130_fd_sc_hd__inv_1 + PLACED ( 20240 8160 ) FS ;\nEND COMPONENTS\n"
        << "NETS 2 ;\n- first ( a Y ) ( b A ) ;\n- second ( d Y ) ( c A ) ;\nEND NETS\nEND DESIGN\n";
  }
  frame.floorplan = std::make_shared<const ph::Floorplan>(ph::read_def(frame.output_def));
  const auto tech = ph::read_lef(frame.lefs);
  rt::Settings settings;
  settings.verify = true;
  rt::Outcome outcome;
  outcome.stats = R"({"expansions":0})";
  outcome.findings["verify_nets_without_wires"] = 2;
  outcome.blocked_pins = {
      {"second", "c", "c/A",  4600, 8160},
      { "first", "b", "b/A", 20240, 2720}
  };
  rt::repair_pin_windows(frame, settings, tech, 1, outcome, 0, 0, 2, 4, GetParam() ? 1 : 0);
  ASSERT_EQ(outcome.blocked_pins.size(), 1u);
  EXPECT_EQ(outcome.blocked_pins.front().net, "second");
  EXPECT_EQ(outcome.blocked_pins.front().pin, "c/A");
  EXPECT_EQ(outcome.findings.at("verify_nets_without_wires"), 1);
  const auto partial = ph::read_def(frame.output_def);
  ASSERT_FALSE(partial.nets[0].wires.empty());
  EXPECT_TRUE(partial.nets[1].wires.empty());
  if (GetParam()) {
    settings.clock_nets = (dir / "clock_pins").string();
    std::ofstream(settings.clock_nets) << "c/A\n";
    rt::repair_pin_windows(frame, settings, tech, 1, outcome, 0, 0, 0, 4, 1);
    EXPECT_EQ(outcome.blocked_pins.size(), 1u);
    EXPECT_EQ(ph::read_def(frame.output_def).nets, partial.nets);
    settings.clock_nets.clear();
  }
  rt::repair_pin_windows(frame, settings, tech, 1, outcome, 0, 0, 2, 4, GetParam() ? 1 : 0);
  EXPECT_TRUE(outcome.blocked_pins.empty());
  EXPECT_TRUE(outcome.findings.empty());
  const auto closed = ph::read_def(frame.output_def);
  EXPECT_EQ(closed.components, frame.floorplan->components);
  EXPECT_EQ(closed.nets[0].wires, partial.nets[0].wires);
  EXPECT_FALSE(closed.nets[1].wires.empty());
}

INSTANTIATE_TEST_SUITE_P(TerminalAndEndpointGroups, PinWindowBatch, ::testing::Bool());

TEST(PinWindows, TimingTrialsRunWhenEveryNetIsAlreadyRouted) {
  const auto dir = fs::path(std::getenv("TEST_TMPDIR")) / "timing-only";
  fs::create_directories(dir);
  rt::Frame frame;
  frame.input_def = (dir / "input.def").string();
  frame.output_def = (dir / "routed.def").string();
  frame.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  {
    std::ofstream out(frame.input_def);
    write_rows_and_tracks(out);
    out << "COMPONENTS 4 ;\n- a sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\n"
        << "- b sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\n"
        << "- c sky130_fd_sc_hd__inv_1 + PLACED ( 4600 8160 ) FS ;\n"
        << "- d sky130_fd_sc_hd__inv_1 + PLACED ( 20240 8160 ) FS ;\nEND COMPONENTS\n"
        << "NETS 2 ;\n- lower ( a Y ) ( b A ) ;\n- upper ( c Y ) ( d A ) ;\nEND NETS\nEND DESIGN\n";
  }
  rt::Settings settings;
  settings.verify = true;
  auto outcome = rt::route_frame(frame, settings);
  ASSERT_TRUE(outcome.findings.empty());
  ASSERT_TRUE(outcome.blocked_pins.empty());
  const auto original = ph::read_def(frame.output_def);
  auto handoff = ph::read_def(frame.input_def);
  handoff.nets[1].wires = original.nets[1].wires;
  frame.floorplan = std::make_shared<const ph::Floorplan>(std::move(handoff));
  frame.pin_slack = {
      {"b:A", 40.0, 70.0}
  };
  const auto tech = ph::read_lef(frame.lefs);
  rt::repair_pin_windows(frame, settings, tech, 1, outcome, 0, 0, 0, 4, 1, 100.0);
  std::ifstream report(dir / "post_window.json");
  const std::string summary{std::istreambuf_iterator<char>(report), {}};
  EXPECT_NE(summary.find("\"timing_trials\":1"), std::string::npos);
  EXPECT_TRUE(outcome.findings.empty());
  EXPECT_TRUE(outcome.blocked_pins.empty());
  EXPECT_EQ(ph::read_def(frame.output_def).nets, original.nets);
}

TEST(PinWindows, APartialProbeCannotReplaceTheCompleteNet) {
  const auto dir = fs::path(std::getenv("TEST_TMPDIR"));
  rt::Frame frame;
  frame.output_def = (dir / "broadcast.def").string();
  frame.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  {
    std::ofstream out(frame.output_def);
    write_rows_and_tracks(out);
    out << "COMPONENTS 11 ;\n";
    for (int i = 0; i < 11; ++i) {
      out << "- c" << i << " sky130_fd_sc_hd__inv_1 + PLACED ( " << 2300 * i << " 2720 ) FS ;\n";
    }
    out << "END COMPONENTS\nNETS 1 ;\n- bus ( c0 Y )";
    for (int i = 1; i < 11; ++i) {
      out << " ( c" << i << " A )";
    }
    out << " ;\nEND NETS\nEND DESIGN\n";
  }
  frame.floorplan = std::make_shared<const ph::Floorplan>(ph::read_def(frame.output_def));
  rt::Settings settings;
  settings.verify = true;
  settings.work_limit = 1;
  rt::Outcome outcome;
  outcome.stats = R"({"expansions":0})";
  outcome.findings["verify_nets_without_wires"] = 1;
  outcome.blocked_pins = {
      {"bus", "c1", "c1/A", 2300, 2720}
  };
  const auto tech = ph::read_lef(frame.lefs);
  rt::repair_pin_windows(frame, settings, tech, 2, outcome, 1);
  std::ifstream report(dir / "post_window.json");
  const std::string summary{std::istreambuf_iterator<char>(report), {}};
  EXPECT_NE(summary.find("\"probes\":1"), std::string::npos);
  EXPECT_NE(summary.find("\"trials\":0"), std::string::npos);
  EXPECT_EQ(ph::read_def(frame.output_def).nets, frame.floorplan->nets);
  EXPECT_EQ(outcome.blocked_pins.size(), 1u);
}

}  // namespace
