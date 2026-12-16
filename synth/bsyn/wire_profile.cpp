// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "wire_profile.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string_view>

#include "rapidjson/document.h"

namespace livehd::bsyn {
namespace {
// JSON member, the Wire_fit field it sets, and whether it is a per-technology input.
struct Member {
  std::string_view name;
  double Wire_fit::* field;
  bool technology;
};
constexpr std::array kMembers{
    Member{     "pitch_x_um",       &Wire_fit::pitch_x,  true},
    Member{     "pitch_y_um",       &Wire_fit::pitch_y,  true},
    Member{"r_ohm_per_track",             &Wire_fit::r,  true},
    Member{ "c_ff_per_track",             &Wire_fit::c,  true},
    Member{        "via_ohm",           &Wire_fit::via,  true},
    Member{        "stretch",       &Wire_fit::stretch, false},
    Member{          "k_via",         &Wire_fit::k_via, false},
    Member{        "k_other",       &Wire_fit::k_other, false},
    Member{       "k_branch",      &Wire_fit::k_branch, false},
    Member{         "k_turn",        &Wire_fit::k_turn, false},
    Member{  "access_tracks", &Wire_fit::access_tracks, false},
};

double track_pitch(const physical::Layer& layer) {
  // Tracks of a horizontal layer step in y, of a vertical layer in x.
  const double along = layer.direction == "HORIZONTAL" ? layer.pitch_y : layer.pitch_x;
  return along > 0 ? along : std::max(layer.pitch_x, layer.pitch_y);
}

// Resistance of one via between two adjacent routing layers, from the RC table
// or the LEF; the default via of the pair wins when several exist.
std::optional<double> via_between(const physical::Technology& tech, const placement::Route_technology_rc& rc, const std::string& a, const std::string& b) {
  std::optional<double> found;
  bool found_default = false;
  for (const auto& [name, via] : tech.vias) {
    bool has_a = false, has_b = false;
    std::string cut;
    for (const auto& s : via.shapes) {
      has_a |= s.layer == a;
      has_b |= s.layer == b;
      if (tech.cut_layers.contains(s.layer)) {
        cut = s.layer;
      }
    }
    if (!has_a || !has_b || cut.empty() || (found && (found_default || !via.is_default))) {
      continue;
    }
    if (auto r = rc.via_resistance(tech, cut, name)) {
      found = *r;
      found_default = via.is_default;
    }
  }
  return found;
}
}  // namespace

std::optional<Wire_profile> derive_wire_profile(const physical::Technology& tech, const placement::Route_technology_rc& rc, std::string* why,
                                                std::optional<placement::Layer_rc> uniform) {
  const auto fail = [&](std::string reason) -> std::optional<Wire_profile> {
    if (why) {
      *why = std::move(reason);
    }
    return std::nullopt;
  };
  const auto& order = tech.routing_layers;
  std::map<std::string, size_t> index;
  for (size_t i = 0; i < order.size(); ++i) {
    index.emplace(order[i], i);
  }
  std::map<size_t, size_t> votes;
  for (const auto& [name, macro] : tech.macros) {
    if (!macro.klass.starts_with("CORE")) {
      continue;
    }
    for (const auto& [pin, data] : macro.pins) {
      if (data.use == "POWER" || data.use == "GROUND") {
        continue;
      }
      for (const auto& s : data.shapes) {
        if (auto it = index.find(s.layer); it != index.end()) {
          ++votes[it->second];
        }
      }
    }
  }
  if (votes.empty()) {
    return fail("no core cell signal pin is on a routing layer");
  }
  const auto pin = std::ranges::max_element(votes, {}, [](const auto& v) { return v.second; })->first;
  if (pin + 2 >= order.size()) {
    return fail(std::format("no two routing layers above the pin layer {}", order[pin]));
  }
  // Layer RC, borrowed from the nearest characterized layer, same pitch first.
  const auto layer_rc = [&](size_t i) -> std::optional<placement::Layer_rc> {
    const auto own = rc.layers.find(order[i]);
    if (own != rc.layers.end() && own->second.r >= 0 && own->second.c >= 0) {
      return own->second;
    }
    const double pitch = track_pitch(tech.layers.at(order[i]));
    std::optional<std::pair<std::pair<bool, size_t>, placement::Layer_rc>> best;
    for (size_t j = 0; j < order.size(); ++j) {
      const auto it = rc.layers.find(order[j]);
      if (it == rc.layers.end() || it->second.r < 0 || it->second.c < 0) {
        continue;
      }
      const std::pair key{std::abs(track_pitch(tech.layers.at(order[j])) - pitch) > 1e-9, j > i ? j - i : i - j};
      if (!best || key < best->first) {
        best = {key, it->second};
      }
    }
    if (!best) {
      return uniform;
    }
    return best->second;
  };
  const auto lo = layer_rc(pin + 1), hi = layer_rc(pin + 2);
  if (!lo || !hi || lo->r < 0 || lo->c < 0 || hi->r < 0 || hi->c < 0) {
    return fail("the RC file characterizes no routing layer");
  }
  Wire_profile out;
  out.pin_layer = order[pin];
  out.lower = order[pin + 1];
  out.upper = order[pin + 2];
  const bool characterized = std::ranges::any_of(rc.layers, [](const auto& l) { return l.second.r >= 0 && l.second.c >= 0; });
  out.source = characterized ? "derived" : "derived, uniform synthesis RC";
  const double pitch = .5 * (track_pitch(tech.layers.at(out.lower)) + track_pitch(tech.layers.at(out.upper)));
  if (!(pitch > 0)) {
    return fail(std::format("no track pitch on {} and {}", out.lower, out.upper));
  }
  auto& fit = out.fit;
  fit.pitch_x = fit.pitch_y = pitch;
  fit.r = .5 * (lo->r + hi->r) * pitch;
  fit.c = .5 * (lo->c + hi->c) * pitch;
  fit.via = via_between(tech, rc, out.pin_layer, out.lower).value_or(0) + via_between(tech, rc, out.lower, out.upper).value_or(0);
  return out;
}

Wire_fit read_wire_fit(const std::string& path, const Wire_fit& base, bool* complete, Ware_stretch* ware) {
  std::ifstream in(path);
  if (!in) {
    throw std::runtime_error(std::format("cannot read wire fit {}", path));
  }
  const std::string text{std::istreambuf_iterator<char>(in), {}};
  rapidjson::Document doc;
  if (doc.Parse(text.data(), text.size()).HasParseError() || !doc.IsObject()) {
    throw std::runtime_error(std::format("wire fit {} is not a JSON object", path));
  }
  auto fit = base;
  Ware_stretch factors;
  size_t technology = 0;
  for (auto it = doc.MemberBegin(); it != doc.MemberEnd(); ++it) {
    const std::string_view name(it->name.GetString(), it->name.GetStringLength());
    if (name.starts_with("_")) {  // comments and provenance
      continue;
    }
    if (name == "ware_stretch") {
      if (!it->value.IsObject()) {
        throw std::runtime_error(std::format("wire fit {}: ware_stretch must be an object", path));
      }
      constexpr std::array<std::string_view, 9> roles{"storage", "dec", "hold", "rd", "input", "cpa", "cla", "pp", "csa"};
      for (auto& entry : it->value.GetObject()) {
        const std::string key(entry.name.GetString(), entry.name.GetStringLength());
        std::string_view role(key);
        if (role.ends_with("_multi")) {
          role.remove_suffix(6);
        }
        if (std::ranges::find(roles, role) == roles.end() || !entry.value.IsNumber() || !(entry.value.GetDouble() > 0)
            || !std::isfinite(entry.value.GetDouble()) || !factors.emplace(key, entry.value.GetDouble()).second) {
          throw std::runtime_error(std::format("wire fit {}: expected a unique generated role and positive ware_stretch, got {}", path, key));
        }
      }
      continue;
    }
    const auto m = std::ranges::find(kMembers, name, &Member::name);
    if (m == kMembers.end()) {
      throw std::runtime_error(std::format("wire fit {}: unknown member {}", path, name));
    }
    if (!it->value.IsNumber() || !std::isfinite(it->value.GetDouble()) || it->value.GetDouble() < 0) {
      throw std::runtime_error(std::format("wire fit {}: {} must be a nonnegative number", path, name));
    }
    fit.*(m->field) = it->value.GetDouble();
    technology += m->technology;
  }
  if (fit.pitch_x <= 0 || fit.pitch_y <= 0) {
    throw std::runtime_error(std::format("wire fit {}: pitches must be positive", path));
  }
  if (complete) {
    *complete = technology == size_t(std::ranges::count_if(kMembers, &Member::technology));
  }
  if (ware) {
    *ware = std::move(factors);
  }
  return fit;
}

std::string wire_fit_json(const Wire_profile& profile) {
  std::string out = std::format("{{\n  \"_source\": \"{}\",\n  \"_pin_layer\": \"{}\",\n  \"_pair\": \"{} {}\"", profile.source, profile.pin_layer,
                                profile.lower, profile.upper);
  for (const auto& m : kMembers) {
    out += std::format(",\n  \"{}\": {:.6g}", m.name, profile.fit.*(m.field));
  }
  if (!profile.ware_stretch.empty()) {
    out += ",\n  \"ware_stretch\": {";
    for (const auto& [role, factor] : profile.ware_stretch) {
      out += std::format("{}\n    \"{}\": {:.6g}", out.back() == '{' ? "" : ",", role, factor);
    }
    out += "\n  }";
  }
  return out + "\n}\n";
}
}  // namespace livehd::bsyn
