// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "repair.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numeric>
#include <regex>
#include <set>

#include "attrs.hpp"
#include "growth_budget.hpp"
#include "gtest/gtest.h"
#include "inou/lefdef/mapped_graph.hpp"
#include "legroute_test_frame.hpp"
#include "node_util.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/opentimer/pass_opentimer.hpp"
#include "pass/synth/io_resynth.hpp"
#include "pass/timing/physical_rank.hpp"
#include "placement_technology.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "steiner_repair.hpp"
#include "wirelength_factor.hpp"
#include "wirelength_register.hpp"
namespace livehd::placement {
namespace {
namespace gu = graph_util;
TEST(GlobalBufferPlan, UsesTheFootprintOfEachPlannedStrength) {
  livehd::physical::Technology tech;
  tech.macros["small"].width = 2;
  tech.macros["small"].height = 1.5;
  tech.macros["large"].width = 5;
  tech.macros["large"].height = 2;
  livehd::gcell::Buffer_assignments plans;
  plans["a"].master = "small";
  plans["a"].instances = {"a0", "a1"};
  plans["b"].master = "small";
  plans["b"].instances = {"b0", "b1", "b2"};
  plans["b"].masters = {"small", "large", "large"};
  const auto size = livehd::placement::global_buffer_plan_size(plans, tech);
  EXPECT_EQ(size.cells, 5u);
  EXPECT_DOUBLE_EQ(size.area_um2, 29);
}

// Repeaters of two rows that the plan put into the open part of a macro margin stay there when they are realized.
TEST(GlobalBufferPlan, TallRepeatersKeepTheirPlacesInAMacroMargin) {
  Legroute_test_frame f;
  f.tech.macros["tall"] = f.tech.macros.at("inv");
  f.tech.macros.at("tall").height = .5;
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 8;
  ram.height = 1;
  for (int y : {0, 2000}) {  // the margins fill the channel between the macros
    f.fp.components[f.cell("ram", 1000, y)].place.status = physical::Status::FIXED;
  }
  const size_t first = f.fp.components.size();
  for (int x = 1200; x < 9000; x += 1000) {
    f.fp.components[f.cell("tall", x, 1250)].name = std::string(gcell::kRepeater_prefix) + std::to_string(x);
  }
  gcell::Hints tiles;
  tiles.tile_w = 500;
  tiles.tile_h = 1000;
  tiles.cols = 20;
  tiles.rows = 4;
  Options options;
  options.cell_halo = std::pair{.5, .5};
  options.realizing_buffers = options.plan_global_buffers = true;
  for (const bool open : {true, false}) {
    SCOPED_TRACE(open);
    options.legroute_options.margin_repeaters = open;
    Result placed;
    placed.floorplan = f.fp;
    placed.buffer_plan = std::make_shared<gcell::Hints>(tiles);
    anchor_late_multirow_cells(f.tech, placed, options, first);
    for (size_t i = first; i < f.fp.components.size(); ++i) {
      const auto& before = f.fp.components[i].place;
      const auto& after = placed.floorplan.components[i].place;
      EXPECT_EQ(before.x == after.x && before.y == after.y, open);
    }
  }
}

TEST(WirelengthFactor, RefactorsAndOrXorAndRejectsWrongPinOrder) {
  const auto make = [](std::string name, std::vector<std::string> inputs, std::string function) {
    liberty::Comb_cell cell;
    cell.name = std::move(name);
    cell.inputs = std::move(inputs);
    cell.function = std::move(function);
    cell.output = "Y";
    cell.area = 1;
    return cell;
  };
  std::map<std::string, liberty::Comb_cell> library;
  for (const auto& [name, fn] : std::map<std::string, std::string>{
           {"AND", "A & B"},
           { "OR", "A | B"},
           {"XOR", "A ^ B"}
  }) {
    library.emplace(name, make(name, {"A", "B"}, fn));
  }
  for (const auto& fn : {"(A & B) | C", "(A | B) & C", "A ^ B ^ C", "(!A & B) | (A & C)"}) {
    const auto source = make("wide", {"A", "B", "C"}, fn);
    const auto factors = wire_factors(source, library);
    ASSERT_FALSE(factors.empty()) << fn;
    for (const auto& factor : factors) {
      EXPECT_TRUE(equivalent_factor(source, factor, library));
    }
    auto bad = factors.front();
    bad.bound[0] = bad.bound[1];
    EXPECT_FALSE(equivalent_factor(source, bad, library));
  }
}
TEST(WirelengthFactor, PushesInputPhaseAcrossIndependentSideInputs) {
  std::map<std::string, liberty::Comb_cell> lib;
  const auto add = [&](std::string name, std::vector<std::string> inputs, std::string fn) {
    liberty::Comb_cell c;
    c.name = name;
    c.inputs = std::move(inputs);
    c.function = std::move(fn);
    c.output = "Y";
    c.area = 1;
    lib.emplace(name, c);
  };
  add("NAND", {"A", "B"}, "!(A & B)");
  add("AND", {"A", "B"}, "A & B");
  add("NOT", {"A"}, "!A");
  add("ANDNOT", {"A", "B"}, "!A & B");
  const auto absorbed = wire_push(lib.at("AND"), lib.at("NOT"), 0, lib);
  ASSERT_TRUE(absorbed);
  EXPECT_TRUE(absorbed->bypass);
  EXPECT_EQ(absorbed->root, "NAND");
  const auto pushed = wire_push(lib.at("AND"), lib.at("AND"), 0, lib);
  ASSERT_TRUE(pushed);
  EXPECT_FALSE(pushed->bypass);
  EXPECT_EQ(pushed->load, "ANDNOT");
  lib.erase("ANDNOT");
  EXPECT_FALSE(wire_push(lib.at("AND"), lib.at("AND"), 0, lib));
}
class Buffer_repair : public ::testing::Test {
protected:
  hhds::GraphLibrary source, flat;
  std::shared_ptr<hhds::Graph> graph;
  Options options;
  std::unique_ptr<livehd::opentimer::Physical_session> timing_session;
  void SetUp() override {
    // Repair fixtures use a controlled plain frame, independent of the
    // production floorplan/macro pipeline and its density policy.
    options.optimization_pending = true;  // Exercise the post-placement repair API.
    options.route_handoff = false;        // Exercise legal placement and row-preserving repairs.
    options.fp_place = options.final_cells = options.macro_snap = options.fp_auto = false;
    options.scale_macro_density = options.exact_macro_density = options.adaptive_density = options.routability = false;
    options.macro_overlap_weight = options.macro_jitter = 0;
    options.io_iterations = options.schedule_iterations = 0;
    options.halo_x = options.halo_y = 0;
    options.core_margin = 0;  // tiny frames sized for the repairs below, die == core
    options.utilization = .5;
    options.density = .8;
    options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
    options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
    options.iterations = 10;
    options.macro_timing_interval = 0;  // Existing repair fixtures isolate FP or post-placement repair.
    options.final_timing_start = 0;     // Short fixture: exercise in-loop timing.
    options.bins = 8;
    options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/" + ::testing::UnitTest::GetInstance()->current_test_info()->name();
    const auto io = source.create_io("top");
    io->add_input("a", 0);
    io->set_bits("a", 1);
    io->add_output("y", 0);
    io->set_bits("y", 1);
    graph = io->create_graph();
    gu::set_bits(graph->get_input_pin("a"), 1);
  }
  hhds::Pin_class gate(std::string master, std::string name, hhds::Pin_class driver) {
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
  void fork_library(bool mixed, bool accessible);
  void fork_trial(bool mixed, unsigned left_loads, bool accessible);
  void add_allowed_buffer_variant() {
    // The small checked-in library contains only buf_1. Add a distinct,
    // stronger identity with the same pin/footprint and legal physical shape.
    std::filesystem::create_directories(options.output_dir);
    std::ifstream lib_input(options.liberty);
    std::string lib{std::istreambuf_iterator<char>(lib_input), {}};
    const auto end = lib.rfind('}');
    ASSERT_NE(end, std::string::npos);
    lib.insert(end,
               R"(cell(sky130_fd_sc_hd__buf_2) { area: 1; cell_footprint: "sky130_fd_sc_hd__buf";
                  pin(A) {direction: input; capacitance: 0.1;}
                  pin(X) {direction: output; function: "A"; max_capacitance: 1000;
                    timing() {related_pin: "A"; cell_rise(t) {index_1("0.001"); index_2("0.001,0.021"); values("0.001,0.003");}}}})");
    options.liberty = options.output_dir + "/allowed.lib";
    std::ofstream(options.liberty) << lib;
    std::ifstream lef_input(options.lefs.back());
    std::string lef{std::istreambuf_iterator<char>(lef_input), {}};
    const std::string from = "sky130_fd_sc_hd__buf_1", to = "sky130_fd_sc_hd__buf_2";
    const auto begin = lef.find("MACRO " + from), finish = lef.find("END " + from, begin);
    ASSERT_NE(begin, std::string::npos);
    ASSERT_NE(finish, std::string::npos);
    auto macro = lef.substr(begin, finish + 4 + from.size() - begin);
    for (auto at = macro.find(from); at != std::string::npos; at = macro.find(from, at + to.size())) {
      macro.replace(at, from.size(), to);
    }
    options.lefs.push_back(options.output_dir + "/allowed.lef");
    std::ofstream(options.lefs.back()) << "VERSION 5.8 ;\n" << macro << "\nEND LIBRARY\n";
  }
  void enable_floorplan() {
    std::filesystem::create_directories(options.output_dir);
    std::ifstream input(options.lefs[1]);
    std::string lef{std::istreambuf_iterator<char>(input), {}};
    const auto start = lef.find("MACRO sky130_fd_sc_hd__inv_1\n");
    ASSERT_NE(start, std::string::npos);
    const auto klass = lef.find("CLASS CORE", start);
    ASSERT_NE(klass, std::string::npos);
    lef.replace(klass, std::string("CLASS CORE").size(), "CLASS BLOCK");
    options.lefs[1] = options.output_dir + "/macro.lef";
    std::ofstream(options.lefs[1]) << lef;
    options.fp_place = options.final_cells = options.fp_colors = options.fp_resize = true;
    options.fp_minimum = 0;
    options.fp_iterations = 120;
    options.iterations = 40;
    options.fp_timing_interval = 50;
    options.halo_x = options.halo_y = .46;
    options.utilization = .1;
    for (auto n : graph->body().nodes()) {
      livehd::graph_util::Color_group::set(n, std::string("bank:color:1"));
    }
  }
  unsigned count(const Result& r, std::string_view prefix) {
    unsigned value = 0;
    for (auto n : r.graph->body().nodes()) {
      if (n.get_name().starts_with(prefix)) {
        ++value;
      }
    }
    return value;
  }
  Timing_feedback timing(const Result& state) {
    if (!timing_session) {
      const auto sdc = options.output_dir + "/clock.sdc";
      std::ofstream(sdc) << "create_clock -name virtual -period 10\nset_input_delay -clock virtual 0 "
                            "[all_inputs]\nset_output_delay -clock virtual 0 [all_outputs]\n";
      Eprp_var var;
      var.dict = {
          {"files", options.liberty + "," + sdc},
          {  "top",                       "top"},
          { "hier",                     "false"}
      };
      var.set_stage_labels(var.dict);
      timing_session = std::make_unique<livehd::opentimer::Physical_session>(var);
    }
    return timing_session->evaluate(state.graph, state.parasitics);
  }
  // Independent identity/inversion interpretation of the repaired netlist.
  // Every primary output must still be an inverter of a, through any number
  // of non-inverting buffers; catches disconnected branches and cycles.
  void equivalent(const Result& state, unsigned expected_inversions = 1) {
    for (const auto& decl : state.graph->get_io()->get_output_pin_decls()) {
      auto driver = state.graph->get_output_pin(decl.name).get_driver_pin();
      unsigned inversions = 0;
      std::set<uint64_t> visited;
      while (!driver.get_master_node().is_input_node()) {
        auto n = driver.get_master_node();
        ASSERT_TRUE(visited.insert(n.get_debug_nid()).second);
        const auto io = n.get_subnode_io();
        ASSERT_TRUE(io);
        const auto name = io->get_name();
        ASSERT_TRUE(name == "sky130_fd_sc_hd__buf_1" || name == "sky130_fd_sc_hd__buf_2" || name == "sky130_fd_sc_hd__inv_1");
        inversions += name == "sky130_fd_sc_hd__inv_1";
        const auto p = n.get_sink_pin("A").get_driver_pins();
        ASSERT_EQ(p.size(), 1);
        driver = p.front();
      }
      EXPECT_EQ(inversions % 2, expected_inversions);
      EXPECT_EQ(driver.get_pin_name(), "a");
    }
  }
};
void Buffer_repair::fork_library(bool mixed, bool accessible) {
  std::filesystem::create_directories(options.output_dir);
  std::ifstream lib_input(options.liberty);
  std::string lib{std::istreambuf_iterator<char>(lib_input), {}};
  std::string master = "cell(FORK) { area: 1; pin(A) {direction: input; capacitance: 0.001;} ";
  for (const auto* name : {"X", "Z"}) {
    const auto* function = mixed && std::string_view(name) == "Z" ? "!A" : "A";
    master += std::string("pin(") + name + ") {direction: output; max_fanout: 4; function: \"" + function + "\"; timing() { related_pin: \"A\"; ";
    for (const auto* arc : {"cell_rise", "cell_fall", "rise_transition", "fall_transition"}) {
      master += std::string(arc) + "(scalar) {values(\"0.01\");} ";
    }
    master += "}}";
  }
  lib.insert(lib.rfind('}'), master + "}\n");
  options.liberty = options.output_dir + "/fork.lib";
  std::ofstream(options.liberty) << lib;
  const std::string base = "sky130_fd_sc_hd__buf_1";
  std::ifstream lef_input(options.lefs.back());
  std::string lef{std::istreambuf_iterator<char>(lef_input), {}};
  const auto start = lef.find("MACRO " + base), end = lef.find("  OBS", start);
  ASSERT_NE(start, std::string::npos);
  ASSERT_NE(end, std::string::npos);
  auto macro = lef.substr(start, end - start);
  macro = std::regex_replace(macro, std::regex(base), "FORK");
  options.lefs.push_back(options.output_dir + "/fork.lef");
  std::ofstream(options.lefs.back()) << "VERSION 5.8 ;\n"
                                     << macro
                                     << (accessible ? "  PIN Z\n    DIRECTION OUTPUT ;\n    USE SIGNAL ;\n    PORT\n      LAYER li1 ;\n"
                                                      "      RECT 0.550 0.255 0.800 0.760 ;\n    END\n  END Z\n" : "")
                                     << "END FORK\nEND LIBRARY\n";
}
void Buffer_repair::fork_trial(bool mixed, unsigned left_loads, bool accessible) {
  fork_library(mixed, accessible);
  const std::string base = "sky130_fd_sc_hd__buf_1";
  auto in = graph->get_input_pin("a");
  const auto left = gate(base, "left", in), right = gate(mixed ? "sky130_fd_sc_hd__inv_1" : base, "right", in);
  for (int i = 0; i < 8; ++i) {
    const auto name = "z" + std::to_string(i);
    graph->get_io()->add_output(name, i + 1);
    graph->get_io()->set_bits(name, 1);
    graph->get_output_pin(name).connect_driver(gate("sky130_fd_sc_hd__inv_1", "load" + std::to_string(i), static_cast<unsigned>(i) < left_loads ? left : right));
  }
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "direct", in));
  for (int k = 0; k < 2; ++k) {
    const auto name = std::format("direct{}", k);
    graph->get_io()->add_output(name, 9 + k);
    graph->get_io()->set_bits(name, 1);
    graph->get_output_pin(name).connect_driver(gate("sky130_fd_sc_hd__inv_1", name + "_inv", in));
  }
  options.virtual_buffer_fanout = 4;
  Repair_result result;
  result.placed = place(*graph, flat, options);
  result.timing.emplace();
  result.timing->area = 100;
  result.timing->delay = 10;
  result.timing->hold_wns = 1;
  const auto before = result.placed.graph;
  auto planning = options;
  planning.pair_virtual_buffers = planning.plan_global_buffers = true;
  const auto drive = global_buffer_drive(planning, *before);
  EXPECT_EQ(drive.forks.size(), accessible && !mixed ? 1U : 0U);
  if (!drive.forks.empty()) {
    EXPECT_TRUE(drive.forks.front().fits(4, 4));
    EXPECT_FALSE(drive.forks.front().fits(5, 3));
    EXPECT_FALSE(drive.forks.front().fits(3, 5));
  }
  std::set<std::string> branches{"left"};
  if (!mixed) {
    branches.insert("right");
  }
  const std::set<std::string> protected_names{"direct", "direct0_inv", "direct1_inv"};
  unsigned attempts = 0;
  auto trial = [&](const auto& state) {
    ++attempts;
    EXPECT_NE(state.graph, before);
    EXPECT_NE(state.parasitics, result.placed.parasitics);
    Timing_feedback feedback = *result.timing;
    feedback.area = 99;
    feedback.hold_wns = -1;
    return feedback;
  };
  EXPECT_EQ(pack_virtual_forks(result, options, trial, branches, protected_names), 0u);
  EXPECT_EQ(result.placed.graph, before);
  if (!accessible || left_loads != 4) {
    EXPECT_EQ(attempts, 0U);
    return;
  }
  EXPECT_EQ(attempts, mixed ? 1u : 2u);
  if (!mixed) {
    // Replay the physical pin order first. A hold failure can try the opposite
    // order once. Stale pin names invalidate the reservation before evaluation.
    auto prior = result.placed.buffer_plan;
    auto hints = std::make_shared<gcell::Hints>();
    auto& tree = hints->buffers["a"];
    tree.instances = {"left", "right"};
    tree.forks.push_back({0, 1, "FORK", "A", "Z", "X"});
    result.placed.buffer_plan = hints;
    std::vector<std::string> tried;
    const auto reject = [&](const auto& state) {
      const auto reader = state.graph->get_output_pin("z0").get_driver_pin().get_master_node();
      tried.emplace_back(reader.get_sink_pin("A").get_driver_pin().get_pin_name());
      return trial(state);
    };
    EXPECT_EQ(pack_virtual_forks(result, planning, reject, branches, protected_names), 0u);
    EXPECT_EQ(tried, (std::vector<std::string>{"Z", "X"}));
    tree.forks.front().output0 = "missing";
    tried.clear();
    EXPECT_EQ(pack_virtual_forks(result, planning, reject, branches, protected_names), 0u);
    EXPECT_TRUE(tried.empty());
    EXPECT_EQ(result.placed.graph, before);
    result.placed.buffer_plan = std::move(prior);
  }
  const auto accept = [&](const auto& state) {
    auto feedback = trial(state);
    // Same-phase outputs can differ in drive. Only the swapped assignment meets hold here.
    const auto load = state.graph->get_output_pin("z0").get_driver_pin().get_master_node();
    if (mixed || load.get_sink_pin("A").get_driver_pin().get_pin_name() == "Z") {
      feedback.hold_wns = 1;
    }
    return feedback;
  };
  unsigned removed = 0;
  ASSERT_EQ(pack_virtual_forks(result, options, accept, branches, protected_names, &removed), 1u);
  EXPECT_EQ(removed, mixed ? 0u : 1u);
  EXPECT_EQ(result.placed.graph->get_input_pin("a").out_edges().size(), 4u);
  for (int i = 0; i < 8; ++i) {
    const auto gate_node = result.placed.graph->get_output_pin(std::format("z{}", i)).get_driver_pin().get_master_node();
    const auto pin = gate_node.get_sink_pin("A").get_driver_pin();
    ASSERT_EQ(pin.get_master_node().get_subnode_io()->get_name(), "FORK");
    if (mixed) {
      EXPECT_EQ(pin.get_pin_name(), i < 4 ? "X" : "Z");
    }
  }
  const auto path = options.output_dir + "/paired.def";
  physical::write_def(result.placed.floorplan, path);
  const auto frame = physical::read_def(path);
  EXPECT_EQ(std::ranges::count_if(frame.components, [](const auto& c) { return c.macro == "FORK"; }), 1);
  std::set<std::string> outputs;
  unsigned inputs = 0;
  for (const auto& c : frame.components) {
    if (c.macro != "FORK") {
      continue;
    }
    for (const auto& net : frame.nets) {
      for (const auto& pin : net.connections) {
        if (pin.instance == c.name) {
          if (pin.pin == "A") {
            ++inputs;
          } else {
            outputs.emplace(pin.pin.str());
            EXPECT_EQ(net.connections.size(), 5U);
          }
        }
      }
    }
  }
  EXPECT_EQ(inputs, 1u);
  EXPECT_EQ(outputs, (std::set<std::string>{"X", "Z"}));
}

TEST(ChannelRefinement, AutomaticHaloUsesOrientedSignalPinsAndLocalBypassDemand) {
  Legroute_test_frame f(600, 100);
  auto& ram = f.tech.macros["ram"];
  ram.width = 4;
  ram.height = 2;
  ram.klass = "BLOCK";
  ram.pins["A"] = {"INPUT", "SIGNAL", {{"M3", {0., .9, .1, 1.1}}}};
  ram.pins["VDD"] = {"INOUT", "POWER", {{"M3", {0., 0., 4., 2.}}}};
  const auto a = f.cell("ram", 3000, 4000);
  const auto b = f.cell("ram", 14000, 4000);
  const auto c = f.cell("ram", 3000, 15000);
  auto& rotated = f.fp.components[c].place;
  rotated.orientation = ph::Orientation::E;
  std::swap(rotated.width, rotated.height);
  for (int i = 0; i < 80; ++i) {
    // The ends straddle only the first memory and pass nearer its bottom face.
    f.net({
        {f.cell("inv",  100, 4250), "Y"},
        {f.cell("inv", 9000, 4250), "A"}
    });
  }
  f.net(
      {
          {f.cell("inv",  100, 5500), "Y"},
          {f.cell("inv", 9000, 5500), "A"}
  },
      1, "POWER");
  const auto initial = f.fp.components;
  Options opt;
  const auto trial = refine_channels(f.tech, f.fp, opt, false);
  ASSERT_EQ(trial.macro_halos.size(), 3u);
  const auto& busy = trial.macro_halos.at(initial[a].name.str());
  const auto& quiet = trial.macro_halos.at(initial[b].name.str());
  const auto& turn = trial.macro_halos.at(initial[c].name.str());
  EXPECT_EQ(busy.left, 2500);
  EXPECT_EQ(quiet.left, 2500);
  EXPECT_LT(quiet.right, quiet.left);
  EXPECT_GE(quiet.right, 1875);
  EXPECT_EQ(busy.top, quiet.top);
  EXPECT_GT(busy.bottom, quiet.bottom);
  EXPECT_LE(busy.bottom, 2500);
  EXPECT_EQ(turn.top, 2500);
  EXPECT_LT(turn.left, turn.top);
  EXPECT_LT(turn.bottom, turn.top);
  EXPECT_EQ(trial.bypass_nets.at(initial[a].name.str()), (std::array<unsigned, 4>{0, 80, 0, 0}));
  EXPECT_EQ(f.fp.components, initial);
  opt.cell_halo = std::pair{.5, 1.};
  EXPECT_TRUE(refine_channels(f.tech, f.fp, opt, false).macro_halos.empty());
  opt.cell_halo.reset();
  opt.halo_x = opt.halo_y = 2.5;
  EXPECT_TRUE(refine_channels(f.tech, f.fp, opt, false).macro_halos.empty());
}

TEST(ChannelRefinement, KeepsUserPosesAndAdaptsOnlyInheritedCellClearance) {
  Legroute_test_frame f(240, 40);
  auto& ram = f.tech.macros["ram"];
  ram.width = 1;
  ram.height = 2;
  ram.klass = "BLOCK";
  const auto a = f.cell("ram", 2000, 2000);
  const auto b = f.cell("ram", 5000, 2000);
  f.fp.components[a].place.status = ph::Status::LOCKED;
  f.fp.components[b].place.status = ph::Status::FIXED;
  f.cell("inv", 3800, 2500);
  const auto initial = f.fp.components;
  Options opt;
  opt.halo_x = opt.halo_y = 1;
  EXPECT_TRUE(opt.channel_refine);
  opt.channel_refine = false;
  EXPECT_FALSE(refine_channels(f.tech, f.fp, opt, true).cell_halo);
  opt.channel_refine = true;
  const auto adaptive = refine_channels(f.tech, f.fp, opt, true);
  EXPECT_EQ(adaptive.moved, 0u);
  ASSERT_TRUE(adaptive.cell_halo);
  EXPECT_DOUBLE_EQ(adaptive.cell_halo->first, .75);
  EXPECT_DOUBLE_EQ(adaptive.cell_halo->second, 1.);
  opt.cell_halo = std::pair{.95, 1.};
  EXPECT_FALSE(refine_channels(f.tech, f.fp, opt, true).cell_halo);
  EXPECT_EQ(f.fp.components, initial);
  f.fp.components[b].place.status = ph::Status::PLACED;
  EXPECT_EQ(refine_channels(f.tech, f.fp, opt, false).moved, 0u);
  opt.macro_pdn = "off";
  opt.fp_chunks = true;  // A single auto-generated home spans the core.
  const auto shifted = refine_channels(f.tech, f.fp, opt, true);
  EXPECT_FALSE(shifted.cell_halo);
  EXPECT_EQ(shifted.moved, 1u);
  EXPECT_EQ(f.fp.components[a], initial[a]);
  EXPECT_EQ(f.fp.components[2], initial[2]);
  EXPECT_GT(f.fp.components[b].place.x, 5000);
  EXPECT_LE(f.fp.components[b].place.x, 6000);
  EXPECT_EQ(f.fp.components[b].place.y, 2000);
  EXPECT_EQ(f.fp.components[b].place.x - 5000, shifted.displacement_dbu);
}

TEST(ChannelRefinement, NoDemandOrAmpleRoomLeavesThePlanAlone) {
  Legroute_test_frame f(240, 40);
  auto& ram = f.tech.macros["ram"];
  ram.width = 1;
  ram.height = 2;
  ram.klass = "BLOCK";
  f.cell("ram", 2000, 2000);
  const auto b = f.cell("ram", 5000, 2000);
  Options opt;
  opt.halo_x = opt.halo_y = 1;
  opt.channel_refine = true;
  EXPECT_EQ(refine_channels(f.tech, f.fp, opt, true).moved, 0u);
  f.fp.components[b].place.x = 8500;
  f.cell("inv", 3800, 2500);
  const auto open = refine_channels(f.tech, f.fp, opt, true);
  EXPECT_EQ(open.moved, 0u);
  EXPECT_FALSE(open.cell_halo);
}

TEST_F(Buffer_repair, RealizedFrameKeepsFinalCellClearance) {
  Legroute_test_frame f(64, 8);
  auto& ram = f.tech.macros["ram"];
  ram.klass = "BLOCK";
  ram.width = 1.;
  ram.height = 2.;
  const auto id = f.cell("ram", 0, 0);
  f.fp.components[id].place.status = ph::Status::FIXED;
  f.net({
      {f.cell("inv", 1050, 500), "Y"},
      {f.cell("inv", 1300, 500), "A"}
  });
  auto tech = std::make_shared<Technology>(options.lefs, options.liberty, options.tie_masters);
  tech->lef = f.tech;
  options.technology_cache = tech;
  options.legroute_options.tile_rows = 2;
  options.legroute_options.tile_flops = 1;
  options.halo_x = .35;
  Result placed;
  placed.floorplan = f.fp;
  placed.cells_legal = true;
  size_t moves = 0;
  const auto inherited = realized_frame_plan(placed, options, moves);
  options.cell_halo = std::pair{.05, 0.};
  const auto initial = frame_verdict_plan(placed.floorplan, final_cell_options(options));
  const auto checked = realized_frame_plan(placed, options, moves);
  EXPECT_GT(inherited.density_peak, initial.density_peak);
  EXPECT_DOUBLE_EQ(checked.density_peak, initial.density_peak);
  Legroute_plan_report refreshed;
  global_route_hints(placed.floorplan, options, &refreshed, {});
  EXPECT_DOUBLE_EQ(refreshed.density_peak, initial.density_peak);
  EXPECT_EQ(moves, 0u);
  EXPECT_EQ(placed.floorplan.components, f.fp.components);
}

TEST_F(Buffer_repair, RealizedPinsSpreadLocallyAndRefreshRC) {
  Legroute_test_frame f(64, 8);
  for (int i = 0; i < 8; ++i) {
    f.cell("inv", 800, 500);
  }
  f.fp.components.front().place.status = ph::Status::FIXED;
  for (size_t i = 0; i < 8; ++i) {
    f.net({
        {          i, "Y"},
        {(i + 1) % 8, "A"}
    });
  }
  auto tech = std::make_shared<Technology>(options.lefs, options.liberty, options.tie_masters);
  tech->lef = f.tech;
  options.technology_cache = tech;
  options.resistance_ohm_um = 1;
  options.capacitance_ff_um = .2;
  auto& opt = options.legroute_options;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  opt.internal_pin_limit = opt.external_pin_limit = opt.cell_density_limit = 0;
  Legroute_congestion congestion;
  const auto before = legroute_plan(f.tech, f.fp, f.timing, opt, {}, nullptr, 0, &congestion);
  ASSERT_GT(before.pin_full_gcells, 0u);
  ASSERT_FALSE(congestion.hard_pin_use.empty());
  EXPECT_GE(std::ranges::max(congestion.hard_pin_use), before.pin_peak);
  Result placed;
  placed.graph = graph;
  placed.floorplan = f.fp;
  placed.parasitics = std::make_shared<ph::Parasitics>();
  const auto old = placed.parasitics;
  size_t moves = 0;
  placed.cells_legal = true;
  EXPECT_GT(realized_frame_plan(placed, options, moves).pin_full_gcells, 0u);
  EXPECT_EQ(moves, 0u);
  placed.cells_legal = false;
  // A second chunk has room, but the original pins occupy a home exactly
  // one cell wide and tall. No cross-boundary spread or RC update is legal.
  auto bounded = placed;
  bounded.accepted_chunk_plan = std::make_shared<const std::string>(
      R"({"chunks":[{"id":"C0","members":[],"box_dbu":[800,500,900,750]},{"id":"C1","members":[],"box_dbu":[900,0,3200,2000]}]})");
  EXPECT_GT(realized_frame_plan(bounded, options, moves).pin_full_gcells, 0u);
  EXPECT_EQ(moves, 0u);
  EXPECT_EQ(bounded.floorplan.components, f.fp.components);
  EXPECT_EQ(bounded.parasitics, old);
  const auto after = realized_frame_plan(placed, options, moves);
  EXPECT_GT(moves, 0u);
  EXPECT_EQ(after.pin_full_gcells + after.density_full_gcells + after.unrouted + after.overflow_tracks, 0u);
  EXPECT_EQ(placed.floorplan.components.front().place, f.fp.components.front().place);
  EXPECT_EQ(placed.floorplan.die.xh, f.fp.die.xh);
  EXPECT_EQ(placed.floorplan.die.yh, f.fp.die.yh);
  EXPECT_NE(placed.parasitics, old);
  EXPECT_EQ(placed.parasitics->cells.size(), moves);
  EXPECT_FALSE(placed.parasitics->nets.empty());
  EXPECT_FALSE(placed.pin_locations.empty());
}

