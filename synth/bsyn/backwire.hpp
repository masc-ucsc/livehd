// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cmath>

namespace livehd::bsyn {
// Distances in routing tracks. Parameters and scope in synth/formal/docs/rcpred.md.
// Unrecognized technologies use microns and the normal synthesis R and C.
struct Wire_fit {
  double pitch_x = 1, pitch_y = 1, r0 = 0, r = 0, c = 0, other = 0, beta = 0.5;
  double stretch = 1, span = 0, path_stretch = 1, path_span = 0;

  static Wire_fit for_node(double nm, double res, double cap) {
    if (nm == 7) {
      return {.036, .036, 51.9, 1.677, .0035, .79 * .48, .44, 1.34, 44.1, 1.15, 92.3};
    }
    if (nm == 130) {
      return {.46, .34, 24.4, .764, .0267, .99 * 2.32, .50, 1.35, 23.1, 1.38, 44.1};
    }
    return {1, 1, 0, res, cap};
  }
  double length(double distance, size_t count, bool path = false) const {
    return (path ? path_stretch : stretch) * distance + (path ? path_span : span) * std::sqrt(std::min<size_t>(256, count));
  }
  double delay(double d, size_t count, double pin) const { return (r0 + r * d) * (.5 * c * d + pin + other * std::pow(count ? count - 1 : 0, beta)) / 1000; }
};
struct Path_wire {
  Wire_fit fit;
  double distance = -1;
  size_t fanout = 1;
  float predict(unsigned stages, float pin) const {
    if (!stages || distance < 0) {
      return 0;
    }
    const auto share = distance / stages;
    return fit.delay(fit.length(share, fanout, true), fanout, pin) + (stages - 1) * fit.delay(fit.length(share, 1, true), 1, pin);
  }
};
}  // namespace livehd::bsyn
