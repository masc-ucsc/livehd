// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <set>
#include <stdexcept>

#include "legroute_internal.hpp"

namespace livehd::placement::lr {
namespace {
// The part of the delay that a bare way over a macro adds which the router counts as length. A net then takes the longer way around when
// it is clearly sooner.
constexpr double kCrossingShare = 0.3;
// A faster tree may end this part further over an electrical limit that the tree it replaces misses as well.
constexpr double kSameLimit = 0.01;
using Edge = std::pair<int, int>;
using Drive = Legroute_options::Buffer_drive;
int edge_id(const Grid& g, int a, int b) { return 2 * std::min(a, b) + int(g.row(a) != g.row(b)); }
double sites_per_area(const Grid& g) { return double(g.dbu) * g.dbu / (double(g.site) * g.row_h); }  // sites per um^2

// A shared spine with a perpendicular spoke for each distinct sink coordinate. Transposing
// the spine changes which sinks share a subtree, including splits far from the original tree.
std::vector<Edge> spine_tree(const Grid& g, std::span<const int> tiles, bool vertical, bool at_source, size_t edge_budget) {
  const auto along = [&](int t) { return vertical ? g.row(t) : g.col(t); };
  const auto across = [&](int t) { return vertical ? g.col(t) : g.row(t); };
  std::vector<int> cross;
  for (int t : tiles) {
    cross.push_back(across(t));
  }
  int spine = cross.front();
  if (!at_source) {
    auto middle = cross.begin() + cross.size() / 2;
    std::nth_element(cross.begin(), middle, cross.end());
    spine = *middle;
  }
  std::map<int, std::pair<int, int>> spokes;
  for (int t : tiles) {
    auto& span = spokes.try_emplace(along(t), spine, spine).first->second;
    span.first = std::min(span.first, across(t));
    span.second = std::max(span.second, across(t));
  }
  size_t count = spokes.rbegin()->first - spokes.begin()->first;
  for (auto [axis, span] : spokes) {
    count += span.second - span.first;
  }
  if (count > edge_budget) {
    return {};
  }
  std::vector<Edge> edges;
  edges.reserve(count);
  const auto tile = [&](int a, int b) { return vertical ? g.tile(b, a) : g.tile(a, b); };
  for (int a = spokes.begin()->first; a < spokes.rbegin()->first; ++a) {
    edges.emplace_back(tile(a, spine), tile(a + 1, spine));
  }
  for (auto [a, span] : spokes) {
    for (int b = span.first; b < span.second; ++b) {
      edges.emplace_back(tile(a, b), tile(a, b + 1));
    }
  }
  return edges;
}

struct Parent {
  int tile, depth;
};
// A tree oriented from its root: its tiles in ascending order, and for each the tile it hangs from (the root hangs
// from itself) and its depth. A tile the root does not reach has no parent, like a tile off the tree.
struct Parents {
  std::vector<int> tiles;
  std::vector<Parent> parent;  // per tile; depth < 0: not reached
  std::vector<uint32_t> up;    // per reached tile: the index of its parent
  // The index of a tile, or tiles.size() when the tree does not have it.
  size_t find(int tile) const {
    const auto at = std::ranges::lower_bound(tiles, tile);
    return at != tiles.end() && *at == tile ? size_t(at - tiles.begin()) : tiles.size();
  }
  // Whether the way from the root to a tile leads through another one.
  bool leads_through(int tile, int over) const {
    size_t i = find(tile);
    while (i < tiles.size() && tiles[i] != over && up[i] != i) {
      i = up[i];
    }
    return i < tiles.size() && tiles[i] == over;
  }
  const Parent& at(int tile) const {
    const size_t i = find(tile);
    if (i == tiles.size() || parent[i].depth < 0) {
      throw std::out_of_range("map::at:  key not found");
    }
    return parent[i];
  }
};
Parents orient(std::span<const Edge> edges, int root) {
  Parents result;
  auto& tiles = result.tiles;
  tiles.reserve(2 * edges.size() + 1);
  tiles.push_back(root);
  for (auto [a, b] : edges) {
    tiles.push_back(a);
    tiles.push_back(b);
  }
  std::ranges::sort(tiles);
  tiles.erase(std::unique(tiles.begin(), tiles.end()), tiles.end());
  const auto id = [&](int t) { return uint32_t(std::ranges::lower_bound(tiles, t) - tiles.begin()); };
  // Each tile's neighbors in edge order, as flat lists reused across calls.
  struct Scratch {
    std::vector<uint32_t> offsets, adjacent, order;
  };
  auto& scratch = placement::detail::thread_scratch<Scratch>();
  auto& offsets = scratch.offsets;
  auto& adjacent = scratch.adjacent;
  auto& order = scratch.order;
  offsets.assign(tiles.size() + 1, 0);
  for (auto [a, b] : edges) {
    ++offsets[id(a) + 1];
    ++offsets[id(b) + 1];
  }
  for (size_t i = 0; i < tiles.size(); ++i) {
    offsets[i + 1] += offsets[i];
  }
  adjacent.resize(offsets.back());
  for (auto [a, b] : edges) {
    const auto ia = id(a), ib = id(b);
    adjacent[offsets[ia]++] = ib;
    adjacent[offsets[ib]++] = ia;
  }
  for (size_t i = tiles.size(); i > 0; --i) {
    offsets[i] = offsets[i - 1];
  }
  offsets[0] = 0;
  result.parent.assign(tiles.size(), {-1, -1});
  result.up.assign(tiles.size(), 0);
  const uint32_t top = id(root);
  result.parent[top] = {root, 0};
  result.up[top] = top;
  order.assign(1, top);
  for (size_t i = 0; i < order.size(); ++i) {
    const uint32_t t = order[i];
    for (uint32_t k = offsets[t]; k < offsets[t + 1]; ++k) {
      if (const uint32_t u = adjacent[k]; result.parent[u].depth < 0) {
        result.parent[u] = {tiles[t], result.parent[t].depth + 1};
        result.up[u] = t;
        order.push_back(u);
      }
    }
  }
  return result;
}

struct Segment {
  std::vector<int> edges;
  std::vector<double> wire_ps;
  double load_ff = 0;
  double longest_ps = 0;

