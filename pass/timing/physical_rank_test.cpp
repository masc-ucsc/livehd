// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "physical_rank.hpp"

#include <cmath>
#include <format>
#include <map>
#include <string>

#include "cell.hpp"
#include "critical_targets.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "test_library.hpp"

namespace fast = livehd::timing::fast;
namespace gu = livehd::graph_util;
namespace lt = livehd::liberty::timing;
namespace ph = livehd::physical;

namespace {
// d -> ua(FF) -> inv -> ub(FF) -> q, both flops on clk.
struct Design {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph;
  Design() {
    auto ff = library.create_io("FF");
    ff->add_input("CLK", 1);
    ff->add_input("D", 2);
    ff->add_output("Q", 3);
    auto inv = library.create_io("INV");
    inv->add_input("A", 1);
    inv->add_output("Y", 2);
    auto top = library.create_io("top");
    top->add_input("clk", 1);
    top->add_input("d", 2);
    top->add_output("q", 3);
    graph = top->create_graph();
    auto& g = *graph;
    const auto make = [&](const std::shared_ptr<hhds::GraphIO>& io, std::string_view name) {
      auto node = gu::create_typed_node(g, Ntype_op::Sub);
      node.set_subnode(io);
      node.set_name(name);
      return node;
    };
    const auto ua = make(ff, "ua"), ub = make(ff, "ub"), ui = make(inv, "inv");
    g.get_input_pin("d").connect_sink(ua.create_sink_pin("D"));
    g.get_input_pin("clk").connect_sink(ua.create_sink_pin("CLK"));
    g.get_input_pin("clk").connect_sink(ub.create_sink_pin("CLK"));
    ua.create_driver_pin("Q").connect_sink(ui.create_sink_pin("A"));
    ui.create_driver_pin("Y").connect_sink(ub.create_sink_pin("D"));
    ub.create_driver_pin("Q").connect_sink(g.get_output_pin("q"));
  }
};

// The RC snapshot of the nets the placer sees; `wire` scales the wire of the inverter's input net.
std::shared_ptr<const ph::Parasitics> rc(double cap_ff, double res_ohm, std::string_view prefix = {}) {
  auto p = std::make_shared<ph::Parasitics>();
  const auto name = [&](std::string_view pin) { return std::format("{}{}", prefix, pin); };
  ph::Rc_net n1;
  n1.driver = name("ua:Q");
  n1.nodes = {
      { name("ua:Q"),      0},
      {name("inv:A"), cap_ff}
  };
  n1.edges = {
      {0, 1, res_ohm}
  };
  ph::Rc_net n2;
  n2.driver = name("inv:Y");
  n2.nodes = {
      {name("inv:Y"), 0},
      { name("ub:D"), 0}
  };
  n2.edges = {
      {0, 1, 0}
  };
  p->nets = {n1, n2};
  return p;
}

fast::Physical_ranker::Options options() {
  fast::Physical_ranker::Options o;
  o.liberty_texts.push_back(fast::test::library_text(1.0));
  const auto unit = lt::parse(o.liberty_texts[0]).time_unit_ps;
  o.sdc_text = std::format("create_clock -name clk -period {} [get_ports clk]\n", 1000.0 / unit);
  return o;
}
}  // namespace

TEST(PhysicalRank, BufferPlanningSeesResolvedPortDriveAndOutputLoad) {
  Design design;
  auto opt = options();
  const auto cap_unit = lt::parse(opt.liberty_texts.front()).capacitance_unit_ff;
  opt.sdc_text += std::format("set_driving_cell -lib_cell INV -pin Y [get_ports d]\nset_load {} [get_ports q]\n", 7.5 / cap_unit);
  fast::Physical_ranker ranker(std::move(opt));
  auto with_ports = std::make_shared<ph::Parasitics>(*rc(0, 0));
  ph::Rc_net output;
  output.driver = "ub:Q";
  output.nodes = {
      {"ub:Q", 0},
      {   "q", 0}
  };
  output.edges = {
      {0, 1, 0}
  };
  with_ports->nets.push_back(std::move(output));
  for (const auto& feedback : {ranker.rank(design.graph, with_ports, {}), ranker.evaluate(design.graph, with_ports, {})}) {
    ASSERT_TRUE(feedback.port_drives);
    ASSERT_TRUE(feedback.port_drives->contains("d"));
    EXPECT_EQ(feedback.port_drives->at("d").first.str(), "INV");
    EXPECT_EQ(feedback.port_drives->at("d").second.str(), "Y");
    const auto load = feedback.find_rank("q");
    ASSERT_TRUE(load);
    EXPECT_NEAR(load->capacitance_ff, 7.5, 1e-4);
  }
}

TEST(PhysicalRank, WireDelayLowersTheSlackOfTheEndpointItFeeds) {
  Design design;
  fast::Physical_ranker ranker(options());
  const std::set<std::string> no_cuts;
  const auto bare = ranker.rank(design.graph, rc(0, 0), no_cuts);
  const auto wire = ranker.rank(design.graph, rc(5, 2000), no_cuts);  // 2 kΩ into 5 fF + the 2 fF pin
  ASSERT_TRUE(bare.ranking() && wire.ranking());
  for (const auto& u : ranker.unsupported()) {
    ADD_FAILURE() << u;
  }
  EXPECT_EQ(ranker.statistics().unresolved_labels, 0u);
  EXPECT_EQ(ranker.engine()->report().endpoints, 2u);
  EXPECT_TRUE(bare.ranking_only);
  EXPECT_EQ(ranker.statistics().binds, 1u);   // the same graph is bound once
  EXPECT_EQ(ranker.statistics().remaps, 1u);  // and the same labels are mapped once
  const auto* a = bare.ranking()->find("ub:D");
  const auto* b = wire.ranking()->find("ub:D");
  ASSERT_TRUE(a && b);
  ASSERT_TRUE(std::isfinite(a->slack));
  // The wire adds about its Elmore delay 2 * (5 + 2) = 14 ps (read through the driver ramp, so a little less: the
  // dmp single-pole model), and the heavier load slows the flop's Q on top of it.
  EXPECT_GT(a->slack - b->slack, 12.0);
  EXPECT_LT(a->slack - b->slack, 40.0);
  // The clock pins are marked; the labels are sorted and unique; each net lists its labelled pins.
  ASSERT_TRUE(wire.ranking()->find("inv:A"));
  const auto& labels = wire.ranking()->layout->labels;
  EXPECT_TRUE(std::is_sorted(labels.begin(), labels.end()));
  EXPECT_EQ(wire.ranking()->layout->net_offsets.size(), 3u);
  EXPECT_EQ(wire.ranking()->layout->net_pins.size(), 4u);
}

