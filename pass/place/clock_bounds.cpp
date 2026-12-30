// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_bounds.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <span>
#include <stdexcept>
#include <tuple>

namespace livehd::placement {
namespace {
// Tight setup and hold floors impose x[to] >= x[from]. Vertices on a
// directed cycle of these inequalities must shift by exactly the same delay.
std::vector<size_t> equal_delay_groups(const std::vector<double>& budgets, const std::vector<Leaf_slack_edge>& edges) {
  std::vector<std::vector<size_t>> forward(budgets.size()), reverse(budgets.size());
  auto connect = [&](size_t from, size_t to) {
    forward[from].push_back(to);
    reverse[to].push_back(from);
  };
  for (size_t pin = 1; pin < budgets.size(); ++pin) {
    connect(0, pin);  // Every delay is nonnegative relative to the fixed vertex.
    if (budgets[pin] == 0) {
      connect(pin, 0);
    }
  }
  for (const auto& edge : edges) {
    if (edge.slack_ps <= edge.margin_ps) {
      connect(edge.from, edge.to);
    }
  }

  // Every vertex is reachable from zero. Use explicit stacks for large clocks.
  std::vector<bool> seen(budgets.size());
  std::vector<size_t> finished;
  std::vector<std::pair<size_t, size_t>> stack{
      {0, 0}
  };
  seen[0] = true;
  while (!stack.empty()) {
    auto& [pin, next] = stack.back();
    if (next == forward[pin].size()) {
      finished.push_back(pin);
      stack.pop_back();
      continue;
    }
    const auto child = forward[pin][next++];
    if (!seen[child]) {
      seen[child] = true;
      stack.emplace_back(child, 0);
    }
  }
  std::vector<size_t> group(budgets.size(), budgets.size()), pending;
  for (auto it = finished.rbegin(); it != finished.rend(); ++it) {
    if (group[*it] != budgets.size()) {
      continue;
    }
    group[*it] = *it;
    pending.push_back(*it);
    while (!pending.empty()) {
      const auto pin = pending.back();
      pending.pop_back();
      for (auto parent : reverse[pin]) {
        if (group[parent] == budgets.size()) {
          group[parent] = *it;
          pending.push_back(parent);
        }
      }
    }
  }
  return group;
}
}  // namespace

std::vector<double> solve_leaf_arrivals(const std::vector<double>& budgets, const std::vector<Leaf_slack_edge>& edges) {
  if (budgets.empty() || budgets[0] != 0) {
    throw std::invalid_argument("missing fixed clock vertex");
  }
  for (double b : budgets) {
    if (!std::isfinite(b) || b < 0) {
      throw std::invalid_argument("invalid leaf arrival budget");
    }
  }
  // Components share a time origin, but separate components need not make the
  // same fraction of progress. A blocked cycle must not freeze another domain.
  std::vector<size_t> parent(budgets.size());
  std::iota(parent.begin(), parent.end(), 0);
  auto root = [&](size_t i) {
    while (i != parent[i]) {
      parent[i] = parent[parent[i]];
      i = parent[i];
    }
    return i;
  };
  for (const auto& e : edges) {
    if (e.from >= budgets.size() || e.to >= budgets.size() || !std::isfinite(e.slack_ps) || !std::isfinite(e.margin_ps)) {
      throw std::invalid_argument("invalid leaf timing edge");
    }
    if (e.from && e.to) {
      parent[root(e.from)] = root(e.to);
    }
  }
  std::map<size_t, std::vector<Leaf_slack_edge>> groups;
  const auto equal_delay = equal_delay_groups(budgets, edges);
  for (auto e : edges) {
    if (e.from != e.to) {
      if (equal_delay[e.from] == equal_delay[e.to]) {
        // Preserve this path's floor while letting other paths in the same
        // connected component make progress on their achievable targets.
        e.margin_ps = std::min(e.slack_ps, e.margin_ps);
      }
      groups[root(e.from ? e.from : e.to)].push_back(e);
    }
  }
  std::vector<double> result(budgets.size(), 0);
  for (const auto& [id, group] : groups) {
    if (std::ranges::none_of(group, [](const auto& e) { return e.slack_ps < e.margin_ps; })) {
      continue;
    }
    std::map<size_t, size_t> index{
        {0, 0}
    };
    std::vector<size_t> global{0};
    auto local = [&](size_t v) {
      const auto [it, added] = index.try_emplace(v, global.size());
      if (added) {
        global.push_back(v);
      }
      return it->second;
    };
    auto constraints = group;
    for (auto& e : constraints) {
      e.from = local(e.from);
      e.to = local(e.to);
    }
    // Longest-path relaxation gives the least nonnegative delays satisfying
    // x[to] >= x[from] + required gain. A positive cycle is infeasible.
    const auto feasible = [&](double fraction) {
      std::vector<double> x(global.size(), 0);
      for (size_t iteration = 0; iteration < global.size(); ++iteration) {
        bool changed = false;
        for (const auto& e : constraints) {
          const double gap = e.margin_ps - e.slack_ps;
          const double arrival = x[e.from] + (gap > 0 ? fraction * gap : gap);
          if (arrival <= x[e.to] + 1e-7) {
            continue;
          }
          if (arrival > budgets[global[e.to]] + 1e-7) {
            return false;
          }
          x[e.to] = arrival;
          changed = true;
        }
        if (!changed) {
          for (size_t i = 1; i < x.size(); ++i) {
            result[global[i]] = x[i];
          }
          return true;
        }
      }
      return false;
    };
    if (feasible(1)) {
      continue;
    }
    double lo = 0, hi = 1;
    for (unsigned i = 0; i < 22; ++i) {
      double mid = (lo + hi) / 2;
      if (feasible(mid)) {
        lo = mid;
      } else {
        hi = mid;
      }
    }
  }
  return result;
}

std::vector<double> setup_aims(const std::vector<Leaf_slack_edge>& edges, const std::vector<double>& slack_ps, const std::vector<Leaf_clock>& clocks,
                               double share) {
  const auto clock = [&](const Leaf_slack_edge& e) -> const Leaf_clock& { return clocks.at(e.to ? e.to : e.from); };
  const auto group = [&](const Leaf_slack_edge& e) { return std::pair{clock(e).id, !e.from || !e.to}; };
  std::map<std::pair<size_t, bool>, double> worst;
  for (size_t i = 0; i < edges.size(); ++i) {
    if (!edges[i].hold) {
      auto& slack = worst[group(edges[i])];
      slack = std::min(slack, slack_ps.at(i));
    }
  }
  std::vector<double> aim(edges.size(), 0);
  for (size_t i = 0; i < edges.size(); ++i) {
    if (const auto& e = edges[i]; !e.hold) {
      aim[i] = std::min(0., clock(e).period_ps - share * (clock(e).period_ps - worst.at(group(e))));
    }
  }
  return aim;
}

std::vector<double> balance_leaf_slacks(const std::vector<double>& budgets, const std::vector<size_t>& above, const std::vector<Leaf_slack_edge>& edges,
                                        const std::vector<Leaf_clock>& clocks, double share, double lowest_hold_ps) {
  if (budgets.empty() || budgets[0] != 0 || above.size() != budgets.size() || above[0] != 0) {
    throw std::invalid_argument("missing fixed clock vertex");
  }
  if (!clocks.empty() && clocks.size() != budgets.size()) {
    throw std::invalid_argument("missing clock of a leaf");
  }
  if (!std::isfinite(lowest_hold_ps) || lowest_hold_ps > 0) {
    throw std::invalid_argument("invalid hold floor");
  }
  struct Leaf {
    std::vector<uint32_t> captures, launches, early;  // setup into and out of the leaf, hold that a later arrival makes worse
    std::vector<uint32_t> below;
    double own = 0, shift = 0;  // its padding; its arrival, with what it inherits
  };
  std::vector<Leaf> leaves(budgets.size());
  double worst_hold = lowest_hold_ps;
  for (uint32_t i = 0; i < edges.size(); ++i) {
    const auto& e = edges[i];
    if (e.from >= budgets.size() || e.to >= budgets.size() || !std::isfinite(e.slack_ps) || !std::isfinite(e.margin_ps)) {
      throw std::invalid_argument("invalid leaf timing edge");
    }
    if (e.from == e.to) {
      continue;
    }
    if (e.hold) {
      leaves[e.from].early.push_back(i);
      worst_hold = std::min(worst_hold, e.slack_ps - e.margin_ps);
    } else {
      leaves[e.to].captures.push_back(i);
      leaves[e.from].launches.push_back(i);
    }
  }
  // A leaf can give up its own padding, but it cannot arrive earlier than its parent.
  // Apply the tightest descendant budget to each gate, including gates with no timing edges of their own.
  auto limit = budgets;
  for (uint32_t i = 1; i < above.size(); ++i) {
    if (above[i] >= above.size() || !std::isfinite(limit[i]) || limit[i] < 0) {
      throw std::invalid_argument("invalid clock leaf parent or arrival budget");
    }
    leaves[above[i]].below.push_back(i);
  }
  std::vector<uint32_t> order{0};
  for (size_t i = 0; i < order.size(); ++i) {
    for (auto child : leaves[order[i]].below) {
      order.push_back(child);  // gcc 14 takes a range insert here for an overflow
    }
  }
  if (order.size() != above.size()) {
    throw std::invalid_argument("clock leaves that drive each other");
  }
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    auto& parent = limit[above[*it]];
    parent = std::min(parent, limit[*it]);
  }
  const auto slack_of = [&](uint32_t i) { return edges[i].slack_ps - edges[i].margin_ps + leaves[edges[i].to].shift - leaves[edges[i].from].shift; };
  const auto least = [&](const std::vector<uint32_t>& paths) {
    double slack = std::numeric_limits<double>::infinity();
    for (auto i : paths) {
      slack = std::min(slack, slack_of(i));
    }
    return slack;
  };
  std::vector<double> aim(edges.size(), 0);  // the slack from which on a setup path asks for nothing
  // What a later arrival of the leaf leaves of the slack of the paths in `which`, over all leaves that move with it. A
  // leaf below a gate gives up its own padding first.
  const auto room = [&](auto&& self, uint32_t i, std::vector<uint32_t> Leaf::* which, double most) -> double {
    double slack = least(leaves[i].*which);
    if (slack > most) {
      for (auto j : leaves[i].below) {
        slack = std::min(slack, self(self, j, which, most - leaves[j].own) + leaves[j].own);
      }
    }
    return slack;
  };
  const auto move = [&](auto&& self, uint32_t i, double add) -> void {
    leaves[i].shift += add;
    for (auto j : leaves[i].below) {
      const double absorbed = std::min(leaves[j].own, add);
      leaves[j].own -= absorbed;
      if (add > absorbed) {
        self(self, j, add - absorbed);
      }
    }
  };
  // A step only moves arrivals later, and every term it reads grows with the arrival of the other leaves: the passes converge.
  const auto settle = [&] {
    constexpr unsigned most_passes = 500;
    constexpr double settled_ps = .05;
    for (unsigned pass = 0; pass < most_passes; ++pass) {
      double moved = 0;
      for (uint32_t i = 1; i < budgets.size(); ++i) {
        double lacking = 0;
        for (auto path : leaves[i].captures) {
          lacking = std::max(lacking, aim[path] - slack_of(path));
        }
        if (lacking <= 0) {
          continue;
        }
        const double captured = least(leaves[i].captures);
        const double add = std::min({lacking, (room(room, i, &Leaf::launches, captured) - captured) / 2, room(room, i, &Leaf::early, worst_hold) - worst_hold,
                                     limit[i] - leaves[i].shift});
        if (add > slack_epsilon_ps) {
          leaves[i].own += add;
          move(move, i, add);
          moved = std::max(moved, add);
        }
      }
      if (moved < settled_ps) {
        break;
      }
    }
  };
  settle();
  if (share > 0 && !clocks.empty()) {
    std::vector<double> reached;
    for (uint32_t i = 0; i < edges.size(); ++i) {
      reached.push_back(slack_of(i));
    }
    aim = setup_aims(edges, reached, clocks, share);
    if (std::ranges::any_of(aim, [](double slack) { return slack < 0; })) {
      // Again from the start, with the earliest arrivals that keep what this reached: a path slower than its aim stays as slow as it is now,
      // and any other one may come down to the aim. The arrivals so far meet all of that, so no leaf ends up later.
      std::vector<double> behind(edges.size());  // how much later than `from` the leaf `to` has to be
      for (uint32_t i = 0; i < edges.size(); ++i) {
        const auto& e = edges[i];
        behind[i] = std::min(e.hold ? worst_hold : aim[i], slack_of(i)) - (e.slack_ps - e.margin_ps);
      }
      for (auto& leaf : leaves) {
        leaf.shift = 0;
      }
      bool moved = true;
      for (size_t pass = 0; moved && pass < leaves.size(); ++pass) {
        moved = false;
        const auto wait = [&](size_t i, double arrival) {
          if (i && arrival > leaves[i].shift + slack_epsilon_ps / 100) {
            leaves[i].shift = arrival;
            moved = true;
          }
        };
        for (uint32_t i = 0; i < edges.size(); ++i) {
          if (edges[i].from != edges[i].to) {
            wait(edges[i].to, leaves[edges[i].from].shift + behind[i]);
          }
        }
        for (const auto i : order) {
          wait(i, leaves[above[i]].shift);
        }
      }
      for (uint32_t i = 1; i < leaves.size(); ++i) {
        leaves[i].own = std::max(0., leaves[i].shift - leaves[above[i]].shift);
      }
    }
  }
  std::vector<double> delay;
  for (const auto& leaf : leaves) {
    delay.push_back(leaf.own);
  }
  return delay;
}