  // A legal transition at the driver can still miss at a distant receiver.
  // Use the same RC step and detour allowance as source_carries, with the
  // Elmore delay of this segment instead of the resistance of the whole net.
  double excess(double max_ff, double max_ps, double ohm) const {
    double ratio = max_ff > 0 ? load_ff / max_ff : 0.;
    if (max_ps > 0) {
      ratio = std::max(ratio, 2.2 * std::hypot(ohm * load_ff * 1e-3, longest_ps) / (.75 * max_ps));
    }
    return std::max(0., ratio - 1.);
  }
};
// Each edge shared by sinks contributes one wire capacitance and one track to this driven segment.
// The Elmore contribution of an edge includes all downstream pins and half of its own wire cap.
Segment segment(const Grid& g, const Parents& parent, const Global_net& net, const gcell::Buffer_topology& tree, int root, const std::vector<int>& loads,
                const std::vector<double>& sink_ff, const std::vector<double>& child_ff, const Drive& drive, bool source) {
  struct Node {
    double downstream = 0, delay = 0;
    bool present = false;
  };
  // Nodes by tile index in the oriented tree; a root off that tree takes the extra last slot.
  const size_t count = parent.tiles.size();
  const auto slot = [&](int tile) {
    const size_t i = parent.find(tile);
    if (i == count && tile != root) {
      throw std::out_of_range("map::at:  key not found");  // a load off the tree has no way up to the root
    }
    return i;
  };
  struct Scratch {
    std::vector<Node> nodes;  // clear, except those of the last call: `order` and its root
    std::vector<uint32_t> order;
    std::vector<std::pair<size_t, double>> ends;
    size_t root = 0;
  };
  auto& scratch = placement::detail::thread_scratch<Scratch>();
  auto& nodes = scratch.nodes;
  auto& order = scratch.order;
  auto& ends = scratch.ends;
  if (scratch.root < nodes.size()) {
    nodes[scratch.root] = {};
  }
  for (const uint32_t i : order) {
    nodes[i] = {};
  }
  order.clear();
  nodes.resize(std::max(nodes.size(), count + 1));
  const size_t root_slot = scratch.root = slot(root);
  nodes[root_slot].present = true;
  ends.clear();
  ends.reserve(loads.size());
  for (int load : loads) {
    const int tile = load < 0 ? tree.branches.at(-1 - load).tile : net.pin_tile.at(1 + load);
    const double cap = load < 0 ? child_ff.at(-1 - load) : sink_ff.at(load);
    double stub = 0;
    if (load >= 0) {
      const auto [x, y] = net.pin_xy.at(1 + load);
      stub = std::abs(x - g.cx(g.col(tile))) + std::abs(y - g.cy(g.row(tile)));
    }
    const size_t at = slot(tile);
    for (size_t i = at; !nodes[i].present;) {
      nodes[i].present = true;
      order.push_back(uint32_t(i));
      if (parent.parent[i].depth < 0) {
        throw std::out_of_range("map::at:  key not found");  // an unreached tile has no way up to the root
      }
      i = parent.up[i];
    }
    nodes[at].downstream += cap + stub * drive.wire_cap_ff_dbu;
    ends.emplace_back(at, stub * drive.wire_ohm_dbu * (cap + 0.5 * stub * drive.wire_cap_ff_dbu) * 1e-3);
  }
  std::ranges::sort(order, {}, [&](uint32_t i) { return std::pair{-parent.parent[i].depth, i}; });
  Segment out;
  out.edges.reserve(order.size());
  for (const uint32_t i : order) {
    const int t = parent.tiles[i];
    const uint32_t up = parent.up[i];
    const int p = parent.tiles[up];
    const double length = g.row(p) == g.row(t) ? g.tile_w : g.tile_h;
    const double cap = length * drive.wire_cap_ff_dbu;
    nodes[up].downstream += nodes[i].downstream + cap;
    nodes[i].delay = length * drive.wire_ohm_dbu * (nodes[i].downstream + 0.5 * cap) * 1e-3;
    out.edges.push_back(edge_id(g, t, p));
  }
  out.load_ff = nodes[root_slot].downstream;
  if (source) {
    const auto [x, y] = net.pin_xy.front();
    const double stub = std::abs(x - g.cx(g.col(root))) + std::abs(y - g.cy(g.row(root)));
    nodes[root_slot].delay = stub * drive.wire_ohm_dbu * (out.load_ff + 0.5 * stub * drive.wire_cap_ff_dbu) * 1e-3;
    out.load_ff += stub * drive.wire_cap_ff_dbu;
  }
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    nodes[*it].delay += nodes[parent.up[*it]].delay;
  }
  out.wire_ps.reserve(ends.size());
  for (auto [i, stub] : ends) {
    out.wire_ps.push_back(nodes[i].delay + stub);
    out.longest_ps = std::max(out.longest_ps, out.wire_ps.back());
  }
  return out;
}

// A stage of an earlier plan can stand beside the way from the source to its loads. Its wires then start at the stage. Empty: it does not.
std::optional<Parents> own_way(const Parents& parents, std::span<const Edge> edges, const Global_net& net, const gcell::Buffer_topology& tree,
                               const gcell::Buffer_branch& stage) {
  const auto behind = [&](int load) { return parents.leads_through(load < 0 ? tree.branches.at(-1 - load).tile : net.pin_tile.at(1 + load), stage.tile); };
  return std::ranges::all_of(stage.loads, behind) ? std::nullopt : std::optional{orient(edges, stage.tile)};
}

// How far a stage is over the limits of its cell.
double over_limits(const Drive::Strength& s, const Segment& stage, size_t loads) {
  return std::max(0., double(loads) / s.fanout - 1.) + stage.excess(s.max_cap_ff, s.max_transition_ps, s.resistance_ohm);
}

// When the signal reaches each sink. `delays` and `segments` are those of the stages, then of the source.
std::vector<double> arrivals(const gcell::Buffer_topology& tree, std::vector<double> delays, std::span<const Segment> segments, size_t sinks) {
  std::vector<double> at(sinks);
  for (size_t n = segments.size(); n-- > 0;) {  // the loads of a stage are sinks and earlier stages
    const auto& loads = n == tree.branches.size() ? tree.root : tree.branches[n].loads;
    for (size_t j = 0; j < loads.size(); ++j) {
      const double arrival = delays[n] + segments[n].wire_ps[j];
      if (const int id = loads[j]; id < 0) {
        delays[-1 - id] += arrival;
      } else {
        at[id] = arrival;
      }
    }
  }
  return at;
}

bool in_time(std::span<const double> at_ps, std::span<const double> latest_ps) {
  return std::ranges::equal(at_ps, latest_ps, [](double at, double latest) { return at <= latest + 1e-9; });
}

// Gives each stage of a planned tree the smallest strength with which every sink still arrives by `latest`, no stage further over its limits
// than now. The wires stay: a strength changes the delay of its own stage, and the load of the stage that drives it. False: nothing to give.
bool shrink_stages(const Grid& g, const Global_net& net, std::span<const Edge> edges, const Drive& drive, const std::vector<double>& sink_ff, double source_ohm,
                   std::span<const double> latest, gcell::Timed_tree& tree) {
  const auto& stages = tree.topology.branches;
  const size_t source = stages.size();
  const int root = net.pin_tile.front();
  const auto parents = orient(edges, root);
  std::vector<std::optional<Parents>> ways(source);
  std::vector<double> input_ff(source), delays(source + 1);
  std::vector<size_t> driver(source, source);
  std::vector<Segment> segments(source + 1);
  const auto wire = [&](size_t n) {
    segments[n] = n == source ? segment(g, parents, net, tree.topology, root, tree.topology.root, sink_ff, input_ff, drive, true)
                              : segment(g, ways[n] ? *ways[n] : parents, net, tree.topology, stages[n].tile, stages[n].loads, sink_ff, input_ff, drive, false);
  };
  const auto time = [&](size_t n) {
    const auto* s = n == source ? nullptr : &drive.strengths[size_t(tree.strengths[n])];
    delays[n] = s ? s->intrinsic_ps + s->resistance_ohm * segments[n].load_ff * 1e-3 : source_ohm * segments[n].load_ff * 1e-3;
  };
  const auto over = [&](size_t n) {
    return n == source ? segments[n].excess(net.source_max_ff, net.source_max_ps, source_ohm)
                       : over_limits(drive.strengths[size_t(tree.strengths[n])], segments[n], stages[n].loads.size());
  };
  for (size_t n = 0; n <= source; ++n) {
    if (n < source) {
      ways[n] = own_way(parents, edges, net, tree.topology, stages[n]);
      input_ff[n] = drive.strengths[size_t(tree.strengths[n])].input_ff;
    }
    for (const int id : n == source ? tree.topology.root : stages[n].loads) {
      if (id < 0) {
        driver[-1 - id] = n;
      }
    }
    wire(n);
    time(n);
  }
  std::vector<int> by_area(drive.strengths.size());
  std::iota(by_area.begin(), by_area.end(), 0);
  std::ranges::stable_sort(by_area, std::ranges::greater{}, [&](int s) { return drive.strengths[size_t(s)].area; });
  bool given = false;
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t n = 0; n < source; ++n) {
      const int was = tree.strengths[n];
      const auto smaller = std::ranges::find_if(by_area, [&](int s) { return drive.strengths[size_t(s)].area < drive.strengths[size_t(was)].area - 1e-9; });
      if (smaller == by_area.end()) {
        continue;
      }
      const size_t up = driver[n];
      const double limit = over(n) + over(up);
      const auto try_strength = [&](int s) {
        tree.strengths[n] = s;
        input_ff[n] = drive.strengths[size_t(s)].input_ff;
        time(n);
        wire(up);
        time(up);
      };
      try_strength(*smaller);
      if (over(n) + over(up) > limit + 1e-9 || !in_time(arrivals(tree.topology, delays, segments, sink_ff.size()), latest)) {
        try_strength(was);
        continue;
      }
      given = changed = true;
    }
  }
  return given;
}

