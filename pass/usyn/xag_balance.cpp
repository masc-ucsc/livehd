// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "xag_balance.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <queue>
#include <unordered_map>

namespace livehd::usyn {
namespace {
struct Prefix_gain {
  std::vector<Id> members;
  uint32_t chain = 0;    // level of the last stage with one gate per stage
  uint32_t network = 0;  // its level as built
};

// One pass over the graph. A blocked node does not continue a chain. `gains` gets one entry per chain built.
Balance_result balance_round(const Xag& source, std::span<const Xsignal> outputs, Budget& work, uint32_t max_nodes, uint32_t group_limit,
                             uint32_t duplication_limit, Chain_prefix chains, const std::vector<bool>& blocked, std::vector<Prefix_gain>& gains) {
  Balance_result result;
  if (!max_nodes || group_limit < 2 || duplication_limit > 1024 || source.size() > max_nodes || outputs.size() > max_nodes) {
    return result;
  }
  if (!work.spend(4 * source.size() + outputs.size())) {
    result.status = Status::search_exhausted;
    return result;
  }
  std::vector<uint64_t> refs(source.size());
  std::vector<bool> live(source.size());
  std::vector<bool> protected_root(source.size());
  for (auto output : outputs) {
    if (output.id >= source.size()) {
      return result;
    }
    live[output.id] = true;
    protected_root[output.id] = true;
    ++refs[output.id];
  }
  for (size_t end = source.size(); end > 0; --end) {
    const auto id = static_cast<Id>(end - 1);
    const auto& n = source.node(id);
    if (!live[id] || n.kind == Xag::Kind::source || n.kind == Xag::Kind::constant) {
      continue;
    }
    for (auto input : n.inputs) {
      live[input.id] = true;
      ++refs[input.id];
    }
  }
  // Phase 1, consumers first: expand only group roots that something needs (an
  // output or another root's leaf). A node absorbed into its consumer's group
  // is never rebuilt as a dead root of its own, so a single-fanout chain costs
  // one traversal instead of one group per chain node.
  struct Group {
    std::vector<Xsignal> leaves;  // source-graph signals, translated in phase 2
    bool phase = false;
  };
  std::vector<bool> needed(source.size());
  std::vector<Group> groups(source.size());
  for (auto output : outputs) {
    needed[output.id] = true;
  }
  for (size_t end = source.size(); end > 1; --end) {
    const auto id = static_cast<Id>(end - 1);
    const auto& node = source.node(id);
    if (!needed[id] || node.kind == Xag::Kind::source || node.kind == Xag::Kind::constant) {
      continue;
    }
    if (!work.spend()) {
      result.status = Status::search_exhausted;
      return result;
    }
    auto& group = groups[id];
    std::vector<std::pair<Xsignal, uint32_t>> pending{
        {node.inputs[0], 1},
        {node.inputs[1], 1}
    };
    while (!pending.empty()) {
      if (!work.spend() || pending.size() + group.leaves.size() > max_nodes) {
        result.status = Status::search_exhausted;
        return result;
      }
      auto [signal, distance] = pending.back();
      pending.pop_back();
      if (node.kind == Xag::Kind::xor_gate) {
        group.phase ^= signal.inverted;
        signal.inverted = false;
      }
      const auto& child = source.node(signal.id);
      uint32_t duplication = 0;
      if ((protected_root[id] || refs[id] > 1) && refs[signal.id] > 1 && !protected_root[signal.id] && child.level + distance == node.level
          && child.kind == node.kind && !signal.inverted && result.duplications < duplication_limit) {
        std::vector<Id> cone{signal.id};
        while (!cone.empty() && duplication <= 4) {
          if (!work.spend()) {
            result.status = Status::search_exhausted;
            return result;
          }
          const auto gate = cone.back();
          cone.pop_back();
          ++duplication;
          for (auto input : source.node(gate).inputs) {
            if ((!input.inverted || node.kind == Xag::Kind::xor_gate) && source.node(input.id).kind == node.kind && refs[input.id] == 1) {
              cone.push_back(input.id);
            }
          }
        }
        if (!cone.empty() || duplication > 4 || duplication > duplication_limit - result.duplications) {
          duplication = 0;
        }
      }
      const bool duplicate = duplication != 0;
      if (child.kind == node.kind && !signal.inverted && (refs[signal.id] == 1 || duplicate) && group.leaves.size() + pending.size() + 2 <= group_limit) {
        result.duplications += duplication;
        pending.push_back({child.inputs[0], distance + 1});
        pending.push_back({child.inputs[1], distance + 1});
      } else {
        group.leaves.push_back(signal);
        needed[signal.id] = true;
      }
    }
  }
  // A group that reads a shared group of its own operation on its deepest input continues that group's chain. Each
  // group keeps one such link, and a group read by several keeps the reader with the longest chain above it, so the
  // chains are disjoint paths. `stage` numbers a group along its chain from one; zero leaves it an ordinary group.
  struct Chain {
    std::vector<Xsignal> operand;                  // per stage: its own leaves combined, in the new graph
    std::vector<Xsignal> prefix;                   // per stage: the network's product of the operands so far
    std::unordered_map<uint64_t, Xsignal> blocks;  // lookup only; never iterated
  };
  constexpr uint32_t kMinStages = 8;  // as sums: a shorter chain stays as written
  std::vector<Id> link(chains == Chain_prefix::ripple ? 0 : source.size());
  std::vector<uint32_t> chain_of(link.size()), stage(link.size());
  std::vector<Chain> built;
  if (!link.empty()) {
    std::vector<Id> reader(source.size());
    std::vector<uint32_t> above(source.size());
    for (size_t end = source.size(); end > 1; --end) {
      const auto id = static_cast<Id>(end - 1);
      const auto& node = source.node(id);
      if (!needed[id] || node.kind == Xag::Kind::source || node.kind == Xag::Kind::constant) {
        continue;
      }
      const auto& leaves = groups[id].leaves;
      if (!work.spend(leaves.size() + 1)) {
        result.status = Status::search_exhausted;
        return result;
      }
      Id deepest = 0;
      for (auto leaf : leaves) {
        const auto& child = source.node(leaf.id);
        if (leaf.inverted || child.kind != node.kind) {
          continue;
        }
        if (!deepest || child.level > source.node(deepest).level || (child.level == source.node(deepest).level && leaf.id > deepest)) {
          deepest = leaf.id;
        }
      }
      // The chain must be what makes this stage late: with a later operand of its own, a network over the chain
      // would not make the stage earlier.
      for (auto leaf : leaves) {
        if (deepest && (leaf.id == deepest ? leaf.inverted : source.node(leaf.id).level > source.node(deepest).level)) {
          deepest = 0;
        }
      }
      if (deepest && (blocked[id] || std::ranges::count(leaves, deepest, &Xsignal::id) != 1)) {
        deepest = 0;
      }
      link[id] = deepest;
      ++above[id];
      if (deepest && above[id] > above[deepest]) {
        above[deepest] = above[id];
        reader[deepest] = id;
      }
    }
    for (Id id = 1; id < source.size(); ++id) {
      if (link[id] && reader[link[id]] != id) {
        link[id] = 0;
      }
    }
    for (Id id = 1; id < source.size(); ++id) {
      if (link[id] || !reader[id] || above[id] < kMinStages) {
        continue;
      }
      built.emplace_back();
      uint32_t at = 0;
      gains.emplace_back();
      for (Id member = id; member; member = reader[member]) {
        chain_of[member] = static_cast<uint32_t>(built.size());
        stage[member] = ++at;
        gains.back().members.push_back(member);
      }
    }
  }
  // Phase 2, in source order: rebuild every needed root from its translated
  // leaves (lower ids, so already built) by arrival-time pairing.
  Xag candidate;
  std::vector<Xsignal> map(source.size());
  const auto translated = [&](Xsignal signal) { return signal.inverted ? ~map[signal.id] : map[signal.id]; };
  bool refused = false;
  const auto combine = [&](Xag::Kind kind, Xsignal a, Xsignal b) {
    if (refused || !work.spend() || candidate.size() >= max_nodes) {
      refused = true;
      return a;
    }
    return kind == Xag::Kind::and_gate ? candidate.land(a, b) : candidate.lxor(a, b);
  };
  // Brent-Kung and Kogge-Stone: the product of the 2^t operands that end at stage j (fewer at the start of the
  // chain for Kogge-Stone). Sklansky: the product of the operands from stage a to stage j.
  const auto block = [&](auto&& self, Chain& chain, Xag::Kind kind, uint32_t j, uint32_t t) -> Xsignal {
    if (t == 0) {
      return chain.operand[j - 1];
    }
    const uint32_t half = 1U << (t - 1);
    if (j <= half) {
      return self(self, chain, kind, j, t - 1);
    }
    const auto key = (uint64_t{j} << 8) | t;
    if (auto found = chain.blocks.find(key); found != chain.blocks.end()) {
      return found->second;
    }
    const auto value = combine(kind, self(self, chain, kind, j - half, t - 1), self(self, chain, kind, j, t - 1));
    chain.blocks.emplace(key, value);
    return value;
  };
  const auto range = [&](auto&& self, Chain& chain, Xag::Kind kind, uint32_t a, uint32_t j) -> Xsignal {
    if (a == j) {
      return chain.operand[a - 1];
    }
    const auto key = (uint64_t{a} << 32) | j;
    if (auto found = chain.blocks.find(key); found != chain.blocks.end()) {
      return found->second;
    }
    const uint32_t first = std::bit_floor(j - a);  // the largest power of two below the count
    const auto value = combine(kind, self(self, chain, kind, a, a + first - 1), self(self, chain, kind, a + first, j));
    chain.blocks.emplace(key, value);
    return value;
  };
  const auto prefix = [&](Chain& chain, Xag::Kind kind, uint32_t j) {
    if (chains == Chain_prefix::sklansky) {
      return range(range, chain, kind, 1, j);
    }
    if (chains == Chain_prefix::kogge) {
      return block(block, chain, kind, j, static_cast<uint32_t>(std::bit_width(j - 1)));
    }
    const uint32_t low = j & (~j + 1);
    const auto top = block(block, chain, kind, j, static_cast<uint32_t>(std::countr_zero(j)));
    return j == low ? top : combine(kind, chain.prefix[j - low - 1], top);
  };
  for (Id id = 1; id < source.size(); ++id) {
    if (!work.spend()) {
      result.status = Status::search_exhausted;
      return result;
    }
    const auto& node = source.node(id);
    if (node.kind == Xag::Kind::source) {
      map[id] = candidate.input(source.input_names()[node.source_index], node.level);
      continue;
    }
    if (!needed[id]) {
      continue;
    }
    auto& group = groups[id];
    if (candidate.size() + group.leaves.size() > max_nodes) {
      result.status = Status::search_exhausted;
      return result;
    }
    const uint32_t at = chain_of.empty() ? 0 : stage[id];
    std::vector<Xsignal> leaves;
    leaves.reserve(group.leaves.size());
    for (auto leaf : group.leaves) {
      if (at < 2 || leaf.id != link[id]) {  // a later stage combines its own leaves; the chain supplies the rest
        leaves.push_back(translated(leaf));
      }
    }
    const auto phase = group.phase;
    std::vector<Xsignal>{}.swap(group.leaves);
    std::sort(leaves.begin(), leaves.end());
    std::vector<Xsignal> terms;
    bool contradiction = false;
    for (size_t i = 0; i < leaves.size();) {
      auto j = i + 1;
      while (j < leaves.size() && leaves[j] == leaves[i]) {
        ++j;
      }
      if (node.kind == Xag::Kind::and_gate) {
        if (!terms.empty() && terms.back().id == leaves[i].id) {
          contradiction = true;
          break;
        }
        terms.push_back(leaves[i]);
      } else if ((j - i) & 1) {
        terms.push_back(leaves[i]);
      }
      i = j;
    }
    const auto later = [&](Xsignal a, Xsignal b) {
      const auto al = candidate.node(a.id).level, bl = candidate.node(b.id).level;
      return al == bl ? a > b : al > bl;
    };
    std::priority_queue<Xsignal, std::vector<Xsignal>, decltype(later)> heap(later, std::move(terms));
    if (contradiction) {
      map[id] = candidate.constant(false);
    } else {
      while (heap.size() > 1) {
        if (!work.spend() || candidate.size() >= max_nodes) {
          result.status = Status::search_exhausted;
          return result;
        }
        const auto a = heap.top();
        heap.pop();
        const auto b = heap.top();
        heap.pop();
        heap.push(node.kind == Xag::Kind::and_gate ? candidate.land(a, b) : candidate.lxor(a, b));
      }
      auto root = heap.empty() ? candidate.constant(node.kind == Xag::Kind::and_gate) : heap.top();
      map[id] = phase ? ~root : root;
    }
    if (leaves.size() > 2) {
      ++result.groups;
    }
    if (at) {
      auto& chain = built[chain_of[id] - 1];
      auto& gain = gains[chain_of[id] - 1];
      const auto level = [&](Xsignal signal) { return candidate.node(signal.id).level; };
      chain.operand.push_back(map[id]);
      gain.chain = at > 1 ? std::max(gain.chain, level(map[id])) + 1 : level(map[id]);
      if (at > 1) {
        const auto before = map[link[id]];
        chain.prefix.push_back(prefix(chain, node.kind, at));
        if (!refused && level(chain.prefix.back()) < std::max(level(before), level(map[id])) + 1) {
          map[id] = chain.prefix.back();
          ++result.chain_taps;
        } else {
          map[id] = combine(node.kind, before, map[id]);
        }
        if (refused) {
          result.status = Status::search_exhausted;
          return result;
        }
      } else {
        chain.prefix.push_back(map[id]);
      }
      gain.network = level(map[id]);
    }
  }
  result.chains = built.size();
  for (auto output : outputs) {
    result.outputs.push_back(translated(output));
  }
  if (!built.empty()) {
    // A stage that kept the chain leaves the network's gate for it unread. Publish the live cone only.
    if (!work.spend(2 * candidate.size())) {
      result.outputs.clear();
      result.status = Status::search_exhausted;
      return result;
    }
    std::vector<bool> read(candidate.size());
    for (auto output : result.outputs) {
      read[output.id] = true;
    }
    for (size_t end = candidate.size(); end > 1; --end) {
      const auto& n = candidate.node(static_cast<Id>(end - 1));
      if (read[end - 1] && n.kind != Xag::Kind::source) {
        read[n.inputs[0].id] = read[n.inputs[1].id] = true;
      }
    }
    Xag compact;
    std::vector<Xsignal> moved(candidate.size());
    const auto at = [&](Xsignal signal) { return signal.inverted ? ~moved[signal.id] : moved[signal.id]; };
    for (Id id = 1; id < candidate.size(); ++id) {
      const auto& n = candidate.node(id);
      if (n.kind == Xag::Kind::source) {
        moved[id] = compact.input(candidate.input_names()[n.source_index], n.level);
      } else if (read[id]) {
        moved[id] = n.kind == Xag::Kind::and_gate ? compact.land(at(n.inputs[0]), at(n.inputs[1])) : compact.lxor(at(n.inputs[0]), at(n.inputs[1]));
      }
    }
    for (auto& output : result.outputs) {
      output = at(output);
    }
    candidate = std::move(compact);
  }
  result.graph = std::move(candidate);
  result.status = Status::feasible;
  return result;
}
}  // namespace

Balance_result balance_xag(const Xag& source, std::span<const Xsignal> outputs, Budget& work, uint32_t max_nodes, uint32_t group_limit,
                           uint32_t duplication_limit, Chain_prefix chains) {
  // Percent. A network that leaves the last stage of its chain deeper than two thirds of the chain is rebuilt without
  // that chain: wide cells already pack several stages of a chain, so a smaller gain in levels is none once mapped.
  constexpr uint32_t kGain = 67;
  std::vector<bool> blocked(source.size());
  std::optional<Balance_result> complete;
  for (unsigned round = 0;; ++round) {
    std::vector<Prefix_gain> gains;
    auto result = balance_round(source, outputs, work, max_nodes, group_limit, duplication_limit, chains, blocked, gains);
    // A later round only drops chains. Keep the last complete rebuild when one runs out of work.
    if (result.status != Status::feasible) {
      return complete ? std::move(*complete) : result;
    }
    bool again = false;
    for (const auto& gain : gains) {
      if (uint64_t{gain.network} * 100 > uint64_t{gain.chain} * kGain) {
        again = true;
        for (const auto member : gain.members) {
          blocked[member] = true;
        }
      }
    }
    if (!again) {
      return result;
    }
    complete = std::move(result);
    if (round == 3) {
      chains = Chain_prefix::ripple;  // other chains keep forming from the pieces: none then
    }
  }
}

namespace {
// One complementary literal suffices to prove that the products cannot both be true.
bool disjoint_products(const Xag& graph, Xsignal a, Xsignal b) {
  const auto& x = graph.node(a.id);
  const auto& y = graph.node(b.id);
  if (a.inverted || b.inverted || x.kind != Xag::Kind::and_gate || y.kind != Xag::Kind::and_gate) {
    return false;
  }
  for (auto literal : x.inputs) {
    if (y.inputs[0] == ~literal || y.inputs[1] == ~literal) {
      return true;
    }
  }
  return false;
}
}  // namespace

std::optional<Mux_match> match_mux(const Xag& graph, Id id) {
  if (id >= graph.size()) {
    return std::nullopt;
  }
  const auto& x = graph.node(id);
  if (x.kind == Xag::Kind::and_gate) {
    // x = ~A & ~B with A = s & t, B = ~s & f (one variable in opposite phases):
    // ~x = A | B = s ? t : f, so x is the complemented mux.
    const auto a = x.inputs[0], b = x.inputs[1];
    if (!a.inverted || !b.inverted || graph.node(a.id).kind != Xag::Kind::and_gate || graph.node(b.id).kind != Xag::Kind::and_gate) {
      return std::nullopt;
    }
    const auto& an = graph.node(a.id);
    const auto& bn = graph.node(b.id);
    for (int ai = 0; ai < 2; ++ai) {
      for (int bi = 0; bi < 2; ++bi) {
        const auto s = an.inputs[ai], ns = bn.inputs[bi];
        if (s.id == ns.id && s.inverted != ns.inverted && s.id != 0) {
          return Mux_match{s, an.inputs[1 - ai], bn.inputs[1 - bi], true, 1, 1};
        }
      }
    }
    // Balancing can regroup s ? v : (mask & rest) into
    // (s & v) | ((~s & mask) & rest). The pass condition excludes the
    // entire other product, so it can select rest directly. Keep the
    // product intact as the default, including when both products are 0.
    for (int side = 0; side < 2; ++side) {
      const auto& product = graph.node(x.inputs[side].id);
      const auto other = ~x.inputs[1 - side];
      for (int i = 0; i < 2; ++i) {
        const auto pass = product.inputs[i];
        if (disjoint_products(graph, pass, other)) {
          return Mux_match{pass, product.inputs[1 - i], other, true, 1, 1};
        }
      }
    }
    return std::nullopt;
  }
  if (x.kind != Xag::Kind::xor_gate) {
    return std::nullopt;
  }
  // x = p ^ q, q = s & w, w = u ^ v with u the same node as p. As values:
  // W = P ^ T for T = v ^ (w, u, p edge phases), so x = (s ? T : P) ^ q.inverted.
  for (int qi = 0; qi < 2; ++qi) {
    const auto p = x.inputs[1 - qi], q = x.inputs[qi];
    const auto& qn = graph.node(q.id);
    if (qn.kind != Xag::Kind::and_gate) {
      continue;
    }
    for (int wi = 0; wi < 2; ++wi) {
      const auto s = qn.inputs[1 - wi], w = qn.inputs[wi];
      const auto& wn = graph.node(w.id);
      if (wn.kind != Xag::Kind::xor_gate) {
        continue;
      }
      for (int ui = 0; ui < 2; ++ui) {
        const auto u = wn.inputs[ui], v = wn.inputs[1 - ui];
        if (u.id != p.id || s.id == 0) {
          continue;
        }
        Xsignal t = v;
        t.inverted ^= w.inverted ^ u.inverted ^ p.inverted;
        return Mux_match{s, t, p, q.inverted};
      }
    }
  }
  return std::nullopt;
}

namespace {
struct Rebuilt_chain {
  Id root = 0;
  uint32_t level = 0;       // of the rebuilt root
  std::vector<Id> members;  // the root and every nested mux the chain absorbed
};

// One pass over the graph. A blocked mux neither starts nor continues a chain. With `rebuilt` set, the chain's
// default joins the tree as its last, unconditional arm, so the merge that absorbs it needs no condition OR and a
// late top-priority select stays two levels from the root, as in the chain.
Mux_balance_result mux_round(const Xag& source, std::span<const Xsignal> outputs, Budget& work, uint32_t max_nodes, uint32_t min_arms, uint32_t chain_limit,
                             const std::vector<bool>& blocked, std::vector<Rebuilt_chain>* rebuilt) {
  Mux_balance_result result;
  if (!max_nodes || min_arms < 2 || chain_limit < min_arms || source.size() > max_nodes || outputs.size() > max_nodes) {
    return result;
  }
  if (!work.spend(4 * source.size() + outputs.size())) {
    result.status = Status::search_exhausted;
    return result;
  }
  std::vector<uint64_t> refs(source.size());
  std::vector<bool> live(source.size()), protected_root(source.size());
  for (auto output : outputs) {
    if (output.id >= source.size()) {
      return result;
    }
    live[output.id] = true;
    protected_root[output.id] = true;
    ++refs[output.id];
  }
  for (size_t end = source.size(); end > 0; --end) {
    const auto id = static_cast<Id>(end - 1);
    const auto& n = source.node(id);
    if (!live[id] || n.kind == Xag::Kind::source || n.kind == Xag::Kind::constant) {
      continue;
    }
    for (auto input : n.inputs) {
      live[input.id] = true;
      ++refs[input.id];
    }
  }
  // A nested mux continues the chain only when this chain is its sole reader,
  // including its internal AND and inner XOR: anything else keeps it alive and
  // the rebuilt tree would pay for its logic twice. `uses` is how many edges of
  // the parent mux itself read the arm: f ^ (s & (t ^ f)) reads its else arm
  // twice (outer and inner XOR) and its then arm once.
  const auto owned_mux = [&](Xsignal arm, uint64_t uses) -> std::optional<Mux_match> {
    if (arm.id == 0 || refs[arm.id] != uses || protected_root[arm.id] || blocked[arm.id]) {
      return std::nullopt;
    }
    auto m = match_mux(source, arm.id);
    if (!m) {
      return std::nullopt;
    }
    // Both forms keep exactly two internal gates per mux; each must be private.
    const auto& x = source.node(arm.id);
    for (auto in : x.inputs) {
      if (source.node(in.id).kind == Xag::Kind::and_gate) {
        if (refs[in.id] != 1) {
          return std::nullopt;
        }
        if (x.kind == Xag::Kind::xor_gate) {
          for (auto w : source.node(in.id).inputs) {
            if (source.node(w.id).kind == Xag::Kind::xor_gate && refs[w.id] != 1) {
              return std::nullopt;
            }
          }
        }
      }
    }
    if (arm.inverted) {  // ~(s ? t : f) = s ? ~t : ~f
      m->inverted = !m->inverted;
    }
    if (m->inverted) {
      m->when_true = ~m->when_true;
      m->when_false = ~m->when_false;
      m->inverted = false;
    }
    return m;
  };
  struct Chain {
    std::vector<std::pair<Xsignal, Xsignal>> arms;  // (condition, value), highest priority first
    Xsignal fallback;
    bool inverted = false;
    std::vector<Id> members;
  };
  std::vector<bool> needed(source.size());
  std::unordered_map<Id, Chain> chains;  // lookup only; never iterated
  for (auto output : outputs) {
    needed[output.id] = true;
  }
  // Phase 1, consumers first: a needed mux root collects its chain; absorbed
  // nested muxes are never needed on their own (their only reader is the chain).
  for (size_t end = source.size(); end > 1; --end) {
    const auto id = static_cast<Id>(end - 1);
    const auto& node = source.node(id);
    if (!needed[id] || node.kind == Xag::Kind::source || node.kind == Xag::Kind::constant) {
      continue;
    }
    if (!work.spend()) {
      result.status = Status::search_exhausted;
      return result;
    }
    Chain chain;
    if (auto root = blocked[id] ? std::optional<Mux_match>{} : match_mux(source, id)) {
      chain.inverted = root->inverted;
      chain.members.push_back(id);
      auto current = *root;
      for (;;) {
        if (!work.spend()) {
          result.status = Status::search_exhausted;
          return result;
        }
        if (chain.arms.size() + 1 >= chain_limit) {
          chain.arms.push_back({current.select, current.when_true});
          chain.fallback = current.when_false;
          break;
        }
        if (auto next = owned_mux(current.when_false, current.else_reads)) {
          chain.arms.push_back({current.select, current.when_true});
          chain.members.push_back(current.when_false.id);
          current = *next;
          continue;
        }
        if (auto next = owned_mux(current.when_true, current.then_reads)) {  // s ? m : f == ~s ? f : m
          chain.arms.push_back({~current.select, current.when_false});
          chain.members.push_back(current.when_true.id);
          current = *next;
          continue;
        }
        chain.arms.push_back({current.select, current.when_true});
        chain.fallback = current.when_false;
        break;
      }
    }
    if (chain.arms.size() >= min_arms) {
      for (const auto& [c, v] : chain.arms) {
        needed[c.id] = needed[v.id] = true;
      }
      needed[chain.fallback.id] = true;
      result.arms += chain.arms.size();
      ++result.chains;
      chains.emplace(id, std::move(chain));
    } else {
      for (auto input : node.inputs) {
        needed[input.id] = true;
      }
    }
  }
  // Phase 2, in source order: copy every needed gate, and rebuild each chain
  // root as an order-preserving tree over its (already translated) arms.
  Xag candidate;
  std::vector<Xsignal> map(source.size());
  const auto translated = [&](Xsignal signal) { return signal.inverted ? ~map[signal.id] : map[signal.id]; };
  const auto level = [&](Xsignal signal) { return candidate.node(signal.id).level; };
  // Rebuilt muxes use the AND/OR form: three AND gates and two levels from any
  // operand, where Xag::mux's XOR form is three levels deep on the else arm and
  // pays an XOR. Constant and equal arms still fold through land/lor.
  const auto mux2 = [&](Xsignal s, Xsignal t, Xsignal f) {
    if (t == f) {
      return t;
    }
    return candidate.lor(candidate.land(s, t), candidate.land(~s, f));
  };
  for (Id id = 1; id < source.size(); ++id) {
    if (!work.spend() || candidate.size() >= max_nodes) {
      result.status = Status::search_exhausted;
      return result;
    }
    const auto& node = source.node(id);
    if (node.kind == Xag::Kind::source) {
      map[id] = candidate.input(source.input_names()[node.source_index], node.level);
      continue;
    }
    if (!needed[id]) {
      continue;
    }
    auto found = chains.find(id);
    if (found == chains.end()) {
      const auto a = translated(node.inputs[0]), b = translated(node.inputs[1]);
      map[id] = node.kind == Xag::Kind::and_gate ? candidate.land(a, b) : candidate.lxor(a, b);
      continue;
    }
    struct Item {
      Xsignal condition, value;
      uint32_t arrival;
      bool last = false;   // holds the default: its condition is unused
      bool gated = false;  // value already implies condition
    };
    std::vector<Item> items;
    for (const auto& [c, v] : found->second.arms) {
      const auto tc = translated(c), tv = translated(v);
      items.push_back({tc, tv, std::max(level(tc), level(tv)), false, disjoint_products(candidate, ~tc, tv)});
    }
    if (rebuilt) {
      const auto tf = translated(found->second.fallback);
      items.push_back({tf, tf, level(tf), true});
    }
    // Greedy alphabetic pairing: merge the adjacent pair that is ready first.
    while (items.size() > 1) {
      size_t best = 0;
      uint32_t when = UINT32_MAX;
      for (size_t i = 0; i + 1 < items.size(); ++i) {
        if (!work.spend()) {
          result.status = Status::search_exhausted;
          return result;
        }
        const auto ready = std::max(items[i].arrival, items[i + 1].arrival);
        if (ready < when) {
          when = ready;
          best = i;
        }
      }
      if (candidate.size() + 8 > max_nodes) {
        result.status = Status::search_exhausted;
        return result;
      }
      const auto& hi = items[best];
      const auto& lo = items[best + 1];
      const bool last = lo.last;
      const auto c = last ? hi.condition : candidate.lor(hi.condition, lo.condition);
      // A masked arm already includes its select. If the low group is also
      // zero when unselected, the merged value implies the merged condition.
      const auto v = hi.gated ? candidate.lor(hi.value, candidate.land(~hi.condition, lo.value)) : mux2(hi.condition, hi.value, lo.value);
      items[best] = {c, v, last ? level(v) : std::max(level(c), level(v)), last, lo.gated};
      items.erase(items.begin() + static_cast<std::ptrdiff_t>(best) + 1);
    }
    if (!work.spend(3) || candidate.size() + 3 > max_nodes) {
      result.status = Status::search_exhausted;
      return result;
    }
    const auto root = items[0].last ? items[0].value : mux2(items[0].condition, items[0].value, translated(found->second.fallback));
    map[id] = found->second.inverted ? ~root : root;
    if (rebuilt) {
      rebuilt->push_back({id, level(map[id]), std::move(found->second.members)});
    }
  }
  for (auto output : outputs) {
    result.outputs.push_back(translated(output));
  }
  result.graph = std::move(candidate);
  result.status = Status::feasible;
  return result;
}
}  // namespace

Mux_balance_result balance_mux_chains(const Xag& source, std::span<const Xsignal> outputs, Budget& work, uint32_t max_nodes, uint32_t min_arms,
                                      uint32_t chain_limit, bool per_chain) {
  std::vector<bool> blocked(source.size());
  if (!per_chain) {
    return mux_round(source, outputs, work, max_nodes, min_arms, chain_limit, blocked, nullptr);
  }
  // A chain whose tree is no shallower than the chain was returns to its built form. That never raises a level
  // another chain sees, so a few rounds settle; the caller still reprices and checks every output.
  for (unsigned round = 0;; ++round) {
    std::vector<Rebuilt_chain> rebuilt;
    auto result = mux_round(source, outputs, work, max_nodes, min_arms, chain_limit, blocked, &rebuilt);
    if (result.status != Status::feasible) {
      return result;
    }
    bool again = false;
    for (const auto& chain : rebuilt) {
      if (chain.level >= source.node(chain.root).level) {
        again = true;
        for (const auto member : chain.members) {
          blocked[member] = true;
        }
      }
    }
    if (!again || round == 7) {
      return result;
    }
  }
}
}  // namespace livehd::usyn
