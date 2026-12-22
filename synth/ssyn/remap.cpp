// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>

#include "absl/container/flat_hash_set.h"
#include "pass/synth/physical_record.hpp"
#include "timer.hpp"

namespace livehd::ssyn {
// The endpoint walk and the port arrivals adapt Cover_search in
// synth/bsyn/backtiming.cpp (see the README for the revision).
Late_regions late_regions(hhds::GraphLibrary& library, const std::string& top, const fast::Report_inputs& in, const tmap::Match_library& cells,
                          const Options& options, double window_percent) {
  Timer timer(*library.find_io(top)->get_graph(), in, cells, options);
  Late_regions result;
  result.score = std::make_shared<const Score>(timer.initial);
  result.period = timer.period;
  for (const auto& clock : timer.timing.engine().constraints().clocks) {
    result.target = std::max(result.target, kRemapTarget * clock.period_ps);
  }
  const auto& score = timer.initial;
  if (!cells.timed() || !std::isfinite(score.worst) || score.worst >= 0) {
    return result;
  }
  const auto& bound = timer.timing.bound();
  const auto& nl = *bound.netlist;
  auto& engine = timer.timing.engine();
  struct Region {
    std::string module;
    std::multimap<std::string, std::pair<std::string, std::string>, std::less<>> pins;  // cell -> its pin, the input bit
  };
  std::map<hhds::Gid, Region> regions;
  const auto window = engine.setup_window(window_percent);
  for (const auto pin : window ? window->pins : engine.endpoint_pins()) {
    const auto slack = engine.endpoint_setup_slack(pin);
    if (!std::isfinite(slack) || slack >= 0 || !engine.endpoint_path_covers_worst(pin)) {
      continue;
    }
    for (const auto& point : engine.worst_path(pin)) {
      const auto c = nl.cell_of(point.pin);
      if (!nl.is_driver(point.pin) || engine.clock_network(point.pin) || bound.cell_node[c].is_invalid()) {
        continue;
      }
      const auto& type = nl.types().type(nl.type_of(c));
      if (type.sequential || type.memory) {
        continue;
      }
      const auto* graph = bound.cell_node[c].get_graph();
      regions[bound.cell_node[c].get_definition_index().gid].module = std::string(graph->get_name());
    }
  }
  // Mapping sees one region at a time and assumes its inputs arrive together.
  // Record the measured arrival of the late ones, at their worst occurrence.
  const float unit = cells.gate(cells.inverter()).delay[0];
  if (!(unit > 0)) {
    return result;
  }
  for (auto& [gid, region] : regions) {
    result.inputs.try_emplace(region.module);
    if (const auto graph = library.get_graph(gid)) {
      for (auto& port : synth::region_ports(*graph)) {
        if (!port.output) {
          region.pins.emplace(std::move(port.cell), std::pair{std::move(port.pin), std::move(port.name)});
        }
      }
    }
  }
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    const auto& node = bound.cell_node[c];
    const auto at = node.is_invalid() ? regions.end() : regions.find(node.get_definition_index().gid);
    if (at == regions.end()) {
      continue;
    }
    const auto [first, last] = at->second.pins.equal_range(node.get_name());
    for (auto it = first; it != last; ++it) {
      const auto pin = nl.pin(c, it->second.first);
      if (pin == none) {
        continue;
      }
      const auto arrival = std::max(engine.arrival(pin, 0, 0), engine.arrival(pin, 0, 1));
      if (std::isfinite(arrival) && arrival >= unit) {
        auto& late = result.inputs.at(at->second.module)[it->second.second];
        late = std::max(late, static_cast<uint32_t>(arrival / unit));
      }
    }
  }
  return result;
}

bool prefers(const Late_regions& next, const Late_regions& base) {
  const auto &a = *next.score, &b = *base.score;
  // A new cover moves every path of its regions. Judge the design, not each
  // endpoint, but keep the same checks and add no violation.
  if (next.period != base.period || a.endpoints.size() != b.endpoints.size() || a.unresolved > b.unresolved || a.unsupported > b.unsupported
      || a.unclocked > b.unclocked || a.cuts > b.cuts || a.over > b.over || a.violations > b.violations) {
    return false;
  }
  for (const auto& [name, e] : b.endpoints) {
    const auto at = a.endpoints.find(name);
    if (at == a.endpoints.end() || (std::isfinite(e.setup) && !std::isfinite(at->second.setup)) || (std::isfinite(e.hold) && !std::isfinite(at->second.hold))) {
      return false;
    }
  }
  const auto failing = static_cast<double>(std::ranges::count_if(b.endpoints, [](const auto& e) { return e.second.setup < 0; }));
  return better(a, b, base.period, failing);
}
std::pair<float, float> slack_of(const Late_regions& r) { return {r.score->worst, r.score->total}; }
double area_of(const Late_regions& r) { return r.score->area; }
}  // namespace livehd::ssyn
