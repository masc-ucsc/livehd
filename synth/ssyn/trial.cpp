// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <set>

#include "timer.hpp"

namespace livehd::ssyn {
// Accumulate the load of every branch before propagating arrival and slew.
// Revisit the upstream drive after a downstream pin substitution.
Plan size_plan(const Window& w, const Library& lib, const fast::Cell_types& types, Plan plan) {
  for (unsigned round = 0; round < 2; ++round) {
    std::vector<Port> nets = w.inputs;
    nets.resize(w.net(plan.steps.size()));
    for (unsigned k = 0; k < w.outputs.size(); ++k) {
      auto& data = nets[plan.outputs[k]];
      data.load += w.outputs[k].load;
      data.readers += w.outputs[k].readers;
    }
    for (const auto& step : plan.steps) {
      const auto& m = lib.types[step.type];
      for (unsigned j = 0; j < step.pins.size(); ++j) {
        auto& d = nets[step.pins[j]];
        ++d.readers;
        if (m.gate != none) {
          d.load += lib.cells.gate(m.gate).cap[j];
        } else if (auto id = types.find(m.name); id != none) {
          if (auto pin = types.find_pin(id, m.inputs[j]); pin != none) {
            d.load += std::max(types.pin_cap(id, pin, 0, 0), types.pin_cap(id, pin, 0, 1));
          }
        }
      }
    }
    for (unsigned i = 0; i < plan.steps.size(); ++i) {
      auto& s = plan.steps[i];
      auto& out = nets[w.net(i)];
      const auto& base = lib.types[s.type];

      double best = std::numeric_limits<double>::infinity();
      bool best_legal = false;
      auto consider = [&](unsigned id, const Pins& pins) {
        // Paired masters share input capacitance. Evaluate both lanes at
        // their individual loads before selecting a single physical cell.
        if (base.gate == none) {
          const auto& m = lib.types[id];
          auto type = types.find(m.name);
          if (type == none) {
            return;
          }
          std::array<float, 2> arrivals{}, slews{};
          float latest = 0;
          for (unsigned lane = 0; lane < 2; ++lane) {
            const auto& data = nets[w.net(i, lane)];
            if (!data.readers) {
              continue;
            }
            auto output = types.find_pin(type, m.outputs[lane]);
            if (output == none) {
              return;
            }
            bool valid = false;
            for (auto& arc : types.arcs_into(type, output)) {
              if (arc.kind != fast::Arc_kind::combinational) {
                continue;
              }
              auto it = std::ranges::find(m.inputs, types.pin(type, arc.from).name);
              if (it == m.inputs.end()) {
                continue;
              }
              const auto& input = nets[pins[it - m.inputs.begin()]];
              fast::Query q{input.slew, data.load};
              for (unsigned edge = 0; edge < 2; ++edge) {
                auto delay = types.table(arc, 0, 0, edge);
                if (delay == none) {
                  continue;
                }
                valid = true;
                arrivals[lane] = std::max(arrivals[lane], input.arrival + types.lookup(delay, q));
                auto slew = types.table(arc, 0, 1, edge);
                if (slew != none) {
                  slews[lane] = std::max(slews[lane], types.lookup(slew, q));
                }
              }
            }
            if (!valid) {
              return;
            }
            latest = std::max(latest, arrivals[lane]);
          }
          if (latest < best) {
            best = latest;
            s.type = id;
            s.pins = pins;
            for (unsigned l = 0; l < 2; ++l) {
              nets[w.net(i, l)].arrival = arrivals[l];
              nets[w.net(i, l)].slew = slews[l];
            }
          }
          return;
        }
        const auto& g = lib.cells.gate(lib.types[id].gate);
        // With every strength over its limits keep the fastest one, and its
        // arrival. Later cells must not see this net switch at time zero.
        const bool legal = !(g.max_fanout && out.readers > *g.max_fanout) && !(g.max_capacitance_ff && out.load > *g.max_capacitance_ff);
        float arrival = 0, slew = 0;
        for (unsigned j = 0; j < pins.size(); ++j) {
          const auto& a = nets[pins[j]];
          arrival = std::max(arrival, a.arrival + g.loaded_delay(j, a.slew, out.load));
          liberty::timing::Query q;
          q.input_slew_ps = a.slew;
          q.output_load_ff = out.load;
          for (const auto& table : g.arcs[j].slew) {
            slew = std::max(slew, static_cast<float>(table.lookup(q)));
          }
        }
        if (legal != best_legal ? legal : arrival < best) {
          best = arrival;
          best_legal = legal;
          s.type = id;
          s.pins = pins;
          out.arrival = arrival;
          out.slew = slew;
        }
      };
      auto original = s.pins;
      for (auto id : base.strengths) {
        consider(id, original);
        for (auto [a, b] : base.swaps) {
          std::swap(original[a], original[b]);
          consider(id, original);
          std::swap(original[a], original[b]);
        }
      }
    }
  }
  return plan;
}

// Setup-only ranking on the bound timing graph. The full graph trial below
// independently verifies hold, constraints, fanout and electrical limits.
std::optional<Score> trial(Timer& timer, const Library& lib, std::span<const Change> changes, bool keep) {
  auto& e = timer.timing.engine();
  auto& nl = *timer.timing.bound().netlist;
  auto at = e.mark();
  struct Rollback {
    fast::Engine& engine;
    size_t mark;
    bool keep = false;
    ~Rollback() {
      engine.group_edits(false);
      if (!keep) {
        engine.rollback(mark);
      }
      engine.defer_required(false);
      engine.replan_edited_trees(false);
    }
  } rollback{e, at};
  e.replan_edited_trees(true);
  e.defer_required(true);
  e.group_edits(true);
  double area = timer.cell_area;
  // A kept trial appends cells but leaves the replaced cells in the netlist until rebind.
  // Retain the original areas and the inherited block of each appended cell across trials.
  if (!timer.trial_wires_) {
    timer.trial_wires_.emplace(nl, timer.in.wire, timer.timing.bound().cell_context);
  }
  auto& star = *timer.trial_wires_;
  std::set<unsigned> removed;
  std::vector<std::tuple<const Window*, const Plan*, Pins>> instances;
  std::map<unsigned, Pins> joins;
  std::map<unsigned, unsigned> tree_of;  // new driver -> the net whose virtual tree options it takes over
  auto readers = [&](unsigned d) {
    auto net = nl.net_of(d);
    if (net == none) {
      return Pins{};
    }
    auto pins = nl.sinks_of(net);
    return Pins(pins.begin(), pins.end());
  };
  // Limits exceeded on the nets around the edit, before and after it.
  struct Limits {
    size_t count = 0, over = 0;
    double excess = 0;
  };
  const auto cap = timer.in.virtual_data_limits ? 0 : timer.options.fanout;
  const auto limits = [&](const std::set<unsigned>& drivers) {
    Limits sum;
    for (auto d : drivers) {
      const auto pins = readers(d);
      if (cap >= 2 && pins.size() > cap) {
        sum.over += pins.size() - cap;
      }
      const auto add = [&](unsigned p) {
        const auto limit = e.pin_electrical(p);
        sum.count += limit.count;
        sum.excess += limit.excess;
      };
      add(d);
      if (pins.size() <= 64) {
        std::ranges::for_each(pins, add);
      }
    }
    return sum;
  };
  std::set<unsigned> around;
  for (const auto& change : changes) {
    for (const auto& copy : change.first->occurrences) {
      for (auto c : copy) {
        for (auto p = nl.first_pin(c); p < nl.first_pin(c + 1); ++p) {
          if (const auto net = nl.net_of(p); net != none && nl.driver_of(net) != none) {
            around.insert(nl.driver_of(net));
          }
        }
      }
    }
  }
  const auto before = limits(around);
  try {
    for (auto [w, p] : changes) {
      for (const auto& copy : w->occurrences) {
        Pins values(w->net(p->steps.size()), none);
        for (unsigned i = 0; i < copy.size(); ++i) {
          if (!removed.insert(copy[i]).second) {
            return {};
          }
          const auto& step = w->original.steps[i];
          const auto& t = lib.types[step.type];
          area -= t.area;
          for (unsigned j = 0; j < step.pins.size(); ++j) {
            unsigned k = step.pins[j];
            if (k >= w->count()) {
              continue;
            }
            unsigned net = nl.net_of(nl.pin(copy[i], t.inputs[j]));
            if (net == none) {
              return {};
            }
            auto d = nl.driver_of(net);
            if (d == none || (values[k] != none && values[k] != d)) {
              return {};
            }
            values[k] = d;
            joins.try_emplace(d);
          }
        }
        for (unsigned i = 0; i < p->steps.size(); ++i) {
          const auto& step = p->steps[i];
          const auto& t = lib.types[step.type];
          auto type = nl.types().find(t.name);
          if (type == none) {
            return {};
          }
          auto c = e.add_cell(type);
          star.inherit_block(c, copy.front());
          area += t.area;
          for (unsigned j = 0; j < step.pins.size(); ++j) {
            auto d = values[step.pins[j]], sink = nl.pin(c, t.inputs[j]);
            if (d == none || sink == none) {
              return {};
            }
            joins[d].push_back(sink);
          }
          for (unsigned l = 0; l < t.outputs.size(); ++l) {
            values[w->net(i, l)] = nl.pin(c, t.outputs[l]);
          }
        }
        instances.emplace_back(w, p, values);
        const auto output = [&](unsigned j) {
          const auto id = w->original.outputs[j] - w->net(0);
          return nl.pin(copy[id / 2], lib.types[w->original.steps[id / 2].type].outputs[id % 2]);
        };
        for (unsigned j = 0; j < w->outputs.size(); ++j) {
          const auto old = output(j);
          auto d = values[p->outputs[j]];
          if (d == none || old == none) {
            return {};
          }
          if (nl.net_of(d) == none) {
            tree_of.emplace(d, nl.net_of(old));
          }
          for (auto pin : readers(old)) {
            if (!removed.contains(nl.cell_of(pin))) {
              joins[d].push_back(pin);
            }
          }
        }
        // A new inner net can need a tree too: take the options of an output.
        for (auto d : std::span(values).subspan(w->net(0))) {
          if (d != none && nl.net_of(d) == none) {
            tree_of.try_emplace(d, nl.net_of(output(0)));
          }
        }
      }
    }
    for (auto& [d, sinks] : joins) {
      if (removed.contains(nl.cell_of(d))) {
        return {};
      }
      for (auto p : readers(d)) {
        if (!removed.contains(nl.cell_of(p))) {
          sinks.push_back(p);
        }
      }
      std::ranges::sort(sinks);
      const size_t corners = nl.types().corners();
      std::vector<float> wire(corners), delay(sinks.size() * corners);
      if (timer.in.wire.active() && !sinks.empty()) {
        star.net(nl, d, sinks, wire, delay);
      }
      const auto net = e.set_net(d, sinks, wire, delay, delay);
      if (const auto from = tree_of.find(d); from != tree_of.end() && from->second != none) {
        e.inherit_tree(net, from->second);
      }
    }
    e.settle_slack();
    e.group_edits(false);
    Score s;
    s.worst = e.wns();
    s.total = e.tns();
    s.area = area + e.virtual_buffer_area();
    around.clear();
    for (const auto& [d, sinks] : joins) {
      around.insert(d);
    }
    const auto after = limits(around);
    s.legal = after.count <= before.count && after.over <= before.over && after.excess <= before.excess + 1e-6
              && e.preserves_setup(at, 0, -std::numeric_limits<float>::max());
    // Required times are deferred during the trial. Trace from the most
    // critical boundary using the incumbent requirements and trial arrivals.
    float slack = std::numeric_limits<float>::infinity();
    for (auto& [w, p, values] : instances) {
      auto arrival = [&](unsigned src) {
        float value = -std::numeric_limits<float>::infinity();
        for (size_t g = 0; g < e.groups(); ++g) {
          for (unsigned edge = 0; edge < 2; ++edge) {
            value = std::max(value, e.arrival(values[src], 0, edge, g));
          }
        }
        return value;
      };
      for (unsigned j = 0; j < p->outputs.size(); ++j) {
        auto src = p->outputs[j];
        float margin = w->outputs[j].required - arrival(src);
        if (!(margin < slack)) {
          continue;
        }
        slack = margin;
        s.path.clear();
        while (src >= w->net(0)) {
          auto slot = (src - w->net(0)) / 2;
          s.path.push_back(slot);
          src = std::ranges::max(p->steps[slot].pins, {}, arrival);
        }
      }
    }
    if (keep) {
      rollback.keep = true;
      e.defer_required(false);
      const auto end = e.mark();  // settles the slacks the next selection reads
      timer.cell_area = area;
      if (timer.start_ == none) {
        timer.start_ = at;
      }
      // Dropping repeated entries reads the journal: wait until it doubles.
      if (end - timer.start_ > 2 * timer.kept_ + (size_t{1} << 16U)) {
        e.squash(timer.start_);
        timer.kept_ = e.journaled() - timer.start_;
      }
    }
    return s;
  } catch (const std::domain_error&) {
    return {};
  }
}
}  // namespace livehd::ssyn
