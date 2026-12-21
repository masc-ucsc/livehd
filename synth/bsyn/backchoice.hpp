// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "xag_balance.hpp"

namespace livehd::bsyn {

// Two implementations of the same roots as one graph with mapping choices.
//
// `other` is rebuilt on `base` one node at a time. An operand known equal to
// a base node is that node, so the structural hash shares all the two have in
// common and only the logic that differs is added. A new node is compared
// with the base nodes that have its random simulation patterns. Two proofs
// are tried, both local and never wrong: equal tables over a small cut where
// the new structure starts (the cut moves down while its leaves depend on
// each other), and equal operand sets of two AND trees, which differ in
// association only. An equality neither one shows is missed, and the node
// stays logic of its own. A proven node is another implementation of the
// base node: all the readers read one node, which names the other as a
// choice. An XOR written with ANDs is no choice next to its XOR node.
struct Choice_graph {
  usyn::Xag graph;
  std::vector<usyn::Xsignal> roots;  // the roots of both, in their order
  // A representative and an equal signal whose node precedes it. Readers of the function read the representative.
  std::vector<std::pair<usyn::Xsignal, usyn::Xsignal>> choices;
  size_t candidates = 0;  // new nodes with the patterns, or the AND operands, of a base node
  size_t merged = 0;      // the ones proven equal to it
  size_t cycles = 0;      // implementations dropped because they read their own function
};

// `base` and `other` have the same sources in the same order and equal roots. Nothing when the work runs out.
std::optional<Choice_graph> choice_graph(const usyn::Xag& base, std::span<const usyn::Xsignal> base_roots, const usyn::Xag& other,
                                         std::span<const usyn::Xsignal> other_roots, usyn::Budget& work);

}  // namespace livehd::bsyn
