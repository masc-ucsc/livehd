// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <vector>

#include "xag.hpp"

namespace livehd::bsyn {

// Two rewrites for logic that repeats itself across the bits of a word. Both rebuild the graph and its roots and keep
// every function. They trade depth for sharing, so the result is one more structure to map and not a replacement.

// A signal read many times inside one fanout-free cone selects between two simpler functions: f = s ? f1 : f0. The split
// is kept when both sides cost at most the added mux more than the cone, because the cones of a word share their sides. An arbiter that gates each request with
// the same mask bit becomes one mux behind two plain sums. Returns the cones split.
size_t split_repeated(usyn::Xag& graph, std::vector<usyn::Xsignal>& roots, usyn::Budget& work);

// Wide AND (OR) and XOR trees often read overlapping sets of signals, and each tree alone hides it in its own order.
// The pair of operands that most trees have in common becomes one gate, until no pair is read twice. Sums over growing
// ranges end as one chain read at every stage, which the balance then builds as a prefix network. Returns the gates shared.
size_t share_operands(usyn::Xag& graph, std::vector<usyn::Xsignal>& roots, usyn::Budget& work);

// Both rewrites, or the second one alone when that leaves fewer gates. Returns the gates saved: zero keeps the graph.
size_t factor_word(usyn::Xag& graph, std::vector<usyn::Xsignal>& roots, usyn::Budget& work);

}  // namespace livehd::bsyn
