// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "gcell_ledger.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <stdexcept>
#include <utility>

namespace livehd::gcell {
Route_ledger::Route_ledger(int columns, int rows, std::vector<int> capacity, std::vector<Path> reservations)
    : cols_(columns), rows_(rows), capacity_(std::move(capacity)), users_(capacity_.size()), paths_(reservations.size()), committed_(paths_.size(), false) {
  if (cols_ <= 0 || rows_ <= 0 || int64_t(cols_) * rows_ > std::numeric_limits<int>::max() / 2 || capacity_.size() != 2u * size_t(cols_) * rows_
      || std::ranges::any_of(capacity_, [](int n) { return n < 0; })) {
    throw std::invalid_argument("invalid global route edge capacities");
  }
  for (size_t i = 0; i < reservations.size(); ++i) {
    replace(i, std::move(reservations[i]), false, nullptr);
  }
}
void Route_ledger::replace(int net, Path path, bool committed, Journal* journal) {
  auto& current = paths_.at(net);
  std::ranges::sort(path);
  path.erase(std::unique(path.begin(), path.end()), path.end());
  for (const int edge : path) {
    if (edge < 0 || size_t(edge) >= users_.size() || (edge % 2 == 0 ? edge / 2 % cols_ + 1 >= cols_ : edge / 2 / cols_ + 1 >= rows_)) {
      throw std::invalid_argument("global route path crosses the edge of the grid");
    }
  }
  if (journal) {
    journal->push_back({net, current, committed_[net]});
  }
  for (const int edge : current) {
    users_[edge].erase(net);
  }
  for (const int edge : path) {
    users_[edge].insert(net);
  }
  current = std::move(path);
  committed_[net] = committed;
}

bool Route_ledger::detour(int net, int edge, Journal& journal) {
  const int start = edge / 2, target = start + (edge % 2 ? cols_ : 1);
  std::vector<int> queue{start};
  std::map<int, std::pair<int, int>> previous{
      {start, {-1, -1}}
  };
  // Repair one blocked edge of a reserved tree. Its two ends stay attached to the rest of that tree.
  for (size_t i = 0; i < queue.size() && !previous.contains(target); ++i) {
    const int tile = queue[i];
    const auto visit = [&](int next, int e) {
      if (e == edge || previous.contains(next) || (usage(e) >= capacity_[e] && !users_[e].contains(net))) {
        return;
      }
      previous.emplace(next, std::pair{tile, e});
      queue.push_back(next);
    };
    if (tile % cols_ > 0) {
      visit(tile - 1, 2 * (tile - 1));
    }
    if (tile % cols_ + 1 < cols_) {
      visit(tile + 1, 2 * tile);
    }
    if (tile >= cols_) {
      visit(tile - cols_, 2 * (tile - cols_) + 1);
    }
    if (tile / cols_ + 1 < rows_) {
      visit(tile + cols_, 2 * tile + 1);
    }
  }
  if (!previous.contains(target)) {
    return false;
  }
  Path changed = paths_[net];
  std::erase(changed, edge);
  for (int t = target; t != start; t = previous.at(t).first) {
    changed.push_back(previous.at(t).second);
  }
  replace(net, std::move(changed), false, &journal);
  return true;
}
bool Route_ledger::can_cross(int net, int edge, bool displace_waiting) const {
  const auto& users = users_.at(edge);
  return int(users.size()) < capacity_[edge] || users.contains(net)
         || (displace_waiting && capacity_[edge] > 0 && std::ranges::any_of(users, [&](int n) { return !committed_[n]; }));
}
bool Route_ledger::attach(int net, int source, int target, Journal& journal) {
  if (source == target) {
    return true;
  }
  const auto& existing = paths_.at(net);
  const auto touches = [&](int tile) { return std::ranges::any_of(existing, [&](int e) { return e / 2 == tile || e / 2 + (e % 2 ? cols_ : 1) == tile; }); };
  if (touches(target)) {
    return true;
  }
  if (committed_.at(net)) {
    return false;
  }
  // A displacement is local. Connect the new pin to the waiting net's tree within the original and new
  // cells' rectangle, plus one gcell of detour. Requesting the chosen path can displace waiting nets only.
  const int x0 = std::min(source % cols_, target % cols_) - 1, x1 = std::max(source % cols_, target % cols_) + 1;
  const int y0 = std::min(source / cols_, target / cols_) - 1, y1 = std::max(source / cols_, target / cols_) + 1;
  // A shorter path through a waiting net can cut off that net's only detour.
  // Find the shortest free extension first. Retry the same window with displacement
  // only if a waiting reservation actually blocked the search.
  bool waiting = false;
  const auto search = [&](bool displace) {
    std::map<int, std::pair<int, int>> previous{
        {target, {-1, -1}}
    };
    std::vector<int> queue{target};
    for (size_t i = 0; i < queue.size(); ++i) {
      int tile = queue[i];
      if (tile == source || touches(tile)) {
        Path extended = existing;
        while (tile != target) {
          const auto [next, edge] = previous.at(tile);
          extended.push_back(edge);
          tile = next;
        }
        if (!request(net, std::move(extended), &journal)) {
          return false;
        }
        release(net, &journal);
        return true;
      }
      const auto offer = [&](int next, int edge) {
        if (next % cols_ < x0 || next % cols_ > x1 || next / cols_ < y0 || next / cols_ > y1 || previous.contains(next) || capacity_[edge] == 0) {
          return;
        }
        if (!can_cross(net, edge, displace)) {
          waiting = waiting || (!displace && can_cross(net, edge, true));
          return;
        }
        previous.emplace(next, std::pair{tile, edge});
        queue.push_back(next);
      };
      if (tile % cols_) {
        offer(tile - 1, 2 * (tile - 1));
      }
      if (tile % cols_ + 1 < cols_) {
        offer(tile + 1, 2 * tile);
      }
      if (tile >= cols_) {
        offer(tile - cols_, 2 * (tile - cols_) + 1);
      }
      if (tile / cols_ + 1 < rows_) {
        offer(tile + cols_, 2 * tile + 1);
      }
    }
    return false;
  };
  return search(false) || (waiting && search(true));
}
bool Route_ledger::spread(const std::vector<Mover>& movers, const Window& window, const std::vector<int>& packed, Journal& journal, int64_t& work) {
  constexpr int rounds = 12;
  const int wide = window.right - window.left + 1, tall = window.high - window.low + 1;
  const auto place = [&](int tile) {  // in the window, -1 outside
    const int c = tile % cols_ - window.left, r = tile / cols_ - window.low;
    return c >= 0 && c < wide && r >= 0 && r < tall ? r * wide + c : -1;
  };
  const auto far_end = [&](int edge) { return edge / 2 + (edge % 2 ? cols_ : 1); };
  const auto inside = [&](int edge) { return place(edge / 2) >= 0 && place(far_end(edge)) >= 0; };
  struct Edge {  // numbered as outside, but by the tile's place
    int capacity = 0, limit = 0, nets = 0;
    double dearer = 0;  // grows where a round left too many nets
  };
  std::vector<Edge> edges(2 * size_t(wide) * size_t(tall));
  const auto local = [&](int edge) -> Edge& { return edges[size_t(2 * place(edge / 2) + edge % 2)]; };
  for (int i = 0; i < int(edges.size()); ++i) {
    const int edge = 2 * ((window.low + i / 2 / wide) * cols_ + window.left + i / 2 % wide) + i % 2;
    if (i % 2 ? i / 2 / wide + 1 < tall : i / 2 % wide + 1 < wide) {
      edges[i] = {capacity_[edge], std::max(capacity_[edge], usage(edge)), usage(edge), 0};
    }
  }
  for (int edge : packed) {
    if (inside(edge)) {
      local(edge).dearer = 2;
    }
  }
  struct Tree {
    Path outside, found;
    std::vector<std::vector<int>> groups;  // places the net has to join; those of one group are joined outside
    double longest = 0;                    // the length it may have in the window
    double care = 1;                       // how much it minds full edges: less each time it went too far around them
  };
  const auto length = [&](int i) { return double(i % 2 ? window.tile_height : window.tile_width); };
  std::vector<Tree> trees(movers.size());
  for (size_t i = 0; i < movers.size(); ++i) {
    std::map<int, int> parent;
    const auto root = [&](int tile) {
      parent.try_emplace(tile, tile);
      while (parent[tile] != tile) {
        tile = parent[tile] = parent[parent[tile]];
      }
      return tile;
    };
    std::set<int> touched(movers[i].pins.begin(), movers[i].pins.end());
    for (int edge : paths_.at(movers[i].net)) {
      if (inside(edge)) {
        --local(edge).nets;
        trees[i].longest += length(edge);
        continue;
      }
      trees[i].outside.push_back(edge);
      parent[root(edge / 2)] = root(far_end(edge));
      touched.insert({edge / 2, far_end(edge)});
    }
    std::map<int, std::vector<int>> groups;
    for (int tile : touched) {
      if (place(tile) >= 0) {
        groups[root(tile)].push_back(place(tile));
      }
    }
    for (auto& [_, places] : groups) {
      trees[i].groups.push_back(std::move(places));
    }
  }
  std::vector<double> cost(edges.size() / 2);
  std::vector<int> came_by(edges.size() / 2), group_of(edges.size() / 2);
  const auto other_end = [&](int i, int at) { return i / 2 == at ? at + (i % 2 ? wide : 1) : i / 2; };
  const auto route = [&](Tree& tree) {
    std::ranges::fill(group_of, -1);
    for (size_t g = 0; g < tree.groups.size(); ++g) {
      for (int at : tree.groups[g]) {
        group_of[at] = int(g);
      }
    }
    std::vector<int> reached = tree.groups.empty() ? std::vector<int>{} : tree.groups[0];
    for (size_t left = tree.groups.size(); left > 1; --left) {
      const auto clear_cost = int64_t(cost.size() / 16);
      if (work <= clear_cost) {
        work = 0;
        return false;
      }
      std::ranges::fill(cost, std::numeric_limits<double>::infinity());
      work -= clear_cost;
      std::priority_queue<std::pair<double, int>, std::vector<std::pair<double, int>>, std::greater<>> front;
      for (int at : reached) {
        group_of[at] = 0;
        cost[at] = 0;
        came_by[at] = -1;
        front.push({0, at});
      }
      int end = -1;
      while (work > 0 && !front.empty() && end < 0) {
        const auto [so_far, at] = front.top();
        front.pop();
        --work;
        if (group_of[at] > 0) {
          end = at;
        } else if (so_far <= cost[at]) {
          for (int i : {2 * at, 2 * at + 1, at % wide > 0 ? 2 * (at - 1) : -1, 2 * (at - wide) + 1}) {
            if (i < 0 || edges[i].limit == 0) {
              continue;
            }
            const auto& e = edges[i];
            const double full = double(e.nets + 1) / std::max(1, e.capacity);
            const double crowd = 4 * full * full * full * full + 10. * std::max(0, e.nets + 1 - e.limit) + e.dearer;
            const double sum = so_far + (1 + tree.care * crowd) * length(i);
            if (const int next = other_end(i, at); sum < cost[next]) {
              cost[next] = sum;
              came_by[next] = i;
              front.push({sum, next});
            }
          }
        }
      }
      if (end < 0) {
        return false;
      }
      const auto& group = tree.groups[group_of[end]];
      reached.insert(reached.end(), group.begin(), group.end());
      for (int at = end; came_by[at] >= 0;) {
        const int i = came_by[at];
        tree.found.push_back(i);
        ++edges[i].nets;
        at = other_end(i, at);
        reached.push_back(at);
      }
    }
    return true;
  };
  const auto take_back = [&](Tree& tree) {
    for (int i : tree.found) {
      --edges[i].nets;
    }
    tree.found.clear();
  };
  const auto long_now = [&](const Tree& tree) {
    double sum = 0;
    for (int i : tree.found) {
      sum += length(i);
    }
    return sum;
  };
  for (auto& tree : trees) {  // a quarter and two tiles more than now, or than the shortest way
    tree.care = 0;
    if (!route(tree)) {
      return false;
    }
    tree.longest = 1.25 * std::max(tree.longest, long_now(tree)) + 2. * double(std::max(window.tile_width, window.tile_height));
    tree.care = 1;
    take_back(tree);
  }
  for (int round = 0; round < rounds; ++round) {
    for (auto& tree : trees) {
      take_back(tree);
      if (!route(tree)) {
        return false;
      }
    }
    bool fits = true;
    for (auto& tree : trees) {
      if (long_now(tree) > tree.longest) {
        fits = false;
        tree.care /= 2;
      }
      for (int i : tree.found) {
        if (edges[i].nets > edges[i].limit) {
          fits = false;
          edges[i].dearer += 1;
        }
      }
    }
    if (!fits) {
      continue;
    }
    for (size_t m = 0; m < movers.size(); ++m) {
      auto path = std::move(trees[m].outside);
      for (int i : trees[m].found) {
        path.push_back(2 * ((window.low + i / 2 / wide) * cols_ + window.left + i / 2 % wide) + i % 2);
      }
      std::ranges::sort(path);
      if (path != paths_[movers[m].net]) {
        replace(movers[m].net, std::move(path), false, &journal);
      }
    }
    return true;
  }
  return false;
}
void Route_ledger::restore(Journal& journal) {
  for (auto i = journal.rbegin(); i != journal.rend(); ++i) {
    replace(i->net, std::move(i->edges), i->committed, nullptr);
  }
  journal.clear();
}
void Route_ledger::release(int net, Journal* journal) {
  if (committed_.at(net)) {
    if (journal) {
      journal->push_back({net, paths_[net], true});
    }
    committed_[net] = false;
  }
}
bool Route_ledger::request(int net, Path proposed, Journal* journal, int* over_capacity, bool routed) {
  Journal tentative;
  replace(net, std::move(proposed), true, &tentative);
  for (int edge : paths_[net]) {
    // A previously overfull reservation that this net already owned does not grow.
    const bool owned = std::ranges::binary_search(tentative.front().edges, edge);
    if (usage(edge) <= capacity_[edge] || owned) {
      continue;
    }
    const auto users = users_[edge];
    for (int waiting : users) {
      if (usage(edge) <= capacity_[edge]) {
        break;
      }
      if (!committed_[waiting]) {
        detour(waiting, edge, tentative);
      }
    }
    if (usage(edge) > capacity_[edge]) {
      if (over_capacity) {
        *over_capacity = edge;
      }
      if (!routed) {
        restore(tentative);
        return false;
      }
    }
  }
  if (journal) {
    journal->insert(journal->end(), std::make_move_iterator(tentative.begin()), std::make_move_iterator(tentative.end()));
  }
  return true;
}
}  // namespace livehd::gcell