TEST(PhysicalRank, WiresThatTheCallerSolvedGiveTheSameTiming) {
  Design design;
  fast::Physical_ranker whole(options()), given(options());
  for (auto* ranker : {&whole, &given}) {
    ranker->set_virtual_default({"BUF", 16, {"BUF"}});  // for the load of the second net, which is too much for its driver
  }
  const auto compare = [&] {
    const auto &a = *whole.engine(), &b = *given.engine();
    ASSERT_EQ(whole.bound()->netlist->pins(), given.bound()->netlist->pins());
    EXPECT_EQ(a.report().wns_ps, b.report().wns_ps);
    for (uint32_t pin = 0; pin < whole.bound()->netlist->pins(); ++pin) {
      EXPECT_EQ(a.slack(pin), b.slack(pin)) << pin;
      EXPECT_EQ(a.hold_slack(pin), b.hold_slack(pin)) << pin;
      for (unsigned t = 0; t < 2; ++t) {
        EXPECT_EQ(a.arrival(pin, 0, t), b.arrival(pin, 0, t)) << pin;
        EXPECT_EQ(a.slew(pin, 0, t), b.slew(pin, 0, t)) << pin;
      }
    }
  };
  const auto placed = std::make_shared<ph::Parasitics>(*rc(5, 2000));
  placed->nets[1].nodes[1].capacitance_ff = 60;
  (void)whole.evaluate(design.graph, placed, {});
  given.evaluate_wires(design.graph, [&](fast::Wire_model& wire) {
    const auto& netlist = *given.bound()->netlist;
    const auto pin_of = [&](const livehd::Pin_label& label) {
      for (uint32_t pin = 0; pin < netlist.pins(); ++pin) {
        const auto cell = netlist.cell_of(pin);
        if (given.bound()->cell_node[cell].is_valid() && label == std::format("{}:{}", given.bound()->name(cell), netlist.pin_type(pin).name)) {
          return pin;
        }
      }
      ADD_FAILURE() << label;
      return fast::no_index;
    };
    fast::Net_solver solver;
    fast::Net_solver::Solved solved;
    for (const auto& net : placed->nets) {
      const std::vector<uint32_t> pins{pin_of(net.nodes[0].pin), pin_of(net.nodes[1].pin)};
      ASSERT_TRUE(solver.solve(netlist, net, pins, 0, pins[0], solved));
      fast::set_wire(wire, netlist, pins, pins[0], solved);
    }
  });
  compare();
  const float with_wires = given.engine()->report().wns_ps;
  // Every call starts from no wires at all.
  given.evaluate_wires(design.graph, [](fast::Wire_model&) {});
  (void)whole.evaluate(design.graph, rc(0, 0), {});
  compare();
  EXPECT_GT(given.engine()->report().wns_ps, with_wires + 10);
}

TEST(PhysicalRank, ATwinTimesTheSameWithoutTheOther) {
  Design design;
  auto first = std::make_unique<fast::Physical_ranker>(options());
  first->set_virtual_default({"BUF", 16, {"BUF"}});
  first->set_si(std::make_shared<std::vector<fast::Si_coupling>>(1, fast::Si_coupling{livehd::Pin_label("ua:Q"), livehd::Pin_label("inv:Y"), 4.f}), {3, 0.01f});
  const auto placed = std::make_shared<ph::Parasitics>(*rc(5, 2000));
  placed->nets[1].nodes[1].capacitance_ff = 60;
  (void)first->evaluate(design.graph, placed, {});
  const auto slack = first->engine()->report().wns_ps;
  const auto rounds = first->si_statistics().first_rounds;
  const auto twin = first->twin();
  EXPECT_EQ(twin->engine(), nullptr);
  first.reset();
  (void)twin->evaluate(design.graph, placed, {});
  EXPECT_EQ(twin->engine()->report().wns_ps, slack);
  EXPECT_EQ(twin->si_statistics().resolved_pairs, 1u);
  EXPECT_EQ(twin->si_statistics().first_rounds, rounds);
}

TEST(PhysicalRank, SharedTargetsUseOccurrenceIdentityAndOwnTheirValues) {
  Design design;
  auto policy = options();
  policy.engine.critical_targets = fast::Critical_target_policy{10, 100};
  fast::Physical_ranker ranker(std::move(policy));
  const auto bare = ranker.evaluate(design.graph, rc(0, 0), {});
  const auto slow = ranker.evaluate(design.graph, rc(5, 250000), {});
  ASSERT_TRUE(bare.critical_targets && slow.critical_targets);
  EXPECT_EQ(bare.critical_targets->population(), 1u);
  EXPECT_TRUE(bare.critical_targets->cells().empty());
  const auto* target = slow.critical_targets->find("inv");
  ASSERT_TRUE(target);
  EXPECT_TRUE(target->violating());
  EXPECT_TRUE(target->mffc_root);
  EXPECT_EQ(target->rank, 1u);
  for (const auto node : design.graph->body().nodes()) {
    if (node.get_name() == "inv") {
      EXPECT_EQ(slow.critical_targets->find(node), target);
      EXPECT_EQ(slow.critical_targets->pin_score(node.get_sink_pin("A")), slow.find_label("inv:A")->criticality);
    }
  }
  const auto frozen = fast::Physical_ranker::from_frozen_checkpoint(ranker.whatif().frozen_checkpoint());
  const auto replay = frozen->evaluate_frozen({});
  ASSERT_TRUE(replay.critical_targets && replay.critical_targets->find("inv"));
  EXPECT_EQ(replay.critical_targets->population(), slow.critical_targets->population());
  EXPECT_FLOAT_EQ(replay.find_label("inv:A")->criticality, slow.find_label("inv:A")->criticality);
  EXPECT_FALSE(ranker.evaluate(design.graph, rc(0, 0), {}).critical_targets->find("inv"));
  EXPECT_EQ(slow.critical_targets->find("inv"), target);
}