// Reserve minimum stages first so that sizing an early stage cannot consume a later fork's only site.
struct Fork_room {
  const Grid& g;
  const Buffer_resources& room;
  double sites_per_area;
  std::map<int, double> windows;
  std::map<int, unsigned> pins;
  size_t stages = 0;

  void visit_windows(int tile, auto&& visit) const {
    // Before the density-window retry a displaced fork can spend only its own tile's spare sites.
    if (room.window_sites.empty()) {
      visit(tile);
      return;
    }
    for (int r = std::max(0, g.row(tile) - 2); r <= std::min(g.rows - 1, g.row(tile) + 2); ++r) {
      for (int c = std::max(0, g.col(tile) - 2); c <= std::min(g.cols - 1, g.col(tile) + 2); ++c) {
        visit(g.tile(c, r));
      }
    }
  }
  double area_left(int tile) const {
    double available = INFINITY;
    visit_windows(tile, [&](int w) {
      auto used = windows.find(w);
      const auto& sites = room.window_sites.empty() ? room.free_sites : room.window_sites;
      available = std::min(available, sites[w] - (used == windows.end() ? 0. : used->second));
    });
    return available / sites_per_area;
  }
  void charge(int tile, double area) {
    visit_windows(tile, [&](int w) { windows[w] += area * sites_per_area; });
  }
  bool has_pins(int tile) const {
    const auto used = pins.find(tile);
    return g.buffer_site(tile) && g.repeater_room(tile) > 0 && (used == pins.end() ? 0 : used->second) + 2 <= room.free_pins[tile];
  }
  bool reserve(int tile, double area) {
    if (!has_pins(tile) || area > area_left(tile) + 1e-9) {
      return false;
    }
    pins[tile] += 2;
    charge(tile, area);
    ++stages;
    return true;
  }
};

// A full source tile can leave the root over its cap even though two or more loads share a
// guide out of it. Look up to four edges down that guide. Group only descendants of the new
// stage so neither the source nor its branches need a detour. The normal fit prices every edge.
bool relieve_root(gcell::Buffer_topology& tree, const Global_net& net, const Parents& parents, unsigned cap, const std::function<bool(int)>& reserve) {
  for (int depth = 1; depth <= 4 && tree.root.size() > cap; ++depth) {
    std::map<int, std::vector<int>> groups;
    std::vector<int> kept;
    for (int load : tree.root) {
      const int tile = load < 0 ? tree.branches.at(-1 - load).tile : net.pin_tile.at(1 + load);
      auto i = parents.find(tile);
      while (parents.parent.at(i).depth > depth) {
        i = parents.up[i];
      }
      if (parents.parent[i].depth == depth) {
        groups[parents.tiles[i]].push_back(load);
      } else {
        kept.push_back(load);
      }
    }
    auto count = tree.root.size();
    for (const auto& [tile, loads] : groups) {
      size_t first = 0;
      while (count > cap && loads.size() - first >= 2 && reserve(tile)) {
        const size_t n = std::min<size_t>(cap, loads.size() - first);
        tree.branches.push_back({tile, {loads.begin() + first, loads.begin() + first + n}});
        kept.push_back(-int(tree.branches.size()));
        first += n;
        count -= n - 1;
      }
      kept.insert(kept.end(), loads.begin() + first, loads.end());
    }
    tree.root = std::move(kept);
  }
  return tree.root.size() <= cap;
}

// The remaining loads need not share a guide out of the source. Try a nearby fork even if its
// output must double back. Extend the guide only by spurs (no cycles), so reorienting it from
// each new fork prices its own return wire and the source still pays for the outgoing wire.
bool spill_root(const Grid& g, const Buffer_resources& room, int root, unsigned cap, const std::function<bool(int)>& reserve, gcell::Buffer_topology& tree,
                const Parents& guide, std::vector<Edge>& edges) {
  struct Step {
    int tile, depth;
  };
  std::vector<Step> queue{
      {root, 0}
  };
  std::set<int> visited{root};
  for (size_t i = 0; i < queue.size(); ++i) {
    const auto [tile, depth] = queue[i];
    if (depth == 8) {
      break;
    }
    for (auto [c, r] : {
             Edge{g.col(tile) - 1,     g.row(tile)},
             Edge{g.col(tile) + 1,     g.row(tile)},
             Edge{    g.col(tile), g.row(tile) - 1},
             Edge{    g.col(tile), g.row(tile) + 1}
    }) {
      if (c < 0 || r < 0 || c >= g.cols || r >= g.rows) {
        continue;
      }
      const int t = g.tile(c, r), e = edge_id(g, tile, t);
      const auto slot = guide.find(t);
      const bool on_guide = slot < guide.tiles.size();
      if ((on_guide && guide.parent[slot].tile != tile) || room.edge_use[e] + 2 > room.edge_limit[e] || !visited.insert(t).second) {
        continue;
      }
      queue.push_back({t, depth + 1});
      if (!on_guide) {
        edges.emplace_back(tile, t);
      }
      while (reserve(t)) {
        const auto end = tree.root.begin() + std::min<size_t>(tree.root.size(), cap);
        tree.branches.push_back({
            t, {tree.root.begin(), end}
        });
        tree.root.erase(tree.root.begin(), end);
        tree.root.push_back(-int(tree.branches.size()));
        if (tree.root.size() <= cap) {
          return true;
        }
      }
    }
  }
  return false;
}

