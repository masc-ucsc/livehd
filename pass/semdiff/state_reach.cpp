// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "state_reach.hpp"

#include <algorithm>
#include <array>
#include <bit>

#include "absl/container/flat_hash_map.h"
#include "absl/types/span.h"

namespace livehd::semdiff {

namespace {
constexpr size_t kWords = 8;
constexpr size_t kBatch = kWords * 64;  // lists built together
using Set = std::array<uint64_t, kWords>;

template <typename Fn>
void for_each_member(const Set& set, Fn&& fn) {
  for (size_t w = 0; w < kWords; ++w) {
    for (uint64_t bits = set[w]; bits != 0; bits &= bits - 1) {
      fn(w * 64 + static_cast<size_t>(std::countr_zero(bits)));
    }
  }
}
}  // namespace

std::vector<std::shared_ptr<const Reach_list>> reach_lists(const Reach_graph& graph, std::span<const uint32_t> sources) {
  const size_t n = graph.size();

  // Sources with the same edges have the same list: a register split into its bits is many of them.
  std::vector<uint32_t> starts;  // one source of each list
  std::vector<uint32_t> list_of;
  {
    absl::flat_hash_map<absl::Span<const uint32_t>, uint32_t> by_edges;
    for (uint32_t source : sources) {
      const auto edges = graph[source];
      const auto [it, fresh] = by_edges.try_emplace(absl::MakeConstSpan(edges.data(), edges.size()), static_cast<uint32_t>(starts.size()));
      if (fresh) {
        starts.push_back(source);
      }
      list_of.push_back(it->second);
    }
  }

  std::vector<std::shared_ptr<const Reach_list>> lists(starts.size());
  std::vector<Set> seen(n), now(n), next(n);    // per node: the lists of the batch it is in, came in at this distance, comes in at the next
  std::vector<uint32_t> now_nodes, next_nodes;  // the nodes whose set is not empty
  const size_t width = std::min(kBatch, starts.size());
  const auto dist = std::make_unique_for_overwrite<uint32_t[]>(n * width);  // [node * width + list], valid for the members of `seen`

  for (size_t base = 0; base < starts.size(); base += kBatch) {
    const size_t count = std::min(kBatch, starts.size() - base);
    std::fill(seen.begin(), seen.end(), Set{});
    const auto arrive = [&](uint32_t node, const Set& from) {
      auto& to = next[node];
      uint64_t had = 0, has = 0;
      for (size_t w = 0; w < kWords; ++w) {
        had |= to[w];
        to[w] |= from[w] & ~seen[node][w];
        has |= to[w];
      }
      if (had == 0 && has != 0) {
        next_nodes.push_back(node);
      }
    };
    for (size_t l = 0; l < count; ++l) {
      Set only{};
      only[l / 64] = uint64_t{1} << (l % 64);
      for (uint32_t node : graph[starts[base + l]]) {
        arrive(node, only);
      }
    }
    std::array<size_t, kBatch> sizes{};
    for (uint32_t d = 1; !next_nodes.empty(); ++d) {
      std::swap(now, next);
      std::swap(now_nodes, next_nodes);
      for (uint32_t node : now_nodes) {
        for_each_member(now[node], [&](size_t l) {
          dist[node * width + l] = d;
          ++sizes[l];
        });
        for (size_t w = 0; w < kWords; ++w) {
          seen[node][w] |= now[node][w];
        }
      }
      for (uint32_t node : now_nodes) {
        for (uint32_t to : graph[node]) {
          arrive(to, now[node]);
        }
        now[node] = Set{};
      }
      now_nodes.clear();
    }
    std::vector<Reach_list> batch(count);
    for (size_t l = 0; l < count; ++l) {
      batch[l].reserve(sizes[l]);
    }
    for (uint32_t node = 0; node < n; ++node) {
      for_each_member(seen[node], [&](size_t l) { batch[l].emplace_back(node, dist[node * width + l]); });
    }
    for (size_t l = 0; l < count; ++l) {
      lists[base + l] = std::make_shared<const Reach_list>(std::move(batch[l]));
    }
  }

  std::vector<std::shared_ptr<const Reach_list>> res;
  res.reserve(sources.size());
  for (uint32_t l : list_of) {
    res.push_back(lists[l]);
  }
  return res;
}

}  // namespace livehd::semdiff
