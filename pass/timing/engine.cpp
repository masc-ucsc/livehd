// This file is distributed under the BSD 3-Clause License. See LICENSE for
// details.
#include "engine.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <bit>
#include <cmath>
#include <cstring>
#include <exception>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "core/critical_path.hpp"
#include "sdc.hpp"
#include "virtual_tree.hpp"
#include "window.hpp"
#include "worker_pool.hpp"

namespace livehd::timing::fast {
namespace {
constexpr std::string_view inverted_note =
    "inverted branch clocks a sequential pin: half-cycle endpoint timing is "
    "unsupported";

// A ramp of full duration T through a pole of time constant tc, before the
// results are bounded: the delay of the middle-threshold crossing and the
// lower->upper span over the derate. Each crossing is the midpoint of a fixed
// bisection; a Newton root first lets the bisection skip the evaluations whose
// side is already known, so the result is bit-identical to evaluating every
// midpoint (about 1.9x faster).
std::pair<double, double> ramp_crossings(double T, double tc,
                                         const Cell_types::Slew_measure &m) {
  const auto y = [&](double t) {
    if (t <= 0) {
      return 0.0;
    }
    if (t <= T) {
      return (t - tc * -std::expm1(-t / tc)) / T;
    }
    return 1 - tc / T * (std::exp(-(t - T) / tc) - std::exp(-t / tc));
  };
  // y and its slope from one exponential, for the root search only (as accurate
  // as y, not bit-equal to it)
  const double tail = -std::expm1(-T / tc); // 1 - e^(-T / tc)
  const auto y_slope = [&](double t) {
    if (t <= T) {
      const double e = -std::expm1(-t / tc);
      return std::pair{(t - tc * e) / T, e / T};
    }
    const double d = std::exp(-(t - T) / tc) * tail;
    return std::pair{1 - tc / T * d, d / T};
  };
  // |computed y - true y| stays far below this (the tail term cancels by up to
  // tc / T).
  const double eps = 1e-13 * (1 + tc / T);
  const double width = T + 30 * tc;
  const auto cross = [&](double v) {
    // The bisection below is the reference: its path decides the result. y is
    // monotone, so once y(r - d) and y(r + d) bracket v with a margin over the
    // rounding of y, a midpoint outside (r - d, r + d) needs no evaluation.
    double a = 0, b = width, r = std::min(b, v * T + tc), f = 0, s = 0;
    for (int k = 0; k < 100; ++k) {
      std::tie(f, s) = y_slope(r);
      if (f == v || b - a <= 1e-15 * width) {
        break;
      }
      (f < v ? a : b) = r;
      double next = s > 0 ? r - (f - v) / s : .5 * (a + b);
      if (!(next > a && next < b)) {
        next = .5 * (a + b);
      }
      if (std::abs(next - r) <= 1e-15 * width) {
        break; // f and s stay those of r
      }
      r = next;
    }
    // Midpoints at or under below_r are below v, at or over above_r above it.
    // |y''| <= 1 / (tc T), so around r y(r + d) >= y(r) + s d - d^2 / (2 tc T)
    // (and symmetrically below): a half-width d from the slope alone when that
    // clears v by the rounding margin; else two evaluations of y at growing
    // distances.
    double below_r = -1, above_r = width + 1;
    const double slope_r = s * (1 - 1e-9), need = std::abs(f - v) + 2 * eps;
    if (const double d = 2 * need / std::max(slope_r, 1e-300);
        slope_r > 0 && d * d / (2 * tc * T) < .5 * slope_r * d) {
      below_r = r - d;
      above_r = r + d;
    } else {
      for (double probe = 1e-12 * width; probe < width; probe *= 100) {
        if (y(r - probe) + eps < v - eps && y(r + probe) - eps > v + eps) {
          below_r = r - probe;
          above_r = r + probe;
          break;
        }
      }
    }
    double lo = 0, hi = width;
    for (int i = 0; i < 40 && hi - lo > 1e-4; ++i) {
      const double mid = .5 * (lo + hi);
      const bool below = mid <= below_r   ? true
                         : mid >= above_r ? false
                                          : y(mid) < v;
      (below ? lo : hi) = mid;
    }
    return .5 * (lo + hi);
  };
  const double delay = cross(m.middle) - m.middle * T;
  const double out = (cross(m.upper) - cross(m.lower)) / m.derate;
  return {delay, out};
}

// The delay and slew a sink sees through its wire, the way OpenSTA's dmp delay
// calculator reads them (DmpAlg::loadDelaySlew): the driver output is a
// saturating ramp whose `slew` is measured between the library's lower and
// upper thresholds, and the sink is that ramp through one pole whose time
// constant is the sink's Elmore delay `tau`. Delay is the sink's
// middle-threshold crossing less the ramp's own, slew the sink's lower->upper
// span. A long heavily loaded net then reports the multi-ns slew OpenSTA
// reports at its far sinks; a short wire leaves the driver slew unchanged
// (delay = tau when tau is under 0.1% of the slew, as OpenSTA does).
std::pair<float, float> ramp_through_pole(float slew, float tau,
                                          const Cell_types::Slew_measure &m) {
  if (!(tau > 0)) {
    return {0.f, slew};
  }
  if (!(slew > 0) || tau < slew * 1e-3f) {
    return {tau, slew};
  }
  const double T = double(slew) * m.derate /
                   (m.upper - m.lower); // the full 0->1 ramp duration
  const auto [delay, out] = ramp_crossings(T, tau, m);
  return {static_cast<float>(std::max(0.0, delay)),
          static_cast<float>(std::max<double>(slew, out))};
}

constexpr float inf = std::numeric_limits<float>::infinity();

struct Combo {
  int8_t in, out;
};
constexpr Combo positive[2] = {{0, 0}, {1, 1}};
constexpr Combo negative[2] = {{0, 1}, {1, 0}};
constexpr Combo any[4] = {{0, 0}, {0, 1}, {1, 0}, {1, 1}};
constexpr Combo rising_launch_combos[2] = {
    {0, 0}, {0, 1}}; // the rising clock edge launches both output transitions

// The (input, output) transition pairs an arc can carry, in the order its
// delays are stored.
std::span<const Combo> combos_of(const Arc &arc) {
  if (arc.kind == Arc_kind::launch) {
    static constexpr Combo falling_launch_combos[2] = {{1, 0}, {1, 1}};
    return arc.falling ? falling_launch_combos : rising_launch_combos;
  }
  if (arc.kind != Arc_kind::combinational) {
    return {};
  }
  switch (arc.sense) {
  case Sense::positive:
    return positive;
  case Sense::negative:
    return negative;
  case Sense::non_unate:
    return any;
  }
  return any;
}

bool timed_arc(const Arc &arc) {
  return arc.kind == Arc_kind::combinational || arc.kind == Arc_kind::launch;
}
} // namespace

// ramp_through_pole as the engine asks for it: at every sink, each time its
// driver moves. Both results scale with the ramp: over T they depend only on
// tau / T, so they are solved once per threshold set on a grid of that ratio
// and read back by cubic interpolation, within a millionth of T. A ratio off
// the grid takes the solve.
class Ramp_curve {
public:
  explicit Ramp_curve(const Cell_types::Slew_measure &m)
      : m_(m), delay_(points), out_(points) {
    const double T = 1e6; // the solve stops at a fixed time step: far under one
                          // part in 1e9 of this ramp
    for (size_t i = 0; i < points; ++i) {
      const auto [delay, out] = ramp_crossings(
          T, T * std::exp(first + step * static_cast<double>(i)), m_);
      delay_[i] = delay / T;
      out_[i] = out / T;
    }
  }

  [[nodiscard]] bool measures(const Cell_types::Slew_measure &m) const {
    return m.lower == m_.lower && m.upper == m_.upper &&
           m.middle == m_.middle && m.derate == m_.derate;
  }

  [[nodiscard]] std::pair<float, float> operator()(float slew,
                                                   float tau) const {
    if (!(tau > 0)) {
      return {0.f, slew};
    }
    if (!(slew > 0) || tau < slew * 1e-3f) {
      return {tau, slew};
    }
    const double T = double(slew) * m_.derate / (m_.upper - m_.lower);
    const double x = (std::log(tau / T) - first) / step;
    if (!(x >= 1 && x < static_cast<double>(points - 2))) {
      return ramp_through_pole(slew, tau, m_);
    }
    const auto i = static_cast<size_t>(x);
    const double f = x - static_cast<double>(i);
    const auto at =
        [&](const std::vector<double>
                &v) { // Catmull-Rom through the four grid values around x
          const double a = v[i - 1], b = v[i], c = v[i + 1], d = v[i + 2];
          return b + .5 * f *
                         (c - a +
                          f * (2 * a - 5 * b + 4 * c - d +
                               f * (3 * (b - c) + d - a)));
        };
    return {static_cast<float>(std::max(0.0, T * at(delay_))),
            static_cast<float>(std::max<double>(slew, T * at(out_)))};
  }

private:
  static constexpr size_t points = 2048;
  static constexpr double first =
      -9.5; // ln(tau / T) of the first grid point; tau / T from 7.5e-5 to 1.2e3
  static constexpr double step = 16.5 / static_cast<double>(points - 1);
  Cell_types::Slew_measure m_;
  std::vector<double> delay_, out_;
};

namespace {

// The curve of one threshold set, solved the first time it is asked for and
// kept for the process: every engine of a library shares it.
const Ramp_curve &ramp_curve(const Cell_types::Slew_measure &m) {
  static std::mutex mutex;
  static std::vector<std::unique_ptr<Ramp_curve>> curves;
  const std::scoped_lock lock(mutex);
  for (const auto &curve : curves) {
    if (curve->measures(m)) {
      return *curve;
    }
  }
  return *curves.emplace_back(std::make_unique<Ramp_curve>(m));
}

} // namespace

Wire_response::Wire_response(const Cell_types::Slew_measure &measure)
    : curve_(&ramp_curve(measure)) {}
std::pair<float, float> Wire_response::operator()(float slew, float tau) const {
  return (*curve_)(slew, tau);
}

std::optional<float> Constraints::single_period() const {
  // The falling edge of a clock is listed as a clock of its own.
  if (clocks.size() != falling_clocks.size() + 1 || !port_period_ps.empty()) {
    return {};
  }
  const auto period = clocks.front().period_ps;
  return std::isfinite(period) && period > 0 ? std::optional(period)
                                             : std::nullopt;
}

std::optional<float> Constraints::single_full_cycle_period() const {
  return clocks.size() == 1 && unsupported.empty() ? common_full_cycle_period()
                                                   : std::nullopt;
}

std::optional<float> Constraints::common_full_cycle_period() const {
  if (clocks.empty() || !port_period_ps.empty() || has_absolute_setup) {
    return {};
  }
  const auto period = clocks.front().period_ps;
  if (!std::isfinite(period) || period <= 0 ||
      std::ranges::any_of(
          clocks,
          [period](const Clock &clock) { return clock.period_ps != period; }) ||
      !std::ranges::all_of(setup_relation_ps,
                           [period](float edge) {
                             return edge == period ||
                                    edge ==
                                        std::numeric_limits<float>::infinity();
                           }) ||
      std::ranges::any_of(endpoint_relations, [](const auto &edge) {
        return std::isfinite(edge.setup_ps);
      })) {
    return {};
  }
  return period;
}

Engine::Engine(Netlist &netlist, Constraints constraints, Options options)
    : netlist_(&netlist), types_(netlist.types()),
      constraints_(std::move(constraints)), options_(std::move(options)) {
  corners_ = types_.corners();
  if (corners_ > 31) {
    throw std::invalid_argument("at most 31 corners");
  }
  hold_corner_ =
      options_.hold_corner == no_index ? corners_ - 1 : options_.hold_corner;
  if (hold_corner_ >= corners_ || options_.path_corner >= corners_) {
    throw std::invalid_argument("hold or path corner out of range");
  }
  options_.depth_margin.resize(corners_, 0.f);
  for (size_t k = 0; k < corners_; ++k) {
    ramp_.push_back(&ramp_curve(types_.slew_measure(k)));
  }
  complete_clock_phases(constraints_, netlist);
  groups_ = std::max<uint32_t>(1, constraints_.groups);
  if (groups_ > 32) {
    throw std::invalid_argument("at most 32 launch groups");
  }
  slots_ = corners_ * groups_;
  const auto relations =
      groups_ * std::max<size_t>(1, constraints_.clocks.size());
  if ((!constraints_.setup_relation_ps.empty() &&
       constraints_.setup_relation_ps.size() != relations) ||
      (!constraints_.fixed_setup.empty() &&
       constraints_.fixed_setup.size() != relations) ||
      (!constraints_.hold_relation_ps.empty() &&
       constraints_.hold_relation_ps.size() != relations) ||
      (!constraints_.nominal_edges_ps.empty() &&
       constraints_.nominal_edges_ps.size() != relations)) {
    throw std::invalid_argument("clock relations do not match groups x clocks");
  }
  const auto clocks = constraints_.clocks.size();
  if (std::ranges::any_of(constraints_.falling_clocks,
                          [clocks](auto clock) { return clock >= clocks; })) {
    throw std::invalid_argument("falling clock index out of range");
  }
  for (const auto &[pin, by_clock] : constraints_.register_groups) {
    if (pin >= netlist_->pins() || by_clock.size() != clocks ||
        std::ranges::any_of(by_clock,
                            [this](auto group) { return group >= groups_; })) {
      throw std::invalid_argument("invalid register launch groups");
    }
  }
  if (!constraints_.port_period_ps.empty() &&
      constraints_.port_period_ps.size() != clocks) {
    throw std::invalid_argument(
        "port setup periods do not match capture clocks");
  }
  if (constraints_.default_input_group >= groups_) {
    throw std::invalid_argument("default input group out of range");
  }
  for (auto factors :
       {constraints_.clock_derates.cell, constraints_.clock_derates.net}) {
    for (float factor : factors) {
      if (!(factor > 0) || !std::isfinite(factor)) {
        throw std::invalid_argument("invalid clock delay derate");
      }
    }
  }
  refresh_cases(false);
  prepare();
}

template <class T> void Engine::store(std::vector<T> &v, size_t i, T value) {
  if (journal_on_ && !(v[i] == value)) {
    Undo undo{};
    undo.index = i;
    if (static_cast<const void *>(&v) == static_cast<const void *>(&arrival_)) {
      undo.kind = Undo_kind::arrival;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&slew_)) {
      undo.kind = Undo_kind::slew;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&required_)) {
      undo.kind = Undo_kind::required;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&depth_)) {
      undo.kind = Undo_kind::depth;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&early_load_)) {
      undo.kind = Undo_kind::early_load;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&load_)) {
      undo.kind = Undo_kind::load;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&wire_.net_cap_ff)) {
      undo.kind = Undo_kind::wire_cap;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&wire_.sink_delay_ps)) {
      undo.kind = Undo_kind::wire_delay;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&wire_.sink_slew_ps)) {
      undo.kind = Undo_kind::wire_slew;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&wire_.sink_res_kohm)) {
      undo.kind = Undo_kind::wire_res;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&wire_.near_cap_ff)) {
      undo.kind = Undo_kind::wire_near;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&wire_.far_res_kohm)) {
      undo.kind = Undo_kind::wire_far;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&wire_.sink_spread_ps)) {
      undo.kind = Undo_kind::wire_spread;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&behind_)) {
      undo.kind = Undo_kind::behind;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&endpoint_required_)) {
      undo.kind = Undo_kind::endpoint_required;
    } else if (static_cast<const void *>(&v) ==
               static_cast<const void *>(&endpoint_slack_)) {
      undo.kind = Undo_kind::endpoint_slack;
    } else {
      undo.kind = Undo_kind::arc_delay;
    }
    if constexpr (std::is_same_v<T, float>) {
      std::memcpy(&undo.old_bits, &v[i], sizeof(float));
    } else {
      undo.old_bits = v[i];
    }
    journal_.push_back(undo);
  }
  v[i] = value;
}

// The tree delay a sink's arrival used (NaN: none), journaled like the arrival
// it belongs to.
void Engine::store_virtual_delay(size_t i, float value) {
  const float old = virt_delay_[i];
  if (std::isnan(old) ? std::isnan(value) : old == value) {
    return;
  }
  if (journal_on_) {
    Undo undo{};
    undo.kind = Undo_kind::virtual_delay;
    undo.index = i;
    std::memcpy(&undo.old_bits, &old, sizeof(float));
    journal_.push_back(undo);
  }
  virt_delay_[i] = value;
}

void Engine::store_predecessor(size_t i, Predecessor value) {
  if (journal_on_ && !(predecessor_[i].pin == value.pin &&
                       predecessor_[i].transition == value.transition)) {
    journal_.push_back({Undo_kind::predecessor, predecessor_[i].transition,
                        predecessor_[i].pin, i});
  }
  predecessor_[i] = value;
}

std::unique_ptr<Engine> Engine::replica(Netlist &copy) const {
  // A session that took all its edits back leaves the evaluated state.
  if (!journal_.empty() || grouped_ || !fwd_heap_.empty() ||
      !bwd_heap_.empty()) {
    throw std::logic_error("replica of an engine with edits");
  }
  std::unique_ptr<Engine> out(new Engine(*this));
  out->netlist_ = &copy;
  out->options_.threads = 1;
  return out;
}

void Engine::set_wire(Wire_model wire) {
  wire_ = std::move(wire);
  pi_.clear();
  for (size_t k = 0; !wire_.far_res_kohm.empty() && k < corners_; ++k) {
    const auto &m = types_.slew_measure(k);
    pi_.push_back(&Pi_response::of(m.lower, m.middle, m.upper, m.derate));
  }
  compute_loads();
}

void Engine::set_si_caps(std::vector<float> late_ff,
                         std::vector<float> early_ff) {
  end_edits();
  wire_.si_late_cap_ff = std::move(late_ff);
  wire_.si_early_cap_ff = std::move(early_ff);
  compute_loads();
}

// The capacitance of a sink pin, the larger of rise and fall, or the load of an
// output port.
float Engine::sink_cap(uint32_t pin, size_t corner) const {
  const auto cell = netlist_->cell_of(pin);
  const auto type = netlist_->type_of(cell);
  if (type == Cell_types::output_port_type) {
    return port_load_[cell];
  }
  const auto local = netlist_->local_of(pin);
  return std::max(types_.pin_cap(type, local, corner, 0),
                  types_.pin_cap(type, local, corner, 1));
}

float Engine::wire_delay(uint32_t pin, size_t corner, bool early) const {
  const size_t at = static_cast<size_t>(pin) * corners_ + corner;
  float delay = wire_.sink_delay_ps.empty() ? 0.f : wire_.sink_delay_ps[at];
  if (pin < wire_.sink_res_kohm.size() && wire_.sink_res_kohm[pin] > 0) {
    if (const auto net = netlist_->net_of(pin); net != no_index) {
      const auto own =
          static_cast<float>(1 - wire_.sharing.pins) * sink_cap(pin, corner);
      delay += wire_.sink_res_kohm[pin] *
               (behind_[static_cast<size_t>(net) * corners_ + corner] + own);
    }
  }
  return early && at < wire_.sink_spread_ps.size()
             ? std::max(0.f, delay - wire_.sink_spread_ps[at])
             : delay;
}

Pi_load Engine::pi_load(uint32_t net, size_t corner,
                        uint32_t early_sink) const {
  if (wire_.far_res_kohm.empty() || net == no_index || virtual_net(net)) {
    return {};
  }
  const size_t at = static_cast<size_t>(net) * corners_ + corner;
  Pi_load load{load_[at], wire_.near_cap_ff[at], wire_.far_res_kohm[at]};
  if (early_sink != no_index && !wire_.sink_spread_ps.empty()) {
    if (const float late = wire_delay(early_sink, corner); late > 0) {
      load.total_ff =
          load.near_ff + std::max(0.f, load.total_ff - load.near_ff) *
                             (wire_delay(early_sink, corner, true) / late);
    }
  }
  return load;
}

Engine::Edge_time Engine::gate_time(uint32_t delay_table, uint32_t slew_table,
                                    float input_slew, float load_ff,
                                    Pi_load net, size_t corner,
                                    float no_slew) const {
  if (net.kohm > 0 && slew_table != no_index) {
    net.total_ff = load_ff;
    auto delay = types_.at_slew(delay_table, input_slew),
         slew = types_.at_slew(slew_table, input_slew);
    const auto gate = pi_[corner]->gate(net, delay, slew);
    return {delay(gate.load_ff),
            std::max(0.f, slew(gate.load_ff)) * gate.stretch};
  }
  const Query query{input_slew, load_ff, 0.f, 0.f};
  return {types_.lookup(delay_table, query),
          slew_table == no_index
              ? no_slew
              : std::max(0.f, types_.lookup(slew_table, query))};
}

std::pair<float, float> Engine::wire_time(const Pi_load &net, size_t corner,
                                          float slew,
                                          float wire_delay_ps) const {
  return net.kohm > 0 ? pi_[corner]->reader(net, slew, wire_delay_ps)
                      : (*ramp_[corner])(slew, wire_delay_ps);
}

float Engine::net_load(uint32_t net, size_t corner, bool early) const {
  return early ? early_load_[net]
               : load_[static_cast<size_t>(net) * corners_ + corner];
}

// Re-reference a transparent data arrival to the latch's opening edge. This
// permits consecutive opposite-phase latches to borrow time across periods.
Engine::Latch_phase Engine::latch_phase(uint32_t cell, uint32_t group,
                                        bool early) const {
  const auto &shape = types_.type(netlist_->type_of(cell)).clock_shape;
  const auto gate = netlist_->pin(cell, shape.inputs[0]);
  if (fixed(gate)) {
    return {bool(case_value_[gate]) != shape.polarity ? group : no_index, 0};
  }
  const auto clock = pin_clock_[gate];
  if (!clock_pin_[gate] || clock >= constraints_.falling_clocks.size() ||
      constraints_.nominal_edges_ps.empty()) {
    return {no_index, 0};
  }
  // The gate may sit behind an inverter: an active-high latch on an inverted
  // branch opens at the source fall.
  const auto open = edge_clock(gate, shape.polarity),
             close = edge_clock(gate, !shape.polarity);
  const auto endpoint = endpoint_of(netlist_->pin(cell, shape.inputs[1]));
  if ((early ? hold_relation(group, close) : setup_relation(group, close)) ==
          inf ||
      (endpoint != no_endpoint &&
       endpoint_override_[endpoint * groups_ + group] == inf)) {
    return {no_index, 0};
  }
  const auto n = constraints_.clocks.size();
  const auto close_time = constraints_.nominal_edges_ps[group * n + close];
  const auto width =
      constraints_
          .nominal_edges_ps[constraints_.clocks[open].group * n + close];
  return {launch_group(gate, open), close_time - width};
}

uint32_t Engine::edge_clock(uint32_t pin, unsigned transition) const {
  const uint32_t clock = pin_clock_[pin];
  if (clock >= constraints_.falling_clocks.size()) {
    return transition
               ? no_index
               : clock; // no phase tables: the rising domain alone, as declared
  }
  return (transition != 0) != (clock_inverted_[pin] != 0)
             ? constraints_.falling_clocks[clock]
             : clock;
}

uint32_t Engine::launch_group(uint32_t pin, uint32_t clock) const {
  const auto it = constraints_.register_groups.find(pin);
  return it == constraints_.register_groups.end()
             ? constraints_.clocks[clock].group
             : it->second.at(clock);
}

float Engine::setup_relation(size_t group, size_t clock) const {
  return constraints_.setup_relation_ps.empty()
             ? constraints_.clocks[clock].period_ps
             : constraints_
                   .setup_relation_ps[group * constraints_.clocks.size() +
                                      clock];
}

float Engine::hold_relation(size_t group, size_t clock) const {
  return constraints_.hold_relation_ps.empty()
             ? 0.f
             : constraints_
                   .hold_relation_ps[group * constraints_.clocks.size() +
                                     clock];
}

uint32_t Engine::input_group(uint32_t port_cell) const {
  const auto entry = port_input_[port_cell];
  return entry == no_index ? constraints_.default_input_group
                           : constraints_.inputs[entry].group;
}

// On a physical clock tree, compare its launch and capture paths with the
// actual rise and fall loads. The pre-CTS and virtual-tree models retain their
// conservative setup/hold load bounds.
std::array<float, 2> Engine::transition_loads(uint32_t net, size_t corner,
                                              bool early) const {
  if (net == no_index) {
    return {};
  }
  if (clock_sources_.empty() || virtual_net(net)) {
    const float load = net_load(net, corner, early);
    return {load, load};
  }
  float wire_cap = wire_.net_cap_ff.empty()
                       ? 0.f
                       : wire_.net_cap_ff[net * corners_ + corner];
  if (const auto &si = early ? wire_.si_early_cap_ff : wire_.si_late_cap_ff;
      net < si.size()) {
    wire_cap = std::max(0.f, wire_cap + si[net]);
  }
  std::array<float, 2> loads{wire_cap, wire_cap};
  for (const auto pin : netlist_->sinks_of(net)) {
    const auto cell = netlist_->cell_of(pin), type = netlist_->type_of(cell);
    for (unsigned t = 0; t < 2; ++t) {
      loads[t] +=
          type == Cell_types::output_port_type
              ? port_load_[cell]
              : types_.pin_cap(type, netlist_->local_of(pin), corner, t, early);
    }
  }
  return loads;
}

// The arrival and slew an input port launches with: its input delay and
// transition, or, behind a driving cell, the delay that cell adds for the load
// of the port's net and its output slew there.
Engine::Seed Engine::input_seed(uint32_t port_cell, size_t k, unsigned t,
                                bool early, bool clock_source,
                                float less_ff) const {
  Seed seed{0.f, constraints_.default_input_slew_ps};
  const auto entry = port_input_[port_cell];
  if (entry == no_index) {
    return seed;
  }
  const auto &in = constraints_.inputs[entry];
  if (!clock_source) {
    seed.arrival = in.delay(t, early);
    if (!std::isfinite(seed.arrival)) {
      return {seed.arrival, 0.f};
    }
  }
  seed.slew = in.slew_ps;
  if (in.drive_type == no_index) {
    return seed;
  }
  const auto net = netlist_->net_of(netlist_->pin(port_cell, 0u));
  const float load =
      std::max(0.f, transition_loads(net, k, early)[t] - less_ff);
  float add = early ? inf : -inf, slew = early ? inf : -inf;
  for (const auto &arc : types_.arcs_into(in.drive_type, in.drive_pin)) {
    if (!timed_arc(arc)) {
      continue;
    }
    for (const auto &combo : combos_of(arc)) {
      if (static_cast<unsigned>(combo.out) != t) {
        continue;
      }
      const auto delay_table = types_.table(arc, k, 0, t);
      if (delay_table == no_index) {
        continue;
      }
      const auto loaded =
          gate_time(delay_table, types_.table(arc, k, 1, t), in.slew_ps, load,
                    pi_load(net, k), k, in.slew_ps);
      const float extra =
          loaded.delay -
          types_.lookup(delay_table, Query{in.slew_ps, 0.f, 0.f, 0.f});
      add = early ? std::min(add, extra) : std::max(add, extra);
      slew = early ? std::min(slew, loaded.slew) : std::max(slew, loaded.slew);
    }
  }
  if (std::isfinite(add)) {
    seed.arrival += add;
    seed.slew = slew;
  }
  return seed;
}

float Engine::input_relief_ps(uint32_t port_cell, float less_ff) const {
  float relief = 0;
  for (size_t k = 0; k < corners(); ++k) {
    for (unsigned t = 0; t < 2; ++t) {
      const auto arrival = input_seed(port_cell, k, t, false).arrival;
      if (std::isfinite(arrival)) {
        relief = std::max(
            relief,
            arrival -
                input_seed(port_cell, k, t, false, false, less_ff).arrival);
      }
    }
  }
  return relief;
}

// Rows of a six-input truth table on which input i is high.
constexpr std::array<uint64_t, 6> case_basis{
    0xaaaaaaaaaaaaaaaaULL, 0xccccccccccccccccULL, 0xf0f0f0f0f0f0f0f0ULL,
    0xff00ff00ff00ff00ULL, 0xffff0000ffff0000ULL, 0xffffffff00000000ULL};

void Engine::refresh_cases(bool schedule) {
  cases_dirty_ = false;
  std::vector<int8_t> values(netlist_->pins(), -1);
  std::vector<uint64_t> rows(netlist_->cells(), ~uint64_t{0});
  std::vector<uint32_t> work;
  auto assign = [&](uint32_t p, bool value) {
    if (p >= values.size()) {
      throw std::invalid_argument("case pin out of range");
    }
    if (values[p] < 0) {
      values[p] = value;
      work.push_back(p);
    } else if (values[p] != value) {
      throw std::invalid_argument("conflicting case values on a timing pin");
    }
  };
  for (const auto &[pin, value] : netlist_->constants()) {
    assign(pin, value);
  }
  for (const auto &[pin, value] : constraints_.cases) {
    assign(pin, value);
  }
  for (uint32_t c = 0; c < netlist_->cells(); ++c) {
    const auto type = netlist_->type_of(c);
    for (const auto local : types_.type(type).constant_outputs) {
      assign(netlist_->pin(c, local), *types_.pin(type, local).function != 0);
    }
  }
  // Monotone worklist: even through a combinational cycle each pin can become
  // fixed only once.
  for (size_t i = 0; i < work.size(); ++i) {
    const auto p = work[i], c = netlist_->cell_of(p),
               type = netlist_->type_of(c);
    if (netlist_->is_driver(p)) {
      for (auto sink : netlist_->sinks_of(netlist_->net_of(p))) {
        assign(sink, values[p]);
      }
    }
    const auto &logic = types_.type(type);
    auto it = std::ranges::find(logic.logic_inputs, netlist_->local_of(p));
    if (it == logic.logic_inputs.end()) {
      continue;
    }
    const auto basis = case_basis[it - logic.logic_inputs.begin()];
    rows[c] &= values[p] ? basis : ~basis;
    for (uint32_t local = 0; local < logic.pin_count; ++local) {
      const auto truth = types_.pin(type, local).function;
      if (!truth) {
        continue;
      }
      const auto ones = *truth & rows[c];
      if (ones == 0 || ones == rows[c]) {
        assign(netlist_->pin(c, local), ones != 0);
      }
    }
  }
  case_value_.swap(values);
  case_rows_.swap(rows);
  if (schedule) {
    for (uint32_t p = 0; p < case_value_.size(); ++p) {
      const auto c = netlist_->cell_of(p);
      if ((p < values.size() ? values[p] : -1) == case_value_[p] &&
          (c < rows.size() ? rows[c] : ~uint64_t{0}) == case_rows_[c]) {
        continue;
      }
      if (key_[p] == unset_key) {
        continue;
      }
      push_forward(p);
      push_backward(p);
      dirty_clock(p);
      if (const auto e = endpoint_of(p); e != no_endpoint) {
        refresh_requirement(e);
        touch_endpoint(p);
      }
    }
  }
}

bool Engine::arc_enabled(uint32_t cell, const Arc &arc) const {
  const auto &shape = types_.type(netlist_->type_of(cell)).clock_shape;
  if ((arc.kind == Arc_kind::setup || arc.kind == Arc_kind::hold) &&
      shape.kind == liberty::Clock_cell_kind::latch &&
      netlist_->gating_latch(cell) && arc.from == shape.inputs[0] &&
      arc.falling == shape.polarity) {
    return false;
  }

  const auto type = netlist_->type_of(cell);
  if (unconstrained(cell)) {
    return arc.open;
  }
  return !types_.type(type).conditional ||
         types_.arc_timed(type, arc, case_rows_[cell]);
}

bool Engine::transition_enabled(uint32_t cell, const Arc &arc, unsigned in,
                                unsigned out) const {
  if (cell >= case_rows_.size() || case_rows_[cell] == ~uint64_t{0} ||
      arc.kind != Arc_kind::combinational) {
    return true;
  }
  const auto type = netlist_->type_of(cell);
  const auto truth = types_.pin(type, arc.to).function;
  if (!truth) {
    return true;
  }
  const auto &inputs = types_.type(type).logic_inputs;
  const auto it = std::ranges::find(inputs, arc.from);
  if (it == inputs.end()) {
    return true;
  }
  const auto i = it - inputs.begin();
  const auto stride = 1u << i;
  // Compare adjacent assignments that differ only on the switching input.
  const auto low_rows =
      case_rows_[cell] & (case_rows_[cell] >> stride) & ~case_basis[i];
  const auto high_outputs = *truth >> stride;
  const auto allowed =
      in == out ? (~*truth & high_outputs) : (*truth & ~high_outputs);
  return (allowed & low_rows) != 0;
}

