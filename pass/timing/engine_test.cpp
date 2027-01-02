// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "engine.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "gtest/gtest.h"
#include "logic_depth.hpp"
#include "sdc.hpp"
#include "test_library.hpp"
#include "virtual_tree.hpp"

namespace fast = livehd::timing::fast;
namespace lt = livehd::liberty::timing;
using fast::test::library_text;

namespace {
constexpr float inf = std::numeric_limits<float>::infinity();

// The reference model, in double: the arrival of the rise and the fall and
// their slews at a point.
struct S {
  double ar, af, sr, sf;
};
// An inverter (negative unate): the output rises when the input falls.
S inv(S in, double load, double k) {
  return {in.af + 10 * k + .1 * in.sf + 2 * load, in.ar + 15 * k + .1 * in.sr + 2 * load, 5 * k + .1 * in.sf + .2 * load, 6 * k + .1 * in.sr + .2 * load};
}
S flop_q(double k) { return {30 * k, 40 * k, 50 * k, 60 * k}; }
double setup_slack(S at, double period, double k) { return std::min(period - 10 * k - at.ar, period - 12 * k - at.af); }

// The libraries of the corners (scales 1 and 2 by default), the types, a
// netlist under construction.
struct Bench {
  std::vector<lt::Library> libraries;
  std::vector<double> scales;
  fast::Cell_types types;
  std::unique_ptr<fast::Netlist> netlist;
  explicit Bench(std::vector<double> k = {1.0, 2.0}, std::string extra_cells = {}, const fast::Timing_model& model = {}) : scales(std::move(k)) {
    std::vector<const lt::Library*> pointers;
    std::vector<std::string> names;
    for (const auto scale : scales) {
      auto text = library_text(scale);
      text.insert(text.rfind('}'), extra_cells);
      libraries.push_back(lt::parse(text));
    }
    for (size_t i = 0; i < scales.size(); ++i) {
      pointers.push_back(&libraries[i]);
      names.push_back("c" + std::to_string(i));
    }
    types = fast::Cell_types::build(pointers, names, model);
    netlist = std::make_unique<fast::Netlist>(types);
  }
  uint32_t cell(const char* type) { return netlist->add_cell(types.find(type)); }
  uint32_t pin(uint32_t cell, const char* name) const { return netlist->pin(cell, name); }
  void link(uint32_t from, const char* out, uint32_t to, const char* in) { netlist->connect(pin(from, out), pin(to, in)); }
  uint32_t port_pin(uint32_t port_cell) const { return netlist->pin(port_cell, 0u); }
};

fast::Constraints single_clock(double period) {
  fast::Constraints c;
  c.clocks.push_back({"clk", "clk", static_cast<float>(period), 0, 0});
  return c;
}
}  // namespace

TEST(FastEngine, ReorderedBroadcastRemovalAndRollback) {
  Bench b;
  auto& nl = *b.netlist;
  const auto driver = b.port_pin(nl.add_input_port("in"));
  for (unsigned i = 0; i < 160; ++i) {
    nl.connect(driver, b.port_pin(nl.add_output_port("out" + std::to_string(i))));
  }
  nl.finalize();
  const auto net = nl.net_of(driver);
  const auto mark = nl.edit_mark();
  const std::vector<uint32_t> original(nl.sinks_of(net).begin(), nl.sinks_of(net).end());
  for (bool reverse : {false, true}) {
    auto sinks = original;
    sinks.erase(sinks.begin() + 23, sinks.begin() + 47);
    if (reverse) {
      std::ranges::reverse(sinks);
    }
    std::vector<uint32_t> removed;
    EXPECT_EQ(nl.set_net_sinks(driver, sinks, nullptr, &removed), net);
    EXPECT_EQ(removed, std::vector<uint32_t>(original.begin() + 23, original.begin() + 47));
    for (auto pin : removed) {
      EXPECT_EQ(nl.net_of(pin), fast::no_index);
    }
    EXPECT_TRUE(std::ranges::equal(nl.sinks_of(net), sinks));
    nl.edit_rollback(mark);
    EXPECT_TRUE(std::ranges::equal(nl.sinks_of(net), original));
    for (auto pin : original) {
      EXPECT_EQ(nl.net_of(pin), net);
    }
  }
}

TEST(FastEngine, UntimedDepthPrioritizesTheLongestChain) {
  fast::Depth_score base;
  base.endpoints["first.D"].depth[0] = 30;
  base.endpoints["second.D"].depth[0] = 29;
  base.summarize(24);
  auto shallower = base;
  shallower.endpoints["first.D"].depth[0] = 29;
  shallower.summarize(24);
  auto smaller = base;
  smaller.endpoints["second.D"].depth[0] = 20;
  smaller.summarize(24);
  EXPECT_LT(fast::rank_depth(shallower), fast::rank_depth(smaller));
}

TEST(FastEngine, WholeDesignTrialsKeepEverySiblingAndCheckHold) {
  fast::Depth_score base;
  base.area = 1000;
  auto& a = base.endpoints["first.D"];
  a.budget = 500;
  a.setup = -100;
  a.depth[0] = 26;
  auto& b = base.endpoints["second.D"];
  b.setup = -10;
  b.budget = 500;
  b.hold = 0.1;
  b.depth[0] = 23;
  auto& c = base.endpoints["third.D"];
  c.setup = 30;
  c.budget = 500;
  base.summarize(24);
  auto next = base;
  auto& x = next.endpoints["first.D"];
  x.setup = -90;
  x.depth[0] = 25;
  auto& y = next.endpoints["second.D"];
  auto& z = next.endpoints["third.D"];
  std::string reason;
  auto accept = [&] {
    next.summarize(24);
    return fast::prefer_depth(base, next, 24, .02, .01, reason);
  };
  EXPECT_TRUE(accept());
  y.setup = -10.1;
  EXPECT_FALSE(accept());
  EXPECT_TRUE(fast::prefer_depth(base, next, 24, .02, .01, reason, true));
  y.setup = -11.1;
  next.summarize(24);
  EXPECT_FALSE(fast::prefer_depth(base, next, 24, .02, .01, reason, true));
  y.setup = -10.5;
  x.setup = -99;
  next.summarize(24);
  EXPECT_FALSE(fast::prefer_depth(base, next, 24, .02, .01, reason, true));
  x.setup = -90;
  y.setup = -10;
  y.depth[0] = 25;
  EXPECT_FALSE(accept());
  y.depth[0] = 24;
  y.hold = -.1;
  EXPECT_FALSE(accept());
  y.hold = 0;
  z.setup = 9.9;
  EXPECT_FALSE(accept());
  z.setup = 10;
  EXPECT_TRUE(accept());
  next.area = 1011;
  EXPECT_FALSE(accept());
  next.area = 1010;
  EXPECT_TRUE(accept());
  next.endpoints.erase("second.D");
  EXPECT_FALSE(accept());
}

TEST(FastEngine, ARelaxedDepthTrialMayLoseAShareOfThePath) {
  for (const float period : {100.f, 5000.f}) {
    fast::Depth_score base;
    base.area = 1000;
    for (const auto* name : {"first.D", "second.D"}) {
      base.endpoints[name].budget = period;
      base.endpoints[name].depth[0] = 26;
    }
    base.endpoints["first.D"].setup = -.5f * period;
    base.endpoints["second.D"].setup = -.1f * period;
    base.summarize(24);
    const auto accepts = [&](float loss) {
      auto next = base;
      next.endpoints["first.D"].setup = -.3f * period;
      *next.endpoints["second.D"].setup -= loss * period;
      next.summarize(24);
      std::string reason;
      return fast::prefer_depth(base, next, 24, .02, .01, reason, true);
    };
    EXPECT_TRUE(accepts(.0020f)) << period;  // the path takes 1.1 periods, and may take 0.2% more
    EXPECT_FALSE(accepts(.0024f)) << period;
  }
}

TEST(FastEngine, GateLimitExcludesBuffersAndIncludesEveryInverter) {
  Bench b;
  const auto start = b.cell("FF");
  auto prev = start;
  for (unsigned level = 1; level <= 64; ++level) {
    const auto inv = b.cell("INV");
    b.link(prev, level == 1 ? "Q" : "Y", inv, "A");
    prev = inv;
    if (level == 12) {
      prev = b.cell("BUF");
      b.link(inv, "Y", prev, "A");
    }
    if (level == 23 || level == 24 || level == 25 || level == 64) {
      const auto capture = b.cell("FF");
      b.link(prev, "Y", capture, "D");
    }
  }
  b.netlist->finalize();
  const auto depth = fast::logic_depth(*b.netlist);
  ASSERT_EQ(depth.endpoints.size(), 4U);
  fast::Depth_score score;
  for (const auto& p : depth.endpoints) {
    EXPECT_EQ(p.from, fast::Boundary::reg);
    EXPECT_EQ(p.to, fast::Boundary::reg);
    EXPECT_EQ(p.stages, p.gates + 1);
    const auto trace = depth.trace(*b.netlist, p);
    EXPECT_EQ(trace.size(), 2 * p.stages + 2);
    EXPECT_EQ(trace.front(), b.pin(start, "Q"));
    EXPECT_EQ(trace.back(), p.capture);
    score.endpoints[std::to_string(p.capture)].depth[0] = p.gates;
  }
  score.summarize(24);
  EXPECT_EQ(score.deepest, 64U);
  EXPECT_EQ(score.over, 2U);
  EXPECT_EQ(score.excess, 41U);
  EXPECT_EQ(depth.downstream[b.pin(start, "Q")], 64U);
}

TEST(FastEngine, LogicDepthSeparatesBoundaryClassesAndIgnoresUnrelatedInputs) {
  Bench b({1}, R"(
  cell(PAIR) {
    pin(A) {direction: input;} pin(B) {direction: input;}
    pin(Y) {direction: output; function: "A";}
    pin(Z) {direction: output; function: "!B";}
  })");
  const auto q = b.cell("FF"), end = b.cell("FF"), i = b.cell("INV"), buf = b.cell("BUF"), pair = b.cell("PAIR");
  const auto pi = b.netlist->add_input_port("in"), po = b.netlist->add_output_port("out");
  const auto ram = b.netlist->add_output_port("ram:wr", true);
  b.link(q, "Q", i, "A");
  b.link(i, "Y", buf, "A");
  b.link(buf, "Y", pair, "B");
  b.netlist->connect(b.port_pin(pi), b.pin(pair, "A"));
  b.link(pair, "Z", end, "D");
  b.netlist->connect(b.pin(pair, "Y"), b.port_pin(po));
  b.netlist->connect(b.pin(pair, "Z"), b.port_pin(ram));
  b.netlist->finalize();
  const auto depth = fast::logic_depth(*b.netlist);
  using B = fast::Boundary;
  ASSERT_EQ(depth.endpoints.size(), 3U);
  EXPECT_EQ(depth.downstream[b.pin(q, "Q")], 2U);
  EXPECT_EQ(depth.downstream[b.pin(buf, "Y")], 1U);
  EXPECT_EQ(depth.downstream[b.port_pin(pi)], 0U);
  for (const auto& p : depth.endpoints) {
    const auto pins = depth.trace(*b.netlist, p);
    if (p.to == B::port) {
      EXPECT_EQ(p.from, B::port);
      EXPECT_EQ(p.gates, 0U);
      EXPECT_EQ(p.stages, 1U);
      EXPECT_EQ(pins.front(), b.port_pin(pi));
    } else {
      EXPECT_EQ(p.from, B::reg);
      EXPECT_EQ(p.gates, 2U);
      EXPECT_EQ(p.stages, 3U);
      EXPECT_EQ(pins.front(), b.pin(q, "Q"));
      EXPECT_EQ(pins.back(), p.to == B::reg ? b.pin(end, "D") : b.port_pin(ram));
    }
  }
}

TEST(FastEngine, ChainOfInvertersMatchesTheTables) {
  Bench b;
  const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk"), out = b.netlist->add_output_port("out");
  (void)clk;
  const auto i1 = b.cell("INV"), i2 = b.cell("INV");
  b.netlist->connect(b.port_pin(in), b.pin(i1, "A"));
  b.link(i1, "Y", i2, "A");
  b.netlist->connect(b.pin(i2, "Y"), b.port_pin(out));
  b.netlist->finalize();
  EXPECT_TRUE(b.netlist->loop_pins().empty());

  auto constraints = single_clock(1000);
  constraints.outputs.push_back({"out", "", 0, 10});
  fast::Engine engine(*b.netlist, constraints);
  engine.evaluate();
  ASSERT_EQ(engine.report().endpoints, 1u);

  const auto chain = fast::logic_depth(*b.netlist);
  ASSERT_EQ(chain.endpoints.size(), 1U);
  auto pins = chain.trace(*b.netlist, chain.endpoints.front());
  const auto replay = engine.estimate_path(pins);
  ASSERT_EQ(replay.size(), 6U);
  EXPECT_NEAR(replay.back().arrival_ps, std::max(engine.arrival(b.port_pin(out), 0, 0), engine.arrival(b.port_pin(out), 0, 1)), 1e-3);
  EXPECT_NE(replay[1].transition, replay[2].transition);
  pins.erase(pins.begin() + 1, pins.begin() + 3);
  EXPECT_TRUE(engine.estimate_path(pins).empty());

  for (size_t k = 0; k < 2; ++k) {
    const double scale = b.scales[k];
    const S first = inv({0, 0, 0, 0}, 2, scale), second = inv(first, 10, scale);
    const auto y1 = b.pin(i1, "Y"), y2 = b.pin(i2, "Y"), o = b.port_pin(out);
    EXPECT_NEAR(engine.arrival(y1, k, 0), first.ar, 1e-3);
    EXPECT_NEAR(engine.arrival(y1, k, 1), first.af, 1e-3);
    EXPECT_NEAR(engine.slew(y1, k, 0), first.sr, 1e-3);
    EXPECT_NEAR(engine.slew(y1, k, 1), first.sf, 1e-3);
    EXPECT_NEAR(engine.arrival(y2, k, 0), second.ar, 1e-3);
    EXPECT_NEAR(engine.arrival(y2, k, 1), second.af, 1e-3);
    EXPECT_NEAR(engine.arrival(o, k, 0), second.ar,
                1e-3);  // a wire of zero delay
    EXPECT_EQ(engine.depth(y2, k, 0), 2);
    // True required time after evaluate: the whole period, nothing downstream.
    EXPECT_NEAR(engine.required(o, k, 0), 1000, 1e-3);
    // Backward through both inverters: the input transition that ends in a rise
    // (resp. a fall) at the output has exactly the slack of that arrival.
    EXPECT_NEAR(engine.required(b.pin(i1, "A"), k, 0), 1000 - second.ar, 1e-2);
    EXPECT_NEAR(engine.required(b.pin(i1, "A"), k, 1), 1000 - second.af, 1e-2);
    EXPECT_NEAR(engine.report().corners[k].wns_ps, 1000 - std::max(second.ar, second.af), 1e-2);
    // The delay kept for the backward walk.
    EXPECT_NEAR(engine.arc_delay(i2, 0, k, 1, 0), second.ar - first.af,
                1e-3);                                          // input falls, output rises
    EXPECT_TRUE(std::isnan(engine.arc_delay(i2, 0, k, 0, 0)));  // not an arc of a negative unate cell
  }
  // The worst setup corner rules, and the achievable period is the period less
  // the worst slack.
  const S slow = inv(inv({0, 0, 0, 0}, 2, 2), 10, 2);
  EXPECT_NEAR(engine.report().wns_ps, 1000 - std::max(slow.ar, slow.af), 1e-2);
  EXPECT_NEAR(engine.report().clocks[0].achievable_period_ps, std::max(slow.ar, slow.af), 1e-2);
  EXPECT_NEAR(engine.slack(b.pin(i2, "Y")), 1000 - std::max(slow.ar, slow.af), 1e-2);
  EXPECT_EQ(engine.report().tns_ps, 0.f);
  EXPECT_GT(engine.bytes(), 0u);
}

TEST(FastEngine, FlopToFlopSetupHoldAndTheWorstPath) {
  Bench b;
  const auto d_in = b.netlist->add_input_port("d_in"), clk = b.netlist->add_input_port("clk");
  const auto ff1 = b.cell("FF"), ff2 = b.cell("FF"), i1 = b.cell("INV");
  b.netlist->connect(b.port_pin(d_in), b.pin(ff1, "D"));
  b.netlist->connect(b.port_pin(clk), b.pin(ff1, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(ff2, "CLK"));
  b.link(ff1, "Q", i1, "A");
  b.link(i1, "Y", ff2, "D");
  b.netlist->finalize();

  const double period = 100;
  fast::Options options;
  options.hold_corner = 0;  // the first corner is the fast one here
  fast::Engine engine(*b.netlist, single_clock(period), options);
  engine.evaluate();
  const auto d2 = b.pin(ff2, "D"), d1 = b.pin(ff1, "D");
  ASSERT_EQ(engine.report().endpoints, 2u);
  EXPECT_EQ(engine.report().unclocked_flops, 0u);

  double wns = 1e9, tns = 0;
  for (size_t k = 0; k < 2; ++k) {
    const double scale = b.scales[k];
    const S at = inv(flop_q(scale), 1, scale);
    EXPECT_NEAR(engine.arrival(d2, k, 0), at.ar, 1e-3) << k;
    EXPECT_NEAR(engine.arrival(d2, k, 1), at.af, 1e-3) << k;
    EXPECT_NEAR(engine.slew(d2, k, 0), at.sr, 1e-3) << k;
    EXPECT_NEAR(engine.required(d2, k, 0), period - 10 * scale, 1e-3) << k;
    EXPECT_NEAR(engine.required(d2, k, 1), period - 12 * scale, 1e-3) << k;
    // FF1.D: a primary input at time 0.
    EXPECT_NEAR(engine.required(d1, k, 0), period - 10 * scale, 1e-3) << k;
    const double slack2 = setup_slack(at, period, scale), slack1 = std::min(period - 10 * scale, period - 12 * scale);
    wns = std::min({wns, slack2, slack1});
    tns += std::min(0.0, slack2) + std::min(0.0, slack1);
  }
  (void)tns;
  (void)wns;
  EXPECT_NEAR(engine.report().wns_ps, wns, 1e-2);
  EXPECT_NEAR(engine.report().clocks[0].wns_ps, wns, 1e-2);
  EXPECT_NEAR(engine.report().clocks[0].achievable_period_ps, period - wns, 1e-2);
  EXPECT_NEAR(engine.slack(d2), setup_slack(inv(flop_q(2), 1, 2), period, 2),
              1e-2);  // the slow corner rules

  // Hold, on the fast corner: the data of FF2 arrives after the flop's clock to
  // output and the inverter; FF1's data is the primary input at time 0 against
  // a hold time of 4 (rise) and 6 (fall).
  EXPECT_NEAR(engine.hold_slack(d1), std::min(0 - 4.0, 0 - 6.0), 1e-3);
  const S fast_at = inv(flop_q(1), 1, 1);
  EXPECT_NEAR(engine.hold_slack(d2), std::min(fast_at.ar - 4, fast_at.af - 6), 1e-3);
  EXPECT_NEAR(engine.report().clocks[0].hold_wns_ps, -6.0, 1e-3);
  EXPECT_NEAR(engine.report().clocks[0].hold_tns_ps, -6.0, 1e-3);
  EXPECT_NEAR(engine.early_arrival(d2, 0), fast_at.ar, 1e-3);
  // The trace post-route hold repair reads: FF1.D's earliest arrival starts at the input port driving it, FF2.D's at a
  // clock (the launch flop), which is no port.
  EXPECT_EQ(engine.hold_port_origin(d1), b.netlist->driver_of(b.netlist->net_of(d1)));
  EXPECT_EQ(engine.hold_port_origin(d2), fast::no_index);
  EXPECT_NEAR(engine.hold_slack(d1), std::min(0 - 4.0, 0 - 6.0), 1e-3);  // the trace changes no timed value

  // The worst path: clock pin, Q, inverter in, inverter out, data pin.
  const auto path = engine.worst_path(d2);
  ASSERT_EQ(path.size(), 5u);
  EXPECT_EQ(path[0].pin, b.pin(ff1, "CLK"));
  EXPECT_EQ(path[1].pin, b.pin(ff1, "Q"));
  EXPECT_EQ(path[2].pin, b.pin(i1, "A"));
  EXPECT_EQ(path[3].pin, b.pin(i1, "Y"));
  EXPECT_EQ(path[4].pin, d2);
  for (size_t i = 1; i < path.size(); ++i) {
    EXPECT_GE(path[i].arrival_ps, path[i - 1].arrival_ps);
  }
  // Without an endpoint the engine picks the worst one.
  const auto worst = engine.worst_path();
  ASSERT_FALSE(worst.empty());
  EXPECT_EQ(worst.back().pin, d2);
  EXPECT_FALSE(engine.endpoint_path_covers_worst(d2));
  engine.trace_worst_setup();
  EXPECT_EQ(engine.path_corner(), 1u);
  EXPECT_TRUE(engine.endpoint_path_covers_worst(d2));
  const auto traced = engine.worst_path();
  ASSERT_EQ(traced.size(), path.size());
  EXPECT_EQ(traced.back().pin, d2);
  EXPECT_NEAR(engine.required(d2, 1, traced.back().transition) - traced.back().arrival_ps, wns, 1e-2);
  EXPECT_NEAR(engine.report().clocks[0].hold_wns_ps, -6.0, 1e-3);

  options.setup_corners = 1;
  fast::Engine first_only(*b.netlist, single_clock(period), options);
  first_only.evaluate();
  first_only.trace_worst_setup();
  EXPECT_EQ(first_only.path_corner(), 0u);
  EXPECT_TRUE(first_only.endpoint_path_covers_worst(d2));
}

TEST(FastEngine, TheWorstPathStartsWhereTheLimitingCheckSaysIt) {
  // The data pin is checked against two clock pins behind different buffers, and each buffer also clocks one of the two launches.
  // The launch behind the buffer of a check gets the credit of their common path there, so the checks name different launches.
  const auto check = [](const char* clock) {
    return std::format("timing() {{ related_pin : {}; timing_type : setup_rising; {} {} }} ", clock, fast::test::constant("rise_constraint", 10, 1),
                       fast::test::constant("fall_constraint", 10, 1));
  };
  Bench b({1},
          "cell(PAIR) { memory() { type : ram; address_width : 1; word_width : 1; } "
          "pin(CK1) { direction : input; clock : true; capacitance : 1; } pin(CK2) { direction : input; clock : true; capacitance : 1; } "
          "pin(D) { direction : input; capacitance : 1; "
              + check("CK1") + check("CK2") + "} }");
  const auto clk = b.netlist->add_input_port("clk");
  const auto buf1 = b.cell("BUF"), buf2 = b.cell("BUF"), ff1 = b.cell("FF"), ff2 = b.cell("FF"), gate = b.cell("XOR2"), pair = b.cell("PAIR");
  for (const auto buf : {buf1, buf2}) {
    b.netlist->connect(b.port_pin(clk), b.pin(buf, "A"));
    b.link(buf, "Y", buf == buf1 ? ff1 : ff2, "CLK");
    b.link(buf, "Y", pair, buf == buf1 ? "CK1" : "CK2");
  }
  b.link(ff1, "Q", gate, "A");
  b.link(ff2, "Q", gate, "B");
  b.link(gate, "Y", pair, "D");
  b.netlist->finalize();
  auto c = single_clock(200);
  c.clocks[0].propagated = true;
  c.clock_derates.cell = {.5f, 1.5f};
  const auto d = b.pin(pair, "D");
  std::set<uint32_t> starts;
  for (const float later : {-20.f, 20.f}) {  // the wire to the second clock pin, against that to the first one
    fast::Wire_model wire;
    wire.net_cap_ff.resize(b.netlist->nets());
    wire.sink_slew_ps.resize(b.netlist->pins());
    wire.sink_delay_ps.resize(b.netlist->pins());
    wire.sink_delay_ps[b.pin(pair, "CK1")] = 30;
    wire.sink_delay_ps[b.pin(pair, "CK2")] = 30 + later;
    const auto slack = [&](const std::vector<uint32_t>& cut) {
      auto one = c;
      one.cut_pins = cut;
      fast::Engine engine(*b.netlist, one);
      engine.set_wire(wire);
      engine.evaluate();
      return engine.endpoint_setup_slack(d);
    };
    const float from1 = slack({b.pin(ff2, "Q")}), from2 = slack({b.pin(ff1, "Q")});
    ASSERT_GT(std::abs(from1 - from2), 5);
    fast::Engine engine(*b.netlist, c);
    engine.set_wire(wire);
    engine.evaluate();
    EXPECT_NEAR(engine.endpoint_setup_slack(d), std::min(from1, from2), 1e-4);
    const auto path = engine.worst_path(d);
    ASSERT_FALSE(path.empty());
    EXPECT_EQ(path.front().pin, b.pin(from1 < from2 ? ff1 : ff2, "CLK"));
    starts.insert(path.front().pin);
  }
  EXPECT_EQ(starts.size(), 2u);
}

TEST(FastEngine, CriticalityIsMeasuredAgainstTheWorstPath) {
  Bench b({1.0});
  const auto clk = b.netlist->add_input_port("clk");
  const auto src = b.cell("FF"), a1 = b.cell("INV"), dst_short = b.cell("FF"), c1 = b.cell("INV"), c2 = b.cell("INV"), c3 = b.cell("INV"),
             dst_long = b.cell("FF");
  for (const auto ff : {src, dst_short, dst_long}) {
    b.netlist->connect(b.port_pin(clk), b.pin(ff, "CLK"));
  }
  b.link(src, "Q", a1, "A");
  b.link(a1, "Y", dst_short, "D");
  b.link(src, "Q", c1, "A");
  b.link(c1, "Y", c2, "A");
  b.link(c2, "Y", c3, "A");
  b.link(c3, "Y", dst_long, "D");
  b.netlist->finalize();

  // The long path fails; the short one passes with a margin that is inside the
  // window.
  const double load_q = 4, period = 100;
  S q = flop_q(1);
  (void)load_q;
  const S short_at = inv(q, 1, 1);
  const S long_at = inv(inv(inv(q, 2, 1), 2, 1), 1, 1);
  const double slack_short = setup_slack(short_at, period, 1), slack_long = setup_slack(long_at, period, 1);
  ASSERT_LT(slack_long, 0);
  ASSERT_GT(slack_short, slack_long);

  fast::Options options;
  options.critical_targets = fast::Critical_target_policy{50, 100};
  fast::Engine engine(*b.netlist, single_clock(period), options);
  engine.rank();
  EXPECT_NEAR(engine.report().wns_ps, slack_long, 1e-2);
  const double limit = period - 0.5 * (period - slack_long);
  EXPECT_NEAR(engine.criticality(b.pin(dst_long, "D")), 1.0, 1e-4);
  EXPECT_NEAR(engine.criticality(b.pin(c3, "A")), 1.0, 1e-4);
  ASSERT_GT(slack_short, 0);
  EXPECT_NEAR(engine.criticality(b.pin(dst_short, "D")), 0.5 * (limit - slack_short) / limit, 1e-3);
  // Rebased: after rank the worst endpoint has zero slack.
  EXPECT_NEAR(engine.slack(b.pin(dst_long, "D")), 0.0, 1e-3);
  EXPECT_NEAR(engine.slack(b.pin(dst_short, "D")), slack_short - slack_long, 1e-2);
  // The flop output serves both paths: the worse one rules.
  EXPECT_NEAR(engine.criticality(b.pin(src, "Q")), 1.0, 1e-4);

  // A narrow window leaves the short path out.
  fast::Options narrow;
  narrow.critical_targets = fast::Critical_target_policy{1, 100};
  fast::Engine second(*b.netlist, single_clock(period), narrow);
  second.rank();
  EXPECT_EQ(second.criticality(b.pin(dst_short, "D")), -1.f);
  EXPECT_EQ(second.criticality(b.pin(a1, "Y")), -1.f);
  EXPECT_NEAR(second.criticality(b.pin(dst_long, "D")), 1.0, 1e-4);

  // The narrow window still excludes the shorter path after it starts
  // failing. The depth pass protects both regardless of the cell work cap.
  narrow.critical_targets = fast::Critical_target_policy{1, 1, true, true};
  fast::Engine both(*b.netlist, single_clock(55), narrow);
  both.evaluate();
  EXPECT_LT(both.endpoint_setup_slack(b.pin(dst_short, "D")), 0);
  EXPECT_GT(both.criticality(b.pin(dst_short, "D")), 0.5f);
  EXPECT_EQ(both.setup_budget_ps(b.pin(dst_short, "D")), 55);
  EXPECT_TRUE(std::ranges::any_of(both.contributing_arcs(), [&](const auto& arc) {
    return arc.from == b.pin(a1, "A") && arc.to == b.pin(a1, "Y") && arc.input_transition != arc.output_transition && arc.relation > 0;
  }));

  // When the target is met nothing is rebased: the SDC period is the reference.
  fast::Engine relaxed(*b.netlist, single_clock(1000), options);
  relaxed.evaluate();
  EXPECT_GT(relaxed.report().wns_ps, 0.f);
  EXPECT_NEAR(relaxed.slack(b.pin(dst_long, "D")), setup_slack(long_at, 1000, 1), 1e-2);
  // The critical path takes as long at either clock.
  EXPECT_NEAR(relaxed.critical_path_ps(), 1000 - setup_slack(long_at, 1000, 1), 1e-2);
  EXPECT_NEAR(both.critical_path_ps(), relaxed.critical_path_ps(), 1e-2);
  EXPECT_EQ(relaxed.criticality(b.pin(dst_long, "D")), -1.f);
  // After evaluate the required times are the true ones, not rebased.
  EXPECT_NEAR(relaxed.required(b.pin(dst_long, "D"), 0, 0), 1000 - 10, 1e-3);
}

TEST(FastEngine, CriticalWindowUsesTheRequestedPeriodWhenSetupPasses) {
  const auto run = [](float worst_delay, float branch_delay, double width) {
    Bench b({1.0});
    const auto input = b.netlist->add_input_port("in");
    const auto worst = b.netlist->add_output_port("worst");
    const auto branch = b.netlist->add_output_port("branch");
    b.netlist->connect(b.port_pin(input), b.port_pin(worst));
    b.netlist->connect(b.port_pin(input), b.port_pin(branch));
    b.netlist->finalize();
    auto constraints = single_clock(1000);
    constraints.clocks.front().port.clear();
    constraints.outputs.push_back({"worst", "clk", worst_delay, 0});
    constraints.outputs.push_back({"branch", "clk", branch_delay, 0});
    fast::Options options;
    options.critical_targets = fast::Critical_target_policy{width, 100};
    fast::Engine engine(*b.netlist, std::move(constraints), options);
    engine.evaluate();
    return std::pair{engine.criticality(b.port_pin(worst)), engine.criticality(b.port_pin(branch))};
  };
  const auto failing = run(1050, 945, 10);
  EXPECT_FLOAT_EQ(failing.first, 1.f);
  EXPECT_FLOAT_EQ(failing.second, 0.f);  // The 55 ps cutoff ties.
  const auto passing = run(980, 901, 10);
  EXPECT_FLOAT_EQ(passing.first, .4f);
  EXPECT_FLOAT_EQ(passing.second, .005f);
  EXPECT_EQ(run(890, 880, 10), (std::pair{-1.f, -1.f}));
  EXPECT_EQ(run(1000, 999, 0), (std::pair{.5f, -1.f}));
}

TEST(FastEngine, SharedEndpointChecksEveryLaunchGuardAfterAnEdit) {
  Bench b({1.0});
  const auto x = b.port_pin(b.netlist->add_input_port("x"));
  const auto y = b.port_pin(b.netlist->add_input_port("y"));
  const auto comb = b.cell("XOR2");
  const auto sink = b.pin(comb, "B");
  const auto out = b.port_pin(b.netlist->add_output_port("out"));
  b.netlist->connect(x, b.pin(comb, "A"));
  b.netlist->connect(y, sink);
  b.netlist->connect(b.pin(comb, "Y"), out);
  b.netlist->finalize();
  auto constraints = single_clock(100);
  constraints.clocks.front().port.clear();
  constraints.groups = 2;
  constraints.setup_relation_ps = {100, 100};
  constraints.hold_relation_ps = {0, 0};
  constraints.inputs.push_back({"x", "clk", 90, 0, 0});
  constraints.inputs.push_back({"y", "clk", 60, 0, 1});
  constraints.outputs.push_back({"out", "clk", 0, 0});
  fast::Engine engine(*b.netlist, std::move(constraints));
  engine.evaluate();
  const auto guards = engine.setup_guards(10, true);
  // x has -17 ps of slack. y has 13 ps and must retain 10 ps.
  const auto room = engine.window_room(10);
  EXPECT_NEAR(room[x], -11.7, 1e-4);
  EXPECT_NEAR(room[y], 3, 1e-4);
  EXPECT_FLOAT_EQ(room[out], room[x]);
  // The passing launch has an achieved delay of 87 ps. Final sizing
  // protects its last 8.7 ps, even though the other launch is worse.
  fast::Engine::Setup_guards recovery;
  const auto spare = engine.window_room(10, &recovery);
  EXPECT_NEAR(spare[x], -11.7, 1e-4);
  EXPECT_NEAR(spare[y], -8.7, 1e-4);
  EXPECT_FLOAT_EQ(spare[out], spare[x]);
  EXPECT_TRUE(engine.cell_criticality().empty());
  for (const float delay : {1.f, 5.f}) {
    const auto mark = engine.mark();
    engine.set_net_wire(b.netlist->net_of(sink), std::array{0.f}, std::array{sink}, std::array{delay}, std::array{0.f});
    EXPECT_FLOAT_EQ(engine.wns(), -17);
    EXPECT_EQ(engine.preserves_guards(mark, guards), delay == 1.f);
    EXPECT_FALSE(engine.preserves_guards(mark, recovery));
    engine.rollback(mark);
  }
  struct Case {
    uint32_t sink;
    float delay, yield;
    bool kept;
  };
  // Only the launch that fails already may yield.
  for (const auto& [pin, delay, yield, kept] : {
           Case{b.pin(comb, "A"), .02f, 0, false},
           Case{b.pin(comb, "A"), .02f, .03f, true},
           Case{b.pin(comb, "A"), .05f, .03f, false},
           Case{sink, 5, 3, false}
  }) {
    const auto mark = engine.mark();
    engine.set_net_wire(b.netlist->net_of(pin), std::array{0.f}, std::array{pin}, std::array{delay}, std::array{0.f});
    EXPECT_EQ(engine.preserves_guards(mark, guards, yield), kept) << delay << " " << yield;
    engine.rollback(mark);
  }
}

TEST(FastEngine, CriticalWindowSeparatesSynchronousCaptureBudgets) {
  Bench b({1.0});
  const auto input = b.netlist->add_input_port("in");
  const auto near = b.netlist->add_output_port("near");
  const auto far = b.netlist->add_output_port("far");
  const auto fail = b.netlist->add_output_port("fail");
  for (const auto c : {near, far, fail}) {
    b.netlist->connect(b.port_pin(input), b.port_pin(c));
  }
  b.netlist->finalize();
  auto constraints = single_clock(1000);
  constraints.clocks.front().port.clear();
  constraints.clocks.push_back({"slow", "", 10000, 0, 0});
  constraints.outputs.push_back({"near", "clk", 980, 0});
  constraints.outputs.push_back({"far", "clk", 800, 0});
  constraints.outputs.push_back({"fail", "slow", 10500, 0});
  fast::Options options;
  options.critical_targets = fast::Critical_target_policy{10, 100};
  fast::Engine engine(*b.netlist, std::move(constraints), options);
  engine.evaluate();
  EXPECT_EQ(engine.critical_relations(), 2u);
  const auto window = engine.setup_window(10);
  ASSERT_TRUE(window);
  EXPECT_EQ(window->pins, (std::vector<uint32_t>{b.port_pin(near), b.port_pin(fail)}));
  // A shared gate can serve either relation. The 10 ns relation has
  // the wider guard of 10000 - 0.9 * 10500 = 550 ps, plus rounding.
  EXPECT_NEAR(window->slack_limit, 550, .011);
  EXPECT_FLOAT_EQ(engine.critical_path_ps(), 10500);  // of the slow clock, which captures the worst path
  EXPECT_FALSE(engine.setup_window(0));
  EXPECT_FLOAT_EQ(engine.criticality(b.port_pin(input)), 1.f);
  EXPECT_FLOAT_EQ(engine.criticality(b.port_pin(fail)), 1.f);
  EXPECT_FLOAT_EQ(engine.criticality(b.port_pin(near)), .4f);
  EXPECT_FLOAT_EQ(engine.criticality(b.port_pin(far)), -1.f);
}

TEST(FastEngine, CriticalityKeepsReconvergingBranchesSeparate) {
  Bench b({1.0});
  const auto x = b.netlist->add_input_port("x"), o = b.netlist->add_output_port("out");
  const auto critical = b.cell("INV"), side = b.cell("INV"), merge = b.cell("XOR2");
  b.netlist->connect(b.port_pin(x), b.pin(critical, "A"));
  b.netlist->connect(b.port_pin(x), b.pin(side, "A"));
  b.link(critical, "Y", merge, "A");
  b.link(side, "Y", merge, "B");
  b.netlist->connect(b.pin(merge, "Y"), b.port_pin(o));
  b.netlist->finalize();
  auto constraints = single_clock(100);
  constraints.clocks.front().port.clear();
  constraints.outputs.push_back({"out", "clk", 0, 0});
  fast::Options options;
  options.critical_targets = fast::Critical_target_policy{10, 100};
  fast::Engine engine(*b.netlist, constraints, options);
  fast::Wire_model wire;
  wire.sink_delay_ps.resize(b.netlist->pins());
  wire.sink_delay_ps[b.pin(critical, "A")] = 65;
  engine.set_wire(wire);
  engine.evaluate();
  EXPECT_GE(engine.criticality(b.pin(critical, "A")), 0.f);
  EXPECT_LT(engine.criticality(b.pin(side, "A")), 0.f);
  EXPECT_GE(engine.criticality(b.port_pin(x)), 0.f);
  EXPECT_GE(engine.criticality(b.pin(merge, "Y")), 0.f);
  EXPECT_LT(engine.criticality(b.pin(merge, "B")), 0.f);
  ASSERT_EQ(engine.cell_criticality().size(), b.netlist->cells());
  EXPECT_LT(engine.cell_criticality()[side].score, 0.f);
  EXPECT_NE(engine.timed_combinational()[side], 0);  // The side cell belongs to the denominator.
}

namespace {
// A gate ORC with a fixed delay from each input, whatever arrives there.
std::string fixed_delay_gate() {
  const auto arc = [](const char* pin, int delay) {
    using fast::test::constant;
    return std::format("timing() {{ related_pin : \"{}\"; timing_sense : positive_unate; {} {} {} {} }}", pin, constant("cell_rise", delay, 1),
                       constant("cell_fall", delay, 1), constant("rise_transition", 0, 1), constant("fall_transition", 0, 1));
  };
  return "cell(ORC) { area : 1; pin(A) { direction : input; capacitance : 0; } "
         "pin(B) { direction : input; capacitance : 0; } pin(Y) { direction : output; function : \"A+B\"; "
         + arc("A", 3) + arc("B", 7) + " } }";
}
}  // namespace

TEST(FastEngine, CriticalArcUnionAgreesWithExplicitPaths) {
  // The logic is reconvergent and has distinct fixed delays on the two arcs of every cell.
  Bench b({1.0}, fixed_delay_gate());
  const auto x = b.netlist->add_input_port("x"), y = b.netlist->add_input_port("y");
  std::vector<uint32_t> drivers{b.port_pin(x), b.port_pin(y)};
  struct Edge {
    uint32_t from, to;
    float delay;
  };
  std::vector<Edge> wires, edges;
  for (unsigned i = 0; i < 8; ++i) {
    const auto c = b.cell("ORC"), out = b.pin(c, "Y");
    for (unsigned j = 0; j < 2; ++j) {
      const auto sink = b.pin(c, j == 0 ? "A" : "B");
      const auto driver = drivers[j == 0 ? i : (i * 3 + 1) % (i + 2)];
      b.netlist->connect(driver, sink);
      wires.push_back({driver, sink, float(1 + (i + j * 5) % 4)});
      edges.push_back(wires.back());
      edges.push_back({sink, out, j == 0 ? 3.f : 7.f});
    }
    drivers.push_back(out);
  }
  const auto out = b.port_pin(b.netlist->add_output_port("out"));
  b.netlist->connect(drivers.back(), out);
  edges.push_back({drivers.back(), out, 0.f});
  b.netlist->finalize();
  auto constraints = single_clock(55);
  constraints.clocks.front().port.clear();
  constraints.outputs.push_back({"out", "clk", 0, 0});
  fast::Options options;
  options.critical_targets = fast::Critical_target_policy{10, 100};
  fast::Engine engine(*b.netlist, std::move(constraints), options);
  fast::Wire_model wire;
  wire.sink_delay_ps.resize(b.netlist->pins());
  for (const auto& e : wires) {
    wire.sink_delay_ps[e.to] = e.delay;
  }
  engine.set_wire(std::move(wire));
  engine.evaluate();

  struct Path {
    float delay;
    std::vector<uint32_t> pins;
  };
  std::vector<Path> paths;
  const auto walk = [&](auto&& self, uint32_t pin, Path path) -> void {
    path.pins.push_back(pin);
    if (pin == out) {
      paths.push_back(std::move(path));
      return;
    }
    for (const auto& edge : edges) {
      if (edge.from == pin) {
        auto next = path;
        next.delay += edge.delay;
        self(self, edge.to, std::move(next));
      }
    }
  };
  walk(walk, b.port_pin(x), {0, {}});
  walk(walk, b.port_pin(y), {0, {}});
  ASSERT_GT(paths.size(), 2u);
  const auto worst = std::ranges::max(paths, {}, &Path::delay).delay;
  EXPECT_NEAR(engine.report().wns_ps, 55 - worst, 1e-3);
  const auto cutoff = 0.9 * std::max(55.f, worst);
  std::vector<bool> expected(b.netlist->pins());
  for (const auto& path : paths) {
    if (path.delay >= cutoff) {
      for (const auto pin : path.pins) {
        expected[pin] = true;
      }
    }
  }
  for (uint32_t pin = 0; pin < b.netlist->pins(); ++pin) {
    EXPECT_EQ(engine.criticality(pin) >= 0, expected[pin]) << pin;
  }
}

TEST(FastEngine, TransparentLatchesBorrowAcrossOppositePhases) {
  const auto latch = [](const std::string& name, bool low) {
    auto arc = [](std::string source, std::string kind, int delay) {
      return "timing() { related_pin : " + source + "; timing_type : " + kind + "; timing_sense : positive_unate; cell_rise(scalar) { values(\""
             + std::to_string(delay) + "\"); } cell_fall(scalar) { values(\"" + std::to_string(delay) + "\"); } } ";
    };
    const auto closing = low ? "rising" : "falling";
    return "cell(" + name + ") { latch(IQ,IQN) { enable : \"" + (low ? "!G" : "G") +
           "\"; data_in : \"D\"; } pin(G) { direction : input; } pin(D) { direction : input; "
           "timing() { related_pin : G; timing_type : setup_" + closing +
           "; rise_constraint(scalar) { values(\"2\"); } fall_constraint(scalar) { values(\"2\"); } } } "
           "pin(Q) { direction : output; function : \"IQ\"; " + arc("D", "combinational", 8) +
           arc("G", low ? "falling_edge" : "rising_edge", 5) + "} }";
  };
  Bench b({1}, latch("HIGH", false) + latch("LOW", true));
  const auto clk = b.netlist->add_input_port("clk");
  const auto a = b.cell("FF"), high = b.cell("HIGH"), low = b.cell("LOW"), end = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(a, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(end, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(high, "G"));
  b.netlist->connect(b.port_pin(clk), b.pin(low, "G"));
  b.link(a, "Q", high, "D");
  b.link(high, "Q", low, "D");
  b.link(low, "Q", end, "D");
  b.netlist->finalize();
  auto c = fast::read_constraints("create_clock -period 100 -waveform {0 45} [get_ports clk]", {}, *b.netlist);
  fast::Engine engine(*b.netlist, c);
  engine.evaluate();
  ASSERT_TRUE(b.types.type(b.types.find("HIGH")).characterized_latch);
  EXPECT_FLOAT_EQ(engine.endpoint_setup_slack(b.pin(high, "D")), 45 - 40 - 2);
  EXPECT_FLOAT_EQ(engine.endpoint_setup_slack(b.pin(low, "D")), 100 - 48 - 2);
  // The latest fall reaches LOW.D at 48, borrows 3 ps beyond the opening,
  // then takes 8 ps to Q and 12 ps of setup at the rising-edge register.
  EXPECT_FLOAT_EQ(engine.endpoint_setup_slack(b.pin(end, "D")), 55 - 3 - 8 - 12);
  EXPECT_FLOAT_EQ(engine.early_arrival(b.pin(low, "Q"), 0), 5);
  // The clock this chain needs, found with both edges moving together.
  const auto needed = [&](std::span<const float> asked) {
    auto scaled = c;
    fast::set_setup_periods(scaled, {
                                        {"clk", asked[0]}
    });
    fast::Engine timed(*b.netlist, scaled);
    timed.evaluate();
    return std::vector<float>{std::ranges::max(timed.needed_periods()), 0};
  };
  const auto shortest = fast::shortest_periods({100, 0}, needed)[0];
  EXPECT_NEAR(needed(std::array{shortest, 0.F})[0], shortest, 1);
  EXPECT_LT(shortest, 100);
  EXPECT_NEAR(shortest, 42 / 0.45, 0.5);  // HIGH.D needs its 42 before the fall, 45% into the clock
  const auto path = engine.worst_path(b.pin(end, "D"));
  ASSERT_GE(path.size(), 6u);
  EXPECT_FLOAT_EQ(path.back().arrival_ps - path.front().arrival_ps, 56);
  const auto mark = engine.mark();
  const auto sink = b.pin(low, "D"), endpoint = b.pin(end, "D");
  engine.set_net_wire(b.netlist->net_of(sink), std::array{0.f}, std::array{sink}, std::array{4.f}, std::array{0.f});
  EXPECT_FLOAT_EQ(engine.settled_slack(endpoint), 55 - 7 - 8 - 12);
  EXPECT_FALSE(engine.preserves_setup(mark, 1.0));
  EXPECT_TRUE(engine.preserves_setup(mark, 0.0));
  engine.rollback(mark);
  EXPECT_FLOAT_EQ(engine.settled_slack(endpoint), 55 - 3 - 8 - 12);
  // The slack of a latch input is its own check, also after an edit behind the latch: an edit session has to agree with
  // an evaluation of the same wires.
  const auto behind = b.pin(end, "D");
  const auto slacks = [&](fast::Engine& timer) {
    return std::array{timer.wns(), timer.tns(), timer.endpoint_setup_slack(b.pin(low, "D")), timer.endpoint_setup_slack(behind)};
  };
  fast::Wire_model wire;
  wire.sink_delay_ps.assign(b.netlist->pins(), 0.f);
  wire.sink_delay_ps[behind] = 60.f;
  fast::Engine fresh(*b.netlist, c);
  fresh.set_wire(wire);
  fresh.evaluate();
  for (const bool defer : {false, true}) {
    engine.defer_required(defer);
    engine.set_net_wire(b.netlist->net_of(behind), std::array{0.f}, std::array{behind}, std::array{60.f}, std::array{0.f});
    EXPECT_EQ(slacks(engine), slacks(fresh)) << defer;
    // A relative floor never licenses turning a passing endpoint into a failure.
    EXPECT_FALSE(engine.preserves_setup(mark, 0, -100));
    const auto late = engine.mark();
    const auto slack = engine.endpoint_setup_slack(behind);
    ASSERT_LT(slack, 0);
    engine.set_net_wire(b.netlist->net_of(behind), std::array{0.f}, std::array{behind}, std::array{64.f}, std::array{0.f});
    EXPECT_FALSE(engine.preserves_setup(late, 0));
    EXPECT_FALSE(engine.preserves_setup(late, 0, slack - 3));
    EXPECT_TRUE(engine.preserves_setup(late, 0, slack - 5));
    engine.rollback(late);
    EXPECT_FLOAT_EQ(engine.endpoint_setup_slack(b.pin(low, "D")), 100 - 48 - 2);
    engine.rollback(mark);
    EXPECT_FLOAT_EQ(engine.settled_slack(endpoint), 55 - 3 - 8 - 12);
  }
}

TEST(FastEngine, LatchBehindClockInverterOpensOnTheOppositePhase) {
  // Two active-high latches, the second gated by the inverted clock: a master and a slave, never transparent together.
  const auto arc = [](std::string source, std::string kind, int delay) {
    return "timing() { related_pin : " + source + "; timing_type : " + kind + "; timing_sense : positive_unate; cell_rise(scalar) { values(\""
           + std::to_string(delay) + "\"); } cell_fall(scalar) { values(\"" + std::to_string(delay) + "\"); } } ";
  };
  Bench b({1}, "cell(HIGH) { latch(IQ,IQN) { enable : \"G\"; data_in : \"D\"; } pin(G) { direction : input; } pin(D) { direction : input; "
               "timing() { related_pin : G; timing_type : setup_falling; rise_constraint(scalar) { values(\"2\"); } "
               "fall_constraint(scalar) { values(\"2\"); } } } pin(Q) { direction : output; function : \"IQ\"; "
                   + arc("D", "combinational", 8) + arc("G", "rising_edge", 5) + "} }");
  const auto clk = b.netlist->add_input_port("clk");
  const auto a = b.cell("FF"), high = b.cell("HIGH"), inv = b.cell("INV"), low = b.cell("HIGH"), end = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(a, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(end, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(high, "G"));
  b.netlist->connect(b.port_pin(clk), b.pin(inv, "A"));
  b.link(inv, "Y", low, "G");
  b.link(a, "Q", high, "D");
  b.link(high, "Q", low, "D");
  b.link(low, "Q", end, "D");
  b.netlist->finalize();
  auto c = fast::read_constraints("create_clock -period 100 -waveform {0 45} [get_ports clk]", {}, *b.netlist);
  fast::Engine engine(*b.netlist, c);
  engine.evaluate();
  // The same numbers as an active-low latch on the true clock.
  EXPECT_FLOAT_EQ(engine.endpoint_setup_slack(b.pin(high, "D")), 45 - 40 - 2);
  EXPECT_FLOAT_EQ(engine.endpoint_setup_slack(b.pin(low, "D")), 100 - 48 - 2);
  EXPECT_FLOAT_EQ(engine.endpoint_setup_slack(b.pin(end, "D")), 55 - 3 - 8 - 12);
  EXPECT_FLOAT_EQ(engine.early_arrival(b.pin(low, "Q"), 0), 5);
}

TEST(FastEngine, RejectsMalformedPhaseAndRegisterGroupTables) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk");
  const auto ff = b.cell("NEGFF");
  b.netlist->connect(b.port_pin(clk), b.pin(ff, "CLK"));
  b.netlist->finalize();
  const auto valid = fast::read_constraints("create_clock -period 100 [get_ports clk]", {}, *b.netlist);
  auto broken = valid;
  broken.nominal_edges_ps.pop_back();
  EXPECT_THROW((fast::Engine(*b.netlist, broken)), std::invalid_argument);
  broken = valid;
  broken.falling_clocks.front() = valid.clocks.size();
  EXPECT_THROW((fast::Engine(*b.netlist, broken)), std::invalid_argument);
  broken = valid;
  broken.register_groups[b.pin(ff, "CLK")] = {valid.groups};
  EXPECT_THROW((fast::Engine(*b.netlist, broken)), std::invalid_argument);
}

TEST(FastEngine, OppositeEdgesUseTheDeclaredDutyCycle) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk");
  const auto rising = b.cell("FF"), falling = b.cell("NEGFF"), next = b.cell("FF");
  for (const auto cell : {rising, falling, next}) {
    b.netlist->connect(b.port_pin(clk), b.pin(cell, "CLK"));
  }
  b.link(rising, "Q", falling, "D");
  b.link(falling, "Q", next, "D");
  b.netlist->finalize();
  auto c = fast::read_constraints("create_clock -name clk -period 100 -waveform {5 40} [get_ports clk]", {}, *b.netlist);
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(b.pin(falling, "D")), 35 - 30 - 10);
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(b.pin(next, "D")), 65 - 30 - 10);
  EXPECT_FLOAT_EQ(timer.hold_slack(b.pin(next, "D")), 30 + 35 - 4);
  fast::Engine half(*b.netlist, single_clock(100));
  half.evaluate();
  EXPECT_FLOAT_EQ(half.endpoint_setup_slack(b.pin(next, "D")), 50 - 30 - 10);
}

