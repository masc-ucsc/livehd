// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

#include "core/timing_feedback.hpp"

namespace livehd::placement {
// Placement estimates from the same physical timing view, never routed WNS.
// The first measured candidate remains the timing reference for every round.
class Planning_selection {
public:
  struct Sample {
    unsigned round = 0;
    size_t routing_score = 0, data_pins = 0;
    std::optional<double> worst_data_slack_ps;
    bool ranking_only = false, accepted = false, capacity_fit = false;
    std::string reason;
  };
  explicit Planning_selection(double max_degradation_ps = -1) : Planning_selection(timing::Relative_delay{max_degradation_ps}) {}
  explicit Planning_selection(timing::Relative_delay max_degradation);  // -1: off
  bool consider(unsigned round, size_t routing_score, const timing::Feedback&, bool capacity_fit = false);
  const Sample& last() const { return samples.back(); }
  std::optional<unsigned> selected_round() const { return selected; }
  // Why the rounds stop after the last candidate: it fits (plan_pass), it was rejected (the incumbent stays), or
  // the round budget is spent. Empty: another recovery round may run.
  std::string recovery_stop_reason(unsigned last_round, bool plan_pass) const;
  void write(std::ostream&) const;

private:
  timing::Relative_delay guard;
  double limit;  // ps. A share is one of the critical path delay of the first candidate
  uint64_t reference_scope = 0;
  size_t incumbent_score = 0;
  bool incumbent_fits = false;
  std::optional<unsigned> selected;
  std::vector<Sample> samples;
};
}  // namespace livehd::placement
