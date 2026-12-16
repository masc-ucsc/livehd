// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "clock_gate.hpp"
#include "source_state.hpp"

namespace livehd::synth {

// Index into the immutable pre-inference state table. The original full
// enable includes any reset qualifiers stripped during factoring.
struct Factored_enable {
  uint32_t source = 0;
  std::vector<uint32_t> aliases;  // equivalent source rows sharing this physical word
  std::vector<Source_signal> common, residual;
  Source_signal selected_clock, selected_enable;
  bool restored = false;
};

struct Clock_bit {
  uint32_t control, stage, bit;
  uint64_t selected_node;  // trial flop Q, port 0
  uint32_t selected_bit;
};

// Definition-local identity before private flattening. The scope disambiguates
// two instances of the same state. Node numbers belong to this capture only.
struct Clock_occurrence {
  std::string definition, scope;
  uint64_t node;
  bool anonymous = false;
};

class Clock_source;
struct Clock_trial {
  std::shared_ptr<const Clock_source> origin;
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> root;
  std::vector<Factored_enable> controls;
  std::vector<Clock_bit> bits;
};

// One root occurrence. Rebuild from this owned closure for each alternative,
// even after the client has mapped or discarded an earlier trial. No pin
// from the mutable trial is used to resolve a later request.
class Clock_source : public std::enable_shared_from_this<Clock_source> {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> root;
  Source_state_table table;
  std::vector<Clock_occurrence> occurrences;
  Clock_source() = default;

public:
  using Restore = std::function<bool(const Source_state&, const Factored_enable&, uint32_t bit)>;
  static std::shared_ptr<const Clock_source> capture(const hhds::Graph& graph);
  static std::shared_ptr<const Clock_source> capture_hierarchy(hhds::Graph& graph);
  // Keep the same binding in a reference trial without changing hierarchy
  // or inferring gates. Only copy a design with anonymous registers.
  [[nodiscard]] static std::optional<size_t> name_anonymous(hhds::GraphLibrary& library, std::span<std::shared_ptr<hhds::Graph>> definitions);
  // A private occurrence copy can remove P from a complete group without
  // changing the other calls of a shared definition.
  [[nodiscard]] static std::shared_ptr<hhds::Graph> bypass_occurrence(hhds::GraphLibrary& library, hhds::Graph& graph,
                                                                      std::span<const std::string_view> registers);
  // Resolve independent scalar gates on the private copy of a bit-split
  // implementation. Only the named lanes drop P. Remaining siblings with
  // identical clocks and controls may share a physical gate.
  [[nodiscard]] static std::shared_ptr<hhds::Graph> bypass_bits(hhds::GraphLibrary& library, hhds::Graph& graph, std::span<const std::string_view> bits,
                                                                bool hierarchical);
  [[nodiscard]] const Source_state_table& states() const { return table; }
  [[nodiscard]] const Clock_occurrence& occurrence(uint32_t source) const { return occurrences.at(source); }
  // Select bits after factoring. A mixed word splits only when the entire
  // transition can be preserved. The callback sees
  // original source data, clock, reset and enable, plus the proposed split.
  // When merging is enabled it decides once per surviving bit, for all aliases.
  [[nodiscard]] std::unique_ptr<Clock_trial> build(uint32_t min_bits, const Restore& restore = {}, const clock_gate::Admit& admit = {},
                                                   std::string_view data_input = {}, bool merge_registers = false) const;
};

}  // namespace livehd::synth
