// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "generator.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace livehd::bsyn {

namespace {
bool nominal_win(const Score& base, const Score& next, const Options& options) {
  return base.endpoints.size() == next.endpoints.size() && accept(base, base, next, base, base, options);
}
}  // namespace

Generator_score measure_generator(hhds::Graph& top, const fast::Report_inputs& inputs, const tmap::Match_library& cells, const Options& options,
                                  std::span<const std::string> regions, const Score* reference) {
  Stats stats;
  Timer timer(top, inputs, cells, options, stats);
  Generator_score result;
  result.nominal = std::move(timer.initial);
  result.nominal.loads.clear();
  if (reference) {
    // Each seed gets an independent nominal rebind. Also charge the
    // candidate for any global increase in spacing over the incumbent.
    const double area = result.nominal.area;
    // Spacing can veto a nominal win, never rescue a nominal loss.
    // Use the generator's own timing context for both decisions.
    if (reference->area > 0 && area > reference->area && nominal_win(*reference, result.nominal, options)) {
      result.scaled = timer.measure(top, area * (area / reference->area), Timer::Loads::defer);
    }
    return result;
  }
  if (!std::isfinite(result.nominal.worst) || result.nominal.worst >= 0) {
    return result;
  }
  // Count actual driver stages in the original logical definitions,
  // including through the native mapper's second partition. Definition
  // names come from the instance path, never a synthesized name prefix.
  const auto& b = timer.timing.bound();
  const auto& nl = *b.netlist;
  std::map<std::string, unsigned, std::less<>> counts;
  for (const auto& name : regions) {
    counts.emplace(name, 0);
  }
  const auto count = [&](std::string_view name) {
    auto it = counts.find(name);
    if (it == counts.end()) {
      return false;
    }
    ++it->second;
    return true;
  };
  auto library = top.get_io()->get_library();
  for (const auto& point : timer.timing.engine().worst_path()) {
    if (!nl.is_driver(point.pin)) {
      continue;
    }
    auto c = nl.cell_of(point.pin);
    if (c == fast::no_index || timer.gate[nl.type_of(c)] == fast::no_index || b.cell_node[c].is_invalid() || !b.target_editable(c)
        || count(b.cell_node[c].get_graph()->get_name())) {
      continue;
    }
    const auto& path = b.context_paths.at(b.cell_context[c]);
    for (auto it = path.rbegin(); it != path.rend(); ++it) {
      if (count(library->get_graph(it->site_gid)->get_name())) {
        break;
      }
    }
  }
  for (const auto& [name, stages] : counts) {
    if (stages > result.stages) {
      result.region = name;
      result.stages = stages;
    }
  }
  return result;
}

bool prefer_generator(const Generator_score& base, const Generator_score& next, const Options& options, std::string& reason) {
  const auto& a = base.nominal;
  const auto& b = next.nominal;
  // Compare the design that will actually be published, even if area
  // shrank and scaling alone could have turned a loss into a gain.
  const bool nominal = nominal_win(a, b, options);
  const bool scaled = next.scaled ? accept(a, a, *next.scaled, a, a, options) : a.area <= 0 || b.area <= a.area;
  const bool keep = nominal && scaled;
  reason = std::format("region={} stages={} tdm->csa {} WNS={:.3f}->{:.3f} TNS={:.3f}->{:.3f} area={:.4f}->{:.4f} electrical={}->{} fanout={}->{}", base.region,
                       base.stages,
                       keep       ? "accepted"
                       : !nominal ? "rejected"
                                  : "spacing-rejected",
                       a.worst, b.worst, a.total, b.total, a.area, b.area, a.violations, b.violations, a.over, b.over);
  if (!keep) {
    const auto& score = nominal && next.scaled ? *next.scaled : b;
    unsigned missing = 0, setup = 0, hold = 0, new_failures = 0;
    float largest_loss = 0;
    std::string_view worst_endpoint;
    for (const auto& [name, e] : a.endpoints) {
      if (auto it = score.endpoints.find(name); it != score.endpoints.end()) {
        const auto floor = setup_floor(e, a, score, options);
        if (std::isfinite(e.setup) && it->second.setup + 0.0001f < floor) {
          ++setup;
          new_failures += e.setup >= 0;
          if (const float loss = floor - it->second.setup; loss > largest_loss) {
            largest_loss = loss;
            worst_endpoint = name;
          }
        }
        hold += it->second.hold + 0.0001f < std::min(0.f, e.hold);
      } else {
        ++missing;
      }
    }
    reason += std::format(" missing={} setup_losses={} hold_losses={} excess={:.5f}->{:.5f}", missing, setup, hold, a.electrical, score.electrical);
    if (setup) {
      reason += std::format(" new_setup_failures={} max_floor_loss_ps={:.5f} endpoint={}", new_failures, largest_loss, worst_endpoint);
    }
  }
  return keep;
}
}  // namespace livehd::bsyn
