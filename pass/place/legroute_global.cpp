// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// legroute global router: every signal net routed over the tile grid.
//
// A net gets a tree of tile edges joining its endpoint tiles, by shortest paths on the edges with room: an edge
// carries at most a share of its tracks, the fuller an edge the costlier, most critical nets first. Nets on edges
// over their share are ripped up and rerouted under a rising congestion cost (negotiation).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <queue>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "fast_route_pattern.hpp"
#include "legroute_internal.hpp"
#include "steiner_topology.hpp"
#include "work_budget.hpp"

namespace livehd::placement::lr {
namespace {
// The maze's Prim-Dijkstra share: a tree tile is a source at this share of the length of its way from the driver (0:
// the shortest tree, 1: the shortest paths). A net's first route has the share of the trees behind the patterns: a net between
// far blocks whose pattern finds no room would otherwise run from one block to the next, many times the way to the last one.
constexpr double kPathShare = 0.3;
struct Search {  // the per-tile state of one search, valid for the stamp of that search only
  std::vector<unsigned> stamp, tree_stamp;
  std::vector<double> dist;
  std::vector<int> parent;
  unsigned gen = 0;
  std::vector<double> reach;  // per tree tile of the net in hand: the length of its way from the driver
  explicit Search(size_t n) : stamp(n, 0), tree_stamp(n, 0), dist(n, 0), parent(n, -1), reach(n, 0) {}
};

// Cheapest monotone two-terminal path, first by added overflow and then by negotiated edge cost.
// The path is a DAG in distance from the source, so each tile needs only its two incoming labels.
struct Monotone_search {
  struct Label {
    int excess = std::numeric_limits<int>::max();
    double cost = 0.;
    int parent = -1;
  };
  std::vector<Label> labels;
  size_t cells = 0;

  bool improve(const Grid& g, int source, int sink, int original_excess, size_t budget, const auto& price, std::vector<std::pair<int, int>>& edges) {
    const int dx = g.col(sink) - g.col(source), dy = g.row(sink) - g.row(source);
    const int width = std::abs(dx) + 1, height = std::abs(dy) + 1;
    const size_t area = size_t(width) * size_t(height);
    if (area > budget || ((!dx || !dy) && edges.size() == area - 1)) {
      return false;
    }
    labels.assign(area, {});
    labels.front().excess = 0;
    cells += area;
    const int xs = dx < 0 ? -1 : 1, ys = dy < 0 ? -g.cols : g.cols;
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        const int i = y * width + x, tile = source + x * xs + y * ys;
        const auto extend = [&](int parent, int step, bool horizontal) {
          const auto& prev = labels[parent];
          if (prev.excess >= original_excess) {
            return;
          }
          const auto [over, cost] = price(std::min(tile, tile - step), horizontal);
          const int excess = prev.excess + over;
          const double total = prev.cost + cost;
          if (excess < original_excess && std::isfinite(total) && std::tie(excess, total) < std::tie(labels[i].excess, labels[i].cost)) {
            labels[i] = {excess, total, parent};
          }
        };
        if (x) {
          extend(i - 1, xs, true);
        }
        if (y) {
          extend(i - width, ys, false);
        }
      }
    }
    if (labels.back().parent < 0) {
      return false;
    }
    edges.clear();
    int tile = sink;
    for (int i = int(area) - 1; i > 0;) {
      const int parent = labels[i].parent;
      const int previous = tile - (parent / width == i / width ? xs : ys);
      edges.emplace_back(std::min(tile, previous), std::max(tile, previous));
      tile = previous;
      i = parent;
    }
    return true;
  }
};

// Per-thread working storage (detail::thread_scratch) of pattern_tree, which runs for most nets of every global route:
// each call reuses the capacity the previous one left. pattern_tree is not reentrant, and every call resets what it reads.
struct Pattern_scratch {
  std::vector<int> tiles;
  std::vector<uint32_t> offsets, adjacent, parent, queue;
  std::vector<char> kept;
};

