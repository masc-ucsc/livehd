// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Whole-design gate sizing of a mapped hierarchy: the drive strength of the cells the shared
// selector names (timing::Critical_targets), judged by the native timer on the whole design.
//
// The pass at the end of mapping (sizer.hpp) sees one region against its own budget: a cold regional estimate. This
// one sees the design. The mapped hierarchy is bound and timed in place with the constraints and the wire estimate
// of the synthesis report, so a move is accepted on the slack of the real endpoints, across region boundaries.
//
//   Delay sweeps. Each starts from a full evaluation and a fresh selection (a snapshot belongs to one evaluation)
//   and visits the cells of the window on a violating path (Critical_target::violating) in rank order, until as many
//   have changed as the cell ceiling of the policy allows: the ceiling bounds what a sweep changes, not what it looks
//   at, so cells that rank first and cannot gain (several paths late alike) do not end the sweep. A nonzero ceiling
//   is at least one cell: a share of a design of a few cells does not round to none. A local estimate
//   from the timer's arrivals, slews and loads ranks the other drive strengths of the cell; the two it expects to be
//   fastest are tried as transient edits of the timer, and the one that gains the most total negative slack without
//   losing worst slack (or worst slack without losing total) is kept. Before its size, the cell may trade the nets
//   of two input pins that read the same way (a pin swap, no area) when one of them is inside the window: the
//   estimate picks the pair, the timer judges it by the same rule. A critical input that reads a fanout tree (a
//   buffer, or the second of an inverter pair) may then read the net in front of that cell instead, under the
//   fanout cap (Design_size_options::max_fanout): a tree built before any required time was known is skewed here,
//   one level per sweep, toward the sinks the timer finds critical; a tree cell left without a
//   load is deleted. Above a lone inverter the cell takes its input-complemented twin when the library has one
//   (XOR2 <-> XNOR2): the inverter leaves the path. The window follows the worst path, so the
//   next sweep sees other cells: sweeps go on while one gains 0.5% of the total negative slack or 0.1% of the
//   critical path delay on the worst.
//   Area sweeps. A timed cell outside the window whose slack clears the guard band (the window fraction of the
//   longest clock period) takes the smallest drive strength that leaves every endpoint at or below the guard where
//   it was: no negative slack is created or made worse, and nothing moves into the window. Then a buffer there whose
//   loads fit on the net in front of it under the fanout cap hands them all to that net and goes, by the same rule and
//   without losing worst slack (a tree planned before any required time was known keeps only the
//   cells timing needs). The final BSYN speed sweep can also shrink late cells outside each setup relation's
//   relative window. Passing endpoints stay passing, affected late endpoints stay outside the window or keep
//   their slack, and the sweep protects worst slack and the original total negative slack.
//
// A move may not put a pin it loads or drives over an electrical limit of the library. The occurrences of one
// definition cell (a region instantiated twice) change together. Without a policy in the inputs
// (Report_inputs::critical_targets) nothing is selected and nothing changes: there is no second selector.
#include <algorithm>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

#include "hhds/graph.hpp"
#include "match_library.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/timing/report.hpp"

namespace livehd::timing::fast {
struct Design_part;
}

