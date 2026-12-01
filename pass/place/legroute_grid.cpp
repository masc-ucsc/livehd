// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// legroute grid: the netlist view, the tile grid, the free row sites per tile and the per-layer track capacity
// (todo/livehd/2r-route.html, R7).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <cstdlib>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>

#include "inou/lefdef/routing_geometry.hpp"
#include "legroute_internal.hpp"
#include "pass/route/route_tech.hpp"
#include "row_occupancy.hpp"

namespace livehd::placement {
namespace ph = livehd::physical;
namespace lr {
namespace {
bool has_clock_pin(const ph::Macro& m) {
  return std::any_of(m.pins.begin(), m.pins.end(), [](const auto& p) { return p.second.use == "CLOCK"; });
}
bool power_use(const std::string& use) { return use == "POWER" || use == "GROUND"; }
// A flop input that is not data, scan or clock: an asynchronous set/reset (left out of criticality).
bool reset_pin(const ph::Macro& m, const std::string& pin, const ph::Pin& p) {
  if (!has_clock_pin(m) || p.direction != "INPUT" || p.use == "CLOCK") {
    return false;
  }
  return !(pin.starts_with("D") || pin.starts_with("SI") || pin.starts_with("SE") || pin.starts_with("Q"));
}
int64_t row_height(const ph::Technology& tech, const ph::Floorplan& fp) {
  if (fp.rows.empty()) {
    throw std::invalid_argument("legroute requires placement rows");
  }
  const auto site = tech.sites.find(fp.rows.front().site);
  if (site == tech.sites.end()) {
    throw std::invalid_argument("legroute: unknown row site " + fp.rows.front().site);
  }
  return std::llround(site->second.height * fp.dbu);
}
}  // namespace

std::pair<int64_t, int64_t> Grid::tracks(int l, int band) const {
  const auto& L    = layers[l];
  auto        lo   = L.horizontal ? bottom(band) : left(band);
  auto        hi   = lo + (L.horizontal ? tile_h : tile_w);
  // a track keeps one pitch inside the die (edge tiles may reach past it)
  lo               = std::max(lo, int64_t(std::ceil(L.horizontal ? die.yl : die.xl)) + L.pitch);
  hi               = std::min(hi, int64_t(std::floor(L.horizontal ? die.yh : die.xh)) - L.pitch + 1);
  const auto first = int64_t(std::ceil(double(lo - L.offset) / L.pitch));
  const auto last  = int64_t(std::ceil(double(hi - L.offset) / L.pitch)) - 1;
  return {first, last};
}

Design build_design(const ph::Technology& tech, ph::Floorplan& fp, const timing::Feedback& timing, const Legroute_options& opt,
                    const ph::Tech_profile* profile) {
  Design                                    d{tech, fp, opt, profile};
  const auto                                row_h = row_height(tech, fp);
  std::unordered_map<std::string_view, int> comp_of, term_of;
  d.macro.resize(fp.components.size());
  d.cell.assign(fp.components.size(), -1);
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& c = fp.components[i];
    const auto  m = tech.macros.find(c.macro);
    if (m == tech.macros.end()) {
      throw std::invalid_argument("legroute: unknown master " + c.macro);
    }
    d.macro[i] = &m->second;
    comp_of.emplace(c.name, int(i));
    if (frame_role(tech, c) != Frame_role::movable) {
      continue;
    }
    // a two-row cell (a domino master) is a tile tall; taller cells must be anchored (fixed) first
    const auto height = std::llround(m->second.height * fp.dbu);
    if (height > row_h && height != 2 * row_h) {
      throw std::invalid_argument("legroute: multi-row cell " + c.name + " must be anchored (fixed) first");
    }
    d.cell[i] = int(d.movable.size());
    d.movable.push_back(int(i));
    const auto width = std::llround(m->second.width * fp.dbu);
    d.widest         = std::max<int64_t>(d.widest, width);
    if (has_clock_pin(m->second) && height != 2 * row_h) {  // the tile is two flops wide: single-row flops set it
      d.flop_w = std::max<int64_t>(d.flop_w, width);
    }
  }
  for (size_t i = 0; i < fp.terminals.size(); ++i) {
    term_of.emplace(fp.terminals[i].name, int(i));
  }
  const double unit = timing.time_unit_ps > 0 && std::isfinite(timing.time_unit_ps) ? timing.time_unit_ps : 1;
  double       wns  = INFINITY;
  for (size_t n = 0; n < fp.nets.size(); ++n) {
    const auto& fn = fp.nets[n];
    Net         net;
    net.frame = n;
    net.clock = fn.use == "CLOCK";
    net.power = power_use(fn.use);
    for (const auto& c : fn.connections) {
      Pin p;
      if (c.instance == "PIN") {
        const auto t = term_of.find(c.pin);
        if (t == term_of.end()) {
          continue;
        }
        p.term     = t->second;
        p.name     = fp.terminals[t->second].name;
        p.output   = fp.terminals[t->second].direction == "INPUT";  // a design input drives the net
        net.power |= power_use(fp.terminals[t->second].use);
      } else {
        const auto ci = comp_of.find(c.instance);
        if (ci == comp_of.end()) {
          continue;
        }
        p.comp         = ci->second;
        const auto& m  = *d.macro[ci->second];
        const auto  lp = m.pins.find(c.pin);
        if (lp == m.pins.end()) {
          continue;
        }
        p.lef      = &lp->second;
        p.name     = lp->first;
        p.output   = lp->second.direction == "OUTPUT";
        p.clock    = lp->second.use == "CLOCK";
        net.clock |= p.clock;
        net.power |= power_use(lp->second.use);
        net.reset |= reset_pin(m, c.pin, lp->second);
      }
      if (p.output && net.driver < 0) {
        net.driver = int(net.pins.size());
      }
      net.pins.push_back(p);
    }
    if (net.driver < 0 && !net.pins.empty()) {
      net.driver = 0;
    }
    net.routed = !net.clock && !net.power && net.pins.size() >= 2;
    if (net.routed && !net.reset) {
      for (const auto& p : net.pins) {
        // full or ranking-only feedback alike
        const auto r = timing.pin_rank(p.comp >= 0 ? fp.components[p.comp].name : "PIN", std::string(p.name));
        if (!r.clock && std::isfinite(r.slack)) {
          net.slack = std::min(net.slack, r.slack * unit);
        }
      }
      wns = std::min(wns, net.slack);
    }
    d.nets.push_back(std::move(net));
  }
  if (std::isfinite(wns)) {  // window criticality: the router's order
    const double th = wns + opt.crit_window_ps;
    for (auto& net : d.nets) {
      if (net.routed && !net.reset && std::isfinite(net.slack)) {
        net.crit = std::clamp((th - net.slack) / std::max(1e-9, th - wns), 0.0, 1.0);
      }
    }
  }
  return d;
}

Pin_access physical_pin_access(const Design& d, const Grid& g, const Pin& pin) {
  const auto access = [&](double x, double y) { return Pin_access{x, y, g.tile_of(x, y)}; };
  if (pin.term >= 0) {
    const auto& term = d.fp.terminals.at(size_t(pin.term));
    if (term.shapes.empty()) {
      return access(term.x, term.y);
    }
    const auto rect = ph::orient_rect(term.shapes.front().rect, 0, 0, term.orientation).translated(term.x, term.y);
    return access((rect.xl + rect.xh) / 2, (rect.yl + rect.yh) / 2);
  }
  const auto&    component = d.fp.components.at(size_t(pin.comp));
  const auto&    macro     = *d.macro.at(size_t(pin.comp));
  const double   width     = (ph::swaps_axes(component.place.orientation) ? macro.height : macro.width) * d.fp.dbu;
  const double   height    = (ph::swaps_axes(component.place.orientation) ? macro.width : macro.height) * d.fp.dbu;
  const ph::Rect body{double(component.place.x), double(component.place.y), component.place.x + width, component.place.y + height};
  auto           result = access((body.xl + body.xh) / 2, (body.yl + body.yh) / 2);
  if (!pin.lef || pin.lef->shapes.empty()) {
    return result;  // No rectangular pin geometry: preserve the prior fallback; final access is still required.
  }
  const auto first = ph::placed_rect(macro, component.place, d.fp.dbu, pin.lef->shapes.front().rect);
  result           = access((first.xl + first.xh) / 2, (first.yl + first.yh) / 2);
  if (macro.klass.starts_with("CORE")) {
    // A standard cell belongs to one gcell, the one its centre is in, and so do all its pins (user 2026-11-30): the
    // densities count the cell there, and the global route, which route-first is bound to, starts its pins there,
    // even when the cell straddles a gcell border. The position stays the pin's own.
    result.tile = g.tile_of((body.xl + body.xh) / 2, (body.yl + body.yh) / 2);
    return result;
  }
  double     best = INFINITY;
  // The router is 2D: when no track leaves the pin cleanly on its own layer (power pads, a thin layer share), the tile
  // outside the macro edge the pin touches still reaches it through the layers of that tile; the detailed router finds
  // the actual escape. Without this the pin stayed inside the macro, a tile with no capacity, and its net could never
  // connect (Sky130HD liteeth: 322 nets).
  std::optional<Pin_access> outside;
  double                    outside_best = INFINITY;
  for (const auto& shape : pin.lef->shapes) {
    const auto found = std::ranges::find(g.layers, shape.layer, &Layer::name);
    if (found == g.layers.end()) {
      continue;
    }
    const auto   layer     = size_t(found - g.layers.begin());
    const auto&  L         = *found;
    const auto   rect      = ph::placed_rect(macro, component.place, d.fp.dbu, shape.rect);
    const double half      = L.width / 2.0;
    // A whole-width preferred-direction track must touch this pin. Select the
    // nearest such track to its center; no nearest-free-tile snapping is used.
    const double across_lo = (L.horizontal ? rect.yl : rect.xl) + half;
    const double across_hi = (L.horizontal ? rect.yh : rect.xh) - half;
    auto         lo        = int64_t(std::ceil((across_lo - L.offset) / L.pitch));
    auto         hi        = int64_t(std::floor((across_hi - L.offset) / L.pitch));
    const auto   middle = int64_t(std::llround(((across_lo + across_hi) / 2 - L.offset) / L.pitch));
    if (lo > hi) {
      // A pin no wider than one wire (Sky130 SRAM pins: 0.30 um on met3, the wire width) holds a whole-width track only
      // when one is centred on it. The nearest track stands for it; the detailed router jogs onto the pin.
      lo = hi = middle;
    }
    const double track  = g.track_coord(int(layer), std::clamp(middle, lo, hi));
    for (bool high : {false, true}) {
      const double edge   = L.horizontal ? (high ? body.xh : body.xl) : (high ? body.yh : body.yl);
      const double pin_lo = L.horizontal ? rect.xl : rect.yl, pin_hi = L.horizontal ? rect.xh : rect.yh;
      if (pin_lo > edge || pin_hi < edge) {
        continue;  // Interior pins cannot teleport through the macro body.
      }
      const double origin = L.horizontal ? g.x0 : g.y0, step = L.horizontal ? g.tile_w : g.tile_h;
      const int    band = high ? int(std::ceil((edge - origin) / step)) : int(std::floor((edge - origin) / step)) - 1;
      const int    col = L.horizontal ? band : g.col_of(track), row = L.horizontal ? g.row_of(track) : band;
      if (col < 0 || col >= g.cols || row < 0 || row >= g.rows) {
        continue;
      }
      {
        int tile_cap = 0;
        for (size_t k = 0; k < g.layers.size(); ++k) {
          tile_cap += g.cap[k][size_t(g.tile(col, row))];
        }
        const double d0 = std::abs((L.horizontal ? g.cy(row) : g.cx(col)) - track);
        // the fallback stands in for a missing track share, never for an obstruction on the pin's own layer
        const double   reach  = L.horizontal ? g.cx(col) : g.cy(row);
        const ph::Rect escape = L.horizontal ? ph::Rect{std::min(edge, reach), track - half, std::max(edge, reach), track + half}
                                             : ph::Rect{track - half, std::min(edge, reach), track + half, std::max(edge, reach)};
        const bool     clear  = std::ranges::none_of(g.obstacles[layer], [&](const ph::Rect& o) {
          return escape.xl < o.xh && o.xl < escape.xh && escape.yl < o.yh && o.yl < escape.yh;
        });
        if (tile_cap > 0 && clear && d0 < outside_best) {
          outside_best = d0;
          outside      = L.horizontal ? access(g.cx(col), track) : access(track, g.cy(row));
        }
      }
      if (g.cap[layer][size_t(g.tile(col, row))] <= 0) {
        continue;
      }
      const double   along = L.horizontal ? g.cx(col) : g.cy(row);
      const ph::Rect span  = L.horizontal ? ph::Rect{std::min(edge, along), track - half, std::max(edge, along), track + half}
                                          : ph::Rect{track - half, std::min(edge, along), track + half, std::max(edge, along)};
      if (span.xl < g.die.xl || span.yl < g.die.yl || span.xh > g.die.xh || span.yh > g.die.yh) {
        continue;
      }
      const auto overlaps = [&](const ph::Rect& obstacle) {
        return span.xl < obstacle.xh && obstacle.xl < span.xh && span.yl < obstacle.yh && obstacle.yl < span.yh;
      };
      if (std::ranges::any_of(g.obstacles[layer], overlaps)) {
        continue;
      }
      const double distance = std::abs(along - (pin_lo + pin_hi) / 2);
      if (distance < best) {
        best   = distance;
        result = L.horizontal ? access(along, track) : access(track, along);
      }
    }
  }
  if (best == INFINITY && outside) {
    return *outside;
  }
  return result;
}

Grid build_grid(const Design& d, const Legroute_power& power) {
  const auto& tech = d.tech;
  const auto& fp   = d.fp;
  Grid        g;
  g.dbu     = fp.dbu;
  auto rows = row_gaps(tech, fp, "legroute");
  g.site    = rows.front().step;
  g.row_h   = rows.front().height;
  for (const auto& r : rows) {
    if (r.step != g.site || r.height != g.row_h) {
      throw std::invalid_argument("legroute requires one row site");
    }
  }
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& c = fp.components[i];
    switch (frame_role(tech, c)) {
      case Frame_role::obstacle: reserve_gaps(rows, obstacle_rect(tech, c, d.opt.macro_halo_x_dbu, d.opt.macro_halo_y_dbu)); break;
      case Frame_role::fixed_logic: reserve_gaps(rows, padded_rect(tech, c, 0)); break;
      default                     : break;
    }
  }
  int64_t xh = std::numeric_limits<int64_t>::min(), yh = xh;
  g.x0 = g.y0 = std::numeric_limits<int64_t>::max();
  for (const auto& r : rows) {
    g.x0 = std::min(g.x0, r.x);
    g.y0 = std::min(g.y0, r.y);
    xh   = std::max(xh, r.x + r.count * r.step);
    yh   = std::max(yh, r.y + r.height);
  }
  for (const auto& r : rows) {
    if ((r.x - g.x0) % g.site || (r.y - g.y0) % g.row_h) {
      throw std::invalid_argument("legroute requires rows on one site and row grid");
    }
  }
  // Use the same row complement and hard DEF blockages as the placer.
  // Derive on a frame-only copy, never copy a large routed netlist.
  ph::Floorplan row_frame;
  row_frame.rows      = fp.rows;
  row_frame.die       = fp.die;
  row_frame.dbu       = fp.dbu;
  row_frame.blockages = fp.blockages;
  std::set<std::string_view> associated;
  for (const auto& b : fp.blockages) {
    if (!b.component.empty()) {
      associated.insert(b.component);
    }
  }
  for (const auto& c : fp.components) {
    if (associated.contains(c.name.view())
        || ((c.place.status == ph::Status::FIXED || c.place.status == ph::Status::LOCKED) && ph::hard_macro(tech.macros.at(c.macro)))) {
      row_frame.components.push_back(c);
    }
    if (ph::placement_mask(c, tech) == ph::Placement_mask::hard) {
      row_frame.blockages.push_back({false, {}, {obstacle_rect(tech, c, 0, 0)}});
    }
  }
  std::vector<ph::Rect> routing_gaps;
  ph::rectangular_placement_frame(row_frame, tech, &routing_gaps);
  // rows already contain only the original site segments and have reserved fixed occupancy.
  // Keep the true notches blocked on every layer; per-master LEF geometry governs a fixed macro.
  if (!routing_gaps.empty()) {
    row_frame.blockages.push_back({false, {}, std::move(routing_gaps)});
  }
  auto exclusions = ph::placement_exclusions(row_frame, {double(g.x0), double(g.y0), double(xh), double(yh)});
  std::erase_if(exclusions, [](const auto& e) { return e.kind != ph::Placement_mask::hard; });
  for (const auto& e : exclusions) {
    reserve_gaps(rows, e.rect);
  }
  g.rows_per_tile   = std::max(1u, d.opt.tile_rows);
  const auto widest = std::max({int64_t(std::max(1u, d.opt.tile_flops)) * d.flop_w, d.widest, g.site});
  g.tile_w          = (widest + g.site - 1) / g.site * g.site;
  g.tile_h          = g.rows_per_tile * g.row_h;
  g.sites           = int(g.tile_w / g.site);
  g.die             = fp.die;
  g.cols            = int((xh - g.x0 + g.tile_w - 1) / g.tile_w);
  const int prow    = int((yh - g.y0) / g.row_h);
  g.rows            = (prow + int(g.rows_per_tile) - 1) / int(g.rows_per_tile);
  // Free sites per tile after fixed bodies and hard blockages. A movable cell's own sites are not subtracted:
  // its area is the load this capacity is compared with.
  g.placeable_sites.assign(g.size(), 0);
  for (const auto& r : rows) {
    const auto k      = (r.y - g.y0) / g.row_h;
    const auto offset = (r.x - g.x0) / g.site;
    for (auto [lo, hi] : r.free) {
      const int64_t a = lo + offset, b = hi + offset;  // absolute site index from x0
      for (int64_t c = a / g.sites; c * g.sites < b; ++c) {
        const auto tile          = size_t(g.tile(int(c), int(k) / int(g.rows_per_tile)));
        g.placeable_sites[tile] += std::min(b, (c + 1) * g.sites) - std::max(a, c * g.sites);
      }
    }
  }
  // routing layers: the profile's signal layers above the escape layer, else the LEF stack above the second
  // routing layer, at most six. A two-layer stack has no layer to spare for pin escape: both layers route (one
  // horizontal, one vertical; the pins land on them directly), so the grid models what a router has there.
  std::vector<std::string> stack;
  bool                     above = false;
  if (d.profile && d.profile->provides(ph::Tech_policy::route)) {
    g.escape_layer = d.profile->route.access.escape;
    stack          = d.profile->route.signal_layers;
  } else if (tech.routing_layers.size() == 2) {
    g.escape_layer.clear();
    stack = tech.routing_layers;
    above = true;
  } else {
    if (tech.routing_layers.size() < 2) {
      throw std::invalid_argument("legroute requires at least two routing layers (one horizontal, one vertical)");
    }
    g.escape_layer = tech.routing_layers[1];
    stack.assign(tech.routing_layers.begin() + 1, tech.routing_layers.begin() + std::min<size_t>(7, tech.routing_layers.size()));
  }
  if (d.opt.sync_route_stack || d.opt.layered) {
    // the detailed router's stack (route_tech): what it leaves out carries no global capacity either (the layered
    // model always follows it: Sky130 met5 only with route.upper_wide_pads)
    try {
      const auto routed = routing::derive_tech_stack(
          tech,
          fp.dbu,
          [&](const std::string& layer, bool horizontal) {
            return std::ranges::any_of(fp.tracks,
                                       [&](const auto& t) { return t.layer == layer && t.axis == (horizontal ? "Y" : "X"); });
          },
          d.opt.keep_unfit_top);
      std::erase_if(stack, [&](const std::string& name) { return std::ranges::find(routed.unused, name) != routed.unused.end(); });
    } catch (const std::runtime_error&) {
      // a stack the detailed router cannot serve: nothing to follow
    }
  }
  for (const auto& name : stack) {
    if (name == g.escape_layer) {
      above = true;
      if (!d.opt.route_escape) {
        continue;
      }
    }
    if (!above) {
      continue;
    }
    const auto it = tech.layers.find(name);
    if (it == tech.layers.end()) {
      throw std::invalid_argument("legroute: unknown routing layer " + name);
    }
    const auto& L = it->second;
    Layer       l;
    l.name             = name;
    l.horizontal       = L.direction == "HORIZONTAL";
    const double pitch = l.horizontal ? (L.pitch_y > 0 ? L.pitch_y : L.pitch_x) : (L.pitch_x > 0 ? L.pitch_x : L.pitch_y);
    const double off   = L.has_offset ? (l.horizontal ? L.offset_y : L.offset_x) : pitch / 2;
    l.pitch            = std::llround(pitch * fp.dbu);
    l.offset           = std::llround(off * fp.dbu);
    // DEF TRACKS win over the LEF pitch: TRACKS Y are horizontal lines. A layer given as several interleaved patterns
    // of one step (ORFS asap7 M2: seven patterns of a row's step) is that many tracks per step: the grid counts it at
    // the mean pitch from the first start, so it keeps all of them instead of the first pattern's one per step.
    {
      int64_t step = 0, start = 0, patterns = 0;
      for (const auto& t : fp.tracks) {
        if (t.layer != name || !t.supported() || (t.axis == "Y") != l.horizontal) {
          continue;
        }
        if (!patterns) {
          step  = t.step;
          start = t.start;
        } else if (t.step != step) {
          continue;  // a pattern of another step: keep the first one's
        }
        start = std::min(start, t.start);
        ++patterns;
      }
      if (patterns) {
        l.pitch  = std::max<int64_t>(1, step / patterns);
        l.offset = start;
      }
    }
    if (l.pitch <= 0) {
      throw std::invalid_argument("legroute: layer " + name + " has no pitch");
    }
    l.width = std::llround(L.width * fp.dbu);
    g.layers.push_back(std::move(l));
  }
  if (g.layers.size() < 2 || std::none_of(g.layers.begin(), g.layers.end(), [](const auto& l) { return l.horizontal; })
      || std::all_of(g.layers.begin(), g.layers.end(), [](const auto& l) { return l.horizontal; })) {
    throw std::invalid_argument(g.escape_layer.empty() ? std::string("legroute needs a horizontal and a vertical routing layer")
                                                        : "legroute needs horizontal and vertical routing layers above " + g.escape_layer);
  }
  // the first reserved_tracks tracks of every band are kept out of the capacity
  const auto reserved = [&](int64_t ordinal) { return ordinal < int64_t(d.opt.reserved_tracks); };
  g.cap.assign(g.layers.size(), std::vector<int16_t>(g.size(), 0));
  for (size_t l = 0; l < g.layers.size(); ++l) {
    const auto&          layer = g.layers[l];
    std::vector<int16_t> band_capacity(layer.horizontal ? g.rows : g.cols);
    for (int band = 0; band < int(band_capacity.size()); ++band) {
      const auto [a, b] = g.tracks(int(l), band);
      int count         = 0;
      for (auto k = a; k <= b; ++k) {
        count += !reserved(k - a);
      }
      band_capacity[band] = int16_t(count);
    }
    for (size_t t = 0; t < g.size(); ++t) {
      g.cap[l][t] = band_capacity[size_t(layer.horizontal ? g.row(int(t)) : g.col(int(t)))];
    }
  }
  std::map<std::string, size_t> layer_index;
  for (size_t l = 0; l < g.layers.size(); ++l) {
    layer_index[g.layers[l].name] = l;
  }
  // power stripes take the tracks they cover in every tile they cross
  g.obstacles.assign(g.layers.size(), {});
  // PG paths and via landings can overlap. Their physical track is unavailable
  // once, including when the reservation already took that track.
  std::vector<std::unordered_map<int, std::set<int64_t>>> taken(g.layers.size());
  const auto take = [&](size_t l, const ph::Rect& r, bool all_directions = false) {
    const auto& L = g.layers[l];
    g.obstacles[l].push_back(r);
    if (!all_directions && L.horizontal != (r.xh - r.xl >= r.yh - r.yl)) {
      return;  // a via landing or a perpendicular strap: it blocks its span, not whole tracks
    }
    const double lo = (L.horizontal ? r.yl : r.xl) - L.pitch / 2.0, hi = (L.horizontal ? r.yh : r.xh) + L.pitch / 2.0;
    const int    c0 = g.col_of(r.xl), c1 = g.col_of(r.xh - 1), r0 = g.row_of(r.yl), r1 = g.row_of(r.yh - 1);
    for (int rr = r0; rr <= r1; ++rr) {
      for (int cc = c0; cc <= c1; ++cc) {
        const auto [a, b] = g.tracks(int(l), L.horizontal ? rr : cc);
        int covered       = 0;
        for (auto k = a; k <= b; ++k) {
          const auto x = g.track_coord(int(l), k);
          if (x > lo && x < hi && !reserved(k - a) && taken[l][g.tile(cc, rr)].insert(k).second) {
            ++covered;
          }
        }
        auto& cap = g.cap[l][g.tile(cc, rr)];
        cap       = int16_t(std::max(0, cap - covered));
      }
    }
  };
  for (const auto& e : exclusions) {
    if (!d.opt.exclusions_block_routing) {
      break;
    }
    for (size_t layer = 0; layer < g.layers.size(); ++layer) {
      take(layer, e.rect, true);
    }
  }
  for (const auto& net : fp.special_nets) {
    if (net.wires.empty()) {
      continue;
    }
    for (const auto& s : ph::route_geometry(tech, fp, net, true)) {
      if (const auto l = layer_index.find(s.layer); l != layer_index.end()) {
        take(l->second, s.rect);
      }
    }
  }
  for (const auto& s : power.obstacles) {
    if (const auto l = layer_index.find(s.layer); l != layer_index.end()) {
      take(l->second, s.rect);
    }
  }
  // macros block the layers of their obstructions and pins over their footprint
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& c = fp.components[i];
    if (frame_role(tech, c) != Frame_role::obstacle || d.macro[i]->klass.starts_with("CORE")) {
      continue;
    }
    std::set<std::string> used = d.macro[i]->blocked_layers;
    for (const auto& o : d.macro[i]->obstructions) {
      used.insert(o.layer);
    }
    for (const auto& [_, p] : d.macro[i]->pins) {
      for (const auto& s : p.shapes) {
        used.insert(s.layer);
      }
    }
    const bool     rotated = ph::swaps_axes(c.place.orientation);
    const ph::Rect body{double(c.place.x),
                        double(c.place.y),
                        double(c.place.x + std::llround((rotated ? d.macro[i]->height : d.macro[i]->width) * fp.dbu)),
                        double(c.place.y + std::llround((rotated ? d.macro[i]->width : d.macro[i]->height) * fp.dbu))};
    for (const auto& name : used) {
      const auto l = layer_index.find(name);
      if (l == layer_index.end()) {
        continue;
      }
      g.obstacles[l->second].push_back(body);
      // A tile the body covers only in part keeps the share of its tracks the body leaves free: zeroing it cut the
      // legal cells beside a macro edge off the grid (Sky130HD liteeth f159: 126 nets "disconnected", 123 of them
      // routed in detail, their cells 0.4-7 um from an SRAM edge in a 19 um tile).
      for (int rr = g.row_of(body.yl); rr <= g.row_of(body.yh - 1); ++rr) {
        for (int cc = g.col_of(body.xl); cc <= g.col_of(body.xh - 1); ++cc) {
          const double tx0 = double(g.x0) + double(cc) * double(g.tile_w), ty0 = double(g.y0) + double(rr) * double(g.tile_h);
          const double fx  = std::clamp((std::min(body.xh, tx0 + double(g.tile_w)) - std::max(body.xl, tx0)) / double(g.tile_w), 0.0, 1.0);
          const double fy  = std::clamp((std::min(body.yh, ty0 + double(g.tile_h)) - std::max(body.yl, ty0)) / double(g.tile_h), 0.0, 1.0);
          auto&        cap = g.cap[l->second][g.tile(cc, rr)];
          cap              = int16_t(fx * fy >= 0.999 ? 0 : std::floor(double(cap) * (1.0 - fx * fy)));
        }
      }
    }
  }
  return g;
}

