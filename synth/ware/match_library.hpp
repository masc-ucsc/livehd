// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The cell side of the native technology mapper: the usable single-output combinational
// cells of a Liberty library, and for every function of at most six inputs that one of them realizes under an
// input permutation and input negations (NP), the cells that do. Output negation is not enumerated: the mapper
// maps both phases of a node and asks for the complemented function itself.
//
// Cells with one function and pin count form a class. The mapper selects among classes and uses the smallest cell
// of each; choosing a drive strength is the sizing engine's job (sizer.hpp).
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "cell_netlist.hpp"
#include "liberty_dff.hpp"
#include "paired_cells.hpp"
#include "pass/liberty/timing_model.hpp"
#include "truth.hpp"

namespace livehd::tmap {

// Ordinary NP cuts stay at six. A grouped cut stores the sizes of disjoint OR groups under an AND,
// smallest first, one nibble per group. De Morgan gives the dual using the same cut.
inline constexpr unsigned kMaxGatePins = 9;

struct Gate {
  std::string name;
  double area = 0;
  uint64_t truth = 0;  // over its pins, in pin order
  uint8_t pins = 0;
  std::optional<double> max_fanout;  // Liberty output limit, including default_max_fanout
  std::optional<double> max_capacitance_ff;
  // Pin-to-output delay at the library reference point (ps), or 1 per pin when the library has no tables.
  std::array<float, kMaxGatePins> delay{};
  std::array<float, kMaxGatePins> cap{};  // input capacitance, fF
  // Worst-edge delay and output slew of each pin's arc; absent in an untimed library.
  [[nodiscard]] float loaded_delay(unsigned pin, float slew_ps, float load_ff) const;
  struct Arc {
    std::vector<liberty::timing::Table> delay, slew;  // every table of the arcs from this pin (rise, fall, each `when`)
    // What each of them times: an edge of the output (0 rise, 1 fall), and behind which edges of the pin.
    struct Kind {
      uint8_t edge = 0;
      bool same = true, opposite = true;
    };
    std::vector<Kind> delay_kind, slew_kind;
  };
  std::array<Arc, kMaxGatePins> arcs;
  std::string footprint;  // Liberty cell_footprint for sizing an explicit instance
};

// A cell realizing a cut function: cut leaf i is read by pin leaf_pin[i], complemented when bit i of neg is set.
// A tied match (Match_library::tied) is a cell with one pin more than the cut has leaves: with k leaves, pin
// leaf_pin[k] reads leaf `tie` once more, in the phase bit k of neg gives, always the opposite of that leaf's own pin.
struct Match {
  static constexpr uint8_t kNoTie = 0xFF;
  uint32_t gate = 0;
  std::array<uint8_t, kMaxGatePins> leaf_pin{};
  uint8_t tie = kNoTie;
  uint16_t neg = 0;
  [[nodiscard]] bool tied() const { return tie != kNoTie; }
};

// Disjoint product/sum groups in canonical order for 7..9 input cuts.
struct Grouped_shape {
  uint64_t truth;
  Match match;
};
std::optional<Grouped_shape> grouped_shape(std::span<const uint64_t> words, unsigned pins);

class Match_library {
public:
  // `timing` may be null (or carry no table for these cells): every pin then has unit delay. nullopt with `why`
  // when the cells cannot map an AND/XOR graph at all (no inverter, or no cell for a two-input AND in either phase).
  static std::optional<Match_library> build(std::span<const liberty::Comb_cell> cells, const liberty::timing::Library* timing, std::string& why);

