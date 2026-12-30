// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <string_view>

#include "backseed.hpp"
#include "design_fanout.hpp"
#include "finished.hpp"
#include "geometry.hpp"
#include "paired_cells.hpp"
#include "pass/timing/report.hpp"

namespace livehd::bsyn {

enum class Replay { off, only, recover, resume, adaptive };
enum class Mode { upstream, cells };
// Positive slack promised to the clock schedule by a setup or hold check.
// A change of aim can reduce what is still available at a check.
struct Lent_slack {
  double setup_ps = 0, hold_ps = 0;
};
using Credit_floors = std::map<std::string, Lent_slack>;
struct Cover_selection;
struct Score;
struct Options {
  Mode mode = Mode::upstream;
  unsigned calls = 110, rounds = 4, max_fanout = 0;
  uint64_t work = 4000000;
  uint64_t cell_work = 4000000;
  unsigned cell_batches = 32;  // fraction of the netlist to visit between rebinds in each area sweep
  unsigned cell_inputs = 9, cell_gates = 9;  // of a window of the cell rounds
  // Let a cell round exchange area and delay where area x delay^exponent falls. optimize() turns it off with a ranking on
  // timing or area alone, and counts the endpoints that fail at the start.
  bool cell_trade = true;
  bool cell_sweeps = true;  // and look at the cells off the slowest paths too, for area. Needs cell_trade
  double trade_period = 0;
  size_t trade_failing = 1;
  double trade_floor = 0;  // a delay below this one is worth no area: the requested clock less the timing window
  // The worst path can have nothing left to gain while an edit of another one adds a load to a net that both start from. In a
  // cell round a failing endpoint may then lose `yield` ps for more total slack, down to a worst slack of `least_worst`. Set by
  // optimize().
  float yield = 0, least_worst = std::numeric_limits<float>::infinity();
  tmap::Design_fanout_options fanout;
  double quadratic = 0.4, max_area = 0;
  double delay_exponent = 2;  // whole-cover ranking only, -1 selects automatic weighting
  double respace = 0.01;  // area change, as a fraction, below which the wires keep their length
  bool strict = false;
  double critical_band = 0.05;      // fraction of each setup budget protected above WNS, zero disables trades
  double match_window_percent = 0;  // measured setup window for cone and cut selection, independent of slack trades
  bool band_passing = false;        // let an endpoint that meets its requirement trade slack by the same band
  // The nets of a color follow its area, and an edit in place does not move them. The full check of a batch lets an endpoint
  // lose this fraction of its setup budget to that. The worst and the total slack may not fall. Set by optimize().
  double wire_drift = 0;
  // Charge each reader split its area at the design's measured exchange rate. Drop those whose journaled gain does
  // not pay for it and try the others by what they leave.
  bool price_copies = true;
  // Offer a proposal in front of every endpoint as late as its own, in one transaction.
  bool tie = true;
  bool clock_report = false;    // capture seed and selected clock-control checks
  bool clock_balance = false;   // balance mapped two-input chains on a failing clock control
  bool clock_priority = false;  // give the worst failing, fully checked control the first path slot
  bool arrival_credit = false;
  Credit_floors lent;
  bool local_sizing = false;  // focus structural work on paths that remain critical after sizing
  std::string cache_directory;
  std::shared_ptr<const Placement> placement;
  Replay replay = Replay::off;
  // With a journal from the same workdir, search only the colors mapped again
  // this run, the colors whose journaled edits did not replay, and unchanged
  // colors whose worst slack got worse. Edges keep one open side.
  bool scope = true;
  std::function<bool(const tmap::Paired_cell&)> available;
  // optimize_cells with a journal: the logic of each module. A color with the one of the last run takes back the netlist it
  // ended with (Finished).
  Finished::Modules mapped;
  std::set<std::string, std::less<>> edited;    // except these: an earlier pass of this run found something better
  // The colors that took it back: optimize_cells decides. From a caller of restore_finished: `library` holds them already, and
  // the steps in between made the rest of the design for them. Single cells of the other colors can have had their rounds too:
  // the sweeps pass them, and only a path that is too slow gives them another one.
  timing::fast::Design_part finished;
  std::string mapper_directory;  // of the modules as the mapper left them (Finished)
  // optimize_cells: whether the caller takes a design with this worst slack. One that it refuses leaves no record: the steps
  // that it goes on with would find the refused netlists there and take them for finished ones.
  std::function<bool(float)> accepts;
  // SRAM modeling consumes the memory bodies. Apply it to timing copies only.
  std::function<void(hhds::GraphLibrary&)> prepare_timing;
  // The first sized cover sets the unplaced spacing reference for this invocation.
  const Cover_selection* covers = nullptr;
  // The covers were compared, and then the winner changed: a proved move, or the sizes of the whole design. Its record does not fit any more.
  unsigned prior_cover_calls = 0;
  const Score* first_cover = nullptr;  // for the report
  bool measure_clocks = false;  // report how fast each clock can be when the published design misses one or works towards an aim
  // The periods to go on with when every path meets the present ones and the clocks can be this fast by now, or none to stay
  // with them. Asked ahead of each round of the search.
  std::function<std::optional<timing::fast::Clock_periods>(const timing::fast::Clock_reaches&)> next_aim;
};
struct Stats {
  std::map<std::string, double> clock_credits;
  Credit_floors lent;
  unsigned calls = 0, trials = 0, commits = 0, splits = 0, upstream = 0, paired = 0, windows = 0;
  unsigned balance_trials = 0, balance_commits = 0;
  unsigned call_limit = 0;  // effective cap including covers, replay and publication
  std::string budget_reason = "configured";
  unsigned priced_out = 0;  // splits dropped: their expected gain is below the price of their area
  float area_price = 0;     // ps of worst slack for the design's whole area, from one spacing control
  unsigned tied = 0;  // commits that repeated a plan on a tied root in the same transaction
  // The cell round: traced paths selected as a whole, the plans they offered, the selections the work cut short,
  // the stages that merged near ties, and the sized forms compared.
  unsigned paths = 0, path_plans = 0, path_interrupted = 0, path_thinned = 0, cell_rounds = 0;
  std::string_view cell_stop;
  uint64_t path_candidates = 0;
  struct Boundary_stats {
    unsigned edges = 0, ineligible = 0, limited = 0, repeated = 0, nested = 0, packed = 0, ports = 0, wiring = 0;
    double search_wire_delta_ff = 0;
    unsigned cut = 0, unbound = 0, untimed = 0, plans = 0, invalid = 0, timed = 0;
  } boundary;
  unsigned cross_windows = 0, crossed = 0, read_only = 0;
  std::set<std::string, std::less<>> edited;    // the modules with an edit of the search
  Finished::Crossings crossing;                 // the modules that edits across two colors changed
  unsigned rejected = 0, invalid = 0, journaled = 0, matched = 0, fallback = 0;
  unsigned reordered = 0;  // how often the search went on with other buffer trees (Timer::order_trees)
  size_t anchors = 0;
  unsigned retries = 0, replayed = 0, skipped = 0, stored = 0;
  // Incremental scope: colors the search may edit, of the seeded colors. Both 0 when unscoped.
  unsigned open_colors = 0, colors = 0, reopened = 0;
  bool exhausted = false, reverted = false;
  float before = 0, after = 0, tns_before = 0, tns_after = 0;
  double area_before = 0, area_after = 0;
  timing::fast::Clock_reaches clocks;  // measure_clocks: of the published design. Empty when it meets its clocks
  float period = 0;                    // the shortest one that setup was checked against
  unsigned aims = 0;                   // how often Options::next_aim moved the target
  uint64_t work = 0, tie_work = 0;
  bool recorded = false;  // optimize_cells: the last run left a record of these rounds
  std::string report_json;
};

// Run after trees and sizing, on the hierarchy actually selected. A trial
// never mutates that hierarchy. Publish only after the final full rebind.
Stats optimize(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs, const tmap::Match_library& cells,
               const synth::Backsynth_seeds& seeds, const Options& options);
// The rounds of Mode::cells on the finished netlist. With a journal only the colors that changed since the last run, and
// those whose slack got worse, go through them.
Stats optimize_cells(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs, const tmap::Match_library& cells,
                     const Options& options);
// The first step of optimize_cells, for a caller with steps in front of it: every module with the logic of the last run takes
// back the netlist it ended with. Returns their names. Those steps only have the others to work on.
Finished::Names restore_finished(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs, const Options& options);
// The same for a design as the mapper left it, that goes on without a search: the edits of the last one come back too, and the
// other modules keep what is the same in them (Finished::carry). Notes the edits in options.mapped.
Finished::Carried carry_finished(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs,
                                 const tmap::Match_library& cells, Options& options, std::span<const std::vector<liberty::Dff_cell>> registers = {});
}  // namespace livehd::bsyn
