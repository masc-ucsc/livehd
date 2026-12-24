// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "live_logic.hpp"

namespace livehd::xag {

std::optional<Live_logic> live_logic(const Xag& g, std::span<const Xsignal> outputs, Gate_price price, Budget& work) {
  if (!work.spend(g.size() + outputs.size())) {
    return std::nullopt;
  }
  Live_logic s;
  s.references.resize(g.size());
  std::vector<uint8_t> seen(g.size(), 0);
  for (const auto& output : outputs) {
    if (output.id >= g.size()) {
      return std::nullopt;
    }
    ++s.references[output.id];
  }
  for (const auto& output : outputs) {
    std::vector<Id> stack{output.id};
    while (!stack.empty()) {
      if (!work.spend()) {
        return std::nullopt;
      }
      const auto id = stack.back();
      const auto& n = g.node(id);
      if (seen[id] == 2 || n.kind == Xag::Kind::source || n.kind == Xag::Kind::constant) {
        stack.pop_back();
        continue;
      }
      if (seen[id] == 0) {
        seen[id] = 1;
        for (auto in : n.inputs) {
          ++s.references[in.id];
          if (seen[in.id] == 0) {
            stack.push_back(in.id);
          }
        }
      } else {
        seen[id] = 2;
        s.order.push_back(id);
        s.cost += price(n.kind);
        stack.pop_back();
      }
    }
  }
  return s;
}

bool Ledger::change(Id root, int64_t amount, Budget& work) {
  if (root >= g.size()) {
    return false;
  }
  refs.resize(g.size(), 0);
  todo.assign(1, {root, amount});
  while (!todo.empty()) {
    if (!work.spend()) {
      return false;
    }
    const auto [id, delta] = todo.back();
    todo.pop_back();
    ++touched;
    const auto before = refs[id];
    if (delta < 0 && static_cast<uint64_t>(-delta) > before) {
      return false;
    }
    undo.emplace_back(id, before);
    refs[id] = delta < 0 ? before - static_cast<uint64_t>(-delta) : before + static_cast<uint64_t>(delta);
    if ((before == 0) == (refs[id] == 0)) {
      continue;
    }
    const auto& n = g.node(id);
    if (n.kind == Xag::Kind::source || n.kind == Xag::Kind::constant) {
      continue;
    }
    const auto node_cost = p(n.kind);
    const int64_t step = refs[id] == 0 ? -1 : 1;
    cost = step < 0 ? cost - node_cost : cost + node_cost;
    for (auto in : n.inputs) {
      todo.emplace_back(in.id, step);
    }
  }
  return true;
}

void Ledger::rollback() {
  for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
    refs[it->first] = it->second;
  }
  cost = saved_cost;
  undo.clear();
}

std::optional<Residual_network> compact(const Xag& g, std::span<const Xsignal> outputs, Gate_price price, Budget& work) {
  auto live = live_logic(g, outputs, price, work);
  if (!live || !work.spend(g.size())) {
    return std::nullopt;
  }
  Residual_network out;
  std::vector<Xsignal> map(g.size());
  for (Id id = 1; id < g.size(); ++id) {
    const auto& n = g.node(id);
    if (n.kind == Xag::Kind::source) {
      map[id] = out.graph.input(g.input_names()[n.source_index], n.level);
    }
  }
  const auto translated = [&](Xsignal s) { return s.inverted ? ~map[s.id] : map[s.id]; };
  for (auto id : live->order) {
    if (!work.spend()) {
      return std::nullopt;
    }
    const auto& n = g.node(id);
    const auto a = translated(n.inputs[0]), b = translated(n.inputs[1]);
    const auto size_before = out.graph.size();
    map[id] = n.kind == Xag::Kind::and_gate ? out.graph.land(a, b) : out.graph.lxor(a, b);
    if (out.graph.size() != size_before) {
      out.estimated_cost += price(n.kind);
    }
  }
  for (const auto& output : outputs) {
    out.outputs.push_back(translated(output));
  }
  return out;
}

}  // namespace livehd::xag
