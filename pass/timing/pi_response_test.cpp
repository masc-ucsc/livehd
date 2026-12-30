// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pi_response.hpp"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <vector>

#include "gtest/gtest.h"

using livehd::timing::fast::Pi_load;
using livehd::timing::fast::Pi_response;

namespace {
constexpr double lower = .2, middle = .5, upper = .8;

// A gate with straight tables. Its slew does not depend on the load, so the full swing of its edge takes `slew / (upper - lower)`.
struct Gate {
  float per_ff, slew_ps;
  [[nodiscard]] Pi_response::Gate behind(const Pi_load& load) const {
    return Pi_response::of(lower, middle, upper, 1).gate(load, [&](float c) { return 10 + per_ff * c; }, [&](float) { return slew_ps; });
  }
  [[nodiscard]] double kohm() const { return per_ff * std::log(2); }
  [[nodiscard]] double swing_ps() const { return slew_ps / (upper - lower); }
};

// The same circuit in small steps: a ramp of `rise` ps behind the resistance of the gate, a capacitor at its pin, and one more behind
// the wire. The voltages at both, per step.
struct Circuit {
  double gate_kohm, near_ff, wire_kohm, far_ff, rise_ps, step_ps;
  // Calls `see(time, near voltage, far voltage)` until it returns false.
  template <class See>
  void run(const See& see) const {
    double near = 0, far = 0;
    const auto slope = [&](double time, double n, double f) {
      const double through = wire_kohm > 0 ? (n - f) / wire_kohm : 0;
      return std::pair{((std::min(1., time / rise_ps) - n) / gate_kohm - through) / near_ff, far_ff > 0 ? through / far_ff : 0};
    };
    for (size_t i = 0; see(static_cast<double>(i) * step_ps, near, far); ++i) {
      const double time = static_cast<double>(i) * step_ps, half = .5 * step_ps;
      const auto [n1, f1] = slope(time, near, far);
      const auto [n2, f2] = slope(time + half, near + half * n1, far + half * f1);
      const auto [n3, f3] = slope(time + half, near + half * n2, far + half * f2);
      const auto [n4, f4] = slope(time + step_ps, near + step_ps * n3, far + step_ps * f3);
      near += step_ps / 6 * (n1 + 2 * n2 + 2 * n3 + n4);
      far += step_ps / 6 * (f1 + 2 * f2 + 2 * f3 + f4);
    }
  }
  // The charge that went into the capacitors by this time.
  [[nodiscard]] double charge(double until) const {
    double result = 0;
    run([&](double time, double near, double far) {
      result = near_ff * near + far_ff * far;
      return time < until - .5 * step_ps;
    });
    return result;
  }
  // From the first to the second threshold at the pin of the gate.
  [[nodiscard]] double between(double from, double to) const {
    double start = 0, last_time = 0, last = 0, result = 0;
    run([&](double time, double near, double) {
      const auto crossed = [&](double level) { return last_time + (time - last_time) * (level - last) / (near - last); };
      if (last < from && near >= from) {
        start = crossed(from);
      }
      if (near >= to) {
        result = crossed(to) - start;
        return false;
      }
      last_time = time;
      last = near;
      return true;
    });
    return result;
  }
};

// The value in [low, high] at which a growing function is `wanted`.
template <class F>
double solve(double low, double high, double wanted, const F& f) {
  for (int i = 0; i < 40; ++i) {
    const double at = .5 * (low + high);
    (f(at) < wanted ? low : high) = at;
  }
  return .5 * (low + high);
}
}  // namespace

TEST(PiResponse, WithoutResistanceTheGateSeesTheWholeLoad) {
  const Gate gate{2, 30};
  for (const Pi_load load : {
           Pi_load{10,  4, 0},
           {10,  0, 0},
           {10, 10, 5}
  }) {
    const auto seen = gate.behind(load);
    EXPECT_EQ(seen.load_ff, 10);
    EXPECT_EQ(seen.stretch, 1);
  }
  const auto [delay, slew] = Pi_response::of(lower, middle, upper, 1).reader({10, 4, 2}, 30, 0);
  EXPECT_EQ(delay, 0);
  EXPECT_EQ(slew, 30);
}

