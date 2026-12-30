// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tree_plan.hpp"

#include <format>
#include <memory>
#include <string>
#include <vector>

#include "attrs.hpp"
#include "cell.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "report.hpp"
#include "test_library.hpp"

namespace fast = livehd::timing::fast;
namespace gu = livehd::graph_util;

namespace {
constexpr uint32_t cap = 4;

// A module `leaf` with a wide net, once behind a register and once behind more gates, and a bus port with a wide net on one bit.
struct Design {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::GraphIO> inv = cell("INV", {"A"}, "Y"), buf = cell("BUF", {"A"}, "Y"), flop = cell("FF", {"CLK", "D"}, "Q");
  fast::Report_inputs inputs;

  Design() {
    auto leaf = library.create_io("leaf");
    leaf->add_input("clk", 1);
    leaf->add_input("a", 2);
    {
      const auto body = leaf->create_graph();
      const auto driver = add(*body, buf, "driver");
      body->get_input_pin("a").connect_sink(driver.create_sink_pin("A"));
      fan(*body, driver.create_driver_pin("Y"), "g", 18, 3);
    }
    auto top = library.create_io("top");
    top->add_input("clk", 1);
    top->add_input("data", 2);
    top->set_bits("data", 2);
    top->add_input("start", 3);
    const auto body = top->create_graph();
    const auto occurrence = [&](const std::string& name, unsigned gates) {
      const auto launch = add(*body, flop, "launch_" + name);
      body->get_input_pin("clk").connect_sink(launch.create_sink_pin("CLK"));
      body->get_input_pin("start").connect_sink(launch.create_sink_pin("D"));
      const auto at = add(*body, leaf, name);
      body->get_input_pin("clk").connect_sink(at.create_sink_pin("clk"));
      chain(*body, launch.create_driver_pin("Q"), name + "_in", gates).connect_sink(at.create_sink_pin("a"));
    };
    occurrence("early", 0);
    occurrence("late", 8);
    const auto bit = gu::create_get_mask(*body, body->get_input_pin("data"), 1).create_driver_pin(0);
    fan(*body, bit, "d", 15, 5);

    inputs.liberty_text = fast::test::library_text(1);
    inputs.sdc_text = "create_clock -period 300 [get_ports clk]\nset_input_delay 0 -clock clk [get_ports {data start}]\n";
    inputs.virtual_input_buffer = "BUF";
    inputs.virtual_input_fanout = cap;
    inputs.virtual_order = fast::Tree_order::shield;
    inputs.virtual_data_limits = [](const fast::Bound_graph& bound, const fast::Fanout_binding&) {
      const auto& netlist = *bound.netlist;
      fast::Report_inputs::Data_limits limits;
      limits.caps.assign(netlist.nets(), cap);
      for (uint32_t net = 0; net < netlist.nets(); ++net) {
        for (const auto sink : netlist.sinks_of(net)) {
          if (netlist.pin_type(sink).name == "CLK") {
            limits.caps[net] = 0;
          }
        }
      }
      return limits;
    };
  }
  hhds::Graph& top() { return *library.find_io("top")->get_graph(); }

private:
  std::shared_ptr<hhds::GraphIO> cell(const char* name, std::vector<std::string> pins, const char* output) {
    auto io = library.create_io(name);
    hhds::Port_id port = 1;
    for (const auto& pin : pins) {
      io->add_input(pin, port);
      io->set_bits(pin, 1);
      ++port;
    }
    io->add_output(output, port);
    io->set_bits(output, 1);
    return io;
  }
  static hhds::Node_class add(hhds::Graph& body, const std::shared_ptr<hhds::GraphIO>& io, const std::string& name) {
    auto node = gu::create_typed_node(body, Ntype_op::Sub);
    node.set_subnode(io);
    node.set_name(name);
    return node;
  }
  hhds::Pin_class chain(hhds::Graph& body, hhds::Pin_class from, const std::string& name, unsigned gates) const {
    for (unsigned i = 0; i < gates; ++i) {
      const auto next = add(body, buf, std::format("{}_{}", name, i));
      from.connect_sink(next.create_sink_pin("A"));
      from = next.create_driver_pin("Y");
    }
    return from;
  }
  // `loads` gates, each in front of a register, the first one behind `more` gates.
  void fan(hhds::Graph& body, const hhds::Pin_class& driver, const std::string& name, unsigned loads, unsigned more) const {
    for (unsigned i = 0; i < loads; ++i) {
      const auto id = std::format("{}{}", name, i);
      const auto load = add(body, inv, id), end = add(body, flop, id + "_q");
      driver.connect_sink(load.create_sink_pin("A"));
      chain(body, load.create_driver_pin("Y"), id, i ? 0 : more).connect_sink(end.create_sink_pin("D"));
      body.get_input_pin("clk").connect_sink(end.create_sink_pin("CLK"));
    }
  }
};

// The trees and the slacks of a session, for the nets of one driver or for all.
struct Session {
  fast::Fanout_binding binding;
  fast::Synth_timing timing;
  Session(hhds::Graph& top, const fast::Report_inputs& inputs) : timing(top, inputs, &binding) {}
  std::vector<float> slacks() {
    std::vector<float> result;
    for (uint32_t pin = 0; pin < timing.bound().netlist->pins(); ++pin) {
      result.push_back(timing.engine().slack(pin));
    }
    return result;
  }
  uint32_t net(std::string_view cell, std::string_view pin = "Y") {
    const auto& bound = timing.bound();
    const auto& netlist = *bound.netlist;
    for (uint32_t c = 0; c < netlist.cells(); ++c) {
      if (bound.cell_node[c].is_valid() && bound.name(c) == cell) {
        return netlist.net_of(netlist.pin(c, pin));
      }
    }
    for (const auto& port : netlist.ports()) {
      if (port.name == cell) {
        return netlist.net_of(netlist.pin(port.cell, 0u));
      }
    }
    return fast::no_index;
  }
  fast::Tree_choice choice(std::string_view cell) { return timing.engine().tree_choice(net(cell)); }
  size_t kept(std::string_view cell) {
    size_t count = 0;
    for (const auto sink : timing.bound().netlist->sinks_of(net(cell))) {
      count += timing.engine().chosen_root_sink(sink);
    }
    return count;
  }
};
}  // namespace