void Engine::prepare() {
  const size_t pins = netlist_->pins(), cells = netlist_->cells();
  const size_t C = slots_;

  // Layout of the arc delays kept for the backward walk and for incremental
  // updates.
  arc_offset_.assign(types_.arc_total(), 0);
  type_block_.assign(types_.types(), 0);
  for (uint32_t t = 0; t < types_.types(); ++t) {
    uint32_t off = 0;
    const auto arcs = types_.arcs(t);
    for (size_t j = 0; j < arcs.size(); ++j) {
      arc_offset_[types_.type(t).first_arc + j] = off;
      off += static_cast<uint32_t>(combos_of(arcs[j]).size());
    }
    type_block_[t] = off;
  }
  cell_base_.assign(cells + 1, 0);
  for (uint32_t c = 0; c < cells; ++c) {
    cell_base_[c + 1] = cell_base_[c] + type_block_[netlist_->type_of(c)] *
                                            static_cast<uint32_t>(C);
  }
  arc_delay_.assign(cell_base_[cells], 0.f);

  arrival_.assign(pins * C * 2, -inf);
  slew_.assign(pins * C * 2, 0.f);
  required_.assign(pins * C * 2, inf);
  depth_.assign(pins * C * 2, 0);
  predecessor_.assign(pins * groups_ * 2, {});
  clock_pin_.assign(pins, 0);
  pin_clock_.assign(pins, 0);
  clock_inverted_.assign(pins, 0);
  cut_.assign(pins, 0);
  excluded_.assign(pins, 0);
  port_load_.assign(cells, 0.f);
  port_delay_.assign(cells, 0.f);

  for (const auto pin : constraints_.cut_pins) {
    if (pin >= pins) {
      throw std::invalid_argument("cut pin out of range");
    }
    cut_[pin] = by_constraint;
  }
  for (const auto pin : constraints_.excluded_endpoints) {
    if (pin >= pins) {
      throw std::invalid_argument("excluded endpoint out of range");
    }
    excluded_[pin] = 1;
  }
  // The constraint entries of each port, by one pass over the ports (a design
  // has thousands of both).
  port_input_.assign(cells, no_index);
  {
    std::unordered_map<std::string_view, uint32_t> input_cell, output_cell;
    for (const auto &port : netlist_->ports()) {
      (port.input ? input_cell : output_cell)[port.name] = port.cell;
    }
    for (uint32_t i = 0; i < constraints_.inputs.size(); ++i) {
      if (const auto it = input_cell.find(constraints_.inputs[i].port);
          it != input_cell.end()) {
        port_input_[it->second] = i;
      }
    }
    for (const auto &out : constraints_.outputs) {
      if (const auto it = output_cell.find(out.port); it != output_cell.end()) {
        port_load_[it->second] = out.load_ff;
        if (out.check) {
          port_delay_[it->second] = out.delay_ps;
        }
      }
    }
  }
  for (const auto &in : constraints_.inputs) {
    if (in.group >= groups_) {
      throw std::invalid_argument("input delay group out of range");
    }
    if (in.drive_type != no_index &&
        (in.drive_type >= types_.types() ||
         in.drive_pin >= types_.type(in.drive_type).pin_count)) {
      throw std::invalid_argument("driving cell out of range");
    }
  }
  for (const auto &clock : constraints_.clocks) {
    if (clock.group >= groups_) {
      throw std::invalid_argument("clock group out of range");
    }
  }
  const auto stopped = mark_clock_network();
  // Data starts at a clock pin only when a clock comes there. Behind a clock
  // gate that nobody recognized the enable would start it as well, a whole path
  // late. The output of a recognized gate is ordered after its clock input
  // alone (Netlist::levelize), so off the clock network it is not timed either.
  if (!constraints_.clocks.empty()) {
    for (uint32_t c = 0; c < cells; ++c) {
      const auto type = netlist_->type_of(c);
      if (!types_.type(type).sequential && !types_.type(type).memory) {
        continue;
      }
      for (const auto &arc : types_.arcs(type)) {
        if (const auto pin = netlist_->pin(c, arc.from);
            arc.kind == Arc_kind::launch && clock_pin_[pin] == 0 &&
            cut_[pin] == 0) {
          cut_[pin] = no_clock;
        }
      }
    }
  }
  for (const auto &[output, gate] : netlist_->discrete_clock_gates()) {
    if (clock_pin_[output] == 0 && cut_[output] == 0) {
      cut_[output] = no_clock;
    }
  }
  compute_loads();

  // Endpoints: the data pins of clocked flip-flops, and the primary outputs
  // that have an output delay.
  const auto clock_index = [&](const std::string &name) -> uint32_t {
    if (name.empty()) {
      return 0;
    }
    for (size_t i = 0; i < constraints_.clocks.size(); ++i) {
      if (constraints_.clocks[i].name == name) {
        return static_cast<uint32_t>(i);
      }
    }
    throw std::invalid_argument("unknown clock: " + name);
  };
  endpoints_.clear();
  report_.unclocked_endpoints = 0;
  report_.unclocked_flops = 0;
  report_.stopped_flops = 0;
  for (uint32_t c = 0; c < cells; ++c) {
    const auto type_id = netlist_->type_of(c);
    const auto &type = types_.type(type_id);
    if (type.untimed() && !netlist_->gating_latch(c)) {
      continue;
    }
    if (type_id == Cell_types::output_port_type) {
      continue; // below
    }
    bool clocked = true, any_check = false, still = false;
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      if (netlist_->untimed(netlist_->pin(c, local))) {
        continue;
      }
      bool has_setup = false, has_clock = true;
      uint32_t clock_pin = no_index;
      bool setup_falling = false;
      for (const auto &arc : types_.arcs_into(type_id, local)) {
        if (arc.kind == Arc_kind::setup || arc.kind == Arc_kind::hold) {
          if (arc.kind == Arc_kind::setup) {
            setup_falling = arc.falling;
          }
          has_setup = has_setup || arc.kind == Arc_kind::setup;
          clock_pin = netlist_->pin(c, arc.from);
        }
      }
      if (clock_pin == no_index ||
          (type.characterized_latch && fixed(clock_pin))) {
        continue;
      }
      any_check = true;
      if (clock_pin_[clock_pin] == 0 &&
          (fixed(clock_pin) || stopped[clock_pin])) {
        still = true; // the clock never moves here: nothing to check
        continue;
      }
      has_clock = clock_pin_[clock_pin] == 2 ||
                  (type.characterized_gate && clock_pin_[clock_pin] == 1);
      clocked = clocked && has_clock;
      if (has_setup && !excluded_[netlist_->pin(c, local)]) {
        if (has_clock) {
          if (const auto domain = edge_clock(clock_pin, setup_falling);
              domain != no_index) {
            endpoints_.push_back(
                {netlist_->pin(c, local), domain, false, false});
          }
        } else {
          ++report_.unclocked_endpoints;
        }
      }
    }
    if (any_check && !clocked) {
      ++report_.unclocked_flops;
    } else if (still) {
      ++report_.stopped_flops;
    }
  }
  {
    std::unordered_map<std::string_view, const Port *> output_pin;
    for (const auto &port : netlist_->ports()) {
      if (!port.input) {
        output_pin[port.name] = &port;
      }
    }
    for (const auto &out : constraints_.outputs) {
      const auto it = output_pin.find(out.port);
      if ((!out.check && !out.min_delay_ps) || it == output_pin.end()) {
        continue;
      }
      // An output port inside a clock network forwards the clock: it is not a
      // data endpoint.
      if (const auto pin = netlist_->pin(it->second->cell, 0);
          !excluded_[pin] && !netlist_->untimed(pin) && clock_pin_[pin] == 0) {
        endpoints_.push_back(
            {pin, clock_index(out.clock), true, !out.clocked || !out.check,
             out.min_delay_ps ? clock_index(out.min_clock) : no_index,
             out.min_delay_ps.value_or(0), !it->second->internal});
      }
    }
  }
  find_gate_controls();
  std::sort(endpoints_.begin(), endpoints_.end(),
            [](const Endpoint &a, const Endpoint &b) { return a.pin < b.pin; });
  endpoints_.erase(std::unique(endpoints_.begin(), endpoints_.end(),
                               [](const Endpoint &a, const Endpoint &b) {
                                 return a.pin == b.pin;
                               }),
                   endpoints_.end());
  endpoint_slack_.assign(endpoints_.size(), inf);
  slack_all_stale_ = true;
  endpoint_path_slack_.assign(endpoints_.size(), inf);
  endpoint_path_transition_.assign(endpoints_.size(), 0);
  endpoint_path_group_.assign(endpoints_.size(), 0);
  endpoint_override_.assign(endpoints_.size() * groups_,
                            std::numeric_limits<float>::quiet_NaN());
  for (const auto &relation : constraints_.endpoint_relations) {
    if (relation.group != no_index && relation.group >= groups_) {
      throw std::invalid_argument("endpoint relation group out of range");
    }
    const auto e = endpoint_of(relation.pin);
    if (e == no_endpoint) {
      continue;
    }
    for (size_t g = 0; g < groups_; ++g) {
      if (relation.group == no_index || relation.group == g) {
        // A false path wins over a delay, and of two delays the smaller.
        auto &slot = endpoint_override_[e * groups_ + g];
        slot = std::isnan(slot) ? relation.setup_ps
               : relation.setup_ps == inf || slot == inf
                   ? inf
                   : std::min(slot, relation.setup_ps);
      }
    }
  }
  clock_wns_.assign(std::max<size_t>(1, constraints_.clocks.size()) * corners_,
                    0.f);
  report_.groups = groups_;

  report_.unsupported = constraints_.unsupported;
  // Ideal clocks never enter the propagated clock walk. Check their polarity
  // here and retain this result across updates to other, propagated domains.
  report_.unsupported_clock_phase = unsupported_ideal_phase_;
  if (unsupported_ideal_phase_) {
    report_.unsupported.emplace_back(inverted_note);
  }
  for (const auto &line : netlist_->diagnostics()) {
    report_.unsupported.push_back(line);
  }
  if (types_.ignored_arcs() != 0) {
    report_.unsupported.push_back(std::format(
        "{} Liberty arcs are not timed (see Cell_types::diagnostics)",
        types_.ignored_arcs()));
  }
  if (report_.unclocked_flops != 0) {
    report_.unsupported.push_back(std::format(
        "{} flip-flops have no ideal clock from a clock source: not timed",
        report_.unclocked_flops));
  }
  if (constraints_.clocks.empty() && !endpoints_.empty()) {
    throw std::invalid_argument("endpoints without a clock");
  }
}

// Both edges of a clock have to get through a cell. A gate with a constant
// enable that never opens has at most the arc that ends a pulse under way.
bool Engine::passes_clock(uint32_t input, uint32_t output) const {
  const auto cell = netlist_->cell_of(input);
  std::array<bool, 2> passes{};
  for (const auto &arc :
       types_.arcs_into(netlist_->type_of(cell), netlist_->local_of(output))) {
    if (arc.kind != Arc_kind::combinational ||
        arc.from != netlist_->local_of(input) || !arc_enabled(cell, arc)) {
      continue;
    }
    for (const auto &[in, out] : combos_of(arc)) {
      // An arc without any table is not characterized: that says nothing about
      // its edges.
      const bool other_only = types_.table(arc, 0, 0, out) == no_index &&
                              types_.table(arc, 0, 0, out ^ 1) != no_index;
      passes[out] |= !other_only && transition_enabled(cell, arc, in, out);
    }
  }
  return passes[0] && passes[1];
}

// An integrated gate stays closed when all its enable and test inputs are tied
// low. Its arcs do not always tell: some libraries write only those of the open
// gate, others give them no condition.
bool Engine::closed_gate(uint32_t cell) const {
  if (!types_.type(netlist_->type_of(cell)).clock_gate) {
    return false;
  }
  bool controlled = false;
  for (uint32_t pin = netlist_->first_pin(cell),
                end = netlist_->first_pin(cell + 1);
       pin < end; ++pin) {
    if (netlist_->pin_type(pin).gate_control) {
      if (!fixed(pin) || case_value_[pin] != 0) {
        return false;
      }
      controlled = true;
    }
  }
  return controlled;
}

// The ideal clock: from each clock source through buffers and gates to the
// clock pins of flip-flops. Nothing inside it is timed as data; a flip-flop's
// clock pin is launched at time 0 with the clock's transition. A source of
// another clock (a generated clock on a divider, a clock made on a pin) ends
// the network that reaches it: what is behind belongs to that clock.
// Returns a flag per pin: the clock would come here, but only through a gate
// that never opens.
std::vector<uint8_t> Engine::mark_clock_network() {
  if (constraints_.clocks.size() > 255) {
    throw std::invalid_argument("at most 255 clocks");
  }
  std::vector<std::vector<uint32_t>> sources(constraints_.clocks.size());
  unsupported_ideal_phase_ = false;
  clock_sources_.clear();
  std::unordered_map<uint32_t, uint32_t>
      source_clock; // the last clock made on a pin owns it
  for (size_t c = 0; c < constraints_.clocks.size(); ++c) {
    const auto &clock = constraints_.clocks[c];
    if (!clock.source_pins.empty()) {
      for (const auto pin : clock.source_pins) {
        if (pin >= netlist_->pins()) {
          throw std::invalid_argument("clock source pin out of range");
        }
        sources[c].push_back(pin);
      }
    } else if (!clock.port.empty()) {
      for (const auto &port : netlist_->ports()) {
        if (port.input && port.name == clock.port) {
          sources[c].push_back(netlist_->pin(port.cell, 0));
        }
      }
      if (sources[c].empty()) {
        throw std::invalid_argument("clock port not found: " + clock.port);
      }
    }
    for (const auto pin : sources[c]) {
      source_clock[pin] = static_cast<uint32_t>(c);
    }
  }
  const auto latch_clock = [&](uint32_t pin) {
    const auto cell = netlist_->cell_of(pin);
    return netlist_->gating_latch(cell) &&
           netlist_->local_of(pin) ==
               types_.type(netlist_->type_of(cell)).clock_shape.inputs[0];
  };
  // A clock pin of a register or latch: the network ends here.
  const auto leaf = [&](uint32_t pin) {
    const auto &type = types_.type(netlist_->type_of(netlist_->cell_of(pin)));
    return latch_clock(pin) || (netlist_->pin_type(pin).clock &&
                                type.sequential && !type.clock_gate);
  };
  // PCRS owns the branches it builds. A gate already in the netlist, or a
  // buffer inserted afterwards, can bridge two of those branches without
  // carrying the publication attribute. Recover only clock-facing outputs.
  // Walking forward through every buffer would also take data fanouts of
  // the clock port out of data timing.
  std::vector<uint8_t> bridges;
  if (netlist_->has_published_clock()) {
    bridges.resize(netlist_->pins());
    std::vector<uint32_t> pending;
    for (uint32_t cell = 0; cell < netlist_->cells(); ++cell) {
      const auto& type = types_.type(netlist_->type_of(cell));
      if (!type.sequential && !type.clock_gate && !netlist_->gating_latch(cell)) {
        continue;
      }
      for (auto p = netlist_->first_pin(cell); p < netlist_->first_pin(cell + 1); ++p) {
        if (leaf(p) || (type.clock_gate && netlist_->pin_type(p).clock)) {
          pending.push_back(p);
        }
      }
    }
    while (!pending.empty()) {
      const auto sink = pending.back();
      pending.pop_back();
      const auto net = netlist_->net_of(sink);
      if (net == no_index || source_clock.contains(sink)) {
        continue;
      }
      const auto out = netlist_->driver_of(net);
      if (out == no_index || bridges[out] || source_clock.contains(out)) {
        continue;
      }
      const auto cell = netlist_->cell_of(out);
      const auto id = netlist_->type_of(cell);
      const auto& type = types_.type(id);
      const auto& shape = type.clock_shape;
      const auto discrete = netlist_->discrete_clock_gates().find(out);
      // Existing published cells still need their input branches traced.
      // Never infer a clock through arbitrary logic or an enable input.
      const bool wire = shape.kind == liberty::Clock_cell_kind::wire && shape.output == netlist_->local_of(out);
      const bool gate = shape.kind == liberty::Clock_cell_kind::gate && shape.output == netlist_->local_of(out);
      for (const auto& arc : types_.arcs_into(id, netlist_->local_of(out))) {
        if (arc.kind != Arc_kind::combinational) {
          continue;
        }
        const auto in = netlist_->pin(cell, arc.from);
        if (type.clock_gate) {
          if (!netlist_->pin_type(in).clock) {
            continue;
          }
        } else if (discrete != netlist_->discrete_clock_gates().end()) {
          if (discrete->second.clock != in) {
            continue;
          }
        } else if (!wire && !gate && !netlist_->published_clock_driver(out)) {
          // A chain of ordinary clock gates can have live enables.
          // This reverse walk only marks possible bridges. The forward
          // walk from actual clock sources selects the clock inputs.
          continue;
        }
        bridges[out] = 1;
        pending.push_back(in);
      }
    }
  }
  const auto clock_output = [&](uint32_t pin) { return bridges.empty() || bridges[pin] || netlist_->published_clock_driver(pin); };
  // Whether the network goes into a pin that a wire or a cell leads to.
  const auto enters = [&](uint32_t pin) {
    if (clock_pin_[pin] != 0 || fixed(pin) || source_clock.contains(pin)) {
      return false;
    }
    const auto cell = netlist_->cell_of(pin);
    const auto &type = types_.type(netlist_->type_of(cell));
    if (!netlist_->has_published_clock() || netlist_->is_driver(pin) ||
        latch_clock(pin) || netlist_->pin_type(pin).clock ||
        netlist_->type_of(cell) == Cell_types::output_port_type) {
      return true;
    }
    const auto local = netlist_->local_of(pin);
    return std::ranges::any_of(
        types_.arcs(netlist_->type_of(cell)), [&](const Arc &arc) {
          if (arc.kind != Arc_kind::combinational || arc.from != local ||
              type.clock_gate) {
            return false;
          }
          const auto out = netlist_->pin(cell, arc.to);
          const auto gate = netlist_->discrete_clock_gates().find(out);
          return clock_output(out) && (gate == netlist_->discrete_clock_gates().end() || gate->second.clock == pin);
        });
  };
  // One step along the network: the loads of a net, or the outputs of a cell.
  // `next` gets the pin, whether the way there inverts and whether both edges
  // get through.
  const auto onward = [&](uint32_t pin, auto &&next) {
    if (netlist_->net_of(pin) != no_index && netlist_->is_driver(pin)) {
      for (const auto sink : netlist_->sinks_of(netlist_->net_of(pin))) {
        next(sink, false, true);
      }
    }
    const auto cell = netlist_->cell_of(pin);
    const auto local = netlist_->local_of(pin);
    if (types_.type(netlist_->type_of(cell)).clock_gate &&
        !netlist_->pin_type(pin).clock) {
      return;
    }
    const bool closed = closed_gate(cell);
    for (const auto &arc : types_.arcs(netlist_->type_of(cell))) {
      if (arc.kind != Arc_kind::combinational || arc.from != local ||
          (!closed && !arc_enabled(cell, arc))) {
        continue;
      }
      const auto output = netlist_->pin(cell, arc.to);
      if (!clock_output(output)) {
        continue;
      }
      const auto found = netlist_->discrete_clock_gates().find(output);
      if (found != netlist_->discrete_clock_gates().end() &&
          found->second.clock != pin) {
        continue;
      }
      next(output, arc.sense == Sense::negative,
           !closed && passes_clock(pin, output));
    }
  };
  // A cell that lets one edge through may lack a table. Only a constant input
  // tells that a gate never opens.
  const auto held = [&](uint32_t cell) {
    for (uint32_t pin = netlist_->first_pin(cell),
                  end = netlist_->first_pin(cell + 1);
         pin < end; ++pin) {
      if (fixed(pin)) {
        return true;
      }
    }
    return false;
  };
  std::vector<uint32_t> work, shut;
  const auto reach = [&](uint32_t pin, uint32_t clock, bool source,
                         bool inverted) {
    if (source ? clock_pin_[pin] != 0 || fixed(pin) : !enters(pin)) {
      return;
    }
    pin_clock_[pin] = static_cast<uint8_t>(clock);
    clock_inverted_[pin] = inverted;
    if (leaf(pin)) {
      clock_pin_[pin] = 2;
      unsupported_ideal_phase_ |= inverted &&
                                  !constraints_.clocks[clock].propagated &&
                                  clock >= constraints_.falling_clocks.size();
      return;
    }
    clock_pin_[pin] = 1;
    work.push_back(pin);
  };
  for (size_t c = 0; c < constraints_.clocks.size(); ++c) {
    for (const auto pin : sources[c]) {
      if (source_clock[pin] == c) {
        reach(pin, static_cast<uint32_t>(c), true, false);
        if (constraints_.clocks[c].propagated) {
          clock_sources_.push_back(pin);
        }
      }
    }
    while (!work.empty()) {
      const auto pin = work.back();
      work.pop_back();
      onward(pin, [&](uint32_t to, bool inverts, bool passes) {
        if (passes) {
          reach(to, pin_clock_[pin], false, clock_inverted_[pin] != inverts);
        } else if (held(netlist_->cell_of(to))) {
          shut.push_back(to);
        }
      });
    }
  }
  // Behind the gates that never open, where no running clock comes either.
  std::vector<uint8_t> stopped(netlist_->pins(), 0);
  while (!shut.empty()) {
    const auto pin = shut.back();
    shut.pop_back();
    if (stopped[pin] == 0 && enters(pin)) {
      stopped[pin] = 1;
      if (!leaf(pin)) {
        onward(pin, [&](uint32_t to, bool, bool) { shut.push_back(to); });
      }
    }
  }
  return stopped;
}

// Walk only the marked clock topology. Both polarities need their own slews
// because an inverter turns a rising edge at a register into a falling
// transition upstream. Source edges are the zero of insertion delay. Data
// timing is seeded only at the sequential clock pins.
void Engine::dirty_clock(uint32_t pin) {
  if (pin < clock_index_.size() && clock_index_[pin] != no_index) {
    dirty_clocks_.push_back(pin);
  }
}

// A generated clock may be declared at a buffer after a counter and decoder.
// The counter Q and decoder still carry data. Track their clock waveforms
// separately, from the named master to the declared source only.
uint32_t Engine::waveform_domain(uint32_t pin) const {
  if (clock_pin_[pin]) {
    return pin_clock_[pin];
  }
  const auto it = generation_logic_.find(pin);
  return it == generation_logic_.end() ? no_index : it->second;
}
void Engine::trace_generated_clock_logic() {
  generation_logic_.clear();
  std::map<uint32_t, std::vector<uint32_t>> roots;
  for (const auto &[pin, master] : generated_masters_) {
    roots[master].push_back(pin);
  }
  for (const auto &[master, sources] : roots) {
    auto parents = [&](uint32_t pin, auto visit) {
      const auto net = netlist_->net_of(pin);
      if (net != no_index && !netlist_->is_driver(pin)) {
        visit(netlist_->driver_of(net));
        return;
      }
      const auto cell = netlist_->cell_of(pin), type = netlist_->type_of(cell);
      for (const auto &arc : types_.arcs_into(type, netlist_->local_of(pin))) {
        if (!arc_enabled(cell, arc)) {
          continue;
        }
        const auto from = netlist_->pin(cell, arc.from);
        if (arc.kind == Arc_kind::launch) {
          if (clock_pin_[from] && pin_clock_[from] == master) {
            visit(from);
          }
        } else if (arc.kind == Arc_kind::combinational) {
          if (types_.type(type).clock_gate && !netlist_->pin_type(from).clock) {
            continue;
          }
          const auto gate = netlist_->discrete_clock_gates().find(pin);
          if (gate == netlist_->discrete_clock_gates().end() ||
              gate->second.clock == from) {
            visit(from);
          }
        }
      }
    };
    std::vector<uint32_t> candidates;
    std::unordered_set<uint32_t> cone;
    const auto collect = [&](uint32_t pin) {
      if (!clock_pin_[pin] && cone.insert(pin).second) {
        candidates.push_back(pin);
      }
    };
    for (auto source : sources) {
      parents(source, collect);
    }
    for (size_t i = 0; i < candidates.size(); ++i) {
      parents(candidates[i], collect);
    }
    if (cone.empty()) {
      continue;
    }
    std::unordered_set<uint32_t> reached;
    for (auto pin : netlist_->order()) {
      if (!cone.contains(pin) || cut_[pin] == by_constraint) {
        continue;
      }
      bool from_master = false;
      parents(pin, [&](uint32_t from) {
        from_master |= (clock_pin_[from] && pin_clock_[from] == master) ||
                       reached.contains(from);
      });
      if (!from_master) {
        continue;
      }
      reached.insert(pin);
      auto [it, added] = generation_logic_.emplace(pin, master);
      if (!added && it->second != master) {
        throw std::invalid_argument(
            "shared generated-clock logic has multiple master clocks");
      }
    }
  }
}

void Engine::propagate_clocks(std::span<const uint32_t> dirty) {
  if (clock_sources_.empty()) {
    return;
  }
  const auto &clocks = constraints_.clocks;
  const bool partial = !dirty.empty();
  if (!partial) {
    clock_index_.assign(netlist_->pins(), no_index);
    std::vector<std::vector<uint32_t>> domains(clocks.size());
    generated_masters_.clear();
    for (auto p : clock_sources_) {
      if (clocks[pin_clock_[p]].master != no_index) {
        generated_masters_.emplace(p, clocks[pin_clock_[p]].master);
      }
    }
    trace_generated_clock_logic();
    size_t count = 0;
    for (auto p : netlist_->order()) {
      const auto domain = waveform_domain(p);
      if (domain != no_index && (!clock_pin_[p] || clocks[domain].propagated)) {
        clock_index_[p] = count++;
        domains[domain].push_back(p);
      }
    }
    // Sequential clock-to-Q arcs cut the data ordering. Complete each master's
    // clock pins before walking its generated domain, including cascaded
    // dividers.
    std::vector<uint8_t> visited(clocks.size());
    clock_order_.clear();
    clock_order_.reserve(count);
    const auto append = [&](auto &self, uint32_t domain) -> void {
      if (domain >= clocks.size() || visited[domain] == 1) {
        throw std::invalid_argument("invalid generated clock master or cycle");
      }
      if (visited[domain] == 2) {
        return;
      }
      visited[domain] = 1;
      if (clocks[domain].master != no_index) {
        self(self, clocks[domain].master);
      }
      clock_order_.insert(clock_order_.end(), domains[domain].begin(),
                          domains[domain].end());
      visited[domain] = 2;
    };
    for (uint32_t i = 0; i < clocks.size(); ++i) {
      append(append, i);
    }

    clock_position_.resize(count);
    clock_children_.assign(count, {});
    for (size_t i = 0; i < clock_order_.size(); ++i) {
      clock_position_[clock_index_[clock_order_[i]]] = i;
    }
    std::unordered_set<uint32_t> seeded;
    for (auto p : clock_sources_) {
      if (!generated_masters_.contains(p)) {
        seeded.insert(p);
      }
    }
    bool misordered = false;
    for (auto p : clock_order_) {
      if (seeded.contains(p)) {
        continue;
      }
      const auto master = generated_masters_.find(p);
      const auto domain = master != generated_masters_.end()
                              ? master->second
                              : waveform_domain(p);
      const auto link = [&](uint32_t parent) {
        if (parent != no_index && clock_index_[parent] != no_index &&
            waveform_domain(parent) == domain) {
          clock_children_[clock_index_[parent]].push_back(p);
          misordered |= clock_position_[clock_index_[parent]] >=
                        clock_position_[clock_index_[p]];
        }
      };
      const auto net = netlist_->net_of(p);
      if (net != no_index && !netlist_->is_driver(p)) {
        link(netlist_->driver_of(net));
      } else {
        const auto cell = netlist_->cell_of(p);
        for (const auto &arc :
             types_.arcs_into(netlist_->type_of(cell), netlist_->local_of(p))) {
          if (!arc_enabled(cell, arc)) {
            continue;
          }
          const auto from = netlist_->pin(cell, arc.from);
          const auto gate = netlist_->discrete_clock_gates().find(p);
          if ((gate == netlist_->discrete_clock_gates().end() ||
               from == gate->second.clock) &&
              (arc.kind == Arc_kind::combinational ||
               ((master != generated_masters_.end() || !clock_pin_[p]) &&
                arc.kind == Arc_kind::launch))) {
            link(from);
          }
        }
      }
    }
    // A register can feed the enable of its own gated clock. The data levelizer
    // can cut that feedback at a downstream clock buffer. Its clock waveform
    // still depends on the upstream clock edge. Order only clock dependencies
    // in this case, including master-to-generated edges, and use that same
    // order for incremental edits.
    if (misordered) {
      std::vector<unsigned> pending(count);
      for (const auto &children : clock_children_) {
        for (auto child : children) {
          ++pending[clock_index_[child]];
        }
      }
      std::vector<uint32_t> ordered;
      ordered.reserve(count);
      for (auto p : clock_order_) {
        if (!pending[clock_index_[p]]) {
          ordered.push_back(p);
        }
      }
      for (size_t i = 0; i < ordered.size(); ++i) {
        for (auto child : clock_children_[clock_index_[ordered[i]]]) {
          if (--pending[clock_index_[child]] == 0) {
            ordered.push_back(child);
          }
        }
      }
      if (ordered.size() != count) {
        throw std::invalid_argument("cycle in propagated clock paths");
      }
      clock_order_ = std::move(ordered);
      for (size_t i = 0; i < count; ++i) {
        clock_position_[clock_index_[clock_order_[i]]] = i;
      }
    }
  }
  std::vector<uint32_t> subset;
  if (partial) {
    std::unordered_set<uint32_t> visited;
    for (auto p : dirty) {
      if (visited.insert(p).second) {
        subset.push_back(p);
      }
    }
    for (size_t i = 0; i < subset.size(); ++i) {
      for (auto child : clock_children_[clock_index_[subset[i]]]) {
        if (visited.insert(child).second) {
          subset.push_back(child);
        }
      }
    }
    std::ranges::sort(subset, {},
                      [&](auto p) { return clock_position_[clock_index_[p]]; });
    clock_edit_pins_ = subset.size();
  }
  const auto &ordered = partial ? subset : clock_order_;
  for (bool early : {false, true}) {
    auto &edges = early ? clock_early_ : clock_late_;
    const float missing = early ? inf : -inf;
    if (!partial) {
      edges.assign(clock_order_.size() * corners_ * 2, {missing, 0});
    } else {
      for (auto p : subset) {
        const size_t start = size_t(clock_index_[p]) * corners_ * 2;
        for (size_t i = start; i < start + corners_ * 2; ++i) {
          clock_undo_.push_back(edges[i]);
          journal_.push_back(
              {Undo_kind::clock_edge, static_cast<uint8_t>(early), 0, i});
          edges[i] = {missing, 0};
        }
      }
    }
    const auto at = [&](uint32_t pin, size_t k, unsigned t) -> Clock_edge & {
      return edges[(size_t(clock_index_[pin]) * corners_ + k) * 2 + t];
    };
    for (auto source : clock_sources_) {
      if (generated_masters_.contains(source)) {
        continue;
      }
      if (partial &&
          !std::ranges::binary_search(
              subset, clock_position_[clock_index_[source]], {},
              [&](auto p) { return clock_position_[clock_index_[p]]; })) {
        continue;
      }
      const auto cell = netlist_->cell_of(source);
      const bool port = netlist_->type_of(cell) == Cell_types::input_port_type;
      for (size_t k = 0; k < corners_; ++k) {
        for (unsigned t = 0; t < 2; ++t) {
          // A propagated clock starts with its port drive. set_clock_transition
          // describes the ideal network, and an input data delay is not clock
          // latency.
          const auto seed =
              port ? input_seed(cell, k, t, early, true) : Seed{0, 0};
          const auto &clock = clocks[waveform_domain(source)];
          at(source, k,
             t) = {seed.arrival + clock.source_latency[(early ? 0 : 2) + t],
                   seed.slew};
        }
      }
    }
    const auto propagate_to = [&](uint32_t p) {
      const auto it = generated_masters_.find(p);
      const bool generated = it != generated_masters_.end();
      const uint32_t upstream = generated ? it->second : waveform_domain(p);
      const auto on_domain = [&](uint32_t pin) {
        return pin != no_index && waveform_domain(pin) == upstream;
      };
      const auto input = [&](uint32_t pin, size_t k, unsigned t) {
        const auto source =
            clocks[upstream].source_latency[latency_edge(pin, t, early)];
        if (const auto value = scheduled_latency(pin, t, early)) {
          if (constraints_.projected_clocks.contains(pin)) {
            return clock_edge(pin, k, t, early);
          }
          return Clock_edge{*value + source, clocks[upstream].slew_ps};
        }
        return clock_index_[pin] == no_index
                   ? Clock_edge{source, clocks[upstream].slew_ps}
                   : at(pin, k, t);
      };
      const auto parent = [&](uint32_t pin, unsigned t) {
        return clock_index_[pin] == no_index || scheduled_latency(pin, t, early)
                   ? no_index
                   : clock_index_[pin] * 2 + t;
      };
      const auto net = netlist_->net_of(p);
      if (net != no_index && !netlist_->is_driver(p)) {
        const auto driver = netlist_->driver_of(net);
        if (!on_domain(driver)) {
          return;
        }
        for (size_t k = 0; k < corners_; ++k) {
          const auto pi = pi_load(net, k, early ? p : no_index);
          for (unsigned t = 0; t < 2; ++t) {
            const auto in = input(driver, k, t);
            if (in.arrival == missing) {
              continue;
            }
            const auto [delay, slew] =
                wire_time(pi, k, in.slew, wire_delay(p, k, early));
            at(p, k, t) = {in.arrival +
                               delay * constraints_.clock_derates.net[!early],
                           slew, parent(driver, t), !generated && in.inverted};
          }
        }
        return;
      }
      const auto cell = netlist_->cell_of(p), type = netlist_->type_of(cell);
      std::array<std::array<float, 2>, 32> loads;
      for (size_t k = 0; k < corners_; ++k) {
        loads[k] = transition_loads(net, k, early);
      }
      for (const auto &arc : types_.arcs_into(type, netlist_->local_of(p))) {
        if (!arc_enabled(cell, arc)) {
          continue;
        }
        const auto from = netlist_->pin(cell, arc.from);
        const auto gate = netlist_->discrete_clock_gates().find(p);
        if (gate != netlist_->discrete_clock_gates().end() &&
            from != gate->second.clock) {
          continue;
        }
        if (!on_domain(from) || !(arc.kind == Arc_kind::combinational ||
                                  ((generated || !clock_pin_[p]) &&
                                   arc.kind == Arc_kind::launch))) {
          continue;
        }
        for (size_t k = 0; k < corners_; ++k) {
          for (const auto &[in_t, out_t] : combos_of(arc)) {
            if (!transition_enabled(cell, arc, in_t, out_t)) {
              continue;
            }
            const auto in = input(from, k, in_t);
            const auto table = types_.table(arc, k, 0, out_t);
            if (in.arrival == missing || table == no_index) {
              continue;
            }
            const auto time =
                gate_time(table, types_.table(arc, k, 1, out_t), in.slew,
                          loads[k][out_t], pi_load(net, k), k, in.slew);
            const auto arrival =
                in.arrival +
                time.delay * constraints_.clock_derates.cell[!early];
            auto &out = at(p, k, out_t);
            if ((early && arrival < out.arrival) ||
                (!early && arrival > out.arrival)) {
              // Keep the physical master path for insertion and common-path
              // credit. Polarity downstream is relative to the declared
              // waveform.
              const bool flips = arc.kind != Arc_kind::launch && in_t != out_t;
              out = {arrival, time.slew, parent(from, in_t),
                     !generated && (in.inverted != flips)};
            }
          }
        }
      }
    };
    for (auto p : ordered) {
      if (at(p, 0, 0).arrival != missing) {
        continue;
      }
      propagate_to(p);
      if (!generated_masters_.contains(p)) {
        continue;
      }
      // A generated clock with a source latency of its own starts there. The
      // path from its master still gives the slew.
      const auto &clock = clocks[pin_clock_[p]];
      for (size_t i = 0; i < corners_ * 2; ++i) {
        const auto edge = (early ? 0 : 2) + i % 2;
        if (clock.source_given[edge]) {
          auto &out = at(p, i / 2, i % 2);
          out = {clock.source_latency[edge], out.slew};
        }
      }
    }
  }
  refresh_clock_metadata();
  if (!partial) {
    return;
  }
  for (auto p : subset) {
    if (clock_pin_[p] == 1 && !netlist_->is_driver(p)) {
      // The clock input of a gate checks the other inputs of that gate.
      const auto cell = netlist_->cell_of(p);
      const auto &shape = types_.type(netlist_->type_of(cell)).clock_shape;
      if (shape.kind == liberty::Clock_cell_kind::gate) {
        for (const auto input : shape.inputs) {
          const auto pin = netlist_->pin(cell, input);
          if (const auto e = endpoint_of(pin);
              e != no_endpoint && endpoints_[e].gate_clock == p) {
            refresh_requirement(e);
            push_backward(pin);
            touch_endpoint(pin);
          }
        }
      }
    }
    if (clock_pin_[p] != 2 || cut_[p]) {
      continue;
    }
    const auto rising_group = launch_group(p, edge_clock(p, 0));
    for (size_t k = 0; k < corners_; ++k) {
      store(arrival_, index(p, rising_group * corners_ + k, 0),
            clock_edge(p, k, 0, false).arrival);
      if (pin_clock_[p] < constraints_.falling_clocks.size()) {
        const auto group = launch_group(p, edge_clock(p, 1));
        store(arrival_, index(p, group * corners_ + k, 1),
              clock_edge(p, k, 1, false).arrival);
      }
    }
    for (size_t slot = 0; slot < slots_; ++slot) {
      for (unsigned t = 0; t < 2; ++t) {
        store(slew_, index(p, slot, t),
              clock_edge(p, slot % corners_, t, false).slew);
      }
    }
    const auto cell = netlist_->cell_of(p);
    for (const auto &arc : types_.arcs(netlist_->type_of(cell))) {
      if (!arc_enabled(cell, arc)) {
        continue;
      }
      if (arc.from != netlist_->local_of(p)) {
        continue;
      }
      const auto dest = netlist_->pin(cell, arc.to);
      if (arc.kind == Arc_kind::launch) {
        push_forward(dest);
      }
      if (arc.kind != Arc_kind::setup) {
        continue;
      }
      const auto e = endpoint_of(dest);
      if (e == no_endpoint) {
        continue;
      }
      refresh_requirement(e);
      push_backward(dest);
      touch_endpoint(dest);
    }
  }
}
void Engine::refresh_clock_metadata() {
  clock_credit_cache_.assign(corners_, {});
  clock_has_children_.assign(clock_order_.size() * 2, 0);
  for (size_t i = 0; i < clock_children_.size(); ++i) {
    if (!clock_children_[i].empty()) {
      clock_has_children_[i * 2] = clock_has_children_[i * 2 + 1] = 1;
    }
  }
  report_.unsupported_clock_phase = unsupported_ideal_phase_;
  for (auto p : clock_order_) {
    if (!netlist_->pin_type(p).clock) {
      continue;
    }
    for (size_t k = 0; k < corners_; ++k) {
      const auto edge = (size_t(clock_index_[p]) * corners_ + k) * 2;
      // With phase tables an inverted pin launches and captures in the opposite
      // edge domain.
      report_.unsupported_clock_phase |=
          pin_clock_[p] >= constraints_.falling_clocks.size() &&
          (clock_early_[edge].inverted || clock_late_[edge].inverted);
    }
  }
  std::erase(report_.unsupported, inverted_note);
  if (report_.unsupported_clock_phase) {
    report_.unsupported.emplace_back(inverted_note);
  }
  clock_spread_ = !std::equal(
      clock_early_.begin(), clock_early_.end(), clock_late_.begin(),
      [](const auto &a, const auto &b) { return a.arrival == b.arrival; });
}
// Credit only the identical prefix of the selected early and late clock paths,
// including polarity. With Timing_model::opposite_credit the polarity may
// differ, as from a latch to the gate behind it: each direction has its own
// spread at a pin, and the smaller one is common to both.
float Engine::common_clock_credit(uint32_t early_pin, uint32_t late_pin,
                                  size_t corner, unsigned early_edge,
                                  unsigned late_edge) const {
  if (early_pin == no_index || late_pin == no_index || clock_index_.empty() ||
      clock_index_[early_pin] == no_index ||
      clock_index_[late_pin] == no_index ||
      pin_clock_[early_pin] != pin_clock_[late_pin]) {
    return 0;
  }
  if (scheduled_latency(early_pin, early_edge, true) ||
      scheduled_latency(late_pin, late_edge, false)) {
    return 0;
  }
  const auto index = [&](uint32_t state) {
    return (static_cast<size_t>(state / 2) * corners_ + corner) * 2 + state % 2;
  };
  uint32_t a = clock_index_[early_pin] * 2 + early_edge,
           b = clock_index_[late_pin] * 2 + late_edge;
  const auto common = [opposite = types_.model().opposite_credit](uint32_t x,
                                                                  uint32_t y) {
    return x == y || (opposite && x / 2 == y / 2);
  };
  if (!common(a, b)) {
    if (!clock_has_children_[a]) {
      a = clock_early_[index(a)].parent;
    }
    if (!clock_has_children_[b]) {
      b = clock_late_[index(b)].parent;
    }
  }
  if (a == no_index || b == no_index) {
    return 0;
  }
  const uint64_t key = (static_cast<uint64_t>(a) << 32) | b;
  auto &cache = clock_credit_cache_[corner];
  if (const auto it = cache.find(key); it != cache.end()) {
    return it->second;
  }
  const auto path = [&](uint32_t state, const std::vector<Clock_edge> &edges) {
    std::vector<uint32_t> states;
    for (; state != no_index; state = edges[index(state)].parent) {
      states.push_back(state);
    }
    return states;
  };
  auto early = path(a, clock_early_), late = path(b, clock_late_);
  const auto spread = [&](uint32_t state) {
    return clock_late_[index(state)].arrival -
           clock_early_[index(state)].arrival;
  };
  float credit = 0;
  while (!early.empty() && !late.empty() && common(early.back(), late.back())) {
    credit = std::min(spread(early.back()), spread(late.back()));
    early.pop_back();
    late.pop_back();
  }
  const float result = std::max(0.f, credit);
  cache.emplace(key, result);
  return result;
}