TEST(FastEngine, FalsePathsAndWhatIsNotTimedAreReported) {
  Bench b({1.0});
  const auto d_in = b.netlist->add_input_port("d_in"), clk = b.netlist->add_input_port("clk");
  const auto ff1 = b.cell("FF"), ff2 = b.cell("FF"), neg = b.cell("NEGFF"), i1 = b.cell("INV");
  b.netlist->connect(b.port_pin(d_in), b.pin(ff1, "D"));
  for (const auto ff : {ff1, ff2, neg}) {
    b.netlist->connect(b.port_pin(clk), b.pin(ff, "CLK"));
  }
  b.link(ff1, "Q", i1, "A");
  b.link(i1, "Y", ff2, "D");
  b.netlist->finalize();

  fast::Engine plain(*b.netlist, single_clock(100));
  plain.evaluate();
  EXPECT_EQ(plain.report().endpoints, 2u);
  EXPECT_LT(plain.slack(b.pin(i1, "Y")), 1000.f);
  // A false path through the inverter's input: nothing arrives behind it and
  // the endpoint has no check.
  auto cut = single_clock(100);
  cut.cut_pins.push_back(b.pin(i1, "A"));
  fast::Engine cut_engine(*b.netlist, cut);
  cut_engine.evaluate();
  EXPECT_EQ(cut_engine.arrival(b.pin(i1, "Y"), 0, 0), -inf);
  EXPECT_EQ(cut_engine.arrival(b.pin(ff2, "D"), 0, 0), -inf);
  EXPECT_EQ(cut_engine.slack(b.pin(ff2, "D")), inf);
  EXPECT_EQ(cut_engine.report().endpoints, 1u);  // FF1.D remains

  auto excluded = single_clock(100);
  excluded.excluded_endpoints.push_back(b.pin(ff2, "D"));
  excluded.unsupported.push_back("set_false_path -from A -to B between data pins");
  fast::Engine excluded_engine(*b.netlist, excluded);
  excluded_engine.evaluate();
  EXPECT_EQ(excluded_engine.report().endpoints, 1u);
  EXPECT_NE(
      std::find(excluded_engine.report().unsupported.begin(), excluded_engine.report().unsupported.end(), "set_false_path -from A -to B between data pins"),
      excluded_engine.report().unsupported.end());

  // A flip-flop whose clock does not come from a clock port is not timed, and
  // is counted.
  Bench c({1.0});
  const auto clk2 = c.netlist->add_input_port("clk"), stray = c.netlist->add_input_port("stray");
  (void)clk2;
  const auto f = c.cell("FF");
  c.netlist->connect(c.port_pin(stray), c.pin(f, "CLK"));
  c.netlist->finalize();
  fast::Engine unclocked(*c.netlist, single_clock(100));
  unclocked.evaluate();
  EXPECT_EQ(unclocked.report().unclocked_flops, 1u);
  EXPECT_EQ(unclocked.report().endpoints, 0u);

  EXPECT_THROW(fast::Engine(*b.netlist,
                            [] {
                              fast::Constraints bad;
                              bad.clocks.push_back({"clk", "no_such_port", 100, 0, 0});
                              return bad;
                            }()),
               std::invalid_argument);
}

TEST(FastEngine, ACombinationalLoopIsCutAndListed) {
  Bench b({1.0});
  const auto clk = b.netlist->add_input_port("clk");
  (void)clk;
  const auto i1 = b.cell("INV"), i2 = b.cell("INV");
  b.link(i1, "Y", i2, "A");
  b.link(i2, "Y", i1, "A");
  b.netlist->finalize();
  // Two inverters in a ring are one loop: cut at one pin, and every pin is
  // still in the order.
  EXPECT_EQ(b.netlist->loop_pins().size(), 1u);
  EXPECT_EQ(b.netlist->order().size(), b.netlist->pins());
  fast::Engine engine(*b.netlist, single_clock(100));
  engine.evaluate();
  bool said = false;
  for (const auto& line : engine.report().unsupported) {
    said = said || line.find("combinational loop") != std::string::npos;
  }
  EXPECT_TRUE(said);
}

// A loop that branches takes more than one cut, and how many depends on the order of the cells. It is still one loop.
TEST(FastEngine, LoopsAreCountedApartFromTheirCuts) {
  Bench b({1.0});
  // Two gates that read each other twice, and a ring of two inverters. What they drive is no part of a loop.
  const auto x = b.cell("XOR2"), y = b.cell("XOR2"), i1 = b.cell("INV"), i2 = b.cell("INV"), after = b.cell("INV");
  b.link(x, "Y", y, "A");
  b.link(x, "Y", y, "B");
  b.link(y, "Y", x, "A");
  b.link(y, "Y", x, "B");
  b.link(i1, "Y", i2, "A");
  b.link(i2, "Y", i1, "A");
  b.link(i2, "Y", after, "A");
  b.netlist->finalize();
  EXPECT_EQ(b.netlist->loops(), 2u);
  EXPECT_GE(b.netlist->loop_pins().size(), b.netlist->loops());
}

// Whatever reads a loop waits for it as the loop does, but only a pin of the loop may be cut: a cut at a register behind
// it would drop the setup check of that register and leave the loop closed.
TEST(FastEngine, ARegisterBehindALoopKeepsItsSetupCheck) {
  Bench b({1.0});
  const auto clk = b.netlist->add_input_port("clk");
  // The registers and the logic behind the loop have the lowest pins.
  const auto capture = b.cell("FF"), after = b.cell("INV"), launch = b.cell("FF"), enter = b.cell("XOR2"), back = b.cell("INV");
  b.netlist->connect(b.port_pin(clk), b.pin(capture, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
  b.link(launch, "Q", enter, "A");
  b.link(back, "Y", enter, "B");
  b.link(enter, "Y", back, "A");
  b.link(enter, "Y", after, "A");
  b.link(after, "Y", capture, "D");
  b.netlist->finalize();
  ASSERT_EQ(b.netlist->loop_pins().size(), 1u);
  // The gate where the paths enter loses its feedback and keeps the path from the other register.
  EXPECT_EQ(b.netlist->loop_pins()[0], b.pin(enter, "Y"));
  EXPECT_EQ(b.netlist->order().size(), b.netlist->pins());
  fast::Engine engine(*b.netlist, single_clock(100));
  engine.evaluate();
  EXPECT_TRUE(std::isfinite(engine.endpoint_setup_slack(b.pin(capture, "D"))));
  EXPECT_GT(engine.arrival(b.pin(capture, "D"), 0, 0), engine.arrival(b.pin(launch, "Q"), 0, 0));
}

// A latch is not timed (its pins keep their seeds), so a feedback through it is no combinational loop: nothing is cut,
// and no cut can move with the order of the cells.
TEST(FastEngine, ALatchFeedbackIsNoCombinationalLoop) {
  auto text = library_text(1.0);
  text.insert(text.rfind('}'),
              "cell(LAT) { area : 10; latch(IQ, IQN) { enable : \"G\"; data_in : \"D\"; } "
              "pin(G) { direction : input; clock : true; capacitance : 1; } pin(D) { direction : input; capacitance : 1; } "
              "pin(Q) { direction : output; function : \"IQ\"; "
                  + fast::test::comb("D", "positive_unate", 20, 22, 1.0) + " } }\n");
  const auto library = lt::parse(text);
  const lt::Library* pointers[] = {&library};
  const std::string names[] = {"c0"};
  const auto types = fast::Cell_types::build(pointers, names);
  ASSERT_NE(types.find("LAT"), fast::no_index);
  ASSERT_TRUE(types.type(types.find("LAT")).latch);
  fast::Netlist netlist(types);
  const auto lat = netlist.add_cell(types.find("LAT")), inv = netlist.add_cell(types.find("INV"));
  netlist.connect(netlist.pin(lat, "Q"), netlist.pin(inv, "A"));
  netlist.connect(netlist.pin(inv, "Y"), netlist.pin(lat, "D"));
  netlist.finalize();
  EXPECT_TRUE(netlist.loop_pins().empty());
  EXPECT_EQ(netlist.order().size(), netlist.pins());
}

TEST(FastEngine, ElectricalLimitsAreCounted) {
  Bench b;
  const auto clk = b.netlist->add_input_port("clk");
  const auto ff1 = b.cell("FF"), ff2 = b.cell("FF"), i1 = b.cell("INV"), a = b.cell("INV"), c = b.cell("INV"), d = b.cell("INV");
  for (const auto ff : {ff1, ff2}) {
    b.netlist->connect(b.port_pin(clk), b.pin(ff, "CLK"));
  }
  b.link(ff1, "Q", i1, "A");
  b.link(i1, "Y", ff2, "D");
  // A fanout of three inverters (6 fF) on a driver with a 5 fF limit.
  b.link(ff1, "Q", a, "A");
  b.link(ff1, "Q", c, "A");
  b.link(ff1, "Q", d, "A");
  b.link(a, "Y", ff2, "D");  // a second driver for D: the first is kept
  b.netlist->finalize();
  EXPECT_FALSE(b.netlist->diagnostics().empty());
  // Drive 3 inverters from an inverter too.
  Bench e;
  const auto eclk = e.netlist->add_input_port("clk");
  const auto src = e.cell("INV"), l1 = e.cell("INV"), l2 = e.cell("INV"), l3 = e.cell("INV");
  const auto in = e.netlist->add_input_port("in");
  e.netlist->connect(e.port_pin(in), e.pin(src, "A"));
  e.link(src, "Y", l1, "A");
  e.link(src, "Y", l2, "A");
  e.link(src, "Y", l3, "A");
  (void)eclk;
  e.netlist->finalize();
  fast::Engine over(*e.netlist, single_clock(100));
  over.evaluate();
  EXPECT_EQ(over.report().capacitance_violations, 1u);
  EXPECT_NEAR(over.report().electrical_excess, (6.0 - 5.0) / 5.0, 1e-4);
  EXPECT_EQ(over.report().slew_violations, 0u);
  // The pin over its limit is listed: the driver of the loaded net, one limit,
  // the same excess.
  ASSERT_EQ(over.electrical_pins().size(), 1u);
  EXPECT_EQ(over.electrical_pins()[0].pin, e.pin(src, "Y"));
  EXPECT_EQ(over.electrical_pins()[0].count, 1u);
  EXPECT_NEAR(over.electrical_pins()[0].excess, 0.2f, 1e-4);

  // With a part of each limit to stay free it is over by more.
  fast::Options free_room;
  free_room.limit_margin = 0.25f;
  fast::Engine careful(*e.netlist, single_clock(100), free_room);
  careful.evaluate();
  EXPECT_EQ(careful.report().capacitance_violations, 1u);
  EXPECT_NEAR(careful.report().electrical_excess, (6.0 - 3.75) / 3.75, 1e-4);

  // The data pin of FF2 has a transition limit of 12: met on the fast corner,
  // not on the slow one.
  Bench f;
  const auto fclk = f.netlist->add_input_port("clk");
  const auto q = f.cell("FF"), inv_cell = f.cell("INV"), r = f.cell("FF");
  for (const auto ff : {q, r}) {
    f.netlist->connect(f.port_pin(fclk), f.pin(ff, "CLK"));
  }
  f.link(q, "Q", inv_cell, "A");
  f.link(inv_cell, "Y", r, "D");
  f.netlist->finalize();
  fast::Engine slew(*f.netlist, single_clock(1000));
  slew.evaluate();
  EXPECT_EQ(slew.report().slew_violations, 1u);
  ASSERT_EQ(slew.electrical_pins().size(), 1u);
  EXPECT_EQ(slew.electrical_pins()[0].pin, f.pin(r, "D"));
  EXPECT_GT(slew.slew(f.pin(r, "D"), 1, 0), 12.f);
  EXPECT_LT(slew.slew(f.pin(r, "D"), 0, 0), 12.f);
  fast::Options fast_only;
  fast_only.setup_corners = 1;  // only the fast corner is a setup corner: no violation
  fast::Engine only(*f.netlist, single_clock(1000), fast_only);
  only.evaluate();
  EXPECT_EQ(only.report().slew_violations, 0u);
  fast_only.limit_margin = 1 - slew.slew(f.pin(r, "D"), 0, 0) / 12.f + 0.01f;
  fast::Engine near(*f.netlist, single_clock(1000), fast_only);
  near.evaluate();
  EXPECT_EQ(near.report().slew_violations, 1u);
}

TEST(FastEngine, WireModelAddsLoadAndDelay) {
  Bench b({1.0});
  const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk"), out = b.netlist->add_output_port("out");
  (void)clk;
  const auto i1 = b.cell("INV");
  b.netlist->connect(b.port_pin(in), b.pin(i1, "A"));
  b.netlist->connect(b.pin(i1, "Y"), b.port_pin(out));
  b.netlist->finalize();
  auto constraints = single_clock(1000);
  constraints.outputs.push_back({"out", "", 0, 4});
  fast::Engine engine(*b.netlist, constraints);
  engine.evaluate();
  const S base = inv({0, 0, 0, 0}, 4, 1);
  EXPECT_NEAR(engine.arrival(b.port_pin(out), 0, 0), base.ar, 1e-3);

  // 6 fF of wire on the net of INV.Y and 3 ps of wire delay to the output port.
  fast::Wire_model wire;
  wire.net_cap_ff.assign(b.netlist->nets(), 0.f);
  wire.net_cap_ff[b.netlist->net_of(b.pin(i1, "Y"))] = 6.f;
  wire.sink_delay_ps.assign(b.netlist->pins(), 0.f);
  wire.sink_delay_ps[b.port_pin(out)] = 3.f;
  engine.set_wire(wire);
  engine.evaluate();
  const S wired = inv({0, 0, 0, 0}, 4 + 6, 1);
  EXPECT_NEAR(engine.arrival(b.pin(i1, "Y"), 0, 0), wired.ar, 1e-3);
  // The sink reads the driver ramp through one pole of the 3 ps Elmore delay (OpenSTA's dmp model): its
  // middle-threshold delay is at most the Elmore delay and close to it when the ramp is as slow as the wire.
  const float wire_part = engine.arrival(b.port_pin(out), 0, 0) - wired.ar;
  EXPECT_GT(wire_part, 0.8f * 3);
  EXPECT_LE(wire_part, 3.f + 1e-3f);
  EXPECT_NEAR(engine.slack(b.port_pin(out)), 1000 - std::max(wired.ar, wired.af) - wire_part, 0.2);

  // A long wire (Elmore 2 ns, far beyond the driver slew) carries the single-pole slew: the lower->upper
  // crossings of 1 - exp(-t/tau) are tau * ln((1 - lower) / (1 - upper)) apart (ln 4 for this library's 20/80%).
  wire.sink_delay_ps[b.port_pin(out)] = 2000.f;
  engine.set_wire(wire);
  engine.evaluate();
  const auto& m = b.netlist->types().slew_measure(0);
  const float pole_slew = 2000.f * std::log((1 - m.lower) / (1 - m.upper)) / m.derate;
  EXPECT_NEAR(engine.slew(b.port_pin(out), 0, 0), pole_slew, 0.05f * pole_slew);
  EXPECT_NEAR(engine.arrival(b.port_pin(out), 0, 0) - wired.ar, 2000.f * std::log(1 / (1 - m.middle)), 0.05f * 2000.f);
}

// A wire takes less than its time constant when the transition that enters it is short. The required time in front of the wire
// counts the same delay as the arrival behind it, so every pin of a single path has the slack of the path. Also for a solved wire,
// whose driver does not see all of it.
class FastEngineWires : public testing::TestWithParam<bool> {};
INSTANTIATE_TEST_SUITE_P(EstimatedAndSolved, FastEngineWires, testing::Bool());
TEST_P(FastEngineWires, PinsInFrontOfAWireHaveTheSlackBehindIt) {
  Bench b({1., 2.});
  const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk");
  const auto launch = b.cell("FF"), capture = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(capture, "CLK"));
  b.netlist->connect(b.port_pin(in), b.pin(launch, "D"));
  std::vector<uint32_t> gates, pins{b.pin(launch, "Q")};
  for (int i = 0; i < 4; ++i) {
    gates.push_back(b.cell("INV"));
    b.link(i ? gates[i - 1] : launch, i ? "Y" : "Q", gates[i], "A");
    pins.push_back(b.pin(gates[i], "A"));
    pins.push_back(b.pin(gates[i], "Y"));
  }
  b.link(gates.back(), "Y", capture, "D");
  pins.push_back(b.pin(capture, "D"));
  b.netlist->finalize();
  fast::Wire_model wire;
  wire.net_cap_ff.assign(b.netlist->nets() * 2, 0.f);
  wire.sink_delay_ps.assign(b.netlist->pins() * 2, 0.f);
  const auto reader = b.pin(gates[2], "A");
  const auto net = b.netlist->net_of(reader);
  for (size_t k = 0; k < 2; ++k) {
    wire.net_cap_ff[net * 2 + k] = 5.f;
    wire.sink_delay_ps[reader * 2 + k] = 400.f;
  }
  if (GetParam()) {
    wire.near_cap_ff.assign(b.netlist->nets() * 2, 0.f);
    wire.far_res_kohm.assign(b.netlist->nets() * 2, 0.f);
    for (size_t k = 0; k < 2; ++k) {
      wire.near_cap_ff[net * 2 + k] = 1.f;
      wire.far_res_kohm[net * 2 + k] = 400.f / (5 + 2 - 1);
    }
  }
  fast::Engine engine(*b.netlist, single_clock(300));
  engine.set_wire(wire);
  engine.evaluate();
  const auto on_the_path = [&](const std::string& when) {
    const auto passed = engine.arrival(reader, 1, 0) - engine.arrival(b.pin(gates[1], "Y"), 1, 0);
    EXPECT_LT(passed, .9f * engine.wire_delay(reader, 1)) << when << ": the wire is slow against the transition, or the test shows nothing";
    for (const auto pin : pins) {
      EXPECT_NEAR(engine.slack(pin), engine.wns(), 1e-3) << when << ", pin " << pin;
    }
  };
  on_the_path("evaluated");
  const auto start = engine.mark();
  const std::array near{2.f, 3.f}, far{90.f, 60.f};
  const std::vector none{0.f, 0.f};
  engine.set_net_wire(net, std::vector{8.f, 16.f}, std::vector{reader}, std::vector{700.f, 900.f}, none, {}, {near, far, {}});
  engine.settle();
  on_the_path("after a change of that wire");
  const auto feed = b.netlist->net_of(b.pin(gates[1], "A"));  // another transition enters the wire
  engine.set_net_wire(feed, std::vector{20.f, 40.f}, std::vector{b.pin(gates[1], "A")}, std::vector{5.f, 9.f}, none);
  engine.settle();
  on_the_path("after a change in front of the driver");
  engine.rollback(start);
  engine.settle();
  on_the_path("rolled back");
}

// The resistance of a long wire hides a part of the load from the gate in front of it (pi_response.hpp). The limits of the cell count
// all of it.
TEST(FastEngine, TheDriverOfALongWireSeesAPartOfItsLoad) {
  Bench b({1.0});
  auto& nl = *b.netlist;
  const auto in = nl.add_input_port("in"), driven = nl.add_input_port("driven");
  nl.add_input_port("clk");
  const auto gate = b.cell("INV"), other = b.cell("INV");
  std::vector<uint32_t> nets, readers, drivers{b.pin(gate, "Y"), b.port_pin(driven)};
  nl.connect(b.port_pin(in), b.pin(gate, "A"));
  for (const auto driver : drivers) {
    readers.push_back(b.port_pin(nl.add_output_port("out" + std::to_string(readers.size()))));
    nl.connect(driver, readers.back());
  }
  nl.connect(b.port_pin(in), b.pin(other, "A"));
  nl.finalize();
  auto constraints = single_clock(1000);
  constraints.outputs = {
      {"out0", "", 0, 4},
      {"out1", "", 0, 4}
  };
  // The cell of the gate also drives the second port, from an input that switches at once.
  constraints.inputs.push_back({"driven", "clk", 0, 0});
  constraints.inputs.back().drive_type = b.types.find("INV");
  constraints.inputs.back().drive_pin = b.types.find_pin(b.types.find("INV"), "Y");
  // 2 fF of wire at the driver, and 3 kohm in front of 4 fF and the load of the port.
  fast::Wire_model wire;
  wire.net_cap_ff.assign(nl.nets(), 0.f);
  wire.sink_delay_ps.assign(nl.pins(), 0.f);
  for (size_t i = 0; i < 2; ++i) {
    nets.push_back(nl.net_of(drivers[i]));
    wire.net_cap_ff[nets[i]] = 2 + 4;
    wire.sink_delay_ps[readers[i]] = 3 * (4 + 4);
  }
  fast::Engine lumped(nl, constraints), engine(nl, constraints);
  lumped.set_wire(wire);
  lumped.evaluate();
  wire.near_cap_ff.assign(nl.nets(), 0.f);
  wire.far_res_kohm.assign(nl.nets(), 0.f);
  for (const auto net : nets) {
    wire.near_cap_ff[net] = 2;
    wire.far_res_kohm[net] = 3;
  }
  engine.set_wire(wire);
  engine.evaluate();
  const auto& m = b.types.slew_measure(0);
  const auto& response = fast::Pi_response::of(m.lower, m.middle, m.upper, m.derate);
  for (unsigned t = 0; t < 2; ++t) {
    const float base = t ? 15 : 10, slew = t ? 6 : 5;
    const fast::Pi_load load{10, 2, 3};
    const auto seen = response.gate(load, [&](float c) { return base + 2 * c; }, [&](float c) { return slew + .2f * c; });
    EXPECT_GT(seen.load_ff, 2);
    EXPECT_LT(seen.load_ff, 9.5f);
    const auto [way, behind] = response.reader(load, (slew + .2f * seen.load_ff) * seen.stretch, 24);
    for (const bool early : {false, true}) {
      const auto arrival = [&](const fast::Engine& e, uint32_t pin) { return early ? e.early_arrival(pin, t) : e.arrival(pin, 0, t); };
      EXPECT_NEAR(arrival(lumped, drivers[0]), base + 2 * 10, 1e-3);
      EXPECT_NEAR(arrival(engine, drivers[0]), base + 2 * seen.load_ff, 1e-3);
      EXPECT_NEAR(arrival(engine, readers[0]) - arrival(engine, drivers[0]), way, 1e-3);
      // A driving cell adds what its load costs.
      EXPECT_NEAR(arrival(lumped, drivers[1]), 2 * 10, 1e-3);
      EXPECT_NEAR(arrival(engine, drivers[1]), 2 * seen.load_ff, 1e-3);
    }
    EXPECT_NEAR(engine.slew(drivers[0], 0, t), (slew + .2f * seen.load_ff) * seen.stretch, 1e-3);
    EXPECT_NEAR(engine.slew(drivers[1], 0, t), (slew + .2f * seen.load_ff) * seen.stretch, 1e-3);
    EXPECT_NEAR(engine.slew(readers[0], 0, t), behind, 1e-3);
  }
  EXPECT_FLOAT_EQ(engine.wire_delay(readers[0], 0), 24) << "the Elmore delay";
  EXPECT_FLOAT_EQ(engine.net_load_ff(nets[0], 0), 10);
  EXPECT_EQ(engine.pin_electrical(drivers[0]).count, lumped.pin_electrical(drivers[0]).count);
  EXPECT_GT(engine.pin_electrical(drivers[0]).count, 0u);
}

// The early edge of the clock and of the data charges the smallest pins, right behind the gate and behind the resistance of the wire. It
// is the edge of a design whose pins always have that capacitance.
TEST(FastEngine, EarlyEdgesChargeTheSmallestPinsThroughTheWireToo) {
  struct Net {
    Bench b;
    std::unique_ptr<fast::Engine> engine;
    uint32_t launch, capture, data;
    // `pin_ff`: the largest capacitance of the extra pin, the smallest one is 2 fF less.
    Net(const char* pin, float pin_ff, bool ranges) : b({1}, std::string{"cell(LOAD) { pin(A) { direction : input; "} + pin + " } }") {
      auto& nl = *b.netlist;
      const auto clk = nl.add_input_port("clk");
      const auto root = b.cell("BUF"), first = b.cell("FF"), second = b.cell("FF"), gate = b.cell("INV");
      nl.connect(b.port_pin(clk), b.pin(root, "A"));
      b.link(root, "Y", first, "CLK");
      b.link(root, "Y", second, "CLK");
      b.link(root, "Y", b.cell("LOAD"), "A");
      b.link(first, "Q", gate, "A");
      b.link(gate, "Y", second, "D");
      b.link(gate, "Y", b.cell("LOAD"), "A");
      nl.finalize();
      launch = b.pin(first, "CLK");
      capture = b.pin(second, "CLK");
      data = b.pin(second, "D");
      // 1 fF at the driver, and 3 kohm in front of 1 fF and the pins.
      fast::Wire_model wire;
      for (auto* per_net : {&wire.net_cap_ff, &wire.near_cap_ff, &wire.far_res_kohm}) {
        per_net->assign(nl.nets(), 0.f);
      }
      wire.sink_delay_ps.assign(nl.pins(), 0.f);
      wire.sink_spread_ps.assign(ranges ? nl.pins() : 0, 0.f);
      for (const auto driver : {b.pin(root, "Y"), b.pin(gate, "Y")}) {
        const auto net = nl.net_of(driver);
        wire.net_cap_ff[net] = 2;
        wire.near_cap_ff[net] = 1;
        wire.far_res_kohm[net] = 3;
        for (const auto sink : nl.sinks_of(net)) {
          wire.sink_delay_ps[sink] = 3 * (1 + pin_ff + (driver == b.pin(root, "Y") ? 2 : 1));
          if (ranges) {
            wire.sink_spread_ps[sink] = 3 * 2;
          }
        }
      }
      auto constraints = single_clock(200);
      constraints.clocks[0].propagated = true;
      engine = std::make_unique<fast::Engine>(nl, constraints);
      engine->set_wire(std::move(wire));
      engine->evaluate();
    }
  };
  const Net real("rise_capacitance : 6; rise_capacitance_range(4, 6); fall_capacitance : 6; fall_capacitance_range(4, 6);", 6, true);
  const Net least("capacitance : 4;", 4, false), most("capacitance : 6;", 6, false);
  EXPECT_TRUE(real.b.types.pin_ranges());
  EXPECT_FALSE(least.b.types.pin_ranges());
  for (unsigned t = 0; t < 2; ++t) {
    for (const auto pin : {real.launch, real.capture}) {
      const auto early = real.engine->clock_edge(pin, 0, t, true), late = real.engine->clock_edge(pin, 0, t, false);
      EXPECT_NEAR(early.arrival, least.engine->clock_edge(pin, 0, t, true).arrival, 1e-3);
      EXPECT_NEAR(early.slew, least.engine->clock_edge(pin, 0, t, true).slew, 1e-3);
      EXPECT_FLOAT_EQ(late.arrival, most.engine->clock_edge(pin, 0, t, false).arrival);
      EXPECT_GT(late.arrival - early.arrival, 2 * 2) << "the gate would make less than this alone, and so would the wire";
    }
    EXPECT_NEAR(real.engine->early_arrival(real.data, t), least.engine->early_arrival(real.data, t), 1e-3);
    EXPECT_FLOAT_EQ(real.engine->arrival(real.data, 0, t), most.engine->arrival(real.data, 0, t));
  }
  EXPECT_FLOAT_EQ(real.engine->wire_delay(real.data, 0), 3 * (1 + 6 + 1));
  EXPECT_FLOAT_EQ(real.engine->wire_delay(real.data, 0, true), 3 * (1 + 4 + 1));
}

TEST(FastEngine, InputPortNetWithoutSlewSeesTheElmoreDelay) {
  // An input port without a transition drives with slew 0: every sink of its net sees slew 0 and the Elmore delay.
  Bench b({1.0});
  const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk"), out = b.netlist->add_output_port("out");
  (void)clk;
  const auto i1 = b.cell("INV");
  b.netlist->connect(b.port_pin(in), b.pin(i1, "A"));
  b.netlist->connect(b.pin(i1, "Y"), b.port_pin(out));
  b.netlist->finalize();
  auto constraints = single_clock(1000);
  constraints.outputs.push_back({"out", "", 0, 4});
  fast::Wire_model wire;
  wire.net_cap_ff.assign(b.netlist->nets(), 0.f);
  wire.sink_delay_ps.assign(b.netlist->pins(), 0.f);
  wire.sink_delay_ps[b.pin(i1, "A")] = 40.f;
  fast::Engine plain(*b.netlist, constraints);
  plain.set_wire(wire);
  plain.evaluate();
  EXPECT_EQ(plain.slew(b.pin(i1, "A"), 0, 0), 0.f);
  EXPECT_NEAR(plain.arrival(b.pin(i1, "A"), 0, 0), 40.f, 1e-3);
}

TEST(FastEngine, DepthMarginShrinksWithTheLogicDepth) {
  Bench b({1.0});
  const auto clk = b.netlist->add_input_port("clk");
  const auto ff1 = b.cell("FF"), ff2 = b.cell("FF"), i1 = b.cell("INV");
  for (const auto ff : {ff1, ff2}) {
    b.netlist->connect(b.port_pin(clk), b.pin(ff, "CLK"));
  }
  b.link(ff1, "Q", i1, "A");
  b.link(i1, "Y", ff2, "D");
  b.netlist->finalize();
  const double period = 200;
  fast::Engine plain(*b.netlist, single_clock(period));
  plain.evaluate();
  fast::Options margin;
  margin.depth_margin = {0.10f};
  fast::Engine margined(*b.netlist, single_clock(period), margin);
  margined.evaluate();
  const auto d = b.pin(ff2, "D");
  // Depth at the data pin: clock to output counts 1, the inverter 1.
  EXPECT_EQ(plain.depth(d, 0, 0), 2);
  const S at = inv(flop_q(1), 1, 1);
  const double expected_rise = period - 10 - 0.10 * at.ar / std::sqrt(2.0);
  EXPECT_NEAR(margined.required(d, 0, 0), expected_rise, 1e-2);
  EXPECT_LT(margined.report().wns_ps, plain.report().wns_ps);
}

TEST(FastEngine, PublishedClockDriversExcludeSiblingDataLogic) {
  Bench b({1.0});
  const auto clk = b.netlist->add_input_port("clk");
  const auto clock_buf = b.cell("BUF"), data_buf = b.cell("BUF"), reg = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(clock_buf, "A"));
  b.netlist->connect(b.port_pin(clk), b.pin(data_buf, "A"));
  b.link(clock_buf, "Y", reg, "CLK");
  b.link(data_buf, "Y", reg, "D");
  b.netlist->publish_clock_driver(b.port_pin(clk));
  b.netlist->publish_clock_driver(b.pin(clock_buf, "Y"));
  b.netlist->finalize();
  fast::Engine engine(*b.netlist, single_clock(100));
  engine.evaluate();
  EXPECT_TRUE(engine.clock_network(b.pin(clock_buf, "A")));
  EXPECT_TRUE(engine.clock_network(b.pin(reg, "CLK")));
  EXPECT_FALSE(engine.clock_network(b.pin(data_buf, "A")));
  EXPECT_FALSE(engine.clock_network(b.pin(data_buf, "Y")));
}
TEST(FastEngine, PublishedTrunksCanBeSeparatedByCascadedGatesWithLiveEnables) {
  Bench b({1}, fixed_delay_gate());
  const auto clk = b.netlist->add_input_port("clk"), en = b.netlist->add_input_port("en");
  const auto before = b.cell("BUF"), first = b.cell("ORC"), second = b.cell("ORC"), after = b.cell("BUF"), capture = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(before, "A"));
  b.link(before, "Y", first, "A");
  b.link(first, "Y", second, "A");
  b.link(second, "Y", after, "A");
  b.link(after, "Y", capture, "CLK");
  b.netlist->connect(b.port_pin(en), b.pin(first, "B"));
  b.netlist->connect(b.port_pin(en), b.pin(second, "B"));
  b.netlist->connect(b.port_pin(en), b.pin(capture, "D"));
  b.netlist->publish_clock_driver(b.port_pin(clk));
  b.netlist->publish_clock_driver(b.pin(before, "Y"));
  b.netlist->publish_clock_driver(b.pin(second, "Y"));
  b.netlist->publish_clock_driver(b.pin(after, "Y"));
  b.netlist->finalize();
  auto constraints = single_clock(200);
  constraints.clocks.front().propagated = true;
  fast::Engine timer(*b.netlist, constraints);
  timer.evaluate();
  EXPECT_FALSE(timer.clock_network(b.pin(first, "B")));
  EXPECT_FALSE(timer.clock_network(b.pin(second, "B")));
  EXPECT_EQ(timer.report().unclocked_flops, 0u);
  EXPECT_TRUE(timer.propagated_clock_sink(b.pin(capture, "CLK")));
  EXPECT_TRUE(std::isfinite(timer.endpoint_setup_slack(b.pin(capture,"D"))));
}

