// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "route_tech.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>

#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/signal_via.hpp"
#include "inou/lefdef/tech_profile.hpp"

namespace ph = livehd::physical;

namespace livehd::routing {
namespace {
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
    const auto w = ph::lef58_tokens(text);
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
// The LEF58 rules of the cut layer for one via between default-width wires: the class of its cut (ORIENT, CUTS,
// MAXSPACING) and the enclosure of its landings. All of it is settled here, once per technology: the search and the
// checks of the router see a via with a longer wire under it, or no via. Returns why the via cannot be used; without
// a reason c.cuts and the reaches are set.
std::optional<std::string> apply_cut_rules(Tech_cut& c, const ph::Technology& tech, int64_t dbu, bool lower_h, bool upper_h, bool lower_is_pin) {
  const auto& rule = tech.cut_layers.at(c.name);
  const std::array<int64_t, 2> size{2 * int64_t(c.hx), 2 * int64_t(c.hy)};
  try {
    const auto rules = ph::compiled_cut_rules(rule, dbu);
    const int cls = rules->class_of(size);
    if (cls == ph::Cut_rule_set::illegal_orientation) {
      return "the cut of " + c.via + " lies against the ORIENT of its " + c.name + " cut class";
    }
    if (cls < 0 && !rules->classes.empty()) {
      return "the cut of " + c.via + " is in no cut class of " + c.name;
    }
    if (cls >= 0 && (rules->classes[cls].banned || rules->classes[cls].banned_alone)) {
      return "NOCUTCLASS of " + c.name + " forbids the cut class " + rules->classes[cls].name + " of " + c.via;
    }
    if (cls >= 0) {
      c.cuts = rules->classes[cls].cuts;
      c.cut_class = rules->classes[cls].name;
    }
    const auto add_note = [&](const std::string& text) { c.note += (c.note.empty() ? c.name + ": " : "; ") + text; };
    if (const auto lonely = rules->lonely_distance(cls)) {
      c.lonely = int(std::max<int64_t>(1, *lonely));
      add_note("LEF58_MAXSPACING wants another cut within " + std::to_string(*lonely) + " DBU of every " + c.via
               + "; vias left alone are counted, not repaired");
    }
    c.lower_wire_fits = !lower_is_pin;  // unless a rule below finds otherwise and the via is not used
    c.upper_wire_fits = true;
    if (!ph::has_enclosure_rules(rule) && !tech.layers.at(c.lower).rules.has_landing_rules() && !tech.layers.at(c.upper).rules.has_landing_rules()) {
      return std::nullopt;
    }
    struct Side {
      const std::string* layer;
      const ph::Rect* pad;
      bool horiz, wire;
    };
    const std::array<Side, 2> sides{
        Side{&c.lower, &c.lower_pad, lower_h, !lower_is_pin},
        Side{&c.upper, &c.upper_pad, upper_h,          true}
    };
    // Metal a landing has on both sides of the via centre: the pad, and the wire across its track.
    const auto half = [&](const Side& s) {
      const int64_t w = s.wire ? std::llround(tech.layers.at(*s.layer).width * double(dbu)) / 2 : 0;
      const int64_t x = std::llround(std::min(-s.pad->xl, s.pad->xh)), y = std::llround(std::min(-s.pad->yl, s.pad->yh));
      return std::array<int64_t, 2>{s.horiz ? x : std::max(x, w), s.horiz ? std::max(y, w) : y};
    };
    for (int above = 0; above < 2; ++above) {
      const auto& s = sides[above];
      if (!s.wire) {
        continue;  // the pin access checks the pin under each via it places
      }
      const auto& layer = tech.layers.at(*s.layer);
      const int along = s.horiz ? 0 : 1, across = 1 - along;
      const auto metal = half(s), other = half(sides[1 - above]);
      // The wire runs along its track, longer than wide by an amount that is not known here: a LENGTH alternative
      // is not counted on.
      std::array<int64_t, 2> extent;
      extent[across] = 2 * metal[across];
      extent[along] = std::max(2 * metal[along], extent[across] + 1);
      const int64_t beside = metal[across] - size[across] / 2;
      auto query = ph::landing_query(layer, dbu, {other[0] - c.hx, other[1] - c.hy}, beside);
      query.on_center_line = true;
      // A pad inside a wire that goes on to both sides has the most corners.
      const double w = std::llround(layer.width * double(dbu)) / 2, far = 1e6;
      const std::array<ph::Rect, 2> joined{
          *s.pad, s.horiz ? ph::Rect{-far,   -w, far,   w}
             : ph::Rect{  -w, -far,   w, far}
      };
      if (!ph::concave_corners_fit(rule, dbu, above == 1, {-double(c.hx), -double(c.hy), double(c.hx), double(c.hy)}, joined)) {
        return "the " + *s.layer + " wire and pad of " + c.via + " have more corners near the cut than CONCAVECORNERS of " + c.name + " allows";
      }
      std::optional<int64_t> overhang;
      const auto fit = [&] {
        overhang = ph::overhang_along(rule, dbu, size, above == 1, layer, extent, beside, query);
        return overhang.has_value();
      };
      if (!fit()) {
        // A PARALLEL statement binds only a cut with a neighbour wire in its window. When it is the one statement
        // the via cannot meet, the via stays in use and the router keeps other wires out of that window.
        if (const auto window = ph::cut_parallel_window(rule, dbu, size, above == 1)) {
          query.no_neighbour = true;
          if (fit()) {
            const auto up = [](double v) { return int(std::ceil(v - 1e-6)); };
            (above ? c.upper_keep_across : c.lower_keep_across) = int(size[across] / 2) + std::max(1, up(window->within));
            (above ? c.upper_keep_along : c.lower_keep_along) = std::max(0, int(size[along] / 2) + up(-window->length));
          } else {
            query.no_neighbour = false;
          }
        }
      }
      if (!overhang) {
        // WARNING: this accepts a via that does not meet the rule as written. An EOL statement can ask for more metal beside
        // the cut than a default wire has. The wire can still give the overhang toward its end; the side overhang is waived
        // and reported (Tech_stack::notes, the router's cut_rules_not_enforced), not enforced. Only the EOL form gets this:
        // any other statement the via cannot meet rules it out below.
        query.eol_end_overhang_only = true;
        if (!fit()) {
          return "the " + *s.layer + " wire and pad of " + c.via + " are narrower than the enclosure " + c.name + " requires";
        }
        add_note(c.via + " on a default " + *s.layer + " wire has less metal beside the cut than an EOL enclosure of the layer asks");
      }
      auto reach = size[along] / 2 + *overhang;
      // Reserve a centered wire at search time. A delivered landing can also
      // satisfy the same total length with an asymmetric run through the cut.
      // The metal at the cut is the wire, or a pad wider than the wire. A WIDTH range can name either of them.
      const auto length = std::max(ph::min_length_with_cut(layer.rules, dbu, above, c.cut_class, std::llround(layer.width * double(dbu))),
                                   ph::min_length_with_cut(layer.rules, dbu, above, c.cut_class, 2 * metal[across]));
      if (length > 2 * std::max(metal[0], metal[1])) {
        if (std::llround(layer.width * dbu) < size[across]) {
          return "MINLENGTHWITHCUT needs a wider wire through " + c.via + " on " + *s.layer;
        }
        reach = std::max(reach, (length + 1) / 2);
      }
      (above ? c.upper_reach : c.lower_reach) = reach > metal[along] ? int(reach) : 0;
    }
  } catch (const std::invalid_argument& e) {
    return "cut layer " + c.name + " has an unsupported rule: " + e.what();
  }
  return std::nullopt;
}
}  // namespace
bool Tech_cut::enclosed(const ph::Technology& tech, int64_t dbu, bool above, std::span<const ph::Rect> metal, int x, int y, std::span<const ph::Rect> others,
                        bool end_overhang_only) const {
  const ph::Rect cut{-double(hx), -double(hy), double(hx), double(hy)};
  const ph::Placed_cut at{name, cut_class, cut.translated(x, y), (above ? upper_pad : lower_pad).translated(x, y),
                          (above ? lower_pad : upper_pad).translated(x, y)};
  return ph::landing_fits(tech, dbu, at, above ? upper : lower, above, metal, others, end_overhang_only).legal;
}
namespace {
void set_cut_spacing(Tech_cut& cut, const ph::Technology& tech, int64_t dbu, Up up) {
  const auto& rule = tech.cut_layers.at(cut.name);
  double space = 0;
  for (double v : rule.spacing) {
    space = std::max(space, v);
  }
  std::optional<int64_t> table;
  int64_t conditional = 0;
  try {
    table = ph::cut_table_spacing(rule, dbu);
    const int cls = ph::compiled_cut_rules(rule, dbu)->class_of({2 * int64_t(cut.hx), 2 * int64_t(cut.hy)});
    conditional = ph::conditional_cut_spacing_bound(rule, dbu, cls);
  } catch (const std::invalid_argument& e) {
    throw std::runtime_error("cut layer " + cut.name + " has an unsupported spacing rule: " + e.what());
  }
  cut.space = std::max({up(space), static_cast<int>(table.value_or(0)), static_cast<int>(conditional)});
  if (cut.space == 0) {
    cut.space = 2 * std::max(cut.hx, cut.hy);
  }
}

// Pin shapes on routed metals above this base can also be accessed directly.
std::string pin_access_layer(const ph::Technology& tech) { return tech.routing_layers[ph::routing_stack_base(tech)]; }

using Via_entry = decltype(ph::Technology::vias)::value_type;

// The single-cut via with the least overhang across the two tracks, among those whose cut counts for the cuts the
// MINIMUMCUT of the two metals asks (a cut class can count as several). `why` receives the rule that ruled a
// candidate out when none is left.
std::optional<Tech_cut> connecting_via(const ph::Technology& tech, const std::string& lower, const std::string& upper, bool lower_h, bool upper_h, int64_t dbu,
                                       const std::vector<const Via_entry*>& choices, bool lower_is_pin, std::string& why) {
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
    if (auto reason = apply_cut_rules(c, tech, dbu, lower_h, upper_h, lower_is_pin)) {
      why = std::move(*reason);
      continue;
    }
    const int minimum_cuts = ph::minimum_cuts(tech, lower, upper, tech.layers.at(lower).width, tech.layers.at(upper).width, c.cut_class);
    if (minimum_cuts > c.cuts) {
      why = "MINIMUMCUT requires " + std::to_string(minimum_cuts) + " cuts between " + lower + " and " + upper;
      continue;
    }
    // A via that may stand alone goes before one whose cut class needs a neighbouring cut (LEF58_MAXSPACING), and a
    // via that meets its enclosures anywhere before one that needs the tracks beside it empty (PARALLEL).
    const auto rank = [](const Tech_cut& v) { return 2 * int(v.lonely > 0) + int(v.keeps_neighbours_away()); };
    if (best && (rank(c) != rank(*best) ? rank(c) > rank(*best) : score >= best_score - 1e-9)) {
      continue;
    }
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
  // For equal chains, ascending LEF order prefers the nearer metal.
  constexpr size_t max_layers = max_routed_layers;
  struct Path {
    std::pair<int, int> length{};
    size_t next = 0;
  };
  std::vector<std::array<Path, max_layers + 1>> paths(order.size());
  std::vector<std::string> blocked(order.size());  // the rule that kept a via from continuing the stack
  for (size_t i = order.size(); i-- > pin_index;) {
    const bool lower_h = i == pin_index ? out.pin_horiz : tech.layers.at(order[i]).direction == "HORIZONTAL";
    for (auto& [j, link] : links[i]) {
      const auto& metal = tech.layers.at(order[j]);
      const bool upper_h = metal.direction == "HORIZONTAL";
      if ((!upper_h && metal.direction != "VERTICAL") || !has_tracks(order[j], upper_h) || (i != pin_index && lower_h == upper_h)) {
        continue;
      }
      std::string why;
      auto via = connecting_via(tech, order[i], order[j], lower_h, upper_h, dbu, link.alternatives, i == pin_index, why);
      if (!via) {
        if (!why.empty()) {
          blocked[i] = std::move(why);
        }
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
    if (!out.cuts.back().note.empty()) {
      out.notes.push_back(out.cuts.back().note);
    }
    out.first_signal += upper < first;
    out.signal_end += upper < last;
    lower = upper;
  }
  if (!blocked[lower].empty() && out.cuts.size() < max_layers) {
    out.unused.assign(order.begin() + lower + 1, order.end());
    out.blocked = blocked[lower];
  }
  if (out.cuts.size() < required) {
    std::string stopped = blocked[lower];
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

// An upper redistribution layer can have a dense placement grid but a minimum spacing
// greater than its pitch. Its tracks cannot each carry a signal. Keep the metal for
// terminal access without advertising those tracks as global or detailed wire capacity.
// DEF tracks, where there are any, count instead of the pitch.
size_t automatic_signal_end(const ph::Technology& tech, size_t base, int64_t dbu = 1, std::span<const ph::Track> tracks = {}) {
  size_t end = tech.routing_layers.size();
  while (end > base + 3) {
    const auto& metal = tech.layers.at(tech.routing_layers[end - 1]);
    const bool horiz = metal.direction == "HORIZONTAL";
    std::vector<int64_t> at;
    for (const auto& t : tracks) {
      if (t.supported() && t.layer == tech.routing_layers[end - 1] && t.axis == (horiz ? "Y" : "X")) {
        for (int64_t i = 0; i < t.count; ++i) {
          at.push_back(t.start + i * t.step);
        }
      }
    }
    std::ranges::sort(at);
    at.erase(std::unique(at.begin(), at.end()), at.end());
    double pitch = horiz ? metal.pitch_y : metal.pitch_x;
    for (size_t i = 1; i < at.size(); ++i) {
      const double gap = double(at[i] - at[i - 1]) / double(dbu);
      pitch = i == 1 ? gap : std::min(pitch, gap);
    }
    if (pitch <= 0 || ph::ordinary_spacing(metal) <= pitch) {
      break;
    }
    --end;
  }
  return end;
}

Tech_stack connected_stack(const ph::Technology& tech, int64_t dbu, const std::function<bool(const std::string&, bool)>& has_tracks, std::string_view limits,
                           bool route_escape, std::span<const ph::Track> tracks) {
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
  auto [first, last] = signal_layer_range(order, limits);
  const size_t pin = std::ranges::find(order, out.pin_layer) - order.begin();
  if (limits.empty()) {
    last = automatic_signal_end(tech, pin, dbu, tracks);
  }
  select_connected_cuts(out, tech, dbu, has_tracks, pin, first, last, 2, route_escape);
  return out;
}
}  // namespace

std::vector<std::string> signal_routing_layers(const ph::Technology& tech, std::string_view limits) {
  const auto& order = tech.routing_layers;
  if (order.empty()) {
    return {};
  }
  // The same default as connected_stack: without route.layers the profile bounds the signal layers.
  const std::string profile_limits = limits.empty() ? profile_signal_limits(tech, pin_access_layer(tech)) : std::string{};
  if (!profile_limits.empty()) {
    limits = profile_limits;
  }
  if (limits.empty()) {
    const auto base = ph::routing_stack_base(tech);
    return {order.begin() + static_cast<std::ptrdiff_t>(base), order.begin() + static_cast<std::ptrdiff_t>(automatic_signal_end(tech, base))};
  }
  const auto [first, last] = signal_layer_range(order, limits);
  return {order.begin() + static_cast<std::ptrdiff_t>(first), order.begin() + static_cast<std::ptrdiff_t>(last)};
}

Row_pin_access::Row_pin_access(const ph::Technology& t, std::string_view route_layers) : tech(t), rules(t, ph::Floorplan{.dbu = t.dbu}) {
  const auto& order = tech.routing_layers;
  if (order.empty()) {
    return;
  }
  // route.layers bounds the top only: pin access may use the metals below its LOW layer.
  const size_t top = route_layers.empty() ? order.size() : signal_layer_range(order, route_layers).second;
  const auto has_pitch = [&](const std::string& name, bool horizontal) {
    const auto it = tech.layers.find(name);
    return it != tech.layers.end() && (horizontal ? it->second.pitch_y : it->second.pitch_x) > 0;
  };
  if (tech.vias.empty() && tech.via_rules.empty() && tech.width_via_rules.empty()) {
    // A routing-pitch-only LEF still describes direct access on its metal layers.
    wires.assign(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(top));
    return;
  }
  Tech_stack path;
  path.pin_layer = order.size() == 2 ? order.front() : pin_access_layer(tech);
  path.pin_horiz = pin_shapes_horizontal(tech, path.pin_layer);
  const auto pin = std::ranges::find(order, path.pin_layer);
  select_connected_cuts(path, tech, tech.dbu, has_pitch, size_t(pin - order.begin()), 0, top, 0, true);
  cuts = std::move(path.cuts);
  if (cuts.empty()) {
    blocked = std::move(path.blocked);
  }
  // The chain climbs: drop the vias that land above the top signal metal.
  const auto above = std::ranges::find_if(cuts, [&](const auto& cut) { return size_t(std::ranges::find(order, cut.upper) - order.begin()) >= top; });
  cuts.erase(above, cuts.end());
  if (order.size() == 2 && !cuts.empty()) {
    wires.push_back(order.front());
  }
  for (auto& cut : cuts) {
    set_cut_spacing(cut, tech, tech.dbu, {tech.dbu, ph::manufacturing_grid_dbu(tech, tech.dbu).value_or(1)});
    wires.push_back(cut.upper);
  }
}

Row_pin_access::Row_pin_access(const ph::Technology& t, std::string_view route_layers, const ph::Floorplan& fp) : Row_pin_access(t, route_layers) {
  std::array<std::vector<const ph::Track*>, 2> lattices;  // across x and across y
  for (const auto& track : fp.tracks) {
    if (const auto layer = tech.layers.find(track.layer); layer != tech.layers.end() && track.supported() && std::ranges::contains(wires, track.layer)) {
      if (const bool y = layer->second.direction == "HORIZONTAL"; track.axis == (y ? "Y" : "X")) {
        lattices[y].push_back(&track);
      }
    }
  }
  if (fp.dbu != tech.dbu || fp.rows.empty() || (lattices[0].empty() && lattices[1].empty())) {
    return;
  }
  const auto seen_from = [&](bool y, int64_t at) {
    Tracks_seen seen;
    for (const auto* track : lattices[y]) {
      seen[track->layer].push_back({((track->start - at) % track->step + track->step) % track->step, track->step});
    }
    return seen;
  };
  constexpr size_t most = 64;  // tracks and rows without a common period: any position
  const auto collect = [&](std::set<Tracks_seen>& views, std::vector<Tracks_seen>& out) {
    out.assign(views.begin(), views.end());
    if (out.size() > most) {
      out = {Tracks_seen{}};
    }
  };
  std::set<Tracks_seen> upright, flipped, along;
  std::set<std::array<int64_t, 3>> spans;
  for (const auto& row : fp.rows) {
    (row.orientation == ph::Orientation::FS || row.orientation == ph::Orientation::S ? flipped : upright).insert(seen_from(true, row.y));
    if (!spans.insert({row.x, row.step, row.count}).second) {
      continue;
    }
    const auto first = seen_from(false, row.x);
    along.insert(first);
    for (int64_t i = 1; i < row.count && along.size() <= most; ++i) {
      auto view = seen_from(false, row.x + i * row.step);
      if (view == first) {
        break;  // and so on
      }
      along.insert(std::move(view));
    }
  }
  collect(upright, rows);
  collect(flipped, flipped_rows);
  collect(along, sites);
  on_tracks = true;
}

std::vector<int> Row_pin_access::positions(const Tracks_seen& seen, const std::string& layer, double extent) {
  std::vector<int> out;
  if (const auto it = seen.find(layer); it != seen.end()) {
    for (const auto& [first, step] : it->second) {
      for (int64_t at = first; at <= extent; at += step) {
        out.push_back(int(at));
      }
    }
  }
  std::ranges::sort(out);
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

Capacity_layers derive_capacity_layers(const ph::Technology& tech, int64_t dbu, const std::function<bool(const std::string&, bool)>& has_tracks,
                                       bool route_escape, std::string_view limits, std::span<const ph::Track> tracks) {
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
  const auto path = connected_stack(tech, dbu, has_tracks, limits, route_escape, tracks);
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
  auto out = connected_stack(tech, dbu, has_tracks, limits, true, tracks);
  out.grid = int(ph::manufacturing_grid_dbu(tech, dbu).value_or(1));
  const Up up{dbu, out.grid};
  const auto at = [&](double um) { return int(std::llround(um * double(dbu))); };
  // What the oracle knows of the layers, without the cells: pairs of wires on neighbouring tracks are tried on it.
  ph::Technology metals;
  metals.layers = tech.layers;
  metals.clearance_measure = tech.clearance_measure;
  metals.manufacturing_grid = tech.manufacturing_grid;
  const auto metal_rules = std::make_shared<const ph::Signal_metal_rules>(metals, ph::Floorplan{.dbu = dbu}, true);
  const auto& oracle = *metal_rules;  // the routed DEF is judged by such a checker
  const auto wire_grid = [&](const Tech_layer& ly) {
    const auto masks = tech.layer_masks.find(ly.name);
    return Wire_grid{.layer = ly.name,
                     .horiz = ly.horiz,
                     .width = ly.w,
                     .pitch = ly.pitch,
                     .spacing = ly.spacing,
                     .shortest = ly.minlen,
                     .grid = out.grid,
                     .masks = masks == tech.layer_masks.end() ? 1 : masks->second,
                     .dbu = dbu};
  };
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
    const double spacing = ph::ordinary_spacing(layer);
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
    for (double v : after(rules, "LEF58_EOLKEEPOUT", "EXACTALIGNED")) {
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
          const auto w = ph::lef58_tokens(text);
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
    if (const auto why = oracle.unusable(name); !why.empty()) {
      out.metal_notes.push_back(name + ": " + why + "; its wires keep only the rules read here");
    } else {
      // Every other rule of a pair of wires, as distances on the tracks of this layer. Never less than the formulas above.
      const auto kept = track_rules(oracle, wire_grid(ly));
      ly.e2e = std::max(ly.e2e, kept.ends);
      ly.cs = std::max(ly.cs, kept.facing);
      ly.overlap = kept.overlap;
      ly.step = kept.step;
      ly.level = kept.level;
      for (const auto& rule : kept.broken) {
        out.metal_notes.push_back(name + ": " + rule);
      }
      // The shortest wire of every rule on a length, all longer ones being legal: area, size, step and span tables.
      const auto area_length = int(std::llround(oracle.minimum_area_length(name, ly.w, ly.w, out.grid)));
      if (area_length > ly.minlen) {  // LEF58_AREA asks more than the classic AREA
        ly.min_area = int64_t(area_length) * ly.w;
      }
      if (const auto length = oracle.wire_length(name, ly.w, ly.w, out.grid, true)) {
        const int need = int(std::llround(*length));
        ly.whole_minlen = need > std::max(ly.minlen, area_length);
        ly.minlen = std::max(ly.minlen, need);
      } else {
        out.metal_notes.push_back(name + ": no wire of the default width meets the rules on its length");
      }
      ly.polygon_area = int64_t(std::ceil(oracle.polygon_area(name)));
      ly.boundary = int(std::ceil(oracle.boundary_strip(name)));
      for (const auto& [from, to] : oracle.end_bands(name)) {
        ly.end_bands.emplace_back(int(std::ceil(from)), int(std::ceil(to)));
      }
      for (const auto& rule : oracle.unchecked(name)) {
        out.metal_notes.push_back(name + ": " + rule + " is read but not checked");
      }
    }
    // Spacing from wider metal: the largest entry of the width tables, and never less than a wire width more.
    double wide = 0;
    for (const auto& table : rules.parallel) {
      if (table.wrong_direction) {
        continue;  // about the ends of wires, not about what lies beside them
      }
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
      if (table.wrong_direction) {
        continue;
      }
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
    const auto sideways = std::ranges::count_if(rules.parallel, [](const auto& table) { return !table.wrong_direction; });
    if (const auto* only = rules.plain_parallel(); only && sideways == 1 && only->lengths.size() > 1) {
      const auto& table = *only;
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
      out.layers[k].ext = std::max(out.layers[k].ext, (c.upper_reach + out.grid - 1) / out.grid * out.grid);
      if (k > 0) {
        take(out.layers[k - 1], c.lower_pad);
        out.layers[k - 1].ext = std::max(out.layers[k - 1].ext, (c.lower_reach + out.grid - 1) / out.grid * out.grid);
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
    std::erase(out.notes, out.cuts.back().note);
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
  std::erase_if(out.metal_notes, [&](const std::string& note) {  // of the layers left out above
    return std::ranges::none_of(out.layers, [&](const Tech_layer& ly) { return note.starts_with(ly.name + ":"); });
  });
  // A wire with a via pad wider than itself is not a rectangle.
  for (auto& ly : out.layers) {
    if (ly.bump <= 0) {
      continue;
    }
    // The rule on the area of such metal holds for every wire: hardly any is without a via.
    if (ly.polygon_area > ly.min_area) {
      const int64_t slice = int64_t(ly.w) * out.grid;
      ly.min_area = ly.polygon_area;
      ly.minlen = std::max(ly.minlen, int((ly.polygon_area + slice - 1) / slice) * out.grid);
    }
    // The steps between a pad and the wire: inside a wire there is no choice, at its end the wire can go on far enough.
    const auto& rules = tech.layers.at(ly.name).rules;
    if (rules.min_step.empty()) {
      continue;
    }
    double longest_step = 0;
    for (const auto& rule : rules.min_step) {
      longest_step = std::max(longest_step, rule.distance);
    }
    const int far = up(longest_step) + 4 * std::max({ly.minlen, ly.ext, ly.pitch});
    std::vector<const Tech_cut*> vias;  // with a pad on this layer that is no trouble inside a wire
    const auto legal = [&](const Tech_cut& cut, int past) {
      const double half = ly.w / 2.;
      const auto wire = ly.horiz ? ph::Rect{-double(far), -half, double(past), half} : ph::Rect{-half, -double(far), half, double(past)};
      const auto outline = ph::metal_outlines(std::array{wire, cut.upper == ly.name ? cut.upper_pad : cut.lower_pad});
      return std::ranges::none_of(outline.contours, [&](const auto& c) { return ph::broken_min_step(rules, dbu, c) != nullptr; });
    };
    for (size_t k = 0; k < out.cuts.size(); ++k) {
      const auto& cut = out.cuts[k];
      if (cut.upper != ly.name && (k == 0 || cut.lower != ly.name)) {
        continue;
      }
      if (legal(cut, far)) {
        vias.push_back(&cut);
      } else {
        out.metal_notes.push_back(ly.name + ": minimum step between the pad of " + cut.via + " and the wire");
      }
    }
    const auto all_legal = [&](int past) { return std::ranges::all_of(vias, [&](const auto* cut) { return legal(*cut, past); }); };
    // Ends this far past `ext` are as good as ends far away: every pad is shorter than `ext`.
    const int last = ly.ext + up(longest_step) + out.grid;
    int past = last;
    while (past - out.grid >= ly.ext && all_legal(past - out.grid)) {
      past -= out.grid;
    }
    if (past > ly.ext) {
      int end = ly.ext;
      while (!all_legal(end)) {
        end += out.grid;
      }
      ly.ext = end;
      ly.jut = std::max(0, past - end);
    }
  }
  // The corners of the pads, beside the next track. Everything else about a pad next to a wire is ordinary spacing.
  for (auto& ly : out.layers) {
    if (ly.bump <= 0 || !oracle.unusable(ly.name).empty()) {
      continue;
    }
    std::vector<ph::Rect> metal;
    for (size_t k = 0; k < out.cuts.size(); ++k) {
      if (out.cuts[k].upper == ly.name) {
        metal.push_back(out.cuts[k].upper_pad);
      } else if (k > 0 && out.cuts[k].lower == ly.name) {
        metal.push_back(out.cuts[k].lower_pad);
      }
    }
    const auto kept = pad_rules(oracle, wire_grid(ly), metal, ly.ext);
    ly.pad_end = kept.line_end;
    ly.pad_pad = kept.pad;
    if (ly.pad_end.any() || ly.pad_pad.any()) {
      ly.legal = [metal_rules, name = ly.name](const ph::Rect& a, const ph::Rect& b) { return metal_rules->spacing({name, a}, {name, b}).legal; };
    }
    for (const auto& rule : kept.broken) {
      out.metal_notes.push_back(ly.name + ": " + rule);
    }
  }
  // Inter-layer cut spacing: the rule of a cut layer against the cut layer below it, for the two vias of the stack.
  for (size_t k = 0; k < out.cuts.size(); ++k) {
    auto& c = out.cuts[k];
    const auto& rule = tech.cut_layers.at(c.name);
    if (!ph::has_cut_cross_rules(rule)) {
      continue;
    }
    try {
      for (const auto& other : ph::cut_cross_layers(rule, dbu)) {
        if (k > 0 && other == out.cuts[k - 1].name) {
          const auto& lower = out.cuts[k - 1];
          c.below = ph::cut_cross_spacing(rule, other, tech.cut_layers.at(other), dbu, std::array<int64_t, 2>{2 * int64_t(c.hx), 2 * int64_t(c.hy)},
                                          std::array<int64_t, 2>{2 * int64_t(lower.hx), 2 * int64_t(lower.hy)});
          continue;
        }
        const bool is_cut = tech.cut_layers.contains(other);
        // Left: the cut layer under the pin metal, whose cuts are inside the cells.
        if (is_cut && k == 0 && std::ranges::none_of(out.cuts, [&](const Tech_cut& o) { return o.name == other; })) {
          continue;
        }
        const auto why = is_cut ? ", which is not the cut layer below it" : ", which is not a cut layer";
        if (std::ranges::any_of(ph::compiled_cut_rules(rule, dbu)->cross_tables, [&](const auto& table) { return table.layer == other; })) {
          throw std::runtime_error("cut layer " + c.name + " has a spacing table against " + other + why);
        }
        // WARNING: SPACING ... LAYER against a metal, or a cut layer further down, is not enforced: the router
        // compares the cuts of neighbouring cut layers only. Reported with the rules the vias do not meet.
        out.notes.push_back(c.name + ": SPACING against " + other + why + ", is not enforced");
      }
    } catch (const std::invalid_argument& e) {
      throw std::runtime_error("cut layer " + c.name + " has an unsupported spacing rule: " + e.what());
    }
  }
  // A depth of one is exactly a pairwise exclusion on adjacent transitions.
  // Larger limits require history across transitions and are checked in the delivered geometry.
  if (const auto& stack = tech.max_via_stack; stack && stack->limit == 1) {
    const auto& order = tech.routing_layers;
    const auto lo = stack->bottom.empty() ? order.begin() : std::ranges::find(order, stack->bottom);
    const auto hi = stack->top.empty() ? order.end() : std::ranges::find(order, stack->top);
    for (size_t k = 1; k < out.cuts.size(); ++k) {
      auto& c = out.cuts[k];
      if (std::ranges::find(order, out.cuts[k - 1].lower) >= lo && std::ranges::find(order, c.upper) <= hi) {
        c.below.stack = false;
        if (!c.below.same_net) {
          c.below.same_net = ph::Cut_cross_spacing::Distances{};
        }
      }
    }
  }
  // Keep the full geometry for existing pins, obstructions, and verification even when search is restricted.
  out.signal_end = std::min(out.signal_end, int(out.layers.size()));
  if (out.signal_end - out.first_signal < 2) {
    throw std::runtime_error("route.layers " + std::string(limits) + " has fewer than two connected signal-routing layers");
  }
  return out;
}
}  // namespace livehd::routing
