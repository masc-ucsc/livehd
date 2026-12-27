// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "input_support.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"

namespace livehd::synth {
namespace {

constexpr uint32_t kNone = Cell_netlist::kNone;

// Cells before their readers. Empty when the netlist has a combinational loop.
std::vector<uint32_t> topological(const Cell_netlist& net) {
  std::vector<uint32_t> waits(net.cells.size()), first(net.signals.size() + 1), readers;
  const auto driver = [&](uint32_t s) { return s != kNone && net.signals[s].kind == Cell_netlist::Kind::cell; };
  for (const auto& cell : net.cells) {
    for (const auto s : cell.fanins) {
      first[driver(s) ? s + 1 : 0] += driver(s) ? 1 : 0;
    }
  }
  std::partial_sum(first.begin(), first.end(), first.begin());
  readers.resize(first.back());
  auto next = first;
  for (uint32_t c = 0; c < net.cells.size(); ++c) {
    for (const auto s : net.cells[c].fanins) {
      if (driver(s)) {
        readers[next[s]++] = c;
        ++waits[c];
      }
    }
  }
  std::vector<uint32_t> order;
  order.reserve(net.cells.size());
  for (uint32_t c = 0; c < net.cells.size(); ++c) {
    if (waits[c] == 0) {
      order.push_back(c);
    }
  }
  for (size_t at = 0; at < order.size(); ++at) {
    const auto s = net.cells[order[at]].output;
    for (auto r = first[s]; r < first[s + 1]; ++r) {
      if (--waits[readers[r]] == 0) {
        order.push_back(readers[r]);
      }
    }
  }
  return order.size() == net.cells.size() ? order : std::vector<uint32_t>{};
}

// The inputs of every output that its source logic does not read, ascending. One pass per block of inputs.
std::vector<std::vector<uint32_t>> extra_inputs(const Lnet& logic, const Cell_netlist& net, const std::vector<uint32_t>& order,
                                                std::span<const uint8_t> exempt_inputs, std::span<const uint8_t> exempt_outputs) {
  constexpr size_t words = 4, block = words * 64;
  using Set = std::array<uint64_t, words>;
  const auto join = [](Set& into, const Set& from) {
    for (size_t w = 0; w < words; ++w) {
      into[w] |= from[w];
    }
  };
  std::vector<std::vector<uint32_t>> extra(net.outputs.size());
  std::vector<uint32_t> inputs;
  for (uint32_t i = 0; i < net.sources.size(); ++i) {
    if (i >= exempt_inputs.size() || exempt_inputs[i] == 0) {
      inputs.push_back(i);
    }
  }
  std::vector<Set> source, mapped;
  for (size_t base = 0; base < inputs.size(); base += block) {
    source.assign(logic.size(), Set{});
    mapped.assign(net.signals.size(), Set{});
    for (size_t k = base; k < std::min(inputs.size(), base + block); ++k) {
      const uint64_t bit = uint64_t{1} << (k % 64);
      const size_t word = (k - base) / 64;
      if (const auto node = logic.inputs()[inputs[k]].node; node != Lnet::kNone) {
        source[node][word] |= bit;
      }
      mapped[net.sources[inputs[k]]][word] |= bit;
    }
    for (Lid n = 0; n < logic.size(); ++n) {
      for (const auto f : logic.fanins(n)) {
        join(source[n], source[f]);
      }
    }
    for (const auto c : order) {
      for (const auto s : net.cells[c].fanins) {
        if (s != kNone) {
          join(mapped[net.cells[c].output], mapped[s]);
        }
      }
    }
    for (size_t o = 0; o < net.outputs.size(); ++o) {
      if (net.outputs[o] == kNone || (o < exempt_outputs.size() && exempt_outputs[o] != 0)) {
        continue;
      }
      const auto node = logic.outputs()[o].node;
      for (size_t w = 0; w < words; ++w) {
        auto more = mapped[net.outputs[o]][w] & ~(node == Lnet::kNone ? 0 : source[node][w]);
        for (; more != 0; more &= more - 1) {
          extra[o].push_back(inputs[base + w * 64 + static_cast<size_t>(std::countr_zero(more))]);
        }
      }
    }
  }
  return extra;
}

// Writes functions of a few signals with the cells of a library.
class Function_cells {
public:
  explicit Function_cells(const Cell_library& library) : library_(library) {
    for (uint32_t id = 0; id < library.size(); ++id) {
      const auto& type = library.type(id);
      if (type.inputs.empty()) {
        auto& tie = tie_[type.truth != 0 ? 1 : 0];
        tie = tie.value_or(id);
      }
    }
  }

