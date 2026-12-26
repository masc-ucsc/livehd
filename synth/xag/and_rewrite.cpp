// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "and_rewrite.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <utility>

#include "and_table.hpp"
#include "live_logic.hpp"
#include "sop_factor.hpp"
#include "xag_balance.hpp"

namespace livehd::xag {
namespace {

constexpr Gate_price one_per_and{1, 3};

// The function of a node over at most four others, sorted by id.
struct Cut {
  std::array<Id, 4> leaves{};
  uint16_t function = 0;
  uint8_t size = 0;
  uint32_t signature = 0;  // a bit per leaf id modulo 32

  [[nodiscard]] std::span<const Id> inputs() const { return {leaves.data(), size}; }
  // Every leaf is one of `other`.
  [[nodiscard]] bool within(const Cut& other) const {
    return size <= other.size && (signature & ~other.signature) == 0 && std::ranges::includes(other.inputs(), inputs());
  }
};

constexpr uint16_t swap_inputs(uint16_t f, uint32_t low, uint32_t high) {
  const auto moving = static_cast<uint32_t>(And_table::variable[low] & ~And_table::variable[high] & 0xFFFFU);
  const auto shift = (1U << high) - (1U << low);
  return static_cast<uint16_t>((f & ~(moving | (moving << shift))) | ((f & moving) << shift) | ((f >> shift) & moving));
}

constexpr bool reads(uint16_t f, uint32_t input) {
  const auto low = static_cast<uint32_t>(~And_table::variable[input] & 0xFFFFU);
  return ((f >> (1U << input)) & low) != (f & low);
}

// The cut of an AND of two nodes, from a cut of each. Nothing when it needs more than four leaves.
std::optional<Cut> merge(const Cut& a, bool not_a, const Cut& b, bool not_b) {
  if (std::popcount(a.signature | b.signature) > 4) {
    return std::nullopt;
  }
  Cut out;
  std::array<uint32_t, 4> at_a{}, at_b{};
  for (uint32_t i = 0, j = 0; i < a.size || j < b.size;) {
    if (out.size == 4) {
      return std::nullopt;
    }
    const auto x = i < a.size ? a.leaves[i] : ~Id{0}, y = j < b.size ? b.leaves[j] : ~Id{0};
    if (x <= y) {
      at_a[i++] = out.size;
    }
    if (y <= x) {
      at_b[j++] = out.size;
    }
    out.leaves[out.size++] = std::min(x, y);
  }
  const auto lift = [](uint16_t f, uint32_t inputs, const std::array<uint32_t, 4>& at) {
    for (auto i = inputs; i-- > 0;) {
      f = at[i] != i ? swap_inputs(f, i, at[i]) : f;
    }
    return f;
  };
  const auto fa = lift(a.function, a.size, at_a), fb = lift(b.function, b.size, at_b);
  out.function = static_cast<uint16_t>((not_a ? ~fa : fa) & (not_b ? ~fb : fb));
  // An input that the function ignores is no leaf.
  for (uint32_t i = out.size; i-- > 0;) {
    if (!reads(out.function, i)) {
      for (auto j = i; j + 1 < out.size; ++j) {
        out.function = swap_inputs(out.function, j, j + 1);
        out.leaves[j] = out.leaves[j + 1];
      }
      out.leaves[--out.size] = 0;
    }
  }
  for (const auto leaf : out.inputs()) {
    out.signature |= 1U << (leaf % 32);
  }
  return out;
}

enum class Move : uint8_t { cuts, cones };
enum class Depth : uint8_t {
  any,
  gates,    // no gate gets deeper than it is
  outputs,  // no output does
};

// One pass. The graph is rebuilt level by level, and every new gate can be replaced right away. A gate can only share
// what is there. So all the gates of a level come first, whatever output they belong to, and then the search for each.
class Pass {
public:
  Pass(const Residual_network& network, Depth depth, const Rewrite_options& options, Residual_report& report, Budget& work, Move move, bool equal)
      : source_(network), depth_(depth), o_(options), r_(report), total_(work), move_(move), equal_(equal), ledger_(g_, one_per_and, report.reference_visits) {}

