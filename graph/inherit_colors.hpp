// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>

#include "absl/container/flat_hash_set.h"
#include "hhds/graph.hpp"

namespace livehd::graph_util {

// In a colored graph (synthesis regions), give every node created since
// `existed` (node debug ids; nullptr = every node) the color of a colored
// neighbor -- drivers first, then readers, to a fixpoint -- so a rewrite of a
// colored body (a fold, an expanded loop's cleanup) gains no stray color-0
// region. A node pass.color left uncolored on purpose (a clock-gate barrier the
// mapper keeps native) is in `existed` and keeps no color. Graph IO and
// constants are never colored. A graph with no colored node is left alone.
void inherit_colors(hhds::Graph& g, const absl::flat_hash_set<uint64_t>* existed);

}  // namespace livehd::graph_util