TEST(PhysicalRank, HierarchicalWireLabelsAndChildEdits) {
  Design design;
  const auto wrapper = design.library.create_io("wrapper");
  wrapper->add_input("clk", 1);
  wrapper->add_input("d", 2);
  wrapper->add_output("q", 3);
  const auto graph = wrapper->create_graph();
  auto stage = gu::create_typed_node(*graph, Ntype_op::Sub);
  stage.set_subnode(design.graph->get_io());
  stage.set_name("stage");
  graph->get_input_pin("clk").connect_sink(stage.create_sink_pin("clk"));
  graph->get_input_pin("d").connect_sink(stage.create_sink_pin("d"));
  stage.create_driver_pin("q").connect_sink(graph->get_output_pin("q"));

  fast::Physical_ranker ranker(options());
  const auto wire = rc(5, 2000, "stage.");
  const auto before = ranker.rank(graph, wire, {});
  ASSERT_TRUE(before.ranking());
  const auto* pin = before.ranking()->find("stage.ub:D");
  ASSERT_TRUE(pin && std::isfinite(pin->slack));
  EXPECT_EQ(ranker.statistics().unresolved_labels, 0u);
  const auto again = ranker.rank(graph, wire, {});
  EXPECT_DOUBLE_EQ(again.ranking()->find("stage.ub:D")->slack, pin->slack);
  EXPECT_EQ(ranker.statistics().binds, 1u);

  for (auto node : design.graph->body().nodes()) {
    if (node.get_name() == "ub") {
      gu::drop_drivers(node.get_sink_pin("D"));
    }
  }
  const auto after = ranker.rank(graph, wire, {});
  EXPECT_EQ(ranker.statistics().binds, 2u);
  ASSERT_TRUE(after.ranking()->find("stage.ub:D"));
  EXPECT_FALSE(std::isfinite(after.ranking()->find("stage.ub:D")->slack));
}

TEST(PhysicalRank, SharedTargetsDistinguishSiblingOccurrences) {
  Design design;
  const auto top = design.library.create_io("parent");
  top->add_input("clk", 1);
  top->add_input("d", 2);
  top->add_output("first_q", 3);
  top->add_output("second_q", 4);
  const auto graph = top->create_graph();
  for (const auto* name : {"first", "second"}) {
    auto stage = gu::create_typed_node(*graph, Ntype_op::Sub);
    stage.set_subnode(design.graph->get_io());
    stage.set_name(name);
    graph->get_input_pin("clk").connect_sink(stage.create_sink_pin("clk"));
    graph->get_input_pin("d").connect_sink(stage.create_sink_pin("d"));
    stage.create_driver_pin("q").connect_sink(graph->get_output_pin(std::string(name) + "_q"));
  }
  auto wires = std::make_shared<ph::Parasitics>(*rc(5, 250000, "first."));
  const auto fast_wires = rc(0, 0, "second.");
  wires->nets.insert(wires->nets.end(), fast_wires->nets.begin(), fast_wires->nets.end());
  auto policy = options();
  policy.engine.critical_targets = fast::Critical_target_policy{10, 50};
  fast::Physical_ranker ranker(std::move(policy));
  const auto feedback = ranker.evaluate(graph, wires, {});
  ASSERT_TRUE(feedback.critical_targets);
  const auto& targets = *feedback.critical_targets;
  EXPECT_EQ(targets.population(), 2u);
  ASSERT_EQ(targets.cells().size(), 1u);
  EXPECT_EQ(targets.instance_name(targets.cells().front()), "first.inv");
  unsigned seen = 0;
  const auto view = graph->occurrences();
  for (const auto& node : view.nodes()) {
    if (node.get_name() != "inv") {
      continue;
    }
    ++seen;
    const auto name = node.get_hier_name();
    EXPECT_EQ(targets.find(node), targets.find(name));
    EXPECT_EQ(targets.pin_score(node.get_sink_pin("A")), feedback.find_label(name + ":A")->criticality);
  }
  EXPECT_EQ(seen, 2u);
}

TEST(PhysicalRank, ExpiredTrialBindingCannotMatchAReusedGraphAddress) {
  Design design;
  fast::Physical_ranker ranker(options());
  // Give two handles the same address and epoch with distinct lifetimes, as
  // when an allocator reuses a rejected trial's storage for the next graph.
  {
    std::shared_ptr<hhds::Graph> trial(std::make_shared<int>(0), design.graph.get());
    EXPECT_FALSE(ranker.evaluate(trial, rc(0, 0), {}).ranking_only);
    EXPECT_TRUE(ranker.binding_current(*trial));
  }
  EXPECT_FALSE(ranker.binding_current(*design.graph));
  EXPECT_FALSE(ranker.evaluate(design.graph, rc(0, 0), {}).ranking_only);
  EXPECT_EQ(ranker.statistics().binds, 2u);
}

TEST(PhysicalRank, StructuralChangeRebindsAndCutsRemoveTheStart) {
  Design design;
  fast::Physical_ranker ranker(options());
  const auto before = ranker.rank(design.graph, rc(5, 2000), {});
  const auto* d0 = before.ranking()->find("ub:D");
  ASSERT_TRUE(d0 && std::isfinite(d0->slack));
  // Cutting the driver of the first net removes the path through it: ub:D has no arrival any more.
  const auto cut = ranker.rank(design.graph, rc(5, 2000), {"ua:Q"});
  const auto* d1 = cut.ranking()->find("ub:D");
  ASSERT_TRUE(d1);
  EXPECT_FALSE(std::isfinite(d1->slack));
  EXPECT_EQ(ranker.statistics().binds, 1u);
  // A structural edit advances the body epoch: the next call binds again.
  auto extra = gu::create_typed_node(*design.graph, Ntype_op::Sub);
  extra.set_subnode(design.library.find_io("INV"));
  const auto after = ranker.rank(design.graph, rc(5, 2000), {});
  EXPECT_EQ(ranker.statistics().binds, 2u);
  EXPECT_TRUE(std::isfinite(after.ranking()->find("ub:D")->slack));
  // A resize (the same node with another cell) is a structural change too, and the slack follows the new cell.
  auto buf = design.library.create_io("BUF");
  buf->add_input("A", 1);
  buf->add_output("Y", 2);
  for (auto node : design.graph->body().nodes()) {
    if (node.get_name() == "inv") {
      node.set_subnode(buf);
    }
  }
  const auto resized = ranker.rank(design.graph, rc(5, 2000), {});
  EXPECT_EQ(ranker.statistics().binds, 3u);
  EXPECT_NE(resized.ranking()->find("ub:D")->slack, after.ranking()->find("ub:D")->slack);
}

