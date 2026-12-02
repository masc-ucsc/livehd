// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// legroute plan: one global route of a placement on the tile grid, and what it says about routability
// (todo/livehd/2r-route.html). The grid, the capacity, the clock charge, the router and the report; no gate decides
// here whether the placement is accepted: the caller ranks the rounds it measured (Legroute_plan_report::residual).
#include <algorithm>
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
  if (!std::isfinite(o.layered_escape_share) || o.layered_escape_share < 0 || o.layered_escape_share > 1) {
    fail("layered_escape_share must be between 0 and 1");
  }
  if (!std::isfinite(o.layered_via_pitches) || o.layered_via_pitches < 0 || o.layered_low_hops == 0) {
    fail("layered_via_pitches must be finite and not negative, layered_low_hops positive");
  }
  if (!std::isfinite(o.cell_metal_charge) || o.cell_metal_charge < 0) {
    fail("cell_metal_charge must be finite and not negative");
  }
  if (!std::isfinite(o.hard_pin_pad_near) || o.hard_pin_pad_near < 0 || o.hard_cell_pad > 8 || o.hard_pin_pad_near_sites > 8) {
    fail("hard-pin padding must be 0..8 sites and hard_pin_pad_near finite and not negative");
  }
}

namespace {
// Tier A spill (todo/livehd/3p-pnrflow.html 2.4, Legroute_options::spill). The gcell counts follow the gate's rules
// above (hard pins, cell sites over the placeable sites, internal and external pins per site) without the hard-pin
// padding and the quadrant guard. A cell moves at most once, into one of the 8 neighbours of its gcell, and only to a
// neighbour that stays within every limit with it; the source gcell gives cells until it is within its limits or has
// no candidate left. Its centre lands at the nearest point of the neighbour (inset by half the cell), so the wish moves
// by the least it can.
struct Spill_result {
  size_t over_before = 0, over_after = 0, moved = 0, no_room = 0;
  double wire_um = 0;  // weighted half-perimeter growth of the moved cells' nets
};
Spill_result gcell_spill(lr::Design& d, const lr::Grid& g, const Legroute_options& o, double hard_limit, double internal_limit,
                         double external_limit, std::vector<uint32_t>& hard_pins, std::vector<uint32_t>& hard_eff,
                         std::vector<double>& gcell_use) {
  Spill_result res;
  auto&        fp = d.fp;
  const size_t nc = fp.components.size();
  if (g.layers.empty() || g.size() == 0 || g.site <= 0 || g.row_h <= 0) {
    return res;
  }
  const auto& low      = g.layers[0];
  const bool  use_hard = hard_limit > 0 && hard_pins.size() == g.size();
  const auto  is_core  = [&](int c) { return c >= 0 && size_t(c) < d.macro.size() && d.macro[size_t(c)] && d.macro[size_t(c)]->klass.starts_with("CORE"); };
  std::vector<uint16_t>              chard(nc, 0);
  std::vector<char>                  clocked(nc, 0);
  std::vector<std::vector<uint32_t>> cnets(nc);
  for (size_t n = 0; n < d.nets.size(); ++n) {
    const auto& net = d.nets[n];
    if (net.power) {
      continue;
    }
    for (const auto& pin : net.pins) {
      if (pin.comp < 0) {
        continue;
      }
      const auto c = size_t(pin.comp);
      clocked[c]   = clocked[c] || pin.clock || net.clock;
      if (net.pins.size() >= 2 && (cnets[c].empty() || cnets[c].back() != n)) {
        cnets[c].push_back(uint32_t(n));
      }
      if (use_hard && !pin.output && !pin.clock && pin.lef && !pin.lef->shapes.empty() && is_core(pin.comp)) {
        double lo = 1e18, hi = -1e18;
        for (const auto& shape : pin.lef->shapes) {
          lo = std::min(lo, low.horizontal ? shape.rect.yl : shape.rect.xl);
          hi = std::max(hi, low.horizontal ? shape.rect.yh : shape.rect.xh);
        }
        chard[c] += (hi - lo) * double(fp.dbu) <= 1.2 * double(low.pitch);
      }
    }
  }
  // criticality per component, from its worst pin slack
  std::vector<double> crit(nc, 0);
  {
    double wns = std::numeric_limits<double>::infinity();
    for (size_t c = 0; c < nc && c < o.spill_slack_ps.size(); ++c) {
      if (std::isfinite(o.spill_slack_ps[c])) {
        wns = std::min(wns, o.spill_slack_ps[c]);
      }
    }
    if (std::isfinite(wns)) {
      const double th = wns + o.crit_window_ps;
      for (size_t c = 0; c < nc && c < o.spill_slack_ps.size(); ++c) {
        if (std::isfinite(o.spill_slack_ps[c])) {
          crit[c] = std::clamp((th - o.spill_slack_ps[c]) / std::max(1e-9, th - wns), 0.0, 1.0);
        }
      }
    }
  }
  const auto dims = [&](size_t c) {
    const auto& comp = fp.components[c];
    const auto* m    = d.macro[c];
    const bool  swap = physical::swaps_axes(comp.place.orientation);
    return std::pair{(swap ? m->height : m->width) * double(fp.dbu), (swap ? m->width : m->height) * double(fp.dbu)};
  };
  const auto centre_tile = [&](size_t c) {
    const auto [w, h] = dims(c);
    return g.tile_of(double(fp.components[c].place.x) + w / 2, double(fp.components[c].place.y) + h / 2);
  };
  const auto cell_sites = [&](size_t c) {
    const auto [w, h] = dims(c);
    return w * std::max(1.0, std::round(h / double(g.row_h))) / double(g.site);
  };
  std::vector<double> sites(g.size(), 0), internal(g.size(), 0), external(g.size(), 0);
  for (size_t c = 0; c < nc; ++c) {
    const auto& st = fp.components[c].place.status;
    if (is_core(int(c)) && st != physical::Status::FIXED && st != physical::Status::LOCKED) {
      sites[size_t(centre_tile(c))] += cell_sites(c);
    }
  }
  std::vector<int> tiles;
  const auto       net_pins = [&](size_t n, double sign) {  // the pin counts of one net, added or taken away
    const auto& net = d.nets[n];
    if (net.power || net.pins.size() < 2) {
      return;
    }
    tiles.clear();
    for (const auto& pin : net.pins) {
      tiles.push_back(lr::physical_pin_access(d, g, pin).tile);
    }
    const bool local = std::ranges::all_of(tiles, [&](int t) { return t == tiles.front(); });
    for (size_t i = 0; i < net.pins.size(); ++i) {
      if (is_core(net.pins[i].comp)) {
        (local ? internal : external)[size_t(tiles[i])] += sign;
      }
    }
  };
  for (size_t n = 0; n < d.nets.size(); ++n) {
    net_pins(n, 1);
  }
  const double dens_limit = o.cell_density_limit;
  const auto   ratio      = [&](size_t t, bool with_hard) {
    const double room = double(g.placeable_sites[t]);
    if (room <= 0) {
      return 0.0;
    }
    double r = 0;
    if (with_hard && use_hard) {
      r = std::max(r, double(hard_pins[t]) / hard_limit);
    }
    if (dens_limit > 0) {
      r = std::max(r, sites[t] / room / dens_limit);
    }
    if (internal_limit > 0) {
      r = std::max(r, internal[t] / room / internal_limit);
    }
    if (external_limit > 0) {
      r = std::max(r, external[t] / room / external_limit);
    }
    return r;
  };
  std::vector<std::vector<int>> cells_in(g.size());
  for (size_t c = 0; c < nc; ++c) {
    const auto& st = fp.components[c].place.status;
    if (is_core(int(c)) && d.cell[c] >= 0 && st != physical::Status::FIXED && st != physical::Status::LOCKED && !clocked[c]
        && crit[c] <= o.spill_crit && dims(c).second <= 1.5 * double(g.row_h)) {
      cells_in[size_t(centre_tile(c))].push_back(int(c));
    }
  }
  std::vector<std::pair<double, int>> over;
  for (size_t t = 0; t < g.size(); ++t) {
    if (const double r = ratio(t, true); r > 1) {
      over.emplace_back(-r, int(t));
    }
  }
  std::ranges::sort(over);
  res.over_before = over.size();
  // the weighted half perimeters of a cell's nets (nets of up to 64 pins; larger ones do not care where one sink is)
  const auto wire = [&](size_t c) {
    double sum = 0;
    for (const auto n : cnets[c]) {
      const auto& net = d.nets[n];
      if (net.pins.size() > 64) {
        continue;
      }
      double xl = 1e300, xh = -1e300, yl = 1e300, yh = -1e300, worst = 0;
      for (const auto& pin : net.pins) {
        const auto a = lr::physical_pin_access(d, g, pin);
        xl           = std::min(xl, a.x);
        xh           = std::max(xh, a.x);
        yl           = std::min(yl, a.y);
        yh           = std::max(yh, a.y);
        if (pin.comp >= 0 && size_t(pin.comp) < nc) {
          worst = std::max(worst, crit[size_t(pin.comp)]);
        }
      }
      sum += (1 + 4 * worst) * (xh - xl + yh - yl);
    }
    return sum;
  };
  // move the cell's centre to (x, y), keeping every count right
  const auto move_to = [&](size_t c, double x, double y) {
    const int from = centre_tile(c);
    for (const auto n : cnets[c]) {
      net_pins(n, -1);
    }
    sites[size_t(from)] -= cell_sites(c);
    if (use_hard) {
      hard_pins[size_t(from)] -= chard[c];
      hard_eff[size_t(from)]  -= std::min<uint32_t>(hard_eff[size_t(from)], chard[c]);
    }
    const auto [w, h]        = dims(c);
    fp.components[c].place.x = int64_t(std::llround(x - w / 2));
    fp.components[c].place.y = int64_t(std::llround(y - h / 2));
    const int to             = centre_tile(c);
    sites[size_t(to)]       += cell_sites(c);
    if (use_hard) {
      hard_pins[size_t(to)] += chard[c];
      hard_eff[size_t(to)]  += chard[c];
    }
    for (const auto n : cnets[c]) {
      net_pins(n, 1);
    }
  };
  for (const auto& [neg, t] : over) {
    const size_t tt   = size_t(t);
    const double room = double(g.placeable_sites[tt]);
    if (room <= 0 || ratio(tt, true) <= 1) {
      continue;
    }
    // the cells that carry most of what is over first, then the least critical, then the order of the floorplan
    const bool hard_over = use_hard && double(hard_pins[tt]) > hard_limit;
    const bool dens_over = dens_limit > 0 && sites[tt] / room > dens_limit;
    const bool in_over   = internal_limit > 0 && internal[tt] / room > internal_limit;
    const bool ex_over   = external_limit > 0 && external[tt] / room > external_limit;
    std::vector<std::tuple<double, double, int>> cand;
    for (const int c : cells_in[tt]) {
      double score = 0;
      score += hard_over ? double(chard[size_t(c)]) / hard_limit : 0;
      score += dens_over ? cell_sites(size_t(c)) / room / dens_limit : 0;
      score += (in_over || ex_over) ? double(cnets[size_t(c)].size()) / room / std::max(internal_limit, external_limit) : 0;
      if (score > 0) {
        cand.emplace_back(-score, crit[size_t(c)], c);
      }
    }
    std::ranges::sort(cand);
    for (const auto& [ns, cr, c0] : cand) {
      if (ratio(tt, true) <= 1) {
        break;
      }
      const size_t c = size_t(c0);
      if (centre_tile(c) != t) {
        continue;
      }
      const auto [w, h] = dims(c);
      const double cx = double(fp.components[c].place.x) + w / 2, cy = double(fp.components[c].place.y) + h / 2;
      const double before = wire(c);
      double       best = std::numeric_limits<double>::infinity(), bx = 0, by = 0;
      for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
          const int col = g.col(t) + dx, row = g.row(t) + dy;
          if ((dx == 0 && dy == 0) || col < 0 || row < 0 || col >= g.cols || row >= g.rows) {
            continue;
          }
          const auto nb = size_t(g.tile(col, row));
          if (g.placeable_sites[nb] <= 0) {
            continue;
          }
          const double xl = double(g.left(col)) + w / 2 + double(g.site), xh = double(g.left(col) + g.tile_w) - w / 2 - double(g.site);
          const double yl = double(g.bottom(row)) + h / 2, yh = double(g.bottom(row) + g.tile_h) - h / 2 - 1;
          const double nx = xl <= xh ? std::clamp(cx, xl, xh) : double(g.cx(col));
          const double ny = yl <= yh ? std::clamp(cy, yl, yh) : double(g.cy(row));
          move_to(c, nx, ny);
          const bool fits = centre_tile(c) == int(nb) && ratio(nb, true) <= 1;
          const double cost = fits ? wire(c) - before : std::numeric_limits<double>::infinity();
          move_to(c, cx, cy);
          if (cost < best) {
            best = cost;
            bx   = nx;
            by   = ny;
          }
        }
      }
      if (!std::isfinite(best)) {
        ++res.no_room;
        continue;
      }
      move_to(c, bx, by);
      ++res.moved;
      res.wire_um += best / double(fp.dbu);
    }
  }
  for (size_t t = 0; t < g.size(); ++t) {
    gcell_use[t] = ratio(t, false);
    res.over_after += ratio(t, true) > 1;
  }
  return res;
}
}  // namespace

