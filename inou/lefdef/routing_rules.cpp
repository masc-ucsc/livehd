// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "routing_rules.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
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
  // A minimum-step rule is about the contour of the merged conductor; a pair
  // of rectangles cannot establish whether neighbouring same-net edges merge.
  if (!rules.min_step.empty()) {
    return reject("minimum-step contour check required");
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
}  // namespace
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
  if (r.wrong_way_min_width && wrong_way(shape.rect, layer.direction) && w < rule_dbu(*r.wrong_way_min_width, dbu)) {
    return reject("LEF58 wrong-direction minimum width");
  }
  if (r.max_width && w > std::floor(*r.max_width * dbu + 1e-9)) {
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
    if (const auto& direction = tech.layers.at(a.layer).direction; rule.wrong_direction && !wrong_way(a.rect, direction) && !wrong_way(b.rect, direction)) {
      // Preferred-direction wires still present wrong-direction edges at their ends.
      if (wrong_direction_conflict(rule, direction, a.rect, b.rect, dbu)) {
        return reject("LEF58 wrong-direction spacing");
      }
      continue;
    }
    // With only two rectangles the edge and run qualifiers can be ambiguous
    // after a same-net merge. Use the wrong-way spacing throughout that pair.
    if (rule.range) {
      const auto& range = *rule.range;
      if (!number(range[0]) || !number(range[1]) || range[0] > range[1]) {
        return reject("invalid spacing range");
      }
      const auto matches = [&](const Shape& shape) { return rule_width(shape) >= rule_dbu(range[0], dbu) && rule_width(shape) <= range[1] * dbu + 1e-9; };
      if (!matches(a) && !matches(b)) {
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
  for (const auto& table : r.parallel) {
    if (table.same_mask && a.obstruction_rule.mask && b.obstruction_rule.mask && a.obstruction_rule.mask != b.obstruction_rule.mask) {
      continue;
    }
    if (table.wrong_direction && !wrong_way(a.rect, tech.layers.at(a.layer).direction) && !wrong_way(b.rect, tech.layers.at(b.layer).direction)) {
      continue;
    }
    if (table.widths.empty() || table.lengths.empty() || table.spacing.size() != table.widths.size()
        || !std::is_sorted(table.widths.begin(), table.widths.end()) || !std::is_sorted(table.lengths.begin(), table.lengths.end())) {
      return reject("invalid parallel-run spacing table");
    }
    for (size_t i = 0; i < table.widths.size(); ++i) {
      if (!number(table.widths[i]) || table.spacing[i].size() != table.lengths.size()) {
        return reject("invalid parallel-run spacing row");
      }
      for (size_t j = 0; j < table.lengths.size(); ++j) {
        if (!std::isfinite(table.lengths[j]) || !number(table.spacing[i][j])) {
          return reject("invalid parallel-run spacing value");
        }
        // Include the first entry even below its threshold; higher entries
        // apply at their threshold (conservative at strict LEF boundaries).
        if ((i == 0 || max_width >= rule_dbu(table.widths[i], dbu)) && (j == 0 || run >= rule_dbu(table.lengths[j], dbu))) {
          required = std::max(required, rule_dbu(table.spacing[i][j], dbu));
        }
      }
    }
  }
  for (const auto& table : r.two_widths) {
    required = std::max(required, rule_dbu(table.spacing(rule_width(a) / dbu, rule_width(b) / dbu, std::max(0., run) / dbu), dbu));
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
class Property_tokens {
  std::vector<std::string> words_;
  size_t at_ = 0;

public:
  explicit Property_tokens(const std::string& text) : words_(lef58_tokens(text)) {}
  bool take(const std::string& word) {
    if (at_ < words_.size() && words_[at_] == word) {
      ++at_;
      return true;
    }
    return false;
  }
  void need(const std::string& word) {
    if (!take(word)) {
      throw std::invalid_argument("expected " + word + (end() ? " at the end" : " at '" + words_[at_] + "'"));
    }
  }
  std::string name() {
    if (end() || words_[at_] == ";") {
      throw std::invalid_argument("missing name");
    }
    return words_[at_++];
  }
  bool peek(const std::string& word) const { return at_ < words_.size() && words_[at_] == word; }
  bool numeric() const { return !end() && !words_[at_].empty() && std::string_view("0123456789.+-").contains(words_[at_].front()); }
  double value(bool signed_value = false) {
    if (at_ == words_.size()) {
      throw std::invalid_argument("missing numeric value");
    }
    const auto& word = words_[at_++];
    size_t used = 0;
    const auto value = std::stod(word, &used);
    if (used != word.size() || !std::isfinite(value) || (!signed_value && value < 0)) {
      throw std::invalid_argument("invalid numeric value");
    }
    return value;
  }
  bool end() const { return at_ == words_.size(); }
  void finish() {
    need(";");
    if (!end()) {
      throw std::invalid_argument("unexpected rule suffix");
    }
  }
};
Min_length_with_cut parse_min_length_with_cut(Property_tokens& tokens) {
  if (!tokens.take("MINLENGTHWITHCUT")) {
    tokens.need("MINLENGHTWITHCUT");
  }
  Min_length_with_cut rule{tokens.value(), false, {}};
  const auto at_side = [&] { return tokens.peek("FROMABOVE") || tokens.peek("FROMBELOW"); };
  auto side = at_side() ? tokens.name() : std::string{};
  tokens.need("CUTCLASSLIST");
  if (side.empty() && at_side()) {
    side = tokens.name();
  }
  while (!tokens.peek(";") && !at_side()) {
    if (tokens.numeric() || tokens.peek("CUTCLASSLIST") || tokens.peek("CUTCLASS")) {
      throw std::invalid_argument("expected a cut class");
    }
    auto name = tokens.name();
    if (name.find_first_of("(){}[],") != std::string::npos) {
      throw std::invalid_argument("unexpected cut class delimiter");
    }
    rule.classes.push_back(std::move(name));
  }
  if (side.empty() && at_side()) {
    side = tokens.name();
  }
  if (rule.length <= 0 || rule.classes.empty() || side.empty()) {
    throw std::invalid_argument("expected a positive minimum length, cut classes and a via direction");
  }
  rule.upper_landing = side == "FROMBELOW";
  return rule;
}
// Each CUTCLASS has its own count but shares the width and side of the statement.
void parse_minimum_cut(Property_tokens& tokens, std::vector<Minimum_cut>& rules) {
  tokens.need("MINIMUMCUT");
  const auto first = rules.size();
  const bool by_class = tokens.peek("CUTCLASS");
  do {
    auto& rule = rules.emplace_back();
    if (by_class) {
      tokens.need("CUTCLASS");
      rule.cut_class = tokens.name();
    }
    const auto count = tokens.name();
    const auto end = count.data() + count.size();
    const auto parsed = std::from_chars(count.data(), end, rule.cuts);
    if (parsed.ec != std::errc{} || parsed.ptr != end || rule.cuts <= 0) {
      throw std::invalid_argument("expected positive cut count");
    }
  } while (by_class && tokens.peek("CUTCLASS"));
  tokens.need("WIDTH");
  const auto width_um = tokens.value();
  const auto within = tokens.take("WITHIN") ? std::optional(tokens.value()) : std::nullopt;
  const auto side = tokens.peek("FROMABOVE") || tokens.peek("FROMBELOW") ? tokens.name() : std::string{};
  const auto except_width = tokens.take("EXCEPTOTHERWIDTH") ? std::optional(tokens.value()) : std::nullopt;
  for (auto& rule : std::span(rules).subspan(first)) {
    rule.width = width_um;
    rule.within = within;
    rule.connection = side;
    rule.except_other_width = except_width;
  }
}
}  // namespace
bool compile_lef58_metal_property(Metal_rules& rules, const std::string& name, const std::string& value) {
  const bool with_cut = name == "LEF58_MINLENGTHWITHCUT" || name == "LEF58_MINLENGHTWITHCUT";
  if (!with_cut && name != "LEF58_MINWIDTH" && name != "LEF58_SPACINGTABLE" && name != "LEF58_SPACING" && name != "LEF58_AREA" && name != "LEF58_MINIMUMCUT") {
    return false;
  }
  Property_tokens tokens(value);
  if (tokens.end()) {
    return false;
  }
  std::vector<Parallel_spacing> tables;
  std::vector<Metal_spacing> spacing;
  std::vector<Minimum_cut> minimum_cut;
  std::vector<Min_length_with_cut> lengths;
  auto min_width = rules.min_width, wrong_width = rules.wrong_way_min_width;
  auto area = rules.area;
  try {
    while (!tokens.end()) {
      if (with_cut) {
        lengths.push_back(parse_min_length_with_cut(tokens));
      } else if (name == "LEF58_MINIMUMCUT") {
        parse_minimum_cut(tokens, minimum_cut);
      } else if (name == "LEF58_MINWIDTH") {
        tokens.need("MINWIDTH");
        const auto w = tokens.value();
        auto& target = tokens.take("WRONGDIRECTION") ? wrong_width : min_width;
        target = std::max(target.value_or(0), w);
      } else if (name == "LEF58_SPACING") {
        tokens.need("SPACING");
        auto& rule = spacing.emplace_back();
        rule.distance = tokens.value();
        tokens.need("WRONGDIRECTION");
        auto& wrong = rule.wrong_direction.emplace();
        if (tokens.take("NONEOL")) {
          wrong.non_eol_width = tokens.value();
        }
        if (tokens.take("PRL")) {
          wrong.prl = tokens.value(true);
        }
        if (tokens.take("LENGTH")) {
          wrong.length = tokens.value();
        }
      } else if (name == "LEF58_AREA") {
        tokens.need("AREA");
        area = std::max(area, tokens.value());
      } else {
        tokens.need("SPACINGTABLE");
        tokens.need("PARALLELRUNLENGTH");
        auto& table = tables.emplace_back();
        table.wrong_direction = tokens.take("WRONGDIRECTION");
        table.same_mask = tokens.take("SAMEMASK");
        while (!tokens.peek("WIDTH")) {
          table.lengths.push_back(tokens.value(true));
        }
        if (table.lengths.empty() || !std::ranges::is_sorted(table.lengths)) {
          return false;
        }
        while (tokens.take("WIDTH")) {
          table.widths.push_back(tokens.value());
          auto& row = table.spacing.emplace_back();
          for (size_t i = 0; i < table.lengths.size(); ++i) {
            row.push_back(tokens.value());
          }
        }
        if (!std::ranges::is_sorted(table.widths)) {
          return false;
        }
      }
      tokens.need(";");
    }
  } catch (const std::invalid_argument&) {
    return false;
  } catch (const std::out_of_range&) {
    return false;
  }
  rules.min_width = min_width;
  rules.wrong_way_min_width = wrong_width;
  rules.area = area;
  rules.spacing.insert(rules.spacing.end(), spacing.begin(), spacing.end());
  for (auto& rule : lengths) {
    rules.min_length_with_cut.push_back(std::move(rule));
  }
  for (auto& rule : minimum_cut) {
    rules.minimum_cut.push_back(std::move(rule));
  }
  for (auto& table : tables) {
    rules.parallel.push_back(std::move(table));
  }
  rules.modeled_properties[name].push_back(value);
  return true;
}
Rule_check check_metal_union_context(const Shape& query, std::span<const Shape> context) {
  if (query.layer.empty() || !integral_dbu(query.rect) || query.rect.empty() || context.empty() || !union_covers(query, context)) {
    return reject("invalid native metal union context");
  }
  return {true, {}};
}
void Signal_metal_rules::Extension::parse_boundary(const std::string& key, const std::string& text, int64_t dbu) {
  Property_tokens t(text);
  do {
    if (key == "LEF58_BOUNDARYBLOCKAGE") {
      t.need("BOUNDARYBLOCKAGE");
      boundary = std::max(boundary, rule_dbu(t.value(), dbu));
    } else {
      const bool alias = key == "LEF58_BOUNDARYOLDBLOCKAGE";
      if (!alias || !t.take("BOUNDARYOLDBLOCKAGE")) {
        t.need("BOUNDARYEOLBLOCKAGE");
      }
      const auto size = t.value();
      double offset = 0;
      if (!alias || t.peek("OFFSET")) {
        t.need("OFFSET");
        offset = t.value();
      }
      if (t.take("PARALLEL")) {
        // Neighbour exemptions require more than this one rectangle.
        // Conservatively retain the entire blocked interval.
        t.value();
        t.need("WITHIN");
        t.value();
        t.need("SPACING");
        t.value();
      }
      end_bands.emplace_back(rule_dbu(offset, dbu), rule_dbu(offset + size, dbu));
    }
    t.need(";");
  } while (!t.end());
  std::ranges::sort(end_bands);
}
void Signal_metal_rules::Extension::parse_area(const std::string& text, int64_t dbu) {
  Property_tokens t(text);
  // Plain AREA is normally folded at import. A quoted property can
  // also mix plain and conditional statements.
  const auto distance = [&] { return rule_dbu(t.value(), dbu); };
  do {
    t.need("AREA");
    Area_rule rule;
    rule.area = t.value() * dbu * dbu;
    if (!number(rule.area)) {
      throw std::invalid_argument("invalid minimum area");
    }
    if (t.take("EXCEPTRECTANGLE")) {
      t.need(";");
      continue;
    }
    if (t.take("RECTWIDTH")) {
      rule.rect_width = std::floor(t.value() * dbu + 1e-9);
    } else if (t.take("EXCEPTMINWIDTH")) {
      rule.except_width = distance();
    } else {
      if (t.take("EXCEPTEDGELENGTH")) {
        rule.except_edge = distance();
        if (t.numeric()) {
          rule.min_edge = *rule.except_edge;
          rule.except_edge = distance();
          if (rule.min_edge > *rule.except_edge) {
            throw std::invalid_argument("reversed edge lengths");
          }
        }
      }
      if (t.take("EXCEPTMINSIZE")) {
        do {
          const double w = distance(), h = distance();
          rule.except_sizes.push_back({std::min(w, h), std::max(w, h)});
        } while (t.numeric());
      }
      if (t.take("EXCEPTSTEP")) {
        rule.except_step = {distance(), distance()};
      }
    }
    t.need(";");
    areas.push_back(std::move(rule));
  } while (!t.end());
}
void Signal_metal_rules::Extension::parse_keepout(const std::string& text, const std::string& direction) {
  Property_tokens t(text);
  do {
    t.need("EOLKEEPOUT");
    double low = 0, high = t.value();
    if (t.numeric()) {
      low = high;
      high = t.value();
    }
    if (low >= high) {
      throw std::invalid_argument("invalid EOL width range");
    }
    std::optional<bool> vertical;
    const bool preferred = t.take("RIGHTWAYONLY");
    if (preferred || t.take("WRONGWAYONLY")) {
      if (direction != "VERTICAL" && direction != "HORIZONTAL") {
        throw std::invalid_argument("missing preferred direction");
      }
      vertical = preferred == (direction == "VERTICAL");
    }
    t.need("EXTENSION");
    // LEF order is backward, side, forward (not x/y or wire direction).
    const auto backward = t.value(), side = t.value(), forward = t.value();
    std::optional<std::array<double, 2>> except_within;
    if (t.take("EXCEPTWITHIN")) {
      const double lo = t.value(true), hi = t.value(true);
      if (lo > hi) {
        throw std::invalid_argument("reversed EXCEPTWITHIN interval");
      }
      except_within = {lo, hi};
    }
    // A pair of rectangles cannot show the masks, cuts, third wires or other
    // statements of a class that the remaining conditions depend on. Each of
    // them only narrows the rule, so apply the keepout as if it always held.
    if (t.take("CLASS")) {
      t.name();
      t.take("OTHERENDEOL");
    }
    const bool corner_only = t.take("CORNERONLY");
    std::optional<bool> except_from_front;
    std::optional<double> exact_aligned;
    if (corner_only) {
      if (t.take("EXCEPTFROM")) {
        except_from_front = t.take("FRONTEDGE");
        if (!*except_from_front) {
          t.need("BACKEDGE");
          if (t.peek("FORWARDGAP")) {
            // Forbids gaps larger than forwardExt, which a keepout cannot express.
            throw std::invalid_argument("unsupported FORWARDGAP");
          }
          if (t.take("EXACTALIGNED")) {
            exact_aligned = t.value();
          }
        }
      }
      if (t.take("MASK")) {
        const auto mask = t.value();
        if (mask < 1 || mask != std::floor(mask)) {
          throw std::invalid_argument("invalid MASK number");
        }
        t.take("TWOSIDES");
        t.take("SAMEMASK");
      } else if (!t.take("DIFFMASK")) {
        t.take("SAMEMASK");
      }
      for (const char* window : {"EXCEPTSAMESIDEMETAL", "EXCEPTNOOPPSIDEMETAL"}) {
        if (t.take(window)) {
          t.value();
          t.value();
          t.value();
        }
      }
      if (t.take("EXCEPTLINEENDSPACING")) {
        t.value();
      } else {
        t.take("EXCEPTLINEENDGAP");
      }
      for (const char* distance : {"EOLWITHINCUT", "EXCEPTEOLSPACING"}) {
        if (t.take(distance)) {
          t.value();
        }
      }
    }
    t.take("EXCEPTSAMEMETAL");  // spacing() compares different nets
    t.need(";");
    keepouts.push_back({low, high, backward, side, forward, corner_only, vertical, except_within, except_from_front, exact_aligned});
    const auto reach = high + backward + side + std::max(forward, exact_aligned.value_or(0));
    if (!number(reach)) {
      throw std::invalid_argument("unrepresentable keepout");
    }
    query_radius = std::max(query_radius, reach);
    lateral = std::max(lateral, side);
  } while (!t.end());
}
Signal_metal_rules::Signal_metal_rules(const Technology& tech, const Floorplan& fp) : die_(fp.die), dbu_(fp.dbu) {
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
    for (auto it = layer.rules.properties.begin(); it != layer.rules.properties.end();) {
      const auto& key = it->first;
      try {
        if (it->second.empty()) {
          throw std::invalid_argument("empty property");
        }
        for (const auto& text : it->second) {
          if (key == "LEF58_ENCLOSUREWITHEOL") {
            // Validate all statements together. Only a via has a cut to enclose.
            compiled_enclosure_with_eol(layer.rules, dbu_);
            break;
          }
          if (key == "LEF58_BOUNDARYBLOCKAGE" || key == "LEF58_BOUNDARYEOLBLOCKAGE" || key == "LEF58_BOUNDARYOLDBLOCKAGE") {
            if (die_.empty() || !integral_dbu(die_) || (layer.direction != "HORIZONTAL" && layer.direction != "VERTICAL")) {
              throw std::invalid_argument("boundary rule requires a die and preferred direction");
            }
            extension.parse_boundary(key, text, dbu_);
            continue;
          }
          if (key == "LEF58_AREA") {
            extension.parse_area(text, dbu_);
            continue;
          }
          if (key == "LEF58_EOLKEEPOUT") {
            extension.parse_keepout(text, layer.direction);
            continue;
          }
          Property_tokens t(text);
          double keepout = 0;
          if (key == "LEF58_SPACING") {
            t.need("SPACING");
            const auto spacing = t.value();
            t.need("ENDOFLINE");
            const auto eol_width = t.value();
            t.need("WITHIN");
            const auto within = t.value();
            t.need("ENDTOEND");
            const auto end_to_end = t.value();
            extension.eol.push_back({eol_width, spacing, within, end_to_end});
            keepout = std::max({spacing, eol_width, within, end_to_end});
            extension.lateral = std::max({extension.lateral, spacing, within});
            if (t.take("PARALLELEDGE")) {
              const auto par_space = t.value();
              t.need("WITHIN");
              const auto par_within = t.value();
              keepout = std::max({keepout, par_space, par_within});
              extension.lateral = std::max({extension.lateral, par_space, par_within});
            }
            t.finish();
          } else if (key == "LEF58_CORNERSPACING") {
            t.need("CORNERSPACING");
            t.need("CONVEXCORNER");
            if (t.take("CORNERONLY")) {
              keepout = t.value();
            }
            t.need("WIDTH");
            t.value();
            t.need("SPACING");
            const auto spacing = t.value();
            extension.corner_spacing.push_back(spacing);
            keepout = std::max(keepout, spacing);
            extension.lateral = std::max(extension.lateral, keepout);
            t.finish();
          } else if (key == "LEF58_WIDTHTABLE") {
            t.need("WIDTHTABLE");
            std::vector<double> widths;
            while (!t.take(";")) {
              const auto w = t.value();
              if (w <= 0 || (!widths.empty() && w <= widths.back())) {
                throw std::invalid_argument("unordered width table");
              }
              widths.push_back(w);
            }
            if (widths.empty() || !t.end() || (!extension.widths.empty() && extension.widths != widths)) {
              throw std::invalid_argument("invalid or conflicting width table");
            }
            extension.widths = std::move(widths);
          } else if (key == "LEF58_RIGHTWAYONGRIDONLY") {
            t.need("RIGHTWAYONGRIDONLY");
            t.finish();
            extension.right_way = extension.explicit_tracks = true;
          } else if (key == "LEF58_RECTONLY") {
            t.need("RECTONLY");
            t.finish();
          } else if (key == "LEF58_PITCH") {
            t.need("PITCH");
            const auto pitch = t.value();
            t.need("FIRSTLASTPITCH");
            if (pitch <= 0 || t.value() < pitch) {
              throw std::invalid_argument("invalid first/last pitch");
            }
            t.finish();
            // Actual generated tracks carry the row-boundary pattern; never
            // replace them with an inferred uniform grid from LEF PITCH.
            extension.explicit_tracks = true;
          } else {
            throw std::invalid_argument("unmodeled property");
          }
          if (!number(keepout)) {
            throw std::invalid_argument("unrepresentable keepout");
          }
          extension.query_radius = std::max(extension.query_radius, keepout);
        }
      } catch (const std::exception& error) {
        extension.error = key + ": " + error.what();
        break;
      }
      layer.rules.unsupported.erase("PROPERTY " + key);
      it = layer.rules.properties.erase(it);
    }
    if (!extension.areas.empty() && number(layer.rules.area)) {
      // A matching RECTWIDTH replaces even the classic minimum. Evaluate
      // both in one place, leaving the imported technology untouched.
      extension.areas.push_back({.area = layer.rules.area * dbu_ * dbu_});
      layer.rules.area = 0;
    }
  }
}
std::vector<int64_t> Signal_metal_rules::candidate_widths(const std::string& name) const {
  const auto it = extensions_.find(name);
  if (it == extensions_.end() || !it->second.error.empty()) {
    return {};
  }
  auto widths = it->second.widths;
  if (widths.empty()) {
    widths.push_back(rules_.layers.at(name).width);
  }
  std::vector<int64_t> result;
  for (const auto w : widths) {
    const auto value = w * dbu_;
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
double Signal_metal_rules::boundary_inset(const std::string& name, double distance, double grid) const {
  for (const auto& [start, stop] : extensions_.at(name).end_bands) {
    if (distance >= start && distance < stop) {
      distance += std::ceil((stop - distance) / grid) * grid;
    }
  }
  return distance;
}
Rule_check Signal_metal_rules::rectangle(const Shape& shape) const {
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
  if (!extension.widths.empty()
      && std::none_of(extension.widths.begin(), extension.widths.end(), [&](double w) { return std::abs(w * dbu_ - width(shape.rect)) < 1e-9; })) {
    return reject("LEF58 width table");
  }
  const auto& direction = rules_.layers.at(shape.layer).direction;
  const bool horizontal = direction == "HORIZONTAL";
  const auto& r = shape.rect;
  if (!extension.areas.empty()) {
    const double length = std::max(r.xh - r.xl, r.yh - r.yl);
    if (minimum_area_length(shape.layer, width(r), length, 1) > length) {
      return reject("LEF58 minimum area");
    }
  }
  if (extension.boundary > 0 || !extension.end_bands.empty()) {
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
  if (extension.right_way
      && ((horizontal && shape.rect.xh - shape.rect.xl < shape.rect.yh - shape.rect.yl)
          || (!horizontal && shape.rect.yh - shape.rect.yl < shape.rect.xh - shape.rect.xl))) {
    return reject("LEF58 right-way routing required");
  }
  if (extension.explicit_tracks) {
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
Rule_check Signal_metal_rules::spacing_with_union(const Shape& a, const Shape& b, std::span<const Shape> a_union, std::span<const Shape> b_union) const {
  return spacing_context(a, b, a_union, b_union, {});
}
Rule_check Signal_metal_rules::spacing_context(const Shape& a, const Shape& b, std::span<const Shape> a_union, std::span<const Shape> b_union,
                                               const std::function<bool(const Rect&)>& existing_target) const {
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
  const auto a_exposed = a_union.empty() ? std::vector<Rect_edge>{} : exposed_edges(a.layer, a_union, &a.rect);
  const auto b_exposed = b_union.empty() ? std::vector<Rect_edge>{} : exposed_edges(b.layer, b_union, &b.rect);
  const std::span<const Rect_edge> a_edges = a_union.empty() ? std::span<const Rect_edge>(a_rect_edges) : a_exposed;
  const std::span<const Rect_edge> b_edges = b_union.empty() ? std::span<const Rect_edge>(b_rect_edges) : b_exposed;
  const auto& extension = extensions_.at(a.layer);
  const auto directed = [&](std::span<const Rect_edge> source_edges, std::span<const Rect_edge> target_edges, const Shape& source_shape,
                            const Shape& target_shape, bool existing_source) -> Rule_check {
    const auto& target = target_shape.rect;
    const auto end_width = [this](const Shape& shape, const Rect_edge& edge) {
      return shape.obstruction_rule.kind == Obstruction_rule::design_rule_width ? shape.obstruction_rule.microns * dbu_ : edge.hi - edge.lo;
    };
    for (const auto& rule : extension.eol) {
      for (const auto& edge : source_edges) {
        if (end_width(source_shape, edge) >= rule_dbu(rule.width, dbu_)) {
          continue;
        }
        for (const auto& other : target_edges) {
          if (edge.vertical != other.vertical || edge.positive == other.positive) {
            continue;
          }
          const auto distance = (other.coordinate - edge.coordinate) * (edge.positive ? 1 : -1);
          if (distance < 0) {
            continue;
          }
          const bool both_eol = end_width(target_shape, other) < rule_dbu(rule.width, dbu_);
          const auto within = both_eol ? 0. : rule_dbu(rule.within, dbu_);
          if (std::min(edge.hi + within, other.hi) <= std::max(edge.lo - within, other.lo)) {
            continue;
          }
          if (distance < rule_dbu(both_eol ? rule.end_to_end : rule.spacing, dbu_)) {
            const auto region = edge_region(edge, 0, rule_dbu(both_eol ? rule.end_to_end : rule.spacing, dbu_), within);
            if (existing_source && existing_target && existing_target(region.intersection(target))) {
              continue;
            }
            return reject("LEF58 facing EOL spacing");
          }
        }
      }
    }
    for (const auto& rule : extension.keepouts) {
      for (const auto& edge : source_edges) {
        const auto length = end_width(source_shape, edge);
        if (length < rule_dbu(rule.min_width, dbu_) || length >= rule_dbu(rule.width, dbu_) || (rule.vertical_edge && edge.vertical != *rule.vertical_edge)) {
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
            const auto exact = rule_dbu(*rule.exact_aligned, dbu_);
            if (distance < exact && !(existing_source && existing_target && existing_target(edge_region(edge, 0, exact, 0).intersection(target)))) {
              return reject("LEF58 EOL keepout");
            }
            // A wider rectangle can contribute other corners that still need the ordinary keepout.
            if (lo >= edge.lo && hi <= edge.hi) {
              continue;
            }
          }
        }
        const auto region = edge_region(edge, rule_dbu(rule.backward, dbu_), rule_dbu(rule.forward, dbu_), rule_dbu(rule.side, dbu_));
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
            if ((end > edge.hi + lo * dbu_ + 1e-9 && start < edge.hi + hi * dbu_ - 1e-9)
                || (start < edge.lo - lo * dbu_ - 1e-9 && end > edge.lo - hi * dbu_ + 1e-9)) {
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
  // Only diagonally facing convex corners qualify. Side-by-side rectangles
  // whose projections overlap are governed by spacing/PRL, not corner rules.
  if ((a.rect.xh <= b.rect.xl || b.rect.xh <= a.rect.xl) && (a.rect.yh <= b.rect.yl || b.rect.yh <= a.rect.yl)) {
    const auto dx = std::max(a.rect.xl - b.rect.xh, b.rect.xl - a.rect.xh);
    const auto dy = std::max(a.rect.yl - b.rect.yh, b.rect.yl - a.rect.yh);
    for (auto spacing : extension.corner_spacing) {
      // The supported one-row WIDTH table is conservatively applied to all
      // widths; CORNERTOCORNER/Euclidean and multi-row forms remain rejected.
      if (dx < rule_dbu(spacing, dbu_) && dy < rule_dbu(spacing, dbu_)) {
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
std::optional<int64_t> Signal_metal_rules::clearance(const std::string& name) const {
  const auto extension = extensions_.find(name);
  if (extension == extensions_.end() || !extension->second.error.empty()
      || !supported(rules_, dbu_,
                    {
                        name, {0, 0, 1, 1}
  })
              .legal) {
    return {};
  }
  const auto& rules = rules_.layers.at(name).rules;
  double bound = 0;
  bool valid = true;
  const auto add = [&](double v) {
    if (!number(v) || v * dbu_ > std::numeric_limits<int32_t>::max()) {
      valid = false;
    } else {
      bound = std::max(bound, rule_dbu(v, dbu_));
    }
  };
  add(extension->second.query_radius);
  for (const auto& spacing : rules.spacing) {
    add(spacing.distance);
    if (spacing.range && (!number((*spacing.range)[0]) || !number((*spacing.range)[1]) || (*spacing.range)[0] > (*spacing.range)[1])) {
      valid = false;
    }
    if (spacing.eol) {
      if (!number(spacing.eol->width)) {
        valid = false;
      }
      add(spacing.eol->within);
      if (spacing.eol->parallel_edge) {
        for (auto v : *spacing.eol->parallel_edge) {
          add(v);
        }
      }
    }
  }
  for (const auto& table : rules.parallel) {
    if (table.widths.empty() || table.lengths.empty() || table.spacing.size() != table.widths.size()
        || !std::is_sorted(table.widths.begin(), table.widths.end()) || !std::is_sorted(table.lengths.begin(), table.lengths.end())) {
      valid = false;
    }
    for (auto v : table.widths) {
      if (!number(v)) {
        valid = false;
      }
    }
    for (auto v : table.lengths) {
      if (!std::isfinite(v)) {
        valid = false;
      }
    }
    for (const auto& row : table.spacing) {
      if (row.size() != table.lengths.size()) {
        valid = false;
      }
      for (auto v : row) {
        add(v);
      }
    }
  }
  for (const auto& table : rules.two_widths) {
    for (const auto& row : table.rows) {
      for (auto value : row.spacing) {
        add(value);
      }
    }
  }
  if (!valid || (rules.spacing.empty() && rules.parallel.empty() && rules.two_widths.empty())) {
    return {};
  }
  return std::max(int64_t(bound), obstruction_clearance(name));
}
std::optional<int64_t> Signal_metal_rules::lateral_reach(const std::string& name) const {
  if (!clearance(name)) {
    return {};
  }
  const auto& rules = rules_.layers.at(name).rules;
  double bound = extensions_.at(name).lateral;
  for (const auto& spacing : rules.spacing) {
    bound = std::max(bound, spacing.distance);
    if (spacing.eol) {
      bound = std::max(bound, spacing.eol->within);
      if (spacing.eol->parallel_edge) {
        for (auto v : *spacing.eol->parallel_edge) {
          bound = std::max(bound, v);
        }
      }
    }
  }
  for (const auto& table : rules.parallel) {
    for (const auto& row : table.spacing) {
      for (auto v : row) {
        bound = std::max(bound, v);
      }
    }
  }
  for (const auto& table : rules.two_widths) {
    for (const auto& row : table.rows) {
      for (auto value : row.spacing) {
        bound = std::max(bound, value);
      }
    }
  }
  return std::max(int64_t(rule_dbu(bound, dbu_)), obstruction_clearance(name));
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
