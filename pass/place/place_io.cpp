// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "place_internal.hpp"

// Rows and IO pins of the placement frame.
namespace livehd::placement {
std::vector<std::string> Options::io_layer_names(const physical::Technology& tech) const {
  if (io_layers.empty()) {
    return {};
  }
  const auto signal = routing::signal_routing_layers(tech, legroute_options.route_layers);
  const auto& range = io_layers;
  const auto split = range.find(':');
  const auto lo = std::ranges::find(signal, range.substr(0, split));
  const auto hi = split == range.npos ? signal.end() : std::ranges::find(signal, range.substr(split + 1));
  if (lo == signal.end() || hi == signal.end() || lo >= hi) {
    throw std::invalid_argument("synth.route.io_layers must be an ordered LOW:HIGH range within the active signal layers: " + range);
  }
  bool h = false, v = false;
  for (auto it = lo; it <= hi; ++it) {
    const auto& layer = tech.layers.at(*it);
    if ((layer.direction != "VERTICAL" && layer.direction != "HORIZONTAL") || !(layer.width > 0)) {
      throw std::invalid_argument("synth.route.io_layers requires a routing direction and positive width on " + *it);
    }
    h |= layer.direction == "HORIZONTAL";
    v |= layer.direction == "VERTICAL";
  }
  if (!h || !v) {
    throw std::invalid_argument("synth.route.io_layers requires both horizontal and vertical layers: " + range);
  }
  return {lo, std::next(hi)};
}

namespace {
void validate_rows(const ph::Technology& tech, ph::Floorplan& fp) {
  if (fp.dbu != tech.dbu || fp.rows.empty()) {
    throw std::runtime_error("DEF needs rows and the same DBU as LEF");
  }
  std::sort(fp.rows.begin(), fp.rows.end(), [](const auto& a, const auto& b) { return a.y < b.y; });
  const auto& first = fp.rows.front();
  const auto it = tech.sites.find(first.site);
  if (it == tech.sites.end()) {
    throw std::runtime_error("DEF row SITE missing from LEF: " + first.site);
  }
  const auto sw = std::llround(it->second.width * tech.dbu), rh = std::llround(it->second.height * tech.dbu);
  for (size_t i = 0; i < fp.rows.size(); ++i) {
    const auto& r = fp.rows[i];
    const auto s = tech.sites.find(r.site);
    if (s == tech.sites.end() || std::llround(s->second.width * tech.dbu) != sw || std::llround(s->second.height * tech.dbu) != rh || r.count != first.count
        || r.x != first.x || r.step != sw || r.y != first.y + static_cast<int64_t>(i) * rh
        || (r.orientation != Orientation::N && r.orientation != Orientation::FS)) {
      throw std::runtime_error("floorplan requires contiguous equal-width N/FS rows; row gaps and rotated rows are unsupported");
    }
    if (r.x < fp.die.xl || r.y < fp.die.yl || r.x + r.count * r.step > fp.die.xh || r.y + rh > fp.die.yh) {
      throw std::runtime_error("DEF rows outside DIEAREA");
    }
  }
}
}  // namespace
namespace place_impl {
std::shared_ptr<const Input_row_frame> prepare_rows(const ph::Technology& tech, ph::Floorplan& fp, std::vector<ph::Component> physical_cells) {
  auto rows = fp.rows;
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.y < b.y; });
  bool rectangular = !rows.empty() && tech.sites.contains(rows.front().site);
  if (rectangular) {
    const auto& first = rows.front();
    const auto rh = std::llround(tech.sites.at(first.site).height * tech.dbu);
    for (size_t i = 0; i < rows.size(); ++i) {
      const auto& row = rows[i];
      rectangular &= row.x == first.x && row.count == first.count && row.y == first.y + static_cast<int64_t>(i) * rh;
    }
  }
  if (rectangular && physical_cells.empty()) {
    validate_rows(tech, fp);
    return {};
  }
  // The shared adapter validates the lattice and turns absent sites into hard
  // exclusions. Keep these masks private: original rows encode them in DEF.
  auto original = std::make_shared<Input_row_frame>();
  if (rectangular) {
    original->rows = fp.rows;
    original->blockages = fp.blockages;
  } else {
    ph::Floorplan solver;
    try {
      solver = ph::rectangular_placement_frame(fp, tech, &original->routing_gaps);
    } catch (const std::invalid_argument& error) {
      throw std::runtime_error(error.what());  // Preserve the placer import error contract.
    }
    original->rows = std::move(fp.rows);
    original->blockages = std::move(fp.blockages);
    fp.rows = std::move(solver.rows);
    fp.blockages = std::move(solver.blockages);
  }
  // Fixed taps and spacers have no signal node. Reserve their sites in the
  // solver and restore their actual masters and poses in physical frames.
  if (!physical_cells.empty()) {
    auto& obstacles = fp.blockages.emplace_back().rectangles;
    for (auto& cell : physical_cells) {
      const auto& master = tech.macros.at(cell.macro);
      auto& p = cell.place;
      p.width = std::llround(master.width * tech.dbu);
      p.height = std::llround(master.height * tech.dbu);
      if (ph::swaps_axes(p.orientation)) {
        std::swap(p.width, p.height);
      }
      obstacles.push_back({double(p.x), double(p.y), double(p.x + p.width), double(p.y + p.height)});
    }
    original->physical_cells = std::move(physical_cells);
  }
  validate_rows(tech, fp);
  return original;
}
// Pitch floor for automatic edge pins: about a quarter of each movable pin's share of the die perimeter, capped
// at 20 signal tracks, for designs with at least 64 movable pins. A wide bus then spans its edge instead of packing every
// track, so the logic and the hold/repair buffers it pulls in are not piled into a few microns at the die edge.
// Shared by the initial assignment and the floorplan pin adjustment.
double io_spread_dbu(const ph::Floorplan& fp, double signal_pitch_dbu) {
  size_t movable = 0;
  for (const auto& t : fp.terminals) {
    movable += movable_io(t);
  }
  // A handful of pins never crowds an edge; spreading them only pushes pins onto other edges (a tiny design's GP
  // then pulls its few cells three ways). Spread wide pin sets only.
  if (movable < Io_spread_policy::wide_count || fp.die.empty()) {
    return 0;
  }
  const double perimeter = 2 * ((fp.die.xh - fp.die.xl) + (fp.die.yh - fp.die.yl));
  return std::min(Io_spread_policy::max_pitch_tracks * signal_pitch_dbu, Io_spread_policy::share * perimeter / double(movable));
}
std::pair<std::string, std::string> automatic_io_layers(const ph::Technology& tech, const Options& options) {
  // A profile-free signal range starts at the cell pin metal. The detail router
  // reaches cell pins there by via, but needs an actual track for an edge port.
  // Keep the original range for a shallow stack without a crossing pair above it.
  auto signal = routing::signal_routing_layers(tech, options.legroute_options.route_layers);
  const auto is_h = [&](const auto& name) { return tech.layers.at(name).direction == "HORIZONTAL"; };
  const auto is_v = [&](const auto& name) { return tech.layers.at(name).direction == "VERTICAL"; };
  if (signal.size() > 2) {
    const auto base = std::ranges::find(signal, tech.routing_layers[ph::routing_stack_base(tech)]);
    if (base != signal.end() && std::any_of(std::next(base), signal.end(), is_h) && std::any_of(std::next(base), signal.end(), is_v)) {
      signal.erase(signal.begin(), std::next(base));
    }
  }
  // Prefer the next vertical layer after the horizontal one. On a short
  // vertical-first stack the only available vertical layer can be below it.
  const auto horizontal = std::ranges::find_if(signal, is_h);
  std::string layer = horizontal == signal.end() ? "" : *horizontal;
  auto vertical = horizontal == signal.end() ? signal.end() : std::find_if(std::next(horizontal), signal.end(), is_v);
  if (vertical == signal.end()) {
    vertical = std::ranges::find_if(signal, is_v);
  }
  std::string vertical_layer = vertical == signal.end() ? layer : *vertical;
  // Prefer the supplied pair when both layers belong to the active signal stack.
  if (tech.policy) {
    const auto& profile = *tech.policy;
    const auto is = [&](const std::string& name, const char* direction) {
      const auto it = tech.layers.find(name);
      return it != tech.layers.end() && it->second.direction == direction && std::ranges::find(signal, name) != signal.end();
    };
    if (is(profile.io_pin_layers[0], "HORIZONTAL") && is(profile.io_pin_layers[1], "VERTICAL")) {
      layer = profile.io_pin_layers[0];
      vertical_layer = profile.io_pin_layers[1];
    }
  }
  return {layer, vertical_layer};
}
void set_auto_terminal_shape(ph::Terminal& t, const ph::Rect& die, const ph::Technology& tech, const std::pair<std::string, std::string>& layers) {
  const auto& selected_layer = t.y == die.yl || t.y == die.yh ? layers.second : layers.first;
  if (!selected_layer.empty()) {
    const double half = std::max(1.0, std::round(tech.layers.at(selected_layer).width * tech.dbu / 2));
    t.shapes = {
        {selected_layer, {-half, -half, half, half}}
    };
  }
}
std::vector<Io_bank> io_banks(const ph::Technology& tech, const Options& options) {
  if (options.io_layers.empty()) {
    const auto [horizontal, vertical] = automatic_io_layers(tech, options);
    return {
        {  vertical,  true},
        {horizontal, false}
    };  // Preserve the default X-then-Y slot order.
  }
  std::vector<Io_bank> banks;
  for (auto& name : options.io_layer_names(tech)) {
    const bool vertical = tech.layers.at(name).direction == "VERTICAL";
    banks.push_back({std::move(name), vertical});
  }
  return banks;
}

