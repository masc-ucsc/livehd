// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "chunk_handoff.hpp"

#include <format>
#include <fstream>
#include <numeric>
#include <set>
#include <sstream>

#include "core/file_utils.hpp"
#include "handoff_rows.hpp"
#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/index_union_find.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/routing_occupancy.hpp"
#include "inou/lefdef/routing_rules.hpp"
#include "pass/route/route_tech.hpp"
#include "power_grid.hpp"
#include "power_grid_rules.hpp"
#include "prects_networks.hpp"

namespace livehd::placement {
namespace {
namespace ph = physical;
using XY = std::array<double, 2>;

using Edges = std::vector<Chunk_box>;
Edges edges(const Fp_chunk& c) {
  if (!c.perimeter.empty()) {
    return c.perimeter;
  }
  const auto& b = c.box;
  return {
      {0, b[1], b[0], b[2]},
      {0, b[3], b[0], b[2]},
      {1, b[0], b[1], b[3]},
      {1, b[2], b[1], b[3]}
  };
}

double distance(XY a, XY b) { return std::hypot(a[0] - b[0], a[1] - b[1]); }

// A clock is normally absent from the weighted placement nets. Give
// adjacent workers the same entry on the shared edge nearest the two
// endpoint centroids, without disturbing any planned data contacts.
std::optional<XY> common_entry(const Edges& left, const Edges& right, XY a, XY b) {
  double best = INFINITY;
  std::optional<XY> entry;
  for (const auto& l : left) {
    for (const auto& r : right) {
      const double lo = std::max(l[2], r[2]), hi = std::min(l[3], r[3]);
      if (l[0] != r[0] || l[1] != r[1] || hi <= lo) {
        continue;
      }
      const int k = int(l[0]);
      XY q{};
      q[k] = std::clamp(std::midpoint(a[k], b[k]), lo, hi);
      q[1 - k] = l[1];
      if (const double d = distance(q, a) + distance(q, b); d < best) {
        entry = q;
        best = d;
      }
    }
  }
  return entry;
}

// Preserve the track phase and row parity of the original frame. The
// extra row above and below is die clearance for power rails, never sites.
ph::Floorplan frame_for(const ph::Technology& tech, const ph::Floorplan& parent, const Fp_chunk& chunk) {
  ph::Floorplan fp;
  fp.design = parent.design;
  fp.dbu = parent.dbu;
  auto box = chunk.worker_box();
  for (auto row : parent.rows) {
    if (row.y < box[1] || row.y >= box[3]) {
      continue;
    }
    const auto lo = std::max(row.x, int64_t(std::llround(box[0])));
    const auto hi = std::min(row.x + row.count * row.step, int64_t(std::llround(box[2])));
    if (lo >= hi) {
      continue;
    }
    if (row.step <= 0 || (lo - row.x) % row.step || (hi - lo) % row.step) {
      throw std::invalid_argument("chunk boundary is off the parent site lattice");
    }
    row.x = lo;
    row.count = (hi - lo) / row.step;
    fp.rows.emplace_back(std::move(row));
  }
  if (fp.rows.empty()) {
    throw std::invalid_argument("chunk has no placement rows");
  }
  const double margin = std::round(tech.sites.at(fp.rows.front().site).height * fp.dbu);
  fp.die = {box[0], box[1] - margin, box[2], box[3] + margin};
  for (auto t : parent.tracks) {
    const int a = t.axis == "X" ? 0 : 1;
    if (t.step <= 0) {
      throw std::invalid_argument("invalid parent track step");
    }
    const auto start = std::max<int64_t>(0, std::ceil((box[a] - t.start) / t.step));
    const auto stop = std::min<int64_t>(t.count, 1 + std::floor((box[a + 2] - t.start) / t.step));
    if (start < stop) {
      t.start += start * t.step;
      t.count = stop - start;
      fp.tracks.emplace_back(std::move(t));
    }
  }
  for (const auto& b : chunk.exclusions) {
    fp.blockages.push_back({false, {}, {{b[0], b[1], b[2], b[3]}}});
  }
  return fp;
}

struct Slice {
  size_t net;
  std::vector<size_t> pins;
};
struct Worker {
  Edges rim;
  std::vector<size_t> cells;
  std::vector<Slice> nets;
  std::map<size_t, XY> ports;
  struct Contact {
    std::string name;
    bool input;
    std::pair<XY, int> position;
  };
  std::map<size_t, std::vector<Contact>> contacts;
};

// Cut pins use the same metal dimensions as the parent IO pins.
using Pin_shapes = std::array<std::optional<ph::Shape>, 2>;
Pin_shapes pin_shapes(const ph::Floorplan& fp, const ph::Technology& tech) {
  Pin_shapes result;
  for (const auto& t : fp.terminals) {
    if (t.use == "POWER" || t.use == "GROUND") {
      continue;
    }
    for (const auto& shape : t.shapes) {
      const auto& layer = tech.layers.at(shape.layer);
      auto& selected = result[layer.direction == "HORIZONTAL" ? 0 : 1];
      if (!selected) {
        selected = shape;
      }
    }
  }
  // A small parent may have pins on just one pair of opposite edges.
  // Use the closest orthogonal routing layer for the other orientation.
  for (int a : {0, 1}) {
    if (result[a]) {
      continue;
    }
    auto best = tech.routing_layers.size();
    auto other = result[1 - a] ? std::ranges::find(tech.routing_layers, result[1 - a]->layer) - tech.routing_layers.begin() : 0;
    for (size_t i = 0; i < tech.routing_layers.size(); ++i) {
      const auto& name = tech.routing_layers[i];
      const auto& layer = tech.layers.at(name);
      auto width = ph::wire_width_dbu(layer, fp.dbu);
      if (!width || layer.direction != (a ? "VERTICAL" : "HORIZONTAL")) {
        continue;
      }
      size_t delta = std::abs(ptrdiff_t(i) - other);
      if (delta < best && std::ranges::any_of(fp.tracks, [&](const auto& t) { return t.layer == name && t.axis == (a ? "X" : "Y"); })) {
        best = delta;
        const double length = std::max(4. * *width, std::ceil(2 * std::max(layer.pitch_x, layer.pitch_y) * fp.dbu));
        result[a] = ph::Shape{
            name, {0, 0, a ? double(*width) : length, a ? length : double(*width)}
        };
      }
    }
  }
  return result;
}

// A bar needs one full wire width on an actual preferred track. The
// placement demand grid can have a different pitch, offset and layer.
// All sides share each reservation, including T junctions.
struct Contact_grid {
  using Key = std::pair<int, int64_t>;
  std::map<Key, std::set<int64_t>> free;
  const Pin_shapes& shapes;
  // Keep an escape track beside a pin where possible. Dense seams can
  // still use the intervening tracks once the spaced slots are occupied.
  std::map<Key, std::set<int64_t>> spaced;
  double row_height = 0;

  // Project the actual straps and via pads onto all shared lines.
  // The chip grid includes feeders added for short rows by the macros.
  void reserve_grid(const ph::Technology& tech, const ph::Floorplan& fp) {
    // A cut pin has to admit a wire ending on its track. A via pad
    // can clear ordinary parallel spacing and still block that end.
    const auto stack = routing::derive_tech_stack(
        tech, fp.dbu,
        [&](const std::string& layer, bool horizontal) {
          return std::ranges::any_of(fp.tracks, [&](const auto& t) { return t.supported() && t.layer == layer && t.axis == (horizontal ? "Y" : "X"); });
        },
        true, {}, fp.tracks);
    std::array<int, 2> ends{}, corners{};
    for (const auto& layer : stack.layers) {
      for (int axis : {0, 1}) {
        if (shapes[axis] && shapes[axis]->layer == layer.name) {
          ends[axis] = layer.e2e;
          corners[axis] = layer.cs;
        }
      }
    }
    ph::Route_via_cache vias;
    const auto reserve = [&](const ph::Shape& metal) {
      for (int axis : {0, 1}) {
        if (!shapes[axis] || shapes[axis]->layer != metal.layer) {
          continue;
        }
        const auto& bar = shapes[axis]->rect;
        const auto& r = metal.rect;
        const double width = std::min(r.xh - r.xl, r.yh - r.yl);
        const double space = ph::rule_dbu(pg_layer_spacing(tech.layers.at(metal.layer), width / fp.dbu), fp.dbu);
        const double across = std::max<double>(space, corners[axis]) + .5 * (axis ? bar.xh - bar.xl : bar.yh - bar.yl);
        const double along = std::max<double>(space, ends[axis]) + corners[axis] + (axis ? bar.yh - bar.yl : bar.xh - bar.xl);
        const auto lo = std::ceil((axis ? r.xl : r.yl) - across), hi = std::floor((axis ? r.xh : r.yh) + across);
        const auto start = std::ceil((axis ? r.yl : r.xl) - along), end = (axis ? r.yh : r.xh) + along;
        for (auto it = free.lower_bound({1 - axis, int64_t(start)}); it != free.end() && it->first.first == 1 - axis && it->first.second <= end; ++it) {
          for (auto* tracks : {&it->second, &spaced.at(it->first)}) {
            tracks->erase(tracks->lower_bound(lo), tracks->upper_bound(hi));
          }
        }
      }
    };
    for (const auto& net : fp.special_nets) {
      ph::visit_route_geometry(tech, fp, net, reserve, true, nullptr, &vias);
    }
  }