Leaf_parts split_leaves(const std::vector<Leaf_pin>& pins, const std::map<uint64_t, Leaf_wait>& leaves, double most_wait_ps) {
  constexpr double inf = std::numeric_limits<double>::infinity();
  std::map<uint64_t, std::vector<const Leaf_pin*>> members;
  for (const auto& pin : pins) {
    members[pin.leaf].push_back(&pin);
  }
  // How much a pin asks for a later clock. -inf: it captures nothing, or has to stay.
  const auto need = [](const Leaf_pin* pin) { return pin->movable ? -pin->capture_ps : -inf; };
  Leaf_parts result;
  const auto keep_together = [&](std::span<const Leaf_pin* const> group) {
    const auto first = std::ranges::min(group, {}, &Leaf_pin::pin)->pin;
    for (const auto* pin : group) {
      result.part.emplace(pin->pin, first);
    }
  };
  for (auto& [leaf, group] : members) {
    size_t cut = 0;
    if (const auto state = leaves.find(leaf); state != leaves.end()) {
      const auto& wait = state->second;
      // The slack that pins get for the paths they capture, at the arrival within reach where the ones they launch are as late.
      const auto captured = [&](double capture, double launch) {
        const double earliest = -wait.now_ps, latest = std::max(earliest, most_wait_ps - wait.now_ps);
        return capture == inf ? inf : capture + std::clamp((launch - capture) / 2, earliest, latest);
      };
      // When some pins wait and the others do not, those with the slowest paths wait. So only the cuts in this order count.
      std::ranges::sort(group, {}, [&](const Leaf_pin* pin) { return std::tuple{need(pin), pin->pin}; });
      std::vector<double> stay(group.size() + 1);  // of the first i pins
      double capture = inf, launch = inf;
      const auto add = [&](const Leaf_pin* pin) {
        capture = std::min(capture, pin->capture_ps);
        launch = std::min(launch, pin->launch_ps);
        return captured(capture, launch);
      };
      stay[0] = inf;
      for (size_t i = 0; i < group.size(); ++i) {
        stay[i + 1] = add(group[i]);
      }
      const double whole = stay.back();
      capture = launch = inf;
      std::pair<double, double> chosen{-inf, -inf};  // the slack, and the difference between the pins on both sides of the cut
      for (size_t i = group.size(); i-- > 1 && need(group[i]) != -inf;) {
        const double before = need(group[i - 1]);
        const std::pair value{std::min(stay[i], add(group[i])), before == -inf ? 0. : need(group[i]) - before};
        if (value > chosen) {
          chosen = value;
          cut = i;
        }
      }
      if (std::min(chosen.first, wait.aim_ps) < whole + wait.least_gain_ps) {
        cut = 0;
      }
    }
    if (cut) {
      ++result.splits;
      keep_together(std::span(group).first(cut));
      keep_together(std::span(group).subspan(cut));
    } else {
      keep_together(group);
    }
  }
  return result;
}

