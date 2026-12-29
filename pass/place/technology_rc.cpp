// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "technology_rc.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "inou/lefdef/cut_rules.hpp"
#include "rapidjson/document.h"
#include "steiner_net.hpp"

namespace livehd::placement {
namespace {
using Rc = Layer_rc;
std::string text(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    throw std::runtime_error("cannot read technology RC input: " + path);
  }
  std::string result;
  std::array<char, 65536> buffer;
  while (in.read(buffer.data(), buffer.size()) || in.gcount()) {
    result.append(buffer.data(), static_cast<size_t>(in.gcount()));
  }
  if (!in.eof()) {
    throw std::runtime_error("incomplete technology RC input: " + path);
  }
  return result;
}
std::string unquote(std::string value) {
  while (!value.empty() && (value.front() == '"' || value.front() == '{')) {
    value.erase(value.begin());
  }
  while (!value.empty() && (value.back() == '"' || value.back() == '}')) {
    value.pop_back();
  }
  return value;
}
double number(const std::string& value) {
  char* end = nullptr;
  const auto result = std::strtod(value.c_str(), &end);
  if (end == value.c_str() || *end || !std::isfinite(result) || result < 0) {
    throw std::runtime_error("technology RC requires a finite nonnegative numeric literal: " + value);
  }
  return result;
}
double scale(std::string value, bool resistance) {
  value = unquote(value);
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
  char* end = nullptr;
  double multiplier = std::strtod(value.c_str(), &end);
  if (end == value.c_str()) {
    multiplier = 1;
    end = value.data();
  }
  if (!std::isfinite(multiplier) || multiplier <= 0) {
    throw std::runtime_error("invalid technology RC units: " + value);
  }
  const std::string unit = end;
  const std::map<std::string,double> units = resistance ? std::map<std::string,double>{{"ohm",1},{"kohm",1000},{"mohm",1000000}}
                                                       : std::map<std::string,double>{{"ff",1},{"pf",1000},{"nf",1e6},{"uf",1e9},{"f",1e15}};
  const auto it = units.find(unit);
  if (it == units.end()) {
    throw std::runtime_error("unsupported technology RC units: " + value);
  }
  return multiplier * it->second;
}
struct Units {
  double r = 0, c = 0, distance_um = 1;
};
// The classic-locale classes the header expressions below match with: \s and the \w of \b.
bool header_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r'; }
bool header_word(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
// The library header: the text before the first `\bcell\s*\(`. Scanned by hand, since a Liberty file is
// megabytes and every wire RC query reads its units.
std::string_view liberty_header(std::string_view text) {
  for (auto at = text.find("cell"); at != std::string_view::npos; at = text.find("cell", at + 1)) {
    if (at > 0 && header_word(text[at - 1])) {
      continue;
    }
    auto next = at + 4;
    while (next < text.size() && header_space(text[next])) {
      ++next;
    }
    if (next < text.size() && text[next] == '(') {
      return text.substr(0, at);
    }
  }
  return text;
}
Units header_units(std::string_view header) {
  static const std::regex resistance(R"rc(pulling_resistance_unit\s*:\s*"?([0-9.]*[a-zA-Z]+)"?)rc"),
      capacitance(R"rc(capacitive_load_unit\s*\(\s*([0-9.eE+\-]+)\s*,\s*"?([a-zA-Z]+)"?\s*\))rc");
  Units result;
  std::match_results<std::string_view::const_iterator> match;
  if (std::regex_search(header.begin(), header.end(), match, resistance)) {
    result.r = scale(match[1].str(), true);
  }
  if (std::regex_search(header.begin(), header.end(), match, capacitance)) {
    result.c = number(match[1].str()) * scale(match[2].str(), false);
  }
  return result;
}
// Placement, repair and clock planning ask for the wire RC once per net batch, frame and trial; the Liberty
// header and the RC file are parsed once per content. The caches compare the text itself, never a file size or
// timestamp, since a file rewritten with the same size inside one timestamp tick would be served stale. Failures
// are never cached, so they repeat.
std::mutex rc_cache_mutex;
// The Liberty text up to the end of its header (the whole file when it has no cell). The units come from the
// header alone and the megabytes of cells after it are never needed, so reading stops at the first cell group;
// the chunk doubles so a long header is still scanned in linear time.
std::string liberty_header_text(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    throw std::runtime_error("cannot read technology RC input: " + path);
  }
  std::string result;
  for (size_t chunk = 65536;; chunk = std::min<size_t>(chunk * 2, size_t{1} << 24)) {
    const auto old = result.size();
    result.resize(old + chunk);
    in.read(result.data() + old, static_cast<std::streamsize>(chunk));
    result.resize(old + static_cast<size_t>(in.gcount()));
    if (!in) {
      if (!in.eof()) {
        throw std::runtime_error("incomplete technology RC input: " + path);
      }
      return result;
    }
    // A match found in the prefix is the file's first one: every earlier candidate ends before it.
    if (const auto header = liberty_header(result); header.size() != result.size()) {
      result.resize(header.size());
      return result;
    }
  }
}
Units cached_header_units(std::string_view header) {
  static std::vector<std::pair<std::string, Units>> parsed;
  {
    const std::lock_guard lock(rc_cache_mutex);
    for (const auto& [text, units] : parsed) {
      if (text == header) {
        return units;
      }
    }
  }
  const auto units = header_units(header);
  const std::lock_guard lock(rc_cache_mutex);
  if (parsed.size() >= 8) {
    parsed.erase(parsed.begin());
  }
  parsed.emplace_back(std::string(header), units);
  return units;
}
Units liberty_units(const std::string& path, std::optional<std::string_view> contents) {
  if (path.empty()) {
    return {};
  }
  if (contents) {
    return cached_header_units(liberty_header(*contents));
  }
  const auto header = liberty_header_text(path);
  return cached_header_units(liberty_header(header));
}
bool valid(const Rc& rc) { return rc.r >= 0 && rc.c >= 0 && std::isfinite(rc.r) && std::isfinite(rc.c); }
struct Parsed_rc {
  Route_technology_rc table;
  std::optional<Rc> signal, clock;
};
// One data line of a technology RC file: its command and options, or the error its text raises when it is reached
// (the lines after that one are never read).
struct Rc_line {
  unsigned number = 0;
  std::string command, error;
  std::map<std::string, std::string> args;
};
std::vector<Rc_line> rc_lines(const std::string& rc_file, const std::string& raw) {
  static const std::regex continuation("\\\\\r?\n");
  auto data = std::regex_replace(raw, continuation, " ");
  std::vector<Rc_line> result;
  std::istringstream lines(data);
  std::string line;
  unsigned line_number = 0;
  while (std::getline(lines, line)) {
    ++line_number;
    line.erase(line.find('#') == std::string::npos ? line.size() : line.find('#'));
    std::istringstream input(line);
    std::vector<std::string> words;
    for (std::string word; input >> word;) {
      words.push_back(unquote(word));
    }
    if (words.empty()) {
      continue;
    }
    auto& out = result.emplace_back();
    out.number = line_number;
    out.command = words.front();
    const auto& command = out.command;
    if (command != "set_wire_rc" && command != "set_layer_rc" && command != "set_cmd_units" && command != "set_units") {
      out.error = rc_file + ":" + std::to_string(line_number) + ": unsupported technology RC data command: " + command;
      break;
    }
    auto& args = out.args;
    for (size_t i = 1; i < words.size(); ++i) {
      const auto key = words[i];
      if (key == "-signal" || key == "-clock") {
        args[key] = "true";
      } else {
        if (++i == words.size()) {
          out.error = "missing technology RC option value: " + key;
          break;
        }
        args[key] = words[i];
      }
    }
    if (!out.error.empty()) {
      break;
    }
    const std::vector<std::string> allowed
        = command == "set_cmd_units" || command == "set_units"
              ? std::vector<std::string>{"-resistance", "-capacitance", "-distance", "-time", "-power", "-voltage", "-current"}
              : std::vector<std::string>{"-signal", "-clock", "-resistance", "-capacitance", "-layer", "-via"};
    for (const auto& [key, value] : args) {
      (void)value;
      if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
        out.error = rc_file + ":" + std::to_string(line_number) + ": unsupported technology RC option: " + key;
        break;
      }
    }
    if (!out.error.empty()) {
      break;
    }
  }
  return result;
}
// The RC file is a few lines, so reading it again to compare is cheap next to the regex and stream parse it skips.
std::shared_ptr<const std::vector<Rc_line>> cached_rc_lines(const std::string& rc_file) {
  static std::map<std::string, std::pair<std::string, std::shared_ptr<const std::vector<Rc_line>>>, std::less<>> by_file;
  auto raw = text(rc_file);
  {
    const std::lock_guard lock(rc_cache_mutex);
    if (const auto it = by_file.find(rc_file); it != by_file.end() && it->second.first == raw) {
      return it->second.second;
    }
  }
  auto lines = std::make_shared<const std::vector<Rc_line>>(rc_lines(rc_file, raw));
  const std::lock_guard lock(rc_cache_mutex);
  by_file.insert_or_assign(rc_file, std::pair{std::move(raw), lines});
  return lines;
}
Parsed_rc parse_rc(const physical::Technology& tech, const std::string& liberty, const std::string& rc_file, bool detailed,
                   std::optional<std::string_view> contents = std::nullopt, bool standalone_layers = false) {
  Parsed_rc parsed;
  auto& layers = parsed.table.layers;
  parsed.table.source = rc_file.empty() ? "LEF" : rc_file;
  for (const auto& [name, via] : tech.vias) {
    if (std::isfinite(via.resistance) && via.resistance > 0) {
      parsed.table.via_resistance_ohm[name] = via.resistance;
    }
  }
  for (const auto& [name, l] : tech.layers) {
    if (l.width > 0 && l.resistance > 0 && (l.capacitance > 0 || l.edge_cap > 0)) {
      layers[name] = {l.resistance / l.width, (l.capacitance * l.width + 2 * l.edge_cap) * 1000};
    }
  }
  if (!rc_file.empty()) {
    auto units = liberty_units(liberty, contents);
    const auto lines = cached_rc_lines(rc_file);
    for (const auto& line : *lines) {
      if (!line.error.empty()) {
        throw std::runtime_error(line.error);
      }
      const unsigned line_number = line.number;
      const auto& command = line.command;
      const auto& args = line.args;
      if (command == "set_cmd_units" || command == "set_units") {
        if (args.contains("-resistance")) {
          units.r = scale(args.at("-resistance"), true);
        }
        if (args.contains("-capacitance")) {
          units.c = scale(args.at("-capacitance"), false);
        }
        if (args.contains("-distance")) {
          const std::map<std::string, double> distances{
              {"nm", .001},
              {"um",    1},
              {"mm", 1000},
              { "m",  1e6}
          };
          const auto it = distances.find(args.at("-distance"));
          if (it == distances.end()) {
            throw std::runtime_error("unsupported technology RC distance units");
          }
          units.distance_um = it->second;
        }
        continue;
      }
      if (command == "set_layer_rc" && args.contains("-via")) {
        if (detailed) {
          if (args.size() != 2 || !args.contains("-resistance") || !tech.cut_layers.contains(args.at("-via"))) {
            throw std::runtime_error("technology RC requires a known cut layer and its via resistance");
          }
          if (!(units.r > 0)) {
            throw std::runtime_error("technology via RC needs resistance units");
          }
          // A via is a lumped resistor; distance units do not scale it.
          const auto resistance = number(args.at("-resistance")) * units.r;
          if (!std::isfinite(resistance)) {
            throw std::runtime_error("unrepresentable via resistance");
          }
          parsed.table.cut_resistance_ohm[args.at("-via")] = resistance;
        }
        continue;
      }
      Rc rc;
      if (args.contains("-layer") && command == "set_wire_rc") {
        const auto it = layers.find(args.at("-layer"));
        if (it == layers.end()) {
          throw std::runtime_error("technology RC layer has no characterized RC: " + args.at("-layer"));
        }
        rc = it->second;
      }
      if (args.contains("-resistance")) {
        if (!(units.r > 0)) {
          throw std::runtime_error("technology RC needs resistance units in set_cmd_units or the main Liberty header");
        }
        rc.r = number(args.at("-resistance")) * units.r / units.distance_um;
      }
      if (args.contains("-capacitance")) {
        if (!(units.c > 0)) {
          throw std::runtime_error("technology RC needs capacitance units in set_cmd_units or the main Liberty header");
        }
        rc.c = number(args.at("-capacitance")) * units.c / units.distance_um;
      }
      if (!valid(rc)) {
        throw std::runtime_error(rc_file + ":" + std::to_string(line_number) + ": incomplete technology wire RC");
      }
      if (command == "set_wire_rc") {
        if (args.contains("-signal") || !args.contains("-clock")) {
          parsed.signal = rc;
        }
        if (args.contains("-clock") || !args.contains("-signal")) {
          parsed.clock = rc;
        }
      } else if (args.contains("-layer") && (standalone_layers || tech.layers.contains(args.at("-layer")))) {
        layers[args.at("-layer")] = rc;
        parsed.table.characterized.insert(args.at("-layer"));
      } else {
        throw std::runtime_error("technology RC refers to an unknown routing layer");
      }
    }
  }
  return parsed;
}
}  // namespace
Wire_rc unplaced_file_rc(const std::string& liberty, const std::string& rc_file) {
  const auto parsed = parse_rc({}, liberty, rc_file, false, std::nullopt, true);
  if (parsed.signal) {
    return {parsed.signal->r, parsed.signal->c, parsed.signal->r, parsed.signal->c, rc_file};
  }
  if (parsed.table.layers.empty()) {
    throw std::runtime_error(rc_file + ": supply signal or layer RC for unplaced timing");
  }
  double r = 0, c = 0;
  for (const auto& [layer, rc] : parsed.table.layers) {
    r += rc.r;
    c += rc.c;
  }
  r /= parsed.table.layers.size();
  c /= parsed.table.layers.size();
  return {r, c, r, c, "mean of layers in " + rc_file};
}
Wire_coupling read_wire_coupling(const std::string& path) {
  Wire_coupling model;
  const auto contents = text(path);
  rapidjson::Document doc;
  if (doc.Parse(contents.data(), contents.size()).HasParseError() || !doc.IsObject() || !doc.HasMember("layers") || !doc["layers"].IsObject()) {
    throw std::invalid_argument(path + ": expected a coupling profile with a layers object");
  }
  for (auto it = doc["layers"].MemberBegin(); it != doc["layers"].MemberEnd(); ++it) {
    const auto& l = it->value;
    const auto ok
        = [&](const char* k) { return l.IsObject() && l.HasMember(k) && l[k].IsNumber() && std::isfinite(l[k].GetDouble()) && l[k].GetDouble() >= 0; };
    if (!ok("ground_ff_um") || !ok("coupling_ff_um")) {
      throw std::invalid_argument(path + ": layer " + it->name.GetString() + " needs nonnegative ground_ff_um and coupling_ff_um");
    }
    model.coupling_ff_um[it->name.GetString()] = {l["ground_ff_um"].GetDouble(), l["coupling_ff_um"].GetDouble()};
  }
  if (doc.HasMember("via_ff") && doc["via_ff"].IsNumber() && doc["via_ff"].GetDouble() >= 0) {
    model.via_ff = doc["via_ff"].GetDouble();
  }
  return model;
}
std::optional<double> Route_technology_rc::via_resistance(const physical::Technology& tech, const std::string& cut, const std::string& via) const {
  if (auto it = cut_resistance_ohm.find(cut); it != cut_resistance_ohm.end()) {
    return it->second;
  }
  if (auto it = via_resistance_ohm.find(via); it != via_resistance_ohm.end()) {
    return it->second;
  }
  if (auto it = tech.cut_layers.find(cut); it != tech.cut_layers.end() && it->second.resistance > 0) {
    // One cut of a LEF58 cut class conducts as the CUTS of its class: the resistance of the layer over that count.
    double cuts = 1;
    if (const auto v = tech.vias.find(via); v != tech.vias.end() && it->second.properties.contains("LEF58_CUTCLASS")) {
      const physical::Shape* only = nullptr;
      int count = 0;
      for (const auto& s : v->second.shapes) {
        if (s.layer == cut) {
          only = &s;
          ++count;
        }
      }
      if (count == 1) {
        try {
          const auto rules = physical::compiled_cut_rules(it->second, tech.dbu);
          const auto at = [&](double um) { return int64_t(std::llround(um * double(tech.dbu))); };
          const int cls = rules->class_of({at(only->rect.xh - only->rect.xl), at(only->rect.yh - only->rect.yl)});
          if (cls >= 0) {
            cuts = rules->classes[cls].cuts;
          }
        } catch (const std::invalid_argument&) {
          // The consumers of the cut rules report unsupported text; the resistance stays that of the layer.
        }
      }
    }
    return it->second.resistance / cuts;
  }
  return std::nullopt;
}
Route_technology_rc technology_route_rc(const physical::Technology& tech, const std::string& liberty, const std::string& rc_file) {
  return parse_rc(tech, liberty, rc_file, true).table;
}
namespace {
// The layers named by a clock_layers specification, in routing order.
std::vector<std::string> clock_layer_names(const physical::Technology& tech, const Route_technology_rc& table, std::string_view spec) {
  const auto& order = tech.routing_layers;
  const auto index = [&](const std::string& name) {
    const auto it = std::ranges::find(order, name);
    if (it == order.end()) {
      throw std::runtime_error("clock_layers names a layer that is not a routing layer: " + name);
    }
    return size_t(it - order.begin());
  };
  std::vector<std::string> names;
  if (spec == "auto") {
    for (auto it = order.rbegin(); it != order.rend() && names.size() < 2; ++it) {
      if (table.characterized.contains(*it)) {
        names.push_back(*it);
      }
    }
    std::ranges::reverse(names);
    return names;
  }
  const auto split = [](std::string_view text, char separator) {
    std::vector<std::string> parts;
    for (;;) {
      const auto cut = text.find(separator);
      parts.emplace_back(text.substr(0, cut));
      if (cut == std::string_view::npos) {
        break;
      }
      text.remove_prefix(cut + 1);
    }
    return parts;
  };
  for (const auto& item : split(spec, ',')) {
    const auto range = split(item, '-');
    if (range.size() == 1) {
      index(range.front());
      names.push_back(range.front());
    } else if (range.size() == 2) {
      auto lo = index(range[0]), hi = index(range[1]);
      if (lo > hi) {
        std::swap(lo, hi);
      }
      names.insert(names.end(), order.begin() + lo, order.begin() + hi + 1);
    } else {
      throw std::runtime_error("clock_layers needs layer names, ranges like M4-M7 or auto, got " + std::string(spec));
    }
  }
  return names;
}
// Track length and placed bounding-box demand are both in DEF DBU. Demand is
// shared over the available layers in each preferred direction before routing.
struct Clock_tracks {
  std::map<std::string, double> count, pitch_um;
  std::array<std::optional<double>, 2> occupancy{};
};
Clock_tracks clock_tracks(const physical::Technology& tech, const Clock_wire_context& context) {
  Clock_tracks tracks;
  if (!context.floorplan || context.floorplan->dbu <= 0) {
    return tracks;
  }
  const auto& fp = *context.floorplan;
  for (const auto& t : fp.tracks) {
    const auto layer = tech.layers.find(t.layer);
    if (layer == tech.layers.end() || t.count <= 0 || t.step <= 0 || t.axis != (layer->second.direction == "VERTICAL" ? "X" : "Y")) {
      continue;
    }
    // Multiple track patterns can interleave. Their counts add, but no one
    // pattern's step describes the distance to the nearest legal track.
    tracks.pitch_um[t.layer] = tracks.count.contains(t.layer) ? 0.0 : double(t.step) / fp.dbu;
    tracks.count[t.layer] += t.count;
  }
  if (!context.placed_span || fp.die.empty()) {
    return tracks;
  }
  const std::array extent{fp.die.xh - fp.die.xl, fp.die.yh - fp.die.yl};
  Wire_span capacity{};
  for (const auto& name : tech.routing_layers) {
    const auto& layer = tech.layers.at(name);
    const size_t side = layer.direction == "VERTICAL";
    const double pitch = side ? layer.pitch_x : layer.pitch_y;
    if (auto it = tracks.count.find(name); it != tracks.count.end()) {
      capacity[side] += extent[side] * it->second;
    } else if (pitch > 0) {
      capacity[side] += extent[0] * extent[1] / (fp.dbu * pitch);
    }
  }
  for (size_t side = 0; side < 2; ++side) {
    if (capacity[side] > 0) {
      tracks.occupancy[side] = std::clamp((*context.placed_span)[side] / capacity[side], 0., 1.);
    }
  }
  return tracks;
}
physical::Lef_ndr_layer clock_layer_rule(const physical::Technology& tech, const Clock_wire_context& context, const std::string& rule,
                                         const std::string& layer) {
  physical::Lef_ndr_layer result;
  if (rule.empty()) {
    return result;
  }
  const auto& fp = *context.floorplan;
  if (fp.snapshot_ndr.library_rules.contains(rule)) {
    const auto& layers = tech.nondefault_rules.at(rule).layers;
    if (const auto it = layers.find(layer); it != layers.end()) {
      result = it->second;
    }
  }
  if (const auto widths = fp.nondefault_rules.find(rule); widths != fp.nondefault_rules.end() && widths->second.contains(layer)) {
    result.width = double(widths->second.at(layer)) / fp.dbu;
  }
  if (const auto spacing = fp.snapshot_ndr.spacing.find(rule); spacing != fp.snapshot_ndr.spacing.end() && spacing->second.layers.contains(layer)) {
    result.spacing = double(spacing->second.layers.at(layer)) / fp.dbu;
  }
  return result;
}
std::pair<double, std::string_view> clock_layer_cap(const physical::Layer& layer, const std::string& name, double nominal, bool from_file,
                                                    const Clock_wire_context& context, const Clock_tracks& tracks, const physical::Lef_ndr_layer& rule) {
  const size_t side = layer.direction == "VERTICAL";
  const double pitch = side ? layer.pitch_x : layer.pitch_y;
  const auto pattern = tracks.pitch_um.find(name);
  const double used_pitch = pattern != tracks.pitch_um.end() && pattern->second > 0 ? pattern->second : pitch;
  const double width = rule.width.value_or(layer.width);
  const double gap = std::max(used_pitch - .5 * (width + layer.width), rule.spacing.value_or(0.));
  const bool known_gap = layer.width > 0 && pitch > layer.width && gap > 0;
  // First-order lateral coupling varies inversely with the edge-to-edge gap.
  const double gap_scale = known_gap ? (pitch - layer.width) / gap : 1.;
  const double self = (layer.width * layer.capacitance + 2 * layer.edge_cap) * 1000;
  const double rule_self = (width * rule.capacitance.value_or(layer.capacitance) + 2 * rule.edge_cap.value_or(layer.edge_cap)) * 1000;
  const bool rule_cap = rule.capacitance.has_value() || rule.edge_cap.has_value();
  if (context.coupling) {
    if (auto it = context.coupling->coupling_ff_um.find(name); it != context.coupling->coupling_ff_um.end()) {
      const auto [reference_ground, adjacent] = it->second;
      const double ground = rule_cap ? rule_self : std::max(0., reference_ground + (rule_self - self));
      if (const auto occupancy = tracks.occupancy[side]) {
        return {ground + 2 * *occupancy * adjacent * gap_scale, "placed track demand"};
      }
      // Without placed demand, the layer table supplies the reference total.
      return {ground + std::clamp(nominal - reference_ground, 0., 2 * adjacent) * gap_scale, "coupling profile and nominal layer"};
    }
  }
  if (!from_file || (rule_cap && !(layer.capacitance > 0 && layer.edge_cap > 0))) {
    return {rule_self, rule_cap ? "LEF nondefault capacitance" : "nominal layer"};
  }
  if (known_gap && std::abs(gap_scale - 1.) <= 1e-9) {
    return {std::max(0., nominal + (rule_self - self)), rule_cap ? "LEF nondefault capacitance" : "nominal layer"};
  }
  // An independent LEF area and fringe characterization supplies a floor
  // when the RC table gives a total for the ordinary pitch.
  if (known_gap && layer.capacitance > 0 && layer.edge_cap > 0 && self <= nominal) {
    return {rule_self + (nominal - self) * gap_scale, "LEF and track spacing"};
  }
  if (rule_cap) {
    return {rule_self, "LEF nondefault capacitance"};
  }
  if (known_gap && gap_scale < 1.) {
    return {.90 * nominal, "wider spacing, 10% estimate"};  // wider than the signal pitch, but no LEF split of self and coupling
  }
  // No known gap: no evidence of a spacing other than the signal pitch.
  return {nominal, "nominal layer"};
}
// Direction-averaged RC of the layers; a direction without a layer takes the other one's average.
Wire_rc clock_layer_rc(const physical::Technology& tech, const Parsed_rc& parsed, const std::vector<std::string>& names, const Clock_wire_context& context,
                       const Clock_tracks& tracks, const std::string& rule) {
  std::array<std::pair<double, double>, 2> sum{};
  std::array<unsigned, 2> count{};
  std::string methods;
  for (const auto& name : names) {
    const auto rc = parsed.table.layers.find(name);
    if (rc == parsed.table.layers.end() || !(rc->second.r >= 0) || !(rc->second.c >= 0)) {
      throw std::runtime_error("clock_layers names a layer with no characterized RC: " + name);
    }
    const size_t side = tech.layers.at(name).direction == "VERTICAL" ? 1 : 0;
    sum[side].first += rc->second.r;
    const auto [cap, method] = clock_layer_cap(tech.layers.at(name), name, rc->second.c, parsed.table.characterized.contains(name), context, tracks,
                                               clock_layer_rule(tech, context, rule, name));
    sum[side].second += cap;
    methods += (methods.empty() ? "" : ", ") + name + " " + std::string(method);
    ++count[side];
  }
  const auto mean
      = [&](size_t side) { return count[side] > 0 ? std::pair{sum[side].first / count[side], sum[side].second / count[side]} : std::pair{-1., -1.}; };
  auto h = mean(0), v = mean(1);
  if (h.first < 0) {
    h = v;
  }
  if (v.first < 0) {
    v = h;
  }
  std::string used;
  for (const auto& name : names) {
    used += (used.empty() ? "" : ",") + name;
  }
  return Wire_rc{h.first, h.second, v.first, v.second, "clock layers " + used + " of " + parsed.table.source + " (" + methods + ")"};
}
}  // namespace
Net_wire_rc technology_net_wire_rc(const physical::Technology& tech, const std::string& liberty, const std::string& rc_file, double resistance,
                                   double capacitance, double rc_pessimism, std::optional<std::string_view> liberty_text, std::string_view clock_layers,
                                   Clock_wire_context context) {
  if (!std::isfinite(rc_pessimism) || rc_pessimism < 1) {
    throw std::invalid_argument("rc_pessimism must be finite and at least 1");
  }
  const auto pessimize = [factor = std::sqrt(rc_pessimism)](Wire_rc wire) {
    wire.horizontal_r *= factor;
    wire.horizontal_c *= factor;
    wire.vertical_r *= factor;
    wire.vertical_c *= factor;
    if (!valid({wire.horizontal_r, wire.horizontal_c}) || !valid({wire.vertical_r, wire.vertical_c})) {
      throw std::invalid_argument("rc_pessimism overflows wire RC coefficients");
    }
    return wire;
  };
  if (resistance >= 0 && capacitance >= 0) {
    if (!valid({resistance, capacitance})) {
      throw std::runtime_error("invalid explicit wire RC");
    }
    const auto wire = pessimize({resistance, capacitance, resistance, capacitance, "explicit wire_rc"});
    return {wire, wire};
  }
  const auto parsed = parse_rc(tech, liberty, rc_file, false, liberty_text);
  const auto& layers = parsed.table.layers;
  const auto with_clock = [&](const Wire_rc& signal_wire) -> Net_wire_rc {
    if (!clock_layers.empty()) {
      const auto clock_names = clock_layer_names(tech, parsed.table, clock_layers);
      if (!clock_names.empty()) {
        const auto tracks = clock_tracks(tech, context);
        const auto model = [&](const std::string& rule) { return pessimize(clock_layer_rc(tech, parsed, clock_names, context, tracks, rule)); };
        Net_wire_rc wire{signal_wire, model({})};
        if (context.floorplan) {
          for (const auto& [net, rule] : context.floorplan->snapshot_ndr.net_rules) {
            if (!wire.clock_by_rule.contains(rule)) {
              wire.clock_by_rule.emplace(rule, model(rule));
            }
          }
        }
        return wire;
      }
    }
    if (parsed.clock) {
      const auto& clock = *parsed.clock;
      return {signal_wire, pessimize({clock.r, clock.c, clock.r, clock.c, rc_file})};
    }
    return {signal_wire, signal_wire};
  };
  if (parsed.signal) {
    const auto& signal = *parsed.signal;
    return with_clock(pessimize({signal.r, signal.c, signal.r, signal.c, rc_file}));
  }
  std::optional<Rc> horizontal;
  for (const auto& name : tech.routing_layers) {
    const auto it = layers.find(name);
    if (it == layers.end()) {
      continue;
    }
    const auto& l = tech.layers.at(name);
    if (!horizontal && l.direction == "HORIZONTAL") {
      horizontal = it->second;
    } else if (horizontal && l.direction == "VERTICAL") {
      return with_clock(pessimize({horizontal->r, horizontal->c, it->second.r, it->second.c, rc_file.empty() ? "LEF" : rc_file}));
    }
  }
  throw std::runtime_error("technology has no characterized signal or horizontal/vertical wire RC; supply synth.wire_rc");
}
const Wire_rc& dominant_clock_rc(const Net_wire_rc& wire, const physical::Floorplan& fp) {
  std::map<std::string_view, size_t> nets;
  for (const auto& net : fp.nets) {
    if (net.use != "CLOCK") {
      continue;
    }
    const auto rule = fp.snapshot_ndr.net_rules.find(net.name.view());
    ++nets[rule != fp.snapshot_ndr.net_rules.end() && wire.clock_by_rule.contains(rule->second) ? std::string_view(rule->second) : std::string_view{}];
  }
  std::string_view best;
  size_t most = nets.contains(best) ? nets.at(best) : 0;
  for (const auto& [rule, count] : nets) {
    if (count > most) {
      best = rule;
      most = count;
    }
  }
  return best.empty() ? wire.clock : wire.clock_by_rule.at(std::string(best));
}
Wire_rc technology_wire_rc(const physical::Technology& tech, const std::string& liberty, const std::string& rc_file, double resistance, double capacitance,
                           double rc_pessimism, std::optional<std::string_view> liberty_text) {
  return technology_net_wire_rc(tech, liberty, rc_file, resistance, capacitance, rc_pessimism, liberty_text).signal;
}
std::pair<double, double> placement_pin_offset(const physical::Macro& macro, const std::string& name, physical::Orientation o, int64_t dbu) {
  auto it = macro.pins.find(name);
  if ((it == macro.pins.end() || it->second.shapes.empty()) && physical::soft_block(macro)) {
    // A soft block pin without LEF geometry connects at the block center.
    const auto [x, y] = physical::oriented_center(macro, {0, 0, macro.width, macro.height}, o);
    return {x * dbu, y * dbu};
  }
  if (it == macro.pins.end() || it->second.shapes.empty()) {
    throw std::runtime_error("missing LEF pin geometry: " + name);
  }
  const auto [x, y] = physical::oriented_center(macro, it->second.shapes.front().rect, o);
  return {x * dbu, y * dbu};
}

