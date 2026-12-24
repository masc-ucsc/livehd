// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "xag.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>


namespace livehd::xag {

Xag::Xag() : nodes(1), slots(64) {}

void Xag::check(Xsignal s) const {
  if (s.id >= nodes.size()) {
    throw std::invalid_argument("XAG signal is not in this graph");
  }
}

Xsignal Xag::input(std::string name, uint32_t level) {
  if (nodes.size() >= std::numeric_limits<Id>::max()) {
    throw std::length_error("XAG node limit");
  }
  const auto id = static_cast<Id>(nodes.size());
  Node n;
  n.kind = Kind::source;
  n.level = level;
  n.source_index = static_cast<uint32_t>(names.size());
  nodes.push_back(n);
  names.push_back(std::move(name));
  return {id};
}

void Xag::arrive(std::span<const uint32_t> source_levels) {
  if (source_levels.size() != names.size()) {
    throw std::invalid_argument("XAG source levels do not match the sources");
  }
  for (auto& n : nodes) {  // in topological order
    if (n.kind == Kind::source) {
      n.level = source_levels[n.source_index];
    } else if (n.kind != Kind::constant) {
      n.level = 1 + std::max(nodes[n.inputs[0].id].level, nodes[n.inputs[1].id].level);
    }
  }
}

size_t Xag::slot(Kind kind, Xsignal a, Xsignal b) const {
  const auto literal = [](Xsignal x) { return (uint64_t{x.id} << 1U) | uint64_t{x.inverted}; };
  const auto second = literal(b) + (kind == Kind::xor_gate ? uint64_t{1} << 34U : 0);
  const auto mixed = (literal(a) * 0x9E3779B97F4A7C15ULL) ^ (second * 0xC2B2AE3D27D4EB4FULL);
  const auto mask = slots.size() - 1;
  for (auto at = static_cast<size_t>(mixed ^ (mixed >> 32U)) & mask;; at = (at + 1) & mask) {
    const auto id = slots[at];
    if (id == 0 || (nodes[id].kind == kind && nodes[id].inputs[0] == a && nodes[id].inputs[1] == b)) {
      return at;
    }
  }
}

Xsignal Xag::intern(Kind kind, Xsignal a, Xsignal b) {
  if (b < a) {
    std::swap(a, b);
  }
  if (const auto id = slots[slot(kind, a, b)]; id != 0) {
    return {id};
  }
  if (nodes.size() >= std::numeric_limits<Id>::max()) {
    throw std::length_error("XAG node limit");
  }
  const auto id = static_cast<Id>(nodes.size());
  Node n;
  n.kind = kind;
  n.inputs = {a, b};
  n.level = 1 + std::max(nodes[a.id].level, nodes[b.id].level);
  nodes.push_back(n);
  ++nodes[a.id].fanouts;
  ++nodes[b.id].fanouts;
  if (2 * ++gates > slots.size()) {
    slots.assign(2 * slots.size(), 0);
    for (Id i = 1; i < nodes.size(); ++i) {
      if (nodes[i].kind == Kind::and_gate || nodes[i].kind == Kind::xor_gate) {
        slots[slot(nodes[i].kind, nodes[i].inputs[0], nodes[i].inputs[1])] = i;
      }
    }
  } else {
    slots[slot(kind, a, b)] = id;
  }
  return {id};
}

std::optional<Xsignal> Xag::fold_and(Xsignal a, Xsignal b) const {
  check(a);
  check(b);
  if (a.id == 0) {
    return a.inverted ? b : a;
  }
  if (b.id == 0) {
    return b.inverted ? a : b;
  }
  if (a.id == b.id) {
    return a.inverted == b.inverted ? a : constant(false);
  }
  return std::nullopt;
}

Xsignal Xag::land(Xsignal a, Xsignal b) {
  const auto folded = fold_and(a, b);
  return folded ? *folded : intern(Kind::and_gate, a, b);
}

std::optional<Xsignal> Xag::find_and(Xsignal a, Xsignal b) const {
  if (const auto folded = fold_and(a, b)) {
    return folded;
  }
  if (b < a) {
    std::swap(a, b);
  }
  const auto id = slots[slot(Kind::and_gate, a, b)];
  return id != 0 ? std::optional<Xsignal>({id}) : std::nullopt;
}

Xsignal Xag::lxor(Xsignal a, Xsignal b) {
  check(a);
  check(b);
  const bool inverted = a.inverted != b.inverted;
  a.inverted = b.inverted = false;
  if (a.id == b.id) {
    return constant(inverted);
  }
  if (a.id == 0 || b.id == 0) {
    return {a.id ? a.id : b.id, inverted};
  }
  auto s = intern(Kind::xor_gate, a, b);
  s.inverted = inverted;
  return s;
}

Xsignal Xag::mux(Xsignal s, Xsignal t, Xsignal f) {
  check(s);
  check(t);
  check(f);
  if (s.id == 0) {
    return s.inverted ? t : f;
  }
  if (t == f) {
    return t;
  }
  if (t == ~f) {
    return lxor(s, f);
  }
  if (t.id == 0) {
    return t.inverted ? lor(s, f) : land(~s, f);
  }
  if (f.id == 0) {
    return f.inverted ? lor(~s, t) : land(s, t);
  }
  // XOR form retains the datapath's XOR structure and the equality shortcut.
  return lxor(f, land(s, lxor(t, f)));
}

std::optional<And_form> expand_xors(const Xag& graph, std::span<const Xsignal> outputs, uint32_t max_nodes, Budget& work) {
  if (graph.size() > max_nodes || !work.spend(graph.size() + outputs.size())) {
    return std::nullopt;
  }
  And_form out;
  std::vector<Xsignal> signals(graph.size());
  const auto value = [&](Xsignal x) { return x.inverted ? ~signals[x.id] : signals[x.id]; };
  for (Id i = 1; i < graph.size(); ++i) {
    const auto& n = graph.node(i);
    if (n.kind == Xag::Kind::source) {
      signals[i] = out.graph.input(graph.input_names()[n.source_index], n.level);
    } else {
      const auto a = value(n.inputs[0]), b = value(n.inputs[1]);
      if (n.kind == Xag::Kind::xor_gate) {
        const auto left = out.graph.land(a, ~b);
        const auto right = out.graph.land(~a, b);
        signals[i] = out.graph.lor(left, right);
      } else {
        signals[i] = out.graph.land(a, b);
      }
    }
    if (out.graph.size() > max_nodes) {
      return std::nullopt;
    }
  }
  for (const auto& o : outputs) {
    if (o.id >= signals.size()) {
      return std::nullopt;
    }
    out.outputs.push_back(value(o));
  }
  return out;
}

namespace {
bool valid_limits(const Window_limits& limits) { return limits.inputs > 0 && limits.inputs <= max_logical_inputs && limits.nodes > 0; }

Xag_window collect(const Xag& g, Xsignal root, std::span<const Id> leaves, const Window_limits& limits, Budget& work, bool whole) {
  Xag_window out;
  out.root = root;
  if (!valid_limits(limits) || root.id >= g.size() || leaves.size() > limits.inputs) {
    out.reason = "invalid window request";
    return out;
  }
  std::unordered_set<Id> boundary;
  for (auto id : leaves) {
    if (id == 0 || id >= g.size() || !boundary.insert(id).second) {
      out.reason = "invalid or duplicate window leaf";
      return out;
    }
  }
  out.leaves.assign(leaves.begin(), leaves.end());
  std::unordered_set<Id> visited;
  std::vector<Id> todo{root.id};
  out.status = Status::search_exhausted;
  while (!todo.empty()) {
    if (!work.spend()) {
      out.reason = "window work budget";
      return out;
    }
    const auto id = todo.back();
    todo.pop_back();
    if (id == 0 || visited.contains(id)) {
      continue;
    }
    if (visited.size() >= limits.nodes) {
      out.reason = "window node budget";
      return out;
    }
    visited.insert(id);
    if (boundary.contains(id)) {
      continue;
    }
    const auto& n = g.node(id);
    if (n.kind == Xag::Kind::source) {
      if (!whole) {
        out.status = Status::invalid;
        out.reason = "cut does not cover a source path";
        return out;
      }
      if (out.leaves.size() >= limits.inputs) {
        out.reason = "whole-cone analysis support budget";
        return out;
      }
      out.leaves.push_back(id);
    } else {
      out.interior.push_back(id);
      todo.push_back(n.inputs[0].id);
      todo.push_back(n.inputs[1].id);
    }
  }
  if (std::any_of(leaves.begin(), leaves.end(), [&](auto id) { return !visited.contains(id); })) {
    out.status = Status::invalid;
    out.reason = "unreachable cut leaf";
    return out;
  }
  if (whole) {
    std::sort(out.leaves.begin(), out.leaves.end());
  }
  std::sort(out.interior.begin(), out.interior.end());
  out.whole_cone = whole || std::all_of(out.leaves.begin(), out.leaves.end(), [&](auto id) { return g.node(id).kind == Xag::Kind::source; });
  out.status = Status::feasible;
  return out;
}
}  // namespace

Xag_window collect_window(const Xag& g, Xsignal root, std::span<const Id> leaves, const Window_limits& limits, Budget& work) {
  return collect(g, root, leaves, limits, work, false);
}

Xag_window whole_cone(const Xag& g, Xsignal root, const Window_limits& limits, Budget& work) { return collect(g, root, {}, limits, work, true); }

Xag_window collect_subwindow(const Xag& g, Xsignal root, std::span<const Id> basis, const Window_limits& limits, Budget& work) {
  Xag_window out;
  out.root = root;
  if (!valid_limits(limits) || basis.size() > limits.inputs || root.id >= g.size()) {
    out.reason = "invalid divisor basis";
    return out;
  }
  std::unordered_set<Id> stops;
  for (auto id : basis) {
    if (!id || id >= g.size() || !stops.insert(id).second) {
      out.reason = "invalid or duplicate divisor basis signal";
      return out;
    }
  }
  std::unordered_set<Id> visited;
  std::vector<Id> todo{root.id}, leaves;
  while (!todo.empty()) {
    if (!work.spend()) {
      out.status = Status::search_exhausted;
      out.reason = "divisor traversal budget";
      return out;
    }
    const auto id = todo.back();
    todo.pop_back();
    if (!id || visited.contains(id)) {
      continue;
    }
    if (visited.size() >= limits.nodes) {
      out.status = Status::search_exhausted;
      out.reason = "divisor traversal node budget";
      return out;
    }
    visited.insert(id);
    if (stops.contains(id)) {
      leaves.push_back(id);
      continue;
    }
    const auto& node = g.node(id);
    if (node.kind == Xag::Kind::source) {
      out.reason = "divisor depends on a source outside its basis";
      return out;
    }
    todo.push_back(node.inputs[0].id);
    todo.push_back(node.inputs[1].id);
  }
  std::sort(leaves.begin(), leaves.end());
  return collect_window(g, root, leaves, limits, work);
}

Window_function lift_function(const Truth_table& table, std::span<const Id> inputs, std::span<const Id> basis, Budget& work) {
  Window_function out;
  if (!valid_truth_table(table) || inputs.size() != table.inputs || basis.size() > max_logical_inputs) {
    return out;
  }
  std::unordered_set<Id> unique;
  for (auto id : basis) {
    if (!id || !unique.insert(id).second) {
      return out;
    }
  }
  unique.clear();
  // Incrementing a basis assignment flips its low bits through the carry.
  // Project those flips onto the input ordering once for each carry position.
  std::array<uint32_t, max_logical_inputs> carry_mask{};
  for (uint32_t j = 0; j < inputs.size(); ++j) {
    const auto found = std::find(basis.begin(), basis.end(), inputs[j]);
    if (!unique.insert(inputs[j]).second || found == basis.end()) {
      return out;
    }
    carry_mask[found - basis.begin()] = 1U << j;
  }
  for (size_t j = 1; j < basis.size(); ++j) {
    carry_mask[j] |= carry_mask[j - 1];
  }
  out.status = Status::search_exhausted;
  out.table = Truth_table(static_cast<uint32_t>(basis.size()));
  uint32_t input = 0;
  for (uint32_t x = 0; x < (1U << basis.size()); ++x) {
    if (!work.spend(inputs.size() + 1)) {
      return out;
    }
    if (x != 0) {
      input ^= carry_mask[std::countr_zero(x)];
    }
    out.table.set(x, table.get(input));
  }
  out.status = Status::feasible;
  return out;
}

Window_function basis_function(const Xag& g, Xsignal root, std::span<const Id> basis, const Window_limits& limits, Budget& work) {
  const auto window = collect_subwindow(g, root, basis, limits, work);
  if (window.status != Status::feasible) {
    Window_function out;
    out.status = window.status;
    return out;
  }
  auto function = window_function(g, window, work);
  if (function.status != Status::feasible) {
    return function;
  }
  return lift_function(function.table, window.leaves, basis, work);
}

Xag_window grow_window(const Xag& g, Xsignal root, const Window_limits& limits, Budget& work) {
  Xag_window failure;
  failure.root = root;
  if (!valid_limits(limits) || root.id >= g.size()) {
    failure.reason = "invalid window request";
    return failure;
  }
  if (root.id == 0) {
    return collect_window(g, root, {}, limits, work);
  }
  std::vector<Id> leaves{root.id};
  std::unordered_set<Id> seen{root.id};
  while (true) {
    size_t best = leaves.size();
    uint32_t best_cost = 3;
    for (size_t i = 0; i < leaves.size(); ++i) {
      if (!work.spend()) {
        failure.status = Status::search_exhausted;
        failure.reason = "window growth work budget";
        return failure;
      }
      const auto& n = g.node(leaves[i]);
      if (n.kind == Xag::Kind::source) {
        continue;
      }
      uint32_t cost = 0;
      for (auto s : n.inputs) {
        cost += s.id != 0 && !seen.contains(s.id);
      }
      if (leaves.size() - 1 + cost > limits.inputs || seen.size() + cost > limits.nodes) {
        continue;
      }
      if (cost < best_cost || (cost == best_cost && leaves[i] > leaves[best])) {
        best = i;
        best_cost = cost;
      }
    }
    if (best == leaves.size()) {
      break;
    }
    const auto id = leaves[best];
    leaves.erase(leaves.begin() + static_cast<ptrdiff_t>(best));
    for (auto s : g.node(id).inputs) {
      if (s.id && seen.insert(s.id).second) {
        leaves.push_back(s.id);
      }
    }
  }
  std::sort(leaves.begin(), leaves.end());
  return collect_window(g, root, leaves, limits, work);
}

Window_function window_function(const Xag& g, const Xag_window& w, Budget& work) {
  Window_function out;
  if (w.status != Status::feasible || w.leaves.size() > max_logical_inputs || w.interior.size() + w.leaves.size() >= std::numeric_limits<uint32_t>::max()) {
    return out;
  }
  // Validate instead of indexing arbitrary serialized node/leaf vectors.
  const Window_limits limits{std::max(1U, static_cast<uint32_t>(w.leaves.size())), std::max(1U, static_cast<uint32_t>(w.interior.size() + w.leaves.size()))};
  const auto checked = collect_window(g, w.root, w.leaves, limits, work);
  if (checked.status != Status::feasible || checked.interior != w.interior) {
    out.status = checked.status == Status::search_exhausted ? checked.status : Status::invalid;
    return out;
  }
  out.table = Truth_table(static_cast<uint32_t>(w.leaves.size()));
  // Translate graph IDs once. Every word of a wide truth table executes the
  // same topologically ordered gates against these local slots.
  struct Step {
    Xsignal a, b;
    Xag::Kind kind;
  };
  std::unordered_map<Id, uint32_t> position;
  position.reserve(1 + w.leaves.size() + w.interior.size());
  position.emplace(0, 0);
  for (auto id : w.leaves) {
    position.emplace(id, static_cast<uint32_t>(position.size()));
  }
  const auto local = [&](Xsignal signal) -> Xsignal { return {position.at(signal.id), signal.inverted}; };
  std::vector<Step> steps;
  steps.reserve(w.interior.size());
  for (auto id : w.interior) {
    const auto& n = g.node(id);
    steps.push_back({local(n.inputs[0]), local(n.inputs[1]), n.kind});
    position.emplace(id, static_cast<uint32_t>(position.size()));
  }
  const auto root = local(w.root);
  std::vector<uint64_t> values(position.size());
  for (size_t word = 0; word < out.table.words.size(); ++word) {
    if (!work.spend(values.size())) {
      out.status = Status::search_exhausted;
      return out;
    }
    for (uint32_t j = 0; j < w.leaves.size(); ++j) {
      values[j + 1] = input_word(j, word);
    }
    const auto read = [&](Xsignal s) {
      const auto value = values[s.id];
      return s.inverted ? ~value : value;
    };
    size_t output = w.leaves.size() + 1;
    for (const auto& step : steps) {
      const auto a = read(step.a), b = read(step.b);
      values[output++] = step.kind == Xag::Kind::and_gate ? a & b : a ^ b;
    }
    out.table.words[word] = read(root);
  }
  const auto bits = 1U << out.table.inputs;
  if (bits < 64) {
    out.table.words[0] &= (uint64_t{1} << bits) - 1;
  }
  out.status = Status::feasible;
  return out;
}

}  // namespace livehd::xag