TEST(FastEngine, CompoundClockSelectorBetweenPublishedBranchesPreservesBothEdges) {
  using fast::test::comb;
  const auto selector
      = "cell(SELECT_BRANCH) { area : 1; pin(A) { direction : input; capacitance : 1; } "
        "pin(B) { direction : input; capacitance : 1; } pin(C) { direction : input; capacitance : 1; } "
        "pin(Y) { direction : output; function : \"!(A*B+C)\"; "
        + comb("A", "negative_unate", 10, 15, 1) + comb("B", "negative_unate", 10, 15, 1) + comb("C", "negative_unate", 10, 15, 1) + " } }";
  Bench b({1}, selector);
  const auto clk = b.netlist->add_input_port("clk"), en = b.netlist->add_input_port("en"), other = b.netlist->add_input_port("other");
  const auto trunk = b.cell("BUF"), select = b.cell("SELECT_BRANCH"), invert = b.cell("INV"), branch = b.cell("BUF");
  const auto data = b.cell("BUF"), capture = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(trunk, "A"));
  b.netlist->connect(b.port_pin(en), b.pin(select, "B"));
  b.netlist->connect(b.port_pin(other), b.pin(select, "C"));
  b.link(trunk, "Y", select, "A");
  b.link(select, "Y", invert, "A");
  b.link(invert, "Y", branch, "A");
  b.link(branch, "Y", capture, "CLK");
  b.netlist->connect(b.port_pin(en), b.pin(data, "A"));
  b.link(data, "Y", capture, "D");
  b.netlist->publish_clock_driver(b.port_pin(clk));
  b.netlist->publish_clock_driver(b.pin(trunk, "Y"));
  b.netlist->publish_clock_driver(b.pin(branch, "Y"));
  b.netlist->finalize();
  auto constraints = single_clock(200);
  constraints.clocks.front().propagated = true;
  fast::Engine timer(*b.netlist, constraints);
  timer.evaluate();
  EXPECT_TRUE(timer.clock_network(b.pin(select, "A")));
  EXPECT_FALSE(timer.clock_network(b.pin(select, "B")));
  EXPECT_FALSE(timer.clock_network(b.pin(select, "C")));
  EXPECT_FALSE(timer.clock_network(b.pin(data, "Y")));
  EXPECT_EQ(timer.report().unclocked_flops, 0u);
  ASSERT_TRUE(timer.propagated_clock_sink(b.pin(capture, "CLK")));
  for (unsigned edge : {0u, 1u}) {
    const auto input = timer.clock_edge(b.pin(select, "A"), 0, edge, true).arrival;
    EXPECT_GT(timer.clock_edge(b.pin(capture, "CLK"), 0, edge, true).arrival, input);
  }
  EXPECT_TRUE(std::isfinite(timer.endpoint_setup_slack(b.pin(capture, "D"))));
}

TEST(FastEngine, UnpublishedClockBridgePreservesSkewAndLeavesDataAlone) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk");
  const auto bridge = b.cell("BUF"), trunk = b.cell("BUF"), data = b.cell("BUF"), capture = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(bridge, "A"));
  b.netlist->connect(b.port_pin(clk), b.pin(data, "A"));
  b.link(bridge, "Y", trunk, "A");
  b.link(trunk, "Y", capture, "CLK");
  const auto launch = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
  b.link(data, "Y", launch, "D");
  b.link(launch, "Q", capture, "D");
  b.netlist->publish_clock_driver(b.port_pin(clk));
  b.netlist->publish_clock_driver(b.pin(trunk, "Y"));
  b.netlist->finalize();
  auto constraints = single_clock(200);
  constraints.clocks.front().propagated = true;
  fast::Engine timer(*b.netlist, constraints);
  timer.evaluate();
  EXPECT_FALSE(timer.clock_network(b.pin(data, "Y")));
  EXPECT_EQ(timer.report().unclocked_flops, 0u);
  EXPECT_TRUE(timer.propagated_clock_sink(b.pin(capture, "CLK")));
  const auto middle = timer.clock_edge(b.pin(trunk, "A"), 0, 0, true).arrival;
  EXPECT_GT(middle, 0);
  EXPECT_GT(timer.clock_edge(b.pin(capture, "CLK"), 0, 0, true).arrival, middle);
  EXPECT_TRUE(std::isfinite(timer.endpoint_setup_slack(b.pin(capture, "D"))));
  EXPECT_TRUE(std::isfinite(timer.hold_slack(b.pin(capture, "D"))));
}

TEST(FastEngine, ClockGatesAndClocksThroughBuffersAreIdeal) {
  Bench b({1.0});
  const auto clk = b.netlist->add_input_port("clk");
  const auto buffer = b.cell("BUF"), ff1 = b.cell("FF"), ff2 = b.cell("FF"), i1 = b.cell("INV");
  b.netlist->connect(b.port_pin(clk), b.pin(buffer, "A"));
  b.link(buffer, "Y", ff1, "CLK");
  b.link(buffer, "Y", ff2, "CLK");
  b.link(ff1, "Q", i1, "A");
  b.link(i1, "Y", ff2, "D");
  b.netlist->finalize();
  fast::Engine engine(*b.netlist, single_clock(100));
  engine.evaluate();
  // The clock is ideal: the buffer is in the clock network and adds nothing to
  // the launch time.
  EXPECT_EQ(engine.arrival(b.pin(buffer, "Y"), 0, 0), -inf);
  EXPECT_NEAR(engine.arrival(b.pin(ff1, "Q"), 0, 1), 40, 1e-3);
  EXPECT_EQ(engine.report().endpoints, 1u);
}

// ---- Edit sessions
// ---------------------------------------------------------------------------------------

namespace {
// A deterministic layered design: `width` inputs and flops feed `layers` layers
// of INV / INV2 / XOR2 / BUF gates, and the last layer is captured by flops and
// by output ports. Cell types are chosen by `type_of`.
struct Layered {
  Bench bench;
  std::vector<uint32_t> gates;                    // the cells that can be resized (INV, INV2, XOR2, XOR2B)
  std::vector<std::vector<uint32_t>> gate_sinks;  // the pins each gate output drives, for wire edits
  uint32_t state = 12345;
  uint32_t next() { return state = state * 1664525u + 1013904223u; }
  explicit Layered(std::vector<double> scales = {1.0, 2.0}) : bench(std::move(scales)) {}
};

// Builds the design in `b` and returns the gates. `variant` swaps the type of
// one gate by index (or none).
struct Design_result {
  std::vector<uint32_t> gates;
  uint32_t first_output = 0;
  std::vector<uint32_t> nets_driver_cells;
};

Design_result build_layered(Bench& b, uint32_t seed, int swapped_gate, size_t width = 8, size_t layers = 5, bool clock_tree = false) {
  uint32_t state = seed;
  const auto next = [&] { return state = state * 1664525u + 1013904223u; };
  const auto clk = b.netlist->add_input_port("clk");
  std::array<uint32_t, 2> clocks{b.port_pin(clk), b.port_pin(clk)};  // every other flop is on the second one
  if (clock_tree) {
    for (auto& leaf : clocks) {
      const auto buffer = b.cell("BUF");
      b.netlist->connect(b.port_pin(clk), b.pin(buffer, "A"));
      leaf = b.pin(buffer, "Y");
    }
  }
  std::vector<uint32_t> level;  // driver pins of the current level
  for (size_t i = 0; i < width; ++i) {
    level.push_back(b.port_pin(b.netlist->add_input_port("in" + std::to_string(i))));
  }
  for (size_t i = 0; i < width; ++i) {
    const auto ff = b.cell("FF");
    b.netlist->connect(clocks[i % 2], b.pin(ff, "CLK"));
    b.netlist->connect(level[i], b.pin(ff, "D"));  // captures an input, launches into the logic
    level.push_back(b.pin(ff, "Q"));
  }
  Design_result result;
  for (size_t layer = 0; layer < layers; ++layer) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < width; ++i) {
      const bool two = next() % 3 == 0;
      const int index = static_cast<int>(result.gates.size());
      const bool swap = index == swapped_gate;
      const char* type = two ? (swap ? "XOR2B" : "XOR2") : (swap ? "INV2" : "INV");
      const auto cell = b.cell(type);
      b.netlist->connect(level[next() % level.size()], b.pin(cell, "A"));
      if (two) {
        b.netlist->connect(level[next() % level.size()], b.pin(cell, "B"));
      }
      result.gates.push_back(cell);
      out.push_back(b.pin(cell, "Y"));
    }
    level = out;
  }
  for (size_t i = 0; i < width; ++i) {
    const auto ff = b.cell("FF");
    b.netlist->connect(clocks[i % 2], b.pin(ff, "CLK"));
    b.netlist->connect(level[i], b.pin(ff, "D"));
    const auto out = b.netlist->add_output_port("out" + std::to_string(i));
    b.netlist->connect(level[(i + 3) % level.size()], b.port_pin(out));
  }
  b.netlist->finalize();
  return result;
}

fast::Constraints layered_constraints() {
  auto c = single_clock(400);
  for (size_t i = 0; i < 8; ++i) {
    c.outputs.push_back({"out" + std::to_string(i), "", 5, 3});
  }
  return c;
}

// All of the engine's late setup state, compared pin by pin.
void expect_same_state(const fast::Engine& a, const fast::Engine& b, size_t pins, const char* what) {
  for (uint32_t p = 0; p < pins; ++p) {
    for (size_t k = 0; k < 2; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        ASSERT_EQ(a.arrival(p, k, t), b.arrival(p, k, t)) << what << " arrival pin " << p;
        ASSERT_EQ(a.slew(p, k, t), b.slew(p, k, t)) << what << " slew pin " << p;
        ASSERT_EQ(a.required(p, k, t), b.required(p, k, t)) << what << " required pin " << p;
        ASSERT_EQ(a.depth(p, k, t), b.depth(p, k, t)) << what << " depth pin " << p;
      }
    }
  }
}
}  // namespace

TEST(FastEngineEdits, ResizeAgreesWithAFullEvaluationAndRollsBackExactly) {
  for (uint32_t seed : {1u, 7u, 99u}) {
    Bench base;
    const auto design = build_layered(base, seed, -1);
    fast::Engine engine(*base.netlist, layered_constraints());
    engine.evaluate();
    // A copy of the base state to compare the rollback with.
    Bench pristine;
    build_layered(pristine, seed, -1);
    fast::Engine reference_base(*pristine.netlist, layered_constraints());
    reference_base.evaluate();
    const size_t pins = base.netlist->pins();
    const float wns0 = engine.report().wns_ps, tns0 = engine.report().tns_ps;

    ASSERT_GT(engine.endpoint_pins().size(), 8u);
    ASSERT_TRUE(std::isfinite(wns0));
    size_t moved = 0;
    const auto start = engine.mark();
    // Revisit the first edit with the table cache warm after unrelated resizes and rollbacks.
    for (const int gate : {3, 17, 22, 38, 3}) {
      // The edited design built from scratch.
      Bench edited;
      build_layered(edited, seed, gate);
      fast::Engine fresh(*edited.netlist, layered_constraints());
      fresh.evaluate();
      const auto cell = design.gates[gate];
      const auto old_type = base.netlist->type_of(cell);
      const bool is_xor = base.types.type(old_type).name == "XOR2";
      const auto new_type = base.types.find(is_xor ? "XOR2B" : "INV2");
      const auto m = engine.mark();
      engine.resize_cell(cell, new_type);
      EXPECT_NEAR(engine.wns(), fresh.report().wns_ps, 1e-3) << "seed " << seed << " gate " << gate;
      for (uint32_t p = 0; p < pins; ++p) {
        if (engine.arrival(p, 0, 0) != reference_base.arrival(p, 0, 0) || engine.required(p, 0, 1) != reference_base.required(p, 0, 1)) {
          ++moved;
          break;
        }
      }
      EXPECT_NEAR(engine.tns(), fresh.report().tns_ps, 1e-2);
      expect_same_state(engine, fresh, pins, "after resize");
      engine.rollback(m);
      expect_same_state(engine, reference_base, pins, "after rollback");
      EXPECT_EQ(base.netlist->type_of(cell), old_type);
      EXPECT_NEAR(engine.wns(), wns0, 1e-4);
      EXPECT_NEAR(engine.tns(), tns0, 1e-3);
    }
    EXPECT_GT(moved, 0u) << "no edit changed the timing: the test would prove nothing";
    // Several edits in a row, then everything undone in one rollback.
    for (const int gate : {3, 17, 22}) {
      const auto cell = design.gates[gate];
      const bool is_xor = base.types.type(base.netlist->type_of(cell)).name == "XOR2";
      engine.resize_cell(cell, base.types.find(is_xor ? "XOR2B" : "INV2"));
    }
    (void)engine.wns();
    engine.rollback(start);
    expect_same_state(engine, reference_base, pins, "after the full rollback");
    engine.end_edits();
    expect_same_state(engine, reference_base, pins, "after end_edits");
  }
}

// An adder can give the delay of one output from another one. An edit of the net of that one has to reach both.
TEST(FastEngineEdits, AnOutputBehindAnotherOneOfItsCellFollowsItsNet) {
  const auto half = "cell(HALF) { area : 9; pin(A) { direction : input; capacitance : 2; } pin(C) { direction : output; function : \"!A\"; "
                    + fast::test::comb("A", "negative_unate", 10, 12, 1) + " } pin(S) { direction : output; function : \"A\"; "
                    + fast::test::comb("C", "negative_unate", 8, 9, 1) + " } }";
  const auto build = [](Bench& b, const char* type) {
    const auto clk = b.netlist->add_input_port("clk");
    const auto launch = b.cell("FF"), adder = b.cell("HALF"), reader = b.cell(type), carry = b.cell("FF"), sum = b.cell("FF");
    for (const auto ff : {launch, carry, sum}) {
      b.netlist->connect(b.port_pin(clk), b.pin(ff, "CLK"));
    }
    b.link(launch, "Q", adder, "A");
    b.link(adder, "C", reader, "A");
    b.link(reader, "Y", carry, "D");
    b.link(adder, "S", sum, "D");
    b.netlist->finalize();
    return reader;
  };
  Bench base({1, 2}, half), other({1, 2}, half);
  const auto reader = build(base, "INV");
  build(other, "INV2");
  fast::Engine engine(*base.netlist, single_clock(100)), fresh(*other.netlist, single_clock(100));
  engine.evaluate();
  fresh.evaluate();
  const auto mark = engine.mark();
  engine.resize_cell(reader, base.types.find("INV2"));
  engine.settle();
  expect_same_state(engine, fresh, base.netlist->pins(), "behind the other output");
  EXPECT_NEAR(engine.tns(), fresh.report().tns_ps, 1e-3);
  engine.rollback(mark);
}

// The early and the late arrival of a clock tree differ, and a check gets back what its launch and its capture have in common. So a path behind
// the latest one can decide it: its edits have to reach the check although no arrival on the way moves.
TEST(FastEngineEdits, AClockTreeCreditsEveryEditedPathThatCanWinACheck) {
  auto constraints = layered_constraints();
  constraints.clocks[0].propagated = true;
  constraints.clock_derates.cell = {.5f, 1.5f};
  unsigned moved = 0;  // checks with another requirement for the same arrival
  for (uint32_t seed : {1u, 7u, 99u, 1234u}) {
    SCOPED_TRACE(seed);
    Bench base;
    const auto design = build_layered(base, seed, -1, 8, 5, true);
    fast::Engine engine(*base.netlist, constraints);
    engine.evaluate();
    for (int gate = 0; gate < static_cast<int>(design.gates.size()); ++gate) {
      SCOPED_TRACE(gate);
      Bench edited;
      build_layered(edited, seed, gate, 8, 5, true);
      fast::Engine fresh(*edited.netlist, constraints);
      fresh.evaluate();
      const auto mark = engine.mark();
      std::vector<std::pair<float, float>> checks;
      for (const auto pin : engine.endpoint_pins()) {
        checks.emplace_back(engine.arrival(pin, 0, 0), engine.required(pin, 0, 0));
      }
      const auto cell = design.gates[gate];
      const bool two = base.types.type(base.netlist->type_of(cell)).name == "XOR2";
      engine.resize_cell(cell, base.types.find(two ? "XOR2B" : "INV2"));
      engine.settle();
      expect_same_state(engine, fresh, base.netlist->pins(), "behind a clock tree");
      ASSERT_FLOAT_EQ(engine.wns(), fresh.report().wns_ps);
      auto check = checks.begin();
      for (const auto pin : engine.endpoint_pins()) {
        moved += engine.arrival(pin, 0, 0) == check->first && engine.required(pin, 0, 0) != check->second;
        ++check;
      }
      engine.rollback(mark);
    }
  }
  EXPECT_GT(moved, 0u) << "no edit moved a credit alone: the test would prove nothing";
}

// A path that is further behind than any clock can give back decides no check: an edit of it ends where it meets the latest one.
TEST(FastEngineEdits, AnEditFarBehindTheLatestPathStopsWhereTheyMeet) {
  constexpr unsigned kBehind = 100;  // gates after that point
  const auto build = [](Bench& b, const char* type) {
    const auto clk = b.netlist->add_input_port("clk");
    const auto leaf = b.cell("BUF"), late = b.cell("FF"), early = b.cell("FF"), capture = b.cell("FF"), edited = b.cell(type), beside = b.cell("XOR2"),
               join = b.cell("XOR2");
    b.netlist->connect(b.port_pin(clk), b.pin(leaf, "A"));
    for (const auto ff : {late, early, capture}) {
      b.link(leaf, "Y", ff, "CLK");
    }
    const auto chain = [&](uint32_t from, const char* out, unsigned gates) {
      for (unsigned i = 0; i < gates; ++i) {
        const auto next = b.cell("BUF");
        b.link(from, out, next, "A");
        from = next;
        out = "Y";
      }
      return from;
    };
    b.link(chain(late, "Q", 20), "Y", join, "A");
    b.link(early, "Q", edited, "A");
    b.link(edited, "Y", beside, "B");
    b.link(chain(early, "Q", 5), "Y", beside, "A");
    b.link(beside, "Y", join, "B");
    b.link(chain(join, "Y", kBehind), "Y", capture, "D");
    b.netlist->finalize();
    return edited;
  };
  auto constraints = single_clock(1000);
  constraints.clocks[0].propagated = true;
  constraints.clock_derates.cell = {.5f, 1.5f};
  Bench base, other;
  const auto edited = build(base, "INV");
  build(other, "INV2");
  fast::Engine engine(*base.netlist, constraints), fresh(*other.netlist, constraints);
  engine.evaluate();
  fresh.evaluate();
  const auto mark = engine.mark();
  const auto work = engine.edit_work();
  engine.resize_cell(edited, base.types.find("INV2"));
  EXPECT_FLOAT_EQ(engine.wns(), fresh.report().wns_ps);
  engine.settle();
  EXPECT_LT(engine.edit_work() - work, kBehind);
  expect_same_state(engine, fresh, base.netlist->pins(), "far behind");
  engine.rollback(mark);
}

namespace {
uint32_t inverter_chain(Bench& b, const char* first_type = "INV", const char* second_type = "INV") {
  const auto clk = b.netlist->add_input_port("clk");
  const auto start = b.cell("FF"), first = b.cell(first_type), second = b.cell(second_type), end = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(start, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(end, "CLK"));
  b.link(start, "Q", first, "A");
  b.link(first, "Y", second, "A");
  b.link(second, "Y", end, "D");
  b.netlist->finalize();
  return b.pin(first, "Y");
}
}  // namespace

TEST(FastEngineEdits, AReplicaStartsFromTheStateAndGoesItsOwnWay) {
  for (uint32_t seed : {1u, 7u, 99u}) {
    Bench base, twin, pristine;
    const auto design = build_layered(base, seed, -1);
    build_layered(twin, seed, -1);
    build_layered(pristine, seed, -1);
    fast::Engine engine(*base.netlist, layered_constraints());
    fast::Engine reference(*pristine.netlist, layered_constraints());
    engine.evaluate();
    reference.evaluate();
    const size_t pins = base.netlist->pins();
    const auto resize = [&](Bench& bench, fast::Engine& e, int gate) {
      const auto cell = design.gates[gate];
      const auto& name = bench.types.type(bench.netlist->type_of(cell)).name;
      e.resize_cell(cell, bench.types.find(name == "XOR2" ? "XOR2B" : "INV2"));
    };
    const auto start = engine.mark();
    resize(base, engine, 3);
    EXPECT_THROW((void)engine.replica(*twin.netlist), std::logic_error);  // the edit is only in the first netlist
    engine.rollback(start);

    const auto replica = engine.replica(*twin.netlist);
    expect_same_state(*replica, reference, pins, "new replica");
    for (const int gate : {3, 17, 22}) {
      resize(twin, *replica, gate);
      resize(pristine, reference, gate);
    }
    (void)replica->mark();
    (void)reference.mark();
    expect_same_state(*replica, reference, pins, "edited replica");
    Bench untouched;
    build_layered(untouched, seed, -1);
    fast::Engine before(*untouched.netlist, layered_constraints());
    before.evaluate();
    expect_same_state(engine, before, pins, "original next to an edited replica");
    EXPECT_NE(base.netlist->type_of(design.gates[3]), twin.netlist->type_of(design.gates[3]));
  }
}

TEST(FastEngineEdits, SquashKeepsTheStateAndTheWayBack) {
  for (uint32_t seed : {1u, 7u, 99u}) {
    Bench base, twin, pristine;
    const auto design = build_layered(base, seed, -1);
    build_layered(twin, seed, -1);
    build_layered(pristine, seed, -1);
    fast::Engine engine(*base.netlist, layered_constraints());
    fast::Engine plain(*twin.netlist, layered_constraints());
    fast::Engine reference(*pristine.netlist, layered_constraints());
    engine.evaluate();
    plain.evaluate();
    reference.evaluate();
    const size_t pins = base.netlist->pins();
    // Each gate goes back and forth between its two types: the same values are stored again and again.
    const auto toggle = [&](Bench& bench, fast::Engine& e, int gate) {
      const auto cell = design.gates[gate];
      const auto& name = bench.types.type(bench.netlist->type_of(cell)).name;
      const char* next = name == "XOR2" ? "XOR2B" : name == "XOR2B" ? "XOR2" : name == "INV" ? "INV2" : "INV";
      e.resize_cell(cell, bench.types.find(next));
    };
    const auto start = engine.mark();
    const auto plain_start = plain.mark();
    for (int round = 0; round < 7; ++round) {
      for (const int gate : {3, 17, 22, 38, 5}) {
        toggle(base, engine, gate);
        toggle(twin, plain, gate);
      }
      if (round == 2 || round == 5) {
        const auto before = engine.mark() - start;
        engine.squash(start);
        EXPECT_LT(engine.journaled() - start, before) << "seed " << seed << ": nothing was stored twice";
        (void)plain.mark();
        expect_same_state(engine, plain, pins, "after squash");
      }
    }
    (void)engine.mark();
    (void)plain.mark();
    expect_same_state(engine, plain, pins, "edits after squash");
    EXPECT_LT(engine.journaled(), plain.journaled());
    engine.rollback(start);
    plain.rollback(plain_start);
    expect_same_state(engine, reference, pins, "rollback after squash");
    expect_same_state(plain, reference, pins, "plain rollback");
    for (const int gate : {3, 17, 22, 38, 5}) {
      EXPECT_EQ(base.netlist->type_of(design.gates[gate]), pristine.netlist->type_of(design.gates[gate]));
    }
    engine.end_edits();
    expect_same_state(engine, reference, pins, "after end_edits");
  }
}

TEST(FastEngineEdits, ArrivalOnlyWakeupPreservesSlewAndHonorsSimultaneousResize) {
  for (bool both : {false, true}) {
    Bench a, b;
    const auto driver = inverter_chain(a);
    inverter_chain(b, "INV2", both ? "INV2" : "INV");
    fast::Engine trial(*a.netlist, single_clock(400)), fresh(*b.netlist, single_clock(400));
    trial.evaluate();
    fresh.evaluate();
    const auto before = trial.arrival(driver, 0, 0);
    const auto slew = trial.slew(driver, 0, 0);
    const auto mark = trial.mark();
    {
      fast::Engine::Edit_group batch(trial);
      trial.resize_cell(a.netlist->cell_of(driver), a.types.find("INV2"));
      if (both) {
        const auto sink = a.netlist->sinks_of(a.netlist->net_of(driver)).front();
        trial.resize_cell(a.netlist->cell_of(sink), a.types.find("INV2"));
      }
    }
    trial.settle();
    if (!both) {
      ASSERT_NE(trial.arrival(driver, 0, 0), before);
      ASSERT_EQ(trial.slew(driver, 0, 0), slew);
    }
    expect_same_state(trial, fresh, a.netlist->pins(), "arrival-only wakeup");
    trial.rollback(mark);
    EXPECT_EQ(trial.arrival(driver, 0, 0), before);
    EXPECT_EQ(trial.slew(driver, 0, 0), slew);
  }
}

TEST(FastEngineEdits, ElectricalProbeStopsAtDriverAndResumesOrRollsBack) {
  Bench a, other;
  const auto driver = inverter_chain(a);
  ASSERT_EQ(driver, inverter_chain(other));
  fast::Engine eager(*a.netlist, single_clock(400)), lazy(*other.netlist, single_clock(400));
  eager.evaluate();
  lazy.evaluate();
  lazy.defer_required(true);
  const auto net = a.netlist->net_of(driver);
  ASSERT_NE(net, fast::no_index);
  const auto sink = a.netlist->sinks_of(net).front();
  const auto prior = lazy.arrival(sink, 0, 0);
  ASSERT_TRUE(std::isfinite(prior));
  for (bool resume : {false, true}) {
    const auto m = eager.mark(), n = lazy.mark();
    const auto edit = [&](fast::Engine& engine) {
      engine.set_net_wire(net, std::array{20.f, 40.f}, std::array{sink}, std::array{40.f, 80.f}, std::array{6.f, 12.f});
    };
    edit(eager);
    {
      fast::Engine::Edit_group batch(lazy);
      edit(lazy);
    }
    eager.settle();
    const auto expected = eager.pin_electrical(driver);
    ASSERT_GT(expected.count, 0);
    ASSERT_NE(eager.arrival(sink, 0, 0), prior);
    const auto before_probe = lazy.edit_work();
    for (int i = 0; i < 2; ++i) {
      const auto actual = lazy.trial_electrical(driver);
      EXPECT_EQ(actual.count, expected.count);
      EXPECT_EQ(actual.excess, expected.excess);
      EXPECT_EQ(lazy.arrival(sink, 0, 0), prior);
    }
    if (resume) {
      EXPECT_EQ(lazy.trial_electrical(sink).excess, eager.pin_electrical(sink).excess);
      EXPECT_EQ(lazy.wns(), eager.wns());
      EXPECT_EQ(lazy.tns(), eager.tns());
      lazy.settle();
      expect_same_state(lazy, eager, a.netlist->pins(), "resumed");
    }
    const auto cost = lazy.edit_work();
    EXPECT_GT(cost, before_probe);
    lazy.rollback(n);
    EXPECT_GE(lazy.edit_work(), cost);
    eager.rollback(m);
    lazy.settle();
    expect_same_state(lazy, eager, a.netlist->pins(), "rolled back");
  }
}

// With deferred required times every slack query answers the same, a refused edit leaves nothing behind, and the next
// mark holds the complete state.
TEST(FastEngineEdits, DeferredRequiredTimesAgreeWithEagerOnes) {
  for (uint32_t seed : {1u, 7u, 99u}) {
    Bench a, d;
    const auto design = build_layered(a, seed, -1);
    build_layered(d, seed, -1);
    fast::Engine eager(*a.netlist, layered_constraints()), lazy(*d.netlist, layered_constraints());
    eager.evaluate();
    lazy.evaluate();
    lazy.defer_required(true);
    const size_t pins = a.netlist->pins();
    bool stale = false;
    size_t step = 0;
    for (const int gate : {3, 17, 22, 38, 5, 30, 11}) {
      const auto cell = design.gates[gate];
      const bool is_xor = a.types.type(a.netlist->type_of(cell)).name == "XOR2";
      const auto type = a.types.find(is_xor ? "XOR2B" : "INV2");
      const auto m = eager.mark(), n = lazy.mark();
      expect_same_state(lazy, eager, pins, "at a mark");
      eager.resize_cell(cell, type);
      lazy.resize_cell(cell, type);
      ASSERT_EQ(lazy.wns(), eager.wns());
      ASSERT_EQ(lazy.tns(), eager.tns());
      ASSERT_EQ(lazy.tns_below(40), eager.tns_below(40));
      ASSERT_EQ(lazy.preserves_setup(n, 0.1), eager.preserves_setup(m, 0.1));
      ASSERT_EQ(lazy.failing_endpoints(1e6f), eager.failing_endpoints(1e6f));
      for (uint32_t p = 0; p < pins; ++p) {
        stale = stale || lazy.required(p, 0, 0) != eager.required(p, 0, 0);
      }
      if (++step % 3 != 0) {
        eager.rollback(m);
        lazy.rollback(n);
      }
    }
    lazy.settle();
    expect_same_state(lazy, eager, pins, "after settle");
    EXPECT_TRUE(stale) << "nothing was deferred: the test would prove nothing";
  }
}