TEST(PhysicalRank, DetailedEvaluationFillsTheFeedback) {
  Design design;
  fast::Physical_ranker ranker(options());
  const auto fb = ranker.evaluate(design.graph, rc(5, 2000), {});
  ASSERT_TRUE(fb.wns.has_value());
  ASSERT_TRUE(fb.hold_wns.has_value());
  EXPECT_GT(*fb.wns, 0);  // a 1 ns clock against a flop, an inverter and a flop
  EXPECT_GT(fb.area, 0);
  EXPECT_GT(fb.delay, 0);
  EXPECT_FALSE(fb.ranking_only);
  ASSERT_TRUE(fb.detailed());
  const auto* d = fb.find_label("ub:D");
  ASSERT_TRUE(d);
  ASSERT_TRUE(d->slack && d->required && d->arrival && d->slew);
  EXPECT_GE(*d->slack, *d->required - *d->arrival - 1e-3);  // the extremes are taken per field, over both transitions
  EXPECT_NEAR(*d->slack, *fb.wns, 1e-3);                    // the only endpoint on the worst path
  EXPECT_TRUE(d->hold_slack.has_value());
  const auto* q = fb.find_label("ua:Q");
  ASSERT_TRUE(q && q->load_ff);
  EXPECT_NEAR(*q->load_ff, 5 + 2, 1e-3);  // the wire plus the inverter's input pin
  EXPECT_FALSE(q->clock);
  ASSERT_FALSE(fb.path.empty());
  EXPECT_EQ(fb.path.back(), "ub:D");
}

TEST(PhysicalRank, VirtualRootWithoutAMasterIsTimedWithTheDefaultBuffer) {
  Design design;
  auto wide = std::make_shared<ph::Parasitics>(*rc(0, 0));
  wide->nets[1].nodes[1].capacitance_ff = 60;  // far over the inverter's 5 fF limit: only a buffer can drive it
  const auto slack = [&](bool buffered, bool rooted) {
    fast::Physical_ranker ranker(options());
    if (buffered) {
      ranker.set_virtual_default({"BUF", 16, {"BUF"}});
    }
    if (rooted) {
      // What removing a pair of inverters records: the net wants a tree, and no buffer master was there to name.
      ranker.set_virtual_roots(
          std::make_shared<std::map<std::string, fast::Physical_ranker::Virtual_root>>(std::map<std::string, fast::Physical_ranker::Virtual_root>{
              {"inv:Y", {"", 16, {}}}
      }));
    }
    return ranker.evaluate(design.graph, wide, {}).wns.value();
  };
  EXPECT_NE(slack(true, false), slack(false, false));
  EXPECT_DOUBLE_EQ(slack(true, true), slack(true, false));
}

TEST(PhysicalRank, WhatifEditsAgreeWithAFullEvaluationOfTheEditedDesign) {
  const std::set<std::string> no_cuts;
  Design design;
  fast::Physical_ranker ranker(options());
  const auto base = ranker.evaluate(design.graph, rc(5, 2000), no_cuts);
  auto& w = ranker.whatif();
  const double wns0 = w.wns();
  EXPECT_NEAR(wns0, *base.wns, 1e-3);
  EXPECT_NEAR(*w.pin("ub:D").slack, *base.find_label("ub:D")->slack, 1e-3);
  EXPECT_NEAR(*w.load("ua:Q"), 7.0, 1e-3);
  EXPECT_NEAR(w.clock_period(), 1000.0, 1e-3);
  const auto analysis = w.setup_analysis();
  EXPECT_EQ(analysis.engine, "fast");
  EXPECT_TRUE(analysis.full_cycle);
  EXPECT_NEAR(analysis.periods_ps.at("clk"), 1000.0, 1e-3);
  EXPECT_NEAR(*w.pin_capacitance("INV", "A"), 2.0, 1e-3);
  ASSERT_TRUE(w.arc("INV", "A", "Y", 10, 5).has_value());
  EXPECT_FALSE(w.arc("INV", "A", "Nope", 10, 5).has_value());

  // A resize against the full evaluation of a design that has the other cell.
  const auto m = w.mark();
  w.resize("inv", "INV2");
  const double resized = w.wns();
  EXPECT_NE(resized, wns0);
  {
    Design other;
    auto inv2 = other.library.create_io("INV2");
    inv2->add_input("A", 1);
    inv2->add_output("Y", 2);
    for (auto node : other.graph->body().nodes()) {
      if (node.get_name() == "inv") {
        node.set_subnode(inv2);
      }
    }
    fast::Physical_ranker fresh(options());
    const auto fb = fresh.evaluate(other.graph, rc(5, 2000), no_cuts);
    EXPECT_NEAR(resized, *fb.wns, 1e-3);
    EXPECT_NEAR(*w.pin("ub:D").slack, *fb.find_label("ub:D")->slack, 1e-3);
  }
  w.rollback(m);
  EXPECT_NEAR(w.wns(), wns0, 1e-4);

  // A buffer in front of the inverter: it slows the path, and rolling back removes the cell and its name.
  w.add_cell("buf1", "BUF");
  auto net1 = rc(5, 2000);
  auto edited = std::make_shared<ph::Parasitics>(*net1);
  edited->nets[0].nodes = {
      {  "ua:Q", 0},
      {"buf1:A", 1}
  };
  edited->nets[0].edges = {
      {0, 1, 500}
  };
  ph::Rc_net out;
  out.driver = "buf1:Y";
  out.nodes = {
      {"buf1:Y", 0},
      { "inv:A", 2}
  };
  out.edges = {
      {0, 1, 500}
  };
  w.set_net(edited->nets[0]);
  w.set_net(out);
  const double buffered = w.wns();
  EXPECT_LT(buffered, wns0);
  const auto failing = w.failing_endpoints(1e9);
  ASSERT_FALSE(failing.empty());
  EXPECT_EQ(failing.front().first, "ub:D");
  EXPECT_NEAR(failing.front().second, buffered, 1e-3);
  EXPECT_GT(w.pin("buf1:Y").arrival.value_or(0), 0);
  w.rollback(m);
  EXPECT_NEAR(w.wns(), wns0, 1e-4);
  EXPECT_FALSE(w.pin("buf1:Y").arrival.has_value());
  // A full evaluation after edits starts from the base again.
  const auto again = ranker.evaluate(design.graph, rc(5, 2000), no_cuts);
  EXPECT_NEAR(*again.wns, wns0, 1e-4);
  EXPECT_THROW(w.resize("nothing", "INV2"), std::invalid_argument);
}

