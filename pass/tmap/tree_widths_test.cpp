// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tree_widths.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <string>
#include <vector>

#include "cell.hpp"
#include "design_fanout.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/timing/bind_graph.hpp"
#include "pass/timing/engine.hpp"
#include "stage_times.hpp"
#include "test_library.hpp"

namespace {
using namespace livehd;
namespace gu = livehd::graph_util;
namespace fast = timing::fast;

std::string library_text() {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("BUFx4", 8, 4, {"A"}, {20}, 1, "A"));
  return text;
}

// d -> an inverter -> `readers` inverters, each with an output of its own. `port`: the net has an output too. `others`: cells that
// only take room.
struct Design {
  hhds::GraphLibrary library;
  tmap::Match_library cells = tmap::test::timed_library_of(library_text());
  fast::Report_inputs inputs;
  std::shared_ptr<hhds::Graph> top;

  explicit Design(int readers, double res_ohm_um, double period = 1, bool port = false, int others = 0) {
    inputs.liberty_text = library_text();
    inputs.sdc_text
        = std::format("create_clock -name v -period {}\nset_input_delay 0 -clock v [all_inputs]\nset_output_delay 0 -clock v [all_outputs]\n", period);
    inputs.time_unit_ps = 1;
    inputs.wire.cap_ff_um = .1;
    inputs.wire.res_ohm_um = res_ohm_um;
    inputs.wire.reference_area_um2 = inputs.wire.reference_liberty_area = 1;
    auto io = library.create_io("top");
    io->add_input("d", 1);
    io->add_output("p", 2);
    io->add_input("e", 3);
    for (int i = 0; i < readers; ++i) {
      io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 4));
    }
    top = io->create_graph();
    const auto net = inverter("driver", top->get_input_pin("d"));
    for (int i = 0; i < readers; ++i) {
      inverter(std::format("r{}", i), net).connect_sink(top->get_output_pin(std::format("y{}", i)));
    }
    if (port) {
      net.connect_sink(top->get_output_pin("p"));
    }
    for (int i = 0; i < others; ++i) {
      inverter(std::format("o{}", i), top->get_input_pin("e"));
    }
  }
  hhds::Pin_class inverter(const std::string& name, const hhds::Pin_class& from) {
    const auto decl = synth::declare_cell(library, cells.cells().type(gate("INVx1")));
    auto node = gu::create_typed_node(*top, Ntype_op::Sub);
    node.set_subnode(decl.io);
    node.attr(hhds::attrs::name).set(name);
    from.connect_sink(node.create_sink_pin("A"));
    auto out = node.create_driver_pin("Y");
    gu::set_ubits(out, 1);
    return out;
  }
  [[nodiscard]] uint32_t gate(std::string_view name) const {
    for (uint32_t id = 0; id < cells.size(); ++id) {
      if (cells.gate(id).name == name) {
        return id;
      }
    }
    throw std::runtime_error("no such cell");
  }
};

struct Timed {
  fast::Fanout_binding binding;
  fast::Synth_timing session;
  const fast::Netlist& netlist;
  explicit Timed(Design& d) : session(*d.top, d.inputs, &binding), netlist(*session.bound().netlist) {}
  [[nodiscard]] uint32_t output(std::string_view cell) const {
    for (uint32_t c = 0; c < netlist.cells(); ++c) {
      if (!session.bound().cell_node[c].is_invalid() && session.bound().name(c) == cell) {
        return netlist.pin(c, "Y");
      }
    }
    throw std::runtime_error("no such cell");
  }
  [[nodiscard]] size_t widest() const {
    size_t most = 0;
    for (uint32_t net = 0; net < netlist.nets(); ++net) {
      most = std::max(most, netlist.sinks_of(net).size());
    }
    return most;
  }
};

