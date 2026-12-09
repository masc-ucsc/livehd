// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <queue>
#include <span>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace livehd::gcell {
// Nonnegative loads index the original sink list. Negative loads encode an earlier branch as -1-index.
struct Buffer_branch {
  int tile;
  std::vector<int> loads;
};
struct Buffer_topology {
  std::vector<Buffer_branch> branches;
  std::vector<int> root;
};

// `direct` (per sink, empty: none) marks the sinks that keep the shortest electrical path to the driver: they join no
// fanout stage. Past the reach they get a repeater of their own, shared only with other direct sinks.
inline Buffer_topology cut_buffer_tree(std::span<const std::pair<int, int>> edges, std::span<const int> pins, unsigned fanout, double reach, int columns,
                                       int64_t width, int64_t height, const std::function<bool(int)>& reserve = {}, std::span<const char> direct = {}) {
  Buffer_topology result;
  if (pins.size() < 2 || fanout < 2 || columns <= 0 || reach <= 0) {
    throw std::invalid_argument("invalid global buffer tree");
  }
  struct Load {
    int index, depth;
    double distance;
    bool direct = false;
  };
  struct Vertex {
    std::vector<int> adjacent;
    std::vector<Load> loads;
    int parent = -1;
  };
  std::map<int, Vertex> vertices;
  for (const auto& [a, b] : edges) {
    vertices[a].adjacent.push_back(b);
    vertices[b].adjacent.push_back(a);
  }
  const int root = pins.front();
  vertices[root].parent = root;
  for (size_t i = 1; i < pins.size(); ++i) {
    vertices[pins[i]].loads.push_back({int(i - 1), 0, 0, i - 1 < direct.size() && direct[i - 1] != 0});
  }
  std::vector<int> order{root};
  for (size_t i = 0; i < order.size(); ++i) {
    auto& here = vertices.at(order[i]);
    std::ranges::sort(here.adjacent);
    for (int tile : here.adjacent) {
      auto& child = vertices.at(tile);
      if (child.parent < 0) {
        child.parent = order[i];
        order.push_back(tile);
      }
    }
  }
  if (order.size() != vertices.size()) {
    throw std::invalid_argument("disconnected global buffer tree");
  }
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    const int tile = *it;
    auto& here = vertices.at(tile);
    auto& loads = here.loads;
    const auto available = [&] { return !reserve || reserve(tile); };
    const auto stage = [&](std::span<const Load> group) {
      Buffer_branch branch{tile, {}};
      int depth = 0;
      for (const auto& load : group) {
        branch.loads.push_back(load.index);
        depth = std::max(depth, load.depth);
      }
      result.branches.push_back(std::move(branch));
      return Load{-int(result.branches.size()), depth + 1, 0};
    };
    // Direct loads stay out of the fanout stages below and count against the root's own fanout.
    std::vector<Load> kept;
    std::erase_if(loads, [&](const Load& load) {
      if (load.direct) {
        kept.push_back(load);
      }
      return load.direct;
    });
    if (loads.size() > fanout) {
      // Keep independent branches on the trunk. Combining a deep branch with each
      // side input would produce a chain whose depth tracks the number of gcells.
      std::map<int, std::vector<Load>> levels;
      for (const auto& load : loads) {
        levels[load.depth].push_back(load);
      }
      loads.clear();
      for (auto& [depth, group] : levels) {
        size_t first = 0;
        while (first + fanout <= group.size() && available()) {
          levels[depth + 1].push_back(stage(std::span(group).subspan(first, fanout)));
          first += fanout;
        }
        loads.insert(loads.end(), group.begin() + first, group.end());
      }
    }
    if (tile == root && loads.size() + kept.size() > fanout) {
      const auto later = [](const Load& a, const Load& b) { return std::tuple{a.depth, -a.distance, a.index} > std::tuple{b.depth, -b.distance, b.index}; };
      std::priority_queue<Load, std::vector<Load>, decltype(later)> waiting(later, std::move(loads));
      loads.clear();
      while (waiting.size() + kept.size() > fanout && waiting.size() > 1 && available()) {
        std::vector<Load> group;
        for (unsigned i = 0; i < fanout && !waiting.empty(); ++i) {
          group.push_back(waiting.top());
          waiting.pop();
        }
        waiting.push(stage(group));
      }
      while (!waiting.empty()) {
        loads.push_back(waiting.top());
        waiting.pop();
      }
    }
    loads.insert(loads.end(), kept.begin(), kept.end());
    if (tile == root) {
      for (const auto& load : loads) {
        result.root.push_back(load.index);
      }
      break;
    }
    auto& parent = vertices.at(here.parent);
    const double step = tile / columns == here.parent / columns ? width : height;
    std::vector<Load> at_limit, direct_at_limit;
    for (auto load : loads) {
      if (load.distance > 0 && load.distance + step > reach) {
        (load.direct ? direct_at_limit : at_limit).push_back(load);
      } else {
        load.distance += step;
        parent.loads.push_back(load);
      }
    }
    for (size_t first = 0; first < at_limit.size(); first += fanout) {
      auto group = std::span(at_limit).subspan(first, std::min<size_t>(fanout, at_limit.size() - first));
      if (available()) {
        auto buffered = stage(group);
        buffered.distance = step;
        parent.loads.push_back(buffered);
      } else {
        // Keep the individual sinks until a fork with a site can take them, even several crossings upstream.
        for (auto load : group) {
          load.distance += step;
          parent.loads.push_back(load);
        }
      }
    }
    if (!direct_at_limit.empty()) {
      if (available()) {
        auto repeated = stage(direct_at_limit);
        repeated.distance = step;
        repeated.direct = true;
        parent.loads.push_back(repeated);
      } else {
        for (auto load : direct_at_limit) {
          load.distance += step;
          parent.loads.push_back(load);
        }
      }
    }
  }
  return result;
}
}  // namespace livehd::gcell
