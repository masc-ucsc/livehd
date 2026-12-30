// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// pass/sweep: flatten, unknown refinement and the state sweep (constant and
// unobserved flop bits), each on a graph built by hand.
#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "sweep.hpp"

namespace {
namespace gu = livehd::graph_util;

hhds::Pin_class constant(hhds::Graph& g, int64_t v) { return gu::create_const(g, *Dlop::create_integer(v)); }

// A depth-1 flop of `bits` bits: clock `clk`, async active-low reset `rst` to `reset`, and `din`.
hhds::Node_class make_flop(hhds::Graph& g, int bits, int64_t reset, const hhds::Pin_class& din, const hhds::Pin_class& enable = {}) {
  auto flop = gu::create_typed_node(g, Ntype_op::Flop);
  auto q = flop.create_driver_pin(0);
  gu::set_ubits(q, bits);
  gu::setup_sink_by_name(flop, "clock_pin").connect_driver(g.get_input_pin("clk"));
  gu::setup_sink_by_name(flop, "reset_pin").connect_driver(g.get_input_pin("rst"));
  gu::setup_sink_by_name(flop, "negreset").connect_driver(constant(g, 1));
  gu::setup_sink_by_name(flop, "async").connect_driver(constant(g, 1));
  gu::setup_sink_by_name(flop, "initial").connect_driver(constant(g, reset));
  gu::setup_sink_by_name(flop, "din").connect_driver(din);
  if (!enable.is_invalid()) {
    gu::setup_sink_by_name(flop, "enable").connect_driver(enable);
  }
  return flop;
}

std::shared_ptr<hhds::Graph> make_graph(const char* lib_name, const char* name, int out_bits) {
  auto& lib = livehd::Hhds_graph_library::instance(lib_name);
  auto io = lib.create_io(name);
  io->add_input("clk", 1);
  io->add_input("rst", 2);
  io->add_input("d", 3);
  io->set_bits("d", out_bits);
  io->add_input("en", 4);
  io->add_output("q", 5);
  io->set_bits("q", out_bits);
  io->add_output("r", 6);
  io->set_bits("r", out_bits);
  return io->create_graph();
}

size_t count_op(const hhds::Graph& g, Ntype_op op) {
  size_t n = 0;
  for (auto node : g.body().nodes()) {
    n += gu::type_op_of(node) == op ? 1 : 0;
  }
  return n;
}

TEST(SweepUnknown, ClearsUnknownBitsInLogicButKeepsFlopInitial) {
  auto graph = make_graph("lgdb_sweep_unknown", "unknown", 4);
  auto x = gu::create_const(*graph, *Dlop::from_binary("1?0?", true));
  auto andn = gu::create_typed_node(*graph, Ntype_op::And);
  gu::setup_sink_by_name(andn, "as").connect_driver(graph->get_input_pin("d"));
  gu::setup_sink_by_name(andn, "as").connect_driver(x);
  auto out = andn.create_driver_pin(0);
  gu::set_ubits(out, 4);
  out.connect_sink(graph->get_output_pin("q"));
  // a flop whose `initial` is unknown means "no power-on value": it must stay unknown
  auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);
  gu::setup_sink_by_name(flop, "clock_pin").connect_driver(graph->get_input_pin("clk"));
  gu::setup_sink_by_name(flop, "din").connect_driver(graph->get_input_pin("d"));
  auto unknown_init = gu::create_const(*graph, *Dlop::from_binary("??", true));
  gu::setup_sink_by_name(flop, "initial").connect_driver(unknown_init);
  auto q = flop.create_driver_pin(0);
  gu::set_ubits(q, 4);
  q.connect_sink(graph->get_output_pin("r"));

