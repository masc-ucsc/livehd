// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "clock_gate.hpp"
#include "clock_trial.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "latch_contract.hpp"
#include "node_util.hpp"
#include "query.hpp"
#include "sram_macro.hpp"

namespace livehd::clock_gate {
namespace {

namespace gu = livehd::graph_util;

// clk, a, b, c, rst: 1-bit inputs; d: 8-bit data; outputs q0..q3 (8 bits).
struct Fixture {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::GraphIO> io;
  std::shared_ptr<hhds::Graph> graph;

  explicit Fixture(const std::string& name = "top") {
    io = library.create_io(name);
    hhds::Port_id pid = 1;
    for (const char* in : {"clk", "a", "b", "c", "rst", "d"}) {
      io->add_input(in, pid++);
      io->set_bits(in, std::string{in} == "d" ? 8 : 1);
      io->set_unsign(in, true);
    }
    for (const char* out : {"q0", "q1", "q2", "q3"}) {
      io->add_output(out, pid++);
      io->set_bits(out, 8);
      io->set_unsign(out, true);
    }
    graph = io->create_graph();
  }

  int regs_ = 0;

  hhds::Pin_class in(const char* name) { return graph->get_input_pin(name); }

  // Every output must be driven for the LEC to compare the design: tie the unused ones to 0.
  void tie_unused_outputs() {
    for (const char* port : {"q0", "q1", "q2", "q3"}) {
      if (graph->get_output_pin(port).get_driver_pin().is_invalid()) {
        gu::create_const(*graph, *Dlop::create_integer(0)).connect_sink(graph->get_output_pin(port));
      }
    }
  }

  hhds::Pin_class bit(Ntype_op op, std::vector<hhds::Pin_class> operands) {
    auto n = gu::create_typed_node(*graph, op);
    for (const auto& o : operands) {
      gu::setup_sink_pid(n, 0).connect_driver(o);
    }
    auto out = n.create_driver_pin(0);
    gu::set_bits(out, 1);
    gu::set_unsign(out);
    return out;
  }

  // A register on `clk` fed by d, with an optional enable and an optional synchronous reset to 0.
  hhds::Node_class reg(const hhds::Pin_class& enable, const hhds::Pin_class& clk, bool sync_reset = false, int bits = 8,
                       const hhds::Pin_class& din = hhds::Pin_class{}) {
    auto flop = gu::create_typed_node(*graph, Ntype_op::Flop, bits);
    flop.set_name("r" + std::to_string(regs_++));  // named, so the LEC pairs the state of the two sides exactly
    gu::set_unsign(flop.create_driver_pin(0));
    (din.is_invalid() ? in("d") : din).connect_sink(gu::setup_sink_by_name(flop, "din"));
    clk.connect_sink(gu::setup_sink_by_name(flop, "clock_pin"));
    if (!enable.is_invalid()) {
      enable.connect_sink(gu::setup_sink_by_name(flop, "enable"));
    }
    if (sync_reset) {
      in("rst").connect_sink(gu::setup_sink_by_name(flop, "reset_pin"));
      gu::create_const(*graph, *Dlop::create_integer(0)).connect_sink(gu::setup_sink_by_name(flop, "initial"));
    }
    return flop;
  }

  void out(const char* port, const hhds::Node_class& flop) { flop.create_driver_pin(0).connect_sink(graph->get_output_pin(port)); }

  hhds::Pin_class gate(const hhds::Pin_class& clk, const hhds::Pin_class& enable) {
    auto cell = gu::create_typed_node(*graph, Ntype_op::Clock_cell);
    clk.connect_sink(gu::setup_sink_by_name(cell, "clk_ref"));
    enable.connect_sink(gu::setup_sink_by_name(cell, "en"));
    auto out = cell.create_driver_pin(0);
    gu::set_bits(out, 1);
    gu::set_unsign(out);
    return out;
  }

