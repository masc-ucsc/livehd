// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "gcell_ledger.hpp"

#include <algorithm>
#include <limits>
#include <map>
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