  EXPECT_EQ(livehd::sweep::refine_unknown(*graph), 1u);
  for (auto sink : andn.inp_sorted_pins()) {
    for (auto d : sink.get_driver_pins()) {
      if (d.is_const()) {
        EXPECT_FALSE(gu::const_of(d).has_unknowns());
        EXPECT_EQ(gu::const_of(d).to_just_i64(), 8);  // 1?0? read as 1000
      }
    }
  }
  EXPECT_TRUE(gu::const_of(gu::get_driver_of_sink_name(flop, "initial")).has_unknowns());
}

TEST(SweepFlatten, SplicesTheCalleeBodyAndKeepsBlackBoxes) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_sweep_flatten");
  auto child_io = lib.create_io("child");
  child_io->add_input("a", 1);
  child_io->set_bits("a", 8);
  child_io->add_output("y", 2);
  child_io->set_bits("y", 8);
  auto child = child_io->create_graph();
  auto mask = gu::create_typed_node(*child, Ntype_op::And);
  gu::setup_sink_by_name(mask, "as").connect_driver(child->get_input_pin("a"));
  gu::setup_sink_by_name(mask, "as").connect_driver(constant(*child, 0x0f));
  auto masked = mask.create_driver_pin(0);
  gu::set_ubits(masked, 8);
  masked.connect_sink(child->get_output_pin("y"));

  auto top_io = lib.create_io("top");
  top_io->add_input("a", 1);
  top_io->set_bits("a", 8);
  top_io->add_output("y", 2);
  top_io->set_bits("y", 8);
  auto top = top_io->create_graph();
  auto inst = gu::create_typed_node(*top, Ntype_op::Sub);
  inst.set_subnode(child_io);
  top->get_input_pin("a").connect_sink(inst.create_sink_pin(child_io->get_input_port_id("a")));
  auto out = inst.create_driver_pin(child_io->get_output_port_id("y"));
  gu::set_ubits(out, 8);
  out.connect_sink(top->get_output_pin("y"));

  const auto stats = livehd::sweep::flatten({top});
  EXPECT_EQ(stats.inlined, 1u);
  EXPECT_EQ(stats.kept, 0u);
  EXPECT_EQ(count_op(*top, Ntype_op::Sub), 0u);
  EXPECT_EQ(count_op(*top, Ntype_op::And), 1u);
  // the callee definition is untouched and still reachable only through the library
  EXPECT_EQ(count_op(*child, Ntype_op::And), 1u);
  EXPECT_EQ(livehd::sweep::reachable_closure({top}).size(), 1u);
}

TEST(SweepFlatten, RecordsWhereEveryFlatFlopCameFrom) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_sweep_flatten_origin");
  auto child_io = lib.create_io("leaf");
  child_io->add_input("clk", 1);
  child_io->add_input("rst", 2);
  child_io->add_input("d", 3);
  child_io->set_bits("d", 2);
  child_io->add_input("en", 4);
  child_io->add_output("q", 5);
  child_io->set_bits("q", 2);
  auto child = child_io->create_graph();
  auto flop = make_flop(*child, 2, 0, child->get_input_pin("d"), child->get_input_pin("en"));
  flop.get_driver_pin(0).connect_sink(child->get_output_pin("q"));

  auto top_io = lib.create_io("top2");
  for (const char* in : {"clk", "rst", "d", "en"}) {
    top_io->add_input(in, top_io->get_input_pin_decls().size() + 1);
  }
  top_io->set_bits("d", 2);
  top_io->add_output("q0", 10);
  top_io->set_bits("q0", 2);
  top_io->add_output("q1", 11);
  top_io->set_bits("q1", 2);
  auto top = top_io->create_graph();
  std::vector<hhds::Nid> subs;
  for (const char* out : {"q0", "q1"}) {
    auto inst = gu::create_typed_node(*top, Ntype_op::Sub);
    inst.set_subnode(child_io);
    for (const char* in : {"clk", "rst", "d", "en"}) {
      top->get_input_pin(in).connect_sink(inst.create_sink_pin(child_io->get_input_port_id(in)));
    }
    auto q = inst.create_driver_pin(child_io->get_output_port_id("q"));
    gu::set_ubits(q, 2);
    q.connect_sink(top->get_output_pin(out));
    subs.push_back(inst.get_debug_nid());
  }

  livehd::sweep::Flat_origin origin;
  const auto stats = livehd::sweep::flatten({top}, &origin);
  EXPECT_EQ(stats.inlined, 2u);
  ASSERT_EQ(origin.contexts.size(), 3u);
  EXPECT_EQ(origin.contexts[0].parent, -1);
  for (int c = 1; c < 3; ++c) {
    EXPECT_EQ(origin.contexts[c].parent, 0);
    EXPECT_EQ(origin.contexts[c].def, child->get_gid());
  }
  EXPECT_NE(origin.contexts[1].sub, origin.contexts[2].sub);
  ASSERT_EQ(origin.flops.size(), 2u);
  absl::flat_hash_set<int32_t> seen;
  for (auto node : top->body().nodes()) {
    if (gu::type_op_of(node) != Ntype_op::Flop) {
      continue;
    }
    auto it = origin.flops.find(node.get_class_index());
    ASSERT_NE(it, origin.flops.end());
    EXPECT_EQ(it->second.second, flop.get_debug_nid());
    seen.insert(it->second.first);
  }
  EXPECT_EQ(seen, (absl::flat_hash_set<int32_t>{1, 2}));
}