  size_t count(Ntype_op op) const {
    size_t n = 0;
    for (auto node : graph->body().nodes()) {
      n += gu::type_op_of(node) == op ? 1 : 0;
    }
    return n;
  }
};

std::optional<Clock_gate_stats> infer(Fixture& f, uint32_t min_bits = 8, uint32_t depth = 2) {
  const std::vector<std::shared_ptr<hhds::Graph>> defs{f.graph};
  return infer_clock_gates(defs, {.min_bits = min_bits, .depth = depth});
}

// The gated design is the source design, proven by the LEC engine (a Clock_cell is the edge-sampled enable it stands for). The
// shapes below are the ones the engine decides on the bare graph; the end-to-end proof of the mapped netlist, with the clock gates
// folded back into enables by pass.single_edge, is lhd/tests/lhd_clock_gate_test.sh.
void expect_equivalent(const std::function<void(Fixture&)>& build, uint32_t min_bits = 8, uint32_t depth = 2) {
  Fixture ref("ref"), impl("impl");
  build(ref);
  build(impl);
  ref.tie_unused_outputs();
  impl.tie_unused_outputs();
  ASSERT_TRUE(infer(impl, min_bits, depth));
  livehd::lec::Lec_options options;
  options.cones = "false";
  options.work_budget = 20;
  const auto result = livehd::lec::prove_equal(ref.graph.get(), impl.graph.get(), options);
  EXPECT_EQ(result.verdict, livehd::lec::Verdict::Proven) << result.detail << " " << result.witness;
}

TEST(ClockGate, SramClockUsesOnlyClockedPorts) {
  // Same shared clock, one write, an asynchronous read and a synchronous read. The port
  // ordinals must survive deleting the macro's body, including the unused async enable.
  for (const int polarity : {0, 1, Ntype::Memory_posclk_mixed}) {
    Fixture f;
    auto mem = gu::create_typed_node(*f.graph, Ntype_op::Memory);
    const auto constant = [&](int value) { return gu::create_const(*f.graph, *Dlop::create_integer(value)); };
    const auto connect = [&](int port, const char* field, const hhds::Pin_class& value) {
      value.connect_sink(mem.create_sink_pin(port * Ntype::Memory_port_stride + Ntype::get_sink_pid(Ntype_op::Memory, field)));
    };
    connect(0, "bits", constant(8));
    connect(0, "size", constant(2));
    connect(0, "posclk", constant(polarity));
    connect(0, "clock_pin", f.in("clk"));
    connect(0, "type", constant(Ntype::Memory_type_mixed));
    connect(0, "din", f.in("d"));
    for (int port = 0; port < 3; ++port) {
      connect(port, "rdport", constant(port));
      connect(port, "addr", f.in("rst"));
      connect(port, "enable", f.in(port == 0 ? "a" : port == 1 ? "b" : "c"));
      if (port != 0) {
        auto pin = mem.create_driver_pin(port);
        gu::set_ubits(pin, 8);
        pin.connect_sink(f.graph->get_output_pin(port == 1 ? "q0" : "q1"));
      }
    }
    auto result = livehd::synth::macro_memories({f.graph}, {});
    ASSERT_EQ(result.macros.size(), 1u);
    if (polarity == 1) {
      EXPECT_EQ(result.macros.front().clock_enables, (std::vector<std::string>{"wr_enable_0", "rd_enable_1"}));
    } else {
      EXPECT_TRUE(result.macros.front().clock_enables.empty());
    }
  }
}

TEST(ClockGate, LateBusBitFollowsNestedSlices) {
  Fixture f;
  const auto slice = [&](const hhds::Pin_class& pin, int lo, int hi) {
    auto mask = gu::create_get_mask(*f.graph, pin, lo, hi);
    auto out = mask.create_driver_pin(0);
    gu::set_bits(out, hi - lo);
    gu::set_unsign(out);
    return out;
  };
  const auto high = slice(f.in("d"), 4, 8);
  const auto late = slice(high, 0, 1);
  const auto early = slice(high, 1, 2);
  auto left = f.reg(f.bit(Ntype_op::And, {f.in("a"), late}), f.in("clk"));
  auto right = f.reg(f.bit(Ntype_op::And, {f.in("c"), early}), f.in("clk"));
  f.out("q0", left);
  f.out("q1", right);
  f.tie_unused_outputs();
  Clock_gate_options options{.min_bits = 8, .depth = 3};
  for (const auto* input : {"d", "d[]", "d[04]", "d[-0]", "d[8]", "d[4:5]", "d[999999999999]", "q0[1]", "a[0]"}) {
    EXPECT_FALSE(options.select_data_input(*f.graph, input)) << input;
  }
  ASSERT_TRUE(options.select_data_input(*f.graph, "d[4]"));
  auto stats = infer_clock_gates({&f.graph, 1}, options);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->data_bits, 8u);
  EXPECT_EQ(gu::get_driver_of_sink_name(left, "enable"), late);
  EXPECT_TRUE(gu::get_driver_of_sink_name(right, "enable").is_invalid());
}

TEST(ClockGate, LateRequiredInputStaysOnDataAtEveryDepth) {
  Fixture ref;
  const auto ab = ref.bit(Ntype_op::And, {ref.in("a"), ref.in("b")});
  for (int i = 0; i < 3; ++i) {
    auto reg = ref.reg(i == 2 ? ref.in("b") : ab, ref.in("clk"), true);
    ref.out(i == 0 ? "q0" : i == 1 ? "q1" : "q2", reg);
  }
  ref.tie_unused_outputs();
  auto original = synth::Clock_source::capture(*ref.graph);
  ASSERT_TRUE(original);
  const auto short_gate = original->build(8, {}, {}, "b");
  ASSERT_TRUE(short_gate);
  ASSERT_EQ(short_gate->controls.size(), 2u);
  for (const auto& control : short_gate->controls) {
    ASSERT_EQ(control.common.size(), 1u);
    ASSERT_EQ(control.residual.size(), 1u);
    EXPECT_EQ(control.common.front().port, ref.in("a").get_port_id());
    EXPECT_EQ(control.residual.front().port, ref.in("b").get_port_id());
    EXPECT_EQ(control.selected_enable.port, ref.in("b").get_port_id());
  }
  EXPECT_FALSE(original->build(8, {}, {}, "missing"));
  EXPECT_FALSE(original->build(8, {}, {}, "d"));
  const auto prove = [&](const auto& graph, bool equivalent) {
    lec::Lec_options opts;
    opts.engine = equivalent ? "ind" : "bmc";
    opts.cones = "false";
    opts.work_budget = 20;
    const auto result = lec::prove_equal(ref.graph.get(), graph.get(), opts);
    EXPECT_EQ(result.verdict, equivalent ? lec::Verdict::Proven : lec::Verdict::Refuted) << result.detail;
    if (equivalent) {
      EXPECT_FALSE(result.bounded);
    } else {
      EXPECT_FALSE(result.witness.empty());
    }
  };
  prove(short_gate->root, true);
  const auto partial = original->build(8, [](const auto&, const auto&, uint32_t bit) { return bit >= 4; }, {}, "b");
  ASSERT_TRUE(partial);
  prove(partial->root, true);
  // Multi-level inference must not gather the residual back into a child
  // clock. A register whose only enable is b stays on the parent.
  auto impl = original->build(0);
  ASSERT_TRUE(impl);
  auto late = impl->root->get_input_pin("b");
  auto stats = infer_clock_gates({&impl->root, 1}, {.min_bits = 8, .depth = 3, .data_term = late});
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 1u);
  EXPECT_EQ(stats->bits, 16u);
  EXPECT_EQ(stats->data_bits, 24u);
  prove(impl->root, true);
  for (auto reg : impl->root->body().nodes()) {
    if (gu::type_op_of(reg) != Ntype_op::Flop) {
      continue;
    }
    EXPECT_EQ(gu::get_driver_of_sink_name(reg, "enable"), late);
    const auto clk = gu::get_driver_of_sink_name(reg, "clock_pin");
    EXPECT_EQ(gu::is_graph_input_pin(clk), reg.get_name() == "r2");
    if (reg.get_name() == "r0") {
      gu::setup_sink_by_name(reg, "enable").del_sink();
    }
  }
  prove(impl->root, false);
}

