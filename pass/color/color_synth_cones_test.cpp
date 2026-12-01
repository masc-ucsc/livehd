//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// The cone-seeded synthesis coloring, `pass.color synth --set pass.color.synth.mode=cones`
// (see pass/color/README.md). Every test below pins one of the
// rulings the algorithm is built on, so a change that breaks one is a change to
// the design and not to an implementation detail.
//
// Sizes are in PREDICTED generic-AIG score (graph/predict_abc_size.hpp), which
// is what `max_gate` is expressed in, so the fixtures state their arithmetic:
//   And/Or  N bits, 2 operands  -> N
//   Xor     N bits, 2 operands  -> 3N
//   Flop    no enable/reset     -> 0
//   Not / constant mask         -> 0

#include "color_common.hpp"
#include "color_synth.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "hlop/dlop.hpp"
#include "node_util.hpp"
#include "pass_color.hpp"
#include "predict_abc_size.hpp"

using livehd::color::Color_opts;
using livehd::color::Color_synth;
using livehd::color::is_partitionable;
using livehd::graph_util::create_const;
using livehd::graph_util::create_typed_node;
using livehd::graph_util::node_color_of;
using livehd::graph_util::set_bits;

namespace {

// RAW cones: the walk and the first-wins ownership only. max_gate = 0 is INERT
// by contract (color_common.hpp) -- no walk budget and no merge -- so a test
// that wants to pin the WALK is not silently pinning the shipped 30k policy.
Color_opts raw_opts() {
  Color_opts o;
  o.hier   = false;
  o.min_ge = 0;  // the GE window does not shape cones; pinned here, not assumed
  o.max_ge = 0;
  return o;
}

Color_opts capped_opts(uint64_t max_gate) {
  Color_opts o = raw_opts();
  o.max_gate   = max_gate;
  return o;
}

Color_opts fwd_opts(uint64_t max_gate, const char* mode) {
  Color_opts o = capped_opts(max_gate);
  o.forward    = mode;
  return o;
}

// A flop whose `din` is driven by `d`. Q width is stamped so the predictor sees
// a real register rather than the unknown-width degradation.
hhds::Node_class make_flop(hhds::Graph& g, const hhds::Pin_class& d, int32_t bits) {
  auto f = create_typed_node(g, Ntype_op::Flop, bits);
  d.connect_sink(livehd::graph_util::setup_sink_pid(f, 3));  // din
  return f;
}

// Distinct colors actually written on `g` (0 / NO_COLOR excluded).
size_t color_count(hhds::Graph* g) {
  absl::flat_hash_set<int32_t> ids;
  for (auto n : g->body().nodes(hhds::Node_order::forward)) {
    if (is_partitionable(n) && node_color_of(n) != livehd::color::NO_COLOR) {
      ids.insert(node_color_of(n));
    }
  }
  return ids.size();
}

size_t uncolored_count(hhds::Graph* g) {
  size_t k = 0;
  for (auto n : g->body().nodes(hhds::Node_order::forward)) {
    if (is_partitionable(n) && node_color_of(n) == livehd::color::NO_COLOR) {
      ++k;
    }
  }
  return k;
}

// flopA <- xorA <- shared -> andB -> flopB. `shared` belongs to whichever cone
// reaches it first; the other one walks THROUGH it and records the overlap.
struct Share_fixture {
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class             shared, xor_a, and_b, flop_a, flop_b;
};

Share_fixture two_flops_sharing(const char* dir) {
  auto& lib = livehd::Hhds_graph_library::instance(dir);
  auto  gio = lib.create_io("cones_share");
  gio->add_input("i0", 8);
  gio->add_input("i1", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("i0"), 8);
  set_bits(g->get_input_pin("i1"), 8);

  auto shared = create_typed_node(*g, Ntype_op::Xor, 8);  // 3*8 = 24
  g->get_input_pin("i0").connect_sink(livehd::graph_util::setup_sink_pid(shared, 0));
  g->get_input_pin("i1").connect_sink(livehd::graph_util::setup_sink_pid(shared, 0));

  auto xor_a = create_typed_node(*g, Ntype_op::Xor, 8);  // 24
  shared.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(xor_a, 0));
  g->get_input_pin("i0").connect_sink(livehd::graph_util::setup_sink_pid(xor_a, 0));

  auto and_b = create_typed_node(*g, Ntype_op::And, 8);  // 8
  shared.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(and_b, 0));
  g->get_input_pin("i1").connect_sink(livehd::graph_util::setup_sink_pid(and_b, 0));

  auto flop_a = make_flop(*g, xor_a.create_driver_pin(0), 8);
  auto flop_b = make_flop(*g, and_b.create_driver_pin(0), 8);
  return {g, shared, xor_a, and_b, flop_a, flop_b};
}

}  // namespace

// Ruling 1 (walk-through) and ruling 4 (no floor). Raw, the shared sub-cone
// belongs to the FIRST cone in forward order and the second one still walks
// through it -- so there are exactly two colors, and the register lands in the
// color of the data it registers.
TEST(ColorSynthCones, TwoFlopsShareSubconeRaw) {
  auto f = two_flops_sharing("lgdb_cones_share_raw");
  Color_synth(raw_opts(), "cones").label(f.g.get());

  EXPECT_EQ(color_count(f.g.get()), 2u);
  EXPECT_EQ(uncolored_count(f.g.get()), 0u);
  EXPECT_EQ(node_color_of(f.xor_a), node_color_of(f.flop_a)) << "the stage is the logic plus the register it writes";
  EXPECT_EQ(node_color_of(f.and_b), node_color_of(f.flop_b));
  EXPECT_NE(node_color_of(f.xor_a), node_color_of(f.and_b));
  EXPECT_TRUE(node_color_of(f.shared) == node_color_of(f.xor_a) || node_color_of(f.shared) == node_color_of(f.and_b))
      << "first-wins: the shared cone goes to one of the two, never to a third color";
}

// Ruling 6/ruling 4 together: the recorded overlap is what merges the pair, and
// only while the union fits. A(xorA 24 + shared 24) + B(andB 8) = 56.
TEST(ColorSynthCones, ThresholdBoundary) {
  {
    auto f = two_flops_sharing("lgdb_cones_share_fits");
    Color_synth(capped_opts(56), "cones").label(f.g.get());
    EXPECT_EQ(color_count(f.g.get()), 1u) << "56 <= max_gate: the overlapping pair merges";
  }
  {
    auto f = two_flops_sharing("lgdb_cones_share_tight");
    Color_synth(capped_opts(55), "cones").label(f.g.get());
    EXPECT_EQ(color_count(f.g.get()), 2u) << "one predicted gate under the union: refused, and refused for good";
  }
}

// A shared wire/inversion has zero predicted cost but still makes the cones
// overlap. Keep its cost at zero while exposing the shared input to ABC.
TEST(ColorSynthCones, ZeroCostOverlapMergesWithinBudget) {
  for (uint64_t cap : {0, 31, 32}) {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_zero_" + std::to_string(cap));
    auto  io  = lib.create_io("cones_zero");
    io->add_input("a", 8);
    io->add_input("b", 8);
    io->add_input("c", 8);
    io->add_input("d", 8);
    auto g = io->create_graph();
    set_bits(g->get_input_pin("a"), 8);
    set_bits(g->get_input_pin("b"), 8);
    auto shared = create_typed_node(*g, Ntype_op::Not, 8);
    g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(shared, 0));
    auto x = create_typed_node(*g, Ntype_op::Xor, 8);
    auto y = create_typed_node(*g, Ntype_op::And, 8);
    for (auto node : {x, y}) {
      shared.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(node, 0));
      g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(node, 0));
      (void)make_flop(*g, node.create_driver_pin(0), 8);
    }
    // Different primary-input pins do not overlap merely because their
    // master is the same builtin input node.
    auto separate = create_typed_node(*g, Ntype_op::Or, 8);
    g->get_input_pin("c").connect_sink(livehd::graph_util::setup_sink_pid(separate, 0));
    g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_pid(separate, 0));
    (void)make_flop(*g, separate.create_driver_pin(0), 8);
    auto opts       = capped_opts(cap);
    opts.ctrl_cones = true;
    Color_synth(opts, "cones").label(g.get());
    EXPECT_EQ(node_color_of(x) == node_color_of(y), cap == 32);
    EXPECT_NE(node_color_of(x), node_color_of(separate));
    EXPECT_NE(node_color_of(y), node_color_of(separate));
    EXPECT_EQ(uncolored_count(g.get()), 0u);
  }
}

TEST(ColorSynthCones, PrimaryInputOverlapPacksIndependentTreesWithinBudget) {
  for (uint64_t cap : {0, 16, 48}) {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_pi_" + std::to_string(cap));
    auto  io  = lib.create_io("cones_pi");
    io->add_input("a", 8);
    io->add_input("b", 8);
    auto g = io->create_graph();
    set_bits(g->get_input_pin("a"), 8);
    set_bits(g->get_input_pin("b"), 8);
    for (int i = 0; i < 6; ++i) {
      auto logic = create_typed_node(*g, Ntype_op::And, 8);
      g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(logic, 0));
      g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(logic, 0));
      (void)make_flop(*g, logic.create_driver_pin(0), 8);
    }
    auto opts       = capped_opts(cap);
    opts.ctrl_cones = true;
    Color_synth(opts, "cones").label(g.get());
    EXPECT_EQ(color_count(g.get()), cap == 0 ? 6u : (cap == 16 ? 3u : 1u));
    EXPECT_EQ(uncolored_count(g.get()), 0u);
  }
}

TEST(ColorSynthCones, PrimaryInputOverlapKeepsControlAndDataSeparate) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_pi_ctrl");
  auto  io  = lib.create_io("cones_pi_ctrl");
  io->add_input("a", 8);
  io->add_input("b", 8);
  auto g = io->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);
  std::vector<hhds::Node_class> controls;
  std::vector<hhds::Node_class> data;
  for (int i = 0; i < 2; ++i) {
    auto en    = create_typed_node(*g, Ntype_op::Xor, 1);
    auto value = create_typed_node(*g, Ntype_op::And, 8);
    for (auto node : {en, value}) {
      g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(node, 0));
      g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(node, 0));
    }
    auto flop = make_flop(*g, value.create_driver_pin(0), 8);
    en.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(flop, 4));
    controls.push_back(en);
    data.push_back(value);
  }
  auto opts       = capped_opts(1000);
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(controls[0]), node_color_of(controls[1]));
  EXPECT_EQ(node_color_of(data[0]), node_color_of(data[1]));
  EXPECT_NE(node_color_of(controls[0]), node_color_of(data[0]));
  EXPECT_EQ(color_count(g.get()), 2u);
}

// Ruling 2. `din` seeds one color and `enable` a SEPARATE one, and the flop
// itself carries the DIN color. Welding the two is the regression that put
// 99.4% of a flat dino in one region under the forward algorithm.
TEST(ColorSynthCones, EnableIsItsOwnCone) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_enable");
  auto  gio = lib.create_io("cones_en");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);

  auto data = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));

  auto ctrl = create_typed_node(*g, Ntype_op::And, 1);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(ctrl, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(ctrl, 0));

  auto flop = make_flop(*g, data.create_driver_pin(0), 8);
  ctrl.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(flop, 4));  // enable

  Color_synth(raw_opts(), "cones").label(g.get());

  EXPECT_NE(node_color_of(data), node_color_of(ctrl)) << "din and enable are separate cone seeds";
  EXPECT_EQ(node_color_of(flop), node_color_of(data)) << "the register carries the DIN color";
}

// Ruling 11. Coloring is NODE-granular: a 64-bit register gets exactly the same
// one din cone (plus one enable cone) as an 8-bit one, and its storage width is
// not a merge guard of its own.
TEST(ColorSynthCones, WideFlopIsNodeGranular) {
  const auto build = [](const char* dir, int32_t bits) {
    auto& lib = livehd::Hhds_graph_library::instance(dir);
    auto  gio = lib.create_io("cones_wide");
    gio->add_input("a", bits);
    gio->add_input("b", bits);
    auto g = gio->create_graph();
    set_bits(g->get_input_pin("a"), bits);
    set_bits(g->get_input_pin("b"), bits);
    auto data = create_typed_node(*g, Ntype_op::Xor, bits);
    g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
    (void)make_flop(*g, data.create_driver_pin(0), bits);
    Color_synth(raw_opts(), "cones").label(g.get());
    return color_count(g.get());
  };
  EXPECT_EQ(build("lgdb_cones_w8", 8), build("lgdb_cones_w512", 512));
}

