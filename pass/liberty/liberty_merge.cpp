// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "liberty_merge.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <format>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "scanner.hpp"

namespace livehd::liberty {
namespace {

constexpr auto npos = std::string_view::npos;

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }
bool ident_start(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_'; }
bool ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.'; }

// The index just past the comment that starts at `at`, else `at`.
size_t comment_end(std::string_view text, size_t at) {
  if (at + 1 >= text.size() || text[at] != '/') {
    return at;
  }
  if (text[at + 1] == '*') {
    const auto end = text.find("*/", at + 2);
    return end == npos ? text.size() : end + 2;
  }
  if (text[at + 1] == '/') {
    const auto end = text.find('\n', at + 2);
    return end == npos ? text.size() : end;
  }
  return at;
}

// Past whitespace, line continuations and comments.
size_t skip_blank(std::string_view text, size_t at) {
  while (at < text.size()) {
    const char c = text[at];
    if (is_space(c)) {
      ++at;
    } else if (c == '\\' && at + 1 < text.size() && (text[at + 1] == '\n' || text[at + 1] == '\r')) {
      at += 2;
    } else if (const auto end = comment_end(text, at); end != at) {
      at = end;
    } else {
      break;
    }
  }
  return at;
}

// The index just past the bracket that closes the '(' or '{' at `open`.
size_t close_of(std::string_view text, size_t open, const std::string& path) {
  const char opener = text[open], closer = opener == '(' ? ')' : '}';
  size_t     depth = 0;
  for (size_t at = open; at < text.size(); ++at) {
    const char c = text[at];
    if (c == '"') {
      at = quoted_end(text, at);
      if (at == npos) {
        break;
      }
    } else if (c == '/' && comment_end(text, at) != at) {
      at = comment_end(text, at) - 1;
    } else if (c == opener) {
      ++depth;
    } else if (c == closer && --depth == 0) {
      return at + 1;
    }
  }
  throw std::invalid_argument(path + ": unbalanced Liberty brackets");
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && is_space(s.front())) {
    s.remove_prefix(1);
  }
  while (!s.empty() && is_space(s.back())) {
    s.remove_suffix(1);
  }
  return s;
}

std::string unquote(std::string_view s) {
  s = trim(s);
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    s = trim(s.substr(1, s.size() - 2));
  }
  return std::string(s);
}

std::string_view rstrip(std::string_view s) {
  while (!s.empty() && is_space(s.back())) {
    s.remove_suffix(1);
  }
  return s;
}

// Whitespace-insensitive identity of a group body (FNV-1a over the text with every blank run as one space).
uint64_t body_hash(std::string_view text) {
  uint64_t h     = 1469598103934665603ull;
  bool     blank = false, any = false;
  for (const char c : text) {
    if (is_space(c)) {
      blank = any;
      continue;
    }
    if (blank) {
      h     = (h ^ static_cast<uint64_t>(' ')) * 1099511628211ull;
      blank = false;
    }
    h   = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    any = true;
  }
  return h;
}

struct Group {
  std::string_view kind;
  std::string      name;
  std::string_view text;  // `kind (name) { ... }`, verbatim
  uint64_t         hash = 0;
};

// One library group of a source.
struct Parsed {
  std::string        path, name, header, units, condition;
  std::vector<Group> groups;
  bool               whole_file = false;  // the only library group of its source
  size_t             cells      = 0;
};

constexpr std::array<std::string_view, 6> kUnitKeys{
    "time_unit", "capacitive_load_unit", "voltage_unit", "current_unit", "leakage_power_unit", "pulling_resistance_unit"};
constexpr std::array<std::string_view, 3> kConditionKeys{"nom_process", "nom_voltage", "nom_temperature"};

bool is_template(std::string_view kind) {
  return kind == "lu_table_template" || kind == "power_lut_template" || kind == "output_current_template"
         || kind == "pg_current_template";
}