namespace {
// in -> flop -> first -> driver -> six inverters, each into a flop. The net of the driver is a virtual buffer tree
// (fanout 2, repeaters).
struct Fanout_design {
  uint32_t first = 0, driver = 0, net = 0;
  std::vector<uint32_t> sinks, loads;  // the inverter inputs on the tree, and the nets the inverters drive
};
Fanout_design build_fanout(Bench& b, const char* driver, const char* first = "INV", unsigned stages = 0) {
  const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk");
  const auto launch = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
  b.netlist->connect(b.port_pin(in), b.pin(launch, "D"));
  Fanout_design d;
  d.first = b.cell(first);
  d.driver = b.cell(driver);
  b.link(launch, "Q", d.first, "A");
  auto previous = d.first;
  for (unsigned i = 0; i < stages; ++i) {
    const auto buffer = b.cell("BUF");
    b.link(previous, "Y", buffer, "A");
    previous = buffer;
  }
  b.link(previous, "Y", d.driver, "A");
  std::vector<uint32_t> outputs;
  for (int i = 0; i < 6; ++i) {
    const auto inv = b.cell("INV"), ff = b.cell("FF");
    b.netlist->connect(b.port_pin(clk), b.pin(ff, "CLK"));
    b.link(d.driver, "Y", inv, "A");
    b.link(inv, "Y", ff, "D");
    d.sinks.push_back(b.pin(inv, "A"));
    outputs.push_back(b.pin(inv, "Y"));
  }
  b.netlist->finalize();
  d.net = b.netlist->net_of(b.pin(d.driver, "Y"));
  for (const auto pin : outputs) {
    d.loads.push_back(b.netlist->net_of(pin));
  }
  return d;
}
// 12 fF of wire on the tree's net and 4..9 ps of direct wire delay to its sinks.
fast::Wire_model fanout_wire(const Bench& b, const Fanout_design& d, std::vector<uint32_t> strengths = {}) {
  const size_t C = b.scales.size();
  fast::Wire_model wire;
  wire.net_cap_ff.assign(b.netlist->nets() * C, 0.f);
  wire.sink_delay_ps.assign(b.netlist->pins() * C, 0.f);
  wire.sink_slew_ps.assign(b.netlist->pins() * C, 0.f);
  for (size_t k = 0; k < C; ++k) {
    wire.net_cap_ff[d.net * C + k] = 12.f;
    for (size_t i = 0; i < d.sinks.size(); ++i) {
      wire.sink_delay_ps[d.sinks[i] * C + k] = 4.f + static_cast<float>(i);
    }
  }
  wire.net_virtual.assign(b.netlist->nets(), {});
  wire.net_virtual[d.net] = {b.types.find("BUF"), 2, true};
  wire.virtual_strengths = std::move(strengths);
  return wire;
}
}  // namespace

TEST(FastEngine, InvertingEntryNeedsTwoCompleteLevels) {
  using Entry = fast::Wire_model::Virtual_tree::Entry;
  Bench b({1., 2.},
          "cell(FASTINV) { area : 1; pin(A) { direction : input; capacitance : 1; } "
          "pin(Y) { direction : output; function : \"!A\"; "
              + fast::test::comb("A", "negative_unate", 1, 2, 1) + " } }");
  const auto d = build_fanout(b, "BUF");
  const auto inv = b.types.find("FASTINV");
  ASSERT_NE(inv, fast::no_index);
  for (auto entry : {Entry::paired, Entry::plain}) {
    for (auto width : {2u, 3u, 6u}) {
      auto wire = fanout_wire(b, d);
      wire.net_virtual[d.net] = {b.types.find("BUF"), width, true, 1, entry};
      wire.virtual_fanout.resize(b.types.types());
      wire.virtual_inverters.push_back(inv);
      fast::Engine engine(*b.netlist, single_clock(400));
      engine.set_wire(std::move(wire));
      engine.evaluate();
      const auto plan = engine.planned_tree(d.net);
      EXPECT_EQ(plan.buffer == inv, entry == Entry::paired && width == 3);
      if (plan.buffer == inv) {
        EXPECT_FALSE(plan.packed);
        EXPECT_FALSE(plan.isolated);
        EXPECT_EQ(engine.virtual_buffer_count(), 3u);
      }
    }
  }
}

TEST(FastEngine, PackedBranchRespectsPinWireAndTransitionLimits) {
  for (const auto& [limits, expected] : std::vector<std::pair<std::string, unsigned>>{
           {                     "", 6},
           {"max_capacitance : 13;", 3},
           {  "max_transition : 8;", 2}
  }) {
    Bench b({1., 2.},
            "cell(BUFL) { area : 4; pin(A) { direction : input; capacitance : 3; } "
            "pin(Y) { direction : output; function : \"A\"; "
                + limits + fast::test::comb("A", "positive_unate", 20, 22, 1) + " } }");
    const auto d = build_fanout(b, "BUF");
    auto wire = fanout_wire(b, d);
    wire.net_virtual[d.net].buffer_type = b.types.find("BUFL");
    fast::Engine engine(*b.netlist, single_clock(400));
    engine.set_wire(std::move(wire));
    engine.evaluate();
    ASSERT_EQ(engine.planned_tree(d.net).branch, 2u);
    // Each stage gets 4 fF of wire. A branch of three 3 fF loads fits
    // exactly under 13 fF. A tight transition limit forbids widening.
    EXPECT_EQ(engine.packed_branch_limit(d.net, 6), expected);
    EXPECT_EQ(engine.packed_branch_limit(d.net, 2), 2u);
    EXPECT_EQ(engine.planned_tree(d.net).branch, 2u);
  }
}

TEST(FastEngineEdits, ArrivalOnlyReusesTreeDelayUntilAReplan) {
  Bench base, changed;
  const auto d = build_fanout(base, "INV", "INV", 12);
  const auto edit = build_fanout(changed, "INV", "INV2", 12);
  fast::Engine engine(*base.netlist, single_clock(400)), fresh(*changed.netlist, single_clock(400));
  engine.set_wire(fanout_wire(base, d));
  fresh.set_wire(fanout_wire(changed, edit));
  engine.evaluate();
  fresh.evaluate();
  const auto mark = engine.mark();
  engine.resize_cell(d.first, base.types.find("INV2"));
  engine.settle();
  EXPECT_GT(engine.tree_work().reused, 0u);
  EXPECT_EQ(engine.tree_work().lookups, 0u);
  expect_same_state(engine, fresh, base.netlist->pins(), "only arrival changed");
  engine.rollback(mark);
  engine.replan_edited_trees(true);
  engine.resize_cell(d.driver, base.types.find("INV2"));
  engine.settle();
  EXPECT_GT(engine.tree_work().misses, 0u);
  EXPECT_GT(engine.tree_work().lookups, 0u);
  const auto calls = engine.tree_work().lookups;
  engine.rollback(mark);
  EXPECT_EQ(engine.tree_work().lookups, calls);
  const auto hits = engine.tree_work().stage_hits;
  engine.resize_cell(d.driver, base.types.find("INV2"));
  engine.settle();
  EXPECT_GT(engine.tree_work().stage_hits, hits);
  EXPECT_EQ(engine.tree_work().lookups, calls);
  engine.rollback(mark);
}

TEST(FastEngineEdits, RepeatedTreeLoadsMatchFreshTimingAcrossEdits) {
  Bench base, changed, pristine;
  const auto setup = [](Bench& b, fast::Engine& engine, const Fanout_design& d) {
    auto wire = fanout_wire(b, d);
    for (size_t i = 0; i < d.sinks.size(); ++i) {
      for (size_t k = 0; k < b.scales.size(); ++k) {
        wire.sink_delay_ps[d.sinks[i] * b.scales.size() + k] = i < 4 ? 6.f : 9.f;
      }
    }
    engine.set_wire(std::move(wire));
    engine.evaluate();
  };
  const auto d = build_fanout(base, "INV", "BUF");
  const auto edit = build_fanout(changed, "INV", "INV");
  const auto orig = build_fanout(pristine, "INV", "BUF");
  fast::Engine engine(*base.netlist, single_clock(400));
  fast::Engine fresh(*changed.netlist, single_clock(400));
  fast::Engine reference(*pristine.netlist, single_clock(400));
  setup(base, engine, d);
  setup(changed, fresh, edit);
  setup(pristine, reference, orig);
  ASSERT_GT(engine.virtual_tree_nets(), 0u);
  const auto mark = engine.mark();
  engine.resize_cell(d.first, base.types.find("INV"), true);
  engine.settle();
  expect_same_state(engine, fresh, base.netlist->pins(), "shared tree loads");
  engine.rollback(mark);
  expect_same_state(engine, reference, base.netlist->pins(), "restored tree loads");
}

TEST(FastEngineEdits, UnaryPolarityChangeRetimesBothEdgesAndRollsBack) {
  Bench base, edited, pristine;
  const auto d = build_fanout(base, "BUF");
  build_fanout(edited, "INV");
  build_fanout(pristine, "BUF");
  fast::Engine engine(*base.netlist, single_clock(400));
  fast::Engine fresh(*edited.netlist, single_clock(400));
  fast::Engine reference(*pristine.netlist, single_clock(400));
  engine.evaluate();
  fresh.evaluate();
  reference.evaluate();
  const auto inv = base.types.find("INV");
  EXPECT_THROW(engine.resize_cell(d.driver, inv), std::invalid_argument);
  const auto mark = engine.mark();
  engine.resize_cell(d.driver, inv, true);
  engine.settle();
  expect_same_state(engine, fresh, base.netlist->pins(), "after polarity change");
  engine.rollback(mark);
  expect_same_state(engine, reference, base.netlist->pins(), "after polarity rollback");
}

// The requirement of a virtual tree's driver reads the delays its sinks' arrivals used. A wire on the net into the
// driver changes the driver's slew, so every one of those delays: the session must agree with a fresh evaluation
// and roll back exactly.
TEST(FastEngineEdits, VirtualTreeDelaysFollowTheDriverSlewAndRollBack) {
  Bench base, pristine;
  const auto d = build_fanout(base, "INV");
  fast::Engine engine(*base.netlist, single_clock(400));
  engine.set_wire(fanout_wire(base, d));
  engine.evaluate();
  const auto same = build_fanout(pristine, "INV");
  fast::Engine reference(*pristine.netlist, single_clock(400));
  reference.set_wire(fanout_wire(pristine, same));
  reference.evaluate();
  const size_t pins = base.netlist->pins();
  // The driver sees the first level of the tree (two buffer inputs and a third of the wire), not six pins and 12 fF.
  EXPECT_FLOAT_EQ(engine.net_load_ff(d.net, 0), 2 * 3 + 4);
  const float direct = engine.arrival(base.pin(d.driver, "Y"), 0, 0) + 9;
  EXPECT_GT(engine.arrival(d.sinks.back(), 0, 0), direct);  // two buffer levels on the way
  // One engine with `cap` and `delay` on a net with a single sink, evaluated from scratch.
  const auto fresh_with = [&](uint32_t net, const std::vector<float>& cap, const std::vector<float>& delay) {
    auto wire = fanout_wire(pristine, same);
    const auto sink = pristine.netlist->sinks_of(net).front();
    for (size_t k = 0; k < 2; ++k) {
      wire.net_cap_ff[net * 2 + k] = cap[k];
      wire.sink_delay_ps[sink * 2 + k] = delay[k];
    }
    auto fresh = std::make_unique<fast::Engine>(*pristine.netlist, single_clock(400));
    fresh->set_wire(std::move(wire));
    fresh->evaluate();
    return fresh;
  };
  const auto edit = [&](uint32_t net, const std::vector<float>& cap, const std::vector<float>& delay) {
    const std::vector<uint32_t> sinks(base.netlist->sinks_of(net).begin(), base.netlist->sinks_of(net).end());
    const std::vector<float> slew{0, 0};
    engine.set_net_wire(net, cap, sinks, delay, slew);
  };
  const auto feed = base.netlist->net_of(base.pin(d.first, "Y"));
  const auto slow = fresh_with(feed, {40, 80}, {6, 12});
  const auto out = base.pin(d.driver, "Y");
  ASSERT_NE(slow->slew(out, 0, 0), reference.slew(out, 0, 0)) << "the edit must change the driver's slew";
  ASSERT_NE(slow->arrival(d.sinks.front(), 0, 0) - slow->arrival(out, 0, 0), reference.arrival(d.sinks.front(), 0, 0) - reference.arrival(out, 0, 0));
  const auto m = engine.mark();
  edit(feed, {40, 80}, {6, 12});
  EXPECT_NEAR(engine.wns(), slow->report().wns_ps, 1e-3);
  expect_same_state(engine, *slow, pins, "after the wire into the driver");
  engine.rollback(m);
  expect_same_state(engine, reference, pins, "after rollback");
  // An edit below one sink moves that sink's requirement only: the driver's follows through the tree delays of all
  // six, which must be the ones of this state and not of the edit that was rolled back.
  const auto loaded = fresh_with(d.loads[4], {20, 40}, {3, 6});
  const auto second = engine.mark();
  edit(d.loads[4], {20, 40}, {3, 6});
  EXPECT_NEAR(engine.wns(), loaded->report().wns_ps, 1e-3);
  expect_same_state(engine, *loaded, pins, "after the edit below a sink");
  engine.rollback(second);
  expect_same_state(engine, reference, pins, "after the second rollback");
  engine.end_edits();
  expect_same_state(engine, reference, pins, "after end_edits");
}

TEST(FastEngine, VirtualTreeChargesOverloadedDriversBelowTheFanoutLimit) {
  for (const auto* driver : {"INV", "BUF"}) {
    Bench b;
    const auto d = build_fanout(b, driver);
    auto wire = fanout_wire(b, d);
    wire.net_virtual[d.net].fanout = 16;
    fast::Engine engine(*b.netlist, single_clock(400));
    engine.set_wire(std::move(wire));
    engine.evaluate();
    // Six 2 fF pins plus 12 fF of wire exceed INV's 5 fF limit. BUF has no such limit. INV then drives two buffers of 3 fF
    // and half of the wire.
    const bool overloaded = std::string_view(driver) == "INV";
    EXPECT_EQ(engine.timed_as_tree(d.net), overloaded);
    EXPECT_EQ(engine.virtual_buffer_count(), overloaded ? 2u : 0u);
    EXPECT_DOUBLE_EQ(engine.virtual_buffer_area(), overloaded ? 8. : 0.);
    EXPECT_FLOAT_EQ(engine.net_load_ff(d.net, 0), overloaded ? 12.f : 24.f);
  }
}

// A long wire with planned repeaters takes as long as the same wire with those repeaters in it: each one drives its own part of
// the wire, and what the resistance of that part charges follows the same sharing as any other net. To many readers the chain
// widens at its end, and the buffers of a stage share their part.
TEST(FastEngine, PlannedRepeatersTakeTheTimeOfRealOnes) {
  struct Part {
    uint32_t net = 0;
    float metal = 0;                // its share of the wire
    std::vector<uint32_t> readers;  // the pins at its end
  };
  // The parts of the wire: the one of the source first, and in the order of the stages the one to reader 0 is the first of each.
  const auto build = [](Bench& b, const fast::Virtual_tree& tree) {
    const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk");
    const auto launch = b.cell("FF"), first = b.cell("INV");
    b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
    b.netlist->connect(b.port_pin(in), b.pin(launch, "D"));
    b.link(launch, "Q", first, "A");
    std::vector<uint32_t> stage{b.cell("BUF")}, outputs;
    b.link(first, "Y", stage.front(), "A");
    std::vector<Part> parts;
    for (size_t j = 0; j <= tree.levels; ++j) {
      const bool last = j == tree.levels;
      const auto base = parts.size(), drivers = stage.size(), each = static_cast<size_t>(j ? tree.branch : tree.sinks);
      for (const auto cell : stage) {
        outputs.push_back(b.pin(cell, "Y"));
        parts.push_back({0, 1.f / static_cast<float>((tree.levels + 1) * drivers), {}});
      }
      std::vector<uint32_t> next;
      for (size_t i = 0; i < static_cast<size_t>(last ? tree.sinks : tree.drivers(j + 1)); ++i) {
        next.push_back(b.cell(last ? "INV" : "BUF"));
        b.link(stage[i / each], "Y", next.back(), "A");
        parts[base + i / each].readers.push_back(b.pin(next.back(), "A"));
      }
      stage = std::move(next);
    }
    b.netlist->finalize();
    for (size_t i = 0; i < parts.size(); ++i) {
      parts[i].net = b.netlist->net_of(outputs[i]);
    }
    return parts;
  };
  const auto time = [](Bench& b, const std::vector<Part>& parts, size_t stages, float kohm, float metal_ff, bool planned) {
    fast::Wire_model wire;
    wire.net_cap_ff.assign(b.netlist->nets(), 0.f);
    wire.sink_delay_ps.assign(b.netlist->pins(), 0.f);
    wire.sink_slew_ps.assign(b.netlist->pins(), 0.f);
    wire.sink_res_kohm.assign(b.netlist->pins(), 0.f);
    for (const auto& part : parts) {
      wire.net_cap_ff[part.net] = metal_ff * part.metal;
      for (const auto pin : part.readers) {
        wire.sink_res_kohm[pin] = kohm / static_cast<float>(stages);
      }
    }
    if (planned) {
      wire.net_virtual.assign(b.netlist->nets(), {});
      wire.net_virtual[parts.front().net] = {b.types.find("BUF"), 16, true};
    }
    auto engine = std::make_unique<fast::Engine>(*b.netlist, single_clock(10000));
    engine->set_wire(std::move(wire));
    engine->evaluate();
    return engine;
  };
  for (const size_t readers : {1, 6, 100, 900}) {
    size_t longest = 0;
    for (const float length : {5.f, 12.f, 40.f, 150.f, 400.f}) {
      Bench plan({1.0}), real({1.0});
      const auto wire = build(plan, {static_cast<double>(readers), 1, 0});
      const auto planned = time(plan, wire, 1, length, 10 * length, true);
      ASSERT_TRUE(planned->timed_as_tree(wire.front().net)) << readers << " readers, length " << length;
      fast::Virtual_tree tree{static_cast<double>(readers), static_cast<double>(planned->planned_tree(wire.front().net).branch), 1};
      while (tree.buffers() < planned->virtual_buffer_count()) {
        ++tree.levels;
      }
      ASSERT_EQ(tree.buffers(), planned->virtual_buffer_count());
      longest = std::max(longest, tree.levels);
      const auto parts = build(real, tree);
      const auto built = time(real, parts, tree.levels + 1, length, 10 * length, false);
      const auto last = parts[parts.size() - static_cast<size_t>(tree.drivers(tree.levels))].readers.front();
      const float expected = built->arrival(last, 0, 0);
      EXPECT_NEAR(planned->arrival(wire.front().readers.front(), 0, 0), expected, .01f * expected)
          << readers << " readers, length " << length << ", " << tree.levels << " stages of " << tree.branch;
    }
    EXPECT_GT(longest, 20u);  // far beyond the stages that are kept one by one
  }
}

// Deadline order keeps the late sink of a tree on the driver, where the realization leaves it. It changes nothing
// when every sink meets its requirement, and it never makes a passing sink fail.
TEST(FastEngine, VirtualTreeKeepsTheLateSinkOnTheRoot) {
  using fast::test::linear;
  const std::string quick
      = "cell(QUICK) { area : 9; pin(A) { direction : input; capacitance : 1; } pin(Y) { direction : output; function : \"A\"; "
        "timing() { related_pin : A; timing_sense : positive_unate; "
        + linear("cell_rise", 5, .1, 1) + linear("cell_fall", 5, .1, 1) + linear("rise_transition", 5, .1, 1) + linear("fall_transition", 5, .1, 1)
        + " } } }\n";
  // `way`: of the wire to the late sink. Most of the load is metal then, and the driver and the tree are quick.
  const auto evaluate = [](Bench& b, Fanout_design& d, float period, bool deadline, float way = 0) {
    d = build_fanout(b, way > 0 ? "QUICK" : "BUF");
    const size_t C = b.scales.size();
    auto wire = fanout_wire(b, d, way > 0 ? std::vector<uint32_t>{b.types.find("QUICK")} : std::vector<uint32_t>{});
    wire.virtual_order = deadline ? fast::Tree_order::slots : fast::Tree_order::balanced;
    wire.net_virtual[d.net].fanout = 4;  // two branches, and room for two sinks next to them
    const auto late = b.netlist->sinks_of(d.loads[3]).front();
    for (size_t k = 0; k < C; ++k) {
      wire.sink_delay_ps[late * C + k] = 60.f;
      if (way > 0) {
        wire.net_cap_ff[d.net * C + k] = 200.f;
        wire.sink_delay_ps[d.sinks[3] * C + k] = way;
      }
    }
    auto engine = std::make_unique<fast::Engine>(*b.netlist, single_clock(period));
    engine->set_wire(std::move(wire));
    engine->evaluate();
    return engine;
  };
  constexpr float relaxed = 10000;
  Bench wide, tight, ordered, same;
  Fanout_design d, e;
  const float spare = evaluate(wide, d, relaxed, false)->report().wns_ps;
  ASSERT_GT(spare, 0);
  const float period = relaxed - spare - 5;  // the late path misses by 5 ps in the balanced tree
  const auto balanced = evaluate(tight, d, period, false);
  const auto kept = evaluate(ordered, e, period, true);
  EXPECT_NEAR(balanced->report().wns_ps, -5, 0.01);
  EXPECT_EQ(balanced->virtual_kept_sinks(), 0u);
  EXPECT_EQ(kept->virtual_kept_sinks(), 1u);
  EXPECT_TRUE(kept->timed_as_tree(e.net));
  EXPECT_LT(kept->arrival(e.sinks[3], 0, 0), balanced->arrival(d.sinks[3], 0, 0));
  EXPECT_GT(kept->report().wns_ps, balanced->report().wns_ps);
  for (size_t i = 0; i < e.sinks.size(); ++i) {
    if (balanced->slack(d.sinks[i]) >= 0) {
      EXPECT_GE(kept->slack(e.sinks[i]), 0) << i;
    }
  }
  const auto meets = evaluate(same, e, relaxed, true);
  EXPECT_EQ(meets->virtual_kept_sinks(), 0u);
  EXPECT_FLOAT_EQ(meets->report().wns_ps, spare);
  // On the root a reader has its whole wire behind the driver alone. The order counts that wire, so it never loses time.
  for (const float way : {60.f, 120.f, 240.f}) {
    Bench far_wide({1.0}, quick), far_tight({1.0}, quick), far_ordered({1.0}, quick);
    const float at_least = evaluate(far_wide, d, relaxed, false, way)->report().wns_ps;
    const auto divided = evaluate(far_tight, d, relaxed - at_least - 5, false, way);
    const auto stays = evaluate(far_ordered, e, relaxed - at_least - 5, true, way);
    EXPECT_NEAR(divided->report().wns_ps, -5, 0.01);
    EXPECT_GE(stays->report().wns_ps, divided->report().wns_ps - 0.01) << way;
  }
}

namespace {
// in -> flop -> driver -> `readers` inverters, each into a flop, the first `late` ones through two more buffers.
struct Shield_case {
  const char* driver;
  size_t readers, late;
  uint32_t fanout;
  float metal_ff, way_kohm;
};
struct Shield_design {
  struct Net {
    uint32_t driver = 0;  // its pin
    float metal_ff = 0;
    std::vector<uint32_t> readers;  // pins
    float way = 1;                  // the part of the way to a load that lies in this net
  };
  std::vector<Net> nets;  // the net of the driver first
  std::vector<uint32_t> readers;
};
// `kept`: of the readers, on the driver. The others are behind `tree`, whose first stage has a cell in front of it with `shield`.
Shield_design build_shield(Bench& b, const Shield_case& c, size_t kept = 0, bool shield = false, const fast::Virtual_tree* tree = nullptr) {
  const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk");
  const auto launch = b.cell("FF"), driver = b.cell(c.driver);
  b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
  b.netlist->connect(b.port_pin(in), b.pin(launch, "D"));
  b.link(launch, "Q", driver, "A");
  Shield_design d;
  std::vector<uint32_t> readers;
  for (size_t i = 0; i < c.readers; ++i) {
    readers.push_back(b.cell("INV"));
    d.readers.push_back(b.pin(readers.back(), "A"));
    auto last = readers.back();
    for (unsigned stage = 0; i < c.late && stage < 2; ++stage) {
      const auto more = b.cell("BUF");
      b.link(last, "Y", more, "A");
      last = more;
    }
    const auto capture = b.cell("FF");
    b.netlist->connect(b.port_pin(clk), b.pin(capture, "CLK"));
    b.link(last, "Y", capture, "D");
  }
  const auto drive = [&](size_t net, uint32_t from, uint32_t to) {
    b.link(from, "Y", to, "A");
    d.nets[net].readers.push_back(b.pin(to, "A"));
  };
  // A net between places with n loads is ways(n) times as long as the way to one of them. The stages divide that way.
  const livehd::physical::Wire_sharing sharing;
  const auto metal = [&](size_t loads, double part, double nets) {
    return static_cast<float>(c.metal_ff * (sharing.ways(loads) - 1 + part) / (sharing.ways(c.readers) * std::sqrt(nets)));
  };
  d.nets.push_back({b.pin(driver, "Y"), c.metal_ff, {}, 1});
  for (size_t i = 0; i < (tree ? kept : c.readers); ++i) {
    drive(0, driver, readers[i]);
  }
  if (tree) {
    const float part = 1.f / static_cast<float>(tree->levels + 1);
    std::vector<uint32_t> stage{driver};
    if (shield) {
      d.nets[0].metal_ff = kept ? metal(kept, 1, 1) : 0.f;
      stage = {b.cell("BUF")};
      drive(0, driver, stage.front());
    }
    for (size_t j = 0; j <= tree->levels; ++j) {
      const bool last = j == tree->levels;
      const auto next_cells = static_cast<size_t>(last ? tree->sinks : tree->drivers(j + 1)), each = static_cast<size_t>(j ? tree->branch : tree->sinks);
      const auto loads = static_cast<size_t>(tree->loads(j)), base = d.nets.size();
      if (j || shield) {
        for (const auto cell : stage) {
          d.nets.push_back({b.pin(cell, "Y"), metal(loads, part, static_cast<double>(stage.size())), {}, part});
        }
      } else {
        d.nets[0].metal_ff = kept ? metal(kept + loads, 1, 1) : metal(loads, part, 1);
      }
      std::vector<uint32_t> next;
      for (size_t i = 0; i < next_cells; ++i) {
        next.push_back(last ? readers[kept + i] : b.cell("BUF"));
        drive(j || shield ? base + i / each : 0, stage[i / each], next.back());
      }
      stage = std::move(next);
    }
  }
  b.netlist->finalize();
  return d;
}
// The loads of the first net of a real tree see their own part of the way: all of it, a stage at the place of the driver nothing.
std::unique_ptr<fast::Engine> time_shield(Bench& b, const Shield_design& d, const Shield_case& c, float period, bool planned, size_t kept = 0,
                                          bool shield = false, float part = 1, unsigned threads = 1) {
  const size_t C = b.scales.size();
  fast::Wire_model wire;
  wire.net_cap_ff.assign(b.netlist->nets() * C, 0.f);
  wire.sink_delay_ps.assign(b.netlist->pins() * C, 0.f);
  wire.sink_slew_ps.assign(b.netlist->pins() * C, 0.f);
  wire.sink_res_kohm.assign(b.netlist->pins(), 0.f);
  for (size_t n = 0; n < d.nets.size(); ++n) {
    const auto net = b.netlist->net_of(d.nets[n].driver);
    for (size_t k = 0; k < C; ++k) {
      wire.net_cap_ff[net * C + k] = d.nets[n].metal_ff;
    }
    for (size_t i = 0; i < d.nets[n].readers.size(); ++i) {
      const float way = n || planned || i < kept ? d.nets[n].way : shield ? 0.f : part;
      wire.sink_res_kohm[d.nets[n].readers[i]] = c.way_kohm * way;
    }
  }
  if (planned) {
    wire.net_virtual.assign(b.netlist->nets(), {});
    wire.net_virtual[b.netlist->net_of(d.nets.front().driver)] = {b.types.find("BUF"), c.fanout, true};
    wire.virtual_strengths = {b.types.find("BUF")};
    wire.virtual_order = fast::Tree_order::shield;
  }
  fast::Options options;
  options.threads = threads;
  auto engine = std::make_unique<fast::Engine>(*b.netlist, single_clock(period), options);
  engine->set_wire(std::move(wire));
  engine->evaluate();
  return engine;
}
}  // namespace

TEST(FastEngine, CriticalTreeCanNarrowWithoutMovingAnySinksToTheRoot) {
  // All sinks are equally late. Keeping one on the driver only slows the others.
  // With no other tree in the design there is no second pass unless a width wins here.
  Bench b({1.},
          "cell(LIGHT) { area : 1; pin(A) { direction : input; capacitance : 0.5; } "
          "pin(Y) { direction : output; function : \"A\"; "
              + fast::test::comb("A", "positive_unate", 2, 2, 1) + " } }");
  const auto d = build_shield(b, {"BUF", 64, 0, 16, 0, 0});
  const auto net = b.netlist->net_of(d.nets.front().driver);
  const auto evaluate = [&](uint32_t cap, fast::Tree_order order) {
    fast::Wire_model wire;
    wire.virtual_order = order;
    wire.virtual_fanout.resize(b.types.types());
    wire.net_virtual.resize(b.netlist->nets());
    wire.net_virtual[net] = {b.types.find("LIGHT"), cap, true};
    wire.net_virtual[net].region.endpoint_um2 = 1;
    wire.estimate = std::make_shared<livehd::physical::Unplaced_wire>();
    fast::Engine engine(*b.netlist, single_clock(1));
    engine.set_wire(std::move(wire));
    engine.evaluate();
    EXPECT_EQ(engine.virtual_kept_sinks(), 0u);
    return engine.wns();
  };
  const auto wide = evaluate(16, fast::Tree_order::balanced);
  const auto narrow = evaluate(4, fast::Tree_order::balanced);
  ASSERT_GT(narrow, wide);
  EXPECT_GE(evaluate(16, fast::Tree_order::shield), narrow);
}

// Tree_order::shield. The late loads stay on the driver, and they and the loads behind the tree see what they see with the planned
// cells in the netlist: the plan of a placement is the tree that the placement builds.
TEST(FastEngine, AShieldedTreeTakesTheTimeOfARealOne) {
  size_t branches = 0, stages = 0;
  for (const Shield_case& c : {
           Shield_case{"BUF",  6, 1, 16, 12,  .5},
           {"BUF",  9, 2, 16, 40,   1},
           {"BUF", 30, 1,  8, 60,  .5},
           {"BUF", 30, 3, 16, 60,  .2},
           {"BUF", 60, 1, 24, 20, .05}
  }) {
    SCOPED_TRACE(std::format("{} readers, {} late, fanout {}", c.readers, c.late, c.fanout));
    Bench plan({1.0}), real({1.0});
    const auto wanted = build_shield(plan, c);
    const auto net = plan.netlist->net_of(wanted.nets.front().driver);
    const auto planned = time_shield(plan, wanted, c, 100, true);
    ASSERT_TRUE(planned->timed_as_tree(net));
    const auto kept = planned->virtual_kept_sinks();
    EXPECT_EQ(kept, c.late);
    for (size_t i = 0; i < c.readers; ++i) {
      EXPECT_EQ(planned->virtual_root_sink(wanted.readers[i]), i < kept) << i;
    }
    const auto shape = planned->planned_tree(net);
    fast::Virtual_tree tree{static_cast<double>(c.readers - kept), static_cast<double>(shape.branch), 1};
    while (tree.buffers() + shape.isolated < planned->virtual_buffer_count()) {
      ++tree.levels;
    }
    ASSERT_EQ(tree.buffers() + shape.isolated, planned->virtual_buffer_count());
    (shape.isolated || tree.buffers() == 1 ? stages : branches) += 1;
    const auto built = build_shield(real, c, kept, shape.isolated, &tree);
    const auto timed = time_shield(real, built, c, 100, false, kept, shape.isolated, 1.f / static_cast<float>(tree.levels + 1));
    for (const size_t reader : {size_t{0}, kept}) {
      const float expected = timed->arrival(built.readers[reader], 0, 0);
      EXPECT_NEAR(planned->arrival(wanted.readers[reader], 0, 0), expected, .01f * expected) << reader;
    }
    EXPECT_NEAR(planned->report().wns_ps, timed->report().wns_ps, .01f * (100 - timed->report().wns_ps));
  }
  EXPECT_GT(stages, 0u);
}

// A net that needs no tree gets a stage only when its time counts and the stage buys some, and never for a limit of the driver.
TEST(FastEngine, OnlyACriticalNetGetsAStageForTime) {
  const Shield_case c{"BUF", 6, 1, 16, 12, .5};
  const auto evaluate = [](Bench& b, Shield_design& d, const Shield_case& at, float period) {
    d = build_shield(b, at);
    return time_shield(b, d, at, period, true);
  };
  Shield_design d;
  Bench relaxed({1.0}), tight({1.0}), alike({1.0}), weak({1.0});
  EXPECT_EQ(evaluate(relaxed, d, c, 1000)->virtual_buffer_count(), 0u);
  EXPECT_EQ(evaluate(tight, d, c, 100)->virtual_buffer_count(), 1u);
  // Every load is as late as the first one: a stage delays more of them than it helps.
  const Shield_case all{"BUF", 6, 6, 16, 12, .5};
  EXPECT_EQ(evaluate(alike, d, all, 100)->virtual_buffer_count(), 0u);
  // INV carries the stage alone within its 5 fF, and not a reader next to it.
  const Shield_case limited{"INV", 6, 1, 16, 6, .5};
  const auto engine = evaluate(weak, d, limited, 100);
  EXPECT_EQ(engine->virtual_buffer_count(), 1u);
  EXPECT_EQ(engine->virtual_kept_sinks(), 0u);
  EXPECT_LE(engine->net_load_ff(weak.netlist->net_of(d.nets.front().driver), 0), 5.f);
}

// The paths behind the second net set the period once the first one has its stage. Only then is a stage worth its area there.
TEST(FastEngine, ANetThatBecomesCriticalGetsAStageToo) {
  constexpr std::array readers{20u, 12u, 6u};
  constexpr float period = 100;
  Bench b({1.0});
  const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk");
  std::vector<uint32_t> drivers;
  for (const auto count : readers) {
    const auto launch = b.cell("FF"), driver = b.cell("BUF");
    b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
    b.netlist->connect(b.port_pin(in), b.pin(launch, "D"));
    b.link(launch, "Q", driver, "A");
    drivers.push_back(b.pin(driver, "Y"));
    for (unsigned i = 0; i < count; ++i) {
      const auto capture = b.cell("FF");
      auto last = b.cell("INV");
      b.link(driver, "Y", last, "A");
      for (unsigned stage = 0; !i && stage < 2; ++stage) {
        const auto more = b.cell("BUF");
        b.link(last, "Y", more, "A");
        last = more;
      }
      b.link(last, "Y", capture, "D");
      b.netlist->connect(b.port_pin(clk), b.pin(capture, "CLK"));
    }
  }
  b.netlist->finalize();
  fast::Wire_model wire;
  wire.net_cap_ff.assign(b.netlist->nets(), 0.f);
  wire.sink_delay_ps.assign(b.netlist->pins(), 0.f);
  wire.sink_slew_ps.assign(b.netlist->pins(), 0.f);
  wire.net_virtual.assign(b.netlist->nets(), {});
  for (const auto driver : drivers) {
    const auto net = b.netlist->net_of(driver);
    wire.net_cap_ff[net] = 12;
    wire.net_virtual[net] = {b.types.find("BUF"), 32, true};
  }
  wire.virtual_strengths = {b.types.find("BUF")};
  const auto evaluate = [&](fast::Tree_order order) {
    wire.virtual_order = order;
    auto engine = std::make_unique<fast::Engine>(*b.netlist, single_clock(period));
    engine->set_wire(wire);
    engine->evaluate();
    return engine;
  };
  const auto window = [](fast::Engine& engine) { return engine.wns() + .1f * (period - engine.wns()); };
  const auto before = evaluate(fast::Tree_order::balanced), after = evaluate(fast::Tree_order::shield);
  const auto stage = [&](size_t i) { return after->timed_as_tree(b.netlist->net_of(drivers[i])); };
  EXPECT_LT(before->slack(drivers[0]), window(*before));
  EXPECT_GT(before->slack(drivers[1]), window(*before));
  EXPECT_LT(before->slack(drivers[1]), window(*after));
  EXPECT_GT(before->slack(drivers[2]), window(*after));
  EXPECT_TRUE(stage(0));
  EXPECT_TRUE(stage(1));
  EXPECT_GT(after->slack(drivers[1]), before->slack(drivers[1]));
  EXPECT_FALSE(stage(2));
}

namespace {
// A path through two trees, and another one behind the second load of the first tree.
struct Two_trees {
  Bench b{{1.0}};
  uint32_t first = b.cell("BUF"), second = b.cell("BUF"), launch = b.cell("FF");
  std::vector<uint32_t> near = fan(first), far = fan(second);
  fast::Wire_model wire;

  Two_trees() {
    const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk");
    const auto capture = [&](uint32_t from) {
      const auto flop = b.cell("FF");
      b.link(from, "Y", flop, "D");
      b.netlist->connect(b.port_pin(clk), b.pin(flop, "CLK"));
    };
    const auto chain = [&](uint32_t from, unsigned stages) {
      for (unsigned i = 0; i < stages; ++i) {
        const auto next = b.cell("BUF");
        b.link(from, "Y", next, "A");
        from = next;
      }
      return from;
    };
    b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
    b.netlist->connect(b.port_pin(in), b.pin(launch, "D"));
    b.link(launch, "Q", first, "A");
    b.link(chain(near[0], 1), "Y", second, "A");
    capture(chain(far[0], 2));
    capture(chain(near[1], 7));
    std::ranges::for_each(std::span(near).subspan(2), capture);
    std::ranges::for_each(std::span(far).subspan(1), capture);
    b.netlist->finalize();
    wire.net_cap_ff.assign(b.netlist->nets(), 0.f);
    wire.sink_delay_ps.assign(b.netlist->pins(), 0.f);
    wire.sink_slew_ps.assign(b.netlist->pins(), 0.f);
    wire.net_virtual.assign(b.netlist->nets(), {});
    for (const auto driver : {first, second}) {
      const auto net = output(driver);
      wire.net_cap_ff[net] = metal_ff;
      wire.net_virtual[net] = {b.types.find("BUF"), 8, true};
    }
    wire.virtual_strengths = {b.types.find("BUF")};
  }
  std::unique_ptr<fast::Engine> evaluate(fast::Tree_order order = fast::Tree_order::shield, float period = 100) {
    wire.virtual_order = order;
    auto engine = std::make_unique<fast::Engine>(*b.netlist, single_clock(period));
    engine->set_wire(wire);
    engine->evaluate();
    return engine;
  }
  // Go on with the trees of this engine.
  void keep(const fast::Engine& engine) {
    wire.virtual_choice.clear();
    wire.virtual_direct.clear();
    for (uint32_t net = 0; net < b.netlist->nets(); ++net) {
      wire.virtual_choice.push_back(engine.tree_choice(net));
    }
    for (uint32_t pin = 0; pin < b.netlist->pins(); ++pin) {
      wire.virtual_direct.push_back(engine.chosen_root_sink(pin));
    }
  }
  uint32_t output(uint32_t cell) const { return b.netlist->net_of(b.pin(cell, "Y")); }
  std::vector<float> slacks(fast::Engine& engine) const {
    std::vector<float> result;
    for (uint32_t pin = 0; pin < b.netlist->pins(); ++pin) {
      result.push_back(engine.settled_slack(pin));
    }
    return result;
  }
  static constexpr float metal_ff = 12;

private:
  std::vector<uint32_t> fan(uint32_t from) {
    std::vector<uint32_t> cells;
    for (unsigned i = 0; i < 40; ++i) {
      cells.push_back(b.cell("INV"));
      b.link(from, "Y", cells.back(), "A");
    }
    return cells;
  }
};
}  // namespace