TEST_F(Buffer_repair, AnOverfullTileIsAlsoSpreadWhenItsWiresDoNotFit) {
  // Cells on one spot: their wires leave it in both directions and need more tracks than there are. Spread out, they all fit. When the pins
  // take tracks too, the wires find no path at all. Then they are at least connected afterwards.
  constexpr size_t count = 24;
  Legroute_test_frame f(64, 16);
  for (size_t i = 0; i < count; ++i) {
    f.cell("inv", 1600, 2000);
  }
  for (size_t i = 0; i < count; ++i) {
    const int side = 100 + 100 * int(i / 2 % 4);
    f.cell("inv", i % 2 ? side : 3100 - side, 250 * int(i % 16));
  }
  for (size_t i = 0; i < count; ++i) {
    f.net({
        {        i, "Y"},
        {count + i, "A"}
    });
  }
  auto tech = std::make_shared<Technology>(options.lefs, options.liberty, options.tie_masters);
  tech->lef = f.tech;
  options.technology_cache = tech;
  options.resistance_ohm_um = 1;
  options.capacitance_ff_um = .2;
  auto& opt = options.legroute_options;
  opt.tile_rows = 2;
  opt.tile_flops = 1;
  opt.clock_charge = false;
  opt.internal_pin_limit = opt.external_pin_limit = opt.cell_density_limit = 0;
  opt.real_share = .4;
  opt.global_rounds = 2;
  for (const bool charge : {false, true}) {
    opt.pin_charge = charge;
    Result placed;
    placed.graph = graph;
    placed.floorplan = f.fp;
    placed.parasitics = std::make_shared<ph::Parasitics>();
    size_t moves = 0;
    placed.cells_legal = true;
    const auto before = realized_frame_plan(placed, options, moves);
    EXPECT_EQ(before.unrouted > 0, charge);
    EXPECT_EQ(before.overflow_tracks > 0, !charge);
    EXPECT_GT(before.pin_full_gcells, 0u);
    placed.cells_legal = false;
    const auto after = realized_frame_plan(placed, options, moves);
    EXPECT_GT(moves, 0u);
    EXPECT_EQ(after.pin_full_gcells + after.density_full_gcells + after.unrouted, 0u);
    EXPECT_EQ(after.overflow_tracks > 0, charge);  // the pins still take their tracks
  }
}

TEST_F(Buffer_repair, VirtualForkKeepsBothPhysicalOutputsAndRollsBackTogether) { fork_trial(false, 4, true); }
TEST_F(Buffer_repair, VirtualForkKeepsInvertedReaders) { fork_trial(true, 4, true); }
TEST_F(Buffer_repair, VirtualForkRejectsOverloadedLane) { fork_trial(false, 5, true); }
TEST_F(Buffer_repair, VirtualForkRejectsMissingTerminal) { fork_trial(false, 4, false); }

TEST_F(Buffer_repair, DeferredForkCanSpendTheLastCellWithoutReservingTwoBuffers) {
  fork_library(false, true);
  for (unsigned i = 0; i < 11; ++i) {
    const auto name = i ? std::format("out{}", i) : "y";
    if (i) {
      graph->get_io()->add_output(name, i);
      graph->get_io()->set_bits(name, 1);
    }
    graph->get_output_pin(name).connect_driver(gate("sky130_fd_sc_hd__inv_1", std::format("read{}", i), graph->get_input_pin("a")));
  }
  options.utilization = .2;
  auto placed = place(*graph, flat, options);
  options.virtual_buffers = options.buffers_after_gr = options.realizing_buffers = options.plan_global_buffers = true;
  options.virtual_buffer_fanout = 4;
  initialize_growth_budget(*placed.graph, options);
  options.growth_budget->fraction = 0;
  options.growth_budget->electrical_fraction = .1;
  auto& route = options.legroute_options;
  route.keep_edge_capacity = true;
  route.buffer_drive = global_buffer_drive(options, *placed.graph);
  ASSERT_EQ(route.buffer_drive.max_cells, 1u);
  Legroute_plan_report report;
  placed.buffer_plan = std::make_shared<gcell::Hints>(global_route_hints(placed.floorplan, options, &report));
  ASSERT_TRUE(placed.buffer_plan->buffers.empty());
  ASSERT_EQ(report.buffer_demand.worst_root, 11u);
  ASSERT_FALSE(legroute_failure(report, false, "real").failed);
  const auto original = placed.graph;
  unsigned attempts = 0;
  bool reject = true;
  Legroute_plan_report packed;
  const auto measure = [&](const Result& state) {
    Timing_feedback feedback;
    feedback.delay = 10;
    feedback.hold_wns = 1;
    if (state.graph != original) {
      ++attempts;
      EXPECT_EQ(count(state, "__gr_fork_"), 1u);
      EXPECT_EQ(state.graph->get_input_pin("a").out_edges().size(), 4u);
      feedback.hold_wns = reject ? -1 : 1;
      if (!reject) {
        auto check = options;
        check.legroute_options.buffer_drive = {};
        global_route_hints(state.floorplan, check, &packed, feedback);
      }
    }
    return feedback;
  };
  EXPECT_EQ(expand_virtual_buffers(placed, options, measure).placed.graph, original);
  options.pair_virtual_buffers = true;
  options.growth_budget->electrical_fraction = 0;
  EXPECT_EQ(expand_virtual_buffers(placed, options, measure).placed.graph, original);
  EXPECT_EQ(attempts, 0u);
  options.growth_budget->electrical_fraction = .1;
  auto rollback = expand_virtual_buffers(placed, options, measure);
  EXPECT_EQ(attempts, 2u);
  EXPECT_EQ(rollback.placed.graph, original);
  EXPECT_EQ(rollback.placed.parasitics, placed.parasitics);
  EXPECT_EQ(rollback.placed.buffer_plan, placed.buffer_plan);
  EXPECT_EQ(original->get_input_pin("a").out_edges().size(), 11u);
  reject = false;
  // Good slack still leaves a track shortage. Measure the packed frame independently.
  EXPECT_EQ(expand_virtual_buffers(placed, options, measure).placed.graph, original);
  EXPECT_TRUE(legroute_failure(packed, false, "real").failed);
  EXPECT_GT(packed.overflow_tracks, 0u);
  // A wider tile has room for the fork. The steering limit alone cannot veto the real plan.
  route.tile_rows = 8;
  route.retained_tile_width = 20000;
  route.hard_pin_limit = 2.75;
  placed.buffer_plan = std::make_shared<gcell::Hints>(global_route_hints(placed.floorplan, options, &report));
  ASSERT_FALSE(legroute_failure(report, false, "real").failed);
  Virtual_expansion stats;
  auto accepted = expand_virtual_buffers(placed, options, measure, &stats);
  ASSERT_EQ(stats.paired_buffers, 1u);
  EXPECT_EQ(packed.hard_pin_excess, 1u);
  EXPECT_FALSE(legroute_failure(packed, false, "real").failed);
  EXPECT_EQ(stats.buffers, 1u);
  EXPECT_EQ(stats.expanded, 1u);
  EXPECT_EQ(accepted.realized_roots, (std::vector<std::string>{"a"}));
  EXPECT_EQ(accepted.placed.floorplan.components.size(), placed.floorplan.components.size() + 1);
  EXPECT_NE(accepted.placed.buffer_plan, placed.buffer_plan);
  EXPECT_EQ(accepted.placed.graph->get_input_pin("a").out_edges().size(), 4u);
  std::map<std::string, size_t> lanes;
  for (auto node : accepted.placed.graph->body().nodes()) {
    if (node.get_name().starts_with("__gr_fork_")) {
      EXPECT_EQ(node.get_subnode_io()->get_name(), "FORK");
      for (auto pin : node.out_sorted_pins()) {
        lanes.emplace(pin.get_pin_name(), pin.out_edges().size());
      }
    }
  }
  EXPECT_EQ(lanes, (std::map<std::string, size_t>{{"X", 4}, {"Z", 4}}));
  EXPECT_EQ(write_def_fanout(accepted.placed.floorplan, accepted.placed, options, options.output_dir + "/fork.json", false), 0u);
}

TEST_F(Buffer_repair, DeferredFanoutIsVisibleAndNeverPassesAsRealized) {
  const auto source_pin = graph->get_input_pin("a");
  for (int i = 0; i < 5; ++i) {
    const auto name = i == 0 ? std::string("y") : std::format("y{}", i);
    if (i) {
      graph->get_io()->add_output(name, i);
      graph->get_io()->set_bits(name, 1);
    }
    graph->get_output_pin(name).connect_driver(gate("sky130_fd_sc_hd__inv_1", std::format("g{}", i), source_pin));
  }
  const auto state = place(*graph, flat, options);
  options.virtual_buffer_fanout = options.reset_fanout = 4;
  options.hold_buffers = true;
  const auto path = options.output_dir + "/fanout.json";
  const auto check = [&](bool routed, bool reset) {
    auto view = state;
    if (reset) {
      view.prects.reset_ports.insert("a");
    }
    EXPECT_EQ(write_def_fanout(view.floorplan, view, options, path, routed), 1u);
    std::ifstream in(path);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    rapidjson::Document audit;
    audit.Parse(text.c_str());
    ASSERT_FALSE(audit.HasParseError()) << text;
    EXPECT_FALSE(audit["passes"].GetBool());
    EXPECT_EQ(audit["data_trees_held"].GetBool(), !routed);
    EXPECT_EQ(audit["over"].GetUint(), 1u);
    EXPECT_EQ(audit["excess"].GetUint(), 1u);
    EXPECT_EQ(audit["deferred"].GetUint(), !routed && !reset ? 1u : 0u);
    for (const auto& net : audit["nets"].GetArray()) {
      if (std::string_view(net["driver"].GetString()) == "a") {
        EXPECT_STREQ(net["status"].GetString(), !routed && !reset ? "deferred" : "over");
        EXPECT_EQ(net["loads"].GetUint(), 5u);
        return;
      }
    }
    FAIL() << text;
  };
  check(false, false);
  check(true, false);
  check(false, true);
}

TEST_F(Buffer_repair, Gcell_size_limit_stops_at_next_occupant_or_tile_edge) {
  const auto& tech = options.technology().lef;
  const auto& master = tech.macros.at("sky130_fd_sc_hd__buf_1");
  const auto& site = tech.sites.at(master.site);
  const int64_t pitch = std::llround(site.width * tech.dbu);
  const int64_t width = std::llround(master.width * tech.dbu);
  const int64_t height = std::llround(master.height * tech.dbu);
  const int64_t tile = 4 * width;
  physical::Floorplan fp;
  fp.dbu = tech.dbu;
  fp.die = {0, 0, double(2 * tile), double(height)};
  fp.rows.push_back({"row", master.site, 0, 0, 2 * tile / pitch, pitch});
  for (const auto& [name, x] : std::vector<std::pair<std::string, int64_t>>{{"left", 0}, {"neighbor", width + pitch}, {"boundary", tile - width}, {"fixed", tile}}) {
    physical::Component c;
    c.name = name;
    c.macro = "sky130_fd_sc_hd__buf_1";
    c.place.x = x;
    c.place.width = width;
    c.place.height = height;
    c.place.status = name == "fixed" ? Ann_place::Status::FIXED : Ann_place::Status::PLACED;
    fp.components.push_back(c);
  }
  gcell::Hints grid;
  grid.cols = 2;
  grid.rows = 1;
  grid.tile_w = tile;
  grid.tile_h = height;
  const auto limits = gcell_resize_widths(fp, options, grid);
  EXPECT_EQ(limits.at("left"), width + pitch);
  EXPECT_EQ(limits.at("boundary"), width);
  EXPECT_FALSE(limits.contains("fixed"));
}

TEST_F(Buffer_repair, SynthesisBufferCleanupPreservesBoundaryBindingsAndSource) {
  auto in = gate("sky130_fd_sc_hd__buf_1", "input_binding", graph->get_input_pin("a"));
  auto inv = gate("sky130_fd_sc_hd__inv_1", "logic", in);
  auto b1 = gate("sky130_fd_sc_hd__buf_1", "internal1", inv);
  auto b2 = gate("sky130_fd_sc_hd__buf_1", "internal2", b1);
  b2.attr(attrs::preroute_net_exclude).set();
  auto out = gate("sky130_fd_sc_hd__buf_1", "output_binding", b2);
  graph->get_output_pin("y").connect_driver(out);
  const auto identity = synth::mapped_identity(*graph);
  auto cleaned = remove_synthesis_buffers(*graph, flat, options);
  EXPECT_EQ(cleaned.removed, 2U);
  EXPECT_EQ(cleaned.boundary, 2U);
  EXPECT_EQ(cleaned.protected_cells, 0U);
  EXPECT_EQ(synth::mapped_identity(*graph), identity);
  Result state;
  state.graph = cleaned.graph;
  equivalent(state);
  EXPECT_EQ(state.graph->get_output_pin("y").get_driver_pin().get_master_node().get_name(), "output_binding");
  for (auto node : state.graph->body().nodes()) {
    if (node.get_name() == "logic") {
      EXPECT_TRUE(gu::preroute_net_excluded(node.get_driver_pin("Y")));
    }
  }
  hhds::GraphLibrary repeated;
  EXPECT_EQ(remove_synthesis_buffers(*state.graph, repeated, options).removed, 0U);
}
// Synthesis met the clock of this design with its buffers, so they are part of the logic.
TEST_F(Buffer_repair, BuffersChosenByTimingStay) {
  auto inv = gate("sky130_fd_sc_hd__inv_1", "logic", graph->get_input_pin("a"));
  auto shield = gate("sky130_fd_sc_hd__buf_1", "shield", inv);
  auto first = gate("sky130_fd_sc_hd__inv_1", "first", shield);
  auto second = gate("sky130_fd_sc_hd__inv_1", "second", first);
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__buf_1", "output_binding", second));
  graph->get_input_node().attr(attrs::timed_buffers).set({});
  const auto kept = remove_synthesis_buffers(*graph, flat, options);
  EXPECT_EQ(kept.kept, 2U);
  EXPECT_EQ(kept.removed + kept.inverter_pairs, 0U);
  EXPECT_TRUE(kept.virtual_trees.empty());
  Result state;
  state.graph = kept.graph;
  equivalent(state);
  options.keep_timed_buffers = false;
  hhds::GraphLibrary second_library;
  const auto cleaned = remove_synthesis_buffers(*graph, second_library, options);
  EXPECT_EQ(cleaned.kept, 0U);
  EXPECT_EQ(cleaned.removed, 1U);
}
TEST_F(Buffer_repair, SynthesisBufferCleanupKeepsTreesWiderThanTheCap) {
  auto inv = gate("sky130_fd_sc_hd__inv_1", "logic", graph->get_input_pin("a"));
  auto b1 = gate("sky130_fd_sc_hd__buf_1", "internal", inv);
  for (int i = 0; i < 3; ++i) {
    gate("sky130_fd_sc_hd__inv_1", "load" + std::to_string(i), b1);
  }
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__buf_1", "output_binding", inv));
  // The root net (`logic`) reaches 4 final loads: three under `internal`, one through the output binding.
  // The cap is the fallback without virtual buffer trees; with them every tree is bypassed and recorded.
  options.virtual_buffers = false;
  options.buffer_cleanup_max_fanout = 3;
  auto kept = remove_synthesis_buffers(*graph, flat, options);
  EXPECT_EQ(kept.removed, 0U);
  EXPECT_EQ(kept.protected_cells, 1U);
  options.buffer_cleanup_max_fanout = 4;
  hhds::GraphLibrary second;
  EXPECT_EQ(remove_synthesis_buffers(*graph, second, options).removed, 1U);
  options.buffer_cleanup_max_fanout = 0;  // no cap
  hhds::GraphLibrary third;
  EXPECT_EQ(remove_synthesis_buffers(*graph, third, options).removed, 1U);
}
TEST_F(Buffer_repair, OnlyTheDrivingRegionTightensThePhysicalTree) {
  const auto first = gate("sky130_fd_sc_hd__inv_1", "local", graph->get_input_pin("a"));
  const auto other = gate("sky130_fd_sc_hd__inv_1", "other", first);
  first.get_master_node().attr(attrs::synth_region_id).set(7);
  other.get_master_node().attr(attrs::synth_region_id).set(8);
  graph->get_output_pin("y").connect_driver(other);
  options.plan_global_buffers = true;
  options.region_fanout[7] = 3;
  const auto placed = place(*graph, flat, options);
  const auto drive = global_buffer_drive(options, *placed.graph);
  ASSERT_TRUE(drive.owner_limits);
  ASSERT_EQ(drive.owner_limits->size(), 1u);
  EXPECT_EQ(drive.owner_limits->at("local"), 3u);
  EXPECT_GT(drive.fanout, 3u);
  options.virtual_buffer_route_fanout = 3;
  const auto constrained = global_buffer_drive(options, *placed.graph);
  EXPECT_EQ(constrained.fanout, 3u);
  for (const auto& strength : constrained.strengths) {
    EXPECT_LE(strength.fanout, 3u);
  }
  options.virtual_buffer_route_fanout = options.virtual_buffer_fanout + 1;
  EXPECT_EQ(global_buffer_drive(options, *placed.graph).fanout, drive.fanout);
}

TEST_F(Buffer_repair, WirelengthMovesOrCopiesOneRootOnAPrivatePlacement) {
  // Only the root is a virtual target. An unrelated sink keeps the input
  // net's bounding box wide, so an extra local driver does not lengthen it.
  const auto root = gate("sky130_fd_sc_hd__inv_1", "root", graph->get_input_pin("a"));
  const auto side = gate("sky130_fd_sc_hd__buf_1", "side", graph->get_input_pin("a"));
  for (unsigned i = 0; i < 5; ++i) {
    const auto name = std::format("out{}", i);
    graph->get_io()->add_output(name, i + 1);
    graph->get_io()->set_bits(name, 1);
    const auto pin = i == 4 ? side : gate("sky130_fd_sc_hd__buf_1", std::format("load{}", i), root);
    graph->get_output_pin(name).connect_driver(pin);
  }
  graph->get_output_pin("y").connect_driver(side);
  auto trees = std::make_shared<std::map<std::string, Options::Virtual_buffer>>();
  (*trees)["root:Y"] = {"sky130_fd_sc_hd__buf_1", 4, 1};
  options.virtual_buffer_trees = trees;
  const auto evaluate = [](const Result& r) {
    Timing_feedback t;
    t.wns = 100;
    t.tns = 0;
    for (const auto& [pin, xy] : r.pin_locations) {
      t.pin(std::string(pin)).slack = 100;
    }
    return t;
  };
  for (bool split : {false, true}) {
    hhds::GraphLibrary owner;
    auto initial = place(*graph, owner, options);
    for (auto& [pin, xy] : initial.pin_locations) {
      const std::string name = pin;
      const bool far = name.starts_with("side:") || name.starts_with("out") || name.starts_with("load2:") || name.starts_with("load3:")
                       || (!split && name.starts_with("load"));
      xy = {far ? 100000. : 0., 0.};
    }
    Virtual_expansion stats;
    const auto r = wirelength_resynthesize(initial, options, evaluate, evaluate, stats);
    EXPECT_NE(r.report.find("accepted=1"), std::string::npos) << r.report;
    EXPECT_EQ(count(r.placed, "__wl_copy_root"), split ? 1U : 0U);
    EXPECT_EQ(count(initial, "__wl_copy_"), 0U);
    for (const auto& decl : r.placed.graph->get_io()->get_output_pin_decls()) {
      auto at = r.placed.graph->get_output_pin(decl.name).get_driver_pin();
      unsigned inversions = 0, visited = 0;
      while (!at.get_master_node().is_input_node()) {
        ASSERT_LT(++visited, 20U);
        auto n = at.get_master_node();
        ASSERT_TRUE(n.get_subnode_io());
        inversions += n.get_subnode_io()->get_name() == "sky130_fd_sc_hd__inv_1";
        at = n.get_sink_pin("A").get_driver_pin();
      }
      EXPECT_EQ(inversions, (decl.name == "y" || decl.name == "out4") ? 0U : 1U);
    }
  }
}

TEST_F(Buffer_repair, WirelengthTrialKeepsFixedMacroAndCellHalo) {
  const auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "macro", graph->get_input_pin("a")));
  for (unsigned i = 0; i < 4; ++i) {
    const auto name = std::format("out{}", i);
    graph->get_io()->add_output(name, i + 1);
    graph->get_io()->set_bits(name, 1);
    graph->get_output_pin(name).connect_driver(gate("sky130_fd_sc_hd__buf_1", std::format("load{}", i), root));
  }
  enable_floorplan();  // The inv_1 is a BLOCK. Only the root buffer tree is a resynthesis target.
  options.fp_resize = false;
  auto trees = std::make_shared<std::map<std::string, Options::Virtual_buffer>>();
  (*trees)["root:X"] = {"sky130_fd_sc_hd__buf_1", 4, 1};
  options.virtual_buffer_trees = trees;
  auto initial = place(*graph, flat, options);
  const auto macro = [](const Result& r) {
    for (const auto& c : r.floorplan.components) {
      if (c.name == "macro") {
        return c.place;
      }
    }
    throw std::runtime_error("missing fixed macro");
  };
  const auto fixed = macro(initial);
  ASSERT_EQ(fixed.status, Ann_place::Status::FIXED);
  for (auto& [pin, xy] : initial.pin_locations) {
    const std::string name = pin;
    xy = {name.starts_with("macro:") || name.starts_with("out") || name.starts_with("load") ? 100000. : 0., 0.};
  }
  options.fp_place = false;
  options.cell_halo = std::pair{0., 0.};
  bool observed = false;
  const auto evaluate = [&](const Result& r) {
    Timing_feedback t;
    t.wns = 100;
    t.tns = 0;
    for (const auto& [pin, xy] : r.pin_locations) {
      t.pin(std::string(pin)).slack = 100;
    }
    rapidjson::Document q;
    q.Parse(r.qor.c_str());
    if (q.IsObject() && q.HasMember("cell_halo")) {
      observed = true;
      EXPECT_TRUE(q["cell_halo"]["active"].GetBool());
      EXPECT_EQ(q["halo"]["x_um"].GetDouble(), 0);
      EXPECT_EQ(q["macro_halo"]["x_um"].GetDouble(), .46);
      EXPECT_EQ(macro(r), fixed);
    }
    return t;
  };
  Virtual_expansion stats;
  const auto r = wirelength_resynthesize(initial, options, evaluate, evaluate, stats);
  EXPECT_TRUE(observed) << r.report;
}

// The upstream cell carries a region scope that nothing needs any more. Flattening the trial again keeps its name (only
// the scopes that flatten adds may go), so the cone outside which it lies still matches and the trial can be taken.
TEST_F(Buffer_repair, WirelengthKeepsTheNameOfAScopedUpstreamCell) {
  const std::string scoped_name = "__flat___scope.upstream";
  const auto input = graph->get_input_pin("a");
  const auto upstream = gate("sky130_fd_sc_hd__inv_1", "upstream", input);
  const auto root = gate("sky130_fd_sc_hd__inv_1", "root", upstream);
  const auto side = gate("sky130_fd_sc_hd__buf_1", "side", input);
  graph->get_output_pin("y").connect_driver(side);
  for (unsigned index = 0; index < 5; ++index) {
    const auto name = std::format("out{}", index);
    graph->get_io()->add_output(name, index + 1);
    graph->get_io()->set_bits(name, 1);
    const auto pin = index == 4 ? side : gate("sky130_fd_sc_hd__buf_1", std::format("load{}", index), root);
    graph->get_output_pin(name).connect_driver(pin);
  }
  auto trees = std::make_shared<std::map<std::string, Options::Virtual_buffer>>();
  (*trees)["root:Y"] = {"sky130_fd_sc_hd__buf_1", 4, 1};
  options.virtual_buffer_trees = trees;
  hhds::GraphLibrary owner;
  auto initial = place(*graph, owner, options);
  for (auto node : initial.graph->body().nodes()) {
    if (node.get_name() == "upstream") {
      node.set_name(scoped_name);
    }
  }
  for (auto& component : initial.floorplan.components) {
    if (component.name == "upstream") {
      component.name = scoped_name;
    }
  }
  for (const auto& port : {"A", "Y"}) {
    auto position = initial.pin_locations.extract(std::string("upstream:") + port);
    ASSERT_FALSE(position.empty());
    position.key() = scoped_name + ":" + port;
    initial.pin_locations.insert(std::move(position));
  }
  const auto scope_pin = [&](Pin_label& label) {
    if (label.starts_with("upstream:")) {
      label = scoped_name + label.substr(label.rfind(':'));
    }
  };
  for (auto& net : initial.parasitics->nets) {
    scope_pin(net.driver);
    for (auto& node : net.nodes) {
      scope_pin(node.pin);
    }
  }
  for (auto& [pin, xy] : initial.pin_locations) {
    const std::string name = pin;
    const bool far = name.starts_with("side:") || name.starts_with("out") || name.starts_with("load2:") || name.starts_with("load3:");
    xy = {far ? 100000. : 0., 0.};
  }
  const auto evaluate = [](const Result& placed) {
    Timing_feedback timing;
    timing.wns = 100;
    timing.tns = 0;
    for (const auto& [pin, xy] : placed.pin_locations) {
      timing.pin(std::string(pin)).slack = 100;
    }
    return timing;
  };
  Virtual_expansion stats;
  const auto result = wirelength_resynthesize(initial, options, evaluate, evaluate, stats);
  EXPECT_EQ(result.report, "accepted=1.attempts=1");
  EXPECT_GT(count(result.placed, "__wl_copy_"), 0U);
  EXPECT_EQ(count(result.placed, scoped_name), 1U);
}

