// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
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
  bool together = false;  // the pin has to stay on one leaf with the others of its gate
};
// Additional leaf sizes for a capture upsize that missed hold floors on siblings.
std::map<uint64_t, unsigned> sibling_hold_drives(const Schedule_leaf& target, const std::map<Pin_label, Schedule_leaf>& captures, const Endpoint_hold& before,
                                                 const Endpoint_hold& after, double hold_margin_ps);

struct Sink_waveform {
  Name clock;
  double period_ps;
  std::vector<float> arrivals;
  // The high and the low pulse at each corner, where they are measured: the width beyond the limit of the cell. Infinite without a limit,
  // minus infinite when no pulse is left, and not a number when the pulse cannot be checked.
  std::vector<float> pulse_slack_ps{};
};
using Sink_arrivals = std::map<Pin_label, Sink_waveform>;
// What an edit does to the clock pulses of the tree that it starts from: "missing_pulse_check" when a pulse loses its check, "pulse_width"
// when one falls below its limit or gets further below it, else empty. What the tree lacks already is no reason to refuse the edit.
std::string_view pulse_regression(const Sink_arrivals& before, const Sink_arrivals& after);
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
// leaves. Nothing moves for a path that passes, no leaf moves beyond its budget, and no hold path gets worse than the worst one is now
// or, when that is lower, than `lowest_hold_ps` beyond its margin.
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
                                        const std::vector<Leaf_clock>& clocks = {}, double share = 0, double lowest_hold_ps = 0);
// The slack from which on a setup path does not limit the period, when the paths have the slacks `slack_ps`.
std::vector<double> setup_aims(const std::vector<Leaf_slack_edge>& edges, const std::vector<double>& slack_ps, const std::vector<Leaf_clock>& clocks,
                               double share);
// One clock pin on its leaf: the worst setup slack of the paths it captures, and of those it launches.
struct Leaf_pin {
  uint64_t pin, leaf;
  double capture_ps = std::numeric_limits<double>::infinity(), launch_ps = std::numeric_limits<double>::infinity();
  bool movable = true;  // false: it stays where its leaf stays
};
struct Leaf_wait {
  double now_ps = 0;         // the padding that the slacks were measured with
  double aim_ps = 0;         // the slack from which on a setup path asks for nothing
  double least_gain_ps = 0;  // what a second leaf has to bring
};
// Leaves that do better as two. Waiting gives the paths that a leaf captures what it takes from the ones it launches, so the pins that launch
// slow paths keep those that capture one from waiting. Apart they do not, and the launched paths can still gain at their other end. `part`
// names for every pin the first pin of the leaf it belongs on: the pins of a leaf that is not in `leaves` or gains too little stay together,
// and no pin changes to another leaf that exists.
struct Leaf_parts {
  std::map<uint64_t, uint64_t> part;
  size_t splits = 0;
  std::set<uint64_t> launches;  // split_launches: the pins that launch such a path, also those of a leaf without other pins
};
Leaf_parts split_leaves(const std::vector<Leaf_pin>& pins, const std::map<uint64_t, Leaf_wait>& leaves, double most_wait_ps);
// The other way to help a path that limits the period: the pins of `leaves` that launch one get a leaf of their own. Without the load of the
// others it gets the clock earlier, which counts where no wait helps, on the way to a port for example. The number is the slack from which
// on a launched path does not limit the period. `part` is that of split_leaves.
Leaf_parts split_launches(const std::vector<Leaf_pin>& pins, const std::map<uint64_t, double>& leaves);
// Whether a tree with such delays is worth keeping. A built tree misses its plan by a few ps, on the hold side too: the worst setup slack
// must gain more than the worst hold slack loses. When both stay, the sum over the setup endpoints decides. Only failing slack counts, and
// less than 0.1% of the critical path delay `path_ps` is no difference.
struct Tree_slack {
  double setup, hold, setup_tns;
};
bool leaf_delays_pay(const Tree_slack& before, const Tree_slack& after, double path_ps);
// What to ask for on top of a wait of `wait_ps` after a tree that kept back `missing_ps` of it: up to 3% of the critical path delay
// `path_ps`, or up to `most_share` of the wait. Each stage of a chain can lose some of the delay it was planned with, so that a long wait
// may lack more than a short one. What a tree gave too much stays.
double wait_correction_ps(double missing_ps, double wait_ps, double most_share, double path_ps);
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
