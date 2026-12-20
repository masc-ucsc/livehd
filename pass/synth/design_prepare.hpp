// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "clock_gate.hpp"  // //graph
#include "hhds/graph.hpp"
#include "loop_cleanup.hpp"
#include "preparation_budget.hpp"
#include "reassoc.hpp"
#include "register_merge.hpp"
#include "state_sweep.hpp"

namespace livehd::synth {

// Expose the sampler of each required plain clock gate on an in-memory
// comparison graph. Optional inference decisions belong to mapping alone.
void expose_clock_gate_latches(hhds::Graph& graph);

// Bind constant startup values to a validated scalar input on the in-memory
// synthesis design. Returns the number of changed register definitions.
size_t bind_power_on_reset(hhds::Graph& top, std::string_view input, bool active_low);

// A memory lowered during mapping was still opaque at prepare_design time. Process just the new definitions,
// never the already prepared parent. Zero min_bits disables inference. A refusal discards the private mapping.
[[nodiscard]] bool gate_memory_modules(std::span<const std::shared_ptr<hhds::Graph>> modules, uint32_t min_bits, uint32_t depth, std::string_view from_pass,
                                       const std::function<bool(std::string_view)>& admission = {});

// Owns the copied definition closure through mapping/read-back. Roots retain
// the caller's order (including null entries); resolve_graphs starts with those
// roots so implicit top selection never depends on library hash order.
struct Prepared_design {
  hhds::GraphLibrary library;
  std::vector<std::shared_ptr<hhds::Graph>> roots;
  std::vector<std::shared_ptr<hhds::Graph>> definitions;
  std::vector<std::shared_ptr<hhds::Graph>> resolve_graphs;
  Loop_preparation loops;
  Reassoc_stats reassoc;                // what `reassociate_loops` merged
  Register_merge_stats merged;          // what `merge_registers` merged
  State_sweep_stats sweep;              // what `state_sweep` removed
  clock_gate::Clock_gate_stats gating;  // what `clock_gate` collapsed and inferred
};

// What prepare_design reassociates among the cells a loop expansion minted.
enum class Loop_reassoc {
  none,     // the chains stay as expanded
  all,      // every chain (Reassoc_trees::all)
  guarded,  // only guarded-accumulation chains (Reassoc_trees::guarded)
};

// ABC-independent private-copy and compact-loop preparation. Source graphs
// and their libraries remain untouched. Opaque callee IOs are copied as well
// as bodies, so nested blackboxes retain their declared ports. Optional budget
// refusal returns no partial design and sets budget->refused; other failures
// retain their existing diagnostics. A refused budget stays refused.
// `specialize` runs pass.specialize (state-free callees only) on the private
// copy, after pass.color decided the regions (synth.specialize, default true).
// `reassociate_loops` merges the associative chains an expanded carried loop
// leaves into balanced n-ary cells (reassoc.hpp). pass.abc asks for `all`:
// ABC maps the structure it is handed and does not rebalance a 16-link chain.
// pass.usyn asks for `guarded`: its XAG flow measured neutral to worse on
// balanced plain loop chains (lhdtrack br_arb_lru +8% delay), but a guarded
// accumulation's chain it maps linearly (Reassoc_trees::guarded).
// `state` runs the register clean-ups of the private copy, after specialization and before
// the loops are prepared: `merge_registers` (synth.merge_registers, on under `lhd synth`) merges
// registers that are the same machine (register_merge.hpp), then `state_sweep`
// (synth.state_sweep, on under `lhd synth`) deletes the registers and cells nothing observes and
// narrows registers to their highest observed bit (state_sweep.hpp).
struct State_options {
  bool state_sweep = false;
  bool merge_registers = false;
  // synth.flat_sweep: flatten the private copy of `top` (the compiled graphs stay hierarchical and incremental) and fold the
  // registers that are constant, jointly across the instance boundaries (pass/sweep sweep_state), before they are mapped.
  bool flat_sweep = false;
  // synth.clock.gate: collapse the existing Clock_cells and gate registers that share enable conjuncts (clock_gate.hpp). The
  // minimum bits a gate must cover and the chain depth are synth.clock.gate_min_bits / synth.clock.gate_depth.
  bool clock_gate = false;
  uint32_t clock_gate_min_bits = 4;
  uint32_t clock_gate_depth = 1;
  bool gate_sync_reset = true;
  std::string_view clock_data_input{};
  std::string_view top;  // the definition whose outputs the sweep must keep in full
};
std::unique_ptr<Prepared_design> prepare_design(std::span<const std::shared_ptr<hhds::Graph>> sources, bool unroll_carry, std::string_view from_pass,
                                                Preparation_budget* budget = nullptr, bool specialize = true,
                                                Loop_reassoc reassociate_loops = Loop_reassoc::none, const State_options& state = {});

// One command maps the same source several times: generator trials, covers and the published mapping. The preparation
// proves facts on the flat design and does not depend on the recipe of a cover, so it runs once and each mapping gets a
// private copy. Not for concurrent use: a worker maps another library and prepares its own.
class Preparation_memo {
public:
  Preparation_memo();
  ~Preparation_memo();
  Preparation_memo(const Preparation_memo&) = delete;
  Preparation_memo& operator=(const Preparation_memo&) = delete;
  // prepare_design(sources, ...) without a budget. The kept design is reused while the source library, the colors of its
  // nodes and the options are the same.
  std::unique_ptr<Prepared_design> prepare(std::span<const std::shared_ptr<hhds::Graph>> sources, bool unroll_carry, std::string_view from_pass,
                                           bool specialize, Loop_reassoc reassociate_loops, const State_options& state);
  [[nodiscard]] unsigned reused() const { return reused_; }

private:
  std::unique_ptr<Prepared_design> kept_;
  std::string key_;
  unsigned reused_ = 0;
};

}  // namespace livehd::synth
