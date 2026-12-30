// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "array_writes.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/node_hash_map.h"
#include "affine_amount.hpp"
#include "attr_carry.hpp"
#include "cprop_muxctx.hpp"
#include "memory_view.hpp"
#include "node_util.hpp"

namespace livehd::synth {
namespace gu = livehd::graph_util;

namespace {

using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
using Id = uint32_t;

constexpr size_t kMaxEntries = size_t{1} << 12;  // index values of one write
constexpr size_t kMaxReads = size_t{1} << 8;     // index values of one read
constexpr size_t kMaxParts = size_t{1} << 22;    // windows of all words of a graph
constexpr size_t kMaxChain = 16;                 // writes over each other that a select looks through
constexpr size_t kMaxTerms = 16;                 // of one condition
constexpr int kMaxSteps = 64;                    // to decide one condition from another, or to look for readers
constexpr int kMaxNested = 4;                    // cells of a condition, of a select of constants, or reads of what a read gives
constexpr int kMaxDepth = 1024;                  // cells behind one window, or wires behind one bit
constexpr int kMaxIndexBits = 6;                 // of a multiplexer with an arm for each number

// The bits of one window as an unsigned number. Equal values share an id, and a value comes after those that it reads.
struct Value {
  enum class Kind : uint8_t { constant, slice, select, table, logic };
  Kind kind = Kind::constant;
  int width = 0;
  Dlop number;  // constant
  Pin word;     // slice: bits [low, low+width) of this pin. table: the pin that picks a value
  int low = 0;
  Ntype_op op = Ntype_op::Invalid;  // logic: And, Or or Xor of two values
  std::vector<Id> when;             // select: conditions of which at most one holds. slice: the same, when it lies in an entry of an array
  std::vector<Id> in;               // logic: the operands. table: the values. select and slice: the value for each condition, then the
                                    // one for none
  int depth = 0;
  Node origin;
};

struct Condition {
  enum class Kind : uint8_t { constant, bit, equal, inverse, all, any };
  Kind kind = Kind::constant;
  Id value = 0;        // bit: the one that is 1. equal: what is compared,
  Id number = 0;       //   with this constant
  std::vector<Id> of;  // inverse, all, any
  bool entry = false;  // reads the index of a write
  int depth = 0;
  Node origin;
};
constexpr Id kNever = 0, kAlways = 1;

struct Part {
  int low = 0;
  Id value = 0;
};

// The windows of one pin, from bit 0 up to its width.
using Word = std::vector<Part>;

bool is_runtime_shift(const Node& node) { return gu::type_op_of(node) == Ntype_op::SHL && !gu::get_driver_of_sink_name(node, "b").is_const(); }

// All that reads `old` reads `pin` instead.
void replace_pin(const Pin& old, const Pin& pin) {
  std::vector<Pin> sinks;
  for (const auto& edge : old.out_edges()) {
    sinks.push_back(edge.sink);
  }
  for (const auto& sink : sinks) {
    gu::drop_drivers(sink);
    pin.connect_sink(sink);
  }
}

// What a memory without a clock and without writes holds for the reads at its ports.
struct Held {
  Pin word;
  int bits = 0, size = 0;
  std::vector<Pin> index;  // of each port
};
std::optional<Held> held_by(const Node& node) {
  if (gu::type_op_of(node) != Ntype_op::Memory) {
    return std::nullopt;
  }
  const auto memory = gu::memory_view(node);
  const auto& word = memory.update;
  if (!memory.is_array() || !memory.writes.empty() || word.is_invalid() || word.is_const() || !memory.update_enable.is_invalid() || !gu::is_unsign(word)
      || memory.bits <= 0 || memory.bits * memory.size != gu::bits_of(word)) {
    return std::nullopt;
  }
  if (std::ranges::any_of(node.out_sorted_pins(), [&](const Pin& pin) { return gu::bits_of(pin) > memory.bits; })) {
    return std::nullopt;
  }
  Held held{word, static_cast<int>(memory.bits), static_cast<int>(memory.size), {}};
  for (const auto& port : memory.reads) {
    if (!port.enable.is_invalid() && (!port.enable.is_const() || gu::const_of(port.enable).is_known_zero())) {
      return std::nullopt;
    }
    held.index.push_back(port.addr);
  }
  return held;
}

// A number that a position can have, and the condition on its indexes.
struct Place {
  int low = 0;
  Id when = 0;
};

// The word that a pin reads an entry of, with a shift to the right or from a memory that holds the word.
struct Lookup {
  Pin word;
  int stride = 1;             // bits of the word from one position to the next
  int entry = 0;              // bits from one place to the next one
  std::vector<Place> places;  // none when the position can not be decoded
};

// Whether a cell can go when nothing reads it.
bool is_removable(const Node& node) {
  const auto op = gu::type_op_of(node);
  return (Ntype::is_comb(op) && op != Ntype_op::Hotmux && op != Ntype_op::Clock_cell && !gu::has_runtime_check(node)) || held_by(node);
}

// Deletes the `cells` that nothing reads, the last one first, and what only they read.
void remove_unread(std::vector<Node> cells) {
  const absl::flat_hash_set<Node> given(cells.begin(), cells.end());
  while (!cells.empty()) {
    const auto node = cells.back();
    cells.pop_back();
    if (node.is_invalid() || node.has_out_edges() || !(given.contains(node) || is_removable(node))) {
      continue;
    }
    for (const auto& sink : node.inp_sorted_pins()) {
      if (const auto driver = sink.get_driver_pin(); !driver.is_const()) {
        cells.push_back(driver.get_master_node());
      }
    }
    node.del_node();
  }
}

class Array_words {
  hhds::Graph& graph_;
  std::deque<Value> values_;  // a reference stays valid while others are added
  std::deque<Condition> conditions_;
  absl::flat_hash_map<std::vector<uint64_t>, Id> value_ids_, condition_ids_;
  absl::flat_hash_map<std::pair<uint64_t, int>, std::vector<Id>> constants_;
  absl::flat_hash_map<std::tuple<Id, int, int>, Id> cuts_;
  absl::flat_hash_map<std::tuple<Pin, int, int>, Id> slices_;
  absl::flat_hash_map<std::tuple<Id, Id, bool>, Id> reductions_;
  absl::flat_hash_set<Id> indexes_;  // of writes
  absl::flat_hash_map<std::tuple<Ntype_op, Id, Id>, std::optional<Id>> folds_;

  absl::flat_hash_map<Pin, Word> words_;
  absl::flat_hash_set<Node> members_;
  std::vector<Node> order_;  // the members, producers first
  size_t parts_ = 0;
  size_t made_logic_ = 0;
  int reading_ = 0;  // entries of entries
  absl::node_hash_map<Node, std::optional<Held>> held_;
  absl::node_hash_map<Pin, Lookup> lookups_;
  absl::flat_hash_map<Pin, int> used_;  // the low bits of a pin that matter to what reads it, where these are not all
  Node origin_;

  absl::flat_hash_map<Id, Pin> value_pins_, condition_pins_;
  absl::flat_hash_map<Pin, Pin> word_pins_;

  static uint64_t key_of(const Pin& pin) { return static_cast<uint64_t>(pin.get_class_index().value); }

  const std::optional<Held>& held(const Node& node) {
    const auto [it, fresh] = held_.try_emplace(node);
    if (fresh) {
      it->second = held_by(node);
    }
    return it->second;
  }

  // ---- bits that matter --------------------------------------------------------

  static constexpr int kAll = std::numeric_limits<int>::max();

  [[nodiscard]] int used(const Pin& pin) const {
    const auto it = used_.find(pin);
    const int bits = gu::bits_of(pin);
    return it != used_.end() ? it->second : bits > 0 ? bits : kAll;
  }

  // How many low bits of its driver matter to `sink`.
  [[nodiscard]] int used_by(const Pin& sink) const {
    const auto node = sink.get_master_node();
    const auto result = [&] { return used(node.create_driver_pin(0)); };
    switch (gu::type_op_of(node)) {
      case Ntype_op::Get_mask: {
        const auto range = gu::bit_range(node);
        return range ? range->first + std::min(range->second - range->first, result()) : kAll;
      }
      // No bit moves to a lower position.
      case Ntype_op::Set_mask: return gu::bit_range(node) ? result() : kAll;
      case Ntype_op::Not     :
      case Ntype_op::And     :
      case Ntype_op::Or      :
      case Ntype_op::Xor     : return result();
      case Ntype_op::Concat  : return sink.get_port_id() % 2 == 0 ? result() : kAll;
      case Ntype_op::Hotmux  : return sink.get_port_id() % 2 == 1 ? result() : kAll;
      case Ntype_op::Mux     : return sink.get_port_id() > 0 ? result() : kAll;
      default                : return kAll;
    }
  }

