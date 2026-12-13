// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "mapper.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <span>
#include <utility>

#include "peephole.hpp"
#include "sizer.hpp"

namespace livehd::tmap {

uint32_t Subject::add_source() {
  const auto id = static_cast<uint32_t>(nodes.size());
  nodes.push_back({Kind::source, {}});
  sources.push_back(id);
  return 2 * id;
}

uint32_t Subject::add_and(uint32_t a, uint32_t b) {
  if (a == 0 || b == 0 || a == (b ^ 1U)) {
    return 0;
  }
  if (a == 1 || a == b) {
    return b;
  }
  if (b == 1) {
    return a;
  }
  if (a > b) {
    std::swap(a, b);
  }
  const auto [it, fresh] = and_index_.emplace((uint64_t{a} << 32U) | b, static_cast<uint32_t>(nodes.size()));
  if (fresh) {
    nodes.push_back({
        Kind::and2, {a, b}
    });
  }
  return 2 * it->second;
}

uint32_t Subject::add_mux(uint32_t select, uint32_t when_true, uint32_t when_false) {
  if (when_true == when_false) {
    return when_true;
  }
  if (when_true == (when_false ^ 1U)) {
    return add_xor(select, when_false);
  }
  return add_or(add_and(select, when_true), add_and(select ^ 1U, when_false));
}

uint32_t Subject::add_xor(uint32_t a, uint32_t b) {
  if (a == b) {
    return 0;
  }
  if (a == (b ^ 1U)) {
    return 1;
  }
  if (a <= 1) {
    return b ^ a;
  }
  if (b <= 1) {
    return a ^ b;
  }
  if (!xor_nodes) {
    return add_or(add_and(a, b ^ 1U), add_and(a ^ 1U, b));
  }
  const uint32_t flip = (a ^ b) & 1U;  // the complements move to the output
  a &= ~1U;
  b &= ~1U;
  if (a > b) {
    std::swap(a, b);
  }
  const auto [it, fresh] = xor_index_.emplace((uint64_t{a} << 32U) | b, static_cast<uint32_t>(nodes.size()));
  if (fresh) {
    nodes.push_back({
        Kind::xor2, {a, b}
    });
  }
  return (2 * it->second) ^ flip;
}

namespace {
// Shannon expansion of a table of at most six variables on its highest one.
uint32_t expand_table(Subject& g, uint64_t t, unsigned k, std::span<const uint32_t> lits) {
  while (k > 0 && !depends_on(t, k - 1)) {
    --k;
  }
  if (k == 0) {
    return t & 1U;
  }
  const unsigned v = k - 1;
  const unsigned shift = 1U << v;
  const uint64_t lo = t & ~kVar[v], hi = t & kVar[v];
  const uint64_t t0 = lo | (lo << shift), t1 = hi | (hi >> shift);
  const uint32_t x = lits[v];
  if (t0 == ~t1) {
    return g.add_xor(x, expand_table(g, t0, v, lits));
  }
  if (t0 == 0) {
    return g.add_and(x, expand_table(g, t1, v, lits));
  }
  if (t1 == 0) {
    return g.add_and(x ^ 1U, expand_table(g, t0, v, lits));
  }
  if (t0 == ~uint64_t{0}) {
    return g.add_or(x ^ 1U, expand_table(g, t1, v, lits));
  }
  if (t1 == ~uint64_t{0}) {
    return g.add_or(x, expand_table(g, t0, v, lits));
  }
  return g.add_mux(x, expand_table(g, t1, v, lits), expand_table(g, t0, v, lits));
}
}  // namespace

uint64_t digest(const Subject& subject) {
  uint64_t hash = 0xcbf29ce484222325ULL;  // FNV-1a over 32-bit words
  const auto mix = [&](uint32_t word) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
      hash = (hash ^ ((word >> shift) & 0xFFU)) * 0x100000001b3ULL;
    }
  };
  mix(static_cast<uint32_t>(subject.nodes.size()));
  for (const auto& node : subject.nodes) {
    mix(static_cast<uint32_t>(node.kind));
    mix(node.in[0]);
    mix(node.in[1]);
  }
  mix(static_cast<uint32_t>(subject.sources.size()));
  for (const auto source : subject.sources) {
    mix(source);
  }
  mix(static_cast<uint32_t>(subject.outputs.size()));
  for (const auto output : subject.outputs) {
    mix(output);
  }
  mix(subject.latches);
  return hash;
}

Subject subject_from_lnet(const synth::Lnet& net, bool xor_nodes) {
  using synth::Lnet;
  Subject g;
  g.xor_nodes = xor_nodes;
  g.latches = static_cast<uint32_t>(net.latches().size());
  std::vector<uint32_t> lit(net.size(), 0);
  for (const auto& input : net.inputs()) {
    lit[input.node] = g.add_source();
  }
  for (const auto& latch : net.latches()) {
    lit[latch.q] = g.add_source();
  }
  for (synth::Lid id = 0; id < net.size(); ++id) {
    if (net.kind(id) == Lnet::Kind::constant) {
      lit[id] = net.fn(id) != 0 ? 1 : 0;
    } else if (net.kind(id) == Lnet::Kind::lut) {
      std::array<uint32_t, Lnet::kMaxFanin> in{};
      const auto k = net.fanin_count(id);
      for (uint32_t i = 0; i < k; ++i) {
        in[i] = lit[net.fanin(id, i)];
      }
      const auto table = net.table(id);
      const auto low = std::span<const uint32_t>(in.data(), std::min<uint32_t>(k, 6));
      if (k <= 6) {
        lit[id] = expand_table(g, table[0], k, low);
      } else {
        std::array<uint32_t, 4> word{};
        for (size_t w = 0; w < table.size(); ++w) {
          word[w] = expand_table(g, table[w], 6, low);
        }
        lit[id] = k == 7 ? g.add_mux(in[6], word[1], word[0]) : g.add_mux(in[7], g.add_mux(in[6], word[3], word[2]), g.add_mux(in[6], word[1], word[0]));
      }
    }
  }
  const auto driver = [&](synth::Lid node) { return node == Lnet::kNone ? Subject::kUndriven : lit[node]; };
  for (const auto& output : net.outputs()) {
    g.outputs.push_back(driver(output.node));
  }
  for (const auto& latch : net.latches()) {
    g.outputs.push_back(driver(latch.d));
  }
  return g;
}

