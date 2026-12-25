// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "power_grid_vias.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>
#include <stdexcept>

#include "inou/lefdef/cut_rules.hpp"

namespace livehd::placement {
namespace {
namespace ph = physical;
using ph::cut_classes;
using ph::cut_enclosures;
using ph::cut_table_spacing;
using ph::exact_units;
struct Candidate {
  std::string name, cut, rule;
  std::array<int64_t, 2> size{}, pitch{};
  std::array<int64_t, 4> enc{};
  std::optional<std::array<double, 2>> lower_width, upper_width;
  bool generated = false;
  // LEF58_ARRAYSPACING: a via with this many rows and columns keeps this distance between all its cuts.
  int array_cuts = 0;
  int64_t array_distance = 0;
};
std::array<int64_t, 2> enclosure(const ph::Via_rule_layer& layer, const ph::Layer& metal, int64_t dbu) {
  const auto e = layer.enclosure.value_or(std::array<double, 2>{0, 0});
  auto x = exact_units(e[0], dbu), y = exact_units(e[1], dbu);
  if ((metal.direction == "VERTICAL" && x > y) || (metal.direction == "HORIZONTAL" && x < y)) {
    std::swap(x, y);
  }
  return {x, y};
}
std::optional<Pg_via_array> build(Candidate c, const ph::Technology& tech, int64_t dbu, const Pg_via_request& req, bool apply_enclosures = true) {
  // Followpins can run against the LEF preferred direction. Extend enclosures across the actual strap width.
  const bool lower_vertical = req.lower_size[0] < req.lower_size[1];
  const bool upper_vertical = req.upper_size[0] < req.upper_size[1];
  const auto width_matches
      = [&](const auto& rule, int64_t width) { return !rule || (double(width) / dbu >= (*rule)[0] - 1e-12 && double(width) / dbu <= (*rule)[1] + 1e-12); };
  if (!width_matches(c.lower_width, req.lower_size[lower_vertical ? 0 : 1]) || !width_matches(c.upper_width, req.upper_size[upper_vertical ? 0 : 1])) {
    return {};
  }
  const auto mapped
      = ph::mapped_via(tech, c.cut, double(req.lower_size[lower_vertical ? 0 : 1]) / dbu, double(req.upper_size[upper_vertical ? 0 : 1]) / dbu, true, c.name);
  if (mapped && (!*mapped || c.generated)) {
    return {};
  }
  if (apply_enclosures) {
    // Enclosure alternatives reuse this validated candidate. Re-parsing the
    // LEF58 tables for each recursive alternative dominated the macro probe.
    const auto& cut = tech.cut_layers.at(c.cut);
    const auto classes = cut_classes(cut, dbu);
    auto table = cut_table_spacing(cut, dbu);
    const auto rules = ph::compiled_cut_rules(cut, dbu);
    const int cut_class = rules->class_of(c.size);
    int64_t spacing = ph::conditional_cut_spacing_bound(cut, dbu, cut_class);
    for (const auto& rule : rules->arrays) {
      if (rule.cut_class < 0 || cut_class < 0 || rule.cut_class == cut_class) {
        c.array_cuts = c.array_distance > 0 ? std::min(c.array_cuts, rule.cuts) : rule.cuts;
        c.array_distance = std::max(c.array_distance, rule.distance);
      }
    }
    for (double s : cut.spacing) {
      spacing = std::max(spacing, exact_units(s, dbu));
    }
    for (const auto& feature : cut.unsupported) {
      if (feature != "ENCLOSURE" && !(feature.starts_with("PROPERTY ") && ph::accepted_cut_property(std::string_view(feature).substr(9)))) {
        throw std::invalid_argument("unsupported PG cut layer rule: " + feature);
      }
    }
    if (table) {
      // A class holds a cut in either orientation unless its ORIENT says otherwise.
      if (cut_class < 0) {
        return {};
      }
      spacing = std::max(spacing, *table);
    }
    if (spacing) {
      c.pitch = {c.size[0] + spacing, c.size[1] + spacing};
    }
    if (c.pitch[0] < c.size[0] || c.pitch[1] < c.size[1] || c.pitch[0] == 0 || c.pitch[1] == 0) {
      throw std::invalid_argument("PG via has no supported cut pitch");
    }
    for (int axis = 0; axis < 2; ++axis) {
      c.pitch[axis] = std::max(c.pitch[axis], req.least_pitch[axis]);
    }
    const auto lower = cut_enclosures(cut, dbu, classes, c.size, false, tech.layers.at(req.lower), req.lower_size, ph::Cut_enclosure_policy::pdngen);
    const auto upper = cut_enclosures(cut, dbu, classes, c.size, true, tech.layers.at(req.upper), req.upper_size, ph::Cut_enclosure_policy::pdngen);
    std::optional<Pg_via_array> best;
    for (const auto& lo : lower) {
      for (const auto& hi : upper) {
        auto variant = c;
        for (int k = 0; k < 2; ++k) {
          variant.enc[k] = std::max(c.enc[k], lo[k]);
          variant.enc[k + 2] = std::max(c.enc[k + 2], hi[k]);
        }
        auto array = build(variant, tech, dbu, req, false);
        if (array && (!best || array->rows * array->columns > best->rows * best->columns)) {
          best = std::move(array);
        }
      }
    }
    return best;
  }
  std::array<int64_t, 2> count{}, room{};
  const auto fitting = [&](int axis, int64_t pitch) {
    const int64_t all = 1 + (room[axis] - c.size[axis]) / pitch;
    return req.most_cuts[axis] > 0 ? std::min(all, req.most_cuts[axis]) : all;
  };
  for (int axis = 0; axis < 2; ++axis) {
    const auto own = std::min(req.lower_size[axis] - 2 * c.enc[axis], req.upper_size[axis] - 2 * c.enc[axis + 2]);
    auto available = own;
    if (req.lower_fixed || req.upper_fixed) {
      // At a pin contact, keep both via enclosures inside the crossing window.
      // This also avoids an overhanging upper pad at the end of a fixed pin.
      available = std::min(available, std::min(req.lower_size[axis], req.upper_size[axis]) - 2 * std::max(c.enc[axis], c.enc[axis + 2]));
      // If the crossing window is too narrow, each enclosure can still fit on its own metal.
      // The wider pad overhangs the pin along the strap.
      if (available < c.size[axis]) {
        available = own;
      }
    }
    if (available < c.size[axis]) {
      return {};
    }
    room[axis] = available;
    count[axis] = mapped ? 1 : fitting(axis, c.pitch[axis]);
  }
  if (c.array_cuts > 0 && std::min(count[0], count[1]) >= c.array_cuts) {
    // An array with fewer rows or columns than that has no such distance. Take the choice with more cuts.
    std::array<int64_t, 2> apart{}, pitch{};
    for (int axis = 0; axis < 2; ++axis) {
      pitch[axis] = std::max(c.pitch[axis], c.size[axis] + c.array_distance);
      apart[axis] = fitting(axis, pitch[axis]);
    }
    auto narrow = count;
    narrow[count[0] > count[1]] = c.array_cuts - 1;
    if (narrow[0] * narrow[1] > apart[0] * apart[1]) {
      count = narrow;
    } else {
      count = apart;
      c.pitch = pitch;
    }
  }
  // An array lies around its origin, where one of an odd size has no place on the DBU grid: the next wider pitch has one.
  for (int axis = 0; axis < 2; ++axis) {
    if (c.size[axis] % 2 == 0 && (count[axis] - 1) * c.pitch[axis] % 2 != 0) {
      const auto grid = ph::manufacturing_grid_dbu(tech, dbu).value_or(1);
      c.pitch[axis] += grid % 2 != 0 ? grid : 1;
      count[axis] = std::min(count[axis], fitting(axis, c.pitch[axis]));
    }
  }
  if (count[0] > 1000000 || count[1] > 1000000 / count[0]) {
    throw std::invalid_argument("oversized PG via array");
  }
  // LEF58 cut class of the cuts: ORIENT can forbid this cut, one cut counts as the CUTS of its class, and
  // MAXSPACING keeps a cut from standing alone.
  ph::Cut_array array{{}, 1, count, c.pitch, c.size, dbu};
  std::shared_ptr<const ph::Cut_rule_set> rules;
  if (const auto layer = tech.cut_layers.find(c.cut); layer != tech.cut_layers.end()) {
    rules = ph::compiled_cut_rules(layer->second, dbu);
    const int cut_class = rules->class_of(c.size);
    if (cut_class == ph::Cut_rule_set::illegal_orientation) {
      return {};
    }
    if (cut_class >= 0) {
      if (rules->classes[cut_class].banned || (rules->classes[cut_class].banned_alone && count[0] * count[1] == 1)) {
        return {};
      }
      array.cuts_per_site = rules->classes[cut_class].cuts;
      array.cut_class = rules->classes[cut_class].name;
    }
    if (const auto lonely = rules->lonely_distance(cut_class)) {
      const auto near = [&](int axis) { return count[axis] > 1 && c.pitch[axis] - c.size[axis] <= *lonely; };
      if (!near(0) && !near(1)) {
        return {};
      }
    }
  }
  const auto runs_through = [&](const std::string& layer, const std::array<int64_t, 2>& size, bool upper) {
    const auto [width, length] = std::minmax(size[0], size[1]);
    return length >= ph::min_length_with_cut(tech.layers.at(layer).rules, dbu, upper, array.cut_class, double(width));
  };
  // The landing between two vias of a stack gets its length from the grid.
  if ((!req.lower_internal && !runs_through(req.lower, req.lower_size, false)) || (!req.upper_internal && !runs_through(req.upper, req.upper_size, true))) {
    return {};
  }
  // MINIMUMCUT: a strap wider than the rule width takes at least that many cuts, or no via at this crossing.
  if (!ph::meets_minimum_cuts(tech, req.lower, req.upper, double(std::min(req.lower_size[0], req.lower_size[1])) / double(dbu),
                              double(std::min(req.upper_size[0], req.upper_size[1])) / double(dbu), array)) {
    return {};
  }
  std::array<int64_t, 2> span{(count[0] - 1) * c.pitch[0] + c.size[0], (count[1] - 1) * c.pitch[1] + c.size[1]};
  if (span[0] % 2 || span[1] % 2) {
    throw std::invalid_argument("PG via array requires even dimensions");
  }
  for (int metal = 0; metal < 2; ++metal) {
    const bool internal = metal == 0 ? req.lower_internal : req.upper_internal;
    const auto& size = metal == 0 ? req.lower_size : req.upper_size;
    const int axis = (metal == 0 ? lower_vertical : upper_vertical) ? 0 : 1;
    if (!internal && !(metal == 0 ? req.lower_fixed : req.upper_fixed)) {
      c.enc[2 * metal + axis] = std::max(c.enc[2 * metal + axis], (size[axis] - span[axis]) / 2);
    }
  }
  Pg_via_array out;
  out.layers = {req.lower, c.cut, req.upper};
  out.rows = count[1];
  out.columns = count[0];
  out.cut_size = c.size;
  out.cut_pitch = c.pitch;
  out.via.name = "LHD_PG_" + c.name + "_" + std::to_string(count[1]) + "_" + std::to_string(count[0]);
  for (auto v : c.pitch) {
    out.via.name += "_" + std::to_string(v);
  }
  for (auto v : c.enc) {
    out.via.name += "_" + std::to_string(v);
  }
  if (c.generated) {
    ph::Generated_via g;
    g.rule = c.rule;
    g.layers = out.layers;
    g.cut_size = c.size;
    g.cut_spacing = {c.pitch[0] - c.size[0], c.pitch[1] - c.size[1]};
    g.row_col = std::array{count[1], count[0]};
    g.enclosure = c.enc;
    out.via.generated = g;
  } else {
    for (int metal = 0; metal < 2; ++metal) {
      out.via.shapes.push_back({
          out.layers[metal * 2],
          {double(-span[0] / 2 - c.enc[2 * metal]), double(-span[1] / 2 - c.enc[2 * metal + 1]), double(span[0] / 2 + c.enc[2 * metal]),
                              double(span[1] / 2 + c.enc[2 * metal + 1])}
      });
    }
    for (int64_t row = 0; row < count[1]; ++row) {
      for (int64_t col = 0; col < count[0]; ++col) {
        const auto x = -span[0] / 2 + col * c.pitch[0], y = -span[1] / 2 + row * c.pitch[1];
        out.via.shapes.push_back({
            c.cut, {double(x), double(y), double(x + c.size[0]), double(y + c.size[1])}
        });
      }
    }
  }
  return out;
}
}  // namespace
Pg_via_array make_pg_via(const ph::Technology& tech, int64_t dbu, const Pg_via_request& req) {
  if (dbu <= 0 || !tech.layers.contains(req.lower) || !tech.layers.contains(req.upper) || req.lower == req.upper) {
    throw std::invalid_argument("invalid PG via layer pair/DBU");
  }
  for (auto size : {req.lower_size, req.upper_size}) {
    for (auto v : size) {
      if (v <= 0 || v > std::numeric_limits<int32_t>::max()) {
        throw std::invalid_argument("invalid PG via available metal extent");
      }
    }
  }
  std::optional<Pg_via_array> best;
  long double best_area = -1;
  const auto consider = [&](const Candidate& c) {
    auto candidate = build(c, tech, dbu, req);
    if (candidate) {
      const long double area = static_cast<long double>(candidate->rows) * candidate->columns * c.size[0] * c.size[1];
      if (area > best_area) {
        best_area = area;
        best = std::move(candidate);
      }
    }
  };
  for (const auto& [name, rule] : tech.via_rules) {
    if (!rule.generate || !rule.unsupported.empty() || rule.layers.size() != 3) {
      continue;
    }
    const ph::Via_rule_layer *lower = nullptr, *upper = nullptr, *cut = nullptr;
    for (const auto& layer : rule.layers) {
      if (layer.name == req.lower) {
        lower = &layer;
      } else if (layer.name == req.upper) {
        upper = &layer;
      } else if (tech.cut_layers.contains(layer.name)) {
        cut = &layer;
      }
    }
    if (!lower || !upper || !cut || !cut->cut || !cut->spacing) {
      continue;
    }
    Candidate c;
    c.name = name;
    c.rule = name;
    c.cut = cut->name;
    c.generated = true;
    c.size = {exact_units(cut->cut->xh - cut->cut->xl, dbu), exact_units(cut->cut->yh - cut->cut->yl, dbu)};
    c.pitch = {exact_units((*cut->spacing)[0], dbu), exact_units((*cut->spacing)[1], dbu)};
    const auto a = enclosure(*lower, tech.layers.at(req.lower), dbu), b = enclosure(*upper, tech.layers.at(req.upper), dbu);
    c.enc = {a[0], a[1], b[0], b[1]};
    c.lower_width = lower->width;
    c.upper_width = upper->width;
    consider(c);
  }
  if (best) {
    return *best;
  }
  for (const auto& [name, via] : tech.vias) {
    if (!via.unsupported.empty() || via.shapes.size() != 3) {
      continue;
    }
    const ph::Shape *lower = nullptr, *upper = nullptr, *cut = nullptr;
    for (const auto& shape : via.shapes) {
      if (shape.layer == req.lower) {
        lower = &shape;
      } else if (shape.layer == req.upper) {
        upper = &shape;
      } else if (tech.cut_layers.contains(shape.layer)) {
        cut = &shape;
      }
    }
    if (!lower || !upper || !cut) {
      continue;
    }
    Candidate c;
    c.name = name;
    c.cut = cut->layer;
    c.size = {exact_units(cut->rect.xh - cut->rect.xl, dbu), exact_units(cut->rect.yh - cut->rect.yl, dbu)};
    if (std::abs(cut->rect.xh + cut->rect.xl) > 1e-12 || std::abs(cut->rect.yh + cut->rect.yl) > 1e-12) {
      throw std::invalid_argument("off-center PG fixed via is unsupported");
    }
    int metal = 0;
    for (const auto* shape : {lower, upper}) {
      const auto& r = shape->rect;
      c.enc[2 * metal] = std::max(exact_units(cut->rect.xl - r.xl, dbu), exact_units(r.xh - cut->rect.xh, dbu));
      c.enc[2 * metal + 1] = std::max(exact_units(cut->rect.yl - r.yl, dbu), exact_units(r.yh - cut->rect.yh, dbu));
      ++metal;
    }
    consider(c);
  }
  if (!best) {
    throw Pg_via_no_fit("no supported PG via fits between " + req.lower + " and " + req.upper + " (available DBU " + std::to_string(req.lower_size[0]) + "x"
                        + std::to_string(req.lower_size[1]) + ", " + std::to_string(req.upper_size[0]) + "x" + std::to_string(req.upper_size[1]) + ")");
  }
  return *best;
}
}  // namespace livehd::placement
