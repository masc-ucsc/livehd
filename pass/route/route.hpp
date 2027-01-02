// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "pass/place/gcell_hints.hpp"

namespace livehd::physical {
struct Floorplan;
}

namespace livehd::routing {

// Resolve clock names or pin paths from a clock list against the current DEF.
std::set<std::string> resolve_clock_list(const physical::Floorplan&, const std::string& file);

struct Settings {
  std::string report;
  bool exclusions_block_routing = false;               // Hard worker cutouts are owned by other chunks on every metal.
  std::vector<std::array<double, 4>> worker_exterior;  // Shared sides of a worker's outer box, in DBU.
  std::set<std::string> crossing_pins;                 // Fixed paired contacts with neighboring workers.
  bool agent = false;
  std::string order = "short";
  double m2_cost = 1.6, m3_cost = 1.1, via_cost = 40, hi_cost = 1.0, hweight = 1.0, pd_alpha = 0.0;
  double clock_trunk_discount = 0;  // additional upper-metal discount for clocks when it saves wire and via delay
  bool clock_trunk_spacing = false;  // reserve the neighboring tracks on upper-metal clock runs
  int trunk_min_rows = 32;          // minimum same-direction span for an ordinary signal to earn the upper-metal discount
  double fill_cost = 0;             // extra share of the price of a wire where every track of its layer in the gcell is taken (0: off)
  std::string layers;  // optional inclusive LOW:HIGH range for signal wires
  std::string wire_rc_file, rc_liberty;
  double via_cap_ff = 0;
  int pd_min_pins = 4;
  int margin = 720;
  int64_t max_expand = 4000000;
  int limit = -1;
  int ripup = 0, rip_width = 4, explain = 0, shift = 0, shift_reach = 4, final_passes = 0, flop_reach = 0, shift_cap = 8, chain = 0;
  bool verbose = false, aim_link = true;
  std::string trace, timing, clock_nets, verify_report, only, reserve_cells;
  std::string diagnose;  // TSV: for each net left unrouted, what would have routed it (retry, rip-up, a cell move)
  std::string anim;      // JSON-lines animation log of the run (cells, wires, rip-ups, failures), for a viewer
  bool prelegal = false, tile_move = false, reserve = false, verify = false;
  bool repair_access = false;  // worker query for access on the saved placement
  std::string frame_step;      // coordinator query for site width or track pitch in DEF units
  std::string chunk_region;    // rectangles in DEF units for the chunk worker's containment report
  bool access_patterns = false;  // reserve joint M2/M3 escapes on shared-track cells up front and on settle
  bool complex_first = false;    // route multi-sink nets on shared-track cells ahead of ordinary data nets
  // Nets with this many hard pins (input pins no taller than one track of the first routed layer), and nets whose
  // global route needed the maze (gcell hints), are routed ahead of the other data nets. 0: no such priority.
  int hard_first = 0;
  int shared_pin_first = 0;
  double cell_cost = 0;  // extra M2/M3 wire cost over shared-track cells whose pins are not yet routed
  double anchor_frac = 0;
  // Search expansions one run of the routing loop (route-first and the final passes) may spend; the nets not reached
  // stay unrouted with reason "work_limit". 0 is no limit. A deterministic count (owner rule 2026-12-02: no result may
  // depend on time); it replaces the retired CPU-seconds time_limit at 2,000,000 expansions per old CPU second (the
  // median rate of 309 routed runs of 11-28..12-02 on the 128-core reference machine).
  int64_t work_limit = 0;
  // Livelock guard, wall seconds of one run of the routing loop (and of one SAT pick): exceeding it throws
  // Watchdog_error naming the stage and the counters. It never changes a result, it fails the run. 0 is off.
  double watchdog_s = 0;
  double long_frac = 0;   // share of the data nets, by box, routed ahead of the others
  double space_frac = 0;  // worst-slack share of the nets whose long wires keep the next tracks empty
  bool soft_spacing = false;  // clocks and signals in soft_window_ps of the worst slack, never a pin obstacle
  double soft_window_ps = 0;
  int space_min_len = 5000, space_min_layer = 1;
  double crit_frac = 0;
  // Negotiated rip-up: a net that fails is routed dry with the nets that may be ripped left out, and the nets its
  // path crosses are ripped and routed again after it. The value is the most nets one such attempt may rip; 0 is off.
  int negotiate = 0;
  int pocket_rip = 0;
  bool retry_failed_branch = false;
  bool port_access_retry = false;  // distinguish near-via arrivals on the first retry between close terminals
  int retry_branch_history = 0;    // distinct trapped sinks whose branches lead each retry
  // Negotiated repair (with negotiate): in the dry route, crossing another net's wire is allowed at a price of
  // neg_cross pitches times the final pass number times (1 + the history of that place); a place crossed by a net that
  // then ripped its owner adds one to its history. 0: crossing is free (the first version).
  double neg_cross = 0;
  double hist_cost = 0;          // pitches a wire pays per time a stop closed a pin's region off (0: off)  // a closed-off pin rips up to
                                 // this many nets whose metal bounds its region, on any layer
  bool negotiate_final = false;  // negotiated rip-up only in the final passes (the maze phase), not route-first
  // Route-first gets at most this share of work_limit (expansions); the nets it has not reached go to the final passes,
  // which have the rest (0: route-first runs until its queue is empty or work_limit is spent).
  double first_frac = 0;
  // Deterministic budgets (the watchdog only guards against bugs): route-first stops after retry_frac x nets repeated
  // route calls and hands what is left to the final passes, which stop after repair_retries x the nets handed to them.
  // 0: no budget.
  // A connection whose reachable region has fewer states than this (a breadth-first flood, cheap) and none on the
  // target is given up before the expensive retries.
  int pocket_limit = 512;
  // Route-first alignment of nearly straight two-pin nets (align_two_pin): angle from the axis in degrees, how far the
  // moving cell may go, and the pin distance below which the two cells are put side by side.
  bool align_two = false;
  double align_angle = 15, align_reach_um = 3, align_short_um = 1;  // reach and short in row heights
  // Keep an upper layer whose via pad claims the next track below.
  bool upper_wide_pads = false;
  double retry_frac = 0;
  double repair_retries = 0;
  double repair_floor = 0;  // the final passes may always use this many retries per net of the design
  // The router state is kept after route-first and after every final pass that routes more nets; a pass that routes no
  // more ends the final passes, and the run ends on the kept state. Repairs rip nets that may not come back, so the
  // final passes cannot lose what route-first had (0: off).
  int keep_best = 1;
  // No route-first: every net starts in the repair passes (the test of the recovery router on a legal placement).
  bool recovery_only = false;
  // Wires already in the input DEF are routes of their nets that the repair passes may rip and route again (not
  // fixed metal): the recovery of a routed DEF (lhd route on routed.def with recovery_only).
  bool adopt = false;
  // Recovery 2 repairs are transactions (Router::recover_atomic): each repair rips and moves, then routes the failed net
  // and every net it ripped at once; it stays only when more nets are routed than before, else it is undone exactly.
  // No repair pass can lose a net. recover_moves: free sites tried for the failed pin's cell; recover_victims: the most
  // nets one negotiated repair may rip.
  bool atomic = true;
  int recover_moves = 6, recover_victims = 8;
  int txn_calls = 64;          // route calls one recovery-2 transaction may make (its whole rip-up chain)
  // partial_ripup: a failed net may first go through others, which lose only the metal in its way and are joined again. Where
  // tile edges of the global route are full (gcell_repair), others move to freer ones in it first.
  bool partial_ripup = false;
  int recover_calls = 512;     // route calls all the repairs of one failed net may make in a pass
  double recover_expand = 8;   // and search expansions: this many times the per-call budget (0: no limit)
  double recover_total = 0.5;  // all the transactions: this many net budgets (recover_expand) per net left (0: no limit)
  // recover_expansion_ratio: all repair passes together may expand this many times
  // the search states pass 0 expanded, a deterministic count (0: no limit).
  double recover_expansion_ratio = 0;
  // The recovery tail. recover_expansion_after_retry: recover_expansion_ratio is measured
  // against pass 0 plus pass 1 (the retry pass, never capped) and limits the passes after pass 1 only (0: pass 0 alone,
  // all repair passes). post_atomic_stop: a non-transactional repair pass ends, and the passes with it, as soon as its
  // routed count is this many nets below its start (0: never). Check between rip-up chains,
  // or at every queued repair in a short_search recovery_only run.
  int recover_expansion_after_retry = 0;
  int post_atomic_stop = 0;
  int post_atomic_terminals = 0;  // hand a stalled best pass to pin-window repair if its open terminals fit
  // Verification repair rounds (0: off). Retry signals with missing wires or reroute those named by geometry or
  // connectivity findings. Require fewer findings with no increase in geometry violations or new opens.
  int verify_repair = 0;
  // Post-route via reduction (Router::via_reduce): small routed signal nets with many vias per pin are routed again one
  // at a time against every other net, with vias priced via_reduce_cost times higher. A new route stays only with fewer
  // vias and at most via_reduce_wire (plain) via costs of added wire per removed via (none on a net whose pin slack is
  // below via_reduce_slack_ps); else the old route goes back exactly. Clock, fixed (PCRS) and adopted nets are never
  // touched. With the verify, the pass is undone when the verify's geometry findings grow. via_reduce: passes, 0 off
  // (2 by default since 2026-12-10, owner: about 2% fewer vias on rocket, wire and findings level or lower).
  int via_reduce = 2;
  double via_reduce_cost = 2;
  double via_reduce_wire = 1;
  double via_reduce_min_vias = 2;  // candidates have at least this many vias per pin
  int via_reduce_max_pins = 10;    // and at most this many pins
  double via_reduce_work = 0.1;    // search expansions of all passes, in multiples of the route's (0: no limit)
  double via_reduce_slack_ps = 0;
  // The clock stage: only the clock nets are routed and only the cells on them take
  // their sites; every other cell stays where it was. The flow then fixes those cells and wires for the routes after.
  bool clock_stage = false;
  // The placer's macro halo in DBU (x, y): no cell of a row takes a site within this distance of a macro body (the
  // placer's legality rule; physical-only cells already there stay). 0: the router closes the macro bodies only.
  int macro_halo_x = 0, macro_halo_y = 0;
  gcell::Macro_halos macro_halos;  // automatic, oriented macro clearance for clock siting
  // Gcell hints from the global router (B4). gcell_hints: a hints file for a standalone route (the flow passes them in
  // memory). gcell_bind: route-first searches a net only in its gcells (widened by gcell_margin) and sites a cell only
  // in its gcell (widened by gcell_cell_margin); a net whose global route is over an edge's limit is bound only with
  // gcell_bind_overflow. gcell_report: the failures route-first left, per gcell and kind (TSV).
  std::string gcell_hints, gcell_report;
  bool gcell_repair = false;
  bool gcell_bind = false, gcell_bind_overflow = false;
  int gcell_margin = 1, gcell_cell_margin = 1;
  int keep_every = 0;  // With keep_best, repair-pass route calls between in-pass checkpoints. Zero disables them.
  int ladder = 0;      // route-first search attempts per connection (0: all 12); the final passes use all
  // SAT window repair in the final passes (sat_window_repair): at most this many nets per window, failing one included
  // (0: off), candidate routes per net, and the window's half size in row heights.
  int sat_repair = 0, sat_cands = 6, sat_window = 3;
  double sat_left = 0.005;  // SAT windows only in a pass starting with <= max(50, sat_left x nets) leftovers
  // SAT group routing in route-first (sat_group_route): up to this many unrouted small nets sharing a cell (0: off).
  int sat_group = 0;
  int wide_rip = 4;  // the repair passes rip up to this many times rip_width nets for a failed pin
  // Tile-bin width for choosing a row by free length, and row assignment order (0 index, 1 left to right, 2 nearest a row first).
  int plan_bin = 1, plan_order = 0;
  bool abacus = false;  // opt in to aiming at each cell's Abacus position in its planned segment
  // Joint site choice (route-first): a cell settles for the net that first needs it, at the site of its planned room
  // within joint_reach sites of its aim that costs least: displacement + the half perimeter of each of its nets times
  // joint_crit for a critical net (the anchor share: worst slack) or joint_wl for any other (times joint_this for the
  // net being routed) + the crowding of the tile. 0: the nearest feasible site, as before.
  int joint = 1;
  int joint_reach = 8;
  double joint_wl = 0, joint_crit = 4, joint_this = 1;  // joint_wl 0: only critical nets pull a cell off its aim
  // the search radius in rows around the wish, and the cost of a straight connection (sites gained) and of a pin left
  // with fewer than two usable landings (sites per missing landing)
  int joint_rows = 2;
  // joint_access 0: no pattern penalties to start with (user 2026-11-29): find the patterns behind failures, then
  // penalize those. joint_room: cost per unit of row length a tile is short of for its waiting cells.
  double joint_align = 4, joint_access = 0, joint_room = 1;
  // First repair passes retry failed nets with the full search and preserve routed nets. Zero disables these passes.
  int retry_passes = 1;
  // net topology the connections follow: 1 timing_steiner_topology (Prim-Dijkstra alpha 0.3, shared edges), 2 FLUTE,
  // 0 the pin-to-pin Prim-Dijkstra spanning tree (no Steiner points: sinks could run side by side toward one pin)
  int steiner = 1;
  int steiner_min_pitches = 3;  // a Steiner point closer than this to a pin of its net is skipped
  int steiner_max_pins = 64;    // larger nets keep the spanning-tree order (the tree's cost grows fast with pins)
  // Stop ripping other nets after this many consecutive failures at the same pin for the same reason. Zero disables the limit.
  int hopeless_repeats = 0;
  // connections spanning at least this many router tiles first search inside a corridor: the cheapest tile path by
  // tile utilization (corridor_cong per unit of utilization over 0.7), widened by corridor_width tiles. 0: off.
  int corridor_tiles = 0, corridor_width = 1;
  double corridor_cong = 4;
  int victim_calls = 1;   // plain route calls a ripped victim still gets after the repair budget is spent
  int keep_patience = 0;  // final passes that may lose nets before keep_best restores the best state
  int joint_retry = 2;    // a net that fails moves a cell it settled to its next best site up to this many times
  // Cells with metal above the pin layer can take their sites before routing.
  // 1 in cell order, 2 in net order (the first net in route order that uses a cell chooses its site), 0 when a net
  // first needs them (the base: legalize while routing).
  int upfront_upper = 0;
  // Wires on the two lowest routed layers that cross a landing of another net's unrouted pin pay pin_guard pitches times
  // the landing's weight: 1 / the landings the pin has left, so the last landing of a pin costs the most (0: off).
  double pin_guard = 0;
  double pin_guard_power = 1;
  double pin_guard_span_tracks = 0;       // nets with a wider pin box (tracks, half perimeter) do not pay the guard; 0: every net  // a landing
                                   // weighs 1 / free^power: 2 puts the cost on pins down to their last landings
  double stop_frac = 0;            // stop routing new nets once this fraction of them has wires; the rest stays unrouted
  bool layer_costs_given = false;  // m2_cost or m3_cost came from the caller: the stack does not change them
  double pin_cost = 0;             // extra M2/M3 wire cost over pin-dense tiles: factor 1 + pin_cost * (pins / pin_tile - 1)
  double pin_footprint_per_site = 0;        // with prelegal: signal pins per placement site of row a floating cell may show; 0 is off
  double spread = 0;               // with prelegal: fill of a tile's free rows above which the cells' wished places spread out; 0 is off
  int spread_rounds = 60;
  int pin_tile = 27;  // Pins in a congestion gcell above which the extra cost starts.
  // A bound on detours. detour_max: a connection's path may be at most this many
  // times its reference length, the larger of its guide way (the global route's walk between its ends, with gcell
  // hints) and the distance between its ends, plus one gcell (or 16 pitches without hints); a longer path is a failure
  // of the connection ("detour") like the others, so every pass and every transaction is judged with it. 0: off.
  // detour_slack_ps: a net whose pre-route slack is below this many ps gets half the excess (1 + (detour_max - 1) / 2).
  double detour_max = 0, detour_slack_ps = 0;
  // After this many attempts hit the detour bound, waive it during post-retry repair. Zero keeps the bound on every attempt.
  int detour_waive_after = 0;
  // Search budget of long nets. budget_retry_mult: a
  // connection whose search ended on its budget gets this many times the budget on its next attempts (deterministic; 1
  // or less: as before). guide_heur: a bound connection's heuristic is the larger of the distance to its aim and the distance along
  // its global route's gcells (less two gcells, a guided search whose bound can be off by part of a gcell per turn).
  double budget_retry_mult = 1;
  bool guide_heur = false;
  // A search that expands fewer stops: what is left of a connection is estimated with the price of the cheapest wire along x and
  // along y, not with the cheapest of all, and its later attempts get budget_retry_mult times the budget of the first one (12,000
  // expansions and one for every two stops of its length), not max_expand.
  bool short_search = false;
  // search_closed: a state whose moves were expanded is not opened again by a cheaper arrival (weighted A* without
  // reopening keeps its weight as the bound). leftover_tube widens a guided repair by this many gcells. Live reservations
  // bind the first repair of a net to its guide, with zero selecting the normal margin; after it fails, the net may leave
  // the guide within the edge capacities. Without a ledger, zero skips the guided attempt.
  bool search_closed = false;
  int leftover_tube = 0;
  // seed: salt of the tie order of the main net order; nets whose order key ties keep their input order
  // with 0 (today's result) and a hashed order of (net index, seed) otherwise.
  uint32_t seed = 0;
  // Elastic route and legalize: in route-first, a net that failed on a pin of a
  // settled cell moves that cell (or the cell at the other end of the failed connection) up to elastic sites along its
  // row or one row up or down inside its gcell, its own nets ripped and routed again, as a transaction kept only when
  // the failed net routes and no net is lost; elastic_moves sites at most per failed net. 0: off.
  int elastic = 0;
  int elastic_moves = 4;
  // legalize_frame: every floating cell takes a site, all at once and row by row (row_seats.hpp), and the run ends there: no wire is routed.
  // Here macro_halo keeps cells out of the margins that placement did not put there. With open_margins they are room like any other
  // (gcell::Hints::open_margins).
  bool legalize_only = false;
  bool open_margins = false;
};

// A pin's slack as the placer measured it: "instance:pin" or a port name, picoseconds.
struct Pin_slack {
  std::string pin;
  double slack_ps = 0;
  std::optional<double> hold_slack_ps;
};

// The outward bar a macro pin on the macro's edge was given (DBU): the pin's label, its layer, the low edge of the pin
// across the layer, the low end of the pin along it, and the whole bar along it.
struct Edge_stub {
  std::string pin, layer;
  int64_t across = 0, pin_lo = 0, lo = 0, hi = 0;
};
// An output of a library cell: the resistance through which it charges its net.
struct Cell_drive {
  std::string macro, pin;
  double ohm = 0;
};
struct Frame {
  std::string input_def;
  std::string output_def;
  std::vector<std::string> lefs;
  // The handoff inside one command (synth.route): the placer's frame and pin slacks in memory. With a floorplan,
  // input_def is not read; with pin slacks, Settings::timing is not read. A file is the interface for a DEF from
  // another tool only.
  std::shared_ptr<const physical::Floorplan> floorplan;
  std::shared_ptr<const gcell::Hints> gcell_hints;  // the global router's gcell decisions, or null
  std::vector<Pin_slack> pin_slack;
  // From the library, to price the wires of a net by the delay they give its driver. Without them the price depends on the wires alone.
  std::vector<Cell_drive> drives;
  double pin_ff = 0;  // capacitance of a typical input
  // The bars an earlier stage of this route (the clock stage) gave the macro edge pins. That stage routed its wires
  // around them, so this one takes them again as they were: fitted anew beside those wires, a bar can find no room.
  std::vector<Edge_stub> edge_stubs;
  // For an already routed frame. Each protected signal lists the less
  // critical neighbours the extractor found coupled to it. All other
  // signals and every cell keep their original geometry.
  std::map<std::string, std::set<std::string>> coupling_neighbors;
};

// Where a routed net's wires meet its pins: the label ("instance:pin", or the terminal name), the metal of the landing
// and its position in DBU. For the post-route RC extraction (pass/place/routed_rc.hpp).
struct Pin_access {
  std::string pin, layer;
  int64_t x = 0, y = 0;
};
struct Net_access {
  std::string net;
  std::vector<Pin_access> pins;
};
// One verify finding (--verify): its kind, layer, the nets it involves (space separated; "fixed" for special or cell
// metal) and its box in DBU. The verify reads the whole written DEF: a run that routes a subset (--only) is checked
// against every other net's metal and every cell's obstructions, not only against itself.
struct Verify_finding {
  std::string kind, layer, nets;
  int64_t xl = 0, yl = 0, xh = 0, yh = 0;
};
struct Blocked_pin {
  std::string net, instance, pin;
  int x, y;
  int64_t expansions = 0;
};
struct Outcome {
  std::string stats;
  std::map<std::string, int64_t> findings;
  std::vector<Net_access> access;               // routed nets whose every landing is a plain via or a pin on a routed layer
  std::vector<Verify_finding> verify_findings;  // every finding of the verify, when it ran
  std::vector<Blocked_pin> blocked_pins;
  std::vector<Edge_stub> edge_stubs;  // the bars this run gave the macro edge pins
  // The gcell (DBU) where most searches gave up, and the nets that needed them. None without gcell hints.
  struct Hard_gcell {
    int64_t xl = 0, yl = 0, xh = 0, yh = 0;
    std::set<std::string> nets;
  };
  std::optional<Hard_gcell> hard_gcell;
  // The clock pass freezes the selected sites and wires for the signal pass.
  int64_t unsited_clock_cells = 0;
  int64_t unrouted_clock_nets = 0;
  int64_t coupling_attempts = 0;
  std::set<std::string> coupling_changed;
};

// Settings::watchdog_s fired: a livelock guard, never a result. The message names the stage and the counters.
struct Watchdog_error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

Settings parse_settings(const std::vector<std::string>& args);
// Diagnose a reduced fanout group on a private frame. Returns search work and failed
// terminals only. No routed geometry from the probe can reach the delivered layout.
int64_t probe_route_pins(const Frame&, const Settings&, std::vector<Blocked_pin>&);
// The routed DEF a route_frame call delivered, for a caller that reads that file later: take(path) gives what
// physical::read_def(path) gives, from the text and the parse the router kept while the file still holds that text,
// else by reading the file. It gives up what it kept.
struct Delivered_def {
  std::string path;
  std::shared_ptr<const std::string> text;
  std::shared_ptr<physical::Floorplan> parse;  // the router's snapshot read of text, or null
  physical::Floorplan take(const std::string& file);
};
// When requested, return the written DEF parsed with the placement reader for downstream timing/repair.
Outcome route_frame(const Frame& frame, const Settings& settings, physical::Floorplan* routed = nullptr, Delivered_def* delivered = nullptr);

// The frame with a legal site for every cell (Settings::legalize_only), in memory, before any wire: a route of it without
// Settings::prelegal starts with these sites. A cell without room keeps its position (counted in the stats as legalize_only_unsettled).
// Returns the router's stats.
std::map<std::string, int64_t> legalize_frame(const Frame& frame, const Settings& settings, physical::Floorplan& legal);

// Read back existing wires and physical rules without starting a routing search.
Outcome verify_frame(const Frame& frame, const Settings& settings);

// Recheck successive wire choices written to one DEF with the same technology,
// tracks, rows and placement. Each call reads all geometry from the file.
std::function<Outcome()> fixed_route_verifier(const Frame& frame, const Settings& settings);

// Private process entry used by lhd's independently scheduled native workers.
int worker(int argc, char** argv);

}  // namespace livehd::routing
