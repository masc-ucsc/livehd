// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "node_util.hpp"

namespace livehd::synth {

// Replacing a body also replaces these annotations. Logical equivalence alone
// cannot tell whether an instance or net may be optimized or routed.
inline unsigned node_annotations(const hhds::Node_class& node) { return node.attr(attrs::user_cell).has() | (node.attr(attrs::preroute_exclude).has() << 1); }

inline unsigned driver_annotations(const hhds::Pin_class& pin) {
  // The low byte holds the combined signal roles.
  return graph_util::signal_roles_of(pin) | (graph_util::preroute_net_excluded(pin) << 8) | (graph_util::is_published_clock_driver(pin) << 9);
}

inline bool has_driver_annotations(hhds::Graph& graph) {
  return graph.has_attr(attrs::preroute_net_exclude) || graph.has_attr(attrs::signal_roles) || graph.has_attr(attrs::pcrs_clock_driver);
}

}  // namespace livehd::synth