// Removing common-clock pessimism can make a different data launch critical.
// Walk backwards in order of slack lost relative to the raw worst arrival.
// Every step costs at least zero, so the first visit to a pin/transition
// dominates all later visits. Stop when no remaining path can win.
float Engine::setup_clock_credit(uint32_t pin, size_t slot, unsigned transition,
                                 uint32_t capture, unsigned capture_edge,
                                 std::vector<Path_point> *path) const {
  if (clock_index_[capture] == no_index) {
    return 0;
  }
  const size_t corner = slot % corners_;
  struct Step {
    float deficit;
    uint32_t pin, transition;
    size_t next;
  };
  const auto later = [](const Step &a, const Step &b) {
    return std::tie(a.deficit, a.pin, a.transition) >
           std::tie(b.deficit, b.pin, b.transition);
  };
  std::priority_queue<Step, absl::InlinedVector<Step, 8>, decltype(later)> todo;
  // A raw worst path has zero deficit all the way to its launch. Its
  // credit often rules out most of the side paths. Until we have that
  // bound, collect positive deficits without maintaining a heap of them.
  // A report keeps the original predecessor order for tied paths.
  absl::InlinedVector<Step, 16> alternatives;
  // A net and a binding timing arc add no deficit. Their predecessors
  // still have the minimum key, so keep walking them without a heap
  // round trip. Path reports use the heap for the same tie break as before.
  absl::InlinedVector<Step, 4> ready;
  bool following_worst = !path;
  // Reports do not change which pins a later edit has to visit. During
  // sizing, reuse the membership array instead of allocating a hash table
  // on every endpoint refresh. Newly appended pins stay conservative.
  absl::flat_hash_set<size_t> trace_visited;
  if (!path) {
    if (setup_credit_seen_.size() < netlist_->pins()) {
      setup_credit_seen_.resize(netlist_->pins(), 1);
    }
    setup_credit_epoch_ += 4;
    if (!setup_credit_epoch_) {
      for (auto& seen : setup_credit_seen_) {
        seen = seen != 0;
      }
      setup_credit_epoch_ = 4;
    }
  }
  std::vector<Step> trace;
  constexpr auto end = std::numeric_limits<size_t>::max();
  todo.push({0, pin, transition, end});
  float best = inf;
  size_t winner = end;
  while (best > 0) {
    if (ready.empty() && todo.empty() && following_worst) {
      following_worst = false;
      for (const auto &alternative : alternatives) {
        if (alternative.deficit < best) {
          todo.push(alternative);
        }
      }
    }
    Step step;
    if (!ready.empty()) {
      step = ready.back();
      ready.pop_back();
    } else if (!todo.empty()) {
      step = todo.top();
      todo.pop();
    } else {
      break;
    }
    if (step.deficit >= best) {
      break;
    }
    const auto p = step.pin, t = step.transition;
    const auto at = index(p, slot, t);
    if (path) {
      if (!trace_visited.insert(at).second) {
        continue;
      }
    } else {
      auto& seen = setup_credit_seen_[p];
      if (seen < setup_credit_epoch_) {
        seen = setup_credit_epoch_;
      }
      const auto bit = 1u << t;
      if (seen & bit) {
        continue;
      }
      seen |= bit;
      // A single changed pin can force a search over many possible launch
      // paths. Include that work in the same budget as forward propagation.
      if (journal_on_) {
        ++edit_work_;
      }
    }
    const size_t next = path ? trace.size() : end;
    if (path) {
      trace.push_back(step);
    }
    const auto cell = netlist_->cell_of(p), type = netlist_->type_of(cell);
    if (clock_pin_[p] == 2 || type == Cell_types::input_port_type ||
        (types_.type(type).characterized_latch && netlist_->is_driver(p))) {
      const float credit =
          clock_pin_[p] == 2
              ? common_clock_credit(capture, p, corner, capture_edge, t)
              : 0;
      if (step.deficit + credit < best) {
        best = step.deficit + credit;
        winner = next;
      }
      continue;
    }
    const auto net = netlist_->net_of(p);
    if (net != no_index && !netlist_->is_driver(p)) {
      // The net has just one upstream pin, so it cannot change path order.
      const Step driver{step.deficit, netlist_->driver_of(net), t, next};
      if (path) {
        todo.push(driver);
      } else {
        ready.push_back(driver);
      }
      continue;
    }
    const auto *base = types_.arcs(type).data();
    for (const auto &arc : types_.arcs_into(type, netlist_->local_of(p))) {
      if (!arc_enabled(cell, arc)) {
        continue;
      }
      if (!timed_arc(arc) || types_.table(arc, corner, 0, t) == no_index) {
        continue;
      }
      const auto from = netlist_->pin(cell, arc.from);
      if (cut_[from]) {
        continue;
      }
      const auto combos = combos_of(arc);
      const auto offset =
          cell_base_[cell] +
          arc_offset_[types_.type(type).first_arc + (&arc - base)] * slots_ +
          slot * combos.size();
      for (size_t m = 0; m < combos.size(); ++m) {
        if (static_cast<unsigned>(combos[m].out) != t ||
            !transition_enabled(cell, arc, combos[m].in, combos[m].out)) {
          continue;
        }
        const auto in = static_cast<unsigned>(combos[m].in);
        const float candidate =
            arrival_[index(from, slot, in)] + arc_delay_[offset + m];
        if (candidate == -inf) {
          continue;
        }
        const float deficit =
            step.deficit + std::max(0.f, arrival_[at] - candidate);
        if (deficit < best) {
          const Step upstream{deficit, from, in, next};
          if (!path && deficit == step.deficit) {
            ready.push_back(upstream);
          } else if (following_worst) {
            alternatives.push_back(upstream);
          } else {
            todo.push(upstream);
          }
        }
      }
    }
  }
  if (path && winner != end) {
    const auto launch_deficit = trace[winner].deficit;
    for (size_t i = winner; i != end; i = trace[i].next) {
      const auto &point = trace[i];
      path->push_back({point.pin, point.transition,
                       arrival_[index(point.pin, slot, point.transition)] -
                           (launch_deficit - point.deficit)});
    }
  }
  return best == inf ? 0 : best;
}

std::optional<float> Engine::scheduled_latency(uint32_t pin, unsigned t,
                                               bool early) const {
  if (!constraints_.sink_latencies.empty()) {
    const auto entry = constraints_.sink_latencies.find(pin);
    if (entry != constraints_.sink_latencies.end()) {
      const auto value = entry->second[(early ? 0 : 2) + t];
      if (std::isfinite(value)) {
        return value;
      }
    }
  }
  return {};
}

Engine::Clock_edge Engine::clock_edge(uint32_t pin, size_t k, unsigned t,
                                      bool early) const {
  if (pin >= pin_clock_.size() || k >= corners_ || t >= 2) {
    throw std::out_of_range("clock edge index out of range");
  }
  if (const auto value = scheduled_latency(pin, t, early)) {
    if (const auto it = constraints_.projected_clocks.find(pin);
        it != constraints_.projected_clocks.end()) {
      const auto &edge = it->second.at(k);
      const auto index = (early ? 0 : 2) + t;
      return {edge.arrival[index], edge.slew[index]};
    }
    const auto &clock = constraints_.clocks[pin_clock_[pin]];
    return {*value + clock.source_latency[latency_edge(pin, t, early)],
            clock.slew_ps};
  }
  if (pin >= clock_index_.size() || clock_index_[pin] == no_index) {
    const auto &clock = constraints_.clocks[pin_clock_[pin]];
    const auto edge = latency_edge(pin, t, early);
    return {clock.source_latency[edge] + clock.network_latency[edge],
            clock.slew_ps};
  }
  const auto edge =
      (early ? clock_early_
             : clock_late_)[(size_t(clock_index_[pin]) * corners_ + k) * 2 + t];
  if (!std::isfinite(edge.arrival)) {
    const auto end = last_clocked_pin(pin);
    throw Uncharacterized_clock(
        pin, end,
        std::format("uncharacterized propagated clock path at cell {} pin {}: "
                    "it ends at cell {} pin {}",
                    netlist_->cell_of(pin), netlist_->pin_type(pin).name,
                    netlist_->cell_of(end), netlist_->pin_type(end).name));
  }
  return edge;
}

// Up the clock path of a pin without an arrival: the first pin that has one.
uint32_t Engine::last_clocked_pin(uint32_t pin) const {
  const auto timed = [&](uint32_t p) {
    return clock_index_[p] != no_index &&
           std::isfinite(
               clock_late_[size_t(clock_index_[p]) * corners_ * 2].arrival);
  };
  std::unordered_set<uint32_t> seen;
  while (!timed(pin) && seen.insert(pin).second) {
    auto up = no_index;
    if (const auto net = netlist_->net_of(pin);
        net != no_index && !netlist_->is_driver(pin)) {
      up = netlist_->driver_of(net);
    } else {
      const auto cell = netlist_->cell_of(pin);
      for (const auto &arc :
           types_.arcs_into(netlist_->type_of(cell), netlist_->local_of(pin))) {
        if (const auto from = netlist_->pin(cell, arc.from);
            clock_index_[from] != no_index) {
          up = from;
          break;
        }
      }
    }
    if (up == no_index || clock_index_[up] == no_index) {
      break;
    }
    pin = up;
  }
  return pin;
}

void Engine::compute_loads() {
  load_.assign(netlist_->nets() * corners_, 0.f);
  early_load_.assign(netlist_->nets(), 0.f);
  behind_.assign(wire_.sink_res_kohm.empty() ? 0 : load_.size(), 0.f);
  virt_levels_.clear();
  virt_delay_.clear();
  for (uint32_t net = 0; net < netlist_->nets(); ++net) {
    compute_net_load(net);
  }
  resist_solved_wires();
  plan_virtual_trees();
  if (!virt_levels_.empty()) {
    for (uint32_t net = 0; net < netlist_->nets(); ++net) {
      if (virtual_net(net)) {
        compute_net_load(net);
      }
    }
  }
}

// The delay of a solved wire as a resistance (Wire_model::from_delay). It stays
// what it is until a load changes. The way to a single reader gets the
// resistance it has. On a net with more readers it is the mean over what the
// way charges.
void Engine::resist_solved_wires() {
  for (uint32_t pin = 0; pin < wire_.sink_res_kohm.size(); ++pin) {
    auto &resistance = wire_.sink_res_kohm[pin];
    if (resistance != Wire_model::from_delay) {
      continue;
    }
    resistance = 0;
    const auto net = netlist_->net_of(pin);
    for (size_t k = 0; net != no_index && k < corners_; ++k) {
      const auto own =
          static_cast<float>(1 - wire_.sharing.pins) * sink_cap(pin, k);
      const float behind =
          behind_[static_cast<size_t>(net) * corners_ + k] + own;
      auto &delay =
          wire_.sink_delay_ps[static_cast<size_t>(pin) * corners_ + k];
      if (k == 0 && behind > 0) {
        resistance = delay / behind;
      }
      delay -= resistance * behind;
    }
  }
}

namespace {
// Both tree passes read a fixed timing snapshot and write only the plan
// of the current net. Keep mutable scratch per worker and sum in net order.
template <class MakeWorker>
void visit_tree_nets(size_t nets, unsigned threads, MakeWorker make_worker) {
  constexpr size_t grain = 256, small_design = 20000;
  const auto blocks = (nets + grain - 1) / grain;
  const auto workers = nets < small_design ? 1 : std::min<size_t>(threads, blocks);
  livehd::parallel_for_each(blocks, workers, [&] {
    return [&, visit = make_worker()](size_t block) mutable {
      const auto from = block * grain;
      for (auto net = static_cast<uint32_t>(from);
           net < std::min(nets, from + grain); ++net) {
        visit(net);
      }
    };
  });
}
}  // namespace

// Virtual buffer trees: decide, from the direct loads just computed, which
// virtual roots the placement's expansion will rebuild -- over the fanout and
// over the driver's Liberty limits (capacitance, or the output slew at that
// load, degraded through the longest sink wire, against the max transition) --
// and plan the balanced tree each one is timed as until then. Branching b =
// ceil(N^(1/L)) <= fanout over L = ceil(log_fanout N) buffer levels; the net's
// wire capacitance is split evenly over the L + 1 driving stages and then over
// the drivers of each stage. A leaf buffer sees b sink pins plus its share of
// the wire, an inner one b buffer inputs plus a larger share, and the root the
// buffers of the first stage: b at most, one while a chain of repeaters leads
// to the loads. The estimate never assumes a wire shorter than the direct
// net's.
void Engine::plan_virtual_trees() {
  virtual_count_ = 0;
  virtual_area_ = 0;
  virt_kept_ = wire_.virtual_local;
  virt_kept_count_ = 0;
  virt_ordered_ = false;
  if (wire_.net_virtual.empty() && wire_.routed_trees.empty()) {
    return;
  }
  virt_choice_ = wire_.virtual_choice;
  virt_choice_.resize(netlist_->nets());
  if (!wire_.virtual_direct.empty()) {
    virt_kept_.resize(netlist_->pins(), 0);
    for (size_t pin = 0;
         pin < std::min(virt_kept_.size(), wire_.virtual_direct.size());
         ++pin) {
      virt_kept_[pin] |= wire_.virtual_direct[pin];
    }
  }
  const size_t C = corners_, stride = virtual_slots;
  const auto nets =
      std::min<size_t>(netlist_->nets(), wire_.net_virtual.size());
  virt_levels_.assign(netlist_->nets(), 0);
  virt_buffer_.assign(netlist_->nets(), no_index);
  virt_isolated_.assign(netlist_->nets(), 0);
  virt_packed_.assign(netlist_->nets(), 0);
  virt_cells_.assign(netlist_->nets(), 0);
  virt_branch_.assign(netlist_->nets(), 0);
  virt_delay_.assign(arrival_.size(), std::numeric_limits<float>::quiet_NaN());
  virt_stage_.assign(netlist_->nets() * C * stride, {});
  direct_behind_.assign(netlist_->nets() * C, 0.f);
  if (!wire_.routed_trees.empty()) {
    // The planner chose the exact trees. All other nets drive their loads
    // directly. In particular a tree the planner removed must stay removed.
    for (const auto& tree : wire_.routed_trees) {
      const auto driver = netlist_->driver_of(tree.net);
      if (driver == no_index || clock_pin_[driver]) {
        continue;
      }
      virt_levels_[tree.net] = 1;
      virt_cells_[tree.net] = tree.count;
      virt_buffer_[tree.net] = wire_.routed_branches[tree.first].type;
      for (size_t k = 0; k < C; ++k) {
        virt_stage_[(tree.net * C + k) * stride].load = tree.root_ff;
      }
      virtual_count_ += tree.count;
      for (uint32_t i = 0; i < tree.count; ++i) {
        virtual_area_ += types_.type(wire_.routed_branches[tree.first + i].type).area;
      }
    }
    return;
  }
  visit_tree_nets(nets, options_.threads, [&] {
    return [&](uint32_t net) {
      if (wire_.net_virtual[net].buffer_type != no_index) {
        keep_direct(net);
        plan_virtual_tree(net, keeps_tree(net), virt_choice_[net].spare_ps);
      }
    };
  });
  total_virtual_trees();
  count_kept_sinks();
}

// Whether the net has a tree for what was decided about it, although the loads
// behind it would fit on the driver: a stage that is there for time alone, or
// urgent loads on the driver of a net with more than the cap.
bool Engine::keeps_tree(uint32_t net) const {
  const auto &vt = wire_.net_virtual[net];
  if (vt.buffer_type == no_index) {
    return false;
  }
  if (virt_choice_[net].root == Tree_root::added) {
    return true;
  }
  if (!vt.allow_repeaters || virt_kept_.empty()) {
    return false;
  }
  size_t sinks = 0;
  bool kept = false;
  for (const auto sink : netlist_->sinks_of(net)) {
    sinks += !netlist_->untimed(sink);
    kept = kept || (sink < virt_kept_.size() && virt_kept_[sink] != 0);
  }
  return kept && sinks > std::max<uint32_t>(2, vt.fanout);
}

void Engine::count_kept_sinks() {
  virt_kept_count_ = 0; // besides the local loads of a crossing
  for (size_t pin = 0; pin < virt_kept_.size(); ++pin) {
    virt_kept_count_ += virt_kept_[pin] && !(pin < wire_.virtual_local.size() &&
                                             wire_.virtual_local[pin]);
  }
}

void Engine::total_virtual_trees() {
  virtual_count_ = 0;
  virtual_area_ = 0;
  for (size_t net = 0; net < virt_cells_.size(); ++net) {
    if (const auto count = virt_cells_[net]) {
      virtual_count_ += count;
      virtual_area_ +=
          static_cast<double>(count) * types_.type(virt_buffer_[net]).area;
    }
  }
}

// One net of plan_virtual_trees. A replan keeps the decision that the net is a
// tree and plans it again around the sinks now kept on its root.
Engine::Virtual_plan Engine::plan_virtual_tree(uint32_t net, bool replan,
                                               float spare_ps) {
  const size_t C = corners_, stride = virtual_slots;
  const auto &vt = wire_.net_virtual[net];
  if (vt.buffer_type == no_index || vt.buffer_type >= types_.types()) {
    return {};
  }
  const auto driver = netlist_->driver_of(net);
  if (driver == no_index || clock_pin_[driver] != 0) {
    return {};
  }
  const auto dcell = netlist_->cell_of(driver);
  const auto dtype = netlist_->type_of(dcell);
  const bool port_driver = dtype == Cell_types::input_port_type;
  if (dtype == Cell_types::output_port_type ||
      (port_driver && !vt.allow_repeaters)) {
    return {};
  }
  const auto dlocal = netlist_->local_of(driver);
  // The buffer's input pin and its one delay arc.
  const Arc *barc = nullptr;
  for (const auto &arc : types_.arcs(vt.buffer_type)) {
    if (arc.kind == Arc_kind::combinational) {
      barc = &arc;
      break;
    }
  }
  if (!barc) {
    return {};
  }
  // The sinks the tree reaches, and those kept on the root
  // (order_virtual_trees).
  size_t sinks = 0, kept = 0;
  float sink_cap[32]{}, kept_cap[32]{}, largest[32]{};
  float far_wire = 0;
  uint32_t far_sink = no_index;
  for (const auto sink : netlist_->sinks_of(net)) {
    if (netlist_->untimed(sink)) {
      continue;
    }
    const bool keep = sink < virt_kept_.size() && virt_kept_[sink] != 0;
    ++(keep ? kept : sinks);
    const auto type = netlist_->type_of(netlist_->cell_of(sink));
    for (size_t k = 0; k < C; ++k) {
      const float cap =
          type == Cell_types::output_port_type
              ? port_load_[netlist_->cell_of(sink)]
              : std::max(types_.pin_cap(type, netlist_->local_of(sink), k, 0),
                         types_.pin_cap(type, netlist_->local_of(sink), k, 1));
      (keep ? kept_cap : sink_cap)[k] += cap;
      if (!keep) {
        largest[k] = std::max(largest[k], cap);
      }
    }
    if (const auto delay = wire_delay(sink, 0); delay > far_wire) {
      far_wire = delay;
      far_sink = sink;
    }
  }
  const bool synth = !wire_.virtual_fanout.empty();
  const bool shields = wire_.virtual_order == Tree_order::shield;
  const auto next_to_kept = kept || virt_choice_[net].root == Tree_root::added
                                ? virt_choice_[net].root
                                : Tree_root::open;
  const bool one_stage =
      next_to_kept == Tree_root::stage || next_to_kept == Tree_root::added;
  const auto limit = [&](uint32_t type) {
    return type < wire_.virtual_fanout.size() && wire_.virtual_fanout[type]
               ? wire_.virtual_fanout[type]
               : no_index;
  };
  auto fanout = std::max<uint32_t>(2, vt.fanout);
  if (synth && constraints_.max_fanout >= 2 &&
      constraints_.max_fanout < fanout) {
    fanout = static_cast<uint32_t>(constraints_.max_fanout);
  }
  const auto width = std::min<uint32_t>(virt_choice_[net].width, fanout);
  if (width) {
    fanout = width;
  }
  if (sinks == 0 || (!replan && !vt.allow_repeaters && sinks <= fanout)) {
    return {};
  }
  // Over the driver's limits as a direct net?
  // The global planner also splits high-fanout primary inputs and strong
  // drivers that meet their Liberty limits. Use the same discrete fanout
  // threshold for them.
  const bool boundary = vt.boundary != 0;
  bool over = boundary || replan || sinks + kept > limit(dtype) ||
              (vt.allow_repeaters && sinks > fanout);
  for (size_t k = 0; !port_driver && k < C && !over; ++k) {
    const float load = load_[net * C + k];
    const float cap_lim = types_.max_capacitance(dtype, dlocal, k);
    const float tran_lim = types_.max_transition(dtype, dlocal, k);
    if (cap_lim != inf && cap_lim > 0 && load > cap_lim) {
      over = true;
      break;
    }
    if (tran_lim == inf || tran_lim <= 0) {
      continue;
    }
    for (const auto &arc : types_.arcs_into(dtype, dlocal)) {
      if (!arc_enabled(dcell, arc)) {
        continue;
      }
      if (!timed_arc(arc)) {
        continue;
      }
      for (unsigned t = 0; t < 2 && !over; ++t) {
        const auto slew_table = types_.table(arc, k, 1, t);
        if (slew_table == no_index) {
          continue;
        }
        const float out = std::max(
            0.f, types_.lookup(slew_table, Query{10.f, load, 0.f, 0.f}));
        const float far = (*ramp_[k])(out, far_wire).second;
        over = out > tran_lim || far > tran_lim;
      }
      break; // the first timed arc stands for the drive
    }
  }
  // Compare the direct Elmore delay of the longest branch of the extracted
  // Steiner RC tree to the cost of driving repeated segments. For m equal
  // segments the wire delay scales as 1/m and each added stage costs one
  // characterized loaded buffer delay.
  size_t repeaters = 0;
  if (vt.allow_repeaters && far_wire > 0) {
    const auto table = types_.table(*barc, 0, 0, 0);
    if (table != no_index) {
      const float cin =
          std::max(types_.pin_cap(vt.buffer_type, barc->from, 0, 0),
                   types_.pin_cap(vt.buffer_type, barc->from, 0, 1));
      const float stage =
          types_.lookup(table, Query{0.f, cin + sink_cap[0] / sinks, 0.f, 0.f});
      if (stage > 0) {
        const auto delay = [&](size_t m) {
          return far_wire / m + (m - 1) * stage;
        };
        const auto m =
            std::clamp<size_t>(static_cast<size_t>(std::sqrt(far_wire / stage)),
                               1, max_virtual_levels);
        repeaters = delay(m + 1) < delay(m) ? m : m - 1;
      }
    }
  }
  if (!over && !repeaters) {
    return {};
  }
  if (synth && shields) {
    // Without places another stage does not bring the loads closer. One takes
    // them off the driver, and the cap asks for more.
    repeaters = std::min<size_t>(repeaters, 1);
  }
  // A color crossing has one entry even below the cap. Branch below
  // that buffer, never at the source, and charge its input only once.
  // A shared module can carry both a driver shield and receiver entries. Every
  // path through both definitions pays two stages even when this occurrence has
  // little fanout.
  const auto minimum =
      vt.boundary > 1 ? std::max<size_t>(2, repeaters) : repeaters;
  // Under the cap realization places just one cell on a weak output. Its driver
  // sees one input and the cell drives the full load, even for a single port.
  const bool single = (synth || shields) && !boundary && sinks <= fanout &&
                      (one_stage || (!repeaters && !kept));
  auto tree = Virtual_tree::plan(static_cast<double>(sinks), fanout,
                                 vt.allow_repeaters && !boundary && !single,
                                 minimum, max_virtual_levels);
  if (width && !single) {
    tree.branch = std::min<double>(width, sinks);
  }
  using Entry = Wire_model::Virtual_tree::Entry;
  const bool pair_entry = synth && vt.entry != Entry::plain &&
                          vt.boundary == 1 && tree.levels == 2 && !kept &&
                          sinks > fanout && sinks <= size_t(fanout) * fanout;
  // Keep equal-sized groups for replicated decoded mux lanes. For 32
  // readers this gives four groups of eight instead of six uneven groups.
  if (pair_entry && vt.entry == Entry::mux_bank && std::has_single_bit(sinks)) {
    const auto group = std::bit_ceil(static_cast<size_t>(tree.branch));
    if (group <= fanout) {
      tree.branch = group;
    }
  }
  // Local readers of a color crossing share the source with one entry.
  // They consume no slots on the entry itself, where packing starts.
  const bool can_pack = synth && sinks > fanout && vt.boundary <= 1 &&
                        repeaters <= vt.boundary &&
                        (shields || !kept || boundary) &&
                        wire_.virtual_order != Tree_order::slots;
  const auto packed_count = Virtual_tree::packed_buffers(sinks, fanout);
  const auto balanced_count = tree.buffers();
  const auto levels = tree.levels;
  // The metal of the net of a stage to `loads` of the loads, one of `parts`
  // such nets over the area of the net. The length of a net without places goes
  // with its loads. Between places it is Wire_sharing::ways() times the way to
  // a load, and the stages divide that way among them. A load on the driver has
  // all of it.
  const bool alone = synth && vt.region.endpoint_um2 >
                                  0; // each stage is a net by itself, as long
                                     // as any other one with its loads
  std::vector<Wire_part> parts_of;
  const auto part_of = [&](double loads) {
    const auto readers =
        std::max<size_t>(1, static_cast<size_t>(std::lround(loads)));
    const auto at = std::ranges::find(parts_of, readers, &Wire_part::readers);
    return at != parts_of.end()
               ? *at
               : parts_of.emplace_back(wire_part(net, readers));
  };
  const auto stage_metal = [&](double wire_cap, double loads, double parts,
                               bool whole_way) {
    const auto all = static_cast<double>(sinks + kept);
    if (alone) {
      return wire_cap * part_of(loads).metal;
    }
    if (synth) {
      return wire_cap * std::min(1., loads / all);
    }
    const auto ways = [&](double n) {
      return wire_.sharing.ways(
          static_cast<size_t>(std::lround(std::max(1., n))));
    };
    return wire_cap *
           std::min(1.,
                    (ways(loads) - 1 +
                     (whole_way ? 1. : 1. / static_cast<double>(levels + 1))) /
                        (ways(all) * std::sqrt(parts)));
  };
  const auto stage_net = [&](double pins_ff, double metal_ff, double loads) {
    auto stage = virtual_stage(pins_ff, metal_ff, loads);
    if (alone) {
      stage.way = static_cast<float>(part_of(loads).way);
    }
    return stage;
  };
  // The driver in front of a stage at its own place.
  const auto shielded_root = [&](size_t k, float cin) {
    const float wire_cap =
        wire_.net_cap_ff.empty() ? 0.f : wire_.net_cap_ff[net * C + k];
    if (alone) {
      return stage_net(cin + kept_cap[k],
                       stage_metal(wire_cap, 1. + kept, 1, true), 1. + kept);
    }
    return kept ? virtual_stage(
                      cin + kept_cap[k],
                      stage_metal(wire_cap, static_cast<double>(kept), 1, true),
                      1. + kept)
                : Virtual_stage{cin, 0};
  };
  const auto stage_of = [&](size_t k, float cin, size_t j, bool packed,
                            bool shielded) {
    const float wire_cap =
        wire_.net_cap_ff.empty() ? 0.f : wire_.net_cap_ff[net * C + k];
    const auto metal = [&](double loads, double parts, double even,
                           bool whole_way = false) {
      return shields ? stage_metal(wire_cap, loads, parts, whole_way) : even;
    };
    if ((boundary || single) && j == 0) {
      return stage_net(cin + kept_cap[k],
                       metal(1. + kept, 1, wire_cap / (levels + 1), kept != 0),
                       1. + kept);
    }
    if (packed) {
      // Mixed levels can have both pins and children. Bound the heaviest
      // branch, including a partially filled last cell, before assigning slack
      // order.
      const auto children =
          j == levels ? 0U : std::min<size_t>(fanout, packed_count);
      const auto pins = j == levels && packed_count == 1 ? sinks - fanout + 1
                                                         : fanout - children;
      float load = children * cin + std::min(sink_cap[k], pins * largest[k]);
      if (j > size_t(boundary) && j < levels) {
        load = std::max(load, fanout * largest[k]);
      }
      return stage_net(
          load,
          metal(children + pins, tree.drivers(j), wire_cap / (levels + 1)),
          children + pins);
    }
    if (pair_entry && j == 1) {
      return stage_net((balanced_count - 1) * cin,
                       metal(balanced_count - 1, 1, wire_cap / (levels + 1)),
                       balanced_count - 1);
    }
    const bool with_kept = j == 0 && kept && !shielded;
    const double even = tree.metal(j, wire_cap),
                 loads = tree.loads(j) + (with_kept ? kept : 0);
    return stage_net(tree.load(j, cin, sink_cap[k], wire_cap) - even +
                         (with_kept ? kept_cap[k] : 0.),
                     metal(loads, tree.drivers(j), even, with_kept), loads);
  };
  const auto input_cap = [&](uint32_t type, const Arc &arc, size_t k) {
    return std::max(types_.pin_cap(type, arc.from, k, 0),
                    types_.pin_cap(type, arc.from, k, 1));
  };
  // The realization picks the strength of each stage and shields a weak
  // source behind one buffer at the root. Time the tree the same way: of the
  // strengths it may use, with and without that stage, the one whose
  // characterized delays (the source into its load, then every buffer level)
  // add up to the least.
  auto btype = vt.buffer_type;
  bool isolated = false, packed = false;
  // What the chosen tree costs by the same sum: the source into its load, and
  // from the source's input to a sink behind every level.
  Virtual_plan plan{true, false, 0.f, 0.f, static_cast<uint32_t>(tree.branch)};
  {
    const bool select = vt.allow_repeaters && !wire_.virtual_strengths.empty();
    const Arc *darc = port_driver ? nullptr : drive_arc(driver);
    // The wire of a stage to the reader that is farthest away.
    const float far_way = far_sink == no_index
                              ? 0.f
                              : way_resistance(net, far_sink, 0),
                far_res = far_way / (levels + 1);
    const auto along = [&](const Virtual_stage &stage, float &path,
                           float &slew) {
      const auto [delay, out] =
          (*ramp_[0])(slew, alone ? far_way * stage.way * stage.behind
                                  : std::min(far_wire / (levels + 1),
                                             far_res * stage.behind));
      path += delay;
      slew = out;
    };
    struct Choice {
      const Arc *arc = nullptr;
      uint32_t type = no_index;
      bool shield = false, packed = false;
      float source = 0, delay = inf;
      double area = 0;
      size_t cells = 0;
    };
    Choice fastest, smallest, fewest, fallback, balanced_pair;
    const auto legal = [&](uint32_t cell, uint32_t pin, float load, float slew,
                           size_t count) {
      const auto cap = types_.max_capacitance(cell, pin, 0);
      const auto tran = types_.max_transition(cell, pin, 0);
      return (cap <= 0 || load <= cap) && (tran <= 0 || slew <= tran) &&
             count <= limit(cell);
    };
    const auto consider = [&](uint32_t type, bool pair = false) {
      if (type >= types_.types()) {
        return;
      }
      const Arc *arc = nullptr;
      for (const auto &a : types_.arcs(type)) {
        if (a.kind == Arc_kind::combinational) {
          arc = &a;
          break;
        }
      }
      if (!arc || types_.table(*arc, 0, 0, 0) == no_index ||
          (pair && (arc->sense != Sense::negative ||
                    types_.table(*arc, 0, 0, 1) == no_index))) {
        return;
      }
      const float cin = input_cap(type, *arc, 0);
      // An inverted root cannot drive a sink directly. Every path through
      // this entry must leave through exactly one more inverter.
      for (unsigned dense = 0; dense <= unsigned(can_pack && !pair); ++dense) {
        const size_t branches =
            dense ? fanout : static_cast<size_t>(tree.branch);
        for (unsigned shield = 0; shield < 2; ++shield) {
          if (shield &&
              (boundary || single || !select || !darc ||
               (kept && (!shields || next_to_kept == Tree_root::branches)) ||
               levels >= max_virtual_levels)) {
            break;
          }
          if (!shield && shields && kept && !boundary && !single &&
              (one_stage || dense)) {
            continue; // the driver of a packed tree has no slot for them
          }
          // A weak decoder may drive a fast falling edge and a slow rising
          // edge. Time both *paths*, so mutually exclusive worst edges on
          // the two stages do not accumulate on the same path.
          float source = 0, delay = 0;
          bool valid = true;
          for (unsigned path_index = 0; path_index < (pair_entry ? 2u : 1u);
               ++path_index) {
            const unsigned edge =
                pair_entry ? path_index : Cell_types::both_edges;
            float slew = 10.f, path = 0;
            const auto root = shield ? shielded_root(0, cin)
                                     : stage_of(0, cin, 0, dense, false);
            if (darc) {
              std::tie(path, slew) = types_.drive(*darc, slew, root.load, edge);
              valid &=
                  !(synth || shields) ||
                  legal(dtype, dlocal, root.load, slew,
                        kept + (shield || boundary || single ? 1 : branches));
            }
            source = std::max(source, path);
            along({root.load, shield && !alone ? 0.f : root.behind, root.way},
                  path, slew); // no wire to a stage at the driver's own place
            float settled = -1, reached = path;
            for (size_t j = shield ? 0 : 1; j <= levels; ++j) {
              const auto stage = stage_of(0, cin, j, dense, shield);
              const auto [d, sl] = types_.drive(
                  *arc, slew, stage.load, pair && j == 1 ? 1 - edge : edge);
              path += d;
              slew = sl;
              const auto cap = types_.max_capacitance(type, arc->to, 0);
              const auto count = pair_entry && !dense && j == 1
                                     ? balanced_count - 1
                                     : branches;
              valid &= synth ? legal(type, arc->to, stage.load, sl, count)
                             : cap <= 0 || stage.load <= cap;
              const float entered = std::exchange(settled, slew);
              along(stage, path, slew);
              // The middle of a long chain: its stages are alike once the
              // transition settles.
              if (j > 0 && virtual_slot(j + 1, levels) == 1 &&
                  std::abs(settled - entered) < .01f) {
                const size_t skipped = levels + 1 - virtual_slots + 1 - j;
                path += skipped * (path - reached);
                j += skipped;
              }
              reached = path;
            }
            delay = std::max(delay, path);
          }
          const size_t cells = std::max<size_t>(
              vt.boundary,
              shield + (dense ? packed_count + boundary : balanced_count));
          Choice candidate{arc,
                           type,
                           bool(shield),
                           bool(dense),
                           source,
                           delay,
                           cells * types_.type(type).area,
                           cells};
          if (!valid) {
            if (!pair && delay < fallback.delay) {
              fallback = candidate;
            }
            continue;
          }
          if (!smallest.arc || candidate.area < smallest.area ||
              (candidate.area == smallest.area && delay < smallest.delay)) {
            smallest = candidate;
          }
          if (!fewest.arc || cells < fewest.cells ||
              (cells == fewest.cells && delay < fewest.delay)) {
            fewest = candidate;
          }
          if (pair && candidate.delay < balanced_pair.delay) {
            balanced_pair = candidate;
          }
          if (candidate.delay < fastest.delay) {
            fastest = candidate;
          }
        }
      }
    };
    consider(vt.buffer_type);
    for (const auto type :
         select ? std::span<const uint32_t>{wire_.virtual_strengths}
                : std::span<const uint32_t>{}) {
      if (type != vt.buffer_type) {
        consider(type);
      }
    }
    if (pair_entry) {
      for (const auto type : wire_.virtual_inverters) {
        consider(type, true);
      }
    }
    // Like the fanout cell selector, cap the delay premium at 20%. A small
    // area saving only buys the same fraction of that premium.
    auto pick = fastest.arc ? fastest : fallback;
    plan.legal = fastest.arc != nullptr;
    if (synth && smallest.arc && smallest.cells <= fastest.cells &&
        smallest.area < fastest.area &&
        smallest.delay - fastest.delay <=
            .2 * fastest.delay * (1. - smallest.area / fastest.area)) {
      pick = smallest;
    }
    // A decoded bank wants the same depth on every lane. Compare the
    // fastest legal pair as well as the smallest master, which can be
    // too weak. Use the same area-dependent delay ceiling as above.
    if (vt.entry == Entry::mux_bank && balanced_pair.arc &&
        balanced_pair.area < pick.area &&
        balanced_pair.delay - fastest.delay <=
            .2 * fastest.delay * (1. - balanced_pair.area / fastest.area)) {
      pick = balanced_pair;
    }
    // Spend measured slack on eliminating cells. Merely downsizing every
    // stage can spend the same path margin repeatedly and lose area recovery.
    if (spare_ps > 0 && fewest.arc && fewest.cells < pick.cells &&
        fewest.delay - pick.delay <= spare_ps) {
      pick = fewest;
    }
    // A cut source has no setup objective. On timed reset branches spend
    // only measured spare slack, relative to the original fastest tree.
    // The legal candidates already respect load, transition and fanout.
    if (synth && smallest.arc &&
        (cut_[driver] || (vt.reset && spare_ps > 0 &&
                          smallest.delay - fastest.delay <= spare_ps))) {
      pick = smallest;
    }
    if (pick.arc) {
      barc = pick.arc;
      btype = pick.type;
      isolated = pick.shield;
      packed = pick.packed;
      plan.source_ps = pick.source;
      plan.sink_ps = pick.delay;
      if (packed) {
        plan.branch = fanout;
      }
    }
  }
  const size_t first = isolated ? 1 : 0;
  virt_levels_[net] = static_cast<uint8_t>(levels + first);
  virt_buffer_[net] = btype;
  virt_isolated_[net] = isolated;
  virt_branch_[net] = plan.branch;
  virt_packed_[net] = packed;
  // Count from the leaves back toward the source. A shielding stage
  // and any single-branch repeaters each cost a full cell.
  virt_cells_[net] =
      std::max(vt.boundary,
               static_cast<uint32_t>(first + (packed ? packed_count + boundary
                                                     : balanced_count)));
  for (size_t k = 0; k < C; ++k) {
    const float cin = input_cap(btype, *barc, k);
    if (isolated) {
      virt_stage_[(net * C + k) * stride] = shielded_root(k, cin);
    }
    for (size_t j = levels + 1; j-- > 0;) { // the chain comes last: the place
                                            // in the middle is for its buffers
      virt_stage_[(net * C + k) * stride +
                  virtual_slot(j + first, levels + first)] =
          stage_of(k, cin, j, packed, isolated);
    }
  }
  return plan;
}