  [[nodiscard]] const liberty::timing::Library* timing() const { return timing_.get(); }
  [[nodiscard]] std::span<const Paired_cell> pairs() const { return pairs_; }
  [[nodiscard]] size_t size() const { return gates_.size(); }
  [[nodiscard]] const Gate& gate(uint32_t id) const { return gates_[id]; }
  // The matches of a function of exactly `leaves` variables (it depends on all of them), cheapest first.
  [[nodiscard]] std::span<const Match> matches(uint64_t truth, unsigned leaves) const;
  // Cells that realize a function no cell of the library computes on distinct leaves, by reading one leaf on two
  // pins, in both phases: a 2:1 mux on an AO22 that reads the select and its complement. Listed only for such
  // functions, cheapest first. The complement is one more reader of the leaf's other phase, shared like any other.
  [[nodiscard]] std::span<const Match> tied(uint64_t truth, unsigned leaves) const;
  // The two indexes are disjoint. Only callers that account for the extra physical pin may use both.
  [[nodiscard]] std::span<const Match> matches_or_tied(uint64_t truth, unsigned leaves) const {
    const auto direct = matches(truth, leaves);
    return direct.empty() && tied_count_ && leaves < kMaxLeaves ? tied(truth, leaves) : direct;
  }
  // The cells that compute what `gate` computes on the same pins (its drive strengths), smallest area first; `gate`
  // is one of them. In a timed library only cells with a delay table on every pin are listed with others.
  [[nodiscard]] std::span<const uint32_t> sizes(uint32_t gate) const { return size_lists_[size_list_[gate]]; }
  [[nodiscard]] uint32_t inverter() const { return inverter_; }
  [[nodiscard]] std::optional<uint32_t> buffer() const { return buffer_; }
  // Until design timing selects a strength, budget the largest area in its eligible family.
  [[nodiscard]] double buffer_area_bound() const { return buffer_ ? gate(sizes(*buffer_).back()).area : 0; }
  [[nodiscard]] bool has_grouped() const { return grouped_; }
  // The group sizes of its cells of seven to nine inputs, as Cut::truth holds them, each once.
  [[nodiscard]] std::span<const uint64_t> grouped_shapes() const { return shapes_; }
  // False: the library realizes no two-input XOR in either phase; the mapper lowers XOR nodes to ANDs.
  [[nodiscard]] bool maps_xor() const { return maps_xor_; }
  // Delays are picoseconds from the library tables (false: unit delays).
  [[nodiscard]] bool timed() const { return timed_; }
  [[nodiscard]] float reference_load_ff() const { return load_ff_; }
  [[nodiscard]] float reference_slew_ps() const { return slew_ps_; }
  // The edge behind inverters that drive nothing: what is left of a slew when the loads are charged on their own.
  [[nodiscard]] float unloaded_slew_ps() const { return unloaded_slew_ps_; }
  // The inverter at the reference point: the time unit of a library.
  [[nodiscard]] float reference_delay_ps() const { return unit_ps_; }
  // Where Gate::delay prices a cell before its readers are known: a net has about two of them. At the reference load a
  // cell of several stages looks faster than the single stages it replaces, because the last stage hides the load.
  [[nodiscard]] float price_load_ff() const { return price_load_ff_; }
  [[nodiscard]] float price_slew_ps() const { return price_slew_ps_; }
  // Cell type id == gate id; two more zero-input types follow for the constants.
  [[nodiscard]] const synth::Cell_library& cells() const { return cells_; }
  [[nodiscard]] uint32_t constant(bool one) const { return static_cast<uint32_t>(gates_.size()) + (one ? 1 : 0); }
  [[nodiscard]] size_t match_count() const { return matches_.size() - tied_count_; }
  [[nodiscard]] size_t tied_count() const { return tied_count_; }

private:
  struct Key {
    uint64_t truth;
    uint8_t leaves;
    bool operator==(const Key&) const = default;
  };
  struct Key_hash {
    size_t operator()(const Key& k) const { return static_cast<size_t>((k.truth * 0x9E3779B97F4A7C15ULL) ^ (k.truth >> 29) ^ k.leaves); }
  };
  struct Range {
    uint32_t begin = 0, count = 0;
  };
  friend std::shared_ptr<const Match_library> shared_match_library(const std::string&, std::string&, bool, const std::set<std::string>&);
  std::shared_ptr<const liberty::timing::Library> timing_;
  std::vector<Paired_cell> pairs_;
  std::vector<Gate> gates_;
  std::vector<uint64_t> shapes_;
  std::vector<std::vector<uint32_t>> size_lists_;
  std::vector<uint32_t> size_list_;  // per gate, its entry of size_lists_
  std::vector<Match> matches_;
  absl::flat_hash_map<Key, Range, Key_hash> index_, tied_index_;
  synth::Cell_library cells_;
  uint32_t inverter_ = 0;
  std::optional<uint32_t> buffer_;
  bool maps_xor_ = false, timed_ = false, grouped_ = false;
  float load_ff_ = 0, slew_ps_ = 0, unloaded_slew_ps_ = 0, unit_ps_ = 1;
  float price_load_ff_ = 0, price_slew_ps_ = 0;
  size_t tied_count_ = 0;
};

// The library of a Liberty file (a .gz is decompressed), cached by canonical path, size, modification time and LEF clock roles.
// Null with `why` when the file is unreadable or cannot map.
std::shared_ptr<const Match_library> shared_match_library(const std::string& liberty, std::string& why, bool need_pairs = false,
                                                          const std::set<std::string>& lef_clock_buffers = {});

}  // namespace livehd::tmap
