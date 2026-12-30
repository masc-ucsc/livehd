// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "routed_rc.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <tuple>

#include "inou/lefdef/index_union_find.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "inou/lefdef/routing_geometry.hpp"

namespace livehd::placement {
namespace ph = physical;
namespace {
using Point = std::tuple<std::string, int64_t, int64_t>;
struct Segment {
  std::string layer;
  bool horizontal;
  int64_t cross, lo, hi;
  double width;
};
bool on(const Point& p, const Segment& s) {
  const auto& [layer, x, y] = p;
  return layer == s.layer && (s.horizontal ? y : x) == s.cross && (s.horizontal ? x : y) >= s.lo && (s.horizontal ? x : y) <= s.hi;
}
Point at(const Segment& s, int64_t along) { return {s.layer, s.horizontal ? along : s.cross, s.horizontal ? s.cross : along}; }
// An integer DBU landing strictly inside the pin, even if both wire ends are outside it.
std::optional<int64_t> landing(bool horizontal, int64_t cross, int64_t lo, int64_t hi, const ph::Rect& r) {
  if (cross <= (horizontal ? r.yl : r.xl) || cross >= (horizontal ? r.yh : r.xh)) {
    return std::nullopt;
  }
  lo = std::max(lo, static_cast<int64_t>(std::floor(horizontal ? r.xl : r.yl)) + 1);
  hi = std::min(hi, static_cast<int64_t>(std::ceil(horizontal ? r.xh : r.yh)) - 1);
  if (lo > hi) {
    return std::nullopt;
  }
  return (lo + hi) / 2;
}
ph::Rect metal(const Segment& s) {
  return s.horizontal ? ph::Rect{double(s.lo), s.cross - s.width / 2, double(s.hi), s.cross + s.width / 2}
                      : ph::Rect{s.cross - s.width / 2, double(s.lo), s.cross + s.width / 2, double(s.hi)};
}
// The placed metal of one endpoint on `layer`, in DBU: a cell pin's shapes or a DEF PIN's terminal shapes.
std::vector<ph::Rect> endpoint_rects(const ph::Technology& tech, const ph::Floorplan& fp, const ph::Route_components& cells, const ph::Connection& endpoint,
                                     const std::string& layer) {
  std::vector<ph::Rect> out;
  if (endpoint.instance == "PIN") {
    for (const auto& t : fp.terminals) {
      if (t.name == endpoint.pin.str()) {
        for (const auto& s : t.shapes) {
          if (s.layer == layer) {
            out.push_back(ph::orient_rect(s.rect, 0, 0, t.orientation).translated(t.x, t.y));
          }
        }
      }
    }
    return out;
  }
  const auto found = cells.find(endpoint.instance);
  if (found == cells.end()) {
    throw std::invalid_argument("routed RC endpoint is not a placed cell");
  }
  const auto& c = *found->second;
  const auto& m = tech.macros.at(c.macro);
  for (const auto& s : m.pins.at(endpoint.pin).shapes) {
    if (s.layer == layer) {
      out.push_back(ph::placed_rect(m, c.place, fp.dbu, s.rect));
    }
  }
  return out;
}
struct Via {
  Point a, b;
  double resistance;
  std::vector<ph::Shape> pads;
};
// The metal that a net draws: its wires and patches, and each via once. The vias have no resistance without an `rc`.
struct Drawn {
  std::vector<Segment> segments;
  std::vector<Via> vias;
  bool variable_width = false;
};
Drawn draw(const ph::Technology& tech, const ph::Floorplan& fp, const ph::Net& net, const Route_technology_rc* rc) {
  Drawn out;
  auto& [segments, vias, variable_width] = out;
  variable_width = fp.snapshot_ndr.net_rules.contains(net.name.str());
  std::set<std::tuple<std::string, int64_t, int64_t, ph::Orientation>> seen_vias;
  for (const auto& wire : net.wires) {
    for (const auto& path : wire.paths) {
      variable_width |= !path.taper_rule.empty();
      std::optional<ph::Route_point> previous;
      auto layer = path.layer;
      for (const auto& step : path.steps) {
        const auto* p = std::get_if<ph::Route_point>(&step);
        if (!previous) {
          previous = *p;
          continue;
        }
        if (p) {
          ph::Net piece;
          piece.name = net.name;
          piece.wires.push_back({wire.type, {path.with_steps(layer, {*previous, *p})}});
          const auto shapes = ph::route_geometry(tech, fp, piece);
          const auto& r = shapes.at(0).rect;
          const bool h = previous->y == p->y;
          segments.push_back({layer, h, h ? p->y : p->x, std::llround(h ? r.xl : r.yl), std::llround(h ? r.xh : r.yh), h ? r.yh - r.yl : r.xh - r.xl});
          previous = *p;
        } else if (std::holds_alternative<ph::Route_rect>(step)) {
          variable_width = true;
          ph::Net piece;
          piece.name = net.name;
          piece.wires.push_back({wire.type, {{layer, {}, {}, {*previous, step}}}});
          const auto shapes = ph::route_geometry(tech, fp, piece);
          const auto& r = shapes.at(0).rect;
          const auto& direction = tech.layers.at(layer).direction;
          if (direction != "HORIZONTAL" && direction != "VERTICAL") {
            throw std::invalid_argument("routed RC patch requires a preferred layer direction");
          }
          const bool h = direction == "HORIZONTAL";
          const double center = h ? (r.yl + r.yh) / 2 : (r.xl + r.xh) / 2;
          segments.push_back({layer, h, std::llround(center), std::llround(h ? r.xl : r.yl), std::llround(h ? r.xh : r.yh), h ? r.yh - r.yl : r.xh - r.xl});
        } else {
          const auto& v = std::get<ph::Route_via>(step);
          const auto shapes = ph::via_geometry(tech, fp, v);
          std::set<std::string> metals;
          std::string cut;
          for (const auto& s : shapes) {
            if (tech.layers.contains(s.layer)) {
              metals.insert(s.layer);
            } else {
              if (!cut.empty()) {
                throw std::invalid_argument("multi-cut routed RC unsupported");
              }
              cut = s.layer;
            }
          }
          if (shapes.size() != 3 || cut.empty() || metals.size() != 2 || !metals.erase(layer)) {
            throw std::invalid_argument("unsupported routed RC via");
          }
          const auto other = *metals.begin();
          const double resistance = rc ? rc->via_resistance(tech, cut, v.name).value_or(-1) : 0;
          if (!std::isfinite(resistance) || resistance < 0) {
            throw std::invalid_argument("missing routed via resistance: " + v.name);
          }
          if (seen_vias.emplace(v.name, previous->x, previous->y, v.orientation).second) {
            vias.push_back({
                {layer, previous->x, previous->y},
                {other, previous->x, previous->y},
                resistance, {}
            });
            for (const auto& pad : shapes) {
              if (tech.layers.contains(pad.layer)) {
                vias.back().pads.push_back({pad.layer, pad.rect.translated(previous->x, previous->y)});
              }
            }
          }
          layer = other;
        }
      }
    }
  }
  return out;
}
// The covered length of [lo, hi] by the spans of other nets on one line.
int64_t covered(const Route_tracks::Line& line, int64_t lo, int64_t hi, uint32_t own) {
  auto it = std::lower_bound(line.spans.begin(), line.spans.end(), lo - line.longest, [](const auto& s, int64_t v) { return std::get<0>(s) < v; });
  int64_t total = 0, at = lo;
  for (; it != line.spans.end() && std::get<0>(*it) < hi; ++it) {
    const auto [a, b, n] = *it;
    if (n == own || b <= at) {
      continue;
    }
    total += std::min(b, hi) - std::max(a, at);
    at = std::min(b, hi);
  }
  return total;
}
}  // namespace
Route_tracks route_tracks(const ph::Technology& tech, const ph::Floorplan& fp) {
  auto out = route_track_steps(fp);
  std::map<std::string, std::pair<std::string, std::string>> via_metals;
  const auto metals_of = [&](const ph::Route_via& v) -> const std::pair<std::string, std::string>* {
    auto found = via_metals.find(v.name);
    if (found == via_metals.end()) {
      std::vector<std::string> metals;
      try {
        for (const auto& s : ph::via_geometry(tech, fp, v)) {
          if (tech.layers.contains(s.layer) && std::ranges::find(metals, s.layer) == metals.end()) {
            metals.push_back(s.layer);
          }
        }
      } catch (const std::exception&) {
        metals.clear();
      }
      found = via_metals.emplace(v.name, metals.size() == 2 ? std::pair{metals[0], metals[1]} : std::pair<std::string, std::string>{}).first;
    }
    return found->second.first.empty() ? nullptr : &found->second;
  };
  for (size_t ni = 0; ni < fp.nets.size(); ++ni) {
    for (const auto& wire : fp.nets[ni].wires) {
      for (const auto& path : wire.paths) {
        std::optional<ph::Route_point> previous;
        auto layer = path.layer;
        for (const auto& step : path.steps) {
          if (const auto* p = std::get_if<ph::Route_point>(&step)) {
            if (previous && (previous->x == p->x) != (previous->y == p->y)) {
              const bool h = previous->y == p->y;
              const auto lo = h ? std::min(previous->x, p->x) : std::min(previous->y, p->y);
              const auto hi = h ? std::max(previous->x, p->x) : std::max(previous->y, p->y);
              auto& ln = out.lines[{layer, h, h ? p->y : p->x}];
              ln.spans.emplace_back(lo, hi, uint32_t(ni));
              ln.longest = std::max(ln.longest, hi - lo);
            }
            previous = *p;
          } else if (const auto* v = std::get_if<ph::Route_via>(&step)) {
            if (const auto* m = metals_of(*v)) {
              layer = m->first == layer ? m->second : m->first;
            }
          }
        }
      }
    }
  }
  for (auto& [key, line] : out.lines) {
    std::ranges::sort(line.spans);
  }
  return out;
}
Route_tracks route_track_steps(const ph::Floorplan& fp) {
  Route_tracks out;
  std::map<std::pair<std::string, bool>, std::vector<int64_t>> coords;
  for (const auto& t : fp.tracks) {
    if (!t.supported() || (t.axis != "X" && t.axis != "Y")) {
      continue;
    }
    auto& c = coords[{t.layer, t.axis == "Y"}];
    for (int64_t i = 0; i < t.count; ++i) {
      c.push_back(t.start + i * t.step);
    }
  }
  for (auto& [key, c] : coords) {
    std::ranges::sort(c);
    int64_t gap = std::numeric_limits<int64_t>::max();
    for (size_t i = 1; i < c.size(); ++i) {
      if (c[i] > c[i - 1]) {
        gap = std::min(gap, c[i] - c[i - 1]);
      }
    }
    if (gap != std::numeric_limits<int64_t>::max()) {
      out.step[key] = gap;
    }
  }
  return out;
}
int64_t Route_tracks::adjacent(const ph::Technology& tech, int64_t dbu, const std::string& layer, bool horizontal) const {
  if (const auto s = step.find({layer, horizontal}); s != step.end()) {
    return s->second;
  }
  const auto l = tech.layers.find(layer);
  return l == tech.layers.end() ? 0 : std::llround((horizontal ? l->second.pitch_y : l->second.pitch_x) * double(dbu));
}
std::vector<Route_coupling> route_couplings(const ph::Technology& tech, const ph::Floorplan& fp, const Route_tracks& tracks, const Wire_coupling& profile) {
  using Span = std::tuple<int64_t, int64_t, uint32_t>;  // lo, hi, net
  struct Merged {
    std::vector<Span> spans;  // per net unioned, sorted by low end
    int64_t longest = 0;
  };
  // Only the lines of characterized layers with a coupling part: each net's spans unioned.
  std::map<std::tuple<std::string, bool, int64_t>, Merged> lines;
  for (const auto& [key, line] : tracks.lines) {
    const auto k = profile.coupling_ff_um.find(std::get<0>(key));
    if (k == profile.coupling_ff_um.end() || !(k->second.second > 0)) {
      continue;
    }
    std::vector<std::tuple<uint32_t, int64_t, int64_t>> by_net;
    by_net.reserve(line.spans.size());
    for (const auto& [lo, hi, n] : line.spans) {
      by_net.emplace_back(n, lo, hi);
    }
    std::ranges::sort(by_net);
    auto& m = lines[key];
    for (const auto& [n, lo, hi] : by_net) {
      if (!m.spans.empty() && std::get<2>(m.spans.back()) == n && lo <= std::get<1>(m.spans.back())) {
        std::get<1>(m.spans.back()) = std::max(std::get<1>(m.spans.back()), hi);
      } else {
        m.spans.emplace_back(lo, hi, n);
      }
    }
    std::ranges::sort(m.spans);
    for (const auto& [lo, hi, n] : m.spans) {
      m.longest = std::max(m.longest, hi - lo);
    }
  }
  std::map<std::pair<uint32_t, uint32_t>, double> pairs;
  for (const auto& [key, line] : lines) {
    const auto& [layer, horizontal, cross] = key;
    const auto l = tech.layers.find(layer);
    if (l == tech.layers.end()) {
      continue;
    }
    const int64_t pitch = tracks.adjacent(tech, fp.dbu, layer, horizontal);
    if (pitch <= 0) {
      continue;
    }
    const auto next = lines.find({layer, horizontal, cross + pitch});  // each adjacent pair of lines once
    if (next == lines.end()) {
      continue;
    }
    const double ff_per_dbu = profile.coupling_ff_um.at(layer).second / fp.dbu;
    const auto& other = next->second;
    for (const auto& [alo, ahi, an] : line.spans) {
      auto it = std::lower_bound(other.spans.begin(), other.spans.end(), alo - other.longest, [](const Span& s, int64_t v) { return std::get<0>(s) < v; });
      for (; it != other.spans.end() && std::get<0>(*it) < ahi; ++it) {
        const auto& [blo, bhi, bn] = *it;
        const int64_t overlap = std::min(ahi, bhi) - std::max(alo, blo);
        if (bn != an && overlap > 0) {
          pairs[{std::min(an, bn), std::max(an, bn)}] += ff_per_dbu * double(overlap);
        }
      }
    }
  }
  std::vector<Route_coupling> out;
  out.reserve(pairs.size());
  for (const auto& [ab, cap] : pairs) {
    out.push_back({ab.first, ab.second, cap});
  }
  return out;
}
ph::Rc_net routed_rc(const ph::Technology& tech, const ph::Floorplan& fp, const ph::Net& net, const std::string& driver, const std::vector<Route_rc_pin>& pins,
                     const Route_technology_rc& rc, const ph::Route_components* components, size_t* loops_broken, const Route_tracks* tracks,
                     Route_geometry* geometry) {
  if (geometry) {
    geometry->spans.clear();
    geometry->parallel.clear();
    geometry->exposed_pads.clear();
  }
  std::optional<ph::Route_components> local;
  if (!components) {
    local.emplace(fp);
    components = &*local;
  }
  if (!components->matches(fp)) {
    throw std::invalid_argument("component index does not match RC floorplan");
  }
  auto connected = ph::check_route_connectivity(tech, fp, net, components);
  std::optional<ph::Net> bare;
  if (connected.components > 1) {
    // Some routers leave patches that touch no other metal of their net. A net that is whole without any patch is not open,
    // and the patches of the others hardly count.
    bare.emplace(net);
    for (auto& wire : bare->wires.edit()) {
      for (auto& path : wire.paths) {
        std::erase_if(path.steps, [](const auto& step) { return std::holds_alternative<ph::Route_rect>(step); });
      }
    }
    connected = ph::check_route_connectivity(tech, fp, *bare, components);
  }
  if (!connected.connected) {
    throw std::invalid_argument("routed RC connectivity: " + connected.reason);
  }
  if (pins.size() != net.connections.size()) {
    throw std::invalid_argument("routed RC missing pin bindings");
  }
  std::map<std::string, const ph::Connection*> endpoints;
  for (const auto& p : net.connections) {
    if (!endpoints.emplace(ph::connection_label(p), &p).second) {
      throw std::invalid_argument("duplicate routed endpoint");
    }
  }
  auto [segments, vias, variable_width] = draw(tech, fp, bare ? *bare : net, &rc);
  // Whether the drawn metal at an access reaches the pin. The point itself may be beside it.
  const auto reaches = [&](const Point& at, const ph::Rect& r) {
    return std::ranges::any_of(segments, [&](const Segment& s) { return on(at, s) && metal(s).touches(r); }) || std::ranges::any_of(vias, [&](const Via& v) {
             return (v.a == at || v.b == at)
                    && std::ranges::any_of(v.pads, [&](const ph::Shape& p) { return p.layer == std::get<0>(at) && p.rect.touches(r); });
           });
  };
  std::set<std::string> labels;
  std::vector<std::pair<Point, ph::Rect>> terminals;
  std::vector<ph::Shape> cell_metal;  // of the pins, on their access layers
  for (const auto& p : pins) {
    const auto e = endpoints.find(p.pin);
    if (e == endpoints.end() || !labels.insert(p.pin).second) {
      throw std::invalid_argument("invalid routed RC pin label");
    }
    bool contains = false;
    for (const auto& r : endpoint_rects(tech, fp, *components, *e->second, p.layer)) {
      if (e->second->instance != "PIN") {
        cell_metal.push_back({p.layer, r});
      }
      if ((p.x > r.xl && p.x < r.xh && p.y > r.yl && p.y < r.yh) || reaches({p.layer, p.x, p.y}, r)) {
        contains = true;
        if (e->second->instance == "PIN") {
          terminals.emplace_back(Point{p.layer, p.x, p.y}, r);
        }
      }
    }
    if (!contains) {
      throw std::invalid_argument("routed RC access is outside its physical pin");
    }
  }
  if (!labels.contains(driver)) {
    throw std::invalid_argument("routed RC driver is not an endpoint");
  }
  std::vector<Segment> merged;
  if (!variable_width) {
    // Keep the ordinary-width hot path allocation-light.
    std::sort(segments.begin(), segments.end(), [](const auto& a, const auto& b) {
      return std::tie(a.layer, a.horizontal, a.cross, a.lo, a.hi) < std::tie(b.layer, b.horizontal, b.cross, b.lo, b.hi);
    });
    for (const auto& s : segments) {
      if (!merged.empty()) {
        auto& last = merged.back();
        if (std::tie(last.layer, last.horizontal, last.cross) == std::tie(s.layer, s.horizontal, s.cross) && s.lo <= last.hi) {
          last.hi = std::max(last.hi, s.hi);
          continue;
        }
      }
      merged.push_back(s);
    }
  } else {
    // Union collinear rectangles, splitting at width transitions. A patch
    // overlapping a wire contributes only its additional physical metal.
    using Line = std::tuple<std::string, bool, int64_t>;
    using Event = std::pair<double, bool>;  // width, starts
    std::map<Line, std::map<int64_t, std::vector<Event>>> lines;
    for (const auto& s : segments) {
      auto& events = lines[{s.layer, s.horizontal, s.cross}];
      events[s.lo].emplace_back(s.width, true);
      events[s.hi].emplace_back(s.width, false);
    }
    for (const auto& [line, events] : lines) {
      const auto& [layer, horizontal, cross] = line;
      std::multiset<double> active;
      std::optional<int64_t> previous;
      for (const auto& [position, changes] : events) {
        if (previous && !active.empty()) {
          const double width = *active.rbegin();
          if (!merged.empty() && merged.back().layer == layer && merged.back().horizontal == horizontal && merged.back().cross == cross
              && merged.back().hi == *previous && merged.back().width == width) {
            merged.back().hi = position;
          } else {
            merged.push_back({layer, horizontal, cross, *previous, position, width});
          }
        }
        for (const auto& [width, starts] : changes) {
          if (starts) {
            active.insert(width);
          } else {
            const auto found = active.find(width);
            if (found == active.end()) {
              throw std::invalid_argument("invalid routed metal interval");
            }
            active.erase(found);
          }
        }
        previous = position;
      }
    }
  }
  std::map<Point, unsigned> points;
  for (const auto& s : merged) {
    points.emplace(at(s, s.lo), 0);
    points.emplace(at(s, s.hi), 0);
  }
  for (const auto& v : vias) {
    points.emplace(v.a, 0);
    points.emplace(v.b, 0);
  }
  for (const auto& p : pins) {
    points.emplace(Point{p.layer, p.x, p.y}, 0);
  }
  // A DEF terminal can span several tracks. Split a crossing wire at
  // its contact with the same rectangle as the router's access. This
  // preserves the resistance on both sides of an interior contact.
  std::vector<std::pair<Point, Point>> terminal_contacts;
  for (const auto& [access, rect] : terminals) {
    bool landed = false;
    for (const auto& s : merged) {
      if (on(access, s)) {
        landed = true;
      } else if (s.layer == std::get<0>(access)) {
        if (auto tap = landing(s.horizontal, s.cross, s.lo, s.hi, rect)) {
          terminal_contacts.emplace_back(access, at(s, *tap));
          points.emplace(terminal_contacts.back().second, 0);
        }
      }
    }
    for (const auto& via : vias) {
      for (const auto* tap : {&via.a, &via.b}) {
        const auto& [layer, x, y] = *tap;
        if (*tap == access) {
          landed = true;
        } else if (layer == std::get<0>(access) && x > rect.xl && x < rect.xh && y > rect.yl && y < rect.yh) {
          terminal_contacts.emplace_back(access, *tap);
        }
      }
    }
    if (!landed) {
      throw std::invalid_argument("routed RC terminal access is off the routed metal");
    }
  }
  // Wires that touch, but not on their centerlines: metal of the distance between the two nearest points joins them.
  struct Contact {
    Point a, b;
    double length_um;
  };
  std::vector<Contact> side_contacts;
  for (size_t i = 0; i < merged.size(); ++i) {
    for (size_t j = 0; j < i; ++j) {
      const auto& a = merged[i];
      const auto& b = merged[j];
      if (a.layer != b.layer) {
        continue;
      }
      const bool contact = metal(a).touches(metal(b));
      Point cross{a.layer, a.horizontal ? b.cross : a.cross, a.horizontal ? a.cross : b.cross};
      if (a.horizontal != b.horizontal && on(cross, a) && on(cross, b)) {
        points.emplace(cross, 0);
      } else if (contact && (a.horizontal != b.horizontal || a.cross != b.cross)) {
        // The middle of the common length of two parallel wires.
        const auto middle = (std::max(a.lo, b.lo) + std::min(a.hi, b.hi)) / 2;
        const bool parallel = a.horizontal == b.horizontal;
        const auto on_a = std::clamp(parallel ? middle : b.cross, a.lo, a.hi), on_b = std::clamp(parallel ? middle : a.cross, b.lo, b.hi);
        const auto length = parallel ? std::abs(a.cross - b.cross) : std::abs(on_a - b.cross) + std::abs(on_b - a.cross);
        side_contacts.push_back({at(a, on_a), at(b, on_b), double(length) / fp.dbu});
        points.emplace(side_contacts.back().a, 0);
        points.emplace(side_contacts.back().b, 0);
      }
    }
  }
  // A jog beside a via may already connect to its origin on a crossing
  // wire. Adding another resistor along the same span creates a false loop.
  // Check the complete straight run, including consecutive width sections.
  const auto wired = [&](const Point& a, const Point& b) {
    const auto& [layer, x, y] = a;
    const auto& [other, u, v] = b;
    if (layer != other || (x != u && y != v)) {
      return false;
    }
    const bool horizontal = y == v;
    const auto cross = horizontal ? y : x;
    auto cursor = horizontal ? std::min(x, u) : std::min(y, v);
    const auto end = horizontal ? std::max(x, u) : std::max(y, v);
    for (const auto& part : merged) {
      if (part.layer != layer || part.horizontal != horizontal || part.cross != cross || part.hi < cursor) {
        continue;
      }
      if (part.lo > cursor) {
        return false;
      }
      cursor = part.hi;
      if (cursor >= end) {
        return true;
      }
    }
    return false;
  };
  std::vector<Contact> pad_contacts;  // a via and a wire
  for (const auto& v : vias) {
    for (const auto& pad : v.pads) {
      for (const auto& s : merged) {
        if (s.layer != pad.layer) {
          continue;
        }
        const Point origin{pad.layer, std::get<1>(v.a), std::get<2>(v.a)};
        if (metal(s).touches(pad.rect) && !on(origin, s)) {
          // Join an offset contact to its nearest centerline point through
          // the pad only where the routed wire itself does not reach it.
          const auto along = std::clamp(s.horizontal ? std::get<1>(origin) : std::get<2>(origin), s.lo, s.hi);
          const auto proj = at(s, along);
          if (!wired(origin, proj)) {
            const auto dist = std::abs((s.horizontal ? std::get<2>(origin) : std::get<1>(origin)) - s.cross)
                              + std::abs(along - (s.horizontal ? std::get<1>(origin) : std::get<2>(origin)));
            points.emplace(proj, 0);
            if (std::none_of(pad_contacts.begin(), pad_contacts.end(), [&](const auto& c) { return c.a == origin && c.b == proj; })) {
              pad_contacts.push_back({origin, proj, double(dist) / fp.dbu});
            }
          }
        }
      }
    }
  }
  ph::Rc_net out;
  out.driver = driver;
  for (auto& [p, id] : points) {
    id = out.nodes.size();
    out.nodes.push_back({{}, 0});
  }
  // Coupling-aware capacitance: this net's own index, to leave its metal out of its neighbours.
  const bool coupled = tracks && !rc.coupling_ff_um.empty();
  uint32_t own = std::numeric_limits<uint32_t>::max();
  if (coupled) {
    if (!fp.nets.empty() && &net >= fp.nets.data() && &net < fp.nets.data() + fp.nets.size()) {
      own = uint32_t(&net - fp.nets.data());
    } else if (const auto it = std::ranges::find(fp.nets, net.name, &ph::Net::name); it != fp.nets.end()) {
      own = uint32_t(it - fp.nets.begin());
    }
  }
  for (const auto& s : merged) {
    const auto found = rc.layers.find(s.layer);
    if (found == rc.layers.end() || !std::isfinite(found->second.r) || !std::isfinite(found->second.c) || found->second.r < 0 || found->second.c < 0) {
      throw std::invalid_argument("missing routed layer RC: " + s.layer);
    }
    double c_per_um = found->second.c;
    if (geometry) {
      if (const auto k = rc.coupling_ff_um.find(s.layer); k != rc.coupling_ff_um.end()) {
        c_per_um = k->second.first;
      }
    } else if (const auto k = coupled ? rc.coupling_ff_um.find(s.layer) : rc.coupling_ff_um.end(); k != rc.coupling_ff_um.end()) {
      const int64_t pitch = tracks->adjacent(tech, fp.dbu, s.layer, s.horizontal);
      double occupied = 0;
      if (pitch > 0 && s.hi > s.lo) {
        for (const int64_t side : {-pitch, pitch}) {
          if (const auto line = tracks->lines.find({s.layer, s.horizontal, s.cross + side}); line != tracks->lines.end()) {
            occupied += double(covered(line->second, s.lo, s.hi, own)) / double(s.hi - s.lo);
          }
        }
      }
      c_per_um = k->second.first + k->second.second * occupied;
    }
    std::vector<std::pair<int64_t, unsigned>> split;
    for (const auto& [p, id] : points) {
      if (on(p, s)) {
        split.emplace_back(s.horizontal ? std::get<1>(p) : std::get<2>(p), id);
      }
    }
    std::sort(split.begin(), split.end());
    for (size_t i = 1; i < split.size(); ++i) {
      const auto length = double(split[i].first - split[i - 1].first) / fp.dbu;
      const auto a = split[i - 1].second, b = split[i].second;
      if (geometry) {
        geometry->spans.push_back({s.layer, s.horizontal, s.cross, split[i - 1].first, split[i].first, a, b, s.width});
      }
      const double nominal_width = tech.layers.at(s.layer).width * fp.dbu;
      if (!std::isfinite(nominal_width) || nominal_width <= 0) {
        throw std::invalid_argument("invalid routed layer nominal width");
      }
      const double width_ratio = s.width / nominal_width;
      const auto resistance = length * found->second.r / width_ratio;
      const auto capacitance = length * c_per_um * width_ratio;
      out.edges.push_back({a, b, resistance});
      out.nodes[a].capacitance_ff += capacitance / 2;
      out.nodes[b].capacitance_ff += capacitance / 2;
      out.wire_length_um += length;
    }
  }
  // The via landings on one line of a layer. Those of a stack of vias overlap.
  std::map<std::tuple<std::string, bool, int64_t>, std::vector<Route_geometry::Span>> landings;
  for (const auto& v : vias) {
    out.edges.push_back({points.at(v.a), points.at(v.b), v.resistance});
    if (coupled || geometry) {
      out.nodes[points.at(v.a)].capacitance_ff += rc.via_ff;
    }
    if (geometry && geometry->include_pads) {
      for (const auto& pad : v.pads) {
        if (std::ranges::any_of(cell_metal, [&](const ph::Shape& s) { return s.layer == pad.layer && s.rect.overlaps(pad.rect); })) {
          continue;  // a landing on a pin, whose metal the characterized pin capacitance already covers
        }
        const auto& tap = pad.layer == std::get<0>(v.a) ? v.a : v.b;
        const bool h = tech.layers.at(pad.layer).direction == "HORIZONTAL";
        const auto& r = pad.rect;
        const int64_t cross = h ? std::get<2>(tap) : std::get<1>(tap);
        const int64_t lo = std::llround(h ? r.xl : r.yl), hi = std::llround(h ? r.xh : r.yh);
        const auto node = points.at(tap);
        landings[{pad.layer, h, cross}].push_back({pad.layer, h, cross, lo, hi, node, node, h ? r.yh - r.yl : r.xh - r.xl});
      }
    }
  }
  // A landing often lies entirely inside a wire or a wider landing. Only the length that no other metal of the net covers adds
  // side walls.
  for (auto& [line, pads] : landings) {
    std::vector<std::pair<int64_t, int64_t>> metal;
    for (const auto& s : merged) {
      if (std::tie(s.layer, s.horizontal, s.cross) == line) {
        metal.emplace_back(s.lo, s.hi);
      }
    }
    std::ranges::stable_sort(pads, std::greater{}, &Route_geometry::Span::width);
    for (auto pad : pads) {
      std::ranges::sort(metal);
      const auto end = pad.hi;
      const auto emit = [&](int64_t hi) {
        if (hi > pad.lo) {
          pad.hi = hi;
          geometry->exposed_pads.push_back(pad);
        }
      };
      const std::pair whole{pad.lo, end};
      for (const auto& [lo, hi] : metal) {
        if (hi > pad.lo && lo < end) {
          emit(lo);
          pad.lo = std::max(pad.lo, hi);
        }
      }
      emit(end);
      metal.push_back(whole);
    }
  }
  for (const auto& c : pad_contacts) {
    const auto& layer = std::get<0>(c.a);
    const auto found = rc.layers.find(layer);
    if (found == rc.layers.end()) {
      throw std::invalid_argument("missing routed layer RC: " + layer);
    }
    if (c.a != c.b) {
      out.edges.push_back({points.at(c.a), points.at(c.b), c.length_um * found->second.r});
    }
  }
  for (const auto& p : pins) {
    const auto id = points.at(Point{p.layer, p.x, p.y});
    if (out.nodes[id].pin.empty()) {
      out.nodes[id].pin = p.pin;
    } else {
      const auto leaf = unsigned(out.nodes.size());
      out.nodes.push_back({p.pin, 0});
      out.edges.push_back({id, leaf, 0});
    }
  }
  for (const auto& edge : out.edges) {
    if (!std::isfinite(edge.resistance_ohm)) {
      throw std::invalid_argument("routed resistance overflow");
    }
  }
  for (const auto& node : out.nodes) {
    if (!std::isfinite(node.capacitance_ff)) {
      throw std::invalid_argument("routed capacitance overflow");
    }
  }
  // A branch may leave by another via on the same cell pin. Its internal conductor
  // belongs to the characterized cell, not the routed RC. Match the connectivity
  // check's single pin node, joining only separate trees with a via landing
  // or wire inside that pin. Keep separate MUSTJOINALLPORTS accesses distinct.
  // Runs before loop breaking: a loop elsewhere in the net can hide a split
  // from an edge count, and the zero-resistance joins never close a loop.
  ph::Index_union_find forest(out.nodes.size());
  size_t parts = out.nodes.size();
  for (const auto& e : out.edges) {
    parts -= forest.merge(e.from, e.to) ? 1 : 0;
  }
  const auto join = [&](const Point& a, const Point& b, double ohm) {
    const auto id = points.at(a), other = points.at(b);
    if (forest.merge(id, other)) {
      out.edges.push_back({id, other, ohm});
      --parts;
    }
  };
  // Treat a single terminal shape as one electrical node. Only bridge
  // distinct trees on that layer, never a gap between terminal shapes.
  for (const auto& [access, tap] : terminal_contacts) {
    join(access, tap, 0);
  }
  for (const auto& c : side_contacts) {
    join(c.a, c.b, c.length_um * rc.layers.at(std::get<0>(c.a)).r);
  }
  if (parts > 1) {
    // Gives a wire a node at a place where it has none. The piece there becomes two, and its capacitance stays at the ends.
    const auto split = [&](const Segment& s, int64_t along) {
      std::pair below{s.lo, points.at(at(s, s.lo))}, above{s.hi, points.at(at(s, s.hi))};
      for (const auto& [p, node] : points) {
        if (on(p, s)) {
          const std::pair here{s.horizontal ? std::get<1>(p) : std::get<2>(p), node};
          below = here.first <= along ? std::max(below, here) : below;
          above = here.first >= along ? std::min(above, here) : above;
        }
      }
      if (below.first < along && along < above.first) {
        const auto piece = std::ranges::find_if(out.edges, [&](const auto& e) { return e.from == below.second && e.to == above.second; });
        const auto rest = piece->resistance_ohm * double(above.first - along) / double(above.first - below.first);
        const auto node = unsigned(forest.add());
        out.nodes.push_back({{}, 0});
        points.emplace(at(s, along), node);
        piece->to = node;
        piece->resistance_ohm -= rest;
        forest.merge(below.second, node);
        out.edges.push_back({node, above.second, rest});
      }
      return at(s, along);
    };
    for (const auto& pin : pins) {
      const auto& endpoint = *endpoints.at(pin.pin);
      if (endpoint.instance == "PIN") {
        continue;
      }
      const auto& cell = *components->find(endpoint.instance)->second;
      const auto& macro = tech.macros.at(cell.macro);
      const auto& port = macro.pins.at(endpoint.pin);
      if (port.access_count() != 1) {
        continue;
      }
      const Point access{pin.layer, pin.x, pin.y};
      for (const auto& shape : port.shapes) {
        const auto r = ph::placed_rect(macro, cell.place, fp.dbu, shape.rect);
        for (const auto& via : vias) {
          for (const auto& pad : via.pads) {
            if (pad.layer == shape.layer && pad.rect.touches(r)) {
              join(access, pad.layer == std::get<0>(via.a) ? via.a : via.b, 0);
            }
          }
        }
        // The via may be outside a pin strap and reach it by a wire. It meets the strap at its middle, or ends before that.
        for (const auto& s : merged) {
          if (s.layer == shape.layer && metal(s).touches(r) && forest.find(points.at(access)) != forest.find(points.at(at(s, s.lo)))) {
            const auto middle = std::llround(s.horizontal ? (r.xl + r.xh) / 2 : (r.yl + r.yh) / 2);
            join(access, split(s, std::clamp<int64_t>(middle, s.lo, s.hi)), 0);
          }
        }
      }
    }
  }
  // Metal loops (a jog joined to its via both along the centerline and through the pad, or two branches of the
  // route that meet again) are parallel resistors. The timer needs a tree: keep the minimum-resistance spanning
  // tree (Kruskal, lowest resistance first) and drop the edge of highest resistance on each loop. Capacitance is on
  // the nodes and is kept in full; only a parallel path's conductance is lost (pessimistic). Opens still fail.
  if (out.edges.size() + 1 > out.nodes.size()) {
    std::vector<size_t> order(out.edges.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return out.edges[a].resistance_ohm < out.edges[b].resistance_ohm; });
    std::vector<size_t> parent(out.nodes.size());
    std::iota(parent.begin(), parent.end(), 0);
    const auto root = [&](size_t n) {
      while (parent[n] != n) {
        parent[n] = parent[parent[n]];
        n = parent[n];
      }
      return n;
    };
    std::vector<char> keep(out.edges.size(), 0);
    size_t dropped = 0;
    for (const auto i : order) {
      const auto a = root(out.edges[i].from), b = root(out.edges[i].to);
      if (a == b) {
        ++dropped;
        continue;
      }
      parent[b] = a;
      keep[i] = 1;
    }
    std::vector<ph::Rc_edge> tree;
    for (size_t i = 0; i < out.edges.size(); ++i) {
      if (keep[i]) {
        tree.push_back(out.edges[i]);
      } else if (geometry) {
        geometry->parallel.push_back(out.edges[i]);
      }
    }
    out.edges = std::move(tree);
    if (loops_broken) {
      *loops_broken += dropped;
    }
  }
  ph::validate_rc_tree(out);
  return out;
}
std::vector<Route_rc_pin> derive_route_pins(const ph::Technology& tech, const ph::Floorplan& fp, const ph::Net& net, const ph::Route_components* components) {
  std::optional<ph::Route_components> local;
  if (!components) {
    local.emplace(fp);
    components = &*local;
  }
  // Centerline segments and via landings of the routed wires, per layer, in DBU.
  struct Line {
    std::string layer;
    int64_t x0, y0, x1, y1;
  };
  std::vector<Line> lines;
  std::vector<Point> landings;
  for (const auto& wire : net.wires) {
    for (const auto& path : wire.paths) {
      std::optional<ph::Route_point> previous;
      auto layer = path.layer;
      for (const auto& step : path.steps) {
        if (const auto* p = std::get_if<ph::Route_point>(&step)) {
          if (previous) {
            lines.push_back({layer, previous->x, previous->y, p->x, p->y});
          }
          previous = *p;
          landings.emplace_back(layer, p->x, p->y);
        } else if (const auto* v = std::get_if<ph::Route_via>(&step); v && previous) {
          std::set<std::string> metals;
          for (const auto& shape : ph::via_geometry(tech, fp, *v)) {
            if (tech.layers.contains(shape.layer)) {
              metals.insert(shape.layer);
            }
          }
          landings.emplace_back(layer, previous->x, previous->y);
          if (metals.size() == 2 && metals.erase(layer)) {
            layer = *metals.begin();
            landings.emplace_back(layer, previous->x, previous->y);
          }
        }
      }
    }
  }
  std::vector<Route_rc_pin> out;
  std::optional<Drawn> drawn;
  for (const auto& c : net.connections) {
    std::optional<Route_rc_pin> found;
    const auto label = ph::connection_label(c);
    std::set<std::string> layers;
    for (const auto& l : lines) {
      layers.insert(l.layer);
    }
    for (const auto& [layer, x, y] : landings) {
      layers.insert(layer);
    }
    for (const auto& layer : layers) {
      for (const auto& r : endpoint_rects(tech, fp, *components, c, layer)) {
        const auto inside = [&](int64_t x, int64_t y) { return x > r.xl && x < r.xh && y > r.yl && y < r.yh; };
        for (const auto& [l, x, y] : landings) {
          if (!found && l == layer && inside(x, y)) {
            found = Route_rc_pin{label, layer, x, y};
          }
        }
        for (const auto& s : lines) {
          if (found || s.layer != layer) {
            continue;
          }
          // A point of the centerline strictly inside the pin rectangle (a jog or stub crosses the pin).
          const bool h = s.y0 == s.y1;
          const auto lo = h ? std::min(s.x0, s.x1) : std::min(s.y0, s.y1);
          const auto hi = h ? std::max(s.x0, s.x1) : std::max(s.y0, s.y1);
          if (auto along = landing(h, h ? s.y0 : s.x0, lo, hi, r)) {
            found = Route_rc_pin{label, layer, h ? *along : s.x0, h ? s.y0 : *along};
          }
        }
      }
    }
    if (!found) {
      // Other routers also stop beside a pin, where the pad of a via or the side of a wire reaches it.
      if (!drawn) {
        drawn = draw(tech, fp, net, nullptr);
      }
      for (const auto& v : drawn->vias) {
        for (const auto& pad : v.pads) {
          if (!found && std::ranges::any_of(endpoint_rects(tech, fp, *components, c, pad.layer), [&](const ph::Rect& r) { return pad.rect.touches(r); })) {
            found = Route_rc_pin{label, pad.layer, std::get<1>(v.a), std::get<2>(v.a)};
          }
        }
      }
      for (const auto& s : drawn->segments) {
        for (const auto& r : found ? std::vector<ph::Rect>{} : endpoint_rects(tech, fp, *components, c, s.layer)) {
          if (!found && metal(s).touches(r)) {
            const auto [layer, x, y] = at(s, std::clamp<int64_t>(std::llround(s.horizontal ? (r.xl + r.xh) / 2 : (r.yl + r.yh) / 2), s.lo, s.hi));
            found = Route_rc_pin{label, layer, x, y};
          }
        }
      }
    }
    if (!found) {
      throw std::invalid_argument("no routed metal reaches the pin");
    }
    out.push_back(*found);
  }
  return out;
}
}  // namespace livehd::placement