std::optional<Buffer_fit> fit(const Grid& g, const Global_net& net, std::span<const Edge> edges, const Drive& drive, const std::vector<double>& sink_ff,
                              double source_ohm, double base_area, size_t remaining, double area_budget, const Buffer_resources& room, bool regroup = false,
                              std::span<const char> direct = {}, const gcell::Timed_tree* timed = nullptr) {
  Buffer_fit out;
  std::optional<Fork_room> forks;
  std::function<bool(int)> reserve, site;
  if (!regroup && !g.blocked_buffer_centers.empty()) {
    reserve = site = [&](int t) { return g.buffer_site(t); };
  }
  if (regroup) {
    forks.emplace(g, room, sites_per_area(g));
    reserve = [&](int t) { return forks->stages < remaining && (forks->stages + 1) * base_area <= area_budget + 1e-9 && forks->reserve(t, base_area); };
    site = [&](int t) { return forks->has_pins(t) && base_area <= forks->area_left(t) + 1e-9; };
  }
  // A timed tree comes with its stages and their drive strengths chosen together: it is only priced here.
  out.topology
      = timed ? timed->topology : gcell::cut_buffer_tree(edges, net.pin_tile, drive.fanout, drive.reach_dbu, g.cols, g.tile_w, g.tile_h, reserve, direct, site);
  auto& tree = out.topology;
  if (tree.branches.size() > remaining || base_area * tree.branches.size() > area_budget + 1e-9) {
    return {};
  }
  const int root = net.pin_tile.front();
  auto parents = orient(edges, root);
  std::vector<Edge> extended;
  size_t reroot_from = std::numeric_limits<size_t>::max();
  const bool bare = timed && tree.branches.empty();  // the source alone
  if (bare) {
    out.electrical_excess = std::max(0., double(tree.root.size()) / drive.fanout - 1.);  // more than the limit is no match for a legal tree
  } else if (tree.root.size() > drive.fanout) {
    if (!regroup) {
      return {};
    }
    if (!relieve_root(tree, net, parents, drive.fanout, reserve)) {
      reroot_from = tree.branches.size();
      extended.assign(edges.begin(), edges.end());
      if (!spill_root(g, room, root, drive.fanout, reserve, tree, parents, extended)) {
        return {};
      }
      parents = orient(extended, root);
    }
  }
  const auto base = std::ranges::find(drive.strengths, drive.master, &Drive::Strength::master);
  const double default_ff = base == drive.strengths.end() ? 0 : base->input_ff;
  const double default_r = base == drive.strengths.end() ? 0 : base->resistance_ohm;
  std::vector<double> child_ff;
  std::vector<Segment> segments;
  std::vector<double> delays;
  std::vector<bool> at_source(tree.branches.size());
  for (int id : tree.root) {
    if (id < 0) {
      at_source[-1 - id] = true;
    }
  }
  const auto select = [&](const Segment& stage, size_t fanout, double upstream, double available) {
    const Drive::Strength* best = nullptr;
    std::pair<double, double> score{INFINITY, INFINITY};
    for (const auto& s : drive.strengths) {
      if (s.area > available + 1e-9) {
        continue;
      }
      const double excess = over_limits(s, stage, fanout);
      const double delay = s.intrinsic_ps + (s.resistance_ohm * stage.load_ff + upstream * s.input_ff) * 1e-3;
      if (std::pair{excess, delay} < score) {
        best = &s;
        score = {excess, delay};
      }
    }
    return best;
  };
  const auto add = [&](int tile, const Drive::Strength* s, Segment stage, size_t loads) {
    const double area = s ? s->area : base_area;
    out.sites[tile] += area * g.dbu * g.dbu / (double(g.site) * g.row_h);
    out.pins[tile] += 2;
    out.area += area;
    child_ff.push_back(s ? s->input_ff : default_ff);
    out.masters.push_back(s ? s->master : drive.master);
    delays.push_back(s ? s->intrinsic_ps + s->resistance_ohm * stage.load_ff * 1e-3 : 0.);
    if (s) {
      out.electrical_excess += over_limits(*s, stage, loads);
    }
    segments.push_back(std::move(stage));
  };
  for (const auto& b : tree.branches) {
    if (b.loads.size() > drive.fanout) {
      return {};
    }
    std::optional<Parents> local;
    if (out.masters.size() >= reroot_from) {
      local = orient(extended, b.tile);
    } else if (timed) {
      local = own_way(parents, edges, net, tree, b);
    }
    auto stage = segment(g, local ? *local : parents, net, tree, b.tile, b.loads, sink_ff, child_ff, drive, false);
    const double reserved = (tree.branches.size() - out.masters.size() - 1) * base_area;
    double limit = area_budget - out.area - reserved;
    if (forks) {
      limit = std::min(limit, base_area + forks->area_left(b.tile));
    }
    const auto* s = select(stage, b.loads.size(), at_source[out.masters.size()] ? source_ohm : default_r, limit);
    if (timed) {
      if (const auto& planned = drive.strengths.at(timed->strengths.at(out.masters.size())); planned.area <= limit + 1e-9) {
        s = &planned;
      }
    }
    if (forks && s) {
      forks->charge(b.tile, s->area - base_area);
    }
    add(b.tile, s, std::move(stage), b.loads.size());
  }
  auto first = segment(g, parents, net, tree, root, tree.root, sink_ff, child_ff, drive, true);
  // The direct loads of the root (critical sinks and their own repeaters) stay on the source: only the rest is isolated.
  std::vector<int> kept, shielded;
  if (!direct.empty()) {
    std::vector<char> direct_branch(tree.branches.size());
    for (size_t b = 0; b < tree.branches.size(); ++b) {  // a branch only refers to earlier branches
      direct_branch[b] = std::ranges::all_of(tree.branches[b].loads, [&](int id) { return id < 0 ? direct_branch[-1 - id] != 0 : direct[id] != 0; });
    }
    for (int id : tree.root) {
      ((id < 0 ? direct_branch[-1 - id] != 0 : direct[id] != 0) ? kept : shielded).push_back(id);
    }
  }
  const auto& isolate = kept.empty() ? tree.root : shielded;
  if (!timed && out.masters.size() < remaining && source_ohm > 0 && !isolate.empty() && g.buffer_site(root)) {
    auto isolated = segment(g, parents, net, tree, root, isolate, sink_ff, child_ff, drive, false);
    double limit = area_budget - out.area;
    if (forks) {
      limit = forks->has_pins(root) ? std::min(limit, forks->area_left(root)) : 0.;
    }
    const auto* s = select(isolated, isolate.size(), source_ohm, limit);
    const double least_ps = drive.timed_trees && drive.critical_sinks && net.crit > 0 ? drive.timed_buffer_cost * drive.path_ps : 0;
    if (s && isolate.size() <= drive.fanout && s->isolates(source_ohm, isolated.load_ff, isolate.size(), least_ps)) {
      auto wrapped = isolate;
      tree.branches.push_back({root, std::move(wrapped)});
      tree.root = kept;
      tree.root.push_back(-int(tree.branches.size()));
      add(root, s, std::move(isolated), tree.branches.back().loads.size());
      first = segment(g, parents, net, tree, root, tree.root, sink_ff, child_ff, drive, true);
    }
  }
  out.electrical_excess += first.excess(net.source_max_ff, net.source_max_ps, source_ohm);
  delays.push_back(source_ohm * first.load_ff * 1e-3);
  segments.push_back(std::move(first));
  out.arrival_ps = arrivals(tree, std::move(delays), segments, sink_ff.size());
  // Keep the actual per-segment RC for virtual STA. The driver delay in
  // arrival_ps is a planning estimate. STA will look it up at its own slew.
  const size_t branches = tree.branches.size();
  if (branches) {
    out.segments.load_ff.reserve(segments.size());
    out.segments.wire_ps.resize(branches + sink_ff.size());
    out.segments.parent.resize(branches + sink_ff.size());
    for (size_t i = 0; i < segments.size(); ++i) {
      const auto& loads = i == branches ? tree.root : tree.branches[i].loads;
      out.segments.load_ff.push_back(segments[i].load_ff);
      for (size_t j = 0; j < loads.size(); ++j) {
        const auto index = loads[j] < 0 ? size_t(-1 - loads[j]) : branches + loads[j];
        out.segments.wire_ps[index] = segments[i].wire_ps[j];
        out.segments.parent[index] = i;
      }
    }
  }
  for (auto& s : segments) {
    for (int e : s.edges) {
      ++out.tracks[e];
    }
    out.stage_edges.push_back(std::move(s.edges));
  }
  for (auto [e, tracks] : out.tracks) {
    const int cap = room.edge_limit[e], used = room.edge_use[e];
    if (!cap || (!extended.empty() && used + tracks > cap)) {
      return {};
    }
    out.excess += std::max(0, used + tracks - cap) - std::max(0, used - cap);
    out.tight_resources += used + tracks >= cap;
    out.pressure += tracks * (1. + double(used + tracks) / cap);
  }
  const double unit = g.tile_w * double(g.tile_h) / (g.site * double(g.row_h));
  const double buffer_sites = base_area * g.dbu * g.dbu / (double(g.site) * g.row_h);
  for (auto [t, sites] : out.sites) {
    out.capacity_fit &= g.buffer_site(t);
    if (!room.window_sites.empty()) {
      out.capacity_fit &= g.repeater_room(t) > 0 && out.pins[t] <= room.free_pins[t];
      for (int r = std::max(0, g.row(t) - 2); r <= std::min(g.rows - 1, g.row(t) + 2); ++r) {
        for (int c = std::max(0, g.col(t) - 2); c <= std::min(g.cols - 1, g.col(t) + 2); ++c) {
          const int window = g.tile(c, r);
          const double total = (out.window_charge[window] += sites);
          out.capacity_fit &= total <= room.window_sites[window] + 1e-6;
        }
      }
    }

    out.crowding += (std::max(0., sites - room.free_sites[t]) - std::max(0., -room.free_sites[t])) / std::max(1., unit);
    out.crowding += (std::max(0., out.pins[t] - room.free_pins[t]) - std::max(0., -room.free_pins[t])) / std::max(1., unit);
    out.tight_resources += room.free_sites[t] - sites + 1e-6 < buffer_sites;
    out.tight_resources += room.free_pins[t] - out.pins[t] < 2;
    const double site_share = sites / std::max(1., room.free_sites[t]);
    const double pin_share = out.pins[t] / std::max(1., room.free_pins[t]);
    out.pressure += site_share + pin_share;
    out.peak_share = std::max({out.peak_share, site_share, pin_share});
  }
  return out;
}
bool within_sink_budget(std::span<const double> candidate, std::span<const double> reference, double margin_ps) {
  if (candidate.size() != reference.size()) {
    return false;
  }
  for (size_t i = 0; i < candidate.size(); ++i) {
    const double limit = reference[i] + std::min(std::max(0., margin_ps), 0.05 * reference[i]);
    if (!(candidate[i] <= limit + 1e-9)) {
      return false;
    }
  }
  return true;
}
// Each sink's electrically immediate driver. Pairwise membership distinguishes
// a new sink partition from the same buffer groups on a different physical tree.
struct Sink_parent {
  size_t stage;
  int tile;
};
std::vector<Sink_parent> sink_parents(const gcell::Buffer_topology& tree, const Global_net& net) {
  std::vector<Sink_parent> result(net.pin_tile.size() - 1, {tree.branches.size(), net.pin_tile.front()});
  for (size_t i = 0; i < tree.branches.size(); ++i) {
    for (int id : tree.branches[i].loads) {
      if (id >= 0) {
        result[id] = {i, tree.branches[i].tile};
      }
    }
  }
  return result;
}
void describe_split(Buffer_fit& chosen, const std::vector<Sink_parent>& before, const std::vector<double>& delays, const Global_net& net, const Grid& g) {
  const auto after = sink_parents(chosen.topology, net);
  std::map<size_t, size_t> forward, backward;
  for (size_t i = 0; i < before.size(); ++i) {
    const auto old = before[i], now = after[i];
    if (forward.try_emplace(old.stage, now.stage).first->second != now.stage || backward.try_emplace(now.stage, old.stage).first->second != old.stage) {
      chosen.regrouped = true;
    }
    const int distance = std::abs(g.row(old.tile) - g.row(now.tile)) + std::abs(g.col(old.tile) - g.col(now.tile));
    if (distance > chosen.farthest_split_tiles) {
      chosen.farthest_split_tiles = distance;
      chosen.old_parent_tile = old.tile;
      chosen.new_parent_tile = now.tile;
      chosen.moved_sink = i;
    }
    chosen.max_added_ps = std::max(chosen.max_added_ps, chosen.arrival_ps[i] - delays[i]);
  }
}
// The slack-driven tree of a net on its routed tree, from the same cell and wire models that price a tree here. No stage
// goes to a tile in `full`.
std::optional<gcell::Timed_tree> timed_tree(const Grid& g, const Global_net& net, std::span<const Edge> edges, const Drive& drive,
                                            const std::vector<double>& sink_ff, std::span<const double> sink_slack_ps, double source_ohm,
                                            const Buffer_resources& room, const std::set<int>& full) {
  constexpr size_t most_sinks = 1024;  // the search keeps a list per tile and sink: larger nets keep the counted tree
  if (drive.strengths.empty() || sink_ff.size() > most_sinks || net.pin_xy.size() != net.pin_tile.size()) {
    return {};
  }
  const auto stub = [&](size_t pin) {
    const auto [x, y] = net.pin_xy[pin];
    const int tile = net.pin_tile[pin];
    return double(std::abs(x - g.cx(g.col(tile))) + std::abs(y - g.cy(g.row(tile))));
  };
  std::vector<gcell::Timed_sink> sinks;
  sinks.reserve(sink_ff.size());
  for (size_t i = 0; i < sink_ff.size(); ++i) {
    sinks.push_back({sink_ff[i], sink_slack_ps[i], stub(1 + i)});
  }
  std::vector<gcell::Timed_strength> strengths;
  strengths.reserve(drive.strengths.size());
  for (const auto& s : drive.strengths) {
    strengths.push_back({s.input_ff, s.intrinsic_ps, s.resistance_ohm, s.max_cap_ff, s.fanout});
  }
  // Without the verdict's density windows a tree is not held to the placement's room (see fit()). With them a stage needs
  // room for the smallest buffer at least.
  const Fork_room forks{g, room, sites_per_area(g)};
  const double least = std::ranges::min(drive.strengths, {}, &Drive::Strength::area).area;
  const auto site
      = [&](int t) { return room.window_sites.empty() ? g.buffer_site(t) : !full.contains(t) && forks.has_pins(t) && least <= forks.area_left(t) + 1e-9; };
  return gcell::timed_buffer_tree(edges, net.pin_tile, sinks, strengths, source_ohm, drive.fanout, stub(0), {drive.wire_ohm_dbu, drive.wire_cap_ff_dbu}, g.cols,
                                  g.tile_w, g.tile_h, drive.timed_buffer_cost * drive.path_ps, site);
}