// A pin without a legal landing on the routing tracks leaves its net open wherever the cell goes. Name it before placing.
void warn_pins_off_tracks(const View& v, const ph::Technology& tech, std::string_view route_layers) {
  const routing::Row_pin_access access(tech, route_layers, v.fp);
  struct Off_pin {
    std::string why;
    size_t nets = 0;
  };
  std::map<std::string, std::map<std::string, Off_pin>> off;  // by cell type and pin
  absl::flat_hash_map<Name, const std::string*> types;        // of the instances concerned
  for (const auto& cell : v.cells) {
    const auto& type = cell.macro.str();
    const auto [entry, added] = off.try_emplace(type);
    if (const auto& macro = tech.macros.at(type); added && macro.klass.starts_with("CORE")) {
      for (const auto& [name, pin] : macro.pins) {
        if (auto why = pin.use == "POWER" || pin.use == "GROUND" ? std::string{} : access.refusal(macro, {{name}}); !why.empty()) {
          entry->second[name].why = std::move(why);
        }
      }
    }
    if (!entry->second.empty()) {
      types.emplace(cell.name, &entry->first);
    }
  }
  if (types.empty()) {
    return;
  }
  size_t nets = 0;
  const auto count = [&](const Endpoint& e) {
    if (const auto type = types.find(e.instance); type != types.end()) {
      auto& pins = off.at(*type->second);
      if (const auto pin = pins.find(e.pin.str()); pin != pins.end()) {
        ++pin->second.nets;
        return true;
      }
    }
    return false;
  };
  for (const auto& [driver, sinks] : v.nets) {
    bool open = !sinks.empty() && count(driver);
    for (const auto& sink : sinks) {
      open |= count(sink);
    }
    nets += open;
  }
  std::vector<std::pair<size_t, std::string>> worst;
  for (const auto& [type, pins] : off) {
    for (const auto& [name, pin] : pins) {
      if (pin.nets) {
        worst.emplace_back(pin.nets, std::format("{} on {} nets, {}", type, pin.nets, pin.why));
      }
    }
  }
  if (worst.empty()) {
    return;
  }
  std::ranges::sort(worst, [](const auto& a, const auto& b) { return std::tie(b.first, a.second) < std::tie(a.first, b.second); });
  constexpr size_t shown = 3;
  std::string list;
  for (const auto& [n, text] : worst | std::views::take(shown)) {
    list += (list.empty() ? "" : "; ") + text;
  }
  livehd::diag::warn("pass.place", "pin-off-tracks", "unsupported")
      .msg("{} of {} nets have a pin that no via or wire on the routing tracks reaches legally; they will stay open or break a rule: {}{}", nets, v.nets.size(),
           list, worst.size() > shown ? std::format("; and {} more pins", worst.size() - shown) : "")
      .hint("check the tracks of the technology (synth.place.tracks) and the named rule")
      .emit();
}

