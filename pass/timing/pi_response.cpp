// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pi_response.hpp"

#include <array>
#include <memory>
#include <mutex>

namespace livehd::timing::fast {
namespace {

// A waveform and how fast it grows.
struct Wave {
  double value = 0, slope = 0;
};
// A ramp from 0 to 1 of length `rise` (0: a step) behind a pole, `t` after its start.
Wave behind_pole(double t, double rise, double pole) {
  if (t <= 0) {
    return {};
  }
  if (rise <= 0) {
    return pole > 0 ? Wave{-std::expm1(-t / pole), std::exp(-t / pole) / pole} : Wave{1, 0};
  }
  if (pole <= 0) {
    return t < rise ? Wave{t / rise, 1 / rise} : Wave{1, 0};
  }
  const double passed = -std::expm1(-std::min(t, rise) / pole);
  if (t <= rise) {
    return {(t - pole * passed) / rise, passed / rise};
  }
  const double left = pole / rise * passed * std::exp(-(t - rise) / pole);
  return {1 - left, left / pole};
}

// The edge at the gate: a ramp through (1 + s wire) / (1 + s (wire + gate) + s^2 gate near wire), as the sum of two poles. The time
// constants are the ones of the wire and of the gate with the total load, `near` is the part of the load at the gate.
struct Edge {
  double slow, fast, slow_part, rise;

