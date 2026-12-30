// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <functional>
#include <numeric>
#include <queue>
#include <random>
#include <set>

#include "gtest/gtest.h"
#include "legroute_internal.hpp"

namespace livehd::placement::lr {
namespace {
Grid grid(int cols, int rows) {
  Grid g;
  g.cols = cols;
  g.rows = rows;
  return g;
}

void check_tree(const Grid& g, const Global_tree& tree, const std::vector<int>& endpoints) {
  ASSERT_TRUE(tree.routed);
  std::vector<int> parent(g.size());
  std::iota(parent.begin(), parent.end(), 0);
  const auto root = [&](int t) {
    while (parent[size_t(t)] != t) {
      t = parent[size_t(t)];
    }
    return t;
  };
  std::set<std::pair<int, int>> seen;
  for (const auto& [a, b] : tree.edges) {
    ASSERT_GE(a, 0);
    ASSERT_LT(a, b);
    ASSERT_LT(size_t(b), g.size());
    EXPECT_EQ(std::abs(g.col(a) - g.col(b)) + std::abs(g.row(a) - g.row(b)), 1);
    EXPECT_TRUE(seen.emplace(a, b).second);
    EXPECT_NE(root(a), root(b)) << "cycle in routed tree";
    parent[size_t(root(a))] = root(b);
  }
  for (int t : endpoints) {
    EXPECT_EQ(root(t), root(endpoints.front()));
  }
}
TEST(LegrouteGlobal, ANetWithTimeGivesSomeOfItForSmallerRepeaters) {
  auto g = grid(2, 1);
  g.tile_w = g.tile_h = 10;
  g.site = g.row_h = g.dbu = 1;
  Global_net net;
  net.endpoints = net.pin_tile = {0, 1};
  net.pin_xy = {{g.cx(0), g.cy(0)}, {g.cx(1), g.cy(0)}};
  Global_tree original{.routed = true, .edges = {{0, 1}}};
  Legroute_options::Buffer_drive drive{"small", "A", "Y", 8, 10000};
  drive.path_ps = 1000;
  drive.timed_trees = false;
  drive.strengths = {{"overloaded", .1, 1, 105, .5, 9, 8}, {"slow", .1, 1, 200, 1, 100, 8},
                     {"small", .1, 1, 108, 2, 100, 8}, {"fast", .1, 1, 100, 3, 100, 8}};
  const auto plan = [&](double time, double critical_slack = 0) {
    Buffer_resources room;
    room.edge_use.assign(2 * g.size(), 0);
    room.edge_use[0] = 1;
    room.edge_limit.assign(2 * g.size(), 10);
    room.free_pins.assign(g.size(), 10);
    room.free_sites.assign(g.size(), 100);
    room.critical_slack_ps = critical_slack;
    return choose_buffer_tree(g, net, original, drive, {10}, 1000, .5, 8, 100, room, std::vector{time});
  };
  // The fastest one takes 2.10 ps, the next 2.18 ps and the slow one 3.10 ps. A quarter of the time left pays for the difference.
  const auto late = plan(2.3), some = plan(3), ample = plan(1000);
  ASSERT_TRUE(late && some && ample);
  EXPECT_EQ(late->masters, std::vector<std::string>{"fast"});
  EXPECT_EQ(some->masters, std::vector<std::string>{"small"});
  EXPECT_EQ(ample->masters, std::vector<std::string>{"slow"});  // never the one that the load is too much for
  EXPECT_LT(some->area, late->area);
  EXPECT_EQ(some->tracks, late->tracks);
  EXPECT_EQ(some->pins, late->pins);
  EXPECT_NEAR(some->arrival_ps.at(0) - late->arrival_ps.at(0), .08, 1e-9);
  // It stays off the critical paths, and a net on them gives nothing.
  EXPECT_EQ(plan(1000, 997.8)->masters, late->masters);
  drive.slack_share = 0;
  EXPECT_EQ(plan(1000)->masters, late->masters);
  drive.slack_share = .25;
  net.crit = 1;
  EXPECT_EQ(plan(1000)->masters, late->masters);
}

TEST(LegrouteGlobal, EvenUnconstrainedRepeatersAvoidMacroReserves) {
  auto g = grid(4, 1);
  g.tile_w = g.tile_h = 10;
  g.site = g.row_h = g.dbu = 1;
  g.placeable_sites.assign(4, 100);
  Global_net net;
  net.endpoints = net.pin_tile = {0, 3};
  net.pin_xy = {
      {g.cx(0), g.cy(0)},
      {g.cx(3), g.cy(0)}
  };
  Global_tree tree{
      .routed = true, .edges = {{0, 1}, {1, 2}, {2, 3}}
  };
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 3, 12};
  drive.path_ps = 1000;
  const auto solve = [&] {
    Buffer_resources room;
    room.edge_use = {1, 0, 1, 0, 1, 0, 0, 0};
    room.edge_limit.assign(8, 10);
    room.free_pins.assign(4, 10);
    room.free_sites.assign(4, 100);
    return choose_buffer_tree(g, net, tree, drive, {1}, 100, 1, 8, 100, room);
  };
  const auto ordinary = solve();
  ASSERT_TRUE(ordinary);
  ASSERT_FALSE(ordinary->sites.empty());
  g.blocked_buffer_centers.assign(4, true);
  EXPECT_FALSE(solve());
}

// Two repeaters in a row, 2 ps for each that is a small one.
struct Two_repeaters {
  Grid g = grid(4, 1);
  Global_net net;
  Global_tree way{
      .routed = true, .edges = {{0, 1}, {1, 2}, {2, 3}}
  };
  Legroute_options::Buffer_drive drive{"small", "A", "Y", 8, 10};
  Buffer_resources room;
  using Masters = std::vector<std::string>;
  Two_repeaters() {
    g.tile_w = g.tile_h = 10;
    g.site = g.row_h = g.dbu = 1;
    net.endpoints = net.pin_tile = {0, 3};
    net.pin_xy = {
        {g.cx(0), g.cy(0)},
        {g.cx(3), g.cy(0)}
    };
    drive.path_ps = 1000;
    drive.timed_trees = false;
    drive.strengths = {
        {"small", 10, 1, 300, 1, 100, 8},
        { "fast", 10, 1, 100, 2, 100, 8}
    };
    room.critical_slack_ps = 0;
  }
  std::optional<Buffer_fit> plan(double time, const Standing_tree& standing = {}) {
    room.edge_use = {1, 0, 1, 0, 1, 0, 0, 0};
    room.edge_limit.assign(2 * g.size(), 10);
    room.free_pins.assign(g.size(), 10);
    room.free_sites.assign(g.size(), 100);
    return choose_buffer_tree(g, net, way, drive, {10}, 500, 1, 8, 100, room, std::vector{time}, standing);
  }
};

TEST(LegrouteGlobal, RepeatersInARowPayFromOneSlack) {
  // 9 ps with two fast ones. Each small one adds 2 ps, and a quarter of the time left has to pay for both.
  Two_repeaters f;
  const auto none = f.plan(16), one = f.plan(18), both = f.plan(26);
  ASSERT_TRUE(none && one && both);
  EXPECT_NEAR(none->arrival_ps.at(0), 9, 1e-9);
  EXPECT_EQ(none->masters, (Two_repeaters::Masters{"fast", "fast"}));
  EXPECT_EQ(std::ranges::count(one->masters, "small"), 1);
  EXPECT_EQ(both->masters, (Two_repeaters::Masters{"small", "small"}));
  EXPECT_NEAR(both->arrival_ps.at(0) - none->arrival_ps.at(0), 4, 1e-9);
  EXPECT_EQ(both->stage_edges, none->stage_edges);
}

TEST(LegrouteGlobal, ASourceThatMayDriveTheNetGivesUpItsRepeaters) {
  Two_repeaters f;  // 5 ps without repeaters: 500 ohm and 10 fF
  f.net.source_carries = true;
  const auto free_room = [&] { return f.room.edge_use == std::vector<int>{1, 0, 1, 0, 1, 0, 0, 0} && std::ranges::count(f.room.free_sites, 100) == 4; };
  EXPECT_FALSE(f.plan(100));
  EXPECT_TRUE(free_room());
  EXPECT_EQ(f.room.refusal, nullptr);
  // A slow wire: 95 ps without repeaters and 61 ps with the fast ones. A quarter of the time left pays for small ones only.
  f.drive.wire_ohm_dbu = 100;
  f.drive.wire_cap_ff_dbu = 1;
  const auto slow = f.plan(100);
  ASSERT_TRUE(slow);
  EXPECT_GE(std::ranges::count(slow->masters, "small"), 2);
  EXPECT_FALSE(f.plan(1000));
  // Its limits do not allow it, or the net is critical.
  f.net.source_carries = false;
  EXPECT_TRUE(f.plan(1000));
  f.net.source_carries = true;
  f.net.crit = 1;
  EXPECT_TRUE(f.plan(1000));
}

TEST(LegrouteGlobal, ANetKeepsItsTreeInARevision) {
  using Change = Standing_tree::Change;
  Two_repeaters f;
  const auto first = f.plan(9);
  ASSERT_TRUE(first);
  ASSERT_EQ(first->masters, (Two_repeaters::Masters{"fast", "fast"}));
  gcell::Buffer_assignment planned;
  planned.sinks = {"reader"};
  planned.topology = first->topology;
  const auto revise = [&](const Two_repeaters::Masters& masters, double time, Change change) {
    planned.masters = masters;
    const auto next = f.plan(time, {&planned, change});
    return next ? next->masters : Two_repeaters::Masters{};
  };
  const Two_repeaters::Masters fast{"fast", "fast"}, mixed{"fast", "small"}, small{"small", "small"};
  // It stays, whatever the time says, and takes its room.
  EXPECT_EQ(revise(small, 0, Change::none), small);
  EXPECT_EQ(std::ranges::fold_left(f.room.free_sites, 0., std::plus{}), 400 - 2);
  EXPECT_EQ(revise(fast, 1000, Change::none), fast);
  f.drive.timed_trees = true;
  f.net.crit = 1;
  EXPECT_EQ(revise(small, 0, Change::none), small);
  EXPECT_NE(revise(small, 0, Change::faster), small);
  f.drive.timed_trees = false;
  f.net.crit = 0;
  // A net that misses its time gets the faster tree, but not one that hardly differs.
  EXPECT_EQ(revise(small, 0, Change::faster), fast);
  f.drive.strengths.front().resistance_ohm = 140;  // .4 ps
  EXPECT_EQ(revise(small, 0, Change::faster), small);
  f.drive.strengths.front().resistance_ohm = 300;
  // A net with time gives room back, and never takes more.
  EXPECT_EQ(revise(fast, 1000, Change::less), small);
  EXPECT_EQ(revise(mixed, 9, Change::less), mixed);
  // A stage beside the way that the net has now: the net is planned from the start.
  planned.topology.branches.front().tile = 4;
  f.g = grid(4, 2);
  f.g.tile_w = f.g.tile_h = 10;
  f.g.site = f.g.row_h = f.g.dbu = 1;
  planned.masters = small;
  f.room.edge_use.assign(2 * f.g.size(), 1);
  f.room.edge_limit.assign(2 * f.g.size(), 10);
  f.room.free_pins.assign(f.g.size(), 10);
  f.room.free_sites.assign(f.g.size(), 100);
  const auto again = choose_buffer_tree(f.g, f.net, f.way, f.drive, {10}, 500, 1, 8, 100, f.room, std::vector{0.}, {&planned, Change::none});
  ASSERT_TRUE(again);
  EXPECT_EQ(again->masters, fast);
}

// One stage has room, two tiles away from its source and its loads. In a revision its wires still start at the stage and lead back.
TEST(LegrouteGlobal, AStandingStageBesideTheWayKeepsItsWires) {
  for (const bool last_column : {false, true}) {
    auto g = grid(3, 1);
    g.tile_w = g.tile_h = 10;
    g.site = g.row_h = g.dbu = 1;
    g.placeable_sites.assign(3, 20);
    const int source = last_column ? 2 : 0;
    Global_net net;
    net.endpoints = {source};
    net.pin_tile.assign(4, source);
    net.pin_xy.assign(4, {g.cx(source), g.cy(0)});
    Legroute_options::Buffer_drive drive{"small", "A", "Y", 2, 1000};
    drive.path_ps = 10000;
    drive.wire_ohm_dbu = .1;
    drive.wire_cap_ff_dbu = .2;
    drive.strengths = {
        {"small", 1, 1, 1000, 1, 1000, 2},
        {"large", 1, 1,  100, 2, 1000, 2}
    };
    Buffer_resources room;
    const auto plan = [&](const Global_tree& way, const Standing_tree& standing) {
      room = {};
      room.critical_slack_ps = 0;
      room.edge_limit.assign(6, 4);
      room.edge_use.assign(6, 0);
      for (const auto& [a, b] : way.edges) {
        ++room.edge_use[size_t(2 * a)];
      }
      room.free_sites.assign(3, 20);
      room.window_sites.assign(3, 20);
      room.free_pins.assign(3, 0);
      room.free_pins[size_t(2 - source)] = 2;
      return choose_buffer_tree(g, net, way, drive, {10, 10, 10}, 3000, 1, 1, 100, room, std::vector(3, 40.), standing);
    };
    const auto first = plan({}, {});
    ASSERT_TRUE(first);
    ASSERT_EQ(first->topology.branches.size(), 1u);
    ASSERT_EQ(first->topology.branches.front().tile, 2 - source);
    const auto used = room.edge_use;
    EXPECT_EQ(used, (std::vector{2, 0, 2, 0, 0, 0}));
    gcell::Buffer_assignment planned;
    planned.sinks = {"a", "b", "c"};
    planned.topology = first->topology;
    planned.masters = first->masters;
    const Global_tree way{
        .routed = true, .edges = {{0, 1}, {1, 2}}
    };
    for (const auto change : {Standing_tree::Change::none, Standing_tree::Change::less, Standing_tree::Change::faster}) {
      const auto next = plan(way, {&planned, change});
      ASSERT_TRUE(next);
      EXPECT_EQ(next->topology, first->topology);
      EXPECT_EQ(next->masters, first->masters);
      EXPECT_EQ(next->arrival_ps, first->arrival_ps);
      EXPECT_EQ(room.edge_use, used);
    }
  }
}

// The counted tree would be faster, but it groups the sinks so that three more edges lack a track.
TEST(LegrouteGlobal, ANetInARevisionTakesNoMissingTrackToBeFaster) {
  auto g = grid(7, 1);
  g.tile_w = g.tile_h = 10;
  g.site = g.row_h = g.dbu = 1;
  Global_net net;
  net.endpoints = {0, 3, 4, 5, 6};
  net.pin_tile = {0, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 6, 6};
  for (int t : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(t), g.cy(0));
  }
  Global_tree way{.routed = true};
  for (int t = 0; t < 6; ++t) {
    way.edges.emplace_back(t, t + 1);
  }
  Legroute_options::Buffer_drive drive{"small", "A", "Y", 4, 45};
  drive.path_ps = 1000;
  drive.timed_trees = false;
  drive.wire_ohm_dbu = drive.wire_cap_ff_dbu = .1;
  drive.strengths = {
      {"small", 1, 5, 3000, 1, 1000, 4},
      {"large", 1, 5,  300, 2, 1000, 4}
  };
  gcell::Buffer_assignment planned;
  planned.sinks.resize(15);
  planned.topology.branches = {
      {6, {11, 12, 13, 14}},
      {5,    {7, 8, 9, 10}},
      {4,     {3, 4, 5, 6}},
      {3,    {0, 1, 2, -3}},
      {2,     {-1, -2, -4}}
  };
  planned.topology.root = {-5};
  planned.masters.assign(5, "small");
  const auto missing = [&](int limit, Standing_tree::Change change) {
    Buffer_resources room;
    room.critical_slack_ps = 0;
    room.edge_limit.assign(2 * g.size(), limit);
    room.edge_use.assign(2 * g.size(), 0);
    for (int t = 0; t < 6; ++t) {
      room.edge_use[size_t(2 * t)] = 1;
    }
    room.free_pins.assign(g.size(), 100);
    room.free_sites.assign(g.size(), 100);
    const auto next = choose_buffer_tree(g, net, way, drive, std::vector(15, 2.), 1000, 1, 100, 1000, room, std::vector(15, -10.), {&planned, change});
    EXPECT_TRUE(next);
    return next ? std::pair{next->excess, next->topology == planned.topology} : std::pair{-1., false};
  };
  const auto stays = missing(1, Standing_tree::Change::none);
  EXPECT_TRUE(stays.second);
  EXPECT_LE(missing(1, Standing_tree::Change::faster).first, stays.first);
  EXPECT_FALSE(missing(4, Standing_tree::Change::faster).second);  // with a track for each it takes the faster one
}