// Placement RC uses driver-aware Steiner trees, with half each wire's
// capacitance on each end. Coincident pins attach to a shared junction through
// 1e-9 ohm edges. If driver-aware construction exceeds its work bound, spatial
// FLUTE groups are joined by representative trees and any cycles are removed.
physical::Rc_net steiner_rc(std::string driver, const std::vector<std::pair<std::string, std::pair<double, double>>>& pins, const Wire_rc& wire, double dbu,
                            bool* approximate) {
  const auto driver_pin = std::find_if(pins.begin(), pins.end(), [&](const auto& pin) { return pin.first == driver; });
  if (driver_pin == pins.end()) {
    throw std::invalid_argument("Steiner RC requires a driver pin");
  }
  std::vector<std::pair<double, double>> xy;
  xy.reserve(pins.size());
  for (const auto& pin : pins) {
    xy.push_back(pin.second);
  }
  const auto net = steiner_net(xy, static_cast<size_t>(driver_pin - pins.begin()), per_um(wire), dbu, approximate);
  physical::Rc_net rc;
  rc.driver = std::move(driver);
  rc.wire_length_um = net.wire_length_um;
  rc.nodes.reserve(net.node_cap_ff.size());
  for (size_t i = 0; i < net.node_cap_ff.size(); ++i) {
    rc.nodes.push_back({i < pins.size() ? Pin_label(pins[i].first) : Pin_label(), net.node_cap_ff[i]});
  }
  rc.edges.reserve(net.edges.size());
  for (const auto& edge : net.edges) {
    rc.edges.push_back({edge.from, edge.to, edge.resistance_ohm});
  }
  add_pin_access(rc, wire.access);
  return rc;
}
void add_pin_access(physical::Rc_net& tree, const Pin_access& access) {
  const auto pins = std::ranges::count_if(tree.nodes, [](const auto& node) { return !node.pin.empty(); });
  if (!access.any() || pins < 2) {
    return;
  }
  const double ohm = access.ohm(pins - 1);
  for (auto& edge : tree.edges) {
    for (const auto i : {edge.from, edge.to}) {
      if (const auto& pin = tree.nodes[i].pin; !pin.empty() && !pin.bare()) {
        tree.nodes[i].capacitance_ff += access.landing_ff;
        edge.resistance_ohm += ohm;
      }
    }
  }
}
namespace {
struct Floorplan_pins {
  const physical::Floorplan& fp;
  const physical::Technology& tech;
  std::unordered_map<Name, const physical::Component*, Name::Identity_hash> instances;
  std::unordered_map<std::string_view, const physical::Terminal*> ports;

