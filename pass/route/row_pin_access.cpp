// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>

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
  if (const auto* table = rules.plain_parallel(); table && !table->spacing.empty() && !table->spacing.front().empty()) {
    ordinary = std::max(ordinary, table->spacing.front().front());
  }
  return ph::rule_dbu(ordinary, dbu);
}
}  // namespace

Row_pin_port::Row_pin_port(const ph::Technology& t, const ph::Signal_metal_rules& metal_rules, const ph::Macro& macro, const ph::Pin& pin, size_t port,
                           const Ann_place& pose, int64_t units)
    : tech(t), rules(metal_rules), dbu(units) {
  const auto placed = [&](const Rect& r) {
    const auto p = ph::placed_rect(macro, pose, dbu, r);
    return Rect{std::round(p.xl), std::round(p.yl), std::round(p.xh), std::round(p.yh)};
  };
  footprint = placed({-macro.origin_x, -macro.origin_y, macro.width - macro.origin_x, macro.height - macro.origin_y});
  for (const auto& s : pin.access_shapes(port)) {
    const auto rect = placed(s.rect);
    if (!rect.empty()) {
      metal[s.layer].push_back(rect);
    }
  }
  std::map<std::string, std::vector<ph::Shape>> owned;
  const auto block = [&](const ph::Shape& s, const ph::Obstruction_rule& rule) { owned[s.layer].push_back({s.layer, placed(s.rect), rule}); };
  const auto end_owner = [&] {
    for (auto& [layer, shapes] : owned) {
      obstacles[layer].push_back(std::move(shapes));
    }
    owned.clear();
  };
  for (const auto& s : macro.obstructions) {
    block(s, ph::effective_obs_rule(t, s));
  }
  end_owner();
  for (const auto& [name, other] : macro.pins) {
    if (&other != &pin) {
      for (const auto& s : other.shapes) {
        block(s, s.obstruction_rule);
      }
      end_owner();
    }
  }
}