  std::optional<Residual_network> run() {
    const auto& from = source_.graph;
    auto plan = live_logic(from, source_.outputs, one_per_and, total_);
    // The rebuild and the copy at the end are paid here, so that a search that ends early still leaves its result.
    if (!plan || !total_.spend(16 * from.size() + source_.outputs.size())) {
      return std::nullopt;
    }
    Budget rebuild{unlimited_work};
    auto search = total_.slice(o_.sweep_work);
    std::vector<Xsignal> map(from.size());
    const auto translated = [&](Xsignal s) { return s.inverted ? ~map[s.id] : map[s.id]; };
    ledger_.change(0, static_cast<int64_t>(plan->references[0]), rebuild);
    for (Id id = 1; id < from.size(); ++id) {
      if (const auto& n = from.node(id); n.kind == Xag::Kind::source) {
        map[id] = g_.input(from.input_names()[n.source_index], n.level);
        ledger_.change(map[id].id, static_cast<int64_t>(plan->references[id]), rebuild);
      }
    }
    const auto level = [&](Id id) { return from.node(id).level; };
    // The level that each gate may reach.
    std::vector<uint32_t> latest(depth_ == Depth::outputs ? from.size() : 0, kAnyLevel);
    if (depth_ == Depth::outputs) {
      for (const auto output : source_.outputs) {
        latest[output.id] = level(output.id);
      }
      for (auto id = latest.size(); id-- > 1;) {
        if (const auto& n = from.node(static_cast<Id>(id)); n.kind == Xag::Kind::and_gate && latest[id] != kAnyLevel) {
          for (const auto in : n.inputs) {
            latest[in.id] = std::min(latest[in.id], latest[id] - 1);
          }
        }
      }
    }
    std::ranges::stable_sort(plan->order, {}, level);
    bool searching = true;
    for (auto first = plan->order.begin(); first != plan->order.end();) {
      const auto last = std::find_if(first, plan->order.end(), [&](Id id) { return level(id) != level(*first); });
      for (const auto id : std::span(first, last)) {
        const auto& n = from.node(id);
        const auto a = translated(n.inputs[0]), b = translated(n.inputs[1]);
        map[id] = g_.land(a, b);
        ledger_.change(map[id].id, static_cast<int64_t>(plan->references[id]), rebuild);
        ledger_.change(a.id, -1, rebuild);
        ledger_.change(b.id, -1, rebuild);
      }
      for (const auto id : std::span(first, last)) {
        chosen_ = map[id];
        anchors_ = static_cast<int64_t>(plan->references[id]);
        latest_ = depth_ == Depth::any ? kAnyLevel : depth_ == Depth::gates ? level(id) : latest[id];
        if (!searching || g_.node(chosen_.id).kind != Xag::Kind::and_gate) {
          continue;
        }
        auto window = search.slice(o_.node_work);
        const bool rest = window.remaining < o_.node_work;  // all that the pass has left
        move_ == Move::cuts ? try_cuts(window) : try_cones(window);
        search.absorb(window);
        if (search.resource_exhausted) {
          total_.absorb(search);
          return std::nullopt;
        }
        if (window.exhausted) {
          note(rest ? "rewrite pass work" : "rewrite node work");
        }
        if (g_.size() >= o_.max_nodes) {
          note("rewrite node limit");
        }
        searching = g_.size() < o_.max_nodes && !(window.exhausted && rest);
        map[id] = chosen_;
      }
      first = last;
    }
    total_.absorb(search);
    std::vector<Xsignal> outputs;
    for (const auto output : source_.outputs) {
      outputs.push_back(translated(output));
    }
    return compact(g_, outputs, one_per_and, rebuild);
  }

private:
  static constexpr uint32_t kAnyLevel = ~0U;
  const Residual_network& source_;
  const Depth depth_;
  const Rewrite_options& o_;
  Residual_report& r_;
  Budget& total_;
  const Move move_;
  const bool equal_;  // take another structure of the same size too
  Xag g_;
  Ledger ledger_;
  Xsignal chosen_;       // what stands for the node of this step
  int64_t anchors_ = 0;  // its readers that are not rebuilt yet
  uint32_t latest_ = kAnyLevel;  // the level it may reach

  void note(const char* limit) {
    r_.exhausted = true;
    if (std::ranges::find(r_.limits, limit) == r_.limits.end()) {
      r_.limits.emplace_back(limit);
    }
  }

  // With other readers the gate stays, whatever stands for this node.
  bool removable() const { return ledger_.count(chosen_.id) == static_cast<uint64_t>(anchors_); }

