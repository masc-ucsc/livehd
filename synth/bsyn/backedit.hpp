// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "backrequest.hpp"
#include "backtiming.hpp"

namespace livehd::bsyn {
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
struct Instance {
  std::string name;
  uint32_t gate;
  bool operator==(const Instance&) const = default;
};
struct Reader {
  std::string instance, pin;
  bool operator==(const Reader&) const = default;
};
// Both seed fingerprints are read dependencies. The consumer and parent
// wiring are modified. A shared producer with accessible inputs is read only.
struct Crossing {
  std::string parent, source, structure, route, input;
  std::vector<std::string> wrappers;
  bool writes_source = false;
  unsigned ports = 0;
  bool operator==(const Crossing&) const = default;
};
// An edit uses definition names to locate the live cone in a private copy.
// The last gate is the root. Earlier gates may have external readers.
struct Edit {
  std::string module, structure;
  unsigned transaction = 0;
  std::vector<std::string> support;
  std::vector<Instance> cone;
  Request request{};
  Plan plan;
  std::vector<Reader> move;
  std::optional<tmap::Paired_cell> pair;
  Pair_binding binding{};
  uint32_t inverter = ~0u;  // the gate behind each flipped lane of the pair and in front of each negated input
  uint64_t companion = 0;
  float priority = 0;
  bool upstream = false;
  std::optional<Crossing> cross;
  // One transaction can install the same plan on tied roots. Member `group` (the first is 0) reuses a cell an
  // earlier member built with the same master on the same nets, while that cell has fewer than `share` readers.
  // Every member builds its own root.
  unsigned group = 0, share = 0;
  bool reordered = false;  // the last edit of a batch after which the search put the buffer trees in another order
  uint32_t origin = ~0u;  // scheduler bookkeeping: the window the proposal came from. Not stored.
};

// Cells of one window: nine gates and an inverter for each of them.
inline constexpr size_t kMaxCone = 18;
struct Cut {
  std::vector<Pin> leaves, outputs;
  std::vector<uint8_t> exported;  // [output] a port or an instance with a body reads it as well, though maybe nothing behind that
  std::vector<std::vector<unsigned>> inputs;
  std::vector<uint64_t> values, high;
};
// Compute exact truth over the union of the two supports, independently
// of the mapper, on the actual pin order of the live cells.
std::optional<Cut> read_cut(const std::vector<Node>& nodes, const std::vector<Instance>& cone, const tmap::Match_library& cells, Pin input = {});
std::vector<std::string> support_keys(const Cut& cut, const Edit& edit, const Backseed& seed, const tmap::Match_library& cells, Pin skip = {});
// The revision of the edit that built a cell of this name; none for a cell no edit built.
std::optional<unsigned> built_by(std::string_view name);

// With a seed, the live support must be the recorded one. Give `found` to record it instead: a member of a batch can read
// a cell that an earlier member built, which its proposal did not see.
bool install(hhds::GraphLibrary& library, const Edit& edit, const tmap::Match_library& cells, unsigned revision, const Backseed* seed = nullptr,
             const Backseed* source = nullptr, std::vector<std::string>* found = nullptr);
}  // namespace livehd::bsyn