// synth.io_load is the load of a primary output of the top. A bit a native memory samples is an endpoint inside the
// design (the binder's internal port): it is checked like an output and sees no external load.
TEST(PhysicalRank, AnEndpointInsideTheDesignSeesNoIoLoad) {
  const auto library = lt::parse(fast::test::library_text(1.0));
  const lt::Library* pointers[] = {&library};
  const std::string names[] = {"typ"};
  const auto types = fast::Cell_types::build(pointers, names);
  fast::Netlist netlist(types);
  const auto in = netlist.add_input_port("in"), out = netlist.add_output_port("out"), bit = netlist.add_output_port("mem:in_3[0]", true);
  netlist.connect(netlist.pin(in, 0u), netlist.pin(out, 0u));
  netlist.connect(netlist.pin(in, 0u), netlist.pin(bit, 0u));
  netlist.finalize();
  ASSERT_EQ(netlist.ports().size(), 3u);
  EXPECT_FALSE(netlist.ports()[1].internal);
  EXPECT_TRUE(netlist.ports()[2].internal);

  for (const bool with_sdc : {false, true}) {
    fast::Constraints constraints;
    if (with_sdc) {
      constraints.clocks.push_back({"v", "", 1000, 0, 0});
    }
    fast::complete_constraints(constraints, netlist, !with_sdc, true, 1000, 12);
    std::map<std::string, float> load;
    std::map<std::string, bool> checked;
    for (const auto& output : constraints.outputs) {
      load[output.port] += output.load_ff;
      checked[output.port] = checked[output.port] || output.check;
    }
    EXPECT_EQ(load["out"], 12) << with_sdc;
    EXPECT_EQ(load["mem:in_3[0]"], 0) << with_sdc;
    EXPECT_TRUE(checked["out"]) << with_sdc;
    EXPECT_TRUE(checked["mem:in_3[0]"]) << with_sdc;  // still an endpoint
  }
}

// A pin of a memory that no constraint checks is sampled by the clock of the memory, whichever clock the constraints name
// first.
TEST(PhysicalRank, AMemoryPinIsSampledByTheClockOfTheMemory) {
  const auto library = lt::parse(fast::test::library_text(1.0));
  const lt::Library* pointers[] = {&library};
  const std::string names[] = {"typ"};
  const auto types = fast::Cell_types::build(pointers, names);
  fast::Netlist netlist(types);
  const auto a = netlist.pin(netlist.add_input_port("clk_a"), 0u), b = netlist.pin(netlist.add_input_port("clk_b"), 0u),
             data = netlist.pin(netlist.add_input_port("d"), 0u);
  const auto buffer = netlist.add_cell(types.find("BUF"));
  netlist.connect(b, netlist.pin(buffer, "A"));
  const std::map<std::string, uint32_t> clocks{
      {"first", a},
      {"second", b},
      {"buffered", netlist.pin(buffer, "Y")},
      {"no_clock", data},
      {"unknown", fast::no_index}
  };
  for (const auto& [name, clock] : clocks) {
    netlist.connect(data, netlist.pin(netlist.add_output_port(name, true, clock), 0u));
  }
  netlist.finalize();
  fast::Constraints constraints;
  for (const auto& [name, pin] : {
           std::pair{"a", a},
           std::pair{"b", b}
  }) {
    constraints.clocks.push_back({name, "", 1000, 0, 0});
    constraints.clocks.back().source_pins = {pin};
  }
  fast::complete_constraints(constraints, netlist, false, true, 1000, 12);
  std::map<std::string, std::string> sampled;
  for (const auto& output : constraints.outputs) {
    EXPECT_TRUE(output.check) << output.port;
    sampled[output.port] = output.clock;
  }
  EXPECT_EQ(sampled, (std::map<std::string, std::string>{
                         {   "first", "a"},
                         {  "second", "b"},
                         {"buffered", "b"},
                         {"no_clock", "a"},
                         { "unknown", "a"}
  }));
}

TEST(PhysicalRank, InputTransitionsAndPathGroupsSurviveFrozenCheckpoint) {
  Design design;
  auto config = options();
  const double unit = lt::parse(config.liberty_texts.front()).time_unit_ps;
  config.sdc_text
      += std::format("set_input_delay -rise {} -clock clk [get_ports d]\nset_input_delay -fall {} -clock clk [get_ports d]\n", 30.0 / unit, 100.0 / unit);
  fast::Physical_ranker ranker(config);
  ASSERT_TRUE(ranker.evaluate(design.graph, rc(5, 2000), {}).wns);
  const auto frozen = fast::Physical_ranker::from_frozen_checkpoint(ranker.whatif().frozen_checkpoint());
  for (const auto* timer : {&ranker, frozen.get()}) {
    const auto& n = *timer->bound()->netlist;
    const auto port = std::ranges::find(n.ports(), std::string{"d"}, &fast::Port::name);
    ASSERT_NE(port, n.ports().end());
    const auto d = n.pin(port->cell, 0u);
    EXPECT_FLOAT_EQ(timer->engine()->arrival(d, 0, 0), 30);
    EXPECT_FLOAT_EQ(timer->engine()->arrival(d, 0, 1), 100);
    const auto& constraints = timer->engine()->constraints();
    ASSERT_EQ(constraints.inputs.size(), 1u);
    std::vector<fast::Engine::Path_periods> paths;
    const auto periods = timer->engine()->needed_periods(&paths);
    ASSERT_FALSE(paths.empty());
    EXPECT_FLOAT_EQ(paths.front().ports, 100 + 12);
    EXPECT_GT(paths.front().registers, 0);
    EXPECT_EQ(periods.front(), std::max(paths.front().ports, paths.front().registers));
  }
}

