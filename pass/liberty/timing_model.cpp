// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "timing_model.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "liberty_expression.hpp"
#include "liberty_memo.hpp"
#include "nldm.hpp"
#include "scanner.hpp"
#include "units.hpp"

namespace livehd::liberty::timing {
namespace {
struct Unsupported : std::invalid_argument {
  using std::invalid_argument::invalid_argument;
};
struct Token {
  std::string text;
  bool quoted = false;
};
class Lexer {
  std::string_view text;
  size_t position = 0;

public:
  explicit Lexer(std::string_view source) : text(source) {}
  size_t offset() const { return position; }
  Token next() {
    while (position < text.size()) {
      const auto c = text[position];
      if (std::isspace(static_cast<unsigned char>(c)) || (c == '\\' && position + 1 < text.size() && text[position + 1] == '\n')) {
        ++position;
      } else if (text.substr(position, 2) == "//") {
        const auto end = text.find('\n', position + 2);
        position = end == text.npos ? text.size() : end;
      } else if (text.substr(position, 2) == "/*") {
        const auto end = text.find("*/", position + 2);
        if (end == text.npos) {
          throw std::invalid_argument("unterminated Liberty comment");
        }
        position = end + 2;
      } else {
        break;
      }
    }
    if (position == text.size()) {
      return {};
    }
    const auto begin = position++;
    const char c = text[begin];
    if (c == '"') {
      const auto end = quoted_end(text, begin);
      if (end == text.npos) {
        throw std::invalid_argument("unterminated Liberty string");
      }
      const auto payload = text.substr(position, end - position);
      position = end + 1;
      if (payload.find('\\') == payload.npos) {
        return {std::string(payload), true};
      }
      std::string value;
      for (size_t i = 0; i < payload.size(); ++i) {
        const bool escape = payload[i] == '\\';
        const char ch = payload[i + escape];
        i += escape;
        if (!escape || ch != '\n') {
          value.push_back(ch);
        }
      }
      return {std::move(value), true};
    }
    if (std::string_view("{}():;,").find(c) != std::string_view::npos) {
      return {std::string(1, c)};
    }
    while (position < text.size() && !std::isspace(static_cast<unsigned char>(text[position]))
           && std::string_view("{}():;,\"").find(text[position]) == std::string_view::npos) {
      if (text.substr(position, 2) == "/*" || text.substr(position, 2) == "//") {
        break;
      }
      ++position;
    }
    return {std::string(text.substr(begin, position - begin))};
  }
};
struct Group {
  std::string kind;
  std::vector<std::string> arguments;
  std::map<std::string, std::vector<std::string>> attributes;
  std::vector<Group> groups;
};
class Parser {
  Lexer lexer;
  Token token;
  void advance() { token = lexer.next(); }
  bool is(std::string_view value) const { return !token.quoted && token.text == value; }
  void require(std::string_view value) {
    if (!is(value)) {
      throw std::invalid_argument("Liberty expected '" + std::string(value) + "', got '" + token.text + "'");
    }
    advance();
  }
  std::vector<std::string> arguments() {
    require("(");
    std::vector<std::string> result;
    std::string value;
    int depth = 0;
    while (!token.text.empty() || token.quoted) {
      if (depth == 0 && (is(",") || is(")"))) {
        if (!value.empty()) {
          result.push_back(std::move(value));
        }
        value.clear();
        if (is(")")) {
          advance();
          return result;
        }
        advance();
        continue;
      }
      if (is("(")) {
        ++depth;
      }
      if (is(")")) {
        --depth;
      }
      if (!value.empty()) {
        value += ' ';
      }
      value += token.text;
      advance();
    }
    throw std::invalid_argument("unterminated Liberty argument list");
  }
  void body(Group& owner, bool nested) {
    while (!token.text.empty() || token.quoted) {
      if (is("}")) {
        if (!nested) {
          throw std::invalid_argument("unexpected Liberty closing brace");
        }
        advance();
        return;
      }
      if (is(";")) {
        advance();
        continue;
      }
      if (!token.quoted && std::string_view("{():,").find(token.text) != std::string_view::npos) {
        throw std::invalid_argument("invalid Liberty attribute/group name: " + token.text);
      }
      auto key = std::move(token.text);
      advance();
      if (is(":")) {
        advance();
        // Liberty simple attributes have one scalar/string value. Several libraries omit its trailing semicolon (notably
        // area). Do not consume the following group while looking for that semicolon.
        if ((!token.quoted && token.text.empty()) || is("}") || is("{") || is(";")) {
          throw std::invalid_argument("missing Liberty attribute value: " + key);
        }
        std::string value = std::move(token.text);
        advance();
        if (voltage_level_attribute(owner.kind, key)) {
          // The shared expression reader validated the formula. Keep its rails symbolic.
          while (!token.text.empty() && !is(";") && !is("}")) {
            auto ahead = lexer;
            if (ahead.next().text == ":") {
              break;  // next attribute without a semicolon
            }
            value += ' ';
            value += token.text;
            advance();
          }
        }
        owner.attributes[std::move(key)] = {std::move(value)};
        if (is(";")) {
          advance();
        }
      } else if (is("(")) {
        auto args = arguments();
        if (is("{")) {
          advance();
          Group child{std::move(key), std::move(args)};
          body(child, true);
          owner.groups.push_back(std::move(child));
        } else {
          owner.attributes[std::move(key)] = std::move(args);
          if (is(";")) {
            advance();
          }
        }
      } else {
        throw std::invalid_argument("Liberty attribute/group has no ':' or '(': " + key);
      }
    }
    if (nested) {
      throw std::invalid_argument("unterminated Liberty group: " + owner.kind);
    }
  }

public:
  explicit Parser(std::string_view source) : lexer(source) { advance(); }
  Group parse() {
    Group root;
    try {
      body(root, false);
    } catch (const std::invalid_argument& error) {
      throw std::invalid_argument(std::string(error.what()) + " near byte " + std::to_string(lexer.offset()));
    }
    return root;
  }
};
std::string attr(const Group& group, const std::string& key, std::string fallback = {}) {
  const auto it = group.attributes.find(key);
  return it == group.attributes.end() || it->second.empty() ? fallback : it->second.front();
}
double numeric(std::string_view text) {
  if (text.starts_with('+')) {
    text.remove_prefix(1);
  }
  double value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(value)) {
    throw std::invalid_argument("invalid Liberty number: " + std::string(text));
  }
  return value;
}
std::optional<double> number(const Group& group, const std::string& key, double scale = 1) {
  if (!group.attributes.contains(key)) {
    return {};
  }
  const auto value = numeric(attr(group, key)) * scale;
  if (!std::isfinite(value)) {
    throw std::invalid_argument("Liberty unit conversion overflow: " + key);
  }
  return value;
}
// The separators of a number list: commas and the classic-locale white space a stream read splits words at.
bool number_separator(char c) { return c == ',' || c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r'; }
std::vector<double> numbers(const std::vector<std::string>& arguments) {
  std::vector<double> result;
  for (const auto& argument : arguments) {
    const std::string_view text(argument);
    for (size_t at = 0; at < text.size();) {
      if (number_separator(text[at])) {
        ++at;
        continue;
      }
      auto end = at + 1;
      while (end < text.size() && !number_separator(text[end])) {
        ++end;
      }
      result.push_back(numeric(text.substr(at, end - at)));
      at = end;
    }
  }
  return result;
}
std::string group_name(const Group& group) {
  if (group.arguments.size() != 1 || group.arguments.front().empty()) {
    throw std::invalid_argument("Liberty group requires one name: " + group.kind);
  }
  return group.arguments.front();
}
double time_scale(const Group& group) {
  const auto unit = attr(group, "time_unit", "1ns");
  if (const auto scale = time_unit_ps(unit)) {
    return *scale;
  }
  throw std::invalid_argument("invalid Liberty time_unit: " + unit);
}
double cap_scale(const Group& group) {
  const auto entry = group.attributes.find("capacitive_load_unit");
  if (entry == group.attributes.end()) {
    return 1000;
  }
  const auto& args = entry->second;
  if (args.size() == 2) {
    if (const auto scale = capacitance_unit_ff(numeric(args[0]), args[1])) {
      return *scale;
    }
  }
  throw std::invalid_argument("invalid capacitive_load_unit");
}
Variable variable(const std::string& name) {
  if (name.empty()) {
    return Variable::none;
  }
  if (name == "input_net_transition" || name == "input_transition_time") {
    return Variable::input_slew;
  }
  if (name == "total_output_net_capacitance") {
    return Variable::output_load;
  }
  if (name == "related_pin_transition") {
    return Variable::related_slew;
  }
  if (name == "constrained_pin_transition") {
    return Variable::constrained_slew;
  }
  throw Unsupported("unsupported NLDM axis variable: " + name);
}
struct Units {
  double time = 1000, cap = 1000;
  std::map<std::string, const Group*> templates, types;
};
Table table(const Group& group, const Units& units) {
  const auto name = group_name(group);
  const auto found = units.templates.find(name);
  if (found == units.templates.end() && name != "scalar") {
    throw Unsupported("missing NLDM template: " + name);
  }
  const Group empty;
  const auto& model = found == units.templates.end() ? empty : *found->second;
  if (model.attributes.contains("variable_3") || group.attributes.contains("index_3")) {
    throw Unsupported("three-dimensional NLDM tables are unsupported");
  }
  Table result;
  const auto axis = [&](const char* v, const char* indices, Variable& kind, std::vector<double>& coordinates) {
    kind = variable(attr(model, v));
    const auto& source = group.attributes.contains(indices) ? group : model;
    if (const auto it = source.attributes.find(indices); it != source.attributes.end()) {
      coordinates = numbers(it->second);
    }
    const double scale = kind == Variable::output_load ? units.cap : units.time;
    for (auto& coordinate : coordinates) {
      coordinate *= scale;
    }
  };
  axis("variable_1", "index_1", result.x_variable, result.x);
  axis("variable_2", "index_2", result.y_variable, result.y);
  const auto values = group.attributes.find("values");
  if (values == group.attributes.end()) {
    throw std::invalid_argument("NLDM table has no values");
  }
  result.values = numbers(values->second);
  for (auto& value : result.values) {
    value *= units.time;
  }
  result.validate();
  return result;
}
Thresholds thresholds(const Group& library) {
  Thresholds result;
  for (size_t i = 0; i < 2; ++i) {
    const std::string transition = i == 0 ? "rise" : "fall";
    result.input[i] = number(library, "input_threshold_pct_" + transition, .01).value_or(.5);
    result.output[i] = number(library, "output_threshold_pct_" + transition, .01).value_or(.5);
    result.lower[i] = number(library, "slew_lower_threshold_pct_" + transition, .01).value_or(.2);
    result.upper[i] = number(library, "slew_upper_threshold_pct_" + transition, .01).value_or(.8);
  }
  result.slew_derate = number(library, "slew_derate_from_library").value_or(1);
  result.validate();
  return result;
}
Arc arc(const Group& group, const Units& units) {
  Arc result;
  result.related_pin = attr(group, "related_pin", attr(group, "related_bus_pins"));
  result.type = attr(group, "timing_type", "combinational");
  result.when = attr(group, "when");
  const auto sense = attr(group, "timing_sense");
  if (sense == "positive_unate") {
    result.sense = Sense::positive;
  } else if (sense == "negative_unate") {
    result.sense = Sense::negative;
  } else if (sense == "non_unate") {
    result.sense = Sense::non_unate;
  }
  for (const auto& child : group.groups) {
    std::optional<Table>* target = nullptr;
    if (child.kind == "cell_rise") {
      target = &result.delay[0];
    } else if (child.kind == "cell_fall") {
      target = &result.delay[1];
    } else if (child.kind == "rise_transition") {
      target = &result.slew[0];
    } else if (child.kind == "fall_transition") {
      target = &result.slew[1];
    } else if (child.kind == "rise_constraint") {
      target = &result.constraint[0];
    } else if (child.kind == "fall_constraint") {
      target = &result.constraint[1];
    }
    if (!target) {
      continue;
    }
    if (*target) {
      throw std::invalid_argument("duplicate NLDM table: " + child.kind);
    }
    try {
      *target = table(child, units);
    } catch (const Unsupported& error) {
      result.unsupported.push_back(child.kind + ": " + error.what());
    }
  }
  return result;
}
// The multi-bit ports of one cell, by name: a bundle's members in `members` order, a bus's bits from bit_from to
// bit_to. Such a name is no pin. In an expression it stands for the member at the same POSITION as the pin that states
// it (OpenSTA's bitSubExpr: `bundle (Q) { function : "IQ & EN"; }` with EN a bundle is Q0 = IQ & EN0, ...).
using Wide = std::map<std::string, std::vector<std::string>, std::less<>>;
struct Scope {
  const Wide* wide = nullptr;
  std::optional<size_t> position;  // of this pin in its own bus or bundle
  size_t width = 1;                // of that bus or bundle
};
bool name_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }
// `expr` (function, when) as it reads at one pin. `A[3]` already names its bit; a name of another width stays as
// written (and then matches no pin, as before).
std::string at_position(std::string_view expr, const Scope& scope) {
  if (!scope.wide || scope.wide->empty()) {
    return std::string(expr);
  }
  std::string out;
  for (size_t i = 0; i < expr.size();) {
    if (!name_char(expr[i])) {
      out.push_back(expr[i++]);
      continue;
    }
    size_t end = i;
    while (end < expr.size() && name_char(expr[end])) {
      ++end;
    }
    const auto word = expr.substr(i, end - i);
    const auto found = end < expr.size() && expr[end] == '[' ? scope.wide->end() : scope.wide->find(word);
    if (found == scope.wide->end()) {
      out.append(word);
    } else if (found->second.size() == 1) {
      out.append(found->second.front());
    } else if (scope.position && *scope.position < found->second.size()) {
      out.append(found->second[*scope.position]);
    } else {
      out.append(word);
    }
    i = end;
  }
  return out;
}
// The pins one timing group relates to. `related_pin` pairs a multi-bit name with its member at this pin's position
// when the widths agree; seen from a scalar pin or another width, and always for `related_bus_pins`, it is every
// member (each may launch the arc).
std::vector<std::string> related_pins(const Group& timing, const Scope& scope) {
  std::vector<std::string> result;
  for (const bool every : {false, true}) {
    std::istringstream names(attr(timing, every ? "related_bus_pins" : "related_pin"));
    std::string name;
    while (names >> name) {
      const auto found = scope.wide ? scope.wide->find(name) : Wide::const_iterator{};
      if (!scope.wide || found == scope.wide->end()) {
        result.push_back(name);
      } else if (found->second.size() == 1) {
        result.push_back(found->second.front());
      } else if (!every && scope.position && found->second.size() == scope.width) {
        result.push_back(found->second[*scope.position]);
      } else {
        result.insert(result.end(), found->second.begin(), found->second.end());
      }
    }
  }
  return result;
}
Pin pin(const Group& group, const Group& library, const Units& units, const Scope& scope = {}) {
  Pin result;
  result.name = group_name(group);
  result.direction = attr(group, "direction");
  result.function = at_position(attr(group, "function"), scope);
  result.gate_clock = attr(group, "clock_gate_clock_pin") == "true";
  result.gate_enable = attr(group, "clock_gate_enable_pin") == "true";
  result.gate_test = attr(group, "clock_gate_test_pin") == "true";
  result.gate_output = attr(group, "clock_gate_out_pin") == "true";
  result.clock = attr(group, "clock") == "true" || result.gate_clock;
  result.state_function = at_position(attr(group, "state_function"), scope);
  result.three_state_function = at_position(attr(group, "three_state"), scope);
  result.three_state = group.attributes.contains("three_state");
  const auto common = number(group, "capacitance", units.cap);
  const auto fallback = number(library, "default_" + result.direction + "_pin_cap", units.cap);
  for (size_t i = 0; i < 2; ++i) {
    const auto range_key = i == 0 ? "rise_capacitance_range" : "fall_capacitance_range";
    if (const auto range = group.attributes.find(range_key); range != group.attributes.end()) {
      const auto values = numbers(range->second);
      if (values.size() != 2 || values[0] < 0 || values[1] < values[0] || !std::isfinite(values[1] * units.cap)) {
        throw std::invalid_argument("invalid Liberty pin capacitance range: " + result.name);
      }
      result.capacitance_range_ff[i] = {values[0] * units.cap, values[1] * units.cap};
    }
    result.capacitance_ff[i] = number(group, i == 0 ? "rise_capacitance" : "fall_capacitance", units.cap);
    if (!result.capacitance_ff[i]) {
      result.capacitance_ff[i] = common ? common : fallback;
    }
    if (result.capacitance_ff[i] && *result.capacitance_ff[i] < 0) {
      throw std::invalid_argument("negative Liberty pin capacitance");
    }
  }
  result.max_capacitance_ff = number(group, "max_capacitance", units.cap);
  result.max_transition_ps = number(group, "max_transition", units.time);
  result.min_pulse_ps = {number(group, "min_pulse_width_high", units.time), number(group, "min_pulse_width_low", units.time)};
  if (!result.max_transition_ps) {
    result.max_transition_ps = number(library, "default_max_transition", units.time);
  }
  if ((result.max_capacitance_ff && *result.max_capacitance_ff < 0) || (result.max_transition_ps && *result.max_transition_ps < 0)) {
    throw std::invalid_argument("negative Liberty electrical limit");
  }
  for (const auto& child : group.groups) {
    if (child.kind == "timing") {
      auto model = arc(child, units);
      model.when = at_position(model.when, scope);
      const auto related = related_pins(child, scope);
      for (const auto& name : related) {
        auto copy = model;
        copy.related_pin = name;
        result.arcs.push_back(std::move(copy));
      }
      if (related.empty()) {
        result.arcs.push_back(std::move(model));
      }
    }
  }
  return result;
}
// The names of a group head: `pin (A, B)` is two pins. A bus range reaches the parser as `Q[7 : 4]` (the colon is a
// token of its own), so the blanks go.
std::vector<std::string> head_names(const Group& group) {
  std::vector<std::string> result;
  for (auto name : group.arguments) {
    std::erase_if(name, [](unsigned char c) { return std::isspace(c); });
    if (!name.empty()) {
      result.push_back(std::move(name));
    }
  }
  if (result.empty()) {
    throw std::invalid_argument("Liberty group requires a name: " + group.kind);
  }
  return result;
}
// The names of a complex attribute: `members (A, B)`, or one quoted list `members ("A, B")`.
std::vector<std::string> name_list(const Group& group, const std::string& key) {
  std::vector<std::string> result;
  if (const auto found = group.attributes.find(key); found != group.attributes.end()) {
    for (auto argument : found->second) {
      std::replace(argument.begin(), argument.end(), ',', ' ');
      std::istringstream input(argument);
      std::string name;
      while (input >> name) {
        result.push_back(name);
      }
    }
  }
  return result;
}
// The pin group of ONE member of a bus or bundle (or one name of a several-name pin group): the parent's attributes
// and groups, overridden by the member's own. A member timing group replaces the parent's for the same arc.
Group inherit(const Group& parent, const Group* member, const std::string& name) {
  Group inherited = parent;
  inherited.kind = "pin";
  inherited.arguments = {name};
  inherited.attributes.erase("members");
  std::erase_if(inherited.groups, [](const auto& g) { return g.kind == "pin"; });
  if (member == nullptr) {
    return inherited;
  }
  for (const auto& [key, attribute] : member->attributes) {
    inherited.attributes[key] = attribute;
  }
  for (const auto& local : member->groups) {
    if (local.kind == "timing") {
      std::erase_if(inherited.groups, [&](const auto& g) {
        return g.kind == "timing" && attr(g, "related_pin") == attr(local, "related_pin")
               && attr(g, "timing_type", "combinational") == attr(local, "timing_type", "combinational") && attr(g, "when") == attr(local, "when");
      });
    }
    inherited.groups.push_back(local);
  }
  return inherited;
}
// Whether a bus reads differently at each of its bits: it names another multi-bit port in its function or in a timing
// group (bit i of this bus pairs with member i of that one).
bool position_dependent(const Group& bus, const Wide& wide) {
  const auto names_wide = [&](const std::string& text) {
    for (size_t i = 0; i < text.size();) {
      if (!name_char(text[i])) {
        ++i;
        continue;
      }
      size_t end = i;
      while (end < text.size() && name_char(text[end])) {
        ++end;
      }
      if (const auto found = wide.find(std::string_view(text).substr(i, end - i)); found != wide.end() && found->second.size() > 1) {
        return true;
      }
      i = end;
    }
    return false;
  };
  if (names_wide(attr(bus, "function"))) {
    return true;
  }
  return std::ranges::any_of(bus.groups,
                             [&](const auto& g) { return g.kind == "timing" && (names_wide(attr(g, "related_pin")) || names_wide(attr(g, "when"))); });
}
std::pair<int, int> bus_range(const Group& group, const Units& units) {
  const auto type = units.types.find(attr(group, "bus_type"));
  if (type == units.types.end()) {
    throw std::invalid_argument("missing bus type: " + attr(group, "bus_type"));
  }
  const auto& model = *type->second;
  const auto width = number(model, "bit_width").value_or(0);
  const auto from = number(model, "bit_from").value_or(width - 1), to = number(model, "bit_to").value_or(0);
  if (width < 1 || width > 100000 || from != std::floor(from) || to != std::floor(to) || std::abs(from - to) + 1 != width || from < 0 || to < 0
      || from > 1000000 || to > 1000000) {
    throw std::invalid_argument("invalid Liberty bus range");
  }
  return {static_cast<int>(from), static_cast<int>(to)};
}
double coordinate(Variable kind, const Query& query) {
  switch (kind) {
    case Variable::none            : return 0;
    case Variable::input_slew      : return query.input_slew_ps;
    case Variable::output_load     : return query.output_load_ff;
    case Variable::related_slew    : return query.related_slew_ps;
    case Variable::constrained_slew: return query.constrained_slew_ps;
  }
  throw std::invalid_argument("invalid NLDM variable");
}
}  // namespace

