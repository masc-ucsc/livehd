// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backchoice.hpp"

#include <algorithm>
#include <array>

#include "absl/container/flat_hash_map.h"

namespace livehd::bsyn {

namespace {
using Kind = usyn::Xag::Kind;
using Signal = usyn::Xsignal;

constexpr unsigned kLeaves = 8;           // of the cut two nodes are compared on
constexpr unsigned kCone = 64;            // nodes one side of a comparison may visit
constexpr unsigned kLower = 8;            // times a cut is lowered before the comparison gives up
constexpr unsigned kTwins = 3;            // base nodes tried for one new node
constexpr unsigned kTree = 128;           // operands of an AND tree that is compared as a set
using Pattern = std::array<uint64_t, 4>;  // 256 simulation patterns, or a table over kLeaves variables
constexpr uint64_t kOnes = ~uint64_t{0};
constexpr std::array<Pattern, kLeaves> kVar{
    {{0xAAAAAAAAAAAAAAAAULL, 0xAAAAAAAAAAAAAAAAULL, 0xAAAAAAAAAAAAAAAAULL, 0xAAAAAAAAAAAAAAAAULL},
     {0xCCCCCCCCCCCCCCCCULL, 0xCCCCCCCCCCCCCCCCULL, 0xCCCCCCCCCCCCCCCCULL, 0xCCCCCCCCCCCCCCCCULL},
     {0xF0F0F0F0F0F0F0F0ULL, 0xF0F0F0F0F0F0F0F0ULL, 0xF0F0F0F0F0F0F0F0ULL, 0xF0F0F0F0F0F0F0F0ULL},
     {0xFF00FF00FF00FF00ULL, 0xFF00FF00FF00FF00ULL, 0xFF00FF00FF00FF00ULL, 0xFF00FF00FF00FF00ULL},
     {0xFFFF0000FFFF0000ULL, 0xFFFF0000FFFF0000ULL, 0xFFFF0000FFFF0000ULL, 0xFFFF0000FFFF0000ULL},
     {0xFFFFFFFF00000000ULL, 0xFFFFFFFF00000000ULL, 0xFFFFFFFF00000000ULL, 0xFFFFFFFF00000000ULL},
     {0, kOnes, 0, kOnes},
     {0, 0, kOnes, kOnes}}
};
// The function of a gate from the functions of its operands, as patterns or as tables.
Pattern combine(bool is_and, const Pattern& x, bool not_x, const Pattern& y, bool not_y) {
  const uint64_t nx = not_x ? kOnes : 0, ny = not_y ? kOnes : 0;
  Pattern p;
  for (size_t i = 0; i < p.size(); ++i) {
    p[i] = is_and ? ((x[i] ^ nx) & (y[i] ^ ny)) : (x[i] ^ nx ^ y[i] ^ ny);
  }
  return p;
}
bool complements(const Pattern& x, const Pattern& y) {
  for (size_t i = 0; i < x.size(); ++i) {
    if (x[i] != ~y[i]) {
      return false;
    }
  }
  return true;
}

// Equal nodes up to a complement. A class is named by its first node.
struct Classes {
  std::vector<uint32_t> up;  // 2 * parent + complement; a first node names itself
  bool consistent = true;
  explicit Classes(size_t nodes) : up(nodes) {
    for (uint32_t i = 0; i < nodes; ++i) {
      up[i] = 2 * i;
    }
  }
  uint32_t find(uint32_t id) {  // 2 * first + complement
    uint32_t at = id, phase = 0;
    while (up[at] >> 1U != at) {
      phase ^= up[at] & 1U;
      at = up[at] >> 1U;
    }
    for (uint32_t cur = id, p = phase; up[cur] >> 1U != cur;) {
      const auto next = up[cur] >> 1U, rest = p ^ (up[cur] & 1U);
      up[cur] = 2 * at + p;
      cur = next;
      p = rest;
    }
    return 2 * at + phase;
  }
  uint32_t find(Signal x) { return find(x.id) ^ uint32_t(x.inverted); }
  // a == b ^ phase
  bool unite(uint32_t a, uint32_t b, bool phase) {
    const auto ra = find(a), rb = find(b);
    const bool flip = ((ra ^ rb) & 1U) != uint32_t(phase);
    if (ra >> 1U == rb >> 1U) {
      consistent &= !flip;
      return false;
    }
    const auto lo = std::min(ra >> 1U, rb >> 1U), hi = std::max(ra >> 1U, rb >> 1U);
    up[hi] = 2 * lo + uint32_t(flip);
    return true;
  }
};

std::vector<Signal> append_cones(usyn::Xag& dst, const usyn::Xag& src, std::span<const Signal> roots) {
  std::vector<uint8_t> live(src.size());
  for (const auto x : roots) {
    live[x.id] = 1;
  }
  for (uint32_t id = src.size(); --id;) {
    const auto& n = src.node(id);
    if (live[id] && n.kind != Kind::source) {
      live[n.inputs[0].id] = live[n.inputs[1].id] = 1;
    }
  }
  std::vector<Signal> remap(src.size());
  const auto read = [&](Signal x) { return x.inverted ? ~remap[x.id] : remap[x.id]; };
  for (uint32_t id = 1; id < src.size(); ++id) {
    const auto& n = src.node(id);
    if (n.kind == Kind::source) {
      remap[id] = {n.source_index + 1, false};
    } else if (live[id]) {
      const auto a = read(n.inputs[0]), b = read(n.inputs[1]);
      remap[id] = n.kind == Kind::xor_gate ? dst.lxor(a, b) : dst.land(a, b);
    }
  }
  std::vector<Signal> result;
  result.reserve(roots.size());
  for (const auto x : roots) {
    result.push_back(read(x));
  }
  return result;
}

void add_sources(usyn::Xag& dst, const usyn::Xag& src) {
  std::vector<uint32_t> levels(src.input_names().size());
  for (uint32_t id = 1; id < src.size(); ++id) {
    if (const auto& n = src.node(id); n.kind == Kind::source) {
      levels.at(n.source_index) = n.level;
    }
  }
  for (size_t i = 0; i < levels.size(); ++i) {
    dst.input(src.input_names()[i], levels[i]);
  }
}
}  // namespace

std::optional<Choice_graph> choice_graph(const usyn::Xag& base, std::span<const Signal> base_roots, const usyn::Xag& other, std::span<const Signal> other_roots,
                                         usyn::Budget& work) {
  if (base_roots.size() != other_roots.size() || base.input_names().size() != other.input_names().size()) {
    return {};
  }
  // The base first: a class is named by its base node, and `other` is rebuilt on the base nodes it is found equal to,
  // so the structural hash shares all that is the same above an equal function.
  usyn::Xag all;
  add_sources(all, base);
  const auto first = append_cones(all, base, base_roots);
  const auto split = static_cast<uint32_t>(all.size());
  if (!work.spend(uint64_t{4} * (split + other.size()))) {
    return {};
  }
  // Random patterns per node: equal functions have equal patterns, so a base node with the patterns of a new node
  // (or their complement) is the only one worth a proof.
  std::vector<Pattern> word(split);
  uint64_t random = 0x9E3779B97F4A7C15ULL;
  const auto simulate = [&](uint32_t node) {
    const auto& n = all.node(node);
    Pattern p{};
    if (n.kind == Kind::source) {
      for (auto& w : p) {
        random ^= random << 13U;
        random ^= random >> 7U;
        random ^= random << 17U;
        w = random;
      }
    } else if (n.kind != Kind::constant) {
      p = combine(n.kind == Kind::and_gate, word[n.inputs[0].id], n.inputs[0].inverted, word[n.inputs[1].id], n.inputs[1].inverted);
    }
    return p;
  };
  const auto key = [](const Pattern& p) {
    const uint64_t flip = (p[0] & 1U) ? ~uint64_t{0} : 0;
    uint64_t h = 0;
    for (const auto w : p) {
      h = (h ^ w ^ flip) * 0x9E3779B97F4A7C15ULL;
      h ^= h >> 29U;
    }
    return h;
  };
  const auto is_gate = [&](uint32_t id) { return all.node(id).kind == Kind::and_gate || all.node(id).kind == Kind::xor_gate; };
  constexpr uint32_t kEnd = UINT32_MAX;
  absl::flat_hash_map<uint64_t, uint32_t> twins;  // patterns -> the last base node that has them
  std::vector<uint32_t> earlier(split, kEnd);     // the base node before it with the same patterns
  twins.reserve(split);
  for (uint32_t node = 0; node < split; ++node) {
    word[node] = simulate(node);
    const auto [it, fresh] = twins.try_emplace(key(word[node]), node);
    if (!fresh) {
      earlier[node] = it->second;
      it->second = node;
    }
  }

  // The table of a node over a cut, when its cone ends on the cut.
  std::vector<uint32_t> stamp(split);
  std::vector<Pattern> table(split);
  uint32_t epoch = 0;
  unsigned visited = 0;
  const auto eval = [&](auto&& self, uint32_t node) -> bool {
    if (stamp[node] == epoch) {
      return true;
    }
    if (!is_gate(node) || ++visited > kCone) {
      return false;
    }
    const auto& n = all.node(node);
    if (!self(self, n.inputs[0].id) || !self(self, n.inputs[1].id)) {
      return false;
    }
    table[node] = combine(n.kind == Kind::and_gate, table[n.inputs[0].id], n.inputs[0].inverted, table[n.inputs[1].id], n.inputs[1].inverted);
    stamp[node] = epoch;
    return true;
  };
  const auto tabulate = [&](uint32_t root, std::span<const uint32_t> cut) -> std::optional<Pattern> {
    ++epoch;
    stamp[0] = epoch;
    table[0] = {};
    for (size_t i = 0; i < cut.size(); ++i) {
      stamp[cut[i]] = epoch;
      table[cut[i]] = kVar[i];
    }
    visited = 0;
    if (!eval(eval, root)) {
      return std::nullopt;
    }
    return table[root];
  };
  // The base nodes the new part of a cone reads.
  std::vector<uint32_t> pending;
  const auto frontier = [&](uint32_t root, std::vector<uint32_t>& cut) {
    cut.clear();
    ++epoch;
    visited = 0;
    pending.assign(1, root);
    while (!pending.empty()) {
      const auto node = pending.back();
      pending.pop_back();
      if (stamp[node] == epoch) {
        continue;
      }
      stamp[node] = epoch;
      if (node < split) {
        if (node) {
          cut.push_back(node);
        }
        if (cut.size() > kLeaves) {
          return false;
        }
        continue;
      }
      if (++visited > kCone) {
        return false;
      }
      pending.push_back(all.node(node).inputs[0].id);
      pending.push_back(all.node(node).inputs[1].id);
    }
    std::ranges::sort(cut);
    return !cut.empty();
  };
  // 1: equal, 2: complements, 0: no cut of at most kLeaves shows it. Equal tables over a cut are a proof. Tables
  // that differ are not one: the leaves of a cut can depend on each other, so the cut moves down and tries again.
  const auto compare = [&](uint32_t node, uint32_t twin, std::vector<uint32_t>& cut) -> unsigned {
    for (unsigned round = 0; round <= kLower; ++round) {
      if (const auto x = tabulate(node, cut)) {
        if (const auto y = tabulate(twin, cut)) {
          if (*x == *y) {
            return 1;
          }
          if (complements(*x, *y)) {
            return 2;
          }
        }
      }
      uint32_t top = 0;
      for (const auto leaf : cut) {
        if (is_gate(leaf)) {
          top = std::max(top, leaf);
        }
      }
      if (!top) {
        return 0;
      }
      std::erase(cut, top);
      for (const auto in : all.node(top).inputs) {
        if (in.id && std::ranges::find(cut, in.id) == cut.end()) {
          cut.push_back(in.id);
        }
      }
      if (cut.size() > kLeaves) {
        return 0;
      }
    }
    return 0;
  };

  // An AND tree is the set of its operands, however it is associated: the wide gates no pattern tells apart and
  // no small cut separates. The sum over the operands finds the base tree, the sets themselves are the proof.
  const auto mix = [](uint64_t x) {
    x = (x ^ (x >> 31U)) * 0x7FB5D329728EA185ULL;
    x = (x ^ (x >> 27U)) * 0x81DADEF4BC2DD44DULL;
    return x ^ (x >> 33U);
  };
  const auto is_and = [&](uint32_t id) { return all.node(id).kind == Kind::and_gate; };
  std::vector<uint64_t> tree_sum(split);
  const auto sum_of = [&](uint32_t node) {
    uint64_t sum = 0;
    for (const auto in : all.node(node).inputs) {
      sum += !in.inverted && is_and(in.id) ? tree_sum[in.id] : mix(2 * uint64_t{in.id} + in.inverted + 1);
    }
    return sum;
  };
  absl::flat_hash_map<uint64_t, uint32_t> trees;  // operand sum -> the last base AND with it
  std::vector<uint32_t> earlier_tree(split, kEnd);
  for (uint32_t node = 1; node < split; ++node) {
    if (is_and(node)) {
      tree_sum[node] = sum_of(node);
      const auto [it, fresh] = trees.try_emplace(tree_sum[node], node);
      if (!fresh) {
        earlier_tree[node] = it->second;
        it->second = node;
      }
    }
  }
  std::vector<uint32_t> mine, theirs;
  const auto operands = [&](uint32_t root, std::vector<uint32_t>& out) {
    out.clear();
    ++epoch;
    pending.assign(1, root);
    while (!pending.empty()) {
      const auto node = pending.back();
      pending.pop_back();
      for (const auto in : all.node(node).inputs) {
        if (!in.inverted && is_and(in.id)) {
          if (stamp[in.id] != epoch) {
            stamp[in.id] = epoch;
            pending.push_back(in.id);
          }
        } else {
          out.push_back(2 * in.id + in.inverted);
        }
      }
      if (out.size() > 2 * kTree) {
        return false;
      }
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out.size() <= kTree;
  };

  // --- `other`, node by node: an existing node, a new node equal to a base node, or a new node of its own ---
  Classes classes(split);
  std::vector<uint8_t> plain(split);  // per node: an AND form of a function that has an XOR node on the same two leaves
  std::vector<uint32_t> cut;
  Choice_graph result;
  std::vector<uint8_t> live(other.size());
  for (const auto x : other_roots) {
    live[x.id] = 1;
  }
  for (uint32_t id = other.size(); --id;) {
    const auto& n = other.node(id);
    if (live[id] && n.kind != Kind::source) {
      live[n.inputs[0].id] = live[n.inputs[1].id] = 1;
    }
  }
  std::vector<Signal> image(other.size());
  const auto read_image = [&](Signal x) { return x.inverted ? ~image[x.id] : image[x.id]; };
  for (uint32_t id = 1; id < other.size(); ++id) {
    const auto& source = other.node(id);
    if (source.kind == Kind::source) {
      image[id] = {source.source_index + 1, false};
      continue;
    }
    if (!live[id]) {
      continue;
    }
    // Operands that equal a base node are that node.
    const auto a = read_image(source.inputs[0]), b = read_image(source.inputs[1]);
    const auto before = static_cast<uint32_t>(all.size());
    const auto made = source.kind == Kind::and_gate ? all.land(a, b) : all.lxor(a, b);
    if (made.id < before) {
      // The same structure is there, or the node folded. Readers read what that node equals.
      const auto lit = classes.find(made.id);
      image[id] = {lit >> 1U, bool(lit & 1U) != made.inverted};
      continue;
    }
    image[id] = made;
    const auto node = made.id;
    word.push_back(simulate(node));
    classes.up.push_back(2 * node);
    plain.push_back(0);
    stamp.push_back(0);
    table.push_back({});
    tree_sum.push_back(source.kind == Kind::and_gate ? sum_of(node) : 0);
    const auto found = twins.find(key(word[node]));
    const auto tree = source.kind == Kind::and_gate ? trees.find(tree_sum[node]) : trees.end();
    if (found == twins.end() && tree == trees.end()) {
      continue;
    }
    ++result.candidates;
    bool settled = false;
    unsigned tried = 0;
    for (auto twin = tree == trees.end() ? kEnd : tree->second; twin != kEnd && tried < kTwins; twin = earlier_tree[twin], ++tried) {
      if (!work.spend(16)) {
        return {};
      }
      if (tried == 0 && !operands(node, mine)) {
        break;
      }
      if (operands(twin, theirs) && mine == theirs) {
        classes.unite(node, twin, false);
        const auto lit = classes.find(node);
        image[id] = {lit >> 1U, bool(lit & 1U) != made.inverted};
        ++result.merged;
        settled = true;
        break;
      }
    }
    tried = 0;
    for (auto twin = found == twins.end() || settled ? kEnd : found->second; twin != kEnd && tried < kTwins; twin = earlier[twin], ++tried) {
      if (!work.spend(16)) {
        return {};
      }
      // The cut where the new structure starts, then the one right under the base node.
      auto same = frontier(node, cut) ? compare(node, twin, cut) : 0U;
      if (!same && is_gate(twin)) {
        cut.assign(1, twin);
        same = compare(node, twin, cut);
      }
      if (!same) {
        continue;
      }
      plain[node] = cut.size() == 2 && source.kind == Kind::and_gate && all.node(twin).kind == Kind::xor_gate
                    && (table[twin][0] == (kVar[0][0] ^ kVar[1][0]) || table[twin][0] == ~(kVar[0][0] ^ kVar[1][0]));
      // Readers of the node read the base node. The node stays as another implementation of it.
      classes.unite(node, twin, same == 2);
      const auto lit = classes.find(node);
      image[id] = {lit >> 1U, bool(lit & 1U) != made.inverted};
      ++result.merged;
      break;
    }
  }
  const auto nodes = static_cast<uint32_t>(all.size());
  // Equal roots need no proof.
  for (size_t i = 0; i < first.size(); ++i) {
    const auto second = read_image(other_roots[i]);
    classes.unite(first[i].id, second.id, first[i].inverted != second.inverted);
  }
  if (!classes.consistent) {
    return {};
  }

  // --- the members of every class, its first node first ---
  std::vector<uint32_t> member_begin(nodes + 2), members(nodes);
  for (uint32_t node = 1; node < nodes; ++node) {
    ++member_begin[(classes.find(node) >> 1U) + 2];
  }
  for (uint32_t i = 2; i < nodes + 2; ++i) {
    member_begin[i] += member_begin[i - 1];
  }
  for (uint32_t node = 1; node < nodes; ++node) {
    const auto name = classes.find(node) >> 1U;
    members[member_begin[name + 1]++] = node;
  }
  // member_begin[c] .. member_begin[c + 1] now holds class c, in node order.

  // --- one graph: every class after the classes its members read, its representative last ---
  auto& graph = result.graph;
  add_sources(graph, base);
  std::vector<Signal> value(nodes);   // of a finished class, for the positive first node
  std::vector<uint8_t> state(nodes);  // 0 new, 1 open, 2 finished
  std::vector<uint8_t> skip(nodes);
  for (uint32_t node = 1; node < nodes; ++node) {
    if (all.node(node).kind == Kind::source) {
      value[node] = {all.node(node).source_index + 1, false};
      state[node] = 2;
    }
  }
  state[0] = 2;  // the constant
  const auto read = [&](Signal x) {
    const auto lit = classes.find(x);
    return (lit & 1U) ? ~value[lit >> 1U] : value[lit >> 1U];
  };
  struct Frame {
    uint32_t name, at;  // class and position in members: the member whose operands are being opened
    uint8_t operand;
  };
  std::vector<Frame> stack;
  std::vector<Signal> made;
  const auto finish = [&](uint32_t name) {
    made.clear();
    Signal fixed{};
    bool wire = false;
    // The first node last: it then follows the other implementations of its class.
    const auto begin = member_begin[name], end = member_begin[name + 1];
    for (uint32_t i = end; i-- > begin;) {
      const auto node = members[i];
      if (skip[node] || !is_gate(node)) {
        continue;
      }
      const auto& n = all.node(node);
      const auto x = read(n.inputs[0]), y = read(n.inputs[1]);
      auto s = n.kind == Kind::and_gate ? graph.land(x, y) : graph.lxor(x, y);
      if (classes.find(node) & 1U) {
        s = ~s;
      }
      const auto kind = graph.node(s.id).kind;
      if (kind != Kind::and_gate && kind != Kind::xor_gate) {
        fixed = s;
        wire = true;
      } else if (std::ranges::find(made, s.id, &Signal::id) == made.end()) {
        made.push_back(s);
      }
    }
    if (wire || made.empty()) {
      value[name] = fixed;
    } else {
      const auto rep = *std::ranges::max_element(made, {}, &Signal::id);
      for (const auto s : made) {
        if (s.id != rep.id) {
          result.choices.emplace_back(rep, s);
        }
      }
      value[name] = rep;
    }
    state[name] = 2;
  };
  const auto open = [&](uint32_t name) {
    state[name] = 1;
    stack.push_back({name, member_begin[name], 0});
  };
  for (const auto root : first) {
    const auto top = classes.find(root) >> 1U;
    if (state[top] == 2) {
      continue;
    }
    open(top);
    while (!stack.empty()) {
      auto& frame = stack.back();
      const auto end = member_begin[frame.name + 1];
      // An AND form is no implementation next to the XOR node of the same leaves, unless it names the class.
      while (frame.at < end && (skip[members[frame.at]] || !is_gate(members[frame.at]) || (plain[members[frame.at]] && frame.at != member_begin[frame.name]))) {
        skip[members[frame.at]] = 1;
        ++frame.at;
        frame.operand = 0;
      }
      if (frame.at == end) {
        const auto name = frame.name;
        stack.pop_back();
        finish(name);
        continue;
      }
      if (frame.operand == 2) {
        ++frame.at;
        frame.operand = 0;
        continue;
      }
      if (!work.spend()) {
        return {};
      }
      const auto node = members[frame.at];
      const auto operand = classes.find(all.node(node).inputs[frame.operand]) >> 1U;
      ++frame.operand;
      if (state[operand] == 2) {
        continue;
      }
      if (state[operand] == 0) {
        open(operand);
        continue;
      }
      // The member reads its own function, or one that waits for it. The first node of a class reads earlier
      // classes only, so the loop goes through some other member: drop the nearest one.
      size_t at = stack.size();
      while (at-- > 0 && stack[at].at == member_begin[stack[at].name]) {
      }
      if (at >= stack.size()) {
        return {};  // unreachable: no loop has first nodes only
      }
      while (stack.size() > at + 1) {
        state[stack.back().name] = 0;
        stack.pop_back();
      }
      auto& loop = stack.back();
      skip[members[loop.at]] = 1;
      ++result.cycles;
    }
  }
  for (const auto root : first) {
    result.roots.push_back(read(root));
  }
  return result;
}

}  // namespace livehd::bsyn
