// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cell_netlist.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <tuple>
#include <utility>

#include "attrs.hpp"
#include "hhds/attrs/name.hpp"

namespace livehd::synth {

namespace {
constexpr uint64_t kIdentity = 0xAAAAAAAAAAAAAAAAULL;  // f(x) = x0, replicated
}

Cell_decl declare_cell(hhds::GraphLibrary& outlib, const Cell_type& type) {
  Cell_decl desc;
  desc.name = type.name;
  desc.output_name = type.output;
  desc.io = outlib.find_io(desc.name);
  const bool fresh = !desc.io;
  if (fresh) {
    desc.io = outlib.create_io(desc.name);
  }
  hhds::Port_id pid = 1;
  for (const auto& input : type.inputs) {
    desc.input_names.push_back(input);
    if (fresh) {
      desc.io->add_input(desc.input_names.back(), pid);
      desc.io->set_bits(desc.input_names.back(), 1);
    }
    ++pid;
  }
  if (fresh) {
    desc.io->add_output(desc.output_name, pid);
    desc.io->set_bits(desc.output_name, 1);
  }
  return desc;
}

std::string mapped_net_of(const hhds::Pin_class& output) {
  if (const auto name = output.attr(attrs::mapped_net); name.has()) {
    return std::string(name.get());
  }
  const auto node = output.get_master_node();
  const auto io = node.get_subnode_io();
  std::string name(node.get_name());
  if (!name.empty() && io && io->get_output_pin_decls().size() > 1) {
    name += std::format("/{}", output.get_port_id());
  }
  return name;
}

void keep_mapped_net(const hhds::Pin_class& from, const hhds::Pin_class& to) {
  if (auto name = mapped_net_of(from); !name.empty()) {
    to.attr(attrs::mapped_net).set(std::move(name));
  }
}

uint32_t Cell_library::add(Cell_type type) {
  const auto id = static_cast<uint32_t>(types_.size());
  if (type.inputs.size() == 1 && type.truth == kIdentity) {
    auto& smallest = buffers_[type.clock_buffer];
    if (!smallest || type.area < types_[*smallest].area) {
      smallest = id;
    }
  }
  if (type.inputs.size() <= 6) {
    const auto key = std::pair<size_t, uint64_t>{type.inputs.size(), type.truth};
    auto it = twin_.find(key);
    if (it == twin_.end() || std::tie(type.clock_buffer, type.area) < std::tie(types_[it->second].clock_buffer, types_[it->second].area)) {
      twin_[key] = id;
    }
  }
  types_.push_back(std::move(type));
  return id;
}

void Cell_library::select_fanout_buffer(const std::function<float(uint32_t)>& stage_delay) {
  float fastest = std::numeric_limits<float>::infinity();
  std::vector<std::pair<uint32_t, float>> candidates;
  fanout_buffer_.reset();
  for (uint32_t id = 0; id < size(); ++id) {
    if (!tree_buffer(id, false)) {
      continue;
    }
    const float delay = stage_delay(id);
    if (std::isfinite(delay) && delay >= 0) {
      candidates.emplace_back(id, delay);
      fastest = std::min(fastest, delay);
    }
  }
  for (const auto& [id, delay] : candidates) {
    if (delay <= 1.2F * fastest && (!fanout_buffer_ || type(id).area < type(*fanout_buffer_).area)) {
      fanout_buffer_ = id;
    }
  }
}

void Cell_library::characterize_trees(const std::function<float(uint32_t id, float load_ff)>& stage_delay, const std::function<float(uint32_t id)>& input_ff,
                                      float stage_load_ff, const std::function<float(uint32_t id)>& edge_cost) {
  tree_drives_.clear();
  tree_buffers_ = {};
  tree_inverters_ = {};
  tree_sizes_.clear();
  tree_typical_slope_ = 0;
  tree_stage_load_ff_ = stage_load_ff;
  select_fanout_buffer([&](uint32_t id) { return stage_delay(id, stage_load_ff); });
  if (!fanout_buffer_ || !(stage_load_ff > 0)) {
    return;
  }
  tree_drives_.resize(size());
  std::vector<float> slopes;
  for (uint32_t id = 0; id < size(); ++id) {
    auto& drive = tree_drives_[id];
    drive.input_ff = std::max(0.0F, input_ff(id));
    const float unloaded = stage_delay(id, 0), loaded = stage_delay(id, stage_load_ff);
    if (!std::isfinite(unloaded) || !std::isfinite(loaded) || unloaded < 0 || !(loaded > unloaded)) {
      continue;
    }
    drive.unloaded_ps = unloaded;
    drive.slope = (loaded - unloaded) / stage_load_ff;
    if (types_[id].truth != 0) {
      slopes.push_back(drive.slope);
    }
  }
  if (slopes.empty()) {
    tree_drives_.clear();
    return;
  }
  if (edge_cost) {
    // An inverter meets a real edge where half a buffer would.
    const float half = 0.5F * edge_cost(*fanout_buffer_);
    for (uint32_t id = 0; id < size(); ++id) {
      if (is_inverter(id) && tree_drives_[id].slope > 0) {
        if (const float extra = edge_cost(id) - half; std::isfinite(extra) && extra > 0) {
          tree_drives_[id].unloaded_ps += extra;
        }
      }
    }
  }
  std::nth_element(slopes.begin(), slopes.begin() + static_cast<std::ptrdiff_t>(slopes.size() / 2), slopes.end());
  tree_typical_slope_ = slopes[slopes.size() / 2];
  const auto beats = [&](uint32_t a, uint32_t b) {
    const auto &x = tree_drives_[a], &y = tree_drives_[b];
    if (x.input_ff > y.input_ff || x.unloaded_ps > y.unloaded_ps || x.slope > y.slope) {
      return false;
    }
    // Equal on all three: the smaller one, then the first listed.
    return x.input_ff < y.input_ff || x.unloaded_ps < y.unloaded_ps || x.slope < y.slope || types_[a].area < types_[b].area
           || (types_[a].area == types_[b].area && a < b);
  };
  // Of a single-input function, the cells no other one beats, lightest input first.
  const auto worth_using = [&](bool inverting) {
    const auto of_kind
        = [&](uint32_t id) { return (inverting ? is_inverter(id) : tree_buffer(id, false)) && tree_drives_[id].slope > 0 && tree_drives_[id].input_ff > 0; };
    std::vector<uint32_t> candidates;
    for (uint32_t id = 0; id < size(); ++id) {
      if (of_kind(id)) {
        candidates.push_back(id);
      }
    }
    Tree_choices result;
    for (const auto id : candidates) {
      if (std::ranges::none_of(candidates, [&](auto other) { return beats(other, id); })) {
        result.ids.push_back(id);
      }
    }
    std::stable_sort(result.ids.begin(), result.ids.end(), [&](uint32_t a, uint32_t b) { return tree_drives_[a].input_ff < tree_drives_[b].input_ff; });
    result.by_area = result.ids;
    std::stable_sort(result.by_area.begin(), result.by_area.end(), [&](uint32_t a, uint32_t b) { return types_[a].area < types_[b].area; });
    absl::flat_hash_map<float, uint32_t> slots;
    for (size_t i = 0; i < result.ids.size(); ++i) {
      const auto id = result.ids[i];
      const auto& drive = tree_drives_[id];
      result.slope_slot.push_back(slots.try_emplace(drive.slope, slots.size()).first->second);
      if (!i || drive.unloaded_ps < tree_drives_[result.fastest].unloaded_ps) {
        result.fastest = id;
      }
      if (result.ids.size() <= Tree_choices::block_size) {
        continue;
      }
      if (i % Tree_choices::block_size == 0) {
        result.bounds.push_back(drive);
      } else {
        auto& bound = result.bounds.back();
        bound.unloaded_ps = std::min(bound.unloaded_ps, drive.unloaded_ps);
        bound.slope = std::min(bound.slope, drive.slope);
      }
    }
    result.slopes = slots.size();
    return result;
  };
  tree_buffers_ = worth_using(false);
  if (tree_buffers_.ids.empty()) {
    tree_drives_.clear();
    return;
  }
  tree_inverters_ = worth_using(true);
  // The drive strengths of a function: the same pins in the same order and the same truth table.
  for (uint32_t id = 0; id < size(); ++id) {
    const auto& t = types_[id];
    if (t.truth != 0 && tree_drives_[id].slope > 0) {
      std::string key = std::format("{:x}/{}/{}", t.truth, t.clock_buffer, t.output);
      for (const auto& pin : t.inputs) {
        key += "/" + pin;
      }
      tree_sizes_[std::move(key)].push_back(id);
    }
  }
}

std::span<const uint32_t> Cell_library::tree_sizes(uint32_t id) const {
  const auto& t = types_[id];
  std::string key = std::format("{:x}/{}/{}", t.truth, t.clock_buffer, t.output);
  for (const auto& pin : t.inputs) {
    key += "/" + pin;
  }
  const auto it = tree_sizes_.find(key);
  return it == tree_sizes_.end() ? std::span<const uint32_t>{} : std::span<const uint32_t>{it->second};
}

bool Cell_library::is_identity(uint32_t id) const { return types_[id].inputs.size() == 1 && types_[id].truth == kIdentity; }

bool Cell_library::is_inverter(uint32_t id) const { return types_[id].inputs.size() == 1 && types_[id].truth == ~kIdentity; }

std::optional<uint32_t> Cell_library::inverting_twin(uint32_t id) const {
  const auto& t = types_[id];
  if (t.inputs.size() > 6) {
    return std::nullopt;
  }
  return cheapest(t.inputs.size(), ~t.truth);
}

std::optional<uint32_t> Cell_library::cheapest(size_t pins, uint64_t truth) const {
  const auto it = twin_.find(std::pair<size_t, uint64_t>{pins, truth});
  return it == twin_.end() ? std::nullopt : std::optional<uint32_t>{it->second};
}

const Cell_decl& Cell_library::decl(hhds::GraphLibrary& outlib, uint32_t id) const {
  if (decl_lib_ != &outlib) {
    decls_.clear();
    decl_lib_ = &outlib;
  }
  if (decls_.size() < types_.size()) {
    decls_.resize(types_.size());
  }
  auto& slot = decls_[id];
  if (!slot) {
    slot = declare_cell(outlib, types_[id]);
  }
  return *slot;
}

std::vector<uint32_t> Cell_netlist::readers() const {
  std::vector<uint32_t> count(signals.size(), 0);
  const auto read = [&](uint32_t s) {
    if (s != kNone) {
      ++count[s];
    }
  };
  for (const auto& c : cells) {
    for (auto f : c.fanins) {
      read(f);
    }
  }
  for (auto o : outputs) {
    read(o);
  }
  for (const auto& l : latches) {
    read(l.d);
  }
  return count;
}

std::vector<uint32_t> Cell_netlist::cell_readers() const {
  std::vector<uint32_t> count(signals.size(), 0);
  for (const auto& c : cells) {
    for (auto f : c.fanins) {
      if (f != kNone) {
        ++count[f];
      }
    }
  }
  return count;
}

std::vector<uint32_t> Cell_netlist::boundary_buffer_aliases(const Cell_library& library) const {
  auto remaining = cell_readers();
  std::vector<uint8_t> drives_latch;
  if (first_fanout_buffer != kNone) {
    drives_latch.resize(signals.size());
    for (const auto& latch : latches) {
      if (latch.d != kNone) {
        drives_latch[latch.d] = 1;
      }
    }
  }
  std::vector<uint32_t> producer(signals.size(), kNone);
  std::vector<uint32_t> aliases(signals.size(), kNone);
  std::vector<uint32_t> pending;
  for (uint32_t i = 0; i < cells.size(); ++i) {
    const auto& cell = cells[i];
    if (cell.fanins.size() == 1 && cell.fanins.front() != kNone && library.is_identity(cell.type)) {
      producer[cell.output] = i;
      if (remaining[cell.output] == 0) {
        pending.push_back(i);
      }
    }
  }
  // Remove terminal buffers before testing their drivers. Counting the raw
  // mapped fanouts once retained whole buffer trees when each leaf was a CO
  // decoupler that read-back itself removed. The queue is independent of cell
  // order and visits every removed buffer and its one edge exactly once.
  for (size_t next = 0; next < pending.size(); ++next) {
    const auto& cell = cells[pending[next]];
    const auto input = cell.fanins.front();
    if (!drives_latch.empty() && drives_latch[cell.output]) {
      if (pending[next] >= first_fanout_buffer) {
        continue;  // This buffer bounds real D-pin loads, possibly behind mapper decouplers.
      }
      drives_latch[input] = 1;
    }
    aliases[cell.output] = input;
    if (--remaining[input] == 0 && producer[input] != kNone) {
      pending.push_back(producer[input]);
    }
  }
  return aliases;
}

}  // namespace livehd::synth