uint32_t Engine::packed_branch_limit(uint32_t net, uint32_t limit) const {
  const auto plan = planned_tree(net);
  if (plan.buffer == no_index || limit <= plan.branch) {
    return std::min(limit, plan.branch);
  }
  for (const auto &arc : types_.arcs(plan.buffer)) {
    if (arc.kind != Arc_kind::combinational) {
      continue;
    }
    for (size_t k = 0; k < corners_; ++k) {
      const auto cap = types_.max_capacitance(plan.buffer, arc.to, k);
      const auto transition = types_.max_transition(plan.buffer, arc.to, k);
      if (cap <= 0 && transition <= 0) {
        continue;
      }
      // Branches may drive other branches as well as leaf pins.
      const auto pin_cap = [&](uint32_t type, uint32_t pin) {
        return std::max(types_.pin_cap(type, pin, k, 0),
                        types_.pin_cap(type, pin, k, 1));
      };
      float pin = pin_cap(plan.buffer, arc.from);
      float slew = 0;
      for (const auto sink : netlist_->sinks_of(net)) {
        const auto cell = netlist_->cell_of(sink);
        const auto type = netlist_->type_of(cell);
        pin = std::max(pin, type == Cell_types::output_port_type
                                ? port_load_[cell]
                                : pin_cap(type, netlist_->local_of(sink)));
        slew = std::max({slew, this->slew(sink, k, 0), this->slew(sink, k, 1)});
      }
      const float wire =
          wire_.net_cap_ff.empty()
              ? 0.f
              : wire_.net_cap_ff[net * corners_ + k] / (1 + virt_levels_[net]);
      const auto fits = [&](uint32_t width) {
        const float load = pin * width + wire;
        if (cap > 0 && load > cap) {
          return false;
        }
        if (transition > 0) {
          for (unsigned t = 0; t < 2; ++t) {
            const auto table = types_.table(arc, k, 1, t);
            if (table != no_index &&
                types_.lookup(table, Query{slew, load}) > transition) {
              return false;
            }
          }
        }
        return true;
      };
      while (limit > plan.branch && !fits(limit)) {
        --limit;
      }
    }
  }
  return limit;
}

// The first timed arc into a driver stands for its drive.
const Arc *Engine::drive_arc(uint32_t driver) const {
  const auto cell = netlist_->cell_of(driver);
  for (const auto &arc :
       types_.arcs_into(netlist_->type_of(cell), netlist_->local_of(driver))) {
    if (arc_enabled(cell, arc) && timed_arc(arc)) {
      return &arc;
    }
  }
  return nullptr;
}

float Engine::longest_path_ps() const {
  float period = 0;
  for (const auto &clock : constraints_.clocks) {
    if (std::isfinite(clock.period_ps)) {
      period = std::max(period, clock.period_ps);
    }
  }
  return period - std::min(0.f, report_.wns_ps);
}

Engine::Tree_limits Engine::tree_limits() const {
  const float worst = std::min(0.f, report_.wns_ps),
              longest = longest_path_ps(), period = longest + worst;
  return {.spare = .2f * period,
          .critical = std::min(0.f, worst + .1f * longest),
          .stage = 1e-3f * longest,
          .noise = 1e-5f * longest};
}

// The timed loads of a net, the most urgent one first.
void Engine::tree_loads(uint32_t net, std::vector<Tree_load> &loads) const {
  const auto latest = [&](uint32_t pin) {
    return std::max(arrival(pin, 0, 0), arrival(pin, 0, 1));
  };
  const float leaves = latest(netlist_->driver_of(net));
  loads.clear();
  for (const auto sink : netlist_->sinks_of(net)) {
    if (!netlist_->untimed(sink)) {
      loads.push_back({clock_pin_[sink] == 0 ? slack(sink) : inf, sink,
                       latest(sink) - leaves});
    }
  }
  std::ranges::stable_sort(loads, {}, &Tree_load::slack);
}

void Engine::drop_tree(uint32_t net) {
  virt_levels_[net] = virt_isolated_[net] = virt_packed_[net] = 0;
  virt_cells_[net] = virt_branch_[net] = 0;
  virt_buffer_[net] = no_index;
  virt_choice_[net] = {};
}

// The realization orders the loads of a tree by how urgent they are
// (Wire_model::virtual_order), and the slacks of the pass just run tell which
// ones are. A synthesized tree without a late load gives the slack that all its
// loads have to spare to its area. With `more` the trees have an order, and
// those on the critical paths get it again. A net without one can become
// critical by then. Returns true when a tree changed: the timing is then stale.
bool Engine::order_virtual_trees(bool more) {
  if (virt_levels_.empty() || !wire_.routed_trees.empty()) {
    return false;
  }
  const auto order = wire_.virtual_order;
  if (more ? order != Tree_order::shield
           : order == Tree_order::balanced && wire_.virtual_fanout.empty()) {
    return false;
  }
  if (order != Tree_order::balanced) {
    virt_kept_.resize(netlist_->pins(), 0);
  }
  const auto limits = tree_limits();
  const auto nets =
      std::min<size_t>(netlist_->nets(), wire_.net_virtual.size());
  std::vector<uint8_t> changed(nets, 0);
  visit_tree_nets(nets, options_.threads, [&] {
    return [&, loads = std::vector<Tree_load>{}](uint32_t net) mutable {
      changed[net] =
          order == Tree_order::balanced ? relax_tree(net, limits)
          : order == Tree_order::slots  ? fill_tree(net, limits, loads)
          : more && virtual_net(net)    ? reorder_tree(net, limits, loads)
                                        : shield_tree(net, limits, loads);
    };
  });
  bool stale = false;
  for (uint32_t net = 0; net < nets; ++net) {
    if (changed[net]) {
      compute_net_load(net);
      stale = true;
    }
  }
  count_kept_sinks();
  total_virtual_trees();
  return stale;
}

// Recover area on wide nets only after the first timing pass. Leave the
// same 20% period window as realization.
bool Engine::relax_tree(uint32_t net, const Tree_limits &limits) {
  const auto &vt = wire_.net_virtual[net];
  if (!virtual_net(net) ||
      (!vt.reset && netlist_->sinks_of(net).size() <= vt.fanout)) {
    return false;
  }
  float margin = inf;
  for (const auto sink : netlist_->sinks_of(net)) {
    margin = std::min(margin, slack(sink));
  }
  if (margin <= limits.spare) {
    return false;
  }
  const auto old = planned_tree(net);
  virt_choice_[net].spare_ps = margin - limits.spare;
  plan_virtual_tree(net, true, virt_choice_[net].spare_ps);
  const auto now = planned_tree(net);
  return old.buffer != now.buffer || old.packed != now.packed ||
         old.isolated != now.isolated;
}

// Tree_order::slots. A tree with a failing sink keeps the count of its most
// urgent sinks that is best for it: the kept ones behind the source alone, into
// a load that now includes their pins, and the rest behind the smaller tree, by
// the sums that choose the strength of a tree. Best is the worst failing slack,
// then their total, and no sink that met its requirement may miss it. None kept
// is the balanced tree.
bool Engine::fill_tree(uint32_t net, const Tree_limits &limits,
                       std::vector<Tree_load> &loads) {
  if (!virtual_net(net) || wire_.net_virtual[net].boundary) {
    return false; // deadline ordering cannot bypass a mandatory stage
  }
  tree_loads(net, loads);
  if (loads.size() < 2 || !(loads.front().slack < 0)) {
    return false; // no sink to gain from the order
  }
  const size_t fanout = std::max<uint32_t>(2, wire_.net_virtual[net].fanout);
  auto plan = plan_virtual_tree(net, true);
  if (!plan.tree) {
    return false;
  }
  // The failing slacks with `keep` sinks on the root: the worst and the
  // total, or nothing when a sink that passed would fail.
  const auto balanced = plan;
  const auto score =
      [&](const Virtual_plan &now,
          size_t keep) -> std::optional<std::pair<float, double>> {
    float worst = 0;
    double total = 0;
    for (size_t i = 0; i < loads.size(); ++i) {
      float later = now.sink_ps - balanced.sink_ps;
      if (i < keep) { // the whole wire to it, behind the source alone
        later = now.source_ps - balanced.source_ps +
                root_wire(net, loads[i].pin) - loads[i].behind;
      }
      const float next = loads[i].slack - later;
      if (next < 0 && !(loads[i].slack < 0)) {
        return {};
      }
      if (next < 0) {
        worst = std::min(worst, next);
        total += next;
      }
    }
    return std::pair{worst, total};
  };
  auto best = *score(plan, 0);
  size_t best_keep = 0;
  const size_t most = std::min(loads.size() - 1, fanout - 1);
  size_t marked = 0;
  while (marked < most) {
    virt_kept_[loads[marked++].pin] = 1;
    plan = plan_virtual_tree(net, true);
    if (!plan.tree) {
      break;
    }
    if (marked + plan.branch > fanout) {
      continue; // the root has no slot left for these
    }
    if (const auto now = score(plan, marked);
        now && (now->first > best.first + limits.noise ||
                (now->first >= best.first &&
                 now->second > best.second + limits.noise))) {
      best = *now;
      best_keep = marked;
    }
  }
  for (size_t i = best_keep; i < marked; ++i) {
    virt_kept_[loads[i].pin] = 0;
  }
  plan_virtual_tree(net, true);
  return best_keep != 0;
}

// The loads per stage to compare with the widest stages that the cap allows.
// The wire of a stage grows with its loads, and so does the way to each of
// them. Where wires resist, two short stages and the buffer between them can be
// faster than a long one.
static constexpr std::array<uint8_t, 11> stage_widths{2,  3,  4,  5,  6, 8,
                                                      10, 12, 16, 24, 32};

// Only a stage whose own wire is known can tell (Virtual_tree::region).
bool Engine::picks_widths(uint32_t net) const {
  return !wire_.virtual_fanout.empty() &&
         wire_.net_virtual[net].region.endpoint_um2 > 0;
}

// Tree_order::shield. A tree with a late load keeps a number of its most urgent
// ones on the driver, next to the first branches or to one stage that carries
// all the others. A net without a tree may get that stage too, or several short
// ones, on the critical paths and when it buys enough time for the cells. The
// plans compare by the sums that choose the strength of a tree: first the worst
// failing slack, then the total.
bool Engine::shield_tree(uint32_t net, const Tree_limits &limits,
                         std::vector<Tree_load> &loads) {
  const auto &vt = wire_.net_virtual[net];
  const bool tree = virtual_net(net);
  if (vt.boundary) {
    return false; // no load bypasses a mandatory stage
  }
  float source = 0, through = 0; // as timed now: the driver alone, and to a
                                 // load behind the whole tree
  bool legal = true;
  if (tree) {
    tree_loads(net, loads);
    if (loads.size() < 2 || !(loads.front().slack < 0)) {
      return !wire_.virtual_fanout.empty() && relax_tree(net, limits);
    }
    const auto now = plan_virtual_tree(net, true);
    source = now.source_ps;
    through = now.sink_ps;
    legal = now.legal;
    if (!(through > 0)) {
      return false;
    }
  } else {
    const auto driver = netlist_->driver_of(net);
    if (vt.buffer_type == no_index || !vt.allow_repeaters ||
        driver == no_index || clock_pin_[driver] != 0 ||
        netlist_->sinks_of(net).size() < 3 ||
        netlist_->type_of(netlist_->cell_of(driver)) <=
            Cell_types::output_port_type ||
        !(slack(driver) < limits.critical)) {
      return false;
    }
    const auto *arc = drive_arc(driver);
    source =
        arc ? types_
                  .drive(*arc, 10.f, load_[static_cast<size_t>(net) * corners_])
                  .first
            : 0.f;
    tree_loads(net, loads);
    if (loads.size() < 3 || !(source > 0)) {
      return false;
    }
  }
  struct Choice {
    float worst = 0;
    double total = 0;
    size_t keep = 0;
    Tree_root root = Tree_root::open;
    uint8_t width = 0;
  } best;
  for (const auto &load : loads) {
    best.worst = std::min(best.worst, load.slack);
    best.total += std::min(0.f, load.slack);
  }
  const auto score = [&](const Virtual_plan &plan, size_t keep,
                         Tree_root root) {
    Choice result{.keep = keep, .root = root, .width = virt_choice_[net].width};
    for (size_t i = 0; i < loads.size(); ++i) {
      const float now = source + loads[i].behind;
      // A load that the tree reached before the farthest one keeps its lead.
      const float next = i < keep
                             ? plan.source_ps + root_wire(net, loads[i].pin)
                             : plan.sink_ps + (tree ? now - through : 0.f);
      const float left = std::min(0.f, loads[i].slack - (next - now));
      result.worst = std::min(result.worst, left);
      result.total += left;
    }
    return result;
  };
  const size_t fanout = std::max<uint32_t>(2, vt.fanout);
  bool found = false;
  const auto attempt = [&](size_t keep, Tree_root root) {
    virt_choice_[net].root = root;
    const auto plan = plan_virtual_tree(net, true);
    if (!(plan.sink_ps > 0) || (legal && !plan.legal) ||
        (root == Tree_root::branches && keep + plan.branch > fanout)) {
      return; // or the driver has no slot left for them
    }
    const auto next = score(plan, keep, root);
    const bool paid = tree || found; // for the cells: what is left is to find
                                     // the best place of the loads
    if (next.worst > best.worst + (paid ? limits.noise : limits.stage) ||
        (paid && next.worst >= best.worst &&
         next.total > best.total + limits.noise)) {
      best = next;
      found = true;
    }
  };
  size_t marked = 0;
  for (const size_t keep : {0, 1, 2, 3, 4, 6, 8, 12, 16, 24}) {
    if (keep >= loads.size() || keep >= fanout) {
      break;
    }
    if (tree && !keep) {
      continue; // as timed now
    }
    while (marked < keep) {
      virt_kept_[loads[marked++].pin] = 1;
    }
    attempt(keep, tree ? Tree_root::stage : Tree_root::added);
    if (tree) {
      attempt(keep, Tree_root::branches);
    }
  }
  for (size_t i = best.keep; i < marked; ++i) {
    virt_kept_[loads[i].pin] = 0;
  }
  // An over-limit tree with no useful bypass may never see a reorder
  // pass. Compare narrower stages now. If a bypass won, the reorder pass
  // will compare widths with the updated slacks of the remaining readers.
  const bool fixed_root = !found && loads.size() > fanout &&
                          loads.front().slack < limits.critical;
  if (picks_widths(net) && (!tree || fixed_root)) {
    const auto keep = best.keep;
    for (const auto width : stage_widths) {
      if (width >= loads.size() - keep || width >= fanout) {
        break;
      }
      virt_choice_[net].width = width;
      attempt(keep, keep ? Tree_root::branches : Tree_root::open);
    }
  }
  virt_choice_[net].width = best.width;
  if (!tree && !found) {
    drop_tree(net);
    return false;
  }
  virt_choice_[net].root = best.root;
  plan_virtual_tree(net, true);
  return found;
}

// A tree of Tree_order::shield on the critical paths, ordered again by the
// slacks as they are now. The first order saw those of the balanced trees. When
// all trees change at once, other loads become the urgent ones, and then a
// small edit of the netlist moves the plan of nets that it does not touch.
bool Engine::reorder_tree(uint32_t net, const Tree_limits &limits,
                          std::vector<Tree_load> &loads) {
  const auto &vt = wire_.net_virtual[net];
  if (vt.boundary || !(slack(netlist_->driver_of(net)) < limits.critical)) {
    return false;
  }
  tree_loads(net, loads);
  if (loads.size() < 2) {
    return false;
  }
  const auto now = plan_virtual_tree(net, true, virt_choice_[net].spare_ps);
  if (!(now.sink_ps > 0)) {
    return false;
  }
  // From the input of the driver to each load: how long that may take, and by
  // how much it is later than the plan has it.
  struct Need {
    uint32_t pin;
    float budget, late;
    bool kept;
  };
  std::vector<Need> needs;
  needs.reserve(loads.size());
  struct Choice {
    float worst = 0;
    double total = 0;
    size_t keep = 0;
    Tree_root root = Tree_root::open;
    uint8_t width = 0;
  } best;
  float farthest = -inf;
  for (const auto &load : loads) {
    const bool kept = virt_kept_[load.pin] != 0;
    const float takes = now.source_ps + load.behind;
    needs.push_back({load.pin, load.slack + takes,
                     takes - (kept ? now.source_ps + root_wire(net, load.pin)
                                   : now.sink_ps),
                     kept});
    if (!kept) {
      farthest = std::max(farthest, needs.back().late);
    }
    best.worst = std::min(best.worst, load.slack);
    best.total += std::min(0.f, load.slack);
  }
  // One that comes from the driver takes the place of the farthest load behind
  // the tree.
  const auto behind = [&](const Need &need) {
    return need.kept ? farthest : need.late;
  };
  std::ranges::stable_sort(
      needs, {}, [&](const Need &need) { return need.budget - behind(need); });
  for (const auto &need : needs) {
    virt_kept_[need.pin] = 0;
  }
  const auto old = virt_choice_[net].root;
  const auto old_width = virt_choice_[net].width;
  const bool added = old == Tree_root::added; // the net needs no tree
  const size_t fanout = std::max<uint32_t>(2, vt.fanout);
  bool found = false,
       moved = false; // a better plan, and one with other loads on the driver
  const auto attempt = [&](size_t keep, Tree_root root) {
    virt_choice_[net].root = root;
    const auto plan = plan_virtual_tree(net, true);
    if (!(plan.sink_ps > 0) || (now.legal && !plan.legal) ||
        (root == Tree_root::branches && keep + plan.branch > fanout)) {
      return false;
    }
    Choice next{.keep = keep, .root = root, .width = virt_choice_[net].width};
    for (const auto &need : needs) {
      const float takes = virt_kept_[need.pin]
                              ? plan.source_ps + root_wire(net, need.pin) +
                                    (need.kept ? need.late : 0.f)
                              : plan.sink_ps + behind(need);
      const float left = std::min(0.f, need.budget - takes);
      next.worst = std::min(next.worst, left);
      next.total += left;
    }
    if (next.worst > best.worst + limits.stage ||
        (next.worst >= best.worst && next.total > best.total + limits.stage)) {
      best = next;
      found = true;
      return true;
    }
    return false;
  };
  size_t marked = 0;
  for (const size_t keep : {0, 1, 2, 3, 4, 6, 8, 12, 16, 24}) {
    if (keep >= needs.size() || keep >= fanout) {
      break;
    }
    while (marked < keep) {
      virt_kept_[needs[marked++].pin] = 1;
    }
    moved |= attempt(keep, added  ? Tree_root::added
                           : keep ? Tree_root::stage
                                  : Tree_root::open);
    if (keep && !added) {
      moved |= attempt(keep, Tree_root::branches);
    }
  }
  size_t kept = 0;
  for (size_t i = 0; i < needs.size(); ++i) {
    const bool stays = moved ? i < best.keep : needs[i].kept;
    virt_kept_[needs[i].pin] = stays;
    kept += stays;
  }
  if (picks_widths(net)) {
    const auto behind_tree = needs.size() - kept;
    for (const auto width : stage_widths) {
      if (width >= behind_tree || width >= fanout) {
        break;
      }
      if (width == old_width) {
        continue; // compared above
      }
      virt_choice_[net].width = width;
      attempt(kept, kept ? Tree_root::stage : Tree_root::open);
      if (kept) {
        attempt(kept, Tree_root::branches);
      }
    }
    if (old_width) {
      virt_choice_[net].width = 0;
      attempt(kept, needs.size() <= fanout ? Tree_root::added
                    : kept                 ? Tree_root::stage
                                           : Tree_root::open);
    }
  }
  virt_choice_[net].root = found ? best.root : old;
  virt_choice_[net].width = found ? best.width : old_width;
  virt_choice_[net].spare_ps = found ? 0.f : virt_choice_[net].spare_ps;
  plan_virtual_tree(net, true, virt_choice_[net].spare_ps);
  return found;
}

// The tree delay to one sink as its arrival last used it. The forward pass
// settles before any requirement is read, so the stored value is the one
// virtual_sink would return for the driver's slew; a sink the forward pass does
// not time has none and is solved here.
float Engine::virtual_delay(uint32_t net, uint32_t sink, size_t slot,
                            unsigned t, float slew) const {
  if (const float stored = virt_delay_[index(sink, slot, t)];
      !std::isnan(stored)) {
    return stored;
  }
  return virtual_sink(net, sink, slot % corners_, t, slew).first;
}

// From the driver of a net to a sink for a transition of the driver, as the
// arrival at the sink has it: a requirement goes back by what the arrival came
// forward by, or the pins before a long wire look later than the paths through
// them are.
float Engine::net_delay(uint32_t net, uint32_t sink, size_t slot, unsigned t,
                        float slew) const {
  if (virtual_net(net)) {
    return virtual_delay(net, sink, slot, t, slew);
  }
  const size_t k = slot % corners_;
  return wire_time(pi_load(net, k), k, slew, wire_delay(sink, k)).first;
}

// A driver with these pins and this metal on a net of its own.
Engine::Virtual_stage Engine::virtual_stage(double pins_ff, double metal_ff,
                                            double loads) const {
  const auto readers =
      std::max<size_t>(1, static_cast<size_t>(std::lround(loads)));
  const double behind = wire_.sharing.metal_behind(metal_ff, readers) +
                        wire_.sharing.pins_behind(
                            pins_ff / static_cast<double>(readers), pins_ff);
  return {static_cast<float>(pins_ff + metal_ff), static_cast<float>(behind)};
}

Engine::Wire_part Engine::wire_part(uint32_t net, size_t readers) const {
  const auto &region = wire_.net_virtual[net].region;
  const auto &wire = *wire_.estimate;
  const auto measure = [&](size_t n) {
    double um =
        wire.length(n, region.endpoint_um2 * static_cast<double>(n + 1));
    if (wire.color) {
      um = std::max(um, physical::color_wire_length(
                            n, region.spread_um2, wire.regions->cell,
                            wire.utilization, region.reach));
    }
    um = wire.metal_um(um, n);
    return std::pair{um, wire.way_resistance(um / wire.sharing.ways(n), n)};
  };
  const auto [metal, way] = measure(readers);
  const auto [all_metal, all_way] =
      measure(std::max<size_t>(1, netlist_->sinks_of(net).size()));
  return {readers, all_metal > 0 ? metal / all_metal : 1,
          all_way > 0 ? way / all_way : 1};
}

// While the net has no tree: what the resistance on the way to a sink charges.
void Engine::keep_direct(uint32_t net) {
  for (size_t k = 0; k < corners_; ++k) {
    const size_t at = static_cast<size_t>(net) * corners_ + k;
    const double metal = wire_.net_cap_ff.empty() ? 0. : wire_.net_cap_ff[at];
    direct_behind_[at] =
        virtual_stage(std::max(0., load_[at] - metal), metal,
                      static_cast<double>(netlist_->sinks_of(net).size()))
            .behind;
  }
}

// The delay of the wire to a sink that stays on the driver of a tree.
float Engine::root_wire(uint32_t net, uint32_t sink) const {
  const auto &root =
      virt_stage_[static_cast<size_t>(net) * corners_ * virtual_slots];
  const float tau = way_resistance(net, sink, 0) * root.behind;
  return root.way > 0 ? tau * root.way : std::min(wire_delay(sink, 0), tau);
}

// The resistance on the way to a sink. A placed net only has the delay, which
// comes from that resistance and what is behind it.
float Engine::way_resistance(uint32_t net, uint32_t sink, size_t k) const {
  if (sink < wire_.sink_res_kohm.size() && wire_.sink_res_kohm[sink] > 0) {
    return wire_.sink_res_kohm[sink];
  }
  const float behind = direct_behind_[static_cast<size_t>(net) * corners_ + k];
  return behind > 0 ? wire_delay(sink, k) / behind : 0.f;
}

std::pair<float, float> Engine::virtual_sink(uint32_t net, uint32_t sink,
                                             size_t k, unsigned t, float slew,
                                             Tree_work *work) const {
  const size_t C = corners_, stride = virtual_slots;
  if (!wire_.routed_sinks.empty()) {
    const auto& leaf = wire_.routed_sinks[sink];
    // Postorder links are shared between loads. Walk just the path to this
    // pin. Its parent may be the root even on a buffered net.
    const auto& ramp = *ramp_[k];
    const auto visit = [&](const auto& self, uint32_t branch) -> std::pair<float, float> {
      if (branch == no_index) {
        return {0.f, slew};
      }
      const auto& stage = wire_.routed_branches[branch];
      const auto [at, input] = self(self, stage.input.parent);
      const auto [dw, sw] = ramp(input, stage.input.wire_ps);
      const Query q{sw, stage.load_ff, 0.f, 0.f};
      const auto& arc = types_.arcs(stage.type)[stage.arc];
      const auto dt = types_.table(arc, k, 0, t);
      const auto st = types_.table(arc, k, 1, t);
      return {at + dw + (dt == no_index ? 0.f : types_.lookup(dt, q)), st == no_index ? sw : std::max(0.f, types_.lookup(st, q))};
    };
    const auto [at, input] = visit(visit, leaf.parent);
    const auto [dw, sw] = ramp(input, leaf.wire_ps);
    return {at + dw, sw};
  }
  const auto levels = virt_levels_[net];
  const auto btype = virt_buffer_[net];
  const Arc *barc = nullptr;
  for (const auto &arc : types_.arcs(btype)) {
    if (arc.kind == Arc_kind::combinational) {
      barc = &arc;
      break;
    }
  }
  // A stage covers 1/(levels + 1) of the way to this sink. That resistance
  // charges what a net of its own with the loads and the wire of the stage has
  // behind it, and takes no longer than its share of the direct way. A stage
  // that shields the root sits on the root's pin: the wire is shared by the
  // stages after it.
  const size_t first = virt_isolated_[net];
  const float direct = wire_delay(sink, k);
  const auto segments = static_cast<float>(levels + 1 - first);
  const float r_path = way_resistance(net, sink, k);
  const auto *slots = &virt_stage_[(static_cast<size_t>(net) * C + k) * stride];
  const auto stage = [&](size_t j) -> const Virtual_stage & {
    return slots[virtual_slot(j, levels)];
  };
  // In synthesis each stage is a net of its own with the wire of its loads
  // (Virtual_stage::way).
  const auto stage_tau = [&](size_t j) {
    if (stage(j).way > 0) {
      return r_path * stage(j).way * stage(j).behind;
    }
    return j < first ? 0.f
                     : std::min(direct / segments,
                                r_path / segments * stage(j).behind);
  };
  const auto &ramp = *ramp_[k];
  if (sink < virt_kept_.size() && virt_kept_[sink] != 0) {
    // Kept on the root: its whole path in one stage, into the root's load.
    return ramp(slew, stage(0).way > 0
                          ? stage_tau(0)
                          : std::min(direct, r_path * stage(0).behind));
  }
  float delay = 0, settled = -1;
  const bool inverts = barc && barc->sense == Sense::negative;
  for (size_t j = 1; j <= levels; ++j) {
    const float reached = delay;
    const auto [dw, sw] = ramp(slew, stage_tau(j - 1));
    delay += dw;
    slew = sw;
    const Query q{slew, stage(j).load, 0.f, 0.f};
    const unsigned edge =
        barc && barc->sense == Sense::negative && j % 2 ? 1 - t : t;
    const auto dt = barc ? types_.table(*barc, k, 0, edge) : no_index;
    const auto st = barc ? types_.table(*barc, k, 1, edge) : no_index;
    // The wire, driver slew and topology can all change on a new trial.
    // Only the table IDs and exact post-wire slew and load determine
    // this stage. Reuse that value even across rollback and replanning.
    Stage_sample *sample = nullptr;
    if (work) {
      constexpr size_t slots_count = 1024;
      if (stage_samples_.empty()) {
        stage_samples_.resize(slots_count);
      }
      const uint32_t hash =
          (std::bit_cast<uint32_t>(slew) * 2654435761U) ^
          (std::bit_cast<uint32_t>(q.output_load) * 2246822519U) ^
          (dt * 3266489917U) ^ (st * 668265263U);
      sample = &stage_samples_[hash >> 22];
    }
    if (sample && sample->delay_table == dt && sample->slew_table == st &&
        sample->slew == slew && sample->load == q.output_load) {
      delay += sample->delay;
      slew = sample->output;
      ++work->stage_hits;
    } else {
      const auto dt_ps = dt == no_index ? 0.f : types_.lookup(dt, q);
      const auto output =
          st == no_index ? slew : std::max(0.f, types_.lookup(st, q));
      if (sample) {
        work->lookups += (dt != no_index) + (st != no_index);
        *sample = {dt, st, slew, q.output_load, dt_ps, output};
      }
      delay += dt_ps;
      slew = output;
    }
    // The middle of a long chain: its stages are alike once the transition
    // settles.
    if (const float entered = std::exchange(settled, slew);
        !inverts && j > 1 && virtual_slot(j + 1, levels) == 1 &&
        std::abs(slew - entered) < .01f) {
      const size_t skipped = levels + 1 - virtual_slots + 1 - j;
      delay += skipped * (delay - reached);
      j += skipped;
    }
  }
  const auto [dw, sw] = ramp(slew, stage_tau(levels));
  return {delay + dw, sw};
}