std::pair<std::vector<int>, std::vector<int>> transit_capacity(const Grid& g) {
  std::vector<int> h(g.size()), v(g.size());
  for (size_t l = 0; l < g.layers.size(); ++l) {
    for (size_t t = 0; t < g.size(); ++t) {
      (g.layers[l].horizontal ? h : v)[t] += g.cap[l][t];
    }
  }
  return {std::move(h), std::move(v)};
}

Layer_model layered_capacity(const Design& d, const Grid& g, const Clock_charge& clock, unsigned rib,
                             const std::vector<uint32_t>& hard_pins, double hard_limit) {
  const auto&  opt = d.opt;
  const size_t NL = g.layers.size(), N = g.size();
  Layer_model  m;
  m.short_hops = std::max(1u, opt.layered_low_hops);
  m.cap.assign(NL, std::vector<int>(N, 0));
  m.horizontal.assign(NL, 0);
  m.via_pass.assign(NL, 0);
  m.via_up_pad.assign(NL, 0);
  m.via_down_pad.assign(NL, 0);
  const auto across = [&](size_t l) { return double(g.layers[l].horizontal ? g.tile_w : g.tile_h); };  // a track's length
  for (size_t l = 0; l < NL; ++l) {
    m.horizontal[l] = g.layers[l].horizontal;
    for (size_t t = 0; t < N; ++t) {
      m.cap[l][t] = g.cap[l][t];
    }
    m.via_pass[l] = std::max(0.0, opt.layered_via_pitches) * double(g.layers[l].pitch) / across(l);
  }
  // via pads that do not leave the spacing to a wire on the next track take that track over the pad's length
  try {
    const auto stack = routing::derive_tech_stack(
        d.tech,
        d.fp.dbu,
        [&](const std::string& layer, bool horizontal) {
          return std::ranges::any_of(d.fp.tracks,
                                     [&](const auto& t) { return t.layer == layer && t.axis == (horizontal ? "Y" : "X"); });
        },
        true);
    const auto grid_layer = [&](const std::string& name) {
      const auto it = std::ranges::find(g.layers, name, &Layer::name);
      return it == g.layers.end() ? -1 : int(it - g.layers.begin());
    };
    for (size_t k = 0; k < stack.cuts.size(); ++k) {
      const auto& cut = stack.cuts[k];
      for (const bool upper : {true, false}) {
        const int sl = upper ? int(k) : int(k) - 1;  // the stack layer the pad is on
        if (sl < 0 || size_t(sl) >= stack.layers.size()) {
          continue;
        }
        const auto& ly  = stack.layers[size_t(sl)];
        const int   gl  = grid_layer(ly.name);
        const auto& pad = upper ? cut.upper_pad : cut.lower_pad;
        if (gl < 0) {
          continue;
        }
        const double half_across = ly.horiz ? std::max(-pad.yl, pad.yh) : std::max(-pad.xl, pad.xh);
        const double half_along  = ly.horiz ? std::max(-pad.xl, pad.xh) : std::max(-pad.yl, pad.yh);
        const double pitch       = double(g.layers[size_t(gl)].pitch);
        if (pitch - double(ly.w) / 2 - half_across < double(ly.spacing)) {
          // upper pad: the via comes down onto this layer; lower pad: the via goes up from it
          (upper ? m.via_down_pad : m.via_up_pad)[size_t(gl)] = (2 * half_along + double(ly.spacing)) / across(size_t(gl));
        }
      }
    }
  } catch (const std::runtime_error&) {
    // a stack the detailed router cannot serve: no pad rule
  }
  // fractional charges per layer and tile: pin stubs on the two lowest layers, local nets, cell metal
  std::vector<std::vector<double>> charge(NL, std::vector<double>(N, 0));
  std::vector<double>              by_pins(NL, 0), by_local(NL, 0), by_metal(NL, 0);  // totals, for the log
  const bool                       escape = NL > 0 && !g.escape_layer.empty() && g.layers[0].name == g.escape_layer;
  if (NL >= 2) {
    const double per_low  = opt.pin_charge * opt.pin_stub * double(g.layers[1].pitch) / across(0);
    const double per_next = opt.pin_charge * opt.pin_stub * double(g.layers[0].pitch) / across(1);
    for (const auto& net : d.nets) {
      if (net.power) {
        continue;
      }
      int    tile0 = -1;
      bool   local = net.pins.size() >= 2;
      double xl = 1e300, xh = -1e300, yl = 1e300, yh = -1e300;
      for (const auto& pin : net.pins) {
        const auto a = physical_pin_access(d, g, pin);
        if (pin.comp >= 0 && d.macro[size_t(pin.comp)]->klass.starts_with("CORE")) {
          charge[0][size_t(a.tile)] += per_low;
          charge[1][size_t(a.tile)] += per_next;
          by_pins[0]                += per_low;
          by_pins[1]                += per_next;
        }
        local = local && (tile0 < 0 || a.tile == tile0);
        tile0 = a.tile;
        xl    = std::min(xl, a.x);
        xh    = std::max(xh, a.x);
        yl    = std::min(yl, a.y);
        yh    = std::max(yh, a.y);
      }
      if (local && net.routed && tile0 >= 0) {  // a net inside one gcell: its box, half on each of the two lowest layers
        for (size_t l = 0; l < 2; ++l) {
          const double len          = g.layers[l].horizontal ? xh - xl : yh - yl;
          charge[l][size_t(tile0)] += 0.5 * (len + double(g.layers[l].pitch)) / across(l);
          by_local[l]              += 0.5 * (len + double(g.layers[l].pitch)) / across(l);
        }
      }
    }
  }
  // standard-cell metal (as cell_metal_charge in legroute_plan): the escape layer always pays it in full
  const double metal_factor = opt.cell_metal_charge;
  if (metal_factor > 0 || escape) {
    for (size_t c = 0; c < d.fp.components.size(); ++c) {
      const auto& comp = d.fp.components[c];
      const auto* mac  = d.macro[c];
      if (!mac || !mac->klass.starts_with("CORE")) {
        continue;
      }
      const bool   swap = ph::swaps_axes(comp.place.orientation);
      const double w = (swap ? mac->height : mac->width) * d.fp.dbu, h = (swap ? mac->width : mac->height) * d.fp.dbu;
      const int    tile = g.tile_of(double(comp.place.x) + w / 2, double(comp.place.y) + h / 2);
      const auto   add  = [&](const ph::Shape& s) {
        const auto found = std::ranges::find(g.layers, s.layer, &Layer::name);
        if (found == g.layers.end()) {
          return;
        }
        const auto   l      = size_t(found - g.layers.begin());
        const double factor = l == 0 && escape ? std::max(1.0, metal_factor) : metal_factor;
        if (factor <= 0) {
          return;
        }
        const auto&  L     = g.layers[l];
        const auto   r     = ph::placed_rect(*mac, comp.place, d.fp.dbu, s.rect);
        const double pitch = double(L.pitch), off = double(L.offset);
        const double lo = L.horizontal ? r.yl : r.xl, hi = L.horizontal ? r.yh : r.xh;
        const double len = L.horizontal ? r.xh - r.xl : r.yh - r.yl;
        const auto   k0  = int64_t(std::floor((lo - pitch / 2 - off) / pitch)) + 1;
        const auto   k1  = int64_t(std::ceil((hi + pitch / 2 - off) / pitch)) - 1;
        if (k1 >= k0) {
          charge[l][size_t(tile)] += factor * double(k1 - k0 + 1) * (len + pitch) / across(l);
          by_metal[l]             += factor * double(k1 - k0 + 1) * (len + pitch) / across(l);
        }
      };
      for (const auto& o : mac->obstructions) {
        add(o);
      }
      for (const auto& [_, p] : mac->pins) {
        if (p.use == "POWER" || p.use == "GROUND") {
          continue;
        }
        for (const auto& s : p.shapes) {
          add(s);
        }
      }
    }
  }
  // the escape layer only charges cell metal, its own pin stubs and local nets; the clock and the cuts go on the layers
  // of their direction from the highest down, spilling downward (the clock runs on the upper layers: ASAP7 M4 to M7,
  // Sky130 met3 to met5; taking from the lowest layer up charged M3 and M4 with clock tracks that are not there and left
  // ASAP7 sha3 with 1,572 false horizontal overflow tracks)
  const auto take = [&](size_t t, bool horizontal, int tracks) {
    for (size_t l = NL; l-- > (escape ? 1u : 0u) && tracks > 0;) {
      if (bool(m.horizontal[l]) == horizontal) {
        const int x  = std::min(tracks, m.cap[l][t]);
        m.cap[l][t] -= x;
        tracks      -= x;
      }
    }
  };
  for (size_t t = 0; t < N; ++t) {
    for (size_t l = 0; l < NL; ++l) {
      m.cap[l][t] = std::max(0, m.cap[l][t] - int(std::lround(charge[l][t])));
    }
    if (opt.clock_charge && clock.v.size() == N && clock.h.size() == N) {
      take(t, false, std::max(1, clock.v[t]));
      take(t, true, std::max(int(g.row(int(t)) % int(std::max(1u, rib)) == 0), clock.h[t]));
    }
  }
  for (const auto& [gcell, tracks] : opt.gcell_cuts) {
    if (gcell >= 0 && size_t(gcell) < N) {
      take(size_t(gcell), true, tracks);
      take(size_t(gcell), false, tracks);
    }
  }
  if (escape) {
    if (NL - 1 >= 5 && opt.layered_escape_share <= 0) {
      for (auto& c : m.cap[0]) {  // five or more layers above it (ASAP7 M2 under M3..M7): pin escape only
        c = 0;
      }
    } else {
      if (NL - 1 >= 5) {
        // layered_escape_share: a share of ASAP7 M2's residual stays for short runs (the zero left only M4 and M6 for
        // horizontal wire, 54k tracks against 213k vertical, and doubled the placement time of ASAP7 sha3)
        for (auto& c : m.cap[0]) {
          c = int(std::floor(double(c) * std::min(1.0, opt.layered_escape_share)));
        }
      }
      m.short_layer = 0;  // 4 or 5 layer stacks (Sky130 met1): the residual, for short runs, less where hard pins crowd
      if (hard_limit > 0 && hard_pins.size() == N) {
        for (size_t t = 0; t < N; ++t) {
          // full below half the hard-pin limit, nothing at the limit (a gcell at the limit has no met1 to spare)
          const double crowd = double(hard_pins[t]) / hard_limit;
          m.cap[0][t]        = int(std::floor(double(m.cap[0][t]) * std::clamp(2.0 * (1.0 - crowd), 0.0, 1.0)));
        }
      }
    }
  }
  for (size_t l = 0; l < NL; ++l) {
    int64_t raw = 0, left = 0;
    for (size_t t = 0; t < N; ++t) {
      raw  += g.cap[l][t];
      left += m.cap[l][t];
    }
    std::fprintf(stderr,
                 "legroute plan: layered %s: %lld tile-tracks, pin stubs %.0f, local nets %.0f, cell metal %.0f, left %lld\n",
                 g.layers[l].name.c_str(),
                 static_cast<long long>(raw),
                 by_pins[l],
                 by_local[l],
                 by_metal[l],
                 static_cast<long long>(left));
  }
  return m;
}
}  // namespace lr