tmap::Tree_width width(Design& d, float window = .2F, bool limits_only = false) {
  Timed timed(d);
  const auto widths = tmap::tree_widths(timed.session, timed.binding, d.cells, d.inputs.wire, window, limits_only);
  return widths.empty() ? tmap::Tree_width{} : widths.at(timed.netlist.net_of(timed.output("driver")));
}

TEST(StageTimes, ANetWithAnotherLoadTimesLikeTheOneThatHasIt) {
  Design wide(40, 100), narrow(6, 100);
  Timed many(wide), few(narrow);
  const auto from = many.output("driver"), to = few.output("driver");
  const auto load = few.session.engine().net_load_ff(few.netlist.net_of(to), 0);
  const tmap::Net_driver driver(many.session.engine(), many.netlist, from);
  const auto edges = driver.with(load), now = driver.with(many.session.engine().net_load_ff(many.netlist.net_of(from), 0));
  for (unsigned t = 0; t < 2; ++t) {
    EXPECT_NEAR(edges.at[t], few.session.engine().arrival(to, 0, t), 1e-3);
    EXPECT_NEAR(edges.slew[t], few.session.engine().slew(to, 0, t), 1e-3);
    EXPECT_NEAR(now.at[t], many.session.engine().arrival(from, 0, t), 1e-3);
  }
  EXPECT_NEAR(driver.drive(10), 4, 1e-3);

  // An input port has no cell in front of it.
  const auto port = many.netlist.driver_of(many.netlist.net_of(many.netlist.pin(many.netlist.cell_of(from), "A")));
  EXPECT_EQ(tmap::Net_driver(many.session.engine(), many.netlist, port).max_load(), std::numeric_limits<float>::infinity());
}

TEST(StageTimes, ABufferAndAWire) {
  Design d(4, 100);
  Timed timed(d);
  const auto strengths = tmap::buffer_strengths(timed.netlist.types(), d.cells);
  ASSERT_EQ(strengths.size(), 2u);
  EXPECT_EQ(d.cells.gate(strengths[0].gate).name, "BUFx1");
  EXPECT_EQ(d.cells.gate(strengths[1].gate).name, "BUFx4");
  EXPECT_FLOAT_EQ(strengths[1].cap, 4);
  EXPECT_FLOAT_EQ(strengths[1].area, 8);
  const tmap::Stage_times times(timed.netlist.types());
  const tmap::Edges start{
      {7, 9},
      {5, 5}
  };
  const auto out = times.through(strengths[1], start, 30);
  EXPECT_NEAR(out.at[0], 7 + 20 + 30, 1e-3);
  EXPECT_NEAR(out.at[1], 9 + 20 + 30, 1e-3);
  EXPECT_NEAR(out.latest(), out.at[1], 1e-6);
  const auto far = times.along(out, 50);
  EXPECT_GT(far.at[0], out.at[0]);
  EXPECT_GT(far.slowest(), out.slowest());
  const auto same = times.along(out, 0);
  EXPECT_FLOAT_EQ(same.at[0], out.at[0]);
  EXPECT_FLOAT_EQ(same.slowest(), out.slowest());
}

// With room around the readers the wire of a stage grows with their number.
TEST(TreeWidths, FollowTheResistanceOfTheWires) {
  std::vector<uint32_t> widths;
  for (const double res : {1., 1000., 20000.}) {
    Design d(40, res, 1, false, 2000);
    const auto got = width(d);
    ASSERT_GE(got.loads, 2u) << res;
    EXPECT_TRUE(d.cells.cells().is_identity(got.cell));
    widths.push_back(got.loads);
  }
  EXPECT_TRUE(std::ranges::is_sorted(widths, std::greater{}));
  EXPECT_LT(widths.back(), widths.front());
}