// Adds the tiles whose stage finds no room once the stages between it and the source have theirs. False: all have it.
bool close_full_tiles(const Grid& g, const Drive& drive, const gcell::Timed_tree& tree, const Buffer_resources& room, std::set<int>& full) {
  Fork_room forks{g, room, sites_per_area(g)};
  bool closed = false;
  for (size_t i = tree.topology.branches.size(); i-- > 0;) {
    const int tile = tree.topology.branches[i].tile;
    if (!forks.reserve(tile, drive.strengths.at(tree.strengths.at(i)).area)) {
      closed |= full.insert(tile).second;
    }
  }
  return closed;
}

// The tree that a net has in an earlier plan, when all its stages stand on the way that the net has now.
std::optional<gcell::Timed_tree> on_way(const gcell::Buffer_assignment& planned, const Global_net& net, std::span<const Edge> edges, const Drive& drive) {
  const auto& branches = planned.topology.branches;
  if (planned.masters.size() != branches.size() || planned.sinks.size() + 1 != net.pin_tile.size()) {
    return {};
  }
  std::set<int> tiles{net.pin_tile.front()};
  for (auto [a, b] : edges) {
    tiles.insert({a, b});
  }
  gcell::Timed_tree tree{.topology = planned.topology};
  for (size_t i = 0; i < branches.size(); ++i) {
    const auto strength = std::ranges::find(drive.strengths, planned.masters[i], &Drive::Strength::master);
    if (strength == drive.strengths.end() || !tiles.contains(branches[i].tile)) {
      return {};
    }
    tree.strengths.push_back(int(strength - drive.strengths.begin()));
  }
  return tree;
}

// Every sink's delay when the source drives the net alone.
std::vector<double> unbuffered_delays(const Grid& g, const Global_net& net, std::span<const Edge> edges, const Drive& drive, const std::vector<double>& sink_ff,
                                      double source_ohm) {
  gcell::Buffer_topology bare;
  bare.root.resize(sink_ff.size());
  std::iota(bare.root.begin(), bare.root.end(), 0);
  const int root = net.pin_tile.front();
  auto whole = segment(g, orient(edges, root), net, bare, root, bare.root, sink_ff, {}, drive, true);
  for (double& delay : whole.wire_ps) {
    delay += source_ohm * whole.load_ff * 1e-3;
  }
  return std::move(whole.wire_ps);
}
}  // namespace

