// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "hhds/graph.hpp"

namespace lhd {

// The clock and reset nets of a design, by structure (what drives a clock or
// reset pin) and by reset name, followed through wiring, one-bit inversions and
// instance ports. The synthesis lint and `lhd tool memory` tell the reset
// writes of an array from its accesses with it.
struct Control_nets {
  using Callers = absl::flat_hash_map<const hhds::Graph*, std::vector<hhds::Node_class>>;
  // Pin equality is local to its graph (it compares only the pin id), so key by graph too: otherwise the
  // same port of two modules (every module's input `reset` at one port id) is one entry.
  using Pin_key = std::pair<const hhds::Graph*, hhds::Pin_class>;

  explicit Control_nets(std::span<const hhds::Graph* const> roots);

  [[nodiscard]] bool contains(const hhds::Pin_class& pin) const { return nets.contains(Pin_key{pin.get_graph(), pin}); }
  [[nodiscard]] bool is_reset(const hhds::Pin_class& pin) const;
  // Whether the net is true while a reset is active: `rst`, but not `!rst`.
  [[nodiscard]] bool is_active_reset(const hhds::Pin_class& pin) const;

  std::vector<const hhds::Graph*> definitions;  // the roots and everything below them
  Callers callers;                              // the instances of each definition

  static constexpr uint8_t reset_high = 1, reset_low = 2;  // the levels at which the net resets; neither for a clock
  absl::flat_hash_map<Pin_key, uint8_t> nets;
};
}  // namespace lhd
