// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "residual.hpp"

// What the optimizers of a graph share: the logic its outputs reach, exact references, and a copy without dead gates.
namespace livehd::xag {

// Area proxies. Complemented edges are free.
struct Gate_price {
  uint32_t and_gate = 1, xor_gate = 3;
  uint64_t operator()(Xag::Kind kind) const { return kind == Xag::Kind::and_gate ? and_gate : kind == Xag::Kind::xor_gate ? xor_gate : 0; }
};

struct Live_logic {
  std::vector<uint64_t> references;  // by node: the live gates and the outputs that read it
  std::vector<Id> order;             // the live gates, each after its inputs
  uint64_t cost = 0;
};
std::optional<Live_logic> live_logic(const Xag& graph, std::span<const Xsignal> outputs, Gate_price price, Budget& work);

// The live gates and every source, in a new graph.
std::optional<Residual_network> compact(const Xag& graph, std::span<const Xsignal> outputs, Gate_price price, Budget& work);

// References include active graph edges and temporary anchors for consumers
// not rebuilt yet. Those anchors protect outside readers during a sweep.
// Transactions update only touched nodes and roll back without more admission.
class Ledger {
public:
  // `visits` counts the references that change.
  Ledger(const Xag& graph, Gate_price price, uint64_t& visits) : g(graph), p(price), touched(visits) {}
  void begin() {
    undo.clear();
    saved_cost = cost;
  }
  // False: the work ended, or a reference that is not there would go. The caller rolls back.
  bool change(Id root, int64_t amount, Budget& work);
  void rollback();
  uint64_t count(Id id) const { return id < refs.size() ? refs[id] : 0; }
  uint64_t cost = 0;

private:
  const Xag& g;
  const Gate_price p;
  uint64_t& touched;
  std::vector<uint64_t> refs;
  std::vector<std::pair<Id, uint64_t>> undo;
  std::vector<std::pair<Id, int64_t>> todo;
  uint64_t saved_cost = 0;
};

}  // namespace livehd::xag