Pattern_route pattern_tree(const Grid& g, const Global_net& net, const std::function<double(int, int)>& cost, size_t budget,
                           Steiner_topology* on_pins = nullptr) {
  Pattern_route result;
  const auto tick = [&] {
    if (result.work == budget) {
      result.status = Pattern_route_status::work_limit;
      return false;
    }
    ++result.work;
    return true;
  };
  Steiner_topology topology;
  std::vector<int> vertices;
  if (!net.pin_xy.empty()) {
    // The tree is made on the pins, not on their tiles: the detailed router follows the same tree.
    std::vector<Steiner_location> pins;
    pins.reserve(net.pin_xy.size());
    for (const auto& [x, y] : net.pin_xy) {
      if (!tick()) {
        return result;
      }
      pins.emplace_back(x - g.x0, y - g.y0);
    }
    topology = timing_steiner_topology(pins, 0);
    vertices.assign(topology.locations.size(), -1);
    for (size_t i = 0; i < net.pin_tile.size(); ++i) {
      vertices[topology.terminals[i]] = net.pin_tile[i];  // a pin is in its access tile
    }
    for (size_t v = 0; v < vertices.size(); ++v) {
      if (!tick()) {
        return result;
      }
      topology.locations[v].first += g.x0;
      topology.locations[v].second += g.y0;
      if (vertices[v] < 0) {
        vertices[v] = g.tile(g.col_of(double(topology.locations[v].first)), g.row_of(double(topology.locations[v].second)));
      }
    }
  } else {
    // Relative physical coordinates preserve rectangular-tile geometry without
    // depending on the die origin or wasting the topology's integer range.
    const int64_t width = std::max<int64_t>(1, g.tile_w), height = std::max<int64_t>(1, g.tile_h);
    const auto divisor = std::gcd(width, height);
    const int64_t sx = width / divisor, sy = height / divisor;
    constexpr int64_t limit = std::numeric_limits<int>::max() / 4;
    if (g.cols - 1 > limit / sx || g.rows - 1 > limit / sy) {
      return result;
    }
    std::vector<Steiner_location> pins;
    pins.reserve(net.endpoints.size());
    for (int t : net.endpoints) {
      if (!tick()) {
        return result;
      }
      pins.emplace_back(g.col(t) * sx, g.row(t) * sy);
    }
    topology = timing_steiner_topology(pins, 0);
    for (const auto& [x, y] : topology.locations) {
      if (!tick()) {
        return result;
      }
      if (x % sx || y % sy) {
        return result;
      }
      vertices.push_back(g.tile(int(x / sx), int(y / sy)));
    }
  }
  auto pattern = fast_route_pattern(g.cols, g.rows, vertices, topology.edges, cost, budget - result.work, Pattern_route_mode::l_first);
  result.work += pattern.work;
  if (pattern.status != Pattern_route_status::complete) {
    result.status = pattern.status;
    return result;
  }
  // Pattern branches may overlap in cycles. A deterministic BFS spanning tree,
  // restricted to root-to-endpoint paths, removes cycles and dangling Steiner
  // branches before any edge is reserved. Cleanup shares the same work bound.
  // The pattern's tiles are numbered in ascending order; each keeps its neighbors in edge order (flat lists).
  auto& scratch = placement::detail::thread_scratch<Pattern_scratch>();
  auto& tiles = scratch.tiles;
  tiles.assign(1, net.endpoints.front());
  for (const auto& [a, b] : pattern.edges) {
    if (!tick()) {
      return result;
    }
    tiles.push_back(a);
    tiles.push_back(b);
  }
  std::ranges::sort(tiles);
  tiles.erase(std::unique(tiles.begin(), tiles.end()), tiles.end());
  const auto id = [&](int t) { return uint32_t(std::ranges::lower_bound(tiles, t) - tiles.begin()); };
  auto& offsets = scratch.offsets;
  auto& adjacent = scratch.adjacent;
  offsets.assign(tiles.size() + 1, 0);
  for (const auto& [a, b] : pattern.edges) {
    ++offsets[id(a) + 1];
    ++offsets[id(b) + 1];
  }
  for (size_t i = 0; i < tiles.size(); ++i) {
    offsets[i + 1] += offsets[i];
  }
  adjacent.resize(offsets.back());
  for (const auto& [a, b] : pattern.edges) {
    const auto ia = id(a), ib = id(b);
    adjacent[offsets[ia]++] = ib;
    adjacent[offsets[ib]++] = ia;
  }
  for (size_t i = tiles.size(); i > 0; --i) {
    offsets[i] = offsets[i - 1];
  }
  offsets[0] = 0;
  constexpr uint32_t unreached = std::numeric_limits<uint32_t>::max();
  auto& parent = scratch.parent;  // per tile: the tile it was reached from (itself for the root)
  auto& queue = scratch.queue;
  const uint32_t root = id(net.endpoints.front());
  parent.assign(tiles.size(), unreached);
  parent[root] = root;
  queue.assign(1, root);
  for (size_t at = 0; at < queue.size(); ++at) {
    if (!tick()) {
      return result;
    }
    const uint32_t here = queue[at];
    for (uint32_t k = offsets[here]; k < offsets[here + 1]; ++k) {
      if (!tick()) {
        return result;
      }
      if (const uint32_t q = adjacent[k]; parent[q] == unreached) {
        parent[q] = here;
        queue.push_back(q);
      }
    }
  }
  auto& kept = scratch.kept;
  kept.assign(tiles.size(), 0);
  kept[root] = 1;
  std::vector<std::pair<int, int>> edges;
  edges.reserve(tiles.size() - 1);
  for (int endpoint : net.endpoints) {
    if (!tick()) {
      return result;
    }
    const auto at = std::ranges::lower_bound(tiles, endpoint);
    if (at == tiles.end() || *at != endpoint || parent[at - tiles.begin()] == unreached) {
      return result;
    }
    for (uint32_t i = at - tiles.begin(); !kept[i];) {
      kept[i] = 1;
      if (!tick()) {
        return result;
      }
      const int t = tiles[i], p = tiles[parent[i]];
      edges.emplace_back(std::min(t, p), std::max(t, p));
      i = parent[i];
    }
  }
  std::ranges::sort(edges);
  result.edges = std::move(edges);
  result.status = Pattern_route_status::complete;
  if (on_pins && !net.pin_xy.empty()) {
    *on_pins = std::move(topology);
  }
  return result;
}
}  // namespace