  // The shift of a wide index reaches far beyond the array. `nodes`: producers first. In a loop of cells a reader can come before what
  // it reads, and then all bits count.
  void find_used(const std::vector<Node>& nodes) {
    for (auto node = nodes.rbegin(); node != nodes.rend(); ++node) {
      if (!Ntype::is_comb(gu::type_op_of(*node))) {
        continue;
      }
      const auto pin = node->create_driver_pin(0);
      int most = 0;
      for (const auto& edge : pin.out_edges()) {
        most = std::max(most, used_by(edge.sink));
      }
      if (most < gu::bits_of(pin)) {
        used_.emplace(pin, most);
      }
    }
  }

  // ---- values -----------------------------------------------------------------

  Id add(Value value) {
    std::vector<uint64_t> key{static_cast<uint64_t>(value.kind),
                              static_cast<uint64_t>(value.width),
                              static_cast<uint64_t>(value.op),
                              static_cast<uint64_t>(value.low),
                              value.word.is_invalid() ? 0 : key_of(value.word),
                              value.when.size()};
    key.insert(key.end(), value.when.begin(), value.when.end());
    key.insert(key.end(), value.in.begin(), value.in.end());
    const auto [it, fresh] = value_ids_.try_emplace(std::move(key), static_cast<Id>(values_.size()));
    if (fresh) {
      if (value.kind != Value::Kind::slice) {
        for (const auto id : value.in) {
          value.depth = std::max(value.depth, values_[id].depth + 1);
        }
        for (const auto id : value.when) {
          value.depth = std::max(value.depth, conditions_[id].depth + 1);
        }
      }
      value.origin = origin_;
      values_.push_back(std::move(value));
    }
    return it->second;
  }

  Id constant(const Dlop& number, int width) {
    auto& same = constants_[{number.hash(), width}];
    for (const auto id : same) {
      if (values_[id].number.same_repr(number)) {
        return id;
      }
    }
    Value value;
    value.width = width;
    value.number = number;
    same.push_back(static_cast<Id>(values_.size()));
    values_.push_back(std::move(value));
    return same.back();
  }
  Id zeros(int width) { return constant(*Dlop::create_integer(0), width); }
  Id ones(int width) { return constant(gu::mask_window_const(0, width), width); }

  [[nodiscard]] bool is_constant(Id id) const { return values_[id].kind == Value::Kind::constant; }
  [[nodiscard]] bool is_zeros(Id id) const { return is_constant(id) && values_[id].number.is_known_zero(); }
  bool is_ones(Id id) { return is_constant(id) && id == ones(values_[id].width); }

  // Selects between constants only. `mask`: each of them is all zeros or all ones.
  bool selects_constants(Id id, bool mask, int depth = 0) {
    const auto& value = values_[id];
    if (value.kind == Value::Kind::constant) {
      return !mask || is_zeros(id) || is_ones(id);
    }
    return value.kind == Value::Kind::select && depth < kMaxNested
           && std::ranges::all_of(value.in, [&](Id in) { return selects_constants(in, mask, depth + 1); });
  }

  // Where wiring takes bit `low` of a pin from, and how many bits from there up it takes from the same place. An invalid pin reads as
  // zeros.
  struct Source {
    Pin pin;
    int low = 0;
    int width = std::numeric_limits<int>::max();
  };
  std::optional<Source> behind(const Pin& pin, int low) {
    if (gu::is_graph_input_pin(pin)) {
      return std::nullopt;
    }
    const auto node = pin.get_master_node();
    const auto operand = [&](std::string_view name) { return gu::get_driver_of_sink_name(node, name); };
    const auto from = [&](const Pin& source, int at, int width = std::numeric_limits<int>::max()) -> std::optional<Source> {
      return source.is_invalid() || (!source.is_const() && gu::bits_of(source) <= 0) ? std::nullopt : std::optional(Source{source, at, width});
    };
    const auto count = [&]() -> std::optional<int> {
      const auto amount = operand("b");
      if (!amount.is_const() || gu::const_of(amount).has_unknowns() || !gu::const_of(amount).is_just_i64()) {
        return std::nullopt;
      }
      const auto k = gu::const_of(amount).to_just_i64();
      return k >= 0 && k <= gu::bits_of(pin) ? std::optional(static_cast<int>(k)) : std::nullopt;
    };
    switch (gu::type_op_of(node)) {
      case Ntype_op::Get_mask: {
        const auto range = gu::bit_range(node);
        if (!range) {
          return std::nullopt;
        }
        const int bits = range->second - range->first;
        return low >= bits ? Source{} : from(operand("a"), range->first + low, bits - low);
      }
      case Ntype_op::Set_mask: {
        const auto range = gu::bit_range(node);
        if (!range) {
          return std::nullopt;
        }
        if (low >= range->first && low < range->second) {
          return from(operand("value"), low - range->first, range->second - low);
        }
        return low < range->first ? from(operand("a"), low, range->first - low) : from(operand("a"), low);
      }
      case Ntype_op::Concat: {
        for (const auto& lane : gu::concat_lanes(node)) {
          if (low >= lane.offset && low < lane.offset + lane.width) {
            return from(lane.value, low - lane.offset, lane.offset + lane.width - low);
          }
        }
        return std::nullopt;
      }
      case Ntype_op::Sext: {
        const auto keep = count();
        return keep && low < *keep ? from(operand("a"), low, *keep - low) : std::nullopt;
      }
      case Ntype_op::SHL: {
        const auto k = count();
        return !k ? std::nullopt : low < *k ? Source{.width = *k - low} : from(operand("a"), low - *k);
      }
      case Ntype_op::SRA: {
        const auto k = count();
        return k ? from(operand("a"), low + *k) : std::nullopt;
      }
      case Ntype_op::Memory: {  // at a constant index
        const auto& memory = held(node);
        const auto port = static_cast<size_t>(pin.get_port_id());
        if (!memory || port >= memory->index.size() || !memory->index[port].is_const() || !gu::const_of(memory->index[port]).is_just_i64()) {
          return std::nullopt;
        }
        const auto entry = gu::const_of(memory->index[port]).to_just_i64();
        return entry >= 0 && entry < memory->size ? from(memory->word, static_cast<int>(entry) * memory->bits + low, memory->bits - low) : std::nullopt;
      }
      default: return std::nullopt;
    }
  }

  // The part of `word` that holds all of bits [low, low+width).
  [[nodiscard]] const Part* part_of(const Word& word, int low, int width) const {
    const auto after = std::ranges::upper_bound(word, low, {}, &Part::low);
    if (after == word.begin()) {
      return nullptr;
    }
    const auto& part = *std::prev(after);
    return low + width <= part.low + values_[part.value].width ? &part : nullptr;
  }

  // Whether `width` bits are all inside of the pin, and of one of its windows, or all in its extension.
  [[nodiscard]] bool in_one_place(const Source& source, int width) const {
    if (source.pin.is_invalid() || source.pin.is_const() || source.low >= gu::bits_of(source.pin)) {
      return true;
    }
    const auto word = words_.find(source.pin);
    return source.low + width <= gu::bits_of(source.pin) && (word == words_.end() || part_of(word->second, source.low, width) != nullptr);
  }

  // How many of the `width` bits of `pin` from bit `low` up come from one place.
  int run_of(Pin pin, int low, int width) {
    for (int steps = kMaxDepth; steps > 0 && !pin.is_const() && low < gu::bits_of(pin); --steps) {
      width = std::min(width, gu::bits_of(pin) - low);
      if (const auto word = words_.find(pin); word != words_.end()) {
        const auto& part = *part_of(word->second, low, 1);
        return std::min(width, part.low + values_[part.value].width - low);
      }
      const auto source = behind(pin, low);
      width = source ? std::min(width, source->width) : width;
      if (!source || source->pin.is_invalid()) {
        break;
      }
      pin = source->pin;
      low = source->low;
    }
    return width;
  }

