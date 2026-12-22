// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "critical_targets.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "bind_graph.hpp"

namespace livehd::timing {
namespace {
constexpr auto invalid = fast::no_index;
}

uint32_t Critical_targets::context(const hhds::Occurrence_path& path, hhds::Definition_index leaf) const {
  if (path.root_gid() != root_) {
    return invalid;
  }
  auto steps = path.steps();
  // For a mapped Sub, HHDS includes the leaf site in the occurrence identity.
  if (!steps.empty() && steps.back().subnode == leaf) {
    if (steps.back().ordinal) {
      return invalid;  // A grouped leaf requires its own numeric binding.
    }
    steps = steps.first(steps.size() - 1);
  }
  uint32_t id = 0;
  for (const auto& step : steps) {
    const auto found = contexts_.find({id, step.subnode.gid, step.subnode.value, step.ordinal});
    if (found == contexts_.end()) {
      return invalid;
    }
    id = found->second;
  }
  return id;
}

const Critical_target* Critical_targets::find(uint32_t ctx, hhds::Definition_index cell) const {
  const auto found = by_node_.find({ctx, cell.gid, cell.value});
  return found == by_node_.end() ? nullptr : &cells_[found->second];
}

const Critical_target* Critical_targets::find(const hhds::Node_class& cell) const { return cell.is_valid() ? find(0, cell.get_definition_index()) : nullptr; }

const Critical_target* Critical_targets::find(const hhds::Occurrence_node& cell) const {
  if (!cell.is_valid()) {
    return nullptr;
  }
  const auto key = cell.get_definition_index();
  return find(context(cell.path(), key), key);
}

const Critical_target* Critical_targets::find(std::string_view name) const {
  const auto found = by_name_.find(name);
  return found == by_name_.end() ? nullptr : &cells_[found->second];
}

float Critical_targets::pin_score(uint32_t ctx, hhds::Definition_index pin) const {
  const auto found = pins_.find({ctx, pin.gid, pin.value});
  return found == pins_.end() ? -1.f : found->second;
}

float Critical_targets::pin_score(const hhds::Pin_class& sink) const {
  return sink.is_valid() && sink.is_sink() ? pin_score(0, sink.get_definition_index()) : -1.f;
}

float Critical_targets::pin_score(const hhds::Occurrence_pin& sink) const {
  return sink.is_valid() && sink.is_sink()
             ? pin_score(context(sink.path(), sink.base_pin().get_master_node().get_definition_index()), sink.get_definition_index())
             : -1.f;
}

Critical_ranking rank_critical_cells(const fast::Engine& engine, const fast::Bound_graph& bound, Critical_target_policy policy) {
  return Critical_targets::collect(engine, bound, policy, false);
}

Critical_targets select_critical_targets(const fast::Engine& engine, const fast::Bound_graph& bound, Critical_target_policy policy) {
  return Critical_targets::collect(engine, bound, policy, true);
}

Critical_targets Critical_targets::collect(const fast::Engine& engine, const fast::Bound_graph& bound, Critical_target_policy policy, bool index) {
  if (!std::isfinite(policy.max_cell_percent) || policy.max_cell_percent < 0 || policy.max_cell_percent > 100) {
    throw std::invalid_argument("max_cell_percent must be in [0, 100]");
  }
  Critical_targets result;
  result.root_ = bound.root;
  result.relations_ = engine.critical_relations();
  result.approximate_ = engine.approximate_criticality();
  const auto arcs = engine.cell_criticality();
  if (arcs.empty()) {
    return result;
  }
  for (uint32_t ctx = 1; index && ctx < bound.context_paths.size(); ++ctx) {
    uint32_t parent = 0;
    for (const auto& step : bound.context_paths[ctx]) {
      parent = result.contexts_.try_emplace({parent, step.site_gid, step.site_value, step.ordinal}, ctx).first->second;
    }
  }
  const auto& netlist = *bound.netlist;
  std::vector<uint32_t> levels(netlist.cells()), pin_levels(netlist.pins());
  for (const auto pin : netlist.order()) {
    const auto net = netlist.net_of(pin);
    const auto cell = netlist.cell_of(pin);
    if (net != fast::no_index && !netlist.is_driver(pin)) {
      pin_levels[pin] = pin_levels[netlist.driver_of(net)];
      continue;
    }
    const auto type = netlist.type_of(cell);
    for (const auto& arc : netlist.types().arcs_into(type, netlist.local_of(pin))) {
      if (arc.kind == fast::Arc_kind::combinational) {
        pin_levels[pin] = std::max(pin_levels[pin], 1 + pin_levels[netlist.pin(cell, arc.from)]);
      }
    }
    levels[cell] = std::max(levels[cell], pin_levels[pin]);
  }
  std::vector<uint32_t> candidates;
  const bool has_graph = bound.cell_node.size() == netlist.cells();
  for (uint32_t c = 0; c < netlist.cells(); ++c) {
    const auto& type = netlist.types().type(netlist.type_of(c));
    if (index && has_graph && bound.cell_node[c].is_valid()) {
      const auto node = bound.cell_node[c];
      for (uint32_t local = 0; local < type.pin_count; ++local) {
        const auto pin = netlist.pin(c, local);
        const auto value = engine.criticality(pin);
        if (value < 0 || netlist.pin_type(pin).direction != fast::Direction::input) {
          continue;
        }
        const auto sink = node.get_sink_pin(netlist.pin_type(pin).name);
        if (sink.is_valid()) {
          const auto key = sink.get_definition_index();
          result.pins_.emplace(Critical_targets::Key{bound.cell_context[c], key.gid, key.value}, value);
        }
      }
    }
    if (!bound.target_editable(c, policy.size_explicit_cells)) {
      continue;
    }
    if (type.sequential || type.clock_gate || type.memory || type.latch || !engine.timed_combinational()[c]) {
      continue;
    }
    ++result.population_;
    if (arcs[c].score >= 0) {
      candidates.push_back(c);
    }
  }
  result.candidates_ = candidates.size();
  const auto limit = std::min(candidates.size(), size_t(std::floor(result.population_ * policy.max_cell_percent / 100)));
  const auto before = [&](uint32_t a, uint32_t b) {
    const auto left = std::tie(arcs[a].score, levels[a], arcs[a].relative_delay);
    const auto right = std::tie(arcs[b].score, levels[b], arcs[b].relative_delay);
    return left != right ? left > right : bound.name(a) < bound.name(b);
  };
  std::partial_sort(candidates.begin(), candidates.begin() + limit, candidates.end(), before);
  candidates.resize(limit);
  std::vector<bool> selected(netlist.cells());
  for (const auto c : candidates) {
    selected[c] = true;
  }
  for (const auto c : candidates) {
    bool root = false;
    unsigned sinks = 0;
    const auto& type = netlist.types().type(netlist.type_of(c));
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      const auto pin = netlist.pin(c, local);
      if (!netlist.is_driver(pin)) {
        continue;
      }
      for (const auto sink : netlist.sinks_of(netlist.net_of(pin))) {
        root |= !selected[netlist.cell_of(sink)];
        sinks += std::isfinite(engine.slack(sink));
      }
    }
    const uint32_t id = result.cells_.size();
    const auto node = has_graph && bound.cell_node[c].is_valid() ? bound.cell_node[c].get_definition_index() : hhds::Definition_index{};
    if (index) {
      result.names_.emplace_back(bound.name(c));
      result.by_name_.emplace(result.names_.back(), id);
      if (has_graph) {
        result.by_node_.emplace(Critical_targets::Key{bound.cell_context[c], node.gid, node.value}, id);
      }
    }
    result.cells_.push_back({node, id, id + 1, arcs[c].score, arcs[c].slack_ps, root || sinks != 1, arcs[c].relation});
  }
  return result;
}

}  // namespace livehd::timing