// A driver between two macros: no repeater can stand in its tile, but further on they can.
TEST(LegrouteGlobal, ALongNetGetsItsRepeatersWhenItsDriverTileIsClosed) {
  auto g = grid(41, 1);
  g.tile_w = g.tile_h = g.dbu = 1000;
  g.site = 50;
  g.row_h = 250;
  g.placeable_sites.assign(g.size(), 80);
  g.blocked_buffer_centers.assign(g.size(), false);
  Global_net net;
  net.endpoints = net.pin_tile = {0, 40};
  net.pin_xy = {
      { g.cx(0), g.cy(0)},
      {g.cx(40), g.cy(0)}
  };
  Global_tree way{.routed = true};
  for (int t = 0; t < 40; ++t) {
    way.edges.emplace_back(t, t + 1);
  }
  Legroute_options::Buffer_drive drive{"small", "A", "Y", 48, 7100};
  drive.path_ps = 1000;
  drive.wire_ohm_dbu = .08;
  drive.wire_cap_ff_dbu = .002;
  drive.strengths = {
      {"small", 1, 5, 3000,  .025, 100, 48},
      {"large", 2, 5,  800, .0375, 200, 48}
  };
  const auto plan = [&] {
    Buffer_resources room;
    room.critical_slack_ps = 0;
    room.edge_limit.assign(2 * g.size(), 20);
    room.edge_use.assign(2 * g.size(), 1);
    room.free_pins.assign(g.size(), 100);
    room.free_sites.assign(g.size(), 80);
    return choose_buffer_tree(g, net, way, drive, {1}, 3000, .025, 1000, 1000, room, std::vector{100000.});
  };
  const auto open = plan();
  ASSERT_TRUE(open);
  ASSERT_TRUE(open->sites.contains(0));  // one next to its weak driver
  g.blocked_buffer_centers[0] = true;
  const auto closed = plan();
  ASSERT_TRUE(closed);
  EXPECT_FALSE(closed->sites.contains(0));
  EXPECT_EQ(closed->masters.size() + 1, open->masters.size());
}

TEST(LegrouteGlobal, BufferedNetChangesItsSteinerSplitAcrossTheGrid) {
  auto g = grid(7, 7);
  g.tile_w = g.tile_h = 10;
  g.site = g.row_h = g.dbu = 1;
  Global_net net;
  net.endpoints = {0, 6, 42, 48};
  net.pin_tile = {0, 6, 6, 42, 42, 48, 48};
  for (int t : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(g.col(t)), g.cy(g.row(t)));
  }
  Global_tree initial;
  for (int i = 0; i < 6; ++i) {
    initial.edges.emplace_back(i, i + 1);
    initial.edges.emplace_back(7 * i, 7 * i + 7);
    initial.edges.emplace_back(6 + 7 * i, 13 + 7 * i);
  }
  Buffer_resources room;
  room.edge_limit.assign(2 * g.size(), 2);
  room.edge_use.assign(2 * g.size(), 0);
  room.free_sites.assign(g.size(), 10);
  room.free_pins.assign(g.size(), 10);
  for (auto [a, b] : initial.edges) {
    ++room.edge_use[2 * a + int(g.row(a) != g.row(b))];
  }
  // A second net uses the east column. The same-length west spine can serve
  // the southeast sinks from the southwest branch, six gcells from the old fork.
  for (int i = 0; i < 6; ++i) {
    ++room.edge_use[2 * (6 + 7 * i) + 1];
  }
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 8, 35};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUF", 0.05, 1, 100, 2, 100, 8});
  const std::vector<double> sink_ff(6, 10.);
  const auto old_room = room;
  auto result = choose_buffer_tree(g, net, initial, drive, sink_ff, 100, 2, 100, 200, room);
  ASSERT_TRUE(result);
  EXPECT_TRUE(result->alternate);
  EXPECT_GT(result->farthest_split_tiles, 1);
  EXPECT_EQ(result->arrival_ps.size(), 6u);
  EXPECT_TRUE(result->tracks.contains(2 * 42));      // bottom horizontal branch
  EXPECT_FALSE(result->tracks.contains(2 * 6 + 1));  // east column released
  EXPECT_EQ(room.edge_use[2 * 6 + 1], 1);
  EXPECT_EQ(room.free_sites[48], old_room.free_sites[48] - result->sites[48]);
  auto fixed_tree = drive;
  fixed_tree.alternate_trees = false;
  auto fixed_room = old_room;
  auto fixed = choose_buffer_tree(g, net, initial, fixed_tree, sink_ff, 100, 2, 100, 200, fixed_room);
  ASSERT_TRUE(fixed);
  EXPECT_FALSE(fixed->alternate);
  EXPECT_TRUE(fixed->tracks.contains(2 * 6 + 1));
  EXPECT_FALSE(fixed->tracks.contains(2 * 42));
  auto ample = old_room;
  std::ranges::fill(ample.edge_limit, 10);
  auto roomy = choose_buffer_tree(g, net, initial, drive, sink_ff, 100, 2, 100, 200, ample);
  ASSERT_TRUE(roomy);
  EXPECT_FALSE(roomy->alternate);  // lower utilization on another spine alone does not justify a new split
  auto blocked = old_room;
  for (int i = 0; i < 6; ++i) {
    blocked.edge_limit[2 * (42 + i)] = 0;
  }
  auto kept = choose_buffer_tree(g, net, initial, drive, sink_ff, 100, 2, 100, 200, blocked);
  ASSERT_TRUE(kept);
  EXPECT_FALSE(kept->tracks.contains(2 * 42));
  // With tighter fanout and reach a different split adds a stage to one sink.
  // The lower track demand must not buy that delay on a different branch.
  auto tight = drive;
  tight.fanout = 2;
  tight.reach_dbu = 25;
  tight.strengths = {
      {"BUF", 1, 1, 100, 2, 100, 2}
  };
  auto timing_limited = old_room;
  auto bounded = choose_buffer_tree(g, net, initial, tight, std::vector<double>(6, 1.), 100, 2, 100, 200, timing_limited);
  ASSERT_TRUE(bounded);
  EXPECT_FALSE(bounded->alternate);
  auto no_budget = old_room;
  EXPECT_FALSE(choose_buffer_tree(g, net, initial, drive, sink_ff, 100, 2, 0, 0, no_budget));
  EXPECT_EQ(no_budget.edge_use, old_room.edge_use);
  EXPECT_EQ(no_budget.free_sites, old_room.free_sites);
}

TEST(LegrouteGlobal, FullSourceUsesTwoLegalGuideForksOrLeavesTheBudgetUntouched) {
  auto g = grid(7, 1);
  g.tile_w = g.tile_h = 10;
  g.site = g.row_h = g.dbu = 1;
  g.placeable_sites.assign(g.size(), 20);
  Global_net net;
  net.endpoints = {0, 3, 6};
  net.pin_tile = {3, 0, 0, 6, 6};
  for (int tile : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(g.col(tile)), g.cy(g.row(tile)));
  }
  Global_tree original;
  Buffer_resources room;
  room.edge_limit.assign(2 * g.size(), 8);
  room.edge_use.assign(2 * g.size(), 0);
  room.free_sites.assign(g.size(), 20);
  room.window_sites.assign(g.size(), 20);
  room.free_pins.assign(g.size(), 0);
  room.free_pins[1] = room.free_pins[5] = 2;
  for (int t = 0; t < 6; ++t) {
    original.edges.emplace_back(t, t + 1);
    room.edge_use[2 * t] = 1;
  }
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 2, 1000};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUF", 0.2, 1, 100, 1, 100, 2});
  const auto solve = [&](double area) { return choose_buffer_tree(g, net, original, drive, std::vector<double>(4, 10.), 3000, 1, 2, area, room); };
  const auto before = room;
  EXPECT_FALSE(solve(1));
  room.free_pins[5] = 0;
  EXPECT_FALSE(solve(2));  // one stage leaves three loads at the root
  EXPECT_EQ(room.free_pins[1], 2);
  EXPECT_EQ(room.window_sites, before.window_sites);
  EXPECT_EQ(room.edge_use, before.edge_use);
  room = before;
  const auto fit = solve(2);
  ASSERT_TRUE(fit);
  EXPECT_TRUE(fit->recovered_forks);
  EXPECT_EQ(fit->topology.root.size(), 2u);
  ASSERT_EQ(fit->topology.branches.size(), 2u);
  EXPECT_EQ(fit->topology.branches[0].loads, (std::vector<int>{0, 1}));
  EXPECT_EQ(fit->topology.branches[1].loads, (std::vector<int>{2, 3}));
  EXPECT_EQ(room.free_pins[1], 0);
  EXPECT_EQ(room.free_pins[5], 0);
}

TEST(LegrouteGlobal, BlockedSourceSplitsOnItsGuideWithinTheOriginalBudgets) {
  auto g = grid(3, 1);
  g.tile_w = g.tile_h = 10;
  g.site = g.row_h = g.dbu = 1;
  g.placeable_sites = {1, 0, 1};
  g.blocked_buffer_centers = {false, true, false};
  Global_net net;
  net.endpoints = {0, 1, 2};
  net.pin_tile = {1, 0, 0, 2, 2};
  for (int tile : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(g.col(tile)), g.cy(g.row(tile)));
  }
  Global_tree guide{
      .routed = true, .edges = {{0, 1}, {1, 2}}
  };
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 2, 1000};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUF", 0.2, 1, 100, 1, 100, 2});
  for (bool windows : {false, true}) {
    Buffer_resources room;
    room.edge_limit = room.edge_use = {1, 0, 1, 0, 0, 0};
    room.free_sites = {1, 0, 1};
    room.free_pins = {2, 0, 2};
    if (windows) {
      room.window_sites.assign(g.size(), 2);
    }
    const auto solve
        = [&](size_t cells, double area) { return choose_buffer_tree(g, net, guide, drive, std::vector<double>(4, 10.), 3000, 1, cells, area, room); };
    const auto before = room;
    EXPECT_FALSE(solve(1, 2));
    EXPECT_FALSE(solve(2, 1));
    drive.strengths.front().intrinsic_ps = 1000;
    EXPECT_FALSE(solve(2, 2));
    EXPECT_STREQ(room.refusal, "sink delay");
    drive.strengths.front().intrinsic_ps = 1;
    EXPECT_EQ(room.edge_use, before.edge_use);
    EXPECT_EQ(room.free_sites, before.free_sites);
    EXPECT_EQ(room.free_pins, before.free_pins);
    EXPECT_EQ(room.window_sites, before.window_sites);
    const auto fit = solve(2, 2);
    ASSERT_TRUE(fit);
    EXPECT_TRUE(fit->recovered_forks);
    EXPECT_EQ(fit->topology.root.size(), 2u);
    ASSERT_EQ(fit->topology.branches.size(), 2u);
    EXPECT_EQ(fit->topology.branches[0].tile, 0);
    EXPECT_EQ(fit->topology.branches[1].tile, 2);
    EXPECT_EQ(fit->max_added_ps, 0.);
    EXPECT_EQ(room.edge_use, before.edge_use);
    EXPECT_EQ(room.free_sites, std::vector<double>(3, 0));
    EXPECT_EQ(room.free_pins, std::vector<double>(3, 0));
    if (windows) {
      EXPECT_EQ(room.window_sites, std::vector<double>(3, 0));
    }
  }
}

