// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <fstream>
#include <iterator>

#include "aig.hpp"
#include "cell.hpp"
#include "cell_netlist.hpp"
#include "encode.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "timer.hpp"

namespace livehd::ssyn {
namespace {
// The proposal stages these tests name.
Options staged() {
  Options opts;
  opts.search = "staged";
  opts.slots = 16;
  opts.conflicts = 60000;
  return opts;
}
class Solve : public ::testing::Test {
protected:
  std::string why;
  std::shared_ptr<const tmap::Match_library> cells = tmap::shared_match_library("tech/lhdfake2n/base/cells.lib", why, true);
  Library lib{*cells};
  Window w;
  unsigned add(std::string name, Pins pins) {
    unsigned id = lib.index.at(name);
    w.area += lib.types[id].area;
    auto net = w.net(w.original.steps.size());
    w.original.steps.push_back({id, pins});
    return net;
  }
  void check(const std::string& kind) {
    w.outputs.resize(w.original.outputs.size());
    w.truth = exhaustive(lib, w, w.original);
    auto opts = staged();
    unsigned work = 0;
    auto proposals = propose(w, lib, opts, work);
    ASSERT_FALSE(proposals.empty());
    EXPECT_EQ(proposals.front().kind, kind);
    auto result = solve(w, lib, opts);
    EXPECT_GT(result.free_calls, 0u);
    ASSERT_FALSE(result.candidates.empty());
    EXPECT_EQ(result.candidates.front().stage, kind);
    for (const auto& c : result.candidates) {
      EXPECT_EQ(exhaustive(lib, w, c.plan), w.truth);
    }
  }
};
TEST_F(Solve, KeptReplacementsPreserveBlockWireLoads) {
  hhds::GraphLibrary graphs;
  auto io = graphs.create_io("top");
  io->add_input("a", 1);
  io->add_output("y", 2);
  auto top = io->create_graph();
  const auto type = lib.index.at("B17");
  const auto decl = synth::declare_cell(graphs, cells->cells().type(lib.types[type].gate));
  auto pin = top->get_input_pin("a");
  for (int i = 0; i < 2; ++i) {
    auto node = graph_util::create_typed_node(*top, Ntype_op::Sub);
    node.set_subnode(decl.io);
    pin.connect_sink(node.create_sink_pin("A"));
    pin = node.create_driver_pin("Y");
    graph_util::set_ubits(pin, 1);
  }
  pin.connect_sink(top->get_output_pin("y"));
  fast::Report_inputs inputs;
  std::ifstream file("tech/lhdfake2n/base/cells.lib");
  inputs.liberty_text.assign(std::istreambuf_iterator<char>(file), {});
  inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
  inputs.wire.cap_ff_um = 1;
  inputs.wire.reference_liberty_area = inputs.wire.reference_area_um2 = 1;
  inputs.wire.fanout_um[1] = .001;
  inputs.wire.block = true;
  const Options options;
  Timer timer(*top, inputs, *cells, options);
  const auto& nl = *timer.timing.bound().netlist;
  const auto& wire = timer.timing.engine().wire();
  const auto baseline = wire.net_cap_ff.at(0);
  ASSERT_GT(baseline, .001f);
  w.inputs.resize(1);
  w.outputs.resize(1);
  w.original.outputs = {add("B17", {0})};
  const Change change{&w, &w.original};
  // Replacing each buffer with itself must leave every net at its original length.
  const auto count = nl.cells();
  for (unsigned c = 0; c < count; ++c) {
    if (nl.type_of(c) == nl.types().find("B17")) {
      w.occurrences = {{c}};
      ASSERT_TRUE(trial(timer, lib, std::array{change}, true));
      for (auto port : {"A", "Y"}) {
        const auto net = nl.net_of(nl.pin(nl.cells() - 1, port));
        EXPECT_FLOAT_EQ(wire.net_cap_ff.at(net * nl.types().corners()), baseline);
      }
    }
  }
  EXPECT_EQ(nl.cells(), count + 2);
  timer.undo();
  EXPECT_EQ(nl.cells(), count);
}

TEST_F(Solve, AigCutsPreserveOutputsAndState) {
  tmap::Subject g;
  g.xor_nodes = false;
  const auto a = g.add_source(), b = g.add_source(), q = g.add_source();
  const auto parity = g.add_xor(a, b);
  g.latches = 1;
  g.outputs = {parity, parity ^ 1U, g.add_mux(q, parity, b)};
  tmap::Map_options options;
  options.cut_limit = 1;
  auto result = map_aig(g, *cells, options);
  ASSERT_TRUE(result.ok) << result.reason;
  const auto gates = g.nodes.size() - g.sources.size() - 1;
  EXPECT_GT(result.stats.cuts, gates);
  EXPECT_LE(result.stats.cuts, 2 * gates);
  const auto& net = result.netlist;
  ASSERT_EQ(net.sources.size(), 2u);
  ASSERT_EQ(net.outputs.size(), 2u);
  ASSERT_EQ(net.latches.size(), 1u);
  for (unsigned row = 0; row < 8; ++row) {
    Pins bits(net.signals.size());
    bits.at(net.sources[0]) = row & 1;
    bits.at(net.sources[1]) = (row >> 1) & 1;
    bits.at(net.latches[0].q) = row >> 2;
    for (const auto& cell : net.cells) {
      unsigned input = 0;
      for (unsigned pin = 0; pin < cell.fanins.size(); ++pin) {
        input |= bits.at(cell.fanins[pin]) << pin;
      }
      bits.at(cell.output) = cells->cells().type(cell.type).evaluate(input);
    }
    const unsigned y = (row ^ (row >> 1)) & 1;
    EXPECT_EQ(bits.at(net.outputs[0]), y);
    EXPECT_EQ(bits.at(net.outputs[1]), y ^ 1);
    EXPECT_EQ(bits.at(net.latches[0].d), (row & 4) ? y : ((row >> 1) & 1));
  }
  tmap::Subject xag;
  const auto x = xag.add_source(), y = xag.add_source();
  xag.outputs = {xag.add_xor(x, y)};
  EXPECT_FALSE(map_aig(xag, *cells, options).ok);
}
TEST_F(Solve, ReleasedProposal) {
  w.inputs.resize(2);
  w.depth = 1;
  w.original.outputs = {add("NAND2", {0, 1})};
  w.outputs.resize(1);
  w.truth = exhaustive(lib, w, w.original);
  auto opts = staged();
  opts.slots = 1;
  Encoder e(w, lib, opts);
  auto assumptions = e.bounds;
  // An output wired directly to the first input cannot invert an AND.
  int guard = e.group({{}, {0}, "impossible"}, false);
  assumptions.push_back(guard);
  EXPECT_EQ(e.sat.run(assumptions, 1000), 20);
  EXPECT_TRUE(e.sat.failed(guard));
  ASSERT_EQ(e.sat.run(e.bounds, 1000), 10);
  EXPECT_EQ(e.verify(e.decode(), 1000), 10);
  opts.search = "fixed";
  auto result = solve(w, lib, opts);
  ASSERT_FALSE(result.candidates.empty());
  EXPECT_EQ(result.free_calls, 0u);
  EXPECT_EQ(exhaustive(lib, w, result.candidates.front().plan), w.truth);
}
TEST_F(Solve, RelaxDepthWithoutRebuilding) {
  w.inputs.resize(2);
  w.depth = 2;
  w.logic_depth = 1;
  auto n = add("NAND2", {0, 1});
  w.original.outputs = {add("B17", {n})};
  w.outputs.resize(1);
  w.truth = exhaustive(lib, w, w.original);
  auto opts = staged();
  opts.search = "depth";
  opts.slots = 3;
  Encoder e(w, lib, opts);
  EXPECT_EQ(e.max_depth(), 2u);
  int guard = e.sat.var();
  e.keep(guard, 0, w.original.steps[0]);
  e.keep(guard, 1, Step{lib.types[w.original.steps[1].type].strengths.front(), {n}});
  e.keep_outputs(guard, w.original.outputs);
  auto assumptions = e.at_depth(1);
  assumptions.push_back(guard);
  EXPECT_EQ(e.sat.run(assumptions, 1000), 20);
  assumptions = e.at_depth(2);
  assumptions.push_back(guard);
  EXPECT_EQ(e.sat.run(assumptions, 1000), 10);
  EXPECT_EQ(e.sat.run(e.at_depth(0), 1000), 20);
  ASSERT_EQ(e.sat.run(e.at_depth(1), 1000), 10);
  EXPECT_EQ(e.decode().steps.size(), 1u);
  auto result = solve(w, lib, opts);
  ASSERT_EQ(result.models_by_depth.size(), 2u);
  EXPECT_GT(result.models_by_depth[0], 0u);
  EXPECT_FALSE(result.infeasible);

  // At depth one a second level can only isolate an output in depth_drive.
  w.depth = 1;
  opts.search = "depth_drive";
  Encoder drive(w, lib, opts);
  ASSERT_EQ(drive.max_depth(), 2u);
  auto force = [&](const Step& last) {
    int g = drive.sat.var();
    drive.keep(g, 0, w.original.steps[0]);
    drive.keep(g, 1, last);
    drive.keep_outputs(g, w.original.outputs);
    auto fixed = drive.bounds;
    fixed.push_back(g);
    return drive.sat.run(fixed, 1000);
  };
  auto conjunction = lib.types[lib.index.at("AND2")].strengths.front();
  auto buffer = lib.types[w.original.steps[1].type].strengths.front();
  const Step identity{
      conjunction, {n, n}
  };
  EXPECT_EQ(force(identity), 20);
  EXPECT_EQ(force({buffer, {n}}), 10);
}
TEST_F(Solve, MiterChecksBothOutputs) {
  w.inputs.resize(13);
  w.depth = 1;
  auto src = add("BOTH", {0, 12});
  w.original.outputs = {src, src + 1};
  w.outputs.resize(2);
  auto opts = staged();
  opts.slots = 1;
  Encoder e(w, lib, opts);
  EXPECT_EQ(e.verify(w.original, 1000), 10);
  auto bad = w.original;
  bad.outputs[1] = src;
  EXPECT_EQ(e.verify(bad, 1000), 20);
  EXPECT_EQ(e.verify(w.original, 0), 0);
}
TEST(Commit, GuardEndpointsAndClockPolicy) {
  Score ref;
  ref.worst = -10;
  ref.area = 2;
  ref.endpoints["port"] = {2, -1, {1}, {3}};
  auto alt = ref;
  alt.area = 1;
  alt.worst = -12;
  EXPECT_TRUE(better(alt, ref, 100));
  EXPECT_FALSE(better(alt, ref, 0));
  EXPECT_TRUE(admissible(alt, ref));
  alt.endpoints.at("port").hold = -2;
  EXPECT_FALSE(admissible(alt, ref));
  alt = ref;
  alt.endpoints.at("port").setup = -1;
  EXPECT_FALSE(admissible(alt, ref));
  alt = ref;
  alt.cuts = 1;
  EXPECT_FALSE(admissible(alt, ref));
  alt = ref;
  alt.violations = 1;
  EXPECT_FALSE(admissible(alt, ref));
  alt = ref;
  alt.endpoints.at("port").required[0] = std::numeric_limits<float>::infinity();
  EXPECT_FALSE(admissible(alt, ref));
}
TEST(Commit, SeedViolationsDoNotVetoEdits) {
  Score ref;
  ref.violations = 3;
  ref.electrical = 0.5;
  ref.over = 1;
  ref.excess = 4;
  auto alt = ref;
  EXPECT_TRUE(admissible(alt, ref));
  alt.violations = 4;
  EXPECT_FALSE(admissible(alt, ref));
  alt = ref;
  alt.electrical = 0.6;  // fewer violations cannot hide a worse one
  alt.violations = 2;
  EXPECT_FALSE(admissible(alt, ref));
  alt = ref;
  alt.excess = 5;
  EXPECT_FALSE(admissible(alt, ref));
}
TEST(Commit, CompanionPhaseIsNotASecondClock) {
  fast::Constraints c;
  c.clocks.resize(2);
  c.clocks[0].period_ps = c.clocks[1].period_ps = 800;
  EXPECT_EQ(single_period(c), 0);
  c.falling_clocks = {1};
  EXPECT_EQ(single_period(c), 800);
  c.clocks.resize(4);
  c.falling_clocks = {2, 3};
  EXPECT_EQ(single_period(c), 0);
}
TEST(Commit, TiedEndpointsPayThroughTheTotal) {
  Score ref;
  ref.worst = -10;
  ref.total = -100;
  ref.area = 100;
  auto alt = ref;
  alt.total = -50;
  alt.area = 100.1;
  EXPECT_FALSE(better(alt, ref, 100));
  EXPECT_TRUE(better(alt, ref, 100, 10));
  EXPECT_TRUE(better(alt, ref, 0, 10));  // several clocks
  alt.area = 120;
  EXPECT_FALSE(better(alt, ref, 100, 10));
}
TEST_F(Solve, SharedSplit) {
  w.inputs.resize(8);
  w.depth = 3;
  auto select = add("MUX4", {5, 7, 2, 4, 6, 1});
  auto all = add("OR8", {3, 0, select, 7, 5, 1, 4, 2});
  auto high = add("MUX2", {all, select, 7});
  auto side = add("AND6", {2, 7, select, all, 6, 0});
  w.original.outputs = {all, high, side};
  check("split");
}
TEST_F(Solve, ObservableParity) {
  w.inputs.resize(7);
  w.depth = 6;
  auto n0 = add("XNOR4", {4, 5, 6, 1});
  auto n1 = add("NAND4", {0, 3, n0, 6});
  auto n2 = add("MUX4", {n0, 5, 3, 1, 2, 6});
  auto n3 = add("NAND2", {n2, 2});
  auto n4 = add("XOR4", {2, 4, n1, n2});
  auto n5 = add("BOTH", {6, n4});
  w.original.outputs = {n1, n3, n5, n5 + 1};
  check("copy");
}
}  // namespace
}  // namespace livehd::ssyn