std::string normalized_unit(std::string_view value) {
  std::string out;
  for (const char c : value) {
    if (!is_space(c) && c != '"') {
      out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
  }
  return out;
}

// The statements of one library body: its groups, and everything else (attributes, comments) as the header.
void parse_body(std::string_view text, size_t at, size_t end, Parsed& lib) {
  std::map<std::string_view, std::string> attrs;
  while (at < end) {
    const char c = text[at];
    if (const auto past = comment_end(text, at); past != at) {
      lib.header.append(text.substr(at, past - at));
      at = past;
      continue;
    }
    if (c == '"') {
      const auto close = quoted_end(text, at);
      if (close == npos) {
        throw std::invalid_argument(lib.path + ": unterminated Liberty string");
      }
      lib.header.append(text.substr(at, close + 1 - at));
      at = close + 1;
      continue;
    }
    if (!ident_start(c)) {
      lib.header.push_back(c);
      ++at;
      continue;
    }
    const auto start = at;
    while (at < end && ident_char(text[at])) {
      ++at;
    }
    const auto key  = text.substr(start, at - start);
    const auto next = skip_blank(text, at);
    if (next < end && text[next] == '(') {
      const auto close = close_of(text, next, lib.path);
      const auto args  = text.substr(next + 1, close - next - 2);
      const auto after = skip_blank(text, close);
      if (after < end && text[after] == '{') {
        const auto group_end = close_of(text, after, lib.path);
        Group      group{.kind = key, .name = unquote(args), .text = text.substr(start, group_end - start)};
        group.hash  = body_hash(group.text);
        lib.cells  += key == "cell";
        lib.groups.push_back(std::move(group));
        at = group_end;
        continue;
      }
      at         = after < end && text[after] == ';' ? after + 1 : close;  // a complex attribute
      attrs[key] = std::string(args);
      lib.header.append(text.substr(start, at - start));
      continue;
    }
    if (next < end && text[next] == ':') {  // a simple attribute: to its ';', or the end of its line
      auto stop = next + 1;
      while (stop < end && text[stop] != ';' && text[stop] != '\n') {
        if (text[stop] == '"') {
          const auto close = quoted_end(text, stop);
          if (close == npos) {
            throw std::invalid_argument(lib.path + ": unterminated Liberty string");
          }
          stop = close;
        } else if (text[stop] == '\\' && stop + 1 < end) {
          ++stop;
        }
        ++stop;
      }
      attrs[key] = unquote(text.substr(next + 1, stop - next - 1));
      at         = stop < end && text[stop] == ';' ? stop + 1 : stop;
      lib.header.append(text.substr(start, at - start));
      continue;
    }
    lib.header.append(key);
  }
  for (const auto key : kUnitKeys) {
    const auto it  = attrs.find(key);
    lib.units     += std::string(key) + "=" + (it == attrs.end() ? std::string{} : normalized_unit(it->second)) + ";";
  }
  bool any = false;
  for (const auto key : kConditionKeys) {
    const auto  it = attrs.find(key);
    std::string value{"?"};
    if (it != attrs.end()) {
      char*        tail   = nullptr;
      const double number = std::strtod(it->second.c_str(), &tail);
      if (tail != it->second.c_str()) {
        value = std::format("{}", number);
        any   = true;
      }
    }
    lib.condition += std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(key[4])))) + value
                     + (key == kConditionKeys.back() ? "" : "_");
  }
  if (!any) {
    lib.condition.clear();
  }
}

