// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cut_rules.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <numbers>
#include <sstream>
#include <stdexcept>

#include "routing_geometry.hpp"
namespace livehd::physical {
int64_t exact_units(double um, int64_t dbu) {
  const double v = um * dbu;
  const auto rounded = rounded_dbu(v, 1e-7);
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
  std::istringstream input(spaced);
  std::vector<std::string> out;
  for (std::string s; input >> s;) {
    out.push_back(s);
  }
  return out;
}
namespace {
double number(const std::string& s) {
  size_t n = 0;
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
    size_t i = 0;
    const auto take = [&](std::string_view token) {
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
        const auto& layer = words[i++];
        const double w1 = number(words[i++]), w2 = number(words[i++]);
        Width_via_rule rule{
            {w1, w1},
            {w2, w2},
            {},
            false, by_class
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
          rule.below[1] = w2;
          rule.above = {number(words[i]), number(words[i + 1])};
          i += 2;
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
std::optional<bool> mapped_via(const Technology& tech, const std::string& cut, double below, double above, bool power, const std::string& via) {
  const auto rules = tech.width_via_rules.find(cut);
  if (rules == tech.width_via_rules.end()) {
    return {};
  }
  const auto inside = [](double width, const std::array<double, 2>& range) { return width >= range[0] - 1e-12 && width <= range[1] + 1e-12; };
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
int64_t min_length_with_cut(const Metal_rules& rules, int64_t dbu, bool upper_landing, std::string_view cut_class, std::optional<double> width) {
  double length = 0;
  for (const auto& rule : rules.min_length_with_cut) {
    // Without a class assignment or a width we cannot prove an exemption.
    const bool sized = !rule.width || !width || (*width >= rule_dbu((*rule.width)[0], dbu) - 1e-6 && *width <= rule_dbu((*rule.width)[1], dbu) + 1e-6);
    if (sized && rule.upper_landing == upper_landing && (cut_class.empty() || rule.classes.empty() || std::ranges::contains(rule.classes, cut_class))) {
      length = std::max(length, rule.length);
    }
  }
  if (!length) {
    return 0;
  }
  const auto required = rounded_dbu(rule_dbu(length, dbu), 0);
  if (!required) {
    throw std::invalid_argument("MINLENGTHWITHCUT distance out of range");
  }
  return *required;
}

bool meets_cut_length(const Rect& cut, std::span<const Rect> metal, int64_t length) {
  if (!length) {
    return true;
  }
  // Slice across the cut at each metal edge. Intersect the continuous runs
  // containing the cut in every slice, allowing unequal extension at the ends.
  for (bool vertical : {false, true}) {
    const auto orient = [vertical](const Rect& r) { return vertical ? Rect{r.yl, r.xl, r.yh, r.xh} : r; };
    const auto c = orient(cut);
    std::vector<double> edges{c.yl, c.yh};
    for (const auto& shape : metal) {
      const auto r = orient(shape);
      if (r.contains(c) && r.xh - r.xl >= length) {
        return true;
      }
      for (double y : {r.yl, r.yh}) {
        if (c.yl < y && y < c.yh) {
          edges.push_back(y);
        }
      }
    }
    std::ranges::sort(edges);
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    double left = -std::numeric_limits<double>::infinity(), right = -left;
    for (size_t i = 1; i < edges.size(); ++i) {
      std::vector<std::pair<double, double>> spans;
      for (const auto& shape : metal) {
        const auto r = orient(shape);
        if (r.yl <= edges[i - 1] && r.yh >= edges[i]) {
          spans.emplace_back(r.xl, r.xh);
        }
      }
      const auto runs = merge_intervals(std::move(spans));
      const auto run = std::ranges::find_if(runs, [&](const auto& span) { return span.first <= c.xl && span.second >= c.xh; });
      if (run == runs.end()) {
        return false;
      }
      left = std::max(left, run->first);
      right = std::min(right, run->second);
      if (right - left < length) {
        break;
      }
    }
    if (right - left >= length) {
      return true;
    }
  }
  return false;
}

double pin_width_through(std::span<const Rect> pin, bool horizontal, double x, double y) {
  const double pos = horizontal ? x : y, across = horizontal ? y : x;
  double width = 0;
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
namespace {
// The texts of one LEF58 property; null when the layer has none.
const std::vector<std::string>* property_texts(const Cut_layer& cut, const char* name) {
  const auto it = cut.properties.find(name);
  return it == cut.properties.end() ? nullptr : &it->second;
}
// A cursor over the words of one property text.
struct Words {
  std::vector<std::string> w;
  size_t i = 0;
  const char* rule;  // the property, for messages
  size_t begin = 0;  // first word of the statement being read
  bool done() const { return i == w.size(); }
  bool peek(std::string_view word) const { return i < w.size() && w[i] == word; }
  bool take(std::string_view word) {
    if (!peek(word)) {
      return false;
    }
    ++i;
    return true;
  }
  std::string statement() const {
    std::string out;
    for (size_t k = begin; k < w.size(); ++k) {
      if (w[k] == ";") {
        break;
      }
      out += (out.empty() ? "" : " ") + w[k];
    }
    return out;
  }
  [[noreturn]] void fail(const std::string& what) const {
    throw std::invalid_argument(std::string("unsupported ") + rule + " syntax (" + what + (i < w.size() ? " at '" + w[i] + "'" : " at the end")
                                + "): " + statement());
  }
  void expect(std::string_view word) {
    if (!take(word)) {
      fail("expected " + std::string(word));
    }
  }
  const std::string& name() {
    if (done() || w[i] == ";") {
      fail("expected a name");
    }
    return w[i++];
  }
  // A finite number; negative only where the rule allows it.
  double value(bool allow_negative = false) {
    if (done()) {
      fail("expected a number");
    }
    size_t used = 0;
    double v = 0;
    try {
      v = std::stod(w[i], &used);
    } catch (const std::exception&) {
      fail("expected a number");
    }
    if (used != w[i].size() || !std::isfinite(v) || (v < 0 && !allow_negative)) {
      fail("expected a number");
    }
    ++i;
    return v;
  }
  bool number_next() const {
    if (done()) {
      return false;
    }
    char* end = nullptr;
    std::strtod(w[i].c_str(), &end);
    return end != w[i].c_str() && *end == '\0';
  }
  int count() {
    const double v = value();
    if (v != std::floor(v) || v > std::numeric_limits<int>::max()) {
      --i;
      fail("expected a whole number");
    }
    return int(v);
  }
};
void compile_classes(Cut_rule_set& set, const Cut_layer& cut, int64_t dbu) {
  const auto* texts = property_texts(cut, "LEF58_CUTCLASS");
  if (!texts) {
    return;
  }
  for (const auto& text : *texts) {
    Words in{lef58_tokens(text), 0, "LEF58_CUTCLASS"};
    while (!in.done()) {
      in.begin = in.i;
      in.expect("CUTCLASS");
      Cut_class cls;
      cls.name = in.name();
      in.expect("WIDTH");
      cls.width = cls.length = exact_units(in.value(), dbu);
      if (in.take("LENGTH")) {
        cls.length = exact_units(in.value(), dbu);
      }
      if (in.take("CUTS")) {
        cls.cuts = in.count();
        if (cls.cuts < 1) {
          --in.i;
          in.fail("invalid cut class count");
        }
      }
      if (in.take("ORIENT")) {
        if (in.take("HORIZONTAL")) {
          cls.orient = Cut_orient::horizontal;
        } else if (in.take("VERTICAL")) {
          cls.orient = Cut_orient::vertical;
        } else {
          in.fail("expected HORIZONTAL or VERTICAL");
        }
      }
      in.expect(";");
      if (cls.width > cls.length) {
        std::swap(cls.width, cls.length);  // the reference requires LENGTH > WIDTH; read a swapped pair as meant
      }
      if (cls.width == 0 || std::ranges::any_of(set.classes, [&](const auto& other) { return other.name == cls.name; })) {
        --in.i;
        in.fail("empty or duplicate cut class");
      }
      set.classes.push_back(std::move(cls));
    }
  }
}
void compile_max_spacing(Cut_rule_set& set, const Cut_layer& cut, int64_t dbu) {
  const auto* texts = property_texts(cut, "LEF58_MAXSPACING");
  if (!texts) {
    return;
  }
  for (const auto& text : *texts) {
    Words in{lef58_tokens(text), 0, "LEF58_MAXSPACING"};
    while (!in.done()) {
      in.begin = in.i;
      in.expect("MAXSPACING");
      Cut_rule_set::Max_spacing rule;
      rule.spacing = exact_units(in.value(), dbu);
      if (in.take("CUTCLASS")) {
        const auto& name = in.name();
        const auto cls = std::ranges::find_if(set.classes, [&](const auto& c) { return c.name == name; });
        if (cls == set.classes.end()) {
          --in.i;
          in.fail("unknown cut class");
        }
        rule.cut_class = int(cls - set.classes.begin());
      }
      in.expect(";");
      set.max_spacing.push_back(rule);
    }
  }
}
void compile_enclosures(Cut_rule_set& set, const Cut_layer& cut, int64_t dbu) {
  using Rule = Cut_enclosure_rule;
  const auto* texts = property_texts(cut, "LEF58_ENCLOSURE");
  if (!texts) {
    return;
  }
  for (const auto& text : *texts) {
    Words in{lef58_tokens(text), 0, "LEF58_ENCLOSURE"};
    const auto orient = [&] {
      if (in.take("HORIZONTAL")) {
        return Cut_orient::horizontal;
      }
      if (!in.take("VERTICAL")) {
        in.fail("expected HORIZONTAL or VERTICAL");
      }
      return Cut_orient::vertical;
    };
    const auto length = [&](bool negative = false) { return in.value(negative) * double(dbu); };
    const auto overhang = [&] { return exact_units(in.value(), dbu); };
    while (!in.done()) {
      in.begin = in.i;
      in.expect("ENCLOSURE");
      Rule r;
      if (in.take("CUTCLASS")) {
        const auto& name = in.name();
        const auto cls = std::ranges::find_if(set.classes, [&](const auto& c) { return c.name == name; });
        if (cls == set.classes.end()) {
          throw std::invalid_argument("unknown enclosure cut class " + name);
        }
        r.cut_class = int(cls - set.classes.begin());
      }
      if (in.take("ABOVE")) {
        r.below = false;
      } else if (in.take("BELOW")) {
        r.above = false;
      }
      r.min_corner = in.take("MINCORNER");
      if (in.take("EOL")) {
        r.form = Rule::Form::eol;
        r.eol_width = length();
        if (in.peek("HORIZONTAL") || in.peek("VERTICAL")) {
          r.eol_edge = orient();
        }
        if (in.take("MINLENGTH")) {
          r.eol_min_length = length();
        }
        r.eol_only = in.take("EOLONLY");
        r.short_edge_on_eol = in.take("SHORTEDGEONEOL");
        r.first = overhang();
        r.second = overhang();
        if (in.take("SIDESPACING")) {
          r.side_spacing = true;
          r.eol_spacing = length();
          in.expect("EXTENSION");
          r.eol_extension = {length(), length()};
        } else if (in.take("ENDSPACING")) {
          r.end_spacing = true;
          r.eol_spacing = length();
          in.expect("EXTENSION");
          r.eol_extension[0] = length();
        }
      } else {
        r.off_center_line = in.take("OFFCENTERLINE");
        if (in.take("END")) {
          r.form = Rule::Form::end_side;
          r.first = overhang();
          in.expect("SIDE");
          r.second = overhang();
        } else if (r.off_center_line) {
          in.fail("expected END");
        } else if (in.take("HORIZONTAL")) {
          r.form = Rule::Form::horizontal_vertical;
          r.first = overhang();
          in.expect("VERTICAL");
          r.second = overhang();
        } else {
          r.first = overhang();
          r.second = overhang();
        }
        if (in.take("JOGLENGTHONLY")) {
          r.jog_length = length();
          r.include_l_shape = in.take("INCLUDELSHAPE");
        }
        if (in.take("HOLLOW")) {
          r.hollow = orient();
          r.hollow_length = length();
        }
        if (in.take("WIDTH")) {
          r.tail = Rule::Tail::width;
          r.min_width = length();
          r.include_abutted = in.take("INCLUDEABUTTED");
          if (in.take("EXCEPTEXTRACUT")) {
            r.cut_within = length();
            r.except_extra_cut = Rule::Extra_cut::within;
            if (in.take("PRL")) {
              r.except_extra_cut = Rule::Extra_cut::prl;
            } else if (in.take("NOSHAREDEDGE")) {
              r.except_extra_cut = Rule::Extra_cut::no_shared_edge;
            } else if (in.take("EXACTPRL")) {
              r.except_extra_cut = Rule::Extra_cut::exact_prl;
              r.prl = length();
            }
          }
        } else if (in.take("LENGTH")) {
          r.tail = Rule::Tail::length;
          r.min_length = length();
        } else if (in.take("EXTRACUT")) {
          r.tail = Rule::Tail::extra_cut;
          if (in.take("EXTRAONLY")) {
            r.extra_only = true;
            if (in.take("PRL")) {
              r.extra_prl = length();
            }
          }
        } else if (in.take("REDUNDANTCUT")) {
          r.tail = Rule::Tail::redundant_cut;
          r.cut_within = length();
        } else if (in.take("PARALLEL")) {
          r.tail = Rule::Tail::parallel;
          r.par_length = length(true);
          if (in.number_next()) {
            r.par_length2 = length(true);
          }
          in.expect("WITHIN");
          r.par_within = length();
          if (in.number_next()) {
            r.par_within2 = length();
          }
          if (r.par_length2.has_value() != r.par_within2.has_value()) {
            in.fail("PARALLEL needs both second values or neither");
          }
          if (in.take("BELOWENCLOSURE")) {
            r.below_enclosure = length();
            if (in.take("ALLSIDES")) {
              r.all_sides = {length(), length()};
            }
            if (r.below) {
              in.fail("BELOWENCLOSURE needs ABOVE");
            }
          } else if (in.take("ABOVEENCLOSURE")) {
            r.above_enclosure = length();
            if (r.above) {
              in.fail("ABOVEENCLOSURE needs BELOW");
            }
          }
        } else if (in.take("CONCAVECORNERS")) {
          r.tail = Rule::Tail::concave_corners;
          r.concave_corners = in.count();
        } else if (in.take("OTHERWITHINWIDTH")) {
          r.tail = Rule::Tail::other_within_width;
          r.other_width = length();
          in.expect("WITHIN");
          r.other_within = length();
          if (in.take("OTHERSIDE")) {
            r.other_side = length();
          }
        }
      }
      in.expect(";");
      r.text = in.statement();
      set.enclosures.push_back(std::move(r));
    }
  }
}
// LEF58_EOLENCLOSURE: a cut on a wire narrower than eolWidth keeps the overhang toward the ends of the wire,
// whichever alternative of LEF58_ENCLOSURE supplies the rest.
void compile_eol_enclosures(Cut_rule_set& set, const Cut_layer& cut, int64_t dbu) {
  using Rule = Cut_rule_set::Eol_enclosure;
  const auto* texts = property_texts(cut, "LEF58_EOLENCLOSURE");
  if (!texts) {
    return;
  }
  for (const auto& text : *texts) {
    Words in{lef58_tokens(text), 0, "LEF58_EOLENCLOSURE"};
    while (!in.done()) {
      in.begin = in.i;
      in.expect("EOLENCLOSURE");
      Rule rule;
      // The threshold need not lie on the manufacturing grid; rounding it would change the strict boundary test.
      rule.eol_width = in.value() * double(dbu);
      if (in.take("MINEOLWIDTH")) {
        rule.min_eol_width = in.value() * double(dbu);
      }
      if (in.take("HORIZONTAL")) {
        rule.edge = Cut_orient::horizontal;
      } else if (in.take("VERTICAL")) {
        rule.edge = Cut_orient::vertical;
      }
      in.take("EQUALRECTWIDTH");
      if (in.take("CUTCLASS")) {
        const auto& name = in.name();
        const auto cls = std::ranges::find_if(set.classes, [&](const auto& c) { return c.name == name; });
        if (cls == set.classes.end()) {
          throw std::invalid_argument("unknown EOL enclosure cut class " + name);
        }
        rule.cut_class = int(cls - set.classes.begin());
      }
      if (in.take("ABOVE")) {
        rule.side = 1;
      } else if (in.take("BELOW")) {
        rule.side = 0;
      }
      if (in.take("LONGEDGEONLY")) {
        rule.facing = Rule::Cut_edge::long_edge;
      } else if (in.take("SHORTEDGEONLY")) {
        rule.facing = Rule::Cut_edge::short_edge;
      }
      rule.overhang = exact_units(in.value(), dbu);
      if (in.number_next()) {
        in.value();
      } else if (rule.facing == Rule::Cut_edge::any && in.take("ALLSIDES")) {
        rule.all_sides = true;
      } else {
        if (in.take("PARALLELEDGE")) {
          in.value();
          in.expect("EXTENSION");
          in.value();
          in.value();
        }
        if (in.take("MINLENGTH")) {
          in.value();
        }
      }
      in.expect(";");
      set.eol_enclosures.push_back(rule);
    }
  }
}
// Reads the statements of one property one by one. Text that is not understood does not refuse the layer:
// unchecked_cut_rules() lists it.
template <typename Read>
void each_statement(Cut_rule_set& set, const Cut_layer& cut, const char* property, Read&& read) {
  const auto* texts = property_texts(cut, property);
  if (!texts) {
    return;
  }
  for (const auto& text : *texts) {
    Words in{lef58_tokens(text), 0, property};
    while (!in.done()) {
      in.begin = in.i;
      try {
        read(in);
        in.expect(";");
      } catch (const std::invalid_argument& e) {
        set.unchecked.insert(e.what());
        while (!in.done() && !in.take(";")) {
          ++in.i;
        }
      }
    }
  }
}
int class_index(const Cut_rule_set& set, Words& in) {
  const auto& name = in.name();
  const auto found = std::ranges::find(set.classes, name, &Cut_class::name);
  if (found == set.classes.end()) {
    --in.i;
    in.fail("unknown cut class");
  }
  return int(found - set.classes.begin());
}
// A distance to keep, rounded up to the grid.
int64_t units_up(double um, int64_t dbu) {
  const double units = std::ceil(um * double(dbu) - 1e-7);
  if (!(units >= 0 && units <= std::numeric_limits<int32_t>::max())) {
    throw std::invalid_argument("LEF58 cut distance out of range");
  }
  return int64_t(units);
}
// LEF58_SPACING of a cut layer (LEF/DEF 5.8 reference, September 2022): SPACING s [conditions] ;
// Between cuts of this layer the conditions (net, metal, via, mask, adjacent cuts, parallel edges, area, enclosure) only
// narrow the pairs that keep s, so s around every cut of the class it names meets the statement. A class binds cuts of
// that class to each other, and to every cut with TO ALL, SAMEMETALSHAREDEDGE or the ENCLOSURE of PARALLELWITHIN. Two forms
// ask for more than s: MAXXY measures along x or along y, and EACHCUTS counts the cuts within a distance of its own.
// With LAYER it is the spacing to a lower cut layer. When a cut class or ORTHOGONALSPACING follows, that layer is a metal,
// and no check compares cuts with metal beyond the enclosure of the cut and the spacing of the metal.
void compile_spacing(Cut_rule_set& set, const Cut_layer& cut, int64_t dbu) {
  static const std::set<std::string_view> conditions{"SAMEMASK",
                                                     "ADJACENTCUTS",
                                                     "EXACTALIGNED",
                                                     "TWOCUTS",
                                                     "TWOCUTSSPACING",
                                                     "SAMECUT",
                                                     "EACHCUTS",
                                                     "EXCEPTEVENNUMCUT",
                                                     "EXCEPTSAMEPGNET",
                                                     "EXCEPTALLWITHIN",
                                                     "ENCLOSURE",
                                                     "ABOVE",
                                                     "BELOW",
                                                     "METALMASK",
                                                     "METALWIDTH",
                                                     "EXCEPTLINEENDGAP",
                                                     "TO",
                                                     "ALL",
                                                     "NOPRL",
                                                     "HORIZONTAL",
                                                     "VERTICAL",
                                                     "SIDEPARALLELOVERLAP",
                                                     "PARALLELOVERLAP",
                                                     "EXCEPTSAMENET",
                                                     "EXCEPTSAMEMETAL",
                                                     "EXCEPTSAMEMETALOVERLAP",
                                                     "EXCEPTSAMEVIA",
                                                     "PARALLELWITHIN",
                                                     "LONGEDGEONLY",
                                                     "PARALLEL",
                                                     "WITHIN",
                                                     "SAMEMETALSHAREDEDGE",
                                                     "EXCEPTTWOEDGES",
                                                     "AREA"};
  each_statement(set, cut, "LEF58_SPACING", [&](Words& in) {
    in.expect("SPACING");
    double distance = in.value(), within = 0;
    bool centres = false, one_net = false;
    std::set<std::string_view> seen;
    Cut_rule_set::Keepout rule;
    while (!in.done() && !in.peek(";")) {
      if (in.take("CENTERTOCENTER")) {
        centres = true;  // cuts whose edges are that far apart have centres farther apart
      } else if (in.take("SAMENET") || in.take("SAMEMETAL") || in.take("SAMEVIA")) {
        one_net = true;
      } else if (in.take("MAXXY")) {
        distance *= std::numbers::sqrt2;
      } else if (in.take("CUTCLASS")) {
        rule.first = rule.second = class_index(set, in);
      } else if (in.take("LAYER")) {
        Cut_spacing other;
        other.other_layer = in.name();
        if (in.peek("CUTCLASS") || in.peek("ORTHOGONALSPACING")) {
          set.unchecked.insert("LEF58_SPACING from cut to metal");
          while (!in.done() && !in.peek(";")) {
            ++in.i;
          }
          return;
        }
        other.stack = in.take("STACK");
        other.center_to_center = centres;
        other.same_net = one_net;
        other.distance = double(units_up(distance, dbu)) / double(dbu);
        set.interlayer_spacing.push_back(std::move(other));
        return;
      } else {
        const auto condition = conditions.find(in.w[in.i]);
        if (condition == conditions.end()) {
          in.fail("unknown condition");
        }
        seen.insert(*condition);
        ++in.i;
        while (in.number_next()) {
          const double v = in.value(true);
          within = *condition == "WITHIN" ? std::max(within, v) : within;
        }
      }
    }
    if (seen.contains("TO") || seen.contains("SAMEMETALSHAREDEDGE") || (seen.contains("PARALLELWITHIN") && seen.contains("ENCLOSURE"))) {
      rule.second = -1;
    }
    rule.distance = units_up(seen.contains("EACHCUTS") ? std::max(distance, within) : distance, dbu);
    set.keepouts.push_back(rule);
  });
}
// LEF58_KEEPOUTZONE (LEF/DEF 5.8 reference, September 2022), which can stand in for the spacing table of a cut class:
//   KEEPOUTZONE CUTCLASS c1 [TO c2] [SAMEMASK] [SAMEMETAL | DIFFMETAL] [EXCEPTEXACTALIGNED [SIDE | END] s]
//     { EXTENSION side forward | ENDEXTENSION side forward SIDEEXTENSION side forward
//     | HORIZONTALEXTENSION side forward VERTICALEXTENSION side forward } SPIRALEXTENSION e [CORNERONLY] ;
// Each edge of a c1 cut moved forward and stretched to its sides makes a box that no c2 cut may reach into, and none may
// come nearer than e. A cut farther away than the diagonal of the largest box is outside all of them.
void compile_keepout_zones(Cut_rule_set& set, const Cut_layer& cut, int64_t dbu) {
  each_statement(set, cut, "LEF58_KEEPOUTZONE", [&](Words& in) {
    in.expect("KEEPOUTZONE");
    in.expect("CUTCLASS");
    Cut_rule_set::Keepout rule;
    rule.first = class_index(set, in);
    if (in.take("TO")) {
      rule.second = class_index(set, in);
    }
    double reach = 0;
    bool zone = false;
    while (!in.done() && !in.peek(";")) {
      if (in.take("EXCEPTEXACTALIGNED")) {
        if (!in.take("SIDE")) {
          in.take("END");
        }
        reach = std::max(reach, in.value());
      } else if (in.take("SPIRALEXTENSION")) {
        reach = std::max(reach, in.value(true));
        zone = true;
      } else if (in.take("EXTENSION") || in.take("ENDEXTENSION") || in.take("SIDEEXTENSION") || in.take("HORIZONTALEXTENSION")
                 || in.take("VERTICALEXTENSION")) {
        const double side = in.value(true), forward = in.value(true);
        reach = std::max(reach, std::hypot(std::max(0., side), std::max(0., forward)));
        zone = true;
      } else if (!in.take("SAMEMASK") && !in.take("SAMEMETAL") && !in.take("DIFFMETAL") && !in.take("CORNERONLY")) {
        in.fail("unknown condition");
      }
    }
    if (!zone) {
      in.fail("expected an extension");
    }
    rule.distance = units_up(reach, dbu);
    set.keepouts.push_back(rule);
  });
}
// LEF58_ARRAYSPACING (LEF/DEF 5.8 reference, September 2022):
//   ARRAYSPACING [CUTCLASS c] [PARALLELOVERLAP] [LONGARRAY] [WIDTH w] [WITHIN d ARRAYWIDTH w] CUTSPACING s
//     {ARRAYCUTS n SPACING a}... ;
// A via with n by n cuts or more is split into arrays a apart, with s between the cuts of an array. The largest distance
// between all cuts of the via meets the statement without the split, whatever the width of its metal is.
void compile_arrays(Cut_rule_set& set, const Cut_layer& cut, int64_t dbu) {
  each_statement(set, cut, "LEF58_ARRAYSPACING", [&](Words& in) {
    in.expect("ARRAYSPACING");
    Cut_rule_set::Array_rule rule;
    while (!in.done() && !in.peek("CUTSPACING")) {
      if (in.take("CUTCLASS")) {
        rule.cut_class = class_index(set, in);
      } else if (in.take("WIDTH") || in.take("WITHIN") || in.take("ARRAYWIDTH")) {
        in.value();
      } else if (!in.take("PARALLELOVERLAP") && !in.take("LONGARRAY")) {
        in.fail("expected CUTSPACING");
      }
    }
    in.expect("CUTSPACING");
    double distance = in.value();
    rule.cuts = std::numeric_limits<int>::max();
    do {
      in.expect("ARRAYCUTS");
      rule.cuts = std::min(rule.cuts, in.count());
      in.expect("SPACING");
      distance = std::max(distance, in.value());
    } while (in.peek("ARRAYCUTS"));
    rule.distance = units_up(distance, dbu);
    set.arrays.push_back(rule);
  });
}
// LEF58_ENCLOSURETABLE (LEF/DEF 5.8 reference, September 2022), four overhangs per choice: two past the short edges of the
// cut and two past the long ones.
//   ENCLOSURETABLE [CUTCLASS c] [MASK n] [OTHERMASK n] [USEMAXWIDTH | USEMINWIDTH | WITHINFIRSTWIDTH]
//     [DEFAULT {[ABOVE | BELOW] o1 o2 o3 o4}...]
//     { WIDTH w {[ABOVE | BELOW] o1 o2 o3 o4 [MINSUM] [MUSTUSE] [MAXLENGTH l | LENGTH l]
//         [ LAYER trim [OVERLAP n [TRIMLENGTHOUTERMETAL l]] | OTHERWITHINWIDTH w [LAYER m] WITHIN d [OTHERSIDE e]
//         | LINEENDGAPONLY | ROWBOUNDARY d OTHERSIDE e ] [EXACTZERO] [INCLUDEABUTTED]}...
//     | OTHERWIDTH w [PARALLEL l WITHIN d] {{ABOVE | BELOW} o1 o2 o3 o4 [MINSUM]}... }... ;
// A landing meets the table with one choice of its row or of DEFAULT. Unequal overhangs on two opposite sides are met by the
// larger one on both, which is also the safe reading of MINSUM. The mask of a wire is not known here, so the tables of
// all masks hold together. Choices for the width of the metal on the other side of the cut and for a wide wire that only
// touches the landing are listed, not checked.
void compile_enclosure_tables(Cut_rule_set& set, const Cut_layer& cut, int64_t dbu) {
  each_statement(set, cut, "LEF58_ENCLOSURETABLE", [&](Words& in) {
    in.expect("ENCLOSURETABLE");
    Cut_rule_set::Enclosure_table table;
    std::set<std::string> unchecked;
    for (;;) {
      if (in.take("CUTCLASS")) {
        table.cut_class = class_index(set, in);
      } else if (in.take("MASK") || in.take("OTHERMASK")) {
        in.count();
      } else if (!in.take("USEMAXWIDTH") && !in.take("USEMINWIDTH") && !in.take("WITHINFIRSTWIDTH")) {
        break;
      }
    }
    const auto choices = [&](std::optional<double> width, bool other_width) {
      do {
        Cut_rule_set::Enclosure_table::Entry e;
        e.width = width;
        e.side = in.take("ABOVE") ? 1 : in.take("BELOW") ? 0 : -1;
        for (auto& overhang : e.overhang) {
          const double one = in.value(), opposite = in.value();
          overhang = units_up(std::max(one, opposite), dbu);
        }
        for (;;) {
          if (in.take("MINSUM")) {
          } else if (in.take("MUSTUSE")) {
            e.must_use = true;
          } else if (in.take("LENGTH")) {
            e.min_length = in.value() * double(dbu);
          } else if (in.take("MAXLENGTH")) {
            in.value();
            e.unproven = true;
          } else if (in.take("LAYER")) {
            in.name();
            if (in.take("OVERLAP")) {
              in.count();
            }
            if (in.take("TRIMLENGTHOUTERMETAL")) {
              in.value();
            }
            e.unproven = true;
          } else if (in.take("OTHERWITHINWIDTH")) {
            in.value();
            if (in.take("LAYER")) {
              in.name();
            }
            in.expect("WITHIN");
            in.value();
            if (in.take("OTHERSIDE")) {
              in.value();
            }
            e.unproven = true;
          } else if (in.take("LINEENDGAPONLY")) {
            e.unproven = true;
          } else if (in.take("ROWBOUNDARY")) {
            in.value();
            in.expect("OTHERSIDE");
            in.value();
            e.unproven = true;
          } else if (in.take("EXACTZERO")) {
            e.exact_zero = true;
          } else if (in.take("INCLUDEABUTTED")) {
            unchecked.insert("LEF58_ENCLOSURETABLE INCLUDEABUTTED");
          } else {
            break;
          }
        }
        if (!other_width) {
          table.entries.push_back(e);
        }
      } while (in.peek("ABOVE") || in.peek("BELOW") || in.number_next());
    };
    while (!in.done() && !in.peek(";")) {
      if (in.take("DEFAULT")) {
        choices({}, false);
      } else if (in.take("WIDTH")) {
        choices(in.value() * double(dbu), false);
      } else if (in.take("OTHERWIDTH")) {
        const double width = in.value();
        if (in.take("PARALLEL")) {
          in.value(true);
          in.expect("WITHIN");
          in.value();
        }
        choices(width, true);
        unchecked.insert("LEF58_ENCLOSURETABLE OTHERWIDTH");
      } else {
        in.fail("expected WIDTH");
      }
    }
    set.enclosure_tables.push_back(std::move(table));
    set.unchecked.merge(unchecked);
  });
}
// LEF58_NOCUTCLASS: NOCUTCLASS c [EXCEPTMULTICUTS] ;
void compile_banned_classes(Cut_rule_set& set, const Cut_layer& cut) {
  each_statement(set, cut, "LEF58_NOCUTCLASS", [&](Words& in) {
    in.expect("NOCUTCLASS");
    auto& cls = set.classes[size_t(class_index(set, in))];
    (in.take("EXCEPTMULTICUTS") ? cls.banned_alone : cls.banned) = true;
  });
}
}  // namespace
std::shared_ptr<const std::vector<Enclosure_with_eol>> compiled_enclosure_with_eol(const Metal_rules& metal, int64_t dbu) {
  const auto it = metal.properties.find("LEF58_ENCLOSUREWITHEOL");
  if (it == metal.properties.end()) {
    return {};
  }
  using Rules = std::vector<Enclosure_with_eol>;
  struct Entry {
    int64_t dbu;
    std::vector<std::string> texts;
    std::shared_ptr<const Rules> rules;
  };
  // As with compiled_cut_rules, via selection repeatedly visits the same layers.
  thread_local std::vector<Entry> cache;
  for (const auto& entry : cache) {
    if (entry.dbu == dbu && entry.texts == it->second) {
      return entry.rules;
    }
  }
  auto rules = std::make_shared<Rules>();
  for (const auto& text : it->second) {
    Words in{lef58_tokens(text), 0, "LEF58_ENCLOSUREWITHEOL"};
    const auto distance = [&] {
      const auto v = in.value() * dbu;
      if (v > INT32_MAX) {
        in.fail("distance out of range");
      }
      return v;
    };
    do {
      in.begin = in.i;
      in.expect("ENCLOSUREWITHEOL");
      Enclosure_with_eol r;
      r.width = int64_t(std::ceil(distance() - 1e-9));
      if (in.take("CUTCLASS")) {
        r.cut_class = in.name();
      }
      if (in.take("FROMABOVE")) {
        r.upper_landing = false;
      } else if (in.take("FROMBELOW")) {
        r.upper_landing = true;
      }
      if (in.take("ENCLOSURE")) {
        r.enclosure = int64_t(std::ceil(distance() - 1e-9));
        in.expect("EXCEPTLINEENDSPACING");
        r.spacing = distance();
        r.except_equal = true;
        rules->push_back(r);
      } else {
        do {
          in.expect("ENCLOSURESPACING");
          r.spacing = distance();
          r.enclosure = int64_t(std::ceil(distance() - 1e-9));
          rules->push_back(r);
        } while (in.peek("ENCLOSURESPACING"));
      }
      in.expect(";");
    } while (!in.done());
  }
  if (rules->empty()) {
    throw std::invalid_argument("empty LEF58_ENCLOSUREWITHEOL");
  }
  if (cache.size() >= 64) {
    cache.erase(cache.begin());
  }
  cache.push_back({dbu, it->second, rules});
  return rules;
}
int Cut_rule_set::class_of(const std::array<int64_t, 2>& size) const {
  const int64_t width = std::min(size[0], size[1]), length = std::max(size[0], size[1]);
  int found = no_class;
  for (size_t i = 0; i < classes.size(); ++i) {
    const auto& c = classes[i];
    if (c.width != width || c.length != length) {
      continue;
    }
    if (c.orient == Cut_orient::any || width == length || (c.orient == Cut_orient::horizontal) == (size[0] > size[1])) {
      return int(i);
    }
    found = illegal_orientation;
  }
  return found;
}
int64_t Cut_rule_set::keepout(int a, int b) const {
  const auto either = [](int named, int cls) { return named < 0 || cls < 0 || named == cls; };
  int64_t distance = 0;
  for (const auto& rule : keepouts) {
    if ((either(rule.first, a) && either(rule.second, b)) || (either(rule.first, b) && either(rule.second, a))) {
      distance = std::max(distance, rule.distance);
    }
  }
  return distance;
}
std::optional<int64_t> Cut_rule_set::lonely_distance(int cut_class) const {
  std::optional<int64_t> distance;
  for (const auto& rule : max_spacing) {
    if (rule.cut_class < 0 || rule.cut_class == cut_class) {
      distance = distance ? std::min(*distance, rule.spacing) : rule.spacing;
    }
  }
  return distance;
}
// LEF58_SPACINGTABLE of a cut layer (LEF/DEF 5.8 reference, September 2022) as one edge-to-edge keepout that holds
// for every class pair and every condition of the table:
//   SPACINGTABLE ORTHOGONAL {WITHIN w SPACING s}... ;
//   SPACINGTABLE [DEFAULT d] [SAMEMASK] [SAMENET|SAMEMETAL|SAMEVIA]
//     [CENTERTOCENTER {c1 TO c2}...] [CENTERANDEDGE [NOPRL] {c1 TO c2}...] [PRLSPACING s PRL prl]
//     [PRL {prl|USEDEFAULT} [HORIZONTAL|VERTICAL] [MAXXY] [{c1 TO c2 ccPrl [HORIZONTAL|VERTICAL]}...]]
//     [PRLTWOSIDES {prl1 prl2 prl3 prl4 [WITHIN w] c1 TO c2 s}...]
//     [ENDEXTENSION e [{TO c e}...] [SIDEEXTENSION {TO c e}...]] [EXACTALIGNEDSPACING [HORIZONTAL|VERTICAL] {c s}...]
//     [NONOPPOSITEENCLOSURESPACING {c s}...] [OPPOSITEENCLOSURERESIZESPACING {c r1 r2 s}... [EDGEALIGNED [dir]]]
//     CUTCLASS {c [SIDE|END]}... {c [SIDE|END] {-|s1} {-|s2}...}... ;
// A pair has a spacing without (s1) and with (s2) a parallel run longer than PRL; the callers keep one distance
// per cut layer, so the larger one stands for both and the PRL threshold and its direction decide nothing. The
// qualifiers that only narrow where a distance applies (same mask, net, metal or via, centre measures, aligned or
// enclosure conditions) are met by keeping that distance edge to edge for every cut. Two measures need more than
// the largest entry: MAXXY with a negative PRL (see below) and the edge extensions.
// A table against the cut layer below is kept apart (Cut_rule_set::cross_tables), with its two spacings per pair:
//   SPACINGTABLE [DEFAULT d] [SAMEMASK] [SAMENET|SAMEMETAL|SAMEVIA]
//     LAYER below [NOSTACK] [NONZEROENCLOSURE | PRLFORALIGNEDCUT {c1 TO c2}... | EXCEPTENCLOSURE e] <the header above>
//     CUTCLASS {c [SIDE|END]}... {c2 [SIDE|END] {-|s1} {-|s2}...}... ;
//   SPACINGTABLE CENTERSPACING LAYER below [OVERLAPMETALSPACING metal WIDTH w {c1 TO c2 s}...]
//     CUTCLASS {c}... {c2 {s}...}... ;
// Its columns are classes of this layer and its rows classes of the other one.
void compile_spacing_tables(Cut_rule_set& set, const Cut_layer& cut, int64_t dbu) {
  const auto* texts = property_texts(cut, "LEF58_SPACINGTABLE");
  if (!texts) {
    return;
  }
  int64_t keepout = 0;
  bool own_layer = false;  // a statement between cuts of this layer
  for (const auto& text : *texts) {
    Words in{lef58_tokens(text), 0, "LEF58_SPACINGTABLE"};
    do {
      in.begin = in.i;
      in.expect("SPACINGTABLE");
      int64_t largest = 0;  // of this statement
      const auto spacing = [&] {
        const auto v = exact_units(in.value(), dbu);
        largest = std::max(largest, v);
        return v;
      };
      if (in.take("ORTHOGONAL")) {
        do {
          in.expect("WITHIN");
          in.value();
          in.expect("SPACING");
          spacing();
        } while (in.peek("WITHIN"));
        in.expect(";");
        keepout = std::max(keepout, largest);
        own_layer = true;
        set.exact_local = false;
        continue;
      }
      // Set once the statement names the other layer: from then on a pair is a class of this layer TO one of that.
      std::optional<Cut_rule_set::Cross_table> cross;
      if (in.take("CENTERSPACING")) {
        cross.emplace();
        cross->centres = true;
        in.expect("LAYER");
        cross->layer = in.name();
      }
      const auto known = [&](const std::string& name) {
        // ALL stands for the cuts of a layer without classes.
        return name == "ALL" || std::ranges::any_of(set.classes, [&](const auto& c) { return c.name == name; });
      };
      const auto klass = [&]() -> const std::string& {
        const auto& name = in.name();
        if (!known(name)) {
          --in.i;
          in.fail("unknown cut class");
        }
        return name;
      };
      const auto class_next = [&] { return !in.done() && known(in.w[in.i]); };
      const auto pair_next = [&] { return in.i + 1 < in.w.size() && in.w[in.i + 1] == "TO"; };
      const auto pair = [&] {
        klass();
        in.expect("TO");
        if (cross) {
          in.name();
        } else {
          klass();
        }
      };
      const auto pairs = [&] {
        do {
          pair();
        } while (pair_next());
      };
      const auto direction = [&] { return in.take("HORIZONTAL") || in.take("VERTICAL"); };
      bool has_default = false, maxxy = false, one_net = false, per_pair = false;
      int prl_axis = -1;
      bool simple = true;
      int64_t fallback = 0;
      double lowest_prl = 0;  // microns; negative when a rule also binds cuts that only pass near each other
      double table_prl = 0;   // microns; the PRL of the table itself, for every class pair
      double extension = 0;   // microns
      const auto extend = [&] { extension = std::max(extension, in.value(true)); };
      for (bool header = !cross || !cross->centres; header;) {
        if (!in.peek("DEFAULT") && !in.peek("PRL") && !in.peek("SAMENET") && !in.peek("CUTCLASS")) {
          simple = false;
        }
        if (in.take("DEFAULT")) {
          fallback = exact_units(in.value(), dbu);
          has_default = true;
        } else if (in.take("SAMEMASK")) {
        } else if (in.take("SAMENET") || in.take("SAMEMETAL") || in.take("SAMEVIA")) {
          one_net = true;
        } else if (in.peek("CENTERSPACING")) {
          in.fail("CENTERSPACING comes first");
        } else if (in.take("LAYER")) {
          if (cross) {
            --in.i;
            in.fail("one LAYER for a table");
          }
          cross.emplace();
          cross->layer = in.name();
          cross->no_stack = in.take("NOSTACK");
          // Each of these only narrows the cuts the second spacing binds.
          if (in.take("NONZEROENCLOSURE")) {
          } else if (in.take("PRLFORALIGNEDCUT")) {
            pairs();
          } else if (in.take("EXCEPTENCLOSURE")) {
            cross->except_enclosure = in.value() * double(dbu);
          }
        } else if (in.take("CENTERTOCENTER")) {
          pairs();
        } else if (in.take("CENTERANDEDGE")) {
          in.take("NOPRL");
          pairs();
        } else if (in.take("PRLSPACING")) {
          spacing();
          in.expect("PRL");
          in.value(true);
        } else if (in.take("PRL")) {
          if (!in.take("USEDEFAULT")) {
            table_prl = in.value(true);
            lowest_prl = std::min(lowest_prl, table_prl);
          }
          prl_axis = in.take("HORIZONTAL") ? 0 : in.take("VERTICAL") ? 1 : -1;
          maxxy = in.take("MAXXY") || maxxy;
          per_pair |= maxxy && prl_axis >= 0;
          while (pair_next()) {
            pair();
            lowest_prl = std::min(lowest_prl, in.value(true));
            direction();
            per_pair = true;
          }
        } else if (in.take("PRLTWOSIDES")) {
          do {
            for (int k = 0; k < 4; ++k) {
              in.value(true);
            }
            if (in.take("WITHIN")) {
              in.value();
            }
            pair();
            spacing();
          } while (in.number_next());
        } else if (in.take("ENDEXTENSION")) {
          extend();
          while (in.take("TO")) {
            klass();
            extend();
          }
        } else if (in.take("SIDEEXTENSION")) {
          do {
            in.expect("TO");
            klass();
            extend();
          } while (in.peek("TO"));
        } else if (in.take("EXACTALIGNEDSPACING")) {
          direction();
          do {
            klass();
            spacing();
          } while (class_next());
        } else if (in.take("NONOPPOSITEENCLOSURESPACING")) {
          do {
            klass();
            spacing();
          } while (class_next());
        } else if (in.take("OPPOSITEENCLOSURERESIZESPACING")) {
          do {
            klass();
            in.value();
            in.value();
            spacing();
          } while (class_next());
          if (in.take("EDGEALIGNED")) {
            direction();
          }
        } else {
          header = false;
        }
      }
      if (cross) {
        if (cross->no_stack && !one_net) {
          in.fail("NOSTACK needs SAMENET or SAMEMETAL");
        }
        if (cross->centres && in.take("OVERLAPMETALSPACING")) {
          // Under a wide wire of that metal a pair keeps this spacing instead: the larger one is kept for every cut.
          in.name();
          in.expect("WIDTH");
          in.value();
          do {
            pair();
            spacing();
          } while (pair_next());
        }
        cross->same_net = one_net;
        cross->maxxy = maxxy;
        cross->has_default = has_default;
        cross->flat = per_pair;
        cross->prl_axis = per_pair ? -1 : prl_axis;
        cross->fallback = fallback;
        cross->floor = largest;
        cross->extension = int64_t(std::ceil(2 * extension * double(dbu) - 1e-7));
        // Directional edge spacing uses just the named axis. Per-pair PRLs and
        // directional MAXXY retain the conservative larger spacing.
        cross->prl = !per_pair ? table_prl * double(dbu) : maxxy ? -std::numeric_limits<double>::infinity() : 0;
        in.expect("CUTCLASS");
        const auto edge = [&] { return in.take("SIDE") || in.take("END"); };
        const auto entry_next = [&] { return in.peek("-") || in.number_next(); };
        for (;;) {  // the columns end at the first name that an entry follows
          if (in.done() || in.peek(";")) {
            break;
          }
          const auto at = in.i;
          in.name();
          edge();
          if (entry_next()) {
            in.i = at;
            break;
          }
          in.i = at;
          cross->columns.push_back(klass());
          edge();
        }
        if (cross->columns.empty()) {
          in.fail("expected the cut classes of the columns");
        }
        const size_t per_column = cross->centres ? 1 : 2;
        while (!in.done() && !in.peek(";")) {
          auto& row = cross->rows.emplace_back();
          row.name = in.name();
          edge();
          for (size_t k = 0; k < per_column * cross->columns.size(); ++k) {
            if (in.peek("-")) {
              if (!has_default) {
                in.fail("an entry '-' needs DEFAULT");
              }
              ++in.i;
              row.spacing.emplace_back();
            } else {
              row.spacing.emplace_back(exact_units(in.value(), dbu));
            }
          }
        }
        if (cross->rows.empty()) {
          in.fail("expected the rows of the table");
        }
        in.expect(";");
        cross->text = in.statement();
        set.cross_tables.push_back(std::move(*cross));
        continue;
      }
      own_layer = true;
      largest = std::max(largest, fallback);
      in.expect("CUTCLASS");
      // A column is a class, or the side (long) or end (short) edges of a rectangular one. The rows repeat the
      // columns in their order; the first label followed by a table entry starts the rows.
      const auto label = [&] {
        const std::string name = klass();
        return std::pair{name, in.take("SIDE") ? 1 : in.take("END") ? 2 : 0};
      };
      std::vector<std::pair<std::string, int>> columns;
      for (;;) {
        const auto at = in.i;
        auto column = label();
        if (in.peek("-") || in.number_next()) {
          in.i = at;
          break;
        }
        columns.push_back(std::move(column));
      }
      if (columns.empty()) {
        in.fail("expected the cut classes of the columns");
      }
      Cut_rule_set::Cross_table local;
      local.same_net = one_net;
      local.fallback = fallback;
      local.has_default = has_default;
      local.prl = table_prl * double(dbu);
      local.prl_axis = prl_axis;
      for (const auto& column : columns) {
        local.columns.push_back(column.first);
        simple &= column.second == 0;
        auto& row = local.rows.emplace_back();
        row.name = column.first;
        const auto at = in.i;
        if (in.done() || in.peek(";") || label() != column) {
          in.i = at;
          in.fail("the rows must repeat the CUTCLASS columns in their order");
        }
        for (size_t k = 0; k < 2 * columns.size(); ++k) {
          if (in.peek("-")) {
            if (!has_default) {
              in.fail("an entry '-' needs DEFAULT");
            }
            ++in.i;
            row.spacing.emplace_back();
          } else {
            row.spacing.emplace_back(spacing());
          }
        }
      }
      set.exact_local &= simple && !per_pair && !maxxy;
      if (set.exact_local) {
        set.local_tables.push_back(std::move(local));
      }
      in.expect(";");
      double bound = double(largest);
      if (maxxy && lowest_prl < 0) {
        // MAXXY asks for the spacing along x or along y, which a corner-to-corner distance of the same length does
        // not give. With a negative PRL the two cuts may be up to |PRL| apart on the other axis and still be bound,
        // so the corner-to-corner distance that guarantees the spacing is the diagonal of the two.
        bound = std::hypot(std::min(-lowest_prl * double(dbu), bound), bound);
      }
      // Each of the two cuts may be measured from an edge moved out by the extension.
      bound += 2 * extension * double(dbu);
      if (bound > std::numeric_limits<int32_t>::max()) {
        in.fail("the spacing is out of range");
      }
      keepout = std::max(keepout, int64_t(std::ceil(bound - 1e-7)));
    } while (!in.done());
  }
  if (own_layer) {
    set.table_spacing = keepout;
  }
}
std::shared_ptr<const Cut_rule_set> compiled_cut_rules(const Cut_layer& cut, int64_t dbu) {
  static constexpr std::array sources{"LEF58_CUTCLASS",     "LEF58_ENCLOSURE", "LEF58_EOLENCLOSURE", "LEF58_MAXSPACING",     "LEF58_SPACINGTABLE",
                                      "LEF58_ARRAYSPACING", "LEF58_SPACING",   "LEF58_KEEPOUTZONE",  "LEF58_ENCLOSURETABLE", "LEF58_NOCUTCLASS"};
  struct Entry {
    int64_t dbu;
    std::array<std::vector<std::string>, sources.size()> text;
    std::shared_ptr<const Cut_rule_set> rules;
    std::string error;
  };
  // A technology has a handful of cut layers. The text comparison keeps a layer edited in place (tests do) correct.
  thread_local std::vector<Entry> cache;
  static const std::vector<std::string> none;
  std::array<const std::vector<std::string>*, sources.size()> text;
  for (size_t i = 0; i < sources.size(); ++i) {
    const auto* found = property_texts(cut, sources[i]);
    text[i] = found ? found : &none;
  }
  for (const auto& entry : cache) {
    if (entry.dbu == dbu && std::ranges::equal(entry.text, text, [](const auto& kept, const auto* now) { return kept == *now; })) {
      if (!entry.rules) {
        throw std::invalid_argument(entry.error);
      }
      return entry.rules;
    }
  }
  Entry entry;
  entry.dbu = dbu;
  std::ranges::transform(text, entry.text.begin(), [](const auto* now) { return *now; });
  auto set = std::make_shared<Cut_rule_set>();
  try {
    compile_classes(*set, cut, dbu);
    compile_banned_classes(*set, cut);
    compile_max_spacing(*set, cut, dbu);
    compile_spacing(*set, cut, dbu);
    compile_keepout_zones(*set, cut, dbu);
    compile_arrays(*set, cut, dbu);
    compile_enclosure_tables(*set, cut, dbu);
    try {
      compile_enclosures(*set, cut, dbu);
      compile_eol_enclosures(*set, cut, dbu);
    } catch (const std::invalid_argument& e) {
      set->enclosures.clear();
      set->eol_enclosures.clear();
      set->enclosure_error = e.what();
    }
    try {
      compile_spacing_tables(*set, cut, dbu);
    } catch (const std::invalid_argument& e) {
      set->table_spacing.reset();
      set->table_error = e.what();
    }
    entry.rules = std::move(set);
  } catch (const std::invalid_argument& e) {
    entry.error = e.what();
  }
  if (cache.size() >= 64) {
    cache.erase(cache.begin());
  }
  cache.push_back(entry);
  if (!entry.rules) {
    throw std::invalid_argument(entry.error);
  }
  return entry.rules;
}
std::map<std::string, std::array<int64_t, 2>> cut_classes(const Cut_layer& cut, int64_t dbu, std::set<std::string>* single_cut) {
  std::map<std::string, std::array<int64_t, 2>> result;
  if (!cut.properties.contains("LEF58_CUTCLASS")) {
    return result;
  }
  for (const auto& cls : compiled_cut_rules(cut, dbu)->classes) {
    result.emplace(cls.name, std::array{cls.width, cls.length});
    if (single_cut && cls.cuts == 1) {
      single_cut->insert(cls.name);
    }
  }
  return result;
}
std::optional<int64_t> cut_table_spacing(const Cut_layer& cut, int64_t dbu) {
  if (!cut.properties.contains("LEF58_SPACINGTABLE")) {
    return {};
  }
  const auto rules = compiled_cut_rules(cut, dbu);
  if (!rules->table_error.empty()) {
    throw std::invalid_argument(rules->table_error);
  }
  return rules->table_spacing;
}
namespace {
double parallel_run(const Cut_cross_spacing::Box& a, const Cut_cross_spacing::Box& b, int axis) {
  const auto run = [&](int i) { return std::min(a[i + 2], b[i + 2]) - std::max(a[i], b[i]); };
  return double(axis < 0 ? std::max(run(0), run(1)) : run(axis));
}
}  // namespace
std::optional<int64_t> local_cut_spacing(const Cut_rule_set& rules, const Cut_cross_spacing::Box& a, const Cut_cross_spacing::Box& b, bool same_net) {
  if (!rules.exact_local || rules.local_tables.empty() || !rules.table_error.empty()) {
    return {};
  }
  const auto name = [&](const auto& box) -> std::string_view {
    const int cls = rules.class_of({box[2] - box[0], box[3] - box[1]});
    return cls >= 0 ? std::string_view(rules.classes[cls].name) : std::string_view{};
  };
  const auto first = name(a), second = name(b);
  int64_t need = 0;
  for (const auto& t : rules.local_tables) {
    if (t.same_net != same_net) {
      continue;
    }
    const size_t beside = parallel_run(a, b, t.prl_axis) > t.prl;
    bool matched = false;
    for (size_t i = 0; i < t.columns.size(); ++i) {
      if (t.columns[i] != "ALL" && t.columns[i] != first) {
        continue;
      }
      for (const auto& row : t.rows) {
        if (row.name == "ALL" || row.name == second) {
          matched = true;
          need = std::max(need, row.spacing[2 * i + beside].value_or(t.fallback));
        }
      }
    }
    if (!matched && !t.has_default) {
      return {};
    }
    if (!matched) {
      need = std::max(need, t.fallback);
    }
  }
  return need;
}
int64_t Cut_cross_spacing::reach() const {
  int64_t far = 0;
  for (const auto* rule : {&other_nets, &same_net}) {
    if (*rule) {
      const int64_t most = std::max((*rule)->apart, (*rule)->beside);
      // Measured along x or along y, two cuts short of the spacing on both axes are up to its diagonal apart.
      far = std::max(far, (*rule)->maxxy ? int64_t(std::ceil(double(most) * std::numbers::sqrt2)) : most);
    }
  }
  return far;
}
bool Cut_cross_spacing::violated(const Box& a, const Box& b, bool one_net) const {
  const auto& rule = one_net ? same_net : other_nets;
  if (!rule) {
    return false;
  }
  if (one_net) {
    const auto inside = [](const Box& in, const Box& out) { return in[0] >= out[0] && in[1] >= out[1] && in[2] <= out[2] && in[3] <= out[3]; };
    if (inside(a, b) || inside(b, a)) {
      return !stack;
    }
    // Stacking ruled out: nor one cut of the net partly over the other, whatever the spacing.
    if (!stack && a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3]) {
      return true;
    }
  }
  const int64_t gap_x = std::max<int64_t>({0, b[0] - a[2], a[0] - b[2]}), gap_y = std::max<int64_t>({0, b[1] - a[3], a[1] - b[3]});
  // The run of the two cuts beside each other, on either axis; negative when they do not face.
  const double run = parallel_run(a, b, rule->prl_axis);
  const bool beside_each_other = run > rule->prl;
  const int64_t need = beside_each_other ? rule->beside : rule->apart;
  if (need <= 0) {
    return false;
  }
  if (rule->centres) {
    const int64_t dx = (a[0] + a[2]) - (b[0] + b[2]), dy = (a[1] + a[3]) - (b[1] + b[3]);  // twice the centre distance
    return dx * dx + dy * dy < 4 * need * need;
  }
  if (beside_each_other && rule->maxxy) {
    return std::max(gap_x, gap_y) < need;
  }
  return gap_x * gap_x + gap_y * gap_y < need * need;
}
namespace {
// The SPACING ... LAYER statements of a cut layer, classic and LEF58.
std::vector<Cut_spacing> interlayer_spacing(const Cut_layer& cut, int64_t dbu) {
  std::vector<Cut_spacing> rules;
  std::ranges::copy_if(cut.qualified_spacing, std::back_inserter(rules), [](const auto& rule) { return !rule.other_layer.empty(); });
  if (cut.properties.contains("LEF58_SPACING")) {
    const auto& more = compiled_cut_rules(cut, dbu)->interlayer_spacing;
    rules.insert(rules.end(), more.begin(), more.end());
  }
  return rules;
}
}  // namespace
Cut_cross_spacing cut_cross_spacing(const Cut_layer& cut, const std::string& below_name, const Cut_layer& below, int64_t dbu,
                                    const std::optional<std::array<int64_t, 2>>& cut_size, const std::optional<std::array<int64_t, 2>>& below_size,
                                    std::optional<int64_t> upper_enclosure) {
  using Distances = Cut_cross_spacing::Distances;
  Cut_cross_spacing out;
  // Two rules for the same cuts: the larger spacings. Where they measure or split the pairs differently, the larger
  // one along x or along y holds for every pair, which meets both.
  const auto merge = [](std::optional<Distances>& into, const Distances& d) {
    if (!into) {
      into = d;
      return;
    }
    if (into->prl != d.prl || into->maxxy != d.maxxy || into->centres != d.centres || into->prl_axis != d.prl_axis) {
      const int64_t most = std::max({into->apart, into->beside, d.apart, d.beside});
      into = Distances{most, most, -std::numeric_limits<double>::infinity(), true, false};
      return;
    }
    into->apart = std::max(into->apart, d.apart);
    into->beside = std::max(into->beside, d.beside);
  };
  bool written_for_one_net = false, every_pair_stacks = true;
  std::optional<Distances> every_pair;  // SPACING ... LAYER without SAMENET
  for (const auto& rule : interlayer_spacing(cut, dbu)) {
    if (rule.other_layer != below_name || rule.pg_only) {  // PGONLY relaxes supply nets: the stricter rules stay
      continue;
    }
    const int64_t distance = exact_units(rule.distance, dbu);
    const Distances d{distance, distance, 0, false, rule.center_to_center};
    if (rule.same_net) {
      merge(out.same_net, d);
      written_for_one_net = true;
      out.stack = out.stack && rule.stack;
    } else {
      merge(out.other_nets, d);
      merge(every_pair, d);
      every_pair_stacks = every_pair_stacks && rule.stack;
    }
  }
  if (cut.properties.contains("LEF58_SPACINGTABLE")) {
    const auto rules = compiled_cut_rules(cut, dbu);
    if (!rules->table_error.empty()) {
      throw std::invalid_argument(rules->table_error);
    }
    if (!rules->cross_tables.empty()) {
      const auto lower = compiled_cut_rules(below, dbu);
      const auto name_of = [](const Cut_rule_set& set, const std::optional<std::array<int64_t, 2>>& size) -> const std::string* {
        const int cls = size ? set.class_of(*size) : Cut_rule_set::no_class;
        return cls >= 0 ? &set.classes[cls].name : nullptr;  // no class: every label is taken
      };
      const std::string* mine = name_of(*rules, cut_size);
      const std::string* theirs = name_of(*lower, below_size);
      for (const auto& table : rules->cross_tables) {
        if (table.layer != below_name || (table.except_enclosure && upper_enclosure && double(*upper_enclosure) <= *table.except_enclosure)) {
          continue;
        }
        for (const auto& row : table.rows) {
          if (row.name != "ALL" && std::ranges::none_of(lower->classes, [&](const auto& c) { return c.name == row.name; })) {
            throw std::invalid_argument("LEF58_SPACINGTABLE names the cut class " + row.name + ", which " + below_name + " does not have: " + table.text);
          }
        }
        const size_t per_column = table.centres ? 1 : 2;
        std::optional<Distances> d;
        for (size_t c = 0; c < table.columns.size(); ++c) {
          if (mine && table.columns[c] != "ALL" && table.columns[c] != *mine) {
            continue;
          }
          for (const auto& row : table.rows) {
            if (theirs && row.name != "ALL" && row.name != *theirs) {
              continue;
            }
            const int64_t apart = row.spacing[per_column * c].value_or(table.fallback);
            const int64_t beside = table.centres ? apart : row.spacing[2 * c + 1].value_or(table.fallback);
            d = Distances{std::max(d ? d->apart : 0, apart), std::max(d ? d->beside : 0, beside)};
          }
        }
        if (!d) {
          if (!table.has_default) {
            continue;  // the table says nothing about this pair of classes
          }
          d = Distances{table.fallback, table.fallback};
        }
        if (table.flat) {
          d->apart = d->beside = std::max(d->apart, d->beside);
        }
        d->apart = std::max(d->apart, table.floor) + table.extension;
        d->beside = std::max(d->beside, table.floor) + table.extension;
        d->prl = table.prl;
        d->prl_axis = table.prl_axis;
        d->maxxy = table.maxxy;
        d->centres = table.centres;
        if (table.same_net) {
          merge(out.same_net, *d);
          written_for_one_net = true;
          out.stack = out.stack && !table.no_stack;
        } else {
          merge(out.other_nets, *d);
        }
      }
    }
  }
  if (every_pair && !written_for_one_net) {
    out.same_net = every_pair;
    out.stack = every_pair_stacks;
  }
  return out;
}
std::set<std::string> cut_cross_layers(const Cut_layer& cut, int64_t dbu) {
  std::set<std::string> out;
  for (const auto& rule : interlayer_spacing(cut, dbu)) {
    out.insert(rule.other_layer);
  }
  if (cut.properties.contains("LEF58_SPACINGTABLE")) {
    const auto rules = compiled_cut_rules(cut, dbu);
    if (!rules->table_error.empty()) {
      throw std::invalid_argument(rules->table_error);
    }
    for (const auto& table : rules->cross_tables) {
      out.insert(table.layer);
    }
  }
  return out;
}
int64_t interlayer_cut_spacing_bound(const Cut_layer& cut, int64_t dbu) {
  int64_t bound = 0;
  for (const auto& rule : interlayer_spacing(cut, dbu)) {
    bound = std::max(bound, exact_units(rule.distance, dbu));
  }
  return bound;
}
std::optional<Cut_parallel_window> cut_parallel_window(const Cut_layer& cut, int64_t dbu, const std::array<int64_t, 2>& cut_size, bool above) {
  const auto rules = compiled_cut_rules(cut, dbu);
  if (!rules->enclosure_error.empty()) {
    throw std::invalid_argument(rules->enclosure_error);
  }
  const int cls = rules->class_of(cut_size);
  std::optional<Cut_parallel_window> window;
  for (const auto& r : rules->enclosures) {
    if (r.tail != Cut_enclosure_rule::Tail::parallel || (r.cut_class >= 0 && r.cut_class != cls) || !(above ? r.above : r.below)) {
      continue;
    }
    // The second pair is the wider look: a longer reach across and a shorter run.
    const Cut_parallel_window w{std::max(r.par_within, r.par_within2.value_or(0)), std::min(r.par_length, r.par_length2.value_or(r.par_length))};
    window = window ? Cut_parallel_window{std::max(window->within, w.within), std::min(window->length, w.length)} : w;
  }
  return window;
}
bool has_eol_side_enclosure(const Cut_layer& cut, int64_t dbu) {
  const auto rules = compiled_cut_rules(cut, dbu);
  return std::ranges::any_of(rules->enclosures, [](const auto& r) { return r.form == Cut_enclosure_rule::Form::eol; })
         || std::ranges::any_of(rules->eol_enclosures, &Cut_rule_set::Eol_enclosure::all_sides);
}
bool has_enclosure_rules(const Cut_layer& cut) {
  return cut.enclosure != decltype(cut.enclosure){} || !cut.qualified_enclosures.empty() || cut.properties.contains("LEF58_ENCLOSURE")
         || cut.properties.contains("LEF58_EOLENCLOSURE") || cut.properties.contains("LEF58_ENCLOSURETABLE");
}
bool concave_corners_fit(const Cut_layer& cut, int64_t dbu, bool above, const Rect& at, std::span<const Rect> metal) {
  const auto rules = compiled_cut_rules(cut, dbu);
  const int cls = rules->class_of({std::llround(at.xh - at.xl), std::llround(at.yh - at.yl)});
  return std::ranges::none_of(rules->enclosures, [&](const auto& r) {
    if (r.tail != Cut_enclosure_rule::Tail::concave_corners || (r.cut_class >= 0 && r.cut_class != cls) || !(above ? r.above : r.below)) {
      return false;
    }
    // The statement gives both overhangs the same value. A corner of the metal on a side of the window counts, one on a
    // corner of the window does not.
    const double reach = double(std::max(r.first, r.second));
    const Rect window{at.xl - reach, at.yl - reach, at.xh + reach, at.yh + reach};
    std::set<double> xs, ys;
    for (const auto& m : metal) {
      for (const double x : {m.xl, m.xh}) {
        if (x >= window.xl && x <= window.xh) {
          xs.insert(x);
        }
      }
      for (const double y : {m.yl, m.yh}) {
        if (y >= window.yl && y <= window.yh) {
          ys.insert(y);
        }
      }
    }
    // Metal has integral coordinates, so a quarter of a unit away is inside one of the four quadrants of a corner.
    const auto filled
        = [&](double x, double y) { return std::ranges::any_of(metal, [&](const auto& m) { return x > m.xl && x < m.xh && y > m.yl && y < m.yh; }); };
    constexpr double d = .25;
    int corners = 0;
    for (const double x : xs) {
      for (const double y : ys) {
        const bool window_corner = (x == window.xl || x == window.xh) && (y == window.yl || y == window.yh);
        corners += !window_corner && filled(x - d, y - d) + filled(x + d, y - d) + filled(x - d, y + d) + filled(x + d, y + d) == 3;
      }
    }
    return corners > r.concave_corners;
  });
}
namespace {
// The properties that a check of the vias reads. MINENCLOSURE is about cells: the reference keeps it out of routing.
const std::set<std::string_view> checked_cut_properties{
    "LEF58_ARRAYSPACING", "LEF58_BACKSIDE",   "LEF58_CUTCLASS",     "LEF58_ENCLOSURE",  "LEF58_ENCLOSURETABLE", "LEF58_EOLENCLOSURE",
    "LEF58_KEEPOUTZONE",  "LEF58_MAXSPACING", "LEF58_MINENCLOSURE", "LEF58_NOCUTCLASS", "LEF58_SPACING",        "LEF58_SPACINGTABLE",
};
// The other properties of a cut layer in the LEF/DEF 5.8 reference. LEF58_TYPE and LEF58_REGION are not here: a layer with
// either is no ordinary via layer.
const std::set<std::string_view> known_cut_properties{
    "LEF58_ADJACENTFOURCUTS",  "LEF58_CUTONCENTERLINE",    "LEF58_DIRECTIONALSPACING",
    "LEF58_ENCLOSUREEDGE",     "LEF58_ENCLOSURETOJOINT",   "LEF58_ENCLOSUREWIDTH",
    "LEF58_EOLSPACING",        "LEF58_FORBIDDENSPACING",   "LEF58_MANUFACTURINGGRID",
    "LEF58_NOMETALSPACING",    "LEF58_ONEDARRAY",          "LEF58_OPPOSITEOVERLAPCUTSPACING",
    "LEF58_ORTHOGONALSPACING", "LEF58_PRLTWOSIDESSPACING", "LEF58_SAMEMETALALIGNEDCUTS",
    "LEF58_VIACLUSTER",        "LEF58_VIAGROUP",           "LEF58_VIAGROUPOVERRIDESPACING",
    "LEF58_VIAGROUPSPACING",   "LEF58_VOLTAGESPACING",
};
}  // namespace
bool accepted_cut_property(std::string_view name) { return checked_cut_properties.contains(name) || known_cut_properties.contains(name); }
std::set<std::string> unchecked_cut_rules(const Cut_layer& cut, int64_t dbu, const std::vector<std::string>& metals) {
  std::set<std::string> out;
  for (const auto& [name, texts] : cut.properties) {
    if (name.starts_with("LEF58_") && !name.starts_with("LEF58_ANTENNA") && !checked_cut_properties.contains(name) && name != "LEF58_TYPE"
        && name != "LEF58_REGION") {
      out.insert(name);
    }
  }
  try {
    const auto rules = compiled_cut_rules(cut, dbu);
    out.insert(rules->unchecked.begin(), rules->unchecked.end());
    if (std::ranges::any_of(rules->interlayer_spacing, [&](const auto& r) { return std::ranges::contains(metals, r.other_layer); })) {
      out.insert("LEF58_SPACING from cut to metal");
    }
    if (std::ranges::any_of(rules->enclosures, [](const auto& r) { return r.tail == Cut_enclosure_rule::Tail::other_within_width; })) {
      out.insert("LEF58_ENCLOSURE OTHERWITHINWIDTH");
    }
  } catch (const std::invalid_argument&) {  // the checks that need the classes report it
  }
  return out;
}
namespace {
using Enclosure = std::array<int64_t, 2>;
// Every pair of one entry of each list: for a landing that must meet an alternative of both. An empty list asks nothing.
std::vector<Enclosure> both(const std::vector<Enclosure>& a, const std::vector<Enclosure>& b) {
  if (a.empty() || b.empty()) {
    return a.empty() ? b : a;
  }
  std::vector<Enclosure> out;
  for (const auto& x : a) {
    for (const auto& y : b) {
      out.push_back({std::max(x[0], y[0]), std::max(x[1], y[1])});
    }
  }
  return out;
}
// The overhangs that meet an enclosure table on this landing; empty when the table asks nothing of it.
std::vector<Enclosure> table_overhangs(const Cut_rule_set::Enclosure_table& table, const std::array<int64_t, 2>& cut_size, bool above, const Layer& metal,
                                       const std::array<int64_t, 2>& extent, bool either_orientation) {
  const double width = double(std::min(extent[0], extent[1])), length = double(std::max(extent[0], extent[1]));
  const auto here = [&](const auto& e) { return e.side < 0 || (e.side == 1) == above; };
  std::optional<double> row;
  for (const auto& e : table.entries) {
    if (here(e) && e.width && width > *e.width + 1e-6) {
      row = std::max(row.value_or(0), *e.width);
    }
  }
  std::vector<Enclosure> choices, conditional, always;
  bool only_one = false;
  for (const auto& e : table.entries) {
    if (!here(e) || (e.width && e.width != row)) {
      continue;
    }
    // The short edges of a cut along x are the vertical ones. A square cut takes the overhangs either way: the larger one
    // along the wire, unless the caller can do both.
    std::vector<Enclosure> ways{
        cut_size[0] < cut_size[1] ? Enclosure{e.overhang[1], e.overhang[0]}
            : e.overhang
    };
    if (cut_size[0] == cut_size[1]) {
      const auto [small, large] = std::minmax(e.overhang[0], e.overhang[1]);
      ways = {
          metal.direction == "HORIZONTAL" ? Enclosure{large, small}
              : Enclosure{small, large}
      };
      if (either_orientation && small != large) {
        ways.push_back({ways[0][1], ways[0][0]});
      }
    }
    // LENGTH is about the whole wire: a landing can only prove that it is long enough.
    bool met = !e.unproven && length >= e.min_length - 1e-6;
    if (e.exact_zero) {
      // The metal ends with the cut on the sides without an overhang.
      const auto flush = [&](const auto& way) { return (way[0] > 0 || extent[0] == cut_size[0]) && (way[1] > 0 || extent[1] == cut_size[1]); };
      if (met && std::ranges::any_of(ways, flush)) {
        std::erase_if(ways, [&](const auto& way) { return !flush(way); });
      } else {
        met = false;
      }
    }
    if (e.must_use && met && !only_one) {
      only_one = true;
      always.clear();
      choices = ways;
    } else if (!only_one) {
      if (e.must_use) {
        always = both(always, ways);  // the wire may meet the condition elsewhere
      } else {
        auto& list = met ? choices : conditional;
        list.insert(list.end(), ways.begin(), ways.end());
      }
    }
  }
  return both(choices.empty() ? conditional : choices, always);
}
}  // namespace
std::vector<std::array<int64_t, 2>> cut_enclosures(const Cut_layer& cut, int64_t dbu, const std::array<int64_t, 2>& cut_size, bool above, const Layer& metal,
                                                   const std::array<int64_t, 2>& extent, const Cut_enclosure_query& query) {
  using Rule = Cut_enclosure_rule;
  const auto rules = compiled_cut_rules(cut, dbu);
  if (!rules->enclosure_error.empty()) {
    throw std::invalid_argument(rules->enclosure_error);
  }
  const bool pdngen = query.policy == Cut_enclosure_policy::pdngen;
  auto min_enc = cut.enclosure[above];
  bool bounded = min_enc[0] > 0 || min_enc[1] > 0;
  std::array<double, 2> short_landing{};
  for (const auto& enc : cut.qualified_enclosures) {
    if ((!enc.side.empty() && enc.side != (above ? "ABOVE" : "BELOW")) || (enc.width && std::min(extent[0], extent[1]) < rule_dbu(*enc.width, dbu))) {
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
  const bool horizontal = metal.direction == "HORIZONTAL", vertical = metal.direction == "VERTICAL";
  const auto small = exact_units(min_enc[0], dbu), large = exact_units(min_enc[1], dbu);
  const Enclosure classic = horizontal ? Enclosure{large, small} : Enclosure{small, large};
  std::vector<Enclosure> classics{classic};
  if (query.either_orientation && small != large) {
    classics.push_back({classic[1], classic[0]});
  }
  const int64_t width = std::min(extent[0], extent[1]);
  const int cls = rules->class_of(cut_size);
  if (cls == Cut_rule_set::illegal_orientation) {
    return {};
  }
  if (cls >= 0 && (rules->classes[cls].banned || (!pdngen && rules->classes[cls].banned_alone))) {
    return {};
  }
  // What the line ends of the landing ask on top of every alternative. The wire ends along its long axis; a square
  // landing ends both ways.
  Enclosure at_ends{};
  const auto toward_ends = [&](const auto& ask) {
    for (int axis = 0; axis < 2; ++axis) {
      if (extent[axis] >= extent[1 - axis]) {
        ask(axis);
      }
    }
  };
  for (const auto& eol : rules->eol_enclosures) {
    using Edge = Cut_rule_set::Eol_enclosure::Cut_edge;
    if ((eol.side >= 0 && (eol.side == 1) != above) || (eol.cut_class >= 0 && eol.cut_class != cls) || double(width) >= eol.eol_width
        || double(width) < eol.min_eol_width) {
      continue;
    }
    toward_ends([&](int axis) {
      // A wire along x ends in a vertical edge, which the vertical edges of the cut face.
      const int64_t facing = cut_size[1 - axis], beside = cut_size[axis];
      if ((eol.edge != Cut_orient::any && (eol.edge == Cut_orient::vertical) != (axis == 0)) || (eol.facing == Edge::long_edge && facing < beside)
          || (eol.facing == Edge::short_edge && facing > beside)) {
        return;
      }
      at_ends[axis] = std::max(at_ends[axis], eol.overhang);
      if (eol.all_sides && !query.eol_end_overhang_only) {
        at_ends[1 - axis] = std::max(at_ends[1 - axis], eol.overhang);
      }
    });
  }
  const auto with_tables_and_eol = [&](std::vector<Enclosure> alternatives) {
    for (const auto& table : rules->enclosure_tables) {
      if (table.cut_class < 0 || table.cut_class == cls) {
        const auto wide = both(alternatives, table_overhangs(table, cut_size, above, metal, extent, query.either_orientation));
        // Of two choices, one with less overhang on both axes stands for the other.
        alternatives.clear();
        for (const auto& e : wide) {
          if (!std::ranges::contains(alternatives, e)
              && std::ranges::none_of(wide, [&](const auto& less) { return less != e && less[0] <= e[0] && less[1] <= e[1]; })) {
            alternatives.push_back(e);
          }
        }
      }
    }
    for (auto& e : alternatives) {
      e = {std::max(e[0], at_ends[0]), std::max(e[1], at_ends[1])};
    }
    return alternatives;
  };
  // There is no opposing line end yet. Keep every possible requirement, even
  // when the cut layer has no enclosure statements of its own.
  if (const auto eols = compiled_enclosure_with_eol(metal.rules, dbu)) {
    for (const auto& e : *eols) {
      if (width < e.width && e.matches(above, *rules, cls)) {
        toward_ends([&](int axis) { at_ends[axis] = std::max(at_ends[axis], e.enclosure); });
      }
    }
  }
  if (rules->enclosures.empty()) {
    return with_tables_and_eol(std::move(classics));
  }
  // The overhangs of a statement as (x, y) for this cut and landing.
  const auto overhangs = [&](const Rule& r) {
    int64_t x = r.first, y = r.second;
    switch (r.form) {
      case Rule::Form::eol:
        // The first overhang is kept toward the end-of-line edge and its opposite side: along the wire, or with
        // SHORTEDGEONEOL past the short edges of a rectangular cut.
        if (r.short_edge_on_eol && cut_size[0] != cut_size[1]) {
          if (cut_size[0] < cut_size[1]) {
            std::swap(x, y);
          }
        } else if (extent[0] < extent[1]) {
          std::swap(x, y);
        } else if (extent[0] == extent[1]) {
          x = y = std::max(x, y);
        }
        if (query.eol_end_overhang_only && extent[0] != extent[1]) {
          (extent[0] > extent[1] ? y : x) = 0;
        }
        break;
      case Rule::Form::end_side:
        if (cut_size[0] < cut_size[1]) {
          std::swap(x, y);
        }
        break;
      case Rule::Form::horizontal_vertical: break;
      case Rule::Form::plain:
        if ((vertical && x > y) || (horizontal && x < y)) {
          std::swap(x, y);
        }
        break;
    }
    return Enclosure{x, y};
  };
  // The ways round a statement can be met.
  const auto variants = [&](const Rule& r) {
    std::vector<Enclosure> out{overhangs(r)};
    if (query.either_orientation && r.form == Rule::Form::plain && r.first != r.second) {
      out.push_back({out[0][1], out[0][0]});
    }
    return out;
  };
  // Statements that apply as alternatives (file order), those of the widest WIDTH group the landing reaches, and
  // those that bind whenever their condition holds, which this query cannot rule out.
  std::vector<const Rule*> ordinary, too_short, required, maybe_at_end;
  std::vector<const Rule*> wide;
  double wide_width = -1;
  bool eol_only = false;
  for (const auto& r : rules->enclosures) {
    if ((r.cut_class >= 0 && r.cut_class != cls) || !(above ? r.above : r.below)) {
      continue;
    }
    if (r.off_center_line) {
      // For a cut beside the centre line of a wire of exactly this width.
      if (!query.on_center_line && (r.tail != Rule::Tail::width || std::abs(double(width) - r.min_width) < 1e-6)) {
        required.push_back(&r);
      }
      continue;
    }
    if (r.jog_length) {
      continue;  // only for a cut on a wrong-way jog: an extra alternative this query cannot prove
    }
    if (r.form == Rule::Form::eol) {
      // PDNGEN keeps the end-of-line statements whatever the strap width.
      if (!pdngen && double(width) >= r.eol_width) {
        continue;
      }
      bool proven = !r.eol_min_length && !r.side_spacing && !r.end_spacing;
      if (r.eol_edge != Cut_orient::any) {
        // A wire along x ends in a vertical edge.
        if (extent[0] == extent[1]) {
          proven = false;
        } else if ((r.eol_edge == Cut_orient::vertical) != (extent[0] > extent[1])) {
          continue;
        }
      }
      if (!proven) {
        if (r.eol_only) {
          maybe_at_end.push_back(&r);
        }
        continue;  // an alternative whose condition is not proven
      }
      eol_only |= r.eol_only;
      ordinary.push_back(&r);
      continue;
    }
    switch (r.tail) {
      case Rule::Tail::none: ordinary.push_back(&r); break;
      case Rule::Tail::width:
        if (double(width) >= r.min_width) {
          // The largest minWidth not above the wire width applies; statements of that width are alternatives.
          if (r.min_width > wide_width) {
            wide.clear();
            wide_width = r.min_width;
          }
          if (r.min_width == wide_width) {
            wide.push_back(&r);
          }
        } else if (r.include_abutted) {
          required.push_back(&r);  // a wide wire may abut this landing
        }
        break;
      case Rule::Tail::length: (double(std::max(extent[0], extent[1])) >= r.min_length ? ordinary : too_short).push_back(&r); break;
      case Rule::Tail::extra_cut:
        // For vias with two or more cuts on the same metal shapes. A single cut never uses it. An array that may
        // hold several must meet EXTRAONLY, and cannot count on the plain alternative.
        if (pdngen && r.extra_only) {
          required.push_back(&r);
        }
        break;
      case Rule::Tail::redundant_cut: break;  // relaxes the cuts beside one that meets another statement
      case Rule::Tail::parallel     : {
        if (query.no_neighbour || (query.neighbour_clearance > 0 && double(query.neighbour_clearance) >= std::max(r.par_within, r.par_within2.value_or(0)))) {
          break;  // no neighbour wire within reach
        }
        if (query.other_overhang) {
          // The exemption asks the other metal to overhang the cut by the limit on two opposite sides "perpendicular
          // to the side having neighbors, or the wire direction containing the cut" on this metal. The sentence can
          // be read as either axis, so both have to reach the limit: an exemption taken on the wrong axis would
          // drop an enclosure the rule asks for.
          const auto& o = *query.other_overhang;
          const int64_t toward = std::min(o[0], o[1]);
          const auto& limit = above ? r.below_enclosure : r.above_enclosure;
          if (limit && double(toward) >= *limit) {
            break;
          }
          if (above && r.all_sides && double(std::min(o[0], o[1])) >= std::min((*r.all_sides)[0], (*r.all_sides)[1])
              && double(std::max(o[0], o[1])) >= std::max((*r.all_sides)[0], (*r.all_sides)[1])) {
            break;
          }
        }
        required.push_back(&r);
        break;
      }
      case Rule::Tail::concave_corners   :
      case Rule::Tail::other_within_width: break;
    }
  }
  std::vector<Enclosure> result;
  const auto alternatives = [&](const std::vector<const Rule*>& statements) {
    std::vector<Enclosure> out;
    for (const auto* r : statements) {
      const auto ways = variants(*r);
      out.insert(out.end(), ways.begin(), ways.end());
    }
    return out;
  };
  std::vector<const Rule*> plain, at_eol;
  for (const auto* r : ordinary) {
    (r->form == Rule::Form::eol ? at_eol : plain).push_back(r);
  }
  // With EOLONLY a cut at an end-of-line edge may use the EOL statements only, and one away from it the others.
  // The query does not know where along the wire the cut sits.
  auto at_end = alternatives(at_eol);
  if (at_eol.empty()) {
    // Any of these can be the one statement that holds at the end.
    for (const auto* r : maybe_at_end) {
      at_end = both(at_end, variants(*r));
      eol_only = true;
    }
  }
  auto narrow = eol_only ? both(alternatives(plain), at_end) : alternatives(ordinary);
  if (wide.empty()) {
    result = std::move(narrow);
  } else {
    result = alternatives(wide);
    // An array may earn the extra-cut exception, which puts the minimum-width statements back in force.
    if (pdngen && std::ranges::any_of(wide, [](const auto* r) { return r->except_extra_cut != Rule::Extra_cut::none; })) {
      result = both(result, narrow);
    }
  }
  if (result.empty()) {
    // No statement covers this landing: a LENGTH alternative it is too short for still bounds its overhangs.
    result = alternatives(too_short);
  }
  if (result.empty()) {
    result.push_back({0, 0});
  }
  for (const auto* r : required) {
    result = both(result, variants(*r));
  }
  result = both(result, classics);
  if (query.either_orientation) {
    std::ranges::sort(result);
    result.erase(std::unique(result.begin(), result.end()), result.end());
  }
  return with_tables_and_eol(std::move(result));
}
std::vector<std::array<int64_t, 2>> cut_enclosures(const Cut_layer& cut, int64_t dbu, const std::map<std::string, std::array<int64_t, 2>>&,
                                                   const std::array<int64_t, 2>& cut_size, bool above, const Layer& metal, const std::array<int64_t, 2>& extent,
                                                   Cut_enclosure_policy policy) {
  return cut_enclosures(cut, dbu, cut_size, above, metal, extent, Cut_enclosure_query{.policy = policy});
}
std::optional<int64_t> overhang_along(const Cut_layer& cut, int64_t dbu, const std::array<int64_t, 2>& cut_size, bool above, const Layer& metal,
                                      const std::array<int64_t, 2>& extent, int64_t beside, const Cut_enclosure_query& query) {
  const int along = metal.direction == "HORIZONTAL" ? 0 : 1;
  std::optional<int64_t> least;
  for (const auto& e : cut_enclosures(cut, dbu, cut_size, above, metal, extent, query)) {
    if (beside >= e[1 - along]) {
      least = std::min(least.value_or(e[along]), e[along]);
    }
  }
  return least;
}
bool cut_enclosed(const Cut_layer& cut, int64_t dbu, bool above, const Layer& layer, const Rect& at, std::span<const Rect> metal,
                  const Cut_enclosure_query& query) {
  const double x = (at.xl + at.xh) / 2, y = (at.yl + at.yh) / 2;
  const std::array<int64_t, 2> size{std::llround(at.xh - at.xl), std::llround(at.yh - at.yl)};
  const std::array<int64_t, 2> extent{std::llround(pin_width_through(metal, false, x, y)), std::llround(pin_width_through(metal, true, x, y))};
  return std::ranges::any_of(cut_enclosures(cut, dbu, size, above, layer, extent, query), [&](const auto& e) {
    return rect_union_covers({at.xl - double(e[0]), at.yl - double(e[1]), at.xh + double(e[0]), at.yh + double(e[1])}, metal);
  });
}
namespace {
void visit_minimum_cuts(const Technology& tech, const std::string& lower, const std::string& upper, double lower_width, double upper_width,
                        std::string_view cut_class, const auto& visit) {
  const auto apply = [&](const std::string& layer, double width, double other_width, const char* other_side) {
    const auto it = tech.layers.find(layer);
    if (it == tech.layers.end()) {
      return;
    }
    for (const auto& rule : it->second.rules.minimum_cut) {
      if (rule.connection != other_side && width > rule.width + 1e-9 && (!rule.except_other_width || other_width < *rule.except_other_width)
          && (rule.cut_class.empty() || cut_class.empty() || rule.cut_class == cut_class)) {
        visit(rule);
      }
    }
  };
  apply(lower, lower_width, upper_width, "FROMBELOW");  // the via reaches the lower layer from above
  apply(upper, upper_width, lower_width, "FROMABOVE");
}
}  // namespace
int minimum_cuts(const Technology& tech, const std::string& lower, const std::string& upper, double lower_width, double upper_width,
                 std::string_view cut_class) {
  int cuts = 1;
  visit_minimum_cuts(tech, lower, upper, lower_width, upper_width, cut_class, [&](const Minimum_cut& rule) { cuts = std::max(cuts, rule.cuts); });
  return cuts;
}
bool meets_minimum_cuts(const Technology& tech, const std::string& lower, const std::string& upper, double lower_width, double upper_width,
                        const Cut_array& array) {
  bool legal = true;
  visit_minimum_cuts(tech, lower, upper, lower_width, upper_width, array.cut_class, [&](const Minimum_cut& rule) {
    const int64_t sites = 1 + (rule.cuts - 1) / array.cuts_per_site;
    if (sites > array.count[0] * array.count[1]) {
      legal = false;
    } else if (rule.within && sites > 1) {
      // Every cut belongs to a block of this size. Even its opposite corners must be close
      // enough, so all cuts counted together meet WITHIN. Try the shorter axis first.
      const int axis = array.count[0] < array.count[1] ? 0 : 1;
      const auto gap = [&](int i, int64_t n) { return std::max<int64_t>(0, (n - 1) * array.pitch[i] - array.size[i]); };
      for (int64_t a = 1; a <= std::min(sites, array.count[axis]); ++a) {
        const int64_t b = 1 + (sites - 1) / a;
        if (b <= array.count[1 - axis] && std::hypot(gap(axis, a), gap(1 - axis, b)) < *rule.within * array.dbu) {
          return;
        }
      }
      legal = false;
    }
  });
  return legal;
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
int64_t classic_cut_spacing_bound(const Cut_layer& cut, int64_t dbu) {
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
int64_t conditional_cut_spacing_bound(const Cut_layer& cut, int64_t dbu, int cut_class) {
  const auto bound = classic_cut_spacing_bound(cut, dbu);
  if (!cut.properties.contains("LEF58_SPACING") && !cut.properties.contains("LEF58_KEEPOUTZONE")) {
    return bound;
  }
  return std::max(bound, compiled_cut_rules(cut, dbu)->keepout(cut_class));
}
int64_t signal_cut_spacing(const Cut_layer& cut, int64_t dbu) {
  for (const auto& feature : cut.unsupported) {
    if (!feature.starts_with("PROPERTY ") || !accepted_cut_property(std::string_view(feature).substr(9))) {
      throw std::invalid_argument("unsupported signal cut rule: " + feature);
    }
  }
  for (const auto& [property, values] : cut.properties) {
    if (!accepted_cut_property(property)) {
      throw std::invalid_argument("unsupported signal cut rule: PROPERTY " + property);
    }
  }
  compiled_cut_rules(cut, dbu);  // unsupported class or maximum-spacing text throws here
  int64_t spacing = conditional_cut_spacing_bound(cut, dbu);
  for (auto value : cut.spacing) {
    spacing = std::max(spacing, exact_units(value, dbu));
  }
  if (const auto table = cut_table_spacing(cut, dbu)) {
    spacing = std::max(spacing, *table);
  }
  return spacing;
}
}  // namespace livehd::physical