  static Value slice_of(const Pin& pin, int low, int width) {
    Value slice;
    slice.kind = Value::Kind::slice;
    slice.width = width;
    slice.word = pin;
    slice.low = low;
    return slice;
  }

  // Bits [low, low+width) of `pin`, all of them inside of its width or all of them in its extension.
  Id bits(Pin pin, int low, int width) {
    const int all = width;  // `width` is 1 from a sign on that these bits repeat
    const auto done = [&](Id value) { return width == all ? value : repeat(value, all); };
    for (int steps = kMaxDepth; steps > 0; --steps) {  // wires can form a loop
      if (pin.is_const()) {
        return done(constant(*gu::const_of(pin).get_mask_op(low, low + width), width));
      }
      if (const int size = gu::bits_of(pin); low >= size) {
        if (gu::is_unsign(pin)) {
          return zeros(all);
        }
        low = size - 1;
        width = 1;
      }
      if (const auto word = words_.find(pin); word != words_.end()) {
        if (const auto* part = part_of(word->second, low, width)) {
          return done(cut(part->value, low - part->low, width));
        }
        break;
      }
      if (const auto sign = repeated(pin, low); !sign.is_invalid()) {
        pin = sign;
        low = gu::bits_of(sign) - 1;
        width = 1;
        continue;
      }
      const auto source = behind(pin, low);
      if (!source || source->width < width || !in_one_place(*source, width)) {
        break;
      }
      if (source->pin.is_invalid()) {
        return zeros(all);
      }
      pin = source->pin;
      low = source->low;
    }
    const auto key = std::tuple(pin, low, width);
    if (const auto it = slices_.find(key); it != slices_.end()) {
      return done(it->second);
    }
    auto slice = slice_of(pin, low, width);
    if (reading_ < kMaxNested && !gu::is_graph_input_pin(pin)) {
      ++reading_;
      if (const auto& lookup = lookup_of(pin); !lookup.places.empty() && low + width <= lookup.entry) {
        slices_.emplace(key, add(slice));  // for a loop of cells
        for (const auto& [at, when] : lookup.places) {
          slice.when.push_back(when);
          slice.in.push_back(bits(lookup.word, low + at * lookup.stride, width));
        }
        slice.in.push_back(zeros(width));
      }
      --reading_;
    }
    return done(slices_[key] = add(std::move(slice)));
  }

  Id whole(const Pin& pin) { return bits(pin, 0, gu::bits_of(pin)); }

  const Lookup& lookup_of(const Pin& pin) {
    const auto [it, fresh] = lookups_.try_emplace(pin);
    auto& result = it->second;  // stays in its place when the index adds others
    if (!fresh) {
      return result;
    }
    const auto node = pin.get_master_node();
    Lookup lookup;
    Pin index;
    int limit = 0;
    if (gu::type_op_of(node) == Ntype_op::SRA) {
      lookup.word = gu::get_driver_of_sink_name(node, "a");
      index = gu::get_driver_of_sink_name(node, "b");
      limit = lookup.word.is_invalid() || lookup.word.is_const() || !gu::is_unsign(lookup.word) ? 0 : gu::bits_of(lookup.word);
    } else if (const auto& memory = held(node); memory && static_cast<size_t>(pin.get_port_id()) < memory->index.size()) {
      lookup.word = memory->word;
      index = memory->index[pin.get_port_id()];
      lookup.stride = memory->bits;
      limit = memory->size;
    }
    if (limit > 0 && !index.is_invalid() && !index.is_const()) {
      lookup.places = places_of(index, limit, kMaxReads, false);
      lookup.entry = limit * lookup.stride;
      for (size_t i = 0; i < lookup.places.size(); ++i) {
        const int next = i + 1 < lookup.places.size() ? lookup.places[i + 1].low : limit;
        lookup.entry = std::min(lookup.entry, (next - lookup.places[i].low) * lookup.stride);
      }
    }
    return result = std::move(lookup);
  }

  // The numbers below `limit` that `amount` can have, ascending. Empty when there are too many.
  std::vector<Place> places_of(const Pin& amount, int limit, size_t max_points, bool write) {
    std::vector<Place> places;
    if (limit <= 0) {
      return places;
    }
    const auto position = affine_sum(amount);
    const auto points = position ? affine_points(amount, *position, limit, max_points) : std::nullopt;
    if (!points) {
      return places;
    }
    if (write) {
      for (const auto& term : position->terms) {
        indexes_.insert(whole(term.index));
      }
    }
    for (const auto& point : *points) {
      Id when = kAlways;
      for (size_t k = 0; k < position->terms.size(); ++k) {
        const auto& index = position->terms[k].index;
        when = join(Condition::Kind::all, when, equal(whole(index), *pattern(index, point.indexes[k])));
      }
      if (places.empty() || places.back().low != point.amount) {
        places.push_back({static_cast<int>(point.amount), when});
      } else {
        places.back().when = join(Condition::Kind::any, places.back().when, when);
      }
    }
    return places;
  }

  // The operand whose top bit all bits of `pin` from `low` up repeat.
  static Pin repeated(const Pin& pin, int low) {
    if (gu::is_graph_input_pin(pin) || pin.get_port_id() != 0 || gu::type_op_of(pin.get_master_node()) != Ntype_op::Sext) {
      return {};
    }
    const auto source = gu::get_driver_of_sink_name(pin.get_master_node(), "a"), keep = gu::get_driver_of_sink_name(pin.get_master_node(), "b");
    if (source.is_const() || !keep.is_const() || !gu::const_of(keep).is_just_i64()) {
      return {};
    }
    const auto kept = gu::const_of(keep).to_just_i64();
    return kept == gu::bits_of(source) && low >= kept - 1 ? source : Pin{};
  }

  Id repeat(Id bit, int width) {
    return width == 1 ? bit
                      : write(
                            {
                                {condition(bit), ones(width)}
    },
                            zeros(width));
  }

  // Bits [low, low+width) of a value.
  Id cut(Id id, int low, int width) {
    const auto& value = values_[id];
    if (low == 0 && width == value.width) {
      return id;
    }
    const auto key = std::tuple(id, low, width);
    if (const auto it = cuts_.find(key); it != cuts_.end()) {
      return it->second;
    }
    Id result = 0;
    if (value.kind == Value::Kind::constant) {
      result = constant(*value.number.get_mask_op(low, low + width), width);
    } else if (value.kind == Value::Kind::slice) {
      cuts_.emplace(key, add(slice_of(value.word, value.low + low, width)));  // for a loop of cells
      result = bits(value.word, value.low + low, width);
    } else {
      std::vector<Id> in;
      for (const auto part : value.in) {
        in.push_back(cut(part, low, width));
      }
      result = value.kind == Value::Kind::logic   ? logic(value.op, in[0], in[1])
               : value.kind == Value::Kind::table ? table(value.word, std::move(in))
                                                  : write(value.when, in);
    }
    return cuts_[key] = result;
  }

  // ---- bitwise cells -------------------------------------------------------------

  // `a op b` when it needs no gate: a constant, an operand, or a select of such.
  std::optional<Id> fold(Ntype_op op, Id a, Id b) {
    const int width = values_[a].width;
    if (is_constant(a) && is_constant(b)) {
      const auto &x = values_[a].number, &y = values_[b].number;
      return constant(*(op == Ntype_op::And ? x.and_op(y) : op == Ntype_op::Or ? x.or_op(y) : x.xor_op(y)), width);
    }
    if (a == b) {
      return op == Ntype_op::Xor ? zeros(width) : a;
    }
    for (const auto& [x, y] : {std::pair(a, b), std::pair(b, a)}) {
      if (is_zeros(y)) {
        return op == Ntype_op::And ? y : x;
      }
      if (is_ones(y) && op != Ntype_op::Xor) {
        return op == Ntype_op::And ? x : y;
      }
    }
    const auto key = std::tuple(op, a, b);
    if (const auto it = folds_.find(key); it != folds_.end()) {
      return it->second;
    }
    std::optional<Id> result;
    for (const auto& [x, y] : {std::pair(b, a), std::pair(a, b)}) {
      if (is_constant(x) || !selects_constants(x, op != Ntype_op::Xor && !is_constant(y)) || (op == Ntype_op::Xor && !selects_constants(y, false))) {
        continue;
      }
      std::vector<Id> in;
      for (const auto arm : values_[x].in) {
        const auto folded = fold(op, y, arm);
        if (!folded) {
          break;
        }
        in.push_back(*folded);
      }
      if (in.size() == values_[x].in.size()) {
        result = write(values_[x].when, in);
        break;
      }
    }
    folds_.emplace(key, result);
    return result;
  }