Global_routes global_route(const Grid& g, const std::vector<int>& cap_h, const std::vector<int>& cap_v, double share, const std::vector<Global_net>& nets,
                           unsigned margin_tiles, unsigned rounds, size_t net_pops, double astar_weight, bool pattern_seed, unsigned rip_window,
                           size_t rescue_pops, const Crossing* crossing) {
  if (!std::isfinite(astar_weight) || astar_weight < 1) {
    throw std::invalid_argument("legroute: global_astar_weight must be finite and at least 1");
  }

  const auto start = Clock::now();
  Global_routes out;
  out.trees.resize(nets.size());
  const size_t N = g.size();
  // the room of each edge (keyed by its left / lower tile): the share of the narrower tile's tracks
  std::vector<int> lim_h(N, 0), lim_v(N, 0), use_h(N, 0), use_v(N, 0);
  // negotiated congestion: an edge over its room costs its overuse times a present factor that doubles every round,
  // plus the history of its overuse in the rounds before, so the nets that can detour do and the ones that cannot keep
  // the edge (PathFinder / FastRoute). With rounds == 0 a full edge is closed and a net without a path keeps the chain
  std::vector<double> hist_h(N, 0), hist_v(N, 0);
  double pres = 1;
  // Price horizontal and vertical steps by their physical length in units of the shorter tile side.
  const double step_unit = double(std::max<int64_t>(1, std::min(g.tile_w, g.tile_h)));
  const double step_h = double(std::max<int64_t>(1, g.tile_w)) / step_unit;
  const double step_v = double(std::max<int64_t>(1, g.tile_h)) / step_unit;
  for (size_t t = 0; t < N; ++t) {
    const int c = g.col(int(t)), r = g.row(int(t));
    if (c + 1 < g.cols) {
      lim_h[t] = int(std::floor(share * double(std::min(cap_h[t], cap_h[t + 1]))));
    }
    if (r + 1 < g.rows) {
      lim_v[t] = int(std::floor(share * double(std::min(cap_v[t], cap_v[t + size_t(g.cols)]))));
    }
  }
  std::vector<int> component;
  if (std::ranges::any_of(nets, [&](const auto& net) { return net.endpoints.size() > 1; })) {
    // This whole-grid graph contains every edge a search can use in any
    // window/negotiation round. Occupancy can only remove edges; costs do
    // not change connectivity.
    component.assign(N, -1);
    std::vector<int> queue;
    int label = 0;
    for (size_t seed = 0; seed < N; ++seed) {
      if (component[seed] >= 0) {
        continue;
      }
      component[seed] = label;
      queue.assign(1, int(seed));
      for (size_t at = 0; at < queue.size(); ++at) {
        const int t = queue[at];
        const auto visit = [&](int q, int limit) {
          if (limit > 0 && component[size_t(q)] < 0) {
            component[size_t(q)] = label;
            queue.push_back(q);
          }
        };
        if (g.col(t) + 1 < g.cols) {
          visit(t + 1, lim_h[size_t(t)]);
        }
        if (g.col(t) > 0) {
          visit(t - 1, lim_h[size_t(t - 1)]);
        }
        if (g.row(t) + 1 < g.rows) {
          visit(t + g.cols, lim_v[size_t(t)]);
        }
        if (g.row(t) > 0) {
          visit(t - g.cols, lim_v[size_t(t - g.cols)]);
        }
      }
      ++label;
    }
  }
  std::vector<size_t> order(nets.size());
  std::iota(order.begin(), order.end(), 0);
  std::vector<std::array<int, 4>> bounds;
  bounds.reserve(nets.size());
  for (const auto& n : nets) {
    int c0 = g.cols, c1 = -1, r0 = g.rows, r1 = -1;
    for (int t : n.endpoints) {
      c0 = std::min(c0, g.col(t));
      c1 = std::max(c1, g.col(t));
      r0 = std::min(r0, g.row(t));
      r1 = std::max(r1, g.row(t));
    }
    bounds.push_back({c0, r0, c1, r1});
  }
  // most critical first; among the rest the short nets first (few ways to go), the long ones detour around them
  std::ranges::stable_sort(order, [&](size_t a, size_t b) {
    if (nets[a].crit != nets[b].crit) {
      return nets[a].crit > nets[b].crit;
    }
    const auto& sa = bounds[a];
    const auto& sb = bounds[b];
    return (sa[2] - sa[0]) + (sa[3] - sa[1]) < (sb[2] - sb[0]) + (sb[3] - sb[1]);
  });
  Search S(N);
  // A* for small endpoint sets. Large broadcasts retain the incremental Dijkstra
  // frontier; scanning every remaining sink per expansion would be quadratic.
  using Item = std::tuple<double, double, int, size_t>;  // f, -g, tile, goal epoch
  std::vector<int> tree_tiles;
  // The maze frontier, a binary heap kept exactly as std::priority_queue<Item, std::vector<Item>, std::greater<>> keeps
  // it, and the path being attached: both reused across searches.
  std::vector<Item> heap;
  std::vector<int> attach;
  const auto push = [&](double f, double negative_g, int tile, size_t epoch) {
    heap.emplace_back(f, negative_g, tile, epoch);
    std::push_heap(heap.begin(), heap.end(), std::greater<>{});
  };
  std::vector<unsigned> pend(N, 0);  // pending endpoint: pend[t] == this net's mark
  unsigned mark = 0;
  double next_progress = 30;
  const auto charge_tree = [&](const Global_tree& tree, int delta) {
    for (const auto& [a, b] : tree.edges) {
      (g.row(a) == g.row(b) ? use_h : use_v)[size_t(a)] += delta;
    }
  };
  // The pattern and maze repeatedly price the same edge while its occupancy is fixed.
  // Cache only the length and fill penalty. Negotiation history and present cost change between rounds.
  struct Fill_cost {
    int use = -1;
    double cost = 0;
  };
  std::vector<Fill_cost> fill_h(N), fill_v(N);
  const Crossing* toll = nullptr;  // for the net in hand
  const auto toll_of = [&](const Global_net& net) { return net.repeated && crossing && !crossing->h.empty() ? crossing : nullptr; };
  const auto edge_toll = [&](int e, bool h) { return toll ? double((h ? toll->h : toll->v)[size_t(e)]) : 0.0; };
  const auto edge_cost = [&](int e, bool h, bool allow_over) -> double {
    const int lim = (h ? lim_h : lim_v)[size_t(e)];
    const int use = (h ? use_h : use_v)[size_t(e)];
    if (lim <= 0 || (!allow_over && use >= lim)) {
      return INFINITY;
    }
    // The fuller an edge the costlier, but only near its limit (FastRoute's logistic): a cost linear in the use sent
    // nets round half-empty edges, and the trees were 9 to 29% longer than the Steiner trees on the same pins.
    auto& cached = (h ? fill_h : fill_v)[size_t(e)];
    if (cached.use != use) {
      const double fill = double(use + 1) / double(lim);
      cached.cost = (h ? step_h : step_v) + 8.0 / (1.0 + std::exp(-10.0 * (fill - 1.0)));
      cached.use = use;
    }
    double cost = cached.cost + edge_toll(e, h);
    if (const int over = use + 1 - lim; over > 0) {
      cost += pres * double(over);
    }
    cost += (h ? hist_h : hist_v)[size_t(e)];
    return cost;
  };
  // the net's tree: a search joins the nearest pending endpoint to the tree; the box grows twice (4x and 16x the
  // margin, plus a quarter then all of the net's span) before the net is given up: a whole-die search per
  // unroutable net cost a large design its minutes
  const size_t pattern_budget = net_pops ? std::min<size_t>(net_pops, 100000) : 100000;
  size_t pop_limit = net_pops;  // the maze's pops per net: net_pops, rescue_pops in the final rescue
  const auto route_one = [&](size_t k, bool allow_over, double path_share = kPathShare, int first_grow = 0, int last_grow = 2) {
    const auto& net = nets[k];
    auto& tree = out.trees[k];
    tree.edges.clear();
    tree.steiner = {};
    tree.maze = false;
    tree.no_pattern = false;
    tree.routed = false;
    tree.last_attempt_pops = 0;
    tree.search_limited = tree.topology_disconnected = false;
    ++tree.search_attempts;
    if (net.endpoints.size() < 2) {
      tree.routed = true;
      return true;
    }
    if (std::ranges::any_of(net.endpoints, [&](int t) { return component[size_t(t)] != component[size_t(net.endpoints.front())]; })) {
      tree.topology_disconnected = true;
      return false;  // zero queue pops, no partial reservation, not a search-budget failure
    }
    const auto& sp = bounds[k];
    // Wide broadcasts normally keep an incremental maze frontier. A sparse bus spanning more tiles than
    // the pop budget can exhaust it before reaching its far sinks even on an empty grid. Try the bounded
    // pin-tree patterns first in that case, with the same hard-capacity checks as for small nets.
    const size_t box_tiles = size_t(sp[2] - sp[0] + 1) * size_t(sp[3] - sp[1] + 1);
    const size_t pins = net.pin_xy.empty() ? net.endpoints.size() : net.pin_xy.size();
    // Leave very large broadcasts to the incremental maze. The topology builder's pairwise pin work
    // must also fit the pattern budget before extending the small-net policy.
    const bool pattern_fits = pins <= pattern_budget / pins;
    const bool sparse_broadcast = net_pops && box_tiles > net_pops && pattern_fits;
    const auto try_pattern = [&] {
      ++out.pattern_attempts;
      const auto cost = [&](int a, int b) {
        // Pattern candidates respect hard remaining capacity, even during a
        // negotiated round; the unchanged maze may negotiate after fallback.
        return edge_cost(a, g.row(a) == g.row(b), false);
      };
      Steiner_topology on_pins;
      auto seed = pattern_tree(g, net, cost, pattern_budget, &on_pins);
      out.pattern_work += seed.work;
      if (seed.status == Pattern_route_status::complete) {
        ++out.pattern_completed;
        tree.routed = true;
        tree.edges = std::move(seed.edges);
        tree.steiner = std::move(on_pins);
        charge_tree(tree, 1);
        return true;
      }
      ++out.pattern_fallbacks;
      tree.no_pattern = true;
      out.pattern_work_limited += seed.status == Pattern_route_status::work_limit;
      return false;
    };
    const bool pattern_first = pattern_seed && (net.endpoints.size() <= 32 || sparse_broadcast);
    toll = toll_of(net);
    const auto cost_of = [&](const std::vector<std::pair<int, int>>& tree_edges, bool toll_only = false) {
      double sum = 0;
      for (const auto& [a, b] : tree_edges) {
        const bool h = g.row(a) == g.row(b);
        sum += edge_toll(a, h) + (toll_only ? 0 : h ? step_h : step_v);
      }
      return sum;
    };
    std::optional<Global_tree> direct;  // a tree over tiles without a buffer site: the maze looks for a way around them
    if (pattern_first && try_pattern()) {
      if (!toll || cost_of(tree.edges, true) < 0.1 * cost_of(tree.edges)) {
        return true;
      }
      charge_tree(tree, -1);
      direct = std::exchange(tree, {});
      tree.search_attempts = direct->search_attempts;
      tree.search_pops = direct->search_pops;
      allow_over = false;
    }
    const auto keep_direct = [&] {
      direct->search_attempts = tree.search_attempts;
      direct->search_pops = tree.search_pops;
      direct->last_attempt_pops = tree.last_attempt_pops;
      tree = std::move(*direct);
      charge_tree(tree, 1);
      return true;
    };
    ++mark;
    for (int t : net.endpoints) {
      pend[size_t(t)] = mark;
    }
    tree_tiles.assign(1, net.endpoints.front());
    S.reach[size_t(net.endpoints.front())] = 0;
    pend[size_t(net.endpoints.front())] = 0;
    std::vector<std::pair<int, int>> edges;
    size_t left = net.endpoints.size() - 1;
    const size_t initial_pops = out.search_pops;
    bool limited = false;
    const bool guided = net.endpoints.size() <= 32 || (pattern_seed && sparse_broadcast);
    const auto heuristic = [&](int t) {
      double nearest = step_h * g.cols + step_v * g.rows;
      if (!guided || !left) {
        return 0.0;
      }
      for (int goal : net.endpoints) {
        if (pend[size_t(goal)] == mark) {
          nearest = std::min(nearest, step_h * std::abs(g.col(t) - g.col(goal)) + step_v * std::abs(g.row(t) - g.row(goal)));
        }
      }
      // Every edge costs at least one. A weight above one deliberately
      // sacrifices shortest-path optimality, while the same edge checks and
      // complete-tree construction still determine whether this net is routed.
      return astar_weight * nearest;
    };
    // Edge costs do not change while this net is being built. Keep the distance labels and frontier between
    // sinks, lowering newly attached path tiles to zero-distance sources. Reopening improved labels is the
    // incremental multi-source Dijkstra update; rebuilding from the whole tree per sink was quadratic in fanout.
    // Only a larger search window needs a restart, because previously clipped neighbors were not relaxed.
    for (int grow = std::clamp(first_grow, 0, 2); grow <= last_grow && left && !limited; ++grow) {
      const int len = (sp[2] - sp[0]) + (sp[3] - sp[1]);
      const int margin = int(margin_tiles) * (1 << (2 * grow)) + (grow == 0 ? len / 8 : grow == 1 ? len / 4 : len);
      const int c0 = std::max(0, sp[0] - margin), c1 = std::min(g.cols - 1, sp[2] + margin);
      const int r0 = std::max(0, sp[1] - margin), r1 = std::min(g.rows - 1, sp[3] + margin);
      ++S.gen;
      ++out.search_restarts;
      heap.clear();
      for (int t : tree_tiles) {
        S.stamp[size_t(t)] = S.gen;
        S.tree_stamp[size_t(t)] = S.gen;
        S.dist[size_t(t)] = path_share * S.reach[size_t(t)];
        S.parent[size_t(t)] = -1;
        push(S.dist[size_t(t)] + heuristic(t), -S.dist[size_t(t)], t, left);
        ++out.search_pushes;
      }
      while (!heap.empty() && left) {
        if (pop_limit && out.search_pops - initial_pops >= pop_limit) {
          limited = true;
          out.search_limited += !direct;
          break;
        }
        std::pop_heap(heap.begin(), heap.end(), std::greater<>{});
        const auto [priority, negative_distance, t, epoch] = heap.back();
        const double dd = -negative_distance;
        heap.pop_back();
        ++out.search_pops;
        if (out.search_pops % 65536 == 0) {
          // the placement watchdog (synth.place.watchdog_s): fails the run on a livelock, never shortens the search
          if (place_watchdog_expired()) {
            place_watchdog_fire("legroute global route",
                                std::format("net {} ({} pins), {} pending, {} queue pops", k, net.endpoints.size(), left, out.search_pops));
          }
        }
        if (out.search_pops % 65536 == 0 && seconds_since(start) >= next_progress) {
          std::fprintf(stderr, "legroute global search: net %zu (%zu pins), %zu pending, %zu queue pops, %.1f s\n", k, net.endpoints.size(), left,
                       out.search_pops, seconds_since(start));
          next_progress = seconds_since(start) + 30;
        }
        if (dd > S.dist[size_t(t)]) {
          continue;
        }
        if (guided && epoch != left) {
          // Removing a goal only increases its heuristic (also when weighted).
          // Rekey stale entries to preserve the current search-priority order.
          push(dd + heuristic(t), -dd, t, left);
          ++out.search_pushes;
          continue;
        }
        if (pend[size_t(t)] == mark) {
          pend[size_t(t)] = 0;
          --left;
          attach.clear();
          int joint = t;
          for (; S.tree_stamp[size_t(joint)] != S.gen; joint = S.parent[size_t(joint)]) {
            attach.push_back(joint);
            edges.emplace_back(std::min(S.parent[size_t(joint)], joint), std::max(S.parent[size_t(joint)], joint));
          }
          // from the tree outward: each new tile is a source at a share of its way from the driver (Prim-Dijkstra), so
          // a far sink joins near the driver's side of the tree and not at the end of a long chain
          for (int prev = joint; !attach.empty(); attach.pop_back()) {
            const int q = attach.back();
            const bool h = g.row(prev) == g.row(q);
            S.reach[size_t(q)] = S.reach[size_t(prev)] + (h ? step_h : step_v) + edge_toll(std::min(prev, q), h);
            S.tree_stamp[size_t(q)] = S.gen;
            tree_tiles.push_back(q);
            S.dist[size_t(q)] = path_share * S.reach[size_t(q)];
            S.parent[size_t(q)] = -1;
            push(S.dist[size_t(q)] + heuristic(q), -S.dist[size_t(q)], q, left);
            ++out.search_pushes;
            prev = q;
          }
          continue;
        }
        const int c = g.col(t), r = g.row(t);
        // the four neighbors: (tile, edge key tile, h)
        const std::array<std::array<int, 3>, 4> nb{
            {{c + 1 <= c1 ? t + 1 : -1, t, 1},
             {c - 1 >= c0 ? t - 1 : -1, t - 1, 1},
             {r + 1 <= r1 ? t + g.cols : -1, t, 0},
             {r - 1 >= r0 ? t - g.cols : -1, t - g.cols, 0}}
        };
        for (const auto& [q, e, h] : nb) {
          if (q < 0 || (S.stamp[size_t(q)] == S.gen && S.tree_stamp[size_t(q)] == S.gen)) {
            continue;
          }
          const double cost = edge_cost(e, h, allow_over);
          if (!std::isfinite(cost)) {
            continue;  // no tracks at all, or no room and no negotiation
          }
          const double nd = dd + cost;
          if (S.stamp[size_t(q)] != S.gen || nd < S.dist[size_t(q)]) {
            S.stamp[size_t(q)] = S.gen;
            S.dist[size_t(q)] = nd;
            S.parent[size_t(q)] = t;
            push(nd + heuristic(q), -nd, q, left);
            ++out.search_pushes;
          }
        }
      }
    }
    for (int t : net.endpoints) {  // a net given up leaves no pending marks behind
      pend[size_t(t)] = 0;
    }
    tree.last_attempt_pops = out.search_pops - initial_pops;
    tree.search_pops += tree.last_attempt_pops;
    if (direct && (left || cost_of(edges) >= cost_of(direct->edges))) {
      return keep_direct();
    }
    if (left) {
      // Even a tree whose bounding box fits the maze budget can exhaust it on detours or
      // repeated frontier updates. No partial path has been charged to the capacity grid.
      if (limited && pattern_seed && !pattern_first && pattern_fits && try_pattern()) {
        return true;
      }
      tree.search_limited = limited;
      return false;
    }
    tree.routed = true;
    tree.maze = true;
    tree.edges = std::move(edges);
    charge_tree(tree, 1);
    return true;
  };
  // Reserve unchanged nets before searching the moved pins. Recompute any tree whose tracks
  // no longer fit, for example when a newly fixed clock wire has taken one of its tracks.
  const auto reserve_unchanged = [&](size_t k) {
    const auto* hint = nets[k].retained;
    if (!hint) {
      const auto* before = nets[k].before;
      if (!before || std::ranges::any_of(before->edges, [&](const auto& edge) {
            const auto [a, b] = edge;
            const bool h = g.row(a) == g.row(b);
            return (h ? use_h : use_v)[size_t(a)] >= (h ? lim_h : lim_v)[size_t(a)];
          })) {
        return false;
      }
      auto& tree = out.trees[k];
      tree = *before;
      const auto& pins = nets[k].pin_xy;
      const auto& steiner = tree.steiner;
      if (!std::ranges::equal(steiner.terminals, pins, [&](size_t v, const auto& pin) { return steiner.locations[v] == pin; })) {
        tree.steiner = {};  // a pin moved inside its tile
      }
      charge_tree(tree, 1);
      return true;
    }
    for (size_t e = 0; e < hint->edges.size(); e += 2) {
      const int a = hint->edges[e], b = hint->edges[e + 1];
      const bool h = g.row(a) == g.row(b);
      if ((h ? use_h : use_v)[a] >= (h ? lim_h : lim_v)[a]) {
        return false;
      }
    }
    auto& tree = out.trees[k];
    tree.routed = true;
    tree.maze = hint->tree_xy.empty() && !hint->edges.empty();
    tree.no_pattern = hint->no_pattern;
    for (size_t e = 0; e < hint->edges.size(); e += 2) {
      tree.edges.emplace_back(hint->edges[e], hint->edges[e + 1]);
    }
    // Physical pins can move inside a tile. Only forward a pin-level tree that still lands on them.
    if (!hint->tree_pins.empty() && hint->tree_pins.size() == nets[k].pin_xy.size()) {
      bool same = true;
      for (size_t i = 0; same && i < hint->tree_pins.size(); ++i) {
        const size_t v = hint->tree_pins[i].vertex;
        same = v < hint->tree_xy.size() / 2 && nets[k].pin_xy[i] == std::pair(hint->tree_xy[2 * v], hint->tree_xy[2 * v + 1]);
      }
      if (same) {
        for (size_t v = 0; v < hint->tree_xy.size(); v += 2) {
          tree.steiner.locations.emplace_back(hint->tree_xy[v], hint->tree_xy[v + 1]);
        }
        for (size_t e = 0; e < hint->tree_edges.size(); e += 2) {
          tree.steiner.edges.emplace_back(hint->tree_edges[e], hint->tree_edges[e + 1]);
        }
        for (const auto& p : hint->tree_pins) {
          tree.steiner.terminals.push_back(p.vertex);
        }
      }
    }
    charge_tree(tree, 1);
    return true;
  };
  std::erase_if(order, reserve_unchanged);
  if (order.size() < nets.size()) {
    std::fprintf(stderr, "legroute: retained %zu net guides, searching %zu changed or conflicting nets\n", nets.size() - order.size(), order.size());
  }
  for (const size_t k : order) {
    route_one(k, rounds > 0);
  }
  // negotiation: the nets through an edge over its room reroute under the raised cost, until no edge is over
  const auto overused = [&](const Global_tree& tree) {
    return std::ranges::any_of(tree.edges, [&](const auto& edge) {
      const auto [a, b] = edge;
      const bool h = g.row(a) == g.row(b);
      return (h ? use_h : use_v)[size_t(a)] > (h ? lim_h : lim_v)[size_t(a)];
    });
  };
  // Three rounds in a row that leave the overflow (in tracks) within 2% of the best round so far have stalled: the
  // history costs had their chance to open detours, the rest is structural (macro channels, pin edges) and more
  // rounds only burn the per-net search budgets again.
  size_t best_over_tracks = std::numeric_limits<size_t>::max();
  unsigned flat_rounds = 0;
  std::vector<char> rip(nets.size());
  // When overflow stalls, widen the window for a repeatedly ripped-up net so it can detour around the congested edge.
  std::vector<uint8_t> window(nets.size(), uint8_t(std::min(rip_window, 2u))), ripped(nets.size());
  // Negotiated costs can move more demand onto other edges. Remember the trees changed
  // since the best complete assignment, including when a per-net retry exhausts its budget.
  std::unordered_map<size_t, Global_tree> best_trees;
  size_t best_overflow = std::numeric_limits<size_t>::max();
  std::optional<size_t> cut_floor;
  const auto restore = [&](size_t k, Global_tree&& saved) {
    auto& tree = out.trees[k];
    saved.search_attempts = tree.search_attempts;
    saved.search_pops = tree.search_pops;
    saved.last_attempt_pops = tree.last_attempt_pops;
    tree = std::move(saved);
    charge_tree(tree, 1);
  };
  for (unsigned round = 1; round <= rounds; ++round) {
    size_t over_edges = 0, over_tracks = 0;
    for (size_t t = 0; t < N; ++t) {
      if (use_h[t] > lim_h[t]) {
        hist_h[t] += double(use_h[t] - lim_h[t]) / double(std::max(1, lim_h[t]));
        ++over_edges;
        over_tracks += size_t(use_h[t] - lim_h[t]);
      }
      if (use_v[t] > lim_v[t]) {
        hist_v[t] += double(use_v[t] - lim_v[t]) / double(std::max(1, lim_v[t]));
        ++over_edges;
        over_tracks += size_t(use_v[t] - lim_v[t]);
      }
    }
    // Once a full rip-up makes overflow materially worse, distinguish a missing
    // detour from a placement whose terminal cut already exceeds its track supply.
    if (pattern_seed && round > 1 && double(over_tracks) > 1.02 * double(best_overflow)) {
      if (!cut_floor) {
        std::vector<long> column_tracks(g.cols), row_tracks(g.rows);
        for (size_t t = 0; t < N; ++t) {
          column_tracks[g.col(int(t))] += lim_h[t];
          row_tracks[g.row(int(t))] += lim_v[t];
        }
        cut_floor = box_cuts(column_tracks, row_tracks, bounds).minimum_overflow;
      }
      if (*cut_floor) {
        out.stalled = true;
        break;
      }
    }
    if (over_tracks <= best_overflow) {
      best_overflow = over_tracks;
      best_trees.clear();
    }
    if (over_edges == 0) {
      break;
    }
    if (double(over_tracks) <= .98 * double(best_over_tracks)) {
      best_over_tracks = over_tracks;
      flat_rounds = 0;
    } else if (++flat_rounds >= 3) {
      out.stalled = true;
      break;
    }
    out.rounds = round;
    pres = std::min(pres * 2, 4096.0);
    for (size_t k = 0; k < nets.size(); ++k) {
      rip[k] = overused(out.trees[k]);
      if (rip[k] && ripped[k] && flat_rounds && window[k] < 2) {
        ++window[k];
      }
      ripped[k] = rip[k];
    }
    for (const size_t k : order) {
      if (rip[k]) {
        charge_tree(out.trees[k], -1);
      }
    }
    for (const size_t k : order) {
      if (rip[k]) {
        auto& tree = out.trees[k];
        auto original = std::move(tree);
        if (!route_one(k, true, 0., int(window[k]))) {
          // A bounded search can fail on a connected net. Keep its original
          // reservation and retain all search work in the report.
          restore(k, std::move(original));
        } else if (pattern_seed) {
          best_trees.try_emplace(k, std::move(original));
        }
      }
    }
  }
  if (!best_trees.empty()) {
    size_t final_overflow = 0;
    for (size_t t = 0; t < N; ++t) {
      final_overflow += std::max(0, use_h[t] - lim_h[t]) + std::max(0, use_v[t] - lim_v[t]);
    }
    if (final_overflow > best_overflow) {
      for (auto& [k, saved] : best_trees) {
        charge_tree(out.trees[k], -1);
        restore(k, std::move(saved));
      }
    }
  }
  if (pattern_seed && out.rounds) {
    // Price replacement paths against all other committed trees. All accepted
    // paths span their rectangle without a detour and strictly reduce overflow.
    Monotone_search search;
    for (const size_t k : order) {
      auto& tree = out.trees[k];
      const auto& pins = nets[k].endpoints;
      if (pins.size() != 2 || !tree.routed || !overused(tree)) {
        continue;
      }
      charge_tree(tree, -1);
      toll = toll_of(nets[k]);
      const auto at_capacity = [&](int a, bool h) { return (h ? use_h : use_v)[a] >= (h ? lim_h : lim_v)[a]; };
      const int excess
          = int(std::ranges::count_if(tree.edges, [&](const auto& edge) { return at_capacity(edge.first, g.row(edge.first) == g.row(edge.second)); }));
      const auto price = [&](int a, bool h) { return std::pair{int(at_capacity(a, h)), edge_cost(a, h, true)}; };
      if (search.improve(g, pins[0], pins[1], excess, pattern_budget, price, tree.edges)) {
        tree.steiner = {};
        tree.maze = true;
        tree.no_pattern = false;
        ++out.monotone_reroutes;
      }
      charge_tree(tree, 1);
    }
    out.monotone_cells = search.cells;
  }
  if (rescue_pops > net_pops && net_pops) {
    // The final rescue (deterministic, counted): a net whose maze ran out of its pops is no evidence of missing
    // capacity (a wide broadcast over a large box, or a long detour round a macro, can need more pops than the per-net
    // budget with every edge free). Each such net is searched once more with rescue_pops, against all committed trees
    // and their real limits (over-limit edges cost but stay open, and any overflow it takes is counted below).
    pop_limit = rescue_pops;
    for (const size_t k : order) {
      if (out.trees[k].routed || !out.trees[k].search_limited) {
        continue;
      }
      ++out.rescue_attempts;
      out.rescue_connected += route_one(k, true);
    }
    pop_limit = net_pops;
  }
  if (out.rounds) {
    // On an edge with many tracks the negotiation prices only the last nets of the order out, and these may have no
    // other way. What is still over its room now lets go, one at a time, of the net with the shortest detour over free
    // tracks, the least critical ones first. Nets that kept an earlier way take part. This can only lower the overflow.
    const auto over = [&](int a, bool h) { return (h ? use_h : use_v)[size_t(a)] > (h ? lim_h : lim_v)[size_t(a)]; };
    const auto length = [&](const Global_tree& tree) {  // with the toll of the net searched last
      double sum = 0;
      for (const auto& [a, b] : tree.edges) {
        const bool h = g.row(a) == g.row(b);
        sum += edge_toll(a, h) + (h ? step_h : step_v);
      }
      return sum;
    };
    const auto detour = [&](size_t k, int grow) -> std::optional<Global_tree> {  // the way it had, if there is another one
      auto original = std::move(out.trees[k]);
      charge_tree(original, -1);
      if (route_one(k, false, 0., grow, grow)) {
        return original;
      }
      restore(k, std::move(original));
      return std::nullopt;
    };
    const auto work = [&] { return out.search_pops + out.pattern_work; };
    const size_t work_limit = net_pops ? work() + 10 * net_pops : std::numeric_limits<size_t>::max();
    const size_t search_limited = out.search_limited;  // a net that finds no detour within its budget still has its way
    for (int grow = 0; grow < 3; ++grow) {             // short detours for every edge before wider searches for any
      std::map<std::pair<int, bool>, std::vector<size_t>> full;
      for (size_t k = 0; k < nets.size(); ++k) {
        for (const auto& [a, b] : out.trees[k].edges) {
          if (const bool h = g.row(a) == g.row(b); over(a, h)) {
            full[{a, h}].push_back(k);
          }
        }
      }
      for (const auto& [edge, on_edge] : full) {
        const auto [a, h] = edge;
        std::vector<std::tuple<double, double, size_t>> offers;  // criticality, added length, net
        for (const size_t k : on_edge) {
          if (!over(a, h) || work() >= work_limit) {
            break;
          }
          auto& tree = out.trees[k];
          if (std::ranges::none_of(tree.edges, [&](const auto& e) { return e.first == a && (g.row(e.second) == g.row(a)) == h; })) {
            continue;  // gone with an earlier edge
          }
          if (auto original = detour(k, grow)) {
            offers.emplace_back(nets[k].crit, length(tree) - length(*original), k);
            charge_tree(tree, -1);
            restore(k, std::move(*original));
          }
        }
        std::ranges::sort(offers);
        for (const auto& offer : offers) {
          if (!over(a, h)) {
            break;
          }
          out.detours += detour(std::get<2>(offer), grow).has_value();
        }
      }
    }
    out.search_limited = search_limited;
  }
  // A whole-tree detour can fail when some other branch needs a full edge. Bypass one
  // overused edge per tree via the adjacent row or column, least critical nets first.
  // Two new vertices keep the tree acyclic. Only use spare tracks on all three sides.
  if (pattern_seed && margin_tiles && rounds && (out.rounds || out.rescue_connected)) {
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
      auto& tree = out.trees[*it];
      if (tree.edges.size() + 3 > pattern_budget || !overused(tree)) {
        continue;
      }
      ++S.gen;
      for (const auto& [a, b] : tree.edges) {
        S.tree_stamp[a] = S.tree_stamp[b] = S.gen;
      }
      toll = toll_of(nets[*it]);
      for (auto& edge : tree.edges) {
        const auto [a, b] = edge;
        const bool h = g.row(a) == g.row(b);
        if ((h ? use_h : use_v)[a] <= (h ? lim_h : lim_v)[a]) {
          continue;
        }
        double best = INFINITY;
        int shift = 0;
        for (const int side : {-1, 1}) {
          const int line = (h ? g.row(a) : g.col(a)) + side;
          if (line < 0 || line >= (h ? g.rows : g.cols)) {
            continue;
          }
          const int step = side * (h ? g.cols : 1);
          if (S.tree_stamp[a + step] == S.gen || S.tree_stamp[b + step] == S.gen) {
            continue;
          }
          const int off = std::min(step, 0);
          const double cost = edge_cost(a + off, !h, false) + edge_cost(a + step, h, false) + edge_cost(b + off, !h, false);
          if (cost < best) {
            best = cost;
            shift = step;
          }
        }
        if (shift) {
          --(h ? use_h : use_v)[a];
          ++(h ? use_h : use_v)[a + shift];
          ++(h ? use_v : use_h)[std::min(a, a + shift)];
          ++(h ? use_v : use_h)[std::min(b, b + shift)];
          edge = {a + shift, b + shift};
          tree.edges.push_back(std::minmax(a, a + shift));
          tree.edges.push_back(std::minmax(b, b + shift));
          tree.steiner = {};
          tree.maze = true;
          tree.no_pattern = false;
          ++out.detours;
          break;
        }
      }
    }
  }
  if (out.detours) {
    std::fprintf(stderr, "legroute: %zu detours off full edges\n", out.detours);
  }
  for (size_t k = 0; k < nets.size(); ++k) {
    out.unrouted += !out.trees[k].routed;
    out.topology_disconnected += out.trees[k].topology_disconnected;
  }
  for (size_t t = 0; t < N; ++t) {
    for (int h : {1, 0}) {
      const int lim = (h ? lim_h : lim_v)[t], use = (h ? use_h : use_v)[t];
      const int over = use - lim;
      if (over > 0) {
        ++out.overflow_edges;
        ++(h ? out.overflow_edges_h : out.overflow_edges_v);
        out.overflow_tracks += size_t(over);
        (h ? out.overflow_tracks_h : out.overflow_tracks_v) += size_t(over);
      }
    }
  }
  out.seconds = seconds_since(start);
  return out;
}
}  // namespace livehd::placement::lr
