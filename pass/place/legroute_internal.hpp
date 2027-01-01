// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// legroute internals shared by its files (legroute_*.cpp); not a public interface.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "legroute.hpp"
#include "steiner_topology.hpp"

namespace livehd::placement::lr {
using Clock = std::chrono::steady_clock;
inline double seconds_since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

// ---------------------------------------------------------------- netlist view
struct Pin {
  int comp = -1, term = -1;  // floorplan component or terminal
  const physical::Pin* lef = nullptr;
  std::string_view name;
  bool output = false, clock = false, reset = false;
};
struct Net {
  size_t frame = 0;       // floorplan net index
  std::vector<Pin> pins;  // driver first
  int driver = -1;
  bool clock = false, power = false, reset = false, propagated_clock = false;
  bool routed = false;  // signal net between two or more places: the router's job
  double slack = std::numeric_limits<double>::infinity();
  double crit = 0;  // window criticality: 1 at WNS, 0 at WNS + crit_window
  bool constant = false;  // from a cell without inputs: no edge ever travels on it
};
struct Design {
  const physical::Technology& tech;
  physical::Floorplan& fp;
  // A copy, not a reference: callers pass temporaries (build_design(..., {})), which a reference would outlive.
  Legroute_options opt;
  std::vector<const physical::Macro*> macro;  // per component
  std::vector<int> movable;                   // component ids of movable cells, including multi-row CORE cells
  std::vector<int> cell;                      // component -> movable index, -1 otherwise
  std::vector<Net> nets;
  int64_t flop_w = 0, widest = 0;  // widest single-row flop and widest movable cell (DBU)
  double wns = std::numeric_limits<double>::infinity();  // worst slack of a timed net (ps)
  double path_ps = 0;                                    // the critical path delay, 0 without a timed net
};
Design build_design(const physical::Technology&, physical::Floorplan&, const timing::Feedback&, const Legroute_options&);

// ---------------------------------------------------------------- the tile grid
struct Layer {
  std::string name;
  bool horizontal = true;
  int64_t pitch = 0, offset = 0, width = 0;
};
// A tile is two placement rows tall and twice the widest flop wide (step D makes the size a free parameter, R9).
struct Grid {
  unsigned rows_per_tile = 2;
  int64_t x0 = 0, y0 = 0, site = 0, row_h = 0, tile_w = 0, tile_h = 0, dbu = 1000;
  physical::Rect die{-1e18, -1e18, 1e18, 1e18};  // routed metal stays inside
  int sites = 0, cols = 0, rows = 0;
  // Free physical placement sites per tile after fixed obstacles and hard blockages (the site capacity).
  std::vector<int64_t> placeable_sites;
  // Only exported to DR. Never count these extra sites for global placement or repairs.
  std::vector<int64_t> dr_placeable_sites;
  bool closed_margins = false;  // a macro has a margin here that cells keep out of
  // The sites open to repeaters and the clock tree: placeable_sites and the macro margins. Empty: the same as placeable_sites, because no
  // margin is open to them alone.
  std::vector<int64_t> repeater_sites;
  int64_t repeater_room(int t) const { return repeater_sites.empty() ? placeable_sites[t] : repeater_sites[t]; }
  // The buffer planner places its virtual repeaters at tile centers, even when a
  // tile has some sites left on the far side of a partial macro obstruction.
  std::vector<bool> blocked_buffer_centers;
  bool buffer_site(int t) const { return blocked_buffer_centers.empty() || (!blocked_buffer_centers[t] && repeater_room(t) > 0); }
  // Site supply for all logic pins, including the sites already occupied by fixed logic.
  // Empty when no such sites are reserved.
  std::vector<int64_t> logic_sites;
  // The routed stack: the routing layers above the escape layer, bottom-up; capacity per layer and tile (usable
  // tracks across the tile after power, macros, blockages and Legroute_options::reserved_tracks).
  std::string escape_layer;
  std::vector<Layer> layers;
  std::vector<std::vector<int16_t>> cap;
  // The power metal, the macro bodies and the macro pins on each layer with macro pins (DBU), ordered across the tracks. A pin escape
  // passes every group of neighbors whose farthest far edge ends before it, also behind an obstacle that spans many tracks.
  std::vector<std::vector<physical::Rect>> obstacles;
  static constexpr size_t obstacle_group = 64;
  std::vector<std::vector<double>> obstacle_group_hi;
  int tile(int c, int r) const { return r * cols + c; }
  int col(int t) const { return t % cols; }
  int row(int t) const { return t / cols; }
  size_t size() const { return size_t(cols) * rows; }
  int64_t left(int c) const { return x0 + c * tile_w; }
  int64_t bottom(int r) const { return y0 + r * tile_h; }
  int64_t cx(int c) const { return left(c) + tile_w / 2; }
  int64_t cy(int r) const { return bottom(r) + tile_h / 2; }
  int col_of(double x) const { return std::clamp(int(std::floor((x - x0) / tile_w)), 0, cols - 1); }
  int row_of(double y) const { return std::clamp(int(std::floor((y - y0) / tile_h)), 0, rows - 1); }
  int tile_of(double x, double y) const { return tile(col_of(x), row_of(y)); }
  // Capacity of the edges leaving t to the right and above. The cut bound
  // and the maze must agree even when a tile loses its last usable track.
  std::pair<int, int> edge_limits(int t, const std::vector<int>& h, const std::vector<int>& v, double share) const {
    const auto limit = [share](int a, int b) { return int(std::floor(share * std::min(a, b))); };
    return {col(t) + 1 < cols ? limit(h[t], h[t + 1]) : 0, row(t) + 1 < rows ? limit(v[t], v[t + cols]) : 0};
  }
  // first and last track index of a layer inside a tile band (H: the tile row, V: the tile column)
  std::pair<int64_t, int64_t> tracks(int layer, int band) const;
  int64_t track_coord(int layer, int64_t index) const { return layers[layer].offset + index * layers[layer].pitch; }
};
Grid build_grid(const Design&, const Legroute_power&);
// Horizontal/vertical tile capacity: the per-layer capacities summed by direction.
std::pair<std::vector<int>, std::vector<int>> transit_capacity(const Grid&);
// A physical pin's coarse attachment. Boundary access may extend along a clear preferred-layer track from a macro
// pin that reaches its body's edge; it never opens macro capacity. Detailed pin/via access is a detailed router's job.
struct Pin_access {
  double x = 0, y = 0;
  int tile = -1;
};
Pin_access physical_pin_access(const Design&, const Grid&, const Pin&);

// ---------------------------------------------------------------- the clock charge
// One clock's flop tiles: the trunk column, the rib rows every `pitch` tile rows centred on the flop rows, each
// rib's column span, and the rib each flop taps.
struct Clock_domain {
  int trunk_c = 0;
  std::vector<int> ribs;
  std::map<int, std::pair<int, int>> span;  // rib row -> column range
  std::vector<int> tap_rib;                 // per input tile: the rib row it taps
};
Clock_domain plan_clock_domain(const Grid&, const std::vector<int>& tiles, int pitch);
// The tracks a spine clock tree would take per tile and direction (trunk, ribs, one tap per clock sink cell, and
// the joins of the remaining pins), from each clock sink cell's own tile. An estimate: the real tree is built
// after placement (CTS).
struct Clock_charge {
  std::vector<int> h, v, buffers;
};
Clock_charge clock_tree_charge(const Design&, const Grid&, unsigned rib_tiles);
// The same with the spacing of Legroute_options::rib_tiles. Nothing without Legroute_options::clock_charge.
Clock_charge planned_clock_charge(const Design&, const Grid&);
unsigned rib_spacing(const Legroute_options&, const Grid&);

// ---------------------------------------------------------------- the sites that cells take
struct Body {  // DBU
  double x, y, w, h;
};
Body cell_body(const physical::Macro&, const Ann_place&, double dbu);
// Calls visit(tile, sites) for every tile that the body overlaps.
template <class Visit>
void split_sites(const Grid& g, const Body& b, Visit&& visit) {
  for (int c = g.col_of(b.x); c <= g.col_of(b.x + b.w - 1); ++c) {
    const double ox = std::min(b.x + b.w, double(g.left(c) + g.tile_w)) - std::max(b.x, double(g.left(c)));
    for (int r = g.row_of(b.y); r <= g.row_of(b.y + b.h - 1); ++r) {
      const double oy = std::min(b.y + b.h, double(g.bottom(r) + g.tile_h)) - std::max(b.y, double(g.bottom(r)));
      if (ox > 0 && oy > 0) {
        visit(g.tile(c, r), ox * (oy / double(g.row_h)) / double(g.site));
      }
    }
  }
}
// Whether the density limits count this cell. What is FIXED has taken its sites from the supply.
bool takes_sites(const Design&, size_t component);
// Repeaters and the cells of the clock tree may also take the macro margins, other cells may not. So the other cells must fit in the free
// sites, and all of them in both. Returns how full the fuller of the two is.
double site_fill(double all, double repeaters, double free, double margin);
struct Site_use {
  std::vector<bool> repeater;            // per component: a cell that may stand in a margin (gcell::placed_late)
  std::vector<double> margin;            // per tile: the sites that only repeaters may take
  std::vector<double> cells, repeaters;  // per tile: every cell split over the tiles that it overlaps, and the repeaters among them
  // How full the tiles within `reach` of this one are together. None where no cell can be.
  std::optional<double> density(const Grid&, int tile, int reach) const;
};
// The legalizer moves the cells of a tile into the ones around it. So the sites of 5 x 5 tiles have to hold their cells.
inline constexpr int kDensityReach = 2;
Site_use site_use(const Design&, const Grid&, const Clock_charge&);
double clock_buffer_sites(const Design&, const Grid&);  // of one buffer of the clock charge

// ---------------------------------------------------------------- the global router
// A net routed over the tile grid: a tree of tile edges joining its endpoint tiles by shortest paths on the edges
// with room. An edge carries at most a share of the narrower tile's tracks in its direction, the fuller an edge the
// costlier, most critical nets first.
struct Global_tree;
struct Global_net {
  int net = -1;
  double crit = 0;             // order: highest first, then the short nets
  std::vector<int> endpoints;  // distinct tiles, the driver's first
  // Every pin, the driver's first: its access position (DEF DBU) and tile. With them the tree's topology is made on the
  // pins themselves, the one tree both routers follow (the detailed router gets it in the gcell hints). Empty: the
  // topology is made on the endpoint tiles.
  std::vector<std::pair<int64_t, int64_t>> pin_xy;
  std::vector<int> pin_tile;
  const gcell::Hints::Net* retained = nullptr;
  const Global_tree* before = nullptr;  // its way in an earlier route with the same endpoints
  bool repeated = false;                // long enough for repeaters: pays the price of Crossing
  bool source_carries = false;          // its source may drive all of it within the Liberty limits
  double source_max_ff = 0;             // the root also has a load limit after only some sinks are buffered
  double source_max_ps = 0;
};
// What the way of a long net costs on top of its length where no buffer can stand, per edge (keyed by its left / lower tile): the delay of
// the bare wire there against that of a wire with repeaters. So a net goes around a macro when that is sooner.
struct Crossing {
  std::vector<float> h, v;  // empty: a buffer can stand everywhere
};
Crossing crossing_price(const Grid&, const Legroute_options::Buffer_drive&);
Legroute_cut_check box_cuts(const std::vector<long>& column_tracks, const std::vector<long>& row_tracks, const std::vector<std::array<int, 4>>& net_boxes);
struct Global_tree {
  bool routed = false;
  std::vector<std::pair<int, int>> edges;  // adjacent tile pairs, lower tile first
  Steiner_topology steiner;                // on Global_net::pin_xy, when a pattern route followed it (empty: a maze tree)
  bool maze = false;                       // the tree came from the maze
  bool no_pattern = false;                 // ... because no straight, L or Z route of its topology fit (not: a wide net)
  bool search_limited = false;
  bool topology_disconnected = false;  // exact only in the current coarse capacity graph
  size_t last_attempt_pops = 0, search_pops = 0, search_attempts = 0;
};
// The trees of the last route that buffers were planned on, by net, for the pins in these tiles.
struct Route_memo {
  std::array<int64_t, 6> grid{};
  std::unordered_map<Name, std::pair<std::vector<int>, Global_tree>> trees;
};
struct Global_routes {
  std::vector<Global_tree> trees;                  // per Global_net
  size_t unrouted = 0;                             // nets without a path
  size_t overflow_edges = 0, overflow_tracks = 0;  // edges over their share after the rounds, by how much
  size_t overflow_edges_h = 0, overflow_edges_v = 0, overflow_tracks_h = 0, overflow_tracks_v = 0;
  unsigned rounds = 0;   // negotiation rounds run
  bool stalled = false;  // negotiation stopped: a round cut the overflow tracks by under 2%
  size_t search_pops = 0, search_pushes = 0, search_restarts = 0;
  size_t search_limited = 0;
  size_t topology_disconnected = 0;  // final nets rejected by the static capacity precheck
  size_t pattern_attempts = 0, pattern_completed = 0, pattern_fallbacks = 0;
  size_t pattern_work = 0, pattern_work_limited = 0;
  size_t monotone_reroutes = 0, monotone_cells = 0;
  size_t detours = 0;  // nets moved off a full edge after the negotiation
  // rescue_pops: the nets still without a route because their search ran out of pops, searched once more at the end
  // with that budget; how many were tried and how many it connected
  size_t rescue_attempts = 0, rescue_connected = 0;
  double seconds = 0;
};
// cap_h[t], cap_v[t]: the tile's tracks per direction; margin_tiles: the search box around a net's endpoints; rounds:
// negotiation rounds (rip-up and reroute of the nets on edges over their share; 0: a full edge is closed, one pass)
Global_routes global_route(const Grid&, const std::vector<int>& cap_h, const std::vector<int>& cap_v, double share, const std::vector<Global_net>&,
                           unsigned margin_tiles, unsigned rounds, size_t net_pops = 0, double astar_weight = 1, bool pattern_seed = false,
                           unsigned rip_window = 0, size_t rescue_pops = 0, const Crossing* crossing = nullptr);
// Residual resources include all other nets and previously accepted buffer trees.
struct Buffer_resources {
  std::vector<int> edge_limit, edge_use;  // east, north per tile
  std::vector<double> free_sites, free_pins;
  std::vector<double> window_sites;  // remaining sites in the real verdict's five-by-five density windows
  double critical_slack_ps = -std::numeric_limits<double>::infinity();  // the most slack a critical net has: a sink below it is critical
  const char* refusal = nullptr;  // final blocking constraint for the current tree, if any
};
struct Buffer_fit {
  gcell::Buffer_topology topology;
  std::vector<std::string> masters;
  std::vector<std::vector<int>> stage_edges;  // branches in postorder, then source
  std::map<int, double> sites;
  std::map<int, int> tracks, pins;
  std::vector<double> arrival_ps;
  gcell::Buffer_assignment::Segments segments;
  double area = 0, excess = 0, pressure = 0, electrical_excess = 0;
  double peak_share = 0;  // fraction of remaining sites or access pins consumed at the busiest tile
  double crowding = 0;  // sites and pins that single tiles lack. The density windows are the limit, a tile alone is not.
  std::map<int, double> window_charge;
  bool capacity_fit = true, alternate = false, regrouped = false, recovered_forks = false;
  unsigned tight_resources = 0;  // edges, sites or pin access with no room for another track or minimum buffer
  int farthest_split_tiles = 0, old_parent_tile = -1, new_parent_tile = -1;
  double max_added_ps = 0;
  size_t moved_sink = 0;
  size_t direct_sinks = 0;    // critical sinks kept off the fanout stages (0: the balanced tree)
  double direct_gain_ps = 0;  // modeled worst-slack gain of that shape over the balanced tree
  bool timed = false;         // the slack-driven tree replaced the counted one
  double timed_gain_ps = 0;   // its modeled worst-slack gain over the tree it replaced
};
// The tree that a net has in the plan under revision.
struct Standing_tree {
  const gcell::Buffer_assignment* tree = nullptr;
  enum class Change : uint8_t {
    none,    // it stays as it is
    faster,  // a tree with a better worst slack replaces it
    less     // it may give slack for room
  } change = Change::none;
};
std::optional<Buffer_fit> choose_buffer_tree(const Grid&, const Global_net&, const Global_tree&, const Legroute_options::Buffer_drive&,
                                             const std::vector<double>& sink_ff, double source_ohm, double base_area, size_t remaining, double area_budget,
                                             Buffer_resources&, std::span<const double> sink_slack_ps = {},
                                             const Standing_tree& standing = {});
// The worst slack of a net whose source drives it alone.
double unbuffered_slack(const Grid&, const Global_net&, const Global_tree&, const Legroute_options::Buffer_drive&, const std::vector<double>& sink_ff,
                        std::span<const double> sink_slack_ps, double source_ohm);
Legroute_congestion route_congestion(const Design&, const Grid&, const Global_routes&, const std::vector<Global_net>&, const std::vector<int>& cap_h,
                                     const std::vector<int>& cap_v);
}  // namespace livehd::placement::lr