// macro.fixed_access=any keeps a macro where the floorplan fixed it. Its pins beside the tracks need a jog or a wider via.
void warn_macros_off_tracks(const View& v, const ph::Technology& tech) {
  std::vector<ph::Component> fixed;
  for (const auto& cell : v.cells) {
    if ((cell.place.status == Status::FIXED || cell.place.status == Status::LOCKED) && ph::hard_macro(tech.macros.at(cell.macro))) {
      fixed.push_back({cell.name, cell.macro, cell.place});
    }
  }
  auto missed = fixed_macros_off_track(tech, v.fp, fixed);
  if (missed.empty()) {
    return;
  }
  std::ranges::sort(missed, [](const auto& a, const auto& b) { return std::tie(b.second, a.first) < std::tie(a.second, b.first); });
  size_t pins = 0;
  for (const auto& entry : missed) {
    pins += entry.second;
  }
  constexpr size_t shown = 3;
  std::string list;
  for (const auto& [name, count] : missed | std::views::take(shown)) {
    list += std::format("{}{} ({} pins)", list.empty() ? "" : ", ", name, count);
  }
  livehd::diag::warn("pass.place", "macro-pin-off-tracks", "unsupported")
      .msg("{} signal pins on {} of {} fixed macros miss every routing track: {}{}", pins, missed.size(), fixed.size(), list,
           missed.size() > shown ? std::format(" and {} more", missed.size() - shown) : "")
      .hint("a router that lands only on tracks leaves these pins open; route with one that can reach a pin beside them")
      .emit();
}

