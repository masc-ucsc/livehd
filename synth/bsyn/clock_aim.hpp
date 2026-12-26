// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <span>
#include <utility>

#include "pass/timing/sdc.hpp"

namespace livehd::bsyn {

// The clocks that synthesis works towards while a requested one is out of reach.
//
// Against an impossible clock every endpoint fails by about its own delay. The paths that set the speed no longer stand
// out, so all logic is mapped and sized for speed, and most of that area buys nothing. Work instead towards a period a
// fraction below the shortest one the design passes now, and move on as the design gets faster. The aim never goes below
// the requested period, and a clock within reach keeps that one.
class Clock_aim {
public:
  // For Report_inputs::setup_periods. Empty: every clock is within reach.
  [[nodiscard]] const timing::fast::Clock_periods& periods() const { return periods_; }
  [[nodiscard]] bool active() const { return !periods_.empty(); }
  // Work towards `fraction` of the shortest periods the design passes. True when that moves an aim. Without `enlist`,
  // only the clocks already found out of reach move. An aim within 5% of its values in `last`, the aims of an earlier run at
  // this point, takes the closest one: a small edit then leaves what follows from the aim alone.
  bool move(const timing::fast::Clock_reaches& reached, double fraction, bool enlist, std::span<const timing::fast::Clock_periods> last = {});

  // Go on with the aims of an earlier run.
  void resume(timing::fast::Clock_periods periods) { periods_ = std::move(periods); }

private:
  timing::fast::Clock_periods periods_;
};

// The shortest periods `after` a change over the ones `before`: of the clock that loses the most, or that gains the least
// among those out of reach before. Being faster than requested is worth nothing. 0: no clock is in both.
double period_ratio(const timing::fast::Clock_reaches& before, const timing::fast::Clock_reaches& after);

// Whether a change by these ratios lowers area x delay^exponent. With an infinite exponent the area only breaks ties.
bool worth(double area, double period, double exponent);

}  // namespace livehd::bsyn
