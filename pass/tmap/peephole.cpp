// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "peephole.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <optional>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "mapper.hpp"

namespace livehd::tmap {
namespace {

using Cells = synth::Cell_netlist;
constexpr uint32_t kNone = Cells::kNone;
constexpr uint32_t kInner = kNone - 1;  // a root fanin that reads the new inner cell
constexpr double kAreaEps = 1e-6;
constexpr double kTimeEps = 1e-6;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr unsigned kMaxCone = 8;  // bound of Peephole_options::cone_cells

// The function of a cell of truth table `truth` over `k` input functions.
uint64_t cell_function(uint64_t truth, unsigned k, const std::array<uint64_t, kMaxLeaves>& in) {
  uint64_t out = 0;
  for (unsigned m = 0; m < (1U << k); ++m) {
    if (((truth >> m) & 1U) == 0) {
      continue;
    }
    uint64_t term = ~uint64_t{0};
    for (unsigned i = 0; i < k; ++i) {
      term &= ((m >> i) & 1U) != 0 ? in[i] : ~in[i];
    }
    out |= term;
  }
  return out;
}

// The cheapest cell computing `truth` (a replicated table of exactly `k` variables) with no input complemented.
const Match* plain(const Match_library& lib, uint64_t truth, unsigned k) {
  for (const auto& match : lib.matches(truth, k)) {
    if (match.neg == 0) {
      return &match;
    }
  }
  return nullptr;
}

// f = root(inner(bound leaves), free leaves): every cofactor of f on an assignment of the free leaves is constant, h
// or the complement of h, over the bound leaves (Ashenhurst-Curtis with one wire between the two cells).
struct Recipe {
  const Match* inner = nullptr;  // over the bound leaves, in order
  const Match* root = nullptr;   // variable 0: the inner output; variable j + 1: free leaf j
  std::array<uint8_t, kMaxLeaves> bound{}, free{};
  uint8_t b = 0, f = 0;
  double area = kInf;
};

std::optional<Recipe> decompose(const Match_library& lib, uint64_t truth, unsigned n) {
  std::optional<Recipe> best;
  if (n < 3) {
    return best;
  }
  for (uint32_t mask = 1; mask + 1 < (1U << n); ++mask) {
    if (std::popcount(mask) < 2) {
      continue;
    }
    Recipe r;
    for (unsigned i = 0; i < n; ++i) {
      if (((mask >> i) & 1U) != 0) {
        r.bound[r.b++] = static_cast<uint8_t>(i);
      } else {
        r.free[r.f++] = static_cast<uint8_t>(i);
      }
    }
    const uint64_t full = (uint64_t{1} << (1U << r.b)) - 1;  // at most 5 bound leaves
    std::array<uint64_t, 32> cofactor{};
    std::optional<uint64_t> h;
    bool valid = true;
    for (uint32_t outer = 0; outer < (1U << r.f) && valid; ++outer) {
      uint32_t base = 0;
      for (unsigned j = 0; j < r.f; ++j) {
        base |= ((outer >> j) & 1U) << r.free[j];
      }
      uint64_t c = 0;
      for (uint32_t inner = 0; inner < (1U << r.b); ++inner) {
        uint32_t x = base;
        for (unsigned i = 0; i < r.b; ++i) {
          x |= ((inner >> i) & 1U) << r.bound[i];
        }
        c |= ((truth >> x) & 1U) << inner;
      }
      cofactor[outer] = c;
      if (c == 0 || c == full) {
        continue;
      }
      if (!h) {
        h = c;
      } else if (c != *h && c != (*h ^ full)) {
        valid = false;
      }
    }
    if (!valid || !h) {
      continue;
    }
    for (const bool inverted : {false, true}) {
      const auto* inner = plain(lib, replicate(inverted ? *h ^ full : *h, r.b), r.b);
      if (inner == nullptr) {
        continue;
      }
      uint64_t root_truth = 0;
      for (uint32_t outer = 0; outer < (1U << r.f); ++outer) {
        for (uint32_t v = 0; v < 2; ++v) {
          const uint64_t c = cofactor[outer];
          const bool value = c == 0 ? false : c == full ? true : ((v != 0) != inverted) != (c != *h);
          root_truth |= uint64_t{value ? 1U : 0U} << ((outer << 1U) | v);
        }
      }
      const auto* root = plain(lib, replicate(root_truth, r.f + 1U), r.f + 1U);
      if (root == nullptr) {
        continue;
      }
      const double area = lib.gate(inner->gate).area + lib.gate(root->gate).area;
      if (best && area >= best->area - kAreaEps) {
        continue;
      }
      r.inner = inner;
      r.root = root;
      r.area = area;
      best = r;
    }
  }
  return best;
}

class Peephole {
public:
  Peephole(Cells& net, std::vector<uint32_t>& roots, const Match_library& lib, const Peephole_options& opt) : net_(net), roots_(roots), lib_(lib), opt_(opt) {}