Leaf_parts split_launches(const std::vector<Leaf_pin>& pins, const std::map<uint64_t, double>& leaves) {
  const auto part = [&](const Leaf_pin& pin) {
    const auto aim = leaves.find(pin.leaf);
    return std::pair{pin.leaf, aim != leaves.end() && pin.movable && pin.launch_ps < aim->second};
  };
  std::map<std::pair<uint64_t, bool>, uint64_t> first;
  for (const auto& pin : pins) {
    auto& least = first.try_emplace(part(pin), pin.pin).first->second;
    least = std::min(least, pin.pin);
  }
  Leaf_parts result;
  for (const auto& pin : pins) {
    result.part.emplace(pin.pin, first.at(part(pin)));
    if (part(pin).second) {
      result.launches.insert(pin.pin);
    }
  }
  for (const auto& [key, pin] : first) {
    result.splits += key.second && first.contains({key.first, false});
  }
  return result;
}

bool leaf_delays_pay(const Tree_slack& before, const Tree_slack& after, double path_ps) {
  const double alike_ps = 1e-3 * path_ps;
  const double gain = std::min(0., after.setup) - std::min(0., before.setup), loss = std::min(0., before.hold) - std::min(0., after.hold);
  if (gain - std::max(0., loss) > alike_ps) {
    return true;
  }
  return gain > -alike_ps && loss < alike_ps && after.setup_tns > before.setup_tns + slack_epsilon_ps;
}

