// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_trial.hpp"

#include <map>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "bus_name.hpp"
#include "flatten.hpp"
#include "graph_library_singleton.hpp"
#include "node_util.hpp"
#include "register_lanes.hpp"
#include "register_merge.hpp"

namespace livehd::synth {
namespace gu = graph_util;

namespace {
// A fallback wire name includes a graph-local node number. Freeze the
// definition's number on the private Q before flattening, lane splitting
// or region extraction can assign a different one. Never rename the input.
bool anonymous_flop(const hhds::Node_class& node) { return gu::node_name_of(node).empty() && gu::pin_name_of(node.get_driver_pin(0)).empty(); }
}  // namespace

std::shared_ptr<const Clock_source> Clock_source::capture(const hhds::Graph& graph) {
  auto result = std::shared_ptr<Clock_source>(new Clock_source);
  result->root = copy_with_callees(result->library, graph);
  if (!result->root) {
    return {};
  }
  absl::flat_hash_set<uint64_t> anonymous;
  for (auto node : result->root->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Flop && anonymous_flop(node)) {
      const auto q = node.get_driver_pin(0);
      if (!q.is_invalid()) {
        gu::set_pin_name(q, gu::wire_name(q));
        anonymous.insert(node.get_debug_nid());
      }
    }
  }
  result->table = inspect_source_state(*result->root);
  if (result->table.scope != State_scope::logic) {
    return {};
  }
  for (const auto& state : result->table.sources) {
    result->occurrences.push_back({result->table.source_graph, {}, state.node, anonymous.contains(state.node)});
  }
  return result;
}

namespace {
std::shared_ptr<hhds::Graph> copy_banks(hhds::GraphLibrary& library, hhds::Graph& graph, Source_state_table& table,
                                        std::vector<Clock_occurrence>* occurrences) {
  partition::Flat_origin_map origins;
  auto root = partition::flatten_hierarchy(&graph, &library, graph.get_name(), &origins, /*preserve_modules=*/true, {}, {}, /*physical_names=*/true);
  if (!root) {
    return {};
  }
  // The optional trial can retain a Clock_cell. The parent trial captures
  // all state and refuses any pre-existing clock network.
  absl::flat_hash_map<uint64_t, const partition::Flat_origin*> flops;
  for (const auto& [clone, origin] : origins) {
    if (gu::type_op_of(clone) == Ntype_op::Flop) {
      if (anonymous_flop(origin.src_node)) {
        const auto local = gu::wire_name(origin.src_node.get_driver_pin(0));
        if (local.empty() || clone.get_driver_pin(0).is_invalid()) {
          return {};
        }
        gu::set_pin_name(clone.get_driver_pin(0), std::string(origin.occurrence_prefix()) + local);
      }
      flops.emplace(clone.get_debug_nid(), &origin);
    }
  }
  table = inspect_source_state(*root);
  absl::flat_hash_set<std::string> names;
  for (const auto& state : table.sources) {
    if (!occurrences && state.role == State_role::icg) {
      continue;
    }
    const auto it = flops.find(state.node);
    if (state.role != State_role::register_candidate || it == flops.end() || !names.insert(state.name).second) {
      return {};
    }
    const auto& source = *it->second;
    const auto& node = source.src_node;
    const auto local = gu::wire_name(node.get_driver_pin(0));
    if (local.empty() || state.name != std::string(source.occurrence_prefix()) + local) {
      return {};
    }
    if (occurrences) {
      occurrences->push_back({std::string(node.get_graph()->get_name()), std::string(source.occurrence_prefix()), node.get_debug_nid(), anonymous_flop(node)});
    }
  }
  return root;
}
}  // namespace

std::shared_ptr<const Clock_source> Clock_source::capture_hierarchy(hhds::Graph& graph) {
  auto result = std::shared_ptr<Clock_source>(new Clock_source);
  result->root = copy_banks(result->library, graph, result->table, &result->occurrences);
  return result->root ? result : nullptr;
}

std::optional<size_t> Clock_source::name_anonymous(hhds::GraphLibrary& library, std::span<std::shared_ptr<hhds::Graph>> definitions) {
  size_t count = 0;
  for (const auto& graph : definitions) {
    if (graph) {
      for (auto node : graph->body().nodes()) {
        count += gu::type_op_of(node) == Ntype_op::Flop && anonymous_flop(node);
      }
    }
  }
  if (!count) {
    return 0;
  }
  for (auto& graph : definitions) {
    if (!graph) {
      continue;
    }
    const auto io = library.find_io(graph->get_name());
    auto copy = io ? io->get_graph() : copy_with_callees(library, *graph);
    if (!copy) {
      return {};
    }
    for (auto node : copy->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Flop && anonymous_flop(node)) {
        const auto q = node.get_driver_pin(0);
        if (q.is_invalid()) {
          return {};
        }
        const auto name = gu::wire_name(q);
        node.set_name(name);
        gu::set_pin_name(q, name);
      }
    }
    graph = std::move(copy);
  }
  return count;
}