// The total load of one net in every corner: the pin capacitances of its sinks
// (the larger of rise and fall), the load of an output port, and the wire
// capacitance. Returns true when a stored value changed.
bool Engine::compute_net_load(uint32_t net) {
  const size_t C = corners_;
  std::array<float, 32> sum{};
  float early = 0;
  for (const auto sink : netlist_->sinks_of(net)) {
    const auto cell = netlist_->cell_of(sink);
    const auto type = netlist_->type_of(cell);
    const auto local = netlist_->local_of(sink);
    if (type == Cell_types::output_port_type) {
      for (size_t k = 0; k < C; ++k) {
        sum[k] += port_load_[cell];
      }
      early += port_load_[cell];
      continue;
    }
    for (size_t k = 0; k < C; ++k) {
      sum[k] += std::max(types_.pin_cap(type, local, k, 0),
                         types_.pin_cap(type, local, k, 1));
    }
    early += std::min(types_.pin_cap(type, local, hold_corner_, 0),
                      types_.pin_cap(type, local, hold_corner_, 1));
  }
  bool changed = false;
  if (const auto readers = netlist_->sinks_of(net).size();
      !behind_.empty() && readers) {
    for (size_t k = 0; k < C; ++k) {
      const double metal =
          wire_.net_cap_ff.empty() ? 0. : wire_.net_cap_ff[net * C + k];
      const auto behind =
          static_cast<float>(wire_.sharing.metal_behind(metal, readers) +
                             wire_.sharing.pins * sum[k]);
      changed = changed || behind_[net * C + k] != behind;
      store(behind_, net * C + k, behind);
    }
  }
  if (!wire_.net_cap_ff.empty()) {
    for (size_t k = 0; k < C; ++k) {
      sum[k] += wire_.net_cap_ff[net * C + k];
    }
    early += wire_.net_cap_ff[net * C + hold_corner_];
  }
  if (net < wire_.si_late_cap_ff.size()) {
    for (size_t k = 0; k < C; ++k) {
      sum[k] = std::max(0.f, sum[k] + wire_.si_late_cap_ff[net]);
    }
  }
  if (net < wire_.si_early_cap_ff.size()) {
    early = std::max(0.f, early + wire_.si_early_cap_ff[net]);
  }
  if (virtual_net(net)) { // the root drives the first stage of its planned tree
    const size_t stride = virtual_slots;
    for (size_t k = 0; k < C; ++k) {
      sum[k] = virt_stage_[(static_cast<size_t>(net) * C + k) * stride].load;
    }
    early = virt_stage_[(static_cast<size_t>(net) * C + hold_corner_) * stride]
                .load;
  }
  for (size_t k = 0; k < C; ++k) {
    changed = changed || load_[net * C + k] != sum[k];
    store(load_, net * C + k, sum[k]);
  }
  store(early_load_, net, early);
  return changed;
}

void Engine::seed_late() {
  std::fill(arrival_.begin(), arrival_.end(), -inf);
  std::fill(slew_.begin(), slew_.end(), 0.f);
  std::fill(depth_.begin(), depth_.end(), 0);
  std::fill(predecessor_.begin(), predecessor_.end(), Predecessor{});
  const size_t C = corners_;
  for (const auto &port : netlist_->ports()) {
    const auto pin = netlist_->pin(port.cell, 0);
    if (!port.input || clock_pin_[pin] != 0 || cut_[pin] || fixed(pin)) {
      continue;
    }
    if (const auto entry = port_input_[port.cell];
        entry != no_index && !constraints_.inputs[entry].late) {
      continue;
    }
    const auto g = input_group(port.cell);
    for (size_t k = 0; k < C; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        const auto seed = input_seed(port.cell, k, t, false);
        arrival_[index(pin, g * C + k, t)] = seed.arrival;
        slew_[index(pin, g * C + k, t)] = seed.slew;
      }
    }
  }
  for (uint32_t pin = 0; pin < netlist_->pins(); ++pin) {
    if (clock_pin_[pin] == 2 && !cut_[pin] && !fixed(pin)) {
      const auto rising_group = launch_group(pin, edge_clock(pin, 0));
      for (size_t k = 0; k < C; ++k) {
        arrival_[index(pin, rising_group * C + k, 0)] =
            clock_edge(pin, k, 0, false).arrival;
        if (pin_clock_[pin] < constraints_.falling_clocks.size()) {
          const auto group = launch_group(pin, edge_clock(pin, 1));
          arrival_[index(pin, group * C + k, 1)] =
              clock_edge(pin, k, 1, false).arrival;
        }
      }
      for (size_t slot = 0; slot < slots_; ++slot) {
        for (unsigned t = 0; t < 2; ++t) {
          slew_[index(pin, slot, t)] = clock_edge(pin, slot % C, t, false).slew;
        }
      }
    }
  }
}

float Engine::gate_insertion_ps(uint32_t clock_pin, size_t corner,
                                unsigned transition) const {
  if (gate_insertion_.empty()) {
    return 0;
  }
  const auto it = gate_insertion_.find(
      (size_t(clock_pin) * corners_ + corner) * 2 + transition);
  return it == gate_insertion_.end() ? 0 : it->second;
}

// With balanced leaves as time zero, a gate has to receive its edge
// before its last sink by at least the delay of the existing clock branch.
// Only walk marked clock arcs, in particular never the gate's EN-to-Q arc.
// Do not change clock waveforms, or take speculative credit for hold.
void Engine::predict_gate_insertion() {
  gate_insertion_.clear();
  struct Step {
    uint32_t pin;
    unsigned transition;
    float arrival, slew;
  };
  std::vector<Step> work;
  std::unordered_set<uint32_t> visited;
  const auto estimate = [&](uint32_t start, size_t k, unsigned t) {
    const auto domain = pin_clock_[start];
    const auto &clock = constraints_.clocks[domain];
    work.clear();
    visited.clear();
    work.push_back({start, t, 0, clock.slew_ps});
    float latest = 0;
    while (!work.empty()) {
      const auto step = work.back();
      work.pop_back();
      const auto pin = step.pin;
      if (!visited.insert(pin).second ||
          scheduled_latency(pin, step.transition, true)) {
        return 0.f; // not a private ideal-clock tree
      }
      if (clock_pin_[pin] == 2) {
        latest = std::max(latest, step.arrival);
        continue;
      }
      const auto cell = netlist_->cell_of(pin), type = netlist_->type_of(cell);
      for (const auto &arc : types_.arcs(type)) {
        if (arc.kind != Arc_kind::combinational ||
            arc.from != netlist_->local_of(pin) || !arc_enabled(cell, arc)) {
          continue;
        }
        const auto out = netlist_->pin(cell, arc.to);
        if (!clock_pin_[out] || pin_clock_[out] != domain ||
            !netlist_->is_driver(out)) {
          continue;
        }
        const auto net = netlist_->net_of(out);
        // A net with more loads than a cell of the tree may have is timed as
        // the tree it becomes. The driver has as many loads as there are
        // branches, and each level behind it a full leaf. A stage has its
        // share of the loads, and of their wire.
        const auto loads = netlist_->sinks_of(net).size();
        if (loads == 0) {
          continue;
        }
        const size_t limit =
            options_.clock_fanout > 1 ? options_.clock_fanout : loads;
        size_t branches = loads;
        unsigned more = 0; // levels
        for (; branches > limit; ++more) {
          branches = (branches + limit - 1) / limit;
        }
        const auto all = static_cast<float>(loads);
        const float share = static_cast<float>(branches) / all,
                    leaf = static_cast<float>(limit) / all;
        for (const auto &[from, to] : combos_of(arc)) {
          if (static_cast<unsigned>(from) != step.transition ||
              !transition_enabled(cell, arc, from, to)) {
            continue;
          }
          const auto table = types_.table(arc, k, 0, to);
          if (table == no_index) {
            return 0.f;
          }
          const auto load = transition_loads(net, k, false)[to];
          const Query query{step.slew, load * share, 0, 0},
              leaf_query{step.slew, load * leaf, 0, 0};
          const auto delay =
              (types_.lookup(table, query) +
               (more ? more * types_.lookup(table, leaf_query) : 0)) *
              constraints_.clock_derates.cell[1];
          const auto st = types_.table(arc, k, 1, to);
          const auto slew = st == no_index
                                ? step.slew
                                : std::max(0.f, types_.lookup(st, query));
          for (auto sink : netlist_->sinks_of(net)) {
            if (!clock_pin_[sink] || pin_clock_[sink] != domain) {
              continue;
            }
            const auto whole = wire_delay(sink, k);
            const auto [wire, ramp] =
                (*ramp_[k])(slew, whole * (share * share + more * leaf * leaf));
            work.push_back({sink, static_cast<unsigned>(to),
                            step.arrival + delay +
                                wire * constraints_.clock_derates.net[1],
                            ramp});
          }
        }
      }
    }
    return latest;
  };
  auto reserve = [&](uint32_t capture, uint32_t start) {
    if (!clock_pin_[capture] || !clock_pin_[start] ||
        pin_clock_[capture] != pin_clock_[start] ||
        constraints_.clocks[pin_clock_[start]].propagated) {
      return;
    }
    for (size_t k = 0; k < corners_; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        if (!scheduled_latency(capture, t, true)) {
          auto &delay =
              gate_insertion_[(size_t(capture) * corners_ + k) * 2 + t];
          // The storage clock and gate input may have opposite polarities.
          const auto branch_edge =
              t ^ clock_inverted_[capture] ^ clock_inverted_[start];
          delay = std::max(delay, estimate(start, k, branch_edge));
        }
      }
    }
  };
  for (uint32_t c = 0; c < netlist_->cells(); ++c) {
    const auto &type = types_.type(netlist_->type_of(c));
    if (type.characterized_gate) {
      for (uint32_t i = 0; i < type.pin_count; ++i) {
        const auto pin = netlist_->pin(c, i);
        if (netlist_->pin_type(pin).clock) {
          reserve(pin, pin);
        }
      }
    }
  }
  for (const auto &endpoint : endpoints_) {
    if (endpoint.gate_clock != no_index &&
        !netlist_->sampled_gate_control(endpoint.pin)) {
      reserve(endpoint.gate_clock, endpoint.gate_clock);
    }
  }
  for (const auto &[cell, clocks] : netlist_->gate_enable_storage()) {
    const auto &shape = types_.type(netlist_->type_of(cell)).clock_shape;
    const auto capture = netlist_->pin(cell, shape.inputs[0]);
    for (auto start : clocks) {
      reserve(capture, start);
    }
  }
}

// Visit every pin after the pins it depends on (before them when `backward`).
// `visit` writes the state of its own pin only, so the pins of one level run in
// any order and on any thread with the same result.
template <class Visit> void Engine::sweep(bool backward, const Visit &visit) {
  const auto order = netlist_->order();
  const auto run = [&](size_t begin, size_t end) {
    if (backward) {
      for (size_t i = end; i-- > begin;) {
        visit(order[i]);
      }
    } else {
      for (size_t i = begin; i < end; ++i) {
        visit(order[i]);
      }
    }
  };
  constexpr size_t small_design = 20000, wide = 512, grain = 128;
  if (options_.threads < 2 || journal_on_ || order.size() < small_design) {
    run(0, order.size());
    return;
  }
  // A narrow level costs less than waking the workers for it: consecutive ones
  // stay together on one thread.
  struct Step {
    size_t begin, end;
    bool shared;
  };
  std::vector<Step> steps;
  const auto levels = netlist_->level_starts();
  for (size_t l = 0; l < levels.size(); ++l) {
    const size_t begin = levels[l],
                 end = l + 1 < levels.size() ? levels[l + 1] : order.size();
    const bool shared = end - begin >= wide;
    if (!shared && !steps.empty() && !steps.back().shared) {
      steps.back().end = end;
    } else {
      steps.push_back({begin, end, shared});
    }
  }
  if (backward) {
    std::ranges::reverse(steps);
  }
  std::atomic<size_t> cursor{steps.empty() ? 0 : steps.front().begin};
  size_t at = 0;
  const auto next_step = [&]() noexcept {
    if (++at < steps.size()) {
      cursor.store(steps[at].begin, std::memory_order_relaxed);
    }
  };
  std::barrier barrier(static_cast<std::ptrdiff_t>(options_.threads),
                       next_step);
  // A worker that fails keeps meeting the others at the barrier.
  std::vector<std::exception_ptr> errors(options_.threads);
  livehd::run_workers(options_.threads, [&](size_t worker) {
    for (size_t step = 0; step < steps.size(); ++step) {
      const auto [begin, end, shared] = steps[step];
      try {
        if (!shared) {
          if (worker == 0) {
            run(begin, end);
          }
        } else {
          for (size_t from; (from = cursor.fetch_add(
                                 grain, std::memory_order_relaxed)) < end;) {
            run(from, std::min(end, from + grain));
          }
        }
      } catch (...) {
        if (!errors[worker]) {
          errors[worker] = std::current_exception();
        }
      }
      barrier.arrive_and_wait();
    }
  });
  for (const auto &error : errors) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
}

void Engine::forward_late() {
  propagate_clocks();
  if (options_.predict_gate_insertion) {
    predict_gate_insertion();
  }
  seed_late();
  sweep(false, [this](uint32_t p) { recompute_arrival(p); });
}

// During one incremental forward walk the tree plans and loads are fixed.
// Many sinks share the same wire delay (especially before placement), so
// they need only one set of table lookups per driver slew and corner.
// Keep this local to the walk. Edits and rollback need no invalidation,
// and parallel full sweeps remain independent.
struct Engine::Tree_delays {
  struct Entry {
    uint32_t net;
    size_t corner;
    float wire, ohm, slew;
    bool kept;
    float delay, output;
  };
  std::array<Entry, 64> entries;
  uint64_t valid = 0;

  std::pair<float, float> get(Engine &engine, uint32_t net, uint32_t sink,
                              size_t k, unsigned t, float wire, float slew) {
    if (!engine.wire_.routed_sinks.empty()) {
      return engine.virtual_sink(net, sink, k, t, slew);
    }
    const auto i = ((net * 5 + k) * 2 + t) % entries.size();
    const auto bit = uint64_t{1} << i;
    auto &e = entries[i];
    const bool kept =
        sink < engine.virt_kept_.size() && engine.virt_kept_[sink] != 0;
    const float ohm = engine.way_resistance(
        net, sink, k); // two wires of the same delay need not have the same
    if (!(valid & bit) || e.net != net || e.corner != k || e.wire != wire ||
        e.ohm != ohm || e.slew != slew || e.kept != kept) {
      ++engine.tree_work_.misses;
      const auto [delay, output] =
          engine.virtual_sink(net, sink, k, t, slew, &engine.tree_work_);
      e = {net, k, wire, ohm, slew, kept, delay, output};
      valid |= bit;
    } else {
      ++engine.tree_work_.hits;
    }
    return {e.delay, e.output};
  }
};

// The late arrival, slew, depth and worst predecessor of one pin from its
// sources, which must be current. A pin the engine does not time keeps its
// seed.
// Returns whether a stored arc delay changed.
bool Engine::recompute_arrival(uint32_t p, bool reuse_arcs,
                               Tree_delays *trees) {
  bool delay_changed = false;
  const size_t C = corners_, S = slots_;
  if (!virt_delay_.empty() &&
      (fixed(p) || netlist_->untimed(p) || clock_pin_[p] != 0 || cut_[p])) {
    // Not timed from its driver now: whatever the tree delay was, it is not
    // this pin's any more.
    for (size_t i = index(p, 0, 0), end = i + S * 2; i < end; ++i) {
      store_virtual_delay(i, std::numeric_limits<float>::quiet_NaN());
    }
  }
  if (fixed(p)) {
    for (size_t s = 0; s < slots_; ++s) {
      for (unsigned t = 0; t < 2; ++t) {
        store(arrival_, index(p, s, t), -inf);
        store(slew_, index(p, s, t), 0.f);
        store(depth_, index(p, s, t), uint16_t{0});
        if (s % corners_ == options_.path_corner) {
          store_predecessor(path_index(p, s / corners_, t), {});
        }
      }
    }
    return delay_changed;
  }
  if (netlist_->untimed(p) || clock_pin_[p] != 0 || cut_[p]) {
    return delay_changed;
  }
  const auto net = netlist_->net_of(p);
  const auto cell = netlist_->cell_of(p);
  const auto type = netlist_->type_of(cell);
  if (type == Cell_types::input_port_type) {
    // Behind a driving cell the launch depends on the load of the port's net,
    // which an edit may have changed.
    if (const auto entry = port_input_[cell];
        entry != no_index &&
        constraints_.inputs[entry].drive_type != no_index &&
        constraints_.inputs[entry].late) {
      const auto g = constraints_.inputs[entry].group;
      for (size_t k = 0; k < C; ++k) {
        for (unsigned t = 0; t < 2; ++t) {
          const auto seed = input_seed(cell, k, t, false);
          store(arrival_, index(p, g * C + k, t), seed.arrival);
          store(slew_, index(p, g * C + k, t), seed.slew);
        }
      }
    }
    return delay_changed;
  }
  if (net == no_index && netlist_->pin_type(p).direction == Direction::input) {
    // A sink with no driver (never connected, or taken off its net by an edit):
    // nothing arrives.
    for (size_t s = 0; s < S; ++s) {
      for (unsigned t = 0; t < 2; ++t) {
        store(arrival_, index(p, s, t), -inf);
        store(slew_, index(p, s, t), 0.f);
        store(depth_, index(p, s, t), uint16_t{0});
        if (s % C == options_.path_corner) {
          store_predecessor(path_index(p, s / C, t), {});
        }
      }
    }
    return delay_changed;
  }
  if (net != no_index && !netlist_->is_driver(p)) {
    const auto driver = netlist_->driver_of(net);
    const bool virt = virtual_net(net);
    for (size_t s = 0; s < S; ++s) {
      const size_t k = s % C;
      const float wd = wire_delay(p, k);
      const auto pi = pi_load(net, k);
      for (unsigned t = 0; t < 2; ++t) {
        const auto from = index(driver, s, t), to = index(p, s, t);
        // An arrival-only wakeup preserves both the tree and its input slew.
        // Direct wire edits, new plans and reconnects force a full wakeup.
        // Delay and output slew already participate in rollback.
        if (virt && reuse_arcs && !std::isnan(virt_delay_[to])) {
          ++tree_work_.reused;
          store(arrival_, to, arrival_[from] + virt_delay_[to]);
          store(depth_, to, depth_[from]);
          continue;
        }
        const auto [d, sl] =
            !virt   ? wire_time(pi, k, slew_[from], wd)
            : trees ? trees->get(*this, net, p, k, t, wd, slew_[from])
                    : virtual_sink(net, p, k, t, slew_[from]);
        if (!virt_delay_.empty()) {
          store_virtual_delay(
              to, virt ? d : std::numeric_limits<float>::quiet_NaN());
        }
        store(arrival_, to, arrival_[from] + d);
        store(slew_, to, sl);
        store(depth_, to, depth_[from]);
        if (k == options_.path_corner) {
          store_predecessor(path_index(p, s / C, t),
                            {driver, static_cast<uint8_t>(t)});
        }
      }
    }
    return delay_changed;
  }
  const auto local = netlist_->local_of(p);
  const auto arcs = types_.arcs_into(type, local);
  if (arcs.empty()) {
    return delay_changed;
  }
  const auto *type_arcs = types_.arcs(type).data();
  // Reduce all arcs before touching the journal. A latch can map several
  // input slots to the same output slot, so accumulate by destination.
  struct Result {
    float arrival = -inf, slew = 0;
    uint16_t depth = 0;
    Predecessor predecessor;
  };
  absl::InlinedVector<Result, 8> results(2 * S);
  const bool open = unconstrained(cell);
  for (size_t s = 0; s < S; ++s) {
    const size_t k = s % C;
    const auto load =
        reuse_arcs ? std::array<float, 2>{} : transition_loads(net, k, false);
    const auto pi = pi_load(net, k);
    for (const auto &arc : arcs) {
      if (!timed_arc(arc) || !(open ? arc.open : arc_enabled(cell, arc))) {
        continue;
      }
      const auto from_pin = netlist_->pin(cell, arc.from);
      if (cut_[from_pin]) {
        continue;
      }
      const auto phase = arc.latch_data
                             ? latch_phase(cell, s / C)
                             : Latch_phase{static_cast<uint32_t>(s / C), 0};
      if (phase.group == no_index) {
        continue;
      }
      const size_t destination = phase.group * C + k;
      const auto combos = combos_of(arc);
      const auto offset =
          cell_base_[cell] +
          (arc_offset_[types_.type(type).first_arc + (&arc - type_arcs)]) * S +
          s * combos.size();
      for (size_t m = 0; m < combos.size(); ++m) {
        const auto in = static_cast<unsigned>(combos[m].in),
                   out = static_cast<unsigned>(combos[m].out);
        const auto from = index(from_pin, s, in);
        auto &result = results[2 * destination + out];
        if (arrival_[from] == -inf ||
            !(open || transition_enabled(cell, arc, in, out))) {
          delay_changed = delay_changed || arc_delay_[offset + m] != 0.f;
          store(arc_delay_, offset + m, 0.f);
          continue;
        }
        const auto delay_table = types_.table(arc, k, 0, out);
        if (delay_table == no_index) {
          continue;
        }
        // If only arrival/depth moved, both lookup arguments and the set
        // of live transitions are unchanged. Still reduce every arc: the
        // winning input, its depth and the predecessor can all change.
        const auto advance = [&](float delay) {
          const float at = arrival_[from] + delay - phase.opening_ps;
          if (at > result.arrival) {
            result.arrival = at;
            result.depth = static_cast<uint16_t>(
                std::min<uint32_t>(depth_[from] + 1, 65535));
            const auto source = arc.latch_data ? (s / C + 1) * 2 + in : in;
            result.predecessor = {from_pin, static_cast<uint8_t>(source)};
          }
        };
        if (reuse_arcs) {
          advance(arc_delay_[offset + m]);
          continue;
        }
        const float input_slew = slew_[from];
        const Pi_load seen{load[out], pi.near_ff, pi.kohm};
        const auto slew_table = types_.table(arc, k, 1, out);
        Arc_sample *sample = nullptr;
        // Full sweeps may run in parallel. Only serial edit sessions use this
        // cache.
        if (journal_on_) {
          const auto hash = delay_table * 0x9e3779b9U ^
                            std::bit_cast<uint32_t>(input_slew) * 0x85ebca6bU ^
                            std::bit_cast<uint32_t>(load[out]) * 0xc2b2ae35U;
          sample = &edit_samples_[(hash ^ (hash >> 16)) &
                                  (edit_samples_.size() - 1)];
        }
        Edge_time time;
        if (sample && sample->delay_table == delay_table &&
            sample->slew_table == slew_table &&
            sample->input_slew == input_slew && sample->load == seen) {
          time = sample->time;
        } else {
          time =
              gate_time(delay_table, slew_table, input_slew, load[out], pi, k);
          if (sample) {
            *sample = {delay_table, slew_table, input_slew, seen, time};
          }
        }
        delay_changed = delay_changed || arc_delay_[offset + m] != time.delay;
        store(arc_delay_, offset + m, time.delay);
        advance(time.delay);
        result.slew = std::max(result.slew, time.slew);
      }
    }
  }
  for (size_t s = 0; s < S; ++s) {
    for (unsigned t = 0; t < 2; ++t) {
      const auto &result = results[2 * s + t];
      const auto to = index(p, s, t);
      store(arrival_, to, result.arrival);
      if (!reuse_arcs) {
        store(slew_, to, result.slew);
      }
      store(depth_, to, result.depth);
      if (s % C == options_.path_corner) {
        store_predecessor(path_index(p, s / C, t), result.predecessor);
      }
    }
  }
  return delay_changed;
}

float Engine::endpoint_budget(size_t e, size_t g, uint32_t clock) const {
  const auto &endpoint = endpoints_[e];
  // The relation between the group and the capture clock, or the one given for
  // this endpoint.
  float relation =
      endpoint.unclocked
          ? inf
          : setup_relation(g, clock == no_index ? endpoint.clock : clock);
  if (const float given = endpoint_override_[e * groups_ + g];
      !std::isnan(given)) {
    relation =
        given == inf || (relation == inf && !endpoint.unclocked) ? inf : given;
  } else if (!constraints_.port_period_ps.empty() &&
             (endpoint.external_output || constraints_.from_port(g))) {
    const auto capture = clock == no_index ? endpoint.clock : clock;
    const auto period = constraints_.clocks[capture].period_ps;
    if (period > 0 &&
        (constraints_.fixed_setup.empty() ||
         !constraints_.fixed_setup[g * constraints_.clocks.size() + capture])) {
      relation *= constraints_.port_period_ps[capture] / period;
    }
  }
  return relation;
}

// The data inputs of the gates in the clock network. Such an input may only
// change while the clock input holds the output still, so it has to arrive
// before the edge that opens the gate and stay until the one that closes it:
// the check a static timer infers, without a margin of its own.
void Engine::find_gate_controls() {
  for (uint32_t cell = 0; cell < netlist_->cells(); ++cell) {
    const auto &shape = types_.type(netlist_->type_of(cell)).clock_shape;
    if (shape.kind != liberty::Clock_cell_kind::gate) {
      continue;
    }
    const auto output = netlist_->pin(cell, shape.output);
    if (clock_pin_[output] == 0) {
      continue;
    }
    size_t clocks = 0, clock_input = 0;
    const auto known = netlist_->discrete_clock_gates().find(output);
    for (size_t i = 0; i < shape.inputs.size(); ++i) {
      const auto pin = netlist_->pin(cell, shape.inputs[i]);
      if (known == netlist_->discrete_clock_gates().end()
              ? clock_pin_[pin] != 0
              : known->second.clock == pin) {
        ++clocks;
        clock_input = i;
      }
    }
    if (clocks != 1) {
      continue; // two clocks meet here: neither is an enable
    }
    const auto clock = netlist_->pin(cell, shape.inputs[clock_input]);
    const uint8_t opens = shape.levels[clock_input] ? 0 : 1;
    const auto domain = edge_clock(clock, opens);
    if (clock_pin_[clock] == 0 || domain == no_index) {
      continue;
    }
    for (const auto input : shape.inputs) {
      const auto pin = netlist_->pin(cell, input);
      if (pin != clock && clock_pin_[pin] == 0 && !excluded_[pin] &&
          !netlist_->untimed(pin)) {
        Endpoint endpoint{.pin = pin, .clock = domain};
        endpoint.gate_clock = clock;
        endpoint.opens = opens;
        endpoints_.push_back(endpoint);
      }
    }
  }
}

std::vector<uint32_t> Engine::capture_pins(uint32_t pin) const {
  std::vector<uint32_t> pins;
  const auto e = endpoint_of(pin);
  if (e == no_endpoint || endpoints_[e].port) {
    return pins;
  }
  if (endpoints_[e].gate_clock != no_index) {
    pins.push_back(endpoints_[e].gate_clock);
    return pins;
  }
  const auto cell = netlist_->cell_of(pin);
  for (const auto &arc :
       types_.arcs_into(netlist_->type_of(cell), netlist_->local_of(pin))) {
    if (const auto clock = netlist_->pin(cell, arc.from);
        arc.kind == Arc_kind::setup && !std::ranges::contains(pins, clock)) {
      pins.push_back(clock);
    }
  }
  return pins;
}

// The closing edge that holds an enable is the one before the opening edge its
// setup is checked against, counted from the launch edge. +inf: not checked,
// also without the phases of the clock.
float Engine::gate_hold_relation(const Endpoint &endpoint, size_t group) const {
  const auto closing = edge_clock(endpoint.gate_clock, endpoint.opens ^ 1u);
  if (closing == no_index || constraints_.nominal_edges_ps.empty() ||
      setup_relation(group, endpoint.clock) == inf ||
      hold_relation(group, closing) == inf) {
    return inf;
  }
  const auto &clock = clock_at(endpoint.gate_clock);
  const float high = clock.high_ps.value_or(clock.period_ps * .5f);
  const bool at_source_fall = endpoint.clock != pin_clock_[endpoint.gate_clock];
  return constraints_.nominal_edges_ps[group * constraints_.clocks.size() +
                                       endpoint.clock] -
         (at_source_fall ? high : clock.period_ps - high);
}

void Engine::refresh_requirement(size_t e) {
  for (size_t slot = 0; slot < slots_; ++slot) {
    for (unsigned t = 0; t < 2; ++t) {
      store(endpoint_required_, (e * slots_ + slot) * 2 + t,
            endpoint_requirement(e, slot, t));
    }
  }
}

// The requirement of one endpoint in a slot (a corner of a launch group) and
// transition: the time to the capture edge less the setup (or the output
// delay), uncertainty and depth margin. +inf: not checked.
float Engine::endpoint_requirement(size_t e, size_t s, unsigned t,
                                   std::vector<Path_point> *path) const {
  const auto &endpoint = endpoints_[e];
  const auto pin = endpoint.pin;
  const auto at = index(pin, s, t);
  const size_t k = s % corners_, g = s / corners_;
  if (arrival_[at] == -inf) {
    return inf;
  }
  const float relation = endpoint_budget(e, g);
  const auto &clock = constraints_.clocks[endpoint.clock];
  const auto cell = netlist_->cell_of(pin);
  float requirement = inf;
  if (endpoint.port) {
    requirement = relation - port_delay_[cell];
  } else if (const auto gate = endpoint.gate_clock; gate != no_index) {
    requirement = relation + clock_edge(gate, k, endpoint.opens, true).arrival;
    if (clock_spread_) {
      requirement += setup_clock_credit(pin, s, t, gate, endpoint.opens, path);
    }
    // An enable launched from the leaves sees the gate above them. One sampled
    // on the branch of the gate moves with it.
    if (options_.predict_gate_insertion &&
        !netlist_->sampled_gate_control(pin)) {
      requirement -= gate_insertion_ps(gate, k, endpoint.opens);
    }
    if (requirement == inf) {
      return inf;
    }
  } else {
    const auto type = netlist_->type_of(cell);
    for (const auto &arc : types_.arcs_into(type, netlist_->local_of(pin))) {
      if (!arc_enabled(cell, arc)) {
        continue;
      }
      if (arc.kind != Arc_kind::setup) {
        continue;
      }
      const auto table = types_.table(arc, k, 2, t);
      if (table == no_index) {
        continue;
      }
      const auto clock_pin = netlist_->pin(cell, arc.from);
      const auto capture = clock_edge(clock_pin, k, arc.falling, true);
      const Query query{0.f, 0.f, capture.slew, slew_[at]};
      const auto domain = edge_clock(clock_pin, arc.falling);
      if (domain == no_index) {
        continue;
      }
      const float budget = endpoint_budget(e, g, domain);
      std::vector<Path_point> points;
      const float credit =
          clock_spread_ ? setup_clock_credit(pin, s, t, clock_pin, arc.falling,
                                             path ? &points : nullptr)
                        : 0;
      const float check = budget - types_.lookup(table, query) +
                          capture.arrival + credit -
                          (options_.predict_gate_insertion
                               ? gate_insertion_ps(clock_pin, k, arc.falling)
                               : 0.f);
      if (check < requirement) {
        requirement = check;
        if (path) {
          *path = std::move(points);
        }
      }
    }
    if (requirement == inf) {
      return inf;
    }
  }
  requirement -= endpoint.unclocked ? 0.f : clock.uncertainty_ps;
  const float margin = options_.depth_margin[k];
  if (margin > 0.f) {
    requirement -=
        margin * arrival_[at] /
        std::sqrt(static_cast<float>(std::max<uint16_t>(depth_[at], 1)));
  }
  return requirement;
}

float Engine::endpoint_seed(size_t e, size_t s, unsigned t) const {
  const float raw = endpoint_required_[(e * slots_ + s) * 2 + t];
  return rebased_
             ? raw - std::min(0.f, clock_wns_[endpoints_[e].clock * corners_ +
                                              s % corners_])
             : raw;
}

void Engine::seed_endpoints(bool rebased, bool refresh) {
  rebased_ = rebased;
  std::fill(required_.begin(), required_.end(), inf);
  if (refresh) {
    endpoint_required_.resize(endpoints_.size() * slots_ * 2);
    setup_credit_seen_.assign(clock_spread_ ? netlist_->pins() : 0, 0);
  }
  for (size_t e = 0; e < endpoints_.size(); ++e) {
    for (size_t s = 0; s < slots_; ++s) {
      for (unsigned t = 0; t < 2; ++t) {
        if (refresh) {
          endpoint_required_[(e * slots_ + s) * 2 + t] =
              endpoint_requirement(e, s, t);
        }
        const float r = endpoint_seed(e, s, t);
        if (r != inf) {
          required_[index(endpoints_[e].pin, s, t)] =
              std::min(required_[index(endpoints_[e].pin, s, t)], r);
        }
      }
    }
  }
}

void Engine::backward() {
  sweep(true, [this](uint32_t p) { recompute_required(p); });
}

// The required time of one pin from what it feeds, which must be current: the
// endpoint requirement if it is one, the sinks of its net less the wire delay,
// the cell outputs it feeds less the arc delay.
void Engine::recompute_required(uint32_t p) {
  if (fixed(p)) {
    for (size_t s = 0; s < slots_; ++s) {
      for (unsigned t = 0; t < 2; ++t) {
        store(required_, index(p, s, t), inf);
      }
    }
    return;
  }
  if (netlist_->untimed(p) || clock_pin_[p] != 0 || cut_[p]) {
    return;
  }
  const size_t C = corners_, S = slots_;
  const auto net = netlist_->net_of(p);
  const auto cell = netlist_->cell_of(p);
  const auto local = netlist_->local_of(p);
  const auto type = netlist_->type_of(cell);
  // The endpoint of this pin, if any.
  const size_t e = endpoint_of(p);
  const auto *type_arcs = types_.arcs(type).data();
  const auto arcs = types_.arcs(type);
  const bool driver = net != no_index && netlist_->is_driver(p);
  const bool open = unconstrained(cell);
  for (size_t s = 0; s < S; ++s) {
    const size_t k = s % C;
    for (unsigned t = 0; t < 2; ++t) {
      float requirement = e == no_endpoint ? inf : endpoint_seed(e, s, t);
      if (driver) {
        for (const auto sink : netlist_->sinks_of(net)) {
          if (netlist_->untimed(sink) || clock_pin_[sink] != 0) {
            continue;
          }
          requirement =
              std::min(requirement,
                       required_[index(sink, s, t)] -
                           net_delay(net, sink, s, t, slew_[index(p, s, t)]));
        }
      }
      for (const auto j : types_.arcs_from(type, local)) {
        const auto &arc = arcs[j];
        if (arc.kind != Arc_kind::combinational ||
            !(open ? arc.open : arc_enabled(cell, arc))) {
          continue;
        }
        const auto phase = arc.latch_data
                               ? latch_phase(cell, s / C)
                               : Latch_phase{static_cast<uint32_t>(s / C), 0};
        if (phase.group == no_index) {
          continue;
        }
        const auto combos = combos_of(arc);
        const auto offset =
            cell_base_[cell] +
            (arc_offset_[types_.type(type).first_arc + (&arc - type_arcs)]) *
                S +
            s * combos.size();
        const auto to_pin = netlist_->pin(cell, arc.to);
        for (size_t m = 0; m < combos.size(); ++m) {
          if (static_cast<unsigned>(combos[m].in) != t ||
              !(open ||
                transition_enabled(cell, arc, combos[m].in, combos[m].out))) {
            continue;
          }
          const auto out_required =
              required_[index(to_pin, phase.group * C + k,
                              static_cast<unsigned>(combos[m].out))];
          if (out_required != inf) {
            requirement =
                std::min(requirement, out_required + phase.opening_ps -
                                          arc_delay_[offset + m]);
          }
        }
      }
      store(required_, index(p, s, t), requirement);
    }
  }
}