TEST(ClockGate, LateInputKeepsItsPolarityAndReconvergentTermsOnData) {
  Fixture ref;
  const auto zero = gu::create_const(*ref.graph, *Dlop::create_integer(0));
  const auto inverted = ref.bit(Ntype_op::EQ, {ref.in("b"), zero});
  const auto mixed = ref.bit(Ntype_op::Or, {inverted, ref.in("c")});
  const auto direct = ref.bit(Ntype_op::And, {ref.in("a"), inverted});
  const auto indirect = ref.bit(Ntype_op::And, {ref.in("a"), mixed});
  const auto both = ref.bit(Ntype_op::And, {direct, mixed});
  ref.out("q0", ref.reg(direct, ref.in("clk"), true));
  ref.out("q1", ref.reg(indirect, ref.in("clk"), true));
  ref.out("q2", ref.reg(both, ref.in("clk"), true));
  ref.out("q3", ref.reg(mixed, ref.in("clk"), true));
  auto original = synth::Clock_source::capture(*ref.graph);
  ASSERT_TRUE(original);
  auto trial = original->build(8, {}, {}, "b");
  ASSERT_TRUE(trial);
  ASSERT_EQ(trial->controls.size(), 3u);
  for (const auto& control : trial->controls) {
    ASSERT_EQ(control.common.size(), 1u);
    EXPECT_EQ(control.common.front().port, ref.in("a").get_port_id());
    EXPECT_FALSE(control.residual.empty());
  }
  auto deep = original->build(0);
  ASSERT_TRUE(deep);
  const auto stats = infer_clock_gates({&deep->root, 1}, {.min_bits = 8, .depth = 3, .data_term = deep->root->get_input_pin("b")});
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 1u);
  EXPECT_EQ(stats->data_bits, 32u);
  EXPECT_EQ(stats->bits, 24u);
  for (const auto& graph : {trial->root, deep->root}) {
    lec::Lec_options opts;
    opts.engine = "ind";
    opts.cones = "false";
    opts.work_budget = 20;
    const auto result = lec::prove_equal(ref.graph.get(), graph.get(), opts);
    EXPECT_EQ(result.verdict, lec::Verdict::Proven) << result.detail;
    EXPECT_FALSE(result.bounded);
  }
}

TEST(ClockGate, LateInputStopsAtStateAndHonorsPreparationBudget) {
  Fixture f;
  auto state = f.reg({}, f.in("clk"), false, 1, f.in("b"));
  f.out("q0", f.reg(state.get_driver_pin(0), f.in("clk"), true));
  f.tie_unused_outputs();
  const Clock_gate_options options{.min_bits = 8, .depth = 3, .data_term = f.in("b")};
  EXPECT_FALSE(infer_clock_gates({&f.graph, 1}, options, [](std::string_view stage, uint64_t) { return stage != "clock-gate-data-input"; }));
  EXPECT_EQ(f.count(Ntype_op::Clock_cell), 0u);
  const auto stats = infer_clock_gates({&f.graph, 1}, options);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 1u);
  EXPECT_EQ(stats->bits, 8u);
  EXPECT_EQ(stats->data_bits, 0u);
}

TEST(ClockGate, RestoreMergedPipelineFromOriginalTransition) {
  Fixture ref;
  const auto lo = ref.reg(ref.in("a"), ref.in("clk"), true);
  const auto hi = ref.reg(ref.in("a"), ref.in("clk"), true);
  ref.out("q0", lo);
  ref.out("q1", hi);
  // Deliberately put the deleted first-stage Q on the surviving second
  // stage. These next two words become twins only after the first merge.
  ref.out("q2", ref.reg(ref.in("b"), ref.in("clk"), true, 8, hi.get_driver_pin(0)));
  ref.out("q3", ref.reg(ref.in("b"), ref.in("clk"), true, 8, lo.get_driver_pin(0)));
  const auto original = synth::Clock_source::capture(*ref.graph);
  ASSERT_TRUE(original);
  const auto odd = [](const auto&, const auto&, uint32_t bit) { return bit % 2 != 0; };
  EXPECT_FALSE(original->build(4, odd, [](auto stage, auto) { return stage != "register-merge"; }, {}, true));
  const auto mixed = original->build(4, odd, {}, {}, true);
  ASSERT_TRUE(mixed);
  ASSERT_EQ(mixed->bits.size(), 16U);
  std::set<std::pair<uint32_t, uint32_t>> origins;
  for (const auto& bit : mixed->bits) {
    const auto& control = mixed->controls.at(bit.control);
    ASSERT_EQ(control.aliases.size(), 1U);
    EXPECT_EQ(control.restored, bit.bit % 2 != 0);
    EXPECT_TRUE(origins.emplace(control.source, bit.bit).second);
    EXPECT_TRUE(origins.emplace(control.aliases.front(), bit.bit).second);
  }
  EXPECT_EQ(origins.size(), 32U);
  lec::Lec_options opts;
  opts.engine = "ind";
  opts.cones = "false";
  opts.work_budget = 20;
  const auto result = lec::prove_equal(ref.graph.get(), mixed->root.get(), opts);
  EXPECT_EQ(result.verdict, lec::Verdict::Proven) << result.detail;
  EXPECT_FALSE(result.bounded);
  const auto separate = original->build(4, odd);
  ASSERT_TRUE(separate);
  EXPECT_EQ(separate->bits.size(), 32U);
  for (const auto& control : separate->controls) {
    EXPECT_TRUE(control.aliases.empty());
  }
}

TEST(ClockGate, AnonymousNamesBelongToTheCapturedDefinition) {
  Fixture ref;
  auto reg = ref.reg(ref.in("a"), ref.in("clk"), true);
  reg.attr(hhds::attrs::name).del();
  ref.out("q0", reg);
  ref.tie_unused_outputs();
  const auto q = reg.get_driver_pin(0);
  const auto name = gu::wire_name(q);
  const auto source = synth::Clock_source::capture(*ref.graph);
  ASSERT_TRUE(source);
  ASSERT_EQ(source->states().sources.size(), 1U);
  EXPECT_TRUE(source->occurrence(0).anonymous);
  EXPECT_EQ(source->occurrence(0).node, reg.get_debug_nid());
  EXPECT_EQ(source->states().sources.front().name, name);
  const auto mixed = source->build(4, [](const auto&, const auto&, uint32_t bit) { return bit < 4; });
  ASSERT_TRUE(mixed);
  std::set<std::string> lanes;
  for (auto node : mixed->root->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Flop) {
      lanes.emplace(gu::pin_name_of(node.get_driver_pin(0)));
    }
  }
  ASSERT_EQ(lanes.size(), 8U);
  for (const auto& bit : mixed->bits) {
    EXPECT_TRUE(lanes.contains(name + "[" + std::to_string(bit.bit) + "]"));
    EXPECT_EQ(mixed->controls.at(bit.control).restored, bit.bit < 4);
  }
  EXPECT_FALSE(gu::has_name(reg));
  EXPECT_TRUE(gu::pin_name_of(q).empty());
}