double unbuffered_slack(const Grid& g, const Global_net& net, const Global_tree& tree, const Drive& drive, const std::vector<double>& sink_ff,
                        std::span<const double> sink_slack_ps, double source_ohm) {
  const auto delays = unbuffered_delays(g, net, tree.edges, drive, sink_ff, source_ohm);
  double slack = INFINITY;
  for (size_t i = 0; i < delays.size(); ++i) {
    slack = std::min(slack, sink_slack_ps[i] - delays[i]);
  }
  return slack;
}

std::optional<Buffer_fit> choose_buffer_tree(const Grid& g, const Global_net& net, const Global_tree& original, const Drive& drive,
                                             const std::vector<double>& sink_ff, double source_ohm, double base_area, size_t remaining, double area_budget,
                                             Buffer_resources& room, std::span<const double> sink_slack_ps, const Standing_tree& standing) {
  room.refusal = nullptr;
  for (auto [a, b] : original.edges) {
    --room.edge_use[edge_id(g, a, b)];
  }
  const auto stay_bare = [&](const char* why) -> std::optional<Buffer_fit> {
    room.refusal = why;
    for (auto [a, b] : original.edges) {
      ++room.edge_use[edge_id(g, a, b)];
    }
    return {};
  };
  const auto book = [&](Buffer_fit& chosen) -> std::optional<Buffer_fit> {
    for (auto [e, n] : chosen.tracks) {
      room.edge_use[e] += n;
    }
    for (auto [window, sites] : chosen.window_charge) {
      room.window_sites[window] -= sites;
    }
    for (auto [t, sites] : chosen.sites) {
      room.free_sites[t] -= sites;
      room.free_pins[t] -= chosen.pins[t];
    }
    return std::move(chosen);
  };
  // A tree whose stages are given is only priced.
  const auto price = [&](const gcell::Timed_tree& tree) {
    return fit(g, net, original.edges, drive, sink_ff, source_ohm, base_area, remaining, area_budget, room, false, {}, &tree);
  };
  const auto source_alone = [&] {
    gcell::Timed_tree tree;
    tree.topology.root.resize(sink_ff.size());
    std::iota(tree.topology.root.begin(), tree.topology.root.end(), 0);
    return price(tree);
  };
  const auto worst = [&](const Buffer_fit& f) {  // the modeled worst slack of the net
    double slack = INFINITY;
    for (size_t i = 0; i < f.arrival_ps.size(); ++i) {
      slack = std::min(slack, sink_slack_ps[i] - f.arrival_ps[i]);
    }
    return slack;
  };
  const bool timed_sinks = sink_slack_ps.size() == sink_ff.size();
  const double least_gain = drive.least_gain * drive.path_ps;  // ps
  std::optional<Buffer_fit> best;
  // Whether a tree can replace `best` for its speed: it has room, and no limit or track is missed that `best` keeps.
  const auto replaces = [&](const Buffer_fit& f) {
    return f.capacity_fit && f.electrical_excess <= best->electrical_excess * (1 + kSameLimit) + 1e-9 && f.excess <= best->excess + 1e-9;
  };
  if (standing.tree) {
    if (const auto planned = on_way(*standing.tree, net, original.edges, drive)) {
      best = price(*planned);
    }
    if (best && (!best->capacity_fit || best->masters != standing.tree->masters)) {
      best.reset();
    }
  }
  const bool stands = best.has_value();
  if (stands && standing.change == Standing_tree::Change::none) {
    return book(*best);
  }
  // A net past the reach needs repeaters whatever drives it. A source of unknown strength (a port, a memory whose delay
  // does not depend on its load) then counts as ideal, which can only favor the bare net it is compared with.
  const bool beyond_reach = double(original.edges.size()) * double(std::max(g.tile_w, g.tile_h)) > drive.reach_dbu;
  const bool comparable = source_ohm > 0 || beyond_reach;
  if (!stands) {
    best = fit(g, net, original.edges, drive, sink_ff, source_ohm, base_area, remaining, area_budget, room);
  } else if (standing.change == Standing_tree::Change::faster && timed_sinks) {
    // The tree of the last plan may have given slack for room that the net needs now.
    auto fresh = fit(g, net, original.edges, drive, sink_ff, source_ohm, base_area, remaining, area_budget, room);
    if (fresh && !fresh->masters.empty() && replaces(*fresh) && worst(*fresh) > worst(*best) + least_gain) {
      best = std::move(fresh);
    }
  }
  // Protect critical sinks and never spend enough slack to make a quiet sink critical.
  const auto deadlines = [&](const Buffer_fit& before) {
    auto latest = before.arrival_ps;
    if (timed_sinks) {
      for (size_t i = 0; i < latest.size(); ++i) {
        latest[i] = std::max(latest[i], sink_slack_ps[i] - std::max(0., room.critical_slack_ps));
      }
    }
    return latest;
  };
  // A short net may need isolation for slew or capacitance even when the
  // stage cannot pay for its own delay. Price both sides on the same guide.
  if (!stands && best && best->capacity_fit && best->masters.empty() && best->electrical_excess > 0 && sink_ff.size() <= drive.fanout
      && g.buffer_site(net.pin_tile.front()) && source_ohm > 0) {
    const auto latest = deadlines(*best);
    gcell::Timed_tree tree;
    tree.topology.root = {-1};
    tree.topology.branches.push_back({net.pin_tile.front(), best->topology.root});
    for (size_t i = 0; i < drive.strengths.size(); ++i) {
      const auto& strength = drive.strengths[i];
      if (strength.area > area_budget || strength.fanout < sink_ff.size()) {
        continue;
      }
      tree.strengths = {int(i)};
      if (auto candidate = price(tree); candidate && candidate->capacity_fit && candidate->electrical_excess < best->electrical_excess
                                        && candidate->excess <= best->excess && in_time(candidate->arrival_ps, latest)) {
        best = std::move(candidate);
        if (best->electrical_excess == 0) {
          break;
        }
      }
    }
  }
  // A count-legal branch may overload even the largest available cell, or leave too much on
  // the original logic output. Split only this net, on its existing guide.
  if (!stands && best && best->capacity_fit && best->electrical_excess > 0 && sink_ff.size() > 2 && drive.fanout > 2) {
    const auto latest = deadlines(*best);
    auto split = drive;
    split.fanout = std::min<size_t>(drive.fanout, sink_ff.size());
    while (split.fanout > 2 && best->electrical_excess > 0) {
      split.fanout = std::max(2u, split.fanout / 2);
      auto candidate = fit(g, net, original.edges, split, sink_ff, source_ohm, base_area, remaining, area_budget, room);
      if (candidate && candidate->capacity_fit && !candidate->masters.empty() && candidate->electrical_excess < best->electrical_excess
          && candidate->excess <= best->excess && in_time(candidate->arrival_ps, latest)) {
        best = std::move(candidate);
      }
    }
  }
  // Every compared sink must stay within 1% of the critical path delay and 5% of its reference net delay.
  // With no clock, require a non-increasing estimate at each sink.
  // A tree that spends most of a tile's remaining room can move while
  // still virtual. Use spare slack only outside the critical window.
  const bool constrained = !stands && (!best || !best->capacity_fit || best->electrical_excess > 0 || best->tight_resources);
  const bool balance = !stands && best && best->capacity_fit && timed_sinks && best->peak_share > .75;
  if (drive.alternate_trees && (constrained || balance) && remaining && area_budget >= base_area && (!best || !best->masters.empty())
      && (net.endpoints.size() >= 2 || sink_ff.size() > drive.fanout)) {
    // An incumbent over the area budget is still the timing reference. Another
    // topology can meet that bound with fewer repeaters.
    auto reference = best ? std::optional<Buffer_fit>{}
                          : fit(g, net, original.edges, drive, sink_ff, source_ohm, base_area, std::numeric_limits<size_t>::max(), INFINITY, room);
    if (!best && !reference) {
      // Even an unlimited budget cannot put a fanout stage inside a macro. Try splitting the loads farther down
      // their guide before leaving them all on the source. Only the direct net is a feasible timing reference.
      if (g.buffer_site(net.pin_tile.front()) || sink_ff.size() <= drive.fanout || !comparable) {
        return stay_bare("tree fanout");
      }
      auto split = fit(g, net, original.edges, drive, sink_ff, source_ohm, base_area, remaining, area_budget, room, true);
      if (!split || !split->capacity_fit || split->masters.empty() || split->excess > 0 || split->electrical_excess > 0) {
        return stay_bare("fork capacity");
      }
      const auto bare = unbuffered_delays(g, net, original.edges, drive, sink_ff, source_ohm);
      if (!within_sink_budget(split->arrival_ps, bare, 0.)) {
        return stay_bare("sink delay");
      }
      split->alternate = true;
      split->recovered_forks = true;
      describe_split(*split, std::vector<Sink_parent>(sink_ff.size(), {0, net.pin_tile.front()}), bare, net, g);
      return book(*split);
    }
    const auto before = sink_parents(best ? best->topology : reference->topology, net);
    const auto latest = balance ? deadlines(*best) : std::vector<double>{};
    const auto baseline = best ? best->arrival_ps : std::move(reference->arrival_ps);
    // An alternate spine can bypass a loaded fork by borrowing tracks
    // from other nets. Keep the incumbent's track feasibility, just as
    // for a fanout split along the original guide.
    const auto track_budget = best ? best->excess : reference->excess;
    const auto shortage = [](const Buffer_fit& f) { return std::tuple{f.electrical_excess, f.excess + f.crowding, f.tight_resources}; };
    const auto score = [&](const Buffer_fit& f) { return std::tuple{shortage(f), f.pressure, f.area}; };
    std::vector<std::vector<Edge>> tried{original.edges};
    std::ranges::sort(tried.front());
    for (bool vertical : {false, true}) {
      for (bool at_source : {false, true}) {
        auto edges = spine_tree(g, net.pin_tile, vertical, at_source, 2 * original.edges.size());
        if (edges.empty() || std::ranges::any_of(edges, [&](auto e) { return room.edge_limit[edge_id(g, e.first, e.second)] <= 0; })) {
          continue;
        }
        std::ranges::sort(edges);
        if (std::ranges::find(tried, edges) != tried.end()) {
          continue;
        }
        tried.push_back(std::move(edges));
        auto candidate = fit(g, net, tried.back(), drive, sink_ff, source_ohm, base_area, remaining, area_budget, room);
        if (!candidate || !candidate->capacity_fit || candidate->masters.empty() || candidate->excess > track_budget) {
          continue;
        }
        if (best && best->capacity_fit && score(*candidate) >= score(*best)) {
          continue;
        }
        if (best && best->capacity_fit && shortage(*candidate) == shortage(*best) && balance) {
          if (candidate->peak_share >= best->peak_share || candidate->area > best->area || !in_time(candidate->arrival_ps, latest)) {
            continue;
          }
        } else if (best && best->capacity_fit && !best->alternate && shortage(*candidate) >= shortage(*best)) {
          continue;
        }
        if (within_sink_budget(candidate->arrival_ps, baseline, .01 * drive.path_ps)) {
          candidate->alternate = true;
          best = std::move(candidate);
        }
      }
    }
    if (best && best->alternate) {
      describe_split(*best, before, baseline, net, g);
    }
    // A locally blocked fork otherwise leaves the entire original net unbuffered. Try the
    // same whole-tree candidates with unavailable forks deferred, accounting for every sink
    // and accepting no estimated delay regression against that actual unbuffered fallback.
    // A long branch can need repeaters even when its fanout is low.
    if ((!best || !best->capacity_fit) && !room.window_sites.empty() && comparable && (net.pin_tile.size() - 1 > drive.fanout || beyond_reach)) {
      room.refusal = "fork capacity";
      const auto unbuffered = unbuffered_delays(g, net, original.edges, drive, sink_ff, source_ohm);
      const std::vector<Sink_parent> bare_parents(sink_ff.size(), {0, net.pin_tile.front()});
      for (const auto& edges : tried) {
        auto candidate = fit(g, net, edges, drive, sink_ff, source_ohm, base_area, remaining, area_budget, room, true);
        if (!candidate || !candidate->capacity_fit || candidate->masters.empty() || candidate->excess > track_budget
            || (candidate->topology.root.size() >= sink_ff.size() && !beyond_reach)) {
          continue;
        }
        if (best && best->capacity_fit && score(*best) <= score(*candidate)) {
          continue;
        }
        if (!within_sink_budget(candidate->arrival_ps, unbuffered, 0.)) {
          room.refusal = "sink delay";
          continue;
        }
        candidate->alternate = true;
        candidate->recovered_forks = true;
        describe_split(*candidate, bare_parents, unbuffered, net, g);
        best = std::move(candidate);
      }
    }
  }
  // What stands in the way of a tree of the counted kind.
  const char* refusal = room.refusal         ? room.refusal
                        : !best              ? "area or stage budget"
                        : best->capacity_fit ? "no branch"
                        : comparable         ? "local pin or site capacity"
                                             : "unknown source drive";
  const bool narrows = stands && standing.change == Standing_tree::Change::less;
  bool by_slack = drive.timed_trees && comparable && timed_sinks && !narrows;
  if (by_slack && (!best || !best->capacity_fit)) {
    // No tree of the counted kind fits. The search by slack knows where there is room, and has only the bare net to beat.
    if (auto bare = source_alone()) {
      bare->electrical_excess = INFINITY;  // nothing limits what the source drives
      best = std::move(bare);
    }
  }
  by_slack = by_slack && best && (net.crit > 0 || worst(*best) < room.critical_slack_ps);
  if (!best || !best->capacity_fit || (best->masters.empty() && !by_slack)) {
    return stay_bare(refusal);
  }
  room.refusal = nullptr;
  // Below, a tree that is faster may stand in tiles that are full by themselves: the legalizer takes the room of the tiles around, and
  // only `capacity_fit` tells whether that is there. It may not take a track that is missing.
  if (net.crit > 0 && !best->alternate && timed_sinks && !narrows && sink_ff.size() > 1) {
    // A balanced tree gives every sink the delay of all its levels. On a critical net the few sinks that set the
    // slack stay on the source (or behind a repeater or one root stage of their own) and the rest goes behind the stages: the shape is
    // kept only when the modeled worst slack of the whole net improves and no resource shortage grows.
    std::vector<int> order(sink_ff.size());
    std::iota(order.begin(), order.end(), 0);
    std::ranges::stable_sort(order, {}, [&](int i) { return sink_slack_ps[i]; });
    double best_slack = worst(*best);
    const double reference_slack = best_slack;
    std::vector<char> direct(sink_ff.size());
    for (size_t count = 1, marked = 0; count < sink_ff.size() && count <= std::max<size_t>(1, drive.fanout / 2); count *= 2) {
      marked = count;
      // Tier 1 keeps the sinks on the source; tier 2 puts them behind one root stage of their own, which a weak
      // source needs (picorv32 routed at 700 ps: +4 to +6% over tier 1 alone, TNS halved; dino neutral).
      for (char tier : {char(1), char(2)}) {
        for (size_t m = 0; m < marked; ++m) {
          direct[order[m]] = tier;
        }
        auto candidate = fit(g, net, original.edges, drive, sink_ff, source_ohm, base_area, remaining, area_budget, room, false, direct);
        if (!candidate || candidate->masters.empty() || !replaces(*candidate)) {
          continue;
        }
        if (const double slack = worst(*candidate); slack > best_slack + least_gain) {
          best_slack = slack;
          candidate->direct_sinks = count;
          candidate->direct_gain_ps = slack - reference_slack;
          best = std::move(candidate);
        }
      }
    }
  }
  if (by_slack) {
    // The counted tree puts a stage wherever a count or a length fills up, whatever the sinks behind it are worth. The
    // timed tree is searched on the same route for the best worst sink; it is kept under the same rule as the shapes
    // above: a better modeled worst slack of the whole net, and no resource shortage that grows.
    // A sink off the critical path only has the slack this estimate gives it, and a tree that spends all of it puts
    // that sink on the critical path of the routed design. So a sink may arrive later than in the tree chosen so far
    // only by a margin, or while it keeps more slack than any critical net has. The search only knows required times: a
    // sink's is the earlier of its own and what that bound allows at the gain the search is asked for, which starts at
    // the gain of the unbounded tree and comes down to what the bounded one reaches.
    // The sinks of a net that stays critical wait for each other as well, as long as all of them together do not fall further
    // below the critical nets than before.
    const double reference = worst(*best);
    const auto missing = [&](const Buffer_fit& f) {
      double sum = 0;
      for (size_t i = 0; i < f.arrival_ps.size(); ++i) {
        sum += std::min(0., sink_slack_ps[i] - f.arrival_ps[i] - room.critical_slack_ps);
      }
      return sum;
    };
    const double missed = missing(*best);
    auto latest = best->arrival_ps;
    for (size_t i = 0; i < latest.size(); ++i) {
      latest[i] = std::max(latest[i], sink_slack_ps[i] - room.critical_slack_ps);
    }
    std::vector<double> required(sink_slack_ps.begin(), sink_slack_ps.end());
    double asked = INFINITY;
    std::set<int> full;  // tiles where a stage of an earlier tree found no room
    for (int round = 0, refused = 0; round < 4 && reference < INFINITY; ++round) {
      const auto planned = timed_tree(g, net, original.edges, drive, sink_ff, required, source_ohm, room, full);
      if (!planned) {
        break;
      }
      auto candidate = price(*planned);
      constexpr int most_refused = 6;
      if (candidate && !candidate->capacity_fit && !room.window_sites.empty() && refused < most_refused && close_full_tiles(g, drive, *planned, room, full)) {
        ++refused;  // the same search again, beside these tiles
        --round;
        continue;
      }
      if (!candidate || !replaces(*candidate)) {
        break;
      }
      // What the tree reaches under the bound it was searched with: the next round asks for no more than that.
      double reached = INFINITY, late = 0;
      for (size_t i = 0; i < sink_ff.size(); ++i) {
        reached = std::min(reached, required[i] - candidate->arrival_ps[i]);
        late = std::max(late, candidate->arrival_ps[i] - latest[i]);
      }
      const double gain = std::min(worst(*candidate), reached) - reference;
      if (gain <= least_gain) {
        break;
      }
      if (late <= drive.timed_sink_margin * drive.path_ps + 1e-9 || (missed < 0 && missing(*candidate) >= missed)) {
        candidate->timed = true;
        candidate->timed_gain_ps = worst(*candidate) - reference;
        best = std::move(candidate);
        break;
      }
      asked = std::min(gain, asked - least_gain);
      for (size_t i = 0; i < sink_ff.size(); ++i) {
        required[i] = std::min(sink_slack_ps[i], latest[i] + drive.timed_sink_margin * drive.path_ps + reference + asked);
      }
    }
    if (best->masters.empty()) {  // the source alone serves the net best: there is nothing to build
      return stay_bare(refusal);
    }
  }
  if (drive.slack_share > 0 && drive.path_ps > 0 && net.crit <= 0 && timed_sinks && (!stands || narrows)) {
    // A net with slack gives a share of it for room: first all its repeaters, when its source may drive it alone, then their size. By this
    // estimate it keeps more slack than any critical net has. Other nets of its paths may give theirs too: the measured plan tells.
    const double least = std::max(0., room.critical_slack_ps);
    auto latest = best->arrival_ps;
    for (size_t i = 0; i < latest.size(); ++i) {
      latest[i] += drive.slack_share * std::max(0., sink_slack_ps[i] - latest[i] - least);
    }
    if (net.source_carries) {
      if (const auto bare = source_alone(); bare && in_time(bare->arrival_ps, latest)) {
        return stay_bare(nullptr);
      }
    }
    if (!best->alternate) {  // an alternate tree has a way of its own
      gcell::Timed_tree tree{.topology = best->topology};
      for (const auto& master : best->masters) {
        tree.strengths.push_back(int(std::ranges::find(drive.strengths, master, &Drive::Strength::master) - drive.strengths.begin()));
      }
      const bool known = std::ranges::all_of(tree.strengths, [&](int s) { return s < int(drive.strengths.size()); });
      if (known && shrink_stages(g, net, original.edges, drive, sink_ff, source_ohm, latest, tree)) {
        if (auto smaller = price(tree); smaller && smaller->capacity_fit) {
          smaller->direct_sinks = best->direct_sinks;
          smaller->direct_gain_ps = best->direct_gain_ps;
          smaller->timed = best->timed;
          smaller->timed_gain_ps = best->timed_gain_ps;
          best = std::move(smaller);
        }
      }
    }
  }
  return book(*best);
}