void Engine::measure_endpoints() {
  const size_t C = corners_,
               clocks = std::max<size_t>(1, constraints_.clocks.size());
  std::fill(clock_wns_.begin(), clock_wns_.end(), inf);
  slack_all_stale_ = true;
  std::vector<float> corner_wns(C, inf), corner_tns(C, 0.f),
      clock_tns(clocks, 0.f), clock_wns(clocks, inf);
  std::vector<size_t> clock_endpoints(clocks, 0);
  for (size_t e = 0; e < endpoints_.size(); ++e) {
    const auto &endpoint = endpoints_[e];
    float worst = inf;
    endpoint_path_slack_[e] = inf;
    for (size_t k = 0; k < C; ++k) {
      float slack_k = inf;
      for (size_t g = 0; g < groups_; ++g) {
        for (unsigned t = 0; t < 2; ++t) {
          const float arrival = arrival_[index(endpoint.pin, g * C + k, t)];
          const float required = endpoint_seed(e, g * C + k, t);
          if (arrival == -inf || required == inf) {
            continue;
          }
          const float s = required - arrival;
          slack_k = std::min(slack_k, s);
          if (k == options_.path_corner && s < endpoint_path_slack_[e]) {
            endpoint_path_slack_[e] = s;
            endpoint_path_transition_[e] = static_cast<uint8_t>(t);
            endpoint_path_group_[e] = static_cast<uint8_t>(g);
          }
        }
      }
      if (slack_k == inf) {
        continue;
      }
      clock_wns_[endpoint.clock * C + k] =
          std::min(clock_wns_[endpoint.clock * C + k], slack_k);
      if (options_.setup_corners >> k & 1u) {
        worst = std::min(worst, slack_k);
        corner_wns[k] = std::min(corner_wns[k], slack_k);
        corner_tns[k] += std::min(0.f, slack_k);
      }
    }
    endpoint_slack_[e] = worst;
    if (worst != inf) {
      ++clock_endpoints[endpoint.clock];
      clock_wns[endpoint.clock] = std::min(clock_wns[endpoint.clock], worst);
      clock_tns[endpoint.clock] += std::min(0.f, worst);
    }
  }
  // A clock-corner without a timed endpoint rebases nothing.
  for (auto &wns : clock_wns_) {
    if (wns == inf) {
      wns = 0.f;
    }
  }
  report_.clocks.assign(constraints_.clocks.size(), {});
  report_.endpoints = 0;
  report_.wns_ps = inf;
  report_.tns_ps = 0.f;
  for (size_t c = 0; c < constraints_.clocks.size(); ++c) {
    auto &out = report_.clocks[c];
    out.name = constraints_.clocks[c].name;
    out.period_ps = constraints_.clocks[c].period_ps;
    out.endpoints = clock_endpoints[c];
    out.wns_ps = clock_endpoints[c] == 0 ? 0.f : clock_wns[c];
    out.tns_ps = clock_tns[c];
    out.achievable_period_ps = out.period_ps - out.wns_ps;
    report_.endpoints += clock_endpoints[c];
    if (clock_endpoints[c] != 0) {
      report_.wns_ps = std::min(report_.wns_ps, out.wns_ps);
    }
    report_.tns_ps += out.tns_ps;
  }
  if (report_.wns_ps == inf) {
    report_.wns_ps = 0.f;
  }
  report_.corners.assign(C, {});
  for (size_t k = 0; k < C; ++k) {
    report_.corners[k] = {types_.corner_name(k),
                          corner_wns[k] == inf ? 0.f : corner_wns[k],
                          corner_tns[k]};
  }
}

float Engine::setup_budget_ps(uint32_t pin) const {
  const auto e = endpoint_of(pin);
  if (e == no_endpoint) {
    return 0;
  }
  float worst = inf, budget = 0;
  for (size_t slot = 0; slot < slots_; ++slot) {
    if (!(options_.setup_corners >> (slot % corners_) & 1u)) {
      continue;
    }
    for (unsigned t = 0; t < 2; ++t) {
      const auto slack = endpoint_required_[(e * slots_ + slot) * 2 + t] -
                         arrival_[index(pin, slot, t)];
      if (slack < worst) {
        worst = slack;
        budget = endpoint_budget(e, slot / corners_);
      }
    }
  }
  return std::isfinite(budget) && budget > 0 ? budget : 0;
}

Engine::Launches Engine::launches(size_t slot) const {
  Launches late;
  for (auto *side : {&late.ports, &late.registers}) {
    side->assign(netlist_->pins() * 2, -inf);
  }
  std::vector<bool> outside(
      netlist_->cells()); // the pins of a memory are ports for the engine only
  for (const auto &port : netlist_->ports()) {
    outside[port.cell] = port.input && !port.internal;
  }
  const auto corner = slot % corners_;
  for (const auto pin : netlist_->order()) {
    const std::array at{arrival_[index(pin, slot, 0)],
                        arrival_[index(pin, slot, 1)]};
    if (at[0] == -inf && at[1] == -inf) {
      continue;
    }
    const auto cell = netlist_->cell_of(pin), type = netlist_->type_of(cell),
               net = netlist_->net_of(pin);
    const bool start =
        clock_pin_[pin] != 0 || type == Cell_types::input_port_type ||
        (types_.type(type).characterized_latch && netlist_->is_driver(pin));
    if (start) { // what passes a latch starts there again
      auto &side =
          clock_pin_[pin] == 0 && outside[cell] ? late.ports : late.registers;
      std::ranges::copy(at, side.begin() + pin * 2);
      continue;
    }
    if (net != no_index && !netlist_->is_driver(pin)) {
      const auto driver = netlist_->driver_of(net);
      for (unsigned t = 0; t < 2; ++t) {
        const float from = arrival_[index(driver, slot, t)];
        for (auto *side : {&late.ports, &late.registers}) {
          if (const float part = (*side)[driver * 2 + t]; part != -inf) {
            (*side)[pin * 2 + t] = part == from ? at[t] : part + (at[t] - from);
          }
        }
      }
      continue;
    }
    const bool open = unconstrained(cell);
    const auto *base = types_.arcs(type).data();
    for (const auto &arc : types_.arcs_into(type, netlist_->local_of(pin))) {
      const auto from = netlist_->pin(cell, arc.from);
      if (!timed_arc(arc) || !(open ? arc.open : arc_enabled(cell, arc)) ||
          cut_[from]) {
        continue;
      }
      const auto combos = combos_of(arc);
      const auto offset =
          cell_base_[cell] +
          arc_offset_[types_.type(type).first_arc + (&arc - base)] * slots_ +
          slot * combos.size();
      for (size_t i = 0; i < combos.size(); ++i) {
        const auto in = static_cast<unsigned>(combos[i].in),
                   out = static_cast<unsigned>(combos[i].out);
        if (arrival_[index(from, slot, in)] == -inf ||
            !(open || transition_enabled(cell, arc, in, out)) ||
            types_.table(arc, corner, 0, out) == no_index) {
          continue;
        }
        for (auto *side : {&late.ports, &late.registers}) {
          auto &worst = (*side)[pin * 2 + out];
          worst =
              std::max(worst, (*side)[from * 2 + in] + arc_delay_[offset + i]);
        }
      }
    }
  }
  return late;
}

std::vector<float> Engine::needed_periods(std::vector<Path_periods> *paths,
                                          bool full_cycles,
                                          Period_limit *limit) const {
  size_t limiting_endpoint = 0, limiting_slot = 0;
  if (limit) {
    *limit = {};
  }
  if (paths) {
    paths->assign(constraints_.clocks.size(), {});
  }
  std::vector<float> periods(constraints_.clocks.size(), 0.f);
  for (size_t slot = 0; slot < slots_; ++slot) {
    if (!(options_.setup_corners >> (slot % corners_) & 1u)) {
      continue;
    }
    const auto group = slot / corners_;
    // Launch groups of their own already keep the paths of ports apart.
    const auto apart = paths && !constraints_.port_groups
                           ? std::optional(launches(slot))
                           : std::nullopt;
    for (size_t e = 0; e < endpoints_.size(); ++e) {
      const auto clock = endpoints_[e].clock;
      if (std::isfinite(endpoint_override_[e * groups_ + group]) ||
          (!constraints_.fixed_setup.empty() &&
           constraints_.fixed_setup[group * periods.size() + clock])) {
        continue;
      }
      // The time between the edges is a fixed share of the period.
      const auto budget = endpoint_budget(e, group);
      const auto slack = relation_slack(e, slot);
      if (!std::isfinite(budget) || budget <= 0 || !std::isfinite(slack)) {
        continue;
      }
      const bool port =
          endpoints_[e].external_output || constraints_.from_port(group);
      const auto period = port && !constraints_.port_period_ps.empty()
                              ? constraints_.port_period_ps[clock]
                              : constraints_.clocks[clock].period_ps;
      if (full_cycles && budget < .999F * period) {
        continue;
      }
      const auto extend = [&](float &longest, float left) {
        if (std::isfinite(left)) {
          longest = std::max(longest, (budget - left) * (period / budget));
        }
      };
      extend(periods[clock], slack);
      if (limit && periods[clock] > limit->needed_ps) {
        limit->needed_ps = periods[clock];
        limit->target_ps = period;
        limit->budget_ps = budget;
        limit->slack_ps = slack;
        limiting_endpoint = e;
        limiting_slot = slot;
      }
      if (!paths) {
        continue;
      }
      auto &[registers, ports] = (*paths)[clock];
      if (port || !apart) {
        extend(port ? ports : registers, slack);
        continue;
      }
      const auto left = [&](const std::vector<float> &late) {
        const auto by = [&](unsigned t) {
          return endpoint_required_[(e * slots_ + slot) * 2 + t] -
                 late[endpoints_[e].pin * 2 + t];
        };
        return std::min(by(0), by(1));
      };
      extend(ports, left(apart->ports));
      extend(registers, left(apart->registers));
    }
  }
  if (limit && limit->needed_ps > 0 &&
      limiting_slot % corners_ == options_.path_corner) {
    const auto pin = endpoints_[limiting_endpoint].pin;
    const auto base = (limiting_endpoint * slots_ + limiting_slot) * 2;
    const auto slack = [&](unsigned t) {
      return endpoint_required_[base + t] -
             arrival_[index(pin, limiting_slot, t)];
    };
    limit->path =
        trace_path(pin, limiting_slot / corners_, slack(1) < slack(0));
  }
  return periods;
}

struct Engine::Setup_families {
  struct Family {
    float worst = inf;
    std::vector<size_t> endpoints;
  };
  // The slot preserves the launch group and corner. Separate capture budgets
  // before any backward merge.
  std::map<std::tuple<size_t, size_t, float>, Family> families;
  float worst_normalized = 0.f;
};

bool Engine::approximate_families() const {
  return clock_spread_ ||
         std::ranges::any_of(options_.depth_margin,
                             [](float margin) { return margin > 0; });
}

float Engine::relation_slack(size_t e, size_t slot) const {
  const auto slack = [&](unsigned t) {
    return endpoint_required_[(e * slots_ + slot) * 2 + t] -
           arrival_[index(endpoints_[e].pin, slot, t)];
  };
  return std::min(slack(0), slack(1));
}

Engine::Setup_families Engine::setup_families() const {
  Setup_families result;
  auto &[families, worst_normalized] = result;
  for (size_t e = 0; e < endpoints_.size(); ++e) {
    for (size_t slot = 0; slot < slots_; ++slot) {
      if (!(options_.setup_corners >> (slot % corners_) & 1u)) {
        continue;
      }
      const auto budget = endpoint_budget(e, slot / corners_);
      if (!std::isfinite(budget) || budget <= 0) {
        continue;
      }
      const float worst = relation_slack(e, slot);
      if (!std::isfinite(worst)) {
        continue;
      }
      auto &family = families[{slot, endpoints_[e].clock, budget}];
      family.endpoints.push_back(e);
      family.worst = std::min(family.worst, worst);
      worst_normalized = std::min(worst_normalized, worst / budget);
    }
  }

  return result;
}

std::optional<Engine::Setup_window>
Engine::setup_window(double window_percent) const {
  if (!(window_percent > 0 && window_percent <= 100) ||
      approximate_families()) {
    return std::nullopt;
  }
  const auto groups = setup_families();
  if (groups.families.empty()) {
    return std::nullopt;
  }
  Setup_window window;
  std::vector<bool> selected(endpoints_.size());
  for (const auto &[key, family] : groups.families) {
    const auto [slot, capture, budget] = key;
    const auto limit = window_limit(budget, family.worst, window_percent);
    const auto tolerance =
        1e-6 * (double(budget) - std::min(0.f, family.worst));
    window.slack_limit =
        std::max(window.slack_limit, static_cast<float>(limit + tolerance));
    for (const auto e : family.endpoints) {
      if (relation_slack(e, slot) <= limit + tolerance) {
        selected[e] = true;
      }
    }
  }
  for (size_t e = 0; e < endpoints_.size(); ++e) {
    if (selected[e]) {
      window.pins.push_back(endpoints_[e].pin);
    }
  }
  return window;
}

void Engine::rank_targets(const Critical_target_policy& policy) { walk_windows<false>(policy, {}); }

void Engine::criticality_pass() {
  if (options_.critical_targets) {
    rank_targets(*options_.critical_targets);
  } else if (!cell_criticality_.empty()) {
    cell_criticality_.clear();
    pin_criticality_.clear();
    contributing_arcs_.clear();
    timed_combinational_.clear();
    critical_relations_ = 0;
    critical_arc_states_ = 0;
  }
}

std::vector<float> Engine::window_room(double window_percent,
                                       Setup_guards *recovery) {
  std::vector<float> room(netlist_->pins(), inf);
  if (recovery) {
    recovery->least_ps = inf;
    recovery->floor_ps.assign(endpoints_.size() * slots_, -inf);
  }
  walk_windows<true>({.window_percent = window_percent}, room, recovery);
  return room;
}

template <bool Room>
void Engine::walk_windows(const Critical_target_policy &policy,
                          std::span<float> room, Setup_guards *recovery) {
  const auto percent = [](double value) {
    return std::isfinite(value) && value >= 0 && value <= 100;
  };
  if (!percent(policy.window_percent) || !percent(policy.max_cell_percent)) {
    throw std::invalid_argument(
        "critical target percentages must be in [0, 100]");
  }

  const auto [families, worst_normalized] = setup_families();
  std::vector<float> required(netlist_->pins() * 2);
  if constexpr (!Room) {
    critical_arc_states_ = 0;
    contributing_arcs_.clear();
    pin_criticality_.assign(netlist_->pins(), -1.f);
    cell_criticality_.assign(netlist_->cells(), {});
    timed_combinational_.assign(netlist_->cells(), 0);
    critical_relations_ = families.size();
    approximate_criticality_ = approximate_families();
    critical_scratch_bytes_ = required.capacity() * sizeof(float);
    for (const auto &entry : families) {
      critical_scratch_bytes_ +=
          sizeof(entry) + entry.second.endpoints.capacity() * sizeof(size_t);
    }
  }
  const auto order = netlist_->order();
  size_t relation = 0;
  for (const auto &[key, family] : families) {
    ++relation;
    const auto [slot, capture, budget] = key;
    const auto corner = slot % corners_;
    const double limit =
        recovery ? family.worst + std::max(0.f, budget - family.worst) *
                                      policy.window_percent / 100
                 : window_limit(budget, family.worst, policy.window_percent);
    if (recovery) {
      recovery->least_ps =
          std::min(recovery->least_ps, static_cast<float>(limit));
      for (const auto e : family.endpoints) {
        // Protect every late check and every check already in the window.
        recovery->floor_ps[e * slots_ + slot] = std::min(
            relation_slack(e, slot), std::max(0.f, static_cast<float>(limit)));
      }
    }
    // A scale-relative tolerance covers rounding from reassociating float path
    // delays.
    const double tolerance =
        1e-6 * (double(budget) - std::min(0.f, family.worst));
    const auto score = [&](float slack) {
      return window_score(slack, budget,
                          policy.include_violations ? std::max(0., limit)
                                                    : limit,
                          worst_normalized, tolerance);
    };
    std::ranges::fill(required, inf);
    for (const auto e : family.endpoints) {
      for (unsigned t = 0; t < 2; ++t) {
        const auto pin = endpoints_[e].pin;
        if (!cut_[pin] && !netlist_->untimed(pin)) {
          required[pin * 2 + t] =
              endpoint_required_[(e * slots_ + slot) * 2 + t];
        }
      }
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
      const auto pin = *it;
      if (cut_[pin] || netlist_->untimed(pin) ||
          netlist_->pin_type(pin).clock) {
        continue;
      }
      const auto cell = netlist_->cell_of(pin);
      const auto net = netlist_->net_of(pin);
      const auto type = netlist_->type_of(cell);
      const auto active = [&](unsigned t) {
        return std::isfinite(required[pin * 2 + t]) &&
               std::isfinite(arrival_[index(pin, slot, t)]);
      };
      if (!active(0) && !active(1)) {
        continue;
      }
      for (unsigned t = 0; t < 2; ++t) {
        if (active(t)) {
          const float slack =
              required[pin * 2 + t] - arrival_[index(pin, slot, t)];
          if constexpr (Room) {
            room[pin] = std::min(room[pin], slack - static_cast<float>(limit));
          } else {
            pin_criticality_[pin] =
                std::max(pin_criticality_[pin], score(slack));
          }
        }
      }
      if (net != no_index && !netlist_->is_driver(pin)) {
        const auto driver = netlist_->driver_of(net);
        for (unsigned t = 0; t < 2; ++t) {
          if (active(t)) {
            if constexpr (!Room) {
              ++critical_arc_states_;
            }
            const float delay =
                net_delay(net, pin, slot, t, slew_[index(driver, slot, t)]);
            auto &rat = required[driver * 2 + t];
            rat = std::min(rat, required[pin * 2 + t] - delay);
          }
        }
        continue;
      }
      if (clock_pin_[pin] != 0 ||
          types_.type(type)
              .characterized_latch) { // A sequential Q can carry a score, but
                                      // does not propagate back through its
                                      // clock.
        continue;
      }
      const auto *base = types_.arcs(type).data();
      for (const auto &arc : types_.arcs_into(type, netlist_->local_of(pin))) {
        if (!arc_enabled(cell, arc)) {
          continue;
        }
        if (arc.kind != Arc_kind::combinational) {
          continue;
        }
        const auto from = netlist_->pin(cell, arc.from);
        if (cut_[from] || clock_pin_[from] != 0 || netlist_->untimed(from)) {
          continue;
        }
        const auto combos = combos_of(arc);
        const auto offset =
            cell_base_[cell] +
            arc_offset_[types_.type(type).first_arc + (&arc - base)] * slots_ +
            slot * combos.size();
        for (size_t i = 0; i < combos.size(); ++i) {
          const auto in = static_cast<unsigned>(combos[i].in),
                     out = static_cast<unsigned>(combos[i].out);
          const float arrival = arrival_[index(from, slot, in)];
          if (!transition_enabled(cell, arc, in, out) || !active(out) ||
              !std::isfinite(arrival) ||
              types_.table(arc, corner, 0, out) == no_index) {
            continue;
          }
          const float delay = arc_delay_[offset + i];
          const float propagated = required[pin * 2 + out] - delay;
          auto &rat = required[from * 2 + in];
          rat = std::min(rat, propagated);
          if constexpr (Room) {
            continue;
          }
          ++critical_arc_states_;
          timed_combinational_[cell] = 1;
          const float slack = propagated - arrival;
          const float value = score(slack);
          const Critical_arc current{
              value, slack, delay / budget, relation, from, pin, in, out};
          if (policy.record_arcs && value >= 0 &&
              std::abs(arrival + delay - arrival_[index(pin, slot, out)]) <=
                  tolerance) {
            contributing_arcs_.push_back(current);
          }
          auto &best = cell_criticality_[cell];
          if (value >= 0 &&
              (value > best.score ||
               (value == best.score && delay / budget > best.relative_delay))) {
            best = current;
          }
        }
      }
    }
  }
}

void Engine::rank() {
  forward_late();
  seed_endpoints(false, true);
  measure_endpoints();
  seed_endpoints(true);
  backward();
  required_rebased_ = true;
  criticality_pass();
  if (options_.true_slack_in_rank) {
    // A caller that reports slack (a GUI estimate, a comparison across rounds)
    // wants the real one: another backward walk against the true requirements;
    // the criticality above stays the rebased one.
    seed_endpoints(false);
    backward();
    required_rebased_ = false;
  }
  report_.hold_computed = false;
}

void Engine::evaluate() { evaluate_trees(0); }

std::optional<bool> Engine::reorder_evaluated_trees() {
  if (!virt_ordered_ || journal_on_ || rebased_ || !report_.hold_computed || wire_.virtual_choice.empty() || wire_.virtual_order != Tree_order::shield) {
    return std::nullopt;
  }
  if (!order_virtual_trees(true)) {
    return false;
  }
  // The first round changed the plan. Its new loads need the same late
  // walk and remaining rounds as a fresh evaluation with virtual_reorder.
  evaluate_trees(1);
  return true;
}

void Engine::evaluate_trees(unsigned first_round) {
  // rank() without its rebased backward walk: the criticality reads the
  // requirement of each check, and the requirements end against the true ones.
  const auto late = [this] {
    forward_late();
    seed_endpoints(false, true);
    measure_endpoints();
    backward();
    required_rebased_ = false;
  };
  late();
  // The order of the trees asks for slacks: of the balanced ones, or of those
  // to start from. The trees of a plan stay as they are.
  const bool planned = !wire_.virtual_choice.empty();
  constexpr unsigned rounds = 6;
  const bool reorder = first_round || (!virt_ordered_ && (!planned || wire_.virtual_reorder));
  for (unsigned round = first_round; reorder && round < rounds && order_virtual_trees(planned || round != 0); ++round) {
    late();
  }
  virt_ordered_ = true;
  criticality_pass();
  forward_early();
  check_hold();
  check_electrical();
  report_.hold_computed = true;
}

void Engine::trace_worst_setup() {
  if (corners_ < 2 || !report_.endpoints) {
    return;
  }
  // Match the first endpoint and first active corner on ties. The engine
  // retains one predecessor per transition, so a different limiting view
  // needs another walk on the same settled wire model.
  const auto worst = std::ranges::min_element(endpoint_slack_);
  const auto pin = endpoints_[worst - endpoint_slack_.begin()].pin;
  for (size_t k = 0; k < corners_; ++k) {
    const auto edges = edge_slacks(pin, k);
    if (edges.setup_corner && std::ranges::min(edges.setup_ps) == *worst) {
      if (options_.path_corner != k) {
        options_.path_corner = k;
        evaluate();
      }
      return;
    }
  }
}

void Engine::evaluate_edits() {
  settle();
  measure_endpoints();
  forward_early();
  check_hold();
  check_electrical();
  report_.hold_computed = true;
  detailed_edits_ = journal_on_;
}

// The two earliest distinct launch clocks are retained exactly. Any additional
// launch stays in a lower bound and gets no credit in the endpoint comparison.
void Engine::Hold_launch::consider(float &first, uint32_t origin,
                                   float arrival) {
  if (origin == pin && first != inf) {
    first = std::min(first, arrival);
    return;
  }
  if (origin == second_pin && second != inf) {
    second = std::min(second, arrival);
  } else if (arrival < second) {
    others = std::min(others, second);
    second_pin = origin;
    second = arrival;
  } else {
    others = std::min(others, arrival);
    return;
  }
  if (second < first) {
    std::swap(pin, second_pin);
    std::swap(first, second);
  }
}

void Engine::forward_early(bool trace_origins) {
  const size_t h = hold_corner_, G = groups_;
  // The hold walk's state is allocated here, on first use: a caller that only
  // ranks never pays for it.
  early_arrival_.assign(netlist_->pins() * G * 2, inf);
  early_slew_.assign(netlist_->pins() * G * 2, 0.f);
  hold_launch_.assign(
      (clock_spread_ || trace_origins) ? early_arrival_.size() : 0, {});
  early_port_.assign(trace_origins ? early_arrival_.size() : 0,
                     no_index); // a trace only: no timed value reads it
  const auto at = [&](uint32_t pin, size_t g, unsigned t) {
    return (static_cast<size_t>(pin) * G + g) * 2 + t;
  };
  for (const auto &port : netlist_->ports()) {
    const auto pin = netlist_->pin(port.cell, 0);
    if (!port.input || clock_pin_[pin] != 0 || cut_[pin] || fixed(pin)) {
      continue;
    }
    if (const auto entry = port_input_[port.cell];
        entry != no_index && !constraints_.inputs[entry].early) {
      continue;
    }
    const auto g = input_group(port.cell);
    for (unsigned t = 0; t < 2; ++t) {
      const auto seed = input_seed(port.cell, h, t, true);
      early_arrival_[at(pin, g, t)] = seed.arrival;
      early_slew_[at(pin, g, t)] = seed.slew;
      if (!early_port_.empty()) {
        early_port_[at(pin, g, t)] = pin;
      }
    }
  }
  for (uint32_t pin = 0; pin < netlist_->pins(); ++pin) {
    if (clock_pin_[pin] == 2 && !cut_[pin] && !fixed(pin)) {
      const auto rising_group = launch_group(pin, edge_clock(pin, 0));
      if (pin_clock_[pin] < constraints_.falling_clocks.size()) {
        const auto group = launch_group(pin, edge_clock(pin, 1));
        early_arrival_[at(pin, group, 1)] = clock_edge(pin, h, 1, true).arrival;
        if (!hold_launch_.empty()) {
          hold_launch_[at(pin, group, 1)].pin = pin * 2 + 1;
        }
      }
      early_arrival_[at(pin, rising_group, 0)] =
          clock_edge(pin, h, 0, true).arrival;
      if (!hold_launch_.empty()) {
        hold_launch_[at(pin, rising_group, 0)].pin = pin * 2;
      }
      for (size_t g = 0; g < G; ++g) {
        early_slew_[at(pin, g, 0)] = clock_edge(pin, h, 0, true).slew;
        early_slew_[at(pin, g, 1)] = clock_edge(pin, h, 1, true).slew;
      }
    }
  }
  sweep(false, [&](uint32_t p) {
    if (netlist_->untimed(p) || clock_pin_[p] != 0 || cut_[p] || fixed(p)) {
      return;
    }
    const auto net = netlist_->net_of(p);
    if (net != no_index && !netlist_->is_driver(p)) {
      const auto driver = netlist_->driver_of(net);
      float wd = wire_delay(p, h, true);
      if (!wire_.gate_hold_delay_ps.empty()) {
        if (const auto it = wire_.gate_hold_delay_ps.find(p);
            it != wire_.gate_hold_delay_ps.end()) {
          wd = it->second;
        }
      }
      const auto pi = pi_load(net, h, p);
      for (size_t g = 0; g < G; ++g) {
        for (unsigned t = 0; t < 2; ++t) {
          const float slew = early_slew_[at(driver, g, t)];
          const auto [d, sl] = virtual_net(net)
                                   ? virtual_sink(net, p, h, t, slew)
                                   : wire_time(pi, h, slew, wd);
          early_arrival_[at(p, g, t)] = early_arrival_[at(driver, g, t)] + d;
          if (!early_port_.empty()) {
            early_port_[at(p, g, t)] = early_port_[at(driver, g, t)];
          }
          early_slew_[at(p, g, t)] = sl;
          if (!hold_launch_.empty()) {
            auto launch = hold_launch_[at(driver, g, t)];
            launch.second += d;
            launch.others += d;
            hold_launch_[at(p, g, t)] = launch;
          }
        }
      }
      return;
    }
    const auto cell = netlist_->cell_of(p);
    const auto type = netlist_->type_of(cell);
    const auto arcs = types_.arcs_into(type, netlist_->local_of(p));
    if (arcs.empty()) {
      return; // keep primary-input arrival and slew seeds
    }
    const auto load = transition_loads(net, h, true);
    const auto pi = pi_load(net, h);
    for (size_t g = 0; g < G; ++g) {
      for (unsigned t = 0; t < 2; ++t) {
        early_slew_[at(p, g, t)] = inf;
      }
    }
    for (size_t g = 0; g < G; ++g) {
      for (const auto &arc : arcs) {
        if (!arc_enabled(cell, arc)) {
          continue;
        }
        if (!timed_arc(arc)) {
          continue;
        }
        const auto from_pin = netlist_->pin(cell, arc.from);
        if (cut_[from_pin]) {
          continue;
        }
        const auto phase = arc.latch_data
                               ? latch_phase(cell, g, true)
                               : Latch_phase{static_cast<uint32_t>(g), 0};
        if (phase.group == no_index) {
          continue;
        }
        for (const auto &combo : combos_of(arc)) {
          const auto in = static_cast<unsigned>(combo.in),
                     out = static_cast<unsigned>(combo.out);
          if (!transition_enabled(cell, arc, in, out) ||
              early_arrival_[at(from_pin, g, in)] == inf) {
            continue;
          }
          const auto delay_table = types_.table(arc, h, 0, out);
          if (delay_table == no_index) {
            continue;
          }
          const auto [delay, out_slew] =
              gate_time(delay_table, types_.table(arc, h, 1, out),
                        early_slew_[at(from_pin, g, in)], load[out], pi, h);
          auto &best = early_arrival_[at(p, phase.group, out)];
          const float input_arrival =
              early_arrival_[at(from_pin, g, in)] - phase.opening_ps;
          if (arc.latch_data) {
            const auto gate =
                netlist_->pin(cell, types_.type(type).clock_shape.inputs[0]);
            if (!fixed(gate) &&
                input_arrival <
                    clock_edge(gate, h, types_.type(type).clock_shape.polarity,
                               true)
                        .arrival) {
              continue;
            }
          }
          const float candidate = input_arrival + delay;
          if (!hold_launch_.empty()) {
            const auto from = hold_launch_[at(from_pin, g, in)];
            auto &winner = hold_launch_[at(p, phase.group, out)];
            if (!early_port_.empty() && candidate < best) {
              early_port_[at(p, phase.group, out)] =
                  early_port_[at(from_pin, g, in)];
            }
            winner.consider(best, arc.latch_data ? no_index : from.pin,
                            candidate);
            if (from.second != inf) {
              winner.consider(best, from.second_pin,
                              from.second + delay - phase.opening_ps);
            }
            winner.others =
                std::min(winner.others, from.others + delay - phase.opening_ps);
          } else {
            best = std::min(best, candidate);
          }
          auto &slew = early_slew_[at(p, phase.group, out)];
          slew = std::min(slew, out_slew);
        }
      }
    }
    for (size_t g = 0; g < G; ++g) {
      for (unsigned t = 0; t < 2; ++t) {
        if (early_slew_[at(p, g, t)] == inf) {
          early_slew_[at(p, g, t)] = 0;
        }
      }
    }
  });
}

Engine::Edge_slacks Engine::edge_slacks(uint32_t pin, size_t corner) const {
  Edge_slacks result{{inf, inf}, {inf, inf}};
  if (corner >= corners_) {
    return result;
  }
  result.setup_corner = (options_.setup_corners >> corner & 1u) != 0;
  result.hold_corner = corner == hold_corner_ && report_.hold_computed;
  const auto e = endpoint_of(pin);
  if (e == no_endpoint) {
    return result;
  }
  if (result.setup_corner) {
    for (size_t g = 0; g < groups_; ++g) {
      for (unsigned t = 0; t < 2; ++t) {
        const auto at = index(pin, g * corners_ + corner, t);
        if (arrival_[at] != -inf && required_[at] != inf) {
          result.setup_ps[t] =
              std::min(result.setup_ps[t], required_[at] - arrival_[at]);
        }
      }
    }
  }
  if (result.hold_corner) {
    hold_path(e, &result.hold_ps);
  }
  return result;
}

Engine::Hold_path Engine::hold_path(size_t e,
                                    std::array<float, 2> *by_edge) const {
  Hold_path result;
  const auto &endpoint = endpoints_[e];
  const auto capture_clock =
      endpoint.port ? endpoint.hold_clock : endpoint.clock;
  if (capture_clock == no_index) {
    return result;
  }
  const auto pin = endpoint.pin, cell = netlist_->cell_of(pin);
  const auto type = netlist_->type_of(cell);
  const size_t h = hold_corner_;
  const auto consider = [&](float slack, uint32_t launch, uint32_t capture,
                            float first, unsigned t, bool falling) {
    if (by_edge) {
      (*by_edge)[t] = std::min((*by_edge)[t], slack);
    }
    if (slack < result.slack_ps) {
      result = {slack,   launch == no_index ? no_index : launch / 2,
                capture, first,
                t,       falling};
    }
  };
  for (size_t g = 0; g < groups_; ++g) {
    const float relation = hold_relation(g, capture_clock);
    if ((endpoint.port && relation == inf) ||
        endpoint_override_[e * groups_ + g] == inf) {
      continue;
    }
    for (unsigned t = 0; t < 2; ++t) {
      const size_t index = (static_cast<size_t>(pin) * groups_ + g) * 2 + t;
      const auto first = early_arrival_[index];
      if (first == inf) {
        continue;
      }
      const auto *origins =
          hold_launch_.empty() ? nullptr : &hold_launch_[index];
      if (endpoint.port) {
        consider(first - relation + endpoint.output_min_ps,
                 origins ? origins->pin : no_index, no_index, first, t, false);
        continue;
      }
      // One capture edge: its arrival, what the check adds, and the time from
      // the launch edge.
      const auto against = [&](uint32_t clock_pin, unsigned falling,
                               float capture_ps, float check_ps, float budget) {
        const auto credit = [&](uint32_t origin) {
          return origin == no_index
                     ? 0.f
                     : common_clock_credit(origin / 2, clock_pin, h, origin % 2,
                                           falling);
        };
        float adjusted = first;
        uint32_t launch = origins ? origins->pin : no_index;
        if (clock_spread_ && origins) {
          adjusted += credit(launch);
          if (origins->second != inf) {
            const auto second = origins->second + credit(origins->second_pin);
            if (second < adjusted) {
              launch = origins->second_pin;
              adjusted = second;
            }
          }
          if (origins->others < adjusted) {
            launch = no_index;
            adjusted = origins->others;
          }
        }
        const float required = check_ps + capture_ps - (adjusted - first);
        consider(first - required - budget, launch, clock_pin, first, t,
                 falling);
      };
      if (const auto gate = endpoint.gate_clock; gate != no_index) {
        const unsigned closes = endpoint.opens ^ 1u;
        if (const auto budget = gate_hold_relation(endpoint, g);
            budget != inf) {
          against(gate, closes, clock_edge(gate, h, closes, false).arrival, 0,
                  budget);
        }
        continue;
      }
      for (const auto &arc : types_.arcs_into(type, netlist_->local_of(pin))) {
        if (!arc_enabled(cell, arc)) {
          continue;
        }
        if (arc.kind != Arc_kind::hold) {
          continue;
        }
        const auto table = types_.table(arc, h, 2, t);
        if (table == no_index) {
          continue;
        }
        const auto clock_pin = netlist_->pin(cell, arc.from);
        const auto capture = clock_edge(clock_pin, h, arc.falling, false);
        const Query query{0.f, 0.f, capture.slew, early_slew_[index]};
        const auto domain = edge_clock(clock_pin, arc.falling);
        if (domain == no_index) {
          continue;
        }
        const auto budget = hold_relation(g, domain);
        if (budget == inf) {
          continue;
        }
        against(clock_pin, arc.falling, capture.arrival,
                types_.lookup(table, query), budget);
      }
    }
  }
  return result;
}

