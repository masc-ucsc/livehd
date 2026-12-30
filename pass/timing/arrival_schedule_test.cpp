// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "arrival_schedule.hpp"

#include <array>
#include <format>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "netlist.hpp"
#include "sdc.hpp"
#include "test_library.hpp"

namespace livehd::timing::fast {
namespace {
TEST(ArrivalSchedule, JointLimitsAroundALoopAndAPortChain) {
  const std::array caps{0., 100., 100.};
  const std::array loop{
      Arrival_edge{1, 2, -30},
      Arrival_edge{2, 1,  10}
  };
  const auto plan = schedule_arrivals(caps, loop);
  ASSERT_TRUE(plan.complete);
  EXPECT_NEAR(100 - plan.worst_ps, 110, .001);
  EXPECT_NEAR(plan.shift[2] - plan.shift[1], 20, .001);
  const std::array chain{
      Arrival_edge{0, 1, -30},
      Arrival_edge{1, 0,  10}
  };
  const auto fixed = schedule_arrivals(caps, chain);
  EXPECT_NEAR(fixed.worst_ps, -10, .001);
  EXPECT_DOUBLE_EQ(fixed.shift[0], 0);
  EXPECT_NEAR(fixed.shift[1], 20, .001);
}

TEST(ArrivalSchedule, SplitSlackAndRespectHoldAndCreditLimits) {
  const std::array caps{0., 5., 5., 5.};
  std::vector<Arrival_edge> paths{
      {1, 2, -4},
      {2, 3, 30}
  };
  const auto closed = schedule_arrivals(caps, paths);
  EXPECT_DOUBLE_EQ(closed.worst_ps, 0);
  EXPECT_DOUBLE_EQ(closed.shift[2] - closed.shift[1], 4);
  EXPECT_LE(closed.later[1] + closed.earlier[2], 0);
  EXPECT_LE(closed.later[2] + closed.earlier[3], 26);
  paths[0].slack_ps = -16;
  auto capped = schedule_arrivals(caps, paths);
  EXPECT_NEAR(capped.worst_ps, -6, .001);
  EXPECT_DOUBLE_EQ(capped.shift[1], -5);
  EXPECT_DOUBLE_EQ(capped.shift[2], 5);
  paths.push_back({2, 1, 2, true});
  const auto held = schedule_arrivals(caps, paths);
  EXPECT_NEAR(held.worst_ps, -14, .001);
  EXPECT_LE(held.shift[2] - held.shift[1], 2.0001);
  paths.back().slack_ps = -2;
  EXPECT_NEAR(schedule_arrivals(caps, paths).worst_ps, -16, .001);
}

TEST(ArrivalSchedule, CreditRechecksSharedLeavesAndFreezesPortAndSingletonBits) {
  Path_schedule graph;
  graph.edges = {
      {1, 3, -8},
      {2, 4, -8},
      {3, 1, 12, true},
      {4, 2, 12, true}
  };
  graph.capped = schedule_arrivals(std::array{0., 5., 5., 5., 5.}, graph.edges);
  std::array<uint32_t, 5> nets{no_index, 10, 10, 20, 20};
  const auto shared = group_credits(graph, nets, 5);
  EXPECT_EQ(shared[1], shared[2]);
  EXPECT_EQ(shared[3], shared[4]);
  EXPECT_DOUBLE_EQ(shared[3] - shared[1], 8);
  nets[4] = 21;
  EXPECT_DOUBLE_EQ(group_credits(graph, nets, 5)[3], 0);
  graph.edges.push_back({0, 1, 10});
  EXPECT_EQ(group_credits(graph, nets, 5), std::vector<double>(5));
}

TEST(ArrivalSchedule, ASlowOutputCanOnlyAdvanceItsLaunch) {
  const std::array caps{0., 5.};
  const auto plan = schedule_arrivals(caps, std::array{
                                                Arrival_edge{1, 0, -4}
  });
  EXPECT_DOUBLE_EQ(plan.shift[1], -4);
  EXPECT_DOUBLE_EQ(plan.shift[0], 0);
  EXPECT_DOUBLE_EQ(plan.worst_ps, 0);
}

// A ring of registers with stages[i] inverters behind register i, and a register of its own between an input and an output.
struct Ring {
  liberty::timing::Library library;
  Cell_types types;
  std::unique_ptr<Netlist> netlist;
  std::set<uint32_t> ends;