TEST(LegrouteGlobal, ForkOutsideTheGuidePaysForBothDirections) {
  auto g = grid(3, 1);
  g.tile_w = g.tile_h = 10;
  g.site = g.row_h = g.dbu = 1;
  g.placeable_sites.assign(g.size(), 20);
  Global_net net;
  net.endpoints = {0};
  net.pin_tile.assign(4, 0);
  net.pin_xy.assign(4, {g.cx(0), g.cy(0)});
  Buffer_resources room;
  room.edge_limit.assign(2 * g.size(), 2);
  room.edge_use.assign(2 * g.size(), 0);
  room.free_sites.assign(g.size(), 20);
  room.window_sites.assign(g.size(), 20);
  room.free_pins = {0, 0, 2};
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 2, 1000};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUF", 0.2, 1, 100, 1, 100, 2});
  const auto solve = [&] { return choose_buffer_tree(g, net, {}, drive, std::vector<double>(3, 10.), 3000, 1, 1, 1, room); };
  room.edge_use[2] = 1;
  const auto before = room;
  EXPECT_FALSE(solve());
  EXPECT_STREQ(room.refusal, "fork capacity");
  EXPECT_EQ(room.edge_use, before.edge_use);
  EXPECT_EQ(room.free_pins, before.free_pins);
  EXPECT_EQ(room.window_sites, before.window_sites);
  room.edge_use[2] = 0;
  const auto fit = solve();
  ASSERT_TRUE(fit);
  EXPECT_EQ(room.refusal, nullptr);
  ASSERT_EQ(fit->topology.branches.size(), 1u);
  EXPECT_EQ(fit->topology.branches[0].tile, 2);
  EXPECT_EQ(fit->topology.branches[0].loads.size(), 2u);
  EXPECT_EQ(fit->topology.root.size(), 2u);
  EXPECT_EQ(room.edge_use, (std::vector<int>{2, 0, 2, 0, 0, 0}));
  EXPECT_EQ(room.free_pins[2], 0);
}

TEST(LegrouteGlobal, HighFanoutTreeRegroupsAtAnAvailableForkAcrossTheGrid) {
  auto g = grid(9, 1);
  g.tile_w = g.tile_h = 10;
  g.site = g.row_h = g.dbu = 1;
  g.placeable_sites.assign(g.size(), 20);
  Global_net net;
  net.endpoints = {0, 8};
  net.pin_tile = {0, 8, 8, 8, 8};
  for (int tile : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(g.col(tile)), g.cy(g.row(tile)));
  }
  Global_tree original;
  Buffer_resources room;
  room.edge_limit.assign(2 * g.size(), 8);
  room.edge_use.assign(2 * g.size(), 0);
  room.free_sites.assign(g.size(), 20);
  room.window_sites.assign(g.size(), 20);
  room.free_pins.assign(g.size(), 0);
  room.free_pins[3] = 4;
  for (int t = 0; t < 8; ++t) {
    original.edges.emplace_back(t, t + 1);
    room.edge_use[2 * t] = 1;
  }
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 2, 1000};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUF", 0.2, 1, 100, 1, 100, 2});
  const auto original_room = room;
  auto split = choose_buffer_tree(g, net, original, drive, std::vector<double>(4, 10.), 3000, 1, 10, 10, room);
  ASSERT_TRUE(split);
  EXPECT_TRUE(split->recovered_forks);
  ASSERT_EQ(split->topology.branches.size(), 2u);
  std::vector<int> sinks;
  for (const auto& b : split->topology.branches) {
    EXPECT_EQ(b.tile, 3);
    sinks.insert(sinks.end(), b.loads.begin(), b.loads.end());
  }
  std::ranges::sort(sinks);
  EXPECT_EQ(sinks, (std::vector<int>{0, 1, 2, 3}));
  EXPECT_EQ(room.free_pins[3], 0);
  EXPECT_EQ(split->max_added_ps, 0.);
  // A very slow minimum cell cannot justify changing any sink relative to the direct net.
  drive.strengths.front().intrinsic_ps = 1000;
  room = original_room;
  EXPECT_FALSE(choose_buffer_tree(g, net, original, drive, std::vector<double>(4, 10.), 3000, 1, 10, 10, room));
  EXPECT_EQ(room.edge_use, original_room.edge_use);
}

TEST(LegrouteGlobal, ANetPastTheReachKeepsItsRepeatersWhenOneRepeaterTileHasNoRoom) {
  // one sink eight tiles away, reach three tiles: the repeaters the reach asks for land on tiles without a free pin.
  // The net has fewer sinks than the fanout limit, and still must not fall back to its bare wire.
  auto g = grid(9, 1);
  g.tile_w = g.tile_h = 10;
  g.site = g.row_h = g.dbu = 1;
  g.placeable_sites.assign(g.size(), 20);
  Global_net net;
  net.endpoints = {0, 8};
  net.pin_tile = {0, 8};
  for (int tile : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(g.col(tile)), g.cy(g.row(tile)));
  }
  Global_tree original;
  Buffer_resources room;
  room.edge_limit.assign(2 * g.size(), 8);
  room.edge_use.assign(2 * g.size(), 0);
  room.free_sites.assign(g.size(), 20);
  room.window_sites.assign(g.size(), 20);
  room.free_pins.assign(g.size(), 0);
  room.free_pins[1] = room.free_pins[4] = room.free_pins[7] = 2;
  for (int t = 0; t < 8; ++t) {
    original.edges.emplace_back(t, t + 1);
    room.edge_use[2 * t] = 1;
  }
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 4, 30};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUF", 0.2, 1, 100, 1, 100, 4});
  // The strength of the source is not known for a port, or for a memory whose delay does not depend on its load. The
  // wire alone is slow enough then.
  for (const double source_ohm : {3000., 0.}) {
    SCOPED_TRACE(source_ohm);
    if (source_ohm == 0) {
      drive.wire_ohm_dbu = 10;
      drive.wire_cap_ff_dbu = 1;
    }
    auto left = room;
    const auto chain = choose_buffer_tree(g, net, original, drive, std::vector<double>(1, 10.), source_ohm, 1, 10, 10, left);
    ASSERT_TRUE(chain);
    EXPECT_TRUE(chain->recovered_forks);
    ASSERT_FALSE(chain->topology.branches.empty());
    for (const auto& b : chain->topology.branches) {
      EXPECT_TRUE(b.tile == 1 || b.tile == 4 || b.tile == 7) << b.tile;
    }
  }
}

TEST(LegrouteGlobal, RootIsolationAccountsForTheActualSourceResistance) {
  auto g = grid(1, 1);
  g.tile_w = g.tile_h = 10;
  g.dbu = g.site = g.row_h = 1;
  Global_net net;
  net.endpoints = {0};
  net.pin_tile = {0, 0, 0};
  net.pin_xy = {
      {5, 5},
      {5, 5},
      {5, 5}
  };
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 4, 100};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUF", 1, 5, 100, 2, 100, 4});
  Buffer_resources room{
      {0, 0},
      {0, 0},
      {10},
      {10}
  };
  const std::vector<double> sink_ff{5., 5.};
  EXPECT_FALSE(choose_buffer_tree(g, net, {}, drive, sink_ff, 50, 2, 1, 2, room));
  auto isolated = choose_buffer_tree(g, net, {}, drive, sink_ff, 3000, 2, 1, 2, room);
  ASSERT_TRUE(isolated);
  EXPECT_EQ(isolated->topology.root, std::vector<int>{-1});
  EXPECT_EQ(room.free_sites[0], 8.);
  EXPECT_EQ(room.free_pins[0], 8.);
  EXPECT_DOUBLE_EQ(isolated->arrival_ps[0], 9.);
  g.placeable_sites = {10};
  // The five-by-five window has one site left after CTS. The two-site buffer
  // cannot be admitted even though this tile still has eight free sites.
  room.window_sites = {1};
  EXPECT_FALSE(choose_buffer_tree(g, net, {}, drive, sink_ff, 3000, 2, 1, 2, room));
  EXPECT_EQ(room.free_sites[0], 8.);
  EXPECT_EQ(room.window_sites[0], 1.);
  room.window_sites[0] = 2;
  EXPECT_TRUE(choose_buffer_tree(g, net, {}, drive, sink_ff, 3000, 2, 1, 2, room));
  EXPECT_EQ(room.window_sites[0], 0.);
}

TEST(LegrouteGlobal, CriticalSinkStaysOnTheSourceOnlyWhenTheNetSlackImproves) {
  auto g = grid(1, 1);
  g.tile_w = g.tile_h = 10;
  g.dbu = g.site = g.row_h = 1;
  Global_net net;
  net.endpoints = {0};
  net.pin_tile.assign(9, 0);
  net.pin_xy.assign(9, {5, 5});
  net.crit = 1;
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 4, 100};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUF", 1, 5, 100, 2, 100, 4});
  const Buffer_resources free_room{
      {0, 0},
      {0, 0},
      {20},
      {20}
  };
  const std::vector<double> sink_ff(8, 5.);
  // Every sink behind a stage: the source (100 ohm) drives the stage inputs and each stage its sinks.
  auto room = free_room;
  const auto balanced = choose_buffer_tree(g, net, {}, drive, sink_ff, 100, 2, 8, 100, room);
  ASSERT_TRUE(balanced);
  EXPECT_EQ(balanced->direct_sinks, 0u);
  // One sink sets the slack of the net: it stays on the source and loses the stage delay.
  std::vector<double> slack(8, 100.);
  slack[3] = 0;
  room = free_room;
  const auto critical = choose_buffer_tree(g, net, {}, drive, sink_ff, 100, 2, 8, 100, room, slack);
  ASSERT_TRUE(critical);
  EXPECT_EQ(critical->direct_sinks, 1u);
  EXPECT_GT(critical->direct_gain_ps, 1.);
  EXPECT_NE(std::ranges::find(critical->topology.root, 3), critical->topology.root.end());
  EXPECT_LT(critical->arrival_ps[3], balanced->arrival_ps[3] - 1.);
  EXPECT_EQ(room.free_sites[0], free_room.free_sites[0] - 2. * critical->masters.size());
  // With the same slack on every sink a direct sink only loads the source for the others: the balanced tree stays.
  room = free_room;
  const auto even = choose_buffer_tree(g, net, {}, drive, sink_ff, 100, 2, 8, 100, room, std::vector<double>(8, 0.));
  ASSERT_TRUE(even);
  EXPECT_EQ(even->direct_sinks, 0u);
  EXPECT_EQ(even->arrival_ps, balanced->arrival_ps);
  // A net outside the critical window keeps the balanced tree whatever its sinks' slacks are.
  net.crit = 0;
  room = free_room;
  const auto relaxed = choose_buffer_tree(g, net, {}, drive, sink_ff, 100, 2, 8, 100, room, slack);
  ASSERT_TRUE(relaxed);
  EXPECT_EQ(relaxed->direct_sinks, 0u);
}

