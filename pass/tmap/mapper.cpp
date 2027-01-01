// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "mapper.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <ranges>
#include <span>
#include <tuple>
#include <utility>

#include "core/wire_estimate.hpp"
#include "pass/timing/virtual_tree.hpp"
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
  if (!subject.choices.empty()) {
    for (uint32_t node = 1; node < subject.nodes.size(); ++node) {
      if (const auto it = subject.choices.find(node); it != subject.choices.end()) {
        mix(node);
        mix(static_cast<uint32_t>(it->second.size()));
        for (const auto member : it->second) {
          mix(member);
        }
      }
    }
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

// The cuts of a pair of associative levels for one shape of the library, given by its group sizes. A positive subject
// node is an AND. Each negative AND below it is an OR of the complemented inputs. Either level can stop at any node, so
// a part of a longer sum fits too. With `repeat` one pin reads a leaf again: a product of one input fills a group of
// two. The leaves keep their actual phases and pin order, so both the direct and the De Morgan cell see their input
// arrivals.
constexpr size_t kGroupedCuts = 64;  // looked at per node and shape
enum class Grouping { whole, partial, repeat };
void grouped_cuts(const Subject& g, uint32_t node, uint64_t shape, Grouping mode, std::vector<Cut>& out) {
  std::array<unsigned, kMaxGatePins> sizes{};
  unsigned groups = 0;
  for (unsigned shift = 64; shift;) {
    shift -= 4;
    if (const auto size = static_cast<unsigned>(shape >> shift & 15U)) {
      sizes[groups++] = size;
    }
  }
  const auto most = out.size() + kGroupedCuts;
  using Literals = std::array<uint32_t, kMaxGatePins>;
  const auto is_and = [&](uint32_t lit) { return (lit & 1U) == 0 && g.nodes[lit >> 1U].kind == Subject::Kind::and2; };
  // Every way to read the AND of `open[0..n)` as `want` literals: each one stays or splits into its two inputs.
  const auto split = [&](auto&& self, Literals& open, unsigned n, Literals& done, unsigned count, unsigned want, const auto& take) -> void {
    if (out.size() >= most || count + n > want) {
      return;
    }
    if (!n) {
      if (count == want) {
        take();
      }
      return;
    }
    const auto lit = open[n - 1];
    const bool expandable = is_and(lit);
    if (!expandable || mode != Grouping::whole) {
      done[count] = lit;
      self(self, open, n - 1, done, count + 1, want, take);
    }
    if (expandable && count + n < want) {
      const auto& in = g.nodes[lit >> 1U].in;
      open[n - 1] = in[0];
      open[n] = in[1];
      self(self, open, n + 1, done, count, want, take);
    }
    open[n - 1] = lit;  // the caller reads it again, and either call can have used its place
  };
  Literals open{2 * node}, terms{};
  split(split, open, 1, terms, 0, groups, [&] {
    // The terms take the sizes in every order that differs.
    auto order = sizes;
    do {
      Cut cut;
      cut.truth = shape;
      std::array<unsigned, kMaxGatePins> at{};                             // the place of each size in the cut, smallest group first
      const auto fill = [&](auto&& self, unsigned i, bool left) -> void {  // left: the repeated pin has no place yet
        if (i == groups) {
          if (left) {
            return;
          }
          out.push_back(cut);
          return;
        }
        // The first free group of this size.
        unsigned start = 0, slot = 0;
        for (; slot < groups && (sizes[slot] != order[i] || at[slot]); ++slot) {
          start += sizes[slot];
        }
        at[slot] = 1;
        const auto put = [&](const Literals& leaves, unsigned count, bool open_pin) {
          for (unsigned j = 0; j < order[i]; ++j) {
            const auto lit = leaves[std::min(j, count - 1)] ^ 1U;
            cut.neg = static_cast<uint16_t>((cut.neg & ~(1U << (start + j))) | (lit & 1U) << (start + j));
            cut.leaves[start + j] = lit >> 1U;
          }
          self(self, i + 1, open_pin);
        };
        for (const bool again : {false, true}) {
          if (again && (!left || order[i] < 2)) {
            break;
          }
          Literals inner{terms[i] ^ 1U}, leaves{};
          const auto count = order[i] - (again ? 1U : 0U);
          split(split, inner, 1, leaves, 0, count, [&] { put(leaves, count, left && !again); });
        }
        at[slot] = 0;
      };
      for (unsigned i = 0; i < groups; ++i) {
        cut.k = static_cast<uint8_t>(cut.k + sizes[i]);
      }
      fill(fill, 0, mode == Grouping::repeat);
    } while (std::next_permutation(order.begin(), order.begin() + groups));
  });
}

// The wide cuts that need a literal in several groups: a & (bc | de) is abc | ade, two groups that read `a` twice. The
// levels of the subject never show it, because the shared literal sits above the sum. Both polarities of the node are read
// as a sum of products, and a product is distributed over a sum it has as a factor until the groups are enough.
void distributed_cuts(const Subject& g, uint32_t node, std::span<const uint64_t> shapes, std::vector<Cut>& out) {
  constexpr size_t kGroups = 4, kForms = 16;
  struct Product {
    std::array<uint32_t, kMaxGatePins> in{};
    unsigned size = 0;
    bool add(uint32_t lit) {
      for (unsigned i = 0; i < size; ++i) {
        if (in[i] == lit) {
          return true;
        }
      }
      if (size == in.size() || lit <= 1) {
        return false;
      }
      in[size++] = lit;
      return true;
    }
  };
  struct Form {
    std::array<Product, kGroups> products{};
    unsigned count = 0;
  };
  const auto is_and = [&](uint32_t lit) { return (lit & 1U) == 0 && g.nodes[lit >> 1U].kind == Subject::Kind::and2; };
  const auto factors = [&](uint32_t lit, Product& into) {
    // Distinct leaves alone do not bound the walk. Reconvergent ANDs can repeat the same two leaves exponentially.
    // Limit the work for this optional cut even when a product keeps absorbing duplicates.
    constexpr unsigned kExpansions = 2 * kMaxGatePins;
    std::array<uint32_t, kExpansions + 1> pending;
    pending[0] = lit;
    unsigned count = 1, expanded = 0;
    while (count) {
      const auto term = pending[--count];
      if (!is_and(term)) {
        if (!into.add(term)) {
          return false;
        }
      } else {
        if (expanded++ == kExpansions) {
          return false;
        }
        const auto& in = g.nodes[term >> 1U].in;
        pending[count++] = in[1];
        pending[count++] = in[0];
      }
    }
    return true;
  };
  // The product without its factor `at`, times `lit`.
  const auto times = [&](const Product& from, unsigned at, uint32_t lit, Product& into) {
    for (unsigned i = 0; i < from.size; ++i) {
      if (i != at) {
        into.add(from.in[i]);
      }
    }
    return factors(lit, into);
  };
  for (const bool complement : {false, true}) {
    std::vector<Form> forms(1);
    auto& first = forms.front();
    Product terms;
    if (complement) {
      terms.add(2 * node + 1);
    } else if (!factors(2 * node, terms)) {
      continue;
    }
    if (terms.size > kGroups) {
      continue;
    }
    bool fits = true;
    for (unsigned i = 0; i < terms.size && fits; ++i) {
      fits = factors(terms.in[i] ^ 1U, first.products[first.count++]);
    }
    if (!fits) {
      continue;
    }
    for (size_t at = 0; at < forms.size() && forms.size() < kForms; ++at) {
      const auto form = forms[at];
      if (form.count == kGroups) {
        continue;
      }
      for (unsigned p = 0; p < form.count && forms.size() < kForms; ++p) {
        const auto& product = form.products[p];
        for (unsigned f = 0; f < product.size && product.size > 1 && forms.size() < kForms; ++f) {
          if (!is_and(product.in[f] ^ 1U)) {
            continue;
          }
          const auto& sum = g.nodes[product.in[f] >> 1U].in;
          auto next = form;
          next.products[p] = {};
          next.products[next.count] = {};
          if (times(product, f, sum[0] ^ 1U, next.products[p]) && times(product, f, sum[1] ^ 1U, next.products[next.count])) {
            ++next.count;
            forms.push_back(next);
          }
        }
      }
    }
    for (size_t at = 1; at < forms.size(); ++at) {
      auto& form = forms[at];
      std::sort(form.products.begin(), form.products.begin() + form.count, [](const auto& a, const auto& b) { return a.size < b.size; });
      for (const auto shape : shapes) {
        Cut cut;
        cut.truth = complement ? ~shape : shape;
        unsigned groups = 0, pin = 0, spare = 0;
        bool match = true;
        // The groups of a shape go from the smallest to the largest, as the products do.
        for (unsigned k = 16; k-- > 0 && match;) {
          const auto size = static_cast<unsigned>(shape >> (4 * k) & 15U);
          if (!size) {
            continue;
          }
          match = groups < form.count && form.products[groups].size <= size && pin + size <= kMaxGatePins;
          for (unsigned j = 0; j < size && match; ++j) {
            const auto& product = form.products[groups];
            spare += j >= product.size;
            const auto lit = product.in[std::min(j, product.size - 1)] ^ 1U;
            cut.neg = static_cast<uint16_t>(cut.neg | (lit & 1U) << pin);
            cut.leaves[pin++] = lit >> 1U;
          }
          ++groups;
        }
        if (match && groups == form.count && spare <= 1) {
          cut.k = static_cast<uint8_t>(pin);
          out.push_back(cut);
        }
      }
    }
  }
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

// Price selected readers before committing a cover. Only the load at the root
// reaches the driver. The rest of the tree contributes delay but no logic depth.
struct Driver_cost {
  float load, delay;
};

Driver_cost price_tree(const Match_library& lib, uint32_t cap, uint32_t readers, float pins, float wire, const Gate* driver) {
  const Driver_cost direct{pins + wire, 0};
  if (cap < 2 || !lib.buffer() || !lib.timed() || (readers <= cap && (!driver || readers < 3))) {
    return direct;
  }
  constexpr size_t max_levels = 6;
  using timing::fast::Virtual_tree;
  const auto shallow = Virtual_tree::plan(readers, cap, true, 0, max_levels);
  const float slew = lib.reference_slew_ps();
  const auto fits = [](const Gate& gate, double loads, float ff) {
    return (!gate.max_fanout || loads <= *gate.max_fanout) && (!gate.max_capacitance_ff || *gate.max_capacitance_ff <= 0 || ff <= *gate.max_capacitance_ff);
  };
  const auto buffered = [&](const Gate& buffer, const Virtual_tree& tree, bool check) {
    Driver_cost cost{tree.load(0, buffer.cap[0], pins, wire), 0};
    for (size_t stage = 1; stage <= tree.levels; ++stage) {
      const auto ff = tree.load(stage, buffer.cap[0], pins, wire);
      if (check && !fits(buffer, tree.loads(stage), ff)) {
        return Driver_cost{0, kInf};
      }
      cost.delay += buffer.loaded_delay(0, slew, ff);
    }
    return cost;
  };
  // Fixed trees and sources with no local drive arc keep the required topology.
  if (!driver) {
    return buffered(lib.gate(*lib.buffer()), shallow, false);
  }

  // Each tighter fanout ceiling can add a level to the balanced tree. Compare
  // those shapes directly, including the cost of driving their first level.
  const auto path = [&](Driver_cost cost) {
    float worst = 0;
    for (unsigned pin = 0; pin < driver->pins; ++pin) {
      worst = std::max(worst, driver->loaded_delay(pin, slew, cost.load));
    }
    return worst + cost.delay;
  };
  auto best = direct;
  float fastest = readers <= cap && fits(*driver, readers, direct.load) ? path(direct) : kInf;
  const auto consider = [&](Driver_cost cost, double loads) {
    if (cost.delay == kInf || !fits(*driver, loads, cost.load)) {
      return;
    }
    if (const auto delay = path(cost); delay < fastest) {
      best = cost;
      fastest = delay;
    }
  };
  const auto sizes = lib.sizes(*lib.buffer());
  if (readers <= cap) {
    for (const auto id : sizes) {
      const auto& buffer = lib.gate(id);
      if (fits(buffer, readers, direct.load)) {
        consider({buffer.cap[0], buffer.loaded_delay(0, slew, direct.load)}, 1);
      }
    }
  }
  auto tree = shallow;
  for (;;) {
    const auto branches = tree.loads(0);
    for (const auto id : sizes) {
      consider(buffered(lib.gate(id), tree, true), branches);
    }
    if (tree.branch <= 2 || tree.levels == max_levels) {
      // If none fits, retain the mandatory tree estimate for design sizing.
      if (fastest == kInf && readers > cap) {
        return buffered(lib.gate(*lib.buffer()), shallow, false);
      }
      return best;
    }
    tree = Virtual_tree::plan(readers, cap, true, tree.levels + 1, max_levels);
  }
}

class Mapper {
public:
  Mapper(const Subject& subject, const Match_library& library, const Map_options& options)
      : g_(subject), lib_(library), opt_(options), inv_(library.gate(library.inverter())) {
    wire_price_ = options.wire_cost * inv_.area / 100.0;
    for (uint32_t id = 0; id < library.size(); ++id) {
      gate_units_.push_back(std::llround(gate_cost(library.gate(id)) * kAreaUnits));
    }
    inverter_units_ = std::llround(gate_cost(inv_) * kAreaUnits);
    branch_cap_ = options.post_fanout ? options.post_fanout : options.max_fanout;
    if (branch_cap_ >= 2 && library.buffer() && (options.post_fanout || wire_price_)) {
      branch_price_ = (options.post_fanout ? library.buffer_area_bound() : library.gate(*library.buffer()).area) + wire_price_;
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
    uint32_t depth = 0;
    bool feasible = false;
    [[nodiscard]] bool valid() const { return match != nullptr; }
  };
  enum class Mode { delay, flow, exact };

  const Subject& g_;
  const Match_library& lib_;
  const Map_options& opt_;
  const Gate& inv_;

  // A large cover can contain millions of cuts. Block storage avoids
  // reallocating the entire cover and lets flow rounds retire the old
  // blocks in topological order as the new cover grows.
  std::deque<Cut> cuts_, previous_;
  std::vector<uint32_t> cut_begin_;  // per node, size nodes + 1
  std::vector<Impl> impl_;           // per literal
  std::vector<float> arr_, flow_, req_, est_;
  std::vector<uint32_t> refs_;
  std::vector<uint32_t> depth_, depth_limit_;  // per literal, independent of path arrival
  [[nodiscard]] bool protect() const { return opt_.depth_protect || opt_.depth_max; }
  [[nodiscard]] uint32_t limit_at(size_t i) const {
    const auto suffix = i < opt_.downstream_depth.size() ? opt_.downstream_depth[i] : 0;
    return suffix < opt_.depth_max ? opt_.depth_max - suffix : 0;
  }
  [[nodiscard]] uint32_t limit_of(uint32_t v) const { return opt_.depth_max ? depth_limit_[v] : kNone; }
  static uint32_t preceding(uint32_t limit) { return limit == kNone ? kNone : limit == 0 ? 0 : limit - 1; }
  // The delay cover fixes the baseline. A late or very deep output has no slack to spend.
  [[nodiscard]] double bound(size_t i, double arrival, uint32_t depth, double fallback) const {
    if (opt_.depth_max && depth > limit_at(i)) {
      return arrival;
    }
    if (opt_.required.empty() && opt_.target == 0) {
      return fallback;
    }
    const double target = opt_.required.empty() ? opt_.target : opt_.required[i];
    return std::max(arrival, target - (target > 0 && std::isfinite(target) ? opt_.guard * target : 0));
  }
  std::vector<uint32_t> stack_;
  uint64_t exact_steps_ = 0;
  std::vector<Cut> fresh_, left_, right_;  // the candidate cuts of the node being enumerated and of its fanins
  double wire_price_ = 0, branch_price_ = 0;
  uint32_t branch_cap_ = 0;

  // The local timing of a register or a crossing uses proxy launch arcs
  // and loads. Wait for design timing to choose optional trees there.
  [[nodiscard]] bool choose_trees() const { return opt_.virtual_data && opt_.post_fanout >= 2 && !g_.latches && !opt_.crossing_inputs; }

  // Cover trials repeatedly visit the same fanouts. Cache the complete price, including partially filled stages.
  std::vector<double> tree_prices_;
  [[nodiscard]] double tree_area(uint32_t readers, const Gate* driver) {
    if (!branch_price_ || readers < 2) {
      return 0;
    }
    if (readers <= branch_cap_) {
      if (!opt_.virtual_data) {
        return 0;
      }
      // Reserve the entry stage of a potential color crossing. A local driver can also
      // need a tree below the cap if it exceeds its Liberty limit at typical pin load.
      if (!driver) {
        return branch_price_;
      }
      const bool shield
          = (driver->max_fanout && readers > *driver->max_fanout)
            || (driver->max_capacitance_ff && *driver->max_capacitance_ff > 0 && readers * lib_.reference_load_ff() / 4 > *driver->max_capacitance_ff);
      if (!shield) {
        // An inverter used for distribution already pays for one logic cell. Reserve only
        // the strength increment, so changing polarity cannot buy a free fanout stage.
        if (driver == &inv_) {
          const auto largest = lib_.gate(lib_.sizes(lib_.inverter()).back()).area;
          return std::max(largest, lib_.buffer_area_bound()) - inv_.area;
        }
        return 0;
      }
    }
    if (readers >= tree_prices_.size()) {
      tree_prices_.resize(static_cast<size_t>(readers) + 1);
    }
    auto& price = tree_prices_[readers];
    if (!price) {
      size_t count = 0;
      if (opt_.post_fanout) {
        count = timing::fast::Virtual_tree::buffer_budget(readers, branch_cap_);
      } else {
        // buffer_fanout packs whole groups at the cap, including the final partial group.
        for (auto loads = readers; loads > branch_cap_;) {
          loads = 1 + (loads - 1) / branch_cap_;
          count += loads;
        }
      }
      price = count * branch_price_;
    }
    return price;
  }
  [[nodiscard]] double branch_cost(uint32_t leaf) {
    const auto readers = refs_[leaf];
    if (!opt_.virtual_data && readers <= branch_cap_) {
      return 0;
    }
    const auto& impl = impl_[leaf];
    const Gate* gate = impl.kind == Kind::gate ? &lib_.gate(impl.match->gate) : impl.kind == Kind::inverter ? &inv_ : nullptr;
    return tree_area(readers, gate) - tree_area(readers - 1, gate);
  }
  // Share the projected tree over its readers in the delay and area-flow rounds. Round fractional
  // fanout estimates upward so a partially used new stage is never free.
  [[nodiscard]] float tree_flow(uint32_t v, const Gate* gate) {
    if (!branch_price_ || !opt_.post_fanout || est_[v] <= 1) {
      return 0;
    }
    return static_cast<float>(tree_area(static_cast<uint32_t>(std::ceil(est_[v])), gate) / est_[v]);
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

  // The pins a match reads: one per cut leaf, then the extra pin of a tied match, which reads its leaf once more.
  [[nodiscard]] static unsigned pins_of(const Cut& cut, const Match& match) { return cut.k + (match.tied() ? 1U : 0U); }
  [[nodiscard]] static uint32_t leaf_lit(const Cut& cut, const Match& match, unsigned i) {
    const unsigned leaf = i < cut.k ? i : match.tie;
    return 2 * cut.leaves[leaf] + (((match.neg >> i) ^ (cut.neg >> leaf)) & 1U);
  }
  template <class F>
  void for_each_leaf(uint32_t v, F&& f) const {
    const auto& impl = impl_[v];
    if (impl.kind == Kind::inverter) {
      f(v ^ 1U);
    } else if (impl.kind == Kind::gate) {
      const auto& cut = cuts_[impl.cut];
      for (unsigned i = 0; i < pins_of(cut, *impl.match); ++i) {
        f(leaf_lit(cut, *impl.match, i));
      }
    }
  }
  // The exact round sums areas in integer units, so a sum does not depend on the order in which cells enter and leave.
  static constexpr double kAreaUnits = 1U << 24U;
  std::vector<int64_t> gate_units_;
  int64_t inverter_units_ = 0;
  [[nodiscard]] int64_t cell_units(uint32_t v) const {
    const auto& impl = impl_[v];
    return impl.kind == Kind::gate ? gate_units_[impl.match->gate] : impl.kind == Kind::inverter ? inverter_units_ : 0;
  }
  // The price of the last reader of `leaf` beyond the first.
  [[nodiscard]] int64_t branch_units(uint32_t leaf) { return branch_price_ ? std::llround(branch_cost(leaf) * kAreaUnits) : 0; }
  // One more reader of `leaf`, or one less. A first reader references what implements the leaf, and losing the last
  // one takes that out. Returns the area that brings in, or frees.
  int64_t acquire_leaf(uint32_t leaf) { return refs_[leaf]++ == 0 ? acquire(leaf) : branch_units(leaf); }
  int64_t release_leaf(uint32_t leaf) {
    if (refs_[leaf] > 1) {
      const auto freed = branch_units(leaf);
      --refs_[leaf];
      return freed;
    }
    --refs_[leaf];
    return release(leaf);
  }
  // `v` became referenced: reference what implements it. Returns the area that brings in, its own cell included.
  int64_t acquire(uint32_t v) {
    int64_t area = 0;
    const auto base = stack_.size();
    stack_.push_back(v);
    while (stack_.size() > base) {
      const auto u = stack_.back();
      stack_.pop_back();
      ++exact_steps_;
      area += cell_units(u);
      for_each_leaf(u, [&](uint32_t leaf) {
        if (refs_[leaf]++ == 0) {
          stack_.push_back(leaf);
        } else {
          area += branch_units(leaf);
        }
      });
    }
    return area;
  }
  int64_t release(uint32_t v) {
    int64_t area = 0;
    const auto base = stack_.size();
    stack_.push_back(v);
    while (stack_.size() > base) {
      const auto u = stack_.back();
      stack_.pop_back();
      ++exact_steps_;
      area += cell_units(u);
      for_each_leaf(u, [&](uint32_t leaf) {
        if (refs_[leaf] > 1) {
          area += branch_units(leaf);
        }
        if (--refs_[leaf] == 0) {
          stack_.push_back(leaf);
        }
      });
    }
    return area;
  }

  std::vector<float> pin_load_, slew_, branch_delay_, placed_wire_, placed_delay_;
  void refresh_prices();
  // Map_options::color_wire at the mean cell of the current cover, and Gate::delay behind that wire.
  float color_wire_ff_ = 0;
  std::vector<std::array<float, kMaxGatePins>> color_delay_;
  bool price_color(double area);
  bool stretch_color();  // true when the arrivals changed
  [[nodiscard]] float wire_delay(uint32_t literal) const {
    return literal < placed_delay_.size() ? placed_delay_[literal] : literal < opt_.wire_delay_ps.size() ? opt_.wire_delay_ps[literal] : 0.f;
  }
  [[nodiscard]] float wire_load(uint32_t literal, float block) const {
    if (literal < placed_wire_.size()) {
      return placed_wire_[literal];
    }
    return literal < opt_.wire_ff.size() && opt_.wire_ff[literal] > 0 ? opt_.wire_ff[literal] : opt_.wire_default_ff > 0 ? opt_.wire_default_ff : block;
  }
  struct Cover_wires {
    std::vector<double> load, delay;
  };
  [[nodiscard]] Cover_wires cover_wires(const Map_result& result) const;
  void record_timing(Map_result& result, const Cover_wires& wires) const;
  [[nodiscard]] float pin_delay(uint32_t literal, const Gate& gate, unsigned pin, uint32_t leaf = kNone) const {
    if (literal < pin_load_.size() && pin_load_[literal] > 0) {
      const float slew = leaf < slew_.size() ? slew_[leaf] : lib_.reference_slew_ps();
      return gate.loaded_delay(pin, slew, pin_load_[literal]) + branch_delay_[literal];
    }
    const float wire = opt_.cover_wires ? wire_load(literal, color_wire_ff_) : 0;
    if (wire > 0) {
      return gate.loaded_delay(pin, lib_.price_slew_ps(), lib_.price_load_ff() + wire);
    }
    return color_delay_.empty() ? gate.delay[pin] : color_delay_[&gate - &lib_.gate(0)][pin];
  }
  [[nodiscard]] float match_arrival(uint32_t literal, const Cut& cut, const Match& match) const {
    const auto& gate = lib_.gate(match.gate);
    float arr = 0;
    for (unsigned i = 0; i < pins_of(cut, match); ++i) {
      arr = std::max(
          arr, arr_[leaf_lit(cut, match, i)] + wire_delay(leaf_lit(cut, match, i)) + pin_delay(literal, gate, match.leaf_pin[i], leaf_lit(cut, match, i)));
    }
    return arr;
  }
  [[nodiscard]] uint32_t match_depth(const Cut& cut, const Match& match) const {
    uint32_t depth = 0;
    for (unsigned i = 0; i < pins_of(cut, match); ++i) {
      depth = std::max(depth, depth_[leaf_lit(cut, match, i)] + 1);
    }
    return depth;
  }
  [[nodiscard]] float match_flow(const Cut& cut, const Match& match, float est) const {
    auto flow = static_cast<float>(lib_.gate(match.gate).area);
    for (unsigned i = 0; i < pins_of(cut, match); ++i) {
      flow += flow_[leaf_lit(cut, match, i)];
    }
    return flow / est;
  }
  int64_t acquire_match(const Cut& cut, const Match& match) {
    int64_t area = gate_units_[match.gate];
    for (unsigned i = 0; i < pins_of(cut, match); ++i) {
      area += acquire_leaf(leaf_lit(cut, match, i));
    }
    return area;
  }
  int64_t release_match(const Cut& cut, const Match& match) {
    int64_t area = gate_units_[match.gate];
    for (unsigned i = 0; i < pins_of(cut, match); ++i) {
      area += release_leaf(leaf_lit(cut, match, i));
    }
    return area;
  }
  // The exact round holds one match of the node in the cover and moves it from candidate to candidate. A new
  // candidate enters before the old one leaves, so what both use is never walked: the price of a move is the cells
  // the two do not share, not the whole cone behind them. `held_units_` counts from the cover the node started with.
  struct Held {
    const Cut* cut = nullptr;
    const Match* match = nullptr;
  };
  Held held_;
  int64_t held_units_ = 0;
  void hold(const Cut& cut, const Match& match) {
    if (held_.cut == &cut && held_.match == &match) {
      return;
    }
    held_units_ += acquire_match(cut, match);
    drop_held();
    held_ = {&cut, &match};
  }
  void drop_held() {
    if (held_.cut) {
      held_units_ -= release_match(*held_.cut, *held_.match);
      held_ = {};
    }
  }
  // The area of the cover with this match, against the one the node started with.
  [[nodiscard]] float match_exact(const Cut& cut, const Match& match) {
    hold(cut, match);
    return static_cast<float>(static_cast<double>(held_units_) / kAreaUnits);
  }

  // The best cell for one phase of one cut. delay: the earliest. flow/exact: the cheapest that meets `limit`,
  // or the earliest when none does.
  void consider(Cand& best, uint32_t node, uint32_t cut_id, const Cut& cut, unsigned phase, Mode mode, float limit, float est, uint32_t levels) {
    for (const auto& match : lib_.matches_or_tied(phase ? ~cut.truth : cut.truth, cut.k)) {
      Cand cand;
      cand.cut = cut_id;
      cand.match = &match;
      cand.arr = match_arrival(2 * node + phase, cut, match);
      if (opt_.depth_max) {
        cand.depth = match_depth(cut, match);
      }
      cand.feasible = cand.arr <= limit + kEps && cand.depth <= levels;
      if (mode == Mode::delay) {
        cand.cost = match_flow(cut, match, est);
        if (!best.valid() || cand.arr < best.arr - kEps
            || (cand.arr <= best.arr + kEps && (cand.depth < best.depth || (cand.depth == best.depth && cand.cost < best.cost)))) {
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
  [[nodiscard]] Cand best_real(uint32_t node, unsigned phase, Mode mode, float limit, uint32_t levels = kNone) {
    Cand best;
    const float est = est_[2 * node + phase];
    for (auto c = cut_begin_[node]; c < cut_begin_[node + 1]; ++c) {
      consider(best, node, c, cuts_[c], phase, mode, limit, est, std::min(levels, limit_of(2 * node + phase)));
    }
    return best;
  }
  void set_real(uint32_t v, const Cand& cand) {
    impl_[v] = {Kind::gate, cand.cut, cand.match};
    arr_[v] = cand.arr;
    if (opt_.depth_max) {
      depth_[v] = cand.depth;
    }
    flow_[v] = cand.cost + tree_flow(v, &lib_.gate(cand.match->gate));
  }
  void set_inverter(uint32_t v) {
    impl_[v] = {Kind::inverter, kNone, nullptr};
    if (opt_.depth_max) {
      depth_[v] = depth_[v ^ 1U] + 1;
    }
    arr_[v] = arr_[v ^ 1U] + wire_delay(v ^ 1U) + pin_delay(v, inv_, 0);
    flow_[v] = (static_cast<float>(inv_.area) + flow_[v ^ 1U]) / est_[v] + tree_flow(v, &inv_);
  }

  std::vector<bool> primary_;  // with choices: the nodes the outputs reach through fanins, not through an alternative
  void compare_covers(Map_result& result, Map_result& trial);
  void enumerate(uint32_t node, Mode mode, std::span<const Cut> forced);
  bool select(uint32_t node, Mode mode);
  bool select_exact(uint32_t node);
  void retime(uint32_t node);
  void cover();
  Cover_stage measure(const Map_result& result) const;
  bool within_bounds(const Cover_stage& stage, std::span<const double> times, const Cover_stage& initial) const;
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
    while (end > cut_begin_[m] && cuts_[end - 1].k > kMaxLeaves) {
      --end;  // a grouped cut participates in covering, never in ordinary truth-table merging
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
  // Equivalent members have already been enumerated. Normalize their
  // complemented phase and import only ordinary cuts over earlier leaves.
  if (const auto it = g_.choices.find(node); it != g_.choices.end()) {
    for (const auto member : it->second) {
      const auto id = member >> 1U;
      if (id >= node) {
        continue;
      }
      for (auto i = cut_begin_[id]; i < cut_begin_[id + 1]; ++i) {
        auto cut = cuts_[i];
        if (cut.k > kMaxLeaves) {
          continue;
        }
        if (member & 1U) {
          cut.truth = ~cut.truth;
        }
        fresh_.push_back(cut);
      }
    }
  }
  if (opt_.select_cuts) {
    opt_.select_cuts(node, fresh_);
    cuts_.insert(cuts_.end(), fresh_.begin(), fresh_.end());
    cut_begin_[node + 1] = static_cast<uint32_t>(cuts_.size());
    return;
  }
  struct Ranked {
    uint32_t index;
    float first, second;
  };
  // Keep the fastest, shallowest and cheapest cut of each polarity. The
  // two phases compete under the same cut cap, with no extra reference loads.
  std::array<std::array<Cand, 3>, 2> held{};
  const bool diversify = opt_.depth_max != 0;
  std::vector<Ranked> order;
  order.reserve(fresh_.size());
  for (uint32_t c = 1; c < fresh_.size(); ++c) {  // fresh_[0] is the fanin cut (trivial x trivial)
    Ranked rank{c, kInf, kInf};
    for (unsigned phase = 0; phase < 2; ++phase) {
      Cand best;
      consider(best, node, c, fresh_[c], phase, mode, mode == Mode::delay ? kInf : req_[2 * node + phase], est_[2 * node + phase], limit_of(2 * node + phase));
      if (!best.valid()) {
        continue;
      }
      if (diversify) {
        auto& x = held[phase];
        if (!x[0].valid() || best.arr < x[0].arr) {
          x[0] = best;
        }
        if (!x[1].valid() || std::tie(best.depth, best.arr) < std::tie(x[1].depth, x[1].arr)) {
          x[1] = best;
        }
        if (!x[2].valid() || best.cost < x[2].cost) {
          x[2] = best;
        }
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
      continue;  // with the other grouped cuts below
    }
    if (std::none_of(cuts_.begin() + first, cuts_.end(), [&](const Cut& kept) { return same(kept, cut); })) {
      cuts_.push_back(cut);
    }
  }
  auto cap = opt_.cut_limit;
  if (const auto it = g_.choices.find(node); it != g_.choices.end()) {
    // The cuts of the alternatives compete with the node's own: each structure brings its share of the limit, or the
    // node would keep fewer cuts of either structure than a graph with that structure alone.
    cap += opt_.cut_limit * static_cast<uint32_t>(it->second.size());
  }
  if (opt_.adaptive_cuts) {
    for (const auto lit : n.in) {
      const auto target = mode == Mode::delay ? static_cast<float>(opt_.target) : std::min(req_[2 * node], req_[2 * node + 1]);
      const bool late = (target > 0 && arr_[lit] >= target) || (opt_.depth_max && depth_[lit] >= opt_.depth_max);
      const bool near = (target > 0 && arr_[lit] >= target * .9F) || (opt_.depth_max && depth_[lit] + 3 >= opt_.depth_max);
      if (late || near) {
        cap = std::max(cap, late ? std::clamp(4 * opt_.cut_limit, 32U, 64U) : std::clamp(2 * opt_.cut_limit, 16U, 32U));
      }
    }
  }
  const auto room = cuts_.size() + cap;
  if (diversify) {
    const auto reserve = [&](const Cut& cut) {
      if (cuts_.size() < room && std::none_of(cuts_.begin() + first, cuts_.end(), [&](const Cut& c) { return same(c, cut); })) {
        cuts_.push_back(cut);
      }
    };
    for (unsigned metric = 0; metric < 3; ++metric) {
      for (const auto& phases : held) {
        if (phases[metric].valid()) {
          reserve(fresh_[phases[metric].cut]);
        }
      }
    }
    // A 3..5-input function without a cell can still combine with another
    // branch into a legal six-input gate. Never match a forbidden cell.
    if (cap >= 6) {
      const Cut* candidate = nullptr;
      float fastest = kInf;
      for (const auto& rank : order) {
        const auto& cut = fresh_[rank.index];
        if (rank.first != kInf || cut.k < 3 || cut.k > 5) {
          continue;
        }
        float at = 0;
        for (unsigned j = 0; j < cut.k; ++j) {
          const auto input = 2 * cut.leaves[j];
          at = std::max(at, std::min(arr_[input], arr_[input + 1]));
        }
        if (at < fastest || (at == fastest && candidate && cut.k > candidate->k)) {
          candidate = &cut;
          fastest = at;
        }
      }
      if (candidate) {
        reserve(*candidate);
      }
    }
  }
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
  if (lib_.has_grouped() && (n.kind == Subject::Kind::and2 || g_.choices.contains(node))) {
    // The grouped cuts come last. The ones in use stay, and of the others the earliest and the cheapest for each phase.
    const auto wide = static_cast<uint32_t>(cuts_.size());
    const auto keep = [&](const Cut& cut) {
      if (std::none_of(cuts_.begin() + wide, cuts_.end(), [&](const Cut& c) { return c.truth == cut.truth && c.neg == cut.neg && same(c, cut); })) {
        cuts_.push_back(cut);
      }
    };
    for (const auto& cut : forced) {
      if (cut.k > kMaxLeaves) {
        keep(cut);
      }
    }
    fresh_.clear();
    if (n.kind == Subject::Kind::and2) {
      // The delay round sets the target at reference loads. A partial sum
      // can add readers those loads omit, so fully expand both levels.
      for (const auto shape : lib_.grouped_shapes()) {
        grouped_cuts(g_, node, shape, mode == Mode::delay ? Grouping::whole : Grouping::partial, fresh_);
      }
      // Prefer exact cuts. If none fit, let every repeated-pin shape compete.
      if (fresh_.empty() && mode != Mode::delay) {
        for (const auto shape : lib_.grouped_shapes()) {
          grouped_cuts(g_, node, shape, Grouping::repeat, fresh_);
        }
      }
    }
    // An equivalent structure can show a group that this one hides.
    if (const auto it = g_.choices.find(node); it != g_.choices.end()) {
      for (const auto member : it->second) {
        const auto id = member >> 1U;
        if (id >= node) {
          continue;
        }
        for (auto i = cut_begin_[id]; i < cut_begin_[id + 1]; ++i) {
          if (cuts_[i].k > kMaxLeaves) {
            fresh_.push_back(cuts_[i]);
            fresh_.back().truth ^= member & 1U ? ~uint64_t{0} : 0;
          }
        }
      }
    }
    // A literal in several groups loads its net once for each, which the reference loads omit: such a cut looks earlier than
    // it is. It competes on cost, and never sets the target of the delay round.
    const auto once = fresh_.size();
    if (n.kind == Subject::Kind::and2 && mode != Mode::delay) {
      distributed_cuts(g_, node, lib_.grouped_shapes(), fresh_);
    }
    for (unsigned phase = 0; phase < 2; ++phase) {
      Cand early, cheap;
      for (uint32_t c = 0; c < fresh_.size(); ++c) {
        Cand best;
        const auto v = 2 * node + phase;
        consider(best, node, c, fresh_[c], phase, mode, mode == Mode::delay ? kInf : req_[v], est_[v], limit_of(v));
        if (!best.valid()) {
          continue;
        }
        if (c < once && (!early.valid() || best.arr < early.arr)) {
          early = best;
        }
        if (best.feasible && (!cheap.valid() || best.cost < cheap.cost)) {
          cheap = best;
        }
      }
      for (const auto& pick : {early, cheap}) {
        if (pick.valid()) {
          keep(fresh_[pick.cut]);
        }
      }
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
      const float inv_flow = (static_cast<float>(inv_.area) + flow_[v ^ 1U]) / est_[v] + tree_flow(v, &inv_);
      float g = 0;
      if (mode == Mode::delay) {
        g = real[p].arr - inv_arr;
      } else if (inv_arr <= req_[v] + kEps && real[p ^ 1U].depth + 1 <= limit_of(v)) {
        g = real[p].feasible ? flow_[v] - inv_flow : kInf;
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
  // refs_ of the node's own two literals keep their outside readers.
  std::array<bool, 2> placed{refs_[v0] > 0, refs_[v1] > 0};
  for (unsigned p = 0; p < 2; ++p) {
    if (placed[p] && impl_[v0 + p].kind == Kind::inverter) {
      --refs_[(v0 + p) ^ 1U];
    }
  }
  const std::array<bool, 2> used{refs_[v0] > 0, refs_[v1] > 0};
  // A cell of the node stays as the held match. Every option then counts from the same cover, except that without a
  // branching price two cells are priced apart, which needs the area of each alone.
  held_units_ = 0;
  held_ = {};
  const bool apart = !branch_price_ && used[0] && used[1];
  for (unsigned p = 0; p < 2; ++p) {
    const auto& impl = impl_[v0 + p];
    if (!placed[p] || impl.kind != Kind::gate) {
      continue;
    }
    if (!held_.cut && !apart) {
      held_ = {&cuts_[impl.cut], impl.match};
    } else {
      (void)release_match(cuts_[impl.cut], *impl.match);
    }
  }
  std::array<Cand, 2> real{best_real(node, 0, Mode::exact, req_[v0]), best_real(node, 1, Mode::exact, req_[v1])};
  if (!real[0].valid() && !real[1].valid()) {
    return false;
  }
  const auto inv_area = static_cast<float>(gate_cost(inv_));
  // Option 2: both phases are cells. Option p (0 or 1): phase p is an inverter on the other one.
  int choice = -1;
  float cost = kInf, late = 0;
  bool meets = false;
  // The cheapest one in time. When none is, the least late: saving area on a late path makes every node behind it later still.
  const auto offer = [&](int option, bool feasible, float miss, float area) {
    const bool closer = !feasible && !meets && std::abs(miss - late) > kEps;
    if (choice < 0 || (feasible && !meets) || (feasible == meets && (closer ? miss < late : area < cost - kEps))) {
      choice = option;
      cost = area;
      late = miss;
      meets = feasible;
    }
  };
  if (real[0].valid() && real[1].valid()) {
    float area = (used[0] ? real[0].cost : 0) + (used[1] ? real[1].cost : 0);
    if (branch_price_ && used[0] && used[1]) {
      // Two phases can cross a branching threshold together even when neither does alone.
      hold(cuts_[real[1].cut], *real[1].match);
      const auto both = held_units_ + acquire_match(cuts_[real[0].cut], *real[0].match);
      (void)release_match(cuts_[real[0].cut], *real[0].match);
      area = static_cast<float>(static_cast<double>(both) / kAreaUnits);
    }
    offer(2, real[0].feasible && real[1].feasible, std::max({0.F, real[0].arr - req_[v0], real[1].arr - req_[v1]}), area);
  }
  auto drivers = real;
  for (unsigned p = 0; p < 2; ++p) {
    auto& base = drivers[p ^ 1U];
    if (!base.valid()) {
      continue;
    }
    const auto inv = v0 + p, driver = inv ^ 1U;
    const float latest = req_[inv] - wire_delay(driver) - pin_delay(inv, inv_, 0);
    if (protect() && used[p] && (base.arr > latest + kEps || base.depth + 1 > limit_of(inv))) {
      // The cheapest standalone driver may be too late for the other phase. Re-price
      // all retained cuts with the tighter time and depth before discarding sharing.
      base = best_real(node, p ^ 1U, Mode::exact, std::min(latest, req_[driver]), preceding(limit_of(inv)));
    }
    const float inverted = base.arr + wire_delay(driver) + pin_delay(inv, inv_, 0);
    const bool feasible = base.feasible && inverted <= req_[inv] + kEps && base.depth + 1 <= limit_of(inv);
    // Sharing a polarity adds one physical reader of the other phase, even when the inverter already existed.
    const auto& gate = lib_.gate(base.match->gate);
    const auto extra = used[p] ? tree_area(refs_[driver] + 1, &gate) - tree_area(refs_[driver], &gate) : 0;
    const auto distribution = used[p] && real[p].valid() ? tree_area(refs_[inv], &inv_) - tree_area(refs_[inv], &lib_.gate(real[p].match->gate)) : 0;
    offer(static_cast<int>(p), feasible, std::max({0.F, base.arr - req_[driver], inverted - req_[inv]}),
          ((used[0] || used[1]) ? base.cost : 0) + (used[p] ? inv_area + static_cast<float>(extra + distribution) : 0));
  }
  for (unsigned p = 0; p < 2; ++p) {
    if (choice == 2 || choice != static_cast<int>(p)) {
      set_real(v0 + p, choice == 2 ? real[p] : drivers[p]);
    }
  }
  if (choice != 2) {
    set_inverter(v0 + static_cast<uint32_t>(choice));
  }
  // Back into the cover: the held match moves to the first cell the choice needs.
  bool first = true;
  for (unsigned p = 0; p < 2; ++p) {
    const auto& impl = impl_[v0 + p];
    if (impl.kind != Kind::gate || (!used[p] && !(used[p ^ 1U] && impl_[(v0 + p) ^ 1U].kind == Kind::inverter))) {
      continue;
    }
    if (first) {
      hold(cuts_[impl.cut], *impl.match);
      held_ = {};
      first = false;
    } else {
      (void)acquire_match(cuts_[impl.cut], *impl.match);
    }
  }
  drop_held();
  for (unsigned p = 0; p < 2; ++p) {
    if (used[p] && impl_[v0 + p].kind == Kind::inverter) {
      ++refs_[(v0 + p) ^ 1U];
    }
  }
  return true;
}

// The cover the current choices imply: reference counts from the outputs and required times back from them.
// Refresh at a round boundary, never during speculative reference changes.
// Unused cuts draw no current and contribute no pin capacitance.
void Mapper::refresh_prices() {
  if (!protect() || !lib_.timed()) {
    return;
  }
  const auto n = refs_.size();
  pin_load_.assign(n, 0);
  slew_.assign(n, lib_.reference_slew_ps());
  branch_delay_.assign(n, 0);
  std::vector<bool> external;
  if (!opt_.wire_by_fanout.empty()) {
    external.resize(n);
    placed_wire_.assign(n, 0);
    placed_delay_.assign(n, 0);
  }
  for (size_t i = 0; i < g_.sources.size() && i < opt_.input_slew_ps.size(); ++i) {
    slew_[2 * g_.sources[i]] = opt_.input_slew_ps[i];
  }
  for (size_t i = 0; i < g_.outputs.size(); ++i) {
    if (driven(g_.outputs[i])) {
      if (!external.empty() && i < g_.outputs.size() - g_.latches) {
        external[g_.outputs[i]] = true;
      }
      pin_load_[g_.outputs[i]] += i < opt_.output_load_ff.size() ? opt_.output_load_ff[i] : lib_.reference_load_ff();
    }
  }
  for (uint32_t v = 2; v < n; ++v) {
    if (!refs_[v]) {
      continue;
    }
    const auto& impl = impl_[v];
    if (impl.kind == Kind::inverter) {
      pin_load_[v ^ 1U] += inv_.cap[0];
    }
    if (impl.kind != Kind::gate) {
      continue;
    }
    const auto& cut = cuts_[impl.cut];
    const auto& match = *impl.match;
    const auto& gate = lib_.gate(match.gate);
    for (unsigned i = 0; i < pins_of(cut, match); ++i) {
      pin_load_[leaf_lit(cut, match, i)] += gate.cap[match.leaf_pin[i]];
    }
  }
  for (uint32_t v = 2; v < n; ++v) {
    if (!refs_[v]) {
      continue;
    }
    if (!external.empty() && !external[v] && impl_[v].kind != Kind::source) {
      auto it = opt_.wire_by_fanout.lower_bound(refs_[v]);
      if (it == opt_.wire_by_fanout.end()) {
        --it;
      }
      const auto [cap, res] = it->second;
      placed_wire_[v] = cap;
      placed_delay_[v] = static_cast<float>(livehd::physical::Wire_sharing{}.delay(res, cap, pin_load_[v], refs_[v]));
    }
    const auto& impl = impl_[v];
    const auto* driver = impl.kind == Kind::gate ? &lib_.gate(impl.match->gate) : impl.kind == Kind::inverter ? &inv_ : nullptr;
    const auto price = price_tree(lib_, branch_cap_, refs_[v], pin_load_[v], wire_load(v, color_wire_ff_), choose_trees() ? driver : nullptr);
    pin_load_[v] = price.load;
    branch_delay_[v] = price.delay;
  }
  for (uint32_t first = 2; first < n; first += 2) {
    const auto direct = first + (impl_[first].kind == Kind::inverter);
    for (const auto v : {direct, direct ^ 1U}) {
      if (!refs_[v]) {
        continue;
      }
      const auto& impl = impl_[v];
      const auto propagate = [&](const Gate& gate, unsigned pin, uint32_t leaf) {
        liberty::timing::Query q;
        q.input_slew_ps = slew_[leaf];
        q.output_load_ff = pin_load_[v];
        for (const auto& table : gate.arcs[pin].slew) {
          slew_[v] = std::max(slew_[v], static_cast<float>(table.lookup(q)));
        }
      };
      if (impl.kind == Kind::inverter) {
        propagate(inv_, 0, v ^ 1U);
        arr_[v] = arr_[v ^ 1U] + wire_delay(v ^ 1U) + pin_delay(v, inv_, 0, v ^ 1U);
      } else if (impl.kind == Kind::gate) {
        const auto& cut = cuts_[impl.cut];
        const auto& match = *impl.match;
        for (unsigned i = 0; i < pins_of(cut, match); ++i) {
          propagate(lib_.gate(match.gate), match.leaf_pin[i], leaf_lit(cut, match, i));
        }
        arr_[v] = match_arrival(v, cut, match);
      }
    }
  }
}

// False when the wire is close to the one already priced.
bool Mapper::price_color(double area) {  // of a mean cell
  const auto wire = static_cast<float>(opt_.color_wire * std::sqrt(area));
  if (opt_.color_wire <= 0 || !lib_.timed() || std::abs(wire - color_wire_ff_) <= .02F * color_wire_ff_) {
    return false;
  }
  color_wire_ff_ = wire;
  color_delay_.resize(lib_.size());
  for (uint32_t id = 0; id < lib_.size(); ++id) {
    const auto& gate = lib_.gate(id);
    for (unsigned pin = 0; pin < gate.pins; ++pin) {
      color_delay_[id][pin] = gate.arcs[pin].delay.empty() ? gate.delay[pin] : gate.loaded_delay(pin, lib_.price_slew_ps(), lib_.price_load_ff() + wire);
    }
  }
  return true;
}

// The wires of a cover follow the size of its cells, and the arrival of every node follows the wires.
bool Mapper::stretch_color() {
  if (opt_.color_wire <= 0 || !lib_.timed()) {
    return false;
  }
  double area = 0;
  size_t cells = 0;
  for (uint32_t v = 2; v < refs_.size(); ++v) {
    if (refs_[v] && (impl_[v].kind == Kind::inverter || impl_[v].kind == Kind::gate)) {
      area += impl_[v].kind == Kind::inverter ? inv_.area : lib_.gate(impl_[v].match->gate).area;
      ++cells;
    }
  }
  if (!cells || !price_color(area / cells)) {
    return false;
  }
  for (uint32_t node = 1; node < refs_.size() / 2; ++node) {
    retime(node);
  }
  return true;
}

// The time of a node that keeps its cells while what is in front of it has changed.
void Mapper::retime(uint32_t node) {
  const uint32_t direct = 2 * node + (impl_[2 * node].kind == Kind::inverter);
  for (const auto v : {direct, direct ^ 1U}) {
    const auto& impl = impl_[v];
    if (impl.kind == Kind::inverter) {
      arr_[v] = arr_[v ^ 1U] + wire_delay(v ^ 1U) + pin_delay(v, inv_, 0, v ^ 1U);
      if (opt_.depth_max) {
        depth_[v] = depth_[v ^ 1U] + 1;
      }
    } else if (impl.kind == Kind::gate) {
      arr_[v] = match_arrival(v, cuts_[impl.cut], *impl.match);
      if (opt_.depth_max) {
        depth_[v] = match_depth(cuts_[impl.cut], *impl.match);
      }
    }
  }
}

void Mapper::cover() {
  std::fill(refs_.begin(), refs_.end(), 0U);
  for (const auto out : g_.outputs) {
    if (driven(out) && refs_[out]++ == 0) {
      acquire(out);
    }
  }
  if (stretch_color() && !protect()) {
    // The bounds are frozen, the wires are not. What was in time stays in time when they grow.
    for (size_t i = 0; i < out_req_.size(); ++i) {
      if (const auto out = g_.outputs[i]; driven(out)) {
        out_req_[i] = std::max(out_req_[i], arr_[out]);
      }
    }
  }
  refresh_prices();
  std::fill(req_.begin(), req_.end(), kInf);
  if (opt_.depth_max) {
    std::ranges::fill(depth_limit_, kNone);
  }
  // Legacy mode shares the worst miss. With protection, freeze each output's own delay-round bound. With own_miss
  // a late output keeps the arrival it reached and the others their time.
  if (out_req_.empty()) {
    for (const auto root : opt_.critical_roots) {
      root_limits_.push_back(arr_.at(root));
    }
    const auto& due = opt_.planned.empty() ? opt_.required : opt_.planned;
    const auto wanted = [&](size_t i) { return due.empty() ? static_cast<float>(opt_.target) : static_cast<float>(due[i]); };
    float miss = 0;
    for (size_t i = 0; i < g_.outputs.size(); ++i) {
      if (driven(g_.outputs[i])) {
        miss = std::max(miss, arr_[g_.outputs[i]] - wanted(i));
      }
    }
    out_req_.resize(g_.outputs.size());
    for (size_t i = 0; i < g_.outputs.size(); ++i) {
      const auto out = g_.outputs[i];
      out_req_[i] = protect() && driven(out)       ? static_cast<float>(bound(i, arr_[out], opt_.depth_max ? depth_[out] : 0, miss))
                    : opt_.own_miss && driven(out) ? std::max(wanted(i), arr_[out])
                                                   : wanted(i) + miss;
    }
  }
  for (size_t i = 0; i < g_.outputs.size(); ++i) {
    if (const auto out = g_.outputs[i]; driven(out)) {
      req_[out] = std::min(req_[out], out_req_[i]);
      if (opt_.depth_max) {
        depth_limit_[out] = std::min(depth_limit_[out], std::max(limit_at(i), depth_[out]));
      }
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
      if (opt_.depth_max && depth_limit_[v] != kNone) {
        for_each_leaf(v, [&](uint32_t leaf) { depth_limit_[leaf] = std::min(depth_limit_[leaf], preceding(depth_limit_[v])); });
      }
      const auto& impl = impl_[v];
      if (impl.kind == Kind::inverter) {
        req_[v ^ 1U] = std::min(req_[v ^ 1U], req_[v] - wire_delay(v ^ 1U) - pin_delay(v, inv_, 0));
      } else if (impl.kind == Kind::gate) {
        const auto& cut = cuts_[impl.cut];
        const auto& gate = lib_.gate(impl.match->gate);
        for (unsigned i = 0; i < pins_of(cut, *impl.match); ++i) {
          const auto leaf = leaf_lit(cut, *impl.match, i);
          req_[leaf] = std::min(req_[leaf], req_[v] - wire_delay(leaf) - pin_delay(v, gate, impl.match->leaf_pin[i], leaf));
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
        const unsigned pins = pins_of(cut, *impl.match);
        std::vector<uint32_t> fanins(pins);
        for (unsigned i = 0; i < pins; ++i) {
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

// Recovery, splicing, rewriting and sizing can all change the area, fanout and pin loads.
// Price the actual netlist for both cover comparisons and final timing.
Mapper::Cover_wires Mapper::cover_wires(const Map_result& result) const {
  Cover_wires wires;
  auto& [wire, delays] = wires;
  if (!opt_.wire_by_fanout.empty()) {
    // Count actual readers in this cover, including new roots introduced by
    // duplication and choices. Neither subject fanout nor the last cover's
    // reference counts describe a spliced netlist.
    const auto& net = result.netlist;
    std::vector<unsigned> count(net.signals.size());
    std::vector<double> pins(net.signals.size());
    std::vector<bool> external(net.signals.size());
    for (const auto id : net.outputs) {
      if (id != synth::Cell_netlist::kNone) {
        external[id] = true;
      }
    }
    size_t boundary = net.outputs.size();
    for (const auto& latch : net.latches) {
      if (latch.d != synth::Cell_netlist::kNone) {
        ++count[latch.d];
        pins[latch.d] += boundary < opt_.output_load_ff.size() ? opt_.output_load_ff[boundary] : lib_.reference_load_ff();
      }
      ++boundary;
    }
    for (const auto& cell : net.cells) {
      for (unsigned p = 0; p < cell.fanins.size(); ++p) {
        const auto id = cell.fanins[p];
        if (id != synth::Cell_netlist::kNone) {
          ++count[id];
          pins[id] += lib_.gate(cell.type).cap[p];
        }
      }
    }
    wire.resize(net.cells.size());
    delays.resize(net.cells.size());
    for (size_t i = 0; i < net.cells.size(); ++i) {
      const auto id = net.cells[i].output;
      if (!count[id] || external[id]) {
        continue;
      }
      auto it = opt_.wire_by_fanout.lower_bound(count[id]);
      if (it == opt_.wire_by_fanout.end()) {
        --it;
      }
      const auto [cap, res] = it->second;
      wire[i] = cap;
      delays[i] = livehd::physical::Wire_sharing{}.delay(res, cap, pins[id], count[id]);
    }
    return wires;
  }
  float block = 0;
  if (opt_.color_wire > 0 && lib_.timed() && opt_.wire_default_ff == 0) {
    double area = 0;
    for (const auto& cell : result.netlist.cells) {
      area += lib_.cells().type(cell.type).area;
    }
    block = static_cast<float>(opt_.color_wire * std::sqrt(area / std::max<size_t>(1, result.netlist.cells.size())));
  }
  const bool load = !opt_.wire_ff.empty() || opt_.wire_default_ff > 0 || block > 0;
  if (!load && opt_.wire_delay_ps.empty()) {
    return wires;
  }
  if (load) {
    wire.resize(result.netlist.cells.size());
  }
  if (!opt_.wire_delay_ps.empty()) {
    delays.resize(result.netlist.cells.size());
  }
  for (size_t i = 0; i < result.netlist.cells.size(); ++i) {
    const auto root = i < result.roots.size() ? result.roots[i] : Map_result::kNoRoot;
    if (load) {
      wire[i] = wire_load(root, block);
    }
    if (!delays.empty()) {
      delays[i] = wire_delay(root);
    }
  }
  return wires;
}

void Mapper::record_timing(Map_result& result, const Cover_wires& wires) const {
  const bool recorded = !opt_.wire_ff.empty() || opt_.wire_default_ff > 0 || !opt_.wire_by_fanout.empty();
  result.stats.wired = recorded ? std::ranges::count_if(wires.load, [](double load) { return load > 0; }) : 0;
  const auto timing = time_netlist(result.netlist, lib_, opt_.arrival, opt_.output_load_ff, opt_.input_slew_ps, wires.load, wires.delay, opt_.post_fanout, {},
                                   nullptr, false, choose_trees());
  result.stats.depth = timing.depth;
  result.stats.delay = timing.delay;
  result.stats.worst_output = timing.worst_output;
  result.stats.arrival = timing.arrival;
  size_t late = 0;
  double total = 0;
  result.stats.miss = 0;
  // Two forms of a region compare by what they miss, and sizing comes after that.
  const auto sized = opt_.required.empty() ? timing
                                           : time_netlist(result.netlist, lib_, opt_.arrival, opt_.output_load_ff, opt_.input_slew_ps, wires.load, wires.delay,
                                                          opt_.post_fanout, {}, nullptr, true);
  for (size_t i = 0; i < g_.outputs.size() && i < sized.arrival.size(); ++i) {
    const double miss = driven(g_.outputs[i]) ? sized.arrival[i] - (opt_.required.empty() ? opt_.target : opt_.required[i]) : 0;
    if (miss > 0) {
      ++late;
      total += miss;
      result.stats.miss = std::max(result.stats.miss, miss);
    }
  }
  result.stats.mean_miss = late ? total / static_cast<double>(late) : 0;
}

// Re-time all boundary signals on a common load basis. A change to a shared input can
// make a sibling slower even when each replacement meets the local pin-delay estimate.
Cover_stage Mapper::measure(const Map_result& result) const {
  const auto [wire, delays] = cover_wires(result);
  std::vector<Delay_parts> parts;
  auto timing = time_netlist(result.netlist, lib_, opt_.arrival, opt_.output_load_ff, opt_.input_slew_ps, wire, delays, opt_.post_fanout, opt_.input_depth,
                             &parts, false, choose_trees());
  return {std::move(timing.arrival), std::move(timing.output_depth), std::move(parts)};
}

bool Mapper::within_bounds(const Cover_stage& stage, std::span<const double> times, const Cover_stage& initial) const {
  for (size_t i = 0; i < times.size(); ++i) {
    if (stage.arrival[i] > times[i] + kEps || (opt_.depth_max && stage.depth[i] > std::max(initial.depth[i], limit_at(i)))) {
      return false;
    }
  }
  return true;
}

// Covers share their sources. Walk backward from the requested endpoints.
// Peephole and fanout repair can leave cells out of topological order.
Map_result splice_covers(const Map_result& fast, const Map_result& small, const std::vector<bool>& restore, bool share, uint32_t inverter) {
  using Cells = synth::Cell_netlist;
  Map_result mixed;
  auto& net = mixed.netlist;
  net.sources = fast.netlist.sources;
  net.latches = fast.netlist.latches;
  net.outputs.resize(fast.netlist.outputs.size());
  const size_t inputs = net.sources.size() + net.latches.size();
  net.signals.assign(fast.netlist.signals.begin(), fast.netlist.signals.begin() + inputs);
  absl::flat_hash_map<uint32_t, uint32_t> shared;
  auto endpoint = [](auto& n, size_t i) -> auto& { return i < n.outputs.size() ? n.outputs[i] : n.latches[i - n.outputs.size()].d; };
  for (const bool delay : {true, false}) {
    const auto& part = delay ? fast : small;
    const auto& src = part.netlist;
    std::vector<uint32_t> dst(src.signals.size(), Cells::kNone);
    std::vector<bool> live(src.signals.size());
    for (uint32_t s = 0; s < inputs; ++s) {
      dst[s] = s;
    }
    for (size_t i = 0; i < restore.size(); ++i) {
      const auto s = endpoint(src, i);
      if (delay == restore[i] && s != Cells::kNone) {
        live[s] = true;
      }
    }
    std::vector<uint32_t> stack;
    for (uint32_t s = 0; s < live.size(); ++s) {
      if (live[s]) {
        stack.push_back(s);
      }
    }
    auto first = net.cells.size();
    while (!stack.empty()) {
      const auto out = stack.back();
      stack.pop_back();
      if (dst[out] != Cells::kNone) {
        continue;
      }
      const auto c = src.signals[out].index;
      if (!delay && share && part.roots[c] != Map_result::kNoRoot) {
        if (const auto it = shared.find(part.roots[c]); it != shared.end()) {
          dst[out] = it->second;
          continue;
        }
      }
      auto gate = src.cells[c];
      bool pending = false;
      for (auto in : gate.fanins) {
        if (in != Cells::kNone && dst[in] == Cells::kNone) {
          if (!pending) {
            stack.push_back(out);
          }
          pending = true;
          stack.push_back(in);
        }
      }
      // Placed what-if timing consumes cells in fanin-first order.
      if (pending) {
        continue;
      }
      dst[out] = gate.output = static_cast<uint32_t>(net.signals.size());
      net.signals.push_back({Cells::Kind::cell, static_cast<uint32_t>(net.cells.size())});
      mixed.stats.inverters += gate.type == inverter;
      net.cells.push_back(std::move(gate));
      mixed.roots.push_back(part.roots[c]);
      if (delay && share && part.roots[c] != Map_result::kNoRoot) {
        shared.emplace(part.roots[c], dst[out]);
      }
    }
    for (auto i = first; i < net.cells.size(); ++i) {
      for (auto& in : net.cells[i].fanins) {
        if (in != Cells::kNone) {
          in = dst[in];
        }
      }
    }
    for (size_t i = 0; i < restore.size(); ++i) {
      if (delay == restore[i]) {
        const auto s = endpoint(src, i);
        endpoint(net, i) = s == Cells::kNone ? s : dst[s];
      }
    }
  }
  return mixed;
}

void Mapper::compare_covers(Map_result& result, Map_result& trial) {
  const auto base = measure(result), now = measure(trial);
  std::vector<double> bounds;
  const auto max = base.arrival.empty() ? 0. : *std::ranges::max_element(base.arrival);
  for (size_t i = 0; i < base.arrival.size(); ++i) {
    bounds.push_back(bound(i, base.arrival[i], base.depth[i], max));
  }
  const auto rank = [&](const Cover_stage& stage, const Map_stats& stats) {
    double worst = -kInf, total = 0;
    uint64_t excess = 0;
    for (size_t i = 0; i < stage.arrival.size(); ++i) {
      if (!driven(g_.outputs[i])) {
        continue;
      }
      const auto late = stage.arrival[i] - (opt_.required.empty() ? opt_.target : opt_.required[i]);
      worst = std::max(worst, late);
      total += std::max(0., late);
      if (opt_.depth_max && stage.depth[i] > limit_at(i)) {
        excess += stage.depth[i] - limit_at(i);
      }
    }
    return std::tuple{worst, total, excess, stats.area, stats.gates};
  };
  const auto allowed = result.stats.area * (1.0 + opt_.growth);
  if (trial.stats.area > allowed || !within_bounds(now, bounds, base) || rank(now, trial.stats) >= rank(base, result.stats)) {
    // A single regression outside the critical cone should not discard a
    // useful split. First restore all off-path outputs, then try just one
    // improving output. Bound replication and re-time every sibling.
    if (opt_.max_fanout >= 2) {
      return;
    }
    std::vector<bool> keep(bounds.size(), true);
    size_t best = bounds.size();
    double worst = -kInf;
    for (size_t i = 0; i < bounds.size(); ++i) {
      if (!driven(g_.outputs[i]) || now.arrival[i] > bounds[i] + kEps) {
        continue;
      }
      const auto late = base.arrival[i] - (opt_.required.empty() ? opt_.target : opt_.required[i]);
      const bool deep = opt_.depth_max && base.depth[i] > limit_at(i);
      if (now.arrival[i] + kEps >= base.arrival[i] && !(deep && now.depth[i] < base.depth[i])) {
        continue;
      }
      keep[i] = false;
      if (late > worst) {
        best = i;
        worst = late;
      }
    }
    if (best == bounds.size()) {
      return;
    }
    bool accepted = false;
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
      if (attempt == 2) {
        std::fill(keep.begin(), keep.end(), true);
        keep[best] = false;
      }
      auto mixed = splice_covers(result, trial, keep, attempt % 2 == 0, lib_.inverter());
      if (mixed.netlist.cells.size() > result.netlist.cells.size() + std::max<size_t>(4, static_cast<size_t>(result.netlist.cells.size() * opt_.growth))) {
        continue;
      }
      const auto measured = measure(mixed);
      if (!within_bounds(measured, bounds, base)) {
        continue;
      }
      for (const auto& cell : mixed.netlist.cells) {
        mixed.stats.area += lib_.cells().type(cell.type).area;
        mixed.stats.gates += !cell.fanins.empty();
      }
      if (mixed.stats.area > allowed) {
        continue;
      }
      if (rank(measured, mixed.stats) >= rank(base, result.stats)) {
        continue;
      }
      record_timing(mixed, cover_wires(mixed));
      mixed.stats.cuts = trial.stats.cuts;
      mixed.stats.exact_steps = trial.stats.exact_steps;
      mixed.stats.fastest = result.stats.fastest;
      mixed.stats.recovered = result.stats.recovered;
      mixed.stats.rewritten = result.stats.rewritten;
      mixed.ok = true;
      trial = std::move(mixed);
      accepted = true;
      break;
    }
    if (!accepted) {
      return;
    }
  }
  result = std::move(trial);
}

Map_result Mapper::run() {
  Map_result result;
  const auto nodes = g_.nodes.size();
  if (opt_.control == &opt_ || (opt_.control && opt_.control->control)
      || std::ranges::any_of(opt_.critical_roots, [nodes](uint32_t root) { return root / 2 >= nodes; }) || g_.sources.size() < g_.latches
      || g_.outputs.size() < g_.latches || (!opt_.arrival.empty() && opt_.arrival.size() != g_.sources.size())
      || (!opt_.input_slew_ps.empty() && opt_.input_slew_ps.size() != g_.sources.size())
      || (!opt_.required.empty() && opt_.required.size() != g_.outputs.size())) {
    result.reason = "the subject graph and the mapping options disagree on the boundary";
    return result;
  }
  cut_begin_.assign(nodes + 1, 0);
  impl_.assign(2 * nodes, {});
  if (opt_.depth_max) {
    depth_.assign(2 * nodes, 0);
    depth_limit_.assign(2 * nodes, kNone);
  }
  arr_.assign(2 * nodes, 0);
  flow_.assign(2 * nodes, 0);
  req_.assign(2 * nodes, kInf);
  est_.assign(2 * nodes, 0);
  refs_.assign(2 * nodes, 0);
  // The first reference estimate is the fanout in the subject graph, for both phases. An alternative structure is
  // no load on the cones of the outputs: its nodes count as readers only inside the alternative.
  if (!g_.choices.empty()) {
    primary_.assign(nodes, false);
    for (const auto out : g_.outputs) {
      if (out != Subject::kUndriven && out >> 1U < nodes) {
        primary_[out >> 1U] = true;
      }
    }
    for (uint32_t node = static_cast<uint32_t>(nodes); --node;) {
      const auto& n = g_.nodes[node];
      if (primary_[node] && (n.kind == Subject::Kind::and2 || n.kind == Subject::Kind::xor2)) {
        for (const auto lit : n.in) {
          if (lit >> 1U < node) {
            primary_[lit >> 1U] = true;
          }
        }
      }
    }
  }
  const auto is_gate = [&](uint32_t node) { return g_.nodes[node].kind == Subject::Kind::and2 || g_.nodes[node].kind == Subject::Kind::xor2; };
  for (uint32_t node = 1; node < nodes; ++node) {
    const auto& n = g_.nodes[node];
    if (is_gate(node)) {
      for (const auto lit : n.in) {
        if (lit >> 1U >= node || lit < 2) {
          result.reason = "the subject graph is not in topological order";
          return result;
        }
        if (primary_.empty() || primary_[node] || !primary_[lit >> 1U]) {
          est_[lit & ~1U] += 1;
        }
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
  // Price the initial cover before computing the inverted phases of the inputs.
  price_color(3. * inv_.area);
  for (size_t i = 0; i < g_.sources.size(); ++i) {
    const auto v = 2 * g_.sources[i];
    impl_[v] = {Kind::source, kNone, nullptr};
    if (opt_.depth_max && i < opt_.input_depth.size()) {
      depth_[v] = opt_.input_depth[i];
    }
    arr_[v] = opt_.arrival.empty() ? 0.0F : static_cast<float>(opt_.arrival[i]);
    flow_[v] = tree_flow(v, nullptr);
    set_inverter(v + 1);
  }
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
  // The cells behind a cover: its fanout trees and drive strengths, then its area and its time. False when the
  // sizing is refused.
  const auto finish = [&](Map_result& r) {
    r.stats.buffers = buffer_fanout(r.netlist, lib_, opt_.max_fanout);
    r.roots.resize(r.netlist.cells.size(), Map_result::kNoRoot);  // the buffers of a tree realize no node
    // The measured wire of a literal loads the cell that realizes it now.
    auto wires = cover_wires(r);
    if (opt_.size && (opt_.target > 0 || !opt_.required.empty())) {
      Size_options sizing;
      sizing.wire_ff = wires.load;
      sizing.target = opt_.target;
      sizing.arrival = opt_.arrival;
      sizing.input_slew_ps = opt_.input_slew_ps;
      sizing.required = opt_.required;
      sizing.output_load_ff = opt_.output_load_ff;
      sizing.admit = opt_.admit;
      const auto sized = size_netlist(r.netlist, lib_, sizing);
      if (sized.refused) {
        return false;
      }
      r.stats.upsized = sized.upsized;
      r.stats.downsized = sized.downsized;
      r.stats.swapped = sized.swapped;
      if (opt_.color_wire > 0 || !opt_.wire_by_fanout.empty()) {
        wires = cover_wires(r);
      }
    }
    r.stats.gates = static_cast<uint32_t>(r.netlist.cells.size());
    for (const auto& cell : r.netlist.cells) {
      r.stats.area += lib_.cells().type(cell.type).area;
      if (cell.fanins.empty()) {
        --r.stats.gates;  // a constant is no cell
      }
    }
    // The trees synthesis builds after mapping are priced here as the cover priced them: a net over the cap is timed
    // behind its tree, not as one unbuffered load.
    record_timing(r, wires);
    r.ok = true;
    return true;
  };
  // Area recovery prices a cover cell by cell at reference loads, and the cover it ends on is not always the smaller
  // one once the cells are rewritten, sized and timed. The cover of the first area round is finished and measured
  // too: of two covers that meet the budget, the smaller one is kept. The last cover stays when it misses: the
  // budget of a region is an estimate, and a small miss here is often none in the design. A cover whose cells miss
  // the budget at their reference loads is not finished twice: loaded, it misses as well. False when the sizing
  // of the early cover is refused: the mapping is abandoned, as for the last cover.
  std::optional<Map_result> early;
  const auto planned = [&] {
    std::vector<double> times;
    for (const auto out : g_.outputs) {
      times.push_back(driven(out) ? arr_[out] : 0);
    }
    return times;
  };
  const auto keep_early = [&] {
    if (!opt_.early_cover || protect() || opt_.control || !lib_.timed() || opt_.target <= 0 || !opt_.required.empty()) {
      return true;
    }
    for (const auto out : g_.outputs) {
      if (driven(out) && arr_[out] > opt_.target) {
        return true;
      }
    }
    Map_result r;
    r.stats = result.stats;
    r.stats.planned = planned();
    emit(r);
    if (opt_.peephole) {
      Peephole_options rewrite;
      rewrite.target = opt_.target;
      rewrite.arrival = opt_.arrival;
      rewrite.input_slew_ps = opt_.input_slew_ps;
      rewrite.output_load_ff = opt_.output_load_ff;
      r.stats.peephole = peephole(r.netlist, r.roots, lib_, rewrite);
      if (r.stats.peephole.rewrites() > 0) {
        r.stats.inverters = 0;
        for (const auto& cell : r.netlist.cells) {
          r.stats.inverters += cell.type == lib_.inverter() ? 1 : 0;
        }
      }
    }
    if (!finish(r)) {
      return false;
    }
    early = std::move(r);
    return true;
  };
  Map_result baseline;
  std::vector<double> bounds;
  if (protect()) {
    emit(baseline);
    auto& fastest = result.stats.fastest;
    fastest = measure(baseline);
    const auto worst = fastest.arrival.empty() ? 0.0 : *std::ranges::max_element(fastest.arrival);
    for (size_t i = 0; i < fastest.arrival.size(); ++i) {
      bounds.push_back(bound(i, fastest.arrival[i], fastest.depth[i], worst));
    }
  }
  // --- area recovery under the required times of the cover before it ---
  for (uint32_t round = 0; round < opt_.flow_rounds + opt_.exact_rounds; ++round) {
    const bool exact = round >= opt_.flow_rounds;
    if (!exact) {
      for (size_t v = 2; v < est_.size(); ++v) {
        est_[v] = std::max(1.0F, (est_[v] + 2.0F * static_cast<float>(refs_[v])) / 3.0F);
      }
      for (const auto source : g_.sources) {
        flow_[2 * source] = tree_flow(2 * source, nullptr);
        set_inverter(2 * source + 1);
      }
      // The cuts are rebuilt for area, node by node: a node reads the new cuts of its fanins, and until it is
      // reached its phases still name cuts of the round before.
      if (!opt_.select_cuts) {
        previous_.swap(cuts_);
        cuts_.clear();
      }
    }
    uint32_t retired = 0;
    for (uint32_t node = 1; node < nodes; ++node) {
      const auto prior_end = cut_begin_[node + 1];
      if (!exact && !opt_.select_cuts) {
        cut_begin_[node + 1] = cut_begin_[node];
      }
      if (!is_gate(node)) {
        continue;
      }
      if (!admitted(node)) {
        return refused();
      }
      if (exact && !primary_.empty() && !primary_[node] && !refs_[2 * node] && !refs_[2 * node + 1]) {
        // An alternative outside the cover keeps its area-flow cells. Pricing it exactly would walk its whole
        // unreferenced cone for every cut; the node that may adopt it prices that cone once. By the time of this round: the
        // cells in front of it may have become slower.
        retime(node);
        continue;
      }
      if (!exact && !opt_.select_cuts) {
        std::array<Cut, 2> held;
        size_t count = 0;
        for (unsigned phase = 0; phase < 2; ++phase) {
          if (const auto& impl = impl_[2 * node + phase]; impl.kind == Kind::gate) {
            held[count++] = previous_[impl.cut - retired];
          }
        }
        // Only this node's phases can still refer to its old cuts.
        // Fanins and all subsequent lookups use the rebuilt cuts.
        while (retired < prior_end) {
          previous_.pop_front();
          ++retired;
        }
        enumerate(node, Mode::flow, std::span<const Cut>(held.data(), count));
      }
      if (!(exact ? select_exact(node) : select(node, Mode::flow))) {
        return unmapped(node);
      }
    }
    cover();
    if (round == 0 && opt_.flow_rounds + opt_.exact_rounds > 1 && !keep_early()) {
      return refused();
    }
  }
  result.stats.exact_steps = exact_steps_;
  result.stats.planned = planned();
  emit(result);
  const auto restore = [&] {
    result.netlist = std::move(baseline.netlist);
    result.roots = std::move(baseline.roots);
    result.stats.inverters = baseline.stats.inverters;
  };
  if (protect()) {
    auto& recovered = result.stats.recovered;
    recovered = measure(result);
    if (!within_bounds(recovered, bounds, result.stats.fastest)) {
      const auto& initial = result.stats.fastest;
      std::vector<bool> failed(bounds.size());
      for (size_t i = 0; i < bounds.size(); ++i) {
        failed[i] = recovered.arrival[i] > bounds[i] + kEps || (opt_.depth_max && recovered.depth[i] > std::max(initial.depth[i], limit_at(i)));
        result.stats.restored_outputs += failed[i];
      }
      recovered.rejected = true;
      for (const bool share : {true, false}) {
        auto mixed = splice_covers(baseline, result, failed, share, lib_.inverter());
        if (mixed.netlist.cells.size() < baseline.netlist.cells.size() && within_bounds(measure(mixed), bounds, initial)) {
          baseline = std::move(mixed);
          recovered.rejected = false;
          break;
        }
      }
      if (recovered.rejected) {
        result.stats.restored_outputs = static_cast<uint32_t>(bounds.size());
      }
      restore();
    }
  }
  if (opt_.peephole) {
    if (protect()) {
      baseline.netlist = result.netlist;
      baseline.roots = result.roots;
      baseline.stats.inverters = result.stats.inverters;
    }
    Peephole_options rewrite;
    rewrite.target = opt_.target;
    rewrite.arrival = opt_.arrival;
    rewrite.input_slew_ps = opt_.input_slew_ps;
    rewrite.fixed_bounds = protect();
    rewrite.required = protect() ? bounds : opt_.required;
    rewrite.output_load_ff = opt_.output_load_ff;
    result.stats.peephole = peephole(result.netlist, result.roots, lib_, rewrite);
    if (protect()) {
      auto& rewritten = result.stats.rewritten;
      rewritten = measure(result);
      if (!within_bounds(rewritten, bounds, result.stats.fastest)) {
        rewritten.rejected = true;
        restore();
        result.stats.peephole = {};
      }
    }
    if (result.stats.peephole.rewrites() > 0) {
      result.stats.inverters = 0;
      for (const auto& cell : result.netlist.cells) {
        result.stats.inverters += cell.type == lib_.inverter() ? 1 : 0;
      }
    }
  }
  if (!finish(result)) {
    return refused();
  }
  if (early && early->stats.delay <= opt_.target && result.stats.delay <= opt_.target && early->stats.area < result.stats.area) {
    result = std::move(*early);
    result.stats.early_cover = true;
    result.stats.exact_steps = exact_steps_;
  }
  if (opt_.control) {
    auto original = Mapper(g_, lib_, *opt_.control).run();
    if (original.refused) {
      return original;
    }
    if (original.ok) {
      original.stats.fastest = result.stats.fastest;
      original.stats.recovered = result.stats.recovered;
      original.stats.rewritten = result.stats.rewritten;
      compare_covers(original, result);
      return original;
    }
  }
  return result;
}

}  // namespace

Map_result map(const Subject& subject, const Match_library& library, const Map_options& options) { return Mapper(subject, library, options).run(); }

Netlist_timing time_netlist(const synth::Cell_netlist& net, const Match_library& lib, std::span<const double> arrival, std::span<const double> output_load_ff,
                            std::span<const double> input_slew_ps, std::span<const double> wire_ff, std::span<const double> wire_delay_ps,
                            uint32_t virtual_fanout, std::span<const uint32_t> input_depth, std::vector<Delay_parts>* parts, bool relieved, bool choose_trees) {
  using Cells = synth::Cell_netlist;
  const auto buffers = relieved && lib.timed() && lib.buffer() ? lib.sizes(*lib.buffer()) : std::span<const uint32_t>{};
  Netlist_timing timing;
  const auto signals = net.signals.size();
  std::vector<double> load(signals, 0), arr(signals, 0), slew(signals, lib.reference_slew_ps());
  std::vector<uint32_t> depth(signals, 0), pending(net.cells.size(), 0);
  std::vector<std::vector<uint32_t>> readers(signals);
  std::vector<uint32_t> loads(virtual_fanout >= 2 ? signals : 0);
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
      if (!loads.empty()) {
        ++loads[s];
      }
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
      if (!loads.empty()) {
        ++loads[s];
      }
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
  for (size_t i = 0; i < input_depth.size() && i < net.sources.size(); ++i) {
    depth[net.sources[i]] = input_depth[i];
  }
  // Account along the actual latest branch, independently of the deepest
  // branch. A different predecessor can win at each recovery step.
  std::vector<Delay_parts> costs;
  if (parts) {
    parts->clear();
    costs.resize(signals);
    for (size_t i = 0; i < signals; ++i) {
      costs[i].launch = arr[i];
    }
  }
  std::vector<float> trees(buffers.empty() ? loads.size() : signals);
  for (size_t s = 0; s < loads.size(); ++s) {
    if (loads[s] <= virtual_fanout && (!choose_trees || loads[s] < 3)) {
      continue;
    }
    const auto c = net.signals[s].index;
    const bool cell = net.signals[s].kind == Cells::Kind::cell;
    const float wire = cell && c < wire_ff.size() ? wire_ff[c] : 0;
    const auto* driver = choose_trees && cell && net.cells[c].type < lib.size() ? &lib.gate(net.cells[c].type) : nullptr;
    const auto cost = price_tree(lib, virtual_fanout, loads[s], load[s] - wire, wire, driver);
    load[s] = cost.load;
    trees[s] = cost.delay;
    if (!cell) {
      arr[s] += cost.delay;
      if (parts) {
        costs[s].buffer = cost.delay;
      }
    }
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
      if (!buffers.empty()) {
        const auto slowest = [&](const Gate& driver, double ff) {
          float delay = 0;
          for (unsigned p = 0; p < driver.pins; ++p) {
            delay = std::max(delay, driver.loaded_delay(p, lib.reference_slew_ps(), static_cast<float>(ff)));
          }
          return delay;
        };
        auto best = slowest(gate, load[out]);
        auto root = load[out];
        float behind = 0;
        for (const auto id : buffers) {
          const auto& buffer = lib.gate(id);
          const auto after = slowest(buffer, load[out]), all = slowest(gate, buffer.cap[0]) + after;
          if (all < best) {
            best = all;
            behind = after;
            root = buffer.cap[0];
          }
        }
        load[out] = root;
        trees[out] += behind;
      }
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
        if (arr[in] + delay >= a) {
          a = arr[in] + delay;
          if (parts) {
            costs[out] = costs[in];
            (lib.cells().is_identity(cell.type) ? costs[out].buffer : costs[out].logic) += delay;
          }
        }
        s = std::max(s, out_slew);
        d = std::max(d, depth[in] + 1);
      }
      arr[out] = a + (c < wire_delay_ps.size() ? wire_delay_ps[c] : 0.0);
      if (parts) {
        costs[out].wire += arr[out] - a;
        costs[out].buffer += trees.empty() ? 0 : trees[out];
      }
      if (!trees.empty()) {
        arr[out] += trees[out];
      }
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
    if (parts) {
      parts->push_back(net.outputs[i] == Cells::kNone ? Delay_parts{} : costs[net.outputs[i]]);
    }
    timing.output_depth.push_back(net.outputs[i] == Cells::kNone ? 0 : depth[net.outputs[i]]);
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
    if (parts) {
      parts->push_back(latch.d == Cells::kNone ? Delay_parts{} : costs[latch.d]);
    }
    timing.output_depth.push_back(latch.d == Cells::kNone ? 0 : depth[latch.d]);
    timing.delay = std::max(timing.delay, timing.arrival.back());
    if (latch.d != Cells::kNone) {
      timing.depth = std::max(timing.depth, depth[latch.d]);
    }
  }
  return timing;
}

}  // namespace livehd::tmap
