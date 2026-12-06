// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "match_library.hpp"

#include <algorithm>
#include <bit>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>

#include "pass/liberty/liberty_text.hpp"

namespace livehd::tmap {
namespace {

constexpr uint64_t kAnd2 = kVar[0] & kVar[1];
constexpr uint64_t kXor2 = kVar[0] ^ kVar[1];

// Worst value over the tables of one arc group at a slew and a load.
float worst(const std::vector<liberty::timing::Table>& tables, float slew_ps, float load_ff) {
  liberty::timing::Query query;
  query.input_slew_ps  = slew_ps;
  query.output_load_ff = load_ff;
  double value         = 0;
  for (const auto& table : tables) {
    value = std::max(value, table.lookup(query));
  }
  return static_cast<float>(value);
}

struct Entry {
  uint64_t truth;
  Match    match;
  uint8_t  leaves;
};

}  // namespace

float Gate::loaded_delay(unsigned pin, float slew_ps, float load_ff) const {
  return arcs[pin].delay.empty() ? delay[pin] : worst(arcs[pin].delay, slew_ps, load_ff);
}

std::optional<Match_library> Match_library::build(std::span<const liberty::Comb_cell> cells, const liberty::timing::Library* timing,
                                                  std::string& why) {
  Match_library lib;
  // --- the usable cells: an exact truth table that depends on every pin ---
  for (const auto& cell : cells) {
    const auto truth = liberty::cell_truth(cell);
    const auto pins  = cell.inputs.size();
    if (!truth || pins == 0 || pins > kMaxLeaves || cell.physical_barrier) {
      continue;
    }
    bool full = true;
    for (unsigned i = 0; i < pins; ++i) {
      full = full && depends_on(*truth, i);
    }
    if (!full) {
      continue;
    }
    Gate gate;
    gate.name  = cell.name;
    gate.area  = cell.area;
    gate.truth = *truth;
    gate.pins  = static_cast<uint8_t>(pins);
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
            auto& tables = gate.arcs[static_cast<size_t>(pin - cell.inputs.begin())];
            for (unsigned edge = 0; edge < 2; ++edge) {
              if (arc.delay[edge]) {
                tables.delay.push_back(*arc.delay[edge]);
              }
              if (arc.slew[edge]) {
                tables.slew.push_back(*arc.slew[edge]);
              }
            }
          }
        }
      }
    }
    synth::Cell_type type;
    type.name   = cell.name;
    type.inputs = cell.inputs;
    type.output = cell.output;
    type.area   = cell.area;
    type.truth  = *truth;
    lib.cells_.add(std::move(type));
    lib.gates_.push_back(std::move(gate));
  }
  // Start with the minimum area of each function to establish the FO4 reference.
  std::map<std::pair<unsigned, uint64_t>, uint32_t> classes;
  std::optional<uint32_t>                           timing_inverter;
  for (uint32_t id = 0; id < lib.gates_.size(); ++id) {
    const auto& gate       = lib.gates_[id];
    const auto  key        = std::pair<unsigned, uint64_t>{gate.pins, gate.truth};
    const auto [it, fresh] = classes.emplace(key, id);
    if (gate.pins == 1 && gate.truth == ~kVar[0] && !gate.arcs[0].delay.empty() && !gate.arcs[0].slew.empty()
        && (!timing_inverter || gate.area < lib.gates_[*timing_inverter].area)) {
      timing_inverter = id;
    }
    if (!fresh && gate.area < lib.gates_[it->second].area) {
      it->second = id;
    }
  }
  const auto inverter = classes.find({1U, ~kVar[0]});
  if (inverter == classes.end()) {
    why = "the library has no usable inverter";
    return std::nullopt;
  }
  std::vector<float> pin_delay_sum(lib.gates_.size(), 0.0F);
  // --- the reference point of the load-independent delays: an inverter driving four of itself ---
  {
    const auto& inv = lib.gates_[timing_inverter.value_or(inverter->second)];
    lib.timed_      = timing_inverter.has_value();
    if (lib.timed_) {
      lib.load_ff_ = 4.0F * (inv.cap[0] > 0 ? inv.cap[0] : 1.0F);
      float slew   = 10.0F;
      for (int round = 0; round < 3; ++round) {
        slew = worst(inv.arcs[0].slew, slew, lib.load_ff_);
      }
      lib.slew_ps_ = slew;
    }
    for (uint32_t id = 0; id < lib.gates_.size(); ++id) {
      auto& gate = lib.gates_[id];
      for (unsigned pin = 0; pin < gate.pins; ++pin) {
        const bool tables  = lib.timed_ && !gate.arcs[pin].delay.empty();
        // A cell with no table for a pin in a timed library is timed like the inverter, so it is neither free nor banned.
        gate.delay[pin]    = !lib.timed_ ? 1.0F
                             : tables    ? worst(gate.arcs[pin].delay, lib.slew_ps_, lib.load_ff_)
                                         : worst(inv.arcs[0].delay, lib.slew_ps_, lib.load_ff_);
        pin_delay_sum[id] += lib.timed_ && !tables ? std::numeric_limits<float>::infinity() : gate.delay[pin];
      }
    }
  }
  // Width and threshold-voltage variants can have identical area. Use their
  // characterized delays at the same slew/load before discarding a variant.
  // A missing arc cannot win a timing comparison with a characterized cell.
  for (uint32_t id = 0; id < lib.gates_.size(); ++id) {
    const auto& gate = lib.gates_[id];
    auto&       rep  = classes.at({gate.pins, gate.truth});
    if (gate.area == lib.gates_[rep].area && pin_delay_sum[id] < pin_delay_sum[rep]) {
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
    std::map<std::pair<unsigned, uint64_t>, uint32_t> lists;
    lib.size_list_.resize(lib.gates_.size());
    for (uint32_t id = 0; id < lib.gates_.size(); ++id) {
      const auto& gate  = lib.gates_[id];
      bool        timed = true;
      for (unsigned pin = 0; pin < gate.pins; ++pin) {
        timed = timed && !gate.arcs[pin].delay.empty();
      }
      if (lib.timed_ && !timed) {  // nothing to compare it by: a list of its own
        lib.size_list_[id] = static_cast<uint32_t>(lib.size_lists_.size());
        lib.size_lists_.push_back({id});
        continue;
      }
      const auto [it, fresh]
          = lists.emplace(std::pair<unsigned, uint64_t>{gate.pins, gate.truth}, static_cast<uint32_t>(lib.size_lists_.size()));
      if (fresh) {
        lib.size_lists_.emplace_back();
      }
      lib.size_list_[id] = it->second;
      lib.size_lists_[it->second].push_back(id);
    }
    for (auto& list : lib.size_lists_) {
      std::stable_sort(list.begin(), list.end(), [&](uint32_t a, uint32_t b) { return lib.gates_[a].area < lib.gates_[b].area; });
    }
  }
  // --- every input permutation and negation of every representative ---
  struct Slot {
    uint64_t truth;
    uint8_t  leaves, neg;
    bool     operator==(const Slot&) const = default;
  };
  struct Slot_hash {
    size_t operator()(const Slot& s) const {
      return static_cast<size_t>((s.truth * 0x9E3779B97F4A7C15ULL) ^ (s.truth >> 31) ^ (uint64_t{s.leaves} << 8) ^ s.neg);
    }
  };
  absl::flat_hash_map<Slot, Match, Slot_hash> best;
  const auto                                  cheaper = [&](const Match& a, const Match& b) {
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
    Match    match;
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
        truth          = flip_var(truth, bit);
        match.neg      = static_cast<uint8_t>(match.neg ^ (1U << bit));
        record();
      }
    };
    negations();
    // Heap's algorithm: each permutation differs from the last by one exchange of two leaves.
    std::array<unsigned, kMaxLeaves> count{};
    for (unsigned i = 1; i < k;) {
      if (count[i] < i) {
        const unsigned a = i % 2 == 0 ? 0 : count[i];
        truth            = swap_vars(truth, a, i);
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
  std::vector<Entry> entries;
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
  lib.matches_.reserve(entries.size());
  for (const auto& entry : entries) {
    auto& range = lib.index_[Key{entry.truth, entry.leaves}];
    if (range.count == 0) {
      range.begin = static_cast<uint32_t>(lib.matches_.size());
    }
    ++range.count;
    lib.matches_.push_back(entry.match);
  }
  if (lib.matches(kAnd2, 2).empty() && lib.matches(~kAnd2, 2).empty()) {
    why = "the library has no cell for a two-input AND in either phase";
    return std::nullopt;
  }
  lib.maps_xor_ = !lib.matches(kXor2, 2).empty() || !lib.matches(~kXor2, 2).empty();
  // The constants: zero-input types the region writer turns into graph constants.
  for (const bool one : {false, true}) {
    synth::Cell_type type;
    type.name   = one ? "_const1_" : "_const0_";
    type.output = "Y";
    type.truth  = one ? ~uint64_t{0} : 0;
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

std::shared_ptr<const Match_library> shared_match_library(const std::string& liberty, std::string& why) {
  namespace fs = std::filesystem;
  struct Cached_library {
    fs::file_time_type                   modified;
    uintmax_t                            size;
    std::shared_ptr<const Match_library> library;
  };
  static std::mutex                         mutex;
  static std::map<fs::path, Cached_library> libraries;
  const std::lock_guard                     lock(mutex);
  std::error_code                           ec;
  const auto                                path = fs::canonical(liberty, ec);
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
  if (const auto it = libraries.find(path); it != libraries.end() && it->second.modified == modified && it->second.size == size) {
    return it->second.library;
  }
  const auto text = liberty::read_liberty_file(liberty);
  if (!text) {
    why = "cannot read the Liberty file";
    return nullptr;
  }
  const auto                              cells = liberty::scan_comb_cells_text(*text);
  std::optional<liberty::timing::Library> timing;
  try {
    timing = liberty::timing::parse(*text);
  } catch (const std::exception&) {
    timing.reset();  // a library the timing parser rejects still maps, with unit delays
  }
  auto library = Match_library::build(cells, timing ? &*timing : nullptr, why);
  if (!library) {
    return nullptr;
  }
  auto shared = std::make_shared<const Match_library>(std::move(*library));
  libraries.insert_or_assign(path, Cached_library{modified, size, shared});
  return shared;
}

}  // namespace livehd::tmap
