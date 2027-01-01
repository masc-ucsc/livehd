// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/index_union_find.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/routing_occupancy.hpp"
#include "inou/lefdef/routing_rules.hpp"
#include "power_grid.hpp"
#include "power_grid_stacks.hpp"
#include "power_grid_vias.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

namespace livehd::placement {
namespace {
namespace ph = physical;
std::array<int64_t, 2> size(const ph::Rect& r) { return {std::llround(r.xh - r.xl), std::llround(r.yh - r.yl)}; }
ph::Route_path wire_path(const Pg_metal& s, const ph::Technology& tech, const std::string& shape) {
  const bool horizontal = s.followpin || tech.layers.at(s.layer).direction == "HORIZONTAL";
  ph::Route_path p;
  p.layer = s.layer;
  p.shape = shape;
  if (horizontal) {
    p.width = std::llround(s.rect.yh - s.rect.yl);
    const auto y = std::llround((s.rect.yh + s.rect.yl) / 2);
    p.steps = {
        ph::Route_point{std::llround(s.rect.xl), y, {}},
        ph::Route_point{std::llround(s.rect.xh), y, {}}
    };
  } else {
    p.width = std::llround(s.rect.xh - s.rect.xl);
    const auto x = std::llround((s.rect.xh + s.rect.xl) / 2);
    p.steps = {
        ph::Route_point{x, std::llround(s.rect.yl), {}},
        ph::Route_point{x, std::llround(s.rect.yh), {}}
    };
  }
  return p;
}
}  // namespace
using Stack = std::tuple<std::string, std::string, std::string, int64_t, int64_t>;
static ph::Floorplan make_grid(const ph::Technology& tech, const ph::Floorplan& input, const Pg_profile& profile, std::multiset<Stack>* stacks,
                               Pg_channel_stats* stats) {
  if (!input.special_nets.empty()) {
    throw std::invalid_argument("native PG export requires an unwired power-grid frame");
  }
  std::set<std::string> via_names;
  for (const auto& via : input.vias) {
    if (via.name.empty() || !via_names.insert(via.name).second || (!via.generated && via.shapes.empty())) {
      throw std::invalid_argument("invalid or duplicate retained via definition");
    }
    (void)ph::via_geometry(tech, input, {via.name});
  }
  for (const auto& [name, via] : tech.vias) {
    via_names.insert(name);
  }
  for (const auto& cell : input.components) {
    const auto& m = tech.macros.at(cell.macro);
    if (m.virtual_proxy) {
      throw std::invalid_argument("native PG requires physical macro pin geometry");
    }
  }
  auto plan = plan_power_grid(tech, input, profile);
  const size_t grid_shapes = plan.metal.size();
  // Index only geometry that can be the upper end of a stack. A large
  // memory array has many separate pin shapes. Testing every pair of
  // pins and then every pin against every stripe dominates generation.
  // Occupancy returns hits in insertion order, preserving via choices.
  std::set<std::string> upper_layers;
  for (const auto& pair : profile.connect) {
    upper_layers.insert(pair[1]);
  }
  for (const auto& grid : profile.macro_grids) {
    for (const auto& pair : grid.connect) {
      upper_layers.insert(pair[1]);
    }
  }
  ph::Routing_occupancy straps(input.dbu), contacts(input.dbu);
  std::vector<size_t> metal_ids, intersections;
  for (size_t i = 0; i < grid_shapes; ++i) {
    const auto& metal = plan.metal[i];
    if (upper_layers.contains(metal.layer)) {
      straps.insert({metal.layer, metal.rect}, {});
      metal_ids.push_back(i);
    }
  }
  if (stats) {
    stats->removed_planned_length_um = plan.channel_removed_length_um;
  }
  // Pin shapes participate in via intersections, but remain LEF geometry: never
  // re-emit them as modifiable stripes or trim them to their contacts.
  std::map<std::string, std::vector<size_t>> macro_pins;
  std::map<size_t, std::string> shape_cell;               // plan.metal id -> the macro whose pin it is
  std::map<size_t, const ph::Pg_macro_grid*> shape_grid;  // plan.metal id -> the macro grid its pin connects through
  std::set<std::string> warned;                           // macros whose own PG pins overlap each other (the LEF's fault)
  for (const auto& cell : input.components) {
    const auto& master = tech.macros.at(cell.macro);
    if (!master.klass.starts_with("BLOCK") || ph::soft_block(master)) {
      continue;  // soft blocks are standard-cell regions: the core grid passes over them (plan_power_grid)
    }
    const auto* grid = profile.macro_grid(cell.place.orientation);
    for (int n = 0; n < 2; ++n) {
      bool found_pin = false;
      for (const auto& pin_name : profile.pin_names[n]) {
        const auto pin = master.pins.find(pin_name);
        if (pin == master.pins.end()) {
          continue;
        }
        found_pin = true;
        auto& ids = macro_pins[cell.name + "/" + pin_name];
        for (const auto& shape : pin->second.shapes) {
          if (!grid || std::none_of(grid->connect.begin(), grid->connect.end(), [&](const auto& pair) { return pair[0] == shape.layer; })) {
            continue;
          }
          // Snap the oriented contact to DBU before placing it.
          const auto local = ph::orient_rect(shape.rect.translated(master.origin_x, master.origin_y), master.width, master.height, cell.place.orientation);
          const ph::Rect rect{double(cell.place.x) + std::llround(local.xl * input.dbu), double(cell.place.y) + std::llround(local.yl * input.dbu),
                              double(cell.place.x) + std::llround(local.xh * input.dbu), double(cell.place.y) + std::llround(local.yh * input.dbu)};
          if (rect.empty() || !input.die.contains(rect)) {
            throw std::invalid_argument("invalid macro PG contact: " + cell.name + "/" + pin_name);
          }
          contacts.query_into(intersections, shape.layer, rect, 0, profile.nets[n]);
          for (const auto index : intersections) {
            const auto id = grid_shapes + index;
            const auto& other = plan.metal[id];
            if (other.net != profile.nets[n] && other.layer == shape.layer && other.rect.overlaps(rect)) {
              // the same macro's power and ground pins drawn on each other (a generated SRAM macro LEF): kept as the
              // LEF says, the grid still contacts each pin on its own stripes; between two macros it is an overlap
              if (const auto owner = shape_cell.find(id); profile.tolerate_macro_pin_overlap && owner != shape_cell.end() && owner->second == cell.name) {
                if (warned.insert(cell.name).second) {
                  std::fprintf(stderr, "power grid: macro %s: its %s and %s pin shapes overlap in the LEF; kept\n", cell.name.c_str(), profile.nets[0].c_str(),
                               profile.nets[1].c_str());
                }
                continue;
              }
              throw std::invalid_argument("overlapping macro power/ground pins: " + cell.name + "/" + pin_name);
            }
          }
          ids.push_back(plan.metal.size());
          shape_cell.emplace(plan.metal.size(), cell.name);
          shape_grid.emplace(plan.metal.size(), grid);
          contacts.insert({shape.layer, rect}, profile.nets[n]);
          plan.metal.push_back({profile.nets[n], shape.layer, rect, false});
        }
        if (ids.empty()) {
          throw std::invalid_argument("macro PG pin has no supported contact layer: " + cell.name + "/" + pin_name);
        }
      }
      if (!found_pin) {
        throw std::invalid_argument("macro lacks profile PG pins: " + cell.name + "/" + profile.nets[n]);
      }
    }
  }
  // Explicit via-stack connections certify that the grid, including any
  // channel patches, does not leave a separately powered island. Internal shapes of one macro pin are
  // electrically equivalent; input placement is never modified on failure.
  const bool verify_grid = !profile.channels.empty() || !profile.stripes.empty();
  ph::Index_union_find connected(verify_grid ? plan.metal.size() : 0);
  const auto join = [&](size_t a, size_t b) {
    if (verify_grid) {
      connected.merge(a, b);
    }
  };
  for (const auto& [pin, ids] : macro_pins) {
    for (size_t i = 1; i < ids.size(); ++i) {
      join(ids[0], ids[i]);
    }
  }
  auto out = input;
  std::map<std::string, size_t> nets;
  for (int n = 0; n < 2; ++n) {
    for (const auto& net : input.nets) {
      if (net.name == profile.nets[n]) {
        throw std::invalid_argument("PG name conflicts with an ordinary net");
      }
    }
    for (const auto& terminal : input.terminals) {
      if (terminal.name == profile.nets[n]) {
        throw std::invalid_argument("PG name conflicts with an existing terminal");
      }
    }
    nets[profile.nets[n]] = out.special_nets.size();
    ph::Net net;
    net.name = profile.nets[n];
    net.use = n == 0 ? "POWER" : "GROUND";
    net.wires.push_back({"ROUTED", {}});
    net.connections.push_back({"PIN", net.name});
    for (const auto& cell : input.components) {
      const auto& master = tech.macros.at(cell.macro);
      for (const auto& pin : profile.pin_names[n]) {
        if (master.pins.contains(pin)) {
          net.connections.push_back({cell.name, pin});
        }
      }
    }
    out.special_nets.push_back(std::move(net));
  }
  const auto paths = [&](const std::string& net) -> std::vector<ph::Route_path>& { return out.special_nets.at(nets.at(net)).wires.edit()[0].paths; };
  // Available internal stack metal is at least the default via landing-pad
  // size on that layer, without enlarging the actual generated via enclosure.
  std::map<std::string, std::array<int64_t, 2>> landing;
  for (const auto& [name, via] : tech.vias) {
    if (!via.is_default || !via.unsupported.empty()) {
      continue;
    }
    for (const auto& shape : via.shapes) {
      if (tech.layers.contains(shape.layer)) {
        auto& dims = landing[shape.layer];
        dims[0] = std::max(dims[0], int64_t(std::llround((shape.rect.xh - shape.rect.xl) * out.dbu)));
        dims[1] = std::max(dims[1], int64_t(std::llround((shape.rect.yh - shape.rect.yl) * out.dbu)));
      }
    }
  }
  // The landing between two vias of a stack is metal of its own, which the pads alone can leave too small: run it along its
  // layer as far as the minimum area, the other rules on its size and MINLENGTHWITHCUT ask for that width.
  std::optional<ph::Signal_metal_rules> landing_rules;
  std::map<std::tuple<std::string, double, double>, double> landing_growth;  // by layer, width and length
  const auto grid_step = double(ph::manufacturing_grid_dbu(tech, out.dbu).value_or(1));
  const auto whole_landing = [&](const std::string& layer, ph::Rect rect) {
    const bool h = tech.layers.at(layer).direction == "HORIZONTAL";
    double &lo = h ? rect.xl : rect.yl, &hi = h ? rect.xh : rect.yh;
    const double width = h ? rect.yh - rect.yl : rect.xh - rect.xl, length = hi - lo;
    const auto [growth, added] = landing_growth.try_emplace({layer, width, length}, 0);
    if (added) {
      if (!landing_rules) {
        landing_rules.emplace(tech, out);
      }
      double want = length;
      if (const auto [narrow, wide] = std::minmax(width, length);
          landing_rules->property_error(layer).empty() && landing_rules->wire_length(layer, narrow, wide, 1) != wide) {
        want = landing_rules->wire_length(layer, width, length, grid_step).value_or(length);
      }
      for (const bool upper : {false, true}) {
        want = std::max(want, double(ph::min_length_with_cut(tech.layers.at(layer).rules, out.dbu, upper, {}, width)));
      }
      growth->second = std::ceil((want - length) / grid_step) * grid_step;
    }
    const double more = growth->second;
    if (more == 0) {
      return rect;
    }
    // As much on both sides, unless the die ends there.
    const double die_lo = h ? out.die.xl : out.die.yl, die_hi = h ? out.die.xh : out.die.yh;
    const double before = std::max(std::min(std::floor(more / 2 / grid_step) * grid_step, lo - die_lo), more - (die_hi - hi));
    lo -= before;
    hi += more - before;
    return rect;
  };
  using CacheKey = std::tuple<std::string, std::string, std::array<int64_t, 2>, std::array<int64_t, 2>, bool, bool, bool, bool>;
  std::map<CacheKey, Pg_via_array> cache;
  std::set<CacheKey> no_fit;
  Pg_spaced_stacks spaced(tech, out.dbu);
  std::map<std::string, std::vector<ph::Shape>> pads;
  std::map<std::string, std::string> definitions;
  std::vector<std::optional<ph::Rect>> attached(plan.metal.size());
  std::vector<Pg_metal> patches;
  // Core connections join grid shapes. Each distinct macro-grid connection then joins grid shapes (unless the core
  // already does) and lands macro PG pins of the macros whose grid states it.
  struct Connection {
    std::array<std::string, 2> pair;
    bool macro_connection;  // lower shapes are fixed macro PG pins
    bool macro_grid;        // stated by a macro grid only: needs a macro
  };
  std::vector<Connection> connections;
  for (const auto& pair : profile.connect) {
    connections.push_back({pair, false, false});
  }
  std::vector<std::array<std::string, 2>> macro_pairs;
  for (const auto& grid : profile.macro_grids) {
    for (const auto& pair : grid.connect) {
      if (std::find(macro_pairs.begin(), macro_pairs.end(), pair) == macro_pairs.end()) {
        macro_pairs.push_back(pair);
      }
    }
  }
  for (const auto& pair : macro_pairs) {
    if (std::find(profile.connect.begin(), profile.connect.end(), pair) == profile.connect.end()) {
      connections.push_back({pair, false, true});
    }
    connections.push_back({pair, true, true});
  }
  for (const auto& connection : connections) {
    const auto& pair = connection.pair;
    const bool macro_connection = connection.macro_connection;
    if (connection.macro_grid && macro_pins.empty()) {
      continue;
    }
    const auto lower = std::find(tech.routing_layers.begin(), tech.routing_layers.end(), pair[0]);
    const auto upper = std::find(tech.routing_layers.begin(), tech.routing_layers.end(), pair[1]);
    if (lower == tech.routing_layers.end() || upper == tech.routing_layers.end() || lower >= upper) {
      throw std::invalid_argument("invalid PG routing-stack connection");
    }
    const size_t steps = upper - lower;
    for (size_t i = 0; i < plan.metal.size(); ++i) {
      const auto& a = plan.metal[i];
      if (a.layer != pair[0] || (i >= grid_shapes) != macro_connection) {
        continue;
      }
      if (macro_connection) {
        const auto* grid = shape_grid.at(i);
        if (!grid || std::find(grid->connect.begin(), grid->connect.end(), pair) == grid->connect.end()) {
          continue;
        }
      }
      straps.query_into(intersections, pair[1], a.rect, 0);
      for (const auto index : intersections) {
        const auto j = metal_ids[index];
        const auto& b = plan.metal[j];
        if (b.layer != pair[1] || a.net != b.net) {
          continue;
        }
        // A grazing crossing may admit no via: tolerated on fixed macro pins and on optional macro-grid straps
        // (another crossing connects them, or the strap is dropped as floating).
        const bool tolerant = macro_connection || a.optional || b.optional;
        const auto overlap = a.rect.intersection(b.rect);
        if (overlap.empty()) {
          continue;
        }
        // The centre of the vias: the middle of the crossing, unless the cuts of the net around it ask for another place.
        auto x = std::llround((overlap.xl + overlap.xh) / 2), y = std::llround((overlap.yl + overlap.yh) / 2);
        const auto strap = [&](const ph::Rect& rect) -> std::array<int64_t, 2> {
          if (!macro_connection) {
            return size(rect);
          }
          return {std::llround(2 * std::min(x - rect.xl, rect.xh - x)), std::llround(2 * std::min(y - rect.yl, rect.yh - y))};
        };
        const auto bottom = strap(a.rect);
        const auto top = strap(b.rect);
        // A one-DBU overlap rounds the centre onto an edge. No cut fits
        // here. The terminal still needs a contact at another crossing.
        if (macro_connection && std::min({bottom[0], bottom[1], top[0], top[1]}) <= 0) {
          continue;
        }
        // The vias of the stack from the bottom up, for a centre this far from the middle.
        const auto requests = [&](std::array<int64_t, 2> shift) {
          const auto room = [&](std::array<int64_t, 2> dims) { return std::array{dims[0] - 2 * std::abs(shift[0]), dims[1] - 2 * std::abs(shift[1])}; };
          std::vector<std::array<int64_t, 2>> available{room(bottom)};
          for (size_t k = 1; k < steps; ++k) {
            auto dims = room(size(overlap));
            const auto& minimum = landing[*(lower + k)];
            for (int axis = 0; axis < 2; ++axis) {
              dims[axis] = std::max(dims[axis], minimum[axis]);
            }
            available.push_back(dims);
          }
          available.push_back(room(top));
          std::vector<Pg_via_request> vias;
          for (size_t k = 0; k < steps; ++k) {
            vias.push_back({*(lower + k), *(lower + k + 1), available[k], available[k + 1], k != 0, k + 1 != steps});
            vias.back().lower_fixed = macro_connection && k == 0;
          }
          return vias;
        };
        std::map<std::string, std::vector<ph::Rect>> stack_pads;
        std::vector<const Pg_via_array*> arrays;
        if (spaced.needed()) {
          std::array<int64_t, 2> centre{x, y};
          try {
            for (const auto& via : spaced.place(a.net, overlap, centre, requests)) {
              arrays.push_back(&via);
            }
          } catch (const Pg_via_no_fit& e) {
            if (!tolerant) {
              throw Pg_via_no_fit(std::format("{} at ({} {}) of {}", e.what(), x, y, a.net));
            }
          }
          x = centre[0];
          y = centre[1];
        }
        // Preflight the complete stack before publishing any via or pad. A
        // grazing macro-pin crossing may be unusable while other crossings
        // connect that same terminal. Unsupported rules still fail explicitly.
        for (const auto& req : spaced.needed() ? std::vector<Pg_via_request>{} : requests({})) {
          const CacheKey key{req.lower, req.upper, req.lower_size, req.upper_size, req.lower_internal, req.upper_internal, req.lower_fixed, req.upper_fixed};
          if (tolerant && no_fit.contains(key)) {
            break;
          }
          auto found = cache.find(key);
          if (found == cache.end()) {
            try {
              found = cache.emplace(key, make_pg_via(tech, out.dbu, req)).first;
            } catch (const Pg_via_no_fit& e) {
              if (!tolerant) {
                throw;
              }
              if (std::getenv("LHD_PG_DEBUG")) {
                std::fprintf(stderr, "pg no fit %s-%s lower %lld x %lld upper %lld x %lld fixed %d: %s\n", req.lower.c_str(), req.upper.c_str(),
                             (long long)req.lower_size[0], (long long)req.lower_size[1], (long long)req.upper_size[0], (long long)req.upper_size[1],
                             int(req.lower_fixed), e.what());
              }
              no_fit.insert(key);
              break;
            }
          }
          arrays.push_back(&found->second);
        }
        if (arrays.size() != steps) {
          continue;
        }
        for (size_t k = 0; k < steps; ++k) {
          const auto& array = *arrays[k];
          if (!definitions.contains(array.via.name)) {
            auto definition = array.via;
            unsigned suffix = 0;
            while (!via_names.insert(definition.name).second) {
              definition.name = array.via.name + "_pg_" + std::to_string(++suffix);
            }
            definitions.emplace(array.via.name, definition.name);
            out.vias.push_back(definition);
            auto geometry = ph::via_geometry(tech, out, {definition.name});
            for (const auto& shape : geometry) {
              if (tech.layers.contains(shape.layer)) {
                pads[definition.name].push_back(shape);
              }
            }
          }
          const auto& via_name = definitions.at(array.via.name);
          ph::Route_path p;
          p.layer = array.layers[0];
          p.width = 0;
          p.shape = "STRIPE";
          p.steps = {
              ph::Route_point{x, y, {}},
              ph::Route_via{via_name}
          };
          paths(a.net).push_back(std::move(p));
          for (const auto& pad : pads.at(via_name)) {
            const auto r = pad.rect.translated(x, y);
            if (!out.die.contains(r)) {
              throw std::invalid_argument("PG via landing pad lies outside die");
            }
            if (macro_connection && pad.layer == a.layer && !a.rect.contains(r)) {
              throw std::invalid_argument("PG via exceeds fixed macro pin contact");
            }
            stack_pads[pad.layer].push_back(r);
            for (auto id : {i, j}) {
              if (pad.layer == plan.metal[id].layer) {
                attached[id] = attached[id] ? attached[id]->hull(r) : r;
              }
            }
          }
        }
        if (stacks) {
          stacks->emplace(a.net, pair[0], pair[1], x, y);
        }
        join(i, j);
        for (size_t k = 1; k < steps; ++k) {
          const auto& layer = *(lower + k);
          const auto& shapes = stack_pads.at(layer);
          auto rect = shapes.front();
          for (const auto& shape : shapes) {
            rect = rect.hull(shape);
          }
          rect = whole_landing(layer, rect);
          if (std::none_of(shapes.begin(), shapes.end(), [&](const auto& shape) { return shape.contains(rect); })) {
            patches.push_back({a.net, layer, rect, false});
          }
        }
      }
    }
  }
  if (verify_grid) {
    std::map<std::string, size_t> roots;
    for (size_t i = 0; i < plan.metal.size(); ++i) {
      if (plan.metal[i].optional && !attached[i]) {
        continue;  // a floating macro-grid strap, dropped below
      }
      const auto [it, added] = roots.emplace(plan.metal[i].net, connected.find(i));
      if (!added && it->second != connected.find(i)) {
        const auto& m = plan.metal[i];
        throw std::invalid_argument(std::format("disconnected power-grid metal: {} {}{} ({:.0f} {:.0f}) ({:.0f} {:.0f})", m.net, m.layer,
                                                m.followpin ? " rail" : "", m.rect.xl, m.rect.yl, m.rect.xh, m.rect.yh));
      }
    }
    if (roots.size() != 2) {
      throw std::invalid_argument("missing power-grid net");
    }
  }
  for (const auto& [pin, ids] : macro_pins) {
    if (std::none_of(ids.begin(), ids.end(), [&](size_t id) { return attached[id].has_value(); })) {
      throw std::invalid_argument("macro PG pin has no grid connection: " + pin);
    }
  }
  for (size_t i = 0; i < grid_shapes; ++i) {
    auto shape = plan.metal[i];
    if (!attached[i] && shape.optional) {
      continue;
    }
    if (!attached[i]) {
      throw std::invalid_argument("PG metal has no via connection on " + shape.layer);
    }
    if (!shape.followpin) {
      const auto& ext = *attached[i];
      if (tech.layers.at(shape.layer).direction == "VERTICAL") {
        shape.rect.yl = shape.layer == profile.pin_layer ? std::min(shape.rect.yl, ext.yl) : ext.yl;
        shape.rect.yh = shape.layer == profile.pin_layer ? std::max(shape.rect.yh, ext.yh) : ext.yh;
      } else {
        shape.rect.xl = shape.layer == profile.pin_layer ? std::min(shape.rect.xl, ext.xl) : ext.xl;
        shape.rect.xh = shape.layer == profile.pin_layer ? std::max(shape.rect.xh, ext.xh) : ext.xh;
      }
    }
    if (!out.die.contains(shape.rect)) {
      throw std::invalid_argument("native PG metal extends outside die");
    }
    if (!profile.channels.empty() && !shape.followpin) {
      const auto& rule = tech.layers.at(shape.layer).rules;
      if (!rule.loaded || !std::isfinite(rule.area) || rule.area < 0
          || (shape.rect.xh - shape.rect.xl) * (shape.rect.yh - shape.rect.yl) + 1e-9 < rule.area * out.dbu * out.dbu) {
        throw std::invalid_argument("channel trimming leaves an unsupported or undersized stripe");
      }
    }
    paths(shape.net).push_back(wire_path(shape, tech, shape.followpin ? "FOLLOWPIN" : "STRIPE"));
    if (shape.layer == profile.pin_layer) {
      auto it = std::find_if(out.terminals.begin(), out.terminals.end(), [&](const auto& t) { return t.name == shape.net; });
      if (it == out.terminals.end()) {
        ph::Terminal terminal;
        terminal.name = shape.net;
        terminal.net = shape.net;
        terminal.direction = "INOUT";
        terminal.use = shape.net == profile.nets[0] ? "POWER" : "GROUND";
        terminal.status = ph::Status::FIXED;
        out.terminals.push_back(terminal);
        it = out.terminals.end() - 1;
      }
      it->shapes.push_back({shape.layer, shape.rect});
    }
  }
  for (const auto& patch : patches) {
    paths(patch.net).push_back(wire_path(patch, tech, "DRCFILL"));
  }
  if (!profile.channels.empty()) {
    for (const auto& name : profile.nets) {
      if (std::none_of(out.terminals.begin(), out.terminals.end(), [&](const auto& pin) { return pin.net == name && !pin.shapes.empty(); })) {
        throw std::invalid_argument("channel removes every supply terminal for " + name);
      }
    }
    std::vector<ph::Shape> regions;
    for (const auto& channel : profile.channels) {
      regions.push_back({
          channel.layer,
          {double(std::llround(channel.region.xl * out.dbu)), double(std::llround(channel.region.yl * out.dbu)),
                  double(std::llround(channel.region.xh * out.dbu)), double(std::llround(channel.region.yh * out.dbu))}
      });
    }
    for (const auto& net : out.special_nets) {
      for (const auto& shape : ph::route_geometry(tech, out, net, true)) {
        for (const auto& region : regions) {
          if (shape.layer == region.layer && shape.rect.overlaps(region.rect)) {
            throw std::invalid_argument("PG wire or via landing re-enters a channel");
          }
        }
      }
    }
  }
  return out;
}
std::map<std::string, uint64_t> count_channel_tracks(const ph::Technology& tech, const ph::Floorplan& reference, const ph::Floorplan& patched,
                                                     const std::vector<Pg_channel>& channels) {
  if (reference.dbu <= 0 || reference.dbu != patched.dbu || reference.die != patched.die || reference.tracks != patched.tracks) {
    throw std::invalid_argument("channel track comparison requires matching frame and tracks");
  }
  ph::Signal_metal_rules rules(tech, patched);
  std::set<std::string> channel_layers;
  for (const auto& channel : channels) {
    if (!rules.clearance(channel.layer)) {
      throw std::invalid_argument("unsupported channel track rules on " + channel.layer + ": " + rules.unusable(channel.layer));
    }
    channel_layers.insert(channel.layer);
  }
  const auto before = ph::routing_occupancy(tech, reference, reference.dbu, {}, nullptr, ph::Signal_wires::include, channel_layers);
  const auto after = ph::routing_occupancy(tech, patched, patched.dbu, {}, nullptr, ph::Signal_wires::include, channel_layers);
  std::map<std::string, std::set<int64_t>> freed;
  const auto grid_dbu = ph::manufacturing_grid_dbu(tech, patched.dbu);
  if (!grid_dbu) {
    throw std::invalid_argument("unrepresentable channel manufacturing grid");
  }
  const double grid = *grid_dbu;
  for (const auto& channel : channels) {
    auto& found = freed[channel.layer];
    const auto& layer = tech.layers.at(channel.layer);
    const bool horizontal = layer.direction == "HORIZONTAL";
    const auto nominal = ph::wire_width_dbu(layer, patched.dbu);
    if ((!horizontal && layer.direction != "VERTICAL") || !nominal) {
      throw std::invalid_argument("unsupported channel signal width/direction");
    }
    const double width = *nominal;
    const auto reach = *rules.clearance(channel.layer);
    ph::Rect region{channel.region.xl * patched.dbu, channel.region.yl * patched.dbu, channel.region.xh * patched.dbu, channel.region.yh * patched.dbu};
    for (const auto value : {region.xl, region.yl, region.xh, region.yh}) {
      if (!std::isfinite(value) || value < INT32_MIN || value > INT32_MAX) {
        throw std::invalid_argument("invalid channel accounting extent");
      }
    }
    region = region.intersection(patched.die);
    const auto low = horizontal ? region.yl : region.xl, high = horizontal ? region.yh : region.xh;
    const auto start = std::ceil(((horizontal ? region.xl : region.yl) + reach) / grid) * grid;
    const auto end = std::floor(((horizontal ? region.xh : region.yh) - reach) / grid) * grid;
    if (region.empty() || start >= end) {
      continue;
    }
    bool has_tracks = false;
    for (const auto& track : patched.tracks) {
      if (track.layer != channel.layer || track.axis != (horizontal ? "Y" : "X")) {
        continue;
      }
      has_tracks = true;
      if (!track.supported()) {
        throw std::invalid_argument("unsupported channel track pattern");
      }
      const auto [first, last] = track.index_range(low + width / 2, high - width / 2);
      if (last - first > 1000000) {
        throw std::invalid_argument("oversized channel track set");
      }
      for (auto i = first; i <= last; ++i) {
        const auto c = track.start + i * track.step;
        if (found.contains(c)) {
          continue;
        }
        const ph::Shape wire{
            channel.layer, horizontal ? ph::Rect{        start, c - width / 2,           end, c + width / 2}
               : ph::Rect{c - width / 2,         start, c + width / 2,           end}
        };
        if (!rules.rectangle(wire).legal) {
          continue;
        }
        const auto legal = [&](const ph::Routing_occupancy& occupancy) {
          for (const auto id : occupancy.query(channel.layer, wire.rect, reach)) {
            if (!rules.spacing(wire, occupancy.at(id).shape).legal) {
              return false;
            }
          }
          return true;
        };
        if (legal(after) && !legal(before)) {
          found.insert(c);
        }
      }
    }
    if (!has_tracks) {
      throw std::invalid_argument("missing channel signal tracks on " + channel.layer);
    }
  }
  std::map<std::string, uint64_t> result;
  for (const auto& [layer, tracks] : freed) {
    result.emplace(layer, tracks.size());
  }
  return result;
}
Pg_profile reserve_power_grid_channels(const ph::Technology& tech, const ph::Floorplan& input, const Pg_profile& profile) {
  auto reserved = profile;
  if (std::none_of(input.nets.begin(), input.nets.end(), [](const auto& net) { return !net.wires.empty(); })) {
    return reserved;
  }
  const auto plan = plan_power_grid(tech, input, profile);
  ph::Routing_occupancy signals(input.dbu);
  std::set<std::string> layers;
  for (const auto& net : input.nets) {
    for (const auto& shape : ph::route_geometry(tech, input, net)) {
      if (tech.layers.contains(shape.layer)) {
        signals.insert({shape, net.name});
        layers.insert(shape.layer);
      }
    }
  }
  const ph::Signal_metal_rules rules(tech, input);
  for (const auto& metal : plan.metal) {
    if (!layers.contains(metal.layer)) {
      continue;
    }
    const auto reach = rules.clearance(metal.layer);
    if (!reach) {
      throw std::invalid_argument("unsupported signal reservation rules on " + metal.layer + ": " + rules.unusable(metal.layer));
    }
    bool conflict = false;
    for (const auto id : signals.query(metal.layer, metal.rect, *reach)) {
      if (!rules.spacing({metal.layer, metal.rect}, signals.at(id).shape).legal) {
        conflict = true;
        break;
      }
    }
    if (!conflict) {
      continue;
    }
    if (metal.followpin || std::find(profile.followpin_layers.begin(), profile.followpin_layers.end(), metal.layer) != profile.followpin_layers.end()) {
      throw std::invalid_argument("signal reservation conflicts with immutable followpin rail on " + metal.layer);
    }
    // Keep the complete stripe cross-section and extent. Cutting only at the
    // signal crossing could create isolated islands or inadequate end spacing.
    reserved.channels.push_back({
        metal.layer, "skip", {metal.rect.xl / input.dbu, metal.rect.yl / input.dbu, metal.rect.xh / input.dbu, metal.rect.yh / input.dbu}
    });
  }
  return reserved;
}
ph::Floorplan make_power_grid(const ph::Technology& tech, const ph::Floorplan& input, const Pg_profile& profile, Pg_channel_stats* stats,
                              bool preserve_signal_terminals) {
  Pg_channel_stats measured;
  const bool compare = stats && !profile.channels.empty();
  std::multiset<Stack> patched, reference;
  auto out = make_grid(tech, input, profile, compare ? &patched : nullptr, stats ? &measured : nullptr);
  // Validate the final emitted shapes, including via landing extensions and
  // patches, rather than only the nominal stripes. A failed grid is never
  // published over retained signal wiring. The unwired placement path is free
  // of this extra indexing/rule-compilation cost.
  if (preserve_signal_terminals || std::any_of(input.nets.begin(), input.nets.end(), [](const auto& net) { return !net.wires.empty(); })) {
    ph::Routing_occupancy supply(out.dbu);
    for (const auto& net : out.special_nets) {
      for (const auto& shape : ph::route_geometry(tech, out, net, true)) {
        supply.insert({shape, net.name});
      }
    }
    const ph::Signal_metal_rules rules(tech, out);
    std::map<std::string, const ph::Component*> cells;
    for (const auto& cell : input.components) {
      cells.emplace(cell.name, &cell);
    }
    std::map<std::pair<std::string, std::string>, std::string> supply_owners;
    for (const auto& net : out.special_nets) {
      for (const auto& pin : net.connections) {
        supply_owners.emplace(std::pair{pin.instance, pin.pin}, net.name);
      }
    }
    std::optional<ph::Routing_occupancy> original_supply;
    const auto original_supply_covers = [&](const ph::Shape& shape, const std::string& owner) {
      if (!original_supply) {
        original_supply.emplace(input.dbu);
        for (const auto& cell : input.components) {
          const auto& master = tech.macros.at(cell.macro);
          if (!master.klass.starts_with("CORE") || master.virtual_proxy || cell.place.status == ph::Status::UNPLACED) {
            continue;
          }
          for (const auto& [name, pin] : master.pins) {
            const auto found = supply_owners.find({cell.name, name});
            if ((pin.use != "POWER" && pin.use != "GROUND") || found == supply_owners.end()) {
              continue;
            }
            for (const auto& original : pin.shapes) {
              const auto placed = ph::snapped_dbu(ph::placed_rect(master, cell.place, input.dbu, original.rect), 1e-6);
              if (placed && !placed->empty()) {
                original_supply->insert({
                    {original.layer, *placed},
                    found->second
                });
              }
            }
          }
        }
      }
      // Subtract exact rectangles; a bounding hull would hide gaps between
      // abutting supply pins. Every remaining positive-area piece is new PG.
      std::vector<ph::Rect> remaining{shape.rect};
      for (const auto id : original_supply->query(shape.layer, shape.rect, 0)) {
        const auto pin = original_supply->at(id);
        if (pin.net != owner) {
          continue;
        }
        std::vector<ph::Rect> next;
        for (const auto& rect : remaining) {
          const auto overlap = rect.intersection(pin.shape.rect);
          if (overlap.empty()) {
            next.push_back(rect);
            continue;
          }
          for (const ph::Rect piece : {
                   ph::Rect{   rect.xl,    rect.yl,    rect.xh, overlap.yl},
                   ph::Rect{   rect.xl, overlap.yh,    rect.xh,    rect.yh},
                   ph::Rect{   rect.xl, overlap.yl, overlap.xl, overlap.yh},
                   ph::Rect{overlap.xh, overlap.yl,    rect.xh, overlap.yh}
          }) {
            if (!piece.empty()) {
              next.push_back(piece);
            }
          }
        }
        remaining = std::move(next);
        if (remaining.empty()) {
          return true;
        }
      }
      return false;
    };
    const auto existing_pin_metal = [&](const ph::Shape& shape, const ph::Occupied_shape& obstacle, const ph::Rect& nearby, const ph::Net* net) {
      if (!net || shape.rect.overlaps(obstacle.shape.rect)) {
        return false;
      }
      // A lower via landing wholly inside its own LEF pin adds no metal there
      // (the same containment required by enumerate_pin_access). Its isolated
      // rectangle can nevertheless invent an EOL inside the pin's polygon.
      // The rule checker supplies the COMPLETE active directional EOL
      // footprint in the PG metal. The spatial query radius is broader
      // and includes irrelevant sides (e.g. an EOL with zero side reach).
      // Require that footprint in the exact union of original standard-
      // cell supply pins on this PG net. Adjoining rows can share a rail.
      // A new PG extension, short, or unmatched owner cannot use this
      // proof; all ordinary, reverse-direction, corner and cut checks run.
      if (nearby.empty()) {
        return false;
      }
      for (const auto& connection : net->connections) {
        const auto cell = cells.find(connection.instance);
        if (cell == cells.end()) {
          continue;
        }
        const auto& master = tech.macros.at(cell->second->macro);
        const auto pin = master.pins.find(connection.pin);
        if (!master.klass.starts_with("CORE") || master.virtual_proxy || cell->second->place.status == ph::Status::UNPLACED || pin == master.pins.end()
            || pin->second.use == "POWER" || pin->second.use == "GROUND") {
          continue;
        }
        const auto contains = [&](const ph::Shape& original, const ph::Rect& rect) {
          if (original.layer != shape.layer) {
            return false;
          }
          const auto placed = ph::snapped_dbu(ph::placed_rect(master, cell->second->place, input.dbu, original.rect), 1e-6);
          return placed && placed->contains(rect);
        };
        if (std::none_of(pin->second.shapes.begin(), pin->second.shapes.end(), [&](const auto& original) { return contains(original, shape.rect); })) {
          continue;
        }
        return original_supply_covers({shape.layer, nearby}, obstacle.net);
      }
      return false;
    };
    const auto check = [&](const ph::Shape& shape, const std::string& name, const ph::Net* net = nullptr) {
      const auto cut = tech.cut_layers.find(shape.layer);
      const auto reach = cut == tech.cut_layers.end() ? rules.clearance(shape.layer) : std::optional<int64_t>{ph::signal_cut_spacing(cut->second, out.dbu)};
      if (!reach) {
        throw std::invalid_argument("unsupported retained signal/PG spacing on " + shape.layer + ": " + rules.unusable(shape.layer));
      }
      for (const auto id : supply.query(shape.layer, shape.rect, *reach)) {
        const auto& obstacle = supply.at(id);
        bool legal;
        if (cut == tech.cut_layers.end()) {
          legal = rules
                      .spacing_with_existing_source(shape, obstacle.shape,
                                                    [&](const ph::Rect& nearby) { return existing_pin_metal(shape, obstacle, nearby, net); })
                      .legal;
        } else {
          legal = !ph::violates_cut_spacing(shape.rect, obstacle.shape.rect, *reach, tech.clearance_measure);
        }
        if (!legal) {
          throw std::invalid_argument(
              std::format("power grid conflicts with retained signal {} on {} ({}): signal [{} {} {} {}], "
                          "power [{} {} {} {}] DBU",
                          name, shape.layer, obstacle.net, shape.rect.xl, shape.rect.yl, shape.rect.xh, shape.rect.yh, obstacle.shape.rect.xl,
                          obstacle.shape.rect.yl, obstacle.shape.rect.xh, obstacle.shape.rect.yh));
        }
      }
    };
    for (const auto& net : input.nets) {
      for (const auto& shape : ph::route_geometry(tech, input, net)) {
        check(shape, net.name, &net);
      }
    }
    if (preserve_signal_terminals) {
      for (const auto& terminal : input.terminals) {
        if (terminal.use == "POWER" || terminal.use == "GROUND") {
          continue;
        }
        if (!terminal.shapes.empty() && terminal.status == ph::Status::UNPLACED) {
          throw std::invalid_argument("cannot preserve unplaced signal IO during PG generation: " + terminal.name);
        }
        for (const auto& shape : terminal.shapes) {
          check({shape.layer, ph::orient_rect(shape.rect, 0, 0, terminal.orientation).translated(terminal.x, terminal.y)}, "IO " + terminal.name);
        }
      }
    }
  }
  if (compare) {
    auto baseline = profile;
    baseline.channels.clear();
    const auto original = make_grid(tech, input, baseline, &reference, nullptr);
    try {
      measured.freed_tracks = count_channel_tracks(tech, original, out, profile.channels);
    } catch (const std::invalid_argument& error) {
      measured.track_count_reason = error.what();
    }
    for (const auto& stack : reference) {
      const auto found = patched.find(stack);
      if (found != patched.end()) {
        patched.erase(found);
      } else {
        ++measured.removed_stacks[std::get<1>(stack) + ":" + std::get<2>(stack)];
      }
    }
    for (const auto& stack : patched) {
      ++measured.added_stacks[std::get<1>(stack) + ":" + std::get<2>(stack)];
    }
  }
  if (stats) {
    *stats = std::move(measured);
  }
  return out;
}

void update_supply_pins(const ph::Technology& tech, std::span<const ph::Component> before, ph::Floorplan& after) {
  if (after.special_nets.empty()) {
    return;
  }
  // A buffer expansion only appends cells. For a cone replacement, remove
  // retired contacts and keep all surviving pins on their original supply.
  std::unordered_map<Name, Name> retired;
  std::vector<const ph::Component*> added;
  if (before.data() == after.components.data()) {
    for (const auto& c : std::span(after.components).subspan(before.size())) {
      added.push_back(&c);
    }
  } else {
    retired.reserve(before.size());
    for (const auto& c : before) {
      retired.emplace(c.name, c.macro);
    }
    for (const auto& c : after.components) {
      const auto old = retired.find(c.name);
      if (old == retired.end() || old->second != c.macro) {
        added.push_back(&c);
      }
      if (old != retired.end()) {
        retired.erase(old);
      }
    }
  }
  if (retired.empty() && added.empty()) {
    return;
  }
  std::unordered_map<Name, const ph::Component*> edited;
  for (const auto* c : added) {
    edited.emplace(c->name, c);
  }
  // Index wildcards and explicit contacts once per supply. Scanning an
  // entire supply for every new buffer is quadratic in a large fanout tree.
  for (const auto* use : {"POWER", "GROUND"}) {
    std::vector<ph::Net*> supplies;
    std::unordered_set<Name> wildcard;
    std::unordered_set<Pin_label> wired;
    for (auto& net : after.special_nets) {
      if (net.use != use) {
        continue;
      }
      supplies.push_back(&net);
      std::erase_if(net.connections, [&](const auto& p) {
        if (p.instance == "*") {
          wildcard.insert(p.pin);
        } else if (const auto change = edited.find(p.instance); change != edited.end()) {
          if (const auto cell = tech.macros.find(change->second->macro.str()); cell != tech.macros.end()) {
            const auto pin = cell->second.pins.find(p.pin.str());
            if (pin == cell->second.pins.end() || pin->second.use != use) {
              return true;
            }
          }
          wired.emplace(p.instance, p.pin);
        }
        return retired.contains(p.instance);
      });
    }
    if (supplies.empty()) {
      continue;
    }
    for (const auto* c : added) {
      const auto master = tech.macros.find(c->macro.str());
      if (master == tech.macros.end()) {
        continue;
      }
      for (const auto& [name, pin] : master->second.pins) {
        if (pin.use != use || wildcard.contains(Name(name)) || wired.contains({c->name, name})) {
          continue;
        }
        auto* supply = supplies.front();
        if (supplies.size() > 1) {
          // With separate domains require an explicit binding or a
          // matching rail name. Never wire both domains to one port.
          const auto rail = std::ranges::find(supplies, Name(name), &ph::Net::name);
          if (rail == supplies.end()) {
            throw std::invalid_argument("ambiguous supply for changed cell " + c->name);
          }
          supply = *rail;
        }
        supply->connections.push_back({c->name, name});
      }
    }
  }
}

void write_power_grid_report(const ph::Floorplan& fp, const Pg_profile& profile, const std::string& output_path, const Pg_channel_stats* stats) {
  if (profile.channel_max_ir_drop_v && (!std::isfinite(*profile.channel_max_ir_drop_v) || *profile.channel_max_ir_drop_v < 0)) {
    throw std::invalid_argument("PG channel IR-drop limit must be finite and nonnegative (volts)");
  }
  std::map<std::string, double> length;
  size_t via_count = 0;
  for (const auto& net : fp.special_nets) {
    for (const auto& wire : net.wires) {
      for (const auto& path : wire.paths) {
        std::optional<ph::Route_point> previous;
        for (const auto& step : path.steps) {
          if (const auto* point = std::get_if<ph::Route_point>(&step)) {
            if (previous) {
              length[path.layer] += (std::abs(double(point->x) - previous->x) + std::abs(double(point->y) - previous->y)) / fp.dbu;
            }
            previous = *point;
          } else if (std::holds_alternative<ph::Route_via>(step)) {
            ++via_count;
          }
        }
      }
    }
  }
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> report(buffer);
  // A string-keyed map of lengths (double) or counts (uint64_t) as one object.
  const auto object = [&](const auto& values) {
    report.StartObject();
    for (const auto& [key, value] : values) {
      report.Key(key.c_str());
      if constexpr (std::is_floating_point_v<std::decay_t<decltype(value)>>) {
        report.Double(value);
      } else {
        report.Uint64(value);
      }
    }
    report.EndObject();
  };
  report.StartObject();
  report.Key("schema_version");
  report.Int(3);
  report.Key("profile");
  report.String(profile.name.c_str());
  report.Key("stripes_um");
  report.StartObject();
  for (const auto& stripe : profile.stripes) {
    report.Key(stripe.layer.c_str());
    report.StartObject();
    report.Key("width");
    report.Double(stripe.width);
    report.Key("spacing");
    report.Double(stripe.spacing);
    report.Key("pitch");
    report.Double(stripe.pitch);
    report.Key("offset");
    report.Double(stripe.offset);
    report.EndObject();
  }
  report.EndObject();
  report.Key("reference_revision");
  report.String(profile.reference_revision.c_str());
  // Power first, then ground, with the cell pin names each net connects.
  report.Key("supplies");
  report.StartArray();
  for (size_t i = 0; i < profile.nets.size(); ++i) {
    report.StartObject();
    report.Key("net");
    report.String(profile.nets[i].c_str());
    report.Key("pins");
    report.StartArray();
    for (const auto& pin : profile.pin_names[i]) {
      report.String(pin.c_str());
    }
    report.EndArray();
    report.EndObject();
  }
  report.EndArray();
  report.Key("channels");
  report.StartArray();
  for (const auto& channel : profile.channels) {
    report.StartObject();
    report.Key("style");
    report.String(channel.style.c_str());
    report.Key("layer");
    report.String(channel.layer.c_str());
    report.Key("region_um");
    report.StartArray();
    for (auto value : {channel.region.xl, channel.region.yl, channel.region.xh, channel.region.yh}) {
      report.Double(value);
    }
    report.EndArray();
    report.EndObject();
  }
  report.EndArray();
  report.Key("channel_accounting");
  if (stats) {
    report.StartObject();
    report.Key("removed_planned_stripe_length_um");
    object(stats->removed_planned_length_um);
    report.Key("removed_stacks_by_layer_pair");
    object(stats->removed_stacks);
    report.Key("added_stacks_by_layer_pair");
    object(stats->added_stacks);
    report.Key("freed_signal_tracks_by_layer");
    if (stats->freed_tracks) {
      object(*stats->freed_tracks);
    } else {
      report.Null();
    }
    report.Key("freed_signal_tracks_model");
    report.String("distinct centerlines with newly legal full-channel corridors, clearance-inset ends; conservative, no via-access claim");
    report.Key("freed_signal_tracks_unmeasured_reason");
    report.String(stats->track_count_reason.c_str());
    report.EndObject();
  } else {
    report.Null();
  }
  report.Key("channel_ir_drop_verified");
  report.Bool(false);
  report.Key("channel_max_ir_drop_v");
  if (profile.channel_max_ir_drop_v) {
    report.Double(*profile.channel_max_ir_drop_v);
  } else {
    report.Null();
  }
  report.Key("via_instances");
  report.Uint64(via_count);
  report.Key("via_definitions");
  report.Uint64(fp.vias.size());
  report.Key("wire_length_um");
  object(length);
  report.Key("unconnected_pg_pins");
  report.Null();
  report.Key("independent_connectivity_verified");
  report.Bool(false);
  report.Key("validation_required");
  report.String("OpenROAD check_power_grid, DRC and IR analysis");
  report.EndObject();
  std::ofstream output(output_path);
  if (!(output << buffer.GetString() << '\n')) {
    throw std::runtime_error("cannot write native power-grid report");
  }
}
}  // namespace livehd::placement