std::shared_ptr<hhds::Graph> Clock_source::bypass_occurrence(hhds::GraphLibrary& library, hhds::Graph& graph, std::span<const std::string_view> registers) {
  Source_state_table table;
  auto root = copy_banks(library, graph, table, nullptr);
  return root && clock_gate::bypass_optional_group(*root, registers) ? root : nullptr;
}

std::shared_ptr<hhds::Graph> Clock_source::bypass_bits(hhds::GraphLibrary& library, hhds::Graph& graph, std::span<const std::string_view> bits,
                                                       bool hierarchical) {
  const absl::flat_hash_set<std::string_view> selected(bits.begin(), bits.end());
  if (selected.empty() || selected.size() != bits.size()) {
    return {};
  }
  Source_state_table table;
  auto root = hierarchical ? copy_banks(library, graph, table, nullptr) : copy_with_callees(library, graph);
  if (!root) {
    return {};
  }
  // Each bit must already own a separate decision in the proof input.
  // Never split a shared or recovered gate on the strength of its name.
  using Pin = hhds::Pin_class;
  using Node = hhds::Node_class;
  using Key = std::tuple<std::string, hhds::Class_index, std::optional<hhds::Class_index>, hhds::Class_index>;
  absl::flat_hash_map<Key, Pin> retained;
  absl::flat_hash_set<std::string> seen;
  std::vector<std::pair<Pin, Pin>> merge;
  std::vector<std::pair<Node, Pin>> bypass;
  for (auto flop : root->body().nodes()) {
    if (gu::type_op_of(flop) != Ntype_op::Flop) {
      continue;
    }
    const auto q = flop.get_driver_pin(0);
    const auto name = gu::wire_name(q);
    if (selected.contains(name) && !seen.insert(name).second) {
      return {};
    }
    const auto piece = bus_name::parse_register_piece(name);
    const auto clock = gu::get_driver_of_sink_name(flop, "clock_pin");
    if (!piece || bus_name::bit(piece->base, piece->index) != name || gu::bits_of(q) != 1 || clock.is_invalid() || clock.is_const()) {
      continue;
    }
    const auto gate = clock.get_master_node();
    if (gu::type_op_of(gate) != Ntype_op::Clock_cell || clock != gate.get_driver_pin(0) || clock.out_edges().size() != 1
        || !gu::get_driver_of_sink_name(gate, "invert").is_invalid() || !gu::get_driver_of_sink_name(gate, "div").is_invalid()) {
      continue;
    }
    const auto root_clock = gu::get_driver_of_sink_name(gate, "clk_ref");
    const auto required = gu::get_driver_of_sink_name(gate, "en");
    const auto optional = gu::get_driver_of_sink_name(gate, "clock_gate_optional_enable");
    if (root_clock.is_invalid() || root_clock.is_const() || !gu::is_graph_input_pin(root_clock) || optional.is_invalid()) {
      continue;
    }
    if (selected.contains(name)) {
      bypass.emplace_back(gate, q);
      continue;
    }
    const Key key{std::string(piece->base), root_clock.get_class_index(), required.is_invalid() ? std::nullopt : std::optional{required.get_class_index()},
                  optional.get_class_index()};
    const auto [it, fresh] = retained.emplace(key, clock);
    if (!fresh) {
      merge.emplace_back(clock, it->second);
    }
  }
  if (bypass.size() != bits.size()) {
    return {};
  }
  for (const auto& [gate, q] : bypass) {
    diag::outcome("pass.synth", "optional-clock-map", "progress")
        .at(gu::source_span_of(gate))
        .msg("module={} gate={} register={} action=bypass reason=selected-bit", root->get_name(), gate.get_debug_nid(), gu::wire_name(q))
        .emit();
    gu::setup_sink_by_name(gate, "clock_gate_optional_enable").del_sink();
    if (gu::get_driver_of_sink_name(gate, "en").is_invalid()) {
      merge.emplace_back(gate.get_driver_pin(0), gu::get_driver_of_sink_name(gate, "clk_ref"));
    }
  }
  for (const auto& [clock, replacement] : merge) {
    auto gate = clock.get_master_node();
    const auto sink = (*clock.out_edges().begin()).sink;
    sink.del_sink(clock);
    replacement.connect_sink(sink);
    gu::drop_drivers(gate);
    gate.del_node();
  }
  return root;
}