  // Keeps `candidate` when the graph with it has fewer live gates, or as many and either `equal_` or a lower level.
  bool consider(Xsignal candidate, Budget& work) {
    ++r_.candidates;
    if (candidate == chosen_ || g_.node(candidate.id).level > latest_) {
      return false;
    }
    ledger_.begin();
    const auto before = ledger_.cost;
    if (!ledger_.change(candidate.id, anchors_, work) || !ledger_.change(chosen_.id, -anchors_, work) || ledger_.cost > before
        || (ledger_.cost == before && !equal_ && g_.node(candidate.id).level >= g_.node(chosen_.id).level)) {
      ++r_.cost_rejections;
      ledger_.rollback();
      return false;
    }
    chosen_ = candidate;
    ++(move_ == Move::cuts ? r_.rewrite_wins : r_.factor_wins);
    return true;
  }

  // The gates that only the node of this step reads, down to `leaves`. They stay free until the caller rolls back.
  std::optional<uint32_t> release(std::span<const Id> leaves, Budget& work) {
    ledger_.begin();
    for (const auto leaf : leaves) {
      if (!ledger_.change(leaf, 1, work)) {
        return std::nullopt;
      }
    }
    const auto before = ledger_.cost;
    if (!ledger_.change(chosen_.id, -anchors_, work)) {
      return std::nullopt;
    }
    return static_cast<uint32_t>(before - ledger_.cost);
  }

  // --- four-input cuts

  struct List {
    size_t first = 0, size = 0;
  };
  std::vector<List> lists_;  // by node; empty: not made yet
  std::vector<Cut> pool_, merged_;

  std::span<const Cut> made(Id id) const { return {pool_.data() + lists_[id].first, lists_[id].size}; }

  // The cuts of a node, the node alone last. They stay valid: the gates below a node never change.
  std::span<const Cut> cuts_of(Id id, Budget& work) {
    if (lists_.size() < g_.size()) {
      lists_.resize(g_.size() + g_.size() / 2);
    }
    if (lists_[id].size != 0) {
      return made(id);
    }
    const auto n = g_.node(id);
    const auto gate = n.kind == Xag::Kind::and_gate;
    if (gate) {
      cuts_of(n.inputs[0].id, work);
      cuts_of(n.inputs[1].id, work);
    }
    merged_.clear();
    if (gate) {
      const auto left = made(n.inputs[0].id), right = made(n.inputs[1].id);
      work.spend(left.size() * right.size());
      for (const auto& a : left) {
        for (const auto& b : right) {
          if (const auto cut = merge(a, n.inputs[0].inverted, b, n.inputs[1].inverted);
              cut && std::ranges::none_of(merged_, [&](const Cut& other) { return other.within(*cut); })) {
            std::erase_if(merged_, [&](const Cut& other) { return cut->within(other); });
            merged_.push_back(*cut);
          }
        }
      }
      if (merged_.size() > o_.cuts) {
        // A leaf with many readers stays anyway, and few leaves leave more to save.
        const auto value = [&](const Cut& cut) {
          uint64_t sum = 3 * (4 - cut.size);
          for (const auto leaf : cut.inputs()) {
            sum += std::min<uint64_t>(ledger_.count(leaf), 100);
          }
          return sum;
        };
        std::ranges::stable_sort(merged_, std::ranges::greater{}, value);
        merged_.resize(o_.cuts);
      }
    }
    merged_.push_back({{id}, And_table::variable[0], 1, 1U << (id % 32)});
    lists_[id] = {pool_.size(), merged_.size()};
    pool_.insert(pool_.end(), merged_.begin(), merged_.end());
    return made(id);
  }

  // The cheapest way to build a function over the leaves of a cut, with the gates that the graph has.
  struct Plan {
    uint32_t stamp = 0;
    uint32_t cost = 0;   // new gates, and free ones that come back
    bool there = false;  // `signal` has the function
    uint8_t split = 0;   // else the split of the table
    uint32_t level = 0;
    Xsignal signal;
  };
  std::vector<Plan> plans_ = std::vector<Plan>(1U << 15U);  // by normal function / 2
  uint32_t stamp_ = 0;

  // Free gates below `id`, up to `limit`. One that two others read counts twice.
  uint32_t returning(Id id, uint32_t limit) const {
    const auto& n = g_.node(id);
    if (ledger_.count(id) != 0 || n.kind != Xag::Kind::and_gate || limit == 0) {
      return 0;
    }
    auto sum = 1 + returning(n.inputs[0].id, limit - 1);
    if (sum < limit) {
      sum += returning(n.inputs[1].id, limit - sum);
    }
    return sum;
  }