bool Row_pin_port::visit(const std::string& pin_layer, const std::string& wire_layer, const Tech_cut* via, std::span<const int> tracks,
                         std::span<const int> stops, const std::function<bool(int, int)>& visitor, Pin_refusal* refusal, bool extend) const {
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
    if (!via) {
      add_edges(r, {}, 0);
    }
  }
  struct Keepout {
    const ph::Shape& obstacle;
    std::span<const ph::Shape> outline;  // all metal of its owner: a side it shares with another rectangle is no edge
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
    for (const auto& owned : it->second) {
      for (const auto& s : owned) {
        const double clearance = s.obstruction_rule.has_spacing() ? s.obstruction_rule.spacing_dbu(dbu) : gap;
        const double search = std::max(clearance, double(radius.value_or(0)));
        if (extent.farther_than(s.rect, search)) {
          continue;
        }
        keepouts.push_back({s, owned, pad, clearance, radius.has_value()});
        if (radius && search != clearance) {
          add_edges(s.rect, pad, search);
        }
        add_edges(s.rect, pad, clearance);
      }
    }
  };
  keep_clear(pin_layer, landing, spacing(tech, pin_layer, dbu));
  if (via) {
    keep_clear(wire_layer, lower ? via->upper_pad : via->lower_pad, spacing(tech, wire_layer, dbu));
    keep_clear(via->name, {-double(via->hx), -double(via->hy), double(via->hx), double(via->hy)}, std::max(double(via->space), spacing(tech, via->name, dbu)));
  }
  enum Stage { cross = 1, fit, clear, enclose, connect };
  const auto refuse = [&](Stage stage) {
    if (refusal && refusal->rank < stage) {
      const auto what = via ? via->via : "a wire on " + wire_layer;
      refusal->rank = stage;
      refusal->why = stage == cross     ? "no " + wire_layer + " track crosses it"
                     : stage == fit     ? (via ? "the " + pin_layer + " landing of " + what : what) + " does not fit on the metal of the pin"
                     : stage == clear   ? what + " is too close to other metal of the cell"
                     : stage == enclose ? via->name + " asks more " + pin_layer + " around its cut than the pin has"
                                        : pin_layer + " and " + wire_layer + " ask for another via, or for more cuts, than " + what;
      if (stage != cross && !tracks.empty()) {
        refusal->why += " on any " + wire_layer + " track";
      }
    }
    return false;
  };
  // A via's own metal can continue the end of a single bar on a routed layer. Search
  // only centres with the whole cut on the pin, keeping the full pad across the bar.
  Rect fit_pad = landing;
  const bool pin_horizontal = tech.layers.at(pin_layer).direction == "HORIZONTAL";
  if (extend && via && shapes.size() == 1) {
    if (pin_horizontal) {
      fit_pad.xl = -via->hx;
      fit_pad.xh = via->hx;
    } else {
      fit_pad.yl = -via->hy;
      fit_pad.yh = via->hy;
    }
  }
  const Rect centers = via ? Rect{bounds.xl - fit_pad.xl, bounds.yl - fit_pad.yl, bounds.xh - fit_pad.xh, bounds.yh - fit_pad.yh} : bounds;
  if (centers.xl > centers.xh || centers.yl > centers.yh) {
    return refuse(fit);
  }
  if (std::ranges::any_of(keepouts, [&](const auto& k) { return k.obstacle.rect.contains(centers); })) {
    return refuse(clear);
  }
  // Qualifying enclosures depend on the metal width at the cut. The pin can supply metal beyond the via's own pad.
  const auto* cut_rule = via ? &tech.cut_layers.at(via->name) : nullptr;
  const bool enclosure = via && (ph::has_enclosure_rules(*cut_rule) || tech.layers.at(pin_layer).rules.has_landing_rules() || layer.rules.has_landing_rules());
  std::vector<Rect> beside;  // other metal of the cell on the pin layer
  bool end_overhang_only = false;
  if (enclosure) {
    const auto& pad = lower ? via->upper_pad : via->lower_pad;
    std::vector<Rect> wire_metal{pad};
    // The stack can meet an enclosure by running the wire past the pad.
    if (const double reach = lower ? via->upper_reach : via->lower_reach; reach > 0) {
      const double end = std::ceil(reach / grid) * grid;
      wire_metal.push_back(h ? Rect{-end, -half, end, half} : Rect{-half, -end, half, end});
      keep_clear(wire_layer, wire_metal.back(), spacing(tech, wire_layer, dbu));
    }
    if (!(lower ? via->upper_wire_fits : via->lower_wire_fits) && !via->enclosed(tech, dbu, lower, wire_metal, 0, 0)) {
      return refuse(enclose);
    }
    if (const auto it = obstacles.find(pin_layer); it != obstacles.end()) {
      for (const auto& owned : it->second) {
        std::ranges::transform(owned, std::back_inserter(beside), &ph::Shape::rect);
      }
    }
  }
  const auto xs = coordinates(centers.xl, centers.xh, edges[0], grid, h ? stops : tracks, !h);
  const auto ys = coordinates(centers.yl, centers.yh, edges[1], grid, h ? tracks : stops, h);
  if ((h ? ys : xs).empty()) {
    return refuse(tracks.empty() ? fit : cross);
  }
  const auto eligible = [&](int x, int y) {
    if (x % grid || y % grid) {
      return false;
    }
    const Rect patch = landing.translated(x, y);
    // The wire centerline can enter a pin narrower than a routing wire.
    if (!via && !std::ranges::any_of(shapes, [&](const auto& r) { return r.contains({double(x), double(y), double(x), double(y)}); })) {
      return refuse(fit);
    }
    const bool covered = ph::rect_union_covers(patch, shapes);
    const bool longer = via && !covered;
    if (longer) {
      const auto gap = rules.clearance(pin_layer);
      const bool flush = pin_horizontal ? patch.yl == bounds.yl && patch.yh == bounds.yh : patch.xl == bounds.xl && patch.xh == bounds.xh;
      const Rect joined = bounds.hull(patch);
      if (!extend || shapes.size() != 1 || !flush || !gap || !footprint.contains(joined.expanded(*gap)) || !rules.pin_landing({pin_layer, joined}).legal) {
        return refuse(fit);
      }
    }
    // Metal inside the pin adds no line end and no corner: the cell is as its library has it.
    const auto conflict = [&](const Keepout& k, const Rect& occupied, bool existing) {
      return ph::spacing_conflict(occupied, k.obstacle.rect, k.gap, tech.clearance_measure)
             || (k.modeled && !existing && !rules.spacing_with_union({k.obstacle.layer, occupied}, k.obstacle, {}, k.outline).legal);
    };
    if (std::ranges::any_of(keepouts, [&](const auto& k) {
          const bool on_pin = k.obstacle.layer == pin_layer;
          return conflict(k, on_pin && longer ? bounds.hull(patch) : k.pad.translated(x, y), on_pin && covered);
        })) {
      return refuse(clear);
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
        return refuse(clear);
      }
    }
    if (via) {
      if (enclosure && !via->enclosed(tech, dbu, !lower, shapes, x, y, beside, end_overhang_only)) {
        return refuse(enclose);
      }
      const double pin_width = ph::pin_width_through(shapes, pin_horizontal, x, y) / dbu;
      const double lw = lower ? pin_width : layer.width, uw = lower ? layer.width : pin_width;
      if (!ph::mapped_via(tech, via->name, lw, uw, false, via->via).value_or(tech.vias.at(via->via).is_default)
          || ph::minimum_cuts(tech, via->lower, via->upper, lw, uw, via->cut_class) > via->cuts) {
        return refuse(connect);
      }
    }
    return true;
  };
  bool found = false;
  const auto visit_legal = [&](int x, int y) {
    const bool legal = eligible(x, y);
    found = found || legal;
    return legal && visitor(x, y);
  };
  const auto search = [&] {
    for (int x : xs) {
      for (int y : ys) {
        if (visit_legal(x, y)) {
          return true;
        }
      }
    }
    // Width-dependent and diagonal clearances can leave a legal center between rectangle events. Search
    // the remaining manufacturing grid before declaring a pin inaccessible. Placed tracks fix one axis.
    if (found || xs.empty() || ys.empty() || !(enclosure || !keepouts.empty() || (via && tech.width_via_rules.contains(via->name)))) {
      return false;
    }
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
    return std::ranges::any_of(shapes, [&](const auto& r) {
      const Rect window = r.intersection(centers);
      return window.xl <= window.xh && window.yl <= window.yh
             && sweep(window.xl, window.xh, !h, [&](int x) { return sweep(window.yl, window.yh, h, [&](int y) { return visit_legal(x, y); }); });
    });
  };
  if (search()) {
    return true;
  }
  // The pins of a library are as wide as they are. When none has the side overhang of an EOL enclosure, that overhang is
  // waived like the one of a wire of default width.
  if (!found && enclosure && ph::has_eol_side_enclosure(*cut_rule, dbu)) {
    end_overhang_only = true;
    return search();
  }
  return false;
}