double wait_correction_ps(double missing_ps, double wait_ps, double most_share, double path_ps) {
  return std::clamp(missing_ps, 0., std::max(.03 * path_ps, most_share * wait_ps));
}

std::map<uint64_t, unsigned> sibling_hold_drives(const Schedule_leaf& target, const std::map<Pin_label, Schedule_leaf>& captures, const Endpoint_hold& before,
                                                 const Endpoint_hold& after, double hold_margin_ps) {
  std::map<uint64_t, unsigned> drives;
  if (target.parent.empty() || target.fixed || before.size() != after.size()) {
    return drives;
  }
  for (const auto& [pin, slack] : before) {
    const auto trial = after.find(pin);
    if (trial == after.end()) {
      return {};
    }
    if (std::min<double>(slack, hold_margin_ps) - trial->second <= slack_epsilon_ps) {
      continue;
    }
    const auto capture = captures.find(pin);
    if (capture == captures.end()) {
      return {};
    }
    const auto& leaf = capture->second;
    if (leaf.fixed || leaf.parent != target.parent || leaf.anchor == target.anchor || leaf.steps == std::numeric_limits<unsigned>::max()) {
      return {};
    }
    drives.emplace(leaf.anchor, leaf.steps + 1);
  }
  return drives;
}

static void record_violation(std::optional<Clock_bound_violation>& worst, const Pin_label& pin, double reference, double trial, double limit, double excess) {
  if (!worst || excess > worst->excess_ps) {
    worst = Clock_bound_violation{pin, reference, trial, limit, excess};
  }
}