  // The AND of two signals that exist, or their XOR built with ANDs.
  std::optional<Xsignal> find(const And_table::Split& split, Xsignal a, Xsignal b) const {
    if (!split.exclusive) {
      return g_.find_and(a, b);
    }
    for (const bool equal : {true, false}) {
      const auto p = g_.find_and(a, equal ? b : ~b), q = g_.find_and(~a, equal ? ~b : b);
      if (p && q) {
        if (const auto top = g_.find_and(~*p, ~*q)) {
          return equal ? *top : ~*top;
        }
      }
    }
    return std::nullopt;
  }

  // Live gates that an XOR of two signals can start from.
  uint32_t shared(Xsignal a, Xsignal b) const {
    const auto live = [&](Xsignal x, Xsignal y) {
      const auto gate = g_.find_and(x, y);
      return static_cast<uint32_t>(gate && ledger_.count(gate->id) != 0);
    };
    return std::max(live(a, b) + live(~a, ~b), live(a, ~b) + live(~a, b));
  }

  // `f` is normal. `top`: the function of the node itself. An equal pass looks for another structure than the node's.
  const Plan& plan(uint16_t f, std::span<const Id> leaves, uint32_t limit, bool top, Budget& work) {
    auto& entry = plans_[f >> 1U];
    if (entry.stamp == stamp_) {
      return entry;
    }
    Plan best;
    best.stamp = stamp_;
    best.there = f == 0;
    for (size_t i = 0; i < leaves.size(); ++i) {
      if (f == And_table::variable[i]) {
        best.there = true;
        best.signal = {leaves[i], false};
        best.level = g_.node(leaves[i]).level;
      }
    }
    if (!best.there) {
      best.cost = 1U << 24U;
      const auto splits = And_table::get().splits(f);
      work.spend(1 + splits.size());
      for (size_t i = 0; i < splits.size(); ++i) {
        const auto& s = splits[i];
        const auto a = plan(And_table::normal(s.a), leaves, limit, false, work);
        const auto b = plan(And_table::normal(s.b), leaves, limit, false, work);
        Plan next;
        next.stamp = stamp_;
        next.split = static_cast<uint8_t>(i);
        next.cost = a.cost + b.cost + (s.exclusive ? 3 : 1);
        next.level = std::max(a.level, b.level) + (s.exclusive ? 2 : 1);
        if (a.there && b.there) {
          const auto x = (s.a & 1U) != 0 ? ~a.signal : a.signal, y = (s.b & 1U) != 0 ? ~b.signal : b.signal;
          if (const auto gate = find(s, x, y)) {
            if (top && equal_ && gate->id == chosen_.id) {
              continue;
            }
            next.there = true;
            next.signal = (s.value() & 1U) != 0 ? ~*gate : *gate;
            next.cost = returning(gate->id, limit);
            next.level = g_.node(gate->id).level;
          } else if (s.exclusive) {
            next.cost -= shared(x, y);
          }
        }
        if (top && next.level > latest_ && best.cost < (1U << 24U)) {
          continue;
        }
        if (next.cost < best.cost || (top && best.level > latest_ && next.level <= latest_) || (next.cost == best.cost && (equal_ ? best.there && !next.there : !best.there && next.there))) {
          best = next;
        }
      }
    }
    entry = best;
    return entry;
  }

  Xsignal build(uint16_t f) {
    const auto& p = plans_[f >> 1U];
    if (p.there) {
      return p.signal;
    }
    const auto s = And_table::get().splits(f)[p.split];
    const auto part = [&](uint16_t x) { return (x & 1U) != 0 ? ~build(And_table::normal(x)) : build(x); };
    const auto a = part(s.a), b = part(s.b);
    Xsignal out;
    if (!s.exclusive) {
      out = g_.land(a, b);
    } else if (g_.find_and(a, b) || g_.find_and(~a, ~b)) {
      out = g_.land(~g_.land(a, b), ~g_.land(~a, ~b));
    } else {
      out = g_.lor(g_.land(a, ~b), g_.land(~a, b));
    }
    return (s.value() & 1U) != 0 ? ~out : out;
  }