// Ruling 2, second half. Clock and reset never seed and are never colored
// THROUGH the register: the reset tree is a separate cone the leftover sweep
// picks up, sharing no logic with the data cone.
TEST(ColorSynthCones, ClockResetNeverSeed) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_reset");
  auto  gio = lib.create_io("cones_rst");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  gio->add_input("r", 1);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);
  set_bits(g->get_input_pin("r"), 1);

  auto data = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));

  auto rst = create_typed_node(*g, Ntype_op::Or, 1);  // the reset tree
  g->get_input_pin("r").connect_sink(livehd::graph_util::setup_sink_pid(rst, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(rst, 0));

  auto flop = make_flop(*g, data.create_driver_pin(0), 8);
  rst.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(flop, 7));  // reset_pin

  Color_synth(raw_opts(), "cones").label(g.get());

  EXPECT_NE(node_color_of(rst), livehd::color::NO_COLOR) << "the sweep colors it";
  EXPECT_NE(node_color_of(rst), node_color_of(data)) << "reset logic is not claimed through the flop";
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

TEST(ColorSynthCones, ClockResetClosuresStaySeparateThroughSmallColorAndForwardMerges) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_infrastructure");
  auto  io  = lib.create_io("clock_reset_closures");
  for (const auto* name : {"a", "b", "clk", "en", "rst"}) {
    io->add_input(name, 1);
  }
  auto g = io->create_graph();
  for (const auto* name : {"a", "b", "clk", "en", "rst"}) {
    set_bits(g->get_input_pin(name), 1);
  }
  const auto binary = [&](Ntype_op op, const char* a, const char* b) {
    auto n = create_typed_node(*g, op, 1);
    g->get_input_pin(a).connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    g->get_input_pin(b).connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    return n;
  };
  auto data  = binary(Ntype_op::Xor, "a", "b");
  auto clock = binary(Ntype_op::And, "clk", "en");
  auto reset = binary(Ntype_op::Or, "rst", "a");
  auto f     = make_flop(*g, data.create_driver_pin(0), 1);
  clock.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(f, 2));
  reset.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(f, 7));
  auto m = create_typed_node(*g, Ntype_op::Memory, 1);
  clock.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(m, 18));
  reset.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(m, 14));
  data.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(m, 19));
  // A flop carrying a reset signal is still state, even when its data is a
  // control-group output and it has no other ordinary data neighbour.
  auto reset_reg = make_flop(*g, reset.create_driver_pin(0), 1);
  auto o         = fwd_opts(100, "all");
  o.ctrl_cones   = true;
  o.min_nodes    = 12;
  Color_synth(o, "cones").label(g.get());
  EXPECT_NE(node_color_of(clock), node_color_of(reset));
  for (auto control : {clock, reset}) {
    for (auto state_or_data : {f, m, reset_reg, data}) {
      EXPECT_NE(node_color_of(control), node_color_of(state_or_data));
    }
    EXPECT_TRUE(control.attr(livehd::attrs::ctrl_members).has());
  }
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

TEST(ColorSynthCones, ClockCellAndEnableLogicHaveAProtectedColor) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_clock_cell_color");
  auto  io  = lib.create_io("clock_cell_color");
  io->add_input("clk", 1);
  io->add_input("enable", 1);
  io->add_input("data", 1);
  auto g      = io->create_graph();
  auto enable = create_typed_node(*g, Ntype_op::Not, 1);
  g->get_input_pin("enable").connect_sink(livehd::graph_util::setup_sink_pid(enable, 0));
  auto gate = create_typed_node(*g, Ntype_op::Clock_cell, 1);
  g->get_input_pin("clk").connect_sink(livehd::graph_util::setup_sink_pid(gate, 2));
  enable.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(gate, 4));
  auto f = make_flop(*g, g->get_input_pin("data"), 1);
  gate.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(f, 2));
  auto o       = fwd_opts(100, "all");
  o.ctrl_cones = true;
  o.min_nodes  = 12;
  Color_synth(o, "cones").label(g.get());
  EXPECT_EQ(node_color_of(gate), node_color_of(enable));
  EXPECT_NE(node_color_of(gate), node_color_of(f));
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

TEST(ColorSynthCones, MemoryFirstSharesIdenticalAddressDataButExcludesClocksAndReset) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_memory_first_identical");
  auto  io  = lib.create_io("memory_first_identical");
  for (const auto* name : {"a", "b", "c", "clk", "rst"}) {
    io->add_input(name, 1);
  }
  auto       g    = io->create_graph();
  const auto gate = [&](const char* a, const char* b) {
    auto n = create_typed_node(*g, Ntype_op::And, 1);
    g->get_input_pin(a).connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    g->get_input_pin(b).connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    return n;
  };
  auto       data   = gate("a", "b");
  auto       clock  = gate("clk", "c");
  auto       reset  = gate("rst", "c");
  const auto memory = [&](hhds::Pin_class address) {
    auto n = create_typed_node(*g, Ntype_op::Memory, 1);
    address.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    data.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(n, 19));  // second-port data
    clock.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(n, 18));
    reset.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(n, 14));
    return n;
  };
  auto a               = memory(g->get_input_pin("a"));
  auto b               = memory(g->get_input_pin("a"));
  auto c               = memory(g->get_input_pin("c"));
  auto o               = raw_opts();
  o.ctrl_cones         = true;
  o.memory_color_first = true;
  Color_synth(o, "cones").label(g.get());
  EXPECT_EQ(node_color_of(a), node_color_of(b));
  EXPECT_EQ(node_color_of(a), node_color_of(data));
  EXPECT_NE(node_color_of(a), node_color_of(c));
  EXPECT_NE(node_color_of(a), node_color_of(clock));
  EXPECT_NE(node_color_of(a), node_color_of(reset));
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

TEST(ColorSynthCones, AsynchronousLibertyMemoryIsAlwaysAWalkBoundary) {
  for (bool memory_first : {false, true}) {
    auto& lib = livehd::Hhds_graph_library::instance(memory_first ? "lgdb_async_ram_first" : "lgdb_async_ram_default");
    auto  ram = lib.create_io("opaque_ram");
    ram->add_input("A", 1);
    ram->add_output("Q", 2, false);  // asynchronous output: no HHDS loop-break marker
    auto io = lib.create_io("async_boundary");
    io->add_input("a", 8);
    io->add_input("b", 8);
    io->add_output("out", 8);
    auto g      = io->create_graph();
    auto before = create_typed_node(*g, Ntype_op::Xor, 8);
    g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(before, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(before, 0));
    auto memory = g->create_node();
    memory.set_subnode(ram);
    before.create_driver_pin(0).connect_sink(memory.create_sink_pin(1));
    auto after = create_typed_node(*g, Ntype_op::Or, 8);
    memory.create_driver_pin(2).connect_sink(livehd::graph_util::setup_sink_pid(after, 0));
    g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(after, 0));
    after.create_driver_pin(0).connect_sink(g->get_output_pin("out"));
    auto o                        = raw_opts();
    o.memory_color_first          = memory_first;
    o.library_ports["opaque_ram"] = {.memory = true, .data = {"A"}};
    Color_synth(o, "cones").label(g.get());
    EXPECT_NE(node_color_of(before), node_color_of(after));
    EXPECT_NE(node_color_of(memory), node_color_of(after));
    EXPECT_EQ(uncolored_count(g.get()), 0u);
  }
}

TEST(ColorSynthCones, MemoryFirstMergesSharedLogicUnderTheExistingCap) {
  const auto run = [](const char* path, uint64_t cap, bool merge) {
    auto& lib = livehd::Hhds_graph_library::instance(path);
    auto  io  = lib.create_io("memory_shared_logic");
    io->add_input("a", 8);
    io->add_input("b", 8);
    auto g = io->create_graph();
    set_bits(g->get_input_pin("a"), 8);
    set_bits(g->get_input_pin("b"), 8);
    auto common = create_typed_node(*g, Ntype_op::And, 8);
    g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(common, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(common, 0));
    auto branch = create_typed_node(*g, Ntype_op::Xor, 8);
    common.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(branch, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(branch, 0));
    auto a = create_typed_node(*g, Ntype_op::Memory, 8);
    auto b = create_typed_node(*g, Ntype_op::Memory, 8);
    common.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(a, 0));
    branch.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(b, 0));
    auto o               = fwd_opts(cap, "all");
    o.ctrl_cones         = true;
    o.min_nodes          = 12;
    o.memory_color_first = true;
    Color_synth(o, "cones").label(g.get());
    EXPECT_EQ(node_color_of(a) == node_color_of(b), merge);
    EXPECT_EQ(uncolored_count(g.get()), 0u);
  };
  run("lgdb_memory_shared_fits", 32, true);  // And(8) + Xor(24)
  run("lgdb_memory_shared_over_cap", 24, false);
}

TEST(ColorSynthCones, MemoryFirstRevisitsMergedGroupsUntilNoOverlapFits) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_memory_first_rounds");
  auto  io  = lib.create_io("memory_first_rounds");
  io->add_input("a", 8);
  io->add_input("b", 8);
  auto g      = io->create_graph();
  auto common = create_typed_node(*g, Ntype_op::And, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(common, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(common, 0));
  auto first = create_typed_node(*g, Ntype_op::Memory, 8);
  common.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(first, 0));
  std::vector<hhds::Node_class> memories{first};
  for (int i = 0; i < 2; ++i) {
    auto branch = create_typed_node(*g, Ntype_op::Xor, 8);
    common.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(branch, 0));
    g->get_input_pin(i ? "b" : "a").connect_sink(livehd::graph_util::setup_sink_pid(branch, 0));
    auto memory = create_typed_node(*g, Ntype_op::Memory, 8);
    branch.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(memory, 0));
    memories.push_back(memory);
  }
  auto o               = fwd_opts(56, "all");  // And(8) + two Xor(24); all three fit exactly.
  o.ctrl_cones         = true;
  o.memory_color_first = true;
  Color_synth(o, "cones").label(g.get());
  for (const auto& memory : memories) {
    EXPECT_EQ(node_color_of(first), node_color_of(memory));
  }
  // Round one consumes one peer. The survivor cannot consume the third memory
  // until round two; the final empty round proves a fixed point was reached.
  const auto report = g->get_input_node().attr(livehd::attrs::ctrl_stats);
  ASSERT_TRUE(report.has());
  EXPECT_NE(std::string(report.get()).find("\"memory_merges_per_round\":[1,1,0]"), std::string::npos);
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

// Ruling 1, second half. A cone stops expanding once its traversed predicted
// score passes max_gate; the tail it never reached is a sink of the uncolored
// subgraph and the leftover sweep roots it. Nothing is left at NO_COLOR.
TEST(ColorSynthCones, BudgetStopsWalk) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_budget");
  auto  gio = lib.create_io("cones_budget");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);

  // c1 <- c2 <- c3, 24 predicted each.
  auto c3 = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(c3, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(c3, 0));
  auto c2 = create_typed_node(*g, Ntype_op::Xor, 8);
  c3.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(c2, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(c2, 0));
  auto c1 = create_typed_node(*g, Ntype_op::Xor, 8);
  c2.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(c1, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(c1, 0));
  auto flop = make_flop(*g, c1.create_driver_pin(0), 8);

  // Budget 30: c1 fits at 24, but claiming c2 would put it at 48. Leave c2
  // and c3 for separate cones instead of overshooting by one whole node.
  Color_synth(capped_opts(30), "cones").label(g.get());

  EXPECT_EQ(uncolored_count(g.get()), 0u) << "the truncated tail is picked up by the sweep";
  EXPECT_EQ(node_color_of(c1), node_color_of(flop));
  EXPECT_NE(node_color_of(c1), node_color_of(c2));
  EXPECT_NE(node_color_of(c2), node_color_of(c3));
  EXPECT_NE(node_color_of(c3), node_color_of(c1)) << "the walk stopped before c3";
}

// A walk that stops at the budget leaves the rest of its cone behind, and a
// later cone reaches through the truncated color to claim it: `deep` feeds
// `mid` feeds `tail`, with `mid` in one color and both its neighbours in
// another. The path crosses the same boundary twice, and each crossing is a
// place the mapper cannot restructure. `convex` joins the two.
struct Cycle_fixture {
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class             deep, mid, side, top, tail;
};

Cycle_fixture truncated_cone_cycle(const char* dir) {
  auto& lib = livehd::Hhds_graph_library::instance(dir);
  auto  gio = lib.create_io("cones_cycle");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);
  const auto node = [&](Ntype_op op, const hhds::Pin_class& l, const hhds::Pin_class& r) {
    auto n = create_typed_node(*g, op, 8);
    l.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    r.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    return n;
  };
  auto a    = g->get_input_pin("a");
  auto b    = g->get_input_pin("b");
  auto deep = node(Ntype_op::Xor, a, b);                          // 24
  auto mid  = node(Ntype_op::And, deep.create_driver_pin(0), a);  // 8
  auto side = node(Ntype_op::Xor, a, b);                          // 24
  auto top  = node(Ntype_op::And, mid.create_driver_pin(0), side.create_driver_pin(0));
  auto tail = node(Ntype_op::And, mid.create_driver_pin(0), b);
  make_flop(*g, top.create_driver_pin(0), 8);
  make_flop(*g, tail.create_driver_pin(0), 8);
  return {g, deep, mid, side, top, tail};
}

