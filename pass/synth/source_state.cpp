// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "source_state.hpp"

#include <algorithm>
#include <array>
#include <format>

#include "absl/container/flat_hash_set.h"
#include "attrs.hpp"
#include "bus_name.hpp"
#include "node_util.hpp"
#include "region_blast.hpp"

namespace livehd::synth {
namespace gu = graph_util;
Source_signal source_signal(hhds::Pin_class pin) {
  Source_signal out;
  if (pin.is_invalid()) {
    return out;
  }
  out.present = true;
  out.node = pin.get_master_node().get_debug_nid();
  out.port = pin.get_port_id();
  out.constant = pin.is_const();
  out.bits = static_cast<uint32_t>(std::max(1, gu::bits_of(pin)));
  if (out.constant) {
    out.value = gu::const_of(pin);
  }
  return out;
}

bool mark_preroute_cones(std::span<const hhds::Pin_class> roots, std::span<const hhds::Pin_class> cuts, const std::function<bool()>& admit) {
  absl::flat_hash_set<hhds::Pin_class> boundaries(cuts.begin(), cuts.end());
  absl::flat_hash_set<hhds::Pin_class> seen;
  std::vector<hhds::Pin_class> pending(roots.begin(), roots.end());
  while (!pending.empty()) {
    if (admit && !admit()) {
      return false;
    }
    const auto pin = pending.back();
    pending.pop_back();
    if (pin.is_invalid() || pin.is_const() || !seen.insert(pin).second) {
      continue;
    }
    pin.attr(attrs::preroute_net_exclude).set();
    if (boundaries.contains(pin) || gu::is_graph_input_pin(pin)) {
      continue;
    }
    for (auto sink : pin.get_master_node().inp_sorted_pins()) {
      for (auto driver : sink.get_driver_pins()) {
        pending.push_back(driver);
      }
    }
  }
  return true;
}

Source_state_table inspect_source_state(const partition::Region_body& rb, const Clock_gates& clocks, State_scope scope) {
  if (scope == State_scope::logic && rb.src && rb.src->get_input_node().attr(attrs::memory_module).has()) {
    scope = State_scope::memory;
  }
  Source_state_table table;
  table.source_graph = rb.src ? std::string{rb.src->get_name()} : rb.module_name;
  table.scope = scope;
  absl::flat_hash_set<hhds::Pin_class> boundaries;
  absl::flat_hash_map<hhds::Node_class, int32_t> gate_latches;
  for (const auto& p : rb.inputs) {
    boundaries.insert(p.src_driver);
  }
  for (size_t i = 0; i < clocks.gates.size(); ++i) {
    gate_latches.emplace(clocks.gates[i].latch, static_cast<int32_t>(i));
    const auto& gate = clocks.gates[i];
    table.clocks.push_back({source_signal(gate.gclk), source_signal(gate.clk_src), source_signal(gate.en_drv), gate.latch.get_debug_nid(), gate.parent,
                            gate.name, node_span(rb, gate.latch)});
  }
  for (const auto& n : rb.nodes) {
    const auto op = gu::type_op_of(n);
    if (op != Ntype_op::Flop && op != Ntype_op::Latch && op != Ntype_op::Memory && op != Ntype_op::Clock_cell && op != Ntype_op::Sub) {
      continue;
    }
    Source_state s;
    s.node = n.get_debug_nid();
    s.span = node_span(rb, n);
    if (op == Ntype_op::Memory) {
      s.role = State_role::memory;
    } else if (op == Ntype_op::Clock_cell) {
      s.role = State_role::icg;
    } else if (op == Ntype_op::Sub) {
      s.role = n.get_subnode_graph() ? State_role::hierarchy : State_role::opaque;
    } else {
      const auto q = n.get_driver_pin(0);
      s.q = source_signal(q);
      s.name = q.is_invalid() ? std::string{} : gu::wire_name(q);
      if (s.name.empty()) {
        s.name = std::format("{}__state{}", rb.module_name, s.node);
      }
      s.bits = q.is_invalid() ? 0 : static_cast<uint32_t>(std::max(1, gu::bits_of(q)));
      s.packed_lsb = n.attr(attrs::packed_lsb).get_or(0);
      s.width_known = !q.is_invalid() && gu::bits_of(q) > 0;
      s.stages = op == Ntype_op::Flop ? static_cast<uint32_t>(pipeline_depth(n)) : 1;
      s.data = source_signal(gu::get_driver_of_sink_name(n, "din"));
      s.enable = source_signal(gu::get_driver_of_sink_name(n, "enable"));
      s.reset = source_signal(gu::get_driver_of_sink_name(n, "reset_pin"));
      s.initial = source_signal(gu::get_driver_of_sink_name(n, "initial"));
      auto clock = gu::get_driver_of_sink_name(n, op == Ntype_op::Flop ? "clock_pin" : "enable");
      s.clock = source_signal(clock);
      const auto root = clock_root(clock, boundaries);
      s.clock_root = source_signal(root);
      if (auto gate = clocks.by_output.find(root); gate != clocks.by_output.end()) {
        s.icg = gate->second;
      }
      auto edge = gu::get_driver_of_sink_name(n, "posclk");
      s.clock_edge_known = edge.is_invalid() || (edge.is_const() && !gu::const_of(edge).has_unknowns());
      s.neg_clock = edge.is_const() && gu::const_of(edge).is_known_false();
      auto negative_reset = gu::get_driver_of_sink_name(n, "negreset");
      s.neg_reset = negative_reset.is_const() && gu::const_of(negative_reset).bit_test(0);
      auto async = gu::get_driver_of_sink_name(n, "async");
      s.async_reset = s.reset.present && async.is_const() && !gu::const_of(async).is_known_false();
      s.power_on = s.initial.present && !s.reset.present;
      if (scope == State_scope::memory) {
        s.role = State_role::memory;
      } else if (scope == State_scope::opaque) {
        s.role = State_role::opaque;
      } else if (auto gate = gate_latches.find(n); gate != gate_latches.end()) {
        s.role = State_role::icg;
        s.icg = gate->second;
      } else {
        s.role = op == Ntype_op::Flop ? State_role::register_candidate : State_role::transparent_latch;
      }
    }
    if (s.name.empty()) {
      s.name = node_identity(n);
    }
    table.sources.push_back(std::move(s));
  }
  return table;
}

Source_state_table inspect_source_state(hhds::Graph& graph) {
  std::vector<hhds::Node_class> nodes;
  for (auto node : graph.body().nodes()) {
    nodes.push_back(node);
  }
  partition::Region_body rb;
  rb.src = &graph;
  rb.module_name = graph.get_name();
  rb.nodes = nodes;
  for (auto pin : graph.get_input_node().out_pins()) {
    rb.inputs.push_back({{}, pin, gu::bits_of(pin), !gu::is_unsign(pin)});
  }
  return inspect_source_state(rb, analyze_clock_gates(rb));
}

bool bind_source_state(Source_state_table& table, const Region_blast& blast) {
  absl::flat_hash_map<uint64_t, size_t> source_index;
  for (size_t i = 0; i < table.sources.size(); ++i) {
    if (!source_index.emplace(table.sources[i].node, i).second) {
      return false;
    }
  }
  std::vector<State_bit> bits;
  std::vector<uint64_t> counts(table.sources.size());
  absl::flat_hash_set<std::pair<size_t, uint32_t>> stages;
  std::vector<bool> seen(blast.lnet.latches().size());
  for (const auto& f : blast.flops) {
    auto found = source_index.find(f.node.get_debug_nid());
    if (found == source_index.end() || f.bits <= 0 || f.latch.size() != static_cast<size_t>(f.bits) || f.qbits.size() != f.latch.size()) {
      return false;
    }
    const auto i = found->second;
    const auto& source = table.sources[i];
    const auto stage = f.stage;
    if (source.bits != static_cast<uint32_t>(f.bits) || stage >= source.stages || !stages.emplace(i, stage).second) {
      return false;
    }
    for (uint32_t bit = 0; bit < source.bits; ++bit) {
      const auto k = f.latch[bit];
      if (k >= seen.size() || seen[k]) {
        return false;
      }
      const auto& latch = blast.lnet.latch(k);
      if (latch.q != f.qbits[bit] || latch.d >= blast.lnet.size()) {
        return false;
      }
      seen[k] = true;
      auto name = stage + 1 < source.stages ? std::format("___pipe{}_{}", stage, source.name) : source.name;
      if (source.bits > 1 || source.packed_lsb) {
        name = bus_name::bit(name, bus_name::declared_index(source.packed_lsb, bit));
      }
      bits.push_back({
          static_cast<uint32_t>(i), stage, bit, k, std::move(name), {latch.q,        false},
               {latch.d, f.d_inverted}
      });
      ++counts[i];
    }
  }
  if (!std::all_of(seen.begin(), seen.end(), [](bool value) { return value; })) {
    return false;
  }
  for (size_t i = 0; i < counts.size(); ++i) {
    if (counts[i] != 0 && counts[i] != uint64_t{table.sources[i].bits} * table.sources[i].stages) {
      return false;
    }
  }
  table.bits = std::move(bits);
  for (size_t i = 0; i < counts.size(); ++i) {
    table.sources[i].translated_bits = counts[i];
  }
  return true;
}

bool validate_state_controls(const Source_state_table& table, const Lnet& net) {
  for (const auto& signal : table.control_signals) {
    if (signal.output >= net.outputs().size() || (!signal.roles && !signal.preroute_excluded) || (signal.roles & ~(attrs::signal_clock | attrs::signal_reset))
        || ((signal.preroute_root || signal.preroute_cut) && !signal.preroute_excluded)) {
      return false;
    }
  }
  return true;
}

}  // namespace livehd::synth