TEST(ClockGate, RestoreHalfBankFromOriginalTransition) {
  Fixture ref;
  auto ab = ref.bit(Ntype_op::And, {ref.in("a"), ref.in("b")});
  auto ac = ref.bit(Ntype_op::And, {ref.in("a"), ref.in("c")});
  const auto lo = ref.reg(ab, ref.in("clk"), true);
  const auto hi = ref.reg(ac, ref.in("clk"), true);
  ref.out("q0", lo);
  ref.out("q1", hi);
  ref.tie_unused_outputs();
  auto original = synth::Clock_source::capture(*ref.graph);
  ASSERT_TRUE(original);
  const auto prove = [&](const synth::Clock_trial& trial, lec::Verdict expected = lec::Verdict::Proven) {
    lec::Lec_options options;
    options.engine = expected == lec::Verdict::Proven ? "ind" : "bmc";
    options.cones = "false";
    options.work_budget = 20;
    const auto result = lec::prove_equal(ref.graph.get(), trial.root.get(), options);
    EXPECT_EQ(result.verdict, expected) << result.detail << " " << result.witness;
    if (expected == lec::Verdict::Proven) {
      EXPECT_FALSE(result.bounded) << result.detail;
    } else {
      EXPECT_FALSE(result.witness.empty()) << result.detail;
    }
    EXPECT_TRUE(result.unmatched_ref.empty());
    EXPECT_TRUE(result.unmatched_impl.empty());
  };
  const auto all = original->build(16);
  ASSERT_TRUE(all);
  ASSERT_EQ(all->controls.size(), 2U);
  EXPECT_EQ(all->controls.front().selected_clock.node, all->controls.back().selected_clock.node);
  EXPECT_NE(all->controls.front().selected_clock.node, ref.in("clk").get_master_node().get_debug_nid());
  prove(*all);

  const auto high = [&](const auto& state, const auto&, uint32_t) { return state.node == hi.get_debug_nid(); };
  const auto mixed = original->build(16, high);
  ASSERT_TRUE(mixed);
  ASSERT_EQ(mixed->bits.size(), 16U);
  unsigned gated = 0, restored = 0;
  for (const auto& bit : mixed->bits) {
    const auto& split = mixed->controls.at(bit.control);
    const auto& source = mixed->origin->states().sources.at(split.source);
    EXPECT_EQ(bit.stage, 0U);
    EXPECT_LT(bit.bit, 8U);
    EXPECT_TRUE(source.reset.present && source.initial.constant);
    EXPECT_EQ(source.data.port, ref.in("d").get_port_id());
    ASSERT_EQ(split.common.size(), 1U);
    EXPECT_EQ(split.common.front().port, ref.in("a").get_port_id());
    ASSERT_EQ(split.residual.size(), 1U);
    if (split.restored) {
      ++restored;
      EXPECT_EQ(source.node, hi.get_debug_nid());
      EXPECT_EQ(split.residual.front().port, ref.in("c").get_port_id());
      EXPECT_EQ(split.selected_clock.node, source.clock.node);
      EXPECT_EQ(split.selected_clock.port, source.clock.port);
      EXPECT_EQ(split.selected_enable.node, source.enable.node);
      EXPECT_EQ(split.selected_enable.port, source.enable.port);
    } else {
      ++gated;
      EXPECT_EQ(source.node, lo.get_debug_nid());
      EXPECT_NE(split.selected_clock.node, source.clock.node);
      EXPECT_EQ(split.selected_enable.port, ref.in("b").get_port_id());
    }
  }
  EXPECT_EQ(gated, 8U);
  EXPECT_EQ(restored, 8U);
  prove(*mixed);

  // Split each word. The even and odd bits have different controls, but
  // every bit still belongs to exactly one source and has its original D.
  const auto odd = [](const auto&, const auto&, uint32_t bit) { return bit % 2 != 0; };
  const auto stripes = original->build(16, odd);
  ASSERT_TRUE(stripes);
  ASSERT_EQ(stripes->controls.size(), 4U);
  ASSERT_EQ(stripes->bits.size(), 16U);
  std::set<uint64_t> registers;
  for (const auto& bit : stripes->bits) {
    const auto& split = stripes->controls.at(bit.control);
    EXPECT_EQ(split.restored, bit.bit % 2 != 0);
    EXPECT_EQ(bit.selected_bit, 0U);
    EXPECT_TRUE(registers.insert(bit.selected_node).second);
    const auto& state = original->states().sources.at(split.source);
    EXPECT_EQ(split.selected_clock.node == state.clock.node, split.restored);
    if (split.restored) {
      EXPECT_EQ(split.selected_enable.node, state.enable.node);
    }
  }
  prove(*stripes);
  EXPECT_FALSE(original->build(16, odd, [](auto stage, auto) { return stage != "clock-gate-split"; }));

  // Losing the functional hold when opening the gate must be observable.
  for (auto node : mixed->root->body().nodes()) {
    if (node.get_debug_nid() == hi.get_debug_nid()) {
      gu::setup_sink_by_name(node, "enable").del_sink();
    }
  }
  prove(*mixed, lec::Verdict::Refuted);
  // Rebuild after a previous result loses its enable.
  const auto fresh = original->build(16, high);
  ASSERT_TRUE(fresh);
  prove(*fresh);
  const auto plain = original->build(16, [](const auto&, const auto&, uint32_t) { return true; });
  ASSERT_TRUE(plain);
  for (auto node : plain->root->body().nodes()) {
    EXPECT_NE(gu::type_op_of(node), Ntype_op::Clock_cell);
  }
  prove(*plain);
  EXPECT_FALSE(original->build(16, {}, [](auto stage, auto) { return stage != "clock-gate-create"; }));
  EXPECT_EQ(ref.count(Ntype_op::Clock_cell), 0U);
}