TEST(PhysicalRank, MinimumOutputDelaySurvivesFrozenCheckpoint) {
  Design design;
  auto config = options();
  const double unit = lt::parse(config.liberty_texts.front()).time_unit_ps;
  config.sdc_text += std::format("set_propagated_clock [all_clocks]\nset_output_delay -min {} -clock clk [get_ports q]\n", -36.0 / unit);
  config.sdc_text += "set_timing_derate -clock -net_delay -early .88\nset_timing_derate -clock -cell_delay -late 1.12\n";
  fast::Physical_ranker ranker(config);
  const auto measured = ranker.evaluate(design.graph, rc(5, 2000), {});
  ASSERT_TRUE(measured.hold_wns);
  const auto frozen = fast::Physical_ranker::from_frozen_checkpoint(ranker.whatif().frozen_checkpoint());
  for (const fast::Physical_ranker* timer : {&ranker, frozen.get()}) {
    const auto& derates = timer->engine()->constraints().clock_derates;
    EXPECT_EQ(derates.cell, (std::array<float, 2>{1, 1.12f}));
    EXPECT_EQ(derates.net, (std::array<float, 2>{.88f, 1}));
    const auto& n = *timer->bound()->netlist;
    const auto port = std::ranges::find(n.ports(), std::string{"q"}, &fast::Port::name);
    ASSERT_NE(port, n.ports().end());
    const auto q = n.pin(port->cell, 0u);
    EXPECT_LT(timer->engine()->hold_slack(q), 0);
    EXPECT_FALSE(std::isfinite(timer->engine()->endpoint_setup_slack(q)));
  }
}

TEST(PhysicalRank, IncompleteMappingCannotPredictFrequencyAfterFreezing) {
  Design design;
  auto unknown = gu::create_typed_node(*design.graph, Ntype_op::Sub);
  unknown.set_subnode(design.library.create_io("Uncharacterized"));
  unknown.set_name("missing");
  fast::Physical_ranker ranker(options());
  ASSERT_TRUE(ranker.evaluate(design.graph, rc(5, 2000), {}).wns);
  ASSERT_FALSE(ranker.bound()->mapping_complete());
  EXPECT_FALSE(ranker.whatif().setup_analysis().full_cycle);
  auto frozen = fast::Physical_ranker::from_frozen_checkpoint(ranker.whatif().frozen_checkpoint());
  EXPECT_FALSE(frozen->whatif().setup_analysis().full_cycle);
  EXPECT_EQ(frozen->unsupported(), ranker.unsupported());
}

TEST(PhysicalRank, FixedSetupDelayCannotPredictClockFrequencyEvenWhenItEqualsThePeriod) {
  Design design;
  auto config = options();
  const double unit = lt::parse(config.liberty_texts.front()).time_unit_ps;
  config.sdc_text += std::format("set_max_delay {} -from [get_clocks clk] -to [get_clocks clk]\n", 1000.0 / unit);
  fast::Physical_ranker ranker(config);
  ASSERT_TRUE(ranker.evaluate(design.graph, rc(5, 2000), {}).wns);
  EXPECT_TRUE(ranker.unsupported().empty());
  EXPECT_FALSE(ranker.whatif().setup_analysis().full_cycle);
  auto frozen = fast::Physical_ranker::from_frozen_checkpoint(ranker.whatif().frozen_checkpoint());
  EXPECT_FALSE(frozen->whatif().setup_analysis().full_cycle);
  // The unconstrained input still launches against the period, even though
  // the register-to-register deadline happens to be numerically identical.
  for (const auto* timer : {&ranker, frozen.get()}) {
    auto constraints = timer->engine()->constraints();
    fast::set_setup_periods(constraints, {
                                             {"clk", 2000}
    });
    EXPECT_FLOAT_EQ(constraints.setup_relation_ps.at(constraints.clocks.front().group), 1000);
    EXPECT_FLOAT_EQ(constraints.setup_relation_ps.at(constraints.default_input_group), 2000);
  }
}