// A pin's worst slack can improve while the opposite transition or a
// different corner acquires a new failure. Keep each active check separate.
Gate_slack_check check_gate_slacks(const std::vector<Clock_slack_view>& before, const std::vector<Clock_slack_view>& after, double hold_margin_ps) {
  Gate_slack_check result;
  if (before.size() != after.size()) {
    return {};
  }
  for (size_t i = 0; i < before.size(); ++i) {
    const auto& a = before[i];
    const auto& b = after[i];
    if (a.corner != b.corner || a.hold != b.hold || a.pins.size() != b.pins.size()) {
      return {};
    }
    auto& worst = a.hold ? result.hold : result.setup;
    auto next = b.pins.begin();
    for (const auto& [pin, prior] : a.pins) {
      if (pin != next->first) {
        return {};
      }
      for (unsigned edge = 0; edge < 2; ++edge) {
        const double old = prior[edge], trial = next->second[edge];
        if (!std::isfinite(old) || !std::isfinite(trial)) {
          return {};
        }
        const double floor = std::min(old, a.hold ? hold_margin_ps : 0.);
        const double loss = floor - trial;
        if (loss > slack_epsilon_ps && (!worst || loss > worst->excess_ps)) {
          worst = Clock_bound_violation{pin, old, trial, floor, loss, a.corner, edge ? "fall" : "rise"};
        }
      }
      ++next;
    }
  }
  result.same_coverage = true;
  return result;
}

