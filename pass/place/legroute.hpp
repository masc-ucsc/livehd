// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chain_order.hpp"
#include "core/timing_feedback.hpp"
#include "gcell_hints.hpp"
#include "inou/lefdef/physical.hpp"
#include "inou/lefdef/tech_profile.hpp"
#include "pass/timing/window.hpp"

namespace livehd::placement {
namespace lr {
struct Route_memo;
}
// A later plan of the same placement. Every net keeps the tree it has in the best plan so far and its way through it, so that two plans
// differ only in the nets that are planned again.
struct Plan_revision {
  std::shared_ptr<const gcell::Hints> plan;
  std::set<std::string, std::less<>> settled;  // drivers of nets that stay as they are: another tree made the realized design worse
  // false: a net that misses its time is planned again and takes the new tree when that is faster; only the critical ones also search for
  // the places and strengths that leave the most slack. true: a net off the critical paths gives slack for room.
  bool narrow = false;
  bool joint = false;  // choose speed or room per net in a single revision
};
// legroute: the routability step at the end of placement. What exists today is its
// minimal core: a tile grid with per-layer track capacity, a clock charge, a negotiated global router with optional
// FastRoute pattern seeds, and congestion maps. legroute_plan() routes one placement on that grid and reports what
// does not fit; the caller (place.cpp) alternates it with cell inflation and resumed global placement, keeps the best
// measured round and hands the result to the regular terminal legalizer. Nothing here moves or legalizes a cell.
struct Legroute_options {
  // The share of an edge's tracks (the narrower tile's, per direction) the routed trees may take.
  double capacity_share = 1;
  bool keep_edge_capacity = false;
  // Only for the final handoff. The detail signal router also owns unwired
  // signal nets that reach a LEF clock pin without a DEF clock designation.
  bool guide_signal_clocks = false;
  bool fund_deferred_tree = false;  // retry starved data trees, largest first, on the frame whose plan is realized
  std::string virtual_clock_master;
  unsigned virtual_clock_leaf_fanout = 0, virtual_clock_trunk_fanout = 0;
  struct Buffer_drive {
    std::string master, input, output;
    unsigned fanout = 0;
    double reach_dbu = std::numeric_limits<double>::infinity();
    size_t max_cells = std::numeric_limits<size_t>::max();
    std::shared_ptr<const std::set<std::string>> control_drivers;
    // The virtual clock pass reserves repeaters on long enable nets.
    // A subsequent timed revision can consider the shorter ones too.
    std::shared_ptr<const std::set<std::string>> sampled_enable_drivers;
    struct Strength {
      std::string master;
      double input_ff, intrinsic_ps, resistance_ohm, area, max_cap_ff;
      unsigned fanout;
      double max_transition_ps = 0;
      bool isolates(double source_ohm, double load_ff, size_t sinks, double minimum_gain_ps = 0) const {
        return fanout >= sinks && (max_cap_ff <= 0 || load_ff <= max_cap_ff)
               && (source_ohm - resistance_ohm) * load_ff > 1000 * (intrinsic_ps + minimum_gain_ps) + source_ohm * input_ff;
      }
    };
    std::vector<Strength> strengths;
    struct Pin_models {
      std::map<std::pair<Name, Name>, double> output_ohm, input_ff;
      std::map<std::pair<Name, Name>, double> output_max_ff;  // load limit from Liberty capacitance and slew tables
      std::map<std::pair<Name, Name>, double> output_max_ps;  // its max_transition
    };
    std::shared_ptr<const Pin_models> pins;
    bool alternate_trees = true;
    // Keep the sinks that set a critical net's slack off the fanout stages. false: count and distance decide alone. There is no tree by
    // slack then, no net gives slack for room, and a revision changes nothing.
    bool critical_sinks = true;
    // Also try the tree that places and sizes its buffers by each sink's slack (wire RC included), and keep it when the modeled
    // worst slack of the net improves. It is searched for a critical net, however short, and for one that the counted tree
    // would make critical. A buffer must gain timed_buffer_cost to be used, and another tree than the best so far least_gain. A sink may
    // arrive timed_sink_margin later than in the counted tree, or as late as leaves it more slack than any critical net has. All three
    // are shares of the critical path delay path_ps, which the planner fills in (0: no net has a slack).
    bool timed_trees = true;
    double timed_buffer_cost = .002, timed_sink_margin = .005, least_gain = .001, path_ps = 0;
    // The part of its slack that a net off the critical paths gives for room: it takes fewer and smaller repeaters. Only the slack beyond
    // that of the critical nets counts.
    double slack_share = .25;
    std::shared_ptr<const Plan_revision> revision;
    bool enforce_local_capacity = false;  // retry using the fixed placement's remaining pin and site capacity
    double wire_ohm_dbu = 0;
    double wire_cap_ff_dbu = 0, area_budget = std::numeric_limits<double>::infinity();
    // Not zero: serve the nets with more sinks than this largest first, before the others, instead of most critical
    // first. Set when a previous pass left one of them without a tree. The others, and nets of the same size, keep
    // their order (most critical first).
    size_t largest_first_over = 0;
    // The nets (places in the floorplan) that choose their trees before all others, in this order. Set for a plan that has to fit every
    // stage to the room around it: there counts what a net misses without a tree, and its slack assumes that it has one.
    std::shared_ptr<const std::vector<size_t>> served_first;
    std::shared_ptr<const std::map<std::string, unsigned, std::less<>>> owner_limits;
    struct Fork {
      std::string master, input, output0, output1;
      double input_ff;
      double max_fanout0 = 0, max_fanout1 = 0;
      bool fits(size_t first, size_t second) const {
        return (max_fanout0 <= 0 || first <= max_fanout0) && (max_fanout1 <= 0 || second <= max_fanout1);
      }
    };
    std::vector<Fork> forks;  // characterized dual identity buffers with accessible pins
  };
  std::shared_ptr<const gcell::Realization_history> history;
  std::shared_ptr<const gcell::Hints> retained_guides;  // selected grid for the post-verdict local repair
  // A topology edit can renumber internal nets. Match unchanged connections
  // to the original frame before looking up guides by their previous names.
  std::shared_ptr<const physical::Floorplan> retained_frame;
  std::shared_ptr<const std::map<std::string, gcell::Hints::Net>> buffer_guides;
  // Shared by plans of one placement (route_memo()): a net whose pins stay in their tiles keeps the way it had when buffers were planned
  // the last time.
  std::shared_ptr<lr::Route_memo> memo;
  Buffer_drive buffer_drive;  // populated only while planning virtual buffer trees during the gate
  // The gcell: tile_rows placement rows tall, tile_flops times the widest single-row flop wide (and never narrower than
  // the widest movable cell). A larger gcell gives the detailed router more room around a bound route and cell site,
  // and makes every global route faster; it also hides congestion inside the gcell.
  int64_t retained_tile_width = 0;         // handoff uses the selected grid even after its flops become fixed
  unsigned tile_rows = 4, tile_flops = 2;  // 4 x 2: user 2026-11-30 (faster, more room for the bound router)
  // Pin-aware capacity: a connected standard-cell pin takes room on the two lowest
  // routed layers of its gcell, a landing with a stub of pin_stub pitches of the crossing layer on each, as a fraction
  // of a track across the gcell. pin_charge scales this cost.
  double pin_charge = 1;
  unsigned pin_stub = 3;
  // The second counter of the gate: the nets whose tree no straight, L or Z route could make (the maze made it) count
  // against the placement beyond this share of the nets that cross a gcell edge. Negative: not counted. The runs that
  // route completely have 0 to 0.07% such nets, the two that do not have 2.2 and 2.3%.
  double maze_gate_share = -1;
  // A connected input pin spanning at most 1.2 pitches across the lowest routed layer counts as a hard pin.
  // Limit per tile two rows tall and two flops wide, scaled to the selected tile area. -1 derives the limit
  // from half the tracks across the tile; 0 disables it.
  double hard_pin_limit = 11;
  // Per-gcell limits of the gate (user 2026-11-30): cell area over the gcell's placeable area, and the pins of the
  // gcell per placeable site, split into internal pins (their net has every pin in this gcell) and external pins
  // (their net leaves it). Over a limit counts against the placement, and the placement loop spreads that gcell.
  // A pin limit of 0 means none; negative takes the technology's (Tech_profile::gcell_internal_pins / _external_pins,
  // set so that about 5% of the gcells of its benchmark placements reach them).
  double cell_density_limit = 0.9;
  double internal_pin_limit = -1, external_pin_limit = -1;
  // Soft local limits: the per-gcell terms above (hard
  // pins, cell density, internal and external pins) stay measured and reported and still steer the loop's spreading,
  // but leave the residual that decides whether the plan passes (Legroute_plan_report::residual). false: they count.
  // local_soft_keep_hard: the hard pins still count.
  // Default keep_hard_pins (2026-12-02).
  bool local_soft = true, local_soft_keep_hard = true;
  bool spread_full_pins = false;  // propose local moves for movable cells in gcells over real pin capacity
  // The gate's final local repair: with repair_moves > 0 the plan also
  // proposes (Legroute_plan_report::repairs) up to that many cell moves out of the gcells over a REAL pin or cell-density
  // capacity, each cell to the nearest gcell within repair_reach gcells (4x when none is) that has 3/4 of its sites free
  // and stays within both capacities (its own pins per site, and the 5 x 5 cell density of every gcell around it).
  // Nothing is moved here; 0: no proposal (the gate's rounds; only the verdict plan asks for one).
  unsigned repair_moves = 0, repair_reach = 8;
  double headroom = 0;                 // spare site and pin fraction to seek locally on the selected route
  std::vector<size_t> density_sample;  // ordered floorplan indices for learning on a short route
  // The final feasibility check routes without weights. Its local repair
  // still needs the most recent timing of the realized cells.
  const timing::Feedback* repair_timing = nullptr;
  bool extend_repair = false;  // Last resort for a trapped cell: search out to eight times the local radius.
  // May the lower left corner of this component stand at (x, y)? Unset: everywhere. A proposed move that the caller must drop, because it
  // leads across a wall, leaves its gcell full while there is room on this side.
  std::function<bool(size_t component, int64_t x, int64_t y)> move_allowed;
  // The final rescue of the global route (lr::global_route rescue_pops): a net still without a route because its maze
  // ran out of the per-net pops is searched once more with this many pops. 0: none (the gate's rounds; the verdict
  // plan asks for it, place.legroute.rescue_pops).
  size_t rescue_pops = 0;
  // Tracks per routing layer and tile kept out of the capacity. 0 for planning; the place.area=auto oracle keeps
  // the value it was calibrated with (area_fit.cpp).
  unsigned reserved_tracks = 0;
  // The clock budget: a spine track per tile, a rib track every rib_tiles tile rows, and the estimated spine tree
  // of each clock net where it takes more.
  bool clock_charge = true;
  unsigned rib_tiles = 4;
  // Nets this close to WNS route first (criticality 1 at WNS, 0 at WNS + window). A share of the critical path delay.
  double crit_window = .2;
  // At most this percent of the timed nets is critical: under a clock the design cannot meet, the window is narrowed to
  // the slack of the most critical crit_max_percent of the nets, and fewer are critical when fewer are in the window.
  // The rest is not timing's to spend area on (synth.timing.max_cell_percent; 100: the window alone).
  double crit_max_percent = timing::kDefaultMaxCellPercent;
  // What the detailed router could not do, per gcell: gcell index (row * cols + col)
  // and the tracks to take out of that gcell's capacity in both directions, so the next global route sends fewer nets
  // through it. From the router's gcell report (route/gcell_fail.tsv).
  std::vector<std::pair<int, int>> gcell_cuts;
  // Bounded L/Z patterns for small nets and sparse broadcasts spanning more tiles than the maze pop budget.
  bool global_pattern = false;
  unsigned global_margin = 8;  // tiles around a net's bounding box the path search covers (grown when no path fits)
  // negotiation rounds of the router: the nets on an edge over its share reroute under a present-congestion cost
  // that doubles each round plus the edge's overuse history (PathFinder / FastRoute); 0: one pass, a full edge closed
  unsigned global_rounds = 16;
  // Opt-in weighted A*: 1 preserves shortest-path ordering; >1 favors the goal over path cost. Large-fanout nets
  // retain Dijkstra. This changes no capacity or connectivity check.
  double global_astar_weight = 1;
  // Initial search window for a ripped-up net: 0 uses the margin plus an eighth of its span, 1 uses four times the
  // margin plus a quarter of its span, and 2 uses the third window. Repeated congestion can widen the window.
  unsigned global_rip_window = 0;
  int64_t macro_halo_x_dbu = 0, macro_halo_y_dbu = 0;
  gcell::Macro_halos macro_halos;  // staged automatic clearance, oriented for each fixed macro
  // Repeaters and the clock tree may stand in the macro margins, right up to the macro: a channel between two macros is often all margin,
  // and has to carry their wires. Only when the detailed router gives the cells their sites: the terminal legalizer keeps every cell out.
  bool margin_repeaters = false;
  // Every cell may. The margins are only a guess of the space that the wires to the macro pins need. So the first plan that is short of
  // tracks, pins or sites opens them (legroute_open_margins), and the later plans and steps follow it.
  bool open_margins = false;
  // For a plan of the same placement after an edit: the grid of the plan it had, and the same use of the margins.
  void follow(const gcell::Hints& plan) {
    retained_tile_width = plan.tile_w;
    open_margins = plan.open_margins;
  }
  // Count the first via-connected metal above the cell pins as through-wire capacity. Two-metal stacks use both layers.
  bool route_escape = false;
  std::string route_layers;  // inclusive LEF LOW:HIGH limits for signal wires
  // Explicit hard cutouts of a local placement frame belong to neighboring
  // workers. Inferred row gaps beside macro pins still allow wire access.
  bool exclusions_block_routing = false;
  // Power-grid shapes shorter than the gcell along a layer's tracks (via-stack landings, fill) take each track they
  // cover in proportion to their length. When false, each covered track is counted in full.
  bool pg_partial_tracks = false;
  // pg_partial_tracks from the technology profile (Tech_profile::legroute_pg_partial_tracks; place.legroute.
  // pg_partial_tracks=auto): applied by resolved_legroute_options. pg_partial_tracks=true always wins.
  bool pg_partial_from_profile = false;
  // Edge share for the capacity verdict. Zero selects the profile's available routing share, falling back to capacity_share.
  double real_share = 0;
  // Use one minus the profile's global-routing layer adjustment when the capacity share is automatic.
  bool share_from_profile = false;
  bool keep_layer_capacity = false;  // RCX needs the spatial distribution, not just the totals.
};
// The options legroute_plan routes with: share_from_profile applied.
Legroute_options resolved_legroute_options(const Legroute_options&, const physical::Tech_profile*);
// The options of the REAL capacity verdict route (p5g): capacity_model=real (pg_partial_tracks, share_from_profile
// unless the share is explicit), global_rip_window >= 1, and the routed share equal to the real share. The gate's
// rounds keep steering with the comfort options; one plan with these options on the selected placement decides
// whether the global route fails.
Legroute_options real_capacity_options(const Legroute_options&);
// The real capacity share of an edge (Legroute_options::real_share resolved against the technology profile).
double legroute_real_share(const Legroute_options&, const physical::Tech_profile*);
void validate_legroute_options(const Legroute_options&);
std::shared_ptr<lr::Route_memo> route_memo();

// Metal that exists later but not yet in the floorplan (DBU): the planned power grid. Its shapes (rails, stripes and
// via landings) take the tracks they cover; the nets and vias are kept for the snapshot of a measured pose.
struct Legroute_power {
  std::vector<physical::Shape> obstacles;
  std::vector<physical::Net> power_nets;
  std::vector<physical::Via> power_vias;
  // the obstacles are the technology profile's planned power grid (its rails and stripes, no vias or pins): a
  // planning-only budget for a flow that adds the PDN later (ORFS pdngen), not geometry that is exported
  bool planned = false;
  // Generated supply paths share their via definitions and width rules across all
  // candidate placements. Expand the metal directly into the grid's track ledger.
  std::shared_ptr<const physical::Floorplan> generated_grid;
};

// Usable tracks after obstructions. Indexed by row * cols + column.
struct Layer_capacity_grid {
  int64_t x0 = 0, y0 = 0, tile_w = 0, tile_h = 0;
  int cols = 0, rows = 0;
  struct Layer {
    std::string name;
    bool horizontal;
    std::vector<int16_t> tracks;
  };
  std::vector<Layer> layers;
};
Layer_capacity_grid placement_capacity(const physical::Technology&, physical::Floorplan&, const Legroute_options&);

// One global route of a placement on the tile grid. Endpoints are the physical pins of the cells where they are
// (legal or not). Overflow is demand over the admitted capacity of a tile edge; it is this router's estimate, not a
// detailed-routing verdict.
struct Legroute_plan_report {
  // no POWER/GROUND special-net geometry in the floorplan: the routing capacities carry no power budget, so a
  // passing route is optimistic for a design that will get a power grid
  bool pg_missing = false;
  bool pg_planned = false;  // the power budget is the profile's planned grid (Legroute_power::planned)
  struct Failure {
    size_t net_index = 0;  // original floorplan net index, not request order
    std::string net_name;
    size_t pin_count = 0, endpoint_tiles = 0;
    int bbox_width_tiles = 0, bbox_height_tiles = 0;
    bool search_limited = false;
    bool topology_disconnected = false;
    size_t last_attempt_pops = 0, search_pops = 0, search_attempts = 0;
  };
  std::vector<Failure> failures;           // unresolved signals only; complete but overflowing trees are counted separately
  std::vector<double> component_pressure;  // floorplan component order; >= 1
  std::vector<double> sample_pressure;     // in density_sample order, missing cells have negative pressure
  size_t sample_tiles = 0, sample_detours = 0;
  double sample_seconds = 0;
  // Manhattan distance in routing tiles to a hot tile; UINT_MAX for fixed cells
  // or no hotspot. Transit congestion, not a net's entire bounding box, seeds it.
  std::vector<unsigned> component_hot_distance;
  int64_t tile_width_dbu = 0, tile_height_dbu = 0;
  int cols = 0, rows = 0;
  size_t hot_tiles = 0;
  size_t signals = 0, timed_signals = 0, unrouted = 0, overflow_edges = 0, overflow_tracks = 0;
  // The router is 2D: demand exists per direction, not per layer. overflow_edges/overflow_tracks are the sums.
  size_t overflow_edges_h = 0, overflow_edges_v = 0, overflow_tracks_h = 0, overflow_tracks_v = 0;
  // Capacity is kept per layer (bottom-up, the routed stack): the tile tracks each layer gives the router after
  // power, macros and blockages, before the clock charge and capacity_share.
  struct Layer {
    std::string name;
    bool horizontal = true;
    size_t capacity_tracks = 0;
  };
  std::vector<Layer> layers;
  Layer_capacity_grid capacity_grid;
  size_t search_pops = 0, search_limited = 0;
  size_t pattern_attempts = 0, pattern_completed = 0, pattern_fallbacks = 0;
  // Of the nets that cross a gcell edge: how many ended as maze trees because no straight, L or Z route of their tree
  // fit (wide nets, which always use the maze, are not counted), and how many gcells have a tenth or more of their
  // route edges from such trees.
  size_t crossing_nets = 0, maze_nets = 0, maze_gcells = 0;
  size_t pattern_work = 0, pattern_work_limited = 0;
  size_t monotone_reroutes = 0, monotone_cells = 0;
  size_t topology_disconnected = 0;
  double seconds = 0;
  // What the rounds rank a placement by: unresolved nets, overflowing tracks and overflowing edges. 0: the route fits.
  // What the gate still has against the placement: nets without a route, tracks and edges over their limit, and (when
  // Legroute_options::maze_gate_share is set) the nets that needed the maze beyond the share that a routable placement
  // has anyway.
  size_t maze_excess = 0;
  // Hard pins over Legroute_options::hard_pin_limit, summed over the gcells, and how many gcells are over.
  size_t hard_pin_excess = 0, hard_pin_gcells = 0;
  double hard_pin_limit = 0;
  // Gcells over the cell density, internal pin and external pin limits; each counts once in the residual.
  size_t density_gcells = 0, internal_pin_gcells = 0, external_pin_gcells = 0;
  // With planned buffer stages (Buffer_drive): local_residual() of the cells alone, measured before the stages are
  // charged to their gcells.
  std::optional<size_t> unbuffered_local_residual;
  // Legroute_options::local_soft: the per-gcell terms are reported but not in the residual
  bool local_soft = false, local_soft_keep_hard = false;
  // The per-gcell terms at their REAL capacity (owner rule 2026-12-02): 1.0 is a gcell
  // that cannot hold what is in it, unlike the comfort limits above (about the 95th percentile of routable placements),
  // which only steer the rounds. Cell density: the cell area that overlaps the 5 x 5 gcells around the gcell (each cell
  // split over the gcells it covers; the terminal legalizer's reach from a global placement) over their placeable area. Pins: the
  // gcell's connected cell pins per placeable site (one pin per site column of a row). Hard pins: over the via landings of the
  // lowest routed layer in the gcell (legroute_plan.cpp, the capacity model's). Route: the routed demand of the gcell's edges over
  // their admitted capacity. Peaks are the worst gcell's ratio; *_full_gcells count those over 1.0. The real verdict uses these
  // counts and the planning gate prefers rounds that fit. The comfort residual used to steer placement is computed separately.
  struct Gcell_over {
    std::string term;  // "route_h", "route_v", "density", "pins", "hard_pins"
    int col = 0, row = 0;
    double x_um = 0, y_um = 0;  // the gcell's centre
    double value = 0;           // the ratio to the real capacity
    double need = 0, have = 0;  // the same in tracks, sites or pins
  };
  size_t density_full_gcells = 0, pin_full_gcells = 0, hard_pin_full_gcells = 0, route_full_gcells = 0;
  size_t occupied_gcells = 0;  // gcells with cells in them
  double density_peak = 0, pin_peak = 0, hard_pin_peak = 0, route_peak = 0;
  // reported only, beside the 5 x 5 measure that is the real capacity: one gcell alone, and 3 x 3 gcells
  double density_gcell_peak = 0, density_near_peak = 0;
  size_t density_gcell_full = 0, density_near_full = 0;
  using Pin_move = Cell_move;
  std::vector<Pin_move> pin_moves;
  // Legroute_options::repair_moves: the proposed moves, in the order they were planned, and the gcells over a real pin
  // or density capacity the proposal leaves over by its own bookkeeping (the caller measures again to know)
  std::vector<Pin_move> repairs;
  size_t repair_left = 0;
  // Legroute_options::rescue_pops: the search-limited nets searched again, and how many of them it connected
  size_t rescue_attempts = 0, rescue_connected = 0;
  std::vector<Gcell_over> full_gcells;  // every one over 1.0, worst first
  struct Buffer_demand {
    size_t planned = 0;  // buffers and repeaters that the plan puts into its gcells
    size_t worst_root = 0;
    size_t largest_deferred = 0;
    std::optional<size_t> deferred_net;
    // Every net over the fanout limit that got no tree from what the nets served before it left (the growth
    // budget, or no tree within the rest of it), largest first. A large one costs more than all the small trees
    // that took its cells: an unbuffered 512-sink net is a path of several clock periods.
    std::vector<size_t> starved_nets;
    // The nets that asked for a tree, with the worst slack in ps that each has when its source drives it alone.
    std::vector<std::pair<double, size_t>> bare;
    size_t bare_long_nets = 0;  // nets longer than a repeater drives that keep their bare wire because no place suits one
  } buffer_demand;
  bool closed_margins = false;   // macro margins in this frame that the plan kept its cells out of
  bool margin_shortage = false;  // a full gcell would have more room with them
  bool open_margins = false;     // Legroute_options::open_margins
  // The aggregate search counter also includes nets that later connected.
  bool only_search_cutoffs() const {
    return unrouted && failures.size() == unrouted && std::ranges::all_of(failures, [](const auto& f) { return f.search_limited && !f.topology_disconnected; });
  }
  size_t routing_residual() const { return unrouted + overflow_tracks + overflow_edges + maze_excess; }
  size_t local_residual() const { return hard_pin_excess + density_gcells + internal_pin_gcells + external_pin_gcells; }
  // The per-gcell excess that moving the cells can relieve. A planned buffer stage is not placed yet: its realization
  // takes a gcell with room, so the gcells only the stages fill are not a reason to spread the cells again.
  size_t placed_local_residual() const { return std::min(local_residual(), unbuffered_local_residual.value_or(local_residual())); }
  size_t residual() const { return routing_residual() + (!local_soft ? local_residual() : local_soft_keep_hard ? hard_pin_excess : 0); }
};
// Keep the color allocation fixed while measuring a placement trial.
struct Spread_tile {
  double tracks = 0, pins = 0, sites = 0, color_sites = 0;
  double track_excess = 0;
  unsigned branches = 0, detours = 0, bypassed = 0;
  double detour_share() const { return branches ? double(detours) / branches : 0.; }
  double affected_share() const { return bypassed ? double(detours + bypassed) / (branches + bypassed) : detour_share(); }
  double pressure() const { return detours || bypassed ? 1 + affected_share() : std::max({tracks, pins, sites}); }
};
struct Spread_routes {
  size_t crossing = 0, detoured = 0;
  int64_t wire_dbu = 0, extra_dbu = 0;
};
struct Spread_map {
  std::vector<Spread_tile> tiles;
  Spread_routes routes;
};
Spread_map spread_map(const gcell::Hints&, double headroom = 0);
// A detour can trigger a trial even with zero pin and site shortfall.
struct Placement_spread {
  std::vector<Cell_move> moves;
  size_t tight_tiles = 0;
  double shortfall = 0;
};
Placement_spread legroute_spread(const physical::Technology&, physical::Floorplan&, const timing::Feedback&, const Legroute_options&, const gcell::Hints&,
                                 const Spread_map&);
// Coarse edge utilization projected onto incident tiles. X-major (x*rows+y),
// relative to the admitted residual capacity, including PG/clock reservations.
// Missing-route estimates are separate from routed demand; neither is a DRC label.
struct Legroute_congestion {
  physical::Rect bounds;
  int cols = 0, rows = 0;
  double admission_share = 1;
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
  std::vector<int> limit_h, limit_v;
  size_t signals = 0, unrouted = 0, search_limited = 0;
};
Legroute_congestion resample_legroute_congestion(const Legroute_congestion&, const physical::Rect&, int cols, int rows);
// The cut check of the gate: is the overflow of a measured route something cell
// inflation can clear, or is it bound by the whole grid or by a die bisection? Net boxes are in gcells (xl, yl, xh,
// yh, inclusive). A net whose box spans a column boundary needs at least one horizontal track across it, so the nets
// over the tracks of the worst boundary (column or row) bound every placement with this net-to-side partition, and
// the boxes' spans over the capacity bound every route of this placement.
struct Legroute_cut_check {
  double demand_ratio_h = 0, demand_ratio_v = 0;  // routed demand over capacity, whole grid, per direction
  double span_ratio_h = 0, span_ratio_v = 0;      // net box spans (a lower bound of any route's demand) over capacity
  double cut_ratio = 0;                           // the worst boundary: nets that cross it over the tracks across it
  bool cut_vertical = true;                       // a column boundary (crossed by horizontal tracks)
  int cut_index = -1;                             // the column (row) left of (below) the boundary
  size_t cut_nets = 0, cut_tracks = 0;
  size_t minimum_overflow = 0;  // sum of unavoidable excess tracks on disjoint row and column cuts
  double hot_share = 0;         // share of gcells at or over 1 on H, V or the gcell limits (hard_pin_use)
};
Legroute_cut_check legroute_cut_check(const Legroute_congestion&, const std::vector<std::array<int, 4>>& net_boxes);
// Is the plan short of tracks? In both directions, overflow on at least short_edges
// of the direction's gcell edges and a routed demand over capacity (whole grid) of at least short_demand, or a tenth of
// the nets without a route. Without a cut check (cut == nullptr: no tile map) the demand ratios count as 1. fit_um2:
// the grid's area grown until the worst demand ratio reaches short_demand and the worst cut fits (both fall with the
// square root of the area at the same netlist); the grid's area when the plan is not short.
struct Legroute_shortage {
  bool short_h = false, short_v = false, short_nets = false, plan_short = false;
  double edges_h = 0, edges_v = 0, demand_h = 0, demand_v = 0;
  double grid_um2 = 0, fit_um2 = 0;
};
Legroute_shortage legroute_shortage(const Legroute_plan_report&, const Legroute_cut_check* cut, double short_demand, double short_edges, int64_t dbu);
// net_pops: queue pops per net routing attempt, across window growth (0: unbounded). Exhaustion is an unresolved
// search, never proof that capacity or area is insufficient. Throws std::invalid_argument on unsupported frames
// (no rows, one row site, a routing stack without both directions). The floorplan is not modified.
Legroute_plan_report legroute_plan(const physical::Technology&, physical::Floorplan&, const timing::Feedback&, const Legroute_options&,
                                   const Legroute_power& = {}, const physical::Tech_profile* = nullptr, size_t net_pops = 100000,
                                   Legroute_congestion* congestion = nullptr, std::ostream* tree_report = nullptr, gcell::Hints* hints = nullptr,
                                   Legroute_cut_check* cut = nullptr);
// For the region-boundary decision only. A cut with more required nets than
// tracks proves congestion, in which case there is no measured route.
std::optional<Legroute_plan_report> legroute_clean_cut_probe(const physical::Technology&, physical::Floorplan&, const Legroute_options&, const Legroute_power&,
                                                             const physical::Tech_profile*, size_t net_pops, Legroute_cut_check& bound);
// For a plan that routes every net without overflow, but puts buffers into tiles without room for them: plans the buffers again for
// the sites and pins that are free. True when fewer tiles are short then: the report, the congestion and the cut check are the ones of
// the new plan. Moving cells away for these buffers costs far more, and the new places may be short of room again.
bool legroute_fit_buffers(const physical::Technology&, physical::Floorplan&, const timing::Feedback&, const Legroute_options&, const Legroute_power&,
                          const physical::Tech_profile*, size_t net_pops, Legroute_plan_report& report, Legroute_congestion* congestion = nullptr,
                          Legroute_cut_check* cut = nullptr, gcell::Hints* hints = nullptr);
// For a plan that is short of tracks or has full gcells: every cell of the later steps may use the macro margins (Legroute_options::open_margins,
// also in the report and the hints). Where a full gcell reaches into a margin the plan is made again with that room, and the options, the
// report, the congestion, the cut check and the hints are the ones of the new plan. False when the margins stay as they are, as for a
// revision (Buffer_drive::revision): the plan that it revises has its room.
bool legroute_open_margins(const physical::Technology&, physical::Floorplan&, const timing::Feedback&, Legroute_options&, const Legroute_power&,
                           const physical::Tech_profile*, size_t net_pops, Legroute_plan_report& report, Legroute_congestion* congestion = nullptr,
                           Legroute_cut_check* cut = nullptr, gcell::Hints* hints = nullptr);
bool legroute_plan_has_clock(const gcell::Buffer_assignments&, const timing::Feedback&);
// On pin or density shortages, try repartitioning the buffered data nets with hard
// local reservations, and then with the macro margins open. All attempts use the same real-capacity checks and pin timing.
Legroute_plan_report legroute_buffer_verdict(const physical::Technology&, physical::Floorplan&, const timing::Feedback&, const Legroute_options&,
                                             const Legroute_power&, const physical::Tech_profile*, size_t net_pops, gcell::Hints*);
void write_legroute_plan_failures(const Legroute_plan_report&, const std::string& path);
// The routing part of a plan report as one JSON object (no trailing newline): counts, overflow per direction and
// the per-layer capacity.
std::string legroute_plan_json(const Legroute_plan_report&);

// "The global router fails" (owner rules 2026-12-02), defined here and nowhere else:
// after the gate's bounded rounds, with no core growth left (growth_pending: the plan asked for a larger core it may
// still get, so nothing has failed yet), the selected plan still has global-route overflow (tracks > 0), nets the
// global route did not connect (search-limited or topology-disconnected), or a gcell over 100% of a REAL capacity
// (Legroute_plan_report::density_full_gcells, pin_full_gcells, hard_pin_full_gcells). The comfort limits below 100%
// (density_gcells, internal/external_pin_gcells, hard_pin_gcells) only drive extra rounds and are never a reason.
// Macro and IO pin access is in the nets: a pin the global route cannot reach leaves its net disconnected.
struct Legroute_failure {
  bool failed = false;
  bool growth_pending = false;
  std::vector<std::string> reasons;  // "global_route_overflow", "unrouted_nets", "gcell_density_full", ...
  size_t overflow_tracks = 0, overflow_edges = 0, unrouted = 0, search_limited = 0;
  size_t topology_disconnected = 0;
  size_t density_full_gcells = 0, pin_full_gcells = 0, hard_pin_full_gcells = 0;
  size_t route_full_gcells = 0;
  double density_peak = 0, pin_peak = 0, hard_pin_peak = 0, route_peak = 0;
  std::vector<Legroute_plan_report::Gcell_over> worst;  // at most 8, worst first, the worst of each term included
  // the route judged: "real" (the verdict plan at real capacity, real_capacity_options) or "comfort" (the gate's own
  // steering plan, place.legroute.verdict=comfort)
  std::string model = "comfort";
  std::string json() const;                    // one JSON object, no trailing newline
  std::string terms_over() const;              // the gcell terms over 100%: "route 12 gcells (peak 1.42), density 3 (1.07)"; "" none
  std::string line() const;                    // the one log line ("global route failed: ..." or "passes")
  std::string worst_text(size_t n = 3) const;  // "route_h 1.42 at gcell (3,7) (12.1, 40.3 um); ..."
};
Legroute_failure legroute_failure(const Legroute_plan_report&, bool growth_pending, std::string_view model = "comfort");

// The sites that the density limit of a plan (Legroute_plan_report::density_full_gcells) leaves, while cells of its frame take other
// masters. It counts as legroute_plan does, and needs no route for that.
class Site_room {
public:
  // `tech` has to outlive the result.
  Site_room(const physical::Technology& tech, physical::Floorplan& frame, const Legroute_options& options);
  ~Site_room();
  Site_room(Site_room&&) noexcept;
  // Whether no gcell gets over the limit when the cell `was` becomes `now`. One that is over it already may not get fuller.
  [[nodiscard]] bool fits(const physical::Component& was, const physical::Component& now);
  void change(const physical::Component& was, const physical::Component& now);
  // How full the gcells around a point are, 1 at the limit. Empty where its gcell has no site.
  [[nodiscard]] std::optional<double> fill(double x, double y) const;

private:
  struct State;
  std::unique_ptr<State> state_;
};

// Macro tile snap: the origin of a macro (with its halo) rounded to the tile grid of the design's widest flop
// (2 x flop width, 2 rows), relative to the core origin. Used by macro planning and macro legalization.
struct Legroute_tile {
  int64_t x0 = 0, y0 = 0, w = 0, h = 0;
  bool valid() const { return w > 0 && h > 0; }
};
Legroute_tile legroute_tile(const physical::Technology&, const physical::Floorplan&);
// Snapped lower-left of a w x h macro body (DBU) whose halo-expanded frame starts on a tile corner, nearest to
// (x, y), kept inside [lo, hi] when possible.
std::pair<int64_t, int64_t> snap_to_tiles(const Legroute_tile&, int64_t x, int64_t y, int64_t halo_x, int64_t halo_y);
}  // namespace livehd::placement
