// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "node_util.hpp"

namespace livehd::synth {

// Replacing a body also replaces these annotations. Logical equivalence alone
// cannot tell whether an instance or net may be optimized or routed.
inline bool has_node_annotations(hhds::Graph& graph) {
  return graph.has_attr(attrs::user_cell) || graph.has_attr(attrs::preroute_exclude) || graph.has_attr(attrs::packed_lsb);
}

inline uint64_t node_annotations(const hhds::Node_class& node) {
  // A different declared range needs fresh mapped cell names even if the logic is identical.
  const auto lsb = static_cast<uint32_t>(node.attr(attrs::packed_lsb).get_or(0));
  return node.attr(attrs::user_cell).has() | (node.attr(attrs::preroute_exclude).has() << 1) | (uint64_t{lsb} << 2);
}

inline unsigned driver_annotations(const hhds::Pin_class& pin) {
  // The low byte holds the combined signal roles.
  return graph_util::signal_roles_of(pin) | (graph_util::preroute_net_excluded(pin) << 8) | (graph_util::is_published_clock_driver(pin) << 9);
}

inline bool has_driver_annotations(hhds::Graph& graph) {
  return graph.has_attr(attrs::preroute_net_exclude) || graph.has_attr(attrs::signal_roles) || graph.has_attr(attrs::pcrs_clock_driver);
}

}  // namespace livehd::synth