  Id logic(Ntype_op op, Id a, Id b) {
    if (const auto simple = fold(op, a, b)) {
      return *simple;
    }
    if (values_[a].kind == Value::Kind::select && values_[b].kind == Value::Kind::select && values_[a].when == values_[b].when) {
      std::vector<Id> in;
      for (size_t i = 0; i < values_[a].in.size(); ++i) {
        in.push_back(logic(op, values_[a].in[i], values_[b].in[i]));
      }
      return write(values_[a].when, in);
    }
    ++made_logic_;
    Value value;
    value.kind = Value::Kind::logic;
    value.width = values_[a].width;
    value.op = op;
    value.in = {std::min(a, b), std::max(a, b)};
    return add(std::move(value));
  }

  // ---- selects --------------------------------------------------------------------

  // `value` where `when` holds.
  struct Write {
    Id when = kAlways;
    Id value = 0;
  };

  // Writes of which at most one holds, over what is there without them.
  Id write(const std::vector<Write>& writes, Id below) {
    std::vector<Id> when, in;
    for (const auto& [condition, written] : writes) {
      const auto value = condition == kNever ? below : settled(written, condition, true);
      if (value == below) {
        continue;
      }
      // One condition for each value.
      const auto same = static_cast<size_t>(std::ranges::find(in, value) - in.begin());
      if (same == in.size()) {
        when.push_back(condition);
        in.push_back(value);
      } else {
        when[same] = join(Condition::Kind::any, when[same], condition);
      }
      if (when[same] == kAlways) {
        return value;
      }
    }
    for (const auto condition : when) {
      below = settled(below, condition, false);
    }
    if (when.size() == 1) {
      if (in[0] == below) {
        return below;
      }
      if (const auto& next = values_[below]; next.kind == Value::Kind::select && next.when.size() == 1 && next.in[0] == in[0]) {
        return write(
            {
                {join(Condition::Kind::any, when[0], next.when[0]), in[0]}
        },
            next.in[1]);
      }
    }
    in.push_back(below);
    return when.empty() ? below : add_select(std::move(when), std::move(in));
  }

  // The same with the values as add_select() takes them.
  Id write(const std::vector<Id>& when, const std::vector<Id>& in) {
    std::vector<Write> writes;
    for (size_t i = 0; i < when.size(); ++i) {
      writes.push_back({when[i], in[i]});
    }
    return write(writes, in.back());
  }

  Id add_select(std::vector<Id> when, std::vector<Id> in) {
    Value value;
    value.kind = Value::Kind::select;
    value.width = values_[in[0]].width;
    value.when = std::move(when);
    value.in = std::move(in);
    return add(std::move(value));
  }

  // The value with the number that `index` has. There is one for each number.
  Id table(const Pin& index, std::vector<Id> in) {
    if (std::ranges::all_of(in, [&](Id value) { return value == in[0]; })) {
      return in[0];
    }
    Value value;
    value.kind = Value::Kind::table;
    value.width = values_[in[0]].width;
    value.word = index;
    value.in = std::move(in);
    return add(std::move(value));
  }

  // `id`, then what it writes over, and so on.
  [[nodiscard]] std::vector<Id> chain(Id id) const {
    std::vector<Id> values{id};
    while (values_[id].kind == Value::Kind::select && values.size() <= kMaxChain) {
      values.push_back(id = values_[id].in.back());
    }
    return values;
  }

  // `id` where `given` has the value `truth`: without the writes that this decides, and the entry itself for a read that this names. A
  // shared value has other readers, so only its last write is built again.
  Id settled(Id id, Id given, bool truth, bool shared = false) {
    std::vector<std::pair<std::vector<Id>, std::vector<Id>>> kept;
    bool changed = false;
    Id at = id;
    for (size_t n = 0; n < (shared ? 1 : kMaxChain) && !values_[at].when.empty(); ++n) {
      const auto& value = values_[at];
      std::vector<Id> when, in;
      std::optional<Id> taken;
      for (size_t i = 0; i < value.when.size() && !taken; ++i) {
        const auto known = decide(value.when[i], given, truth);
        if (!known) {
          when.push_back(value.when[i]);
          in.push_back(value.in[i]);
        } else if (*known) {
          taken = value.in[i];
        }
      }
      if (taken || when.empty()) {
        at = taken.value_or(value.in.back());
        changed = true;
        continue;
      }
      if (value.kind == Value::Kind::slice) {
        break;
      }
      changed |= when.size() < value.when.size();
      at = value.in.back();
      kept.emplace_back(std::move(when), std::move(in));
    }
    if (!changed) {
      return id;
    }
    for (size_t i = kept.size(); i-- > 0;) {
      auto& [when, in] = kept[i];
      if (when.size() > 1 || in[0] != at) {
        in.push_back(at);
        at = add_select(std::move(when), std::move(in));
      }
    }
    return at;
  }

  struct Arm {
    Id when = kAlways;
    Id value = 0;
    bool shared = false;  // others read it as well, so that its cells stay
  };

  // The value of the arm that holds, else that of `rest`. Where they write over one value, the condition of the arm joins that of each
  // write and no multiplexer of whole values remains.
  Id select(std::vector<Arm> arms, Arm rest) {
    for (auto& arm : arms) {
      arm.value = settled(arm.value, arm.when, true, arm.shared);
      rest.value = settled(rest.value, arm.when, false, rest.shared);
    }
    // The writes of an arm over `base`, the last one first. An arm that has none, or whose cells stay and that has several, is one
    // write of the whole value.
    const auto writes_over = [&](const Arm& arm, Id base) {
      auto writes = chain(arm.value);
      const auto depth = static_cast<size_t>(std::ranges::find(writes, base) - writes.begin());
      const bool whole = depth == writes.size() || (arm.shared && depth > 1);
      writes.resize(whole ? 0 : depth);
      return std::pair{std::move(writes), whole};
    };
    // Over which value the fewest selects are added.
    const auto below = chain(rest.value);
    Id base = rest.value;
    for (size_t k = 0, least = arms.size() + 1; k < below.size(); ++k) {
      size_t added = rest.shared ? k : 0;
      for (const auto& arm : arms) {
        const auto [writes, whole] = writes_over(arm, below[k]);
        added += whole || (arm.shared && !writes.empty()) ? 1 : 0;
      }
      if (added < least) {
        least = added;
        base = below[k];
      }
    }
    std::vector<std::vector<Write>> layers;  // the first is the lowest. The writes of a layer exclude each other
    const auto place = [&](const Arm& arm) {
      const auto [writes, whole] = writes_over(arm, base);
      std::vector<std::vector<Write>> own;
      if (whole) {
        own.push_back({
            {arm.when, arm.value}
        });
      }
      for (size_t i = writes.size(); i-- > 0;) {
        const auto& write = values_[writes[i]];
        own.emplace_back();
        for (size_t k = 0; k < write.when.size(); ++k) {
          own.back().push_back({join(Condition::Kind::all, arm.when, write.when[k]), write.in[k]});
        }
      }
      size_t at = 0;
      for (const auto& layer : own) {
        // Next to a write of the same value, if there is one from here on.
        const auto same = std::find_if(layers.begin() + static_cast<std::ptrdiff_t>(at), layers.end(), [&](const std::vector<Write>& other) {
          return std::ranges::any_of(layer, [&](const Write& mine) { return std::ranges::contains(other, mine.value, &Write::value); });
        });
        at = same == layers.end() ? at : static_cast<size_t>(same - layers.begin());
        if (at == layers.size()) {
          layers.emplace_back();
        }
        layers[at].insert(layers[at].end(), layer.begin(), layer.end());
        ++at;
      }
    };
    std::ranges::for_each(arms, place);
    if (rest.value != base) {
      rest.when = kAlways;
      for (const auto& arm : arms) {
        rest.when = join(Condition::Kind::all, rest.when, inverse(arm.when));
      }
      rest.shared = false;
      place(rest);
    }
    Id result = base;
    for (const auto& layer : layers) {
      result = write(layer, result);
    }
    return result;
  }

