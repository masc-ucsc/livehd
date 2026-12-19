// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pricing.hpp"

#include <cmath>
#include <limits>
#include <tuple>
#include <unordered_map>

#include "node_util.hpp"
#include "pass/timing/virtual_tree.hpp"
#include "wire_estimate.hpp"

namespace livehd::ware {
namespace gu = graph_util;

bool Price::better_than(const Price& other, bool fastest) const {
  // Minimizing positive lateness first prunes dominated points, including
  // when every topology misses. Break ties on area then on delay.
  if (clock_checks != other.clock_checks) {
    return clock_checks;
  }
  if (fastest) {
    return std::tie(delay, area) < std::tie(other.delay, other.area);
  }
  return std::tie(violation, area, delay) < std::tie(other.violation, other.area, other.delay);
}

Price price(hhds::Graph& graph, const tmap::Match_library& tech, const synth::Ware_environment& env, const synth::Physical_record::Region* profile, double area,
            double budget, const std::map<hhds::Pid, std::string>& ports) {
  using namespace liberty::timing;
  using Net = hhds::Pin_class;
  Price result{area};
  const auto* models = tech.timing();
  if (!models) {
    return result;
  }
  struct Element {
    const Cell* cell;
    unsigned x, y;
    double area;
  };
  std::unordered_map<hhds::Nid, Element> elements;
  double pitch = 0, height = 0;
  std::map<uint64_t, double> width;
  for (auto n : graph.body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    const std::string name(n.get_subnode_io()->get_name());
    auto it = models->cells.find(name);
    if (it == models->cells.end()) {
      continue;
    }
    const auto slot = n.attr(attrs::ware_slot).get();
    const auto m = env.masters.find(name);
    const double footprint = m == env.masters.end() ? it->second.area * env.area_scale : m->second.first * m->second.second;
    elements.emplace(n.get_debug_nid(), Element{&it->second, unsigned(slot), unsigned(slot >> 32), footprint});
    const auto side = std::sqrt(footprint);
    pitch = std::max(pitch, width[slot] += m == env.masters.end() ? side : m->second.first);
    height = std::max(height, m == env.masters.end() ? side : m->second.second);
  }
  auto time_of = [&](Net p, double fallback) {
    if (profile) {
      if (auto name = ports.find(p.get_debug_pid()); name != ports.end()) {
        const auto it = profile->ports.find(name->second);
        if (it != profile->ports.end() && std::isfinite(it->second.slack_ps)) {
          return double(it->second.time_ps);
        }
      }
    }
    return fallback;
  };
  struct Arrival {
    double time = 0, slew = 0;
    // Launch an unmeasured early input at the clock edge. A measured
    // setup arrival is not a lower bound for a hold check.
    double early = 0;
  };
  std::unordered_map<hhds::Pid, Arrival> cache;
  const auto arrival = [&](auto&& self, Net driver) -> Arrival {
    const auto id = driver.get_debug_pid();
    if (auto hit = cache.find(id); hit != cache.end()) {
      return hit->second;
    }
    auto n = driver.get_master_node();
    auto at = elements.find(n.get_debug_nid());
    if (at == elements.end()) {
      return {time_of(driver, 0), tech.reference_slew_ps()};
    }
    auto [model, x, y, footprint] = at->second;
    const auto out = model->pins.find(std::string(driver.get_pin_name()));
    if (out == model->pins.end()) {
      return {};
    }
    auto xmin = x, xmax = x, ymin = y, ymax = y;
    double load = 0;
    unsigned fanout = 0, terminals = 0;
    for (auto e : driver.out_edges()) {
      ++fanout;
      auto dest = elements.find(e.sink.get_master_node().get_debug_nid());
      if (dest == elements.end()) {
        ++terminals;
        load += tech.reference_load_ff();
        continue;
      }
      const auto& sink = dest->second;
      footprint += sink.area;
      xmin = std::min(xmin, sink.x);
      xmax = std::max(xmax, sink.x);
      ymin = std::min(ymin, sink.y);
      ymax = std::max(ymax, sink.y);
      const auto input = sink.cell->pins.find(std::string(e.sink.get_pin_name()));
      if (input != sink.cell->pins.end()) {
        const auto& cap = input->second.capacitance_ff;
        load += std::max(cap[0].value_or(0), cap[1].value_or(0));
      }
    }
    // Lump the bounding span at the driver, and price a balanced tree
    // for overload. Leave its realization to the design fanout pass.
    double length = pitch * (xmax - xmin) + height * (ymax - ymin);
    if (env.wire && !profile && fanout) {
      // Price unplaced candidates on the same fanout table or footprint
      // estimate as design timing. A crowded compressor slot must not set
      // the pitch of every other column in an unplaced product.
      auto region = physical::endpoint_footprint(footprint, fanout + 1 - terminals, terminals, env.wire->reference_area_um2);
      if (env.wire->spread) {
        region = physical::spread_footprint(region, fanout, area * env.area_scale);
      }
      length = env.wire->length(fanout, region);
    }
    const auto wire = env.cap_ff_um * length;
    const double wire_branches = env.wire && !profile ? std::max(1u, fanout) : 1;
    const double flight = 0.001 * env.res_ohm_um * length * (load + 0.5 * wire) / (wire_branches * wire_branches);
    load += wire;
    double tree = 0;
    if (auto buffer = tech.buffer(); buffer && fanout > 1) {
      const auto& buf = tech.gate(*buffer);
      const auto limit = out->second.max_capacitance_ff.value_or(0);
      const auto readers = fanout;
      size_t buffers = 0;
      while ((env.fanout > 1 && fanout > env.fanout) || (limit > 0 && load > limit && fanout > 1)) {
        const auto count = std::min(fanout, std::max(2u, env.fanout));
        tree += buf.loaded_delay(0, tech.reference_slew_ps(), load * count / fanout);
        fanout = 1 + (fanout - 1) / count;
        buffers += fanout;
        load = fanout * buf.cap[0];
      }
      // Keep the electrical repair estimate if it needs more stages than the balanced tree.
      if (buffers && env.fanout > 1) {
        buffers = std::max(buffers, timing::fast::Virtual_tree::buffer_budget(readers, env.fanout));
      }
      result.area += buffers * tech.buffer_area_bound();
    }
    Arrival answer;
    answer.early = std::numeric_limits<double>::infinity();
    for (const auto& arc : out->second.arcs) {
      if (!arc.unsupported.empty() || (!arc.delay[0] && !arc.delay[1])) {
        continue;
      }
      Arrival prev{0, tech.reference_slew_ps()};
      if (!model->sequential) {
        auto io = n.get_subnode_io();
        if (!io->has_input(arc.related_pin)) {
          continue;
        }
        auto pin = n.try_get_sink_pin(io->get_input_port_id(arc.related_pin));
        if (pin.is_invalid()) {
          continue;
        }
        prev = self(self, pin.get_driver_pin());
      } else if (arc.type != "rising_edge" && arc.type != "falling_edge") {
        continue;
      }
      const Query q{prev.slew, load};
      for (int edge = 0; edge < 2; ++edge) {
        if (arc.delay[edge]) {
          const auto delay = arc.delay[edge]->lookup(q);
          answer.time = std::max(answer.time, prev.time + delay);
          answer.early = std::min(answer.early, prev.early + delay);
        }
        if (arc.slew[edge]) {
          answer.slew = std::max(answer.slew, arc.slew[edge]->lookup(q));
        }
      }
    }
    // Give hold no credit for speculative buffering or wire delay.
    if (!std::isfinite(answer.early)) {
      answer.early = 0;
    }
    answer.time += flight + tree;
    cache.emplace(id, answer);
    return answer;
  };
  auto endpoint = [&](double time, double target) {
    result.delay = std::max(result.delay, time);
    if (target > 0) {
      result.violation = std::max(result.violation, time - target);
    }
  };
  for (auto n : graph.body().nodes()) {
    auto at = elements.find(n.get_debug_nid());
    if (at == elements.end()) {
      continue;
    }
    const auto& model = *at->second.cell;
    if (model.sequential || model.clock_gate) {
      for (auto s : n.inp_sorted_pins()) {
        auto it = model.pins.find(std::string(s.get_pin_name()));
        if (it == model.pins.end()) {
          continue;
        }
        for (auto& arc : it->second.arcs) {
          const bool hold = arc.type.starts_with("hold");
          if (arc.type.starts_with("setup") || (model.clock_gate && hold)) {
            auto data = arrival(arrival, s.get_driver_pin());
            const Query q{.related_slew_ps = tech.reference_slew_ps(), .constrained_slew_ps = data.slew};
            for (auto& table : arc.constraint) {
              if (table) {
                const auto check = table->lookup(q);
                if (hold) {
                  result.clock_checks &= data.early >= check;
                } else {
                  const double required = budget > 0 ? budget : env.budget_ps;
                  if (model.clock_gate && required > 0) {
                    result.clock_checks &= data.time + check <= required;
                  }
                  endpoint(data.time + check, budget);
                }
              }
            }
          }
        }
      }
    }
    for (auto p : n.out_sorted_pins()) {
      if (ports.contains(p.get_debug_pid())) {
        endpoint(arrival(arrival, p).time, time_of(p, budget));
      }
    }
  }
  return result;
}
}  // namespace livehd::ware