std::unique_ptr<Clock_trial> Clock_source::build(uint32_t min_bits, const Restore& restore, const clock_gate::Admit& admit, std::string_view data_input,
                                                 bool merge_registers) const {
  auto trial = std::make_unique<Clock_trial>();
  trial->origin = shared_from_this();
  trial->root = copy_with_callees(trial->library, *root);
  if (!trial->root) {
    return {};
  }
  std::map<uint64_t, uint32_t> rows;
  for (uint32_t i = 0; i < table.sources.size(); ++i) {
    if (!rows.emplace(table.sources[i].node, i).second) {
      return {};
    }
  }
  // A lane split would make otherwise equal words look different to the
  // mapper. Merge on the unsplit private copy, retaining the original table.
  // Resolve old IDs only: later gates or lanes can reuse a deleted node ID.
  absl::flat_hash_map<uint64_t, uint64_t> merged;
  if (merge_registers) {
    Preparation_budget budget{.admission = admit};
    const auto observe = [&](const auto& duplicate, const auto& survivor) { merged.emplace(duplicate.get_debug_nid(), survivor.get_debug_nid()); };
    if (!merge_equal_registers({&trial->root, 1}, &budget, observe)) {
      return {};
    }
  }
  const auto survivor = [&](uint64_t node) {
    for (auto it = merged.find(node); it != merged.end(); it = merged.find(node)) {
      node = it->second;
    }
    return node;
  };
  std::map<uint64_t, std::vector<uint32_t>> aliases;
  for (const auto& [node, index] : rows) {
    if (merged.contains(node)) {
      aliases[survivor(node)].push_back(index);
    }
  }
  auto moves = clock_gate::factor_input_clocks(trial->root, min_bits, admit, data_input);
  if (!moves) {
    return {};
  }
  // Verify all source identities before splitting any Q. Splitting one
  // register can replace the data edge into a later register.
  for (const auto& move : *moves) {
    const auto row = rows.find(move.reg.get_debug_nid());
    if (row == rows.end()) {
      return {};
    }
    const auto& source = table.sources[row->second];
    const auto matches = [&](const Source_signal& old, const hhds::Pin_class& pin) {
      if (pin.is_invalid()) {
        return !old.present;
      }
      return old.present && survivor(old.node) == pin.get_master_node().get_debug_nid() && old.port == pin.get_port_id();
    };
    // The untouched source closure and its fresh body copy have corresponding
    // node/port indices. Never carry that assumption into a mapped graph.
    if (source.role != State_role::register_candidate || source.stages != 1 || !source.width_known || !source.clock_edge_known || source.neg_clock
        || !matches(source.q, move.reg.get_driver_pin(0)) || !matches(source.clock, move.parent) || !matches(source.enable, move.enable)
        || !matches(source.data, gu::get_driver_of_sink_name(move.reg, "din")) || !matches(source.reset, gu::get_driver_of_sink_name(move.reg, "reset_pin"))
        || !matches(source.initial, gu::get_driver_of_sink_name(move.reg, "initial"))) {
      return {};
    }
  }
  for (const auto& move : *moves) {
    const auto row = rows.find(move.reg.get_debug_nid());
    const auto& source = table.sources[row->second];
    const auto index = static_cast<uint32_t>(trial->controls.size());
    auto& control = trial->controls.emplace_back();
    control.source = row->second;
    if (auto it = aliases.find(source.node); it != aliases.end()) {
      control.aliases = std::move(it->second);
    }
    for (auto pin : move.common) {
      control.common.push_back(source_signal(pin));
    }
    for (auto pin : move.residual) {
      control.residual.push_back(source_signal(pin));
    }
    control.selected_clock = source_signal(move.gated);
    control.selected_enable = source_signal(gu::get_driver_of_sink_name(move.reg, "enable"));
    std::vector<bool> selected(source.bits);
    uint32_t count = 0;
    for (uint32_t bit = 0; bit < source.bits; ++bit) {
      selected[bit] = restore && restore(source, control, bit);
      count += selected[bit];
    }
    const auto restore_hold = [&](const hhds::Node_class& reg) {
      auto enable = gu::setup_sink_by_name(reg, "enable");
      enable.del_sink();
      move.enable.connect_sink(enable);
      auto clock = gu::setup_sink_by_name(reg, "clock_pin");
      clock.del_sink(move.gated);
      move.parent.connect_sink(clock);
    };
    const bool mixed = count && count < source.bits;
    std::vector<hhds::Pin_class> lanes;
    if (mixed) {
      if (admit && !admit("clock-gate-split", source.bits)) {
        return {};
      }
      lanes = gu::split_register_bits(*trial->root, move.reg);
      if (lanes.size() != source.bits) {
        return {};
      }
    }
    if (count) {
      if (mixed) {
        auto restored = control;
        trial->controls.push_back(std::move(restored));
      } else {
        restore_hold(move.reg);
      }
      auto& restored = trial->controls.back();
      restored.restored = true;
      restored.selected_enable = source.enable;
      restored.selected_clock = source.clock;
    }
    for (uint32_t bit = 0; bit < source.bits; ++bit) {
      if (mixed && selected[bit]) {
        restore_hold(lanes[bit].get_master_node());
      }
      trial->bits.push_back({index + (mixed && selected[bit]), 0, bit, mixed ? lanes[bit].get_master_node().get_debug_nid() : source.node, mixed ? 0U : bit});
    }
    if (move.gated.out_edges().empty()) {
      auto gate = move.gated.get_master_node();
      gu::drop_drivers(gate);
      gate.del_node();
    }
  }
  return trial;
}

}  // namespace livehd::synth