TEST(ClockGate, RestorationLeavesExplicitGatesOnTheirOwnParents) {
  Fixture f;
  for (auto port : {"q0", "q1"}) {
    const auto gate = f.gate(f.in("clk"), f.in("a"));
    f.out(port, f.reg(f.in("a"), gate));
  }
  f.tie_unused_outputs();
  const auto source = synth::Clock_source::capture(*f.graph);
  ASSERT_TRUE(source);
  const auto trial = source->build(8, [](const auto&, const auto&, uint32_t) { return true; });
  ASSERT_TRUE(trial);
  EXPECT_TRUE(trial->controls.empty());
  unsigned gates = 0, flops = 0;
  for (auto node : trial->root->body().nodes()) {
    gates += gu::type_op_of(node) == Ntype_op::Clock_cell;
    if (gu::type_op_of(node) == Ntype_op::Flop) {
      ++flops;
      EXPECT_EQ(gu::type_op_of(gu::get_driver_of_sink_name(node, "clock_pin").get_master_node()), Ntype_op::Clock_cell);
      EXPECT_EQ(gu::get_driver_of_sink_name(node, "enable"), trial->root->get_input_pin("a"));
    }
  }
  EXPECT_EQ(gates, 2U);
  EXPECT_EQ(flops, 2U);
}

TEST(ClockGate, DeMorganMappedIcgPreservesClockAndLatchPolarity) {
  for (const bool idle_high : {false, true}) {
    for (const bool invert_clock : {false, true}) {
      Fixture f;
      auto clock = f.in("clk");
      auto not_clock = f.bit(Ntype_op::Not, {clock});
      auto latch = gu::create_typed_node(*f.graph, Ntype_op::Latch, 1);
      (idle_high ? clock : not_clock).connect_sink(gu::setup_sink_by_name(latch, "enable"));
      f.in("a").connect_sink(gu::setup_sink_by_name(latch, "din"));
      auto sampled = latch.create_driver_pin(0);
      auto latch_operand = idle_high ? sampled : f.bit(Ntype_op::Not, {sampled});
      auto gate = f.bit(idle_high ? Ntype_op::And : Ntype_op::Or, {invert_clock ? clock : not_clock, latch_operand});
      f.bit(Ntype_op::Not, {gate}).connect_sink(f.graph->get_output_pin("q0"));
      const auto match = livehd::latch_contract::match_icg_def(f.graph.get());
      if (invert_clock) {
        EXPECT_FALSE(match);
      } else {
        ASSERT_TRUE(match);
        EXPECT_EQ(match->clk_in, clock);
        EXPECT_EQ(match->enable_cone, f.in("a"));
        EXPECT_EQ(match->invert, idle_high);
      }
    }
  }
}

TEST(ClockGate, CompleteEnablesTakePriorityOverABroadQualifier) {
  Fixture f;
  const auto ab = f.bit(Ntype_op::And, {f.in("a"), f.in("b")});
  const auto ba = f.bit(Ntype_op::And, {f.in("b"), f.in("a")});
  const auto ac = f.bit(Ntype_op::And, {f.in("a"), f.in("c")});
  auto lo = f.reg(ab, f.in("clk"), false, 4);
  auto hi = f.reg(ba, f.in("clk"), false, 4);
  auto other = f.reg(ac, f.in("clk"));
  const auto stats = infer(f, 8, 1);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 2U);
  EXPECT_EQ(stats->enables, 3U);
  const auto clk = gu::get_driver_of_sink_name(lo, "clock_pin");
  EXPECT_EQ(clk, gu::get_driver_of_sink_name(hi, "clock_pin"));
  EXPECT_NE(clk, gu::get_driver_of_sink_name(other, "clock_pin"));
  for (auto reg : {lo, hi, other}) {
    EXPECT_TRUE(gu::get_driver_of_sink_name(reg, "enable").is_invalid());
  }
}

TEST(ClockGate, NarrowWordCanStillUseACompleteSingleTermGate) {
  Fixture f;
  auto narrow = f.reg(f.bit(Ntype_op::And, {f.in("a"), f.in("b")}), f.in("clk"), false, 2);
  auto bank = f.reg(f.in("a"), f.in("clk"));
  const auto stats = infer(f, 4, 1);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 1U);
  EXPECT_EQ(stats->bits, 10U);
  EXPECT_EQ(gu::get_driver_of_sink_name(narrow, "clock_pin"), gu::get_driver_of_sink_name(bank, "clock_pin"));
  EXPECT_EQ(gu::get_driver_of_sink_name(narrow, "enable"), f.in("b"));
  EXPECT_TRUE(gu::get_driver_of_sink_name(bank, "enable").is_invalid());
}

// A narrow a & b & c word joins the gate of a & b, not the weaker gate of a, and keeps only c on D. Without a
// gate for a alone it still finds a & b: no single term of its enable has a gate of its own.
TEST(ClockGate, NarrowWordRidesTheCompleteGateWithTheMostOfItsEnable) {
  for (const bool with_single : {true, false}) {
    SCOPED_TRACE(with_single);
    const auto build = [&](Fixture& f, hhds::Node_class* regs) {
      const auto ab = f.bit(Ntype_op::And, {f.in("a"), f.in("b")});
      regs[0] = f.reg(f.bit(Ntype_op::And, {ab, f.in("c")}), f.in("clk"), false, 2);
      regs[1] = f.reg(ab, f.in("clk"));
      f.out("q0", regs[0]);
      f.out("q1", regs[1]);
      if (with_single) {
        regs[2] = f.reg(f.in("a"), f.in("clk"));
        f.out("q2", regs[2]);
      }
    };
    Fixture f;
    hhds::Node_class regs[3];
    build(f, regs);
    const auto stats = infer(f, 4, 1);
    ASSERT_TRUE(stats);
    EXPECT_EQ(stats->gates, with_single ? 2U : 1U);
    EXPECT_EQ(stats->bits, with_single ? 18U : 10U);
    const auto clock = [](const hhds::Node_class& reg) { return gu::get_driver_of_sink_name(reg, "clock_pin"); };
    EXPECT_EQ(clock(regs[0]), clock(regs[1]));
    EXPECT_EQ(gu::get_driver_of_sink_name(regs[0], "enable"), f.in("c"));
    EXPECT_TRUE(gu::get_driver_of_sink_name(regs[1], "enable").is_invalid());
    if (with_single) {
      EXPECT_NE(clock(regs[0]), clock(regs[2]));
      EXPECT_TRUE(gu::get_driver_of_sink_name(regs[2], "enable").is_invalid());
    }
    expect_equivalent(
        [&](Fixture& g) {
          hhds::Node_class unused[3];
          build(g, unused);
        },
        4, 1);
  }
}

