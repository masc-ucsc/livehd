// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "routing_geometry.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <tuple>

#include "absl/container/inlined_vector.h"

namespace livehd::physical {
namespace {
// DEF coordinates are signed 32-bit in the reader and in OpenDB. Check before
// conversion; neither fractional DBU nor arithmetic overflow may shrink metal.
int64_t coordinate(double value) {
  if (const auto dbu = rounded_dbu(value, 1e-6)) {
    return *dbu;
  }
  throw std::runtime_error("routing geometry cannot be represented in integer DEF DBU");
}
Rect scaled(Rect r, double scale) {
  r = {double(coordinate(r.xl * scale)), double(coordinate(r.yl * scale)), double(coordinate(r.xh * scale)), double(coordinate(r.yh * scale))};
  if (r.empty()) {
    throw std::runtime_error("empty or inverted routing rectangle");
  }
  return r;
}
}  // namespace
std::vector<Shape> generated_via_geometry(const Generated_via& g, const Technology& tech) {
  if (!tech.via_rules.contains(g.rule) || !tech.layers.contains(g.layers[0]) || !tech.cut_layers.contains(g.layers[1]) || !tech.layers.contains(g.layers[2])
      || g.layers[0] == g.layers[2]) {
    throw std::runtime_error("generated via references unknown rule/layers: " + g.rule);
  }
  const auto count = g.row_col.value_or(std::array<int64_t, 2>{1, 1});
  constexpr int64_t max_cuts = 1000000;
  // A negative enclosure is metal narrower than its cuts: power grids place such a via where a narrow strap clips a wide
  // one. scaled() below still refuses metal that has no area left.
  if (count[0] <= 0 || count[1] <= 0 || count[0] > max_cuts || count[1] > max_cuts / count[0] || g.cut_size[0] <= 0 || g.cut_size[1] <= 0
      || g.cut_spacing[0] < 0 || g.cut_spacing[1] < 0) {
    throw std::runtime_error("invalid or oversized generated via array");
  }
  const auto width = coordinate(double(count[1]) * g.cut_size[0] + double(count[1] - 1) * g.cut_spacing[0]);
  const auto height = coordinate(double(count[0]) * g.cut_size[1] + double(count[0] - 1) * g.cut_spacing[1]);
  const auto origin = g.origin.value_or(std::array<int64_t, 2>{0, 0});
  // OpenDB centers odd-sized arrays with integer division (extra DBU on the
  // positive edge), rather than rounding both bounds independently.
  const double xl = -width / 2 + double(origin[0]), yl = -height / 2 + double(origin[1]);
  const auto offsets = g.offset.value_or(std::array<int64_t, 4>{0, 0, 0, 0});
  std::vector<Shape> shapes;
  shapes.reserve(count[0] * count[1] + 2);
  for (int64_t row = 0; row < count[0]; ++row) {
    for (int64_t col = 0; col < count[1]; ++col) {
      const double x = xl + col * (double(g.cut_size[0]) + g.cut_spacing[0]);
      const double y = yl + row * (double(g.cut_size[1]) + g.cut_spacing[1]);
      shapes.push_back({g.layers[1], scaled({x, y, x + g.cut_size[0], y + g.cut_size[1]}, 1)});
    }
  }
  for (int metal : {1, 0}) {
    const auto i = 2 * metal;
    shapes.push_back({g.layers[2 * metal], scaled({xl - g.enclosure[i] + offsets[i], yl - g.enclosure[i + 1] + offsets[i + 1],
                                                   xl + width + g.enclosure[i] + offsets[i], yl + height + g.enclosure[i + 1] + offsets[i + 1]},
                                                  1)});
  }
  return shapes;
}

std::vector<Shape> via_geometry(const Technology& tech, const Floorplan& fp, const Route_via& via) {
  if (fp.dbu <= 0) {
    throw std::runtime_error("invalid routing DBU");
  }
  std::vector<Shape> shapes;
  const auto local = std::find_if(fp.vias.begin(), fp.vias.end(), [&](const auto& v) { return v.name == via.name; });
  if (local != fp.vias.end()) {
    if (local->generated && !local->shapes.empty()) {
      throw std::runtime_error("mixed generated/explicit via: " + via.name);
    }
    shapes = local->generated ? generated_via_geometry(*local->generated, tech) : local->shapes;
    for (auto& shape : shapes) {
      shape.rect = scaled(shape.rect, 1);
    }
  } else {
    const auto it = tech.vias.find(via.name);
    if (it == tech.vias.end() || !it->second.unsupported.empty()) {
      throw std::runtime_error("unknown or unsupported LEF via: " + via.name);
    }
    shapes = it->second.shapes;
    for (auto& shape : shapes) {
      shape.rect = scaled(shape.rect, fp.dbu);
      // A DEF via instance without MASK has no assigned colors, even on a colored master.
      shape.obstruction_rule.mask = 0;
    }
  }
  if (shapes.empty()) {
    throw std::runtime_error("via has no geometry: " + via.name);
  }
  for (auto& shape : shapes) {
    if (!tech.layers.contains(shape.layer) && !tech.cut_layers.contains(shape.layer)) {
      throw std::runtime_error("unknown via layer: " + shape.layer);
    }
    if (const auto cut = tech.cut_layers.find(shape.layer); cut != tech.cut_layers.end() && cut->second.tsv_layers) {
      const auto& [bottom, top] = *cut->second.tsv_layers;
      bool lower = false, upper = false;
      for (const auto& s : shapes) {
        lower |= s.layer == bottom;
        upper |= s.layer == top;
        if (s.layer != bottom && s.layer != top && tech.layers.contains(s.layer)) {
          throw std::runtime_error("unexpected TSV landing on " + s.layer + " in " + via.name);
        }
      }
      if (!lower || !upper) {
        throw std::runtime_error("TSV " + via.name + " must join " + bottom + " and " + top);
      }
    }
    shape.rect = orient_rect(shape.rect, 0, 0, via.orientation);
  }
  return shapes;
}

void Route_via_cache::prepare(const Technology& tech, const Floorplan& fp) {
  if (tech_ != &tech || dbu_ != fp.dbu || vias_ != fp.vias.data() || via_count_ != fp.vias.size()) {
    entries_.clear();
    tech_ = &tech;
    dbu_ = fp.dbu;
    vias_ = fp.vias.data();
    via_count_ = fp.vias.size();
  }
}
const Route_via_cache::Entry& Route_via_cache::get(const Technology& tech, const Floorplan& fp, const Route_via& via) {
  if (const auto it = entries_.find(std::pair<std::string_view, Orientation>{via.name, via.orientation}); it != entries_.end()) {
    return it->second;
  }
  Entry decoded{via_geometry(tech, fp, via), {}, 0, {}};
  auto& entry = entries_.emplace(std::pair{via.name, via.orientation}, std::move(decoded)).first->second;
  entry.bounds = entry.shapes.front().rect;
  for (const auto& shape : entry.shapes) {
    entry.bounds = entry.bounds.hull(shape.rect);
    if (entry.metal_count < 3 && tech.layers.contains(shape.layer)) {
      const auto seen = std::find_if(entry.metals.begin(), entry.metals.begin() + std::min<size_t>(entry.metal_count, 2),
                                     [&](const std::string* m) { return *m == shape.layer; });
      if (seen == entry.metals.begin() + std::min<size_t>(entry.metal_count, 2)) {
        if (entry.metal_count < 2) {
          entry.metals[entry.metal_count] = &shape.layer;
        }
        ++entry.metal_count;
      }
    }
  }
  return entry;
}
void visit_route_pieces(const Technology& tech, const Floorplan& fp, const Net& net, const std::function<void(const Shape&)>& visit,
                        const std::function<void(std::span<const Shape>, const Route_point&)>& visit_via, bool special, const Route_width_rules* trial_rules,
                        Route_via_cache* via_cache) {
  if (trial_rules) {
    for (const auto& [name, widths] : *trial_rules) {
      const auto installed = fp.nondefault_rules.find(name);
      if (installed != fp.nondefault_rules.end() && installed->second != widths) {
        throw std::runtime_error("conflicting trial route width rule: " + name);
      }
    }
  }
  const std::map<std::string, int64_t>* net_widths = nullptr;
  if (const auto rule = fp.snapshot_ndr.net_rules.find(net.name.str()); rule != fp.snapshot_ndr.net_rules.end()) {
    net_widths = &fp.nondefault_rules.at(rule->second);
  }
  std::optional<Route_via_cache> local_vias;
  if (!via_cache) {
    via_cache = &local_vias.emplace();
  }
  via_cache->prepare(tech, fp);
  for (const auto& wire : net.wires) {
    for (const auto& path : wire.paths) {
      // Points at the path's layer, then at a layer name held by the via cache.
      const std::string* layer = &path.layer;
      std::optional<Route_point> previous;
      if (!tech.layers.contains(*layer) || path.steps.empty() || !std::holds_alternative<Route_point>(path.steps.front())
          || (special && (!path.width || !path.taper_rule.empty())) || (!special && path.width)) {
        throw std::runtime_error("invalid route path on " + net.name);
      }
      for (const auto& step : path.steps) {
        if (const auto* point = std::get_if<Route_point>(&step)) {
          coordinate(point->x);
          coordinate(point->y);
          if (point->extension && *point->extension < 0) {
            throw std::runtime_error("negative route extension");
          }
          if (previous) {
            double width = path.width ? double(*path.width) : tech.layers.at(*layer).width * fp.dbu;
            if (!path.taper_rule.empty()) {
              const auto installed = fp.nondefault_rules.find(path.taper_rule);
              const std::map<std::string, int64_t>* widths = installed == fp.nondefault_rules.end() ? nullptr : &installed->second;
              if (!widths && trial_rules) {
                const auto trial = trial_rules->find(path.taper_rule);
                if (trial != trial_rules->end()) {
                  widths = &trial->second;
                }
              }
              if (!widths || !widths->contains(*layer)) {
                throw std::runtime_error("undefined DEF taper rule width on " + *layer);
              }
              width = widths->at(*layer);
            } else if (net_widths && !path.taper && !special) {
              if (const auto found = net_widths->find(*layer); found != net_widths->end()) {
                width = found->second;
              }
            }
            if (width <= 0 || coordinate(width) % 2 != 0) {
              throw std::runtime_error("route width must be positive and even in DEF DBU");
            }
            const double half = width / 2;
            // SPECIALNETS endpoints describe the stripe's physical extent.
            // Ordinary NETS use the default half-width extension instead.
            const double default_extension = special ? 0 : half;
            const double start = previous->extension ? double(*previous->extension) : default_extension;
            const double end = point->extension ? double(*point->extension) : default_extension;
            Rect r;
            if (previous->y == point->y && previous->x != point->x) {
              r = previous->x < point->x ? Rect{previous->x - start, point->y - half, point->x + end, point->y + half}
                                         : Rect{point->x - end, point->y - half, previous->x + start, point->y + half};
            } else if (previous->x == point->x && previous->y != point->y) {
              r = previous->y < point->y ? Rect{point->x - half, previous->y - start, point->x + half, point->y + end}
                                         : Rect{point->x - half, point->y - end, point->x + half, previous->y + start};
            } else {
              throw std::runtime_error("non-Manhattan or zero-length route segment");
            }
            visit({*layer, scaled(r, 1)});
          }
          previous = *point;
        } else if (const auto* rect = std::get_if<Route_rect>(&step)) {
          if (special || rect->xl >= rect->xh || rect->yl >= rect->yh) {
            throw std::runtime_error("invalid signal route patch");
          }
          // Add in floating point before validating integer DBU bounds so
          // malformed offsets cannot overflow signed integer arithmetic.
          visit({*layer, scaled({double(previous->x) + coordinate(rect->xl), double(previous->y) + coordinate(rect->yl),
                                 double(previous->x) + coordinate(rect->xh), double(previous->y) + coordinate(rect->yh)},
                                1)});
        } else {
          const auto& via = std::get<Route_via>(step);
          const auto& decoded = via_cache->get(tech, fp, via);
          // The decoded rectangles and route point are already integral DBU. Check the translated
          // extrema once per via placement, including every cut in a generated array.
          const auto bounds = decoded.bounds.translated(previous->x, previous->y);
          if (bounds.xl < INT32_MIN || bounds.yl < INT32_MIN || bounds.xh > INT32_MAX || bounds.yh > INT32_MAX) {
            throw std::runtime_error("routing geometry cannot be represented in integer DEF DBU");
          }
          visit_via(decoded.shapes, *previous);
          if (decoded.metal_count != 2 || (*decoded.metals[0] != *layer && *decoded.metals[1] != *layer)) {
            throw std::runtime_error("via does not connect current route layer");
          }
          layer = *decoded.metals[0] == *layer ? decoded.metals[1] : decoded.metals[0];
        }
      }
    }
  }
}
void visit_route_geometry(const Technology& tech, const Floorplan& fp, const Net& net, const std::function<void(const Shape&)>& visit, bool special,
                          const Route_width_rules* trial_rules, Route_via_cache* via_cache) {
  const auto via = [&](std::span<const Shape> shapes, const Route_point& at) {
    for (const auto& shape : shapes) {
      visit({shape.layer, shape.rect.translated(at.x, at.y)});
    }
  };
  visit_route_pieces(tech, fp, net, visit, via, special, trial_rules, via_cache);
}
std::vector<Shape> route_geometry(const Technology& tech, const Floorplan& fp, const Net& net, bool special, const Route_width_rules* trial_rules,
                                  Route_via_cache* via_cache) {
  std::vector<Shape> shapes;
  visit_route_geometry(tech, fp, net, [&](const Shape& shape) { shapes.push_back(shape); }, special, trial_rules, via_cache);
  return shapes;
}
std::vector<Shape> coalesce_route_metal(const Technology& tech, std::span<const Shape> shapes) {
  // A transverse interval is part of the key: even a contained narrower plate
  // must not turn an L/T-shaped union into its enclosing rectangle.
  using Key = std::tuple<std::string, bool, double, double>;
  std::map<Key, std::vector<std::pair<double, double>>> intervals;
  std::vector<Shape> result;
  result.reserve(shapes.size());
  for (const auto& shape : shapes) {
    const auto& r = shape.rect;
    if (!std::isfinite(r.xl) || !std::isfinite(r.yl) || !std::isfinite(r.xh) || !std::isfinite(r.yh) || r.empty()) {
      throw std::invalid_argument("cannot coalesce nonfinite or empty routing rectangle on " + shape.layer);
    }
    const auto layer = tech.layers.find(shape.layer);
    if (tech.cut_layers.contains(shape.layer) || layer == tech.layers.end()
        || (layer->second.direction != "HORIZONTAL" && layer->second.direction != "VERTICAL")) {
      result.push_back(shape);
      continue;
    }
    const bool horizontal = layer->second.direction == "HORIZONTAL";
    intervals[{shape.layer, horizontal, horizontal ? r.yl : r.xl, horizontal ? r.yh : r.xh}].emplace_back(horizontal ? r.xl : r.yl, horizontal ? r.xh : r.yh);
  }
  for (auto& [key, spans] : intervals) {
    const auto& [layer, horizontal, low, high] = key;
    for (const auto& [begin, end] : merge_intervals(std::move(spans))) {
      result.push_back({
          layer, horizontal ? Rect{begin,   low,  end, high}
             : Rect{  low, begin, high,  end}
      });
    }
  }
  std::ranges::sort(result, [](const Shape& a, const Shape& b) {
    return std::tie(a.layer, a.rect.xl, a.rect.yl, a.rect.xh, a.rect.yh) < std::tie(b.layer, b.rect.xl, b.rect.yl, b.rect.xh, b.rect.yh);
  });
  return result;
}
Route_path flush_wire_path(const Shape& metal, bool horizontal, std::string taper_rule) {
  const auto& r = metal.rect;
  const auto center = std::llround(horizontal ? (r.yl + r.yh) / 2 : (r.xl + r.xh) / 2);
  const auto lo = std::llround(horizontal ? r.xl : r.yl), hi = std::llround(horizontal ? r.xh : r.yh);
  return {
      metal.layer,
      {},
      {},
      {Route_point{horizontal ? lo : center, horizontal ? center : lo, 0}, Route_point{horizontal ? hi : center, horizontal ? center : hi, 0}},
      std::move(taper_rule)
  };
}
Route_path via_path(const std::string& lower_layer, int64_t x, int64_t y, const std::string& via) {
  return {
      lower_layer, {},
       {},
       {Route_point{x, y, {}}, Route_via{via}}
  };
}
bool rect_union_covers(const Rect& r, std::span<const Rect> rects) {
  if (r.empty()) {
    return false;
  }
  // Typical queries test a landing against a handful of pin or patch rectangles.
  absl::InlinedVector<double, 16> xs{r.xl, r.xh};
  for (const auto& s : rects) {
    // One rectangle covering the query covers every slab below as well.
    if (s.contains(r)) {
      return true;
    }
    if (s.xl > r.xl && s.xl < r.xh) {
      xs.push_back(s.xl);
    }
    if (s.xh > r.xl && s.xh < r.xh) {
      xs.push_back(s.xh);
    }
  }
  if (rects.empty()) {
    return false;
  }
  std::sort(xs.begin(), xs.end());
  xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
  absl::InlinedVector<std::pair<double, double>, 8> ys;
  for (size_t i = 1; i < xs.size(); ++i) {
    ys.clear();
    for (const auto& s : rects) {
      if (!s.empty() && s.xl <= xs[i - 1] && s.xh >= xs[i]) {
        ys.emplace_back(s.yl, s.yh);
      }
    }
    std::sort(ys.begin(), ys.end());
    auto high = r.yl;
    for (const auto& [lo, hi] : ys) {
      if (lo > high) {
        break;
      }
      high = std::max(high, hi);
    }
    if (high < r.yh) {
      return false;
    }
  }
  return true;
}

}  // namespace livehd::physical