  // Builds the structure with the best estimate over all cuts. The estimate counts a part that a structure uses twice as
  // two, so it only ranks: consider() counts the gates.
  void try_cuts(Budget& work) {
    // Made for every gate, so that cuts_of() never has far to go.
    const auto cuts = cuts_of(chosen_.id, work);
    if (!removable()) {
      return;
    }
    ++r_.rewrite_windows;
    std::optional<int64_t> best;
    Xsignal candidate;
    for (const auto& cut : cuts) {
      if (cut.leaves[0] == chosen_.id) {
        continue;
      }
      if (const auto freed = release(cut.inputs(), work); freed && !work.exhausted) {
        ++stamp_;
        const auto f = And_table::normal(cut.function);
        const auto limit = std::min(*freed + 1, 64U);  // no structure of four inputs has that many gates
        const auto& top = plan(f, cut.inputs(), limit, true, work);
        const auto gain = int64_t{*freed} - int64_t{top.cost};
        if (top.level <= latest_ && (!best || gain > *best)) {
          best = gain;
          candidate = (cut.function & 1U) != 0 ? ~build(f) : build(f);
        }
      }
      ledger_.rollback();
    }
    if (best) {
      consider(chosen_.inverted ? ~candidate : candidate, work);
    }
  }

  // --- larger cones

  std::vector<Id> gates_, inputs_, next_;  // of a cone: its gates and what they read from outside, both by id
  std::vector<uint32_t> marks_, slot_;     // by node: the last cone it was in, and a number there
  std::vector<uint64_t> values_;
  uint32_t mark_ = 0;

  void start_cone() {
    marks_.resize(g_.size());
    slot_.resize(g_.size());
    ++mark_;
    gates_.clear();
    inputs_.clear();
  }
  bool in_cone(Id id) const { return marks_[id] == mark_; }
  bool add(Id id) { return std::exchange(marks_[id], mark_) != mark_; }

  // The gates that only the node of this step reads. The ids of a gate's readers are higher than its own, so the ones in
  // the cone are known when its turn comes. False: too large.
  bool private_cone(Budget& work) {
    start_cone();
    next_.assign(1, chosen_.id);
    while (!next_.empty()) {
      std::ranges::pop_heap(next_);
      const auto id = next_.back();
      next_.pop_back();
      const auto& n = g_.node(id);
      if (id == chosen_.id || (n.kind == Xag::Kind::and_gate && slot_[id] == ledger_.count(id))) {
        gates_.push_back(id);
        for (const auto in : n.inputs) {
          if (add(in.id)) {
            slot_[in.id] = 0;
            next_.push_back(in.id);
            std::ranges::push_heap(next_);
          }
          ++slot_[in.id];  // readers in the cone
        }
      } else {
        inputs_.push_back(id);
      }
      if (inputs_.size() > o_.cone_inputs || gates_.size() > o_.cone_nodes || !work.spend()) {
        return false;
      }
    }
    std::ranges::reverse(gates_);
    std::ranges::reverse(inputs_);
    return true;
  }

  // From the node down, always through the input that brings in the fewest others: paths that meet again give many gates
  // over few inputs.
  bool window_cone(Budget& work) {
    start_cone();
    inputs_.assign(1, chosen_.id);
    add(chosen_.id);
    while (gates_.size() < o_.cone_nodes) {
      if (!work.spend(inputs_.size())) {
        return false;
      }
      auto best = inputs_.size();
      size_t fewest = 3;
      for (size_t i = 0; i < inputs_.size(); ++i) {
        const auto& n = g_.node(inputs_[i]);
        if (n.kind != Xag::Kind::and_gate) {
          continue;
        }
        const auto more = static_cast<size_t>(!in_cone(n.inputs[0].id)) + static_cast<size_t>(!in_cone(n.inputs[1].id));
        if (inputs_.size() - 1 + more <= o_.cone_inputs && (more < fewest || (more == fewest && inputs_[i] > inputs_[best]))) {
          best = i;
          fewest = more;
        }
      }
      if (best == inputs_.size()) {
        break;
      }
      const auto id = inputs_[best];
      inputs_.erase(inputs_.begin() + static_cast<ptrdiff_t>(best));
      gates_.push_back(id);
      for (const auto in : g_.node(id).inputs) {
        if (add(in.id)) {
          inputs_.push_back(in.id);
        }
      }
    }
    std::ranges::sort(gates_);
    std::ranges::sort(inputs_);
    return true;
  }