TEST(LegrouteGlobal, SlackDrivenTreeReplacesTheCountedOneOnlyWhenTheNetSlackImproves) {
  // Six sinks next to the source and one critical sink twenty gcells away on a resistive wire (8 kohm, 40 fF) that
  // the reach of the counted tree does not repeat.
  auto g = grid(21, 1);
  g.tile_w = g.tile_h = 100;
  g.dbu = g.site = g.row_h = 1;
  Global_net net;
  net.endpoints = {0, 1, 20};
  net.pin_tile.assign(7, 1);
  net.pin_tile.front() = 0;
  net.pin_tile.push_back(20);
  for (int tile : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(g.col(tile)), g.cy(g.row(tile)));
  }
  net.crit = 1;
  Global_tree route;
  for (int t = 0; t < 20; ++t) {
    route.edges.emplace_back(t, t + 1);
  }
  Legroute_options::Buffer_drive drive{"BUFx1", "A", "Y", 4, 2500};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUFx1", 1, 10, 1000, 1, 0, 4});
  drive.strengths.push_back({"BUFx4", 4, 8, 250, 4, 0, 4});
  drive.wire_ohm_dbu = 4;
  drive.wire_cap_ff_dbu = 0.02;
  drive.timed_trees = true;
  Buffer_resources free_room;
  free_room.edge_limit.assign(2 * g.size(), 8);
  free_room.edge_use.assign(2 * g.size(), 0);
  free_room.free_sites.assign(g.size(), 100);
  free_room.free_pins.assign(g.size(), 100);
  for (auto [a, b] : route.edges) {
    ++free_room.edge_use[2 * a];
  }
  const std::vector<double> sink_ff(7, 2.);
  std::vector<double> slack(7, 500.);
  slack.back() = 0;
  const auto worst = [&](const Buffer_fit& f) {
    double least = INFINITY;
    for (size_t i = 0; i < slack.size(); ++i) {
      least = std::min(least, slack[i] - f.arrival_ps[i]);
    }
    return least;
  };
  auto counted_only = drive;
  counted_only.timed_trees = false;
  auto room = free_room;
  const auto counted = choose_buffer_tree(g, net, route, counted_only, sink_ff, 1000, 1, 32, 1000, room, slack);
  ASSERT_TRUE(counted);
  EXPECT_FALSE(counted->timed);
  room = free_room;
  const auto timed = choose_buffer_tree(g, net, route, drive, sink_ff, 1000, 1, 32, 1000, room, slack);
  ASSERT_TRUE(timed);
  EXPECT_TRUE(timed->timed);
  EXPECT_GT(timed->timed_gain_ps, 1.);
  EXPECT_GE(worst(*timed) - worst(*counted), timed->timed_gain_ps - 1e-6);
  // The sinks with slack to spare pay for none of it beyond the margin: none arrives later than in the counted tree.
  for (size_t i = 0; i < sink_ff.size(); ++i) {
    EXPECT_LE(timed->arrival_ps[i], counted->arrival_ps[i] + drive.timed_sink_margin * drive.path_ps + 1e-6) << i;
  }
  // Every sink is driven once, every stage by an earlier one or the source, and the room is charged for the tree kept.
  std::vector<unsigned> seen(sink_ff.size()), used(timed->topology.branches.size());
  const auto visit = [&](const std::vector<int>& loads, size_t parent) {
    for (int id : loads) {
      if (id < 0) {
        ASSERT_LT(size_t(-1 - id), parent);
        ++used[-1 - id];
      } else {
        ++seen[id];
      }
    }
  };
  for (size_t i = 0; i < timed->topology.branches.size(); ++i) {
    visit(timed->topology.branches[i].loads, i);
  }
  visit(timed->topology.root, timed->topology.branches.size());
  EXPECT_TRUE(std::ranges::all_of(seen, [](unsigned n) { return n == 1; }));
  EXPECT_TRUE(std::ranges::all_of(used, [](unsigned n) { return n == 1; }));
  ASSERT_EQ(timed->masters.size(), timed->topology.branches.size());
  double charged = 0;
  for (size_t t = 0; t < g.size(); ++t) {
    charged += free_room.free_sites[t] - room.free_sites[t];
  }
  EXPECT_NEAR(charged, timed->area, 1e-9);
  // Single tiles without a free site do not stop it: the cells around make room. Tracks would.
  room = free_room;
  room.free_sites.assign(g.size(), 0);
  const auto crowded = choose_buffer_tree(g, net, route, drive, sink_ff, 1000, 1, 32, 1000, room, slack);
  ASSERT_TRUE(crowded);
  EXPECT_TRUE(crowded->timed);
  EXPECT_EQ(crowded->arrival_ps, timed->arrival_ps);
  // Off the critical window the counted tree stays.
  net.crit = 0;
  room = free_room;
  const auto relaxed = choose_buffer_tree(g, net, route, drive, sink_ff, 1000, 1, 32, 1000, room, slack);
  ASSERT_TRUE(relaxed);
  EXPECT_FALSE(relaxed->timed);
  // No buffer budget beyond the counted tree's: the timed tree is not taken when it does not fit.
  net.crit = 1;
  room = free_room;
  const auto tight = choose_buffer_tree(g, net, route, drive, sink_ff, 1000, 1, counted->masters.size(), counted->area, room, slack);
  ASSERT_TRUE(tight);
  EXPECT_LE(tight->masters.size(), counted->masters.size());
  EXPECT_LE(tight->area, counted->area + 1e-9);
}

TEST(LegrouteGlobal, TheSearchBySlackKeepsToTheTilesWithRoom) {
  // Many readers twenty gcells from a weak source: all in one tile, behind a macro that covers tiles 6 to 14.
  auto g = grid(21, 1);
  g.tile_w = g.tile_h = 100;
  g.dbu = g.site = g.row_h = 1;
  g.placeable_sites.assign(g.size(), 100);
  g.blocked_buffer_centers.assign(g.size(), false);
  for (int t = 6; t <= 14; ++t) {
    g.blocked_buffer_centers[t] = true;
  }
  Global_net net;
  net.endpoints = {0, 20};
  net.pin_tile.assign(13, 20);
  net.pin_tile.front() = 0;
  for (int tile : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(g.col(tile)), g.cy(g.row(tile)));
  }
  net.crit = 1;
  Global_tree route;
  for (int t = 0; t < 20; ++t) {
    route.edges.emplace_back(t, t + 1);
  }
  Legroute_options::Buffer_drive drive{"BUFx1", "A", "Y", 16, 400};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUFx1", 1, 10, 1000, 1, 0, 16});
  drive.strengths.push_back({"BUFx4", 4, 8, 250, 4, 0, 16});
  drive.wire_ohm_dbu = 4;
  drive.wire_cap_ff_dbu = .02;
  Buffer_resources free_room;
  free_room.edge_limit.assign(2 * g.size(), 8);
  free_room.edge_use.assign(2 * g.size(), 0);
  free_room.free_sites.assign(g.size(), 100);
  free_room.window_sites.assign(g.size(), 100);
  free_room.free_pins.assign(g.size(), 100);
  for (auto [a, b] : route.edges) {
    ++free_room.edge_use[2 * a];
  }
  const std::vector<double> sink_ff(12, 2.), slack(12, 0.);
  const auto solve = [&](Buffer_resources& room) { return choose_buffer_tree(g, net, route, drive, sink_ff, 1000, 1, 32, 1000, room, slack); };
  const auto worst = [&](const Buffer_fit& f) { return -*std::ranges::max_element(f.arrival_ps); };
  const double bare = unbuffered_slack(g, net, route, drive, sink_ff, slack, 1000);
  auto room = free_room;
  const auto first = solve(room);
  ASSERT_TRUE(first);
  EXPECT_TRUE(first->timed);
  EXPECT_GT(worst(*first), bare + 100);
  // The tiles of that tree take no more pins: the next one stands beside them, and still beats the wire without buffers.
  auto less = free_room;
  for (const auto& b : first->topology.branches) {
    less.free_pins[b.tile] = 0;
  }
  room = less;
  const auto second = solve(room);
  ASSERT_TRUE(second);
  EXPECT_TRUE(second->timed);
  EXPECT_GT(worst(*second), bare + 100);
  for (const auto& b : second->topology.branches) {
    EXPECT_EQ(less.free_pins[b.tile], 100) << b.tile;
  }
  // Every tile takes a pin pair, but the windows only hold small buffers, one or two of them.
  auto small = free_room;
  small.window_sites.assign(g.size(), 2);
  room = small;
  const auto third = solve(room);
  ASSERT_TRUE(third);
  EXPECT_GT(worst(*third), bare + 100);
  EXPECT_TRUE(std::ranges::all_of(room.window_sites, [](double left) { return left >= -1e-9; }));
  // No room at all: the net keeps its wire, and nothing is charged.
  auto none = free_room;
  none.window_sites.assign(g.size(), 0);
  room = none;
  EXPECT_FALSE(solve(room));
  EXPECT_EQ(room.edge_use, none.edge_use);
  EXPECT_EQ(room.free_pins, none.free_pins);
}

// Twelve readers in the tile of their source, which may drive eight loads.
struct Twelve_readers {
  Grid g = grid(1, 1);
  Global_net net;
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 8, 1000};
  double source_ohm, reader_ff;
  Twelve_readers(double driver_ohm, double load_ff, double input_ff, double buffer_ps, double buffer_ohm) : source_ohm(driver_ohm), reader_ff(load_ff) {
    g.tile_w = g.tile_h = 100;
    g.dbu = g.site = g.row_h = 1;
    net.endpoints = {0};
    net.pin_tile.assign(13, 0);
    net.pin_xy.assign(13, {50, 50});
    net.crit = 1;
    drive.path_ps = 1000;
    drive.strengths = {
        {"BUF", input_ff, buffer_ps, buffer_ohm, 1, 0, 8}
    };
  }
  std::optional<Buffer_fit> tree(const std::vector<double>& slack, double critical_slack = 0) const {
    Buffer_resources room;
    room.edge_limit = {8, 8};
    room.edge_use = {0, 0};
    room.free_sites = {1000};
    room.free_pins = {1000};
    room.critical_slack_ps = critical_slack;
    return choose_buffer_tree(g, net, {.routed = true}, drive, std::vector<double>(12, reader_ff), source_ohm, 1, 32, 1000, room, slack);
  }
  // The tree by the number of the readers alone, and the four readers that are not behind its full stage.
  Buffer_fit counted() const {
    auto f = *this;
    f.drive.timed_trees = false;
    return f.tree(std::vector<double>(12, 0)).value();
  }
  std::vector<int> early() const {
    const auto tree = counted();
    std::vector<int> readers;
    for (int i = 0; i < 12; ++i) {
      if (tree.arrival_ps[size_t(i)] < last(tree) - 1) {
        readers.push_back(i);
      }
    }
    return readers;
  }
  static double last(const Buffer_fit& f) { return *std::ranges::max_element(f.arrival_ps); }
};

// The counted tree has a stage with eight readers and one with four. Two stages with six are better for the eight and worse for the four.
// All are critical, so that nothing is gained by keeping the four early.
TEST(LegrouteGlobal, TheReadersOfACriticalNetWaitForEachOther) {
  const Twelve_readers f(5000, 6, 3, 30, 1000);
  const auto counted = f.counted();
  const auto early = f.early();
  ASSERT_EQ(early.size(), 4u);
  EXPECT_NEAR(counted.arrival_ps[size_t(early[0])], 84, 1e-9);
  EXPECT_NEAR(f.last(counted), 108, 1e-9);
  const std::vector<double> slack(12, 0);
  const auto tree = f.tree(slack);
  ASSERT_TRUE(tree);
  EXPECT_TRUE(tree->timed);
  EXPECT_NEAR(f.last(*tree), 96, 1e-9);
}

// Here the source drives the four itself, and they would lose more time than the eight win.
TEST(LegrouteGlobal, TheReadersOfACriticalNetMissNoMoreTimeTogether) {
  const Twelve_readers f(5000, .995, 4, 5, 2500);
  const auto early = f.early();
  ASSERT_EQ(early.size(), 4u);
  std::vector<double> slack(12, 0);
  const auto kept = f.tree(slack);
  ASSERT_TRUE(kept);
  EXPECT_FALSE(kept->timed);
  // With time to spare they miss none.
  for (int reader : early) {
    slack[size_t(reader)] = 1000;
  }
  const auto tree = f.tree(slack);
  ASSERT_TRUE(tree);
  EXPECT_TRUE(tree->timed);
  EXPECT_LT(f.last(*tree), f.last(*kept) - 4);
}

// The source is over its limit with every tree that has buffers of this size. One hundredth more of that is no reason to stay late.
TEST(LegrouteGlobal, ALimitThatNoTreeKeepsDoesNotDecideByAHair) {
  const auto timed = [](double reader_ff) {
    Twelve_readers f(5000, reader_ff, 4, 5, 2500);
    f.net.source_max_ff = 4;  // the two stages of the timed tree have 8 fF, the stage and the readers of the counted one a little less
    std::vector<double> slack(12, 0);
    for (int reader : f.early()) {
      slack[size_t(reader)] = 1000;
    }
    const auto tree = f.tree(slack);
    return tree && tree->timed;
  };
  EXPECT_TRUE(timed(.995));  // 7.98 fF
  EXPECT_FALSE(timed(.9));   // 7.6 fF
}

TEST(LegrouteGlobal, ATimedTreeWithoutBuffersLeavesTheNetToItsSource) {
  // The way is longer than the reach of a repeater, but the source is strong and the wire fast: a repeater only adds its own delay, so
  // the search for the best worst slack ends with the source alone. There is nothing to build then, and the net keeps its wires.
  auto g = grid(21, 1);
  g.tile_w = g.tile_h = 100;
  g.dbu = g.site = g.row_h = 1;
  Global_net net;
  net.endpoints = net.pin_tile = {0, 10, 20};
  for (int tile : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(g.col(tile)), g.cy(g.row(tile)));
  }
  net.crit = 1;
  Global_tree route;
  for (int t = 0; t < 20; ++t) {
    route.edges.emplace_back(t, t + 1);
  }
  Legroute_options::Buffer_drive drive{"BUFx1", "A", "Y", 4, 700};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUFx1", 1, 10, 1000, 1, 0, 4});
  drive.strengths.push_back({"BUFx4", 4, 8, 250, 4, 0, 4});
  drive.wire_ohm_dbu = .01;
  drive.wire_cap_ff_dbu = .001;
  drive.timed_trees = false;
  Buffer_resources free_room;
  free_room.edge_limit.assign(2 * g.size(), 8);
  free_room.edge_use.assign(2 * g.size(), 0);
  free_room.free_sites.assign(g.size(), 100);
  free_room.free_pins.assign(g.size(), 100);
  for (auto [a, b] : route.edges) {
    ++free_room.edge_use[2 * a];
  }
  const std::vector<double> sink_ff(2, 2.), slack(2, 0.);
  auto room = free_room;
  const auto counted = choose_buffer_tree(g, net, route, drive, sink_ff, 50, 1, 32, 1000, room, slack);
  ASSERT_TRUE(counted);
  EXPECT_FALSE(counted->masters.empty());
  drive.timed_trees = true;
  room = free_room;
  EXPECT_FALSE(choose_buffer_tree(g, net, route, drive, sink_ff, 50, 1, 32, 1000, room, slack));
  EXPECT_STREQ(room.refusal, "no branch");
  EXPECT_EQ(room.edge_use, free_room.edge_use);
  EXPECT_EQ(room.free_sites, free_room.free_sites);
  EXPECT_EQ(room.free_pins, free_room.free_pins);
}