TEST(SweepFlatten, KeepsAClockGateLeafAsAnInstance) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_sweep_flatten_cg");
  auto child_io = lib.create_io("cg");
  child_io->add_input("CP", 1);
  child_io->set_bits("CP", 1);
  child_io->add_input("E", 2);
  child_io->set_bits("E", 1);
  child_io->add_output("Q", 3);
  child_io->set_bits("Q", 1);
  auto child = child_io->create_graph();
  // qd <= E @(CP); Q = CP & qd  (a flop-based clock gate cell shape)
  auto flop = gu::create_typed_node(*child, Ntype_op::Flop);
  auto qd = flop.create_driver_pin(0);
  gu::set_ubits(qd, 1);
  gu::setup_sink_by_name(flop, "clock_pin").connect_driver(child->get_input_pin("CP"));
  gu::setup_sink_by_name(flop, "din").connect_driver(child->get_input_pin("E"));
  auto gate = gu::create_typed_node(*child, Ntype_op::And);
  gu::setup_sink_by_name(gate, "as").connect_driver(child->get_input_pin("CP"));
  gu::setup_sink_by_name(gate, "as").connect_driver(qd);
  auto q = gate.create_driver_pin(0);
  gu::set_ubits(q, 1);
  q.connect_sink(child->get_output_pin("Q"));

  auto top_io = lib.create_io("top");
  top_io->add_input("CP", 1);
  top_io->add_input("E", 2);
  top_io->add_output("Q", 3);
  auto top = top_io->create_graph();
  auto inst = gu::create_typed_node(*top, Ntype_op::Sub);
  inst.set_subnode(child_io);
  top->get_input_pin("CP").connect_sink(inst.create_sink_pin(child_io->get_input_port_id("CP")));
  top->get_input_pin("E").connect_sink(inst.create_sink_pin(child_io->get_input_port_id("E")));
  auto out = inst.create_driver_pin(child_io->get_output_port_id("Q"));
  gu::set_ubits(out, 1);
  out.connect_sink(top->get_output_pin("Q"));

  const auto stats = livehd::sweep::flatten({top});
  EXPECT_EQ(stats.inlined, 0u);
  EXPECT_EQ(stats.kept, 1u);
  EXPECT_EQ(count_op(*top, Ntype_op::Sub), 1u);
  EXPECT_EQ(count_op(*top, Ntype_op::And), 0u);
}