Engine::Pulse_check Engine::pulse_check(uint32_t pin, size_t corner) const {
  Pulse_check result;
  if (corner >= corners_ || !propagated_clock_sink(pin)) {
    return result;
  }
  const auto &clock = clock_at(pin);
  const float high = clock.high_ps.value_or(clock.period_ps * .5f);
  if (clock.master != no_index || !(high > 0 && high < clock.period_ps)) {
    return result;
  }
  const auto type = netlist_->type_of(netlist_->cell_of(pin));
  const auto *limits =
      types_.pulse_limits(type, netlist_->local_of(pin), corner);
  for (unsigned t = 0; t < 2; ++t) {
    // A rising edge opens high at the sink. An inverted path uses the
    // opposite phase of the primary waveform. Do not wrap a negative
    // width caused by the delays into a spurious extra period.
    const auto open = clock_edge(pin, corner, t, false);
    const auto close = clock_edge(pin, corner, t ^ 1, true);
    if (open.inverted != close.inverted) {
      return result;
    }
    const float phase = (t ^ open.inverted) ? clock.period_ps - high : high;
    result.width_ps[t] = phase + close.arrival - open.arrival;
    if (!std::isfinite(result.width_ps[t]) || !limits || !limits->supported) {
      return result;
    }
    auto &minimum = result.minimum_ps[t];
    minimum = limits->scalar[t];
    for (auto table : limits->tables[t]) {
      const float value =
          types_.lookup(table, {.input_slew = open.slew,
                                .related_slew = open.slew,
                                .constrained_slew = close.slew});
      if (!std::isfinite(value) || value < 0) {
        return result;
      }
      minimum = std::max(minimum.value_or(0), value);
    }
    if (minimum && (!std::isfinite(*minimum) || *minimum < 0)) {
      return result;
    }
  }
  result.supported =
      result.minimum_ps[0].has_value() || result.minimum_ps[1].has_value();
  return result;
}

uint32_t Engine::borrowed_corners(uint32_t cell, const Arc &arc) const {
  if (!arc.borrowed_corners || !arc_enabled(cell, arc)) {
    return 0;
  }
  if ((arc.kind == Arc_kind::setup || arc.kind == Arc_kind::hold) &&
      fixed(netlist_->pin(cell, arc.to))) {
    return 0;
  }
  const auto hold = 1u << hold_corner_;
  const auto active = arc.kind == Arc_kind::setup ? options_.setup_corners
                      : arc.kind == Arc_kind::hold
                          ? hold
                          : options_.setup_corners | hold;
  return arc.borrowed_corners & active;
}

Engine::Gate_checks Engine::gate_checks(uint32_t pin) const {
  Gate_checks result;
  const auto cell = netlist_->cell_of(pin), type = netlist_->type_of(cell);
  uint32_t capture = no_index;
  bool consistent = true;
  // Finite slacks alone can come from unrelated clock pins, opposite
  // edges, or just one characterized data direction.
  std::array<uint32_t, 2> setup{};
  unsigned hold = 0;
  for (const auto &arc : types_.arcs_into(type, netlist_->local_of(pin))) {
    if ((arc.kind != Arc_kind::setup && arc.kind != Arc_kind::hold) ||
        !arc_enabled(cell, arc)) {
      continue;
    }
    const auto ck = netlist_->pin(cell, arc.from);
    consistent &= borrowed_corners(cell, arc) == 0;
    consistent &= (capture == no_index || capture == ck) &&
                  edge_clock(ck, arc.falling) != no_index;
    capture = ck;
    if (arc.kind == Arc_kind::setup) {
      result.setup_edges |= 1u << arc.falling;
      for (size_t k = 0; k < corners_; ++k) {
        if (!(options_.setup_corners >> k & 1u)) {
          continue;
        }
        result.reserve_ps =
            std::max(result.reserve_ps, gate_insertion_ps(ck, k, arc.falling));
        for (unsigned t = 0; t < 2; ++t) {
          if (types_.table(arc, k, 2, t) != no_index) {
            setup[t] |= 1u << k;
          }
        }
      }
    } else {
      result.hold_edges |= 1u << arc.falling;
      for (unsigned t = 0; t < 2; ++t) {
        if (types_.table(arc, hold_corner_, 2, t) != no_index) {
          hold |= 1u << t;
        }
      }
    }
  }
  const auto active = options_.setup_corners & (~0u >> (32 - corners_));
  const auto &master = types_.type(type);
  if (master.clock_gate) {
    // A matching pair on the opening edge does not cover the ICG latch.
    consistent &= result.setup_edges == master.gate_capture_edges &&
                  capture != no_index && netlist_->pin_type(capture).clock;
  }
  // A matching pair of checks on the wrong edge still cannot time the
  // storage that feeds a discrete gate. Inversion changes the source
  // domain, but the checks themselves must use the local capture edge.
  if (netlist_->gating_storage(cell)) {
    const auto &storage = types_.type(type);
    const auto &shape = storage.clock_shape;
    if (netlist_->local_of(pin) == shape.inputs[1]) {
      const auto ck = netlist_->pin(cell, shape.inputs[0]);
      const bool falling = storage.latch ? !shape.polarity : shape.polarity;
      consistent &= capture == ck && clock_pin_[ck] == 2 &&
                    result.setup_edges == (1u << falling) &&
                    (!clock_inverted_[ck] ||
                     pin_clock_[ck] < constraints_.falling_clocks.size());
    }
  }
  result.complete = consistent && std::has_single_bit(result.setup_edges) &&
                    result.setup_edges == result.hold_edges && hold == 3 &&
                    (setup[0] & setup[1]) == active &&
                    std::isfinite(endpoint_setup_slack(pin)) &&
                    std::isfinite(hold_slack(pin));
  return result;
}

Engine::Hold_path Engine::hold_check(uint32_t pin) const {
  const auto e = endpoint_of(pin);
  if (e == no_endpoint || !report_.hold_computed ||
      !std::isfinite(hold_slack(pin))) {
    return {};
  }
  return hold_path(e);
}

Engine::Hold_path Engine::worst_hold_path(uint32_t pin) {
  const auto e = endpoint_of(pin);
  if (e == no_endpoint || hold_slack_.empty() ||
      !std::isfinite(hold_slack_[pin]) || !report_.hold_computed) {
    return {};
  }
  // An unvaried clock needs no CPPR origins for timing. Materialize them once
  // only when a consumer asks for the launch driving this endpoint.
  if (hold_launch_.empty()) {
    forward_early(true);
  }
  return hold_path(e);
}

uint32_t Engine::hold_port_origin(uint32_t pin) {
  if (endpoint_of(pin) == no_endpoint || hold_slack_.empty() ||
      !report_.hold_computed) {
    return no_index;
  }
  if (early_port_.empty() ||
      early_port_.size() !=
          early_arrival_
              .size()) { // none yet, or an edit session resized the walk
    forward_early(true);
  }
  float earliest = inf;
  uint32_t port = no_index;
  for (size_t g = 0; g < groups_; ++g) {
    for (unsigned t = 0; t < 2; ++t) {
      const size_t index = (static_cast<size_t>(pin) * groups_ + g) * 2 + t;
      if (early_arrival_[index] < earliest) {
        earliest = early_arrival_[index];
        port = early_port_[index];
      }
    }
  }
  return port;
}

void Engine::check_hold() {
  hold_slack_.assign(netlist_->pins(), inf);
  std::vector<float> wns(std::max<size_t>(1, constraints_.clocks.size()), inf),
      tns(wns.size(), 0.f);
  for (size_t e = 0; e < endpoints_.size(); ++e) {
    const auto &endpoint = endpoints_[e];
    const auto capture_clock =
        endpoint.port ? endpoint.hold_clock : endpoint.clock;
    const float worst = hold_path(e).slack_ps;
    hold_slack_[endpoint.pin] = worst;
    if (worst != inf) {
      wns[capture_clock] = std::min(wns[capture_clock], worst);
      tns[capture_clock] += std::min(0.f, worst);
    }
  }
  for (size_t c = 0; c < report_.clocks.size(); ++c) {
    report_.clocks[c].hold_wns_ps = wns[c] == inf ? 0.f : wns[c];
    report_.clocks[c].hold_tns_ps = tns[c];
  }
}

// The worst slew and capacitance excess ratios of one pin over the setup
// corners (0: within its limits).
void Engine::electrical_excess(uint32_t p, double &slew_excess,
                               double &cap_excess) const {
  slew_excess = cap_excess = 0;
  const bool clock = clock_pin_[p] != 0;
  if (netlist_->untimed(p) ||
      (clock && !constraints_.clocks[pin_clock_[p]].propagated)) {
    return;
  }
  const auto cell = netlist_->cell_of(p);
  const auto type = netlist_->type_of(cell);
  const auto local = netlist_->local_of(p);
  const float usable = 1 - options_.limit_margin;
  for (size_t k = 0; k < corners_; ++k) {
    if (!(options_.setup_corners >> k & 1u)) {
      continue;
    }
    const float limit = types_.max_transition(type, local, k) * usable;
    if (limit != inf && limit > 0 && clock && clock_index_[p] != no_index) {
      for (unsigned t = 0; t < 2; ++t) {
        const auto &edge =
            clock_late_[(size_t(clock_index_[p]) * corners_ + k) * 2 + t];
        if (std::isfinite(edge.arrival)) {
          slew_excess =
              std::max<double>(slew_excess, (edge.slew - limit) / limit);
        }
      }
    } else if (limit != inf && limit > 0 && !clock) {
      for (size_t g = 0; g < groups_; ++g) {
        for (unsigned t = 0; t < 2; ++t) {
          if (const auto at = index(p, g * corners_ + k, t);
              arrival_[at] != -inf) {
            slew_excess =
                std::max<double>(slew_excess, (slew_[at] - limit) / limit);
          }
        }
      }
    }
    const auto net = netlist_->net_of(p);
    if (net != no_index && netlist_->is_driver(p)) {
      const float cap_limit = types_.max_capacitance(type, local, k) * usable;
      if (cap_limit != inf && cap_limit > 0) {
        const float load =
            clock ? std::ranges::max(transition_loads(net, k, false))
                  : net_load(net, k, false);
        cap_excess =
            std::max<double>(cap_excess, (load - cap_limit) / cap_limit);
      }
    }
  }
}

// How far the driver of a net is over the fanout limit of the design, as a
// ratio (0: within it, or no limit).
double Engine::fanout_excess(uint32_t p) const {
  if (constraints_.max_fanout <= 0 || netlist_->untimed(p) ||
      (clock_pin_[p] && !constraints_.clocks[pin_clock_[p]].propagated)) {
    return 0;
  }
  const auto net = netlist_->net_of(p);
  if (net == no_index || !netlist_->is_driver(p)) {
    return 0;
  }
  const double sinks = static_cast<double>(netlist_->sinks_of(net).size());
  return sinks > constraints_.max_fanout * (1 + 1e-6)
             ? sinks / constraints_.max_fanout - 1
             : 0;
}

Electrical_pin Engine::pin_electrical(uint32_t p) {
  settle_slack();
  return electrical_at(p);
}

Electrical_pin Engine::trial_electrical(uint32_t p) {
  ++edit_work_;
  if (journal_on_ &&
      (cases_dirty_ || !dirty_clocks_.empty() || !fwd_group_.empty() ||
       (!fwd_heap_.empty() && fwd_heap_.front().first <= key_[p]))) {
    propagate(false, key_[p]);
  }
  return electrical_at(p);
}

Electrical_pin Engine::electrical_at(uint32_t p) const {
  double slew_excess, cap_excess;
  electrical_excess(p, slew_excess, cap_excess);
  const double fanout = fanout_excess(p);
  return {
      p,
      static_cast<uint8_t>((slew_excess > 0) + (cap_excess > 0) + (fanout > 0)),
      static_cast<float>((slew_excess > 0 ? slew_excess : 0) +
                         (cap_excess > 0 ? cap_excess : 0) + fanout)};
}

void Engine::check_electrical() {
  report_.slew_violations = 0;
  report_.capacitance_violations = 0;
  report_.fanout_violations = 0;
  report_.electrical_excess = 0;
  electrical_pins_.clear();
  for (uint32_t p = 0; p < netlist_->pins(); ++p) {
    double slew_excess, cap_excess;
    electrical_excess(p, slew_excess, cap_excess);
    if (slew_excess > 0) {
      ++report_.slew_violations;
      report_.electrical_excess += slew_excess;
    }
    if (cap_excess > 0) {
      ++report_.capacitance_violations;
      report_.electrical_excess += cap_excess;
    }
    const double fanout = fanout_excess(p);
    if (fanout > 0) {
      ++report_.fanout_violations;
      report_.electrical_excess += fanout;
    }
    if (slew_excess > 0 || cap_excess > 0 || fanout > 0) {
      electrical_pins_.push_back(
          {p,
           static_cast<uint8_t>((slew_excess > 0) + (cap_excess > 0) +
                                (fanout > 0)),
           static_cast<float>(slew_excess + cap_excess + fanout)});
    }
  }
}

float Engine::slack(uint32_t pin) const {
  float worst = inf;
  for (size_t s = 0; s < slots_; ++s) {
    if (!(options_.setup_corners >> (s % corners_) & 1u)) {
      continue;
    }
    for (unsigned t = 0; t < 2; ++t) {
      const auto at = index(pin, s, t);
      if (arrival_[at] != -inf && required_[at] != inf) {
        worst = std::min(worst, required_[at] - arrival_[at]);
      }
    }
  }
  return worst;
}

float Engine::slack(uint32_t pin, uint32_t &group) const {
  float worst = inf;
  group = 0;
  for (size_t s = 0; s < slots_; ++s) {
    if (!(options_.setup_corners >> (s % corners_) & 1u)) {
      continue;
    }
    for (unsigned t = 0; t < 2; ++t) {
      const auto at = index(pin, s, t);
      if (arrival_[at] != -inf && required_[at] != inf &&
          required_[at] - arrival_[at] < worst) {
        worst = required_[at] - arrival_[at];
        group = static_cast<uint32_t>(s / corners_);
      }
    }
  }
  return worst;
}

std::vector<uint32_t> Engine::endpoint_pins() const {
  std::vector<uint32_t> pins;
  pins.reserve(endpoints_.size());
  for (const auto &endpoint : endpoints_) {
    pins.push_back(endpoint.pin);
  }
  return pins;
}

float Engine::arc_delay(uint32_t cell, uint32_t arc, size_t corner, unsigned in,
                        unsigned out) const {
  const auto type = netlist_->type_of(cell);
  const auto &a = types_.arcs(type)[arc];
  if (!arc_enabled(cell, a) || !transition_enabled(cell, a, in, out)) {
    return std::numeric_limits<float>::quiet_NaN();
  }
  const auto combos = combos_of(a);
  for (size_t m = 0; m < combos.size(); ++m) {
    if (combos[m].in == static_cast<int8_t>(in) &&
        combos[m].out == static_cast<int8_t>(out)) {
      // The delay of the group that reaches the arc (the largest, when several
      // do).
      float delay = 0;
      for (size_t g = 0; g < groups_; ++g) {
        delay = std::max(
            delay,
            arc_delay_[cell_base_[cell] +
                       arc_offset_[types_.type(type).first_arc + arc] * slots_ +
                       (g * corners_ + corner) * combos.size() + m]);
      }
      return delay;
    }
  }
  return std::numeric_limits<float>::quiet_NaN();
}

std::vector<Path_point>
Engine::estimate_path(std::span<const uint32_t> pins) const {
  if (pins.empty() || std::ranges::any_of(pins, [&](uint32_t p) {
        return p >= netlist_->pins() || cut_[p] || netlist_->untimed(p);
      })) {
    return {};
  }
  // Keep transition and launch group consistent. The slew at an intermediate
  // pin can still come from another path, hence this is only an estimate.
  struct Step {
    float at = -std::numeric_limits<float>::infinity();
    unsigned prev = 0;
  };
  std::vector<Path_point> result;
  const auto corner = options_.path_corner;
  for (size_t group = 0; group < groups_; ++group) {
    const auto slot = group * corners_ + corner;
    std::vector<std::array<Step, 2>> path(pins.size());
    for (unsigned t = 0; t < 2; ++t) {
      path.front()[t].at = arrival_[index(pins[0], slot, t)];
    }
    for (size_t i = 1; i < pins.size(); ++i) {
      const auto from = pins[i - 1], pin = pins[i];
      const auto extend = [&](unsigned in, unsigned out, float delay) {
        const auto at = path[i - 1][in].at + delay;
        if (std::isfinite(at) && at > path[i][out].at) {
          path[i][out] = {at, in};
        }
      };
      if (!netlist_->is_driver(pin)) {
        const auto net = netlist_->net_of(pin);
        if (net == no_index || netlist_->driver_of(net) != from) {
          return {};
        }
        for (unsigned t = 0; t < 2; ++t) {
          if (std::isfinite(path[i - 1][t].at)) {
            extend(t, t,
                   net_delay(net, pin, slot, t, slew_[index(from, slot, t)]));
          }
        }
        continue;
      }
      const auto cell = netlist_->cell_of(pin), type = netlist_->type_of(cell);
      if (netlist_->cell_of(from) != cell) {
        return {};
      }
      for (const auto &arc : types_.arcs_into(type, netlist_->local_of(pin))) {
        if (arc.kind != Arc_kind::combinational ||
            arc.from != netlist_->local_of(from) || !arc_enabled(cell, arc)) {
          continue;
        }
        const auto combos = combos_of(arc);
        const auto id =
            types_.type(type).first_arc + (&arc - types_.arcs(type).data());
        const auto offset =
            cell_base_[cell] + arc_offset_[id] * slots_ + slot * combos.size();
        for (size_t k = 0; k < combos.size(); ++k) {
          const auto in = static_cast<unsigned>(combos[k].in),
                     out = static_cast<unsigned>(combos[k].out);
          if (types_.table(arc, corner, 0, out) != no_index &&
              transition_enabled(cell, arc, in, out)) {
            extend(in, out, arc_delay_[offset + k]);
          }
        }
      }
    }
    unsigned t = path.back()[1].at > path.back()[0].at;
    if (!std::isfinite(path.back()[t].at) ||
        (!result.empty() && result.back().arrival_ps >= path.back()[t].at)) {
      continue;
    }
    result.resize(pins.size());
    for (size_t i = pins.size(); i-- > 0;) {
      result[i] = {pins[i], t, path[i][t].at};
      t = path[i][t].prev;
    }
  }
  return result;
}

std::vector<Path_point> Engine::worst_path(uint32_t endpoint) const {
  unsigned transition = 0;
  size_t group = 0;
  const size_t C = corners_;
  if (endpoint == no_index) {
    float worst = inf;
    for (size_t e = 0; e < endpoints_.size(); ++e) {
      if (endpoint_path_slack_[e] < worst) {
        worst = endpoint_path_slack_[e];
        endpoint = endpoints_[e].pin;
        transition = endpoint_path_transition_[e];
        group = endpoint_path_group_[e];
      }
    }
    if (endpoint == no_index) {
      return {};
    }
  } else if (const auto e = endpoint_of(endpoint);
             e != no_endpoint && endpoint_path_slack_[e] != inf) {
    // Not the transition and group that evaluate() noted: an edit since then
    // can make another pair the worst.
    float worst = inf;
    for (size_t g = 0; g < groups_; ++g) {
      for (unsigned t = 0; t < 2; ++t) {
        const auto at = index(endpoint, g * C + options_.path_corner, t);
        if (arrival_[at] != -inf && required_[at] != inf &&
            required_[at] - arrival_[at] < worst) {
          worst = required_[at] - arrival_[at];
          transition = t;
          group = g;
        }
      }
    }
  } else {
    float worst = inf;
    for (size_t g = 0; g < groups_; ++g) {
      for (unsigned t = 0; t < 2; ++t) {
        const auto at = index(endpoint, g * C + options_.path_corner, t);
        if (arrival_[at] != -inf && (worst == inf || -arrival_[at] < worst)) {
          worst = -arrival_[at];
          transition = t;
          group = g;
        }
      }
    }
  }
  return trace_path(endpoint, group, transition);
}

std::vector<Path_point> Engine::trace_path(uint32_t endpoint, size_t group,
                                           unsigned transition) const {
  std::vector<Path_point> path;
  const size_t C = corners_;
  // From the launch to `pin`, through the latches that were open.
  const auto up_to = [&](uint32_t pin, unsigned edge) {
    std::vector<Path_point> points;
    float phase_offset = 0;
    while (pin != no_index && points.size() < netlist_->pins() + 1) {
      points.push_back(
          {pin, edge,
           arrival_[index(pin, group * C + options_.path_corner, edge)] +
               phase_offset});
      const auto &before = predecessor_[path_index(pin, group, edge)];
      if (before.transition >= 2) {
        group = before.transition / 2 - 1;
        phase_offset -= latch_phase(netlist_->cell_of(pin), group).opening_ps;
      }
      pin = before.pin;
      edge = before.transition % 2;
    }
    std::ranges::reverse(points);
    return points;
  };
  if (const auto e = endpoint_of(endpoint);
      clock_spread_ && e != no_endpoint && endpoint_path_slack_[e] != inf) {
    (void)endpoint_requirement(e, group * C + options_.path_corner, transition,
                               &path);
    if (!path.empty()) {
      // The clock credit looks no further back than to the output of a latch.
      // The path does.
      if (const auto first = path.front();
          netlist_->is_driver(first.pin) &&
          types_.type(netlist_->type_of(netlist_->cell_of(first.pin)))
              .characterized_latch) {
        auto before = up_to(first.pin, first.transition);
        before.pop_back();
        path.insert(path.begin(), before.begin(), before.end());
      }
      return path;
    }
  }
  return up_to(endpoint, transition);
}

bool Engine::endpoint_path_covers_worst(uint32_t pin) const {
  auto id = endpoint_of(pin);
  return id != no_endpoint && endpoint_path_slack_[id] == endpoint_slack_[id];
}

std::string Engine::endpoint_clock(uint32_t pin) const {
  auto id = endpoint_of(pin);
  if (id == no_endpoint || endpoints_[id].unclocked ||
      endpoints_[id].clock >= constraints_.clocks.size()) {
    return {};
  }
  return constraints_.clocks[endpoints_[id].clock].name;
}

size_t Engine::bytes() const {
  const auto of = [](const auto &vector) {
    return vector.capacity() *
           sizeof(typename std::decay_t<decltype(vector)>::value_type);
  };
  return of(arrival_) + of(slew_) + of(required_) + of(early_arrival_) + of(early_slew_) + of(hold_slack_) + of(pin_criticality_) + of(cell_criticality_)
         + of(contributing_arcs_) + of(timed_combinational_) + of(hold_launch_) + of(clock_index_) + of(clock_sources_) + of(clock_late_) + of(clock_early_)
         + of(depth_) + of(predecessor_) + of(clock_pin_) + of(pin_clock_) + of(load_) + of(early_load_) + of(edit_samples_) + of(arc_delay_) + of(cell_base_)
         + of(port_input_) + of(electrical_pins_) + of(arc_offset_) + of(case_value_) + of(case_rows_) + of(port_load_) + of(endpoints_) + of(cut_)
         + of(behind_) + of(excluded_) + of(wire_.net_cap_ff) + of(wire_.sink_delay_ps) + of(wire_.sink_slew_ps) + of(wire_.sink_res_kohm)
         + of(wire_.near_cap_ff) + of(wire_.far_res_kohm) + of(wire_.sink_spread_ps) + of(key_) + of(queued_) + of(virt_delay_) + of(virt_stage_)
         + of(direct_behind_) + of(endpoint_required_) + of(setup_credit_seen_);
}

// ---- Edit sessions
// -------------------------------------------------------------------------------------

size_t Engine::endpoint_of(uint32_t pin) const {
  const auto it =
      std::lower_bound(endpoints_.begin(), endpoints_.end(), pin,
                       [](const Endpoint &e, uint32_t p) { return e.pin < p; });
  return it != endpoints_.end() && it->pin == pin
             ? static_cast<size_t>(it - endpoints_.begin())
             : no_endpoint;
}

void Engine::begin_edits() {
  if (journal_on_) {
    return;
  }
  if (rebased_ || endpoint_required_.empty() != endpoints_.empty()) {
    throw std::logic_error("Engine edits need a state left by evaluate()");
  }
  const auto order = netlist_->order();
  key_.assign(netlist_->pins(), unset_key);
  for (size_t i = 0; i < order.size(); ++i) {
    key_[order[i]] = static_cast<uint64_t>(i) << 24;
  }
  queued_.assign(netlist_->pins(), 0);
  endpoint_touched_.assign(endpoints_.size(), 0);
  if (wire_.net_cap_ff.empty()) {
    wire_.net_cap_ff.assign(netlist_->nets() * corners_, 0.f);
  }
  if (wire_.sink_delay_ps.empty()) {
    wire_.sink_delay_ps.assign(netlist_->pins() * corners_, 0.f);
  }
  if (wire_.sink_slew_ps.empty()) {
    wire_.sink_slew_ps.assign(netlist_->pins() * corners_, 0.f);
  }
  // Power of two for direct indexing. Bound storage independently of design
  // size.
  edit_samples_.resize(
      std::bit_ceil(std::clamp<size_t>(arc_delay_.size(), 64, 16384)));
  journal_on_ = true;
}

namespace {
constexpr uint8_t queued_forward = 1;
constexpr uint8_t queued_backward = 2;
constexpr uint8_t refresh_arcs = 4;
} // namespace

void Engine::push_forward(uint32_t pin, bool reuse_arcs) {
  if (stopped_) {
    return;
  }
  // A direct edit or any changed input slew wins over a previous wakeup
  // for arrival alone. Bit 2 is consumed with the forward queue entry.
  if (!reuse_arcs) {
    queued_[pin] |= refresh_arcs;
  }
  if (!(queued_[pin] & queued_forward)) {
    queued_[pin] |= queued_forward;
    if (grouped_) { // its key can still change
      fwd_group_.push_back(pin);
      return;
    }
    fwd_heap_.emplace_back(key_[pin], pin);
    std::push_heap(fwd_heap_.begin(), fwd_heap_.end(), std::greater<>());
  }
}

void Engine::push_backward(uint32_t pin) {
  if (stopped_) {
    return;
  }
  if (!(queued_[pin] & queued_backward)) {
    queued_[pin] |= queued_backward;
    if (grouped_ || defer_required_) {
      bwd_group_.push_back(pin);
      return;
    }
    bwd_heap_.emplace_back(key_[pin], pin);
    std::push_heap(bwd_heap_.begin(), bwd_heap_.end());
  }
}

void Engine::touch_endpoint(uint32_t pin) {
  if (const auto e = endpoint_of(pin);
      e != no_endpoint && !endpoint_touched_[e]) {
    endpoint_touched_[e] = 1;
    touched_endpoints_.push_back(static_cast<uint32_t>(e));
  }
}

// The setup slack of an endpoint over the setup corners and both transitions;
// it is what the report calls the endpoint slack, kept up to date: the own
// check, without the requirements behind a latch.
void Engine::refresh_endpoint(size_t e) {
  float worst = inf;
  for (size_t s = 0; s < slots_; ++s) {
    if (!(options_.setup_corners >> (s % corners_) & 1u)) {
      continue;
    }
    for (unsigned t = 0; t < 2; ++t) {
      const float arrival = arrival_[index(endpoints_[e].pin, s, t)];
      const float required = endpoint_seed(e, s, t);
      if (arrival != -inf && required != inf) {
        worst = std::min(worst, required - arrival);
      }
    }
  }
  store(endpoint_slack_, e, worst);
  stale_slack(e);
}

void Engine::stale_slack(size_t e) {
  const size_t block = e / slack_block;
  if (slack_all_stale_ || block >= slack_is_stale_.size()) {
    slack_all_stale_ = true;
  } else if (!slack_is_stale_[block]) {
    slack_is_stale_[block] = 1;
    slack_stale_.push_back(static_cast<uint32_t>(block));
  }
}

void Engine::total_slack() {
  const size_t blocks =
      (endpoint_slack_.size() + slack_block - 1) / slack_block;
  const auto total = [&](size_t block) {
    double sum = 0, below = 0;
    float worst = inf;
    const size_t end =
        std::min(endpoint_slack_.size(), (block + 1) * slack_block);
    edit_work_ += end - block * slack_block;
    for (size_t e = block * slack_block; e < end; ++e) {
      const float s = endpoint_slack_[e];
      worst = std::min(worst, s);
      if (s < 0) {
        sum += s;
      }
      if (s < slack_limit_) {
        below += static_cast<double>(s) - slack_limit_;
      }
    }
    slack_sum_[block] = sum;
    slack_below_[block] = below;
    slack_min_[block] = worst;
  };
  if (slack_all_stale_ || slack_sum_.size() != blocks) {
    slack_sum_.assign(blocks, 0);
    slack_below_.assign(blocks, 0);
    slack_min_.assign(blocks, inf);
    slack_is_stale_.assign(blocks, 0);
    for (size_t block = 0; block < blocks; ++block) {
      total(block);
    }
    slack_all_stale_ = false;
  } else {
    for (const auto block : slack_stale_) {
      total(block);
      slack_is_stale_[block] = 0;
    }
  }
  slack_stale_.clear();
}

void Engine::settle() { propagate(true); }

void Engine::settle_slack() { propagate(!defer_required_); }

// Without `backward` the pins whose requirement can change stay queued.
void Engine::propagate(bool backward, uint64_t through) {
  if (stopped_) {
    return;
  }
  if (!fwd_group_.empty()) {
    for (const auto pin : fwd_group_) {
      fwd_heap_.emplace_back(key_[pin], pin);
    }
    std::ranges::make_heap(fwd_heap_, std::greater<>());
    fwd_group_.clear();
  }
  // The walk below queues by the final keys.
  struct Ungroup {
    bool &flag;
    const bool was;
    explicit Ungroup(bool &f) : flag(f), was(f) { flag = false; }
    ~Ungroup() { flag = was; }
  } ungroup(grouped_);
  if (cases_dirty_) {
    refresh_cases(true);
  }
  if (!dirty_clocks_.empty() || !fwd_heap_.empty() || !bwd_heap_.empty() ||
      !bwd_group_.empty()) {
    report_.hold_computed = false;
  }
  if (!dirty_clocks_.empty()) {
    propagate_clocks(dirty_clocks_);
    dirty_clocks_.clear();
  }
  if (!journal_on_ || (fwd_heap_.empty() && bwd_heap_.empty() &&
                       bwd_group_.empty() && touched_endpoints_.empty())) {
    return;
  }
  const size_t C = slots_;
  before_.resize(C *
                 6); // arrival, slew, depth of the 2 transitions of every slot
  auto &before = before_;
  Tree_delays trees;
  // Forward: lowest position first; a pin that changes wakes what it feeds.
  while (!fwd_heap_.empty()) {
    // Wakeups are strictly forward. Once the minimum key passes the
    // requested pin, neither its arrival nor its slew can change again.
    if (fwd_heap_.front().first > through) {
      return;
    }
    std::pop_heap(fwd_heap_.begin(), fwd_heap_.end(), std::greater<>());
    const auto [position, p] = fwd_heap_.back();
    fwd_heap_.pop_back();
    ++edit_work_;
    const bool reuse_arcs = !(queued_[p] & refresh_arcs);
    queued_[p] &= queued_backward;
    size_t n = 0;
    for (size_t k = 0; k < C; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        before[n++] = arrival_[index(p, k, t)];
        before[n++] = slew_[index(p, k, t)];
        before[n++] = depth_[index(p, k, t)];
      }
    }
    const bool delay_changed = recompute_arrival(p, reuse_arcs, &trees);
    n = 0;
    bool changed = false;
    bool stable_slew = clock_sources_.empty();
    for (size_t k = 0; k < C; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        const auto at = index(p, k, t);
        const bool same_slew = before[n + 1] == slew_[at];
        stable_slew = stable_slew && same_slew &&
                      ((before[n] == -inf) == (arrival_[at] == -inf));
        changed = changed || before[n] != arrival_[at] || !same_slew ||
                  before[n + 2] != depth_[at];
        n += 3;
      }
    }
    const auto cell = netlist_->cell_of(p);
    const auto local = netlist_->local_of(p);
    if (delay_changed) {
      // The requirement of the pins that feed this one through an arc uses the
      // arc delay.
      for (const auto &link :
           types_.links_into(netlist_->type_of(cell), local)) {
        if (link.combinational) {
          push_backward(netlist_->pin(cell, link.pin));
        }
      }
    }
    // Credit can change even if a competing launch loses in raw arrival.
    // An unchanged pin outside every credit search, however, presents the
    // same deficit to each search that stopped before visiting it. Any
    // change to the arrival or slew at the boundary still wakes the path.
    // New pins, and clock spread introduced by an edit, have no such proof.
    if (!changed && (!clock_spread_ || (p < setup_credit_seen_.size() &&
                                        !setup_credit_seen_[p]))) {
      continue;
    }
    push_backward(p);
    if (const auto e = endpoint_of(p); e != no_endpoint) {
      refresh_requirement(e);
      touch_endpoint(p);
    }
    const auto wake = [&](uint32_t pin, bool reuse = false, unsigned arcs = 1) {
      edit_work_ += arcs;
      if (key_[pin] > position) {
        push_forward(pin, reuse);
      }
    };
    if (const auto net = netlist_->net_of(p);
        net != no_index && netlist_->is_driver(p)) {
      for (const auto sink : netlist_->sinks_of(net)) {
        wake(sink, stable_slew);
      }
    }
    // Also from an output: an adder can derive one from the other.
    const auto type = netlist_->type_of(cell);
    for (const auto &link : types_.links_from(type, local)) {
      if (link.timed) {
        wake(netlist_->pin(cell, link.pin),
             stable_slew && link.combinational == link.timed &&
                 !types_.type(type).latch,
             link.timed);
      }
    }
  }
  for (const auto e : touched_endpoints_) {
    endpoint_touched_[e] = 0;
    refresh_endpoint(e);
  }
  touched_endpoints_.clear();
  if (!backward) {
    return;
  }
  // Backward: highest position first; a pin whose requirement changes wakes
  // what feeds it.
  const auto queue = [&](uint32_t pin) {
    bwd_heap_.emplace_back(key_[pin], pin);
  };
  std::ranges::for_each(bwd_group_, queue);
  bwd_group_.clear();
  std::ranges::make_heap(bwd_heap_);
  while (!bwd_heap_.empty()) {
    std::pop_heap(bwd_heap_.begin(), bwd_heap_.end());
    const auto [position, p] = bwd_heap_.back();
    bwd_heap_.pop_back();
    ++edit_work_;
    queued_[p] &= static_cast<uint8_t>(~queued_backward);
    size_t n = 0;
    for (size_t k = 0; k < C; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        before[n++] = required_[index(p, k, t)];
      }
    }
    recompute_required(p);
    n = 0;
    bool changed = false;
    for (size_t k = 0; k < C; ++k) {
      for (unsigned t = 0; t < 2; ++t) {
        changed = changed || before[n++] != required_[index(p, k, t)];
      }
    }
    if (!changed) {
      continue;
    }
    const auto wake = [&](uint32_t pin, unsigned arcs = 1) {
      edit_work_ += arcs;
      if (key_[pin] < position && !(queued_[pin] & queued_backward)) {
        queued_[pin] |= queued_backward;
        queue(pin);
        std::push_heap(bwd_heap_.begin(), bwd_heap_.end());
      }
    };
    const auto cell = netlist_->cell_of(p);
    const auto local = netlist_->local_of(p);
    if (const auto net = netlist_->net_of(p);
        net != no_index && !netlist_->is_driver(p)) {
      wake(netlist_->driver_of(net));
    }
    for (const auto &link : types_.links_into(netlist_->type_of(cell), local)) {
      if (link.combinational) {
        wake(netlist_->pin(cell, link.pin), link.combinational);
      }
    }
  }
}