  // `scale` slows the cells down. The side register can work with the falling edge.
  explicit Ring(std::span<const unsigned> stages, double scale = 1, const char* side = "FF") : library(liberty::timing::parse(test::library_text(scale))) {
    const liberty::timing::Library* pointer = &library;
    const std::vector<std::string> names{"c0"};
    types = Cell_types::build(std::span<const liberty::timing::Library* const>(&pointer, 1), names);
    netlist = std::make_unique<Netlist>(types);
    auto& n = *netlist;
    const auto clk = n.pin(n.add_input_port("clk"), 0u), in = n.pin(n.add_input_port("in"), 0u), out = n.pin(n.add_output_port("out"), 0u);
    const auto flop = [&](const char* type) {
      const auto cell = n.add_cell(types.find(type));
      n.connect(clk, n.pin(cell, "CLK"));
      return cell;
    };
    std::vector<uint32_t> registers;
    for (size_t i = 0; i < stages.size(); ++i) {
      registers.push_back(flop("FF"));
    }
    for (size_t i = 0; i < stages.size(); ++i) {
      auto from = n.pin(registers[i], "Q");
      for (unsigned stage = 0; stage < stages[i]; ++stage) {
        const auto inv = n.add_cell(types.find("INV"));
        n.connect(from, n.pin(inv, "A"));
        from = n.pin(inv, "Y");
      }
      const auto end = n.pin(registers[(i + 1) % stages.size()], "D");
      n.connect(from, end);
      ends.insert(end);
    }
    const auto between = flop(side);
    n.connect(in, n.pin(between, "D"));
    n.connect(n.pin(between, "Q"), out);
    n.finalize();
  }
  // The schedule with these constraints, and the ends of the checks that it marks.
  Path_schedule trace(Constraints constraints) const {
    Engine engine(*netlist, std::move(constraints));
    engine.evaluate();
    return trace_schedule(engine, *netlist, .05);
  }
  static std::set<uint32_t> marked(const Path_schedule& plan) {
    std::set<uint32_t> out;
    for (size_t i = 0; i < plan.limiting.size(); ++i) {
      if (plan.limiting[i]) {
        out.insert(plan.edges[i].endpoint);
      }
    }
    return out;
  }
  Constraints read(double period, const std::string& text = {}) const {
    return read_constraints(std::format("create_clock -name clk -period {} [get_ports clk]\nset_input_delay 0 -clock clk [get_ports in]\n"
                                        "set_output_delay 0 -clock clk [get_ports out]\n{}",
                                        period, text),
                            {}, *netlist);
  }
};

// The search for the bound ends at a step, and the slacks are single precision. Neither may hide a loop, whatever its length
// and the period are.
TEST(ArrivalSchedule, EveryCheckOfTheLoopThatSetsTheBoundIsMarked) {
  for (unsigned seed = 1; seed <= 8; ++seed) {
    std::mt19937 random(seed);
    std::vector<unsigned> stages;
    for (unsigned i = 0; i < 24; ++i) {
      stages.push_back(40 + random() % 24);
    }
    const Ring many(stages);
    const auto plan = many.trace(many.read(1000));
    ASSERT_TRUE(plan.free.complete);
    EXPECT_EQ(Ring::marked(plan), many.ends) << seed;
  }
  for (const unsigned step : {1u, 2u, 3u}) {
    const std::array<unsigned, 5> few{20, 21 + step, 23, 20 + 3 * step, 22};
    const Ring slow(few, 100);
    const auto plan = slow.trace(slow.read(20000));
    ASSERT_TRUE(plan.free.complete);
    EXPECT_EQ(Ring::marked(plan), slow.ends) << step;
  }
}

// A loop is limited by its own checks. Another clock, an aim of its own for the ports and a register of the falling edge
// elsewhere do not change what it is.
TEST(ArrivalSchedule, OtherClocksAndPortAimsKeepTheLoopThatLimits) {
  const std::array<unsigned, 5> stages{6, 9, 7, 8, 10};
  const Ring ring(stages), falling(stages, 1, "NEGFF");
  constexpr double kPeriod = 150;
  const auto alone = ring.trace(ring.read(kPeriod));
  ASSERT_TRUE(alone.free.complete);
  EXPECT_LT(alone.free.worst_ps, -1);
  EXPECT_EQ(Ring::marked(alone), ring.ends);

  auto relaxed = ring.read(kPeriod);
  separate_port_paths(relaxed, *ring.netlist);
  const auto key = port_period_key("clk", relaxed.clocks);
  set_setup_periods(relaxed, {
                                 {"clk",     kPeriod},
                                 {  key, 3 * kPeriod}
  });
  ASSERT_FALSE(relaxed.port_period_ps.empty());
  const std::map<std::string, Path_schedule> plans{
      {"a virtual clock", ring.trace(ring.read(kPeriod, "create_clock -name io -period 150\n"))},
      {"a slow clock", ring.trace(ring.read(kPeriod, "create_clock -name io -period 1000\n"))},
      {"a port aim", ring.trace(relaxed)},
      {"a falling edge", falling.trace(falling.read(kPeriod))},
      {"a deadline elsewhere", ring.trace(ring.read(kPeriod, "set_max_delay 90 -from [get_ports in]\n"))}
  };
  for (const auto& [what, plan] : plans) {
    ASSERT_TRUE(plan.free.complete);
    EXPECT_EQ(Ring::marked(plan), ring.ends) << what;
    EXPECT_NEAR(plan.free.worst_ps, alone.free.worst_ps, .01) << what;
  }
}

// The loop with the smallest mean slack sets the bound, however long the loops are and however many checks share a register.
TEST(ArrivalSchedule, LongLoopsAndManyChecksPerRegisterAreSolved) {
  std::vector<double> caps(201, 1e6);
  caps[0] = 0;
  std::vector<Arrival_edge> ring;
  for (size_t i = 1; i <= 200; ++i) {
    ring.push_back({i, i % 200 + 1, i % 2 ? -60. : 40.});
  }
  const auto loop = schedule_arrivals(caps, ring, 1000);
  EXPECT_TRUE(loop.complete);
  EXPECT_NEAR(loop.worst_ps, -10, .01);

  // 500 registers with one check each, and 4 macros with 120 checks each. The random paths have time to spare on every
  // loop, and the ring of the first 20 registers does not.
  constexpr size_t kRegisters = 500, kMacros = 4, kRing = 20;
  for (unsigned seed = 1; seed <= 10; ++seed) {
    std::mt19937 random(seed);
    const auto draw = [&](unsigned limit) { return random() % limit; };
    std::vector<Arrival_edge> paths;
    double total = 0;
    for (size_t i = 1; i <= kRing; ++i) {
      paths.push_back({i, i % kRing + 1, -100. + draw(100)});
      total += paths.back().slack_ps;
    }
    const auto launch = [&]() -> size_t {
      const auto kind = draw(100);
      return kind < 5 ? 0 : kind < 25 ? kRegisters + 1 + draw(kMacros) : 1 + draw(kRegisters);
    };
    for (size_t i = kRing + 1; i <= kRegisters + kMacros; ++i) {
      for (size_t check = i > kRegisters ? 120 : 1; check > 0; --check) {
        paths.push_back({launch(), i, double(draw(600))});
      }
    }
    caps.assign(kRegisters + kMacros + 1, 1e6);
    caps[0] = 0;
    const auto plan = schedule_arrivals(caps, paths, 1000);
    EXPECT_TRUE(plan.complete) << seed;
    EXPECT_NEAR(plan.worst_ps, total / kRing, .01) << seed;
  }
}
}  // namespace
}  // namespace livehd::timing::fast