TEST(ColorSynthCones, TruncatedWalkLeavesAColorThatFeedsItself) {
  auto f = truncated_cone_cycle("lgdb_cones_cycle_off");
  Color_synth(capped_opts(45), "cones").label(f.g.get());
  ASSERT_EQ(node_color_of(f.mid), node_color_of(f.top)) << "the first cone owns top, side and mid";
  ASSERT_NE(node_color_of(f.deep), node_color_of(f.mid)) << "and its walk stopped before deep";
  EXPECT_EQ(node_color_of(f.deep), node_color_of(f.tail)) << "the second cone reached through mid: deep -> mid -> tail";
}

// The soft cap never cuts a cone where its walk ran out of budget: the first
// cone keeps `deep` although that puts it past max_gate, and what is left is a
// boundary a path crosses once.
TEST(ColorSynthCones, SoftCapKeepsAConeWholePastMaxGate) {
  auto f         = truncated_cone_cycle("lgdb_cones_cycle_on");
  auto opts      = capped_opts(45);
  opts.convex    = true;
  opts.deep_path = 0;  // depth out of it: only the walk and the merge are under test
  Color_synth(opts, "cones").label(f.g.get());
  EXPECT_EQ(node_color_of(f.deep), node_color_of(f.mid)) << "one cone, 64 predicted against a cap of 45";
  EXPECT_EQ(node_color_of(f.mid), node_color_of(f.top));
  EXPECT_EQ(node_color_of(f.side), node_color_of(f.top));
  EXPECT_NE(node_color_of(f.tail), node_color_of(f.mid)) << "the second cone only reads the first: a cut the cap may keep";
  EXPECT_EQ(uncolored_count(f.g.get()), 0u);
}

// near feeds mid feeds far, and far also reads near directly with the largest
// overlap of the three pairs. Folding near and far would leave mid both fed by
// the union and feeding it, so the capped merge has to leave the pair alone.
struct Between_fixture {
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class             near_top, mid_low, far;
};

Between_fixture color_between(const char* dir) {
  auto& lib = livehd::Hhds_graph_library::instance(dir);
  auto  gio = lib.create_io("cones_between");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);
  const auto node = [&](Ntype_op op, const hhds::Pin_class& l, const hhds::Pin_class& r) {
    auto n = create_typed_node(*g, op, 8);
    l.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    r.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    return n;
  };
  auto a  = g->get_input_pin("a");
  auto b  = g->get_input_pin("b");
  // near: three xors, 72 predicted.
  auto n1 = node(Ntype_op::Xor, a, b);
  auto n2 = node(Ntype_op::Xor, n1.create_driver_pin(0), a);
  auto n3 = node(Ntype_op::Xor, n2.create_driver_pin(0), b);
  make_flop(*g, n3.create_driver_pin(0), 8);
  // mid: four xors on top of near's first one, 96 predicted -- under the cap
  // of 100 by itself and past it with either neighbour.
  auto m1 = node(Ntype_op::Xor, n1.create_driver_pin(0), b);
  auto m  = m1;
  for (int i = 0; i < 3; ++i) {
    m = node(Ntype_op::Xor, m.create_driver_pin(0), (i & 1) ? a : b);
  }
  make_flop(*g, m.create_driver_pin(0), 8);
  // far: one and, reading near's top (the largest overlap) and mid's bottom.
  auto far = node(Ntype_op::And, n3.create_driver_pin(0), m1.create_driver_pin(0));
  make_flop(*g, far.create_driver_pin(0), 8);
  return {g, n3, m1, far};
}

TEST(ColorSynthCones, CappedMergeAloneFoldsAroundTheColorBetween) {
  auto f = color_between("lgdb_cones_between_off");
  Color_synth(capped_opts(100), "cones").label(f.g.get());
  ASSERT_EQ(node_color_of(f.near_top), node_color_of(f.far)) << "largest overlap, 80 predicted: it fits";
  EXPECT_NE(node_color_of(f.mid_low), node_color_of(f.far)) << "and mid is left between the two halves";
}

TEST(ColorSynthCones, SoftCapRefusesAMergeThatClosesACycle) {
  auto f         = color_between("lgdb_cones_between_on");
  auto opts      = capped_opts(100);
  opts.convex    = true;
  opts.deep_path = 0;
  Color_synth(opts, "cones").label(f.g.get());
  EXPECT_NE(node_color_of(f.near_top), node_color_of(f.far));
  EXPECT_NE(node_color_of(f.mid_low), node_color_of(f.far));
  EXPECT_NE(node_color_of(f.mid_low), node_color_of(f.near_top));
}

// Two xor chains in series, the second reading the top of the first. With
// `depth` xors in the second chain the cut between them is mid-way on the
// deepest path (depth 3) or next to a register (depth 1, one And).
struct Series_fixture {
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class             first_top, second_low;
};

Series_fixture chains_in_series(const char* dir, int depth) {
  auto& lib = livehd::Hhds_graph_library::instance(dir);
  auto  gio = lib.create_io("cones_series");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);
  const auto node = [&](Ntype_op op, const hhds::Pin_class& l, const hhds::Pin_class& r) {
    auto n = create_typed_node(*g, op, 8);
    l.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    r.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    return n;
  };
  auto a = g->get_input_pin("a");
  auto b = g->get_input_pin("b");
  auto x = node(Ntype_op::Xor, a, b);
  x      = node(Ntype_op::Xor, x.create_driver_pin(0), a);
  x      = node(Ntype_op::Xor, x.create_driver_pin(0), b);
  make_flop(*g, x.create_driver_pin(0), 8);
  auto low = node(depth > 1 ? Ntype_op::Xor : Ntype_op::And, x.create_driver_pin(0), a);
  auto y   = low;
  for (int i = 1; i < depth; ++i) {
    y = node(Ntype_op::Xor, y.create_driver_pin(0), b);
  }
  make_flop(*g, y.create_driver_pin(0), 8);
  return {g, x, low};
}

TEST(ColorSynthCones, SoftCapJoinsACutMidWayOnADeepPath) {
  auto f         = chains_in_series("lgdb_cones_series_deep", 3);
  auto opts      = capped_opts(100);  // 72 + 72: the union does not fit
  opts.convex    = true;
  opts.deep_side = 30;
  Color_synth(opts, "cones").label(f.g.get());
  EXPECT_EQ(node_color_of(f.first_top), node_color_of(f.second_low)) << "six levels on each side of the cut";
}

TEST(ColorSynthCones, SoftCapKeepsACutNextToARegister) {
  auto f         = chains_in_series("lgdb_cones_series_shallow", 1);
  auto opts      = capped_opts(75);  // 72 + 8: the union does not fit
  opts.convex    = true;
  opts.deep_side = 30;
  Color_synth(opts, "cones").label(f.g.get());
  EXPECT_NE(node_color_of(f.first_top), node_color_of(f.second_low)) << "one level before the register: nothing to restructure";
}

TEST(ColorSynthCones, RegisterPlacementRespectsTheColorBudget) {
  auto f      = two_flops_sharing("lgdb_cones_reg_cap");
  auto enable = create_typed_node(*f.g, Ntype_op::And, 1);
  f.g->get_input_pin("i0").connect_sink(livehd::graph_util::setup_sink_pid(enable, 0));
  f.g->get_input_pin("i1").connect_sink(livehd::graph_util::setup_sink_pid(enable, 0));
  enable.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(f.flop_a, 4));
  const auto flop_weight = livehd::graph_util::predict_abc_size(f.flop_a);
  ASSERT_GT(flop_weight, 0u);
  auto opts       = fwd_opts(std::max(flop_weight, livehd::graph_util::predict_abc_size(f.xor_a)), "all");
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(f.g.get());
  EXPECT_NE(node_color_of(f.flop_a), node_color_of(f.xor_a));
  EXPECT_EQ(uncolored_count(f.g.get()), 0u);
}

// Ruling 7. Mult/Div and wide Sum keep the `synth` arithmetic cut: each is a
// root of its OWN color, pre-owned before any walk, and a consumer cone records
// contact overlap with it instead of claiming it.
TEST(ColorSynthCones, ArithCutIsOwnRoot) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_cut");
  auto  gio = lib.create_io("cones_cut");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);

  auto mul = create_typed_node(*g, Ntype_op::Mult, 16);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(mul, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(mul, 0));

  auto use = create_typed_node(*g, Ntype_op::Xor, 16);
  mul.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(use, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(use, 0));
  auto flop = make_flop(*g, use.create_driver_pin(0), 16);

  Color_synth(raw_opts(), "cones").label(g.get());

  EXPECT_NE(node_color_of(mul), livehd::color::NO_COLOR);
  EXPECT_NE(node_color_of(mul), node_color_of(use)) << "an arithmetic cut owns its color outright";
  EXPECT_EQ(node_color_of(use), node_color_of(flop));
}

TEST(ColorSynthCones, PassCanDisableArithmeticBoundariesForExperiments) {
  if (!Pass::eprp.get_method("pass.color")) {
    Pass_color::setup();
  }
  for (auto op : {Ntype_op::Sum, Ntype_op::Mult}) {
    auto& lib = livehd::Hhds_graph_library::instance(op == Ntype_op::Sum ? "lg_stop_sum" : "lg_stop_mult");
    auto  io  = lib.create_io("stop_arith");
    io->add_input("a", 8);
    io->add_input("b", 8);
    auto g          = io->create_graph();
    auto arithmetic = create_typed_node(*g, op, 16);
    g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(arithmetic, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(arithmetic, 0));
    auto use = create_typed_node(*g, Ntype_op::Xor, 16);
    arithmetic.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(use, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(use, 0));
    make_flop(*g, use.create_driver_pin(0), 16);
    for (const char* stop : {"true", "false"}) {
      Eprp_var var;
      var.add(g);
      Pass::eprp.run_method_now("pass.color",
                                var,
                                {
                                    {       "alg",  "synth"},
                                    {      "hier",  "false"},
                                    {  "max_gate", "100000"},
                                    {"stop_arith",     stop}
      });
      EXPECT_EQ(node_color_of(arithmetic) == node_color_of(use), std::string_view{stop} == "false");
    }
  }
}

// Two default profiles differing ONLY in the stop_* cuts: `abc` cuts at every
// stop_* operator (smaller ABC regions), `usyn` keeps a color register to
// register so the domino mapper sees whole clock-to-clock cones. An explicit
// stop_* setting beats either profile.
TEST(ColorSynthCones, MapperProfileSuppliesStopDefaultsAndExplicitWins) {
  if (!Pass::eprp.get_method("pass.color")) {
    Pass_color::setup();
  }
  auto& lib = livehd::Hhds_graph_library::instance("lg_mapper_profile");
  auto  io  = lib.create_io("mapper_profile");
  io->add_input("a", 8);
  io->add_input("b", 8);
  auto g   = io->create_graph();
  auto sum = create_typed_node(*g, Ntype_op::Sum, 16);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  auto use = create_typed_node(*g, Ntype_op::Xor, 16);
  sum.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(use, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(use, 0));
  make_flop(*g, use.create_driver_pin(0), 16);
  struct Case {
    const char* mapper;
    const char* stop_arith;  // "" = left to the profile
    bool        merged;
  };
  for (const auto& c : {
           Case{ "abc",      "", false},
           Case{"usyn",      "",  true},
           Case{"usyn",  "true", false},
           Case{ "abc", "false",  true}
  }) {
    Eprp_var            var;
    Eprp_var::Eprp_dict labels{
        {     "alg",  "synth"},
        {    "hier",  "false"},
        {"max_gate", "100000"},
        {  "mapper", c.mapper}
    };
    if (*c.stop_arith != '\0') {
      labels["stop_arith"] = c.stop_arith;
    }
    var.add(g);
    Pass::eprp.run_method_now("pass.color", var, labels);
    EXPECT_EQ(node_color_of(sum) == node_color_of(use), c.merged) << c.mapper << " stop_arith='" << c.stop_arith << "'";
  }
  Eprp_var bad;
  bad.add(g);
  EXPECT_ANY_THROW(Pass::eprp.run_method_now("pass.color",
                                             bad,
                                             {
                                                 {   "alg", "synth"},
                                                 {  "hier", "false"},
                                                 {"mapper", "yosys"}
  }));
}

// A graph output is a root like a register: output-only logic gets a cone
// rather than falling through to the totality fallback as singletons.
TEST(ColorSynthCones, OutputsAreRoots) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_out");
  auto  gio = lib.create_io("cones_out");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  gio->add_output("y", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);

  auto deep = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(deep, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(deep, 0));
  auto top = create_typed_node(*g, Ntype_op::And, 8);
  deep.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(top, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(top, 0));
  top.create_driver_pin(0).connect_sink(g->get_output_pin("y"));

  Color_synth(raw_opts(), "cones").label(g.get());

  EXPECT_EQ(uncolored_count(g.get()), 0u);
  EXPECT_EQ(color_count(g.get()), 1u) << "one output root, one cone";
  EXPECT_EQ(node_color_of(deep), node_color_of(top));
}

