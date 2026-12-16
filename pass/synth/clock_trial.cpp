// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_trial.hpp"

#include <map>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "flatten.hpp"
#include "graph_library_singleton.hpp"
#include "node_util.hpp"
#include "state_sweep.hpp"

namespace livehd::synth {
namespace gu = graph_util;

std::shared_ptr<const Clock_source> Clock_source::capture(const hhds::Graph& graph) {
  auto result = std::shared_ptr<Clock_source>(new Clock_source);
  result->root = copy_with_callees(result->library, graph);
  if (!result->root) {
    return {};
  }
  result->table = inspect_source_state(*result->root);
  if (result->table.scope != State_scope::logic) {
    return {};
  }
  for (const auto& state : result->table.sources) {
    result->occurrences.push_back({result->table.source_graph, {}, state.node});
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
  table = inspect_source_state(*root);
  // The optional trial can retain a Clock_cell. The parent trial captures
  // all state and refuses any pre-existing clock network.
  absl::flat_hash_map<uint64_t, const partition::Flat_origin*> flops;
  for (const auto& [clone, origin] : origins) {
    if (gu::type_op_of(clone) == Ntype_op::Flop) {
      flops.emplace(clone.get_debug_nid(), &origin);
    }
  }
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
      occurrences->push_back({std::string(node.get_graph()->get_name()), std::string(source.occurrence_prefix()), node.get_debug_nid()});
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

std::shared_ptr<hhds::Graph> Clock_source::bypass_occurrence(hhds::GraphLibrary& library, hhds::Graph& graph, std::span<const std::string_view> registers) {
  Source_state_table table;
  auto root = copy_banks(library, graph, table, nullptr);
  return root && clock_gate::bypass_optional_group(*root, registers) ? root : nullptr;
}

std::unique_ptr<Clock_trial> Clock_source::build(uint32_t min_bits, const Restore& restore, const clock_gate::Admit& admit, std::string_view data_input) const {
  auto trial = std::make_unique<Clock_trial>();
  trial->origin = shared_from_this();
  trial->root = copy_with_callees(trial->library, *root);
  if (!trial->root) {
    return {};
  }
  auto moves = clock_gate::factor_input_clocks(trial->root, min_bits, admit, data_input);
  if (!moves) {
    return {};
  }
  std::map<uint64_t, uint32_t> rows;
  for (uint32_t i = 0; i < table.sources.size(); ++i) {
    if (!rows.emplace(table.sources[i].node, i).second) {
      return {};
    }
  }
  // Verify all source identities before splitting any Q. Splitting one
  // register can replace the data edge into a later register.
  for (const auto& move : *moves) {
    const auto row = rows.find(move.reg.get_debug_nid());
    if (row == rows.end()) {
      return {};
    }
    const auto& source = table.sources[row->second];
    const auto matches = [](const Source_signal& old, const hhds::Pin_class& pin) {
      if (pin.is_invalid()) {
        return !old.present;
      }
      return old.present && old.node == pin.get_master_node().get_debug_nid() && old.port == pin.get_port_id();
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
      lanes = split_register_bits(*trial->root, move.reg);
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
