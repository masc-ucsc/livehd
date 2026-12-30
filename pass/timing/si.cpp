// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "si.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace livehd::timing::fast {

std::vector<std::array<Si_window, 2>> si_windows(const Engine& engine, const Netlist& netlist, std::span<const uint32_t> nets) {
  std::vector<std::array<Si_window, 2>> out(netlist.nets());
  const size_t C = engine.corners();
  for (const auto net : nets) {
    if (net >= out.size()) {
      continue;
    }
    const auto driver = netlist.driver_of(net);
    if (driver == no_index) {
      continue;
    }
    for (unsigned t = 0; t < 2; ++t) {
      float late = -std::numeric_limits<float>::infinity(), slew = 0;
      for (size_t k = 0; k < C; ++k) {
        if (const float a = engine.arrival(driver, k, t); std::isfinite(a)) {
          late = std::max(late, a);
          slew = std::max(slew, engine.slew(driver, k, t));
        }
      }
      const float early = engine.early_arrival(driver, t);
      const bool has_late = std::isfinite(late), has_early = std::isfinite(early);
      if (!has_late && !has_early) {
        continue;
      }
      const float a = has_early ? early : late, b = has_late ? late : early;
      slew = std::max(slew, 1e-3f);
      out[net][t] = {std::min(a, b) - slew / 2, std::max(a, b) + slew / 2, slew};
    }
  }
  return out;
}

float si_overlap(const Si_window& victim, const Si_window& aggressor) {
  if (!victim.valid() || !aggressor.valid()) {
    return 0.f;
  }
  const float shared = std::max(0.f, std::min(victim.hi, aggressor.hi) - std::max(victim.lo, aggressor.lo));
  const float width = victim.hi - victim.lo;
  const float share = width > 0 ? std::clamp(shared / width, 0.f, 1.f) : 0.f;
  return share * std::min(1.f, aggressor.slew > 0 ? victim.slew / aggressor.slew : 1.f);
}

void si_factors(const Si_coupled& coupled, const std::vector<std::array<Si_window, 2>>& windows, Si_factors& f) {
  const auto window = [&](uint32_t net, unsigned t) -> const Si_window* { return net < windows.size() ? &windows[net][t] : nullptr; };
  for (size_t i = 0; i < coupled.pairs.size(); ++i) {
    const auto& pair = coupled.pairs[i];
    if (!coupled.joins(pair)) {
      continue;
    }
    for (unsigned side = 0; side < 2; ++side) {
      const auto victim = coupled.nets[side ? pair.b : pair.a], aggressor = coupled.nets[side ? pair.a : pair.b];
      float late = 0, early = 0;
      for (unsigned t = 0; t < 2; ++t) {
        const auto* v = window(victim, t);
        const auto* opposite = window(aggressor, 1 - t);
        const auto* same = window(aggressor, t);
        if (!v) {
          continue;
        }
        if (opposite) {
          late = std::max(late, si_overlap(*v, *opposite));
        }
        if (same) {
          early = std::max(early, si_overlap(*v, *same));
        }
      }
      f.late[2 * i + side] = late;
      f.early[2 * i + side] = early;
    }
  }
}

void si_caps(const Si_coupled& coupled, const Si_factors& factors, size_t nets, std::vector<float>& late_ff, std::vector<float>& early_ff) {
  late_ff.assign(nets, 0.f);
  early_ff.assign(nets, 0.f);
  for (size_t i = 0; i < coupled.pairs.size(); ++i) {
    const auto& pair = coupled.pairs[i];
    if (!coupled.joins(pair)) {
      continue;
    }
    for (unsigned side = 0; side < 2; ++side) {
      const auto victim = coupled.nets[side ? pair.b : pair.a];
      if (victim >= nets) {
        continue;
      }
      late_ff[victim] += factors.late[2 * i + side] * pair.cap_ff;
      early_ff[victim] -= factors.early[2 * i + side] * pair.cap_ff;
    }
  }
}

}  // namespace livehd::timing::fast