// A Memory is ONE hard-stop node with ONE anchor color; its per-port roots color
// the logic AROUND it. Two ports whose address logic is disjoint therefore give
// two different cones, and nothing is left uncolored.
TEST(ColorSynthCones, MemoryPortsAreRoots) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_mem");
  auto  gio = lib.create_io("cones_mem");
  gio->add_input("a0", 8);
  gio->add_input("a1", 8);
  gio->add_input("d", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a0"), 8);
  set_bits(g->get_input_pin("a1"), 8);
  set_bits(g->get_input_pin("d"), 8);

  auto addr0 = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a0").connect_sink(livehd::graph_util::setup_sink_pid(addr0, 0));
  g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_pid(addr0, 0));
  auto addr1 = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a1").connect_sink(livehd::graph_util::setup_sink_pid(addr1, 0));
  g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_pid(addr1, 0));

  auto mem = create_typed_node(*g, Ntype_op::Memory);
  addr0.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(mem, 0));  // port 0 addr
  g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_pid(mem, 3));       // port 0 din
  const auto stride = static_cast<hhds::Port_id>(Ntype::Memory_port_stride);
  addr1.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(mem, stride));  // port 1 addr

  Color_synth(raw_opts(), "cones").label(g.get());

  EXPECT_EQ(uncolored_count(g.get()), 0u);
  EXPECT_NE(node_color_of(mem), livehd::color::NO_COLOR) << "the memory node itself carries one color";
  EXPECT_NE(node_color_of(addr0), node_color_of(addr1)) << "each logical port seeds its own cone";
}

// Determinism is a property of the ROOT ORDER and the renumber, not of hash
// iteration: two runs must agree exactly, ids must be dense from 1, and the
// first partitionable node in forward order must be color 1.
TEST(ColorSynthCones, DeterministicDenseIds) {
  auto f1 = two_flops_sharing("lgdb_cones_det1");
  Color_synth(capped_opts(1000), "cones").label(f1.g.get());
  std::vector<int32_t> first;
  for (auto n : f1.g->body().nodes(hhds::Node_order::forward)) {
    if (is_partitionable(n)) {
      first.emplace_back(node_color_of(n));
    }
  }

  Color_synth(capped_opts(1000), "cones").label(f1.g.get());  // label twice
  std::vector<int32_t> second;
  for (auto n : f1.g->body().nodes(hhds::Node_order::forward)) {
    if (is_partitionable(n)) {
      second.emplace_back(node_color_of(n));
    }
  }
  EXPECT_EQ(first, second);

  auto f2 = two_flops_sharing("lgdb_cones_det2");
  Color_synth(raw_opts(), "cones").label(f2.g.get());
  int32_t                      max_id = 0;
  absl::flat_hash_set<int32_t> ids;
  bool                         saw_first = false;
  for (auto n : f2.g->body().nodes(hhds::Node_order::forward)) {
    if (!is_partitionable(n)) {
      continue;
    }
    const auto c = node_color_of(n);
    if (!saw_first) {
      EXPECT_EQ(c, 1) << "the first partitionable node in forward order is color 1";
      saw_first = true;
    }
    ids.insert(c);
    max_id = std::max(max_id, c);
  }
  EXPECT_EQ(static_cast<size_t>(max_id), ids.size()) << "ids are dense 1..k";
}

// Source-seeded (block-attribute) nodes are the user's. They are a WALL: never
// traversed, never claimed, never in a pair, and the algorithm's own ids land
// above the max seeded id.
TEST(ColorSynthCones, SeededIsAWall) {
  constexpr int32_t kSeededId = 7;

  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_seeded");
  auto  gio = lib.create_io("cones_seeded");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  gio->add_input("c", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);

  auto deep = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(deep, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(deep, 0));
  auto wall = create_typed_node(*g, Ntype_op::And, 8);
  deep.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(wall, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(wall, 0));
  auto near = create_typed_node(*g, Ntype_op::Or, 8);
  wall.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(near, 0));
  g->get_input_pin("c").connect_sink(livehd::graph_util::setup_sink_pid(near, 0));
  auto flop = make_flop(*g, near.create_driver_pin(0), 8);

  livehd::graph_util::set_color(wall, kSeededId);
  livehd::color::set_coloring_info(g.get(), R"({"schema_version":1,"algorithm":"block-attr","params":{}})");
  ASSERT_TRUE(livehd::color::has_seeded_coloring(g.get()));

  Color_synth(capped_opts(1000), "cones").label(g.get());

  EXPECT_EQ(node_color_of(wall), kSeededId) << "the seeded region keeps its exact id";
  EXPECT_GT(node_color_of(near), kSeededId) << "algorithm ids shift above the max seeded id";
  EXPECT_GT(node_color_of(deep), kSeededId);
  EXPECT_NE(node_color_of(near), node_color_of(deep)) << "the wall was never traversed, so the two never merged";
  EXPECT_EQ(node_color_of(near), node_color_of(flop));
}

// A register fed by ANOTHER register opens a color of its own. Joining it would
// weld two pipeline stages through exactly the boundary this algorithm places,
// and which of the two forward order happened to reach first would decide it --
// the same reason Color_synth::data_cone_id refuses a cut driver.
TEST(ColorSynthCones, RegisterFedByRegisterIsItsOwnColor) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_chain");
  auto  gio = lib.create_io("cones_chain");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);

  auto data = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));

  auto f1 = make_flop(*g, data.create_driver_pin(0), 8);
  auto f2 = make_flop(*g, f1.create_driver_pin(0), 8);  // straight shift stage
  auto f3 = make_flop(*g, f2.create_driver_pin(0), 8);

  Color_synth(capped_opts(100000), "cones").label(g.get());

  EXPECT_EQ(node_color_of(f1), node_color_of(data)) << "the first stage is its logic plus the register it writes";
  EXPECT_NE(node_color_of(f2), node_color_of(f1)) << "a register fed by a register never joins it";
  EXPECT_NE(node_color_of(f3), node_color_of(f2));
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

// A hub cone shared by several register cones merges with them LARGEST OVERLAP
// FIRST. With a cap that admits exactly one merge, the heaviest sharer wins and
// the rest keep their boundary to the hub.
TEST(ColorSynthCones, HubMergesInOverlapOrder) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_hub");
  auto  gio = lib.create_io("cones_hub");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);

  // The hub cone: hub2 (3*8=24) behind hub1 (8). Whoever roots first owns both.
  auto hub2 = create_typed_node(*g, Ntype_op::Xor, 8);  // 24
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(hub2, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(hub2, 0));
  auto hub1 = create_typed_node(*g, Ntype_op::And, 8);  // 8
  hub2.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(hub1, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(hub1, 0));

  // Flop H owns the hub (created first => rooted first). Flop S shares BOTH hub
  // nodes (overlap 32); flop T only reaches hub1 (overlap 8).
  auto flop_h = make_flop(*g, hub1.create_driver_pin(0), 8);

  auto s_use = create_typed_node(*g, Ntype_op::Or, 8);  // 8
  hub1.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(s_use, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(s_use, 0));
  auto flop_s = make_flop(*g, s_use.create_driver_pin(0), 8);

  auto t_use = create_typed_node(*g, Ntype_op::Or, 8);  // 8
  hub1.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(t_use, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(t_use, 0));
  auto flop_t = make_flop(*g, t_use.create_driver_pin(0), 8);

  // hub = 8 + 24 = 32, S = 8, T = 8. Both sharers see overlap 32 (they walk the
  // whole hub cone), so the tie breaks on the smaller id -- S, rooted first.
  // 32 + 8 = 40 fits; a second merge would be 40 + 8 = 48 and does not.
  Color_synth(capped_opts(40), "cones").label(g.get());

  EXPECT_EQ(node_color_of(s_use), node_color_of(hub1)) << "the first-ranked sharer merged into the hub";
  EXPECT_NE(node_color_of(t_use), node_color_of(hub1)) << "the cap refused the second merge";
  EXPECT_EQ(node_color_of(flop_h), node_color_of(hub1));
  EXPECT_EQ(node_color_of(flop_t), node_color_of(t_use));
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

// A cones color is NOT a connected component, which is why the pass records
// "packed":true unconditionally: here the merge of A and B produces one id
// spanning two clouds whose only graph path runs through a node color C owns.
// Without the flag pass.partition's component split would shred it back apart.
TEST(ColorSynthCones, MergedColorMaySpanTwoClouds) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_packed");
  auto  gio = lib.create_io("cones_packed");
  gio->add_input("a", 32);
  gio->add_input("b", 32);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 32);
  set_bits(g->get_input_pin("b"), 32);

  auto w = create_typed_node(*g, Ntype_op::Xor, 32);  // 96
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(w, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(w, 0));
  auto u = create_typed_node(*g, Ntype_op::And, 8);  // 8
  w.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(u, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(u, 0));
  auto m = create_typed_node(*g, Ntype_op::Xor, 32);  // 96
  w.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(m, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(m, 0));
  auto v = create_typed_node(*g, Ntype_op::Or, 8);  // 8
  m.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(v, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(v, 0));

  // Creation order fixes the root order: A first (claims u and w), then C
  // (claims m, records overlap 96 on w), then B (claims v, records 96 on m and
  // 96 on w). A=104, C=96, B=8.
  auto flop_a = make_flop(*g, u.create_driver_pin(0), 8);
  auto flop_c = make_flop(*g, m.create_driver_pin(0), 32);
  auto flop_b = make_flop(*g, v.create_driver_pin(0), 8);

  // A+C = 200 and C+B = 104+... are both over 150; A+B = 112 fits.
  Color_synth(capped_opts(150), "cones").label(g.get());

  EXPECT_EQ(node_color_of(u), node_color_of(v)) << "A and B merged on their shared sub-cone";
  EXPECT_NE(node_color_of(m), node_color_of(u)) << "the node between them stayed in its own color";
  EXPECT_EQ(node_color_of(w), node_color_of(u));
  EXPECT_EQ(node_color_of(flop_a), node_color_of(u));
  EXPECT_EQ(node_color_of(flop_b), node_color_of(v));
  EXPECT_EQ(node_color_of(flop_c), node_color_of(m));
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

// A COMBINATIONAL CYCLE has no sink in the uncolored subgraph -- every member
// still has an uncolored consumer -- so the leftover sweep cannot see it. It is
// what the totality fallback exists for, and what walk_root's epoch stamp has to
// terminate on. Without either, this hangs or leaves NO_COLOR nodes that
// pass.partition warns about and pass.analyze flags.
TEST(ColorSynthCones, IsolatedCombinationalCycleIsColored) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_cycle");
  auto  gio = lib.create_io("cones_cycle");
  gio->add_input("a", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);

  // x -> y -> x, reachable from nothing that a register cone roots on.
  auto x = create_typed_node(*g, Ntype_op::And, 8);
  auto y = create_typed_node(*g, Ntype_op::Or, 8);
  x.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(y, 0));
  y.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(x, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(x, 0));

  // An ordinary register cone alongside it, so the cycle is not the whole graph.
  auto data = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
  auto flop = make_flop(*g, data.create_driver_pin(0), 8);

  Color_synth(raw_opts(), "cones").label(g.get());

  EXPECT_EQ(uncolored_count(g.get()), 0u) << "the totality fallback must reach an isolated comb cycle";
  EXPECT_NE(node_color_of(x), livehd::color::NO_COLOR);
  EXPECT_NE(node_color_of(y), livehd::color::NO_COLOR);
  EXPECT_EQ(node_color_of(flop), node_color_of(data));
}