Legroute_plan_report legroute_plan(const physical::Technology& tech, physical::Floorplan& fp, const timing::Feedback& timing,
                                   const Legroute_options& options, const Legroute_power& power,
                                   const physical::Tech_profile* profile, size_t net_pops, Legroute_congestion* congestion,
                                   std::ostream* tree_report, gcell::Hints* hints) {
  const auto start = lr::Clock::now();
  validate_legroute_options(options);
  auto                 d = lr::build_design(tech, fp, timing, options, profile);
  auto                 g = lr::build_grid(d, power);
  Legroute_plan_report out;
  out.local_soft           = options.local_soft;
  out.local_soft_keep_hard = options.local_soft_keep_hard;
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
  std::vector<uint32_t> hard_eff;   // per tile: the count the gate holds against the limit (the quadrant guard raises it)
  std::vector<uint16_t> comp_hard;  // per component, its connected hard pins (hard-pin padding only)
  // the clump guard (2.1, quadrant_guard): per tile, its four quadrants (x half + 2 * y half)
  const auto quadrant_of = [&](int tile, double x, double y) {
    const int qx = 2 * (x - double(g.left(g.col(tile)))) >= double(g.tile_w) ? 1 : 0;
    const int qy = 2 * (y - double(g.bottom(g.row(tile)))) >= double(g.tile_h) ? 1 : 0;
    return size_t(qx + 2 * qy);
  };
  std::vector<uint32_t> quadrant_hard(options.quadrant_guard ? 4 * g.size() : 0, 0);
  if (options.hard_pin_limit != 0 && !g.layers.empty()) {
    if (options.hard_cell_pad > 0 || options.hard_pin_pad_near > 0) {
      comp_hard.assign(d.fp.components.size(), 0);
    }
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
          if (options.quadrant_guard) {
            ++quadrant_hard[4 * size_t(access.tile) + quadrant_of(access.tile, access.x, access.y)];
          }
          if (!comp_hard.empty()) {
            ++comp_hard[size_t(pin.comp)];
          }
        }
      }
    }
    // The gate holds hard_eff against the limit; hard_pins stays the real count (the pad_near variant and the layered
    // model's met1 crowd discount read it). The quadrant guard: the worst quadrant at a quarter of the limit, so a corner
    // clump counts as four times, but only in a gcell already past half of the limit: one 6-pin cell alone in a gcell
    // (4 x 6 = 24 against 22) is no clump.
    hard_eff = hard_pins;
    if (options.quadrant_guard) {
      for (size_t t = 0; t < g.size(); ++t) {
        const auto* q = &quadrant_hard[4 * t];
        if (double(hard_pins[t]) > 0.5 * out.hard_pin_limit) {
          hard_eff[t] = std::max(hard_pins[t], 4 * std::max({q[0], q[1], q[2], q[3]}));
        }
      }
    }
    size_t total = 0;
    for (const auto n : hard_eff) {
      total += n;
      if (double(n) > out.hard_pin_limit) {
        ++out.hard_pin_gcells;
        out.hard_pin_excess += size_t(std::ceil(double(n) - out.hard_pin_limit));
      }
    }
    std::fprintf(stderr, "legroute plan: %zu hard pins (inputs one %s track tall); %zu gcells over the limit of %.0f, by %zu pins\n", total,
                 low.name.c_str(), out.hard_pin_gcells, out.hard_pin_limit, out.hard_pin_excess);
  }
  // Per-gcell cell density and pin densities (pins per placeable site), with their spread over the occupied gcells.
  std::vector<double> gcell_use(g.size(), 0);  // the worst ratio to a limit, per tile
  {
    // the profile of the process, whichever policies it states (NanGate45 has a power-grid strategy but no routing policy)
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
    std::vector<double> sites(g.size(), 0), internal(g.size(), 0), external(g.size(), 0);
    std::vector<double> quadrant_sites(options.quadrant_guard ? 4 * g.size() : 0, 0);
    size_t              padded_hard = 0, padded_near = 0;
    for (size_t c = 0; c < d.fp.components.size(); ++c) {
      const auto& comp = d.fp.components[c];
      const auto* m    = d.macro[c];
      if (!m || !m->klass.starts_with("CORE") || comp.place.status == physical::Status::FIXED || comp.place.status == physical::Status::LOCKED) {
        continue;
      }
      const bool   swap = physical::swaps_axes(comp.place.orientation);
      const double w = (swap ? m->height : m->width) * d.fp.dbu, h = (swap ? m->width : m->height) * d.fp.dbu;
      // the whole cell in the gcell of its centre, as its pins (physical_pin_access) and the router's binding
      const auto   tile  = size_t(g.tile_of(double(comp.place.x) + w / 2, double(comp.place.y) + h / 2));
      const double rows  = std::max(1.0, std::round(h / double(g.row_h)));
      sites[tile]       += w * rows / double(g.site);
      if (options.quadrant_guard) {
        quadrant_sites[4 * tile + quadrant_of(int(tile), double(comp.place.x) + w / 2, double(comp.place.y) + h / 2)]
            += w * rows / double(g.site);
      }
      // hard-pin padding (0.5): extra sites on a cell with 3+ hard pins, or on one with 1-2 in a gcell near the limit
      if (!comp_hard.empty() && comp_hard[c] > 0) {
        if (comp_hard[c] >= 3) {
          sites[tile] += double(options.hard_cell_pad) * rows;
        } else if (options.hard_pin_pad_near > 0 && out.hard_pin_limit > 0
                   && double(hard_pins[tile]) >= options.hard_pin_pad_near * out.hard_pin_limit) {
          sites[tile] += double(options.hard_pin_pad_near_sites) * rows;
          ++padded_near;
        }
        padded_hard += comp_hard[c] >= 3 && options.hard_cell_pad > 0;
      }
    }
    if (!comp_hard.empty()) {
      std::fprintf(
          stderr,
          "legroute plan: hard-pin padding: %zu cells with 3+ hard pins take %u more sites, %zu with 1-2 near the limit take %u\n",
          padded_hard,
          options.hard_cell_pad,
          padded_near,
          options.hard_pin_pad_near_sites);
    }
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
        }
      }
    }
    std::vector<double> dens, in, ex;
    for (size_t t = 0; t < g.size(); ++t) {
      const double room = double(g.placeable_sites[t]);
      if (room <= 0 || sites[t] <= 0) {
        continue;
      }
      double dv = sites[t] / room;
      const double iv = internal[t] / room, ev = external[t] / room;
      // The worst quadrant against a quarter of the gcell's room, beside the mean, but only in a gcell already past half of
      // the density limit (as for the hard pins): one 21 to 24 site flop in a sparse 6 by 3 gcell (mean 0.20) fills a
      // quadrant of 27 sites and is no clump (ASAP7 sha3: 239 gcells flagged, 12 placement resumes).
      if (options.quadrant_guard && (options.cell_density_limit <= 0 || dv > 0.5 * options.cell_density_limit)) {
        const auto* q = &quadrant_sites[4 * t];
        dv            = std::max(dv, std::max({q[0], q[1], q[2], q[3]}) / (room / 4));
      }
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
    if (options.spill) {  // tier A spill (2.4): the global route below routes the moved cells
      const auto spill      = gcell_spill(d, g, options, out.hard_pin_limit, internal_limit, external_limit, hard_pins, hard_eff, gcell_use);
      out.spill_ran         = true;
      out.spill_over_before = spill.over_before;
      out.spill_over_after  = spill.over_after;
      out.spill_moved       = spill.moved;
      std::fprintf(stderr,
                   "legroute plan: spill: %zu gcells over a limit, %zu after moving %zu cells to a neighbour gcell (%zu found no "
                   "neighbour with room; weighted wire +%.0f um)\n",
                   spill.over_before, spill.over_after, spill.moved, spill.no_room, spill.wire_um);
    }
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
  if (options.cell_metal_charge > 0) {
    // standard-cell obstructions and signal-pin shapes on a routed layer: the tracks a shape covers (a track whose
    // centre lies within half a pitch of it), over its length plus one pitch, as a share of a track across the gcell
    std::vector<std::vector<double>> blocked(g.layers.size(), std::vector<double>(g.size(), 0));
    const auto                       charge = [&](size_t l, int tile, const physical::Rect& r) {
      const auto&  L     = g.layers[l];
      const double pitch = double(L.pitch), off = double(L.offset);
      const double lo = L.horizontal ? r.yl : r.xl, hi = L.horizontal ? r.yh : r.xh;
      const double len = L.horizontal ? r.xh - r.xl : r.yh - r.yl;
      const auto   k0  = int64_t(std::floor((lo - pitch / 2 - off) / pitch)) + 1;
      const auto   k1  = int64_t(std::ceil((hi + pitch / 2 - off) / pitch)) - 1;
      if (k1 >= k0) {
        blocked[l][size_t(tile)] += double(k1 - k0 + 1) * (len + pitch) / double(L.horizontal ? g.tile_w : g.tile_h);
      }
    };
    for (size_t c = 0; c < d.fp.components.size(); ++c) {
      const auto& comp = d.fp.components[c];
      const auto* m    = d.macro[c];
      if (!m || !m->klass.starts_with("CORE")) {
        continue;
      }
      const bool   swap = physical::swaps_axes(comp.place.orientation);
      const double w = (swap ? m->height : m->width) * d.fp.dbu, h = (swap ? m->width : m->height) * d.fp.dbu;
      const int    tile = g.tile_of(double(comp.place.x) + w / 2, double(comp.place.y) + h / 2);  // the cell's gcell
      const auto   add  = [&](const physical::Shape& s) {
        const auto found = std::ranges::find(g.layers, s.layer, &lr::Layer::name);
        if (found != g.layers.end()) {
          charge(size_t(found - g.layers.begin()), tile, physical::placed_rect(*m, comp.place, d.fp.dbu, s.rect));
        }
      };
      for (const auto& o : m->obstructions) {
        add(o);
      }
      for (const auto& [_, p] : m->pins) {
        if (p.use == "POWER" || p.use == "GROUND") {
          continue;  // the rails: the special nets took them
        }
        for (const auto& s : p.shapes) {
          add(s);
        }
      }
    }
    int64_t charged_h = 0, charged_v = 0;
    for (size_t l = 0; l < g.layers.size(); ++l) {
      auto& cap = g.layers[l].horizontal ? cap_h : cap_v;
      for (size_t t = 0; t < g.size(); ++t) {
        const int take = std::min({cap[t], int(g.cap[l][t]), int(std::lround(options.cell_metal_charge * blocked[l][t]))});
        if (take > 0) {
          cap[t]                                           -= take;
          (g.layers[l].horizontal ? charged_h : charged_v) += take;
        }
      }
    }
    std::fprintf(stderr,
                 "legroute plan: cell metal charge %lld H / %lld V tile-tracks (factor %.2f)\n",
                 static_cast<long long>(charged_h),
                 static_cast<long long>(charged_v),
                 options.cell_metal_charge);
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
  // the per-layer model (2.1): its own capacity per layer; the H/V capacities above become its sums, for the pressure,
  // the maps and the hints
  std::optional<lr::Layer_model> layer_model;
  if (options.layered) {
    layer_model = lr::layered_capacity(d, g, clock, rib, hard_pins, out.hard_pin_limit);
    std::ranges::fill(cap_h, 0);
    std::ranges::fill(cap_v, 0);
    std::string summary;
    for (size_t l = 0; l < g.layers.size(); ++l) {
      int64_t sum = 0;
      for (size_t t = 0; t < g.size(); ++t) {
        sum                                         += layer_model->cap[l][t];
        (g.layers[l].horizontal ? cap_h : cap_v)[t] += layer_model->cap[l][t];
      }
      summary += std::format(" {}{} {}{}", g.layers[l].name, g.layers[l].horizontal ? "(H)" : "(V)", sum,
                             int(l) == layer_model->short_layer ? std::format(" (runs of <= {} gcells)", layer_model->short_hops) : "");
      if (layer_model->via_up_pad[l] > 0 || layer_model->via_down_pad[l] > 0) {
        summary += " wide pads";
      }
    }
    std::fprintf(stderr, "legroute plan: layered capacity (tile-tracks):%s\n", summary.c_str());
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
                                       layer_model ? &*layer_model : nullptr);
  if (routes.layered) {
    out.layered               = true;
    out.layer_overflow_tracks = routes.layer_overflow_tracks;
    out.layer_edges           = routes.layer_edges;
    out.layer_vias            = routes.layer_vias;
    std::string per_layer;
    for (size_t l = 0; l < g.layers.size() && l < routes.layer_edges.size(); ++l) {
      per_layer += std::format(" {} {} edges / {} over", g.layers[l].name, routes.layer_edges[l], routes.layer_overflow_tracks[l]);
    }
    std::fprintf(stderr, "legroute plan: layered route:%s; %zu vias\n", per_layer.c_str(), routes.layer_vias);
  }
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
        const double hard = !hard_eff.empty() && out.hard_pin_limit > 0 ? double(hard_eff[t]) / out.hard_pin_limit : 0.0;
        congestion->hard_pin_use[size_t(g.col(int(t))) * size_t(g.rows) + size_t(g.row(int(t)))] = std::max(hard, gcell_use[t]);
      }
    }
  }
  const auto pressure = [&](int a, int b) {
    const bool h = g.row(a) == g.row(b);
    if (routes.layered) {  // the layers' sums and the demand with every layer's excess
      const int limit = std::max(1, (h ? routes.layered_limit_h : routes.layered_limit_v)[size_t(a)]);
      return std::max(1.0, double((h ? routes.layered_demand_h : routes.layered_demand_v)[size_t(a)]) / limit);
    }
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
    if (routes.layered) {  // the layer of every tree edge (2.1), by name: the detailed router maps them to its own
      for (const auto& layer : g.layers) {
        hints->layers.push_back(layer.name);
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
      if (routes.layered && tree.layer.size() == tree.edges.size()) {
        hint.edge_layers = tree.layer;  // per edge; -1: no layer (a run no layer of its direction could take)
      }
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
    if (options.panel_assign) {  // panel track assignment (stage 2): a track per straight run, into the hints
      std::vector<std::vector<int>> pcap(g.layers.size());
      if (options.panel_raw) {
        for (size_t l = 0; l < g.layers.size(); ++l) {
          pcap[l].assign(g.cap[l].begin(), g.cap[l].end());
        }
      } else {
        pcap = layer_model ? layer_model->cap : lr::layered_capacity(d, g, clock, rib, hard_pins, out.hard_pin_limit).cap;
      }
      // measurement: the trees of given hints (another run's global route on this grid) instead of this route's
      std::vector<std::vector<std::pair<int, int>>>        given;
      std::vector<const std::vector<std::pair<int, int>>*> trees(nets.size(), nullptr);
      const bool same_grid = options.panel_trees && options.panel_trees->cols == g.cols && options.panel_trees->rows == g.rows
                             && options.panel_trees->x0 == g.x0 && options.panel_trees->y0 == g.y0;
      if (options.panel_trees && !same_grid) {
        std::fprintf(stderr, "legroute panel: the given trees are on another grid; this route's trees are assigned\n");
      }
      if (same_grid) {
        given.resize(nets.size());
      }
      for (size_t n = 0; n < nets.size(); ++n) {
        if (!same_grid) {
          trees[n] = routes.trees[n].routed ? &routes.trees[n].edges : nullptr;
          continue;
        }
        const auto it = options.panel_trees->nets.find(fp.nets[d.nets[size_t(nets[n].net)].frame].name.str());
        if (it == options.panel_trees->nets.end() || it->second.kind == gcell::Hints::unresolved) {
          continue;
        }
        for (size_t e = 0; e + 1 < it->second.edges.size(); e += 2) {
          given[n].emplace_back(std::min(it->second.edges[e], it->second.edges[e + 1]),
                                std::max(it->second.edges[e], it->second.edges[e + 1]));
        }
        trees[n] = &given[n];
      }
      std::vector<std::vector<gcell::Hints::Net::Panel_run>> runs;
      lr::panel_assign(d, g, pcap, trees, out.panel, &runs);
      for (const auto& layer : g.layers) {
        hints->panel_layers.push_back(layer.name);
      }
      for (size_t n = 0; n < nets.size(); ++n) {
        if (!runs[n].empty()) {
          hints->nets[fp.nets[d.nets[size_t(nets[n].net)].frame].name.str()].panel = std::move(runs[n]);
        }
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
  out.pattern_work_limited  = routes.pattern_work_limited;
  out.topology_disconnected = routes.topology_disconnected;
  out.seconds               = lr::seconds_since(start);
  return out;
}

std::string legroute_plan_json(const Legroute_plan_report& r) {
  std::ostringstream out;
  out << std::boolalpha << "{\"pg_missing\":" << r.pg_missing << ",\"pg_planned\":" << r.pg_planned << ",\"signals\":" << r.signals
      << ",\"timed_signals\":" << r.timed_signals << ",\"unrouted\":" << r.unrouted << ",\"search_limited\":" << r.search_limited
      << ",\"topology_disconnected\":" << r.topology_disconnected << ",\"overflow_edges\":" << r.overflow_edges
      << ",\"overflow_tracks\":" << r.overflow_tracks << ",\"overflow\":{\"basis\":\""
      << (r.layered ? "layered_route_per_layer" : "2d_router_demand_per_direction") << '"'
      << ",\"horizontal\":{\"edges\":" << r.overflow_edges_h << ",\"tracks\":" << r.overflow_tracks_h
      << "},\"vertical\":{\"edges\":" << r.overflow_edges_v << ",\"tracks\":" << r.overflow_tracks_v
      << "}},\"residual\":" << r.residual() << ",\"routing_residual\":" << r.routing_residual()
      << ",\"local_soft\":" << (r.local_soft ? "true" : "false") << ",\"grid\":{\"cols\":" << r.cols << ",\"rows\":" << r.rows
      << ",\"tile_width_dbu\":" << r.tile_width_dbu << ",\"tile_height_dbu\":" << r.tile_height_dbu << "},\"layers\":[";
  for (size_t i = 0; i < r.layers.size(); ++i) {
    const auto& layer = r.layers[i];
    out << (i ? "," : "") << "{\"name\":\"" << json_util::escape(layer.name) << "\",\"direction\":\""
        << (layer.horizontal ? "horizontal" : "vertical") << "\",\"capacity_tracks\":" << layer.capacity_tracks;
    if (r.layered && i < r.layer_edges.size() && i < r.layer_overflow_tracks.size()) {
      out << ",\"edges\":" << r.layer_edges[i] << ",\"overflow_tracks\":" << r.layer_overflow_tracks[i];
    }
    out << '}';
  }
  out << "],";
  if (r.layered) {
    out << "\"layer_vias\":" << r.layer_vias << ',';
  }
  out << "\"search_pops\":" << r.search_pops << ",\"pattern_attempts\":" << r.pattern_attempts
      << ",\"density_gcells\":" << r.density_gcells << ",\"internal_pin_gcells\":" << r.internal_pin_gcells
      << ",\"external_pin_gcells\":" << r.external_pin_gcells << ",\"hard_pin_limit\":" << r.hard_pin_limit << ",\"hard_pin_gcells\":" << r.hard_pin_gcells << ",\"hard_pin_excess\":" << r.hard_pin_excess
      << ",\"crossing_nets\":" << r.crossing_nets << ",\"maze_nets\":" << r.maze_nets << ",\"maze_gcells\":" << r.maze_gcells
      << ",\"pattern_completed\":" << r.pattern_completed << ",\"pattern_fallbacks\":" << r.pattern_fallbacks
      << ",\"pattern_work\":" << r.pattern_work << ",\"pattern_work_limited\":" << r.pattern_work_limited
      << ",\"hot_tiles\":" << r.hot_tiles << ",\"seconds\":" << r.seconds << '}';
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
