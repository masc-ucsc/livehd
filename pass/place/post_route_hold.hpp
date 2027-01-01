// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// Post-route hold repair on routed RC (synth.dr.hold_repair, on by default).
//
// After the route and its extraction, endpoints whose hold slack is below the target get delay cells (chains of the
// smallest buffer) between them and their driver, as OpenROAD's repair does after its route, port paths included:
//  * shared: when the worst hold paths of several failing endpoints start at one net (the output of their launch flop,
//    or an input port of their fan-in cone when they start at a port), one chain at that net delays all of its sinks;
//  * at the endpoint otherwise: the failing sinks of one net move behind one chain;
//  * at the start net of a single endpoint as the last resort, when the other two leave an endpoint without setup room at
//    its own pin.
// A chain's delay is bounded by the setup slack of every pin it delays (less a margin), so a repair never makes a
// pin critical. New cells take free sites next to the pins they drive; only the nets they cut (and nets whose metal
// lies on their footprint) are routed again, every other net keeps its metal. The fixes behind a net that finds no way are
// taken out again and the others stay as they were routed. A round is re-extracted and re-timed and
// kept only when no net is left unrouted that was not before, the router reports no new finding, hold improves and
// setup WNS does not fall below min(before, margin); otherwise netlist, floorplan and RC go back. A few rounds.
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "clock_hold.hpp"
#include "place.hpp"
#include "post_route_size.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
// ---- Planning (pure; unit tested on toy views)
struct Hold_net {
  std::string name;
  std::vector<std::string> sinks;     // pin labels ("inst:pin", bare port name)
  std::vector<double> sink_setup_ps;  // setup slack at each sink (infinity: unconstrained)
  bool fixed_wires = false;
};
struct Hold_end {
  std::string label;
  size_t net = 0;  // index of the endpoint's own net in the planner's nets
  double hold_ps = 0, setup_ps = std::numeric_limits<double>::infinity();
  std::vector<size_t> starts;  // nets its worst hold path may start from (indices into the nets)
};
struct Delay_cell {
  std::string master;
  double delay_ps = 0, area_um2 = 0;  // delay_ps: what a cell adds to hold
  double setup_delay_ps = 0;          // what it costs setup; 0: delay_ps
};
struct Hold_plan_options {
  double target_ps = 0;           // hold slack every endpoint should reach
  double setup_margin_ps = 0;     // setup slack every delayed pin keeps
  unsigned max_chain = 16;         // cells per chain at most
  unsigned min_share = 2;          // failing endpoints a shared (start-net) chain must serve
  size_t max_cells = 0;            // cells per round at most (0: no cap)
  bool last_resort = false;        // start-net chains below min_share, for the endpoints without any other fix
  bool after_last_resort = false;  // a start-only round has run, so newly exposed paths can be repaired too
  bool by_coverage = false;        // spend a binding cell budget on violations closed per cell
};
struct Hold_fix {
  size_t net = 0;
  std::vector<std::string> sinks;  // moved behind the chain; every sink of the net for a shared fix
  std::vector<size_t> chain;       // indices into the delay cells, source side first
  double delay_ps = 0, need_ps = 0, room_ps = 0;
  std::vector<std::string> endpoints;  // failing endpoints it serves
  bool shared = false;
  bool last_resort = false;
  size_t closed = 0;  // negative slacks estimated to reach zero with this chain
};
// The cheapest chain (area) whose estimated delay covers `need_ps` and whose setup delay does not exceed `room_ps`; when
// none covers it, the largest delay that fits. Empty when not even one cell fits.
std::vector<size_t> choose_delay_chain(const std::vector<Delay_cell>& cells, double need_ps, double room_ps, unsigned max_chain);
// Greedy: shared chains first (the start net that serves the most uncovered failing endpoints, at least min_share, with
// setup room), then one chain per endpoint net for the rest. With last_resort, only the endpoints that leaves, each
// at its start net, however few it serves; the plan above when there is none. `ends` are the failing endpoints (hold below target).
// A path can get a chain at its start net and one at its end. `behind` gives the nets that the signal of a start net reaches before the
// next register: a chain at the end of such a path has only the setup slack that the shared one leaves.
std::vector<Hold_fix> plan_post_route_hold(const std::vector<Hold_net>& nets, const std::vector<Hold_end>& ends, const std::vector<Delay_cell>& cells,
                                           const Hold_plan_options& options, const std::function<std::vector<size_t>(size_t)>& behind = {});

// ---- One batch of chains in the routed floorplan
struct Hold_trial_fix {
  std::vector<Hold_delay> edits;  // the chain, source side first
  std::set<std::string> nets;     // the net it cuts, its own nets, and those that lost their metal to its cells
  std::set<std::string> over;     // nets cut by other fixes whose old metal lies at its cells
  bool active = false;
};
struct Hold_trial {
  physical::Floorplan floorplan;
  std::vector<Hold_trial_fix> fixes;
  std::set<std::string> moved;  // nets whose metal is not that of the frame the batch went into, the new nets included
};
// Exclude fixes touching an extraction conflict, preserving planner order.
// If the failure cannot be attributed, halve the batch, keeping planner
// order for setup and prioritizing the largest deficits for extraction.
// The next trial starts from the restored floorplan, whose net indices differ from the planner's.
enum class Hold_retry { setup, extraction };
std::vector<Hold_fix> smaller_hold_batch(const std::vector<Hold_fix>& fixes, const Hold_trial& trial, const std::vector<size_t>& frame_net, Hold_retry reason,
                                         const std::set<std::string>& conflicts = {});
