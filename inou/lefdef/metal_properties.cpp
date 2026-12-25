// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "metal_properties.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string_view>

#include "cut_rules.hpp"

namespace livehd::physical {
namespace {
// The words of one or more statements. Numbers are read as written; distance() converts microns to database units.
class Property_tokens {
  std::vector<std::string> words_;
  size_t at_ = 0;
  int64_t dbu_ = 1;

public:
  explicit Property_tokens(const std::string& text, int64_t dbu = 1) : words_(lef58_tokens(text)), dbu_(dbu) {}
  [[noreturn]] void fail(const std::string& expected) const {
    throw std::invalid_argument("expected " + expected + (end() ? " at the end" : " at '" + words_[at_] + "'"));
  }
  bool peek(std::string_view word) const { return at_ < words_.size() && words_[at_] == word; }
  bool take(std::string_view word) {
    if (!peek(word)) {
      return false;
    }
    ++at_;
    return true;
  }
  void need(const std::string& word) {
    if (!take(word)) {
      fail(word);
    }
  }
  std::string name() {
    if (end() || peek(";")) {
      fail("a name");
    }
    return words_[at_++];
  }
  bool numeric() const { return !end() && !words_[at_].empty() && std::string_view("0123456789.+-").contains(words_[at_].front()); }
  double value(bool signed_value = false) {
    size_t used = 0;
    double value = 0;
    if (numeric()) {
      try {
        value = std::stod(words_[at_], &used);
      } catch (const std::exception&) {
        used = 0;
      }
    }
    if (used == 0 || used != words_[at_].size() || !std::isfinite(value) || (!signed_value && value < 0)) {
      fail(signed_value ? "a number" : "a number that is not negative");
    }
    ++at_;
    return value;
  }
  double distance(bool signed_value = false, bool nearest = false) {
    const auto um = value(signed_value);
    const auto units = nearest ? std::round(um * dbu_) : rule_dbu(um, dbu_);
    if (std::abs(units) > std::numeric_limits<int32_t>::max()) {
      throw std::invalid_argument("distance out of range");
    }
    return units;
  }
  double scaled(bool signed_value = false) { return value(signed_value) * dbu_; }
  int whole(const std::string& what) {
    const auto word = name();
    int value = 0;
    const auto last = word.data() + word.size();
    const auto parsed = std::from_chars(word.data(), last, value);
    if (parsed.ec != std::errc{} || parsed.ptr != last || value < 0) {
      --at_;
      fail(what);
    }
    return value;
  }
  int positive(const std::string& what) {
    const auto value = whole(what);
    if (value == 0) {
      --at_;
      fail(what);
    }
    return value;
  }
  bool end() const { return at_ == words_.size(); }
  void finish() {
    need(";");
    if (!end()) {
      fail("the end of the statement");
    }
  }
};
void add_to(std::optional<double>& bound, double value, bool largest) { bound = !bound ? value : largest ? std::max(*bound, value) : std::min(*bound, value); }
Min_length_with_cut parse_min_length_with_cut(Property_tokens& tokens) {
  if (!tokens.take("MINLENGTHWITHCUT")) {
    tokens.need("MINLENGHTWITHCUT");
  }
  Min_length_with_cut rule{tokens.value(), false, {}};
  const auto at_side = [&] { return tokens.peek("FROMABOVE") || tokens.peek("FROMBELOW"); };
  std::string side;
  for (;;) {
    if (side.empty() && at_side()) {
      side = tokens.name();
    } else if (!rule.width && (tokens.take("WIDTH") || tokens.take("WIDHT"))) {
      const auto narrow = tokens.value(), wide = tokens.numeric() ? tokens.value() : std::numeric_limits<double>::infinity();
      if (narrow > wide) {
        throw std::invalid_argument("reversed wire width range");
      }
      rule.width = {narrow, wide};
    } else {
      break;
    }
  }
  if (tokens.take("CUTCLASSLIST") || tokens.take("CUTCLASS")) {
    if (side.empty() && at_side()) {
      side = tokens.name();
    }
    while (!tokens.peek(";") && !at_side()) {
      if (tokens.numeric() || tokens.peek("CUTCLASSLIST") || tokens.peek("CUTCLASS")) {
        tokens.fail("a cut class");
      }
      auto name = tokens.name();
      if (name.find_first_of("(){}[],") != std::string::npos) {
        throw std::invalid_argument("unexpected cut class delimiter");
      }
      rule.classes.push_back(std::move(name));
    }
    if (rule.classes.empty()) {
      tokens.fail("a cut class");
    }
    if (side.empty() && at_side()) {
      side = tokens.name();
    }
  }
  if (rule.length <= 0 || side.empty()) {
    throw std::invalid_argument("expected a positive minimum length and a via direction");
  }
  rule.upper_landing = side == "FROMBELOW";
  return rule;
}
// Each CUTCLASS has its own count but shares the width, side and conditions of the statement.
void parse_minimum_cut(Property_tokens& tokens, Metal_rules& rules) {
  tokens.need("MINIMUMCUT");
  std::vector<Minimum_cut> parsed;
  const bool by_class = tokens.peek("CUTCLASS");
  do {
    auto& rule = parsed.emplace_back();
    if (by_class) {
      tokens.need("CUTCLASS");
      rule.cut_class = tokens.name();
    }
    rule.cuts = tokens.positive("a cut count");
    if (by_class && tokens.take("DIFFCUTCLASS")) {
      // Cuts of other classes make up the count: no via here mixes classes.
      rules.unchecked.insert("LEF58_MINIMUMCUT DIFFCUTCLASS");
      parsed.pop_back();
    }
  } while (by_class && tokens.peek("CUTCLASS"));
  tokens.need("WIDTH");
  const auto width_um = tokens.value();
  std::optional<double> within, except_width, area;
  std::string side;
  bool connected = false;  // the rule is about thin wires on a wide one
  for (;;) {
    if (!within && !area && tokens.take("WITHIN")) {
      within = tokens.value();
    } else if (side.empty() && (tokens.peek("FROMABOVE") || tokens.peek("FROMBELOW"))) {
      side = tokens.name();
    } else if (!except_width && tokens.take("EXCEPTOTHERWIDTH")) {
      except_width = tokens.value();
    } else if (tokens.take("LENGTH")) {
      tokens.value();
      tokens.need("WITHIN");
      tokens.value();
      connected = true;
      break;
    } else if (tokens.take("AREA")) {
      area = tokens.value();
      if (tokens.take("WITHIN")) {
        tokens.value();
        connected = true;
      }
      break;
    } else if (tokens.take("SAMEMETALOVERLAP")) {
      rules.unchecked.insert("LEF58_MINIMUMCUT SAMEMETALOVERLAP");  // cuts beside the wide metal; those on it are checked
      break;
    } else {
      tokens.take("FULLYENCLOSED");  // a via built for wide metal has every cut inside it
      break;
    }
  }
  if (connected) {
    rules.unchecked.insert(area ? "LEF58_MINIMUMCUT AREA WITHIN" : "LEF58_MINIMUMCUT LENGTH WITHIN");
    return;
  }
  for (auto& rule : parsed) {
    rule.width = width_um;
    rule.within = within;
    rule.connection = side;
    rule.except_other_width = except_width;
    rules.minimum_cut.push_back(std::move(rule));
  }
}
Min_step parse_min_step(Property_tokens& tokens, Metal_rules& rules) {
  tokens.need("MINSTEP");
  Min_step rule;
  rule.distance = tokens.value();
  for (;;) {
    if (rule.type.empty() && (tokens.peek("INSIDECORNER") || tokens.peek("OUTSIDECORNER") || tokens.peek("STEP"))) {
      rule.type = tokens.name();
    } else if (!rule.length_sum && tokens.take("LENGTHSUM")) {
      rule.length_sum = tokens.value();
    } else if (!rule.max_edges && tokens.take("MAXEDGES")) {
      rule.max_edges = tokens.whole("an edge count");
    } else if (tokens.take("EXCEPTRECTANGLE")) {
      rule.except_rectangle = true;
    } else if (!rule.adjacent_length && !rule.adjacent_end && tokens.take("MINADJACENTLENGTH")) {
      rule.adjacent_length = tokens.value();
      if (tokens.numeric()) {
        rule.other_adjacent_length = tokens.value();
      } else if (tokens.peek("CONVEXCORNER") || tokens.peek("CONCAVECORNER")) {
        rule.adjacent_corner = tokens.name();
        if (tokens.take("EXCEPTWITHIN")) {
          tokens.value();  // a neighbour that waives the rule: keep it on
        }
      } else if (tokens.take("THREECONCAVECORNERS")) {
        if (tokens.take("CENTERWIDTH")) {
          tokens.value();
        }
        rule.adjacent_length.reset();
        rules.unchecked.insert("LEF58_MINSTEP THREECONCAVECORNERS");
      }
    } else if (!rule.between_length && tokens.take("MINBETWEENLENGTH")) {
      rule.between_length = tokens.value();
      rule.same_corners = tokens.take("EXCEPTSAMECORNERS");
    } else if (!rule.adjacent_end && tokens.take("NOADJACENTEOL")) {
      rule.adjacent_end = tokens.value();
      if (tokens.take("EXCEPTADJACENTLENGTH")) {
        rule.except_end_neighbor = tokens.value();
      } else if (tokens.take("MINADJACENTLENGTH")) {
        rule.min_end_neighbor = tokens.value();
      }
      rule.concave_ends = tokens.take("CONCAVECORNERS");
    } else if (!rule.between_end && tokens.take("NOBETWEENEOL")) {
      rule.between_end = tokens.value();
    } else if (tokens.take("CONCAVEANDCONVEX")) {
      rule.mixed_corners = true;
    } else {
      break;
    }
  }
  return rule;
}
Metal_spacing parse_plain_spacing(Property_tokens& tokens) {
  tokens.need("SPACING");
  Metal_spacing rule;
  rule.distance = tokens.value();
  if (tokens.take("WRONGDIRECTION")) {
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
  }
  return rule;
}
void parse_spacing_table(Property_tokens& tokens, Metal_rules& rules) {
  tokens.need("SPACINGTABLE");
  const bool two = tokens.take("TWOWIDTHS");
  if (!two) {
    tokens.need("PARALLELRUNLENGTH");
  }
  bool diagonal = false, wrong = false, same_mask = false;
  std::optional<double> except_end;
  int mask = 0;
  for (;;) {
    if (!two && tokens.take("DIAGONAL")) {
      diagonal = true;
    } else if (tokens.take("WRONGDIRECTION")) {
      wrong = true;
    } else if (tokens.take("SAMEMASK")) {
      same_mask = true;
    } else if (two && tokens.take("MASK")) {
      mask = tokens.positive("a mask number");
    } else if (tokens.take("EXCEPTEOL")) {
      except_end = tokens.value();
    } else if (two && tokens.take("FILLCONCAVECORNER")) {
      tokens.value();
      rules.unchecked.insert("LEF58_SPACINGTABLE TWOWIDTHS FILLCONCAVECORNER");
    } else {
      break;
    }
  }
  if (two) {
    Two_widths_spacing table;
    while (tokens.take("WIDTH")) {
      auto& row = table.rows.emplace_back(tokens.value(), 0., std::vector<double>{});
      if (tokens.take("PRL")) {
        row.prl = tokens.value(true);
      }
      while (tokens.numeric()) {
        row.spacing.push_back(tokens.value());
      }
    }
    if (table.rows.empty()) {
      tokens.fail("WIDTH");
    }
    if (std::ranges::any_of(table.rows, [&](const auto& row) { return row.spacing.size() != table.rows.size(); })
        || !std::ranges::is_sorted(table.rows, {}, &Two_widths_spacing::Row::width)) {
      throw std::invalid_argument("TWOWIDTHS needs ascending widths with one spacing per width");
    }
    table.wrong_direction = wrong;
    table.same_mask = same_mask;
    table.mask = mask;
    table.except_end = except_end;
    rules.two_widths.push_back(std::move(table));
    return;
  }
  Parallel_spacing table;
  table.wrong_direction = wrong;
  table.same_mask = same_mask;
  table.except_end = except_end;
  while (tokens.numeric()) {
    table.lengths.push_back(tokens.value(true));
  }
  while (tokens.take("WIDTH")) {
    table.widths.push_back(tokens.value());
    auto& gap = table.except_within.emplace_back();
    if (tokens.take("EXCEPTWITHIN")) {
      const double low = tokens.value(), high = tokens.value();
      if (low > high) {
        throw std::invalid_argument("reversed EXCEPTWITHIN interval");
      }
      gap = {low, high};
    }
    auto& row = table.spacing.emplace_back();
    for (size_t i = 0; i < table.lengths.size(); ++i) {
      row.push_back(tokens.value());
    }
  }
  if (table.lengths.empty() || table.widths.empty()) {
    tokens.fail(table.lengths.empty() ? "a run length" : "WIDTH");
  }
  if (!std::ranges::is_sorted(table.lengths) || !std::ranges::is_sorted(table.widths)) {
    throw std::invalid_argument("the run lengths and widths of a spacing table ascend");
  }
  if (!diagonal) {  // no metal here runs at 45 degrees
    rules.parallel.push_back(std::move(table));
  }
}
}  // namespace
std::vector<std::string> lef58_statements(const std::string& text) {
  std::vector<std::string> result;
  for (size_t at = 0; at < text.size();) {
    const auto stop = std::min(text.find(';', at), text.size() - 1);
    const auto first = text.find_first_not_of(" \t\r\n", at);
    if (first < stop || (first == stop && text[first] != ';')) {
      result.push_back(text.substr(first, stop + 1 - first));
    }
    at = stop + 1;
  }
  return result;
}
bool compile_lef58_metal_property(Metal_rules& rules, const std::string& name, const std::string& value, std::string* error) {
  using Parse = void (*)(Property_tokens&, Metal_rules&);
  static const std::map<std::string_view, Parse> parsers{
      {"LEF58_MINLENGTHWITHCUT", [](auto& t, auto& r) { r.min_length_with_cut.push_back(parse_min_length_with_cut(t)); }},
      {"LEF58_MINLENGHTWITHCUT", [](auto& t, auto& r) { r.min_length_with_cut.push_back(parse_min_length_with_cut(t)); }},
      {"LEF58_MINIMUMCUT", parse_minimum_cut},
      {"LEF58_MINSTEP", [](auto& t, auto& r) { r.min_step.push_back(parse_min_step(t, r)); }},
      {"LEF58_SPACING", [](auto& t, auto& r) { r.spacing.push_back(parse_plain_spacing(t)); }},
      {"LEF58_SPACINGTABLE", parse_spacing_table},
      {"LEF58_AREA",
       [](auto& t, auto& r) {
         t.need("AREA");
         r.area = std::max(r.area, t.value());
       }},
      {"LEF58_MINWIDTH",
       [](auto& t, auto& r) {
         t.need("MINWIDTH");
         const auto width = t.value();
         add_to(t.take("WRONGDIRECTION") ? r.wrong_way_min_width : r.min_width, width, true);
       }},
      {"LEF58_WIDTH",
       [](auto& t, auto& r) {
         t.need("WIDTH");
         const auto width = t.value();
         t.need("WRONGDIRECTION");
         add_to(r.wrong_way_width, width, true);
       }},
      {"LEF58_MAXWIDTH",
       [](auto& t, auto& r) {
         t.need("MAXWIDTH");
         const auto width = t.value();
         add_to(t.take("WRONGDIRECTION") ? r.wrong_way_max_width : r.max_width, width, false);
       }},
  };
  const auto refuse = [&](const std::string& reason) {
    if (error) {
      *error = reason;
    }
    return false;
  };
  const auto parser = parsers.find(name);
  if (parser == parsers.end()) {
    return refuse("unmodeled property");
  }
  const auto statements = lef58_statements(value);
  if (statements.empty()) {
    return refuse("empty property");
  }
  auto folded = rules;
  try {
    for (const auto& statement : statements) {
      Property_tokens tokens(statement);
      parser->second(tokens, folded);
      tokens.finish();
    }
  } catch (const std::invalid_argument& problem) {
    return refuse(problem.what());
  }
  folded.modeled_properties[name].push_back(value);
  rules = std::move(folded);
  return true;
}
void add_lef58_metal_property(Metal_rules& rules, const std::string& name, const std::string& value) {
  const auto add = [&](const std::string& text) {
    if (!compile_lef58_metal_property(rules, name, text)) {
      rules.properties[name].push_back(text);
      rules.unsupported.insert("PROPERTY " + name);
    }
  };
  const auto statements = lef58_statements(value);
  if (statements.empty() || (name != "LEF58_SPACING" && name != "LEF58_SPACINGTABLE")) {
    add(value);
    return;
  }
  for (const auto& statement : statements) {
    add(statement);
  }
}
namespace {
Track_pitch track_pitch(Property_tokens& t) {
  t.need("PITCH");
  Track_pitch out;
  out.x = out.y = t.value();
  if (t.numeric()) {
    out.y = t.value();
  }
  if (out.x <= 0 || out.y <= 0) {
    throw std::invalid_argument("invalid pitch");
  }
  if (t.take("FIRSTLASTPITCH")) {
    out.first_last = t.value();
    if (*out.first_last <= 0) {
      throw std::invalid_argument("invalid first/last pitch");
    }
  }
  t.finish();
  return out;
}
}  // namespace
Track_pitch lef58_track_pitch(const std::string& statement) {
  Property_tokens t(statement);
  return track_pitch(t);
}
bool Width_table::allows(double value, double across) const {
  if (values.empty() || (except_other && across <= *except_other + 1e-9)) {
    return true;
  }
  if (value >= values.back() - 1e-9 || std::ranges::any_of(values, [&](double v) { return std::abs(v - value) < 1e-9; })) {
    return true;
  }
  const auto minimum = std::ranges::find_if(minimums, [&](const auto& m) { return across <= m[0] + 1e-9; });
  return minimum != minimums.end() && value >= (*minimum)[1] - 1e-9;
}
void Metal_extension::reach(double radius, double across) {
  if (!std::isfinite(radius) || radius < 0 || radius > std::numeric_limits<int32_t>::max()) {
    throw std::invalid_argument("distance out of range");
  }
  query_radius = std::max(query_radius, radius);
  lateral = std::max(lateral, across);
}
namespace {
// Rules read only by name. None of them can be decided from a routed net and one neighbour, or they concern currents,
// voltages and shapes that are not known here.
const std::set<std::string_view> unchecked_properties{
    "LEF58_ACCURRENTDENSITY",
    "LEF58_COREEOLBLOCKAGE",
    "LEF58_CORNERFILLSPACING",
    "LEF58_ENCLOSURESPACING",
    "LEF58_EOLTRACK",
    "LEF58_EOLVIAKEEPOUT",
    "LEF58_FIVEWIRESEOLSPACING",
    "LEF58_FORBIDDENSPACING",
    "LEF58_GAP",
    "LEF58_JOINTCORNERSPACING",
    "LEF58_JOINTFORBIDDENSPACING",
    "LEF58_LINEENDALIGNEDWITHCUT",
    "LEF58_LINEENDGAP",
    "LEF58_LITHOMACROHALO",
    "LEF58_MAXLENGTHWITHCUT",
    "LEF58_MAXOVERLAPLENGTH",
    "LEF58_MINLENGTHPARALLEL",
    "LEF58_OPPOSITEEOLSPACING",
    "LEF58_PINCONNECTBLOCKAGE",
    "LEF58_SPANLENGTHENCLOSURESPACING",
    "LEF58_TWOWIRESFORBIDDENSPACING",
    "LEF58_VOLTAGESPACING",
    "LEF58_WRONGDIREOLKEEPOUT",
};
bool horizontal(const Layer& layer) {
  if (layer.direction != "HORIZONTAL" && layer.direction != "VERTICAL") {
    throw std::invalid_argument("needs a preferred direction");
  }
  return layer.direction == "HORIZONTAL";
}
// One statement at a time. The members of a reader append to the extension only after the whole statement is read.
struct Reader {
  Metal_extension& out;
  Layer& layer;
  const std::string& key;
  const std::string& statement;
  int64_t dbu;
  bool nearest_windows;
  Property_tokens t{statement, dbu};

