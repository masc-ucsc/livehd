// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "engine.hpp"

// Crosstalk delay from switching windows (synth.route.timing_si), the window-aware Miller model of RustSTA
// (modules/RustSTA engine/delay/crosstalk.rs, Apache-2.0; re-implemented here, not copied).
//
// The extraction counts the coupling capacitance between two routed nets as ground capacitance of each (a Miller
// factor of 1, for setup and hold alike). When the two nets may switch at the same time the factor is wrong both ways:
// a neighbour switching the opposite way doubles the charge the driver moves (late, setup: up to 2x), one switching the
// same way removes it (early, hold: down to 0x). Each net gets a switching window per transition of its driver from
// the timing itself: from its earliest arrival (hold walk) to its latest (setup corners), widened by half the late slew
// on each side. For a victim and one aggressor the factor is 1 + k late and 1 - k early with
//   k = (overlap of the two windows / victim window width) * min(1, victim slew / aggressor slew),
// the late k against the opposite transition of the aggressor, the early k against the same one, and per net the worst
// transition (the engine has one load per net). A net without a window (unreached, constant) keeps the factor 1, and
// so does its pair. The windows depend on the timing they change, so Physical_ranker iterates a few rounds.
namespace livehd::timing::fast {

struct Si_window {
  float lo = 0, hi = -1, slew = 0;
  [[nodiscard]] bool valid() const { return hi >= lo; }
};
// The windows of the drivers of the listed nets after Engine::evaluate(), [net][transition] for every net of the
// netlist (invalid for an unlisted one, or a net without a driver arrival).
[[nodiscard]] std::vector<std::array<Si_window, 2>> si_windows(const Engine& engine, const Netlist& netlist, std::span<const uint32_t> nets);
// The share of the victim window the aggressor window covers, times min(1, victim slew / aggressor slew); 0 when either
// is invalid.
[[nodiscard]] float si_overlap(const Si_window& victim, const Si_window& aggressor);

// One coupling capacitor between two engine nets (each unordered pair once).
struct Si_pair {
  uint32_t a = 0, b = 0;
  float cap_ff = 0;
};
// The Miller factors less one of each pair, both directions: k[2 * i] with a as the victim, k[2 * i + 1] with b.
struct Si_factors {
  std::vector<float> late, early;
};
[[nodiscard]] Si_factors si_factors(std::span<const Si_pair> pairs, const std::vector<std::array<Si_window, 2>>& windows);
// The per-net capacitance the factors add on top of the extraction's 1x (Wire_model::si_late_cap_ff, si_early_cap_ff):
// late = sum k_late * cap, early = -sum k_early * cap, over the pairs of each net.
void si_caps(std::span<const Si_pair> pairs, const Si_factors& factors, size_t nets, std::vector<float>& late_ff, std::vector<float>& early_ff);

}  // namespace livehd::timing::fast