TEST(ClockGate, RegistersSharingAnEnableConjunctMoveOntoOneGate) {
  Fixture f;
  auto ab = f.bit(Ntype_op::And, {f.in("a"), f.in("b")});
  auto ac = f.bit(Ntype_op::And, {f.in("a"), f.in("c")});
  auto r0 = f.reg(ab, f.in("clk"));
  auto r1 = f.reg(ac, f.in("clk"));
  auto r2 = f.reg(f.in("a"), f.in("clk"));
  f.out("q0", r0);
  f.out("q1", r1);
  f.out("q2", r2);
  // Each complete enable is below the minimum, but the common factor clears it.
  const auto stats = infer(f, 16, 1);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 1U);
  EXPECT_EQ(stats->registers, 3U);
  EXPECT_EQ(stats->bits, 24U);
  EXPECT_EQ(stats->enables, 1U);  // r2's enable was exactly `a`
  EXPECT_EQ(f.count(Ntype_op::Clock_cell), 1U);
  // r0 keeps `b`, r1 keeps `c`, r2 none.
  EXPECT_TRUE(gu::get_driver_of_sink_name(r2, "enable").is_invalid());
  EXPECT_TRUE(gu::get_driver_of_sink_name(r0, "enable") == f.in("b"));
  EXPECT_TRUE(gu::get_driver_of_sink_name(r1, "enable") == f.in("c"));
  const auto gclk = gu::get_driver_of_sink_name(r0, "clock_pin");
  EXPECT_TRUE(gclk == gu::get_driver_of_sink_name(r1, "clock_pin"));
  EXPECT_TRUE(gclk == gu::get_driver_of_sink_name(r2, "clock_pin"));
  EXPECT_TRUE(gu::type_op_of(gclk.get_master_node()) == Ntype_op::Clock_cell);
  EXPECT_TRUE(gu::get_driver_of_sink_name(gclk.get_master_node(), "en") == f.in("a"));
}

TEST(ClockGate, SmallGroupsAndOtherClocksAreLeftAlone) {
  Fixture f;
  auto r0 = f.reg(f.in("a"), f.in("clk"), false, 4);
  auto r1 = f.reg(f.in("b"), f.in("clk"), false, 4);
  f.out("q0", r0);
  f.out("q1", r1);
  const auto stats = infer(f, 8, 2);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 0U);  // 4 bits per enable, below the 8-bit minimum
  EXPECT_EQ(f.count(Ntype_op::Clock_cell), 0U);
}

// A closed gate skips only logic nothing else reads: a register fed from a port (the leaf of a pipeline) skips nothing.
TEST(ClockGate, MinConeLeavesRegistersWithoutAPrivateConeOnTheirPlainEnables) {
  Fixture f;
  auto r0 = f.reg(f.in("a"), f.in("clk"));
  auto r1 = f.reg(f.in("a"), f.in("clk"));
  f.out("q0", r0);
  f.out("q1", r1);
  const std::vector<std::shared_ptr<hhds::Graph>> defs{f.graph};
  const auto stats = infer_clock_gates(defs, {.min_bits = 8, .min_cone = 2, .depth = 1});
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 0U);
  EXPECT_EQ(f.count(Ntype_op::Clock_cell), 0U);
}

TEST(ClockGate, MinConeGatesRegistersWhoseNextStateConeIsPrivate) {
  Fixture f;
  auto x0 = f.bit(Ntype_op::Xor, {f.in("b"), f.in("c")});
  auto x1 = f.bit(Ntype_op::And, {x0, f.in("b")});
  auto y0 = f.bit(Ntype_op::Xor, {f.in("c"), f.in("rst")});
  auto y1 = f.bit(Ntype_op::And, {y0, f.in("c")});
  auto r0 = f.reg(f.in("a"), f.in("clk"), false, 8, x1);
  auto r1 = f.reg(f.in("a"), f.in("clk"), false, 8, y1);
  f.out("q0", r0);
  f.out("q1", r1);
  const std::vector<std::shared_ptr<hhds::Graph>> defs{f.graph};
  const auto stats = infer_clock_gates(defs, {.min_bits = 8, .min_cone = 4, .depth = 1});
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 1U);
}

TEST(ClockGate, MinConeDoesNotCountLogicSomethingElseAlsoReads) {
  Fixture f;
  auto x0 = f.bit(Ntype_op::Xor, {f.in("b"), f.in("c")});
  auto x1 = f.bit(Ntype_op::And, {x0, f.in("b")});
  auto y0 = f.bit(Ntype_op::Xor, {f.in("c"), f.in("rst")});
  auto y1 = f.bit(Ntype_op::And, {y0, f.in("c")});
  auto r0 = f.reg(f.in("a"), f.in("clk"), false, 8, x1);
  auto r1 = f.reg(f.in("a"), f.in("clk"), false, 8, y1);
  f.out("q0", r0);
  f.out("q1", r1);
  x1.connect_sink(f.graph->get_output_pin("q2"));  // x1 is also an output: it runs whether or not the gate is open
  y1.connect_sink(f.graph->get_output_pin("q3"));
  const std::vector<std::shared_ptr<hhds::Graph>> defs{f.graph};
  const auto stats = infer_clock_gates(defs, {.min_bits = 8, .min_cone = 4, .depth = 1});
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->gates, 0U);
}

