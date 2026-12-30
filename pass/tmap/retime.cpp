// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "retime.hpp"

#include <cmath>
#include <format>
#include <map>
#include <set>

#include "attrs.hpp"
#include "node_util.hpp"
#include "pass/timing/arrival_schedule.hpp"
#include "pass/timing/bind_graph.hpp"

namespace livehd::tmap {
namespace fast = timing::fast;

bool prove_register_move(const liberty::Dff_cell& cell, uint64_t truth) {
  if (cell.latch || cell.q_inverted || cell.n_out > 1 || (!cell.reset0_pin.empty() && !cell.reset1_pin.empty())) {
    return false;
  }
  const auto f = [&](unsigned a, unsigned b) { return unsigned((truth >> (a + 2 * b)) & 1); };
  // The relation is (a', b') = (f(a,b), b). Prove both directions
  // for arbitrary initial state, and check the base case for each
  // specified power-on and asynchronous value.
  for (unsigned b : {0u, 1u}) {
    if (f(0, b) == f(1, b) || f(b, 0) == f(b, 1) || f(f(0, b), b) != 0 || f(f(1, b), b) != 1) {
      return false;
    }
    if ((cell.power_on == int(b) || !cell.reset_pin(b).empty()) && f(b, b) != b) {
      return false;
    }
  }
  // Exhaust the two state bits, all independent D values and events.
  // The clock and reset wires of both flops must also be identical.
  for (unsigned bits = 0; bits < 16; ++bits) {
    const auto a = bits & 1, b = (bits >> 1) & 1, x = (bits >> 2) & 1, y = bits >> 3;
    for (int event : {0, 1, 2}) {
      if (event == 2 && !cell.is_async()) {
        continue;
      }
      const auto step = [&](unsigned q, unsigned d) { return event == 2 ? unsigned(!cell.reset1_pin.empty()) : event ? d : q; };
      if (step(f(a, b), f(x, y)) != f(step(a, x), step(b, y))) {
        return false;
      }
    }
  }
  return true;
}

Register_move retime_pipeline(hhds::Graph& top, const fast::Report_inputs& inputs, const Match_library& cells,
                              std::span<const std::vector<liberty::Dff_cell>> ladders, unsigned fanout, bool credit) {
  Register_move result;
  if (inputs.placed || inputs.clock_plan || inputs.sdc_text.contains("get_pins") || inputs.sdc_text.contains("get_cells")) {
    return result;
  }
  fast::Synth_timing before(top, inputs);
  auto& timer = before.engine();
  const auto& b = before.bound();
  const auto& nl = *b.netlist;
  const auto& base = timer.report();
  result.before = result.after = timer.wns();
  if (!(result.before < 0) || !timer.constraints().single_full_cycle_period() || timer.constraints().clocks.size() != 1 || !base.unsupported.empty()
      || base.unsupported_clock_phase || !base.hold_computed || !b.mapping_complete()) {
    return result;
  }
  const auto schedule = fast::trace_schedule(timer, nl, .05, credit);
  if (schedule.period_ps > 0 && schedule.free.complete && schedule.free.worst_ps <= result.before + schedule.noise_ps()) {
    return result;  // this loop or fixed port chain already needs faster logic
  }
  if (credit && !schedule.credit.empty() && std::ranges::all_of(schedule.edges, [&](const auto& edge) {
        return edge.hold || edge.slack_ps + schedule.credit[edge.to] - schedule.credit[edge.from] >= -schedule.noise_ps();
      })) {
    return result;  // the grouped schedule can already cover every observed deficit
  }
  std::map<std::string, const liberty::Dff_cell*, std::less<>> flops;
  for (const auto& ladder : ladders) {
    for (const auto& ff : ladder) {
      flops.emplace(ff.name, &ff);
    }
  }
  std::map<std::string, unsigned, std::less<>> functions;
  for (uint32_t i = 0; i < cells.size(); ++i) {
    if (cells.gate(i).pins == 2) {
      functions.emplace(cells.gate(i).name, i);
    }
  }
  // Restrict moves to one occurrence in one definition. Wires through
  // hierarchy, protected cells, pipeline stages and ports are barriers.
  std::set<std::pair<hhds::Gid, hhds::Nid>> seen, shared;
  for (const auto& node : b.cell_node) {
    if (node.is_valid()) {
      const auto id = node.get_definition_index();
      if (!seen.emplace(id.gid, id.value).second) {
        shared.emplace(id.gid, id.value);
      }
    }
  }
  const auto valid = [&](uint32_t c) {
    if (c == fast::no_index || !b.movable(c)) {
      return false;
    }
    const auto& node = b.cell_node[c];
    const auto id = node.get_definition_index();
    const auto in = node.get_graph()->get_input_node();
    return !shared.contains({id.gid, id.value}) && !node.attr(attrs::pcrs_stage).has() && !node.attr(attrs::user_cell).has()
           && !in.attr(attrs::stage_tokens).has() && !in.attr(attrs::held_outputs).has() && !in.attr(attrs::simulation_init).has();
  };
  const auto master = [&](uint32_t c) -> const auto& { return nl.types().type(nl.type_of(c)); };
  const auto driver = [&](uint32_t c, const std::string& pin) {
    const auto p = nl.pin(c, pin);
    const auto net = p == fast::no_index ? fast::no_index : nl.net_of(p);
    return net == fast::no_index ? fast::no_index : nl.driver_of(net);
  };
  // Rebinding a moved gate can renumber every pin downstream.
  const auto slacks = [](fast::Synth_timing& timing) {
    std::map<std::string, std::pair<float, float>> endpoints;
    const auto& bound = timing.bound();
    const auto& netlist = *bound.netlist;
    std::map<uint32_t, std::string> ports;
    for (const auto& port : netlist.ports()) {
      ports.emplace(port.cell, port.name);
    }
    for (auto p : timing.engine().endpoint_pins()) {
      const auto cell = netlist.cell_of(p);
      const auto name = ports.contains(cell) ? "port:" + ports.at(cell) : std::format("cell:{}:{}", bound.name(cell), netlist.pin_type(p).name);
      endpoints.emplace(name, std::pair{timing.engine().endpoint_setup_slack(p), timing.engine().hold_slack(p)});
    }
    return endpoints;
  };
  const auto floors = slacks(before);
  const auto acceptable = [&](fast::Synth_timing& check) {
    auto& engine = check.engine();
    const auto& trial = engine.report();
    if (!check.bound().mapping_complete() || !trial.hold_computed || trial.unsupported_clock_phase || !trial.unsupported.empty()
        || trial.unclocked_endpoints != base.unclocked_endpoints || trial.endpoints != base.endpoints || trial.slew_violations > base.slew_violations
        || trial.capacitance_violations > base.capacitance_violations || trial.fanout_violations > base.fanout_violations
        || trial.electrical_excess > base.electrical_excess || engine.wns() <= result.before + schedule.noise_ps() || engine.tns() < timer.tns()
        || floors.size() != timer.endpoint_pins().size()) {
      return false;
    }
    const auto after = slacks(check);
    if (after.size() != floors.size()) {
      return false;
    }
    for (const auto& [name, prior] : floors) {
      const auto it = after.find(name);
      const auto kept = [](float a, float d) { return std::isfinite(a) == std::isfinite(d) && d >= std::min(0.f, a); };
      if (it == after.end() || !kept(prior.first, it->second.first) || !kept(prior.second, it->second.second)) {
        return false;
      }
    }
    return true;
  };
  // Only a stage on the worst path can pay for this first move.
  for (const auto& point : timer.worst_path()) {
    const auto c = nl.cell_of(point.pin);
    if (!nl.is_driver(point.pin) || !valid(c) || timer.clock_network(point.pin)) {
      continue;
    }
    const auto fn = functions.find(master(c).name);
    if (fn == functions.end()) {
      continue;
    }
    const auto& type = cells.cells().type(fn->second);
    const auto pa = driver(c, type.inputs[0]), pb = driver(c, type.inputs[1]);
    if (pa == fast::no_index || pb == fast::no_index || pa == pb) {
      continue;
    }
    // Forward: f(a.Q,b.Q) feeds the consumers and a.Q has no
    // other load. Backward: f(x,y) feeds just a.D and y feeds b.D too.
    // The same state relation is its own inverse in the first argument.
    const auto& gate = b.cell_node[c];
    const auto local = [&](uint32_t cell) {
      return valid(cell) && b.cell_node[cell].get_graph() == gate.get_graph() && !master(cell).clock_gate && !master(cell).memory && !master(cell).latch;
    };
    auto a = nl.cell_of(pa), d = nl.cell_of(pb);
    const bool forward_move = flops.contains(master(a).name) && nl.type_of(a) == nl.type_of(d);
    unsigned side = 0;
    if (forward_move) {
      if (nl.sinks_of(nl.net_of(pa)).size() > 1) {
        std::swap(a, d);
        side = 1;
      }
    } else {
      const auto outputs = nl.sinks_of(nl.net_of(point.pin));
      if (outputs.size() != 1 || gate.out_edges().size() != 1 || !local(nl.cell_of(outputs.front()))) {
        continue;
      }
      a = nl.cell_of(outputs.front());
      const auto ff = flops.find(master(a).name);
      if (ff == flops.end() || outputs.front() != nl.pin(a, ff->second->d_pin)) {
        continue;
      }
      d = fast::no_index;
      for (auto pin : {pb, pa}) {
        for (const auto sink : nl.sinks_of(nl.net_of(pin))) {
          const auto sibling = nl.cell_of(sink);
          if (sibling != a && nl.type_of(sibling) == nl.type_of(a) && local(sibling) && sink == nl.pin(sibling, ff->second->d_pin)
              && driver(a, ff->second->clk_pin) == driver(sibling, ff->second->clk_pin)) {
            d = sibling;
            side = pin == pb ? 0 : 1;
            break;
          }
        }
        if (d != fast::no_index) {
          break;
        }
      }
    }
    if (!local(a) || !local(d)) {
      continue;
    }
    const auto it = flops.find(master(a).name);
    if (it == flops.end() || !prove_register_move(*it->second, cells.gate(fn->second).truth)) {
      continue;
    }
    const auto& ff = *it->second;
    const auto clk = driver(a, ff.clk_pin);
    if (clk == fast::no_index || clk != driver(d, ff.clk_pin)) {
      continue;
    }
    const auto reset = ff.reset_pin(!ff.reset1_pin.empty());
    if (!reset.empty() && (driver(a, reset) == fast::no_index || driver(a, reset) != driver(d, reset))) {
      continue;
    }
    const auto& left = b.cell_node[a];
    const auto& right = b.cell_node[d];
    const auto x = forward_move ? driver(a, ff.d_pin) : side ? pb : pa;
    const auto y = driver(d, ff.d_pin);
    if (x == fast::no_index || y == fast::no_index || !local(nl.cell_of(x)) || !local(nl.cell_of(y)) || x == y || nl.cell_of(x) == c || nl.cell_of(y) == c
        || nl.cell_of(x) == a || nl.cell_of(y) == a || left.out_edges().size() == 0 || right.out_edges().size() == 0
        || (forward_move && (left.out_edges().size() != 1 || right.out_edges().size() < 2))) {
      continue;
    }
    const auto qa = nl.pin(a, ff.q_pin), qb = nl.pin(d, ff.q_pin);
    if (qa == fast::no_index || qb == fast::no_index || nl.net_of(qa) == fast::no_index || nl.net_of(qb) == fast::no_index
        || (fanout && nl.sinks_of(nl.net_of(forward_move ? y : qb)).size() >= fanout)) {
      continue;
    }
    const auto q = left.get_driver_pin(ff.q_pin), r = right.get_driver_pin(ff.q_pin);
    const auto data = left.get_sink_pin(ff.d_pin), in1 = gate.get_sink_pin(type.inputs[side]), in2 = gate.get_sink_pin(type.inputs[1 - side]);
    const auto u = forward_move ? data.get_driver_pin() : in1.get_driver_pin();
    const auto v = right.get_sink_pin(ff.d_pin).get_driver_pin(), out = gate.get_driver_pin(type.output);
    if ((forward_move ? in1.get_driver_pin() != q || in2.get_driver_pin() != r : data.get_driver_pin() != out || in2.get_driver_pin() != v)
        || graph_util::signal_roles_of(q) || graph_util::signal_roles_of(r) || graph_util::signal_roles_of(out) || graph_util::signal_roles_of(u)
        || graph_util::signal_roles_of(v)) {
      continue;
    }
    const auto sinks = nl.sinks_of(nl.net_of(forward_move ? point.pin : qa));
    const auto& source = forward_move ? gate : left;
    if (sinks.empty() || sinks.size() != source.out_edges().size() || (fanout && sinks.size() > fanout)
        || std::ranges::any_of(sinks, [&](auto pin) { return !local(nl.cell_of(pin)) || timer.clock_network(pin); })) {
      continue;
    }
    std::vector<hhds::Pin_class> loads;
    for (const auto& e : source.out_edges()) {
      loads.push_back(e.sink);
    }
    const auto apply = [&](bool forward) {
      const auto replace = [&](const auto& sink, const auto& original, const auto& moved) {
        sink.del_sink(forward ? original : moved);
        (forward ? moved : original).connect_sink(sink);
      };
      for (const auto& sink : loads) {
        replace(sink, out, q);
      }
      replace(in1, q, u);
      replace(in2, r, v);
      replace(data, u, out);
    };
    ++result.trials;
    apply(forward_move);
    try {
      fast::Synth_timing check(top, inputs);
      if (acceptable(check)) {
        result.backward = !forward_move;
        result.module = gate.get_graph()->get_name();
        result.left = b.name(a);
        result.right = b.name(d);
        result.gate = b.name(c);
        result.truth = cells.gate(fn->second).truth & 15;
        result.after = check.engine().wns();
        return result;
      }
    } catch (...) {
      apply(!forward_move);
      throw;
    }
    apply(!forward_move);
    if (result.trials >= 4) {
      break;
    }
  }
  return result;
}
}  // namespace livehd::tmap