TEST(PhysicalRank, CrossingNetJournalMatchesFullTimingWithReconvergenceAndAClockException) {
  hhds::GraphLibrary lib;
  const auto ff = lib.create_io("FF"), inv = lib.create_io("INV"), xor2 = lib.create_io("XOR2");
  ff->add_input("CLK", 1);
  ff->add_input("D", 2);
  ff->add_output("Q", 3);
  inv->add_input("A", 1);
  inv->add_output("Y", 2);
  xor2->add_input("A", 1);
  xor2->add_input("B", 2);
  xor2->add_output("Y", 3);
  const auto top = lib.create_io("top");
  top->add_input("clkA", 1);
  top->add_input("clkB", 2);
  top->add_input("data", 3);
  const auto graph = top->create_graph();
  auto instance = [&](const auto& master, const char* name) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(master);
    n.set_name(name);
    return n;
  };
  auto launch = instance(ff, "launch"), local = instance(inv, "local"), outside = instance(inv, "outside");
  auto join = instance(xor2, "join"), capture = instance(ff, "capture"), other = instance(ff, "other");
  for (auto reg : {launch, capture}) {
    graph->get_input_pin("clkA").connect_sink(reg.create_sink_pin("CLK"));
  }
  graph->get_input_pin("clkB").connect_sink(other.create_sink_pin("CLK"));
  graph->get_input_pin("data").connect_sink(launch.create_sink_pin("D"));
  auto source = launch.create_driver_pin("Q");
  source.connect_sink(local.create_sink_pin("A"));
  source.connect_sink(outside.create_sink_pin("A"));
  local.create_driver_pin("Y").connect_sink(join.create_sink_pin("A"));
  outside.create_driver_pin("Y").connect_sink(join.create_sink_pin("B"));
  auto combined = join.create_driver_pin("Y");
  combined.connect_sink(capture.create_sink_pin("D"));
  combined.connect_sink(other.create_sink_pin("D"));

  auto constraints = options();
  constraints.sdc_text
      = "create_clock -name A -period 100 [get_ports clkA]\n"
        "create_clock -name B -period 80 [get_ports clkB]\n"
        "set_input_delay 0 -clock A [get_ports data]\n";
  auto baseline = std::make_shared<ph::Parasitics>();
  baseline->nets = {
      { "launch:Q", {{"launch:Q", 0}, {"local:A", 1}, {"outside:A", 1}}, {{0, 1, 100}, {0, 2, 100}}},
      {  "local:Y",                     {{"local:Y", 0}, {"join:A", 1}},              {{0, 1, 100}}},
      {"outside:Y",                   {{"outside:Y", 0}, {"join:B", 1}},              {{0, 1, 100}}},
      {   "join:Y",   {{"join:Y", 0}, {"capture:D", 1}, {"other:D", 1}}, {{0, 1, 100}, {0, 2, 100}}}
  };
  // Moving local changes an incident tree with an exterior branch, and the load seen at local:Y.
  auto moved = std::make_shared<ph::Parasitics>(*baseline);
  moved->nets[0].nodes[1].capacitance_ff = 16;
  moved->nets[0].nodes[2].capacitance_ff = 9;
  moved->nets[0].edges[1].resistance_ohm = 2500;
  moved->nets[1].nodes[1].capacitance_ff = 20;

  using Endpoints = std::map<std::string, std::pair<double, std::string>>;
  auto endpoints = [](livehd::timing::Whatif& timer) {
    Endpoints measured;
    EXPECT_TRUE(timer.visit_setup_paths(
        [&](const auto& pin, double slack, const auto& clock, const auto&) { EXPECT_TRUE(measured.emplace(pin, std::pair{slack, clock}).second); }));
    return measured;
  };
  for (bool except_crossing : {false, true}) {
    if (except_crossing) {
      constraints.sdc_text += "set_false_path -from [get_clocks A] -to [get_clocks B]\n";
    }
    fast::Physical_ranker incremental(constraints), full(constraints);
    ASSERT_TRUE(incremental.evaluate(graph, baseline, {}).wns.has_value());
    auto& trial = incremental.whatif();
    EXPECT_FALSE(trial.setup_analysis().full_cycle);
    EXPECT_EQ(trial.setup_analysis().periods_ps.size(), 2u);
    const auto start = endpoints(trial);
    ASSERT_TRUE(start.contains("capture:D"));
    ASSERT_EQ(start.contains("other:D"), !except_crossing);
    EXPECT_EQ(start.at("capture:D").second, "A");
    if (!except_crossing) {
      EXPECT_EQ(start.at("other:D").second, "B");
    }
    const auto mark = trial.mark();
    trial.set_net(moved->nets[0]);
    trial.set_net(moved->nets[1]);
    ASSERT_TRUE(full.evaluate(graph, moved, {}).wns.has_value());
    ASSERT_TRUE(incremental.unsupported().empty());
    ASSERT_TRUE(full.unsupported().empty());
    auto& reference = full.whatif();
    const auto after = endpoints(trial);
    EXPECT_LT(after.at("capture:D").first, start.at("capture:D").first);
    EXPECT_LT(trial.tns(), 0);
    EXPECT_EQ(after, endpoints(reference));
    EXPECT_DOUBLE_EQ(trial.wns(), reference.wns());
    EXPECT_DOUBLE_EQ(trial.tns(), reference.tns());
    EXPECT_EQ(trial.load("launch:Q"), reference.load("launch:Q"));
    EXPECT_EQ(trial.pin("outside:A").slew, reference.pin("outside:A").slew);
    const auto reference_hold = reference.pin("capture:D").hold_slack;
    ASSERT_TRUE(reference_hold);
    EXPECT_EQ(trial.pin("capture:D").hold_slack, reference_hold);
    trial.rollback(mark);
    EXPECT_EQ(endpoints(trial), start);
  }
}

TEST(PhysicalRank, SetupPathAndTotalFollowAnEditThatMakesTheOtherTransitionWorst) {
  // The gate rises from A alone and falls from B alone, so each transition of the endpoint has a path of its own.
  const auto arc = [](const char* from, const char* delay, const char* slew) {
    return std::format("timing() {{ related_pin : {}; timing_sense : positive_unate; {} {} }} ", from, fast::test::linear(delay, 10, 2, 1),
                       fast::test::linear(slew, 5, .2, 1));
  };
  auto config = options();
  auto& cells = config.liberty_texts.front();
  cells.insert(cells.rfind('}'),
               "cell(SPLIT) { area : 8; pin(A) { direction : input; capacitance : 2; } pin(B) { direction : input; capacitance : 2; } "
               "pin(Y) { direction : output; function : \"A*B\"; "
                   + arc("A", "cell_rise", "rise_transition") + arc("B", "cell_fall", "fall_transition") + "} }\n");
  hhds::GraphLibrary lib;
  const auto ff = lib.create_io("FF"), split = lib.create_io("SPLIT"), top = lib.create_io("top");
  ff->add_input("CLK", 1);
  ff->add_input("D", 2);
  ff->add_output("Q", 3);
  split->add_input("A", 1);
  split->add_input("B", 2);
  split->add_output("Y", 3);
  top->add_input("clk", 1);
  top->add_input("d", 2);
  const auto graph = top->create_graph();
  const auto instance = [&](const auto& master, const char* name) {
    auto n = gu::create_typed_node(*graph, Ntype_op::Sub);
    n.set_subnode(master);
    n.set_name(name);
    return n;
  };
  auto launch = instance(ff, "launch"), gate = instance(split, "gate"), capture = instance(ff, "capture");
  for (auto reg : {launch, capture}) {
    graph->get_input_pin("clk").connect_sink(reg.create_sink_pin("CLK"));
  }
  graph->get_input_pin("d").connect_sink(launch.create_sink_pin("D"));
  auto source = launch.create_driver_pin("Q");
  source.connect_sink(gate.create_sink_pin("A"));
  source.connect_sink(gate.create_sink_pin("B"));
  gate.create_driver_pin("Y").connect_sink(capture.create_sink_pin("D"));
  auto near = std::make_shared<ph::Parasitics>();
  near->nets = {
      {"launch:Q", {{"launch:Q", 0}, {"gate:A", 1}, {"gate:B", 1}}, {{0, 1, 100}, {0, 2, 100}}},
      {  "gate:Y",               {{"gate:Y", 0}, {"capture:D", 1}},              {{0, 1, 100}}}
  };
  auto far = std::make_shared<ph::Parasitics>(*near);
  far->nets[0].edges[0].resistance_ohm = 20000;

  fast::Physical_ranker incremental(config), full(config);
  ASSERT_TRUE(incremental.evaluate(graph, near, {}).wns.has_value());
  ASSERT_TRUE(incremental.unsupported().empty());
  auto& trial = incremental.whatif();
  using Path = std::vector<std::string>;
  const Path falling{"launch:CLK", "launch:Q", "gate:B", "gate:Y", "capture:D"}, rising{"launch:CLK", "launch:Q", "gate:A", "gate:Y", "capture:D"};
  constexpr double limit = 2000;  // above every slack
  EXPECT_EQ(trial.setup_path("capture:D"), falling);
  EXPECT_EQ(trial.livehd::timing::Whatif::setup_path("capture:D"), falling);  // the visitor's path, for a timer without its own query
  const auto start = trial.tns_below(limit);
  EXPECT_NEAR(start, trial.livehd::timing::Whatif::tns_below(limit), 1e-2);
  EXPECT_DOUBLE_EQ(trial.tns_below(0), trial.tns());

  const auto mark = trial.mark();
  trial.set_net(far->nets[0]);
  ASSERT_TRUE(full.evaluate(graph, far, {}).wns.has_value());
  EXPECT_EQ(trial.setup_path("capture:D"), rising);
  EXPECT_EQ(full.whatif().setup_path("capture:D"), rising);
  EXPECT_LT(trial.tns_below(limit), start);
  EXPECT_DOUBLE_EQ(trial.tns_below(limit), full.whatif().tns_below(limit));
  EXPECT_TRUE(trial.setup_path("missing:D").empty());
  trial.rollback(mark);
  EXPECT_EQ(trial.setup_path("capture:D"), falling);
  EXPECT_DOUBLE_EQ(trial.tns_below(limit), start);
}