TEST_F(Buffer_repair, WireRegisterProofFoldsOnlyTheSameStateAfterReset) {
  auto lib_text = [](const std::string& path) {
    std::ifstream f(path);
    return std::string(std::istreambuf_iterator<char>(f), {});
  };
  auto lib = lib_text(options.liberty);
  lib.insert(lib.rfind('}'), lib_text("inou/lefdef/tests/data/sky130hd_seq.lib.fragment"));
  std::filesystem::create_directories(options.output_dir);
  options.liberty = options.output_dir + "/seq.lib";
  std::ofstream(options.liberty) << lib;
  liberty::Cell_library technology(options.liberty);
  auto master = source.create_io("sky130_fd_sc_hd__dfrtp_1");
  for (const auto& [name, id] : std::map<std::string, unsigned>{
           {      "D", 0},
           {    "CLK", 1},
           {"RESET_B", 2}
  }) {
    master->add_input(name, id);
    master->set_bits(name, 1);
  }
  master->add_output("Q", 0);
  master->set_bits("Q", 1);
  graph->get_io()->add_input("clk", 1);
  graph->get_io()->add_input("rst_n", 2);
  graph->get_io()->set_bits("clk", 1);
  graph->get_io()->set_bits("rst_n", 1);
  auto make = [&](const std::string& name) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_name(name);
    n.set_subnode(master);
    n.attr(attrs::aggregate_origin).set("q");
    for (const auto& [pin, port] : std::map<std::string, std::string>{
             {    "CLK",   "clk"},
             {      "D",     "a"},
             {"RESET_B", "rst_n"}
    }) {
      n.create_sink_pin(pin).connect_driver(graph->get_input_pin(port));
    }
    auto q = n.create_driver_pin("Q");
    gu::set_bits(q, 1);
    return n;
  };
  auto orig = make("q");
  gu::Color_group::set(orig, "core:registers");
  // Exercise real candidate creation before checking corruption and reset
  // phase handling on the hand-built pair below. Existing sinks hold all
  // three input-net boxes open at the far cluster.
  auto lef = lib_text(options.lefs.back());
  lef.insert(lef.rfind("END LIBRARY"), lib_text("inou/lefdef/tests/data/sky130hd_seq.lef.fragment"));
  options.lefs.back() = options.output_dir + "/seq.lef";
  std::ofstream(options.lefs.back()) << lef;
  unsigned out_id = 1;
  const auto observe = [&](hhds::Pin_class p, std::string name) {
    graph->get_io()->add_output(name, out_id++);
    graph->get_io()->set_bits(name, 1);
    graph->get_output_pin(name).connect_driver(p);
  };
  for (auto port : {"clk", "rst_n", "a"}) {
    observe(gate("sky130_fd_sc_hd__buf_1", "far_" + std::string(port), graph->get_input_pin(port)), "out_" + std::string(port));
  }
  for (unsigned i = 0; i < 4; ++i) {
    observe(gate("sky130_fd_sc_hd__buf_1", std::format("load{}", i), orig.get_driver_pin("Q")), std::format("out{}", i));
  }
  graph->get_output_pin("y").connect_driver(orig.get_driver_pin("Q"));
  auto trees = std::make_shared<std::map<std::string, Options::Virtual_buffer>>();
  (*trees)["q:Q"] = {"sky130_fd_sc_hd__buf_1", 5, 1};
  options.virtual_buffer_trees = trees;
  hhds::GraphLibrary place_owner;
  auto initial = place(*graph, place_owner, options);
  for (auto& [label, xy] : initial.pin_locations) {
    std::string name = label;
    const bool far = name == "y" || name.starts_with("far_") || name.starts_with("out") || name.starts_with("load2:") || name.starts_with("load3:");
    xy = {far ? 100000. : 0., 0.};
  }
  const auto timer = [](const Result& r) {
    Timing_feedback t;
    t.wns = 100;
    t.tns = 0;
    for (const auto& [pin, xy] : r.pin_locations) {
      t.pin(std::string(pin)).slack = 100;
    }
    return t;
  };
  Virtual_expansion stats;
  auto trial = wirelength_resynthesize(initial, options, timer, timer, stats);
  EXPECT_EQ(count(trial.placed, "__wl_copy_q"), 1U) << trial.report;
  for (auto n : trial.placed.graph->body().nodes()) {
    if (n.get_name() == "__wl_copy_q") {
      EXPECT_EQ(gu::Color_group::text(n), "core:registers");
    }
  }
  hhds::GraphLibrary trial_owner;
  auto normalized = wire_register_proof_view(*trial.placed.graph, trial_owner, technology, true);
  ASSERT_TRUE(normalized);
  EXPECT_FALSE(has_wire_register_replicas(*normalized));
  graph->get_output_pin("y").del_sink(orig.get_driver_pin("Q"));
  auto copy = make("__wl_copy_q");
  graph->get_output_pin("y").connect_driver(copy.get_driver_pin("Q"));
  hhds::GraphLibrary independent, after_reset;
  EXPECT_FALSE(wire_register_proof_view(*graph, independent, technology, false));
  auto folded = wire_register_proof_view(*graph, after_reset, technology, true);
  ASSERT_TRUE(folded);
  EXPECT_EQ(folded->get_output_pin("y").get_driver_pin().get_master_node().get_name(), "q");
  EXPECT_TRUE(has_wire_register_replicas(*graph));
  EXPECT_FALSE(has_wire_register_replicas(*folded));
  auto d = copy.get_sink_pin("D");
  d.del_sink(graph->get_input_pin("a"));
  d.connect_driver(orig.get_driver_pin("Q"));
  hhds::GraphLibrary bad;
  EXPECT_FALSE(wire_register_proof_view(*graph, bad, technology, true));
}
TEST_F(Buffer_repair, SynthesisBufferCleanupRecordsVirtualTreesWithoutTheCap) {
  auto inv = gate("sky130_fd_sc_hd__inv_1", "logic", graph->get_input_pin("a"));
  auto b1 = gate("sky130_fd_sc_hd__buf_1", "internal", inv);
  for (int i = 0; i < 3; ++i) {
    gate("sky130_fd_sc_hd__inv_1", "load" + std::to_string(i), b1);
  }
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__buf_1", "output_binding", inv));
  options.virtual_buffers = true;
  options.buffer_cleanup_max_fanout = 3;  // ignored: the wide tree becomes a virtual node
  auto cleaned = remove_synthesis_buffers(*graph, flat, options);
  EXPECT_EQ(cleaned.removed, 1U);
  ASSERT_EQ(cleaned.virtual_trees.size(), 1U);
  const auto& [root, tree] = *cleaned.virtual_trees.begin();
  EXPECT_EQ(root, "logic:Y");
  EXPECT_EQ(tree.loads, 4U);
  EXPECT_EQ(tree.buffers, 1U);
  EXPECT_EQ(tree.master, "sky130_fd_sc_hd__buf_1");
}
TEST_F(Buffer_repair, SynthesisBufferCleanupCollapsesInverterPairsIntoAVirtualTree) {
  auto in = gate("sky130_fd_sc_hd__buf_1", "input_binding", graph->get_input_pin("a"));
  auto x1 = gate("sky130_fd_sc_hd__inv_1", "x1", in);
  auto p0 = gate("sky130_fd_sc_hd__inv_1", "p0", x1);
  auto p1 = gate("sky130_fd_sc_hd__inv_1", "p1", x1);
  auto l0 = gate("sky130_fd_sc_hd__inv_1", "l0", p0);
  gate("sky130_fd_sc_hd__inv_1", "l1", p1);
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__buf_1", "output_binding", l0));
  options.virtual_buffers = true;
  auto cleaned = remove_synthesis_buffers(*graph, flat, options);
  EXPECT_EQ(cleaned.inverter_pairs, 2U);
  ASSERT_TRUE(cleaned.virtual_trees.contains("input_binding:X"));
  EXPECT_EQ(cleaned.virtual_trees.at("input_binding:X").loads, 2U);
  EXPECT_EQ(cleaned.virtual_trees.at("input_binding:X").buffers, 3U);
  Result state;
  state.graph = cleaned.graph;
  equivalent(state);                // a -> l0 -> y: still one inversion
  options.virtual_buffers = false;  // without virtual trees the pairs stay
  hhds::GraphLibrary kept;
  EXPECT_EQ(remove_synthesis_buffers(*graph, kept, options).inverter_pairs, 0U);
}
TEST_F(Buffer_repair, SynthesisBufferCleanupSplitsAnInverterReadByOtherLogic) {
  // x1 feeds an inverter pair (p0 -> l0) and a flop that reads the inverted value itself. The pair is buffering: l0
  // moves onto x1's driver, and x1 stays for the flop.
  auto in = gate("sky130_fd_sc_hd__buf_1", "input_binding", graph->get_input_pin("a"));
  auto x1 = gate("sky130_fd_sc_hd__inv_1", "x1", in);
  auto p0 = gate("sky130_fd_sc_hd__inv_1", "p0", x1);
  auto l0 = gate("sky130_fd_sc_hd__inv_1", "l0", p0);
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__buf_1", "output_binding", l0));
  auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);
  flop.set_name("state");
  flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")).connect_driver(x1);
  gu::set_bits(flop.create_driver_pin(0), 1);
  options.virtual_buffers = true;
  auto cleaned = remove_synthesis_buffers(*graph, flat, options);
  EXPECT_EQ(cleaned.inverter_pairs, 1U);
  ASSERT_TRUE(cleaned.virtual_trees.contains("input_binding:X"));
  EXPECT_EQ(cleaned.virtual_trees.at("input_binding:X").buffers, 1U);
  Result state;
  state.graph = cleaned.graph;
  equivalent(state);  // a -> l0 -> y: still one inversion
  std::set<std::string> names;
  for (auto n : state.graph->body().nodes()) {
    names.emplace(n.get_name());
    if (n.get_name() == "l0") {
      EXPECT_EQ(n.get_sink_pin("A").get_driver_pins().front().get_master_node().get_name(), "input_binding");
    }
    if (n.get_name() == "state") {
      EXPECT_EQ(n.get_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")).get_driver_pins().front().get_master_node().get_name(), "x1");
    }
  }
  EXPECT_TRUE(names.contains("x1"));
  EXPECT_FALSE(names.contains("p0"));
}
TEST_F(Buffer_repair, SynthesisBufferCleanupBypassesInnerModuleBoundaries) {
  // A buffer at the input of an inner module binds no port of the design: with virtual trees it is tree buffering.
  // The one that drives the design's output stays.
  const auto top = graph;
  auto child_io = source.create_io("region");
  child_io->add_input("a", 0);
  child_io->set_bits("a", 1);
  child_io->add_output("y", 0);
  child_io->set_bits("y", 1);
  graph = child_io->create_graph();
  gu::set_bits(graph->get_input_pin("a"), 1);
  auto entry = gate("sky130_fd_sc_hd__buf_1", "entry", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "logic", entry));
  graph = top;
  auto driver = gate("sky130_fd_sc_hd__inv_1", "upstream", top->get_input_pin("a"));
  auto instance = gu::create_typed_node(*top, Ntype_op::Sub);
  instance.set_name("region_instance");
  instance.set_subnode(child_io);
  instance.create_sink_pin("a").connect_driver(driver);
  auto out = instance.create_driver_pin("y");
  gu::set_bits(out, 1);
  top->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__buf_1", "output_binding", out));
  options.virtual_buffers = true;
  const auto clean = remove_synthesis_buffers(*top, flat, options);
  EXPECT_EQ(clean.removed, 1U);
  EXPECT_EQ(clean.boundary, 1U);
  ASSERT_EQ(clean.virtual_trees.size(), 1U);
  EXPECT_EQ(clean.virtual_trees.begin()->first, "upstream:Y");
  options.virtual_buffers = false;  // without virtual trees every module boundary keeps its buffer
  hhds::GraphLibrary kept;
  EXPECT_EQ(remove_synthesis_buffers(*top, kept, options).boundary, 2U);
}
TEST_F(Buffer_repair, SynthesisBufferCleanupPreservesFixedAndControlCones) {
  auto inv = gate("sky130_fd_sc_hd__inv_1", "logic", graph->get_input_pin("a"));
  auto fixed = gate("sky130_fd_sc_hd__buf_1", "fixed", inv);
  Ann_place location;
  location.status = Ann_place::Status::FIXED;
  fixed.get_master_node().attr(attrs::place).set(location);
  auto control = gate("sky130_fd_sc_hd__buf_1", "control", inv);
  auto reset = gate("sky130_fd_sc_hd__inv_1", "reset_logic", control);
  gu::add_signal_roles(reset, attrs::signal_reset);
  // Also consumed as data: its reset role, rather than a named reset sink,
  // protects the complete cone and its distribution branches.
  auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);
  flop.set_name("state");
  flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")).connect_driver(reset);
  auto data = gate("sky130_fd_sc_hd__buf_1", "data_branch", inv);
  auto out = gate("sky130_fd_sc_hd__buf_1", "output_binding", data);
  graph->get_output_pin("y").connect_driver(out);
  // The reset cone's sibling distribution branches are protected as well.
  const auto cleaned = remove_synthesis_buffers(*graph, flat, options);
  EXPECT_EQ(cleaned.removed, 0U);
  EXPECT_EQ(cleaned.protected_cells, 4U);
}
TEST_F(Buffer_repair, FrozenResetDistributionDoesNotReuseBufferedPlacement) {
  auto driver = gate("sky130_fd_sc_hd__buf_1", "reset_source", graph->get_input_pin("a"));
  for (int i = 0; i < 9; ++i) {
    const auto name = i ? "y" + std::to_string(i) : std::string("y");
    if (i) {
      graph->get_io()->add_output(name, i);
      graph->get_io()->set_bits(name, 1);
    }
    graph->get_output_pin(name).connect_driver(gate("sky130_fd_sc_hd__inv_1", "sink" + std::to_string(i), driver));
  }
  gu::add_signal_roles(driver, attrs::signal_reset);
  options.pcrs = false;
  options.reset_fanout = 3;
  options.cache_dir = options.output_dir + "/cache";
  std::filesystem::create_directories(options.cache_dir);
  options.runtime_policy = std::make_shared<Mutation_policy>();
  auto run = [&](bool buffer_freeze, bool size_freeze, unsigned expected_min) -> std::string {
    options.runtime_policy->no_buffer_edits = buffer_freeze;
    options.runtime_policy->no_sizing = size_freeze;
    hhds::GraphLibrary owner;
    const auto result = place(*graph, owner, options);
    const auto buffers = count(result, "__place_rsttree");
    if (buffer_freeze) {
      EXPECT_EQ(buffers, 0u);
    } else {
      EXPECT_GE(buffers, expected_min);
    }
    std::ifstream in(options.cache_dir + "/placement.json");
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    rapidjson::Document cached;
    cached.Parse(text.c_str());
    if (!cached.IsObject() || !cached.HasMember("environment")) {
      ADD_FAILURE() << "placement did not write its cache environment";
      return {};
    }
    return cached["environment"].GetString();
  };
  const auto buffered = run(false, false, 1);
  const auto frozen = run(true, false, 0);
  EXPECT_NE(buffered, frozen);
  EXPECT_EQ(frozen, run(true, false, 0));
  EXPECT_NE(frozen, run(true, true, 0));  // Same rail topology, different repair permission.
  EXPECT_EQ(buffered, run(false, false, 1));
  // Keep the graph and all rail settings fixed while varying the data tree policy.
  options.virtual_buffers = true;
  const auto singles = run(false, false, 1);
  options.pair_virtual_buffers = true;
  const auto paired = run(false, false, 1);
  EXPECT_NE(singles, paired);
  EXPECT_EQ(paired, run(false, false, 1));
  options.virtual_buffer_fanout = 12;
  const auto capped = run(false, false, 1);
  EXPECT_NE(capped, paired);
  options.region_fanout[7] = 8;
  const auto local = run(false, false, 1);
  EXPECT_NE(local, capped);
  options.legroute_pre_growth = true;
  EXPECT_NE(local, run(false, false, 1));
  options.legroute_pre_growth = false;
  EXPECT_EQ(local, run(false, false, 1));
}

TEST_F(Buffer_repair, SynthesisBufferCleanupProtectsControlsAcrossHierarchy) {
  const auto top = graph;
  auto child_io = source.create_io("region");
  child_io->add_input("a", 0);
  child_io->set_bits("a", 1);
  child_io->add_output("y", 0);
  child_io->set_bits("y", 1);
  graph = child_io->create_graph();
  gu::set_bits(graph->get_input_pin("a"), 1);
  auto inv = gate("sky130_fd_sc_hd__inv_1", "logic", graph->get_input_pin("a"));
  auto internal = gate("sky130_fd_sc_hd__buf_1", "internal", inv);
  auto boundary = gate("sky130_fd_sc_hd__buf_1", "output_binding", internal);
  graph->get_output_pin("y").connect_driver(boundary);
  graph = top;
  auto instance = gu::create_typed_node(*top, Ntype_op::Sub);
  instance.set_name("region_instance");
  instance.set_subnode(child_io);
  instance.create_sink_pin("a").connect_driver(top->get_input_pin("a"));
  auto out = instance.create_driver_pin("y");
  gu::set_bits(out, 1);
  top->get_output_pin("y").connect_driver(out);
  const auto clean = remove_synthesis_buffers(*top, flat, options);
  EXPECT_EQ(clean.removed, 1U);
  EXPECT_EQ(clean.boundary, 1U);
  // A native state reset sink is outside the region. Its complete internal
  // ancestry must survive the cleanup, independent of names or pin aliases.
  auto flop = gu::create_typed_node(*top, Ntype_op::Flop);
  flop.set_name("state");
  flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "reset_pin")).connect_driver(out);
  hhds::GraphLibrary protected_library;
  const auto protected_copy = remove_synthesis_buffers(*top, protected_library, options);
  EXPECT_EQ(protected_copy.removed, 0U);
  EXPECT_EQ(protected_copy.protected_cells, 2U);
}
TEST_F(Buffer_repair, UnnamedControlWiringDoesNotProtectUnrelatedBuffers) {
  // A reset tree that crosses an unnamed wiring node must protect only its own ancestry. Protection used to key
  // every unnamed node as "", so a data buffer driven by a DIFFERENT unnamed node inherited the reset tree's
  // protection and repair could never rebuild it (litepci: a BUFx2 driving a 2 mm, 8-SRAM data net).
  const auto wire = [&](hhds::Pin_class from) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Or);  // unnamed single-input wiring
    n.create_sink_pin(0).connect_driver(from);
    auto out = n.create_driver_pin(0);
    gu::set_bits(out, 1);
    return out;
  };
  auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);
  flop.set_name("state");
  flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "reset_pin")).connect_driver(wire(graph->get_input_pin("a")));
  flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")).connect_driver(graph->get_input_pin("a"));
  gu::set_bits(flop.create_driver_pin(0), 1);
  auto data = gate("sky130_fd_sc_hd__buf_1", "data_buffer", wire(graph->get_input_pin("a")));
  auto inv = gate("sky130_fd_sc_hd__inv_1", "logic", data);
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__buf_1", "output_binding", inv));
  const auto cleaned = remove_synthesis_buffers(*graph, flat, options);
  EXPECT_EQ(cleaned.protected_cells, 0U);
  EXPECT_EQ(cleaned.removed, 1U);
}
TEST_F(Buffer_repair, FinalLegalizationReusesTimingOnlyForIdenticalPhysicalState) {
  options.density = .5;
  options.tile_spread = false;  // the spread re-runs on the final pass; this test needs an identical physical state
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "sink", graph->get_input_pin("a")));
  auto initial = place(*graph, flat, options);
  ASSERT_TRUE(initial.gp_density_weight);
  const auto before = timing(initial);
  unsigned calls = 0;
  const Evaluate evaluate = [&](const Result& state) {
    ++calls;
    return timing(state);
  };
  auto reused = finalize_placement(initial, options, evaluate, before);
  EXPECT_EQ(calls, 0U);
  EXPECT_EQ(reused.timing->delay, before.delay);
  EXPECT_EQ(reused.placed.parasitics->nets, initial.parasitics->nets);
  EXPECT_EQ(reused.placed.gp_density_weight, initial.gp_density_weight);
  equivalent(reused.placed);
  rapidjson::Document report;
  report.Parse(reused.report.c_str());
  EXPECT_TRUE(report["reused_timing"].GetBool());
  auto changed = options;
  changed.resistance_ohm_um = 40;
  changed.capacitance_ff_um = 42;
  const auto retimed = finalize_placement(initial, changed, evaluate, before);
  EXPECT_EQ(calls, 1U);
  EXPECT_NE(retimed.placed.parasitics->nets, initial.parasitics->nets);
  report.Parse(retimed.report.c_str());
  EXPECT_FALSE(report["reused_timing"].GetBool());
}
TEST_F(Buffer_repair, FinalLegalizationAcceptsGpTargetAtTheTerminalCap) {
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "sink", graph->get_input_pin("a")));
  options.density = options.terminal_legalize_options.max_density;
  const auto initial = place(*graph, flat, options);
  const auto result = finalize_placement(initial, options, [](const Result&) { return Timing_feedback{}; });
  EXPECT_EQ(options.density, options.terminal_legalize_options.max_density);
  EXPECT_EQ(result.placed.floorplan.die.xl, initial.floorplan.die.xl);
  EXPECT_EQ(result.placed.floorplan.die.yl, initial.floorplan.die.yl);
  EXPECT_EQ(result.placed.floorplan.die.xh, initial.floorplan.die.xh);
  EXPECT_EQ(result.placed.floorplan.die.yh, initial.floorplan.die.yh);
  EXPECT_NO_THROW(check_placed_legality(result.placed, options));
}

TEST_F(Buffer_repair, FinalLegalizationRestoresThePlacersOwnPins) {
  // The macro-to-cell handoff freezes pins for its solve; without an imported floorplan they stay the placer's
  // own, so the final handoff may still shape them on the IO layers.
  options.density = .5;
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "sink", graph->get_input_pin("a")));
  auto initial = place(*graph, flat, options);
  ASSERT_FALSE(initial.floorplan.terminals.empty());
  for (auto& terminal : initial.floorplan.terminals) {
    terminal.status = physical::Status::FIXED;  // a stage freeze
  }
  const auto evaluate = [&](const Result& state) { return timing(state); };
  const auto own = finalize_placement(initial, options, evaluate);
  for (size_t i = 0; i < own.placed.floorplan.terminals.size(); ++i) {
    const auto& t = own.placed.floorplan.terminals[i];
    EXPECT_EQ(t.status, physical::Status::PLACED) << t.name;
    EXPECT_EQ(std::pair(t.x, t.y), std::pair(initial.floorplan.terminals[i].x, initial.floorplan.terminals[i].y)) << t.name;
  }
  // Pins of an imported floorplan are the user's: their FIXED status survives.
  const auto def = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "user_pins.def";
  physical::write_def(initial.floorplan, def.string());
  auto user = options;
  user.floorplan = def.string();
  const auto kept = finalize_placement(initial, user, evaluate);
  for (const auto& t : kept.placed.floorplan.terminals) {
    EXPECT_EQ(t.status, physical::Status::FIXED) << t.name;
  }
}
TEST_F(Buffer_repair, FinalLegalizationPreservesOptimizerProvenanceAndRefreshesGeometry) {
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "sink", graph->get_input_pin("a")));
  options.density = .5;
  auto initial = place(*graph, flat, options);
  // The optimizer's route model is provenance: final legalization keeps the
  // value the prior report recorded, whichever estimator it names.
  for (const char* model : {"rsmt", "rudy"}) {
    rapidjson::Document prior;
    prior.Parse(initial.qor.c_str());
    ASSERT_TRUE(prior.IsObject());
    auto& allocator = prior.GetAllocator();
    prior["route_model"].SetString(model, allocator);
    prior["incremental"]["enabled"].SetBool(true);
    prior["incremental"]["hit"].SetBool(true);
    prior["incremental"]["reused_blocks"].SetUint(1);
    prior["incremental"]["changed_blocks"].SetUint(0);
    prior["gp_converged"].SetBool(true);
    prior["gp_overflow"].SetDouble(.125);
    prior["initial_hpwl_um"].SetDouble(123);
    prior["virtual_filler_count"].SetUint(7);
    prior["virtual_filler_area_um2"].SetDouble(8);
    prior["virtual_filler_size_x_um"].SetDouble(2);
    prior["virtual_filler_size_y_um"].SetDouble(4);
    prior["virtual_filler_count_limited"].SetBool(true);
    prior["hpwl_um"].SetDouble(-1);
    prior["rc_identity"].SetString("stale", allocator);
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    prior.Accept(writer);
    initial.qor = buffer.GetString();
    const auto result = finalize_placement(initial, options, [](const Result&) { return Timing_feedback{}; });
    rapidjson::Document final;
    final.Parse(result.placed.qor.c_str());
    ASSERT_TRUE(final.IsObject());
    for (const auto* key : {"incremental", "gp_converged", "gp_overflow", "initial_hpwl_um", "virtual_filler_count", "virtual_filler_area_um2",
                            "virtual_filler_size_x_um", "virtual_filler_size_y_um", "virtual_filler_count_limited", "route_model"}) {
      EXPECT_EQ(final[key], prior[key]) << key;
      EXPECT_EQ(final["before_final_legalization"][key], prior[key]) << key;
    }
    EXPECT_GE(final["hpwl_um"].GetDouble(), 0);
    EXPECT_STRNE(final["rc_identity"].GetString(), "stale");
    EXPECT_EQ(final["before_final_legalization"]["hpwl_um"].GetDouble(), -1);
    check_legality(physical::read_lef(options.lefs), result.placed.floorplan);
  }
}
TEST_F(Buffer_repair, DensityMilestonesKeepWarmupWithoutRepeatingSta) {
  auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "sink", root));
  options.virtual_fillers = false;
  options.iterations = options.min_iterations = 12;
  options.post_density_factor = 0;
  options.final_timing_start = 2;
  options.macro_timing_interval = 1;
  options.final_timing_schedule = "late";
  options.fp_evaluate = [&](const Result& state) { return timing(state); };
  const auto placed = place(*graph, flat, options);
  std::ifstream trace(options.output_dir + "/final_timing.jsonl");
  std::set<int> iterations;
  for (std::string line; std::getline(trace, line);) {
    rapidjson::Document d;
    d.Parse(line.c_str());
    ASSERT_FALSE(d.HasParseError());
    iterations.insert(d["iteration"].GetInt());
  }
  EXPECT_EQ(iterations, (std::set<int>{2, 12}));
  EXPECT_NO_THROW(timing(placed));
  equivalent(placed);
}
TEST_F(Buffer_repair, FinalGpPreservesTopologyUntilLegalRepair) {
  auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  for (unsigned i = 0; i < 6; ++i) {
    const auto name = i ? "y" + std::to_string(i) : std::string("y");
    if (i) {
      graph->get_io()->add_output(name, i);
      graph->get_io()->set_bits(name, 1);
    }
    graph->get_output_pin(name).connect_driver(gate("sky130_fd_sc_hd__inv_1", "sink" + std::to_string(i), root));
  }
  options.virtual_fillers = false;
  // Depth two runs at iteration one. Timing starts at two, so depths three
  // and four must not inspect the subsequently repaired topology.
  options.cell_jump = {.depth = 4, .settle = 1, .interval = 2, .fix_period = 1};
  options.core = options.die = {0, 0, 500, 50};
  options.resistance_ohm_um = 1000;
  options.capacitance_ff_um = 10;
  options.macro_timing_interval = 2;
  options.final_timing_start = 0;  // Short fixture: exercise in-loop timing.
  options.iterations = options.min_iterations = 12;
  options.post_density_factor = 0;
  options.fp_evaluate = [&](const Result& state) {
    auto score = timing(state);  // Check real RC provenance on every trial.
    options.whatif = &timing_session->whatif();
    const auto inserted = count(state, "__place_rebuffer");
    score.delay = inserted ? 1 : 2;
    score.area = inserted ? 0 : 100;
    score.wns = score.tns = -1;
    score.hold_wns = 0;
    score.violations = 0;
    score.electrical_excess = 0;
    score.for_each_pin([&](const auto& name, const auto&) {
      auto& pin = score.at_pin(name);
      pin.slack = -.1 * options.whatif->clock_period() / score.time_unit_ps;
    });
    return score;
  };
  const auto placed = place(*graph, flat, options);
  std::ifstream jumps(options.output_dir + "/cell_jump.jsonl");
  std::string jump_line;
  ASSERT_TRUE(std::getline(jumps, jump_line));
  rapidjson::Document jump;
  jump.Parse(jump_line.c_str());
  ASSERT_FALSE(jump.HasParseError());
  EXPECT_EQ(jump["iteration"].GetInt(), 1);
  EXPECT_EQ(jump["depth"].GetUint(), 2U);
  EXPECT_FALSE(std::getline(jumps, jump_line));
  EXPECT_EQ(count(placed, "__place_rebuffer"), 0U);
  EXPECT_EQ(count(placed, "root"), 1U);
  equivalent(placed);
  check_legality(physical::read_lef(options.lefs), placed.floorplan);
  EXPECT_EQ(count(Result{.graph = graph}, "__place_rebuffer"), 0U);
}
TEST_F(Buffer_repair, FinalGpDoesNotRemoveBuffersOnProvisionalTiming) {
  auto b = gate("sky130_fd_sc_hd__buf_1", "buffer", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "sink", b));
  options.macro_timing_interval = 2;
  options.final_timing_start = 0;  // Short fixture: exercise in-loop timing.
  options.iterations = options.min_iterations = 8;
  options.post_density_factor = 0;
  const auto directory = options.output_dir;
  for (unsigned mode = 0; mode < 4; ++mode) {
    options.output_dir = directory + "/" + std::to_string(mode);
    // Timing precedes the default jump schedule.
    // The short run need not budget for depths that timing will cancel.
    options.cell_jump.depth = 4;
    options.fp_evaluate = [&](const Result& state) {
      auto score = timing(state);
      options.whatif = &timing_session->whatif();
      const double period = options.whatif->clock_period();
      const bool present = count(state, "buffer");
      score.delay = present ? 2 : mode == 2 ? 3 : 1;
      score.area = present ? 2 : 1;
      score.wns = score.tns = 0;
      score.hold_wns = 0;
      score.violations = 0;
      score.electrical_excess = 0;
      score.for_each_pin([&](const auto& name, const auto&) {
        auto& pin = score.at_pin(name);
        pin.slack = (mode == 1 ? .005 : .05) * period / score.time_unit_ps;
        pin.load_ff = 0;
        pin.slew = 0;
      });
      return score;
    };
    hhds::GraphLibrary owner;
    const auto placed = place(*graph, owner, options);
    EXPECT_FALSE(std::filesystem::exists(options.output_dir + "/cell_jump.jsonl"));
    EXPECT_EQ(count(placed, "buffer"), 1U) << mode;
    EXPECT_NO_THROW(timing(placed));
    equivalent(placed);
    check_legality(physical::read_lef(options.lefs), placed.floorplan);
  }
}

TEST_F(Buffer_repair, GpTimingSnapshotsOwnRcAndMatchFractionalGeometry) {
  auto p = graph->get_input_pin("a");
  for (int i = 0; i < 3; ++i) {
    p = gate("sky130_fd_sc_hd__inv_1", "cell" + std::to_string(i), p);
  }
  graph->get_output_pin("y").connect_driver(p);
  options.macro_timing_interval = 2;
  options.final_timing_start = 0;
  options.iterations = options.min_iterations = 8;
  options.post_density_factor = 0;
  options.cell_jump.depth = 0;
  const auto tech = physical::read_lef(options.lefs);
  std::shared_ptr<physical::Parasitics> first_rc;
  std::string first_serialized;
  unsigned calls = 0;
  bool fractional = false;
  options.fp_evaluate = [&](const Result& snapshot) {
    ++calls;
    for (const auto& cell : snapshot.floorplan.components) {
      const auto& master = tech.macros.at(cell.macro);
      for (const char* pin : {"A", "Y"}) {
        const auto [dx, dy] = physical::oriented_center(master, master.pins.at(pin).shapes.front().rect, cell.place.orientation);
        const auto xy = snapshot.pin_locations.at(cell.name + ":" + pin);
        const double x = xy.first - dx * tech.dbu, y = xy.second - dy * tech.dbu;
        // The exported DBU pose and the electrical pin geometry must describe
        // the same checkpoint, including legal row flips. GP RC may retain the
        // sub-DBU movement that the graph and DEF cannot represent.
        EXPECT_NEAR(x, cell.place.x, .500001);
        EXPECT_NEAR(y, cell.place.y, .500001);
        fractional |= std::abs(x - std::round(x)) > 1e-6 || std::abs(y - std::round(y)) > 1e-6;
      }
    }
    if (!first_rc) {
      first_rc = snapshot.parasitics;
      first_serialized = physical::serialize_parasitics(*first_rc);
    } else {
      EXPECT_EQ(physical::serialize_parasitics(*first_rc), first_serialized);
    }
    return timing(snapshot);  // Also checks graph poses against RC provenance.
  };
  const auto placed = place(*graph, flat, options);
  EXPECT_GT(calls, 1U);
  EXPECT_TRUE(fractional);
  ASSERT_TRUE(first_rc);
  EXPECT_EQ(physical::serialize_parasitics(*first_rc), first_serialized);
  check_legality(tech, placed.floorplan);
  equivalent(placed);
}

TEST_F(Buffer_repair, SingleCellLegalizationKeepsEveryExistingNeighborFixed) {
  // The production stage selection must also preserve an explicit ECO frame.
  options.fp_place = options.final_cells = true;
  options.utilization = 0.25;
  auto b = gate("sky130_fd_sc_hd__buf_1", "b", graph->get_input_pin("a"));
  auto p = gate("sky130_fd_sc_hd__inv_1", "invert", b);
  graph->get_output_pin("y").connect_driver(p);
  const auto before = place(*graph, flat, options);
  auto added = gate("sky130_fd_sc_hd__buf_1", "added", p);
  gu::drop_drivers(graph->get_output_pin("y"));
  graph->get_output_pin("y").connect_driver(added);
  auto seed = before.floorplan.components.front().place;
  seed.status = Ann_place::Status::PLACED;
  added.get_master_node().attr(attrs::place).set(seed);
  options.previous = std::make_shared<physical::Floorplan>(before.floorplan);
  options.changed_cells = {"added"};
  options.legalize_cells = true;
  hhds::GraphLibrary owner;
  const auto after = place(*graph, owner, options);
  for (const auto& old : before.floorplan.components) {
    const auto next = std::find_if(after.floorplan.components.begin(), after.floorplan.components.end(), [&](const auto& c) { return c.name == old.name; });
    ASSERT_NE(next, after.floorplan.components.end());
    EXPECT_EQ(next->place, old.place);
  }
  rapidjson::Document qor;
  qor.Parse(after.qor.c_str());
  EXPECT_TRUE(qor["eco"]["single_cell"].GetBool());
  equivalent(after);
}
TEST_F(Buffer_repair, PreGrowthRemapsOnlySlackRichCellsAndRechecksTheGrid) {
  auto pin = graph->get_input_pin("a");
  for (unsigned i = 0; i < 5; ++i) {
    pin = gate("sky130_fd_sc_hd__inv_1", std::format("i{}", i), pin);
  }
  graph->get_output_pin("y").connect_driver(pin);
  options.utilization = .15;
  auto initial = place(*graph, flat, options);
  for (const auto& n : initial.graph->body().nodes()) {
    gu::Placement_block::set(n, "region");
  }
  Color_request request;
  request.goal = Color_request::Goal::area;
  request.prover = "native";
  request.max_colors = 1;
  request.pressure_cells = {"i1", "i2", "i3"};
  const std::vector<std::pair<std::string, synth::Cone_provider>> providers{
      {"native", [](const auto& logic, const auto& boundary, const auto& lib) { return synth::map_cone("native.color", logic, boundary, lib); }}};
  // Hold margins are controlled independently of the actual placed setup times.
  for (const int mode : {0, 1, 2}) {
    const auto evaluate = [&](const Result& frame) {
      auto t = timing(frame);
      t.hold_wns = mode == 1 && count(frame, "__place_color") ? -1 : 1;
      for (const auto& [name, xy] : frame.pin_locations) {
        t.pin(std::string(name)).slack = 1;
        if (mode == 0) {
          t.pin(std::string(name)).hold_slack.reset();
        } else {
          t.pin(std::string(name)).hold_slack = 1;
        }
      }
      return t;
    };
    const auto result = resynthesize_colors(initial, options, evaluate, providers, request);
    SCOPED_TRACE(result.report);
    EXPECT_EQ(count(initial, "i"), 5u);
    EXPECT_EQ(result.colors_tried.size(), mode == 0 ? 0u : 1u);
    EXPECT_EQ(result.colors.size(), mode == 2 ? 1u : 0u);
    EXPECT_EQ(count(result.placed, "i"), mode == 2 ? 2u : 5u);
    if (mode == 2) {
      EXPECT_TRUE(result.placed.cells_legal);
      EXPECT_TRUE(result.placed.stable_global_route);
      EXPECT_TRUE(result.placed.buffer_plan);
      EXPECT_NE(result.report.find("sat_equivalent"), std::string::npos);
      EXPECT_EQ(count(result.placed, "__place_color"), 1u);
    }
  }
}

