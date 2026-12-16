// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backcontrol.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include "core/json_util.hpp"

namespace livehd::bsyn {

bool clock_control(const fast::Netlist& nl, uint32_t pin) {
  const auto cell = nl.cell_of(pin);
  const auto& type = nl.types().type(nl.type_of(cell));
  if (type.clock_gate) {
    const auto& input = nl.pin_type(pin);
    return input.direction == fast::Direction::input && !input.clock;
  }
  return nl.gating_storage(cell) && type.clock_shape.inputs.size() > 1 && nl.local_of(pin) == type.clock_shape.inputs[1];
}

bool clock_checks_complete(Timer& timer) {
  const auto& nl = *timer.timing.bound().netlist;
  if (nl.has_unchecked_clock_gate() || !nl.model_conflict().empty()) {
    return false;
  }
  auto& engine = timer.timing.engine();
  for (uint32_t cell = 0; cell < nl.cells(); ++cell) {
    const auto& type = nl.types().type(nl.type_of(cell));
    if (nl.types().corners() > 1) {
      for (const auto& arc : nl.types().arcs(nl.type_of(cell))) {
        if (engine.borrowed_corners(cell, arc)) {
          return false;
        }
      }
    }
    if (type.clock_gate && !type.characterized_gate) {
      return false;
    }
    if (!type.clock_gate && !nl.gating_storage(cell)) {
      continue;
    }
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      const auto pin = nl.pin(cell, local);
      if (clock_control(nl, pin) && !engine.case_fixed(pin) && !engine.gate_checks(pin).complete) {
        return false;
      }
    }
  }
  return true;
}

namespace {
std::string ps(float value) { return std::isfinite(value) ? std::format("{}", value) : "null"; }
const char* edge(bool falling) { return falling ? "fall" : "rise"; }
}  // namespace