  void ignore(const std::string& what) {
    whole_statement();
    out.unchecked.insert(what.empty() ? key : key + " " + what);
  }
  void fold() {
    std::string error;
    if (!compile_lef58_metal_property(layer.rules, key, statement, &error)) {
      throw std::invalid_argument(error);
    }
    out.unchecked.insert(layer.rules.unchecked.begin(), layer.rules.unchecked.end());
  }
  // Statements about one net's own notches, about three or more wires, or about shapes made after routing.
  bool other_spacing() {
    for (const char* kind : {"AREA", "NOTCHLENGTH", "NOTCHSPAN", "LAYER", "CONVEXCORNERS"}) {
      if (t.peek(kind)) {
        ignore(kind);
        return true;
      }
    }
    return false;
  }
  void spacing() {
    t.need("SPACING");
    const double distance = t.distance();
    if (t.peek(";") || t.peek("WRONGDIRECTION")) {
      fold();
      return;
    }
    if (other_spacing()) {
      return;
    }
    if (t.take("SAMEMASK")) {
      t.finish();
      out.reach(distance, distance);
      out.same_mask_spacing = std::max(out.same_mask_spacing, distance);
      return;
    }
    if (t.take("EOLPERPENDICULAR")) {
      Eol_rule rule{.width = t.distance(), .spacing = distance};
      rule.opposite_width = t.distance();
      t.finish();
      out.reach(std::max(rule.width, distance), distance);
      out.eol.push_back(rule);
      return;
    }
    if (t.numeric()) {  // SPACING <min> <max> CONVEXCORNERS
      t.value(true);
      t.need("CONVEXCORNERS");
      ignore("CONVEXCORNERS");
      return;
    }
    end_of_line(distance);
  }
  // Conditions on a cut, a third wire or the length of the wire behind the end are taken as met.
  void end_of_line(double distance) {
    t.need("ENDOFLINE");
    Eol_rule rule{.width = t.distance(), .spacing = distance};
    std::optional<double> within, wrong_spacing, wrong_within, wrong_extension;
    double at_cut = 0, at_cut_within = 0, beside = 0;
    std::set<std::string> ignored;
    for (;;) {
      if (t.take("EXACTWIDTH")) {
        rule.exact_width = true;
      } else if (t.take("WRONGDIRSPACING")) {
        wrong_spacing = t.distance();
      } else if (t.take("OPPOSITEWIDTH")) {
        rule.opposite_width = t.distance();
      } else if (!within && t.take("WITHIN")) {
        within = t.distance();
        if (t.numeric()) {
          wrong_within = t.distance();
        }
      } else if (t.take("SAMEMASK")) {
        rule.same_mask = true;
      } else if (t.take("EXCEPTEXACTWIDTH")) {
        const auto exact = t.distance();
        rule.except_exact = {exact, t.distance()};
      } else if (t.take("FILLCONCAVECORNER")) {
        t.value();
        ignored.insert("ENDOFLINE FILLCONCAVECORNER");
      } else if (t.take("WITHCUT")) {
        if (t.take("CUTCLASS")) {
          t.name();
        }
        t.take("ABOVE");
        at_cut = t.distance();
        if (t.take("ENCLOSUREEND")) {
          t.value();
          if (t.take("WITHIN")) {
            at_cut_within = t.distance();
          }
        }
      } else if (t.take("ENDPRLSPACING")) {
        const auto closer = t.distance();
        t.need("PRL");
        rule.end_projection = {closer, t.distance()};
      } else if (t.take("ENDTOEND")) {
        rule.end_to_end = t.distance();
        while (t.numeric()) {  // with one end at a cut, with both
          rule.end_to_end = std::max(*rule.end_to_end, t.distance());
        }
        if (t.take("EXTENSION")) {
          rule.extension = t.distance();
          if (t.numeric()) {
            wrong_extension = t.distance();
          }
        }
        if (t.take("OTHERENDWIDTH")) {
          rule.other_end_width = t.distance();
        }
      } else if (t.take("MAXLENGTH")) {
        rule.max_length = t.distance();
      } else if (t.take("MINLENGTH")) {
        t.value();
        t.take("TWOSIDES");
      } else if (t.take("EQUALRECTWIDTH")) {
      } else if (t.take("PARALLELEDGE")) {
        t.take("SUBTRACTEOLWIDTH");
        const auto space = t.distance();
        t.need("WITHIN");
        beside = std::max({beside, space, t.distance()});
        if (t.take("PRL")) {
          t.value(true);
        }
        if (t.take("MINLENGTH")) {
          t.value();
        }
        for (const char* condition : {"TWOEDGES", "SAMEMETAL", "NONEOLCORNERONLY", "PARALLELSAMEMASK"}) {
          t.take(condition);
        }
      } else if (t.take("ENCLOSECUT")) {
        if (!t.take("BELOW")) {
          t.take("ABOVE");
        }
        t.value();
        t.need("CUTSPACING");
        t.value();
        t.take("ALLCUTS");
      } else {
        break;
      }
    }
    for (const char* kind : {"TOCONCAVECORNER", "TONOTCHLENGTH"}) {
      if (!within && t.peek(kind)) {
        ignore(std::string("ENDOFLINE ") + kind);
        return;
      }
    }
    if (!within) {
      t.fail("WITHIN");
    }
    t.finish();
    for (const auto& what : ignored) {
      ignore(what);
    }
    rule.spacing = std::max(distance, at_cut);
    rule.within = std::max(*within, at_cut_within);
    const auto add = [&](const Eol_rule& r) {
      const auto closest = std::max({r.spacing, r.end_to_end.value_or(0), r.end_projection ? (*r.end_projection)[0] : 0.});
      out.reach(std::max({closest, r.width, r.within, 2 * r.extension, beside}), std::max({r.spacing, r.within, 2 * r.extension, beside}));
      out.eol.push_back(r);
    };
    if (!wrong_spacing && !wrong_within && !wrong_extension) {
      add(rule);
      return;
    }
    auto wrong = rule;
    wrong.spacing = std::max(wrong_spacing.value_or(distance), at_cut);
    wrong.within = std::max(wrong_within.value_or(*within), at_cut_within);
    wrong.extension = wrong_extension.value_or(rule.extension);
    // The end of a wire along the preferred direction is an edge across it.
    rule.vertical_edge = horizontal(layer);
    wrong.vertical_edge = !*rule.vertical_edge;
    add(rule);
    add(wrong);
  }
  void end_extension() {
    t.need("EOLEXTENSIONSPACING");
    Eol_extension rule{.spacing = t.distance()};
    double longest = 0;
    for (;;) {
      if (t.take("SAMEMASK")) {
        rule.same_mask = true;
      } else if (t.take("PARALLELONLY")) {
        rule.parallel_only = true;
      } else if (t.take("NONEOL")) {
        rule.except_ends = true;
      } else if (t.take("OTHERWIDTH")) {
        rule.other_width = t.distance();
      } else if (t.take("ENDOFLINE")) {
        auto& row = rule.rows.emplace_back(Eol_extension::Row{t.distance(), 0, 0});
        t.need("EXTENSION");
        row.extension = row.end_to_end = t.distance();
        if (t.take("ENDTOEND")) {
          row.end_to_end = t.distance();
        }
        longest = std::max({longest, row.extension, row.end_to_end});
      } else if (t.take("MINLENGTH")) {
        t.value();
        t.take("TWOSIDES");
      } else {
        break;
      }
    }
    if (rule.rows.empty()) {
      t.fail("ENDOFLINE");
    }
    if (!std::ranges::is_sorted(rule.rows, {}, &Eol_extension::Row::width)) {
      throw std::invalid_argument("the ENDOFLINE widths ascend");
    }
    t.finish();
    out.reach(rule.spacing + 2 * longest, rule.spacing);
    out.end_extensions.push_back(std::move(rule));
  }
  double window() { return t.distance(false, nearest_windows); }
  void keepout() {
    t.need("EOLKEEPOUT");
    double low = 0, high = t.distance();
    if (t.numeric()) {
      low = high;
      high = t.distance();
    }
    if (low >= high) {
      throw std::invalid_argument("invalid EOL width range");
    }
    std::optional<bool> vertical;
    const bool preferred = t.take("RIGHTWAYONLY");
    if (preferred || t.take("WRONGWAYONLY")) {
      vertical = preferred != horizontal(layer);
    }
    t.need("EXTENSION");
    // LEF order is backward, side, forward (not x/y or wire direction).
    const auto backward = window(), side = window(), forward = window();
    std::optional<std::array<double, 2>> except_within;
    if (t.take("EXCEPTWITHIN")) {
      const double lo = t.scaled(true), hi = t.scaled(true);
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
            exact_aligned = t.distance();
          }
        }
      }
      if (t.take("MASK")) {
        t.positive("a mask number");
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
    t.finish();
    out.reach(high + backward + side + std::max(forward, exact_aligned.value_or(0)), side);
    out.keepouts.push_back({low, high, backward, side, forward, corner_only, vertical, except_within, except_from_front, exact_aligned});
  }
  void corner_keepout() {
    t.need("CORNEREOLKEEPOUT");
    t.need("WIDTH");
    const auto width = t.distance();
    t.need("EOLSPACING");
    t.value();  // the end has no neighbour this close: take it as met
    if (t.peek("SPACING")) {
      ignore("SPACING");  // two ends and a third wire between them
      return;
    }
    t.need("EXTENSION");
    const auto backward = window(), side = window(), forward = window();
    t.finish();
    out.reach(width + backward + side + forward, side);
    out.keepouts.push_back({0, width, backward, side, forward, true});
  }
  void corner_spacing() {
    t.need("CORNERSPACING");
    if (t.peek("CONCAVECORNER")) {
      ignore("CONCAVECORNER");  // needs the merged outline of the neighbour
      return;
    }
    t.need("CONVEXCORNER");
    Corner_rule rule;
    std::optional<double> across;
    for (;;) {
      if (t.take("SAMEMASK")) {
        rule.same_mask = true;
      } else if (t.take("CORNERONLY")) {
        across = t.distance();
      } else if (t.take("CORNERTOCORNER")) {
        rule.corner_to_corner = true;
      } else if (t.take("EXCEPTEOL")) {
        rule.except_end = t.distance();
        if (t.take("EXCEPTJOGLENGTH")) {
          t.value();  // keep the rule for jogs
          t.take("EDGELENGTH");
          t.take("INCLUDELSHAPE");
        }
      } else if (t.take("EOLONLY")) {
        rule.only_ends = t.distance();
      } else if (!t.take("EXCEPTSAMENET") && !t.take("EXCEPTSAMEMETAL")) {
        break;
      }
    }
    double largest = 0;
    while (t.take("WIDTH")) {
      auto& row = rule.rows.emplace_back(Corner_rule::Row{t.scaled(), 0, 0});
      t.need("SPACING");
      row.horizontal = row.vertical = t.distance();
      if (t.numeric()) {
        row.vertical = t.distance();
      } else if (across) {
        // CORNERONLY: `spacing` along the preferred direction, `within` across it.
        (horizontal(layer) ? row.vertical : row.horizontal) = *across;
      }
      largest = std::max({largest, row.horizontal, row.vertical});
    }
    if (rule.rows.empty()) {
      t.fail("WIDTH");
    }
    if (!std::ranges::is_sorted(rule.rows, {}, &Corner_rule::Row::width)) {
      throw std::invalid_argument("the widths of a corner rule ascend");
    }
    t.finish();
    out.reach(largest, largest);
    out.corners.push_back(std::move(rule));
  }
  void spacing_table() {
    t.need("SPACINGTABLE");
    for (const char* kind : {"INFLUENCE", "JOGTOJOGSPACING", "PARALLELSPANLENGTH"}) {
      if (t.peek(kind)) {
        ignore(kind);
        return;
      }
    }
    if (!t.take("DIRECTIONALSPANLENGTH")) {
      fold();
      return;
    }
    Span_spacing table;
    for (;;) {
      if (t.take("WRONGDIRECTION")) {
        table.wrong_direction = true;
      } else if (t.take("SAMEMASK")) {
        table.same_mask = true;
      } else if (t.take("EXCEPTJOGLENGTH")) {
        t.value();  // keep the rule for jogs
        t.take("EDGELENGTH");
        t.take("INCLUDELSHAPE");
      } else if (t.take("EXCEPTEOL")) {
        table.except_end = t.distance();
      } else if (t.take("EXACTSPANLENGTHSPACING")) {
        auto& exact = table.exact.emplace_back(Span_spacing::Exact{t.distance(), 0, 0, {}});
        t.need("TO");
        exact.second = t.distance();
        if (t.take("PRL")) {
          exact.projection = t.scaled(true);
        }
        while (t.numeric()) {
          exact.distances.push_back(t.distance());
        }
      } else {
        break;
      }
    }
    horizontal(layer);
    t.need("PRL");
    double radius = 0;
    while (t.numeric()) {
      table.projections.push_back(t.scaled(true));
      radius = std::max(radius, -table.projections.back());
    }
    while (t.take("SPANLENGTH")) {
      auto& row = table.rows.emplace_back();
      row.span = t.scaled();
      for (;;) {
        if (t.take("EXACTSPACING")) {
          row.exact = t.distance();
        } else if (t.take("SPACINGTOMINSPAN")) {
          row.to_min_span = t.distance();
        } else if (t.take("EXACTSELFSPACING")) {
          row.self_exact = t.distance();
        } else if (t.take("NOEXCEPTEOL")) {
          row.except_ends = false;
        } else if (t.take("EOLSPACING")) {
          row.end_spacing = t.distance();
          radius = std::max(radius, *row.end_spacing);
        } else {
          break;
        }
      }
      for (size_t i = 0; i < table.projections.size(); ++i) {
        row.spacing.push_back(t.distance());
        radius = std::max(radius, row.spacing.back());
      }
    }
    if (table.projections.empty() || table.rows.empty()) {
      t.fail(table.projections.empty() ? "a run length" : "SPANLENGTH");
    }
    if (!std::ranges::is_sorted(table.projections) || !std::ranges::is_sorted(table.rows, {}, &Span_spacing::Row::span)) {
      throw std::invalid_argument("the run lengths and spans of a spacing table ascend");
    }
    t.finish();
    out.reach(radius, radius);
    out.spans.push_back(std::move(table));
  }
  void boundary() {
    horizontal(layer);
    if (key == "LEF58_BOUNDARYBLOCKAGE") {
      t.need("BOUNDARYBLOCKAGE");
      const auto size = t.distance();
      t.finish();
      out.boundary = std::max(out.boundary, size);
      return;
    }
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
    t.finish();
    out.end_bands.emplace_back(rule_dbu(offset, dbu), rule_dbu(offset + size, dbu));
  }
  void area() {
    // Plain AREA is normally folded at import. A quoted property can
    // also mix plain and conditional statements.
    t.need("AREA");
    Area_rule rule;
    rule.area = t.value() * dbu * dbu;
    if (!std::isfinite(rule.area)) {
      throw std::invalid_argument("invalid minimum area");
    }
    if (t.take("MASK")) {
      t.positive("a mask number");  // which mask a wire gets is not known: every area holds
    }
    if (t.peek("LAYER")) {
      ignore("LAYER");
      return;
    }
    if (t.take("EXCEPTRECTANGLE")) {
      t.finish();
      out.polygon_area = std::max(out.polygon_area, rule.area);
      return;
    }
    if (t.take("RECTWIDTH")) {
      rule.rect_width = std::floor(t.scaled() + 1e-9);
    } else if (t.take("EXCEPTMINWIDTH")) {
      rule.except_width = t.distance();
    } else {
      if (t.take("EXCEPTEDGELENGTH")) {
        rule.except_edge = t.distance();
        if (t.numeric()) {
          rule.min_edge = *rule.except_edge;
          rule.except_edge = t.distance();
          if (rule.min_edge > *rule.except_edge) {
            throw std::invalid_argument("reversed edge lengths");
          }
        }
      }
      if (t.take("EXCEPTMINSIZE")) {
        do {
          const double w = t.distance(), h = t.distance();
          rule.except_sizes.push_back({std::min(w, h), std::max(w, h)});
        } while (t.numeric());
      }
      if (t.take("EXCEPTSTEP")) {
        const double a = t.distance(), b = t.distance();
        rule.except_step = {a, b};
      }
    }
    t.finish();
    out.areas.push_back(std::move(rule));
  }
  void min_size() {
    t.need("MINSIZE");
    t.take("RECTONLY");
    std::vector<std::array<double, 2>> sizes;
    do {
      const double w = t.distance(), h = t.distance();
      sizes.push_back({std::min(w, h), std::max(w, h)});
    } while (t.numeric());
    t.finish();
    out.min_sizes.push_back(std::move(sizes));
  }
  std::vector<double> ascending(const char* what) {
    std::vector<double> values;
    while (t.numeric()) {
      const auto value = t.scaled();
      if (value <= 0 || (!values.empty() && value <= values.back())) {
        throw std::invalid_argument(std::string("unordered ") + what);
      }
      values.push_back(value);
    }
    if (values.empty()) {
      t.fail("a number");
    }
    return values;
  }
  void width_table() {
    t.need("WIDTHTABLE");
    auto values = ascending("width table");
    const bool wrong = t.take("WRONGDIRECTION");
    const bool corners = t.take("ORTHOGONAL");
    t.finish();
    if (corners) {
      ignore("ORTHOGONAL");  // the width between inside corners
    }
    auto& table = wrong ? out.wrong_way_widths : out.widths;
    if (!table.values.empty() && table.values != values) {
      throw std::invalid_argument("conflicting width tables");
    }
    table.values = std::move(values);
  }
  void span_table() {
    t.need("SPANLENGTHTABLE");
    Width_table table{.values = ascending("span table")};
    bool wrong = false, masked = false, corners = false;
    for (;;) {
      if (t.take("MASK")) {
        t.positive("a mask number");
        masked = true;
      } else if (t.take("WRONGDIRECTION")) {
        wrong = true;
      } else if (t.take("ORTHOGONAL")) {
        t.value();
        corners = true;
      } else if (t.take("EXCEPTOTHERSPAN")) {
        table.except_other = t.scaled();
      } else if (t.take("OTHERSPAN")) {
        const auto across = t.scaled();
        t.need("MINSPANLENGTH");
        table.minimums.push_back({across, t.distance()});
      } else {
        break;
      }
    }
    t.finish();
    horizontal(layer);
    if (corners) {
      ignore("ORTHOGONAL");
    }
    if (masked) {
      ignore("MASK");  // which of the tables binds depends on the mask of the wire
      return;
    }
    out.spans_allowed[wrong].push_back(std::move(table));
  }
  void right_way() {
    t.need("RIGHTWAYONGRIDONLY");
    t.take("CHECKMASK");  // compares the mask of a wire with that of its track; wires here have none
    std::optional<double> wide;
    if (t.take("EXCEPTWIDTH")) {
      wide = t.scaled();
    }
    t.finish();
    out.right_way = out.explicit_tracks = true;
    out.off_grid_width = wide;
  }
  void rect_only() {
    t.need("RECTONLY");
    // Every exemption is left unused: metal stays rectangular on the whole layer.
    t.take("EXCEPTNONCOREPINS");
    if (t.take("EXCEPTRIGHTWAYWIDTH")) {
      t.value();
    }
    t.take("PARTIALTRACKS");
    t.finish();
  }
  // The importer gives the layer these distances. Only the tracks of the design follow its rows, so the oracle never replaces
  // them with a uniform grid.
  void pitch() { out.explicit_tracks |= track_pitch(t).first_last.has_value(); }
  void manufacturing_grid() {
    t.need("MANUFACTURINGGRID");
    const auto grid = rounded_dbu(t.scaled(), 1e-6);
    t.finish();
    if (!grid || *grid <= 0) {
      throw std::invalid_argument("unrepresentable manufacturing grid");
    }
    out.grid = std::max(out.grid, double(*grid));
  }
  void protrusion() {
    t.need("PROTRUSIONWIDTH");
    const auto width = t.value();
    if (t.take("LENGTH")) {
      t.value();
      t.need("WIDTH");
      t.value();
      t.finish();
      if (layer.width >= width - 1e-12) {
        return;  // a wire of the default width is no narrow protrusion
      }
    }
    ignore("");
  }
  void type() {
    t.need("TYPE");
    t.name();
    t.finish();
  }
  // The default width of the layer again, or the one of wires against its direction.
  void width() {
    t.need("WIDTH");
    const auto width = t.value();
    if (!t.peek(";")) {
      fold();
      return;
    }
    t.finish();
    if (std::abs(width - layer.width) > 1e-9) {
      throw std::invalid_argument("differs from the WIDTH of the layer");
    }
  }
  // Fill shapes and diagonal wires are not made here.
  void without_effect() { whole_statement(); }
  void whole_statement() const {
    if (!statement.ends_with(';')) {
      throw std::invalid_argument("expected ; at the end");
    }
  }
};
}  // namespace
void Metal_extension::read(Layer& layer, int64_t dbu, bool nearest_windows) {
  static const std::map<std::string_view, void (Reader::*)()> readers{
      {            "LEF58_SPACING",            &Reader::spacing},
      {       "LEF58_SPACINGTABLE",      &Reader::spacing_table},
      {"LEF58_EOLEXTENSIONSPACING",      &Reader::end_extension},
      {         "LEF58_EOLKEEPOUT",            &Reader::keepout},
      {   "LEF58_CORNEREOLKEEPOUT",     &Reader::corner_keepout},
      {      "LEF58_CORNERSPACING",     &Reader::corner_spacing},
      {   "LEF58_BOUNDARYBLOCKAGE",           &Reader::boundary},
      {"LEF58_BOUNDARYEOLBLOCKAGE",           &Reader::boundary},
      {"LEF58_BOUNDARYOLDBLOCKAGE",           &Reader::boundary},
      {               "LEF58_AREA",               &Reader::area},
      {            "LEF58_MINSIZE",           &Reader::min_size},
      {         "LEF58_WIDTHTABLE",        &Reader::width_table},
      {    "LEF58_SPANLENGTHTABLE",         &Reader::span_table},
      { "LEF58_RIGHTWAYONGRIDONLY",          &Reader::right_way},
      {           "LEF58_RECTONLY",          &Reader::rect_only},
      {              "LEF58_PITCH",              &Reader::pitch},
      {  "LEF58_MANUFACTURINGGRID", &Reader::manufacturing_grid},
      {    "LEF58_PROTRUSIONWIDTH",         &Reader::protrusion},
      {               "LEF58_TYPE",               &Reader::type},
      {              "LEF58_WIDTH",              &Reader::width},
      {  "LEF58_FILLTOFILLSPACING",     &Reader::without_effect},
      {      "LEF58_MAXDIAGLENGTH",     &Reader::without_effect},
  };
  auto& rules = layer.rules;
  unchecked = rules.unchecked;
  const auto problem = [&](const std::string& what) {
    if (!error.contains(what)) {
      error += (error.empty() ? "" : "; ") + what;
    }
  };
  // Folding a statement replaces the rules, so walk a copy of the texts.
  const auto properties = rules.properties;
  for (const auto& [key, texts] : properties) {
    bool understood = true;
    const auto refuse = [&](const std::string& what) {
      problem(key + ": " + what);
      understood = false;
    };
    const auto reader = readers.find(key);
    const auto read_one = [&](const std::string& statement) {
      Reader one{*this, layer, key, statement, dbu, nearest_windows};
      if (reader != readers.end()) {
        (one.*reader->second)();
      } else if (unchecked_properties.contains(key)) {
        one.ignore("");
      } else if (key == "LEF58_ENCLOSUREWITHEOL") {
        // Validate all statements together. Only a via has a cut to enclose.
        compiled_enclosure_with_eol(rules, dbu);
      } else {
        one.fold();
      }
    };
    size_t count = 0;
    for (const auto& text : texts) {
      const auto statements = lef58_statements(text);
      if (statements.empty()) {
        refuse("empty property");
      }
      for (const auto& statement : statements) {
        ++count;
        try {
          read_one(statement);
        } catch (const std::exception& e) {
          refuse(e.what());
        }
      }
    }
    if (count == 0) {
      refuse("empty property");
    }
    if (understood) {
      rules.unsupported.erase("PROPERTY " + key);
      rules.properties.erase(key);
    }
  }
  for (const auto& flag : rules.unsupported) {
    if (!flag.starts_with("PROPERTY ") || !rules.properties.contains(flag.substr(9))) {
      problem("unsupported metal rule: " + flag);
    }
  }
  std::ranges::sort(end_bands);
  if (!areas.empty() && std::isfinite(rules.area) && rules.area >= 0) {
    // A matching RECTWIDTH replaces even the classic minimum. Evaluate
    // both in one place, leaving the imported technology untouched.
    areas.push_back({.area = rules.area * dbu * dbu});
    rules.area = 0;
  }
  if (!spans.empty() && rules.spacing.empty() && rules.parallel.empty() && rules.two_widths.empty()) {
    rules.spacing.push_back({});  // the span tables are the spacing of this layer
  }
}
}  // namespace livehd::physical