Legroute_tile legroute_tile(const ph::Technology& tech, const ph::Floorplan& fp) {
  Legroute_tile t;
  if (fp.rows.empty()) {
    return t;
  }
  const auto row_h = lr::row_height(tech, fp);
  int64_t    flop = 0, site = std::llround(tech.sites.at(fp.rows.front().site).width * fp.dbu);
  for (const auto& c : fp.components) {
    const auto m = tech.macros.find(c.macro);
    if (m != tech.macros.end() && m->second.klass.starts_with("CORE") && lr::has_clock_pin(m->second)) {
      flop = std::max<int64_t>(flop, std::llround(m->second.width * fp.dbu));
    }
  }
  if (flop <= 0 || site <= 0) {
    return t;
  }
  t.x0 = t.y0 = std::numeric_limits<int64_t>::max();
  for (const auto& r : fp.rows) {
    t.x0 = std::min(t.x0, r.x);
    t.y0 = std::min(t.y0, r.y);
  }
  t.w = (2 * flop + site - 1) / site * site;
  t.h = 2 * row_h;
  return t;
}

std::pair<int64_t, int64_t> snap_to_tiles(const Legroute_tile& t, int64_t x, int64_t y, int64_t halo_x, int64_t halo_y) {
  if (!t.valid()) {
    return {x, y};
  }
  const auto snap = [](int64_t v, int64_t o, int64_t step) {
    const double k = std::round(double(v - o) / step);
    return o + int64_t(k) * step;
  };
  return {snap(x - halo_x, t.x0, t.w) + halo_x, snap(y - halo_y, t.y0, t.h) + halo_y};
}

