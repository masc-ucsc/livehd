// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// "The global router fails" (todo/livehd/3p-pnrflow.html B5): the one definition, see legroute.hpp.
#include <algorithm>
#include <format>
#include <string>

#include "legroute.hpp"

namespace livehd::placement {

Legroute_failure legroute_failure(const Legroute_plan_report& r, bool growth_pending) {
  Legroute_failure f;
  f.growth_pending        = growth_pending;
  f.overflow_tracks       = r.overflow_tracks;
  f.overflow_edges        = r.overflow_edges;
  f.unrouted              = r.unrouted;
  f.search_limited        = r.search_limited;
  f.topology_disconnected = r.topology_disconnected;
  f.density_full_gcells   = r.density_full_gcells;
  f.pin_full_gcells       = r.pin_full_gcells;
  f.hard_pin_full_gcells  = r.hard_pin_full_gcells;
  f.route_full_gcells     = r.route_full_gcells;
  f.density_peak          = r.density_peak;
  f.pin_peak              = r.pin_peak;
  f.hard_pin_peak         = r.hard_pin_peak;
  f.route_peak            = r.route_peak;
  if (r.overflow_tracks > 0) {
    f.reasons.emplace_back("global_route_overflow");
  }
  if (r.unrouted > 0) {
    f.reasons.emplace_back("unrouted_nets");
  }
  if (r.density_full_gcells > 0) {
    f.reasons.emplace_back("gcell_density_full");
  }
  if (r.pin_full_gcells > 0) {
    f.reasons.emplace_back("gcell_pins_full");
  }
  if (r.hard_pin_full_gcells > 0) {
    f.reasons.emplace_back("gcell_hard_pins_full");
  }
  f.worst = r.full_gcells;
  std::ranges::stable_sort(f.worst, [](const auto& a, const auto& b) { return a.value > b.value; });
  if (f.worst.size() > 8) {
    f.worst.resize(8);
  }
  f.failed = !growth_pending && !f.reasons.empty();
  return f;
}

std::string Legroute_failure::worst_text(size_t n) const {
  std::string out;
  for (size_t i = 0; i < worst.size() && i < n; ++i) {
    const auto& g  = worst[i];
    out           += std::format("{}{} {:.2f} at gcell ({},{}) ({:.1f}, {:.1f} um)",
                       i ? "; " : "",
                       g.term,
                       g.value,
                       g.col,
                       g.row,
                       g.x_um,
                       g.y_um);
  }
  return out;
}

std::string Legroute_failure::json() const {
  std::string reason_list, worst_list;
  for (const auto& reason : reasons) {
    reason_list += std::format("{}\"{}\"", reason_list.empty() ? "" : ",", reason);
  }
  for (const auto& g : worst) {
    worst_list += std::format(R"({}{{"term":"{}","col":{},"row":{},"x_um":{},"y_um":{},"value":{}}})",
                              worst_list.empty() ? "" : ",",
                              g.term,
                              g.col,
                              g.row,
                              g.x_um,
                              g.y_um,
                              g.value);
  }
  return std::format(
      R"({{"failed":{},"growth_pending":{},"reasons":[{}],"overflow_tracks":{},"overflow_edges":{},"unrouted":{},"search_limited":{},"topology_disconnected":{},"density_full_gcells":{},"pin_full_gcells":{},"hard_pin_full_gcells":{},"route_full_gcells":{},"density_peak":{},"pin_peak":{},"hard_pin_peak":{},"route_peak":{},"worst_gcells":[{}]}})",
      failed,
      growth_pending,
      reason_list,
      overflow_tracks,
      overflow_edges,
      unrouted,
      search_limited,
      topology_disconnected,
      density_full_gcells,
      pin_full_gcells,
      hard_pin_full_gcells,
      route_full_gcells,
      density_peak,
      pin_peak,
      hard_pin_peak,
      route_peak,
      worst_list);
}

std::string Legroute_failure::line() const {
  const auto peaks = std::format("peaks at real capacity: route {:.2f}, density {:.2f}, pins {:.2f}, hard pins {:.2f}",
                                 route_peak,
                                 density_peak,
                                 pin_peak,
                                 hard_pin_peak);
  if (growth_pending) {
    return "global route: not judged yet, the plan restarts on a larger core; " + peaks;
  }
  if (!failed) {
    return "global route passes (no overflow, every net connected, no gcell over a real capacity); " + peaks;
  }
  std::string why;
  for (const auto& reason : reasons) {
    why += (why.empty() ? "" : ", ") + reason;
  }
  return std::format(
      "global route FAILED: {} ({} overflow tracks on {} edges, {} nets not connected ({} search-limited, {} "
      "topology-disconnected), gcells over a real capacity: density {}, pins {}, hard pins {}); {}{}{}",
      why,
      overflow_tracks,
      overflow_edges,
      unrouted,
      search_limited,
      topology_disconnected,
      density_full_gcells,
      pin_full_gcells,
      hard_pin_full_gcells,
      peaks,
      worst.empty() ? "" : "; worst: ",
      worst_text());
}

}  // namespace livehd::placement