TEST(PhysicalRank, RankingFromNumericTreesEqualsRankingFromParasitics) {
  const std::set<std::string> no_cuts;
  Design design;
  fast::Physical_ranker ranker(options());
  const auto from_rc = ranker.rank(design.graph, rc(5, 2000), no_cuts);

  auto topology = std::make_shared<fast::Tree_topology>();
  topology->net_pin_start = {0, 2, 4};
  topology->pin_label = {livehd::Pin_label("ua:Q"), livehd::Pin_label("inv:A"), livehd::Pin_label("inv:Y"), livehd::Pin_label("ub:D")};
  topology->driver_index = {0, 0};
  fast::Wire_trees trees;
  trees.topology = topology;
  trees.node_start = {0, 2, 4};
  trees.edge_start = {0, 1, 2};
  trees.node_cap_ff = {0, 5, 0, 0};
  trees.edges = {
      {0, 1, 2000},
      {0, 1,    0}
  };
  auto skeleton = std::make_shared<ph::Parasitics>();
  skeleton->nets.resize(2);
  skeleton->nets[0].driver = "ua:Q";
  skeleton->nets[1].driver = "inv:Y";
  fast::Physical_ranker numeric(options());
  const auto from_trees = numeric.rank_trees(design.graph, trees, skeleton, no_cuts);
  ASSERT_TRUE(from_trees.ranking());
  EXPECT_EQ(from_trees.ranking()->parasitics, skeleton);
  const auto& a = *from_rc.ranking();
  const auto& b = *from_trees.ranking();
  ASSERT_EQ(a.layout->labels, b.layout->labels);
  ASSERT_EQ(a.values.size(), b.values.size());
  for (size_t i = 0; i < a.values.size(); ++i) {
    EXPECT_EQ(a.values[i].slack, b.values[i].slack) << a.layout->labels[i];
    EXPECT_EQ(a.values[i].clock, b.values[i].clock);
  }
  EXPECT_EQ(a.layout->net_offsets, b.layout->net_offsets);
  EXPECT_EQ(a.layout->net_pins, b.layout->net_pins);
  EXPECT_EQ(numeric.statistics().remaps, 1u);
  (void)numeric.rank_trees(design.graph, trees, skeleton, no_cuts);
  EXPECT_EQ(numeric.statistics().remaps, 1u);  // the same topology is mapped once
  EXPECT_TRUE(trees.bytes() > 0);
}

TEST(PhysicalRank, CrosstalkWindowsMakeSetupAndHoldMorePessimisticAndOffIsExact) {
  Design design;
  fast::Physical_ranker ranker(options());
  const auto parasitics = rc(5, 0);
  const auto base = ranker.evaluate(design.graph, parasitics, {});
  ASSERT_TRUE(base.wns && base.hold_wns);
  // The flop's Q net and the inverter's output net run side by side (4 fF); a pair with an unknown driver is skipped.
  auto couplings = std::make_shared<std::vector<fast::Si_coupling>>();
  couplings->push_back({livehd::Pin_label("ua:Q"), livehd::Pin_label("inv:Y"), 4.f});
  couplings->push_back({livehd::Pin_label("ua:Q"), livehd::Pin_label("nosuch:Y"), 1.f});
  ranker.set_si(couplings, {3, 0.01f});
  const auto si = ranker.evaluate(design.graph, parasitics, {});
  ASSERT_TRUE(si.wns && si.hold_wns);
  const auto& s = ranker.si_statistics();
  EXPECT_EQ(s.pairs, 2u);
  EXPECT_EQ(s.resolved_pairs, 1u);
  EXPECT_EQ(s.nets_coupled, 2u);
  EXPECT_TRUE(s.first);
  EXPECT_GE(s.first_rounds, 1u);
  EXPECT_LE(s.first_rounds, 3u);
  // Round 0 is the extraction's 1x timing.
  EXPECT_NEAR(s.base_wns_ps, *base.wns, 1e-3);
  EXPECT_NEAR(s.base_hold_wns_ps, *base.hold_wns, 1e-3);
  EXPECT_NEAR(s.wns_ps, *si.wns, 1e-3);
  // The windows of the two nets overlap: setup sees more load (slower), hold less (faster): both slacks drop.
  EXPECT_LT(*si.wns, *base.wns);
  EXPECT_LE(*si.hold_wns, *base.hold_wns);
  EXPECT_GT(s.max_late_ff, 0.f);
  EXPECT_LE(s.max_late_ff, 4.f + 1e-4f);  // at most twice the coupling (1 + k, k <= 1)
  EXPECT_LE(s.max_early_ff, 4.f + 1e-4f);
  // A repeated evaluation starts from the converged factors: no further round and the same timing.
  const auto again = ranker.evaluate(design.graph, parasitics, {});
  EXPECT_NEAR(*again.wns, *si.wns, 1e-3);
  EXPECT_EQ(ranker.si_statistics().evaluations, 2u);
  // Off again: the timing of before, exactly.
  ranker.set_si(nullptr);
  const auto off = ranker.evaluate(design.graph, parasitics, {});
  EXPECT_EQ(*off.wns, *base.wns);
  EXPECT_EQ(*off.hold_wns, *base.hold_wns);
}