std::string Row_pin_access::refusal(const ph::Macro& macro, std::span<const std::string_view> names) const {
  std::vector<std::pair<std::string_view, const ph::Pin*>> pins;
  for (auto name : names) {
    const auto it = macro.pins.find(std::string(name));
    if (it == macro.pins.end()) {
      return "it has no pin " + std::string(name);
    }
    if (!it->second.shapes.empty()) {
      pins.emplace_back(name, &it->second);
    }
  }
  // Logical-only library views have no physical pin restrictions to apply.
  if (pins.empty() || tech.routing_layers.empty()) {
    return {};
  }
  // A replacement row cell gets exactly its LEF site footprint. An
  // accessible port does not make it safe to put signal metal in the
  // neighboring cell's sites. Check every port, even optional ones.
  if (macro.klass.starts_with("CORE") && macro.width > 0 && macro.height > 0) {
    const auto dbu = [&](double x) { return std::llround(x * tech.dbu); };
    for (const auto& [name, pin] : pins) {
      if (pin->use == "POWER" || pin->use == "GROUND") {
        continue;
      }
      for (const auto& shape : pin->shapes) {
        if (!std::ranges::contains(tech.routing_layers, shape.layer)) {
          continue;
        }
        const auto r = shape.rect.translated(macro.origin_x, macro.origin_y);
        if (dbu(r.xl) < 0 || dbu(r.yl) < 0 || dbu(r.xh) > dbu(macro.width) || dbu(r.yh) > dbu(macro.height)) {
          return std::string(name) + " extends beyond the cell footprint on " + shape.layer;
        }
      }
      // An automatically inserted row master has no reserved track
      // phase. A port confined to metal coarser than its footprint
      // can miss every track. With an actual lattice, use it below.
      for (size_t port = 0; !on_tracks && port < pin->access_count(); ++port) {
        const auto shapes = pin->access_shapes(port);
        bool coarse = false;
        for (const auto& sh : shapes) {
          if (!std::ranges::contains(tech.routing_layers, sh.layer)) {
            continue;
          }
          const auto& layer = tech.layers.at(sh.layer);
          coarse = layer.direction == "HORIZONTAL" ? dbu(layer.pitch_y) > dbu(macro.height) : dbu(layer.pitch_x) > dbu(macro.width);
          if (!coarse) {
            break;
          }
        }
        if (coarse) {
          return std::string(name) + " has no landing within one routing pitch of the cell footprint";
        }
      }
    }
  }
  // The wires on horizontal layers depend on the row of the cell, those on vertical layers on its site.
  const auto reachable = [&](const Row_pin_port& geometry, const Tracks_seen& seen, bool horizontal, Pin_refusal& why) {
    const auto visit = [&](const std::string& from, const std::string& wire, const Tech_cut* via) {
      if ((tech.layers.at(wire).direction == "HORIZONTAL") != horizontal) {
        return false;
      }
      const auto tracks = positions(seen, wire, (horizontal ? macro.height : macro.width) * double(tech.dbu));
      const bool extend = via && !tracks.empty() && std::ranges::contains(wires, from);
      return (!tracks.empty() || !seen.contains(wire)) && geometry.visit(from, wire, via, tracks, {}, [](int, int) { return true; }, &why, extend);
    };
    return std::ranges::any_of(wires, [&](const auto& wire) { return visit(wire, wire, nullptr); }) || std::ranges::any_of(cuts, [&](const auto& c) {
             return visit(c.lower, c.upper, &c) || (std::ranges::find(wires, c.lower) != wires.end() && visit(c.upper, c.lower, &c));
           });
  };
  std::string closest = "no orientation of the cell is allowed";
  int rank = -1;
  using O = ph::Orientation;
  const std::vector<Tracks_seen> anywhere(1);
  for (auto orientation : {O::N, O::FS, O::FN, O::S, O::W, O::E, O::FW, O::FE}) {
    const bool flipped = orientation == O::FS || orientation == O::S;
    if (!ph::orientation_allowed(macro, orientation) || (on_tracks && !flipped && orientation != O::N && orientation != O::FN)) {
      continue;
    }
    Ann_place pose;
    pose.orientation = orientation;
    struct Port {
      std::string_view name;
      Row_pin_port geometry;
      std::array<std::vector<int>, 2> reached;  // by site and by row: 0 not known, 1 yes, -1 no
      Pin_refusal why;
    };
    const std::array<const std::vector<Tracks_seen>*, 2> views{on_tracks ? &sites : &anywhere, on_tracks ? (flipped ? &flipped_rows : &rows) : &anywhere};
    std::vector<Port> ports;
    for (const auto& [name, pin] : pins) {
      for (size_t port = 0; port < pin->access_count(); ++port) {
        ports.push_back({
            name, Row_pin_port(tech, rules, macro, *pin, port, pose, tech.dbu), {std::vector<int>(views[0]->size()), std::vector<int>(views[1]->size())},
                    {}
        });
        if (!blocked.empty()) {
          ports.back().why.why += ", as " + blocked;
        }
      }
    }
    for (size_t row = 0; row < views[1]->size(); ++row) {
      for (size_t site = 0; site < views[0]->size(); ++site) {
        const auto refused = std::ranges::find_if_not(ports, [&](Port& port) {
          return std::ranges::any_of(
              std::array{
                  std::pair{1,  row},
                  std::pair{0, site}
          },
              [&](const auto& at) {
                auto& known = port.reached[at.first][at.second];
                if (known == 0) {
                  known = reachable(port.geometry, (*views[at.first])[at.second], at.first == 1, port.why) ? 1 : -1;
                }
                return known > 0;
              });
        });
        if (refused == ports.end()) {
          return {};
        }
        if (refused->why.rank > rank) {
          rank = refused->why.rank;
          closest = "pin " + std::string(refused->name) + ": " + refused->why.why;
        }
      }
    }
  }
  return closest;
}
}  // namespace livehd::routing
