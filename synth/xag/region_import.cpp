// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "region_import.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <map>

namespace livehd::xag {

Semantic_result import_region(const synth::Lnet& net, const synth::Source_state_table& source, Budget& work, uint32_t max_nodes) {
  Semantic_result result;
  const auto invalid = [&](std::string reason) {
    result.reason = std::move(reason);
    return std::move(result);
  };
  const auto exhausted = [&] {
    result.status = Status::search_exhausted;
    result.reason = "semantic boundary import budget";
    return std::move(result);
  };
  if (max_nodes == 0) {
    return invalid("invalid semantic node budget");
  }
  if (net.size() > max_nodes || net.outputs().size() > max_nodes || source.sources.size() > max_nodes || source.bits.size() > max_nodes
      || source.clocks.size() > max_nodes || source.control_signals.size() > max_nodes
      || !work.spend(source.sources.size() + source.bits.size() + source.clocks.size())) {
    return exhausted();
  }
  if (source.bits.size() != net.latches().size()) {
    return invalid("incomplete Lnet state correspondence");
  }
  std::vector<uint32_t> state_bits(net.latches().size(), synth::Lnet::kNone);
  std::vector<uint64_t> counts(source.sources.size());
  std::vector<uint64_t> nodes;
  std::vector<std::array<uint32_t, 3>> identities;
  std::map<std::string, uint32_t> names;
  nodes.reserve(source.sources.size());
  identities.reserve(source.bits.size());
  for (const auto& s : source.sources) {
    nodes.push_back(s.node);
  }
  std::sort(nodes.begin(), nodes.end());
  if (std::adjacent_find(nodes.begin(), nodes.end()) != nodes.end()) {
    return invalid("duplicate source state identity");
  }
  // Reserve PI names as well: a later mapper must not merge a register Q
  // with a primary input just because their source spellings coincide.
  for (const auto& pi : net.inputs()) {
    ++names[pi.name];
  }
  for (uint32_t i = 0; i < source.bits.size(); ++i) {
    const auto& bit = source.bits[i];
    if (bit.source >= source.sources.size() || bit.latch >= state_bits.size() || state_bits[bit.latch] != synth::Lnet::kNone) {
      return invalid("invalid or duplicate source bit correspondence");
    }
    const auto& s = source.sources[bit.source];
    const auto& latch = net.latch(bit.latch);
    if (bit.stage >= s.stages || bit.bit >= s.bits || bit.name.empty() || bit.q.node != latch.q || bit.q.inverted || bit.d.node != latch.d
        || bit.d.node >= net.size() || (latch.init != '0' && latch.init != '1' && latch.init != 'x')) {
      return invalid("source bit does not match RAW state boundary");
    }
    identities.push_back({bit.source, bit.stage, bit.bit});
    state_bits[bit.latch] = i;
    ++counts[bit.source];
    ++names[bit.name];
  }
  std::sort(identities.begin(), identities.end());
  if (std::adjacent_find(identities.begin(), identities.end()) != identities.end()) {
    return invalid("duplicate source bit/stage identity");
  }
  for (size_t i = 0; i < source.sources.size(); ++i) {
    const auto& s = source.sources[i];
    const auto expected = uint64_t{s.bits} * s.stages;
    if (counts[i] != s.translated_bits || (counts[i] != 0 && counts[i] != expected)) {
      return invalid("incomplete source state translation");
    }
  }
  auto logic = import_lnet(net, work, max_nodes);
  if (logic.status != Status::feasible) {
    result.status = logic.status;
    result.reason = std::move(logic.reason);
    return result;
  }
  Semantic_region region;
  for (uint32_t i = 0; i < state_bits.size(); ++i) {
    if (!work.spend()) {
      return exhausted();
    }
    const auto& bit = source.bits[state_bits[i]];
    const auto& s = source.sources[bit.source];
    auto& state = logic.state[i];
    state.name = bit.name;
    if (names.at(bit.name) > 1) {
      const auto base = std::format("{}__state{}_s{}_b{}", bit.name, s.node, bit.stage, bit.bit);
      state.name = base;
      uint32_t suffix = 0;
      while (names.contains(state.name)) {
        if (!work.spend()) {
          return exhausted();
        }
        state.name = std::format("{}_{}", base, ++suffix);
      }
      names.emplace(state.name, 1);
    }
    state.d = logic.original_nodes[bit.d.node];
    if (bit.d.inverted) {
      state.d = ~state.d;
    }
  }
  // Charge the owned snapshot before copying; refusal never publishes a
  // partially renamed/normalized network or a metadata-only success.
  if (!work.spend(source.sources.size() + source.bits.size() + source.clocks.size())) {
    return exhausted();
  }
  region.logic = std::move(logic);
  region.source = source;
  region.state_bits = std::move(state_bits);
  result.region = std::move(region);
  result.status = Status::feasible;
  return result;
}

}  // namespace livehd::xag