TEST(LegrouteGlobal, SlackDrivenTreeLetsAReaderWaitAndSavesACriticalOneOfAShortNet) {
  // One gcell, three readers, a weak source. No buffer serves the whole net better than the source, but the two readers that can
  // wait do well behind a small one, and take their load off the critical reader.
  auto g = grid(1, 1);
  g.tile_w = g.tile_h = 10;
  g.dbu = g.site = g.row_h = 1;
  Global_net net;
  net.endpoints = {0};
  net.pin_tile.assign(4, 0);
  net.pin_xy.assign(4, {5, 5});
  net.crit = 1;
  Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 4, 100};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUF", 1, 20, 2000, 2, 100, 4});
  const Buffer_resources free_room{
      {0, 0},
      {0, 0},
      {20},
      {20}
  };
  const std::vector<double> sink_ff{5., 5., 5.}, slack{0., 200., 200.};
  auto room = free_room;
  auto counted_only = drive;
  counted_only.timed_trees = false;
  EXPECT_FALSE(choose_buffer_tree(g, net, {}, counted_only, sink_ff, 1000, 2, 8, 100, room, slack));  // 15 ps to every reader
  room = free_room;
  room.critical_slack_ps = 50;
  const auto shielded = choose_buffer_tree(g, net, {}, drive, sink_ff, 1000, 2, 8, 100, room, slack);
  ASSERT_TRUE(shielded);
  EXPECT_TRUE(shielded->timed);
  EXPECT_EQ(shielded->masters.size(), 1u);
  EXPECT_NEAR(shielded->arrival_ps[0], 6., 1e-9);  // its own load and the input of the buffer
  EXPECT_GT(shielded->arrival_ps[1], 15. + drive.timed_sink_margin * drive.path_ps);
  EXPECT_GT(slack[1] - shielded->arrival_ps[1], room.critical_slack_ps);
  // The others must not become critical in turn.
  room = free_room;
  room.critical_slack_ps = 180;
  EXPECT_FALSE(choose_buffer_tree(g, net, {}, drive, sink_ff, 1000, 2, 8, 100, room, slack));
  // A net with some slack left gets the search once its delay takes it below the critical nets.
  net.crit = 0;
  const std::vector<double> later{60., 200., 200.};
  for (const double critical : {40., 50.}) {
    room = free_room;
    room.critical_slack_ps = critical;
    EXPECT_EQ(choose_buffer_tree(g, net, {}, drive, sink_ff, 1000, 2, 8, 100, room, later).has_value(), critical == 50.);
  }
}

TEST(LegrouteGlobal, ABareSourceOverItsLimitReplacesNoLegalTree) {
  // Seven light readers along a row of gcells with little room, and a strong source that may drive four. The trees that the search by
  // slack asks for do not fit. With their gcells closed it ends with the source alone, 9 ps faster than the tree of the counted kind.
  auto g = grid(6, 1);
  g.tile_w = g.tile_h = 100;
  g.dbu = g.site = g.row_h = 1;
  g.placeable_sites.assign(g.size(), 10);
  Global_net net;
  net.endpoints = {0, 5};
  net.pin_tile = {0, 5, 1, 2, 4, 2, 2, 0};
  for (int tile : net.pin_tile) {
    net.pin_xy.emplace_back(g.cx(g.col(tile)), g.cy(g.row(tile)));
  }
  net.crit = 1;
  Global_tree route;
  for (int t = 0; t + 1 < 6; ++t) {
    route.edges.emplace_back(t, t + 1);
  }
  Legroute_options::Buffer_drive drive{"BUFx1", "A", "Y", 4, 1000};
  drive.path_ps = 1000;
  drive.strengths.push_back({"BUFx1", 1, 10, 1000, 1, 0, 4});
  drive.strengths.push_back({"BUFx4", 4, 8, 250, 4, 0, 4});
  drive.wire_ohm_dbu = .5;
  drive.wire_cap_ff_dbu = .01;
  Buffer_resources room;
  room.edge_limit.assign(2 * g.size(), 8);
  room.edge_use.assign(2 * g.size(), 0);
  room.free_sites.assign(g.size(), 10);
  room.window_sites.assign(g.size(), 4);
  room.free_pins = {2, 2, 4, 2, 4, 2};
  for (auto [a, b] : route.edges) {
    ++room.edge_use[2 * size_t(a)];
  }
  const std::vector<double> slack{10, 0, 0, 10, 0, 10, 10};
  const auto tree = choose_buffer_tree(g, net, route, drive, std::vector<double>(7, .5), 50, 1, 32, 1000, room, slack);
  ASSERT_TRUE(tree) << room.refusal;
  EXPECT_LE(tree->topology.root.size(), 4u);
  EXPECT_EQ(tree->electrical_excess, 0);
}

TEST(LegrouteGlobal, AStageForACriticalNetPaysForItself) {
  // Three readers with a weak source: 18 ps to each. A buffer takes 3 ps of that source, its own delay and 6 ps for the readers.
  auto g = grid(1, 1);
  g.tile_w = g.tile_h = 10;
  g.dbu = g.site = g.row_h = 1;
  Global_net net;
  net.endpoints = {0};
  net.pin_tile.assign(4, 0);
  net.pin_xy.assign(4, {5, 5});
  net.crit = 1;
  const auto buffers = [&](double own_ps, double path_ps) {
    Legroute_options::Buffer_drive drive{"BUF", "A", "Y", 4, 100};
    drive.path_ps = path_ps;
    drive.strengths.push_back({"BUF", 1, own_ps, 1000, 2, 100, 4});
    Buffer_resources room{
        {0, 0},
        {0, 0},
        {20},
        {20}
    };
    const auto tree = choose_buffer_tree(g, net, {}, drive, {2., 2., 2.}, 3000, 2, 8, 100, room, std::vector<double>(3, 0.));
    return tree ? tree->masters.size() : 0;
  };
  EXPECT_EQ(buffers(8, 1000), 0u);  // 1 ps, less than Buffer_drive::timed_buffer_cost of the critical path
  EXPECT_EQ(buffers(5, 1000), 1u);
  // The same picoseconds are much for a fast clock and nothing for a slow one.
  EXPECT_EQ(buffers(8, 300), 1u);
  EXPECT_EQ(buffers(5, 5000), 0u);
}

TEST(LegrouteGlobal, LatePinRepairPreservesAnExistingDetour) {
  const auto g = grid(3, 2);
  std::vector<int> cap(g.size(), 1);
  gcell::Hints::Net old;
  old.edges = {0, 3, 3, 4, 4, 5, 2, 5};
  Global_net stable, changed;
  stable.endpoints = {0, 2};
  stable.retained = &old;
  changed.endpoints = {0, 1};
  auto result = global_route(g, cap, cap, 1, {stable, changed}, 1, 4);
  ASSERT_EQ(result.unrouted, 0u);
  EXPECT_EQ(result.overflow_tracks, 0u);
  EXPECT_EQ(result.trees[0].edges.size(), 4u);
  EXPECT_EQ(result.trees[1].edges.size(), 1u);
  check_tree(g, result.trees[0], stable.endpoints);
  cap[3] = 0;  // the old first turn was taken by a fixed clock wire
  result = global_route(g, cap, cap, 1, {stable}, 1, 4);
  check_tree(g, result.trees[0], stable.endpoints);
  EXPECT_EQ(result.trees[0].edges.size(), 2u);
}
TEST(LegrouteGlobal, AKeptWayGivesWayOnlyWhereTheOtherNetHasNone) {
  // Tile 1 has no way up, and the kept net takes both of its other edges. Only the kept net can go around.
  const auto g = grid(3, 2);
  std::vector<int> cap_h(g.size(), 1), cap_v(g.size(), 1);
  gcell::Hints::Net old;
  old.edges = {0, 1, 1, 2};
  Global_net stable, changed;
  stable.endpoints = {0, 2};
  stable.retained = &old;
  changed.endpoints = {1, 2};
  cap_v[1] = 0;
  auto result = global_route(g, cap_h, cap_v, 1, {stable, changed}, 1, 8);
  EXPECT_EQ(result.overflow_tracks, 0u);
  check_tree(g, result.trees[0], stable.endpoints);
  check_tree(g, result.trees[1], changed.endpoints);
  EXPECT_EQ(result.trees[0].edges.size(), 4u);
  EXPECT_EQ(result.trees[1].edges.size(), 1u);
  cap_v[1] = 1;  // now the changed net has a way of its own
  result = global_route(g, cap_h, cap_v, 1, {stable, changed}, 1, 8);
  EXPECT_EQ(result.overflow_tracks, 0u);
  EXPECT_EQ(result.trees[0].edges, (std::vector<std::pair<int, int>>{
                                       {0, 1},
                                       {1, 2}
  }));
}
TEST(LegrouteGlobal, TheNetWithTheShortestDetourLeavesAFullEdge) {
  // Eight tracks from row 2 to row 3 of the first column, and one long way round through the last column. The last net of
  // the order pays for the ninth track, but its pins on both sides make its way round longer than that of the others.
  const auto g = grid(12, 6);
  std::vector<int> cap_h(g.size(), 0), cap_v(g.size(), 0);
  for (int c = 0; c < g.cols; ++c) {
    cap_h[g.tile(c, 0)] = cap_h[g.tile(c, 5)] = 100;
  }
  for (int r = 0; r < g.rows; ++r) {
    cap_v[g.tile(0, r)] = r == 2 ? 8 : 100;
    cap_v[g.tile(11, r)] = 100;
  }
  Global_net through, last;
  through.endpoints = {g.tile(0, 0), g.tile(0, 5)};
  last.endpoints = {g.tile(0, 0), g.tile(0, 1), g.tile(0, 2), g.tile(0, 3), g.tile(0, 4), g.tile(0, 5)};
  std::vector<Global_net> nets(8, through);
  nets.push_back(last);
  const auto result = global_route(g, cap_h, cap_v, 1, nets, 8, 16);
  EXPECT_EQ(result.overflow_tracks, 0u);
  EXPECT_EQ(result.detours, 1u);
  EXPECT_EQ(result.trees.back().edges.size(), 5u);
  for (size_t i = 0; i < nets.size(); ++i) {
    check_tree(g, result.trees[i], nets[i].endpoints);
  }
  EXPECT_EQ(std::ranges::count(result.trees, 27u, [](const auto& tree) { return tree.edges.size(); }), 1);
}
TEST(LegrouteGlobal, ALookForADetourIsNoFailedSearch) {
  // Two nets end in a pocket with one track. Neither has a detour, and to find that out costs more than the budget of a net.
  const auto g = grid(40, 40);
  std::vector<int> cap_h(g.size(), 100), cap_v(g.size(), 100);
  const int pocket = g.tile(20, 20);
  cap_h[pocket] = 1;
  cap_h[g.tile(21, 20)] = cap_v[pocket] = 0;
  Global_net net;
  net.endpoints = {g.tile(15, 20), pocket};
  const auto result = global_route(g, cap_h, cap_v, 1, {net, net}, 8, 16, 1000);
  EXPECT_EQ(result.overflow_tracks, 1u);
  EXPECT_EQ(result.unrouted, 0u);
  EXPECT_GT(result.search_pops, 1000u);
  EXPECT_EQ(result.search_limited, 0u);
}
TEST(LegrouteGlobal, ANetKeepsItsEarlierWayWhileThereIsRoom) {
  const auto g = grid(6, 4);
  std::vector<int> cap_h(g.size(), 2), cap_v(g.size(), 2);
  Global_net net;
  net.endpoints = net.pin_tile = {g.tile(0, 0), g.tile(5, 3)};
  net.pin_xy = {
      {0, 0},
      {5, 3}
  };
  const auto route = [&] { return global_route(g, cap_h, cap_v, 1, {net}, 2, 4, 0, 1, true); };
  const auto first = route();
  const auto& way = first.trees[0];
  check_tree(g, way, net.endpoints);
  ASSERT_FALSE(way.steiner.terminals.empty());
  net.before = &way;
  auto again = route();
  EXPECT_EQ(again.trees[0].edges, way.edges);
  EXPECT_EQ(again.trees[0].steiner.terminals, way.steiner.terminals);
  EXPECT_EQ(again.pattern_attempts + again.search_pops, 0u);
  net.pin_xy[1] = {6, 3};  // the pin moved, but it is still in its tile
  again = route();
  EXPECT_EQ(again.trees[0].edges, way.edges);
  EXPECT_TRUE(again.trees[0].steiner.terminals.empty());
  const auto taken = way.edges.front();
  (g.row(taken.first) == g.row(taken.second) ? cap_h : cap_v)[size_t(taken.first)] = 0;
  again = route();
  check_tree(g, again.trees[0], net.endpoints);
  EXPECT_EQ(std::ranges::count(again.trees[0].edges, taken), 0);
}

TEST(LegrouteGlobal, ABareWayOverAMacroCostsMoreTheLongerItIs) {
  auto g = grid(16, 3);
  g.tile_w = g.tile_h = 1000;
  g.placeable_sites.assign(g.size(), 10);
  g.blocked_buffer_centers.assign(g.size(), false);
  for (const auto& [row, first, last] : {
           std::array{0, 5,  6},
           {1, 5,  8},
           {2, 3, 11}
  }) {
    for (int c = first; c <= last; ++c) {
      g.blocked_buffer_centers[size_t(g.tile(c, row))] = true;
    }
  }
  Legroute_options::Buffer_drive drive{"buf", "A", "Y", 8, 4000};
  drive.path_ps = 1000;
  drive.strengths = {
      {"buf", 1, 10, 1000, 1, 0, 8}
  };
  EXPECT_TRUE(crossing_price(g, drive).h.empty());  // nothing is known about the wire
  drive.wire_ohm_dbu = .5;
  drive.wire_cap_ff_dbu = .011;  // best with a repeater every two tiles
  const auto price = crossing_price(g, drive);
  const auto at = [&](int c, int r) { return price.h[size_t(g.tile(c, r))]; };
  EXPECT_EQ(at(0, 1), 0);
  EXPECT_EQ(at(5, 0), 0);  // no longer than the way between two repeaters
  EXPECT_GT(at(5, 1), 0);
  EXPECT_GT(at(5, 2), 2 * at(5, 1));
  EXPECT_EQ(at(4, 1), at(5, 1));  // the steps onto the macro and off it are part of the way
  EXPECT_EQ(at(8, 1), at(5, 1));
  EXPECT_EQ(at(9, 1), 0);
  EXPECT_EQ(price.v[size_t(g.tile(0, 0))], 0);
  g.blocked_buffer_centers.clear();
  EXPECT_TRUE(crossing_price(g, drive).h.empty());
}

