// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/interned_name.hpp"

namespace livehd::placement {
using Endpoint_hold = std::map<Pin_label, float>;
inline constexpr double slack_epsilon_ps = 1e-4;

struct Schedule_leaf {
  uint64_t anchor;
  unsigned steps;
  bool fixed;
  uint64_t member;
  double period_ps = 0;
  Name parent;       // Immediate buffered clock parent. Empty at a source.
  size_t clock = 0;  // which clock of the constraints its pins get
};
// Additional leaf sizes for a capture upsize that missed hold floors on siblings.
std::map<uint64_t, unsigned> sibling_hold_drives(const Schedule_leaf& target, const std::map<Pin_label, Schedule_leaf>& captures, const Endpoint_hold& before,
                                                 const Endpoint_hold& after, double hold_margin_ps);

struct Sink_waveform {
  Name clock;
  double period_ps;
  std::vector<float> arrivals;
};
using Sink_arrivals = std::map<Pin_label, Sink_waveform>;
// Vertex zero is a fixed clock or a port. For setup, 'to' is capture;
// for hold it is launch. A positive difference increases the respective slack.
struct Leaf_slack_edge {
  size_t from, to;
  double slack_ps, margin_ps;
  bool hold = false;
};
std::vector<double> solve_leaf_arrivals(const std::vector<double>& budgets, const std::vector<Leaf_slack_edge>& edges);
// Delays that share the lacking setup slack among consecutive paths. A leaf that captures a failing path moves later until that path
// meets its margin or the paths that the leaf launches are as late as the ones it captures; those then pass the rest on to the next
// leaves. Nothing moves for a path that passes, no leaf moves beyond its budget, and no hold path gets worse than the worst one is now.
// A leaf below a clock gate moves with the leaf that drives the gate: `above` names that one, 0 when there is none. The delays are the
// leaves' own, without the ones they inherit.
// With `clocks` (one entry per vertex) and a `share` above zero only the paths that limit the period wait: those slower than this share
// of the period that such delays can reach, per clock, and apart for the paths that begin or end at the fixed vertex. The others would
// spend buffers and hold slack on a period that the design does not get. The period that a path needs is the one of its capture clock less
// its slack, also between two clocks and over several cycles. A path from a leaf to itself never waits, but it counts for the period in
// reach.
struct Leaf_clock {
  size_t id = 0;
  double period_ps = 0;
};
std::vector<double> balance_leaf_slacks(const std::vector<double>& budgets, const std::vector<size_t>& above, const std::vector<Leaf_slack_edge>& edges,
                                        const std::vector<Leaf_clock>& clocks = {}, double share = 0);
// Whether a tree with such delays is worth keeping. A built tree misses its plan by a few ps, on the hold side too: the worst setup slack
// must gain more than the worst hold slack loses. When both stay, the sum over the setup endpoints decides. Only failing slack counts.
struct Tree_slack {
  double setup, hold, setup_tns;
};
bool leaf_delays_pay(const Tree_slack& before, const Tree_slack& after);
struct Clock_bound_violation {
  std::string pin;
  double reference_ps, trial_ps, limit_ps, excess_ps;
  std::string corner{};
  std::string edge{};
};
struct Clock_slack_view {
  std::string corner;
  bool hold;
  std::map<Pin_label, std::array<float, 2>> pins{};  // rise, fall
};
struct Gate_slack_check {
  bool same_coverage = false;
  std::optional<Clock_bound_violation> setup, hold;
};
Gate_slack_check check_gate_slacks(const std::vector<Clock_slack_view>& before, const std::vector<Clock_slack_view>& after, double hold_margin_ps);
struct Clock_bound_check {
  bool same_coverage = false;
  double max_shift_ps = 0;
  std::optional<Clock_bound_violation> offset, hold;
  bool allowed() const { return same_coverage && !offset && !hold; }
};
Clock_bound_check check_clock_bounds(const Endpoint_hold& previous_hold, const Endpoint_hold& trial_hold, const Sink_arrivals& original,
                                     const Sink_arrivals& trial, double period_fraction, double hold_margin_ps);
}  // namespace livehd::placement
