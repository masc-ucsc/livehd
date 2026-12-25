// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "signal_via.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "cut_rules.hpp"
#include "routing_geometry.hpp"

namespace livehd::physical {
namespace {
Rule_check check_landing_layers(const Technology& tech, const std::array<Shape, 2>& landings) {
  const auto fail = [](const std::string& message) { return Rule_check{false, message}; };
  if (landings[0].layer == landings[1].layer) {
    return fail("via needs two distinct landing layers");
  }
  const auto a = std::find(tech.routing_layers.begin(), tech.routing_layers.end(), landings[0].layer);
  const auto b = std::find(tech.routing_layers.begin(), tech.routing_layers.end(), landings[1].layer);
  if (a == tech.routing_layers.end() || b == tech.routing_layers.end() || std::abs(a - b) != 1) {
    return fail("via does not join adjacent routing layers");
  }
  return {true, {}};
}
// The full checker supplies the positioned-shape checks here to preserve its
// existing error ordering. The public intrinsic checker supplies no site checks.
// All containment and enclosure arithmetic uses one common coordinate frame.
template <typename Check_position>
Signal_via_intrinsic_check check_intrinsics(const Technology& tech, int64_t dbu, std::span<const Shape> shapes, const std::array<Shape, 2>& landings,
                                            const Check_position& check_position, bool pin_below = false) {
  const auto fail = [](const std::string& message) {
    return Signal_via_intrinsic_check{
        {false, message}
    };
  };
  if (dbu <= 0 || dbu > INT32_MAX) {
    return fail("invalid via units/position");
  }
  if (const auto layers = check_landing_layers(tech, landings); !layers.legal) {
    return {layers};
  }
  const auto a = std::find(tech.routing_layers.begin(), tech.routing_layers.end(), landings[0].layer);
  const auto b = std::find(tech.routing_layers.begin(), tech.routing_layers.end(), landings[1].layer);
  try {
    if (shapes.size() != 3) {
      return fail("signal via requires two metal shapes and one cut");
    }
    const Shape* cut = nullptr;
    std::array<bool, 2> covered{};
    for (const auto& s : shapes) {
      if (const auto positioned = check_position(s); !positioned.legal) {
        return {positioned};
      }
      if (tech.cut_layers.contains(s.layer)) {
        if (cut) {
          return fail("multiple signal via cuts");
        }
        cut = &s;
      } else {
        bool matched = false;
        for (size_t i = 0; i < 2; ++i) {
          if (landings[i].layer == s.layer && !covered[i] && landings[i].rect.contains(s.rect)) {
            covered[i] = matched = true;
            break;
          }
        }
        if (!matched) {
          return fail("via metal not enclosed by route landing");
        }
      }
    }
    if (!cut || !covered[0] || !covered[1]) {
      return fail("missing via cut or metal");
    }
    for (const auto& s : shapes) {
      if (s.layer != cut->layer && !s.rect.contains(cut->rect)) {
        return fail("cut not enclosed by via metal");
      }
    }
    const auto& rule = tech.cut_layers.at(cut->layer);
    const std::array<int64_t, 2> cut_size{std::llround(cut->rect.xh - cut->rect.xl), std::llround(cut->rect.yh - cut->rect.yl)};
    // One cut of a LEF58 class counts as the CUTS of its class.
    std::shared_ptr<const Cut_rule_set> cut_rules;
    int cut_class = Cut_rule_set::no_class, equivalent_cuts = 1;
    try {
      cut_rules = compiled_cut_rules(rule, dbu);
      cut_class = cut_rules->class_of(cut_size);
      if (cut_class >= 0) {
        equivalent_cuts = cut_rules->classes[cut_class].cuts;
      }
    } catch (const std::invalid_argument&) {
      // signal_cut_spacing reports the unsupported text below.
    }
    // MINIMUMCUT: a wide landing needs more cuts than a signal via has.
    const auto width_um = [&](const Shape& s) { return std::min(s.rect.xh - s.rect.xl, s.rect.yh - s.rect.yl) / double(dbu); };
    const bool swapped = b < a;
    const std::string_view cls = cut_class < 0 ? std::string_view{} : cut_rules->classes[cut_class].name;
    if (minimum_cuts(tech, *std::min(a, b), *std::max(a, b), width_um(landings[swapped]), width_um(landings[!swapped]), cls) > equivalent_cuts) {
      return fail("MINIMUMCUT needs a multi-cut via");
    }
    const auto spacing = signal_cut_spacing(rule, dbu);
    if (!cut_rules) {
      return fail("unsupported signal cut rule");
    }
    if (cut_rules->classes.empty()) {
      const auto width = rule.width * dbu;
      if (!std::isfinite(width) || width <= 0 || cut_size[0] != width || cut_size[1] != width) {
        return fail("unsupported signal cut width");
      }
    } else if (cut_class == Cut_rule_set::illegal_orientation) {
      return fail("signal via cut orientation is illegal for its cut class");
    } else if (cut_class < 0) {
      return fail("signal via does not match a cut class");
    } else if (cut_rules->classes[cut_class].banned || cut_rules->classes[cut_class].banned_alone) {
      return fail("NOCUTCLASS forbids the cut class " + cut_rules->classes[cut_class].name);
    }
    // LEF58_MAXSPACING depends on the other cuts of the layout, not on the via: the router counts the vias it leaves
    // alone (Tech_cut::lonely).
    const auto overhang = [&](const Shape& landing) {
      return std::array<int64_t, 2>{std::llround(std::min(cut->rect.xl - landing.rect.xl, landing.rect.xh - cut->rect.xh)),
                                    std::llround(std::min(cut->rect.yl - landing.rect.yl, landing.rect.yh - cut->rect.yh))};
    };
    for (size_t i = 0; i < 2; ++i) {
      const auto& landing = landings[i];
      const auto layer = std::find(tech.routing_layers.begin(), tech.routing_layers.end(), landing.layer);
      const bool above = layer == std::max(a, b);
      if (!above && pin_below) {
        continue;
      }
      const std::array<int64_t, 2> extent{std::llround(landing.rect.xh - landing.rect.xl), std::llround(landing.rect.yh - landing.rect.yl)};
      const auto& metal = tech.layers.at(landing.layer);
      if (std::max(extent[0], extent[1]) < min_length_with_cut(metal.rules, dbu, above, cls, extent[metal.direction == "HORIZONTAL"])) {
        return fail("MINLENGTHWITHCUT on " + landing.layer);
      }
      // The other landing proves the exemptions of a PARALLEL enclosure that depend on its overhang.
      const auto enclosures = cut_enclosures(rule, dbu, cut_size, above, tech.layers.at(landing.layer), extent, {.other_overhang = overhang(landings[1 - i])});
      if (std::none_of(enclosures.begin(), enclosures.end(), [&](const auto& e) {
            return cut->rect.xl - landing.rect.xl >= e[0] && landing.rect.xh - cut->rect.xh >= e[0] && cut->rect.yl - landing.rect.yl >= e[1]
                   && landing.rect.yh - cut->rect.yh >= e[1];
          })) {
        return fail("signal cut enclosure");
      }
    }
    return {
        {true, {}},
        static_cast<size_t>(cut - shapes.data()), spacing
    };
  } catch (const std::exception& e) {
    return fail(e.what());
  }
}
}  // namespace

std::vector<Cut_layer_pair> cut_layer_pairs(const Technology& tech, const std::string& layer, int64_t dbu) {
  std::vector<Cut_layer_pair> out;
  for (const auto& [name, rule] : tech.cut_layers) {
    if (!has_cut_cross_rules(rule)) {
      continue;
    }
    for (const auto& other : cut_cross_layers(rule, dbu)) {
      const auto below = tech.cut_layers.find(other);
      if (below == tech.cut_layers.end() || (name != layer && other != layer)) {
        continue;
      }
      auto spacing = cut_cross_spacing(rule, other, below->second, dbu);
      if (!spacing.empty()) {
        out.push_back({name, other, std::move(spacing)});
      }
    }
  }
  return out;
}
namespace {
Cut_cross_spacing::Box box_of(const Rect& r) { return {std::llround(r.xl), std::llround(r.yl), std::llround(r.xh), std::llround(r.yh)}; }
}  // namespace
bool Cut_layer_pair::violated(const Shape& a, const Shape& b, bool one_net) const {
  return ((a.layer == upper && b.layer == lower) || (a.layer == lower && b.layer == upper)) && spacing.violated(box_of(a.rect), box_of(b.rect), one_net);
}

double ordinary_spacing(const Layer& layer) {
  const auto& rules = layer.rules;
  double spacing = 0;
  for (const auto& s : rules.spacing) {
    if (!s.range && !s.eol && !s.wrong_direction && s.distance > 0) {
      spacing = spacing == 0 ? s.distance : std::min(spacing, s.distance);
    }
  }
  if (const auto* table = rules.plain_parallel(); spacing == 0 && table && !table->spacing.empty() && !table->spacing.front().empty()) {
    spacing = table->spacing.front().front();
  }
  for (const auto& table : rules.two_widths) {
    if (table.plain()) {
      spacing = std::max(spacing, table.spacing(layer.width, layer.width, std::numeric_limits<double>::infinity()));
    }
  }
  return spacing;
}
Cut_enclosure_query landing_query(const Layer& layer, int64_t dbu, const std::array<int64_t, 2>& other, int64_t beside) {
  Cut_enclosure_query query;
  query.other_overhang = other;
  query.neighbour_clearance = int64_t(std::floor(ordinary_spacing(layer) * double(dbu) + 1e-6)) + beside;
  query.either_orientation = true;
  return query;
}
namespace {
// Overhang (x, y) of a rectangle around a cut: the smaller of its two sides.
std::array<int64_t, 2> overhang_of(const Rect& cut, const Rect& metal) {
  return {std::llround(std::min(cut.xl - metal.xl, metal.xh - cut.xh)), std::llround(std::min(cut.yl - metal.yl, metal.yh - cut.yh))};
}
}  // namespace
Rule_check landing_fits(const Technology& tech, int64_t dbu, const Placed_cut& at, const std::string& metal_layer, bool above, std::span<const Rect> metal,
                        std::span<const Rect> others, bool end_overhang_only) {
  const auto& layer = tech.layers.at(metal_layer);
  const auto& rule = tech.cut_layers.at(at.layer);
  const bool horizontal = layer.direction == "HORIZONTAL";
  const double x = (at.cut.xl + at.cut.xh) / 2, y = (at.cut.yl + at.cut.yh) / 2;
  if (!meets_cut_length(at.cut, metal, min_length_with_cut(layer.rules, dbu, above, at.cut_class, pin_width_through(metal, horizontal, x, y)))) {
    return {false, "MINLENGTHWITHCUT on " + metal_layer};
  }
  if (!concave_corners_fit(rule, dbu, above, at.cut, metal)) {
    return {false, "CONCAVECORNERS of " + at.layer + " on " + metal_layer};
  }
  auto query = landing_query(layer, dbu, overhang_of(at.cut, at.other_pad), overhang_of(at.cut, at.pad)[horizontal]);
  query.eol_end_overhang_only = end_overhang_only;
  const std::array<int64_t, 2> size{std::llround(at.cut.xh - at.cut.xl), std::llround(at.cut.yh - at.cut.yl)};
  if (const auto window = cut_parallel_window(rule, dbu, size, above)) {
    const double along = std::max(0., size[!horizontal] / 2. - window->length), across = size[horizontal] / 2. + window->within;
    const auto seen = (horizontal ? Rect{-along, -across, along, across} : Rect{-across, -along, across, along}).translated(x, y);
    query.no_neighbour = std::ranges::none_of(others, [&](const auto& other) { return other.overlaps(seen); });
  }
  if (!cut_enclosed(rule, dbu, above, layer, at.cut, metal, query)) {
    return {false, "enclosure of " + at.layer + " by " + metal_layer};
  }
  return {true, {}};
}
std::optional<int64_t> landing_reach(const Technology& tech, int64_t dbu, std::span<const Shape> via_shapes, const std::string& metal_layer, double width) {
  const Shape *cut = nullptr, *pad = nullptr, *other = nullptr;
  for (const auto& s : via_shapes) {
    (tech.cut_layers.contains(s.layer) ? cut : s.layer == metal_layer ? pad : other) = &s;
  }
  if (!cut || !pad || !other || !tech.layers.contains(metal_layer)) {
    return {};
  }
  const auto rank = [&](const Shape& s) { return std::ranges::find(tech.routing_layers, s.layer); };
  const bool above = rank(*pad) > rank(*other);
  const auto& layer = tech.layers.at(metal_layer);
  const auto& rule = tech.cut_layers.at(cut->layer);
  const int along = layer.direction == "HORIZONTAL" ? 0 : 1, across = 1 - along;
  const std::array<int64_t, 2> size{std::llround(cut->rect.xh - cut->rect.xl), std::llround(cut->rect.yh - cut->rect.yl)};
  const auto [lo, hi] = along == 0 ? std::pair{pad->rect.xl, pad->rect.xh} : std::pair{pad->rect.yl, pad->rect.yh};
  const auto pad_reach = int64_t(std::ceil(std::max(-lo, hi)));
  // The wire is longer than wide by an amount that is not known here: a LENGTH alternative is not counted on.
  std::array<int64_t, 2> extent;
  extent[across] = std::llround(width);
  extent[along] = std::max(2 * pad_reach, extent[across] + 1);
  const int64_t beside = (extent[across] - size[across]) / 2;
  try {
    auto query = landing_query(layer, dbu, overhang_of(cut->rect, other->rect), beside);
    query.either_orientation = false;
    query.on_center_line = true;
    const auto overhang = overhang_along(rule, dbu, size, above, layer, extent, beside, query);
    if (!overhang) {
      return {};
    }
    const auto classes = compiled_cut_rules(rule, dbu);
    const int cls = classes->class_of(size);
    const auto length = min_length_with_cut(layer.rules, dbu, above, cls < 0 ? std::string_view{} : classes->classes[cls].name, width);
    const auto reach = std::max({pad_reach, (size[along] + 1) / 2 + *overhang, (length + 1) / 2});
    const auto grid = manufacturing_grid_dbu(tech, dbu).value_or(1);
    return (reach + grid - 1) / grid * grid;
  } catch (const std::invalid_argument&) {
    return {};  // check_signal_via() reports the text
  }
}

Signal_via_intrinsic_check check_signal_via_intrinsics(const Technology& tech, int64_t dbu, std::span<const Shape> via_shapes,
                                                       const std::array<Shape, 2>& landings, bool pin_below) {
  return check_intrinsics(tech, dbu, via_shapes, landings, [](const Shape&) { return Rule_check{true, {}}; }, pin_below);
}

Rule_check check_signal_via(const Technology& tech, const Floorplan& fp, const Signal_metal_rules& rules, const Routing_occupancy& occupancy,
                            const Route_via& via, int64_t x, int64_t y, const std::array<Shape, 2>& landings, const std::string& own_net,
                            std::span<const Shape> owner_union) {
  const auto fail = [](const std::string& message) { return Rule_check{false, message}; };
  if (fp.dbu <= 0 || fp.dbu > INT32_MAX || x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX) {
    return fail("invalid via units/position");
  }
  if (const auto layers = check_landing_layers(tech, landings); !layers.legal) {
    return layers;
  }
  if (!owner_union.empty()) {
    for (const auto& landing : landings) {
      if (const auto context = check_metal_union_context(landing, owner_union); !context.legal) {
        return context;
      }
    }
  }
  if (std::any_of(fp.vias.begin(), fp.vias.end(), [&](const auto& local) { return local.name == via.name; })) {
    return fail("DEF overrides LEF signal via");
  }
  const auto grid = manufacturing_grid_dbu(tech, fp.dbu);
  if (!grid) {
    return fail("invalid manufacturing grid");
  }
  if (x % *grid || y % *grid) {
    return fail("off-grid via origin");
  }
  try {
    auto shapes = via_geometry(tech, fp, via);
    for (auto& shape : shapes) {
      shape.rect = shape.rect.translated(x, y);
    }
    const auto intrinsic = check_intrinsics(tech, fp.dbu, shapes, landings, [&](const Shape& shape) {
      for (auto v : {shape.rect.xl, shape.rect.yl, shape.rect.xh, shape.rect.yh}) {
        if (v < INT32_MIN || v > INT32_MAX || std::llround(v) % *grid) {
          return fail("off-grid via geometry");
        }
      }
      if (!fp.die.contains(shape.rect)) {
        return fail("via outside die");
      }
      return Rule_check{true, {}};
    });
    if (!intrinsic.check.legal) {
      return intrinsic.check;
    }
    const auto& cut = shapes[intrinsic.cut_index];
    if (tech.width_via_rules.contains(cut.layer)) {
      const auto width = [&](const Shape& s) { return std::min(s.rect.xh - s.rect.xl, s.rect.yh - s.rect.yl) / fp.dbu; };
      const bool ordered = std::ranges::find(tech.routing_layers, landings[0].layer) < std::ranges::find(tech.routing_layers, landings[1].layer);
      if (!mapped_via(tech, cut.layer, width(landings[ordered ? 0 : 1]), width(landings[ordered ? 1 : 0]), false, via.name).value_or(true)) {
        return fail("metal width via map");
      }
    }
    // Same-net cuts still need spacing. A trial cannot reuse an existing cut
    // implicitly; shared via reuse is an explicit routing-graph operation.
    const auto cut_reach = std::max(intrinsic.cut_spacing, rules.obstruction_clearance(cut.layer));
    std::vector<size_t> hits;  // reused by every query below
    occupancy.query_into(hits, cut.layer, cut.rect, cut_reach);
    for (auto id : hits) {
      if (violates_cut_spacing(occupancy.shape_at(id), cut.rect, intrinsic.cut_spacing, fp.dbu, tech.clearance_measure)) {
        return fail("signal cut spacing");
      }
    }
    // Inter-layer cut spacing: the cuts of the cut layer below, and of the one above when its rules name this one.
    for (const auto& pair : cut_layer_pairs(tech, cut.layer, fp.dbu)) {
      const auto& other_layer = pair.upper == cut.layer ? pair.lower : pair.upper;
      occupancy.query_into(hits, other_layer, cut.rect, pair.spacing.reach());
      for (auto id : hits) {
        if (pair.spacing.violated(box_of(cut.rect), box_of(occupancy.rect_at(id)), !own_net.empty() && occupancy.net_at(id) == own_net)) {
          return fail("signal cut spacing to " + other_layer);
        }
      }
    }
    for (const auto& landing : landings) {
      const auto valid = rules.rectangle(landing);
      if (!valid.legal) {
        return valid;
      }
      if (!fp.die.contains(landing.rect)) {
        return fail("landing outside die");
      }
      const auto clearance = rules.clearance(landing.layer);
      if (!clearance) {
        return fail("unsupported landing spacing rules");
      }
      occupancy.query_into(hits, landing.layer, landing.rect, *clearance, own_net);
      for (auto id : hits) {
        const auto separated = rules.spacing_with_union(landing, occupancy.shape_at(id), owner_union);
        if (!separated.legal) {
          return separated;
        }
      }
    }
  } catch (const std::exception& e) {
    return fail(e.what());
  }
  return {true, {}};
}
bool Signal_cut_set::add(const Route_via& via, int64_t x, int64_t y) {
  for (const auto& shape : via_geometry(tech_, frame_, via)) {
    const auto rule = tech_.cut_layers.find(shape.layer);
    if (rule == tech_.cut_layers.end()) {
      continue;
    }
    auto spacing = spacing_.find(shape.layer);
    if (spacing == spacing_.end()) {
      spacing = spacing_.emplace(shape.layer, signal_cut_spacing(rule->second, frame_.dbu)).first;
    }
    const Shape cut{shape.layer, shape.rect.translated(x, y)};
    auto pairs = pairs_.find(shape.layer);
    if (pairs == pairs_.end()) {
      pairs = pairs_.emplace(shape.layer, cut_layer_pairs(tech_, shape.layer, frame_.dbu)).first;
    }
    for (const auto& old : cuts_) {
      if (old.layer == cut.layer && violates_cut_spacing(old.rect, cut.rect, spacing->second, tech_.clearance_measure)) {
        return false;
      }
      if (std::ranges::any_of(pairs->second, [&](const auto& pair) { return pair.violated(cut, old, true); })) {
        return false;
      }
    }
    cuts_.push_back(cut);
  }
  return true;
}
}  // namespace livehd::physical