  // ---- conditions -----------------------------------------------------------------

  Id add(Condition condition) {
    std::vector<uint64_t> key{static_cast<uint64_t>(condition.kind), condition.value, condition.number};
    key.insert(key.end(), condition.of.begin(), condition.of.end());
    const auto [it, fresh] = condition_ids_.try_emplace(std::move(key), static_cast<Id>(conditions_.size()));
    if (fresh) {
      condition.depth = condition.of.empty() ? values_[condition.value].depth + 1 : 0;
      condition.entry = condition.kind == Condition::Kind::equal && indexes_.contains(condition.value);
      for (const auto id : condition.of) {
        condition.depth = std::max(condition.depth, conditions_[id].depth + 1);
        condition.entry |= conditions_[id].entry;
      }
      condition.origin = origin_;
      conditions_.push_back(std::move(condition));
    }
    return it->second;
  }

  Id inverse(Id id) {
    if (id == kNever || id == kAlways) {
      return id == kNever ? kAlways : kNever;
    }
    if (conditions_[id].kind == Condition::Kind::inverse) {
      return conditions_[id].of[0];
    }
    Condition condition;
    condition.kind = Condition::Kind::inverse;
    condition.of = {id};
    return add(std::move(condition));
  }

  // Whether a select between constants has the value `number`. nullopt for any other value.
  std::optional<Id> picks(const Value& value, Id number) {
    if (value.kind != Value::Kind::select || !std::ranges::all_of(value.in, [&](Id in) { return is_constant(in) && !values_[in].number.has_unknowns(); })) {
      return std::nullopt;
    }
    const bool rest = value.in.back() == number;
    Id other = kNever;
    for (size_t i = 0; i < value.when.size(); ++i) {
      other = (value.in[i] == number) == rest ? other : join(Condition::Kind::any, other, value.when[i]);
    }
    return rest ? inverse(other) : other;
  }

  // Whether the value of one bit is 1.
  Id condition(Id bit, int nested = 0) {
    const auto& value = values_[bit];
    if (is_zeros(bit) || is_ones(bit)) {
      return is_zeros(bit) ? kNever : kAlways;
    }
    if (const auto picked = picks(value, ones(1))) {
      return *picked;
    }
    if (value.kind == Value::Kind::slice && value.low == 0 && gu::bits_of(value.word) == 1 && !gu::is_graph_input_pin(value.word)
        && value.word.get_port_id() == 0) {
      const auto pin = value.word;
      if (const auto test = muxctx::equality(pin); test && gu::bits_of(test->value) > 0) {
        const auto number = pattern(test->value, test->constant);
        return number ? equal(whole(test->value), *number, nested) : kNever;
      }
      const auto node = pin.get_master_node();
      const auto op = gu::type_op_of(node);
      std::vector<Pin> inputs;
      if ((op == Ntype_op::And || op == Ntype_op::Or) && nested < kMaxNested) {
        for (const auto& sink : node.inp_sorted_pins()) {
          inputs.push_back(sink.get_driver_pin());
        }
      }
      if (!inputs.empty() && inputs.size() <= kMaxTerms
          && std::ranges::all_of(inputs, [](const Pin& input) { return !input.is_const() && gu::bits_of(input) == 1; })) {
        const auto kind = op == Ntype_op::And ? Condition::Kind::all : Condition::Kind::any;
        Id all = op == Ntype_op::And ? kAlways : kNever;
        for (const auto& input : inputs) {
          all = join(kind, all, condition(bits(input, 0, 1), nested + 1));
        }
        return all;
      }
    }
    Condition condition;
    condition.kind = Condition::Kind::bit;
    condition.value = bit;
    return add(std::move(condition));
  }

  // The bits of `pin` when it has the value `number`. nullopt when it never has.
  std::optional<Id> pattern(const Pin& pin, int64_t number) {
    const int width = gu::bits_of(pin);
    const int magnitude = gu::is_unsign(pin) ? width : width - 1;
    if ((number < 0 && gu::is_unsign(pin)) || (magnitude < 63 && (number < 0 ? ~number : number) >> magnitude != 0)) {
      return std::nullopt;
    }
    return constant(*Dlop::create_integer(number)->get_mask_op(0, width), width);
  }

  Id equal(Id value, Id number, int nested = 0) {
    if (value == number) {
      return kAlways;
    }
    if (is_constant(value) && !values_[value].number.has_unknowns()) {
      return kNever;
    }
    if (values_[value].width == 1) {
      const auto bit = condition(value, nested);
      return is_zeros(number) ? inverse(bit) : bit;
    }
    if (const auto picked = picks(values_[value], number)) {
      return *picked;
    }
    Condition condition;
    condition.kind = Condition::Kind::equal;
    condition.value = value;
    condition.number = number;
    return add(std::move(condition));
  }

  // Whether the selector of a two-way Mux takes the second arm. nullopt when it is a constant without a value.
  std::optional<Id> selector(const Pin& pin) {
    if (pin.is_const()) {
      const auto& number = gu::const_of(pin);
      return number.has_unknowns() ? std::nullopt : std::optional(number.is_known_zero() ? kNever : kAlways);
    }
    const int width = gu::bits_of(pin);
    return width > 0 ? std::optional(inverse(equal(whole(pin), zeros(width)))) : std::nullopt;
  }

  // The value of `id` when `given` has the value `truth`, if that decides it.
  std::optional<bool> decide(Id id, Id given, bool truth) const {
    int steps = kMaxSteps;
    return decide(id, given, truth, steps);
  }
  std::optional<bool> decide(Id id, Id given, bool truth, int& steps) const {
    if (id == kNever || id == kAlways) {
      return id == kAlways;
    }
    if (id == given) {
      return truth;
    }
    if (--steps < 0) {
      return std::nullopt;
    }
    const auto &asked = conditions_[id], &known = conditions_[given];
    if (asked.kind == Condition::Kind::inverse) {
      const auto value = decide(asked.of[0], given, truth, steps);
      return value ? std::optional(!*value) : std::nullopt;
    }
    if (known.kind == Condition::Kind::inverse) {
      return decide(id, known.of[0], !truth, steps);
    }
    if (known.kind == (truth ? Condition::Kind::all : Condition::Kind::any)) {
      for (const auto part : known.of) {
        if (const auto value = decide(id, part, truth, steps)) {
          return value;
        }
      }
    }
    if (asked.kind == Condition::Kind::all || asked.kind == Condition::Kind::any) {
      const bool one = asked.kind == Condition::Kind::any;  // what a single part can settle
      bool settled = true;
      for (const auto part : asked.of) {
        const auto value = decide(part, given, truth, steps);
        if (value == one) {
          return one;
        }
        settled &= value.has_value();
      }
      return settled ? std::optional(!one) : std::nullopt;
    }
    if (truth && asked.kind == Condition::Kind::equal && known.kind == Condition::Kind::equal && asked.value == known.value) {
      return asked.number == known.number;
    }
    return std::nullopt;
  }

  // `id` where `given` has the value `truth`: without the parts that this decides.
  Id reduced(Id id, Id given, bool truth) {
    if (id == kNever || id == kAlways || given == kNever || given == kAlways) {
      return id;
    }
    const auto key = std::tuple(id, given, truth);
    if (const auto it = reductions_.find(key); it != reductions_.end()) {
      return it->second;
    }
    const auto& asked = conditions_[id];
    Id result = id;
    if (asked.kind == Condition::Kind::inverse) {
      result = inverse(reduced(asked.of[0], given, truth));
    } else if (const auto known = decide(id, given, truth)) {
      result = *known ? kAlways : kNever;
    } else if (asked.kind == Condition::Kind::bit || asked.kind == Condition::Kind::equal) {
      if (const auto value = settled(asked.value, given, truth); value != asked.value) {
        result = asked.kind == Condition::Kind::bit ? condition(value) : equal(value, asked.number);
      }
    } else {
      std::vector<Id> open;
      for (const auto part : asked.of) {
        open.push_back(reduced(part, given, truth));
      }
      if (open != asked.of) {
        result = asked.kind == Condition::Kind::all ? kAlways : kNever;
        for (const auto part : open) {
          result = join(asked.kind, result, part);
        }
      }
    }
    reductions_.emplace(key, result);
    return result;
  }