Crossing crossing_price(const Grid& g, const Legroute_options::Buffer_drive& drive) {
  Crossing price;
  if (g.blocked_buffer_centers.empty() || drive.strengths.empty() || drive.wire_ohm_dbu <= 0 || drive.wire_cap_ff_dbu <= 0) {
    return price;
  }
  // The least delay per length that repeaters give a wire, and the part of it that is the same for a longer wire without them.
  const double r = drive.wire_ohm_dbu, c = drive.wire_cap_ff_dbu;
  double repeated = std::numeric_limits<double>::infinity(), linear = 0;
  for (const auto& s : drive.strengths) {
    const double stage = s.intrinsic_ps + 1e-3 * s.resistance_ohm * s.input_ff, length = std::sqrt(2e3 * stage / (r * c));
    const double slope = 1e-3 * (s.resistance_ohm * c + r * s.input_ff);
    if (const double ps = 2 * stage / length + slope; ps < repeated) {
      repeated = ps;
      linear = slope;
    }
  }
  const double unit = double(std::max<int64_t>(1, std::min(g.tile_w, g.tile_h)));
  const auto runs = [&](int count, int step, int first, double pitch, std::vector<float>& prices) {
    for (int i = 0, end = 0; i < count; i = end + 1) {
      for (end = i; end < count && !g.buffer_site(first + end * step);) {
        ++end;
      }
      if (end > i) {
        const double bare = linear + .5e-3 * r * c * double(end - i + 1) * pitch;
        const auto extra = float(kCrossingShare * std::max(0., bare / repeated - 1) * pitch / unit);
        for (int k = std::max(0, i - 1); k < std::min(end, count - 1); ++k) {
          prices[size_t(first + k * step)] = extra;
        }
      }
    }
  };
  price.h.assign(g.size(), 0);
  price.v.assign(g.size(), 0);
  for (int row = 0; row < g.rows; ++row) {
    runs(g.cols, 1, g.tile(0, row), double(g.tile_w), price.h);
  }
  for (int col = 0; col < g.cols; ++col) {
    runs(g.rows, g.cols, g.tile(col, 0), double(g.tile_h), price.v);
  }
  return price;
}
}  // namespace livehd::placement::lr