  Peephole_stats run();

private:
  struct Arc {
    double delay = 1, slew = 0;
  };
  struct Cone {
    std::array<uint32_t, kMaxLeaves> leaves{};  // signals, sorted
    std::array<uint32_t, kMaxCone> cells{};     // cells[0] is the root
    uint8_t k = 0, n = 0;
  };
  // One rewrite of a root cell: its new type and fanins, an optional inner cell, the cells that leave.
  struct Plan {
    double gain = -kInf;
    uint32_t type = 0, inner_type = 0;
    std::array<uint32_t, kMaxLeaves> fanins{}, inner_fanins{};
    uint8_t pins = 0, inner_pins = 0;
    bool inner = false;
    std::array<uint32_t, kMaxCone> removed{};  // besides the root
    uint8_t gone = 0;
    // From the check: the root's arrival and slew, the inner cell's, and each pin's delay.
    double arr = 0, slew = 0, inner_arr = 0, inner_slew = 0;
    std::array<double, kMaxLeaves> delay{}, inner_delay{};
  };
  struct Swap {  // a cell that changes type and fanins, keeping its output
    uint32_t cell = 0, type = 0;
    std::array<uint32_t, kMaxLeaves> fanins{};
    uint8_t pins = 0;
    double arr = 0, slew = 0;
    std::array<double, kMaxLeaves> delay{};
  };

  Cells& net_;
  std::vector<uint32_t>& roots_;
  const Match_library& lib_;
  const Peephole_options& opt_;
  std::vector<uint8_t> active_;                                      // per cell
  std::vector<std::vector<std::pair<uint32_t, uint32_t>>> readers_;  // per signal: (cell, pin) of active cells
  std::vector<uint32_t> external_;                                   // per signal: outputs and latch inputs reading it
  std::vector<uint32_t> order_;                                      // active cells, fanins first
  std::vector<double> arr_, slew_, load_, req_;                      // per signal
  double guard_ = 0;
  absl::flat_hash_map<std::pair<uint64_t, unsigned>, std::optional<Recipe>> recipes_;
  Peephole_stats stats_;

  [[nodiscard]] bool is_gate(uint32_t type) const { return type < lib_.size() && lib_.gate(type).pins > 0; }
  [[nodiscard]] double area(uint32_t type) const { return lib_.cells().type(type).area; }
  [[nodiscard]] double cap(uint32_t type, unsigned pin) const { return type < lib_.size() ? lib_.gate(type).cap[pin] : 0.0; }
  [[nodiscard]] uint32_t driver(uint32_t signal) const {
    return signal < net_.signals.size() && net_.signals[signal].kind == Cells::Kind::cell ? net_.signals[signal].index : kNone;
  }
  [[nodiscard]] bool critical(uint32_t signal) const { return req_[signal] - arr_[signal] < guard_; }
  // An output may get later only while it keeps the guard band.
  [[nodiscard]] bool in_time(uint32_t signal, double arr) const { return arr <= arr_[signal] + kTimeEps || arr <= req_[signal] - guard_; }
  [[nodiscard]] bool plain_fanins(uint32_t cell) const {
    return net_.cells[cell].fanins.size() <= kMaxLeaves && std::ranges::none_of(net_.cells[cell].fanins, [](uint32_t s) { return s == kNone; });
  }

