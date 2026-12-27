// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "clock_gates.hpp"
#include "diag.hpp"
#include "dlop.hpp"
#include "lnet.hpp"

namespace livehd::synth {

struct Region_blast;

enum class State_scope { logic, memory, opaque };
enum class State_role { register_candidate, transparent_latch, icg, memory, opaque, hierarchy };

// Owned snapshot: hooks may read this while the graph lock is released.
// Local node/port numbers identify controls within source_graph; they are not
// graph handles to dereference or a claim of identity across recompilation.
struct Source_signal {
  uint64_t node = 0;
  uint32_t port = 0;
  bool present = false;
  bool constant = false;
  uint32_t bits = 0;  // effective source width; absent signals have zero
  Dlop value;
};

struct Source_state {
  uint64_t node = 0;
  std::string name;
  diag::Span span;
  State_role role = State_role::opaque;
  uint32_t bits = 0, stages = 0;
  int32_t packed_lsb = 0;  // external numbering only, State_bit::bit is a zero-based ordinal
  // bits is the blaster's effective width (one for an unannotated pin).
  // Preserve whether source width metadata was actually present.
  bool width_known = false;
  Source_signal q, data, clock, clock_root, enable, reset, initial;
  bool neg_clock = false;
  bool clock_edge_known = true;
  bool neg_reset = false;
  bool async_reset = false;
  // An `initial` with a reset is the reset value, never power-on state.
  bool power_on = false;
  int32_t icg = -1;  // structural clock gate index, independent of a library pick
  uint64_t translated_bits = 0;
};

struct Semantic_lid {
  Lid node = Lnet::kNone;
  bool inverted = false;
};

struct State_bit {
  uint32_t source = 0, stage = 0, bit = 0, latch = 0;
  std::string name;  // source stage/bit spelling; not an ABC-generated CI name
  Semantic_lid q, d;
};

struct Source_clock_gate {
  Source_signal output, clock, enable;
  uint64_t latch_node = 0;
  int32_t parent = -1;
  std::string name;
  diag::Span span;
};

// Signal roles and routing exclusions refer to preserved output positions,
// never unstable Lnet IDs. Routing-only entries have roles == 0.
struct Control_signal {
  uint32_t output = 0;
  uint8_t roles = 0;
  bool preroute_excluded = false;
  bool preroute_root = false;
  bool preroute_cut = false;
};

// Mark mapped nets between protected logical outputs and their input cuts.
// Returns false on admission refusal; callers discard the partial graph.
bool mark_preroute_cones(std::span<const hhds::Pin_class> roots, std::span<const hhds::Pin_class> cuts, const std::function<bool()>& admit = {});

struct Source_state_table {
  std::string source_graph;
  State_scope scope = State_scope::logic;
  std::vector<Source_state> sources;
  std::vector<Source_clock_gate> clocks;
  // Crossed bits only. Uncrossed native state is still in sources, so mapping choices cannot hide it.
  std::vector<State_bit> bits;
  std::vector<Control_signal> control_signals;
};

// An expanded memory module's structural memory_module attribute overrides the
// default logic scope. Names never imply memory or opaque-state exclusions.
Source_signal source_signal(hhds::Pin_class pin);
Source_state_table inspect_source_state(hhds::Graph& graph);
Source_state_table inspect_source_state(const partition::Region_body& region, const Clock_gates& clocks, State_scope scope = State_scope::logic);
// Connect the RAW Lnet to source rows after blasting. d explicitly undoes the
// backend's QN-only encoding; semantic Q and next-state D remain authoritative.
// Refuse malformed/duplicate correspondence instead of guessing by a name.
bool bind_source_state(Source_state_table& table, const Region_blast& blast);
// The routing roles name real outputs and known role bits.
bool validate_state_controls(const Source_state_table& table, const Lnet& net);

}  // namespace livehd::synth