TEST(SweepState, HoldRegisterAtItsResetValueBecomesAConstant) {
  auto graph = make_graph("lgdb_sweep_hold", "hold", 4);
  auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);  // placeholder to get Q before din exists
  flop.del_node();
  auto probe = make_flop(*graph, 4, 0, constant(*graph, 0));  // din placeholder, rewired below
  auto q = probe.get_driver_pin(0);
  gu::setup_sink_by_name(probe, "din").del_sink();
  gu::setup_sink_by_name(probe, "din").connect_driver(q);  // Q <= Q: it only ever holds the reset value
  q.connect_sink(graph->get_output_pin("q"));
  constant(*graph, 0).connect_sink(graph->get_output_pin("r"));

  const auto stats = livehd::sweep::sweep_state(*graph);
  EXPECT_EQ(stats.const_bits, 4u);
  EXPECT_EQ(count_op(*graph, Ntype_op::Flop), 0u);
  const auto driver = graph->get_output_pin("q").get_driver_pin();
  ASSERT_TRUE(driver.is_const());
  EXPECT_EQ(gu::const_of(driver).to_just_i64(), 0);
}

TEST(SweepState, ZeroMemoryRequiresAllWritesAndInitialContentsToAgree) {
  for (int mode = 0; mode < 13; ++mode) {
    auto graph = make_graph("lgdb_sweep_zero_mem", ("mem" + std::to_string(mode)).c_str(), 4);
    auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
    const auto connect = [&](int port, const char* field, const hhds::Pin_class& value) {
      value.connect_sink(mem.create_sink_pin(port * Ntype::Memory_port_stride + Ntype::get_sink_pid(Ntype_op::Memory, field)));
    };
    connect(0, "bits", constant(*graph, 4));
    connect(0, "size", constant(*graph, 2));
    connect(0, "type", constant(*graph, mode == 6 ? Ntype::Memory_type_array : Ntype::Memory_type_async));
    connect(0, "clock_pin", graph->get_input_pin("clk"));
    for (int port = mode >= 11 ? 2 : 0; port < 3; ++port) {  // 11 and 12: no write port
      connect(port, "addr", graph->get_input_pin("en"));
      connect(port, "rdport", constant(*graph, port == 2));
      if (port != 2) {
        connect(port, "din", (mode == 1 || mode >= 8) && port == 1 ? graph->get_input_pin("d") : constant(*graph, 0));
      }
    }
    if (mode >= 8 && mode < 11) {  // the port that writes data: never enabled, enabled now and then, and never but over contents that are not zero
      connect(1, "enable", mode == 9 ? graph->get_input_pin("en") : constant(*graph, 0));
    }
    if (mode == 7) {
      connect(0, "initial", gu::create_const(*graph, *Dlop::from_binary("0?00", true)));
    } else if (mode == 2 || mode == 3 || mode == 10 || mode == 12) {
      connect(0, "initial", constant(*graph, mode == 3 ? 0 : 1));
    } else if (mode == 4) {
      connect(0, "update", graph->get_input_pin("d"));
    }
    auto read = mem.create_driver_pin(2);
    gu::set_ubits(read, 4);
    read.connect_sink(graph->get_output_pin("q"));
    const auto stats = livehd::sweep::sweep_state(*graph, {.fold_memories = mode != 5});
    const bool folded = mode == 0 || mode == 3 || mode == 6 || mode == 8 || mode == 11;
    EXPECT_EQ(stats.dead_memories, folded ? 1u : 0u) << mode;
    EXPECT_EQ(count_op(*graph, Ntype_op::Memory), folded ? 0u : 1u);
    if (folded) {
      EXPECT_TRUE(gu::const_of(graph->get_output_pin("q").get_driver_pin()).is_known_false());
    }
  }
}