  struct Choice {
    uint32_t type = 0;
    std::vector<uint32_t> pins;  // the variable of each pin, in pin order
    uint32_t inverted = kNone;   // a variable that is read through an inverter
    bool complement = false;     // an inverter follows
    double area = 0;
  };
  // The cheapest cell of the function `truth` (replicated) of `vars` variables, with one inverter where no cell has it.
  // The cell drives as well as `like`, whose place it takes, if the library has such a size.
  std::optional<Choice> find(uint64_t truth, unsigned vars, uint32_t like) const {
    std::optional<Choice> best;
    const auto inverter = library_.inverter();
    const auto offer = [&](uint64_t wanted, uint32_t inverted, bool complement) {
      std::vector<uint32_t> pins(vars);
      std::iota(pins.begin(), pins.end(), 0U);
      do {
        // Pin k reads variable pins[k].
        uint64_t table = 0;
        for (unsigned row = 0; row < 64; ++row) {
          unsigned from = 0;
          for (unsigned k = 0; k < vars; ++k) {
            from |= ((row >> k) & 1U) << pins[k];
          }
          table |= ((wanted >> from) & 1U) << row;
        }
        if (const auto type = library_.cheapest(vars, table)) {
          const auto sized = as_strong(*type, like);
          const double area = library_.type(sized).area + (inverted != kNone || complement ? library_.type(*inverter).area : 0);
          if (!best || area < best->area) {
            best = Choice{sized, pins, inverted, complement, area};
          }
        }
      } while (std::next_permutation(pins.begin(), pins.end()));
    };
    offer(truth, kNone, false);
    if (!best && inverter) {
      offer(~truth, kNone, true);
      for (unsigned v = 0; v < vars; ++v) {
        uint64_t flipped = 0;
        for (unsigned row = 0; row < 64; ++row) {
          flipped |= ((truth >> (row ^ (1U << v))) & 1U) << row;
        }
        offer(flipped, v, false);
      }
    }
    return best;
  }
  [[nodiscard]] std::optional<uint32_t> tie(bool one) const { return tie_[one ? 1 : 0]; }

private:
  uint32_t as_strong(uint32_t type, uint32_t like) const {
    const auto sizes = library_.tree_sizes(type);
    if (sizes.empty()) {
      return type;
    }
    const float slope = library_.tree_drive(like).slope;
    uint32_t best = kNone;
    for (const auto id : sizes) {
      if (library_.tree_drive(id).slope <= 1.05F * slope && (best == kNone || library_.type(id).area < library_.type(best).area)) {
        best = id;
      }
    }
    return slope > 0 && best != kNone ? best : type;
  }

  const Cell_library& library_;
  std::array<std::optional<uint32_t>, 2> tie_;
};

// The netlist while copies are added to it.
class Editor {
public:
  Editor(Cell_netlist& net, const Cell_library& library, const std::vector<uint32_t>& order)
      : net_(net), library_(library), functions_(library), order_(order), first_(net.signals.size() + 1) {
    for (const auto& cell : net.cells) {
      for (const auto s : cell.fanins) {
        first_[s == kNone ? 0 : s + 1] += s == kNone ? 0 : 1;
      }
    }
    std::partial_sum(first_.begin(), first_.end(), first_.begin());
    readers_.resize(first_.back());
    auto next = first_;
    for (uint32_t rank = 0; rank < order.size(); ++rank) {
      const auto& cell = net.cells[order[rank]];
      for (const auto s : cell.fanins) {
        if (s != kNone) {
          readers_[next[s]++] = rank;
        }
      }
      known_.try_emplace(Key{cell.type, cell.fanins}, cell.output);
    }
  }

