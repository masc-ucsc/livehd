// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <limits>
#include <set>
#include <vector>

namespace livehd::liberty {
enum class Clock_cell_kind { other, wire, latch, gate, flip_flop };
inline constexpr uint32_t no_clock_id = std::numeric_limits<uint32_t>::max();
inline constexpr uint32_t conflicting_clock_driver = no_clock_id - 1;
struct Clock_path_step {
  uint32_t net, cell, input;
  bool inverted;
};
struct Clock_input_path {
  std::vector<Clock_path_step> steps;
  uint32_t driver = no_clock_id;
  bool valid = false;
};

// Start at physical clock loads. A stored enable may gate a clock when its latch
// is transparent in the inactive phase, or its FF samples on the edge entering
// that phase. Both paths must trace back to the same clock source, or to copies
// of one gate: buffering a gated clock can leave its storage behind a copy.
// Input numbers index the master's ordered clock shape, independent of the netlist's pin numbering.
template <class Driver, class Kind, class Inputs, class Net, class Polarity, class Level, class Visit>
void visit_discrete_clock_gates(const std::vector<bool>& clocks, Driver driver, Kind kind, Inputs inputs, Net net, Polarity polarity, Level level,
                                Visit visit) {
  const auto walk = [&](uint32_t cell, uint32_t input) {
    Clock_input_path path;
    std::set<uint32_t> seen;
    bool inverted = false;
    for (;;) {
      const uint32_t n = net(cell, input);
      if (n == no_clock_id || !seen.insert(n).second) {
        return path;
      }
      const uint32_t next = driver(n);
      if (next == conflicting_clock_driver) {
        return path;
      }
      path.steps.push_back({n, cell, input, inverted});
      if (next == no_clock_id || kind(next) != Clock_cell_kind::wire) {
        path.driver = next;
        path.valid = true;
        return path;
      }
      inverted ^= polarity(next);
      cell = next;
      input = 0;
    }
  };
  // A mapper may duplicate a gated clock in both polarities. Prove the
  // requested phase at every level, including the enabling literals. A
  // shared source alone cannot establish this for two different enables.
  constexpr unsigned most_levels = 8;  // of gates on gates
  const auto phase_match = [&](const auto& self, uint32_t a, uint32_t b, bool opposite, unsigned levels) -> bool {
    if (a == b) {
      return !opposite;
    }
    const uint32_t first = driver(a), second = driver(b);
    const auto gated = [&](uint32_t cell) { return cell != no_clock_id && cell != conflicting_clock_driver && kind(cell) == Clock_cell_kind::gate; };
    if (levels == 0 || !gated(first) || !gated(second) || inputs(first) != inputs(second) || (polarity(first) != polarity(second)) != opposite) {
      return false;
    }
    std::vector<bool> matched(inputs(second));
    for (uint32_t i = 0; i < inputs(first); ++i) {
      const auto from = walk(first, i);
      if (!from.valid) {
        return false;
      }
      bool found = false;
      for (uint32_t j = 0; j < matched.size() && !found; ++j) {
        if (matched[j]) {
          continue;
        }
        const auto to = walk(second, j);
        if (!to.valid) {
          continue;
        }
        const bool different = level(first, i) ^ from.steps.back().inverted ^ level(second, j) ^ to.steps.back().inverted;
        found = self(self, from.steps.back().net, to.steps.back().net, different, levels - 1);
        matched[j] = found;
      }
      if (!found) {
        return false;
      }
    }
    return true;
  };
  std::vector<uint32_t> pending;
  std::vector<bool> visited(clocks.size());
  for (uint32_t n = 0; n < clocks.size(); ++n) {
    if (clocks[n]) {
      pending.push_back(n);
    }
  }
  while (!pending.empty()) {
    const auto n = pending.back();
    pending.pop_back();
    if (visited[n]) {
      continue;
    }
    visited[n] = true;
    const uint32_t gate = driver(n);
    if (gate == no_clock_id || gate == conflicting_clock_driver) {
      continue;
    }
    if (kind(gate) == Clock_cell_kind::wire && net(gate, 0) != no_clock_id) {
      pending.push_back(net(gate, 0));
    }
    if (kind(gate) != Clock_cell_kind::gate) {
      continue;
    }
    for (uint32_t ctl = 0; ctl < inputs(gate); ++ctl) {
      const auto en = walk(gate, ctl);
      if (!en.valid || en.driver == no_clock_id || (kind(en.driver) != Clock_cell_kind::latch && kind(en.driver) != Clock_cell_kind::flip_flop)) {
        continue;
      }
      const auto lp = walk(en.driver, 0);
      if (!lp.valid) {
        continue;
      }
      for (uint32_t ck = 0; ck < inputs(gate); ++ck) {
        if (ck == ctl) {
          continue;
        }
        const auto cp = walk(gate, ck);
        if (!cp.valid) {
          continue;
        }
        const bool opposite = polarity(en.driver) ^ lp.steps.back().inverted ^ cp.steps.back().inverted ^ level(gate, ck);
        if (!phase_match(phase_match, cp.steps.back().net, lp.steps.back().net, opposite, most_levels)) {
          continue;
        }
        visit(n, gate, ck, ctl, en, cp, lp);
        pending.push_back(cp.steps.back().net);
        pending.push_back(lp.steps.back().net);
        break;
      }
    }
  }
}
}  // namespace livehd::liberty
