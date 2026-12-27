// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// A mapped region as a backend hands it back (abc_cleanup.md section 5): cells
// of a technology library over the region's translation boundary (the Lnet's
// inputs, latches and outputs), with no backend object in sight. The region
// writer (region_writer.hpp) turns it into the region body.
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "hhds/graph.hpp"

namespace livehd::synth {

// One single-output cell of the technology library.
struct Cell_type {
  std::string name;
  std::vector<std::string> inputs;  // pin order == fanin order
  std::string output;
  double area = 0;
  // Replicated 64-bit truth table over the inputs (bit x = f(x)) for at most
  // six pins; 0 for a wider cell.
  uint64_t truth = 0;
  std::vector<uint64_t> wide_truth;  // optional, 64 rows per word in input pin order for seven to nine inputs
  bool clock_buffer = false;
  [[nodiscard]] bool evaluate(unsigned row) const {
    return ((wide_truth.empty() ? truth : wide_truth.at(row / 64)) >> (row % 64)) & 1U;
  }
};

// The cell IO decl in an output library, find-or-create: pid k+1 is input
// pin k, then the output. Every producer of a cell instance (the region
// writer, a backend re-sizing cells in place) must agree on these port ids.
struct Cell_decl {
  std::shared_ptr<hhds::GraphIO> io;
  std::string name;
  std::string output_name;
  std::vector<std::string> input_names;
};
Cell_decl declare_cell(hhds::GraphLibrary& outlib, const Cell_type& type);

// The net that a mapped cell drives goes by the name of the cell. One that takes the place of a cell the mapper made says so on its
// output, because it computes the same net: a later run finds it by the name that the mapper gives.
std::string mapped_net_of(const hhds::Pin_class& output);
void keep_mapped_net(const hhds::Pin_class& from, const hhds::Pin_class& to);

class Cell_library {
public:
  // Types are added in the backend's library order: the inverting-twin choice
  // breaks area ties by that order.
  uint32_t add(Cell_type type);
  [[nodiscard]] const Cell_type& type(uint32_t id) const { return types_[id]; }
  [[nodiscard]] size_t size() const { return types_.size(); }
  void set_inverter(uint32_t id) { inverter_ = id; }
  [[nodiscard]] std::optional<uint32_t> inverter() const { return inverter_; }
  // The buffer a backend recommends for a fanout tree (fanout_trees.hpp): the smallest ordinary buffer that drives a full
  // stage of loads at near the best delay. An area-only choice can select a delay or hold cell.
  // Without a delay estimate, use the smallest single-input non-inverting cell.
  void select_fanout_buffer(const std::function<float(uint32_t)>& stage_delay);
  [[nodiscard]] std::optional<uint32_t> fanout_buffer() const { return fanout_buffer_; }
  // The electrical view a fanout tree needs of a cell: its largest input pin and its delay as a line over its load.
  // Zero slope: unknown.
  struct Tree_drive {
    float input_ff = 0;
    float unloaded_ps = 0;
    float slope = 0;  // ps per fF
  };
  // Input load is ordered, but intrinsic delay and drive need not be. The component-wise minima of a block
  // give an optimistic drive for every nonnegative load. Visit survivors in the original order to retain ties.
  struct Tree_choices {
    static constexpr size_t block_size = 8;
    std::vector<uint32_t> ids;
    std::vector<uint32_t> by_area;
    std::vector<Tree_drive> bounds;
    std::vector<uint32_t> slope_slot;  // equal slopes drive the same child plan
    size_t slopes = 0;
    uint32_t fastest = 0;  // least unloaded delay, when nonempty

