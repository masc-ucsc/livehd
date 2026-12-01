// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "pass/place/gcell_hints.hpp"

namespace livehd::physical {
struct Floorplan;
}

namespace livehd::routing {

struct Settings {
  std::string report;
  bool        agent   = false;
  std::string order   = "short";
  double      m2_cost = 1.6, m3_cost = 1.1, via_cost = 40, hi_cost = 1.0, hmin = 1.0, hweight = 1.0, pd_alpha = 0.0;
  int         pd_min_pins = 4;
  int         margin      = 720;
  int64_t     max_expand  = 4000000;
  int         limit       = -1;
  int ripup = 0, rip_width = 4, explain = 0, shift = 0, shift_reach = 4, final_passes = 0, flop_reach = 0, shift_cap = 8, chain = 0;
  bool        verbose = false, aim_link = true;
  std::string trace, timing, clock_nets, verify_report, only, reserve_cells;
  std::string swaps;     // with diagnose: "MACRO PIN PIN" input pairs that may trade nets; the diagnosis measures only that
  std::string diagnose;  // TSV: for each net left unrouted, what would have routed it (retry, rip-up, a cell move)
  std::string anim;  // JSON-lines animation log of the run (cells, wires, rip-ups, failures), for a viewer
  bool        prelegal = false, tile_move = false, reserve = false, verify = false;
  bool        access_patterns = false;  // reserve joint M2/M3 escapes on shared-track cells up front and on settle
  bool        complex_first   = false;  // route multi-sink nets on shared-track cells ahead of ordinary data nets
  // Nets with this many hard pins (input pins no taller than one track of the first routed layer), and nets whose
  // global route needed the maze (gcell hints), are routed ahead of the other data nets. 0: no such priority.
  int         hard_first      = 0;
  double      cell_cost       = 0;      // extra M2/M3 wire cost over shared-track cells whose pins are not yet routed
  double      anchor_frac     = 0;
  double      time_limit      = 0;  // CPU seconds for the routing loop; 0 is no limit
  double      long_frac       = 0;  // share of the data nets, by box, routed ahead of the others
  double      space_frac      = 0;  // worst-slack share of the nets whose long wires keep the next tracks empty
  int         space_min_len = 5000, space_min_layer = 1;
  double      crit_frac     = 0;
  // Negotiated rip-up: a net that fails is routed dry with the nets that may be ripped left out, and the nets its
  // path crosses are ripped and routed again after it. The value is the most nets one such attempt may rip; 0 is off.
  int         negotiate     = 0;
  int         pocket_rip    = 0;
  // Negotiated repair (with negotiate): in the dry route, crossing another net's wire is allowed at a price of
  // neg_cross pitches times the final pass number times (1 + the history of that place); a place crossed by a net that
  // then ripped its owner adds one to its history. 0: crossing is free (the first version).
  double      neg_cross     = 0;
  double      hist_cost     = 0;  // pitches a wire pays per time a stop closed a pin's region off (0: off)  // a closed-off pin rips up to this many nets whose metal bounds its region, on any layer
  bool        negotiate_final = false;  // negotiated rip-up only in the final passes (the maze phase), not route-first
  // Route-first gets at most this share of time_limit; the nets it has not reached go to the final passes, which have
  // the rest (0: route-first runs until its queue is empty or time runs out).
  double      first_frac    = 0;
  // Deterministic budgets (the time limit only guards against bugs): route-first stops after retry_frac x nets repeated
  // route calls and hands what is left to the final passes, which stop after repair_retries x the nets handed to them.
  // 0: no budget.
  // A connection whose reachable region has fewer states than this (a breadth-first flood, cheap) and none on the
  // target is given up before the expensive retries.
  int         pocket_limit   = 512;
  // Route-first alignment of nearly straight two-pin nets (align_two_pin): angle from the axis in degrees, how far the
  // moving cell may go, and the pin distance below which the two cells are put side by side.
  bool        align_two      = false;
  double      align_angle    = 15, align_reach_um = 3, align_short_um = 1;  // reach and short in row heights
  // Keep an upper layer whose via pad claims the next track below (sky130 met5: lower resistance for long wires).
  bool        upper_wide_pads = false;
  // With upper_wide_pads: cost factor of the via above a wide-pad layer (its pad blocks the tracks beside it) and the
  // wire cost of the layer above it (0: the thick-layer cost). 0 keeps both unchanged.
  double      wide_via_cost = 0, wide_layer_cost = 0;
  // Pin reservation where via pads are wider than the wire (sky130, todo/livehd/3p-pnrflow.html 0.3): a one-track input
  // pin holds its pad, the first-layer piece to a via up over it or one second-layer track to either side, and a stub
  // there, and the pin guard covers those tracks; false holds the pad alone.
  bool        reserve_m2_exit = false;
  // Pin access on pin-layer bars (sky130 li1, todo/livehd/3p-pnrflow.html 0.3): access_ends gives every pin of a cell
  // with two or more pins on shared first-layer tracks the covered landings at the left end, centre and right end of
  // its bars from the start (not only after the pin itself failed), so the joint escape of the cell picks landings
  // that leave the neighbours their way up; access_ripped gives them to the pins of the failed pin's cell whose nets a
  // pocket or access repair rips, so a ripped neighbour can slide to the far end of its bar.
  bool        access_ends     = false;
  bool        access_ripped   = false;
  double      retry_frac     = 0;
  double      repair_retries = 0;
  double      repair_floor   = 0;  // the final passes may always use this many retries per net of the design
  // The router state is kept after route-first and after every final pass that routes more nets; a pass that routes no
  // more ends the final passes, and the run ends on the kept state. Repairs rip nets that may not come back, so the
  // final passes cannot lose what route-first had (0: off).
  int         keep_best      = 1;
  // No route-first: every net starts in the repair passes (the test of the recovery router on a legal placement).
  bool        recovery_only  = false;
  // Wires already in the input DEF are routes of their nets that the repair passes may rip and route again (not
  // fixed metal): the recovery of a routed DEF (lhd route on routed.def with recovery_only).
  bool        adopt          = false;
  // Recovery 2 repairs are transactions (Router::recover_atomic): each repair rips and moves, then routes the failed net
  // and every net it ripped at once; it stays only when more nets are routed than before, else it is undone exactly.
  // No repair pass can lose a net. recover_moves: free sites tried for the failed pin's cell; recover_victims: the most
  // nets one negotiated repair may rip.
  bool        atomic         = true;
  int         recover_moves  = 6, recover_victims = 8;
  int         txn_calls      = 64;   // route calls one recovery-2 transaction may make (its whole rip-up chain)
  int         recover_calls  = 512;  // route calls all the repairs of one failed net may make in a pass
  double      recover_expand = 8;    // and search expansions: this many times the per-call budget (0: no limit)
  double      recover_total  = 0.5;  // all the transactions: this many net budgets (recover_expand) per net left (0: no limit)
  // Recovery giving up early (todo/livehd/3p-pnrflow.html, 0.7). recover_hopeless_cross: a no-path or budget failure whose
  // cheapest crossing route goes through more than recover_victims routed nets is hopeless for the rest of the run.
  // post_atomic_left: when the transactions end with more than this many nets open, the passes end instead of falling
  // back to the queue of rip-ups (0: never). recover_expansion_ratio: all repair passes together may expand this many
  // times the search states pass 0 expanded, a deterministic count (0: no limit).
  bool        recover_hopeless_cross = false;
  int         post_atomic_left       = 0;
  double      recover_expansion_ratio = 0;
  // The recovery tail (3p-pnrflow, Sky130 recovery). recover_expansion_after_retry: recover_expansion_ratio is measured
  // against pass 0 plus pass 1 (the retry pass, never capped) and limits the passes after pass 1 only (0: pass 0 alone,
  // all repair passes). post_atomic_stop: a non-transactional repair pass ends, and the passes with it, as soon as its
  // routed count, checked between rip-up chains, is this many nets below its start (0: never). recover_atomic_dry: the
  // transactions end after this many in a row gained nothing (0: never).
  int         recover_expansion_after_retry = 0;
  int         post_atomic_stop              = 0;
  int         recover_atomic_dry            = 0;
  // The clock stage (todo/livehd/3p-pnrflow.html, B3): only the clock nets are routed and only the cells on them take
  // their sites; every other cell stays where it was. The flow then fixes those cells and wires for the routes after.
  bool        clock_stage    = false;
  // Wave 1 (todo/livehd/3p-pnrflow.html, 2.3): with clock_stage, this fraction of the data nets with a pre-route slack,
  // worst first, is routed with the clock instead of held; the cells on them take their sites (0: the clock alone).
  double      crit_slice_frac               = 0;
  // The placer's macro halo in DBU (x, y): no cell of a row takes a site within this distance of a macro body (the
  // placer's legality rule; physical-only cells already there stay). 0: the router closes the macro bodies only.
  int         macro_halo_x   = 0, macro_halo_y = 0;
  // Gcell hints from the global router (B4). gcell_hints: a hints file for a standalone route (the flow passes them in
  // memory). gcell_bind: route-first searches a net only in its gcells (widened by gcell_margin) and sites a cell only
  // in its gcell (widened by gcell_cell_margin); a net whose global route is over an edge's limit is bound only with
  // gcell_bind_overflow. gcell_report: the failures route-first left, per gcell and kind (TSV).
  std::string gcell_hints, gcell_report;
  bool        gcell_bind = false, gcell_bind_overflow = false;
  int         gcell_margin = 1, gcell_cell_margin = 1;
  // gcell_margin_fallback: a bound cell whose own gcell (widened by gcell_cell_margin) has no legal site tries again
  // widened to one gcell, instead of failing its net "no-site" (todo/livehd/3p-pnrflow.html, 0.4). false: as before.
  bool        gcell_margin_fallback = false;
  // Span-based layer pricing (todo/livehd/3p-pnrflow.html, 0.2): a connection whose two ends are at least span_um apart
  // (or span_gcells gcells, with gcell hints; either one) pays span_m1 times the wire cost on the first routed layer and
  // span_m2 times on the second, except within span_near rows of either end: long runs go up, short hops keep the pin
  // layers. Both thresholds 0: off, the pricing as before. The factors only raise a cost, so the A* bound holds.
  double      span_um = 0, span_gcells = 0, span_m1 = 3, span_m2 = 4, span_near = 2;
  // joint_access_m2: sites per met2 exit missing below two, for each one-track input pin of the cell at the trial
  // site (an exit: a free via up from a usable landing, within the escape window). 0: off.
  double      joint_access_m2 = 0;
  // Layer bands (todo/livehd/3p-pnrflow.html 2.1): with gcell hints from a layered global route, a bound net's wire step
  // on a layer outside the band of its tree's edge in that gcell and direction (the two lowest layers of the global
  // router's stack for short hops, the others for trunks) costs gcell_band_cost times, except within span_near rows of
  // the connection's ends. A cost only (the A* bound holds). false: as before.
  bool        gcell_bands     = false;
  double      gcell_band_cost = 1.5;
  // Panel tracks (todo/livehd/3p-pnrflow.html stage 2): with gcell hints that carry a panel track assignment
  // (place.legroute.panel), a bound net's wire step in a gcell of one of its runs of at least panel_min_gcells gcells,
  // in the run's direction, off the run's (layer, track) by more than panel_slack tracks, costs panel_cost times, except
  // within span_near rows of the connection's ends. A cost only (the A* bound holds). 1: off, as before.
  double      panel_cost       = 1;
  int         panel_min_gcells = 3;
  int         panel_slack      = 0;
  int         keep_every     = 0;  // with keep_best: repair-pass route calls between in-pass checkpoints (0: none; 256 undid
                                     // productive rip-up chains: Sky130HD NVDLA partition_a 0 -> 7 unrouted)
  int         ladder         = 0;  // route-first search attempts per connection (0: all 12); the final passes use all
  // SAT window repair in the final passes (sat_window_repair): at most this many nets per window, failing one included
  // (0: off), candidate routes per net, and the window's half size in row heights.
  int         sat_repair     = 0, sat_cands = 6, sat_window = 3;
  double      sat_left       = 0.005;  // SAT windows only in a pass starting with <= max(50, sat_left x nets) leftovers
  // SAT group routing in route-first (sat_group_route): up to this many unrouted small nets sharing a cell (0: off).
  int         sat_group      = 0;
  int         wide_rip       = 4;  // the repair passes rip up to this many times rip_width nets for a failed pin
  // Row plan: the width in routing tiles of the bins whose free length chooses a cell's row (6 sent Sky130HD sha3 cells
  // 4.75 um from their wish on average, 1 sends them 1.5 um: 677 -> 533 unrouted, ASAP7 sha3 routes in half the time),
  // and the order cells take rows in (0 index, 1 left to right, 2 nearest a row first; no measured difference).
  int         plan_bin       = 1, plan_order = 0;
  bool        abacus         = true;  // settle() aims at each cell's Abacus position in its planned segment
  // Joint site choice (route-first): a cell settles for the net that first needs it, at the site of its planned room
  // within joint_reach sites of its aim that costs least: displacement + the half perimeter of each of its nets times
  // joint_crit for a critical net (the anchor share: worst slack) or joint_wl for any other (times joint_this for the
  // net being routed) + the crowding of the tile. 0: the nearest feasible site, as before.
  // The base (user, 2026-11-29): legalize while routing, with cell repulsion in GP. Measured before it became the base:
  // sky130 worse with lazy settle, ASAP7 within 0.3%; the options around it are iterated from here.
  int         joint          = 1;
  int         joint_reach    = 8;
  double      joint_wl       = 0, joint_crit = 4, joint_this = 1;  // joint_wl 0: only critical nets pull a cell off its aim
  // the search radius in rows around the wish, and the cost of a straight connection (sites gained) and of a pin left
  // with fewer than two usable landings (sites per missing landing)
  int         joint_rows     = 2;  // 1: route only on one placement Sky130 sha3 115 against 137, liteeth 57 against 63; full flow 136 against 130 and 55 = 55, so 2 stays
  // joint_access 0: no pattern penalties to start with (user 2026-11-29): find the patterns behind failures, then
  // penalize those. joint_room: cost per unit of row length a tile is short of for its waiting cells.
  double      joint_align    = 4, joint_access = 0, joint_room = 1;
  // first repair passes that only retry the failed nets (full search, no rip-up, no cell moves): they cannot lose a
  // routed net (sky130 sha3 553 -> 436, liteeth 458 -> 325 unrouted). 0: off.
  int         retry_passes   = 1;
  // net topology the connections follow: 1 timing_steiner_topology (Prim-Dijkstra alpha 0.3, shared edges), 2 FLUTE,
  // 0 the pin-to-pin Prim-Dijkstra spanning tree (no Steiner points: sinks could run side by side toward one pin)
  int         steiner        = 1;
  int         steiner_min_pitches = 3;  // a Steiner point closer than this to a pin of its net is skipped
  int         steiner_max_pins = 64;  // larger nets keep the spanning-tree order (the tree's cost grows fast with pins)
  // recovery 2: a net whose failure (pin and reason) repeats this many times in a row is hopeless and stops ripping
  // other nets (sky130 NVDLA a: one pocket-blocked pin cost recovery 2 170 s of rip-up churn). 0: never.
  int         hopeless_repeats = 0;  // 3 cost nets (sky130 NVDLA a 5 vs 1 unrouted): off until tuned
  // connections spanning at least this many router tiles first search inside a corridor: the cheapest tile path by
  // tile utilization (corridor_cong per unit of utilization over 0.7), widened by corridor_width tiles. 0: off.
  int         corridor_tiles = 0, corridor_width = 1;
  double      corridor_cong  = 4;
  int         victim_calls   = 1;  // plain route calls a ripped victim still gets after the repair budget is spent
  int         keep_patience  = 0;  // final passes that may lose nets before keep_best restores the best state
  int         joint_retry    = 2;  // a net that fails moves a cell it settled to its next best site up to this many times
  // Cells with metal above the pin layer (sky130: every cell, met1 over li1 pins) take their sites before routing:
  // 1 in cell order, 2 in net order (the first net in route order that uses a cell chooses its site), 0 when a net
  // first needs them (the base: legalize while routing).
  int         upfront_upper  = 0;
  // Wires on the two lowest routed layers that cross a landing of another net's unrouted pin pay pin_guard pitches times
  // the landing's weight: 1 / the landings the pin has left, so the last landing of a pin costs the most (0: off).
  double      pin_guard     = 0;
  double      pin_guard_power = 1;
  double      pin_guard_span  = 0;  // nets with a wider pin box (um, half perimeter) do not pay the guard; 0: every net  // a landing weighs 1 / free^power: 2 puts the cost on pins down to their last landings
  double      stop_frac     = 0;  // stop routing new nets once this fraction of them has wires; the rest stays unrouted
  bool        layer_costs_given = false;  // m2_cost or m3_cost came from the caller: the stack does not change them
  double      pin_cost      = 0;  // extra M2/M3 wire cost over pin-dense tiles: factor 1 + pin_cost * (pins / pin_tile - 1)
  double      pin_footprint = 0;  // with prelegal: signal pins per um2 of row a floating cell may show; 0 is off
  double      spread = 0;  // with prelegal: fill of a tile's free rows above which the cells' wished places spread out; 0 is off
  int         spread_rounds = 60;
  int         pin_tile      = 27;  // pins in a 32-track tile above which the extra cost starts (20 pins per um2 on ASAP7)
  // Search budget of long nets (todo/livehd/3p-pnrflow.html, Sky130 liteeth budget leftovers). search_eps: a state's new
  // arrival replaces the kept one only when it is cheaper by more than this many cost units (0: any cheaper arrival, as
  // before; sums of float costs in another order differ by a rounding step and re-expand whole regions).
  // budget_retry_mult: a connection whose search ended on its budget gets this many times the budget on its next
  // attempts (deterministic; 1 or less: as before). long_hweight: the heuristic weight from the first attempt of a
  // connection whose ends are at least long_span_um apart (a weighted search, not an A* bound; 0: off).
  // guide_heur: a bound connection's heuristic is the larger of the distance to its aim and the distance along its
  // global route's gcells (less two gcells, a guided search whose bound can be off by part of a gcell per turn).
  double      search_eps        = 0;
  double      budget_retry_mult = 1;
  double      long_hweight = 0, long_span_um = 200;
  bool        guide_heur    = false;
  // search_closed: a state whose moves were expanded is not opened again by a cheaper arrival (weighted A* without
  // reopening keeps its weight as the bound). leftover_tube: in the repair passes a net with gcell hints first searches
  // inside its gcells widened by this many (with guide_heur, guided along them) before the unbound windows (0: off).
  bool        search_closed = false;
  int         leftover_tube = 0;
  // Elastic route and legalize (todo/livehd/3p-pnrflow.html 2.5): in route-first, a net that failed on a pin of a
  // settled cell moves that cell (or the cell at the other end of the failed connection) up to elastic sites along its
  // row or one row up or down inside its gcell, its own nets ripped and routed again, as a transaction kept only when
  // the failed net routes and no net is lost; elastic_moves sites at most per failed net. 0: off.
  int         elastic       = 0;
  int         elastic_moves = 4;
  // Surgical repair of the leftovers (todo/livehd/3p-pnrflow.html 2.6), after the repair passes, each step a
  // transaction (kept only when more nets are routed, so no net is lost). pin_swap: a failed input pin trades nets with
  // an equivalent input of its cell (Frame::swap_pairs or the swaps file); 1: one pass over the leftovers, 2: also as the
  // first repair of each recovery-2 transaction series; 0: off. patch: transactions per leftover net for the local
  // patch (move a row neighbour away, move the failed cell up to two rows and patch sites, spill a non-critical cell
  // near the pin to a free site of the least used nearby tile, rip the nets of the pin's tile, rip up to 12 crossed
  // nets); 0: off.
  int         pin_swap = 0;
  int         patch    = 0;
};

// A pin's slack as the placer measured it: "instance:pin" or a port name, picoseconds.
struct Pin_slack {
  std::string pin;
  double      slack_ps = 0;
};

struct Frame {
  std::string              input_def;
  std::string              output_def;
  std::vector<std::string> lefs;
  // The handoff inside one command (synth.route): the placer's frame and pin slacks in memory. With a floorplan,
  // input_def is not read; with pin slacks, Settings::timing is not read. A file is the interface for a DEF from
  // another tool only.
  std::shared_ptr<const physical::Floorplan> floorplan;
  std::shared_ptr<const gcell::Hints>        gcell_hints;  // the global router's gcell decisions, or null
  std::vector<Pin_slack>                     pin_slack;
  // Input pins of a master that may trade nets (master, pin, pin), proven by the Liberty function (Settings::pin_swap).
  std::vector<std::array<std::string, 3>>    swap_pairs;
};

// Where a routed net's wires meet its pins: the label ("instance:pin", or the terminal name), the metal of the landing
// and its position in DBU. For the post-route RC extraction (pass/place/routed_rc.hpp).
struct Pin_access {
  std::string pin, layer;
  int64_t     x = 0, y = 0;
};
struct Net_access {
  std::string             net;
  std::vector<Pin_access> pins;
};
// One verify finding (--verify): its kind, layer, the nets it involves (space separated; "fixed" for special or cell
// metal) and its box in DBU. The verify reads the whole written DEF: a run that routes a subset (--only) is checked
// against every other net's metal and every cell's obstructions, not only against itself.
struct Verify_finding {
  std::string kind, layer, nets;
  int64_t     xl = 0, yl = 0, xh = 0, yh = 0;
};
// A committed pin swap (Settings::pin_swap): the nets on pin_a and pin_b of the instance traded places; the written
// DEF has them, the caller applies them to its netlist in order.
struct Pin_swap {
  std::string instance, pin_a, pin_b;
};
struct Outcome {
  std::string                    stats;
  std::map<std::string, int64_t> findings;
  std::vector<Net_access>        access;  // routed nets whose every landing is a plain via or a pin on a routed layer
  std::vector<Verify_finding>    verify_findings;  // every finding of the verify, when it ran
  std::vector<Pin_swap>          swaps;            // committed pin swaps, in order (Settings::pin_swap)
};

Settings parse_settings(const std::vector<std::string>& args);
Outcome  route_frame(const Frame& frame, const Settings& settings);

// Read back existing wires and physical rules without starting a routing search.
Outcome verify_frame(const Frame& frame, const Settings& settings);

// Private process entry used by lhd's independently scheduled native workers.
int worker(int argc, char** argv);

}  // namespace livehd::routing
