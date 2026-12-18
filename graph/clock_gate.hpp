// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "hhds/graph.hpp"

namespace livehd::clock_gate {

// A leaf exporting a one-bit clock AND its enable sampled on the same clock.
enum class Leaf_kind { none, latch, flop };
[[nodiscard]] Leaf_kind classify_leaf(const hhds::Graph& graph);

// Optional work admission (synthesis' Preparation_budget): false stops the pass, which then returns no value. Empty admits all.
using Admit = std::function<bool(std::string_view stage, uint64_t work)>;

// Resolve only the X arms that reach a register input. Bypass keeps the
// known load and the original required controls, without adding a cell.
// Split retains a distinct optional decision for each translated flop word.
// Bits additionally gives each splittable lane its own decision for proof and simulation.
// Existing Clock_cells keep their original grouping.
enum class Fill_mode { Off, Keep, Bypass, Split, Bits };
void translate_fills(hhds::Graph& graph, Fill_mode mode);
// Remove only P on a private graph. Refuse partial groups, other users
// of the clock and ambiguous or missing source register names.
[[nodiscard]] bool bypass_optional_group(hhds::Graph& graph, std::span<const std::string_view> registers);

struct Clock_gate_options {
  // Inference is off at 0. A group of registers is gated only when the bits it clocks reach this many: an ICG is a latch and an
  // AND (or one library cell), so it pays for itself when it replaces at least that many per-bit enable muxes.
  uint32_t min_bits = 0;
  // A group is gated only when logic that feeds nothing else (the "exclusive cone" of its data inputs, up to the next register,
  // memory, instance or port) has at least this many nodes: a closed gate then skips that logic. 0 = no cone test (synthesis: the
  // gate also replaces the per-bit enable muxes, so it pays without one). The simulator sets it: a register fed straight from a
  // port gates nothing there, and its gate costs the scheduler a finer split.
  uint32_t min_cone = 0;
  // How many gates may be chained clock -> gate -> gate -> register: each level factors the next conjunct the registers below it
  // still share. 1 (siblings on the clock) is the default: pass.lec recognizes an inline ICG only on a graph-input clock, so a
  // mapped CASCADE of inferred gates cannot be proven yet, and a cascade adds clock latency a CTS has to balance. The netlists
  // are right (iverilog agrees on random stimulus); the proof is what is missing.
  uint32_t depth = 1;
  // Keep every conjunct driven combinationally by this input on the data
  // enable at every level. Stop at state and instance boundaries.
  hhds::Pin_class data_term{};
  std::optional<int> data_bit{};
  // A mapper that folds gates back onto a root clock may require a separate synchronous reset pin.
  bool gate_sync_reset = true;

  // Accept an exact scalar port or one indexed bit of a top-level bus.
  [[nodiscard]] bool select_data_input(hhds::Graph& graph, std::string_view input);
};

struct Clock_gate_stats {
  uint64_t gates = 0;       // Clock_cells inferred
  uint64_t registers = 0;   // registers moved onto a gated clock
  uint64_t bits = 0;        // their bits
  uint64_t enables = 0;     // register enables that vanished entirely (the gate carries all of them)
  uint64_t collapsed = 0;   // existing Clock_cells removed because an earlier gate in the chain already checks their enable
  uint64_t duplicates = 0;  // existing Clock_cells merged with an identical sibling
  uint64_t redundant = 0;   // register enable conjuncts dropped because the gated clock already implies them
  uint64_t data_bits = 0;   // bits retaining the selected data term, including those left on the parent clock
};

// Read-only, before grouping. Return just the write conditions inference can move,
// excluding e.g. an inactive synchronous reset that would leave the gate always open.
[[nodiscard]] std::vector<hhds::Pin_class> inferable_enable_terms(const hhds::Node_class& reg, std::string_view& reason);

// Clock gating on a consumer's PRIVATE copy of the design (synth.clock.gate for the mappers, the simulator's own preparation), in
// two steps per definition:
//
//  1. COLLAPSE the Clock_cells already there. A gate whose clock is another gate's output and whose enable is covered by the
//     enables of the gates above it is that outer gate (the "same check, or a subset, in a row"); a gate in a row that still has
//     something new to check becomes ONE gate on the root clock with every check in a row ANDed (a cascade adds clock latency, and
//     pass.lec cannot prove a cascade of inline gates but proves the single level); two gates on one clock with the same enable
//     are one gate. A register on a gated clock drops the enable conjuncts the gates above it already imply.
//  2. INFER gates. Registers on one clock with the same reset behavior whose enables share a conjunct (an enable is the AND of
//     its 1-bit operands) move onto a Clock_cell whose enable is the shared part, keeping only what is left of their own enable.
//     Single-level synthesis groups complete eligible enables first. A word below the minimum joins the complete gate that carries
//     the most of its own enable and keeps the rest on D. Common terms of what is left are factored by bits covered.
//     Multi-level and cone-based inference start with the broadest term and recurse up to `depth` levels.
//
// A register with a synchronous reset sits behind `common | reset_active`, because the reset wins over the enable and a stopped
// clock would never load it. Negative-edge registers, pipelined registers and registers with a multi-bit enable are left alone.
// Reset-only inactivity cannot close that clock: those registers retain their original clock and enable.
// The Clock_cell is spelled structurally later (design_prepare's expand_plain_clock_cells), so the mappers see the usual
// `clk & latch(en)` and map it onto a Liberty ICG when the library has one.
//
// Returns no value when the budget refused.
std::optional<Clock_gate_stats> infer_clock_gates(std::span<const std::shared_ptr<hhds::Graph>> definitions, const Clock_gate_options& options,
                                                  const Admit& admit = {});

// On a private copy, factor only flops clocked directly by an input port.
// Keep authored clocks fixed. The caller consumes these handles before
// any other optimization can delete the original enable cone.
struct Parent_move {
  hhds::Node_class reg;
  hhds::Pin_class parent, enable, gated;
  std::vector<hhds::Pin_class> common, residual;
};
[[nodiscard]] std::optional<std::vector<Parent_move>> factor_input_clocks(const std::shared_ptr<hhds::Graph>& graph, uint32_t min_bits, const Admit& admit = {},
                                                                          std::string_view data_input = {});

// Step 1 alone, for any caller that wants the existing gates tidied (no gate is created).
std::optional<Clock_gate_stats> collapse_clock_gates(std::span<const std::shared_ptr<hhds::Graph>> definitions, const Admit& admit = {});

}  // namespace livehd::clock_gate