TEST(ClockGate, ASynchronousResetKeepsTheClockRunningForTheReset) {
  Fixture f;
  auto r0 = f.reg(f.in("a"), f.in("clk"), true);
  f.out("q0", r0);
  const auto stats = infer(f, 8, 1);
  ASSERT_TRUE(stats);
  ASSERT_EQ(stats->gates, 1U);
  const auto gclk = gu::get_driver_of_sink_name(r0, "clock_pin");
  const auto en = gu::get_driver_of_sink_name(gclk.get_master_node(), "en");
  // The gate's enable is `a | rst`, never plain `a`: a stopped clock would not load the reset value.
  ASSERT_FALSE(en.is_invalid());
  EXPECT_TRUE(gu::type_op_of(en.get_master_node()) == Ntype_op::Or);
}

TEST(ClockGate, ResetOnlyInactivityDoesNotInferAnAlwaysOpenGate) {
  for (const bool active_low : {false, true}) {
    for (const bool asynchronous : {false, true}) {
      for (const bool independent_enable : {false, true}) {
        SCOPED_TRACE(::testing::Message() << "active_low=" << active_low << " asynchronous=" << asynchronous << " independent_enable=" << independent_enable);
        const auto build = [&](Fixture& f) {
          const auto zero = gu::create_const(*f.graph, *Dlop::create_integer(0));
          const auto inactive = active_low ? f.in("rst") : f.bit(Ntype_op::EQ, {f.in("rst"), zero});
          const auto enable = independent_enable ? f.in("a") : inactive;
          for (int index = 0; index < 2; ++index) {
            auto reg = f.reg(enable, f.in("clk"), true);
            gu::create_const(*f.graph, *Dlop::create_integer(active_low)).connect_sink(gu::setup_sink_by_name(reg, "negreset"));
            gu::create_const(*f.graph, *Dlop::create_integer(asynchronous)).connect_sink(gu::setup_sink_by_name(reg, "async"));
            f.out(index == 0 ? "q0" : "q1", reg);
          }
        };
        Fixture f;
        build(f);
        const bool useful = asynchronous || independent_enable;
        const auto stats = infer(f, 8, 1);
        ASSERT_TRUE(stats);
        EXPECT_EQ(stats->gates, useful ? 1U : 0U);
        EXPECT_EQ(f.count(Ntype_op::Clock_cell), useful ? 1U : 0U);
        EXPECT_EQ(stats->registers, useful ? 2U : 0U);
        if (!useful) {
          EXPECT_EQ(f.count(Ntype_op::Or), 0U) << "the reset-qualified gate would always be open";
          for (auto node : f.graph->body().nodes()) {
            if (gu::type_op_of(node) == Ntype_op::Flop) {
              EXPECT_EQ(gu::get_driver_of_sink_name(node, "clock_pin"), f.in("clk"));
              EXPECT_FALSE(gu::get_driver_of_sink_name(node, "enable").is_invalid());
            }
          }
        }
        expect_equivalent(build, 8, 1);
      }
    }
  }
}

TEST(ClockGate, OneBitAdaptersDoNotHideInactiveSynchronousReset) {
  for (bool active_low : {false, true}) {
    const auto build = [&](Fixture& f) {
      auto ext = gu::create_typed_node(*f.graph, Ntype_op::Sext);
      f.in("rst").connect_sink(gu::setup_sink_by_name(ext, "a"));
      gu::create_const(*f.graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(ext, "b"));
      auto adapted = ext.create_driver_pin(0);
      gu::set_sbits(adapted, 1);
      const auto zero = gu::create_const(*f.graph, *Dlop::create_integer(0));
      const auto inactive = active_low ? adapted : f.bit(Ntype_op::EQ, {adapted, zero});
      const auto write = f.bit(Ntype_op::And, {inactive, f.in("a")});
      for (auto en : {inactive, write}) {
        auto reg = f.reg(en, f.in("clk"), true);
        gu::create_const(*f.graph, *Dlop::create_integer(active_low)).connect_sink(gu::setup_sink_by_name(reg, "negreset"));
        f.out(en == inactive ? "q0" : "q1", reg);
      }
    };
    Fixture f;
    build(f);
    const auto stats = infer(f, 8, 1);
    ASSERT_TRUE(stats);
    EXPECT_EQ(stats->gates, 1U);
    EXPECT_EQ(stats->bits, 8U);
    EXPECT_EQ(stats->enables, 1U);
    for (auto node : f.graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Clock_cell) {
        const auto en = gu::get_driver_of_sink_name(node, "en");
        ASSERT_EQ(gu::type_op_of(en.get_master_node()), Ntype_op::Or);
        const auto terms = gu::inp_drivers_of(en.get_master_node(), "as");
        ASSERT_EQ(terms.size(), 2U);
        EXPECT_TRUE(terms[0] == f.in("a") || terms[1] == f.in("a"));
      }
    }
    expect_equivalent(build, 8, 1);
  }
}

TEST(ClockGate, NestedGatesFactorTheNextSharedConjunct) {
  Fixture f;
  auto ab = f.bit(Ntype_op::And, {f.in("a"), f.in("b")});
  auto ac = f.bit(Ntype_op::And, {f.in("a"), f.in("c")});
  auto abc = f.bit(Ntype_op::And, {f.in("a"), f.in("b"), f.in("c")});
  auto r0 = f.reg(ab, f.in("clk"));
  auto r1 = f.reg(abc, f.in("clk"));
  auto r2 = f.reg(ac, f.in("clk"));
  f.out("q0", r0);
  f.out("q1", r1);
  f.out("q2", r2);
  const auto stats = infer(f, 16, 2);
  ASSERT_TRUE(stats);
  // `a` is shared by all three, then `b` by r0 and r1 (16 bits): two gates, the second clocked by the first.
  EXPECT_EQ(stats->gates, 2U);
  EXPECT_EQ(f.count(Ntype_op::Clock_cell), 2U);
  const auto inner = gu::get_driver_of_sink_name(r0, "clock_pin");
  EXPECT_TRUE(inner == gu::get_driver_of_sink_name(r1, "clock_pin"));
  const auto outer = gu::get_driver_of_sink_name(inner.get_master_node(), "clk_ref");
  EXPECT_TRUE(gu::type_op_of(outer.get_master_node()) == Ntype_op::Clock_cell);
  EXPECT_TRUE(gu::get_driver_of_sink_name(r2, "clock_pin") == outer);
}

