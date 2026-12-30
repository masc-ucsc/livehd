// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

#include "engine.hpp"

namespace livehd::timing::fast {

// Vertex zero is the fixed reference edge. Each check gains shift[to]-shift[from].
// A setup edge runs launch to capture, a hold edge in the opposite direction.
struct Arrival_edge {
  size_t from, to;
  double slack_ps;
  bool hold = false;
  uint32_t endpoint = no_index;
};

struct Arrival_schedule {
  std::vector<double> shift, earlier, later;
  double worst_ps = 0;
  bool complete = true;
};

// Minimize the largest setup deficit, then keep shifts close to zero. Hold
// checks may spend positive slack but an existing hold deficit cannot grow.
Arrival_schedule schedule_arrivals(std::span<const double> caps, std::span<const Arrival_edge> paths, double target_ps = 0);

struct Path_schedule {
  std::vector<uint32_t> pins;
  std::vector<Arrival_edge> edges;
  Arrival_schedule capped, free;
  std::vector<double> credit;
  std::vector<bool> limiting;  // tight edges on a cycle, including chains through vertex zero
  double period_ps = 0;        // the shortest one of the clocks
  std::string_view skipped;    // why there is nothing to analyze
  // Slacks this close are equal. The search for a bound ends at a step and the slacks are single precision, and one edge of a
  // long loop can hold the error of all.
  [[nodiscard]] double noise_ps() const { return 1e-3 * period_ps; }
};

// A lower bound from the currently limiting trace of each endpoint. A new
// schedule must be checked with STA: another launch can take over a check.
// The slack around a loop stays the same whatever clocks its checks belong to, so
// only the credits need a single clock.
Path_schedule trace_schedule(Engine& engine, const Netlist& netlist, double fraction, bool credits = false, bool analyze = true);

// Share a shift between at least two bits on the same physical clock net.
// Group zero stays fixed, including ports and unverified checks.
std::vector<double> group_credits(const Path_schedule& plan, std::span<const uint32_t> nets, double cap);

}  // namespace livehd::timing::fast