// Every library group of one source.
void parse_source(const Liberty_source& source, std::vector<Parsed>& out) {
  const std::string_view text  = source.text;
  const auto             first = out.size();
  for (auto at = skip_blank(text, 0); at < text.size(); at = skip_blank(text, at)) {
    auto id_end = at;
    while (id_end < text.size() && ident_char(text[id_end])) {
      ++id_end;
    }
    const auto open = skip_blank(text, id_end);
    if (text.substr(at, id_end - at) != "library" || open >= text.size() || text[open] != '(') {
      throw std::invalid_argument(source.path + ": expected a Liberty library group");
    }
    const auto close = close_of(text, open, source.path);
    const auto brace = skip_blank(text, close);
    if (brace >= text.size() || text[brace] != '{') {
      throw std::invalid_argument(source.path + ": expected a Liberty library group");
    }
    const auto end = close_of(text, brace, source.path);
    Parsed     lib;
    lib.path = source.path;
    lib.name = unquote(text.substr(open + 1, close - open - 2));
    parse_body(text, brace + 1, end - 1, lib);
    out.push_back(std::move(lib));
    at = end;
  }
  if (out.size() == first) {
    throw std::invalid_argument(source.path + ": no Liberty library group");
  }
  out[first].whole_file = out.size() == first + 1;
}

// Two units strings disagree: a unit both give with different values, or a timing unit only one gives.
bool units_differ(std::string_view a, std::string_view b) {
  for (size_t i = 0; i < kUnitKeys.size(); ++i) {
    const auto value = [&](std::string_view units) {
      const auto key  = std::string(kUnitKeys[i]) + "=";
      const auto from = units.find(key) + key.size();
      return units.substr(from, units.find(';', from) - from);
    };
    const auto x = value(a), y = value(b);
    if (x != y && ((!x.empty() && !y.empty()) || i < 2)) {
      return true;
    }
  }
  return false;
}

bool uses_template(std::string_view kind) {
  constexpr std::array<std::string_view, 24> groups{"cell_rise",
                                                    "cell_fall",
                                                    "rise_transition",
                                                    "fall_transition",
                                                    "rise_constraint",
                                                    "fall_constraint",
                                                    "rise_power",
                                                    "fall_power",
                                                    "power",
                                                    "retaining_rise",
                                                    "retaining_fall",
                                                    "retain_rise_slew",
                                                    "retain_fall_slew",
                                                    "vector",
                                                    "normalized_driver_waveform",
                                                    "receiver_capacitance1_rise",
                                                    "receiver_capacitance1_fall",
                                                    "receiver_capacitance2_rise",
                                                    "receiver_capacitance2_fall",
                                                    "dc_current",
                                                    "output_current_rise",
                                                    "output_current_fall",
                                                    "compact_ccs_rise",
                                                    "compact_ccs_fall"};
  return is_template(kind) || std::ranges::find(groups, kind) != groups.end();
}

// Rename template definitions and table references without changing cell and pin names or quoted expressions.
std::string rewrite_references(std::string_view text, const std::map<std::string, std::string>& renames, const std::string& path) {
  std::string out;
  out.reserve(text.size() + 64);
  size_t copied = 0;
  for (size_t at = skip_blank(text, 0); at < text.size(); at = skip_blank(text, at)) {
    if (text[at] == '"') {
      at = quoted_end(text, at) + 1;  // already validated by close_of in parse_source
      continue;
    }
    const auto start = at++;
    if (!ident_start(text[start])) {
      continue;
    }
    while (at < text.size() && ident_char(text[at])) {
      ++at;
    }
    const auto open = skip_blank(text, at);
    if (open == text.size() || text[open] != '(' || !uses_template(text.substr(start, at - start))) {
      continue;
    }
    at = close_of(text, open, path);
    if (const auto it = renames.find(unquote(text.substr(open + 1, at - open - 2))); it != renames.end()) {
      out.append(text.substr(copied, open - copied));
      out    += "(" + it->second + ")";
      copied  = at;
    }
  }
  out.append(text.substr(copied));
  return out;
}

std::string examples(const std::vector<std::string>& names) {
  std::string out;
  for (size_t i = 0; i < names.size() && i < 3; ++i) {
    out += (i ? ", " : "") + names[i];
  }
  return names.size() > 3 ? out + ", ..." : out;
}

