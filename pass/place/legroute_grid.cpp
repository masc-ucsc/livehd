// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// legroute grid: the netlist view, the tile grid, the free row sites per tile and the per-layer track capacity.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "inou/lefdef/routing_geometry.hpp"
#include "legroute_internal.hpp"
#include "pass/route/route_tech.hpp"
#include "row_occupancy.hpp"

namespace livehd::placement {
namespace ph = livehd::physical;
namespace lr {
namespace {
// DEF gives the origin and orientation but omits the placed dimensions. Resolve
// fixed footprints locally so planning never changes the caller's floorplan.
ph::Component fixed_footprint(ph::Component c, const ph::Macro& master, int64_t dbu) {
  const bool swap = ph::swaps_axes(c.place.orientation);
  if (!c.place.width) {
    c.place.width = std::llround((swap ? master.height : master.width) * dbu);
  }
  if (!c.place.height) {
    c.place.height = std::llround((swap ? master.width : master.height) * dbu);
  }
  return c;
}

bool has_clock_pin(const ph::Macro& m) {
  return std::any_of(m.pins.begin(), m.pins.end(), [](const auto& p) { return p.second.use == "CLOCK"; });
}
bool power_use(const std::string& use) { return use == "POWER" || use == "GROUND"; }
// A flop input that is not data, scan or clock: an asynchronous set/reset, whose recovery is left out of the criticality. A clock gate
// and a memory have a clock pin too, and their other inputs are data: taken for resets, every net that reached one stayed out of the
// timing.
bool reset_pin(const ph::Macro& m, const std::string& pin, const ph::Pin& p) {
  if (m.clock_gate || !m.klass.starts_with("CORE") || !has_clock_pin(m) || p.direction != "INPUT" || p.use == "CLOCK") {
    return false;
  }
  return !(pin.starts_with("D") || pin.starts_with("SI") || pin.starts_with("SE") || pin.starts_with("Q"));
}
// Is the escape of a macro pin (a wire on its own layer from the macro edge to a gcell centre) free of obstacles? The
// track centred on the pin, or one of the two tracks on each side of it: the detailed router jogs a pin's escape around a
// short obstacle such as a power via landing.
bool escape_clear(const Grid& g, size_t layer, const ph::Rect& escape) {
  const auto& L = g.layers[layer];
  const auto& obstacles = g.obstacles[layer];
  const auto& group_hi = g.obstacle_group_hi[layer];
  for (const int k : {0, 1, -1, 2, -2}) {
    const auto wire = escape.translated(L.horizontal ? 0 : k * L.pitch, L.horizontal ? k * L.pitch : 0);
    const auto low = L.horizontal ? &ph::Rect::yl : &ph::Rect::xl;
    const auto last = std::ranges::lower_bound(obstacles, L.horizontal ? wire.yh : wire.xh, {}, low);
    bool clear = true;
    size_t group = 0;
    for (auto first = obstacles.begin(); clear && first != last; ++group) {
      const auto end = first + std::min<std::ptrdiff_t>(last - first, Grid::obstacle_group);
      if (group_hi[group] > wire.*low) {
        clear = std::none_of(first, end, [&](const ph::Rect& o) { return wire.overlaps(o); });
      }
      first = end;
    }
    if (clear) {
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
  const auto height = std::llround(site->second.height * fp.dbu);
  if (height <= 0) {
    throw std::invalid_argument("legroute: nonpositive row height for site " + fp.rows.front().site);
  }
  return height;
}
}  // namespace

std::pair<int64_t, int64_t> Grid::tracks(int l, int band) const {
  const auto& L = layers[l];
  auto lo = L.horizontal ? bottom(band) : left(band);
  auto hi = lo + (L.horizontal ? tile_h : tile_w);
  // a track keeps one pitch inside the die (edge tiles may reach past it)
  lo = std::max(lo, int64_t(std::ceil(L.horizontal ? die.yl : die.xl)) + L.pitch);
  hi = std::min(hi, int64_t(std::floor(L.horizontal ? die.yh : die.xh)) - L.pitch + 1);
  const auto first = int64_t(std::ceil(double(lo - L.offset) / L.pitch));
  const auto last = int64_t(std::ceil(double(hi - L.offset) / L.pitch)) - 1;
  return {first, last};
}

Design build_design(const ph::Technology& tech, ph::Floorplan& fp, const timing::Feedback& timing, const Legroute_options& opt) {
  Design d{tech, fp, opt};
  const auto row_h = row_height(tech, fp);
  std::unordered_map<std::string_view, int> comp_of, term_of;
  int64_t anchored_width = 0, anchored_flop = 0;
  d.macro.resize(fp.components.size());
  d.cell.assign(fp.components.size(), -1);
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& c = fp.components[i];
    const auto m = tech.macros.find(c.macro);
    if (m == tech.macros.end()) {
      throw std::invalid_argument("legroute: unknown master " + c.macro);
    }
    d.macro[i] = &m->second;
    comp_of.emplace(c.name, int(i));
    const auto role = frame_role(tech, c);
    if (role != Frame_role::movable) {
      if (role == Frame_role::fixed_logic) {
        const auto body = fixed_footprint(c, m->second, fp.dbu).place;
        if (body.height <= row_h) {
          continue;
        }
        anchored_width = std::max<int64_t>(anchored_width, body.width);
        if (has_clock_pin(m->second)) {
          anchored_flop = std::max<int64_t>(anchored_flop, body.width);
        }
      }
      continue;
    }
    // Provisional cells, including newly staged buffers, can span any whole number of rows.
    // The planner splits density across tiles and proposes single-tile moves only where the footprint fits.
    const auto height = std::llround(m->second.height * fp.dbu);
    if (height <= 0 || height % row_h != 0) {
      throw std::invalid_argument("legroute: cell " + c.name + " (" + c.macro + ") height " + std::to_string(height)
                                  + " DBU must be a positive multiple of row height " + std::to_string(row_h) + " DBU");
    }
    d.cell[i] = int(d.movable.size());
    d.movable.push_back(int(i));
    const auto width = std::llround(m->second.width * fp.dbu);
    d.widest = std::max<int64_t>(d.widest, width);
    if (height == row_h && has_clock_pin(m->second)) {
      d.flop_w = std::max<int64_t>(d.flop_w, width);
    }
  }
  // A track-height SITE can leave every logic cell anchored before GR.
  // Keep the single-row flop reference when available, otherwise use the
  // anchored logic so a grid column does not collapse to one placement site.
  if (!d.flop_w) {
    d.flop_w = anchored_flop;
    d.widest = std::max<int64_t>(d.widest, anchored_width);
  }
  for (size_t i = 0; i < fp.terminals.size(); ++i) {
    term_of.emplace(fp.terminals[i].name, int(i));
  }
  const double unit = timing.time_unit_ps > 0 && std::isfinite(timing.time_unit_ps) ? timing.time_unit_ps : 1;
  double wns = INFINITY;
  for (size_t n = 0; n < fp.nets.size(); ++n) {
    const auto& fn = fp.nets[n];
    Net net;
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
        p.term = t->second;
        p.name = fp.terminals[t->second].name;
        p.output = fp.terminals[t->second].direction == "INPUT";  // a design input drives the net
        net.power |= power_use(fp.terminals[t->second].use);
      } else {
        const auto ci = comp_of.find(c.instance);
        if (ci == comp_of.end()) {
          continue;
        }
        p.comp = ci->second;
        const auto& m = *d.macro[ci->second];
        const auto lp = m.pins.find(c.pin);
        if (lp == m.pins.end()) {
          continue;
        }
        p.lef = &lp->second;
        p.name = lp->first;
        p.output = lp->second.direction == "OUTPUT";
        p.clock = lp->second.use == "CLOCK";
        net.clock |= p.clock;
        net.power |= power_use(lp->second.use);
        p.reset = reset_pin(m, c.pin, lp->second);
        net.reset |= p.reset;
      }
      if (p.output && net.driver < 0) {
        net.driver = int(net.pins.size());
      }
      net.pins.push_back(p);
    }
    if (net.driver < 0 && !net.pins.empty()) {
      net.driver = 0;
    }
    if (net.driver >= 0 && net.pins[size_t(net.driver)].comp >= 0) {
      net.constant = std::ranges::none_of(d.macro[size_t(net.pins[size_t(net.driver)].comp)]->pins,
                                          [](const auto& pin) { return pin.second.direction != "OUTPUT" && !power_use(pin.second.use); });
    }
    // A gated clock left for signal routing needs real guide edges. Do not
    // charge its clock proxy as well, or offer it a data repeater. A physical
    // clock wire or an explicit clock remains owned by the clock stage.
    if (opt.guide_signal_clocks && net.clock && !net.power && fn.wires.empty() && (fn.use.empty() || fn.use == "SIGNAL")) {
      net.clock = false;
      net.propagated_clock = true;
    }
    net.routed = !net.clock && !net.power && net.pins.size() >= 2;
    if (net.routed) {
      for (const auto& p : net.pins) {
        // full or ranking-only feedback alike
        const auto r = timing.pin_rank(p.comp >= 0 ? fp.components[p.comp].name : "PIN", std::string(p.name));
        net.propagated_clock |= r.clock;
        if (net.reset && (p.reset || p.output)) {
          continue;  // the slack of the source can come from the recovery of a reset pin
        }
        if (!r.clock && std::isfinite(r.slack)) {
          net.slack = std::min(net.slack, r.slack * unit);
        }
      }
      wns = std::min(wns, net.slack);
    }
    d.nets.push_back(std::move(net));
  }
  d.wns = wns;
  if (std::isfinite(wns)) {  // window criticality: the router's order
    d.path_ps = timing.critical_path_ps(wns / unit);
    const double window = std::max(1e-9, opt.crit_window * d.path_ps);
    // Only the most critical crit_max_percent of the timed nets: a net with more slack than the last of them is not
    // critical, whatever the window says (ties at that slack stay critical).
    std::vector<double> slacks;
    for (const auto& net : d.nets) {
      if (net.routed && std::isfinite(net.slack)) {
        slacks.push_back(net.slack);
      }
    }
    double cut = std::numeric_limits<double>::infinity();
    const auto keep = size_t(std::ceil(double(slacks.size()) * std::clamp(opt.crit_max_percent, 0.0, 100.0) / 100.0));
    if (keep == 0) {
      cut = -std::numeric_limits<double>::infinity();
    } else if (keep < slacks.size()) {
      std::ranges::nth_element(slacks, slacks.begin() + std::ptrdiff_t(keep - 1));
      cut = slacks[keep - 1];
    }
    for (auto& net : d.nets) {
      if (net.routed && std::isfinite(net.slack) && net.slack <= cut) {
        net.crit = 1 - std::clamp((net.slack - wns) / window, 0.0, 1.0);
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
  const auto& component = d.fp.components.at(size_t(pin.comp));
  const auto& macro = *d.macro.at(size_t(pin.comp));
  const double width = (ph::swaps_axes(component.place.orientation) ? macro.height : macro.width) * d.fp.dbu;
  const double height = (ph::swaps_axes(component.place.orientation) ? macro.width : macro.height) * d.fp.dbu;
  const ph::Rect body{double(component.place.x), double(component.place.y), component.place.x + width, component.place.y + height};
  auto result = access((body.xl + body.xh) / 2, (body.yl + body.yh) / 2);
  if (!pin.lef || pin.lef->shapes.empty()) {
    return result;  // No rectangular pin geometry: preserve the prior fallback; final access is still required.
  }
  const auto first = ph::placed_rect(macro, component.place, d.fp.dbu, pin.lef->shapes.front().rect);
  result = access((first.xl + first.xh) / 2, (first.yl + first.yh) / 2);
  if (macro.klass.starts_with("CORE")) {
    // A standard cell belongs to one gcell, the one its centre is in, and so do all its pins (user 2026-11-30): the
    // densities count the cell there, and the global route, which route-first is bound to, starts its pins there,
    // even when the cell straddles a gcell border. The position stays the pin's own.
    result.tile = g.tile_of((body.xl + body.xh) / 2, (body.yl + body.yh) / 2);
    // When the cell overlaps a blocked macro tile, attach it to the nearest tile with free sites and tracks.
    // A halo tile that still has tracks can carry the pin.
    const auto any_capacity = [&](int t) { return std::ranges::any_of(g.cap, [&](const auto& c) { return c[size_t(t)] > 0; }); };
    const auto sites = [&](int t) { return size_t(t) >= g.placeable_sites.size() || g.placeable_sites[size_t(t)] > 0; };
    const auto blocked = [&](int t) { return !any_capacity(t) || (!sites(t) && !g.cap.empty() && g.cap.front()[size_t(t)] <= 0); };
    const auto has_capacity = [&](int t) { return sites(t) && any_capacity(t); };
    if (blocked(result.tile)) {
      const double cx = (body.xl + body.xh) / 2, cy = (body.yl + body.yh) / 2;
      const int c0 = g.col(result.tile), r0 = g.row(result.tile);
      double best_distance = INFINITY;
      for (int ring = 1; ring < std::max(g.cols, g.rows) && best_distance == INFINITY; ++ring) {
        // the whole next ring too: a tile of ring k + 1 can be nearer the centre than a corner of ring k
        for (int pass = 0; pass < 2; ++pass) {
          const int k = ring + pass;
          for (int r = std::max(0, r0 - k); r <= std::min(g.rows - 1, r0 + k); ++r) {
            const int step = std::abs(r - r0) == k ? 1 : 2 * k;  // the rows between the first and the last have two tiles of the ring
            for (int c = c0 - k; c <= c0 + k; c += step) {
              if (c < 0 || c >= g.cols || !has_capacity(g.tile(c, r))) {
                continue;
              }
              const double dx = std::clamp(cx, double(g.left(c)), double(g.left(c) + g.tile_w)) - cx;
              const double dy = std::clamp(cy, double(g.bottom(r)), double(g.bottom(r) + g.tile_h)) - cy;
              if (const double distance = std::abs(dx) + std::abs(dy); distance < best_distance) {
                best_distance = distance;
                result.tile = g.tile(c, r);
              }
            }
          }
        }
      }
    }
    return result;
  }
  double best = INFINITY;
  // The router is 2D: when no track leaves the pin cleanly on its own layer (power pads, a thin layer share), the tile
  // outside the macro edge the pin touches still reaches it through the layers of that tile; the detailed router finds
  // the actual escape.
  std::optional<Pin_access> outside;
  double outside_best = INFINITY;
  for (const auto& shape : pin.lef->shapes) {
    const auto found = std::ranges::find(g.layers, shape.layer, &Layer::name);
    if (found == g.layers.end()) {
      continue;
    }
    const auto layer = size_t(found - g.layers.begin());
    const auto& L = *found;
    const auto rect = ph::placed_rect(macro, component.place, d.fp.dbu, shape.rect);
    const double half = L.width / 2.0;
    // A whole-width preferred-direction track must touch this pin. Select the
    // nearest such track to its center; no nearest-free-tile snapping is used.
    const double across_lo = (L.horizontal ? rect.yl : rect.xl) + half;
    const double across_hi = (L.horizontal ? rect.yh : rect.xh) - half;
    auto lo = int64_t(std::ceil((across_lo - L.offset) / L.pitch));
    auto hi = int64_t(std::floor((across_hi - L.offset) / L.pitch));
    const auto middle = int64_t(std::llround(((across_lo + across_hi) / 2 - L.offset) / L.pitch));
    if (lo > hi) {
      // A pin no wider than one wire holds a whole-width track only when one is centred on it. The nearest track stands for
      // it; the detailed router jogs onto the pin.
      lo = hi = middle;
    }
    const double track = g.track_coord(int(layer), std::clamp(middle, lo, hi));
    for (bool high : {false, true}) {
      const double edge = L.horizontal ? (high ? body.xh : body.xl) : (high ? body.yh : body.yl);
      const double pin_lo = L.horizontal ? rect.xl : rect.yl, pin_hi = L.horizontal ? rect.xh : rect.yh;
      if (pin_lo > edge || pin_hi < edge) {
        continue;  // Interior pins cannot teleport through the macro body.
      }
      const double origin = L.horizontal ? g.x0 : g.y0, step = L.horizontal ? g.tile_w : g.tile_h;
      const int band = high ? int(std::ceil((edge - origin) / step)) : int(std::floor((edge - origin) / step)) - 1;
      const int col = L.horizontal ? band : g.col_of(track), row = L.horizontal ? g.row_of(track) : band;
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
        best = distance;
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
  const auto& fp = d.fp;
  Grid g;
  g.dbu = fp.dbu;
  auto rows = row_gaps(tech, fp, "legroute");
  g.site = rows.front().step;
  g.row_h = rows.front().height;
  for (const auto& r : rows) {
    if (r.step != g.site || r.height != g.row_h) {
      throw std::invalid_argument("legroute requires one row site");
    }
  }
  std::vector<ph::Rect> fixed_logic, halos, buffer_exclusions;
  const bool margins = d.opt.macro_halo_x_dbu || d.opt.macro_halo_y_dbu || !d.opt.macro_halos.empty();
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& c = fp.components[i];
    const auto role = frame_role(tech, c);
    if (role == Frame_role::obstacle || role == Frame_role::fixed_logic) {
      const auto fixed = fixed_footprint(c, *d.macro[i], fp.dbu);
      if (role == Frame_role::obstacle) {
        const bool macro = ph::hard_macro(*d.macro[i]) && ph::placement_mask(fixed, tech) == ph::Placement_mask::none;
        const bool own = macro && margins;
        const auto margin = gcell::margin_for(d.opt.macro_halos, c.name.view(), d.opt.macro_halo_x_dbu, d.opt.macro_halo_y_dbu);
        const auto closed = d.opt.margin_repeaters || d.opt.open_margins ? gcell::Macro_halo{} : margin;
        for (const auto& piece : obstacle_rects(tech, fixed, own ? 0 : d.opt.macro_halo_x_dbu, own ? 0 : d.opt.macro_halo_y_dbu)) {
          reserve_gaps(rows, piece);
          if (macro) {
            buffer_exclusions.push_back(own ? closed.expand(piece) : piece);
          }
          if (own && !d.opt.open_margins) {
            halos.push_back(margin.expand(piece));
          }
        }
      } else {
        fixed_logic.push_back(padded_rect(tech, fixed, 0));
      }
    }
  }
  int64_t xh = std::numeric_limits<int64_t>::min(), yh = xh;
  g.x0 = g.y0 = std::numeric_limits<int64_t>::max();
  for (const auto& r : rows) {
    g.x0 = std::min(g.x0, r.x);
    g.y0 = std::min(g.y0, r.y);
    xh = std::max(xh, r.x + r.count * r.step);
    yh = std::max(yh, r.y + r.height);
  }
  for (const auto& r : rows) {
    if ((r.x - g.x0) % g.site || (r.y - g.y0) % g.row_h) {
      throw std::invalid_argument("legroute requires rows on one site and row grid");
    }
  }
  // Use the same row complement and hard DEF blockages as the placer.
  // Derive on a frame-only copy, never copy a large routed netlist.
  ph::Floorplan row_frame;
  row_frame.rows = fp.rows;
  row_frame.die = fp.die;
  row_frame.dbu = fp.dbu;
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
      row_frame.components.push_back(fixed_footprint(c, tech.macros.at(c.macro), fp.dbu));
    }
    if (ph::placement_mask(c, tech) == ph::Placement_mask::hard) {
      row_frame.blockages.push_back({false, {}, obstacle_rects(tech, fixed_footprint(c, tech.macros.at(c.macro), fp.dbu), 0, 0)});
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
  g.rows_per_tile = std::max(1u, d.opt.tile_rows);
  const auto widest = std::max({int64_t(std::max(1u, d.opt.tile_flops)) * d.flop_w, d.widest, g.site});
  g.tile_w = d.opt.retained_tile_width > 0 ? d.opt.retained_tile_width : (widest + g.site - 1) / g.site * g.site;
  g.tile_h = g.rows_per_tile * g.row_h;
  g.sites = int(g.tile_w / g.site);
  g.die = fp.die;
  g.cols = int((xh - g.x0 + g.tile_w - 1) / g.tile_w);
  const int prow = int((yh - g.y0) / g.row_h);
  g.rows = (prow + int(g.rows_per_tile) - 1) / int(g.rows_per_tile);
  // Free sites per tile after fixed bodies and hard blockages. A movable cell's own sites are not subtracted:
  // its area is the load this capacity is compared with.
  const auto count_sites = [&](const auto& gaps) {
    std::vector<int64_t> sites(g.size(), 0);
    for (const auto& r : gaps) {
      const auto k = (r.y - g.y0) / g.row_h;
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
  // Count the physical row union once, before applying the placement halos. Adding a halo's
  // area back would double count overlapping halos, missing rows, fixed cells and blockages.
  g.closed_margins = !halos.empty();
  if (g.closed_margins) {
    // Clock cells may already occupy part of a macro margin. Measure the
    // occupied sites against the physical rows before closing the margins.
    // Those sites support the fixed pins but cannot take new cells.
    if (!fixed_logic.empty()) {
      g.logic_sites = count_sites(rows);
    }
    auto open = rows;
    for (const auto& rect : fixed_logic) {
      reserve_gaps(open, rect);
    }
    auto sites = count_sites(open);
    for (size_t t = 0; t < g.logic_sites.size(); ++t) {
      g.logic_sites[t] -= sites[t];
    }
    if (d.opt.margin_repeaters) {
      g.repeater_sites = sites;
    }
    if (d.opt.keep_edge_capacity) {
      g.dr_placeable_sites = std::move(sites);
    }
    for (const auto& rect : halos) {
      reserve_gaps(rows, rect);
    }
  }
  if (!fixed_logic.empty()) {
    if (!g.closed_margins) {
      g.logic_sites = count_sites(rows);
    }
    for (const auto& rect : fixed_logic) {
      reserve_gaps(rows, rect);
    }
  }
  g.placeable_sites = count_sites(rows);
  if (g.closed_margins) {
    for (size_t t = 0; t < g.logic_sites.size(); ++t) {
      g.logic_sites[t] += g.placeable_sites[t];
    }
  }
  if (d.opt.buffer_drive.fanout && !buffer_exclusions.empty()) {
    // Stage sizing follows tree selection. Reserve enough room at each candidate
    // center for whichever characterized master the tree can choose.
    int64_t width = 1, height = 1;
    const auto include = [&](const std::string& name) {
      if (auto m = tech.macros.find(name); m != tech.macros.end()) {
        width = std::max<int64_t>(width, std::llround(m->second.width * g.dbu));
        height = std::max<int64_t>(height, std::llround(m->second.height * g.dbu));
      }
    };
    const auto& drive = d.opt.buffer_drive;
    include(drive.master);
    for (const auto& strength : drive.strengths) {
      include(strength.master);
    }
    for (const auto& fork : drive.forks) {
      include(fork.master);
    }
    g.blocked_buffer_centers.assign(g.size(), false);
    for (const auto& rect : buffer_exclusions) {
      // Integer centers with origin center - size/2, including odd widths.
      const ph::Rect b{rect.xl - (width - 1) / 2, rect.yl - (height - 1) / 2, rect.xh + width / 2, rect.yh + height / 2};
      for (int r = g.row_of(b.yl); r <= g.row_of(b.yh); ++r) {
        for (int c = g.col_of(b.xl); c <= g.col_of(b.xh); ++c) {
          if (g.cx(c) >= b.xl && g.cx(c) < b.xh && g.cy(r) >= b.yl && g.cy(r) < b.yh) {
            g.blocked_buffer_centers[g.tile(c, r)] = true;
          }
        }
      }
    }
  }
  const auto pitch_um = [](const ph::Layer& layer, bool horiz) {
    const double preferred = horiz ? layer.pitch_y : layer.pitch_x;
    return preferred > 0 ? preferred : (horiz ? layer.pitch_x : layer.pitch_y);
  };
  const auto has_tracks = [&](const std::string& name, bool horiz) {
    if (fp.tracks.empty()) {
      return std::llround(pitch_um(tech.layers.at(name), horiz) * fp.dbu) > 0;
    }
    return std::ranges::any_of(fp.tracks, [&](const auto& t) { return t.layer == name && t.supported() && t.axis == (horiz ? "Y" : "X"); });
  };
  routing::Capacity_layers stack;
  try {
    stack = routing::derive_capacity_layers(tech, fp.dbu, has_tracks, d.opt.route_escape, d.opt.route_layers, fp.tracks);
  } catch (const std::runtime_error& e) {
    throw std::invalid_argument(std::string("legroute: ") + e.what());
  }
  g.escape_layer = std::move(stack.escape);
  for (const auto& name : stack.signals) {
    const auto& L = tech.layers.at(name);
    Layer l;
    l.name = name;
    l.horizontal = L.direction == "HORIZONTAL";
    const double pitch = pitch_um(L, l.horizontal);
    const double off = L.has_offset ? (l.horizontal ? L.offset_y : L.offset_x) : pitch / 2;
    l.pitch = std::llround(pitch * fp.dbu);
    l.offset = std::llround(off * fp.dbu);
    // Interleaved DEF patterns with the same step contribute their combined track density.
    {
      int64_t step = 0, start = 0, patterns = 0;
      for (const auto& t : fp.tracks) {
        if (t.layer != name || !t.supported() || t.axis != (l.horizontal ? "Y" : "X")) {
          continue;
        }
        if (!patterns) {
          step = t.step;
          start = t.start;
        } else if (t.step != step) {
          continue;  // a pattern of another step: keep the first one's
        }
        start = std::min(start, t.start);
        ++patterns;
      }
      if (patterns) {
        l.pitch = std::max<int64_t>(1, step / patterns);
        l.offset = start;
      }
    }
    if (l.pitch <= 0) {
      throw std::invalid_argument("legroute: layer " + name + " has no pitch");
    }
    l.width = std::llround(L.width * fp.dbu);
    g.layers.push_back(std::move(l));
  }
  // the first reserved_tracks tracks of every band are kept out of the capacity
  const auto reserved = [&](int64_t ordinal) { return ordinal < int64_t(d.opt.reserved_tracks); };
  g.cap.assign(g.layers.size(), std::vector<int16_t>(g.size(), 0));
  std::vector<size_t> band_tracks(g.layers.size());  // the most tracks of a band
  for (size_t l = 0; l < g.layers.size(); ++l) {
    const auto& layer = g.layers[l];
    std::vector<int16_t> band_capacity(layer.horizontal ? g.rows : g.cols);
    for (int band = 0; band < int(band_capacity.size()); ++band) {
      const auto [a, b] = g.tracks(int(l), band);
      int count = 0;
      for (auto k = a; k <= b; ++k) {
        count += !reserved(k - a);
      }
      band_capacity[band] = int16_t(count);
      band_tracks[l] = std::max(band_tracks[l], size_t(std::max<int64_t>(0, b - a + 1)));
    }
    for (size_t t = 0; t < g.size(); ++t) {
      g.cap[l][t] = band_capacity[size_t(layer.horizontal ? g.row(int(t)) : g.col(int(t)))];
    }
  }
  std::map<std::string, size_t> layer_index;
  for (size_t l = 0; l < g.layers.size(); ++l) {
    layer_index[g.layers[l].name] = l;
  }
  // Only the escape of a macro pin looks at single shapes, those on the pin's own layer. A power grid has millions on the others.
  std::vector<bool> pin_layer(g.layers.size());
  std::set<const ph::Macro*> masters;
  for (const auto* macro : d.macro) {
    if (macro->klass.starts_with("CORE") || !masters.insert(macro).second) {
      continue;
    }
    for (const auto& [_, pin] : macro->pins) {
      for (const auto& shape : pin.shapes) {
        if (const auto l = layer_index.find(shape.layer); l != layer_index.end()) {
          pin_layer[l->second] = true;
        }
      }
    }
  }
  // power stripes take the tracks they cover in every tile they cross
  g.obstacles.assign(g.layers.size(), {});
  // PG paths and via landings can overlap. Their physical track is unavailable
  // once, including when the reservation already took that track. A track is numbered from the first one of its band.
  std::vector<std::vector<bool>> taken(g.layers.size());  // by tile and track
  for (size_t l = 0; l < g.layers.size(); ++l) {
    taken[l].resize(g.size() * band_tracks[l]);
  }
  std::vector<std::unordered_map<int, std::map<int64_t, double>>> partial(g.layers.size());  // pg_partial_tracks
  std::vector<int64_t> covered;
  const auto take = [&](size_t l, const ph::Rect& r, bool all_directions = false, bool by_length = false) {
    const auto& L = g.layers[l];
    if (pin_layer[l]) {
      g.obstacles[l].push_back(r);
    }
    if (!all_directions && !by_length && L.horizontal != (r.xh - r.xl >= r.yh - r.yl)) {
      return;  // a via landing or a perpendicular strap: it blocks its span, not whole tracks
    }
    const double lo = (L.horizontal ? r.yl : r.xl) - L.pitch / 2.0, hi = (L.horizontal ? r.yh : r.xh) + L.pitch / 2.0;
    const std::pair tile_columns{g.col_of(r.xl), g.col_of(r.xh - 1)}, tile_rows{g.row_of(r.yl), g.row_of(r.yh - 1)};
    const auto [band0, band1] = L.horizontal ? tile_rows : tile_columns;
    auto [along0, along1] = L.horizontal ? tile_columns : tile_rows;
    if (all_directions && along0 < along1) {
      // A cut can end partway through a tile. An edge takes the minimum
      // capacity of its two tiles. A fully covered tile already closes
      // the inward edge, so keep the opposite edge for pins on the rim.
      // Without a fully covered tile, keep the cut closed on both sides.
      const auto low = L.horizontal ? g.left(along0) : g.bottom(along0);
      const auto high = L.horizontal ? std::min(xh, g.left(along1 + 1)) : std::min(yh, g.bottom(along1 + 1));
      const bool partial_low = (L.horizontal ? r.xl : r.yl) > low;
      const bool partial_high = (L.horizontal ? r.xh : r.yh) < high;
      if (along0 + partial_low <= along1 - partial_high) {
        along0 += partial_low;
        along1 -= partial_high;
      }
    }
    for (int band = band0; band <= band1; ++band) {
      const auto [a, b] = g.tracks(int(l), band);
      covered.clear();
      for (auto k = a; k <= b; ++k) {
        const auto x = g.track_coord(int(l), k);
        if (x > lo && x < hi && !reserved(k - a)) {
          covered.push_back(k - a);
        }
      }
      if (covered.empty()) {
        continue;
      }
      for (int at = along0; at <= along1; ++at) {
        const auto tile = L.horizontal ? g.tile(at, band) : g.tile(band, at);
        // Charge a short power-grid shape or a macro pin in proportion to the length it covers inside this tile.
        double along = 1;
        if ((d.opt.pg_partial_tracks || by_length) && !all_directions) {
          const double t0 = L.horizontal ? double(g.x0) + double(at) * double(g.tile_w) : double(g.y0) + double(at) * double(g.tile_h);
          const double t1 = t0 + double(L.horizontal ? g.tile_w : g.tile_h);
          along = std::clamp(((L.horizontal ? std::min(r.xh, t1) - std::max(r.xl, t0) : std::min(r.yh, t1) - std::max(r.yl, t0))) / (t1 - t0), 0.0, 1.0);
        }
        int lost = 0;
        for (const auto k : covered) {
          if (along < 0.999) {
            auto& f = partial[l][tile][k];
            f = std::min(1.0, f + along);
          } else if (auto bit = taken[l][size_t(tile) * band_tracks[l] + size_t(k)]; !bit) {
            bit = true;
            ++lost;
          }
        }
        auto& cap = g.cap[l][tile];
        cap = int16_t(std::max(0, cap - lost));
      }
    }
  };
  if (d.opt.exclusions_block_routing) {
    // The row cutter removes sites for the endcaps and the clearance
    // around each macro. Closing those gaps to wires on every layer
    // would seal the pins inside the macro. Only the explicit cutouts
    // belong to another worker.
    const ph::Rect domain{double(g.x0), double(g.y0), double(xh), double(yh)};
    for (const auto& b : fp.blockages) {
      if (b.soft) {
        continue;
      }
      for (const auto& r : b.rectangles) {
        if (const auto clipped = r.intersection(domain); !clipped.empty()) {
          for (size_t layer = 0; layer < g.layers.size(); ++layer) {
            take(layer, clipped, true);
          }
        }
      }
    }
  }
  // The cuts of a via array, most of the power metal's shapes, all name one layer.
  std::string named;
  std::optional<size_t> named_layer;
  const auto layer_of = [&](const std::string& name) {
    if (name != named) {
      const auto l = layer_index.find(name);
      named = name;
      named_layer = l == layer_index.end() ? std::nullopt : std::optional(l->second);
    }
    return named_layer;
  };
  const auto take_metal = [&](const ph::Shape& shape) {
    if (const auto l = layer_of(shape.layer)) {
      take(*l, shape.rect);
    }
  };
  const auto take_special_nets = [&](const ph::Floorplan& geometry) {
    ph::Route_via_cache vias;
    const auto take_via = [&](std::span<const ph::Shape> shapes, const ph::Route_point& at) {
      for (const auto& shape : shapes) {
        if (const auto l = layer_of(shape.layer)) {
          take(*l, shape.rect.translated(at.x, at.y));
        }
      }
    };
    for (const auto& net : geometry.special_nets) {
      if (!net.wires.empty()) {
        ph::visit_route_pieces(tech, geometry, net, take_metal, take_via, true, nullptr, &vias);
      }
    }
  };
  take_special_nets(fp);
  if (power.generated_grid) {
    take_special_nets(*power.generated_grid);
  }
  for (const auto& shape : power.obstacles) {
    take_metal(shape);
  }
  const auto blocks_routing = [&](size_t i) { return frame_role(tech, fp.components[i]) == Frame_role::obstacle && !d.macro[i]->klass.starts_with("CORE"); };
  // The layers a macro's obstructions close over its footprint. An abstract without an obstruction on a routing layer says
  // nothing about the body: its pin layers count as closed.
  std::unordered_map<const ph::Macro*, std::set<std::string>> closed_by_master;
  const auto closed_layers = [&](const ph::Macro& macro) -> const std::set<std::string>& {
    const auto [entry, added] = closed_by_master.try_emplace(&macro, macro.blocked_layers);
    auto& closed = entry->second;
    if (!added) {
      return closed;
    }
    for (const auto& o : macro.obstructions) {
      closed.insert(o.layer);
    }
    if (std::ranges::none_of(tech.routing_layers, [&](const auto& layer) { return closed.contains(layer); })) {
      for (const auto& [_, p] : macro.pins) {
        for (const auto& s : p.shapes) {
          closed.insert(s.layer);
        }
      }
    }
    return closed;
  };
  // A layer with pins and no obstruction stays open between the pins: each takes the tracks it covers.
  for (size_t i = 0; i < fp.components.size(); ++i) {
    if (!blocks_routing(i)) {
      continue;
    }
    const auto& closed = closed_layers(*d.macro[i]);
    for (const auto& [_, p] : d.macro[i]->pins) {
      for (const auto& s : p.shapes) {
        const auto l = layer_index.find(s.layer);
        if (l != layer_index.end() && !closed.contains(s.layer)) {
          take(l->second, ph::placed_rect(*d.macro[i], fp.components[i].place, fp.dbu, s.rect), false, true);
        }
      }
    }
  }
  // the partly covered tracks (pg_partial_tracks, macro pins) lose the sum of their covered shares, rounded; a track a
  // full shape already took counts once
  for (size_t l = 0; l < partial.size(); ++l) {
    for (const auto& [tile, tracks] : partial[l]) {
      double lost = 0;
      for (const auto& [k, share] : tracks) {
        lost += taken[l][size_t(tile) * band_tracks[l] + size_t(k)] ? 0.0 : share;
      }
      auto& cap = g.cap[l][size_t(tile)];
      cap = int16_t(std::max(0, int(cap) - int(std::lround(lost))));
    }
  }
  // macros block the layers of their obstructions over their footprint
  for (size_t i = 0; i < fp.components.size(); ++i) {
    const auto& c = fp.components[i];
    if (!blocks_routing(i)) {
      continue;
    }
    std::map<std::string, ph::Rect> keepouts;
    for (const auto& o : d.macro[i]->obstructions) {
      if (o.obstruction_rule.kind == ph::Obstruction_rule::spacing) {
        const auto rect = ph::placed_rect(*d.macro[i], c.place, fp.dbu, o.rect).expanded(ph::rule_dbu(o.obstruction_rule.microns, fp.dbu));
        const auto [it, inserted] = keepouts.try_emplace(o.layer, rect);
        if (!inserted) {
          it->second = it->second.hull(rect);
        }
      }
    }
    const bool rotated = ph::swaps_axes(c.place.orientation);
    const ph::Rect footprint{double(c.place.x), double(c.place.y),
                             double(c.place.x + std::llround((rotated ? d.macro[i]->height : d.macro[i]->width) * fp.dbu)),
                             double(c.place.y + std::llround((rotated ? d.macro[i]->width : d.macro[i]->height) * fp.dbu))};
    for (const auto& name : closed_layers(*d.macro[i])) {
      const auto l = layer_index.find(name);
      if (l == layer_index.end()) {
        continue;
      }
      const auto it = keepouts.find(name);
      const auto body = it == keepouts.end() ? footprint : footprint.hull(it->second);
      if (pin_layer[l->second]) {
        g.obstacles[l->second].push_back(body);
      }
      // A partially covered tile keeps the share of tracks outside the macro body.
      for (int rr = g.row_of(body.yl); rr <= g.row_of(body.yh - 1); ++rr) {
        for (int cc = g.col_of(body.xl); cc <= g.col_of(body.xh - 1); ++cc) {
          const double tx0 = double(g.x0) + double(cc) * double(g.tile_w), ty0 = double(g.y0) + double(rr) * double(g.tile_h);
          const double fx = std::clamp((std::min(body.xh, tx0 + double(g.tile_w)) - std::max(body.xl, tx0)) / double(g.tile_w), 0.0, 1.0);
          const double fy = std::clamp((std::min(body.yh, ty0 + double(g.tile_h)) - std::max(body.yl, ty0)) / double(g.tile_h), 0.0, 1.0);
          auto& cap = g.cap[l->second][g.tile(cc, rr)];
          cap = int16_t(fx * fy >= 0.999 ? 0 : std::floor(double(cap) * (1.0 - fx * fy)));
        }
      }
    }
  }
  g.obstacle_group_hi.resize(g.layers.size());
  for (size_t layer = 0; layer < g.layers.size(); ++layer) {
    auto& obstacles = g.obstacles[layer];
    const bool horizontal = g.layers[layer].horizontal;
    std::ranges::sort(obstacles, {}, horizontal ? &ph::Rect::yl : &ph::Rect::xl);
    auto& group_hi = g.obstacle_group_hi[layer];
    group_hi.assign((obstacles.size() + Grid::obstacle_group - 1) / Grid::obstacle_group, -INFINITY);
    for (size_t i = 0; i < obstacles.size(); ++i) {
      auto& high = group_hi[i / Grid::obstacle_group];
      high = std::max(high, horizontal ? obstacles[i].yh : obstacles[i].xh);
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
  int64_t flop = 0, site = std::llround(tech.sites.at(fp.rows.front().site).width * fp.dbu);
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