// The first order of a tree goes by the slacks of balanced trees. The path through a second tree gains there too, and then the load of
// another path is the late one.
TEST(FastEngine, ATreeGetsItsOrderAgainWhenAnotherLoadIsLate) {
  Two_trees d;
  const auto before = d.evaluate(fast::Tree_order::balanced), after = d.evaluate();
  const auto late = [&](fast::Engine& engine, uint32_t reader) { return engine.slack(d.b.pin(reader, "A")); };
  EXPECT_LT(late(*before, d.near[0]), late(*before, d.near[1]));
  EXPECT_TRUE(after->virtual_root_sink(d.b.pin(d.near[1], "A")));
}

// A netlist that keeps its trees has the same timing each time, and no other trees when its slacks change.
TEST(FastEngine, TheTreesOfAPlanStayAsTheyAre) {
  Two_trees d;
  const auto planned = d.evaluate();
  const auto slacks = d.slacks(*planned);
  ASSERT_GT(planned->virtual_kept_sinks(), 0u);
  const auto same_trees = [&](const fast::Engine& engine) {
    bool same = engine.virtual_buffer_count() == planned->virtual_buffer_count() && engine.virtual_kept_sinks() == planned->virtual_kept_sinks();
    for (const auto driver : {d.first, d.second}) {
      same = same && engine.tree_choice(d.output(driver)) == planned->tree_choice(d.output(driver));
    }
    return same;
  };
  constexpr float relaxed = 1000;
  EXPECT_FALSE(same_trees(*d.evaluate(fast::Tree_order::shield, relaxed)));
  d.keep(*planned);
  const auto again = d.evaluate();
  EXPECT_TRUE(same_trees(*again));
  EXPECT_EQ(d.slacks(*again), slacks);
  EXPECT_TRUE(same_trees(*d.evaluate(fast::Tree_order::shield, relaxed)));
  // Trees without an order get one when they are asked for it.
  d.wire.virtual_choice.assign(d.b.netlist->nets(), {});
  d.wire.virtual_direct.clear();
  const auto balanced = d.evaluate();
  EXPECT_EQ(balanced->virtual_kept_sinks(), 0u);
  d.wire.virtual_reorder = true;
  const auto ordered = d.evaluate();
  EXPECT_GT(ordered->virtual_kept_sinks(), 0u);
  EXPECT_GT(ordered->wns(), balanced->wns());
  ASSERT_EQ(balanced->reorder_evaluated_trees(), true);
  EXPECT_EQ(d.slacks(*balanced), d.slacks(*ordered));
  EXPECT_EQ(balanced->wns(), ordered->wns());
  EXPECT_EQ(balanced->tns(), ordered->tns());
  EXPECT_EQ(balanced->virtual_buffer_area(), ordered->virtual_buffer_area());
  EXPECT_EQ(balanced->virtual_kept_sinks(), ordered->virtual_kept_sinks());
  EXPECT_EQ(balanced->reorder_evaluated_trees(), false);
  EXPECT_EQ(d.slacks(*balanced), d.slacks(*ordered));
  EXPECT_FALSE(planned->reorder_evaluated_trees().has_value());
}

// A gate that replaces a load on the driver, or the driver of a tree, takes over its place in the plan. One of the same type changes nothing.
TEST(FastEngineEdits, WhatReplacesAGateAtATreeTakesItsPlace) {
  Two_trees d;
  auto engine = d.evaluate();
  engine->replan_edited_trees(true);
  auto& nl = *d.b.netlist;
  const auto pins = nl.pins();
  const auto slacks = d.slacks(*engine);
  const auto kept = std::ranges::find_if(d.near, [&](auto reader) { return engine->chosen_root_sink(d.b.pin(reader, "A")); });
  ASSERT_NE(kept, d.near.end());
  const auto readers = [&](uint32_t cell) {
    const auto sinks = nl.sinks_of(d.output(cell));
    return std::vector<uint32_t>(sinks.begin(), sinks.end());
  };
  const auto connect = [&](uint32_t driver, const std::vector<uint32_t>& sinks, float metal) {
    const std::vector<float> none(sinks.size(), 0.f);
    engine->set_net(driver, sinks, std::array{metal}, none, none);
  };
  // The new cell has the timing of the old one, which has none left. All others are as before.
  const auto expect_same = [&](uint32_t old, uint32_t now) {
    auto after = d.slacks(*engine);
    for (const char* pin : {"A", "Y"}) {
      EXPECT_EQ(after[d.b.pin(now, pin)], slacks[d.b.pin(old, pin)]) << pin;
      after[d.b.pin(old, pin)] = slacks[d.b.pin(old, pin)];
    }
    after.resize(pins);
    EXPECT_EQ(after, slacks);
  };
  const auto mark = engine->mark();
  for (const bool stays : {true, false}) {
    const auto now = engine->add_cell(d.b.types.find("INV"));
    auto sinks = readers(d.first);
    std::ranges::replace(sinks, d.b.pin(*kept, "A"), d.b.pin(now, "A"));
    const auto behind = readers(*kept);
    if (stays) {
      engine->keep_on_driver(d.b.pin(now, "A"));
    }
    connect(d.b.pin(d.first, "Y"), sinks, Two_trees::metal_ff);
    connect(d.b.pin(now, "Y"), behind, 0);
    if (stays) {
      expect_same(*kept, now);
    } else {
      EXPECT_LT(engine->settled_slack(d.b.pin(now, "A")), slacks[d.b.pin(*kept, "A")]);
    }
    engine->rollback(mark);
    EXPECT_EQ(d.slacks(*engine), slacks);
  }
  const auto wanted = engine->tree_choice(d.output(d.first));
  ASSERT_NE(wanted, fast::Tree_choice{});
  for (const bool choice : {true, false}) {
    const auto now = engine->add_cell(d.b.types.find("BUF"));
    const auto sinks = readers(d.first);
    connect(d.b.pin(d.launch, "Q"), {d.b.pin(now, "A")}, 0);
    connect(d.b.pin(now, "Y"), sinks, Two_trees::metal_ff);
    engine->inherit_tree(d.output(now), d.output(d.first), choice);
    EXPECT_TRUE(engine->timed_as_tree(d.output(now)));
    EXPECT_EQ(engine->tree_choice(d.output(now)) == wanted, choice);
    if (choice) {
      expect_same(d.first, now);
    }
    engine->rollback(mark);
    EXPECT_EQ(d.slacks(*engine), slacks);
  }
  engine->end_edits();
}

// A stage that is there for time alone stays while its net is edited, and goes back to what it was with a rollback.
TEST(FastEngineEdits, AStageForTimeStaysWithItsNet) {
  const Shield_case c{"BUF", 6, 1, 16, 12, .5};
  Bench base, pristine;
  const auto d = build_shield(base, c), same = build_shield(pristine, c);
  const auto engine = time_shield(base, d, c, 100, true), reference = time_shield(pristine, same, c, 100, true);
  engine->replan_edited_trees(true);
  const size_t pins = base.netlist->pins(), corners = base.scales.size();
  const auto net = base.netlist->net_of(d.nets.front().driver);
  ASSERT_EQ(engine->virtual_buffer_count(), 1u);
  const std::vector<uint32_t> sinks(base.netlist->sinks_of(net).begin(), base.netlist->sinks_of(net).end());
  const std::vector<float> half(corners, c.metal_ff / 2), none(sinks.size() * corners, 0.f), ways(sinks.size(), c.way_kohm);
  const auto mark = engine->mark();
  const float load = engine->net_load_ff(net, 0), wns = engine->wns();
  engine->set_net_wire(net, half, sinks, none, none, ways);
  EXPECT_GT(engine->wns(), wns);
  EXPECT_TRUE(engine->timed_as_tree(net));
  EXPECT_EQ(engine->virtual_buffer_count(), 1u);
  EXPECT_LT(engine->net_load_ff(net, 0), load);
  EXPECT_TRUE(engine->virtual_root_sink(d.readers.front()));
  engine->rollback(mark);
  expect_same_state(*engine, *reference, pins, "after the rollback");
  EXPECT_EQ(engine->virtual_buffer_count(), 1u);
  engine->end_edits();
}

TEST(FastEngine, ShieldedTreesDoNotDependOnTheThreads) {
  // Copies of one path with other wires, enough of them for the workers.
  const auto build = [](Bench& b, fast::Wire_model& wire) {
    const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk");
    std::vector<uint32_t> drivers;
    for (unsigned copy = 0; copy < 1500; ++copy) {
      const auto launch = b.cell("FF"), driver = b.cell("BUF");
      b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
      b.netlist->connect(b.port_pin(in), b.pin(launch, "D"));
      b.link(launch, "Q", driver, "A");
      drivers.push_back(b.pin(driver, "Y"));
      for (unsigned i = 0; i < 6 + copy % 13; ++i) {
        const auto reader = b.cell("INV"), more = b.cell("BUF"), capture = b.cell("FF");
        b.link(driver, "Y", reader, "A");
        b.link(reader, "Y", i < copy % 4 ? more : capture, i < copy % 4 ? "A" : "D");
        b.link(more, "Y", i < copy % 4 ? capture : b.cell("INV"), i < copy % 4 ? "D" : "A");
        b.netlist->connect(b.port_pin(clk), b.pin(capture, "CLK"));
      }
    }
    b.netlist->finalize();
    const size_t nets = b.netlist->nets();
    wire.net_cap_ff.assign(nets, 0.f);
    wire.sink_delay_ps.assign(b.netlist->pins(), 0.f);
    wire.sink_slew_ps.assign(b.netlist->pins(), 0.f);
    wire.net_virtual.assign(nets, {});
    for (size_t i = 0; i < drivers.size(); ++i) {
      const auto net = b.netlist->net_of(drivers[i]);
      wire.net_cap_ff[net] = 5.f + static_cast<float>(i % 29);
      wire.net_virtual[net] = {b.types.find("BUF"), 8, true};
    }
    wire.virtual_strengths = {b.types.find("BUF")};
    wire.virtual_order = fast::Tree_order::shield;
    return nets;
  };
  std::vector<std::unique_ptr<Bench>> benches;
  std::vector<std::unique_ptr<fast::Engine>> engines;
  for (const unsigned threads : {1u, 5u}) {
    benches.push_back(std::make_unique<Bench>(std::vector<double>{1.0}));
    fast::Wire_model wire;
    ASSERT_GT(build(*benches.back(), wire), 20000u);
    fast::Options options;
    options.threads = threads;
    engines.push_back(std::make_unique<fast::Engine>(*benches.back()->netlist, single_clock(150), options));
    engines.back()->set_wire(std::move(wire));
    engines.back()->evaluate();
  }
  EXPECT_GT(engines[0]->virtual_kept_sinks(), 0u);
  EXPECT_EQ(engines[0]->virtual_kept_sinks(), engines[1]->virtual_kept_sinks());
  EXPECT_EQ(engines[0]->virtual_buffer_count(), engines[1]->virtual_buffer_count());
  EXPECT_EQ(engines[0]->report().tns_ps, engines[1]->report().tns_ps);
  for (uint32_t p = 0; p < benches[0]->netlist->pins(); ++p) {
    ASSERT_EQ(engines[0]->slack(p), engines[1]->slack(p)) << p;
  }
}

TEST(FastEngine, ResetTreeSpendsOnlyAvailableSlackOnArea) {
  using fast::test::linear;
  const auto evaluate = [&](bool reset, bool cut, float period, std::string_view limits = "") {
    const std::string cells = "cell(SMALL) { area : 1; pin(A) { direction : input; capacitance : 2; } pin(Y) { direction : output; function : \"A\"; "
                              + std::string(limits) + " timing() { related_pin : A; timing_sense : positive_unate; " + linear("cell_rise", 95, 1, 1)
                              + linear("cell_fall", 95, 1, 1) + linear("rise_transition", 5, .2, 1) + linear("fall_transition", 6, .2, 1) + " } } }\n";
    Bench b({1.0}, cells);
    const auto d = build_fanout(b, "INV");
    auto constraints = single_clock(period);
    if (cut) {
      constraints.cut_pins.push_back(b.pin(d.driver, "Y"));
    }
    fast::Engine engine(*b.netlist, constraints);
    auto wire = fanout_wire(b, d, {b.types.find("SMALL")});
    wire.virtual_fanout.resize(b.types.types());
    wire.net_virtual[d.net].reset = reset;
    engine.set_wire(std::move(wire));
    engine.evaluate();
    EXPECT_TRUE(engine.timed_as_tree(d.net));
    return engine.planned_tree(d.net).buffer == b.types.find("SMALL");
  };
  EXPECT_FALSE(evaluate(true, false, 1));
  EXPECT_TRUE(evaluate(true, false, 2000));
  EXPECT_FALSE(evaluate(false, false, 2000));
  EXPECT_TRUE(evaluate(false, true, 1));
  EXPECT_TRUE(evaluate(true, true, 1));
  EXPECT_FALSE(evaluate(true, true, 1, "max_capacitance : 1;"));
  EXPECT_FALSE(evaluate(true, true, 1, "max_transition : 2;"));
}

// With the strengths the realization chooses from, a tree is timed with the fastest one, and behind one stage at
// the root when that takes the first level's load off a weak source.
TEST(FastEngine, VirtualTreeTakesTheFastestStrengthAndShieldsAWeakSource) {
  using fast::test::linear;
  const std::string cells
      = "cell(WINV) { area : 2; pin(A) { direction : input; capacitance : 1; } pin(Y) { direction : output; function : \"!A\"; "
        "timing() { related_pin : A; timing_sense : negative_unate; "
        + linear("cell_rise", 10, 10, 1) + linear("cell_fall", 15, 10, 1) + linear("rise_transition", 5, .2, 1) + linear("fall_transition", 6, .2, 1)
        + " } } }\n"
          "cell(BUFS) { area : 9; pin(A) { direction : input; capacitance : 5; } pin(Y) { direction : output; function : \"A\"; "
          "timing() { related_pin : A; timing_sense : positive_unate; "
        + linear("cell_rise", 8, .2, 1) + linear("cell_fall", 9, .2, 1) + linear("rise_transition", 5, .2, 1) + linear("fall_transition", 6, .2, 1)
        + " } } }\n";
  const auto evaluate = [&](const char* driver, bool strengths, float& load, float& wns) {
    Bench b({1.0}, cells);
    const auto d = build_fanout(b, driver);
    fast::Engine engine(*b.netlist, single_clock(400));
    engine.set_wire(fanout_wire(b, d, strengths ? std::vector<uint32_t>{b.types.find("BUFS")} : std::vector<uint32_t>{}));
    engine.evaluate();
    load = engine.net_load_ff(d.net, 0);
    wns = engine.report().wns_ps;
    EXPECT_EQ(engine.virtual_tree_nets(), 1u);
    EXPECT_TRUE(engine.timed_as_tree(d.net));
    // Three leaf buffers and two parents. The weaker source also needs a shield.
    const size_t count = strengths && std::string_view(driver) == "WINV" ? 6 : 5;
    EXPECT_EQ(engine.virtual_buffer_count(), count);
    EXPECT_DOUBLE_EQ(engine.virtual_buffer_area(), count * b.types.type(b.types.find(strengths ? "BUFS" : "BUF")).area);
  };
  float load = 0, wns = 0, plain_load = 0, plain_wns = 0;
  evaluate("WINV", false, plain_load, plain_wns);
  EXPECT_FLOAT_EQ(plain_load, 2 * 3 + 4);  // two BUF inputs and a third of the wire
  evaluate("WINV", true, load, wns);
  EXPECT_FLOAT_EQ(load, 5);  // one BUFS input: the shield
  EXPECT_GT(wns, plain_wns + 20);
  // A source as strong as the buffers drives the first level itself.
  evaluate("BUFS", true, load, wns);
  EXPECT_FLOAT_EQ(load, 2 * 5 + 4);
}

namespace {
// The layered design with two launch groups: the flip-flops launch in group 0,
// the input ports in group 1 against a tighter relation, and one endpoint is
// not checked for the ports.
fast::Constraints grouped_constraints(const fast::Netlist& netlist) {
  auto c = layered_constraints();
  c.clocks.push_back({"io", "", 300, 0, 0});  // a virtual clock
  c.groups = 2;
  c.setup_relation_ps = {400, 300, 250, 300};  // [group][capture clock]
  c.hold_relation_ps = {0, 0, -20, 0};
  uint32_t first_data = fast::no_index;
  for (const auto& port : netlist.ports()) {
    if (port.input && port.name != "clk") {
      c.inputs.push_back({port.name, "io", 15, 4, 1});
    }
  }
  // The data pin of the last flip-flop.
  for (uint32_t p = 0; p < netlist.pins(); ++p) {
    if (netlist.pin_type(p).name == "D") {
      first_data = p;
    }
  }
  c.endpoint_relations.push_back({first_data, 1u, inf});
  return c;
}
void expect_same_groups(const fast::Engine& a, const fast::Engine& b, size_t pins, const char* what) {
  ASSERT_EQ(a.groups(), 2u);
  for (uint32_t p = 0; p < pins; ++p) {
    for (size_t g = 0; g < 2; ++g) {
      for (size_t k = 0; k < 2; ++k) {
        for (unsigned t = 0; t < 2; ++t) {
          ASSERT_EQ(a.arrival(p, k, t, g), b.arrival(p, k, t, g)) << what << " arrival pin " << p << " group " << g;
          ASSERT_EQ(a.required(p, k, t, g), b.required(p, k, t, g)) << what << " required pin " << p << " group " << g;
        }
      }
    }
    ASSERT_EQ(a.slack(p), b.slack(p)) << what << " slack pin " << p;
  }
  expect_same_state(a, b, pins, what);
}
}  // namespace

TEST(FastEngineEdits, LaunchGroupsAreKeptApartAndFollowEdits) {
  for (uint32_t seed : {1u, 7u, 99u}) {
    Bench base;
    const auto design = build_layered(base, seed, -1);
    const auto constraints = grouped_constraints(*base.netlist);
    fast::Engine engine(*base.netlist, constraints);
    engine.evaluate();
    Bench pristine;
    build_layered(pristine, seed, -1);
    fast::Engine reference_base(*pristine.netlist, constraints);
    reference_base.evaluate();
    const size_t pins = base.netlist->pins();

    // The groups are apart: a flip-flop output has no arrival in the group of
    // the ports and a port none in the group of the clock; somewhere behind
    // them both arrive, and the two requirements differ.
    size_t both = 0, differ = 0;
    for (uint32_t p = 0; p < pins; ++p) {
      const auto& type = base.netlist->pin_type(p);
      if (type.name == "Q") {
        ASSERT_EQ(engine.arrival(p, 0, 0, 1), -inf);
      }
      if (std::isfinite(engine.arrival(p, 0, 0, 0)) && std::isfinite(engine.arrival(p, 0, 0, 1))) {
        ++both;
        differ += engine.required(p, 0, 0, 0) != engine.required(p, 0, 0, 1);
      }
    }
    EXPECT_GT(both, 0u);
    EXPECT_GT(differ, 0u);
    // The endpoint that is excluded for the ports has no requirement in their
    // group, and one in the other.
    const auto excluded = constraints.endpoint_relations.front().pin;
    EXPECT_EQ(engine.required(excluded, 0, 0, 1), inf);
    // The same design with one group is more optimistic for the ports (the
    // whole period) and never less for the flip-flops: the worst slack with
    // groups is not larger.
    fast::Engine single(*pristine.netlist, layered_constraints());
    single.evaluate();
    EXPECT_LE(engine.report().wns_ps, single.report().wns_ps);

    const auto start = engine.mark();
    for (const int gate : {3, 17, 22, 38}) {
      Bench edited;
      build_layered(edited, seed, gate);
      fast::Engine fresh(*edited.netlist, constraints);
      fresh.evaluate();
      const auto cell = design.gates[gate];
      const bool is_xor = base.types.type(base.netlist->type_of(cell)).name == "XOR2";
      const auto m = engine.mark();
      engine.resize_cell(cell, base.types.find(is_xor ? "XOR2B" : "INV2"));
      EXPECT_NEAR(engine.wns(), fresh.report().wns_ps, 1e-3) << "seed " << seed << " gate " << gate;
      EXPECT_NEAR(engine.tns(), fresh.report().tns_ps, 1e-2);
      expect_same_groups(engine, fresh, pins, "after resize");
      engine.rollback(m);
      expect_same_groups(engine, reference_base, pins, "after rollback");
    }
    for (const int gate : {3, 17, 22}) {
      const auto cell = design.gates[gate];
      const bool is_xor = base.types.type(base.netlist->type_of(cell)).name == "XOR2";
      engine.resize_cell(cell, base.types.find(is_xor ? "XOR2B" : "INV2"));
    }
    (void)engine.wns();
    engine.rollback(start);
    expect_same_groups(engine, reference_base, pins, "after the full rollback");
    engine.end_edits();
    expect_same_groups(engine, reference_base, pins, "after end_edits");
    // The worst path is the path of one group, start to end.
    const auto path = engine.worst_path();
    ASSERT_GE(path.size(), 2u);
    for (size_t i = 1; i < path.size(); ++i) {
      EXPECT_GE(path[i].arrival_ps, path[i - 1].arrival_ps);
    }
  }
}

TEST(FastEngineEdits, ResizeToAnotherInterfaceThrowsAndChangesNothing) {
  Bench b;
  const auto design = build_layered(b, 5, -1);
  fast::Engine engine(*b.netlist, layered_constraints());
  engine.evaluate();
  const auto wns = engine.report().wns_ps;
  EXPECT_THROW(engine.resize_cell(design.gates[0], b.types.find("BUF")), std::invalid_argument);
  EXPECT_NEAR(engine.wns(), wns, 1e-4);
}

TEST(FastEngineEdits, WireEditAgreesWithAFullEvaluationWithThatWire) {
  Bench b;
  const auto design = build_layered(b, 11, -1);
  fast::Engine engine(*b.netlist, layered_constraints());
  engine.evaluate();
  // Put a wire on the net of gate 9: 8 fF and, on every sink, 14 ps of delay
  // and 6 ps of slew in corner 0, double in 1.
  const auto driver = b.pin(design.gates[9], "Y");
  const auto net = b.netlist->net_of(driver);
  ASSERT_NE(net, fast::no_index);
  std::vector<uint32_t> sinks(b.netlist->sinks_of(net).begin(), b.netlist->sinks_of(net).end());
  std::vector<float> cap{8, 16}, delay, slew;
  for (size_t i = 0; i < sinks.size(); ++i) {
    for (size_t k = 0; k < 2; ++k) {
      delay.push_back(14.f * (1 + k));
      slew.push_back(6.f * (1 + k));
    }
  }
  const auto m = engine.mark();
  engine.set_net_wire(net, cap, sinks, delay, slew);

  Bench other;
  build_layered(other, 11, -1);
  fast::Engine fresh(*other.netlist, layered_constraints());
  fast::Wire_model wire;
  wire.net_cap_ff.assign(other.netlist->nets() * 2, 0.f);
  wire.sink_delay_ps.assign(other.netlist->pins() * 2, 0.f);
  wire.sink_slew_ps.assign(other.netlist->pins() * 2, 0.f);
  for (size_t k = 0; k < 2; ++k) {
    wire.net_cap_ff[net * 2 + k] = cap[k];
  }
  for (size_t i = 0; i < sinks.size(); ++i) {
    for (size_t k = 0; k < 2; ++k) {
      wire.sink_delay_ps[sinks[i] * 2 + k] = delay[i * 2 + k];
      wire.sink_slew_ps[sinks[i] * 2 + k] = slew[i * 2 + k];
    }
  }
  fresh.set_wire(wire);
  fresh.evaluate();
  EXPECT_NEAR(engine.wns(), fresh.report().wns_ps, 1e-3);
  EXPECT_NEAR(engine.tns(), fresh.report().tns_ps, 1e-2);
  expect_same_state(engine, fresh, b.netlist->pins(), "after the wire edit");
  const auto failing = engine.failing_endpoints(1e9);
  EXPECT_EQ(failing.size(), fresh.endpoint_pins().size());
  EXPECT_TRUE(std::is_sorted(failing.begin(), failing.end(), [](const auto& x, const auto& y) { return x.second < y.second; }));
  const auto electrical = engine.pin_electrical(driver);
  EXPECT_EQ(electrical.pin, driver);
  engine.rollback(m);
  Bench pristine;
  build_layered(pristine, 11, -1);
  fast::Engine reference(*pristine.netlist, layered_constraints());
  reference.evaluate();
  expect_same_state(engine, reference, b.netlist->pins(), "after rolling the wire back");
}

// What a solved wire hides from its driver follows the edits: another load behind it, another wire with its own solution, and one that
// was not solved, which hides nothing.
TEST(FastEngineEdits, EditsOfSolvedWiresAgreeWithAFullEvaluation) {
  const auto solved_wire = [](const fast::Netlist& n) {
    fast::Wire_model wire;
    wire.net_cap_ff.assign(n.nets() * 2, 6.f);
    wire.near_cap_ff.assign(n.nets() * 2, 1.f);
    wire.far_res_kohm.assign(n.nets() * 2, 1.5f);
    wire.sink_delay_ps.assign(n.pins() * 2, 9.f);
    wire.sink_slew_ps.assign(n.pins() * 2, 0.f);
    wire.sink_spread_ps.assign(n.pins() * 2, 2.f);
    return wire;
  };
  const auto expect_same = [](fast::Engine& edited, const fast::Engine& fresh, size_t pins, const char* what) {
    expect_same_state(edited, fresh, pins, what);
    edited.evaluate_edits();
    for (uint32_t p = 0; p < pins; ++p) {
      for (unsigned t = 0; t < 2; ++t) {
        ASSERT_EQ(edited.early_arrival(p, t), fresh.early_arrival(p, t)) << what << " early arrival pin " << p;
      }
    }
  };
  const auto evaluated = [&](Bench& b, fast::Wire_model wire) {
    auto engine = std::make_unique<fast::Engine>(*b.netlist, layered_constraints());
    engine->set_wire(std::move(wire));
    engine->evaluate();
    return engine;
  };
  Bench b, pristine;
  const auto design = build_layered(b, 11, -1);
  build_layered(pristine, 11, -1);
  const auto engine = evaluated(b, solved_wire(*b.netlist)), reference = evaluated(pristine, solved_wire(*pristine.netlist));
  const size_t pins = b.netlist->pins();
  const auto start = engine->mark();
  for (const int gate : {9, 3, 9}) {
    Bench edited;
    build_layered(edited, 11, gate);
    const auto fresh = evaluated(edited, solved_wire(*edited.netlist));
    const auto cell = design.gates[gate];
    const auto mark = engine->mark();
    engine->resize_cell(cell, b.types.find(b.types.type(b.netlist->type_of(cell)).name == "XOR2" ? "XOR2B" : "INV2"));
    EXPECT_NEAR(engine->wns(), fresh->report().wns_ps, 1e-3);
    expect_same(*engine, *fresh, pins, "after a resize");
    engine->rollback(mark);
    expect_same(*engine, *reference, pins, "after its rollback");
  }
  const auto net = b.netlist->net_of(b.pin(design.gates[9], "Y"));
  ASSERT_NE(net, fast::no_index);
  const std::vector<uint32_t> sinks(b.netlist->sinks_of(net).begin(), b.netlist->sinks_of(net).end());
  const std::array cap{12.f, 20.f}, near{2.f, 5.f}, far{4.f, 3.f}, none{0.f, 0.f};
  const std::vector<float> delay(sinks.size() * 2, 30.f), slew(sinks.size() * 2, 0.f), spread(sinks.size() * 2, 7.f);
  float hidden = 0;
  for (const bool solved : {true, false}) {
    engine->set_net_wire(net, cap, sinks, delay, slew, {}, solved ? fast::Engine::Solved_wire{near, far, spread} : fast::Engine::Solved_wire{});
    auto wire = solved_wire(*pristine.netlist);
    for (size_t k = 0; k < 2; ++k) {
      wire.net_cap_ff[net * 2 + k] = cap[k];
      wire.near_cap_ff[net * 2 + k] = (solved ? near : none)[k];
      wire.far_res_kohm[net * 2 + k] = (solved ? far : none)[k];
      for (const auto sink : sinks) {
        wire.sink_delay_ps[sink * 2 + k] = 30;
        wire.sink_spread_ps[sink * 2 + k] = solved ? 7 : 0;
      }
    }
    const auto fresh = evaluated(pristine, std::move(wire));
    EXPECT_NEAR(engine->wns(), fresh->report().wns_ps, 1e-3);
    expect_same(*engine, *fresh, pins, solved ? "with another solution" : "without a solution");
    const auto arrival = engine->arrival(b.pin(design.gates[9], "Y"), 0, 0);
    EXPECT_GT(arrival, hidden + 1) << "its driver sees more of it";
    hidden = arrival;
  }
  engine->rollback(start);
  expect_same(*engine, *reference, pins, "after rolling all of it back");
}

// The way to a reader of an estimated net charges a share of the whole net, so every edit of one load moves all readers.
TEST(FastEngineEdits, TheReadersOfANetShareItsWire) {
  static constexpr std::array<float, 4> kohm{.5F, 1, 1, 2};
  struct Net {
    Bench bench;
    uint32_t driver = 0;
    std::vector<uint32_t> loads, pins;
    fast::Wire_model wire;
    explicit Net(bool large) {
      auto& nl = *bench.netlist;
      nl.add_input_port("clk");
      const auto root = bench.cell("INV");
      nl.connect(bench.port_pin(nl.add_input_port("in")), bench.pin(root, "A"));
      driver = bench.pin(root, "Y");
      for (unsigned i = 0; i < 4; ++i) {
        loads.push_back(bench.cell(large && i == 2 ? "INV2" : "INV"));
        pins.push_back(bench.pin(loads.back(), "A"));
        nl.connect(driver, pins.back());
        nl.connect(bench.pin(loads.back(), "Y"), bench.port_pin(nl.add_output_port("out" + std::to_string(i))));
      }
      nl.finalize();
      wire.net_cap_ff.assign(nl.nets() * 2, 0.f);
      wire.sink_delay_ps.assign(nl.pins() * 2, 0.f);
      wire.sink_slew_ps.assign(nl.pins() * 2, 0.f);
      wire.sink_res_kohm.assign(nl.pins(), 0.f);
      wire.net_cap_ff[nl.net_of(driver) * 2] = 8;
      wire.net_cap_ff[nl.net_of(driver) * 2 + 1] = 16;
      for (unsigned i = 0; i < 4; ++i) {
        wire.sink_res_kohm[pins[i]] = kohm[i];
      }
    }
    std::unique_ptr<fast::Engine> engine() {
      auto out = std::make_unique<fast::Engine>(*bench.netlist, single_clock(400));
      out->set_wire(wire);
      out->evaluate();
      return out;
    }
  };
  Net net(false), same(false), large(true);
  const auto engine = net.engine();
  const auto behind = [&](unsigned load, size_t corner) { return engine->wire_delay(net.pins[load], corner) / kohm[load]; };
  // Half of the metal of its own way and .083 of each other one, .83 of the other pins, and its own pin. The net has two ways.
  const double metal = 4 * (.5 + 3 * .083);
  for (unsigned i = 0; i < 4; ++i) {
    EXPECT_NEAR(behind(i, 0), metal + .83 * 6 + 2, 1e-4);
    EXPECT_NEAR(behind(i, 1), 2 * metal + .83 * 6 + 2, 1e-4);
  }
  EXPECT_GT(engine->arrival(net.pins[3], 0, 0), engine->arrival(net.pins[0], 0, 0));

  const auto mark = engine->mark();
  engine->resize_cell(net.loads[2], net.bench.types.find("INV2"));
  (void)engine->wns();
  EXPECT_NEAR(behind(1, 0), metal + .83 * 8 + 2, 1e-4);
  EXPECT_NEAR(behind(2, 0), metal + .83 * 6 + 4, 1e-4);
  expect_same_state(*engine, *large.engine(), net.bench.netlist->pins(), "after the resize");
  engine->rollback(mark);
  EXPECT_NEAR(behind(1, 0), metal + .83 * 6 + 2, 1e-4);
  expect_same_state(*engine, *same.engine(), net.bench.netlist->pins(), "after rollback");

  // Without the last reader, and with another wire. Without a resistance only the delay counts that the caller gives.
  const std::vector<uint32_t> three(net.pins.begin(), net.pins.end() - 1);
  const std::vector<float> none(6, 0.f);
  engine->set_net(net.driver, three, std::array{6.f, 6.f}, none, none, std::array{1.f, 1.f, 1.f});
  (void)engine->wns();
  EXPECT_NEAR(engine->wire_delay(net.pins[0], 0), 6 / std::sqrt(3) * (.5 + 2 * .083) + .83 * 4 + 2, 1e-4);
  const std::vector<float> seven(6, 7.f);
  engine->set_net_wire(net.bench.netlist->net_of(net.driver), std::array{6.f, 6.f}, three, seven, none);
  EXPECT_FLOAT_EQ(engine->wire_delay(net.pins[0], 0), 7);
  engine->rollback(mark);
  expect_same_state(*engine, *same.engine(), net.bench.netlist->pins(), "after rolling all of it back");
}

// A solved net brings the delays at the loads that it has. An edit of a load moves them like those of an estimated net.
TEST(FastEngineEdits, ASolvedWireFollowsItsLoads) {
  struct Net {
    Bench bench;
    std::vector<uint32_t> loads, pins;
    std::unique_ptr<fast::Engine> engine;
    Net(std::initializer_list<const char*> types, std::initializer_list<float> delays_ps) {
      auto& nl = *bench.netlist;
      nl.add_input_port("clk");
      const auto root = bench.cell("INV");
      nl.connect(bench.port_pin(nl.add_input_port("in")), bench.pin(root, "A"));
      for (const auto* type : types) {
        loads.push_back(bench.cell(type));
        pins.push_back(bench.pin(loads.back(), "A"));
        nl.connect(bench.pin(root, "Y"), pins.back());
        nl.connect(bench.pin(loads.back(), "Y"), bench.port_pin(nl.add_output_port("out" + std::to_string(loads.size()))));
      }
      nl.finalize();
      fast::Wire_model wire;
      wire.net_cap_ff.assign(nl.nets() * 2, 0.f);
      wire.sink_delay_ps.assign(nl.pins() * 2, 0.f);
      wire.sink_slew_ps.assign(nl.pins() * 2, 0.f);
      wire.sink_res_kohm.assign(nl.pins(), 0.f);
      const auto net = nl.net_of(pins[0]);
      wire.net_cap_ff[net * 2] = 4;
      wire.net_cap_ff[net * 2 + 1] = 8;
      for (size_t i = 0; i < delays_ps.size(); ++i) {
        wire.sink_delay_ps[pins[i / 2] * 2 + i % 2] = delays_ps.begin()[i];
        wire.sink_res_kohm[pins[i / 2]] = fast::Wire_model::from_delay;
      }
      engine = std::make_unique<fast::Engine>(nl, single_clock(400));
      engine->set_wire(std::move(wire));
      engine->evaluate();
    }
    float delay(unsigned load, size_t corner) const { return engine->wire_delay(pins[load], corner); }
  };
  // 3 kOhm with half of the metal at each end: 4 fF in one corner and 8 fF in the other.
  Net net({"INV"}, {3 * (2 + 2), 3 * (4 + 2)}), same({"INV"}, {3 * (2 + 2), 3 * (4 + 2)}), large({"INV2"}, {3 * (2 + 4), 3 * (4 + 4)});
  EXPECT_FLOAT_EQ(net.delay(0, 0), 12);
  EXPECT_FLOAT_EQ(net.delay(0, 1), 18);
  const auto mark = net.engine->mark();
  net.engine->resize_cell(net.loads[0], net.bench.types.find("INV2"));
  (void)net.engine->wns();
  EXPECT_FLOAT_EQ(net.delay(0, 0), 18);
  EXPECT_FLOAT_EQ(net.delay(0, 1), 24);
  expect_same_state(*net.engine, *large.engine, net.bench.netlist->pins(), "after the resize");
  net.engine->rollback(mark);
  expect_same_state(*net.engine, *same.engine, net.bench.netlist->pins(), "after rollback");

  // The readers share their way, so the others wait for the larger load too.
  Net shared({"INV", "INV", "INV"}, {10, 14, 20, 28, 0, 0});
  EXPECT_FLOAT_EQ(shared.delay(0, 0), 10);
  EXPECT_FLOAT_EQ(shared.delay(0, 1), 14);
  EXPECT_FLOAT_EQ(shared.delay(1, 0), 20);
  EXPECT_FLOAT_EQ(shared.delay(1, 1), 28);
  shared.engine->resize_cell(shared.loads[1], shared.bench.types.find("INV2"));
  (void)shared.engine->wns();
  EXPECT_GT(shared.delay(0, 0), 10.5F);
  EXPECT_GT(shared.delay(1, 0) / 20, shared.delay(0, 0) / 10);
  EXPECT_FLOAT_EQ(shared.delay(2, 0), 0) << "it has no resistance";
}