  Floorplan_pins(const physical::Floorplan& floorplan, const physical::Technology& technology) : fp(floorplan), tech(technology) {
    instances.reserve(fp.components.size());
    for (const auto& c : fp.components) {
      instances.emplace(c.name, &c);
    }
    for (const auto& t : fp.terminals) {
      ports.emplace(t.name, &t);
    }
  }
  std::optional<std::tuple<double, double, bool>> pin(const physical::Connection& conn) const {
    double x, y;
    bool output;
    if (conn.instance == "PIN") {
      const auto& t = *ports.at(conn.pin.view());
      if (t.status == physical::Status::UNPLACED) {
        return std::nullopt;
      }
      x = t.x;
      y = t.y;
      output = t.direction == "INPUT";
    } else {
      const auto& c = *instances.at(conn.instance);
      const auto& master = tech.macros.at(c.macro);
      if (c.place.status == physical::Status::UNPLACED) {
        return std::nullopt;
      }
      const auto offset = placement::placement_pin_offset(master, conn.pin, c.place.orientation, fp.dbu);
      x = c.place.x + offset.first;
      y = c.place.y + offset.second;
      output = master.pins.at(conn.pin).direction == "OUTPUT";
    }
    return std::tuple{x, y, output};
  }
};
}  // namespace
std::optional<Wire_span> placed_wire_span(const physical::Floorplan& fp, const physical::Technology& tech) {
  const Floorplan_pins locations(fp, tech);
  Wire_span total{};
  bool found = false;
  for (const auto& net : fp.nets) {
    if (!has_placed_wire(net)) {
      continue;
    }
    std::optional<physical::Rect> bounds;
    for (const auto& conn : net.connections) {
      const auto p = locations.pin(conn);
      if (!p) {
        return std::nullopt;
      }
      const auto [x, y, output] = *p;
      const physical::Rect point{x, y, x, y};
      bounds = bounds ? bounds->hull(point) : point;
    }
    total[0] += bounds->xh - bounds->xl;
    total[1] += bounds->yh - bounds->yl;
    found = true;
  }
  return found ? std::optional{total} : std::nullopt;
}
physical::Parasitics estimate_floorplan_rc(const physical::Floorplan& fp, const physical::Technology& tech, const Net_wire_rc& wire) {
  return estimate_floorplan_rc(fp, tech, wire, {});
}

