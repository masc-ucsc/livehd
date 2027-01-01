// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "frozen_sizer.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <ranges>
#include <stdexcept>

#include "pass/timing/critical_targets.hpp"

namespace livehd::tmap {
namespace fast = timing::fast;
namespace {

constexpr auto none = fast::no_index;
enum class State : uint8_t { relax, hold, grow };

struct Model {
  float resistance = 0, intrinsic = 0;
  uint32_t output = none;
};

// Use one reference point for all alternatives. Both axes come from the
// supplied design and library. The model ranks a step, never signs it off.
std::vector<Model> characterize(const fast::Netlist& nl, const fast::Engine& engine) {
  const auto& types = nl.types();
  double slew = 0, load = 0;
  size_t count = 0;
  for (const auto pin : nl.order()) {
    if (nl.is_driver(pin) && nl.net_of(pin) != none && !engine.clock_network(pin)) {
      const auto s = engine.slew(pin, 0, 0), l = engine.net_load_ff(nl.net_of(pin), 0);
      if (std::isfinite(s) && l > 0) {
        ++count;
        slew += s;
        load += l;
      }
    }
  }
  const float reference = count ? load / count : 0;
  const float transition = count ? slew / count : 0;
  std::vector<Model> models(types.types());
  for (uint32_t type = 0; type < models.size(); ++type) {
    auto& model = models[type];
    for (const auto& arc : types.arcs(type)) {
      if (arc.kind != fast::Arc_kind::combinational && arc.kind != fast::Arc_kind::launch) {
        continue;
      }
      model.output = arc.to;
      for (unsigned t : {0u, 1u}) {
        const auto table = types.table(arc, 0, 0, t);
        if (table == none || reference <= 0) {
          continue;
        }
        const auto delay = [&](float l) { return types.lookup(table, {transition, l}); };
        model.resistance = std::max(model.resistance, (delay(1.5f * reference) - delay(.5f * reference)) / reference);
        model.intrinsic = std::max(model.intrinsic, delay(0));
      }
    }
  }
  return models;
}

struct Load {
  float root = 0, leaf = 0;
  State state = State::hold;
  uint32_t buffer = none;
};

struct Change {
  uint32_t net;
  bool buffered;
  float delta;
};

struct Check {
  uint32_t endpoint;
  float setup, hold;
};

}  // namespace

void size_frozen(fast::Synth_timing& session, const fast::Report_inputs& inputs, const Design_size_options& options, const Size_plan::Groups& groups,
                 const std::vector<uint8_t>& editable, const std::vector<Drive_steps>& steps, Design_size_stats& stats, uint64_t& spent) {
  using Clock = std::chrono::steady_clock;
  auto& nl = *session.bound().netlist;
  const auto& types = nl.types();
  const auto& policy = *inputs.critical_targets;
  auto& log = stats.frozen;
  stats.population = std::ranges::count(session.engine().timed_combinational(), 1);
  if (!stats.population || !stats.searched || policy.max_cell_percent <= 0) {
    return;
  }
  const auto ceiling = std::max<size_t>(1, stats.population * policy.max_cell_percent / 100);
  const auto [gain, tie, loss] = Least_change(session.engine());
  const auto models = characterize(nl, session.engine());
  std::vector<uint32_t> group_of(nl.cells(), none), outputs(nl.cells(), none);
  for (uint32_t g = 0; g < groups.size(); ++g) {
    if (!editable[g]) {
      continue;
    }
    for (const auto c : groups[g]) {
      group_of[c] = g;
    }
  }
  std::vector<uint32_t> order;
  std::vector<bool> seen(groups.size()), held(groups.size());
  for (const auto pin : nl.order() | std::views::reverse) {
    const auto c = nl.cell_of(pin), g = group_of[c];
    if (g == none || !nl.is_driver(pin)) {
      continue;
    }
    if (nl.net_of(pin) == none || outputs[c] != none || session.engine().clock_network(pin)) {
      held[g] = true;
      continue;
    }
    outputs[c] = pin;
    if (!seen[g]) {
      order.push_back(g);
      seen[g] = true;
    }
  }
  // The final check of the sizer compares with the design as it is now, so several batches together have to stay within its limits.
  // Unplaced, the clock tree is still to come and can be padded: a short path may lose a share of the longest one.
  const auto first = session.engine().report();
  std::vector<float> hold_floor(nl.pins(), -std::numeric_limits<float>::infinity());
  for (const auto pin : session.engine().endpoint_pins()) {
    if (const auto slack = session.engine().hold_slack(pin); std::isfinite(slack)) {
      hold_floor[pin] = std::min(0.f, slack) - (inputs.placed && !inputs.hold_liberty_text.empty() ? 10 : 50) * loss;
    }
  }
  const auto time_design = [&] {
    const auto start = Clock::now();
    stats.tree_work.add(session.engine().tree_work());
    spent += session.engine().edit_work();
    session.evaluate();
    ++stats.evaluations;
    session.engine().replan_edited_trees(bool(inputs.virtual_data_limits));
    ++log.evaluations;
    log.sta_ms += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };
  std::vector<int8_t> last(groups.size());
  std::vector<Change> changes;
  std::vector<size_t> offset(2 * nl.nets(), none);
  const auto cap = [&](uint32_t type, uint32_t pin) { return std::max(types.pin_cap(type, pin, 0, 0), types.pin_cap(type, pin, 0, 1)); };
  const auto fits = [&](uint32_t type, uint32_t pin, float load) {
    const auto maximum = types.max_capacitance(type, pin, 0);
    return maximum <= 0 || load <= maximum * (1 - inputs.limit_margin);
  };
  // At most three batches, including at most one retry. An empty sweep
  // never starts an evaluation. The final engine is shared with publication.
  for (unsigned epoch = 0; epoch < 3 && !stats.stopped && !stats.work_limited; ++epoch) {
    auto& engine = session.engine();
    const auto window = endpoint_window(engine, policy.window_percent, stats.endpoint_window);
    if (!window || !std::isfinite(window->slack_limit)) {
      break;
    }
    const auto before = engine.report();
    const auto limit = window->slack_limit, worst = engine.wns(), total = engine.tns();
    const auto floor = std::min(0.f, worst);  // of a failing endpoint, as in the path trials
    const bool single = engine.critical_relations() == 1;
    const auto deficit = single ? engine.tns_below(limit) : total;
    const auto room = single ? std::vector<float>{} : engine.window_room(policy.window_percent);
    const auto spare = [&](uint32_t pin) { return single ? engine.slack(pin) - limit : room[pin]; };
    std::vector<Load> loads(nl.nets());
    for (uint32_t n = 0; n < nl.nets(); ++n) {
      const auto driver = nl.driver_of(n);
      if (driver == none) {
        continue;
      }
      auto& l = loads[n];
      l.root = engine.net_load_ff(n, 0);
      l.buffer = engine.planned_tree(n).buffer;
      if (l.buffer != none) {
        l.leaf = engine.virtual_leaf_load_ff(n, 0);
      }
      const auto slack = engine.slack(driver);
      if (std::isfinite(slack) && !engine.clock_network(driver)) {
        l.state = spare(driver) > 0 ? State::relax : slack < 0 ? State::grow : State::hold;
      }
    }
    std::vector<uint32_t> visits;
    std::vector<State> states(groups.size(), State::relax);
    std::vector<float> share(groups.size(), std::numeric_limits<float>::infinity());
    float period = 0;
    for (const auto& clock : before.clocks) {
      period = std::max(period, clock.period_ps);
    }
    for (const auto g : order) {
      if (held[g]) {
        continue;
      }
      bool late_load = false;
      for (const auto c : groups[g]) {
        const auto pin = outputs[c];
        if (pin == none) {
          held[g] = true;
          break;
        }
        const auto type = nl.type_of(c);
        const auto& net = loads[nl.net_of(pin)];
        states[g] = std::max(states[g], net.state);
        if (net.state != State::relax) {
          continue;
        }
        const auto delay = models[type].intrinsic + models[type].resistance * net.root;
        const auto path = std::max(delay, period - engine.slack(pin));
        share[g] = std::min(share[g], path > 0 ? spare(pin) * delay / path : 0.f);
        if (!options.frozen_handoff) {
          for (uint32_t p = 0; p < types.type(type).pin_count; ++p) {
            const auto input = nl.pin(c, p), n = nl.net_of(input);
            late_load |= !nl.is_driver(input) && n != none && loads[n].state == State::grow;
          }
        }
      }
      if (!held[g] && (states[g] == State::grow || (states[g] == State::relax && (options.frozen_handoff || late_load)))) {
        visits.push_back(g);
      }
    }
    stats.candidates += visits.size();
    std::vector<int8_t> direction(groups.size());
    std::vector<std::pair<uint32_t, uint32_t>> moved;
    std::vector<std::pair<uint32_t, uint32_t>> samples;
    double area_delta = -engine.virtual_buffer_area();
    auto next_turn = none;  // the group that the ceiling kept out of the last sweep
    const auto sweep_count = log.retries ? 1u : options.frozen_sweeps;
    for (unsigned sweep = 0; sweep < sweep_count && !stats.stopped && !stats.work_limited; ++sweep) {
      size_t altered = 0;
      if (visits.empty()) {
        break;
      }
      ++stats.sweeps;
      if (next_turn != none) {
        std::ranges::rotate(visits, std::ranges::find(visits, next_turn));
        next_turn = none;
      }
      for (const auto g : visits) {
        if (held[g]) {
          continue;
        }
        if (altered >= ceiling) {
          next_turn = g;
          break;
        }
        if (stats.work_limit && spent + engine.edit_work() - log.sample_work >= stats.work_limit) {
          stats.work_limited = true;
          break;
        }
        if (options.admit && !options.admit()) {
          stats.stopped = true;
          break;
        }
        ++log.visits;
        spent += groups[g].size();
        const auto current = nl.type_of(groups[g].front());
        const auto& step = steps[current];
        const bool relax = states[g] == State::relax;
        // Only strength, load and the frozen flags are read here. Repeated
        // inputs of one cell (and repeated occurrences) charge one driver.
        const auto score = [&](uint32_t next) {
          for (const auto& change : changes) {
            offset[2 * change.net + change.buffered] = none;
          }
          changes.clear();
          float value = 0, cost = 0;
          for (const auto c : groups[g]) {
            const auto pin = outputs[c], net = nl.net_of(pin);
            const auto& l = loads[net];
            if (!fits(next, nl.local_of(pin), l.root) || (l.buffer == none && steps[next].fanout && nl.sinks_of(net).size() > steps[next].fanout)) {
              return -std::numeric_limits<float>::infinity();
            }
            const auto saved = (models[current].resistance - models[next].resistance) * l.root;
            if (l.state == State::grow) {
              value += saved;
            }
            cost = std::max(cost, -saved);
            for (uint32_t p = 0; p < types.type(current).pin_count; ++p) {
              const auto input = nl.pin(c, p), n = nl.net_of(input);
              if (nl.is_driver(input) || n == none || nl.driver_of(n) == none) {
                continue;
              }
              const auto delta = cap(next, p) - cap(current, p);
              const bool leaf = loads[n].buffer != none && !engine.virtual_root_sink(input);
              if (delta) {
                auto& i = offset[2 * n + leaf];
                if (i == none) {
                  i = changes.size();
                  changes.push_back({n, leaf, delta});
                } else {
                  changes[i].delta += delta;
                }
              }
            }
          }
          if (relax && cost > share[g]) {
            return -std::numeric_limits<float>::infinity();
          }
          for (const auto& change : changes) {
            const auto& l = loads[change.net];
            const auto driver = nl.driver_of(change.net);
            const auto source = change.buffered ? l.buffer : nl.type_of(nl.cell_of(driver));
            const auto pin = change.buffered ? models[source].output : nl.local_of(driver);
            if (pin == none || (change.delta > 0 && !fits(source, pin, (change.buffered ? l.leaf : l.root) + change.delta))) {
              return -std::numeric_limits<float>::infinity();
            }
            if (l.state != State::relax) {
              value -= models[source].resistance * change.delta;
            }
          }
          return relax ? options.frozen_handoff ? types.type(current).area - types.type(next).area : value - cost : value;
        };
        const auto down = direction[g] <= 0 && step.weaker != none ? score(step.weaker) : 0.f;
        const auto up = !relax && direction[g] >= 0 && step.stronger != none ? score(step.stronger) : 0.f;
        if (std::max(down, up) <= (relax && options.frozen_handoff ? 0.f : gain)) {
          continue;
        }
        const auto next = up > down ? step.stronger : step.weaker;
        if (next == step.weaker && !relax && direction[g] >= 0 && step.stronger != none) {
          score(next);  // restore the input deltas belonging to the winning step
        }
        try {
          for (const auto c : groups[g]) {
            nl.retype(c, next);
          }
        } catch (const std::invalid_argument&) {
          held[g] = true;
          continue;
        }
        if (!direction[g]) {
          moved.emplace_back(g, current);
          direction[g] = up > down ? 1 : -1;
          if (options.frozen_sample && !epoch && !relax && samples.size() < 8) {
            samples.emplace_back(g, next);
          }
        }
        if (relax) {
          float cost = 0;
          for (const auto c : groups[g]) {
            cost = std::max(cost, (models[next].resistance - models[current].resistance) * loads[nl.net_of(outputs[c])].root);
          }
          share[g] -= cost;
        }
        for (const auto& change : changes) {
          auto& l = loads[change.net];
          (change.buffered ? l.leaf : l.root) += change.delta;
        }
        area_delta += (types.type(next).area - types.type(current).area) * groups[g].size();
        ++altered;
        ++log.moves;
      }
      if (!altered) {
        break;
      }
    }
    if (moved.empty()) {
      break;
    }
    // Install the chosen strengths as a single incremental transaction.
    // During scoring only the candidate types and frozen loads changed.
    auto restore = moved;
    for (auto& [g, old] : restore) {
      const auto chosen = nl.type_of(groups[g].front());
      for (auto c : groups[g]) {
        nl.retype(c, old);
      }
      old = chosen;
    }
    // Optional calibration only. Measure the sign of individual first
    // steps against the original design without changing the sweep.
    if (!samples.empty()) {
      const auto work = engine.edit_work();
      for (const auto& [g, next] : samples) {
        const auto mark = engine.mark();
        for (auto c : groups[g]) {
          engine.resize_cell(c, next);
        }
        const auto slack = engine.wns(), band = single ? engine.tns_below(limit) : engine.tns();
        log.agree += slack > worst + tie || (std::abs(slack - worst) <= tie && band > deficit + tie);
        ++log.samples;
        engine.rollback(mark);
      }
      log.sample_work = engine.edit_work() - work;
    }
    // Save checks of the last verified engine before replacing it. Pin
    // indices are stable because retype requires the same interface.
    std::vector<Check> checks;
    for (const auto pin : engine.endpoint_pins()) {
      checks.push_back({pin, engine.endpoint_setup_slack(pin), engine.hold_slack(pin)});
    }
    const auto electrical = engine.electrical_pins();
    ++log.epochs;
    stats.selected += moved.size();
    for (const auto& [g, old] : moved) {
      log.reversals += last[g] && last[g] != direction[g];
      stats.violating += states[g] == State::grow;
    }
    const auto improves = [&](fast::Engine& timing, float wns, float band) {
      const bool tied = std::abs(wns - worst) <= tie;
      return wns > worst + gain || (tied && band > deficit + gain)
             || (options.frozen_handoff && tied && band >= deficit - tie && area_delta + timing.virtual_buffer_area() < 0);
    };
    const auto start = Clock::now();
    const auto mark = engine.mark();
    engine.defer_required(true);
    {
      fast::Engine::Edit_group batch(engine);
      for (const auto& [g, chosen] : restore) {
        for (auto c : groups[g]) {
          engine.resize_cell(c, chosen);
        }
      }
    }
    const auto incremental_wns = engine.wns(), incremental_total = engine.tns();
    const auto incremental_band = single ? engine.tns_below(limit) : incremental_total;
    const bool verify = improves(engine, incremental_wns, incremental_band) && incremental_total >= total - tie && engine.preserves_setup(mark, 0, floor);
    log.incremental_ms += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    if (verify) {
      // A fixed-wire estimate can reject a batch. Only a fresh timing with
      // updated regions, loads, trees, electrical checks and hold can keep it.
      time_design();
    } else {
      ++log.screened;
    }
    auto& test = session.engine();
    const auto& report = test.report();
    const auto next = verify ? test.wns() : incremental_wns, sum = verify ? test.tns() : incremental_total;
    const auto band = verify ? (single ? test.tns_below(limit) : sum) : incremental_band;
    const bool better = verify && improves(test, next, band);
    bool legal = verify && report.endpoints == before.endpoints && report.unclocked_endpoints == before.unclocked_endpoints
                 && report.hold_computed == first.hold_computed && report.clocks.size() == before.clocks.size() && report.unsupported == before.unsupported
                 && next >= worst - tie && sum >= total - tie;
    for (size_t i = 0; legal && i < before.clocks.size(); ++i) {
      const auto& a = before.clocks[i];
      const auto& b = report.clocks[i];
      legal = b.endpoints == a.endpoints && !fails_more(b, first.clocks[i]);
    }
    // Exclude the changed cells on a failing path and changed side
    // loads, without blaming unrelated branches of the design.
    bool blamed = false;
    const auto blame = [&](uint32_t pin) {
      const auto hold = [&](uint32_t c) {
        const auto g = group_of[c];
        if (g != none && direction[g]) {
          held[g] = true;
          blamed = true;
        }
      };
      hold(nl.cell_of(pin));
      const auto net = nl.net_of(pin);
      if (net != none && nl.driver_of(net) != none) {
        hold(nl.cell_of(nl.driver_of(net)));
        for (auto sink : nl.sinks_of(net)) {
          hold(nl.cell_of(sink));
        }
      }
    };
    for (const auto& c : checks) {
      const auto setup = test.endpoint_setup_slack(c.endpoint), hold = test.hold_slack(c.endpoint);
      const bool failed_setup = std::isfinite(c.setup) && (!std::isfinite(setup) || setup < (c.setup < 0 ? floor : 0.f) - tie);
      const bool failed_hold = std::isfinite(c.hold) && (!std::isfinite(hold) || hold < hold_floor[c.endpoint] - tie);
      if (failed_setup || failed_hold || ((!legal || !better) && setup < c.setup - tie && setup <= limit)) {
        legal &= !failed_setup && !failed_hold;
        blame(c.endpoint);
        for (const auto& point : test.worst_path(c.endpoint)) {
          if (nl.is_driver(point.pin)) {
            blame(point.pin);
          }
        }
      }
    }
    for (const auto& excess : test.electrical_pins()) {
      const auto was = std::ranges::lower_bound(electrical, excess.pin, {}, &fast::Electrical_pin::pin);
      if (was == electrical.end() || was->pin != excess.pin || was->count < excess.count || was->excess + 1e-6 < excess.excess) {
        legal = false;
        blame(excess.pin);
      }
    }
    if (legal && better) {
      log.band_gain += band - deficit;
      for (const auto& [g, old] : moved) {
        last[g] = direction[g];
      }
      if (next_turn != none) {
        std::ranges::rotate(order, std::ranges::find(order, next_turn));
      }
      continue;
    }
    ++log.rejected;
    if (verify) {
      for (const auto& [g, old] : moved) {
        for (const auto c : groups[g]) {
          nl.retype(c, old);
        }
      }
      time_design();
    } else {
      engine.rollback(mark);
      engine.defer_required(false);
    }
    if (!blamed || log.retries || epoch == 2 || stats.stopped || stats.work_limited) {
      break;
    }
    ++log.retries;
  }
}

}  // namespace livehd::tmap