  [[nodiscard]] Arc arc(uint32_t type, unsigned pin, double slew, double load) const;
  void topological(std::vector<uint32_t>& order) const;
  void rebuild();
  uint64_t cone_truth(const Cone& cone, uint32_t signal, std::array<uint64_t, kMaxCone>& memo, uint32_t& done) const;
  bool check(uint32_t root, Plan& plan) const;
  void detach(uint32_t cell);
  void attach(uint32_t cell);
  void apply(uint32_t root, const Plan& plan);
  // The cell `cell` reading `to` where it reads `from`, as the cell of the function with those inputs complemented.
  std::optional<Swap> flip_reader(uint32_t cell, uint32_t from, uint32_t to) const;
  bool time_swap(Swap& swap, uint32_t moved, double moved_arr, double moved_slew) const;
  void commit(const Swap& swap);
  uint32_t collapse();
  uint32_t absorb_inputs();
  uint32_t absorb_outputs();
  void finish();
};

Peephole::Arc Peephole::arc(uint32_t type, unsigned pin, double slew, double load) const {
  Arc a;
  a.slew = lib_.reference_slew_ps();
  if (!lib_.timed() || type >= lib_.size()) {
    return a;
  }
  const auto& gate = lib_.gate(type);
  liberty::timing::Query query;
  query.input_slew_ps = slew;
  query.output_load_ff = load;
  a.delay = gate.arcs[pin].delay.empty() ? gate.delay[pin] : 0;
  for (const auto& table : gate.arcs[pin].delay) {
    a.delay = std::max(a.delay, table.lookup(query));
  }
  double out = 0;
  for (const auto& table : gate.arcs[pin].slew) {
    out = std::max(out, table.lookup(query));
  }
  if (out > 0) {
    a.slew = out;
  }
  return a;
}

// The active cells, each after the cells it reads, otherwise in cell order (so an untouched netlist keeps its order).
void Peephole::topological(std::vector<uint32_t>& order) const {
  order.clear();
  std::vector<uint8_t> state(net_.cells.size(), 0);
  std::vector<std::pair<uint32_t, uint32_t>> stack;
  for (uint32_t start = 0; start < net_.cells.size(); ++start) {
    if (active_[start] == 0 || state[start] != 0) {
      continue;
    }
    state[start] = 1;
    stack.emplace_back(start, 0);
    while (!stack.empty()) {
      const auto [c, p] = stack.back();
      if (p < net_.cells[c].fanins.size()) {
        ++stack.back().second;
        const auto d = driver(net_.cells[c].fanins[p]);
        if (d != kNone && active_[d] != 0 && state[d] == 0) {
          state[d] = 1;
          stack.emplace_back(d, 0);
        }
        continue;
      }
      state[c] = 2;
      order.push_back(c);
      stack.pop_back();
    }
  }
}

void Peephole::rebuild() {
  const auto signals = net_.signals.size();
  readers_.assign(signals, {});
  external_.assign(signals, 0);
  load_.assign(signals, 0.0);
  for (uint32_t c = 0; c < net_.cells.size(); ++c) {
    if (active_[c] == 0) {
      continue;
    }
    const auto& cell = net_.cells[c];
    for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
      if (const auto s = cell.fanins[p]; s != kNone) {
        readers_[s].emplace_back(c, p);
        load_[s] += cap(cell.type, p);
      }
    }
  }
  std::vector<uint32_t> boundary;  // outputs, then latch inputs
  boundary.reserve(net_.outputs.size() + net_.latches.size());
  boundary.insert(boundary.end(), net_.outputs.begin(), net_.outputs.end());
  for (const auto& latch : net_.latches) {
    boundary.push_back(latch.d);
  }
  for (size_t at = 0; at < boundary.size(); ++at) {
    if (const auto s = boundary[at]; s != kNone) {
      ++external_[s];
      load_[s] += at < opt_.output_load_ff.size() ? opt_.output_load_ff[at] : lib_.reference_load_ff();
    }
  }
  topological(order_);
  arr_.assign(signals, 0.0);
  slew_.assign(signals, lib_.reference_slew_ps());
  const auto inputs = net_.sources.size();
  for (size_t i = 0; i < inputs + net_.latches.size(); ++i) {
    const auto s = i < inputs ? net_.sources[i] : net_.latches[i - inputs].q;
    if (i < opt_.arrival.size()) {
      arr_[s] = opt_.arrival[i];
    }
    if (i < opt_.input_slew_ps.size()) {
      slew_[s] = opt_.input_slew_ps[i];
    }
  }
  for (const auto c : order_) {
    const auto& cell = net_.cells[c];
    double a = 0, s = 0;
    for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
      if (const auto in = cell.fanins[p]; in != kNone) {
        const auto t = arc(cell.type, p, slew_[in], load_[cell.output]);
        a = std::max(a, arr_[in] + t.delay);
        s = std::max(s, t.slew);
      }
    }
    arr_[cell.output] = a;
    slew_[cell.output] = s > 0 ? s : lib_.reference_slew_ps();
  }
  // Preserve frozen per-output bounds across every rebuild. Legacy mode shares the worst miss.
  double worst = 0;
  for (const auto s : boundary) {
    if (s != kNone) {
      worst = std::max(worst, arr_[s]);
    }
  }
  const auto wanted = [&](size_t at) { return at < opt_.required.size() ? opt_.required[at] : opt_.target > 0 ? opt_.target : worst; };
  double miss = 0;
  for (size_t at = 0; at < boundary.size(); ++at) {
    if (!opt_.fixed_bounds && boundary[at] != kNone) {
      miss = std::max(miss, arr_[boundary[at]] - wanted(at));
    }
  }
  req_.assign(signals, kInf);
  double latest = 0;
  for (size_t at = 0; at < boundary.size(); ++at) {
    if (const auto s = boundary[at]; s != kNone) {
      req_[s] = std::min(req_[s], wanted(at) + miss);
      latest = std::max(latest, wanted(at) + miss);
    }
  }
  guard_ = opt_.guard * latest;
  if (!lib_.timed()) {
    guard_ = std::max(guard_, 1.0);
  }
  if (opt_.fixed_bounds) {
    // The bound already contains the guard. Protect inputs exactly at it as well.
    guard_ = kTimeEps;
  }
  for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
    const auto& cell = net_.cells[*it];
    if (req_[cell.output] == kInf) {
      continue;
    }
    for (uint32_t p = 0; p < cell.fanins.size(); ++p) {
      if (const auto in = cell.fanins[p]; in != kNone) {
        req_[in] = std::min(req_[in], req_[cell.output] - arc(cell.type, p, slew_[in], load_[cell.output]).delay);
      }
    }
  }
}

