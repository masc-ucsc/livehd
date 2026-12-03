// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pass/route/window_choices.hpp"

#include <algorithm>
#include <array>
#include <optional>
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
using Score = std::array<int64_t, 4>;
struct Option {
  const Window_choice* route;
  Score                score;
  std::set<size_t>     conflicts;
  bool                 disabled = false;
};
using Domain = std::vector<size_t>;

// Disconnected conflict components are independent. Within a component two prefixes
// are interchangeable if they forbid the same options on the remaining nets.
std::optional<std::vector<size_t>> assign(const std::vector<Domain>& domains, const std::vector<Option>& options, size_t& states) {
  std::vector<size_t> owner(options.size());
  for (size_t i = 0; i < domains.size(); ++i) {
    for (auto v : domains[i]) {
      owner[v] = i;
    }
  }
  std::vector<std::set<size_t>> adjacent(domains.size());
  for (size_t v = 0; v < options.size(); ++v) {
    for (auto w : options[v].conflicts) {
      adjacent[owner[v]].insert(owner[w]);
    }
  }
  std::vector<bool>   seen(domains.size());
  std::vector<size_t> assignment(domains.size());
  for (size_t first = 0; first < domains.size(); ++first) {
    if (seen[first]) {
      continue;
    }
    std::vector<size_t> group{first};
    seen[first] = true;
    for (size_t k = 0; k < group.size(); ++k) {
      for (auto n : adjacent[group[k]]) {
        if (!seen[n]) {
          seen[n] = true;
          group.push_back(n);
        }
      }
    }
    std::ranges::stable_sort(group, [&](size_t a, size_t b) { return adjacent[a].size() > adjacent[b].size(); });
    struct Entry {
      Score  score{};
      size_t parent = 0, choice = 0;
    };
    using Forbidden = std::set<size_t>;
    std::map<Forbidden, size_t> frontier{
        {{}, 0}
    };
    std::vector<Entry> history(1);
    std::set<size_t>   undecided(group.begin(), group.end());
    for (auto i : group) {
      undecided.erase(i);
      std::map<Forbidden, size_t> next;
      for (const auto& [blocked, parent] : frontier) {
        for (auto v : domains[i]) {
          if (options[v].disabled || blocked.contains(v)) {
            continue;
          }
          if (++states > 50000) {
            return std::nullopt;
          }
          Forbidden remaining;
          for (auto w : blocked) {
            if (owner[w] != i) {
              remaining.insert(w);
            }
          }
          for (auto w : options[v].conflicts) {
            if (undecided.contains(owner[w])) {
              remaining.insert(w);
            }
          }
          auto score = history[parent].score;
          for (size_t k = 0; k < score.size(); ++k) {
            score[k] += options[v].score[k];
          }
          const auto [it, inserted] = next.try_emplace(std::move(remaining), history.size());
          if (inserted) {
            history.push_back({score, parent, v});
          } else if (score < history[it->second].score) {
            history[it->second] = {score, parent, v};
          }
        }
      }
      if (next.empty()) {
        return std::nullopt;
      }
      frontier = std::move(next);
    }
    auto step = frontier.begin()->second;
    for (auto it = group.rbegin(); it != group.rend(); ++it) {
      assignment[*it] = history[step].choice;
      step            = history[step].parent;
    }
  }
  return assignment;
}
}  // namespace

Joint_window_result combine_window_choices(const Window_choices& pool, ph::Floorplan fp, const Frame& frame,
                                           const Settings& settings, const std::vector<Blocked_pin>& blocked, int check_limit) {
  Joint_window_result                result;
  std::map<std::string, Blocked_pin> opens;
  for (const auto& pin : blocked) {
    opens.emplace(pin.net, pin);
  }
  std::set<std::string> critical;
  for (const auto& pin : frame.pin_slack) {
    if (pin.slack_ps <= 0 || (pin.hold_slack_ps && *pin.hold_slack_ps <= 0)) {
      critical.insert(pin.pin);
    }
  }
  std::vector<Option>           options;
  std::vector<Domain>           domains;
  std::vector<size_t>           indices;
  std::map<std::string, size_t> variable;
  bool                          can_connect = false;
  for (const auto& [i, alts] : pool) {
    const auto& net  = fp.nets[i];
    const auto  name = net.name.str();
    Domain      domain{options.size()};
    const bool  open             = opens.contains(name);
    const bool  timing_sensitive = net.use == "CLOCK" || std::ranges::any_of(net.connections, [&](const auto& c) {
                                    return critical.contains(ph::connection_label(c));
                                  });
    // Minimize opens, then missing critical connections or edits to already-wired critical nets,
    // then all edits and the number of route paths. Equal scores retain the first candidate.
    options.push_back({
        nullptr,
        Score{open, open && timing_sensitive, 0, 0},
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
      options.push_back({
          &alt,
          Score{0, !open && timing_sensitive, 1, paths},
          {},
          false
      });
    }
    if (domain.size() == 1) {
      options.pop_back();
      continue;
    }
    can_connect    |= open;
    variable[name]  = domains.size();
    domains.push_back(std::move(domain));
    indices.push_back(i);
  }
  if (!can_connect) {
    return result;
  }
  Frame inspect;
  inspect.input_def = frame.output_def;
  inspect.lefs      = frame.lefs;
  auto verify = fixed_route_verifier(inspect, settings);
  for (int k = 0; k < check_limit; ++k) {
    size_t     states    = 0;
    const auto selected  = assign(domains, options, states);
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
    if (!closed) {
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
