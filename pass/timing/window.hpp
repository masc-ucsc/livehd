// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>

// The timing-criticality window rule, in one place: the selector (Engine::criticality_pass) applies it to the slacks
// it computes, and a client that keeps raw slacks (the workdir physical record, pass/synth/physical_record.hpp)
// applies it again under the policy of its own run. No dependency: any layer may include it.
namespace livehd::timing {

inline constexpr double kDefaultWindowPercent = 15;
inline constexpr double kDefaultMaxCellPercent = 15;

// `budget` is the finite positive timing budget of a setup relation and `relation_worst` the worst slack under it.
// A slack is inside a window of `window_percent` when it is at most the limit.
[[nodiscard]] inline double window_limit(double budget, double relation_worst, double window_percent) {
  return budget - (1 - window_percent / 100) * (budget - std::min(0., relation_worst));
}

// The score of a slack against that limit: -1 outside the window, 0.5 at zero slack, (0.5, 1] for a violation (1 at
// `worst_normalized`, the worst slack / budget over the relations of the design, which is negative then) and [0, 0.5)
// for a passing slack inside the window. `tolerance` covers the rounding of the caller's path delays.
[[nodiscard]] inline float window_score(float slack, float budget, double limit, float worst_normalized, double tolerance = 0) {
  if (slack > limit + tolerance) {
    return -1.f;
  }
  if (slack < 0) {
    return worst_normalized < 0 ? 0.5f + 0.5f * std::clamp((slack / budget) / worst_normalized, 0.f, 1.f) : 0.5f;
  }
  if (slack == 0) {
    return 0.5f;
  }
  return limit > 0 ? float(0.5 * std::clamp((limit - slack) / limit, 0., 1.)) : 0.f;
}

}  // namespace livehd::timing
