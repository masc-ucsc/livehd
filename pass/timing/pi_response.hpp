// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

// The edge that a gate makes at its own pin and at the readers of its net when the wire has resistance.
//
// The tables of a Liberty arc are measured with a capacitor on the pin of the gate. A long wire hides a part of its load:
// while the gate switches, little charge gets through the resistance. The gate is then faster than its tables say at the
// total load, and the end of its edge is slower. The net stands for a pi, as in O'Brien and Savarino: `near_ff` of the load
// is at the gate and the rest behind `kohm`. The effective capacitance is the capacitor that takes the same charge as the pi
// while the gate switches (Dartu, Menezes and Pileggi), and the gate is a ramp behind a resistance that its delay table
// gives. The delay of the gate is its table at the effective capacitance. Its edge has the slew of the table there,
// stretched by what the pi does to it. A reader sees that edge through one more pole, the Elmore delay of the way to it.
//
// All of this depends on ratios of times only, so it is solved once per set of slew thresholds, on two grids of these
// ratios. The results are continuous in every input, and the same for the same inputs.
namespace livehd::timing::fast {

struct Pi_load {
  float total_ff = 0, near_ff = 0, kohm = 0;
  // The time constant of the part behind the resistance, ps.
  [[nodiscard]] float wire_ps() const { return kohm * std::max(0.f, total_ff - near_ff); }
  bool operator==(const Pi_load&) const = default;
};

class Pi_response {
public:
  // Slew thresholds and the delay threshold as parts of the swing of a rising edge.
  Pi_response(double lower, double middle, double upper, double derate);
  // The one with these thresholds, solved the first time it is asked for and kept for the process.
  static const Pi_response& of(double lower, double middle, double upper, double derate);

  struct Gate {
    float load_ff;  // the effective capacitance
    float stretch;  // the slew at the gate over the one of the table at this load
  };
  // `delay` and `slew` give the tables of the arc for a load, at the input slew at hand.
  template <class Delay, class Slew>
  [[nodiscard]] Gate gate(const Pi_load& load, Delay&& delay, Slew&& slew) const {
    const float far = std::max(0.f, load.total_ff - load.near_ff), wire = load.wire_ps();
    if (!(wire > 0)) {
      return {load.total_ff, 1.f};
    }
    const float at_total = ramp(slew(load.total_ff));
    // What a wire does that is short for the edge goes with its time constant, and the gate hardly matters. These are most nets.
    const float length = wire * far / (at_total * load.total_ff);
    const Gate line{std::max(load.near_ff, load.total_ff * (1 - short_share_ * length)), 1 + short_stretch_ * length};
    if (length < short_end) {
      return line;
    }
    // The resistance of the gate: how its delay grows with the load around the total.
    const float own = gate_factor_ * std::abs(delay(load.total_ff * (1 + step)) - delay(load.total_ff * (1 - step))) / (2 * step);  // ps
    const auto near = place_near(std::min(1.f, load.near_ff / load.total_ff), nears);
    const auto under = [&](float full) {
      const auto point = at(own, wire, full, near);
      return Gate{load.near_ff + far * point.share, point.stretch};
    };
    // A smaller load has a shorter ramp, which sees less of the load. What a short wire hides goes with one over the ramp.
    const auto first = under(at_total);
    const float hidden = load.total_ff - first.load_ff, more = at_total / ramp(slew(first.load_ff));
    const float guess = std::max(load.near_ff, load.total_ff - hidden * more);
    if (hidden < .03f * load.total_ff) {
      const float part = std::min(1.f, length / short_end - 1), stretch = 1 + (first.stretch - 1) * more;  // the line fades out
      return {line.load_ff + part * (guess - line.load_ff), line.stretch + part * (stretch - line.stretch)};
    }
    // For a long one, a line through what the total and the guess lead to gives the load that leads to itself.
    const float second = under(ramp(slew(guess))).load_ff, slope = (second - first.load_ff) / (guess - load.total_ff);
    const float found = guess + (second - guess) / (1 - std::min(slope, .9f));
    return under(ramp(slew(std::clamp(found, load.near_ff, load.total_ff))));
  }
  // The delay from the gate to a reader and the slew there, ps, for the slew at the gate and the Elmore delay of the way. The
  // gate itself hardly matters once its slew is known: a typical one stands for all.
  [[nodiscard]] std::pair<float, float> reader(const Pi_load& load, float slew, float elmore_ps) const;

private:
  struct Point {
    float share, stretch;  // the part of the far load that counts; Gate::stretch
  };
  struct Arrival {
    float delay, slew;  // over the Elmore delay; over the slew at the gate plus what the pole alone makes of a step
  };
  static constexpr float step = .05f, short_end = .005f;
  // Points of the grid of the gate, along the time constants of the gate and of the wire over the ramp, and the near part of the load.
  static constexpr uint32_t gates = 25, wires = 33, nears = 9;
  // Where a value is on an axis: after point `low`, this part of the way to the next.
  struct Place {
    uint32_t low;
    float part;
  };
  static Place place(float x, uint32_t count) {
    const auto low = std::min(static_cast<uint32_t>(x), count - 2);
    return {low, std::min(x - static_cast<float>(low), 1.f)};
  }
  // A ratio r of two times, from 0 to infinity, is at r / (r + half) of an axis. The last point stays short of infinity.
  static constexpr float half = .5f;
  static Place place_ratio(float time, float ramp, uint32_t count) { return place(time / (time + half * ramp) * static_cast<float>(count), count); }
  // The near part of a load, from 0 to 1, is at its square root: the most happens where it is small.
  static Place place_near(float near, uint32_t count) { return place(std::sqrt(near) * static_cast<float>(count - 1), count); }
  // The time a full swing takes at the pace of a slew.
  [[nodiscard]] float ramp(float slew) const { return std::max(slew * swing_, 1e-3f); }
  [[nodiscard]] Point at(float gate, float wire, float ramp, Place near) const {
    const auto g = place_ratio(gate, ramp, gates), w = place_ratio(wire, ramp, wires);
    const auto mix
        = [](const Point& a, const Point& b, float part) { return Point{a.share + part * (b.share - a.share), a.stretch + part * (b.stretch - a.stretch)}; };
    const Point* corner = &gates_[(g.low * wires + w.low) * nears + near.low];
    const auto along = [&](uint32_t n) {
      const Point* p = corner + n;
      return mix(mix(p[0], p[nears], w.part), mix(p[wires * nears], p[(wires + 1) * nears], w.part), g.part);
    };
    return mix(along(0), along(1), near.part);
  }
  class Lumped;
  [[nodiscard]] static double effective_load(double gate, double wire, double near);
  [[nodiscard]] Point solve(double gate, double wire, double near, const Lumped& lumped) const;
  void solve_readers(double wire, double near, Arrival* out) const;

  double lower_, middle_, upper_, derate_;
  float swing_, gate_factor_, step_slew_;
  float short_share_ = 0, short_stretch_ = 0;  // what a short wire does to a typical gate, over its length in gate()
  std::vector<Point> gates_;
  std::vector<Arrival> readers_;
};

}  // namespace livehd::timing::fast
