// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sram_clock_gate.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <vector>

#include "attr_carry.hpp"
#include "diag.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/timing/bind_graph.hpp"

namespace lhd {
namespace {
namespace fast = livehd::timing::fast;
namespace gu = livehd::graph_util;
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
using Key = std::pair<hhds::Gid, hhds::Nid>;
using Macro = livehd::synth::Sram_macro;
using Gate = livehd::liberty::Icg_cell;
constexpr float slack_tolerance_ps = 0.001F;

Key key(const Node& node) {
  const auto id = node.get_definition_index();
  return {id.gid, id.value};
}

struct Trial {
  Node memory;
  Pin clock, sink;
  std::vector<std::pair<Pin, int>> terms;
  std::vector<Node> added;
  size_t instances = 0;
  double area = 0;
  bool eligible = true;
};

bool controls(Trial& trial, const Macro& macro) {
  trial.sink = gu::find_sink_pin(trial.memory, "clk");
  trial.clock = gu::get_driver_of_sink_name(trial.memory, "clk");
  if (trial.clock.is_invalid() || trial.clock.is_const()) {
    return false;
  }
  for (const auto& name : macro.clock_enables) {
    const auto pin = gu::get_driver_of_sink_name(trial.memory, name);
    if (pin.is_invalid()) {
      return false;  // An absent enable means an unconditional access.
    }
    if (pin.is_const()) {
      if (!gu::const_of(pin).is_known_zero()) {
        return false;
      }
      continue;
    }
    const auto width = trial.memory.get_subnode_io()->get_bits(name);
    if (width < 1) {
      return false;
    }
    const auto term = std::pair{pin, static_cast<int>(width)};
    if (std::ranges::find(trial.terms, term) == trial.terms.end()) {
      trial.terms.push_back(term);
    }
  }
  return !trial.terms.empty();
}

// Use characterized cells from the mapping library, including libraries with only a NOR and an inverter.
struct Reduction {
  livehd::synth::Cell_decl pair;
  std::optional<livehd::synth::Cell_decl> invert;
  double area = 0;
};

std::optional<Reduction> reduction(hhds::GraphLibrary& library, const livehd::tmap::Match_library& cells) {
  constexpr uint64_t or2 = 0xeeeeeeeeeeeeeeeeULL;
  for (const auto truth : {or2, ~or2}) {
    for (const auto& match : cells.matches(truth, 2)) {
      if (match.neg) {
        continue;
      }
      Reduction r;
      r.pair = livehd::synth::declare_cell(library, cells.cells().type(match.gate));
      r.area = cells.gate(match.gate).area;
      if (truth != or2) {
        r.invert = livehd::synth::declare_cell(library, cells.cells().type(cells.inverter()));
        r.area += cells.gate(cells.inverter()).area;
      }
      return r;
    }
  }
  return std::nullopt;
}

void install(Trial& t, const Gate& gate, const std::optional<Reduction>& combine) {
  auto& graph = *t.memory.get_graph();
  const auto add = [&](const auto& io, std::string_view role) {
    auto node = gu::create_typed_node(graph, Ntype_op::Sub);
    node.set_subnode(io);
    node.attr(hhds::attrs::name).set(std::format("sram_{}_{}", role, node.get_debug_nid()));
    gu::set_color(node, gu::node_color_of(t.memory));
    t.added.push_back(node);
    return node;
  };
  // Keep all functional port controls. One shared pulse may serve any subset of the ports.
  std::vector<Pin> requests;
  for (const auto& [pin, width] : t.terms) {
    if (width == 1) {
      requests.push_back(pin);
      continue;
    }
    for (int bit = 0; bit < width; ++bit) {
      auto take = gu::create_get_mask(graph, pin, bit);
      t.added.push_back(take);
      auto out = take.create_driver_pin(0);
      gu::set_ubits(out, 1);
      requests.push_back(out);
    }
  }
  // Pair adjacent requests at each level, including the lanes of partial writes.
  while (requests.size() > 1) {
    size_t count = 0;
    for (size_t i = 0; i < requests.size(); i += 2) {
      if (i + 1 == requests.size()) {
        requests[count++] = requests[i];
        break;
      }
      auto node = add(combine->pair.io, "or");
      requests[i].connect_sink(node.create_sink_pin(combine->pair.input_names[0]));
      requests[i + 1].connect_sink(node.create_sink_pin(combine->pair.input_names[1]));
      auto out = node.create_driver_pin(combine->pair.output_name);
      gu::set_ubits(out, 1);
      if (combine->invert) {
        auto inv = add(combine->invert->io, "inv");
        out.connect_sink(inv.create_sink_pin(combine->invert->input_names.front()));
        out = inv.create_driver_pin(combine->invert->output_name);
        gu::set_ubits(out, 1);
      }
      requests[count++] = out;
      t.area += combine->area;
    }
    requests.resize(count);
  }
  auto gate_node = add(livehd::liberty::create_icg_io(*graph.get_io()->get_library(), gate), "icg");
  t.area += gate.area;
  t.clock.connect_sink(gate_node.create_sink_pin(gate.clk_pin));
  requests.front().connect_sink(gate_node.create_sink_pin(gate.en_pin));
  if (!gate.test_pin.empty()) {
    gu::create_const(graph, *Dlop::create_integer(0)).connect_sink(gate_node.create_sink_pin(gate.test_pin));
  }
  auto clock = gate_node.create_driver_pin(gate.out_pin);
  gu::set_ubits(clock, 1);
  t.sink.del_sink(t.clock);
  clock.connect_sink(t.sink);
}

void restore(Trial& t) {
  gu::drop_drivers(t.sink);
  t.clock.connect_sink(t.sink);
  while (!t.added.empty()) {
    auto node = t.added.back();
    gu::drop_drivers(node);
    node.del_node();
    t.added.pop_back();
  }
}

// A macro behind an existing gate already has a clock owner. Follow clock buffers across
// hierarchy, but never add a new gating level to an authored clock or generated domain.
bool primary_clock(const fast::Netlist& nl, uint32_t cell) {
  auto pin = nl.pin(cell, "clk");
  for (size_t hops = 0; pin != fast::no_index && hops < nl.cells(); ++hops) {
    const auto net = nl.net_of(pin);
    if (net == fast::no_index) {
      return false;
    }
    const auto owner = nl.cell_of(nl.driver_of(net));
    if (nl.type_of(owner) == fast::Cell_types::input_port_type) {
      return true;
    }
    const auto& shape = nl.types().type(nl.type_of(owner)).clock_shape;
    if (shape.kind != livehd::liberty::Clock_cell_kind::wire || shape.polarity || shape.inputs.size() != 1) {
      return false;
    }
    pin = nl.pin(owner, shape.inputs.front());
  }
  return false;
}

// Slack propagates backwards through the asynchronous read arcs, so this catches paths through the
// array as well as paths ending at a write pin or launched by a synchronous read. Check ties too.
float memory_slack(fast::Synth_timing& timing, uint32_t cell) {
  const auto& nl = *timing.bound().netlist;
  auto& engine = timing.engine();
  const auto clk = nl.pin(cell, "clk");
  if (clk == fast::no_index || !engine.clock_network(clk) || !nl.types().type(nl.type_of(cell)).characterized_memory) {
    return std::numeric_limits<float>::infinity();
  }
  float slack = std::numeric_limits<float>::infinity();
  for (auto pin = nl.first_pin(cell); pin < nl.first_pin(cell + 1); ++pin) {
    if (pin != clk) {
      slack = std::min(slack, engine.slack(pin));
    }
  }
  return slack;
}

bool off_critical_path(float slack, float wns) { return std::isfinite(slack) && slack > wns + slack_tolerance_ps; }

}  // namespace

Sram_gate_result gate_srams(hhds::Graph& top, std::span<const Macro> macros, fast::Report_inputs inputs, const Gate& gate,
                            const livehd::tmap::Match_library* cells, uint32_t min_bits, uint32_t max_fanout) {
  Sram_gate_result result;
  std::map<std::string, const Macro*, std::less<>> candidates;
  for (const auto& m : macros) {
    if (!m.clock_enables.empty() && m.bits * m.size >= min_bits) {
      candidates.emplace(m.name, &m);
    }
  }
  if (candidates.empty() || inputs.sdc_text.empty()) {
    return result;
  }
  fast::Synth_timing timing(top, inputs);
  const auto before = timing.engine().wns();
  if (!std::isfinite(before) || !timing.engine().constraints().unsupported.empty()) {
    livehd::diag::stat("lhd.synth", "sram-clock", "time").msg("skipped SRAM gating: setup WNS={} ps or unsupported constraints", before).emit();
    return result;
  }
  std::map<Key, Trial> trials;
  {
    const auto& bound = timing.bound();
    const auto& nl = *bound.netlist;
    for (uint32_t cell = 0; cell < nl.cells(); ++cell) {
      const auto& type = nl.types().type(nl.type_of(cell));
      if (!type.memory) {
        continue;
      }
      const auto found = candidates.find(type.name);
      const auto& node = bound.cell_node[cell];
      if (found == candidates.end() || node.is_invalid()) {
        continue;
      }
      auto [it, fresh] = trials.try_emplace(key(node));
      auto& t = it->second;
      if (fresh) {
        t.memory = node;
        if (!controls(t, *found->second)) {
          t.terms.clear();  // Even one unconditional access needs every clock edge.
        }
      }
      ++t.instances;
      const auto slack = memory_slack(timing, cell);
      const bool primary = primary_clock(nl, cell);
      const bool off_path = off_critical_path(slack, before);
      livehd::diag::info("lhd.synth", "sram-clock", "time")
          .msg("memory={} setup_slack_ps={} off_critical_path={} primary_clock={} conditional={}", bound.name(cell), slack, off_path, primary, !t.terms.empty())
          .emit();
      t.eligible &= !t.terms.empty() && primary && off_path;
    }
  }
  std::optional<Reduction> combine;
  std::map<Key, Trial*> gates, reductions;
  for (auto& [id, t] : trials) {
    if (!t.eligible) {
      continue;
    }
    if (t.terms.size() != 1 || t.terms.front().second != 1) {
      if (!combine && cells) {
        combine = reduction(*top.get_io()->get_library(), *cells);
      }
      if (!combine) {
        continue;
      }
    }
    install(t, gate, combine);
    gates.emplace(key(t.added.back()), &t);
    for (const auto& node : t.added) {
      if (node != t.added.back() && gu::is_type_sub(node)) {
        reductions.emplace(key(node), &t);
      }
    }
    result.candidates += t.instances;
  }
  if (gates.empty()) {
    return result;
  }
  // The timing binding still holds the ungated netlist. Freeze its regions before the first rebind.
  inputs.wire.regions = timing.wire_regions();
  // An aggressive target can already have many failures. One improvement must not mask
  // another endpoint getting worse. Netlist pin indices can change across a rebind.
  const auto before_tns = timing.engine().tns();
  const auto endpoint = [&](uint32_t pin) {
    const auto& bound = timing.bound();
    const auto& nl = *bound.netlist;
    return std::pair{std::string(bound.name(nl.cell_of(pin))), nl.pin_type(pin).name};
  };
  std::map<std::pair<std::string, std::string>, float> failures;
  if (before < 0) {
    for (const auto& [pin, slack] : timing.engine().failing_endpoints(0)) {
      failures.emplace(endpoint(pin), slack);
    }
  }
  // Validate the actual mapped loads, including new ICG enable checks. A definition must pass in
  // every occurrence. If a subset loses, time the survivors once more before publishing them.
  for (int round = 0; round < 2; ++round) {
    timing.rebind(top, inputs);
    const auto after = timing.engine().wns();
    const auto& bound = timing.bound();
    const auto& nl = *bound.netlist;
    std::map<Trial*, size_t> checked;
    const auto allowed_load = [&](uint32_t pin) {
      const auto net = nl.net_of(pin);
      if (net == fast::no_index) {
        return nl.constants().contains(pin);
      }
      return (max_fanout < 2 || nl.sinks_of(net).size() <= max_fanout) && !timing.engine().pin_electrical(nl.driver_of(net)).count;
    };
    for (uint32_t cell = 0; cell < nl.cells(); ++cell) {
      const auto& node = bound.cell_node[cell];
      if (node.is_invalid()) {
        continue;
      }
      const auto& type = nl.types().type(nl.type_of(cell));
      if (type.memory) {
        if (auto it = trials.find(key(node)); it != trials.end() && !it->second.added.empty()) {
          const auto slack = memory_slack(timing, cell);
          it->second.eligible &= off_critical_path(slack, after);
          livehd::diag::info("lhd.synth", "sram-clock", "time").msg("trial={} memory={} setup_slack_ps={}", round + 1, bound.name(cell), slack).emit();
        }
      } else if (type.clock_gate) {
        if (auto it = gates.find(key(node)); it != gates.end()) {
          auto& t = *it->second;
          const auto pin = nl.pin(cell, gate.en_pin);
          if (pin == fast::no_index || !type.characterized_gate) {
            t.eligible = false;
            continue;
          }
          const auto output = nl.pin(cell, gate.out_pin);
          if (!allowed_load(pin) || output == fast::no_index || !allowed_load(output)) {
            t.eligible = false;
            continue;
          }
          const auto slack = timing.engine().endpoint_setup_slack(pin);
          ++checked[&t];
          t.eligible &= slack >= 0 && off_critical_path(slack, after) && timing.engine().hold_slack(pin) >= 0;
        }
      } else if (!reductions.empty()) {
        if (auto it = reductions.find(key(node)); it != reductions.end()) {
          for (auto pin = nl.first_pin(cell); pin < nl.first_pin(cell + 1); ++pin) {
            if (nl.pin_type(pin).direction == fast::Direction::input) {
              it->second->eligible &= allowed_load(pin);
            }
          }
        }
      }
    }
    const auto after_tns = timing.engine().tns();
    size_t worse = 0;
    if (after < 0) {
      for (const auto& [pin, slack] : timing.engine().failing_endpoints(0)) {
        const auto prior = failures.find(endpoint(pin));
        if (prior == failures.end() || slack + slack_tolerance_ps < prior->second) {
          ++worse;
          // A heavier write-enable net can slow an already failing SRAM input
          // without affecting WNS. Remove its gate and retry the other banks.
          const auto& node = bound.cell_node[nl.cell_of(pin)];
          if (!node.is_invalid()) {
            if (auto it = trials.find(key(node)); it != trials.end()) {
              it->second.eligible = false;
            }
          }
        }
      }
    }
    const bool clean = std::isfinite(after) && after + slack_tolerance_ps >= before && after_tns >= before_tns && !worse
                       && timing.engine().constraints().unsupported.empty();
    livehd::diag::info("lhd.synth", "sram-clock", "time")
        .msg("trial={} setup WNS={} -> {} ps, TNS={} -> {} ps, new_or_worse_failures={}", round + 1, before, after, before_tns, after_tns, worse)
        .emit();
    const auto failed = [&](const auto& kv) { return !kv.second->eligible || checked[kv.second] != kv.second->instances; };
    const bool lost = std::ranges::any_of(gates, failed);
    if (clean && !lost) {
      break;
    }
    const bool reject_all = round != 0 || !lost;
    std::erase_if(gates, [&](const auto& kv) {
      if (reject_all || failed(kv)) {
        restore(*kv.second);
        return true;
      }
      return false;
    });
    if (gates.empty()) {
      break;
    }
  }
  for (const auto& [id, t] : gates) {
    result.gated += t->instances;
    result.added_area += t->area * t->instances;
  }
  if (result.gated) {
    result.regions = inputs.wire.regions;
  }
  livehd::diag::stat("lhd.synth", "sram-clock", "time")
      .msg("setup WNS={} ps, gated={}/{} SRAM instances, added area={}", before, result.gated, result.candidates, result.added_area)
      .emit();
  return result;
}
}  // namespace lhd
