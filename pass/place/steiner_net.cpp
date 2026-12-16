// This file is distributed under the BSD 3-Clause License. See LICENSE for
// details.
#include "steiner_net.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>

#include "pass/timing/wire.hpp"
#include "steiner_topology.hpp"

namespace livehd::placement {

namespace {
// Per-thread working storage (detail::thread_scratch) of the RC tree builder,
// which runs for every net at every timing update: each build reuses the
// capacity the previous one left. Nothing here calls back into a user of the
// same storage, and every build resets what it reads.
struct Net_scratch {
  std::vector<std::pair<int, int>> positions, distinct;
  std::vector<std::pair<std::pair<int, int>, unsigned>>
      by_position; // (position, pin), sorted
  std::vector<unsigned> pin_location, location_node, rc_vertex, parent, size;
  std::vector<Steiner_location> locations;
  std::vector<double> edge_capacitance, edge_length;
  Steiner_topology tree;
};
// The critical-sink search of a moving net: every evaluation overwrites all of
// these.
struct Refine_scratch {
  timing::fast::Elmore solver;
  std::vector<timing::fast::Wire_edge> edges;
  std::vector<float> caps;
};
// A moving net's rebuild: the tree is made in the spare and swapped in, so a
// net's old storage serves the next rebuild.
struct Rebuild_scratch {
  Steiner_net spare;
  std::vector<std::pair<int, int>> coordinates;
  std::vector<std::pair<std::pair<int, int>, unsigned>> terminals;
  std::vector<std::pair<int, unsigned>> x_tracks, y_tracks;
  std::vector<std::pair<unsigned, unsigned>> tracks;
};
} // namespace

// Placement RC uses driver-aware Steiner trees, with half each wire's
// capacitance on each end. Coincident pins attach to a shared junction through
// 1e-9 ohm edges. If driver-aware construction exceeds its work bound, spatial
// FLUTE groups are joined by representative trees and any cycles are removed.
static void build_steiner_net(
    const std::vector<std::pair<double, double>> &pins, size_t driver_index,
    const std::array<double, 4> &per_um, double dbu, bool *approximate,
    std::vector<std::pair<int, int>> *coordinates, Steiner_net &rc) {
  if (driver_index >= pins.size()) {
    throw std::invalid_argument("Steiner RC requires a driver pin");
  }
  struct {
    double horizontal_r, horizontal_c, vertical_r, vertical_c;
  } wire{per_um[0], per_um[1], per_um[2], per_um[3]};
  auto &scratch = detail::thread_scratch<Net_scratch>();
  auto &positions = scratch.positions;
  positions.clear();
  for (const auto &xy : pins) {
    if (!std::isfinite(xy.first) || !std::isfinite(xy.second) ||
        std::abs(xy.first) > std::numeric_limits<int>::max() / 4.0 ||
        std::abs(xy.second) > std::numeric_limits<int>::max() / 4.0) {
      throw std::runtime_error("coordinates exceed FLUTE integer range");
    }
    positions.emplace_back(std::llround(xy.first), std::llround(xy.second));
  }
  rc.node_cap_ff.clear();
  rc.edges.clear();
  rc.wire_length_um = 0;
  if (coordinates) {
    *coordinates = positions;
  }
  if (wire.horizontal_r == 0 && wire.vertical_r == 0 &&
      wire.horizontal_c == 0 && wire.vertical_c == 0) {
    // One ideal junction gives every pin the same load and zero wire delay.
    const auto hub = static_cast<unsigned>(pins.size());
    rc.node_cap_ff.assign(pins.size() + 1, 0);
    if (coordinates) {
      coordinates->push_back(positions[driver_index]);
    }
    rc.edges.reserve(hub);
    for (unsigned pin = 0; pin < hub; ++pin) {
      rc.edges.push_back({pin, hub, 0});
    }
    return;
  }
  // The distinct pin locations in ascending order (the order a timing or FLUTE
  // tree numbers them), and each pin's.
  auto &by_position = scratch.by_position;
  auto &distinct = scratch.distinct;
  auto &pin_location = scratch.pin_location;
  by_position.clear();
  for (unsigned i = 0; i < positions.size(); ++i) {
    by_position.emplace_back(positions[i], i);
  }
  std::sort(by_position.begin(), by_position.end());
  distinct.clear();
  pin_location.resize(positions.size());
  for (const auto &[xy, pin] : by_position) {
    if (distinct.empty() || distinct.back() != xy) {
      distinct.push_back(xy);
    }
    pin_location[pin] = distinct.size() - 1;
  }
  bool timing_tree_built = false;
  auto &timing = scratch.tree;
  auto &locations = scratch.locations;
  if (distinct.size() > 1) {
    locations.assign(distinct.begin(), distinct.end());
    const auto root_location =
        std::lower_bound(locations.begin(), locations.end(),
                         Steiner_location{positions[driver_index].first,
                                          positions[driver_index].second});
    try {
      timing_steiner_topology(locations, root_location - locations.begin(),
                              timing);
      timing_tree_built = true;
    } catch (const std::length_error &) {
      // Construction has not modified the RC graph, so fallback starts clean.
    }
  }
  // Pins first, then one junction per distinct location in the order of the
  // first pin there, then the timing tree's own junctions; every pin hangs off
  // its location's junction.
  rc.node_cap_ff.reserve(pins.size() + (timing_tree_built
                                            ? timing.locations.size()
                                            : distinct.size()));
  rc.edges.reserve(pins.size() + (timing_tree_built ? timing.edges.size() : 0));
  rc.node_cap_ff.assign(pins.size(), 0);
  auto &location_node = scratch.location_node;
  constexpr auto unassigned = std::numeric_limits<unsigned>::max();
  location_node.assign(distinct.size(), unassigned);
  auto &edge_capacitance = scratch.edge_capacitance;
  auto &edge_length = scratch.edge_length;
  edge_capacitance.assign(positions.size(), 0);
  edge_length.assign(positions.size(), 0);
  for (size_t i = 0; i < positions.size(); ++i) {
    auto &node = location_node[pin_location[i]];
    if (node == unassigned) {
      node = rc.node_cap_ff.size();
      if (coordinates) {
        coordinates->push_back(positions[i]);
      }
      rc.node_cap_ff.push_back(0);
    }
    rc.edges.push_back({static_cast<unsigned>(i), node, 1e-9});
  }
  auto add_edge = [&](unsigned a, unsigned b, double dx, double dy) {
    if (a == b) {
      return;
    }
    const double resistance =
        (wire.horizontal_r * dx + wire.vertical_r * dy) / dbu;
    const double capacitance =
        (wire.horizontal_c * dx + wire.vertical_c * dy) / dbu;
    rc.edges.push_back({a, b, std::max(1e-9, resistance)});
    edge_capacitance.push_back(capacitance);
    edge_length.push_back((dx + dy) / dbu);
    rc.wire_length_um += edge_length.back();
    rc.node_cap_ff[a] += capacitance / 2;
    rc.node_cap_ff[b] += capacitance / 2;
  };
  if (timing_tree_built) {
    auto &rc_vertex = scratch.rc_vertex;
    rc_vertex.assign(timing.locations.size(), 0);
    for (const auto terminal : timing.terminals) {
      // Every terminal is one of the distinct pin locations the tree was built
      // on.
      const auto &xy = timing.locations[terminal];
      const auto at = std::lower_bound(locations.begin(), locations.end(), xy);
      if (at == locations.end() || *at != xy) {
        throw std::logic_error("timing Steiner terminal off its pin locations");
      }
      rc_vertex[terminal] = location_node[at - locations.begin()];
    }
    for (size_t i = locations.size(); i < timing.locations.size(); ++i) {
      if (coordinates) {
        coordinates->push_back(timing.locations[i]);
      }
      rc_vertex[i] = rc.node_cap_ff.size();
      rc.node_cap_ff.push_back(0);
    }
    for (const auto &[ai, bi] : timing.edges) {
      const auto &a = timing.locations[ai];
      const auto &b = timing.locations[bi];
      add_edge(rc_vertex[ai], rc_vertex[bi],
               std::abs(double(a.first) - b.first),
               std::abs(double(a.second) - b.second));
    }
  }
  if (distinct.size() > 1 && !timing_tree_built) {
    // Work-bounded fallback: FLUTE trees over spatial groups of at most
    // 1000 locations (recursive median bisection), joined by a FLUTE tree over
    // each group's location nearest the driver. A star from the driver would
    // charge every sink its full Manhattan distance (a 1036-sink net timed 6x
    // slower than a Steiner estimate).
    if (approximate) {
      *approximate = true;
    }
    // FLUTE adds junctions of its own here: look them up, or number them in the
    // order they appear.
    std::map<std::pair<int, int>, unsigned> junction;
    for (size_t l = 0; l < distinct.size(); ++l) {
      junction.emplace_hint(junction.end(), distinct[l], location_node[l]);
    }
    auto vertex = [&](std::pair<int, int> xy) {
      auto [it, added] = junction.emplace(xy, rc.node_cap_ff.size());
      if (added) {
        if (coordinates) {
          coordinates->push_back(xy);
        }
        rc.node_cap_ff.push_back(0);
      }
      return it->second;
    };
    const std::vector<std::pair<int, int>> points(distinct.begin(),
                                                  distinct.end());
    std::set<std::pair<unsigned, unsigned>> edges;
    const auto tree = [&](const std::vector<std::pair<int, int>> &group) {
      if (group.size() < 2) {
        return;
      }
      const std::vector<Steiner_location> loc2(group.begin(), group.end());
      const auto topology = steiner_topology(loc2);
      for (const auto &[a_id, b_id] : topology.edges) {
        const auto &[ax, ay] = topology.locations[a_id];
        const auto &[bx, by] = topology.locations[b_id];
        const auto ai = vertex({int(ax), int(ay)});
        const auto bi = vertex({int(bx), int(by)});
        if (edges.emplace(std::min(ai, bi), std::max(ai, bi)).second) {
          add_edge(ai, bi, std::abs(double(ax) - bx),
                   std::abs(double(ay) - by));
        }
      }
    };
    const auto root = positions[driver_index];
    const auto close = [&](const std::pair<int, int> &p) {
      return std::abs(double(p.first) - root.first) +
             std::abs(double(p.second) - root.second);
    };
    // Groups of <= 1000 locations; their representatives form the next level.
    std::vector<std::pair<int, int>> level = points;
    while (level.size() > 1000) {
      std::vector<std::vector<std::pair<int, int>>> groups;
      const auto split = [&](auto &&self,
                             std::vector<std::pair<int, int>> items) -> void {
        if (items.size() <= 1000) {
          groups.push_back(std::move(items));
          return;
        }
        int x0 = items.front().first, x1 = x0, y0 = items.front().second,
            y1 = y0;
        for (const auto &p : items) {
          x0 = std::min(x0, p.first);
          x1 = std::max(x1, p.first);
          y0 = std::min(y0, p.second);
          y1 = std::max(y1, p.second);
        }
        const bool by_x = x1 - x0 >= y1 - y0;
        const auto mid = items.begin() + items.size() / 2;
        std::nth_element(items.begin(), mid, items.end(),
                         [&](const auto &a, const auto &b) {
                           return by_x ? a < b
                                       : std::pair{a.second, a.first} <
                                             std::pair{b.second, b.first};
                         });
        self(self, std::vector<std::pair<int, int>>(items.begin(), mid));
        self(self, std::vector<std::pair<int, int>>(mid, items.end()));
      };
      split(split, level);
      level.clear();
      for (const auto &g : groups) {
        tree(g);
        level.push_back(*std::min_element(
            g.begin(), g.end(),
            [&](const auto &a, const auto &b) { return close(a) < close(b); }));
      }
    }
    tree(level);
  }
  // Coordinate coalescing can make independently built FLUTE trees share
  // several junctions. Their geometric union is connected but need not be a
  // tree: edge deduplication alone leaves cycles, which RC traversal cannot
  // time. Leave an already valid tree's edges and capacitance sums untouched.
  if (!rc.node_cap_ff.empty()) {
    auto &parent = scratch.parent;
    auto &size = scratch.size;
    parent.resize(rc.node_cap_ff.size());
    size.resize(rc.node_cap_ff.size());
    const auto reset = [&] {
      std::iota(parent.begin(), parent.end(), 0);
      std::fill(size.begin(), size.end(), 1);
    };
    const auto root = [&](unsigned n) {
      while (parent[n] != n) {
        parent[n] = parent[parent[n]];
        n = parent[n];
      }
      return n;
    };
    const auto join = [&](unsigned a, unsigned b) {
      a = root(a);
      b = root(b);
      if (a == b) {
        return false;
      }
      if (size[a] < size[b]) {
        std::swap(a, b);
      }
      parent[b] = a;
      size[a] += size[b];
      return true;
    };
    reset();
    bool cyclic = false;
    for (const auto &edge : rc.edges) {
      cyclic |= !join(edge.from, edge.to);
    }
    for (unsigned i = 0; i < rc.node_cap_ff.size(); ++i) {
      if (root(i) != root(0)) {
        throw std::runtime_error("disconnected FLUTE RC graph");
      }
    }
    if (cyclic) {
      reset();
      std::vector<bool> keep(rc.edges.size());
      // Pin-to-junction edges are mandatory leaves, including coincident pins.
      for (size_t i = 0; i < pins.size(); ++i) {
        const auto &edge = rc.edges[i];
        if (!join(edge.from, edge.to)) {
          throw std::logic_error("cyclic FLUTE pin attachments");
        }
        keep[i] = true;
      }
      std::vector<size_t> candidates(rc.edges.size() - pins.size());
      std::iota(candidates.begin(), candidates.end(), pins.size());
      std::stable_sort(
          candidates.begin(), candidates.end(), [&](size_t a, size_t b) {
            return rc.edges[a].resistance_ohm < rc.edges[b].resistance_ohm;
          });
      for (const auto i : candidates) {
        const auto &edge = rc.edges[i];
        keep[i] = join(edge.from, edge.to);
      }
      std::fill(rc.node_cap_ff.begin(), rc.node_cap_ff.end(), 0.0);
      rc.wire_length_um = 0;
      size_t retained = 0;
      for (size_t i = 0; i < rc.edges.size(); ++i) {
        if (keep[i]) {
          rc.wire_length_um += edge_length[i];
          const auto edge = rc.edges[i];
          rc.node_cap_ff[edge.from] += edge_capacitance[i] / 2;
          rc.node_cap_ff[edge.to] += edge_capacitance[i] / 2;
          rc.edges[retained++] = edge;
        }
      }
      rc.edges.resize(retained);
      if (retained + 1 != rc.node_cap_ff.size()) {
        throw std::logic_error(
            "FLUTE spanning tree did not retain every junction");
      }
      if (approximate) {
        *approximate = true;
      }
    }
  }
}
Steiner_net steiner_net(const std::vector<std::pair<double, double>> &pins,
                        size_t driver, const std::array<double, 4> &per_um,
                        double dbu, bool *approximate,
                        std::vector<std::pair<int, int>> *coordinates) {
  Steiner_net rc;
  build_steiner_net(pins, driver, per_um, dbu, approximate, coordinates, rc);
  return rc;
}

void Moving_steiner_net::update_segments(const std::vector<Point> &pins) {
  tree_.wire_length_um = 0;
  std::ranges::fill(tree_.node_cap_ff, 0.);
  for (auto &edge : tree_.edges) {
    const auto [ax, ay] = tracks_[edge.from];
    const auto [bx, by] = tracks_[edge.to];
    const double dx =
        std::abs(std::round(pins[ax].first) - std::round(pins[bx].first));
    const double dy =
        std::abs(std::round(pins[ay].second) - std::round(pins[by].second));
    edge.resistance_ohm =
        std::max(1e-9, (dx * per_um_[0] + dy * per_um_[2]) / dbu_);
    const double half_cap = (dx * per_um_[1] + dy * per_um_[3]) / dbu_ / 2;
    tree_.node_cap_ff[edge.from] += half_cap;
    tree_.node_cap_ff[edge.to] += half_cap;
    tree_.wire_length_um += (dx + dy) / dbu_;
  }
}

// Shortlist reattachments of the most critical sink. Keep the winner only if
// the weighted Elmore delay over all critical sinks falls inside the wirelength
// budget.
void Moving_steiner_net::refine(const std::vector<Point> &pins,
                                std::span<const float> weights,
                                std::span<const float> pin_caps_ff) {
  const auto none = static_cast<size_t>(-1);
  if (weights.empty() || pins.size() > 32 ||
      per_um_ == std::array<double, 4>{}) {
    last_critical_ = none;
    return;
  }
  if (weights.size() != pins.size()) {
    throw std::invalid_argument(
        "one criticality per Steiner terminal required");
  }
  size_t sink = none;
  for (size_t i = 0; i < weights.size(); ++i) {
    if (i != driver_ && weights[i] > 0 &&
        (sink == none || weights[i] > weights[sink])) {
      sink = i;
    }
  }
  if (sink == last_critical_) {
    return;
  }
  last_critical_ = sink;
  if (sink == none) {
    return;
  }
  // Every evaluation overwrites all of these, so one thread's buffers serve
  // every net it refines.
  auto &scratch = detail::thread_scratch<Refine_scratch>();
  auto &solver = scratch.solver;
  auto &edges = scratch.edges;
  auto &caps = scratch.caps;
  edges.resize(tree_.edges.size());
  caps.resize(tree_.node_cap_ff.size());
  auto cost = [&] {
    std::copy(tree_.node_cap_ff.begin(), tree_.node_cap_ff.end(), caps.begin());
    for (size_t i = 0; i < pin_caps_ff.size(); ++i) {
      if (i != driver_) {
        caps[i] += pin_caps_ff[i];
      }
    }
    for (size_t i = 0; i < edges.size(); ++i) {
      const auto &e = tree_.edges[i];
      edges[i] = {e.from, e.to, static_cast<float>(e.resistance_ohm)};
    }
    if (!solver.solve(caps, edges, driver_)) {
      throw std::logic_error("invalid critical-sink tree");
    }
    double delay = 0;
    for (size_t i = 0; i < weights.size(); ++i) {
      delay += std::max(0.f, weights[i]) * solver.delay_ps(i);
    }
    return delay;
  };
  double best = cost();
  auto &attachment =
      tree_.edges[sink].to; // terminal edges are first, in submission order
  auto best_parent = attachment;
  const auto limit = tree_.wire_length_um * 1.1;
  for (unsigned node = pins.size(); node < tracks_.size(); ++node) {
    attachment = node;
    update_segments(pins);
    if (tree_.wire_length_um <= limit) {
      if (const auto delay = cost(); delay < best) {
        best = delay;
        best_parent = node;
      }
    }
  }
  attachment = best_parent;
  // Shift the attachment junction along each adjacent track, keeping the same
  // edges.
  auto best_track = tracks_[attachment];
  for (const auto &edge : tree_.edges) {
    if (edge.from != attachment && edge.to != attachment) {
      continue;
    }
    const auto adjacent =
        tracks_[edge.from == attachment ? edge.to : edge.from];
    for (const auto &trial : {std::pair{adjacent.first, best_track.second},
                              std::pair{best_track.first, adjacent.second}}) {
      tracks_[attachment] = trial;
      update_segments(pins);
      if (tree_.wire_length_um <= limit) {
        if (const auto delay = cost(); delay < best) {
          best = delay;
          best_track = trial;
        }
      }
    }
  }
  tracks_[attachment] = best_track;
  update_segments(pins);
}

const Steiner_net &
Moving_steiner_net::update(const std::vector<Point> &pins, size_t driver,
                           const std::array<double, 4> &per_um, double dbu,
                           std::span<const float> criticality,
                           std::span<const float> pin_caps_ff) {
  if (!pin_caps_ff.empty() && pin_caps_ff.size() != pins.size()) {
    throw std::invalid_argument("one load per Steiner terminal required");
  }
  if (driver >= pins.size() || !(dbu > 0) || !std::isfinite(dbu)) {
    throw std::invalid_argument("invalid moving Steiner tree driver or DBU");
  }
  bool reuse = reference_.size() == pins.size() && driver == driver_ &&
               per_um == per_um_ && dbu == dbu_;
  auto [xmin, ymin] = pins.front();
  auto xmax = xmin, ymax = ymin;
  for (size_t i = 0; i < pins.size(); ++i) {
    const auto [x, y] = pins[i];
    if (!pin_caps_ff.empty() &&
        !(pin_caps_ff[i] >= 0 && std::isfinite(pin_caps_ff[i]))) {
      throw std::invalid_argument(
          "Steiner pin load must be finite and nonnegative");
    }
    if (!std::isfinite(x) || !std::isfinite(y) ||
        std::max(std::abs(x), std::abs(y)) >
            std::numeric_limits<int>::max() / 4.) {
      throw std::invalid_argument("coordinates exceed FLUTE integer range");
    }
    xmin = std::min(xmin, x);
    xmax = std::max(xmax, x);
    ymin = std::min(ymin, y);
    ymax = std::max(ymax, y);
    if (reuse) {
      const auto [bx, by] = reference_[i];
      reuse = std::abs(x - bx) + std::abs(y - by) <= .1 * baseline_box_;
    }
  }
  const double box = xmax - xmin + ymax - ymin;
  if (reuse) {
    if (per_um == std::array<double, 4>{}) {
      return tree_; // ideal star
    }
    update_segments(pins);
    // Estimate the fresh length by scaling the original length with HPWL.
    if (tree_.wire_length_um * baseline_box_ <= 1.15 * baseline_length_ * box) {
      refine(pins, criticality, pin_caps_ff);
      return tree_;
    }
  }
  // Rebuilt trees are made in this thread's spare and swapped in, so a net's
  // old storage serves the next rebuild.
  auto &scratch = detail::thread_scratch<Rebuild_scratch>();
  auto &spare = scratch.spare;
  auto &coordinates = scratch.coordinates;
  auto &terminals = scratch.terminals;
  auto &x_tracks = scratch.x_tracks;
  auto &y_tracks = scratch.y_tracks;
  auto &tracks = scratch.tracks;
  bool approximate = false;
  build_steiner_net(pins, driver, per_um, dbu, &approximate, &coordinates,
                    spare);
  // Each coordinate maps to the first pin on it: (key, pin) pairs sorted, then
  // the first entry of a key.
  terminals.clear();
  x_tracks.clear();
  y_tracks.clear();
  for (unsigned i = 0; i < pins.size(); ++i) {
    terminals.emplace_back(coordinates[i], i);
    x_tracks.emplace_back(coordinates[i].first, i);
    y_tracks.emplace_back(coordinates[i].second, i);
  }
  std::sort(terminals.begin(), terminals.end());
  std::sort(x_tracks.begin(), x_tracks.end());
  std::sort(y_tracks.begin(), y_tracks.end());
  const auto first_pin = [](const auto &sorted, const auto &key) {
    return std::lower_bound(
        sorted.begin(), sorted.end(), key,
        [](const auto &entry, const auto &k) { return entry.first < k; });
  };
  const auto track = [&](const auto &sorted, int key) {
    const auto at = first_pin(sorted, key);
    if (at == sorted.end() || at->first != key) {
      throw std::out_of_range("map::at:  key not found");
    }
    return at->second;
  };
  tracks.clear();
  tracks.reserve(coordinates.size());
  for (unsigned i = 0; i < pins.size(); ++i) {
    tracks.emplace_back(i, i);
  }
  for (size_t i = pins.size(); i < coordinates.size(); ++i) {
    const auto [x, y] = coordinates[i];
    if (const auto at = first_pin(terminals, coordinates[i]);
        at != terminals.end() && at->first == coordinates[i]) {
      tracks.emplace_back(at->second, at->second);
    } else {
      tracks.emplace_back(track(x_tracks, x), track(y_tracks, y));
    }
  }
  reference_ = pins;
  std::swap(tree_, spare);
  tracks_.assign(tracks.begin(), tracks.end());
  baseline_box_ = box;
  baseline_length_ = tree_.wire_length_um;
  driver_ = driver;
  dbu_ = dbu;
  per_um_ = per_um;
  approximate_ = approximate;
  ++builds_;
  last_critical_ = static_cast<size_t>(-1);
  refine(pins, criticality, pin_caps_ff);
  return tree_;
}
} // namespace livehd::placement