// pass.abc builds a runtime right shift's barrel only to the width its
// CONSTANT-mask consumers demand, and only while the two share a region
// (synthesis_cost.hpp ColorSize.WideSraUsesNarrowSliceDemand). claim_sra_group
// keeps them together where ownership permits -- without it the slice lands in
// another color and abc rebuilds the full-width barrel.
TEST(ColorSynthCones, RuntimeSraKeepsItsConstantMaskSlice) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_sra");
  auto  gio = lib.create_io("cones_sra");
  gio->add_input("a", 64);
  gio->add_input("amt", 6);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 64);
  set_bits(g->get_input_pin("amt"), 6);

  auto sra = create_typed_node(*g, Ntype_op::SRA, 64);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(sra, 0));    // a
  g->get_input_pin("amt").connect_sink(livehd::graph_util::setup_sink_pid(sra, 1));  // b: RUNTIME amount
  auto sra_d = sra.create_driver_pin(0);
  set_bits(sra_d, 64);

  // A constant-mask Get_mask over the shift: the narrow slice abc would build a
  // prefix for. `mask` is sink pid 2 (cell.cpp), NOT 1.
  auto slice = create_typed_node(*g, Ntype_op::Get_mask, 8);
  sra_d.connect_sink(livehd::graph_util::setup_sink_pid(slice, 0));
  livehd::graph_util::connect_bit_range(slice, 0, 8);
  auto slice_d = slice.create_driver_pin(0);
  set_bits(slice_d, 8);

  // The slice feeds ONE register; the shift itself feeds a SECOND, so first-wins
  // could otherwise split the pair across the two cones.
  auto other = create_typed_node(*g, Ntype_op::And, 64);
  sra_d.connect_sink(livehd::graph_util::setup_sink_pid(other, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(other, 0));
  auto flop_wide   = make_flop(*g, other.create_driver_pin(0), 64);
  auto flop_narrow = make_flop(*g, slice_d, 8);

  Color_synth(raw_opts(), "cones").label(g.get());

  EXPECT_EQ(uncolored_count(g.get()), 0u);
  EXPECT_EQ(node_color_of(slice), node_color_of(sra)) << "a runtime SRA keeps its constant-mask slice";
  EXPECT_EQ(node_color_of(flop_wide), node_color_of(other));
  EXPECT_NE(node_color_of(flop_narrow), livehd::color::NO_COLOR);
}

// ---------------------------------------------------------------------------
// The forward option (phase 2)
// ---------------------------------------------------------------------------

namespace {

// data -> regA -> regB -> regC, a plain shift register. Each stage after the
// first is a ONE-NODE color by ruling 4 (its din driver is a register, so its
// root's walk claims nothing and it records no overlap) -- exactly the singleton
// tail the forward option exists to collect.
struct Chain_fixture {
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class             data, ra, rb, rc;
};

Chain_fixture shift_chain(const char* dir) {
  auto& lib = livehd::Hhds_graph_library::instance(dir);
  auto  gio = lib.create_io("cones_fwd_chain");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);
  auto data = create_typed_node(*g, Ntype_op::Xor, 8);  // 24
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
  auto ra = make_flop(*g, data.create_driver_pin(0), 8);
  auto rb = make_flop(*g, ra.create_driver_pin(0), 8);
  auto rc = make_flop(*g, rb.create_driver_pin(0), 8);
  return {g, data, ra, rb, rc};
}

}  // namespace

// Raw API options are inert: the chain stays as one color per stage,
// because none of those colors shares a sub-cone with anything.
TEST(ColorSynthCones, RawOptionsLeaveForwardOff) {
  auto f = shift_chain("lgdb_cones_fwd_off");
  Color_synth(capped_opts(100000), "cones").label(f.g.get());

  EXPECT_EQ(node_color_of(f.ra), node_color_of(f.data));
  EXPECT_NE(node_color_of(f.rb), node_color_of(f.ra));
  EXPECT_NE(node_color_of(f.rc), node_color_of(f.rb));
  EXPECT_EQ(color_count(f.g.get()), 3u);
}

TEST(ColorSynthCones, PassDefaultsForwardAllAndAllowsExplicitOff) {
  if (!Pass::eprp.get_method("pass.color")) {
    Pass_color::setup();
  }
  for (const char* mode : {"default", "false", "all"}) {
    auto     f = shift_chain(std::string{"lgdb_cones_pass_fwd_"}.append(mode).c_str());
    Eprp_var var;
    var.add(f.g);
    // The chain is three tiny stages: without the small-color floor, so the
    // forward merge alone decides whether they fuse.
    Eprp_var::Eprp_dict labels{
        {            "alg", "synth"},
        {           "hier", "false"},
        {"min_color_nodes",     "0"}
    };
    if (std::string_view{mode} != "default") {
      labels["forward"] = mode;
    }
    Pass::eprp.run_method_now("pass.color", var, labels);
    EXPECT_EQ(var.get("mode"), "cones");
    EXPECT_TRUE(var.get("ctrl_cones").empty());  // left to the mapper profile (abc: true)
    EXPECT_EQ(var.get("max_gate"), "30000");
    EXPECT_EQ(color_count(f.g.get()), std::string_view{mode} == "false" ? 3u : 1u) << mode;
  }
}

TEST(ColorSynthCones, ForwardDefaultDoesNotBreakOtherSynthesisModes) {
  if (!Pass::eprp.get_method("pass.color")) {
    Pass_color::setup();
  }
  for (const char* mode : {"synth", "pipe"}) {
    auto     f = shift_chain(std::string{"lgdb_cones_pass_legacy_"}.append(mode).c_str());
    Eprp_var var;
    var.add(f.g);
    EXPECT_NO_THROW(Pass::eprp.run_method_now("pass.color",
                                              var,
                                              {
                                                  { "alg", "synth"},
                                                  {"mode",    mode},
                                                  {"hier", "false"}
    }));
    EXPECT_EQ(uncolored_count(f.g.get()), 0u);
  }
}

// With the option on, the chain packs: each register merges across its Q into
// the color it drives, smallest combined size first, and keeps going while it
// fits. A shift-register flop predicts ZERO AIG, so nothing here ever stops it.
TEST(ColorSynthCones, ForwardFusesARegisterChain) {
  for (const char* mode : {"pair", "all"}) {
    auto f = shift_chain(std::string{"lgdb_cones_fwd_on_"}.append(mode).c_str());
    Color_synth(fwd_opts(100000, mode), "cones").label(f.g.get());

    EXPECT_EQ(node_color_of(f.ra), node_color_of(f.rb)) << "mode " << mode;
    EXPECT_EQ(node_color_of(f.rb), node_color_of(f.rc)) << "mode " << mode;
    EXPECT_EQ(color_count(f.g.get()), 1u) << "mode " << mode;
  }
}

// "merge forward between Q and DIN (not enable)". Following Q into a register's
// enable would re-weld the control cone that the backward walk deliberately
// split off, so an enable-only consumer is not a forward candidate at all.
TEST(ColorSynthCones, ForwardNeverFollowsEnable) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cones_fwd_en");
  auto  gio = lib.create_io("cones_fwd_en");
  gio->add_input("a", 8);
  gio->add_input("b", 8);
  gio->add_input("c", 8);
  gio->add_input("d", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("a"), 8);
  set_bits(g->get_input_pin("b"), 8);

  auto da = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(da, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(da, 0));
  auto ra = make_flop(*g, da.create_driver_pin(0), 8);

  auto db = create_typed_node(*g, Ntype_op::And, 8);
  g->get_input_pin("c").connect_sink(livehd::graph_util::setup_sink_pid(db, 0));
  g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_pid(db, 0));
  auto rb = make_flop(*g, db.create_driver_pin(0), 8);
  ra.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(rb, 4));  // Q -> ENABLE only

  Color_synth(fwd_opts(100000, "pair"), "cones").label(g.get());

  EXPECT_NE(node_color_of(ra), node_color_of(rb)) << "Q reached rb only through its enable";
  EXPECT_EQ(node_color_of(ra), node_color_of(da));
  EXPECT_EQ(node_color_of(rb), node_color_of(db));
}

namespace {

// flopA <- xorA <- shared -> andB -> flopB   (the two share `shared`, overlap 24)
// flopA.Q -> fwd -> flopC                    (no overlap with anything)
// weights: A = xorA 24 + shared 24 = 48, B = andB 8 = 8, C = fwd 8 = 8.
struct Order_fixture {
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class             xor_a, and_b, fwd, fa, fb, fc;
};

Order_fixture order_fixture(const char* dir) {
  auto& lib = livehd::Hhds_graph_library::instance(dir);
  auto  gio = lib.create_io("cones_fwd_order");
  gio->add_input("i0", 8);
  gio->add_input("i1", 8);
  auto g = gio->create_graph();
  set_bits(g->get_input_pin("i0"), 8);
  set_bits(g->get_input_pin("i1"), 8);

  auto shared = create_typed_node(*g, Ntype_op::Xor, 8);  // 24
  g->get_input_pin("i0").connect_sink(livehd::graph_util::setup_sink_pid(shared, 0));
  g->get_input_pin("i1").connect_sink(livehd::graph_util::setup_sink_pid(shared, 0));
  auto xor_a = create_typed_node(*g, Ntype_op::Xor, 8);  // 24
  shared.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(xor_a, 0));
  g->get_input_pin("i0").connect_sink(livehd::graph_util::setup_sink_pid(xor_a, 0));
  auto and_b = create_typed_node(*g, Ntype_op::And, 8);  // 8
  shared.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(and_b, 0));
  g->get_input_pin("i1").connect_sink(livehd::graph_util::setup_sink_pid(and_b, 0));

  auto fa  = make_flop(*g, xor_a.create_driver_pin(0), 8);
  auto fb  = make_flop(*g, and_b.create_driver_pin(0), 8);
  auto fwd = create_typed_node(*g, Ntype_op::And, 8);  // 8
  fa.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(fwd, 0));
  g->get_input_pin("i1").connect_sink(livehd::graph_util::setup_sink_pid(fwd, 0));
  auto fc = make_flop(*g, fwd.create_driver_pin(0), 8);
  return {g, xor_a, and_b, fwd, fa, fb, fc};
}

}  // namespace

// THE ordering ruling. At max_gate=56 exactly one merge fits, and the two orders
// disagree about which:
//   forward first  -> A(48)+C(8) = 56 fits, then A'(56)+B(8) = 64 refused: the
//                     shared backward sub-cone stays SPLIT.
//   backward first -> A(48)+B(8) = 56 fits, then A'(56)+C(8) = 64 refused.
// The backward cones are what ABC optimizes, so they get first claim on the
// budget and forward spends only the remainder.
TEST(ColorSynthCones, BackwardMergeGetsTheBudgetBeforeForward) {
  auto f = order_fixture("lgdb_cones_fwd_order");
  Color_synth(fwd_opts(56, "pair"), "cones").label(f.g.get());

  EXPECT_EQ(node_color_of(f.xor_a), node_color_of(f.and_b)) << "the overlapping backward pair merged first";
  EXPECT_NE(node_color_of(f.fwd), node_color_of(f.xor_a)) << "the forward candidate was left the leftover budget, and 64 > 56";
}

// One predicted gate of headroom is all it takes: at 64 the forward merge fires
// after the backward one, and the whole thing becomes a single color.
TEST(ColorSynthCones, ForwardSpendsWhateverTheBackwardMergeLeaves) {
  auto f = order_fixture("lgdb_cones_fwd_order_room");
  Color_synth(fwd_opts(64, "pair"), "cones").label(f.g.get());

  EXPECT_EQ(node_color_of(f.xor_a), node_color_of(f.and_b));
  EXPECT_EQ(node_color_of(f.fwd), node_color_of(f.xor_a));
  EXPECT_EQ(node_color_of(f.fc), node_color_of(f.fa));
}

// pair vs all, on the shape that separates them. regA (24) drives two colors
// off its Q: a small one X (8) and a big one Y (96). Nothing overlaps, so the
// backward phase merges nothing and this isolates phase 2. At max_gate=100:
//   pair -> ranks (A,X)=32 and (A,Y)=120; the small one fires, the big one is
//           then refused at 32+96=128. regA ends up with X.
//   all  -> one all-or-nothing candidate {A,X,Y} = 128 > 100, so NOTHING fires.
// This is exactly the trade the lhdsuite A/B has to settle: `all` keeps the Q
// net whole at the cost of firing far less often.
TEST(ColorSynthCones, PairFiresWhereAllRefuses) {
  const auto build = [](const char* dir, const char* mode) {
    auto& lib = livehd::Hhds_graph_library::instance(dir);
    auto  gio = lib.create_io("cones_fwd_pva");
    gio->add_input("a", 32);
    gio->add_input("b", 32);
    gio->add_input("c", 32);
    gio->add_input("d", 32);
    auto g = gio->create_graph();
    set_bits(g->get_input_pin("a"), 32);
    set_bits(g->get_input_pin("b"), 32);

    auto da = create_typed_node(*g, Ntype_op::Xor, 8);  // 24
    g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(da, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(da, 0));
    auto ra = make_flop(*g, da.create_driver_pin(0), 8);

    auto n1 = create_typed_node(*g, Ntype_op::And, 8);  // 8
    ra.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(n1, 0));
    g->get_input_pin("c").connect_sink(livehd::graph_util::setup_sink_pid(n1, 0));
    auto rb = make_flop(*g, n1.create_driver_pin(0), 8);

    auto n2 = create_typed_node(*g, Ntype_op::Xor, 32);  // 96
    ra.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(n2, 0));
    g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_pid(n2, 0));
    auto rc = make_flop(*g, n2.create_driver_pin(0), 32);

    Color_synth(fwd_opts(100, mode), "cones").label(g.get());
    struct R {
      int ra, n1, n2;
    };
    (void)rb;
    (void)rc;
    return R{node_color_of(ra), node_color_of(n1), node_color_of(n2)};
  };

  const auto p = build("lgdb_cones_pva_pair", "pair");
  EXPECT_EQ(p.ra, p.n1) << "pair merged the small Q consumer";
  EXPECT_NE(p.ra, p.n2) << "and then refused the big one at 128 > 100";

  const auto a = build("lgdb_cones_pva_all", "all");
  EXPECT_NE(a.ra, a.n1) << "all-or-nothing: the whole Q fanout is 128 > 100, so nothing merged";
  EXPECT_NE(a.ra, a.n2);
}

