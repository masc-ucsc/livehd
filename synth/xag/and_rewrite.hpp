// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "residual.hpp"

namespace livehd::xag {

struct Rewrite_options {
  uint32_t cuts = 8;          // four-input cuts kept per node
  uint32_t cone_inputs = 10;  // inputs of a cone that is factored again, 3..12
  uint32_t cone_nodes = 256;  // gates of that cone
  uint32_t cone_cubes = 200;  // products of its sum of products
  bool keep_depth = false;    // no output ends deeper than in the input, whose XORs count as two levels
  uint32_t gain_share = 100;  // another round follows when the last one removed more than 1 / gain_share of the gates
  uint32_t max_nodes = 2000000;
  uint64_t node_work = 100000;       // search of one node
  uint64_t sweep_work = 4000000000;  // search of one pass over the graph
};

// Fewer ANDs with the same functions. XOR gates of the input become the three ANDs that build them, and the result can be
// deeper. Each pass rebuilds the graph and tries at every node
//  - cuts: any function of four inputs from a complete table, sharing the gates that are there already, or
//  - cones: the factored sum of products of a larger cone, in both phases,
// and keeps what an exact count of the live gates finds smaller. After the first pass of each, they also take another
// structure of the same size, because it opens savings to the next pass, and repeat while that pays. The result only
// depends on the input and the options: when the search work ends, the rest of the graph is copied.
// Status::search_exhausted without a network: the input could not be read, or the process refused more work.
Residual_result rewrite_ands(const Xag& graph, std::span<const Xsignal> outputs, const Rewrite_options& options, Budget& work);

}  // namespace livehd::xag
