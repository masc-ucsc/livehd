// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_trial_timer.hpp"

#include <algorithm>
#include <format>
#include <sstream>

#include "gtest/gtest.h"
#include "inou/lefdef/mapped_graph.hpp"
#include "pass/timing/test_library.hpp"

namespace livehd::placement {
namespace {
// Six registers in a row with an inverter between them, on two leaves of a clock tree.
class ClockTrialTimer : public ::testing::Test {
protected:
  physical::Technology tech;
  physical::Floorplan fp;
  std::map<std::string, Wire_rc> branches;
  Net_wire_rc wires{
      .signal = {20, .2, 30, .3, "signal"},
      .clock = {5, .3, 8, .4, "clock"},
      .clock_by_rule = {{"wide", {2, .5, 3, .6, "wide"}}},
  };
  Clock_rc_estimator estimate;
  size_t estimates = 0;
  std::unique_ptr<Clock_trial_timer> timer;

  void SetUp() override {
    const auto master = [&](const char* name, std::vector<const char*> pins) {  // the last one is the output
      auto& m = tech.macros[name];
      m.width = m.height = 1;
      for (size_t i = 0; i < pins.size(); ++i) {
        auto& pin = m.pins[pins[i]];
        pin.direction = i + 1 < pins.size() ? "INPUT" : "OUTPUT";
        const double at = .1 + .2 * double(i);
        pin.shapes.push_back({
            "M1", physical::Rect{at, at, at + .1, at + .1}
        });
      }
    };
    for (const auto* name : {"INV", "INV2", "BUF"}) {
      master(name, {"A", "Y"});
    }
    master("FF", {"CLK", "D", "Q"});
    fp.design = "top";
    port("clk", "INPUT", 0);
    port("d", "INPUT", 20);
    port("q", "OUTPUT", 200);
    cell("root", "BUF", 60, 10);
    cell("leaf0", "BUF", 30, 20);
    cell("leaf1", "BUF", 90, 20);
    net("clk", "PIN:clk root:A", "CLOCK");
    net("trunk", "root:Y leaf0:A leaf1:A", "CLOCK");
    net("branch0", "leaf0:Y r0:CLK r1:CLK r2:CLK", "CLOCK");
    net("branch1", "leaf1:Y r3:CLK r4:CLK r5:CLK", "CLOCK");
    std::string data = "PIN:d";
    for (int i = 0; i < 6; ++i) {
      cell(std::format("r{}", i), "FF", 20 * i, 40);
      cell(std::format("i{}", i), "INV", 20 * i + 10, 50 + 5 * i);
      net(std::format("d{}", i), std::format("{} r{}:D", data, i));
      net(std::format("q{}", i), std::format("r{0}:Q i{0}:A", i));
      data = std::format("i{}:Y", i);
    }
    net("q", "PIN:q " + data);
  }
  void port(const std::string& name, const std::string& direction, int64_t y) {
    physical::Terminal t;
    t.name = t.net = name;
    t.direction = direction;
    t.y = y * fp.dbu;
    t.status = physical::Status::FIXED;
    fp.terminals.push_back(t);
  }
  void cell(const std::string& name, const char* master, int64_t x, int64_t y) {
    physical::Component c{name, master, {}};
    c.place.x = x * fp.dbu;
    c.place.y = y * fp.dbu;
    c.place.status = physical::Status::PLACED;
    fp.components.push_back(c);
  }
  static physical::Connection pin(const std::string& label) {
    const auto colon = label.find(':');
    return {label.substr(0, colon), label.substr(colon + 1)};
  }
  void net(const std::string& name, const std::string& pins, const char* use = "SIGNAL") {
    physical::Net added{name, {}, {}, use};
    std::istringstream labels(pins);
    for (std::string label; labels >> label;) {
      added.connections.push_back(pin(label));
    }
    fp.nets.push_back(std::move(added));
  }
  physical::Net& net(const Name& name) { return *std::ranges::find(fp.nets, name, &physical::Net::name); }
  physical::Component& cell(const Name& name) { return *std::ranges::find(fp.components, name, &physical::Component::name); }

  // All wire beside the clock adds to the load of each net there.
  void couple() {
    estimate = [this](const physical::Floorplan& layout, const std::map<std::string, Wire_rc>& models) {
      auto rc = estimate_floorplan_rc(layout, tech, wires, models);
      double length_um = 0;
      std::vector<physical::Rc_net*> coupled;
      for (size_t n = 0; n < rc.nets.size(); ++n) {
        if (layout.nets[n].use != "CLOCK") {
          coupled.push_back(&rc.nets[n]);
          length_um += rc.nets[n].wire_length_um;
        }
      }
      for (auto* one : coupled) {
        one->nodes.front().capacitance_ff += .01 * length_um;
      }
      ++estimates;
      return Clock_rc_estimate{std::move(rc), coupled.size() / 2};
    };
  }