TEST(SweepState, PartiallyConstantRegisterKeepsOnlyItsLiveBits) {
  auto graph = make_graph("lgdb_sweep_partial", "partial", 4);
  // din = {d[1:0], 2'b00}: the low two bits only ever load 0, which is their reset value
  auto low = gu::create_get_mask(*graph, graph->get_input_pin("d"), 0, 2);
  auto lowp = low.create_driver_pin(0);
  gu::set_ubits(lowp, 2);
  auto cat = gu::create_typed_node(*graph, Ntype_op::Concat);
  lowp.connect_sink(cat.create_sink_pin(0));
  constant(*graph, 2).connect_sink(cat.create_sink_pin(1));
  constant(*graph, 0).connect_sink(cat.create_sink_pin(2));
  constant(*graph, 2).connect_sink(cat.create_sink_pin(3));
  auto din = cat.create_driver_pin(0);
  gu::set_ubits(din, 4);
  auto flop = make_flop(*graph, 4, 0, din, graph->get_input_pin("en"));
  flop.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  constant(*graph, 0).connect_sink(graph->get_output_pin("r"));

  const auto stats = livehd::sweep::sweep_state(*graph);
  EXPECT_EQ(stats.const_bits, 2u);
  ASSERT_EQ(count_op(*graph, Ntype_op::Flop), 1u);
  for (auto node : graph->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Flop) {
      EXPECT_EQ(gu::bits_of(node.get_driver_pin(0)), 2);
    }
  }
  EXPECT_FALSE(graph->get_output_pin("q").get_driver_pin().is_const());
}

TEST(SweepState, RebuildHooksReportTheCutBitsAndTheKeptRuns) {
  auto graph = make_graph("lgdb_sweep_hooks", "hooks", 4);
  auto low = gu::create_get_mask(*graph, graph->get_input_pin("d"), 0, 2);
  auto lowp = low.create_driver_pin(0);
  gu::set_ubits(lowp, 2);
  auto cat = gu::create_typed_node(*graph, Ntype_op::Concat);
  lowp.connect_sink(cat.create_sink_pin(0));
  constant(*graph, 2).connect_sink(cat.create_sink_pin(1));
  constant(*graph, 0).connect_sink(cat.create_sink_pin(2));
  constant(*graph, 2).connect_sink(cat.create_sink_pin(3));
  auto din = cat.create_driver_pin(0);
  gu::set_ubits(din, 4);
  auto flop = make_flop(*graph, 4, 0, din, graph->get_input_pin("en"));
  flop.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  constant(*graph, 0).connect_sink(graph->get_output_pin("r"));

  std::vector<std::pair<int, int8_t>> folded;
  std::vector<std::pair<int, int>> runs;
  livehd::sweep::State_options options;
  options.on_fold = [&](const hhds::Node_class& old, int bit, int8_t value) {
    EXPECT_EQ(old, flop);
    folded.emplace_back(bit, value);
  };
  options.on_run = [&](const hhds::Node_class& old, int lo, int hi, const hhds::Node_class& run) {
    EXPECT_EQ(old, flop);
    EXPECT_EQ(gu::type_op_of(run), Ntype_op::Flop);
    runs.emplace_back(lo, hi);
  };
  (void)livehd::sweep::sweep_state(*graph, options);
  EXPECT_EQ(folded, (std::vector<std::pair<int, int8_t>>{
                        {0, 0},
                        {1, 0}
  }));
  EXPECT_EQ(runs, (std::vector<std::pair<int, int>>{
                      {2, 4}
  }));
}

TEST(SweepState, FoldFlopBitsCutsTheGivenBitsOnly) {
  auto graph = make_graph("lgdb_sweep_fold_bits", "fold_bits", 4);
  auto flop = make_flop(*graph, 4, 0, graph->get_input_pin("d"), graph->get_input_pin("en"));
  flop.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  constant(*graph, 0).connect_sink(graph->get_output_pin("r"));
  flop.attr(hhds::attrs::name).set("acc");
  EXPECT_FALSE(livehd::sweep::fold_flop_bits(*graph, flop, {-1, -1, -1, -1}));
  // bits 1 and 2 stay: not a prefix, so each becomes a single-bit flop named after its source bit
  EXPECT_TRUE(livehd::sweep::fold_flop_bits(*graph, flop, {1, -1, -1, 0}));
  std::vector<std::string> names;
  for (auto node : graph->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Flop) {
      EXPECT_EQ(gu::bits_of(node.get_driver_pin(0)), 1);
      names.emplace_back(gu::node_name_of(node));
    }
  }
  std::ranges::sort(names);
  EXPECT_EQ(names, (std::vector<std::string>{"acc[1]", "acc[2]"}));
}

