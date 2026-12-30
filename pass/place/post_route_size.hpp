// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// Post-route in-place sizing on routed RC.
//
// After the route and its extraction, the drivers that break max transition or max capacitance on the routed RC, and
// the drivers of the worst setup paths, get a larger cell of the same function that fits where the old one sits (the
// same width, or the free sites to its right in its row): no cell moves, no new cell. Only the nets on the resized
// cells (and any net whose metal lies inside a grown footprint) lose their wires and are routed again, every other net
// keeps its metal. The batch is re-extracted and re-timed and kept only when no net is left unrouted that was not
// before, the router reports no new finding, setup improves (WNS, else TNS) and the electrical violations do not grow;
// otherwise netlist, floorplan and RC go back together. A fixed number of rounds; no timeout.
//
// With a gcell grid (the last sizing of the flow) no wire outside the gcells of the changed cells may move. With max_trials the
// timer chooses the changes there (swaps_on_worst_paths), otherwise an estimate of each cell does.
#include <array>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "core/timing_whatif.hpp"
#include "inou/lefdef/routing_rules.hpp"
#include "place.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
// One finding of the router's whole-design verify: kind, nets (space separated, "fixed" for cell or special metal), box.
struct Verify_record {
  std::string kind, nets;
  int64_t xl = 0, yl = 0, xh = 0, yh = 0;
};
struct Route_check {
  std::vector<Verify_record> findings;
  std::optional<physical::Floorplan> routed;
  physical::Floorplan take_floorplan(const std::string& def) { return routed ? std::move(*routed) : physical::read_def(def); }
};
// Compare the router's whole returned signal frame. A changed net need not
// touch a resized cell. A lost net or previously routed connection vetoes the batch.
std::optional<std::set<std::string>> route_wire_delta(const physical::Floorplan& before, const physical::Floorplan& after);

// Changed pin/OBS influence regions in placed DBU, including changes to layer rules.
std::vector<physical::Shape> resize_route_keepouts(const physical::Technology&, const physical::Signal_metal_rules&, const physical::Macro& before,
                                                   const physical::Macro& after, const Ann_place&, int64_t dbu);
// Rebuild RC and coupling before timing. Reject missing coverage and any
// new or changed loop reduction, even on a net outside the edited set.
struct Trial_rcx_result {
  bool comparable = false;
  // Restore both pin access and coupling when the trial RC is discarded.
  std::function<void()> rollback_rcx;
  std::set<std::string> conflicts{};  // edited nets implicated in the rejected extraction
};
using Route_trial_rcx = std::function<Trial_rcx_result(const physical::Floorplan&, physical::Parasitics&, const std::set<std::string>&)>;
struct Strength_swap {
  std::string cell, master;
  bool operator==(const Strength_swap&) const = default;
};
struct Swap_search {
  // The masters to try for a cell; none when it has to stay as it is.
  std::function<const std::vector<std::string>&(const std::string& cell)> masters;
  // The pins on the nets of a cell: a change of it can spoil their load and slew.
  std::function<std::vector<std::string>(const std::string& cell)> around;
  // Changes that remove electrical violations, tried after those for the paths: they must not cost these anything.
  std::vector<Strength_swap> electrical;
  size_t max_swaps = 0, max_trials = 0;
};
// The changes of drive strength that help the worst setup paths, in the order in which they were found. The timer tries each one
// on top of those before it, since a stronger cell slows down the cells in front of it: an estimate of the cell alone does not see
// that. No change may add an electrical violation. The timer is left as it was.
std::vector<Strength_swap> swaps_on_worst_paths(livehd::timing::Whatif& timer, const Swap_search& search);
struct Post_route_size_io {
  // Route the nets listed one per line in `only` (their wires already stripped in `fp`; an empty list routes nothing),
  // every other net keeping its metal and every cell its site; write `out_def`; verify the WHOLE written design and
  // return every finding (an unrouted net is a "no-wires" finding).
  std::function<Route_check(physical::Floorplan fp, const std::string& only, const std::string& out_def)> route;
  Route_trial_rcx extract_rcx;
  Route_technology_rc model;
  std::string dir;             // where the round files go
  unsigned rounds = 2;         // route calls at most
  double setup_target_ps = 0;  // consider setup paths below this slack on the routed design
  size_t max_setup = 200;      // setup-path drivers per round, worst slack first
  size_t max_cells = 100;      // cells per round, by gain per touched net
  const gcell::Hints* grid = nullptr;  // restrict late drive changes to their accepted gcell
  // With a grid: changes tried on Options::whatif per round (0: none, estimates choose). evaluate(placed) has to be the last
  // evaluation and `before` its result then.
  size_t max_trials = 0;
  double hold_target_ps = 0;
};
struct Post_route_size_result {
  bool changed = false;
  std::string report;      // JSON
  std::string routed_def;  // the accepted routed DEF (empty when nothing was kept)
  physical::Floorplan routed;
  Timing_feedback timing;
};
// `placed` holds the routed RC (its parasitics) and `routed` the routed floorplan; `before` is the timing on them and
// `baseline` the router's verify findings of that route.
Post_route_size_result post_route_size(Result& placed, const Options& options, const Evaluate& evaluate, physical::Floorplan routed,
                                       const std::vector<Verify_record>& baseline, const Timing_feedback& before, const Post_route_size_io& io);
}  // namespace livehd::placement
