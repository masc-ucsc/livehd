// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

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
  // only the clocks already found out of reach move. An aim within 5% of its value in `last`, the aims of an earlier run at
  // this point, takes that value: a small edit then leaves what follows from the aim alone.
  bool move(const timing::fast::Clock_reaches& reached, double fraction, bool enlist, const timing::fast::Clock_periods* last = nullptr);

private:
  timing::fast::Clock_periods periods_;
};

}  // namespace livehd::bsyn
