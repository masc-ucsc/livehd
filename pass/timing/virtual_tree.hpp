// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>

namespace livehd::timing::fast {
// Shared by the timer and the pre-realization mapper. The caller first decides
// whether a tree is needed. A branching root consumes one of the stages.
struct Virtual_tree {
  double sinks, branch;
  size_t levels;

  static Virtual_tree plan(double n, double fanout, bool branching_root, size_t minimum, size_t maximum) {
    auto count = static_cast<size_t>(std::ceil(std::log(n) / std::log(fanout) - 1e-9));
    if (branching_root && count > 0) {
      --count;
    }
    count = std::clamp<size_t>(std::max(count, minimum), 1, maximum);
    const auto stages = static_cast<double>(count + (branching_root ? 1 : 0));
    return {n, std::min(fanout, std::ceil(std::pow(n, 1. / stages) - 1e-9)), count};
  }
  float load(size_t stage, float cin, double sink_cap, float wire_cap) const {
    const double wire = wire_cap / static_cast<double>(levels + 1);
    const double drivers = std::min(std::pow(branch, static_cast<double>(stage)), std::ceil(sinks / branch));
    const double pins = stage < levels ? branch * cin : branch * (sink_cap / sinks);
    return static_cast<float>(pins + wire / std::max(1., drivers));
  }
};
}  // namespace livehd::timing::fast