  [[nodiscard]] std::vector<Id> parts_of(Id id, Condition::Kind kind) const { return conditions_[id].kind == kind ? conditions_[id].of : std::vector<Id>{id}; }

  // All or any of the conditions `of`, none of which decides another.
  Id gather(Condition::Kind kind, std::vector<Id> of) {
    if (of.empty()) {
      return kind == Condition::Kind::all ? kAlways : kNever;
    }
    std::ranges::sort(of);
    of.erase(std::unique(of.begin(), of.end()), of.end());
    if (of.size() == 1) {
      return of[0];
    }
    Condition condition;
    condition.kind = kind;
    condition.of = std::move(of);
    return add(std::move(condition));
  }

  // a & b (Kind::all) or a | b (Kind::any)
  Id join(Condition::Kind kind, Id a, Id b) {
    const bool both = kind == Condition::Kind::all;
    // Each of them only matters where the other leaves the result open.
    a = reduced(a, b, both);
    b = reduced(b, a, both);
    const Id neutral = both ? kAlways : kNever, settles = both ? kNever : kAlways;
    if (a == settles || b == settles) {
      return settles;
    }
    if (a == neutral || b == neutral) {
      return a == neutral ? b : a;
    }
    // (x & y) | (x & z) = x & (y | z), and the same with & and | exchanged.
    const auto dual = both ? Condition::Kind::any : Condition::Kind::all;
    auto left = parts_of(a, dual), right = parts_of(b, dual);
    std::vector<Id> common;
    std::ranges::set_intersection(left, right, std::back_inserter(common));
    if (!common.empty()) {
      const auto in_common = [&](Id id) { return std::ranges::binary_search(common, id); };
      std::erase_if(left, in_common);
      std::erase_if(right, in_common);
      const auto shared = gather(dual, std::move(common));
      return left.empty() || right.empty() ? shared : join(dual, shared, join(kind, gather(dual, std::move(left)), gather(dual, std::move(right))));
    }
    auto of = parts_of(a, kind);
    const auto more = parts_of(b, kind);
    of.insert(of.end(), more.begin(), more.end());
    return gather(kind, of.size() > kMaxTerms ? std::vector{a, b} : std::move(of));
  }

  // ---- words ----------------------------------------------------------------------

  void append(Word& parts, Id value) {
    const int at = parts.empty() ? 0 : parts.back().low + values_[parts.back().value].width;
    if (!parts.empty()) {
      const auto &last = values_[parts.back().value], &next = values_[value];
      if (is_zeros(parts.back().value) && is_zeros(value)) {
        parts.back().value = zeros(last.width + next.width);
        return;
      }
      if (last.kind == next.kind && last.kind == Value::Kind::slice && last.word == next.word && last.low + last.width == next.low) {
        parts.back().value = bits(last.word, last.low, last.width + next.width);
        return;
      }
    }
    parts.push_back({at, value});
  }

  // Appends bits [low, low+width) of `pin`.
  void read(Word& parts, const Pin& pin, int low, int width) {
    const int size = pin.is_const() ? low + width : gu::bits_of(pin);
    const int inside = std::clamp(size - low, 0, width);
    if (inside > 0) {
      if (const auto word = words_.find(pin); word != words_.end()) {
        for (const auto& part : word->second) {
          const int first = std::max(low, part.low), last = std::min(low + inside, part.low + values_[part.value].width);
          if (first < last) {
            append(parts, cut(part.value, first - part.low, last - first));
          }
        }
      } else {
        append(parts, bits(pin, low, inside));
      }
    }
    if (inside < width) {
      append(parts, bits(pin, low + inside, width - inside));
    }
  }

  Word read(const Pin& pin, int width) {
    Word parts;
    read(parts, pin, 0, width);
    return parts;
  }

  // The same with a part for each place that wiring takes the bits from.
  Word read_fields(const Pin& pin, int width) {
    Word parts;
    for (int low = 0; low < width;) {
      const int run = run_of(pin, low, width - low);
      append(parts, bits(pin, low, run));
      low += run;
    }
    return parts;
  }

  // `combine` of the values that the words have in each window that all of them leave whole.
  template <class Combine>
  Word zip(const std::vector<Word>& words, int width, const Combine& combine) {
    Word result;
    std::vector<size_t> at(words.size());
    std::vector<Id> values(words.size());
    for (int low = 0; low < width;) {
      int high = width;
      for (size_t k = 0; k < words.size(); ++k) {
        while (words[k][at[k]].low + values_[words[k][at[k]].value].width <= low) {
          ++at[k];
        }
        high = std::min(high, words[k][at[k]].low + values_[words[k][at[k]].value].width);
      }
      for (size_t k = 0; k < words.size(); ++k) {
        values[k] = cut(words[k][at[k]].value, low - words[k][at[k]].low, high - low);
      }
      append(result, combine(values));
      low = high;
    }
    return result;
  }

  // Whether all that reads `pin` only serves `node`, such as the writes over it that `node` selects.
  bool read_for(const Pin& pin, const Node& node, int& steps) const {
    return std::ranges::all_of(pin.out_edges(), [&](const auto& edge) {
      const auto reader = edge.sink.get_master_node();
      return reader == node || (--steps > 0 && members_.contains(reader) && read_for(reader.create_driver_pin(0), node, steps));
    });
  }

  // data << position, with one window for each entry that the index can name.
  std::optional<Word> write_of(const Node& node) {
    const auto data = gu::get_driver_of_sink_name(node, "a"), amount = gu::get_driver_of_sink_name(node, "b");
    const int width = gu::bits_of(node.create_driver_pin(0)), limit = used(node.create_driver_pin(0));
    if (data.is_invalid() || amount.is_invalid() || amount.is_const() || width <= 0) {
      return std::nullopt;
    }
    if (data.is_const() ? gu::const_of(data).is_negative() || gu::const_of(data).has_unknowns() : !gu::is_unsign(data)) {
      return std::nullopt;
    }
    const int size = data.is_const() ? gu::const_of(data).get_payload_bits() : gu::bits_of(data);
    const auto places = size > 0 ? places_of(amount, limit, kMaxEntries, true) : std::vector<Place>{};
    if (places.empty()) {
      return std::nullopt;
    }
    Word word;
    for (size_t i = 0; i < places.size(); ++i) {
      const auto [low, when] = places[i];
      const int next = i + 1 < places.size() ? places[i + 1].low : limit, inside = std::min(size, limit - low);
      if (i + 1 < places.size() && low + size > next) {
        return std::nullopt;  // the windows overlap
      }
      if (const int from = word.empty() ? 0 : word.back().low + values_[word.back().value].width; from < low) {
        append(word, zeros(low - from));
      }
      // Field by field when some of them write back what they have read from this entry.
      auto parts = read_fields(data, inside);
      if (std::ranges::none_of(parts, [&](const Part& part) { return settled(part.value, when, true) != part.value; })) {
        parts = read(data, inside);
      }
      for (const auto& part : parts) {
        append(word, write(
                         {
                             {when, part.value}
        },
                         zeros(values_[part.value].width)));
      }
    }
    if (const int from = word.back().low + values_[word.back().value].width; from < width) {
      append(word, zeros(width - from));
    }
    return word;
  }