TEST(ColorSynthCones, ControlMergesMuxAndEnableOverlapWithoutCopies) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_shared");
  auto  io  = lib.create_io("ctrl_shared");
  io->add_input("a", 1);
  io->add_input("b", 1);
  io->add_input("c", 1);
  io->add_input("e", 1);
  io->add_input("d", 8);
  io->add_output("y", 8);
  io->add_output("z", 8);
  auto g      = io->create_graph();
  auto shared = create_typed_node(*g, Ntype_op::And, 1);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(shared, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(shared, 0));
  auto decode = [&](const char* p) {
    auto n = create_typed_node(*g, Ntype_op::Xor, 1);
    shared.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    g->get_input_pin(p).connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    return n;
  };
  auto s1 = decode("a"), s2 = decode("b");
  auto mux = [&](const hhds::Node_class& s, const char* out) {
    auto n = create_typed_node(*g, Ntype_op::Mux, 8);
    s.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_pid(n, 1));
    create_const(*g, *Dlop::create_integer(0)).connect_sink(livehd::graph_util::setup_sink_pid(n, 2));
    n.create_driver_pin(0).connect_sink(g->get_output_pin(out));
    return n;
  };
  auto m1 = mux(s1, "y"), m2 = mux(s2, "z");
  auto f1 = make_flop(*g, g->get_input_pin("d"), 8);
  auto f2 = make_flop(*g, g->get_input_pin("d"), 8);
  s1.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(f1, 4));
  s2.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(f2, 4));
  auto mem = create_typed_node(*g, Ntype_op::Memory, 8);
  s1.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(mem, 4));
  s2.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(mem, 13));
  auto independent = create_typed_node(*g, Ntype_op::Or, 1);
  g->get_input_pin("c").connect_sink(livehd::graph_util::setup_sink_pid(independent, 0));
  g->get_input_pin("e").connect_sink(livehd::graph_util::setup_sink_pid(independent, 0));
  auto f3 = make_flop(*g, g->get_input_pin("d"), 8);
  independent.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(f3, 4));
  auto opts       = capped_opts(1000000);
  opts.ctrl_cones = true;
  opts.forward    = "all";
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(s1), node_color_of(s2));
  EXPECT_EQ(node_color_of(s1), node_color_of(m1));
  EXPECT_EQ(node_color_of(s2), node_color_of(m2));
  EXPECT_NE(node_color_of(f1), node_color_of(m1));
  EXPECT_NE(node_color_of(f2), node_color_of(m1));
  EXPECT_FALSE(mem.attr(livehd::attrs::ctrl_members).has());
  EXPECT_NE(node_color_of(independent), node_color_of(m1));
  EXPECT_NE(node_color_of(independent), node_color_of(f3));
  auto info = g->get_input_node().attr(livehd::attrs::ctrl_stats).get();
  EXPECT_NE(info.find("\"mux_groups\":1"), std::string::npos);
  EXPECT_NE(info.find("\"enable_groups\":1"), std::string::npos);
  // One id and one trailing space: the wire format pass.partition parses. It no
  // longer counts memberships -- a node carries exactly one control color.
  auto memberships = shared.attr(livehd::attrs::ctrl_members);
  ASSERT_TRUE(memberships.has());
  EXPECT_EQ(std::count(memberships.get().begin(), memberships.get().end(), ' '), 1);
  EXPECT_EQ(uncolored_count(g.get()), 0);
  // Recoloring with the experiment off must erase its pass-local channel.
  opts.ctrl_cones = false;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_FALSE(shared.attr(livehd::attrs::ctrl_members).has());
}

TEST(ColorSynthCones, SharedControlConesMergeOnlyWithinTheColorBudget) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_budget");
  auto  io  = lib.create_io("ctrl_budget");
  for (auto name : {"a", "b"}) {
    io->add_input(name, 1);
  }
  io->add_input("d", 8);
  for (auto name : {"y1", "y2"}) {
    io->add_output(name, 8);  // an unread mux is dead logic and shapes no color
  }
  auto g      = io->create_graph();
  auto select = create_typed_node(*g, Ntype_op::And, 1);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(select, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(select, 0));
  const auto mux = [&]() {
    auto m = create_typed_node(*g, Ntype_op::Mux, 8);
    select.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(m, 0));
    g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_pid(m, 1));
    create_const(*g, *Dlop::create_integer(0)).connect_sink(livehd::graph_util::setup_sink_pid(m, 2));
    return m;
  };
  auto m1 = mux(), m2 = mux();
  m1.create_driver_pin(0).connect_sink(g->get_output_pin("y1"));
  m2.create_driver_pin(0).connect_sink(g->get_output_pin("y2"));
  auto flop = make_flop(*g, g->get_input_pin("d"), 8);
  select.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(flop, 4));
  const auto single = livehd::graph_util::predict_abc_size(m1);
  const auto decode = livehd::graph_util::predict_abc_size(select);
  ASSERT_GT(single, 0u);
  for (bool explicit_control_cap : {false, true}) {
    auto opts          = capped_opts(explicit_control_cap ? 2 * single + decode : single + decode);
    opts.ctrl_cones    = true;
    opts.forward       = "all";
    opts.ctrl_max_gate = explicit_control_cap ? single + decode : 0;
    Color_synth(opts, "cones").label(g.get());
    EXPECT_NE(node_color_of(m1), node_color_of(m2));
    EXPECT_NE(node_color_of(select), node_color_of(flop));
    absl::flat_hash_map<int, uint64_t> weights;
    for (auto node : {m1, m2, select}) {
      ASSERT_TRUE(node.attr(livehd::attrs::ctrl_members).has());
      weights[node_color_of(node)] += livehd::graph_util::predict_abc_size(node);
    }
    EXPECT_EQ(weights.size(), 2u);
    for (auto [color, weight] : weights) {
      EXPECT_LE(weight, single + decode) << color;
    }
  }
  auto opts       = capped_opts(2 * single + decode);
  opts.ctrl_cones = true;
  opts.forward    = "all";
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(m1), node_color_of(m2));
  EXPECT_EQ(node_color_of(m1), node_color_of(select));
  EXPECT_NE(node_color_of(m1), node_color_of(flop));
}

TEST(ColorSynthCones, MuxPlacementChangesDataBoundaryButKeepsSelectAndArithmeticSeparate) {
  if (!Pass::eprp.get_method("pass.color")) {
    Pass_color::setup();
  }
  for (bool mux_in_data : {false, true}) {
    auto& lib = livehd::Hhds_graph_library::instance(mux_in_data ? "lg_mux_data" : "lg_mux_control");
    auto  io  = lib.create_io("mux_policy");
    for (auto name : {"s", "t"}) {
      io->add_input(name, 1);
    }
    for (auto name : {"a", "b"}) {
      io->add_input(name, 8);
    }
    io->add_output("y", 16);  // an unread mux chain is dead logic and shapes no color
    auto g      = io->create_graph();
    auto select = create_typed_node(*g, Ntype_op::And, 1);
    g->get_input_pin("s").connect_sink(livehd::graph_util::setup_sink_pid(select, 0));
    g->get_input_pin("t").connect_sink(livehd::graph_util::setup_sink_pid(select, 0));
    auto sum = create_typed_node(*g, Ntype_op::Sum, 16);
    g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
    auto data = create_typed_node(*g, Ntype_op::Xor, 16);
    sum.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
    g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
    const auto mux = [&](hhds::Pin_class input) {
      auto m = create_typed_node(*g, Ntype_op::Mux, 16);
      select.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(m, 0));
      input.connect_sink(livehd::graph_util::setup_sink_pid(m, 1));
      data.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(m, 2));
      return m;
    };
    auto m1 = mux(g->get_input_pin("b"));
    auto m2 = mux(m1.create_driver_pin(0));
    m2.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
    auto flop = make_flop(*g, m2.create_driver_pin(0), 16);
    select.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(flop, 4));
    Eprp_var var;
    var.add(g);
    Pass::eprp.run_method_now("pass.color",
                              var,
                              {
                                  {            "alg",                        "synth"},
                                  {           "hier",                        "false"},
                                  {       "max_gate",                       "100000"},
                                  {       "stop_mux", mux_in_data ? "false" : "true"},
                                  {"min_color_nodes",                            "0"}
    });
    // stop_arith is left unset: the default `abc` mapper profile cuts at it.
    EXPECT_EQ(var.get("mapper"), "abc");
    EXPECT_EQ(var.get("stop_arith"), "");
    EXPECT_EQ(node_color_of(m1), node_color_of(m2));
    EXPECT_NE(node_color_of(select), node_color_of(data));
    EXPECT_NE(node_color_of(sum), node_color_of(data));
    EXPECT_NE(node_color_of(sum), node_color_of(m1));
    EXPECT_EQ(node_color_of(m1) == node_color_of(data), mux_in_data);
    EXPECT_EQ(node_color_of(m1) == node_color_of(select), !mux_in_data);
    EXPECT_EQ(m1.attr(livehd::attrs::ctrl_members).has(), !mux_in_data);
    EXPECT_EQ(uncolored_count(g.get()), 0u);
  }
}

TEST(ColorSynthCones, PrimarySelectStillOwnsItsMux) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_empty");
  auto  io  = lib.create_io("ctrl_empty");
  io->add_input("s", 1);
  io->add_input("a", 8);
  io->add_output("y", 8);
  auto g   = io->create_graph();
  auto mux = create_typed_node(*g, Ntype_op::Mux, 8);
  g->get_input_pin("s").connect_sink(livehd::graph_util::setup_sink_pid(mux, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(mux, 1));
  create_const(*g, *Dlop::create_integer(0)).connect_sink(livehd::graph_util::setup_sink_pid(mux, 2));
  mux.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  auto opts       = raw_opts();
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_TRUE(mux.attr(livehd::attrs::ctrl_members).has());
  EXPECT_NE(g->get_input_node().attr(livehd::attrs::ctrl_stats).get().find("\"mux_groups\":1"), std::string::npos);
}

TEST(ColorSynthCones, ControlRootsDeduplicateAndFloorLeavesData) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_dedupe");
  auto  io  = lib.create_io("ctrl_dedupe");
  io->add_input("a", 1);
  io->add_input("b", 1);
  io->add_input("d", 8);
  io->add_output("y", 8);
  io->add_output("z", 8);
  auto g   = io->create_graph();
  auto sel = create_typed_node(*g, Ntype_op::And, 1);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(sel, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(sel, 0));
  for (const auto* output : {"y", "z"}) {
    auto mux = create_typed_node(*g, Ntype_op::Mux, 8);
    sel.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(mux, 0));
    g->get_input_pin("d").connect_sink(livehd::graph_util::setup_sink_pid(mux, 1));
    create_const(*g, *Dlop::create_integer(0)).connect_sink(livehd::graph_util::setup_sink_pid(mux, 2));
    mux.create_driver_pin(0).connect_sink(g->get_output_pin(output));
  }
  auto opts       = capped_opts(1000);
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  auto info = g->get_input_node().attr(livehd::attrs::ctrl_stats).get();
  EXPECT_NE(info.find("\"mux_groups\":1"), std::string::npos);
  // Both mux roots reach the same `sel`: it must land in a control group at all.
  EXPECT_TRUE(sel.attr(livehd::attrs::ctrl_members).has());
  opts.ctrl_min_gate = 100;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_FALSE(sel.attr(livehd::attrs::ctrl_members).has());
  EXPECT_EQ(uncolored_count(g.get()), 0);
  // Accepted but inert under the two forward modes.
  opts.ctrl_min_gate = 0;
  for (const auto* alg : {"synth", "pipe"}) {
    Color_synth(opts, alg).label(g.get());
    EXPECT_FALSE(sel.attr(livehd::attrs::ctrl_members).has());
  }
}

TEST(ColorSynthCones, WideComparisonBelongsToControlClosure) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_wide_compare");
  auto  io  = lib.create_io("ctrl_wide_compare");
  io->add_input("a", 32);
  io->add_input("b", 32);
  io->add_output("y", 32);
  auto g = io->create_graph();
  set_bits(g->get_input_pin("a"), 32);
  set_bits(g->get_input_pin("b"), 32);
  auto lt = create_typed_node(*g, Ntype_op::LT, 1);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(lt, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(lt, 1));
  auto mux = create_typed_node(*g, Ntype_op::Mux, 32);
  lt.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(mux, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(mux, 1));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(mux, 2));
  mux.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  auto opts       = capped_opts(100000);
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_TRUE(lt.attr(livehd::attrs::ctrl_members).has());
  EXPECT_EQ(node_color_of(lt), node_color_of(mux));
  EXPECT_EQ(node_color_of(lt), 1);
}