void Control_audit::capture(Timer& timer, bool seed) {
  if (!timer.options.clock_report) {
    return;
  }
  pins.clear();
  roots.clear();
  for (auto& [name, record] : records) {
    record.selected.clear();
  }
  auto& engine = timer.timing.engine();
  const auto& b = timer.timing.bound();
  const auto& nl = *b.netlist;
  const auto& types = nl.types();
  conflict = nl.model_conflict();
  std::vector<float> slacks;
  for (auto pin : engine.endpoint_pins()) {
    if (auto s = engine.endpoint_setup_slack(pin); std::isfinite(s)) {
      slacks.push_back(s);
    }
  }
  std::ranges::sort(slacks);
  using json_util::escape;
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    const auto type = nl.type_of(c);
    const auto& master = types.type(type);
    if (!master.clock_gate && !nl.gating_storage(c)) {
      continue;
    }
    for (uint32_t i = 0; i < master.pin_count; ++i) {
      const auto pin = nl.pin(c, i);
      if (!clock_control(nl, pin)) {
        continue;
      }
      auto& record = records[std::format("{}:{}", b.name(c), nl.pin_type(pin).name)];
      pins[pin] = &record;
      const auto [setup_edges, hold_edges, insertion, complete] = engine.gate_checks(pin);
      const auto slack = engine.endpoint_setup_slack(pin);
      const auto hold = engine.hold_check(pin);
      const bool timed = std::isfinite(slack);
      const bool held = std::isfinite(hold.slack_ps);
      const auto rank = timed ? std::to_string(1 + (std::ranges::lower_bound(slacks, slack) - slacks.begin())) : "null";
      const auto net = nl.net_of(pin);
      const auto fanout = net == fast::no_index ? 0 : nl.sinks_of(net).size();
      std::string path = "null";
      if (timed && engine.endpoint_path_covers_worst(pin)) {
        const auto trace = engine.worst_path(pin);
        unsigned depth = 0, crossings = 0;
        auto prev = fast::no_index;
        for (const auto& point : trace) {
          const auto cell = nl.cell_of(point.pin);
          if (!b.cell_node[cell].is_valid()) {
            continue;
          }
          if (prev != fast::no_index && b.hierarchical() && b.cell_context[prev] != b.cell_context[cell]) {
            ++crossings;
          }
          prev = cell;
          if (nl.is_driver(point.pin) && !types.type(nl.type_of(cell)).sequential && !engine.clock_network(point.pin)) {
            ++depth;
            const auto& node = b.cell_node[cell];
            roots[{std::string(node.get_graph()->get_name()), std::string(node.get_name())}].insert(&record);
          }
        }
        if (!trace.empty()) {
          const auto& end = trace.back();
          path = std::format(R"({{"depth":{},"region_crossings":{},"transition":"{}","arrival_ps":{},"required_ps":{}}})", depth, crossings,
                             edge(end.transition), ps(end.arrival_ps), ps(end.arrival_ps + slack));
        }
      }
      const auto check = [&](fast::Arc_kind kind, unsigned arcs, bool finite) {
        if (!conflict.empty()) {
          return "model_conflict";
        }
        if (engine.case_fixed(pin)) {
          return "constant";
        }
        for (const auto& arc : types.arcs_into(type, i)) {
          if (arc.kind == kind && engine.borrowed_corners(c, arc)) {
            return "borrowed_arc";
          }
        }
        return !arcs ? "missing_arc" : finite ? "timed" : "untimed";
      };
      const auto capture = setup_edges == 3 ? "both" : setup_edges ? edge(setup_edges == 2) : "unknown";
      const auto minimum = held ? std::format(R"({{"transition":"{}","edge":"{}","arrival_ps":{},"required_ps":{}}})", edge(hold.transition),
                                              edge(hold.falling), ps(hold.arrival_ps), ps(hold.arrival_ps - hold.slack_ps))
                                : "null";
      record.selected = std::format(
          R"({{"kind":"{}","cell":"{}","clock":"{}","fanout":{},"rank":{},"setup":"{}","setup_corner":"{}","setup_edge":"{}","setup_ps":{},"path":{},)"
          R"("hold":"{}","hold_corner":"{}","hold_ps":{},"minimum":{},"insertion_reserve_ps":{},"checks_complete":{}}})",
          master.clock_gate ? "icg"
          : master.latch    ? "latch"
                            : "sampled",
          escape(master.name), escape(engine.endpoint_clock(pin)), fanout, rank, check(fast::Arc_kind::setup, setup_edges, timed), escape(types.corner_name(0)),
          capture, ps(slack), path, check(fast::Arc_kind::hold, hold_edges, held), escape(types.corner_name(types.corners() - 1)), ps(hold.slack_ps), minimum,
          ps(insertion), complete && conflict.empty());
      if (seed) {
        record.seed = record.selected;
      }
    }
  }
}

void Control_audit::visit(uint32_t pin, bool promoted, bool eligible, bool limited) {
  if (auto it = pins.find(pin); it != pins.end()) {
    auto& record = *it->second;
    record.promoted |= promoted;
    ++record.visits;
    record.eligible_visits += eligible;
    record.limited += limited;
  }
}

void Control_audit::edits(const Edit& lead, std::span<const Edit> others, Event event) {
  if (roots.empty()) {
    return;
  }
  std::set<Record*> affected;
  auto collect = [&](const Edit& edit) {
    if (auto it = roots.find({edit.module, edit.cone.back().name}); it != roots.end()) {
      affected.insert(it->second.begin(), it->second.end());
    }
  };
  collect(lead);
  for (const auto& edit : others) {
    collect(edit);
  }
  for (auto* record : affected) {
    record->trials += event == Event::trial;
    record->rejected += event == Event::rejected;
    record->accepted += event == Event::accepted;
  }
}

std::string Control_audit::json() const {
  std::string out = "[";
  for (const auto& [name, r] : records) {
    out += std::format(
        R"({}{{"pin":"{}","seed":{},"selected":{},"visits":{},"promoted":{},"eligible_visits":{},"limited_visits":{},"trials":{},"rejected":{},"accepted":{}}})",
        out.size() == 1 ? "" : ",", json_util::escape(name), r.seed.empty() ? "null" : r.seed, r.selected.empty() ? "null" : r.selected, r.visits, r.promoted,
        r.eligible_visits, r.limited, r.trials, r.rejected, r.accepted);
  }
  return out + "]";
}

}  // namespace livehd::bsyn
