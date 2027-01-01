// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

#include "core/worker_pool.hpp"

namespace livehd::rcx::detail {
// Work on independent contiguous ranges. Bound the number of outstanding
// results, then publish in input order so net indices, capacitor sums and
// diagnostics stay identical at every thread count.
template <class Scratch, class Compute, class Publish>
void ordered_ranges(size_t count, unsigned threads, size_t grain, Compute compute, Publish publish) {
  if (!count) {
    return;
  }
  const size_t lanes = std::clamp<size_t>(threads, 1, (count + grain - 1) / grain);
  std::vector<Scratch> scratch(lanes);
  Worker_crew crew;
  for (size_t begin = 0; begin < count; begin += lanes * grain) {
    const size_t active = std::min(lanes, (count - begin + grain - 1) / grain);
    const auto process = [&](size_t lane) {
      const size_t first = begin + lane * grain;
      const size_t end = std::min(count, first + grain);
      for (size_t i = first; i < end; ++i) {
        compute(scratch[lane], i);
      }
    };
    if (active == 1) {
      process(0);
    } else {
      crew.run(active, process);
    }
    for (size_t lane = 0; lane < active; ++lane) {
      publish(scratch[lane]);
    }
  }
}
}  // namespace livehd::rcx::detail