bool has_placed_wire(const physical::Net& net) { return net.connections.size() >= 2 && net.use != "POWER" && net.use != "GROUND"; }

const Wire_rc& net_wire_rc(const physical::Floorplan& fp, const physical::Net& net, const Net_wire_rc& wire) {
  if (net.use != "CLOCK") {
    return wire.signal;
  }
  const auto rule = fp.snapshot_ndr.net_rules.find(net.name.view());
  const auto spaced = rule == fp.snapshot_ndr.net_rules.end() ? wire.clock_by_rule.end() : wire.clock_by_rule.find(rule->second);
  return spaced == wire.clock_by_rule.end() ? wire.clock : spaced->second;
}

physical::Parasitics estimate_floorplan_rc(const physical::Floorplan& fp, const physical::Technology& tech, const Net_wire_rc& wire,
                                           const std::map<std::string, Wire_rc>& driver_rc, std::optional<std::span<const size_t>> subset,
                                           physical::Pin_locations* pin_locations) {
  const Floorplan_pins locations(fp, tech);
  physical::Parasitics result;
  result.identity = wire.signal.source;
  const size_t count = subset ? subset->size() : fp.nets.size();
  for (size_t i = 0; i < count; ++i) {
    const auto& net = fp.nets.at(subset ? (*subset)[i] : i);
    if (!has_placed_wire(net)) {
      continue;
    }
    std::vector<std::pair<std::string, std::pair<double, double>>> pins;
    std::string driver;
    for (const auto& conn : net.connections) {
      const auto pose = locations.pin(conn);
      if (!pose) {
        throw std::invalid_argument("missing placement for " + physical::connection_label(conn));
      }
      const auto [x, y, output] = *pose;
      const auto label = physical::connection_label(conn);
      pins.emplace_back(label, std::pair{x, y});
      if (pin_locations) {
        pin_locations->emplace(label, std::pair{x, y});
      }
      if (output) {
        if (!driver.empty()) {
          throw std::invalid_argument("multiple physical drivers on " + net.name);
        }
        driver = label;
      }
    }
    if (driver.empty()) {
      throw std::invalid_argument("no physical driver on " + net.name);
    }
    const auto override = driver_rc.find(driver);
    const auto& rc = override == driver_rc.end() ? net_wire_rc(fp, net, wire) : override->second;
    result.nets.push_back(placement::steiner_rc(driver, pins, rc, fp.dbu));
  }
  return result;
}
}  // namespace livehd::placement
