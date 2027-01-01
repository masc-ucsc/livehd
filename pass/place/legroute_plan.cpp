// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Run one global route on the tile grid using its track capacity and clock charge. The caller ranks the measured
// rounds using Legroute_plan_report::residual.
#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <format>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "core/json_util.hpp"
#include "legroute_internal.hpp"
#include "row_occupancy.hpp"

namespace livehd::placement {
void validate_legroute_options(const Legroute_options& o) {
  const auto fail = [](const char* what) { throw std::invalid_argument(std::string("legroute: ") + what); };
  if (!std::isfinite(o.capacity_share) || !(o.capacity_share > 0) || o.capacity_share > 1) {
    fail("capacity_share must be in (0, 1]");
  }
  if (!(o.headroom >= 0 && o.headroom < 1)) {
    fail("headroom must be in [0, 1)");
  }
  if (!std::isfinite(o.global_astar_weight) || o.global_astar_weight < 1) {
    fail("global_astar_weight must be finite and at least 1");
  }
  if (!std::isfinite(o.crit_max_percent) || o.crit_max_percent < 0 || o.crit_max_percent > 100) {
    fail("crit_max_percent must be in [0, 100]");
  }
  if (!std::isfinite(o.crit_window) || !(o.crit_window > 0)) {
    fail("crit_window must be positive");
  }
  if (!o.rib_tiles) {
    fail("rib_tiles must be positive");
  }
  if (!std::isfinite(o.real_share) || o.real_share < 0 || o.real_share > 1) {
    fail("real_share must be 0 (auto) or in (0, 1]");
  }
  if (!(o.buffer_drive.slack_share >= 0) || o.buffer_drive.slack_share >= 1) {
    fail("the share of slack given for room must be in [0, 1)");
  }
  if (o.buffer_drive.revision && !o.buffer_drive.revision->plan) {
    fail("a revision needs the plan that it revises");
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
  auto out = o;
  out.pg_partial_tracks = true;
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
// Repeaters use the macro margins of their gcell first. Only what exceeds them takes room from other cells.
struct Margin_use {
  const std::vector<double>& room;
  std::vector<double> repeaters;
  // Repeaters come (or leave, with a negative amount). Returns the change of the room that they take from other cells.
  double add(int t, double amount) {
    const auto excess = [&] { return std::max(0., repeaters[size_t(t)] - room[size_t(t)]); };
    const double before = excess();
    repeaters[size_t(t)] += amount;
    return excess() - before;
  }
  // No repeater of this gcell makes room when it leaves.
  bool holds(int t) const { return repeaters[size_t(t)] <= room[size_t(t)] + 1e-6; }
};

// Shift a cell only into a nearby gcell with a full complement of unblocked sites. With no
// site assignment yet, charge its whole footprint and all its pins to that destination.
std::vector<Legroute_plan_report::Pin_move> spread_full_pins(const lr::Design& d, const lr::Grid& g, const std::vector<unsigned>& cell_pins,
                                                             const std::vector<int>& cell_tile, const std::vector<bool>& repeater, Margin_use margin_pins,
                                                             std::vector<double> available_pins, std::vector<double> occupied_sites) {
  std::vector<Legroute_plan_report::Pin_move> moves;
  for (int c : d.movable) {
    const int source = cell_tile[c];
    const double pins = cell_pins[c];
    if (source < 0 || available_pins[source] >= 0 || pins == 0 || (repeater[c] && margin_pins.holds(source))) {
      continue;
    }
    const auto& pos = d.fp.components[c].place;
    const auto& m = *d.macro[c];
    const bool swap = physical::swaps_axes(pos.orientation);
    const auto w = std::llround((swap ? m.height : m.width) * g.dbu);
    const auto h = std::llround((swap ? m.width : m.height) * g.dbu);
    if (w > g.tile_w || h > g.tile_h) {
      continue;
    }
    const double sites = double(w) * h / (double(g.site) * g.row_h);
    const int col = g.col(source), row = g.row(source);
    int best = -1;
    int64_t best_x = 0, best_y = 0, best_distance = INT64_MAX;
    for (int y = std::max(0, row - 2); y <= std::min(g.rows - 1, row + 2); ++y) {
      for (int x = std::max(0, col - 2); x <= std::min(g.cols - 1, col + 2); ++x) {
        const int t = g.tile(x, y);
        if (g.placeable_sites[t] != int64_t(g.sites) * g.rows_per_tile || available_pins[t] < pins || occupied_sites[t] + sites > g.placeable_sites[t]) {
          continue;
        }
        const int64_t nx = std::clamp<int64_t>(pos.x, g.left(x), g.left(x) + g.tile_w - w);
        const int64_t ny = std::clamp<int64_t>(pos.y, g.bottom(y), g.bottom(y) + g.tile_h - h);
        const int64_t distance = std::abs(nx - pos.x) + std::abs(ny - pos.y);
        if (distance < best_distance && (!d.opt.move_allowed || d.opt.move_allowed(size_t(c), nx, ny))) {
          best = t;
          best_x = nx;
          best_y = ny;
          best_distance = distance;
        }
      }
    }
    if (best >= 0) {
      moves.push_back({size_t(c), best_x, best_y});
      available_pins[source] -= repeater[c] ? margin_pins.add(source, -pins) : -pins;
      available_pins[best] -= pins;
      occupied_sites[best] += sites;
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
  std::vector<int> pin_start, pin_tile;  // per component (CSR): the access tile of each connected pin
  std::vector<double> available;         // pins a gcell still takes (negative: over its real capacity)
  std::vector<double> overlap;           // the cell sites over each gcell (each cell split over the gcells it covers)
  // Both leave out the repeaters that a macro margin holds.
  const std::vector<bool>& repeater;  // per component
  Margin_use margin_pins, margin_sites;
};

std::vector<Legroute_plan_report::Pin_move> repair_full_gcells(const lr::Design& d, const lr::Grid& g, Repair_state s, size_t max_moves, int reach,
                                                               size_t* left, const Spread_map* reserve = nullptr) {
  std::vector<Legroute_plan_report::Pin_move> moves;
  const int n = int(g.size());
  const auto full_room = int64_t(g.sites) * g.rows_per_tile;
  const auto window = [&](int t, auto&& f) {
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
      win_room[size_t(t)] += double(g.placeable_sites[size_t(u)]);
    });
  }
  // the verdict's density term: only gcells with free sites are judged; a hair over 1.0 is rounding
  const auto density_over = [&](int t) { return g.placeable_sites[size_t(t)] > 0 && win_cells[size_t(t)] > win_room[size_t(t)] * (1.0 + 1e-6); };
  struct Box {
    int64_t x = 0, y = 0, w = 0, h = 0;
  };
  std::vector<Box> box(d.fp.components.size());
  std::vector<char> moved(d.fp.components.size(), 0);
  // A moved endpoint would invalidate the existing clock or reset route.
  std::set<std::string_view> wired;
  for (const auto& net : d.fp.nets) {
    if (!net.wires.empty()) {
      for (const auto& pin : net.connections) {
        wired.emplace(pin.instance);
      }
    }
  }
  for (const int c : d.movable) {
    moved[size_t(c)] = wired.contains(d.fp.components[size_t(c)].name);
    const auto& pos = d.fp.components[size_t(c)].place;
    const auto& m = *d.macro[size_t(c)];
    const bool swap = physical::swaps_axes(pos.orientation);
    box[size_t(c)] = {pos.x, pos.y, std::llround((swap ? m.height : m.width) * g.dbu), std::llround((swap ? m.width : m.height) * g.dbu)};
  }
  // An optional placement update leaves clock loads and critical paths at
  // their seeds. After clock routing a hard shortage can use any movable cell.
  std::vector<double> deficit(d.fp.components.size(), 0);
  const auto* timing = d.opt.repair_timing;
  const bool local = reserve || timing || !wired.empty();
  if (reserve || timing || (!wired.empty() && d.wns < 0)) {
    for (const auto& net : d.nets) {
      double slack = net.slack;
      if (timing && net.routed) {
        // A distant off-path sink can slow a critical sibling through the
        // shared driver. Price every endpoint at the tightest branch.
        for (const auto& pin : net.pins) {
          const auto rank = timing->pin_rank(pin.comp >= 0 ? d.fp.components[pin.comp].name : "PIN", std::string(pin.name));
          if (!rank.clock && std::isfinite(rank.slack)) {
            slack = std::min(slack, rank.slack * timing->time_unit_ps);
          }
        }
      }
      const bool protect = reserve && (net.clock || net.propagated_clock || net.crit > 0);
      if (!protect && slack >= 0) {
        continue;
      }
      for (const auto& pin : net.pins) {
        if (pin.comp >= 0) {
          deficit[pin.comp] = std::max(deficit[pin.comp], -slack);
          if (protect) {
            moved[pin.comp] = 1;
          }
        }
      }
    }
  }
  const auto repair_order = [&](const auto& candidate) {
    const auto [cost, c] = candidate;
    return std::tuple{deficit[c], cost, c};
  };
  // the sites of a cell over each gcell it covers, as the verdict splits it
  const auto spread = [&](int c, double sign) {
    const auto& b = box[size_t(c)];
    lr::split_sites(g, {double(b.x), double(b.y), double(b.w), double(b.h)}, [&](int t, double sites) {
      const double covered = sign * sites;
      const double a = s.repeater[size_t(c)] ? s.margin_sites.add(t, covered) : covered;
      s.overlap[size_t(t)] += a;
      window(t, [&](int u) { win_cells[size_t(u)] += a; });
    });
  };
  const auto try_move = [&](int c, int shortage, bool far) {
    if (moves.size() >= max_moves || moved[size_t(c)]) {
      return false;
    }
    const auto& b = box[size_t(c)];
    const auto pins = double(s.pin_start[size_t(c) + 1] - s.pin_start[size_t(c)]);
    if (b.w <= 0 || b.h <= 0 || b.w > g.tile_w || b.h > g.tile_h) {
      return false;
    }
    const double sites = double(b.w) * double(b.h) / (double(g.site) * double(g.row_h));
    const int col = g.col_of(double(b.x) + double(b.w) / 2), row = g.row_of(double(b.y) + double(b.h) / 2);
    int best = -1;
    int64_t best_x = 0, best_y = 0, best_distance = INT64_MAX;
    // within reach first; a cell with no destination there (a sliver of free rows between two macro halos, whose
    // nearest whole free gcells are past the macros) tries 4x, then optionally 8x in a tight channel.
    for (int scale : {1, 4, 8}) {
      if (best >= 0 || (local && !far && scale != 1) || (scale == 8 && !d.opt.extend_repair)) {
        break;
      }
      if (far && scale == 1) {
        continue;
      }
      const int r = int(std::min<int64_t>(std::max(g.rows, g.cols), int64_t(scale) * reach));
      for (int y = std::max(0, row - r); y <= std::min(g.rows - 1, row + r); ++y) {
        for (int x = std::max(0, col - r); x <= std::min(g.cols - 1, col + r); ++x) {
          const int t = g.tile(x, y);
          const auto room = g.placeable_sites[size_t(t)];
          // Require three quarters of the sites to be available. For a partly occupied gcell, use its centre
          // to clear fixed sites along its edge. For an empty gcell, use its nearest point.
          if (4 * room < 3 * full_room || s.overlap[size_t(t)] + sites > double(room) || (pins > 0 && s.available[size_t(t)] < pins)) {
            continue;
          }
          const bool whole = room == full_room;
          const int64_t nx = whole ? std::clamp<int64_t>(b.x, g.left(x), g.left(x) + g.tile_w - b.w) : g.left(x) + (g.tile_w - b.w) / 2;
          const int64_t ny = whole ? std::clamp<int64_t>(b.y, g.bottom(y), g.bottom(y) + g.tile_h - b.h) : g.bottom(y) + (g.tile_h - b.h) / 2;
          int64_t distance = std::abs(nx - b.x) + std::abs(ny - b.y);
          if (reserve) {
            // A color releasing space can attract nearby cells. Prefer
            // it by at most one tile, and only within physical capacity.
            const auto& tile = reserve->tiles[t];
            const double released = std::clamp(-tile.color_sites / room, 0., std::max(0., 1 - tile.pressure()));
            distance -= std::llround(std::min(g.tile_w, g.tile_h) * std::min(1., released / d.opt.headroom));
          }
          if (distance >= best_distance || (d.opt.move_allowed && !d.opt.move_allowed(size_t(c), nx, ny))) {
            continue;
          }
          // A pin move can stay inside a full density window. An area
          // move must leave the specific window being relieved. Other
          // windows covering the whole original cell already paid for it.
          bool fits = true;
          window(t, [&](int u) {
            if (!fits || g.placeable_sites[u] <= 0 || win_cells[u] + sites <= win_room[u] * (1.0 - 1e-6)) {
              return;
            }
            const int x0 = g.col(u) - lr::kDensityReach, y0 = g.row(u) - lr::kDensityReach;
            fits = local && u != shortage && !s.repeater[c] && b.x >= g.left(x0) && b.y >= g.bottom(y0) && b.x + b.w <= g.left(g.col(u) + lr::kDensityReach + 1)
                   && b.y + b.h <= g.bottom(g.row(u) + lr::kDensityReach + 1);
          });
          if (fits) {
            best = t;
            best_x = nx;
            best_y = ny;
            best_distance = distance;
          }
        }
      }
    }
    if (best < 0) {
      return false;
    }
    for (int p = s.pin_start[size_t(c)]; p < s.pin_start[size_t(c) + 1]; ++p) {
      const int from = std::exchange(s.pin_tile[size_t(p)], best);
      s.available[size_t(from)] -= s.repeater[size_t(c)] ? s.margin_pins.add(from, -1) : -1;
      s.available[size_t(best)] -= s.repeater[size_t(c)] ? s.margin_pins.add(best, 1) : 1;
    }
    spread(c, -1);
    box[size_t(c)].x = best_x;
    box[size_t(c)].y = best_y;
    spread(c, +1);
    moved[size_t(c)] = 1;
    moves.push_back({size_t(c), best_x, best_y});
    return true;
  };
  // Try the other cells in the pocket before extending the search
  // across the core for the first one. A soft reserve stays local.
  const auto relieve = [&](auto& candidates, int shortage, auto full) {
    std::ranges::sort(candidates, {}, repair_order);
    for (bool far : {false, true}) {
      if (far && (!local || reserve)) {
        break;
      }
      for (const auto& [cost, c] : candidates) {
        if (!full() || moves.size() >= max_moves) {
          return;
        }
        try_move(c, shortage, far);
      }
    }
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
    std::vector<char> is_over(size_t(n), 0);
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
        int k = 0;
        for (; it != tile_cell.end() && it->first == t && it->second == c; ++it) {
          ++k;
        }
        if (!s.repeater[size_t(c)] || !s.margin_pins.holds(t)) {
          candidates.emplace_back(-k, c);
        }
      }
      relieve(candidates, -1, [&] { return s.available[size_t(t)] < 0; });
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
    std::ranges::stable_sort(over, [&](int a, int b) { return win_cells[size_t(a)] / win_room[size_t(a)] > win_cells[size_t(b)] / win_room[size_t(b)]; });
    for (const int t : over) {
      if (!density_over(t) || moves.size() >= max_moves) {
        continue;
      }
      std::vector<std::pair<int, int>> candidates;  // (Chebyshev distance to the window's edge, component)
      window(t, [&](int u) {
        const int edge = 2 - std::max(std::abs(g.col(u) - g.col(t)), std::abs(g.row(u) - g.row(t)));
        for (const int c : by_tile[size_t(u)]) {
          if (!s.repeater[size_t(c)] || !s.margin_sites.holds(u)) {
            candidates.emplace_back(edge, c);
          }
        }
      });
      relieve(candidates, t, [&] { return density_over(t); });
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

// Split at terminals and real forks. A minimum-length L or Z costs
// nothing extra. A reversal on either axis adds real wire length.
// Only touch the route's own tiles when resetting the scratch grid.
static void count_detours(Spread_map& map, const gcell::Hints& plan, double headroom, const auto& visit) {
  struct Junction {
    unsigned edges = 0;
    bool stop = false;
  };
  std::vector<Junction> links(map.tiles.size());
  const int cols = plan.cols;
  const int step[] = {1, -1, cols, -cols};
  std::vector<int> chain;
  // A shortest path crosses each row or column boundary at most once.
  // Mark the excursion between repeated crossings, including both ends.
  // Long straight tails either side are safe places to absorb cells.
  std::vector<int> first(plan.cols + plan.rows, -1), end;
  const auto mark_excursions = [&] {
    end.assign(chain.size(), -1);
    const auto boundary = [&](int i) {
      const int a = chain[i], b = chain[i + 1];
      return a / cols == b / cols ? std::min(a, b) % cols : cols + std::min(a, b) / cols;
    };
    for (int i = 0; i + 1 < int(chain.size()); ++i) {
      int& begin = first[boundary(i)];
      if (begin < 0) {
        begin = i;
      } else {
        end[begin] = i + 1;
      }
    }
    int through = -1;
    for (int i = 0; i < int(chain.size()); ++i) {
      // The crowded crossing may be on the straight line the route
      // avoided. Charge its interior only in the direction that ran
      // short. Disjoint excursions bound the walk by the path length.
      if (i >= through && end[i] > i) {
        const int a = chain[i], b = chain[end[i]];
        const bool horizontal = a / cols == b / cols;
        if (horizontal || a % cols == b % cols) {
          const int stride = horizontal ? 1 : cols;
          const auto& use = horizontal ? plan.util_h : plan.util_v;
          for (int t = std::min(a, b) + stride; t < std::max(a, b); t += stride) {
            map.tiles[t].bypassed += use[t] > 1 - headroom;
          }
        }
      }
      through = std::max(through, end[i]);
      map.tiles[chain[i]].detours += i <= through;
      if (i + 1 < int(chain.size())) {
        first[boundary(i)] = -1;
      }
    }
  };
  visit([&](const gcell::Hints::Net& net) {
    if (net.kind != gcell::Hints::routed || net.edges.empty()) {
      return;
    }
    ++map.routes.crossing;
    for (size_t i = 0; i < net.edges.size(); i += 2) {
      const int a = net.edges[i], b = net.edges[i + 1];
      const unsigned forward = (a / cols == b / cols ? 0u : 2u) + unsigned(a > b);
      links[a].edges |= 1u << forward;
      links[b].edges |= 1u << (forward ^ 1u);
    }
    for (int t : net.access_tiles) {
      links[t].stop = true;
    }
    for (int t : net.gcells) {
      links[t].stop |= std::popcount(links[t].edges) != 2;
    }
    bool detoured = false;
    for (int start : net.gcells) {
      if (!links[start].stop) {
        continue;
      }
      while (links[start].edges) {
        int at = start;
        chain.clear();
        chain.push_back(at);
        int64_t length = 0;
        do {
          const unsigned dir = std::countr_zero(links[at].edges);
          links[at].edges &= ~(1u << dir);
          at += step[dir];
          links[at].edges &= ~(1u << (dir ^ 1u));
          chain.push_back(at);
          length += dir < 2 ? plan.tile_w : plan.tile_h;
        } while (!links[at].stop && links[at].edges);
        const auto direct = std::abs(start % cols - at % cols) * plan.tile_w + std::abs(start / cols - at / cols) * plan.tile_h;
        map.routes.wire_dbu += length;
        map.routes.extra_dbu += length - direct;
        if (length > direct) {
          detoured = true;
          mark_excursions();
        }
        for (int t : chain) {
          ++map.tiles[t].branches;
        }
      }
    }
    map.routes.detoured += detoured;
    for (int t : net.gcells) {
      links[t] = {};
    }
  });
}

static Spread_map pressure_map(const gcell::Hints& plan, double headroom, const auto& visit, const std::vector<int>& selected) {
  const size_t count = size_t(plan.cols) * plan.rows;
  if (plan.empty() || plan.placement_load.size() != count || plan.site_capacity.size() != count || plan.util_h.size() != count || plan.util_v.size() != count
      || plan.site_pitch <= 0 || plan.row_height <= 0) {
    return {};
  }
  // One full edge can be crossed on a parallel track nearby. Measure a
  // neighborhood in each direction separately to identify broad pressure.
  Spread_map map;
  map.tiles.resize(count);
  count_detours(map, plan, headroom, visit);
  const size_t n = selected.empty() ? count : selected.size();
  for (size_t index = 0; index < n; ++index) {
    const int t = selected.empty() ? int(index) : selected[index];
    const int x = t % plan.cols, y = t / plan.cols;
    double horizontal = 0, vertical = 0, excess_h = 0, excess_v = 0;
    int samples = 0;
    for (int r = std::max(0, y - 1); r <= std::min(y + 1, plan.rows - 1); ++r) {
      for (int c = std::max(0, x - 1); c <= std::min(x + 1, plan.cols - 1); ++c) {
        const int i = r * plan.cols + c;
        horizontal += plan.util_h[i];
        vertical += plan.util_v[i];
        excess_h += std::max(0., plan.util_h[i] - (1 - headroom));
        excess_v += std::max(0., plan.util_v[i] - (1 - headroom));
        ++samples;
      }
    }
    auto& tile = map.tiles[t];
    tile.tracks = std::clamp(std::max(horizontal, vertical) / samples, 0., 1.);
    // A spare vertical track cannot serve a horizontal pin escape.
    // Average excess separately so nearby slack cannot mask a band of
    // saturated edges, and an isolated edge carries only one vote.
    tile.track_excess = std::max(excess_h, excess_v) / samples;
    if (plan.site_capacity[t] > 0) {
      tile.pins = std::clamp(1 - plan.placement_load[t].pins_left / plan.site_capacity[t], 0., 1.);
    }
    double area = 0, supply = 0;
    for (int r = std::max(0, y - lr::kDensityReach); r <= std::min(y + lr::kDensityReach, plan.rows - 1); ++r) {
      for (int c = std::max(0, x - lr::kDensityReach); c <= std::min(x + lr::kDensityReach, plan.cols - 1); ++c) {
        const int u = r * plan.cols + c;
        area += plan.placement_load[u].sites;
        supply += plan.site_capacity[u];
      }
    }
    tile.sites = supply > 0 ? std::clamp(area / supply, 0., 1.) : 1.;
  }
  return map;
}

Spread_map spread_map(const gcell::Hints& plan, double headroom) {
  return pressure_map(plan, headroom,
                      [&](const auto& consume) {
                        for (const auto& [name, net] : plan.nets) {
                          consume(net);
                        }
                      },
                      {});
}

Placement_spread legroute_spread(const physical::Technology& tech, physical::Floorplan& frame, const timing::Feedback& timing, const Legroute_options& options,
                                 const gcell::Hints& plan, const Spread_map& pressure) {
  const auto& map = pressure.tiles;
  Placement_spread result;
  const size_t count = size_t(plan.cols) * plan.rows;
  if (map.empty() || options.headroom <= 0 || map.size() != count || plan.placement_load.size() != count || plan.site_capacity.size() != count) {
    return result;
  }
  lr::Grid g;
  g.x0 = plan.x0;
  g.y0 = plan.y0;
  g.cols = plan.cols;
  g.rows = plan.rows;
  g.site = plan.site_pitch;
  g.row_h = plan.row_height;
  g.tile_w = plan.tile_w;
  g.tile_h = plan.tile_h;
  g.dbu = frame.dbu;
  g.sites = int(g.tile_w / g.site);
  g.rows_per_tile = unsigned(g.tile_h / g.row_h);
  g.placeable_sites.assign(plan.site_capacity.begin(), plan.site_capacity.end());
  // Extra room follows both a color's share of the chunk and the local
  // crossings. Donors can absorb nearby cells up to real capacity. Keep
  // actual pin access and legalization-window limits independent.
  std::vector<double> sites(count), pins(count);
  for (size_t t = 0; t < count; ++t) {
    const double capacity = plan.site_capacity[t];
    const double limit = options.headroom * capacity;
    const double relief = std::min(options.headroom, map[t].affected_share());
    const double busy = std::max(relief, map[t].tracks - (1 - options.headroom));
    const double reserve = std::clamp(std::max(0., map[t].color_sites) + busy * capacity, 0., limit);
    const auto& load = plan.placement_load[t];
    sites[t] = load.sites + reserve;
    pins[t] = load.pins_left - limit;
    // Relieve actual detours even if the raw site count fits. An
    // isolated bend among many crossings asks for proportionally less.
    if (capacity > 0) {
      const double demand = std::max(0., capacity - load.pins_left);
      const double escape = map[t].branches ? std::floor(demand * std::min(options.headroom, map[t].track_excess)) : 0.;
      const double request = std::max(relief * demand, escape);
      if (request > 0) {
        pins[t] = std::min(pins[t], -request);
      }
    }
  }
  for (int t = 0; t < int(count); ++t) {
    if (plan.site_capacity[t] <= 0 || plan.placement_load[t].sites <= 0) {
      continue;
    }
    double over = 0;
    int tiles = 0;
    for (int y = std::max(0, g.row(t) - lr::kDensityReach); y <= std::min(g.rows - 1, g.row(t) + lr::kDensityReach); ++y) {
      for (int x = std::max(0, g.col(t) - lr::kDensityReach); x <= std::min(g.cols - 1, g.col(t) + lr::kDensityReach); ++x) {
        const int u = g.tile(x, y);
        over += sites[u] - plan.site_capacity[u];
        tiles += plan.site_capacity[u] > 0;
      }
    }
    result.tight_tiles += over > 0 || pins[t] < 0;
    // Only real pin and site deficits count toward accepting the trial.
    // The artificial request to move pins off a detour cannot by itself
    // earn credit when the detour survives the reroute.
    const double pin_shortage = options.headroom * plan.site_capacity[t] - plan.placement_load[t].pins_left;
    result.shortfall += std::max(0., over) / tiles + std::max(0., pin_shortage);
  }
  if (!result.tight_tiles || !options.repair_moves) {
    return result;
  }
  // Rebuild incidence and criticality on the accepted graph, including
  // replacements from cone remapping. Virtual stages already charge the
  // map but are free to choose new locations on the next global route.
  const auto d = lr::build_design(tech, frame, timing, options);
  const std::vector<bool> ordinary(frame.components.size(), false);
  const std::vector<double> margin;
  Repair_state state{
      .available = std::move(pins), .overlap = std::move(sites), .repeater = ordinary, .margin_pins = {margin, {}},
                 .margin_sites = {margin, {}}
  };
  state.pin_start.resize(frame.components.size() + 1);
  for (const auto& net : d.nets) {
    if (!net.power && net.pins.size() > 1) {
      for (const auto& pin : net.pins) {
        if (pin.comp >= 0) {
          ++state.pin_start[size_t(pin.comp) + 1];
        }
      }
    }
  }
  std::partial_sum(state.pin_start.begin(), state.pin_start.end(), state.pin_start.begin());
  state.pin_tile.resize(size_t(state.pin_start.back()));
  for (int c : d.movable) {
    const auto& cell = frame.components[c];
    const auto body = lr::cell_body(*d.macro[c], cell.place, frame.dbu);
    const int tile = g.tile_of(body.x + body.w / 2, body.y + body.h / 2);
    std::fill(state.pin_tile.begin() + state.pin_start[c], state.pin_tile.begin() + state.pin_start[c + 1], tile);
  }
  result.moves = repair_full_gcells(d, g, std::move(state), options.repair_moves, int(options.repair_reach), nullptr, &pressure);
  return result;
}

// Measure dual identity cells on exactly the same sink partitions as the ordinary plan.
// The alternative never borrows area from the fallback. A common tile avoids moving a branch
// across a guide edge. Complementary forks require a real inverter and are checked at realization.
static void measure_forks(const physical::Technology& tech, const physical::Floorplan& singles, const timing::Feedback& timing, const Legroute_options& measure,
                          const Legroute_options::Buffer_drive& drive, const Legroute_power& power, const physical::Tech_profile* profile, size_t net_pops,
                          gcell::Buffer_assignments& plans) {
  using Fork = gcell::Buffer_assignment::Fork;
  struct Change {
    std::string keep, input, output, master;
    bool remove;
  };
  std::map<std::string, Change, std::less<>> changes;
  const auto input_ff = [&](const auto& master) {
    const auto at = std::ranges::find(drive.strengths, master, &Legroute_options::Buffer_drive::Strength::master);
    return at == drive.strengths.end() ? 0. : at->input_ff;
  };
  for (auto& [driver, plan] : plans) {
    const auto pair = [&](const auto& loads) {
      std::map<int, size_t> first;
      for (int id : loads) {
        if (id >= 0) {
          continue;
        }
        const size_t b = -1 - id;
        const int tile = plan.topology.branches.at(b).tile;
        const auto [it, fresh] = first.emplace(tile, b);
        if (fresh) {
          continue;
        }
        const auto a = it->second;
        const auto& left = plan.masters.at(a);
        const auto& right = plan.masters.at(b);
        const double load = input_ff(left) + input_ff(right);
        const size_t nleft = plan.topology.branches.at(a).loads.size(), nright = plan.topology.branches.at(b).loads.size();
        for (const auto& fork : drive.forks) {
          // Count immediate pin loads on each branch, including downstream buffers.
          const bool reverse = !fork.fits(nleft, nright);
          if (reverse && !fork.fits(nright, nleft)) {
            continue;
          }
          const auto& macro = tech.macros.at(fork.master);
          if (fork.input_ff > load || macro.width > tech.macros.at(left).width + tech.macros.at(right).width || macro.height != tech.macros.at(left).height) {
            continue;
          }
          const auto& name = plan.instances.at(a);
          const auto& out_a = reverse ? fork.output1 : fork.output0;
          const auto& out_b = reverse ? fork.output0 : fork.output1;
          changes.emplace(name, Change{name, fork.input, out_a, fork.master, false});
          changes.emplace(plan.instances.at(b), Change{name, fork.input, out_b, fork.master, true});
          plan.forks.push_back(Fork{a, b, fork.master, fork.input, out_a, out_b});
          first.erase(it);
          break;
        }
      }
    };
    pair(plan.topology.root);
    for (const auto& branch : plan.topology.branches) {
      pair(branch.loads);
    }
  }
  if (changes.empty()) {
    return;
  }
  auto trial = singles;
  std::erase_if(trial.components, [&](const auto& c) {
    const auto at = changes.find(c.name.str());
    return at != changes.end() && at->second.remove;
  });
  for (auto& c : trial.components) {
    if (const auto it = changes.find(c.name.str()); it != changes.end()) {
      c.macro = it->second.master;
      const auto old_width = c.place.width;
      c.place.width = std::llround(tech.macros.at(c.macro).width * tech.dbu);
      c.place.x += (old_width - c.place.width) / 2;
    }
  }
  for (auto& net : trial.nets) {
    std::erase_if(net.connections, [&](const auto& pin) {
      const auto at = changes.find(pin.instance.str());
      return at != changes.end() && at->second.remove && pin.pin == drive.input;
    });
    for (auto& pin : net.connections) {
      if (const auto at = changes.find(pin.instance.str()); at != changes.end()) {
        const auto& change = at->second;
        pin.instance = change.keep;
        pin.pin = pin.pin == drive.input ? change.input : change.output;
      }
    }
  }
  auto check = real_capacity_options(measure);
  check.buffer_guides.reset();
  const auto report = legroute_plan(tech, trial, timing, check, power, profile, net_pops);
  if (legroute_failure(report, false, "real").failed) {
    for (auto& [driver, plan] : plans) {
      plan.forks.clear();
    }
  }
}

namespace {
// In a revision, a net with less slack than this part of the clock period may get another tree.
constexpr double kShortOfTime = .02;

// The way that a net has through its repeaters in a plan: the ways of its segments as one tree, cut back to what joins the pins and stages.
// Nothing when a segment has no way or a pin is in a tile off it.
std::optional<lr::Global_tree> way_in_plan(const gcell::Hints& plan, const std::string& net, const gcell::Buffer_assignment& tree,
                                           const std::vector<int>& pin_tile) {
  std::vector<std::pair<int, int>> next;  // from each tile to its neighbors
  const auto take = [&](const std::string& name) {
    const auto segment = plan.nets.find(name);
    if (segment == plan.nets.end() || segment->second.kind == gcell::Hints::unresolved) {
      return false;
    }
    const auto& edges = segment->second.edges;
    for (size_t e = 0; e + 1 < edges.size(); e += 2) {
      next.emplace_back(edges[e], edges[e + 1]);
      next.emplace_back(edges[e + 1], edges[e]);
    }
    return true;
  };
  if (pin_tile.empty() || !take(net) || !std::ranges::all_of(tree.instances, [&](const auto& repeater) { return take(gcell::stage_net(repeater)); })) {
    return {};
  }
  std::ranges::stable_sort(next, {}, &std::pair<int, int>::first);
  struct Reached {
    int tile;
    size_t before;  // the place in the list of the tile that it was reached from
    bool kept = false;
  };
  std::vector<Reached> reached{
      {pin_tile.front(), 0}
  };
  absl::flat_hash_map<int, size_t> place{
      {pin_tile.front(), 0}
  };
  for (size_t i = 0; i < reached.size(); ++i) {
    for (const auto& [from, to] : std::ranges::equal_range(next, reached[i].tile, {}, &std::pair<int, int>::first)) {
      if (place.try_emplace(to, reached.size()).second) {
        reached.push_back({to, i});
      }
    }
  }
  lr::Global_tree way;
  way.routed = way.maze = true;
  const auto join = [&](int tile) {
    const auto found = place.find(tile);
    if (found == place.end()) {
      return false;
    }
    for (size_t i = found->second; i && !reached[i].kept; i = reached[i].before) {
      reached[i].kept = true;
      way.edges.push_back(std::minmax(reached[i].tile, reached[reached[i].before].tile));
    }
    return true;
  };
  if (!std::ranges::all_of(pin_tile, join) || !std::ranges::all_of(tree.topology.branches, join, &gcell::Buffer_branch::tile)) {
    return {};
  }
  std::ranges::sort(way.edges);
  return way;
}

// Whether a source may drive a net of this many fF of pins and wire without a repeater: within its capacitance limit, and with a transition
// at the far end that leaves room for the detours of the routed wire. A source without limits says nothing about what it can drive.
bool source_carries(const Legroute_options::Buffer_drive& drive, const std::pair<Name, Name>& output, double source_ohm, double pins_ff, double wire_ff) {
  if (!drive.pins) {
    return false;
  }
  constexpr double kRoom = .75;
  const auto limit = [&](const auto& limits) {
    const auto it = limits.find(output);
    return it == limits.end() ? std::numeric_limits<double>::infinity() : it->second;
  };
  const double most_ff = limit(drive.pins->output_max_ff), most_ps = kRoom * limit(drive.pins->output_max_ps);
  const double wire_ohm = drive.wire_cap_ff_dbu > 0 ? drive.wire_ohm_dbu * wire_ff / drive.wire_cap_ff_dbu : 0;
  // 10-90% of an RC step is 2.2 RC, and 1 ohm x 1 fF is 1e-3 ps.
  const double transition = 2.2e-3 * std::hypot(source_ohm * (pins_ff + wire_ff), wire_ohm * (pins_ff + .5 * wire_ff));
  return std::isfinite(std::min(most_ff, most_ps)) && pins_ff + wire_ff <= most_ff && transition <= most_ps;
}
}  // namespace

std::shared_ptr<lr::Route_memo> route_memo() { return std::make_shared<lr::Route_memo>(); }

static Layer_capacity_grid take_capacity(lr::Grid& g) {
  Layer_capacity_grid result{g.x0, g.y0, g.tile_w, g.tile_h, g.cols, g.rows, {}};
  for (size_t i = 0; i < g.layers.size(); ++i) {
    result.layers.push_back({g.layers[i].name, g.layers[i].horizontal, std::move(g.cap[i])});
  }
  return result;
}

Layer_capacity_grid placement_capacity(const physical::Technology& tech, physical::Floorplan& fp, const Legroute_options& requested) {
  const auto options = resolved_legroute_options(requested, physical::detect_tech_profile(tech, physical::Tech_policy::route));
  auto grid = lr::build_grid(lr::build_design(tech, fp, {}, options), {});
  return take_capacity(grid);
}

// Use only signal terminals that the router actually has to join. The
// physical plan has already resolved macro access points and clock capacity.
static std::vector<std::array<int, 4>> signal_boxes(const lr::Grid& g, const std::vector<lr::Global_net>& nets) {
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
  return boxes;
}

static std::optional<Legroute_plan_report> plan_signals(const physical::Technology& tech, physical::Floorplan& fp, const timing::Feedback& timing,
                                                        const Legroute_options& requested, const Legroute_power& power, const physical::Tech_profile* profile,
                                                        size_t net_pops, Legroute_congestion* congestion, std::ostream* tree_report, gcell::Hints* hints,
                                                        Legroute_cut_check* cut, Legroute_cut_check* probe) {
  const auto start = lr::Clock::now();
  validate_legroute_options(requested);
  const auto options = resolved_legroute_options(requested, profile ? profile : physical::detect_tech_profile(tech, physical::Tech_policy::route));
  auto d = lr::build_design(tech, fp, timing, options);
  auto g = lr::build_grid(d, power);
  Legroute_plan_report out;
  out.local_soft = options.local_soft;
  out.local_soft_keep_hard = options.local_soft_keep_hard;
  out.closed_margins = g.closed_margins;
  out.open_margins = options.open_margins;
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
    return std::ranges::any_of(nets, [](const auto& net) { return (net.use == "POWER" || net.use == "GROUND") && !net.wires.empty(); });
  };
  out.pg_planned = power.planned && !power.obstacles.empty();
  out.pg_missing = !has_pg(fp.special_nets) && power.power_nets.empty() && !(power.generated_grid && has_pg(power.generated_grid->special_nets))
                   && !out.pg_planned;  // generated nets are PG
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
  const unsigned rib = lr::rib_spacing(options, g);
  const auto clock = lr::planned_clock_charge(d, g);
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
    out.hard_pin_limit = options.hard_pin_limit > 0 ? options.hard_pin_limit * double(std::max(1u, options.tile_rows) * std::max(1u, options.tile_flops)) / 4.0
                                                    : std::floor(double(low.horizontal ? g.tile_h : g.tile_w) / double(low.pitch) / 2.0);
    hard_pins.assign(g.size(), 0);
    for (const auto& net : d.nets) {
      if (net.power) {
        continue;
      }
      for (const auto& pin : net.pins) {
        if (pin.comp < 0 || pin.output || pin.clock || !pin.lef || pin.lef->shapes.empty() || !d.macro[size_t(pin.comp)]->klass.starts_with("CORE")) {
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
    // Count via landings on the lowest routed layer. Each track left free by the power rails can take a landing
    // every two pitches of the layer above.
    const double along_low = double(low.horizontal ? g.tile_w : g.tile_h);
    const double per_track = g.layers.size() > 1 ? std::max(1.0, std::floor(along_low / (2.0 * double(std::max<int64_t>(1, g.layers[1].pitch))))) : 1.0;
    const auto hard_real = [&](size_t t) { return std::max(1.0, double(g.cap[0][t]) * per_track); };
    for (size_t t = 0; t < hard_pins.size(); ++t) {
      const auto n = hard_pins[t];
      total += n;
      if (double(n) > out.hard_pin_limit) {
        ++out.hard_pin_gcells;
        out.hard_pin_excess += size_t(std::ceil(double(n) - out.hard_pin_limit));
      }
      const double use = double(n) / hard_real(t);
      out.hard_pin_peak = std::max(out.hard_pin_peak, use);
      if (use > 1.0) {
        ++out.hard_pin_full_gcells;
        out.full_gcells.push_back({"hard_pins", g.col(int(t)), g.row(int(t)), double(g.cx(g.col(int(t)))) / double(g.dbu),
                                   double(g.cy(g.row(int(t)))) / double(g.dbu), use, double(n), hard_real(t)});
      }
    }
    std::fprintf(stderr, "legroute plan: %zu hard pins (inputs one %s track across); %zu gcells over the limit of %.0f, by %zu pins\n", total, low.name.c_str(),
                 out.hard_pin_gcells, out.hard_pin_limit, out.hard_pin_excess);
  }
  // Per-gcell cell density and pin densities (pins per placeable site), with their spread over the occupied gcells.
  lr::Buffer_resources buffer_resources;
  std::vector<gcell::Hints::Placement_load> placement_load;
  std::vector<double> gcell_use(g.size(), 0);  // the worst ratio to a limit, per tile
  {
    // the profile of the process, whichever policies it states (a profile may state a power-grid strategy alone)
    const auto* tech_profile = physical::detect_tech_profile(tech, physical::Tech_policy::route);
    if (!tech_profile) {
      tech_profile = physical::detect_tech_profile(tech, physical::Tech_policy::power_grid);
    }
    const double internal_limit = options.internal_pin_limit >= 0 ? options.internal_pin_limit : tech_profile ? tech_profile->gcell_internal_pins : 0.0;
    const double external_limit = options.external_pin_limit >= 0 ? options.external_pin_limit : tech_profile ? tech_profile->gcell_external_pins : 0.0;
    std::vector<double> sites(g.size(), 0), internal(g.size(), 0), external(g.size(), 0), repeater_pins(g.size(), 0);
    const auto use = lr::site_use(d, g, clock);
    const auto& [repeater, margin_sites, overlap_sites, repeater_sites] = use;
    if (!clock.buffers.empty()) {
      const double footprint = lr::clock_buffer_sites(d, g);
      for (size_t t = 0; t < g.size(); ++t) {
        sites[t] += clock.buffers[t] * footprint;
        external[t] += 2 * clock.buffers[t];
        repeater_pins[t] += 2 * clock.buffers[t];
      }
    }
    std::vector<unsigned> fixed_pins(g.logic_sites.size(), 0);
    std::vector<bool> fixed_logic(d.fp.components.size(), false);
    for (size_t c = 0; c < d.fp.components.size(); ++c) {
      const auto& comp = d.fp.components[c];
      if (!fixed_pins.empty()) {
        fixed_logic[c] = frame_role(tech, comp) == Frame_role::fixed_logic;
      }
      if (!lr::takes_sites(d, c)) {
        continue;
      }
      // the whole cell in the gcell of its centre, as its pins (physical_pin_access) and the router's binding
      const auto [x, y, w, h] = lr::cell_body(*d.macro[c], comp.place, d.fp.dbu);
      sites[size_t(g.tile_of(x + w / 2, y + h / 2))] += w * std::max(1.0, std::round(h / double(g.row_h))) / double(g.site);
    }
    std::vector<unsigned> cell_pins(options.spread_full_pins ? d.fp.components.size() : 0, 0);
    std::vector<int> cell_tile(cell_pins.size(), -1);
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
          repeater_pins[size_t(tiles[i])] += repeater[size_t(net.pins[i].comp)];
        }
      }
    }
    std::vector<double> dens, in, ex;
    for (size_t t = 0; t < g.size(); ++t) {
      if (g.placeable_sites[t] <= 0 || sites[t] <= 0) {
        continue;
      }
      const double room = double(g.placeable_sites[t]) + std::min(margin_sites[t], repeater_sites[t]);
      const double dv = sites[t] / room;
      const double iv = internal[t] / room, ev = external[t] / room;
      dens.push_back(dv);
      in.push_back(iv);
      ex.push_back(ev);
      double worst = 0;
      if (options.cell_density_limit > 0) {
        out.density_gcells += dv > options.cell_density_limit;
        worst = std::max(worst, dv / options.cell_density_limit);
      }
      if (internal_limit > 0) {
        out.internal_pin_gcells += iv > internal_limit;
        worst = std::max(worst, iv / internal_limit);
      }
      if (external_limit > 0) {
        out.external_pin_gcells += ev > external_limit;
        worst = std::max(worst, ev / external_limit);
      }
      gcell_use[t] = worst;
    }
    out.occupied_gcells = dens.size();
    for (size_t t = 0; t < g.size(); ++t) {  // the real capacities (B5): reported, never in the residual
      const double room = double(g.placeable_sites[t]);
      const auto at = [&](const char* term, double value, double have) {
        out.full_gcells.push_back({term, g.col(int(t)), g.row(int(t)), double(g.cx(g.col(int(t)))) / double(g.dbu), double(g.cy(g.row(int(t)))) / double(g.dbu),
                                   value, value * have, have});
      };
      // Fixed clock-stage cells occupy sites and their pins still need access. Compare all
      // pins with all logic sites, and independently charge movable pins to the free sites.
      const double total_pins = internal[t] + external[t];
      const double all_sites = g.logic_sites.empty() ? room : double(g.logic_sites[t]);
      if (all_sites + margin_sites[t] > 0) {
        double pins = lr::site_fill(all_sites > 0 ? total_pins : repeater_pins[t], repeater_pins[t], all_sites, margin_sites[t]);
        if (room > 0 && !fixed_pins.empty()) {
          pins = std::max(pins, lr::site_fill(total_pins - fixed_pins[t], repeater_pins[t], room, margin_sites[t]));
        }
        out.pin_peak = std::max(out.pin_peak, pins);
        if (pins > 1.0) {
          // The comfort map splits internal and external pins. The actual
          // access limit applies to their sum, including fixed endpoints.
          gcell_use[t] = std::max(gcell_use[t], pins);
          ++out.pin_full_gcells;
          out.margin_shortage |= margin_sites[t] > 0;
          at("pins", pins, total_pins / pins);
        }
      }
      // The gate measures a global placement, before the terminal legalizer, which moves cells into the gcells around:
      // a gcell cannot be legalized in place when the cell area of the 5 x 5 gcells around it is over their free area.
      // Report the single-gcell (density_gcell_*) and 3 x 3 (density_near_*) densities separately.
      // Without a cell there is nothing to legalize, however crowded the gcells around are.
      const auto window = use.cells[t] > 0 ? use.density(g, int(t), lr::kDensityReach) : std::nullopt;
      if (!window) {
        continue;
      }
      const double density = *window;
      const double near = *use.density(g, int(t), 1);
      out.density_near_peak = std::max(out.density_near_peak, near);
      out.density_near_full += near > 1.0 + 1e-6;
      const double own = *use.density(g, int(t), 0);
      out.density_gcell_full += own > 1.0 + 1e-6;
      out.density_gcell_peak = std::max(out.density_gcell_peak, own);
      out.density_peak = std::max(out.density_peak, density);
      // a hair over 1.0 is the rounding of split cells and site counts, not a cell that does not fit
      if (density > 1.0 + 1e-6) {
        gcell_use[t] = std::max(gcell_use[t], density);
        ++out.density_full_gcells;
        double around = 0;  // sites of the gcells that share their cells
        for (int c = std::max(0, g.col(int(t)) - lr::kDensityReach); c <= std::min(g.cols - 1, g.col(int(t)) + lr::kDensityReach); ++c) {
          for (int r = std::max(0, g.row(int(t)) - lr::kDensityReach); r <= std::min(g.rows - 1, g.row(int(t)) + lr::kDensityReach); ++r) {
            const auto tile = size_t(g.tile(c, r));
            around += double(g.placeable_sites[tile]);
            out.margin_shortage |= margin_sites[tile] > 0;
          }
        }
        at("density", density, around);
      }
    }
    if (options.buffer_drive.fanout) {
      buffer_resources.free_sites.resize(g.size());
      buffer_resources.free_pins.resize(g.size());
      for (size_t t = 0; t < g.size(); ++t) {
        const auto room = g.placeable_sites[t];
        const auto all = g.logic_sites.empty() ? room : g.logic_sites[t];
        const auto pin_sites = fixed_pins.empty() ? all : std::min<int64_t>(all, room + fixed_pins[t]);
        buffer_resources.free_sites[t] = room + margin_sites[t] - overlap_sites[t];
        buffer_resources.free_pins[t] = pin_sites + margin_sites[t] - internal[t] - external[t];
      }
    }
    if (options.buffer_drive.enforce_local_capacity) {
      buffer_resources.window_sites.assign(g.size(), 0.);
      for (size_t t = 0; t < g.size(); ++t) {
        for (int r = std::max(0, g.row(t) - 2); r <= std::min(g.rows - 1, g.row(t) + 2); ++r) {
          for (int c = std::max(0, g.col(t) - 2); c <= std::min(g.cols - 1, g.col(t) + 2); ++c) {
            buffer_resources.window_sites[t] += buffer_resources.free_sites[g.tile(c, r)];
          }
        }
      }
    }
    const auto pins_left = [&](size_t t) {  // the pins term of the verdict, as room left
      const auto room = g.placeable_sites[t];
      const auto all = g.logic_sites.empty() ? room : g.logic_sites[t];
      const auto supply = room > 0 && !fixed_pins.empty() ? std::min<int64_t>(all, room + fixed_pins[t]) : all;
      const double in_margin = std::min(margin_sites[t], repeater_pins[t]);
      return all > 0 ? double(supply) + in_margin - internal[t] - external[t] : margin_sites[t] > 0 ? in_margin - repeater_pins[t] : 0.;
    };
    if ((hints && options.keep_edge_capacity && options.headroom > 0 && !options.buffer_drive.revision) || !options.density_sample.empty()) {
      placement_load.resize(g.size());
      for (size_t t = 0; t < g.size(); ++t) {
        placement_load[t] = {overlap_sites[t] - std::min(margin_sites[t], repeater_sites[t]), pins_left(t)};
      }
    }
    const auto margin_use = [&](const std::vector<double>& repeaters) { return Margin_use{margin_sites, repeaters}; };
    if (options.spread_full_pins && out.pin_full_gcells && !out.density_full_gcells && !out.hard_pin_full_gcells) {
      std::vector<double> available(g.size());
      for (size_t t = 0; t < g.size(); ++t) {
        available[t] = pins_left(t);
      }
      out.pin_moves = spread_full_pins(d, g, cell_pins, cell_tile, repeater, margin_use(repeater_pins), std::move(available), std::move(sites));
    }
    if (options.repair_moves > 0 && (out.pin_full_gcells || out.density_full_gcells)) {
      Repair_state state{.repeater = repeater, .margin_pins = margin_use(repeater_pins), .margin_sites = margin_use(repeater_sites)};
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
      state.overlap = overlap_sites;
      for (size_t t = 0; t < g.size(); ++t) {
        state.available[t] = pins_left(t);
        state.overlap[t] -= std::min(margin_sites[t], repeater_sites[t]);
      }
      out.repairs = repair_full_gcells(d, g, std::move(state), options.repair_moves, int(std::max(1u, options.repair_reach)), &out.repair_left);
      if (!options.buffer_guides) {  // the frame with the planned buffers is the caller's: its cells trade places below
        order_chains(fp, tech, out.repairs);
      }
      std::fprintf(stderr,
                   "legroute plan: local repair proposes %zu cell moves (base reach %u gcells) for %zu gcells over a real pin "
                   "capacity and %zu over a real density; %zu gcells left over by its own count\n",
                   out.repairs.size(), std::max(1u, options.repair_reach), out.pin_full_gcells, out.density_full_gcells, out.repair_left);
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
                 dens.size(), q(dens, .5), q(dens, .9), q(dens, .95), q(dens, .99), out.density_gcells, options.cell_density_limit, q(in, .5), q(in, .95),
                 q(in, .99), out.internal_pin_gcells, internal_limit, q(ex, .5), q(ex, .95), q(ex, .99), out.external_pin_gcells, external_limit);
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
    const auto& low = g.layers[0];
    const auto& next = g.layers[1];
    const double per_low = options.pin_charge * options.pin_stub * double(next.pitch) / double(low.horizontal ? g.tile_w : g.tile_h);
    const double per_next = options.pin_charge * options.pin_stub * double(low.pitch) / double(next.horizontal ? g.tile_w : g.tile_h);
    int64_t charged_h = 0, charged_v = 0, all_h = 0, all_v = 0;
    for (size_t t = 0; t < g.size(); ++t) {
      all_h += cap_h[t];
      all_v += cap_v[t];
      for (const auto& [layer, per] : {
               std::pair{ &low,  per_low},
               std::pair{&next, per_next}
      }) {
        auto& cap = layer->horizontal ? cap_h : cap_v;
        const int take = std::min(cap[t], int(std::lround(per * double(pins[t]))));
        cap[t] -= take;
        (layer->horizontal ? charged_h : charged_v) += take;
      }
    }
    std::fprintf(stderr,
                 "legroute plan: pin charge %lld H / %lld V tile-tracks (%.1f%% / %.1f%% of the capacity; %.3f and %.3f tracks per "
                 "pin on %s and %s)\n",
                 static_cast<long long>(charged_h), static_cast<long long>(charged_v), all_h > 0 ? 100.0 * double(charged_h) / double(all_h) : 0.0,
                 all_v > 0 ? 100.0 * double(charged_v) / double(all_v) : 0.0, per_low, per_next, low.name.c_str(), next.name.c_str());
  }
  if (const auto& hist = options.history; hist && hist->grid == std::array<int64_t, 6>{g.x0, g.y0, g.tile_w, g.tile_h, g.cols, g.rows}) {
    for (auto [tile, loss] : hist->cuts) {
      if (tile < 0 || size_t(tile) >= g.size()) {
        continue;
      }
      cap_h[tile] = std::max(0, cap_h[tile] - loss);
      cap_v[tile] = std::max(0, cap_v[tile] - loss);
    }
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
      tree_v += clock.v[t];
      tree_h += clock.h[t];
      left_v += cap_v[t];
    }
    std::fprintf(stderr, "legroute plan: clock budget %lld V / %lld H tile-tracks (tree estimate %lld V / %lld H; %.1f%% of the remaining V)\n",
                 static_cast<long long>(charged_v), static_cast<long long>(charged_h), static_cast<long long>(tree_v), static_cast<long long>(tree_h),
                 left_v > 0 ? 100.0 * double(charged_v) / double(left_v) : 0.0);
  }
  std::vector<lr::Global_net> nets;
  const auto* retained = options.retained_guides.get();
  absl::flat_hash_map<Pin_label, const physical::Net*> previous;
  if (retained && options.retained_frame) {
    previous.reserve(options.retained_frame->nets.size());
    for (const auto& net : options.retained_frame->nets) {
      if (!net.connections.empty()) {
        const auto& first = net.connections.front();
        previous.emplace(Pin_label(first.instance, first.pin), &net);
      }
    }
  }
  if (retained
      && std::tie(retained->x0, retained->y0, retained->tile_w, retained->tile_h, retained->cols, retained->rows)
             != std::tie(g.x0, g.y0, g.tile_w, g.tile_h, g.cols, g.rows)) {
    throw std::invalid_argument("retained global routes use a different physical grid");
  }
  std::vector<int> seen(g.size(), -1);  // the last net with a pin in the tile
  for (size_t n = 0; n < d.nets.size(); ++n) {
    const auto& net = d.nets[n];
    if (!net.routed || net.clock) {
      continue;
    }
    lr::Global_net request;
    request.net = int(n);
    request.crit = net.crit;
    request.pin_xy.reserve(net.pins.size());
    request.pin_tile.reserve(net.pins.size());
    const auto add = [&](const lr::Pin& pin) {
      const auto access = lr::physical_pin_access(d, g, pin);
      if (std::exchange(seen[size_t(access.tile)], int(n)) != int(n)) {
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
    if (retained) {
      const auto& current = fp.nets[net.frame];
      const auto* original = &current;
      if (options.retained_frame && !current.connections.empty()) {
        const auto& first = current.connections.front();
        const auto found = previous.find(Pin_label(first.instance, first.pin));
        original = found != previous.end() && found->second->connections == current.connections ? found->second : nullptr;
      }
      if (original) {
        const auto old = retained->nets.find(original->name.str());
        if (old != retained->nets.end() && old->second.kind != gcell::Hints::unresolved && old->second.access_tiles == request.pin_tile) {
          request.retained = &old->second;
        }
      }
    }
    if (options.buffer_guides) {
      const auto projected = options.buffer_guides->find(fp.nets[net.frame].name.str());
      if (projected != options.buffer_guides->end() && projected->second.access_tiles == request.pin_tile) {
        request.retained = &projected->second;
      }
    }
    nets.push_back(std::move(request));
  }
  // Repeaters never stand in these cones.
  const auto controlled = [&](const lr::Net& net) {
    const auto& driver = net.pins[size_t(net.driver)];
    const auto& cones = options.buffer_drive.control_drivers;
    return cones && cones->contains(driver.comp < 0 ? "@port:" + fp.terminals.at(size_t(driver.term)).name : fp.components.at(size_t(driver.comp)).name.str());
  };
  const auto connection = [&](const lr::Pin& pin) -> physical::Connection {
    if (pin.comp < 0) {
      return {"PIN", fp.terminals.at(size_t(pin.term)).name};
    }
    return {fp.components.at(size_t(pin.comp)).name, Name(pin.name)};
  };
  // In a revision: the tree that a net has in the plan so far, while it still drives the same pins.
  const auto* revision = options.buffer_drive.fanout ? options.buffer_drive.revision.get() : nullptr;
  const auto standing_tree = [&](const lr::Net& net) -> const gcell::Buffer_assignment* {
    if (!revision || net.driver < 0) {
      return nullptr;
    }
    const auto planned = revision->plan->buffers.find(physical::connection_label(connection(net.pins[size_t(net.driver)])));
    if (planned == revision->plan->buffers.end() || planned->second.sinks.size() + 1 != net.pins.size()) {
      return nullptr;
    }
    size_t sink = 0;
    for (size_t i = 0; i < net.pins.size(); ++i) {
      if (int(i) != net.driver && planned->second.sinks[sink++] != physical::connection_label(connection(net.pins[i]))) {
        return nullptr;
      }
    }
    return &planned->second;
  };
  // ... and what may happen to it.
  using Change = lr::Standing_tree::Change;
  const auto change_of = [&](const lr::Net& net) {
    if (revision->settled.contains(physical::connection_label(connection(net.pins[size_t(net.driver)])))) {
      return Change::none;
    }
    if (revision->joint) {
      if (net.crit > 0 || net.slack < kShortOfTime * timing.clock_period * timing.time_unit_ps) {
        return Change::faster;
      }
      return Change::less;
    }
    if (revision->narrow) {
      return net.crit > 0 ? Change::none : Change::less;
    }
    return net.slack < kShortOfTime * timing.clock_period * timing.time_unit_ps ? Change::faster : Change::none;
  };
  std::deque<lr::Global_tree> standing_ways;
  lr::Crossing crossing;
  auto* memo = options.buffer_drive.fanout ? options.memo.get() : nullptr;
  if (options.buffer_drive.fanout) {
    crossing = lr::crossing_price(g, options.buffer_drive);
    if (const std::array grid{g.x0, g.y0, g.tile_w, g.tile_h, int64_t(g.cols), int64_t(g.rows)}; memo && memo->grid != grid) {
      memo->grid = grid;
      memo->trees.clear();
    }
    for (auto& request : nets) {
      const auto& net = d.nets[size_t(request.net)];
      if (request.endpoints.size() < 2) {
        continue;
      }
      const auto [left, right] = std::ranges::minmax(request.endpoints | std::views::transform([&](int t) { return g.col(t); }));
      const auto [low, high] = std::ranges::minmax(request.endpoints | std::views::transform([&](int t) { return g.row(t); }));
      const double span = double(right - left) * double(g.tile_w) + double(high - low) * double(g.tile_h);
      request.repeated = net.driver >= 0 && span > 2 * options.buffer_drive.reach_dbu && !controlled(net);
      if (request.repeated && (!revision || change_of(net) == Change::faster)) {
        // The last plan kept a way for this net because it got no repeaters. That can be the shortest one, over macros where none can stand.
        request.retained = nullptr;
      }
      if (memo && !request.retained) {
        const auto old = memo->trees.find(fp.nets[net.frame].name);
        request.before = old != memo->trees.end() && old->second.first == request.pin_tile ? &old->second.second : nullptr;
      }
      if (const auto* tree = standing_tree(net)) {
        if (auto way = way_in_plan(*revision->plan, fp.nets[net.frame].name.str(), *tree, request.pin_tile)) {
          standing_ways.push_back(std::move(*way));
          request.before = &standing_ways.back();
          request.retained = nullptr;
        }
      }
    }
  }
  if (probe) {
    // Every net spanning a boundary must consume an edge across it, however
    // far it detours. Only the preliminary yes/no check can stop here.
    std::vector<long> columns(g.cols), rows(g.rows);
    for (int t = 0; size_t(t) < g.size(); ++t) {
      const auto [h, v] = g.edge_limits(t, cap_h, cap_v, options.capacity_share);
      columns[g.col(t)] += std::max(0, h);
      rows[g.row(t)] += std::max(0, v);
    }
    *probe = lr::box_cuts(columns, rows, signal_boxes(g, nets));
    if (probe->minimum_overflow) {
      return std::nullopt;
    }
  }
  const auto routes = lr::global_route(g, cap_h, cap_v, options.capacity_share, nets, options.global_margin, options.global_rounds, net_pops,
                                       options.global_astar_weight, options.global_pattern, options.global_rip_window, options.rescue_pops, &crossing);
  if (memo) {
    for (size_t i = 0; i < nets.size(); ++i) {
      if (routes.trees[i].routed && !routes.trees[i].edges.empty()) {
        memo->trees.insert_or_assign(fp.nets[d.nets[size_t(nets[i].net)].frame].name, std::pair{nets[i].pin_tile, routes.trees[i]});
      }
    }
  }
  if (options.buffer_drive.fanout) {
    auto drive = options.buffer_drive;
    drive.path_ps = d.path_ps;
    const auto& macro = tech.macros.at(drive.master);
    const double base_area = macro.width * macro.height;
    double remaining_area = drive.area_budget;
    const auto smallest = std::ranges::find(drive.strengths, drive.master, &Legroute_options::Buffer_drive::Strength::master);
    buffer_resources.edge_limit.resize(2 * g.size());
    buffer_resources.edge_use.resize(2 * g.size());
    for (int t = 0; size_t(t) < g.size(); ++t) {
      if (g.col(t) + 1 < g.cols) {
        buffer_resources.edge_limit[2 * t] = int(std::floor(options.capacity_share * std::min(cap_h[t], cap_h[t + 1])));
      }
      if (g.row(t) + 1 < g.rows) {
        buffer_resources.edge_limit[2 * t + 1] = int(std::floor(options.capacity_share * std::min(cap_v[t], cap_v[t + g.cols])));
      }
    }
    for (const auto& route : routes.trees) {
      for (auto [a, b] : route.edges) {
        ++buffer_resources.edge_use[2 * std::min(a, b) + int(g.row(a) != g.row(b))];
      }
    }
    auto guides = std::make_shared<std::map<std::string, gcell::Hints::Net>>();
    size_t alternatives = 0, regrouped = 0, nonlocal = 0, recovered_forks = 0, direct_nets = 0, direct_sinks = 0;
    size_t overloaded = 0, overloaded_staged = 0;  // short nets off the critical paths past their source's load limit
    double direct_gain_ps = 0;
    size_t timed_nets = 0, timed_buffers = 0;
    double timed_gain_ps = 0, timed_gain_sum_ps = 0;
    int farthest = 0;
    std::string split_example;
    double max_added_ps = 0;
    std::optional<physical::Floorplan> staged;
    gcell::Buffer_assignments plans;
    std::set<Name> used_cells, used_nets;
    std::vector<size_t> original_net, priority(nets.size());
    std::iota(priority.begin(), priority.end(), 0);
    // The criticality ends a little above the worst slack. When the budget cannot serve every net, the others follow by their slack.
    std::stable_sort(priority.begin(), priority.end(), [&](size_t a, size_t b) {
      return nets[a].crit != nets[b].crit ? nets[a].crit > nets[b].crit : d.nets[size_t(nets[a].net)].slack < d.nets[size_t(nets[b].net)].slack;
    });
    if (drive.served_first) {
      std::vector<size_t> turn(fp.nets.size(), drive.served_first->size());
      for (size_t i = 0; i < drive.served_first->size(); ++i) {
        turn.at((*drive.served_first)[i]) = i;
      }
      std::ranges::stable_sort(priority, {}, [&](size_t i) { return turn[size_t(d.nets[size_t(nets[i].net)].frame)]; });
    }
    if (drive.largest_first_over) {
      const auto load = [&](size_t i) {
        const size_t pins = d.nets[size_t(nets[i].net)].pins.size();
        return pins > drive.largest_first_over + 1 ? pins : size_t(0);
      };
      std::stable_sort(priority.begin(), priority.end(), [&](size_t a, size_t b) { return load(a) > load(b); });
    }
    for (const auto& net : d.nets) {
      if (net.crit > 0) {
        buffer_resources.critical_slack_ps = std::max(buffer_resources.critical_slack_ps, net.slack);
      }
    }
    // The trees that a revision leaves as they are or makes smaller come first, so that the others find the room that these give. The room
    // of all standing trees is set aside until the turn of their net, so that none loses its tree to a net before it.
    std::vector<const gcell::Buffer_assignment*> standing_trees(nets.size());
    ptrdiff_t standing_cells = 0;
    double standing_area = 0;
    const auto set_aside = [&](const gcell::Buffer_assignment& tree, int sign) {
      for (size_t b = 0; b < tree.masters.size(); ++b) {
        const auto& stage = tech.macros.at(tree.masters[b]);
        const double area = sign * stage.width * stage.height;
        standing_cells += sign;
        standing_area += area;
        if (!buffer_resources.window_sites.empty()) {
          const int tile = tree.topology.branches[b].tile;
          const double sites = area * g.dbu * g.dbu / (double(g.site) * double(g.row_h));
          buffer_resources.free_sites[tile] -= sites;
          buffer_resources.free_pins[tile] -= 2 * sign;
          for (int r = std::max(0, g.row(tile) - 2); r <= std::min(g.rows - 1, g.row(tile) + 2); ++r) {
            for (int c = std::max(0, g.col(tile) - 2); c <= std::min(g.cols - 1, g.col(tile) + 2); ++c) {
              buffer_resources.window_sites[g.tile(c, r)] -= sites;
            }
          }
        }
      }
    };
    if (revision) {
      for (size_t i = 0; i < nets.size(); ++i) {
        if ((standing_trees[i] = standing_tree(d.nets[size_t(nets[i].net)]))) {
          set_aside(*standing_trees[i], 1);
        }
      }
      std::stable_partition(priority.begin(), priority.end(),
                            [&](size_t i) { return standing_trees[i] && change_of(d.nets[size_t(nets[i].net)]) != Change::faster; });
    }
    size_t remaining = drive.max_cells;
    enum class Refusal { growth, control, no_fit, excluded, no_need };
    constexpr std::array reasons{"growth budget", "control cone", "no admissible buffered tree", "clock or unrouted", "time to spare"};
    struct Deferred {
      size_t sinks = 0, net = 0, cells = 0;
      double area = 0.;
    };
    std::array<Deferred, reasons.size()> unbuffered{};
    std::vector<std::pair<size_t, size_t>> starved;  // sinks, original net
    struct Unrepeated {
      size_t tiles = 0, net = 0, sinks = 0;  // net: index in d.nets
      const char* detail = nullptr;
    };
    std::array<Unrepeated, reasons.size()> unrepeated{};  // per reason, the longest net past the repeater reach that keeps its bare wire
    for (size_t i : priority) {
      const auto& net = d.nets[size_t(nets[i].net)];
      const auto& tree = routes.trees[i];
      if (standing_trees[i]) {
        set_aside(*standing_trees[i], -1);
      }
      const auto beyond_reach = [&](Refusal why, const char* detail = nullptr) {
        if (tree.edges.size() * double(std::max(g.tile_w, g.tile_h)) <= drive.reach_dbu) {
          return;
        }
        out.buffer_demand.bare_long_nets += why == Refusal::no_fit;
        if (auto& longest = unrepeated[size_t(why)]; tree.edges.size() > longest.tiles) {
          longest = {tree.edges.size(), size_t(nets[i].net), net.pins.size() - 1, detail};
        }
      };
      if (!tree.routed || net.clock || net.propagated_clock || net.constant || net.driver < 0 || net.pins.size() < 2) {
        if (tree.routed && !net.constant && net.driver >= 0 && net.pins.size() >= 2) {
          beyond_reach(Refusal::excluded);
        }
        continue;
      }
      const auto& driver_pin = net.pins[net.driver];
      auto fanout = drive.fanout;
      if (driver_pin.comp >= 0 && drive.owner_limits) {
        const auto it = drive.owner_limits->find(fp.components.at(driver_pin.comp).name.str());
        if (it != drive.owner_limits->end()) {
          fanout = std::min(fanout, it->second);
        }
      }
      const size_t sinks_count = net.pins.size() - 1;
      const auto refused = [&](Refusal why, const char* detail = nullptr) {
        if (why != Refusal::control) {
          out.buffer_demand.worst_root = std::max(out.buffer_demand.worst_root, sinks_count);
        }
        beyond_reach(why, detail);
        if (sinks_count <= fanout) {
          return;
        }
        if (why != Refusal::control) {
          starved.emplace_back(sinks_count, size_t(net.frame));
        }
        auto& largest = unbuffered[size_t(why)];
        if (sinks_count > largest.sinks) {
          largest = {sinks_count, size_t(net.frame), remaining, remaining_area};
          if (why == Refusal::growth) {
            out.buffer_demand.largest_deferred = sinks_count;
            out.buffer_demand.deferred_net = net.frame;
          }
        }
      };
      // While placement is still moving cells, reserve only for sampled
      // enables that need the long-net routing model. Timed revisions
      // on stable guides can use the actual deadline of every branch.
      const bool defer_enable = !options.virtual_clock_master.empty() && drive.sampled_enable_drivers && !nets[i].repeated && driver_pin.comp >= 0
                                && drive.sampled_enable_drivers->contains(fp.components.at(driver_pin.comp).name.str());
      if (controlled(net) || defer_enable) {
        refused(Refusal::control);
        continue;
      }
      lr::Standing_tree standing;
      if (revision) {
        standing = {standing_trees[i], change_of(net)};
        if (!standing.tree && standing.change != Change::faster && !revision->plan->buffers.contains(physical::connection_label(connection(driver_pin)))) {
          refused(sinks_count > fanout ? Refusal::no_fit : Refusal::no_need);  // it does without repeaters, and in time
          continue;
        }
      }
      const size_t cells_left = remaining - std::min(remaining, size_t(standing_cells));
      const double area_left = std::max(0., remaining_area - standing_area);
      if (!cells_left || area_left + 1e-9 < base_area) {
        refused(Refusal::growth);
        continue;
      }
      const bool driven_input = driver_pin.comp < 0 && timing.port_drives && timing.port_drives->contains(fp.terminals.at(driver_pin.term).name);
      const bool short_net = net.pins.size() <= fanout + 1 && tree.edges.size() * double(std::max(g.tile_w, g.tile_h)) <= drive.reach_dbu;
      const double default_ff = smallest == drive.strengths.end() ? 0 : smallest->input_ff;
      const auto wire_ff = [&] {  // the route's gcell edges plus each pin's way to its gcell centre
        double length = 0;
        for (auto [a, b] : tree.edges) {
          length += g.row(a) == g.row(b) ? g.tile_w : g.tile_h;
        }
        for (size_t j = 1; j < nets[i].pin_tile.size(); ++j) {
          const int t = nets[i].pin_tile[j];
          const auto [x, y] = nets[i].pin_xy[j];
          length += std::abs(x - g.cx(g.col(t))) + std::abs(y - g.cy(g.row(t)));
        }
        return drive.wire_cap_ff_dbu * length;
      };
      bool over_limit = false;
      if (driver_pin.comp >= 0 && drive.pins) {
        const auto key = std::pair{Name(fp.components.at(driver_pin.comp).macro), Name(driver_pin.name)};
        const auto it = drive.pins->output_max_ff.find(key);
        nets[i].source_max_ff = it == drive.pins->output_max_ff.end() ? 0 : it->second;
        const auto slew = drive.pins->output_max_ps.find(key);
        nets[i].source_max_ps = slew == drive.pins->output_max_ps.end() ? 0 : slew->second;
      }
      if (!standing.tree && short_net && !driven_input && (driver_pin.comp < 0 || !drive.pins || net.crit <= 0)) {
        // A short net off the critical paths needs no stage for its timing. It still needs one when its pins and wire
        // load the source past its Liberty capacitance or transition limit.
        const double limit_ff = nets[i].source_max_ff;
        double load = 0;
        for (size_t j = 0; limit_ff > 0 && load <= limit_ff && j < net.pins.size(); ++j) {
          const auto& pin = net.pins[j];
          if (int(j) == net.driver || pin.comp < 0) {
            continue;
          }
          const auto it = drive.pins->input_ff.find({fp.components.at(pin.comp).macro, Name(pin.name)});
          load += it == drive.pins->input_ff.end() ? default_ff : it->second;
        }
        if (limit_ff <= 0 || (load <= limit_ff && load + wire_ff() <= limit_ff)) {
          refused(Refusal::no_need);
          continue;
        }
        over_limit = true;
        ++overloaded;
      }
      double source_ohm = 0;
      if (drive.pins && (driver_pin.comp >= 0 || driven_input)) {
        const auto key = driver_pin.comp >= 0 ? std::pair{Name(fp.components.at(driver_pin.comp).macro), Name(driver_pin.name)}
                                              : timing.port_drives->at(fp.terminals.at(driver_pin.term).name);
        const auto it = drive.pins->output_ohm.find(key);
        if (it != drive.pins->output_ohm.end()) {
          source_ohm = it->second;
        }
      }
      // A search by slack can put only the readers that can wait behind a buffer. The two rules below ask for one that serves the
      // whole short net better than its source does.
      const bool by_slack = drive.timed_trees && drive.critical_sinks && net.crit > 0 && source_ohm > 0;
      if (!standing.tree && short_net && !by_slack && !over_limit
          && std::ranges::none_of(drive.strengths, [&](const auto& s) { return s.resistance_ohm < source_ohm && s.fanout >= net.pins.size() - 1; })) {
        refused(Refusal::no_need);
        continue;
      }
      std::vector<double> sink_ff, sink_slack;
      // A sink's slack contains the delay of whatever tree the timing assumed for this net. Count its budget from the
      // source instead, required time minus the arrival at the source, so the shapes compared here start from the same time.
      const auto* source_time = driver_pin.comp < 0 ? timing.find_label(fp.terminals.at(driver_pin.term).name)
                                                    : timing.find_label(Pin_label(fp.components.at(driver_pin.comp).name, Name(driver_pin.name)));
      const bool from_source = source_time && source_time->arrival && std::isfinite(*source_time->arrival);
      for (size_t j = 0; j < net.pins.size(); ++j) {
        if (int(j) == net.driver) {
          continue;
        }
        const auto& pin = net.pins[j];
        const auto rank
            = pin.comp < 0 ? timing.find_rank(fp.terminals.at(pin.term).name) : timing.find_rank(Pin_label(fp.components.at(pin.comp).name, Name(pin.name)));
        double cap = rank ? rank->capacitance_ff : 0.;
        if (drive.critical_sinks) {
          double budget = rank ? rank->slack : std::numeric_limits<double>::infinity();
          if (from_source) {
            const auto* sink_time = pin.comp < 0 ? timing.find_label(fp.terminals.at(pin.term).name)
                                                 : timing.find_label(Pin_label(fp.components.at(pin.comp).name, Name(pin.name)));
            budget = sink_time && sink_time->required && std::isfinite(budget) ? *sink_time->required - *source_time->arrival
                                                                               : std::numeric_limits<double>::infinity();
          }
          sink_slack.push_back(budget * timing.time_unit_ps);
        }
        if (cap <= 0 && pin.comp >= 0 && drive.pins) {
          const auto it = drive.pins->input_ff.find({fp.components.at(pin.comp).macro, Name(pin.name)});
          if (it != drive.pins->input_ff.end()) {
            cap = it->second;
          }
        }
        sink_ff.push_back(cap > 0 || (pin.comp < 0 && rank) ? cap : default_ff);
      }
      if (!standing.tree && short_net && !over_limit) {
        // Even below the reach and fanout limits a weak logic output can lose a full
        // gate delay to its load. Price the actual pin capacitances and shared wire
        // first so ordinary local nets need no candidate trees.
        const double load = std::accumulate(sink_ff.begin(), sink_ff.end(), 0.) + wire_ff();
        const bool worth = by_slack ? source_ohm * load * 1e-3 > drive.timed_buffer_cost * drive.path_ps  // the most that a buffer can take off the source
                                    : std::ranges::any_of(drive.strengths, [&](const auto& s) {
                                        return s.area <= area_left + 1e-9 && s.isolates(source_ohm, load, sink_ff.size(), driven_input ? 0. : s.intrinsic_ps);
                                      });
        if (!worth) {
          refused(Refusal::no_need);
          continue;
        }
      }
      nets[i].source_carries = sinks_count <= fanout && source_ohm > 0 && driver_pin.comp >= 0
                               && source_carries(drive, {Name(fp.components.at(driver_pin.comp).macro), Name(driver_pin.name)}, source_ohm,
                                                 std::accumulate(sink_ff.begin(), sink_ff.end(), 0.), wire_ff());
      std::optional<Legroute_options::Buffer_drive> local;
      if (fanout != drive.fanout) {
        local = drive;
        local->fanout = fanout;
        for (auto& strength : local->strengths) {
          strength.fanout = std::min(strength.fanout, fanout);
        }
      }
      if (!sink_slack.empty()) {
        out.buffer_demand.bare.emplace_back(lr::unbuffered_slack(g, nets[i], tree, drive, sink_ff, sink_slack, source_ohm), size_t(net.frame));
      }
      auto selected = lr::choose_buffer_tree(g, nets[i], tree, local ? *local : drive, sink_ff, source_ohm, base_area, cells_left, area_left,
                                             buffer_resources, sink_slack, standing);
      if (!selected) {
        if (sinks_count > fanout && buffer_resources.refusal && starved.size() < 16) {
          const auto label
              = driver_pin.comp < 0 ? fp.terminals.at(driver_pin.term).name : std::format("{}:{}", fp.components.at(driver_pin.comp).name, driver_pin.name);
          std::fprintf(stderr, "legroute plan: %s from %s exceeds fanout by %zu (%zu loads, cap %u), blocked by %s\n", fp.nets[net.frame].name.str().c_str(),
                       label.c_str(), sinks_count - fanout, sinks_count, fanout, buffer_resources.refusal);
        }
        // Each stage can take at most fanout - 1 direct loads off the source.
        const size_t minimum = sinks_count > fanout ? (sinks_count - 2) / (fanout - 1) : 0;
        refused(minimum > cells_left || minimum * base_area > area_left + 1e-9 ? Refusal::growth
                : buffer_resources.refusal                                     ? Refusal::no_fit
                                                                               : Refusal::no_need,
                buffer_resources.refusal);
        continue;
      }
      out.buffer_demand.worst_root = std::max(out.buffer_demand.worst_root, selected->topology.root.size());
      remaining -= selected->masters.size();
      remaining_area -= selected->area;
      alternatives += selected->alternate;
      recovered_forks += selected->recovered_forks;
      regrouped += selected->regrouped;
      direct_nets += selected->direct_sinks > 0;
      overloaded_staged += over_limit;
      direct_sinks += selected->direct_sinks;
      direct_gain_ps = std::max(direct_gain_ps, selected->direct_gain_ps);
      if (selected->timed) {
        ++timed_nets;
        timed_buffers += selected->masters.size();
        timed_gain_ps = std::max(timed_gain_ps, selected->timed_gain_ps);
        timed_gain_sum_ps += selected->timed_gain_ps;
      }
      nonlocal += selected->farthest_split_tiles > 1;
      max_added_ps = std::max(max_added_ps, selected->max_added_ps);
      if (selected->farthest_split_tiles > farthest) {
        farthest = selected->farthest_split_tiles;
        split_example = std::format("{} sink {} driver tile {} -> {}", fp.nets[net.frame].name, selected->moved_sink, selected->old_parent_tile,
                                    selected->new_parent_tile);
      }
      if (!staged) {
        staged = fp;
        for (const auto& c : fp.components) {
          used_cells.insert(c.name);
        }
        for (const auto& n : fp.nets) {
          used_nets.insert(n.name);
        }
      }
      const auto source = connection(net.pins[net.driver]);
      const std::string driver = physical::connection_label(source);
      auto& assignment = plans[driver];
      assignment.master = drive.master;
      assignment.topology = std::move(selected->topology);
      assignment.masters = std::move(selected->masters);
      assignment.segments = std::move(selected->segments);
      std::vector<physical::Connection> sinks;
      for (size_t j = 0; j < net.pins.size(); ++j) {
        if (int(j) != net.driver) {
          sinks.push_back(connection(net.pins[j]));
          assignment.sinks.push_back(physical::connection_label(sinks.back()));
        }
      }
      std::vector<Name> children;
      for (const auto& branch : assignment.topology.branches) {
        const auto& stage_master = assignment.masters.at(children.size());
        const auto& stage_macro = tech.macros.at(stage_master);
        const int64_t w = std::llround(stage_macro.width * g.dbu), h = std::llround(stage_macro.height * g.dbu);
        std::string name = std::format("{}{}_{}", gcell::kRepeater_prefix, net.frame, children.size());
        while (!used_cells.emplace(name).second) {
          name += "_";
        }
        children.emplace_back(name);
        assignment.instances.push_back(name);
        Ann_place pose(g.cx(g.col(branch.tile)) - w / 2, g.cy(g.row(branch.tile)) - h / 2, w, h);
        pose.status = Ann_place::Status::PLACED;
        staged->components.push_back({name, stage_master, pose});
      }
      const auto connect = [&](physical::Net& segment, const physical::Connection& head, const std::vector<int>& loads, size_t stage) {
        if (selected->alternate) {
          auto& hint = (*guides)[segment.name.str()];
          hint.access_tiles.push_back(stage == children.size() ? nets[i].pin_tile.front() : assignment.topology.branches[stage].tile);
          for (int id : loads) {
            hint.access_tiles.push_back(id < 0 ? assignment.topology.branches[-1 - id].tile : nets[i].pin_tile[id + 1]);
          }
          for (int e : selected->stage_edges[stage]) {
            hint.edges.push_back(e / 2);
            hint.edges.push_back(e / 2 + (e % 2 ? g.cols : 1));
          }
          hint.kind = hint.edges.empty() ? gcell::Hints::single : gcell::Hints::routed;
        }
        segment.connections = {head};
        for (int id : loads) {
          if (id < 0) {
            segment.connections.push_back({children.at(-1 - id), drive.input});
          } else {
            segment.connections.push_back(sinks.at(id));
          }
        }
      };
      connect(staged->nets.at(net.frame), source, assignment.topology.root, children.size());
      for (size_t j = 0; j < children.size(); ++j) {
        physical::Net segment;
        std::string name = gcell::stage_net(children[j].str());
        while (!used_nets.emplace(name).second) {
          name += "_";
        }
        segment.name = name;
        segment.use = "SIGNAL";
        connect(segment, {children[j], drive.output}, assignment.topology.branches[j].loads, j);
        staged->nets.push_back(std::move(segment));
        original_net.push_back(net.frame);
      }
    }
    for (size_t i = 0; i < unbuffered.size(); ++i) {
      const auto& missed = unbuffered[i];
      if (missed.sinks) {
        std::fprintf(stderr, "legroute plan: largest unbuffered net for %s: %s (%zu sinks, %zu cells and %.3f um2 left)\n", reasons[i],
                     fp.nets[missed.net].name.str().c_str(), missed.sinks, missed.cells, missed.area);
      }
    }
    for (size_t i = 0; i < unrepeated.size(); ++i) {
      const auto& longest = unrepeated[i];
      if (!longest.tiles) {
        continue;
      }
      const auto& net = d.nets[longest.net];
      const auto& from = net.pins[size_t(net.driver)];
      const std::string driver = from.comp < 0 ? "port " + fp.terminals.at(from.term).name : std::format("{}:{}", fp.components.at(from.comp).name, from.name);
      const std::string why = longest.detail ? std::format("{} ({})", reasons[i], longest.detail) : reasons[i];
      std::fprintf(stderr, "legroute plan: longest net left without repeaters for %s: %s from %s (%zu gcells, %zu sinks; reach %.1f gcells)\n", why.c_str(),
                   fp.nets[net.frame].name.str().c_str(), driver.c_str(), longest.tiles, longest.sinks, drive.reach_dbu / double(std::max(g.tile_w, g.tile_h)));
    }
    if (out.buffer_demand.bare_long_nets) {
      std::fprintf(stderr, "legroute plan: %zu nets beyond the reach of a repeater found no place for one\n", out.buffer_demand.bare_long_nets);
    }
    std::ranges::sort(starved, [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    for (const auto& [sinks, net] : starved) {
      out.buffer_demand.starved_nets.push_back(net);
    }
    if (staged) {
      // Measure the split trees with the normal net, site, pin-access and track accounting. The original
      // DEF and its graph stay untouched until the accepted verdict hands these particular branches back.
      out.buffer_demand.planned = staged->components.size() - fp.components.size();
      auto measure = options;
      std::fprintf(
          stderr,
          "legroute plan: selected alternate Steiner trees for %zu of %zu buffered nets; %zu changed sink grouping, %zu moved a driving stage beyond one gcell; largest shift %d gcells (%s), maximum modeled sink increase %.3f ps\n",
          alternatives, plans.size(), regrouped, nonlocal, farthest, split_example.c_str(), max_added_ps);
      if (direct_nets) {
        std::fprintf(stderr, "legroute plan: kept %zu critical sinks of %zu nets off the fanout stages; largest modeled slack gain %.3f ps\n", direct_sinks,
                     direct_nets, direct_gain_ps);
      }
      if (timed_nets) {
        std::fprintf(stderr, "legroute plan: %zu critical nets took the slack-driven tree (%zu buffers); modeled slack gain mean %.3f ps, largest %.3f ps\n",
                     timed_nets, timed_buffers, timed_gain_sum_ps / double(timed_nets), timed_gain_ps);
      }
      if (overloaded) {
        std::fprintf(stderr, "legroute plan: %zu short nets off the critical paths exceed the driver load limit; %zu got a stage\n", overloaded,
                     overloaded_staged);
      }
      if (recovered_forks) {
        std::fprintf(stderr, "legroute plan: retained buffering on %zu high-fanout nets by regrouping sinks at available forks\n", recovered_forks);
      }
      measure.buffer_drive = {};
      measure.buffer_guides = std::move(guides);
      measure.retained_tile_width = g.tile_w;
      auto report = legroute_plan(tech, *staged, timing, measure, power, profile, net_pops, congestion, tree_report, hints, cut);
      if (hints) {
        if (!drive.forks.empty() && !legroute_failure(report, false, "real").failed) {
          measure_forks(tech, *staged, timing, measure, drive, power, profile, net_pops, plans);
        }
        hints->buffers = std::move(plans);
      }
      for (auto& fail : report.failures) {
        if (fail.net_index >= fp.nets.size()) {
          fail.net_index = original_net.at(fail.net_index - fp.nets.size());
        }
      }
      report.buffer_demand = out.buffer_demand;
      report.unbuffered_local_residual = out.local_residual();
      report.component_pressure.resize(fp.components.size());
      report.component_hot_distance.resize(fp.components.size());
      std::erase_if(report.repairs, [&](const auto& move) { return move.component >= fp.components.size(); });
      order_chains(fp, tech, report.repairs);
      std::erase_if(report.pin_moves, [&](const auto& move) { return move.component >= fp.components.size(); });
      return report;
    }
  }
  if (tree_report) {
    // Each physical terminal has its own row even when several terminals share a tile.
    // Tile pairs are the coarse tree before any detailed routing or track assignment.
    *tree_report << "net\trecord\tinstance_or_from\tpin_or_to\ttile\n";
    for (size_t i = 0; i < nets.size(); ++i) {
      const auto& net = d.nets[size_t(nets[i].net)];
      const auto& name = fp.nets[net.frame].name;
      for (const auto& pin : net.pins) {
        *tree_report << name << "\tpin\t" << (pin.comp < 0 ? "PIN" : fp.components[size_t(pin.comp)].name.str()) << '\t' << pin.name << '\t'
                     << lr::physical_pin_access(d, g, pin).tile << '\n';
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
    const double real_share = legroute_real_share(options, profile ? profile : physical::detect_tech_profile(tech, physical::Tech_policy::route));
    std::vector<size_t> edge_h(g.size(), 0), edge_v(g.size(), 0);
    for (const auto& tree : routes.trees) {
      for (const auto& [a, b] : tree.edges) {
        ++(g.row(a) == g.row(b) ? edge_h : edge_v)[size_t(std::min(a, b))];
      }
    }
    std::vector<double> route_use(g.size(), 0);
    std::vector<char> route_vertical(g.size(), 0);
    std::vector<int> route_limit(g.size(), 0);
    for (int t = 0; t < int(g.size()); ++t) {
      for (const bool h : {true, false}) {
        const int n = h ? (g.col(t) + 1 < g.cols ? t + 1 : -1) : (g.row(t) + 1 < g.rows ? t + g.cols : -1);
        const auto demand = (h ? edge_h : edge_v)[size_t(t)];
        if (n < 0 || demand == 0) {
          continue;
        }
        const auto& cap = h ? cap_h : cap_v;
        const int limit = int(std::floor(real_share * double(std::min(cap[size_t(t)], cap[size_t(n)]))));
        const double use = limit > 0 ? double(demand) / double(limit) : double(demand) + 1.0;  // no room at all: over 1
        out.route_peak = std::max(out.route_peak, use);
        if (use > route_use[size_t(t)]) {
          route_use[size_t(t)] = use;
          route_vertical[size_t(t)] = !h;
          route_limit[size_t(t)] = limit;
        }
      }
      if (route_use[size_t(t)] > 1.0) {
        ++out.route_full_gcells;
        out.full_gcells.push_back({route_vertical[size_t(t)] ? "route_v" : "route_h", g.col(t), g.row(t), double(g.cx(g.col(t))) / double(g.dbu),
                                   double(g.cy(g.row(t))) / double(g.dbu), route_use[size_t(t)],
                                   double((route_vertical[size_t(t)] ? edge_v : edge_h)[size_t(t)]), double(route_limit[size_t(t)])});
      }
    }
    std::ranges::stable_sort(out.full_gcells, std::ranges::greater{}, &Legroute_plan_report::Gcell_over::value);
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
          congestion->hard_pin_ratio[size_t(g.col(int(t))) * size_t(g.rows) + size_t(g.row(int(t)))] = double(hard_pins[t]) / out.hard_pin_limit;
        }
      }
      for (size_t t = 0; t < g.size(); ++t) {
        const double hard = !hard_pins.empty() && out.hard_pin_limit > 0 ? double(hard_pins[t]) / out.hard_pin_limit : 0.0;
        congestion->hard_pin_use[size_t(g.col(int(t))) * size_t(g.rows) + size_t(g.row(int(t)))] = std::max(hard, gcell_use[t]);
      }
    }
  }
  if (cut) {
    *cut = legroute_cut_check(*congestion, signal_boxes(g, nets));
  }
  const auto pressure = [&](int a, int b) {
    const bool h = g.row(a) == g.row(b);
    const auto& cap = h ? cap_h : cap_v;
    const int limit = std::max(1, int(std::floor(options.capacity_share * std::min(cap[size_t(a)], cap[size_t(b)]))));
    return std::max(1.0, double((h ? use_h : use_v)[size_t(a)]) / limit);
  };
  const auto cell_tile = [&](int component) {
    const auto& pose = fp.components[size_t(component)].place;
    const auto& macro = *d.macro[size_t(component)];
    const bool swap = physical::swaps_axes(pose.orientation);
    return g.tile_of(pose.x + (swap ? macro.height : macro.width) * fp.dbu / 2, pose.y + (swap ? macro.width : macro.height) * fp.dbu / 2);
  };
  if (!options.density_sample.empty()) {
    const auto sample_start = lr::Clock::now();
    std::vector<int> tiles, selected;
    std::vector<char> needed(g.size());
    for (size_t c : options.density_sample) {
      const int tile = c < d.macro.size() && d.macro[c] ? cell_tile(int(c)) : -1;
      tiles.push_back(tile);
      if (tile >= 0 && !needed[tile]) {
        selected.push_back(tile);
        needed[tile] = 1;
      }
    }
    if (!selected.empty()) {
      // Read the final trees of this solve once. No DEF, pin names, Steiner
      // topology or persistent per-net hints are needed for learning.
      gcell::Hints grid;
      grid.tile_w = g.tile_w;
      grid.tile_h = g.tile_h;
      grid.cols = g.cols;
      grid.rows = g.rows;
      grid.site_pitch = g.site;
      grid.row_height = g.row_h;
      grid.site_capacity.assign(g.placeable_sites.begin(), g.placeable_sites.end());
      grid.placement_load.swap(placement_load);
      const auto cg = lr::route_congestion(d, g, routes, nets, cap_h, cap_v);
      for (int t = 0; t < int(g.size()); ++t) {
        const size_t k = size_t(g.col(t)) * g.rows + g.row(t);
        grid.util_h.push_back(k < cg.horizontal.size() ? float(cg.horizontal[k]) : 0);
        grid.util_v.push_back(k < cg.vertical.size() ? float(cg.vertical[k]) : 0);
      }
      const auto visit = [&](const auto& consume) {
        gcell::Hints::Net net;
        for (size_t i = 0; i < nets.size(); ++i) {
          const auto& tree = routes.trees[i];
          if (!tree.routed || tree.edges.empty()) {
            continue;
          }
          net.access_tiles = nets[i].pin_tile;
          net.edges.clear();
          for (const auto& [a, b] : tree.edges) {
            net.edges.push_back(a);
            net.edges.push_back(b);
          }
          net.gcells = net.edges;
          net.gcells.insert(net.gcells.end(), net.access_tiles.begin(), net.access_tiles.end());
          std::ranges::sort(net.gcells);
          net.gcells.erase(std::unique(net.gcells.begin(), net.gcells.end()), net.gcells.end());
          consume(net);
        }
      };
      const auto map = pressure_map(grid, .05, visit, selected);
      grid.placement_load.swap(placement_load);
      if (!map.tiles.empty()) {
        out.sample_tiles = selected.size();
        for (int t : tiles) {
          out.sample_pressure.push_back(t < 0 ? -1. : map.tiles[t].pressure());
          out.sample_detours += t >= 0 && (map.tiles[t].detours || map.tiles[t].bypassed);
        }
      }
    }
    out.sample_seconds = lr::seconds_since(sample_start);
  }
  if (hints) {
    // The gcell decisions the detailed router is bound to: the grid, every routed
    // net's gcells (its pins' tiles and the tiles of its tree), every cell's gcell, and the use of each gcell.
    *hints = {};
    hints->x0 = g.x0;
    hints->y0 = g.y0;
    hints->tile_w = g.tile_w;
    hints->tile_h = g.tile_h;
    hints->cols = g.cols;
    hints->rows = g.rows;
    hints->open_margins = options.open_margins;
    if (!placement_load.empty()) {
      hints->placement_load = std::move(placement_load);
      hints->site_pitch = g.site;
      hints->row_height = g.row_h;
    }
    if (options.keep_edge_capacity) {
      hints->site_capacity.assign(g.placeable_sites.begin(), g.placeable_sites.end());
      if (!g.dr_placeable_sites.empty() && g.dr_placeable_sites != g.placeable_sites) {
        hints->dr_site_capacity.assign(g.dr_placeable_sites.begin(), g.dr_placeable_sites.end());
      }
      hints->edge_capacity.resize(2 * g.size());
      for (size_t t = 0; t < g.size(); ++t) {
        if (g.col(t) + 1 < g.cols) {
          hints->edge_capacity[2 * t] = int(std::floor(options.capacity_share * std::min(cap_h[t], cap_h[t + 1])));
        }
        if (g.row(t) + 1 < g.rows) {
          hints->edge_capacity[2 * t + 1] = int(std::floor(options.capacity_share * std::min(cap_v[t], cap_v[t + g.cols])));
        }
      }
    }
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
    // Several plans of the whole design live at the same time: each list gets the room that it needs and no more.
    std::vector<int> crossed;
    for (size_t n = 0; n < nets.size(); ++n) {
      const auto& net = d.nets[size_t(nets[n].net)];
      const auto& tree = routes.trees[n];
      gcell::Hints::Net hint;
      hint.pins = uint32_t(net.pins.size());
      // SPEF also needs the router's actual access tile. A pin centroid
      // can be in the next tile even when no detailed route follows.
      if (options.keep_edge_capacity || options.keep_layer_capacity) {
        hint.access_tiles = nets[n].pin_tile;
      }
      hint.edges.reserve(2 * tree.edges.size());
      for (const auto& [a, b] : tree.edges) {
        hint.edges.push_back(a);
        hint.edges.push_back(b);
        hint.pressure = std::max(hint.pressure, float(pressure(a, b)));
      }
      crossed = nets[n].endpoints;
      crossed.insert(crossed.end(), hint.edges.begin(), hint.edges.end());
      std::sort(crossed.begin(), crossed.end());
      hint.gcells.assign(crossed.begin(), std::unique(crossed.begin(), crossed.end()));
      hint.kind = !tree.routed ? gcell::Hints::unresolved : tree.edges.empty() ? gcell::Hints::single : gcell::Hints::routed;
      hint.no_pattern = tree.routed && tree.maze && tree.no_pattern;
      if (tree.routed && !tree.steiner.locations.empty()) {  // the tree both routers follow
        hint.tree_xy.reserve(2 * tree.steiner.locations.size());
        hint.tree_edges.reserve(2 * tree.steiner.edges.size());
        hint.tree_pins.reserve(net.pins.size());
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
          p.comp = pin.comp;
          p.name = pin.comp >= 0 ? std::string(pin.name) : std::string(fp.terminals[size_t(pin.term)].name);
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
  std::vector<char> hot(g.size(), 0);
  for (size_t n = 0; n < nets.size(); ++n) {
    const auto& request = nets[n];
    const auto& net = d.nets[size_t(request.net)];
    const auto& tree = routes.trees[n];
    if (!tree.routed) {
      int x0 = g.cols, x1 = -1, y0 = g.rows, y1 = -1;
      for (int tile : request.endpoints) {
        x0 = std::min(x0, g.col(tile));
        x1 = std::max(x1, g.col(tile));
        y0 = std::min(y0, g.row(tile));
        y1 = std::max(y1, g.row(tile));
      }
      out.failures.push_back({net.frame, fp.nets[net.frame].name, net.pins.size(), request.endpoints.size(), std::max(0, x1 - x0), std::max(0, y1 - y0),
                              tree.search_limited, tree.topology_disconnected, tree.last_attempt_pops, tree.search_pops, tree.search_attempts});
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
      const double ratio = pressure(a, b);
      net_pressure = std::max(net_pressure, ratio);
      tile_pressure[size_t(a)] = std::max(tile_pressure[size_t(a)], ratio);
      tile_pressure[size_t(b)] = std::max(tile_pressure[size_t(b)], ratio);
    }
    for (const auto& pin : net.pins) {
      if (pin.comp >= 0 && d.cell[size_t(pin.comp)] >= 0) {
        auto& value = out.component_pressure[size_t(pin.comp)];
        value = std::max(value, net_pressure);
      }
    }
  }
  // Hot transit tiles also push resident cells away, even when the offending
  // nets have no endpoints there. Endpoints above still receive feedback when
  // the hotspot itself has no movable cells.
  std::vector<unsigned> distance(g.size(), std::numeric_limits<unsigned>::max());
  std::vector<int> queue;
  for (size_t t = 0; t < g.size(); ++t) {
    if (tile_pressure[t] > 1 || hot[t]) {
      distance[t] = 0;
      queue.push_back(int(t));
    }
  }
  out.hot_tiles = queue.size();
  for (size_t k = 0; k < queue.size(); ++k) {
    const int t = queue[k];
    for (int q : {g.col(t) > 0 ? t - 1 : -1, g.col(t) + 1 < g.cols ? t + 1 : -1, g.row(t) > 0 ? t - g.cols : -1, g.row(t) + 1 < g.rows ? t + g.cols : -1}) {
      if (q >= 0 && distance[size_t(q)] == std::numeric_limits<unsigned>::max()) {
        distance[size_t(q)] = distance[size_t(t)] + 1;
        queue.push_back(q);
      }
    }
  }
  out.tile_width_dbu = g.tile_w;
  out.tile_height_dbu = g.tile_h;
  out.cols = g.cols;
  out.rows = g.rows;
  out.component_hot_distance.assign(fp.components.size(), std::numeric_limits<unsigned>::max());
  for (int c : d.movable) {
    const int tile = cell_tile(c);
    out.component_pressure[size_t(c)] = std::max(out.component_pressure[size_t(c)], tile_pressure[size_t(tile)]);
    out.component_hot_distance[size_t(c)] = distance[size_t(tile)];
  }
  out.signals = nets.size();
  out.timed_signals = size_t(std::ranges::count_if(nets, [&](const auto& net) { return std::isfinite(d.nets[size_t(net.net)].slack); }));
  out.unrouted = routes.unrouted;
  out.overflow_edges = routes.overflow_edges;
  out.overflow_tracks = routes.overflow_tracks;
  out.overflow_edges_h = routes.overflow_edges_h;
  out.overflow_edges_v = routes.overflow_edges_v;
  out.overflow_tracks_h = routes.overflow_tracks_h;
  out.overflow_tracks_v = routes.overflow_tracks_v;
  out.search_pops = routes.search_pops;
  out.search_limited = routes.search_limited;
  out.pattern_attempts = routes.pattern_attempts;
  {
    std::vector<uint32_t> all(g.size(), 0), maze(g.size(), 0);
    for (const auto& tree : routes.trees) {
      if (!tree.routed || tree.edges.empty()) {
        continue;
      }
      ++out.crossing_nets;
      const bool forced = tree.maze && tree.no_pattern;
      out.maze_nets += forced;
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
      out.maze_excess = out.maze_nets > allowed ? out.maze_nets - allowed : 0;
    }
    if (hints) {
      hints->maze_share.assign(g.size(), 0);
      for (size_t t = 0; t < g.size(); ++t) {
        hints->maze_share[t] = all[t] ? float(maze[t]) / float(all[t]) : 0;
      }
    }
  }
  out.pattern_completed = routes.pattern_completed;
  out.pattern_fallbacks = routes.pattern_fallbacks;
  out.pattern_work = routes.pattern_work;
  out.monotone_reroutes = routes.monotone_reroutes;
  out.monotone_cells = routes.monotone_cells;
  out.pattern_work_limited = routes.pattern_work_limited;
  out.topology_disconnected = routes.topology_disconnected;
  out.rescue_attempts = routes.rescue_attempts;
  out.rescue_connected = routes.rescue_connected;
  if (options.keep_layer_capacity && hints) {
    out.capacity_grid = take_capacity(g);
  }
  out.seconds = lr::seconds_since(start);
  return out;
}

Legroute_plan_report legroute_plan(const physical::Technology& tech, physical::Floorplan& fp, const timing::Feedback& timing, const Legroute_options& requested,
                                   const Legroute_power& power, const physical::Tech_profile* profile, size_t net_pops, Legroute_congestion* congestion,
                                   std::ostream* tree_report, gcell::Hints* hints, Legroute_cut_check* cut) {
  return plan_signals(tech, fp, timing, requested, power, profile, net_pops, congestion, tree_report, hints, cut, nullptr).value();
}

std::optional<Legroute_plan_report> legroute_clean_cut_probe(const physical::Technology& tech, physical::Floorplan& fp, const Legroute_options& options,
                                                             const Legroute_power& power, const physical::Tech_profile* profile, size_t net_pops,
                                                             Legroute_cut_check& bound) {
  return plan_signals(tech, fp, {}, options, power, profile, net_pops, nullptr, nullptr, nullptr, nullptr, &bound);
}

std::string legroute_plan_json(const Legroute_plan_report& r) {
  std::ostringstream out;
  out << std::boolalpha << "{\"pg_missing\":" << r.pg_missing << ",\"pg_planned\":" << r.pg_planned << ",\"signals\":" << r.signals
      << ",\"timed_signals\":" << r.timed_signals << ",\"unrouted\":" << r.unrouted << ",\"search_limited\":" << r.search_limited
      << ",\"topology_disconnected\":" << r.topology_disconnected << ",\"overflow_edges\":" << r.overflow_edges << ",\"overflow_tracks\":" << r.overflow_tracks
      << ",\"overflow\":{\"basis\":\"2d_router_demand_per_direction\""
      << ",\"horizontal\":{\"edges\":" << r.overflow_edges_h << ",\"tracks\":" << r.overflow_tracks_h << "},\"vertical\":{\"edges\":" << r.overflow_edges_v
      << ",\"tracks\":" << r.overflow_tracks_v << "}},\"residual\":" << r.residual() << ",\"routing_residual\":" << r.routing_residual()
      << ",\"local_soft\":" << (r.local_soft ? "true" : "false") << ",\"open_margins\":" << (r.open_margins ? "true" : "false")
      << ",\"planned_buffers\":" << r.buffer_demand.planned << ",\"bare_long_nets\":" << r.buffer_demand.bare_long_nets << ",\"grid\":{\"cols\":" << r.cols
      << ",\"rows\":" << r.rows << ",\"tile_width_dbu\":" << r.tile_width_dbu << ",\"tile_height_dbu\":" << r.tile_height_dbu << "},\"layers\":[";
  for (size_t i = 0; i < r.layers.size(); ++i) {
    const auto& layer = r.layers[i];
    out << (i ? "," : "") << "{\"name\":\"" << json_util::escape(layer.name) << "\",\"direction\":\"" << (layer.horizontal ? "horizontal" : "vertical")
        << "\",\"capacity_tracks\":" << layer.capacity_tracks << '}';
  }
  out << "],";
  out << "\"search_pops\":" << r.search_pops << ",\"pattern_attempts\":" << r.pattern_attempts << ",\"density_gcells\":" << r.density_gcells
      << ",\"internal_pin_gcells\":" << r.internal_pin_gcells << ",\"external_pin_gcells\":" << r.external_pin_gcells
      << ",\"hard_pin_limit\":" << r.hard_pin_limit << ",\"hard_pin_gcells\":" << r.hard_pin_gcells << ",\"hard_pin_excess\":" << r.hard_pin_excess
      << ",\"real_capacity\":{\"route_full_gcells\":" << r.route_full_gcells << ",\"density_full_gcells\":" << r.density_full_gcells
      << ",\"pin_full_gcells\":" << r.pin_full_gcells << ",\"hard_pin_full_gcells\":" << r.hard_pin_full_gcells << ",\"route_peak\":" << r.route_peak
      << ",\"density_peak\":" << r.density_peak << ",\"density_gcell_peak\":" << r.density_gcell_peak << ",\"density_gcell_full\":" << r.density_gcell_full
      << ",\"density_near_peak\":" << r.density_near_peak << ",\"density_near_full\":" << r.density_near_full << ",\"pin_peak\":" << r.pin_peak
      << ",\"hard_pin_peak\":" << r.hard_pin_peak << "},\"full_gcells\":[";
  // where: the gcells over a real capacity, as counted above, the worst 16 of each term
  std::map<std::string, int> told;
  for (bool first = true; const auto& over : r.full_gcells) {
    if (++told[over.term] <= 16) {
      out << (std::exchange(first, false) ? "" : ",") << "{\"term\":\"" << over.term << "\",\"col\":" << over.col << ",\"row\":" << over.row
          << ",\"value\":" << over.value << '}';
    }
  }
  out << ']' << ",\"crossing_nets\":" << r.crossing_nets << ",\"maze_nets\":" << r.maze_nets << ",\"maze_gcells\":" << r.maze_gcells
      << ",\"pattern_completed\":" << r.pattern_completed << ",\"pattern_fallbacks\":" << r.pattern_fallbacks
      << ",\"monotone_reroutes\":" << r.monotone_reroutes << ",\"monotone_cells\":" << r.monotone_cells << ",\"pattern_work\":" << r.pattern_work
      << ",\"pattern_work_limited\":" << r.pattern_work_limited << ",\"hot_tiles\":" << r.hot_tiles << ",\"rescue_attempts\":" << r.rescue_attempts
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
    out << failure.net_index << '\t' << name << '\t' << failure.pin_count << '\t' << failure.endpoint_tiles << '\t' << failure.bbox_width_tiles << '\t'
        << failure.bbox_height_tiles << '\t' << failure.bbox_width_tiles + failure.bbox_height_tiles << '\t' << failure.search_limited << '\t'
        << failure.topology_disconnected << '\t' << failure.last_attempt_pops << '\t' << failure.search_pops << '\t' << failure.search_attempts << '\n';
  }
  if (!out) {
    throw std::runtime_error("cannot write legroute planning failure report: " + path);
  }
}
bool legroute_plan_has_clock(const gcell::Buffer_assignments& plans, const timing::Feedback& timing) {
  const auto clock = [&](const std::string& pin) {
    const auto rank = timing.find_rank(pin);
    return rank && rank->clock;
  };
  return std::ranges::any_of(plans, [&](const auto& entry) { return clock(entry.first) || std::ranges::any_of(entry.second.sinks, clock); });
}

static size_t full_gcells(const Legroute_plan_report& r) { return r.hard_pin_full_gcells + r.pin_full_gcells + r.density_full_gcells; }
// What a plan does not solve. A net without a way counts before tracks, and tracks before full gcells.
static std::array<size_t, 3> left_over(const Legroute_plan_report& r) { return {r.unrouted, r.overflow_tracks, full_gcells(r)}; }

namespace {
// The options of the plan after `report`, with every stage fitted to the room around it. The nets that miss the most time without a tree
// choose first.
Legroute_options with_local_capacity(Legroute_options options, const Legroute_plan_report& report) {
  auto bare = report.buffer_demand.bare;
  std::ranges::stable_sort(bare, {}, [](const auto& net) { return net.first; });
  auto first = std::make_shared<std::vector<size_t>>();
  first->reserve(bare.size());
  for (const auto& [slack, net] : bare) {
    first->push_back(net);
  }
  options.buffer_drive.served_first = std::move(first);
  options.buffer_drive.enforce_local_capacity = true;
  return options;
}

// A second plan of the same frame, with everything that the caller of the first one asked for.
struct Another_plan {
  Legroute_plan_report& report;
  Legroute_congestion* congestion;
  Legroute_cut_check* cut;
  gcell::Hints* hints;
  Legroute_plan_report next;
  Legroute_congestion next_congestion;
  Legroute_cut_check next_cut;
  gcell::Hints next_hints;

  void make(const physical::Technology& tech, physical::Floorplan& frame, const timing::Feedback& timing, const Legroute_options& options,
            const Legroute_power& power, const physical::Tech_profile* profile, size_t net_pops) {
    next = legroute_plan(tech, frame, timing, options, power, profile, net_pops, congestion ? &next_congestion : nullptr, nullptr,
                         hints ? &next_hints : nullptr, cut ? &next_cut : nullptr);
  }
  void take() {
    next.seconds += report.seconds;
    report = std::move(next);
    if (congestion) {
      *congestion = std::move(next_congestion);
    }
    if (cut) {
      *cut = std::move(next_cut);
    }
    if (hints) {
      *hints = std::move(next_hints);
    }
  }
};
}  // namespace

bool legroute_fit_buffers(const physical::Technology& tech, physical::Floorplan& frame, const timing::Feedback& timing, const Legroute_options& options,
                          const Legroute_power& power, const physical::Tech_profile* profile, size_t net_pops, Legroute_plan_report& report,
                          Legroute_congestion* congestion, Legroute_cut_check* cut, gcell::Hints* hints) {
  if (!options.buffer_drive.fanout || options.buffer_drive.enforce_local_capacity || report.unrouted || report.overflow_tracks || !full_gcells(report)) {
    return false;
  }
  Another_plan again{.report = report, .congestion = congestion, .cut = cut, .hints = hints};
  again.make(tech, frame, timing, with_local_capacity(options, report), power, profile, net_pops);
  if (again.next.unrouted || again.next.overflow_tracks || full_gcells(again.next) >= full_gcells(report)) {
    return false;
  }
  again.take();
  return true;
}

bool legroute_open_margins(const physical::Technology& tech, physical::Floorplan& frame, const timing::Feedback& timing, Legroute_options& options,
                           const Legroute_power& power, const physical::Tech_profile* profile, size_t net_pops, Legroute_plan_report& report,
                           Legroute_congestion* congestion, Legroute_cut_check* cut, gcell::Hints* hints) {
  // A revision that lacks room is not taken: the plan before it fits with the margins as they are.
  if (!options.margin_repeaters || options.open_margins || options.buffer_drive.revision || !report.closed_margins
      || (!report.overflow_tracks && !full_gcells(report))) {
    return false;
  }
  options.open_margins = report.open_margins = true;
  if (hints) {
    hints->open_margins = true;
  }
  std::fprintf(stderr, "legroute plan: %zu overflow tracks and %zu full gcells: from here on the macro margins are room for every cell\n",
               report.overflow_tracks, full_gcells(report));
  if (!report.margin_shortage) {
    return true;
  }
  auto open = options;
  Another_plan again{.report = report, .congestion = congestion, .cut = cut, .hints = hints};
  again.make(tech, frame, timing, open, power, profile, net_pops);
  auto fitted = with_local_capacity(open, again.next);
  if (legroute_fit_buffers(tech, frame, timing, open, power, profile, net_pops, again.next, congestion ? &again.next_congestion : nullptr,
                           cut ? &again.next_cut : nullptr, hints ? &again.next_hints : nullptr)) {
    open = std::move(fitted);
  }
  const auto before = left_over(report), after = left_over(again.next);
  const bool worse = after > before;  // buffers in other places
  std::fprintf(stderr, "legroute plan: with that room %zu -> %zu nets not connected, %zu -> %zu overflow tracks, %zu -> %zu full gcells%s\n", before[0],
               after[0], before[1], after[1], before[2], after[2], worse ? "; the first plan stays" : "");
  if (worse) {
    report.seconds += again.next.seconds;
    return true;
  }
  again.take();
  options = std::move(open);
  return true;
}

Legroute_plan_report legroute_buffer_verdict(const physical::Technology& tech, physical::Floorplan& frame, const timing::Feedback& timing,
                                             const Legroute_options& options, const Legroute_power& power, const physical::Tech_profile* profile,
                                             size_t net_pops, gcell::Hints* hints) {
  auto selected_options = options;
  if (!selected_options.memo) {
    selected_options.memo = route_memo();
  }
  auto report = legroute_plan(tech, frame, timing, selected_options, power, profile, net_pops, nullptr, nullptr, hints);
  if (!options.keep_edge_capacity || !options.buffer_drive.fanout) {
    return report;
  }
  const auto trial = [&](Legroute_options candidate, bool require_lower_fanout) {
    gcell::Hints adjusted;
    auto next = legroute_plan(tech, frame, timing, candidate, power, profile, net_pops, nullptr, nullptr, hints ? &adjusted : nullptr);
    const bool better = require_lower_fanout ? left_over(next) <= left_over(report) && next.buffer_demand.worst_root < report.buffer_demand.worst_root
                                             : left_over(next) < left_over(report);
    if (!better && require_lower_fanout) {
      std::fprintf(stderr,
                   "legroute buffer verdict: trees over %zu sinks largest first refused: maximum data root fanout %zu -> %zu, %zu -> %zu nets not "
                   "connected, %zu -> %zu overflow tracks, %zu -> %zu gcells over a pin or density capacity\n",
                   candidate.buffer_drive.largest_first_over, report.buffer_demand.worst_root, next.buffer_demand.worst_root, report.unrouted, next.unrouted,
                   report.overflow_tracks, next.overflow_tracks, full_gcells(report), full_gcells(next));
    }
    if (better) {
      if (require_lower_fanout) {
        std::fprintf(stderr, "legroute buffer verdict: reserving growth for a deferred tree lowered maximum data root fanout from %zu to %zu\n",
                     report.buffer_demand.worst_root, next.buffer_demand.worst_root);
      }
      report = std::move(next);
      selected_options = std::move(candidate);
      if (hints) {
        *hints = std::move(adjusted);
      }
    }
    return better;
  };
  if (full_gcells(report)) {
    std::fprintf(stderr, "legroute buffer verdict: %zu pin, %zu hard-pin and %zu density shortages; fitting branch sites and pins to local capacity\n",
                 report.pin_full_gcells, report.hard_pin_full_gcells, report.density_full_gcells);
    trial(with_local_capacity(selected_options, report), false);
  }
  legroute_open_margins(tech, frame, timing, selected_options, power, profile, net_pops, report, nullptr, nullptr, hints);
  // Slack assumes the planned tree, so it can hide the cost of leaving a high-fanout net unbuffered.
  // Retry the same budget with the largest trees first and remeasure the route and worst load.
  // If that order overfills a gcell, give priority only to nets beyond two fanout levels.
  if (options.fund_deferred_tree && options.buffer_drive.alternate_trees && !options.buffer_drive.revision && !report.buffer_demand.starved_nets.empty()
      && left_over(report) == std::array<size_t, 3>{}) {
    const size_t fanout = options.buffer_drive.fanout;
    for (const size_t over : {fanout, fanout * fanout}) {
      if (report.buffer_demand.worst_root <= over) {
        break;
      }
      auto ranked = selected_options;
      ranked.buffer_drive.largest_first_over = over;
      if (trial(std::move(ranked), true)) {
        break;
      }
    }
  }
  return report;
}
}  // namespace livehd::placement
