// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cut_rules.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <sstream>
#include <stdexcept>
namespace livehd::physical {
int64_t exact_units(double um, int64_t dbu) {
  const double v       = um * dbu;
  const auto   rounded = rounded_dbu(v, 1e-7);
  if (!rounded || v < 0) {
    throw std::invalid_argument("via dimension is not representable in integer DBU");
  }
  return *rounded;
}
std::vector<std::string> lef58_tokens(const std::string& text) {
  std::string spaced;
  for (auto c : text) {
    if (c == ';') {
      spaced += " ; ";
    } else {
      spaced += c;
    }
  }
  std::istringstream       input(spaced);
  std::vector<std::string> out;
  for (std::string s; input >> s;) {
    out.push_back(s);
  }
  return out;
}
namespace {
double number(const std::string& s) {
  size_t     n = 0;
  const auto v = std::stod(s, &n);
  if (n != s.size() || !std::isfinite(v) || v < 0) {
    throw std::invalid_argument("invalid cut-rule numeric value");
  }
  return v;
}
}  // namespace
void read_width_via_rules(Technology& tech) {
  tech.width_via_rules.clear();
  const auto table = tech.library_rules.find("LEF58_METALWIDTHVIAMAP");
  if (table == tech.library_rules.end()) {
    return;
  }
  for (const auto& text : table->second) {
    const auto words = lef58_tokens(text);
    size_t     i     = 0;
    const auto take  = [&](std::string_view token) {
      if (i == words.size() || words[i] != token) {
        return false;
      }
      ++i;
      return true;
    };
    while (i < words.size()) {
      if (!take("METALWIDTHVIAMAP")) {
        throw std::invalid_argument("expected METALWIDTHVIAMAP");
      }
      const bool by_class = take("USEVIACUTCLASS");
      do {
        if (!take("VIA") || i + 3 >= words.size()) {
          throw std::invalid_argument("incomplete METALWIDTHVIAMAP entry");
        }
        const auto&    layer = words[i++];
        const double   w1 = number(words[i++]), w2 = number(words[i++]);
        Width_via_rule rule{
            {w1, w1},
            {w2, w2},
            {},
            false,
            by_class
        };
        // Four numbers give two ranges. A via name may begin with any character, so test for a whole number.
        const auto numeric = [](const std::string& word) {
          char* end = nullptr;
          std::strtod(word.c_str(), &end);
          return end != word.c_str() && *end == '\0';
        };
        if (numeric(words[i])) {
          if (i + 2 >= words.size()) {
            throw std::invalid_argument("incomplete METALWIDTHVIAMAP width range");
          }
          rule.below[1]  = w2;
          rule.above     = {number(words[i]), number(words[i + 1])};
          i             += 2;
        }
        rule.via = words[i++];
        if (rule.via == ";" || rule.below[0] > rule.below[1] || rule.above[0] > rule.above[1]) {
          throw std::invalid_argument("invalid METALWIDTHVIAMAP entry");
        }
        rule.pg_only = take("PGVIA");
        tech.width_via_rules[layer].push_back(std::move(rule));
      } while (!take(";"));
    }
  }
}
std::optional<bool> mapped_via(const Technology& tech, const std::string& cut, double below, double above, bool power,
                               const std::string& via) {
  const auto rules = tech.width_via_rules.find(cut);
  if (rules == tech.width_via_rules.end()) {
    return {};
  }
  const auto inside
      = [](double width, const std::array<double, 2>& range) { return width >= range[0] - 1e-12 && width <= range[1] + 1e-12; };
  std::optional<bool> match;
  for (const auto& r : rules->second) {
    if (r.pg_only != power || !inside(below, r.below) || !inside(above, r.above)) {
      continue;
    }
    if (r.via == via) {
      return true;
    }
    match = false;
  }
  return match;
}
double pin_width_through(std::span<const Rect> pin, bool horizontal, double x, double y) {
  const double pos = horizontal ? x : y, across = horizontal ? y : x;
  double       width = 0;
  for (const bool before : {false, true}) {
    std::vector<std::pair<double, double>> spans;
    for (const auto& r : pin) {
      const double lo = horizontal ? r.xl : r.yl, hi = horizontal ? r.xh : r.yh;
      if (before ? lo < pos && pos <= hi : lo <= pos && pos < hi) {
        spans.emplace_back(horizontal ? r.yl : r.xl, horizontal ? r.yh : r.xh);
      }
    }
    for (const auto& [lo, hi] : merge_intervals(std::move(spans))) {
      if (lo <= across && across <= hi) {
        width = std::max(width, hi - lo);
      }
    }
  }
  return width;
}
std::map<std::string, std::array<int64_t, 2>> cut_classes(const Cut_layer& cut, int64_t dbu, std::set<std::string>* single_cut) {
  std::map<std::string, std::array<int64_t, 2>> result;
  if (!cut.properties.contains("LEF58_CUTCLASS")) {
    return result;
  }
  for (const auto& text : cut.properties.at("LEF58_CUTCLASS")) {
    const auto words = lef58_tokens(text);
    size_t     i     = 0;
    while (i < words.size()) {
      if (i + 4 >= words.size() || words[i++] != "CUTCLASS") {
        throw std::invalid_argument("unsupported CUTCLASS syntax");
      }
      const auto name = words[i++];
      if (words[i++] != "WIDTH") {
        throw std::invalid_argument("unsupported CUTCLASS width");
      }
      const auto width  = exact_units(number(words[i++]), dbu);
      auto       height = width;
      if (i + 1 < words.size() && words[i] == "LENGTH") {
        ++i;
        height = exact_units(number(words[i++]), dbu);
      }
      double count = 1;
      if (i + 1 < words.size() && words[i] == "CUTS") {
        ++i;
        count = number(words[i++]);
        if (count < 1 || count != std::floor(count)) {
          throw std::invalid_argument("invalid cut class count");
        }
      }
      if (i == words.size() || words[i++] != ";" || width == 0 || height == 0
          || !result.emplace(name, std::array{width, height}).second) {
        throw std::invalid_argument("unsupported or duplicate cut class");
      }
      if (single_cut && count == 1) {
        single_cut->insert(name);
      }
    }
  }
  return result;
}
// Compute a conservative scalar keepout from the class-pair matrix. A dash inherits DEFAULT.
std::optional<int64_t> cut_table_spacing(const Cut_layer& cut, int64_t dbu,
                                         const std::map<std::string, std::array<int64_t, 2>>& classes) {
  if (!cut.properties.contains("LEF58_SPACINGTABLE")) {
    return {};
  }
  int64_t maximum = 0;
  for (const auto& text : cut.properties.at("LEF58_SPACINGTABLE")) {
    const auto w = lef58_tokens(text);
    if (w.size() < 8 || w[0] != "SPACINGTABLE" || w[1] != "DEFAULT" || w[3] != "CUTCLASS") {
      throw std::invalid_argument("unsupported cut spacing table header");
    }
    const auto               spacing = exact_units(number(w[2]), dbu);
    size_t                   i       = 4;
    std::vector<std::string> names;
    while (i < w.size() && classes.contains(w[i]) && std::find(names.begin(), names.end(), w[i]) == names.end()) {
      names.push_back(w[i++]);
    }
    if (names.empty()) {
      throw std::invalid_argument("empty cut spacing table");
    }
    for (const auto& name : names) {
      if (i == w.size() || w[i++] != name) {
        throw std::invalid_argument("unsupported cut spacing table rows");
      }
      for (size_t col = 0; col < 2 * names.size(); ++col) {
        if (i == w.size()) {
          throw std::invalid_argument("incomplete cut spacing table row");
        }
        if (w[i] != "-") {
          // A scalar cut keepout must cover either direction and every class pair.
          maximum = std::max(maximum, exact_units(number(w[i]), dbu));
        }
        ++i;
      }
    }
    if (i + 1 != w.size() || w[i] != ";") {
      throw std::invalid_argument("unsupported cut spacing table tail");
    }
    maximum = std::max(maximum, spacing);
  }
  return maximum;
}
std::vector<std::array<int64_t, 2>> cut_enclosures(const Cut_layer& cut, int64_t dbu,
                                                   const std::map<std::string, std::array<int64_t, 2>>& classes,
                                                   const std::array<int64_t, 2>& cut_size, bool above, const Layer& metal,
                                                   const std::array<int64_t, 2>& extent, Cut_enclosure_policy policy) {
  std::vector<std::array<int64_t, 2>> result;
  auto                                min_enc = cut.enclosure[above];
  bool                                bounded = min_enc[0] > 0 || min_enc[1] > 0;
  std::array<double, 2>               short_landing{};
  for (const auto& enc : cut.qualified_enclosures) {
    if ((!enc.side.empty() && enc.side != (above ? "ABOVE" : "BELOW"))
        || (enc.width && std::min(extent[0], extent[1]) < rule_dbu(*enc.width, dbu))) {
      continue;
    }
    const std::array<double, 2> need{std::min(enc.first, enc.second), std::max(enc.first, enc.second)};
    if (enc.length && std::max(extent[0], extent[1]) < rule_dbu(*enc.length, dbu)) {
      // LENGTH offers an alternative to landings long enough through the cut. A shorter landing cannot use it.
      short_landing = {std::max(short_landing[0], need[0]), std::max(short_landing[1], need[1])};
      continue;
    }
    // The single-landing query cannot prove an extra cut, so keep the enclosure when that exception is present.
    bounded = true;
    min_enc = {std::max(min_enc[0], need[0]), std::max(min_enc[1], need[1])};
  }
  if (!bounded) {
    // No other rule covers this landing: its overhangs must not fall below the alternative it failed to qualify for.
    min_enc = short_landing;
  }
  const auto small = exact_units(min_enc[0], dbu), large = exact_units(min_enc[1], dbu);
  const std::array<int64_t, 2> classic = metal.direction == "HORIZONTAL" ? std::array{large, small} : std::array{small, large};
  // LEF58_EOLENCLOSURE: a cut on a wire narrower than eolWidth keeps the overhang toward the ends of the wire,
  // whichever alternative supplies the rest. The supported form is "EOLENCLOSURE eolWidth [ABOVE|BELOW] overhang ;".
  int64_t                      toward_end = 0;
  if (const auto eol = cut.properties.find("LEF58_EOLENCLOSURE"); eol != cut.properties.end()) {
    for (const auto& text : eol->second) {
      const auto w = lef58_tokens(text);
      for (size_t i = 0; i < w.size();) {
        if (w[i++] != "EOLENCLOSURE" || i == w.size()) {
          throw std::invalid_argument("unsupported EOL enclosure syntax");
        }
        const auto eol_width  = number(w[i++]) * dbu;
        bool       applicable = true;
        if (i < w.size() && (w[i] == "ABOVE" || w[i] == "BELOW")) {
          applicable = (w[i++] == "ABOVE") == above;
        }
        if (i + 1 >= w.size() || w[i + 1] != ";") {
          throw std::invalid_argument("unsupported EOL enclosure modifiers");
        }
        const auto overhang  = exact_units(number(w[i]), dbu);
        i                   += 2;
        if (applicable && std::min(extent[0], extent[1]) < eol_width) {
          toward_end = std::max(toward_end, overhang);
        }
      }
    }
  }
  const auto with_eol = [&](std::vector<std::array<int64_t, 2>> alternatives) {
    for (auto& e : alternatives) {
      for (int axis = 0; axis < 2; ++axis) {
        if (extent[axis] >= extent[1 - axis]) {  // the wire runs along this axis; a square landing ends both ways
          e[axis] = std::max(e[axis], toward_end);
        }
      }
    }
    return alternatives;
  };
  if (!cut.properties.contains("LEF58_ENCLOSURE")) {
    return with_eol({classic});
  }
  for (const auto& text : cut.properties.at("LEF58_ENCLOSURE")) {
    const auto w = lef58_tokens(text);
    size_t     i = 0;
    while (i < w.size()) {
      const auto begin = i;
      while (i < w.size() && w[i] != ";") {
        ++i;
      }
      if (i == w.size()) {
        throw std::invalid_argument("unterminated enclosure rule");
      }
      const auto end = i++;
      size_t     j   = begin;
      if (end - j < 5 || w[j++] != "ENCLOSURE" || w[j++] != "CUTCLASS") {
        throw std::invalid_argument("unsupported enclosure syntax");
      }
      const auto cls = classes.find(w[j++]);
      if (cls == classes.end()) {
        throw std::invalid_argument("unknown enclosure cut class");
      }
      bool applicable = cls->second == cut_size;
      if (w[j] == "ABOVE" || w[j] == "BELOW") {
        const bool rule_above  = w[j++] == "ABOVE";
        applicable            &= rule_above == above;
      }
      int64_t x = 0, y = 0;
      if (w[j] == "EOL") {
        if (end - j != 4) {
          throw std::invalid_argument("unsupported EOL enclosure");
        }
        // LEF EOL enclosure applies only to an edge shorter than eolWidth.
        // Thresholds need not lie on the manufacturing/DBU grid (ASAP7 uses
        // 24.25 nm); rounding one would change the strict boundary test.
        const auto eol_width = number(w[++j]) * dbu;
        ++j;
        x = exact_units(number(w[j++]), dbu);
        y = exact_units(number(w[j++]), dbu);
        if (policy == Cut_enclosure_policy::lef && std::min(extent[0], extent[1]) >= eol_width) {
          continue;
        }
        if (extent[0] < extent[1]) {
          std::swap(x, y);
        } else if (extent[0] == extent[1]) {
          x = y = std::max(x, y);
        }
      } else if (w[j] == "END") {
        if (end - j != 4 || w[j + 2] != "SIDE") {
          throw std::invalid_argument("unsupported END/SIDE enclosure");
        }
        x = exact_units(number(w[j + 1]), dbu);
        y = exact_units(number(w[j + 3]), dbu);
        j = end;
        if (cut_size[0] < cut_size[1]) {
          std::swap(x, y);
        }
      } else {
        if (end - j != 2) {
          throw std::invalid_argument("unsupported enclosure modifiers");
        }
        x = exact_units(number(w[j++]), dbu);
        y = exact_units(number(w[j++]), dbu);
        if ((metal.direction == "VERTICAL" && x > y) || (metal.direction == "HORIZONTAL" && x < y)) {
          std::swap(x, y);
        }
      }
      if (applicable) {
        result.push_back({std::max(x, classic[0]), std::max(y, classic[1])});
      }
    }
  }
  if (result.empty()) {
    result.push_back(classic);
  }
  return with_eol(std::move(result));
}
int minimum_cuts(const Technology& tech, const std::string& lower, const std::string& upper, double lower_width,
                 double upper_width) {
  int        cuts  = 1;
  const auto apply = [&](const std::string& layer, double width, const char* other_side) {
    const auto it = tech.layers.find(layer);
    if (it == tech.layers.end()) {
      return;
    }
    for (const auto& rule : it->second.rules.minimum_cut) {
      if (rule.connection != other_side && width > rule.width + 1e-9) {
        cuts = std::max(cuts, rule.cuts);
      }
    }
  };
  apply(lower, lower_width, "FROMBELOW");  // the via reaches the lower layer from above
  apply(upper, upper_width, "FROMABOVE");
  return cuts;
}
std::optional<int64_t> unqualified_cut_spacing(const Cut_layer& cut, int64_t dbu, std::string* error) {
  const auto reject = [&](const char* reason) -> std::optional<int64_t> {
    if (error) {
      *error = reason;
    }
    return {};
  };
  double spacing = 0;
  for (auto value : cut.spacing) {
    if (!std::isfinite(value) || value < 0) {
      return reject("invalid cut spacing");
    }
    spacing = std::max(spacing, rule_dbu(value, dbu));
  }
  if (!std::isfinite(spacing) || spacing > std::numeric_limits<int32_t>::max()) {
    return reject("unrepresentable cut spacing");
  }
  return int64_t(spacing);
}
int64_t conditional_cut_spacing_bound(const Cut_layer& cut, int64_t dbu) {
  int64_t bound = 0;
  if (cut.array_spacing) {
    bound = exact_units(cut.array_spacing->cut_spacing, dbu);
    for (const auto& [count, spacing] : cut.array_spacing->cuts) {
      bound = std::max(bound, exact_units(spacing, dbu));
    }
  }
  // An edge gap of d also guarantees a centre distance of at least d. Where
  // the scalar router cannot prove a qualifier false, reserve its full gap.
  for (const auto& rule : cut.qualified_spacing) {
    if (rule.other_layer.empty() && !rule.stack) {
      bound = std::max(bound, exact_units(rule.distance, dbu));
    }
  }
  for (const auto& [within, spacing] : cut.orthogonal_spacing) {
    bound = std::max(bound, exact_units(spacing, dbu));
  }
  return bound;
}
int64_t signal_cut_spacing(const Cut_layer& cut, int64_t dbu) {
  const auto supported = [](const std::string& property) {
    return property == "LEF58_CUTCLASS" || property == "LEF58_SPACINGTABLE" || property == "LEF58_ENCLOSURE"
           || property == "LEF58_EOLENCLOSURE";
  };
  for (const auto& feature : cut.unsupported) {
    if (!feature.starts_with("PROPERTY ") || !supported(feature.substr(9))) {
      throw std::invalid_argument("unsupported signal cut rule");
    }
  }
  for (const auto& [property, values] : cut.properties) {
    if (!supported(property)) {
      throw std::invalid_argument("unsupported signal cut property");
    }
  }
  int64_t spacing = conditional_cut_spacing_bound(cut, dbu);
  for (auto value : cut.spacing) {
    spacing = std::max(spacing, exact_units(value, dbu));
  }
  const auto classes = cut_classes(cut, dbu);
  if (const auto table = cut_table_spacing(cut, dbu, classes)) {
    spacing = std::max(spacing, *table);
  }
  return spacing;
}
}  // namespace livehd::physical