uint64_t Peephole::cone_truth(const Cone& cone, uint32_t signal, std::array<uint64_t, kMaxCone>& memo, uint32_t& done) const {
  for (unsigned i = 0; i < cone.k; ++i) {
    if (cone.leaves[i] == signal) {
      return kVar[i];
    }
  }
  unsigned j = 0;
  while (j < cone.n && net_.cells[cone.cells[j]].output != signal) {
    ++j;
  }
  if (j == cone.n) {
    return 0;  // not reached: every fanin of a cone cell is a leaf or a cone cell
  }
  if (((done >> j) & 1U) == 0) {
    const auto& cell = net_.cells[cone.cells[j]];
    std::array<uint64_t, kMaxLeaves> in{};
    for (unsigned p = 0; p < cell.fanins.size(); ++p) {
      in[p] = cone_truth(cone, cell.fanins[p], memo, done);
    }
    memo[j] = cell_function(lib_.gate(cell.type).truth, static_cast<unsigned>(cell.fanins.size()), in);
    done |= 1U << j;
  }
  return memo[j];
}

// Times a plan against the arrivals and required times as they stand: the root's net may not get later unless it
// keeps the guard band, and a net with less slack than the guard band may not carry more load.
bool Peephole::check(uint32_t root, Plan& plan) const {
  const auto out = net_.cells[root].output;
  const auto& root_gate = lib_.gate(plan.type);
  plan.inner_arr = 0;
  plan.inner_slew = lib_.reference_slew_ps();
  if (plan.inner) {
    double inner_load = 0;
    for (unsigned p = 0; p < plan.pins; ++p) {
      inner_load += plan.fanins[p] == kInner ? root_gate.cap[p] : 0.0;
    }
    double s = 0;
    for (unsigned p = 0; p < plan.inner_pins; ++p) {
      const auto in = plan.inner_fanins[p];
      const auto t = arc(plan.inner_type, p, slew_[in], inner_load);
      plan.inner_delay[p] = t.delay;
      plan.inner_arr = std::max(plan.inner_arr, arr_[in] + t.delay);
      s = std::max(s, t.slew);
    }
    if (s > 0) {
      plan.inner_slew = s;
    }
  }
  plan.arr = 0;
  double s = 0;
  for (unsigned p = 0; p < plan.pins; ++p) {
    const auto in = plan.fanins[p];
    const bool inner = in == kInner;
    const auto t = arc(plan.type, p, inner ? plan.inner_slew : slew_[in], load_[out]);
    plan.delay[p] = t.delay;
    plan.arr = std::max(plan.arr, (inner ? plan.inner_arr : arr_[in]) + t.delay);
    s = std::max(s, t.slew);
  }
  plan.slew = s > 0 ? s : lib_.reference_slew_ps();
  if (!in_time(out, plan.arr)) {
    return false;
  }
  if (!lib_.timed()) {
    return true;
  }
  // The load each leaf gains: the pins that read it after, less the pins of the root and the leaving cells before.
  std::array<std::pair<uint32_t, double>, 3 * kMaxLeaves * kMaxCone> delta;
  size_t used = 0;
  const auto add = [&](uint32_t signal, double ff) {
    for (size_t i = 0; i < used; ++i) {
      if (delta[i].first == signal) {
        delta[i].second += ff;
        return;
      }
    }
    if (used < delta.size()) {
      delta[used++] = {signal, ff};
    }
  };
  const auto leave = [&](uint32_t cell) {
    const auto& c = net_.cells[cell];
    for (unsigned p = 0; p < c.fanins.size(); ++p) {
      add(c.fanins[p], -cap(c.type, p));
    }
  };
  leave(root);
  for (unsigned i = 0; i < plan.gone; ++i) {
    leave(plan.removed[i]);
  }
  for (unsigned p = 0; p < plan.pins; ++p) {
    if (plan.fanins[p] != kInner) {
      add(plan.fanins[p], cap(plan.type, p));
    }
  }
  for (unsigned p = 0; p < plan.inner_pins && plan.inner; ++p) {
    add(plan.inner_fanins[p], cap(plan.inner_type, p));
  }
  for (size_t i = 0; i < used; ++i) {
    if (delta[i].second > kTimeEps && critical(delta[i].first)) {
      return false;
    }
  }
  return true;
}

void Peephole::detach(uint32_t cell) {
  const auto& c = net_.cells[cell];
  for (uint32_t p = 0; p < c.fanins.size(); ++p) {
    const auto s = c.fanins[p];
    if (s == kNone) {
      continue;
    }
    auto& list = readers_[s];
    if (const auto it = std::ranges::find(list, std::pair<uint32_t, uint32_t>{cell, p}); it != list.end()) {
      *it = list.back();
      list.pop_back();
    }
    load_[s] -= cap(c.type, p);
  }
}

void Peephole::attach(uint32_t cell) {
  const auto& c = net_.cells[cell];
  for (uint32_t p = 0; p < c.fanins.size(); ++p) {
    if (const auto s = c.fanins[p]; s != kNone) {
      readers_[s].emplace_back(cell, p);
      load_[s] += cap(c.type, p);
    }
  }
}