// Two wires of the same delay need not have the same resistance: a large pin has less of it in front. Behind a buffer the resistance
// decides how much of the tree's load the wire carries, so the readers of one net must not share what was looked up for one of them.
TEST(FastEngineEdits, ReadersBehindATreeKeepTheResistanceOfTheirWires) {
  struct Net {
    Bench bench;
    uint32_t root = 0, net = 0;
    std::vector<uint32_t> pins;
    std::unique_ptr<fast::Engine> engine;
    explicit Net(const char* first) {
      auto& nl = *bench.netlist;
      nl.add_input_port("clk");
      root = bench.cell(first);
      const auto driver = bench.cell("BUF");
      nl.connect(bench.port_pin(nl.add_input_port("in")), bench.pin(root, "A"));
      bench.link(root, "Y", driver, "A");
      for (unsigned i = 0; i < 6; ++i) {
        const auto load = bench.cell(i % 2 ? "INV2" : "INV");
        pins.push_back(bench.pin(load, "A"));
        nl.connect(bench.pin(driver, "Y"), pins.back());
        nl.connect(bench.pin(load, "Y"), bench.port_pin(nl.add_output_port("out" + std::to_string(i))));
      }
      nl.finalize();
      net = nl.net_of(pins[0]);
      fast::Wire_model wire;
      wire.net_cap_ff.assign(nl.nets() * 2, 0.f);
      wire.sink_delay_ps.assign(nl.pins() * 2, 0.f);
      wire.sink_slew_ps.assign(nl.pins() * 2, 0.f);
      wire.sink_res_kohm.assign(nl.pins(), 0.f);
      wire.net_cap_ff[net * 2] = wire.net_cap_ff[net * 2 + 1] = 12;
      for (const auto pin : pins) {
        wire.sink_delay_ps[pin * 2] = wire.sink_delay_ps[pin * 2 + 1] = 24;
        wire.sink_res_kohm[pin] = fast::Wire_model::from_delay;
      }
      wire.net_virtual.assign(nl.nets(), {});
      wire.net_virtual[net] = {bench.types.find("BUF"), 2, true};
      engine = std::make_unique<fast::Engine>(nl, single_clock(400));
      engine->set_wire(std::move(wire));
      engine->evaluate();
    }
  };
  Net edited("INV"), scratch("INV2");
  ASSERT_TRUE(edited.engine->timed_as_tree(edited.net));
  (void)edited.engine->mark();
  edited.engine->resize_cell(edited.root, edited.bench.types.find("INV2"));
  (void)edited.engine->wns();
  expect_same_state(*edited.engine, *scratch.engine, edited.bench.netlist->pins(), "after the resize in front of the tree");
}

namespace {
// The netlist of an edited one, rebuilt compactly (finalize gives it a valid
// order): the same pin numbers.
std::unique_ptr<fast::Netlist> clone_netlist(const fast::Netlist& n) {
  auto out = std::make_unique<fast::Netlist>(n.types());
  std::map<uint32_t, const fast::Port*> port_of;
  for (const auto& port : n.ports()) {
    port_of[port.cell] = &port;
  }
  for (uint32_t c = 0; c < n.cells(); ++c) {
    if (const auto it = port_of.find(c); it != port_of.end()) {
      it->second->input ? out->add_input_port(it->second->name) : out->add_output_port(it->second->name);
    } else {
      out->add_cell(n.type_of(c));
    }
  }
  for (uint32_t net = 0; net < n.nets(); ++net) {
    for (const auto sink : n.sinks_of(net)) {
      out->connect(n.driver_of(net), sink);
    }
  }
  out->finalize();
  return out;
}

// What the test put on the wires, by driver and sink pin, to rebuild the same
// wire model on a clone.
struct Wires {
  std::map<uint32_t, std::vector<float>> cap;                                  // driver pin -> per corner
  std::map<uint32_t, std::pair<std::vector<float>, std::vector<float>>> sink;  // sink pin -> delay, slew per corner
  // Every wire was solved: a third of its capacitance is at the driver, and its early edges are a fifth of the way ahead.
  bool solved = false;
  static constexpr std::array far_kohm{1.5f, 2.f};
  std::vector<float> near, spread;
  // The solution of a wire with these capacitances and delays, for Engine::set_net.
  fast::Engine::Solved_wire solution(const std::vector<float>& metal_ff, const std::vector<float>& delay_ps) {
    if (!solved) {
      return {};
    }
    near.clear();
    spread.clear();
    std::ranges::transform(metal_ff, std::back_inserter(near), [](float c) { return c / 3; });
    std::ranges::transform(delay_ps, std::back_inserter(spread), [](float d) { return d / 5; });
    return {near, far_kohm, spread};
  }
};

fast::Wire_model wire_for(const fast::Netlist& n, const Wires& w) {
  fast::Wire_model wire;
  wire.net_cap_ff.assign(n.nets() * 2, 0.f);
  wire.sink_delay_ps.assign(n.pins() * 2, 0.f);
  wire.sink_slew_ps.assign(n.pins() * 2, 0.f);
  if (w.solved) {
    wire.near_cap_ff.assign(n.nets() * 2, 0.f);
    wire.far_res_kohm.assign(n.nets() * 2, 0.f);
    wire.sink_spread_ps.assign(n.pins() * 2, 0.f);
  }
  for (const auto& [driver, cap] : w.cap) {
    const auto net = n.net_of(driver);
    for (size_t k = 0; k < 2; ++k) {
      wire.net_cap_ff[net * 2 + k] = cap[k];
      if (w.solved) {
        wire.near_cap_ff[net * 2 + k] = cap[k] / 3;
        wire.far_res_kohm[net * 2 + k] = Wires::far_kohm[k];
      }
    }
  }
  for (const auto& [pin, dl] : w.sink) {
    if (n.net_of(pin) == fast::no_index) {
      continue;
    }
    for (size_t k = 0; k < 2; ++k) {
      wire.sink_delay_ps[pin * 2 + k] = dl.first[k];
      wire.sink_slew_ps[pin * 2 + k] = dl.second[k];
      if (w.solved) {
        wire.sink_spread_ps[pin * 2 + k] = dl.first[k] / 5;
      }
    }
  }
  return wire;
}
}  // namespace

TEST(FastEngineEdits, BufferInsertionAndDetachAgreeWithAFullEvaluation) {
  for (const auto& [seed, solved] : {
           std::pair{2u, false},
           {3u, false},
           {8u, false},
           {2u,  true},
           {3u,  true},
           {8u,  true}
  }) {
    Bench b;
    const auto design = build_layered(b, seed, -1);
    fast::Engine engine(*b.netlist, layered_constraints());
    Wires wires;
    wires.solved = solved;
    if (solved) {
      engine.set_wire(wire_for(*b.netlist, wires));
    }
    engine.evaluate();
    Bench pristine;
    build_layered(pristine, seed, -1);
    fast::Engine reference_base(*pristine.netlist, layered_constraints());
    reference_base.evaluate();
    const size_t pins0 = b.netlist->pins(), cells0 = b.netlist->cells(), nets0 = b.netlist->nets();

    // A gate output with at least three sinks, and no flop among them (a flop D
    // is an endpoint, fine, but keep it simple).
    uint32_t driver = fast::no_index;
    for (const auto g : design.gates) {
      const auto y = b.pin(g, "Y");
      if (b.netlist->net_of(y) != fast::no_index && b.netlist->sinks_of(b.netlist->net_of(y)).size() >= 3) {
        driver = y;
        break;
      }
    }
    ASSERT_NE(driver, fast::no_index) << "seed " << seed;
    const auto net_old = b.netlist->net_of(driver);
    const std::vector<uint32_t> sinks(b.netlist->sinks_of(net_old).begin(), b.netlist->sinks_of(net_old).end());

    const auto m = engine.mark();
    // Insert a buffer: it keeps sinks[0] on the original net and takes the
    // rest.
    const auto buf = engine.add_cell(b.types.find("BUF"));
    const auto put = [&](uint32_t drv, const std::vector<uint32_t>& list, float cap0, float delay0, float slew0) {
      std::vector<float> cap{cap0, 2 * cap0}, delay, slew;
      wires.cap[drv] = cap;
      for (const auto s : list) {
        std::vector<float> d{delay0, 2 * delay0}, sl{slew0, 2 * slew0};
        delay.insert(delay.end(), d.begin(), d.end());
        slew.insert(slew.end(), sl.begin(), sl.end());
        wires.sink[s] = {d, sl};
      }
      return std::tuple{cap, delay, slew};
    };
    const std::vector<uint32_t> first{b.netlist->pin(buf, "A"), sinks[0]};
    const std::vector<uint32_t> rest(sinks.begin() + 1, sinks.end());
    {
      const auto [cap, delay, slew] = put(driver, first, 3.f, 5.f, 2.f);
      engine.set_net(driver, first, cap, delay, slew, {}, wires.solution(cap, delay));
    }
    {
      const auto [cap, delay, slew] = put(b.netlist->pin(buf, "Y"), rest, 4.f, 7.f, 3.f);
      engine.set_net(b.netlist->pin(buf, "Y"), rest, cap, delay, slew, {}, wires.solution(cap, delay));
    }
    EXPECT_EQ(b.netlist->cells(), cells0 + 1);
    {
      auto clone = clone_netlist(*b.netlist);
      fast::Engine fresh(*clone, layered_constraints());
      fresh.set_wire(wire_for(*clone, wires));
      fresh.evaluate();
      EXPECT_NEAR(engine.wns(), fresh.report().wns_ps, 1e-3) << "seed " << seed;
      EXPECT_NEAR(engine.tns(), fresh.report().tns_ps, 1e-2);
      expect_same_state(engine, fresh, clone->pins(), "after the buffer");
      size_t moved = 0;
      for (uint32_t p = 0; p < pins0; ++p) {
        moved += engine.arrival(p, 0, 0) != reference_base.arrival(p, 0, 0);
      }
      EXPECT_GT(moved, 0u) << "the buffer changed nothing: the test would prove nothing";
    }
    // Take the second sink off the net altogether: it is then driven by
    // nothing.
    {
      const std::vector<uint32_t> only{b.netlist->pin(buf, "A")};
      const auto [cap, delay, slew] = put(driver, only, 3.f, 5.f, 2.f);
      std::vector<uint32_t> keep{only[0], sinks[0]};
      const auto [cap2, delay2, slew2] = put(driver, keep, 3.f, 5.f, 2.f);
      engine.set_net(driver, keep, cap2, delay2, slew2, {}, wires.solution(cap2, delay2));
      auto clone = clone_netlist(*b.netlist);
      fast::Engine fresh(*clone, layered_constraints());
      fresh.set_wire(wire_for(*clone, wires));
      fresh.evaluate();
      EXPECT_NEAR(engine.wns(), fresh.report().wns_ps, 1e-3);
      expect_same_state(engine, fresh, clone->pins(), "after the detach");
    }
    engine.rollback(m);
    EXPECT_EQ(b.netlist->cells(), cells0);
    EXPECT_EQ(b.netlist->pins(), pins0);
    EXPECT_EQ(b.netlist->nets(), nets0);
    expect_same_state(engine, reference_base, pins0, "after rolling the topology back");
    EXPECT_NEAR(engine.wns(), reference_base.report().wns_ps, 1e-4);
    engine.end_edits();
  }
}

TEST(FastEngineEdits, AnEditThatBreaksTheOrderIsRefused) {
  Bench b;
  const auto design = build_layered(b, 4, -1);
  fast::Engine engine(*b.netlist, layered_constraints());
  engine.evaluate();
  // The output of the first gate cannot drive the input of a gate that comes
  // before it.
  const auto early = b.pin(design.gates[0], "Y");
  const auto late = b.pin(design.gates[design.gates.size() - 1], "Y");
  const std::vector<uint32_t> sinks{b.pin(design.gates[0], "A")};
  std::vector<float> cap{0, 0}, delay{0, 0}, slew{0, 0};
  EXPECT_THROW(engine.set_net(late, sinks, cap, delay, slew), std::domain_error);
  (void)early;
  EXPECT_NEAR(engine.wns(), engine.report().wns_ps, 1e-4);
}

TEST(FastEngineEdits, TwoInputsOfACellTradeNets) {
  // Every XOR2 with its inputs on two nets trades them. A pin that then sits
  // before its new driver in the order of the netlist is moved behind it.
  size_t traded = 0, moved = 0;
  for (const uint32_t seed : {3u, 4u, 9u}) {
    Bench b;
    const auto design = build_layered(b, seed, -1);
    Bench pristine;
    build_layered(pristine, seed, -1);
    fast::Engine reference_base(*pristine.netlist, layered_constraints());
    reference_base.evaluate();
    const size_t pins = b.netlist->pins();
    std::vector<uint32_t> position(pins, 0);
    {
      uint32_t at = 0;
      for (const auto p : b.netlist->order()) {
        position[p] = at++;
      }
    }
    const auto trade_all = [&](fast::Engine& engine, bool count) {
      const std::vector<float> cap{0, 0};
      for (const auto g : design.gates) {
        if (b.netlist->type_of(g) != b.types.find("XOR2")) {
          continue;
        }
        const std::array<uint32_t, 2> pin{b.pin(g, "A"), b.pin(g, "B")};
        const std::array<uint32_t, 2> net{b.netlist->net_of(pin[0]), b.netlist->net_of(pin[1])};
        if (net[0] == net[1]) {
          continue;
        }
        std::array<uint32_t, 2> driver{};
        std::array<std::vector<uint32_t>, 2> sinks;
        for (size_t k = 0; k < 2; ++k) {
          driver[k] = b.netlist->driver_of(net[k]);
          for (const auto s : b.netlist->sinks_of(net[k])) {
            sinks[k].push_back(s == pin[k] ? pin[1 - k] : s);
          }
          std::sort(sinks[k].begin(), sinks[k].end());
        }
        if (count) {
          ++traded;
          moved += position[pin[1]] < position[driver[0]] || position[pin[0]] < position[driver[1]];
        }
        for (size_t k = 0; k < 2; ++k) {
          const std::vector<float> zero(sinks[k].size() * 2, 0.f);
          engine.set_net(driver[k], sinks[k], cap, zero, zero);
        }
      }
    };
    std::unique_ptr<fast::Netlist> clone;
    std::unique_ptr<fast::Engine> fresh;
    {
      fast::Engine engine(*b.netlist, layered_constraints());
      engine.evaluate();
      const auto m = engine.mark();
      trade_all(engine, true);
      clone = clone_netlist(*b.netlist);
      fresh = std::make_unique<fast::Engine>(*clone, layered_constraints());
      fresh->evaluate();
      EXPECT_NEAR(engine.wns(), fresh->report().wns_ps, 1e-3) << "seed " << seed;
      EXPECT_NEAR(engine.tns(), fresh->report().tns_ps, 1e-2);
      expect_same_state(engine, *fresh, pins, "after the trades");
      engine.rollback(m);
      expect_same_state(engine, reference_base, pins, "after rolling the trades back");
      // Each pair back on its first pins, then traded again and kept.
      trade_all(engine, false);
      engine.rollback(m);
      trade_all(engine, false);
      (void)engine.wns();
    }
    // The kept edits become the netlist: a new engine over it agrees.
    b.netlist->commit_edits();
    fast::Engine kept(*b.netlist, layered_constraints());
    kept.evaluate();
    expect_same_state(kept, *fresh, pins, "after the commit");
    EXPECT_NEAR(kept.report().wns_ps, fresh->report().wns_ps, 1e-4);
  }
  EXPECT_GT(traded, 0u);
  EXPECT_GT(moved, 0u) << "no trade needed a pin moved: the test would prove "
                          "nothing about the order";
}

TEST(FastEngineEdits, ANewCellConnectsItsInputsInAnyOrder) {
  // Every XOR2 with its inputs on two nets is replaced by a new XOR2. The new cell takes its place in the order when
  // its first input is connected; when the driver of the second input comes later, the cell moves behind that one.
  size_t replaced = 0, moved = 0;
  for (const uint32_t seed : {3u, 4u, 9u}) {
    for (const bool early_first : {true, false}) {
      Bench b;
      const auto design = build_layered(b, seed, -1);
      Bench pristine;
      build_layered(pristine, seed, -1);
      fast::Engine reference_base(*pristine.netlist, layered_constraints());
      reference_base.evaluate();
      fast::Engine engine(*b.netlist, layered_constraints());
      engine.evaluate();
      const size_t pins0 = b.netlist->pins(), cells0 = b.netlist->cells();
      std::vector<uint32_t> position(pins0, 0);
      {
        uint32_t at = 0;
        for (const auto p : b.netlist->order()) {
          position[p] = at++;
        }
      }
      const auto m = engine.mark();
      const std::vector<float> cap{0, 0};
      for (const auto g : design.gates) {
        if (b.netlist->type_of(g) != b.types.find("XOR2")) {
          continue;
        }
        const std::array<uint32_t, 2> pin{b.pin(g, "A"), b.pin(g, "B")};
        const std::array<uint32_t, 2> net{b.netlist->net_of(pin[0]), b.netlist->net_of(pin[1])};
        const auto out = b.netlist->net_of(b.pin(g, "Y"));
        if (net[0] == net[1] || net[0] == fast::no_index || net[1] == fast::no_index || out == fast::no_index) {
          continue;
        }
        const std::array<uint32_t, 2> driver{b.netlist->driver_of(net[0]), b.netlist->driver_of(net[1])};
        if (driver[0] >= pins0 || driver[1] >= pins0) {
          continue;  // behind a cell this test added: its place in the first order is not known
        }
        const std::vector<uint32_t> readers(b.netlist->sinks_of(out).begin(), b.netlist->sinks_of(out).end());
        const auto fresh = engine.add_cell(b.types.find("XOR2"));
        std::array<size_t, 2> order{0, 1};
        if ((position[driver[0]] < position[driver[1]]) != early_first) {
          std::swap(order[0], order[1]);
        }
        for (const auto k : order) {
          std::vector<uint32_t> sinks;
          for (const auto s : b.netlist->sinks_of(b.netlist->net_of(driver[k]))) {
            if (s != pin[k]) {
              sinks.push_back(s);
            }
          }
          sinks.push_back(b.netlist->pin(fresh, k == 0 ? "A" : "B"));
          const std::vector<float> zero(sinks.size() * 2, 0.f);
          engine.set_net(driver[k], sinks, cap, zero, zero);
        }
        const std::vector<float> zero(readers.size() * 2, 0.f);
        engine.set_net(b.netlist->pin(fresh, "Y"), readers, cap, zero, zero);
        ++replaced;
        moved += early_first;
      }
      EXPECT_GT(b.netlist->cells(), cells0) << "seed " << seed;
      auto clone = clone_netlist(*b.netlist);
      fast::Engine fresh(*clone, layered_constraints());
      fresh.evaluate();
      EXPECT_NEAR(engine.wns(), fresh.report().wns_ps, 1e-3) << "seed " << seed << " early first " << early_first;
      EXPECT_NEAR(engine.tns(), fresh.report().tns_ps, 1e-2);
      expect_same_state(engine, fresh, clone->pins(), "after the new cells");
      engine.rollback(m);
      EXPECT_EQ(b.netlist->cells(), cells0);
      expect_same_state(engine, reference_base, pins0, "after rolling the new cells back");
      engine.end_edits();
    }
  }
  EXPECT_GT(replaced, 0u);
  EXPECT_GT(moved, 0u) << "no cell had its later driver connected last: the test would prove nothing about the order";
}

TEST(FastEngineEdits, ManyNewCellsReadOneDriver) {
  // Each new cell takes part of the room between a driver and its nearest reader, so the room there runs out after a
  // dozen cells: the next ones go to the room between the later readers instead of being refused.
  Bench b;
  const auto design = build_layered(b, 3, -1);
  Bench pristine;
  build_layered(pristine, 3, -1);
  fast::Engine reference_base(*pristine.netlist, layered_constraints());
  reference_base.evaluate();
  fast::Engine engine(*b.netlist, layered_constraints());
  engine.evaluate();
  const size_t pins0 = b.netlist->pins(), cells0 = b.netlist->cells();
  uint32_t driver = fast::no_index;
  for (const auto g : design.gates) {
    if (const auto out = b.netlist->net_of(b.pin(g, "Y")); out != fast::no_index && !b.netlist->sinks_of(out).empty()) {
      driver = b.netlist->driver_of(out);
      break;
    }
  }
  ASSERT_NE(driver, fast::no_index);
  const auto m = engine.mark();
  const std::vector<float> cap{0, 0};
  for (int k = 0; k < 40; ++k) {
    const auto net = b.netlist->net_of(driver);
    std::vector<uint32_t> sinks(b.netlist->sinks_of(net).begin(), b.netlist->sinks_of(net).end());
    const auto fresh = engine.add_cell(b.types.find("XOR2"));
    sinks.push_back(b.netlist->pin(fresh, "A"));
    sinks.push_back(b.netlist->pin(fresh, "B"));
    const std::vector<float> zero(sinks.size() * 2, 0.f);
    ASSERT_NO_THROW(engine.set_net(driver, sinks, cap, zero, zero)) << "new cell " << k;
  }
  EXPECT_EQ(b.netlist->cells(), cells0 + 40);
  auto clone = clone_netlist(*b.netlist);
  fast::Engine fresh(*clone, layered_constraints());
  fresh.evaluate();
  EXPECT_NEAR(engine.wns(), fresh.report().wns_ps, 1e-3);
  EXPECT_NEAR(engine.tns(), fresh.report().tns_ps, 1e-2);
  expect_same_state(engine, fresh, clone->pins(), "after the new cells");
  engine.rollback(m);
  EXPECT_EQ(b.netlist->cells(), cells0);
  expect_same_state(engine, reference_base, pins0, "after rolling the new cells back");
  engine.end_edits();
}

TEST(FastEngineEdits, AChainOfNewCellsComesBeforeWhatFollowedItsDriver) {
  // in -> first -> second -> out: the readers of `first` are the next pins after it. The chain is connected from `first` on,
  // which has lost those readers when the second new cell gets its place.
  Bench b;
  const auto first = b.cell("INV"), second = b.cell("INV");
  const auto in = b.netlist->add_input_port("in"), out = b.netlist->add_output_port("out");
  b.netlist->connect(b.port_pin(in), b.pin(first, "A"));
  b.link(first, "Y", second, "A");
  b.netlist->connect(b.pin(second, "Y"), b.port_pin(out));
  b.netlist->finalize();
  auto constraints = single_clock(400);
  constraints.clocks[0].port.clear();  // a clock of the ports alone
  constraints.outputs.push_back({"out", "clk", 0, 0});
  fast::Engine engine(*b.netlist, constraints);
  engine.evaluate();
  const auto before = engine.arrival(b.port_pin(out), 0, 0);
  const auto m = engine.mark();
  const auto connect = [&](uint32_t driver, uint32_t reader) {
    engine.set_net(driver, std::array{reader}, std::vector<float>(2), std::vector<float>(2), std::vector<float>(2));
  };
  auto driver = b.pin(first, "Y");
  for (int i = 0; i < 100; ++i) {
    const auto cell = engine.add_cell(b.types.find("BUF"));
    ASSERT_NO_THROW(connect(driver, b.pin(cell, "A"))) << "cell " << i;
    driver = b.pin(cell, "Y");
  }
  ASSERT_NO_THROW(connect(driver, b.pin(second, "A")));
  engine.settle();
  auto clone = clone_netlist(*b.netlist);
  fast::Engine fresh(*clone, constraints);
  fresh.evaluate();
  EXPECT_GT(engine.arrival(b.port_pin(out), 0, 0), before);
  expect_same_state(engine, fresh, clone->pins(), "with the chain");
  engine.rollback(m);
  EXPECT_FLOAT_EQ(engine.arrival(b.port_pin(out), 0, 0), before);
  engine.end_edits();
}

TEST(FastEngine, PropagatedClockUsesPortDriveAndIgnoresIdealTransitionAndDataDelay) {
  Bench b({1});
  const auto port = b.netlist->add_input_port("clk");
  const auto ff = b.cell("FF");
  const auto capture = b.pin(ff, "CLK");
  b.netlist->connect(b.port_pin(port), capture);
  b.netlist->finalize();
  const std::string clocks
      = "create_clock -period 100 [get_ports clk]\n"
        "set_input_delay -clock clk 17 [get_ports clk]\n"
        "set_clock_transition 12 [get_clocks clk]\n"
        "set_propagated_clock [get_clocks clk]\n";
  const auto check = [&](std::string_view drive, float delay, float rise, float fall) {
    const auto constraints = fast::read_constraints(clocks + std::string(drive), {}, *b.netlist);
    EXPECT_TRUE(constraints.unsupported.empty());
    fast::Engine engine(*b.netlist, constraints);
    engine.evaluate();
    for (bool early : {false, true}) {
      for (unsigned t = 0; t < 2; ++t) {
        const auto edge = engine.clock_edge(capture, 0, t, early);
        EXPECT_NEAR(edge.arrival, delay, 1e-4);
        EXPECT_NEAR(edge.slew, t == 0 ? rise : fall, 1e-4);
      }
    }
  };
  check("", 0, 0, 0);
  check("set_input_transition 3 [get_ports clk]", 0, 3, 3);
  check("set_driving_cell -lib_cell INV -pin Y -input_transition_rise 3 -input_transition_fall 3 [get_ports clk]", 2, 5.5, 6.5);
}

TEST(FastEngine, ReliefOfAnInputComesFromItsDrivingCell) {
  Bench b({1});
  const auto in = b.netlist->add_input_port("in"), clk = b.netlist->add_input_port("clk"), out = b.netlist->add_output_port("out");
  const auto buf = b.cell("BUF");
  b.netlist->connect(b.port_pin(in), b.pin(buf, "A"));
  b.netlist->connect(b.pin(buf, "Y"), b.port_pin(out));
  b.netlist->finalize();
  for (const bool driven : {false, true}) {
    const auto constraints = fast::read_constraints(
        std::string("create_clock -period 100 [get_ports clk]\n") + (driven ? "set_driving_cell -lib_cell INV -pin Y [get_ports in]\n" : ""), {}, *b.netlist);
    fast::Engine engine(*b.netlist, constraints);
    engine.evaluate();
    // The net has the 3 fF of the buffer, and the driving cell takes 2 ps for each.
    EXPECT_NEAR(engine.input_relief_ps(in, 2), driven ? 4 : 0, 1e-4);
    EXPECT_NEAR(engine.input_relief_ps(in, 10), driven ? 6 : 0, 1e-4);
    EXPECT_EQ(engine.input_relief_ps(in, -5), 0);
    EXPECT_EQ(engine.input_relief_ps(clk, 2), 0);
  }
}

TEST(FastEngine, ExternalOutputHoldUsesItsOwnClockAndSignedMinimumDelay) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk");
  const auto ff = b.cell("FF");
  const auto port = b.netlist->add_output_port("out");
  const auto out = b.port_pin(port);
  b.netlist->connect(b.port_pin(clk), b.pin(ff, "CLK"));
  b.netlist->connect(b.pin(ff, "Q"), out);
  b.netlist->finalize();
  const std::string clocks
      = "create_clock -name launch -period 100 [get_ports clk]\n"
        "create_clock -name external -period 100 -waveform {10 60}\n"
        "set_propagated_clock [get_clocks launch]\n";
  const auto check = [&](std::string_view constraints, float expected_setup, float expected_hold) {
    auto c = fast::read_constraints(clocks + std::string(constraints), {}, *b.netlist);
    ASSERT_TRUE(c.unsupported.empty());
    fast::Engine engine(*b.netlist, c);
    engine.evaluate();
    EXPECT_EQ(engine.endpoint_setup_slack(out), expected_setup);
    EXPECT_EQ(engine.hold_slack(out), expected_hold);
  };
  check("set_output_delay -clock launch -max 8 [get_ports out]", 52, inf);
  check("set_output_delay -clock external -min -35 [get_ports out]", inf, 85);
  check(
      "set_output_delay -clock launch -max 8 [get_ports out]\n"
      "set_output_delay -clock external -min -35 [get_ports out]",
      52, 85);
  check("set_output_delay -clock launch -3 [get_ports out]", 63, 27);
}

TEST(FastEngine, TimesResetRecoveryAndRemovalWithoutLaunchingDataThroughClear) {
  Bench b({1}, R"lib(cell(FFR) {
    ff(IQ,IQN) {clocked_on:"CLK";next_state:"D";clear:"!RST";}
    pin(CLK){direction:input;clock:true;}
    pin(D){direction:input;}
    pin(RST){direction:input;
      timing(){related_pin:"CLK";timing_type:recovery_rising;
        rise_constraint(scalar){values("5");} fall_constraint(scalar){values("5");}}
      timing(){related_pin:"CLK";timing_type:removal_rising;
        rise_constraint(scalar){values("2");} fall_constraint(scalar){values("2");}}}
    pin(Q){direction:output;function:"IQ";
      timing(){related_pin:"CLK";timing_type:rising_edge;
        cell_rise(scalar){values("10");} cell_fall(scalar){values("10");}}
      timing(){related_pin:"RST";timing_type:clear;
        cell_rise(scalar){values("250");} cell_fall(scalar){values("250");}}}
  })lib");
  const auto clk = b.netlist->add_input_port("clk"), rst = b.netlist->add_input_port("rst");
  const auto ff = b.cell("FFR"), out = b.netlist->add_output_port("out");
  b.netlist->connect(b.port_pin(clk), b.pin(ff, "CLK"));
  b.netlist->connect(b.port_pin(rst), b.pin(ff, "RST"));
  b.netlist->connect(b.pin(ff, "Q"), b.port_pin(out));
  b.netlist->finalize();
  auto c = single_clock(100);
  c.inputs.push_back({"rst", "clk", 20, 0});
  c.outputs.push_back({"out", "clk", 0, 0});
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(b.port_pin(out)), 90);
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(b.pin(ff, "RST")), 75);
  EXPECT_FLOAT_EQ(timer.hold_slack(b.pin(ff, "RST")), 18);
}

TEST(FastEngine, PropagatedDividerInheritsMasterWireAndClockToQAcrossDomains) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk");
  const auto second = b.cell("FF"), first = b.cell("FF"), buf = b.cell("BUF"), sink = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(buf, "A"));
  b.link(buf, "Y", first, "CLK");
  b.link(first, "Q", second, "CLK");
  b.link(second, "Q", sink, "CLK");
  b.netlist->finalize();
  fast::Constraints c;
  c.clocks = {
      {"quarter", "", 400, 0, 0, {b.pin(second, "Q")}, 0, true, 1},
      {"half", "", 200, 0, 0, {b.pin(first, "Q")}, 0, true, 2},
      {"master", "clk", 100, 0, 0, {}, 0, true}
  };
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  for (bool early : {false, true}) {
    const auto master = timer.clock_edge(b.pin(first, "CLK"), 0, 0, early).arrival;
    EXPECT_GT(master, 0);
    EXPECT_NEAR(timer.clock_edge(b.pin(second, "CLK"), 0, 0, early).arrival, master + 30, 1e-4);
    EXPECT_NEAR(timer.clock_edge(b.pin(sink, "CLK"), 0, 0, early).arrival, master + 60, 1e-4);
    EXPECT_NEAR(timer.clock_edge(b.pin(sink, "CLK"), 0, 1, early).arrival, master + 70, 1e-4);
  }
  EXPECT_FALSE(timer.report().unsupported_clock_phase);
}

TEST(FastEngine, GeneratedClockDeclaredAfterDividerLogicRetainsDataArrival) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk");
  const auto divider = b.cell("FF"), stage = b.cell("BUF"), source = b.cell("BUF"), capture = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(divider, "CLK"));
  b.link(divider, "Q", stage, "A");
  b.link(stage, "Y", source, "A");
  b.link(source, "Y", capture, "CLK");
  b.link(stage, "Y", capture, "D");
  b.netlist->publish_clock_driver(b.port_pin(clk));
  b.netlist->publish_clock_driver(b.pin(source, "Y"));
  b.netlist->finalize();
  fast::Constraints c;
  c.clocks = {
      {"master", "clk", 100, 0, 0, {}, 0, true},
      {"half", "", 200, 0, 0, {b.pin(source, "Y")}, 0, true, 0}
  };
  auto reference_clocks = c;
  reference_clocks.clocks.pop_back();
  fast::Engine reference(*b.netlist, reference_clocks);
  reference.evaluate();
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  EXPECT_FALSE(timer.clock_network(b.pin(stage, "Y")));
  EXPECT_NEAR(timer.arrival(b.pin(capture, "D"), 0, 0), reference.arrival(b.pin(capture, "D"), 0, 0), .001);
  for (bool early : {false, true}) {
    for (unsigned edge : {0u, 1u}) {
      const float expected = reference.arrival(b.pin(source, "Y"), 0, edge);
      EXPECT_GT(expected, 70);
      EXPECT_NEAR(timer.clock_edge(b.pin(capture, "CLK"), 0, edge, early).arrival, expected, .001);
    }
  }
}

TEST(FastEngine, InversionBeforeGeneratedClockOriginDoesNotInvertItsSinks) {
  for (bool source_on_input : {false, true}) {
    for (bool invert_after_source : {false, true}) {
      Bench b({1});
      const auto clk = b.netlist->add_input_port("clk");
      const auto divider = b.cell("FF"), decode = b.cell("INV"), source = b.cell("BUF");
      const auto sink = b.cell("FF");
      b.netlist->connect(b.port_pin(clk), b.pin(divider, "CLK"));
      b.link(divider, "Q", decode, "A");
      b.link(decode, "Y", source, "A");
      if (invert_after_source) {
        const auto inv = b.cell("INV");
        b.link(source, "Y", inv, "A");
        b.link(inv, "Y", sink, "CLK");
        b.netlist->publish_clock_driver(b.pin(inv, "Y"));
      } else {
        b.link(source, "Y", sink, "CLK");
      }
      b.netlist->publish_clock_driver(b.port_pin(clk));
      b.netlist->publish_clock_driver(b.pin(source, "Y"));
      b.netlist->finalize();
      const auto origin = b.pin(source, source_on_input ? "A" : "Y");
      fast::Constraints c;
      c.clocks = {
          {"master", "clk", 100, 0, 0, {}, 0, true},
          {"divided", "", 200, 0, 0, {origin}, 0, true, 0}
      };
      fast::Engine timer(*b.netlist, c);
      timer.evaluate();
      EXPECT_EQ(timer.report().unsupported_clock_phase, invert_after_source);
      for (bool early : {false, true}) {
        for (unsigned edge : {0u, 1u}) {
          const auto generated = timer.clock_edge(origin, 0, edge, early);
          EXPECT_GT(generated.arrival, 0);
          EXPECT_FALSE(generated.inverted);
          const auto captured = timer.clock_edge(b.pin(sink, "CLK"), 0, edge, early);
          EXPECT_GE(captured.arrival, generated.arrival);
          EXPECT_EQ(captured.inverted, invert_after_source);
        }
      }
    }
  }
}

TEST(FastEngine, DataFeedbackAtClockGateKeepsPropagatedClockOrdered) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk");
  // Another input reaches the leaf, so the loop is cut there and the leaf comes before the gate that drives it.
  const auto en = b.netlist->add_input_port("en");
  const auto leaf = b.cell("XOR2"), ff = b.cell("FF"), gate = b.cell("XOR2");
  b.netlist->connect(b.port_pin(en), b.pin(leaf, "B"));
  b.netlist->connect(b.port_pin(clk), b.pin(gate, "A"));
  b.link(ff, "Q", gate, "B");
  b.link(gate, "Y", leaf, "A");
  b.link(leaf, "Y", ff, "CLK");
  b.netlist->finalize();
  ASSERT_FALSE(b.netlist->loop_pins().empty());
  const auto order = b.netlist->order();
  ASSERT_LT(std::ranges::find(order, b.pin(leaf, "Y")), std::ranges::find(order, b.pin(gate, "Y")));
  auto constraints = single_clock(200);
  constraints.clocks.front().propagated = true;
  fast::Engine timer(*b.netlist, constraints);
  timer.evaluate();
  for (bool early : {false, true}) {
    for (unsigned edge : {0, 1}) {
      const auto upstream = timer.clock_edge(b.pin(gate, "Y"), 0, edge, early);
      const auto downstream = timer.clock_edge(b.pin(ff, "CLK"), 0, edge, early);
      EXPECT_GT(downstream.arrival, upstream.arrival);
      EXPECT_TRUE(std::isfinite(downstream.arrival));
    }
  }
}

TEST(FastEngine, ReportsOddInversionAtSequentialPin) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk"), inv = b.cell("INV"), ff = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(inv, "A"));
  b.link(inv, "Y", ff, "CLK");
  b.netlist->finalize();
  auto c = single_clock(100);
  fast::Engine ideal(*b.netlist, c);
  ideal.evaluate();
  EXPECT_TRUE(ideal.report().unsupported_clock_phase);
  EXPECT_TRUE(std::ranges::any_of(ideal.report().unsupported, [](const auto& issue) { return issue.find("half-cycle") != std::string::npos; }));
  c.clocks.front().propagated = true;
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  EXPECT_TRUE(timer.report().unsupported_clock_phase);
  EXPECT_TRUE(std::ranges::any_of(timer.report().unsupported, [](const auto& issue) { return issue.find("half-cycle") != std::string::npos; }));
}

TEST(FastEngine, PropagatedCaptureClockMovesSetupAndHoldInOppositeDirections) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk");
  const auto launch = b.cell("FF"), capture = b.cell("FF"), i1 = b.cell("INV"), i2 = b.cell("INV");
  b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(i1, "A"));
  b.link(i1, "Y", i2, "A");
  b.link(i2, "Y", capture, "CLK");
  b.link(launch, "Q", capture, "D");
  b.netlist->finalize();
  auto constraints = single_clock(200);
  fast::Engine ideal(*b.netlist, constraints);
  ideal.evaluate();
  constraints.clocks[0].propagated = true;
  fast::Engine actual(*b.netlist, constraints);
  actual.evaluate();
  const auto data = b.pin(capture, "D"), clock = b.pin(capture, "CLK");
  const auto latency = actual.arrival(clock, 0, 0);
  EXPECT_GT(latency, 20);
  EXPECT_NEAR(actual.early_arrival(clock, 0), latency, .001);
  EXPECT_NEAR(actual.required(data, 0, 0) - ideal.required(data, 0, 0), latency, .001);
  EXPECT_NEAR(actual.hold_slack(data) - ideal.hold_slack(data), -latency, .001);
  EXPECT_NEAR(actual.arrival(b.pin(launch, "CLK"), 0, 0), 0, .001);
  const auto path = actual.worst_hold_path(data);
  EXPECT_FLOAT_EQ(path.slack_ps, actual.hold_slack(data));
  EXPECT_EQ(path.launch, b.pin(launch, "CLK"));
  EXPECT_EQ(path.capture, clock);
}