namespace {

constexpr float kInf = std::numeric_limits<float>::infinity();
constexpr float kEps = 1e-3F;
constexpr float kLate = 1e30F;  // ranks a cut whose cells all miss the required time
constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();

// An output a cell or a source drives: not a constant, not undriven.
constexpr bool driven(uint32_t lit) { return lit > 1 && lit != Subject::kUndriven; }

struct Cut {
  uint64_t truth = 0;
  std::array<uint32_t, kMaxGatePins> leaves{};
  uint16_t neg = 0;  // wide cuts only, truth holds the group sizes
  uint8_t k = 0;
};

// One additional cut for a pair of associative levels. A positive subject node is an AND.
// Each negative AND below it is an OR of the complemented inputs. Keep the actual phases
// and pin order so both the direct and De Morgan cell see their correct input arrivals.
std::optional<Cut> grouped_cut(const Subject& g, uint32_t node) {
  if (g.nodes[node].kind != Subject::Kind::and2) {
    return std::nullopt;
  }
  using Literals = std::array<uint32_t, kMaxGatePins>;
  const auto flatten = [&](auto&& self, uint32_t lit, Literals& out, unsigned& count, unsigned depth) -> bool {
    if (count == out.size() || depth >= out.size()) {
      return false;
    }
    const auto& n = g.nodes[lit >> 1];
    if ((lit & 1) == 0 && n.kind == Subject::Kind::and2) {
      return self(self, n.in[0], out, count, depth + 1) && self(self, n.in[1], out, count, depth + 1);
    }
    out[count++] = lit;
    return true;
  };
  Literals terms, leaves;
  unsigned groups = 0, count = 0;
  if (!flatten(flatten, 2 * node, terms, groups, 0)) {
    return std::nullopt;
  }
  std::array<std::pair<unsigned, unsigned>, kMaxGatePins> order;
  for (unsigned i = 0; i < groups; ++i) {
    const unsigned start = count;
    if (!flatten(flatten, terms[i] ^ 1U, leaves, count, 0)) {
      return std::nullopt;
    }
    order[i] = {count - start, start};
  }
  if (count <= kMaxLeaves) {
    return std::nullopt;
  }
  std::sort(order.begin(), order.begin() + groups);
  Cut cut;
  for (unsigned i = 0; i < groups; ++i) {
    const auto [size, start] = order[i];
    cut.truth = (cut.truth << 4) | size;
    for (unsigned j = 0; j < size; ++j) {
      const auto lit = leaves[start + j] ^ 1U;
      cut.neg |= static_cast<uint16_t>((lit & 1U) << cut.k);
      cut.leaves[cut.k++] = lit >> 1U;
    }
  }
  return cut;
}

// The table of `cut` over the leaves of `merged`, which contain its own.
uint64_t expand(const Cut& cut, const Cut& merged) {
  uint64_t t = cut.truth;
  int k = static_cast<int>(cut.k) - 1;
  for (int i = static_cast<int>(merged.k) - 1; i >= 0 && k >= 0; --i) {
    if (merged.leaves[static_cast<size_t>(i)] == cut.leaves[static_cast<size_t>(k)]) {
      if (k < i) {
        t = swap_vars(t, static_cast<unsigned>(k), static_cast<unsigned>(i));
      }
      --k;
    }
  }
  return t;
}

// Drop the leaves the function does not depend on.
void shrink(Cut& cut) {
  unsigned k = 0;
  for (unsigned i = 0; i < cut.k; ++i) {
    if (!depends_on(cut.truth, i)) {
      continue;
    }
    if (k < i) {
      cut.truth = swap_vars(cut.truth, k, i);
      cut.leaves[k] = cut.leaves[i];
    }
    ++k;
  }
  cut.k = static_cast<uint8_t>(k);
}

bool subset(const Cut& a, const Cut& b) {  // leaves(a) within leaves(b); both sorted
  unsigned j = 0;
  for (unsigned i = 0; i < a.k; ++i) {
    while (j < b.k && b.leaves[j] < a.leaves[i]) {
      ++j;
    }
    if (j == b.k || b.leaves[j] != a.leaves[i]) {
      return false;
    }
  }
  return true;
}

class Mapper {
public:
  Mapper(const Subject& subject, const Match_library& library, const Map_options& options)
      : g_(subject), lib_(library), opt_(options), inv_(library.gate(library.inverter())) {
    wire_price_ = options.wire_cost * inv_.area / 100.0;
    branch_cap_ = options.post_fanout ? options.post_fanout : options.max_fanout;
    if (wire_price_ && library.buffer()) {
      branch_price_ = library.gate(*library.buffer()).area + wire_price_;
    }
  }

  Map_result run();

private:
  enum class Kind : uint8_t { none, source, inverter, gate };
  struct Impl {
    Kind kind = Kind::none;
    uint32_t cut = kNone;  // index into cuts_
    const Match* match = nullptr;
  };
  struct Cand {
    uint32_t cut = kNone;
    const Match* match = nullptr;
    float arr = kInf, cost = kInf;
    bool feasible = false;
    [[nodiscard]] bool valid() const { return match != nullptr; }
  };
  enum class Mode { delay, flow, exact };

  const Subject& g_;
  const Match_library& lib_;
  const Map_options& opt_;
  const Gate& inv_;

  std::vector<Cut> cuts_, previous_;  // previous_: the cuts of the round before, while an area-flow round rebuilds them
  std::vector<uint32_t> cut_begin_;   // per node, size nodes + 1
  std::vector<Impl> impl_;            // per literal
  std::vector<float> arr_, flow_, req_, est_;
  std::vector<uint32_t> refs_;
  std::vector<uint32_t> stack_;
  std::vector<Cut> fresh_, left_, right_;  // the candidate cuts of the node being enumerated and of its fanins
  double wire_price_ = 0, branch_price_ = 0;
  uint32_t branch_cap_ = 0;

