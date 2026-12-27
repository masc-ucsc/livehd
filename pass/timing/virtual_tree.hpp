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
  // Each additional cell consumes one slot and adds fanout slots. Fill the
  // shallowest slots first to attain this bound at minimum depth.
  static size_t packed_buffers(size_t n, size_t fanout) {
    return n <= fanout ? 0 : (n - 2) / (fanout - 1);
  }

  // Count complete stages from the leaves up. A partially filled branch still needs a cell.
  [[nodiscard]] size_t buffers() const {
    size_t count = 0;
    double loads = sinks;
    for (size_t j = 0; j < levels; ++j) {
      loads = std::ceil(loads / branch);
      count += static_cast<size_t>(loads);
    }
    return count;
  }

  // Before global sizing the driver may need an extra shield. A color crossing instead
  // isolates the entry and branches only below it. Budget the more expensive topology.
  [[nodiscard]] static size_t buffer_budget(size_t n, size_t fanout) {
    const auto shared = plan(n, fanout, true, 0, 6);
    const auto isolated = plan(n, fanout, false, 0, 6);
    return std::max(shared.buffers() + 1, isolated.buffers());
  }

  // The cells of a stage: the root alone, and behind it what the levels up to the leaves need.
  [[nodiscard]] double drivers(size_t stage) const {
    double count = stage > 0 ? sinks : 1;
    for (size_t j = levels; stage > 0 && j >= stage; --j) {
      count = std::ceil(count / branch);
    }
    return count;
  }
  // What the fullest of them drives.
  [[nodiscard]] double loads(size_t stage) const {
    const double next = stage < levels ? drivers(stage + 1) : sinks;
    return stage > 0 ? std::min(branch, next) : next;
  }
  // Every stage has the same part of the wire, and its cells share that.
  [[nodiscard]] double metal(size_t stage, double wire_cap) const { return wire_cap / static_cast<double>(levels + 1) / drivers(stage); }

  float load(size_t stage, float cin, double sink_cap, float wire_cap) const {
    return static_cast<float>(loads(stage) * (stage < levels ? cin : sink_cap / sinks) + metal(stage, wire_cap));
  }
};
}  // namespace livehd::timing::fast
