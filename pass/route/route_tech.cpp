// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "route_tech.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>

#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/tech_profile.hpp"

namespace ph = livehd::physical;

namespace livehd::routing {
namespace {
std::vector<std::string> words(const std::string& text) {
  std::istringstream in(text);
  std::vector<std::string> out;
  for (std::string w; in >> w;) {
    out.push_back(w);
  }
  return out;
}
std::optional<double> number(const std::string& w) {
  try {
    size_t used = 0;
    const auto v = std::stod(w, &used);
    return used == w.size() ? std::optional<double>(v) : std::nullopt;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}
// The number right after each occurrence of `key` in the texts of one LEF58 property.
std::vector<double> after(const ph::Metal_rules& rules, const std::string& property, const std::string& key, size_t skip = 0) {
  std::vector<double> out;
  const auto it = rules.properties.find(property);
  if (it == rules.properties.end()) {
    return out;
  }
  for (const auto& text : it->second) {
    const auto w = words(text);
    for (size_t i = 0; i + 1 + skip < w.size(); ++i) {
      if (w[i] == key) {
        if (const auto v = number(w[i + 1 + skip])) {
          out.push_back(*v);
        }
      }
    }
  }
  return out;
}
struct Up {
  int64_t dbu, grid;
  // Microns to database units, rounded up to the manufacturing grid.
  int operator()(double um) const {
    const auto v = int64_t(std::ceil(um * double(dbu) - 1e-6));
    return int((v + grid - 1) / grid * grid);
  }
};
void set_cut_spacing(Tech_cut& cut, const ph::Technology& tech, int64_t dbu, Up up) {
  const auto& rule = tech.cut_layers.at(cut.name);
  double space = 0;
  for (double v : rule.spacing) {
    space = std::max(space, v);
  }
  std::optional<int64_t> table;
  int64_t conditional = 0;
  try {
    table = ph::cut_table_spacing(rule, dbu, ph::cut_classes(rule, dbu));
    conditional = ph::conditional_cut_spacing_bound(rule, dbu);
  } catch (const std::invalid_argument& e) {
    throw std::runtime_error("cut layer " + cut.name + " has an unsupported spacing rule: " + e.what());
  }
  cut.space = std::max({up(space), static_cast<int>(table.value_or(0)), static_cast<int>(conditional)});
  if (cut.space == 0) {
    cut.space = 2 * std::max(cut.hx, cut.hy);
  }
}

// Pin shapes on routed metals above this base can also be accessed directly.
std::string pin_access_layer(const ph::Technology& tech) {
  std::set<std::string> pin_metals;
  for (const auto& [name, macro] : tech.macros) {
    if (!macro.klass.starts_with("CORE") || macro.virtual_proxy) {
      continue;
    }
    for (const auto& [pin_name, pin] : macro.pins) {
      if (pin.use == "POWER" || pin.use == "GROUND") {
        continue;
      }
      for (const auto& shape : pin.shapes) {
        if (!shape.rect.empty()) {
          pin_metals.insert(shape.layer);
        }
      }
    }
  }
  const auto pin = std::ranges::find_if(tech.routing_layers, [&](const auto& layer) { return pin_metals.contains(layer); });
  // The track router needs two crossing metals above its base. When every cell exposes only upper pins,
  // the crossing pair can include the pin metal itself and a track below it.
  const auto& layers = tech.routing_layers;
  const size_t lowest = pin == layers.end() ? 0 : size_t(pin - layers.begin());
  return layers[std::min(lowest, layers.size() > 2 ? layers.size() - 3 : size_t{0})];
}

using Via_entry = decltype(ph::Technology::vias)::value_type;

std::optional<Tech_cut> connecting_via(const ph::Technology& tech, const std::string& lower, const std::string& upper, bool lower_h, bool upper_h, int64_t dbu,
                                       const std::vector<const Via_entry*>& choices) {
  const auto at = [&](double um) { return int(std::llround(um * double(dbu))); };
  std::optional<Tech_cut> best;
  double best_score = 0;
  for (const auto* choice : choices) {
    const auto& [name, via] = *choice;
    if (!via.unsupported.empty() || (!via.is_default && tech.width_via_rules.empty())) {
      continue;
    }
    std::optional<ph::Rect> lo, hi, cut;
    std::string cut_layer;
    bool plain = true;
    for (const auto& s : via.shapes) {
      auto& slot = s.layer == lower ? lo : s.layer == upper ? hi : cut;
      if (s.layer != lower && s.layer != upper) {
        if (!tech.cut_layers.contains(s.layer)) {
          plain = false;
          break;
        }
        cut_layer = s.layer;
      }
      if (slot) {
        plain = false;  // more than one rectangle on a layer: not a single-cut via
        break;
      }
      slot = s.rect;
    }
    if (!plain || !lo || !hi || !cut || cut->empty() || !lo->contains(*cut) || !hi->contains(*cut)) {
      continue;
    }
    if (!ph::mapped_via(tech, cut_layer, tech.layers.at(lower).width, tech.layers.at(upper).width, false, name).value_or(via.is_default)) {
      continue;
    }
    const double score = (lower_h ? std::max(-lo->yl, lo->yh) : std::max(-lo->xl, lo->xh)) + (upper_h ? std::max(-hi->yl, hi->yh) : std::max(-hi->xl, hi->xh));
    if (best && score >= best_score - 1e-9) {
      continue;
    }
    Tech_cut c;
    c.name = cut_layer;
    c.via = name;
    c.lower = lower;
    c.upper = upper;
    c.hx = at(cut->xh);
    c.hy = at(cut->yh);
    if (at(-cut->xl) != c.hx || at(-cut->yl) != c.hy || c.hx <= 0 || c.hy <= 0) {
      continue;  // the model keeps a cut by its centre and half sizes
    }
    const auto scaled = [&](const ph::Rect& r) { return ph::Rect{double(at(r.xl)), double(at(r.yl)), double(at(r.xh)), double(at(r.yh))}; };
    c.lower_pad = scaled(*lo);
    c.upper_pad = scaled(*hi);
    best = std::move(c);
    best_score = score;
  }
  return best;
}
void select_connected_cuts(Tech_stack& out, const ph::Technology& tech, int64_t dbu, const std::function<bool(const std::string&, bool)>& has_tracks,
                           size_t pin_index, size_t first, size_t last, size_t required, bool route_escape) {
  const auto& order = tech.routing_layers;
  std::map<std::string, size_t> index;
  for (size_t i = pin_index; i < order.size(); ++i) {
    index.emplace(order[i], i);
  }
  // Group physical via alternatives by their two routing metals. A via can bridge layers that have no usable tracks.
  struct Connection {
    std::vector<const Via_entry*> alternatives;
    Tech_cut cut;
  };
  std::vector<std::map<size_t, Connection>> links(order.size());
  for (const auto& entry : tech.vias) {
    if (entry.second.shapes.size() != 3) {
      continue;
    }
    size_t lo = order.size(), hi = 0;
    for (const auto& shape : entry.second.shapes) {
      if (const auto it = index.find(shape.layer); it != index.end()) {
        lo = std::min(lo, it->second);
        hi = std::max(hi, it->second);
      }
    }
    if (lo < hi) {
      links[lo][hi].alternatives.push_back(&entry);
    }
  }
  // Choose a connected chain with the most signal layers in range, then the most layers overall.
  // For equal chains, ascending LEF order prefers the nearer metal. The router's layer state has three bits.
  constexpr size_t max_layers = 8;
  struct Path {
    std::pair<int, int> length{};
    size_t next = 0;
  };
  std::vector<std::array<Path, max_layers + 1>> paths(order.size());
  std::vector<std::string> mincut(order.size());
  for (size_t i = order.size(); i-- > pin_index;) {
    const bool lower_h = i == pin_index ? out.pin_horiz : tech.layers.at(order[i]).direction == "HORIZONTAL";
    for (auto& [j, link] : links[i]) {
      const auto& metal = tech.layers.at(order[j]);
      const bool upper_h = metal.direction == "HORIZONTAL";
      if ((!upper_h && metal.direction != "VERTICAL") || !has_tracks(order[j], upper_h) || (i != pin_index && lower_h == upper_h)) {
        continue;
      }
      auto via = connecting_via(tech, order[i], order[j], lower_h, upper_h, dbu, link.alternatives);
      if (!via) {
        continue;
      }
      const int cuts = ph::minimum_cuts(tech, order[i], order[j], tech.layers.at(order[i]).width, metal.width);
      if (cuts > 1) {
        mincut[i] = "MINIMUMCUT requires " + std::to_string(cuts) + " cuts between " + order[i] + " and " + order[j];
        continue;
      }
      link.cut = std::move(*via);
      const bool signal = j >= first && j < last && (route_escape || i != pin_index);
      for (size_t room = 1; room <= max_layers; ++room) {
        const auto [signals, total] = paths[j][room - 1].length;
        const std::pair length{signals + int(signal), total + 1};
        if (length > paths[i][room].length) {
          paths[i][room] = {length, j};
        }
      }
    }
  }
  size_t lower = pin_index;
  for (size_t room = max_layers; room > 0 && paths[lower][room].next; --room) {
    const auto upper = paths[lower][room].next;
    out.cuts.push_back(std::move(links[lower].at(upper).cut));
    out.first_signal += upper < first;
    out.signal_end += upper < last;
    lower = upper;
  }
  if (!mincut[lower].empty() && out.cuts.size() < max_layers) {
    out.unused.assign(order.begin() + lower + 1, order.end());
  }
  if (out.cuts.size() < required) {
    std::string stopped = mincut[lower];
    if (stopped.empty() && lower + 1 < order.size()) {
      const auto& next = order[lower + 1];
      stopped = has_tracks(next, tech.layers.at(next).direction == "HORIZONTAL") ? "no eligible single-cut path from " + order[lower] + " through " + next
                                                                                 : "no preferred-direction tracks for " + next;
    }
    const std::string need = required == 1 ? "need a single-cut connection above " : "need two crossing routing layers above pin layer ";
    throw std::runtime_error(need + out.pin_layer + (stopped.empty() ? "" : "; " + stopped));
  }
}
}  // namespace

bool pin_shapes_horizontal(const ph::Technology& tech, const std::string& pin_layer) {
  int64_t wide = 0, tall = 0;
  for (const auto& [name, macro] : tech.macros) {
    if (!macro.klass.starts_with("CORE") || macro.virtual_proxy) {
      continue;
    }
    for (const auto& [pin_name, pin] : macro.pins) {
      if (pin.use == "POWER" || pin.use == "GROUND") {
        continue;
      }
      for (const auto& s : pin.shapes) {
        if (s.layer != pin_layer) {
          continue;
        }
        const double w = s.rect.xh - s.rect.xl, h = s.rect.yh - s.rect.yl;
        wide += w > h + 1e-9;
        tall += h > w + 1e-9;
      }
    }
  }
  if (wide == tall) {
    const auto layer = tech.layers.find(pin_layer);
    return layer != tech.layers.end() && layer->second.direction == "HORIZONTAL";
  }
  return wide > tall;
}

std::pair<size_t, size_t> signal_layer_range(const std::vector<std::string>& order, std::string_view limits) {
  if (limits.empty()) {
    return {0, order.size()};
  }
  const auto split = limits.find(':');
  const auto first = std::ranges::find(order, limits.substr(0, split));
  const auto top = split == limits.npos ? order.end() : std::ranges::find(order, limits.substr(split + 1));
  if (first == order.end() || top == order.end() || top <= first) {
    throw std::runtime_error("route.layers must name two ordered LEF layers (LOW:HIGH): " + std::string(limits));
  }
  return {size_t(first - order.begin()), size_t(top - order.begin()) + 1};
}

namespace {
// The signal metals of the detected technology profile as LOW:HIGH limits, or empty.
std::string profile_signal_limits(const ph::Technology& tech, const std::string& pin_layer) {
  const ph::Tech_profile* profile = nullptr;
  try {
    profile = ph::detect_tech_profile(tech, ph::Tech_policy::route);
  } catch (const std::invalid_argument&) {
    return {};
  }
  if (profile == nullptr || profile->route.signal_layers.empty() || profile->route.access.pin != pin_layer) {
    return {};  // a library whose pins sit elsewhere is outside the profile's routing policy
  }
  const auto& names = profile->route.signal_layers;
  const auto& order = tech.routing_layers;
  const auto low = std::ranges::find(order, names.front()), high = std::ranges::find(order, names.back());
  if (low == order.end() || high == order.end() || high <= low) {
    return {};
  }
  return names.front() + ":" + names.back();
}

Tech_stack connected_stack(const ph::Technology& tech, int64_t dbu, const std::function<bool(const std::string&, bool)>& has_tracks, std::string_view limits,
                           bool route_escape) {
  const auto& order = tech.routing_layers;
  if (order.size() < 2) {
    throw std::runtime_error("the technology LEF has no routing layer above the pin layer");
  }
  Tech_stack out;
  out.pin_layer = pin_access_layer(tech);
  // Without route.layers the profile bounds the signal layers. The metals above stay in the stack as geometry.
  const std::string profile_limits = limits.empty() ? profile_signal_limits(tech, out.pin_layer) : std::string{};
  if (!profile_limits.empty()) {
    limits = profile_limits;
  }
  out.pin_horiz = pin_shapes_horizontal(tech, out.pin_layer);
  const auto [first, last] = signal_layer_range(order, limits);
  const auto pin = std::ranges::find(order, out.pin_layer);
  select_connected_cuts(out, tech, dbu, has_tracks, size_t(pin - order.begin()), first, last, 2, route_escape);
  return out;
}
}  // namespace

Row_pin_access::Row_pin_access(const ph::Technology& t) : tech(t), rules(t, ph::Floorplan{.dbu = t.dbu}) {
  const auto& order = tech.routing_layers;
  if (order.empty()) {
    return;
  }
  const auto has_pitch = [&](const std::string& name, bool horizontal) {
    const auto it = tech.layers.find(name);
    return it != tech.layers.end() && (horizontal ? it->second.pitch_y : it->second.pitch_x) > 0;
  };
  if (tech.vias.empty() && tech.via_rules.empty() && tech.width_via_rules.empty()) {
    // A routing-pitch-only LEF still describes direct access on its metal layers.
    wires = order;
    return;
  }
  Tech_stack path;
  path.pin_layer = order.size() == 2 ? order.front() : pin_access_layer(tech);
  path.pin_horiz = pin_shapes_horizontal(tech, path.pin_layer);
  const auto pin = std::ranges::find(order, path.pin_layer);
  select_connected_cuts(path, tech, tech.dbu, has_pitch, size_t(pin - order.begin()), 0, order.size(), 0, true);
  cuts = std::move(path.cuts);
  if (order.size() == 2 && !cuts.empty()) {
    wires.push_back(order.front());
  }
  for (auto& cut : cuts) {
    set_cut_spacing(cut, tech, tech.dbu, {tech.dbu, ph::manufacturing_grid_dbu(tech, tech.dbu).value_or(1)});
    wires.push_back(cut.upper);
  }
}

Capacity_layers derive_capacity_layers(const ph::Technology& tech, int64_t dbu, const std::function<bool(const std::string&, bool)>& has_tracks,
                                       bool route_escape, std::string_view limits) {
  const auto& order = tech.routing_layers;
  if (order.size() == 2) {
    const auto [first, last] = signal_layer_range(order, limits);
    for (const auto& name : order) {
      const auto& dir = tech.layers.at(name).direction;
      if ((dir != "HORIZONTAL" && dir != "VERTICAL") || !has_tracks(name, dir == "HORIZONTAL")) {
        throw std::runtime_error("no preferred-direction tracks for " + name);
      }
    }
    if (tech.layers.at(order.front()).direction == tech.layers.at(order.back()).direction) {
      throw std::runtime_error("two-metal capacity needs a horizontal and a vertical routing layer");
    }
    // A pitch-only two-metal LEF still describes coarse track capacity. Where it describes vias, check the crossing.
    if (!tech.vias.empty() || !tech.via_rules.empty() || !tech.width_via_rules.empty()
        || ph::minimum_cuts(tech, order[0], order[1], tech.layers.at(order[0]).width, tech.layers.at(order[1]).width) > 1) {
      Tech_stack pair;
      pair.pin_layer = order.front();
      pair.pin_horiz = tech.layers.at(order.front()).direction == "HORIZONTAL";
      select_connected_cuts(pair, tech, dbu, has_tracks, 0, first, last, 1, true);
    }
    return {{}, order};
  }
  const auto path = connected_stack(tech, dbu, has_tracks, limits, route_escape);
  Capacity_layers result{path.cuts.front().upper, {}};
  const int bottom = std::max(path.first_signal, int(!route_escape));
  if (path.signal_end - bottom < 2) {
    throw std::runtime_error("fewer than two connected signal-routing layers within the capacity limits above pin layer " + path.pin_layer);
  }
  for (int i = bottom; i < path.signal_end; ++i) {
    result.signals.push_back(path.cuts[i].upper);
  }
  return result;
}

Tech_stack derive_tech_stack(const ph::Technology& tech, int64_t dbu, const std::function<bool(const std::string&, bool)>& has_tracks, bool keep_unfit_top,
                             std::string_view limits, std::span<const ph::Track> tracks) {
  auto out = connected_stack(tech, dbu, has_tracks, limits, true);
  out.grid = int(ph::manufacturing_grid_dbu(tech, dbu).value_or(1));
  const Up up{dbu, out.grid};
  const auto at = [&](double um) { return int(std::llround(um * double(dbu))); };
  for (auto& cut : out.cuts) {
    const auto& name = cut.upper;
    const auto& layer = tech.layers.at(name);
    const auto& rules = layer.rules;
    Tech_layer ly;
    ly.name = name;
    ly.horiz = layer.direction == "HORIZONTAL";
    ly.w = at(layer.width);
    if (ly.w <= 0 || ly.w % 2 != 0) {
      throw std::runtime_error("routing layer " + name + " needs an even default width in database units");
    }
    ly.pitch = at(ly.horiz ? layer.pitch_y : layer.pitch_x);
    for (const auto& pattern : tracks) {
      if (!pattern.supported() || pattern.layer != name || pattern.axis != (ly.horiz ? "Y" : "X")) {
        continue;
      }
      if (pattern.start + (pattern.count - 1) * pattern.step > INT32_MAX) {
        throw std::runtime_error("DEF track coordinate exceeds the supported range on " + name);
      }
      for (int64_t i = 0; i < pattern.count; ++i) {
        ly.tracks.push_back(int(pattern.start + i * pattern.step));
      }
    }
    std::ranges::sort(ly.tracks);
    ly.tracks.erase(std::unique(ly.tracks.begin(), ly.tracks.end()), ly.tracks.end());
    if (ly.tracks.size() > 1) {
      int64_t gap = INT64_MAX;
      for (size_t i = 1; i < ly.tracks.size(); ++i) {
        gap = std::min(gap, int64_t(ly.tracks[i]) - ly.tracks[i - 1]);
      }
      if (gap > INT32_MAX) {
        throw std::runtime_error("DEF track pitch exceeds the supported range on " + name);
      }
      ly.pitch = int(gap);
    }
    if (ly.pitch <= 0 || (layer.direction != "HORIZONTAL" && layer.direction != "VERTICAL")) {
      throw std::runtime_error("routing layer " + name + " needs a positive PITCH and a preferred DIRECTION");
    }
    if (rules.min_width && ly.w < up(*rules.min_width)) {
      throw std::runtime_error("routing layer " + name + " default wire is narrower than MINWIDTH");
    }
    // Ordinary spacing of default-width wires.
    double spacing = 0;
    for (const auto& s : rules.spacing) {
      if (!s.range && !s.eol && !s.wrong_direction && s.distance > 0) {
        spacing = spacing == 0 ? s.distance : std::min(spacing, s.distance);
      }
    }
    if (spacing == 0 && !rules.parallel.empty() && !rules.parallel.front().spacing.empty() && !rules.parallel.front().spacing.front().empty()) {
      spacing = rules.parallel.front().spacing.front().front();
    }
    for (const auto& table : rules.two_widths) {
      spacing = std::max(spacing, table.spacing(layer.width, layer.width, std::numeric_limits<double>::infinity()));
    }
    ly.spacing = spacing > 0 ? up(spacing) : ly.w;
    // Ends on one track: the largest of the ordinary spacing, an end-of-line spacing, an end-to-end spacing and the
    // forward reach of an end-of-line keep-out.
    double e2e = spacing;
    for (const auto& s : rules.spacing) {
      if (s.eol) {
        e2e = std::max(e2e, s.distance);
      }
      // Wire ends are wrong-direction edges that face each other along a track. NONEOL exempts ends narrower than
      // its width, PRL those no longer than its run.
      if (s.wrong_direction && layer.width >= s.wrong_direction->non_eol_width.value_or(0) && layer.width > s.wrong_direction->prl.value_or(0)) {
        e2e = std::max(e2e, s.distance);
      }
    }
    for (double v : after(rules, "LEF58_SPACING", "ENDTOEND")) {
      e2e = std::max(e2e, v);
    }
    for (double v : after(rules, "LEF58_EOLKEEPOUT", "EXTENSION", 2)) {
      e2e = std::max(e2e, v);
    }
    ly.e2e = std::max(ly.spacing, up(e2e));
    // Facing ends on neighbouring tracks: a corner spacing rule, or what the ordinary spacing leaves to cover when the
    // tracks are closer than a wire plus the spacing.
    double corner = 0;
    {
      const auto it = rules.properties.find("LEF58_CORNERSPACING");
      if (it != rules.properties.end()) {
        for (const auto& text : it->second) {
          const auto w = words(text);
          for (size_t i = 0; i + 3 < w.size(); ++i) {
            if (w[i] == "WIDTH" && w[i + 2] == "SPACING") {
              corner = std::max(corner, number(w[i + 3]).value_or(0));
            }
          }
        }
      }
    }
    if (corner > 0) {
      ly.cs = up(corner);
    } else {
      const int gap = ly.pitch - ly.w;
      ly.cs = gap >= ly.spacing ? 0 : up(std::sqrt(double(ly.spacing) * ly.spacing - double(gap) * gap) / double(dbu));
    }
    // Shortest piece: minimum area over the width, or the long side of a minimum size.
    double longest = 0;
    for (const auto& size : rules.min_size) {
      longest = std::max(longest, std::max(size[0], size[1]));
    }
    ly.minlen = std::max({ly.w, up(longest), rules.area > 0 ? up(rules.area / layer.width) : 0});
    ly.min_area = int64_t(std::llround(rules.area * double(dbu) * double(dbu)));
    ly.ext = longest > 0 ? up(longest / 2) : 0;  // a via landing alone is a rectangle of at least the minimum size
    // Spacing from wider metal: the largest entry of the width tables, and never less than a wire width more.
    double wide = 0;
    for (const auto& table : rules.parallel) {
      for (size_t i = 0; i < table.spacing.size(); ++i) {
        double most = 0;
        for (double v : table.spacing[i]) {
          most = std::max(most, v);
        }
        wide = std::max(wide, most);
        if (i < table.widths.size()) {
          ly.width_spacing.emplace_back(at(table.widths[i]), up(most));
        }
      }
    }
    // The track search only knows the wider wire at this point. Bound both indices and every PRL up to that width.
    for (const auto& table : rules.two_widths) {
      double most = 0;
      for (size_t i = 0; i < table.rows.size(); ++i) {
        for (size_t j = 0; j <= i; ++j) {
          most = std::max({most, table.rows[i].spacing[j], table.rows[j].spacing[i]});
        }
        ly.width_spacing.emplace_back(i == 0 ? 0 : at(table.rows[i].width) + 1, up(most));
      }
      wide = std::max(wide, most);
    }
    std::sort(ly.width_spacing.begin(), ly.width_spacing.end());
    // One table whose spacing depends on the parallel run: keep it whole (see Tech_layer::prl_len).
    if (rules.parallel.size() == 1 && rules.parallel.front().lengths.size() > 1) {
      const auto& table = rules.parallel.front();
      bool whole = table.spacing.size() == table.widths.size();
      for (const auto& row : table.spacing) {
        whole = whole && row.size() == table.lengths.size();
      }
      if (whole) {
        for (double v : table.lengths) {
          ly.prl_len.push_back(at(v));
        }
        for (size_t i = 0; i < table.widths.size(); ++i) {
          std::vector<int> row;
          for (double v : table.spacing[i]) {
            row.push_back(up(v));
          }
          ly.prl_rows.emplace_back(at(table.widths[i]), std::move(row));
        }
      }
    }
    for (const auto& s : rules.spacing) {
      if (s.range) {
        wide = std::max(wide, s.distance);
      }
    }
    ly.wide = std::max(2 * ly.w, up(wide));
    ly.rect_only = rules.properties.contains("LEF58_RECTONLY");
    out.layers.push_back(std::move(ly));
    set_cut_spacing(cut, tech, dbu, up);
  }
  // What the vias add to a wire: their metal along it (the wire runs that far past the via centre) and beside it.
  std::vector<int> floor_ext;
  for (const auto& ly : out.layers) {
    floor_ext.push_back(ly.ext);
  }
  const auto pads = [&] {
    for (size_t l = 0; l < out.layers.size(); ++l) {
      out.layers[l].ext = floor_ext[l];
      out.layers[l].bump = 0;
    }
    for (size_t k = 0; k < out.cuts.size(); ++k) {
      const auto& c = out.cuts[k];
      const auto take = [&](Tech_layer& ly, const ph::Rect& pad) {
        const int along = int(ly.horiz ? std::max(-pad.xl, pad.xh) : std::max(-pad.yl, pad.yh));
        const int across = int(ly.horiz ? std::max(-pad.yl, pad.yh) : std::max(-pad.xl, pad.xh));
        ly.ext = std::max(ly.ext, (along + out.grid - 1) / out.grid * out.grid);
        ly.bump = std::max(ly.bump, across - ly.w / 2);
      };
      take(out.layers[k], c.upper_pad);
      if (k > 0) {
        take(out.layers[k - 1], c.lower_pad);
      }
    }
    for (auto& ly : out.layers) {
      ly.bump = std::max(0, (ly.bump + out.grid - 1) / out.grid * out.grid);
    }
  };
  pads();
  // A via pad must leave clearance to a wire on the next track. Stop the stack below a via that cannot fit, however low
  // that via is: a layer it leaves without clearance is not routable.
  const auto fits = [&](const Tech_layer& ly) { return ly.pitch <= 0 || ly.pitch - ly.w - ly.bump >= ly.spacing; };
  // keep_unfit_top keeps such a layer: the router then lets the pad claim the next track where a via sits.
  std::string last_conflict;
  while (!keep_unfit_top && !out.layers.empty()) {
    const auto bad = std::ranges::find_if_not(out.layers, fits);
    if (bad == out.layers.end()) {
      break;
    }
    last_conflict = "the tracks of " + bad->name + " are " + std::to_string(bad->pitch) + " DBU apart; its wire, via pad and spacing need "
                    + std::to_string(int64_t(bad->w) + bad->bump + bad->spacing) + " DBU";
    out.unused.push_back(out.layers.back().name);
    out.layers.pop_back();
    out.cuts.pop_back();
    floor_ext.pop_back();
    pads();
  }
  if (out.layers.size() < 2) {
    if (last_conflict.empty()) {
      last_conflict = "the technology has " + std::to_string(out.layers.size()) + " usable routing layer(s) above it";
    }
    throw std::runtime_error("via pads leave fewer than two routing layers above " + out.pin_layer + ": " + last_conflict);
  }
  // Keep the full geometry for existing pins, obstructions, and verification even when search is restricted.
  out.signal_end = std::min(out.signal_end, int(out.layers.size()));
  if (out.signal_end - out.first_signal < 2) {
    throw std::runtime_error("route.layers " + std::string(limits) + " has fewer than two connected signal-routing layers");
  }
  return out;
}
}  // namespace livehd::routing