  // One new single-output buffer consumes one slot on its parent and creates at most cap-1 new ones.
  // Charge a step only on crossing a threshold. The reference counts include direct outputs and both phases.
  [[nodiscard]] double branch_cost(uint32_t readers) const {
    return branch_cap_ >= 2 && readers > branch_cap_ && (readers - branch_cap_ - 1) % (branch_cap_ - 1) == 0 ? branch_price_ : 0;
  }
  [[nodiscard]] double gate_cost(const Gate& gate) const {
    if (wire_price_ == 0) {
      return gate.area;
    }
    const double typical = lib_.reference_load_ff() / 4.0;
    double pins = 0;
    for (unsigned i = 0; i < gate.pins; ++i) {
      pins += typical > 0 && gate.cap[i] > 0 ? gate.cap[i] / typical : 1;
    }
    return gate.area + wire_price_ * (1 + pins / kMaxGatePins);
  }
  std::vector<float> root_limits_;
  std::vector<float> out_req_;  // per output, set by the first cover

  [[nodiscard]] static uint32_t leaf_lit(const Cut& cut, const Match& match, unsigned i) { return 2 * cut.leaves[i] + (((match.neg ^ cut.neg) >> i) & 1U); }
  template <class F>
  void for_each_leaf(uint32_t v, F&& f) const {
    const auto& impl = impl_[v];
    if (impl.kind == Kind::inverter) {
      f(v ^ 1U);
    } else if (impl.kind == Kind::gate) {
      const auto& cut = cuts_[impl.cut];
      for (unsigned i = 0; i < cut.k; ++i) {
        f(leaf_lit(cut, *impl.match, i));
      }
    }
  }
  [[nodiscard]] double cell_area(uint32_t v) const {
    const auto& impl = impl_[v];
    return impl.kind == Kind::gate ? gate_cost(lib_.gate(impl.match->gate)) : impl.kind == Kind::inverter ? gate_cost(inv_) : 0.0;
  }
  // `v` became referenced: reference what implements it. Returns the area that brings in, its own cell included.
  double acquire(uint32_t v) {
    double area = 0;
    const auto base = stack_.size();
    stack_.push_back(v);
    while (stack_.size() > base) {
      const auto u = stack_.back();
      stack_.pop_back();
      area += cell_area(u);
      for_each_leaf(u, [&](uint32_t leaf) {
        if (refs_[leaf]++ == 0) {
          stack_.push_back(leaf);
        } else if (branch_price_) {
          area += branch_cost(refs_[leaf]);
        }
      });
    }
    return area;
  }
  void release(uint32_t v) {
    const auto base = stack_.size();
    stack_.push_back(v);
    while (stack_.size() > base) {
      const auto u = stack_.back();
      stack_.pop_back();
      for_each_leaf(u, [&](uint32_t leaf) {
        if (--refs_[leaf] == 0) {
          stack_.push_back(leaf);
        }
      });
    }
  }

  [[nodiscard]] float wire_delay(uint32_t literal) const { return literal < opt_.wire_delay_ps.size() ? opt_.wire_delay_ps[literal] : 0.f; }
  [[nodiscard]] float wire_load(uint32_t literal) const {
    return literal < opt_.wire_ff.size() && opt_.wire_ff[literal] > 0 ? opt_.wire_ff[literal] : opt_.wire_default_ff;
  }
  [[nodiscard]] float pin_delay(uint32_t literal, const Gate& gate, unsigned pin) const {
    const float wire = opt_.cover_wires ? wire_load(literal) : 0;
    return wire > 0 ? gate.loaded_delay(pin, lib_.reference_slew_ps(), lib_.reference_load_ff() + wire) : gate.delay[pin];
  }
  [[nodiscard]] float match_arrival(uint32_t literal, const Cut& cut, const Match& match) const {
    const auto& gate = lib_.gate(match.gate);
    float arr = 0;
    for (unsigned i = 0; i < cut.k; ++i) {
      arr = std::max(arr, arr_[leaf_lit(cut, match, i)] + wire_delay(leaf_lit(cut, match, i)) + pin_delay(literal, gate, match.leaf_pin[i]));
    }
    return arr;
  }
  [[nodiscard]] float match_flow(const Cut& cut, const Match& match, float est) const {
    auto flow = static_cast<float>(lib_.gate(match.gate).area);
    for (unsigned i = 0; i < cut.k; ++i) {
      flow += flow_[leaf_lit(cut, match, i)];
    }
    return flow / est;
  }
  // The area a match would add to the cover as it stands.
  [[nodiscard]] float match_exact(const Cut& cut, const Match& match) {
    double area = gate_cost(lib_.gate(match.gate));
    for (unsigned i = 0; i < cut.k; ++i) {
      const auto leaf = leaf_lit(cut, match, i);
      if (refs_[leaf]++ == 0) {
        area += acquire(leaf);
      } else if (branch_price_) {
        area += branch_cost(refs_[leaf]);
      }
    }
    for (unsigned i = 0; i < cut.k; ++i) {
      const auto leaf = leaf_lit(cut, match, i);
      if (--refs_[leaf] == 0) {
        release(leaf);
      }
    }
    return static_cast<float>(area);
  }

  // The best cell for one phase of one cut. delay: the earliest. flow/exact: the cheapest that meets `limit`,
  // or the earliest when none does.
  void consider(Cand& best, uint32_t node, uint32_t cut_id, const Cut& cut, unsigned phase, Mode mode, float limit, float est) {
    for (const auto& match : lib_.matches(phase ? ~cut.truth : cut.truth, cut.k)) {
      Cand cand;
      cand.cut = cut_id;
      cand.match = &match;
      cand.arr = match_arrival(2 * node + phase, cut, match);
      cand.feasible = cand.arr <= limit + kEps;
      if (mode == Mode::delay) {
        cand.cost = match_flow(cut, match, est);
        if (!best.valid() || cand.arr < best.arr - kEps || (cand.arr <= best.arr + kEps && cand.cost < best.cost)) {
          best = cand;
        }
        continue;
      }
      if (!cand.feasible && best.valid() && (best.feasible || best.arr <= cand.arr)) {
        continue;  // nothing to price: a feasible or an earlier candidate is already held
      }
      cand.cost = mode == Mode::flow ? match_flow(cut, match, est) : match_exact(cut, match);
      const bool better
          = !best.valid() || (cand.feasible && !best.feasible)
            || (cand.feasible == best.feasible
                && (cand.feasible ? (cand.cost < best.cost - kEps || (cand.cost <= best.cost + kEps && cand.arr < best.arr)) : cand.arr < best.arr));
      if (better) {
        best = cand;
      }
    }
  }
  [[nodiscard]] Cand best_real(uint32_t node, unsigned phase, Mode mode, float limit) {
    Cand best;
    const float est = est_[2 * node + phase];
    for (auto c = cut_begin_[node]; c < cut_begin_[node + 1]; ++c) {
      consider(best, node, c, cuts_[c], phase, mode, limit, est);
    }
    return best;
  }
  void set_real(uint32_t v, const Cand& cand) {
    impl_[v] = {Kind::gate, cand.cut, cand.match};
    arr_[v] = cand.arr;
    flow_[v] = cand.cost;
  }
  void set_inverter(uint32_t v) {
    impl_[v] = {Kind::inverter, kNone, nullptr};
    arr_[v] = arr_[v ^ 1U] + wire_delay(v ^ 1U) + pin_delay(v, inv_, 0);
    flow_[v] = (static_cast<float>(inv_.area) + flow_[v ^ 1U]) / est_[v];
  }