TEST(PhysicalAcceptance, SetupProgressDoesNotRequireChangingTheLongestArrival) {
  Timing_feedback before;
  before.delay = 100;
  before.area = 10;
  before.wns = -20;
  before.tns = -50;
  before.hold_wns = 0;
  auto after = before;
  after.wns = -10;
  after.area = 10.1;
  EXPECT_TRUE(timing_improves(before, after));
  after = before;
  after.tns = -40;
  EXPECT_TRUE(timing_improves(before, after));
  // A material setup gain outranks the electrical tally; a marginal one (under 1% of the violation) does not.
  after.violations = 1;
  after.electrical_excess = .5;
  EXPECT_TRUE(timing_improves(before, after));
  after.tns = -49.9;
  EXPECT_FALSE(timing_improves(before, after));
  after.violations = 0;
  after.electrical_excess = 0;
  EXPECT_TRUE(timing_improves(before, after));
  after = before;
  after.wns = -10;
  after.hold_wns = -1;
  EXPECT_FALSE(timing_improves(before, after));
  after = before;
  after.wns = -10;
  after.tns = -60;
  EXPECT_FALSE(timing_improves(before, after));
  before.wns = 1;
  before.tns = 0;
  after = before;
  after.wns = 2;
  EXPECT_FALSE(timing_improves(before, after));
}
TEST(PhysicalAcceptance, ALargeSetupGainMayCostALittleOfAHoldViolationThatWasAlreadyThere) {
  Timing_feedback before;
  before.delay = 11000;
  before.area = 10;
  before.wns = -7000;
  before.tns = -5.0e6;
  before.hold_wns = -266;
  auto after = before;
  after.delay = 4000;
  after.wns = -200;
  after.tns = -8000;
  after.hold_wns = -270;  // 4 ps of hold for 6.8 ns of setup
  EXPECT_TRUE(timing_improves(before, after));
  after.hold_wns = -266 - 60;  // more than the trade allows
  EXPECT_FALSE(timing_improves(before, after));
  after.hold_wns = -266 - 40;  // the loss must also be small against the gain
  after.wns = -7000 + 100;
  after.tns = -4.9e6;
  after.delay = 10000;
  EXPECT_FALSE(timing_improves(before, after));
  // A hold that was clean and turns violating is not traded.
  before.hold_wns = 0;
  after = before;
  after.delay = 4000;
  after.wns = -200;
  after.tns = -8000;
  after.hold_wns = -4;
  EXPECT_FALSE(timing_improves(before, after));
  // Without any setup gain a hold loss is refused as before.
  before.hold_wns = -266;
  after = before;
  after.area = 9;
  after.hold_wns = -267;
  EXPECT_FALSE(timing_improves(before, after));
}
TEST(SteinerRepair, SplitsLongEdgesAndVisitsEverySinkExactlyOnce) {
  const std::vector<Point> locations{
      {10000,    0},
      {10000, 5000},
      { 5000, 5000},
      {    0, 5000}
  };
  const auto plan = plan_buffers({0, 0}, locations, {1, 1, 1, 1}, 0.5, 10, 2, 2000, 0.0001);
  ASSERT_GT(plan.buffers.size(), 4);
  std::vector<unsigned> seen(locations.size());
  std::set<unsigned> visited;
  const auto walk = [&](auto&& self, Point origin, const std::vector<Buffer_tree::Load>& loads) -> void {
    EXPECT_LE(loads.size(), 2);
    for (const auto& load : loads) {
      if (load.buffer) {
        ASSERT_TRUE(visited.insert(load.index).second);
        const auto& b = plan.buffers.at(load.index);
        EXPECT_LE(std::abs(origin.first - b.position.first) + std::abs(origin.second - b.position.second), 2000 + 1e-6);
        self(self, b.position, b.loads);
      } else {
        ++seen.at(load.index);
        const auto xy = locations.at(load.index);
        EXPECT_LE(std::abs(origin.first - xy.first) + std::abs(origin.second - xy.second), 2000 + 1e-6);
      }
    }
  };
  walk(walk, Point{0, 0}, plan.root);
  for (const auto n : seen) {
    EXPECT_EQ(n, 1);
  }
  EXPECT_EQ(visited.size(), plan.buffers.size());
}
TEST(SteinerRepair, CoincidentPinsAndAlreadySmallNets) {
  const std::vector<Point> pins(20, {100, 100});
  const auto plan = plan_buffers({100, 100}, pins, std::vector<double>(20, 2), 1, 8, 4, 100, 0.01);
  ASSERT_FALSE(plan.buffers.empty());
  unsigned leaves = 0;
  for (const auto& b : plan.buffers) {
    EXPECT_EQ(b.position, Point(100, 100));
    EXPECT_LE(b.loads.size(), 4);
    for (const auto& l : b.loads) {
      leaves += !l.buffer;
    }
  }
  for (const auto& l : plan.root) {
    leaves += !l.buffer;
  }
  EXPECT_EQ(leaves, 20);
  const auto small = plan_buffers(
      {
          0, 0
  },
      {{1, 0}, {0, 1}}, {1, 1}, 1, 8, 4, 100, 0.01);
  EXPECT_TRUE(small.buffers.empty());
  EXPECT_EQ(small.root.size(), 2);
}
TEST(SteinerRepair, LargeSpatialNetExceedsOldTerminalAndBufferLimits) {
  std::vector<Point> pins;
  for (unsigned i = 0; i < 5000; ++i) {
    pins.emplace_back(10 * (i % 100), 10 * (i / 100));
  }
  const auto plan = plan_buffers({-10, -10}, pins, std::vector<double>(pins.size(), 1), .25, 4, 4, 100, 0);
  EXPECT_GT(plan.buffers.size(), 256);
  std::vector<unsigned> seen(pins.size()), parents(plan.buffers.size());
  const auto check = [&](Point xy, const std::vector<Buffer_tree::Load>& loads) {
    EXPECT_LE(loads.size(), 4);
    double cap = 0;
    for (const auto& load : loads) {
      const auto target = load.buffer ? plan.buffers.at(load.index).position : pins.at(load.index);
      EXPECT_LE(std::abs(xy.first - target.first) + std::abs(xy.second - target.second), 100 + 1e-6);
      if (load.buffer) {
        ++parents.at(load.index);
        cap += .25;
      } else {
        ++seen.at(load.index);
        cap += 1;
      }
    }
    EXPECT_LE(cap, 4 + 1e-6);
  };
  for (size_t i = 0; i < plan.buffers.size(); ++i) {
    for (const auto& load : plan.buffers[i].loads) {
      if (load.buffer) {
        EXPECT_LT(load.index, i);
      }
    }
    check(plan.buffers[i].position, plan.buffers[i].loads);
  }
  check({-10, -10}, plan.root);
  for (const auto n : seen) {
    EXPECT_EQ(n, 1);
  }
  for (const auto n : parents) {
    EXPECT_EQ(n, 1);
  }
}
TEST(SteinerRepair, StrongSourceCanKeepDirectConnectionBeyondBufferSpacing) {
  const Buffer_drive repeater{1, 20, 20, 4, 20, 1000, 1};
  const Buffer_drive source{1, 100, 1000, 32, 1, 10, 1};
  const auto plan = plan_buffer_choices(
      {
          0, 0
  },
      {{100, 0}, {0, 100}}, {1, 1}, {100, 100}, {repeater}, source, .01, .001);
  EXPECT_TRUE(plan.buffers.empty());
  ASSERT_EQ(plan.root.size(), 2);
  EXPECT_FALSE(plan.root[0].buffer);
  EXPECT_FALSE(plan.root[1].buffer);
}
TEST(SteinerRepair, DriveChoiceRespectsRootAndLargeSinkCapacitance) {
  const Buffer_drive weak{.1, 4, 1000, 4, 1, 1000, 1};
  const Buffer_drive strong{.5, 64, 1000, 32, 2, 50, 2};
  auto driver = weak;
  driver.max_cap_ff = .6;
  const auto plan = plan_buffer_choices(
      {
          0, 0
  },
      {{100, 0}, {0, 100}}, {20, 1}, {10, 100}, {weak, strong}, driver, .1, .001);
  ASSERT_FALSE(plan.buffers.empty());
  EXPECT_EQ(plan.root.size(), 1);
  EXPECT_TRUE(plan.root.front().buffer);
  bool drives_heavy = false;
  for (const auto& branch : plan.buffers) {
    for (const auto& load : branch.loads) {
      if (!load.buffer && load.index == 0) {
        EXPECT_EQ(branch.drive, 1);
        drives_heavy = true;
      }
    }
  }
  EXPECT_TRUE(drives_heavy);
  EXPECT_THROW(plan_buffer_choices(
                   {
                       0, 0
  },
                   {{1, 0}}, {100}, {0}, {weak, strong}, driver, .1, .001),
               std::runtime_error);
}
TEST(SteinerRepair, LegalWeakSourceCanUseOneRepeaterBeyondSpacingHint) {
  const Buffer_drive repeater{.1, 100, 20, 32, 1, 10, 1};
  const Buffer_drive source{.1, 100, 1000, 32, 1, 10000, 1};
  const std::vector<Point> loads{
      {100,   0},
      {  0, 100}
  };
  const auto plan = plan_buffer_choices({0, 0}, loads, {10, 10}, {1000, 1000}, {repeater}, source, .01, .001);
  // The source's load is electrically legal. One strong repeater isolates it
  // without multiplying branches merely to satisfy the spacing heuristic.
  ASSERT_EQ(plan.buffers.size(), 1U);
  EXPECT_EQ(plan.buffers.front().position, Point(0, 0));
  ASSERT_EQ(plan.buffers.front().loads.size(), loads.size());
  for (unsigned i = 0; i < loads.size(); ++i) {
    EXPECT_FALSE(plan.buffers.front().loads[i].buffer);
    EXPECT_EQ(plan.buffers.front().loads[i].index, i);
  }
  ASSERT_EQ(plan.root.size(), 1U);
  EXPECT_TRUE(plan.root.front().buffer);
  EXPECT_EQ(plan.root.front().index, 0U);
  const auto no_growth = plan_buffer_choices({0, 0}, loads, {10, 10}, {1000, 1000}, {repeater}, source, .01, .001, {0, 0});
  EXPECT_TRUE(no_growth.buffers.empty());
}
TEST(SteinerRepair, SelectsAnAffordableAlternativeInsteadOfRejectingTheFastestTree) {
  const Buffer_drive small{.1, 8, 1000, 4, .1, 1, 1};
  const Buffer_drive large{.2, 100, 1000, 32, 100, 1, 3};
  const Buffer_drive source{.1, .5, 1000, 1, 1, 1, 1};
  const std::vector<Point> loads(20, {0, 0});
  const std::vector<double> caps(20, 1), required(20, 1000);
  const auto fastest = plan_buffer_choices({0, 0}, loads, caps, required, {small, large}, source, 0, 0);
  ASSERT_GT(fastest.buffers.size(), 1U);
  for (const auto limit : {
           Buffer_limits{  1, INFINITY},
           Buffer_limits{100,        3}
  }) {
    const auto affordable = plan_buffer_choices({0, 0}, loads, caps, required, {small, large}, source, 0, 0, limit);
    ASSERT_EQ(affordable.buffers.size(), 1U);
    EXPECT_EQ(affordable.buffers.front().drive, 1U);
    EXPECT_EQ(affordable.buffers.front().loads.size(), loads.size());
    ASSERT_EQ(affordable.root.size(), 1U);
    EXPECT_TRUE(affordable.root.front().buffer);
  }
  EXPECT_THROW(plan_buffer_choices({0, 0}, loads, caps, required, {small, large}, source, 0, 0, {0, 0}), std::runtime_error);
}
TEST(SteinerRepair, DuplicateDrivesAreOneAlternativeAndLowEffortStillFindsTheLegalPlan) {
  const Buffer_drive small{.1, 8, 1000, 4, .1, 1, 1};
  const Buffer_drive large{.2, 100, 1000, 32, 100, 1, 3};
  const Buffer_drive source{.1, .5, 1000, 1, 1, 1, 1};
  const std::vector<Point> loads(20, {0, 0});
  const std::vector<double> caps(20, 1), required(20, 1000);
  // A library that repeats a cell offers the same alternatives: the plan is the one of the library without the copy.
  const auto once = plan_buffer_choices({0, 0}, loads, caps, required, {small, large}, source, 0, 0);
  const auto copied = plan_buffer_choices({0, 0}, loads, caps, required, {small, large, large, small}, source, 0, 0);
  ASSERT_EQ(once.buffers.size(), copied.buffers.size());
  for (size_t i = 0; i < once.buffers.size(); ++i) {
    EXPECT_EQ(once.buffers[i].drive, copied.buffers[i].drive);
    EXPECT_EQ(once.buffers[i].position, copied.buffers[i].position);
  }
  // Fewer alternatives, spread over the library (never fewer than the minimum), still reach a legal tree here: the net
  // breaks the source's fanout limit, so some buffering is required, and the least effort tries the extremes of the library.
  const auto least = plan_buffer_choices({0, 0}, loads, caps, required, {small, large}, source, 0, 0, {}, 0.01, 1);
  EXPECT_FALSE(least.buffers.empty());
  EXPECT_EQ(least.root.empty(), false);
}
TEST(SteinerRepair, SpatialClustersIsolateDistantSinkCapacitance) {
  const Buffer_drive buffer{.1, 16.1, 1000000, 16, 1, 10, 1};
  const Buffer_drive source{.1, .5, 1000000, 1, 0, 10, 1};
  std::vector<Point> loads(16, {-100, 0});
  loads.insert(loads.end(), 16, {100, 0});
  const auto plan = plan_buffer_choices({0, 0}, loads, std::vector<double>(32, 1), std::vector<double>(32, 100), {buffer}, source, 1, 0);
  // Each remote group gets a local buffer, so its long upstream wire drives
  // one small buffer input instead of sixteen sink capacitances. A third
  // buffer at the source satisfies the original driver's fanout-one limit.
  ASSERT_EQ(plan.buffers.size(), 3U);
  std::vector<unsigned> seen(loads.size());
  size_t leaf_groups = 0;
  for (const auto& branch : plan.buffers) {
    if (branch.loads.front().buffer) {
      EXPECT_EQ(branch.position, Point(0, 0));
      EXPECT_EQ(branch.loads.size(), 2U);
      continue;
    }
    ++leaf_groups;
    EXPECT_EQ(branch.loads.size(), 16U);
    for (const auto& load : branch.loads) {
      ASSERT_FALSE(load.buffer);
      ASSERT_LT(load.index, loads.size());
      EXPECT_EQ(branch.position, loads[load.index]);
      ++seen[load.index];
    }
  }
  EXPECT_EQ(leaf_groups, 2U);
  for (const auto count : seen) {
    EXPECT_EQ(count, 1U);
  }
  ASSERT_EQ(plan.root.size(), 1U);
  EXPECT_TRUE(plan.root.front().buffer);
  EXPECT_EQ(plan.root.front().index, 2U);
}
TEST(SteinerRepair, LinearFanoutUsesShallowSpatialBackbone) {
  const Buffer_drive buffer{.1, 4.1, 1000000, 4, 20, 10, 1};
  const Buffer_drive source{.1, .5, 1000000, 1, 0, 10, 1};
  std::vector<Point> loads;
  for (unsigned cluster = 0; cluster < 32; ++cluster) {
    loads.insert(loads.end(), 4, Point{100.0 * cluster, 0});
  }
  const std::vector<double> caps(loads.size(), 1), required(loads.size(), 1000);
  const auto plan = plan_buffer_choices({0, 0}, loads, caps, required, {buffer}, source, .001, 0);
  ASSERT_EQ(plan.root.size(), 1U);
  std::vector<unsigned> visits(loads.size());
  const auto walk = [&](auto&& self, const std::vector<Buffer_tree::Load>& children, size_t level, size_t parent) -> void {
    EXPECT_LE(children.size(), buffer.max_fanout);
    for (const auto child : children) {
      if (child.buffer) {
        ASSERT_LT(child.index, parent);
        self(self, plan.buffers[child.index].loads, level + 1, child.index);
      } else {
        EXPECT_LE(level, 4U);
        ++visits.at(child.index);
      }
    }
  };
  walk(walk, plan.root, 0, plan.buffers.size());
  EXPECT_EQ(visits, std::vector<unsigned>(loads.size(), 1));
}
TEST(SteinerRepair, SpatialClustersDoNotDuplicateTheNetBoundingBox) {
  const Buffer_drive buffer{.1, 8.1, 1000000, 8, 1, 10, 1};
  const Buffer_drive source{.1, .5, 1000000, 1, 0, 10, 1};
  std::vector<Point> loads;
  for (const auto& xy : {
           Point{-100, -100},
           Point{-100,  100},
           Point{ 100, -100},
           Point{ 100,  100}
  }) {
    loads.insert(loads.end(), 8, xy);
  }
  const auto plan = plan_buffer_choices({0, 0}, loads, std::vector<double>(32, 1), std::vector<double>(32, 100), {buffer}, source, 1, 0);
  const auto hpwl = [&](Point origin, const std::vector<Buffer_tree::Load>& children) {
    auto low = origin, high = origin;
    for (const auto& child : children) {
      const auto xy = child.buffer ? plan.buffers.at(child.index).position : loads.at(child.index);
      low.first = std::min(low.first, xy.first);
      low.second = std::min(low.second, xy.second);
      high.first = std::max(high.first, xy.first);
      high.second = std::max(high.second, xy.second);
    }
    return high.first - low.first + high.second - low.second;
  };
  double wire = hpwl({0, 0}, plan.root);
  for (const auto& branch : plan.buffers) {
    wire += hpwl(branch.position, branch.loads);
  }
  EXPECT_DOUBLE_EQ(wire, 400);
}
TEST(SteinerRepair, FasterClusterCannotAddAnOverlappingSourceWire) {
  const Buffer_drive buffer{.1, 100, 1000000, 32, 1, 1, 1};
  const Buffer_drive source{.1, .5, 1000000, 1, 0, 1000, 1};
  const Point root{-50, 0};
  std::vector<Point> loads(16, {-100, 0});
  loads.insert(loads.end(), 16, {100, 0});
  const auto plan = plan_buffer_choices(root, loads, std::vector<double>(32, 1), std::vector<double>(32, 100), {buffer}, source, .01, 0);
  // Moving the repeater to the center reduces its longest sink path, but
  // adds a 50-unit source wire over the unchanged 200-unit leaf-net box.
  // The faster spatial alternative must preserve the reference wire budget.
  ASSERT_EQ(plan.buffers.size(), 1U);
  EXPECT_EQ(plan.buffers.front().position, root);
  EXPECT_EQ(plan.buffers.front().loads.size(), loads.size());
}
// A long net with many loads is judged by the delay of its shared trunk, which carries the capacitance of
// everything behind it. Judged as a star of independent wires (each load alone behind its own wire) the
// unbuffered net looked nearly free and was left as one 271-load net on eyeriss (44 ns of wire delay).
TEST(SteinerRepair, ALongNetWithManyLoadsIsSplitNotLeftAsOneNet) {
  const Buffer_drive repeater{.5, 400, 1000000, 16, 8, 120, 1};
  const Buffer_drive source{.5, 4000, 1000000, 1000, 8, 40, 1};  // a strong cell: no electrical limit is hit
  std::vector<Point> loads;
  for (int i = 0; i < 200; ++i) {
    loads.push_back({1000 * (i % 100), 10 * (i / 100)});  // 100 columns along 100000 units, two rows
  }
  const auto plan = plan_buffer_choices({0, 0}, loads, std::vector<double>(loads.size(), 1), std::vector<double>(loads.size(), 5000), {repeater}, source,
                                        .05,     // ohm per unit
                                        .0002);  // fF per unit
  ASSERT_FALSE(plan.buffers.empty()) << "the whole net left on one driver: shared-trunk delay was not counted";
  size_t widest = plan.root.size();
  for (const auto& branch : plan.buffers) {
    widest = std::max(widest, branch.loads.size());
  }
  EXPECT_LE(widest, 16U);  // no driver of the tree keeps the 200 loads
}

