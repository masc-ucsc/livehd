// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "route_tech.hpp"

namespace livehd::routing {
namespace ph = physical;
namespace {
using ph::Rect;

// The pin and keepout edges delimit all rectangular landing windows. In an unplaced master the
// track phase is unknown. Test the manufacturing grid at both sides of each edge, including exact fits.
std::vector<int> coordinates(double lo, double hi, const std::vector<double>& edges, int grid, std::span<const int> tracks, bool on_track) {
  std::vector<int> result;
  if (lo > hi) {
    return result;
  }
  if (!tracks.empty()) {
    const auto first = std::lower_bound(tracks.begin(), tracks.end(), lo);
    result.assign(first, std::upper_bound(first, tracks.end(), hi));
    if (on_track) {
      return result;
    }
  }
  const auto add = [&](double value) {
    const double down = std::floor(value / grid) * grid;
    for (double v : {down - grid, down, down + grid}) {
      if (v >= lo && v <= hi && v >= INT32_MIN && v <= INT32_MAX) {
        result.push_back(int(v));
      }
    }
  };
  add(lo);
  add(hi);
  for (double edge : edges) {
    add(edge);
  }
  std::ranges::sort(result);
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}

double spacing(const ph::Technology& tech, const std::string& name, int64_t dbu) {
  if (const auto cut = tech.cut_layers.find(name); cut != tech.cut_layers.end()) {
    return ph::rule_dbu(cut->second.spacing.empty() ? 0 : std::ranges::max(cut->second.spacing), dbu);
  }
  const auto& rules = tech.layers.at(name).rules;
  double ordinary = 0;
  for (const auto& s : rules.spacing) {
    if (!s.range && !s.eol && !s.wrong_direction) {
      ordinary = std::max(ordinary, s.distance);
    }
  }
  if (!rules.parallel.empty() && !rules.parallel.front().spacing.empty() && !rules.parallel.front().spacing.front().empty()) {
    ordinary = std::max(ordinary, rules.parallel.front().spacing.front().front());
  }
  return ph::rule_dbu(ordinary, dbu);
}
}  // namespace

bool Tech_cut::enclosed(const ph::Technology& tech, int64_t dbu, bool above, std::span<const Rect> metal, int x, int y) const {
  const auto& layer = tech.layers.at(above ? upper : lower);
  const auto length = ph::min_length_with_cut(layer.rules, dbu, above, cut_class);
  if (length && !ph::meets_cut_length({-double(hx) + x, -double(hy) + y, double(hx) + x, double(hy) + y}, metal, length)) {
    return false;
  }
  const std::array<int64_t, 2> extent{std::llround(ph::pin_width_through(metal, false, x, y)), std::llround(ph::pin_width_through(metal, true, x, y))};
  const auto options = ph::cut_enclosures(tech.cut_layers.at(name), dbu, {2 * int64_t(hx), 2 * int64_t(hy)}, above, layer, extent, {});
  return std::ranges::any_of(options, [&](const auto& e) {
    const double dx = hx + e[0], dy = hy + e[1];
    return ph::rect_union_covers({x - dx, y - dy, x + dx, y + dy}, metal);
  });
}

Row_pin_port::Row_pin_port(const ph::Technology& t, const ph::Signal_metal_rules& metal_rules, const ph::Macro& macro, const ph::Pin& pin, size_t port,
                           const Ann_place& pose, int64_t units)
    : tech(t), rules(metal_rules), dbu(units) {
  const auto placed = [&](const Rect& r) {
    const auto p = ph::placed_rect(macro, pose, dbu, r);
    return Rect{std::round(p.xl), std::round(p.yl), std::round(p.xh), std::round(p.yh)};
  };
  for (const auto& s : pin.access_shapes(port)) {
    const auto rect = placed(s.rect);
    if (!rect.empty()) {
      metal[s.layer].push_back(rect);
    }
  }
  const auto block = [&](const ph::Shape& s, const ph::Obstruction_rule& rule) { obstacles[s.layer].push_back({s.layer, placed(s.rect), rule}); };
  for (const auto& s : macro.obstructions) {
    block(s, ph::effective_obs_rule(t, s));
  }
  for (const auto& [name, other] : macro.pins) {
    if (&other != &pin) {
      for (const auto& s : other.shapes) {
        block(s, s.obstruction_rule);
      }
    }
  }
}

bool Row_pin_port::visit(const std::string& pin_layer, const std::string& wire_layer, const Tech_cut* via, std::span<const int> tracks,
                         std::span<const int> stops, const std::function<bool(int, int)>& visitor) const {
  const auto pins = metal.find(pin_layer);
  const auto wire = tech.layers.find(wire_layer);
  if (pins == metal.end() || wire == tech.layers.end()) {
    return false;
  }
  const auto& layer = wire->second;
  const bool h = layer.direction == "HORIZONTAL";
  const auto width = ph::wire_width_dbu(layer, dbu);
  if (!width || (!h && layer.direction != "VERTICAL") || (tracks.empty() && (h ? layer.pitch_y : layer.pitch_x) <= 0)) {
    return false;
  }
  const int grid = int(ph::manufacturing_grid_dbu(tech, dbu).value_or(1));
  const double half = *width * .5;
  Rect landing = h ? Rect{-double(grid), -half, double(grid), half} : Rect{-half, -double(grid), half, double(grid)};
  const bool lower = via && pin_layer == via->lower;
  if (via) {
    landing = lower ? via->lower_pad : via->upper_pad;
  }
  const auto& shapes = pins->second;
  Rect bounds = shapes.front();
  std::array<std::vector<double>, 2> edges;
  const auto add_edges = [&](const Rect& r, const Rect& pad, double gap) {
    for (double edge : {r.xl, r.xh}) {
      edges[0].insert(edges[0].end(), {edge - pad.xl + gap, edge - pad.xh - gap});
    }
    for (double edge : {r.yl, r.yh}) {
      edges[1].insert(edges[1].end(), {edge - pad.yl + gap, edge - pad.yh - gap});
    }
  };
  for (const auto& r : shapes) {
    bounds = bounds.hull(r);
    add_edges(r, landing, 0);
  }
  std::vector<ph::Shape> pin_union;
  for (const auto& rect : shapes) {
    pin_union.push_back({pin_layer, rect});
    if (!via) {
      add_edges(rect, {}, 0);
    }
  }
  struct Keepout {
    const ph::Shape& obstacle;
    Rect pad;
    double gap;
    bool modeled;
  };
  std::vector<Keepout> keepouts;
  const auto keep_clear = [&](const std::string& name, const Rect& pad, double gap) {
    const auto it = obstacles.find(name);
    if (it == obstacles.end()) {
      return;
    }
    const auto radius = rules.clearance(name);
    const auto extent = bounds.expanded(grid + std::max({std::abs(pad.xl), std::abs(pad.yl), std::abs(pad.xh), std::abs(pad.yh)}));
    for (const auto& s : it->second) {
      const double clearance = s.obstruction_rule.has_spacing() ? s.obstruction_rule.spacing_dbu(dbu) : gap;
      const double search = std::max(clearance, double(radius.value_or(0)));
      if (extent.farther_than(s.rect, search)) {
        continue;
      }
      keepouts.push_back({s, pad, clearance, radius.has_value()});
      if (radius && search != clearance) {
        add_edges(s.rect, pad, search);
      }
      add_edges(s.rect, pad, clearance);
    }
  };
  keep_clear(pin_layer, landing, spacing(tech, pin_layer, dbu));
  if (via) {
    keep_clear(wire_layer, lower ? via->upper_pad : via->lower_pad, spacing(tech, wire_layer, dbu));
    keep_clear(via->name, {-double(via->hx), -double(via->hy), double(via->hx), double(via->hy)}, std::max(double(via->space), spacing(tech, via->name, dbu)));
  }
  const Rect centers = via ? Rect{bounds.xl - landing.xl, bounds.yl - landing.yl, bounds.xh - landing.xh, bounds.yh - landing.yh} : bounds;
  if (centers.xl > centers.xh || centers.yl > centers.yh || std::ranges::any_of(keepouts, [&](const auto& k) { return k.obstacle.rect.contains(centers); })) {
    return false;
  }
  // Qualifying enclosures depend on the metal width at the cut. The pin can supply metal beyond the via's own pad.
  const auto* cut_rule = via ? &tech.cut_layers.at(via->name) : nullptr;
  const bool enclosure = via
                         && (cut_rule->enclosure != decltype(cut_rule->enclosure){} || !cut_rule->qualified_enclosures.empty()
                             || cut_rule->properties.contains("LEF58_ENCLOSURE") || cut_rule->properties.contains("LEF58_EOLENCLOSURE")
                             || tech.layers.at(pin_layer).rules.has_landing_rules() || layer.rules.has_landing_rules());
  if (enclosure) {
    const auto& pad = lower ? via->upper_pad : via->lower_pad;
    std::vector<Rect> wire_metal{pad};
    // The stack can meet a line-end enclosure by running the wire past the pad.
    const double reach = lower ? via->upper_reach : via->lower_reach;
    if (reach > 0 && layer.rules.has_landing_rules()) {
      const double end = std::ceil(reach / grid) * grid;
      wire_metal.push_back(h ? Rect{-end, -half, end, half} : Rect{-half, -end, half, end});
      keep_clear(wire_layer, wire_metal.back(), spacing(tech, wire_layer, dbu));
    }
    if (!via->enclosed(tech, dbu, lower, wire_metal, 0, 0)) {
      return false;
    }
  }
  const auto xs = coordinates(centers.xl, centers.xh, edges[0], grid, h ? stops : tracks, !h);
  const auto ys = coordinates(centers.yl, centers.yh, edges[1], grid, h ? tracks : stops, h);
  const auto eligible = [&](int x, int y) {
    if (x % grid || y % grid) {
      return false;
    }
    const Rect patch = landing.translated(x, y);
    // The wire centerline can enter a pin narrower than a routing wire. A via needs its entire pin-side pad enclosed.
    if (via ? !ph::rect_union_covers(patch, shapes)
            : !std::ranges::any_of(shapes, [&](const auto& r) { return r.contains({double(x), double(y), double(x), double(y)}); })) {
      return false;
    }
    const auto conflict = [&](const Keepout& k, const Rect& occupied, bool existing) {
      if (ph::spacing_conflict(occupied, k.obstacle.rect, k.gap, tech.clearance_measure)) {
        return true;
      }
      if (!k.modeled) {
        return false;
      }
      const ph::Shape pad{k.obstacle.layer, occupied};
      return !(existing ? rules.spacing_with_union(pad, k.obstacle, pin_union) : rules.spacing(pad, k.obstacle)).legal;
    };
    if (std::ranges::any_of(keepouts, [&](const auto& k) {
          return conflict(k, k.pad.translated(x, y), k.obstacle.layer == pin_layer && (via || ph::rect_union_covers(patch, shapes)));
        })) {
      return false;
    }
    // A same-layer wire must also be able to leave the pin along this track. Crossing the nearest
    // pin edge in either direction suffices here. The placed router checks the rest of the wire.
    if (!via && !keepouts.empty()) {
      Rect back = patch, forward = patch;
      for (const auto& r : shapes) {
        if (!r.overlaps(patch)) {
          continue;
        }
        if (h) {
          back.xl = std::min(back.xl, r.xl - grid);
          forward.xh = std::max(forward.xh, r.xh + grid);
        } else {
          back.yl = std::min(back.yl, r.yl - grid);
          forward.yh = std::max(forward.yh, r.yh + grid);
        }
      }
      const auto blocked = [&](const Rect& extension) { return std::ranges::any_of(keepouts, [&](const auto& k) { return conflict(k, extension, false); }); };
      if (blocked(back) && blocked(forward)) {
        return false;
      }
    }
    if (via) {
      if (enclosure && !via->enclosed(tech, dbu, !lower, shapes, x, y)) {
        return false;
      }
      const double pin_width = ph::pin_width_through(shapes, tech.layers.at(pin_layer).direction == "HORIZONTAL", x, y) / dbu;
      const double lw = lower ? pin_width : layer.width, uw = lower ? layer.width : pin_width;
      if (!ph::mapped_via(tech, via->name, lw, uw, false, via->via).value_or(tech.vias.at(via->via).is_default)
          || ph::minimum_cuts(tech, via->lower, via->upper, lw, uw, via->cut_class) > via->cuts) {
        return false;
      }
    }
    return true;
  };
  bool found = false;
  for (int x : xs) {
    for (int y : ys) {
      if (eligible(x, y)) {
        found = true;
        if (visitor(x, y)) {
          return true;
        }
      }
    }
  }
  // Width-dependent and diagonal clearances can leave a legal center between rectangle events. Search
  // the remaining manufacturing grid before declaring a pin inaccessible. Placed tracks fix one axis.
  if (!found && (enclosure || !keepouts.empty() || (via && tech.width_via_rules.contains(via->name))) && !xs.empty() && !ys.empty()) {
    const auto sweep = [&](double lo, double hi, bool across, const auto& test) {
      if (across && !tracks.empty()) {
        const auto end = std::upper_bound(tracks.begin(), tracks.end(), hi);
        return std::any_of(std::lower_bound(tracks.begin(), tracks.end(), lo), end, test);
      }
      for (int64_t v = int64_t(std::ceil(lo / grid)) * grid; v <= hi; v += grid) {
        if (test(int(v))) {
          return true;
        }
      }
      return false;
    };
    for (const auto& r : shapes) {
      const Rect window = r.intersection(centers);
      if (window.xl <= window.xh && window.yl <= window.yh
          && sweep(window.xl, window.xh, !h, [&](int x) { return sweep(window.yl, window.yh, h, [&](int y) { return eligible(x, y) && visitor(x, y); }); })) {
        return true;
      }
    }
  }
  return false;
}

bool Row_pin_access::allows(const ph::Macro& macro, std::span<const std::string_view> names) const {
  std::vector<const ph::Pin*> pins;
  for (auto name : names) {
    const auto it = macro.pins.find(std::string(name));
    if (it == macro.pins.end()) {
      return false;
    }
    if (!it->second.shapes.empty()) {
      pins.push_back(&it->second);
    }
  }
  // Logical-only library views have no physical pin restrictions to apply.
  if (pins.empty() || tech.routing_layers.empty()) {
    return true;
  }
  const auto fit = [](int, int) { return true; };
  const auto reachable = [&](const Row_pin_port& geometry) {
    return std::ranges::any_of(wires, [&](const auto& wire) { return geometry.visit(wire, wire, nullptr, {}, {}, fit); })
           || std::ranges::any_of(cuts, [&](const auto& c) {
                return geometry.visit(c.lower, c.upper, &c, {}, {}, fit)
                       || (std::ranges::find(wires, c.lower) != wires.end() && geometry.visit(c.upper, c.lower, &c, {}, {}, fit));
              });
  };
  using O = ph::Orientation;
  for (auto orientation : {O::N, O::FS, O::FN, O::S, O::W, O::E, O::FW, O::FE}) {
    if (!ph::orientation_allowed(macro, orientation)) {
      continue;
    }
    Ann_place pose;
    pose.orientation = orientation;
    if (std::ranges::all_of(pins, [&](const auto* pin) {
          for (size_t port = 0; port < pin->access_count(); ++port) {
            if (!reachable(Row_pin_port(tech, rules, macro, *pin, port, pose, tech.dbu))) {
              return false;
            }
          }
          return true;
        })) {
      return true;
    }
  }
  return false;
}
}  // namespace livehd::routing