  [[nodiscard]] std::optional<uint32_t> tie() const {
    const auto zero = functions_.tie(false);
    return zero ? zero : functions_.tie(true);
  }

  struct Plan {
    std::vector<Cell_netlist::Cell> cells;  // their outputs number on from the signals of the netlist
    std::vector<uint32_t> outputs;          // one signal per requested output
    double area = 0;
  };
  // The outputs `roots` with every input of `extra` at `value`. nullopt: the library can not write it.
  std::optional<Plan> cofactor(const std::vector<uint32_t>& extra, const std::vector<uint32_t>& roots, bool value) {
    // The gates between the extra inputs and the outputs, in topological order.
    std::vector<uint32_t> ranks;
    absl::flat_hash_map<uint32_t, uint32_t> now;  // a signal that changes -> what stands for it
    std::vector<uint32_t> work;
    for (const auto input : extra) {
      now[net_.sources[input]] = value ? kOne : kZero;
      work.push_back(net_.sources[input]);
    }
    absl::flat_hash_map<uint32_t, bool> reached;  // rank -> an output needs it
    while (!work.empty()) {
      const auto s = work.back();
      work.pop_back();
      for (auto r = first_[s]; s < original() && r < first_[s + 1]; ++r) {
        if (reached.try_emplace(readers_[r], false).second) {
          ranks.push_back(readers_[r]);
          work.push_back(net_.cells[order_[readers_[r]]].output);
        }
      }
    }
    std::ranges::sort(ranks);
    absl::flat_hash_map<uint32_t, uint32_t> rank_of;
    for (const auto rank : ranks) {
      rank_of.emplace(net_.cells[order_[rank]].output, rank);
    }
    const auto need = [&](uint32_t s) {
      if (const auto it = rank_of.find(s); it != rank_of.end()) {
        reached[it->second] = true;
      }
    };
    for (const auto root : roots) {
      need(root);
    }
    for (const auto rank : std::views::reverse(ranks)) {
      if (reached[rank]) {
        std::ranges::for_each(net_.cells[order_[rank]].fanins, need);
      }
    }

    Plan plan;
    pending_.clear();
    for (const auto rank : ranks) {
      if (reached[rank]) {
        const auto& cell = net_.cells[order_[rank]];
        const auto made = rewrite(plan, cell, now);
        if (!made) {
          return std::nullopt;
        }
        now[cell.output] = *made;
      }
    }
    for (const auto root : roots) {
      const auto it = now.find(root);
      auto s = it == now.end() ? root : it->second;
      if (s == kZero || s == kOne) {
        const auto tie = functions_.tie(s == kOne);
        if (!tie) {
          return std::nullopt;
        }
        s = emit(plan, *tie, {});
      }
      plan.outputs.push_back(s);
    }
    return plan;
  }

  void commit(Plan plan) {
    for (auto& cell : plan.cells) {
      net_.signals.push_back({Cell_netlist::Kind::cell, static_cast<uint32_t>(net_.cells.size())});
      known_.try_emplace(Key{cell.type, cell.fanins}, cell.output);
      net_.cells.push_back(std::move(cell));
    }
  }

private:
  using Key = std::pair<uint32_t, std::vector<uint32_t>>;  // type, fanins
  static constexpr uint32_t kZero = kNone - 1;
  static constexpr uint32_t kOne = kNone - 2;

  [[nodiscard]] uint32_t original() const { return static_cast<uint32_t>(first_.size() - 1); }

  uint32_t emit(Plan& plan, uint32_t type, std::vector<uint32_t> fanins) {
    Key key{type, std::move(fanins)};
    if (const auto it = known_.find(key); it != known_.end()) {
      return it->second;
    }
    const auto next = static_cast<uint32_t>(net_.signals.size() + plan.cells.size());
    const auto [it, made] = pending_.try_emplace(key, next);
    if (made) {
      plan.cells.push_back({type, std::move(key.second), next});
      plan.area += library_.type(type).area;
    }
    return it->second;
  }