// Takes back what failed in a routed trial and leaves the rest where it was routed. `failed` are moved nets that found no way or
// broke a rule. Each gets its metal of `before` back, and the fixes that moved it go, with the metal of the nets they cut; metal
// routed since where these wires run goes too. Returns the nets left without metal, to be routed.
std::set<std::string> back_out_hold_fixes(const physical::Technology& tech, const physical::Floorplan& before, Hold_trial& trial,
                                          const std::set<std::string>& failed);

// ---- The repair on the routed design
struct Post_route_hold_io {
  // Same contract as Post_route_size_io::route.
  std::function<Route_check(physical::Floorplan fp, const std::string& only, const std::string& out_def)> route;

  // The start-net driver labels of each endpoint (Physical_ranker::hold_starts on the last evaluation); may be empty.
  std::function<std::vector<std::vector<std::string>>(const std::vector<std::string>& endpoints)> starts;

  Route_trial_rcx extract_rcx;
  bool complete_routed_baseline = false;  // no missing trees, even when the timer cut a metal loop
  Route_technology_rc model;
  std::string dir;
  unsigned rounds = 3;  // and as many again for the last resort, when endpoints are left that only it can serve
  Hold_plan_options plan;
  // synth.dr.hold_keep_wns: the setup margin is at least the design's setup WNS before the repair, so a delayed pin
  // never becomes more critical than the worst path and the clock period the design reaches does not change.
  bool keep_wns = true;
  bool capture_after_shared = false;  // follow a kept launch-side delay with endpoint-local repair
  unsigned route_attempts = 8;        // bounded local routes per timing round while findings eliminate fixes
  size_t protect_fanout = 0;          // preserve routed signals with at least this many loads (0: off)
  // Cumulative setup loss as a fraction of the critical path measured before repair.
  double setup_tolerance_frac = 0.01;
  bool path_setup = false;            // synth.dr.hold_path_setup: chains at both ends of a path share its setup slack
  double max_area_frac = 0.05;        // delay cells add at most this share of the cell area (0: no cap)
  std::string buffer = "auto";        // delay cell master; auto: the smallest-area buffer the Liberty offers
  bool on_incomplete = false;         // synth.dr.hold_on_incomplete: repair a route with unrouted nets too
  // synth.dr.hold_skip_unfixable: no repair when the worst hold deficit (target less the hold WNS) exceeds what the
  // longest chain can add (max_chain times the delay cell's estimate): a clock-latency problem buffers cannot close.
  bool skip_unfixable = false;
  // synth.dr.hold_min_gain_percent / hold_min_gain_frac: after a kept round that raised the hold WNS by less than
  // min_gain_ps and cut the failing endpoints by less than min_gain_frac of them, no further round (0: off).
  double min_gain_ps = 0;
  double min_gain_frac = 0;
};
// synth.dr.hold_skip_unfixable: true when the worst deficit (target_ps - hold_wns_ps) is larger than max_chain cells
// of delay_ps each can add.
bool hold_deficit_unfixable(double hold_wns_ps, double target_ps, unsigned max_chain, double delay_ps);
// The setup WNS a round has to keep: `wns_ps`, or the margin of the delayed pins when that is met, less the cumulative tolerance.
double hold_setup_floor(double wns_ps, double margin_ps, double tolerance_frac, double critical_path_ps);
// synth.dr.hold_min_gain_*: true when a kept round gained too little to run another (both thresholds missed).
bool hold_round_stalled(double wns_before_ps, double wns_after_ps, size_t failing_before, size_t failing_after, double min_gain_ps, double min_gain_frac);
// A contact between workers has no independent external min-delay constraint.
bool hold_crosses_chunk(const std::set<std::string_view>& contacts, std::string_view endpoint, std::span<const std::string> starts);
struct Post_route_hold_result {
  bool changed = false;
  std::string report;      // JSON
  std::string routed_def;  // the accepted routed DEF (empty when nothing was kept)
  physical::Floorplan routed;
  Timing_feedback timing;
};
// Endpoints (non-clock pins with a hold slack) below target_ps on this timing: 0 means post_route_hold has nothing to do,
// so the flow skips it (no re-timing, no DEF read, no router call) when the routed timing it already has meets hold.
size_t hold_failing_pins(const Timing_feedback& timing, double target_ps);
Post_route_hold_result post_route_hold(Result& placed, const Options& options, const Evaluate& evaluate, physical::Floorplan routed,
                                       const std::vector<Verify_record>& baseline, const Timing_feedback& before, const Post_route_hold_io& io);
}  // namespace livehd::placement