void Peephole::apply(uint32_t root, const Plan& plan) {
  for (unsigned i = 0; i < plan.gone; ++i) {
    detach(plan.removed[i]);
    active_[plan.removed[i]] = 0;
    ++stats_.removed;
  }
  detach(root);
  const auto out = net_.cells[root].output;
  uint32_t inner_signal = kNone;
  if (plan.inner) {
    const auto id = static_cast<uint32_t>(net_.cells.size());
    inner_signal = static_cast<uint32_t>(net_.signals.size());
    net_.signals.push_back({Cells::Kind::cell, id});
    Cells::Cell cell;
    cell.type = plan.inner_type;
    cell.fanins.assign(plan.inner_fanins.begin(), plan.inner_fanins.begin() + plan.inner_pins);
    cell.output = inner_signal;
    net_.cells.push_back(std::move(cell));
    roots_.push_back(Map_result::kNoRoot);
    active_.push_back(1);
    readers_.emplace_back();
    external_.push_back(0);
    load_.push_back(0.0);
    arr_.push_back(plan.inner_arr);
    slew_.push_back(plan.inner_slew);
    req_.push_back(kInf);
    attach(id);
    --stats_.removed;
  }
  auto& cell = net_.cells[root];
  cell.type = plan.type;
  cell.fanins.assign(plan.fanins.begin(), plan.fanins.begin() + plan.pins);
  for (auto& in : cell.fanins) {
    in = in == kInner ? inner_signal : in;
  }
  attach(root);
  arr_[out] = plan.arr;
  slew_[out] = plan.slew;
  for (unsigned p = 0; p < plan.pins; ++p) {
    const auto in = cell.fanins[p];
    req_[in] = std::min(req_[in], req_[out] - plan.delay[p]);
  }
  for (unsigned p = 0; p < plan.inner_pins && plan.inner; ++p) {
    const auto in = plan.inner_fanins[p];
    req_[in] = std::min(req_[in], req_[inner_signal] - plan.inner_delay[p]);
  }
}

