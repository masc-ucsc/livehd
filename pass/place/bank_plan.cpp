// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "bank_plan.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>

#include "hash_util.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "macro_tracks.hpp"
#include "pass/route/route_tech.hpp"
#include "routing_tracks.hpp"
#include "row_occupancy.hpp"
#include "track_capacity.hpp"

namespace livehd::placement {
namespace {
namespace ph = physical;
using Orientation = ph::Orientation;
using Cells = std::unordered_map<Name, const ph::Component*>;

bool held(const ph::Component& c) { return c.place.status == ph::Status::FIXED || c.place.status == ph::Status::LOCKED; }

// Prefer the Liberty memory_write port. Abstracts without a memory group
// often have only an indexed data-input name. Never use an instance name,
// a generic input bus, or an indexed address/control port as evidence.
bool write_pin(const liberty::Memory_cell* memory, const std::string& name) {
  const auto base = name.substr(0, name.find('['));
  auto stem = base;
  std::ranges::transform(stem, stem.begin(), [](unsigned char c) { return std::toupper(c); });
  // Liberty can mark a byte-write mask memory_write as well.
  if (stem.contains("MASK") || stem.contains("ENABLE") || stem.contains("BYTEEN")) {
    return false;
  }
  if (memory) {
    bool annotated = false;
    for (const auto& p : memory->pins) {
      if (!p.write_address.empty()) {
        annotated = true;
        if (p.direction == "input" && !p.clock_input && (p.name == name || (p.bus && p.name == base))) {
          return true;
        }
      }
    }
    if (annotated) {
      return false;
    }
  }
  // A numbered port prefix is independent of the data bit index,
  // e.g. a write-data input on the second read/write port.
  if (const auto sep = stem.find('_'); sep != std::string::npos) {
    const auto prefix = stem.substr(0, sep);
    const auto digits = prefix.find_first_of("0123456789");
    const auto role = prefix.substr(0, digits);
    if ((role == "W" || role == "WR" || role == "RW" || role == "PORT")
        && (digits == std::string::npos || prefix.find_first_not_of("0123456789", digits) == std::string::npos)) {
      stem.erase(0, sep + 1);
    }
  }
  const auto digit = stem.find_first_of("0123456789");
  if (digit != std::string::npos) {
    if (stem.find_first_not_of("0123456789", digit) != std::string::npos) {
      return false;
    }
    stem.resize(digit);
  } else if (base == name) {
    return false;
  }
  std::erase(stem, '_');
  return stem == "D" || stem == "DI" || stem == "DIN" || stem == "DATA" || stem == "DATAIN" || stem == "WD" || stem == "WDATA" || stem == "WRDATA"
         || stem == "WRDIN" || stem == "WDIN" || stem == "WDATAIN";
}

struct Digest {
  uint64_t hash = hash_util::fnv1a64("bank-v1");
  void add(std::string_view s) { hash = hash_util::fnv1a64(s, hash_util::fnv1a64_u64(s.size(), hash)); }
};

// Separate synthesized masters can have identical footprints and ports.
uint64_t footprint(const ph::Macro& m) {
  Digest d;
  d.add(std::format("{},{},{},{},{},{},{}", m.width, m.height, m.origin_x, m.origin_y, m.symmetry_x, m.symmetry_y, m.symmetry_r90));
  const auto shape = [&](const ph::Shape& s) {
    d.add(s.layer);
    d.add(std::format("{},{},{},{}", s.rect.xl, s.rect.yl, s.rect.xh, s.rect.yh));
  };
  for (const auto& s : m.obstructions) {
    shape(s);
  }
  for (const auto& [pin, p] : m.pins) {
    d.add(pin);
    d.add(p.direction);
    d.add(p.use);
    for (const auto& s : p.shapes) {
      shape(s);
    }
  }
  return d.hash;
}

// Macro-stage Floorplan nets come from the mapped driver followed by its
// sinks. Trace a data pin backwards through positive-polarity buffers only.
std::vector<Bank_plan> detect(const Technology& tech, const ph::Floorplan& frame, const Cells& cells, const std::map<Name, size_t>& counts,
                              std::vector<const ph::Net*>* incident) {
  std::unordered_map<Name, std::set<Name>> writes;
  std::map<Name, uint64_t> geometry;
  std::map<uint64_t, size_t> total;
  for (const auto& [name, count] : counts) {
    geometry[name] = footprint(tech.lef.macros.at(name));
    total[geometry[name]] += count;
  }
  for (const auto& [name, id] : geometry) {
    if (total.at(id) < 8) {
      continue;
    }
    const auto it = std::ranges::find(tech.cells.memories, name, &liberty::Memory_cell::name);
    const auto* memory = it != tech.cells.memories.end() ? &*it : nullptr;
    for (const auto& [pin, p] : tech.lef.macros.at(name).pins) {
      if (p.direction == "INPUT" && (p.use.empty() || p.use == "SIGNAL") && !p.shapes.empty() && write_pin(memory, pin)) {
        writes[name].insert(pin);
      }
    }
  }
  if (writes.empty()) {
    return {};
  }
  std::unordered_map<Name, Name> buffers;
  for (const auto& c : tech.cells.combinational) {
    if (c.inputs.size() == 1 && !c.physical_barrier && !c.clock_buffer && liberty::cell_truth(c) == 0xaaaaaaaaaaaaaaaaULL) {
      buffers.emplace(c.name, c.inputs.front());
    }
  }
  std::set<Name> constants;
  for (const auto& c : tech.cells.constants) {
    constants.insert(c.name);
  }
  std::unordered_map<Name, const ph::Net*> inputs;
  std::map<Name, std::vector<uint64_t>> interfaces;
  std::vector<std::pair<const ph::Net*, ph::Connection>> data;
  for (const auto& net : frame.nets) {
    std::set<Name> touches;
    for (const auto& pin : net.connections) {
      const auto cell = cells.find(pin.instance);
      if (cell == cells.end()) {
        continue;
      }
      const auto master = cell->second->macro;
      if (const auto buf = buffers.find(master); buf != buffers.end() && pin.pin == buf->second) {
        inputs.emplace(pin.instance, &net);
      }
      if (const auto w = writes.find(master); w != writes.end()) {
        touches.insert(pin.instance);
        if (w->second.contains(pin.pin)) {
          data.emplace_back(&net, pin);
        }
      }
    }
    if (!touches.empty()) {
      if (incident && net.tie < 0 && ph::unrouted_signal(net)) {
        incident->push_back(&net);
      }
      // Include all incident interfaces (including read paths). Ignore net
      // numbering, component order and unrelated changes elsewhere.
      std::vector<uint64_t> keys;
      for (const auto& pin : net.connections) {
        Digest d;
        d.add(pin.instance);
        d.add(pin.pin);
        if (auto c = cells.find(pin.instance); c != cells.end()) {
          const auto m = c->second->macro;
          if (geometry.contains(m)) {
            d.hash = hash_util::combine64(d.hash, geometry.at(m));
          } else {
            d.add(m);
          }
        }
        keys.push_back(d.hash);
      }
      std::ranges::sort(keys);
      uint64_t key = hash_util::fnv1a64_u64(net.tie, 0);
      for (auto k : keys) {
        key = hash_util::combine64(key, k);
      }
      for (const auto& bank : touches) {
        interfaces[bank].push_back(key);
      }
    }
  }
  using Driver = std::pair<Name, Name>;
  std::map<Driver, std::map<Name, std::vector<ph::Connection>>> fanout;
  for (auto [net, pin] : data) {
    std::set<Name> seen;
    while (net && net->tie < 0 && ph::unrouted_signal(*net)) {
      const auto& driver = net->connections.front();
      const auto c = cells.find(driver.instance);
      if (c != cells.end()) {
        const auto master = c->second->macro;
        if (constants.contains(master)) {
          break;
        }
        if (buffers.contains(master)) {
          const auto in = inputs.find(driver.instance);
          if (in == inputs.end() || !seen.insert(driver.instance).second) {
            break;
          }
          net = in->second;
          continue;
        }
      } else if (driver.instance != "PIN") {
        break;
      }
      fanout[{driver.instance, driver.pin}][pin.instance].push_back(pin);
      break;
    }
  }
  std::map<std::vector<std::string>, Bank_plan> groups;
  for (const auto& [driver, sinks] : fanout) {
    if (sinks.size() < 2) {
      continue;
    }
    const auto master = cells.at(sinks.begin()->first)->macro;
    std::vector<std::string> names;
    std::vector<ph::Connection> pins;
    for (const auto& [name, endpoints] : sinks) {
      const auto& c = *cells.at(name);
      if (held(c) || geometry.at(c.macro) != geometry.at(master)) {
        names.clear();
        break;
      }
      names.push_back(name.str());
      pins.insert(pins.end(), endpoints.begin(), endpoints.end());
    }
    if (!names.empty()) {
      auto& g = groups[names];
      std::ranges::sort(pins, {}, [](const auto& p) { return std::pair{p.instance, p.pin}; });
      g.sources.push_back(ph::connection_label(driver.first, driver.second));
      g.bits.push_back(std::move(pins));
    }
  }
  // Ambiguous overlapping sets are withheld, including from coverage.
  std::map<std::string, int> memberships;
  for (const auto& [names, g] : groups) {
    if (g.bits.size() >= 3) {
      for (const auto& name : names) {
        ++memberships[name];
      }
    }
  }
  std::map<uint64_t, size_t> covered;
  std::vector<Bank_plan> result;
  for (auto& [names, g] : groups) {
    if (g.bits.size() < 3 || std::ranges::any_of(names, [&](const auto& n) { return memberships[n] != 1; })) {
      continue;
    }
    g.banks = names;
    const auto master = cells.at(names.front())->macro;
    covered[geometry.at(master)] += names.size();
    Digest d;
    d.hash = geometry.at(master);
    for (const auto& name : names) {
      d.add(name);
      auto& nets = interfaces.at(name);
      std::ranges::sort(nets);
      for (auto k : nets) {
        d.hash = hash_util::combine64(d.hash, k);
      }
    }
    for (size_t i = 0; i < g.sources.size(); ++i) {
      d.add(g.sources[i]);
      for (const auto& pin : g.bits[i]) {
        d.add(pin.instance);
        d.add(pin.pin);
      }
    }
    g.key = std::format("{:016x}", d.hash);
    result.push_back(std::move(g));
  }
  std::erase_if(result, [&](const auto& g) {
    const auto master = cells.at(g.banks.front())->macro;
    return 100 * covered.at(geometry.at(master)) < 55 * total.at(geometry.at(master));
  });
  return result;
}

// The same oriented pin centers determine both the facing test and the
// per-bit sum of pin bounding-box half-perimeters on the legalized frame.
std::pair<double, double> center(const ph::Macro& m, const ph::Pin& pin, Orientation o) {
  auto box = pin.shapes.front().rect;
  for (const auto& s : pin.shapes) {
    box = box.hull(s.rect);
  }
  return ph::oriented_center(m, box, o);
}

// Each shared bus identifies one slice across several banks. A separate
// signal (for example a select) touching exactly one member of each of
// several slices gives those members a common order across the slices.
using Point = std::array<double, 2>;
Point midpoint(const ph::Component& c) { return {c.place.x + .5 * c.place.width, c.place.y + .5 * c.place.height}; }

struct Centroid {
  double x = 0, y = 0;
  unsigned n = 0;
  void add(Point p) {
    x += p[0];
    y += p[1];
    ++n;
  }
  Point get() const { return {x / n, y / n}; }
};

struct Slice_member {
  size_t group;
  Centroid endpoints{};
  const ph::Net* select = nullptr;
  size_t shared = 0;
  Point order{};
};

using Slot_map = std::map<Name, const ph::Component*>;
std::vector<Macro_pose> movable_start(const ph::Technology& tech, const ph::Floorplan& frame, const Cells& cells, const std::vector<ph::Component>& obstacles,
                                      const std::vector<Bank_plan>& groups, const std::vector<const ph::Net*>& incident,
                                      const std::map<std::string, std::string>& homes) {
  if (groups.size() < 2) {
    return {};
  }
  std::map<Name, Slice_member> members;
  std::map<std::tuple<uint64_t, size_t, std::string_view>, std::vector<size_t>> pools;
  for (size_t i = 0; i < groups.size(); ++i) {
    const auto& banks = groups[i].banks;
    const auto& master = tech.macros.at(cells.at(banks.front())->macro);
    // A data bus can span a cut. Keep those slices on their control
    // sites and pool only groups that can exchange every slot.
    if (!homes.empty() && !std::ranges::all_of(banks, [&](const auto& name) { return homes.contains(name) && homes.at(name) == homes.at(banks.front()); })) {
      continue;
    }
    const std::string_view home = homes.empty() ? std::string_view{} : homes.at(banks.front());
    pools[{footprint(master), banks.size(), home}].push_back(i);
    for (const auto& name : banks) {
      members.emplace(name, Slice_member{i});
    }
  }

  std::unordered_map<Name, Point> ports;
  for (const auto& t : frame.terminals) {
    if (t.status != ph::Status::UNPLACED) {
      ports.emplace(t.name, Point{double(t.x), double(t.y)});
    }
  }
  for (const auto* net : incident) {
    std::vector<Slice_member*> attached;
    std::set<size_t> seen;
    Centroid outside;
    for (const auto& p : net->connections) {
      if (auto it = members.find(p.instance); it != members.end()) {
        const auto& master = tech.macros.at(cells.at(p.instance)->macro);
        const auto pin = master.pins.find(p.pin);
        if (pin != master.pins.end() && (pin->second.use.empty() || pin->second.use == "SIGNAL")) {
          attached.push_back(&it->second);
          seen.insert(it->second.group);
        }
      } else if (p.instance == "PIN") {
        if (auto port = ports.find(p.pin); port != ports.end()) {
          outside.add(port->second);
        }
      } else if (auto peer = cells.find(p.instance); peer != cells.end() && peer->second->place.status != ph::Status::UNPLACED) {
        outside.add(midpoint(*peer->second));
      }
    }
    for (auto* member : attached) {
      if (outside.n) {
        member->endpoints.add(outside.get());
      }
      if (seen.size() > 1 && seen.size() == attached.size() && seen.size() > member->shared) {
        member->select = net;
        member->shared = seen.size();
      }
    }
  }
  std::vector<Centroid> targets(groups.size());
  std::map<const ph::Net*, Centroid> lanes;
  for (auto& [name, member] : members) {
    if (!member.endpoints.n) {
      member.endpoints.add(midpoint(*cells.at(name)));
    }
    targets[member.group].add(member.endpoints.get());
    if (member.select) {
      lanes[member.select].add(member.endpoints.get());
    }
  }
  for (auto& [name, member] : members) {
    member.order = member.select ? lanes.at(member.select).get() : member.endpoints.get();
  }

  Slot_map assigned;
  for (auto& [signature, ids] : pools) {
    if (ids.size() < 2) {
      continue;
    }
    // Divide the existing sites into compact groups of the right size,
    // using the same spatial cuts on the connected logic centroids.
    const auto count = std::get<1>(signature);
    std::vector<const ph::Component*> slots;
    Slot_map best;
    for (auto i : ids) {
      for (const auto& name : groups[i].banks) {
        slots.push_back(cells.at(name));
        best.emplace(name, cells.at(name));
      }
    }
    const auto order = [](Point p, unsigned axis) { return std::pair{p[axis], p[1 - axis]}; };
    // A seed must shorten the bus pin spans. Among such seeds charge
    // read and write wiring to the logic driven by or feeding each slice.
    const auto cost = [&](const Slot_map& choice) {
      double bus = 0, external = 0;
      for (auto i : ids) {
        for (const auto& bit : groups[i].bits) {
          ph::Rect span{INFINITY, INFINITY, -INFINITY, -INFINITY};
          for (const auto& conn : bit) {
            const auto& slot = *choice.at(conn.instance);
            const auto& m = tech.macros.at(slot.macro);
            const auto [dx, dy] = center(m, m.pins.at(conn.pin), slot.place.orientation);
            const double x = slot.place.x + dx * frame.dbu, y = slot.place.y + dy * frame.dbu;
            span = span.hull({x, y, x, y});
          }
          bus += span.xh - span.xl + span.yh - span.yl;
        }
        for (const auto& name : groups[i].banks) {
          const auto& toward = members.at(name).endpoints;
          auto [x, y] = midpoint(*choice.at(name));
          external += std::abs(toward.x - toward.n * x) + std::abs(toward.y - toward.n * y);
        }
      }
      return std::pair{bus, bus + external};
    };
    const auto original = cost(best);
    double lowest = INFINITY;
    for (unsigned first : {0, 1}) {
      for (unsigned axis : {0, 1}) {
        Slot_map trial;
        const auto split = [&](auto&& self, size_t lo, size_t hi, unsigned cut) -> void {
          const auto begin = slots.begin() + lo * count, end = slots.begin() + hi * count;
          const unsigned direction = hi - lo == 1 ? axis : cut;
          std::sort(begin, end, [&](const auto* a, const auto* b) { return order(midpoint(*a), direction) < order(midpoint(*b), direction); });
          if (hi - lo == 1) {
            auto names = groups[ids[lo]].banks;
            std::ranges::stable_sort(names, {}, [&](const auto& n) {
              const auto& member = members.at(n);
              return std::pair{order(member.order, axis), member.select ? member.select->name.view() : std::string_view(n)};
            });
            for (size_t j = 0; j < count; ++j) {
              trial.emplace(names[j], begin[j]);
            }
            return;
          }
          std::sort(ids.begin() + lo, ids.begin() + hi,
                    [&](size_t a, size_t b) { return std::pair{order(targets[a].get(), cut), a} < std::pair{order(targets[b].get(), cut), b}; });
          const auto mid = (lo + hi) / 2;
          self(self, lo, mid, 1 - cut);
          self(self, mid, hi, 1 - cut);
        };
        split(split, 0, ids.size(), first);
        const auto [bus, score] = cost(trial);
        if (bus + 1e-6 < original.first && score < lowest) {
          lowest = score;
          best = std::move(trial);
        }
      }
    }
    if (std::isfinite(lowest)) {
      assigned.merge(best);
    }
  }
  if (assigned.empty()) {
    return {};
  }
  std::vector<Macro_pose> poses;
  for (const auto& c : obstacles) {
    if (!held(c)) {
      const auto it = assigned.find(c.name);
      const auto& p = it == assigned.end() ? c.place : it->second->place;
      poses.push_back({c.name, c.macro, ph::orientation_name(p.orientation), double(p.x) / frame.dbu, double(p.y) / frame.dbu});
    }
  }
  return poses;
}

int64_t clear_tracks(const ph::Technology& tech, const ph::Floorplan& frame, const ph::Rect& channel, const Cells& macros,
                     const std::vector<std::string>& layers) {
  // Require a clear track through both entrances. This is an estimate
  // before signal routing, never a pin-access or routing verdict.
  std::map<std::string, std::vector<ph::Rect>> obstacles;
  for (const auto& [name, cell] : macros) {
    const auto& p = cell->place;
    const ph::Rect body{double(p.x), double(p.y), double(p.x + p.width), double(p.y + p.height)};
    if (!body.overlaps(channel)) {
      continue;
    }
    const auto& m = tech.macros.at(cell->macro);
    if (ph::hard_macro(m)) {
      for (const auto& obs : m.obstructions) {
        const auto r = ph::placed_rect(m, p, frame.dbu, obs.rect);
        if (r.overlaps(channel)) {
          obstacles[obs.layer].push_back(r);
        }
      }
    }
  }
  for (const auto& net : frame.special_nets) {
    ph::visit_route_geometry(
        tech, frame, net,
        [&](const ph::Shape& s) {
          if (s.rect.overlaps(channel)) {
            obstacles[s.layer].push_back(s.rect);
          }
        },
        true);
  }
  int64_t total = 0;
  for (const auto& name : layers) {
    const auto& layer = tech.layers.at(name);
    if (layer.direction != "VERTICAL") {
      continue;
    }
    auto tracks = imported_tracks(frame, name, true);
    if (!tracks.imported && layer.pitch_x > 0) {
      tracks.patterns.push_back(lef_track_pattern(tech, layer, true));
    }
    std::set<int64_t> available;
    const double half = .5 * layer.width * frame.dbu;
    for (const auto& t : tracks.patterns) {
      if (t.step <= 0) {
        continue;
      }
      const auto first = std::max<int64_t>(0, std::ceil((channel.xl + half - t.start) / t.step));
      const auto last = std::min<int64_t>(t.count - 1, std::floor((channel.xh - half - t.start) / t.step));
      for (auto k = first; k <= last; ++k) {
        const auto x = t.start + k * t.step;
        if (std::ranges::none_of(obstacles[name], [&](const auto& r) { return x + half >= r.xl && x - half <= r.xh; })) {
          available.insert(x);
        }
      }
    }
    total += available.size();
  }
  return total;
}

Bank_metrics measure_group(const Bank_plan& g, const ph::Technology& tech, const ph::Floorplan& frame, const Cells& cells) {
  Bank_metrics result;
  result.demand = g.bits.size();
  if (frame.dbu <= 0 || g.bits.empty()) {
    return result;
  }
  ph::Rect channel{-INFINITY, INFINITY, INFINITY, -INFINITY};
  std::map<Name, std::pair<int, int>> faces;
  for (const auto& bit : g.bits) {
    ph::Rect span{INFINITY, INFINITY, -INFINITY, -INFINITY};
    for (const auto& pin : bit) {
      const auto it = cells.find(pin.instance);
      if (it == cells.end() || !tech.macros.contains(it->second->macro)) {
        return {};
      }
      const auto& m = tech.macros.at(it->second->macro);
      const auto& p = it->second->place;
      const auto found = m.pins.find(pin.pin);
      if (p.status == ph::Status::UNPLACED || found == m.pins.end() || found->second.shapes.empty()) {
        return {};
      }
      const auto [px, py] = center(m, found->second, p.orientation);
      const auto x = p.x + px * frame.dbu, y = p.y + py * frame.dbu;
      span = span.hull({x, y, x, y});
      channel.yl = std::min(channel.yl, double(p.y));
      channel.yh = std::max(channel.yh, double(p.y + p.height));
      if (px <= .25 * m.width) {
        ++faces[pin.instance].first;
      } else if (px >= .75 * m.width) {
        ++faces[pin.instance].second;
      }
    }
    result.span_um += (span.xh - span.xl + span.yh - span.yl) / frame.dbu;
  }
  result.valid = std::isfinite(result.span_um);
  std::vector<const ph::Component*> ordered;
  for (const auto& bank : g.banks) {
    ordered.push_back(cells.at(bank));
  }
  std::ranges::sort(ordered, {}, [](const auto* cell) { return cell->place.x; });
  for (size_t i = 0; i < ordered.size(); ++i) {
    const auto& c = *ordered[i];
    const auto [left, right] = faces[c.name];
    if (i < (ordered.size() + 1) / 2) {
      if (!right || right < left) {
        return result;
      }
      channel.xl = std::max(channel.xl, double(c.place.x + c.place.width));
    } else {
      if (!left || left < right) {
        return result;
      }
      channel.xh = std::min(channel.xh, double(c.place.x));
    }
  }
  if (!channel.empty() && std::isfinite(channel.xh - channel.xl)) {
    result.channel = true;
    result.gap_um = (channel.xh - channel.xl) / frame.dbu;
    result.channel_dbu = channel;
    result.tracks = clear_tracks(tech, frame, channel, cells, g.signal_layers);
  }
  return result;
}

// On a split port choose the face with more of the shared pins. A tie
// faces the first bit inward on both sides of the channel.
std::optional<Orientation> inward(const Bank_plan& group, const ph::Component& bank, const ph::Macro& master, bool left_column) {
  unsigned west = 0, east = 0;
  bool first_west = false;
  for (const auto& bit : group.bits) {
    for (const auto& pin : bit) {
      if (pin.instance == bank.name) {
        const auto x = center(master, master.pins.at(pin.pin), Orientation::N).first;
        if (!west && !east) {
          first_west = x < master.width / 2;
        }
        west += x <= .25 * master.width;
        east += x >= .75 * master.width;
      }
    }
  }
  if (!west && !east) {
    return {};
  }
  const bool mirror = left_column == (west > east || (west == east && first_west));
  if (mirror && !ph::orientation_allowed(master, Orientation::FN)) {
    return {};
  }
  return mirror ? Orientation::FN : Orientation::N;
}

void arrange(Bank_plan& group, const ph::Technology& tech, const ph::Floorplan& frame, const std::vector<ph::Component>& obstacles,
             std::pair<double, double> halo, std::pair<double, double> channel, const Off_track_macros& off_track) {
  const auto& grid = frame.rows.front();
  const int64_t rh = std::llround(tech.sites.at(grid.site).height * frame.dbu);
  if (rh <= 0 || grid.step <= 0) {
    group.reason = "invalid placement grid";
    return;
  }
  const int64_t hx = std::ceil(halo.first * frame.dbu / grid.step - 1e-9) * grid.step;
  const int64_t hy = std::ceil(halo.second * frame.dbu / rh - 1e-9) * rh;
  const int64_t cx = std::max<int64_t>(2 * hx, ph::rule_dbu(channel.first, frame.dbu));
  const int64_t cy = std::max<int64_t>(2 * hy, ph::rule_dbu(channel.second, frame.dbu));
  int64_t xl = grid.x, yl = grid.y, xh = xl, yh = yl;
  for (const auto& row : frame.rows) {
    xl = std::min(xl, row.x);
    yl = std::min(yl, row.y);
    xh = std::max(xh, row.x + row.count * row.step);
    yh = std::max(yh, row.y + rh);
  }
  group.halo_x = hx;
  group.halo_y = hy;
  auto local = obstacles;
  std::vector<ph::Component*> banks;
  double center_x = 0, center_y = 0;
  for (auto& c : local) {
    if (held(c)) {
      continue;
    }
    if (!std::ranges::binary_search(group.banks, c.name.str())) {
      c.place.status = ph::Status::FIXED;
      continue;
    }
    banks.push_back(&c);
    center_x += c.place.x + .5 * c.place.width;
    center_y += c.place.y + .5 * c.place.height;
  }
  std::ranges::sort(banks, {}, [](const auto* c) { return std::tuple{c->place.y, c->place.x, c->name}; });
  const int64_t width = banks.front()->place.width, height = banks.front()->place.height;
  const int64_t rows = (banks.size() + 1) / 2;
  const int64_t array_height = rows * height + (rows - 1) * cy;
  const auto capacity = lef_track_capacity(tech, group.signal_layers).second;
  const int64_t gap = std::max<int64_t>({cx, int64_t(std::ceil(.55 * width)), capacity > 0 ? int64_t(std::ceil(group.bits.size() / capacity)) : 0});
  const int64_t array_width = 2 * width + gap;
  if (array_width + 2 * hx > .74 * (xh - xl) || array_height + 2 * hy > yh - yl) {
    group.reason
        = std::format("banks and halos need {} x {} DBU within 74% width of core ({},{}):({},{})", array_width + 2 * hx, array_height + 2 * hy, xl, yl, xh, yh);
    return;
  }
  // Preserve proximity to adjacent logic, including on a sparse core.
  const int64_t x = std::clamp<int64_t>(center_x / banks.size() - .5 * array_width, xl + hx, xh - hx - array_width);
  const int64_t y = std::clamp<int64_t>(center_y / banks.size() - .5 * array_height, yl + hy, yh - hy - array_height);
  for (size_t i = 0; i < banks.size(); ++i) {
    auto& c = *banks[i];
    auto orientation = inward(group, c, tech.macros.at(c.macro), i % 2 == 0);
    if (!orientation) {
      group.reason = "no legal inward write face on " + c.name;
      return;
    }
    c.place.orientation = *orientation;
    c.place.x = x + (i % 2) * (width + gap);
    c.place.y = y + (i / 2) * (height + cy);
  }
  legalize_macro_tracks(tech, frame, local, hx, hy, true, cx, cy, nullptr, nullptr, false, &off_track);
  Cells index;
  for (const auto& c : local) {
    index.emplace(c.name, &c);
  }
  group.proposed = measure_group(group, tech, frame, index);
  const auto& score = group.proposed;
  if (!score.channel || score.gap_um * frame.dbu + 1e-6 < cx) {
    group.reason = std::format("no common channel of {} DBU between {} and {} after legalization", cx, group.banks.front(), group.banks.back());
    return;
  }
  if (score.tracks < score.demand) {
    const auto& box = score.channel_dbu;
    group.reason = std::format("channel ({},{}):({},{}) DBU needs {} tracks and has {}", box.xl, box.yl, box.xh, box.yh, score.demand, score.tracks);
    return;
  }
  for (size_t i = 0; i < local.size(); ++i) {
    if (!held(obstacles[i])) {
      const auto& c = local[i];
      group.poses.push_back({c.name, c.macro, ph::orientation_name(c.place.orientation), double(c.place.x) / frame.dbu, double(c.place.y) / frame.dbu});
    }
  }
}
}  // namespace

Bank_metrics Bank_plan::measure(const ph::Technology& tech, const ph::Floorplan& frame) const {
  Cells cells;
  for (const auto& c : frame.components) {
    const auto master = tech.macros.find(c.macro);
    if (master == tech.macros.end()) {
      return {};
    }
    if (ph::hard_macro(master->second)) {
      cells.emplace(c.name, &c);
    }
  }
  auto score = measure_group(*this, tech, frame, cells);
  if (score.channel) {
    // Count complete unoccupied sites in the actual opening. A buffer
    // needs a contiguous gap at least as wide as its footprint.
    const auto& box = score.channel_dbu;
    score.free_sites = score.widest_gap_sites = 0;
    for (const auto& row : unoccupied_rows(tech, frame, 0, halo_x, halo_y)) {
      if (row.y < box.yl || row.y + row.height > box.yh) {
        continue;
      }
      const int64_t left = std::ceil((box.xl - row.x) / row.step), right = std::floor((box.xh - row.x) / row.step);
      for (const auto& [lo, hi] : row.free) {
        const auto count = std::max<int64_t>(0, std::min(hi, right) - std::max(lo, left));
        score.free_sites += count;
        score.widest_gap_sites = std::max(score.widest_gap_sites, count);
      }
    }
  }
  return score;
}

std::vector<Bank_plan> bank_plans(const Technology& technology, const ph::Floorplan& frame, std::pair<double, double> halo,
                                  std::optional<std::pair<double, double>> channel, std::string_view route_layers, std::vector<Macro_pose>* movable_seed,
                                  const std::map<std::string, std::string>& homes, bool fixed_off_track) {
  if (movable_seed) {
    movable_seed->clear();
  }
  const auto& tech = technology.lef;
  if (frame.rows.empty() || frame.dbu <= 0 || frame.dbu != tech.dbu) {
    return {};
  }
  std::vector<ph::Component> obstacles;
  std::map<Name, size_t> counts;
  Off_track_macros off_track;
  unsigned movable = 0;
  for (const auto& c : frame.components) {
    const auto m = tech.macros.find(c.macro);
    if (m == tech.macros.end()) {
      return {};
    }
    if (ph::hard_macro(m->second)) {
      if (!c.place.is_valid() || c.place.status == ph::Status::UNPLACED || ph::swaps_axes(c.place.orientation)) {
        return {};
      }
      ++counts[c.macro];
      movable += !held(c);
      if (fixed_off_track && held(c)) {
        off_track.insert(c.name);
      }
    } else if (!held(c)) {
      continue;
    }
    obstacles.push_back(c);
  }
  if (movable < 8) {
    return {};
  }
  Cells cells;
  cells.reserve(frame.components.size());
  for (const auto& c : frame.components) {
    cells.emplace(c.name, &c);
  }
  std::vector<const ph::Net*> incident;
  auto plans = detect(technology, frame, cells, counts, movable_seed ? &incident : nullptr);
  if (plans.empty()) {
    return {};
  }
  if (movable_seed) {
    *movable_seed = movable_start(tech, frame, cells, obstacles, plans, incident, homes);
  }
  const auto layers = routing::signal_routing_layers(tech, route_layers);
  cells.clear();
  for (const auto& c : obstacles) {
    cells.emplace(c.name, &c);
  }
  std::map<std::string, double> opportunity;
  for (auto& g : plans) {
    g.signal_layers = layers;
    opportunity[g.key] = 0;
    try {
      const auto control = measure_group(g, tech, frame, cells);
      opportunity[g.key] = control.span_um;
      arrange(g, tech, frame, obstacles, halo, channel.value_or(std::pair{0., 0.}), off_track);
    } catch (const std::runtime_error& error) {
      g.reason = error.what();
    } catch (const std::invalid_argument& error) {
      g.reason = error.what();
    }
  }
  std::ranges::stable_sort(plans, std::greater{}, [&](const auto& g) { return std::pair{!g.poses.empty(), opportunity.at(g.key)}; });
  return plans;
}
}  // namespace livehd::placement
