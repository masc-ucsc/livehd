// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// legroute plan: one global route of a placement on the tile grid, and what it says about routability
// (todo/livehd/2r-route.html). The grid, the capacity, the clock charge, the router and the report; no gate decides
// here whether the placement is accepted: the caller ranks the rounds it measured (Legroute_plan_report::residual).
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>

#include "core/json_util.hpp"
#include "legroute_internal.hpp"
#include "row_occupancy.hpp"

namespace livehd::placement {
void validate_legroute_options(const Legroute_options& o) {
  const auto fail = [](const char* what) { throw std::invalid_argument(std::string("legroute: ") + what); };
  if (!std::isfinite(o.capacity_share) || !(o.capacity_share > 0) || o.capacity_share > 1) {
    fail("capacity_share must be in (0, 1]");
  }
  if (!std::isfinite(o.global_astar_weight) || o.global_astar_weight < 1) {
    fail("global_astar_weight must be finite and at least 1");
  }
  if (!std::isfinite(o.crit_window_ps) || !(o.crit_window_ps > 0)) {
    fail("crit_window_ps must be positive");
  }
  if (!o.rib_tiles) {
    fail("rib_tiles must be positive");
  }
  if (!std::isfinite(o.real_share) || o.real_share < 0 || o.real_share > 1) {
    fail("real_share must be 0 (auto) or in (0, 1]");
  }
}

Legroute_options resolved_legroute_options(const Legroute_options& o, const physical::Tech_profile* profile) {
  auto out = o;
  if (o.share_from_profile && profile && profile->route_layer_adjustment > 0) {
    out.capacity_share = 1.0 - profile->route_layer_adjustment;
  }
  if (o.pg_partial_from_profile && profile && profile->legroute_pg_partial_tracks) {
    out.pg_partial_tracks = true;
  }
  return out;
}

Legroute_options real_capacity_options(const Legroute_options& o) {
  auto out               = o;
  out.pg_partial_tracks  = true;
  out.share_from_profile = o.real_share <= 0;
  if (o.real_share > 0) {
    out.capacity_share = o.real_share;
  }
  out.global_rip_window = std::max(1u, o.global_rip_window);
  return out;
}

double legroute_real_share(const Legroute_options& o, const physical::Tech_profile* profile) {
  if (o.real_share > 0) {
    return o.real_share;
  }
  return profile && profile->route_layer_adjustment > 0 ? 1.0 - profile->route_layer_adjustment : o.capacity_share;
}

namespace {
// Shift a cell only into a nearby gcell with a full complement of unblocked sites. With no
// site assignment yet, charge its whole footprint and all its pins to that destination.
std::vector<Legroute_plan_report::Pin_move> spread_full_pins(const lr::Design& d, const lr::Grid& g,
                                                             const std::vector<unsigned>& cell_pins,
                                                             const std::vector<int>& cell_tile,
                                                             std::vector<double> available_pins,
                                                             std::vector<double> occupied_sites) {
  std::vector<Legroute_plan_report::Pin_move> moves;
  for (int c : d.movable) {
    const int    source = cell_tile[c];
    const double pins   = cell_pins[c];
    if (source < 0 || available_pins[source] >= 0 || pins == 0) {
      continue;
    }
    const auto& pos  = d.fp.components[c].place;
    const auto& m    = *d.macro[c];
    const bool  swap = physical::swaps_axes(pos.orientation);
    const auto  w    = std::llround((swap ? m.height : m.width) * g.dbu);
    const auto  h    = std::llround((swap ? m.width : m.height) * g.dbu);
    if (w > g.tile_w || h > g.tile_h) {
      continue;
    }
    const double sites = double(w) * h / (double(g.site) * g.row_h);
    const int    col = g.col(source), row = g.row(source);
    int          best = -1;
    int64_t      best_x = 0, best_y = 0, best_distance = INT64_MAX;
    for (int y = std::max(0, row - 2); y <= std::min(g.rows - 1, row + 2); ++y) {
      for (int x = std::max(0, col - 2); x <= std::min(g.cols - 1, col + 2); ++x) {
        const int t = g.tile(x, y);
        if (g.placeable_sites[t] != int64_t(g.sites) * g.rows_per_tile || available_pins[t] < pins
            || occupied_sites[t] + sites > g.placeable_sites[t]) {
          continue;
        }
        const int64_t nx = std::clamp<int64_t>(pos.x, g.left(x), g.left(x) + g.tile_w - w);
        const int64_t ny = std::clamp<int64_t>(pos.y, g.bottom(y), g.bottom(y) + g.tile_h - h);
        const int64_t distance = std::abs(nx - pos.x) + std::abs(ny - pos.y);
        if (distance < best_distance) {
          best = t;
          best_x = nx;
          best_y = ny;
          best_distance = distance;
        }
      }
    }
    if (best >= 0) {
      moves.push_back({size_t(c), best_x, best_y});
      available_pins[source] += pins;
      available_pins[best]   -= pins;
      occupied_sites[best]   += sites;
    }
  }
  return moves;
}

// The final local repair (Legroute_options::repair_moves): cells out of the gcells over a real pin capacity (pins per
// free site) and out of the 5 x 5 windows over a real cell density, each to the nearest gcell within `reach` that has
// at least three quarters of its sites free of blockages (fixed taps take a few), room for the cell's sites, pin room for all its
// pins, and leaves every 5 x 5 window around it within its free area. Deterministic (fixed orders, ties by index) and bounded by
// `max_moves`.
struct Repair_state {
  std::vector<int>    pin_start, pin_tile;  // per component (CSR): the access tile of each connected pin
  std::vector<double> available;            // pins a gcell still takes (negative: over its real capacity)
  std::vector<double> overlap;              // the cell sites over each gcell (each cell split over the gcells it covers)
};

std::vector<Legroute_plan_report::Pin_move> repair_full_gcells(const lr::Design& d, const lr::Grid& g, Repair_state s,
                                                               size_t max_moves, int reach, size_t* left) {
  std::vector<Legroute_plan_report::Pin_move> moves;
  const int                                   n         = int(g.size());
  const auto                                  full_room = int64_t(g.sites) * g.rows_per_tile;
  const auto                                  window    = [&](int t, auto&& f) {
    const int c = g.col(t), r = g.row(t);
    for (int y = std::max(0, r - 2); y <= std::min(g.rows - 1, r + 2); ++y) {
      for (int x = std::max(0, c - 2); x <= std::min(g.cols - 1, c + 2); ++x) {
        f(g.tile(x, y));
      }
    }
  };
  std::vector<double> win_cells(size_t(n), 0), win_room(size_t(n), 0);
  for (int t = 0; t < n; ++t) {
    window(t, [&](int u) {
      win_cells[size_t(t)] += s.overlap[size_t(u)];
      win_room[size_t(t)]  += double(g.placeable_sites[size_t(u)]);
    });
  }
  // the verdict's density term: only gcells with free sites are judged; a hair over 1.0 is rounding
  const auto density_over
      = [&](int t) { return g.placeable_sites[size_t(t)] > 0 && win_cells[size_t(t)] > win_room[size_t(t)] * (1.0 + 1e-6); };
  struct Box {
    int64_t x = 0, y = 0, w = 0, h = 0;
  };
  std::vector<Box>  box(d.fp.components.size());
  std::vector<char> moved(d.fp.components.size(), 0);
  for (const int c : d.movable) {
    const auto& pos  = d.fp.components[size_t(c)].place;
    const auto& m    = *d.macro[size_t(c)];
    const bool  swap = physical::swaps_axes(pos.orientation);
    box[size_t(c)]
        = {pos.x, pos.y, std::llround((swap ? m.height : m.width) * g.dbu), std::llround((swap ? m.width : m.height) * g.dbu)};
  }
  // the sites of a cell over each gcell it covers, as the verdict splits it
  const auto spread = [&](const Box& b, double sign) {
    const double x0 = double(b.x), y0 = double(b.y), w = double(b.w), h = double(b.h);
    for (int gc = g.col_of(x0); gc <= g.col_of(x0 + w - 1); ++gc) {
      const double ox = std::min(x0 + w, double(g.left(gc) + g.tile_w)) - std::max(x0, double(g.left(gc)));
      for (int gr = g.row_of(y0); gr <= g.row_of(y0 + h - 1); ++gr) {
        const double oy = std::min(y0 + h, double(g.bottom(gr) + g.tile_h)) - std::max(y0, double(g.bottom(gr)));
        if (ox > 0 && oy > 0) {
          const double a        = sign * ox * (oy / double(g.row_h)) / double(g.site);
          const int    t        = g.tile(gc, gr);
          s.overlap[size_t(t)] += a;
          window(t, [&](int u) { win_cells[size_t(u)] += a; });
        }
      }
    }
  };
  const auto try_move = [&](int c) {
    if (moves.size() >= max_moves || moved[size_t(c)]) {
      return false;
    }
    const auto& b    = box[size_t(c)];
    const auto  pins = double(s.pin_start[size_t(c) + 1] - s.pin_start[size_t(c)]);
    if (b.w <= 0 || b.h <= 0 || b.w > g.tile_w || b.h > g.tile_h) {
      return false;
    }
    const double sites = double(b.w) * double(b.h) / (double(g.site) * double(g.row_h));
    const int    col = g.col_of(double(b.x) + double(b.w) / 2), row = g.row_of(double(b.y) + double(b.h) / 2);
    int          best   = -1;
    int64_t      best_x = 0, best_y = 0, best_distance = INT64_MAX;
    // within reach first; a cell with no destination there (a sliver of free rows between two macro halos, whose
    // nearest whole free gcells are past the macros) looks once more within four times the reach
    for (int r = reach; best < 0 && r <= 4 * reach; r *= 4) {
      for (int y = std::max(0, row - r); y <= std::min(g.rows - 1, row + r); ++y) {
        for (int x = std::max(0, col - r); x <= std::min(g.cols - 1, col + r); ++x) {
          const int  t    = g.tile(x, y);
          const auto room = g.placeable_sites[size_t(t)];
          // a destination keeps at least three quarters of its sites (fixed tap cells take a few on Sky130); a
          // whole free gcell takes the cell at its nearest point, one with a few sites taken at its centre (clear of a
          // blocked strip along an edge)
          if (4 * room < 3 * full_room || s.overlap[size_t(t)] + sites > double(room)
              || (pins > 0 && s.available[size_t(t)] < pins)) {
            continue;
          }
          const bool    whole = room == full_room;
          const int64_t nx
              = whole ? std::clamp<int64_t>(b.x, g.left(x), g.left(x) + g.tile_w - b.w) : g.left(x) + (g.tile_w - b.w) / 2;
          const int64_t ny
              = whole ? std::clamp<int64_t>(b.y, g.bottom(y), g.bottom(y) + g.tile_h - b.h) : g.bottom(y) + (g.tile_h - b.h) / 2;
          const int64_t distance = std::abs(nx - b.x) + std::abs(ny - b.y);
          if (distance >= best_distance) {
            continue;
          }
          bool fits = true;  // every 5 x 5 window around the destination stays within its free area
          window(t, [&](int u) {
            fits
                = fits && (g.placeable_sites[size_t(u)] <= 0 || win_cells[size_t(u)] + sites <= win_room[size_t(u)] * (1.0 - 1e-6));
          });
          if (fits) {
            best          = t;
            best_x        = nx;
            best_y        = ny;
            best_distance = distance;
          }
        }
      }
    }
    if (best < 0) {
      return false;
    }
    for (int p = s.pin_start[size_t(c)]; p < s.pin_start[size_t(c) + 1]; ++p) {
      s.available[size_t(s.pin_tile[size_t(p)])] += 1;
      s.pin_tile[size_t(p)]                       = best;
    }
    s.available[size_t(best)] -= pins;
    spread(b, -1);
    box[size_t(c)].x = best_x;
    box[size_t(c)].y = best_y;
    spread(box[size_t(c)], +1);
    moved[size_t(c)] = 1;
    moves.push_back({size_t(c), best_x, best_y});
    return true;
  };
  // 1. pins: the gcells over, the most over first; in each, the cells with the most pins there first
  {
    std::vector<int> over;
    for (int t = 0; t < n; ++t) {
      if (s.available[size_t(t)] < 0) {
        over.push_back(t);
      }
    }
    std::ranges::stable_sort(over, [&](int a, int b) { return s.available[size_t(a)] < s.available[size_t(b)]; });
    std::vector<std::pair<int, int>> tile_cell;  // (over gcell, component), one entry per pin there
    std::vector<char>                is_over(size_t(n), 0);
    for (const int t : over) {
      is_over[size_t(t)] = 1;
    }
    for (const int c : d.movable) {
      for (int p = s.pin_start[size_t(c)]; p < s.pin_start[size_t(c) + 1]; ++p) {
        if (is_over[size_t(s.pin_tile[size_t(p)])]) {
          tile_cell.emplace_back(s.pin_tile[size_t(p)], c);
        }
      }
    }
    std::ranges::sort(tile_cell);
    for (const int t : over) {
      std::vector<std::pair<int, int>> candidates;  // (-pins in t, component)
      for (auto it = std::ranges::lower_bound(tile_cell, std::pair{t, INT_MIN}); it != tile_cell.end() && it->first == t;) {
        const int c = it->second;
        int       k = 0;
        for (; it != tile_cell.end() && it->first == t && it->second == c; ++it) {
          ++k;
        }
        candidates.emplace_back(-k, c);
      }
      std::ranges::sort(candidates);
      for (const auto& [k, c] : candidates) {
        if (s.available[size_t(t)] >= 0 || moves.size() >= max_moves) {
          break;
        }
        try_move(c);
      }
    }
  }
  // 2. density: the windows over, the worst first; in each, the cells nearest the window's edge first
  {
    std::vector<std::vector<int>> by_tile(static_cast<size_t>(n));
    for (const int c : d.movable) {
      if (!moved[size_t(c)]) {
        const auto& b = box[size_t(c)];
        by_tile[size_t(g.tile_of(double(b.x) + double(b.w) / 2, double(b.y) + double(b.h) / 2))].push_back(c);
      }
    }
    std::vector<int> over;
    for (int t = 0; t < n; ++t) {
      if (density_over(t)) {
        over.push_back(t);
      }
    }
    std::ranges::stable_sort(over, [&](int a, int b) {
      return win_cells[size_t(a)] / win_room[size_t(a)] > win_cells[size_t(b)] / win_room[size_t(b)];
    });
    for (const int t : over) {
      if (!density_over(t) || moves.size() >= max_moves) {
        continue;
      }
      std::vector<std::pair<int, int>> candidates;  // (Chebyshev distance to the window's edge, component)
      window(t, [&](int u) {
        const int edge = 2 - std::max(std::abs(g.col(u) - g.col(t)), std::abs(g.row(u) - g.row(t)));
        for (const int c : by_tile[size_t(u)]) {
          candidates.emplace_back(edge, c);
        }
      });
      std::ranges::sort(candidates);
      for (const auto& [edge, c] : candidates) {
        if (!density_over(t) || moves.size() >= max_moves) {
          break;
        }
        try_move(c);
      }
    }
  }
  if (left) {
    *left = 0;
    for (int t = 0; t < n; ++t) {
      *left += s.available[size_t(t)] < 0 || density_over(t);
    }
  }
  return moves;
}
}  // namespace

Legroute_plan_report legroute_plan(const physical::Technology& tech, physical::Floorplan& fp, const timing::Feedback& timing,
                                   const Legroute_options& requested, const Legroute_power& power,
                                   const physical::Tech_profile* profile, size_t net_pops, Legroute_congestion* congestion,
                                   std::ostream* tree_report, gcell::Hints* hints, Legroute_cut_check* cut) {
  const auto start = lr::Clock::now();
  validate_legroute_options(requested);
  const auto options
      = resolved_legroute_options(requested, profile ? profile : physical::detect_tech_profile(tech, physical::Tech_policy::route));
  auto                 d = lr::build_design(tech, fp, timing, options, profile);
  auto                 g = lr::build_grid(d, power);
  Legroute_plan_report out;
  out.local_soft           = options.local_soft;
  out.local_soft_keep_hard = options.local_soft_keep_hard;
  Legroute_congestion cut_grid;
  if (cut && !congestion) {
    congestion = &cut_grid;
  }
  if (congestion) {
    *congestion = {};
  }
  // PG geometry comes from the DEF's special nets, or from the generated grid the caller stored in `power` (its
  // shapes in power.obstacles, which build_grid deducts; ownership in power.power_nets)
  const auto has_pg = [](const std::vector<physical::Net>& nets) {
    return std::ranges::any_of(nets,
                               [](const auto& net) { return (net.use == "POWER" || net.use == "GROUND") && !net.wires.empty(); });
  };
  out.pg_planned = power.planned && !power.obstacles.empty();
  out.pg_missing = !has_pg(fp.special_nets) && power.power_nets.empty() && !out.pg_planned;  // generated nets are PG
  if (out.pg_missing) {
    std::fprintf(stderr,
                 "legroute plan: no power grid in the floorplan or the generated grid; routing capacities carry no "
                 "power budget\n");
  }
  auto [cap_h, cap_v] = lr::transit_capacity(g);
  for (size_t l = 0; l < g.layers.size(); ++l) {
    size_t tracks = 0;
    for (const auto capacity : g.cap[l]) {
      tracks += size_t(capacity);
    }
    out.layers.push_back({g.layers[l].name, g.layers[l].horizontal, tracks});
  }
  // The clock budget: at least a flat reservation (a spine track per tile, a rib track every rib_tiles rows), and
  // the estimated spine tree where it takes more
  // the rib spacing is physical: rib_tiles counts gcells 2 rows tall, so a taller gcell takes a rib more often
  const unsigned rib = std::max(1u, options.rib_tiles * 2 / std::max(1u, g.rows_per_tile));
  const auto clock = options.clock_charge ? lr::clock_tree_charge(d, g, rib)
                                          : lr::Clock_charge{std::vector<int>(g.size(), 0), std::vector<int>(g.size(), 0)};
  for (size_t t = 0; t < g.size(); ++t) {
    if (options.clock_charge) {
      cap_v[t] -= std::max(1, clock.v[t]);
      cap_h[t] -= std::max(int(g.row(int(t)) % rib == 0), clock.h[t]);
    }
    cap_h[t] = std::max(0, cap_h[t]);
    cap_v[t] = std::max(0, cap_v[t]);
  }
  std::vector<uint32_t> hard_pins;  // per tile
  if (options.hard_pin_limit != 0 && !g.layers.empty()) {
    const auto& low = g.layers[0];
    out.hard_pin_limit = options.hard_pin_limit > 0
                             ? options.hard_pin_limit * double(std::max(1u, options.tile_rows) * std::max(1u, options.tile_flops)) / 4.0
                             : std::floor(double(low.horizontal ? g.tile_h : g.tile_w) / double(low.pitch) / 2.0);
    hard_pins.assign(g.size(), 0);
    for (const auto& net : d.nets) {
      if (net.power) {
        continue;
      }
      for (const auto& pin : net.pins) {
        if (pin.comp < 0 || pin.output || pin.clock || !pin.lef || pin.lef->shapes.empty()
            || !d.macro[size_t(pin.comp)]->klass.starts_with("CORE")) {
          continue;
        }
        double lo = 1e18, hi = -1e18;  // the pin's extent across the lowest routed layer's tracks
        for (const auto& shape : pin.lef->shapes) {
          lo = std::min(lo, low.horizontal ? shape.rect.yl : shape.rect.xl);
          hi = std::max(hi, low.horizontal ? shape.rect.yh : shape.rect.xh);
        }
        if ((hi - lo) * double(d.fp.dbu) <= 1.2 * double(low.pitch)) {
          const auto access = lr::physical_pin_access(d, g, pin);
          ++hard_pins[size_t(access.tile)];
        }
      }
    }
    size_t total = 0;
    // the real capacity (B5, p5g): the via landings the lowest routed layer has in the gcell, its free tracks (after the
    // power rails) times one landing every two pitches of the layer above along the gcell. One landing per track (the
    // tracks across the gcell, 32 on a Sky130 4 x 2 gcell) refused OpenROAD's routed Sky130 ternip (55 gcells, up to 45
    // hard pins) and minimax / NVDLA partition_a; OpenROAD routes them completely.
    const double along_low = double(low.horizontal ? g.tile_w : g.tile_h);
    const double per_track = g.layers.size() > 1
                                 ? std::max(1.0, std::floor(along_low / (2.0 * double(std::max<int64_t>(1, g.layers[1].pitch)))))
                                 : 1.0;
    const auto   hard_real = [&](size_t t) { return std::max(1.0, double(g.cap[0][t]) * per_track); };
    for (size_t t = 0; t < hard_pins.size(); ++t) {
      const auto n  = hard_pins[t];
      total        += n;
      if (double(n) > out.hard_pin_limit) {
        ++out.hard_pin_gcells;
        out.hard_pin_excess += size_t(std::ceil(double(n) - out.hard_pin_limit));
      }
      const double use   = double(n) / hard_real(t);
      out.hard_pin_peak  = std::max(out.hard_pin_peak, use);
      if (use > 1.0) {
        ++out.hard_pin_full_gcells;
        out.full_gcells.push_back({"hard_pins", g.col(int(t)), g.row(int(t)), double(g.cx(g.col(int(t)))) / double(g.dbu),
                                   double(g.cy(g.row(int(t)))) / double(g.dbu), use});
      }
    }
    std::fprintf(stderr,
                 "legroute plan: %zu hard pins (inputs one %s track across); %zu gcells over the limit of %.0f, by %zu pins\n",
                 total,
                 low.name.c_str(),
                 out.hard_pin_gcells,
                 out.hard_pin_limit,
                 out.hard_pin_excess);
  }
  // Per-gcell cell density and pin densities (pins per placeable site), with their spread over the occupied gcells.
  std::vector<double> gcell_use(g.size(), 0);  // the worst ratio to a limit, per tile
  {
    // the profile of the process, whichever policies it states (a profile may state a power-grid strategy alone)
    const auto* tech_profile = physical::detect_tech_profile(tech, physical::Tech_policy::route);
    if (!tech_profile) {
      tech_profile = physical::detect_tech_profile(tech, physical::Tech_policy::power_grid);
    }
    const double internal_limit = options.internal_pin_limit >= 0 ? options.internal_pin_limit
                                  : tech_profile                  ? tech_profile->gcell_internal_pins
                                                                  : 0.0;
    const double external_limit = options.external_pin_limit >= 0 ? options.external_pin_limit
                                  : tech_profile                  ? tech_profile->gcell_external_pins
                                                                  : 0.0;
    std::vector<double> sites(g.size(), 0), internal(g.size(), 0), external(g.size(), 0), overlap_sites(g.size(), 0);
    std::vector<unsigned> fixed_pins(g.logic_sites.size(), 0);
    std::vector<bool>     fixed_logic(d.fp.components.size(), false);
    for (size_t c = 0; c < d.fp.components.size(); ++c) {
      const auto& comp = d.fp.components[c];
      const auto* m    = d.macro[c];
      if (!fixed_pins.empty()) {
        fixed_logic[c] = frame_role(tech, comp) == Frame_role::fixed_logic;
      }
      if (!m || !m->klass.starts_with("CORE") || comp.place.status == physical::Status::FIXED || comp.place.status == physical::Status::LOCKED) {
        continue;
      }
      const bool   swap = physical::swaps_axes(comp.place.orientation);
      const double w = (swap ? m->height : m->width) * d.fp.dbu, h = (swap ? m->width : m->height) * d.fp.dbu;
      // the whole cell in the gcell of its centre, as its pins (physical_pin_access) and the router's binding
      const auto   tile  = size_t(g.tile_of(double(comp.place.x) + w / 2, double(comp.place.y) + h / 2));
      const double rows  = std::max(1.0, std::round(h / double(g.row_h)));
      sites[tile]        += w * rows / double(g.site);
      // the real-capacity density (B5): the cell split over every gcell it overlaps
      const double x0 = double(comp.place.x), y0 = double(comp.place.y);
      for (int gc = g.col_of(x0); gc <= g.col_of(x0 + w - 1); ++gc) {
        const double ox = std::min(x0 + w, double(g.left(gc) + g.tile_w)) - std::max(x0, double(g.left(gc)));
        for (int gr = g.row_of(y0); gr <= g.row_of(y0 + h - 1); ++gr) {
          const double oy = std::min(y0 + h, double(g.bottom(gr) + g.tile_h)) - std::max(y0, double(g.bottom(gr)));
          if (ox > 0 && oy > 0) {
            overlap_sites[size_t(g.tile(gc, gr))] += ox * (oy / double(g.row_h)) / double(g.site);
          }
        }
      }
    }
    std::vector<unsigned> cell_pins(options.spread_full_pins ? d.fp.components.size() : 0, 0);
    std::vector<int>      cell_tile(cell_pins.size(), -1);
    std::vector<std::pair<int, int>> repair_pins;  // (component, access tile) of each connected cell pin (repair_moves)
    for (const auto& net : d.nets) {
      if (net.power || net.pins.size() < 2) {
        continue;
      }
      std::vector<int> tiles;
      for (const auto& pin : net.pins) {
        tiles.push_back(lr::physical_pin_access(d, g, pin).tile);
      }
      const bool local = std::ranges::all_of(tiles, [&](int t) { return t == tiles.front(); });
      for (size_t i = 0; i < net.pins.size(); ++i) {
        if (net.pins[i].comp >= 0 && d.macro[size_t(net.pins[i].comp)]->klass.starts_with("CORE")) {
          (local ? internal : external)[size_t(tiles[i])] += 1;
          if (!cell_pins.empty()) {
            ++cell_pins[net.pins[i].comp];
            cell_tile[net.pins[i].comp] = tiles[i];
          }
          if (options.repair_moves > 0) {
            repair_pins.emplace_back(net.pins[i].comp, tiles[i]);
          }
          if (fixed_logic[size_t(net.pins[i].comp)]) {
            ++fixed_pins[size_t(tiles[i])];
          }
        }
      }
    }
    std::vector<double> dens, in, ex;
    for (size_t t = 0; t < g.size(); ++t) {
      const double room = double(g.placeable_sites[t]);
      if (room <= 0 || sites[t] <= 0) {
        continue;
      }
      const double dv = sites[t] / room;
      const double iv = internal[t] / room, ev = external[t] / room;
      dens.push_back(dv);
      in.push_back(iv);
      ex.push_back(ev);
      double worst = 0;
      if (options.cell_density_limit > 0) {
        out.density_gcells += dv > options.cell_density_limit;
        worst               = std::max(worst, dv / options.cell_density_limit);
      }
      if (internal_limit > 0) {
        out.internal_pin_gcells += iv > internal_limit;
        worst                    = std::max(worst, iv / internal_limit);
      }
      if (external_limit > 0) {
        out.external_pin_gcells += ev > external_limit;
        worst                    = std::max(worst, ev / external_limit);
      }
      gcell_use[t] = worst;
    }
    for (size_t t = 0; t < g.size(); ++t) {  // the real capacities (B5): reported, never in the residual
      const double room = double(g.placeable_sites[t]);
      const auto at = [&](const char* term, double value) {
        out.full_gcells.push_back({term,
                                   g.col(int(t)),
                                   g.row(int(t)),
                                   double(g.cx(g.col(int(t)))) / double(g.dbu),
                                   double(g.cy(g.row(int(t)))) / double(g.dbu),
                                   value});
      };
      // Fixed clock-stage cells occupy sites and their pins still need access. Compare all
      // pins with all logic sites, and independently charge movable pins to the free sites.
      const double total_pins = internal[t] + external[t];
      const double all_sites  = g.logic_sites.empty() ? room : double(g.logic_sites[t]);
      if (all_sites > 0) {
        double pins = total_pins / all_sites;
        if (room > 0 && !fixed_pins.empty()) {
          pins = std::max(pins, (total_pins - fixed_pins[t]) / room);
        }
        out.pin_peak = std::max(out.pin_peak, pins);
        if (pins > 1.0) {
          ++out.pin_full_gcells;
          at("pins", pins);
        }
      }
      if (room <= 0) {
        continue;
      }
      // The gate measures a global placement, before the terminal legalizer, which moves cells into the gcells around:
      // a gcell cannot be legalized in place when the cell area of the 5 x 5 gcells around it is over their free area.
      // One gcell alone (density_gcell_*) and 3 x 3 (density_near_*) are reported: on ASAP7 sha3 65 gcells reach 1.61
      // alone and 16 reach 1.07 over 3 x 3 (5 x 5 at most 0.89), and the placement legalizes and routes every net.
      const auto window = [&](int reach) {
        double cells = 0, room_sum = 0;
        for (int dc = -reach; dc <= reach; ++dc) {
          for (int dr = -reach; dr <= reach; ++dr) {
            const int c = g.col(int(t)) + dc, r = g.row(int(t)) + dr;
            if (c >= 0 && c < g.cols && r >= 0 && r < g.rows) {
              cells    += overlap_sites[size_t(g.tile(c, r))];
              room_sum += double(g.placeable_sites[size_t(g.tile(c, r))]);
            }
          }
        }
        return cells / room_sum;
      };
      const double density    = window(2);
      const double near       = window(1);
      out.density_near_peak   = std::max(out.density_near_peak, near);
      out.density_near_full  += near > 1.0 + 1e-6;
      out.density_gcell_full += overlap_sites[t] > room * (1.0 + 1e-6);
      out.density_gcell_peak  = std::max(out.density_gcell_peak, overlap_sites[t] / room);
      out.density_peak        = std::max(out.density_peak, density);
      // a hair over 1.0 is the rounding of split cells and site counts, not a cell that does not fit
      if (density > 1.0 + 1e-6) {
        ++out.density_full_gcells;
        at("density", density);
      }
    }
    if (options.spread_full_pins && out.pin_full_gcells && !out.density_full_gcells && !out.hard_pin_full_gcells) {
      std::vector<double> available(g.size());
      for (size_t t = 0; t < g.size(); ++t) {
        const auto room = g.placeable_sites[t];
        const auto all = g.logic_sites.empty() ? room : g.logic_sites[t];
        const auto supply = room > 0 && !fixed_pins.empty() ? std::min<int64_t>(all, room + fixed_pins[t]) : all;
        available[t] = all > 0 ? double(supply) - internal[t] - external[t] : 0.;
      }
      out.pin_moves = spread_full_pins(d, g, cell_pins, cell_tile, std::move(available), std::move(sites));
    }
    if (options.repair_moves > 0 && (out.pin_full_gcells || out.density_full_gcells)) {
      Repair_state state;
      std::ranges::sort(repair_pins);
      state.pin_start.assign(d.fp.components.size() + 1, 0);
      for (const auto& [c, t] : repair_pins) {
        ++state.pin_start[size_t(c) + 1];
        state.pin_tile.push_back(t);
      }
      for (size_t c = 0; c < d.fp.components.size(); ++c) {
        state.pin_start[c + 1] += state.pin_start[c];
      }
      state.available.assign(g.size(), 0);
      for (size_t t = 0; t < g.size(); ++t) {  // the pins term of the verdict, as room left (spread_full_pins' supply)
        const auto room    = g.placeable_sites[t];
        const auto all     = g.logic_sites.empty() ? room : g.logic_sites[t];
        const auto supply  = room > 0 && !fixed_pins.empty() ? std::min<int64_t>(all, room + fixed_pins[t]) : all;
        state.available[t] = all > 0 ? double(supply) - internal[t] - external[t] : 0.;
      }
      state.overlap = overlap_sites;
      out.repairs   = repair_full_gcells(d,
                                       g,
                                       std::move(state),
                                       options.repair_moves,
                                       int(std::max(1u, options.repair_reach)),
                                       &out.repair_left);
      std::fprintf(stderr,
                   "legroute plan: local repair proposes %zu cell moves (within %u gcells) for %zu gcells over a real pin "
                   "capacity and %zu over a real density; %zu gcells left over by its own count\n",
                   out.repairs.size(),
                   std::max(1u, options.repair_reach),
                   out.pin_full_gcells,
                   out.density_full_gcells,
                   out.repair_left);
    }
    const auto q = [](std::vector<double>& v, double f) {
      if (v.empty()) {
        return 0.0;
      }
      std::ranges::nth_element(v, v.begin() + std::ptrdiff_t(f * double(v.size() - 1)));
      return v[size_t(f * double(v.size() - 1))];
    };
    std::fprintf(stderr,
                 "legroute plan: %zu occupied gcells; cell density p50 %.2f p90 %.2f p95 %.2f p99 %.2f, %zu over %.2f; internal pins per "
                 "site p50 %.3f p95 %.3f p99 %.3f, %zu over %.3f; external pins per site p50 %.3f p95 %.3f p99 %.3f, %zu over %.3f\n",
                 dens.size(), q(dens, .5), q(dens, .9), q(dens, .95), q(dens, .99), out.density_gcells, options.cell_density_limit,
                 q(in, .5), q(in, .95), q(in, .99), out.internal_pin_gcells, internal_limit, q(ex, .5), q(ex, .95), q(ex, .99),
                 out.external_pin_gcells, external_limit);
  }
  if (options.pin_charge > 0 && g.layers.size() >= 2) {
    std::vector<uint32_t> pins(g.size(), 0);
    for (const auto& net : d.nets) {
      if (net.power) {
        continue;
      }
      for (const auto& pin : net.pins) {
        if (pin.comp >= 0 && d.macro[size_t(pin.comp)]->klass.starts_with("CORE")) {
          ++pins[size_t(lr::physical_pin_access(d, g, pin).tile)];
        }
      }
    }
    // the stub on a layer is pin_stub pitches of the other layer long; a track of that layer crosses the whole gcell
    const auto&  low  = g.layers[0];
    const auto&  next = g.layers[1];
    const double per_low  = options.pin_charge * options.pin_stub * double(next.pitch) / double(low.horizontal ? g.tile_w : g.tile_h);
    const double per_next = options.pin_charge * options.pin_stub * double(low.pitch) / double(next.horizontal ? g.tile_w : g.tile_h);
    int64_t      charged_h = 0, charged_v = 0, all_h = 0, all_v = 0;
    for (size_t t = 0; t < g.size(); ++t) {
      all_h += cap_h[t];
      all_v += cap_v[t];
      for (const auto& [layer, per] : {std::pair{&low, per_low}, std::pair{&next, per_next}}) {
        auto&     cap  = layer->horizontal ? cap_h : cap_v;
        const int take = std::min(cap[t], int(std::lround(per * double(pins[t]))));
        cap[t]        -= take;
        (layer->horizontal ? charged_h : charged_v) += take;
      }
    }
    std::fprintf(stderr, "legroute plan: pin charge %lld H / %lld V tile-tracks (%.1f%% / %.1f%% of the capacity; %.3f and %.3f tracks per pin on %s and %s)\n",
                 static_cast<long long>(charged_h), static_cast<long long>(charged_v), all_h > 0 ? 100.0 * double(charged_h) / double(all_h) : 0.0,
                 all_v > 0 ? 100.0 * double(charged_v) / double(all_v) : 0.0, per_low, per_next, low.name.c_str(), next.name.c_str());
  }
  for (const auto& [gcell, tracks] : options.gcell_cuts) {  // the detailed router's failures: fewer nets through here
    if (gcell >= 0 && size_t(gcell) < g.size()) {
      cap_h[size_t(gcell)] = std::max(0, cap_h[size_t(gcell)] - tracks);
      cap_v[size_t(gcell)] = std::max(0, cap_v[size_t(gcell)] - tracks);
    }
  }
  if (options.clock_charge) {
    int64_t charged_v = 0, charged_h = 0, tree_v = 0, tree_h = 0, left_v = 0;
    for (size_t t = 0; t < g.size(); ++t) {
      charged_v += std::max(1, clock.v[t]);
      charged_h += std::max(int(g.row(int(t)) % rib == 0), clock.h[t]);
      tree_v    += clock.v[t];
      tree_h    += clock.h[t];
      left_v    += cap_v[t];
    }
    std::fprintf(
        stderr,
        "legroute plan: clock budget %lld V / %lld H tile-tracks (tree estimate %lld V / %lld H; %.1f%% of the remaining V)\n",
        static_cast<long long>(charged_v),
        static_cast<long long>(charged_h),
        static_cast<long long>(tree_v),
        static_cast<long long>(tree_h),
        left_v > 0 ? 100.0 * double(charged_v) / double(left_v) : 0.0);
  }
  std::vector<lr::Global_net> nets;
  for (size_t n = 0; n < d.nets.size(); ++n) {
    const auto& net = d.nets[n];
    if (!net.routed || net.clock) {
      continue;
    }
    lr::Global_net request;
    request.net  = int(n);
    request.crit = net.crit;
    std::set<int> seen;
    const auto    add = [&](const lr::Pin& pin) {
      const auto access = lr::physical_pin_access(d, g, pin);
      if (seen.insert(access.tile).second) {
        request.endpoints.push_back(access.tile);
      }
      request.pin_xy.emplace_back(int64_t(std::llround(access.x)), int64_t(std::llround(access.y)));
      request.pin_tile.push_back(access.tile);
    };
    if (net.driver >= 0) {
      add(net.pins[size_t(net.driver)]);
    }
    for (size_t i = 0; i < net.pins.size(); ++i) {
      if (int(i) != net.driver) {
        add(net.pins[i]);
      }
    }
    nets.push_back(std::move(request));
  }
  const auto routes = lr::global_route(g,
                                       cap_h,
                                       cap_v,
                                       options.capacity_share,
                                       nets,
                                       options.global_margin,
                                       options.global_rounds,
                                       net_pops,
                                       options.global_astar_weight,
                                       options.global_pattern,
                                       options.global_rip_window,
                                       options.rescue_pops);
  if (tree_report) {
    // Each physical terminal has its own row even when several terminals share a tile.
    // Tile pairs are the coarse tree before any detailed routing or track assignment.
    *tree_report << "net\trecord\tinstance_or_from\tpin_or_to\ttile\n";
    for (size_t i = 0; i < nets.size(); ++i) {
      const auto& net  = d.nets[size_t(nets[i].net)];
      const auto& name = fp.nets[net.frame].name;
      for (const auto& pin : net.pins) {
        *tree_report << name << "\tpin\t" << (pin.comp < 0 ? "PIN" : fp.components[size_t(pin.comp)].name.str()) << '\t'
                     << pin.name << '\t' << lr::physical_pin_access(d, g, pin).tile << '\n';
      }
      const auto& tree = routes.trees[i];
      for (const auto& [a, b] : tree.edges) {
        *tree_report << name << "\tedge\t" << a << '\t' << b << "\t\n";
      }
      *tree_report << name << (tree.routed ? "\trouted\t\t\t\n" : "\tunresolved\t\t\t\n");
    }
    if (!*tree_report) {
      throw std::runtime_error("cannot write legroute trees");
    }
  }
  {
    // the routed demand of each edge (keyed by its left / lower tile) over its real limit (B5, reported only): the real
    // share of the same tracks (p5g: OpenROAD's derate of the platform, Legroute_options::real_share)
    const double real_share
        = legroute_real_share(options, profile ? profile : physical::detect_tech_profile(tech, physical::Tech_policy::route));
    std::vector<size_t> edge_h(g.size(), 0), edge_v(g.size(), 0);
    for (const auto& tree : routes.trees) {
      for (const auto& [a, b] : tree.edges) {
        ++(g.row(a) == g.row(b) ? edge_h : edge_v)[size_t(std::min(a, b))];
      }
    }
    std::vector<double> route_use(g.size(), 0);
    std::vector<char>   route_vertical(g.size(), 0);
    for (int t = 0; t < int(g.size()); ++t) {
      for (const bool h : {true, false}) {
        const int n = h ? (g.col(t) + 1 < g.cols ? t + 1 : -1) : (g.row(t) + 1 < g.rows ? t + g.cols : -1);
        const auto demand = (h ? edge_h : edge_v)[size_t(t)];
        if (n < 0 || demand == 0) {
          continue;
        }
        const auto&  cap   = h ? cap_h : cap_v;
        const int    limit = int(std::floor(real_share * double(std::min(cap[size_t(t)], cap[size_t(n)]))));
        const double use   = limit > 0 ? double(demand) / double(limit) : double(demand) + 1.0;  // no room at all: over 1
        out.route_peak     = std::max(out.route_peak, use);
        if (use > route_use[size_t(t)]) {
          route_use[size_t(t)]      = use;
          route_vertical[size_t(t)] = !h;
        }
      }
      if (route_use[size_t(t)] > 1.0) {
        ++out.route_full_gcells;
        out.full_gcells.push_back({route_vertical[size_t(t)] ? "route_v" : "route_h", g.col(t), g.row(t),
                                   double(g.cx(g.col(t))) / double(g.dbu), double(g.cy(g.row(t))) / double(g.dbu), route_use[size_t(t)]});
      }
    }
    // keep the worst few per term
    std::ranges::stable_sort(out.full_gcells, [](const auto& a, const auto& b) { return a.value > b.value; });
    std::vector<Legroute_plan_report::Gcell_over> kept;
    for (const auto& over : out.full_gcells) {
      if (std::ranges::count_if(kept, [&](const auto& k) { return k.term == over.term; }) < 3) {
        kept.push_back(over);
      }
    }
    out.full_gcells = std::move(kept);
  }
  std::vector<size_t> use_h(g.size()), use_v(g.size());
  for (const auto& tree : routes.trees) {
    for (const auto& [a, b] : tree.edges) {
      ++(g.row(a) == g.row(b) ? use_h : use_v)[size_t(a)];
    }
  }
  if (congestion) {
    *congestion = lr::route_congestion(d, g, routes, nets, cap_h, cap_v);
    if ((!hard_pins.empty() && out.hard_pin_limit > 0) || std::ranges::any_of(gcell_use, [](double v) { return v > 0; })) {
      congestion->hard_pin_use.assign(g.size(), 0);  // x-major, like the other maps
      if (!hard_pins.empty() && out.hard_pin_limit > 0) {
        congestion->hard_pin_ratio.assign(g.size(), 0);
        for (size_t t = 0; t < g.size(); ++t) {
          congestion->hard_pin_ratio[size_t(g.col(int(t))) * size_t(g.rows) + size_t(g.row(int(t)))]
              = double(hard_pins[t]) / out.hard_pin_limit;
        }
      }
      for (size_t t = 0; t < g.size(); ++t) {
        const double hard = !hard_pins.empty() && out.hard_pin_limit > 0 ? double(hard_pins[t]) / out.hard_pin_limit : 0.0;
        congestion->hard_pin_use[size_t(g.col(int(t))) * size_t(g.rows) + size_t(g.row(int(t)))] = std::max(hard, gcell_use[t]);
      }
    }
  }
  if (cut) {
    // A cut bounds this route only for the signal terminals the global router actually has to join.
    // Clock reservations and macro access points already come from the physical plan.
    std::vector<std::array<int, 4>> boxes;
    boxes.reserve(nets.size());
    for (const auto& request : nets) {
      if (request.endpoints.size() < 2) {
        continue;
      }
      std::array<int, 4> box{g.cols, g.rows, -1, -1};
      for (const int tile : request.endpoints) {
        const int x = g.col(tile), y = g.row(tile);
        box = {std::min(box[0], x), std::min(box[1], y), std::max(box[2], x), std::max(box[3], y)};
      }
      boxes.push_back(box);
    }
    *cut = legroute_cut_check(*congestion, boxes);
  }
  const auto pressure = [&](int a, int b) {
    const bool  h     = g.row(a) == g.row(b);
    const auto& cap   = h ? cap_h : cap_v;
    const int   limit = std::max(1, int(std::floor(options.capacity_share * std::min(cap[size_t(a)], cap[size_t(b)]))));
    return std::max(1.0, double((h ? use_h : use_v)[size_t(a)]) / limit);
  };
  const auto cell_tile = [&](int component) {
    const auto& pose  = fp.components[size_t(component)].place;
    const auto& macro = *d.macro[size_t(component)];
    const bool  swap  = physical::swaps_axes(pose.orientation);
    return g.tile_of(pose.x + (swap ? macro.height : macro.width) * fp.dbu / 2, pose.y + (swap ? macro.width : macro.height) * fp.dbu / 2);
  };
  if (hints) {
    // The gcell decisions the detailed router is bound to (todo/livehd/3p-pnrflow.html, B4): the grid, every routed
    // net's gcells (its pins' tiles and the tiles of its tree), every cell's gcell, and the use of each gcell.
    *hints        = {};
    hints->x0     = g.x0;
    hints->y0     = g.y0;
    hints->tile_w = g.tile_w;
    hints->tile_h = g.tile_h;
    hints->cols   = g.cols;
    hints->rows   = g.rows;
    const auto cg = lr::route_congestion(d, g, routes, nets, cap_h, cap_v);  // x-major
    hints->util_h.assign(g.size(), 0);
    hints->util_v.assign(g.size(), 0);
    for (int r = 0; r < g.rows; ++r) {
      for (int c = 0; c < g.cols; ++c) {
        const size_t xm = size_t(c) * size_t(g.rows) + size_t(r), ym = size_t(g.tile(c, r));
        hints->util_h[ym] = xm < cg.horizontal.size() ? float(cg.horizontal[xm]) : 0;
        hints->util_v[ym] = xm < cg.vertical.size() ? float(cg.vertical[xm]) : 0;
      }
    }
    for (size_t n = 0; n < nets.size(); ++n) {
      const auto&       net  = d.nets[size_t(nets[n].net)];
      const auto&       tree = routes.trees[n];
      gcell::Hints::Net hint;
      hint.pins   = uint32_t(net.pins.size());
      hint.gcells = nets[n].endpoints;
      for (const auto& [a, b] : tree.edges) {
        hint.gcells.push_back(a);
        hint.gcells.push_back(b);
        hint.edges.push_back(a);
        hint.edges.push_back(b);
        hint.pressure = std::max(hint.pressure, float(pressure(a, b)));
      }
      std::sort(hint.gcells.begin(), hint.gcells.end());
      hint.gcells.erase(std::unique(hint.gcells.begin(), hint.gcells.end()), hint.gcells.end());
      hint.kind = !tree.routed ? gcell::Hints::unresolved : tree.edges.empty() ? gcell::Hints::single : gcell::Hints::routed;
      hint.no_pattern = tree.routed && tree.maze && tree.no_pattern;
      if (tree.routed && !tree.steiner.locations.empty()) {  // the tree both routers follow
        for (const auto& [x, y] : tree.steiner.locations) {
          hint.tree_xy.push_back(x);
          hint.tree_xy.push_back(y);
        }
        for (const auto& [a, b] : tree.steiner.edges) {
          hint.tree_edges.push_back(int(a));
          hint.tree_edges.push_back(int(b));
        }
        size_t at = 0;  // the request's pin order: the driver, then the others
        const auto pin_hint = [&](const lr::Pin& pin) {
          gcell::Hints::Net::Pin p;
          p.comp   = pin.comp;
          p.name   = pin.comp >= 0 ? std::string(pin.name) : std::string(fp.terminals[size_t(pin.term)].name);
          p.vertex = int(tree.steiner.terminals[at++]);
          hint.tree_pins.push_back(std::move(p));
        };
        if (net.driver >= 0) {
          pin_hint(net.pins[size_t(net.driver)]);
        }
        for (size_t i = 0; i < net.pins.size(); ++i) {
          if (int(i) != net.driver) {
            pin_hint(net.pins[i]);
          }
        }
      }
      hints->nets.emplace(fp.nets[net.frame].name.str(), std::move(hint));
    }
    for (size_t c = 0; c < fp.components.size(); ++c) {
      if (c < d.macro.size() && d.macro[c]) {
        hints->cells.emplace(fp.components[c].name.str(), cell_tile(int(c)));
      }
    }
  }
  out.component_pressure.assign(fp.components.size(), 1);
  std::vector<double> tile_pressure(g.size(), 1);
  std::vector<char>   hot(g.size(), 0);
  for (size_t n = 0; n < nets.size(); ++n) {
    const auto& request = nets[n];
    const auto& net     = d.nets[size_t(request.net)];
    const auto& tree    = routes.trees[n];
    if (!tree.routed) {
      int x0 = g.cols, x1 = -1, y0 = g.rows, y1 = -1;
      for (int tile : request.endpoints) {
        x0 = std::min(x0, g.col(tile));
        x1 = std::max(x1, g.col(tile));
        y0 = std::min(y0, g.row(tile));
        y1 = std::max(y1, g.row(tile));
      }
      out.failures.push_back({net.frame,
                              fp.nets[net.frame].name,
                              net.pins.size(),
                              request.endpoints.size(),
                              std::max(0, x1 - x0),
                              std::max(0, y1 - y0),
                              tree.search_limited,
                              tree.topology_disconnected,
                              tree.last_attempt_pops,
                              tree.search_pops,
                              tree.search_attempts});
      // Every pin of an unresolved net marks its tile (a movable cell: the tile of its centre), also when the
      // search only ran out of budget.
      for (const auto& pin : net.pins) {
        const bool movable = pin.comp >= 0 && d.cell[size_t(pin.comp)] >= 0;
        hot[size_t(movable ? cell_tile(pin.comp) : lr::physical_pin_access(d, g, pin).tile)] = 1;
      }
    }
    // A missing route is an unresolved estimate. Bounded displacement/inflation
    // may change its endpoints; the caller must measure the resulting placement.
    double net_pressure = tree.routed || tree.search_limited ? 1 : 1.5;
    if (!tree.routed && !tree.search_limited) {
      for (int tile : request.endpoints) {
        tile_pressure[size_t(tile)] = std::max(tile_pressure[size_t(tile)], net_pressure);
      }
    }
    for (const auto& [a, b] : tree.edges) {
      const double ratio       = pressure(a, b);
      net_pressure             = std::max(net_pressure, ratio);
      tile_pressure[size_t(a)] = std::max(tile_pressure[size_t(a)], ratio);
      tile_pressure[size_t(b)] = std::max(tile_pressure[size_t(b)], ratio);
    }
    for (const auto& pin : net.pins) {
      if (pin.comp >= 0 && d.cell[size_t(pin.comp)] >= 0) {
        auto& value = out.component_pressure[size_t(pin.comp)];
        value       = std::max(value, net_pressure);
      }
    }
  }
  // Hot transit tiles also push resident cells away, even when the offending
  // nets have no endpoints there. Endpoints above still receive feedback when
  // the hotspot itself has no movable cells.
  std::vector<unsigned> distance(g.size(), std::numeric_limits<unsigned>::max());
  std::vector<int>      queue;
  for (size_t t = 0; t < g.size(); ++t) {
    if (tile_pressure[t] > 1 || hot[t]) {
      distance[t] = 0;
      queue.push_back(int(t));
    }
  }
  out.hot_tiles = queue.size();
  for (size_t k = 0; k < queue.size(); ++k) {
    const int t = queue[k];
    for (int q : {g.col(t) > 0 ? t - 1 : -1,
                  g.col(t) + 1 < g.cols ? t + 1 : -1,
                  g.row(t) > 0 ? t - g.cols : -1,
                  g.row(t) + 1 < g.rows ? t + g.cols : -1}) {
      if (q >= 0 && distance[size_t(q)] == std::numeric_limits<unsigned>::max()) {
        distance[size_t(q)] = distance[size_t(t)] + 1;
        queue.push_back(q);
      }
    }
  }
  out.tile_width_dbu  = g.tile_w;
  out.tile_height_dbu = g.tile_h;
  out.cols            = g.cols;
  out.rows            = g.rows;
  out.component_hot_distance.assign(fp.components.size(), std::numeric_limits<unsigned>::max());
  for (int c : d.movable) {
    const int tile                        = cell_tile(c);
    out.component_pressure[size_t(c)]     = std::max(out.component_pressure[size_t(c)], tile_pressure[size_t(tile)]);
    out.component_hot_distance[size_t(c)] = distance[size_t(tile)];
  }
  out.signals               = nets.size();
  out.timed_signals         = size_t(std::ranges::count_if(nets, [&](const auto& net) {
    return std::isfinite(d.nets[size_t(net.net)].slack);
  }));
  out.unrouted              = routes.unrouted;
  out.overflow_edges        = routes.overflow_edges;
  out.overflow_tracks       = routes.overflow_tracks;
  out.overflow_edges_h      = routes.overflow_edges_h;
  out.overflow_edges_v      = routes.overflow_edges_v;
  out.overflow_tracks_h     = routes.overflow_tracks_h;
  out.overflow_tracks_v     = routes.overflow_tracks_v;
  out.search_pops           = routes.search_pops;
  out.search_limited        = routes.search_limited;
  out.pattern_attempts      = routes.pattern_attempts;
  {
    std::vector<uint32_t> all(g.size(), 0), maze(g.size(), 0);
    for (const auto& tree : routes.trees) {
      if (!tree.routed || tree.edges.empty()) {
        continue;
      }
      ++out.crossing_nets;
      const bool forced = tree.maze && tree.no_pattern;
      out.maze_nets    += forced;
      for (const auto& [a, b] : tree.edges) {
        for (const int t : {a, b}) {
          ++all[size_t(t)];
          maze[size_t(t)] += forced;
        }
      }
    }
    for (size_t t = 0; t < g.size(); ++t) {
      out.maze_gcells += all[t] > 0 && 10 * maze[t] >= all[t];
    }
    if (options.maze_gate_share >= 0) {
      const auto allowed = size_t(std::ceil(options.maze_gate_share * double(out.crossing_nets)));
      out.maze_excess    = out.maze_nets > allowed ? out.maze_nets - allowed : 0;
    }
    if (hints) {
      hints->maze_share.assign(g.size(), 0);
      for (size_t t = 0; t < g.size(); ++t) {
        hints->maze_share[t] = all[t] ? float(maze[t]) / float(all[t]) : 0;
      }
    }
  }
  out.pattern_completed     = routes.pattern_completed;
  out.pattern_fallbacks     = routes.pattern_fallbacks;
  out.pattern_work          = routes.pattern_work;
  out.monotone_reroutes     = routes.monotone_reroutes;
  out.monotone_cells        = routes.monotone_cells;
  out.pattern_work_limited  = routes.pattern_work_limited;
  out.topology_disconnected = routes.topology_disconnected;
  out.rescue_attempts       = routes.rescue_attempts;
  out.rescue_connected      = routes.rescue_connected;
  out.seconds               = lr::seconds_since(start);
  return out;
}

std::string legroute_plan_json(const Legroute_plan_report& r) {
  std::ostringstream out;
  out << std::boolalpha << "{\"pg_missing\":" << r.pg_missing << ",\"pg_planned\":" << r.pg_planned << ",\"signals\":" << r.signals
      << ",\"timed_signals\":" << r.timed_signals << ",\"unrouted\":" << r.unrouted << ",\"search_limited\":" << r.search_limited
      << ",\"topology_disconnected\":" << r.topology_disconnected << ",\"overflow_edges\":" << r.overflow_edges
      << ",\"overflow_tracks\":" << r.overflow_tracks << ",\"overflow\":{\"basis\":\"2d_router_demand_per_direction\""
      << ",\"horizontal\":{\"edges\":" << r.overflow_edges_h << ",\"tracks\":" << r.overflow_tracks_h
      << "},\"vertical\":{\"edges\":" << r.overflow_edges_v << ",\"tracks\":" << r.overflow_tracks_v
      << "}},\"residual\":" << r.residual() << ",\"routing_residual\":" << r.routing_residual()
      << ",\"local_soft\":" << (r.local_soft ? "true" : "false") << ",\"grid\":{\"cols\":" << r.cols << ",\"rows\":" << r.rows
      << ",\"tile_width_dbu\":" << r.tile_width_dbu << ",\"tile_height_dbu\":" << r.tile_height_dbu << "},\"layers\":[";
  for (size_t i = 0; i < r.layers.size(); ++i) {
    const auto& layer = r.layers[i];
    out << (i ? "," : "") << "{\"name\":\"" << json_util::escape(layer.name) << "\",\"direction\":\""
        << (layer.horizontal ? "horizontal" : "vertical") << "\",\"capacity_tracks\":" << layer.capacity_tracks << '}';
  }
  out << "],";
  out << "\"search_pops\":" << r.search_pops << ",\"pattern_attempts\":" << r.pattern_attempts
      << ",\"density_gcells\":" << r.density_gcells << ",\"internal_pin_gcells\":" << r.internal_pin_gcells
      << ",\"external_pin_gcells\":" << r.external_pin_gcells << ",\"hard_pin_limit\":" << r.hard_pin_limit
      << ",\"hard_pin_gcells\":" << r.hard_pin_gcells << ",\"hard_pin_excess\":" << r.hard_pin_excess
      << ",\"real_capacity\":{\"route_full_gcells\":" << r.route_full_gcells << ",\"density_full_gcells\":" << r.density_full_gcells
      << ",\"pin_full_gcells\":" << r.pin_full_gcells << ",\"hard_pin_full_gcells\":" << r.hard_pin_full_gcells
      << ",\"route_peak\":" << r.route_peak << ",\"density_peak\":" << r.density_peak
      << ",\"density_gcell_peak\":" << r.density_gcell_peak << ",\"density_gcell_full\":" << r.density_gcell_full
      << ",\"density_near_peak\":" << r.density_near_peak << ",\"density_near_full\":" << r.density_near_full
      << ",\"pin_peak\":" << r.pin_peak << ",\"hard_pin_peak\":" << r.hard_pin_peak << '}'
      << ",\"crossing_nets\":" << r.crossing_nets << ",\"maze_nets\":" << r.maze_nets << ",\"maze_gcells\":" << r.maze_gcells
      << ",\"pattern_completed\":" << r.pattern_completed << ",\"pattern_fallbacks\":" << r.pattern_fallbacks
      << ",\"monotone_reroutes\":" << r.monotone_reroutes << ",\"monotone_cells\":" << r.monotone_cells
      << ",\"pattern_work\":" << r.pattern_work << ",\"pattern_work_limited\":" << r.pattern_work_limited
      << ",\"hot_tiles\":" << r.hot_tiles << ",\"rescue_attempts\":" << r.rescue_attempts
      << ",\"rescue_connected\":" << r.rescue_connected << ",\"seconds\":" << r.seconds << '}';
  return out.str();
}

void write_legroute_plan_failures(const Legroute_plan_report& report, const std::string& path) {
  std::ofstream out(path);
  out << "net_index\tnet_name\tpin_count\tendpoint_tiles\tbbox_width_tiles\tbbox_height_tiles\tbbox_span_tiles"
         "\tsearch_limited\ttopology_disconnected\tlast_attempt_pops\tsearch_pops\tsearch_attempts\n";
  for (const auto& failure : report.failures) {
    // Backslash escapes keep even unusual DEF identifiers on one TSV record.
    std::string name;
    for (char c : failure.net_name) {
      switch (c) {
        case '\\': name += "\\\\"; break;
        case '\t': name += "\\t"; break;
        case '\n': name += "\\n"; break;
        case '\r': name += "\\r"; break;
        default  : name += c; break;
      }
    }
    out << failure.net_index << '\t' << name << '\t' << failure.pin_count << '\t' << failure.endpoint_tiles << '\t'
        << failure.bbox_width_tiles << '\t' << failure.bbox_height_tiles << '\t'
        << failure.bbox_width_tiles + failure.bbox_height_tiles << '\t' << failure.search_limited << '\t'
        << failure.topology_disconnected << '\t' << failure.last_attempt_pops << '\t' << failure.search_pops << '\t'
        << failure.search_attempts << '\n';
  }
  if (!out) {
    throw std::runtime_error("cannot write legroute planning failure report: " + path);
  }
}
}  // namespace livehd::placement