  void enumerate(uint32_t node, Mode mode, std::span<const Cut> forced);
  bool select(uint32_t node, Mode mode);
  bool select_exact(uint32_t node);
  void cover();
  void emit(Map_result& result) const;
  [[nodiscard]] bool admitted(uint32_t node) const { return (node & 1023U) != 0 || !opt_.admit || opt_.admit(); }
};

// The priority cuts of a node. The delay round ranks them by the arrival their best cell gives either phase; an
// area-flow round by the area flow of the best cell that meets the phase's required time (then the others, by
// arrival). The fanin cut is always kept, so every node stays mappable, and so are `forced` cuts: the ones the
// node's phases use now, which keeps a cover that meets the required times available.
void Mapper::enumerate(uint32_t node, Mode mode, std::span<const Cut> forced) {
  const auto& n = g_.nodes[node];
  fresh_.clear();
  const auto fanin_cuts = [&](uint32_t lit, std::vector<Cut>& out) {
    const auto m = lit >> 1U;
    Cut trivial;
    trivial.k = 1;
    trivial.leaves[0] = m;
    trivial.truth = kVar[0];
    out.push_back(trivial);
    auto end = cut_begin_[m + 1];
    if (end > cut_begin_[m] && cuts_[end - 1].k > kMaxLeaves) {
      --end;  // the grouped cut participates in covering, never in ordinary truth-table merging
    }
    out.insert(out.end(), cuts_.begin() + cut_begin_[m], cuts_.begin() + end);
  };
  left_.clear();
  right_.clear();
  fanin_cuts(n.in[0], left_);
  fanin_cuts(n.in[1], right_);
  const uint64_t neg0 = (n.in[0] & 1U) ? ~uint64_t{0} : 0, neg1 = (n.in[1] & 1U) ? ~uint64_t{0} : 0;
  for (const auto& a : left_) {
    for (const auto& b : right_) {
      Cut merged;
      unsigned i = 0, j = 0;
      bool fits = true;
      while (i < a.k || j < b.k) {
        if (merged.k == kMaxLeaves) {
          fits = false;
          break;
        }
        if (j == b.k || (i < a.k && a.leaves[i] < b.leaves[j])) {
          merged.leaves[merged.k++] = a.leaves[i++];
        } else if (i == a.k || b.leaves[j] < a.leaves[i]) {
          merged.leaves[merged.k++] = b.leaves[j++];
        } else {
          merged.leaves[merged.k++] = a.leaves[i++];
          ++j;
        }
      }
      if (!fits) {
        continue;
      }
      const auto ta = expand(a, merged) ^ neg0, tb = expand(b, merged) ^ neg1;
      merged.truth = n.kind == Subject::Kind::and2 ? (ta & tb) : (ta ^ tb);
      shrink(merged);
      if (merged.k < 2) {
        continue;  // a redundant cone: the node's fanin cut still covers it
      }
      fresh_.push_back(merged);
    }
  }
  struct Ranked {
    uint32_t index;
    float first, second;
  };
  std::vector<Ranked> order;
  order.reserve(fresh_.size());
  for (uint32_t c = 1; c < fresh_.size(); ++c) {  // fresh_[0] is the fanin cut (trivial x trivial)
    Ranked rank{c, kInf, kInf};
    for (unsigned phase = 0; phase < 2; ++phase) {
      Cand best;
      consider(best, node, c, fresh_[c], phase, mode, mode == Mode::delay ? kInf : req_[2 * node + phase], est_[2 * node + phase]);
      if (!best.valid()) {
        continue;
      }
      // delay: (arrival, flow). flow: (flow of a cell in time, arrival), the cells that are late after all of those.
      const float first = mode == Mode::delay ? best.arr : best.feasible ? best.cost : kLate;
      const float second = mode == Mode::delay ? best.cost : best.arr;
      if (first < rank.first - kEps || (first <= rank.first + kEps && second < rank.second)) {
        rank.first = first;
        rank.second = second;
      }
    }
    order.push_back(rank);
  }
  std::stable_sort(order.begin(), order.end(), [&](const Ranked& a, const Ranked& b) {
    if (a.first != b.first) {
      return a.first < b.first;
    }
    if (a.second != b.second) {
      return a.second < b.second;
    }
    return fresh_[a.index].k < fresh_[b.index].k;
  });
  const auto first = static_cast<uint32_t>(cuts_.size());
  const auto same = [](const Cut& a, const Cut& b) { return a.k == b.k && std::equal(a.leaves.begin(), a.leaves.begin() + a.k, b.leaves.begin()); };
  cuts_.push_back(fresh_[0]);
  for (const auto& cut : forced) {
    if (cut.k > kMaxLeaves) {
      continue;  // regenerated independently below
    }
    if (std::none_of(cuts_.begin() + first, cuts_.end(), [&](const Cut& kept) { return same(kept, cut); })) {
      cuts_.push_back(cut);
    }
  }
  const auto room = cuts_.size() + opt_.cut_limit;
  for (const auto& rank : order) {
    if (cuts_.size() >= room) {
      break;
    }
    const auto& cut = fresh_[rank.index];
    bool redundant = false;
    for (auto c = first; c < cuts_.size() && !redundant; ++c) {
      redundant = subset(cuts_[c], cut);  // a kept cut with fewer leaves, or the same ones
    }
    if (!redundant) {
      cuts_.push_back(cut);
    }
  }
  if (lib_.has_grouped()) {
    if (const auto cut = grouped_cut(g_, node); cut && (!lib_.matches(cut->truth, cut->k).empty() || !lib_.matches(~cut->truth, cut->k).empty())) {
      cuts_.push_back(*cut);
    }
  }
  cut_begin_[node + 1] = static_cast<uint32_t>(cuts_.size());
}

// Delay and area-flow rounds: the best cell per phase, then at most one phase replaced by an inverter on the other.
bool Mapper::select(uint32_t node, Mode mode) {
  const uint32_t v0 = 2 * node, v1 = v0 + 1;
  std::array<Cand, 2> real{best_real(node, 0, mode, req_[v0]), best_real(node, 1, mode, req_[v1])};
  if (!real[0].valid() && !real[1].valid()) {
    return false;
  }
  for (unsigned p = 0; p < 2; ++p) {
    if (real[p].valid()) {
      set_real(v0 + p, real[p]);
    }
  }
  int inverted = -1;
  if (!real[0].valid() || !real[1].valid()) {
    inverted = real[0].valid() ? 1 : 0;
  } else {
    float gain = 0;
    for (unsigned p = 0; p < 2; ++p) {
      const auto v = v0 + p;
      const float inv_arr = real[p ^ 1U].arr + wire_delay(v ^ 1U) + pin_delay(v, inv_, 0);
      const float inv_flow = (static_cast<float>(inv_.area) + real[p ^ 1U].cost) / est_[v];
      float g = 0;
      if (mode == Mode::delay) {
        g = real[p].arr - inv_arr;
      } else if (inv_arr <= req_[v] + kEps) {
        g = real[p].feasible ? real[p].cost - inv_flow : kInf;
      }
      if (g > gain + kEps) {
        gain = g;
        inverted = static_cast<int>(p);
      }
    }
  }
  if (inverted >= 0) {
    set_inverter(v0 + static_cast<uint32_t>(inverted));
  }
  return true;
}

// Exact-area round: the node's two phases leave the cover, the cheapest pair that meets the required times
// re-enters it.
bool Mapper::select_exact(uint32_t node) {
  const uint32_t v0 = 2 * node, v1 = v0 + 1;
  // Take what the node references out of the cover; refs_ of its own two literals keep their outside readers.
  for (const auto v : impl_[v0].kind == Kind::inverter ? std::array<uint32_t, 2>{v0, v1} : std::array<uint32_t, 2>{v1, v0}) {
    if (refs_[v] > 0) {
      for_each_leaf(v, [&](uint32_t leaf) {
        if (--refs_[leaf] == 0) {
          release(leaf);
        }
      });
    }
  }
  const std::array<bool, 2> used{refs_[v0] > 0, refs_[v1] > 0};
  std::array<Cand, 2> real{best_real(node, 0, Mode::exact, req_[v0]), best_real(node, 1, Mode::exact, req_[v1])};
  if (!real[0].valid() && !real[1].valid()) {
    return false;
  }
  const auto inv_area = static_cast<float>(gate_cost(inv_));
  // Option 2: both phases are cells. Option p (0 or 1): phase p is an inverter on the other one.
  int choice = -1;
  float cost = kInf;
  bool meets = false;
  const auto offer = [&](int option, bool feasible, float area) {
    if (choice < 0 || (feasible && !meets) || (feasible == meets && area < cost - kEps)) {
      choice = option;
      cost = area;
      meets = feasible;
    }
  };
  if (real[0].valid() && real[1].valid()) {
    offer(2, real[0].feasible && real[1].feasible, (used[0] ? real[0].cost : 0) + (used[1] ? real[1].cost : 0));
  }
  for (unsigned p = 0; p < 2; ++p) {
    const auto& base = real[p ^ 1U];
    if (!base.valid()) {
      continue;
    }
    const bool feasible = base.feasible && base.arr + wire_delay((v0 + p) ^ 1U) + pin_delay(v0 + p, inv_, 0) <= req_[v0 + p] + kEps;
    offer(static_cast<int>(p), feasible, ((used[0] || used[1]) ? base.cost : 0) + (used[p] ? inv_area : 0));
  }
  for (unsigned p = 0; p < 2; ++p) {
    if (choice == 2 || choice != static_cast<int>(p)) {
      set_real(v0 + p, real[p]);
    }
  }
  if (choice != 2) {
    set_inverter(v0 + static_cast<uint32_t>(choice));
  }
  // Back into the cover: the cells first, then the inverter on one of them.
  for (const auto v : impl_[v0].kind == Kind::inverter ? std::array<uint32_t, 2>{v1, v0} : std::array<uint32_t, 2>{v0, v1}) {
    if (refs_[v] > 0) {
      for_each_leaf(v, [&](uint32_t leaf) {
        if (refs_[leaf]++ == 0) {
          acquire(leaf);
        }
      });
    }
  }
  return true;
}

// The cover the current choices imply: reference counts from the outputs and required times back from them.
void Mapper::cover() {
  std::fill(refs_.begin(), refs_.end(), 0U);
  for (const auto out : g_.outputs) {
    if (driven(out) && refs_[out]++ == 0) {
      acquire(out);
    }
  }
  std::fill(req_.begin(), req_.end(), kInf);
  // The first cover is the fastest one and fixes the required time of every output for the rounds after it. A
  // target it misses (or no target) becomes what it reached: the worst miss is added to every output.
  if (out_req_.empty()) {
    for (const auto root : opt_.critical_roots) {
      root_limits_.push_back(arr_.at(root));
    }
    const auto wanted = [&](size_t i) { return opt_.required.empty() ? static_cast<float>(opt_.target) : static_cast<float>(opt_.required[i]); };
    float miss = 0;
    for (size_t i = 0; i < g_.outputs.size(); ++i) {
      if (driven(g_.outputs[i])) {
        miss = std::max(miss, arr_[g_.outputs[i]] - wanted(i));
      }
    }
    out_req_.resize(g_.outputs.size());
    for (size_t i = 0; i < g_.outputs.size(); ++i) {
      out_req_[i] = wanted(i) + miss;
    }
  }
  for (size_t i = 0; i < g_.outputs.size(); ++i) {
    if (const auto out = g_.outputs[i]; driven(out)) {
      req_[out] = std::min(req_[out], out_req_[i]);
    }
  }
  for (size_t i = 0; i < root_limits_.size(); ++i) {
    const auto root = opt_.critical_roots[i];
    req_[root] = std::min(req_[root], root_limits_[i]);
  }
  for (auto node = static_cast<uint32_t>(g_.nodes.size()); node-- > 1;) {
    const uint32_t v0 = 2 * node, v1 = v0 + 1;
    for (const auto v : impl_[v0].kind == Kind::inverter ? std::array<uint32_t, 2>{v0, v1} : std::array<uint32_t, 2>{v1, v0}) {
      if (refs_[v] == 0) {
        continue;
      }
      const auto& impl = impl_[v];
      if (impl.kind == Kind::inverter) {
        req_[v ^ 1U] = std::min(req_[v ^ 1U], req_[v] - wire_delay(v ^ 1U) - pin_delay(v, inv_, 0));
      } else if (impl.kind == Kind::gate) {
        const auto& cut = cuts_[impl.cut];
        const auto& gate = lib_.gate(impl.match->gate);
        for (unsigned i = 0; i < cut.k; ++i) {
          const auto leaf = leaf_lit(cut, *impl.match, i);
          req_[leaf] = std::min(req_[leaf], req_[v] - wire_delay(leaf) - pin_delay(v, gate, impl.match->leaf_pin[i]));
        }
      }
    }
  }
}

void Mapper::emit(Map_result& result) const {
  using Cells = synth::Cell_netlist;
  auto& out = result.netlist;
  std::vector<uint32_t> signal(impl_.size(), Cells::kNone);
  const auto inputs = g_.sources.size() - g_.latches;
  for (size_t i = 0; i < g_.sources.size(); ++i) {
    const auto sig = static_cast<uint32_t>(out.signals.size());
    if (i < inputs) {
      out.signals.push_back({Cells::Kind::source, static_cast<uint32_t>(i)});
      out.sources.push_back(sig);
    } else {
      out.signals.push_back({Cells::Kind::latch, static_cast<uint32_t>(i - inputs)});
      out.latches.push_back({sig, Cells::kNone, Cells::Init::none});
    }
    signal[2 * g_.sources[i]] = sig;
  }
  const auto add_cell = [&](uint32_t type, std::vector<uint32_t> fanins, uint32_t root) {
    Cells::Cell cell;
    cell.type = type;
    cell.fanins = std::move(fanins);
    cell.output = static_cast<uint32_t>(out.signals.size());
    out.signals.push_back({Cells::Kind::cell, static_cast<uint32_t>(out.cells.size())});
    out.cells.push_back(std::move(cell));
    result.roots.push_back(root);
    return out.cells.back().output;
  };
  for (uint32_t node = 1; node < g_.nodes.size(); ++node) {
    const uint32_t v0 = 2 * node;
    for (const auto v : impl_[v0].kind == Kind::inverter ? std::array<uint32_t, 2>{v0 + 1, v0} : std::array<uint32_t, 2>{v0, v0 + 1}) {
      if (refs_[v] == 0) {
        continue;
      }
      const auto& impl = impl_[v];
      if (impl.kind == Kind::inverter) {
        signal[v] = add_cell(lib_.inverter(), {signal[v ^ 1U]}, v);
        ++result.stats.inverters;
      } else if (impl.kind == Kind::gate) {
        const auto& cut = cuts_[impl.cut];
        std::vector<uint32_t> fanins(cut.k);
        for (unsigned i = 0; i < cut.k; ++i) {
          fanins[impl.match->leaf_pin[i]] = signal[leaf_lit(cut, *impl.match, i)];
        }
        signal[v] = add_cell(impl.match->gate, std::move(fanins), v);
      }
    }
  }
  std::array<uint32_t, 2> constant{Cells::kNone, Cells::kNone};
  const auto resolve = [&](uint32_t lit) {
    if (lit == Subject::kUndriven) {
      return Cells::kNone;
    }
    if (lit > 1) {
      return signal[lit];
    }
    if (constant[lit] == Cells::kNone) {
      constant[lit] = add_cell(lib_.constant(lit == 1), {}, Map_result::kNoRoot);
    }
    return constant[lit];
  };
  const auto outputs = g_.outputs.size() - g_.latches;
  for (size_t i = 0; i < g_.outputs.size(); ++i) {
    const auto sig = resolve(g_.outputs[i]);
    if (i < outputs) {
      out.outputs.push_back(sig);
    } else {
      out.latches[i - outputs].d = sig;
    }
  }
}

// A balanced tree of the library buffer under every net with more cell readers than the cap.
uint32_t buffer_fanout(synth::Cell_netlist& net, const Match_library& lib, uint32_t max_fanout) {
  if (max_fanout < 2 || !lib.buffer()) {
    return 0;
  }
  struct Sink {
    uint32_t cell, pin;
  };
  std::vector<std::vector<Sink>> sinks(net.signals.size());
  for (uint32_t c = 0; c < net.cells.size(); ++c) {
    for (uint32_t p = 0; p < net.cells[c].fanins.size(); ++p) {
      if (const auto s = net.cells[c].fanins[p]; s != synth::Cell_netlist::kNone) {
        sinks[s].push_back({c, p});
      }
    }
  }
  uint32_t added = 0;
  const auto buffer = *lib.buffer();
  for (uint32_t s = 0, original = static_cast<uint32_t>(sinks.size()); s < original; ++s) {
    auto level = std::move(sinks[s]);
    while (level.size() > max_fanout) {
      std::vector<Sink> next;
      for (size_t at = 0; at < level.size(); at += max_fanout) {
        synth::Cell_netlist::Cell cell;
        cell.type = buffer;
        cell.fanins = {s};
        cell.output = static_cast<uint32_t>(net.signals.size());
        const auto id = static_cast<uint32_t>(net.cells.size());
        net.signals.push_back({synth::Cell_netlist::Kind::cell, id});
        for (size_t i = at; i < std::min(level.size(), at + max_fanout); ++i) {
          net.cells[level[i].cell].fanins[level[i].pin] = cell.output;
        }
        net.cells.push_back(std::move(cell));
        next.push_back({id, 0});
        ++added;
      }
      level = std::move(next);
    }
  }
  return added;
}

Map_result Mapper::run() {
  Map_result result;
  const auto nodes = g_.nodes.size();
  if (std::ranges::any_of(opt_.critical_roots, [nodes](uint32_t root) { return root / 2 >= nodes; }) || g_.sources.size() < g_.latches
      || g_.outputs.size() < g_.latches || (!opt_.arrival.empty() && opt_.arrival.size() != g_.sources.size())
      || (!opt_.input_slew_ps.empty() && opt_.input_slew_ps.size() != g_.sources.size())
      || (!opt_.required.empty() && opt_.required.size() != g_.outputs.size())) {
    result.reason = "the subject graph and the mapping options disagree on the boundary";
    return result;
  }
  cut_begin_.assign(nodes + 1, 0);
  impl_.assign(2 * nodes, {});
  arr_.assign(2 * nodes, 0);
  flow_.assign(2 * nodes, 0);
  req_.assign(2 * nodes, kInf);
  est_.assign(2 * nodes, 0);
  refs_.assign(2 * nodes, 0);
  // The first reference estimate is the fanout in the subject graph, for both phases.
  for (uint32_t node = 1; node < nodes; ++node) {
    const auto& n = g_.nodes[node];
    if (n.kind == Subject::Kind::and2 || n.kind == Subject::Kind::xor2) {
      for (const auto lit : n.in) {
        if (lit >> 1U >= node || lit < 2) {
          result.reason = "the subject graph is not in topological order";
          return result;
        }
        est_[lit & ~1U] += 1;
      }
    }
  }
  for (const auto out : g_.outputs) {
    if (out == Subject::kUndriven) {
      continue;
    }
    if (out >> 1U >= nodes) {
      result.reason = "an output of the subject graph names no node";
      return result;
    }
    est_[out & ~1U] += 1;
  }
  for (uint32_t node = 0; node < nodes; ++node) {
    est_[2 * node] = std::max(1.0F, est_[2 * node]);
    est_[2 * node + 1] = est_[2 * node];
  }
  for (size_t i = 0; i < g_.sources.size(); ++i) {
    const auto v = 2 * g_.sources[i];
    impl_[v] = {Kind::source, kNone, nullptr};
    arr_[v] = opt_.arrival.empty() ? 0.0F : static_cast<float>(opt_.arrival[i]);
    set_inverter(v + 1);
  }
  const auto is_gate = [&](uint32_t node) { return g_.nodes[node].kind == Subject::Kind::and2 || g_.nodes[node].kind == Subject::Kind::xor2; };
  const auto refused = [&] {
    result.refused = true;
    result.reason = "the caller refused the mapping";
    return result;
  };
  const auto unmapped = [&](uint32_t node) {
    result.reason = "no library cell covers node " + std::to_string(node);
    return result;
  };
  // --- delay round, with the cuts ---
  for (uint32_t node = 1; node < nodes; ++node) {
    cut_begin_[node + 1] = cut_begin_[node];
    if (!is_gate(node)) {
      continue;
    }
    if (!admitted(node)) {
      return refused();
    }
    enumerate(node, Mode::delay, {});
    if (!select(node, Mode::delay)) {
      return unmapped(node);
    }
  }
  result.stats.cuts = cuts_.size();
  cover();
  // --- area recovery under the required times of the cover before it ---
  for (uint32_t round = 0; round < opt_.flow_rounds + opt_.exact_rounds; ++round) {
    const bool exact = round >= opt_.flow_rounds;
    if (!exact) {
      for (size_t v = 2; v < est_.size(); ++v) {
        est_[v] = std::max(1.0F, (est_[v] + 2.0F * static_cast<float>(refs_[v])) / 3.0F);
      }
      for (const auto source : g_.sources) {
        set_inverter(2 * source + 1);
      }
      // The cuts are rebuilt for area, node by node: a node reads the new cuts of its fanins, and until it is
      // reached its phases still name cuts of the round before.
      previous_.swap(cuts_);
      cuts_.clear();
    }
    for (uint32_t node = 1; node < nodes; ++node) {
      if (!exact) {
        cut_begin_[node + 1] = cut_begin_[node];
      }
      if (!is_gate(node)) {
        continue;
      }
      if (!admitted(node)) {
        return refused();
      }
      if (!exact) {
        std::array<Cut, 2> held;
        size_t count = 0;
        for (unsigned phase = 0; phase < 2; ++phase) {
          if (const auto& impl = impl_[2 * node + phase]; impl.kind == Kind::gate) {
            held[count++] = previous_[impl.cut];
          }
        }
        enumerate(node, Mode::flow, std::span<const Cut>(held.data(), count));
      }
      if (!(exact ? select_exact(node) : select(node, Mode::flow))) {
        return unmapped(node);
      }
    }
    cover();
  }
  emit(result);
  if (opt_.peephole) {
    Peephole_options rewrite;
    rewrite.target = opt_.target;
    rewrite.arrival = opt_.arrival;
    rewrite.input_slew_ps = opt_.input_slew_ps;
    rewrite.required = opt_.required;
    rewrite.output_load_ff = opt_.output_load_ff;
    result.stats.peephole = peephole(result.netlist, result.roots, lib_, rewrite);
    if (result.stats.peephole.rewrites() > 0) {
      result.stats.inverters = 0;
      for (const auto& cell : result.netlist.cells) {
        result.stats.inverters += cell.type == lib_.inverter() ? 1 : 0;
      }
    }
  }
  result.stats.buffers = buffer_fanout(result.netlist, lib_, opt_.max_fanout);
  result.roots.resize(result.netlist.cells.size(), Map_result::kNoRoot);  // the buffers of a tree realize no node
  // The measured wire of a literal loads the cell that realizes it now.
  std::vector<double> wire;
  if (!opt_.wire_ff.empty() || opt_.wire_default_ff > 0) {
    wire.assign(result.netlist.cells.size(), 0.0);
    for (size_t c = 0; c < wire.size(); ++c) {
      const auto root = result.roots[c];
      wire[c] = wire_load(root);
      result.stats.wired += wire[c] > 0 ? 1 : 0;
    }
  }
  if (opt_.size && (opt_.target > 0 || !opt_.required.empty())) {
    Size_options sizing;
    sizing.wire_ff = wire;
    sizing.target = opt_.target;
    sizing.arrival = opt_.arrival;
    sizing.input_slew_ps = opt_.input_slew_ps;
    sizing.required = opt_.required;
    sizing.output_load_ff = opt_.output_load_ff;
    sizing.admit = opt_.admit;
    const auto sized = size_netlist(result.netlist, lib_, sizing);
    if (sized.refused) {
      return refused();
    }
    result.stats.upsized = sized.upsized;
    result.stats.downsized = sized.downsized;
    result.stats.swapped = sized.swapped;
  }
  result.stats.gates = static_cast<uint32_t>(result.netlist.cells.size());
  for (const auto& cell : result.netlist.cells) {
    result.stats.area += lib_.cells().type(cell.type).area;
    if (cell.fanins.empty()) {
      --result.stats.gates;  // a constant is no cell
    }
  }
  const auto timing = time_netlist(result.netlist, lib_, opt_.arrival, opt_.output_load_ff, opt_.input_slew_ps, wire);
  result.stats.delay = timing.delay;
  result.stats.depth = timing.depth;
  result.stats.worst_output = timing.worst_output;
  result.ok = true;
  return result;
}

}  // namespace

