// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "color_synth.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <numeric>
#include <optional>
#include <print>
#include <queue>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_cat.h"
#include "affine_amount.hpp"
#include "cell.hpp"
#include "predict_abc_size.hpp"
#include "synth_groups.hpp"

namespace livehd::color {

namespace {

using livehd::graph_util::bits_of;
using livehd::graph_util::sat_add;
using livehd::graph_util::type_op_of;

constexpr uint32_t kNone = UINT32_MAX;
constexpr uint32_t kPidB = 1;  // the amount of SHL and SRA

constexpr uint8_t kClock = 1, kReset = 2;

// What a pin of a register or a memory (graph/cell.cpp) is besides data: kClock, kReset or 0.
[[nodiscard]] uint8_t control_pin(Ntype_op op, uint32_t pid) {
  const auto role = [](uint32_t pin, uint32_t reset) -> uint8_t { return pin == 2 ? kClock : pin == reset ? kReset : 0; };
  switch (op) {
    case Ntype_op::Flop:
    case Ntype_op::Latch:
    case Ntype_op::Fflop : return role(pid, 7);
    case Ntype_op::Memory: return role(pid % Ntype::Memory_port_stride, 14);
    default              : return 0;
  }
}

[[nodiscard]] uint32_t clog2(uint64_t v) {
  uint32_t r = 0;
  while (r < 63 && (uint64_t{1} << r) < v) {
    ++r;
  }
  return r;
}

enum class Kind : uint8_t {
  soft,   // combinational logic the cones divide
  arith,  // a wall: wide adder, multiplier, divider
  shift,  // a wall: barrel shifter
  reg,    // a register: ends a path, and goes with its data cone
  box,    // a wall that also ends a path: memory, stateful instance, a color the source named
  copy,   // computes what an earlier node computes; the mapper merges the two when they share a color
  dead,   // observed by nothing; the mapper deletes it
};

// One definition, as dense arrays in topological order. The graph's edges are
// read once, in the constructor.
class Partition {
public:
  Partition(hhds::Graph* g, const Color_opts& opts, const Synth_rules& rules, bool seeded);
  void run();
  [[nodiscard]] Node2Id colors() const;
  [[nodiscard]] size_t n_walls() const { return walls_; }
  [[nodiscard]] size_t n_joins() const { return joins_; }

private:
  struct Fanin {
    uint32_t node;  // kNone: a graph input or a constant
    uint32_t pid;
    bool constant;
    uint8_t control;
  };

  const Synth_rules& rules_;
  const Color_opts& opts_;
  std::vector<hhds::Node_class> node_;
  std::vector<Ntype_op> op_;
  std::vector<Kind> kind_;
  std::vector<uint8_t> seeded_;
  std::vector<uint8_t> memory_;
  std::vector<uint32_t> same_;  // the first node that computes the same value, itself when there is none
  std::vector<uint64_t> size_;
  std::vector<uint32_t> bits_;
  std::vector<uint32_t> in_start_;  // CSR, one extra entry
  std::vector<Fanin> in_;
  std::vector<std::vector<uint32_t>> out_;  // distinct live readers
  std::vector<uint8_t> control_;            // kClock | kReset when only such pins observe it, directly or through more of it
  std::vector<uint8_t> control_net_;        // its value is a clock or a reset, whoever else reads it
  std::vector<uint8_t> output_;             // an output port of the definition reads it
  std::vector<uint8_t> enable_;             // combinational fanin of sampled enable pins, including shared data terms
  std::vector<uint8_t> full_;               // this driver did not fit in its readers' cone
  uint64_t limit_ = 0;
  size_t walls_ = 0, joins_ = 0;

  std::vector<uint32_t> wall_;  // the wall whose color a node is in, kNone outside one
  std::vector<uint32_t> cone_;  // the cone a node is in, named by its last node; a wall's color for a wall
  std::vector<uint32_t> join_;  // the cone whose name a cone takes: equal names are one color

  [[nodiscard]] size_t size() const { return node_.size(); }
  [[nodiscard]] std::span<const Fanin> fanin(uint32_t i) const { return {in_.data() + in_start_[i], in_.data() + in_start_[i + 1]}; }
  [[nodiscard]] bool ends_path(uint32_t i) const { return kind_[i] == Kind::reg || kind_[i] == Kind::box; }
  [[nodiscard]] bool is_wall(uint32_t i) const { return kind_[i] == Kind::arith || kind_[i] == Kind::shift || kind_[i] == Kind::box; }
  // Wiring that only rearranges bits: it belongs to whatever gives it meaning.
  [[nodiscard]] bool is_wiring(uint32_t i) const {
    const auto op = op_[i];
    return size_[i] == 0 && kind_[i] == Kind::soft
           && (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask || op == Ntype_op::Concat || op == Ntype_op::Sext || op == Ntype_op::Not
               || op == Ntype_op::SHL || op == Ntype_op::SRA || op == Ntype_op::EQ || op == Ntype_op::Xor);
  }
  // The one live input of a node, or kNone when it has several or none in the graph.
  [[nodiscard]] uint32_t only_input(uint32_t i) const;
  [[nodiscard]] uint32_t amount_driver(uint32_t i) const;
  [[nodiscard]] uint32_t select_bits(uint32_t i, uint32_t amount_bits) const;

