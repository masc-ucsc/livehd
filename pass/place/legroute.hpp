// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <utility>
#include <vector>

#include "gcell_hints.hpp"
#include "core/timing_feedback.hpp"
#include "inou/lefdef/physical.hpp"
#include "inou/lefdef/tech_profile.hpp"

namespace livehd::placement {
// legroute: the routability step at the end of placement (todo/livehd/2r-route.html). What exists today is its
// minimal core: a tile grid with per-layer track capacity, a clock charge, a negotiated global router with optional
// FastRoute pattern seeds, and congestion maps. legroute_plan() routes one placement on that grid and reports what
// does not fit; the caller (place.cpp) alternates it with cell inflation and resumed global placement, keeps the best
// measured round and hands the result to the regular terminal legalizer. Nothing here moves or legalizes a cell.
struct Legroute_options {
  // The share of an edge's tracks (the narrower tile's, per direction) the routed trees may take.
  double   capacity_share      = 1;
  // The gcell: tile_rows placement rows tall, tile_flops times the widest single-row flop wide (and never narrower than
  // the widest movable cell). A larger gcell gives the detailed router more room around a bound route and cell site,
  // and makes every global route faster; it also hides congestion inside the gcell.
  unsigned tile_rows = 4, tile_flops = 2;  // 4 x 2: user 2026-11-30 (faster, more room for the bound router)
  // Pin-aware capacity (todo/livehd/3p-pnrflow.html, B2): a connected standard-cell pin takes room on the two lowest
  // routed layers of its gcell, a landing with a stub of pin_stub pitches of the crossing layer on each, as a fraction
  // of a track across the gcell; pin_charge scales it (0: pins are free, as before). The nets that fail in the detailed
  // route on Sky130 end on pin-dense cells in pin-dense gcells; with the charge the global router keeps through routes
  // out of those gcells and the placement loop spreads them.
  double   pin_charge = 1;
  unsigned pin_stub   = 3;
  // Standard-cell metal on the routed layers (todo/livehd/3p-pnrflow.html, 0.2): the obstructions and signal-pin shapes
  // of CORE cells on a layer of the stack (Sky130HD flops: met1 runs of 4 to 6 um inside the cell) take the tracks
  // they cover over their length plus a pitch, as a share of a track across the gcell, times this factor. The power
  // rails are taken already; the via pads of Sky130HD (L1M1_PR 0.23 um, M1M2_PR 0.26 um across a 0.34 um met1 pitch)
  // leave the next track free, and their own track is in the pin stub above. 0: cell metal is free, as before.
  double   cell_metal_charge = 0;
  // The second counter of the gate: the nets whose tree no straight, L or Z route could make (the maze made it) count
  // against the placement beyond this share of the nets that cross a gcell edge. Negative: not counted. The runs that
  // route completely have 0 to 0.07% such nets, the two that do not have 2.2 and 2.3%.
  double   maze_gate_share = -1;
  // Hard pins per gcell. A hard pin is a connected input pin no taller than one track of the lowest routed layer: it
  // has one landing, and the nets left unrouted on Sky130 end on such pins (a gcell with 12 or more of them holds a
  // failure 16% of the time, one with 16 or more 43%, against 2 to 4% below 8). More than this many in a gcell count
  // against the placement, and the placement loop spreads that gcell. 12 (user, 2026-11-29: no better metric yet; 8
  // cost Sky130 sha3 334 unrouted nets against 182 without a limit). -1: half the lowest routed layer's tracks across
  // the gcell; 0: no limit. Given per area of a gcell 2 rows tall and 2 flops wide, and scaled to the gcell in use
  // (22 for 4 x 2): measured again on 4-row gcells, Sky130 sha3's failure rate jumps at 24 (20.6% of the gcells with
  // 20 to 23 hold a failure, 71% with 24 to 31), liteeth's at 32; 22 per 4-row gcell by user decision (2026-11-30).
  double   hard_pin_limit = 11;
  // Room for hard-pin cells (todo/livehd/3p-pnrflow.html, 0.5): a standard cell with three or more hard input pins
  // (hard_input_pins) counts this many extra sites in the gate's cell density, in global placement and in the plan
  // rounds' widening. The variant: a cell with one or two hard pins in a gcell holding at least hard_pin_pad_near of
  // the hard-pin limit counts hard_pin_pad_near_sites extra sites (gate and plan rounds). 0: no padding (default).
  unsigned hard_cell_pad = 0;
  double   hard_pin_pad_near = 0;
  unsigned hard_pin_pad_near_sites = 1;
  // Per-gcell limits of the gate (user 2026-11-30): cell area over the gcell's placeable area, and the pins of the
  // gcell per placeable site, split into internal pins (their net has every pin in this gcell) and external pins
  // (their net leaves it). Over a limit counts against the placement, and the placement loop spreads that gcell.
  // A pin limit of 0 means none; negative takes the technology's (Tech_profile::gcell_internal_pins / _external_pins,
  // set so that about 5% of the gcells of its benchmark placements reach them).
  double   cell_density_limit = 0.9;
  double   internal_pin_limit = -1, external_pin_limit = -1;
  // Soft local limits (todo/livehd/3p-pnrflow.html, "the gate comes first", G1, I-a): the per-gcell terms above (hard
  // pins, cell density, internal and external pins) stay measured and reported and still steer the loop's spreading,
  // but leave the residual that decides whether the plan passes (Legroute_plan_report::residual). false: they count.
  // local_soft_keep_hard: the hard pins still count (Sky130: the gcells with many hard pins hold the unrouted nets).
  bool     local_soft = false, local_soft_keep_hard = false;
  // Tracks per routing layer and tile kept out of the capacity. 0 for planning; the place.area=auto oracle keeps
  // the value it was calibrated with (area_fit.cpp).
  unsigned reserved_tracks     = 0;
  // The clock budget: a spine track per tile, a rib track every rib_tiles tile rows, and the estimated spine tree
  // of each clock net where it takes more.
  bool     clock_charge        = true;
  unsigned rib_tiles           = 4;
  double   crit_window_ps      = 200;  // nets this close to WNS route first (criticality 1 at WNS, 0 at WNS + window)
  // What the detailed router could not do, per gcell (todo/livehd/3p-pnrflow.html, B7): gcell index (row * cols + col)
  // and the tracks to take out of that gcell's capacity in both directions, so the next global route sends fewer nets
  // through it. From the router's gcell report (route/gcell_fail.tsv).
  std::vector<std::pair<int, int>> gcell_cuts;
  // Opt-in bounded FastRoute-derived L/Z seed for <=32 endpoints; failed patterns fall back to the native maze.
  bool     global_pattern      = false;
  unsigned global_margin       = 8;  // tiles around a net's bounding box the path search covers (grown when no path fits)
  // negotiation rounds of the router: the nets on an edge over its share reroute under a present-congestion cost
  // that doubles each round plus the edge's overuse history (PathFinder / FastRoute); 0: one pass, a full edge closed
  unsigned global_rounds       = 16;
  // Opt-in weighted A*: 1 preserves shortest-path ordering; >1 favors the goal over path cost. Large-fanout nets
  // retain Dijkstra. This changes no capacity or connectivity check.
  double   global_astar_weight = 1;
  int64_t  macro_halo_x_dbu = 0, macro_halo_y_dbu = 0;
  // Route on the pin-escape layer too (a profile's access.escape, e.g. ASAP7 M2), as FastRoute does from
  // MIN_ROUTING_LAYER: its tracks less the power rails count toward capacity. false keeps it out of the stack
  // (the place.area=auto oracle's calibration).
  bool     route_escape     = false;
  // One layer stack for both routers: leave out the top layers the detailed router leaves out (pass/route
  // derive_tech_stack: Sky130 met5, whose via puts a 1.18 um pad on met4 tracks 0.92 um apart), unless keep_unfit_top
  // (route.upper_wide_pads) lets the router use them. false counts every listed layer.
  bool     sync_route_stack = false;
  bool     keep_unfit_top   = false;
  // Per-layer global route (todo/livehd/3p-pnrflow.html 2.1): a capacity per routed layer on the one grid instead of
  // the H/V sums, and after each tree a layer per straight run of it (a tree dynamic program over the runs: edge use,
  // vias). The lowest routed layer, when it is the escape layer: no crossing capacity under five or more layers above it
  // (ASAP7 M2), else what is left after rails, cell metal, local nets and pin stubs, throttled by the gcell's hard pins,
  // and only for runs of at most layered_low_hops gcells (Sky130 met1). A via takes layered_via_pitches pitches of each
  // layer it passes; a via pad wider than the track spacing allows (Sky130 met4 under met5) takes the next track too.
  // The layered stack follows the detailed router's (as sync_route_stack, keep_unfit_top from route.upper_wide_pads).
  // false: the H/V model as before.
  bool     layered            = false;
  unsigned layered_low_hops   = 2;
  // Under five or more layers above the escape layer (ASAP7 M2) the lowest routed layer keeps this share of its residual
  // for runs of layered_low_hops gcells or fewer; 0: none (pin escape only).
  double   layered_escape_share = 0;
  double   layered_via_pitches = 1.5;
  // Sub-gcell clump guard (2.1): a gcell's cell density and hard pins count the worst of its four quadrants beside its
  // mean (a quadrant at the limit's share of a quarter gcell), so a clump in one corner of a half-empty gcell is over.
  bool     quadrant_guard     = false;
  // Panel track assignment (todo/livehd/3p-pnrflow.html, stage 2): after the global route that makes the gcell hints,
  // every straight run of a tree across gcell borders gets one track of one layer of its direction for its whole
  // length, by left-edge interval packing per panel (a gcell row for the horizontal layers, a column for the vertical
  // ones). The escape layer (Sky130 met1) takes only runs of at most panel_low_hops gcells. Capacity: the tracks free
  // of power and macro metal, and per gcell the residual of the layered model (clock, pin stubs, local nets, cell
  // metal) unless panel_raw. A run occupies the borders it crosses and the gcells between them (panel_inclusive: its
  // two end gcells too). A run no free track fits shares the track it overlaps least (marked over). Written into the
  // hints (Net::panel) for the detailed router (route.panel_cost). false: no assignment, hints as before.
  bool                panel_assign         = false;
  unsigned            panel_low_hops       = 2;
  bool                panel_raw            = false;
  bool                panel_inclusive      = false;
  std::string         panel_report;                        // a TSV per panel and layer (measurement); empty: none
  const gcell::Hints* panel_trees              = nullptr;  // measurement: assign the trees of these hints instead of this route's
  // Hard placement exclusions (placement blockages, row notches beside macros) also take routing capacity on every layer.
  // They are placement-only: routing crosses them, and a notch strip beside a macro closed the tiles its pins reach
  // from (Sky130HD liteeth: 466 nets disconnected). Macro bodies keep their own per-layer blocking. false: placement only.
  bool     exclusions_block_routing = false;
  // Tier A spill (todo/livehd/3p-pnrflow.html 2.4), only on the route that makes the router's gcell hints
  // (global_route_hints; never in the gate rounds): before the global route, a gcell over its hard-pin, cell-density or
  // pin-density limit moves its floating, non-critical standard cells (no clocked cell, criticality at most spill_crit;
  // the cells that carry most of the excess first) to the 8 neighbour gcells that stay within every limit with them,
  // each to the neighbour where its nets' half perimeters, weighted by 1 + 4 x the net's criticality, grow least. The
  // global route then routes the moved positions. spill_slack_ps: per floorplan component, its worst pin slack (ps;
  // NaN or missing: none, criticality 0); criticality as for nets (1 at the worst slack, 0 at crit_window_ps above).
  bool                spill      = false;
  double              spill_crit = 0.5;
  std::vector<double> spill_slack_ps;
};
void validate_legroute_options(const Legroute_options&);

// Metal that exists later but not yet in the floorplan (DBU): the planned power grid. Its shapes (rails, stripes and
// via landings) take the tracks they cover; the nets and vias are kept for the snapshot of a measured pose.
struct Legroute_power {
  std::vector<physical::Shape> obstacles;
  std::vector<physical::Net>   power_nets;
  std::vector<physical::Via>   power_vias;
  // the obstacles are the technology profile's planned power grid (its rails and stripes, no vias or pins): a
  // planning-only budget for a flow that adds the PDN later (ORFS pdngen), not geometry that is exported
  bool                         planned = false;
};

// One global route of a placement on the tile grid. Endpoints are the physical pins of the cells where they are
// (legal or not). Overflow is demand over the admitted capacity of a tile edge; it is this router's estimate, not a
// detailed-routing verdict.
struct Legroute_plan_report {
  // no POWER/GROUND special-net geometry in the floorplan: the routing capacities carry no power budget, so a
  // passing route is optimistic for a design that will get a power grid
  bool pg_missing = false;
  bool pg_planned = false;  // the power budget is the profile's planned grid (Legroute_power::planned)
  struct Failure {
    size_t      net_index = 0;  // original floorplan net index, not request order
    std::string net_name;
    size_t      pin_count = 0, endpoint_tiles = 0;
    int         bbox_width_tiles = 0, bbox_height_tiles = 0;
    bool        search_limited        = false;
    bool        topology_disconnected = false;
    size_t      last_attempt_pops = 0, search_pops = 0, search_attempts = 0;
  };
  std::vector<Failure>  failures;            // unresolved signals only; complete but overflowing trees are counted separately
  std::vector<double>   component_pressure;  // floorplan component order; >= 1
  // Manhattan distance in routing tiles to a hot tile; UINT_MAX for fixed cells
  // or no hotspot. Transit congestion, not a net's entire bounding box, seeds it.
  std::vector<unsigned> component_hot_distance;
  int64_t               tile_width_dbu = 0, tile_height_dbu = 0;
  int                   cols = 0, rows = 0;
  size_t                hot_tiles = 0;
  size_t                signals = 0, timed_signals = 0, unrouted = 0, overflow_edges = 0, overflow_tracks = 0;
  // The router is 2D: demand exists per direction, not per layer. overflow_edges/overflow_tracks are the sums.
  size_t                overflow_edges_h = 0, overflow_edges_v = 0, overflow_tracks_h = 0, overflow_tracks_v = 0;
  // Capacity is kept per layer (bottom-up, the routed stack): the tile tracks each layer gives the router after
  // power, macros and blockages, before the clock charge and capacity_share.
  struct Layer {
    std::string name;
    bool        horizontal = true;
    size_t      capacity_tracks = 0;
  };
  std::vector<Layer> layers;
  // With Legroute_options::layered: the tracks over their limit per routed layer after layer assignment (same order as
  // layers), the vias the assignment made, and the share of tree edges on the escape layer. overflow_tracks then sums
  // the layers and overflow_edges counts the gcell edges with any layer over.
  bool                layered = false;
  std::vector<size_t> layer_overflow_tracks;
  size_t              layer_vias = 0;
  std::vector<size_t> layer_edges;  // tree edges per layer
  size_t             search_pops = 0, search_limited = 0;
  // Panel track assignment (Legroute_options::panel_assign): runs packed and not, their length, and per border the
  // crossings against the free tracks of all layers of the direction (the panels' density lower bound: what no
  // assignment can avoid), per direction and per layer.
  struct Panel {
    bool   ran    = false;
    size_t panels = 0, panels_short = 0;                                  // panels with any run left unpacked
    size_t runs = 0, unassigned = 0, long_runs = 0, long_unassigned = 0;  // long: more than panel_low_hops gcells
    double run_um = 0, unassigned_um = 0;
    size_t crossings = 0, supply = 0, border_excess = 0, borders_over = 0;  // summed over the borders
    size_t crossings_h = 0, supply_h = 0, excess_h = 0, crossings_v = 0, supply_v = 0, excess_v = 0;
    size_t long_crossings = 0, long_supply = 0, long_excess = 0;  // the long runs against the layers they may take
    struct Layer {
      std::string name;
      bool        horizontal = true;
      size_t      runs = 0, crossings = 0, supply = 0;  // runs and border crossings assigned, free track-borders
      double      um = 0;
    };
    std::vector<Layer> layers;
    double             seconds = 0, worst_panel_us = 0;
  } panel;
  size_t             pattern_attempts = 0, pattern_completed = 0, pattern_fallbacks = 0;
  // Of the nets that cross a gcell edge: how many ended as maze trees because no straight, L or Z route of their tree
  // fit (wide nets, which always use the maze, are not counted), and how many gcells have a tenth or more of their
  // route edges from such trees.
  size_t             crossing_nets = 0, maze_nets = 0, maze_gcells = 0;
  size_t             pattern_work = 0, pattern_work_limited = 0;
  size_t             topology_disconnected = 0;
  double             seconds               = 0;
  // What the rounds rank a placement by: unresolved nets, overflowing tracks and overflowing edges. 0: the route fits.
  // What the gate still has against the placement: nets without a route, tracks and edges over their limit, and (when
  // Legroute_options::maze_gate_share is set) the nets that needed the maze beyond the share that a routable placement
  // has anyway.
  size_t             maze_excess = 0;
  // Hard pins over Legroute_options::hard_pin_limit, summed over the gcells, and how many gcells are over.
  size_t             hard_pin_excess = 0, hard_pin_gcells = 0;
  // Legroute_options::spill: the gcells over a limit before and after it, and the cells it moved
  bool               spill_ran = false;
  size_t             spill_over_before = 0, spill_over_after = 0, spill_moved = 0;
  double             hard_pin_limit  = 0;
  // Gcells over the cell density, internal pin and external pin limits; each counts once in the residual.
  size_t             density_gcells = 0, internal_pin_gcells = 0, external_pin_gcells = 0;
  // Legroute_options::local_soft: the per-gcell terms are reported but not in the residual
  bool               local_soft = false, local_soft_keep_hard = false;
  size_t             routing_residual() const { return unrouted + overflow_tracks + overflow_edges + maze_excess; }
  size_t             local_residual() const { return hard_pin_excess + density_gcells + internal_pin_gcells + external_pin_gcells; }
  size_t             residual() const {
    return routing_residual() + (!local_soft ? local_residual() : local_soft_keep_hard ? hard_pin_excess : 0);
  }
};
// Coarse edge utilization projected onto incident tiles. X-major (x*rows+y),
// relative to the admitted residual capacity, including PG/clock reservations.
// Missing-route estimates are separate from routed demand; neither is a DRC label.
struct Legroute_congestion {
  physical::Rect      bounds;
  int                 cols = 0, rows = 0;
  double              admission_share = 1;
  std::vector<double> horizontal, vertical, pin_utilization;
  // Per tile, the worst of its hard pins, cell density, internal and external pins against their limits (1: at the
  // limit). Only on the original tile grid; empty when no such limit is set.
  std::vector<double> hard_pin_use;
  // Per tile, its hard pins alone over the limit (x-major; empty without a hard-pin limit).
  std::vector<double> hard_pin_ratio;
  // Resampled diagnostics: area-weighted tile means; horizontal/vertical retain
  // the peak of every overlapping tile so a thin saturated channel stays hot.
  std::vector<double> mean_horizontal, mean_vertical;
  std::vector<double> unresolved_horizontal, unresolved_vertical;
  // Canonical positive-direction edges; terminal boundary entries are zero.
  // Present only on the original tile grid, not on resampled maps.
  std::vector<size_t> demand_h, demand_v;
  std::vector<int>    limit_h, limit_v;
  // A layered route (Legroute_options::layered): per tile, the worst use over limit of any layer at its edges (x-major)
  std::vector<double> layer_ratio;
  size_t              signals = 0, unrouted = 0, search_limited = 0;
};
Legroute_congestion resample_legroute_congestion(const Legroute_congestion&, const physical::Rect&, int cols, int rows);
// The cut check of the gate (todo/livehd/3p-pnrflow.html, 2.2): is the overflow of a measured route something cell
// inflation can clear, or is it bound by the whole grid or by a die bisection? Net boxes are in gcells (xl, yl, xh,
// yh, inclusive). A net whose box spans a column boundary needs at least one horizontal track across it, so the nets
// over the tracks of the worst boundary (column or row) bound every placement with this net-to-side partition, and
// the boxes' spans over the capacity bound every route of this placement.
struct Legroute_cut_check {
  double demand_ratio_h = 0, demand_ratio_v = 0;  // routed demand over capacity, whole grid, per direction
  double span_ratio_h = 0, span_ratio_v = 0;      // net box spans (a lower bound of any route's demand) over capacity
  double cut_ratio    = 0;                        // the worst boundary: nets that cross it over the tracks across it
  bool   cut_vertical = true;                     // a column boundary (crossed by horizontal tracks)
  int    cut_index    = -1;                       // the column (row) left of (below) the boundary
  size_t cut_nets = 0, cut_tracks = 0;
  double hot_share = 0;  // share of gcells at or over 1 on H, V or the gcell limits (hard_pin_use)
};
Legroute_cut_check   legroute_cut_check(const Legroute_congestion&, const std::vector<std::array<int, 4>>& net_boxes);
// Is the plan short of tracks (todo/livehd/3p-pnrflow.html, B5)? In both directions, overflow on at least short_edges
// of the direction's gcell edges and a routed demand over capacity (whole grid) of at least short_demand, or a tenth of
// the nets without a route. Without a cut check (cut == nullptr: no tile map) the demand ratios count as 1. fit_um2:
// the grid's area grown until the worst demand ratio reaches short_demand and the worst cut fits (both fall with the
// square root of the area at the same netlist); the grid's area when the plan is not short.
struct Legroute_shortage {
  bool   short_h = false, short_v = false, short_nets = false, plan_short = false;
  double edges_h = 0, edges_v = 0, demand_h = 0, demand_v = 0;
  double grid_um2 = 0, fit_um2 = 0;
};
Legroute_shortage    legroute_shortage(const Legroute_plan_report&, const Legroute_cut_check* cut, double short_demand,
                                       double short_edges, int64_t dbu);
// net_pops: queue pops per net routing attempt, across window growth (0: unbounded). Exhaustion is an unresolved
// search, never proof that capacity or area is insufficient. Throws std::invalid_argument on unsupported frames
// (no rows, one row site, a routing stack without both directions). The floorplan is not modified.
Legroute_plan_report legroute_plan(const physical::Technology&, physical::Floorplan&, const timing::Feedback&,
                                   const Legroute_options&, const Legroute_power& = {}, const physical::Tech_profile* = nullptr,
                                   size_t net_pops = 100000, Legroute_congestion* congestion = nullptr, std::ostream* tree_report = nullptr,
                                   gcell::Hints* hints = nullptr);  // hints: the gcell decisions for the detailed router
void                 write_legroute_plan_failures(const Legroute_plan_report&, const std::string& path);
// The routing part of a plan report as one JSON object (no trailing newline): counts, overflow per direction and
// the per-layer capacity.
std::string          legroute_plan_json(const Legroute_plan_report&);

// Macro tile snap: the origin of a macro (with its halo) rounded to the tile grid of the design's widest flop
// (2 x flop width, 2 rows), relative to the core origin. Used by macro planning and macro legalization.
struct Legroute_tile {
  int64_t x0 = 0, y0 = 0, w = 0, h = 0;
  bool    valid() const { return w > 0 && h > 0; }
};
Legroute_tile               legroute_tile(const physical::Technology&, const physical::Floorplan&);
// The hard-pin rule of the grid: a pin whose extent across the tracks of the lowest routed layer (the layer the grid
// starts its stack with, after the profile, route_escape and the LEF stack; its LEF pitch) is at most 1.2 pitches.
struct Hard_pin_rule {
  bool   horizontal    = true;  // that layer's direction: a horizontal layer's tracks are crossed along y
  double max_extent_um = 0;     // 0: no rule (no such layer)
};
Hard_pin_rule legroute_hard_pin_rule(const physical::Technology&, const physical::Tech_profile*, bool route_escape);
// The input pins of a master (no clock, no output, power or ground) that the rule calls hard: their shapes span at
// most max_extent_um across the tracks. 0 for a master that is not CORE.
unsigned      hard_input_pins(const physical::Macro&, const Hard_pin_rule&);
// Snapped lower-left of a w x h macro body (DBU) whose halo-expanded frame starts on a tile corner, nearest to
// (x, y), kept inside [lo, hi] when possible.
std::pair<int64_t, int64_t> snap_to_tiles(const Legroute_tile&, int64_t x, int64_t y, int64_t halo_x, int64_t halo_y);
}  // namespace livehd::placement