TEST(LegrouteGlobal, ALongNetGoesAroundAMacroWhenThatIsSooner) {
  const auto g = grid(20, 9);
  const std::vector<int> cap(g.size(), 10);
  Global_net net;
  net.endpoints = {g.tile(1, 4), g.tile(18, 4)};
  const auto steps_over_it = [&](bool repeated, float price) {
    Crossing crossing;
    crossing.h.assign(g.size(), 0);
    crossing.v.assign(g.size(), 0);
    for (int r = 2; r <= 6; ++r) {
      for (int c = 4; c <= 14; ++c) {
        crossing.h[size_t(g.tile(c, r))] = price;
      }
    }
    net.repeated = repeated;
    const auto routes = global_route(g, cap, cap, 1, {net}, 8, 0, 0, 1, true, 0, 0, &crossing);
    EXPECT_EQ(routes.unrouted, 0u);
    check_tree(g, routes.trees[0], net.endpoints);
    return std::ranges::count_if(routes.trees[0].edges,
                                 [&](const auto& edge) { return g.row(edge.first) == g.row(edge.second) && crossing.h[size_t(edge.first)] > 0; });
  };
  EXPECT_EQ(steps_over_it(true, 1), 0);  // the way around is six tiles longer
  EXPECT_EQ(steps_over_it(true, .3f), 11);
  EXPECT_EQ(steps_over_it(false, 1), 11);  // too short for repeaters: its wire is bare anywhere
}

TEST(LegrouteGlobal, OnlyNetsWithRepeatersPayForACrossing) {
  // Too many short nets for the tracks, and in a row of their own, that no way leaves, too many long ones with repeaters: the router has
  // those in hand last. A step has its price in every other row above, so it only shows if one of the short nets is made to pay it.
  const auto g = grid(20, 8);
  const std::vector<int> cap_h(g.size(), 2);
  std::vector<int> cap_v(g.size(), 2);
  Crossing crossing;
  crossing.h.assign(g.size(), 0);
  crossing.v.assign(g.size(), 0);
  for (int c = 0; c < g.cols; ++c) {
    cap_v[size_t(g.tile(c, 6))] = 0;
    for (int r = 0; r < 7; r += 2) {
      crossing.h[size_t(g.tile(c, r))] = 3;
    }
  }
  std::vector<Global_net> nets;
  std::mt19937 random(17);
  while (nets.size() < 64) {
    const int from = g.tile(int(random() % 9), int(random() % 7)), to = g.tile(int(random() % 9), int(random() % 7));
    if (from != to) {
      nets.emplace_back().endpoints = {from, to};
    }
  }
  for (int i = 0; i < 3; ++i) {
    nets.emplace_back().endpoints = {g.tile(0, 7), g.tile(19, 7)};
    nets.back().repeated = true;
  }
  const auto free = global_route(g, cap_h, cap_v, 1, nets, 3, 8, 1000, 1, true, 1);
  const auto priced = global_route(g, cap_h, cap_v, 1, nets, 3, 8, 1000, 1, true, 1, 0, &crossing);
  EXPECT_GT(free.monotone_reroutes, 0u);
  for (size_t i = 0; i < nets.size(); ++i) {
    EXPECT_EQ(priced.trees[i].edges, free.trees[i].edges) << i;
  }
}

TEST(LegrouteGlobal, NegotiationStopsWhenARoundCutsLittleOverflow) {
  // a detour row exists for one of the two nets (3x2 grid, one-track share, search margin 1): negotiation resolves it
  const auto g = grid(3, 2);
  std::vector<int> cap(g.size(), 2);
  Global_net net;
  net.endpoints = {0, 2};
  const auto result = global_route(g, cap, cap, .5, {net, net}, 1, 16);
  EXPECT_EQ(result.overflow_tracks, 0u);
  EXPECT_FALSE(result.stalled);
  // a one-track edge cannot hold both nets and has no detour: the negotiation stops after three flat rounds
  const auto line = grid(3, 1);
  std::vector<int> one(line.size(), 1);
  const auto stuck = global_route(line, one, one, 1, {net, net}, 0, 16);
  EXPECT_EQ(stuck.overflow_tracks, 2u);  // one over on each of the two edges
  EXPECT_TRUE(stuck.stalled);
  EXPECT_EQ(stuck.rounds, 3u);
}

}  // namespace

TEST(LegrouteGlobal, RipWindowLetsARippedNetDetourBeyondTheFirstWindow) {
  // three nets from (0,0) to (2,0); rows 0 and 1 hold one track each, rows 2-3 none (a macro), row 4 one: the third
  // net's only fit is row 4, outside the first window (margin 1). rip_window 1 searches the second window (margin 4)
  // for the ripped net and finds the detour at once. With rip_window 0 it reaches the second window after overflow stalls.
  const auto g = grid(3, 5);
  std::vector<int> cap_h(g.size(), 0), cap_v(g.size(), 0);
  for (int r = 0; r < g.rows; ++r) {
    for (int c = 0; c < g.cols; ++c) {
      const auto t = size_t(r * g.cols + c);
      cap_h[t] = r <= 1 || r == 4 ? 1 : 0;
      cap_v[t] = c == 1 ? 0 : 10;
    }
  }
  Global_net net;
  net.endpoints = {0, 2};
  const auto none = global_route(g, cap_h, cap_v, 1, {net, net, net}, 1, 16, 0, 1, false, 0);
  EXPECT_EQ(none.overflow_tracks, 0u);
  EXPECT_FALSE(none.stalled);
  const auto wide = global_route(g, cap_h, cap_v, 1, {net, net, net}, 1, 16, 0, 1, false, 1);
  EXPECT_EQ(wide.overflow_tracks, 0u);
  EXPECT_EQ(wide.unrouted, 0u);
  EXPECT_LT(wide.rounds, none.rounds);
  for (const auto& tree : none.trees) {
    check_tree(g, tree, net.endpoints);
  }
  for (const auto& tree : wide.trees) {
    check_tree(g, tree, net.endpoints);
  }
}

TEST(LegrouteGlobal, DenseBroadcastDoesNotRebuildTheTreeForEverySink) {
  const auto g = grid(64, 32);
  std::vector<int> cap(g.size(), 8);
  Global_net net;
  net.endpoints.resize(g.size());
  std::iota(net.endpoints.begin(), net.endpoints.end(), 0);
  const auto r = global_route(g, cap, cap, .5, {net}, 0, 0);
  ASSERT_EQ(r.unrouted, 0u);
  EXPECT_EQ(r.overflow_edges, 0u);
  check_tree(g, r.trees[0], net.endpoints);
  EXPECT_EQ(r.trees[0].edges.size(), g.size() - 1);
  EXPECT_EQ(r.search_restarts, 1u);
  EXPECT_GT(r.search_pops, g.size());
  RecordProperty("pops", int(r.search_pops));
  RecordProperty("pushes", int(r.search_pushes));
  // An operation bound, independent of build mode or machine speed. Rebuilding the old tree per sink
  // takes over two million pops here; retaining the frontier needs only a small multiple of the grid.
  EXPECT_LT(r.search_pops, 12 * g.size());
  EXPECT_LT(r.search_pushes, 12 * g.size());
}

TEST(LegrouteGlobal, PatternDisabledPreservesMazeOrderingAndAccounting) {
  auto g = grid(6, 1);
  g.tile_w = 800;
  g.tile_h = 500;
  std::vector<int> cap(g.size(), 2);
  Global_net net;
  net.endpoints = {0, 5};
  const auto baseline = global_route(g, cap, cap, 1, {net}, 0, 0);
  const auto disabled = global_route(g, cap, cap, 1, {net}, 0, 0, 0, 1, false);
  const std::vector<std::pair<int, int>> expected{
      {4, 5},
      {3, 4},
      {2, 3},
      {1, 2},
      {0, 1}
  };
  EXPECT_EQ(disabled.trees[0].edges, expected);
  EXPECT_EQ(disabled.trees[0].edges, baseline.trees[0].edges);
  EXPECT_EQ(disabled.search_pops, baseline.search_pops);
  EXPECT_EQ(disabled.search_pushes, baseline.search_pushes);
  EXPECT_EQ(disabled.search_restarts, baseline.search_restarts);
  EXPECT_EQ(disabled.pattern_attempts + disabled.pattern_work, 0u);
}

TEST(LegrouteGlobal, PatternUsesZWhenBothLsAreBlockedAndCommitsOnlyAvailableCapacity) {
  auto g = grid(5, 5);
  g.tile_w = 300;
  g.tile_h = 100;
  std::vector<int> h(g.size(), 1), v(g.size(), 1);
  h[size_t(g.tile(1, 0))] = h[size_t(g.tile(1, 4))] = 0;
  Global_net net;
  net.endpoints = {g.tile(0, 0), g.tile(4, 4)};
  const auto z = global_route(g, h, v, 1, {net}, 0, 0, 0, 1, true);
  ASSERT_EQ(z.pattern_completed, 1u);
  EXPECT_EQ(z.pattern_fallbacks, 0u);
  EXPECT_EQ(z.search_pops, 0u);
  EXPECT_EQ(z.overflow_tracks, 0u);
  check_tree(g, z.trees[0], net.endpoints);
  for (const auto& [a, b] : z.trees[0].edges) {
    EXPECT_GT(std::min((g.row(a) == g.row(b) ? h : v)[a], (g.row(a) == g.row(b) ? h : v)[b]), 0);
  }

  g = grid(6, 1);
  h.assign(g.size(), 1);
  net.endpoints = {0, 5};
  const auto full = global_route(g, h, h, 1, {net, net}, 0, 0, 0, 1, true);
  EXPECT_EQ(full.pattern_attempts, 2u);
  EXPECT_EQ(full.pattern_completed, 1u);
  EXPECT_EQ(full.pattern_fallbacks, 1u);
  EXPECT_EQ(full.unrouted, 1u);
  EXPECT_EQ(full.overflow_tracks, 0u);
  EXPECT_TRUE(full.trees[1].edges.empty());
}

TEST(LegrouteGlobal, PatternFallbackPreservesMazeDetourAndLeavesNoPartialReservations) {
  const auto g = grid(9, 9);
  std::vector<int> h(g.size(), 1), v(g.size(), 1);
  for (int c = 1; c < g.cols; ++c) {
    v[size_t(g.tile(c, 4))] = 0;
  }
  Global_net detour, next;
  detour.endpoints = {g.tile(3, 3), g.tile(3, 6)};
  const auto maze = global_route(g, h, v, 1, {detour}, 0, 0);
  const auto fallback = global_route(g, h, v, 1, {detour}, 0, 0, 0, 1, true);
  ASSERT_EQ(fallback.pattern_fallbacks, 1u);
  EXPECT_EQ(fallback.pattern_work_limited, 0u);
  EXPECT_EQ(fallback.trees[0].edges, maze.trees[0].edges);
  EXPECT_EQ(fallback.search_pops, maze.search_pops);
  check_tree(g, fallback.trees[0], detour.endpoints);

  detour.crit = 1;
  detour.endpoints.insert(detour.endpoints.begin() + 1, g.tile(4, 3));
  next.endpoints = {g.tile(3, 3), g.tile(4, 3)};
  const auto bounded = global_route(g, h, v, 1, {detour, next}, 0, 0, 12, 1, true);
  const auto before = global_route(g, h, v, 1, {detour, next}, 0, 0, 12);
  EXPECT_FALSE(bounded.trees[0].routed);
  EXPECT_TRUE(bounded.trees[0].edges.empty());
  EXPECT_TRUE(bounded.trees[0].search_limited);
  EXPECT_EQ(bounded.trees[1].edges, before.trees[1].edges);
  EXPECT_TRUE(bounded.trees[1].routed);
  EXPECT_EQ(bounded.overflow_tracks, 0u);
  EXPECT_LE(bounded.pattern_work, bounded.pattern_attempts * 12);
  EXPECT_GT(bounded.pattern_work_limited, 0u);
  EXPECT_EQ(bounded.search_pops, before.search_pops);
}

TEST(LegrouteGlobal, AFallbackTreeDoesNotRunFromOneSinkToTheNext) {
  const auto g = grid(20, 20);
  std::vector<int> cap(g.size(), 10);
  // The first sink opens away from the driver. No pattern gets there, so the whole net goes to the maze.
  for (const auto& [c, r] : {
           std::pair{ 9, 0},
           { 9, 1},
           {10, 1}
  }) {
    cap[size_t(g.tile(c, r))] = 0;
  }
  const int driver = g.tile(0, 0), last = g.tile(4, 13);
  Global_net net;
  net.endpoints = {driver, g.tile(10, 0), g.tile(13, 9), last};
  const auto routes = global_route(g, cap, cap, 1, {net}, 2, 0, 0, 1, true);
  ASSERT_EQ(routes.pattern_fallbacks, 1u);
  const auto& tree = routes.trees[0];
  EXPECT_TRUE(tree.maze);
  check_tree(g, tree, net.endpoints);
  // Every sink is closer to the one before it than to the driver. The last one still gets its own way of 17 tiles.
  std::vector<int> way(g.size(), -1), queue{driver};
  way[size_t(driver)] = 0;
  for (size_t i = 0; i < queue.size(); ++i) {
    for (const auto& [a, b] : tree.edges) {
      const int from = queue[i], to = a == from ? b : b == from ? a : -1;
      if (to >= 0 && way[size_t(to)] < 0) {
        way[size_t(to)] = way[size_t(from)] + 1;
        queue.push_back(to);
      }
    }
  }
  EXPECT_EQ(way[size_t(last)], 17);
}

