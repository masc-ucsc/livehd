// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// synth.place.resize.engine=new: path-based gate sizing and buffering on the
// persistent incremental timer (core/timing_whatif.hpp). Every candidate move is
// applied to the timer as a transient what-if edit (wire cuts get fresh Steiner
// RC for both pieces), evaluated incrementally and rolled back unless it helps.
// Accepted moves form a plan that is materialized once, legalized (or refreshed
// at floorplan GP coordinates) and confirmed by a full evaluation.
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "pass/liberty/liberty_dff.hpp"
#include "repair.hpp"

namespace livehd::placement {
struct Resize_edit {
  // swap (synth.place.resize.pin_swap): instance trades the nets of its two
  // interchangeable input pins sinks[0] and sinks[1] (Liberty names); no cell.
  // clone (synth.place.resize.clone): new instance of master, a copy of owner
  // reading the same input nets, takes over sinks of owner's output (driver).
  enum class Kind { resize, buffer, rewire, swap, clone };
  Kind kind = Kind::resize;
  // resize: instance -> master; buffer: new instance of master
  std::string instance, master;
  std::string driver;              // buffer: driver label of the net it cuts; rewire: the sinks' new driver
  std::vector<std::string> sinks;  // buffer: sink labels moved behind the buffer; rewire: moved sinks
  Point position{};                // buffer: seeded center, DBU
  std::string owner;               // buffer: instance whose color/region/block it inherits
  unsigned group = 0;              // edits of one accepted move; plans are committed by group prefix
};
struct Resize_plan {
  std::vector<Resize_edit> edits;
  unsigned groups = 0, buffers = 0, upsized = 0, downsized = 0;
  double wns_before = 0, tns_before = 0, wns_after = 0, tns_after = 0;  // what-if ps
  std::string report;                                                   // JSON object
};
enum class Resize_stage { floorplan, placed };
// Plan on state, which must be the state the what-if timer evaluated last.
// The timer is left without pending edits.
Resize_plan plan_resize(const Result& state, const Options& options, const Timing_feedback& timing, livehd::timing::Whatif& whatif, Resize_stage stage);
// Materialize the edits (in order) in graph; origins maps each new buffer to its owner.
void apply_resize_edits(hhds::Graph& graph, const Options& options, const std::vector<Resize_edit>& edits,
                        std::map<std::string, std::string>* origins = nullptr, std::map<std::string, double>* weights = nullptr);
// One materialized trial: a clone of state's netlist with `edits` applied,
// re-placed by ECO legalization against state's floorplan (its FIXED cells
// and ports written to `floorplan`, a DEF path), with output in output_dir,
// then evaluated. `state` is never mutated, so a rejected or failed trial
// needs no rollback; place() errors (e.g. Multirow_failure) propagate. A trial
// over the physical growth budget is not placed: `rejected` names why.
struct Resize_trial {
  std::unique_ptr<hhds::GraphLibrary> owner;  // owns placed.graph
  Result placed;
  Timing_feedback timing;
  std::string rejected;
};
Resize_trial run_resize_trial(const Result& state, const Options& options, const std::vector<Resize_edit>& edits, const Evaluate& evaluate,
                              const std::string& output_dir, const std::string& floorplan);
// The same trial for a copy of state's netlist that somebody else edited: every cell it shares with state keeps its place,
// except for what the legalization of the cells with another master moves.
Resize_trial place_edited(const Result& state, const Options& options, hhds::Graph& edited, const Evaluate& evaluate, const std::string& output_dir,
                          const std::string& floorplan);
// The placement with `edited`, a copy of its netlist that `library` owns, in which cells have other masters of the same height. Nothing
// moves: a cell on its sites keeps its corner, so that a narrower one stays legal, and any other cell keeps its center. Cells of several
// rows are always on their sites. The wires of these cells are estimated again. The global route is still the one of the masters before.
Result with_masters(const Result& placed, std::shared_ptr<hhds::GraphLibrary> library, std::shared_ptr<hhds::Graph> edited, const Options& options);
// In `edited`, such a copy, the cells that can have spoiled the pins that `spoiled` names get back the master that they have in `placed`.
// These are the cell of the pin and the one that drives its net. If neither has another master, the search goes on up the gates in
// front of them, with the other loads of their nets, and ends at the nearest ones that do. With `whole_cones` it takes all of them, up to
// the registers. Without any on the way to these pins, every second cell of the netlist with another master gets its old one back.
// Returns how many cells changed.
size_t return_masters(const Result& placed, hhds::Graph& edited, const std::function<bool(const Pin_label&)>& spoiled, bool whole_cones = false);
// The same for the cells of several rows that cannot have their new master at their corner (Multirow_exchange).
size_t return_misplaced_masters(const Result& placed, hhds::Graph& edited, const Options& options);
// The same for the cells of `edited` that got wider than the density limit of the global route allows where they are.
size_t return_crowded_masters(const Result& placed, hhds::Graph& edited, const Options& options);
// The same for every second changed cell, as long as the netlist grows beyond its budget with the allowance for electrical repairs.
size_t return_unfunded_masters(const Result& placed, hhds::Graph& edited, const Options& options);
// The cells of `edited` that have another master than in `placed`, and those of them that got wider.
struct Resized_cells {
  size_t cells = 0, wider = 0;
};
Resized_cells resized_cells(const Result& placed, hhds::Graph& edited, const Options& options);
// For edits of a finished placement: write its frame, and keep what the final solve reported with it (`prior_qor`).
void publish_edited(Result& placed, const std::string& prior_qor, const Options& options);
// The engine's smallest repeater buffer (its inventory order); empty without one.
std::string smallest_buffer(const Options& options);
// Every repeater buffer of the engine's inventory, ascending area.
std::vector<std::string> buffer_strengths(const Options& options);
// Groups of mutually interchangeable inputs of a combinational cell, read from
// its Liberty function: swapping any two pins of a group never changes the
// output. Groups of one pin are omitted; empty when the function is unknown.
std::vector<std::vector<std::string>> symmetric_inputs(const liberty::Comb_cell& cell);
// Full-evaluation acceptance: setup WNS/TNS and electrical violations never worse
// (hold is reported, not gated, as pre-CTS), and some improvement (timing,
// electrical or area). For a pure regroup, the fraction of wire saved may
// pay for a smaller fractional area increase if setup and hold permit.
bool resize_accepts(const Timing_feedback& before, const Timing_feedback& after, double regroup_wire_saved_fraction = 0);
// Post-legal-placement engine: plan, materialize, ECO-legalize, confirm; repeat
// while it improves. Writes resize.json in options.output_dir.
Repair_result resize_placed(Result initial, const Options& options, const Evaluate& evaluate);
// resize_accepts, and the hold WNS (when timed) does not get worse below zero.
bool polish_accepts(const Timing_feedback& before, const Timing_feedback& after);
// The opt-in moves on the delivered placement, after the final legalization
// (pass.place.resize.final): guarded area recovery (synth.place.resize.area_recovery),
// commutative input pin swaps (synth.place.resize.pin_swap) and gate cloning
// (synth.place.resize.clone), planned on the what-if timer, then one ECO
// legalization of the changed cells and one full evaluation (polish_accepts).
// A plan that adds cells to a design past its growth allowance is not tried.
// Writes resize_polish.json in options.output_dir. Unchanged without a move.
Repair_result polish_placed(Result initial, const Options& options, const Evaluate& evaluate);
// Floorplan checkpoint engine at GP coordinates (no legalization); refresh
// rebuilds geometry/RC after topology or master changes.
Floorplan_resize resize_floorplan_engine(Result& state, const Options& options, const Timing_feedback& before, const Evaluate& evaluate,
                                         const std::function<void(Result&)>& refresh);
}  // namespace livehd::placement