uint32_t Peephole::collapse() {
  uint32_t changes = 0;
  const auto cone_cells = std::clamp<uint32_t>(opt_.cone_cells, 1, kMaxCone);
  std::vector<Cone> cones;
  const auto order = order_;
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    const auto g = *it;
    if (active_[g] == 0 || !is_gate(net_.cells[g].type) || !plain_fanins(g)) {
      continue;
    }
    Cone first;
    first.cells[first.n++] = g;
    {
      auto fanins = net_.cells[g].fanins;
      std::ranges::sort(fanins);
      fanins.erase(std::unique(fanins.begin(), fanins.end()), fanins.end());
      for (const auto s : fanins) {
        first.leaves[first.k++] = s;
      }
    }
    cones.assign(1, first);
    const auto out = net_.cells[g].output;
    Plan best;
    best.gain = kAreaEps;
    bool found = false;
    for (size_t at = 0; at < cones.size() && at < opt_.cones; ++at) {
      const Cone cone = cones[at];
      if (cone.n > 1) {
        std::array<uint64_t, kMaxCone> memo{};
        uint32_t done = 0;
        uint64_t truth = cone_truth(cone, out, memo, done);
        // Drop the leaves the function does not depend on.
        std::array<uint32_t, kMaxLeaves> leaves{};
        unsigned k = 0;
        for (unsigned i = 0; i < cone.k; ++i) {
          if (!depends_on(truth, i)) {
            continue;
          }
          if (k < i) {
            truth = swap_vars(truth, k, i);
          }
          leaves[k++] = cone.leaves[i];
        }
        // The cells that leave with the root: those whose readers all leave too and that no boundary reads.
        std::array<uint32_t, kMaxCone> gone{};
        unsigned count = 0;
        for (unsigned i = 1; i < cone.n; ++i) {
          gone[count++] = cone.cells[i];
        }
        for (bool shrunk = true; shrunk;) {
          shrunk = false;
          for (unsigned i = 0; i < count; ++i) {
            const auto s = net_.cells[gone[i]].output;
            const bool stays = external_[s] > 0 || std::ranges::any_of(readers_[s], [&](const auto& r) {
                                 return r.first != g && std::find(gone.begin(), gone.begin() + count, r.first) == gone.begin() + count;
                               });
            if (stays) {
              gone[i] = gone[--count];
              shrunk = true;
              break;
            }
          }
        }
        const bool duplicates = count + 1U < cone.n;  // a cone cell stays for other readers: its logic would be duplicated
        double freed = duplicates && !opt_.duplicate ? -kInf : area(net_.cells[g].type);
        for (unsigned i = 0; i < count; ++i) {
          freed += area(net_.cells[gone[i]].type);
        }
        const auto fill = [&](Plan& plan) {
          plan.gone = static_cast<uint8_t>(count);
          std::copy(gone.begin(), gone.begin() + count, plan.removed.begin());
        };
        if (k >= 1) {
          for (const auto& match : lib_.matches(truth, k)) {
            if (match.neg != 0) {
              continue;
            }
            const double gain = freed - lib_.gate(match.gate).area;
            if (gain <= best.gain + kAreaEps) {
              break;  // cheapest first
            }
            Plan plan;
            plan.gain = gain;
            plan.type = match.gate;
            plan.pins = static_cast<uint8_t>(k);
            for (unsigned i = 0; i < k; ++i) {
              plan.fanins[match.leaf_pin[i]] = leaves[i];
            }
            fill(plan);
            if (check(g, plan)) {
              best = plan;
              found = true;
              break;
            }
          }
        }
        if (cone.n >= 3 && k >= 3) {
          auto [entry, fresh] = recipes_.try_emplace(std::pair{truth, k});
          if (fresh) {
            entry->second = decompose(lib_, truth, k);
          }
          if (const auto& recipe = entry->second; recipe && freed - recipe->area > best.gain + kAreaEps) {
            Plan plan;
            plan.gain = freed - recipe->area;
            plan.inner = true;
            plan.inner_type = recipe->inner->gate;
            plan.inner_pins = recipe->b;
            for (unsigned i = 0; i < recipe->b; ++i) {
              plan.inner_fanins[recipe->inner->leaf_pin[i]] = leaves[recipe->bound[i]];
            }
            plan.type = recipe->root->gate;
            plan.pins = static_cast<uint8_t>(recipe->f + 1);
            plan.fanins[recipe->root->leaf_pin[0]] = kInner;
            for (unsigned j = 0; j < recipe->f; ++j) {
              plan.fanins[recipe->root->leaf_pin[j + 1]] = leaves[recipe->free[j]];
            }
            fill(plan);
            if (check(g, plan)) {
              best = plan;
              found = true;
            }
          }
        }
      }
      if (cone.n >= cone_cells) {
        continue;
      }
      // Grow towards the inputs: one more cell that drives a leaf, has few readers and no boundary reader.
      for (unsigned i = 0; i < cone.k && cones.size() < opt_.cones; ++i) {
        const auto leaf = cone.leaves[i];
        const auto d = driver(leaf);
        if (d == kNone || active_[d] == 0 || !is_gate(net_.cells[d].type) || !plain_fanins(d) || external_[leaf] > 0 || readers_[leaf].size() > opt_.readers
            || std::find(cone.cells.begin(), cone.cells.begin() + cone.n, d) != cone.cells.begin() + cone.n) {
          continue;
        }
        Cone grown = cone;
        grown.cells[grown.n++] = d;
        std::array<uint32_t, kMaxLeaves * kMaxCone> all{};
        unsigned total = 0;
        for (unsigned j = 0; j < grown.n; ++j) {
          for (const auto s : net_.cells[grown.cells[j]].fanins) {
            const auto from = driver(s);
            if (from == kNone || std::find(grown.cells.begin(), grown.cells.begin() + grown.n, from) == grown.cells.begin() + grown.n) {
              all[total++] = s;
            }
          }
        }
        std::sort(all.begin(), all.begin() + total);
        total = static_cast<unsigned>(std::unique(all.begin(), all.begin() + total) - all.begin());
        if (total > kMaxLeaves) {
          continue;
        }
        grown.k = static_cast<uint8_t>(total);
        std::copy(all.begin(), all.begin() + total, grown.leaves.begin());
        if (std::ranges::any_of(cones, [&](const Cone& seen) {
              return seen.k == grown.k && std::equal(seen.leaves.begin(), seen.leaves.begin() + seen.k, grown.leaves.begin());
            })) {
          continue;
        }
        cones.push_back(grown);
      }
    }
    if (found) {
      apply(g, best);
      ++(best.inner ? stats_.decomposed : stats_.collapsed);
      ++changes;
    }
  }
  return changes;
}

std::optional<Peephole::Swap> Peephole::flip_reader(uint32_t cell, uint32_t from, uint32_t to) const {
  const auto& c = net_.cells[cell];
  if (active_[cell] == 0 || !is_gate(c.type) || !plain_fanins(cell)) {
    return std::nullopt;
  }
  const auto k = static_cast<unsigned>(c.fanins.size());
  uint64_t truth = lib_.gate(c.type).truth;
  for (unsigned p = 0; p < k; ++p) {
    if (c.fanins[p] == from) {
      truth = flip_var(truth, p);
    }
  }
  const auto* match = plain(lib_, truth, k);
  if (match == nullptr) {
    return std::nullopt;
  }
  Swap swap;
  swap.cell = cell;
  swap.type = match->gate;
  swap.pins = static_cast<uint8_t>(k);
  for (unsigned i = 0; i < k; ++i) {
    swap.fanins[match->leaf_pin[i]] = c.fanins[i] == from ? to : c.fanins[i];
  }
  return swap;
}

// Times a swapped reader whose input `moved` arrives at `moved_arr` with `moved_slew`.
bool Peephole::time_swap(Swap& swap, uint32_t moved, double moved_arr, double moved_slew) const {
  const auto out = net_.cells[swap.cell].output;
  swap.arr = 0;
  double s = 0;
  for (unsigned p = 0; p < swap.pins; ++p) {
    const auto in = swap.fanins[p];
    const bool m = in == moved;
    const auto t = arc(swap.type, p, m ? moved_slew : slew_[in], load_[out]);
    swap.delay[p] = t.delay;
    swap.arr = std::max(swap.arr, (m ? moved_arr : arr_[in]) + t.delay);
    s = std::max(s, t.slew);
  }
  swap.slew = s > 0 ? s : lib_.reference_slew_ps();
  return in_time(out, swap.arr);
}

