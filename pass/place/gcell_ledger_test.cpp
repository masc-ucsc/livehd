// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "gcell_ledger.hpp"

#include <map>
#include <set>

#include "gcell_hints.hpp"
#include "gtest/gtest.h"
namespace livehd::gcell {
TEST(RouteLedger, DisplacedReservationAndRollback) {
  // The top edge 0-1 has one track. Its waiting net can detour through 2 and 3.
  Route_ledger ledger(2, 2, {1, 1, 0, 1, 1, 0, 0, 0}, {{0}, {}});
  Route_ledger::Journal changes;
  EXPECT_TRUE(ledger.request(1, {0, 0}, &changes));
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{1, 3, 4}));
  EXPECT_EQ(ledger.usage(0), 1);
  EXPECT_EQ(ledger.usage(4), 1);
  ledger.restore(changes);
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{0}));
  EXPECT_TRUE(ledger.path(1).empty());
  EXPECT_EQ(ledger.usage(4), 0);
}
TEST(RouteLedger, NoRoomAndCommittedRouteAreAtomic) {
  Route_ledger ledger(3, 1, {1, 0, 1, 0, 0, 0}, {{2}, {0}});
  EXPECT_FALSE(ledger.request(1, {0, 2}));
  EXPECT_EQ(ledger.path(1), (Route_ledger::Path{0}));
  EXPECT_EQ(ledger.usage(2), 1);
  Route_ledger square(2, 2, {1, 1, 0, 1, 1, 0, 0, 0}, {{0}, {}});
  EXPECT_TRUE(square.can_cross(1, 0, true));
  EXPECT_FALSE(square.can_cross(1, 0, false));
  ASSERT_TRUE(square.request(0, {0}));
  EXPECT_FALSE(square.can_cross(1, 0, true));
  EXPECT_TRUE(square.can_cross(0, 0, false));
  EXPECT_FALSE(square.request(1, {0}));
  square.release(0);
  EXPECT_TRUE(square.request(1, {0}));
}
TEST(RouteLedger, AFoundRouteIsRecordedOverAFullEdgeAndRollsBack) {
  // One track on edge 0, held by a committed route. A second net is refused, unless its path is metal already found.
  Route_ledger ledger(3, 1, {1, 0, 1, 0, 0, 0}, {{0}, {}});
  ASSERT_TRUE(ledger.request(0, {0}));
  int rejected = -1;
  EXPECT_FALSE(ledger.request(1, {0, 2}, nullptr, &rejected));
  EXPECT_EQ(rejected, 0);
  EXPECT_TRUE(ledger.path(1).empty());
  Route_ledger::Journal changes;
  rejected = -1;
  EXPECT_TRUE(ledger.request(1, {0, 2}, &changes, &rejected, true));
  EXPECT_EQ(rejected, 0);
  EXPECT_EQ(ledger.path(1), (Route_ledger::Path{0, 2}));
  EXPECT_EQ(ledger.usage(0), 2);
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{0}));  // the committed route stays
  ledger.restore(changes);
  EXPECT_TRUE(ledger.path(1).empty());
  EXPECT_EQ(ledger.usage(0), 1);
  EXPECT_EQ(ledger.usage(2), 0);
}
TEST(RouteLedger, SpreadSharesOutTheTracksOfAWindowAndKeepsEveryTreeJoined) {
  // Four columns by three rows. Six routed nets cross the middle row from end to end and fill its edges.
  constexpr int cols = 4, rows = 3;
  std::vector<int> capacity(2 * cols * rows, 6);
  std::vector<Route_ledger::Path> paths(7);
  for (int n = 0; n < 6; ++n) {
    paths[n] = {8, 10, 12};  // 4-5, 5-6, 6-7
  }
  Route_ledger ledger(cols, rows, capacity, paths);
  for (int n = 0; n < 6; ++n) {
    ASSERT_TRUE(ledger.request(n, paths[n]));
  }
  std::vector<Route_ledger::Mover> movers{
      {6, {4, 7}}
  };
  for (int n = 0; n < 5; ++n) {  // net 5 stays
    movers.push_back({
        n, {4, 7}
    });
  }
  Route_ledger::Journal changes;
  int64_t work = 20;  // too little to look at more than two rows
  EXPECT_FALSE(ledger.spread(movers, {0, 0, 3, 2, 10, 10}, {10}, changes, work));
  EXPECT_EQ(work, 0);
  EXPECT_TRUE(changes.empty());
  work = 100000;
  ASSERT_TRUE(ledger.spread(movers, {0, 0, 3, 2, 10, 10}, {10}, changes, work));
  EXPECT_LT(work, 100000);
  int most = 0;
  for (int edge = 0; edge < int(capacity.size()); ++edge) {
    most = std::max(most, ledger.usage(edge));
  }
  EXPECT_LE(most, 4);  // seven nets over three rows, none of them full
  EXPECT_EQ(ledger.path(5), paths[5]);
  for (const auto& [net, pins] : movers) {
    std::set<int> reached{pins[0]};
    for (size_t round = 0; round < ledger.path(net).size(); ++round) {
      for (int edge : ledger.path(net)) {
        const int from = edge / 2, to = from + (edge % 2 ? cols : 1);
        if (reached.contains(from) || reached.contains(to)) {
          reached.insert({from, to});
        }
      }
    }
    EXPECT_TRUE(reached.contains(pins[1])) << net;
  }
  ledger.restore(changes);
  for (int n = 0; n < 7; ++n) {
    EXPECT_EQ(ledger.path(n), paths[n]);
  }
  EXPECT_EQ(ledger.usage(10), 6);
}
TEST(RouteLedger, SpreadMustHaveEnoughWorkForTheLastTile) {
  Route_ledger ledger(2, 1, {1, 0, 0, 0}, {{}});
  Route_ledger::Journal changes;
  const Route_ledger::Window both{0, 0, 1, 0, 1, 1};
  const std::vector<Route_ledger::Mover> movers{{0, {0, 1}}};
  // Two visits for the shortest path, two more to price congestion.
  int64_t work = 3;
  EXPECT_FALSE(ledger.spread(movers, both, {}, changes, work));
  EXPECT_EQ(work, 0);
  EXPECT_TRUE(changes.empty());
  EXPECT_TRUE(ledger.path(0).empty());
  EXPECT_EQ(ledger.usage(0), 0);
  work = 4;
  EXPECT_TRUE(ledger.spread(movers, both, {}, changes, work));
  EXPECT_EQ(work, 0);
  EXPECT_EQ(ledger.usage(0), 1);

  // Even clearing a large window can exhaust the search.
  Route_ledger large(8, 8, std::vector<int>(128, 1), {{}});
  changes.clear();
  work = 1;
  EXPECT_FALSE(large.spread(movers, {0, 0, 7, 7, 1, 1}, {}, changes, work));
  EXPECT_EQ(work, 0);
  EXPECT_TRUE(changes.empty());
}
TEST(RouteLedger, SpreadSendsNoNetTheLongWayRound) {
  // Two columns of eight rows. Only the bottom and the top row join them, with one track each. The net at the bottom needs the
  // bottom one. The net that has it now ends in the bottom row too: the way over the top is fifteen edges, not one.
  constexpr int rows = 8;
  std::vector<int> capacity(4 * rows, 0);
  for (int r = 0; r + 1 < rows; ++r) {
    capacity[2 * (2 * r) + 1] = capacity[2 * (2 * r + 1) + 1] = 2;
  }
  capacity[0] = capacity[2 * 2 * (rows - 1)] = 1;
  Route_ledger ledger(2, rows, capacity, {{0}, {}, {}});
  ASSERT_TRUE(ledger.request(0, {0}));
  Route_ledger::Journal changes;
  int64_t work = 100000;
  const Route_ledger::Window all{0, 0, 1, rows - 1, 1, 1};
  const auto net = [](int n, int from, int to) {
    return Route_ledger::Mover{
        n, {from, to}
    };
  };
  EXPECT_FALSE(ledger.spread({net(1, 0, 1), net(0, 0, 1)}, all, {0}, changes, work));
  EXPECT_TRUE(changes.empty());
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{0}));
  // A net between the top tiles has the top edge for itself.
  EXPECT_TRUE(ledger.spread({net(2, 2 * rows - 2, 2 * rows - 1), net(0, 0, 1)}, all, {0}, changes, work));
  EXPECT_EQ(ledger.path(2), (Route_ledger::Path{2 * 2 * (rows - 1)}));
}
TEST(RouteLedger, SpreadLeavesANetOnAnEdgeWithoutTracksWhenItsWiresAreThere) {
  // Two tiles. The plan has no track from one to the other, but the detailed router found room for the wires of net 0.
  Route_ledger ledger(2, 1, {0, 0, 0, 0}, {{}, {}});
  ASSERT_TRUE(ledger.request(0, {0}, nullptr, nullptr, true));
  Route_ledger::Journal changes;
  int64_t work = 100000;
  const Route_ledger::Window both{0, 0, 1, 0, 1, 1};
  const Route_ledger::Mover there{
      0, {0, 1}
  };
  const Route_ledger::Mover more{
      1, {0, 1}
  };
  EXPECT_TRUE(ledger.spread({there}, both, {0}, changes, work));
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{0}));
  EXPECT_FALSE(ledger.spread({more, there}, both, {0}, changes, work));  // a second one is too many
  EXPECT_TRUE(changes.empty());
}
TEST(RouteLedger, SpreadKeepsWhatIsOutsideTheWindowAndGivesUpWithoutRoom) {
  // One row of four tiles with two tracks, both taken by nets that end outside the window (tiles 1 and 2).
  const std::vector<int> tracks{2, 0, 2, 0, 2, 0, 0, 0};
  const Route_ledger::Path across{0, 2, 4};
  Route_ledger ledger(4, 1, tracks, {across, across, {}});
  Route_ledger::Journal changes;
  int64_t work = 100000;
  const Route_ledger::Window middle{1, 0, 2, 0, 1, 1};
  const auto net = [](int n, int from, int to) {
    return Route_ledger::Mover{
        n, {from, to}
    };
  };
  EXPECT_FALSE(ledger.spread({net(2, 1, 2), net(0, 0, 3), net(1, 0, 3)}, middle, {}, changes, work));
  EXPECT_TRUE(changes.empty());
  EXPECT_EQ(ledger.path(0), across);
  EXPECT_TRUE(ledger.path(2).empty());
  EXPECT_TRUE(ledger.spread({net(0, 0, 3), net(1, 0, 3)}, middle, {}, changes, work));
  EXPECT_TRUE(changes.empty());  // the only way there is
}
TEST(RouteLedger, SiteMoveRetainsGuideAndRollsBack) {
  Route_ledger ledger(3, 1, {1, 0, 1, 0, 0, 0}, {{0}});
  Route_ledger::Journal changes;
  EXPECT_TRUE(ledger.attach(0, 1, 2, changes));
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{0, 2}));
  ledger.restore(changes);
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{0}));
  EXPECT_EQ(ledger.usage(2), 0);
  Route_ledger blocked(3, 1, {1, 0, 0, 0, 0, 0}, {{0}});
  EXPECT_FALSE(blocked.attach(0, 1, 2, changes));
  EXPECT_TRUE(changes.empty());
  EXPECT_EQ(blocked.path(0), (Route_ledger::Path{0}));
}
TEST(RouteLedger, AttachUsesFreeTracksBeforeDisplacingAWaitingNet) {
  // A waiting net owns 0-1. Taking 0-1-2-3 would also consume 1-2, the
  // only other way out of tile 1. The second row is free for the new pin.
  Route_ledger ledger(4, 2, {1, 1, 1, 0, 1, 0, 0, 1, 1, 0, 1, 0, 1, 0, 0, 0}, {{0}, {}});
  Route_ledger::Journal changes;
  EXPECT_FALSE(ledger.request(1, {0, 2, 4}, &changes));
  EXPECT_TRUE(changes.empty());
  ASSERT_TRUE(ledger.attach(1, 0, 3, changes));
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{0}));
  EXPECT_EQ(ledger.path(1), (Route_ledger::Path{1, 7, 8, 10, 12}));
  ledger.restore(changes);
  EXPECT_TRUE(ledger.path(1).empty());
  EXPECT_EQ(ledger.usage(1), 0);
  EXPECT_EQ(ledger.usage(0), 1);
}
TEST(RouteLedger, AttachStillDisplacesWhenTheFreePathLeavesTheLocalWindow) {
  // The waiting net can detour through row 2. The moving pin must
  // stay within one row of its original and new tiles.
  Route_ledger ledger(2, 3, {1, 1, 0, 1, 0, 1, 0, 1, 1, 0, 0, 0}, {{0}, {}});
  Route_ledger::Journal changes;
  ASSERT_TRUE(ledger.attach(1, 0, 1, changes));
  EXPECT_EQ(ledger.path(1), (Route_ledger::Path{0}));
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{1, 3, 5, 7, 8}));
  ledger.restore(changes);
  EXPECT_EQ(ledger.path(0), (Route_ledger::Path{0}));
  EXPECT_TRUE(ledger.path(1).empty());
}
}  // namespace livehd::gcell

