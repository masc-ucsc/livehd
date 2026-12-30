// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "si.hpp"

#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "test_library.hpp"

namespace fast = livehd::timing::fast;
namespace lt = livehd::liberty::timing;

namespace {
struct Bench {
  std::vector<lt::Library> libraries;
  fast::Cell_types types;
  std::unique_ptr<fast::Netlist> netlist;
  Bench() {
    libraries.push_back(lt::parse(fast::test::library_text(1.0)));
    const std::vector<const lt::Library*> corners{&libraries[0]};
    const std::vector<std::string> names{"c0"};
    types = fast::Cell_types::build(corners, names);
    netlist = std::make_unique<fast::Netlist>(types);
  }
  uint32_t cell(const char* type) { return netlist->add_cell(types.find(type)); }
  uint32_t pin(uint32_t cell, const char* name) const { return netlist->pin(cell, name); }
};
}  // namespace

TEST(Si, OverlapIsTheCoveredShareOfTheVictimTimesTheSlewRatio) {
  const fast::Si_window v{0, 100, 10}, same{0, 100, 10};
  EXPECT_FLOAT_EQ(fast::si_overlap(v, same), 1.f);
  EXPECT_FLOAT_EQ(fast::si_overlap(v, {50, 300, 10}), .5f);
  EXPECT_FLOAT_EQ(fast::si_overlap(v, {200, 300, 10}), 0.f);
  // A slower aggressor disturbs less; a faster one no more than fully.
  EXPECT_FLOAT_EQ(fast::si_overlap(v, {0, 100, 40}), .25f);
  EXPECT_FLOAT_EQ(fast::si_overlap(v, {0, 100, 1}), 1.f);
  // No window (unreached, constant): no change of the factor.
  EXPECT_FLOAT_EQ(fast::si_overlap(v, {}), 0.f);
  EXPECT_FLOAT_EQ(fast::si_overlap({}, v), 0.f);
}

TEST(Si, FactorsUseTheOppositeTransitionLateAndTheSameEarly) {
  // Net 0 rises in 0..100 and falls in 500..600; net 1 rises in 500..600 and falls in 0..100; net 2 has no window.
  std::vector<std::array<fast::Si_window, 2>> w(3);
  w[0] = {
      fast::Si_window{  0, 100, 10},
      fast::Si_window{500, 600, 10}
  };
  w[1] = {
      fast::Si_window{500, 600, 10},
      fast::Si_window{  0, 100, 10}
  };
  // The pairs name the nets by their places in a list, where another netlist can have other nets, or none.
  const std::vector<fast::Si_pair> pairs{
      {3, 1, 2.f},
      {3, 0, 3.f},
      {3, 2, 5.f},
      {3, 3, 7.f},
      {3, 1, 0.f}
  };
  const std::vector<uint32_t> nets{2, 1, fast::no_index, 0};
  const fast::Si_coupled coupled{pairs, nets};
  fast::Si_factors f{std::vector<float>(10, 9.f), std::vector<float>(10, 9.f)};
  fast::si_factors(coupled, w, f);
  for (size_t i = 4; i < 10; ++i) {  // no net, one net, no capacitor: skipped
    EXPECT_EQ(f.late[i], 9.f);
    EXPECT_EQ(f.early[i], 9.f);
  }
  // Opposite transitions coincide: the worst case for setup (2x); the same ones never overlap: hold keeps 1x.
  EXPECT_FLOAT_EQ(f.late[0], 1.f);
  EXPECT_FLOAT_EQ(f.late[1], 1.f);
  EXPECT_FLOAT_EQ(f.early[0], 0.f);
  EXPECT_FLOAT_EQ(f.early[1], 0.f);
  EXPECT_FLOAT_EQ(f.late[2], 0.f);  // no aggressor window
  EXPECT_FLOAT_EQ(f.late[3], 0.f);  // no victim window
  std::vector<float> late, early;
  fast::si_caps(coupled, f, 3, late, early);
  EXPECT_FLOAT_EQ(late[0], 2.f);
  EXPECT_FLOAT_EQ(late[1], 2.f);
  EXPECT_FLOAT_EQ(late[2], 0.f);
  EXPECT_FLOAT_EQ(early[0], 0.f);
  // Same-direction switching at the same time: hold loses the coupling (0x), setup is unchanged.
  w[1] = w[0];
  fast::si_factors(coupled, w, f);
  EXPECT_FLOAT_EQ(f.late[0], 0.f);
  EXPECT_FLOAT_EQ(f.early[0], 1.f);
  fast::si_caps(coupled, f, 3, late, early);
  EXPECT_FLOAT_EQ(late[0], 0.f);
  EXPECT_FLOAT_EQ(early[0], -2.f);
  EXPECT_FLOAT_EQ(early[1], -2.f);
}

