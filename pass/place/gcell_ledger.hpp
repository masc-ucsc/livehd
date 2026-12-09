// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <set>
#include <vector>

namespace livehd::gcell {
// Edge ids are 2 * lower_tile for east and 2 * lower_tile + 1 for north.
// A net occupies one track on each distinct edge, including while it waits for detailed routing.
class Route_ledger {
public:
  using Path = std::vector<int>;
  struct Change {
    int net;
    Path edges;
    bool committed;
  };
  using Journal = std::vector<Change>;

  Route_ledger(int columns, int rows, std::vector<int> capacity, std::vector<Path> reservations);
  // Every change, including a waiting net's detour, succeeds together or is undone.
  // `routed`: the path is metal the detailed router already found, so it is recorded even over an edge's capacity
  // (waiting nets still detour where they can); the capacities are an estimate of what that router can do.
  bool request(int net, Path proposed, Journal* journal = nullptr, int* over_capacity = nullptr, bool routed = false);
  bool attach(int net, int source, int target, Journal& journal);
  bool can_cross(int net, int edge, bool displace_waiting) const;
  void restore(Journal& journal);
  void release(int net, Journal* journal = nullptr);
  const Path& path(int net) const { return paths_.at(net); }
  int usage(int edge) const { return users_.at(edge).size(); }

private:
  int cols_, rows_;
  std::vector<int> capacity_;
  std::vector<std::set<int>> users_;
  std::vector<Path> paths_;
  std::vector<bool> committed_;
  void replace(int net, Path path, bool committed, Journal* journal);
  bool detour(int net, int edge, Journal& journal);
};
}  // namespace livehd::gcell