std::string_view pulse_regression(const Sink_arrivals& before, const Sink_arrivals& after) {
  const auto compare = [](std::span<const float> was, std::span<const float> now) -> std::string_view {
    constexpr float unchecked = std::numeric_limits<float>::quiet_NaN();
    for (size_t i = 0; i < std::max(was.size(), now.size()); ++i) {
      const float a = i < was.size() ? was[i] : unchecked;
      const float b = i < now.size() ? now[i] : unchecked;
      if (std::isnan(b) ? !std::isnan(a) : std::isinf(b) && b > 0 && std::isfinite(a)) {
        return "missing_pulse_check";
      }
      if (b < (a < 0 ? a : 0.f) - slack_epsilon_ps) {
        return "pulse_width";
      }
    }
    return "";
  };
  // A pin that the edit removes takes its pulse along. One that it adds only has to meet the limits that it has itself.
  for (const auto& [pin, now] : after) {
    const auto it = before.find(pin);
    if (const auto failure = compare(it == before.end() ? std::span<const float>{} : it->second.pulse_slack_ps, now.pulse_slack_ps); !failure.empty()) {
      return failure;
    }
  }
  return "";
}

// The timing graph is rebuilt for every trial. Compare the same physical pins,
// domains and corners. Global WNS and TNS cannot detect one hold failure replacing another.
Clock_bound_check check_clock_bounds(const Endpoint_hold& current_hold, const Endpoint_hold& trial_hold, const Sink_arrivals& original,
                                     const Sink_arrivals& arrivals, double period_fraction, double hold_margin_ps) {
  Clock_bound_check check;
  if (current_hold.size() != trial_hold.size() || original.size() != arrivals.size()) {
    return check;
  }
  for (const auto& [pin, prior] : current_hold) {
    const auto it = trial_hold.find(pin);
    if (it == trial_hold.end()) {
      return check;
    }
    const auto floor = std::min<double>(prior, hold_margin_ps);
    const auto shortfall = floor - it->second;
    if (shortfall > slack_epsilon_ps) {
      record_violation(check.hold, pin, prior, it->second, floor, shortfall);
    }
  }
  for (const auto& [pin, base] : original) {
    const auto it = arrivals.find(pin);
    if (it == arrivals.end() || it->second.clock != base.clock || it->second.period_ps != base.period_ps
        || it->second.arrivals.size() != base.arrivals.size()) {
      return check;
    }
    const auto limit = base.period_ps * period_fraction;
    for (size_t i = 0; i < base.arrivals.size(); ++i) {
      const double delta = std::abs(static_cast<double>(it->second.arrivals[i]) - base.arrivals[i]);
      if (!std::isfinite(delta)) {
        return check;
      }
      check.max_shift_ps = std::max(check.max_shift_ps, delta);
      if (delta - limit > slack_epsilon_ps) {
        record_violation(check.offset, pin, base.arrivals[i], it->second.arrivals[i], limit, delta - limit);
      }
    }
  }
  check.same_coverage = true;
  return check;
}
}  // namespace livehd::placement
