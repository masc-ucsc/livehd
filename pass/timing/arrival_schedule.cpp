// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "arrival_schedule.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <stdexcept>
#include <tuple>

namespace livehd::timing::fast {

Arrival_schedule schedule_arrivals(std::span<const double> caps, std::span<const Arrival_edge> paths, double target_ps) {
  Arrival_schedule result;
  const auto n = caps.size();
  result.shift.assign(n, 0);
  result.earlier.assign(n, 0);
  result.later.assign(n, 0);
  if (!n || caps.front() != 0 || std::ranges::any_of(caps, [](double c) { return c < 0 || !std::isfinite(c); })) {
    throw std::invalid_argument("arrival schedule needs a fixed reference and finite nonnegative caps");
  }
  double low = target_ps, high = target_ps;
  std::vector<std::vector<size_t>> incoming(n), outgoing(n);
  for (size_t i = 0; i < paths.size(); ++i) {
    const auto& e = paths[i];
    if (e.from >= n || e.to >= n || !std::isfinite(e.slack_ps)) {
      throw std::invalid_argument("invalid arrival constraint");
    }
    if (!e.hold) {
      low = std::min(low, e.slack_ps);
      high = std::min(high, e.slack_ps + (e.from == e.to ? 0 : caps[e.from] + caps[e.to]));
    }
    incoming[e.to].push_back(i);
    outgoing[e.from].push_back(i);
  }
  // For a fixed setup floor, propagate the latest feasible shifts backwards
  // from each upper bound. Start at zero or that bound, whichever is earlier,
  // then delay only leaves that need it. A cycle with positive length is
  // infeasible. Bound the work even for very long nearly critical cycles.
  const auto attempt = [&](double floor) {
    std::vector<double> x(caps.begin(), caps.end());
    std::vector<size_t> parent(n), seen(n);
    size_t moves = 0, round = 0;
    // The last change of a shift came from its parent. Shifts that depend on each other form a cycle with positive length.
    const auto cyclic = [&] {
      round += n;
      for (size_t i = 1; i < n; ++i) {
        auto at = i;
        while (at && seen[at] < round) {
          seen[at] = round + i;
          at = parent[at];
        }
        if (at && seen[at] == round + i) {
          return true;
        }
      }
      return false;
    };
    std::vector<bool> queued(n);
    std::deque<size_t> queue;
    for (bool reverse : {true, false}) {
      for (size_t i = 0; i < n; ++i) {
        if (!reverse) {
          x[i] = std::min(0., x[i]);
        }
        parent[i] = 0;
        queue.push_back(i);
        queued[i] = true;
      }
      size_t work = 0;
      while (!queue.empty()) {
        const auto u = queue.front();
        queue.pop_front();
        queued[u] = false;
        for (const auto i : reverse ? incoming[u] : outgoing[u]) {
          if (++work > 64 * (n + paths.size())) {
            result.complete = false;
            return false;
          }
          const auto& e = paths[i];
          const auto v = reverse ? e.from : e.to;
          const auto delta = e.hold ? -std::max(0., e.slack_ps) : floor - e.slack_ps;
          const auto candidate = reverse ? x[u] - delta : x[u] + delta;
          if (reverse ? candidate >= x[v] - 1e-9 : candidate <= x[v] + 1e-9) {
            continue;
          }
          if (std::abs(candidate) > caps[v] + 1e-9) {
            return false;
          }
          x[v] = candidate;
          parent[v] = u;
          if (++moves % n == 0 && cyclic()) {
            return false;
          }
          if (!queued[v]) {
            queued[v] = true;
            queue.push_back(v);
          }
        }
      }
    }
    result.shift = std::move(x);
    return true;
  };
  if (high > low && attempt(high)) {
    low = high;
  } else {
    for (unsigned i = 0; result.complete && i < 24 && high - low > 1e-4; ++i) {
      const auto mid = (low + high) / 2;
      if (attempt(mid)) {
        low = mid;
      } else {
        high = mid;
      }
    }
  }
  result.worst_ps = low;
  // Split the remaining slack on each edge so independent implementations
  // of neighbouring leaves cannot both spend it.
  for (size_t i = 1; i < n; ++i) {
    result.earlier[i] = caps[i] + result.shift[i];
    result.later[i] = caps[i] - result.shift[i];
  }
  for (const auto& e : paths) {
    if (e.from == e.to) {
      continue;
    }
    const auto slack = (e.hold ? std::max(0., e.slack_ps) : e.slack_ps - low) + result.shift[e.to] - result.shift[e.from];
    const auto share = std::max(0., slack) / (e.from && e.to ? 2 : 1);
    result.later[e.from] = std::min(result.later[e.from], share);
    result.earlier[e.to] = std::min(result.earlier[e.to], share);
  }
  return result;
}

std::vector<double> group_credits(const Path_schedule& plan, std::span<const uint32_t> nets, double cap) {
  const size_t n = nets.size();
  std::vector<double> result(n);
  if (!plan.capped.complete || plan.capped.shift.size() != n || cap <= 0) {
    return result;
  }
  std::vector<bool> blocked(n), checked(n);
  for (const auto& e : plan.edges) {
    if (!e.to || !e.from) {
      blocked[e.from] = blocked[e.to] = true;
    } else if (e.hold) {
      checked[e.from] = checked[e.to] = true;
    }
  }
  std::map<std::pair<uint32_t, int>, std::vector<size_t>> bins;
  for (size_t i = 1; i < n; ++i) {
    const auto delta = plan.capped.shift[i];
    if (nets[i] != no_index && !blocked[i] && checked[i] && std::abs(delta) > .0001) {
      bins[{nets[i], int(std::copysign(1 + std::floor(std::abs(delta) * 4 / cap), delta))}].push_back(i);
    }
  }
  std::vector<size_t> group(n);
  std::vector<double> caps{0};
  for (const auto& [_, bits] : bins) {
    if (bits.size() >= 2) {
      for (auto i : bits) {
        group[i] = caps.size();
      }
      caps.push_back(cap);
    }
  }
  if (caps.size() == 1) {
    return result;
  }
  // Solve again after tying pins. Rounding or averaging the independent
  // answers can spend a neighbour's hold slack twice.
  auto edges = plan.edges;
  for (auto& e : edges) {
    e.from = group[e.from];
    e.to = group[e.to];
  }
  const auto tied = schedule_arrivals(caps, edges);
  if (tied.complete) {
    for (size_t i = 1; i < n; ++i) {
      result[i] = tied.shift[group[i]];
    }
  }
  return result;
}

namespace {
// A tight edge with no path back to its launch can gain by moving a
// downstream chain. Find strongly connected components without recursion.
void mark_cycles(Path_schedule& plan) {
  const auto n = plan.pins.size();
  plan.limiting.resize(plan.edges.size());
  if (!plan.free.complete) {
    return;
  }
  std::vector<std::vector<size_t>> forward(n), back(n);
  for (size_t i = 0; i < plan.edges.size(); ++i) {
    const auto& e = plan.edges[i];
    if (!e.hold && e.slack_ps + plan.free.shift[e.to] - plan.free.shift[e.from] <= plan.free.worst_ps + plan.noise_ps()) {
      plan.limiting[i] = true;
      forward[e.from].push_back(e.to);
      back[e.to].push_back(e.from);
    }
  }
  std::vector<size_t> order, component(n, n), stack;
  std::vector<bool> seen(n);
  for (size_t start = 0; start < n; ++start) {
    if (seen[start]) {
      continue;
    }
    stack.push_back(start);
    seen[start] = true;
    while (!stack.empty()) {
      const auto u = stack.back();
      if (forward[u].empty()) {
        stack.pop_back();
        order.push_back(u);
      } else {
        const auto v = forward[u].back();
        forward[u].pop_back();
        if (!seen[v]) {
          seen[v] = true;
          stack.push_back(v);
        }
      }
    }
  }
  while (!order.empty()) {
    const auto root = order.back();
    order.pop_back();
    if (component[root] != n) {
      continue;
    }
    component[root] = root;
    stack.push_back(root);
    while (!stack.empty()) {
      const auto u = stack.back();
      stack.pop_back();
      for (auto v : back[u]) {
        if (component[v] == n) {
          component[v] = root;
          stack.push_back(v);
        }
      }
    }
  }
  for (size_t i = 0; i < plan.edges.size(); ++i) {
    const auto& e = plan.edges[i];
    plan.limiting[i] = plan.limiting[i] && component[e.from] == component[e.to];
  }
}
}  // namespace

Path_schedule trace_schedule(Engine& engine, const Netlist& netlist, double fraction, bool credits, bool analyze) {
  Path_schedule plan;
  const bool grouped = credits && engine.constraints().single_full_cycle_period();
  if (!grouped && !analyze) {
    return plan;
  }
  for (const auto& clock : engine.constraints().clocks) {
    if (std::isfinite(clock.period_ps) && clock.period_ps > 0 && (plan.period_ps == 0 || clock.period_ps < plan.period_ps)) {
      plan.period_ps = clock.period_ps;
    }
  }
  if (plan.period_ps == 0) {
    plan.skipped = "no clock period";
    return plan;
  }
  plan.pins.push_back(no_index);
  std::vector<size_t> index(netlist.pins());
  const auto at = [&](uint32_t pin) -> size_t {
    if (pin == no_index || !engine.clock_network(pin) || !netlist.pin_type(pin).clock) {
      return 0;
    }
    if (!index[pin]) {
      index[pin] = plan.pins.size();
      plan.pins.push_back(pin);
    }
    return index[pin];
  };
  engine.settle();
  for (auto pin : engine.endpoint_pins()) {
    const auto slack = engine.endpoint_setup_slack(pin);
    if (std::isfinite(slack) && engine.endpoint_path_covers_worst(pin)) {
      const auto path = engine.worst_path(pin);
      const auto clocks = engine.capture_pins(pin);
      if (!path.empty() && clocks.size() <= 1) {
        plan.edges.push_back({at(path.front().pin), clocks.empty() ? 0 : at(clocks.front()), slack, false, pin});
      }
    }
    if (std::isfinite(engine.hold_slack(pin))) {
      const auto hold = engine.worst_hold_path(pin);
      if (std::isfinite(hold.slack_ps)) {
        plan.edges.push_back({at(hold.capture), at(hold.launch), hold.slack_ps, true, pin});
      }
    }
  }
  if (std::ranges::all_of(plan.edges, &Arrival_edge::hold)) {
    plan.skipped = "no setup check";
    return plan;
  }
  std::vector<double> caps(plan.pins.size(), plan.period_ps * fraction);
  caps[0] = 0;
  plan.capped = schedule_arrivals(caps, plan.edges);
  if (grouped && !engine.report().unsupported_clock_phase) {
    std::vector<uint32_t> nets(plan.pins.size(), no_index);
    for (size_t i = 1; i < nets.size(); ++i) {
      const auto pin = plan.pins[i];
      if (netlist.types().type(netlist.type_of(netlist.cell_of(pin))).sequential) {
        nets[i] = netlist.net_of(pin);
      }
    }
    plan.credit = group_credits(plan, nets, plan.period_ps * fraction);
  }
  if (!analyze) {
    return plan;
  }
  // At most one delay per vertex on a simple path. Removing the shift
  // limit and hold checks gives an optimistic loop and port-chain bound.
  auto setup = plan.edges;
  std::erase_if(setup, [](const auto& e) { return e.hold; });
  double span = plan.period_ps;
  for (const auto& e : setup) {
    span += std::abs(e.slack_ps) + plan.period_ps;
  }
  std::fill(caps.begin() + 1, caps.end(), span);
  plan.free = schedule_arrivals(caps, setup, plan.period_ps);
  mark_cycles(plan);
  return plan;
}

}  // namespace livehd::timing::fast
