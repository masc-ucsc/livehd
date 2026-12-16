// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "hhds/graph.hpp"

namespace livehd::graph_util {

// Replace a register with scalar flops and reconnect Q through a concat.
// Only a demand analysis may omit bits. An empty predicate retains every lane.
bool split_register_lanes(hhds::Graph& graph, const hhds::Node_class& node, int64_t hi, const std::function<bool(int64_t)>& keep,
                          std::vector<hhds::Pin_class>* pins);

// Split a plain word without dropping any bits. Q readers see the original
// width and sign. Returns the new one-bit Q pins, low bit first, or an
// empty vector without changing the graph if the split is unsupported.
std::vector<hhds::Pin_class> split_register_bits(hhds::Graph& graph, const hhds::Node_class& node);

}  // namespace livehd::graph_util