  static uint32_t find(std::vector<uint32_t>& parent, uint32_t x) {
    while (parent[x] != x) {
      x = parent[x] = parent[parent[x]];
    }
    return x;
  }
  void mark_dead(hhds::Graph* g);
  void mark_control();
  void mark_enables();
  [[nodiscard]] bool clock_enable(uint32_t i, const Fanin& f) const {
    return op_[i] == Ntype_op::Clock_cell && (f.pid == 4 || f.pid == Ntype::clock_gate_optional_enable_pid);
  }
  // Does this input reach `i` as its clock or its reset, and not as a value `i` computes with?
  [[nodiscard]] uint8_t is_control(uint32_t i, const Fanin& f) const {
    if (clock_enable(i, f)) {
      return 0;
    }
    return control_[i] != 0 ? control_[i] : f.control;
  }
  [[nodiscard]] bool reads_as_data(uint32_t i, uint32_t driver) const {
    return std::ranges::any_of(fanin(i), [&](const Fanin& f) { return f.node == driver && !is_control(i, f); });
  }
  void group_walls();
  [[nodiscard]] std::vector<uint32_t> memory_cones() const;
  void join_memory_cones(std::vector<uint32_t>& owner);
  void build_cones();
  [[nodiscard]] bool is_cut(uint32_t driver, uint32_t reader) const;
  void join_overlapping(std::vector<uint32_t>& memory);
  void join_small();
};

uint32_t Partition::only_input(uint32_t i) const {
  uint32_t found = kNone;
  for (const auto& f : fanin(i)) {
    if (f.constant) {
      continue;
    }
    if (f.node == kNone || (found != kNone && found != f.node)) {
      return kNone;
    }
    found = f.node;
  }
  return found;
}

uint32_t Partition::amount_driver(uint32_t i) const {
  for (const auto& f : fanin(i)) {
    if (f.pid == kPidB && !f.constant) {
      return f.node;
    }
  }
  return kNone;
}

// How many bits really select in a runtime shift by `amount_bits`: follow the amount back to the narrowest value that decides it.
uint32_t Partition::select_bits(uint32_t i, uint32_t amount_bits) const {
  uint32_t found = std::min(amount_bits, clog2(std::max<uint32_t>(2, bits_[i])));
  for (uint32_t d = amount_driver(i); d != kNone; d = only_input(d)) {
    found = std::min(found, bits_[d]);
    const auto op = op_[d];
    if (ends_path(d) || (op != Ntype_op::Sum && op != Ntype_op::Get_mask && op != Ntype_op::Sext && op != Ntype_op::Not)) {
      break;
    }
  }
  return found;
}

Partition::Partition(hhds::Graph* g, const Color_opts& opts, const Synth_rules& rules, bool seeded) : rules_(rules), opts_(opts) {
  absl::flat_hash_map<hhds::Node_class, uint32_t> index;
  for (auto node : g->body().nodes(hhds::Node_order::forward)) {
    if (is_partitionable(node)) {
      index.emplace(node, static_cast<uint32_t>(node_.size()));
      node_.push_back(node);
    }
  }
  const auto n = size();
  op_.resize(n);
  kind_.assign(n, Kind::soft);
  seeded_.assign(n, 0);
  memory_.assign(n, 0);
  same_.resize(n);
  std::iota(same_.begin(), same_.end(), 0U);
  size_.assign(n, 0);
  bits_.assign(n, 0);
  // Two instances that decode the same bus, or two arms that test the same field, hold equal logic under different
  // names. One mapper run builds it once, so the cones must see it as one node: drivers come first, hence equal inputs
  // already have one name here.
  absl::flat_hash_map<std::string, uint32_t> first;
  std::vector<std::string> terms;
  std::string key;
  std::vector<uint32_t> barrel(n, 0);  // width of a runtime shift's amount, when it is not a word select
  in_start_.reserve(n + 1);
  for (uint32_t i = 0; i < n; ++i) {
    const auto& node = node_[i];
    op_[i] = type_op_of(node);
    size_[i] = graph_util::is_source_inversion(node) ? 0 : graph_util::predict_abc_size(node);  // pass.partition copies those to every reader
    for (const auto& pin : node.out_sorted_pins()) {
      bits_[i] = std::max(bits_[i], static_cast<uint32_t>(std::max(0, static_cast<int>(bits_of(pin)))));
    }
    in_start_.push_back(static_cast<uint32_t>(in_.size()));
    seeded_[i] = seeded && graph_util::has_color(node) && graph_util::color_of(node) != NO_COLOR;
    const Color_opts::Clock_pins* clocks = nullptr;
    if (op_[i] == Ntype_op::Sub && !opts.memory_cells.empty()) {
      if (const auto io = node.get_subnode_io()) {
        if (const auto it = opts.memory_cells.find(io->get_name()); it != opts.memory_cells.end()) {
          clocks = &it->second;
        }
      }
    }
    memory_[i] = !seeded_[i] && (clocks || (op_[i] == Ntype_op::Memory && opts.macro(node)));
    bool pure = !seeded_[i] && Ntype::is_comb(op_[i]) && op_[i] != Ntype_op::Sub && op_[i] != Ntype_op::Clock_cell && !node.is_loop_break();
    terms.clear();
    // A shift by `index * scale + bias` picks a whole word: it is a mux over the index, and that is what the mapper makes
    // of it. The cells in between are copied into its color (trim_color_boundaries), so it reads the index here.
    std::optional<synth::Affine_chain> amount;
    if (op_[i] == Ntype_op::SHL || op_[i] == Ntype_op::SRA) {
      if (const auto by = graph_util::get_driver_of_sink_name(node, "b"); !by.is_invalid() && !by.is_const()) {
        amount = synth::affine_chain(by);
        barrel[i] = amount && amount->scale > 1 ? 0 : static_cast<uint32_t>(std::max(1, static_cast<int>(bits_of(by))));
      }
    }
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto pid = static_cast<uint32_t>(sink.get_port_id());
      const auto role = clocks && clocks->contains(sink.get_pin_name()) ? kClock : control_pin(op_[i], pid);
      for (const auto& read : sink.get_driver_pins()) {  // plural: a compact loop's carry has two
        const auto& driver = amount && sink.get_port_id() == kPidB ? amount->index : read;
        const auto it = driver.is_const() ? index.end() : index.find(driver.get_master_node());
        const auto from = it == index.end() ? kNone : same_[it->second];
        pure = pure && (it == index.end() || it->second < i);
        in_.push_back({from, pid, driver.is_const(), role});
        if (pure) {
          terms.push_back(driver.is_const() ? absl::StrCat(sink.get_port_id(), "=", graph_util::const_of(driver).serialize())
                                            : absl::StrCat(amount && sink.get_port_id() == kPidB ? absl::StrCat(amount->scale, "*", amount->bias, "+") : "",
                                                           sink.get_port_id(), from == kNone ? "i" : "n", from, ".", driver.get_port_id()));
        }
      }
    }
    if (pure) {
      std::ranges::sort(terms);  // operands of one port commute
      key = absl::StrCat(static_cast<int>(op_[i]), ",", bits_[i], ",", node.out_sorted_pins().empty() || graph_util::is_unsign(node.out_sorted_pins().front()));
      for (const auto& t : terms) {
        absl::StrAppend(&key, ";", t);
      }
      same_[i] = first.try_emplace(key, i).first->second;
    }
  }
  in_start_.push_back(static_cast<uint32_t>(in_.size()));
  for (auto& f : in_) {  // a register read its driver before that driver had its name
    f.node = f.node == kNone ? kNone : same_[f.node];
  }

