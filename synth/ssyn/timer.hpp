// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <optional>

#include "pass/timing/bind_graph.hpp"
#include "window.hpp"
namespace livehd::ssyn {
struct Endpoint {
  float setup, hold;
  std::vector<float> arrivals, required;
};
struct Score {
  float worst = 0, total = 0;
  double area = 0, electrical = 0, buffer_area = 0;
  size_t buffer_count = 0, trees = 0, over = 0, excess = 0, violations = 0, cuts = 0, unresolved = 0, unsupported = 0, unclocked = 0;
  Pins path;
  bool legal = true;  // a trial adds no electrical or fanout violation and fails no passing endpoint
  std::map<std::string, Endpoint> endpoints;
};
class Timer {
public:
  Timer(hhds::Graph&, const fast::Report_inputs&, const tmap::Match_library&, const Options&);
  const fast::Report_inputs& in;
  const tmap::Match_library& cells;
  const Options& options;
  fast::Fanout_binding fanout;
  fast::Synth_timing timing;
  Pins gate;
  Score initial;
  double period = 0;
  // Standard cells including the kept trials. The engine holds their edits
  // while the graph stays as it was bound.
  double cell_area = 0;
  void undo();  // every kept trial

private:
  friend std::optional<Score> trial(Timer&, const Library&, std::span<const std::pair<const Window*, const Plan*>>, bool);
  size_t start_ = none;  // journal position before the first kept trial
  size_t kept_ = 0;
  std::optional<fast::Star_estimate> trial_wires_;
  Score capture();
  void each_endpoint(const std::function<void(uint32_t, const std::string&)>& visit) const;
};
// The period of the only clock, not counting the falling-edge companion the engine adds. Zero with several clocks.
double single_period(const fast::Constraints&);
// Area x delay^2. `failing` spreads the total negative slack over that many
// endpoints and adds the mean to the delay, so edits on tied paths pay
// before the last of them moves the worst slack. Zero ignores the total.
bool ranks_before(const Score&, const Score&, double period, double failing = 0);
bool better(const Score&, const Score&, double period, double failing = 0);
bool admissible(const Score&, const Score&);
using Change = std::pair<const Window*, const Plan*>;
// Time the changes on the bound design and undo them, or `keep` them for the
// following trials. A kept trial leaves the graph alone.
std::optional<Score> trial(Timer&, const Library&, std::span<const Change>, bool keep = false);
Plan size_plan(const Window&, const Library&, const fast::Cell_types&, Plan);
}  // namespace livehd::ssyn
