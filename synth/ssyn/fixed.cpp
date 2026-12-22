// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <set>

#include "window.hpp"

namespace livehd::ssyn {
namespace {
// Diagnostic control. Factor the live cell truths into one structurally
// hashed AND/inverter graph and choose cuts before asking SAT for cells.
// Literals 0/1 are constants, bit zero on every other edge is inversion.
struct Aig {
  std::vector<std::pair<unsigned, unsigned>> nodes;
  std::map<std::pair<unsigned, unsigned>, unsigned> index;
  explicit Aig(unsigned n) : nodes(n + 1) {}
  unsigned join(unsigned a, unsigned b) {
    if (a > b) {
      std::swap(a, b);
    }
    if (a == 0 || a == (b ^ 1)) {
      return 0;
    }
    if (a == 1 || a == b) {
      return b;
    }
    auto [it, fresh] = index.try_emplace({a, b}, 2 * nodes.size());
    if (fresh) {
      nodes.emplace_back(a, b);
    }
    return it->second;
  }
  unsigned expand(std::string_view f, const Pins& pins, unsigned level) {
    if (!level) {
      return f.front();
    }
    auto lo = expand(f.substr(0, f.size() / 2), pins, level - 1);
    auto hi = expand(f.substr(f.size() / 2), pins, level - 1);
    if (lo == hi) {
      return lo;
    }
    unsigned sel = pins[level - 1];
    return join(join(sel ^ 1, lo) ^ 1, join(sel, hi) ^ 1) ^ 1;
  }
};
}  // namespace
std::optional<Proposal> fixed_cuts(const Window& w, const Library& lib, unsigned slots) {
  Aig aig(w.count());
  Pins signals(w.net(w.original.steps.size()));
  for (unsigned i = 0; i < w.count(); ++i) {
    signals[i] = 2 * (i + 1);
  }
  signals[w.count() + 1] = 1;
  for (unsigned i = 0; i < w.original.steps.size(); ++i) {
    const auto& step = w.original.steps[i];
    Pins pins;
    for (auto src : step.pins) {
      pins.push_back(signals[src]);
    }
    const auto& t = lib.types[step.type];
    for (unsigned l = 0; l < t.table.size(); ++l) {
      signals[w.net(i, l)] = aig.expand(t.table[l], pins, pins.size());
    }
  }
  Pins uses(aig.nodes.size());
  for (unsigned i = w.count() + 1; i < aig.nodes.size(); ++i) {
    auto [a, b] = aig.nodes[i];
    ++uses[a / 2];
    ++uses[b / 2];
  }
  for (auto src : w.original.outputs) {
    ++uses[signals[src] / 2];
  }
  Proposal p{{}, {}, "fixed"};
  std::map<unsigned, unsigned> bound;
  auto cut = [&](auto& self, unsigned root) -> unsigned {
    if (root <= w.count()) {
      return root - 1;
    }
    if (auto at = bound.find(root); at != bound.end()) {
      return at->second;
    }
    std::set<unsigned> frontier{root};
    while (frontier.size() < std::min(4u, lib.width)) {
      auto at = std::ranges::find_if(frontier, [&](auto node) { return node > w.count() && (node == root || uses[node] == 1); });
      if (at == frontier.end()) {
        break;
      }
      auto [a, b] = aig.nodes[*at];
      frontier.erase(at);
      frontier.insert(a / 2);
      frontier.insert(b / 2);
    }
    Pins pins;
    for (auto node : frontier) {
      auto driver = self(self, node);
      if (driver == none) {
        return none;
      }
      pins.push_back(driver);
    }
    if (p.groups.size() >= slots) {
      return none;
    }
    auto src = w.net(p.groups.size());
    p.groups.push_back(std::move(pins));
    return bound[root] = src;
  };
  if (lib.width < 2) {
    return {};
  }
  std::map<unsigned, unsigned> phases;
  for (auto output : w.original.outputs) {
    auto edge = signals[output], node = edge / 2;
    if (!node) {
      p.outputs.push_back(w.count() + edge);
      continue;
    }
    if (phases.contains(edge)) {
      p.outputs.push_back(phases.at(edge));
      continue;
    }
    auto src = cut(cut, node);
    if (src == none) {
      return {};
    }
    if (phases.contains(edge ^ 1) || (node <= w.count() && (edge & 1))) {
      if (p.groups.size() >= slots) {
        return {};
      }
      p.groups.push_back({src});
      src = w.net(p.groups.size() - 1);
    }
    phases[edge] = src;
    p.outputs.push_back(src);
  }
  return p;
}
}  // namespace livehd::ssyn