Map_result map(const Subject& subject, const Match_library& library, const Map_options& options) { return Mapper(subject, library, options).run(); }

Netlist_timing time_netlist(const synth::Cell_netlist& net, const Match_library& lib, std::span<const double> arrival, std::span<const double> output_load_ff,
                            std::span<const double> input_slew_ps, std::span<const double> wire_ff) {
  using Cells = synth::Cell_netlist;
  Netlist_timing timing;
  const auto signals = net.signals.size();
  std::vector<double> load(signals, 0), arr(signals, 0), slew(signals, lib.reference_slew_ps());
  std::vector<uint32_t> depth(signals, 0), pending(net.cells.size(), 0);
  std::vector<std::vector<uint32_t>> readers(signals);
  for (uint32_t c = 0; c < net.cells.size(); ++c) {
    const auto& cell = net.cells[c];
    if (c < wire_ff.size()) {
      load[cell.output] += wire_ff[c];
    }
    for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
      const auto s = cell.fanins[p];
      if (s == Cells::kNone) {
        continue;
      }
      load[s] += lib.gate(cell.type).cap[p];
      if (net.signals[s].kind == Cells::Kind::cell) {
        ++pending[c];
        readers[s].push_back(c);
      }
    }
  }
  size_t boundary = 0;
  const auto outside = [&](uint32_t s) {
    const auto at = boundary++;
    if (s != Cells::kNone) {
      load[s] += at < output_load_ff.size() ? output_load_ff[at] : lib.reference_load_ff();
    }
  };
  for (const auto s : net.outputs) {
    outside(s);
  }
  for (const auto& latch : net.latches) {
    outside(latch.d);
  }
  for (size_t i = 0; i < input_slew_ps.size() && i < net.sources.size() + net.latches.size(); ++i) {
    const auto signal = i < net.sources.size() ? net.sources[i] : net.latches[i - net.sources.size()].q;
    slew[signal] = input_slew_ps[i];
  }
  for (size_t i = 0; i < net.sources.size() && i < arrival.size(); ++i) {
    arr[net.sources[i]] = arrival[i];
  }
  for (size_t i = 0; i < net.latches.size() && net.sources.size() + i < arrival.size(); ++i) {
    arr[net.latches[i].q] = arrival[net.sources.size() + i];
  }
  std::vector<uint32_t> ready;
  for (uint32_t c = 0; c < net.cells.size(); ++c) {
    if (pending[c] == 0) {
      ready.push_back(c);
    }
  }
  while (!ready.empty()) {
    const auto c = ready.back();
    ready.pop_back();
    const auto& cell = net.cells[c];
    const auto out = cell.output;
    if (!cell.fanins.empty()) {
      const auto& gate = lib.gate(cell.type);
      double a = 0, s = 0;
      uint32_t d = 0;
      for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
        const auto in = cell.fanins[p];
        if (in == Cells::kNone) {
          continue;
        }
        double delay = 1, out_slew = 0;
        if (lib.timed()) {
          liberty::timing::Query query;
          query.input_slew_ps = slew[in];
          query.output_load_ff = load[out];
          delay = gate.arcs[p].delay.empty() ? gate.delay[p] : 0;
          for (const auto& table : gate.arcs[p].delay) {
            delay = std::max(delay, table.lookup(query));
          }
          for (const auto& table : gate.arcs[p].slew) {
            out_slew = std::max(out_slew, table.lookup(query));
          }
        }
        a = std::max(a, arr[in] + delay);
        s = std::max(s, out_slew);
        d = std::max(d, depth[in] + 1);
      }
      arr[out] = a;
      slew[out] = lib.timed() && s > 0 ? s : lib.reference_slew_ps();
      depth[out] = d;
    }
    for (const auto reader : readers[out]) {
      if (--pending[reader] == 0) {
        ready.push_back(reader);
      }
    }
  }
  const auto at = [&](uint32_t s) { return s == Cells::kNone ? 0.0 : arr[s]; };
  for (size_t i = 0; i < net.outputs.size(); ++i) {
    timing.arrival.push_back(at(net.outputs[i]));
    if (net.outputs[i] != Cells::kNone) {
      timing.depth = std::max(timing.depth, depth[net.outputs[i]]);
      if (timing.worst_output < 0 || timing.arrival.back() > timing.delay) {
        timing.delay = timing.arrival.back();
        timing.worst_output = static_cast<int>(i);
      }
    }
  }
  for (const auto& latch : net.latches) {
    timing.arrival.push_back(at(latch.d));
    timing.delay = std::max(timing.delay, timing.arrival.back());
    if (latch.d != Cells::kNone) {
      timing.depth = std::max(timing.depth, depth[latch.d]);
    }
  }
  return timing;
}

}  // namespace livehd::tmap
