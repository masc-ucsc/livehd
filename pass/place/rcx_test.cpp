// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "rcx.hpp"

#include <sstream>

#include "gtest/gtest.h"
#include "rc_tree.hpp"

namespace livehd::rcx {
namespace ph = physical;

TEST(Rcx, UnequalPinLoadsMatchPrediction) {
  const bsyn::Wire_fit fit{.5, 1, 4, 2, 3};
  const std::vector<std::string> sinks{"q:A", "r:B"};
  auto tree = predict(fit, 10 * std::sqrt(2.), "d:Y", sinks);
  tree.nodes[2].capacitance_ff += 1;
  tree.nodes[3].capacitance_ff += 3;
  const auto actual = placement::late::analyze_rc_tree(tree, 0);
  EXPECT_NEAR(actual.elmore_ps[2][0], fit.predict(5, 5, 0, 0, 1, 2, 3).delay_ps, 1e-10);
  EXPECT_NEAR(actual.elmore_ps[3][0], fit.predict(0, 0, 5, 5, 3, 2, 1).delay_ps, 1e-10);
  EXPECT_EQ(fit.predict(0, 0, 5, 5, 3, 2).delay_ps, fit.delay_like(fit.length(15), 2, 3));
}

TEST(Rcx, ConservesMetalLoadAcrossFanout) {
  const bsyn::Wire_fit fit{.5, 1, 4, 2, 3};
  for (const size_t fanout : {1, 2, 8, 16, 256, 1631}) {
    std::vector<std::string> sinks;
    for (size_t i = 0; i < fanout; ++i) {
      sinks.push_back("cell" + std::to_string(i) + ":A");
    }
    const auto tree = predict(fit, 10, "d:Y", sinks);
    double total = 0;
    for (const auto& node : tree.nodes) {
      EXPECT_GE(node.capacitance_ff, 0);
      total += node.capacitance_ff;
    }
    EXPECT_NEAR(total, fit.predict(0, 0, 5, 5, 0).wire_ff, 1e-9);
  }
}

TEST(Rcx, GlobalDetourUsesDirectionalEdges) {
  ph::Floorplan fp;
  fp.terminals = {
      {"a", "a",  "INPUT",  500, 500, ph::Orientation::N, ph::Status::PLACED, {}},
      {"y", "a", "OUTPUT", 1500, 500, ph::Orientation::N, ph::Status::PLACED, {}}
  };
  fp.nets.push_back({
      "a", {{"PIN", "y"}, {"PIN", "a"}}
  });
  ph::Parasitics rc;
  rc.nets.push_back({
      "a", {{"a", .5}, {"y", .5}},
       {{0, 1, 1}},
       1
  });
  gcell::Hints grid;
  grid.tile_w = grid.tile_h = 1000;
  grid.cols = grid.rows = 2;
  auto& guide = grid.nets["a"];
  guide.edges = {0, 2, 2, 3, 3, 1};
  guide.access_tiles = {0, 1};
  const auto result = global_route(fp,
                                   {
  },
                                   rc, grid, {}, {{2, 3, 4, 5, "unit"}, {}});
  ASSERT_TRUE(result.fallback.empty());
  const auto& net = result.nets.at(0).tree;
  EXPECT_EQ(net.wire_length_um, 3);
  const auto analysis = placement::late::analyze_rc_tree(net, 4);
  EXPECT_EQ(analysis.total_cap_ff[0], 13);
  EXPECT_NEAR(analysis.elmore_ps[5][0], 0.065, 1e-12);
  guide.kind = gcell::Hints::single;
  EXPECT_EQ(global_route(fp, {}, rc, grid, {}, {}).nets.at(0).tree, rc.nets[0]);
}

namespace {
struct Parallel {
  ph::Floorplan fp;
  ph::Parasitics rc;
  ph::Pin_locations pins;
  gcell::Hints hints;
  placement::Layer_capacity_grid grid{
      0, 0, 1000, 1000, 2, 1, {{"M1", true, {2, 2}}, {"M2", false, {9, 9}}, {"M3", true, {2, 2}}}
  };
  Early_rc model{
      {1, 10, 2, 12, "unit"},
      {}
  };