TEST(FastEngineEdits, ClockWireEditRetimesOnlyItsBranchAndRollsBackTheWaveform) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk");
  const auto launch = b.cell("FF"), capture = b.cell("FF"), leaf = b.cell("BUF");
  b.netlist->connect(b.port_pin(clk), b.pin(launch, "CLK"));
  b.netlist->connect(b.port_pin(clk), b.pin(leaf, "A"));
  b.link(leaf, "Y", capture, "CLK");
  b.link(launch, "Q", capture, "D");
  b.netlist->finalize();
  auto c = single_clock(200);
  c.clocks[0].propagated = true;
  c.clock_derates.cell = {.9f, 1.1f};
  const auto ck = b.pin(capture, "CLK"), data = b.pin(capture, "D"), n = b.netlist->net_of(ck);
  fast::Engine live(*b.netlist, c);
  live.evaluate();
  const auto before = live.clock_edge(ck, 0, 0, false);
  const auto wns = live.wns();
  const auto mark = live.mark();
  live.set_net_wire(n, std::array{1.f}, std::array{ck}, std::array{31.f}, std::array{0.f});
  live.settle();
  EXPECT_EQ(live.last_clock_edit_pins(), 2u);
  fast::Wire_model wire;
  wire.net_cap_ff.assign(b.netlist->nets(), 0);
  wire.sink_delay_ps.assign(b.netlist->pins(), 0);
  wire.sink_slew_ps.assign(b.netlist->pins(), 0);
  wire.net_cap_ff[n] = 1;
  wire.sink_delay_ps[ck] = 31;
  fast::Engine fresh(*b.netlist, c);
  fresh.set_wire(std::move(wire));
  fresh.evaluate();
  for (bool early : {true, false}) {
    for (unsigned t : {0u, 1u}) {
      EXPECT_FLOAT_EQ(live.clock_edge(ck, 0, t, early).arrival, fresh.clock_edge(ck, 0, t, early).arrival);
      EXPECT_FLOAT_EQ(live.clock_edge(ck, 0, t, early).slew, fresh.clock_edge(ck, 0, t, early).slew);
    }
  }
  EXPECT_GT(live.clock_edge(ck, 0, 0, false).arrival, before.arrival + 20);
  EXPECT_FLOAT_EQ(live.settled_slack(data), fresh.settled_slack(data));
  EXPECT_FLOAT_EQ(live.wns(), fresh.wns());
  live.evaluate_edits();
  EXPECT_FLOAT_EQ(live.hold_slack(data), fresh.hold_slack(data));
  live.rollback(mark);
  EXPECT_FLOAT_EQ(live.wns(), wns);
  EXPECT_FLOAT_EQ(live.clock_edge(ck, 0, 0, false).arrival, before.arrival);
}

TEST(FastEngine, PropagatedClockChargesTheReceivingPinForEachTransition) {
  Bench b({1}, R"lib(cell(LOAD) { pin(A) { direction : input; rise_capacitance : 4; fall_capacitance : 1; rise_capacitance_range(2, 4); } })lib");
  const auto clk = b.netlist->add_input_port("clk");
  const auto buf = b.cell("BUF"), flop = b.cell("FF"), extra = b.cell("LOAD");
  b.netlist->connect(b.port_pin(clk), b.pin(buf, "A"));
  b.link(buf, "Y", flop, "CLK");
  b.link(buf, "Y", extra, "A");
  b.netlist->finalize();
  auto constraints = single_clock(200);
  constraints.clocks[0].propagated = true;
  fast::Engine engine(*b.netlist, constraints);
  engine.evaluate();
  const auto ck = b.pin(flop, "CLK");
  // Load is 1 fF on FF.CLK plus the transition-specific load on LOAD.A.
  for (bool early : {false, true}) {
    EXPECT_NEAR(engine.clock_edge(ck, 0, 0, early).arrival, 20 + 2 * (1 + (early ? 2 : 4)), 1e-5);
    EXPECT_NEAR(engine.clock_edge(ck, 0, 1, early).arrival, 22 + 2 * (1 + 1), 1e-5);
  }
}

TEST(FastEngine, ElectricalChecksIncludeThePropagatedClockDriverAndReceivingPins) {
  Bench b({1}, R"lib(cell(LOAD) { pin(A) { direction : input; max_transition : 1; rise_capacitance : 6; fall_capacitance : 1; } })lib");
  const auto clk = b.netlist->add_input_port("clk");
  const auto inv = b.cell("INV"), flop = b.cell("FF"), extra = b.cell("LOAD");
  b.netlist->connect(b.port_pin(clk), b.pin(inv, "A"));
  b.link(inv, "Y", flop, "CLK");
  b.link(inv, "Y", extra, "A");
  b.netlist->finalize();
  auto constraints = single_clock(200);
  constraints.max_fanout = 1;
  for (bool propagated : {false, true}) {
    constraints.clocks[0].propagated = propagated;
    fast::Engine engine(*b.netlist, constraints);
    engine.evaluate();
    EXPECT_EQ(engine.pin_electrical(b.pin(inv, "Y")).count, propagated ? 2 : 0);    // Capacitance and fanout.
    EXPECT_EQ(engine.pin_electrical(b.pin(extra, "A")).count, propagated ? 1 : 0);  // Clock slew at the load.
  }
}

TEST(FastEngine, SetupCreditCanSelectAnExternalLaunchBehindALaterRegisterPath) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk"), data = b.netlist->add_input_port("data");
  const auto buf = b.cell("BUF"), ff = b.cell("FF"), gate = b.cell("XOR2");
  b.netlist->connect(b.port_pin(clk), b.pin(buf, "A"));
  b.link(buf, "Y", ff, "CLK");
  b.link(ff, "Q", gate, "A");
  b.netlist->connect(b.port_pin(data), b.pin(gate, "B"));
  b.link(gate, "Y", ff, "D");
  b.netlist->finalize();
  auto c = single_clock(200);
  c.clocks[0].propagated = true;
  c.clock_derates.cell = {.75f, 1.25f};
  c.clock_derates.net = {.8f, 1.2f};
  const auto ck = b.pin(ff, "CLK"), d = b.pin(ff, "D"), q = b.pin(ff, "Q");
  fast::Wire_model wire;
  wire.sink_delay_ps.resize(b.netlist->pins());
  wire.sink_delay_ps[ck] = 10;
  auto nominal = c;
  nominal.clock_derates = {};
  fast::Engine ref(*b.netlist, nominal);
  ref.set_wire(wire);
  ref.evaluate();
  bool saw_external = false, saw_register = false, saw_switch = false;
  for (float io : {0.f, 60.f, 65.f, 70.f, 75.f, 80.f, 100.f}) {
    c.inputs = {
        {"data", "clk", io, 50}
    };
    fast::Engine timer(*b.netlist, c);
    timer.set_wire(wire);
    timer.evaluate();
    const float cell_delay = ref.clock_edge(b.pin(buf, "Y"), 0, 0, false).arrival;
    const float wire_delay = ref.clock_edge(ck, 0, 0, false).arrival - cell_delay;
    const float early = timer.clock_edge(ck, 0, 0, true).arrival;
    const float late = timer.clock_edge(ck, 0, 0, false).arrival;
    EXPECT_NEAR(early, cell_delay * .75f + wire_delay * .8f, 1e-4);
    EXPECT_NEAR(late, cell_delay * 1.25f + wire_delay * 1.2f, 1e-4);
    auto external = c, reg = c;
    external.cut_pins = {q};
    reg.cut_pins = {b.port_pin(data)};
    fast::Engine ext_only(*b.netlist, external), reg_only(*b.netlist, reg);
    ext_only.set_wire(wire);
    reg_only.set_wire(wire);
    ext_only.evaluate();
    reg_only.evaluate();
    const auto worst = [](const fast::Engine& e, uint32_t pin, float capture) {
      return std::min(200 + capture - 10 - e.arrival(pin, 0, 0), 200 + capture - 12 - e.arrival(pin, 0, 1));
    };
    const float ext_slack = worst(ext_only, d, early), reg_slack = worst(reg_only, d, late);
    EXPECT_NEAR(timer.endpoint_setup_slack(d), std::min(ext_slack, reg_slack), 1e-4) << io;
    const auto path = timer.worst_path(d);
    ASSERT_FALSE(path.empty());
    const bool from_port = path.front().pin == b.port_pin(data);
    EXPECT_EQ(from_port, ext_slack < reg_slack) << io;
    saw_external |= from_port;
    saw_register |= !from_port;
    saw_switch |= from_port && worst(reg_only, d, early) < ext_slack;
  }
  EXPECT_TRUE(saw_external && saw_register && saw_switch);
}

TEST(FastEngineEdits, ChargesTheLaunchSearchWhenOnlyTheLastWireChanges) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk"), root = b.cell("BUF"), ff = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(root, "A"));
  b.link(root, "Y", ff, "CLK");
  constexpr unsigned count = 96;
  auto pin = b.pin(ff, "Q");
  for (unsigned i = 0; i < count; ++i) {
    const auto gate = b.cell("INV");
    b.netlist->connect(pin, b.pin(gate, "A"));
    pin = b.pin(gate, "Y");
  }
  const auto d = b.pin(ff, "D");
  b.netlist->connect(pin, d);
  b.netlist->finalize();
  auto c = single_clock(200);
  c.clocks[0].propagated = true;
  c.clock_derates.cell = {.75f, 1.25f};
  fast::Wire_model wire;
  wire.sink_delay_ps.resize(b.netlist->pins());
  fast::Engine live(*b.netlist, c);
  live.set_wire(wire);
  live.evaluate();
  EXPECT_EQ(live.edit_work(), 0u);
  live.defer_required(true);
  const auto original = live.wns();
  for (const float delay : {2.f, 5.f, 2.f}) {
    const auto mark = live.mark();
    const auto before = live.edit_work();
    live.set_net_wire(b.netlist->net_of(d), std::array{0.f}, std::array{d}, std::array{delay}, std::array{0.f});
    // A wire delay also changes the slew at the capture pin and hence the setup check.
    wire.sink_delay_ps[d] = delay;
    fast::Engine full(*b.netlist, c);
    full.set_wire(wire);
    full.evaluate();
    EXPECT_FLOAT_EQ(live.wns(), full.wns());
    EXPECT_GE(live.edit_work() - before, count);
    live.rollback(mark);
    EXPECT_FLOAT_EQ(live.wns(), original);
  }
}

TEST(FastEngine, IncrementalSetupCreditTracksCompetingLaunchesAcrossRollback) {
  Bench b({1});
  const auto clk = b.netlist->add_input_port("clk"), data = b.netlist->add_input_port("data");
  const auto buf = b.cell("BUF"), ff = b.cell("FF"), gate = b.cell("XOR2");
  const auto ck = b.pin(ff, "CLK"), sink = b.pin(gate, "B"), d = b.pin(ff, "D");
  b.netlist->connect(b.port_pin(clk), b.pin(buf, "A"));
  b.link(buf, "Y", ff, "CLK");
  b.link(ff, "Q", gate, "A");
  b.netlist->connect(b.port_pin(data), sink);
  b.link(gate, "Y", ff, "D");
  b.netlist->finalize();
  auto c = single_clock(200);
  c.clocks[0].propagated = true;
  c.clock_derates.cell = {.75f, 1.25f};
  c.clock_derates.net = {.8f, 1.2f};
  c.inputs = {
      {"data", "clk", 0, 50}
  };
  fast::Wire_model wire;
  wire.sink_delay_ps.resize(b.netlist->pins());
  wire.sink_delay_ps[ck] = 10;
  fast::Engine live(*b.netlist, c);
  live.set_wire(wire);
  live.evaluate();
  const auto original = live.wns();
  const auto mark = live.mark();
  bool credit_changed = false;
  for (const auto delay : {10.f, 60.f, 65.f, 70.f, 75.f, 80.f, 100.f, 60.f, 0.f}) {
    const auto raw = live.arrival(d, 0, 0);
    const auto slack = live.wns();
    live.set_net_wire(b.netlist->net_of(sink), std::array{0.f}, std::array{sink}, std::array{delay}, std::array{0.f});
    wire.sink_delay_ps[sink] = delay;
    fast::Engine full(*b.netlist, c);
    full.set_wire(wire);
    full.evaluate();
    EXPECT_EQ(live.wns(), full.wns()) << delay;
    EXPECT_EQ(live.tns(), full.tns()) << delay;
    EXPECT_EQ(live.endpoint_setup_slack(d), full.endpoint_setup_slack(d)) << delay;
    credit_changed |= raw == live.arrival(d, 0, 0) && slack != live.wns();
  }
  EXPECT_TRUE(credit_changed);
  live.rollback(mark);
  EXPECT_EQ(live.wns(), original);
}

// Launches share more or less of the clock tree with each capture, and their paths meet many times: every endpoint has the slack
// of the worst launch when only that one is timed.
TEST(FastEngine, SetupCreditFindsTheWorstLaunchThroughReconvergentLogic) {
  Bench b({1}, fixed_delay_gate());
  std::minstd_rand random(5);
  const auto pick = [&](const std::vector<uint32_t>& from) { return from[random() % from.size()]; };
  std::vector<uint32_t> flops, launches;
  const auto clk = b.netlist->add_input_port("clk"), root = b.cell("BUF");
  b.netlist->connect(b.port_pin(clk), b.pin(root, "A"));
  for (int i = 0; i < 3; ++i) {
    const auto branch = b.cell("BUF");
    b.link(root, "Y", branch, "A");
    for (int j = 0; j < 2; ++j) {
      const auto leaf = b.cell("BUF");
      b.link(branch, "Y", leaf, "A");
      for (int k = 0; k < 3; ++k) {
        flops.push_back(b.cell("FF"));
        b.link(leaf, "Y", flops.back(), "CLK");
      }
    }
  }
  auto constraints = single_clock(400);
  for (int i = 0; i < 4; ++i) {
    const auto name = "in" + std::to_string(i);
    launches.push_back(b.port_pin(b.netlist->add_input_port(name)));
    constraints.inputs.push_back({name, "clk", static_cast<float>(random() % 60), 50});
  }
  for (const auto ff : flops) {
    launches.push_back(b.pin(ff, "Q"));
  }
  auto signals = launches;
  for (int i = 0; i < 150; ++i) {
    const auto gate = b.cell("ORC");
    b.netlist->connect(pick({signals.end() - 20, signals.end()}), b.pin(gate, "A"));
    b.netlist->connect(pick(signals), b.pin(gate, "B"));
    signals.push_back(b.pin(gate, "Y"));
  }
  for (const auto ff : flops) {
    b.netlist->connect(pick({signals.end() - 40, signals.end()}), b.pin(ff, "D"));
  }
  b.netlist->finalize();
  constraints.clocks[0].propagated = true;
  constraints.clock_derates.cell = {.6f, 1.4f};
  fast::Wire_model wire;
  wire.sink_delay_ps.resize(b.netlist->pins());
  for (auto& delay : wire.sink_delay_ps) {
    delay = static_cast<float>(random() % 8);
  }
  struct Worst {
    float slack = std::numeric_limits<float>::infinity(), arrival = 0;
    uint32_t launch = fast::no_index, last = fast::no_index;
  };
  std::vector<Worst> worst(flops.size());
  for (const auto launch : launches) {
    auto alone = constraints;
    std::ranges::copy_if(launches, std::back_inserter(alone.cut_pins), [&](auto other) { return other != launch; });
    fast::Engine engine(*b.netlist, alone);
    engine.set_wire(wire);
    engine.evaluate();
    for (size_t i = 0; i < flops.size(); ++i) {
      const auto d = b.pin(flops[i], "D");
      if (const float slack = engine.endpoint_setup_slack(d); slack < worst[i].slack) {
        worst[i].slack = slack;
        worst[i].launch = launch;
      }
      if (const float arrival = std::max(engine.arrival(d, 0, 0), engine.arrival(d, 0, 1)); arrival > worst[i].arrival) {
        worst[i].arrival = arrival;
        worst[i].last = launch;
      }
    }
  }
  fast::Engine engine(*b.netlist, constraints);
  engine.set_wire(wire);
  engine.evaluate();
  int passed_over = 0;  // endpoints whose latest launch shares so much of the clock that another one is worse
  for (size_t i = 0; i < flops.size(); ++i) {
    const auto d = b.pin(flops[i], "D");
    EXPECT_NEAR(engine.endpoint_setup_slack(d), worst[i].slack, 1e-3) << i;
    const auto path = engine.worst_path(d);
    ASSERT_FALSE(path.empty());
    EXPECT_EQ(b.netlist->cell_of(path.front().pin), b.netlist->cell_of(worst[i].launch)) << i;
    passed_over += worst[i].last != worst[i].launch;
  }
  EXPECT_GT(passed_over, 2);
}

TEST(FastEngine, HoldCommonPathCreditRespectsACompetingExternalLaunch) {
  Bench b({1}, R"lib(cell(LOAD) { pin(A) { direction : input; rise_capacitance : 4; rise_capacitance_range(2, 4); } })lib");
  const auto clk = b.netlist->add_input_port("clk"), data = b.netlist->add_input_port("data");
  const auto buf = b.cell("BUF"), flop = b.cell("FF"), extra = b.cell("LOAD"), gate = b.cell("XOR2");
  b.netlist->connect(b.port_pin(clk), b.pin(buf, "A"));
  b.link(buf, "Y", flop, "CLK");
  b.link(buf, "Y", extra, "A");
  b.link(flop, "Q", gate, "A");
  b.netlist->connect(b.port_pin(data), b.pin(gate, "B"));
  b.link(gate, "Y", flop, "D");
  b.netlist->finalize();
  const auto d = b.pin(flop, "D"), ck = b.pin(flop, "CLK");
  // The feedback path and external input meet at a nonunate gate. Its inputs
  // have the same rise slew, and the flop launches at 26 + 30 = 56 ps.
  for (const auto& [io_launch, allowed] : {
           std::pair{75.f, 4.f},
           {57.f, 1.f},
           {55.f, 0.f}
  }) {
    auto constraints = single_clock(200);
    constraints.clocks[0].propagated = true;
    constraints.inputs.push_back({"data", "clk", io_launch, 50});
    fast::Engine engine(*b.netlist, constraints);
    engine.evaluate();
    ASSERT_NEAR(engine.clock_edge(ck, 0, 0, false).arrival - engine.clock_edge(ck, 0, 0, true).arrival, 4, 1e-5);
    const auto raw = std::min(engine.early_arrival(d, 0) - 4, engine.early_arrival(d, 1) - 6) - engine.clock_edge(ck, 0, 0, false).arrival;
    EXPECT_NEAR(engine.hold_slack(d) - raw, allowed, 1e-4) << io_launch;
    const auto path = engine.worst_hold_path(d);
    EXPECT_FLOAT_EQ(path.slack_ps, engine.hold_slack(d));
    EXPECT_EQ(path.capture, ck);
    EXPECT_EQ(path.launch, io_launch == 75.f ? ck : fast::no_index);
  }
}

TEST(FastEngine, HoldCreditsTheCommonClockOfTwoCompetingRegisters) {
  Bench b({1}, R"lib(cell(LOAD) { pin(A) { direction : input; rise_capacitance : 4; rise_capacitance_range(2, 4); } })lib");
  const auto clk = b.netlist->add_input_port("clk");
  const auto buf = b.cell("BUF"), first = b.cell("FF"), second = b.cell("FF"), extra = b.cell("LOAD"), gate = b.cell("XOR2");
  b.netlist->connect(b.port_pin(clk), b.pin(buf, "A"));
  b.link(buf, "Y", first, "CLK");
  b.link(buf, "Y", second, "CLK");
  b.link(buf, "Y", extra, "A");
  b.link(first, "Q", gate, "A");
  b.link(second, "Q", gate, "B");
  b.link(gate, "Y", first, "D");
  b.netlist->finalize();
  auto constraints = single_clock(200);
  constraints.clocks[0].propagated = true;
  fast::Engine engine(*b.netlist, constraints);
  engine.evaluate();
  const auto d = b.pin(first, "D"), ck = b.pin(first, "CLK");
  const auto raw = std::min(engine.early_arrival(d, 0) - 4, engine.early_arrival(d, 1) - 6) - engine.clock_edge(ck, 0, 0, false).arrival;
  EXPECT_NEAR(engine.hold_slack(d) - raw, 4, 1e-4);
}

// A pin that the launch and the capture share cannot be early for one and late for the other. With opposite edges, as in a path of half a
// cycle, each edge has a spread of its own there, and only the smaller one is surely common. The timer credits it on request.
TEST(FastEngine, OppositeEdgesShareTheSmallerSpreadOfTheirCommonClockPins) {
  for (const bool opposite : {false, true}) {
    Bench b({1},
            R"lib(cell(LOAD) { pin(A) { direction : input; rise_capacitance : 9; rise_capacitance_range(4, 9);
                               fall_capacitance : 7; fall_capacitance_range(4, 7); } })lib",
            {.opposite_credit = opposite});
    const auto clk = b.netlist->add_input_port("clk");
    const auto shared = b.cell("BUF"), branch = b.cell("BUF"), load = b.cell("LOAD"), other = b.cell("LOAD");
    const auto launch = b.cell("FF"), rising = b.cell("FF"), falling = b.cell("NEGFF");
    b.netlist->connect(b.port_pin(clk), b.pin(shared, "A"));
    b.link(shared, "Y", load, "A");
    b.link(shared, "Y", launch, "CLK");
    b.link(shared, "Y", branch, "A");
    b.link(branch, "Y", other, "A");
    b.link(branch, "Y", rising, "CLK");
    b.link(branch, "Y", falling, "CLK");
    b.link(launch, "Q", rising, "D");
    b.link(launch, "Q", falling, "D");
    b.netlist->finalize();
    auto constraints = single_clock(200);
    constraints.clocks[0].propagated = true;
    fast::Engine engine(*b.netlist, constraints);
    engine.evaluate();
    const auto spread = [&](uint32_t cell, unsigned t) {
      const auto pin = b.pin(cell, "Y");
      return engine.clock_edge(pin, 0, t, false).arrival - engine.clock_edge(pin, 0, t, true).arrival;
    };
    EXPECT_NEAR(spread(shared, 0), 2 * 5, 1e-4);
    EXPECT_NEAR(spread(shared, 1), 2 * 3, 1e-4);
    EXPECT_GT(spread(branch, 1), spread(shared, 1)) << "not shared: no credit for it";
    const auto credit = [&](uint32_t cell, unsigned capture_edge, float opens, float setup, float setup_fall) {
      const auto data = b.pin(cell, "D");
      const auto until = opens + engine.clock_edge(b.pin(cell, "CLK"), 0, capture_edge, true).arrival;
      return engine.endpoint_setup_slack(data) - std::min(until - setup - engine.arrival(data, 0, 0), until - setup_fall - engine.arrival(data, 0, 1));
    };
    EXPECT_NEAR(credit(rising, 0, 200, 10, 12), 10, 1e-3);
    EXPECT_NEAR(credit(falling, 1, 100, 10, -inf), opposite ? 6 : 0, 1e-3);
  }
}

TEST(FastEngine, DiscreteGateChecksLatchDataOnlyWhenClockPathsMatch) {
  const std::string gates = R"lib(cell(LAT) {
    latch(IQ, IQN) { enable : "!G"; data_in : "D"; }
    pin(G) { direction : input; }
    pin(D) { direction : input;
      timing() { related_pin : G; timing_type : setup_rising;
        rise_constraint(scalar) { values("10"); } fall_constraint(scalar) { values("10"); } }
      timing() { related_pin : G; timing_type : hold_rising;
        rise_constraint(scalar) { values("4"); } fall_constraint(scalar) { values("4"); } }
    }
    pin(Q) { direction : output; function : "IQ"; }
  }
  cell(AND_GATE) {
    pin(C) { direction : input; } pin(E) { direction : input; } pin(F) { direction : input; }
    pin(Y) { direction : output; function : "C & E & F";
      timing() { related_pin : C; timing_sense : positive_unate; timing_type : combinational;
        cell_rise(scalar) { values("12"); } cell_fall(scalar) { values("15"); }
        rise_transition(scalar) { values("5"); } fall_transition(scalar) { values("6"); } }
    }
  })lib";
  for (bool supported_hold : {true, false}) {
    auto library = gates;
    if (!supported_hold) {
      library.replace(library.find("hold_rising"), 11, "hold_falling");
    }
    Bench b({1}, library);
    const auto clk = b.netlist->add_input_port("clk"), enable = b.netlist->add_input_port("enable");
    const auto buffer = b.cell("BUF"), capture = b.cell("FF"), latch = b.cell("LAT"), gate = b.cell("AND_GATE");
    const auto ordinary = b.cell("LAT"), second = b.cell("LAT");
    b.netlist->connect(b.port_pin(clk), b.pin(buffer, "A"));
    b.link(buffer, "Y", latch, "G");
    b.link(buffer, "Y", gate, "C");
    b.netlist->connect(b.port_pin(enable), b.pin(latch, "D"));
    b.netlist->connect(b.port_pin(enable), b.pin(ordinary, "G"));
    b.link(latch, "Q", gate, "E");
    b.link(buffer, "Y", second, "G");
    b.netlist->connect(b.port_pin(enable), b.pin(second, "D"));
    b.link(second, "Q", gate, "F");
    b.link(gate, "Y", capture, "CLK");
    b.netlist->finalize();
    ASSERT_EQ(b.netlist->discrete_clock_gates().size(), 1u);
    EXPECT_EQ(b.netlist->has_unchecked_clock_gate(), !supported_hold);
    EXPECT_TRUE(b.netlist->untimed(b.pin(ordinary, "D")));
    EXPECT_TRUE(b.netlist->untimed(b.pin(latch, "Q")));
    auto constraints = single_clock(200);
    constraints.clocks.front().propagated = true;
    fast::Engine timer(*b.netlist, constraints);
    timer.evaluate();
    EXPECT_EQ(timer.gate_checks(b.pin(latch, "D")).complete, supported_hold);
    EXPECT_FALSE(timer.clock_network(b.pin(latch, "D")));
    EXPECT_NEAR(timer.clock_edge(b.pin(capture, "CLK"), 0, 0, true).arrival, 32, .001);
    EXPECT_NEAR(timer.required(b.pin(latch, "D"), 0, 0), 210, .001);
    if (supported_hold) {
      EXPECT_NEAR(timer.hold_slack(b.pin(latch, "D")), -24, .001);
      EXPECT_NEAR(timer.hold_slack(b.pin(second, "D")), -24, .001);
      constraints.clocks.front().propagated = false;
      fast::Options estimate;
      estimate.predict_gate_insertion = true;
      fast::Engine ideal(*b.netlist, constraints, estimate);
      ideal.evaluate();
      EXPECT_NEAR(ideal.gate_insertion_ps(b.pin(latch, "G"), 0, 0), 12, .001);
      EXPECT_NEAR(ideal.required(b.pin(latch, "D"), 0, 0), 178, .001);
      EXPECT_NEAR(ideal.required(b.pin(second, "D"), 0, 0), 178, .001);
    } else {
      EXPECT_TRUE(std::ranges::any_of(timer.report().unsupported, [](const auto& why) { return why.find("closing-edge") != std::string::npos; }));
    }
  }
}

TEST(FastEngine, SampledGateUsesTheInactiveEdgeAndItsBranchDelay) {
  const std::string gates = R"lib(
  cell(SAMPLE) {
    ff(IQ, IQN) { clocked_on : "!CLK"; next_state : "D"; }
    pin(CLK) { direction : input; clock : true; }
    pin(D) { direction : input;
      timing() { related_pin : CLK; timing_type : setup_falling;
        rise_constraint(scalar) { values("10"); } fall_constraint(scalar) { values("12"); } }
      timing() { related_pin : CLK; timing_type : hold_falling;
        rise_constraint(scalar) { values("4"); } fall_constraint(scalar) { values("6"); } }
    }
    pin(Q) { direction : output; function : "IQ";
      timing() { related_pin : CLK; timing_type : falling_edge;
        cell_rise(scalar) { values("30"); } cell_fall(scalar) { values("40"); } }
    }
  }
  cell(AND_GATE) {
    pin(C) { direction : input; } pin(E) { direction : input; }
    pin(Y) { direction : output; function : "C & E";
      timing() { related_pin : C; timing_sense : positive_unate; timing_type : combinational;
        cell_rise(scalar) { values("12"); } cell_fall(scalar) { values("15"); }
        rise_transition(scalar) { values("5"); } fall_transition(scalar) { values("6"); } }
    }
  })lib";
  for (bool invert : {false, true}) {
    for (bool wrong_edge : {false, true}) {
      if (invert && wrong_edge) {
        continue;
      }
      auto lib = gates;
      if (wrong_edge) {
        // A mutually consistent pair can still be on the wrong edge for the storage.
        lib.replace(lib.find("setup_falling"), 13, "setup_rising");
        lib.replace(lib.find("hold_falling"), 12, "hold_rising");
      }
      Bench b({1}, lib);
      const auto clk = b.netlist->add_input_port("clk"), enable = b.netlist->add_input_port("enable");
      const auto sample = b.cell(invert ? "FF" : "SAMPLE"), gate = b.cell("AND_GATE"), capture = b.cell("FF");
      const auto ck = b.pin(sample, "CLK"), d = b.pin(sample, "D");
      if (invert) {
        const auto inv = b.cell("INV");
        b.netlist->connect(b.port_pin(clk), b.pin(inv, "A"));
        b.netlist->connect(b.pin(inv, "Y"), ck);
      } else {
        b.netlist->connect(b.port_pin(clk), ck);
      }
      b.netlist->connect(b.port_pin(enable), d);
      b.netlist->connect(b.port_pin(clk), b.pin(gate, "C"));
      b.link(sample, "Q", gate, "E");
      b.link(gate, "Y", capture, "CLK");
      b.netlist->finalize();
      ASSERT_EQ(b.netlist->discrete_clock_gates().size(), 1u);
      EXPECT_TRUE(b.netlist->gating_storage(sample));
      EXPECT_FALSE(b.netlist->gating_latch(sample));
      EXPECT_FALSE(b.netlist->gating_storage(capture));
      EXPECT_EQ(b.netlist->has_unchecked_clock_gate(), wrong_edge);
      auto c = single_clock(200);
      c.clocks.front().high_ps = 73;
      c.inputs.push_back({"enable", "clk", 60, 0});
      fast::Engine ideal(*b.netlist, c);
      ideal.evaluate();
      EXPECT_EQ(ideal.gate_checks(d).complete, !wrong_edge);
      EXPECT_FALSE(ideal.report().unsupported_clock_phase);
      if (wrong_edge) {
        EXPECT_TRUE(std::isfinite(ideal.endpoint_setup_slack(d)));
        EXPECT_TRUE(std::isfinite(ideal.hold_slack(d)));
        continue;
      }
      EXPECT_EQ(ideal.endpoint_clock(d), "clk/fall");
      EXPECT_EQ(ideal.gate_checks(d).setup_edges, invert ? 1u : 2u);
      EXPECT_FLOAT_EQ(ideal.endpoint_setup_slack(d), 73 - 12 - 60);
      EXPECT_FLOAT_EQ(ideal.hold_slack(d), 60 + (200 - 73) - 6);
      fast::Options options;
      options.predict_gate_insertion = true;
      fast::Engine predicted(*b.netlist, c, options);
      predicted.evaluate();
      EXPECT_FLOAT_EQ(predicted.gate_checks(d).reserve_ps, 15);
      EXPECT_FLOAT_EQ(predicted.endpoint_setup_slack(d), ideal.endpoint_setup_slack(d) - 15);
      EXPECT_FLOAT_EQ(predicted.hold_slack(d), ideal.hold_slack(d));
      c.clocks.front().propagated = true;
      fast::Engine propagated(*b.netlist, c, options);
      propagated.evaluate();
      EXPECT_TRUE(propagated.gate_checks(d).complete);
      EXPECT_FLOAT_EQ(propagated.gate_checks(d).reserve_ps, 0);
      const auto insertion = propagated.clock_edge(ck, 0, !invert, false).arrival;
      EXPECT_FLOAT_EQ(insertion, invert ? 12 : 0);
      EXPECT_FLOAT_EQ(propagated.endpoint_setup_slack(d), ideal.endpoint_setup_slack(d) + insertion);
      EXPECT_FLOAT_EQ(propagated.hold_slack(d), ideal.hold_slack(d) - insertion);
    }
  }
}

namespace {
// Cells with fixed delays for the enable of a clock gate: 30 ps rising and 40 ps falling behind a register, 5 ps from the
// opening edge of a latch and 8 ps through it, 12 and 15 ps through a gate.
std::string enable_cells() {
  const auto delays = [](int rise, int fall) {
    return std::format("cell_rise(scalar) {{ values(\"{}\"); }} cell_fall(scalar) {{ values(\"{}\"); }} ", rise, fall);
  };
  const auto checks = [](std::string clock, std::string edge) {
    return "timing() { related_pin : " + clock + "; timing_type : setup_" + edge
           + "; rise_constraint(scalar) { values(\"2\"); } fall_constraint(scalar) { values(\"2\"); } } timing() { related_pin : " + clock
           + "; timing_type : hold_" + edge + "; rise_constraint(scalar) { values(\"1\"); } fall_constraint(scalar) { values(\"1\"); } } ";
  };
  std::string text;
  for (const bool falling : {false, true}) {
    const std::string edge = falling ? "falling" : "rising";
    text += "cell(" + std::string(falling ? "DROP" : "RISE") + ") { ff(IQ, IQN) { clocked_on : \"" + (falling ? "!CLK" : "CLK")
            + "\"; next_state : \"D\"; } pin(CLK) { direction : input; clock : true; } pin(D) { direction : input; " + checks("CLK", edge)
            + "} pin(Q) { direction : output; function : \"IQ\"; timing() { related_pin : CLK; timing_type : " + edge + "_edge; " + delays(30, 40)
            + "} } }\n";
  }
  text += "cell(LOW) { latch(IQ, IQN) { enable : \"!G\"; data_in : \"D\"; } pin(G) { direction : input; } pin(D) { direction : input; "
          + checks("G", "rising") + "} pin(Q) { direction : output; function : \"IQ\"; timing() { related_pin : D; timing_sense : positive_unate; "
          + delays(8, 8) + "} timing() { related_pin : G; timing_type : falling_edge; " + delays(5, 5) + "} } }\n";
  for (const auto& [name, function] : {std::pair{"AND_GATE", "C & E"}, {"OR_GATE", "C | E"}}) {
    text += "cell(" + std::string(name) + ") { pin(C) { direction : input; } pin(E) { direction : input; } pin(Y) { direction : output; function : \""
            + function + "\"; ";
    for (const auto* input : {"C", "E"}) {
      text += "timing() { related_pin : " + std::string(input) + "; timing_sense : positive_unate; " + delays(12, 15) + "} ";
    }
    text += "} }\n";
  }
  return text;
}
}  // namespace

// The enable of a gate may only change while the clock holds its output still. The edge that opens the gate checks setup, the
// one that closes it hold, both where the clock reaches the gate.
TEST(FastEngine, GateEnableIsCheckedAtTheEdgesOfItsGate) {
  Bench b({1}, enable_cells());
  const auto clk = b.netlist->add_input_port("clk");
  struct Arm {
    uint32_t enable, clock;
    bool opens_low;
    float setup, hold;
  };
  std::vector<Arm> arms;
  // Launched on the closing edge, and once on the opening one: then the enable has to outlast the whole pulse.
  for (const auto& [storage, type, opens_low, setup, hold] :
       {std::tuple{"DROP", "AND_GATE", false, 200.f - 73 - 40, 30.f}, {"RISE", "OR_GATE", true, 73.f - 40, 30.f}, {"RISE", "AND_GATE", false, 200.f - 40, 30.f - 73}}) {
    const auto flop = b.cell(storage), gate = b.cell(type), buffer = b.cell("BUF"), capture = b.cell("RISE");
    b.netlist->connect(b.port_pin(clk), b.pin(flop, "CLK"));
    b.netlist->connect(b.port_pin(clk), b.pin(buffer, "A"));
    b.link(buffer, "Y", gate, "C");
    b.link(flop, "Q", gate, "E");
    b.link(gate, "Y", capture, "CLK");
    arms.push_back({b.pin(gate, "E"), b.pin(gate, "C"), opens_low, setup, hold});
  }
  b.netlist->finalize();
  auto c = single_clock(200);
  c.clocks.front().high_ps = 73;
  fast::Engine ideal(*b.netlist, c);
  ideal.evaluate();
  auto actual = c;
  actual.clocks.front().propagated = true;
  fast::Engine timer(*b.netlist, actual);
  timer.evaluate();
  for (const auto& arm : arms) {
    EXPECT_FLOAT_EQ(ideal.endpoint_setup_slack(arm.enable), arm.setup);
    EXPECT_FLOAT_EQ(ideal.hold_slack(arm.enable), arm.hold);
    EXPECT_EQ(ideal.capture_pins(arm.enable), std::vector{arm.clock});
    const auto open = timer.clock_edge(arm.clock, 0, arm.opens_low, true).arrival, close = timer.clock_edge(arm.clock, 0, !arm.opens_low, false).arrival;
    EXPECT_GT(std::min(open, close), 15);
    EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(arm.enable), arm.setup + open);
    EXPECT_FLOAT_EQ(timer.hold_slack(arm.enable), arm.hold - close);
    EXPECT_EQ(timer.worst_hold_path(arm.enable).capture, arm.clock);
  }
  // An edit of the clock wire in front of a gate moves its check as an evaluation from scratch does.
  const auto& arm = arms.front();
  const auto net = b.netlist->net_of(arm.clock);
  const auto before = timer.endpoint_setup_slack(arm.enable);
  const auto mark = timer.mark();
  timer.set_net_wire(net, std::array{1.f}, std::array{arm.clock}, std::array{31.f}, std::array{0.f});
  timer.evaluate_edits();
  fast::Wire_model wire;
  wire.net_cap_ff.assign(b.netlist->nets(), 0);
  wire.sink_delay_ps.assign(b.netlist->pins(), 0);
  wire.net_cap_ff[net] = 1;
  wire.sink_delay_ps[arm.clock] = 31;
  fast::Engine fresh(*b.netlist, actual);
  fresh.set_wire(std::move(wire));
  fresh.evaluate();
  EXPECT_GT(timer.endpoint_setup_slack(arm.enable), before + 20);
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(arm.enable), fresh.endpoint_setup_slack(arm.enable));
  EXPECT_FLOAT_EQ(timer.hold_slack(arm.enable), fresh.hold_slack(arm.enable));
  timer.rollback(mark);
  EXPECT_FLOAT_EQ(timer.settled_slack(arm.enable), before);
}

