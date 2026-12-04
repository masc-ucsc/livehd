// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pass/route/window_choices.hpp"
#include "pass/route/window_choices_solver.hpp"

#include <algorithm>
#include <sstream>

namespace livehd::routing {
namespace ph = livehd::physical;

void collect_window_choices(Window_choices& choices, const ph::Floorplan& original, const ph::Floorplan& trial,
                            const std::set<std::string>& selected, const std::vector<Net_access>& access) {
  std::map<std::string, const Net_access*> landings;
  for (const auto& a : access) {
    landings.emplace(a.net, &a);
  }
  for (size_t i = 0; i < trial.nets.size(); ++i) {
    const auto& net  = trial.nets[i];
    const auto  name = net.name.str();
    if (net.wires.empty() || !selected.contains(name) || original.nets[i].wires == net.wires) {
      continue;
    }
    auto& alternatives = choices[i];
    if (std::ranges::find(alternatives, net.wires, &Window_choice::wires) == alternatives.end()) {
      const auto it = landings.find(name);
      alternatives.push_back({net.wires, it == landings.end() ? Net_access{} : *it->second});
    }
  }
}

namespace {
using Score = detail::Window_score;
struct Option {
  const Window_choice* route;
  Score                score;
  std::set<size_t>     conflicts;
  bool                 disabled = false;
};
using Domain = std::vector<size_t>;

double wire_delay_proxy(const std::vector<ph::Wire>& wires, const ph::Technology& tech) {
  double total = 0;
  for (const auto& wire : wires) {
    for (const auto& path : wire.paths) {
      const auto layer = tech.layers.find(path.layer);
      double      rc = layer == tech.layers.end() ? 1.0 : layer->second.resistance * layer->second.capacitance;
      if (!std::isfinite(rc) || rc <= 0) {
        rc = 1.0;
      }
      std::string active_layer = path.layer;
      std::optional<std::pair<int64_t, int64_t>> previous;
      for (const auto& step : path.steps) {
        if (const auto* point = std::get_if<ph::Route_point>(&step)) {
          const auto here = std::pair{point->x, point->y};
          if (previous) {
            const auto on_layer = tech.layers.find(active_layer);
            double      factor = on_layer == tech.layers.end() ? 1.0 : on_layer->second.resistance * on_layer->second.capacitance;
            if (!std::isfinite(factor) || factor <= 0) {
              factor = 1.0;
            }
            const auto length = std::abs(here.first - previous->first) + std::abs(here.second - previous->second);
            total += factor * static_cast<double>(length) * static_cast<double>(length);
          }
          previous = here;
        } else if (const auto* via = std::get_if<ph::Route_via>(&step)) {
          if (const auto found = tech.vias.find(via->name); found != tech.vias.end()) {
            std::set<std::string> metals;
            for (const auto& shape : found->second.shapes) {
              if (tech.layers.contains(shape.layer)) {
                metals.insert(shape.layer);
              }
            }
            if (metals.contains(active_layer) && metals.size() >= 2) {
              const auto next = std::ranges::find_if(metals, [&](const auto& name) { return name != active_layer; });
              if (next != metals.end()) {
                active_layer = *next;
              }
            }
          }
        }
      }
    }
  }
  return total;
}

int64_t relative_delay_delta(double baseline, double candidate) {
  if (!std::isfinite(baseline) || !std::isfinite(candidate) || baseline <= 0) {
    return 0;
  }
  const double delta = std::clamp((candidate - baseline) / baseline * 1000.0, -10000.0, 10000.0);
  return static_cast<int64_t>(std::llround(delta));
}
}  // namespace

Joint_window_result combine_window_choices(const Window_choices& pool, ph::Floorplan fp, const Frame& frame,
                                           const Settings& settings, const std::vector<Blocked_pin>& blocked, int check_limit,
                                           bool timing_only) {
  Joint_window_result                result;
  std::map<std::string, Blocked_pin> opens;
  for (const auto& pin : blocked) {
    opens.emplace(pin.net, pin);
  }
  std::vector<Option>           options;
  std::vector<Domain>           domains;
  std::vector<size_t>           indices;
  std::vector<detail::Window_nogood> nogoods;
  std::map<std::string, size_t> variable;
  const auto                    pin_timing_risks = detail::make_window_pin_timing_risks(frame.pin_slack);
  const auto                    pin_urgencies = detail::make_window_pin_timing_urgencies(frame.pin_slack);
  const auto                    tech = timing_only ? ph::read_lef(frame.lefs) : ph::Technology{};
  bool                          can_connect = false;
  for (const auto& [i, alts] : pool) {
    const auto& net  = fp.nets[i];
    const auto  name = net.name.str();
    Domain      domain{options.size()};
    const bool  open             = opens.contains(name);
    std::vector<std::string> pins;
    pins.reserve(net.connections.size());
    for (const auto& connection : net.connections) {
      pins.push_back(ph::connection_label(connection));
    }
    const auto timing_risk = detail::window_timing_risk(pins, pin_timing_risks, net.use == "CLOCK");
    int64_t     setup_urgency = 0, hold_urgency = 0;
    for (const auto& pin : pins) {
      if (const auto found = pin_urgencies.find(pin); found != pin_urgencies.end()) {
        setup_urgency = std::max(setup_urgency, found->second.setup);
        hold_urgency  = std::max(hold_urgency, found->second.hold);
      }
    }
    const auto baseline_delay = timing_only ? wire_delay_proxy(net.wires, tech) : 0.0;
    // Minimize opens, then unresolved-open risk and edits to timing-sensitive routed nets,
    // then all edits and route paths. Equal scores retain the first candidate.
    options.push_back({
        nullptr,
        Score{open, open ? timing_risk : 0, 0, 0, 0, 0},
        {},
        false
    });
    for (const auto& alt : alts) {
      if (alt.wires == net.wires) {
        continue;
      }
      int64_t paths = 0;
      for (const auto& wire : alt.wires) {
        paths += wire.paths.size();
      }
      domain.push_back(options.size());
      const auto candidate_delay = timing_only ? wire_delay_proxy(alt.wires, tech) : 0.0;
      const auto delay_delta = timing_only ? relative_delay_delta(baseline_delay, candidate_delay) : 0;
      const auto timing_delta = delay_delta * (setup_urgency - hold_urgency);
      options.push_back({
          &alt,
          Score{0, !open ? timing_risk : 0, timing_delta, 0, 1, paths},
          {},
          false
      });
    }
    if (domain.size() == 1) {
      options.pop_back();
      continue;
    }
    if (timing_only && setup_urgency + hold_urgency == 0) {
      options.resize(domain.front());
      continue;
    }
    can_connect    |= open;
    variable[name]  = domains.size();
    domains.push_back(std::move(domain));
    indices.push_back(i);
  }
  if (!can_connect && !timing_only) {
    return result;
  }
  Frame inspect;
  inspect.input_def = frame.output_def;
  inspect.lefs      = frame.lefs;
  auto verify = fixed_route_verifier(inspect, settings);
  for (int k = 0; k < check_limit; ++k) {
    size_t     states    = 0;
    const auto selected  = detail::assign_window_choices(domains, options, nogoods, states);
    result.states       += states;
    if (!selected) {
      break;
    }
    std::vector<size_t> edits;
    size_t              closed = 0;
    for (size_t i = 0; i < indices.size(); ++i) {
      if (options[(*selected)[i]].route) {
        edits.push_back(i);
        closed += opens.contains(fp.nets[indices[i]].name.str());
      }
    }
    if (!closed && !timing_only) {
      break;
    }
    std::vector<std::vector<ph::Wire>> originals;
    for (auto i : edits) {
      auto& wires = fp.nets[indices[i]].wires;
      originals.push_back(std::move(wires));
      wires = options[(*selected)[i]].route->wires;
    }
    ph::write_def(fp, frame.output_def);
    for (size_t j = 0; j < edits.size(); ++j) {
      fp.nets[indices[edits[j]]].wires = std::move(originals[j]);
    }
    auto checked = verify();
    ++result.checks;
    bool                  learned = false, clean = true;
    std::set<std::string> remaining;
    for (const auto& finding : checked.verify_findings) {
      if (finding.kind == "no-wires") {
        if (!opens.contains(finding.nets)) {
          return result;
        }
        remaining.insert(finding.nets);
        continue;
      }
      clean = false;
      std::istringstream names(finding.nets);
      std::set<size_t>   implicated;
      for (std::string n; names >> n;) {
        if (auto it = variable.find(n); it != variable.end()) {
          implicated.insert((*selected)[it->second]);
        }
      }
      if (implicated.size() == 1) {
        auto& opt = options[*implicated.begin()];
        if (!opt.disabled) {
          opt.disabled = true;
          learned      = true;
        }
      } else if (implicated.size() == 2) {
        const auto a = *implicated.begin(), b = *implicated.rbegin();
        learned |= options[a].conflicts.insert(b).second;
        options[b].conflicts.insert(a);
      } else if (implicated.size() > 2) {
        std::vector<size_t> forbidden(implicated.begin(), implicated.end());
        if (std::ranges::find(nogoods, forbidden, &detail::Window_nogood::options) == nogoods.end()) {
          nogoods.push_back({std::move(forbidden)});
          result.nogoods = nogoods.size();
          learned = true;
        }
      }
    }
    const auto bare         = checked.findings.find("verify_nets_without_wires");
    const bool counts_match = remaining.empty() ? checked.findings.empty()
                                                : checked.findings.size() == 1 && bare != checked.findings.end()
                                                      && bare->second == static_cast<int64_t>(remaining.size());
    if (clean && counts_match && remaining.size() + closed == opens.size()) {
      checked.blocked_pins.clear();
      checked.access.clear();
      for (const auto& pin : blocked) {
        if (remaining.contains(pin.net)) {
          checked.blocked_pins.push_back(pin);
        }
      }
      for (auto i : edits) {
        result.changed.insert(fp.nets[indices[i]].name.str());
        const auto& access = options[(*selected)[i]].route->access;
        if (!access.net.empty()) {
          checked.access.push_back(access);
        }
      }
      result.checked = std::move(checked);
      break;
    }
    if (!learned) {
      break;
    }
  }
  return result;
}
}  // namespace livehd::routing
