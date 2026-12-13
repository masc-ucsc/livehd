// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "via_checks.hpp"

#include "cut_rules.hpp"
#include "routing_geometry.hpp"

namespace livehd::physical {
namespace {
using Box = Cut_cross_spacing::Box;
using Size = std::array<int64_t, 2>;
Box box(const Rect& r) { return {int64_t(r.xl), int64_t(r.yl), int64_t(r.xh), int64_t(r.yh)}; }
Size extent(const Rect& r) { return {int64_t(r.xh - r.xl), int64_t(r.yh - r.yl)}; }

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

Via_checks::Via_checks(const Technology& t, int64_t units, int64_t bucket, std::map<std::string, int64_t> defaults)
    : tech(t), dbu(units), cuts(bucket), metal(bucket), spacing(std::move(defaults)) {
  for (const auto& [name, layer] : tech.cut_layers) {
    const auto has = [&](const char* key, const char* word) {
      const auto it = layer.properties.find(key);
      return it != layer.properties.end() && std::ranges::any_of(it->second, [&](const auto& s) { return s.find(word) != std::string::npos; });
    };
    if (has("LEF58_ENCLOSURE", "PARALLEL") || has("LEF58_SPACINGTABLE", "EXCEPTENCLOSURE")) {
      watches_metal = true;
    }
  }
}

void Via_checks::add(const Shape& shape, const std::string& owner) {
  const bool cut = tech.cut_layers.contains(shape.layer);
  if (!cut && (!watches_metal || !tech.layers.contains(shape.layer))) {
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
    landings.push_back({tech.routing_layers.size(), 0, false});
  } else {
    metal.insert({shape.layer, *r}, owner);
  }
}

void Via_checks::via(std::span<const Shape> shapes, const Route_point& at, const std::string& owner) {
  const auto& order = tech.routing_layers;
  const size_t first = landings.size();
  size_t lo = order.size(), hi = 0;
  for (const auto& s : shapes) {
    const size_t index = std::ranges::find(order, s.layer) - order.begin();
    if (index < order.size()) {
      lo = std::min(lo, index);
      hi = std::max(hi, index);
    }
    if (index == order.size() || watches_metal) {
      add({s.layer, s.rect.translated(at.x, at.y)}, owner);
    }
  }
  for (size_t i = first; i < landings.size(); ++i) {
    landings[i] = {lo, hi, landings.size() - first == 1};
  }
}

std::vector<Via_checks::Finding> Via_checks::check() const {
  std::vector<Finding> found;
  const auto& order = tech.routing_layers;
  const auto report = [&](const char* kind, size_t a, size_t b) {
    const auto label = [&](size_t i) { return cuts.net_at(i).empty() ? std::string("fixed") : cuts.net_at(i); };
    found.push_back({kind, cuts.layer_at(a), a == b ? label(a) : label(a) + " " + label(b), cuts.rect_at(a).hull(cuts.rect_at(b))});
  };
  std::vector<size_t> nearby;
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
    const auto base = std::max(*plain, conditional_cut_spacing_bound(layer, dbu));
    const auto radius = std::max(base, cut_table_spacing(layer, dbu).value_or(0));
    const auto bound = spacing.contains(name) ? std::max(radius, spacing.at(name)) : radius;
    const auto search = obstruction_reach.contains(name) ? std::max(bound, obstruction_reach.at(name)) : bound;
    for (auto i : ids) {
      const auto a = cuts.rect_at(i);
      if (watches_metal && landings[i].lower < order.size() && !rules->enclosures.empty()) {
        check_parallel(i, *rules);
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
        const double need = obs.has_spacing() ? obs.spacing_dbu(dbu) : exact ? std::max(base, *exact) : bound;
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
