// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "backsynth.hpp"
#include "pass/timing/bind_graph.hpp"

namespace livehd::bsyn {
namespace fast = timing::fast;

struct Endpoint {
  float setup, hold;
  std::vector<float> arrivals, required;
  bool operator==(const Endpoint&) const = default;
};
struct Score {
  float worst, total;
  double area = 0, electrical = 0, wire_cap_ff = 0;
  double buffer_area = 0;
  size_t buffer_count = 0, trees = 0;
  std::map<std::string, Endpoint> endpoints;
  std::map<std::string, float> loads;
  size_t over = 0, excess = 0, violations = 0, cuts = 0, unresolved = 0, unsupported = 0, unclocked = 0;
  bool operator==(const Score&) const = default;
};
bool accept(const Score& seed, const Score& current, const Score& next, const Score& seed_stretched, const Score& current_stretched, const Options& options);

class Timer {
public:
  Timer(hhds::Graph& top, const fast::Report_inputs& inputs, const tmap::Match_library& lib, const Options& limits, Stats& stats);
  using Rank = std::pair<float, float>;
  // At the current area scale. Only a subsequent full measurement can
  // authorize publication at the final scale.
  std::optional<Rank> split_rank(uint32_t cell, std::span<const uint32_t> moved, double area);
  enum class Loads { record, defer };
  Score measure(hhds::Graph& top, double scale_area = 0, Loads loads = Loads::record);
  // Materialize the load snapshot before rebinding to a spacing control.
  void record_loads(Score& score);
  const fast::Report_inputs& in;
  const tmap::Match_library& cells;
  const Options& options;
  Stats& stats;
  fast::Fanout_binding fanout;
  fast::Synth_timing timing;
  std::vector<uint32_t> gate;
  Score initial;
  std::optional<Geometry> geometry;

private:
  Score capture(Loads loads = Loads::record);
  double reference = 0;
};
}  // namespace livehd::bsyn
