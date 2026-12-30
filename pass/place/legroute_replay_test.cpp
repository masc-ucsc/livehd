// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "legroute_replay.hpp"

#include <sstream>
#include <string>

#include "gtest/gtest.h"

namespace livehd::placement {
TEST(LegrouteReplay, CountsEachNetOncePerEdgeOnThePlanGrid) {
  gcell::Hints hints;
  hints.x0 = 100;
  hints.y0 = -200;
  hints.tile_w = 10;
  hints.tile_h = 20;
  hints.cols = 4;
  hints.rows = 3;
  hints.edge_capacity.assign(24, 1);
  hints.edge_capacity[4] = 0;
  auto& sig = hints.nets["sig"];
  sig.gcells = {0, 1};
  sig.edges = {1, 0};
  hints.nets["waiting"].kind = gcell::Hints::unresolved;
  hints.nets["missing"].kind = gcell::Hints::single;

  physical::Floorplan fp;
  auto& net = fp.nets.emplace_back();
  net.name = "sig";
  auto& paths = net.wires.edit().emplace_back().paths;
  using P = physical::Route_point;
  // Cross three horizontal edges, then retrace them on another layer. A new
  // path starts at tile zero and crosses two vertical edges, independently.
  paths.emplace_back().steps = {
      P{130, -199, {}},
      P{100, -199, {}},
      physical::Route_via{"v"},
      P{130, -199, {}}
  };
  paths.emplace_back().steps = {
      P{100, -199, {}},
      P{100, -150, {}}
  };
  auto& waiting = fp.nets.emplace_back();
  waiting.name = "waiting";
  waiting.wires.edit().emplace_back().paths.emplace_back().steps = {
      P{100, -199, {}},
      P{110, -199, {}}
  };
  fp.nets.emplace_back().name = "missing";
  fp.nets.emplace_back().name = "excluded";
  std::ostringstream out;
  const auto r = replay_routes(fp, hints, out);
  EXPECT_EQ(r.wired, 2);
  EXPECT_EQ(r.unwired, 1);
  EXPECT_EQ(r.excluded, 1);
  EXPECT_EQ(r.crossings_h, 4);
  EXPECT_EQ(r.crossings_v, 2);
  EXPECT_EQ(r.zero_capacity_crossings, 1);
  EXPECT_EQ(r.overflow_edges, 2);
  EXPECT_EQ(r.overflow_tracks, 2);
  EXPECT_EQ(r.compared_nets, 1);
  EXPECT_EQ(r.compared_crossings, 5);
  EXPECT_EQ(r.guide_edges, 1);
  EXPECT_EQ(r.shared_edges, 1);
  EXPECT_EQ(r.outside_margin1_nets, 1);
  EXPECT_EQ(r.outside_margin1_crossings, 2);
  EXPECT_NE(out.str().find("sig\trouted\t1\t3\t2\t1\t1\t1\t2\t2\n"), std::string::npos);
  EXPECT_NE(out.str().find("waiting\tunresolved\t1\t1\t0\t0\tNA\tNA\tNA\tNA\n"), std::string::npos);
}

TEST(LegrouteReplay, IndependentPointsAndOneColumnGrid) {
  gcell::Hints hints;
  hints.tile_w = hints.tile_h = 10;
  hints.cols = 1;
  hints.rows = 4;
  hints.edge_capacity.assign(8, 0);
  hints.edge_capacity[1] = 1;
  auto& sig = hints.nets["sig"];
  sig.gcells = {0, 1};
  sig.edges = {0, 1};
  physical::Floorplan fp;
  auto& net = fp.nets.emplace_back();
  net.name = "sig";
  auto& paths = net.wires.edit().emplace_back().paths;
  using P = physical::Route_point;
  paths.emplace_back().steps = {
      P{5, 10, {}},
      P{5, -1, {}}
  };
  paths.emplace_back().steps = {
      P{5, 35, {}},
      physical::Route_via{"v"}
  };
  std::ostringstream out;
  const auto r = replay_routes(fp, hints, out);
  EXPECT_EQ(r.crossings_h, 0);
  EXPECT_EQ(r.crossings_v, 1);
  EXPECT_EQ(r.overflow_tracks, 0);
  EXPECT_EQ(r.shared_edges, 1);
  EXPECT_EQ(r.outside_margin1_nets, 1);
  EXPECT_EQ(r.outside_margin1_crossings, 0);
}
}  // namespace livehd::placement