void Peephole::commit(const Swap& swap) {
  detach(swap.cell);
  auto& cell = net_.cells[swap.cell];
  cell.type = swap.type;
  cell.fanins.assign(swap.fanins.begin(), swap.fanins.begin() + swap.pins);
  attach(swap.cell);
  const auto out = cell.output;
  arr_[out] = swap.arr;
  slew_[out] = swap.slew;
  for (unsigned p = 0; p < swap.pins; ++p) {
    req_[swap.fanins[p]] = std::min(req_[swap.fanins[p]], req_[out] - swap.delay[p]);
  }
}

// The readers of the readers' pins of `signal`, one entry per cell.
std::vector<uint32_t> reader_cells(const std::vector<std::pair<uint32_t, uint32_t>>& readers) {
  std::vector<uint32_t> cells;
  cells.reserve(readers.size());
  for (const auto& r : readers) {
    cells.push_back(r.first);
  }
  std::ranges::sort(cells);
  cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
  return cells;
}

uint32_t Peephole::absorb_inputs() {
  uint32_t changes = 0;
  const auto order = order_;
  std::vector<Swap> swaps;
  for (const auto inv : order) {
    const auto& cell = net_.cells[inv];
    if (active_[inv] == 0 || !lib_.cells().is_inverter(cell.type) || cell.fanins.size() != 1 || cell.fanins[0] == kNone) {
      continue;
    }
    const auto s = cell.output, x = cell.fanins[0];
    if (external_[s] > 0 || readers_[s].size() < 2) {
      continue;
    }
    double gain = area(cell.type);
    swaps.clear();
    bool valid = true;
    for (const auto reader : reader_cells(readers_[s])) {
      auto swap = flip_reader(reader, s, x);
      if (!swap || !time_swap(*swap, x, arr_[x], slew_[x])) {
        valid = false;
        break;
      }
      gain += area(net_.cells[reader].type) - area(swap->type);
      swaps.push_back(*swap);
    }
    if (!valid || gain <= kAreaEps) {
      continue;
    }
    if (lib_.timed() && critical(x)) {
      double added = -cap(cell.type, 0);
      for (const auto& swap : swaps) {
        for (unsigned p = 0; p < swap.pins; ++p) {
          added += swap.fanins[p] == x ? cap(swap.type, p) : 0.0;
        }
      }
      if (added > kTimeEps) {
        continue;
      }
    }
    detach(inv);
    active_[inv] = 0;
    for (const auto& swap : swaps) {
      commit(swap);
    }
    ++stats_.removed;
    ++stats_.inputs;
    ++changes;
  }
  return changes;
}