    template <class Can_win, class Visit>
    void search(Can_win can_win, Visit visit) const {
      if (bounds.empty()) {
        for (size_t i = 0; i < ids.size(); ++i) {
          visit(i, ids[i]);
        }
        return;
      }
      for (size_t b = 0; b < bounds.size(); ++b) {
        if (can_win(bounds[b])) {
          const size_t end = std::min(ids.size(), (b + 1) * block_size);
          for (size_t i = b * block_size; i < end; ++i) {
            visit(i, ids[i]);
          }
        }
      }
    }
  };
  // Choose the fanout buffer (select_fanout_buffer at `stage_load_ff`), and give every cell its Tree_drive from the backend's
  // delay of the cell at a load (pin 0) and its input capacitance. Without this call the trees are built by load count alone.
  // `edge_cost`, for a backend whose `stage_delay` is behind an ideal input edge: what a real edge adds to the unloaded delay
  // of a cell. The tree numbers stay the ideal ones (the planner is calibrated on buffers so timed), except that a tree
  // inverter is charged its edge cost less half the fanout buffer's: an inverter is one stage where a buffer is two, a chain
  // of inverters meets a real edge at every stage, and uncharged a pair of them looks as fast as the buffer it loses to.
  void characterize_trees(const std::function<float(uint32_t id, float load_ff)>& stage_delay, const std::function<float(uint32_t id)>& input_ff,
                          float stage_load_ff, const std::function<float(uint32_t id)>& edge_cost = {});
  [[nodiscard]] bool has_tree_drives() const { return !tree_buffers_.ids.empty(); }
  [[nodiscard]] const Tree_drive& tree_drive(uint32_t id) const { return tree_drives_[id]; }
  // The buffers a tree chooses from, lightest input first: every buffer that no other one beats on input load, unloaded
  // delay and slope at once (a hold or delay cell loses on delay wherever a tree would use it).
  [[nodiscard]] const std::vector<uint32_t>& tree_buffers() const { return tree_buffers_.ids; }
  // The inverters a tree chooses from, by the same rule: a tree is a chain of buffers and inverters whose loads see an
  // even number of inversions (or an odd one under a root replaced by its complement). Empty: a library without one.
  [[nodiscard]] const std::vector<uint32_t>& tree_inverters() const { return tree_inverters_.ids; }
  [[nodiscard]] const Tree_choices& tree_choices(bool inverting) const { return inverting ? tree_inverters_ : tree_buffers_; }
  // The slope of the library's median cell: what stands in for a driver the tree does not see (a register, a cell of
  // another region).
  [[nodiscard]] float tree_typical_slope() const { return tree_typical_slope_; }
  [[nodiscard]] float tree_stage_load_ff() const { return tree_stage_load_ff_; }
  // The characterized drive strengths of the function of `id` (itself included), in library order.
  [[nodiscard]] std::span<const uint32_t> tree_sizes(uint32_t id) const;
  // A single-input non-inverting cell (truth 0xAA..): a buffer.
  [[nodiscard]] bool is_identity(uint32_t id) const;
  // Prefer dedicated clock cells on clocks and ordinary buffers elsewhere. A library with just one kind serves both.
  [[nodiscard]] std::optional<uint32_t> smallest_buffer(bool clock) const { return buffers_[clock] ? buffers_[clock] : buffers_[!clock]; }
  [[nodiscard]] bool tree_buffer(uint32_t id, bool clock) const { return is_identity(id) && (!buffers_[clock] || type(id).clock_buffer == clock); }
  [[nodiscard]] bool is_inverter(uint32_t id) const;
  // The cheapest cell computing the complement of `id` over the same pins in
  // the same order (AND2 -> NAND2, AOI21 -> AO21), or nullopt.
  [[nodiscard]] std::optional<uint32_t> inverting_twin(uint32_t id) const;
  // The cheapest cell of a function of its first `pins` (at most six) pins, by replicated truth table, or nullopt.
  [[nodiscard]] std::optional<uint32_t> cheapest(size_t pins, uint64_t truth) const;
  // The decl of `id` in `outlib`, cached per type.
  const Cell_decl& decl(hhds::GraphLibrary& outlib, uint32_t id) const;

private:
  std::vector<Cell_type> types_;
  absl::flat_hash_map<std::pair<size_t, uint64_t>, uint32_t> twin_;  // (pins, truth) -> cheapest, first on ties
  std::optional<uint32_t> inverter_;
  std::optional<uint32_t> fanout_buffer_;
  std::array<std::optional<uint32_t>, 2> buffers_;  // cheapest data and clock buffers
  std::vector<Tree_drive> tree_drives_;
  Tree_choices tree_buffers_;
  Tree_choices tree_inverters_;
  float tree_typical_slope_ = 0;
  float tree_stage_load_ff_ = 0;
  absl::flat_hash_map<std::string, std::vector<uint32_t>> tree_sizes_;
  mutable std::vector<std::optional<Cell_decl>> decls_;
  mutable hhds::GraphLibrary* decl_lib_ = nullptr;
};

struct Cell_netlist {
  static constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();
  enum class Kind : uint8_t { source, latch, cell };
  struct Signal {
    Kind kind = Kind::source;
    uint32_t index = 0;  // PI (in creation order), latch or cell index
  };
  struct Cell {
    uint32_t type = 0;
    std::vector<uint32_t> fanins;  // signals, in pin order
    uint32_t output = kNone;
  };
  enum class Init : uint8_t { none, zero, one, dont_care };
  struct Latch {
    uint32_t q = kNone;  // its output signal
    uint32_t d = kNone;  // the signal it samples (kNone: undriven)
    Init init = Init::none;
  };
  std::vector<Signal> signals;
  std::vector<uint32_t> sources;  // the PI signals, in creation order
  // Cell i and latch k name their instances g<i>_<cell> and g<k>_<dff cell>:
  // names never depend on a backend's object numbering.
  std::vector<Cell> cells;
  std::vector<Latch> latches;     // in the order the translation created them, unless reshaped
  std::vector<uint32_t> outputs;  // one signal per PO, in creation order (kNone: undriven)

  // Synthesis appends these buffers after mapping. Keep their latch data loads at read-back.
  uint32_t first_fanout_buffer = kNone;

  // Readers of each signal as the backend counts them: every cell fanin slot,
  // output and latch input that reads it.
  [[nodiscard]] std::vector<uint32_t> readers() const;
  // Readers that are cell fanins only.
  [[nodiscard]] std::vector<uint32_t> cell_readers() const;
  // Alias identity buffers whose entire fanout reaches only region outputs or
  // latch inputs through other such buffers. Keep every buffer feeding real
  // combinational logic, including its upstream buffer chain.
  [[nodiscard]] std::vector<uint32_t> boundary_buffer_aliases(const Cell_library& library) const;
};

}  // namespace livehd::synth
