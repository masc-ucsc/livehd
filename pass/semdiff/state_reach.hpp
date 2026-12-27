// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace livehd::semdiff {

// A directed graph over 0..size()-1 with the edges of each node together.
class Reach_graph {
public:
  void add_node(std::span<const uint32_t> targets) {
    to.insert(to.end(), targets.begin(), targets.end());
    first.push_back(to.size());
  }
  [[nodiscard]] size_t size() const { return first.size() - 1; }
  [[nodiscard]] std::span<const uint32_t> operator[](uint32_t node) const { return std::span{to}.subspan(first[node], first[node + 1] - first[node]); }

private:
  std::vector<size_t> first{0};
  std::vector<uint32_t> to;
};

using Reach_list = std::vector<std::pair<uint32_t, uint32_t>>;  // (node, edges on the shortest path >= 1), node ascending

// The nodes that a path of one edge or more from each source ends at; a source is in its own list only when it is on a cycle. The
// sources are walked together (a node that many of them reach at one distance is expanded once for all), so the closure of every
// node of a densely connected graph does not cost a walk of all the edges per node. Sources with the same edges share their list.
std::vector<std::shared_ptr<const Reach_list>> reach_lists(const Reach_graph& graph, std::span<const uint32_t> sources);

}  // namespace livehd::semdiff