TEST(ColorSynthCones, MuxChainsMergeButDataArmsAndDistinctPiSelectsStayOutside) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_chain");
  auto  io  = lib.create_io("ctrl_chain");
  for (auto name : {"s", "t", "u"}) {
    io->add_input(name, 1);
  }
  io->add_input("a", 8);
  io->add_input("b", 8);
  for (auto name : {"y", "z", "w"}) {
    io->add_output(name, 8);
  }
  auto g    = io->create_graph();
  auto data = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(data, 0));
  auto mux = [&](const char* select, hhds::Pin_class input) {
    auto m = create_typed_node(*g, Ntype_op::Mux, 8);
    g->get_input_pin(select).connect_sink(livehd::graph_util::setup_sink_pid(m, 0));
    input.connect_sink(livehd::graph_util::setup_sink_pid(m, 1));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(m, 2));
    return m;
  };
  auto m1 = mux("s", data.create_driver_pin(0));
  auto m2 = mux("t", m1.create_driver_pin(0));
  auto m3 = mux("u", data.create_driver_pin(0));
  auto m4 = mux("u", g->get_input_pin("a"));
  m2.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  m3.create_driver_pin(0).connect_sink(g->get_output_pin("z"));
  m4.create_driver_pin(0).connect_sink(g->get_output_pin("w"));
  auto opts       = capped_opts(1000000);
  opts.ctrl_cones = true;
  opts.forward    = "all";
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(m1), node_color_of(m2));
  EXPECT_EQ(node_color_of(m3), node_color_of(m4));
  EXPECT_NE(node_color_of(m1), node_color_of(m3));
  EXPECT_NE(node_color_of(data), node_color_of(m1));
  EXPECT_NE(node_color_of(data), node_color_of(m3));
  EXPECT_FALSE(data.attr(livehd::attrs::ctrl_members).has());
  EXPECT_EQ(uncolored_count(g.get()), 0);
}

// The runtime-shifter boundary is `stop_shift`'s to decide and NOTHING else's.
// It used to be tied to `ctrl_cones`, which made control grouping do double
// duty: turning it OFF (asking for LESS structure -- no separate control
// colors, no stopping at muxes) silently ARMED the barrel-shifter cut and
// produced MORE colors than leaving it on. Orthogonality is the contract now.
TEST(ColorSynthCones, ShiftBoundaryFollowsStopShiftNotCtrlCones) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_shift");
  auto  io  = lib.create_io("ctrl_shift");
  io->add_input("a", 32);
  io->add_input("b", 32);
  io->add_input("amount", 5);
  io->add_output("y", 32);
  io->add_output("z", 32);
  auto g = io->create_graph();
  for (auto name : {"a", "b"}) {
    set_bits(g->get_input_pin(name), 32);
  }
  set_bits(g->get_input_pin("amount"), 5);
  auto shift = create_typed_node(*g, Ntype_op::SHL, 32);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(shift, 0));
  g->get_input_pin("amount").connect_sink(livehd::graph_util::setup_sink_pid(shift, 1));
  auto sum = create_typed_node(*g, Ntype_op::Sum, 32);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  auto use = [&](hhds::Node_class n, const char* out) {
    auto x = create_typed_node(*g, Ntype_op::Or, 32);
    n.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(x, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(x, 0));
    x.create_driver_pin(0).connect_sink(g->get_output_pin(out));
    return x;
  };
  auto shifted = use(shift, "y"), added = use(sum, "z");
  auto opts = capped_opts(1000000);

  // Default: a runtime shifter is a ware module and gets its own color, exactly
  // as `stop_arith` gives the adder its own.
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_NE(node_color_of(shift), node_color_of(shifted)) << "stop_shift must isolate a runtime shifter";
  EXPECT_NE(node_color_of(sum), node_color_of(added)) << "stop_arith must isolate the adder";

  // ORTHOGONALITY, both directions: dropping control grouping must not change
  // where the shifter goes.
  opts.ctrl_cones = false;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_NE(node_color_of(shift), node_color_of(shifted)) << "ctrl_cones=false must not change the shift boundary";

  // stop_shift=false is what puts the shifter back with the logic that consumes
  // it, and it leaves the adder boundary alone.
  opts.stop_shift = false;
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(shift), node_color_of(shifted)) << "stop_shift=false must keep the shifter with its data";
  EXPECT_NE(node_color_of(sum), node_color_of(added)) << "stop_shift must not move the adder";

  opts.ctrl_cones = false;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(shift), node_color_of(shifted)) << "ctrl_cones=false must not re-arm the shift boundary";
}

// The same contract for wide comparisons. is_arith_cut isolates an LT/GT with an
// operand over 8 bits because it lowers to a subtraction; `stop_cmp` is how a
// design says it would rather have the one-bit result merged into the cone that
// consumes it, without moving real adders.
TEST(ColorSynthCones, StopCmpMergesWideComparisonButLeavesAdderBoundary) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_stop_cmp");
  auto  io  = lib.create_io("stop_cmp");
  io->add_input("a", 32);
  io->add_input("b", 32);
  io->add_output("y", 32);
  io->add_output("z", 32);
  auto g = io->create_graph();
  for (auto name : {"a", "b"}) {
    set_bits(g->get_input_pin(name), 32);
  }
  auto cmp = create_typed_node(*g, Ntype_op::LT, 1);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(cmp, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(cmp, 1));
  auto sum = create_typed_node(*g, Ntype_op::Sum, 32);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(sum, 0));
  auto use = [&](hhds::Node_class n, const char* out) {
    auto x = create_typed_node(*g, Ntype_op::Or, 32);
    n.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(x, 0));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(x, 0));
    x.create_driver_pin(0).connect_sink(g->get_output_pin(out));
    return x;
  };
  auto cmp_use = use(cmp, "y"), added = use(sum, "z");

  auto opts       = capped_opts(1000000);
  opts.ctrl_cones = false;  // no control grouping, so nothing else can claim cmp
  Color_synth(opts, "cones").label(g.get());
  EXPECT_NE(node_color_of(cmp), node_color_of(cmp_use)) << "stop_cmp must isolate a wide comparison";

  opts.stop_cmp = false;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(cmp), node_color_of(cmp_use)) << "stop_cmp=false must merge the comparison into its consumer";
  EXPECT_NE(node_color_of(sum), node_color_of(added)) << "stop_cmp must not move the adder";
}

TEST(ColorSynthCones, HotmuxAllControlsJoinAndDefaultStaysData) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_hotmux_pairs");
  auto  io  = lib.create_io("ctrl_hotmux_pairs");
  io->add_input("s", 1);
  io->add_input("t", 2);
  io->add_input("x", 3);
  io->add_input("a", 4);
  io->add_input("b", 5);
  io->add_output("y", 6);
  io->add_output("z", 7);
  auto g      = io->create_graph();
  auto shared = create_typed_node(*g, Ntype_op::EQ, 1);
  livehd::graph_util::setup_sink_pid(shared, 0).connect_driver(g->get_input_pin("x"));
  livehd::graph_util::setup_sink_pid(shared, 0).connect_driver(create_const(*g, *Dlop::create_integer(0)));
  auto fallback = create_typed_node(*g, Ntype_op::Xor, 8);
  livehd::graph_util::setup_sink_pid(fallback, 0).connect_driver(g->get_input_pin("a"));
  livehd::graph_util::setup_sink_pid(fallback, 0).connect_driver(g->get_input_pin("b"));
  auto make_hot = [&](const char* select, const char* out) {
    auto hot = create_typed_node(*g, Ntype_op::Hotmux, 8);
    livehd::graph_util::setup_sink_pid(hot, 0).connect_driver(g->get_input_pin(select));
    livehd::graph_util::setup_sink_pid(hot, 1).connect_driver(g->get_input_pin("a"));
    livehd::graph_util::setup_sink_pid(hot, 2).connect_driver(shared.create_driver_pin(0));
    livehd::graph_util::setup_sink_pid(hot, 3).connect_driver(create_const(*g, *Dlop::create_integer(9)));
    livehd::graph_util::setup_sink_pid(hot, 4).connect_driver(fallback.create_driver_pin(0));
    hot.create_driver_pin(0).connect_sink(g->get_output_pin(out));
    return hot;
  };
  auto first      = make_hot("s", "y");
  auto second     = make_hot("t", "z");
  auto opts       = capped_opts(1000000);
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(first), node_color_of(second));
  EXPECT_EQ(node_color_of(first), node_color_of(shared));
  EXPECT_NE(node_color_of(first), node_color_of(fallback));
  EXPECT_FALSE(fallback.attr(livehd::attrs::ctrl_members).has());
}

TEST(ColorSynthCones, MuxGroupKeepsInternalWiringButNotExternalData) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_wiring");
  auto  io  = lib.create_io("ctrl_wiring");
  io->add_input("s", 1);
  io->add_input("a", 8);
  io->add_input("b", 8);
  io->add_input("amount", 3);
  for (const auto* name : {"y", "z", "w"}) {
    io->add_output(name, 8);
  }
  auto g = io->create_graph();
  for (const auto* name : {"a", "b"}) {
    set_bits(g->get_input_pin(name), 8);
  }
  set_bits(g->get_input_pin("amount"), 3);
  auto mux = [&](hhds::Pin_class d) {
    auto n = create_typed_node(*g, Ntype_op::Mux, 8);
    g->get_input_pin("s").connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    d.connect_sink(livehd::graph_util::setup_sink_pid(n, 1));
    g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(n, 2));
    return n;
  };
  auto shift = [&](hhds::Pin_class d, hhds::Pin_class amount) {
    auto n = create_typed_node(*g, Ntype_op::SHL, 8);
    d.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    amount.connect_sink(livehd::graph_util::setup_sink_pid(n, 1));
    return n;
  };
  auto first = mux(g->get_input_pin("a"));
  auto fixed = shift(first.create_driver_pin(0), create_const(*g, *Dlop::create_integer(2)));
  auto mask  = create_typed_node(*g, Ntype_op::Get_mask, 8);
  fixed.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(mask, 0));
  livehd::graph_util::connect_bit_range(mask, 0, 8);
  auto second = mux(mask.create_driver_pin(0));
  second.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  auto runtime = shift(first.create_driver_pin(0), g->get_input_pin("amount"));
  auto third   = mux(runtime.create_driver_pin(0));
  third.create_driver_pin(0).connect_sink(g->get_output_pin("z"));
  auto external = shift(g->get_input_pin("a"), create_const(*g, *Dlop::create_integer(2)));
  auto fourth   = mux(external.create_driver_pin(0));
  fourth.create_driver_pin(0).connect_sink(g->get_output_pin("w"));
  auto opts       = capped_opts(100000);
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(first), node_color_of(second));
  EXPECT_EQ(node_color_of(first), node_color_of(fixed));
  EXPECT_EQ(node_color_of(first), node_color_of(mask));
  EXPECT_FALSE(runtime.attr(livehd::attrs::ctrl_members).has());
  EXPECT_FALSE(external.attr(livehd::attrs::ctrl_members).has());
  EXPECT_EQ(uncolored_count(g.get()), 0);
}

TEST(ColorSynthCones, MuxGroupKeepsConstantBitwiseWiring) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_ctrl_constant_wiring");
  auto  io  = lib.create_io("ctrl_constant_wiring");
  io->add_input("s", 1);
  io->set_bits("s", 1);
  io->add_input("a", 2);
  io->set_bits("a", 8);
  io->add_input("b", 3);
  io->set_bits("b", 8);
  io->add_output("y", 4);
  io->set_bits("y", 8);
  auto g   = io->create_graph();
  auto mux = [&](hhds::Pin_class a, hhds::Pin_class b) {
    auto n = create_typed_node(*g, Ntype_op::Mux, 8);
    livehd::graph_util::setup_sink_pid(n, 0).connect_driver(g->get_input_pin("s"));
    livehd::graph_util::setup_sink_pid(n, 1).connect_driver(a);
    livehd::graph_util::setup_sink_pid(n, 2).connect_driver(b);
    return n;
  };
  auto                          first = mux(g->get_input_pin("a"), g->get_input_pin("b"));
  auto                          data  = first.create_driver_pin(0);
  std::vector<hhds::Node_class> wiring;
  for (auto op : {Ntype_op::And, Ntype_op::Or, Ntype_op::Xor, Ntype_op::Not}) {
    auto n = create_typed_node(*g, op, 8);
    livehd::graph_util::setup_sink_pid(n, 0).connect_driver(data);
    if (op != Ntype_op::Not) {
      livehd::graph_util::setup_sink_pid(n, 0).connect_driver(create_const(*g, *Dlop::create_integer(85)));
    }
    wiring.push_back(n);
    data = n.create_driver_pin(0);
  }
  auto second = mux(first.create_driver_pin(0), data);
  auto logic  = create_typed_node(*g, Ntype_op::Or, 8);
  livehd::graph_util::setup_sink_pid(logic, 0).connect_driver(first.create_driver_pin(0));
  livehd::graph_util::setup_sink_pid(logic, 0).connect_driver(second.create_driver_pin(0));
  auto last = mux(second.create_driver_pin(0), logic.create_driver_pin(0));
  last.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  auto opts       = capped_opts(100000);
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  for (auto n : wiring) {
    EXPECT_EQ(node_color_of(first), node_color_of(n));
    EXPECT_TRUE(n.attr(livehd::attrs::ctrl_members).has());
  }
  EXPECT_FALSE(logic.attr(livehd::attrs::ctrl_members).has()) << "two variable operands still form external data logic";
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

