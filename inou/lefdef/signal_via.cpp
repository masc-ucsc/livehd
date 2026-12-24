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
                                            const Check_position& check_position, int64_t* required_pin_length = nullptr) {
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
      const std::array<int64_t, 2> extent{std::llround(landing.rect.xh - landing.rect.xl), std::llround(landing.rect.yh - landing.rect.yl)};
      const auto length = min_length_with_cut(tech.layers.at(landing.layer).rules, dbu, above, cls);
      if (!above && required_pin_length) {
        *required_pin_length = length;
      } else if (std::max(extent[0], extent[1]) < length) {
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

Signal_via_intrinsic_check check_signal_via_intrinsics(const Technology& tech, int64_t dbu, std::span<const Shape> via_shapes,
                                                       const std::array<Shape, 2>& landings, int64_t* required_pin_length) {
  return check_intrinsics(tech, dbu, via_shapes, landings, [](const Shape&) { return Rule_check{true, {}}; }, required_pin_length);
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
      for (const auto& pair : pairs->second) {
        if (old.layer == (pair.upper == cut.layer ? pair.lower : pair.upper) && pair.spacing.violated(box_of(cut.rect), box_of(old.rect), true)) {
          return false;
        }
      }
    }
    cuts_.push_back(cut);
  }
  return true;
}
}  // namespace livehd::physical
