// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace livehd::routing::detail {
using Window_score = std::array<int64_t, 6>;
inline constexpr size_t window_choice_state_limit = 50000;

struct Window_nogood {
  // One option per variable. Selecting the whole set reproduces a verifier failure.
  std::vector<size_t> options;
};

// Timing priority for a net in whole picoseconds. Keep clocks prioritized even
// when the placer reports nonnegative slack; for data nets, use the worst setup
// or hold deficit among their pins. This ranks urgency, not candidate wire delay.
template <typename Slacks>
std::map<std::string, int64_t> make_window_pin_timing_risks(const Slacks& slacks) {
  // Each selected option consumes a transition, so even a sum of maximum risks fits the score.
  constexpr auto                  max_risk = std::numeric_limits<int64_t>::max() / static_cast<int64_t>(window_choice_state_limit);
  std::map<std::string, int64_t> risks;
  for (const auto& slack : slacks) {
    double risk = std::max(0.0, -slack.slack_ps);
    if (slack.hold_slack_ps) {
      risk = std::max(risk, -*slack.hold_slack_ps);
    }
    if (slack.slack_ps <= 0 || (slack.hold_slack_ps && *slack.hold_slack_ps <= 0)) {
      risk = std::max(risk, 1.0);
    }
    auto& pin_risk = risks[slack.pin];
    pin_risk       = std::max(pin_risk, static_cast<int64_t>(std::min(std::ceil(risk), static_cast<double>(max_risk))));
  }
  return risks;
}

template <typename Pins, typename Pin_risks>
int64_t window_timing_risk(const Pins& pins, const Pin_risks& pin_risks, bool clock) {
  int64_t risk = clock ? 1 : 0;
  for (const auto& pin : pins) {
    if (const auto found = pin_risks.find(pin); found != pin_risks.end()) {
      risk = std::max(risk, found->second);
    }
  }
  return risk;
}

struct Window_timing_urgency {
  int64_t setup = 0, hold = 0;
};

// Rank endpoints in a configurable band above the worst observed setup and hold
// slack. This also gives useful priorities when every endpoint currently passes.
template <typename Slacks>
std::map<std::string, Window_timing_urgency> make_window_pin_timing_urgencies(const Slacks& slacks,
                                                                             double margin_ps = 100) {
  std::map<std::string, Window_timing_urgency> urgency;
  if (!std::isfinite(margin_ps) || margin_ps <= 0) {
    return urgency;
  }
  double worst_setup = std::numeric_limits<double>::infinity();
  double worst_hold  = std::numeric_limits<double>::infinity();
  for (const auto& slack : slacks) {
    if (std::isfinite(slack.slack_ps)) {
      worst_setup = std::min(worst_setup, slack.slack_ps);
    }
    if (slack.hold_slack_ps && std::isfinite(*slack.hold_slack_ps)) {
      worst_hold = std::min(worst_hold, *slack.hold_slack_ps);
    }
  }
  const auto weight = [margin_ps](double worst, double slack) -> int64_t {
    if (!std::isfinite(worst) || !std::isfinite(slack)) {
      return 0;
    }
    return static_cast<int64_t>(std::ceil(std::clamp(worst + margin_ps - slack, 0.0, margin_ps)));
  };
  for (const auto& slack : slacks) {
    auto& pin = urgency[slack.pin];
    pin.setup = std::max(pin.setup, weight(worst_setup, slack.slack_ps));
    if (slack.hold_slack_ps) {
      pin.hold = std::max(pin.hold, weight(worst_hold, *slack.hold_slack_ps));
    }
  }
  return urgency;
}

// Disconnected conflict components are independent. Within a component two prefixes
// are interchangeable when they forbid the same remaining options and have made the
// same progress toward every learned multi-route nogood.
template <typename Options>
std::optional<std::vector<size_t>> assign_window_choices(const std::vector<std::vector<size_t>>& domains,
                                                         const Options& options,
                                                         const std::vector<Window_nogood>& nogoods,
                                                         size_t& states) {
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
  for (const auto& nogood : nogoods) {
    for (auto a : nogood.options) {
      for (auto b : nogood.options) {
        if (a != b) {
          adjacent[owner[a]].insert(owner[b]);
        }
      }
    }
  }

  struct State {
    std::set<size_t> blocked;
    // For each component-local nogood: matching selected options so far, or k+1
    // once an assigned variable chose something else and the nogood can no longer fire.
    std::vector<size_t> nogood_progress;
    bool               operator<(const State& other) const {
      return std::tie(blocked, nogood_progress) < std::tie(other.blocked, other.nogood_progress);
    }
  };
  struct Entry {
    Window_score score{};
    size_t       parent = 0, choice = 0;
  };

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
    const std::set<size_t> group_domains(group.begin(), group.end());
    std::vector<size_t>   group_nogoods;
    for (size_t j = 0; j < nogoods.size(); ++j) {
      if (!nogoods[j].options.empty() && group_domains.contains(owner[nogoods[j].options.front()])) {
        group_nogoods.push_back(j);
      }
    }

    State initial;
    initial.nogood_progress.resize(group_nogoods.size());
    std::map<State, size_t> frontier;
    frontier.emplace(std::move(initial), 0);
    std::vector<Entry> history(1);
    std::set<size_t>   undecided(group.begin(), group.end());
    for (auto i : group) {
      undecided.erase(i);
      std::map<State, size_t> next;
      for (const auto& [state, parent] : frontier) {
        for (auto v : domains[i]) {
          if (options[v].disabled || state.blocked.contains(v)) {
            continue;
          }
          if (++states > window_choice_state_limit) {
            return std::nullopt;
          }
          State candidate;
          for (auto w : state.blocked) {
            if (owner[w] != i) {
              candidate.blocked.insert(w);
            }
          }
          for (auto w : options[v].conflicts) {
            if (undecided.contains(owner[w])) {
              candidate.blocked.insert(w);
            }
          }
          candidate.nogood_progress = state.nogood_progress;
          bool forbidden = false;
          for (size_t local = 0; local < group_nogoods.size(); ++local) {
            const auto& ng = nogoods[group_nogoods[local]].options;
            size_t      member = options.size();
            for (auto option : ng) {
              if (owner[option] == i) {
                member = option;
                break;
              }
            }
            if (member == options.size()) {
              continue;
            }
            auto& progress = candidate.nogood_progress[local];
            if (progress > ng.size()) {
              continue;
            }
            if (v == member) {
              if (progress + 1 == ng.size()) {
                forbidden = true;
                break;
              }
              ++progress;
            } else {
              progress = ng.size() + 1;
            }
          }
          if (forbidden) {
            continue;
          }
          auto score = history[parent].score;
          for (size_t k = 0; k < score.size(); ++k) {
            score[k] += options[v].score[k];
          }
          auto it = next.find(candidate);
          if (it == next.end()) {
            const auto [inserted, unused] = next.emplace(std::move(candidate), history.size());
            (void)unused;
            history.push_back({score, parent, v});
            it = inserted;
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
    auto best = std::ranges::min_element(frontier, [&](const auto& a, const auto& b) {
      return history[a.second].score < history[b.second].score;
    });
    auto step = best->second;
    for (auto it = group.rbegin(); it != group.rend(); ++it) {
      assignment[*it] = history[step].choice;
      step            = history[step].parent;
    }
  }
  return assignment;
}
}  // namespace livehd::routing::detail