  void add(const Edges& rim, const ph::Floorplan& parent) {
    for (const auto& edge : rim) {
      const int k = int(edge[0]);
      const auto& shape = shapes[1 - k];
      if (!shape) {
        continue;
      }
      const Key key{k, std::llround(edge[1])};
      auto& slots = free[key];
      auto& preferred = spaced[key];
      for (const auto& t : parent.tracks) {
        if (t.layer != shape->layer || t.step <= 0 || t.axis != (k ? "Y" : "X")) {
          continue;
        }
        const auto begin = std::max<int64_t>(0, std::ceil((edge[2] + t.step - t.start) / t.step));
        for (int64_t n = begin; n < t.count && t.start + n * t.step <= edge[3] - t.step; ++n) {
          slots.insert(t.start + n * t.step);
          if (n % contact_track_stride == 0) {
            preferred.insert(t.start + n * t.step);
          }
        }
      }
    }
  }

  std::optional<std::pair<XY, int>> take(const Edges& rim, XY target, const Edges* peer = nullptr, bool reserve = true) {
    std::pair<int, double> best{2, INFINITY};
    std::optional<std::pair<XY, int>> found;
    for (const auto& e : rim) {
      int k = int(e[0]);
      const Key key{k, std::llround(e[1])};
      auto& slots = free[key];
      auto consider = [&](double lo, double hi) {
        if (hi <= lo || slots.empty()) {
          return;
        }
        const auto nearest = [&](const auto& list, int rank, double inset, double penalty) {
          const double start = lo + inset, end = hi - inset;
          if (rank > best.first || start >= end) {
            return;
          }
          const auto test = [&](double pos) {
            if (pos <= start || pos >= end) {
              return;
            }
            XY q{};
            q[k] = pos;
            q[1 - k] = e[1];
            const std::pair cost{rank, distance(q, target) + penalty};
            if (cost < best) {
              best = cost;
              found = {q, 1 - k};
            }
          };
          auto it = list.lower_bound(std::max<int64_t>(std::floor(start) + 1, std::llround(std::clamp(target[k], start, end))));
          if (it != list.end()) {
            test(*it);
          }
          if (it != list.begin()) {
            test(*std::prev(it));
          }
        };
        const auto& r = shapes[1 - k]->rect;
        const double length = std::max(r.xh - r.xl, r.yh - r.yl);
        // Leave space for a buffer and its via at a T junction.
        // Try all shared edges before using a corner or filling a gap.
        // A short edge can still use its full track capacity.
        if (peer) {
          nearest(spaced[key], 0, std::max(row_height, length), 0);
        }
        nearest(spaced[key], peer ? 1 : 0, 0, 0);
        nearest(slots, peer ? 2 : 0, 0, 4 * length);
      };
      if (!peer) {
        consider(e[2], e[3]);
      } else {
        for (const auto& b : *peer) {
          if (e[0] == b[0] && e[1] == b[1]) {
            consider(std::max(e[2], b[2]), std::min(e[3], b[3]));
          }
        }
      }
    }
    if (found && reserve) {
      const auto& [q, axis] = *found;
      const Key key{1 - axis, std::llround(q[axis])};
      free.at(key).erase(std::llround(q[1 - axis]));
      spaced.at(key).erase(std::llround(q[1 - axis]));
    }
    return found;
  }
};

// Reserve real tracks before the workers see the floorplan. The PCRS
// barrier connects these pairs by identity, including intermediate homes
// with no local sink. An original top port appears on the outside once.
struct Crossings {
  using Contact = std::pair<XY, int>;
  Contact_grid& grid;
  std::vector<Worker>& workers;
  std::vector<Edges> outside;
  std::vector<std::vector<int>> peers;
  std::map<std::pair<int, int>, double> remaining;
  const std::map<Name, const ph::Terminal*>& terminals;
  std::ostream& links;
  Crossings(Contact_grid& g, std::vector<Worker>& homes, const std::map<Name, const ph::Terminal*>& top, std::ostream& out, const Chunk_contact_grid& capacity)
      : grid(g), workers(homes), outside(homes.size()), peers(homes.size()), terminals(top), links(out) {
    std::map<Contact_grid::Key, std::vector<std::pair<int, Chunk_box>>> lines;
    for (int i = 0; i < int(homes.size()); ++i) {
      for (const auto& e : homes[i].rim) {
        lines[{int(e[0]), std::llround(e[1])}].emplace_back(i, e);
      }
    }
    for (auto& [key, line] : lines) {
      for (auto& [i, e] : line) {
        bool interior = false;
        for (const auto& [j, f] : line) {
          if (i != j && std::min(e[3], f[3]) > std::max(e[2], f[2])) {
            peers[i].push_back(j);
            if (i < j) {
              remaining[{i, j}] += contact_merge_fraction * capacity.slots(key.first, std::max(e[2], f[2]), std::min(e[3], f[3]), 0);
            }
            interior = true;
          }
        }
        if (!interior) {
          outside[i].push_back(e);
        }
      }
    }
    for (auto& neighbors : peers) {
      std::ranges::sort(neighbors);
      neighbors.erase(std::unique(neighbors.begin(), neighbors.end()), neighbors.end());
    }
  }
  void connect(size_t id, const ph::Net& net, std::map<int, std::vector<size_t>>& groups, const std::map<Name, int>& owners) {
    if (groups.empty() || net.tie >= 0 || (groups.size() == 1 && groups.begin()->second.size() == net.connections.size())) {
      return;
    }
    const auto fail
        = [&] { throw std::invalid_argument("no connected set of free boundary tracks for " + net.name.str() + ", choose a different chunk partition"); };
    const auto& driver = net.connections.front();
    int root = driver.instance == "PIN" ? -1 : owners.at(driver.instance);
    for (const auto& c : net.connections) {
      if (c.instance != "PIN") {
        continue;
      }
      const auto* t = terminals.at(c.pin);
      const XY target{double(t->x), double(t->y)};
      int at = -1;
      double best = INFINITY;
      const auto consider = [&](int i) {
        if (auto q = grid.take(outside[i], target, nullptr, false)) {
          if (const double d = distance(q->first, target); d < best) {
            at = i;
            best = d;
          }
        }
      };
      for (const auto& [home, pins] : groups) {
        consider(home);
      }
      if (at < 0) {
        for (int j = 0; j < int(workers.size()); ++j) {
          consider(j);
        }
      }
      if (at < 0) {
        fail();
      }
      const auto point = grid.take(outside[at], target);
      const bool input = t->direction == "INPUT";
      if (input) {
        root = at;
      }
      groups.try_emplace(at);
      workers[at].contacts[id].push_back({t->name, input, *point});
      workers[at].ports.try_emplace(id, target);
    }
    if (root < 0) {
      fail();
    }
    std::set<int> connected{root}, pending;
    for (const auto& [home, pins] : groups) {
      if (home != root) {
        pending.insert(home);
      }
    }
    size_t edge = 0;
    bool reserve = true;
    while (!pending.empty()) {
      // Multi-source shortest hop count. Expand only through seams
      // having space. Prefer the slot near the planned contact on a
      // direct crossing; additional homes route ordinary feedthroughs.
      std::vector<int> todo(connected.begin(), connected.end());
      std::map<int, int> parent;
      std::map<int, XY> aims;
      int leaf = -1;
      for (size_t k = 0; k < todo.size() && leaf < 0; ++k) {
        const int i = todo[k];
        for (const int j : peers[i]) {
          if (connected.contains(j) || parent.contains(j)) {
            continue;
          }
          // Driver order and external ports can change the estimated
          // crossing tree. Prefer a path with headroom on every seam.
          if (reserve && remaining.at(std::minmax(i, j)) < 1) {
            continue;
          }
          XY aim{};
          int count = 0;
          for (int h : {i, j}) {
            if (auto p = workers[h].ports.find(id); p != workers[h].ports.end()) {
              ++count;
              aim[0] += p->second[0];
              aim[1] += p->second[1];
            }
          }
          if (!count) {
            // A broadcast primary input can reach a new home through a
            // chain of transit workers with no placement net of their own.
            if (auto p = workers[root].ports.find(id); p != workers[root].ports.end()) {
              aim = p->second;
            } else {
              // A sole driver in an interior home uses a remote top output.
              aim = workers[*pending.begin()].ports.at(id);
            }
          } else {
            aim[0] /= count;
            aim[1] /= count;
          }
          if (!grid.take(workers[i].rim, aim, &workers[j].rim, false)) {
            continue;
          }
          parent[j] = i;
          aims[j] = aim;
          if (pending.contains(j)) {
            leaf = j;
            break;
          }
          todo.push_back(j);
        }
      }
      if (leaf < 0) {
        if (reserve) {
          // A memory-forced cut may have no other path. Keep all legal
          // slots available in that case and still check physical access.
          reserve = false;
          continue;
        }
        fail();
      }
      reserve = true;
      pending.erase(leaf);
      while (!connected.contains(leaf)) {
        const auto from = parent.at(leaf);
        auto q = grid.take(workers[from].rim, aims.at(leaf), &workers[leaf].rim);
        if (!q) {
          fail();
        }
        remaining.at(std::minmax(from, leaf)) -= 1;
        auto name = edge ? std::format("port_{}_{}", id, edge) : std::format("port_{}", id);
        ++edge;
        while (terminals.contains(name)) {
          name += '_';
        }
        links << name << '\t' << from << '\t' << leaf << '\t' << std::llround(q->first[0]) << '\t' << std::llround(q->first[1]) << '\t'
              << grid.shapes.at(q->second)->layer << '\n';
        workers[from].contacts[id].push_back({name, false, *q});
        workers[leaf].contacts[id].push_back({name, true, *q});
        groups.try_emplace(leaf);
        connected.insert(leaf);
        leaf = from;
      }
    }
  }
};

void point_inward(ph::Terminal& t, const Fp_chunk& chunk, const Pin_shapes& shapes, int axis) {
  if (!shapes[axis]) {
    return;
  }
  const auto on_low = [&](const Chunk_box& b) {
    const auto a = axis ? t.y : t.x, other = axis ? t.x : t.y;
    return a == b[axis] && other >= b[1 - axis] && other <= b[3 - axis];
  };
  const bool low = chunk.region.empty() ? on_low(chunk.box) : std::ranges::any_of(chunk.region, on_low);
  auto shape = *shapes[axis];
  auto& r = shape.rect;
  const double w = r.xh - r.xl, h = r.yh - r.yl;
  const double x = axis ? -std::floor(w / 2) : (low ? 0 : -w);
  const double y = axis ? (low ? 0 : -h) : -std::floor(h / 2);
  r = {x, y, x + w, y + h};
  t.shapes.push_back(std::move(shape));
}
}  // namespace

Chunk_contact_grid chunk_contact_grid(const ph::Floorplan& fp, const ph::Technology& tech, double share) {
  const auto shapes = pin_shapes(fp, tech);
  Chunk_contact_grid grid;
  grid.share = share;
  for (const auto& t : fp.tracks) {
    const int axis = t.axis == "Y";
    const auto& shape = shapes[1 - axis];
    if (t.supported() && shape && shape->layer == t.layer && t.step > 0) {
      grid.lines[axis].push_back({double(t.start), double(t.step), t.count});
    }
  }
  return grid;
}

void project_chunk_grid(const ph::Technology& tech, const ph::Floorplan& grid, ph::Floorplan& worker) {
  if (worker.dbu != grid.dbu || !worker.special_nets.empty() || !worker.vias.empty()) {
    throw std::invalid_argument("incompatible worker power frame");
  }
  // The grid is generated from straight stripes and individual via
  // arrays. Clip along a stripe without changing its width or pitch.
  // Both views need a via pad that straddles the cut. Never split an array.
  const auto& box = worker.die;
  worker.vias = grid.vias;
  ph::Route_via_cache vias;
  vias.prepare(tech, grid);
  for (const auto& src : grid.special_nets) {
    auto& dst = worker.special_nets.emplace_back();
    dst.name = src.name;
    dst.use = src.use;
    for (const auto& wire : src.wires) {
      auto& out = dst.wires.edit().emplace_back();
      out.type = wire.type;
      for (const auto& path : wire.paths) {
        if (path.steps.size() != 2 || !path.width) {
          throw std::invalid_argument("invalid generated power path");
        }
        auto a = std::get<ph::Route_point>(path.steps.front());
        if (const auto* v = std::get_if<ph::Route_via>(&path.steps.back())) {
          if (vias.get(tech, grid, *v).bounds.translated(a.x, a.y).touches(box)) {
            out.paths.push_back(path);
          }
          continue;
        }
        auto b = std::get<ph::Route_point>(path.steps.back());
        const auto half = *path.width * .5;
        if (a.y == b.y) {
          if (a.y + half < box.yl || a.y - half > box.yh) {
            continue;
          }
          a.x = std::max(a.x, int64_t(box.xl));
          b.x = std::min(b.x, int64_t(box.xh));
          if (a.x >= b.x) {
            continue;
          }
        } else {
          if (a.x != b.x) {
            throw std::invalid_argument("non-Manhattan power stripe");
          }
          if (a.x + half < box.xl || a.x - half > box.xh) {
            continue;
          }
          a.y = std::max(a.y, int64_t(box.yl));
          b.y = std::min(b.y, int64_t(box.yh));
          if (a.y >= b.y) {
            continue;
          }
        }
        out.paths.push_back(path.with_steps(path.layer, {a, b}));
      }
      if (out.paths.empty()) {
        dst.wires.edit().pop_back();
      }
    }
    if (dst.wires.empty()) {
      throw Chunk_plan_infeasible("worker has no power metal for " + src.name.str());
    }
    for (const auto& pin : grid.terminals) {
      if (pin.net != src.name) {
        continue;
      }
      auto local = pin;
      for (auto& shape : local.shapes) {
        shape.rect = shape.rect.translated(pin.x, pin.y).intersection(box);
      }
      std::erase_if(local.shapes, [](const auto& s) { return s.rect.empty(); });
      if (!local.shapes.empty()) {
        local.x = local.y = 0;
        dst.connections.push_back({"PIN", local.name});
        worker.terminals.emplace_back(std::move(local));
      }
    }
  }
}

Chunk_frame::Chunk_frame(const std::string& file) : path(file), fixed(ph::read_def(file)) {
  if (fixed.special_nets.empty()) {
    return;
  }
  // Keep signal IO ordinals stable until the usual power handoff.
  supply.dbu = fixed.dbu;
  supply.vias.swap(fixed.vias);
  supply.special_nets.swap(fixed.special_nets);
  std::erase_if(fixed.terminals, [&](const auto& pin) {
    if (pin.use != "POWER" && pin.use != "GROUND") {
      return false;
    }
    supply.terminals.push_back(pin);
    return true;
  });
}

ph::Floorplan Chunk_frame::read(const std::string& file, const ph::Floorplan* known) const {
  // A later, already powered ECO frame includes its cell connections.
  // Leave those intact so update_supply_pins can apply the netlist delta.
  return file == path ? fixed : ph::read_def(file, known);
}

void Chunk_frame::check_supply(const ph::Floorplan& delivered) const {
  // A resize or resynthesis changes pin membership. The metal in the
  // interfaces reserved at floorplanning must remain fixed.
  for (const auto& expected : supply.special_nets) {
    const auto net = std::ranges::find(delivered.special_nets, expected.name, &ph::Net::name);
    if (net == delivered.special_nets.end() || net->use != expected.use || net->wires != expected.wires) {
      throw std::invalid_argument("worker lost or changed fixed supply metal for " + expected.name.str());
    }
  }
}

ph::Floorplan apply_chunk_grid(const ph::Technology& tech, const ph::Floorplan& grid, const ph::Floorplan& worker, const Pg_profile& profile) {
  if (!worker.special_nets.empty() || grid.special_nets.size() != profile.nets.size()) {
    throw std::invalid_argument("worker power grid does not match its supply profile");
  }
  auto result = worker;
  result.special_nets = grid.special_nets;
  result.vias = grid.vias;
  result.terminals.insert(result.terminals.end(), grid.terminals.begin(), grid.terminals.end());
  for (size_t i = 0; i < profile.nets.size(); ++i) {
    auto& net = result.special_nets[i];
    if (net.name != profile.nets[i]) {
      throw std::invalid_argument("worker supply name does not match the chip grid");
    }
    for (const auto& cell : result.components) {
      const auto& master = tech.macros.at(cell.macro);
      for (const auto& pin : profile.pin_names[i]) {
        if (master.pins.contains(pin)) {
          net.connections.push_back({cell.name, pin});
        }
      }
    }
  }
  return result;
}

void write_chunk_frames(const std::filesystem::path& root, const physical::Technology& tech, const physical::Floorplan& parent, const Chunk_plan& plan,
                        const std::map<Name, int>& homes, std::vector<bool> clock_nets, const Prects_library& roles, const Pg_profile* profile,
                        const ph::Tech_profile* policy, double contact_share) {
  std::vector<Worker> workers(plan.chunks.size());
  if (workers.empty() || !parent.special_nets.empty() || !parent.blockages.empty()) {
    throw std::invalid_argument("worker frames need an automatic floorplan before power grid construction");
  }
  const auto shapes = pin_shapes(parent, tech);
  Contact_grid grid{{}, shapes, {}};
  if (!parent.rows.empty()) {
    grid.row_height = std::round(tech.sites.at(parent.rows.front().site).height * parent.dbu);
  }
  std::map<Name, const ph::Terminal*> terminals;
  for (const auto& t : parent.terminals) {
    terminals.emplace(t.name, &t);
  }
  // Propagate the original port through clock buffers and gates before
  // cutting the graph. Many gates can supply the same worker. They
  // remain branches of one SDC clock, even across several boundaries.
  if (workers.size() > 1) {
    // A latch plus a sequence of discrete gates may have intermediate
    // nets with no recognizable sink pin. Keep a branch only if it is
    // reachable from a real source AND reaches a clock net. Never walk
    // through a flop, memory or the enable of an integrated clock gate.
    std::map<Name, Name> masters;
    for (const auto& c : parent.components) {
      masters.emplace(c.name, c.macro);
    }
    std::map<Name, std::vector<size_t>> outputs;
    for (size_t n = 0; n < parent.nets.size(); ++n) {
      const auto& pins = parent.nets[n].connections;
      if (!pins.empty() && pins.front().instance != "PIN") {
        outputs[pins.front().instance].push_back(n);
      }
    }
    std::map<size_t, std::vector<size_t>> upstream;
    std::set<std::pair<size_t, Name>> sources;
    std::vector<std::pair<size_t, Name>> pending;
    for (size_t i = 0; i < parent.nets.size(); ++i) {
      const auto& net = parent.nets[i];
      if (net.connections.empty()) {
        continue;
      }
      const auto& driver = net.connections.front();
      if (driver.instance == "PIN" && (clock_nets.at(i) || roles.clock_ports.contains(driver.pin.str()))) {
        pending.emplace_back(i, driver.pin);
      }
    }
    while (!pending.empty()) {
      const auto [index, port] = pending.back();
      pending.pop_back();
      if (!sources.emplace(index, port).second) {
        continue;
      }
      const auto& pins = parent.nets[index].connections;
      for (size_t k = 1; k < pins.size(); ++k) {
        if (auto it = outputs.find(pins[k].instance); it != outputs.end()) {
          const auto master = masters.at(pins[k].instance).str();
          if (roles.clocks.contains(master)) {
            const auto link = roles.links.find(master);
            if (link == roles.links.end() || std::ranges::none_of(link->second, [&](const auto& arc) { return arc.first == pins[k].pin; })) {
              continue;
            }
          }
          for (auto n : it->second) {
            upstream[n].push_back(index);
            pending.emplace_back(n, port);
          }
        }
      }
    }
    std::vector<size_t> back;
    for (const auto& [n, parents] : upstream) {
      if (clock_nets.at(n)) {
        back.push_back(n);
      }
    }
    while (!back.empty()) {
      const auto n = back.back();
      back.pop_back();
      for (auto source : upstream[n]) {
        if (!clock_nets[source]) {
          clock_nets[source] = true;
          back.push_back(source);
        }
      }
    }
    std::filesystem::create_directories(root);
    std::ofstream roots(root / "clock_roots.tsv");
    roots.exceptions(std::ios::failbit | std::ios::badbit);
    roots << "net_index\tport\n";
    for (const auto& [index, port] : sources) {
      if (clock_nets[index]) {
        roots << index << '\t' << port.str() << '\n';
      }
    }
  }
  for (size_t i = 0; i < parent.components.size(); ++i) {
    const auto& c = parent.components[i];
    if (!homes.contains(c.name)) {
      throw std::invalid_argument("no owner for worker cell " + c.name.str());
    }
    workers.at(homes.at(c.name)).cells.push_back(i);
  }
  for (size_t i = 0; i < workers.size(); ++i) {
    workers[i].rim = edges(plan.chunks[i]);
    if (workers.size() > 1) {
      grid.add(workers[i].rim, parent);
    }
    for (const auto& p : plan.chunks[i].ports) {
      workers[i].ports.emplace(p.net_index, p.xy);
    }
  }
  std::optional<ph::Floorplan> supply;
  if (profile && workers.size() > 1) {
    if (!policy) {
      throw std::invalid_argument("worker power grid needs a row and tap policy");
    }
    // The grid is one physical network. Starting a new stripe pitch
    // or building the same via array twice along a cut can short it.
    // Only fixed macros and a representative of each cell master are
    // needed to generate it, without the entire signal graph.
    ph::Floorplan fp;
    fp.design = parent.design;
    fp.dbu = parent.dbu;
    fp.die = parent.die;
    fp.rows = parent.rows;
    fp.tracks = parent.tracks;
    std::set<Name> masters;
    for (const auto& cell : parent.components) {
      if (ph::hard_macro(tech.macros.at(cell.macro))) {
        fp.components.push_back(cell);
        fp.components.back().place.status = ph::Status::FIXED;
      } else if (masters.insert(cell.macro).second) {
        fp.components.push_back(cell);
        fp.components.back().place.status = ph::Status::UNPLACED;
      }
    }
    fp.rows = cut_handoff_rows(fp, tech, *policy, false);
    supply = make_power_grid(tech, fp, *profile);
    grid.reserve_grid(tech, *supply);
  }
  std::ofstream links;
  Crossings layout(grid, workers, terminals, links, chunk_contact_grid(parent, tech, contact_share));
  if (workers.size() > 1) {
    links.open(root / "connections.tsv");
    links.exceptions(std::ios::badbit | std::ios::failbit);
    links << "terminal\tdriver\treceiver\tx_dbu\ty_dbu\tlayer\n";
  }
  // Partition the connection ordinals once. A clock with sinks in many
  // workers still takes one scan. No worker needs a copy of the chip DEF.
  for (size_t ni = 0; workers.size() > 1 && ni < parent.nets.size(); ++ni) {
    const auto& net = parent.nets[ni];
    std::map<int, std::vector<size_t>> groups;
    for (size_t j = 0; j < net.connections.size(); ++j) {
      const auto& p = net.connections[j];
      if (p.instance != "PIN") {
        groups[homes.at(p.instance)].push_back(j);
      }
    }
    if (groups.size() > 1 && net.tie < 0 && std::ranges::any_of(groups, [&](const auto& g) { return !workers.at(g.first).ports.contains(ni); })) {
      // A top-level input fixes the external entry only. Unplanned
      // internal contacts, especially clock branches, should follow the
      // sinks on the two sides of each cut. Crossings::connect averages
      // these local positions for each pair of incident workers.
      std::map<int, XY> centers;
      for (const auto& [home, pins] : groups) {
        auto& center = centers[home];
        for (auto pin : pins) {
          const auto name = net.connections[pin].instance;
          const auto it = std::ranges::lower_bound(parent.components, name, {}, &ph::Component::name);
          if (it == parent.components.end() || it->name != name) {
            throw std::invalid_argument("missing worker endpoint " + name.str());
          }
          center[0] += it->place.x;
          center[1] += it->place.y;
        }
        for (int a = 0; a < 2; ++a) {
          center[a] /= pins.size();
        }
      }
      std::optional<XY> seam;
      if (centers.size() == 2) {
        const auto& [i, a] = *centers.begin();
        const auto& [j, b] = *centers.rbegin();
        seam = common_entry(workers.at(i).rim, workers.at(j).rim, a, b);
      }
      for (const auto& [home, center] : centers) {
        workers.at(home).ports.try_emplace(ni, seam.value_or(center));
      }
    }
    layout.connect(ni, net, groups, homes);
    for (auto& [home, pins] : groups) {
      workers.at(home).nets.push_back({ni, std::move(pins)});
    }
  }
  for (size_t i = 0; i < workers.size(); ++i) {
    const auto& w = workers[i];
    const auto& chunk = plan.chunks[i];
    const auto dir = root / std::to_string(i);
    std::filesystem::create_directories(dir);
    std::ofstream seeds(dir / "seed.tsv"), ports(dir / "ports.tsv");
    seeds.exceptions(std::ios::failbit | std::ios::badbit);
    ports.exceptions(std::ios::failbit | std::ios::badbit);
    ports << "net_index\tnet\tterminal\tdirection\tx_dbu\ty_dbu\tclock\n";
    auto fp = workers.size() == 1 ? parent : frame_for(tech, parent, chunk);
    if (workers.size() != 1) {
      for (const auto index : w.cells) {
        fp.components.push_back(parent.components[index]);
      }
      for (const auto& s : w.nets) {
        const auto& src = parent.nets[s.net];
        ph::Net net{src.name, {}, {}, src.use, src.tie};
        for (size_t j : s.pins) {
          net.connections.push_back(src.connections[j]);
        }
        if (auto contacts = w.contacts.find(s.net); contacts != w.contacts.end()) {
          for (const auto& port : contacts->second) {
            const auto& [xy, axis] = port.position;
            const bool clock = clock_nets.at(s.net);
            ph::Terminal t{port.name,
                           src.name.str(),
                           port.input ? "INPUT" : "OUTPUT",
                           std::llrint(xy[0]),
                           std::llrint(xy[1]),
                           ph::Orientation::N,
                           ph::Status::FIXED,
                           {},
                           clock ? "CLOCK" : "SIGNAL"};
            point_inward(t, chunk, shapes, axis);
            net.connections.insert(port.input ? net.connections.begin() : net.connections.end(), ph::Connection{"PIN", t.name});
            ports << s.net << '\t' << src.name.str() << '\t' << t.name << '\t' << t.direction << '\t' << t.x << '\t' << t.y << '\t' << clock << '\n';
            fp.terminals.emplace_back(std::move(t));
          }
        }
        fp.nets.emplace_back(std::move(net));
      }
    }
    for (auto& c : fp.components) {
      if (ph::hard_macro(tech.macros.at(c.macro))) {
        c.place.status = ph::Status::FIXED;
      } else {
        seeds << c.name.str() << '\t' << c.place.x << '\t' << c.place.y << '\n';
      }
    }
    for (auto& t : fp.terminals) {
      t.status = ph::Status::FIXED;
    }
    ph::write_def(fp, (dir / "out.def").string());
    fp.nets.clear();
    std::erase_if(fp.components, [](const auto& c) { return c.place.status != ph::Status::FIXED && c.place.status != ph::Status::LOCKED; });
    if (supply) {
      project_chunk_grid(tech, *supply, fp);
    }
    ph::write_def(fp, (dir / "fixed.def").string());
  }
}

namespace {
// The generated grid of one supply is already connected within its
// worker. Only metal at the shared edges can join different workers.
// Via pads participate on their respective routing layers. A cut is
// not a horizontal conductor.
struct Supply_edges {
  ph::Routing_occupancy index;
  ph::Index_union_find groups;
  std::vector<std::pair<Name, size_t>> grids;
  std::vector<size_t> owners, hits;
  std::set<std::pair<size_t, size_t>> shorts;
  std::map<std::tuple<Name, std::string, int64_t, int64_t, std::string, ph::Orientation>, size_t> via_owner;