float Engine::settled_hold_slack(uint32_t pin) {
  if (endpoint_of(pin) == no_endpoint) {
    return inf;
  }
  settle();
  if (!report_.hold_computed) {
    forward_early();
    check_hold();
    report_.hold_computed = true;
  }
  return hold_slack(pin);
}

size_t Engine::mark() {
  begin_edits();
  settle();
  return journal_.size();
}

bool Engine::preserves_setup(size_t start, double guard,
                             float failing_floor_ps) {
  settle_slack();
  if (!journal_on_ || start > journal_.size()) {
    return false;
  }
  for (size_t i = start; i < journal_.size(); ++i) {
    ++edit_work_;
    const auto &u = journal_[i];
    if (u.kind != Undo_kind::endpoint_slack) {
      continue;
    }
    const auto before = std::bit_cast<float>(static_cast<uint32_t>(u.old_bits));
    const auto now = endpoint_slack_[u.index];
    if (!std::isfinite(before)) {
      continue;
    }
    if (!std::isfinite(now)) {
      return false;
    }
    if (now + 1e-4f >= before) {
      continue;
    }
    if (before < 0 && now + 1e-4f >= failing_floor_ps && failing_floor_ps < 0) {
      continue;
    }
    if (now + 1e-4f < guard * setup_budget_ps(endpoints_[u.index].pin)) {
      return false;
    }
  }
  return true;
}

Engine::Setup_guards Engine::setup_guards(double window_percent,
                                          bool relative) const {
  Setup_guards guards;
  guards.floor_ps.assign(endpoints_.size() * slots_, -inf);
  const auto groups = setup_families();
  for (const auto &[key, family] : groups.families) {
    const auto [slot, capture, budget] = key;
    const float limit = static_cast<float>(
        window_limit(budget, relative ? family.worst : 0.f, window_percent));
    guards.least_ps = std::min(guards.least_ps, limit);
    for (const auto e : family.endpoints) {
      const float slack = relation_slack(e, slot);
      guards.floor_ps[e * slots_ + slot] =
          std::min(slack, slack >= 0 ? std::max(0.f, limit) : limit);
    }
  }
  return guards;
}

bool Engine::preserves_guards(size_t start, const Setup_guards &guards,
                              float yield_ps) {
  settle_slack();
  if (!journal_on_ || start > journal_.size() ||
      guards.floor_ps.size() != endpoints_.size() * slots_) {
    return false;
  }
  for (size_t i = start; i < journal_.size(); ++i) {
    ++edit_work_;
    const auto &u = journal_[i];
    // The merged endpoint slack need not change when a different launch
    // enters its own window. Check both sources of a slot slack change.
    size_t e;
    if (u.kind == Undo_kind::arrival) {
      e = endpoint_of(static_cast<uint32_t>(u.index / 2 / slots_));
      if (e == no_endpoint) {
        continue;
      }
    } else if (u.kind == Undo_kind::endpoint_required) {
      e = u.index / 2 / slots_;
    } else {
      continue;
    }
    const auto slot = u.index / 2 % slots_;
    const float floor = guards.floor_ps[e * slots_ + slot];
    if (std::isfinite(floor)) {
      const float now = relation_slack(e, slot);
      if (!std::isfinite(now) ||
          now + 1e-4f < (floor < 0 ? floor - yield_ps : floor)) {
        return false;
      }
    }
  }
  return true;
}

void Engine::rollback(size_t to) {
  if (!journal_on_) {
    return;
  }
  for (const auto &entry : fwd_heap_) {
    queued_[entry.second] = 0;
  }
  for (const auto &entry : bwd_heap_) {
    queued_[entry.second] = 0;
  }
  fwd_heap_.clear();
  bwd_heap_.clear();
  for (const auto pin : fwd_group_) {
    queued_[pin] = 0;
  }
  for (const auto pin : bwd_group_) {
    queued_[pin] = 0;
  }
  fwd_group_.clear();
  bwd_group_.clear();
  for (const auto e : touched_endpoints_) {
    endpoint_touched_[e] = 0;
  }
  touched_endpoints_.clear();
  const auto bits_to_float = [](uint32_t bits) {
    float v;
    std::memcpy(&v, &bits, sizeof v);
    return v;
  };
  bool restore_cases = false;
  bool clocks_restored = false;
  if (journal_.size() > to) {
    report_.hold_computed = false;
  }
  dirty_clocks_.clear();
  while (journal_.size() > to) {
    const auto u = journal_.back();
    journal_.pop_back();
    switch (u.kind) {
    case Undo_kind::arrival:
      arrival_[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::slew:
      slew_[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::required:
      required_[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::depth:
      depth_[u.index] = static_cast<uint16_t>(u.old_bits);
      break;
    case Undo_kind::predecessor:
      predecessor_[u.index] = {u.old_bits, u.aux};
      break;
    case Undo_kind::arc_delay:
      arc_delay_[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::load:
      load_[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::wire_cap:
      wire_.net_cap_ff[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::wire_delay:
      wire_.sink_delay_ps[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::wire_slew:
      wire_.sink_slew_ps[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::wire_res:
      wire_.sink_res_kohm[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::wire_near:
      wire_.near_cap_ff[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::wire_far:
      wire_.far_res_kohm[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::wire_spread:
      wire_.sink_spread_ps[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::behind:
      behind_[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::endpoint_required:
      endpoint_required_[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::endpoint_slack:
      endpoint_slack_[u.index] = bits_to_float(u.old_bits);
      stale_slack(u.index);
      break;
    case Undo_kind::early_load:
      early_load_[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::virtual_delay:
      virt_delay_[u.index] = bits_to_float(u.old_bits);
      break;
    case Undo_kind::clock_edge:
      (u.aux ? clock_early_ : clock_late_)[u.index] = clock_undo_.back();
      clock_undo_.pop_back();
      clocks_restored = true;
      break;
    case Undo_kind::cell_type:
      restore_cases |= u.aux != 0;
      netlist_->retype(static_cast<uint32_t>(u.index), u.old_bits,
                       true); // the original interface was already checked
      break;
    case Undo_kind::netlist_edit:
      restore_cases |= u.aux != 0;
      netlist_->edit_rollback(u.index);
      break;
    case Undo_kind::virtual_kept:
      virt_kept_[u.index] = static_cast<uint8_t>(u.old_bits);
      break;
    case Undo_kind::grow_cells:
      shrink_cells(u.index, u.old_bits);
      break;
    case Undo_kind::grow_nets:
      shrink_nets(u.index);
      break;
    case Undo_kind::virtual_plan: {
      const auto &old = virtual_undo_.back();
      const size_t net = u.index, C = corners_, stride = virtual_slots;
      wire_.net_virtual[net] = old.options;
      virt_levels_[net] = old.levels;
      virt_isolated_[net] = old.isolated;
      virt_packed_[net] = old.packed;
      virt_buffer_[net] = old.buffer;
      virt_cells_[net] = old.cells;
      virt_branch_[net] = old.branch;
      virt_choice_[net] = old.choice;
      std::ranges::copy(old.stage,
                        virt_stage_.begin() +
                            static_cast<std::ptrdiff_t>(net * C * stride));
      std::ranges::copy(old.direct_behind,
                        direct_behind_.begin() +
                            static_cast<std::ptrdiff_t>(net * C));
      virtual_count_ = old.count;
      virtual_area_ = old.area;
      virtual_undo_.pop_back();
      break;
    }
    case Undo_kind::key:
      key_[u.index] = key_undo_.back();
      key_undo_.pop_back();
      break;
    }
  }
  if (cases_dirty_ || restore_cases) {
    refresh_cases(false);
  }
  if (clocks_restored) {
    refresh_clock_metadata();
  }
  if (detailed_edits_) {
    evaluate_edits();
  }
}

void Engine::squash(size_t from) {
  if (!journal_on_ || from >= journal_.size()) {
    return;
  }
  // The first plain value of every slot takes the slot back. The entries with a
  // side stack or an effect on the netlist stay, all in their order.
  const auto plain = [](Undo_kind kind) {
    switch (kind) {
    case Undo_kind::arrival:
    case Undo_kind::slew:
    case Undo_kind::required:
    case Undo_kind::depth:
    case Undo_kind::predecessor:
    case Undo_kind::arc_delay:
    case Undo_kind::load:
    case Undo_kind::early_load:
    case Undo_kind::wire_cap:
    case Undo_kind::wire_delay:
    case Undo_kind::wire_slew:
    case Undo_kind::wire_res:
    case Undo_kind::wire_near:
    case Undo_kind::wire_far:
    case Undo_kind::wire_spread:
    case Undo_kind::behind:
    case Undo_kind::endpoint_required:
    case Undo_kind::endpoint_slack:
    case Undo_kind::virtual_delay:
      return true;
    default:
      return false;
    }
  };
  absl::flat_hash_set<uint64_t> stored; // kind and slot
  stored.reserve((journal_.size() - from) / 2);
  size_t out = from;
  for (size_t i = from; i < journal_.size(); ++i) {
    const auto &u = journal_[i];
    if (!plain(u.kind) ||
        stored.insert((static_cast<uint64_t>(u.kind) << 56U) | u.index)
            .second) {
      journal_[out++] = u;
    }
  }
  journal_.resize(out);
  if (journal_.capacity() > 4 * journal_.size() + 4096) {
    std::vector<Undo>(journal_).swap(journal_);
  }
}

void Engine::accept_edits() {
  settle();
  journal_.clear();
  clock_undo_.clear();
  virtual_undo_.clear();
  key_undo_.clear();
}

void Engine::end_edits() {
  rollback(0);
  journal_on_ = false;
  detailed_edits_ = false;
  journal_.clear();
  journal_.shrink_to_fit();
}

void Engine::push_wire(uint32_t net) {
  if (behind_.empty()) {
    return;
  }
  bool estimated = false;
  for (const auto sink : netlist_->sinks_of(net)) {
    if (sink < wire_.sink_res_kohm.size() && wire_.sink_res_kohm[sink] > 0) {
      push_forward(sink);
      estimated = true;
    }
  }
  if (estimated) {
    push_backward(netlist_->driver_of(net));
  }
}

void Engine::resize_cell(uint32_t cell, uint32_t type, bool allow_unary_flip) {
  begin_group();
  const auto old = netlist_->type_of(cell);
  if (old == type) {
    return;
  }
  netlist_->retype(
      cell, type, allow_unary_flip); // throws, unchanged, for another interface
  const auto rows = cell < case_rows_.size() ? case_rows_[cell] : ~uint64_t{0};
  // Another strength of the same function fixes the same pins: the case
  // values of the design stand, and a sizing trial pays for no rebuild.
  const auto same_logic = [&] {
    const auto &a = types_.type(old), &b = types_.type(type);
    if (a.pin_count != b.pin_count || a.logic_inputs != b.logic_inputs ||
        a.constant_outputs != b.constant_outputs) {
      return false;
    }
    for (uint32_t local = 0; local < a.pin_count; ++local) {
      if (types_.pin(old, local).function != types_.pin(type, local).function) {
        return false;
      }
    }
    return true;
  };
  const bool cases =
      (rows != ~uint64_t{0} || !types_.type(old).constant_outputs.empty() ||
       !types_.type(type).constant_outputs.empty()) &&
      !same_logic();
  cases_dirty_ = cases_dirty_ || cases;
  journal_.push_back(
      {Undo_kind::cell_type, static_cast<uint8_t>(cases), old, cell});
  const auto first = netlist_->first_pin(cell);
  const auto count = types_.type(type).pin_count;
  for (uint32_t local = 0; local < count; ++local) {
    const auto pin = first + local;
    dirty_clock(pin);
    push_backward(pin); // its arcs and checks are other tables now
    if (!types_.arcs_into(type, local).empty()) {
      push_forward(pin);
    }
    if (const auto e = endpoint_of(pin); e != no_endpoint) {
      refresh_requirement(e);
      touch_endpoint(pin);
    }
    // An input pin has another capacitance: the net that drives it has another
    // load.
    const auto net = netlist_->net_of(pin);
    if (net != no_index && !netlist_->is_driver(pin)) {
      const bool changed = compute_net_load(net);
      if (changed || !clock_sources_.empty()) {
        dirty_clock(netlist_->driver_of(net));
        push_forward(netlist_->driver_of(net));
      }
      if (changed) {
        push_wire(net);
      }
    }
    if (replan_edits_ && net != no_index) {
      replan_tree(net);
      if (const auto source = netlist_->driver_of(net); source != no_index) {
        push_forward(source);
      }
    }
  }
}

void Engine::store_resistance(std::span<const uint32_t> sinks,
                              std::span<const float> res_kohm) {
  if (wire_.sink_res_kohm.empty()) {
    if (std::ranges::all_of(res_kohm, [](float r) { return r == 0; })) {
      return;
    }
    throw std::logic_error(
        "Engine: an edit cannot bring the first estimated wire");
  }
  for (size_t i = 0; i < sinks.size(); ++i) {
    store(wire_.sink_res_kohm, sinks[i], res_kohm.empty() ? 0.f : res_kohm[i]);
  }
}

// A model without solved wires takes none from an edit: the driver of every net
// sees the whole load.
void Engine::store_solved(uint32_t net, std::span<const uint32_t> sinks,
                          const Solved_wire &solved) {
  const size_t C = corners_;
  if ((!solved.near_cap_ff.empty() && solved.near_cap_ff.size() != C) ||
      solved.far_res_kohm.size() != solved.near_cap_ff.size() ||
      (!solved.spread_ps.empty() &&
       solved.spread_ps.size() != sinks.size() * C)) {
    throw std::invalid_argument(
        "Engine: the solution of a wire does not match the corners and sinks");
  }
  for (size_t k = 0; !wire_.far_res_kohm.empty() && k < C; ++k) {
    store(wire_.near_cap_ff, net * C + k,
          solved.near_cap_ff.empty() ? 0.f : solved.near_cap_ff[k]);
    store(wire_.far_res_kohm, net * C + k,
          solved.far_res_kohm.empty() ? 0.f : solved.far_res_kohm[k]);
  }
  for (size_t i = 0; !wire_.sink_spread_ps.empty() && i < sinks.size() * C;
       ++i) {
    store(wire_.sink_spread_ps, static_cast<size_t>(sinks[i / C]) * C + i % C,
          solved.spread_ps.empty() ? 0.f : solved.spread_ps[i]);
  }
}

void Engine::set_net_wire(uint32_t net, std::span<const float> cap_ff,
                          std::span<const uint32_t> sink_pins,
                          std::span<const float> delay_ps,
                          std::span<const float> slew_ps,
                          std::span<const float> res_kohm,
                          const Solved_wire &solved) {
  begin_group();
  const size_t C = corners_;
  if (cap_ff.size() != C || delay_ps.size() != sink_pins.size() * C ||
      slew_ps.size() != sink_pins.size() * C ||
      (!res_kohm.empty() && res_kohm.size() != sink_pins.size())) {
    throw std::invalid_argument(
        "Engine::set_net_wire: sizes do not match the corners and pins");
  }
  for (size_t k = 0; k < C; ++k) {
    store(wire_.net_cap_ff, net * C + k, cap_ff[k]);
  }
  store_resistance(sink_pins, res_kohm);
  store_solved(net, sink_pins, solved);
  if (compute_net_load(net)) {
    push_wire(net);
  }
  dirty_clock(netlist_->driver_of(net));
  push_forward(netlist_->driver_of(net));
  push_backward(netlist_->driver_of(net));
  for (size_t i = 0; i < sink_pins.size(); ++i) {
    const auto pin = sink_pins[i];
    for (size_t k = 0; k < C; ++k) {
      store(wire_.sink_delay_ps, static_cast<size_t>(pin) * C + k,
            delay_ps[i * C + k]);
      store(wire_.sink_slew_ps, static_cast<size_t>(pin) * C + k,
            slew_ps[i * C + k]);
    }
    push_forward(pin);
  }
  if (replan_edits_) {
    replan_tree(net);
  }
}

float Engine::wns() {
  settle_slack();
  total_slack();
  edit_work_ += slack_min_.size();
  float worst = inf;
  for (const auto s : slack_min_) {
    worst = std::min(worst, s);
  }
  return worst;
}

float Engine::critical_path_ps() {
  settle_slack();
  edit_work_ += endpoint_slack_.size();
  const auto worst = std::ranges::min_element(endpoint_slack_);
  if (worst == endpoint_slack_.end() || *worst == inf) {
    return 0;
  }
  const auto pin =
      endpoints_[static_cast<size_t>(worst - endpoint_slack_.begin())].pin;
  return critical_path_delay(setup_budget_ps(pin), *worst);
}

float Engine::tns() {
  settle_slack();
  total_slack();
  edit_work_ += slack_sum_.size();
  // Double accumulation keeps the float result independent of endpoint
  // order: two bindings of the same netlist must report the same TNS.
  double sum = 0;
  for (const auto s : slack_sum_) {
    sum += s;
  }
  return static_cast<float>(sum);
}

float Engine::tns_below(float limit_ps) {
  settle_slack();
  if (limit_ps != slack_limit_) {
    slack_limit_ = limit_ps;
    slack_all_stale_ = true;
  }
  total_slack();
  edit_work_ += slack_below_.size();
  double sum = 0;
  for (const auto s : slack_below_) {
    sum += s;
  }
  return static_cast<float>(sum);
}

std::vector<std::pair<uint32_t, float>>
Engine::failing_endpoints(float below_ps) {
  settle_slack();
  std::vector<std::pair<uint32_t, float>> out;
  for (size_t e = 0; e < endpoints_.size(); ++e) {
    if (endpoint_slack_[e] < below_ps) {
      out.emplace_back(endpoints_[e].pin, endpoint_slack_[e]);
    }
  }
  std::ranges::sort(out, [](const auto &a, const auto &b) {
    return a.second != b.second ? a.second < b.second : a.first < b.first;
  });
  return out;
}

uint32_t Engine::add_cell(uint32_t type) {
  begin_group();
  const auto &t = types_.type(type);
  if (t.sequential || t.latch || t.memory || t.clock_gate || type < 2) {
    throw std::invalid_argument(
        "Engine::add_cell: only combinational cells can be added");
  }
  const size_t cells = netlist_->cells(), pins = netlist_->pins();
  cases_dirty_ = cases_dirty_ || !t.constant_outputs.empty();
  journal_.push_back({Undo_kind::netlist_edit,
                      static_cast<uint8_t>(cases_dirty_), 0,
                      netlist_->edit_mark()});
  const auto cell = netlist_->append_cell(type);
  const size_t n = t.pin_count, C = corners_;
  journal_.push_back(
      {Undo_kind::grow_cells, 0, static_cast<uint32_t>(pins), cells});
  const size_t S = slots_, G = groups_;
  arrival_.resize((pins + n) * S * 2, -inf);
  if (!virt_delay_.empty()) {
    virt_delay_.resize((pins + n) * S * 2,
                       std::numeric_limits<float>::quiet_NaN());
  }
  slew_.resize((pins + n) * S * 2, 0.f);
  required_.resize((pins + n) * S * 2, inf);
  depth_.resize((pins + n) * S * 2, 0);
  predecessor_.resize((pins + n) * G * 2);
  clock_pin_.resize(pins + n, 0);
  pin_clock_.resize(pins + n, 0);
  clock_inverted_.resize(pins + n, 0);
  cut_.resize(pins + n, 0);
  excluded_.resize(pins + n, 0);
  queued_.resize(pins + n, 0);
  key_.resize(pins + n, unset_key);
  if (!hold_slack_.empty()) {
    hold_slack_.resize(pins + n, inf);
  }
  if (!early_arrival_.empty()) {
    early_arrival_.resize((pins + n) * G * 2, inf);
    early_slew_.resize((pins + n) * G * 2, 0.f);
  }
  wire_.sink_delay_ps.resize((pins + n) * C, 0.f);
  wire_.sink_slew_ps.resize((pins + n) * C, 0.f);
  if (!wire_.sink_res_kohm.empty()) {
    wire_.sink_res_kohm.resize(pins + n, 0.f);
  }
  if (!wire_.sink_spread_ps.empty()) {
    wire_.sink_spread_ps.resize((pins + n) * C, 0.f);
  }
  port_load_.push_back(0.f);
  port_delay_.push_back(0.f);
  port_input_.push_back(no_index);
  arc_delay_.resize(cell_base_.back() + type_block_[type] * S, 0.f);
  cell_base_.push_back(static_cast<uint32_t>(arc_delay_.size()));
  return cell;
}

void Engine::shrink_cells(size_t cells, uint32_t pins) {
  const size_t C = corners_, S = slots_, G = groups_;
  arrival_.resize(static_cast<size_t>(pins) * S * 2);
  if (!virt_delay_.empty()) {
    virt_delay_.resize(static_cast<size_t>(pins) * S * 2);
  }
  slew_.resize(static_cast<size_t>(pins) * S * 2);
  required_.resize(static_cast<size_t>(pins) * S * 2);
  depth_.resize(static_cast<size_t>(pins) * S * 2);
  predecessor_.resize(static_cast<size_t>(pins) * G * 2);
  clock_pin_.resize(pins);
  pin_clock_.resize(pins);
  clock_inverted_.resize(pins);
  cut_.resize(pins);
  excluded_.resize(pins);
  queued_.resize(pins);
  key_.resize(pins);
  if (!hold_slack_.empty()) {
    hold_slack_.resize(pins);
  }
  if (!early_arrival_.empty()) {
    early_arrival_.resize(static_cast<size_t>(pins) * G * 2);
    early_slew_.resize(static_cast<size_t>(pins) * G * 2);
  }
  wire_.sink_delay_ps.resize(static_cast<size_t>(pins) * C);
  wire_.sink_slew_ps.resize(static_cast<size_t>(pins) * C);
  if (!wire_.sink_res_kohm.empty()) {
    wire_.sink_res_kohm.resize(pins);
  }
  if (!wire_.sink_spread_ps.empty()) {
    wire_.sink_spread_ps.resize(static_cast<size_t>(pins) * C);
  }
  port_load_.resize(cells);
  port_delay_.resize(cells);
  port_input_.resize(cells);
  cell_base_.resize(cells + 1);
  arc_delay_.resize(cell_base_.back());
}

void Engine::shrink_nets(size_t nets) {
  load_.resize(nets * corners_);
  if (!behind_.empty()) {
    behind_.resize(nets * corners_);
  }
  early_load_.resize(nets);
  wire_.net_cap_ff.resize(nets * corners_);
  resize_solved(nets);
  if (!virt_levels_.empty()) {
    grow_virtual(nets);
  }
}

void Engine::resize_solved(size_t nets) {
  if (!wire_.far_res_kohm.empty()) {
    wire_.near_cap_ff.resize(nets * corners_, 0.f);
    wire_.far_res_kohm.resize(nets * corners_, 0.f);
  }
}

// The tree arrays of every net, for nets added (direct) or taken back.
void Engine::grow_virtual(size_t nets) {
  wire_.net_virtual.resize(nets);
  virt_levels_.resize(nets, 0);
  virt_buffer_.resize(nets, no_index);
  virt_isolated_.resize(nets, 0);
  virt_packed_.resize(nets, 0);
  virt_cells_.resize(nets, 0);
  virt_branch_.resize(nets, 0);
  virt_choice_.resize(nets);
  virt_stage_.resize(nets * corners_ * virtual_slots);
  direct_behind_.resize(nets * corners_, 0.f);
}

void Engine::save_virtual(uint32_t net) {
  const size_t C = corners_, stride = virtual_slots;
  const auto stage =
      virt_stage_.begin() + static_cast<std::ptrdiff_t>(net * C * stride);
  const auto direct =
      direct_behind_.begin() + static_cast<std::ptrdiff_t>(net * C);
  virtual_undo_.push_back(
      {wire_.net_virtual[net],
       virt_levels_[net],
       virt_isolated_[net],
       virt_packed_[net],
       virt_choice_[net],
       virt_buffer_[net],
       virt_cells_[net],
       virt_branch_[net],
       {stage, stage + static_cast<std::ptrdiff_t>(C * stride)},
       {direct, direct + static_cast<std::ptrdiff_t>(C)},
       virtual_count_,
       virtual_area_});
  journal_.push_back({Undo_kind::virtual_plan, 0, 0, net});
}

// The tree of one edited net from its sinks and wire now.
void Engine::replan_tree(uint32_t net) {
  if (virt_levels_.empty() || net >= wire_.net_virtual.size() ||
      wire_.net_virtual[net].buffer_type == no_index) {
    return;
  }
  const bool was = virtual_net(net);
  save_virtual(net);
  if (virt_cells_[net]) {
    virtual_count_ -= virt_cells_[net];
    virtual_area_ -= static_cast<double>(virt_cells_[net]) *
                     types_.type(virt_buffer_[net]).area;
  }
  virt_levels_[net] = 0;
  virt_cells_[net] = 0;
  compute_net_load(net);
  keep_direct(net);
  plan_virtual_tree(net, keeps_tree(net), virt_choice_[net].spare_ps);
  if (virtual_net(net)) {
    virtual_count_ += virt_cells_[net];
    virtual_area_ += static_cast<double>(virt_cells_[net]) *
                     types_.type(virt_buffer_[net]).area;
    compute_net_load(net);
  }
  if (was ||
      virtual_net(
          net)) { // every sink reads the tree, and the driver sees its load
    for (const auto sink : netlist_->sinks_of(net)) {
      push_forward(sink);
    }
    push_forward(netlist_->driver_of(net));
    push_backward(netlist_->driver_of(net));
  }
}

void Engine::inherit_tree(uint32_t net, uint32_t from, bool choice) {
  if (virt_levels_.empty() || from >= wire_.net_virtual.size() ||
      net >= wire_.net_virtual.size()) {
    return;
  }
  begin_group();
  save_virtual(net);
  wire_.net_virtual[net] = wire_.net_virtual[from];
  if (choice) {
    virt_choice_[net] = virt_choice_[from];
  }
  replan_tree(net);
}

void Engine::keep_on_driver(uint32_t sink) {
  if (virt_levels_.empty()) {
    return;
  }
  begin_group();
  if (virt_kept_.size() <= sink) {
    virt_kept_.resize(netlist_->pins(), 0);
  }
  journal_.push_back({Undo_kind::virtual_kept, 0, virt_kept_[sink], sink});
  virt_kept_[sink] = 1;
}

uint32_t Engine::set_net(uint32_t driver, std::span<const uint32_t> sinks,
                         std::span<const float> cap_ff,
                         std::span<const float> delay_ps,
                         std::span<const float> slew_ps,
                         std::span<const float> res_kohm,
                         const Solved_wire &solved) {
  begin_group();
  const size_t C = corners_;
  if (cap_ff.size() != C || delay_ps.size() != sinks.size() * C ||
      slew_ps.size() != sinks.size() * C ||
      (!res_kohm.empty() && res_kohm.size() != sinks.size())) {
    throw std::invalid_argument(
        "Engine::set_net: sizes do not match the corners and sinks");
  }
  if (const auto net = netlist_->net_of(driver);
      net != no_index && netlist_->is_driver(driver)) {
    auto existing = netlist_->sinks_of(net);
    if (existing.size() == sinks.size()) {
      bool same = std::ranges::equal(existing, sinks);
      if (!same) {
        std::vector<uint32_t> before(existing.begin(), existing.end()),
            after(sinks.begin(), sinks.end());
        std::ranges::sort(before);
        std::ranges::sort(after);
        same = before == after;
      }
      if (same) {
        set_net_wire(net, cap_ff, sinks, delay_ps, slew_ps, res_kohm, solved);
        return net;
      }
    }
  }
  if (key_[driver] == unset_key) {
    throw std::domain_error(
        "Engine::set_net: connect the inputs of a new cell before its output");
  }
  // Keys first, so that a refusal changes nothing. The pins of a new cell go
  // between the driver and what followed it. Behind a driver without readers
  // that is unknown, and they stay close to it: a chain of new cells then comes
  // before what the first of them was put before.
  const uint64_t lo = key_[driver];
  const auto old_net = netlist_->net_of(driver);
  const bool followed =
      old_net != no_index && !netlist_->sinks_of(old_net).empty();
  uint64_t hi = lo + (uint64_t{1} << (followed ? 24 : 16));
  if (followed) {
    for (const auto sink : netlist_->sinks_of(old_net)) {
      if (key_[sink] != unset_key && key_[sink] > lo) {
        hi = std::min(hi, key_[sink]);
      }
    }
  }
  // A combinational cell that drives nothing (a new cell whose inputs are still
  // being connected) moves behind this driver as a whole: its other inputs stay
  // behind their own drivers and nothing reads its outputs. It takes a small
  // part of the room, so that a chain of new cells stays before what the first
  // of them was put before.
  const auto move_idle_cell = [&](uint32_t sink) {
    const auto cell = netlist_->cell_of(sink);
    const auto id = netlist_->type_of(cell);
    const auto &type = types_.type(id);
    if (id < 2 || type.sequential || type.latch || type.memory ||
        type.clock_gate || type.untimed()) {
      return false;
    }
    const auto first = netlist_->first_pin(cell);
    std::vector<uint32_t> pins, outputs;
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      const auto pin = first + local;
      const auto net = netlist_->net_of(pin);
      if (netlist_->pin_type(pin).direction == Direction::input) {
        if (pin != sink && net != no_index &&
            key_[netlist_->driver_of(net)] >= lo) {
          return false; // another input would come before its own driver
        }
        pins.push_back(pin);
      } else if (net != no_index && !netlist_->sinks_of(net).empty()) {
        return false;
      } else {
        outputs.push_back(pin);
      }
    }
    pins.insert(pins.end(), outputs.begin(), outputs.end());
    const uint64_t step =
        std::min<uint64_t>(hi - lo, uint64_t{1} << 16) / (pins.size() + 1);
    if (step < 1) {
      return false;
    }
    for (size_t j = 0; j < pins.size(); ++j) {
      set_key(pins[j], lo + (j + 1) * step);
    }
    return true;
  };
  for (const auto sink : sinks) {
    if (key_[sink] == unset_key) {
      const auto cell = netlist_->cell_of(sink);
      const auto first = netlist_->first_pin(cell);
      const auto count = types_.type(netlist_->type_of(cell)).pin_count;
      std::vector<uint32_t> unset;
      for (uint32_t local = 0; local < count; ++local) {
        if (key_[first + local] == unset_key &&
            netlist_->pin_type(first + local).direction == Direction::input) {
          unset.push_back(first + local);
        }
      }
      for (uint32_t local = 0; local < count; ++local) {
        if (key_[first + local] == unset_key &&
            netlist_->pin_type(first + local).direction != Direction::input) {
          unset.push_back(first + local);
        }
      }
      uint64_t from = lo;
      uint64_t step = (hi - lo) / (unset.size() + 1);
      if (step < 1) {
        // No room before the nearest reader of this driver (a reader moved
        // right behind it, or the cells added here before): the first room that
        // is wide enough between its later readers. Any place behind the driver
        // is a valid one for the inputs; what the new cell drives is checked
        // when its output is connected.
        const uint64_t room = uint64_t{1} << 24;
        std::vector<uint64_t> later;
        if (followed) {
          for (const auto reader : netlist_->sinks_of(old_net)) {
            if (key_[reader] != unset_key && key_[reader] > lo &&
                key_[reader] - lo < room) {
              later.push_back(key_[reader]);
            }
          }
        }
        std::ranges::sort(later);
        later.push_back(lo + room);
        for (size_t g = 0; g + 1 < later.size() && step < 1; ++g) {
          from = later[g];
          step = (later[g + 1] - later[g]) / (unset.size() + 1);
        }
      }
      if (step < 1) {
        throw std::domain_error(
            "Engine::set_net: no room in the order for a new cell");
      }
      for (size_t j = 0; j < unset.size(); ++j) {
        set_key(unset[j], from + (j + 1) * step);
      }
    }
    if (key_[sink] <= lo) {
      // A pin that comes before its new driver moves right behind it when
      // everything it reaches inside its cell comes later still: two inputs of
      // one cell that trade nets, each driver being before the cell's outputs.
      const auto cell = netlist_->cell_of(sink);
      const auto local = netlist_->local_of(sink);
      uint64_t next = ~uint64_t{0};
      if (!types_.type(netlist_->type_of(cell)).untimed()) {
        for (const auto &arc : types_.arcs(netlist_->type_of(cell))) {
          if (arc.from == local && (arc.kind == Arc_kind::combinational ||
                                    arc.kind == Arc_kind::launch)) {
            next = std::min(next, key_[netlist_->first_pin(cell) + arc.to]);
          }
        }
      }
      if (next > lo + 1) {
        set_key(sink, lo + 1);
      } else if (!move_idle_cell(sink)) {
        throw std::domain_error("Engine::set_net: a sink would come before its "
                                "driver in the order");
      }
    }
  }
  const size_t nets_before = netlist_->nets();
  std::vector<uint32_t> removed;
  cases_dirty_ =
      cases_dirty_ || fixed(driver) ||
      std::ranges::any_of(sinks, [&](uint32_t p) { return fixed(p); });
  journal_.push_back({Undo_kind::netlist_edit,
                      static_cast<uint8_t>(cases_dirty_), 0,
                      netlist_->edit_mark()});
  std::vector<uint32_t> touched;
  const auto net = netlist_->set_net_sinks(driver, sinks, &touched, &removed);
  if (netlist_->nets() != nets_before) {
    journal_.push_back({Undo_kind::grow_nets, 0, 0, nets_before});
    load_.resize(netlist_->nets() * C, 0.f);
    early_load_.resize(netlist_->nets(), 0.f);
    wire_.net_cap_ff.resize(netlist_->nets() * C, 0.f);
    resize_solved(netlist_->nets());
    if (!behind_.empty()) {
      behind_.resize(netlist_->nets() * C, 0.f);
    }
    if (!virt_levels_.empty()) {
      grow_virtual(netlist_->nets());
    }
  }
  for (size_t k = 0; k < C; ++k) {
    store(wire_.net_cap_ff, net * C + k, cap_ff[k]);
  }
  for (size_t i = 0; i < sinks.size(); ++i) {
    for (size_t k = 0; k < C; ++k) {
      store(wire_.sink_delay_ps, static_cast<size_t>(sinks[i]) * C + k,
            delay_ps[i * C + k]);
      store(wire_.sink_slew_ps, static_cast<size_t>(sinks[i]) * C + k,
            slew_ps[i * C + k]);
    }
  }
  store_resistance(sinks, res_kohm);
  store_solved(net, sinks, solved);
  compute_net_load(net);
  push_forward(driver);
  push_backward(driver);
  for (const auto sink : sinks) {
    push_forward(sink);
  }
  for (const auto pin : removed) {
    push_forward(pin);
  }
  // Pins that left a net: the nets they left, and they themselves (nothing
  // arrives any more).
  for (const auto other : touched) {
    if (compute_net_load(other)) {
      push_wire(other);
    }
    push_forward(netlist_->driver_of(other));
    push_backward(netlist_->driver_of(other));
  }
  if (replan_edits_) {
    replan_tree(net);
    for (const auto other : touched) {
      replan_tree(other);
    }
  }
  return net;
}

} // namespace livehd::timing::fast