  std::unique_ptr<timing::fast::Physical_ranker> ranker() const {
    timing::fast::Physical_ranker::Options options;
    options.liberty_texts = {timing::fast::test::library_text(1), timing::fast::test::library_text(1.4)};
    options.sdc_text
        = "create_clock -name clk -period 100 [get_ports clk]\nset_input_delay -clock clk 5 [get_ports d]\nset_output_delay -clock clk 5 [get_ports q]\n"
          "set_timing_derate -clock -early 0.9\nset_timing_derate -clock -late 1.1\n";
    return std::make_unique<timing::fast::Physical_ranker>(std::move(options));
  }
  // What the timing says about each pin, in the order of the pins, and the worst path to each endpoint.
  template <class Label>
  static std::vector<std::pair<std::string, std::vector<float>>> timing(const timing::fast::Engine& engine, const timing::fast::Netlist& cells,
                                                                        const Label& label) {
    std::vector<std::pair<std::string, std::vector<float>>> result;
    for (uint32_t pin = 0; pin < cells.pins(); ++pin) {
      auto& [name, values] = result.emplace_back(label(pin), std::vector{engine.slack(pin), engine.hold_slack(pin)});
      for (size_t k = 0; k < engine.corners(); ++k) {
        for (unsigned t = 0; t < 2; ++t) {
          values.insert(values.end(), {engine.arrival(pin, k, t), engine.slew(pin, k, t)});
          if (engine.propagated_clock_sink(pin)) {
            values.insert(values.end(), {engine.clock_edge(pin, k, t, true).arrival, engine.clock_edge(pin, k, t, false).arrival});
          }
        }
      }
    }
    for (const auto end : engine.endpoint_pins()) {
      for (const auto& point : engine.worst_path(end)) {
        result.emplace_back("path to " + label(end), std::vector{float(point.pin), point.arrival_ps});
      }
    }
    return result;
  }
  // Time the layout with the timer of the search, and from nothing. The nets that kept their wires.
  size_t time() {
    if (!timer) {
      timer = std::make_unique<Clock_trial_timer>(ranker(), tech, wires, estimate, true);
    }
    const auto kept = timer->evaluate(fp, branches);
    const auto fresh = ranker();
    fresh->propagate_clocks();
    hhds::GraphLibrary library;
    const auto graph = physical::mapped_graph(library, fp, tech, nullptr, true);
    auto whole = estimate ? estimate(fp, branches) : Clock_rc_estimate{estimate_floorplan_rc(fp, tech, wires, branches)};
    (void)fresh->evaluate(graph, std::make_shared<physical::Parasitics>(std::move(whole.rc)), {});
    EXPECT_EQ(timer->fallbacks(), whole.fallbacks);
    const auto& bound = *fresh->bound();
    EXPECT_EQ(timing(timer->engine(), timer->netlist(), [&](uint32_t pin) { return timer->label(pin).str(); }),
              timing(*fresh->engine(), *bound.netlist, [&](uint32_t pin) {
                const auto of = bound.netlist->cell_of(pin);
                for (const auto& port : bound.netlist->ports()) {
                  if (port.cell == of) {
                    return port.name;
                  }
                }
                return std::format("{}:{}", bound.name(of), bound.netlist->pin_type(pin).name);
              }));
    return kept;
  }
};

TEST_F(ClockTrialTimer, OnlyTheNetsThatChangedGetNewWires) {
  const auto nets = fp.nets.size();
  EXPECT_EQ(time(), 0u);
  EXPECT_EQ(time(), nets);
  const auto first = fp;
  // A data cell makes room, one is resized, and one turns.
  cell("i0").place.x += 7 * fp.dbu;
  EXPECT_EQ(time(), nets - 2);
  cell("i1").macro = "INV2";
  EXPECT_EQ(time(), nets - 2);
  cell("i2").place.orientation = physical::Orientation::FN;
  EXPECT_EQ(time(), nets - 2);
  // A port moves with its net.
  fp.terminals.front().y += 30 * fp.dbu;
  EXPECT_EQ(time(), nets - 1);
  // Among the same pins the driver keeps its place, and the order of the others decides the tree.
  std::swap(net("trunk").connections[1], net("trunk").connections[2]);
  EXPECT_EQ(time(), nets - 1);
  // Back at the start all of these have changed again.
  fp = first;
  EXPECT_EQ(time(), nets - 8);
}

TEST_F(ClockTrialTimer, BuffersComeAndGo) {
  const auto nets = fp.nets.size();
  time();
  const auto first = fp;
  // Padding: one more buffer in front of a leaf.
  cell("pad", "BUF", 80, 15);
  std::ranges::replace(net("trunk").connections, pin("leaf1:A"), pin("pad:A"));
  net("padded", "pad:Y leaf1:A", "CLOCK");
  EXPECT_EQ(time(), nets - 1);
  const auto padded = fp;
  // A leaf is divided: two of its registers get one of their own.
  cell("leaf2", "BUF", 100, 25);
  net("trunk").connections.push_back(pin("leaf2:A"));
  net("branch1").connections.resize(2);
  net("branch2", "leaf2:Y r4:CLK r5:CLK", "CLOCK");
  EXPECT_EQ(time(), nets - 1);
  // The same buffers and nets by name, and other pins on them.
  std::swap(net("branch1").connections[1], net("branch2").connections[1]);
  EXPECT_EQ(time(), nets);
  // Refused: the tree of before returns, and so do its wires as far as nothing replaced them.
  fp = padded;
  EXPECT_EQ(time(), nets - 1);
  fp = first;
  EXPECT_EQ(time(), nets - 1);
}

TEST_F(ClockTrialTimer, ANetWithAnotherWireModelGetsANewWire) {
  const auto nets = fp.nets.size();
  time();
  branches.emplace("leaf0:Y", Wire_rc{1, .1, 1, .1, "leaf"});
  EXPECT_EQ(time(), nets - 1);
  EXPECT_EQ(time(), nets);  // an equal model in the next layout is the same one
  branches.at("leaf0:Y").vertical_r = 2;
  EXPECT_EQ(time(), nets - 1);
  fp.snapshot_ndr.net_rules.emplace("trunk", "wide");
  EXPECT_EQ(time(), nets - 1);
  branches.clear();
  EXPECT_EQ(time(), nets - 1);
}

TEST_F(ClockTrialTimer, ATwinStartsWithTheSameWiresAndGoesItsOwnWay) {
  const auto nets = fp.nets.size();
  couple();
  time();
  cell("root").place.x += 7 * fp.dbu;
  fp.terminals.front().y += 30 * fp.dbu;
  branches.emplace("leaf0:Y", Wire_rc{1, .1, 1, .1, "leaf"});
  EXPECT_EQ(time(), nets - 3);
  auto first = std::move(timer);
  timer = first->twin();
  EXPECT_EQ(timer->fallbacks(), first->fallbacks());
  EXPECT_EQ(time(), nets);
  // The twin pads a leaf and gives it another wire model.
  cell("pad", "BUF", 80, 15);
  std::ranges::replace(net("trunk").connections, pin("leaf1:A"), pin("pad:A"));
  net("padded", "pad:Y leaf1:A", "CLOCK");
  branches.emplace("leaf1:Y", Wire_rc{2, .1, 1, .1, "leaf"});
  EXPECT_EQ(time(), nets - 2);
  EXPECT_EQ(time(), nets + 1);
  timer = std::move(first);
  EXPECT_EQ(time(), nets - 2);
}

TEST_F(ClockTrialTimer, JoinedSignalTreesKeepJunctionsAndWorkerPinOrder) {
  estimate = [this](const physical::Floorplan& layout, const std::map<std::string, Wire_rc>& models) {
    auto rc = estimate_floorplan_rc(layout, tech, wires, models);
    for (size_t n = 0; n < rc.nets.size(); ++n) {
      const auto name = layout.nets[n].name;
      if (name != "d1" && name != "d2") {
        continue;
      }
      // The first worker can be either the driver or a receiver. The
      // shared contact is an internal RC node, never a timing pin.
      auto& net = rc.nets[n];
      auto a = net.nodes.at(0), b = net.nodes.at(1);
      if (name == "d2") {
        std::swap(a, b);
      }
      net.nodes = {
          a, {{}, 1.0},
           b
      };
      net.edges = {
          {0, 1, 200},
          {1, 2, 500}
      };
    }
    ++estimates;
    return Clock_rc_estimate{std::move(rc)};
  };
  EXPECT_EQ(time(), 0u);
  EXPECT_EQ(time(), fp.nets.size());
  EXPECT_EQ(estimates, 3u);
}

TEST_F(ClockTrialTimer, CoupledNetsKeepTheirWiresTogetherOrNotAtAll) {
  const auto nets = fp.nets.size();
  couple();
  EXPECT_EQ(time(), 0u);
  EXPECT_EQ(estimates, 2u);  // the timer and the one to compare with
  const auto first = fp;
  // The tree of the clock changes: the others stay as they are.
  cell("pad", "BUF", 80, 15);
  std::ranges::replace(net("trunk").connections, pin("leaf1:A"), pin("pad:A"));
  net("padded", "pad:Y leaf1:A", "CLOCK");
  EXPECT_EQ(time(), nets - 1);
  EXPECT_EQ(estimates, 3u);
  // A data cell makes room for a buffer: the wire of its nets loads the others, too.
  cell("i0").place.y += 9 * fp.dbu;
  EXPECT_EQ(time(), 0u);
  EXPECT_EQ(time(), nets + 1);
  // So does a net that is no longer there, although all others look the same.
  std::erase_if(fp.nets, [](const auto& n) { return n.name == "d0"; });
  EXPECT_EQ(time(), 0u);
  EXPECT_EQ(time(), nets);
  // And one that joins the clock, also when another one leaves it.
  net("q5").use = "CLOCK";
  EXPECT_EQ(time(), 0u);
  for (const auto* driver : {"r4:Q", "r5:Q"}) {
    branches.emplace(driver, wires.signal);
  }
  EXPECT_EQ(time(), 0u);
  std::swap(net("q4").use, net("q5").use);
  EXPECT_EQ(time(), 0u);
  branches.clear();
  fp = first;
  EXPECT_EQ(time(), 0u);
  EXPECT_EQ(time(), nets);
}
}  // namespace
}  // namespace livehd::placement
