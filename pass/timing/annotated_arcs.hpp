// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace livehd::timing::fast {
// Setup propagation when a waveform solver has already determined the rise/fall delay of each branch.
// One invocation covers one launch domain. State and arc IDs remain those of the caller's binding so that
// feasible arcs, checkpoint comparisons and worst-path reports all refer to the same transitions.
using Transition_delays = std::array<std::array<std::optional<double>, 2>, 2>;
struct Arc_predecessor {
  size_t   pin        = 0;
  unsigned transition = 0;
};

template <class Edges, class State, class Enable, class Missing>
size_t propagate_annotated_arrivals(std::span<const size_t> order, const Edges& edges,
                                    const std::vector<std::vector<size_t>>& outgoing, std::span<const Transition_delays> delays,
                                    std::span<Transition_delays> reached, State state, Enable enabled, Missing missing) {
  size_t evaluated = 0;
  for (auto from : order) {
    for (auto id : outgoing[from]) {
      const auto to = edges[id].to;
      for (unsigned in = 0; in < 2; ++in) {
        const auto arrival = state(from, in).arrival_ps;
        if (!arrival || !enabled(from, in)) {
          continue;
        }
        for (unsigned out = 0; out < 2; ++out) {
          const auto delay = delays[id][in][out];
          if (!delay) {
            missing(id, in, out);
            continue;
          }
          reached[id][in][out] = delay;
          auto& target         = state(to, out);
          if (!target.arrival_ps || *arrival + *delay > *target.arrival_ps) {
            target.arrival_ps  = *arrival + *delay;
            target.predecessor = Arc_predecessor{from, in};
          }
          ++evaluated;
        }
      }
    }
  }
  return evaluated;
}

template <class Edges, class State>
void propagate_annotated_requirements(std::span<const size_t> order, const Edges& edges,
                                      const std::vector<std::vector<size_t>>& outgoing, std::span<const Transition_delays> delays,
                                      State state) {
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    for (auto id : outgoing[*it]) {
      const auto to = edges[id].to;
      for (unsigned in = 0; in < 2; ++in) {
        auto& upstream = state(*it, in).required_ps;
        for (unsigned out = 0; out < 2; ++out) {
          const auto required = state(to, out).required_ps;
          if (required && delays[id][in][out]) {
            const auto candidate = *required - *delays[id][in][out];
            if (!upstream || candidate < *upstream) {
              upstream = candidate;
            }
          }
        }
      }
    }
  }
}
}  // namespace livehd::timing::fast