TEST(TreeWidths, MakeTheTreeFaster) {
  const auto wns = [](Design& d) { return Timed(d).session.engine().wns(); };
  const auto build = [](Design& d, uint32_t cap, float window) {
    return tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, cap, {.color_edges = true, .wire_window = window});
  };
  Design wide(40, 1000), narrow(40, 1000), capped(40, 1000);
  EXPECT_EQ(build(wide, 48, 0).buffers, 0u);
  build(capped, 20, 0);
  const auto loads = width(narrow).loads;
  const auto stats = build(narrow, 48, .2F);
  EXPECT_GT(stats.buffers, 0u);
  EXPECT_LE(Timed(narrow).widest(), loads);
  EXPECT_GT(wns(narrow), wns(wide));
  EXPECT_GT(wns(narrow), wns(capped));
  // The next time there is little left to gain.
  const auto before = wns(narrow);
  EXPECT_LE(build(narrow, 48, .2F).buffers, 1u);
  EXPECT_GE(wns(narrow), before);
  EXPECT_EQ(build(narrow, 48, .2F).buffers, 0u);
}

TEST(TreeWidths, ANetWithTimeToSpareNeedsOneOnlyForALimit) {
  Design slow(40, 1000, 100000);
  EXPECT_EQ(width(slow).loads, 0u);
  Design limited(40, 1000, 100000);
  // No edge at an inverter may take that long.
  auto& text = limited.inputs.liberty_text;
  text.insert(text.find("capacitance", text.find("cell(INVx1)")), "max_transition : 100; ");
  const auto got = width(limited);
  EXPECT_GE(got.loads, 2u);
  Design urgent(40, 1000);
  EXPECT_GT(got.loads, width(urgent).loads);
}

// A design that gets a placement: only a net that the library does not allow as it is cannot wait for the places of its readers.
TEST(TreeWidths, BeforeAPlacementOnlyALimitAsksForATree) {
  Design urgent(40, 1000), limited(40, 1000);
  auto& text = limited.inputs.liberty_text;
  text.insert(text.find("capacitance", text.find("cell(INVx1)")), "max_transition : 100; ");
  EXPECT_GE(width(urgent).loads, 2u);
  EXPECT_EQ(width(urgent, .2F, true).loads, 0u);
  EXPECT_GE(width(limited, .2F, true).loads, 2u);
  EXPECT_EQ(width(limited, .2F, true).loads, width(limited).loads);
  const auto buffers = [](Design& d) {
    return tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 48, {.color_edges = true, .wire_window = .2F, .wire_limits_only = true}).buffers;
  };
  EXPECT_EQ(buffers(urgent), 0u);
  EXPECT_GT(buffers(limited), 0u);
}

TEST(TreeWidths, RespectBufferAndDesignFanoutLimits) {
  for (const bool library_limit : {true, false}) {
    Design d(40, 1000);
    if (library_limit) {
      auto& text = d.inputs.liberty_text;
      for (const auto* name : {"BUFx1", "BUFx4"}) {
        text.insert(text.find("function", text.find(std::format("cell({})", name))), "max_fanout : 3; ");
      }
      d.cells = tmap::test::timed_library_of(text);
    } else {
      d.inputs.sdc_text += "set_max_fanout 3 [current_design]\n";
    }
    const auto plan = width(d);
    ASSERT_GE(plan.loads, 2u);
    EXPECT_LE(plan.loads, 3u);
    tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 48, {.color_edges = true, .wire_window = .2F});
    EXPECT_LE(Timed(d).widest(), 3u);
  }
}

TEST(TreeWidths, LeaveAlone) {
  Design few(3, 3000), port(40, 1000, 1, true), ideal(40, 0);
  EXPECT_EQ(width(few).loads, 0u);
  EXPECT_EQ(width(port).loads, 0u);  // its wire to the port is what counts there
  EXPECT_EQ(width(ideal).loads, 0u);
  Design placed(40, 1000);
  Timed timed(placed);
  auto wire = placed.inputs.wire;
  wire.places = std::make_shared<const physical::Places>();
  EXPECT_TRUE(tmap::tree_widths(timed.session, timed.binding, placed.cells, wire, .2F).empty());
}
}  // namespace
