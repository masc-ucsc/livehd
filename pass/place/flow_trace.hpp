// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The names `lhd --bench` gives the physical flow. Every step after synthesis belongs to one of five categories:
//   fp_plan        boundary resynthesis, buffer cleanup, net weights, the frame (die, core, rows, IO pins) and the
//                  floorplan GP on hierarchy centroids
//   macro_plan     the macro placement and its arrangement search (designs with macros)
//   final_plan     the cells' global placement and the optimizations on wished positions, up to the clock tree
//   global_router  the legroute gate, its verdict and repair, and what is realized on the accepted global route
//   detail_router  the detailed route, the post-route timing and its repairs
// and signoff (the report's STA) after them.
// A category is one phase of the trace; its steps are phases named <category>.<step> inside it. A step several
// categories run (frame, seed, dreamplace, boundary_resynth, ...) keeps its suffix in each, so the stages compare.
// Everything here runs on the flow's main thread; it costs a relaxed atomic load while no trace is recorded.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "core/bench.hpp"

namespace livehd::placement::flow_trace {

// Ends the open category and opens this one (a no-op when it is already the open one). Call it where no step of the
// open category is open: a category is a phase, and the phases of a thread nest.
void enter(std::string_view category);
// Ends the open category: the steps after it carry their own names.
void leave();
// A restart from a flow step entry: the category open when the entry was written opens again, and the categories
// before it (in flow order) are not entered again, so the restarted run records the same categories as the full one.
void resume(std::string_view category);
// The flow driver records the categories its own way (lhd: one result phase each); called with "" to end the open
// one. A restart restores the result before opening its category. An empty hook uses a trace phase per category.
void set_hook(std::function<void(std::string_view category)> hook);

// Whether the placement running now owns the categories: the flow's main placement enters fp_plan, macro_plan,
// final_plan and global_router as it reaches them; the others (the timing seed, a repair trial, a candidate of the
// arrangement search) name their steps after the category they run in.
class Stages {
public:
  explicit Stages(bool own);
  Stages(const Stages&) = delete;
  Stages& operator=(const Stages&) = delete;
  ~Stages();

private:
  bool previous_;
};
// enter(category) when the running placement owns the categories.
void stage(std::string_view category);
// The open category, "" when none.
[[nodiscard]] std::string current();
// "<category>.<step>", or the step alone outside every category.
[[nodiscard]] std::string name(std::string_view step);

// One step of the open category, a phase of the trace for the rest of the block.
class Step {
public:
  explicit Step(std::string_view step);
  Step(const Step&) = delete;
  Step& operator=(const Step&) = delete;
  ~Step() = default;
  void end() noexcept { scope_.end(); }

private:
  bench::Scope scope_;
};

// The parts of one DREAMPlace call, from the durations it reports (its own clocks): global placement (which also
// counts the call's setup), macro legalization, cell legalization and detailed placement, as slices inside the
// call's <category>.dreamplace phase.
void dreamplace_parts(uint64_t start_ns, uint64_t end_ns, double legalize_macros_s, double legalize_cells_s, double detail_s) noexcept;

// Runs one DREAMPlace call (anything returning its Result) as the step <category>.dreamplace.
template <class Run>
auto dreamplace(Run&& run) {
  Step step("dreamplace");
  const auto start = bench::now_ns();
  auto result = run();
  if (bench::on()) {
    dreamplace_parts(start, bench::now_ns(), result.alignment.macro_legalization_seconds, result.alignment.cell_legalization_seconds,
                     result.detailed_placement_seconds);
  }
  return result;
}

}  // namespace livehd::placement::flow_trace