TEST(LegrouteGlobal, RescueSearchesASearchLimitedNetOnceMoreWithItsOwnBudget) {
  // a wall across row 4 with a gap at column 0: the detour round it needs more pops than a budget of 12
  const auto g = grid(9, 9);
  std::vector<int> h(g.size(), 1), v(g.size(), 1);
  for (int c = 1; c < g.cols; ++c) {
    v[size_t(g.tile(c, 4))] = 0;
  }
  Global_net net, easy;
  net.endpoints = {g.tile(3, 3), g.tile(3, 6)};
  easy.endpoints = {g.tile(6, 0), g.tile(7, 0)};
  const auto plain = global_route(g, h, v, 1, {net, easy}, 0, 0, 12);
  ASSERT_FALSE(plain.trees[0].routed);
  ASSERT_TRUE(plain.trees[0].search_limited);
  EXPECT_EQ(plain.rescue_attempts, 0u);
  const auto rescued = global_route(g, h, v, 1, {net, easy}, 0, 0, 12, 1, false, 0, 100000);
  EXPECT_EQ(rescued.rescue_attempts, 1u);  // only the limited net is searched again
  EXPECT_EQ(rescued.rescue_connected, 1u);
  EXPECT_EQ(rescued.unrouted, 0u);
  EXPECT_EQ(rescued.overflow_tracks, 0u);
  check_tree(g, rescued.trees[0], net.endpoints);
  EXPECT_EQ(rescued.trees[1].edges, plain.trees[1].edges);
  // a rescue budget no larger than the per-net one is no rescue
  const auto same = global_route(g, h, v, 1, {net, easy}, 0, 0, 12, 1, false, 0, 12);
  EXPECT_EQ(same.rescue_attempts, 0u);
  EXPECT_EQ(same.unrouted, 1u);
}

TEST(LegrouteGlobal, PatternWorkLimitDoesNotBecomeAMazeSearchLimit) {
  const auto g = grid(24, 1);
  std::vector<int> cap(g.size(), 4);
  Global_net net;
  net.endpoints = {0, 23};
  const auto r = global_route(g, cap, cap, 1, {net}, 0, 0, 64, 1, true);
  EXPECT_EQ(r.pattern_work_limited, 1u);
  EXPECT_EQ(r.pattern_fallbacks, 1u);
  EXPECT_EQ(r.pattern_work, 64u);
  EXPECT_EQ(r.search_limited, 0u);
  EXPECT_EQ(r.unrouted, 0u);
  EXPECT_GT(r.search_pops, 0u);
  check_tree(g, r.trees[0], net.endpoints);
}

TEST(LegrouteGlobal, PatternBypassesLargeFanoutRequests) {
  auto g = grid(7, 5);
  std::vector<int> cap(g.size(), 4);
  Global_net net;
  net.endpoints.resize(33);
  std::iota(net.endpoints.begin(), net.endpoints.end(), 0);
  const auto before = global_route(g, cap, cap, 1, {net}, 0, 0);
  const auto enabled = global_route(g, cap, cap, 1, {net}, 0, 0, 0, 1, true);
  EXPECT_EQ(enabled.pattern_attempts, 0u);
  EXPECT_EQ(enabled.search_pops, before.search_pops);
  EXPECT_EQ(enabled.trees[0].edges, before.trees[0].edges);
}

TEST(LegrouteGlobal, SparseBroadcastFitsPatternInsideMazeBudget) {
  const auto g = grid(256, 96);
  std::vector<int> cap(g.size(), 4);
  Global_net net;
  net.endpoints.resize(32);
  std::iota(net.endpoints.begin(), net.endpoints.end(), 0);
  net.endpoints.push_back(g.tile(255, 95));
  constexpr size_t budget = 10000;
  const auto maze = global_route(g, cap, cap, 1, {net}, 0, 0, budget);
  ASSERT_EQ(maze.search_limited, 1u);
  const auto seeded = global_route(g, cap, cap, 1, {net}, 0, 0, budget, 1, true);
  ASSERT_EQ(seeded.pattern_completed, 1u);
  EXPECT_LE(seeded.pattern_work, budget);
  EXPECT_EQ(seeded.search_pops, 0u);
  EXPECT_EQ(seeded.overflow_tracks, 0u);
  check_tree(g, seeded.trees.front(), net.endpoints);
}

TEST(LegrouteGlobal, CompactBroadcastCanFinishAfterMazeExhaustsItsBudget) {
  const auto g = grid(160, 96);
  std::vector<int> cap(g.size(), 1);
  Global_net net;
  for (int x = 0; x < 32; ++x) {
    net.endpoints.push_back(g.tile(x, 20));
  }
  net.endpoints.push_back(g.tile(120, 60));
  constexpr size_t budget = 5000;  // the endpoint box covers 121 by 41 tiles
  const auto maze = global_route(g, cap, cap, 1, {net}, 32, 0, budget);
  ASSERT_EQ(maze.unrouted, 1u);
  const auto routed = global_route(g, cap, cap, 1, {net}, 32, 0, budget, 1, true);
  EXPECT_EQ(routed.search_pops, maze.search_pops);
  EXPECT_EQ(routed.search_limited, maze.search_limited);
  EXPECT_EQ(routed.pattern_attempts, 1u);
  EXPECT_EQ(routed.pattern_completed, 1u);
  EXPECT_LE(routed.pattern_work, budget);
  EXPECT_EQ(routed.unrouted, 0u);
  EXPECT_EQ(routed.overflow_tracks, 0u);
  EXPECT_FALSE(routed.trees[0].search_limited);
  check_tree(g, routed.trees[0], net.endpoints);
}

TEST(LegrouteGlobal, PatternTreesAreAcyclicAndPrunedForArbitraryTerminalTopologies) {
  auto g = grid(8, 8);
  g.tile_w = 800;
  g.tile_h = 50;
  std::vector<int> cap(g.size(), 8);
  std::mt19937 random(57);
  bool aspect_changed_tree = false;
  for (int trial = 0; trial < 40; ++trial) {
    Global_net net;
    std::set<int> endpoints;
    while (endpoints.size() < 8) {
      endpoints.insert(int(random() % g.size()));
    }
    net.endpoints.assign(endpoints.begin(), endpoints.end());
    const auto r = global_route(g, cap, cap, 1, {net}, 0, 0, 0, 1, true);
    ASSERT_EQ(r.pattern_completed, 1u);
    EXPECT_EQ(r.search_pops, 0u);
    EXPECT_LE(r.pattern_work, 100000u);
    check_tree(g, r.trees[0], net.endpoints);
    std::vector<int> degree(g.size());
    for (const auto& [a, b] : r.trees[0].edges) {
      ++degree[a];
      ++degree[b];
    }
    for (size_t t = 0; t < degree.size(); ++t) {
      if (degree[t] == 1) {
        EXPECT_TRUE(endpoints.contains(int(t)));
      }
    }
    auto transposed_metric = g;
    std::swap(transposed_metric.tile_w, transposed_metric.tile_h);
    const auto other = global_route(transposed_metric, cap, cap, 1, {net}, 0, 0, 0, 1, true);
    ASSERT_EQ(other.pattern_completed, 1u);
    aspect_changed_tree |= other.trees[0].edges != r.trees[0].edges;
  }
  EXPECT_TRUE(aspect_changed_tree) << "rectangular physical dimensions must reach the topology builder";
}

TEST(LegrouteGlobal, GrowingTheWindowRetainsPreviouslyConnectedBranches) {
  const auto g = grid(9, 9);
  std::vector<int> h(g.size(), 4), v(g.size(), 4);
  for (int c = 1; c < g.cols; ++c) {
    v[size_t(g.tile(c, 4))] = 0;  // the sole passage through the horizontal wall is at column zero
  }
  Global_net net;
  net.endpoints = {g.tile(3, 3), g.tile(4, 3), g.tile(3, 6)};
  const auto r = global_route(g, h, v, 1, {net}, 0, 0);
  ASSERT_EQ(r.unrouted, 0u);
  EXPECT_EQ(r.search_restarts, 3u);
  check_tree(g, r.trees[0], net.endpoints);
  EXPECT_TRUE(std::ranges::any_of(r.trees[0].edges, [&](auto edge) { return edge == std::pair{g.tile(0, 4), g.tile(0, 5)}; }));
}

TEST(LegrouteGlobal, AnUnreachableSinkDoesNotReserveItsPartialTree) {
  const auto g = grid(7, 7);
  std::vector<int> h(g.size(), 1), v(g.size(), 1);
  for (int c = 0; c < g.cols; ++c) {
    v[size_t(g.tile(c, 3))] = 0;
  }
  Global_net blocked, next;
  blocked.crit = 1;
  blocked.endpoints = {g.tile(2, 2), g.tile(3, 2), g.tile(2, 5)};
  next.endpoints = {g.tile(2, 2), g.tile(3, 2)};
  const auto r = global_route(g, h, v, 1, {blocked, next}, 2, 0);
  EXPECT_EQ(r.unrouted, 1u);
  EXPECT_EQ(r.topology_disconnected, 1u);
  EXPECT_TRUE(r.trees[0].topology_disconnected);
  EXPECT_FALSE(r.trees[0].search_limited);
  EXPECT_EQ(r.trees[0].search_pops, 0u);
  EXPECT_EQ(r.trees[0].last_attempt_pops, 0u);
  EXPECT_EQ(r.trees[0].search_attempts, 1u);
  EXPECT_FALSE(r.trees[0].routed);
  EXPECT_TRUE(r.trees[0].edges.empty());
  check_tree(g, r.trees[1], next.endpoints);
  EXPECT_EQ(r.trees[1].edges.size(), 1u);
  EXPECT_EQ(r.overflow_edges, 0u);
  const auto alone = global_route(g, h, v, 1, {next}, 2, 0);
  EXPECT_EQ(r.trees[1].edges, alone.trees[0].edges);
  EXPECT_EQ(r.search_pops, alone.search_pops);
  EXPECT_EQ(r.search_pushes, alone.search_pushes);
}

TEST(LegrouteGlobal, TopologyPrecheckDistinguishesZeroCapacityFromSearchBudget) {
  const auto g = grid(80, 60);
  std::vector<int> h(g.size(), 2), v(g.size(), 2);
  for (int c = 0; c < g.cols; ++c) {
    v[size_t(g.tile(c, 30))] = 0;
  }
  Global_net net;
  net.endpoints = {g.tile(2, 2), g.tile(70, 58)};
  for (unsigned rounds : {0u, 4u}) {
    const auto r = global_route(g, h, v, 1, {net}, 1, rounds, 1);
    EXPECT_EQ(r.unrouted, 1u);
    EXPECT_EQ(r.topology_disconnected, 1u);
    EXPECT_EQ(r.search_limited, 0u);
    EXPECT_EQ(r.search_pops, 0u);
    EXPECT_EQ(r.search_restarts, 0u);
    EXPECT_EQ(r.overflow_tracks, 0u);
    EXPECT_TRUE(r.trees[0].edges.empty());
  }
}

TEST(LegrouteGlobal, TopologyPrecheckCountsAShareRoundedToZero) {
  const auto g = grid(3, 1);
  std::vector<int> h(g.size(), 1), v(g.size(), 0);
  Global_net net;
  net.endpoints = {0, 2};
  const auto closed = global_route(g, h, v, .5, {net}, 0, 0);
  EXPECT_EQ(closed.topology_disconnected, 1u);  // the share rounds one track to zero
  const auto open = global_route(g, h, v, 1, {net}, 0, 0);
  check_tree(g, open.trees[0], net.endpoints);
  EXPECT_EQ(open.topology_disconnected, 0u);
  EXPECT_GT(open.search_pops, 0u);
}

TEST(LegrouteGlobal, NegotiationStillRespectsPerEdgeCapacity) {
  const auto g = grid(3, 2);
  std::vector<int> cap(g.size(), 2);
  Global_net net;
  net.endpoints = {0, 2};
  // Both rows must be in the initial window: negotiation can use an overflowing path, so it need not
  // trigger the disconnected-search window expansion exercised separately above.
  const auto r = global_route(g, cap, cap, .5, {net, net}, 1, 4);
  ASSERT_EQ(r.unrouted, 0u);
  EXPECT_EQ(r.overflow_edges, 0u);
  std::set<std::pair<int, int>> used;
  for (const auto& tree : r.trees) {
    check_tree(g, tree, net.endpoints);
    for (const auto& edge : tree.edges) {
      EXPECT_TRUE(used.insert(edge).second) << "two nets exceed the edge's one-track share";
    }
  }
}

TEST(LegrouteGlobal, DistantTwoPinSearchFollowsTheGoal) {
  const auto g = grid(160, 160);
  std::vector<int> cap(g.size(), 8);
  Global_net net;
  net.endpoints = {g.tile(8, 8), g.tile(148, 148)};
  // An empty edge of eight tracks costs 1.25: with the heuristic weighted to that cost the search is exact here.
  const auto r = global_route(g, cap, cap, 1, {net}, 0, 0, 0, 1.25);
  ASSERT_EQ(r.unrouted, 0u);
  check_tree(g, r.trees[0], net.endpoints);
  EXPECT_EQ(r.trees[0].edges.size(), 280u);
  RecordProperty("search_pops", int(r.search_pops));
  EXPECT_LT(r.search_pops, 600u);  // Dijkstra visits almost the whole 25,600-tile grid
}

TEST(LegrouteGlobal, RemainingGoalsRekeyAfterEachAttachment) {
  const auto g = grid(80, 80);
  std::vector<int> cap(g.size(), 8);
  Global_net net;
  net.endpoints = {g.tile(10, 10), g.tile(60, 10), g.tile(10, 60), g.tile(60, 60)};
  const auto r = global_route(g, cap, cap, 1, {net}, 0, 0, 0, 1.25);
  ASSERT_EQ(r.unrouted, 0u);
  check_tree(g, r.trees[0], net.endpoints);
  EXPECT_EQ(r.trees[0].edges.size(), 150u);
  EXPECT_EQ(r.search_restarts, 1u);
  EXPECT_LT(r.search_pops, 1200u);
}
TEST(LegrouteGlobal, SearchBudgetLeavesNoPartialReservation) {
  const auto g = grid(20, 20);
  std::vector<int> cap(g.size(), 1);
  Global_net far, near;
  far.crit = 1;
  far.endpoints = {0, 399};
  near.endpoints = {0, 1};
  const auto r = global_route(g, cap, cap, 1, {far, near}, 0, 0, 4);
  EXPECT_EQ(r.search_limited, 1u);
  EXPECT_EQ(r.unrouted, 1u);
  EXPECT_TRUE(r.trees[0].search_limited);
  EXPECT_TRUE(r.trees[0].edges.empty());
  check_tree(g, r.trees[1], near.endpoints);
  EXPECT_LE(r.search_pops, 8u);
}