  Edge(double gate, double wire, double near, double ramp) : rise(ramp) {
    const double sum = wire + gate, product = gate * near * wire;
    slow = .5 * (sum + std::sqrt(std::max(0., sum * sum - 4 * product)));
    fast = slow > 0 ? product / slow : 0;
    slow_part = slow > fast ? (slow - wire) / (slow - fast) : 1;
  }
  // At a reader behind another pole.
  [[nodiscard]] Wave at(double t, double pole) const {
    const auto own = pole > 0 ? behind_pole(t, rise, pole) : Wave{};
    const auto behind_both = [&](double first) {
      const auto alone = behind_pole(t, rise, first);
      if (pole <= 0) {
        return alone;
      }
      // Two equal poles are the limit of two that are close.
      const double apart = std::abs(first - pole) < 1e-5 * pole ? 1e-5 * pole : first - pole;
      const auto a = apart == first - pole ? alone : behind_pole(t, rise, pole + apart);
      return Wave{((pole + apart) * a.value - pole * own.value) / apart, ((pole + apart) * a.slope - pole * own.slope) / apart};
    };
    const auto a = behind_both(slow), b = behind_both(fast);
    return {slow_part * a.value + (1 - slow_part) * b.value, slow_part * a.slope + (1 - slow_part) * b.slope};
  }
  // When it passes this part of the swing.
  [[nodiscard]] double crossing(double level, double pole = 0) const {
    const double tail = slow_part * slow + (1 - slow_part) * fast + pole;
    double low = 0, high = rise + 40 * (slow + pole), t = std::min(high, level * rise + tail);
    for (int i = 0; i < 80 && high - low > 1e-8 * high; ++i) {
      const auto wave = at(t, pole);
      (wave.value < level ? low : high) = t;
      const double next = wave.slope > 0 ? t - (wave.value - level) / wave.slope : high;
      if (std::abs(next - t) < 1e-8 * t) {
        return next;
      }
      t = next > low && next < high ? next : .5 * (low + high);
    }
    return t;
  }
};

// The voltage behind a pole at the end of a ramp of length 1.
double end_of_ramp(double pole) { return behind_pole(1, 1, pole).value; }

// The value with f(value) = wanted for a growing f, between two bounds: false position, with the weight of a bound halved when it
// stays twice.
template <class F>
double root(double low, double high, double wanted, const F& f) {
  double under = f(low) - wanted, over = f(high) - wanted;
  if (under >= 0) {
    return low;
  }
  for (int i = 0, last = 0; i < 60 && over > 0 && high - low > 1e-8 * high; ++i) {
    const double at = (low * over - high * under) / (over - under), value = f(at) - wanted;
    if (std::abs(value) < 1e-8) {
      return at;
    }
    if (value < 0) {
      low = at;
      under = value;
      over = last < 0 ? .5 * over : over;
      last = -1;
    } else {
      high = at;
      over = value;
      under = last > 0 ? .5 * under : under;
      last = 1;
    }
  }
  return high;
}

// The values at the points of the axes: what place_ratio and place_near undo.
double ratio_of(size_t i, size_t count, double half) {
  const double x = static_cast<double>(i) / static_cast<double>(count);
  return half * x / (1 - x);
}
double near_of(size_t i, size_t count) {
  const double x = static_cast<double>(i) / static_cast<double>(count - 1);
  return x * x;
}

// Points of the grid of the readers: the time constants of the wire and of the way over the ramp, and the near part of the load.
constexpr uint32_t reader_wires = 25, reader_nears = 5, ways = 33;
// The time constant of a gate with the load that it sees, over the ramp behind it. It hardly depends on the gate, its load, or the
// library, so that the readers get by with this one. Where a wire hides more than this part of the load it grows no further.
constexpr double typical_gate = .3, typical_hidden = .5;

}  // namespace

// The edge of a gate with a capacitor alone: the ramp behind the gate that brings the output from the lower to the middle threshold
// as fast as a ramp of length 1 gets there, and the time from the lower to the upper one.
class Pi_response::Lumped {
public:
  struct Edge_shape {
    double gate, rise, width;
  };
  Lumped(double lower, double middle, double upper)
      : last_width_(std::log((1 - lower) / (1 - upper)) / std::log((1 - lower) / (1 - middle)) * (middle - lower)) {
    for (size_t i = 0; i < points; ++i) {
      const double part = ratio_of(i, points, half);
      const Edge edge(part, 0, 1, 1);
      const double start = edge.crossing(lower), rise = (middle - lower) / (edge.crossing(middle) - start);
      shapes_[i] = {part * rise, rise, rise * (edge.crossing(upper) - start)};
    }
    // A step behind the gate: nothing is faster.
    const double slowest = (middle - lower) / std::log((1 - lower) / (1 - middle));
    shapes_[points] = {slowest, 0, last_width_};
  }
  [[nodiscard]] Edge_shape at(double gate) const {
    if (gate >= shapes_[points].gate) {
      return {gate, 0, last_width_ * gate / shapes_[points].gate};
    }
    const auto next = std::upper_bound(shapes_.begin() + 1, shapes_.end(), gate, [](double g, const Edge_shape& s) { return g < s.gate; });
    const auto &a = *(next - 1), &b = *next;
    const double part = (gate - a.gate) / (b.gate - a.gate);
    return {gate, a.rise + part * (b.rise - a.rise), a.width + part * (b.width - a.width)};
  }

private:
  static constexpr size_t points = 128;
  std::array<Edge_shape, points + 1> shapes_;
  double last_width_;
};

Pi_response::Pi_response(double lower, double middle, double upper, double derate)
    : lower_(lower)
    , middle_(middle)
    , upper_(upper)
    , derate_(derate)
    , swing_(static_cast<float>(derate / (upper - lower)))
    , gate_factor_(static_cast<float>(-std::log(middle)))
    , step_slew_(static_cast<float>(std::log((1 - lower) / (1 - upper)) / derate))
    , gates_(gates * wires * nears)
    , readers_(reader_wires * reader_nears * ways) {
  const Lumped lumped(lower, middle, upper);
  for (size_t g = 0; g < gates; ++g) {
    for (size_t w = 0; w < wires; ++w) {
      for (size_t n = 0; n < nears; ++n) {
        gates_[(g * wires + w) * nears + n] = solve(ratio_of(g, gates, half), ratio_of(w, wires, half), near_of(n, nears), lumped);
      }
    }
  }
  const auto shortest = static_cast<float>(ratio_of(1, wires, half));
  const auto beginning = at(typical_gate, shortest, 1, {0, 0});
  short_share_ = (1 - beginning.share) / shortest;
  short_stretch_ = (beginning.stretch - 1) / shortest;
  for (size_t w = 0; w < reader_wires; ++w) {
    for (size_t n = 0; n < reader_nears; ++n) {
      solve_readers(ratio_of(w, reader_wires, half), near_of(n, reader_nears), &readers_[(w * reader_nears + n) * ways]);
    }
  }
}

const Pi_response& Pi_response::of(double lower, double middle, double upper, double derate) {
  static std::mutex mutex;
  static std::vector<std::unique_ptr<const Pi_response>> all;
  const std::scoped_lock lock(mutex);
  for (const auto& one : all) {
    if (one->lower_ == lower && one->middle_ == middle && one->upper_ == upper && one->derate_ == derate) {
      return *one;
    }
  }
  return *all.emplace_back(std::make_unique<const Pi_response>(lower, middle, upper, derate));
}

// In units of the total load and of the ramp: the capacitor that takes the same charge as the pi until the end of the ramp.
double Pi_response::effective_load(double gate, double wire, double near) {
  if (wire <= 0 || near >= 1) {
    return 1;
  }
  const Edge edge(gate, wire, near, 1);
  const double slow_end = end_of_ramp(edge.slow), fast_end = end_of_ramp(edge.fast);
  const double charge = near * (edge.slow_part * slow_end + (1 - edge.slow_part) * fast_end)
                        + (1 - near) * (edge.slow * slow_end - edge.fast * fast_end) / (edge.slow - edge.fast);
  return root(near, 1, charge, [&](double c) { return c * end_of_ramp(gate * c); });
}

Pi_response::Point Pi_response::solve(double gate, double wire, double near, const Lumped& lumped) const {
  if (wire <= 0 || near >= 1) {
    return {1, 1};
  }
  const double load = effective_load(gate, wire, near);
  const auto alone = lumped.at(gate * load);
  const Edge edge(gate, wire, near, alone.rise);
  return {static_cast<float>((load - near) / (1 - near)), static_cast<float>((edge.crossing(upper_) - edge.crossing(lower_)) / alone.width)};
}

// In units of the ramp that has the slew at the gate: the typical gate that makes this slew behind the pi, and then every way.
void Pi_response::solve_readers(double wire, double near, Arrival* out) const {
  const auto edge_of = [&](double rise) {
    double gate = typical_gate;
    for (int i = 0; i < 6; ++i) {
      gate = typical_gate / std::max(1 - typical_hidden, effective_load(gate, wire / rise, near));
    }
    return Edge(gate * rise, wire, near, rise);
  };
  const double wanted = upper_ - lower_;
  // The output of the gate is never as fast as the ramp behind it.
  const auto edge = edge_of(root(1e-3, 1, wanted, [&](double rise) {
    const auto e = edge_of(rise);
    return e.crossing(upper_) - e.crossing(lower_);
  }));
  const double start = edge.crossing(middle_);
  out[0] = {1, 1};
  for (size_t i = 1; i < ways; ++i) {
    const double way = ratio_of(i, ways, half);
    const double width = edge.crossing(upper_, way) - edge.crossing(lower_, way), pole = way * std::log((1 - lower_) / (1 - upper_));
    out[i] = {static_cast<float>((edge.crossing(middle_, way) - start) / way), static_cast<float>(width / (wanted + pole))};
  }
}

std::pair<float, float> Pi_response::reader(const Pi_load& load, float slew, float elmore_ps) const {
  if (!(elmore_ps > 0)) {
    return {0.f, slew};
  }
  if (!(slew > 0) || elmore_ps < slew * 1e-3f) {
    return {elmore_ps, slew};
  }
  const float full = ramp(slew);
  const auto w = place_ratio(load.wire_ps(), full, reader_wires), e = place_ratio(elmore_ps, full, ways);
  const auto n = place_near(std::min(1.f, load.near_ff / load.total_ff), reader_nears);
  const auto mix
      = [](const Arrival& a, const Arrival& b, float part) { return Arrival{a.delay + part * (b.delay - a.delay), a.slew + part * (b.slew - a.slew)}; };
  const auto along_way = [&](const Arrival* p) { return mix(p[0], p[1], e.part); };
  const auto along_near = [&](const Arrival* p) { return mix(along_way(p), along_way(p + ways), n.part); };
  const auto* corner = &readers_[(w.low * reader_nears + n.low) * ways + e.low];
  const auto result = mix(along_near(corner), along_near(corner + reader_nears * ways), w.part);
  return {elmore_ps * result.delay, std::max(slew, (slew + step_slew_ * elmore_ps) * result.slew)};
}

}  // namespace livehd::timing::fast
