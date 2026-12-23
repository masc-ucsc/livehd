// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "source_state.hpp"
#include "xag_lnet.hpp"

namespace livehd::xag {

struct Semantic_region {
  Xag_region logic;
  // Owned provenance. Its Lid values refer to the imported source Lnet, never to a rewritten XAG. Use
  // logic.state for current Q/D signals and state_bits to recover the source correspondence.
  synth::Source_state_table source;
  // Indexed by logic.state: index into source.bits, independent of row order.
  std::vector<uint32_t> state_bits;
};

struct Semantic_result {
  Status status = Status::invalid;
  std::optional<Semantic_region> region;
  std::string reason;
};

// The combinational logic of a blasted region with every register bit as a named boundary. Next states are
// semantic: a complement that a cell encoding placed at D is undone. Nothing partial is returned on refusal.
Semantic_result import_region(const synth::Lnet& net, const synth::Source_state_table& source, Budget& work, uint32_t max_nodes = 2000000);

}  // namespace livehd::xag