void Table::validate() const {
  const auto axis = [](Variable kind, const std::vector<double>& data) {
    if ((kind == Variable::none) != data.empty()) {
      throw std::invalid_argument("NLDM axis has missing variable or indices");
    }
    for (size_t i = 0; i < data.size(); ++i) {
      if (!std::isfinite(data[i]) || data[i] < 0 || (i && data[i] <= data[i - 1])) {
        throw std::invalid_argument("NLDM indices must be finite, nonnegative and strictly increasing");
      }
    }
  };
  axis(x_variable, x);
  axis(y_variable, y);
  if (x_variable == Variable::none && y_variable != Variable::none) {
    throw std::invalid_argument("NLDM variable_2 without variable_1");
  }
  if (x_variable != Variable::none && x_variable == y_variable) {
    throw std::invalid_argument("duplicate NLDM axis variable");
  }
  if (values.size() != std::max<size_t>(1, x.size()) * std::max<size_t>(1, y.size())) {
    throw std::invalid_argument("NLDM value count does not match table axes");
  }
  for (auto value : values) {
    if (!std::isfinite(value)) {
      throw std::invalid_argument("nonfinite NLDM value");
    }
  }
}
double Table::lookup(const Query& query) const {
  const auto nx = std::max<size_t>(1, x.size()), ny = std::max<size_t>(1, y.size());
  if (values.size() != nx * ny) {
    throw std::invalid_argument("invalid NLDM table dimensions");
  }
  const auto xv = coordinate(x_variable, query);
  const auto yv = coordinate(y_variable, query);
  if (!std::isfinite(xv) || !std::isfinite(yv) || xv < 0 || yv < 0) {
    throw std::invalid_argument("NLDM query must be finite and nonnegative");
  }
  return nldm_interpolate<double>(x, y, values, xv, yv);
}
Table Table::output_load_slice(const Query& fixed) const {
  Table result;
  if (x_variable == Variable::output_load) {
    result.x = x;
  } else if (y_variable == Variable::output_load) {
    result.x = y;
  } else {
    result.values = {lookup(fixed)};
    return result;
  }
  result.x_variable = Variable::output_load;
  auto query = fixed;
  for (double cap : result.x) {
    query.output_load_ff = cap;
    result.values.push_back(lookup(query));
  }
  return result;
}
void Thresholds::validate() const {
  if (!std::isfinite(slew_derate) || slew_derate <= 0) {
    throw std::invalid_argument("invalid Liberty slew derate");
  }
  for (size_t i = 0; i < 2; ++i) {
    for (auto value : {input[i], output[i], lower[i], upper[i]}) {
      if (!std::isfinite(value) || value < 0 || value > 1) {
        throw std::invalid_argument("invalid Liberty threshold");
      }
    }
    if (lower[i] >= upper[i]) {
      throw std::invalid_argument("invalid Liberty slew threshold range");
    }
  }
}
namespace {
Clock_structure clock_structure(const Group& cell) {
  Clock_structure result;
  result.gate_style = attr(cell, "clock_gating_integrated_cell");
  result.dont_use = attr(cell, "dont_use") == "true";
  for (const auto& group : cell.groups) {
    if (group.kind == "ff" || group.kind == "ff_bank" || group.kind == "latch" || group.kind == "latch_bank") {
      for (const auto key : {"clocked_on", "clocked_on_also", "enable", "enable_also"}) {
        if (auto expr = attr(group, key); !expr.empty()) {
          result.state_clocks.push_back(std::move(expr));
        }
      }
    }
    if (group.kind != "pin" || result.gate_style.empty()) {
      continue;
    }
    const auto name = group_name(group);
    if (attr(group, "clock_gate_enable_pin") == "true") {
      result.gate_enables.push_back(name);
    }
    if (attr(group, "clock_gate_test_pin") == "true") {
      result.gate_tests.push_back(name);
    }
    if (attr(group, "clock_gate_out_pin") == "true") {
      result.gate_outputs.push_back(name);
    }
  }
  return result;
}
Library parse_library(std::string_view text, Clock_structures* clocks) {
  const auto resolved = Liberty_expressions{}.rewrite(text);
  const auto syntax = Parser(resolved ? std::string_view{*resolved} : text).parse();
  Library result;
  bool first = true;
  for (const auto& library : syntax.groups) {
    if (library.kind != "library") {
      throw std::invalid_argument("top-level Liberty group is not a library");
    }
    const auto library_name = group_name(library);
    Units units{time_scale(library), cap_scale(library)};
    const auto levels = thresholds(library);
    if (first) {
      result.default_thresholds = levels;
      result.time_unit_ps = units.time;
      result.capacitance_unit_ff = units.cap;
      first = false;
    }
    for (const auto& group : library.groups) {
      if (group.kind == "lu_table_template") {
        if (!units.templates.emplace(group_name(group), &group).second) {
          throw std::invalid_argument("duplicate NLDM template");
        }
      } else if (group.kind == "type") {
        if (!units.types.emplace(group_name(group), &group).second) {
          throw std::invalid_argument("duplicate Liberty bus type");
        }
      }
    }
    for (const auto& group : library.groups) {
      if (group.kind != "cell") {
        continue;
      }
      Cell cell;
      cell.name = group_name(group);
      cell.library = library_name;
      cell.thresholds = levels;
      cell.area = number(group, "area").value_or(0);
      cell.sequential = cell.memory = attr(group, "is_memory_cell") == "true";
      auto clock_desc = clock_structure(group);
      cell.gate_style = clock_desc.gate_style;
      cell.clock_gate = !cell.gate_style.empty();
      cell.state_clocks = clock_desc.state_clocks;
      if (clocks) {
        const auto [it, inserted] = clocks->try_emplace(cell.name, std::move(clock_desc));
        if (!inserted && it->second != clock_desc) {
          throw std::invalid_argument("conflicting clock structures for Liberty cell " + cell.name);
        }
      }
      if (attr(library, "delay_model", "table_lookup") != "table_lookup") {
        cell.unsupported.push_back("library delay_model is not table_lookup");
      }
      auto local_units = units;
      for (const auto& child : group.groups) {
        if (child.kind == "ff" || child.kind == "ff_bank" || child.kind == "latch" || child.kind == "latch_bank" || child.kind == "statetable") {
          cell.state_groups.push_back({child.kind, child.arguments, child.attributes});
        }
        if (child.kind == "ff" || child.kind == "ff_bank") {
          cell.sequential = true;
          if (child.kind == "ff" && child.arguments.size() == 2 && attr(child, "clear").empty() && attr(child, "preset").empty()
              && attr(child, "clocked_on_also").empty()) {
            cell.storage_data = attr(child, "next_state");
            cell.storage_clock = attr(child, "clocked_on");
            cell.storage_state = child.arguments.front();
            cell.storage_state_inv = child.arguments.back();
          }
        }
        if (child.kind == "latch" || child.kind == "latch_bank") {
          cell.sequential = cell.latch = true;
          if (child.kind == "latch" && child.arguments.size() == 2 && attr(child, "clear").empty() && attr(child, "preset").empty()
              && attr(child, "enable_also").empty()) {
            cell.storage_data = attr(child, "data_in");
            cell.storage_clock = attr(child, "enable");
            cell.storage_state = child.arguments.front();
            cell.storage_state_inv = child.arguments.back();
          }
        }
        if (child.kind == "memory") {
          cell.sequential = cell.memory = true;
        }
        if (child.kind == "type") {
          local_units.types[group_name(child)] = &child;
        }
      }
      // The multi-bit names first: an expression may name one that is declared after its user.
      Wide wide;
      for (const auto& child : group.groups) {
        if (child.kind == "bundle" && child.arguments.size() == 1) {
          wide[child.arguments.front()] = name_list(child, "members");
        } else if (child.kind == "bus") {
          try {
            const auto [from, to] = bus_range(child, local_units);
            for (const auto& name : head_names(child)) {
              auto& bits = wide[name];
              for (int bit = from;; bit += from <= to ? 1 : -1) {
                bits.push_back(name + "[" + std::to_string(bit) + "]");
                if (bit == to) {
                  break;
                }
              }
            }
          } catch (const std::invalid_argument&) {
            // reported with the bus below
          }
        }
      }
      const auto add_pin = [&](Pin model) {
        const auto name = model.name;
        if (!cell.pins.emplace(name, std::move(model)).second) {
          throw std::invalid_argument("duplicate Liberty pin: " + cell.name + ":" + name);
        }
      };
      for (const auto& child : group.groups) {
        if (child.kind == "pin") {
          // `pin (A, B) { ... }` is one pin per name.
          const auto names = head_names(child);
          if (names.size() == 1) {
            add_pin(pin(child, library, local_units, Scope{&wide}));
          } else {
            for (const auto& name : names) {
              add_pin(pin(inherit(child, nullptr, name), library, local_units, Scope{&wide}));
            }
          }
        } else if (child.kind == "bundle") {
          // One scalar pin per member, in `members` order. A member takes every attribute and timing group of the
          // bundle unless its own pin group inside the bundle states it.
          const auto bundle = group_name(child);
          const auto members = name_list(child, "members");
          if (members.empty()) {
            cell.unsupported.push_back("Liberty bundle has no members: " + bundle);
            continue;
          }
          std::vector<std::pair<std::string, const Group*>> own;
          for (const auto& member_group : child.groups) {
            if (member_group.kind == "pin") {
              for (auto& name : head_names(member_group)) {
                own.emplace_back(std::move(name), &member_group);
              }
            }
          }
          for (size_t i = 0; i < members.size(); ++i) {
            const auto mine = std::ranges::find(own, members[i], [](const auto& o) -> const std::string& { return o.first; });
            add_pin(pin(inherit(child, mine == own.end() ? nullptr : mine->second, members[i]), library, local_units, Scope{&wide, i, members.size()}));
          }
          for (const auto& [name, stray] : own) {  // a pin group that is no member is a pin of its own
            if (std::ranges::find(members, name) == members.end()) {
              add_pin(pin(inherit(*stray, nullptr, name), library, local_units, Scope{&wide}));
            }
          }
        } else if (child.kind == "bus") {
          for (const auto& bus : head_names(child)) {
            // Invalid data on the bus itself throws, as for a pin; a member or a type this reader cannot expand only
            // makes the cell unsupported.
            const auto base = pin(inherit(child, nullptr, bus), library, local_units, Scope{&wide});
            try {
              const auto [from, to] = bus_range(child, local_units);
              const auto width = static_cast<size_t>(std::abs(from - to)) + 1;
              const auto scope = [&](int bit) { return Scope{&wide, static_cast<size_t>(std::abs(bit - from)), width}; };
              bool explicit_members = false;
              for (const auto& member_group : child.groups) {
                if (member_group.kind != "pin") {
                  continue;
                }
                explicit_members = true;
                for (const auto& name : head_names(member_group)) {
                  // `pin (Q[3])` or the range `pin (Q[7:4])`, in either order.
                  const auto prefix = bus + "[";
                  if (!name.starts_with(prefix) || !name.ends_with(']')) {
                    throw Unsupported("unsupported Liberty bus member name: " + name);
                  }
                  const auto index = std::string_view(name).substr(prefix.size(), name.size() - prefix.size() - 1);
                  const auto colon = index.find(':');
                  const auto begin_bit = numeric(index.substr(0, colon));
                  const auto end_bit = colon == index.npos ? begin_bit : numeric(index.substr(colon + 1));
                  for (const auto bit : {begin_bit, end_bit}) {
                    if (bit != std::floor(bit) || bit < std::min(from, to) || bit > std::max(from, to)) {
                      throw std::invalid_argument("Liberty bus member outside declared type");
                    }
                  }
                  for (int bit = static_cast<int>(begin_bit);; bit += begin_bit <= end_bit ? 1 : -1) {
                    const auto member = bus + "[" + std::to_string(bit) + "]";
                    if (!cell.pins.emplace(member, pin(inherit(child, &member_group, member), library, local_units, scope(bit))).second) {
                      throw std::invalid_argument("duplicate Liberty bus member");
                    }
                    if (bit == static_cast<int>(end_bit)) {
                      break;
                    }
                  }
                }
              }
              if (!explicit_members) {
                // Every bit is the same model unless the bus pairs its bits with another bus or bundle.
                const bool per_bit = position_dependent(child, wide);
                for (int bit = std::min(from, to); bit <= std::max(from, to); ++bit) {
                  const auto name = bus + "[" + std::to_string(bit) + "]";
                  auto member = per_bit ? pin(inherit(child, nullptr, name), library, local_units, scope(bit)) : base;
                  member.name = name;
                  if (!cell.pins.emplace(name, std::move(member)).second) {
                    throw std::invalid_argument("duplicate Liberty bus bit");
                  }
                }
              }
            } catch (const std::invalid_argument& error) {
              cell.unsupported.push_back(error.what());
            }
          }
        }
      }
      const auto cell_name = cell.name;
      if (const auto [it, inserted] = result.cells.try_emplace(cell_name, std::move(cell)); !inserted) {
        // try_emplace leaves `cell` intact when the name exists. The same model loaded twice is harmless;
        // only the owning library name may differ (a merged file renames its library group).
        auto same = cell;
        same.library = it->second.library;
        if (!(same == it->second)) {
          throw std::invalid_argument(
              std::format("duplicate Liberty cell name across libraries/corners: cell '{}' is defined in library '{}' and again, with a "
                          "different model, in library '{}'",
                          cell_name, it->second.library, library_name));
        }
      }
    }
  }
  if (syntax.groups.empty()) {
    throw std::invalid_argument("no Liberty library group");
  }
  return result;
}
}  // namespace
std::shared_ptr<const Library> parse_shared(std::string_view text) {
  return memo_text<std::shared_ptr<const Library>>("timing", text, [&] { return std::make_shared<const Library>(parse_library(text, nullptr)); });
}
Library parse(std::string_view text) { return *parse_shared(text); }
Library parse(std::string_view text, Clock_structures& clocks) {
  Clock_structures result;
  auto library = parse_library(text, &result);
  clocks = std::move(result);
  return library;
}
const Table* clock_tree_path(const Pin& pin, Transition edge, bool early) {
  const auto type = early ? "min_clock_tree_path" : "max_clock_tree_path";
  for (const auto& arc : pin.arcs) {
    const auto& delay = arc.delay[static_cast<unsigned>(edge)];
    if (arc.type == type && arc.sense != Sense::negative && arc.when.empty() && delay) {
      return &*delay;
    }
  }
  return nullptr;
}
}  // namespace livehd::liberty::timing