Hard_pin_rule legroute_hard_pin_rule(const physical::Technology& tech, const physical::Tech_profile* profile, bool route_escape) {
  // the stack of build_grid: the profile's signal layers above its escape layer, a two-layer LEF stack whole, else the
  // LEF stack from its second routing layer (that layer itself only with route_escape)
  std::vector<std::string> stack;
  std::string              escape;
  bool                     above = false;
  if (profile && profile->provides(ph::Tech_policy::route)) {
    escape = profile->route.access.escape;
    stack  = profile->route.signal_layers;
  } else if (tech.routing_layers.size() == 2) {
    stack = tech.routing_layers;
    above = true;
  } else if (tech.routing_layers.size() > 2) {
    escape = tech.routing_layers[1];
    stack.assign(tech.routing_layers.begin() + 1, tech.routing_layers.end());
  }
  for (const auto& name : stack) {
    if (name == escape) {
      above = true;
      if (!route_escape) {
        continue;
      }
    }
    if (!above) {
      continue;
    }
    const auto it = tech.layers.find(name);
    if (it == tech.layers.end()) {
      return {};
    }
    const auto&   L = it->second;
    Hard_pin_rule rule;
    rule.horizontal    = L.direction == "HORIZONTAL";
    const double pitch = rule.horizontal ? (L.pitch_y > 0 ? L.pitch_y : L.pitch_x) : (L.pitch_x > 0 ? L.pitch_x : L.pitch_y);
    rule.max_extent_um = pitch > 0 ? 1.2 * pitch : 0;
    return rule;
  }
  return {};
}

unsigned hard_input_pins(const physical::Macro& macro, const Hard_pin_rule& rule) {
  if (rule.max_extent_um <= 0 || !macro.klass.starts_with("CORE")) {
    return 0;
  }
  unsigned hard = 0;
  for (const auto& [name, pin] : macro.pins) {
    if (pin.direction != "INPUT" || pin.use == "CLOCK" || pin.use == "POWER" || pin.use == "GROUND" || pin.shapes.empty()) {
      continue;
    }
    double lo = 1e18, hi = -1e18;
    for (const auto& shape : pin.shapes) {
      lo = std::min(lo, rule.horizontal ? shape.rect.yl : shape.rect.xl);
      hi = std::max(hi, rule.horizontal ? shape.rect.yh : shape.rect.xh);
    }
    hard += hi - lo <= rule.max_extent_um + 1e-9;
  }
  return hard;
}
}  // namespace livehd::placement