TEST(SweepState, SparseRegisterIncludesBitZeroInTheBus) {
  auto graph = make_graph("lgdb_sweep_sparse_zero", "sparse_zero", 4);
  auto flop = make_flop(*graph, 4, 0, graph->get_input_pin("d"));
  flop.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  constant(*graph, 0).connect_sink(graph->get_output_pin("r"));
  flop.attr(hhds::attrs::name).set("acc");
  ASSERT_TRUE(livehd::sweep::fold_flop_bits(*graph, flop, {-1, 0, -1, -1}));
  std::vector<std::string> names;
  for (auto node : graph->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Flop) {
      names.emplace_back(gu::wire_name(node.get_driver_pin(0)));
    }
  }
  std::ranges::sort(names);
  EXPECT_EQ(names, (std::vector<std::string>{"acc[0]", "acc[2]", "acc[3]"}));
}

TEST(SweepState, FoldFlopBitsKeepsTheNameOfANarrowedPrefix) {
  auto graph = make_graph("lgdb_sweep_fold_prefix", "fold_prefix", 4);
  auto flop = make_flop(*graph, 4, 0, graph->get_input_pin("d"), graph->get_input_pin("en"));
  flop.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  constant(*graph, 0).connect_sink(graph->get_output_pin("r"));
  flop.attr(hhds::attrs::name).set("acc");
  EXPECT_TRUE(livehd::sweep::fold_flop_bits(*graph, flop, {-1, -1, 0, 0}));
  ASSERT_EQ(count_op(*graph, Ntype_op::Flop), 1u);
  for (auto node : graph->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Flop) {
      EXPECT_EQ(gu::bits_of(node.get_driver_pin(0)), 2);
      EXPECT_EQ(gu::node_name_of(node), "acc");
    }
  }
}

TEST(SweepState, TwoRegistersThatOnlyKeepEachOtherAtZeroAreProvenByInduction) {
  auto graph = make_graph("lgdb_sweep_ring", "ring", 1);
  // a <= b & x, b <= a & y: each next state is 0 whenever the other is 0
  auto a = gu::create_typed_node(*graph, Ntype_op::Flop);
  auto b = gu::create_typed_node(*graph, Ntype_op::Flop);
  gu::set_ubits(a.create_driver_pin(0), 1);
  gu::set_ubits(b.create_driver_pin(0), 1);
  const auto wire = [&](hhds::Node_class& flop, const hhds::Pin_class& other_q, const char* input) {
    auto g = gu::create_typed_node(*graph, Ntype_op::And);
    gu::setup_sink_by_name(g, "as").connect_driver(other_q);
    gu::setup_sink_by_name(g, "as").connect_driver(graph->get_input_pin(input));
    auto out = g.create_driver_pin(0);
    gu::set_ubits(out, 1);
    gu::setup_sink_by_name(flop, "clock_pin").connect_driver(graph->get_input_pin("clk"));
    gu::setup_sink_by_name(flop, "reset_pin").connect_driver(graph->get_input_pin("rst"));
    gu::setup_sink_by_name(flop, "negreset").connect_driver(constant(*graph, 1));
    gu::setup_sink_by_name(flop, "async").connect_driver(constant(*graph, 1));
    gu::setup_sink_by_name(flop, "initial").connect_driver(constant(*graph, 0));
    gu::setup_sink_by_name(flop, "din").connect_driver(out);
  };
  wire(a, b.get_driver_pin(0), "d");
  wire(b, a.get_driver_pin(0), "en");
  a.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  b.get_driver_pin(0).connect_sink(graph->get_output_pin("r"));

  const auto stats = livehd::sweep::sweep_state(*graph);
  EXPECT_EQ(stats.const_bits, 2u);
  EXPECT_EQ(count_op(*graph, Ntype_op::Flop), 0u);
}