TEST(GlobalBuffers, LocalLoadsThatFitStayOnTheirDriver) {
  const std::vector<int> pins{0, 0, 0};
  const auto plan = livehd::gcell::cut_buffer_tree({}, pins, 3, 15, 2, 10, 10);
  EXPECT_TRUE(plan.branches.empty());
  EXPECT_EQ(plan.root.size(), 2u);
}

TEST(GlobalBuffers, BoundFanoutAndWireOnTheGivenTree) {
  const std::vector<std::pair<int, int>> edges{
      {0, 1},
      {1, 2},
      {2, 3},
      {3, 4},
      {4, 5},
      {3, 9}
  };
  const std::vector<int> pins{0, 5, 9, 9, 9, 9, 9};
  const auto plan = livehd::gcell::cut_buffer_tree(edges, pins, 2, 15, 6, 10, 10);
  ASSERT_FALSE(plan.branches.empty());
  std::vector<unsigned> leaves(pins.size() - 1), branches(plan.branches.size());
  auto inspect = [&](const auto& loads, size_t parent) {
    EXPECT_LE(loads.size(), 2u);
    for (int index : loads) {
      if (index < 0) {
        ASSERT_LT(size_t(-1 - index), parent);
        ++branches.at(-1 - index);
      } else {
        ++leaves.at(index);
      }
    }
  };
  for (size_t i = 0; i < plan.branches.size(); ++i) {
    inspect(plan.branches[i].loads, i);
  }
  inspect(plan.root, plan.branches.size());
  for (auto seen : leaves) {
    EXPECT_EQ(seen, 1u);
  }
  for (auto seen : branches) {
    EXPECT_EQ(seen, 1u);
  }
}
TEST(GlobalBuffers, SideLoadsDoNotDeepenTheTrunkAtEveryTile) {
  std::vector<std::pair<int, int>> edges;
  std::vector<int> pins{0};
  for (int tile = 1; tile <= 64; ++tile) {
    edges.emplace_back(tile - 1, tile);
    pins.insert(pins.end(), 3, tile);
  }
  const auto plan = livehd::gcell::cut_buffer_tree(edges, pins, 4, 1000, 65, 1, 1);
  std::vector<unsigned> depth;
  for (const auto& branch : plan.branches) {
    unsigned stages = 1;
    EXPECT_LE(branch.loads.size(), 4u);
    for (int load : branch.loads) {
      if (load < 0) {
        stages = std::max(stages, depth.at(-1 - load) + 1);
      }
    }
    depth.push_back(stages);
  }
  ASSERT_FALSE(depth.empty());
  EXPECT_EQ(*std::ranges::max_element(depth), 3u);  // four root outputs can reach 4^4 leaves
}
TEST(GlobalBuffers, OneStageTakesEveryLoadBehindIt) {
  // A trunk of 24 tiles with a load on every third one and a branch of six tiles with two loads halfway. The reach is five tiles.
  constexpr int columns = 25;
  constexpr double reach = 50, step = 10;
  std::vector<std::pair<int, int>> edges;
  std::vector<int> pins{0};
  std::map<int, int> up;
  const auto wire = [&](int from, int to) {
    edges.emplace_back(from, to);
    up[to] = from;
  };
  for (int tile = 1; tile < columns; ++tile) {
    wire(tile - 1, tile);
    if (tile % 3 == 0) {
      pins.push_back(tile);
    }
  }
  for (int row = 1; row <= 6; ++row) {
    wire(12 + (row - 1) * columns, 12 + row * columns);
  }
  pins.push_back(12 + 4 * columns);
  pins.push_back(12 + 6 * columns);
  const auto plan = livehd::gcell::cut_buffer_tree(edges, pins, 32, reach, columns, 10, 10);
  ASSERT_FALSE(plan.branches.empty());
  // The tracks of all stages: each drives one tree of the route's edges down to its own loads.
  size_t tracks = 0;
  const auto measure = [&](int from, const std::vector<int>& loads) {
    std::set<int> used;
    for (int load : loads) {
      double length = 0;
      for (int tile = load < 0 ? plan.branches.at(-1 - load).tile : pins.at(1 + load); tile != from; tile = up.at(tile)) {
        used.insert(tile);
        length += step;
      }
      EXPECT_LE(length, reach);
    }
    tracks += used.size();
  };
  for (const auto& stage : plan.branches) {
    measure(stage.tile, stage.loads);
  }
  measure(pins.front(), plan.root);
  EXPECT_EQ(tracks, edges.size());  // no edge carries two wires of the net
}
TEST(GlobalBuffers, LoadsBeyondAMacroGetTheirStageBeforeTheWayOverIt) {
  // One row of tiles. No stage can stand on tiles 4 to 12, the reach is five tiles.
  std::vector<std::pair<int, int>> edges;
  for (int tile = 1; tile <= 14; ++tile) {
    edges.emplace_back(tile - 1, tile);
  }
  const std::function<bool(int)> site = [](int tile) { return tile < 4 || tile > 12; };
  const auto cut = [&](const std::vector<int>& pins) { return livehd::gcell::cut_buffer_tree(edges, pins, 8, 50, 15, 10, 10, site, {}, site); };
  // Three loads at the far end: one stage beside the macro takes all of them, and only its input hangs on the wire over it.
  const auto group = cut({0, 14, 14, 14});
  ASSERT_EQ(group.branches.size(), 2u);
  EXPECT_EQ(group.branches[0].tile, 13);
  EXPECT_EQ(group.branches[0].loads.size(), 3u);
  EXPECT_EQ(group.branches[1].tile, 3);
  EXPECT_EQ(group.branches[1].loads, std::vector<int>{-1});
  // A single load next to the macro needs no stage beside it.
  const auto single = cut({0, 13});
  ASSERT_EQ(single.branches.size(), 1u);
  EXPECT_EQ(single.branches[0].tile, 3);
  // The stages of a net on free tiles do not move.
  const std::vector<int> pins{0, 14, 14, 14};
  const auto free = livehd::gcell::cut_buffer_tree(edges, pins, 8, 50, 15, 10, 10);
  const auto told = livehd::gcell::cut_buffer_tree(edges, pins, 8, 50, 15, 10, 10, {}, {}, [](int) { return true; });
  ASSERT_EQ(free.branches.size(), told.branches.size());
  for (size_t i = 0; i < free.branches.size(); ++i) {
    EXPECT_EQ(free.branches[i].tile, told.branches[i].tile);
  }
}
TEST(TimedBuffers, TheCriticalSinkStaysOnAWeakSourceAndTheRestGoesBehindOneBuffer) {
  using namespace livehd::gcell;
  // One tile, no wire: a 10 kohm source, one sink due now and twelve due much later, 1 fF each.
  const std::vector<int> pins(14, 0);
  std::vector<Timed_sink> sinks(13, {1, 1000, 0});
  sinks[4].required_ps = 0;
  const std::vector<Timed_strength> strengths{
      {1, 10, 1000, 0, 16}
  };
  const auto tree = timed_buffer_tree({}, pins, sinks, strengths, 10000, 16, 0, {0, 0}, 1, 10, 10, 0);
  ASSERT_TRUE(tree);
  ASSERT_EQ(tree->topology.branches.size(), 1u);
  EXPECT_EQ(tree->topology.branches[0].loads.size(), 12u);
  EXPECT_EQ(tree->strengths, std::vector<int>{0});
  ASSERT_EQ(tree->topology.root.size(), 2u);
  EXPECT_NE(std::ranges::find(tree->topology.root, 4), tree->topology.root.end());
  EXPECT_NE(std::ranges::find(tree->topology.root, -1), tree->topology.root.end());
  // The source sees the sink and the buffer input: 10 kohm * 2 fF = 20 ps. Unbuffered it would be 130 ps.
  EXPECT_NEAR(tree->slack_ps, -20, 1e-9);
  // A strong source gains 1.1 ps from the buffer: less than a buffer must gain here. The same on the weak source
  // when a buffer must gain more than the 110 ps it does.
  const auto strong = timed_buffer_tree({}, pins, sinks, strengths, 100, 16, 0, {0, 0}, 1, 10, 10, 2);
  ASSERT_TRUE(strong);
  EXPECT_TRUE(strong->topology.branches.empty());
  EXPECT_NEAR(strong->slack_ps, -1.3, 1e-9);
  const auto costly = timed_buffer_tree({}, pins, sinks, strengths, 10000, 16, 0, {0, 0}, 1, 10, 10, 200);
  ASSERT_TRUE(costly);
  EXPECT_TRUE(costly->topology.branches.empty());
  // No sink with a required time: there is nothing to optimize.
  const std::vector<Timed_sink> idle(13, {1, std::numeric_limits<double>::infinity(), 0});
  EXPECT_FALSE(timed_buffer_tree({}, pins, idle, strengths, 10000, 16, 0, {0, 0}, 1, 10, 10, 0));
}
TEST(TimedBuffers, ALongWireIsRepeatedWhereSitesAllowAndTheSlackIsTheChainsDelay) {
  using namespace livehd::gcell;
  // One sink at the end of 20 tiles of 100 units; 4 ohm and 0.02 fF per unit: 8 kohm and 40 fF unbuffered.
  std::vector<std::pair<int, int>> edges;
  for (int t = 0; t < 20; ++t) {
    edges.emplace_back(t, t + 1);
  }
  const std::vector<int> pins{0, 20};
  const std::vector<Timed_sink> sinks{
      {2, 0, 0}
  };
  const std::vector<Timed_strength> strengths{
      {1, 10, 1000, 0, 4},
      {4,  8,  250, 0, 4}
  };
  const Timed_wire wire{4, 0.02};
  const double source = 1000;
  // The delay of a chain of repeaters on the line, from the same line-and-Elmore model.
  const auto chain = [&](const Timed_tree& tree) {
    double delay = 0, load = sinks[0].cap_ff;
    int at = 20;
    for (size_t i = 0; i < tree.topology.branches.size(); ++i) {
      const auto& stage = tree.topology.branches[i];
      const auto& s = strengths.at(tree.strengths.at(i));
      const double length = 100. * (at - stage.tile);
      delay += length * wire.ohm * (load + 0.5 * length * wire.cap_ff) * 1e-3 + s.intrinsic_ps + s.resistance_ohm * (load + length * wire.cap_ff) * 1e-3;
      load = s.input_ff;
      at = stage.tile;
    }
    const double length = 100. * at;
    return delay + length * wire.ohm * (load + 0.5 * length * wire.cap_ff) * 1e-3 + source * (load + length * wire.cap_ff) * 1e-3;
  };
  const auto bare = timed_buffer_tree(edges, pins, sinks, strengths, source, 4, 0, wire, 21, 100, 100, 1e9);
  ASSERT_TRUE(bare);
  EXPECT_TRUE(bare->topology.branches.empty());
  EXPECT_NEAR(bare->slack_ps, -(8000 * (2 + 20) + 1000 * 42) * 1e-3, 1e-9);
  const auto tree = timed_buffer_tree(edges, pins, sinks, strengths, source, 4, 0, wire, 21, 100, 100, 0);
  ASSERT_TRUE(tree);
  ASSERT_GE(tree->topology.branches.size(), 2u);
  for (size_t i = 0; i < tree->topology.branches.size(); ++i) {
    // Each repeater drives the one before it (or the sink), from a tile nearer the source.
    EXPECT_EQ(tree->topology.branches[i].loads, std::vector<int>{i ? -int(i) : 0});
    if (i) {
      EXPECT_LE(tree->topology.branches[i].tile, tree->topology.branches[i - 1].tile);
    }
  }
  EXPECT_EQ(tree->topology.root, std::vector<int>{-int(tree->topology.branches.size())});
  EXPECT_NEAR(tree->slack_ps, -chain(*tree), 1e-9);
  EXPECT_GT(tree->slack_ps, bare->slack_ps + 5);
  // No other placement of the same number of the same repeaters on the line is faster (exhaustive for two).
  if (tree->topology.branches.size() == 2) {
    for (int far = 0; far <= 20; ++far) {
      for (int near = 0; near <= far; ++near) {
        Timed_tree other = *tree;
        other.topology.branches[0].tile = far;
        other.topology.branches[1].tile = near;
        EXPECT_GE(chain(other), chain(*tree) - 1e-9) << far << " " << near;
      }
    }
  }
  // Only tiles with a site take a repeater.
  const auto sited = timed_buffer_tree(edges, pins, sinks, strengths, source, 4, 0, wire, 21, 100, 100, 0, [](int tile) { return tile == 7; });
  ASSERT_TRUE(sited);
  ASSERT_FALSE(sited->topology.branches.empty());
  for (const auto& stage : sited->topology.branches) {
    EXPECT_EQ(stage.tile, 7);
  }
  EXPECT_NEAR(sited->slack_ps, -chain(*sited), 1e-9);
  EXPECT_LE(sited->slack_ps, tree->slack_ps + 1e-9);
}
TEST(TimedBuffers, ASinkThatIsNeverCriticalGetsNoRepeaterButTheOneThatHidesItsWire) {
  using namespace livehd::gcell;
  // A critical sink beside a weak source, and a sink at the end of 40 more tiles that is never critical.
  std::vector<std::pair<int, int>> edges;
  for (int t = 0; t < 40; ++t) {
    edges.emplace_back(t, t + 1);
  }
  const std::vector<int> pins{0, 1, 40};
  const Timed_wire wire{0.02, 0.0002};
  constexpr double never = std::numeric_limits<double>::infinity();
  const auto plan = [&](double cost, double max_cap_ff) {
    const std::vector<Timed_sink> sinks{
        {1,     0, 0},
        {1, never, 0}
    };
    const std::vector<Timed_strength> strengths{
        {0.6, 12, 6000, max_cap_ff, 16},
        {1.2, 12, 3000, max_cap_ff, 16}
    };
    return timed_buffer_tree(edges, pins, sinks, strengths, 5000, 16, 0, wire, 41, 1000, 1000, cost);
  };
  // One buffer takes the 8 fF of wire off the source. More of them would only make the late sink earlier.
  for (double cost : {0., 2.}) {
    const auto tree = plan(cost, 0);
    ASSERT_TRUE(tree);
    ASSERT_EQ(tree->topology.branches.size(), 1u) << cost;
    EXPECT_LE(tree->topology.branches[0].tile, 1) << cost;
    EXPECT_EQ(tree->topology.branches[0].loads, std::vector<int>{1}) << cost;
    EXPECT_GT(tree->slack_ps, plan(1e3, 0)->slack_ps + 30) << cost;
  }
  // None, when it costs more than it takes off.
  EXPECT_TRUE(plan(1e3, 0)->topology.branches.empty());
  // A stage may drive 4 fF: three of them for 9 fF of wire and sink, and no stage per tile.
  const auto limited = plan(2, 4);
  ASSERT_TRUE(limited);
  EXPECT_EQ(limited->topology.branches.size(), 3u);
}
TEST(TimedBuffers, AStageNeverDrivesMoreLoadsThanItsStrengthAllows) {
  using namespace livehd::gcell;
  // Forty equal sinks in one tile behind a weak source: stages of at most four, and four on the source.
  const std::vector<int> pins(41, 0);
  const std::vector<Timed_sink> sinks(40, {1, 0, 0});
  const std::vector<Timed_strength> strengths{
      {1, 10, 1000, 0, 4}
  };
  const auto tree = timed_buffer_tree({}, pins, sinks, strengths, 5000, 4, 0, {0, 0}, 1, 10, 10, 0);
  ASSERT_TRUE(tree);
  std::vector<unsigned> seen(40);
  const auto visit = [&](const std::vector<int>& loads, size_t parent) {
    EXPECT_LE(loads.size(), 4u);
    for (int id : loads) {
      if (id < 0) {
        ASSERT_LT(size_t(-1 - id), parent);
      } else {
        ++seen[id];
      }
    }
  };
  for (size_t i = 0; i < tree->topology.branches.size(); ++i) {
    visit(tree->topology.branches[i].loads, i);
  }
  visit(tree->topology.root, tree->topology.branches.size());
  EXPECT_TRUE(std::ranges::all_of(seen, [](unsigned n) { return n == 1; }));
  // A disconnected route has no tree.
  const std::vector<std::pair<int, int>> apart{
      {2, 3}
  };
  const std::vector<int> two{0, 3};
  const std::vector<Timed_sink> one{
      {1, 0, 0}
  };
  EXPECT_FALSE(timed_buffer_tree(apart, two, one, strengths, 5000, 4, 0, {0, 0}, 4, 10, 10, 0));
}
TEST(GlobalBuffers, CriticalTierSitsBehindOneRootStageOfItsOwn) {
  // Twelve local sinks on a fanout of four; sinks 3 and 7 are marked 2: one stage at the root drives exactly them, and
  // the other ten sinks are in the ordinary stages.
  const std::vector<int> local(13, 0);
  std::vector<char> tier(12);
  tier[3] = tier[7] = 2;
  const auto plan = livehd::gcell::cut_buffer_tree({}, local, 4, 15, 2, 10, 10, {}, tier);
  size_t owners = 0;
  std::vector<unsigned> seen(12);
  for (size_t b = 0; b < plan.branches.size(); ++b) {
    const auto& loads = plan.branches[b].loads;
    if (std::ranges::find(loads, 3) != loads.end()) {
      ++owners;
      EXPECT_EQ(loads, (std::vector<int>{3, 7}));
      EXPECT_NE(std::ranges::find(plan.root, -1 - int(b)), plan.root.end());  // driven by the root itself
    }
    for (int index : loads) {
      if (index >= 0) {
        ++seen.at(index);
      }
    }
  }
  for (int index : plan.root) {
    EXPECT_LT(index, 0);  // every sink is behind a stage
  }
  EXPECT_EQ(owners, 1u);
  EXPECT_LE(plan.root.size(), 4u);
  for (auto count : seen) {
    EXPECT_EQ(count, 1u);
  }
}
TEST(GlobalBuffers, DirectLoadsStayOffTheFanoutStages) {
  // Eight local sinks on a fanout of four: two stages. A direct sink stays on the root beside them.
  const std::vector<int> local{0, 0, 0, 0, 0, 0, 0, 0, 0};
  std::vector<char> direct(8);
  direct[2] = 1;
  const auto plan = livehd::gcell::cut_buffer_tree({}, local, 4, 15, 2, 10, 10, {}, direct);
  EXPECT_LE(plan.root.size(), 4u);
  EXPECT_NE(std::ranges::find(plan.root, 2), plan.root.end());
  std::vector<unsigned> seen(8);
  for (int index : plan.root) {
    if (index >= 0) {
      ++seen.at(index);
    }
  }
  for (const auto& branch : plan.branches) {
    EXPECT_LE(branch.loads.size(), 4u);
    for (int index : branch.loads) {
      EXPECT_NE(index, 2);
      if (index >= 0) {
        ++seen.at(index);
      }
    }
  }
  for (auto count : seen) {
    EXPECT_EQ(count, 1u);
  }
  // Past the reach a direct sink takes a repeater of its own: the other sinks of its tile do not share it.
  const std::vector<std::pair<int, int>> edges{
      {0, 1},
      {1, 2},
      {2, 3},
      {3, 4}
  };
  const std::vector<int> far{0, 4, 4, 4, 4, 4};
  std::vector<char> first(5);
  first[0] = 1;
  const auto reached = livehd::gcell::cut_buffer_tree(edges, far, 4, 15, 5, 10, 10, {}, first);
  size_t owners = 0;
  for (const auto& branch : reached.branches) {
    if (std::ranges::find(branch.loads, 0) != branch.loads.end()) {
      ++owners;
      EXPECT_EQ(branch.loads, std::vector<int>{0});
    }
  }
  EXPECT_EQ(owners, 1u);
  // Without the marks the same calls give the trees they gave before.
  const auto plain = livehd::gcell::cut_buffer_tree({}, local, 4, 15, 2, 10, 10);
  EXPECT_EQ(std::ranges::find(plain.root, 2), plain.root.end());
}
TEST(GlobalBuffers, RoundTripSelectedBranchesAndInstances) {
  livehd::gcell::Hints h;
  h.cols = h.rows = 2;
  h.tile_w = h.tile_h = 10;
  h.nets["n"].access_tiles = {3, 1, 1};
  auto& b = h.buffers["d:Q"];
  b.master = "BUF";
  b.sinks = {"a:D", "b:D"};
  b.masters = {"BUF4"};
  b.instances = {"inserted"};
  b.topology.branches = {
      {1, {0, 1}}
  };
  b.topology.root = {-1};
  std::stringstream io;
  livehd::gcell::write_hints(h, io);
  const auto parsed = livehd::gcell::read_hints(io);
  EXPECT_EQ(parsed.nets.at("n").access_tiles, h.nets.at("n").access_tiles);
  const auto& actual = parsed.buffers.at("d:Q");
  EXPECT_EQ(actual.instances, b.instances);
  EXPECT_EQ(actual.masters, b.masters);
  EXPECT_EQ(actual.sinks, b.sinks);
  EXPECT_EQ(actual.topology.root, b.topology.root);
  EXPECT_EQ(actual.topology.branches.at(0).loads, b.topology.branches[0].loads);
}