namespace livehd::tmap {

// Per independent sizing pass. An all-zero budget permits unlimited work.
// A continuation uses only the fixed balance of its previous pass.
struct Timing_budget {
  uint32_t per_pin = 0;
  uint64_t minimum = 0;
  static constexpr Timing_budget bsyn() { return {.per_pin = 1536, .minimum = 64'000'000}; }
  constexpr uint64_t for_pins(size_t pins) const { return std::max(minimum, uint64_t{per_pin} * pins); }
};

// Applies only while ranking BSYN mappings. The final winner has its own
// search for drivers, buffers and area, independent of this choice.
enum class Candidate_sizing : uint8_t { full, automatic, bounded };

struct Design_size_options {
  uint32_t delay_sweeps = 12, area_sweeps = 2;  // at most
  // The net fanout cap (synth.fanout.max): a critical input may move above a tree buffer or an inverter pair onto the
  // net in front of it while that net stays at or under the cap. 0: no such move.
  uint32_t max_fanout = 0;
  uint32_t reset_max = 0;  // zero inherits max_fanout
  double setup_guard = -1;  // non-negative for a protected post-recovery delay sweep
  // Polled before each cell; false stops the pass, which keeps what it accepted.
  std::function<bool()> admit;
  // Private to a mapping recipe and generator candidate. Empty for a cold, nonincremental run.
  std::string history;
  // Reopen the first cell across an edited boundary. During final sizing
  // also allow a whole identity stage to be bypassed across region ports.
  bool cross_boundary = false;
  // The fanout trees are cells by now. Any buffer that its driver can do without goes first, whether or not this design
  // needed a new tree.
  bool realized = false;
  std::span<const std::pair<hhds::Gid, hhds::Nid>> realized_cells{};  // newly realized tree stages, before normal sweeps
  // Registers of one function and pin interface, at least two strengths each. With them a register on a slow path takes the
  // strength it needs, and one can grow to take over the loads of a buffer behind it.
  std::span<const std::vector<liberty::Dff_cell>> register_ladders{};
  // The kind of row that a master fits, for cells that stay where they are: each takes only masters of the kind it has. Empty: any.
  std::function<std::string(std::string_view)> row;
  // Cells that are finished: they keep their sizes, pins and buffers.
  const timing::fast::Design_part* settled = nullptr;
  bool area_priority = false;  // recover area inside the critical window too, subject to the same slack guard
  // Direct BSYN delay objective after tree realization. A design that already passes with the guard band to spare recovers
  // area instead.
  bool size_passing_path = false;
  bool size_output_buffers = false;  // final BSYN pass: minimize loaded delay even on a passing output
  void recover_area() {
    size_passing_path = false;
    area_priority = true;
    delay_sweeps = 0;
    area_sweeps = 2;
  }
  // Before any sweep, and also with none: a gate or a register that exceeds an electrical limit of the library, or that gives one of its
  // loads an edge that does, takes the smallest strength that ends it. Where no strength does, it takes the one that comes closest. The
  // worst slack stays, and no check that passes starts to fail. Report_inputs::limit_margin can ask for more than the limits.
  bool meet_limits = false;
  // Report how fast each clock can be when the sized design still misses a requested one. `met`: only if it meets the
  // periods it was sized for (Report_inputs::setup_periods).
  enum class Reach : uint8_t { none, met, always } measure_clocks = Reach::none;
  Timing_budget work{};
  unsigned delay_budget = 0;       // after a joint tree gain, reserve the rest of the admissions for area recovery
  // Final synthesis sizing only. Protect this percentage of the achieved
  // worst delay in each setup relation, including a clock that passes.
  // Zero keeps the ordinary area_sweeps policy.
  double recovery_margin_percent = 0;
  // A mapping candidate: visit the limiting paths, leaving area and tree edits to the selected design.
  bool local_logic = false;
  bool arrival_credit = false;
  // In-memory journal shared by competing covers of this invocation, independent of persistent reuse.
  std::string_view seed_plan;
  std::string* saved_plan = nullptr;
  bool joint_timing = false;
  // Fixed-topology experiment. Number of adjacent drive steps per STA.
  unsigned frozen_sweeps = 0;
  bool frozen_handoff = false;
  bool frozen_sample = false;
  Candidate_sizing candidate = Candidate_sizing::full;
};

struct Design_size_stats {
  // The first selection: timed editable cells, those inside the window, those selected under the cell ceiling, and
  // the selected ones on a violating path.
  size_t population = 0, candidates = 0, selected = 0, violating = 0;
  size_t sizable = 0;  // definition cells with more than one drive strength
  uint32_t sweeps = 0;
  uint32_t evaluations = 0;  // times that the whole design was timed from scratch, the first one included
  uint64_t trials = 0;       // timed changes, those that were timed together count once
  uint64_t timing_work = 0, work_limit = 0;
  // Cumulative work at the realization boundaries. One batch shares
  // propagation across disjoint branches with the existing driver sizes.
  uint64_t distribution_work = 0, bypass_work = 0;
  size_t bypass_batches = 0, batched_bypasses = 0;
  timing::fast::Engine::Tree_work tree_work;
  size_t paths_checked = 0, entered_window = 0, left_window = 0;
  bool endpoint_window = false;  // early and late clock arrivals differ, and the slacks of the endpoints alone told the window
  size_t late_endpoints = 0;
  bool bounded_candidate = false, batch_candidate = false;
  double elapsed_ms = 0;
  struct Frozen_stats {
    size_t visits = 0, moves = 0, reversals = 0, epochs = 0, rejected = 0, retries = 0, evaluations = 0;
    size_t screened = 0, samples = 0, agree = 0;
    uint64_t sample_work = 0;
    double sta_ms = 0, incremental_ms = 0, band_gain = 0;
  } frozen;
  bool work_limited = false;  // stopped at an edit boundary, final checks still run
  size_t reused = 0, boundary = 0, searched = 0;  // definition cells, independent of occurrence count
  // Definition cells that end larger or smaller than they started, and the cell occurrences they stand for.
  uint32_t upsized = 0, downsized = 0;
  uint32_t swapped = 0;  // pin pairs of a definition cell that traded nets
  uint32_t hoisted = 0;  // inputs of a definition cell that moved above a tree buffer or an inverter pair
  uint32_t removed = 0;  // tree cells left without a load by those moves, deleted
  uint32_t registers = 0;  // definition registers that took another strength
  uint32_t dissolved = 0;  // buffers outside the window whose loads all moved to the net in front, deleted
  uint32_t flipped = 0;    // of the moves, those above a lone inverter, the cell taking its input-complemented twin
  uint64_t occurrences = 0;
  float wns_before_ps = 0, tns_before_ps = 0, wns_after_ps = 0, tns_after_ps = 0;
  double area_before = 0, area_after = 0;
  timing::fast::Clock_reaches clocks;  // measure_clocks: of the sized design. Empty when it meets its clocks or was reverted
  bool stopped = false;                // the admission refused
  bool reverted = false;               // the final evaluation was worse than the first: every cell is back to its start
  std::string_view lost;  // what was worse then: setup, hold or electrical
  std::string_view subset_reason;                // a failed check left only a validated subset of the bypasses
  float refused_wns_ps = 0, refused_tns_ps = 0;  // the setup slack with these edits
  // The end of a log line: `, reverted: hold at WNS -3.250 ps TNS -20.000 ps`. Empty when the edits stayed.
  std::string refusal() const;
};

// Size the mapped design `top` of `library` in place. `inputs` are the synthesis report's (Liberty text, constraints,
// wire estimate, the selector policy); `cells` is the mapper's view of the same Liberty, which tells the drive
// strengths of a cell (same function, same pins). Throws std::runtime_error when the design cannot be bound.
Design_size_stats size_design(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs, const Match_library& cells,
                              const Design_size_options& options = {});

}  // namespace livehd::tmap