TEST(SweepState, DroppedHypothesisReachesBothDataAndEnableThroughSharedLogic) {
  auto graph = make_graph("lgdb_sweep_shared", "shared", 1);
  auto gate = gu::create_typed_node(*graph, Ntype_op::And);
  auto out = gate.create_driver_pin(0);
  gu::set_ubits(out, 1);
  // Visit both consumers before the source. While the source is assumed
  // zero, one consumer loads zero and the other holds its reset value.
  auto data = make_flop(*graph, 1, 0, out);
  auto enabled = make_flop(*graph, 1, 0, constant(*graph, 1), out);
  auto source = make_flop(*graph, 1, 0, graph->get_input_pin("d"));
  gu::setup_sink_by_name(gate, "as").connect_driver(source.get_driver_pin(0));
  gu::setup_sink_by_name(gate, "as").connect_driver(graph->get_input_pin("en"));
  data.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  enabled.get_driver_pin(0).connect_sink(graph->get_output_pin("r"));
  EXPECT_FALSE(livehd::sweep::sweep_state(*graph).changed());
  EXPECT_EQ(count_op(*graph, Ntype_op::Flop), 3u);
}

TEST(SweepState, PartiallyKnownShiftAmountsOnlyFoldInvariantLanes) {
  auto graph = make_graph("lgdb_sweep_shifts", "shifts", 8);
  // Every odd amount is possible, including shifts past the data width.
  // Shifting a single set bit at either end can reach just four lanes.
  auto amount = gu::create_typed_node(*graph, Ntype_op::Or);
  gu::set_ubits(graph->get_input_pin("d"), 8);
  gu::setup_sink_by_name(amount, "as").connect_driver(graph->get_input_pin("d"));
  gu::setup_sink_by_name(amount, "as").connect_driver(constant(*graph, 1));
  const auto b = amount.create_driver_pin(0);
  gu::set_ubits(b, 8);
  for (const bool left : {false, true}) {
    auto shift = gu::create_typed_node(*graph, left ? Ntype_op::SHL : Ntype_op::SRA);
    gu::setup_sink_by_name(shift, "a").connect_driver(constant(*graph, left ? 1 : 128));
    gu::setup_sink_by_name(shift, "b").connect_driver(b);
    const auto out = shift.create_driver_pin(0);
    gu::set_ubits(out, 8);
    auto flop = make_flop(*graph, 8, 0, out);
    flop.get_driver_pin(0).connect_sink(graph->get_output_pin(left ? "q" : "r"));
  }
  const auto stats = livehd::sweep::sweep_state(*graph);
  EXPECT_EQ(stats.const_bits, 8u);
  EXPECT_EQ(stats.dead_bits, 0u);
}

TEST(SweepState, RegisterThatLoadsAnInputIsLeftAlone) {
  auto graph = make_graph("lgdb_sweep_live", "live", 4);
  auto flop = make_flop(*graph, 4, 0, graph->get_input_pin("d"));
  flop.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  constant(*graph, 0).connect_sink(graph->get_output_pin("r"));
  const auto stats = livehd::sweep::sweep_state(*graph);
  EXPECT_EQ(stats.const_bits, 0u);
  EXPECT_EQ(stats.dead_bits, 0u);
  EXPECT_FALSE(stats.changed());
  EXPECT_EQ(count_op(*graph, Ntype_op::Flop), 1u);
}