// Gates for different shared enables on one clock are SIBLINGS on that clock, not a chain.
TEST(ClockGate, IndependentGatesAreBothClockedByTheOriginalClock) {
  Fixture f;
  auto r0 = f.reg(f.in("a"), f.in("clk"));
  auto r1 = f.reg(f.in("b"), f.in("clk"));
  f.out("q0", r0);
  f.out("q1", r1);
  const auto stats = infer(f, 8, 2);
  ASSERT_TRUE(stats);
  ASSERT_EQ(stats->gates, 2U);
  for (const auto& r : {r0, r1}) {
    const auto gclk = gu::get_driver_of_sink_name(r, "clock_pin");
    ASSERT_TRUE(gu::type_op_of(gclk.get_master_node()) == Ntype_op::Clock_cell);
    EXPECT_TRUE(gu::get_driver_of_sink_name(gclk.get_master_node(), "clk_ref") == f.in("clk"));
  }
}

TEST(ClockGate, ExistingGatesInARowCollapse) {
  Fixture f;
  // outer checks a; the next one checks a & b (only b is new, and the cascade becomes one level); the third checks a again
  // (nothing new): it IS the outer gate.
  auto outer = f.gate(f.in("clk"), f.in("a"));
  auto inner = f.gate(outer, f.bit(Ntype_op::And, {f.in("a"), f.in("b")}));
  auto same = f.gate(outer, f.in("a"));
  auto r0 = f.reg({}, inner);
  auto r1 = f.reg({}, same);
  f.out("q0", r0);
  f.out("q1", r1);
  const std::vector<std::shared_ptr<hhds::Graph>> defs{f.graph};
  const auto stats = collapse_clock_gates(defs);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->collapsed, 2U);
  EXPECT_EQ(f.count(Ntype_op::Clock_cell), 2U);  // the outer gate and the inner one, now a sibling checking a & b
  EXPECT_TRUE(gu::get_driver_of_sink_name(r1, "clock_pin") == outer);
  const auto gclk = gu::get_driver_of_sink_name(r0, "clock_pin");
  EXPECT_TRUE(gu::get_driver_of_sink_name(gclk.get_master_node(), "clk_ref") == f.in("clk"));
  const auto en = gu::get_driver_of_sink_name(gclk.get_master_node(), "en");
  ASSERT_TRUE(gu::type_op_of(en.get_master_node()) == Ntype_op::And);
}

TEST(ClockGate, CollapsePreservesAStoppedOuterClock) {
  Fixture f;
  auto outer = f.gate(f.in("clk"), gu::create_const(*f.graph, *Dlop::create_integer(0)));
  auto inner = f.gate(outer, f.in("a"));
  auto reg = f.reg({}, inner);
  f.out("q0", reg);
  const std::vector<std::shared_ptr<hhds::Graph>> defs{f.graph};
  ASSERT_TRUE(collapse_clock_gates(defs));
  const auto clock = gu::get_driver_of_sink_name(reg, "clock_pin");
  ASSERT_FALSE(clock.is_invalid());
  EXPECT_TRUE(gu::get_driver_of_sink_name(clock.get_master_node(), "clk_ref") == outer);
  EXPECT_EQ(f.count(Ntype_op::Clock_cell), 2U);
}

TEST(ClockGate, IdenticalGatesMergeAndImpliedRegisterEnablesVanish) {
  Fixture f;
  auto g0 = f.gate(f.in("clk"), f.in("a"));
  auto g1 = f.gate(f.in("clk"), f.in("a"));
  auto r0 = f.reg(f.in("a"), g0);  // the gate already checks a
  auto r1 = f.reg(f.in("b"), g1);
  f.out("q0", r0);
  f.out("q1", r1);
  const std::vector<std::shared_ptr<hhds::Graph>> defs{f.graph};
  const auto stats = collapse_clock_gates(defs);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->duplicates, 1U);
  EXPECT_EQ(stats->redundant, 1U);
  EXPECT_EQ(f.count(Ntype_op::Clock_cell), 1U);
  EXPECT_TRUE(gu::get_driver_of_sink_name(r0, "enable").is_invalid());
  EXPECT_TRUE(gu::get_driver_of_sink_name(r1, "enable") == f.in("b"));
}

TEST(ClockGate, GatedDesignsAreEquivalentToTheEnableForm) {
  expect_equivalent(
      [](Fixture& f) {
        auto ab = f.bit(Ntype_op::And, {f.in("a"), f.in("b")});
        auto ac = f.bit(Ntype_op::And, {f.in("a"), f.in("c")});
        f.out("q0", f.reg(ab, f.in("clk")));
        f.out("q1", f.reg(ac, f.in("clk")));
        f.out("q2", f.reg(f.in("a"), f.in("clk")));
      },
      8, 2);
}

TEST(ClockGate, OneSharedEnableIsEquivalent) {
  expect_equivalent(
      [](Fixture& f) {
        f.out("q0", f.reg(f.in("a"), f.in("clk")));
        f.out("q1", f.reg(f.in("a"), f.in("clk")));
      },
      8, 1);
}

TEST(ClockGate, ANestedGateIsEquivalent) {
  expect_equivalent(
      [](Fixture& f) {
        auto ab = f.bit(Ntype_op::And, {f.in("a"), f.in("b")});
        f.out("q0", f.reg(ab, f.in("clk")));
        f.out("q1", f.reg(f.in("a"), f.in("clk")));
      },
      8, 2);
}

TEST(ClockGate, AConjunctionIsEquivalent) {
  expect_equivalent(
      [](Fixture& f) {
        auto ab = f.bit(Ntype_op::And, {f.in("a"), f.in("b")});
        auto ac = f.bit(Ntype_op::And, {f.in("a"), f.in("c")});
        f.out("q0", f.reg(ab, f.in("clk")));
        f.out("q1", f.reg(ac, f.in("clk")));
      },
      8, 1);
}

TEST(ClockGate, SynchronousResetDesignsAreEquivalentToo) {
  expect_equivalent(
      [](Fixture& f) {
        auto ab = f.bit(Ntype_op::And, {f.in("a"), f.in("b")});
        f.out("q0", f.reg(ab, f.in("clk"), true));
        f.out("q1", f.reg(f.in("a"), f.in("clk"), true));
      },
      8, 2);
}

}  // namespace
}  // namespace livehd::clock_gate
