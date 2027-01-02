// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "routing_rules.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <tuple>

#include "cut_rules.hpp"
#include "index_union_find.hpp"
#include "routing_geometry.hpp"
#include "routing_occupancy.hpp"

namespace livehd::physical {
namespace {
Rule_check reject(std::string reason) { return {false, std::move(reason)}; }
Rule_check supported(const Technology& tech, int64_t dbu, const Shape& shape) {
  if (dbu <= 0 || dbu > std::numeric_limits<int32_t>::max() || !integral_dbu(shape.rect) || shape.rect.empty()) {
    return reject("invalid metal rectangle or DBU");
  }
  const auto it = tech.layers.find(shape.layer);
  if (it == tech.layers.end() || !it->second.rules.loaded) {
    return reject("missing metal rule model: " + shape.layer);
  }
  const auto& rules = it->second.rules;
  if (!rules.unsupported.empty()) {
    return reject("unsupported metal rule: " + *rules.unsupported.begin());
  }
  if (!rules.properties.empty()) {
    return reject("unsupported metal property: " + rules.properties.begin()->first);
  }
  return {true, {}};
}
double width(const Rect& r) { return std::min(r.xh - r.xl, r.yh - r.yl); }
bool wrong_way(const Rect& r, const std::string& direction) {
  return direction == "HORIZONTAL" ? r.xh - r.xl < r.yh - r.yl : direction == "VERTICAL" && r.xh - r.xl > r.yh - r.yl;
}
bool number(double x) { return std::isfinite(x) && x >= 0; }
// LEF58 wrong-direction spacing separates edges perpendicular to the preferred direction, wire ends included.
// Two such edges conflict when they face each other with a projection longer than PRL (zero when absent).
// NONEOL exempts a pair in which either edge is shorter than its width.
bool wrong_direction_conflict(const Metal_spacing& rule, const std::string& direction, const Rect& a, const Rect& b, int64_t dbu) {
  const bool horizontal = direction == "HORIZONTAL";
  if (!horizontal && direction != "VERTICAL") {
    return false;
  }
  const auto& wrong = *rule.wrong_direction;
  const double gap = horizontal ? std::max(a.xl - b.xh, b.xl - a.xh) : std::max(a.yl - b.yh, b.yl - a.yh);
  const double overlap = horizontal ? std::min(a.yh, b.yh) - std::max(a.yl, b.yl) : std::min(a.xh, b.xh) - std::max(a.xl, b.xl);
  const double edge_a = horizontal ? a.yh - a.yl : a.xh - a.xl, edge_b = horizontal ? b.yh - b.yl : b.xh - b.xl;
  if (gap < 0 || overlap < 0 || overlap <= wrong.prl.value_or(0) * dbu + 1e-9) {
    return false;
  }
  if (wrong.non_eol_width && std::min(edge_a, edge_b) < rule_dbu(*wrong.non_eol_width, dbu)) {
    return false;
  }
  return gap < rule_dbu(rule.distance, dbu);
}
// How two rectangles face each other along x and along y: the gap between them, how far they run beside that gap, and
// their extents. A negative gap or run is an overlap or an offset.
struct Facing {
  std::array<double, 2> gap, run;
  std::array<double, 2> size_a, size_b;
  Facing(const Rect& a, const Rect& b)
      : gap{std::max(a.xl - b.xh, b.xl - a.xh), std::max(a.yl - b.yh, b.yl - a.yh)}
      , run{std::min(a.yh, b.yh) - std::max(a.yl, b.yl), std::min(a.xh, b.xh) - std::max(a.xl, b.xl)}
      , size_a{a.xh - a.xl, a.yh - a.yl}
      , size_b{b.xh - b.xl, b.yh - b.yl} {}
  // The shorter of the two edges that face each other along the axis.
  double shorter_edge(size_t axis) const { return std::min(size_a[1 - axis], size_b[1 - axis]); }
};
bool different_masks(const Shape& a, const Shape& b) {
  return a.obstruction_rule.mask && b.obstruction_rule.mask && a.obstruction_rule.mask != b.obstruction_rule.mask;
}
// The axis of the preferred direction: 0 for x, 1 for y.
std::optional<size_t> preferred_axis(const std::string& direction) {
  return direction == "HORIZONTAL" ? std::optional<size_t>(0) : direction == "VERTICAL" ? std::optional<size_t>(1) : std::nullopt;
}
// EXCEPTEOL of a spacing table: the pair faces through a wire end, which has its own rules.
bool faces_through_end(const std::optional<double>& end, const Facing& pair, int64_t dbu) {
  for (size_t axis = 0; end && axis < 2; ++axis) {
    if (pair.gap[axis] >= 0 && pair.run[axis] > 0) {
      return pair.shorter_edge(axis) < rule_dbu(*end, dbu);
    }
  }
  return false;
}
// The largest distance a parallel-run table asks from this pair.
double table_spacing(const Parallel_spacing& table, double width, double run, double gap, int64_t dbu) {
  double required = 0;
  for (size_t i = 0; i < table.widths.size(); ++i) {
    for (size_t j = 0; j < table.lengths.size(); ++j) {
      // Include the first entry even below its threshold; higher entries
      // apply at their threshold (conservative at strict LEF boundaries).
      if ((i != 0 && width < rule_dbu(table.widths[i], dbu)) || (j != 0 && run < rule_dbu(table.lengths[j], dbu))) {
        continue;
      }
      const auto distance = rule_dbu(table.spacing[i][j], dbu);
      if (i < table.except_within.size() && table.except_within[i]) {
        const double low = rule_dbu((*table.except_within[i])[0], dbu), high = rule_dbu((*table.except_within[i])[1], dbu);
        if (high < distance && run > 0 && gap >= low && gap < high) {
          continue;
        }
      }
      required = std::max(required, distance);
    }
  }
  return required;
}
// The distance a span-length table asks between two objects this far apart: both spans and the run select entries.
double span_spacing(const Span_spacing& table, double gap, double run, double span_a, double span_b, double edge) {
  const auto column = std::ranges::count_if(table.projections, [&](double length) { return run > length + 1e-9; });
  if (gap < 0 || column == 0) {
    return 0;
  }
  const auto row_of = [&](double span) {
    const auto above = std::ranges::count_if(table.rows, [&](const auto& row) { return span > row.span + 1e-9; });
    return size_t(std::max<std::ptrdiff_t>(above, 1) - 1);
  };
  const std::array<size_t, 2> index{row_of(span_a), row_of(span_b)};
  const auto entry = [&](size_t i) { return table.rows[index[i]].spacing[column - 1]; };
  if (entry(0) == 0 || entry(1) == 0) {
    return 0;  // such a wire has no constraint at this run length
  }
  // Distances that are legal although smaller than the entry.
  const auto& first = table.rows[index[0]];
  if (index[0] == index[1] && first.self_exact && gap == *first.self_exact) {
    return 0;
  }
  for (size_t i = 0; i < 2; ++i) {
    const auto& row = table.rows[index[i]];
    if (index[1 - i] == 0 && ((row.exact && gap == *row.exact) || (row.to_min_span && gap >= *row.to_min_span))) {
      return 0;
    }
  }
  for (const auto& exact : table.exact) {
    if (((span_a == exact.first && span_b == exact.second) || (span_b == exact.first && span_a == exact.second)) && run > exact.projection + 1e-9
        && std::ranges::contains(exact.distances, gap)) {
      return 0;
    }
  }
  const bool through_end = table.except_end && edge < *table.except_end;
  double required = 0;
  for (size_t i = 0; i < 2; ++i) {
    const auto& row = table.rows[index[i]];
    required = std::max(required, through_end && row.except_ends ? row.end_spacing.value_or(0) : entry(i));
  }
  return required;
}
bool valid_table(const Parallel_spacing& table) {
  return !table.widths.empty() && !table.lengths.empty() && table.spacing.size() == table.widths.size() && std::ranges::is_sorted(table.widths)
         && std::ranges::is_sorted(table.lengths) && std::ranges::all_of(table.widths, number)
         && std::ranges::all_of(table.lengths, [](double x) { return std::isfinite(x); })
         && std::ranges::all_of(table.spacing, [&](const auto& row) { return row.size() == table.lengths.size() && std::ranges::all_of(row, number); });
}
}  // namespace
Outlines metal_outlines(std::span<const Rect> metal) {
  Outlines out;
  std::vector<double> xs, ys;
  for (const auto& r : metal) {
    if (!r.empty()) {
      xs.insert(xs.end(), {r.xl, r.xh});
      ys.insert(ys.end(), {r.yl, r.yh});
    }
  }
  for (auto* v : {&xs, &ys}) {
    std::ranges::sort(*v);
    v->erase(std::unique(v->begin(), v->end()), v->end());
  }
  if (xs.empty()) {
    return out;
  }
  // Cells of the grid that all edges make, with a border of empty ones.
  const size_t columns = xs.size() + 1, lines = ys.size() + 1;
  std::vector<uint8_t> filled(columns * lines, 0);
  const auto at = [&](size_t x, size_t y) -> uint8_t& { return filled[y * columns + x]; };
  const auto index = [](const std::vector<double>& v, double value) { return size_t(std::ranges::lower_bound(v, value) - v.begin()); };
  for (const auto& r : metal) {
    if (r.empty()) {
      continue;
    }
    for (size_t y = index(ys, r.yl), top = index(ys, r.yh); y < top; ++y) {
      for (size_t x = index(xs, r.xl), right = index(xs, r.xh); x < right; ++x) {
        at(x + 1, y + 1) = 1;
      }
    }
  }
  // Every cell side between metal and empty space is a step with the metal on its left. Direction 0 is east, 1 north, 2 west and
  // 3 south; steps are kept by the grid point they start at.
  enum : uint8_t { none, open, used };
  std::vector<std::array<uint8_t, 4>> steps(columns * lines, {none, none, none, none});
  const auto point = [&](size_t x, size_t y) { return y * columns + x; };
  for (size_t y = 1; y + 1 < lines; ++y) {
    for (size_t x = 1; x + 1 < columns; ++x) {
      if (!at(x, y)) {
        continue;
      }
      out.area += (xs[x] - xs[x - 1]) * (ys[y] - ys[y - 1]);
      if (!at(x, y - 1)) {
        steps[point(x - 1, y - 1)][0] = open;
      }
      if (!at(x + 1, y)) {
        steps[point(x, y - 1)][1] = open;
      }
      if (!at(x, y + 1)) {
        steps[point(x, y)][2] = open;
      }
      if (!at(x - 1, y)) {
        steps[point(x - 1, y)][3] = open;
      }
    }
  }
  for (size_t start = 0; start < steps.size(); ++start) {
    for (size_t turn = 0; turn < 4; ++turn) {
      if (steps[start][turn] != open) {
        continue;
      }
      Contour contour;
      std::vector<size_t> directions;
      for (size_t at_point = start, direction = turn; steps[at_point][direction] == open;) {
        steps[at_point][direction] = used;
        const size_t x = at_point % columns, y = at_point / columns;
        const size_t next = direction == 0 ? at_point + 1 : direction == 1 ? at_point + columns : direction == 2 ? at_point - 1 : at_point - columns;
        const double length = direction % 2 == 0 ? std::abs(xs[next % columns] - xs[x]) : std::abs(ys[next / columns] - ys[y]);
        if (!directions.empty() && directions.back() == direction) {
          contour.length.back() += length;
        } else {
          directions.push_back(direction);
          contour.length.push_back(length);
        }
        at_point = next;
        // Two steps start where pieces of metal touch at a corner. The left one stays on the piece this outline is on.
        for (const size_t to : {(direction + 1) % 4, direction, (direction + 3) % 4}) {
          if (steps[at_point][to] != none) {
            direction = to;
            break;
          }
        }
      }
      if (directions.size() > 1 && directions.front() == directions.back()) {
        contour.length.front() += contour.length.back();
        contour.length.pop_back();
        directions.pop_back();
      }
      for (size_t i = 0; i < directions.size(); ++i) {
        contour.convex.push_back((directions[(i + 1) % directions.size()] + 4 - directions[i]) % 4 == 1);
      }
      out.contours.push_back(std::move(contour));
    }
  }
  return out;
}
const Min_step* broken_min_step(const Metal_rules& rules, int64_t dbu, const Contour& contour) {
  const auto& length = contour.length;
  const size_t n = length.size();
  const auto prev = [n](size_t i) { return (i + n - 1) % n; };
  const auto next = [n](size_t i) { return (i + 1) % n; };
  // Corner i joins edge i to the next one.
  const auto convex = [&](size_t corner) { return bool(contour.convex[corner]); };
  const auto broken = [&](const Min_step& rule) {
    const auto units = [dbu](const std::optional<double>& um) { return um ? rule_dbu(*um, dbu) : 0.; };
    const double step = units(rule.distance);
    const auto below = [&](size_t i) { return length[i] < step; };
    if (rule.except_rectangle && n == 4) {
      return false;
    }
    const auto counted = [&](size_t i) { return below(i) && (!rule.mixed_corners || convex(prev(i)) != convex(i)); };
    // Runs of short edges, each starting after an edge that is not counted.
    size_t start = 0;
    while (start < n && counted(start)) {
      ++start;
    }
    if (start == n) {  // no other edge: the whole outline is one run
      if (rule.max_edges ? n > size_t(*rule.max_edges)
                         : (rule.type.empty() || rule.type == "OUTSIDECORNER")
                               && (!rule.length_sum || std::accumulate(length.begin(), length.end(), 0.) > units(rule.length_sum))) {
        return true;
      }
    }
    for (size_t k = 1; start < n && k <= n;) {
      const size_t first = (start + k) % n;
      size_t count = 0;
      double total = 0;
      int turn = convex(prev(first)) ? 1 : -1;
      for (; k <= n && counted((start + k) % n); ++k, ++count) {
        total += length[(start + k) % n];
        turn += convex((start + k) % n) ? 1 : -1;
      }
      ++k;
      if (count == 0) {
        continue;
      }
      if (rule.max_edges) {
        if (count > size_t(*rule.max_edges)) {
          return true;
        }
        continue;
      }
      // The edges around the run form an outside corner, an inside corner or a step; a turn back is a wire end.
      const bool matches = rule.type == "INSIDECORNER" ? turn == -1 : rule.type == "STEP" ? turn == 0 : turn == 1;
      if (matches && (!rule.length_sum || total > units(rule.length_sum))) {
        return true;
      }
    }
    const auto end = [&](size_t i, double width) { return length[i] < width && convex(prev(i)) && convex(i); };
    const double a = units(rule.adjacent_length), b = rule.other_adjacent_length ? units(rule.other_adjacent_length) : a;
    for (size_t i = 0; i < n; ++i) {
      const size_t before = prev(i), after = next(i);
      if (!rule.adjacent_corner.empty()) {
        // Corner i, between edges i and i+1. Zero drops the length and the corners on both sides from the condition.
        const bool kind = rule.adjacent_corner == "CONVEXCORNER";
        const auto too_short = [&](size_t one, size_t other) { return (a == 0 || length[one] < a) && below(other); };
        if (convex(i) == kind && (a == 0 || (convex(before) != kind && convex(after) != kind)) && (too_short(i, after) || too_short(after, i))) {
          return true;
        }
      } else if (below(i) && rule.adjacent_length && !(length[before] >= a && length[after] >= b) && !(length[before] >= b && length[after] >= a)) {
        return true;
      }
      if (rule.between_length && below(before) && below(after) && length[i] < units(rule.between_length)
          && !(rule.same_corners && convex(before) == convex(i))) {
        return true;
      }
      if (rule.between_end && below(before) && below(after) && end(i, units(rule.between_end))) {
        return true;
      }
      if (!rule.adjacent_end || !below(i)) {
        continue;
      }
      for (const bool forward : {false, true}) {
        const size_t line_end = forward ? after : before, other = forward ? before : after;
        const bool concave = !convex(forward ? before : i);  // between the short edge and its other neighbour
        if (!end(line_end, units(rule.adjacent_end)) || (rule.except_end_neighbor && length[other] >= units(rule.except_end_neighbor))
            || (rule.min_end_neighbor && !(concave && length[other] > units(rule.min_end_neighbor)))) {
          continue;
        }
        // CONCAVECORNERS: both edges beside the line end leave it through a concave corner.
        const size_t beyond = forward ? next(line_end) : prev(prev(line_end));
        if (!rule.concave_ends || (concave && !convex(beyond))) {
          return true;
        }
      }
    }
    return false;
  };
  const auto rule = n < 4 || contour.convex.size() != n ? rules.min_step.end() : std::ranges::find_if(rules.min_step, broken);
  return rule == rules.min_step.end() ? nullptr : &*rule;
}
Rule_check check_metal_rectangle(const Technology& tech, int64_t dbu, const Shape& shape) {
  auto result = supported(tech, dbu, shape);
  if (!result.legal) {
    return result;
  }
  const auto& layer = tech.layers.at(shape.layer);
  const auto& r = layer.rules;
  const auto w = width(shape.rect);
  const auto h = std::max(shape.rect.xh - shape.rect.xl, shape.rect.yh - shape.rect.yl);
  const auto minimum = r.min_width.value_or(layer.width);
  if (!number(minimum) || !number(r.area) || (r.max_width && !number(*r.max_width))) {
    return reject("invalid metal width/area rule");
  }
  if (w < rule_dbu(minimum, dbu)) {
    return reject("minimum width");
  }
  const bool crosswise = wrong_way(shape.rect, layer.direction);
  if (const auto narrowest = r.narrowest_wrong_way(); narrowest && crosswise && w < rule_dbu(*narrowest, dbu)) {
    return reject("LEF58 wrong-direction minimum width");
  }
  const auto exceeds = [&](const std::optional<double>& limit) { return limit && w > std::floor(*limit * dbu + 1e-9); };
  if (exceeds(crosswise && r.wrong_way_max_width ? r.wrong_way_max_width : r.max_width)) {
    return reject("maximum width");
  }
  if (static_cast<long double>(w) * h + 1e-9L < static_cast<long double>(r.area) * dbu * dbu) {
    return reject("minimum area");
  }
  if (!r.min_size.empty()) {
    bool fits = false;
    for (const auto& size : r.min_size) {
      if (!number(size[0]) || !number(size[1])) {
        return reject("invalid minimum size rule");
      }
      fits |= w >= rule_dbu(std::min(size[0], size[1]), dbu) && h >= rule_dbu(std::max(size[0], size[1]), dbu);
    }
    if (!fits) {
      return reject("minimum size");
    }
  }
  if (!r.min_step.empty()
      && broken_min_step(r, dbu,
                         {
                             {   w,    h,    w,    h},
                             {true, true, true, true}
  })) {
    return reject("minimum step");
  }
  if (!number(tech.manufacturing_grid)) {
    return reject("invalid manufacturing grid");
  }
  const auto grid = manufacturing_grid_dbu(tech, dbu);
  if (!grid) {
    return reject("unrepresentable manufacturing grid");
  }
  for (auto v : {shape.rect.xl, shape.rect.yl, shape.rect.xh, shape.rect.yh}) {
    if (std::fmod(v, double(*grid)) != 0) {
      return reject("off manufacturing grid");
    }
  }
  return {true, {}};
}
Rule_check check_metal_spacing(const Technology& tech, int64_t dbu, const Shape& a, const Shape& b) {
  if (a.layer != b.layer) {
    return reject("spacing check requires the same metal layer");
  }
  for (const auto* shape : {&a, &b}) {
    const auto result = supported(tech, dbu, *shape);
    if (!result.legal) {
      return result;
    }
  }
  const auto& r = tech.layers.at(a.layer).rules;
  const auto& direction = tech.layers.at(a.layer).direction;

  if (a.obstruction_rule.has_spacing() || b.obstruction_rule.has_spacing()) {
    double required = 0;
    for (const auto* shape : {&a, &b}) {
      if (shape->obstruction_rule.has_spacing()) {
        required = std::max(required, shape->obstruction_rule.spacing_dbu(dbu));
      }
    }
    if (spacing_conflict(a.rect, b.rect, required, tech.clearance_measure)) {
      return reject("LEF obstruction spacing");
    }
    return {true, {}};
  }
  if (!a.rect.farther_than(b.rect, 0)) {
    return reject("different-net metal touches or overlaps");
  }
  const auto rule_width = [dbu](const Shape& shape) {
    return shape.obstruction_rule.kind == Obstruction_rule::design_rule_width ? shape.obstruction_rule.microns * dbu : width(shape.rect);
  };
  const auto max_width = std::max(rule_width(a), rule_width(b));
  const auto run = std::max(std::min(a.rect.xh, b.rect.xh) - std::max(a.rect.xl, b.rect.xl), std::min(a.rect.yh, b.rect.yh) - std::max(a.rect.yl, b.rect.yl));
  double required = 0;
  for (const auto& rule : r.spacing) {
    if (!number(rule.distance)) {
      return reject("invalid spacing rule");
    }
    if (rule.wrong_direction && !wrong_way(a.rect, direction) && !wrong_way(b.rect, direction)) {
      // Preferred-direction wires still present wrong-direction edges at their ends.
      if (wrong_direction_conflict(rule, direction, a.rect, b.rect, dbu)) {
        return reject("LEF58 wrong-direction spacing");
      }
      continue;
    }
    // With only two rectangles the edge and run qualifiers can be ambiguous
    // after a same-net merge. Use the wrong-way spacing throughout that pair.
    if (rule.range) {
      const auto valid = [](const auto& range) { return number(range[0]) && number(range[1]) && range[0] <= range[1]; };
      const auto within
          = [&](const auto& range, const Shape& shape) { return rule_width(shape) >= rule_dbu(range[0], dbu) && rule_width(shape) <= range[1] * dbu + 1e-9; };
      const auto& range = *rule.range;
      if (!valid(range) || (rule.other_range && !valid(*rule.other_range))) {
        return reject("invalid spacing range");
      }
      const auto other = [&](const Shape& shape) { return !rule.other_range || within(*rule.other_range, shape); };
      if (!(within(range, a) && other(b)) && !(within(range, b) && other(a))) {
        continue;
      }
    }
    // Applying EOL spacing to the whole pair is a conservative superset of
    // its conditional keepout. Exact directional EOL checks can relax this.
    required = std::max(required, rule_dbu(rule.distance, dbu));
    if (rule.eol) {
      if (!number(rule.eol->width) || !number(rule.eol->within)) {
        return reject("invalid EOL rule");
      }
      required = std::max(required, rule_dbu(rule.eol->within, dbu));
      if (rule.eol->parallel_edge) {
        for (auto distance : *rule.eol->parallel_edge) {
          if (!number(distance)) {
            return reject("invalid EOL parallel-edge rule");
          }
          required = std::max(required, rule_dbu(distance, dbu));
        }
      }
    }
  }
  const Facing pair(a.rect, b.rect);
  const auto along = preferred_axis(direction);
  // Two wires along the preferred direction still show each other the edges that a WRONGDIRECTION table is about: their
  // ends. Such a table then binds along the wires only. nullopt when it does not apply to the pair.
  const bool crosswise = wrong_way(a.rect, direction) || wrong_way(b.rect, direction);
  const auto end_gap = [&]() -> std::optional<double> {
    if (!along || pair.gap[*along] < 0 || pair.run[*along] <= 0) {
      return {};
    }
    return pair.gap[*along];
  };
  for (const auto& table : r.parallel) {
    if (!valid_table(table)) {
      return reject("invalid parallel-run spacing table");
    }
    if ((table.same_mask && different_masks(a, b)) || faces_through_end(table.except_end, pair, dbu)) {
      continue;
    }
    if (table.wrong_direction && !crosswise) {
      if (const auto gap = end_gap(); gap && *gap < table_spacing(table, max_width, pair.run[*along], *gap, dbu)) {
        return reject("LEF58 wrong-direction spacing table");
      }
      continue;
    }
    required = std::max(required, table_spacing(table, max_width, run, std::max(pair.gap[0], pair.gap[1]), dbu));
  }
  for (const auto& table : r.two_widths) {
    const auto off_mask = [&](const Shape& shape) { return table.mask && shape.obstruction_rule.mask && shape.obstruction_rule.mask != table.mask; };
    if ((table.same_mask && different_masks(a, b)) || off_mask(a) || off_mask(b) || faces_through_end(table.except_end, pair, dbu)) {
      continue;
    }
    const auto distance = [&](double length) { return rule_dbu(table.spacing(rule_width(a) / dbu, rule_width(b) / dbu, std::max(0., length) / dbu), dbu); };
    if (table.wrong_direction && !crosswise) {
      if (const auto gap = end_gap(); gap && *gap < distance(pair.run[*along])) {
        return reject("LEF58 wrong-direction spacing table");
      }
      continue;
    }
    required = std::max(required, distance(run));
  }
  if (r.spacing.empty() && r.parallel.empty() && r.two_widths.empty()) {
    return reject("missing metal spacing rule");
  }
  if (spacing_conflict(a.rect, b.rect, required, tech.clearance_measure)) {
    return reject("metal spacing");
  }
  return {true, {}};
}

namespace {
std::array<Rect_edge, 4> edges(const Rect& r) {
  return {
      {{true, false, r.xl, r.yl, r.yh}, {true, true, r.xh, r.yl, r.yh}, {false, false, r.yl, r.xl, r.xh}, {false, true, r.yh, r.xl, r.xh}}
  };
}
// Keep source identity at the caller. Here we prove only exact geometric
// coverage and derive exterior edges without widening or bridging any gap.
bool union_covers(const Shape& query, std::span<const Shape> shapes) {
  std::vector<Rect> context;
  for (const auto& shape : shapes) {
    if (shape.layer != query.layer) {
      continue;
    }
    if (!integral_dbu(shape.rect) || shape.rect.empty()) {
      return false;
    }
    if (shape.rect.overlaps(query.rect)) {
      context.push_back(shape.rect);
    }
  }
  return rect_union_covers(query.rect, context);
}
}  // namespace
std::vector<Rect_edge> exposed_edges(const std::string& layer, std::span<const Shape> shapes, const Rect* query) {
  const auto query_edges = edges(query ? *query : Rect{});
  std::vector<Rect_edge> exposed;
  for (const auto& shape : shapes) {
    if (shape.layer != layer) {
      continue;
    }
    for (const auto& edge : edges(shape.rect)) {
      if (query && std::ranges::none_of(query_edges, [&](const auto& part) {
            return part.vertical == edge.vertical && part.positive == edge.positive && part.coordinate == edge.coordinate;
          })) {
        continue;
      }
      std::vector<std::pair<double, double>> blocked;
      for (const auto& cover : shapes) {
        if (cover.layer != layer) {
          continue;
        }
        const auto normal_lo = edge.vertical ? cover.rect.xl : cover.rect.yl;
        const auto normal_hi = edge.vertical ? cover.rect.xh : cover.rect.yh;
        if (edge.positive ? (normal_lo > edge.coordinate || normal_hi <= edge.coordinate) : (normal_lo >= edge.coordinate || normal_hi < edge.coordinate)) {
          continue;
        }
        const auto lo = std::max(edge.lo, edge.vertical ? cover.rect.yl : cover.rect.xl);
        const auto hi = std::min(edge.hi, edge.vertical ? cover.rect.yh : cover.rect.xh);
        if (lo < hi) {
          blocked.emplace_back(lo, hi);
        }
      }
      std::ranges::sort(blocked);
      double reached = edge.lo;
      for (const auto& [lo, hi] : blocked) {
        if (lo > reached) {
          exposed.push_back({edge.vertical, edge.positive, edge.coordinate, reached, lo});
        }
        reached = std::max(reached, hi);
      }
      if (reached < edge.hi) {
        exposed.push_back({edge.vertical, edge.positive, edge.coordinate, reached, edge.hi});
      }
    }
  }
  const auto key = [](const Rect_edge& edge) { return std::tuple{edge.vertical, edge.positive, edge.coordinate, edge.lo, edge.hi}; };
  std::ranges::sort(exposed, {}, key);
  std::vector<Rect_edge> merged;
  for (const auto& edge : exposed) {
    if (!merged.empty() && merged.back().vertical == edge.vertical && merged.back().positive == edge.positive && merged.back().coordinate == edge.coordinate
        && edge.lo <= merged.back().hi) {
      merged.back().hi = std::max(merged.back().hi, edge.hi);
    } else {
      merged.push_back(edge);
    }
  }
  if (!query) {
    return merged;
  }
  std::erase_if(merged, [&](const auto& edge) {
    return std::ranges::none_of(query_edges, [&](const auto& part) {
      return part.vertical == edge.vertical && part.positive == edge.positive && part.coordinate == edge.coordinate
             && std::max(part.lo, edge.lo) < std::min(part.hi, edge.hi);
    });
  });
  return merged;
}
namespace {
// Metal in front of an edge, right beside one of its ends, turns the outline outward there.
void mark_steps(std::span<Rect_edge> contour, const std::string& layer, std::span<const Shape> shapes) {
  for (auto& edge : contour) {
    edge.step = std::ranges::any_of(shapes, [&](const Shape& shape) {
      const auto& r = shape.rect;
      const auto [front, back, lo, hi] = edge.vertical ? std::array{r.xh, r.xl, r.yl, r.yh} : std::array{r.yh, r.yl, r.xl, r.xh};
      return shape.layer == layer && (edge.positive ? front > edge.coordinate && back <= edge.coordinate : back < edge.coordinate && front >= edge.coordinate)
             && ((lo <= edge.hi && hi > edge.hi) || (hi >= edge.lo && lo < edge.lo));
    });
  }
}
Rect edge_region(const Rect_edge& e, double backward, double forward, double side) {
  const auto lo = e.coordinate - (e.positive ? backward : forward);
  const auto hi = e.coordinate + (e.positive ? forward : backward);
  return e.vertical ? Rect{lo, e.lo - side, hi, e.hi + side} : Rect{e.lo - side, lo, e.hi + side, hi};
}
bool corner_inside(const Rect& bounds, const Rect& shape, std::span<const Rect_edge> contour) {
  for (auto x : {shape.xl, shape.xh}) {
    for (auto y : {shape.yl, shape.yh}) {
      if (x > bounds.xl && x < bounds.xh && y > bounds.yl && y < bounds.yh) {
        // A joint in the middle of a straight union edge is not a metal corner.
        if (std::ranges::any_of(contour, [&](const Rect_edge& edge) {
              const double along = edge.vertical ? y : x;
              return edge.coordinate == (edge.vertical ? x : y) && (edge.lo == along || edge.hi == along);
            })) {
          return true;
        }
      }
    }
  }
  return false;
}
}  // namespace
Rule_check check_metal_union_context(const Shape& query, std::span<const Shape> context) {
  if (query.layer.empty() || !integral_dbu(query.rect) || query.rect.empty() || context.empty() || !union_covers(query, context)) {
    return reject("invalid native metal union context");
  }
  return {true, {}};
}
Signal_metal_rules::Signal_metal_rules(const Technology& tech, const Floorplan& fp, bool nearest_windows) : die_(fp.die), dbu_(fp.dbu) {
  rules_.clearance_measure = tech.clearance_measure;
  rules_.manufacturing_grid = tech.manufacturing_grid;
  rules_.layers = tech.layers;
  // Include pin and OBS overrides in broad-phase searches, even when the requested
  // clearance exceeds every spacing rule in the technology layer.
  for (const auto& [master, macro] : tech.macros) {
    macro.for_each_shape([&](const Shape& shape) {
      if (shape.obstruction_rule.has_spacing()) {
        const double distance = shape.obstruction_rule.spacing_dbu(dbu_);
        if (!number(distance) || distance > std::numeric_limits<int32_t>::max()) {
          throw std::invalid_argument("invalid obstruction spacing on " + shape.layer);
        }
        auto& bound = obstruction_clearance_[shape.layer];
        bound = std::max(bound, static_cast<int64_t>(distance));
      }
    });
  }
  for (auto& [name, layer] : rules_.layers) {
    auto& extension = extensions_[name];
    for (const auto& track : fp.tracks) {
      if (track.layer == name) {
        extension.tracks.push_back(track);
      }
    }
    // Keep raw extension text and unsupported flags in the imported technology;
    // only this compiled view removes properties it has fully recognized.
    extension.read(layer, dbu_, nearest_windows);
    queries_[name] = query_of(name);
  }
}
std::vector<int64_t> Signal_metal_rules::candidate_widths(const std::string& name) const {
  const auto it = extensions_.find(name);
  if (it == extensions_.end() || !it->second.error.empty()) {
    return {};
  }
  auto widths = it->second.widths.values;
  if (widths.empty()) {
    widths.push_back(rules_.layers.at(name).width * dbu_);
  }
  std::vector<int64_t> result;
  for (const auto value : widths) {
    const auto dbu = rounded_dbu(value, 1e-9);
    if (!dbu || value <= 0) {
      return {};
    }
    result.push_back(*dbu);
  }
  return result;
}
double Signal_metal_rules::minimum_area_length(const std::string& name, double width, double length, double quantum) const {
  if (!number(width) || width == 0 || !number(length) || !number(quantum) || quantum == 0) {
    throw std::invalid_argument("invalid area sizing dimensions");
  }
  length = std::ceil(std::max(width, length) / quantum) * quantum;
  const auto& areas = extensions_.at(name).areas;
  if (areas.empty()) {
    return std::max(length, 2 * min_area_half_length(width, rules_.layers.at(name).rules.area * dbu_ * dbu_, quantum / 2));
  }
  std::optional<double> selected;
  for (const auto& rule : areas) {
    if (rule.rect_width && width <= *rule.rect_width && (!selected || *rule.rect_width < *selected)) {
      selected = rule.rect_width;
    }
  }
  // Jump to the first length satisfying each active minimum or one of
  // its exemptions. A longer wire can enter a new edge-length range.
  for (;;) {
    double next = length;
    for (const auto& rule : areas) {
      if (rule.rect_width != selected || (rule.except_width && width >= *rule.except_width) || length < rule.min_edge || width * length + 1e-9 >= rule.area) {
        continue;
      }
      double required = (rule.area - 1e-9) / width;
      if (rule.except_edge) {
        required = std::min(required, *rule.except_edge);
      }
      for (const auto& size : rule.except_sizes) {
        if (width >= size[0]) {
          required = std::min(required, size[1]);
        }
      }
      if (rule.except_step) {
        const auto [a, b] = *rule.except_step;
        if (width >= a && length < b) {
          continue;
        }
        if (width < b) {
          required = std::min(required, a);
        }
      }
      next = std::max(next, std::ceil(required / quantum) * quantum);
    }
    if (next == length) {
      return length;
    }
    length = next;
  }
}
std::optional<double> Signal_metal_rules::wire_length(const std::string& name, double width, double length, double quantum, bool longer) const {
  const auto& extension = extensions_.at(name);
  const auto& rules = rules_.layers.at(name).rules;
  const auto& spans = extension.spans_allowed[extension.spans_allowed[1].empty() ? 0 : 1];
  const auto legal = [&](double l) {
    const double w = std::min(width, l), h = std::max(width, l);
    if (minimum_area_length(name, w, h, 1) > h
        || (!rules.min_step.empty()
            && broken_min_step(rules, dbu_,
                               {
                                   {   w,    h,    w,    h},
                                   {true, true, true, true}
    }))) {
      return false;
    }
    const auto fits = [&](double short_side, double long_side) { return w >= short_side && h >= long_side; };
    if (!rules.min_size.empty() && std::ranges::none_of(rules.min_size, [&](const auto& size) {
          return fits(rule_dbu(std::min(size[0], size[1]), dbu_), rule_dbu(std::max(size[0], size[1]), dbu_));
        })) {
      return false;
    }
    return std::ranges::all_of(extension.min_sizes,
                               [&](const auto& sizes) { return std::ranges::any_of(sizes, [&](const auto& size) { return fits(size[0], size[1]); }); })
           && std::ranges::all_of(spans, [&](const auto& table) { return table.allows(l, width); });
  };
  // A verdict can only change where the length crosses a value of some rule, so try those and the multiple after each.
  length = std::ceil(std::max(width, length) / quantum) * quantum;
  std::vector<double> lengths{length};
  const auto add = [&](double value) {
    const auto first = std::ceil(value / quantum - 1e-9) * quantum;
    for (const double l : {first, first + quantum}) {
      if (l > length && std::isfinite(l)) {
        lengths.push_back(l);
      }
    }
  };
  for (const auto& rule : extension.areas) {
    add(rule.area / width);
    add(rule.min_edge);
    add(rule.except_edge.value_or(length));
    for (const auto& size : rule.except_sizes) {
      add(size[1]);
    }
    if (rule.except_step) {
      add((*rule.except_step)[0]);
      add((*rule.except_step)[1]);
    }
  }
  add(minimum_area_length(name, width, length, quantum));
  for (const auto& size : rules.min_size) {
    add(rule_dbu(std::max(size[0], size[1]), dbu_));
  }
  for (const auto& sizes : extension.min_sizes) {
    for (const auto& size : sizes) {
      add(size[1]);
    }
  }
  for (const auto& table : spans) {
    for (const auto value : table.values) {
      add(value);
    }
    for (const auto& minimum : table.minimums) {
      add(minimum[1]);
    }
  }
  for (const auto& rule : rules.min_step) {
    for (const auto& value : {std::optional(rule.distance), rule.adjacent_length, rule.other_adjacent_length, rule.between_length, rule.adjacent_end,
                              rule.except_end_neighbor, rule.between_end}) {
      add(rule_dbu(value.value_or(0), dbu_));
    }
    if (rule.length_sum) {
      add(*rule.length_sum * dbu_ / 2 - width);
    }
  }
  std::ranges::sort(lengths);
  std::optional<double> found;
  for (const auto l : lengths) {
    if (!legal(l)) {
      found.reset();
    } else if (!found) {
      found = l;
      if (!longer) {
        break;
      }
    }
  }
  return found;
}
double Signal_metal_rules::boundary_inset(const std::string& name, double distance, double grid) const {
  for (const auto& [start, stop] : extensions_.at(name).end_bands) {
    if (distance >= start && distance < stop) {
      distance += std::ceil((stop - distance) / grid) * grid;
    }
  }
  return distance;
}
Rule_check Signal_metal_rules::check_rectangle(const Shape& shape, bool pin_pad) const {
  const auto it = extensions_.find(shape.layer);
  if (it == extensions_.end()) {
    return reject("unknown metal layer");
  }
  const auto& extension = it->second;
  if (!extension.error.empty()) {
    return reject(extension.error);
  }
  auto result = check_metal_rectangle(rules_, dbu_, shape);
  if (!result.legal) {
    return result;
  }
  const auto& direction = rules_.layers.at(shape.layer).direction;
  const bool horizontal = direction == "HORIZONTAL";
  const auto& r = shape.rect;
  // A square runs both ways, so either table may allow its width.
  const bool square = r.xh - r.xl == r.yh - r.yl, crosswise = wrong_way(r, direction);
  if (const auto w = width(r); !((!crosswise || extension.wrong_way_widths.values.empty()) && extension.widths.allows(w, 0))
                               && !((crosswise || square) && !extension.wrong_way_widths.values.empty() && extension.wrong_way_widths.allows(w, 0))) {
    return reject("LEF58 width table");
  }
  if (const auto along = preferred_axis(direction)) {
    const std::array<double, 2> size{r.xh - r.xl, r.yh - r.yl};
    const auto allowed = [&](size_t table, size_t axis) {
      return std::ranges::all_of(extension.spans_allowed[table], [&](const auto& spans) { return spans.allows(size[axis], size[1 - axis]); });
    };
    // A single table holds for both directions.
    if (!allowed(0, 1 - *along) || !allowed(extension.spans_allowed[1].empty() ? 0 : 1, *along)) {
      return reject("LEF58 span length table");
    }
  }
  const auto fits = [&](const auto& size) { return width(r) >= size[0] && std::max(r.xh - r.xl, r.yh - r.yl) >= size[1]; };
  if (!std::ranges::all_of(extension.min_sizes, [&](const auto& sizes) { return std::ranges::any_of(sizes, fits); })) {
    return reject("LEF58 minimum size");
  }
  if (extension.grid > 0 && std::ranges::any_of(std::array{r.xl, r.yl, r.xh, r.yh}, [&](double v) { return std::fmod(v, extension.grid) != 0; })) {
    return reject("off the manufacturing grid of the layer");
  }
  if (!extension.areas.empty()) {
    const double length = std::max(r.xh - r.xl, r.yh - r.yl);
    if (minimum_area_length(shape.layer, width(r), length, 1) > length) {
      return reject("LEF58 minimum area");
    }
  }
  if (extension.boundary > 0 || !extension.end_bands.empty()) {
    if (die_.empty() || !integral_dbu(die_)) {
      return reject("boundary rule requires a die");
    }
    const double dx = std::min(r.xl - die_.xl, die_.xh - r.xh), dy = std::min(r.yl - die_.yl, die_.yh - r.yh);
    if (!die_.contains(r) || (horizontal ? dy : dx) < extension.boundary) {
      return reject("LEF58 boundary blockage");
    }
    // At each end only the edge nearer that die boundary matters. A wire
    // crossing the outer edge of the band toward the die edge is legal.
    for (double inset : {horizontal ? r.xl - die_.xl : r.yl - die_.yl, horizontal ? die_.xh - r.xh : die_.yh - r.yh}) {
      if (boundary_inset(shape.layer, inset, 1) != inset) {
        return reject("LEF58 boundary EOL blockage");
      }
    }
  }
  if ((extension.right_way || extension.explicit_tracks) && !horizontal && direction != "VERTICAL") {
    return reject("missing preferred routing direction");
  }
  if (extension.off_grid_width && width(r) > *extension.off_grid_width + 1e-9) {
    return {true, {}};
  }
  if (extension.right_way && crosswise) {
    return reject("LEF58 right-way routing required");
  }
  if (extension.explicit_tracks && (!pin_pad || extension.right_way)) {
    const auto axis = horizontal ? "Y" : "X";
    const auto center_twice = std::llround(horizontal ? shape.rect.yl + shape.rect.yh : shape.rect.xl + shape.rect.xh);
    bool on_track = false;
    for (const auto& track : extension.tracks) {
      if (track.axis != "X" && track.axis != "Y") {
        return reject("invalid track axis");
      }
      if (track.axis != axis) {
        continue;
      }
      if (!track.supported()) {
        return reject("invalid or masked routing tracks");
      }
      const auto delta = center_twice - 2 * track.start;
      const auto period = 2 * track.step;
      on_track |= delta >= 0 && delta % period == 0 && delta / period < track.count;
    }
    if (!on_track) {
      return reject("not on an explicit preferred-direction track");
    }
  }
  return {true, {}};
}
Rule_check Signal_metal_rules::spacing(const Shape& a, const Shape& b) const { return spacing_with_existing_source(a, b, {}); }
Rule_check Signal_metal_rules::spacing_with_existing_source(const Shape& a, const Shape& b, const std::function<bool(const Rect&)>& existing_target) const {
  return spacing_context(a, b, {}, {}, existing_target);
}
Rule_check Signal_metal_rules::spacing_with_union(const Shape& a, const Shape& b, std::span<const Shape> a_union, std::span<const Shape> b_union,
                                                  bool steps_are_ends) const {
  return spacing_context(a, b, a_union, b_union, {}, steps_are_ends);
}
Rule_check Signal_metal_rules::spacing_context(const Shape& a, const Shape& b, std::span<const Shape> a_union, std::span<const Shape> b_union,
                                               const std::function<bool(const Rect&)>& existing_target, bool steps_are_ends) const {
  for (const auto* shape : {&a, &b}) {
    const auto it = extensions_.find(shape->layer);
    if (it == extensions_.end()) {
      return reject("unknown metal layer");
    }
    if (!it->second.error.empty()) {
      return reject(it->second.error);
    }
  }
  const auto ordinary = check_metal_spacing(rules_, dbu_, a, b);
  if (!ordinary.legal) {
    return ordinary;
  }
  if ((!a_union.empty() && !check_metal_union_context(a, a_union).legal) || (!b_union.empty() && !check_metal_union_context(b, b_union).legal)) {
    return reject("invalid native metal union context");
  }
  if (a.obstruction_rule.has_spacing() || b.obstruction_rule.has_spacing()) {
    return ordinary;
  }
  // Keep the legacy rectangular hot path allocation-free.
  const auto a_rect_edges = edges(a.rect), b_rect_edges = edges(b.rect);
  auto a_exposed = a_union.empty() ? std::vector<Rect_edge>{} : exposed_edges(a.layer, a_union, &a.rect);
  auto b_exposed = b_union.empty() ? std::vector<Rect_edge>{} : exposed_edges(b.layer, b_union, &b.rect);
  if (!steps_are_ends) {
    mark_steps(a_exposed, a.layer, a_union);
    mark_steps(b_exposed, b.layer, b_union);
  }
  const std::span<const Rect_edge> a_edges = a_union.empty() ? std::span<const Rect_edge>(a_rect_edges) : a_exposed;
  const std::span<const Rect_edge> b_edges = b_union.empty() ? std::span<const Rect_edge>(b_rect_edges) : b_exposed;
  const auto& extension = extensions_.at(a.layer);
  const auto directed = [&](std::span<const Rect_edge> source_edges, std::span<const Rect_edge> target_edges, const Shape& source_shape,
                            const Shape& target_shape, bool existing_source) -> Rule_check {
    const auto& target = target_shape.rect;
    const auto end_width = [this](const Shape& shape, const Rect_edge& edge) {
      return shape.obstruction_rule.kind == Obstruction_rule::design_rule_width ? shape.obstruction_rule.microns * dbu_ : edge.hi - edge.lo;
    };
    const auto same_mask = !different_masks(source_shape, target_shape);
    // How far metal extends behind an edge.
    const auto depth = [](const Rect& r, const Rect_edge& edge) { return edge.vertical ? r.xh - r.xl : r.yh - r.yl; };
    // Distance from an edge to one that faces it, negative when that one does not.
    const auto ahead = [](const Rect_edge& edge, const Rect_edge& other) {
      return edge.vertical != other.vertical || edge.positive == other.positive ? -1. : (other.coordinate - edge.coordinate) * (edge.positive ? 1 : -1);
    };
    const auto already_there = [&](const Rect& region) { return existing_source && existing_target && existing_target(region.intersection(target)); };
    for (const auto& rule : extension.eol) {
      if ((rule.same_mask && !same_mask) || (rule.opposite_width && target_edges.empty())) {
        continue;
      }
      for (const auto& edge : source_edges) {
        const auto length = end_width(source_shape, edge);
        if (edge.step || (rule.exact_width ? length != rule.width : length >= rule.width) || (rule.vertical_edge && edge.vertical != *rule.vertical_edge)
            || (rule.max_length && depth(source_shape.rect, edge) > *rule.max_length) || (rule.opposite_width && depth(target, edge) >= *rule.opposite_width)) {
          continue;
        }
        for (const auto& other : target_edges) {
          const auto distance = ahead(edge, other);
          if (distance < 0) {
            continue;
          }
          const auto facing = end_width(target_shape, other);
          if (rule.except_exact && length == (*rule.except_exact)[0] && facing <= (*rule.except_exact)[1]) {
            continue;
          }
          const bool ends = rule.end_to_end && !other.step && facing < rule.other_end_width.value_or(rule.width);
          const double beside = ends ? 2 * rule.extension : rule.within;
          const double run = std::min(edge.hi, other.hi) - std::max(edge.lo, other.lo);
          if (run + beside <= 0) {
            continue;
          }
          double required = ends ? *rule.end_to_end : rule.spacing;
          if (!ends && rule.end_projection && run > 0 && run <= (*rule.end_projection)[1]) {
            required = std::max(required, (*rule.end_projection)[0]);
          }
          if (distance < required && !already_there(edge_region(edge, 0, required, beside))) {
            return reject("LEF58 facing EOL spacing");
          }
        }
      }
    }
    for (const auto& rule : extension.end_extensions) {
      if ((rule.same_mask && !same_mask) || (rule.other_width && width(target) >= *rule.other_width)) {
        continue;
      }
      const auto row_of = [&](double length) { return std::ranges::find_if(rule.rows, [&](const auto& row) { return length < row.width; }); };
      for (const auto& edge : source_edges) {
        const auto row = row_of(end_width(source_shape, edge));
        if (edge.step || row == rule.rows.end()) {
          continue;
        }
        bool end_ahead = false, parallel_ahead = false, close = false;
        Rect reached = edge_region(edge, 0, row->end_to_end, 0);
        for (const auto& other : target_edges) {
          if (ahead(edge, other) < 0) {
            continue;
          }
          const auto other_row = row_of(end_width(target_shape, other));
          if (other.step || other_row == rule.rows.end()) {
            parallel_ahead |= std::min(edge.hi, other.hi) > std::max(edge.lo, other.lo);
            continue;
          }
          end_ahead = true;
          close |= !rule.except_ends && spacing_conflict(reached, edge_region(other, 0, other_row->end_to_end, 0), rule.spacing, Clearance_measure::euclidean);
        }
        // Metal beside the end or facing it with a longer edge.
        if (!end_ahead && (parallel_ahead || !rule.parallel_only)) {
          reached = edge_region(edge, 0, row->extension, 0);
          close = spacing_conflict(reached, target, rule.spacing, Clearance_measure::euclidean);
        }
        if (close && !already_there({reached.xl - rule.spacing, reached.yl - rule.spacing, reached.xh + rule.spacing, reached.yh + rule.spacing})) {
          return reject("LEF58 EOL extension spacing");
        }
      }
    }
    for (const auto& rule : extension.keepouts) {
      for (const auto& edge : source_edges) {
        const auto length = end_width(source_shape, edge);
        if (edge.step || length < rule.min_width || length >= rule.width || (rule.vertical_edge && edge.vertical != *rule.vertical_edge)) {
          continue;
        }
        if (rule.exact_aligned) {
          const double lo = edge.vertical ? target.yl : target.xl, hi = edge.vertical ? target.yh : target.xh;
          const double facing = edge.vertical ? (edge.positive ? target.xl : target.xh) : (edge.positive ? target.yl : target.yh);
          const auto distance = (facing - edge.coordinate) * (edge.positive ? 1 : -1);
          // Compare the exposed ends of both unions. A rectangle can cover only a slice of the facing end.
          const bool aligned = distance >= 0 && std::ranges::any_of(target_edges, [&](const Rect_edge& other) {
                                 return other.vertical == edge.vertical && other.positive != edge.positive && other.coordinate == facing && other.lo == edge.lo
                                        && other.hi == edge.hi && end_width(target_shape, other) == length;
                               });
          if (aligned) {
            const auto exact = *rule.exact_aligned;
            if (distance < exact && !(existing_source && existing_target && existing_target(edge_region(edge, 0, exact, 0).intersection(target)))) {
              return reject("LEF58 EOL keepout");
            }
            // A wider rectangle can contribute other corners that still need the ordinary keepout.
            if (lo >= edge.lo && hi <= edge.hi) {
              continue;
            }
          }
        }
        const auto region = edge_region(edge, rule.backward, rule.forward, rule.side);
        if (rule.corner_only ? corner_inside(region, target, target_edges) : region.overlaps(target)) {
          if (rule.except_from_front) {
            // The neighbor comes from an edge of the window when it runs along the wire and
            // crosses that edge. One that is wider than long comes from the side.
            const double lo = edge.vertical ? target.xl : target.yl, hi = edge.vertical ? target.xh : target.yh;
            const double across = edge.vertical ? target.yh - target.yl : target.xh - target.xl;
            const bool crosses = edge.positive == *rule.except_from_front ? hi > (edge.vertical ? region.xh : region.yh) + 1e-9
                                                                          : lo < (edge.vertical ? region.xl : region.yl) - 1e-9;
            if (crosses && hi - lo > across) {
              continue;
            }
          }
          if (rule.except_within) {
            // Signed distances from either side of the EOL. A negative
            // inner limit extends the exempt strip into the wire width.
            const auto [lo, hi] = *rule.except_within;
            const double start = edge.vertical ? target.yl : target.xl, end = edge.vertical ? target.yh : target.xh;
            if ((end > edge.hi + lo + 1e-9 && start < edge.hi + hi - 1e-9) || (start < edge.lo - lo - 1e-9 && end > edge.lo - hi + 1e-9)) {
              continue;
            }
          }
          if (existing_source && existing_target && existing_target(region.intersection(target))) {
            continue;
          }
          return reject("LEF58 EOL keepout");
        }
      }
    }
    return {true, {}};
  };
  // Evaluate lazily: an initializer list runs both directional checks even
  // when the first already rejects this candidate.
  auto check = directed(a_edges, b_edges, a, b, true);
  if (!check.legal) {
    return check;
  }
  check = directed(b_edges, a_edges, b, a, false);
  if (!check.legal) {
    return check;
  }
  if (extension.same_mask_spacing > 0 && !different_masks(a, b) && spacing_conflict(a.rect, b.rect, extension.same_mask_spacing, rules_.clearance_measure)) {
    return reject("LEF58 same-mask spacing");
  }
  const auto rule_width = [&](const Shape& shape) {
    return shape.obstruction_rule.kind == Obstruction_rule::design_rule_width ? shape.obstruction_rule.microns * dbu_ : width(shape.rect);
  };
  const Facing pair(a.rect, b.rect);
  if (const auto along = preferred_axis(rules_.layers.at(a.layer).direction)) {
    for (const auto& table : extension.spans) {
      const size_t axis = table.wrong_direction ? *along : 1 - *along;
      if (table.same_mask && different_masks(a, b)) {
        continue;
      }
      // Zero when the table asks nothing: the projections along the axis overlap, or the run is too short.
      const double need = span_spacing(table, pair.gap[axis], pair.run[axis], pair.size_a[axis], pair.size_b[axis], pair.shorter_edge(axis));
      if (need > 0 && pair.gap[axis] < need) {
        return reject("LEF58 span length spacing");
      }
    }
  }
  // Only diagonally facing convex corners qualify. Side-by-side rectangles
  // whose projections overlap are governed by spacing/PRL, not corner rules.
  if (pair.gap[0] < 0 || pair.gap[1] < 0) {
    return {true, {}};
  }
  for (const auto& rule : extension.corners) {
    if ((rule.same_mask && different_masks(a, b)) || (rule.corner_to_corner && (pair.gap[0] == 0 || pair.gap[1] == 0))) {
      continue;
    }
    // The shorter edge at the corner of one shape that faces the other.
    const auto shorter_edge = [](const Rect& own, const Rect& other, std::span<const Rect_edge> contour) {
      const double x = own.xh <= other.xl ? own.xh : own.xl, y = own.yh <= other.yl ? own.yh : own.yl;
      double length = std::numeric_limits<double>::infinity();
      for (const auto& edge : contour) {
        const double along_edge = edge.vertical ? y : x;
        if (!edge.step && edge.coordinate == (edge.vertical ? x : y) && (edge.lo == along_edge || edge.hi == along_edge)) {
          length = std::min(length, edge.hi - edge.lo);
        }
      }
      return length;
    };
    const std::array<double, 2> short_edge{shorter_edge(a.rect, b.rect, a_edges), shorter_edge(b.rect, a.rect, b_edges)};
    if (rule.only_ends && std::max(short_edge[0], short_edge[1]) >= *rule.only_ends) {
      continue;
    }
    for (size_t side = 0; side < 2; ++side) {
      if (rule.except_end && short_edge[side] < *rule.except_end) {
        continue;
      }
      const auto above = std::ranges::find_if(rule.rows, [&](const auto& row) { return rule_width(side == 0 ? a : b) <= row.width + 1e-9; });
      if (above == rule.rows.begin()) {
        continue;  // too narrow for the first row
      }
      const auto& row = *std::prev(above);
      if (rule.corner_to_corner ? std::hypot(pair.gap[0], pair.gap[1]) < row.horizontal : pair.gap[0] < row.horizontal && pair.gap[1] < row.vertical) {
        return reject("LEF58 convex corner spacing");
      }
    }
  }
  return {true, {}};
}
int64_t Signal_metal_rules::obstruction_clearance(const std::string& layer) const {
  const auto it = obstruction_clearance_.find(layer);
  return it == obstruction_clearance_.end() ? 0 : it->second;
}
namespace {
// Why the spacing rules of a layer cannot be applied; empty when they can.
std::string spacing_problem(const Metal_rules& rules, int64_t dbu) {
  const auto distance = [&](double um) { return number(um) && um * dbu <= std::numeric_limits<int32_t>::max(); };
  const auto range = [](const auto& r) { return !r || (number((*r)[0]) && number((*r)[1]) && (*r)[0] <= (*r)[1]); };
  for (const auto& spacing : rules.spacing) {
    if (!distance(spacing.distance) || !range(spacing.range) || !range(spacing.other_range)) {
      return "invalid spacing rule";
    }
    if (const auto& eol = spacing.eol;
        eol && (!number(eol->width) || !distance(eol->within) || (eol->parallel_edge && !std::ranges::all_of(*eol->parallel_edge, distance)))) {
      return "invalid EOL rule";
    }
  }
  const auto rows = [&](const auto& table) { return std::ranges::all_of(table, [&](const auto& row) { return std::ranges::all_of(row, distance); }); };
  if (!std::ranges::all_of(rules.parallel, [&](const auto& table) { return valid_table(table) && rows(table.spacing); })) {
    return "invalid parallel-run spacing table";
  }
  if (!std::ranges::all_of(rules.two_widths, [&](const auto& table) {
        return std::ranges::all_of(table.rows, [&](const auto& row) { return std::ranges::all_of(row.spacing, distance); });
      })) {
    return "invalid two-width spacing table";
  }
  return rules.spacing.empty() && rules.parallel.empty() && rules.two_widths.empty() ? "missing metal spacing rule" : "";
}
// The largest distance of any spacing entry, in microns.
double largest_spacing(const Metal_rules& rules) {
  double bound = 0;
  for (const auto& spacing : rules.spacing) {
    bound = std::max(bound, spacing.distance);
    if (spacing.eol) {
      bound = std::max(bound, spacing.eol->within);
      if (spacing.eol->parallel_edge) {
        bound = std::max({bound, (*spacing.eol->parallel_edge)[0], (*spacing.eol->parallel_edge)[1]});
      }
    }
  }
  const auto add = [&](const std::vector<double>& row) {
    for (const auto value : row) {
      bound = std::max(bound, value);
    }
  };
  for (const auto& table : rules.parallel) {
    std::ranges::for_each(table.spacing, add);
  }
  for (const auto& table : rules.two_widths) {
    for (const auto& row : table.rows) {
      add(row.spacing);
    }
  }
  return bound;
}
}  // namespace
Signal_metal_rules::Query Signal_metal_rules::query_of(const std::string& name) const {
  const auto& extension = extensions_.at(name);
  if (!extension.error.empty()) {
    return {extension.error};
  }
  if (const auto check = supported(rules_, dbu_,
                                   {
                                       name, {0, 0, 1, 1}
  });
      !check.legal) {
    return {check.reason};
  }
  const auto& rules = rules_.layers.at(name).rules;
  if (auto problem = spacing_problem(rules, dbu_); !problem.empty()) {
    return {std::move(problem)};
  }
  const auto spacing = rule_dbu(largest_spacing(rules), dbu_);
  return {{}, int64_t(std::max(spacing, extension.query_radius)), int64_t(std::max(spacing, extension.lateral))};
}
std::string Signal_metal_rules::unusable(const std::string& name) const {
  const auto it = queries_.find(name);
  return it == queries_.end() ? "unknown metal layer" : it->second.unusable;
}
std::optional<int64_t> Signal_metal_rules::clearance(const std::string& name) const {
  const auto it = queries_.find(name);
  return it == queries_.end() || !it->second.unusable.empty() ? std::nullopt : std::optional(std::max(it->second.clearance, obstruction_clearance(name)));
}
std::optional<int64_t> Signal_metal_rules::lateral_reach(const std::string& name) const {
  const auto it = queries_.find(name);
  return it == queries_.end() || !it->second.unusable.empty() ? std::nullopt : std::optional(std::max(it->second.lateral, obstruction_clearance(name)));
}
std::vector<Rect> small_enclosed_areas(std::span<const Rect> metal, long double minimum) {
  // Sweep the open space between metal intervals. Overlapping gaps in adjacent
  // slabs form one void. Gaps reaching the bounding box belong to the exterior.
  if (metal.size() < 4 || minimum <= 0) {
    return {};
  }
  using Interval = std::pair<double, double>;
  struct Edge {
    Interval span;
    int delta;
  };
  // Sorted by x, then by insertion: edges sharing an x apply in input order,
  // and the first inserted x of a group of equal values names its slab bound.
  struct Event {
    double x;
    uint32_t order;
    Edge edge;
  };
  std::vector<Event> events;
  events.reserve(2 * metal.size());
  Rect bounds{};
  bool seeded = false;
  for (const auto& r : metal) {
    if (r.empty()) {
      continue;
    }
    // A degenerate rectangle must not stretch the frame that separates holes from the exterior.
    bounds = seeded ? bounds.hull(r) : r;
    seeded = true;
    events.push_back({
        r.xl, uint32_t(events.size()), {{r.yl, r.yh}, 1}
    });
    events.push_back({
        r.xh, uint32_t(events.size()), {{r.yl, r.yh}, -1}
    });
  }
  std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.x < b.x || (!(b.x < a.x) && a.order < b.order); });
  struct Gap {
    Rect box;
    long double area;
    bool exterior;
  };
  Index_union_find components;
  std::vector<Gap> gaps;
  // Open metal intervals in ascending order with their multiplicity; a span
  // keeps the value it was first inserted with until its count returns to zero.
  std::vector<std::pair<Interval, int>> active;
  std::vector<size_t> prev, current;
  for (size_t group = 0; group < events.size();) {
    const auto xl = events[group].x;
    size_t end = group;
    for (; end < events.size() && !(xl < events[end].x); ++end) {
      const auto& edge = events[end].edge;
      auto slot = std::lower_bound(active.begin(), active.end(), edge.span, [](const auto& a, const Interval& b) { return a.first < b; });
      if (slot == active.end() || edge.span < slot->first) {
        slot = active.insert(slot, {edge.span, 0});
      }
      if ((slot->second += edge.delta) == 0) {
        active.erase(slot);
      }
    }
    if (end == events.size()) {
      break;
    }
    const auto xh = events[end].x;
    group = end;
    current.clear();
    size_t j = 0;
    const auto gap = [&](double yl, double yh) {
      if (yl >= yh) {
        return;
      }
      const auto id = components.add();
      gaps.push_back({
          {xl, yl, xh, yh},
          static_cast<long double>(xh - xl) * (yh - yl), xl == bounds.xl || xh == bounds.xh || yl == bounds.yl || yh == bounds.yh
      });
      current.push_back(id);
      while (j < prev.size() && gaps[prev[j]].box.yh <= yl) {
        ++j;
      }
      for (size_t k = j; k < prev.size() && gaps[prev[k]].box.yl < yh; ++k) {
        components.merge(id, prev[k]);
      }
    };
    double y = bounds.yl;
    for (const auto& [span, count] : active) {
      gap(y, span.first);
      y = std::max(y, span.second);
    }
    gap(y, bounds.yh);
    std::swap(prev, current);
  }
  for (size_t i = 0; i < gaps.size(); ++i) {
    const auto root = components.find(i);
    if (root != i) {
      gaps[root].area += gaps[i].area;
      gaps[root].box = gaps[root].box.hull(gaps[i].box);
      gaps[root].exterior |= gaps[i].exterior;
    }
  }
  std::vector<Rect> violations;
  for (size_t i = 0; i < gaps.size(); ++i) {
    if (components.find(i) == i && !gaps[i].exterior && gaps[i].area + 1e-9L < minimum) {
      violations.push_back(gaps[i].box);
    }
  }
  return violations;
}
void check_routed_pin_rules(const Technology& tech, const Floorplan& fp,
                            const std::function<void(const Shape&, const std::string&, const std::string&)>& violation) {
  std::set<std::string> layers;
  for (const auto& [name, macro] : tech.macros) {
    for (const auto& [pin_name, pin] : macro.pins) {
      for (const auto& shape : pin.shapes) {
        if (shape.obstruction_rule.pin_rule) {
          layers.insert(shape.layer);
        }
      }
    }
  }
  if (layers.empty()) {
    return;
  }
  const Signal_metal_rules rules(tech, fp);
  const auto index = routing_occupancy(tech, fp, fp.dbu, {}, nullptr, Signal_wires::include, layers);
  std::map<std::string, int64_t> width_bounds;
  std::vector<size_t> hits;
  const std::string any_net;
  for (size_t i = 0; i < index.size(); ++i) {
    // Most indexed shapes carry no pin rule; skip them before copying names.
    if (!index.obstruction_rule_at(i).pin_rule) {
      continue;
    }
    const auto pin = index.at(i);
    const auto& shape = pin.shape;
    const auto& rule = shape.obstruction_rule;
    if (!rule.pin_rule) {
      continue;
    }
    const bool is_cut = tech.cut_layers.contains(shape.layer);
    int64_t reach = 0;
    if (rule.has_spacing()) {
      reach = rule.spacing_dbu(fp.dbu);
    } else {
      auto [bound, inserted] = width_bounds.try_emplace(shape.layer);
      if (inserted) {
        if (is_cut) {
          bound->second = signal_cut_spacing(tech.cut_layers.at(shape.layer), fp.dbu);
        } else if (auto distance = rules.clearance(shape.layer)) {
          bound->second = *distance;
        } else {
          throw std::invalid_argument("unsupported LEF pin DESIGNRULEWIDTH spacing rules on " + shape.layer);
        }
      }
      reach = bound->second;
    }
    index.query_into(hits, shape.layer, shape.rect, reach, is_cut ? any_net : pin.net);
    for (const auto id : hits) {
      if (!index.routed_at(id)) {
        continue;
      }
      const auto wire = index.shape_at(id);
      const bool conflict = is_cut               ? violates_cut_spacing(wire.rect, shape.rect, reach, tech.clearance_measure)
                            : rule.has_spacing() ? spacing_conflict(wire.rect, shape.rect, reach, tech.clearance_measure)
                                                 : !rules.spacing(wire, shape).legal;
      if (conflict) {
        violation(wire, index.net_at(id), pin.net);
      }
    }
  }
}
}  // namespace livehd::physical