TEST(SweepState, FlopsSharingAResetNetWithOppositePolarityAreEvaluatedAtTheirOwnInactiveLevel) {
  auto graph = make_graph("lgdb_sweep_polarity", "polarity", 1);
  // `a` resets on rst low (its inactive level is 1) and loads an input: never constant.
  auto a = make_flop(*graph, 1, 0, graph->get_input_pin("d"));
  a.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  // `b` resets on rst HIGH (inactive level 0) to 0 and loads ~rst: while rst is inactive
  // it loads 1, so it is not constant. Evaluated at a's inactive level (rst = 1) its
  // next state would read 0, the reset value, and b would be dropped as a constant.
  auto inv = gu::create_typed_node(*graph, Ntype_op::Not);
  graph->get_input_pin("rst").connect_sink(inv.create_sink_pin(0));
  auto inv_out = inv.create_driver_pin(0);
  gu::set_ubits(inv_out, 1);
  auto b = make_flop(*graph, 1, 0, inv_out);
  gu::setup_sink_by_name(b, "negreset").del_sink();
  gu::setup_sink_by_name(b, "negreset").connect_driver(constant(*graph, 0));
  b.get_driver_pin(0).connect_sink(graph->get_output_pin("r"));

  const auto stats = livehd::sweep::sweep_state(*graph);
  EXPECT_EQ(stats.const_bits, 0u);
  EXPECT_EQ(count_op(*graph, Ntype_op::Flop), 2u);
}

TEST(SweepState, FlopWithAResetPolarityThatIsNotConstantIsLeftAlone) {
  auto graph = make_graph("lgdb_sweep_dynpolarity", "dynpolarity", 1);
  // din = rst reads as the reset value 0 only if rst is taken to be low; with an
  // active-low reset (the other polarity) the flop loads 1 whenever it is not in reset
  auto copy = gu::create_typed_node(*graph, Ntype_op::And);
  gu::setup_sink_by_name(copy, "as").connect_driver(graph->get_input_pin("rst"));
  gu::setup_sink_by_name(copy, "as").connect_driver(graph->get_input_pin("rst"));
  auto copy_out = copy.create_driver_pin(0);
  gu::set_ubits(copy_out, 1);
  auto flop = make_flop(*graph, 1, 0, copy_out);
  gu::setup_sink_by_name(flop, "negreset").del_sink();
  gu::setup_sink_by_name(flop, "negreset").connect_driver(graph->get_input_pin("en"));
  flop.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  constant(*graph, 0).connect_sink(graph->get_output_pin("r"));

  const auto stats = livehd::sweep::sweep_state(*graph);
  EXPECT_EQ(stats.const_bits, 0u);
  EXPECT_EQ(count_op(*graph, Ntype_op::Flop), 1u);
}

TEST(SweepState, StateNothingObservesIsRemovedAndObservedStateKept) {
  auto graph = make_graph("lgdb_sweep_dead", "dead", 4);
  // dead: Q feeds only its own hold mux; live: Q reaches an output
  auto dead = gu::create_typed_node(*graph, Ntype_op::Flop);
  auto dq = dead.create_driver_pin(0);
  gu::set_ubits(dq, 4);
  auto hold = gu::create_typed_node(*graph, Ntype_op::Mux);
  graph->get_input_pin("en").connect_sink(hold.create_sink_pin(0));
  dq.connect_sink(hold.create_sink_pin(1));
  graph->get_input_pin("d").connect_sink(hold.create_sink_pin(2));
  auto hq = hold.create_driver_pin(0);
  gu::set_ubits(hq, 4);
  gu::setup_sink_by_name(dead, "clock_pin").connect_driver(graph->get_input_pin("clk"));
  gu::setup_sink_by_name(dead, "din").connect_driver(hq);

  auto live = make_flop(*graph, 4, 0, graph->get_input_pin("d"));
  live.get_driver_pin(0).connect_sink(graph->get_output_pin("q"));
  constant(*graph, 0).connect_sink(graph->get_output_pin("r"));

  const auto stats = livehd::sweep::sweep_state(*graph);
  EXPECT_EQ(stats.dead_bits, 4u);
  EXPECT_EQ(count_op(*graph, Ntype_op::Flop), 1u);
}

}  // namespace