uint32_t Peephole::absorb_outputs() {
  uint32_t changes = 0;
  const auto order = order_;
  std::vector<Swap> swaps;
  for (const auto g : order) {
    const auto& cell = net_.cells[g];
    if (active_[g] == 0 || !is_gate(cell.type) || lib_.cells().is_inverter(cell.type) || !plain_fanins(g)) {
      continue;
    }
    const auto s = cell.output;
    if (external_[s] > 0) {
      continue;
    }
    uint32_t inv = kNone;
    for (const auto& r : readers_[s]) {
      if (lib_.cells().is_inverter(net_.cells[r.first].type)) {
        inv = r.first;
        break;
      }
    }
    if (inv == kNone) {
      continue;
    }
    const auto d = net_.cells[inv].output;
    const auto k = static_cast<unsigned>(cell.fanins.size());
    const auto* complement = plain(lib_, ~lib_.gate(cell.type).truth, k);
    if (complement == nullptr) {
      continue;
    }
    double gain = area(cell.type) + area(net_.cells[inv].type) - area(complement->gate);
    swaps.clear();
    bool valid = true;
    double load_d = load_[d];
    for (const auto reader : reader_cells(readers_[s])) {
      if (reader == inv) {
        continue;
      }
      auto swap = flip_reader(reader, s, d);
      if (!swap) {
        valid = false;
        break;
      }
      for (unsigned p = 0; p < swap->pins; ++p) {
        load_d += swap->fanins[p] == d ? cap(swap->type, p) : 0.0;
      }
      gain += area(net_.cells[reader].type) - area(swap->type);
      swaps.push_back(*swap);
    }
    if (!valid || gain <= kAreaEps) {
      continue;
    }
    // The complement drives the inverter's net, with the loads of the readers that move to it.
    Swap driver_swap;
    driver_swap.cell = g;
    driver_swap.type = complement->gate;
    driver_swap.pins = static_cast<uint8_t>(k);
    for (unsigned i = 0; i < k; ++i) {
      driver_swap.fanins[complement->leaf_pin[i]] = cell.fanins[i];
    }
    double arr = 0, slew = 0;
    for (unsigned p = 0; p < k; ++p) {
      const auto in = driver_swap.fanins[p];
      const auto t = arc(driver_swap.type, p, slew_[in], load_d);
      driver_swap.delay[p] = t.delay;
      arr = std::max(arr, arr_[in] + t.delay);
      slew = std::max(slew, t.slew);
    }
    driver_swap.arr = arr;
    driver_swap.slew = slew > 0 ? slew : lib_.reference_slew_ps();
    if (!in_time(d, arr) || !std::ranges::all_of(swaps, [&](Swap& swap) { return time_swap(swap, d, driver_swap.arr, driver_swap.slew); })) {
      continue;
    }
    if (lib_.timed()) {
      bool loaded = false;
      for (unsigned p = 0; p < k && !loaded; ++p) {
        const auto in = cell.fanins[p];
        double added = 0;
        for (unsigned q = 0; q < k; ++q) {
          added += (driver_swap.fanins[q] == in ? cap(driver_swap.type, q) : 0.0) - (cell.fanins[q] == in ? cap(cell.type, q) : 0.0);
        }
        loaded = added > kTimeEps && critical(in);
      }
      if (loaded) {
        continue;
      }
    }
    for (const auto& swap : swaps) {
      commit(swap);
    }
    detach(inv);
    active_[inv] = 0;
    detach(g);
    auto& driver = net_.cells[g];
    driver.type = driver_swap.type;
    driver.fanins.assign(driver_swap.fanins.begin(), driver_swap.fanins.begin() + k);
    driver.output = d;
    net_.signals[d] = {Cells::Kind::cell, g};
    roots_[g] = roots_[inv];
    attach(g);
    arr_[d] = driver_swap.arr;
    slew_[d] = driver_swap.slew;
    for (unsigned p = 0; p < k; ++p) {
      req_[driver_swap.fanins[p]] = std::min(req_[driver_swap.fanins[p]], req_[d] - driver_swap.delay[p]);
    }
    ++stats_.removed;
    ++stats_.outputs;
    ++changes;
  }
  return changes;
}

// Drop the cells that left and the nets nothing drives any more; number the cells in topological order.
void Peephole::finish() {
  Cells out;
  out.first_fanout_buffer = net_.first_fanout_buffer;
  std::vector<uint32_t> map(net_.signals.size(), kNone);
  for (uint32_t s = 0; s < net_.signals.size(); ++s) {
    if (net_.signals[s].kind != Cells::Kind::cell) {
      map[s] = static_cast<uint32_t>(out.signals.size());
      out.signals.push_back(net_.signals[s]);
    }
  }
  topological(order_);
  std::vector<uint32_t> roots;
  roots.reserve(order_.size());
  for (const auto c : order_) {
    auto cell = net_.cells[c];
    const auto signal = static_cast<uint32_t>(out.signals.size());
    out.signals.push_back({Cells::Kind::cell, static_cast<uint32_t>(out.cells.size())});
    map[cell.output] = signal;
    cell.output = signal;
    out.cells.push_back(std::move(cell));
    roots.push_back(c < roots_.size() ? roots_[c] : Map_result::kNoRoot);
  }
  const auto remap = [&](uint32_t s) { return s == kNone ? kNone : map[s]; };
  for (auto& cell : out.cells) {
    for (auto& in : cell.fanins) {
      in = remap(in);
    }
  }
  for (const auto s : net_.sources) {
    out.sources.push_back(remap(s));
  }
  for (const auto& latch : net_.latches) {
    out.latches.push_back({remap(latch.q), remap(latch.d), latch.init});
  }
  for (const auto s : net_.outputs) {
    out.outputs.push_back(remap(s));
  }
  net_ = std::move(out);
  roots_ = std::move(roots);
}

Peephole_stats Peephole::run() {
  for (const auto& cell : net_.cells) {
    stats_.area_before += area(cell.type);
  }
  stats_.area_after = stats_.area_before;
  if (net_.first_fanout_buffer != kNone || roots_.size() != net_.cells.size()) {
    return stats_;
  }
  active_.assign(net_.cells.size(), 1);
  rebuild();
  for (uint32_t round = 0; round < opt_.rounds; ++round) {
    uint32_t changes = 0;
    for (const auto pass : {&Peephole::collapse, &Peephole::absorb_inputs, &Peephole::absorb_outputs}) {
      if (const auto n = (this->*pass)(); n > 0) {
        changes += n;
        rebuild();
      }
    }
    if (changes == 0) {
      break;
    }
  }
  if (stats_.rewrites() == 0) {
    return stats_;
  }
  finish();
  stats_.area_after = 0;
  for (const auto& cell : net_.cells) {
    stats_.area_after += area(cell.type);
  }
  return stats_;
}

}  // namespace

Peephole_stats peephole(synth::Cell_netlist& net, std::vector<uint32_t>& roots, const Match_library& library, const Peephole_options& options) {
  return Peephole(net, roots, library, options).run();
}

}  // namespace livehd::tmap