TEST(LegrouteGlobal, GuidedPathsMatchIndependentWeightedShortestPaths) {
  const auto g = grid(12, 10);
  std::mt19937 random(71);
  for (int sample = 0; sample < 20; ++sample) {
    std::vector<int> cap(g.size());
    for (int& c : cap) {
      c = int(random() % 7);  // blocked tiles and varying congestion cost
    }
    cap[0] = cap.back() = 4;
    Global_net net;
    net.endpoints = {0, int(g.size()) - 1};
    std::vector<double> distance(g.size(), INFINITY);
    using Entry = std::pair<double, int>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue;
    distance[0] = 0;
    queue.emplace(0, 0);
    const auto cost = [&](int a, int b) {
      const int capacity = std::min(cap[size_t(a)], cap[size_t(b)]);
      // global_route's edge cost on an empty edge: the step's length (the shorter tile side is 1) plus the logistic
      // of the fill the net would leave
      const double unit = double(std::max<int64_t>(1, std::min(g.tile_w, g.tile_h)));
      const double step = double(std::max<int64_t>(1, g.row(a) == g.row(b) ? g.tile_w : g.tile_h)) / unit;
      return capacity ? step + 8.0 / (1.0 + std::exp(-10.0 * (1.0 / capacity - 1.0))) : INFINITY;
    };
    while (!queue.empty()) {
      const auto [d, t] = queue.top();
      queue.pop();
      if (d != distance[size_t(t)]) {
        continue;
      }
      for (int q : {g.col(t) ? t - 1 : -1, g.col(t) + 1 < g.cols ? t + 1 : -1, g.row(t) ? t - g.cols : -1, g.row(t) + 1 < g.rows ? t + g.cols : -1}) {
        if (q >= 0 && d + cost(t, q) < distance[size_t(q)]) {
          distance[size_t(q)] = d + cost(t, q);
          queue.emplace(distance[size_t(q)], q);
        }
      }
    }
    for (double weight : {1., 2., 4., 8.}) {
      SCOPED_TRACE(weight);
      const auto result = global_route(g, cap, cap, 1, {net}, 20, 0, 0, weight);
      if (!std::isfinite(distance.back())) {
        EXPECT_EQ(result.unrouted, 1u);
        EXPECT_EQ(result.topology_disconnected, 1u);
        EXPECT_EQ(result.search_pops, 0u);
        EXPECT_EQ(result.search_limited, 0u);
        EXPECT_FALSE(result.trees[0].routed);
        EXPECT_TRUE(result.trees[0].edges.empty());
        continue;
      }
      ASSERT_EQ(result.unrouted, 0u);
      EXPECT_EQ(result.overflow_edges, 0u);
      check_tree(g, result.trees[0], net.endpoints);
      double actual = 0;
      for (const auto& [a, b] : result.trees[0].edges) {
        ASSERT_TRUE(std::isfinite(cost(a, b))) << "route crosses a blocked tile";
        actual += cost(a, b);
      }
      if (weight == 1) {
        EXPECT_NEAR(actual, distance.back(), 1e-9);
      } else {
        EXPECT_LE(actual, weight * distance.back() + 1e-9);
      }
    }
  }
}

TEST(LegrouteGlobal, WeightedSearchReducesExpansionsWithoutChangingDefault) {
  const auto g = grid(160, 160);
  std::vector<int> cap(g.size(), 8);
  Global_net net;
  net.endpoints = {g.tile(8, 8), g.tile(148, 148)};
  // Counted interior edges cost 1.25. Unit Manhattan is conservative and can
  // expand much of the grid even though an unobstructed route is available.
  const auto baseline = global_route(g, cap, cap, 1, {net}, 0, 0);
  const auto explicit_default = global_route(g, cap, cap, 1, {net}, 0, 0, 0, 1);
  EXPECT_EQ(baseline.trees[0].edges, explicit_default.trees[0].edges);
  EXPECT_EQ(baseline.search_pops, explicit_default.search_pops);
  EXPECT_EQ(baseline.search_pushes, explicit_default.search_pushes);
  for (double weight : {2., 4., 8.}) {
    const auto result = global_route(g, cap, cap, 1, {net}, 0, 0, 0, weight);
    ASSERT_EQ(result.unrouted, 0u);
    EXPECT_EQ(result.overflow_tracks, 0u);
    check_tree(g, result.trees[0], net.endpoints);
    EXPECT_EQ(result.trees[0].edges.size(), 280u);
    EXPECT_LT(result.search_pops, baseline.search_pops / 4);
  }
}

TEST(LegrouteGlobal, WeightedSearchLeavesBroadcastsUnguided) {
  const auto g = grid(40, 1);
  std::vector<int> cap(g.size(), 4);
  Global_net broadcast;
  broadcast.endpoints.resize(40);
  std::iota(broadcast.endpoints.begin(), broadcast.endpoints.end(), 0);
  const auto baseline = global_route(g, cap, cap, 1, {broadcast}, 0, 0);
  for (double weight : {2., 4., 8.}) {
    const auto result = global_route(g, cap, cap, 1, {broadcast}, 0, 0, 0, weight);
    check_tree(g, result.trees[0], broadcast.endpoints);
    EXPECT_EQ(result.trees[0].edges, baseline.trees[0].edges);
    EXPECT_EQ(result.search_pops, baseline.search_pops);
    EXPECT_EQ(result.search_pushes, baseline.search_pushes);
  }
}

TEST(LegrouteGlobal, WeightedSearchRetainsHardCapacityAndBudgetFailures) {
  const auto g = grid(20, 1);
  std::vector<int> cap(g.size(), 1);
  Global_net far, near;
  far.crit = 1;
  far.endpoints = {0, 19};
  near.endpoints = {0, 1};
  for (double weight : {1., 2., 4., 8.}) {
    const auto bounded = global_route(g, cap, cap, 1, {far, near}, 0, 0, 4, weight);
    EXPECT_EQ(bounded.search_limited, 1u);
    EXPECT_EQ(bounded.topology_disconnected, 0u);
    EXPECT_EQ(bounded.unrouted, 1u);
    EXPECT_TRUE(bounded.trees[0].edges.empty());
    check_tree(g, bounded.trees[1], near.endpoints);
    EXPECT_EQ(bounded.overflow_tracks, 0u);
    const auto full = global_route(g, cap, cap, 1, {far, near}, 0, 0, 0, weight);
    check_tree(g, full.trees[0], far.endpoints);
    EXPECT_EQ(full.unrouted, 1u);
    EXPECT_EQ(full.topology_disconnected, 0u);  // occupancy closes edges, but the static graph stays connected
    EXPECT_EQ(full.search_limited, 0u);
    EXPECT_FALSE(full.trees[1].routed);
    EXPECT_TRUE(full.trees[1].edges.empty());
    EXPECT_EQ(full.overflow_tracks, 0u);
  }
}

TEST(LegrouteGlobal, InvalidWeightsAreRejectedBeforeSearching) {
  const auto g = grid(1, 1);
  std::vector<int> cap(1, 1);
  for (double weight : {0., .5, double(INFINITY), double(NAN)}) {
    EXPECT_THROW(global_route(g, cap, cap, 1, {}, 0, 0, 0, weight), std::invalid_argument);
    Legroute_options options;
    options.global_astar_weight = weight;
    EXPECT_THROW(validate_legroute_options(options), std::invalid_argument);
  }
}

TEST(LegrouteGlobal, PerNetWorkCountsAllAttemptsAndKeepsLastAttemptSeparate) {
  const auto g = grid(2, 1);
  std::vector<int> cap(g.size(), 1);
  Global_net net;
  net.endpoints = {0, 1};
  const auto result = global_route(g, cap, cap, 1, {net, net}, 0, 3);
  EXPECT_EQ(result.unrouted, 0u);
  EXPECT_EQ(result.overflow_tracks, 1u);
  EXPECT_EQ(result.rounds, 3u);
  EXPECT_FALSE(result.stalled);  // three rounds asked, three run: the stall needs three flat rounds after the first
  size_t total = 0;
  for (const auto& tree : result.trees) {
    EXPECT_EQ(tree.search_attempts, 7u);  // one per round, then a look for a detour in three windows
    EXPECT_EQ(tree.last_attempt_pops, 1u);
    EXPECT_EQ(tree.search_pops, 11u);
    total += tree.search_pops;
  }
  EXPECT_EQ(result.search_pops, total);
  const auto limited = global_route(g, cap, cap, 1, {net}, 0, 3, 1);
  EXPECT_EQ(limited.unrouted, 1u);
  EXPECT_EQ(limited.trees[0].last_attempt_pops, 1u);
  EXPECT_EQ(limited.trees[0].search_pops, 1u);
  EXPECT_EQ(limited.trees[0].search_attempts, 1u);
  EXPECT_TRUE(limited.trees[0].search_limited);
  EXPECT_TRUE(limited.trees[0].edges.empty());
}

TEST(LegrouteGlobal, PolishedAssignmentChargesEveryTreeAndAvoidsBlockedEdges) {
  const auto g = grid(9, 7);
  std::vector<int> h(g.size(), 2), v(g.size(), 2);
  h[g.tile(4, 3)] = v[g.tile(3, 2)] = 0;
  std::vector<Global_net> nets;
  std::mt19937 random(17);
  for (int i = 0; i < 64; ++i) {
    const int source = int(random() % g.size());
    const int sink = (source + 1 + int(random() % (g.size() - 1))) % int(g.size());
    nets.emplace_back().endpoints = {source, sink};
  }
  const auto r = global_route(g, h, v, 1., nets, 3, 8, 1000, 1., true, 1);
  ASSERT_EQ(r.unrouted, 0u);
  EXPECT_GT(r.monotone_reroutes, 0u);
  EXPECT_LE(r.monotone_cells, nets.size() * g.size());
  std::vector<int> charged_h(g.size()), charged_v(g.size());
  size_t pops = 0;
  for (size_t i = 0; i < nets.size(); ++i) {
    const auto& tree = r.trees[i];
    check_tree(g, tree, nets[i].endpoints);
    for (const auto& [a, b] : tree.edges) {
      const bool horizontal = g.row(a) == g.row(b);
      const auto& capacity = horizontal ? h : v;
      EXPECT_GT(std::min(capacity[a], capacity[b]), 0);
      ++(horizontal ? charged_h : charged_v)[a];
    }
    pops += tree.search_pops;
  }
  size_t measured = 0;
  for (size_t t = 0; t < g.size(); ++t) {
    if (g.col(int(t)) + 1 < g.cols) {
      measured += std::max(0, charged_h[t] - std::min(h[t], h[t + 1]));
    }
    if (g.row(int(t)) + 1 < g.rows) {
      measured += std::max(0, charged_v[t] - std::min(v[t], v[t + g.cols]));
    }
  }
  EXPECT_EQ(r.search_pops, pops);
  EXPECT_EQ(r.overflow_tracks, measured);
}

TEST(LegrouteGlobal, LocalDetourFreesAnEdgeDespiteOtherFullEdgesOnTheNet) {
  // Both signals have to share the channel ends. One extra track beside the
  // middle edge saves one unit of overflow without rerouting either end.
  for (const bool horizontal : {true, false}) {
    const auto g = horizontal ? grid(7, 2) : grid(2, 7);
    const auto tile = [&](int i, int side = 0) { return horizontal ? g.tile(i, side) : g.tile(1 - side, i); };
    std::vector<int> along(g.size(), 1), across(g.size(), 0);
    for (int i : {2, 3}) {
      across[tile(i)] = across[tile(i, 1)] = 1;
    }
    Global_net critical, other;
    critical.crit = 1;
    critical.endpoints = other.endpoints = {tile(0), tile(6)};
    const auto route = [&] { return global_route(g, horizontal ? along : across, horizontal ? across : along, 1, {critical, other}, 1, 1, 1000, 1., true); };
    const auto result = route();
    EXPECT_EQ(result.unrouted, 0u);
    EXPECT_EQ(result.overflow_tracks, 5u);
    EXPECT_EQ(result.detours, 1u);
    EXPECT_EQ(result.trees[0].edges.size(), 6u);
    EXPECT_EQ(result.trees[1].edges.size(), 8u);
    for (const auto& tree : result.trees) {
      check_tree(g, tree, critical.endpoints);
    }
    // Closing either turn forbids the bypass.
    across[tile(2, 1)] = 0;
    const auto blocked = route();
    EXPECT_EQ(blocked.overflow_tracks, 6u);
    EXPECT_EQ(blocked.detours, 0u);
  }
}

TEST(LegrouteGlobal, BoundedNegotiationPreservesTheConnectedTree) {
  const auto g = grid(4, 4);
  std::vector<int> cap(g.size(), 1);
  Global_net net;
  net.endpoints = {0, 1};
  // Both routes can join in two pops in the initial one-row window. Trying
  // a detour in a wider window exhausts that budget before reaching the sink.
  const auto result = global_route(g, cap, cap, 1, {net, net}, 0, 3, 2, 1., true, 2);
  EXPECT_GT(result.search_limited, 0u);
  EXPECT_EQ(result.unrouted, 0u);
  EXPECT_EQ(result.overflow_tracks, 1u);
  size_t pops = 0;
  for (const auto& tree : result.trees) {
    check_tree(g, tree, net.endpoints);
    EXPECT_FALSE(tree.search_limited);
    pops += tree.search_pops;
  }
  EXPECT_EQ(pops, result.search_pops);
}
}  // namespace livehd::placement::lr
