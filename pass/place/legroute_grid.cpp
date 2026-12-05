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
// Is the escape of a macro pin (a wire on its own layer from the macro edge to a gcell centre) free of obstacles? The
// track centred on the pin, or one of the two tracks on each side of it: the detailed router jogs a pin's escape around a
// short obstacle (a power via landing, 1.6 um on Sky130 met2 under every met4 stripe, sat on every fifth pin of an SRAM
// edge and left those pins inside the macro, a gcell without capacity: Sky130HD liteeth, 11 nets disconnected).
bool escape_clear(const Grid& g, size_t layer, const ph::Rect& escape) {
  const auto& L = g.layers[layer];
  const auto& obstacles = g.obstacles[layer];
  const auto& prefix = g.obstacle_prefix_hi[layer];
  for (const int k : {0, 1, -1, 2, -2}) {
    const auto wire = escape.translated(L.horizontal ? 0 : k * L.pitch, L.horizontal ? k * L.pitch : 0);
    auto first = obstacles.begin(), last = obstacles.end();
    if (!prefix.empty()) {
      const auto low = L.horizontal ? &ph::Rect::yl : &ph::Rect::xl;
      const auto high = L.horizontal ? wire.yh : wire.xh;
      first += std::upper_bound(prefix.begin(), prefix.end(), wire.*low) - prefix.begin();
      last = std::ranges::lower_bound(first, last, high, {}, low);
    }
    if (std::none_of(first, last, [&](const ph::Rect& o) { return wire.overlaps(o); })) {
      return true;
    }
  }
  return false;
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
    // Unless that gcell lies inside a hard blockage (no free placement site and no track on the lowest routed layer: a
    // hard macro's body; global placement put the cell across the macro's edge, as Sky130HD liteeth's tie cells under
    // an SRAM's bottom pins) or has no routing capacity at all. The legalizer seats such a cell outside, and its pins
    // left there leave the net topology-disconnected although the detailed router routes it: the pins start in the
    // nearest gcell with free sites and capacity, by distance from the cell's centre. A gcell of a halo (no site, its
    // tracks free) keeps the cell: its routing is not blocked.
    const auto any_capacity = [&](int t) { return std::ranges::any_of(g.cap, [&](const auto& c) { return c[size_t(t)] > 0; }); };
    const auto sites        = [&](int t) { return size_t(t) >= g.placeable_sites.size() || g.placeable_sites[size_t(t)] > 0; };
    const auto blocked = [&](int t) { return !any_capacity(t) || (!sites(t) && !g.cap.empty() && g.cap.front()[size_t(t)] <= 0); };
    const auto has_capacity = [&](int t) { return sites(t) && any_capacity(t); };
    if (blocked(result.tile)) {
      const double cx = (body.xl + body.xh) / 2, cy = (body.yl + body.yh) / 2;
      const int    c0 = g.col(result.tile), r0 = g.row(result.tile);
      double       best_distance = INFINITY;
      for (int ring = 1; ring < std::max(g.cols, g.rows) && best_distance == INFINITY; ++ring) {
        // the whole next ring too: a tile of ring k + 1 can be nearer the centre than a corner of ring k
        for (int pass = 0; pass < 2; ++pass) {
          const int k = ring + pass;
          for (int r = std::max(0, r0 - k); r <= std::min(g.rows - 1, r0 + k); ++r) {
            for (int c = std::max(0, c0 - k); c <= std::min(g.cols - 1, c0 + k); ++c) {
              if (std::max(std::abs(c - c0), std::abs(r - r0)) != k || !has_capacity(g.tile(c, r))) {
                continue;
              }
              const double dx = std::clamp(cx, double(g.left(c)), double(g.left(c) + g.tile_w)) - cx;
              const double dy = std::clamp(cy, double(g.bottom(r)), double(g.bottom(r) + g.tile_h)) - cy;
              if (const double distance = std::abs(dx) + std::abs(dy); distance < best_distance) {
                best_distance = distance;
                result.tile   = g.tile(c, r);
              }
            }
          }
        }
      }
    }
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
      const double along = L.horizontal ? g.cx(col) : g.cy(row);
      const ph::Rect span = L.horizontal ? ph::Rect{std::min(edge, along), track - half, std::max(edge, along), track + half}
                                         : ph::Rect{track - half, std::min(edge, along), track + half, std::max(edge, along)};
      if (!escape_clear(g, layer, span)) {
        continue;
      }
      const int tile = g.tile(col, row);
      const double d0 = std::abs((L.horizontal ? g.cy(row) : g.cx(col)) - track);
      if (d0 < outside_best && std::ranges::any_of(g.cap, [&](const auto& cap) { return cap[size_t(tile)] > 0; })) {
        outside_best = d0;
        outside = L.horizontal ? access(g.cx(col), track) : access(track, g.cy(row));
      }
      if (g.cap[layer][size_t(tile)] <= 0 || !g.die.contains(span)) {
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
  std::vector<ph::Rect> fixed_logic;
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& c = fp.components[i];
    switch (frame_role(tech, c)) {
      case Frame_role::obstacle:
        for (const auto& piece : obstacle_rects(tech, c, d.opt.macro_halo_x_dbu, d.opt.macro_halo_y_dbu)) {
          reserve_gaps(rows, piece);
        }
        break;
      case Frame_role::fixed_logic: fixed_logic.push_back(padded_rect(tech, c, 0)); break;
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
      row_frame.blockages.push_back({false, {}, obstacle_rects(tech, c, 0, 0)});
    }
  }
  std::vector<ph::Rect> routing_gaps;
  ph::rectangular_placement_frame(row_frame, tech, &routing_gaps);
  // Rows contain only the original site segments with the physical obstacles removed.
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
  const auto count_sites = [&] {
    std::vector<int64_t> sites(g.size(), 0);
    for (const auto& r : rows) {
      const auto k      = (r.y - g.y0) / g.row_h;
      const auto offset = (r.x - g.x0) / g.site;
      for (auto [lo, hi] : r.free) {
        const int64_t a = lo + offset, b = hi + offset;  // absolute site index from x0
        for (int64_t c = a / g.sites; c * g.sites < b; ++c) {
          sites[size_t(g.tile(int(c), int(k) / int(g.rows_per_tile)))] += std::min(b, (c + 1) * g.sites) - std::max(a, c * g.sites);
        }
      }
    }
    return sites;
  };
  if (!fixed_logic.empty()) {
    g.logic_sites = count_sites();
    for (const auto& rect : fixed_logic) {
      reserve_gaps(rows, rect);
    }
  }
  g.placeable_sites = count_sites();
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
  std::vector<std::unordered_map<int, std::map<int64_t, double>>> partial(g.layers.size());  // pg_partial_tracks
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
        // place.legroute.pg_partial_tracks: a shape shorter than the gcell along its tracks (a power via landing, 1.6 um
        // of a 14.7 um Sky130 gcell) takes each track it covers in proportion to that length, not the whole track
        double along      = 1;
        if (d.opt.pg_partial_tracks && !all_directions) {
          const double t0
              = L.horizontal ? double(g.x0) + double(cc) * double(g.tile_w) : double(g.y0) + double(rr) * double(g.tile_h);
          const double t1 = t0 + double(L.horizontal ? g.tile_w : g.tile_h);
          along           = std::clamp(
              ((L.horizontal ? std::min(r.xh, t1) - std::max(r.xl, t0) : std::min(r.yh, t1) - std::max(r.yl, t0))) / (t1 - t0),
              0.0,
              1.0);
        }
        int covered = 0;
        for (auto k = a; k <= b; ++k) {
          const auto x = g.track_coord(int(l), k);
          if (!(x > lo && x < hi) || reserved(k - a)) {
            continue;
          }
          if (along < 0.999) {
            auto& f = partial[l][g.tile(cc, rr)][k];
            f       = std::min(1.0, f + along);
          } else if (taken[l][g.tile(cc, rr)].insert(k).second) {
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
    ph::visit_route_geometry(tech, fp, net, [&](const ph::Shape& shape) {
      if (const auto l = layer_index.find(shape.layer); l != layer_index.end()) {
        take(l->second, shape.rect);
      }
    }, true);
  }
  for (const auto& s : power.obstacles) {
    if (const auto l = layer_index.find(s.layer); l != layer_index.end()) {
      take(l->second, s.rect);
    }
  }
  // the partly covered tracks (pg_partial_tracks) lose the sum of their covered shares, rounded; a track a full shape
  // already took counts once
  for (size_t l = 0; l < partial.size(); ++l) {
    for (const auto& [tile, tracks] : partial[l]) {
      double lost = 0;
      for (const auto& [k, share] : tracks) {
        const auto full  = taken[l].find(tile);
        lost            += full != taken[l].end() && full->second.contains(k) ? 0.0 : share;
      }
      auto& cap = g.cap[l][size_t(tile)];
      cap       = int16_t(std::max(0, int(cap) - int(std::lround(lost))));
    }
  }
  std::vector<bool> macro_layer(g.layers.size());
  // macros block the layers of their obstructions and pins over their footprint
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& c = fp.components[i];
    if (frame_role(tech, c) != Frame_role::obstacle || d.macro[i]->klass.starts_with("CORE")) {
      continue;
    }
    std::set<std::string> used = d.macro[i]->blocked_layers;
    std::map<std::string, ph::Rect> keepouts;
    for (const auto& o : d.macro[i]->obstructions) {
      used.insert(o.layer);
      if (o.obstruction_rule.kind == ph::Obstruction_rule::spacing) {
        const auto rect
            = ph::placed_rect(*d.macro[i], c.place, fp.dbu, o.rect).expanded(ph::rule_dbu(o.obstruction_rule.microns, fp.dbu));
        const auto [it, inserted] = keepouts.try_emplace(o.layer, rect);
        if (!inserted) {
          it->second = it->second.hull(rect);
        }
      }
    }
    for (const auto& [_, p] : d.macro[i]->pins) {
      for (const auto& s : p.shapes) {
        used.insert(s.layer);
      }
    }
    const bool     rotated = ph::swaps_axes(c.place.orientation);
    const ph::Rect footprint{double(c.place.x),
                             double(c.place.y),
                             double(c.place.x + std::llround((rotated ? d.macro[i]->height : d.macro[i]->width) * fp.dbu)),
                             double(c.place.y + std::llround((rotated ? d.macro[i]->width : d.macro[i]->height) * fp.dbu))};
    for (const auto& name : used) {
      const auto l = layer_index.find(name);
      if (l == layer_index.end()) {
        continue;
      }
      const auto it          = keepouts.find(name);
      const auto body        = it == keepouts.end() ? footprint : footprint.hull(it->second);
      macro_layer[l->second] = true;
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
  g.obstacle_prefix_hi.resize(g.layers.size());
  for (size_t layer = 0; layer < g.layers.size(); ++layer) {
    if (!macro_layer[layer]) {
      continue;
    }
    auto& obstacles = g.obstacles[layer];
    const bool horizontal = g.layers[layer].horizontal;
    std::ranges::sort(obstacles, {}, horizontal ? &ph::Rect::yl : &ph::Rect::xl);
    auto& prefix = g.obstacle_prefix_hi[layer];
    prefix.reserve(obstacles.size());
    double high = -INFINITY;
    for (const auto& r : obstacles) {
      high = std::max(high, horizontal ? r.yh : r.xh);
      prefix.push_back(high);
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
}  // namespace livehd::placement