// A netlist without a plan gets its trees from its slacks. With one, every timing has the trees of the plan: of this library, of a copy,
// and of a copy that was there before.
TEST(TreePlan, ANetlistKeepsItsTrees) {
  Design d;
  hhds::GraphLibrary earlier, later;
  ASSERT_TRUE(livehd::copy_with_callees(earlier, d.library, "top"));
  Session fresh(d.top(), d.inputs);
  ASSERT_TRUE(fresh.timing.plans_trees());
  EXPECT_FALSE(fresh.timing.tree_plan());
  EXPECT_GT(fresh.kept("late.driver") + fresh.kept("data[1]"), 0u);
  fresh.timing.keep_trees();
  fresh.timing.store_trees(d.top(), fresh.binding);

  Session again(d.top(), d.inputs);
  ASSERT_TRUE(again.timing.tree_plan());
  EXPECT_EQ(again.choice("data[1]"), fresh.choice("data[1]"));
  EXPECT_EQ(again.kept("data[1]"), fresh.kept("data[1]"));
  const auto slacks = again.slacks();
  ASSERT_TRUE(livehd::copy_with_callees(later, d.library, "top"));
  Session copy(*later.find_io("top")->get_graph(), d.inputs);
  EXPECT_EQ(copy.slacks(), slacks);
  fast::copy_tree_plan(d.library, earlier, "top");
  Session named(*earlier.find_io("top")->get_graph(), d.inputs);
  EXPECT_EQ(named.slacks(), slacks);

  // Other slacks do not change them.
  d.inputs.sdc_text = "create_clock -period 3000 [get_ports clk]\nset_input_delay 0 -clock clk [get_ports {data start}]\n";
  Session relaxed(d.top(), d.inputs);
  EXPECT_EQ(relaxed.choice("late.driver"), again.choice("late.driver"));
  EXPECT_EQ(relaxed.kept("late.driver"), again.kept("late.driver"));
  EXPECT_EQ(relaxed.timing.engine().virtual_buffer_count(), again.timing.engine().virtual_buffer_count());
  fast::clear_tree_plan(d.library);
  Session planned(d.top(), d.inputs);
  EXPECT_FALSE(planned.timing.tree_plan());
  EXPECT_FALSE(d.top().get_input_node().attr(livehd::attrs::trees_planned).has());
  EXPECT_NE(planned.slacks(), relaxed.slacks());
}

// Both occurrences of a module have the cells of the one that is late.
TEST(TreePlan, TheLateOccurrenceDecides) {
  Design d;
  Session fresh(d.top(), d.inputs);
  const auto late = fresh.choice("late.driver"), early = fresh.choice("early.driver");
  ASSERT_LT(fresh.timing.engine().slack(fresh.timing.bound().netlist->driver_of(fresh.net("late.driver"))),
            fresh.timing.engine().slack(fresh.timing.bound().netlist->driver_of(fresh.net("early.driver"))));
  ASSERT_TRUE(late != early || fresh.kept("late.driver") != fresh.kept("early.driver"));
  fresh.timing.keep_trees();
  fresh.timing.store_trees(d.top(), fresh.binding);
  Session again(d.top(), d.inputs);
  for (const auto* name : {"late.driver", "early.driver"}) {
    EXPECT_EQ(again.choice(name), late) << name;
    EXPECT_EQ(again.kept(name), fresh.kept("late.driver")) << name;
  }
}

// An order that does not make the design faster is taken back, trees and slacks.
TEST(TreePlan, OnlyABetterOrderStays) {
  Design d;
  Session session(d.top(), d.inputs);
  EXPECT_FALSE(session.timing.improve_trees());  // nothing to go on with
  fast::Tree_plan none{std::vector<fast::Tree_choice>(session.timing.bound().netlist->nets()), std::vector<uint8_t>(session.timing.bound().netlist->pins())};
  session.timing.use_trees(none);
  session.timing.evaluate();
  const auto wns = session.timing.engine().wns();
  EXPECT_TRUE(session.timing.improve_trees());
  EXPECT_GT(session.timing.engine().wns(), wns);
  while (session.timing.improve_trees()) {
  }
  const auto slacks = session.slacks();
  const auto choice = session.choice("late.driver");
  EXPECT_FALSE(session.timing.improve_trees());
  EXPECT_EQ(session.slacks(), slacks);
  EXPECT_EQ(session.choice("late.driver"), choice);
}
