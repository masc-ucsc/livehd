// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "match_library.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <tuple>

#include "pass/liberty/clock_function.hpp"
#include "pass/liberty/liberty_text.hpp"

namespace livehd::tmap {
namespace {

constexpr uint64_t kAnd2 = kVar[0] & kVar[1];
constexpr uint64_t kXor2 = kVar[0] ^ kVar[1];

// Worst value over the tables of one arc group at a slew and a load.
float worst(const std::vector<liberty::timing::Table>& tables, float slew_ps, float load_ff) {
  liberty::timing::Query query;
  query.input_slew_ps = slew_ps;
  query.output_load_ff = load_ff;
  double value = 0;
  for (const auto& table : tables) {
    value = std::max(value, table.lookup(query));
  }
  return static_cast<float>(value);
}

struct Entry {
  uint64_t truth;
  Match match;
  uint8_t leaves;
};

// Extract disjoint products from the minimal true rows (or disjoint sums from
// the minimal zero sets). Verify all rows so a more general function that
// happens to share those rows can never map to the same shape.
std::optional<Entry> grouped_cell(const liberty::Comb_cell& cell, std::vector<uint64_t>& words) {
  const auto tree = liberty::function_tree(cell.function, cell.inputs);
  if (!tree) {
    return std::nullopt;
  }
  const auto pins = static_cast<unsigned>(cell.inputs.size());
  const auto mask = (1U << pins) - 1;
  words.resize((mask + 1) / 64);
  std::vector<uint64_t> values(tree->nodes.size());
  for (unsigned w = 0; w < words.size(); ++w) {
    for (unsigned i = 0; i < values.size(); ++i) {
      const auto& n = tree->nodes[i];
      using Op = liberty::Function_node::Op;
      switch (n.op) {
        case Op::zero: values[i] = 0; break;
        case Op::one : values[i] = ~uint64_t{0}; break;
        case Op::pin : values[i] = n.a < kMaxLeaves ? kVar[n.a] : 0 - uint64_t{(w >> (n.a - kMaxLeaves)) & 1U}; break;
        case Op::inv : values[i] = ~values[n.a]; break;
        case Op::and2: values[i] = values[n.a] & values[n.b]; break;
        case Op::or2 : values[i] = values[n.a] | values[n.b]; break;
        case Op::xor2: values[i] = values[n.a] ^ values[n.b]; break;
      }
    }
    words[w] = values[tree->root];
  }
  if (auto shape = grouped_shape(words, pins)) {
    return Entry{shape->truth, shape->match, static_cast<uint8_t>(pins)};
  }
  return std::nullopt;
}
}  // namespace

std::optional<Grouped_shape> grouped_shape(std::span<const uint64_t> words, unsigned pins) {
  if (pins <= kMaxLeaves || pins > kMaxGatePins || words.size() != (1u << (pins - kMaxLeaves))) {
    return {};
  }
  const auto mask = (1u << pins) - 1;
  const auto bit = [&](unsigned x) { return (words[x / 64] >> (x % 64)) & 1U; };
  if (bit(0) == bit(mask)) {
    return std::nullopt;
  }
  for (const bool products : {true, false}) {
    const auto base = products ? 0U : mask;
    const auto active = [&](unsigned x) { return bit(x ^ base) != bit(base); };
    unsigned used = 0;
    std::vector<unsigned> groups;
    for (unsigned x = 1; x <= mask; ++x) {
      if (!active(x) || std::ranges::any_of(groups, [&](unsigned g) { return (g & x) == g; })) {
        continue;
      }
      if (x & used) {
        break;
      }
      groups.push_back(x);
      used |= x;
    }
    if (used != mask || groups.size() < 2) {
      continue;
    }
    bool exact = true;
    for (unsigned x = 0; x <= mask; ++x) {
      if (active(x) != std::ranges::any_of(groups, [&](unsigned g) { return (g & x) == g; })) {
        exact = false;
        break;
      }
    }
    if (!exact) {
      continue;
    }
    std::stable_sort(groups.begin(), groups.end(), [](auto a, auto b) { return std::popcount(a) < std::popcount(b); });
    Grouped_shape entry{};
    unsigned leaf = 0;
    for (auto group : groups) {
      entry.truth = (entry.truth << 4) | static_cast<unsigned>(std::popcount(group));
      while (group) {
        entry.match.leaf_pin[leaf++] = static_cast<uint8_t>(std::countr_zero(group));
        group &= group - 1;
      }
    }
    entry.match.neg = static_cast<uint16_t>(base ^ mask);
    if (!bit(base)) {
      entry.truth = ~entry.truth;
    }
    return entry;
  }
  return std::nullopt;
}

float Gate::loaded_delay(unsigned pin, float slew_ps, float load_ff) const {
  return arcs[pin].delay.empty() ? delay[pin] : worst(arcs[pin].delay, slew_ps, load_ff);
}

std::optional<Match_library> Match_library::build(std::span<const liberty::Comb_cell> cells, const liberty::timing::Library* timing, std::string& why) {
  Match_library lib;
  std::vector<Entry> grouped;
  // --- the usable cells: an exact truth table that depends on every pin ---
  for (const auto& cell : cells) {
    const auto pins = cell.inputs.size();
    if (pins == 0 || pins > kMaxGatePins || cell.physical_barrier) {
      continue;
    }
    synth::Cell_type type;
    if (pins > kMaxLeaves) {
      auto entry = grouped_cell(cell, type.wide_truth);
      if (!entry) {
        continue;
      }
      entry->match.gate = static_cast<uint32_t>(lib.gates_.size());
      grouped.push_back(*entry);
    } else {
      const auto truth = liberty::cell_truth(cell);
      bool full = truth.has_value();
      for (unsigned i = 0; i < pins; ++i) {
        full = full && depends_on(*truth, i);
      }
      if (!full) {
        continue;
      }
      type.truth = *truth;
    }
    Gate gate;
    gate.name = cell.name;
    gate.footprint = cell.footprint;
    gate.area = cell.area;
    gate.max_fanout = cell.max_fanout;
    gate.max_capacitance_ff = cell.max_capacitance_ff;
    gate.truth = type.truth;
    gate.pins = static_cast<uint8_t>(pins);
    for (unsigned i = 0; i < pins; ++i) {
      gate.cap[i] = i < cell.input_capacitance_ff.size() ? static_cast<float>(cell.input_capacitance_ff[i]) : 0.0F;
    }
    if (timing != nullptr) {
      if (const auto model = timing->cells.find(cell.name); model != timing->cells.end()) {
        if (const auto out = model->second.pins.find(cell.output); out != model->second.pins.end()) {
          for (const auto& arc : out->second.arcs) {
            const auto pin = std::find(cell.inputs.begin(), cell.inputs.end(), arc.related_pin);
            if (pin == cell.inputs.end()) {
              continue;
            }
            // A partial arc on a wide compound cell must not displace a fully characterized decomposition.
            if (pins > kMaxLeaves && (!arc.unsupported.empty() || !arc.delay[0] || !arc.delay[1] || !arc.slew[0] || !arc.slew[1])) {
              continue;
            }
            auto& tables = gate.arcs[static_cast<size_t>(pin - cell.inputs.begin())];
            for (uint8_t edge = 0; edge < 2; ++edge) {
              const Gate::Arc::Kind kind{edge, arc.sense != liberty::timing::Sense::negative, arc.sense != liberty::timing::Sense::positive};
              if (arc.delay[edge]) {
                tables.delay.push_back(*arc.delay[edge]);
                tables.delay_kind.push_back(kind);
              }
              if (arc.slew[edge]) {
                tables.slew.push_back(*arc.slew[edge]);
                tables.slew_kind.push_back(kind);
              }
            }
          }
        }
      }
    }
    type.name = cell.name;
    type.inputs = cell.inputs;
    type.output = cell.output;
    type.area = cell.area;
    type.clock_buffer = cell.clock_buffer && type.truth == kVar[0] && pins == 1;
    lib.cells_.add(std::move(type));
    lib.gates_.push_back(std::move(gate));
  }
  // Start with the minimum area of each function to establish the FO4 reference.
  std::map<std::pair<unsigned, uint64_t>, uint32_t> classes;
  std::optional<uint32_t> timing_inverter;
  for (uint32_t id = 0; id < lib.gates_.size(); ++id) {
    const auto& gate = lib.gates_[id];
    if (gate.pins > kMaxLeaves) {
      continue;
    }
    const auto key = std::pair<unsigned, uint64_t>{gate.pins, gate.truth};
    const auto [it, fresh] = classes.emplace(key, id);
    if (gate.pins == 1 && gate.truth == ~kVar[0] && !gate.arcs[0].delay.empty() && !gate.arcs[0].slew.empty()
        && (!timing_inverter || gate.area < lib.gates_[*timing_inverter].area)) {
      timing_inverter = id;
    }
    if (!fresh && std::tie(lib.cells_.type(id).clock_buffer, gate.area) < std::tie(lib.cells_.type(it->second).clock_buffer, lib.gates_[it->second].area)) {
      it->second = id;
    }
  }
  const auto inverter = classes.find({1U, ~kVar[0]});
  if (inverter == classes.end()) {
    why = "the library has no usable inverter";
    return std::nullopt;
  }
  std::vector<float> pin_delay_sum(lib.gates_.size(), 0.0F);
  // --- the reference point, an inverter driving four of itself, and the lighter one of the load-independent delays ---
  {
    const auto& inv = lib.gates_[timing_inverter.value_or(inverter->second)];
    lib.timed_ = timing_inverter.has_value();
    if (lib.timed_) {
      lib.load_ff_ = 4.0F * (inv.cap[0] > 0 ? inv.cap[0] : 1.0F);
      const auto settled = [&](float load) {
        float slew = 10.0F;
        for (int round = 0; round < 3; ++round) {
          slew = worst(inv.arcs[0].slew, slew, load);
        }
        return slew;
      };
      lib.slew_ps_ = settled(lib.load_ff_);
      lib.unloaded_slew_ps_ = settled(0);
      lib.unit_ps_ = worst(inv.arcs[0].delay, lib.slew_ps_, lib.load_ff_);
      lib.price_load_ff_ = lib.load_ff_ / 2;
      lib.price_slew_ps_ = settled(lib.price_load_ff_);
    }
    for (uint32_t id = 0; id < lib.gates_.size(); ++id) {
      auto& gate = lib.gates_[id];
      for (unsigned pin = 0; pin < gate.pins; ++pin) {
        const bool tables = lib.timed_ && !gate.arcs[pin].delay.empty();
        // A cell with no table for a pin in a timed library is timed like the inverter, so it is neither free nor banned.
        gate.delay[pin] = !lib.timed_ ? 1.0F : worst(tables ? gate.arcs[pin].delay : inv.arcs[0].delay, lib.price_slew_ps_, lib.price_load_ff_);
        pin_delay_sum[id] += lib.timed_ && !tables ? std::numeric_limits<float>::infinity() : gate.delay[pin];
      }
    }
  }
  // Width and threshold-voltage variants can have identical area. Use their
  // characterized delays at the same slew/load before discarding a variant.
  // A missing arc cannot win a timing comparison with a characterized cell.
  for (uint32_t id = 0; id < lib.gates_.size(); ++id) {
    const auto& gate = lib.gates_[id];
    if (gate.pins > kMaxLeaves) {
      continue;
    }
    auto& rep = classes.at({gate.pins, gate.truth});
    if (lib.cells_.type(id).clock_buffer == lib.cells_.type(rep).clock_buffer && gate.area == lib.gates_[rep].area && pin_delay_sum[id] < pin_delay_sum[rep]) {
      rep = id;
    }
  }
  lib.inverter_ = inverter->second;
  lib.cells_.set_inverter(lib.inverter_);
  if (const auto buffer = classes.find({1U, kVar[0]}); buffer != classes.end()) {
    lib.buffer_ = buffer->second;
  }
  // --- the drive strengths of every function ---
  {
    // A strength change must preserve a clock buffer's role even when its pins and truth match an ordinary buffer.
    std::map<std::tuple<unsigned, uint64_t, bool>, uint32_t> lists;
    std::map<std::vector<uint64_t>, uint32_t> wide_lists;
    lib.size_list_.resize(lib.gates_.size());
    for (uint32_t id = 0; id < lib.gates_.size(); ++id) {
      const auto& gate = lib.gates_[id];
      bool timed = true;
      for (unsigned pin = 0; pin < gate.pins; ++pin) {
        timed = timed && !gate.arcs[pin].delay.empty();
      }
      if (lib.timed_ && !timed) {  // nothing to compare it by: a list of its own
        lib.size_list_[id] = static_cast<uint32_t>(lib.size_lists_.size());
        lib.size_lists_.push_back({id});
        continue;
      }
      const auto next = static_cast<uint32_t>(lib.size_lists_.size());
      const auto list_id = [&](auto& index, const auto& key) {
        const auto [it, fresh] = index.emplace(key, next);
        return std::pair{it->second, fresh};
      };
      const auto [list, fresh] = gate.pins > kMaxLeaves ? list_id(wide_lists, lib.cells_.type(id).wide_truth)
                                                        : list_id(lists, std::tuple{gate.pins, gate.truth, lib.cells_.type(id).clock_buffer});
      if (fresh) {
        lib.size_lists_.emplace_back();
      }
      lib.size_list_[id] = list;
      lib.size_lists_[list].push_back(id);
    }
    for (auto& list : lib.size_lists_) {
      std::stable_sort(list.begin(), list.end(), [&](uint32_t a, uint32_t b) { return lib.gates_[a].area < lib.gates_[b].area; });
    }
  }
  // --- every input permutation and negation of every representative ---
  struct Slot {
    uint64_t truth;
    uint8_t leaves;
    uint16_t neg;
    bool operator==(const Slot&) const = default;
  };
  struct Slot_hash {
    size_t operator()(const Slot& s) const {
      return static_cast<size_t>((s.truth * 0x9E3779B97F4A7C15ULL) ^ (s.truth >> 31) ^ (uint64_t{s.leaves} << 8) ^ s.neg);
    }
  };
  absl::flat_hash_map<Slot, Match, Slot_hash> best;
  const auto cheaper = [&](const Match& a, const Match& b) {
    const auto& ga = lib.gates_[a.gate];
    const auto& gb = lib.gates_[b.gate];
    if (ga.area != gb.area) {
      return ga.area < gb.area;
    }
    const auto da = pin_delay_sum[a.gate];
    const auto db = pin_delay_sum[b.gate];
    return da != db ? da < db : a.gate < b.gate;
  };
  for (const auto& [key, id] : classes) {
    const unsigned k = key.first;
    if (k < 2) {
      continue;  // inverters and buffers are the mapper's own moves
    }
    uint64_t truth = key.second;
    Match match;
    match.gate = id;
    for (unsigned i = 0; i < k; ++i) {
      match.leaf_pin[i] = static_cast<uint8_t>(i);
    }
    const auto record = [&] {
      const Slot slot{truth, static_cast<uint8_t>(k), match.neg};
      const auto [it, fresh] = best.emplace(slot, match);
      if (!fresh && cheaper(match, it->second)) {
        it->second = match;
      }
    };
    const auto negations = [&] {
      record();
      for (unsigned step = 1; step < (1U << k); ++step) {
        const auto bit = static_cast<unsigned>(std::countr_zero(step));  // Gray code: one leaf flips per step
        truth = flip_var(truth, bit);
        match.neg = static_cast<uint8_t>(match.neg ^ (1U << bit));
        record();
      }
    };
    negations();
    // Heap's algorithm: each permutation differs from the last by one exchange of two leaves.
    std::array<unsigned, kMaxLeaves> count{};
    for (unsigned i = 1; i < k;) {
      if (count[i] < i) {
        const unsigned a = i % 2 == 0 ? 0 : count[i];
        truth = swap_vars(truth, a, i);
        std::swap(match.leaf_pin[a], match.leaf_pin[i]);
        const unsigned na = (match.neg >> a) & 1U, ni = (match.neg >> i) & 1U;
        match.neg = static_cast<uint8_t>((match.neg & ~((1U << a) | (1U << i))) | (ni << a) | (na << i));
        negations();
        ++count[i];
        i = 1;
      } else {
        count[i] = 0;
        ++i;
      }
    }
  }
  // --- one leaf on two pins, in opposite phases, for the functions no cell computes on distinct leaves ---
  // The library enumeration above is closed under permutation and negation, so one lookup of the tied function
  // decides for all of its variants. Both phases of the leaf are enumerated: which pin of the pair is the extra one
  // makes no difference.
  struct Tied_slot {
    uint64_t truth;
    uint8_t leaves, tie;
    uint16_t neg;
    bool operator==(const Tied_slot&) const = default;
  };
  struct Tied_hash {
    size_t operator()(const Tied_slot& s) const {
      return static_cast<size_t>((s.truth * 0x9E3779B97F4A7C15ULL) ^ (s.truth >> 31) ^ (uint64_t{s.leaves} << 20) ^ (uint64_t{s.tie} << 16) ^ s.neg);
    }
  };
  absl::flat_hash_map<Tied_slot, Match, Tied_hash> best_tied;
  {
    absl::flat_hash_map<Key, bool, Key_hash> direct;
    for (const auto& [slot, match] : best) {
      direct.try_emplace(Key{slot.truth, slot.leaves}, true);
    }
    for (const auto& [key, id] : classes) {
      const unsigned pins = key.first;
      if (pins < 3 || pins > kMaxLeaves || !std::isfinite(pin_delay_sum[id])) {
        continue;
      }
      const unsigned k = pins - 1;
      for (unsigned own = 0; own < pins; ++own) {
        for (unsigned extra = own + 1; extra < pins; ++extra) {
          Match match;
          match.gate = id;
          unsigned leaf = 0;
          for (unsigned pin = 0; pin < pins; ++pin) {
            if (pin == own) {
              match.tie = static_cast<uint8_t>(leaf);
            }
            if (pin != extra) {
              match.leaf_pin[leaf++] = static_cast<uint8_t>(pin);
            }
          }
          match.leaf_pin[k] = static_cast<uint8_t>(extra);
          match.neg = static_cast<uint16_t>(1U << k);
          uint64_t truth = 0;
          for (unsigned x = 0; x < (1U << k); ++x) {
            unsigned pattern = (((x >> match.tie) & 1U) ^ 1U) << extra;
            for (unsigned i = 0; i < k; ++i) {
              pattern |= ((x >> i) & 1U) << match.leaf_pin[i];
            }
            truth |= ((key.second >> pattern) & 1U) << x;
          }
          truth = replicate(truth, k);
          bool full = !direct.contains(Key{truth, static_cast<uint8_t>(k)});
          for (unsigned i = 0; i < k && full; ++i) {
            full = depends_on(truth, i);
          }
          if (!full) {
            continue;
          }
          const auto record = [&] {
            const Tied_slot slot{truth, static_cast<uint8_t>(k), match.tie, static_cast<uint16_t>(match.neg & ((1U << k) - 1))};
            const auto [it, fresh] = best_tied.emplace(slot, match);
            if (!fresh && cheaper(match, it->second)) {
              it->second = match;
            }
          };
          const auto negations = [&] {
            record();
            for (unsigned step = 1; step < (1U << k); ++step) {
              const auto bit = static_cast<unsigned>(std::countr_zero(step));
              truth = flip_var(truth, bit);
              match.neg = static_cast<uint16_t>(match.neg ^ (1U << bit) ^ (bit == match.tie ? 1U << k : 0U));
              record();
            }
          };
          negations();
          std::array<unsigned, kMaxLeaves> count{};
          for (unsigned i = 1; i < k;) {
            if (count[i] < i) {
              const unsigned a = i % 2 == 0 ? 0 : count[i];
              truth = swap_vars(truth, a, i);
              std::swap(match.leaf_pin[a], match.leaf_pin[i]);
              const unsigned na = (match.neg >> a) & 1U, ni = (match.neg >> i) & 1U;
              match.neg = static_cast<uint16_t>((match.neg & ~((1U << a) | (1U << i))) | (ni << a) | (na << i));
              match.tie = static_cast<uint8_t>(match.tie == a ? i : match.tie == i ? a : match.tie);
              negations();
              ++count[i];
              i = 1;
            } else {
              count[i] = 0;
              ++i;
            }
          }
        }
      }
    }
  }
  std::vector<Entry> entries;
  for (const auto& entry : grouped) {
    // A wide function with incomplete timing arcs cannot displace a characterized cover.
    if (std::isfinite(pin_delay_sum[entry.match.gate])) {
      entries.push_back(entry);
      lib.grouped_ = true;
      const auto shape = std::min(entry.truth, ~entry.truth);
      if (!std::ranges::contains(lib.shapes_, shape)) {
        lib.shapes_.push_back(shape);
      }
    }
  }
  std::ranges::sort(lib.shapes_);
  entries.reserve(best.size());
  for (const auto& [slot, match] : best) {
    entries.push_back({slot.truth, match, slot.leaves});
  }
  std::sort(entries.begin(), entries.end(), [&](const Entry& a, const Entry& b) {
    if (a.leaves != b.leaves) {
      return a.leaves < b.leaves;
    }
    if (a.truth != b.truth) {
      return a.truth < b.truth;
    }
    if (a.match.gate != b.match.gate) {
      return cheaper(a.match, b.match);
    }
    return a.match.neg < b.match.neg;
  });
  std::vector<Entry> tied;
  tied.reserve(best_tied.size());
  for (const auto& [slot, match] : best_tied) {
    tied.push_back({slot.truth, match, slot.leaves});
  }
  std::sort(tied.begin(), tied.end(), [&](const Entry& a, const Entry& b) {
    if (a.leaves != b.leaves) {
      return a.leaves < b.leaves;
    }
    if (a.truth != b.truth) {
      return a.truth < b.truth;
    }
    if (a.match.gate != b.match.gate) {
      return cheaper(a.match, b.match);
    }
    return std::tie(a.match.neg, a.match.tie) < std::tie(b.match.neg, b.match.tie);
  });
  lib.matches_.reserve(entries.size() + tied.size());
  const auto index = [&](const std::vector<Entry>& list, auto& into) {
    for (const auto& entry : list) {
      auto& range = into[Key{entry.truth, entry.leaves}];
      if (range.count == 0) {
        range.begin = static_cast<uint32_t>(lib.matches_.size());
      }
      ++range.count;
      lib.matches_.push_back(entry.match);
    }
  };
  index(entries, lib.index_);
  index(tied, lib.tied_index_);
  lib.tied_count_ = tied.size();
  if (lib.matches(kAnd2, 2).empty() && lib.matches(~kAnd2, 2).empty()) {
    why = "the library has no cell for a two-input AND in either phase";
    return std::nullopt;
  }
  lib.maps_xor_ = !lib.matches(kXor2, 2).empty() || !lib.matches(~kXor2, 2).empty();
  // The constants: zero-input types the region writer turns into graph constants.
  for (const bool one : {false, true}) {
    synth::Cell_type type;
    type.name = one ? "_const1_" : "_const0_";
    type.output = "Y";
    type.truth = one ? ~uint64_t{0} : 0;
    lib.cells_.add(std::move(type));
  }
  return lib;
}

std::span<const Match> Match_library::matches(uint64_t truth, unsigned leaves) const {
  const auto it = index_.find(Key{truth, static_cast<uint8_t>(leaves)});
  if (it == index_.end()) {
    return {};
  }
  return {matches_.data() + it->second.begin, it->second.count};
}

std::span<const Match> Match_library::tied(uint64_t truth, unsigned leaves) const {
  const auto it = tied_index_.find(Key{truth, static_cast<uint8_t>(leaves)});
  if (it == tied_index_.end()) {
    return {};
  }
  return {matches_.data() + it->second.begin, it->second.count};
}

std::shared_ptr<const Match_library> shared_match_library(const std::string& liberty, std::string& why, bool need_pairs,
                                                          const std::set<std::string>& lef_clock_buffers) {
  namespace fs = std::filesystem;
  struct Cached_library {
    fs::file_time_type modified;
    uintmax_t size;
    bool has_pairs;
    std::shared_ptr<const Match_library> library;
  };
  static std::mutex mutex;
  static std::map<std::pair<fs::path, std::set<std::string>>, Cached_library> libraries;
  const std::lock_guard lock(mutex);
  std::error_code ec;
  const auto path = fs::canonical(liberty, ec);
  if (ec) {
    why = ec.message();
    return nullptr;
  }
  const auto size = fs::file_size(path, ec);
  if (ec) {
    why = ec.message();
    return nullptr;
  }
  const auto modified = fs::last_write_time(path, ec);
  if (ec) {
    why = ec.message();
    return nullptr;
  }
  const auto key = std::pair{path, lef_clock_buffers};
  if (const auto it = libraries.find(key);
      it != libraries.end() && it->second.modified == modified && it->second.size == size && (!need_pairs || it->second.has_pairs)) {
    return it->second.library;
  }
  const auto text = liberty::share_liberty_file(liberty);
  if (!text) {
    why = "cannot read the Liberty file";
    return nullptr;
  }
  // Parse timing while the other synthesis readers build the shared cell
  // index. Starting with the combinational inventory would wait on them.
  std::shared_ptr<const liberty::timing::Library> timing;
  try {
    timing = liberty::timing::parse_shared(*text);
  } catch (const std::exception&) {
    timing.reset();  // a library the timing parser rejects still maps, with unit delays
  }
  auto cells = liberty::scan_comb_cells_text(*text, kMaxGatePins);
  for (auto& cell : cells) {
    cell.clock_buffer |= lef_clock_buffers.contains(cell.name);
  }
  auto library = Match_library::build(cells, timing.get(), why);
  if (!library) {
    return nullptr;
  }
  if (need_pairs) {
    library->pairs_ = paired_cells(*text, timing.get(), true);
    library->timing_ = std::move(timing);
  }
  auto shared = std::make_shared<const Match_library>(std::move(*library));
  libraries.insert_or_assign(key, Cached_library{modified, size, need_pairs, shared});
  return shared;
}

}  // namespace livehd::tmap