  // The function of the node over the inputs of the cone.
  std::optional<Truth_table> function(Budget& work) {
    Truth_table out(static_cast<uint32_t>(inputs_.size()));
    const auto words = out.words.size();
    if (!work.spend(words * (inputs_.size() + gates_.size()))) {
      return std::nullopt;
    }
    values_.resize(words * (inputs_.size() + gates_.size()));
    uint32_t row = 0;
    for (const auto id : inputs_) {
      for (size_t w = 0; w < words; ++w) {
        values_[row * words + w] = input_word(row, w);
      }
      slot_[id] = row++;
    }
    for (const auto id : gates_) {
      const auto [a, b] = g_.node(id).inputs;
      const auto *x = &values_[slot_[a.id] * words], *y = &values_[slot_[b.id] * words];
      const auto not_x = a.inverted ? ~uint64_t{0} : 0, not_y = b.inverted ? ~uint64_t{0} : 0;
      for (size_t w = 0; w < words; ++w) {
        values_[row * words + w] = (x[w] ^ not_x) & (y[w] ^ not_y);
      }
      slot_[id] = row++;
    }
    const auto* top = &values_[(row - 1) * words];
    for (size_t w = 0; w < words; ++w) {
      out.words[w] = chosen_.inverted ? ~top[w] : top[w];
    }
    if (inputs_.size() < 6) {
      out.words[0] &= (uint64_t{1} << (1U << inputs_.size())) - 1;
    }
    return out;
  }

  bool factor_cone(Budget& work) {
    if (inputs_.size() < 3) {
      return false;
    }
    const auto freed = release(inputs_, work);
    ledger_.rollback();
    const auto table = freed && *freed >= 3 ? function(work) : std::nullopt;
    if (!table) {
      return false;
    }
    ++r_.factor_windows;
    bool better = false;
    for (const bool inverted : {false, true}) {
      if (const auto cover = irredundant_cover(inverted ? table->complement() : *table, o_.cone_cubes, work)) {
        const auto signal = build_factored(g_, *cover, inputs_, [&](Id id) { return ledger_.count(id) != 0; });
        better = consider(inverted ? ~signal : signal, work) || better;
      }
    }
    return better;
  }

  void try_cones(Budget& work) {
    if (removable() && !(private_cone(work) && factor_cone(work)) && window_cone(work)) {
      factor_cone(work);
    }
  }
};

}  // namespace

Residual_result rewrite_ands(const Xag& graph, std::span<const Xsignal> outputs, const Rewrite_options& o, Budget& work) {
  Residual_result result;
  if (o.cuts == 0 || o.cone_inputs < 3 || o.cone_inputs > 12 || o.cone_nodes == 0 || o.cone_cubes == 0 || o.gain_share == 0 || o.max_nodes == 0
      || std::ranges::any_of(outputs, [&](Xsignal s) { return s.id >= graph.size(); })) {
    result.reason = "invalid rewrite request";
    return result;
  }
  result.status = Status::search_exhausted;
  result.reason = "rewrite work budget";
  auto current = [&]() -> std::optional<Residual_network> {
    const auto start = expand_xors(graph, outputs, o.max_nodes, work);
    return start ? compact(start->graph, start->outputs, one_per_and, work) : std::nullopt;
  }();
  if (!current) {
    return result;
  }
  result.report.cost_before = current->estimated_cost;
  const auto keep = [&](std::optional<Residual_network> next) {
    if (next && next->estimated_cost <= current->estimated_cost) {
      current = std::move(next);
    }
    return !work.resource_exhausted;
  };
  const auto round = [&](Depth depth, bool equal) {
    return keep(Pass(*current, depth, o, result.report, work, Move::cuts, equal).run())
           && keep(Pass(*current, depth, o, result.report, work, Move::cones, equal).run());
  };
  const auto fewer_levels = [&] {
    const auto balanced = balance_xag(current->graph, current->outputs, work, o.max_nodes, 128);
    return balanced.status == Status::feasible ? keep(compact(balanced.graph, balanced.outputs, one_per_and, work)) : !work.resource_exhausted;
  };
  // A chain that computes nothing makes an output look deep, and the rest of its logic could become as deep. So such chains
  // go first, while every gate keeps its level.
  auto going = o.keep_depth ? round(Depth::gates, false) && fewer_levels() : round(Depth::any, false);
  for (bool pays = true; going && pays;) {
    const auto before = current->estimated_cost;
    going = round(o.keep_depth ? Depth::outputs : Depth::any, true);
    pays = (before - current->estimated_cost) * o.gain_share > before;
  }
  going = going && fewer_levels();
  if (!going) {
    return result;
  }
  if (work.exhausted) {
    result.report.exhausted = true;
    result.report.limits.emplace_back("rewrite work budget");
  }
  result.report.cost_after = current->estimated_cost;
  result.network = std::move(current);
  result.status = Status::feasible;
  result.reason = "rewritten with the same functions";
  return result;
}

}  // namespace livehd::xag
