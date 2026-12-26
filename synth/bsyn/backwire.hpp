// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>

#include "core/wire_estimate.hpp"

namespace livehd::bsyn {
// rcpred: one wire delay model for every technology. Equation, inputs and
// validation in rcpred.md next to this file.
//
// Distances are routing tracks of the signal pair: the two routing layers
// above the standard-cell signal pin layer. Per-technology inputs come from
// the tech LEF and the RC file (wire_profile.hpp) or an external JSON
// (read_wire_fit), never from a table in the code. The global constants are
// dimensionless and shared by all technologies; an external fit may override
// them too.
struct Wire_fit {
  // Per technology.
  double pitch_x = 1, pitch_y = 1;  // um per track along x and y
  double r = 0, c = 0;              // ohm and fF per track on the signal pair
  double via = 0;                   // ohm: pin layer up to the pair and across it
  // Global constants.
  double stretch = .99;    // routed length over Manhattan distance
  double k_via = 1.6;      // via stacks per driver-to-sink path
  double k_other = .83;    // share of the other sinks' pin load behind this sink's path
  double k_branch = .083;  // other branches' wire, per other sink, in this sink's wire length

  double k_turn = 0;         // extra via stacks per branching level of a rectilinear net
  double access_tracks = 0;  // pin escape and landing metal per path

  double length(double distance) const { return stretch * std::max(0., distance) + access_tracks; }
  double turn_stacks(size_t fanout) const { return k_turn > 0 && fanout > 1 ? k_turn * (std::sqrt(double(fanout)) - 1) : 0.; }
  double via_ohm(size_t fanout) const { return (k_via + turn_stacks(fanout)) * via; }
  // Give the estimate of unplaced nets the vias of a way and what the readers of a net share. `wires`: and the metal, when
  // this fit knows it better than the RC settings of the synthesis.
  void apply(physical::Unplaced_wire& wire, bool wires) const {
    wire.way_ohm = k_via * via;
    wire.turn_ohm = k_turn * via;
    wire.turn_length = std::max(0., 1 - k_other) * k_turn;
    wire.sharing = {k_other, k_branch};
    if (wires) {
      const double tracks_um = stretch * .5 * (1 / pitch_x + 1 / pitch_y);
      wire.res_ohm_um = r * tracks_um;
      wire.cap_ff_um = c * tracks_um;
      wire.access_um = tracks_um > 0 ? access_tracks / tracks_um : 0;
    }
  }
  struct Prediction {
    double tracks, resistance_ohm, wire_ff, delay_ps;
  };
  // A single cell-to-load hop in microns. Known fanout may supply the sum
  // of the other loads in fF. Otherwise assume like loads.
  Prediction predict(double x0, double y0, double x1, double y1, double pin_ff, size_t fanout = 1, std::optional<double> other_ff = {}) const {
    const auto len = length(std::abs(x1 - x0) / pitch_x + std::abs(y1 - y0) / pitch_y);
    return {len, via_ohm(fanout) + r * len, c * len, other_ff ? delay(len, fanout, pin_ff, *other_ff) : delay_like(len, fanout, pin_ff)};
  }
  // Elmore delay (ps) to one sink at routed length `len` with its pin load
  // `pin` (fF), when `other_pin` (fF) is the pin load of the other count - 1
  // sinks.
  double delay(double len, size_t count, double pin, double other_pin) const {
    const double others = k_other * other_pin + double(count ? count - 1 : 0) * k_branch * c * len;
    return (via_ohm(count) + r * len) * (.5 * c * len + pin + others) / 1000;
  }
  // The same, before the other sinks are known: they load like this one.
  double delay_like(double len, size_t count, double pin) const { return delay(len, count, pin, double(count ? count - 1 : 0) * pin); }
};
struct Path_wire {
  Wire_fit fit;
  double distance = -1;
  size_t fanout = 1;
  // A path of `stages` cells spans `distance` tracks: the first wire has the
  // driver's fanout, the rest are point to point.
  float predict(unsigned stages, float pin) const {
    if (!stages || distance < 0) {
      return 0;
    }
    const auto share = fit.length(distance / stages);
    return fit.delay_like(share, fanout, pin) + (stages - 1) * fit.delay_like(share, 1, pin);
  }
};
}  // namespace livehd::bsyn