TEST(Si, EngineAddsTheLateCapToSetupAndTheEarlyCapToHold) {
  Bench b;
  const auto clk = b.netlist->add_input_port("clk");
  const auto ff1 = b.cell("FF"), ff2 = b.cell("FF"), i1 = b.cell("INV");
  b.netlist->connect(b.netlist->pin(clk, 0u), b.pin(ff1, "CLK"));
  b.netlist->connect(b.netlist->pin(clk, 0u), b.pin(ff2, "CLK"));
  b.netlist->connect(b.pin(ff1, "Q"), b.pin(i1, "A"));
  b.netlist->connect(b.pin(i1, "Y"), b.pin(ff2, "D"));
  b.netlist->finalize();
  fast::Constraints c;
  c.clocks.push_back({"clk", "clk", 100.f, 0, 0});
  fast::Options options;
  options.hold_corner = 0;
  fast::Engine engine(*b.netlist, c, options);
  fast::Wire_model wire;
  wire.net_cap_ff.assign(b.netlist->nets(), 0.f);
  const auto y = b.pin(i1, "Y"), d = b.pin(ff2, "D");
  const auto net = b.netlist->net_of(y);
  wire.net_cap_ff[net] = 2.f;  // the extraction's 1x coupling is inside this
  engine.set_wire(wire);
  engine.evaluate();
  const float late = engine.arrival(d, 0, 0), early = engine.early_arrival(d, 0), hold = engine.hold_slack(d);
  const float load = engine.net_load_ff(net, 0);
  // Windows from this timing: the driver of the net has both an early and a late arrival.
  const std::vector<uint32_t> nets{net};
  const auto w = fast::si_windows(engine, *b.netlist, nets);
  ASSERT_TRUE(w[net][0].valid());
  EXPECT_LE(w[net][0].lo, engine.early_arrival(y, 0));
  EXPECT_GE(w[net][0].hi, engine.arrival(y, 0, 0));
  // +3 fF late, -1 fF early: the inverter (2 ps/fF) is 6 ps slower for setup and 2 ps faster for hold.
  std::vector<float> add(b.netlist->nets(), 0.f), cut(b.netlist->nets(), 0.f);
  add[net] = 3.f;
  cut[net] = -1.f;
  engine.set_si_caps(add, cut);
  engine.evaluate();
  EXPECT_NEAR(engine.net_load_ff(net, 0), load + 3.f, 1e-4);
  EXPECT_NEAR(engine.arrival(d, 0, 0), late + 6.f, 1e-3);
  EXPECT_NEAR(engine.early_arrival(d, 0), early - 2.f, 1e-3);
  EXPECT_NEAR(engine.hold_slack(d), hold - 2.f, 1e-3);
  // An early correction never drives the load below zero.
  cut[net] = -100.f;
  engine.set_si_caps(add, cut);
  engine.evaluate();
  EXPECT_TRUE(std::isfinite(engine.early_arrival(d, 0)));
  // Empty corrections: the timing of before, exactly.
  engine.set_si_caps({}, {});
  engine.evaluate();
  EXPECT_EQ(engine.arrival(d, 0, 0), late);
  EXPECT_EQ(engine.early_arrival(d, 0), early);
}