  // The windows of what `node` computes, when the node only moves them or some of them get simpler.
  std::optional<Word> rebuilt(const Node& node) {
    const auto op = gu::type_op_of(node);
    switch (op) {
      case Ntype_op::Get_mask:
      case Ntype_op::Set_mask:
      case Ntype_op::Concat:
      case Ntype_op::SHL:
      case Ntype_op::SRA:
      case Ntype_op::Sext:
      case Ntype_op::Not:
      case Ntype_op::And:
      case Ntype_op::Or:
      case Ntype_op::Xor:
      case Ntype_op::Mux:
      case Ntype_op::Hotmux  : break;
      default                : return std::nullopt;
    }
    const int width = gu::bits_of(node.create_driver_pin(0));
    std::vector<Pin> inputs;
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto pin = sink.get_driver_pin();
      if (pin.is_invalid() || (!pin.is_const() && gu::bits_of(pin) <= 0)) {
        return std::nullopt;
      }
      inputs.push_back(pin);
    }
    Word word;
    if (width <= 0 || std::ranges::none_of(inputs, [&](const Pin& pin) { return words_.contains(pin); })) {
      return std::nullopt;
    }
    const auto operand = [&](std::string_view name) { return gu::get_driver_of_sink_name(node, name); };
    const auto fill = [&] {
      if (const int done = word.empty() ? 0 : word.back().low + values_[word.back().value].width; done < width) {
        append(word, zeros(width - done));
      }
    };
    bool simpler = false;
    switch (op) {
      case Ntype_op::Get_mask: {
        const auto range = gu::bit_range(node);
        if (!range) {
          return std::nullopt;
        }
        read(word, operand("a"), range->first, std::min(width, range->second - range->first));
        fill();
        break;
      }
      case Ntype_op::Set_mask: {
        const auto range = gu::bit_range(node);
        if (!range) {
          return std::nullopt;
        }
        const int low = std::min(width, range->first), high = std::min(width, range->second);
        if (low > 0) {
          read(word, operand("a"), 0, low);
        }
        if (high > low) {
          read(word, operand("value"), 0, high - low);
        }
        if (width > high) {
          read(word, operand("a"), high, width - high);
        }
        break;
      }
      case Ntype_op::Concat: {
        const auto lanes = gu::concat_lanes(node);
        if (lanes.empty() || !gu::concat_lane_violation(lanes).empty()) {
          return std::nullopt;
        }
        for (size_t i = lanes.size(); i-- > 0;) {
          if (const int size = std::min(lanes[i].width, width - lanes[i].offset); size > 0) {
            read(word, lanes[i].value, 0, size);
          }
        }
        fill();
        break;
      }
      case Ntype_op::SHL:
      case Ntype_op::SRA:
      case Ntype_op::Sext: {
        const auto count = operand("b");
        if (!count.is_const() || gu::const_of(count).has_unknowns() || !gu::const_of(count).is_just_i64()) {
          return std::nullopt;
        }
        const auto k = gu::const_of(count).to_just_i64();
        const auto a = operand("a");
        if (k < 0 || k > std::max(width, a.is_const() ? 0 : gu::bits_of(a))) {
          return std::nullopt;
        }
        const int by = static_cast<int>(k);
        if (op == Ntype_op::SRA) {
          read(word, a, by, width);
        } else if (op == Ntype_op::SHL) {
          if (by > 0) {
            append(word, zeros(std::min(by, width)));
          }
          if (by < width) {
            read(word, a, 0, width - by);
          }
        } else {
          if (by < 1) {
            return std::nullopt;
          }
          read(word, a, 0, std::min(by, width));
          if (by < width) {
            Word sign;
            read(sign, a, by - 1, 1);
            append(word, repeat(sign[0].value, width - by));
          }
        }
        break;
      }
      case Ntype_op::Not:
      case Ntype_op::And:
      case Ntype_op::Or:
      case Ntype_op::Xor: {
        std::vector<Word> operands;
        for (const auto& pin : inputs) {
          operands.push_back(read(pin, width));
        }
        word = zip(operands, width, [&](const std::vector<Id>& values) {
          const auto before = made_logic_;
          Id result = values[0];
          if (op == Ntype_op::Not) {
            result = logic(Ntype_op::Xor, result, ones(values_[result].width));
          }
          for (size_t i = 1; i < values.size(); ++i) {
            result = logic(op, result, values[i]);
          }
          simpler |= made_logic_ - before < std::max(size_t{1}, values.size() - 1);
          return result;
        });
        if (!simpler) {
          return std::nullopt;
        }
        break;
      }
      case Ntype_op::Mux:
      case Ntype_op::Hotmux: {
        std::vector<Arm> arms;
        std::vector<Word> values;
        const auto arm = [&](Id when, const Pin& pin) {
          int steps = kMaxSteps;
          arms.push_back({when, 0, !pin.is_const() && !read_for(pin, node, steps)});
          values.push_back(read(pin, width));
        };
        const bool indexed = op == Ntype_op::Mux && inputs.size() > 3;
        if (op == Ntype_op::Hotmux) {
          const auto from = gu::hotmux_inputs(node);
          if (!muxctx::exclusive(node)) {
            return std::nullopt;
          }
          for (const auto& [control, data] : from.arms) {
            const auto when = selector(control);
            if (!when) {
              return std::nullopt;
            }
            arm(*when, data);
          }
          arm(kAlways, from.fallback.is_invalid() ? number(0) : from.fallback);
        } else if (indexed) {
          // Cells disagree on a number without an arm.
          if (inputs[0].is_const() || !gu::is_unsign(inputs[0]) || gu::bits_of(inputs[0]) > kMaxIndexBits
              || inputs.size() - 1 != size_t{1} << gu::bits_of(inputs[0])) {
            return std::nullopt;
          }
          for (size_t i = 1; i < inputs.size(); ++i) {
            arm(equal(whole(inputs[0]), *pattern(inputs[0], static_cast<int64_t>(i) - 1)), inputs[i]);
          }
        } else {
          const auto when = inputs.size() == 3 ? selector(inputs[0]) : std::nullopt;
          if (!when) {
            return std::nullopt;
          }
          arm(*when, inputs[2]);
          arm(inverse(*when), inputs[1]);
        }
        word = zip(values, width, [&](const std::vector<Id>& window) {
          auto mine = arms;
          for (size_t i = 0; i < mine.size(); ++i) {
            mine[i].value = window[i];
          }
          const auto rest = mine.back();
          mine.pop_back();
          const auto result = select(mine, rest);
          const auto& made = values_[result];
          const bool plain = made.kind == Value::Kind::select && made.in == window && std::ranges::equal(made.when, mine, {}, {}, &Arm::when);
          simpler |= !plain;
          return plain && indexed ? table(inputs[0], window) : result;
        });
        if (!simpler) {
          return std::nullopt;
        }
        break;
      }
      default: return std::nullopt;
    }
    if (std::ranges::any_of(word, [&](const Part& part) { return values_[part.value].depth > kMaxDepth; })) {
      return std::nullopt;
    }
    return word;
  }

  // ---- cells -----------------------------------------------------------------------

  Pin cell(Ntype_op op, const std::vector<Pin>& inputs, int width, const Node& origin) {
    const auto node = gu::create_typed_node(graph_, op, width);
    for (hhds::Port_id port = 0; const auto& pin : inputs) {
      pin.connect_sink(gu::setup_sink_pid(node, op == Ntype_op::Mux ? port++ : 0));
    }
    gu::carry_srcid(origin, node);
    return node.create_driver_pin(0);
  }

  Pin number(int64_t value) { return gu::create_const(graph_, *Dlop::create_integer(value)); }

  // One unsigned bit.
  Pin bit_of(Id id) {
    if (id == kNever || id == kAlways) {
      return number(id == kAlways ? 1 : 0);
    }
    if (const auto it = condition_pins_.find(id); it != condition_pins_.end()) {
      return it->second;
    }
    const auto& condition = conditions_[id];
    Pin pin;
    switch (condition.kind) {
      case Condition::Kind::bit    : pin = pin_of(condition.value); break;
      case Condition::Kind::equal  : pin = cell(Ntype_op::EQ, {pin_of(condition.value), pin_of(condition.number)}, 1, condition.origin); break;
      case Condition::Kind::inverse: pin = cell(Ntype_op::EQ, {bit_of(condition.of[0]), number(0)}, 1, condition.origin); break;
      default                      : {
        // The entries share what does not depend on the index.
        std::vector<Id> shared, own;
        for (const auto part : condition.of) {
          (conditions_[part].entry ? own : shared).push_back(part);
        }
        if (shared.size() > 1 && !own.empty()) {
          own.push_back(gather(condition.kind, std::move(shared)));
          shared.clear();
        }
        std::vector<Pin> inputs;
        for (const auto* parts : {&shared, &own}) {
          for (const auto part : *parts) {
            inputs.push_back(bit_of(part));
          }
        }
        pin = cell(condition.kind == Condition::Kind::all ? Ntype_op::And : Ntype_op::Or, inputs, 1, condition.origin);
      }
    }
    condition_pins_.emplace(id, pin);
    return pin;
  }