// A Hotmux nobody reads survives compile for its `unique if` obligation, with
// the cone feeding only it. It must not seed or shape a color: it joins the
// color of a colored fan-in (here none, so the first live color) and adds none.
TEST(ColorSynthCones, DeadLogicShapesNoColor) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_cones_dead");
  auto  io  = lib.create_io("cones_dead");
  io->add_input("a", 8);
  io->add_input("b", 8);
  io->add_input("s", 1);
  io->add_output("y", 8);
  auto g    = io->create_graph();
  auto live = create_typed_node(*g, Ntype_op::Xor, 8);
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(live, 0));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(live, 0));
  live.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  auto control = create_typed_node(*g, Ntype_op::And, 1);  // feeds only the dead Hotmux
  g->get_input_pin("s").connect_sink(livehd::graph_util::setup_sink_pid(control, 0));
  g->get_input_pin("s").connect_sink(livehd::graph_util::setup_sink_pid(control, 0));
  auto dead = create_typed_node(*g, Ntype_op::Hotmux, 8);
  control.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(dead, 0));
  g->get_input_pin("a").connect_sink(livehd::graph_util::setup_sink_pid(dead, 1));
  g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(dead, 2));
  auto opts       = capped_opts(100000);
  opts.ctrl_cones = true;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(color_count(g.get()), 1u);
  EXPECT_EQ(node_color_of(dead), node_color_of(live));
  EXPECT_EQ(node_color_of(control), node_color_of(live));
  EXPECT_FALSE(dead.attr(livehd::attrs::ctrl_members).has());
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

namespace {
// Register `ra` behind a 12-node, 64-bit chain; register `rb` behind one node
// that reads the middle of that chain (the overlap). max_gate is set just above
// the chain, so the overlap merge refuses the pair and rb's color stays tiny.
struct Absorb_fixture {
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class             ra, rb, tail;
  uint64_t                     chain_pred = 0, tail_pred = 0;
};
Absorb_fixture absorb_fixture(const char* dir, int32_t tail_bits) {
  auto& lib = livehd::Hhds_graph_library::instance(dir);
  auto  io  = lib.create_io("cones_absorb");
  io->add_input("a", 64);
  io->add_input("b", 64);
  io->add_output("ya", 64);
  io->add_output("yb", tail_bits);
  Absorb_fixture f;
  f.g                  = io->create_graph();
  auto            data = f.g->get_input_pin("a");
  hhds::Pin_class middle;
  for (int i = 0; i < 12; ++i) {
    auto n = create_typed_node(*f.g, i % 3 == 0 ? Ntype_op::Xor : (i % 3 == 1 ? Ntype_op::And : Ntype_op::Or), 64);
    data.connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    f.g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(n, 0));
    f.chain_pred += livehd::graph_util::predict_abc_size(n);
    data          = n.create_driver_pin(0);
    if (i == 5) {
      middle = data;
    }
  }
  f.ra = make_flop(*f.g, data, 64);
  f.ra.create_driver_pin(0).connect_sink(f.g->get_output_pin("ya"));
  f.tail = create_typed_node(*f.g, Ntype_op::And, tail_bits);
  middle.connect_sink(livehd::graph_util::setup_sink_pid(f.tail, 0));
  f.g->get_input_pin("b").connect_sink(livehd::graph_util::setup_sink_pid(f.tail, 0));
  f.tail_pred = livehd::graph_util::predict_abc_size(f.tail);
  f.rb        = make_flop(*f.g, f.tail.create_driver_pin(0), tail_bits);
  f.rb.create_driver_pin(0).connect_sink(f.g->get_output_pin("yb"));
  return f;
}
}  // namespace

// max_gate is a soft target: a data color under min_nodes joins the color it
// overlaps most even when the union is over max_gate. A few-node color that is
// heavy (over max_gate/64 predicted) is a real region and stays.
TEST(ColorSynthCones, SmallColorJoinsItsMostOverlappingNeighbourPastMaxGate) {
  for (const int32_t tail_bits : {8, 64}) {
    for (const uint32_t min_nodes : {0U, 12U}) {
      auto f         = absorb_fixture(std::format("lg_cones_absorb_{}_{}", tail_bits, min_nodes).c_str(), tail_bits);
      auto opts      = capped_opts(f.chain_pred + 4);
      opts.min_nodes = min_nodes;
      ASSERT_GT(f.chain_pred + f.tail_pred, opts.max_gate);
      Color_synth(opts, "cones").label(f.g.get());
      const bool light = f.tail_pred <= opts.max_gate / 64;
      EXPECT_EQ(light, tail_bits == 8) << f.tail_pred << " vs " << opts.max_gate / 64;
      EXPECT_EQ(node_color_of(f.rb), node_color_of(f.tail));
      EXPECT_EQ(node_color_of(f.rb) == node_color_of(f.ra), min_nodes != 0 && light)
          << "tail_bits=" << tail_bits << " min_nodes=" << min_nodes;
      EXPECT_EQ(uncolored_count(f.g.get()), 0u);
    }
  }
}

TEST(ColorSynthCones, PredictedFloorAbsorbsHeavyFewNodeTailPastSoftMaximum) {
  for (const uint64_t floor : {0ULL, 256ULL}) {
    auto f         = absorb_fixture(std::format("lg_cones_pred_floor_{}", floor).c_str(), 64);
    auto opts      = capped_opts(f.chain_pred + 4);
    opts.min_nodes = 0;
    opts.min_gate  = floor;
    ASSERT_GT(f.tail_pred, opts.max_gate / 64);
    ASSERT_GT(opts.max_gate, floor);
    Color_synth(opts, "cones").label(f.g.get());
    EXPECT_EQ(node_color_of(f.ra) == node_color_of(f.rb), floor != 0);
    EXPECT_EQ(uncolored_count(f.g.get()), 0u);
  }
}

TEST(ColorSynthCones, BudgetCutCannotHideWordLookupStrideOrObservedSlice) {
  auto& lib = livehd::Hhds_graph_library::instance("lg_cones_affine_lookup");
  auto  io  = lib.create_io("affine_lookup");
  io->add_input("data", 1024);
  io->add_input("index", 4);
  auto g = io->create_graph();
  set_bits(g->get_input_pin("data"), 1024);
  set_bits(g->get_input_pin("index"), 4);
  livehd::graph_util::set_unsign(g->get_input_pin("index"));
  auto amount = create_typed_node(*g, Ntype_op::SHL, 10);
  g->get_input_pin("index").connect_sink(livehd::graph_util::setup_sink_pid(amount, 0));
  create_const(*g, *Dlop::create_integer(6)).connect_sink(livehd::graph_util::setup_sink_pid(amount, 1));
  auto amount_out = amount.create_driver_pin(0);
  set_bits(amount_out, 10);
  livehd::graph_util::set_unsign(amount_out);
  auto packed = create_typed_node(*g, Ntype_op::Get_mask, 1024);
  g->get_input_pin("data").connect_sink(livehd::graph_util::setup_sink_pid(packed, 0));
  livehd::graph_util::connect_bit_range(packed, 0, 1024);
  auto packed_out = packed.create_driver_pin(0);
  set_bits(packed_out, 1024);
  auto shift = create_typed_node(*g, Ntype_op::SRA, 1024);
  packed_out.connect_sink(livehd::graph_util::setup_sink_pid(shift, 0));
  amount_out.connect_sink(livehd::graph_util::setup_sink_pid(shift, 1));
  auto shift_out = shift.create_driver_pin(0);
  set_bits(shift_out, 1024);
  auto slice = create_typed_node(*g, Ntype_op::Get_mask, 64);
  shift_out.connect_sink(livehd::graph_util::setup_sink_pid(slice, 0));
  livehd::graph_util::connect_bit_range(slice, 0, 64);
  auto slice_out = slice.create_driver_pin(0);
  set_bits(slice_out, 64);
  make_flop(*g, slice_out, 64);
  auto opts       = capped_opts(1024);
  opts.stop_arith = false;
  opts.stop_cmp   = false;
  opts.stop_shift = false;
  Color_synth(opts, "cones").label(g.get());
  EXPECT_EQ(node_color_of(shift), node_color_of(amount));
  EXPECT_EQ(node_color_of(shift), node_color_of(slice));
  EXPECT_EQ(uncolored_count(g.get()), 0u);
}

TEST(ColorSynthCones, IsolateDivergenceKeepsSharedTileConesSymmetric) {
  auto build = [](std::string_view db, bool isolate) {
    auto& lib = livehd::Hhds_graph_library::instance(std::string(db));
    auto  io  = lib.create_io("two_tiles");
    io->add_input("x0", 8);
    io->add_input("y0", 8);
    io->add_input("x1", 8);
    io->add_input("y1", 8);
    auto g = io->create_graph();
    for (auto p : {"x0", "y0", "x1", "y1"}) {
      set_bits(g->get_input_pin(p), 8);
    }

    struct Tile {
      hhds::Node_class shared, left, right, extra;
    };
    auto make_tile = [&](const char* px, const char* py, bool with_extra) {
      Tile t;
      t.shared = create_typed_node(*g, Ntype_op::And, 8);  // 8 AIG
      g->get_input_pin(px).connect_sink(livehd::graph_util::setup_sink_pid(t.shared, 0));
      g->get_input_pin(py).connect_sink(livehd::graph_util::setup_sink_pid(t.shared, 0));

      t.left = create_typed_node(*g, Ntype_op::Xor, 8);  // 24 AIG
      t.shared.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(t.left, 0));
      g->get_input_pin(px).connect_sink(livehd::graph_util::setup_sink_pid(t.left, 0));
      make_flop(*g, t.left.create_driver_pin(0), 8);

      t.right = create_typed_node(*g, Ntype_op::Or, 8);  // 8 AIG
      t.shared.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(t.right, 0));
      g->get_input_pin(py).connect_sink(livehd::graph_util::setup_sink_pid(t.right, 0));
      make_flop(*g, t.right.create_driver_pin(0), 8);

      if (with_extra) {
        // Unique cone in tile 0 that overlaps `left` strongly enough to steal
        // its budget (24 + 8 + 24 = 56 > 44) unless divergence is isolated.
        t.extra = create_typed_node(*g, Ntype_op::Xor, 8);  // 24 AIG
        t.left.create_driver_pin(0).connect_sink(livehd::graph_util::setup_sink_pid(t.extra, 0));
        g->get_input_pin(py).connect_sink(livehd::graph_util::setup_sink_pid(t.extra, 0));
        make_flop(*g, t.extra.create_driver_pin(0), 8);
      }
      return t;
    };

    const auto t0   = make_tile("x0", "y0", true);
    const auto t1   = make_tile("x1", "y1", false);
    auto       opts = capped_opts(56);  // fits shared(8) + left(24) + right(8) = 40, or left(32) + extra(24) = 56, not all 64
    opts.isolate_divergence = isolate;
    Color_synth(opts, "cones").label(g.get());
    EXPECT_EQ(uncolored_count(g.get()), 0u);
    return std::tuple{g, t0, t1};
  };

  {
    auto [g, t0, t1] = build("lgdb_iso_div_off", false);
    // Without isolation, `extra` merges with `t0.left` (overlap 32 > overlap 8),
    // leaving `t0.right` stranded while `t1.left` and `t1.right` merge.
    EXPECT_EQ(node_color_of(t0.left), node_color_of(t0.extra));
    EXPECT_NE(node_color_of(t0.left), node_color_of(t0.right));
    EXPECT_EQ(node_color_of(t1.left), node_color_of(t1.right));
  }
  {
    auto [g, t0, t1] = build("lgdb_iso_div_on", true);
    // With isolation, `t0.extra` is kept in its own divergent region and both
    // tiles merge their shared {shared, left, right} cones identically.
    EXPECT_NE(node_color_of(t0.left), node_color_of(t0.extra));
    EXPECT_EQ(node_color_of(t0.left), node_color_of(t0.right));
    EXPECT_EQ(node_color_of(t1.left), node_color_of(t1.right));
  }
}
