// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_aim.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace livehd::bsyn {

namespace {
// Rounded to about 2%, so that a small edit leaves the aim, and with it the cached mapping and sizing of the rest of the
// design, alone.
double rounded(double period) {
  int exponent = 0;
  const auto digits = std::frexp(period, &exponent);
  return std::ldexp(std::round(digits * 64), exponent - 6);
}
}  // namespace

bool Clock_aim::move(const timing::fast::Clock_reaches& reached, double fraction, bool enlist, std::span<const timing::fast::Clock_periods> last) {
  bool moved = false;
  const auto follow = [&](const std::string& name, float shortest, float requested, bool known, bool paired = false) {
    // If the register aim moved but the port paths already pass, explicitly
    // keep their requested period. Otherwise set_setup_periods would move both.
    const auto at = periods_.find(name);
    if (at == periods_.end() && !(known && shortest * fraction > requested)) {
      if (paired) {
        periods_.emplace(name, requested);
        moved = true;
      }
      return;
    }
    const auto measured = std::max(requested, static_cast<float>(rounded(shortest * fraction)));
    auto next = measured;
    if (measured > requested) {
      auto closest = std::numeric_limits<float>::infinity();
      for (const auto& aims : last) {
        const auto old = aims.find(name);
        const auto off = old == aims.end() ? closest : std::abs(measured - old->second);
        if (off < closest && old->second > requested && off <= 0.05F * old->second) {
          closest = off;
          next = old->second;
        }
      }
    }
    if (at == periods_.end() ? next > requested : at->second != next) {
      periods_[name] = next;
      moved = true;
    }
  };
  for (const auto& [name, clock] : reached) {
    if (clock.port_key.empty()) {
      follow(name, clock.shortest_ps, clock.requested_ps, enlist);
    } else {
      follow(name, clock.paths.registers, clock.requested_ps, enlist);
      const bool beside = periods_.contains(name), within_reach = clock.paths.ports * fraction <= clock.requested_ps;
      if (clock.paths.ports > clock.paths.registers || within_reach) {
        follow(clock.port_key, clock.paths.ports, clock.requested_ps, enlist || beside, beside);
      } else {  // these paths do not set the clock, so a tighter aim than that of the registers would only cost area
        moved |= periods_.erase(clock.port_key) != 0;
      }
    }
  }
  return moved;
}

double period_ratio(const timing::fast::Clock_reaches& before, const timing::fast::Clock_reaches& after) {
  double ratio = 0;
  bool timed = false;
  for (const auto& [name, clock] : after) {
    const auto at = before.find(name);
    if (at == before.end()) {
      continue;
    }
    timed = true;
    const double was = std::max(at->second.shortest_ps, clock.requested_ps), is = std::max(clock.shortest_ps, clock.requested_ps);
    if (was > 0 && (is > was || was > clock.requested_ps)) {
      ratio = std::max(ratio, is / was);
    }
  }
  return timed && ratio == 0 ? 1 : ratio;  // 1: both pass every clock
}

bool worth(double area, double period, double exponent) {
  return std::isfinite(exponent) ? std::log(area) + exponent * std::log(period) < 0 : std::pair{period, area} < std::pair{1., 1.};
}

}  // namespace livehd::bsyn