TEST(PiResponse, TheEffectiveLoadTakesTheChargeOfTheWire) {
  // The gate from strong to weak, and wires with a time constant from a tenth to twice that of the edge.
  constexpr float cases[][3] = {
      {.8f, 2.f,  .4f},
      {.8f, 1.f,  2.f},
      {2.f, .5f, 1.5f},
      {2.f, 5.f,  3.f},
      {4.f, 3.f,  6.f},
      {1.f, 3.f, 12.f}
  };
  for (const auto& [per_ff, near_ff, wire_kohm] : cases) {
    const Gate gate{per_ff, 30};
    const double far_ff = 12 - near_ff, swing = gate.swing_ps(), step = swing / 20000;
    const double charge = Circuit{gate.kohm(), near_ff, wire_kohm, far_ff, swing, step}.charge(swing);
    const double expected = solve(near_ff, 12, charge, [&](double c) { return Circuit{gate.kohm(), c, 0, 0, swing, step}.charge(swing); });
    const auto seen = gate.behind({12, near_ff, wire_kohm});
    EXPECT_NEAR(seen.load_ff, expected, .02) << per_ff << " ps/fF, " << near_ff << " fF, " << wire_kohm << " kohm";
    EXPECT_LT(expected, 11.8) << "the wire hides nothing, or the test shows nothing";

    // The ramp in the gate, from the edge that the tables give for that load, and what the wire makes of it.
    const auto lumped = [&](double rise) { return Circuit{gate.kohm(), expected, 0, 0, rise, step}; };
    const double rise = solve(.05 * swing, 1.5 * swing, (middle - lower) * swing, [&](double r) { return lumped(r).between(lower, middle); });
    const double stretch = Circuit{gate.kohm(), near_ff, wire_kohm, far_ff, rise, step}.between(lower, upper) / lumped(rise).between(lower, upper);
    EXPECT_NEAR(seen.stretch, stretch, .015 * stretch) << per_ff << " ps/fF, " << near_ff << " fF, " << wire_kohm << " kohm";
  }
}

// The grids end where a wire is an order of magnitude slower than the edge. Whatever is beyond is close to the limit.
TEST(PiResponse, ALongWireLeavesOnlyTheNearPart) {
  const Gate gate{2, 30};
  EXPECT_NEAR(gate.behind({12, 3, 2000}).load_ff, 3, .03 * 12);
  // Behind a pole far slower than the edge the reader sees the response to a step.
  const auto [delay, slew] = Pi_response::of(lower, middle, upper, 1).reader({12, 3, 2000}, 30, 18000);
  const double half_way = 18000 * std::log(1 / (1 - middle)), between = 18000 * std::log((1 - lower) / (1 - upper));
  EXPECT_NEAR(delay, half_way, .04 * half_way);
  EXPECT_NEAR(slew, between, .04 * between);
}

// However little of the load is behind however much resistance.
TEST(PiResponse, TheEffectiveLoadIsBetweenTheNearPartAndTheTotal) {
  for (const float far : {.001f, .02f, .1f, 1.f, 12.f}) {
    for (float kohm = 1e-3f; kohm < 1e6f; kohm *= 1.5f) {
      const Pi_load load{12, 12 - far, kohm};
      const auto seen = Gate{2, 30}.behind(load);
      EXPECT_GE(seen.load_ff, load.near_ff) << far << " fF behind " << kohm << " kohm";
      EXPECT_LE(seen.load_ff, load.total_ff) << far << " fF behind " << kohm << " kohm";
    }
  }
}

// A sizer compares wires and gates that differ by a little: more resistance never adds load or takes delay away, and nothing jumps.
TEST(PiResponse, TheResultsAreMonotonousAndContinuous) {
  const auto& response = Pi_response::of(lower, middle, upper, 1);
  for (const float per_ff : {.6f, 2.f, 5.f}) {
    for (const float near : {0.f, .7f, 4.f}) {
      const Gate gate{per_ff, 30};
      auto last = gate.behind({12, near, 1e-4f});
      auto last_reader = response.reader({12, near, 1e-4f}, 30, 1e-4f * (12 - near));
      EXPECT_NEAR(last.load_ff, 12, .01);
      EXPECT_NEAR(last.stretch, 1, .01);
      for (float kohm = 1e-4f; kohm < 100; kohm *= 1.01f) {
        const Pi_load load{12, near, kohm};
        const auto now = gate.behind(load);
        const auto reader = response.reader(load, 30, load.wire_ps());
        EXPECT_LE(now.load_ff, last.load_ff + 1e-3f) << kohm;
        EXPECT_NEAR(now.load_ff, last.load_ff, .06) << kohm;
        EXPECT_NEAR(now.stretch, last.stretch, .04 * last.stretch) << kohm;
        EXPECT_GE(reader.first, last_reader.first) << kohm;
        EXPECT_LE(reader.first, last_reader.first * 1.03f + 1e-3f) << kohm;
        EXPECT_GE(reader.second, 30) << kohm;
        EXPECT_NEAR(reader.second, last_reader.second, .03f * last_reader.second) << kohm;
        last = now;
        last_reader = reader;
      }
    }
  }
}

TEST(PiResponse, EverySetOfThresholdsIsSolvedOnce) {
  const auto& one = Pi_response::of(lower, middle, upper, 1);
  EXPECT_EQ(&one, &Pi_response::of(lower, middle, upper, 1));
  EXPECT_NE(&one, &Pi_response::of(.1, middle, .9, 1));
  EXPECT_NE(&one, &Pi_response::of(lower, middle, upper, .5));
}