  explicit Supply_edges(int64_t dbu) : index(dbu) {}

  void begin(Name net, size_t worker) {
    grids.emplace_back(net, worker);
    groups.add();
  }

  // A cut through an array gives both workers the full fixed via. It
  // belongs to one supply in the chip. Keep real within-worker duplicates
  // and dissimilar arrays visible to DRC.
  bool shared_via(Name net, size_t worker, const ph::Route_path& path) {
    if (path.steps.size() != 2 || path.width != 0) {
      return false;
    }
    const auto* via = std::get_if<ph::Route_via>(&path.steps.back());
    const auto* at = std::get_if<ph::Route_point>(&path.steps.front());
    if (!via || !at) {
      return false;
    }
    auto [it, added] = via_owner.try_emplace(std::tuple{net, path.layer, at->x, at->y, via->name, via->orientation}, worker);
    return !added && it->second != worker;
  }

  void add(const ph::Shape& s, Chunk_routes& routes) {
    const auto id = grids.size() - 1;
    const auto [net, worker] = grids[id];
    index.query_into(hits, s.layer, s.rect, 0);
    for (auto hit : hits) {
      const auto peer = owners[hit];
      const auto [other, home] = grids[peer];
      if (home == worker || !s.rect.touches(index.rect_at(hit))) {
        continue;
      }
      if (net == other) {
        groups.merge(id, peer);
      } else if (shorts.emplace(peer, id).second) {
        routes.supply_shorts.push_back({other, net, home, worker, s.layer, s.rect.intersection(index.rect_at(hit))});
      }
    }
    index.insert(s, {});
    owners.push_back(id);
  }

