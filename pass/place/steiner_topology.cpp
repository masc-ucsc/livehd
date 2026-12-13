// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "steiner_topology.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <queue>
#include <stdexcept>
#include <string>
#include <tuple>

#include "absl/container/inlined_vector.h"
#include "inou/lefdef/index_union_find.hpp"
#include "thirdparty/flute/flute.hpp"
namespace livehd::placement {
void initialize_flute_tables() {
  static std::once_flag once;
  // Tables are compiled into the FLUTE library: no runtime data files.
  std::call_once(once, [] { flute::readLUT_embedded(); });
}

Steiner_topology steiner_topology(const std::vector<Steiner_location>& pins) {
  if (pins.empty()) {
    throw std::invalid_argument("Steiner topology requires pins");
  }
  constexpr auto limit = std::numeric_limits<int>::max() / 4;
  for (const auto& p : pins) {
    if (p.first < -limit || p.first > limit || p.second < -limit || p.second > limit) {
      throw std::invalid_argument("coordinates exceed FLUTE integer range");
    }
  }
  // Pin locations are numbered in ascending (x, y) order; a pin's terminal is its location's index.
  Steiner_topology out;
  out.locations.assign(pins.begin(), pins.end());
  std::sort(out.locations.begin(), out.locations.end());
  out.locations.erase(std::unique(out.locations.begin(), out.locations.end()), out.locations.end());
  const size_t distinct = out.locations.size();
  if (distinct > 1000) {
    throw std::invalid_argument("Steiner topology exceeds FLUTE degree limit");
  }
  std::vector<int> xs, ys;
  xs.reserve(distinct);
  ys.reserve(distinct);
  for (const auto& p : out.locations) {
    xs.push_back(p.first);
    ys.push_back(p.second);
  }
  out.terminals.reserve(pins.size());
  for (const auto& p : pins) {
    out.terminals.push_back(std::lower_bound(out.locations.begin(), out.locations.end(), p) - out.locations.begin());
  }
  if (distinct == 1) {
    return out;
  }
  initialize_flute_tables();
  auto tree = flute::flute(xs.size(), xs.data(), ys.data(), 3);
  // Keep ownership across allocations/validation failures below.
  std::unique_ptr<flute::Branch, decltype(&std::free)> branches(tree.branch, &std::free);
  if (!branches || tree.deg != static_cast<int>(xs.size())) {
    throw std::runtime_error("invalid FLUTE topology");
  }
  // Steiner points take the next indices in the order the branches first name them.
  std::vector<std::pair<Steiner_location, size_t>> added;  // sorted by location
  const auto vertex = [&](Steiner_location p) -> size_t {
    const auto pins_end = out.locations.begin() + distinct;
    if (const auto it = std::lower_bound(out.locations.begin(), pins_end, p); it != pins_end && *it == p) {
      return it - out.locations.begin();
    }
    const auto at = std::lower_bound(added.begin(), added.end(), p, [](const auto& entry, const Steiner_location& key) { return entry.first < key; });
    if (at != added.end() && at->first == p) {
      return at->second;
    }
    const size_t index = out.locations.size();
    added.insert(at, {p, index});
    out.locations.push_back(p);
    return index;
  };
  for (int i = 0; i < 2 * tree.deg - 2; ++i) {
    const auto& a = tree.branch[i];
    if (a.n < 0 || a.n >= 2 * tree.deg - 2) {
      throw std::runtime_error("invalid FLUTE branch index");
    }
    const auto& b = tree.branch[a.n];
    const auto ai = vertex({a.x, a.y}), bi = vertex({b.x, b.y});
    if (ai != bi) {
      out.edges.emplace_back(std::min(ai, bi), std::max(ai, bi));
    }
  }
  std::sort(out.edges.begin(), out.edges.end());
  out.edges.erase(std::unique(out.edges.begin(), out.edges.end()), out.edges.end());
  // Zero-length branch coalescing must leave a tree for RC traversal.
  physical::Index_union_find connected(out.locations.size());
  std::erase_if(out.edges, [&](const auto& edge) { return !connected.merge(edge.first, edge.second); });
  if (out.edges.size() + 1 != out.locations.size()) {
    throw std::runtime_error("disconnected FLUTE topology");
  }
  return out;
}

namespace {
// Per-thread working storage of the timing tree. Placement and routing build millions of small trees; each one reuses
// the capacity the previous one left instead of allocating its lists again (detail::thread_scratch). Nothing here calls
// back into a user of the same storage, and every call resets what it reads.
struct Neighbor_scratch {
  std::vector<uint32_t> order;
  std::vector<int64_t> upper_right, upper_left, xs;
  std::vector<size_t> x_rank, tree;
  std::vector<std::pair<uint32_t, uint32_t>> found;  // (location, neighbor) in discovery order
};
// Visibility lists and searches can grow quadratically on a pathological net. Such a net must not leave that storage
// behind for the life of the thread.
template <class T>
void release_if_large(std::vector<T>& v) {
  if (v.capacity() > (size_t{1} << 16)) {
    std::vector<T>().swap(v);
  }
}

using Timing_search = std::tuple<float, size_t, size_t, int64_t, size_t>;
struct Timing_candidate {
  int64_t gain;
  Steiner_location point;
  size_t node, first, second, generation;
  bool operator<(const Timing_candidate& other) const { return std::tie(gain, point, node) < std::tie(other.gain, other.point, other.node); }
};
struct Timing_scratch {
  detail::Timing_neighbors neighbors;
  // Binary heaps kept exactly as std::priority_queue keeps them (push_heap/pop_heap on a vector).
  std::vector<Timing_search> search;
  std::vector<Timing_candidate> candidates;
  std::vector<float> weights;
  std::vector<size_t> generations;
  std::vector<char> visited;
  std::vector<absl::InlinedVector<uint32_t, 4>> adjacent;  // a tree node rarely has more than four branches
};
}  // namespace

void detail::timing_neighbors(const std::vector<Steiner_location>& locations, Timing_neighbors& out) {
  const size_t count = locations.size();
  auto& scratch = thread_scratch<Neighbor_scratch>();
  auto& found = scratch.found;
  auto& order = scratch.order;
  found.clear();
  order.resize(count);
  std::iota(order.begin(), order.end(), 0U);
  const auto by_row
      = [&](uint32_t a, uint32_t b) { return std::pair{locations[a].second, locations[a].first} < std::pair{locations[b].second, locations[b].first}; };
  // Linear scans have lower setup cost on small nets; indexed queries pay off
  // only once the quadratic scan dominates. This changes no neighbor choices.
  if (count <= 512) {
    std::sort(order.begin(), order.end(), by_row);
    auto& upper_right = scratch.upper_right;
    auto& upper_left = scratch.upper_left;
    upper_right.assign(count, std::numeric_limits<int64_t>::max());
    upper_left.assign(count, std::numeric_limits<int64_t>::min());
    for (size_t idx = 0; idx < count; ++idx) {
      const auto n = order[idx];
      const auto x = locations[n].first;
      for (size_t i = 0; i < idx; ++i) {
        const auto below = order[i];
        const auto bx = locations[below].first;
        if (bx <= x && x < upper_right[below]) {
          found.emplace_back(below, n);
          upper_right[below] = x;
        } else if (upper_left[below] < x && x < bx) {
          found.emplace_back(below, n);
          upper_left[below] = x;
        }
      }
      int64_t right = std::numeric_limits<int64_t>::max(), left = std::numeric_limits<int64_t>::min();
      for (size_t i = idx; i > 0; --i) {
        const auto below = order[i - 1];
        const auto bx = locations[below].first;
        if (x <= bx && bx < right) {
          found.emplace_back(n, below);
          right = bx;
        } else if (left < bx && bx < x) {
          found.emplace_back(n, below);
          left = bx;
        }
      }
    }
  } else {
    auto& xs = scratch.xs;
    auto& x_rank = scratch.x_rank;
    xs.clear();
    for (const auto& p : locations) {
      xs.push_back(p.first);
    }
    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
    x_rank.resize(count);
    for (size_t i = 0; i < count; ++i) {
      x_rank[i] = std::lower_bound(xs.begin(), xs.end(), locations[i].first) - xs.begin();
    }
    std::sort(order.begin(), order.end(), by_row);
    size_t base = 1;
    while (base < xs.size()) {
      base *= 2;
    }
    auto& tree = scratch.tree;
    tree.assign(2 * base, 0);
    const auto latest = [&](size_t left, size_t right) {
      size_t stamp = 0;
      for (left += base, right += base; left < right; left /= 2, right /= 2) {
        if (left & 1) {
          stamp = std::max(stamp, tree[left++]);
        }
        if (right & 1) {
          stamp = std::max(stamp, tree[--right]);
        }
      }
      return stamp;
    };
    // Separated rows can expose quadratically many visible pairs. Preserve
    // previous inputs exactly, but bound work before trying a spatial fallback
    // on larger nets. Count both directed sweeps in the budget.
    size_t visible_edges = 0;
    const size_t edge_budget = count <= 1000 ? std::numeric_limits<size_t>::max() : 64 * count;
    for (bool reverse : {false, true}) {
      std::fill(tree.begin(), tree.end(), 0);
      for (size_t step = 0; step < count; ++step) {
        const uint32_t n = order[reverse ? count - step - 1 : step];
        const size_t x = x_rank[n];
        size_t left = latest(0, x), right = latest(x, xs.size());
        // The newest visible point in each quadrant bounds the next query.
        // Merge the quadrants by sweep time, reproducing the old scan's order.
        while (left || right) {
          const size_t stamp = std::max(left, right);
          const uint32_t other = order[reverse ? count - stamp : stamp - 1];
          if (++visible_edges > edge_budget) {
            throw std::length_error("timing Steiner visibility exceeds work bound");
          }
          found.emplace_back(n, other);
          if (left > right) {
            left = latest(x_rank[other] + 1, x);
          } else {
            right = latest(x, x_rank[other]);
          }
        }
        size_t node = base + x;
        tree[node] = step + 1;
        while ((node /= 2) != 0) {
          tree[node] = std::max(tree[2 * node], tree[2 * node + 1]);
        }
      }
    }
  }
  // Group by location with a stable counting sort: each list keeps its discovery order.
  auto& offsets = out.offsets;
  offsets.assign(count + 1, 0);
  for (const auto& entry : found) {
    ++offsets[entry.first + 1];
  }
  for (size_t n = 0; n < count; ++n) {
    offsets[n + 1] += offsets[n];
  }
  out.data.resize(found.size());
  for (const auto& [n, other] : found) {
    out.data[offsets[n]++] = other;
  }
  for (size_t n = count; n > 0; --n) {
    offsets[n] = offsets[n - 1];
  }
  offsets[0] = 0;
  release_if_large(found);
}

detail::Timing_neighbors detail::timing_neighbors(const std::vector<Steiner_location>& locations) {
  Timing_neighbors out;
  timing_neighbors(locations, out);
  return out;
}

void timing_steiner_topology(const std::vector<Steiner_location>& pins, size_t driver, Steiner_topology& out) {
  if (driver >= pins.size()) {
    throw std::invalid_argument("timing Steiner topology requires a valid driver");
  }
  constexpr auto limit = std::numeric_limits<int>::max() / 4;
  for (const auto& p : pins) {
    if (p.first < -limit || p.first > limit || p.second < -limit || p.second > limit) {
      throw std::invalid_argument("coordinates exceed Steiner integer range");
    }
  }
  // Pin locations are numbered in ascending (x, y) order; a pin's terminal is its location's index.
  out.locations.assign(pins.begin(), pins.end());
  std::sort(out.locations.begin(), out.locations.end());
  out.locations.erase(std::unique(out.locations.begin(), out.locations.end()), out.locations.end());
  out.terminals.clear();
  out.edges.clear();
  out.terminals.reserve(pins.size());
  for (const auto& p : pins) {
    out.terminals.push_back(std::lower_bound(out.locations.begin(), out.locations.end(), p) - out.locations.begin());
  }
  const size_t count = out.locations.size();
  if (count == 1) {
    return;
  }
  const auto distance = [&](size_t a, size_t b) {
    return std::abs(out.locations[a].first - out.locations[b].first) + std::abs(out.locations[a].second - out.locations[b].second);
  };
  auto& scratch = detail::thread_scratch<Timing_scratch>();
  // Indexed quadrant queries cost O((pins + visible edges) log pins), rather
  // than scanning every earlier pin, without changing neighbor or tie order.
  const auto& neighbors = scratch.neighbors;
  detail::timing_neighbors(out.locations, scratch.neighbors);
  // Alpha weights distance already traveled from the driver. An unrooted
  // minimum-length tree can leave distant sinks behind long shared RC trunks.
  // The 0.3 balance matches the placement estimator used for independent STA.
  auto& search = scratch.search;
  search.clear();
  const auto push_search = [&](float cost, size_t parent, size_t node, int64_t length, size_t generation) {
    search.emplace_back(cost, parent, node, length, generation);
    std::push_heap(search.begin(), search.end(), std::greater<Timing_search>{});
  };
  auto& weights = scratch.weights;
  auto& generations = scratch.generations;
  auto& visited = scratch.visited;
  auto& adjacent = scratch.adjacent;
  weights.assign(count, std::numeric_limits<float>::infinity());
  generations.assign(count, 0);
  visited.assign(count, 0);
  adjacent.clear();
  adjacent.resize(count);
  const auto connect = [&](size_t a, size_t b) {
    adjacent[a].push_back(uint32_t(b));
    adjacent[b].push_back(uint32_t(a));
  };
  const size_t root = out.terminals[driver];
  weights[root] = 0;
  push_search(0, root, root, 0, 0);
  size_t reached = 0;
  while (!search.empty()) {
    std::pop_heap(search.begin(), search.end(), std::greater<Timing_search>{});
    const auto [weight, parent, node, length, generation] = search.back();
    search.pop_back();
    if (visited[node] || generation != generations[node]) {
      continue;
    }
    visited[node] = 1;
    ++reached;
    if (node != root) {
      connect(parent, node);
    }
    for (const size_t next : neighbors[node]) {
      if (visited[next]) {
        continue;
      }
      const auto edge_length = distance(node, next);
      const float cost = edge_length + 0.3F * length;
      if (cost <= weights[next]) {
        weights[next] = cost;
        push_search(cost, node, next, length + edge_length, ++generations[next]);
      }
    }
  }
  if (reached != count) {
    throw std::logic_error("disconnected timing Steiner neighbor graph");
  }
  // Share the longest common rectilinear portion of two incident branches.
  // This never increases driver-to-sink path length and reduces wire load.
  auto& candidates = scratch.candidates;
  candidates.clear();
  generations.assign(count, 0);
  size_t branch_work = 0;
  const size_t branch_budget = count <= 1000 ? std::numeric_limits<size_t>::max() : 1024 * count;
  const auto refresh = [&](size_t node) {
    const auto center = out.locations[node];
    Timing_candidate best{0, center, node, node, node, ++generations[node]};
    const auto& links = adjacent[node];
    for (size_t i = links.size(); i > 0; --i) {
      const auto a = out.locations[links[i - 1]];
      for (size_t j = i - 1; j > 0; --j) {
        if (++branch_work > branch_budget) {
          throw std::length_error("timing Steiner branch sharing exceeds work bound");
        }
        const auto b = out.locations[links[j - 1]];
        const Steiner_location point{std::clamp(center.first, std::min(a.first, b.first), std::max(a.first, b.first)),
                                     std::clamp(center.second, std::min(a.second, b.second), std::max(a.second, b.second))};
        const auto gain = std::abs(point.first - center.first) + std::abs(point.second - center.second);
        if (gain > best.gain) {
          best.gain = gain;
          best.point = point;
          best.first = links[i - 1];
          best.second = links[j - 1];
        }
      }
    }
    if (best.gain > 0) {
      candidates.push_back(best);
      std::push_heap(candidates.begin(), candidates.end());
    }
  };
  for (size_t node = 0; node < count; ++node) {
    refresh(node);
  }
  const auto unlink = [&](size_t a, size_t b) {
    auto& links = adjacent[a];
    links.erase(std::remove(links.begin(), links.end(), uint32_t(b)), links.end());
  };
  while (!candidates.empty()) {
    std::pop_heap(candidates.begin(), candidates.end());
    const auto best = candidates.back();
    candidates.pop_back();
    if (best.generation != generations[best.node]) {
      continue;
    }
    size_t junction = out.locations.size();
    if (best.point == out.locations[best.first]) {
      junction = best.first;
    } else if (best.point == out.locations[best.second]) {
      junction = best.second;
    }
    const bool added = junction == out.locations.size();
    if (added) {
      out.locations.push_back(best.point);
      adjacent.emplace_back();
      generations.push_back(0);
    }
    for (const auto other : {best.first, best.second}) {
      if (other != junction) {
        unlink(best.node, other);
        unlink(other, best.node);
        connect(junction, other);
      }
    }
    if (added) {
      connect(best.node, junction);
      refresh(junction);
    }
    refresh(best.node);
    refresh(best.first);
    refresh(best.second);
  }
  out.edges.reserve(adjacent.size() - 1);
  for (size_t a = 0; a < adjacent.size(); ++a) {
    for (const size_t b : adjacent[a]) {
      if (a < b) {
        out.edges.emplace_back(a, b);
      }
    }
  }
  release_if_large(scratch.neighbors.data);
  release_if_large(search);
  release_if_large(candidates);
  if (out.edges.size() + 1 != out.locations.size()) {
    throw std::logic_error("invalid timing Steiner topology");
  }
}

Steiner_topology timing_steiner_topology(const std::vector<Steiner_location>& pins, size_t driver) {
  Steiner_topology out;
  timing_steiner_topology(pins, driver, out);
  return out;
}

static Steiner_tree build_steiner_tree(const std::vector<Point>& points) {
  if (points.empty() || points.size() > std::numeric_limits<unsigned>::max() / 4) {
    throw std::invalid_argument("invalid Steiner terminal count");
  }
  Steiner_tree result;
  std::map<std::pair<int, int>, unsigned> indices;
  const auto vertex = [&](Point p) {
    if (!std::isfinite(p.first) || !std::isfinite(p.second) || std::abs(p.first) > std::numeric_limits<int>::max() / 4.0
        || std::abs(p.second) > std::numeric_limits<int>::max() / 4.0) {
      throw std::invalid_argument("invalid Steiner coordinate");
    }
    const auto key = std::pair{int(std::llround(p.first)), int(std::llround(p.second))};
    const auto [it, added] = indices.emplace(key, result.points.size());
    if (added) {
      result.points.emplace_back(key.first, key.second);
    }
    return it->second;
  };
  for (const auto& p : points) {
    result.terminals.push_back(vertex(p));
  }
  if (indices.size() == 1) {
    return result;
  }
  if (indices.size() > 1000) {
    // FLUTE has a bounded degree. A deterministic spatial tree keeps large nets
    // repairable without passing an unsupported degree to FLUTE. Median splits
    // bound depth and avoid the quadratic all-pairs search on high-fanout nets.
    std::vector<unsigned> terminals(result.points.size());
    std::iota(terminals.begin(), terminals.end(), 0);
    const auto build = [&](auto&& self, size_t begin, size_t end) -> unsigned {
      if (end - begin == 1) {
        return terminals[begin];
      }
      double xl = std::numeric_limits<double>::infinity(), yl = xl, xh = -xl, yh = -xl;
      for (size_t i = begin; i < end; ++i) {
        const auto p = result.points[terminals[i]];
        xl = std::min(xl, p.first);
        xh = std::max(xh, p.first);
        yl = std::min(yl, p.second);
        yh = std::max(yh, p.second);
      }
      const bool x = xh - xl >= yh - yl;
      const auto mid = begin + (end - begin) / 2;
      std::nth_element(terminals.begin() + begin, terminals.begin() + mid, terminals.begin() + end, [&](unsigned a, unsigned b) {
        const auto pa = result.points[a], pb = result.points[b];
        return x ? std::tie(pa.first, pa.second) < std::tie(pb.first, pb.second) : std::tie(pa.second, pa.first) < std::tie(pb.second, pb.first);
      });
      const auto a = self(self, begin, mid), b = self(self, mid, end);
      const auto hub = vertex({(xl + xh) / 2, (yl + yh) / 2});
      if (a != hub) {
        result.edges.emplace_back(a, hub);
      }
      if (b != hub) {
        result.edges.emplace_back(b, hub);
      }
      return hub;
    };
    build(build, 0, terminals.size());
    // Coincident split points can close a cycle. Retain a spanning tree; all
    // original terminals remain connected and preserve their terminal IDs.
    physical::Index_union_find sets(result.points.size());
    std::erase_if(result.edges, [&](const auto& edge) { return !sets.merge(edge.second, edge.first); });
    return result;
  }
  std::vector<Steiner_location> locations;
  locations.reserve(indices.size());
  for (const auto& [xy, index] : indices) {
    locations.emplace_back(xy.first, xy.second);
  }
  const auto tree = steiner_topology(locations);
  for (const auto& [ai, bi] : tree.edges) {
    const auto& [ax, ay] = tree.locations[ai];
    const auto& [bx, by] = tree.locations[bi];
    const auto a = vertex({double(ax), double(ay)});
    const auto b = vertex({double(bx), double(by)});
    result.edges.emplace_back(a, b);
  }
  return result;
}

// Buffer planning asks for the tree of the same terminal set many times (each candidate plan of a net re-times the same
// groups). The tree is a pure function of its points, so a small per-thread cache of the recent sets returns the
// identical tree without rebuilding it.
Steiner_tree steiner_tree(const std::vector<Point>& points) {
  if (points.size() < 4) {
    return build_steiner_tree(points);
  }
  struct Entry {
    uint64_t hash = 0;
    std::vector<Point> points;
    Steiner_tree tree;
  };
  thread_local std::array<Entry, 16> cache;
  thread_local size_t next = 0;
  uint64_t hash = 14695981039346656037ULL ^ points.size();
  for (const auto& [x, y] : points) {
    hash = (hash ^ std::bit_cast<uint64_t>(x)) * 1099511628211ULL;
    hash = (hash ^ std::bit_cast<uint64_t>(y)) * 1099511628211ULL;
  }
  for (const auto& entry : cache) {
    if (entry.hash == hash && entry.points == points) {
      return entry.tree;
    }
  }
  auto tree = build_steiner_tree(points);
  auto& entry = cache[next++ % cache.size()];
  entry.hash = hash;
  entry.points = points;
  entry.tree = tree;
  return tree;
}
}  // namespace livehd::placement