Liberty_corner build_corner(std::string name, const std::vector<const Parsed*>& members, const std::string* condition,
                            std::vector<std::string>& warnings, std::set<std::string>& cells) {
  Liberty_corner corner;
  corner.name = std::move(name);
  for (const auto* lib : members) {
    if (corner.files.empty() || corner.files.back() != lib->path) {
      corner.files.push_back(lib->path);
    }
  }
  if (members.size() == 1 && members.front()->whole_file) {
    corner.verbatim = true;
    corner.cells    = members.front()->cells;
    for (const auto& group : members.front()->groups) {
      if (group.kind == "cell") {
        cells.insert(group.name);
      }
    }
    return corner;
  }
  // A shared library can be first in the input list. Use a corner-specific header for PVT and timing defaults.
  const auto  header = condition == nullptr
                           ? members.begin()
                           : std::ranges::find_if(members, [&](const Parsed* lib) { return lib->condition == *condition; });
  const auto& base   = **header;
  corner.text        = "library (" + base.name + "_merged) {\n";
  corner.text.append(rstrip(base.header));
  corner.text.push_back('\n');
  std::map<std::pair<std::string_view, std::string>, std::vector<uint64_t>> seen;
  std::set<std::string>                                                     template_names;
  for (const auto* lib : members) {
    for (const auto& group : lib->groups) {
      if (is_template(group.kind)) {
        template_names.insert(group.name);
      }
    }
  }
  for (size_t index = 0; index < members.size(); ++index) {
    const auto&                        lib = *members[index];
    std::map<std::string, std::string> renames;
    for (const auto& group : lib.groups) {
      if (!is_template(group.kind)) {
        continue;
      }
      const auto it = seen.find({group.kind, group.name});
      if (it != seen.end() && std::ranges::find(it->second, group.hash) == it->second.end()) {
        auto renamed = std::format("{}__lib{}", group.name, index);
        while (!template_names.insert(renamed).second) {
          renamed += '_';
        }
        renames.try_emplace(group.name, std::move(renamed));
      }
    }
    std::vector<std::string> differing;
    for (const auto& group : lib.groups) {
      std::string      rewritten;
      std::string_view body = group.text;
      std::string      id   = group.name;
      uint64_t         hash = group.hash;
      if (!renames.empty()) {
        rewritten = rewrite_references(group.text, renames, lib.path);
        body      = rewritten;
        hash      = body_hash(body);
        if (const auto it = renames.find(id); is_template(group.kind) && it != renames.end()) {
          id = it->second;
        }
      }
      auto& known = seen[{group.kind, id}];
      if (std::ranges::find(known, hash) != known.end()) {
        continue;  // the same definition again
      }
      if (!known.empty() && group.kind == "cell") {
        differing.push_back(group.name);  // one model per cell at one operating condition: the first read
        continue;
      }
      known.push_back(hash);
      corner.text.append(rstrip(body));
      corner.text.push_back('\n');
      if (group.kind == "cell") {
        ++corner.cells;
        cells.insert(group.name);
      }
    }
    if (!differing.empty()) {
      warnings.push_back(
          std::format("{}: {} cell{} defined earlier in the list with a different model at the same operating "
                      "condition{}; the first definition is kept ({})",
                      lib.path,
                      differing.size(),
                      differing.size() == 1 ? " is" : "s are",
                      lib.condition.empty() ? std::string{} : " (" + lib.condition + ")",
                      examples(differing)));
    }
  }
  corner.text += "}\n";
  return corner;
}

}  // namespace