  void finish(Chunk_routes& routes) {
    for (size_t i = 0; i < grids.size(); ++i) {
      ++routes.supply_workers[grids[i].first];
      if (groups.find(i) == i) {
        ++routes.supply_islands[grids[i].first];
      }
    }
  }
};
}  // namespace

// Reconnect the actual optimized worker netlists. A net can change name
// during local resynthesis and the same buffer name can be minted twice.
// Only the saved cut terminals identify the shared physical signal.
Chunk_terminals join_chunk_frames(const ph::Technology& tech, physical::Floorplan& parent, const std::filesystem::path& workers,
                                  const std::vector<std::filesystem::path>& inputs, Chunk_routes* routes) {
  if (inputs.size() < 2) {
    throw std::invalid_argument("chip timing needs at least two worker frames");
  }
  Chunk_terminals contacts(inputs.size());
  auto old = std::move(parent.nets);
  parent.nets.clear();
  parent.components.clear();
  if (routes) {
    *routes = {};
  }
  // A cut can have several exits, and buffering may have turned two
  // exits on the same logical net into different physical drivers. Unite
  // only segments attached to the very same contact. Pre-pairing packets
  // had just one local terminal per net and use the parent ordinal.
  const bool paired = std::filesystem::exists(workers / "connections.tsv");
  std::map<std::string, int64_t> clearance;
  if (routes && paired) {
    const ph::Signal_metal_rules rules(tech, parent);
    for (const auto& layer : tech.routing_layers) {
      if (auto bound = rules.clearance(layer)) {
        clearance.emplace(layer, *bound);
      }
    }
    for (const auto& [name, cut] : tech.cut_layers) {
      try {
        clearance.emplace(name, std::max(ph::signal_cut_spacing(cut, parent.dbu), ph::interlayer_cut_spacing_bound(cut, parent.dbu)));
      } catch (const std::invalid_argument&) {
        // Keep all nets on a layer without a proven clearance bound.
      }
    }
  }
  struct Segment {
    size_t original;
    ph::Net net;
    std::vector<std::pair<size_t, Name>> pins;
  };
  std::vector<Segment> segments;
  std::vector<size_t> leaders;
  std::map<Name, size_t> first_pin;
  std::map<Name, size_t> external;
  std::map<Name, ph::Terminal*> top;
  for (auto& t : parent.terminals) {
    top.emplace(t.name, &t);
  }
  const auto root_of = [&](size_t k) {
    while (leaders[k] != k) {
      leaders[k] = leaders[leaders[k]];
      k = leaders[k];
    }
    return k;
  };
  for (size_t i = 0; i < old.size(); ++i) {
    // Unused input pins, feedthroughs and constant top outputs have
    // no cell owner. Preserve them exactly once at the chip level.
    if (std::ranges::all_of(old[i].connections, [](const auto& c) { return c.instance == "PIN"; })) {
      parent.nets.emplace_back(std::move(old[i]));
      continue;
    }
    std::erase_if(old[i].connections, [](const auto& c) { return c.instance != "PIN"; });
    for (const auto& c : old[i].connections) {
      external.emplace(c.pin, i);
    }
  }
  Supply_edges supply_edges(parent.dbu);
  for (size_t worker = 0; worker < inputs.size(); ++worker) {
    const auto prefix = std::format("worker{}.", worker);
    auto fp = physical::read_def(inputs[worker].string());
    if (fp.dbu != parent.dbu || fp.design != parent.design) {
      throw std::invalid_argument("incompatible worker frame " + inputs[worker].string());
    }
    ph::Rect core = fp.die;
    ph::Route_via_cache vias;
    if (routes && paired) {
      // A worker's vertical die margin accommodates its power rails.
      // The actual shared edges are at the ends of the site rows.
      if (!fp.rows.empty()) {
        const auto height = std::round(tech.sites.at(fp.rows.front().site).height * fp.dbu);
        core.yl = std::ranges::min(fp.rows, {}, &ph::Row::y).y;
        core.yh = std::ranges::max(fp.rows, {}, &ph::Row::y).y + height;
      }
      for (const auto& via : fp.vias) {
        auto it = std::ranges::find(parent.vias, via.name, &ph::Via::name);
        if (it == parent.vias.end()) {
          parent.vias.push_back(via);
        } else if (*it != via) {
          throw std::invalid_argument("conflicting worker via " + via.name);
        }
      }
    }
    const auto near_boundary = [&](const ph::Net& net, bool special) {
      bool keep = false;
      ph::visit_route_geometry(
          tech, fp, net,
          [&](const ph::Shape& s) {
            if (keep) {
              return;
            }
            auto bound = clearance.find(s.layer);
            if (bound == clearance.end()) {
              keep = true;
              return;
            }
            const auto window = s.rect.expanded(std::max<int64_t>(1, bound->second));
            keep = !core.contains(window) || std::ranges::any_of(fp.blockages, [&](const auto& b) {
              return !b.soft && b.component.empty()
                     && std::ranges::any_of(b.rectangles, [&](const auto& r) { return window.overlaps(r) && (!special || !r.contains(window)); });
            });
          },
          special, nullptr, &vias);
      return keep;
    };
    if (routes && paired) {
      // A power net spans the entire worker. Keep individual paths
      // including their via pads, without copying every rail or any
      // of the worker-local supply pin lists to the chip verifier.
      ph::Net probe;
      auto& path = probe.wires.edit().emplace_back().paths.emplace_back();
      std::set<Name> local_supplies;
      for (const auto& supply : fp.special_nets) {
        probe.name = supply.name;
        const bool check = supply.use == "POWER" || supply.use == "GROUND";
        if (check) {
          if (!local_supplies.insert(supply.name).second) {
            throw std::invalid_argument("duplicate worker supply " + supply.name.str());
          }
          supply_edges.begin(supply.name, worker);
        }
        auto [it, fresh] = routes->supplies.try_emplace(supply.name);
        auto& dst = it->second;
        if (fresh) {
          dst.name = supply.name;
          dst.use = supply.use;
        } else if (dst.use != supply.use) {
          throw std::invalid_argument("conflicting worker supply use for " + supply.name.str());
        }
        for (const auto& wire : supply.wires) {
          ph::Wire edge;
          edge.type = wire.type;
          for (const auto& piece : wire.paths) {
            path = piece;
            if (near_boundary(probe, true)) {
              if (check) {
                ph::visit_route_geometry(
                    tech, fp, probe,
                    [&](const ph::Shape& s) {
                      if (tech.layers.contains(s.layer)) {
                        supply_edges.add(s, *routes);
                      }
                    },
                    true, nullptr, &vias);
              }
              if (!supply_edges.shared_via(supply.name, worker, path)) {
                edge.paths.push_back(std::move(path));
              }
            }
          }
          if (!edge.paths.empty()) {
            dst.wires.push_back(std::move(edge));
          }
        }
      }
    }
    for (auto& cell : fp.components) {
      cell.name = prefix + cell.name.str();
      parent.components.emplace_back(std::move(cell));
    }
    const auto ports = workers / std::to_string(worker) / "ports.tsv";
    std::ifstream f(ports);
    std::string header;
    if (!std::getline(f, header) || header != "net_index\tnet\tterminal\tdirection\tx_dbu\ty_dbu\tclock") {
      throw std::invalid_argument("missing or invalid port table " + ports.string());
    }
    std::map<Name, size_t> index;
    std::string line;
    while (std::getline(f, line)) {
      size_t id;
      std::string net, pin, direction;
      int64_t x, y;
      bool clock;
      std::istringstream fields(line);
      if (!(fields >> id >> net >> pin >> direction >> x >> y >> clock) || id >= old.size() || old[id].name != net || !index.emplace(pin, id).second) {
        throw std::invalid_argument("inconsistent port table " + ports.string() + " at " + line);
      }
      contacts[worker].emplace(pin, Chunk_terminal{x, y, clock});
      if (clock) {
        for (auto& t : parent.terminals) {
          if (t.name == pin) {
            t.use = "CLOCK";
          }
        }
      }
    }
    std::map<Name, const ph::Terminal*> actual;
    for (const auto& t : fp.terminals) {
      actual.emplace(t.name, &t);
    }
    for (auto& net : fp.nets) {
      std::optional<size_t> boundary;
      std::vector<std::pair<size_t, Name>> pins;
      for (auto& c : net.connections) {
        if (c.instance != "PIN") {
          c.instance = prefix + c.instance.str();
          continue;
        }
        const auto port = index.find(c.pin);
        if (port == index.end() || (boundary && *boundary != port->second)) {
          throw std::invalid_argument("unknown or shorted boundary port " + prefix + c.pin.str());
        }
        boundary = port->second;
        pins.emplace_back(worker, c.pin);
        auto& stub = contacts[worker].at(c.pin);
        const auto& t = *actual.at(c.pin);
        if (stub.x != t.x || stub.y != t.y || t.shapes.empty()) {
          throw std::invalid_argument("moved or shapeless worker terminal " + prefix + c.pin.str());
        }
        stub.layer = t.shapes.front().layer;
        stub.shapes = t.shapes;
        stub.input = t.direction == "INPUT";
        // The two workers must both put a real wire on the common
        // point. A terminal rectangle itself is not chip metal.
        for (const auto& wire : net.wires) {
          for (const auto& path : wire.paths) {
            if (path.layer != stub.layer) {
              continue;
            }
            const ph::Route_point* last = nullptr;
            for (const auto& step : path.steps) {
              const auto* point = std::get_if<ph::Route_point>(&step);
              if (last && point && (last->x == point->x || last->y == point->y) && std::min(last->x, point->x) <= stub.x
                  && stub.x <= std::max(last->x, point->x) && std::min(last->y, point->y) <= stub.y && stub.y <= std::max(last->y, point->y)) {
                stub.metal = true;
              }
              last = point;
            }
          }
        }
        index.erase(port);
      }
      bool keep = routes && paired && std::ranges::any_of(pins, [&](const auto& p) { return !external.contains(p.second); });
      if (routes && paired && !keep) {
        // A local net can approach an edge and short to its neighbor
        // without ever appearing in the crossing table. Retain the full
        // net if any via or wire can interact across the boundary.
        keep = near_boundary(net, false);
      }
      if (!keep) {
        net.wires = {};
      }
      if (!boundary) {
        net.name = prefix + net.name.str();
        if (keep) {
          routes->wires.emplace(parent.nets.size(), std::move(net.wires.edit()));
          net.wires = {};
        }
        parent.nets.emplace_back(std::move(net));
        continue;
      }
      const auto ordinal = segments.size();
      leaders.push_back(ordinal);
      for (const auto& [home, pin] : pins) {
        const Name key = paired ? pin : old[*boundary].name;
        auto [it, first] = first_pin.emplace(key, ordinal);
        if (!first) {
          const auto other = root_of(it->second);
          if (segments.at(it->second).original != *boundary) {
            throw std::invalid_argument("inconsistent boundary identity " + pin.str());
          }
          leaders[root_of(ordinal)] = other;
        }
      }
      segments.push_back({*boundary, std::move(net), std::move(pins)});
    }
    if (!index.empty()) {
      throw std::invalid_argument("missing worker port " + prefix + index.begin()->first.str());
    }
  }
  struct Zone {
    size_t net;
    std::vector<std::pair<size_t, Name>> contacts;
  };
  std::map<size_t, Zone> zones;
  std::set<size_t> originals;
  std::map<Name, std::vector<Chunk_terminal*>> endpoints;
  std::set<Name> attached;
  for (size_t i = 0; i < segments.size(); ++i) {
    auto& segment = segments[i];
    const auto ordinal = segment.original;
    const auto [it, fresh] = zones.try_emplace(root_of(i), Zone{parent.nets.size(), {}});
    if (fresh) {
      auto& dst = parent.nets.emplace_back();
      dst.name = originals.insert(ordinal).second ? old[ordinal].name : Name(std::format("junction_{}_{}", ordinal, i));
      dst.use = old[ordinal].use;
      if (!paired) {
        dst.connections = std::move(old[ordinal].connections);
      }
    }
    auto& zone = it->second;
    auto& dst = parent.nets[zone.net];
    if (segment.net.tie >= 0) {
      if (dst.tie >= 0 && dst.tie != segment.net.tie) {
        throw std::invalid_argument("conflicting constants on " + dst.name.str());
      }
      dst.tie = segment.net.tie;
    }
    for (auto& c : segment.net.connections) {
      if (c.instance != "PIN") {
        dst.connections.emplace_back(std::move(c));
      }
    }
    for (const auto& [worker, pin] : segment.pins) {
      auto& contact = contacts[worker].at(pin);
      zone.contacts.emplace_back(worker, pin);
      if (auto ex = external.find(pin); ex != external.end()) {
        if (ex->second != ordinal || (paired && !attached.insert(pin).second)) {
          throw std::invalid_argument("incorrect chip port assignment " + pin.str());
        }
        if (paired) {
          dst.connections.emplace_back("PIN", pin);
          auto& t = *top.at(pin);
          t.net = dst.name.str();
          t.x = contact.x;
          t.y = contact.y;
          t.shapes = contact.shapes;
        }
      } else if (paired) {
        endpoints[pin].push_back(&contact);
        if (routes) {
          routes->net_by_contact.emplace(pin, zone.net);
        }
      }
    }
    if (routes && !segment.net.wires.empty()) {
      auto& wires = routes->wires[zone.net];
      for (auto& wire : segment.net.wires.edit()) {
        wires.push_back(std::move(wire));
      }
    }
  }
  for (const auto& [name, ends] : endpoints) {
    if (ends.size() != 2 || ends[0]->input == ends[1]->input || ends[0]->layer != ends[1]->layer || ends[0]->x != ends[1]->x || ends[0]->y != ends[1]->y
        || ends[0]->clock != ends[1]->clock) {
      throw std::invalid_argument("unpaired worker connection " + name.str());
    }
  }
  for (const auto& [pin, id] : external) {
    if (!originals.contains(id) || (paired && !attached.contains(pin))) {
      throw std::invalid_argument("chip port lost at worker cut: " + pin.str());
    }
  }
  for (const auto& [key, zone] : zones) {
    auto& net = parent.nets[zone.net];
    for (const auto& c : net.connections) {
      if (c.instance == "PIN") {
        continue;
      }
      for (const auto& [worker, pin] : zone.contacts) {
        contacts[worker].at(pin).anchor = Pin_label(c.instance, c.pin);
      }
      break;
    }
  }
  if (routes) {
    supply_edges.finish(*routes);
  }
  return contacts;
}

Chunk_routes::Report Chunk_routes::verify(const ph::Technology& tech, const ph::Floorplan& parent, const ph::Floorplan& crossings) const {
  std::map<size_t, std::vector<const ph::Net*>> bridges;
  for (const auto& net : crossings.nets) {
    bridges[net_by_contact.at(net.name)].push_back(&net);
  }
  ph::Route_components cells(parent);
  ph::Route_via_cache vias;
  Report report;
  report.checked = bridges.size();
  for (const auto& [index, links] : bridges) {
    // Check actual pins, vias and conductors after dropping the artificial
    // worker ports. A broken feedthrough can still touch both cut points.
    auto net = parent.nets.at(index);
    if (auto it = wires.find(index); it != wires.end()) {
      net.wires = it->second;
    }
    for (const auto* link : links) {
      for (const auto& wire : link->wires) {
        net.wires.push_back(wire);
      }
    }
    auto check = ph::check_route_connectivity(tech, parent, net, &cells, nullptr, &vias);
    if (!check.connected) {
      report.opens.emplace(net.name, std::move(check.reason));
    }
  }
  return report;
}

ph::Floorplan Chunk_routes::boundary_frame(const ph::Floorplan& parent, const ph::Floorplan& crossings) && {
  ph::Floorplan frame;
  frame.design = parent.design;
  frame.dbu = parent.dbu;
  frame.die = parent.die;
  frame.rows = parent.rows;
  frame.tracks = parent.tracks;
  frame.vias = parent.vias;
  for (auto& [name, supply] : supplies) {
    if (!supply.wires.empty()) {
      frame.special_nets.emplace_back(std::move(supply));
    }
  }
  for (const auto& link : crossings.nets) {
    auto& merged = wires[net_by_contact.at(link.name)];
    merged.insert(merged.end(), link.wires.begin(), link.wires.end());
  }
  std::set<Name> cells, ports;
  for (auto& [index, metal] : wires) {
    auto& net = frame.nets.emplace_back(parent.nets.at(index));
    net.wires = std::move(metal);
    for (const auto& pin : net.connections) {
      if (pin.instance == "PIN") {
        ports.insert(pin.pin);
      } else {
        cells.insert(pin.instance);
      }
    }
  }
  for (const auto& cell : parent.components) {
    if (cells.contains(cell.name)) {
      frame.components.push_back(cell);
    }
  }
  for (const auto& pin : parent.terminals) {
    if (ports.contains(pin.name)) {
      frame.terminals.push_back(pin);
    }
  }
  return frame;
}

ph::Floorplan route_chunk_crossings(const ph::Technology& tech, const ph::Floorplan& parent, const Chunk_terminals& contacts) {
  ph::Floorplan result;
  result.design = parent.design;
  result.dbu = parent.dbu;
  result.die = parent.die;
  result.rows = parent.rows;
  result.tracks = parent.tracks;
  std::map<Name, size_t> first;
  for (size_t i = 0; i < contacts.size(); ++i) {
    for (const auto& [pin, t] : contacts[i]) {
      const auto [it, fresh] = first.emplace(pin, i);
      if (fresh) {
        continue;  // An external IO has only one owner.
      }
      const auto j = it->second;
      const auto& peer = contacts[j].at(pin);
      const auto& layer = tech.layers.at(t.layer);
      const bool horizontal = layer.direction == "HORIZONTAL";
      const auto width = ph::wire_width_dbu(layer, parent.dbu);
      const auto invalid = [&] { return std::invalid_argument("incompatible reserved metal at " + pin.str()); };
      if (!width || peer.layer != t.layer || peer.x != t.x || peer.y != t.y || peer.input == t.input || peer.clock != t.clock) {
        throw invalid();
      }
      const auto along = [&](const Chunk_terminal& end) -> int64_t {
        if (end.shapes.size() != 1 || end.shapes.front().layer != end.layer) {
          throw invalid();
        }
        const auto& r = end.shapes.front().rect;
        const auto lo = horizontal ? r.xl : r.yl, hi = horizontal ? r.xh : r.yh;
        if ((horizontal ? r.yl : r.xl) != -*width / 2 || (horizontal ? r.yh : r.xh) != *width / 2 || !((lo == 0 && hi > 0) || (hi == 0 && lo < 0))) {
          throw invalid();
        }
        return std::llround(lo + hi);
      };
      auto [lo, hi] = std::minmax({along(t), along(peer)});
      if (lo >= 0 || hi <= 0) {
        throw invalid();
      }
      auto& net = result.nets.emplace_back();
      net.name = pin;
      net.use = t.clock ? "CLOCK" : "SIGNAL";
      for (size_t home : {j, i}) {
        const auto& end = contacts[home].at(pin);
        const auto name = std::format("worker{}.{}", home, pin.str());
        result.terminals.push_back(
            {name, pin.str(), end.input ? "OUTPUT" : "INPUT", end.x, end.y, ph::Orientation::N, ph::Status::FIXED, end.shapes, net.use.str()});
        net.connections.push_back({"PIN", name});
      }
      const auto point = [&](int64_t d) { return ph::Route_point{t.x + (horizontal ? d : 0), t.y + (horizontal ? 0 : d), 0}; };
      // Both routers own their half of this same wire, even across
      // rip-up. The common point is also the RC junction. There is no
      // additional length to charge when reconnecting the two trees.
      net.wires.push_back({"FIXED", {{t.layer, {}, {}, {point(lo), point(0), point(hi)}}}});
    }
  }
  return result;
}

// Keep the measured wires on both sides of a cut. The local IO nodes
// become junctions, with a zero-length link for touching track contacts.
// Displaced terminals still require top-level metal. Price only that gap
// with the directional wire model, and count those links separately.
Chunk_rc_stats join_chunk_rc(ph::Parasitics& rc, const ph::Floorplan& frame, const Net_wire_rc& wires, const Chunk_terminals& ports,
                             const std::vector<std::filesystem::path>& files, bool planning) {
  if (ports.size() != files.size() || frame.dbu <= 0) {
    throw std::invalid_argument("expected one RC snapshot per worker");
  }
  struct Part {
    ph::Rc_net tree;
    size_t worker;
    std::vector<std::pair<unsigned, Name>> pins;
  };
  std::map<Pin_label, size_t> owner;
  for (size_t i = 0; i < rc.nets.size(); ++i) {
    for (const auto& n : rc.nets[i].nodes) {
      if (!n.pin.bare()) {
        owner.emplace(n.pin, i);
      }
    }
  }
  std::map<Name, Chunk_terminal> top;
  for (const auto& t : frame.terminals) {
    top.emplace(t.name, Chunk_terminal{t.x, t.y, t.use == "CLOCK"});
  }
  const auto labels = [](const ph::Rc_net& net) {
    std::vector<Pin_label> result;
    for (const auto& n : net.nodes) {
      if (!n.pin.empty()) {
        result.push_back(n.pin);
      }
    }
    std::ranges::sort(result);
    return result;
  };
  std::map<size_t, std::vector<Part>> cuts;
  Chunk_rc_stats stats;
  for (size_t worker = 0; worker < files.size(); ++worker) {
    const auto text = file_utils::read_file(files[worker].string());
    if (!text) {
      throw std::invalid_argument("missing worker RC " + files[worker].string());
    }
    auto local = ph::deserialize_parasitics_exact(*text);
    const auto prefix = std::format("worker{}.", worker);
    if (worker == 0) {
      rc.stage = local.stage;
      rc.virtual_default = {};
      rc.virtual_strengths.clear();
      rc.virtual_roots.clear();
      rc.virtual_shields = false;
    } else if (rc.stage != local.stage) {
      throw std::invalid_argument("inconsistent worker RC stages");
    }
    // The connected check reads actual cells. Older worker snapshots
    // may still contain a virtual model from the signal-only solve.
    if (planning) {
      if (worker == 0) {
        rc.virtual_default = local.virtual_default;
        rc.virtual_strengths = local.virtual_strengths;
        rc.virtual_shields = local.virtual_shields;
      } else if (rc.virtual_default != local.virtual_default || rc.virtual_strengths != local.virtual_strengths
                 || rc.virtual_shields != local.virtual_shields) {
        throw std::invalid_argument("inconsistent worker buffer models");
      }
      for (const auto& [driver, model] : local.virtual_roots) {
        if (!Pin_label(driver).bare()) {
          rc.virtual_roots.emplace(prefix + driver, model);
        }
      }
    }
    for (const auto& label : local.timing_cuts) {
      if (!Pin_label(label).bare()) {
        rc.timing_cuts.emplace(prefix + label);
      } else if (top.contains(label)) {
        rc.timing_cuts.emplace(label);
      }
    }
    for (auto& net : local.nets) {
      std::optional<size_t> id;
      std::vector<std::pair<unsigned, Name>> boundary;
      for (unsigned k = 0; k < net.nodes.size(); ++k) {
        auto& pin = net.nodes[k].pin;
        if (pin.empty()) {
          continue;
        }
        if (pin.bare()) {
          boundary.emplace_back(k, pin.pin());
          const auto& stub = ports[worker].at(pin.pin());
          if (auto anchor = owner.find(stub.anchor); anchor != owner.end()) {
            id = anchor->second;
          }
          pin = Pin_label();
        } else {
          pin = Pin_label(prefix + pin.instance().str(), pin.pin());
          if (!id) {
            if (auto it = owner.find(pin); it != owner.end()) {
              id = it->second;
            }
          }
        }
      }
      if (!id) {
        continue;
      }
      if (!net.driver.bare()) {
        net.driver = Pin_label(prefix + net.driver.instance().str(), net.driver.pin());
      }
      auto& target = rc.nets[*id];
      if (boundary.empty()) {
        if (target.driver == net.driver && labels(target) == labels(net)) {
          target = std::move(net);
          ++stats.local;
        }
        continue;
      }
      cuts[*id].push_back({std::move(net), worker, std::move(boundary)});
    }
  }
  for (auto& [id, parts] : cuts) {
    auto& target = rc.nets[id];
    ph::Rc_net merged;
    merged.driver = target.driver;
    std::map<Name, std::vector<std::pair<unsigned, const Chunk_terminal*>>> links;
    for (const auto& n : target.nodes) {
      if (n.pin.bare() && !n.pin.empty()) {
        links[n.pin.pin()].emplace_back(merged.nodes.size(), &top.at(n.pin.pin()));
        merged.nodes.push_back({n.pin, 0});
      }
    }
    for (auto& p : parts) {
      const unsigned offset = merged.nodes.size();
      for (const auto& [node, pin] : p.pins) {
        links[pin].emplace_back(offset + node, &ports[p.worker].at(pin));
      }
      merged.wire_length_um += p.tree.wire_length_um;
      merged.nodes.insert(merged.nodes.end(), p.tree.nodes.begin(), p.tree.nodes.end());
      for (const auto& edge : p.tree.edges) {
        merged.edges.push_back({edge.from + offset, edge.to + offset, edge.resistance_ohm});
      }
    }
    // No partial RC or phantom sink when the extractor omitted a net.
    if (labels(merged) != labels(target) || std::ranges::any_of(links, [](const auto& entry) { return entry.second.size() < 2; })) {
      continue;
    }
    size_t estimated = 0;
    for (const auto& [name, points] : links) {
      const auto [a, source] = points.front();
      for (const auto& [b, t] : points) {
        if (a == b) {
          continue;
        }
        const double dx = std::abs(double(t->x - source->x)) / frame.dbu, dy = std::abs(double(t->y - source->y)) / frame.dbu;
        const auto& wire = (t->clock || source->clock) ? wires.clock : wires.signal;
        const double half = .5 * (dx * wire.horizontal_c + dy * wire.vertical_c);
        merged.nodes[a].capacitance_ff += half;
        merged.nodes[b].capacitance_ff += half;
        merged.edges.push_back({a, b, dx * wire.horizontal_r + dy * wire.vertical_r});
        merged.wire_length_um += dx + dy;
        estimated += dx + dy > 0;
      }
    }
    if (merged.edges.size() + 1 != merged.nodes.size()) {
      continue;
    }
    stats.estimated_links += estimated;
    ph::validate_rc_tree(merged);
    target = std::move(merged);
    ++stats.joined;
  }
  stats.fallback = rc.nets.size() - stats.local - stats.joined;
  return stats;
}
}  // namespace livehd::placement