  Parallel() {
    hints.tile_w = hints.tile_h = 1000;
    hints.cols = 2;
    hints.rows = 1;
    model.layers.coupling_ff_um = {
        {"M1",     {1, 4}},
        {"M2", {200, 200}},
        {"M3",     {3, 8}}
    };
  }
  void add(std::string name, int x, int y, bool reverse = false) {
    const auto sink = name + "_sink";
    const int a = x + (reverse ? 1000 : 0), b = x + (reverse ? 0 : 1000);
    pins[name] = {a, y};
    pins[sink] = {b, y};
    fp.terminals.push_back({name, name, "INPUT", a, y, ph::Orientation::N, ph::Status::PLACED, {}});
    fp.terminals.push_back({sink, name, "OUTPUT", b, y, ph::Orientation::N, ph::Status::PLACED, {}});
    fp.nets.push_back({
        name, {{"PIN", name}, {"PIN", sink}}
    });
    rc.nets.push_back(placement::steiner_rc(name,
                                            {
                                                {name, pins.at(name)},
                                                {sink, pins.at(sink)}
    },
                                            model.wire, fp.dbu));
    auto& guide = hints.nets[name];
    guide.edges = {int(reverse), int(!reverse)};
    guide.access_tiles = guide.edges;
  }
  Snapshot global() const { return global_route(fp, {}, rc, hints, grid, model); }
  Snapshot placement_rc() const { return placed(fp, rc, pins, grid, model); }
};
double capacitance(const ph::Rc_net& net) {
  double total = 0;
  for (const auto& node : net.nodes) {
    total += node.capacitance_ff;
  }
  return total;
}
}  // namespace

TEST(Rcx, LayerCapacityAndReversedGuides) {
  Parallel p;
  p.add("a", 500, 500);
  auto one = p.global();
  ASSERT_TRUE(one.nets.at(0).coupling.empty());
  EXPECT_DOUBLE_EQ(capacitance(one.nets.at(0).tree), 2);
  p.add("b", 500, 500, true);
  const auto two = p.global();
  ASSERT_TRUE(two.fallback.empty());
  // Four tracks, two on each H metal. Of the 12 ordered track pairs
  // two are neighbours on M1, two on M3. Expected Cc = (2*4+2*8)/12.
  for (const auto& n : two.nets) {
    ASSERT_EQ(n.coupling.size(), 2);
    for (const auto& c : n.coupling) {
      EXPECT_NE(c.node, c.other_node);
      EXPECT_DOUBLE_EQ(c.ff, 1);
    }
  }
  auto timed = p.rc;
  two.apply(timed, ph::Parasitics::Stage::global_route);
  EXPECT_DOUBLE_EQ(capacitance(timed.nets[0]), 4);
  // A blockage on the far side removes M3 from this crossing.
  p.grid.layers.back().tracks[1] = 0;
  const auto blocked = p.global();
  EXPECT_DOUBLE_EQ(capacitance(blocked.nets[0].tree), 1);
  EXPECT_DOUBLE_EQ(blocked.nets[0].coupling.at(0).ff, 2);
  // Overflow cannot supply more neighbours than a full layer.
  p.add("c", 500, 500);
  p.global().apply(timed, ph::Parasitics::Stage::global_route);
  EXPECT_DOUBLE_EQ(capacitance(timed.nets[0]), 5);
}

TEST(Rcx, PinAccessChargesGroundWithoutInventingNeighbors) {
  Parallel p;
  p.add("a", 250, 500);
  // One micron of crossing and two 0.25 um stubs at 2 fF/um.
  EXPECT_DOUBLE_EQ(capacitance(p.global().nets.at(0).tree), 3);
  p.model.layers.coupling_ff_um.clear();
  // The default ground fraction of the horizontal 10 fF/um is half.
  EXPECT_DOUBLE_EQ(capacitance(p.global().nets.at(0).tree), 7.5);
}

TEST(Rcx, PlacementOnlyChargesLocalParallelDemand) {
  Parallel p;
  p.add("a", 0, 100);
  p.add("far", 1000, 100);
  const auto sparse = p.placement_rc();
  ASSERT_TRUE(sparse.fallback.empty());
  EXPECT_DOUBLE_EQ(capacitance(sparse.nets[0].tree), 2);
  p.add("near", 0, 200);
  const auto busy = p.placement_rc();
  ASSERT_TRUE(busy.fallback.empty());
  EXPECT_DOUBLE_EQ(capacitance(busy.nets[0].tree), 4);
  EXPECT_DOUBLE_EQ(capacitance(busy.nets[1].tree), 2);
  EXPECT_DOUBLE_EQ(capacitance(busy.nets[2].tree), 4);
  EXPECT_TRUE(busy.nets[0].coupling.empty());
  EXPECT_EQ(busy.nets[0].tree.edges, p.rc.nets[0].edges);
}

TEST(Rcx, AdjacentMetalPartialOverlap) {
  ph::Technology tech;
  tech.routing_layers = {"M1"};
  tech.layers["M1"].width = .02;
  tech.layers["M1"].pitch_y = .1;
  ph::Floorplan fp;
  ph::Parasitics rc;
  Access access;
  const auto trace = [&](std::string a, std::string b, int x, int y) {
    fp.nets.push_back({
        a, {{"PIN", a}, {"PIN", b}},
         {{"ROUTED", {{"M1", {}, {}, {ph::Route_point{x, y, 0}, ph::Route_point{x + 1000, y, 0}}}}}}
    });
    for (const auto& pin : {a, b}) {
      const int pos = pin == a ? x : x + 1000;
      fp.terminals.push_back({pin, a, pin == a ? "INPUT" : "OUTPUT", pos, y, ph::Orientation::N, ph::Status::PLACED, {{"M1", {-10, -10, 10, 10}}}});
      access[a].push_back({pin, "M1", pos, y});
    }
    rc.nets.push_back({
        a, {{a, 0}, {b, 0}},
         {{0, 1, 0}}
    });
  };
  trace("a", "y", 100, 100);
  trace("b", "z", 600, 200);
  trace("c", "w", 100, 400);
  placement::Route_technology_rc model;
  model.layers["M1"] = {5, 10};
  model.coupling_ff_um["M1"] = {2, 4};
  const auto result = detailed_route(fp, tech, rc, model, access);
  ASSERT_TRUE(result.fallback.empty()) << result.fallback.begin()->first;
  ASSERT_EQ(result.nets.size(), 3);
  for (size_t i = 0; i < 3; ++i) {
    const auto& n = result.nets[i];
    EXPECT_EQ(n.tree.edges.at(0).resistance_ohm, 5);
    double ground = 0, cc = 0;
    for (const auto& node : n.tree.nodes) {
      ground += node.capacitance_ff;
    }
    for (const auto& c : n.coupling) {
      cc += c.ff;
      EXPECT_EQ(c.other_net, 1 - i);
    }
    EXPECT_EQ(ground, 2);
    EXPECT_EQ(cc, i == 2 ? 0 : 2);
  }
  std::ostringstream spef;
  write_spef(spef, "test", result);
  EXPECT_NE(spef.str().find("*D_NET *1 4\n*CONN\n*P a I"), std::string::npos);
  EXPECT_NE(spef.str().find("*D_NET *3 2\n"), std::string::npos);
  const auto check_estimated = [&](Snapshot partial) {
    auto copy = rc;
    partial.apply(copy, ph::Parasitics::Stage::detailed_route);
    EXPECT_TRUE(copy.approximate);
  };
  auto partial = result;
  partial.fallback["unrouted"] = 1;
  check_estimated(partial);
  partial = result;
  partial.nets.back() = partial.nets.front();
  check_estimated(partial);
  partial.nets.pop_back();
  check_estimated(partial);
  partial = result;
  partial.nets.back().parallel.push_back({0, 1, 5});
  check_estimated(partial);
  result.apply(rc, ph::Parasitics::Stage::detailed_route);
  const auto replay = ph::deserialize_parasitics_exact(ph::serialize_parasitics(rc));
  EXPECT_EQ(replay.stage, ph::Parasitics::Stage::detailed_route);
  EXPECT_FALSE(replay.approximate);
  EXPECT_EQ(placement::late::analyze_rc_tree(replay.nets[0], 0).total_cap_ff[0], 4);
  EXPECT_EQ(placement::late::analyze_rc_tree(replay.nets[2], 0).total_cap_ff[0], 2);
}
}  // namespace livehd::rcx