  // The gate `cell` with the present values of its fanins: a signal, kZero or kOne.
  std::optional<uint32_t> rewrite(Plan& plan, const Cell_netlist::Cell& cell, const absl::flat_hash_map<uint32_t, uint32_t>& now) {
    const auto& type = library_.type(cell.type);
    std::vector<uint32_t> fanins, vars;
    for (const auto s : cell.fanins) {
      const auto it = now.find(s);
      fanins.push_back(it == now.end() ? s : it->second);
      if (const auto v = fanins.back(); v != kZero && v != kOne && std::ranges::find(vars, v) == vars.end()) {
        vars.push_back(v);
      }
    }
    if (vars.size() == fanins.size()) {
      return emit(plan, cell.type, std::move(fanins));
    }
    const bool has_function = fanins.size() <= 6 || !type.wide_truth.empty();
    if (has_function && vars.size() <= 6) {
      auto truth = [&] {
        uint64_t table = 0;
        for (unsigned row = 0; row < 64; ++row) {
          unsigned from = 0;
          for (size_t pin = 0; pin < fanins.size(); ++pin) {
            const auto v = fanins[pin];
            const bool on = v == kOne || (v != kZero && ((row >> static_cast<unsigned>(std::ranges::find(vars, v) - vars.begin())) & 1U) != 0);
            from |= static_cast<unsigned>(on) << pin;
          }
          table |= uint64_t{type.evaluate(from)} << row;
        }
        return table;
      }();
      // Drop the variables that no longer matter.
      for (size_t v = vars.size(); v-- > 0;) {
        uint64_t zero = 0, one = 0;
        for (unsigned row = 0; row < 64; ++row) {
          const unsigned low = row & ((1U << v) - 1), high = (row >> v) << (v + 1);
          zero |= ((truth >> ((low | high) & 63U)) & 1U) << row;
          one |= ((truth >> ((low | high | (1U << v)) & 63U)) & 1U) << row;
        }
        if (zero == one) {
          truth = zero;
          vars.erase(vars.begin() + static_cast<std::ptrdiff_t>(v));
        }
      }
      if (vars.empty()) {
        return truth != 0 ? kOne : kZero;
      }
      if (vars.size() == 1 && truth == Lnet::kVar0) {
        return vars.front();
      }
      if (const auto choice = functions_.find(truth, static_cast<unsigned>(vars.size()), cell.type)) {
        std::vector<uint32_t> pins;
        for (const auto v : choice->pins) {
          pins.push_back(v == choice->inverted ? emit(plan, *library_.inverter(), {vars[v]}) : vars[v]);
        }
        const auto out = emit(plan, choice->type, std::move(pins));
        return choice->complement ? emit(plan, *library_.inverter(), {out}) : out;
      }
    }
    // No cell has the smaller function: the same cell with constants on its pins.
    for (auto& s : fanins) {
      if (s == kZero || s == kOne) {
        const auto tie = functions_.tie(s == kOne);
        if (!tie) {
          return std::nullopt;
        }
        s = emit(plan, *tie, {});
      }
    }
    return emit(plan, cell.type, std::move(fanins));
  }