  Pin pin_of(Id id) {
    if (const auto it = value_pins_.find(id); it != value_pins_.end()) {
      return it->second;
    }
    const auto& value = values_[id];
    Pin pin;
    if (value.kind == Value::Kind::constant) {
      pin = gu::create_const(graph_, value.number);
    } else if (value.kind == Value::Kind::slice) {
      pin = current(value.word);
      if (value.low != 0 || value.width != gu::bits_of(pin) || !gu::is_unsign(pin)) {
        const auto node = gu::create_get_mask(graph_, pin, value.low, value.low + value.width);
        gu::carry_srcid(value.origin, node);
        pin = node.create_driver_pin(0);
        gu::set_ubits(pin, value.width);
      }
    } else if (value.kind == Value::Kind::logic) {
      pin = cell(value.op, {pin_of(value.in[0]), pin_of(value.in[1])}, value.width, value.origin);
    } else if (value.kind == Value::Kind::table) {
      std::vector<Pin> inputs{current(value.word)};
      for (const auto in : value.in) {
        inputs.push_back(pin_of(in));
      }
      pin = cell(Ntype_op::Mux, inputs, value.width, value.origin);
    } else if (value.when.size() == 1) {
      auto when = value.when[0];
      auto data = value.in[0], other = value.in[1];
      if (conditions_[when].kind == Condition::Kind::inverse) {
        when = conditions_[when].of[0];
        std::swap(data, other);
      }
      if (value.width == 1 && is_constant(other) && is_constant(data) && (is_zeros(other) || is_zeros(data))) {
        pin = bit_of(is_zeros(other) ? when : inverse(when));
      } else {
        pin = cell(Ntype_op::Mux, {bit_of(when), pin_of(other), pin_of(data)}, value.width, value.origin);
      }
    } else {
      std::vector<Pin> inputs;
      for (size_t i = 0; i < value.when.size(); ++i) {
        inputs.push_back(bit_of(value.when[i]));
        inputs.push_back(pin_of(value.in[i]));
      }
      if (!is_zeros(value.in.back())) {
        inputs.push_back(pin_of(value.in.back()));
      }
      const auto node = gu::create_typed_node(graph_, Ntype_op::Hotmux, value.width);
      for (hhds::Port_id port = 0; const auto& input : inputs) {
        input.connect_sink(node.create_sink_pin(port++));
      }
      gu::set_proven(node, gu::kFormalOnehot);
      gu::carry_srcid(value.origin, node);
      pin = node.create_driver_pin(0);
    }
    value_pins_.emplace(id, pin);
    return pin;
  }

  // The pin that takes the place of `old`.
  Pin current(const Pin& old) {
    const auto word = words_.find(old);
    if (word == words_.end()) {
      return old;
    }
    // In a loop of cells a window can read the word that is being built. That reads the old cells.
    if (const auto [it, fresh] = word_pins_.try_emplace(old, old); !fresh) {
      return it->second;
    }
    const auto pin = built(word->second, old);
    word_pins_[old] = pin;
    return pin;
  }

  // The unsigned `pin` with the sign of `old`, which has the same width.
  Pin signed_as(const Pin& old, const Pin& pin) {
    if (gu::is_unsign(old)) {
      return pin;
    }
    const auto node = gu::create_typed_node(graph_, Ntype_op::Sext);
    pin.connect_sink(gu::setup_sink_by_name(node, "a"));
    number(gu::bits_of(old)).connect_sink(gu::setup_sink_by_name(node, "b"));
    gu::carry_srcid(old.get_master_node(), node);
    const auto extended = node.create_driver_pin(0);
    gu::set_sbits(extended, gu::bits_of(old));
    return extended;
  }

  Pin built(const Word& word, const Pin& old) {
    const int width = gu::bits_of(old);
    Pin pin;
    if (word.size() == 1) {
      pin = pin_of(word[0].value);
    } else {
      const auto node = gu::create_typed_node(graph_, Ntype_op::Concat, width);
      hhds::Port_id port = 0;
      for (size_t i = word.size(); i-- > 0;) {
        pin_of(word[i].value).connect_sink(node.create_sink_pin(port++));
        number(values_[word[i].value].width).connect_sink(node.create_sink_pin(port++));
      }
      gu::carry_srcid(old.get_master_node(), node);
      pin = node.create_driver_pin(0);
    }
    return signed_as(old, pin);
  }

  // Whether all that reads `node` goes with the members.
  bool only_for_members(const Node& node, int& steps) const {
    if (--steps < 0 || !node.has_out_edges() || !is_removable(node)) {
      return false;
    }
    for (const auto& pin : node.out_sorted_pins()) {
      for (const auto& edge : pin.out_edges()) {
        if (const auto reader = edge.sink.get_master_node(); !members_.contains(reader) && !only_for_members(reader, steps)) {
          return false;
        }
      }
    }
    return true;
  }

  Array_writes_stats replace() {
    struct Read {
      Pin from, sink, to;
    };
    std::vector<Read> reads;  // of members by other cells
    for (const auto& node : order_) {
      const auto old = node.create_driver_pin(0);
      for (const auto& edge : old.out_edges()) {
        if (!members_.contains(edge.sink.get_master_node())) {
          reads.push_back({old, edge.sink, {}});
        }
      }
    }
    Array_writes_stats stats;
    absl::flat_hash_set<Pin> rebuilt;
    // A window can read a cell that only served members, which then needs its word as well.
    for (bool more = true; more;) {
      more = false;
      for (auto& read : reads) {
        int steps = kMaxSteps;
        if (!read.to.is_invalid() || only_for_members(read.sink.get_master_node(), steps)) {
          continue;
        }
        origin_ = read.from.get_master_node();
        read.to = current(read.from);
        more = true;
        if (rebuilt.insert(read.from).second) {
          ++stats.words;
          for (const auto& part : words_.at(read.from)) {
            stats.windows += values_[part.value].kind == Value::Kind::select || values_[part.value].kind == Value::Kind::logic ? 1 : 0;
          }
        }
      }
    }
    for (auto& [from, sink, to] : reads) {
      if (to.is_invalid()) {
        continue;
      }
      if (gu::closes_loop_self_edge(to, sink)) {
        const auto node = gu::create_get_mask(graph_, to, 0, gu::bits_of(to));
        gu::carry_srcid(from.get_master_node(), node);
        gu::set_ubits(node.create_driver_pin(0), gu::bits_of(to));
        to = node.create_driver_pin(0);
      }
      gu::drop_drivers(sink);
      to.connect_sink(sink);
    }
    return stats;
  }

public:
  explicit Array_words(hhds::Graph& graph) : graph_(graph) { conditions_.resize(2); }

  Array_writes_stats run() {
    if (std::ranges::none_of(graph_.body().nodes(), is_runtime_shift)) {
      return {};
    }
    std::vector<Node> nodes, writes;
    for (const auto& node : graph_.body().nodes(hhds::Node_order::forward)) {
      nodes.push_back(node);
    }
    find_used(nodes);
    for (const auto& node : nodes) {
      origin_ = node;
      const bool write = is_runtime_shift(node);
      auto word = write ? write_of(node) : rebuilt(node);
      if (!word || parts_ + word->size() > kMaxParts) {
        continue;
      }
      parts_ += word->size();
      words_.emplace(node.create_driver_pin(0), std::move(*word));
      members_.insert(node);
      order_.push_back(node);
      if (write) {
        writes.push_back(node);
      }
    }
    auto stats = replace();
    remove_unread(order_);
    stats.writes = static_cast<size_t>(std::ranges::count_if(writes, [](const Node& node) { return node.is_invalid(); }));
    return stats;
  }
};

}  // namespace

bool fold_window_sizes(hhds::Graph& graph) {
  if (std::ranges::none_of(graph.body().nodes(), is_runtime_shift)) {
    return false;
  }
  std::vector<std::pair<Pin, int64_t>> sizes;
  for (const auto& node : graph.body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Sum) {
      if (const auto sum = affine_sum(node.create_driver_pin(0)); sum && sum->terms.empty()) {
        sizes.emplace_back(node.create_driver_pin(0), sum->bias);
      }
    }
  }
  std::vector<Node> cells;
  for (const auto& [pin, size] : sizes) {
    replace_pin(pin, gu::create_const(graph, *Dlop::create_integer(size)));
    cells.push_back(pin.get_master_node());
  }
  remove_unread(std::move(cells));
  return !sizes.empty();
}

Array_writes_stats split_array_writes(hhds::Graph& graph) { return Array_words(graph).run(); }

}  // namespace livehd::synth
