// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "state_reach.hpp"

#include <algorithm>
#include <map>
#include <numeric>
#include <random>

#include "gtest/gtest.h"

using livehd::semdiff::Reach_graph;
using livehd::semdiff::Reach_list;
using livehd::semdiff::reach_lists;

namespace {
Reach_graph make(const std::vector<std::vector<uint32_t>>& to) {
  Reach_graph g;
  for (const auto& t : to) {
    g.add_node(t);
  }
  return g;
}

std::vector<uint32_t> all_nodes(size_t n) {
  std::vector<uint32_t> v(n);
  std::iota(v.begin(), v.end(), 0U);
  return v;
}

// One walk, by the definition.
Reach_list walk(const std::vector<std::vector<uint32_t>>& to, uint32_t source) {
  std::map<uint32_t, uint32_t> dist;
  std::vector<uint32_t> level{source};
  for (uint32_t d = 1; !level.empty(); ++d) {
    std::vector<uint32_t> next;
    for (uint32_t i : level) {
      for (uint32_t j : to[i]) {
        if (dist.try_emplace(j, d).second) {
          next.push_back(j);
        }
      }
    }
    level = std::move(next);
  }
  return {dist.begin(), dist.end()};
}
}  // namespace

TEST(StateReach, SameAsOneWalkPerSource) {
  std::mt19937 rnd(7);
  for (int run = 0; run < 60; ++run) {
    const uint32_t n = 1 + rnd() % (run % 10 == 0 ? 1500 : 200);
    std::vector<std::vector<uint32_t>> to(n);
    const uint32_t edges = rnd() % (n * (1 + rnd() % 4));
    for (uint32_t e = 0; e < edges; ++e) {
      to[rnd() % n].push_back(rnd() % n);  // self loops and repeated edges too
    }
    auto sources = all_nodes(n);
    std::shuffle(sources.begin(), sources.end(), rnd);
    sources.resize(1 + rnd() % n);
    const auto lists = reach_lists(make(to), sources);
    ASSERT_EQ(lists.size(), sources.size());
    for (size_t s = 0; s < sources.size(); ++s) {
      ASSERT_EQ(*lists[s], walk(to, sources[s])) << "run " << run << " source " << sources[s];
    }
  }
}

TEST(StateReach, SourceIsReachedOnlyThroughACycle) {
  const std::vector<std::vector<uint32_t>> to{{1}, {2}, {1}, {3}, {}};
  const auto lists = reach_lists(make(to), all_nodes(5));
  EXPECT_EQ(*lists[0], (Reach_list{
                           {1, 1},
                           {2, 2}
  }));
  EXPECT_EQ(*lists[1], (Reach_list{
                           {1, 2},
                           {2, 1}
  }));
  EXPECT_EQ(*lists[3], (Reach_list{
                           {3, 1}
  }));
  EXPECT_TRUE(lists[4]->empty());
  EXPECT_TRUE(reach_lists(Reach_graph{}, {}).empty());
}

TEST(StateReach, LongChain) {
  constexpr uint32_t n = 3000;
  std::vector<std::vector<uint32_t>> to(n);
  for (uint32_t i = 0; i + 1 < n; ++i) {
    to[i].push_back(i + 1);
  }
  const auto lists = reach_lists(make(to), all_nodes(n));
  for (uint32_t i = 0; i < n; ++i) {
    ASSERT_EQ(lists[i]->size(), n - 1 - i);
    if (!lists[i]->empty()) {
      EXPECT_EQ(lists[i]->front(), (std::pair<uint32_t, uint32_t>{i + 1, 1}));
      EXPECT_EQ(lists[i]->back(), (std::pair<uint32_t, uint32_t>{n - 1, n - 1 - i}));
    }
  }
}

// 6000 nodes with 100 edges each: 6000 walks of all the edges are 3.6e9 steps.
TEST(StateReach, DenseGraph) {
  constexpr uint32_t n = 6000;
  std::mt19937 rnd(3);
  std::vector<std::vector<uint32_t>> to(n);
  for (auto& t : to) {
    for (int k = 0; k < 100; ++k) {
      t.push_back(rnd() % n);
    }
  }
  const auto lists = reach_lists(make(to), all_nodes(n));
  EXPECT_EQ(*lists[0], walk(to, 0));
  EXPECT_EQ(*lists[n - 1], walk(to, n - 1));
}
