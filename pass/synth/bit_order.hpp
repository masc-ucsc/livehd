// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// An order to build nodes in whose words wait for each other. The fields of one bus can depend on each other: its valid
// bit selects what its data bits carry. The words then form a cycle although no bit depends on itself. One region meets
// such words when it holds what several colors held before.
#include <span>
#include <vector>

#include "hhds/graph.hpp"

namespace livehd::synth {

struct Build_step {
  hhds::Node_class node;
  int bit = -1;  // only this bit of the result; -1: the whole word
};

struct Bit_order {
  std::vector<Build_step> steps;         // what a step reads comes before it
  std::vector<hhds::Node_class> cyclic;  // nodes with a bit that waits for itself, or for such a bit; no step builds them completely
};

// `nodes` are what an order of whole words cannot reach. All other nodes are there from the start.
[[nodiscard]] Bit_order order_by_bits(std::span<const hhds::Node_class> nodes);

}  // namespace livehd::synth