  for (uint32_t i = 0; i < n; ++i) {
    const auto& node = node_[i];
    const auto op = op_[i];
    // An asynchronous RAM need not be marked as a sequential break; its contents hide the path all the same.
    if (seeded_[i] || op == Ntype_op::Memory || memory_[i]) {
      kind_[i] = Kind::box;
    } else if (op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Fflop) {
      kind_[i] = Kind::reg;
    } else if (node.is_loop_break()) {
      kind_[i] = Kind::box;
    } else if (op == Ntype_op::Sum ? bits_[i] > rules_.adder_bits
                                   : (op == Ntype_op::Mult || op == Ntype_op::Div || op == Ntype_op::Rem) && size_[i] >= rules_.operator_size) {
      kind_[i] = Kind::arith;
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    if (same_[i] != i) {
      kind_[i] = Kind::copy;
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    if (kind_[i] == Kind::soft && size_[i] >= rules_.operator_size && barrel[i] != 0 && select_bits(i, barrel[i]) >= rules_.shift_stages) {
      kind_[i] = Kind::shift;
    }
  }
  mark_dead(g);

  out_.resize(n);
  for (uint32_t i = 0; i < n; ++i) {
    if (kind_[i] == Kind::dead || kind_[i] == Kind::copy) {
      continue;
    }
    for (const auto& f : fanin(i)) {
      if (f.node != kNone && (out_[f.node].empty() || out_[f.node].back() != i)) {
        out_[f.node].push_back(i);
      }
    }
  }
  mark_control();
  walls_ = static_cast<size_t>(std::count_if(kind_.begin(), kind_.end(), [](Kind k) { return k == Kind::arith || k == Kind::shift || k == Kind::box; }));
}

// Compile keeps a Hotmux nobody reads (an exclusivity obligation that simulation
// and formal still check) and the cone behind it. Synthesis deletes both, so
// they must not add a reader here: a shared value is what starts a new cone.
void Partition::mark_dead(hhds::Graph* g) {
  absl::flat_hash_map<hhds::Node_class, uint32_t> index;
  index.reserve(size());
  for (uint32_t i = 0; i < size(); ++i) {
    index.emplace(node_[i], i);
  }
  std::vector<uint8_t> live(size(), 0);
  output_.assign(size(), 0);
  std::vector<uint32_t> work;
  const auto mark = [&](uint32_t i) {
    if (i != kNone && !live[i]) {
      live[i] = 1;
      work.push_back(i);
    }
  };
  for (const auto& sink : g->get_output_node().inp_sorted_pins()) {
    for (const auto& driver : sink.get_driver_pins()) {
      if (const auto it = index.find(driver.get_master_node()); it != index.end()) {
        output_[same_[it->second]] = 1;
        mark(same_[it->second]);
      }
    }
  }
  for (uint32_t i = 0; i < size(); ++i) {
    if (kind_[i] == Kind::box || kind_[i] == Kind::reg || !Ntype::is_comb(op_[i]) || op_[i] == Ntype_op::Clock_cell) {
      mark(i);
    }
  }
  while (!work.empty()) {
    const auto i = work.back();
    work.pop_back();
    for (const auto& f : fanin(i)) {
      mark(f.node);
    }
  }
  for (uint32_t i = 0; i < size(); ++i) {
    if (!live[i] && kind_[i] != Kind::copy) {
      kind_[i] = Kind::dead;
    }
  }
}

// Clock and reset logic. Its paths end at other checks than the data (a reset can be pipelined), so it must not tie two
// data cones together, nor split the one whose logic it also reads. Readers come after their drivers, except registers
// and memories, which settle their own pins.
void Partition::mark_control() {
  const auto n = static_cast<uint32_t>(size());
  control_.assign(n, 0);
  control_net_.assign(n, 0);
  std::vector<uint8_t> data(output_), read(n, 0);
  const auto visit = [&](uint32_t i) {
    const bool wiring = is_wiring(i) && control_net_[i];
    for (const auto& f : fanin(i)) {
      if (f.node == kNone) {
        continue;
      }
      if (const auto role = is_control(i, f); role != 0) {
        read[f.node] = static_cast<uint8_t>(read[f.node] | role);
      } else {
        data[f.node] = 1;
      }
      // Behind wiring only a one-bit driver is the clock or the reset: a data word with a reset among its bits stays data.
      if ((wiring && bits_[f.node] <= 1) || f.control != 0) {
        control_net_[f.node] = 1;
      }
    }
  };
  const auto skip = [&](uint32_t i) { return kind_[i] == Kind::dead || kind_[i] == Kind::copy; };
  for (uint32_t i = 0; i < n; ++i) {
    if (!skip(i) && ends_path(i)) {
      visit(i);
    }
  }
  for (uint32_t i = n; i-- > 0;) {
    if (!skip(i) && !ends_path(i)) {
      control_[i] = data[i] != 0 ? 0 : read[i];
      visit(i);
    }
  }
}

// Rule 1. Collect each wall's wiring, and the walls that share one color.
void Partition::group_walls() {
  const auto n = static_cast<uint32_t>(size());
  wall_.assign(n, kNone);
  std::vector<uint32_t> group(n);
  for (uint32_t i = 0; i < n; ++i) {
    group[i] = i;
  }
  const auto unite = [&](uint32_t a, uint32_t b) { group[find(group, a)] = find(group, b); };

  // Slices of an operator's output: without them it must build every bit.
  for (uint32_t i = 0; i < n; ++i) {
    if (is_wall(i)) {
      wall_[i] = i;
    } else if (is_wiring(i)) {
      if (const auto d = only_input(i); d != kNone && wall_[d] != kNone && kind_[wall_[d]] != Kind::box) {
        wall_[i] = wall_[d];
      }
    }
  }

  // Arithmetic read by one other arithmetic operator alone: splitting a multiply
  // from its accumulate costs a carry chain.
  std::vector<uint32_t> reader(n, kNone);  // the one wall reading all of a wall's output
  std::vector<uint8_t> shared(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    const auto w = wall_[i];
    if (w == kNone || kind_[w] != Kind::arith) {
      continue;
    }
    for (const auto r : out_[i]) {
      if (wall_[r] == w) {
        continue;
      }
      if (kind_[r] != Kind::arith || (reader[w] != kNone && reader[w] != r)) {
        shared[w] = 1;
      }
      reader[w] = r;
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    if (reader[i] != kNone && !shared[i]) {
      unite(i, reader[i]);
    }
  }

  // Packing, and arithmetic too small to be a wall, that only one wall reads. The mapper builds an 8 x 8 product inside
  // the sum it feeds; on its own it needs a carry chain of its own. Readers come first, so a chain of them joins too.
  for (uint32_t i = n; i-- > 0;) {
    const bool soft_arith = kind_[i] == Kind::soft && (op_[i] == Ntype_op::Sum || op_[i] == Ntype_op::Mult);
    if (wall_[i] != kNone || !(soft_arith || is_wiring(i)) || out_[i].empty()) {
      continue;
    }
    uint32_t only = kNone;
    for (const auto r : out_[i]) {
      const auto k = wall_[r] == kNone ? Kind::box : kind_[wall_[r]];
      const auto w = k == Kind::box || (soft_arith && k != Kind::arith) ? kNone : find(group, wall_[r]);
      if (w == kNone || (only != kNone && only != w)) {
        only = kNone;
        break;
      }
      only = w;
    }
    wall_[i] = only;
  }
  // The nodes the source put in one color are one wall as well.
  absl::flat_hash_map<int, uint32_t> named;
  for (uint32_t i = 0; i < n; ++i) {
    if (seeded_[i]) {
      unite(i, named.try_emplace(graph_util::color_of(node_[i]), i).first->second);
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    if (wall_[i] != kNone) {
      wall_[i] = find(group, wall_[i]);
    }
  }
}

// Clock inference runs *after* coloring. Follow the original enables as well as explicit gates.
// A value read by data logic too is often the very predicate we want the enable mapper to see.
void Partition::mark_enables() {
  const auto n = static_cast<uint32_t>(size());
  enable_.assign(n, 0);
  if (rules_.small_size == 0) {
    limit_ = UINT64_MAX;  // Structural coloring without size-based packing.
    return;
  }
  uint64_t total = 0;
  for (uint32_t i = 0; i < n; ++i) {
    if (kind_[i] == Kind::dead || kind_[i] == Kind::copy) {
      continue;
    }
    // The AIG estimate charges the enable/reset mux but no state. Count one unit per stored bit
    // so a bank of plain registers cannot grow without bound through zero-cost wiring.
    if (kind_[i] == Kind::reg) {
      size_[i] = sat_add(size_[i], bits_[i]);
    }
    total = sat_add(total, size_[i]);
    if (kind_[i] != Kind::reg && op_[i] != Ntype_op::Clock_cell) {
      continue;
    }
    const bool gate_latch = op_[i] == Ntype_op::Latch && std::ranges::any_of(out_[i], [&](uint32_t r) { return (control_[r] & kClock) != 0; });
    for (const auto& f : fanin(i)) {
      if (f.node != kNone && (f.pid == 4 || (gate_latch && f.pid == 3) || clock_enable(i, f))) {
        enable_[f.node] = 1;
      }
    }
  }
  // Quantize in small-color units so small edits usually leave the budget unchanged.
  constexpr uint64_t step = Synth_rules{}.small_size;
  limit_ = std::max({rules_.small_size, rules_.floor_size, std::min(rules_.color_size, ((total / 10 + step - 1) / step) * step)});
  for (uint32_t i = n; i-- > 0;) {
    if (!enable_[i]) {
      continue;
    }
    if (wall_[i] != kNone || ends_path(i) || control_[i] || size_[i] > limit_) {
      enable_[i] = 0;
      continue;
    }
    for (const auto& f : fanin(i)) {
      if (f.node < i && !ends_path(f.node)) {
        enable_[f.node] = 1;
      }
    }
  }
}

// Work backwards from data, address and enable pins before cutting muxes or computing
// overlap. Each driver is expanded once even if it feeds many banks. A register joins
// as the launch point, but stops the walk. A second SRAM has its own input walk.
std::vector<uint32_t> Partition::memory_cones() const {
  if (std::ranges::none_of(memory_, [](uint8_t v) { return v != 0; })) {
    return {};
  }
  const auto n = static_cast<uint32_t>(size());
  std::vector<uint32_t> owner(n, kNone), work;
  for (uint32_t i = 0; i < n; ++i) {
    if (memory_[i]) {
      owner[i] = i;
      work.push_back(i);
    }
  }
  while (!work.empty()) {
    const auto i = work.back();
    work.pop_back();
    for (const auto& f : fanin(i)) {
      const auto d = f.node;
      if (d == kNone || is_control(i, f) || control_[d] || (kind_[d] == Kind::box && !memory_[d]) || op_[d] == Ntype_op::Clock_cell) {
        continue;
      }
      if (owner[d] == kNone) {
        owner[d] = find(owner, i);
        if (!ends_path(d)) {
          work.push_back(d);
        }
      } else {
        owner[find(owner, d)] = find(owner, i);
      }
    }
  }
  return owner;
}

// Keep the SRAM input cones and the regions selected by overlap together. Finish
// before packing so unrelated small islands cannot enlarge a memory group.
void Partition::join_memory_cones(std::vector<uint32_t>& owner) {
  if (owner.empty()) {
    return;
  }
  std::vector<uint32_t> into(size());
  std::iota(into.begin(), into.end(), 0U);
  for (uint32_t i = 0; i < size(); ++i) {
    if (owner[i] == kNone) {
      continue;
    }
    const auto a = find(into, join_[cone_[i]]);
    const auto b = find(into, find(owner, i));
    if (a != b) {
      into[a] = b;
      ++joins_;
    }
  }
  for (auto& c : join_) {
    c = find(into, c);
  }
}

// The output of a data mux ends a cone where other logic reads it: what the mapper makes of the select and the arms does
// not reach past the chosen value, short of that value having constant bits (which satopt folds). Muxes feeding each
// other's arms are one selection tree, a register stores the value as it is, and wiring is looked through by its own
// readers, so none of those is a cut.
bool Partition::is_cut(uint32_t driver, uint32_t reader) const {
  const auto is_mux = [&](uint32_t i) { return op_[i] == Ntype_op::Mux || op_[i] == Ntype_op::Hotmux; };
  // A data reader must not claim the shared prefix of an enable before its other terms can join it.
  if (full_[driver] || size_[driver] > limit_ || size_[reader] > limit_ || (enable_[driver] && !enable_[reader])) {
    return true;
  }
  if (control_[driver] != 0 && control_[reader] == 0) {
    return true;  // clock and reset logic ends at the pin
  }
  if (!is_mux(driver) || kind_[driver] != Kind::soft || bits_[driver] <= 1 || kind_[reader] == Kind::reg || size_[reader] == 0) {
    return false;
  }
  if (!is_mux(reader)) {
    return true;
  }
  const auto pins = static_cast<uint32_t>(fanin(reader).size());
  for (const auto& f : fanin(reader)) {
    // Mux: the select is pin 0. Hotmux: (control, value) pairs, then an optional default.
    if (f.node == driver && (op_[reader] == Ntype_op::Mux ? f.pid == 0 : f.pid % 2 == 0 && f.pid < pins / 2 * 2)) {
      return true;
    }
  }
  return false;
}

// Rule 2. Readers come after their drivers, so one backward pass settles it: a
// node whose readers all sit in one cone, or all are one register, joins them.
void Partition::build_cones() {
  const auto n = static_cast<uint32_t>(size());
  cone_.assign(n, kNone);
  full_.assign(n, 0);
  auto cost = size_;
  for (uint32_t i = 0; i < n; ++i) {
    if (wall_[i] != kNone) {
      cone_[i] = wall_[i];
    } else if (kind_[i] == Kind::reg) {
      cone_[i] = i;
    }
  }
  for (uint32_t i = n; i-- > 0;) {
    if (cone_[i] != kNone || kind_[i] == Kind::dead || kind_[i] == Kind::copy) {
      continue;
    }
    uint32_t only = kNone;
    for (const auto r : out_[i]) {
      if (!control_[i] && !reads_as_data(r, i)) {
        continue;  // the clock and reset logic reads what the data cone computes, and takes no part of it
      }
      // A reader not placed yet closes a combinational loop.
      const auto c = wall_[r] == kNone && !is_cut(i, r) ? cone_[r] : kNone;
      if (c == kNone || (only != kNone && only != c)) {
        only = kNone;
        break;
      }
      only = c;
    }
    if (only != kNone && !control_[i]) {
      const auto combined = sat_add(cost[only], size_[i]);
      if (combined > limit_) {
        full_[i] = 1;
        only = kNone;
      } else {
        cost[only] = combined;
      }
    }
    cone_[i] = only == kNone ? i : only;
  }
}

// Rule 3. Every cone that a wall, a register, a cut or nothing at all observes
// is an endpoint, and the logic behind it, back to the previous boundary, is what
// one mapper run could optimize for it. Two endpoints are worth one color when
// they share most of that logic; two that share none cannot help each other.
void Partition::join_overlapping(std::vector<uint32_t>& memory) {
  const auto n = static_cast<uint32_t>(size());
  join_.resize(n);
  for (uint32_t i = 0; i < n; ++i) {
    join_[i] = i;
  }
  // The cones of rule 2, drivers first: only its last node leaves a cone, so node order is cone order. A register's own
  // position says nothing about its data cone, but nothing combinational follows it, so those cones go last.
  std::vector<uint32_t> name, slot(n, kNone);
  for (const bool reg : {false, true}) {
    for (uint32_t i = 0; i < n; ++i) {
      if (cone_[i] == i && wall_[i] == kNone && (kind_[i] == Kind::reg) == reg) {
        slot[i] = static_cast<uint32_t>(name.size());
        name.push_back(i);
      }
    }
  }
  struct Edge {
    uint32_t to;
    uint64_t width;
  };
  const auto n_cones = static_cast<uint32_t>(name.size());
  std::vector<uint64_t> weight(n_cones, 0);
  std::vector<std::vector<Edge>> drivers(n_cones), readers(n_cones), loads(n_cones);  // loads: clock and reset neighbors, no reason to join
  std::vector<std::vector<uint32_t>> taps(n_cones);                                   // the data cones a clock or reset cone reads
  std::vector<uint32_t> enable(n_cones, kNone);                                       // the cone of the enable latch that a clock cone ANDs with
  std::vector<uint8_t> endpoint(n_cones, 0), boxed(n_cones, 0);                       // boxed: a wall reads it
  const auto add = [](std::vector<Edge>& edges, uint32_t to, uint64_t width) {
    for (auto& e : edges) {
      if (e.to == to) {
        e.width += width;
        return;
      }
    }
    edges.push_back({to, width});
  };
  for (uint32_t i = 0; i < n; ++i) {
    if (cone_[i] == kNone) {
      continue;
    }
    const auto here = wall_[i] == kNone ? slot[cone_[i]] : kNone;
    if (here != kNone) {
      weight[here] = sat_add(weight[here], size_[i]);
    }
    for (const auto& f : fanin(i)) {
      if (here != kNone && control_[i] == kClock && op_[i] == Ntype_op::And && enable[here] == kNone && f.node != kNone && kind_[f.node] == Kind::reg
          && op_[f.node] == Ntype_op::Latch && cone_[f.node] != kNone && wall_[f.node] == kNone) {
        enable[here] = slot[cone_[f.node]];
      }
      if (f.node == kNone || ends_path(f.node) || wall_[f.node] != kNone || cone_[f.node] == cone_[i]) {
        continue;
      }
      const auto from = slot[cone_[f.node]];
      if (!control_[f.node] && is_control(i, f)) {
        if (here != kNone && control_[i] != 0) {
          taps[here].push_back(from);
        }
        continue;
      }
      boxed[from] = boxed[from] | static_cast<uint8_t>(here == kNone);
      if (here == kNone || is_cut(f.node, i)) {
        endpoint[from] = 1;
        if (here != kNone && control_[f.node]) {
          add(loads[from], here, 1);
        }
      } else {
        const auto width = std::max<uint64_t>(1, bits_[f.node]);
        // Data may read a clock or a reset too. Every cone with a term of one reset would share its logic with all the
        // others, so that logic is no reason to join: rule 4 places it by its readers alone.
        add(!control_net_[f.node] || control_[i] != 0 ? drivers[here] : loads[here], from, width);
        add(readers[from], here, width);
      }
    }
  }

  std::vector<uint32_t> ends;
  for (uint32_t c = 0; c < n_cones; ++c) {
    if (endpoint[c] || readers[c].empty()) {
      ends.push_back(c);
    }
  }
  const auto n_ends = static_cast<uint32_t>(ends.size());
  // Endpoints can only share logic within one connected cloud, so each cloud numbers its own cones.
  std::vector<uint32_t> cloud(n_cones), local(n_cones, 0);
  for (uint32_t c = 0; c < n_cones; ++c) {
    cloud[c] = c;
  }
  for (uint32_t c = 0; c < n_cones; ++c) {
    for (const auto& e : drivers[c]) {
      cloud[find(cloud, e.to)] = find(cloud, c);
    }
  }
  std::vector<std::vector<uint32_t>> members(n_cones);  // by cloud
  for (uint32_t c = 0; c < n_cones; ++c) {
    auto& m = members[find(cloud, c)];
    local[c] = static_cast<uint32_t>(m.size());
    m.push_back(c);
  }
  std::vector<std::vector<uint32_t>> peers(n_cones);  // endpoints, by cloud
  for (uint32_t e = 0; e < n_ends; ++e) {
    peers[find(cloud, ends[e])].push_back(e);
  }

  std::vector<uint32_t> cluster(n_ends);
  // Reuse the same support walk and overlap threshold for the SRAM cones. Collect
  // matches separately so that a new match cannot change the next endpoint's score.
  std::vector<uint64_t> shared_memory(memory.size());
  std::vector<uint32_t> touched;
  std::vector<std::pair<uint32_t, uint32_t>> matches;
  for (uint32_t e = 0; e < n_ends; ++e) {
    cluster[e] = e;
  }
  for (uint32_t which = 0; which < n_cones; ++which) {
    const auto& cones = members[which];
    const auto& mine = peers[which];
    const auto k = static_cast<uint32_t>(mine.size());
    if (k < 2) {
      continue;
    }
    const auto words = (cones.size() + 63) / 64;
    std::vector<uint64_t> behind(k * words, 0), total(k, 0);  // the cones behind each endpoint, and their size
    for (uint32_t e = 0; e < k; ++e) {
      auto* set = &behind[e * words];
      std::vector<uint32_t> work{ends[mine[e]]};
      while (!work.empty()) {
        const auto c = work.back();
        work.pop_back();
        auto& word = set[local[c] / 64];
        const auto bit = uint64_t{1} << (local[c] % 64);
        if ((word & bit) != 0) {
          continue;
        }
        word |= bit;
        total[e] = sat_add(total[e], weight[c]);
        if (!memory.empty() && memory[name[c]] != kNone && weight[c]) {
          const auto group = find(memory, name[c]);
          if (!shared_memory[group]) {
            touched.push_back(group);
          }
          shared_memory[group] = sat_add(shared_memory[group], weight[c]);
        }
        for (const auto& d : drivers[c]) {
          work.push_back(d.to);
        }
      }
      const auto end = name[ends[mine[e]]];
      uint32_t best = kNone;
      for (const auto group : touched) {
        if (memory[end] == kNone && total[e] <= limit_ && shared_memory[group] >= total[e] - shared_memory[group]) {
          best = std::min(best, group);
        }
        shared_memory[group] = 0;
      }
      if (best != kNone) {
        matches.emplace_back(end, best);
      }
      touched.clear();
    }
    // Most pairs touch only a handful of the cloud's words. Keep the
    // dense bitsets for O(1) probes and enumerate the smaller support.
    std::vector<std::vector<uint32_t>> active(k);
    const auto refresh = [&](uint32_t e) {
      active[e].clear();
      for (uint32_t w = 0; w < words; ++w) {
        if (behind[e * words + w]) {
          active[e].push_back(w);
        }
      }
    };
    for (uint32_t e = 0; e < k; ++e) {
      refresh(e);
    }
    struct Pair {
      uint64_t shared;
      uint32_t a, b, age_a, age_b;  // a < b; stale once either has grown
    };
    const auto after = [](const Pair& x, const Pair& y) { return std::tie(x.shared, y.a, y.b) < std::tie(y.shared, x.a, x.b); };
    std::priority_queue<Pair, std::vector<Pair>, decltype(after)> queue(after);
    std::vector<uint32_t> age(k, 0);
    std::vector<uint8_t> merged(k, 0);
    const auto consider = [&](uint32_t a, uint32_t b) {
      if (a > b) {
        std::swap(a, b);
      }
      if (std::max(total[a], total[b]) > limit_ - rules_.small_size) {
        return;  // their union cannot fit
      }
      uint64_t shared = 0;
      const auto *x = &behind[a * words], *y = &behind[b * words];
      for (const auto w : active[active[a].size() < active[b].size() ? a : b]) {
        for (auto both = x[w] & y[w]; both != 0; both &= both - 1) {
          shared = sat_add(shared, weight[cones[w * 64 + static_cast<size_t>(std::countr_zero(both))]]);
        }
      }
      // Leave room for one small neighbor. Shared gates are already in both totals.
      if (shared != 0 && sat_add(total[a], total[b] - shared) <= limit_ - rules_.small_size && shared >= (std::min(total[a], total[b]) + 1) / 2) {
        queue.push({shared, a, b, age[a], age[b]});
      }
    };
    for (uint32_t a = 0; a < k; ++a) {
      for (uint32_t b = a + 1; b < k; ++b) {
        consider(a, b);
      }
    }
    while (!queue.empty()) {
      const auto top = queue.top();
      queue.pop();
      if (merged[top.a] || merged[top.b] || age[top.a] != top.age_a || age[top.b] != top.age_b) {
        continue;
      }
      for (size_t w = 0; w < words; ++w) {
        behind[top.a * words + w] |= behind[top.b * words + w];
      }
      refresh(top.a);
      total[top.a] = sat_add(total[top.a], total[top.b] - top.shared);
      merged[top.b] = 1;
      ++age[top.a];
      ++joins_;
      cluster[find(cluster, mine[top.b])] = find(cluster, mine[top.a]);
      for (uint32_t other = 0; other < k; ++other) {
        if (other != top.a && !merged[other]) {
          consider(top.a, other);
        }
      }
    }
  }

  // Logic that several clusters read is a color of its own, one per distinct set of readers. Downstream the set only
  // shrinks, so no path comes back to a color it left: handing it to one of the readers instead makes the colors feed
  // each other, and a long path is then mapped in slices that cannot see one another.
  std::vector<uint32_t> color(n_cones, kNone);
  {
    absl::flat_hash_map<std::vector<uint32_t>, uint32_t> first;  // set of clusters -> the cone that names its color
    std::vector<const std::vector<uint32_t>*> set(n_cones, nullptr);
    std::deque<std::vector<uint32_t>> kept;
    std::vector<uint32_t> own(n_cones, kNone), all;
    std::vector<uint64_t> packed(n_cones, 0);
    for (uint32_t e = 0; e < n_ends; ++e) {
      own[ends[e]] = find(cluster, e);
    }
    for (uint32_t c = n_cones; c-- > 0;) {
      all.clear();
      if (own[c] != kNone) {
        all.push_back(own[c]);
      }
      const std::vector<uint32_t>* last = nullptr;
      for (const auto& e : readers[c]) {
        if (const auto* r = set[e.to]; r != nullptr && r != last) {  // nullptr: a reader on a combinational loop
          all.insert(all.end(), r->begin(), r->end());
          last = r;
        }
      }
      std::ranges::sort(all);
      all.erase(std::ranges::unique(all).begin(), all.end());
      if (all.empty()) {
        color[c] = c;
        continue;
      }
      const auto [it, added] = first.try_emplace(all, c);
      if (added) {
        kept.push_back(all);
      }
      set[c] = added ? &kept.back() : set[it->second];
      // Several independent cones can have exactly the same set of readers.
      // Keep that set for propagation even when it needs more than one color.
      if (sat_add(packed[it->second], weight[c]) > limit_) {
        it->second = c;
      }
      color[c] = it->second;
      packed[color[c]] = sat_add(packed[color[c]], weight[c]);
    }
  }
  const auto most_shared = [&](const std::vector<Edge>& edges, uint32_t except) {
    std::vector<Edge> sum;
    for (const auto& e : edges) {
      if (color[e.to] != except) {
        add(sum, color[e.to], e.width);
      }
    }
    const auto best = std::ranges::max_element(sum, [](const Edge& x, const Edge& y) { return std::tie(x.width, y.to) < std::tie(y.width, x.to); });
    return best == sum.end() ? kNone : best->to;
  };
  // A cone without logic is wiring: alone it would only be a module of wires.
  std::vector<uint64_t> held(n_cones, 0);
  for (uint32_t c = 0; c < n_cones; ++c) {
    held[color[c]] = sat_add(held[color[c]], weight[c]);
  }
  for (uint32_t c = n_cones; c-- > 0;) {
    if (held[color[c]] != 0) {
      continue;
    }
    auto best = most_shared(readers[c], color[c]);
    best = best == kNone ? most_shared(drivers[c], color[c]) : best;
    best = best == kNone ? most_shared(loads[c], color[c]) : best;
    color[c] = best == kNone ? color[c] : best;
  }
  // What is left of the reset logic is one color, and so is the clock logic: it is little, and none of it is on a data
  // path that a boundary could hurt. Logic both read goes with the reset, which the clock then follows. But a clock gate
  // goes with its enable latch, which the mapper merges into one cell, and other clock logic with its registers when one
  // color has them all, where an inverted clock selects a negative-edge register.
  const auto is_control_color = [&](uint32_t c) { return control_[name[color[c]]] != 0; };
  constexpr uint32_t kMany = kNone - 1;
  std::vector<uint32_t> clocked(n_cones, kNone);  // the color of its enable latch, or else the one color of its registers
  for (uint32_t c = n_cones; c-- > 0;) {
    if (control_[name[c]] != kClock || !is_control_color(c)) {
      continue;
    }
    auto& one = clocked[c];
    const auto meet = [&](uint32_t to) { one = one == kNone || one == to ? to : kMany; };
    if (boxed[c]) {
      meet(kMany);
    }
    for (const auto* edges : {&loads[c], &readers[c]}) {
      for (const auto& e : *edges) {
        meet(!is_control_color(e.to) ? color[e.to] : clocked[e.to] != kNone ? clocked[e.to] : kMany);
      }
    }
    if (enable[c] != kNone) {
      one = color[enable[c]];
    }
    // Data logic of another color may follow that color: reading it there would return to a color its path left.
    if (one < kMany && std::ranges::any_of(taps[c], [&](uint32_t d) { return color[d] != one; })) {
      one = kMany;
    }
  }
  std::array<uint32_t, 2> group{kNone, kNone};
  for (uint32_t c = 0; c < n_cones; ++c) {
    const auto role = control_[name[c]];
    if (clocked[c] < kMany) {
      color[c] = clocked[c];
    } else if (role != 0 && is_control_color(c)) {
      auto& first = group[(role & kReset) != 0 ? 1 : 0];
      first = first == kNone ? c : first;
      color[c] = first;
    }
  }
  for (uint32_t c = 0; c < n_cones; ++c) {
    join_[name[c]] = name[color[c]];
  }
  for (const auto& [end, bank] : matches) {
    memory[end] = bank;
  }
}

// Rule 6. Prefer enable paths, then the strongest connections that fit the budget of a group.
void Partition::join_small() {
  const auto n = static_cast<uint32_t>(size());
  const auto color_at = [&](uint32_t i) { return i == kNone || cone_[i] == kNone || seeded_[i] ? kNone : join_[cone_[i]]; };
  std::vector<uint64_t> held(n, 0);
  std::vector<uint8_t> fixed(n, 0), used(n, 0);  // fixed: a wall, the reset color or the clock color
  for (uint32_t i = 0; i < n; ++i) {
    if (const auto c = color_at(i); c != kNone) {
      held[c] = sat_add(held[c], size_[i]);
      used[c] = 1;
      fixed[c] = fixed[c] | static_cast<uint8_t>(is_wall(i) || control_[c] != 0);
    }
  }
  std::vector<uint32_t> into(n);
  for (uint32_t i = 0; i < n; ++i) {
    into[i] = i;
  }
  const auto room = std::min(limit_, std::max(rules_.small_size, rules_.group_size));
  const auto fits = [&](uint32_t a, uint32_t b) { return sat_add(held[a], held[b]) <= room; };
  const auto is_small = [&](uint32_t c) { return used[c] && into[c] == c && !fixed[c] && held[c] < rules_.small_size; };
  const auto join = [&](uint32_t a, uint32_t b) {
    a = find(into, a);
    b = find(into, b);
    if (a == b || !fits(a, b)) {
      return false;
    }
    if (b < a) {
      std::swap(a, b);
    }
    into[b] = a;
    held[a] = sat_add(held[a], held[b]);
    ++joins_;
    return true;
  };
  // Work back from the sampled end first. Union whole neighboring colors, never move a term
  // out of its existing cone. Recheck capacity at every union, including simultaneous choices below.
  for (uint32_t i = n; i-- > 0;) {
    if (!enable_[i]) {
      continue;
    }
    const auto a = color_at(i);
    if (a == kNone || fixed[a]) {
      continue;
    }
    for (const auto& f : fanin(i)) {
      const auto b = color_at(f.node);
      if (b != kNone && !fixed[b] && enable_[f.node]) {
        join(a, b);
      }
    }
  }
  for (bool joined = true; joined;) {
    joined = false;
    absl::flat_hash_map<std::pair<uint32_t, uint32_t>, uint64_t> bits;  // small color, neighbor -> bits that cross
    for (uint32_t i = 0; i < n; ++i) {
      auto here = color_at(i);
      if (here == kNone || fixed[here]) {
        continue;
      }
      here = find(into, here);
      for (const auto& f : fanin(i)) {
        auto from = color_at(f.node);
        if (from == kNone || fixed[from] || is_control(i, f)) {
          continue;
        }
        from = find(into, from);
        if (from != here && fits(from, here)) {
          const auto width = std::max<uint64_t>(1, bits_[f.node]);
          for (const auto& [a, b] : {
                   std::pair{here, from},
                   std::pair{from, here}
          }) {
            if (is_small(a)) {
              // A cut inside a path costs optimization opportunities. A Q boundary already ends it.
              bits[{a, b}] += width * (ends_path(f.node) ? 1U : 16U);
            }
          }
        }
      }
    }
    std::vector<std::pair<uint64_t, uint32_t>> best(n, {0, kNone});
    for (const auto& [edge, width] : bits) {
      auto& b = best[edge.first];
      if (width > b.first || (width == b.first && edge.second < b.second)) {
        b = {width, edge.second};
      }
    }
    for (uint32_t c = 0; c < n; ++c) {
      joined = (best[c].second != kNone && join(c, best[c].second)) || joined;
    }
  }
  // What is left has no neighbor with room for it. The islands of one instance go together, so that an edit moves none of another
  // instance. The few of a small instance go with those of the instance around it.
  struct Islands {
    std::vector<uint32_t> colors;
    uint64_t held = 0;
  };
  std::map<std::string, Islands, std::less<>> islands;  // by the path of the instance
  for (uint32_t c = 0; c < n; ++c) {
    if (is_small(c)) {
      auto& here = islands[opts_.instance ? std::string(opts_.instance(node_[c])) : std::string{}];
      here.colors.push_back(c);
      here.held += held[c];
    }
  }
  while (!islands.empty()) {
    const auto last = islands.extract(std::prev(islands.end()));  // the paths sort an instance before those inside it
    const auto& here = last.mapped();
    if (std::string_view path = last.key(); here.held < rules_.small_size && !path.empty()) {
      path.remove_suffix(1);
      auto& around = islands[std::string(path.substr(0, path.rfind('.') + 1))];
      around.colors.insert(around.colors.end(), here.colors.begin(), here.colors.end());
      around.held += here.held;
      continue;
    }
    uint32_t open = kNone;
    for (const auto c : here.colors) {
      if (open == kNone || !join(open, c)) {
        open = c;
      }
    }
  }
  for (auto& c : join_) {
    c = find(into, c);
  }
}

void Partition::run() {
  group_walls();
  mark_enables();
  auto memories = memory_cones();
  build_cones();
  join_overlapping(memories);
  join_memory_cones(memories);
  join_small();
}

// Ids count up in topological order, so the same graph always gets the same ones.
Node2Id Partition::colors() const {
  const auto n = static_cast<uint32_t>(size());
  std::vector<int> id(n, 0), color(n, 0);
  int next = 0;
  for (uint32_t i = 0; i < n; ++i) {
    if (kind_[i] == Kind::copy) {
      color[i] = color[same_[i]];
    }
    if (cone_[i] == kNone || seeded_[i]) {
      continue;
    }
    const auto c = join_[cone_[i]];
    if (id[c] == 0) {
      id[c] = ++next;
    }
    color[i] = id[c];
  }
  Node2Id out;
  out.reserve(n);
  for (uint32_t i = 0; i < n; ++i) {
    if (kind_[i] == Kind::dead || (kind_[i] == Kind::copy && color[i] == 0)) {  // rides with what feeds it, and never adds a color
      for (const auto& f : fanin(i)) {
        if (f.node != kNone && color[f.node] != 0) {
          color[i] = color[f.node];
          break;
        }
      }
      color[i] = color[i] != 0 ? color[i] : std::min(next, 1);
    }
    if (color[i] != 0) {
      out[node_[i]] = color[i];
    }
  }
  return out;
}

}  // namespace

Color_synth::Color_synth(Color_opts opts_, Synth_rules rules_) : opts(std::move(opts_)), rules(rules_) {}

void Color_synth::keep_clock_gates_whole(hhds::Graph* g, Node2Id& colors) {
  // A latch-based CLOCK GATE (`clk & en_l`, en_l a latch whose Q feeds only that
  // AND) is one Liberty cell to the mapper, which recognizes it only when the
  // latch and the AND share a region. A latch joins the color of its enable
  // logic, so move it, and the one-bit identities on the way, to the AND's.
  for (auto node : g->body().nodes()) {
    if (type_op_of(node) != Ntype_op::Latch) {
      continue;
    }
    std::vector<hhds::Node_class> path{node};
    hhds::Node_class gate;
    bool ok = true;
    for (size_t k = 0; k < path.size() && ok && path.size() < 8; ++k) {
      for (const auto& e : path[k].out_edges()) {
        const auto sn = e.sink.get_master_node();
        const auto so = type_op_of(sn);
        if (so == Ntype_op::And && (gate.is_invalid() || sn == gate)) {
          gate = sn;
        } else if ((so == Ntype_op::Get_mask || so == Ntype_op::Sext) && k + 1 == path.size()) {
          path.push_back(sn);
        } else {
          ok = false;
          break;
        }
      }
    }
    if (!ok || gate.is_invalid()) {
      continue;
    }
    const auto it = colors.find(gate);
    if (it == colors.end()) {
      continue;
    }
    const int c = it->second;
    for (const auto& p : path) {
      colors[p] = c;
    }
  }
}

void Color_synth::label(hhds::Graph* g) {
  livehd::synth_attr::seed_groups(g);
  Partition partition(g, opts, rules, has_seeded_coloring(g));
  partition.run();
  auto colors = partition.colors();
  keep_clock_gates_whole(g, colors);
  const int n_colors = apply_coloring(g, colors, opts.sizes);
  if (opts.verbose) {
    std::print(stderr, "[color.synth] {}: {} color(s), {} wall operator(s), {} overlapping cone(s) joined\n", g->get_name(), n_colors, partition.n_walls(),
               partition.n_joins());
  }
}

}  // namespace livehd::color
