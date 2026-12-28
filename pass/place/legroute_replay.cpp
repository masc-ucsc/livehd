// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "legroute_replay.hpp"

#include <algorithm>
#include <ostream>
#include <stdexcept>
#include <variant>
#include <vector>

namespace livehd::placement {
namespace {
template <class T>
void sort_unique(std::vector<T>& v) {
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
}

// A DEF NEW path starts independently. A via changes layers at the last point
// and a RECT is a patch there. Neither creates a new centerline segment.
void trace_net(const physical::Net& net, const gcell::Hints& grid, std::vector<int>& tiles, std::vector<size_t>& edges) {
  tiles.clear();
  edges.clear();
  for (const auto& wire : net.wires) {
    for (const auto& path : wire.paths) {
      const physical::Route_point* prev = nullptr;
      int from = 0;
      for (const auto& step : path.steps) {
        const auto* p = std::get_if<physical::Route_point>(&step);
        if (!p) {
          continue;
        }
        const int to = grid.gcell_of(p->x, p->y);
        tiles.push_back(to);
        if (prev) {
          const bool vertical = p->y != prev->y;
          if (vertical && p->x != prev->x) {
            throw std::invalid_argument("cannot replay diagonal segment on " + net.name.str());
          }
          const int stride = vertical ? grid.cols : 1;
          for (int t = std::min(from, to); t < std::max(from, to); t += stride) {
            edges.push_back(2 * size_t(t) + vertical);
            tiles.push_back(t);
          }
        }
        prev = p;
        from = to;
      }
    }
  }
  sort_unique(tiles);
  sort_unique(edges);
}
}  // namespace

Legroute_replay replay_routes(const physical::Floorplan& fp, const gcell::Hints& hints, std::ostream& nets) {
  if (hints.empty() || hints.edge_capacity.size() != 2 * size_t(hints.cols) * hints.rows) {
    throw std::invalid_argument("route replay needs a gcell grid with edge capacities");
  }
  Legroute_replay stats;
  std::vector<size_t> demand(hints.edge_capacity.size()), margin(hints.edge_capacity.size() / 2);
  std::vector<int> tiles;
  std::vector<size_t> edges, guide;
  nets << "net\tkind\twired\tcrossings_h\tcrossings_v\tzero_capacity_crossings\tguide_edges\tshared_edges\toutside_margin1_tiles\toutside_margin1_crossings\n";
  for (const auto& net : fp.nets) {
    const auto it = hints.nets.find(net.name.str());
    if (it == hints.nets.end()) {
      ++stats.excluded;
      continue;
    }
    const auto& hint = it->second;
    const bool unresolved = hint.kind == gcell::Hints::unresolved;
    const char* kind = unresolved ? "unresolved" : hint.kind == gcell::Hints::single ? "single" : "routed";
    trace_net(net, hints, tiles, edges);
    size_t v = 0, zero = 0;
    for (const size_t edge : edges) {
      ++demand[edge];
      v += edge % 2;
      zero += hints.edge_capacity[edge] <= 0;
    }
    stats.wired += !tiles.empty();
    stats.unwired += tiles.empty();
    stats.crossings_h += edges.size() - v;
    stats.crossings_v += v;
    stats.zero_capacity_crossings += zero;
    nets << it->first << '\t' << kind << '\t' << int(!tiles.empty()) << '\t' << edges.size() - v << '\t' << v << '\t' << zero;
    if (tiles.empty() || unresolved) {
      nets << "\tNA\tNA\tNA\tNA\n";
      continue;
    }
    ++stats.compared_nets;
    stats.compared_crossings += edges.size();
    guide.clear();
    for (size_t i = 0; i < hint.edges.size(); i += 2) {
      const int a = hint.edges[i], b = hint.edges.at(i + 1);
      guide.push_back(2 * size_t(std::min(a, b)) + (a / hints.cols != b / hints.cols));
    }
    sort_unique(guide);
    // Mark this net's guide and its one-tile Chebyshev margin, as in hint_mask_add.
    // Tag by net so clearing the entire grid for each net is unnecessary.
    for (const int t : hint.gcells) {
      const int x = t % hints.cols, y = t / hints.cols;
      for (int r = std::max(0, y - 1); r <= std::min(hints.rows - 1, y + 1); ++r) {
        for (int c = std::max(0, x - 1); c <= std::min(hints.cols - 1, x + 1); ++c) {
          margin[size_t(r) * hints.cols + c] = stats.compared_nets;
        }
      }
    }
    const auto outside = [&](size_t t) { return margin[t] != stats.compared_nets; };
    const auto off_tiles = std::count_if(tiles.begin(), tiles.end(), outside);
    size_t shared = 0, off_edges = 0;
    for (const size_t e : edges) {
      shared += std::binary_search(guide.begin(), guide.end(), e);
      off_edges += outside(e / 2) || outside(e / 2 + (e % 2 ? hints.cols : 1));
    }
    stats.guide_edges += guide.size();
    stats.shared_edges += shared;
    stats.outside_margin1_nets += off_tiles != 0;
    stats.outside_margin1_crossings += off_edges;
    nets << '\t' << guide.size() << '\t' << shared << '\t' << off_tiles << '\t' << off_edges << '\n';
  }
  for (size_t edge = 0; edge < demand.size(); ++edge) {
    const size_t capacity = size_t(std::max(0, hints.edge_capacity[edge]));
    if (demand[edge] > capacity) {
      ++stats.overflow_edges;
      stats.overflow_tracks += demand[edge] - capacity;
    }
  }
  return stats;
}
}  // namespace livehd::placement
