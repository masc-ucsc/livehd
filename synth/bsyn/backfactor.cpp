// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backfactor.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <tuple>

#include "absl/container/flat_hash_map.h"

namespace livehd::bsyn {
namespace {
using Signal = usyn::Xsignal;
using Kind = usyn::Xag::Kind;

bool gate(const usyn::Xag& graph, uint32_t id) {
  const auto kind = graph.node(id).kind;
  return kind == Kind::and_gate || kind == Kind::xor_gate;
}

// Readers of each node that the roots reach. The counts in the graph include logic no root reads.
std::vector<uint32_t> live_readers(const usyn::Xag& graph, const std::vector<Signal>& roots) {
  std::vector<uint32_t> readers(graph.size());
  for (const auto root : roots) {
    ++readers[root.id];
  }
  for (auto id = static_cast<uint32_t>(graph.size()); id-- > 1;) {
    if (readers[id] && gate(graph, id)) {
      for (const auto in : graph.node(id).inputs) {
        ++readers[in.id];
      }
    }
  }
  return readers;
}

// A mux is stored as f ^ (s & (t ^ f)), so a fixed select leaves f ^ (t ^ f). Fold it back to t.
Signal combine(usyn::Xag& graph, Kind kind, Signal a, Signal b) {
  if (kind == Kind::and_gate) {
    return graph.land(a, b);
  }
  for (const auto& [x, y] : {
           std::pair{a, b},
           std::pair{b, a}
  }) {
    const auto& n = graph.node(y.id);
    for (unsigned i = 0; n.kind == Kind::xor_gate && i < 2; ++i) {
      if (n.inputs[i].id == x.id) {
        const auto other = n.inputs[1 - i];
        return y.inverted != (n.inputs[i].inverted != x.inverted) ? ~other : other;
      }
    }
  }
  return graph.lxor(a, b);
}

size_t live_gates(const usyn::Xag& graph, const std::vector<Signal>& roots) {
  const auto readers = live_readers(graph, roots);
  size_t count = 0;
  for (uint32_t id = 1; id < graph.size(); ++id) {
    count += readers[id] && gate(graph, id);
  }
  return count;
}
}  // namespace

size_t split_repeated(usyn::Xag& graph, std::vector<Signal>& roots, usyn::Budget& work) {
  constexpr size_t kCone = 512;
  constexpr unsigned kRepeats = 3;
  constexpr unsigned kDepth = 3;  // nested splits of one cone
  // The first cone of a word pays for logic that the next ones reuse, so one split may cost the mux it adds.
  constexpr size_t kMux = 3;
  if (!work.spend(3 * graph.size())) {
    return 0;
  }
  const auto readers = live_readers(graph, roots);
  std::vector<bool> root_of(graph.size());
  for (const auto root : roots) {
    root_of[root.id] = true;
  }
  usyn::Xag next;
  std::vector<bool> paid;  // gates of `next` that a chosen cone uses
  std::vector<uint32_t> walk, seen;
  // What a signal adds to them. `take` pays for it.
  const auto price = [&](Signal x, bool take) {
    paid.resize(next.size());
    seen.clear();
    walk.assign(1, x.id);
    while (!walk.empty()) {
      const auto id = walk.back();
      walk.pop_back();
      if (paid[id] || !gate(next, id)) {
        continue;
      }
      paid[id] = true;
      seen.push_back(id);
      for (const auto in : next.node(id).inputs) {
        walk.push_back(in.id);
      }
    }
    if (!take) {
      for (const auto id : seen) {
        paid[id] = false;
      }
    }
    return seen.size();
  };
  std::vector<Signal> map(graph.size());
  const auto value = [&](Signal x) { return x.inverted ? ~map[x.id] : map[x.id]; };
  size_t splits = 0;

  // The gates only `root` reaches, in topological order.
  std::vector<uint32_t> cone, pending;
  const auto collect = [&](uint32_t root) {
    cone.clear();
    pending.assign(1, root);
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      cone.push_back(id);
      if (cone.size() > kCone) {
        return false;
      }
      for (const auto in : graph.node(id).inputs) {
        if (gate(graph, in.id) && readers[in.id] == 1) {
          pending.push_back(in.id);
        }
      }
    }
    std::ranges::sort(cone);
    return true;
  };
  // Builds the cone in `next` with some of its leaves fixed.
  using Fixed = std::vector<std::pair<uint32_t, bool>>;
  const auto build = [&](const Fixed& fixed) {
    absl::flat_hash_map<uint32_t, Signal> local;
    const auto read = [&](Signal x) {
      Signal v = map[x.id];
      if (const auto it = local.find(x.id); it != local.end()) {
        v = it->second;
      } else {
        for (const auto& [leaf, bit] : fixed) {
          if (leaf == x.id) {
            v = next.constant(bit);
          }
        }
      }
      return x.inverted ? ~v : v;
    };
    for (const auto id : cone) {
      const auto& n = graph.node(id);
      local[id] = combine(next, n.kind, read(n.inputs[0]), read(n.inputs[1]));
    }
    return local.at(cone.back());
  };
  // The leaf read most often by the gates that still matter once `fixed` is known.
  const auto repeated = [&](const Fixed& fixed) -> std::optional<uint32_t> {
    std::map<uint32_t, unsigned> count;
    for (const auto id : cone) {
      for (const auto in : graph.node(id).inputs) {
        if (!(gate(graph, in.id) && readers[in.id] == 1) && in.id != 0 && std::ranges::none_of(fixed, [&](const auto& f) { return f.first == in.id; })) {
          ++count[in.id];
        }
      }
    }
    const auto it = std::ranges::max_element(count, {}, [](const auto& c) { return c.second; });
    return it != count.end() && it->second >= kRepeats ? std::optional(it->first) : std::nullopt;
  };
  const auto split = [&](auto&& self, Fixed fixed, unsigned depth) -> Signal {
    const auto plain = build(fixed);
    const auto whole = price(plain, false);
    const auto leaf = depth && whole > 2 * kRepeats ? repeated(fixed) : std::nullopt;
    if (!leaf || !work.spend(4 * cone.size())) {
      return plain;
    }
    auto high = fixed, low = fixed;
    high.emplace_back(*leaf, true);
    low.emplace_back(*leaf, false);
    const auto f1 = self(self, std::move(high), depth - 1), f0 = self(self, std::move(low), depth - 1);
    const auto out = next.mux(map[*leaf], f1, f0);
    if (price(out, false) > whole + kMux) {
      return plain;
    }
    ++splits;
    return out;
  };
  for (uint32_t id = 1; id < graph.size(); ++id) {
    const auto& n = graph.node(id);
    if (n.kind == Kind::source) {
      map[id] = next.input(graph.input_names()[n.source_index], n.level);
      continue;
    }
    if (readers[id] == 0) {
      continue;
    }
    // Only the root of a cone is split. Its inner gates are built with it.
    if (readers[id] == 1 && !root_of[id]) {
      continue;
    }
    if (collect(id)) {
      map[id] = split(split, {}, kDepth);
    } else {
      cone.clear();
      map[id] = {};
    }
    if (cone.empty()) {  // too large to split: keep it gate by gate
      std::vector<uint32_t> order;
      pending.assign(1, id);
      while (!pending.empty()) {
        const auto at = pending.back();
        pending.pop_back();
        order.push_back(at);
        for (const auto in : graph.node(at).inputs) {
          if (gate(graph, in.id) && readers[in.id] == 1) {
            pending.push_back(in.id);
          }
        }
      }
      std::ranges::sort(order);
      for (const auto at : order) {
        const auto& g = graph.node(at);
        map[at] = combine(next, g.kind, value(g.inputs[0]), value(g.inputs[1]));
      }
    }
    price(map[id], true);
  }
  for (auto& root : roots) {
    root = value(root);
  }
  graph = std::move(next);
  return splits;
}