Liberty_plan merge_liberty(const std::vector<Liberty_source>& sources) {
  if (sources.empty()) {
    throw std::invalid_argument("no Liberty file");
  }
  std::vector<Parsed> libs;
  for (const auto& source : sources) {
    parse_source(source, libs);
  }
  // A cell two libraries model differently at different operating conditions makes both corner-specific.
  std::vector<char> cornered(libs.size(), 0);
  {
    std::map<std::string_view, std::vector<std::pair<size_t, uint64_t>>> definitions;
    for (size_t i = 0; i < libs.size(); ++i) {
      for (const auto& group : libs[i].groups) {
        if (group.kind == "cell") {
          definitions[group.name].emplace_back(i, group.hash);
        }
      }
    }
    for (const auto& [cell, list] : definitions) {
      for (size_t a = 0; a < list.size(); ++a) {
        for (size_t b = a + 1; b < list.size(); ++b) {
          if (list[a].second != list[b].second && libs[list[a].first].condition != libs[list[b].first].condition) {
            cornered[list[a].first] = cornered[list[b].first] = 1;
          }
        }
      }
    }
  }
  // The units of the list are those of most of its cells; a library of other units is not merged.
  Liberty_plan      plan;
  std::vector<char> separate(libs.size(), 0);
  {
    std::map<std::string_view, size_t> cells_of;
    for (const auto& lib : libs) {
      cells_of[lib.units] += lib.cells + 1;
    }
    std::string_view base;
    size_t           most = 0;
    for (const auto& lib : libs) {  // list order breaks a tie
      if (cells_of[lib.units] > most) {
        most = cells_of[lib.units];
        base = lib.units;
      }
    }
    for (size_t i = 0; i < libs.size(); ++i) {
      if (!units_differ(base, libs[i].units)) {
        continue;
      }
      if (cornered[i] || !libs[i].whole_file) {
        throw std::invalid_argument(
            std::format("{}: library '{}' uses other units than the rest of the list ({} against {}) and {}",
                        libs[i].path,
                        libs[i].name,
                        libs[i].units,
                        base,
                        cornered[i] ? "models cells another corner also defines; it cannot be merged or kept apart"
                                    : "shares its file with another library group; give it a file of its own"));
      }
      separate[i] = 1;
      plan.separate.push_back(libs[i].path);
      plan.notes.push_back(
          std::format("{}: kept as its own library (units differ from the standard cells'); the timers "
                      "read it after the merged one, like a synth.macro_liberty file",
                      libs[i].path));
    }
  }
  std::vector<std::string> conditions;
  for (size_t i = 0; i < libs.size(); ++i) {
    if (cornered[i] && std::ranges::find(conditions, libs[i].condition) == conditions.end()) {
      conditions.push_back(libs[i].condition);
    }
  }
  std::vector<std::set<std::string>> cells;
  const auto                         add_corner = [&](std::string name, const std::string* condition) {
    std::vector<const Parsed*> members;
    for (size_t i = 0; i < libs.size(); ++i) {
      if (!separate[i] && (!cornered[i] || condition == nullptr || libs[i].condition == *condition)) {
        members.push_back(&libs[i]);
      }
    }
    if (members.empty()) {
      throw std::invalid_argument("no Liberty library left to merge");
    }
    for (auto& c : name) {
      if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_' && c != '.' && c != '-') {
        c = '_';
      }
    }
    if (name.empty() || std::ranges::any_of(plan.corners, [&](const auto& other) { return other.name == name; })) {
      name = std::format("corner{}", plan.corners.size());
    }
    plan.corners.push_back(build_corner(std::move(name), members, condition, plan.warnings, cells.emplace_back()));
  };
  if (conditions.empty()) {
    const auto first = std::ranges::find(separate, 0) - separate.begin();
    add_corner(first < static_cast<std::ptrdiff_t>(libs.size()) ? libs[first].condition : std::string{}, nullptr);
  } else {
    for (const auto& condition : conditions) {
      add_corner(condition, &condition);
    }
    for (size_t a = 0; a < plan.corners.size(); ++a) {
      for (size_t b = 0; b < plan.corners.size(); ++b) {
        std::vector<std::string> missing;
        std::ranges::set_difference(cells[b], cells[a], std::back_inserter(missing));
        if (a != b && !missing.empty()) {
          plan.warnings.push_back(std::format("corner {} lacks {} cell{} that corner {} defines ({})",
                                              plan.corners[a].name,
                                              missing.size(),
                                              missing.size() == 1 ? "" : "s",
                                              plan.corners[b].name,
                                              examples(missing)));
        }
      }
    }
  }
  return plan;
}

}  // namespace livehd::liberty