TEST(FastEngine, GateEnableIsTimedThroughItsTransparentLatch) {
  Bench b({1}, enable_cells());
  const auto clk = b.netlist->add_input_port("clk"), enable = b.netlist->add_input_port("enable");
  const auto latch = b.cell("LOW"), gate = b.cell("AND_GATE"), capture = b.cell("RISE");
  b.netlist->connect(b.port_pin(clk), b.pin(latch, "G"));
  b.netlist->connect(b.port_pin(clk), b.pin(gate, "C"));
  b.netlist->connect(b.port_pin(enable), b.pin(latch, "D"));
  b.link(latch, "Q", gate, "E");
  b.link(gate, "Y", capture, "CLK");
  b.netlist->finalize();
  ASSERT_TRUE(b.netlist->gating_latch(latch));
  EXPECT_FALSE(b.netlist->has_unchecked_clock_gate());
  const auto data = b.pin(latch, "D"), control = b.pin(gate, "E");
  // Before the latch opens (73 ps) the opening edge launches. Later data passes it, and the gate leaves less time than the
  // closing edge of the latch.
  for (const auto& [arrival, slack] : {std::pair{40.f, 200.f - 73 - 5}, {150.f, 200.f - 150 - 8}}) {
    auto c = single_clock(200);
    c.clocks.front().high_ps = 73;
    c.inputs.push_back({"enable", "clk", arrival, 0});
    fast::Engine timer(*b.netlist, c);
    timer.evaluate();
    EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(data), 200 - 2 - arrival);
    EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(control), slack);
    EXPECT_FLOAT_EQ(timer.hold_slack(control), 5);
    // With balanced leaves as time zero the gate has to switch before them, whatever stores its enable.
    fast::Options estimate;
    estimate.predict_gate_insertion = true;
    fast::Engine predicted(*b.netlist, c, estimate);
    predicted.evaluate();
    EXPECT_FLOAT_EQ(predicted.endpoint_setup_slack(control), slack - 12);
  }
}

// The credit for the common part of two clock paths looks no further back than to the output of a latch. The worst path goes on to the
// register in front of it, and the input of the latch gets the credit of that register.
TEST(FastEngine, TheWorstPathGoesThroughAnOpenLatch) {
  Bench b({1}, enable_cells());
  const auto clk = b.netlist->add_input_port("clk");
  const auto root = b.cell("BUF"), launch = b.cell("RISE"), first = b.cell("BUF"), second = b.cell("BUF"), latch = b.cell("LOW"), gate = b.cell("AND_GATE"),
             capture = b.cell("RISE");
  b.netlist->connect(b.port_pin(clk), b.pin(root, "A"));
  b.link(root, "Y", launch, "CLK");
  b.link(root, "Y", latch, "G");
  b.link(root, "Y", gate, "C");
  b.link(launch, "Q", first, "A");
  b.link(first, "Y", second, "A");
  b.link(second, "Y", latch, "D");
  b.link(latch, "Q", gate, "E");
  b.link(gate, "Y", capture, "CLK");
  b.link(launch, "Q", capture, "D");
  b.netlist->finalize();
  ASSERT_TRUE(b.netlist->gating_latch(latch));
  auto c = single_clock(200);
  c.clocks.front().propagated = true;
  c.clocks.front().high_ps = 5;  // the latch is open long before the data comes
  fast::Engine nominal(*b.netlist, c);
  nominal.evaluate();
  c.clock_derates.cell = {.9f, 1.1f};
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  const auto data = b.pin(latch, "D");
  EXPECT_NEAR(timer.endpoint_setup_slack(data), nominal.endpoint_setup_slack(data), 1e-3);  // both clock paths are the root buffer
  for (const auto endpoint : {data, b.pin(gate, "E")}) {
    const auto path = timer.worst_path(endpoint);
    ASSERT_GE(path.size(), 7u);
    EXPECT_EQ(path.front().pin, b.pin(launch, "CLK"));
    EXPECT_EQ(path.back().pin, endpoint);
    for (const auto cell : {first, second}) {
      EXPECT_TRUE(std::ranges::contains(path, b.pin(cell, "Y"), &fast::Path_point::pin));
    }
    EXPECT_TRUE(std::ranges::is_sorted(path, {}, &fast::Path_point::arrival_ps));
  }
}

// An enable that depends on the registers behind its gate is no loop: only the clock goes through the gate. A cut would
// fall on the logic in front of the latch, and the paths through that logic to other registers would lose their arcs.
TEST(FastEngine, AnEnableBehindItsOwnGateIsNoLoop) {
  Bench b({1}, enable_cells());
  const auto clk = b.netlist->add_input_port("clk"), other = b.netlist->add_input_port("other");
  // The logic has the lowest pins: among equals the cut falls there.
  const auto logic = b.cell("AND_GATE"), state = b.cell("RISE"), latch = b.cell("LOW"), gate = b.cell("AND_GATE"), capture = b.cell("RISE");
  b.netlist->connect(b.port_pin(clk), b.pin(latch, "G"));
  b.netlist->connect(b.port_pin(clk), b.pin(gate, "C"));
  b.netlist->connect(b.port_pin(clk), b.pin(capture, "CLK"));
  b.netlist->connect(b.port_pin(other), b.pin(logic, "E"));
  b.link(state, "Q", logic, "C");
  b.link(logic, "Y", latch, "D");
  b.link(logic, "Y", capture, "D");
  b.link(latch, "Q", gate, "E");
  b.link(gate, "Y", state, "CLK");
  b.netlist->finalize();
  EXPECT_TRUE(b.netlist->loop_pins().empty());
  EXPECT_EQ(b.netlist->order().size(), b.netlist->pins());
  auto c = single_clock(200);
  c.clocks.front().high_ps = 73;
  c.inputs.push_back({"other", "clk", 0, 0});
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  // The falling output of the register, the gate, the check.
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(b.pin(capture, "D")), 200 - 40 - 15 - 2);
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(b.pin(latch, "D")), 200 - 40 - 15 - 2);
  EXPECT_TRUE(std::isfinite(timer.endpoint_setup_slack(b.pin(gate, "E"))));
}

// Buffering the clock of the first gate can leave the second gate and its enable latch behind different copies of it.
TEST(FastEngine, ASecondGateIsClockedBesideACopyOfTheFirst) {
  for (const bool copies : {true, false}) {
    Bench b({1}, enable_cells());
    const auto clk = b.netlist->add_input_port("clk");
    const std::array enables{b.netlist->add_input_port("e0"), b.netlist->add_input_port("e1"), b.netlist->add_input_port("e2")};
    const auto latch = [&](uint32_t enable) {
      const auto cell = b.cell("LOW");
      b.netlist->connect(b.port_pin(enable), b.pin(cell, "D"));
      return cell;
    };
    const auto outer = latch(enables[0]), other = latch(enables[1]), inner = latch(enables[2]);
    const auto first = b.cell("AND_GATE"), copy = b.cell("AND_GATE"), second = b.cell("AND_GATE"), state = b.cell("RISE"), capture = b.cell("RISE");
    for (const auto pin : {b.pin(outer, "G"), b.pin(other, "G"), b.pin(first, "C"), b.pin(copy, "C"), b.pin(capture, "CLK")}) {
      b.netlist->connect(b.port_pin(clk), pin);
    }
    b.link(outer, "Q", first, "E");
    b.link(copies ? outer : other, "Q", copy, "E");
    b.link(first, "Y", second, "C");
    b.link(copy, "Y", inner, "G");
    b.link(inner, "Q", second, "E");
    b.link(second, "Y", state, "CLK");
    b.link(state, "Q", capture, "D");
    b.netlist->finalize();
    fast::Engine timer(*b.netlist, single_clock(200));
    timer.evaluate();
    EXPECT_EQ(b.netlist->discrete_clock_gates().contains(b.pin(second, "Y")), copies);
    EXPECT_EQ(b.netlist->gating_latch(inner), copies);
    if (copies) {
      EXPECT_EQ(b.netlist->discrete_clock_gates().size(), 3u);
      EXPECT_EQ(timer.report().unclocked_flops, 0u);
      EXPECT_TRUE(timer.clock_network(b.pin(state, "CLK")));
      EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(b.pin(capture, "D")), 200 - 40 - 2);
    }
  }
}

// An AND and a NAND implement the two arms. Only an active-low clock
// input at the second gate compensates for the inverted copy.
TEST(FastEngine, ComplementaryClockCopiesPreserveEnableFeedbackChecks) {
  const auto library = enable_cells() + R"lib(
  cell(INVERTED_COPY) {
    pin(C) { direction : input; } pin(E) { direction : input; }
    pin(Y) { direction : output; function : "!(C & E)";
      timing() { related_pin : C; timing_sense : negative_unate; timing_type : combinational;
        cell_rise(scalar) { values("12"); } cell_fall(scalar) { values("15"); }
        rise_transition(scalar) { values("5"); } fall_transition(scalar) { values("6"); } }
      timing() { related_pin : E; timing_sense : negative_unate; timing_type : combinational;
        cell_rise(scalar) { values("12"); } cell_fall(scalar) { values("15"); }
        rise_transition(scalar) { values("5"); } fall_transition(scalar) { values("6"); } }
    }
  })lib";
  for (bool active_low : {false, true}) {
    for (bool same_enable : {false, true}) {
      Bench b({1}, library);
      const auto clk = b.netlist->add_input_port("clk"), enable = b.netlist->add_input_port("enable");
      const auto outer = b.cell("LOW"), inner = b.cell("LOW"), first = b.cell("AND_GATE"), copy = b.cell("INVERTED_COPY");
      const auto invert = b.cell("INV"), second = b.cell(active_low ? "OR_GATE" : "AND_GATE"), state = b.cell("DROP");
      for (const auto pin : {b.pin(outer, "G"), b.pin(first, "C"), b.pin(copy, "C")}) {
        b.netlist->connect(b.port_pin(clk), pin);
      }
      b.netlist->connect(b.port_pin(enable), b.pin(outer, "D"));
      b.link(outer, "Q", first, "E");
      b.netlist->connect(same_enable ? b.pin(outer, "Q") : b.port_pin(enable), b.pin(copy, "E"));
      b.link(first, "Y", inner, "G");
      b.link(copy, "Y", second, "C");
      b.link(inner, "Q", invert, "A");
      b.link(invert, "Y", second, "E");
      b.link(second, "Y", state, "CLK");
      b.link(state, "Q", inner, "D");
      b.netlist->finalize();
      const bool valid = active_low && same_enable;
      EXPECT_EQ(b.netlist->gating_latch(inner), valid);
      EXPECT_EQ(b.netlist->loop_pins().empty(), valid);
      if (valid) {
        fast::Engine timer(*b.netlist, single_clock(200));
        timer.evaluate();
        EXPECT_TRUE(timer.report().unsupported.empty());
        EXPECT_EQ(timer.report().unclocked_flops, 0u);
        EXPECT_TRUE(timer.clock_network(b.pin(state, "CLK")));
        EXPECT_TRUE(std::isfinite(timer.endpoint_setup_slack(b.pin(inner, "D"))));
        EXPECT_TRUE(std::isfinite(timer.endpoint_setup_slack(b.pin(second, "E"))));
      }
    }
  }
}

// Without a clock at the gate its enable would arrive at the registers behind it and start paths there.
TEST(FastEngine, NothingIsLaunchedWhereNoClockArrives) {
  Bench b({1}, enable_cells());
  const auto clk = b.netlist->add_input_port("clk"), stray = b.netlist->add_input_port("stray"), enable = b.netlist->add_input_port("enable");
  const auto gate = b.cell("AND_GATE"), launch = b.cell("RISE"), capture = b.cell("RISE");
  b.netlist->connect(b.port_pin(stray), b.pin(gate, "C"));
  b.netlist->connect(b.port_pin(enable), b.pin(gate, "E"));
  b.link(gate, "Y", launch, "CLK");
  b.netlist->connect(b.port_pin(clk), b.pin(capture, "CLK"));
  b.link(launch, "Q", capture, "D");
  b.netlist->finalize();
  auto c = single_clock(200);
  c.inputs.push_back({"enable", "clk", 150, 0});
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  EXPECT_EQ(timer.report().unclocked_flops, 1u);
  EXPECT_EQ(timer.endpoint_setup_slack(b.pin(capture, "D")), inf);
  EXPECT_EQ(timer.hold_slack(b.pin(capture, "D")), inf);
  EXPECT_EQ(timer.report().wns_ps, 0);
}

// The slack of a latch input is its own check, however the engine got there. What lies behind the latch is checked there.
TEST(FastEngine, ALatchInputKeepsItsOwnSlackThroughEdits) {
  Bench b({1}, enable_cells());
  const auto clk = b.netlist->add_input_port("clk"), enable = b.netlist->add_input_port("enable");
  const auto latch = b.cell("LOW"), gate = b.cell("AND_GATE"), capture = b.cell("RISE");
  b.netlist->connect(b.port_pin(clk), b.pin(latch, "G"));
  b.netlist->connect(b.port_pin(clk), b.pin(gate, "C"));
  b.netlist->connect(b.port_pin(enable), b.pin(latch, "D"));
  b.link(latch, "Q", gate, "E");
  b.link(gate, "Y", capture, "CLK");
  b.netlist->finalize();
  auto c = single_clock(200);
  c.clocks.front().high_ps = 73;
  c.inputs.push_back({"enable", "clk", 193, 0});
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  const auto data = b.pin(latch, "D"), control = b.pin(gate, "E");
  // The latch still takes the data, the gate behind it gets it too late.
  ASSERT_GT(timer.endpoint_setup_slack(data), 0);
  ASSERT_LT(timer.endpoint_setup_slack(control), 0);
  const auto own = timer.endpoint_setup_slack(data), total = timer.report().tns_ps;
  timer.evaluate_edits();
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(data), own);
  EXPECT_FLOAT_EQ(timer.report().tns_ps, total);
}

TEST(FastEngine, PropagatedPulseUsesDutyCycleAndBothInsertionEdges) {
  Bench b({1, 2}, R"lib(
    cell(CHECK) {
      ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
      pin(CK) { direction : input; clock : true;
        min_pulse_width_high : 24;
        min_pulse_width_low : 55;
        timing() { related_pin : CK; timing_type : min_pulse_width;
          rise_constraint(scalar) { values("33"); } fall_constraint(scalar) { values("54"); } }
      }
      pin(D) { direction : input; }
      pin(Q) { direction : output; function : "IQ"; }
    })lib");
  const auto clk = b.netlist->add_input_port("clk");
  const auto buf = b.cell("BUF"), inv = b.cell("INV");
  const auto ff = b.cell("CHECK"), inverted = b.cell("CHECK"), missing = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(buf, "A"));
  b.netlist->connect(b.port_pin(clk), b.pin(inv, "A"));
  b.link(buf, "Y", ff, "CK");
  b.link(buf, "Y", missing, "CLK");
  b.link(inv, "Y", inverted, "CK");
  b.netlist->finalize();
  auto c = single_clock(100);
  c.clocks.front().propagated = true;
  c.clocks.front().high_ps = 30;
  fast::Engine timer(*b.netlist, c);
  timer.evaluate();
  for (size_t k = 0; k < 2; ++k) {
    const auto check = timer.pulse_check(b.pin(ff, "CK"), k);
    ASSERT_TRUE(check.supported);
    EXPECT_FLOAT_EQ(check.width_ps[0], 30 + 2 * (k + 1));
    EXPECT_FLOAT_EQ(check.width_ps[1], 70 - 2 * (k + 1));
    EXPECT_EQ(check.minimum_ps[0], 33);
    EXPECT_EQ(check.minimum_ps[1], 55);
    EXPECT_EQ(check.width_ps[0] < *check.minimum_ps[0], k == 0);
    const auto opposite = timer.pulse_check(b.pin(inverted, "CK"), k);
    ASSERT_TRUE(opposite.supported);
    EXPECT_NEAR(opposite.width_ps[0], 70 + 5 * (k + 1), .01);
    EXPECT_NEAR(opposite.width_ps[1], 30 - 5 * (k + 1), .01);
    EXPECT_FALSE(timer.pulse_check(b.pin(missing, "CLK"), k).supported);
  }
  c.clocks.front().high_ps = 99;
  fast::Engine narrow(*b.netlist, c);
  narrow.evaluate();
  EXPECT_LT(narrow.pulse_check(b.pin(ff, "CK"), 0).width_ps[1], 0);
  c.clocks.front().propagated = false;
  fast::Engine ideal(*b.netlist, c);
  ideal.evaluate();
  EXPECT_FALSE(ideal.pulse_check(b.pin(ff, "CK"), 0).supported);
}

TEST(FastEngine, ReferenceTablesEstimateButDoNotCoverActiveChecks) {
  for (const auto missing : {fast::Arc_kind::setup, fast::Arc_kind::hold}) {
    Bench b;
    auto& arcs = b.libraries[1].cells.at("FF").pins.at("D").arcs;
    const auto kind = missing == fast::Arc_kind::setup ? "setup_rising" : "hold_rising";
    ASSERT_EQ(std::erase_if(arcs, [&](const auto& a) { return a.type == kind; }), 1u);
    const lt::Library* libs[] = {&b.libraries[0], &b.libraries[1]};
    const std::string names[] = {"reference", "other"};
    b.types = fast::Cell_types::build(libs, names);
    const auto clk = b.netlist->add_input_port("clk"), data = b.netlist->add_input_port("d"), ff = b.cell("FF");
    b.link(clk, "o", ff, "CLK");
    b.link(data, "o", ff, "D");
    b.netlist->finalize();
    for (const bool active : {false, true}) {
      fast::Options opts;
      if (!active) {
        if (missing == fast::Arc_kind::setup) {
          opts.setup_corners = 1;
        } else {
          opts.hold_corner = 0;
        }
      }
      fast::Engine timer(*b.netlist, single_clock(200), opts);
      timer.evaluate();
      const auto d = b.pin(ff, "D");
      EXPECT_TRUE(std::isfinite(timer.endpoint_setup_slack(d)));
      EXPECT_TRUE(std::isfinite(timer.hold_slack(d)));
      EXPECT_EQ(timer.gate_checks(d).complete, !active);
      for (const auto& arc : b.types.arcs_into(b.types.find("FF"), b.netlist->local_of(d))) {
        EXPECT_EQ(timer.borrowed_corners(ff, arc), active && arc.kind == missing ? 2u : 0u);
      }
    }
  }
}

TEST(FastEngine, PropagatedClockChecksGateEnableAndTraversesGate) {
  Bench b({1}, R"lib(cell(ICG) {
    clock_gating_integrated_cell : latch_posedge;
    latch(IQ, IQN) { enable : "!CK"; data_in : "EN"; }
    pin(CK) { direction : input; clock_gate_clock_pin : true; }
    pin(EN) { direction : input; clock_gate_enable_pin : true;
      timing() { related_pin : CK; timing_type : setup_rising;
        rise_constraint(scalar) { values("10"); } fall_constraint(scalar) { values("10"); } }
      timing() { related_pin : CK; timing_type : hold_rising;
        rise_constraint(scalar) { values("4"); } fall_constraint(scalar) { values("4"); } }
    }
    pin(GCK) { direction : output; clock_gate_out_pin : true; function : "CK & IQ";
      timing() { related_pin : CK; timing_sense : positive_unate; timing_type : combinational;
        cell_rise(scalar) { values("12"); } cell_fall(scalar) { values("15"); }
        rise_transition(scalar) { values("5"); } fall_transition(scalar) { values("6"); } }
    }
  })lib");
  const auto clk = b.netlist->add_input_port("clk"), enable = b.netlist->add_input_port("enable");
  const auto gate = b.cell("ICG"), buffer = b.cell("BUF"), capture = b.cell("FF");
  b.netlist->connect(b.port_pin(clk), b.pin(buffer, "A"));
  b.link(buffer, "Y", gate, "CK");
  b.netlist->connect(b.port_pin(enable), b.pin(gate, "EN"));
  b.link(gate, "GCK", capture, "CLK");
  b.netlist->finalize();
  auto constraints = single_clock(200);
  constraints.clocks.front().propagated = true;
  fast::Engine timer(*b.netlist, constraints);
  timer.evaluate();
  const auto ck = b.pin(gate, "CK"), en = b.pin(gate, "EN"), sink = b.pin(capture, "CLK");
  EXPECT_TRUE(timer.propagated_clock_sink(ck));
  EXPECT_FALSE(timer.clock_network(en));
  const auto insertion = timer.clock_edge(ck, 0, 0, true).arrival;
  EXPECT_NEAR(insertion, 20, .001);
  EXPECT_NEAR(timer.clock_edge(sink, 0, 0, true).arrival, insertion + 12, .001);
  EXPECT_NEAR(timer.required(en, 0, 0), 200 + insertion - 10, .001);
  EXPECT_NEAR(timer.hold_slack(en), -insertion - 4, .001);
  const auto edges = timer.edge_slacks(en, 0);
  EXPECT_TRUE(edges.setup_corner && edges.hold_corner);
  EXPECT_EQ(std::min(edges.setup_ps[0], edges.setup_ps[1]), timer.endpoint_setup_slack(en));
  EXPECT_EQ(std::min(edges.hold_ps[0], edges.hold_ps[1]), timer.hold_slack(en));
  EXPECT_FALSE(std::isfinite(timer.edge_slacks(ck, 0).setup_ps[0]));
  const auto hold = timer.hold_check(en);
  EXPECT_EQ(hold.capture, ck);
  EXPECT_FALSE(hold.falling);
  EXPECT_NEAR(hold.arrival_ps, 0, .001);
  EXPECT_NEAR(hold.arrival_ps - hold.slack_ps, insertion + 4, .001);
  EXPECT_FALSE(std::isfinite(timer.hold_check(ck).slack_ps));
  fast::Options estimate;
  estimate.predict_gate_insertion = true;
  fast::Engine physical(*b.netlist, constraints, estimate);
  physical.evaluate();
  EXPECT_EQ(physical.gate_insertion_ps(ck, 0, 0), 0);
  EXPECT_EQ(physical.endpoint_setup_slack(en), timer.endpoint_setup_slack(en));
  constraints.clocks.front().propagated = false;
  fast::Engine ideal(*b.netlist, constraints, estimate);
  ideal.evaluate();
  EXPECT_NEAR(ideal.gate_insertion_ps(ck, 0, 0), 12, .001);
  EXPECT_NEAR(ideal.gate_insertion_ps(ck, 0, 1), 15, .001);
  EXPECT_TRUE(ideal.gate_checks(en).complete);
  EXPECT_NEAR(ideal.gate_checks(en).reserve_ps, 12, .001);
  EXPECT_NEAR(ideal.required(en, 0, 0), 178, .001);
  EXPECT_NEAR(ideal.hold_slack(en), -4, .001);
  constraints.sink_latencies[ck] = {9, 9, 9, 9};
  fast::Engine scheduled(*b.netlist, constraints, estimate);
  scheduled.evaluate();
  EXPECT_EQ(scheduled.gate_insertion_ps(ck, 0, 0), 0);
  EXPECT_NEAR(scheduled.required(en, 0, 0), 199, .001);

  constraints.sink_latencies.clear();
  constraints.clocks.front().propagated = true;
  b.netlist->publish_clock_driver(b.port_pin(clk));
  fast::Engine published(*b.netlist, constraints);
  published.evaluate();
  EXPECT_TRUE(published.propagated_clock_sink(sink));
  EXPECT_FALSE(published.clock_network(en));
  EXPECT_NEAR(published.clock_edge(sink, 0, 0, true).arrival, insertion + 12, .001);
  EXPECT_NEAR(published.hold_slack(en), timer.hold_slack(en), .001);
}

// Logic that a configuration never uses leaves gates with a constant enable. A closed one ends the clock: its registers have no
// checks, as with no clock at all. An open one passes it on.
// The library describes the output of the gate by a function, or by arcs that hold for one value of the enable. The arc of
// the closed gate then only ends the pulse that the enable cut short. Some have no arc for the closed gate, or arcs that do not
// tell when they hold.
class Clock_gate_view : public testing::TestWithParam<std::string_view> {};
TEST_P(Clock_gate_view, AGateThatNeverOpensEndsTheClock) {
  Bench b({1}, std::format(R"lib(cell(ICG) {{
    clock_gating_integrated_cell : latch_posedge;
    pin(CK) {{ direction : input; clock_gate_clock_pin : true; }}
    pin(EN) {{ direction : input; clock_gate_enable_pin : true;
      timing() {{ related_pin : CK; timing_type : setup_rising;
        rise_constraint(scalar) {{ values("10"); }} fall_constraint(scalar) {{ values("10"); }} }}
    }}
    pin(GCK) {{ direction : output; clock_gate_out_pin : true; {}
        cell_rise(scalar) {{ values("12"); }} cell_fall(scalar) {{ values("15"); }}
        rise_transition(scalar) {{ values("5"); }} fall_transition(scalar) {{ values("6"); }} }}
    }}
  }})lib", GetParam()));
  const auto clk = b.netlist->add_input_port("clk"), data = b.netlist->add_input_port("data");
  std::array<uint32_t, 2> captures{};
  for (const bool open : {false, true}) {
    const auto gate = b.cell("ICG"), capture = b.cell("FF"), next = b.cell("FF");
    b.netlist->connect(b.port_pin(clk), b.pin(gate, "CK"));
    b.netlist->set_constant(b.pin(gate, "EN"), open);
    b.link(gate, "GCK", capture, "CLK");
    b.netlist->connect(b.port_pin(clk), b.pin(next, "CLK"));
    b.netlist->connect(b.port_pin(data), b.pin(capture, "D"));
    b.link(capture, "Q", next, "D");
    captures[open] = capture;
  }
  b.netlist->finalize();
  auto constraints = single_clock(200);
  constraints.inputs.push_back({"data", "clk", 20, 0});
  for (const bool propagated : {false, true}) {
    constraints.clocks.front().propagated = propagated;
    fast::Engine timer(*b.netlist, constraints);
    timer.evaluate();
    EXPECT_FALSE(timer.clock_network(b.pin(captures[0], "CLK")));
    EXPECT_FALSE(std::isfinite(timer.endpoint_setup_slack(b.pin(captures[0], "D"))));
    // It never switches, so no check is missing: the other registers still tell the frequency.
    EXPECT_EQ(timer.report().stopped_flops, 1u);
    EXPECT_EQ(timer.report().unclocked_flops, 0u);
    EXPECT_EQ(timer.report().unclocked_endpoints, 0u);
    EXPECT_TRUE(timer.report().unsupported.empty());
    EXPECT_TRUE(timer.clock_network(b.pin(captures[1], "CLK")));
    EXPECT_TRUE(std::isfinite(timer.endpoint_setup_slack(b.pin(captures[1], "D"))));
    EXPECT_EQ(timer.clock_edge(b.pin(captures[1], "CLK"), 0, 0, true).arrival, propagated ? 12 : 0);
  }
}
INSTANTIATE_TEST_SUITE_P(FastEngine, Clock_gate_view,
                         testing::Values(R"lib(function : "CK & EN";
      timing() { related_pin : CK; timing_sense : positive_unate; timing_type : combinational;)lib",
                                         R"lib(state_function : "(CK & IQ)";
      timing() { related_pin : CK; when : "!EN"; timing_sense : positive_unate; timing_type : combinational_fall;
        cell_fall(scalar) { values("15"); } fall_transition(scalar) { values("6"); } }
      timing() { related_pin : CK; when : "EN"; timing_sense : positive_unate;)lib",
                                         R"lib(state_function : "(CK & IQ)";
      timing() { related_pin : CK; when : "EN"; timing_sense : positive_unate;)lib",
                                         R"lib(state_function : "(CK & IQ)";
      timing() { related_pin : CK; timing_sense : positive_unate;)lib",
                                         R"lib(state_function : "(CK & IQ)";
      timing() { related_pin : CK; when : "!EN"; timing_sense : positive_unate; timing_type : combinational_fall;
        cell_fall(scalar) { values("15"); } fall_transition(scalar) { values("6"); } }
      timing() { related_pin : CK; timing_sense : positive_unate;)lib"));

// A gate whose bank is still one net. The clock tree will split it, so the estimate must not grow with the whole bank.
TEST(FastEngine, TheBranchOfAGateIsTimedAsItsTree) {
  const std::string gate_cell = R"lib(
  lu_table_template(loads) { variable_1 : total_output_net_capacitance; index_1("0, 100"); }
  cell(GATE) {
    clock_gating_integrated_cell : latch_posedge;
    pin(CK) { direction : input; capacitance : 1; clock_gate_clock_pin : true; }
    pin(EN) { direction : input; capacitance : 1; clock_gate_enable_pin : true;
      timing() { related_pin : CK; timing_type : clock_gating_setup;
        rise_constraint(scalar) { values("10"); } fall_constraint(scalar) { values("10"); } }
      timing() { related_pin : CK; timing_type : clock_gating_hold;
        rise_constraint(scalar) { values("4"); } fall_constraint(scalar) { values("4"); } }
    }
    pin(GCK) { direction : output; clock_gate_out_pin : true;
      timing() { related_pin : CK; timing_sense : positive_unate; timing_type : combinational;
        cell_rise(loads) { values("10, 110"); } cell_fall(loads) { values("10, 110"); }
        rise_transition(loads) { values("5, 5"); } fall_transition(loads) { values("5, 5"); } }
    }
  })lib";
  const auto insertion = [&](unsigned registers, uint32_t limit) {
    Bench b({1}, gate_cell);
    const auto clk = b.netlist->add_input_port("clk"), enable = b.netlist->add_input_port("enable");
    const auto gate = b.cell("GATE");
    b.netlist->connect(b.port_pin(clk), b.pin(gate, "CK"));
    b.netlist->connect(b.port_pin(enable), b.pin(gate, "EN"));
    for (unsigned i = 0; i < registers; ++i) {
      b.link(gate, "GCK", b.cell("FF"), "CLK");
    }
    b.netlist->finalize();
    fast::Options options;
    options.predict_gate_insertion = true;
    options.clock_fanout = limit;
    fast::Engine timer(*b.netlist, single_clock(200), options);
    timer.evaluate();
    return timer.gate_insertion_ps(b.pin(gate, "CK"), 0, 0);
  };
  const auto one = insertion(1, 0) - 10;  // what each register adds
  EXPECT_GT(one, 0);
  EXPECT_NEAR(insertion(64, 0), 10 + 64 * one, .01);
  const auto leaf = 10 + 8 * one;
  EXPECT_NEAR(insertion(8, 8), leaf, .01);
  EXPECT_NEAR(insertion(9, 8), 10 + 2 * one + leaf, .01) << "two branches with a leaf each";
  EXPECT_NEAR(insertion(64, 8), leaf + leaf, .01);
  EXPECT_NEAR(insertion(65, 8), 10 + 2 * one + leaf + leaf, .01);
}

TEST(FastTiming, ConditionalDelayTracksPropagatedConstantsAndDefaultArc) {
  auto gate = std::string{"cell(C) { pin(A){direction:input;} pin(S){direction:input;} pin(Y){direction:output;function:\"A\";"}
              + fast::test::comb("A", "positive_unate", 10, 12, 1, "S") + fast::test::comb("A", "positive_unate", 50, 52, 1) + "}}";
  Bench b({1.0}, gate);
  auto& net = *b.netlist;
  const auto a = net.add_input_port("a"), s = net.add_input_port("s"), y = net.add_output_port("y");
  const auto inv = b.cell("INV"), cell = b.cell("C");
  b.link(a, "o", cell, "A");
  b.link(s, "o", inv, "A");
  b.link(inv, "Y", cell, "S");
  b.link(cell, "Y", y, "i");
  net.finalize();
  for (int value : {-1, 0, 1}) {
    const auto sdc = std::string{"create_clock -name v -period 100\nset_output_delay 0 -clock v [get_ports y]\n"}
                     + (value < 0 ? "" : "set_case_analysis " + std::to_string(value) + " [get_ports s]\n");
    auto constraints = fast::read_constraints(sdc, {1, 1}, net);
    EXPECT_TRUE(constraints.unsupported.empty());
    fast::Engine engine(net, std::move(constraints));
    engine.evaluate();
    EXPECT_NEAR(engine.arrival(b.port_pin(y), 0, 0), value == 0 ? 10 : 50, 0.01);
  }
}

// A timer that judges the design may count the arc without a condition in every state, also where the conditions of the others cover all of
// them. Only a condition that is certain to hold excludes it. The early edges take the fastest of the same arcs.
TEST(FastTiming, DefaultArcsCanCountBesideConditionsThatCoverEveryState) {
  const auto arcs = [](double rest) {
    return fast::test::comb("A", "positive_unate", 10, 10, 1, "S") + fast::test::comb("A", "positive_unate", 14, 14, 1, "!S")
           + fast::test::comb("A", "positive_unate", rest, rest, 1);
  };
  const auto cell = "cell(C) { pin(A){direction:input;} pin(S){direction:input;} pin(Y){direction:output;function:\"A\";" + arcs(50)
                    + "} pin(Z){direction:output;function:\"A\";" + arcs(3) + "}}";
  for (const bool default_arcs : {false, true}) {
    Bench b({1.0}, cell, {.default_arcs = default_arcs});
    auto& net = *b.netlist;
    const auto a = net.add_input_port("a"), s = net.add_input_port("s"), y = net.add_output_port("y"), z = net.add_output_port("z");
    const auto c = b.cell("C");
    b.link(a, "o", c, "A");
    b.link(s, "o", c, "S");
    b.link(c, "Y", y, "i");
    b.link(c, "Z", z, "i");
    net.finalize();
    for (const int value : {-1, 0, 1}) {
      const auto sdc = std::string{"create_clock -name v -period 100\nset_output_delay 0 -clock v [get_ports {y z}]\n"}
                       + (value < 0 ? "" : "set_case_analysis " + std::to_string(value) + " [get_ports s]\n");
      fast::Engine engine(net, fast::read_constraints(sdc, {1, 1}, net));
      engine.evaluate();
      const float slowest = value == 1 ? 10 : 14, fastest = value == 0 ? 14 : 10;
      const bool counts = default_arcs && value < 0;
      EXPECT_NEAR(engine.arrival(b.port_pin(y), 0, 0), counts ? 50 : slowest, .01) << default_arcs << " S " << value;
      EXPECT_NEAR(engine.early_arrival(b.port_pin(z), 0), counts ? 3 : fastest, .01) << default_arcs << " S " << value;
      EXPECT_NEAR(engine.early_arrival(b.port_pin(y), 0), fastest, .01) << default_arcs << " S " << value;
    }
  }
}

TEST(FastTiming, MemoryCellAttributeEnablesWriteTimingChecks) {
  Bench b({1.0}, R"(
    cell(RAM) {
      is_memory_cell : true;
      pin(CK) { direction : input; }
      pin(D) {
        direction : input;
        timing() { related_pin : CK; timing_type : setup_rising;
          rise_constraint(scalar) { values("11"); } fall_constraint(scalar) { values("15"); } }
        timing() { related_pin : CK; timing_type : hold_rising;
          rise_constraint(scalar) { values("7"); } fall_constraint(scalar) { values("3"); } }
      }
    })");
  auto& net = *b.netlist;
  const auto clk = net.add_input_port("clk"), data = net.add_input_port("d"), ram = b.cell("RAM");
  b.link(clk, "o", ram, "CK");
  b.link(data, "o", ram, "D");
  net.finalize();
  fast::Engine engine(net, single_clock(100));
  engine.evaluate();
  ASSERT_EQ(engine.report().endpoints, 1u);
  EXPECT_FLOAT_EQ(engine.slack(b.pin(ram, "D")), 85);
  EXPECT_FLOAT_EQ(engine.hold_slack(b.pin(ram, "D")), -7);
}

TEST(FastTiming, AsyncMemoryReadUsesItsCharacterizedAddressArc) {
  const auto macro = std::string{"cell(RAM){ memory(){ type:ram; address_width:1; word_width:1;} pin(A){direction:input;} pin(Q){direction:output;"}
                     + fast::test::comb("A", "non_unate", 30, 35, 1) + "}}";
  Bench b({1.0}, macro);
  auto& net = *b.netlist;
  const auto a = net.add_input_port("a"), y = net.add_output_port("y"), ram = b.cell("RAM");
  b.link(a, "o", ram, "A");
  b.link(ram, "Q", y, "i");
  net.finalize();
  auto constraints = single_clock(1000);
  constraints.clocks.front().port.clear();
  constraints.outputs.push_back({"y", "", 0, 0});
  fast::Engine engine(net, constraints);
  engine.evaluate();
  EXPECT_NEAR(engine.arrival(b.port_pin(y), 0, 0), 30, 0.01);
  EXPECT_NEAR(engine.arrival(b.port_pin(y), 0, 1), 35, 0.01);
}

TEST(FastTiming, RewiringATiedSelectorAndRollingBackRestoresItsCase) {
  const auto gate = std::string{"cell(C){pin(A){direction:input;} pin(S){direction:input;} pin(Y){direction:output;function:\"A\";"}
                    + fast::test::comb("A", "positive_unate", 10, 12, 1, "S") + fast::test::comb("A", "positive_unate", 50, 52, 1) + "}}";
  Bench b({1.0}, gate);
  auto& net = *b.netlist;
  const auto a = net.add_input_port("a"), s = net.add_input_port("s"), y = net.add_output_port("y"), gate_id = b.cell("C");
  const auto select = b.pin(gate_id, "S");
  b.link(a, "o", gate_id, "A");
  b.link(gate_id, "Y", y, "i");
  net.set_constant(select, true);
  net.finalize();
  auto constraints = fast::read_constraints("create_clock -name v -period 100\nset_output_delay 0 -clock v [get_ports y]\n", {1, 1}, net);
  fast::Engine engine(net, constraints);
  engine.evaluate();
  EXPECT_NEAR(engine.arrival(b.port_pin(y), 0, 0), 10, 0.01);
  const auto mark = engine.mark();
  const std::array<float, 1> zero{0};
  engine.set_net(b.port_pin(s), std::array{select}, zero, zero, zero);
  engine.settle();
  EXPECT_NEAR(engine.arrival(b.port_pin(y), 0, 0), 50, 0.01);
  engine.rollback(mark);
  EXPECT_NEAR(engine.arrival(b.port_pin(y), 0, 0), 10, 0.01);
}