  Cell_netlist& net_;
  const Cell_library& library_;
  Function_cells functions_;
  const std::vector<uint32_t>& order_;
  std::vector<uint32_t> first_, readers_;  // the ranks that read each original signal
  absl::flat_hash_map<Key, uint32_t> known_, pending_;
};

// Remove the cells that no output and no latch reads. `tie`: they keep their place as this constant.
void sweep(Cell_netlist& net, const std::vector<uint8_t>& was_read, const Cell_library& library, std::optional<uint32_t> tie, Input_support& stats) {
  std::vector<uint8_t> read(net.signals.size());
  std::vector<uint32_t> work;
  const auto mark = [&](uint32_t s) {
    if (s != kNone && !read[s]) {
      read[s] = 1;
      work.push_back(s);
    }
  };
  std::ranges::for_each(net.outputs, mark);
  for (const auto& latch : net.latches) {
    mark(latch.d);
  }
  for (uint32_t s = 0; s < was_read.size(); ++s) {
    if (!was_read[s]) {
      mark(s);  // the mapper left it so: not ours to remove
    }
  }
  while (!work.empty()) {
    const auto s = work.back();
    work.pop_back();
    if (net.signals[s].kind == Cell_netlist::Kind::cell) {
      std::ranges::for_each(net.cells[net.signals[s].index].fanins, mark);
    }
  }
  const auto drop = [&](const Cell_netlist::Cell& cell) {
    ++stats.removed;
    stats.area -= library.type(cell.type).area;
  };
  if (tie) {
    for (auto& cell : net.cells) {
      if (!read[cell.output]) {
        drop(cell);
        cell.type = *tie;
        cell.fanins.clear();
      }
    }
    return;
  }
  std::vector<uint32_t> moved(net.signals.size(), kNone);
  uint32_t signals = 0, count = 0;
  for (uint32_t s = 0; s < net.signals.size(); ++s) {
    if (net.signals[s].kind != Cell_netlist::Kind::cell || read[s]) {
      moved[s] = signals;
      net.signals[signals] = net.signals[s];
      ++signals;
    }
  }
  const auto move = [&](uint32_t& s) { s = s == kNone ? kNone : moved[s]; };
  for (uint32_t c = 0; c < net.cells.size(); ++c) {
    if (!read[net.cells[c].output]) {
      drop(net.cells[c]);
      continue;
    }
    auto cell = std::move(net.cells[c]);
    move(cell.output);
    std::ranges::for_each(cell.fanins, move);
    net.signals[cell.output].index = count;
    net.cells[count++] = std::move(cell);
  }
  net.signals.resize(signals);
  net.cells.resize(count);
  std::ranges::for_each(net.sources, move);
  std::ranges::for_each(net.outputs, move);
  for (auto& latch : net.latches) {
    move(latch.q);
    move(latch.d);
  }
}

}  // namespace

Input_support restore_input_support(const Lnet& logic, const Cell_library& library, Cell_netlist& net, Cell_indices indices,
                                    std::span<const uint8_t> exempt_inputs, std::span<const uint8_t> exempt_outputs) {
  Input_support stats;
  if (net.cells.empty() || net.sources.size() != logic.inputs().size() || net.outputs.size() != logic.outputs().size()) {
    return stats;
  }
  const auto order = topological(net);
  if (order.empty()) {
    return stats;
  }
  const auto extra = extra_inputs(logic, net, order, exempt_inputs, exempt_outputs);
  std::map<std::vector<uint32_t>, std::vector<uint32_t>> groups;  // extra inputs -> their outputs
  for (uint32_t o = 0; o < extra.size(); ++o) {
    if (!extra[o].empty()) {
      groups[extra[o]].push_back(o);
      ++stats.outputs;
      stats.pairs += static_cast<uint32_t>(extra[o].size());
    }
  }
  if (groups.empty()) {
    return stats;
  }
  std::vector<uint8_t> was_read(net.signals.size());
  for (const auto& cell : net.cells) {
    for (const auto s : cell.fanins) {
      if (s != kNone) {
        was_read[s] = 1;
      }
    }
  }
  for (const auto s : net.outputs) {
    if (s != kNone) {
      was_read[s] = 1;
    }
  }
  for (const auto& latch : net.latches) {
    if (latch.d != kNone) {
      was_read[latch.d] = 1;
    }
  }
  Editor editor(net, library, order);
  for (const auto& [inputs, outputs] : groups) {
    std::vector<uint32_t> roots;
    for (const auto o : outputs) {
      roots.push_back(net.outputs[o]);
    }
    auto plan = editor.cofactor(inputs, roots, false);
    if (auto other = editor.cofactor(inputs, roots, true); other && (!plan || other->area < plan->area)) {
      plan = std::move(other);
    }
    if (!plan) {
      stats.unrepaired += static_cast<uint32_t>(outputs.size());
      continue;
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
      net.outputs[outputs[i]] = plan->outputs[i];
    }
    stats.added += static_cast<uint32_t>(plan->cells.size());
    stats.area += plan->area;
    editor.commit(std::move(*plan));
  }
  if (indices == Cell_indices::renumber) {
    sweep(net, was_read, library, std::nullopt, stats);
  } else if (const auto tie = editor.tie(); tie) {
    sweep(net, was_read, library, tie, stats);
  }
  return stats;
}

}  // namespace livehd::synth
