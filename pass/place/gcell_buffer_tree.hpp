// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <span>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "absl/container/inlined_vector.h"

namespace livehd::gcell {
// Nonnegative loads index the original sink list. Negative loads encode an earlier branch as -1-index.
struct Buffer_branch {
  int tile;
  std::vector<int> loads;
  bool operator==(const Buffer_branch&) const = default;
};
struct Buffer_topology {
  std::vector<Buffer_branch> branches;
  std::vector<int> root;
  bool operator==(const Buffer_topology&) const = default;
};

// `direct` (per sink, empty: none) marks the sinks that keep the shortest electrical path to the driver: they join no
// fanout stage. Past the reach they get a repeater of their own, shared only with other direct sinks. A sink marked 2
// is behind one stage of its own at the root instead, shared with at most three other such sinks: one level for the
// critical sinks while the source drives only that stage's input.
// `reserve` takes the room of a stage at a tile or refuses it. `site` only tells where a stage could stand (empty:
// anywhere). Loads beyond a stretch without sites, such as a macro, get their stage before the stretch when the way over
// it exceeds the reach: the long wire then drives one input and not all of them.
inline Buffer_topology cut_buffer_tree(std::span<const std::pair<int, int>> edges, std::span<const int> pins, unsigned fanout, double reach, int columns,
                                       int64_t width, int64_t height, const std::function<bool(int)>& reserve = {}, std::span<const char> direct = {},
                                       const std::function<bool(int)>& site = {}) {
  Buffer_topology result;
  if (pins.size() < 2 || fanout < 2 || columns <= 0 || reach <= 0) {
    throw std::invalid_argument("invalid global buffer tree");
  }
  struct Load {
    int index, depth;
    double distance;
    char direct = 0;  // 0: in the fanout stages; 1: on the source; 2: behind a root stage of its own
  };
  struct Vertex {
    absl::InlinedVector<Load, 4> loads;  // a route tile mostly passes a few loads up
    int parent = -1;
    uint32_t up = 0;   // the index of the parent tile
    double ahead = 0;  // the wire from this tile up to the next one where a stage could stand, or to the root
  };
  // The route's tiles and the pins' tiles in ascending order; each keeps its neighbors in edge order (flat lists of
  // tile indices, which sort like the tiles).
  std::vector<int> tiles;
  tiles.reserve(2 * edges.size() + pins.size());
  for (const auto& [a, b] : edges) {
    tiles.push_back(a);
    tiles.push_back(b);
  }
  tiles.insert(tiles.end(), pins.begin(), pins.end());
  std::ranges::sort(tiles);
  tiles.erase(std::unique(tiles.begin(), tiles.end()), tiles.end());
  const auto id = [&](int tile) { return uint32_t(std::ranges::lower_bound(tiles, tile) - tiles.begin()); };
  std::vector<uint32_t> offsets(tiles.size() + 1, 0), adjacent(2 * edges.size());
  for (const auto& [a, b] : edges) {
    ++offsets[id(a) + 1];
    ++offsets[id(b) + 1];
  }
  for (size_t i = 0; i < tiles.size(); ++i) {
    offsets[i + 1] += offsets[i];
  }
  for (const auto& [a, b] : edges) {
    const auto ia = id(a), ib = id(b);
    adjacent[offsets[ia]++] = ib;
    adjacent[offsets[ib]++] = ia;
  }
  for (size_t i = tiles.size(); i > 0; --i) {
    offsets[i] = offsets[i - 1];
  }
  offsets[0] = 0;
  std::vector<Vertex> vertices(tiles.size());
  const int root = pins.front();
  vertices[id(root)].parent = root;
  vertices[id(root)].up = id(root);
  for (size_t i = 1; i < pins.size(); ++i) {
    vertices[id(pins[i])].loads.push_back({int(i - 1), 0, 0, i - 1 < direct.size() ? direct[i - 1] : char(0)});
  }
  std::vector<uint32_t> order{id(root)};
  order.reserve(tiles.size());
  for (size_t i = 0; i < order.size(); ++i) {
    const uint32_t at = order[i];
    const auto neighbors = std::span(adjacent).subspan(offsets[at], offsets[at + 1] - offsets[at]);
    std::ranges::sort(neighbors);
    for (const uint32_t next : neighbors) {
      auto& child = vertices[next];
      if (child.parent < 0) {
        child.parent = tiles[at];
        child.up = at;
        child.ahead = tiles[next] / columns == tiles[at] / columns ? width : height;
        if (site && i > 0 && !site(tiles[at])) {
          child.ahead += vertices[at].ahead;
        }
        order.push_back(next);
      }
    }
  }
  if (order.size() != tiles.size()) {
    throw std::invalid_argument("disconnected global buffer tree");
  }
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    const int tile = tiles[*it];
    auto& here = vertices[*it];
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
    loads.erase(std::remove_if(loads.begin(), loads.end(),
                               [&](const Load& load) {
                                 if (load.direct) {
                                   kept.push_back(load);
                                 }
                                 return load.direct != 0;
                               }),
                loads.end());
    if (tile == root) {
      std::vector<Load> critical;
      std::erase_if(kept, [&](const Load& load) {
        if (load.direct == 2) {
          critical.push_back(load);
        }
        return load.direct == 2;
      });
      const size_t group = std::min<size_t>(4, fanout);
      for (size_t first = 0; first < critical.size(); first += group) {
        const auto span = std::span(critical).subspan(first, std::min(group, critical.size() - first));
        if (available()) {
          auto staged = stage(span);
          staged.direct = 1;
          kept.push_back(staged);
        } else {
          for (auto load : span) {
            load.direct = 1;
            kept.push_back(load);
          }
        }
      }
    }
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
      std::priority_queue<Load, std::vector<Load>, decltype(later)> waiting(later, std::vector<Load>(loads.begin(), loads.end()));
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
    auto& parent = vertices[here.up];
    const double step = tile / columns == here.parent / columns ? width : height;
    std::vector<Load> at_limit, direct_at_limit;
    // The next stage could only stand beyond the reach. One here serves all the loads behind it; for a single load it pays
    // when the load is not next to it.
    const bool last_site = here.ahead > std::max(reach, step);
    const auto due = [&](const Load& load) {
      return last_site ? loads.size() > 1 || load.distance > .25 * reach : load.distance > 0 && load.distance + here.ahead > reach;
    };
    // One stage takes every load behind it. A load that went on alone would need a wire of its own beside the one the stage drives, all
    // the way back to where the two part, and a stage of its own further up.
    const bool staged_here = std::ranges::any_of(loads, [&](const Load& load) { return !load.direct && due(load); });
    for (auto load : loads) {
      if (due(load) || (staged_here && !load.direct && load.distance > 0)) {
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
        repeated.direct = 1;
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

// A timed tree: buffers placed on the routed tree by the delay they give each sink, not by a count.
// A cell's delay is a line over its load (intrinsic + resistance * load); a wire is an Elmore segment.
struct Timed_strength {
  double input_ff = 0, intrinsic_ps = 0, resistance_ohm = 0, max_cap_ff = 0;  // max_cap_ff 0: no limit
  unsigned fanout = 0;                                                        // the most loads one stage may drive
};
struct Timed_sink {
  double cap_ff = 0, required_ps = 0;  // required_ps: later is less urgent; infinity: never critical
  double stub = 0;                     // wire from the pin to the center of its tile
};
struct Timed_wire {
  double ohm = 0, cap_ff = 0;  // per unit of length
};
struct Timed_tree {
  Buffer_topology topology;
  std::vector<int> strengths;  // per branch of the topology: the index of its drive strength
  double slack_ps = 0;         // the least required time less modeled arrival over the sinks, the source's own delay included
};

// The buffered tree with the best worst sink on a routed tree (van Ginneken's dynamic program with several drive
// strengths). Every tile keeps the options of its subtree that no other option beats in both load and required time;
// a buffer may stand at any tile `site` allows (empty: all), two in a row for a ramp. `buffer_cost_ps` is what a buffer
// must gain on the worst sink to be used. Sinks that are never critical get the fewest buffers that keep their load off the others.
// `keep` bounds the options a tile hands up. Nothing: the tree is disconnected, or no sink has a required time.
inline std::optional<Timed_tree> timed_buffer_tree(std::span<const std::pair<int, int>> edges, std::span<const int> pins, std::span<const Timed_sink> sinks,
                                                   std::span<const Timed_strength> strengths, double source_ohm, unsigned source_fanout, double source_stub,
                                                   Timed_wire wire, int columns, int64_t width, int64_t height, double buffer_cost_ps,
                                                   const std::function<bool(int)>& site = {}, size_t keep = 32) {
  if (pins.size() < 2 || pins.size() != sinks.size() + 1 || strengths.empty() || columns <= 0 || keep < 2) {
    throw std::invalid_argument("invalid timed buffer tree");
  }
  // What hangs unbuffered below a point: one sink, two shapes joined, or a buffer over a shape.
  struct Shape {
    int a, b, strength, tile;  // strength >= 0: a buffer at tile over shape a; b < 0: sink a; else shapes a and b
  };
  // What a subtree asks of its driver. `cost` is buffer_cost_ps for every buffer inside: an option is worth its
  // required time less its cost, so a buffer is used only where it gains more than that on the worst sink.
  // Without a sink that can be critical the required time is infinite, and so is the worth, whatever the cost: `buffers` tells
  // such options apart. All options of a list serve the same sinks, so all of them are of this kind or none is.
  struct Option {
    double cap, required;
    unsigned count;
    int shape;
    double cost = 0;
    unsigned buffers = 0;
    double worth() const { return required - cost; }
    bool idle() const { return required == std::numeric_limits<double>::infinity(); }  // never critical
  };
  struct Vertex {
    std::vector<int> adjacent, loads;
    int parent = -1;
    std::vector<Option> options;
  };
  std::vector<Shape> shapes;
  std::map<int, Vertex> vertices;
  for (const auto& [a, b] : edges) {
    vertices[a].adjacent.push_back(b);
    vertices[b].adjacent.push_back(a);
  }
  const int root = pins.front();
  vertices[root].parent = root;
  for (size_t i = 1; i < pins.size(); ++i) {
    vertices[pins[i]].loads.push_back(int(i - 1));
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
    return {};
  }
  unsigned most = std::max(2u, source_fanout);
  for (const auto& s : strengths) {
    most = std::max(most, s.fanout);
  }
  const auto prune = [&](std::vector<Option>& list) {
    std::ranges::sort(list, [](const Option& a, const Option& b) {
      return std::tuple{a.cap, -a.worth(), a.idle() ? a.buffers : 0, a.count} < std::tuple{b.cap, -b.worth(), b.idle() ? b.buffers : 0, b.count};
    });
    size_t kept = 0;
    for (const auto& option : list) {
      if (!kept || (option.idle() ? option.buffers < list[kept - 1].buffers : option.worth() > list[kept - 1].worth() + 1e-9)) {
        list[kept++] = option;
      }
    }
    list.resize(kept);
    if (list.size() > keep) {
      std::vector<Option> thin;
      thin.reserve(keep);
      for (size_t i = 0; i < keep; ++i) {
        thin.push_back(list[i * (list.size() - 1) / (keep - 1)]);
      }
      list = std::move(thin);
    }
  };
  // Two subtrees on one point: the loads add and the earlier required time rules. Both lists rise in load and in
  // worth, so one walk meets the pairs worth keeping. The empty frontier (shape -1) adds nothing.
  const auto join = [&](const std::vector<Option>& left, const std::vector<Option>& right, bool bounded, std::vector<Option>& out) {
    const auto pair = [&](const Option& a, const Option& b) {
      if (a.shape < 0 || b.shape < 0) {
        out.push_back(a.shape < 0 ? b : a);
      } else if (!bounded || a.count + b.count <= most) {
        shapes.push_back({a.shape, b.shape, -1, -1});
        out.push_back({a.cap + b.cap, std::min(a.required, b.required), a.count + b.count, int(shapes.size() - 1), a.cost + b.cost, a.buffers + b.buffers});
      }
    };
    if (!left.empty() && !right.empty() && (left.front().idle() || right.front().idle())) {
      // Options that are never critical fall in buffers as they rise in load. Any of them can be the best for one of the other side.
      for (const auto& a : left) {
        for (const auto& b : right) {
          pair(a, b);
        }
      }
      return;
    }
    for (size_t i = 0, j = 0; i < left.size() && j < right.size();) {
      const auto &a = left[i], &b = right[j];
      pair(a, b);
      if (a.worth() < b.worth()) {
        ++i;
      } else if (b.worth() < a.worth()) {
        ++j;
      } else {
        ++i;
        ++j;
      }
    }
  };
  // One buffer of each strength over the option of `from` it serves best, added to `out` (which may be `from`).
  const auto stage = [&](const std::vector<Option>& from, int tile, std::vector<Option>& out) {
    std::vector<Option> staged;
    for (size_t k = 0; k < strengths.size(); ++k) {
      const auto& s = strengths[k];
      const Option* best = nullptr;
      double value = 0;
      for (const auto& option : from) {
        if (option.shape < 0 || option.count > s.fanout || (s.max_cap_ff > 0 && option.cap > s.max_cap_ff)) {
          continue;
        }
        const double through = option.required - s.intrinsic_ps - s.resistance_ohm * option.cap * 1e-3;
        if (!best || (option.idle() ? option.buffers < best->buffers : through - option.cost > value - best->cost)) {
          best = &option;
          value = through;
        }
      }
      if (best) {
        shapes.push_back({best->shape, -1, int(k), tile});
        staged.push_back({s.input_ff, value, 1, int(shapes.size() - 1), best->cost + buffer_cost_ps, best->buffers + 1});
      }
    }
    out.insert(out.end(), staged.begin(), staged.end());
  };
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    const int tile = *it;
    auto& here = vertices.at(tile);
    // What meets at this tile: its sinks and the subtrees of its children, each a list of options.
    std::vector<std::vector<Option>> items;
    for (int load : here.loads) {
      const auto& sink = sinks[load];
      shapes.push_back({load, -1, -1, -1});
      items.push_back({
          {sink.cap_ff + sink.stub * wire.cap_ff, sink.required_ps - sink.stub * wire.ohm * (sink.cap_ff + 0.5 * sink.stub * wire.cap_ff) * 1e-3, 1,
           int(shapes.size() - 1), 0}
      });
    }
    for (int next : here.adjacent) {
      auto& child = vertices.at(next);
      if (child.parent != tile || next == root || child.options.empty()) {
        continue;  // not below this tile, or a tile of the route with nothing below it
      }
      const double length = next / columns == tile / columns ? width : height;
      for (auto& option : child.options) {
        option.required -= length * wire.ohm * (option.cap + 0.5 * length * wire.cap_ff) * 1e-3;
        option.cap += length * wire.cap_ff;
      }
      prune(child.options);
      items.push_back(std::move(child.options));
    }
    if (items.empty()) {
      continue;
    }
    // Least urgent first. A stage takes a run of neighbours in that order (sinks due together share a buffer), or
    // everything gathered so far: the least urgent loads end up deepest and the most urgent ones nearest the source.
    std::ranges::stable_sort(items, [](const auto& a, const auto& b) { return a.back().required > b.back().required; });
    const bool sited = !site || site(tile);
    std::vector<std::vector<Option>> gathered(items.size() + 1);
    gathered[0] = {
        {0, std::numeric_limits<double>::infinity(), 0, -1, 0}
    };
    for (size_t i = 1; i <= items.size(); ++i) {
      std::vector<Option> found, run;
      for (size_t j = i; j-- > 0 && i - j <= most;) {  // the run: items j .. i - 1
        if (j + 1 == i) {
          run = items[j];
        } else {
          std::vector<Option> longer;
          join(items[j], run, true, longer);
          prune(longer);
          run = std::move(longer);
          if (run.empty()) {
            break;
          }
        }
        join(gathered[j], run, true, found);
        if (sited) {
          std::vector<Option> staged;
          stage(run, tile, staged);
          prune(staged);
          join(gathered[j], staged, true, found);
        }
      }
      if (found.empty()) {
        join(gathered[i - 1], items[i - 1], false, found);  // over every stage's count: the caller sees the excess
      }
      prune(found);
      if (sited) {
        stage(found, tile, found);
        prune(found);
      }
      gathered[i] = std::move(found);
    }
    here.options = std::move(gathered.back());
  }
  const Option* chosen = nullptr;
  double slack = 0;
  for (bool bounded : {true, false}) {
    for (const auto& option : vertices.at(root).options) {
      if (bounded && option.count > std::max(2u, source_fanout)) {
        continue;
      }
      const double at_source
          = option.required
            - (source_ohm * (option.cap + source_stub * wire.cap_ff) + source_stub * wire.ohm * (option.cap + 0.5 * source_stub * wire.cap_ff)) * 1e-3;
      if (!chosen || at_source - option.cost > slack - chosen->cost) {
        chosen = &option;
        slack = at_source;
      }
    }
    if (chosen) {
      break;
    }
  }
  if (!chosen || !(slack < std::numeric_limits<double>::infinity())) {
    return {};
  }
  Timed_tree result;
  result.slack_ps = slack;
  // Branches in postorder: a branch only refers to earlier ones.
  const auto collect = [&](auto&& self, int id, std::vector<int>& loads) -> void {
    const Shape shape = shapes[id];
    if (shape.strength >= 0) {
      std::vector<int> inner;
      self(self, shape.a, inner);
      result.topology.branches.push_back({shape.tile, std::move(inner)});
      result.strengths.push_back(shape.strength);
      loads.push_back(-int(result.topology.branches.size()));
    } else if (shape.b < 0) {
      loads.push_back(shape.a);
    } else {
      self(self, shape.a, loads);
      self(self, shape.b, loads);
    }
  };
  collect(collect, chosen->shape, result.topology.root);
  return result;
}
}  // namespace livehd::gcell