size_t share_operands(usyn::Xag& graph, std::vector<Signal>& roots, usyn::Budget& work) {
  constexpr size_t kWidth = 128;
  if (!work.spend(3 * graph.size())) {
    return 0;
  }
  const auto readers = live_readers(graph, roots);
  std::vector<bool> root_of(graph.size());
  for (const auto root : roots) {
    root_of[root.id] = true;
  }
  // A gate is inside a tree when its only reader is a gate of the same kind that takes it as it is.
  std::vector<bool> inside(graph.size());
  for (uint32_t id = 1; id < graph.size(); ++id) {
    if (!readers[id] || !gate(graph, id)) {
      continue;
    }
    for (const auto in : graph.node(id).inputs) {
      if (graph.node(in.id).kind == graph.node(id).kind && readers[in.id] == 1 && !root_of[in.id] && (!in.inverted || graph.node(id).kind == Kind::xor_gate)) {
        inside[in.id] = true;
      }
    }
  }
  struct Tree {
    std::set<Signal> terms;
    bool flip = false;   // XOR trees collect the inversions of their operands
    bool fixed = false;  // too wide, or an operand cancels: built as it was
  };
  std::map<uint32_t, Tree> trees;
  std::array<std::map<std::pair<Signal, Signal>, std::set<uint32_t>>, 2> pairs;  // AND, XOR: the trees that read both
  for (uint32_t id = 1; id < graph.size(); ++id) {
    if (!readers[id] || !gate(graph, id) || inside[id]) {
      continue;
    }
    const auto kind = graph.node(id).kind;
    auto& tree = trees[id];
    std::vector<Signal> pending(graph.node(id).inputs.begin(), graph.node(id).inputs.end());
    while (!pending.empty() && !tree.fixed) {
      auto x = pending.back();
      pending.pop_back();
      if (kind == Kind::xor_gate) {
        tree.flip ^= x.inverted;
        x.inverted = false;
      }
      if (inside[x.id] && graph.node(x.id).kind == kind) {
        const auto& in = graph.node(x.id).inputs;
        pending.insert(pending.end(), in.begin(), in.end());
      } else {
        tree.fixed = !tree.terms.insert(x).second && kind == Kind::xor_gate;
      }
      tree.fixed |= tree.terms.size() > kWidth || (kind == Kind::and_gate && tree.terms.contains(~x));
    }
    if (tree.fixed || tree.terms.size() < 2 || !work.spend(tree.terms.size() * tree.terms.size())) {
      tree.fixed = true;
      continue;
    }
    auto& index = pairs[kind == Kind::xor_gate];
    for (auto a = tree.terms.begin(); a != tree.terms.end(); ++a) {
      for (auto b = std::next(a); b != tree.terms.end(); ++b) {
        index[{*a, *b}].insert(id);
      }
    }
  }
  // Operands are named by node of the old graph, or by a shared gate after the last of them.
  struct Shared {
    Kind kind;
    Signal a, b;
  };
  std::vector<Shared> made;
  const auto first = static_cast<uint32_t>(graph.size());
  std::vector<uint32_t> level(graph.size());
  for (uint32_t id = 0; id < graph.size(); ++id) {
    level[id] = graph.node(id).level;
  }
  // The most shared pair first, then the shallowest one: a chain grows from its early end.
  using Rank = std::tuple<size_t, int64_t, std::pair<Signal, Signal>>;
  for (const bool parity : {false, true}) {
    auto& index = pairs[parity];
    const auto rank = [&](const std::pair<Signal, Signal>& p, size_t count) {
      return Rank{count, -static_cast<int64_t>(std::max(level[p.first.id], level[p.second.id])), p};
    };
    std::priority_queue<Rank> queue;
    for (const auto& [pair, users] : index) {
      if (users.size() > 1) {
        queue.push(rank(pair, users.size()));
      }
    }
    while (!queue.empty()) {
      const auto top = queue.top();
      queue.pop();
      const auto pair = std::get<2>(top);
      const auto at = index.find(pair);
      if (at == index.end() || at->second.size() < 2) {
        continue;
      }
      if (at->second.size() != std::get<0>(top)) {
        queue.push(rank(pair, at->second.size()));  // stale: some of its trees took another pair
        continue;
      }
      const auto users = at->second;
      const Signal gate_of{first + static_cast<uint32_t>(made.size()), false};
      made.push_back({parity ? Kind::xor_gate : Kind::and_gate, pair.first, pair.second});
      level.push_back(1 + std::max(level[pair.first.id], level[pair.second.id]));
      std::set<Signal> touched;
      for (const auto id : users) {
        auto& terms = trees.at(id).terms;
        if (!work.spend(3 * terms.size())) {
          break;
        }
        for (const auto x : {pair.first, pair.second}) {
          terms.erase(x);
          for (const auto y : terms) {
            if (const auto old = index.find(std::minmax(x, y)); old != index.end()) {
              old->second.erase(id);
            }
          }
        }
        index[pair].erase(id);
        for (const auto y : terms) {
          index[std::minmax(gate_of, y)].insert(id);
          touched.insert(y);
        }
        terms.insert(gate_of);
      }
      for (const auto y : touched) {
        const auto key = std::pair<Signal, Signal>(std::minmax(gate_of, y));
        if (const auto count = index.at(key).size(); count > 1) {
          queue.push(rank(key, count));
        }
      }
      if (!work.available()) {
        break;
      }
    }
  }
  if (made.empty()) {
    return 0;
  }
  usyn::Xag next;
  std::vector<Signal> map(first + made.size());
  std::vector<bool> built(first + made.size());
  built[0] = true;
  for (uint32_t id = 1; id < first; ++id) {
    if (graph.node(id).kind == Kind::source) {
      map[id] = next.input(graph.input_names()[graph.node(id).source_index], graph.node(id).level);
      built[id] = true;
    }
  }
  const auto value = [&](Signal x) { return x.inverted ? ~map[x.id] : map[x.id]; };
  // A shared gate can read trees with any number, so the order comes from the operands.
  std::vector<uint32_t> stack;
  const auto make = [&](uint32_t goal) {
    stack.assign(1, goal);
    while (!stack.empty()) {
      const auto id = stack.back();
      if (built[id]) {
        stack.pop_back();
        continue;
      }
      std::vector<Signal> in;
      const auto tree = id < first ? trees.find(id) : trees.end();
      const bool wide = tree != trees.end() && !tree->second.fixed;
      if (id >= first) {
        in = {made[id - first].a, made[id - first].b};
      } else if (wide) {
        in.assign(tree->second.terms.begin(), tree->second.terms.end());
      } else {
        in.assign(graph.node(id).inputs.begin(), graph.node(id).inputs.end());
      }
      bool ready = true;
      for (const auto x : in) {
        if (!built[x.id]) {
          stack.push_back(x.id);
          ready = false;
        }
      }
      if (!ready) {
        continue;
      }
      stack.pop_back();
      const auto kind = id < first ? graph.node(id).kind : made[id - first].kind;
      // The latest operand last: a shared run then ends in one gate per reader.
      std::vector<Signal> now;
      for (const auto x : in) {
        now.push_back(value(x));
      }
      std::ranges::stable_sort(now, {}, [&](Signal x) { return next.node(x.id).level; });
      auto out = now.front();
      for (size_t i = 1; i < now.size(); ++i) {
        out = combine(next, kind, out, now[i]);
      }
      map[id] = wide && tree->second.flip ? ~out : out;
      built[id] = true;
    }
  };
  for (auto& root : roots) {
    make(root.id);
    root = value(root);
  }
  graph = std::move(next);
  return made.size();
}

size_t factor_word(usyn::Xag& graph, std::vector<Signal>& roots, usyn::Budget& work) {
  const auto before = live_gates(graph, roots);
  auto plain = graph;
  auto plain_roots = roots;
  const auto shared = share_operands(plain, plain_roots, work);
  auto split = graph;
  auto split_roots = roots;
  auto best = before;
  if (split_repeated(split, split_roots, work)) {
    share_operands(split, split_roots, work);
    if (const auto count = live_gates(split, split_roots); count < best) {
      best = count;
      graph = std::move(split);
      roots = std::move(split_roots);
    }
  }
  if (const auto count = shared ? live_gates(plain, plain_roots) : best; count < best) {
    best = count;
    graph = std::move(plain);
    roots = std::move(plain_roots);
  }
  return before - best;
}

}  // namespace livehd::bsyn
