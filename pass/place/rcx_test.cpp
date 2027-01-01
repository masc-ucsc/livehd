// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "rcx.hpp"

#include <algorithm>
#include <numeric>
#include <sstream>

#include "gtest/gtest.h"
#include "rc_tree.hpp"

namespace livehd::rcx {
namespace ph = physical;

namespace {
ph::Unplaced_wire wire_of(const bsyn::Wire_fit& fit) {
  ph::Unplaced_wire wire;
  fit.apply(wire, true);
  return wire;
}
}  // namespace

TEST(Rcx, RepairRetainsUnchangedLandingsAndRestoresOnlyTheLastTrial) {
  Access access{
      {  "kept", {{"a:Y", "M1", 1, 2}}},
      { "first", {{"b:Y", "M1", 3, 4}}},
      {"second", {{"c:Y", "M2", 5, 6}}}
  };
  auto accepted = take_changed_access(access, {"first", "new"});
  EXPECT_EQ(accepted.size(), 1u);
  auto rejected = take_changed_access(access, {"first", "second"});
  ASSERT_EQ(access.size(), 1u);
  EXPECT_EQ(access.at("kept").front().x, 1);
  access.merge(rejected);
  EXPECT_FALSE(access.contains("first"));
  EXPECT_EQ(access.at("second").front().y, 6);
}

TEST(Rcx, UnequalPinLoadsMatchPrediction) {
  const bsyn::Wire_fit fit{.5, 1, 4, 2, 3};
  const std::vector<std::string> sinks{"q:A", "r:B"};
  auto tree = predict(wire_of(fit), 10 * std::sqrt(2.), "d:Y", sinks);
  tree.nodes[2].capacitance_ff += 1;
  tree.nodes[3].capacitance_ff += 3;
  const auto actual = placement::late::analyze_rc_tree(tree, 0);
  EXPECT_NEAR(actual.elmore_ps[2][0], fit.predict(5, 5, 0, 0, 1, 2, 3).delay_ps, 1e-10);
  EXPECT_NEAR(actual.elmore_ps[3][0], fit.predict(0, 0, 5, 5, 3, 2, 1).delay_ps, 1e-10);
  EXPECT_EQ(fit.predict(0, 0, 5, 5, 3, 2).delay_ps, fit.delay_like(fit.length(15), 2, 3));
}

// The estimate that the optimization steps use, and the net in the SPEF.
TEST(Rcx, TheTreeHasTheDelaysOfTheEstimate) {
  bsyn::Wire_fit fit{.5, 1, 4, 2, 3};
  fit.k_turn = 1;
  fit.access_tracks = 2;
  const auto wire = wire_of(fit);
  for (const size_t readers : {1, 2, 5, 30, 200}) {
    std::vector<std::string> sinks;
    double pins = 0;
    for (size_t i = 0; i < readers; ++i) {
      sinks.push_back("cell" + std::to_string(i) + ":A");
      pins += 1 + i % 3;
    }
    const double metal = wire.metal_um(12, readers);
    auto tree = predict(wire, metal, "d:Y", sinks);
    const size_t first = tree.nodes.size() - readers;
    for (size_t i = 0; i < readers; ++i) {
      tree.nodes[first + i].capacitance_ff += 1 + i % 3;
    }
    const auto actual = placement::late::analyze_rc_tree(tree, 0);
    const double way = wire.way_resistance(metal / wire.sharing.ways(readers), readers);
    for (size_t i = 0; i < readers; ++i) {
      const double behind = wire.sharing.metal_behind(metal * wire.cap_ff_um, readers) + wire.sharing.pins_behind(1 + i % 3, pins);
      EXPECT_NEAR(actual.elmore_ps[first + i][0], .001 * way * behind, 1e-9) << readers << " readers, " << i;
    }
  }
}

// The first repeater of a long wire is close to the driver, and the other readers of its net are not.
TEST(Rcx, AReaderHasTheDelayOfItsOwnWay) {
  const auto wire = wire_of(bsyn::Wire_fit{.5, 1, 4, 2, 3});
  const double metal = 120;
  std::vector<std::string> sinks{"far:A", "repeater:A"};
  std::vector<double> ways{20, 2}, pins{1, 4};
  for (int i = 0; i < 30; ++i) {
    sinks.push_back("cell" + std::to_string(i) + ":A");
    ways.push_back(20);
    pins.push_back(1);
  }
  const auto n = sinks.size();
  auto tree = predict(wire, metal, "d:Y", sinks, ways);
  double total = 0;
  for (auto& node : tree.nodes) {
    total += node.capacitance_ff;
    if (const auto at = std::ranges::find(sinks, node.pin.str()); at != sinks.end()) {
      node.capacitance_ff += pins[at - sinks.begin()];
    }
  }
  EXPECT_NEAR(total, metal * wire.cap_ff_um, 1e-9);
  const double all = std::accumulate(pins.begin(), pins.end(), 0.);
  const auto actual = placement::late::analyze_rc_tree(tree, 0);
  size_t found = 0;
  for (size_t node = 0; node < tree.nodes.size(); ++node) {
    const auto at = std::ranges::find(sinks, tree.nodes[node].pin.str());
    if (at == sinks.end()) {
      continue;
    }
    const auto i = at - sinks.begin();
    const double behind = wire.sharing.metal_behind(metal * wire.cap_ff_um, n) + wire.sharing.pins_behind(pins[i], all);
    const double expected = .001 * wire.way_resistance(ways[i], n) * behind;
    // The rest of the trunk does not charge the repeater, which left it already. The timer leaves that out.
    EXPECT_NEAR(actual.elmore_ps[node][0], expected, i == 1 ? 1e-9 : .1 * expected) << sinks[i];
    ++found;
  }
  EXPECT_EQ(found, n);
  EXPECT_THROW(predict(wire, metal, "d:Y", sinks, std::vector<double>{5}), std::invalid_argument);
}

TEST(Rcx, FanoutTurnsAndAccessAgreeWithPerLoadDelay) {
  bsyn::Wire_fit fit{.5, .5, 2, .25, 10};
  fit.k_via = 2;
  fit.k_turn = 1;
  fit.access_tracks = 4;
  const std::vector<std::string> sinks{"a:A", "b:A", "c:A", "d:A"};
  auto wire = wire_of(fit);
  wire.turn_length = 0;  // the hop is the shortest way
  auto tree = predict(wire, wire.metal_um(8, sinks.size()), "src:Y", sinks);
  const auto hop = fit.predict(0, 0, 2, 2, 1, sinks.size());
  EXPECT_DOUBLE_EQ(hop.resistance_ohm, 30 + 2 * (4 + .99 * 8));
  EXPECT_DOUBLE_EQ(.99 * tree.wire_length_um, .99 * 8 + 4);
  for (unsigned i = 2; i < tree.nodes.size(); ++i) {
    tree.nodes[i].capacitance_ff += 1;
  }
  const auto actual = placement::late::analyze_rc_tree(tree, 0);
  EXPECT_NEAR(actual.elmore_ps[2][0], hop.delay_ps, 1e-10);
}

TEST(Rcx, ConservesMetalLoadAcrossFanout) {
  const bsyn::Wire_fit fit{.5, 1, 4, 2, 3};
  for (const size_t fanout : {1, 2, 8, 16, 256, 1631}) {
    std::vector<std::string> sinks;
    for (size_t i = 0; i < fanout; ++i) {
      sinks.push_back("cell" + std::to_string(i) + ":A");
    }
    const auto tree = predict(wire_of(fit), 10, "d:Y", sinks);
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

  // The detailed router gives each cell a site before building its guides.
  // A net confined to one tile still needs the new pin separation.
  fp.dbu = 1000;
  fp.terminals[1].x = 750;
  const placement::Net_wire_rc wire{
      {2, 3, 4, 5, "unit"},
      {}
  };
  const auto legal = global_route_from_sites(fp, {}, wire, grid, {}, {wire.signal, {}});
  ASSERT_EQ(legal.nets.size(), 1);
  EXPECT_DOUBLE_EQ(legal.nets.front().tree.wire_length_um, .25);
  EXPECT_DOUBLE_EQ(placement::late::analyze_rc_tree(legal.nets.front().tree, 1).total_cap_ff[0], .75);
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
  ASSERT_TRUE(one.couplings(0).empty());
  EXPECT_DOUBLE_EQ(capacitance(one.nets.at(0).tree), 2);
  p.add("b", 500, 500, true);
  const auto two = p.global();
  ASSERT_TRUE(two.fallback.empty());
  // Four tracks, two on each H metal. Of the 12 ordered track pairs
  // two are neighbours on M1, two on M3. Expected Cc = (2*4+2*8)/12.
  for (size_t i = 0; i < two.nets.size(); ++i) {
    const auto couplings = two.couplings(i);
    ASSERT_EQ(couplings.size(), 2);
    for (const auto& c : couplings) {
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
  EXPECT_DOUBLE_EQ(blocked.couplings(0).at(0).ff, 2);
  // Overflow cannot supply more neighbours than a full layer.
  p.add("c", 500, 500);
  p.global().apply(timed, ph::Parasitics::Stage::global_route);
  EXPECT_DOUBLE_EQ(capacitance(timed.nets[0]), 5);
}

// The pairs on a full edge grow with the square of its wires. The snapshot keeps the wires, and gives the pairs on request.
TEST(Rcx, FullEdgeKeepsItsWiresNotTheirPairs) {
  Parallel p;
  p.grid.layers = {
      {"M1", true, {100, 100}}
  };
  constexpr size_t kNets = 40;
  for (size_t i = 0; i < kNets; ++i) {
    p.add("n" + std::to_string(i), 500, 500, i % 2 == 1);
  }
  const auto snap = p.global();
  ASSERT_TRUE(snap.fallback.empty());
  ASSERT_EQ(snap.bundles.size(), 1U);
  EXPECT_EQ(snap.bundles[0].wires.size(), kNets);
  auto timed = p.rc;
  snap.apply(timed, ph::Parasitics::Stage::global_route);
  for (size_t i = 0; i < kNets; ++i) {
    EXPECT_TRUE(snap.nets[i].pairs.empty());
    std::vector<unsigned> ends(kNets);  // both ends of the wire to every other net, once each
    double total = 0;
    for (const auto& c : snap.couplings(i)) {
      ends.at(c.other_net) += c.node == 0 ? 1 : 2;
      total += c.ff;
    }
    for (size_t j = 0; j < kNets; ++j) {
      EXPECT_EQ(ends[j], i == j ? 0 : 3);
    }
    EXPECT_GT(total, 0);
    EXPECT_NEAR(capacitance(timed.nets[i]), capacitance(snap.nets[i].tree) + total, 1e-12);
  }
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
  EXPECT_TRUE(busy.couplings(0).empty());
  EXPECT_EQ(busy.nets[0].tree.edges, p.rc.nets[0].edges);
}

TEST(Rcx, NominalRulesPreserveLayerOrderAndFullOccupancyRc) {
  ph::Technology tech;
  tech.routing_layers = {"unused", "signal"};
  auto& metal = tech.layers["signal"];
  metal.direction = "VERTICAL";
  metal.pitch_x = .1;
  metal.pitch_y = .2;
  metal.width = .02;
  tech.layers["unused"] = metal;
  placement::Route_technology_rc rc;
  EXPECT_THROW(Rules::nominal(tech, rc), std::invalid_argument);
  rc.layers["signal"] = {123, .24};
  std::istringstream input(Rules::nominal(tech, rc));
  const auto rules = Rules::read(input, tech);
  ASSERT_EQ(rules.layers.size(), 1);
  const auto& layer = rules.layers.at("signal");
  EXPECT_EQ(layer.metal, 2);
  EXPECT_DOUBLE_EQ(layer.resistance, 123);
  ASSERT_EQ(layer.substrate.size(), 2);
  const auto& near = layer.substrate.front();
  EXPECT_DOUBLE_EQ(near.gap, .08);
  EXPECT_DOUBLE_EQ(near.mutual, .06);
  EXPECT_DOUBLE_EQ(2 * (near.mutual + near.ground), .24);
  EXPECT_DOUBLE_EQ(layer.substrate.back().gap, .18);
  EXPECT_DOUBLE_EQ(layer.substrate.back().mutual, 0);
  EXPECT_DOUBLE_EQ(layer.substrate.back().ground, near.ground);
}

TEST(Rcx, CalibratedSpacingAndShielding) {
  ph::Technology tech;
  tech.routing_layers = {"low", "high"};
  for (const auto& name : tech.routing_layers) {
    auto& l = tech.layers[name];
    l.width = .02;
    l.pitch_y = .1;
    l.direction = "HORIZONTAL";
  }
  std::istringstream input(R"(Extraction Rules for OpenRCX
DensityModel 0
Metal 1 RESOVER 0
DIST count 1 width 0.02
0 0 0 0.01
END DIST
Metal 1 OVER 0
DIST count 3 width 0.02
0.08 0.004 0.001 0
0.18 0.002 0.002 0
0.28 0 0.003 0
END DIST
Metal 1 DIAGUNDER 2
DIST count 2 width 0.02
0 0 0.001 0
0.08 0 0 0
END DIST
Metal 2 OVER 0
DIST count 1 width 0.02
0.08 0 0.001 0
END DIST
END DensityModel 0
)");
  const auto rules = Rules::read(input, tech);
  placement::Route_technology_rc model;
  rules.configure(model);
  EXPECT_DOUBLE_EQ(model.layers.at("low").r, 10);
  EXPECT_DOUBLE_EQ(Rules::sample(rules.layers.at("low").substrate, .13).mutual, 3);
  // Two one-micron wires two pitches apart. A third wire shields
  // the right half. The upper wire overlaps the left half.
  Snapshot out;
  out.nets.resize(4);
  for (auto& net : out.nets) {
    net.tree.nodes.resize(2);
  }
  std::vector<Metal> metal{
      {0,     {"low", true, 0, 0, 1000, 0, 1, 20}},
      {1,   {"low", true, 200, 0, 1000, 0, 1, 20}},
      {2, {"low", true, 100, 500, 1000, 0, 1, 20}},
      {3,     {"high", true, 0, 0, 500, 0, 1, 20}},
  };
  extract_metal(out, rules, metal, 1000);
  double pairs[4][4] = {};
  for (size_t i = 0; i < out.nets.size(); ++i) {
    for (const auto& cc : out.couplings(i)) {
      pairs[i][cc.other_net] += cc.ff;
    }
  }
  EXPECT_DOUBLE_EQ(pairs[0][1], 1);
  EXPECT_DOUBLE_EQ(pairs[0][2], 2);
  EXPECT_DOUBLE_EQ(pairs[1][2], 2);
  // The two wires alone share 2 fF/um, and half of it is new to each. The neighbor two pitches away leaves 5/6 of the ground open.
  EXPECT_DOUBLE_EQ(pairs[0][3], .5 * 5 / 6);
  EXPECT_DOUBLE_EQ(pairs[3][0], .5 * 5 / 6);
  EXPECT_DOUBLE_EQ(capacitance(out.nets[0].tree), 4.5);
  EXPECT_DOUBLE_EQ(capacitance(out.nets[2].tree), 1);
  // The distant segment attaches to the near end with 75% weight.
  double first = 0;
  for (const auto& cc : out.couplings(0)) {
    if (!cc.node && cc.other_net == 1) {
      first += cc.ff;
    }
  }
  EXPECT_DOUBLE_EQ(first, .75);
}

// Both nets list the same capacitors, on the nodes at the ends of their own wire. What the snapshot keeps is one record.
TEST(Rcx, APairOfWiresIsKeptOnce) {
  Rules rules;
  auto& layer = rules.layers["m"];
  layer.metal = 1;
  layer.width = .02;
  layer.substrate = {
      {.08, 4, 0},
      {.18, 0, 0}
  };
  Snapshot out;
  out.nets.resize(3);
  for (auto& net : out.nets) {
    net.tree.nodes.resize(6);
  }
  // Side by side from 250 to 1000: that is centered at 5/8 of the first wire and at 3/8 of the second.
  std::vector<Metal> metal{
      {0,     {"m", true, 0, 0, 1000, 0, 1, 20}},
      {2, {"m", true, 100, 250, 1250, 4, 5, 20}},
  };
  extract_metal(out, rules, metal, 1000);
  ASSERT_EQ(out.pairs.size(), 2U);  // each wire gives its half
  EXPECT_TRUE(out.nets[1].pairs.empty());
  const auto first = out.couplings(0), second = out.couplings(2);
  ASSERT_EQ(first.size(), 8U);
  ASSERT_EQ(second.size(), 8U);
  for (size_t k = 0; k < first.size(); ++k) {
    EXPECT_EQ(first[k].other_net, 2U);
    EXPECT_EQ(second[k].other_net, 0U);
    EXPECT_EQ(first[k].node, second[k].other_node);
    EXPECT_EQ(first[k].other_node, second[k].node);
    EXPECT_EQ(first[k].ff, second[k].ff);
    const double on_first = first[k].node == 0 ? .375 : .625, on_second = first[k].other_node == 4 ? .625 : .375;
    EXPECT_DOUBLE_EQ(first[k].ff, .75 * 4 / 2 * on_first * on_second);
  }
  // A charge at the very end of a wire has no part on the other end.
  Snapshot corner;
  corner.nets.resize(2);
  corner.add({
      {0,  1},
      {2,  3},
      {4,  5},
      {0, .5},
      8
  });
  ASSERT_EQ(corner.couplings(0).size(), 2U);
  for (const auto& c : corner.couplings(0)) {
    EXPECT_EQ(c.node, 2U);
    EXPECT_EQ(c.ff, 4);
  }
}

TEST(Rcx, ASnapshotThatIsDoneKeepsNamesAndReports) {
  Snapshot out;
  out.nets.resize(2);
  for (auto& net : out.nets) {
    net.name = "n" + std::to_string(&net - out.nets.data());
    net.tree.nodes.resize(6);
    net.tree.edges.resize(5);
    net.parallel.resize(1);
  }
  out.add({
      {0, 1},
      {2, 3},
      {4, 5},
      {0, 1},
      8
  });
  out.bundles.push_back({
      {{0, 0, 1, 1}, {1, 0, 1, 1}},
      2
  });
  out.nets[0].bundled = {
      {0, 0}
  };
  out.nets[1].bundled = {
      {0, 1}
  };
  out.fallback["unrouted"] = 1;
  out.failed.emplace_back("n1", "open");
  ASSERT_EQ(out.couplings(0).size(), 3U);
  auto debug = out;
  debug.nets[0].tree.nodes[0].capacitance_ff = 7;
  debug.drop_coupling();
  EXPECT_TRUE(debug.pairs.empty());
  EXPECT_TRUE(debug.bundles.empty());
  for (size_t i = 0; i < debug.nets.size(); ++i) {
    EXPECT_TRUE(debug.couplings(i).empty());
    EXPECT_EQ(debug.nets[i].tree.edges.size(), 5U);
    EXPECT_EQ(debug.nets[i].parallel.size(), 1U);
  }
  EXPECT_DOUBLE_EQ(debug.nets[0].tree.nodes[0].capacitance_ff, 7);
  out.drop_rc();
  EXPECT_EQ(out.pairs.capacity(), 0U);
  EXPECT_EQ(out.bundles.capacity(), 0U);
  ASSERT_EQ(out.nets.size(), 2U);
  for (const auto& net : out.nets) {
    EXPECT_EQ(net.tree.nodes.capacity() + net.tree.edges.capacity() + net.parallel.capacity(), 0U);
    EXPECT_EQ(net.pairs.capacity() + net.bundled.capacity(), 0U);
  }
  EXPECT_TRUE(out.couplings(0).empty());
  EXPECT_EQ(out.nets[1].name, "n1");
  EXPECT_EQ(out.fallback.at("unrouted"), 1U);
  ASSERT_EQ(out.failed.size(), 1U);
}

TEST(Rcx, ExpectedNearestTrack) {
  Parallel p;
  p.grid.layers = {
      {"M1", true, {3, 3}}
  };
  Rules rules;
  auto& l = rules.layers["M1"];
  l.pitch = .1;
  l.width = .02;
  l.substrate = {
      {.08, 4, 1},
      {.18, 2, 2},
      {.28, 0, 3}
  };
  p.model.rules = &rules;
  p.add("a", 500, 500);
  EXPECT_DOUBLE_EQ(capacitance(p.global().nets.at(0).tree), 6);
  p.add("b", 500, 500);
  auto two = p.global();
  // Of six ordered pairs four are one pitch apart and two are two pitches apart.
  EXPECT_NEAR(capacitance(two.nets[0].tree), 3 + 4. / 3, 1e-12);
  EXPECT_NEAR(two.couplings(0).at(0).ff, 5. / 3, 1e-12);
  p.add("c", 500, 500);
  auto full = p.global();
  EXPECT_NEAR(capacitance(full.nets[0].tree), 10. / 3, 1e-12);
  EXPECT_NEAR(full.couplings(0).at(0).ff, 4. / 3, 1e-12);
}

TEST(Rcx, CellAccessIsChargedOnceAtBothEnds) {
  Parallel p;
  Rules rules;
  auto& fit = rules.signal.emplace().fit;
  fit.k_via = 2;
  fit.via = 10;
  fit.c = .25;
  fit.access_tracks = 4;
  p.model.rules = &rules;
  rules.calibrate(p.model.wire);
  EXPECT_EQ(p.model.wire.horizontal_c, .25);
  p.fp.nets.push_back({
      "n", {{"u", "Y"}, {"v", "A"}}
  });
  p.pins["u:Y"] = {100, 500};
  p.pins["v:A"] = {900, 500};
  p.rc.nets.push_back(placement::steiner_rc("u:Y",
                                            {
                                                {"u:Y", {100, 500}},
                                                {"v:A", {900, 500}}
  },
                                            p.model.wire, p.fp.dbu));
  const auto estimate = p.rc.nets.front();
  auto snap = p.placement_rc();
  ASSERT_EQ(snap.nets.size(), 1U);
  const auto& t = snap.nets.front().tree;
  EXPECT_EQ(estimate.edges, t.edges);  // the steps of the placement time the same vias
  EXPECT_DOUBLE_EQ(capacitance(estimate), .25 * .8 + 1);
  ASSERT_EQ(t.edges.size(), 3U);
  EXPECT_DOUBLE_EQ(t.edges[0].resistance_ohm, 10 + 1e-9);
  EXPECT_DOUBLE_EQ(t.edges[1].resistance_ohm, 10 + 1e-9);
  EXPECT_DOUBLE_EQ(t.edges[2].resistance_ohm, .8);
  EXPECT_DOUBLE_EQ(capacitance(t), 2 * .8 + 1);
  snap.apply(p.rc, ph::Parasitics::Stage::placement);
  const auto next = p.global();
  EXPECT_EQ(next.nets[0].tree.edges, t.edges);
  EXPECT_EQ(next.nets[0].tree.nodes, t.nodes);
}

TEST(Rcx, ShortGuideUsesPinSpanAndKeepsSymmetricCoupling) {
  Parallel p;
  p.add("a", 900, 500);
  p.add("b", 500, 500);
  p.fp.terminals[1].x = 1100;
  p.rc.nets[0].wire_length_um = .2;
  Rules rules;
  rules.signal.emplace();
  p.model.rules = &rules;
  const auto snap = p.global();
  const auto& a = snap.nets[0];
  const auto& b = snap.nets[1];
  const double span = .2 + (1.8 - .2) * .2 / 4.2;
  EXPECT_NEAR(a.tree.wire_length_um, span, 1e-12);
  EXPECT_DOUBLE_EQ(b.tree.wire_length_um, 1);
  const auto to_b = snap.couplings(0), to_a = snap.couplings(1);
  ASSERT_EQ(to_b.size(), 2U);
  ASSERT_EQ(to_a.size(), 2U);
  EXPECT_GT(to_b[0].ff, 0);
  EXPECT_DOUBLE_EQ(to_b[0].ff, to_a[0].ff);
  EXPECT_NEAR(capacitance(b.tree) + 2 * to_a[0].ff, 4, 1e-12);
}

TEST(Rcx, CrossingThatChangesOnlyGroundCapacitanceIdentifiesTheEditedNet) {
  Rules rules;
  for (int i = 1; i <= 2; ++i) {
    auto& layer = rules.layers[i == 1 ? "bottom" : "top"];
    layer.metal = i;
    layer.width = .02;
    layer.substrate = {
        {.08, 0, 1}
    };
  }
  rules.layers["bottom"].contexts[{
      0, 2
  }] = {{.08, 0, 3}};
  const auto extract_loop = [&](int cross) {
    Snapshot out;
    for (const auto* name : {"loop", "crossing", "far"}) {
      auto& net = out.nets.emplace_back();
      net.name = name;
      net.tree.driver = Pin_label(std::string(name) + ":Y");
      net.tree.nodes.resize(2);
      net.tree.edges.push_back({0, 1, 1});
    }
    out.nets[0].parallel.push_back({0, 1, 2});
    std::vector<Metal> wires{
        {0,     {"bottom", true, 0, 0, 1000, 0, 1, 20}},
        {1, {"top", false, cross, -200, 200, 0, 1, 20}},
        {2,  {"top", false, 3000, -200, 200, 0, 1, 20}},
    };
    extract_metal(out, rules, wires, 1000);
    return out;
  };
  const auto bare = extract_loop(2000);
  const auto crossed = extract_loop(500);
  ASSERT_TRUE(crossed.couplings(0).empty());
  ASSERT_NE(capacitance(bare.nets[0].tree), capacitance(crossed.nets[0].tree));
  ph::Parasitics timed;
  for (const auto& net : bare.nets) {
    timed.nets.push_back(net.tree);
  }
  const auto stage = ph::Parasitics::Stage::detailed_route;
  ASSERT_FALSE(bare.apply(timed, stage));
  std::set<std::string> conflicts;
  const std::set<std::string> expected{"loop", "crossing"};
  EXPECT_FALSE(crossed.apply(timed, stage, &bare, &conflicts));
  EXPECT_EQ(conflicts, expected);
  EXPECT_FALSE(bare.apply(timed, stage, &crossed, &conflicts));
  EXPECT_EQ(conflicts, expected);
  EXPECT_TRUE(bare.apply(timed, stage, &bare, &conflicts));
  EXPECT_TRUE(conflicts.empty());
}

TEST(Rcx, CrossingOverACouplingPartnerCanChangeALoopWithoutCrossingIt) {
  Rules rules;
  rules.layers["low"] = {.metal = 1, .width = .02, .substrate = {{.08, 0, 1}}, .diagonal = {{3, {{0, 4, 0}, {.2, 0, 0}}}}};
  rules.layers["mid"] = {.metal = 2, .width = .02, .substrate = {{.08, 0, 1}}};
  rules.layers["high"] = {.metal = 3, .width = .02, .substrate = {{.08, 0, 1}}};
  const auto frame = [&](int cross) {
    Snapshot out;
    for (const auto* name : {"loop", "peer", "shield", "far"}) {
      auto& net = out.nets.emplace_back();
      net.name = name;
      net.tree.driver = Pin_label(std::string(name) + ":Y");
      net.tree.nodes.resize(2);
      net.tree.edges.push_back({0, 1, 1});
    }
    out.nets[0].parallel.push_back({0, 1, 2});
    // Only the low conductor is under the shield. It computes the
    // diagonal coupling that also charges the loop on the high layer.
    std::vector<Metal> metal{
        {0,   {"high", true, 120, 0, 1000, 0, 1, 20}},
        {1,      {"low", true, 0, 0, 1000, 0, 1, 20}},
        {2, {"mid", false, cross, -40, 40, 0, 1, 20}},
        {3,  {"mid", false, 3000, -40, 40, 0, 1, 20}},
    };
    extract_metal(out, rules, metal, 1000);
    return out;
  };
  const auto before = frame(2000);
  const auto after = frame(500);
  ASSERT_EQ(before.nets[0].tree, after.nets[0].tree);
  ph::Parasitics timed;
  for (const auto& net : before.nets) {
    timed.nets.push_back(net.tree);
  }
  const auto stage = ph::Parasitics::Stage::detailed_route;
  ASSERT_FALSE(before.apply(timed, stage));
  std::set<std::string> conflicts;
  const std::set<std::string> expected{"loop", "peer", "shield"};
  EXPECT_FALSE(after.apply(timed, stage, &before, &conflicts));
  EXPECT_EQ(conflicts, expected);
  EXPECT_FALSE(before.apply(timed, stage, &after, &conflicts));
  EXPECT_EQ(conflicts, expected);
}

TEST(Rcx, ReflectedDiagonalAndCrossing) {
  Rules rules;
  for (int i = 1; i <= 2; ++i) {
    auto& layer = rules.layers[i == 1 ? "bottom" : "top"];
    layer.metal = i;
    layer.width = .02;
    layer.substrate = {
        {.08, 0, 1}
    };
  }
  rules.layers["bottom"].diagonal[2] = {
      {.08, 2, 0}
  };
  rules.layers["bottom"].contexts[{
      0, 2
  }] = {{.08, 0, 3}};
  std::vector<Metal> metal{
      {0,   {"bottom", true, 0, 0, 1000, 0, 1, 20}},
      {1,   {"top", true, -100, 0, 1000, 0, 1, 20}},
      {2,    {"top", true, 100, 0, 1000, 0, 1, 20}},
      {3, {"top", false, 500, -200, 200, 0, 1, 20}},
  };
  for (int step = 0; step < 2; ++step) {
    Snapshot out;
    out.nets.resize(4);
    for (auto& net : out.nets) {
      net.tree.nodes.resize(2);
    }
    extract_metal(out, rules, metal, 1000);
    double cc[4] = {};
    for (const auto& cap : out.couplings(0)) {
      cc[cap.other_net] += cap.ff;
    }
    EXPECT_DOUBLE_EQ(cc[1], 1);
    EXPECT_DOUBLE_EQ(cc[2], 1);
    EXPECT_DOUBLE_EQ(cc[3], 0);
    EXPECT_NEAR(capacitance(out.nets[0].tree), .9 * 2 + .1 * 6, 1e-12);  // the crossing counts for one pitch
    std::swap(metal[1].span.cross, metal[2].span.cross);
  }
}

namespace {
// The extraction of a few wires, one piece per wire.
Snapshot extract(const Rules& rules, std::vector<Metal> metal) {
  Snapshot out;
  for (const auto& wire : metal) {
    out.nets.resize(wire.net == Metal::supply ? out.nets.size() : std::max(out.nets.size(), wire.net + 1));
  }
  for (auto& net : out.nets) {
    net.tree.nodes.resize(2);
  }
  extract_metal(out, rules, metal, 1000);
  return out;
}
double coupling(const Snapshot& out, size_t net, size_t other) {
  double total = 0;
  for (const auto& c : out.couplings(net)) {
    total += c.other_net == other ? c.ff : 0;
  }
  return total;
}
}  // namespace

// The tables with metal above a wire were made under a whole grid at the routing pitch, which can be more than the smallest one.
TEST(Rcx, CrossingWiresAddUpToTheCalibratedGrid) {
  Rules rules;
  rules.layers["bottom"] = {.metal = 1, .width = .02, .substrate = {{.08, 0, 1}}, .contexts = {{{0, 2}, {{.08, 0, 3}}}}};
  rules.layers["top"] = {.metal = 2, .width = .02, .substrate = {{.08, 0, 0}}};
  const auto ground = [&](int step, size_t net = 1) {
    std::vector<Metal> metal{
        {0, {"bottom", true, 0, 0, 1000, 0, 1, 20}}
    };
    for (int x = step / 2; x < 1000; x += step) {
      metal.push_back({
          net, {"top", false, x, -200, 200, 0, 1, 20}
      });
    }
    return capacitance(extract(rules, metal).nets[0].tree);
  };
  EXPECT_NEAR(ground(100), 6, 1e-12);
  EXPECT_NEAR(ground(200), (6. + 2.) / 2, 1e-12);
  EXPECT_NEAR(ground(200, Metal::supply), (6. + 2.) / 2, 1e-12);
  EXPECT_NEAR(ground(200, 0), (6. + 2.) / 2, 1e-12);  // the own net is metal above as well
  rules.layers["top"].pitch = .1;
  EXPECT_NEAR(ground(100), 6, 1e-12);
  rules.layers["top"].pitch = .16;
  EXPECT_NEAR(ground(200), .8 * 6 + .2 * 2, 1e-12);
}

// A strap counts as a whole layer as far as it is over the middle of the wire. A wire of a usual width never does.
TEST(Rcx, AWideStrapIsALayerUpToItsEdge) {
  Rules rules;
  rules.layers["low"] = {.metal = 1, .width = .02, .pitch = .1, .substrate = {{.08, 0, 1}}, .contexts = {{{0, 3}, {{.08, 0, 3}}}}};
  rules.layers["high"] = {.metal = 3, .width = .02, .pitch = .1, .substrate = {{.08, 0, 1}}};
  const auto ground = [&](int width, int off) {
    return capacitance(extract(rules,
                               {
                                   {            0,               {"low", true, 0, 0, 1000, 0, 1, 20}},
                                   {Metal::supply, {"high", true, off, 0, 1000, 0, 0, double(width)}}
    })
                           .nets[0]
                           .tree);
  };
  for (const int off : {-100, -90, 0, 90, 100}) {
    EXPECT_NEAR(ground(200, off), 6, 1e-12) << off;
  }
  EXPECT_NEAR(ground(200, 102), 2, 1e-12);
  EXPECT_NEAR(ground(100, 0), 2, 1e-12);
}

// A wider wire has a larger area but the same side walls.
TEST(Rcx, ExtraWidthAddsAreaOnly) {
  Rules rules;
  rules.layers["low"] = {
      .metal = 1, .width = .02, .substrate = {{.08, 4, 1}, {.28, 0, 3}}
  };
  std::vector<Metal> metal{
      {0,     {"low", true, 0, 0, 1000, 0, 1, 40}},
      {1, {"low", true, 110, 500, 1000, 0, 1, 20}}
  };
  Snapshot out;
  out.nets.resize(2);
  for (auto& net : out.nets) {
    net.tree.nodes.resize(2);
  }
  extract_metal(out, rules, metal, 1000);
  EXPECT_NEAR(capacitance(out.nets[0].tree), .5 * (3 + 3 + 1) + .5 * (3 + 1 + 1), 1e-12);
  EXPECT_NEAR(capacitance(out.nets[1].tree), .5 * (3 + 1), 1e-12);
  // A table may have the side walls in the first ground value too. The area is no more than the ground of a wire alone.
  rules.layers["low"].substrate = {
      {.08, 0, 5},
      {.28, 0, 1}
  };
  const auto alone = [&](double width) {
    return capacitance(extract(rules,
                               {
                                   {0, {"low", true, 0, 0, 1000, 0, 1, width}}
    })
                           .nets[0]
                           .tree);
  };
  EXPECT_NEAR(alone(20), 2, 1e-12);
  EXPECT_NEAR(alone(60), 4, 1e-12);
  EXPECT_NEAR(alone(10), 1.5, 1e-12);
}

// Neighbors on the own layer can only screen what a wire shares with one above, and nothing beyond the last distance of a table
// counts, however wide some other wire of that layer is.
TEST(Rcx, APairOnTwoLayersDependsOnlyOnWhatIsNear) {
  Rules rules;
  rules.layers["low"] = {
      .metal = 1, .width = .02, .substrate = {                {.08, 0, 1.5},      {.28, 0, 1}},
              .diagonal = {{2, {{0, 2, 0}, {.08, 1, 0}}}, {3, {{0, 4, 0}}}}
  };
  rules.layers["mid"] = {.metal = 2, .width = .02, .substrate = {{.08, 0, 1}}};
  rules.layers["high"] = {.metal = 3, .width = .02, .substrate = {{.08, 0, 1}}};
  std::vector<Metal> metal{
      {0,  {"low", true, 0, 0, 1000, 0, 1, 20}},
      {1, {"high", true, 0, 0, 1000, 0, 1, 20}}
  };
  EXPECT_NEAR(coupling(extract(rules, metal), 0, 1), 4, 1e-12);
  metal.push_back({
      2, {"low", true, 100, 0, 1000, 0, 1, 20}
  });
  EXPECT_NEAR(coupling(extract(rules, metal), 0, 1), 4, 1e-12);  // more ground beside a neighbor does not add to the pair
  metal.back() = {
      2, {"mid", true, 130, 0, 1000, 0, 1, 20}
  };
  for (const double width : {20., 400.}) {
    // Wide or not, a wire far away on the middle layer changes nothing.
    metal.push_back({
        3, {"mid", true, 5000, 0, 1000, 0, 1, width}
    });
    const auto out = extract(rules, metal);
    EXPECT_NEAR(coupling(out, 0, 1), 4, 1e-12) << width;
    EXPECT_EQ(coupling(out, 0, 2), 0) << width;
    metal.pop_back();
  }
  // Metal across them on the layer between the two hides one from the other. Above both it does not.
  rules.layers["top"] = {.metal = 4, .width = .02, .substrate = {{.08, 0, 1}}};
  metal.back() = {
      2, {"mid", false, 250, -200, 200, 0, 1, 420}
  };
  EXPECT_NEAR(coupling(extract(rules, metal), 0, 1), 2, 1e-12);
  metal.back().span.layer = "top";
  EXPECT_NEAR(coupling(extract(rules, metal), 0, 1), 4, 1e-12);
}

// A signal shares as much with a supply wire below it as with one above it. The metal of the supply can be drawn in pieces
// that overlap.
TEST(Rcx, SupplyWiresAboveAndBelowAddTheSame) {
  Rules rules;
  rules.layers["low"] = {.metal = 1, .width = .02, .substrate = {{.08, 0, 1}}, .diagonal = {{3, {{0, 4, 0}, {.2, 0, 0}}}}};
  rules.layers["mid"] = {.metal = 2, .width = .02, .substrate = {{.08, 0, 1}}};
  rules.layers["high"] = {.metal = 3, .width = .02, .substrate = {{.08, 0, 1}}};
  for (const auto& [signal, supply] : {
           std::pair{ "low", "high"},
           {"high",  "low"}
  }) {
    const auto ground = [&](int64_t off, std::vector<Metal> metal = {}) {
      metal.push_back({
          0, {signal, true, 0, 0, 1000, 0, 1, 20}
      });
      metal.push_back({
          Metal::supply, {supply, true, off, 0, 1000, 0, 0, 20}
      });
      const auto out = extract(rules, metal);
      EXPECT_TRUE(out.couplings(0).empty());
      return capacitance(out.nets[0].tree);
    };
    EXPECT_NEAR(ground(0), 2 + 4, 1e-12) << signal;
    EXPECT_NEAR(ground(120), 2 + 2, 1e-12) << signal;
    EXPECT_NEAR(ground(400), 2, 1e-12) << signal;
    EXPECT_NEAR(ground(0,
                       {
                           {Metal::supply, {supply, true, 0, 0, 1000, 0, 0, 20}}
    }),
                2 + 4, 1e-12)
        << signal;
    // Metal between the two hides one from the other.
    EXPECT_NEAR(ground(0,
                       {
                           {Metal::supply, {"mid", false, 250, -200, 200, 0, 0, 420}}
    }),
                2 + .5 * 4, 1e-12)
        << signal;
  }
}

// Neither of two wires over a wide one is closer than the other, wherever their middles are.
TEST(Rcx, WiresOverAWideOneShareItsPairEvenly) {
  Rules rules;
  rules.layers["low"] = {.metal = 1, .width = .02, .substrate = {{.08, 0, 1}}, .diagonal = {{2, {{0, 2, 0}, {.08, 1, 0}}}}};
  rules.layers["high"] = {.metal = 2, .width = .02, .substrate = {{.08, 0, 1}}};
  const auto out
      = extract(rules, {
                           {0,    {"low", true, 0, 0, 1000, 0, 1, 80}},
                           {1, {"high", true, -40, 0, 1000, 0, 1, 20}},
                           {2,  {"high", true, 10, 0, 1000, 0, 1, 20}}
  });
  EXPECT_NEAR(coupling(out, 0, 1), 1, 1e-12);
  EXPECT_NEAR(coupling(out, 0, 2), 1, 1e-12);
}

// Wires of one line can overlap, as straps and their patches do. A long one is found wherever shorter ones start after it.
TEST(Rcx, ALongWireIsFoundBehindShorterOnesOnItsLine) {
  Rules rules;
  rules.layers["low"] = {
      .metal = 1, .width = .02, .substrate = {{.08, 4, 1}, {.28, 0, 3}}
  };
  std::vector<Metal> metal{
      {            0, {"low", true, 0, 500, 1000, 0, 1, 20}},
      {Metal::supply, {"low", true, 100, 0, 1000, 0, 0, 20}}
  };
  for (int x = 100; x < 400; x += 100) {
    metal.push_back({
        Metal::supply, {"low", true, 100, x, x + 10, 0, 0, 20}
    });
  }
  EXPECT_NEAR(capacitance(extract(rules, metal).nets[0].tree), .5 * (1 + 4 + 3), 1e-12);
}

// A wire that covers the whole side hides what is behind it, but not a wide wire whose edge is closer.
TEST(Rcx, WideWireBehindANeighborCanBeCloser) {
  Rules rules;
  rules.layers["low"] = {
      .metal = 1, .width = .02, .substrate = {{.07, 6, 1}, {.08, 4, 1}, {.28, 1, 2}, {.48, 0, 3}}
  };
  std::vector<Metal> metal{
      {0,   {"low", true, 0, 0, 1000, 0, 1, 20}},
      {1, {"low", true, 100, 0, 1000, 0, 1, 20}},
      {1, {"low", true, 160, 0, 500, 0, 1, 160}},
      {2, {"low", true, 200, 0, 1000, 0, 1, 20}}
  };
  Snapshot out;
  out.nets.resize(3);
  for (auto& net : out.nets) {
    net.tree.nodes.resize(2);
  }
  extract_metal(out, rules, metal, 1000);
  double pair = 0;
  for (const auto& c : out.couplings(0)) {
    EXPECT_EQ(c.other_net, 1U);
    pair += c.ff;
  }
  // The victim sees the wide piece at .07 um over half its length and the wire at .08 um over the rest. From the other side
  // the wire sees the victim all along, and hides it from the wide piece.
  EXPECT_NEAR(pair, .5 * (.5 * 6 + .5 * 4) + .5 * 4, 1e-12);
}

TEST(Rcx, PowerWiresAreNeighborsAndLayers) {
  ph::Technology tech;
  tech.routing_layers = {"M1", "M2", "M3"};
  for (const auto& name : tech.routing_layers) {
    tech.layers[name].width = .02;
  }
  ph::Floorplan fp;
  fp.nets.push_back({
      "a", {{"PIN", "a"}, {"PIN", "y"}},
       {{"ROUTED", {{"M1", {}, {}, {ph::Route_point{100, 100, 0}, ph::Route_point{1100, 100, 0}}}}}}
  });
  for (const auto& [name, x] : {
           std::pair{"a",  100},
           {"y", 1100}
  }) {
    fp.terminals.push_back({name, "a", x == 100 ? "INPUT" : "OUTPUT", x, 100, ph::Orientation::N, ph::Status::PLACED, {{"M1", {-10, -10, 10, 10}}}});
  }
  ph::Parasitics rc;
  rc.nets.push_back({
      "a", {{"a", 0}, {"y", 0}},
       {{0, 1, 0}}
  });
  Rules rules;
  rules.layers["M1"] = {
      .metal = 1,
      .width = .02,
      .resistance = 5,
      .substrate = {                         {.08, 4, 1},                            {.28, 0, 3}},
      .contexts = {{{0, 2}, {{.08, 2, 2}, {.28, 0, 5}}}, {{0, 3}, {{.08, 3, 1.5}, {.28, 0, 4}}}}
  };
  rules.layers["M2"] = {.metal = 2, .width = .02, .substrate = {{.08, 0, 1}}};
  rules.layers["M3"] = {.metal = 3, .width = .02, .substrate = {{.08, 0, 1}}};
  std::vector<ph::Route_path> supply;
  const auto extract = [&] {
    fp.special_nets = {
        {"VSS", {}, {{"ROUTED", supply}}}
    };
    const auto out = detailed_route(fp, tech, rc, {}, {}, &rules);
    EXPECT_TRUE(out.fallback.empty());
    EXPECT_TRUE(out.couplings(0).empty());
    return capacitance(out.nets.at(0).tree);
  };
  EXPECT_NEAR(extract(), 3 + 3, 1e-12);
  // A rail one pitch away. The supply does not switch, so what the two share is all ground of the signal.
  supply.push_back({
      "M1", 20, {},
        {ph::Route_point{100, 0, {}}, ph::Route_point{1100, 0, {}}}
  });
  EXPECT_NEAR(extract(), 3 + 1 + 4, 1e-12);
  // A strap across it stands for its width and half a space on both sides, .28 um of M2. A strap along it, wide enough to cover
  // it, is metal above as well. The nearest metal counts where both do.
  supply.push_back({
      "M2", 200, {},
        {ph::Route_point{600, 0, {}}, ph::Route_point{600, 1000, {}}}
  });
  supply.push_back({
      "M3", 400, {},
        {ph::Route_point{100, 100, {}}, ph::Route_point{600, 100, {}}}
  });
  EXPECT_NEAR(extract(), .36 * (3 + 1 + 4) + .28 * (5 + 2 + 2) + .36 * (4 + 1.5 + 3), 1e-12);
}

TEST(Rcx, BadExtractionDeck) {
  ph::Technology tech;
  tech.routing_layers = {"M1"};
  tech.layers["M1"].width = .02;
  for (const auto* rows : {"0 0 0 1\n", "0 -1 0 1\n1 0 0 1\n", "1 0 0 1\n1 0 0 1\n"}) {
    std::istringstream input(std::string("Extraction Rules for OpenRCX\nMetal 1 OVER 0\nDIST count 2 width 0.02\n") + rows + "END DIST\n");
    EXPECT_THROW(Rules::read(input, tech), std::invalid_argument);
  }
}

TEST(Rcx, DetailedExtractionPreservesCouplingsAndFallbackOrderAcrossWorkers) {
  ph::Technology tech;
  tech.routing_layers = {"M1"};
  tech.layers["M1"].width = .02;
  tech.layers["M1"].pitch_y = .1;
  Rules rules;
  rules.layers["M1"] = {
      .metal = 1, .width = .02, .resistance = 5, .substrate = {{.08, 4, 1}, {.28, 0, 3}}
  };
  ph::Floorplan fp;
  ph::Parasitics rc;
  Access access;
  // Overlapping lines in adjacent ranges share capacitors. The last
  // range is partial and several nets retain the original tree.
  for (int i = 0; i < 1061; ++i) {
    const auto a = "in" + std::to_string(i), b = "out" + std::to_string(i);
    const int y = 100 * (i + 1);
    fp.nets.push_back({
        a, {{"PIN", a}, {"PIN", b}},
         {{"ROUTED", {{"M1", {}, {}, {ph::Route_point{100, y, 0}, ph::Route_point{1100, y, 0}}}}}}
    });
    if (i % 157 == 0) {
      fp.nets.back().wires.clear();
    }
    for (const auto& pin : {a, b}) {
      const int x = pin == a ? 100 : 1100;
      fp.terminals.push_back({pin, a, pin == a ? "INPUT" : "OUTPUT", x, y, ph::Orientation::N, ph::Status::PLACED, {{"M1", {-10, -10, 10, 10}}}});
      access[a].push_back({pin, "M1", x, y});
    }
    rc.nets.push_back({
        a, {{a, 0}, {b, 0}},
         {{0, 1, 0}}
    });
  }
  const auto serial = detailed_route(fp, tech, rc, {}, access, &rules);
  const auto parallel = detailed_route(fp, tech, rc, {}, access, &rules, 4);
  ASSERT_GT(serial.pairs.size(), 1000u);
  ASSERT_EQ(serial.fallback.at("unrouted"), 7u);
  EXPECT_EQ(serial.failed, parallel.failed);
  EXPECT_EQ(serial.fallback, parallel.fallback);
  std::ostringstream a, b;
  write_spef(a, "chip", serial);
  write_spef(b, "chip", parallel);
  EXPECT_EQ(a.str(), b.str());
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
    for (const auto& c : result.couplings(i)) {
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
  auto loop_rc = rc;
  const auto routed = ph::Parasitics::Stage::detailed_route;
  ASSERT_FALSE(partial.apply(loop_rc, routed));
  const auto trial_ok = [&](const Snapshot& trial) {
    auto copy = loop_rc;
    const bool ok = trial.apply(copy, routed, &partial);
    EXPECT_TRUE(copy.approximate);
    return ok;
  };
  EXPECT_TRUE(trial_ok(partial));
  auto trial = partial;
  trial.nets.front().tree.edges.front().resistance_ohm += 1;
  EXPECT_TRUE(trial_ok(trial));
  trial.nets.back().parallel.front().resistance_ohm += 1;
  EXPECT_FALSE(trial_ok(trial));
  trial = partial;
  trial.nets.front().parallel.push_back({0, 1, 5});
  EXPECT_FALSE(trial_ok(trial));
  trial = partial;
  trial.add({
      {2, 0},
      {0, 0},
      {1, 1},
      {0, 0},
      1
  });
  EXPECT_FALSE(trial_ok(trial));
  std::set<std::string> conflicts;
  auto added = loop_rc;
  EXPECT_FALSE(trial.apply(added, routed, &partial, &conflicts));
  const std::set<std::string> affected{trial.nets.front().name, trial.nets.back().name};
  EXPECT_EQ(conflicts, affected);
  // On removal the partner has to be looked up in the prior snapshot.
  auto uncoupled = partial;
  std::swap(uncoupled.nets[0], uncoupled.nets[1]);
  for (auto& pair : uncoupled.pairs) {
    for (auto& net : pair.net) {
      if (net < 2) {
        net = 1 - net;
      }
    }
  }
  EXPECT_FALSE(uncoupled.apply(added, routed, &trial, &conflicts));
  EXPECT_EQ(conflicts, affected);
  EXPECT_TRUE(partial.apply(added, routed, &partial, &conflicts));
  EXPECT_TRUE(conflicts.empty());
  trial = partial;
  trial.failed.emplace_back(trial.nets[1].name, "missing pin");
  EXPECT_FALSE(trial.apply(added, routed, &partial, &conflicts));
  EXPECT_EQ(conflicts, (std::set<std::string>{trial.nets[1].name}));
  trial = partial;
  trial.fallback["unrouted"] = 1;
  EXPECT_FALSE(trial_ok(trial));
  trial = partial;
  trial.nets.erase(trial.nets.begin());
  EXPECT_FALSE(trial_ok(trial));
  result.apply(rc, ph::Parasitics::Stage::detailed_route);
  const auto replay = ph::deserialize_parasitics_exact(ph::serialize_parasitics(rc));
  EXPECT_EQ(replay.stage, ph::Parasitics::Stage::detailed_route);
  EXPECT_FALSE(replay.approximate);
  EXPECT_EQ(placement::late::analyze_rc_tree(replay.nets[0], 0).total_cap_ff[0], 4);
  EXPECT_EQ(placement::late::analyze_rc_tree(replay.nets[2], 0).total_cap_ff[0], 2);
}
}  // namespace livehd::rcx
