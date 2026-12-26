// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pricing.hpp"

#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <tuple>
#include <unordered_map>

#include "identity.hpp"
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
    return std::tie(path, area) < std::tie(other.path, other.area);
  }
  return std::tie(violation, area, delay) < std::tie(other.violation, other.area, other.delay);
}

Strength::Strength(const tmap::Match_library& library) : tech(library) {
  if (!tech.timed()) {
    return;
  }
  const auto& inv = tech.gate(tech.sizes(tech.inverter()).back());
  const auto at = [&](float ff) { return inv.loaded_delay(0, tech.reference_slew_ps(), ff); };
  slope = inv.cap[0] > 0 ? std::max(0.F, at(2 * inv.cap[0]) - at(inv.cap[0])) / inv.cap[0] : 0;
}

Strength::Choice Strength::best(uint32_t gate, double load_ff) const {
  Choice choice{gate, std::numeric_limits<double>::infinity(), 0};
  const auto& base = tech.gate(gate);
  for (const auto size : tech.sizes(gate)) {
    const auto& g = tech.gate(size);
    double own = 0, extra = 0;
    for (unsigned pin = 0; pin < g.pins; ++pin) {
      own = std::max(own, double(g.loaded_delay(pin, tech.reference_slew_ps(), load_ff)));
      extra = std::max(extra, double(g.cap[pin] - base.cap[pin]));
    }
    extra *= slope;
    if (own + extra < choice.delay) {
      choice = {size, own + extra, extra};
    }
  }
  return choice;
}

std::vector<Buffer_stage> buffer_stages(const Strength& strength, uint32_t driver, double pins_ff, unsigned fanout, unsigned max_fanout,
                                        const std::function<double(unsigned)>& wire_ff) {
  const auto& tech = strength.library();
  std::vector<Buffer_stage> stages;
  const auto buffer = tech.buffer();
  if (!buffer || !tech.timed()) {
    return stages;
  }
  const auto delay = [&](uint32_t gate, double pins, unsigned readers) { return strength.best(gate, pins + wire_ff(readers)).delay; };
  while (fanout > 1 && stages.size() < 4) {
    const bool forced = max_fanout > 1 && fanout > max_fanout;
    double best = forced ? std::numeric_limits<double>::infinity() : delay(driver, pins_ff, fanout);
    std::optional<Buffer_stage> stage;
    for (unsigned copies = 1; copies < fanout; copies *= 2) {
      const unsigned readers = (fanout + copies - 1) / copies;
      if (max_fanout > 1 && readers > max_fanout) {
        continue;
      }
      const double load = pins_ff / copies + wire_ff(readers);
      for (const auto size : tech.sizes(*buffer)) {
        const auto& buf = tech.gate(size);
        const double total = delay(driver, copies * buf.cap[0], copies) + buf.loaded_delay(0, tech.reference_slew_ps(), load);
        if (total < best) {
          best = total;
          stage = Buffer_stage{size, copies};
        }
      }
    }
    if (!stage) {
      break;
    }
    stages.push_back(*stage);
    pins_ff = stage->copies * tech.gate(stage->gate).cap[0];
    fanout = stage->copies;
  }
  return stages;
}

double wire_length(const synth::Ware_environment& env, unsigned fanout, unsigned terminals, double footprint, Block block) {
  if (!env.wire || !fanout) {
    return 0;
  }
  const auto region = physical::endpoint_footprint(footprint, fanout + 1 - terminals, terminals, env.wire->reference_area_um2);
  const double length = env.wire->length(fanout, region);
  // The block is about all that is known of its color.
  if (!env.wire->color || !block.cells) {
    return env.wire->metal_um(length, fanout);
  }
  const double area = block.area * env.area_scale;
  const double spread = physical::color_wire_length(fanout, area, area / block.cells, env.wire->utilization, physical::Net_reach::color);
  return env.wire->metal_um(std::max(length, spread), fanout);
}

Price price(hhds::Graph& graph, const tmap::Match_library& tech, const synth::Ware_environment& env, const synth::Physical_record::Region* profile, double area,
            double budget, const std::map<hhds::Pid, std::string>& ports, bool sized) {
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
    bool write;  // storage and its decoder. Everything else ends a read or an arithmetic path
  };
  // The read network and the write network of a bank share only the storage. The slower one must not hide the other.
  const auto writes = [](const hhds::Node_class& n) {
    if (!n.attr(hhds::attrs::name).has()) {
      return false;
    }
    const auto id = identify(n.attr(hhds::attrs::name).get());
    return id ? !id->role.starts_with("rd") && (id->role == "hold" || id->role == "dec")
              : std::string_view(n.attr(hhds::attrs::name).get()).starts_with("_mem[");
  };
  std::unordered_map<std::string_view, uint32_t> gates;
  for (uint32_t id = 0; sized && id < tech.size(); ++id) {
    gates.emplace(tech.gate(id).name, id);
  }
  const Strength strength(tech);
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
    elements.emplace(n.get_debug_nid(), Element{&it->second, unsigned(slot), unsigned(slot >> 32), footprint, writes(n)});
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
    auto [model, x, y, footprint, write] = at->second;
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
      length = wire_length(env, fanout, terminals, footprint, {area, elements.size()});
    }
    const auto wire = env.cap_ff_um * length;
    double flight = 0.001 * env.res_ohm_um * length * (load + 0.5 * wire);
    if (env.wire && !profile && fanout) {
      const auto& share = env.wire->sharing;
      flight
          = 0.001 * env.wire->way_resistance(length / share.ways(fanout), fanout) * (share.pins_behind(load / fanout, load) + share.metal_behind(wire, fanout));
    }
    load += wire;
    double tree = 0;
    if (auto buffer = tech.buffer(); buffer && fanout > 1 && !sized) {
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
    // Sizing will give a gate the strength its load asks for. A larger one also loads the gate in front of it.
    const Pin* output = &out->second;
    double upstream = 0;
    if (sized && !model->sequential) {
      if (const auto known = gates.find(model->name); known != gates.end()) {
        const auto best = strength.best(known->second, load);
        if (const auto cell = models->cells.find(tech.gate(best.gate).name); cell != models->cells.end()) {
          if (const auto pin = cell->second.pins.find(out->first); pin != cell->second.pins.end()) {
            output = &pin->second;
            upstream = best.upstream;
          }
        }
      }
    }
    Arrival answer;
    answer.early = std::numeric_limits<double>::infinity();
    for (const auto& arc : output->arcs) {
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
    answer.time += flight + tree + upstream;
    cache.emplace(id, answer);
    return answer;
  };
  std::array<double, 2> latest{}, late{};
  auto endpoint = [&](double time, double target, bool write = false) {
    latest[write] = std::max(latest[write], time);
    if (target > 0) {
      late[write] = std::max(late[write], time - target);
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
                  endpoint(data.time + check, budget, at->second.write);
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
  result.delay = std::max(latest[0], latest[1]);
  result.path = latest[0] + latest[1];
  result.violation = late[0] + late[1];
  return result;
}
}  // namespace livehd::ware