std::vector<Io_slot> available_io_slots(const View& v, const ph::Technology& tech, const Options& options) {
  const auto& l = v.design.layout;
  const double pitch = std::min(l.site_width, l.row_height);
  const auto banks = io_banks(tech, options);
  // Spacing like OpenROAD's place_pins defaults: two tracks between pins and no pin within 15 tracks (at most
  // 40 signal tracks) of a corner. A wide bus must also SPAN its edge rather than pack every second track: with a few hundred
  // pins next to each other the logic and the hold/repair buffers they pull in pile up in a strip a few microns
  // long at the die edge (vortex: 115 pins in 12 um, thousands of ORFS hold buffers that did not legalize); see
  // io_spread_dbu. The spacing relaxes step by step when the edges cannot hold every pin.
  const auto& die = v.fp.die;
  size_t movable = 0;
  std::vector<const ph::Terminal*> fixed_x;
  for (size_t i = 0; i < v.fp.terminals.size(); ++i) {
    const auto& terminal = v.fp.terminals[i];
    if (!movable_io(terminal)) {
      fixed_x.push_back(&terminal);
    } else {
      ++movable;
    }
  }

  auto fixed_y = fixed_x;
  std::ranges::sort(fixed_x, {}, &ph::Terminal::x);
  std::ranges::sort(fixed_y, {}, &ph::Terminal::y);
  const double signal_pitch_dbu = ph::signal_track_pitch(tech) * tech.dbu;
  const double spread = options.io_spread ? io_spread_dbu(v.fp, signal_pitch_dbu) : 0;
  const std::array<Io_slot_spacing, 4> ladder = {
      Io_slot_spacing{.min_tracks = Io_spread_policy::tracks,
                      .corner_tracks = Io_spread_policy::corner_tracks,
                      .corner_cap = Io_spread_policy::max_corner_tracks * signal_pitch_dbu,
                      .spread_dbu = spread},
      Io_slot_spacing{.min_tracks = Io_spread_policy::tracks,
                      .corner_tracks = Io_spread_policy::corner_tracks,
                      .corner_cap = Io_spread_policy::max_corner_tracks * signal_pitch_dbu,
                      .spread_dbu = 0},
      Io_slot_spacing{.min_tracks = Io_spread_policy::tracks, .corner_tracks = 0, .corner_cap = 0, .spread_dbu = 0},
      Io_slot_spacing{}
  };
  const auto available_slots = [&](const Io_slot_spacing& policy) {
    auto slots = io_track_slots(tech, v.fp, banks, pitch, !options.io_layers.empty(), policy);
    // A left/right pin's stub runs inward on its own track: skip the tracks whose first stretch (about a placement
    // tile) runs into supply metal on the pin layer (the power grid's via landings sit on every rail row there).
    if (!v.fp.special_nets.empty()) {
      const auto all_slots = slots;
      for (const auto& [layer, vertical] : banks) {
        if (vertical || layer.empty()) {
          continue;
        }
        const auto& L = tech.layers.at(layer);
        const double half = std::round(L.width * tech.dbu / 2);
        const double lpitch = L.direction == "HORIZONTAL" ? L.pitch_y : L.pitch_x;
        const double spacing = std::max(0.0, std::round((lpitch - L.width) * tech.dbu));
        const double corridor = 5 * l.row_height;
        std::vector<ph::Rect> supply;
        for (const auto& net : v.fp.special_nets) {
          try {
            for (const auto& shape : ph::route_geometry(tech, v.fp, net, true)) {
              if (shape.layer == layer && (shape.rect.xl < v.fp.die.xl + corridor || shape.rect.xh > v.fp.die.xh - corridor)) {
                supply.push_back(shape.rect);
              }
            }
          } catch (const std::exception&) {
            // unreadable supply geometry: keep every slot (the router still checks the stub)
          }
        }
        std::erase_if(slots, [&](const auto& slot) {
          if (slot.layer != layer) {
            return false;
          }
          const bool left = slot.x == v.fp.die.xl, right = slot.x == v.fp.die.xh;
          if (!left && !right) {
            return false;
          }
          return std::ranges::any_of(supply, [&](const ph::Rect& r) {
            const bool near = left ? r.xl < v.fp.die.xl + corridor : r.xh > v.fp.die.xh - corridor;
            return near && r.yl < slot.y + half + spacing && r.yh > slot.y - half - spacing;
          });
        });
      }
      if (slots.size() < v.fp.terminals.size()) {
        slots = all_slots;  // the supply filter is a preference: never leave fewer slots than pins
      }
    }
    if (!fixed_x.empty()) {
      std::erase_if(slots, [&](const auto& slot) {
        const bool vertical_edge = slot.x == die.xl || slot.x == die.xh;
        const auto& fixed = vertical_edge ? fixed_y : fixed_x;
        const double along_slot = vertical_edge ? slot.y : slot.x;
        const auto along_terminal = [&](const ph::Terminal* terminal) { return vertical_edge ? terminal->y : terminal->x; };
        const auto first = std::ranges::lower_bound(fixed, along_slot - pitch / 2, {}, along_terminal);
        for (auto it = first; it != fixed.end() && along_terminal(*it) < along_slot + pitch / 2; ++it) {
          if (!options.io_layers.empty() && !(*it)->shapes.empty()
              && std::ranges::none_of((*it)->shapes, [&](const auto& shape) { return shape.layer == slot.layer; })) {
            continue;
          }
          if (std::abs((*it)->x - slot.x) + std::abs((*it)->y - slot.y) < pitch / 2) {
            return true;
          }
        }
        return false;
      });
    }
    return slots;
  };
  std::vector<Io_slot> slots;
  for (const auto& spacing : ladder) {
    if (!options.io_spread && spacing.min_tracks > 1) {
      continue;
    }
    slots = available_slots(spacing);
    if (slots.size() >= movable) {
      break;
    }
  }
  if (slots.size() < movable) {
    throw std::runtime_error("not enough die-edge slots for IO pins; enlarge the floorplan");
  }
  return slots;
}
// Pin assignment minimizes distance to the cell-pin centroids on ordinary designs.
void assign_io(View& v, const ph::Technology& tech, const Options& options, bool preserve_seed_order) {
  std::vector<size_t> movable;
  for (size_t i = 0; i < v.fp.terminals.size(); ++i) {
    if (movable_io(v.fp.terminals[i])) {
      movable.push_back(i);
    }
  }
  if (movable.empty()) {
    return;
  }
  auto slots = available_io_slots(v, tech, options);
  const auto& l = v.design.layout;
  const auto& die = v.fp.die;
  const auto install_slot = [&](ph::Terminal& t, const Io_slot& slot) {
    slot.install(t);
    t.status = Status::PLACED;
  };
  const double width = die.xh - die.xl, height = die.yh - die.yl;
  const auto along = [&](double x, double y) {
    if (x == die.xl) {
      return double(y - die.yl);
    }
    if (y == die.yh) {
      return height + x - die.xl;
    }
    if (x == die.xh) {
      return height + width + die.yh - y;
    }
    return 2 * height + width + die.xh - x;
  };
  const auto assign_perimeter = [&](const auto& pin_position) {
    const auto position = [&](const auto& slot) { return along(slot.x, slot.y); };
    std::stable_sort(movable.begin(), movable.end(), [&](auto i, auto j) { return pin_position(i) < pin_position(j); });
    std::ranges::sort(slots, {}, [&](const auto& slot) { return std::pair{position(slot), std::string_view(slot.layer)}; });
    auto first = slots.begin();
    for (size_t i = 0; i < movable.size(); ++i) {
      // Leave one slot available for each following bit.
      const auto last = slots.end() - (movable.size() - i - 1);
      const auto target = pin_position(movable[i]);
      auto best = std::lower_bound(first, last, target, [&](const auto& slot, double at) { return position(slot) < at; });
      if (best == last || (best != first && target - position(best[-1]) <= position(*best) - target)) {
        --best;
      }
      install_slot(v.fp.terminals[movable[i]], *best);
      first = best + 1;
    }
  };
  if (preserve_seed_order) {
    // The chunk producer has perimeter seeds, but no placed cell centroids yet.
    // Keep their cyclic bus order while snapping each signal to an available track.
    assign_perimeter([&](size_t pin) {
      const auto& terminal = v.fp.terminals[pin];
      return along(terminal.x, terminal.y);
    });
    return;
  }
  std::vector<std::pair<double, double>> centers(v.fp.terminals.size(), {(l.xl + l.xh) / 2, (l.yl + l.yh) / 2});
  // One pass over the nets: accumulate every touching net's cell pins per terminal.
  std::vector<std::tuple<double, double, int>> sums(v.fp.terminals.size());
  for (size_t net = 0; net < v.drivers.size(); ++net) {
    if (!v.design.net_mask[net]) {
      continue;
    }
    const int begin = v.design.flat_net2pin_start[net], end = v.design.flat_net2pin_start[net + 1];
    double x = 0, y = 0;
    int count = 0;
    for (int p = begin; p < end; ++p) {
      const int node = v.design.pin2node[p];
      if (node < static_cast<int>(v.cells.size())) {
        x += v.design.node_x[node] + v.design.pin_offset_x[p];
        y += v.design.node_y[node] + v.design.pin_offset_y[p];
        ++count;
      }
    }
    for (int p = begin; p < end; ++p) {
      const int node = v.design.pin2node[p];
      if (node >= static_cast<int>(v.terminal_begin)) {
        auto& [sx, sy, sc] = sums[node - v.terminal_begin];
        sx += x;
        sy += y;
        sc += count;
      }
    }
  }
  for (const auto terminal : movable) {
    if (const auto& [x, y, count] = sums[terminal]; count) {
      centers[terminal] = {x / count, y / count};
    }
  }
  // An augmenting-path search needs at least one slot scan per pin. Bound that
  // cost for very large interfaces by assigning projected centroids in perimeter order.
  constexpr size_t max_dense_pair_costs = 1'000'000'000;
  if (slots.size() > max_dense_pair_costs / movable.size()) {
    livehd::diag::warn("pass.place", "io-perimeter-assignment", "unsupported")
        .msg("assigning {} I/O pins to {} slots in projected perimeter order", movable.size(), slots.size())
        .emit();
    assign_perimeter([&](size_t pin) {
      const auto [cx, cy] = centers[pin];
      const double x = std::clamp(cx, double(die.xl), double(die.xh));
      const double y = std::clamp(cy, double(die.yl), double(die.yh));
      const std::array distances{x - die.xl, die.yh - y, die.xh - x, y - die.yl};
      const auto nearest = std::ranges::min_element(distances) - distances.begin();
      const std::array positions{along(die.xl, y), along(x, die.yh), along(die.xh, y), along(x, die.yl)};
      return positions[nearest];
    });
    return;
  }
  // Detour around the hard macros between a slot and the pin's logic (zero without macros or with the option off).
  auto blockers = options.io_macro_detour ? pin_blockers(v.design, lef_track_capacity(tech)) : Pin_blockers{};
  const size_t n = movable.size(), m = slots.size();
  // Skip the detour evaluation at slots that cannot be in a macro's shadow.
  std::vector<bool> shadowed(m);
  for (size_t j = 0; j < m && !blockers.boxes.empty(); ++j) {
    const double x = slots[j].x, y = slots[j].y;
    const bool side = std::min(std::abs(x - v.fp.die.xl), std::abs(v.fp.die.xh - x)) <= std::min(std::abs(y - v.fp.die.yl), std::abs(v.fp.die.yh - y));
    shadowed[j] = std::ranges::any_of(blockers.boxes, [&](const auto& b) { return side ? b.yl < y && y < b.yh : b.xl < x && x < b.xh; });
  }
  const Pin_detour_index detour(std::move(blockers), v.fp.die);
  std::vector<double> u(n + 1), w(m + 1);
  std::vector<size_t> p(m + 1), way(m + 1);
  for (size_t i = 1; i <= n; ++i) {
    p[0] = i;
    size_t j0 = 0;
    std::vector<double> minv(m + 1, std::numeric_limits<double>::infinity());
    std::vector<bool> used(m + 1);
    do {
      used[j0] = true;
      size_t i0 = p[j0], j1 = 0;
      double delta = std::numeric_limits<double>::infinity();
      for (size_t j = 1; j <= m; ++j) {
        if (!used[j]) {
          auto [cx, cy] = centers[movable[i0 - 1]];
          double cur = std::abs(cx - slots[j - 1].x) + std::abs(cy - slots[j - 1].y) - u[i0] - w[j]
                       + (shadowed[j - 1] ? detour(slots[j - 1].x, slots[j - 1].y, cx, cy, cx, cy) : 0);
          if (cur < minv[j]) {
            minv[j] = cur;
            way[j] = j0;
          }
          if (minv[j] < delta) {
            delta = minv[j];
            j1 = j;
          }
        }
      }
      for (size_t j = 0; j <= m; ++j) {
        if (used[j]) {
          u[p[j]] += delta;
          w[j] -= delta;
        } else {
          minv[j] -= delta;
        }
      }
      j0 = j1;
    } while (p[j0]);
    do {
      size_t j1 = way[j0];
      p[j0] = p[j1];
      j0 = j1;
    } while (j0);
  }
  for (size_t j = 1; j <= m; ++j) {
    if (p[j]) {
      install_slot(v.fp.terminals[movable[p[j] - 1]], slots[j - 1]);
    }
  }
}
dp::RoutePolicy route_policy(const Options& options, const Stage_route& stage) {
  auto policy = stage.policy;
  const auto model = stage.model == "inherit" ? options.route_model : stage.model;
  policy.model = dp::route_model_from_name(model);
  policy.degree = options.route_degree;
  policy.accuracy = options.route_accuracy;
  dp::validate_route_policy(policy);
  return policy;
}
}  // namespace place_impl
}  // namespace livehd::placement