TEST_F(Buffer_repair, FloorplanSizesAllStressedDriversIncludingEqualAreaDrives) {
  std::filesystem::create_directories(options.output_dir);
  const std::string from = "sky130_fd_sc_hd__buf_1", to = "sky130_fd_sc_hd__buf_2", overloaded = "sky130_fd_sc_hd__buf_4";
  options.liberty = options.output_dir + "/drives.lib";
  std::ofstream lib(options.liberty);
  lib << "library(test) { time_unit : \"1ps\"; capacitive_load_unit(1,ff);\n";
  for (const auto& name : {from, to, overloaded}) {
    lib << "cell(" << name << ") { area: 1; cell_footprint: buf; pin(A) {direction: input; capacitance: " << (name == overloaded ? 10 : .1) << ";} "
        << "pin(X) {direction: output; function: \"A\"; max_capacitance: 100; timing() { related_pin: \"A\"; "
        << "cell_rise(t) { index_1(\"1\"); index_2(\"1,21\"); values(\"1,"
        << (name == from ? 21
            : name == to ? 3
                         : 1)
        << "\"); } } } }\n";
  }
  lib << "}\n";
  lib.close();
  std::ifstream lef_input(options.lefs.back());
  std::string lef{std::istreambuf_iterator<char>(lef_input), {}};
  const auto begin = lef.find("MACRO " + from), end = lef.find("END " + from, begin) + 4 + from.size();
  options.lefs.push_back(options.output_dir + "/drives.lef");
  std::ofstream added_lef(options.lefs.back());
  added_lef << "VERSION 5.8 ;\n";
  for (const auto& name : {to, overloaded}) {
    auto macro = lef.substr(begin, end - begin);
    for (auto pos = macro.find(from); pos != std::string::npos; pos = macro.find(from, pos + name.size())) {
      macro.replace(pos, from.size(), name);
    }
    added_lef << macro << "\n";
  }
  added_lef << "END LIBRARY\n";
  added_lef.close();
  for (unsigned i = 0; i < 32; ++i) {
    const auto name = "b" + std::to_string(i);
    auto out = gate(from, name, graph->get_input_pin("a"));
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(out);
  }
  auto state = place(*graph, flat, options);
  for (auto& net : state.parasitics->nets) {
    for (auto& edge : net.edges) {
      edge.resistance_ohm = 10000;
    }
  }
  Timing_feedback before;
  before.delay = 20;
  before.area = 32;
  for (unsigned i = 0; i < 32; ++i) {
    auto& pin = before.pin("b" + std::to_string(i) + ":X");
    pin.load_ff = 20;
    pin.slack = -1;
  }
  {
    auto at_gr = state;
    auto grid = std::make_shared<gcell::Hints>();
    grid->rows = grid->cols = 1;
    grid->tile_w = grid->tile_h = 1000000;
    at_gr.stable_global_route = true;
    at_gr.buffer_plan = grid;
    auto timing = before;
    timing.wns = -1;
    std::vector<unsigned> batch_sizes;
    const auto rejected = resize_at_global_route(at_gr, options, timing, [&](const Result& trial) {
      batch_sizes.push_back(std::ranges::count(trial.floorplan.components, to, &physical::Component::macro));
      return timing;  // Neither the full batch nor the retry improves timing or area.
    });
    EXPECT_EQ(batch_sizes, (std::vector<unsigned>{32, 4}));
    EXPECT_EQ(rejected.batches, 2U);
    EXPECT_EQ(rejected.proposed, 36U);
    EXPECT_EQ(rejected.accepted, 0U);
    EXPECT_EQ(std::ranges::count(at_gr.floorplan.components, from, &physical::Component::macro), 32);
  }
  unsigned evaluations = 0;
  const auto result = resize_floorplan(
      state, options, before,
      [&](const Result& trial) {
        ++evaluations;
        for (const auto& cell : trial.floorplan.components) {
          EXPECT_EQ(cell.macro, to);
        }
        auto after = before;
        after.delay = 5;
        return after;
      },
      [](Result&) {});
  EXPECT_EQ(result.proposed, 32);
  EXPECT_EQ(result.accepted, 32);
  EXPECT_EQ(evaluations, 1);
  // A global batch containing b0 must roll back, while disjoint useful edits
  // survive bisection. This catches both the old two-driver starvation and
  // accidental publication of partially accepted graph/geometry changes.
  hhds::GraphLibrary owner;
  auto legal = place(*graph, owner, options);
  for (auto& net : legal.parasitics->nets) {
    for (auto& edge : net.edges) {
      edge.resistance_ohm = 10000;
    }
  }
  const auto evaluate = [&](const Result& trial) {
    auto feedback = before;
    unsigned weak = 0, present = 0;
    bool bad = false;
    for (const auto& cell : trial.floorplan.components) {
      ++present;
      weak += cell.macro == from;
      bad |= cell.name == "b0" && cell.macro == to;
    }
    feedback.delay = present != 32 ? 40 : bad ? 30 : weak == 32 ? 20 : 5;
    feedback.violations = weak;
    feedback.electrical_excess = weak;
    return feedback;
  };
  const auto repaired = repair_buffers(std::move(legal), options, evaluate, Repair_scope::sizing);
  rapidjson::Document trace;
  trace.Parse(repaired.report.c_str());
  unsigned visited_batches = 0;
  bool covered_disjoint_subset = false;
  for (const auto& trial : trace["trials"].GetArray()) {
    if (std::string_view(trial["action"].GetString()) != "sizing_sweep") {
      continue;
    }
    if (++visited_batches > 3) {
      break;
    }
    covered_disjoint_subset |= trial["accepted"].GetBool();
  }
  EXPECT_TRUE(covered_disjoint_subset);  // one bad subset cannot starve the rest
  unsigned stronger = 0;
  for (const auto& cell : repaired.placed.floorplan.components) {
    stronger += cell.macro == to;
    if (cell.name == "b0") {
      EXPECT_EQ(cell.macro, from);
    }
  }
  EXPECT_EQ(stronger, 31);
  equivalent(repaired.placed, 0);
  // Scattered bad changes defeat a bounded binary subdivision. Pin feedback
  // must keep the independent useful changes in one retry, without weakening
  // the electrical acceptance gate. Reuse the already measured initial state.
  hhds::GraphLibrary guided_owner;
  auto guided = place(*graph, guided_owner, options);
  for (auto& net : guided.parasitics->nets) {
    for (auto& edge : net.edges) {
      edge.resistance_ohm = 10000;
    }
  }
  auto guided_before = before;
  guided_before.electrical_pin_feedback = true;
  guided_before.wns = -1;
  guided_before.tns = -32;
  unsigned guided_calls = 0;
  const auto guided_evaluate = [&](const Result& trial) {
    ++guided_calls;
    auto feedback = guided_before;
    feedback.delay = 5;
    for (const auto& cell : trial.floorplan.components) {
      const auto i = std::stoul(cell.name.substr(1));
      if (cell.macro == to && i % 4 == 0) {
        auto& pin = feedback.pin(cell.name + ":X");
        if (i % 8 == 0) {
          pin.violations = 1;
          pin.electrical_excess = .5;
          ++feedback.violations;
          feedback.electrical_excess += .5;
        } else {
          pin.slack = -2;
          feedback.wns = -2;
          *feedback.tns -= 1;
        }
      }
    }
    return feedback;
  };
  const auto pruned = repair_buffers(std::move(guided), options, guided_evaluate, Repair_scope::sizing, guided_before);
  EXPECT_EQ(guided_calls, 2);
  ASSERT_TRUE(pruned.timing);
  EXPECT_EQ(pruned.timing->violations, 0);
  EXPECT_EQ(pruned.timing->delay, 5);
  EXPECT_EQ(pruned.timing->wns, guided_before.wns);
  EXPECT_EQ(pruned.timing->tns, guided_before.tns);
  unsigned useful = 0;
  for (const auto& cell : pruned.placed.floorplan.components) {
    useful += cell.macro == to;
    if (std::stoul(cell.name.substr(1)) % 4 == 0) {
      EXPECT_EQ(cell.macro, from);
    }
  }
  EXPECT_EQ(useful, 24);
  equivalent(pruned.placed, 0);
  for (auto node : graph->body().nodes()) {
    if (node.get_subnode_io()) {
      EXPECT_EQ(node.get_subnode_io()->get_name(), from);
    }
  }
}
TEST_F(Buffer_repair, RepairReusesDetailedFeedbackButNeverApproximateRankings) {
  auto output = gate("sky130_fd_sc_hd__inv_1", "invert", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(output);
  for (bool ranking : {false, true}) {
    hhds::GraphLibrary owner;
    auto placed = place(*graph, owner, options);
    auto prior = timing(placed);
    prior.ranking_only = ranking;
    unsigned evaluations = 0;
    auto result = repair_buffers(
        std::move(placed), options,
        [&](const Result& state) {
          ++evaluations;
          return timing(state);
        },
        Repair_scope::all, std::move(prior), [] { return false; });
    // Optional-trial exhaustion never makes approximate feedback a valid
    // detailed baseline. No edit or trial is needed to expose this error.
    EXPECT_EQ(evaluations, ranking ? 1U : 0U);
    ASSERT_TRUE(result.timing);
    EXPECT_FALSE(result.timing->ranking_only);
    EXPECT_TRUE(result.libraries.empty());
  }
}
TEST_F(Buffer_repair, SharedTimingBudgetStopsTrialsAcrossOptimizationPhases) {
  auto p = graph->get_input_pin("a");
  for (unsigned i = 0; i < 3; ++i) {
    p = gate("sky130_fd_sc_hd__buf_1", "b" + std::to_string(i), p);
  }
  p = gate("sky130_fd_sc_hd__inv_1", "invert", p);
  graph->get_output_pin("y").connect_driver(p);
  auto initial = place(*graph, flat, options);
  const auto before = timing(initial);
  unsigned calls = 0;
  const Evaluate evaluate = [&](const Result& candidate) {
    ++calls;
    return timing(candidate);
  };
  const Trial_admission admit_trial = [&] { return calls < 1; };
  auto first = repair_buffers(std::move(initial), options, evaluate, Repair_scope::recovery, before, admit_trial);
  EXPECT_EQ(calls, 1U);
  EXPECT_LT(first.timing->area, before.area);
  equivalent(first.placed);
  rapidjson::Document report;
  report.Parse(first.report.c_str());
  EXPECT_EQ(report["attempts"].GetUint(), 1U);
  EXPECT_TRUE(report["timing_budget_exhausted"].GetBool());
  const auto identity = synth::mapped_identity(*first.placed.graph);
  auto second = repair_buffers(std::move(first.placed), options, evaluate, Repair_scope::recovery, first.timing, admit_trial);
  EXPECT_EQ(calls, 1U);
  EXPECT_EQ(synth::mapped_identity(*second.placed.graph), identity);
  report.Parse(second.report.c_str());
  EXPECT_EQ(report["attempts"].GetUint(), 0U);
  // A phase boundary must not reset admission or repeat baseline STA. Negative
  // setup forces the warm-placement loop to consult the budget as well.
  second.timing->wns = -1;
  auto warm = timing_place(std::move(second.placed), options, evaluate, 2, second.timing, admit_trial);
  EXPECT_EQ(calls, 1U);
  EXPECT_EQ(synth::mapped_identity(*warm.placed.graph), identity);
  report.Parse(warm.report.c_str());
  EXPECT_TRUE(report["rounds"].Empty());
  EXPECT_TRUE(report["timing_budget_exhausted"].GetBool());
}
TEST_F(Buffer_repair, ExplicitRecoveryReducesBufferChainAndPreservesFunction) {
  auto p = graph->get_input_pin("a");
  for (unsigned i = 0; i < 3; ++i) {
    p = gate("sky130_fd_sc_hd__buf_1", "b" + std::to_string(i), p);
  }
  p = gate("sky130_fd_sc_hd__inv_1", "invert", p);
  graph->get_output_pin("y").connect_driver(p);
  auto placed = place(*graph, flat, options);
  const auto before = timing(placed);
  const auto repaired = repair_buffers(std::move(placed), options, [&](const Result& r) { return timing(r); }, Repair_scope::recovery);
  const auto after = timing(repaired.placed);
  EXPECT_LT(after.delay, before.delay);
  EXPECT_LT(after.area, before.area);
  EXPECT_GE(after.wns.value(), before.wns.value() - 1e-6);
  EXPECT_LT(count(repaired.placed, "b"), 3U);
  equivalent(repaired.placed);
  // The caller's source netlist is unchanged.
  unsigned original = 0;
  for (auto n : graph->body().nodes()) {
    if (n.get_subnode_io()) {
      ++original;
    }
  }
  EXPECT_EQ(original, 4);
}
TEST_F(Buffer_repair, ConstantTopOutputBitsUsePhysicalTieSourcesForTiming) {
  auto p = gate("sky130_fd_sc_hd__inv_1", "logic", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(p);
  graph->get_io()->add_output("bus", 1);
  graph->get_io()->set_bits("bus", 3);
  auto concat = gu::create_typed_node(*graph, Ntype_op::Concat);
  const auto one = gu::create_const(*graph, *Dlop::create_integer(1));
  const auto zero = gu::create_const(*graph, *Dlop::create_integer(0));
  concat.create_sink_pin(0).connect_driver(graph->get_input_pin("a"));
  concat.create_sink_pin(1).connect_driver(one);
  concat.create_sink_pin(2).connect_driver(one);
  concat.create_sink_pin(3).connect_driver(one);
  concat.create_sink_pin(4).connect_driver(zero);
  concat.create_sink_pin(5).connect_driver(one);
  auto out = concat.create_driver_pin(0);
  gu::set_bits(out, 3);
  gu::set_unsign(out);
  graph->get_output_pin("bus").connect_driver(out);
  options.timing_seed = true;
  const auto initial = place(*graph, flat, options);
  const auto before = timing(initial);  // rejects a physical/STA endpoint mismatch
  EXPECT_TRUE(std::isfinite(before.delay));
  hhds::GraphLibrary warm;
  const auto again = place(*initial.graph, warm, options);
  const auto after = timing(again);
  EXPECT_FLOAT_EQ(before.delay, after.delay);
  EXPECT_EQ(initial.floorplan.components.size(), again.floorplan.components.size());
  EXPECT_EQ(count(initial, "__place_tie"), 2U);
}
TEST_F(Buffer_repair, PostSynthesisWeightsSeedFirstPlacementThenUsePlacedRc) {
  auto p = gate("sky130_fd_sc_hd__buf_1", "buffer", graph->get_input_pin("a"));
  p = gate("sky130_fd_sc_hd__inv_1", "invert", p);
  graph->get_output_pin("y").connect_driver(p);
  auto seed_options = options;
  seed_options.timing_seed = true;
  seed_options.output_dir += "/post_synth";
  hhds::GraphLibrary placed_library;
  auto seed_library = std::make_unique<hhds::GraphLibrary>();
  auto cleanup_library = std::make_unique<hhds::GraphLibrary>();
  auto cleaned = remove_synthesis_buffers(*graph, *cleanup_library, options);
  auto seed = place(*cleaned.graph, *seed_library, seed_options);
  cleaned.graph.reset();
  cleanup_library.reset();  // The seed must own all declarations/provenance it needs.
  EXPECT_FALSE(std::filesystem::exists(seed_options.output_dir + "/out.def"));
  EXPECT_FALSE(seed.graph->get_input_node().attr(attrs::placement_rc).has());
  ASSERT_FALSE(seed.parasitics->nets.empty());
  for (const auto& net : seed.parasitics->nets) {
    EXPECT_GT(net.wire_length_um, 0);
    EXPECT_GT(std::accumulate(net.nodes.begin(), net.nodes.end(), 0.0, [](double sum, const auto& node) { return sum + node.capacitance_ff; }), 0);
  }
  options.net_weights = timing_weights(*seed.parasitics, timing(seed));
  ASSERT_FALSE(options.net_weights.empty());
  std::weak_ptr<hhds::Graph> seed_graph = seed.graph;
  unsigned releases = 0;
  auto initial = place(*seed.graph, placed_library, options, [&] {
    ++releases;
    seed.graph.reset();
    seed_library.reset();
    EXPECT_TRUE(seed_graph.expired());
  });
  EXPECT_EQ(releases, 1U);
  EXPECT_TRUE(initial.graph->get_input_node().attr(attrs::placement_rc).has());
  EXPECT_EQ(initial.net_weights, options.net_weights);
  double wire_cap = 0;
  for (const auto& net : initial.parasitics->nets) {
    for (const auto& node : net.nodes) {
      wire_cap += node.capacitance_ff;
    }
  }
  EXPECT_GT(wire_cap, 0);
  const auto result = timing_place(std::move(initial), options, [&](const Result& r) { return timing(r); }, 2);
  equivalent(result.placed);
}

TEST_F(Buffer_repair, FloorplanTimingCheckpointsAreScopedAndResizeRunsStaTwice) {
  auto b = gate("sky130_fd_sc_hd__buf_1", "buffer", graph->get_input_pin("a"));
  auto p = gate("sky130_fd_sc_hd__inv_1", "macro", b);
  graph->get_output_pin("y").connect_driver(p);
  for (auto n : graph->body().nodes()) {
    livehd::graph_util::Color_group::set(n, std::string("bank:color:1"));
  }
  // A real Liberty cell with macro LEF geometry avoids a second timing library.
  std::ifstream input(options.lefs[1]);
  std::string lef{std::istreambuf_iterator<char>(input), {}};
  const auto start = lef.find("MACRO sky130_fd_sc_hd__inv_1\n");
  ASSERT_NE(start, std::string::npos);
  const auto klass = lef.find("CLASS CORE", start);
  ASSERT_NE(klass, std::string::npos);
  const auto directory = options.output_dir;
  std::filesystem::create_directories(directory);
  const auto macro_lef = directory + "/macro.lef";
  lef.replace(klass, std::string("CLASS CORE").size(), "CLASS BLOCK");
  std::ofstream(macro_lef) << lef;
  options.lefs[1] = macro_lef;
  // Add an equivalent wider drive variant, absent from the base tiny library.
  const std::string from = "sky130_fd_sc_hd__buf_1", to = "sky130_fd_sc_hd__buf_2";
  std::ifstream base_lib(options.liberty);
  std::string lib{std::istreambuf_iterator<char>(base_lib), {}};
  const auto cell_start = lib.find("cell (\"" + from + "\")");
  ASSERT_NE(cell_start, std::string::npos);
  auto cell_end = lib.find('{', cell_start);
  int depth = 1;
  for (++cell_end; depth && cell_end < lib.size(); ++cell_end) {
    if (lib[cell_end] == '{') {
      ++depth;
    } else if (lib[cell_end] == '}') {
      --depth;
    }
  }
  auto variant = lib.substr(cell_start, cell_end - cell_start);
  variant.replace(variant.find(from), from.size(), to);
  variant = std::regex_replace(variant, std::regex(R"(area\s*:\s*[0-9.]+)"), "area : 7.5072");
  lib.insert(lib.rfind('}'), variant);
  options.liberty = directory + "/sizing.lib";
  std::ofstream(options.liberty) << lib;
  const auto begin = lef.find("MACRO " + from);
  const auto end = lef.find("END " + from, begin) + 4 + from.size();
  auto larger = lef.substr(begin, end - begin);
  for (auto pos = larger.find(from); pos != std::string::npos; pos = larger.find(from, pos + to.size())) {
    larger.replace(pos, from.size(), to);
  }
  larger = std::regex_replace(larger, std::regex(R"(SIZE\s+[0-9.]+)"), "SIZE 2.760");
  options.lefs.push_back(directory + "/sizing.lef");
  std::ofstream(options.lefs.back()) << "VERSION 5.8 ;\n" << larger << "\nEND LIBRARY\n";
  options.fp_place = options.final_cells = options.fp_colors = true;
  options.fp_minimum = 0;
  options.fp_iterations = 120;
  options.iterations = 40;
  options.fp_timing_interval = 50;
  options.utilization = .1;  // The full centroid circle must fit inside the core.
  for (unsigned mode = 0; mode < 3; ++mode) {
    const bool resize = mode != 0, accept = mode == 1;
    unsigned calls = 0;
    options.fp_resize = resize;
    // Conversely, a frozen buffer topology must still permit measured master changes.
    options.runtime_policy = std::make_shared<Mutation_policy>();
    options.runtime_policy->no_buffer_edits = true;
    options.output_dir = directory + (resize ? (accept ? "/resize" : "/reject") : "/weights");
    options.fp_evaluate = [&](const Result& snapshot) {
      ++calls;
      EXPECT_TRUE(snapshot.parasitics->approximate);
      auto score = timing(snapshot);  // real STA validates the snapshot and RC
      if (resize) {
        // Force acceptance independently of this fixture's positive slack.
        bool stronger = false, present = false;
        for (auto n : snapshot.graph->body().nodes()) {
          if (n.get_name() == "buffer") {
            present = true;
            stronger = n.get_subnode_io()->get_name() == "sky130_fd_sc_hd__buf_2";
          }
        }
        score.delay = !present ? 4 : stronger ? (accept ? 1 : 3) : 2;
        score.wns = score.tns = -1;
        score.hold_wns = 0;
        score.violations = 0;
        score.electrical_excess = 0;
        score.for_each_pin([&](const auto& name, const auto&) {
          auto& pin = score.at_pin(name);
          pin.slack = -1;
        });
      }
      return score;
    };
    hhds::GraphLibrary owner;
    const auto placed = place(*graph, owner, options);
    if (resize) {
      EXPECT_GE(calls, 4U);
    } else {
      EXPECT_EQ(calls, 2U);
    }
    ASSERT_FALSE(placed.net_weights.empty());
    equivalent(placed);
    std::ifstream report(options.output_dir + "/macro/fp_place.json");
    const std::string text{std::istreambuf_iterator<char>(report), {}};
    rapidjson::Document doc;
    doc.Parse(text.c_str());
    ASSERT_FALSE(doc.HasParseError());
    EXPECT_EQ(doc["timing_checkpoints"].GetUint(), 2U);
    EXPECT_EQ(doc["timing_sta_calls"].GetUint(), calls);
    EXPECT_EQ(doc["timing_resized_cells"].GetUint(), accept ? 1U : 0U);
    if (resize) {
      const auto sized = std::find_if(placed.floorplan.components.begin(), placed.floorplan.components.end(), [](const auto& c) { return c.name == "buffer"; });
      ASSERT_NE(sized, placed.floorplan.components.end());
      EXPECT_EQ(sized->macro, accept ? "sky130_fd_sc_hd__buf_2" : "sky130_fd_sc_hd__buf_1");
      for (auto n : placed.graph->body().nodes()) {
        if (n.get_name() == "buffer") {
          EXPECT_EQ(n.get_subnode_io()->get_name(), sized->macro);
        }
      }
      EXPECT_EQ(placed.fp_resized_cells, accept ? 1U : 0U);
    }
    // Disabling the interval suppresses both timing and sizing, in FP only.
    options.fp_timing_interval = 0;
    calls = 0;
    hhds::GraphLibrary disabled;
    (void)place(*graph, disabled, options);
    EXPECT_EQ(calls, 0U);
    options.fp_timing_interval = 50;
  }
}
TEST_F(Buffer_repair, FloorplanMovementCoalescesStationaryTimingAndSamplesTheCap) {
  auto b = gate("sky130_fd_sc_hd__buf_1", "buffer", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "macro", b));
  enable_floorplan();
  options.fp_resize = false;
  options.fp_timing_movement = 1e9;  // isolate initial/final calls despite normal GP motion
  unsigned calls = 0;
  options.fp_evaluate = [&](const Result& state) {
    ++calls;
    return timing(state);
  };
  const auto placed = place(*graph, flat, options);
  equivalent(placed);
  std::ifstream trace(options.output_dir + "/macro/fp_timing.jsonl");
  std::string line;
  std::vector<int> iterations;
  std::vector<std::string> reasons;
  while (std::getline(trace, line)) {
    rapidjson::Document d;
    d.Parse(line.c_str());
    ASSERT_FALSE(d.HasParseError());
    iterations.push_back(d["iteration"].GetInt());
    reasons.push_back(d["trigger"].GetString());
  }
  EXPECT_EQ(iterations, std::vector<int>({50, 120}));
  EXPECT_EQ(reasons, std::vector<std::string>({"initial", "final"}));
  EXPECT_EQ(calls, 2U);
}
TEST_F(Buffer_repair, FloorplanAndMacroTimingApplyRankCriticalityCurve) {
  auto b = gate("sky130_fd_sc_hd__buf_1", "buffer", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "macro", b));
  enable_floorplan();
  options.fp_resize = false;
  options.macro_timing_interval = 10;
  options.final_timing_start = 0;  // Short fixture: exercise in-loop timing.
  options.iterations = 60;
  options.timing_smoothing = 1;
  unsigned calls = 0;
  options.fp_evaluate = [&](const Result& snapshot) {
    ++calls;
    auto score = timing(snapshot);  // Validate actual RC/STA in both stages.
    if (calls == 3) {
      // First macro checkpoint inherits the cubic FP objective.
      EXPECT_DOUBLE_EQ(snapshot.net_weights.at("a"), 2);
      EXPECT_DOUBLE_EQ(snapshot.net_weights.at("buffer:X"), 1);
      EXPECT_DOUBLE_EQ(snapshot.net_weights.at("macro:Y"), .5);
    }
    score.for_each_pin([&](const auto& name, const auto&) {
      auto& pin = score.at_pin(name);
      pin.slack = 1000;
    });
    // Simulate criticality changing with the macro placement. The later solve
    // must reweight the opposite end of this path, not keep its FP weights.
    score.at_pin("a").slack = calls <= 2 ? -100 : 0;
    score.at_pin("buffer:X").slack = -50;
    score.at_pin("macro:Y").slack = calls <= 2 ? 0 : -100;
    score.wns = 0;
    return score;
  };
  const auto placed = place(*graph, flat, options);
  EXPECT_GT(calls, 3U);
  EXPECT_DOUBLE_EQ(placed.net_weights.at("a"), .5);
  EXPECT_DOUBLE_EQ(placed.net_weights.at("buffer:X"), 1);
  EXPECT_DOUBLE_EQ(placed.net_weights.at("macro:Y"), 2);
  equivalent(placed);
  for (const auto* stage : {"fp", "macro"}) {
    std::ifstream trace(options.output_dir + "/macro/" + stage + "_timing.jsonl");
    std::string line;
    ASSERT_TRUE(bool(std::getline(trace, line)));
    rapidjson::Document d;
    d.Parse(line.c_str());
    ASSERT_FALSE(d.HasParseError());
    EXPECT_TRUE(d.HasMember("weighted_nets") || d.HasMember("max_applied_weight"));
  }
}
TEST_F(Buffer_repair, FloorplanDensityGateDefersTimingAndRepairUntilTheCap) {
  auto b = gate("sky130_fd_sc_hd__buf_1", "buffer", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "macro", b));
  enable_floorplan();
  options.density = .0001;                        // Deliberately tight for the coarse 8x8 density map.
  options.die = options.core = {0, 0, 500, 500};  // Keep the area/density centroid circle feasible.
  options.fp_timing_after_density = true;
  options.fp_timing_movement = 1e9;
  unsigned calls = 0;
  options.fp_evaluate = [&](const Result& state) {
    ++calls;
    return timing(state);
  };
  const auto placed = place(*graph, flat, options);
  equivalent(placed);
  std::ifstream report(options.output_dir + "/macro/fp_place.json");
  const std::string text{std::istreambuf_iterator<char>(report), {}};
  rapidjson::Document doc;
  doc.Parse(text.c_str());
  ASSERT_FALSE(doc.HasParseError());
  ASSERT_EQ(doc["timing_checkpoints"].GetUint(), 1U);
  EXPECT_GE(calls, 2U);  // The final callback still evaluates the resize sweep.
  EXPECT_EQ(doc["timing_sta_calls"].GetUint(), calls);
  const auto& schedule = doc["timing_density_schedule"];
  ASSERT_EQ(schedule.Size(), 3U);
  EXPECT_FALSE(schedule[0]["invoked"].GetBool());
  EXPECT_FALSE(schedule[1]["invoked"].GetBool());
  EXPECT_TRUE(schedule[2]["forced"].GetBool());
  EXPECT_TRUE(schedule[2]["invoked"].GetBool());
  EXPECT_EQ(schedule[2]["iteration"].GetInt(), 120);
}
TEST_F(Buffer_repair, FloorplanRemovesBuffersAndRollsBackRejectedTopology) {
  auto b = gate("sky130_fd_sc_hd__buf_1", "buffer", graph->get_input_pin("a"));
  b.attr(attrs::preroute_net_exclude).set();
  graph->get_output_pin("y").connect_driver(gate("sky130_fd_sc_hd__inv_1", "macro", b));
  enable_floorplan();
  const auto directory = options.output_dir;
  for (const auto* source_name : {"synthesis", "placement", "memory_first"}) {
    options.fp_color_source = source_name;
    options.fp_pin_adjust = options.fp_color_source != "synthesis";
    // Disabling master changes must leave eligible FP buffer removal working.
    options.runtime_policy = std::make_shared<Mutation_policy>();
    options.runtime_policy->no_sizing = true;
    for (bool accept : {false, true}) {
      options.output_dir = directory + "/" + source_name + (accept ? "/accepted" : "/rejected");
      options.fp_evaluate = [&](const Result& state) {
        auto score = timing(state);  // validates real graph, cell/pin geometry and RC
        const auto buffers = count(state, "buffer");
        score.delay = buffers ? 2 : accept ? 1 : 3;
        score.wns = score.tns = -1;
        score.hold_wns = 0;
        score.violations = 0;
        score.electrical_excess = 0;
        return score;
      };
      hhds::GraphLibrary owner;
      const auto placed = place(*graph, owner, options);
      EXPECT_EQ(count(placed, "buffer"), accept ? 0U : 1U);
      EXPECT_EQ(placed.fp_repair_edits, accept ? 1U : 0U);
      EXPECT_EQ(gu::preroute_net_excluded(placed.graph->get_input_pin("a")), accept);
      EXPECT_FALSE(gu::preroute_net_excluded(graph->get_input_pin("a")));
      equivalent(placed);
      EXPECT_EQ(count(Result{.graph = graph}, "buffer"), 1U);  // source stays read-only
      check_legality(physical::read_lef(options.lefs), placed.floorplan, options.halo_x, options.halo_y);
    }
  }
}
TEST_F(Buffer_repair, FloorplanRebuildsFanoutWithSteinerSeedsAndOwnerColors) {
  auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  root.attr(attrs::preroute_net_exclude).set();
  for (unsigned i = 0; i < 6; ++i) {
    const auto name = i ? "y" + std::to_string(i) : std::string("y");
    if (i) {
      graph->get_io()->add_output(name, i);
      graph->get_io()->set_bits(name, 1);
    }
    graph->get_output_pin(name).connect_driver(gate("sky130_fd_sc_hd__inv_1", "macro" + std::to_string(i), root));
  }
  enable_floorplan();
  const auto directory = options.output_dir;
  for (const auto* source_name : {"synthesis", "placement", "memory_first"}) {
    options.fp_color_source = source_name;
    options.fp_pin_adjust = options.fp_color_source != "synthesis";
    options.output_dir = directory + "/" + source_name;
    unsigned saw_tree = 0;
    options.fp_evaluate = [&](const Result& state) {
      auto score = timing(state);
      const auto inserted = count(state, "__place_rebuffer");
      saw_tree += inserted > 0;
      for (auto n : state.graph->body().nodes()) {
        if (n.get_name().starts_with("__place_rebuffer")) {
          EXPECT_TRUE(n.attr(attrs::place).has());
          for (auto pin : n.out_sorted_pins()) {
            EXPECT_TRUE(gu::preroute_net_excluded(pin));
          }
          EXPECT_TRUE(livehd::graph_util::Color_group::has(n));
          if (livehd::graph_util::Color_group::has(n)) {
            EXPECT_EQ(livehd::graph_util::Color_group::text(n), "bank:color:1");
          }
        }
      }
      score.delay = inserted ? 1 : count(state, "root") ? 2 : 3;
      score.area = inserted ? 0 : 100;
      score.wns = score.tns = -1;
      score.hold_wns = 0;
      score.violations = 0;
      score.electrical_excess = 0;
      return score;
    };
    hhds::GraphLibrary owner;
    const auto placed = place(*graph, owner, options);
    EXPECT_GT(saw_tree, 0U);
    EXPECT_GT(placed.fp_repair_edits, 0U);
    EXPECT_GT(count(placed, "__place_rebuffer"), 0U);
    equivalent(placed);
    check_legality(physical::read_lef(options.lefs), placed.floorplan, options.halo_x, options.halo_y);
    if (options.fp_color_source != "synthesis") {
      std::ifstream f(options.output_dir + "/macro/fp_placement_colors.json");
      const std::string text{std::istreambuf_iterator<char>(f), {}};
      rapidjson::Document report;
      report.Parse(text.c_str());
      ASSERT_FALSE(report.HasParseError());
      EXPECT_TRUE(report["membership_frozen_during_repair"].GetBool());
      ASSERT_EQ(report["colors"].Size(), 1);
      EXPECT_EQ(report["colors"][0]["macros"].GetInt(), 6);
      EXPECT_GT(report["colors"][0]["members"].GetUint64(), 6);
    }
  }
}
TEST_F(Buffer_repair, TimingPlacementSkipsSatisfiedSetupWithoutChangingGeometry) {
  auto output = gate("sky130_fd_sc_hd__inv_1", "invert", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(output);
  auto placed = place(*graph, flat, options);
  const auto identity = placed.parasitics->identity;
  unsigned evaluations = 0;
  auto result = timing_place(
      std::move(placed), options,
      [&](const Result& state) {
        ++evaluations;
        auto feedback = timing(state);
        feedback.wns = 1;
        return feedback;
      },
      3);
  EXPECT_EQ(evaluations, 1U);
  EXPECT_EQ(result.placed.parasitics->identity, identity);
  EXPECT_TRUE(result.libraries.empty());
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  EXPECT_TRUE(report["skipped_setup_met"].GetBool());
  EXPECT_TRUE(report["rounds"].Empty());
}

TEST_F(Buffer_repair, TimingPlacementReusesDetailedStageFeedbackButNotRankings) {
  auto output = gate("sky130_fd_sc_hd__inv_1", "invert", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(output);
  for (bool ranking : {false, true}) {
    hhds::GraphLibrary owner;
    auto placed = place(*graph, owner, options);
    auto prior = timing(placed);
    prior.wns = 1;
    prior.ranking_only = ranking;
    unsigned evaluations = 0;
    auto result = timing_place(
        std::move(placed), options,
        [&](const Result& state) {
          ++evaluations;
          auto feedback = timing(state);
          feedback.wns = 1;
          return feedback;
        },
        3, std::move(prior));
    EXPECT_EQ(evaluations, ranking ? 1U : 0U);
    ASSERT_TRUE(result.timing);
    EXPECT_FALSE(result.timing->ranking_only);
    EXPECT_TRUE(result.libraries.empty());
  }
}

TEST_F(Buffer_repair, TimingPlacementEvaluatesDensityFeasibleShortRefinement) {
  options.bins = 2;
  auto p = gate("sky130_fd_sc_hd__inv_1", "invert", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(p);
  auto initial = place(*graph, flat, options);
  auto before = timing(initial);
  before.delay = 100;
  before.wns = -20;
  before.tns = -20;
  options.iterations = 1;
  options.post_density_factor = 4;
  unsigned evaluations = 0;
  const auto result = timing_place(
      std::move(initial), options,
      [&](const Result& candidate) {
        ++evaluations;
        check_legality(physical::read_lef(options.lefs), candidate.floorplan);
        auto after = before;
        after.wns = -10;
        after.tns = -10;
        return after;
      },
      1, before);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_EQ(report["rounds"].Size(), 1U);
  const auto& round = report["rounds"][0];
  EXPECT_FALSE(round["gp_converged"].GetBool());
  EXPECT_TRUE(round["density_ready_for_timing"].GetBool());
  EXPECT_EQ(evaluations, 1U);
  EXPECT_TRUE(round["accepted"].GetBool());
  ASSERT_TRUE(result.timing);
  EXPECT_EQ(result.timing->wns, -10);
}
TEST_F(Buffer_repair, TimingPlacementUsesSlackWeightsAndRejectsRegressions) {
  options.bins = 2;  // Coarse density keeps this tiny fixture feasible during warm refinement.
  auto p = graph->get_input_pin("a");
  for (unsigned i = 0; i < 3; ++i) {
    p = gate("sky130_fd_sc_hd__buf_1", "b" + std::to_string(i), p);
  }
  p = gate("sky130_fd_sc_hd__inv_1", "invert", p);
  graph->get_output_pin("y").connect_driver(p);
  auto placed = place(*graph, flat, options);
  rapidjson::Document initial_qor;
  initial_qor.Parse(placed.qor.c_str());
  const auto before = timing(placed);
  ASSERT_TRUE(before.has_pins());
  options.iterations = 200;  // Give each warm candidate time to reach the timing guard.
  const auto result = timing_place(
      std::move(placed), options,
      [&](const Result& r) {
        auto feedback = timing(r);
        feedback.wns = -1;  // Exercise refinement for an unmet setup objective.
        return feedback;
      },
      2);
  const auto after = timing(result.placed);
  EXPECT_LE(after.delay, before.delay + 1e-6);
  EXPECT_GE(after.wns.value(), before.wns.value() - 1e-6);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  rapidjson::Document final_qor;
  final_qor.Parse(result.placed.qor.c_str());
  EXPECT_EQ(final_qor["gp_iterations"].GetInt(), initial_qor["gp_iterations"].GetInt());
  EXPECT_EQ(final_qor["gp_converged"].GetBool(), initial_qor["gp_converged"].GetBool());
  unsigned total_iterations = initial_qor["gp_iterations"].GetUint();
  ASSERT_EQ(report["rounds"].Size(), 2);
  for (const auto& round : report["rounds"].GetArray()) {
    total_iterations += round["gp_iterations"].GetUint();
    EXPECT_GT(round["weighted_nets"].GetUint64(), 0);
    for (const auto& entry : round["weights"].GetObject()) {
      EXPECT_GE(entry.value.GetDouble(), options.timing_min_weight);
      EXPECT_LE(entry.value.GetDouble(), options.timing_max_weight);
    }
  }
  EXPECT_EQ(final_qor["gp_total_iterations"].GetUint(), total_iterations);
  equivalent(result.placed);
}
TEST_F(Buffer_repair, TimingPlacementRejectsUnconvergedGeometryBeforeDetailedTiming) {
  auto output = gate("sky130_fd_sc_hd__inv_1", "invert", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(output);
  auto placed = place(*graph, flat, options);
  const auto identity = placed.parasitics->identity;
  options.iterations = options.min_iterations = 1;
  unsigned evaluations = 0;
  const auto result = timing_place(
      std::move(placed), options,
      [&](const Result& state) {
        ++evaluations;
        auto feedback = timing(state);
        feedback.wns = -1;
        return feedback;
      },
      2);
  EXPECT_EQ(evaluations, 1U);
  EXPECT_EQ(result.placed.parasitics->identity, identity);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_EQ(report["rounds"].Size(), 1U);
  for (const auto& round : report["rounds"].GetArray()) {
    EXPECT_FALSE(round["gp_converged"].GetBool());
    EXPECT_FALSE(round["timing_evaluated"].GetBool());
    EXPECT_FALSE(round["accepted"].GetBool());
    EXPECT_TRUE(round["stopped_unconverged"].GetBool());
  }
}
TEST_F(Buffer_repair, PreparsedTimingRolesRetainDynamicControlSeeds) {
  Result state;
  state.floorplan.nets = {
      {"control", {{"PIN", "a"}, {"PIN", "x"}}, {}, "SIGNAL"},
      {   "data", {{"PIN", "d"}, {"PIN", "y"}}, {}, "SIGNAL"}
  };
  state.parasitics = std::make_shared<physical::Parasitics>();
  Timing_feedback feedback;
  for (const auto* driver : {"a", "d"}) {
    physical::Rc_net net;
    net.driver = driver;
    net.nodes.push_back({});
    net.nodes.back().pin = driver;
    state.parasitics->nets.push_back(net);
    feedback.pin(driver).slack = std::string_view(driver) == "a" ? -100 : -10;
  }
  options.timing_smoothing = .5;
  const auto roles = prects_library(options.liberty, options.control_ports);
  auto reused = state;
  for (const auto* control : {"a", "d"}) {
    state.prects.ports = reused.prects.ports = {control};
    refresh_timing_weights(state, options, feedback);
    refresh_timing_weights(reused, options, feedback, roles);
    EXPECT_EQ(state.net_weights, reused.net_weights);
    EXPECT_DOUBLE_EQ(reused.net_weights.at(control), 1);
  }
  EXPECT_TRUE(roles.ports.empty());
}

TEST_F(Buffer_repair, TimingControlMaskMatchesFilteredFeedbackAcrossRepresentations) {
  Result state;
  state.parasitics = std::make_shared<physical::Parasitics>();
  Timing_feedback feedback;
  for (unsigned i = 0; i < 20; ++i) {
    const auto driver = "d" + std::to_string(i), sink = "u" + std::to_string(i);
    state.floorplan.nets.push_back({
        driver, {{"PIN", driver}, {sink, "A"}},
         {},
         "SIGNAL"
    });
    state.parasitics->nets.push_back({
        driver, {{driver, 0}, {sink + (i % 2 ? "/A" : ":A"), 0}},
         {}
    });
    feedback.pin(driver).slack = i - 30.;
    for (const auto& label : {sink + ":A", sink + "/A"}) {
      feedback.pin(label).slack = i - 40.;
      feedback.pin(label).clock = i == 1;
    }
    state.net_weights[driver] = 3;
  }
  // Missing slack and an untimed clock must not become critical data nets.
  feedback.pin("d18").slack.reset();
  feedback.pin("u18:A").slack.reset();
  feedback.pin("u18/A").slack.reset();
  feedback.pin("u19/A").slack.reset();
  feedback.pin("u19/A").clock = true;
  feedback.path = {"d0", "u0:A", "d4"};
  Prects_library roles;
  roles.reset_ports = {"d0"};
  roles.pins = {"u3/A"};
  state.prects.ports = {"d2"};
  auto effective_roles = roles;
  effective_roles.ports = state.prects.ports;
  const auto& tech = options.technology().lef;
  for (bool ranking_only : {false, true}) {
    feedback.ranking_only = ranking_only;
    for (unsigned representation = 0; representation < 3; ++representation) {
      auto input = feedback;
      if (representation) {
        auto layout = std::make_shared<Timing_feedback::Ranking::Layout>();
        auto& ranking = input.make_ranking();
        ranking.layout = layout;
        ranking.parasitics = state.parasitics;
        feedback.for_each_pin([&](const auto& label, const auto& pin) {
          layout->labels.push_back(label);
          ranking.values.push_back({pin.slack.value_or(std::numeric_limits<double>::infinity()), pin.clock});
        });
        for (const auto& net : state.parasitics->nets) {
          layout->net_offsets.push_back(layout->net_pins.size());
          for (const auto& node : net.nodes) {
            layout->net_pins.push_back(layout->find(node.pin));
          }
        }
        layout->net_offsets.push_back(layout->net_pins.size());
      }
      auto actual = state;
      if (representation == 2) {
        actual.parasitics = std::make_shared<physical::Parasitics>(*state.parasitics);
        std::reverse(actual.parasitics->nets.begin(), actual.parasitics->nets.end());
      }
      const auto original = input;
      const auto controls = prects_networks(tech, actual.floorplan, effective_roles, input);
      ASSERT_TRUE(controls.pins.contains("u3/A"));
      ASSERT_TRUE(controls.pins.contains("u3:A"));
      for (double steep : {1.5, 2., 4.}) {
        options.timing_max_weight = steep;
        options.timing_smoothing = .25;
        const auto target = timing_weights(*actual.parasitics, prects_data_timing(input, controls), .5, steep);
        actual.net_weights = state.net_weights;
        refresh_timing_weights(actual, options, input, roles);
        for (const auto& [driver, weight] : actual.net_weights) {
          const auto found = target.find(driver);
          const double expected = found == target.end() ? 1 : .75 * 3 + .25 * found->second;
          EXPECT_DOUBLE_EQ(weight, expected) << driver << " representation=" << representation;
        }
      }
      EXPECT_EQ(input.path, original.path);
      ASSERT_EQ(input.pin_count(), original.pin_count());
      input.for_each_pin([&](const auto& label, const auto& pin) {
        EXPECT_EQ(pin.slack, original.at_pin(label).slack);
        EXPECT_EQ(pin.clock, original.at_pin(label).clock);
      });
      if (input.ranking()) {
        ASSERT_EQ(input.ranking()->values.size(), original.ranking()->values.size());
        for (size_t i = 0; i < input.ranking()->values.size(); ++i) {
          EXPECT_EQ(input.ranking()->values[i].slack, original.ranking()->values[i].slack);
          EXPECT_EQ(input.ranking()->values[i].clock, original.ranking()->values[i].clock);
        }
      }
    }
  }
}

TEST_F(Buffer_repair, FinalRecoveryCollapsesLegalCellBufferChainsAndRepeatsSafely) {
  auto p = gate("sky130_fd_sc_hd__inv_1", "driver", graph->get_input_pin("a"));
  p = gate("sky130_fd_sc_hd__buf_1", "b0", p);
  p = gate("sky130_fd_sc_hd__buf_1", "b1", p);
  p = gate("sky130_fd_sc_hd__inv_1", "sink", p);
  graph->get_output_pin("y").connect_driver(p);
  auto placed = place(*graph, flat, options);
  rapidjson::Document seeded_qor;
  seeded_qor.Parse(placed.qor.c_str());
  rapidjson::Value alignment(rapidjson::kObjectType);
  alignment.AddMember("retained", 2, seeded_qor.GetAllocator());
  seeded_qor.AddMember("satlegalize", alignment, seeded_qor.GetAllocator());
  rapidjson::StringBuffer seeded_json;
  rapidjson::Writer<rapidjson::StringBuffer> seeded_writer(seeded_json);
  seeded_qor.Accept(seeded_writer);
  placed.qor = seeded_json.GetString();
  const auto original = timing(placed);
  auto recovered = repair_buffers(std::move(placed), options, [&](const Result& r) { return timing(r); }, Repair_scope::recovery);
  EXPECT_EQ(count(recovered.placed, "b"), 0);
  EXPECT_LT(recovered.timing->area, original.area);
  rapidjson::Document recovered_qor;
  recovered_qor.Parse(recovered.placed.qor.c_str());
  ASSERT_TRUE(recovered_qor.HasMember("satlegalize"));
  EXPECT_EQ(recovered_qor["satlegalize"]["retained"].GetUint(), 0);
  EXPECT_EQ(recovered_qor["satlegalize"]["previous_retained"].GetUint(), 2);
  EXPECT_STREQ(recovered_qor["satlegalize"]["relaxed_by"].GetString(), "physical_repair");
  equivalent(recovered.placed, 0);
  auto repeated = repair_buffers(std::move(recovered.placed), options, [&](const Result& r) { return timing(r); }, Repair_scope::recovery);
  EXPECT_EQ(count(repeated.placed, "b"), 0);
  equivalent(repeated.placed, 0);
}

TEST_F(Buffer_repair, FinalRecoveryRejectsElectricalRegressionAndExtraFanout) {
  auto p = gate("sky130_fd_sc_hd__inv_1", "driver", graph->get_input_pin("a"));
  auto b = gate("sky130_fd_sc_hd__buf_1", "b0", p);
  auto q = gate("sky130_fd_sc_hd__inv_1", "sink", b);
  graph->get_output_pin("y").connect_driver(q);
  auto placed = place(*graph, flat, options);
  const auto feedback = [&](const Result& r) {
    auto t = timing(r);
    if (!count(r, "b")) {
      ++t.violations;
      t.electrical_excess += 1;
    }
    return t;
  };
  const auto rejected = repair_buffers(std::move(placed), options, feedback, Repair_scope::recovery);
  EXPECT_EQ(count(rejected.placed, "b"), 1);
  equivalent(rejected.placed, 0);
  auto io = graph->get_io();
  io->add_output("branch", 1);
  io->set_bits("branch", 1);
  graph->get_output_pin("branch").connect_driver(p);  // input net now has a port branch
  timing_session.reset();                             // the interface changed; rebuild its port constraints and timing identities
  hhds::GraphLibrary branch_owner;
  auto branched = place(*graph, branch_owner, options);
  unsigned calls = 0;
  const auto retained = repair_buffers(
      std::move(branched), options,
      [&](const Result& r) {
        ++calls;
        return timing(r);
      },
      Repair_scope::recovery);
  EXPECT_EQ(count(retained.placed, "b"), 1);
  EXPECT_EQ(calls, 1);  // no eligible bypass trial reaches STA
}

TEST(Timing_weights, RankCurveWeightsEveryTimedNetAndExcludesUntimedClocks) {
  physical::Parasitics rc;
  Timing_feedback timing;
  for (int i = 0; i < 101; ++i) {  // slack ordering d0 (worst) .. d100 (best); all negative, spacing irregular
    const auto driver = "d" + std::to_string(i);
    rc.nets.push_back({driver, {{driver, 0}}, {}});
    timing.pin(driver).slack = -1000. + i * i;
  }
  rc.nets.push_back({"clock", {{"clock", 0}}, {}});
  timing.pin("clock").slack = -5000;
  timing.pin("clock").clock = true;
  rc.nets.push_back({"untimed", {{"untimed", 0}}, {}});
  const auto w = timing_weights(rc, timing);
  EXPECT_EQ(w.size(), 101U);  // every timed non-clock net, none dropped by a fraction
  EXPECT_FALSE(w.contains("clock"));
  EXPECT_FALSE(w.contains("untimed"));
  EXPECT_DOUBLE_EQ(w.at("d0"), 2);
  EXPECT_DOUBLE_EQ(w.at("d50"), 1);  // the median net is exactly 1
  EXPECT_DOUBLE_EQ(w.at("d100"), .5);
  EXPECT_NEAR(w.at("d25"), 1.5, 1e-12);  // linear in rank, not in slack
  EXPECT_NEAR(w.at("d75"), .75, 1e-12);
  for (int i = 1; i < 101; ++i) {
    EXPECT_LT(w.at("d" + std::to_string(i)), w.at("d" + std::to_string(i - 1)));  // strictly progressive
  }
  // Rank only: a monotone distortion of the slacks (even a sign change) keeps every weight.
  timing.for_each_pin([&](const auto& name, const auto&) {
    auto& pin = timing.at_pin(name);
    pin.slack = std::pow(*pin.slack, 3) + 1e6;
  });
  EXPECT_EQ(w, timing_weights(rc, timing));
  // The step is a setup: 3 / 0.25 and the off switch 1 / 1.
  const auto steep = timing_weights(rc, timing, .25, 3);
  EXPECT_DOUBLE_EQ(steep.at("d0"), 3);
  EXPECT_DOUBLE_EQ(steep.at("d50"), 1);
  EXPECT_DOUBLE_EQ(steep.at("d100"), .25);
  for (const auto& [name, weight] : timing_weights(rc, timing, 1, 1)) {
    (void)name;
    EXPECT_DOUBLE_EQ(weight, 1);
  }
  for (double bad : {0., -.5, 1.01, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    EXPECT_THROW(timing_weights(rc, timing, bad, 2), std::invalid_argument);
  }
  for (double bad : {.5, 100.5, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    EXPECT_THROW(timing_weights(rc, timing, .5, bad), std::invalid_argument);
  }
}
TEST(Timing_weights, EqualSlackNetsShareOneWeightIndependentOfInputOrder) {
  physical::Parasitics rc;
  Timing_feedback timing;
  for (int i = 0; i < 100; ++i) {
    const auto driver = std::format("d{:03}", i);
    rc.nets.push_back({driver, {{driver, 0}}, {}});
    timing.pin(driver).slack = -1;
  }
  const auto expected = timing_weights(rc, timing);
  ASSERT_EQ(expected.size(), 100U);
  for (const auto& [name, weight] : expected) {
    (void)name;
    EXPECT_DOUBLE_EQ(weight, 1);  // all tied: the single mean rank is the median
  }
  std::reverse(rc.nets.begin(), rc.nets.end());
  EXPECT_EQ(timing_weights(rc, timing), expected);
  // One fast net among tied failing nets: the tie keeps the median-or-worse side, the fast net the best weight.
  timing.pin("d000").slack = 100;
  const auto mixed = timing_weights(rc, timing);
  EXPECT_DOUBLE_EQ(mixed.at("d000"), .5);
  EXPECT_GT(mixed.at("d001"), 1);
  EXPECT_EQ(mixed.at("d001"), mixed.at("d099"));
}
TEST_F(Buffer_repair, TimingWeightsExcludeClockNetsAndRevertWorsePlacements) {
  options.bins = 2;
  auto b = gate("sky130_fd_sc_hd__buf_1", "clock_buffer", graph->get_input_pin("a"));
  auto p = gate("sky130_fd_sc_hd__inv_1", "invert", b);
  graph->get_output_pin("y").connect_driver(p);
  auto placed = place(*graph, flat, options);
  const auto identity = placed.parasitics->identity;
  options.timing_max_weight = 3;
  options.timing_smoothing = .25;
  options.iterations = 200;
  unsigned evaluations = 0;
  const auto result = timing_place(
      std::move(placed), options,
      [&](const Result& r) {
        auto f = timing(r);
        f.at_pin("invert:A").clock = true;
        f.delay = evaluations++ ? 100 : 1;
        f.wns = -1;
        return f;
      },
      2);
  EXPECT_EQ(result.placed.parasitics->identity, identity);
  EXPECT_TRUE(result.libraries.empty());
  EXPECT_GT(evaluations, 1U);  // Exercise the timing rejection, not just the geometry guard.
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_EQ(report["rounds"].Size(), 2);
  EXPECT_EQ(report["timing_max_weight"].GetDouble(), 3);
  EXPECT_EQ(report["timing_smoothing"].GetDouble(), .25);
  double peak = 1;
  for (const auto& weight : report["rounds"][0]["weights"].GetObject()) {
    peak = std::max(peak, weight.value.GetDouble());
  }
  // The entire buffered clock, including its upstream port net, is excluded.
  EXPECT_DOUBLE_EQ(peak, 1);
  for (const auto& round : report["rounds"].GetArray()) {
    EXPECT_EQ(round["weights"]["clock_buffer:X"].GetDouble(), 1);
    EXPECT_FALSE(round["accepted"].GetBool());
  }
}
TEST_F(Buffer_repair, PreservesCriticalAndNameTieOrderForRepairCandidates) {
  // Creation order deliberately differs from the priority/name order. Rejected
  // trials leave the graph and feedback fixed throughout candidate enumeration.
  unsigned port_id = 0;
  for (const auto* name : {"z_noncritical", "b_critical", "a_noncritical"}) {
    const auto port = port_id ? "y" + std::to_string(port_id) : "y";
    if (port_id) {
      graph->get_io()->add_output(port, port_id);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(gate("sky130_fd_sc_hd__buf_1", name, graph->get_input_pin("a")));
    ++port_id;
  }
  auto placed = place(*graph, flat, options);
  Timing_feedback before;
  before.delay = before.area = 1;
  before.path = {"b_critical:X"};
  const auto result = repair_buffers(
      std::move(placed), options,
      [&](const Result&) {
        auto after = before;
        after.delay = 2;
        return after;
      },
      Repair_scope::sizing, before);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_GE(report["trials"].Size(), 3);
  const std::vector<std::string> expected{"b_critical", "a_noncritical", "z_noncritical"};
  for (unsigned i = 0; i < expected.size(); ++i) {
    const auto& trial = report["trials"][i];
    EXPECT_EQ(std::string_view(trial["action"].GetString()), "remove");
    EXPECT_EQ(std::string_view(trial["instance"].GetString()), expected[i]);
    EXPECT_FALSE(trial["accepted"].GetBool());
  }
  EXPECT_EQ(report["accepted"].GetUint(), 0);
}
TEST_F(Buffer_repair, SynthesisBufferCleanupFlattensCascadedClockGates) {
  // The checked-in library has no AND cells: add 2- and 3-input ANDs (Liberty function + a legal LEF shape).
  std::filesystem::create_directories(options.output_dir);
  {
    std::ifstream lib_input(options.liberty);
    std::string lib{std::istreambuf_iterator<char>(lib_input), {}};
    lib.insert(lib.rfind('}'),
               R"lib(cell(sky130_fd_sc_hd__and2_1) { area: 2;
                    pin(A) {direction: input; capacitance: 0.1;} pin(B) {direction: input; capacitance: 0.1;}
                    pin(X) {direction: output; function: "(A&B)"; max_capacitance: 1000;}}
                  cell(sky130_fd_sc_hd__and3_1) { area: 3;
                    pin(A) {direction: input; capacitance: 0.1;} pin(B) {direction: input; capacitance: 0.1;}
                    pin(C) {direction: input; capacitance: 0.1;}
                    pin(X) {direction: output; function: "(A&B&C)"; max_capacitance: 1000;}})lib");
    options.liberty = options.output_dir + "/and.lib";
    std::ofstream(options.liberty) << lib;
    std::string lef = "VERSION 5.8 ;\n";
    for (const auto& [name, pins] : {
             std::pair{std::string("sky130_fd_sc_hd__and2_1"),  std::string("ABX")},
             std::pair{std::string("sky130_fd_sc_hd__and3_1"), std::string("ABCX")}
    }) {
      lef += "MACRO " + name + "\n  CLASS CORE ;\n  ORIGIN 0 0 ;\n  SIZE 1.840 BY 2.720 ;\n  SYMMETRY X Y R90 ;\n  SITE unithd ;\n";
      double x = 0.1;
      for (char pin : pins) {
        lef += std::format(
            "  PIN {}\n    DIRECTION {} ;\n    USE SIGNAL ;\n    PORT\n      LAYER li1 ;\n        RECT {:.3f} 1.0 {:.3f} 1.3 ;\n"
            "    END\n  END {}\n",
            pin, pin == 'X' ? "OUTPUT" : "INPUT", x, x + 0.2, pin);
        x += 0.4;
      }
      lef += "END " + name + "\n";
    }
    options.lefs.push_back(options.output_dir + "/and.lef");
    std::ofstream(options.lefs.back()) << lef << "END LIBRARY\n";
  }
  const auto cell = [&](const std::string& master, const std::string& name, std::vector<std::pair<std::string, hhds::Pin_class>> ins, const std::string& out) {
    auto io = source.find_io(master);
    if (!io) {
      io = source.create_io(master);
      int pid = 0;
      for (const auto& [pin, _] : ins) {
        io->add_input(pin, pid++);
        io->set_bits(pin, 1);
      }
      io->add_output(out, pid);
      io->set_bits(out, 1);
    }
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(io);
    n.set_name(name);
    for (const auto& [pin, driver] : ins) {
      n.create_sink_pin(pin).connect_driver(driver);
    }
    auto q = n.create_driver_pin(out);
    gu::set_bits(q, 1);
    return q;
  };
  const auto a = graph->get_input_pin("a");
  const auto flop = [&](const std::string& name, hhds::Pin_class clk) {
    return cell("sky130_fd_sc_hd__dfxtp_1", name,
                {
                    {  "D",   a},
                    {"CLK", clk}
    },
                "Q");
  };
  const auto e0 = flop("enable0", a), e1 = flop("enable1", a);
  // io clock -> g1 = AND(clk, e0) clocks `first`; g2 = AND(g1, e1) clocks `second`: a cascade.
  const auto g1 = cell("sky130_fd_sc_hd__and2_1", "gate1",
                       {
                           {"A",  a},
                           {"B", e0}
  },
                       "X");
  const auto g2 = cell("sky130_fd_sc_hd__and2_1", "gate2",
                       {
                           {"A", g1},
                           {"B", e1}
  },
                       "X");
  flop("first", g1);
  graph->get_output_pin("y").connect_driver(flop("second", g2));
  // A data AND (no clock load) fed by a gate is left alone.
  const auto d = cell("sky130_fd_sc_hd__and2_1", "data_and",
                      {
                          {"A", g1},
                          {"B", e1}
  },
                      "X");
  flop("sink", a).get_master_node().get_sink_pin("D").connect_driver(d);

  options.virtual_buffers = true;
  auto cleaned = remove_synthesis_buffers(*graph, flat, options);
  EXPECT_EQ(cleaned.clock_gates, 1U);
  bool saw_gate1 = false, saw_gate2 = false;
  for (auto n : cleaned.graph->body().nodes()) {
    const auto io = n.get_subnode_io();
    if (n.get_name() == "gate2") {
      saw_gate2 = true;
      ASSERT_TRUE(io);
      EXPECT_EQ(io->get_name(), "sky130_fd_sc_hd__and3_1");
      std::set<std::string> drivers;
      for (const auto& pin : {"A", "B", "C"}) {
        const auto drv = n.get_sink_pin(pin).get_driver_pins();
        ASSERT_EQ(drv.size(), 1);
        drivers.insert(drv.front().get_master_node().is_input_node() ? std::string("@a") : std::string(drv.front().get_master_node().get_name()));
      }
      EXPECT_EQ(drivers, (std::set<std::string>{"@a", "enable0", "enable1"}));
    } else if (n.get_name() == "gate1") {
      saw_gate1 = true;  // still clocks `first` and feeds the data AND
      EXPECT_EQ(io->get_name(), "sky130_fd_sc_hd__and2_1");
    } else if (n.get_name() == "data_and") {
      EXPECT_EQ(io->get_name(), "sky130_fd_sc_hd__and2_1");
    }
  }
  EXPECT_TRUE(saw_gate1);
  EXPECT_TRUE(saw_gate2);
  options.flatten_clock_gates = false;
  hhds::GraphLibrary kept;
  EXPECT_EQ(remove_synthesis_buffers(*graph, kept, options).clock_gates, 0U);
}
TEST_F(Buffer_repair, ProtectsClockLogicThroughAliasesAndBuffers) {
  auto p = gate("sky130_fd_sc_hd__buf_1", "clock_buffer", graph->get_input_pin("a"));
  p = gate("sky130_fd_sc_hd__inv_1", "clock_inverter", p);
  p = gu::create_get_mask(*graph, p, 0).get_driver_pin(0);
  auto io = source.create_io("sky130_fd_sc_hd__dfxtp_1");
  io->add_input("D", 1);
  io->add_input("CLK", 2);
  io->add_output("Q", 3);
  for (const auto& name : {"D", "CLK", "Q"}) {
    io->set_bits(name, 1);
  }
  auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
  n.set_subnode(io);
  n.set_name("state");
  n.create_sink_pin("D").connect_driver(graph->get_input_pin("a"));
  n.create_sink_pin("CLK").connect_driver(p);
  auto q = n.create_driver_pin("Q");
  gu::set_bits(q, 1);
  graph->get_output_pin("y").connect_driver(q);
  auto placed = place(*graph, flat, options);
  const auto result = repair_buffers(std::move(placed), options, [&](const Result& r) {
    auto f = timing(r);
    f.wns = f.tns = -1;
    f.hold_wns = 0;
    f.violations = 0;
    f.electrical_excess = 0;
    f.delay = count(r, "clock_buffer") ? 10 : 1;
    f.area = 1;
    return f;
  });
  EXPECT_EQ(count(result.placed, "clock_buffer"), 1);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  EXPECT_EQ(report["attempts"].GetUint(), 0);
}
TEST_F(Buffer_repair, ExplicitControlRootProtectsEveryBufferedBranch) {
  auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  auto first = gate("sky130_fd_sc_hd__inv_1", "first", root);
  auto second = gate("sky130_fd_sc_hd__buf_1", "second", root);
  graph->get_output_pin("y").connect_driver(first);
  (void)second;
  options.control_ports = "a";
  const auto evaluate = [&](const Result& r) {
    Timing_feedback feedback;
    feedback.delay = 10 * r.floorplan.components.size();
    feedback.area = r.floorplan.components.size();
    return feedback;
  };
  auto initial = place(*graph, flat, options);
  auto result = repair_buffers(std::move(initial), options, evaluate);
  EXPECT_EQ(count(result.placed, "root"), 1);
  EXPECT_EQ(count(result.placed, "first"), 1);
  EXPECT_EQ(count(result.placed, "second"), 1);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  EXPECT_EQ(report["attempts"].GetUint(), 0);
}

TEST_F(Buffer_repair, ResetLogicIsProtectedAndRepairOverrideIsRejected) {
  // A buffer chain whose only load is the reset pin of a state cell: the cone is
  // protected like clock logic, so a high-fanout reset net would never be sized
  // or buffered. The former reset-repair override must now be rejected.
  std::filesystem::create_directories(options.output_dir);
  const auto slurp = [](const std::string& path) {
    std::ifstream input(path);
    return std::string{std::istreambuf_iterator<char>(input), {}};
  };
  const auto clone_cell = [](std::string text, const std::string& open, const std::string& close, const std::string& extra, const std::string& extra_anchor) {
    const auto start = text.find(open);
    EXPECT_NE(start, std::string::npos);
    const auto end = text.find(close, start);
    EXPECT_NE(end, std::string::npos);
    std::string clone = text.substr(start, end - start + close.size());
    for (size_t at = clone.find("dfxtp_1"); at != std::string::npos; at = clone.find("dfxtp_1", at)) {
      clone.replace(at, 7, "dfrtp_1");
    }
    const auto anchor = clone.find(extra_anchor);
    EXPECT_NE(anchor, std::string::npos);
    clone.insert(anchor, extra);
    text.insert(end + close.size(), "\n" + clone + "\n");
    return text;
  };
  // A reset-pin clone of the plain flop: same geometry and timing plus RESET_B.
  auto lef = clone_cell(slurp(options.lefs[1]), "MACRO sky130_fd_sc_hd__dfxtp_1\n", "END sky130_fd_sc_hd__dfxtp_1\n",
                        "  PIN RESET_B\n    DIRECTION INPUT ;\n    USE SIGNAL ;\n    PORT\n      LAYER li1 ;\n"
                        "        RECT 3.370 0.715 3.650 1.665 ;\n    END\n  END RESET_B\n",
                        "  PIN VGND\n");
  auto lib = slurp(options.liberty);
  const auto cell_start = lib.find("cell (\"sky130_fd_sc_hd__dfxtp_1\") {");
  ASSERT_NE(cell_start, std::string::npos);
  size_t depth = 0, cell_end = cell_start;
  for (size_t at = lib.find('{', cell_start); at < lib.size(); ++at) {
    depth += lib[at] == '{';
    depth -= lib[at] == '}';
    if (depth == 0) {
      cell_end = at + 1;
      break;
    }
  }
  std::string clone = lib.substr(cell_start, cell_end - cell_start);
  for (size_t at = clone.find("dfxtp_1"); at != std::string::npos; at = clone.find("dfxtp_1", at)) {
    clone.replace(at, 7, "dfrtp_1");
  }
  const auto pin_at = clone.find("pin (\"CLK\")");
  ASSERT_NE(pin_at, std::string::npos);
  clone.insert(pin_at,
               "pin (\"RESET_B\") {\n capacitance : 0.0016780000;\n clock : \"false\";\n direction : \"input\";\n"
               " max_transition : 1.5000000000;\n related_ground_pin : \"VGND\";\n related_power_pin : \"VPWR\";\n }\n");
  lib.insert(cell_end, "\n" + clone + "\n");
  options.lefs[1] = options.output_dir + "/reset.lef";
  options.liberty = options.output_dir + "/reset.lib";
  std::ofstream(options.lefs[1]) << lef;
  std::ofstream(options.liberty) << lib;

  auto p = gate("sky130_fd_sc_hd__buf_1", "reset_buffer", graph->get_input_pin("a"));
  p = gate("sky130_fd_sc_hd__inv_1", "reset_inverter", p);
  auto io = source.create_io("sky130_fd_sc_hd__dfrtp_1");
  io->add_input("D", 1);
  io->add_input("CLK", 2);
  io->add_input("RESET_B", 3);
  io->add_output("Q", 4);
  for (const auto& name : {"D", "CLK", "RESET_B", "Q"}) {
    io->set_bits(name, 1);
  }
  auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
  n.set_subnode(io);
  n.set_name("state");
  n.create_sink_pin("D").connect_driver(graph->get_input_pin("a"));
  n.create_sink_pin("CLK").connect_driver(graph->get_input_pin("a"));
  n.create_sink_pin("RESET_B").connect_driver(p);
  auto q = n.create_driver_pin("Q");
  gu::set_bits(q, 1);
  graph->get_output_pin("y").connect_driver(q);

  // A controlled objective isolates the protection rule from the timing heuristic:
  // only dropping the reset buffer is an improvement.
  const auto evaluate = [&](const Result& r) {
    Timing_feedback f;
    f.delay = count(r, "reset_buffer") ? 10 : 1;
    f.area = r.floorplan.components.size();
    return f;
  };
  auto placed = place(*graph, flat, options);
  const auto protected_ = repair_buffers(std::move(placed), options, evaluate);
  EXPECT_EQ(count(protected_.placed, "reset_buffer"), 1);
  rapidjson::Document report;
  report.Parse(protected_.report.c_str());
  EXPECT_EQ(report["attempts"].GetUint(), 0);

  options.reset_fanout = 32;  // the reset tree (reset_tree.hpp) is not reset repair: a small net stays as it is
  hhds::GraphLibrary treed_flat;
  const auto treed = repair_buffers(place(*graph, treed_flat, options), options, evaluate);
  EXPECT_EQ(count(treed.placed, "reset_buffer"), 1);
}
// The loads of a tie cell never switch, so no number of them needs a buffer.
TEST_F(Buffer_repair, ATieCellGetsNoBuffers) {
  options.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef"};
  options.liberty = "tech/lhdfake2n/base/cells.lib";
  const auto tie_io = source.create_io("T0");
  tie_io->add_output("Y", 0);
  tie_io->set_bits("Y", 1);
  auto tie = gu::create_typed_node(*graph, Ntype_op::Sub);
  tie.set_subnode(tie_io);
  tie.set_name("tie");
  const auto low = tie.create_driver_pin("Y");
  gu::set_bits(low, 1);
  constexpr unsigned loads = 12;
  for (unsigned i = 0; i < 2 * loads; ++i) {
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(gate("I32", "sink" + std::to_string(i), i % 2 ? low : graph->get_input_pin("a")));
  }
  options.preserve_imported_ties = true;  // one tie cell for all its loads
  const auto initial = place(*graph, flat, options);
  for (const bool wide : {false, true}) {
    // First the timing asks for buffers, then the number of loads alone.
    options.repair_fanout_limit = wide ? 6 : 0;
    options.repair_fanout_cluster = 3;
    const auto repaired = repair_buffers(
        initial, options,
        [&](const Result& trial) {
          auto score = timing(trial);
          const auto buffers = count(trial, "__place_rebuffer");
          score.wns = score.tns = wide ? 100. : -100. / (1 + buffers);
          score.delay = std::abs(*score.wns);
          score.for_each_pin([&](const auto& name, const auto&) {
            auto& pin = score.at_pin(name);
            pin.slack = *score.wns;
            pin.slew = .001;
            pin.load_ff = .01;
          });
          return score;
        },
        Repair_scope::forest);
    EXPECT_GT(count(repaired.placed, "__place_rebuffer"), 0) << repaired.report;
    const auto net = std::ranges::find_if(repaired.placed.parasitics->nets, [](const auto& n) { return n.driver == "tie:Y"; });
    ASSERT_NE(net, repaired.placed.parasitics->nets.end());
    EXPECT_EQ(std::ranges::count_if(net->nodes, [](const auto& p) { return !p.pin.empty(); }), 1 + loads) << repaired.report;
  }
}
TEST_F(Buffer_repair, RejectsWorseTrialsAndRebuildsEveryFanoutBranch) {
  auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  for (unsigned i = 0; i < 6; ++i) {
    auto p = gate("sky130_fd_sc_hd__inv_1", "leaf" + std::to_string(i), root);
    const auto name = i == 0 ? std::string("y") : "y" + std::to_string(i);
    if (i) {
      graph->get_io()->add_output(name, i);
      graph->get_io()->set_bits(name, 1);
    }
    graph->get_output_pin(name).connect_driver(p);
  }
  auto placed = place(*graph, flat, options);
  ASSERT_TRUE(placed.gp_density_weight);
  const auto density_weight = placed.gp_density_weight;
  // Controlled objective isolates the rebuffer mutation/rollback machinery
  // from the timing heuristic: only a newly balanced tree is an improvement.
  const auto evaluate = [&](const Result& r) {
    Timing_feedback f;
    f.delay = count(r, "__place_rebuffer") >= 3 ? 5 : count(r, "root") ? 10 : 20;
    f.area = r.floorplan.components.size();
    return f;
  };
  const auto repaired = repair_buffers(std::move(placed), options, evaluate);
  EXPECT_EQ(repaired.placed.gp_density_weight, density_weight);
  EXPECT_GT(count(repaired.placed, "__place_rebuffer"), 1);
  EXPECT_EQ(count(repaired.placed, "root"), 0);
  equivalent(repaired.placed);
  rapidjson::Document report;
  report.Parse(repaired.report.c_str());
  bool rejected_removal = false, accepted_rebuild = false;
  for (const auto& trial : report["trials"].GetArray()) {
    rejected_removal |= std::string_view(trial["action"].GetString()) == "remove" && !trial["accepted"].GetBool();
    accepted_rebuild |= std::string_view(trial["action"].GetString()) == "rebuild" && trial["accepted"].GetBool();
  }
  EXPECT_TRUE(rejected_removal);
  EXPECT_TRUE(accepted_rebuild);
}
TEST_F(Buffer_repair, SizingChecksTheFullFootprintAgainstTheAssignedChunk) {
  options.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef"};
  options.liberty = "tech/lhdfake2n/base/cells.lib";
  graph->get_output_pin("y").connect_driver(gate("I32", "root", graph->get_input_pin("a")));
  auto state = place(*graph, flat, options);
  auto root = state.graph->get_output_pin("y").get_driver_pin().get_master_node();
  gu::Color_group::set(root, "logic");
  const auto pose = state.floorplan.components.at(0).place;
  const auto width = std::llround(options.technology().lef.macros.at("I09").width * state.floorplan.dbu);
  ASSERT_GT(width, pose.width);
  Timing_feedback before;
  before.delay = 10;
  before.area = 1;
  before.pin("root:Y").load_ff = 12;
  before.pin("root:Y").slack = -1;
  const auto attempt = [&](int64_t span) {
    const auto right = pose.x + span;
    options.accepted_chunk_plan = std::make_shared<const std::string>(std::format(
        R"({{"chunks":[{{"id":"C0","members":[{{"id":"logic","macro":false}}],"box_dbu":[{},{},{},{}]}},)"
        R"({{"id":"C1","members":[],"box_dbu":[{},{},{},{}]}}]}})",
        pose.x, pose.y, right, pose.y + pose.height, right, pose.y, right + width, pose.y + pose.height));
    return resize_floorplan(
        state, options, before,
        [&](const Result&) {
          auto after = before;
          after.delay = 1;
          return after;
        },
        [](Result&) {});
  };
  EXPECT_EQ(attempt(width - 1).proposed, 0U);
  EXPECT_EQ(state.floorplan.components.at(0).place, pose);
  EXPECT_EQ(attempt(width).accepted, 1U);
  EXPECT_EQ(state.floorplan.components.at(0).place.width, width);
}
TEST_F(Buffer_repair, GrowthLimitRejectsSizingBeforeTimingAndPreservesTheOriginal) {
  add_allowed_buffer_variant();
  const std::string weak = "sky130_fd_sc_hd__buf_1";
  // Give the faster drive a physically larger footprint. Liberty area alone
  // must not bypass the placement-area budget.
  std::ifstream input(options.lefs.back());
  const std::string lef{std::istreambuf_iterator<char>(input), {}};
  input.close();
  std::ofstream(options.lefs.back()) << std::regex_replace(lef, std::regex(R"(SIZE [0-9.]+ BY)"), "SIZE 2.760 BY");
  graph->get_output_pin("y").connect_driver(gate(weak, "root", graph->get_input_pin("a")));
  initialize_growth_budget(*graph, options);
  auto initial = place(*graph, flat, options);
  Timing_feedback before;
  before.delay = 10;
  before.area = 1;
  before.pin("root:X").load_ff = 100;
  before.pin("root:X").slack = -1;
  unsigned calls = 0;
  const Evaluate evaluate = [&](const Result&) {
    ++calls;
    auto after = before;
    after.delay = 1;
    return after;
  };
  const auto floorplan_result = resize_floorplan(initial, options, before, evaluate, [](Result&) {});
  EXPECT_GT(floorplan_result.proposed, 0U);
  EXPECT_EQ(floorplan_result.accepted, 0U);
  EXPECT_EQ(calls, 0U);
  EXPECT_EQ(initial.floorplan.components.at(0).macro, weak);
  const auto repaired = repair_buffers(std::move(initial), options, evaluate, Repair_scope::sizing, before);
  EXPECT_EQ(calls, 0U);
  EXPECT_GT(options.growth_budget->rejected, 1U);
  EXPECT_NE(repaired.report.find("physical cell/area growth budget exceeded"), std::string::npos);
  EXPECT_EQ(repaired.placed.floorplan.components.at(0).macro, weak);
  equivalent(repaired.placed, 0);
}
TEST_F(Buffer_repair, GrowthLimitedBatchSpendsHeadroomOnTheMostCriticalDriver) {
  add_allowed_buffer_variant();
  const std::string weak = "sky130_fd_sc_hd__buf_1", strong = "sky130_fd_sc_hd__buf_2";
  std::ifstream input(options.lefs.back());
  const std::string lef{std::istreambuf_iterator<char>(input), {}};
  input.close();
  std::ofstream(options.lefs.back()) << std::regex_replace(lef, std::regex(R"(SIZE [0-9.]+ BY)"), "SIZE 2.760 BY");
  Timing_feedback before;
  before.delay = 10;
  before.area = 40;
  for (unsigned i = 0; i < 40; ++i) {
    const auto name = "b" + std::to_string(i);
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(gate(weak, name, graph->get_input_pin("a")));
    before.pin(name + ":X").load_ff = 100;
    before.pin(name + ":X").slack = i == 39 ? -100 : -1;
  }
  // The sizing share of the allowance (3%) of forty equal cells admits one doubled-area drive, not two.
  // The one drive goes to the worst setup slack (b39); an electrical violation (b38) decides only among equal
  // slacks: a critical net can sit inside its driver's ratings and must not queue behind every overloaded one.
  struct Case {
    bool electrical, equal_slack;
    const char* expected;
  };
  for (const auto& [electrical, equal_slack, expected] : {
           Case{false, false, "b39"},
           Case{ true,  true, "b38"},
           Case{ true, false, "b39"}
  }) {
    SCOPED_TRACE(expected);
    SCOPED_TRACE(electrical);
    auto score = before;
    if (equal_slack) {
      score.pin("b39:X").slack = -1;
    }
    score.electrical_pin_feedback = electrical;
    score.electrical_excess = electrical ? 100 : 0;
    score.violations = electrical ? 1 : 0;
    score.pin("b38:X").electrical_excess = score.electrical_excess;
    score.pin("b38:X").violations = score.violations;
    initialize_growth_budget(*graph, options);
    options.growth_budget->fraction = .03 / sizing_growth_share;
    hhds::GraphLibrary owner;
    auto initial = place(*graph, owner, options);
    unsigned calls = 0;
    const auto repaired = repair_buffers(
        std::move(initial), options,
        [&](const Result& trial) {
          ++calls;
          const std::string selected = expected;
          for (const auto& cell : trial.floorplan.components) {
            EXPECT_EQ(cell.macro, cell.name == selected ? strong : weak);
          }
          auto after = score;
          after.delay = 1;
          after.wns = 1;
          after.electrical_excess = 0;
          after.violations = 0;
          return after;
        },
        Repair_scope::sizing, score);
    EXPECT_EQ(calls, 1U);
    EXPECT_GT(options.growth_budget->rejected, 0U);
    EXPECT_TRUE(options.growth_budget->allows(physical_size(*repaired.placed.graph, physical::read_lef(options.lefs))));
    equivalent(repaired.placed, 0);
  }
}
TEST_F(Buffer_repair, LegacySizingHonorsDontUseWithoutLosingExistingModels) {
  add_allowed_buffer_variant();
  const std::string weak = "sky130_fd_sc_hd__buf_1", strong = "sky130_fd_sc_hd__buf_2";
  graph->get_output_pin("y").connect_driver(gate(weak, "root", graph->get_input_pin("a")));
  const auto evaluate = [&](const Result& r) {
    Timing_feedback f;
    const bool sized = r.floorplan.components.at(0).macro == strong;
    f.delay = sized ? 1 : 10;
    f.area = r.floorplan.components.size();
    f.pin("root:X").load_ff = 100;
    f.pin("root:X").slack = -1;
    return f;
  };
  for (bool excluded : {false, true}) {
    SCOPED_TRACE(excluded);
    // Excluding the existing master must still allow its characterization and
    // replacement by a legal master. Excluding both leaves the design intact.
    options.resize_dont_use = {excluded ? "*__buf_?" : "*__buf_1"};
    hhds::GraphLibrary owner;
    auto initial = place(*graph, owner, options);
    const auto result = repair_buffers(std::move(initial), options, evaluate, Repair_scope::sizing);
    ASSERT_EQ(result.placed.floorplan.components.size(), 1);
    EXPECT_EQ(result.placed.floorplan.components.front().macro, excluded ? weak : strong) << result.report;
    equivalent(result.placed, 0);
    check_legality(physical::read_lef(options.lefs), result.placed.floorplan);
  }
}
TEST_F(Buffer_repair, LegacyRebufferHonorsDontUseForEveryInsertedDrive) {
  add_allowed_buffer_variant();
  auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  for (unsigned i = 0; i < 6; ++i) {
    auto p = gate("sky130_fd_sc_hd__inv_1", "leaf" + std::to_string(i), root);
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(p);
  }
  options.resize_dont_use = {"*__buf_1"};
  for (bool pin_feedback : {false, true}) {
    SCOPED_TRACE(pin_feedback);
    hhds::GraphLibrary owner;
    auto placed = place(*graph, owner, options);
    const auto evaluate = [&](const Result& r) {
      Timing_feedback f;
      f.delay = count(r, "__place_rebuffer") ? 5 : count(r, "root") ? 10 : 20;
      f.area = r.floorplan.components.size();
      if (pin_feedback) {
        f.wns = f.tns = -f.delay;
        for (const auto& net : r.parasitics->nets) {
          for (const auto& point : net.nodes) {
            if (point.pin.empty()) {
              continue;
            }
            auto& pin = f.pin(point.pin);
            pin.slack = -1;
            pin.load_ff = pin.capacitance_ff = 100;
            pin.required = 0;
          }
        }
      }
      return f;
    };
    const auto result = repair_buffers(std::move(placed), options, evaluate, Repair_scope::design);
    EXPECT_GT(count(result.placed, "__place_rebuffer"), 0) << result.report;
    for (const auto& cell : result.placed.floorplan.components) {
      if (cell.name.starts_with("__place_rebuffer")) {
        EXPECT_EQ(cell.macro, "sky130_fd_sc_hd__buf_2") << result.report;
      }
    }
    equivalent(result.placed);
    check_legality(physical::read_lef(options.lefs), result.placed.floorplan);
  }
}
TEST_F(Buffer_repair, RealTimingSteinerRepairReducesLongWireViolations) {
  options.resistance_ohm_um = 50;
  options.capacitance_ff_um = 5;
  auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  for (unsigned i = 0; i < 6; ++i) {
    auto p = gate("sky130_fd_sc_hd__inv_1", "leaf" + std::to_string(i), root);
    const auto name = i == 0 ? std::string("y") : "y" + std::to_string(i);
    if (i) {
      graph->get_io()->add_output(name, i);
      graph->get_io()->set_bits(name, 1);
    }
    graph->get_output_pin(name).connect_driver(p);
  }
  auto initial = place(*graph, flat, options);
  auto frame = initial.floorplan;
  const auto site = frame.rows.front().site;
  frame.rows.clear();
  frame.die = {0, 0, 276000, 27200};
  for (unsigned i = 0; i < 10; ++i) {
    frame.rows.push_back({"ROW_" + std::to_string(i), site, 0, i * 2720, 600, 460, Ann_place::Orientation::N});
  }
  unsigned row = 0;
  for (auto& c : frame.components) {
    c.place.status = Ann_place::Status::PLACED;
    c.place.orientation = Ann_place::Orientation::N;
    c.place.x = c.name == "root" ? 460 : 267260;
    c.place.y = c.name == "root" ? 0 : row++ * 2720;
  }
  for (auto& t : frame.terminals) {
    t.status = Ann_place::Status::FIXED;
    t.x = t.name == "a" ? 0 : 276000;
    t.y = 0;
  }
  options.previous = std::make_shared<physical::Floorplan>(frame);
  hhds::GraphLibrary stretched;
  auto placed = place(*graph, stretched, options);
  const auto before = timing(placed);
  ASSERT_GT(before.violations, 0);
  ASSERT_TRUE(before.electrical_pin_feedback);
  unsigned pin_violations = 0;
  double pin_excess = 0;
  before.for_each_pin([&](const auto&, const auto& pin) {
    pin_violations += pin.violations;
    pin_excess += pin.electrical_excess;
  });
  EXPECT_EQ(pin_violations, before.violations);
  EXPECT_NEAR(pin_excess, before.electrical_excess, before.electrical_excess * 1e-7);
  const auto result = repair_buffers(std::move(placed), options, [&](const Result& r) { return timing(r); }, Repair_scope::design);
  const auto after = timing(result.placed);
  SCOPED_TRACE(result.report);
  EXPECT_GT(count(result.placed, "__place_rebuffer"), 0);
  EXPECT_LT(after.violations, before.violations);
  EXPECT_LT(after.delay, before.delay);
  equivalent(result.placed);
  rapidjson::Document qor;
  qor.Parse(result.placed.qor.c_str());
  EXPECT_TRUE(qor["eco"]["single_cell"].GetBool());
}
TEST_F(Buffer_repair, SteinerRepairSplitsAliasesAndPreservesOtherPackedBits) {
  graph->get_io()->add_input("guard", 1);
  graph->get_io()->set_bits("guard", 1);
  gu::set_bits(graph->get_input_pin("guard"), 1);
  auto root = gate("sky130_fd_sc_hd__buf_1", "root", graph->get_input_pin("a"));
  auto alias = gu::create_get_mask(*graph, root, 0).get_driver_pin(0);
  for (unsigned i = 0; i < 6; ++i) {
    auto p = gate("sky130_fd_sc_hd__inv_1", "leaf" + std::to_string(i), alias);
    const auto name = i == 0 ? std::string("y") : "y" + std::to_string(i);
    if (i) {
      graph->get_io()->add_output(name, i);
      graph->get_io()->set_bits(name, 1);
    }
    graph->get_output_pin(name).connect_driver(p);
  }
  graph->get_io()->add_output("packed", 6);
  graph->get_io()->set_bits("packed", 2);
  auto concat = gu::create_typed_node(*graph, Ntype_op::Concat);
  auto one = gu::create_const(*graph, *Dlop::create_integer(1));
  concat.create_sink_pin(0).connect_driver(graph->get_input_pin("guard"));
  concat.create_sink_pin(1).connect_driver(one);
  concat.create_sink_pin(2).connect_driver(alias);
  concat.create_sink_pin(3).connect_driver(one);
  auto packed = concat.create_driver_pin(0);
  gu::set_bits(packed, 2);
  gu::set_unsign(packed);
  graph->get_output_pin("packed").connect_driver(packed);
  auto placed = place(*graph, flat, options);
  const auto repaired = repair_buffers(std::move(placed), options, [&](const Result& r) {
    Timing_feedback f;
    f.delay = count(r, "__place_rebuffer") >= 3 ? 5 : count(r, "root") ? 10 : 20;
    f.area = r.floorplan.components.size();
    return f;
  });
  ASSERT_GT(count(repaired.placed, "__place_rebuffer"), 0) << repaired.report;
  const auto evaluate = [&](auto&& self, hhds::Pin_class p, int bit, unsigned pattern, unsigned depth) -> bool {
    if (depth > 512 || p.is_invalid()) {
      throw std::runtime_error("invalid repaired wiring");
    }
    if (p.is_const()) {
      return gu::const_of(p).bit_test(bit);
    }
    auto n = p.get_master_node();
    if (n.is_input_node()) {
      return (pattern >> (p.get_pin_name() == "guard" ? 1 : 0)) & 1;
    }
    const auto input = [&](const char* name, int b) { return self(self, gu::get_driver_of_sink_name(n, name), b, pattern, depth + 1); };
    if (const auto io = n.get_subnode_io()) {
      return input("A", 0) ^ (io->get_name() == "sky130_fd_sc_hd__inv_1");
    }
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask) {
      const auto range = gu::bit_range(n).value();
      if (op == Ntype_op::Get_mask) {
        return input("a", bit + range.first);
      }
      return bit >= range.first && bit < range.second ? input("value", bit - range.first) : input("a", bit);
    }
    if (op == Ntype_op::Concat) {
      for (const auto& lane : gu::concat_lanes(n)) {
        if (bit >= lane.offset && bit < lane.offset + lane.width) {
          return self(self, lane.value, bit - lane.offset, pattern, depth + 1);
        }
      }
    }
    throw std::runtime_error("unexpected repaired Boolean operation");
  };
  for (unsigned pattern = 0; pattern < 4; ++pattern) {
    for (const auto& port : repaired.placed.graph->get_io()->get_output_pin_decls()) {
      const auto p = repaired.placed.graph->get_output_pin(port.name).get_driver_pin();
      if (port.name == "packed") {
        EXPECT_EQ(evaluate(evaluate, p, 0, pattern, 0), bool(pattern & 1));
        EXPECT_EQ(evaluate(evaluate, p, 1, pattern, 0), bool(pattern & 2));
      } else {
        EXPECT_EQ(evaluate(evaluate, p, 0, pattern, 0), !(pattern & 1));
      }
    }
  }
  EXPECT_NE(repaired.report.find("flute_steiner"), std::string::npos);
}
TEST_F(Buffer_repair, BuffersPrimaryInputBusBitsWithoutChangingOtherBits) {
  graph->get_io()->set_bits("a", 2);
  auto a = graph->get_input_pin("a");
  gu::set_bits(a, 2);
  auto bit0 = gu::create_get_mask(*graph, a, 0).get_driver_pin(0);
  auto bit1 = gu::create_get_mask(*graph, a, 1).get_driver_pin(0);
  for (unsigned i = 0; i < 6; ++i) {
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(gate("sky130_fd_sc_hd__inv_1", "leaf" + std::to_string(i), bit0));
  }
  graph->get_io()->add_output("guard", 6);
  graph->get_io()->set_bits("guard", 1);
  graph->get_output_pin("guard").connect_driver(bit1);
  auto initial = place(*graph, flat, options);
  const auto result = repair_buffers(
      std::move(initial), options,
      [&](const Result& trial) {
        auto score = timing(trial);  // real STA verifies every new connection/RC endpoint
        const bool split = count(trial, "__place_rebuffer") > 0;
        score.delay = split ? 1 : 2;
        score.area = split ? 0 : 100;
        score.wns = score.tns = -1;
        score.hold_wns = 0;
        score.violations = 0;
        score.electrical_excess = 0;
        return score;
      },
      Repair_scope::design);
  ASSERT_GT(count(result.placed, "__place_rebuffer"), 0) << result.report;
  const auto value = [&](auto&& self, hhds::Pin_class p, unsigned bit, unsigned pattern, unsigned depth) -> bool {
    if (depth > 512 || p.is_invalid()) {
      throw std::runtime_error("broken bus repair");
    }
    const auto n = p.get_master_node();
    if (n.is_input_node()) {
      return (pattern >> bit) & 1;
    }
    if (const auto io = n.get_subnode_io()) {
      return self(self, n.get_sink_pin("A").get_driver_pin(), 0, pattern, depth + 1) ^ (io->get_name() == "sky130_fd_sc_hd__inv_1");
    }
    if (gu::type_op_of(n) == Ntype_op::Get_mask) {
      return self(self, gu::get_driver_of_sink_name(n, "a"), bit + gu::bit_range(n)->first, pattern, depth + 1);
    }
    throw std::runtime_error("unexpected bus repair operation");
  };
  for (unsigned pattern = 0; pattern < 4; ++pattern) {
    for (const auto& port : result.placed.graph->get_io()->get_output_pin_decls()) {
      EXPECT_EQ(value(value, result.placed.graph->get_output_pin(port.name).get_driver_pin(), 0, pattern, 0),
                port.name == "guard" ? bool(pattern & 2) : !(pattern & 1));
    }
  }
  EXPECT_EQ(count(Result{.graph = graph}, "__place_rebuffer"), 0);
  check_legality(physical::read_lef(options.lefs), result.placed.floorplan);
}
TEST_F(Buffer_repair, HealthyCharacterizedStateOutputDoesNotRequestAFanoutTree) {
  std::ifstream input(options.liberty);
  std::string lib{std::istreambuf_iterator<char>(input), {}};
  const auto begin = lib.find("cell (\"sky130_fd_sc_hd__buf_1\") {");
  ASSERT_NE(begin, std::string::npos);
  const auto open = lib.find('{', begin);
  size_t end = open + 1;
  int depth = 1;
  for (; end < lib.size() && depth; ++end) {
    depth += (lib[end] == '{') - (lib[end] == '}');
  }
  ASSERT_EQ(depth, 0);
  auto cell = lib.substr(open + 1, end - open - 2);
  // A one-pin state element (data and clock share A) reuses this small LEF.
  // Synthetic timing below isolates eligibility; it is not a clock model test.
  cell = std::regex_replace(cell, std::regex(R"rx(function\s*:\s*"\(A\)")rx"), "function : \"IQ\"");
  const std::string master = "test__buf_state";
  lib.insert(lib.rfind('}'), "cell (\"" + master + "\") {ff(IQ,IQN) {next_state : \"A\"; clocked_on : \"A\";}\n" + cell + "}\n");
  std::filesystem::create_directories(options.output_dir);
  options.liberty = options.output_dir + "/state.lib";
  std::ofstream(options.liberty) << lib;
  std::ifstream lef_input(options.lefs.back());
  std::string lef{std::istreambuf_iterator<char>(lef_input), {}};
  const std::string original = "sky130_fd_sc_hd__buf_1";
  const auto macro_begin = lef.find("MACRO " + original);
  const auto macro_end = lef.find("END " + original, macro_begin) + 4 + original.size();
  auto macro = lef.substr(macro_begin, macro_end - macro_begin);
  for (size_t at = macro.find(original); at != std::string::npos; at = macro.find(original, at + master.size())) {
    macro.replace(at, original.size(), master);
  }
  options.lefs.push_back(options.output_dir + "/state.lef");
  std::ofstream(options.lefs.back()) << "VERSION 5.8 ;\n" << macro << "\nEND LIBRARY\n";
  auto root = gate(master, "state", graph->get_input_pin("a"));
  for (unsigned i = 0; i < 6; ++i) {
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(root);
  }
  auto initial = place(*graph, flat, options);
  const auto evaluate = [&](const Result& state) {
    Timing_feedback f;
    f.delay = 1;
    f.area = state.floorplan.components.size();
    f.wns = 100;
    f.tns = 0;
    for (const auto& net : state.parasitics->nets) {
      for (const auto& point : net.nodes) {
        if (point.pin.empty()) {
          continue;
        }
        auto& pin = f.pin(point.pin);
        pin.slack = 100;
        pin.slew = .001;
        pin.load_ff = .01;
        pin.capacitance_ff = .01;
      }
    }
    return f;
  };
  const auto result = repair_buffers(initial, options, evaluate, Repair_scope::forest);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_TRUE(report.IsObject()) << result.report;
  EXPECT_TRUE(report["trials"].Empty()) << result.report;
  EXPECT_EQ(count(result.placed, "__place_rebuffer"), 0);
  const auto stressed = repair_buffers(
      initial, options,
      [&](const Result& r) {
        auto f = evaluate(r);
        f.at_pin("state:X").slew = 1e6;
        f.violations = 1;
        return f;
      },
      Repair_scope::forest);
  report.Parse(stressed.report.c_str());
  EXPECT_FALSE(report["trials"].Empty()) << stressed.report;
}
TEST_F(Buffer_repair, FanoutLimitSplitsAWidePortNetWhateverTheSetupEstimate) {
  // An input port driving 12 gates: healthy timing, yet the fanout limit (6 sinks) splits the port net into
  // clusters of at most 3, and keeps the split although every trial estimates a much worse setup WNS.
  for (unsigned i = 0; i < 12; ++i) {
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(gate("sky130_fd_sc_hd__inv_1", "sink" + std::to_string(i), graph->get_input_pin("a")));
  }
  auto initial = place(*graph, flat, options);
  const auto evaluate = [&](const Result& trial) {
    auto score = timing(trial);
    score.wns = count(trial, "__place_rebuffer") ? -1e6 : 100.0;
    score.for_each_pin([&](const auto& name, const auto&) {
      auto& pin = score.at_pin(name);
      pin.slack = 1;
      pin.slew = .001;
      pin.load_ff = .01;
    });
    return score;
  };
  const auto off = repair_buffers(initial, options, evaluate, Repair_scope::forest);
  EXPECT_EQ(count(off.placed, "__place_rebuffer"), 0) << off.report;
  // The length limit can select the same net independently of fanout. Shorter
  // nets and nets already within a cluster keep their original connections.
  const auto input = std::ranges::find_if(initial.parasitics->nets, [](const auto& net) { return net.driver == "a"; });
  ASSERT_NE(input, initial.parasitics->nets.end());
  ASSERT_GT(input->wire_length_um, 0);
  options.repair_split_wire_um = input->wire_length_um;
  options.repair_fanout_cluster = 3;
  const auto at_limit = repair_buffers(initial, options, evaluate, Repair_scope::forest);
  EXPECT_EQ(count(at_limit.placed, "__place_rebuffer"), 0) << at_limit.report;
  options.repair_split_wire_um = input->wire_length_um / 2;
  const auto long_net = repair_buffers(initial, options, evaluate, Repair_scope::forest);
  EXPECT_GT(count(long_net.placed, "__place_rebuffer"), 0) << long_net.report;
  equivalent(long_net.placed);
  options.repair_split_wire_um = 0;
  options.repair_fanout_limit = 6;
  const auto on = repair_buffers(initial, options, evaluate, Repair_scope::forest);
  EXPECT_GT(count(on.placed, "__place_rebuffer"), 0) << on.report;
  for (const auto& net : on.placed.parasitics->nets) {
    const auto sinks = std::count_if(net.nodes.begin(), net.nodes.end(), [](const auto& p) { return !p.pin.empty(); }) - 1;
    EXPECT_LE(sinks, 6) << net.driver;
  }
  equivalent(on.placed);
}
TEST_F(Buffer_repair, HealthyPositiveSlackGateDoesNotGetAnArtificialFanoutFourTree) {
  auto root = gate("sky130_fd_sc_hd__inv_1", "driver", graph->get_input_pin("a"));
  for (unsigned i = 0; i < 6; ++i) {
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(root);
  }
  auto initial = place(*graph, flat, options);
  auto result = repair_buffers(
      std::move(initial), options,
      [&](const Result& trial) {
        auto score = timing(trial);
        score.for_each_pin([&](const auto& name, const auto&) {
          auto& pin = score.at_pin(name);
          pin.slack = 1;
          pin.slew = .001;
          pin.load_ff = .01;
        });
        return score;
      },
      Repair_scope::design);
  EXPECT_EQ(count(result.placed, "__place_rebuffer"), 0) << result.report;
  // Rejected-by-STA trials also leave no buffer behind: no tree may even be proposed.
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  ASSERT_TRUE(report.IsObject()) << result.report;
  for (const auto& trial : report["trials"].GetArray()) {
    EXPECT_FALSE(trial.HasMember("action") && std::string(trial["action"].GetString()) == "forest_sweep") << result.report;
  }
  equivalent(result.placed);
}
TEST_F(Buffer_repair, KeepsDistributionForksWhileRemovingLinearBufferChains) {
  auto root = gate("sky130_fd_sc_hd__inv_1", "driver", graph->get_input_pin("a"));
  auto chain = gate("sky130_fd_sc_hd__buf_1", "old_linear", root);
  auto fork = gate("sky130_fd_sc_hd__buf_1", "distribution_fork", chain);
  for (unsigned i = 0; i < 6; ++i) {
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(gate("sky130_fd_sc_hd__buf_1", "leaf_chain" + std::to_string(i), fork));
  }
  auto original = place(*graph, flat, options);
  const auto result = repair_buffers(
      std::move(original), options,
      [&](const Result& trial) {
        auto score = timing(trial);
        score.delay = count(trial, "old_linear") ? 2 : 1;
        score.area = count(trial, "leaf_chain");
        score.wns = score.tns = -1;
        score.hold_wns = 0;
        score.violations = 0;
        score.electrical_excess = 0;
        return score;
      },
      Repair_scope::design);
  EXPECT_EQ(count(result.placed, "old_linear"), 0) << result.report;
  EXPECT_EQ(count(result.placed, "leaf_chain"), 0) << result.report;
  EXPECT_EQ(count(result.placed, "distribution_fork"), 1) << result.report;
  equivalent(result.placed);
  check_legality(physical::read_lef(options.lefs), result.placed.floorplan);
}
TEST_F(Buffer_repair, RepairsDownstreamForestOfFixedMacroWithoutMovingIt) {
  std::filesystem::create_directories(options.output_dir);
  std::ifstream input(options.lefs.back());
  std::string lef{std::istreambuf_iterator<char>(input), {}};
  const auto start = lef.find("MACRO sky130_fd_sc_hd__inv_1\n"), klass = lef.find("CLASS CORE", start);
  ASSERT_NE(start, std::string::npos);
  ASSERT_NE(klass, std::string::npos);
  lef.replace(klass, std::string("CLASS CORE").size(), "CLASS BLOCK");
  options.lefs.back() = options.output_dir + "/macro.lef";
  std::ofstream(options.lefs.back()) << lef;
  auto root = gate("sky130_fd_sc_hd__inv_1", "macro", graph->get_input_pin("a"));
  for (unsigned i = 0; i < 6; ++i) {
    const auto port = i ? "y" + std::to_string(i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(gate("sky130_fd_sc_hd__buf_1", "old_buffer" + std::to_string(i), root));
  }
  const auto original = place(*graph, flat, options);
  auto frame = std::make_shared<physical::Floorplan>(original.floorplan);
  Ann_place macro_position;
  for (auto& cell : frame->components) {
    if (cell.name == "macro") {
      cell.place.status = Ann_place::Status::FIXED;
      macro_position = cell.place;
    }
  }
  options.previous = frame;
  hhds::GraphLibrary fixed_owner;
  auto fixed_placement = place(*graph, fixed_owner, options);
  const auto result = repair_buffers(
      std::move(fixed_placement), options,
      [&](const Result& trial) {
        auto score = timing(trial);
        const bool split = count(trial, "__place_rebuffer") > 0;
        score.delay = split ? 1 : 2;
        score.area = split ? 0 : 100;
        score.wns = score.tns = -1;
        score.hold_wns = 0;
        score.violations = 0;
        score.electrical_excess = 0;
        return score;
      },
      Repair_scope::design);
  ASSERT_GT(count(result.placed, "__place_rebuffer"), 0) << result.report;
  EXPECT_EQ(count(result.placed, "old_buffer"), 0);
  for (const auto& cell : result.placed.floorplan.components) {
    if (cell.name == "macro") {
      EXPECT_EQ(cell.place, macro_position);
    }
  }
  equivalent(result.placed);
  check_legality(physical::read_lef(options.lefs), result.placed.floorplan);
  options.density = .5;
  options.terminal_legalize_options.padding_sites = 0;
  options.terminal_legalize_options.critical_fraction = 0;
  const auto finalized = finalize_placement(result.placed, options, [&](const Result& state) { return timing(state); });
  EXPECT_EQ(count(finalized.placed, "__place_rebuffer"), count(result.placed, "__place_rebuffer"));
  EXPECT_EQ(finalized.placed.floorplan.components.size(), result.placed.floorplan.components.size());
  for (const auto& cell : finalized.placed.floorplan.components) {
    if (cell.name == "macro") {
      EXPECT_EQ(cell.place, macro_position);
    }
  }
  EXPECT_TRUE(std::filesystem::exists(options.output_dir + "/final/terminal_legalize.json"));
  equivalent(finalized.placed);
  check_legality(physical::read_lef(options.lefs), finalized.placed.floorplan);
}
TEST_F(Buffer_repair, BuffersEveryBitOfFixedMacroOutput) {
  std::filesystem::create_directories(options.output_dir);
  options.lefs.push_back(options.output_dir + "/bus_macro.lef");
  std::ofstream lef(options.lefs.back());
  lef << "VERSION 5.8 ;\nMACRO BUS_SOURCE\n CLASS BLOCK ;\n ORIGIN 0 0 ;\n SIZE 10 BY 10 ;\n SYMMETRY X Y ;\n";
  for (unsigned bit = 0; bit < 2; ++bit) {
    for (const auto& pin : {std::string("D"), std::string("Q")}) {
      lef << " PIN " << pin << '[' << bit << "]\n DIRECTION " << (pin == "D" ? "INPUT" : "OUTPUT") << " ;\n PORT\n LAYER li1 ;\n RECT " << bit + 1 << " 1 "
          << bit + 1.1 << " 1.1 ;\n END\n END " << pin << '[' << bit << "]\n";
    }
  }
  lef << "END BUS_SOURCE\nEND LIBRARY\n";
  lef.close();
  graph->get_io()->set_bits("a", 2);
  auto a = graph->get_input_pin("a");
  gu::set_bits(a, 2);
  auto io = source.create_io("BUS_SOURCE");
  io->add_input("D", 0);
  io->add_output("Q", 0);
  io->set_bits("D", 2);
  io->set_bits("Q", 2);
  auto macro = gu::create_typed_node(*graph, Ntype_op::Sub);
  macro.set_subnode(io);
  macro.set_name("macro");
  macro.create_sink_pin("D").connect_driver(a);
  auto q = macro.create_driver_pin("Q");
  gu::set_bits(q, 2);
  for (unsigned bit = 0; bit < 2; ++bit) {
    for (unsigned leaf = 0; leaf < 6; ++leaf) {
      const auto port = bit == 0 && leaf == 0 ? std::string("y") : "y" + std::to_string(bit) + "_" + std::to_string(leaf);
      if (port != "y") {
        graph->get_io()->add_output(port, 1 + bit * 6 + leaf);
        graph->get_io()->set_bits(port, 1);
      }
      const auto value = gu::create_get_mask(*graph, q, bit).get_driver_pin(0);
      graph->get_output_pin(port).connect_driver(gate("sky130_fd_sc_hd__inv_1", "leaf" + std::to_string(bit) + "_" + std::to_string(leaf), value));
    }
  }
  const auto first = place(*graph, flat, options);
  auto frame = std::make_shared<physical::Floorplan>(first.floorplan);
  Ann_place fixed_position;
  for (auto& cell : frame->components) {
    if (cell.name == "macro") {
      cell.place.status = Ann_place::Status::FIXED;
      fixed_position = cell.place;
    }
  }
  options.previous = frame;
  hhds::GraphLibrary fixed_owner;
  auto fixed = place(*graph, fixed_owner, options);
  // Macro spacing stays requested; the placed-repair API propagates only the
  // smaller CORE exclusion to its edited-cell legalization.
  options.halo_x = options.halo_y = 2.72;
  options.cell_halo = std::pair{0., 0.};
  const auto repaired = repair_buffers(
      std::move(fixed), options,
      [&](const Result& trial) {
        Timing_feedback score;
        if (count(trial, "__place_rebuffer")) {
          rapidjson::Document placement_qor;
          placement_qor.Parse(trial.qor.c_str());
          EXPECT_TRUE(placement_qor["cell_halo"]["active"].GetBool());
          EXPECT_EQ(placement_qor["halo"]["x_um"].GetDouble(), 0);
          EXPECT_EQ(placement_qor["macro_halo"]["x_um"].GetDouble(), 2.72);
        }
        score.delay = count(trial, "__place_rebuffer") ? 1 : 2;
        score.area = count(trial, "__place_rebuffer") ? 0 : 100;
        for (const auto& [name, xy] : trial.pin_locations) {
          (void)xy;
          auto& pin = score.pin(name);
          pin.capacitance_ff = 1;
          pin.required = 1;
        }
        return score;
      },
      Repair_scope::design);
  ASSERT_GE(count(repaired.placed, "__place_rebuffer"), 2) << repaired.report;
  bool through_buffer = false;
  std::set<unsigned> buffered_bits;
  const auto value = [&](auto&& self, hhds::Pin_class p, unsigned bit, unsigned pattern, unsigned depth) -> bool {
    if (depth > 512 || p.is_invalid()) {
      throw std::runtime_error("broken macro bus repair");
    }
    const auto n = p.get_master_node();
    if (const auto cell = n.get_subnode_io()) {
      if (cell->get_name() == "BUS_SOURCE") {
        if (through_buffer) {
          buffered_bits.insert(bit);
        }
        return (pattern >> bit) & 1;
      }
      through_buffer |= n.get_name().starts_with("__place_rebuffer");
      return self(self, n.get_sink_pin("A").get_driver_pin(), 0, pattern, depth + 1) ^ (cell->get_name() == "sky130_fd_sc_hd__inv_1");
    }
    if (gu::type_op_of(n) == Ntype_op::Get_mask) {
      return self(self, gu::get_driver_of_sink_name(n, "a"), bit + gu::bit_range(n)->first, pattern, depth + 1);
    }
    throw std::runtime_error("unexpected macro bus repair operation");
  };
  for (unsigned pattern = 0; pattern < 4; ++pattern) {
    for (const auto& port : repaired.placed.graph->get_io()->get_output_pin_decls()) {
      const auto bit = port.name.starts_with("y1_") ? 1u : 0u;
      through_buffer = false;
      EXPECT_EQ(value(value, repaired.placed.graph->get_output_pin(port.name).get_driver_pin(), 0, pattern, 0), !((pattern >> bit) & 1));
    }
  }
  EXPECT_EQ(buffered_bits, (std::set<unsigned>{0, 1}));
  for (const auto& cell : repaired.placed.floorplan.components) {
    if (cell.name == "macro") {
      EXPECT_EQ(cell.place, fixed_position);
    }
  }
  check_legality(physical::read_lef(options.lefs), repaired.placed.floorplan);
}
TEST_F(Buffer_repair, ElectricalSizingDoesNotSpendTrialsDownsizingHealthyNeighbors) {
  add_allowed_buffer_variant();
  const auto from = std::string("sky130_fd_sc_hd__buf_1");
  const auto to = std::string("sky130_fd_sc_hd__buf_2");
  const auto healthy = gate(from, "healthy", graph->get_input_pin("a"));
  const auto stressed = gate(from, "stressed", graph->get_input_pin("a"));
  graph->get_output_pin("y").connect_driver(healthy);
  graph->get_io()->add_output("z", 1);
  graph->get_io()->set_bits("z", 1);
  graph->get_output_pin("z").connect_driver(stressed);
  // Healthy neighbors stay out of repair even when another path misses setup.
  for (const double setup_wns : {100.0, -100.0}) {
    hhds::GraphLibrary placement_owner;
    auto placed = place(*graph, placement_owner, options);
    unsigned evaluations = 0;
    const auto repaired = repair_buffers(
        std::move(placed), options,
        [&](const Result& state) {
          ++evaluations;
          bool fixed_stress = false;
          for (const auto& cell : state.floorplan.components) {
            if (cell.name == "stressed") {
              fixed_stress = cell.macro == to;
            }
          }
          Timing_feedback feedback;
          feedback.delay = 10;
          feedback.area = 10;
          feedback.wns = setup_wns;
          feedback.time_unit_ps = 1;
          feedback.electrical_pin_feedback = true;
          feedback.violations = fixed_stress ? 0 : 1;
          feedback.electrical_excess = fixed_stress ? 0 : 1;
          for (const auto* name : {"healthy:X", "stressed:X"}) {
            auto& pin = feedback.pin(name);
            pin.slack = 10000;
            pin.slew = 1;
            pin.load_ff = std::string_view(name) == "stressed:X" ? 10000 : 1;
            if (std::string_view(name) == "stressed:X") {
              pin.violations = feedback.violations;
              pin.electrical_excess = feedback.electrical_excess;
            }
          }
          return feedback;
        },
        Repair_scope::sizing);
    EXPECT_EQ(evaluations, 2U);
    for (const auto& cell : repaired.placed.floorplan.components) {
      if (cell.name == "healthy") {
        EXPECT_EQ(cell.macro, from);
      }
      if (cell.name == "stressed") {
        EXPECT_EQ(cell.macro, to);
      }
    }
    equivalent(repaired.placed, 0);
  }
}

TEST_F(Buffer_repair, ElectricalForestRepairSkipsHealthyBufferChains) {
  auto root = gate("sky130_fd_sc_hd__inv_1", "root", graph->get_input_pin("a"));
  auto first = gate("sky130_fd_sc_hd__buf_1", "first", root);
  auto second = gate("sky130_fd_sc_hd__buf_1", "second", first);
  graph->get_output_pin("y").connect_driver(second);
  // Healthy neighbors stay out of repair even when another path misses setup.
  for (const double setup_wns : {100.0, -100.0}) {
    hhds::GraphLibrary placement_owner;
    auto placed = place(*graph, placement_owner, options);
    const auto identity = placed.parasitics->identity;
    unsigned evaluations = 0;
    const auto repaired = repair_buffers(
        std::move(placed), options,
        [&](const Result& state) {
          ++evaluations;
          Timing_feedback feedback;
          feedback.delay = 10;
          feedback.area = 10;
          feedback.wns = setup_wns;
          feedback.time_unit_ps = 1;
          feedback.electrical_pin_feedback = true;
          // An unrelated/unrepairable electrical violation keeps the repair stage
          // active, but does not justify collapsing a healthy buffer forest.
          feedback.violations = 1;
          feedback.electrical_excess = 1;
          for (const auto& net : state.parasitics->nets) {
            for (const auto& point : net.nodes) {
              if (point.pin.empty()) {
                continue;
              }
              auto& pin = feedback.pin(point.pin);
              pin.slack = 100;
              pin.slew = 1;
              pin.load_ff = 1;
            }
          }
          return feedback;
        },
        Repair_scope::design);
    if (setup_wns >= 0) {
      EXPECT_EQ(evaluations, 1U);
    }
    rapidjson::Document report;
    report.Parse(repaired.report.c_str());
    EXPECT_EQ(report["recovery_attempts"].GetUint(), 0U);
    for (const auto& trial : report["trials"].GetArray()) {
      EXPECT_STREQ(trial["action"].GetString(), "forest_sweep");
    }
    EXPECT_EQ(repaired.placed.parasitics->identity, identity);
    EXPECT_EQ(count(repaired.placed, "first"), 1U);
    EXPECT_EQ(count(repaired.placed, "second"), 1U);
  }
}

TEST_F(Buffer_repair, UnchangedForestDoesNotRepeatCompletedSizing) {
  add_allowed_buffer_variant();
  const auto from = std::string("sky130_fd_sc_hd__buf_1");
  graph->get_output_pin("y").connect_driver(gate(from, "stressed", graph->get_input_pin("a")));
  auto placed = place(*graph, flat, options);
  unsigned sizing_trials = 0;
  const auto evaluate = [&](const Result& state) {
    Timing_feedback feedback;
    feedback.delay = 10;
    feedback.area = 10;
    feedback.wns = 100;
    feedback.time_unit_ps = 1;
    feedback.electrical_pin_feedback = true;
    feedback.violations = 1;
    feedback.electrical_excess = 1;
    auto& pin = feedback.pin("stressed:X");
    pin.slack = 10000;
    pin.slew = 1;
    pin.load_ff = 10000;
    pin.violations = 1;
    pin.electrical_excess = 1;
    for (const auto& cell : state.floorplan.components) {
      if (cell.name == "stressed" && cell.macro != from) {
        ++sizing_trials;
      }
    }
    // All proposed edits fail to improve the measured violation.
    return feedback;
  };
  auto sized = repair_buffers(std::move(placed), options, evaluate, Repair_scope::sizing);
  ASSERT_GT(sizing_trials, 0U);
  const auto completed_trials = sizing_trials;
  auto repaired = repair_buffers(std::move(sized.placed), options, evaluate, Repair_scope::design_after_sizing, std::move(sized.timing));
  EXPECT_EQ(sizing_trials, completed_trials);
  rapidjson::Document report;
  report.Parse(repaired.report.c_str());
  EXPECT_EQ(report["accepted"].GetUint(), 0U);
  EXPECT_TRUE(report["sizing_reused"].GetBool());
  equivalent(repaired.placed, 0);
}

TEST_F(Buffer_repair, ResizesAcrossEquivalentDriveCellsAndKeepsPortConnectivity) {
  const auto read = [](const std::string& path) {
    std::ifstream input(path);
    return std::string{std::istreambuf_iterator<char>(input), {}};
  };
  std::filesystem::create_directories(options.output_dir);
  const std::string from = "sky130_fd_sc_hd__buf_1", to = "sky130_fd_sc_hd__buf_2";
  auto lib = read(options.liberty);
  const auto start = lib.find("cell (\"" + from + "\")");
  ASSERT_NE(start, std::string::npos);
  auto end = lib.find('{', start);
  int depth = 1;
  for (++end; depth && end < lib.size(); ++end) {
    if (lib[end] == '{') {
      ++depth;
    } else if (lib[end] == '}') {
      --depth;
    }
  }
  auto cell = lib.substr(start, end - start);
  cell.replace(cell.find(from), from.size(), to);
  cell = std::regex_replace(cell, std::regex(R"(area\s*:\s*[0-9.]+)"), "area : 7.5072");
  lib.insert(lib.rfind('}'), cell);
  options.liberty = options.output_dir + "/sizing.lib";
  std::ofstream(options.liberty) << lib;
  auto lef = read(options.lefs.back());
  const auto begin = lef.find("MACRO " + from);
  const auto finish = lef.find("END " + from, begin) + 4 + from.size();
  auto macro = lef.substr(begin, finish - begin);
  for (size_t pos = macro.find(from); pos != std::string::npos; pos = macro.find(from, pos + to.size())) {
    macro.replace(pos, from.size(), to);
  }
  macro = std::regex_replace(macro, std::regex(R"(SIZE\s+[0-9.]+)"), "SIZE 2.760");
  options.lefs.push_back(options.output_dir + "/sizing.lef");
  std::ofstream(options.lefs.back()) << "VERSION 5.8 ;\n" << macro << "\nEND LIBRARY\n";
  auto b = gate(from, "b", graph->get_input_pin("a"));
  auto p = gate("sky130_fd_sc_hd__inv_1", "invert", b);
  graph->get_output_pin("y").connect_driver(p);
  auto placed = place(*graph, flat, options);
  const auto repaired = repair_buffers(std::move(placed), options, [&](const Result& r) {
    Timing_feedback f;
    f.delay = 20;
    f.area = 1;
    for (const auto& c : r.floorplan.components) {
      if (c.name == "b") {
        f.delay = c.macro == to ? 5 : 10;
        f.area = c.macro == to ? 2 : 1;
      }
    }
    return f;
  });
  bool resized = false;
  for (const auto& c : repaired.placed.floorplan.components) {
    if (c.name == "b") {
      EXPECT_EQ(c.macro, to);
      EXPECT_EQ(c.place.width, 2760);
      resized = true;
    }
  }
  EXPECT_TRUE(resized);
  equivalent(repaired.placed);
}
TEST_F(Buffer_repair, SizesMultiInputLogicAndRejectsSameFootprintWrongFunction) {
  const auto read = [](const std::string& path) {
    std::ifstream input(path);
    return std::string{std::istreambuf_iterator<char>(input), {}};
  };
  std::filesystem::create_directories(options.output_dir);
  const std::string from = "sky130_fd_sc_hd__nand2_1", to = "sky130_fd_sc_hd__nand2_2", wrong = "nand_wrong";
  auto lib = read(options.liberty);
  const auto start = lib.find("cell (\"" + from + "\")");
  ASSERT_NE(start, std::string::npos);
  auto end = lib.find('{', start);
  int depth = 1;
  for (++end; depth && end < lib.size(); ++end) {
    if (lib[end] == '{') {
      ++depth;
    } else if (lib[end] == '}') {
      --depth;
    }
  }
  const auto original = lib.substr(start, end - start);
  auto cell = original;
  cell.replace(cell.find(from), from.size(), to);
  lib.insert(lib.rfind('}'), cell);
  cell = original;
  cell.replace(cell.find(from), from.size(), wrong);
  cell = std::regex_replace(cell, std::regex(R"(function\s*:\s*"[^"]*")"), "function : \"A & B\"");
  lib.insert(lib.rfind('}'), cell);
  options.liberty = options.output_dir + "/logic.lib";
  std::ofstream(options.liberty) << lib;
  const auto lef = read(options.lefs.back());
  const auto begin = lef.find("MACRO " + from);
  const auto finish = lef.find("END " + from, begin) + 4 + from.size();
  options.lefs.push_back(options.output_dir + "/logic.lef");
  std::ofstream extra(options.lefs.back());
  extra << "VERSION 5.8 ;\n";
  for (const auto& master : {to, wrong}) {
    auto macro = lef.substr(begin, finish - begin);
    for (size_t pos = macro.find(from); pos != std::string::npos; pos = macro.find(from, pos + master.size())) {
      macro.replace(pos, from.size(), master);
    }
    extra << macro << '\n';
  }
  extra << "END LIBRARY\n";
  extra.close();
  graph->get_io()->add_input("b", 1);
  graph->get_io()->set_bits("b", 1);
  gu::set_bits(graph->get_input_pin("b"), 1);
  auto io = source.create_io(from);
  io->add_input("A", 7);
  io->add_input("B", 3);
  io->add_output("Y", 9);
  for (const auto& name : {"A", "B", "Y"}) {
    io->set_bits(name, 1);
  }
  auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
  n.set_subnode(io);
  n.set_name("logic");
  n.create_sink_pin("A").connect_driver(graph->get_input_pin("a"));
  n.create_sink_pin("B").connect_driver(graph->get_input_pin("b"));
  auto out = n.create_driver_pin("Y");
  gu::set_bits(out, 1);
  graph->get_output_pin("y").connect_driver(out);
  auto placed = place(*graph, flat, options);
  bool invalid_trial = false;
  const auto repaired = repair_buffers(std::move(placed), options, [&](const Result& r) {
    Timing_feedback f;
    f.delay = 10;
    f.area = 1;
    for (const auto& c : r.floorplan.components) {
      invalid_trial |= c.macro == wrong;
      if (c.macro == to) {
        f.delay = 5;
      }
    }
    return f;
  });
  EXPECT_FALSE(invalid_trial);
  auto driver = repaired.placed.graph->get_output_pin("y").get_driver_pin();
  auto resized = driver.get_master_node();
  ASSERT_EQ(resized.get_subnode_io()->get_name(), to);
  EXPECT_EQ(resized.get_sink_pin("A").get_driver_pin().get_pin_name(), "a");
  EXPECT_EQ(resized.get_sink_pin("B").get_driver_pin().get_pin_name(), "b");
  const auto cells = liberty::scan_comb_cells(options.liberty);
  for (const auto& c : cells) {
    if (c.name == to) {
      const auto truth = liberty::cell_truth(c);
      ASSERT_TRUE(truth);
      for (unsigned bits = 0; bits < 4; ++bits) {
        EXPECT_EQ((*truth >> bits) & 1, bits != 3);
      }
    }
  }
}
TEST_F(Buffer_repair, ProvedConeResynthesisPreservesSideOutputsAndImprovesRealTiming) {
  // y = ~a through five inverters while side = i0 = ~a: a proved mapping can
  // drop the redundant stages even with the IO pins kept where they are.
  auto first = gate("sky130_fd_sc_hd__inv_1", "i0", graph->get_input_pin("a"));
  auto p = first;
  for (unsigned i = 1; i < 5; ++i) {
    p = gate("sky130_fd_sc_hd__inv_1", "i" + std::to_string(i), p);
  }
  graph->get_output_pin("y").connect_driver(p);
  graph->get_io()->add_output("side", 1);
  graph->get_io()->set_bits("side", 1);
  graph->get_output_pin("side").connect_driver(first);
  auto placed = place(*graph, flat, options);
  const auto before = timing(placed);
  ASSERT_TRUE(synth::has_cone_provider("abc"));
  bool side_cut = false;
  const auto result = resynthesize_cones(
      std::move(placed), options, [&](const Result& r) { return timing(r); },
      [&](const synth::Lnet& logic, const synth::Cone_boundary& boundary, const std::string& lib) {
        side_cut |= logic.outputs().size() == 2;
        EXPECT_EQ(logic.inputs().size(), boundary.inputs.size());
        for (const auto& in : boundary.inputs) {
          EXPECT_GE(in.arrival_ps, 0);
          EXPECT_GE(in.slew_ps, 0);
        }
        for (const auto& out : boundary.outputs) {
          EXPECT_GE(out.load_ff, 0);
          EXPECT_GT(out.required_ps, 0);
        }
        return synth::map_cone("abc", logic, boundary, lib);
      });
  SCOPED_TRACE(result.report);
  EXPECT_TRUE(side_cut);
  EXPECT_LT(timing(result.placed).delay, before.delay);
  EXPECT_GT(count(result.placed, "__place_resynth"), 0);
  equivalent(result.placed);
  rapidjson::Document report;
  report.Parse(result.report.c_str());
  EXPECT_GT(report["accepted"].GetUint(), 0);
  bool proved = false;
  for (const auto& trial : report["trials"].GetArray()) {
    if (trial.HasMember("proof")) {
      proved = true;
      EXPECT_EQ(trial["assignments"].GetUint(), 2);
    }
  }
  EXPECT_TRUE(proved);
}
TEST_F(Buffer_repair, ConeProofRejectsIncorrectSideOutputBeforePlacementOrTiming) {
  auto first = gate("sky130_fd_sc_hd__inv_1", "i0", graph->get_input_pin("a"));
  auto p = gate("sky130_fd_sc_hd__inv_1", "i1", first);
  p = gate("sky130_fd_sc_hd__inv_1", "i2", p);
  graph->get_output_pin("y").connect_driver(p);
  graph->get_io()->add_output("side", 1);
  graph->get_io()->set_bits("side", 1);
  graph->get_output_pin("side").connect_driver(first);
  auto placed = place(*graph, flat, options);
  const auto identity = placed.parasitics->identity;
  unsigned evaluations = 0;
  const auto result = resynthesize_cones(
      std::move(placed), options,
      [&](const Result& r) {
        ++evaluations;
        return timing(r);
      },
      [&](const synth::Lnet& logic, const synth::Cone_boundary& boundary, const std::string& lib) {
        auto mapping = synth::map_cone("abc", logic, boundary, lib);
        if (mapping) {
          mapping->netlist.outputs.front() = mapping->netlist.sources.front();
        }
        return mapping;
      });
  SCOPED_TRACE(result.report);
  EXPECT_EQ(evaluations, 1);
  EXPECT_EQ(result.placed.parasitics->identity, identity);
  EXPECT_TRUE(result.libraries.empty());
  EXPECT_NE(result.report.find("REFUTED"), std::string::npos);
  equivalent(result.placed);
}
TEST_F(Buffer_repair, ProvedConeTimingRegressionRestoresOriginalPlacement) {
  auto p = graph->get_input_pin("a");
  for (unsigned i = 0; i < 3; ++i) {
    p = gate("sky130_fd_sc_hd__inv_1", "i" + std::to_string(i), p);
  }
  graph->get_output_pin("y").connect_driver(p);
  auto placed = place(*graph, flat, options);
  const auto identity = placed.parasitics->identity;
  const auto components = placed.floorplan.components;
  unsigned evaluations = 0;
  const auto result = resynthesize_cones(
      std::move(placed), options,
      [&](const Result& r) {
        auto f = timing(r);
        f.delay = evaluations++ ? 100 : 1;
        return f;
      },
      [](const auto& logic, const auto& boundary, const auto& lib) { return synth::map_cone("abc", logic, boundary, lib); });
  SCOPED_TRACE(result.report);
  EXPECT_GT(evaluations, 1);
  EXPECT_EQ(result.placed.parasitics->identity, identity);
  EXPECT_EQ(result.placed.floorplan.components, components);
  EXPECT_TRUE(result.libraries.empty());
  equivalent(result.placed);
}
TEST_F(Buffer_repair, RejectsAllDegradationsWithoutChangingThePlacedGraph) {
  auto b = gate("sky130_fd_sc_hd__buf_1", "b", graph->get_input_pin("a"));
  auto p = gate("sky130_fd_sc_hd__inv_1", "invert", b);
  graph->get_output_pin("y").connect_driver(p);
  auto placed = place(*graph, flat, options);
  const auto identity = placed.parasitics->identity;
  const auto components = placed.floorplan.components;
  const auto repaired = repair_buffers(std::move(placed), options, [&](const Result& r) {
    Timing_feedback f;
    f.delay = count(r, "b") ? 1 : 2;
    f.area = r.floorplan.components.size();
    return f;
  });
  EXPECT_EQ(repaired.placed.parasitics->identity, identity);
  EXPECT_EQ(repaired.placed.floorplan.components, components);
  EXPECT_TRUE(repaired.libraries.empty());
  equivalent(repaired.placed);
}

TEST_F(Buffer_repair, GlobalRealizationSizesDriverAndRetiresOnlyLegalBranches) {
  add_allowed_buffer_variant();
  const std::string small = "sky130_fd_sc_hd__buf_1", large = "sky130_fd_sc_hd__buf_2";
  auto root = gate(small, "root", graph->get_input_pin("a"));
  root.get_master_node().attr(attrs::synth_region_id).set(7);
  for (unsigned i = 0; i < 4; ++i) {
    const auto port = i ? std::format("out{}", i) : "y";
    if (i) {
      graph->get_io()->add_output(port, i);
      graph->get_io()->set_bits(port, 1);
    }
    graph->get_output_pin(port).connect_driver(gate("sky130_fd_sc_hd__inv_1", std::format("read{}", i), root));
  }
  options.utilization = .2;
  auto placed = place(*graph, flat, options);
  options.virtual_buffers = options.buffers_after_gr = options.realizing_buffers = options.plan_global_buffers = true;
  options.virtual_buffer_fanout = 4;
  options.legroute_options.tile_rows = 8;
  options.legroute_options.retained_tile_width = 20000;
  placed.buffer_plan = std::make_shared<gcell::Hints>(global_route_hints(placed.floorplan, options));
  auto& plan = placed.buffer_plan->buffers["root:X"];
  plan.master = small;
  plan.instances = {"branch"};
  plan.sinks = {"read0:A", "read1:A", "read2:A", "read3:A"};
  plan.topology.root = {-1, 3};
  plan.topology.branches = {
      {0, {0, 1, 2}}
  };
  for (const std::string_view policy : {"cap", "hold", "upstream", "overload", "accept"}) {
    SCOPED_TRACE(policy);
    const bool overloaded = policy == "overload";
    const bool tight = policy == "cap" || overloaded;
    options.region_fanout[7] = tight ? 3 : 4;
    unsigned trials = 0;
    const auto evaluate = [&](const Result& state) {
      Timing_feedback feedback;
      const bool branch = count(state, "branch") != 0;
      feedback.delay = 10;
      feedback.area = state.floorplan.components.size();
      feedback.hold_wns = 1;
      feedback.pin("root:X").load_ff = branch ? 50 : 150;
      if (branch) {
        feedback.pin("branch:X").load_ff = overloaded ? 150 : 105;
        if (overloaded) {
          const bool weak = std::ranges::any_of(state.floorplan.components, [&](const auto& c) { return c.name == "branch" && c.macro == small; });
          feedback.pin("branch:X").violations = feedback.violations = weak;
          trials += !weak;
        }
      } else if (state.graph != placed.graph) {
        ++trials;
        feedback.hold_wns = policy == "hold" ? -1 : 1;
        feedback.violations = policy == "upstream";
      }
      return feedback;
    };
    Virtual_expansion stats;
    auto result = expand_virtual_buffers(placed, options, evaluate, &stats);
    EXPECT_EQ(trials, policy == "cap" ? 0u : 1u);
    equivalent(result.placed);
    EXPECT_EQ(result.timing->violations, 0u);
    const bool accepted = policy == "accept";
    EXPECT_EQ(stats.bypassed, accepted);
    EXPECT_EQ(stats.resized, accepted || overloaded);
    EXPECT_EQ(stats.buffers, !accepted);
    EXPECT_EQ(result.realized_roots.empty(), accepted);
    EXPECT_EQ(count(result.placed, "branch"), !accepted);
    EXPECT_EQ(result.placed.pin_locations.contains("branch:X"), !accepted);
    for (const auto& component : result.placed.floorplan.components) {
      if (component.name == "root") {
        EXPECT_EQ(component.macro, accepted ? large : small);
      } else if (component.name == "branch") {
        EXPECT_EQ(component.macro, overloaded ? large : small);
      }
    }
    EXPECT_EQ(write_def_fanout(result.placed.floorplan, result.placed, options, options.output_dir + "/sized_fanout.json", false), 0u);
    EXPECT_EQ(placed.buffer_plan->buffers.size(), 1u);
  }
}

// The register that starts the worst path is too weak for its long wire, and the gate behind it loads that wire more than its strength gains.
TEST(WorstPathSizing, SizesTheRegisterAndTheGateOfTheWorstPathWithinItsLimits) {
  Legroute_test_frame f;
  for (const auto* name : {"dff", "inv"}) {
    auto wide = f.tech.macros.at(name);
    wide.width += .1;
    f.tech.macros[name + std::string("_wide")] = wide;
  }
  const auto launch = f.cell("dff", 500, 500), gate = f.cell("inv_wide", 8000, 500), capture = f.cell("dff", 9000, 500);
  f.net({
      {launch, "Q"},
      {  gate, "A"}
  });
  f.net({
      {   gate, "Y"},
      {capture, "D"}
  });
  const auto port = [&](const std::string& name, const char* direction, const char* use, std::vector<ph::Connection> pins) {
    f.fp.terminals.push_back({name, name, direction, 0, 2000, ph::Orientation::N, ph::Status::FIXED, {{"M4", {-10, -10, 10, 10}}}});
    pins.push_back({"PIN", name});
    f.fp.nets.push_back({name, std::move(pins), {}, use});
  };
  port("clk", "INPUT", "CLOCK",
       {
           {"c0", "CLK"},
           {"c2", "CLK"}
  });
  port("d", "INPUT", "SIGNAL",
       {
           {"c0", "D"}
  });
  port("q", "OUTPUT", "SIGNAL",
       {
           {"c2", "Q"}
  });
  f.fp.design = "top";

  // Delay and output slew: 10 ps + a tenth of the input slew + the load times ps_per_ff.
  const auto arc = [](const char* from, const char* kind, double ps_per_ff) {
    std::string text = std::format("timing() {{ related_pin : \"{}\"; {} ", from, kind);
    for (const auto* table : {"cell_rise", "cell_fall", "rise_transition", "fall_transition"}) {
      text += std::format("{}(t) {{ index_1(\"0, 100\"); index_2(\"0, 100\"); values(\"10, {}\", \"20, {}\"); }} ", table, 10 + 100 * ps_per_ff,
                          20 + 100 * ps_per_ff);
    }
    return text + "} ";
  };
  std::string cells = R"(library(sizes) { time_unit : "1ps"; capacitive_load_unit(1, ff);
    lu_table_template(t) { variable_1 : input_net_transition; variable_2 : total_output_net_capacitance; index_1("0, 100"); index_2("0, 100"); })";
  for (const auto& [name, ps_per_ff] : {
           std::pair{     "dff", 10.},
           std::pair{"dff_wide",  4.}
  }) {
    cells += std::format(R"(
    cell({}) {{ area : 4; ff(IQ, IQN) {{ clocked_on : "CLK"; next_state : "D"; }}
      pin(CLK) {{ direction : input; clock : true; capacitance : 0.5; }}
      pin(D) {{ direction : input; capacitance : 0.5; timing() {{ related_pin : "CLK"; timing_type : setup_rising;
        rise_constraint(scalar) {{ values("5"); }} fall_constraint(scalar) {{ values("5"); }} }} }}
      pin(Q) {{ direction : output; function : "IQ"; {} }} }})",
                         name, arc("CLK", "timing_type : rising_edge; timing_sense : non_unate;", ps_per_ff));
  }
  for (const auto& [name, input_ff, ps_per_ff] : {
           std::tuple{     "inv", .5, 5.},
           std::tuple{"inv_wide", 2., 2.}
  }) {
    cells += std::format(R"(
    cell({}) {{ area : 1; pin(A) {{ direction : input; capacitance : {}; }} pin(Y) {{ direction : output; function : "!A"; {} }} }})",
                         name, input_ff, arc("A", "timing_sense : negative_unate;", ps_per_ff));
  }
  const auto with_cells = [&](const std::string& file, const std::string& text) {
    Options result;
    result.liberty = std::string(std::getenv("TEST_TMPDIR")) + "/" + file;
    std::ofstream(result.liberty) << text << "\n}\n";
    auto tech = std::make_shared<Technology>(result.lefs, result.liberty, result.tie_masters);
    tech->lef = f.tech;
    result.technology_cache = tech;
    result.resistance_ohm_um = 1;
    result.capacitance_ff_um = .2;
    result.path_size_trials = 50;
    return result;
  };
  const auto options = with_cells("worst_path_sizes.lib", cells);

  using Masters = std::vector<std::string>;
  unsigned batches = 0;  // full timings that judged a set of changes
  bool full = false;     // the cells take all sites
  // The masters after the pass.
  const auto size = [&](Options run, unsigned expected_trials = 0) {
    Result placed;
    placed.floorplan = f.fp;
    if (full) {
      placed.floorplan.rows.clear();
      for (const auto& c : f.fp.components) {
        placed.floorplan.rows.push_back({c.name.str(), "site", c.place.x, c.place.y, c.place.width / 50, 50, ph::Orientation::N});
      }
    }
    placed.fp_library = std::make_shared<hhds::GraphLibrary>();
    placed.graph = physical::mapped_graph(*placed.fp_library, f.fp, f.tech);
    placed.parasitics = std::make_shared<ph::Parasitics>();
    refresh_changed_parasitics(placed, {}, run);
    timing::fast::Physical_ranker::Options config;
    config.liberty_texts = {run.technology().cells.contents};
    // Without its own early delay the input port would fail every hold check at time 0.
    config.sdc_text = "create_clock -name clk -period 60 [get_ports clk]\nset_input_delay -min 100 -clock clk [get_ports d]\n";
    timing::fast::Physical_ranker ranker(config), again(config);
    run.whatif = &ranker.whatif();
    const auto evaluate = [&](const Result& state) { return ranker.evaluate(state.graph, state.parasitics, {}); };
    const auto before = evaluate(placed);
    EXPECT_TRUE(ranker.unsupported().empty());
    EXPECT_LT(before.wns.value_or(0), 0);
    const auto sized = size_worst_paths(placed, run, before, evaluate);
    EXPECT_LE(sized.trials, run.path_size_trials);
    batches = sized.batches;
    EXPECT_EQ(sized.crowded != 0, full);
    if (expected_trials != 0) {
      EXPECT_EQ(sized.trials, expected_trials);
    }
    // The netlist, the frame and the RC of the result agree, and its timing is the reported one.
    const auto after = again.evaluate(placed.graph, placed.parasitics, {});
    EXPECT_NEAR(after.wns.value_or(0), sized.timing.wns.value_or(0), 1e-3);
    Masters masters;
    unsigned changed = 0;
    for (size_t i = 0; i < placed.floorplan.components.size(); ++i) {
      const auto& c = placed.floorplan.components[i];
      masters.push_back(c.macro);
      changed += c.macro != f.fp.components[i].macro;
      EXPECT_EQ(c.place.width, std::llround(f.tech.macros.at(c.macro).width * f.fp.dbu));
      EXPECT_TRUE(std::ranges::any_of(placed.graph->body().nodes(),
                                      [&](auto n) { return n.get_name() == c.name.view() && n.get_subnode_io()->get_name() == c.macro.view(); }));
      EXPECT_TRUE(std::ranges::any_of(placed.parasitics->cells, [&](const auto& cell) { return cell.name == c.name && cell.master == c.macro; }));
    }
    EXPECT_EQ(sized.accepted, changed);
    EXPECT_EQ(after.wns.value_or(0) > before.wns.value_or(0), changed != 0);
    return masters;
  };
  const Masters same{"dff", "inv_wide", "dff"};
  EXPECT_EQ(size(options), (Masters{"dff_wide", "inv", "dff"}));
  // Without a free site no cell gets wider, but one gets narrower.
  full = true;
  EXPECT_EQ(size(options), (Masters{"dff", "inv", "dff"}));
  full = false;
  // The best change breaks a load limit: that one is refused, and not the other one with it.
  auto text = cells;
  text.insert(text.find("function", text.find("cell(dff_wide)")), "max_capacitance : 1; ");
  EXPECT_EQ(size(with_cells("worst_path_limit.lib", text)), (Masters{"dff", "inv", "dff"}));
  EXPECT_EQ(batches, 1u);
  // A hold that fails and loses all that the setup gains refuses both changes and then the first one alone.
  const std::string setup = "timing() { related_pin : \"CLK\"; timing_type : setup_rising;";
  text = cells;
  for (size_t at = text.find(setup); at != std::string::npos; at = text.find(setup, at + 1)) {
    const std::string hold
        = "timing() { related_pin : \"CLK\"; timing_type : hold_rising; rise_constraint(scalar) { values(\"80\"); } "
          "fall_constraint(scalar) { values(\"80\"); } } ";
    text.insert(at, hold);
    at += hold.size();
  }
  EXPECT_EQ(size(with_cells("worst_path_hold.lib", text)), same);
  EXPECT_EQ(batches, 2u);
  auto limited = options;
  limited.resize_dont_use = {"dff_*"};
  EXPECT_EQ(size(limited), (Masters{"dff", "inv", "dff"}));
  limited = options;
  limited.path_size_trials = 2;  // one to find a change, one to apply it
  EXPECT_EQ(size(limited, 2), (Masters{"dff_wide", "inv_wide", "dff"}));
  limited.path_size_trials = 0;
  EXPECT_EQ(size(limited), same);
  // The late buffers used the allowance for more cells. Sizing adds none, and only the area of the wider ones counts.
  limited = options;
  limited.growth_budget = std::make_shared<Growth_budget>();
  limited.growth_budget->baseline = {.cells = 1, .area_um2 = 100};
  EXPECT_EQ(size(limited), (Masters{"dff_wide", "inv", "dff"}));
  limited.growth_budget->fraction = 0;
  limited.path_size_trials = 2;  // the wider register alone
  EXPECT_EQ(size(limited, 2), same);
  EXPECT_EQ(batches, 0u);
  limited = options;
  limited.runtime_policy = std::make_shared<Mutation_policy>();
  limited.runtime_policy->no_sizing = true;
  EXPECT_EQ(size(limited), same);
}
}  // namespace
}  // namespace livehd::placement
