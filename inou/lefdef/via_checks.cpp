// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "via_checks.hpp"

#include <limits>

#include "routing_geometry.hpp"
#include "routing_rules.hpp"

namespace livehd::physical {
namespace {
using Box = Cut_cross_spacing::Box;
using Size = std::array<int64_t, 2>;
Box box(const Rect& r) { return {int64_t(r.xl), int64_t(r.yl), int64_t(r.xh), int64_t(r.yh)}; }
Size extent(const Rect& r) { return {int64_t(r.xh - r.xl), int64_t(r.yh - r.yl)}; }

// A line end has two convex corners. A short shoulder left where a pad
// joins a narrower wire has a concave corner and is not a line end.
bool line_end(const Rect_edge& e, std::span<const Shape> shapes) {
  return std::ranges::none_of(shapes, [&](const Shape& s) {
    const auto& r = s.rect;
    const double lo = e.vertical ? r.yl : r.xl, hi = e.vertical ? r.yh : r.xh;
    const double start = e.vertical ? r.xl : r.yl, end = e.vertical ? r.xh : r.yh;
    // The exposed edge is maximal. At a concave corner metal continues
    // past its endpoint on the inside. A diagonal contact lies outside.
    const bool inside = e.positive ? start < e.coordinate && end >= e.coordinate : start <= e.coordinate && end > e.coordinate;
    return inside && ((lo < e.lo && hi >= e.lo) || (lo <= e.hi && hi > e.hi));
  });
}

bool short_enclosure(std::span<const Enclosure_with_eol> rules, bool above, const Cut_rule_set& cuts, int cls, const Routing_occupancy& metal,
                     const std::string& layer, const std::string& owner, const Rect& cut) {
  // Include enough of both contours to decide their widths, even when
  // several abutting rectangles form one end. Keep distinct owners apart.
  int64_t radius = 0, width = 0, enclosure = 0;
  for (const auto& r : rules) {
    if (r.matches(above, cuts, cls)) {
      width = std::max(width, r.width);
      enclosure = std::max(enclosure, r.enclosure);
      radius = std::max(radius, r.enclosure + int64_t(std::ceil(r.spacing)));
    }
  }
  if (!width || !enclosure) {
    return false;
  }
  radius = std::max(radius, 2 * width);
  std::map<std::string, std::vector<Shape>> groups;
  for (size_t j : metal.query(layer, cut, std::min<int64_t>(INT32_MAX, radius))) {
    if (!metal.net_at(j).empty()) {
      groups[metal.net_at(j)].push_back({layer, metal.rect_at(j)});
    }
  }
  if (!groups.contains(owner)) {
    return true;
  }
  const auto& own = groups.at(owner);
  std::optional<std::vector<Rect_edge>> ends;
  for (const auto& e : exposed_edges(layer, own)) {
    if (e.hi - e.lo >= width) {
      continue;
    }
    const double lo = std::max(e.lo, e.vertical ? cut.yl : cut.xl), hi = std::min(e.hi, e.vertical ? cut.yh : cut.xh);
    const double side = e.vertical ? (e.positive ? cut.xh : cut.xl) : (e.positive ? cut.yh : cut.yl);
    const double overhang = (e.coordinate - side) * (e.positive ? 1 : -1);
    if (lo >= hi || overhang < 0 || overhang >= enclosure || !line_end(e, own)) {
      continue;
    }
    if (overhang > 0) {
      // A disconnected piece of the same net can also face the cut.
      const auto [a, b] = std::minmax(side, e.coordinate);
      const Rect strip = e.vertical ? Rect{a, lo, b, hi} : Rect{lo, a, hi, b};
      if (!check_metal_union_context({layer, strip}, own).legal) {
        continue;
      }
    }
    // Most landings already have enough metal. Resolve facing line ends
    // only for short landings, once for all the spacing conditions.
    if (!ends) {
      ends.emplace();
      for (const auto& [net, shapes] : groups) {
        for (const auto& edge : exposed_edges(layer, shapes)) {
          if (edge.hi - edge.lo < width && line_end(edge, shapes)) {
            ends->push_back(edge);
          }
        }
      }
    }
    for (const auto& r : rules) {
      if (e.hi - e.lo >= r.width || overhang >= r.enclosure || !r.matches(above, cuts, cls)) {
        continue;
      }
      double gap = std::numeric_limits<double>::infinity();
      for (const auto& other : *ends) {
        if (other.vertical != e.vertical || other.positive == e.positive || other.hi - other.lo >= r.width
            || std::max(e.lo, other.lo) >= std::min(e.hi, other.hi)) {
          continue;
        }
        const double distance = (other.coordinate - e.coordinate) * (e.positive ? 1 : -1);
        if (distance > 0) {
          gap = std::min(gap, distance);
        }
      }
      if (r.except_equal ? std::abs(gap - r.spacing) > 1e-9 : gap > r.spacing + 1e-9) {
        return true;
      }
    }
  }
  return false;
}

// The preferred-direction edge must face the cut. A negative run measures
// how far the wire ends short of the cut. WITHIN is strict, PARALLEL inclusive.
bool beside(const Cut_enclosure_rule& rule, const Rect& cut, bool horizontal, std::span<const Rect> neighbours) {
  unsigned sides = 0;
  bool outer = false;
  for (const auto& r : neighbours) {
    const auto left = horizontal ? cut.yl - r.yh : cut.xl - r.xh;
    const auto right = horizontal ? r.yl - cut.yh : r.xl - cut.xh;
    const auto gap = std::max(left, right);
    if (gap < 0) {
      continue;
    }
    const auto run = horizontal ? std::min(cut.xh, r.xh) - std::max(cut.xl, r.xl) : std::min(cut.yh, r.yh) - std::max(cut.yl, r.yl);
    if (gap < rule.par_within) {
      if (run >= rule.par_length) {
        sides |= left >= 0 ? 1u : 2u;
      }
    } else if (rule.par_within2 && gap < *rule.par_within2 && run < rule.par_length && run >= *rule.par_length2) {
      outer = true;
    }
  }
  return sides == 1 || sides == 2 || outer;
}
}  // namespace

Via_checks::Via_checks(const Technology& t, int64_t units, int64_t bucket, std::map<std::string, int64_t> defaults, std::string pins)
    : tech(t), dbu(units), cuts(bucket), metal(bucket), spacing(std::move(defaults)), pin_layer(std::move(pins)) {
  for (const auto& [name, layer] : tech.layers) {
    watches_metal |= !layer.rules.min_length_with_cut.empty();
    if (auto rules = compiled_enclosure_with_eol(layer.rules, dbu)) {
      eol_rules.emplace(name, std::move(rules));
      watches_metal = true;
    }
  }
  for (const auto& [name, layer] : tech.cut_layers) {
    const auto has = [&](const char* key, const char* word) {
      const auto it = layer.properties.find(key);
      return it != layer.properties.end() && std::ranges::any_of(it->second, [&](const auto& s) { return s.find(word) != std::string::npos; });
    };
    if (has("LEF58_ENCLOSURE", "PARALLEL") || has("LEF58_ENCLOSURE", "CONCAVECORNERS") || has("LEF58_SPACINGTABLE", "EXCEPTENCLOSURE")) {
      watches_metal = true;
    }
  }
}

void Via_checks::add(const Shape& shape, const std::string& owner) {
  const bool cut = tech.cut_layers.contains(shape.layer);
  if (!cut && (!needs_metal(shape.layer) || !tech.layers.contains(shape.layer))) {
    return;
  }
  // Placed LEF rectangles are in floating point microns before conversion to DBU.
  const auto r = snapped_dbu(shape.rect, 1e-6);
  if (!r) {
    throw std::invalid_argument("off-grid via verification geometry on " + shape.layer);
  }
  if (cut) {
    if (shape.obstruction_rule.has_spacing()) {
      auto& reach = obstruction_reach[shape.layer];
      reach = std::max(reach, int64_t(std::ceil(shape.obstruction_rule.spacing_dbu(dbu))));
    }
    by_layer[shape.layer].push_back(cuts.insert({shape.layer, *r, shape.obstruction_rule}, owner));
    landings.push_back({tech.routing_layers.size(), 0, false, false});
  } else {
    metal.insert({shape.layer, *r}, owner);
  }
}

void Via_checks::via(std::span<const Shape> shapes, const Route_point& at, const std::string& owner, bool signal) {
  const auto& order = tech.routing_layers;
  const size_t first = landings.size();
  size_t lo = order.size(), hi = 0;
  for (const auto& s : shapes) {
    const size_t index = std::ranges::find(order, s.layer) - order.begin();
    if (index < order.size()) {
      lo = std::min(lo, index);
      hi = std::max(hi, index);
    }
    if (index == order.size() || needs_metal(s.layer)) {
      add({s.layer, s.rect.translated(at.x, at.y)}, owner);
    }
  }
  for (size_t i = first; i < landings.size(); ++i) {
    landings[i] = {lo, hi, landings.size() - first == 1, signal};
  }
}

std::vector<Via_checks::Finding> Via_checks::check(int64_t* side_overhangs) const {
  std::vector<Finding> found;
  const auto& order = tech.routing_layers;
  const auto report = [&](const char* kind, size_t a, size_t b) {
    const auto label = [&](size_t i) { return cuts.net_at(i).empty() ? std::string("fixed") : cuts.net_at(i); };
    found.push_back({kind, cuts.layer_at(a), a == b ? label(a) : label(a) + " " + label(b), cuts.rect_at(a).hull(cuts.rect_at(b))});
  };
  std::vector<size_t> nearby;
  // The metal of the net of a cut that comes this near to it.
  const auto own_metal = [&](size_t i, const std::string& layer, int64_t reach) {
    std::vector<Rect> own;
    for (size_t j : metal.query(layer, cuts.rect_at(i), reach)) {
      if (metal.net_at(j) == cuts.net_at(i)) {
        own.push_back(metal.rect_at(j));
      }
    }
    return own;
  };
  // The pin a cut lands on, with whatever else of its net touches it.
  const auto pin_metal = [&](size_t i) {
    std::vector<Rect> own;
    Rect box = cuts.rect_at(i);
    for (size_t before = SIZE_MAX; own.size() != before;) {
      before = own.size();
      own.clear();
      for (size_t j : metal.query(pin_layer, box, 0)) {
        if (metal.net_at(j) == cuts.net_at(i)) {
          own.push_back(metal.rect_at(j));
        }
      }
      for (const auto& r : own) {
        box = box.hull(r);
      }
    }
    return own;
  };
  const auto check_pin = [&](size_t i, const Cut_layer& layer) {
    const auto own = pin_metal(i);
    // PARALLEL statements are checked against the real neighbours below.
    Cut_enclosure_query query{.no_neighbour = true, .either_orientation = true};
    const auto enclosed = [&] { return cut_enclosed(layer, dbu, false, tech.layers.at(pin_layer), cuts.rect_at(i), own, query); };
    if (enclosed()) {
      return;
    }
    query.eol_end_overhang_only = true;
    if (!has_eol_side_enclosure(layer, dbu) || !enclosed()) {
      report("enclosure", i, i);
    } else if (side_overhangs) {
      ++*side_overhangs;
    }
  };
  // Enclosure is tested against the union of the net's pads, wire and pin metal.
  const auto covered = [&](size_t i, size_t layer, double x, double y) {
    const Rect r = cuts.rect_at(i);
    const Rect wanted{r.xl - x, r.yl - y, r.xh + x, r.yh + y};
    std::vector<Rect> own;
    for (size_t j : metal.query(order[layer], r, int64_t(std::ceil(std::max(x, y))))) {
      if (metal.net_at(j) == cuts.net_at(i)) {
        own.push_back(metal.rect_at(j));
        if (own.back().contains(wanted)) {
          return true;
        }
      }
    }
    return rect_union_covers(wanted, own);
  };
  const auto check_parallel = [&](size_t i, const Cut_rule_set& rules) {
    const auto& via = landings[i];
    const auto cut = cuts.rect_at(i);
    const auto size = extent(cut);
    const int cls = rules.class_of(size);
    for (const auto& rule : rules.enclosures) {
      if (rule.tail != Cut_enclosure_rule::Tail::parallel || (rule.cut_class >= 0 && rule.cut_class != cls)) {
        continue;
      }
      for (bool above : {false, true}) {
        if (!(above ? rule.above : rule.below)) {
          continue;
        }
        const auto layer = above ? via.upper : via.lower, other = above ? via.lower : via.upper;
        const bool horizontal = tech.layers.at(order[layer]).direction == "HORIZONTAL";
        const auto reach = std::max({rule.par_within, rule.par_within2.value_or(0), -rule.par_length, -rule.par_length2.value_or(0)});
        std::vector<Rect> neighbours;
        for (size_t j : metal.query(order[layer], cut, int64_t(std::ceil(reach)))) {
          neighbours.push_back(metal.rect_at(j));
        }
        if (!beside(rule, cut, horizontal, neighbours)) {
          continue;
        }
        const auto& limit = above ? rule.below_enclosure : rule.above_enclosure;
        // The opposite pad must extend on both sides perpendicular to the neighbour edge.
        if (limit && covered(i, other, horizontal ? 0 : *limit, horizontal ? *limit : 0)) {
          continue;
        }
        if (above && rule.all_sides) {
          auto [a, b] = *rule.all_sides;
          const auto [shorter, longer] = std::minmax(a, b);
          if (covered(i, other, shorter, shorter) && (covered(i, other, 0, longer) || covered(i, other, longer, 0))) {
            continue;
          }
        }
        auto x = rule.first, y = rule.second;
        if (rule.form == Cut_enclosure_rule::Form::end_side && size[0] < size[1]) {
          std::swap(x, y);
        }
        if (covered(i, layer, x, y) || (rule.form == Cut_enclosure_rule::Form::plain && x != y && covered(i, layer, y, x))) {
          continue;
        }
        report("parallel-enclosure", i, i);
        return;
      }
    }
  };
  for (const auto& [name, ids] : by_layer) {
    const auto& layer = tech.cut_layers.at(name);
    const auto rules = compiled_cut_rules(layer, dbu);
    std::string error;
    const auto plain = unqualified_cut_spacing(layer, dbu, &error);
    if (!plain) {
      throw std::invalid_argument(name + ": " + error);
    }
    if (!rules->enclosure_error.empty() && layer.properties.contains("LEF58_ENCLOSURE") && watches_metal) {
      throw std::invalid_argument(name + ": " + rules->enclosure_error);
    }
    const auto base = std::max(*plain, classic_cut_spacing_bound(layer, dbu));
    const auto radius = std::max(base, cut_table_spacing(layer, dbu).value_or(0));
    const auto bound = spacing.contains(name) ? std::max(radius, spacing.at(name)) : radius;
    const auto widest = std::max(bound, rules->keepout());
    const auto search = obstruction_reach.contains(name) ? std::max(widest, obstruction_reach.at(name)) : widest;
    int64_t corners = 0;  // how far from a cut CONCAVECORNERS looks
    for (const auto& rule : rules->enclosures) {
      if (rule.tail == Cut_enclosure_rule::Tail::concave_corners) {
        corners = std::max({corners, rule.first, rule.second, int64_t{1}});
      }
    }
    const bool encloses = !pin_layer.empty() && has_enclosure_rules(layer);
    for (auto i : ids) {
      const auto a = cuts.rect_at(i);
      if (encloses && landings[i].signal && landings[i].lower < order.size() && order[landings[i].lower] == pin_layer) {
        check_pin(i, layer);
      }
      if (watches_metal && landings[i].lower < order.size() && !rules->enclosures.empty()) {
        check_parallel(i, *rules);
      }
      if (watches_metal && landings[i].lower < order.size()) {
        const int cls = rules->class_of(extent(a));
        const std::string_view cut_class = cls < 0 ? std::string_view{} : rules->classes[cls].name;
        bool short_eol = false;
        for (bool above : {false, true}) {
          const auto& landing = order[above ? landings[i].upper : landings[i].lower];
          const auto& wire = tech.layers.at(landing);
          if (corners > 0 && !concave_corners_fit(layer, dbu, above, a, own_metal(i, landing, corners))) {
            found.push_back({"concave-corners", landing, cuts.net_at(i), a});
          }
          if (const auto reach = min_length_with_cut(wire.rules, dbu, above, cut_class)) {
            const auto own = own_metal(i, landing, reach);
            const auto width = pin_width_through(own, wire.direction == "HORIZONTAL", (a.xl + a.xh) / 2, (a.yl + a.yh) / 2);
            const auto length = min_length_with_cut(wire.rules, dbu, above, cut_class, width > 0 ? std::optional(width) : std::nullopt);
            if (!meets_cut_length(a, own, length)) {
              found.push_back({"min-length-with-cut", landing, cuts.net_at(i), a});
            }
          }
          const auto it = eol_rules.find(landing);
          if (!short_eol && it != eol_rules.end() && short_enclosure(*it->second, above, *rules, cls, metal, landing, cuts.net_at(i), a)) {
            report("enclosure-with-eol", i, i);
            short_eol = true;
          }
        }
      }
      cuts.query_into(nearby, name, a, search);
      for (auto j : nearby) {
        if (j <= i || (cuts.net_at(i).empty() && cuts.net_at(j).empty())) {
          continue;
        }
        const auto b = cuts.rect_at(j);
        const bool same = cuts.net_at(i) == cuts.net_at(j);
        if (a == b && same) {
          report("cut-duplicate", i, j);
          continue;
        }
        const auto exact = local_cut_spacing(*rules, box(a), box(b), same);
        const auto obs = cuts.obstruction_rule_at(cuts.net_at(i).empty() ? i : j);
        const auto cuts_need = std::max(exact ? std::max(base, *exact) : bound,
                                        rules->keepouts.empty() ? 0 : rules->keepout(rules->class_of(extent(a)), rules->class_of(extent(b))));
        const double need = obs.has_spacing() ? obs.spacing_dbu(dbu) : double(cuts_need);
        if (spacing_conflict(a, b, need, tech.clearance_measure)) {
          report("cut-spacing", i, j);
        }
      }
    }
    if (!has_cut_cross_rules(layer)) {
      continue;
    }
    for (const auto& lower : cut_cross_layers(layer, dbu)) {
      if (!by_layer.contains(lower)) {
        continue;
      }
      const auto& below = tech.cut_layers.at(lower);
      const auto reach = cut_cross_spacing(layer, lower, below, dbu).reach();
      // A DEF-local via may be of another class than the via selected by the router.
      std::map<std::tuple<Size, Size, std::optional<int64_t>>, Cut_cross_spacing> pairs;
      for (auto i : ids) {
        const auto a = cuts.rect_at(i);
        cuts.query_into(nearby, lower, a, reach);
        if (nearby.empty()) {
          continue;
        }
        std::optional<int64_t> enclosure;
        if (landings[i].lower < order.size()) {
          for (const auto& t : rules->cross_tables) {
            if (t.layer == lower && t.except_enclosure) {
              const auto limit = int64_t(std::floor(*t.except_enclosure + 1e-7));
              if (!covered(i, landings[i].upper, limit + 1, 0) || !covered(i, landings[i].upper, 0, limit + 1)) {
                enclosure = std::min(enclosure.value_or(limit), limit);
              }
            }
          }
        }
        for (auto j : nearby) {
          if (cuts.net_at(i).empty() && cuts.net_at(j).empty()) {
            continue;
          }
          const auto b = cuts.rect_at(j);
          const auto [it, added] = pairs.try_emplace(std::tuple{extent(a), extent(b), enclosure});
          if (added) {
            it->second = cut_cross_spacing(layer, lower, below, dbu, extent(a), extent(b), enclosure);
          }
          if (it->second.violated(box(a), box(b), cuts.net_at(i) == cuts.net_at(j))) {
            report("cut-layer-spacing", i, j);
          }
        }
      }
    }
  }
  if (const auto& stack = tech.max_via_stack) {
    // Longest path through positive-area overlaps on successive metal transitions.
    // An array interrupts the chain even if one of its cuts overlaps another via.
    const auto index = [&](const auto& name) { return size_t(std::ranges::find(order, name) - order.begin()); };
    const size_t lo = stack->bottom.empty() ? 0 : index(stack->bottom), hi = index(stack->top);
    std::vector<std::vector<size_t>> starting(order.size());
    for (size_t i = 0; i < landings.size(); ++i) {
      const auto& l = landings[i];
      if (l.single && l.lower >= lo && l.upper <= hi && l.lower < l.upper) {
        starting[l.lower].push_back(i);
      }
    }
    Routing_occupancy ending(dbu);
    std::vector<int> depth;
    for (const auto& start : starting) {
      for (auto i : start) {
        const auto& l = landings[i];
        const auto r = cuts.rect_at(i);
        ending.query_into(nearby, order[l.lower], r, 0);
        int length = 1;
        for (auto j : nearby) {
          if (r.overlaps(ending.rect_at(j))) {
            length = std::max(length, depth[j] + 1);
          }
        }
        ending.insert({order[l.upper], r}, {});
        depth.push_back(length);
        if (length > stack->limit) {
          report("max-via-stack", i, i);
        }
      }
    }
  }
  return found;
}
}  // namespace livehd::physical
