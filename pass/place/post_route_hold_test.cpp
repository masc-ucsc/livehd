// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "post_route_hold.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <limits>
#include <stdexcept>

#include "node_util.hpp"
#include "repair_internal.hpp"

namespace livehd::placement {
namespace {
constexpr double kInf = std::numeric_limits<double>::infinity();

// One delay cell of 10 ps and 1 um2, and a slower, larger one of 25 ps and 3 um2.
const std::vector<Delay_cell> kCells{
    {"BUF_SMALL", 10, 1},
    { "BUF_SLOW", 25, 3}
};

TEST(PostRouteHold, DeferOnlyPathsAtArtificialContacts) {
  const std::set<std::string_view> contacts{"west", "east"};
  const std::vector<std::string> crossing{"launch:Q", "west"};
  const std::vector<std::string> local{"launch:Q", "chip_input"};
  EXPECT_TRUE(hold_crosses_chunk(contacts, "capture:D", crossing));
  EXPECT_TRUE(hold_crosses_chunk(contacts, "east", local));
  EXPECT_TRUE(hold_crosses_chunk(contacts, "east", {}));
  EXPECT_FALSE(hold_crosses_chunk(contacts, "capture:D", local));
  EXPECT_FALSE(hold_crosses_chunk(contacts, "chip_output", local));
  EXPECT_FALSE(hold_crosses_chunk({}, "east", crossing));
}

TEST(PostRouteHold, BusBitRepairsComposeAndUndoOnTheSameSink) {
  hhds::GraphLibrary library;
  auto io = library.create_io("hold_bus");
  io->add_input("data", 0);
  io->set_bits("data", 8);
  io->add_input("delayed", 1);
  io->add_output("out", 0);
  io->set_bits("out", 8);
  auto graph = io->create_graph();
  auto data = graph->get_input_pin("data");
  auto delayed = graph->get_input_pin("delayed");
  auto out = graph->get_output_pin("out");
  out.connect_driver(data);
  EXPECT_FALSE(detail::physical_pin(*graph, "out", {}, false).indexed);
  std::vector<detail::Physical_rewire> edits;
  auto previous = data;
  for (int bit : {0, 7}) {
    auto sink = detail::physical_pin(*graph, std::format("out[{}]", bit), {}, false);
    ASSERT_TRUE(sink.indexed);
    ASSERT_EQ(sink.width, 8u);
    edits.push_back(detail::connect_bit(*graph, sink, delayed));
    const auto& mask = edits.back().mask;
    EXPECT_EQ(graph_util::bit_range(mask), std::make_pair(bit, bit + 1));
    EXPECT_EQ(graph_util::get_driver_of_sink_name(mask, "a"), previous);
    EXPECT_EQ(graph_util::get_driver_of_sink_name(mask, "value"), delayed);
    previous = out.get_driver_pin();
    EXPECT_EQ(graph_util::bits_of(previous), 8);
  }
  detail::undo_bit_connections(edits);
  EXPECT_EQ(out.get_driver_pin(), data);
  for (auto node : graph->body().nodes()) {
    EXPECT_NE(graph_util::type_op_of(node), Ntype_op::Set_mask);
  }
}

// Two delay cells in a routed frame, h0 on net n0 (d0 -> s0) and h1 on net n1 (d1 -> s1). The metal of m0 lay where h0 stands
// and that of `both` where the two of them stand, so these nets moved too. One layer, wires 20 wide and at least 20 apart.
struct Hold_trial_frame {
  physical::Technology tech;
  physical::Floorplan before;
  Hold_trial trial;

  static physical::Wire wire(int64_t y, int64_t xl, int64_t xh) {
    return {"ROUTED", {{"M1", {}, {}, {physical::Route_point{xl, y, {}}, physical::Route_point{xh, y, {}}}}}};
  }
  static physical::Net& net(physical::Floorplan& fp, const std::string& name) {
    const auto it = std::ranges::find(fp.nets, Name(name), &physical::Net::name);
    if (it == fp.nets.end()) {
      throw std::logic_error("no net " + name);
    }
    return *it;
  }
  physical::Net& routed(const std::string& name) { return net(trial.floorplan, name); }
  std::set<std::string> back_out(const std::set<std::string>& failed) { return back_out_hold_fixes(tech, before, trial, failed); }
  Hold_trial_frame() {
    tech.routing_layers = {"M1"};
    auto& m1 = tech.layers["M1"];
    m1.width = .02;
    m1.pitch_x = m1.pitch_y = .04;
    m1.direction = "HORIZONTAL";
    m1.rules.spacing.push_back({.02});
    auto& cell = tech.macros["cell"];
    cell.width = cell.height = .2;
    before.dbu = 1000;
    before.die = {0, 0, 10000, 10000};
    const auto place = [](int64_t x, int64_t y) {
      Ann_place at(x, y, 200, 200);
      at.status = physical::Status::PLACED;
      return at;
    };
    for (const int i : {0, 1}) {
      const auto n = std::to_string(i);
      before.components.push_back({"d" + n, "cell", place(0, 1000 * i)});
      before.components.push_back({"s" + n, "cell", place(5000, 1000 * i)});
      before.nets.push_back({
          "n" + n, {{"d" + n, "Y"}, {"s" + n, "A"}},
             {wire(1000 * i, 0, 5000)}
      });
    }
    before.nets.push_back({
        "m0", {{"d0", "X"}, {"s1", "B"}},
         {wire(3000, 0, 5000)}
    });
    before.nets.push_back({
        "both", {{"d1", "X"}, {"s0", "B"}},
         {wire(4000, 0, 5000)}
    });
    auto& fp = trial.floorplan = before;
    trial.fixes.resize(2);
    for (const int i : {0, 1}) {
      const auto n = std::to_string(i);
      const Hold_delay e{
          {"h" + n, "cell", place(2000, 1000 * i)},
          "A", "Y", "n" + n, "h" + n + "_net", size_t(i), {{"s" + n, "A"}},
          .04
      };
      insert_hold_delay(fp, e);
      routed("n" + n).wires = {wire(1000 * i, 0, 2000)};
      routed("h" + n + "_net").wires = {wire(1000 * i, 2000, 5000)};
      trial.fixes[size_t(i)] = {
          {e},
          {"n" + n, "h" + n + "_net", "both"},
          {},
          true
      };
    }
    trial.fixes[0].nets.insert("m0");
    routed("m0").wires = {wire(3500, 0, 5000)};
    routed("both").wires = {wire(4500, 0, 5000)};
    trial.moved = {"n0", "h0_net", "n1", "h1_net", "m0", "both"};
  }
};

TEST(PostRouteHold, OnlyWhatFailedGoesBack) {
  Hold_trial_frame f;
  const auto routed = f.trial.floorplan;
  f.routed("m0").wires.clear();  // the router found no way for it
  EXPECT_TRUE(f.back_out({"m0"}).empty());
  EXPECT_FALSE(f.trial.fixes[0].active);
  EXPECT_TRUE(f.trial.fixes[1].active);
  auto& fp = f.trial.floorplan;
  EXPECT_EQ(fp.components.size(), f.before.components.size() + 1);
  EXPECT_EQ(fp.components.back().name, "h1");
  EXPECT_EQ(fp.nets.size(), f.before.nets.size() + 1);
  for (const auto* name : {"n0", "m0"}) {
    EXPECT_EQ(f.routed(name), f.net(f.before, name)) << name;
  }
  // `both` moved for the fix that went as well, but it has a way: it stays there.
  auto kept = routed;
  for (const auto* name : {"n1", "h1_net", "both"}) {
    EXPECT_EQ(f.routed(name), f.net(kept, name)) << name;
  }
  EXPECT_EQ(f.trial.moved, (std::set<std::string>{"n1", "h1_net", "both"}));
}

TEST(PostRouteHold, IncompleteExtractionRetriesOnlyActiveFixesOnRestoredNets) {
  Hold_trial trial;
  trial.fixes.resize(5);
  std::vector<Hold_fix> fixes(5);
  for (size_t i = 0; i < fixes.size(); ++i) {
    trial.fixes[i].active = i != 1;
    fixes[i].net = 4 - i;
    fixes[i].chain = {i};
  }
  const std::vector<size_t> frame_net{9, 21, 13, 12, 38};
  const auto batch = smaller_hold_batch(fixes, trial, frame_net, Hold_retry::extraction);
  ASSERT_EQ(batch.size(), 2u);
  EXPECT_EQ(batch[0].net, 38u);
  EXPECT_EQ(batch[0].chain, fixes[0].chain);
  EXPECT_EQ(batch[1].net, 13u);
  EXPECT_EQ(batch[1].chain, fixes[2].chain);
  // A single critical sink may follow many less urgent shared launches.
  fixes[1].need_ps = 40;  // removed to resolve a route conflict
  fixes[4].need_ps = 35;
  fixes[3].need_ps = 20;
  const auto worst = smaller_hold_batch(fixes, trial, frame_net, Hold_retry::extraction);
  ASSERT_EQ(worst.size(), 2u);
  EXPECT_EQ(worst[0].net, 9u);
  EXPECT_EQ(worst[1].net, 21u);
  trial.fixes[4].nets = {"new_chain", "displaced"};
  trial.fixes[3].over = {"coupled"};
  const auto selective = smaller_hold_batch(fixes, trial, frame_net, Hold_retry::extraction, {"coupled"});
  ASSERT_EQ(selective.size(), 3u);
  EXPECT_EQ(selective[0].net, 38u);
  EXPECT_EQ(selective[1].net, 13u);
  EXPECT_EQ(selective[2].net, 9u);
  const auto unknown = smaller_hold_batch(fixes, trial, frame_net, Hold_retry::extraction, {"other"});
  ASSERT_EQ(unknown.size(), 2u);
  EXPECT_EQ(unknown[0].net, 9u);
  EXPECT_EQ(unknown[1].net, 21u);
  const auto clean = smaller_hold_batch(fixes, trial, frame_net, Hold_retry::extraction, {"displaced", "coupled"});
  ASSERT_EQ(clean.size(), 2u);
  EXPECT_EQ(clean[0].net, 38u);
  EXPECT_EQ(clean[1].net, 13u);
  trial.fixes[0].nets = {"displaced"};
  const auto last = smaller_hold_batch(fixes, trial, frame_net, Hold_retry::extraction, {"displaced", "coupled"});
  ASSERT_EQ(last.size(), 1u);
  EXPECT_EQ(last.front().net, 13u);
  const auto shared = smaller_hold_batch(fixes, trial, frame_net, Hold_retry::setup);
  ASSERT_EQ(shared.size(), 2u);
  EXPECT_EQ(shared[0].net, batch[0].net);
  EXPECT_EQ(shared[1].net, batch[1].net);
  trial.fixes[2].active = trial.fixes[3].active = trial.fixes[4].active = false;
  EXPECT_TRUE(smaller_hold_batch(fixes, trial, frame_net, Hold_retry::extraction).empty());
}

TEST(PostRouteHold, AFailedNetTakesEveryFixThatMovedIt) {
  Hold_trial_frame f;
  EXPECT_EQ(f.back_out({"both"}), std::set<std::string>{});
  EXPECT_FALSE(f.trial.fixes[0].active || f.trial.fixes[1].active);
  EXPECT_EQ(f.trial.floorplan.components, f.before.components);
  EXPECT_EQ(f.trial.moved, (std::set<std::string>{"m0"}));  // it has a way of its own, off the restored wires
  EXPECT_EQ(f.routed("m0").wires.size(), 1u);
}

TEST(PostRouteHold, NewMetalInTheWayOfARestoredWireIsRoutedAgain) {
  Hold_trial_frame f;
  f.routed("h1_net").wires = {f.wire(3030, 2000, 5000)};  // 10 from the old metal of m0
  EXPECT_EQ(f.back_out({"m0"}), (std::set<std::string>{"h1_net"}));
  EXPECT_TRUE(f.trial.fixes[1].active);
  EXPECT_TRUE(f.routed("h1_net").wires.empty());
  EXPECT_EQ(f.routed("h1_net").connections.size(), 2u);
  EXPECT_FALSE(f.routed("n1").wires.empty());
  EXPECT_TRUE(f.trial.moved.contains("h1_net"));
}

TEST(PostRouteHold, ACutNetUnderAnotherFixNeedsANewWay) {
  Hold_trial_frame f;
  f.trial.fixes[1].over.insert("n0");  // the old wire of n0 runs through h1
  EXPECT_EQ(f.back_out({"h0_net"}), (std::set<std::string>{"n0"}));
  EXPECT_TRUE(f.trial.fixes[1].active);
  EXPECT_TRUE(f.routed("n0").wires.empty());
  EXPECT_EQ(f.routed("n0").connections, f.net(f.before, "n0").connections);
  EXPECT_TRUE(f.trial.moved.contains("n0"));
  // It finds none: h1 goes as well.
  EXPECT_TRUE(f.back_out({"n0"}).empty());
  EXPECT_FALSE(f.trial.fixes[1].active);
  EXPECT_EQ(f.routed("n0"), f.net(f.before, "n0"));
  EXPECT_EQ(f.routed("n1"), f.net(f.before, "n1"));
}

TEST(PostRouteHold, AnOutputPortGoesBackToItsNet) {
  Hold_trial_frame f;
  for (auto* fp : {&f.before, &f.trial.floorplan}) {
    fp->terminals.push_back({"out", "n0", "OUTPUT"});
  }
  f.trial.floorplan.terminals.back().net = "h0_net";
  f.back_out({"h0_net"});
  EXPECT_EQ(f.trial.floorplan.terminals, f.before.terminals);
}

TEST(PostRouteHold, ChainCoversTheNeedAtTheLeastArea) {
  // 30 ps: three small cells (3 um2) beat one slow and one small (4 um2).
  const auto chain = choose_delay_chain(kCells, 30, kInf, 8);
  ASSERT_EQ(chain.size(), 3u);
  EXPECT_EQ(chain, (std::vector<size_t>{0, 0, 0}));
  // 5 ps: one small cell.
  EXPECT_EQ(choose_delay_chain(kCells, 5, kInf, 8), (std::vector<size_t>{0}));
}

TEST(PostRouteHold, ChainNeverSpendsMoreThanTheSetupRoom) {
  // The need is 100 ps but only 34 ps of setup slack is left: the largest delay that fits (25 + 0 = 25, 30 = 3 small).
  const auto chain = choose_delay_chain(kCells, 100, 34, 8);
  double delay = 0;
  for (const auto i : chain) {
    delay += kCells[i].delay_ps;
  }
  EXPECT_LE(delay, 34);
  EXPECT_DOUBLE_EQ(delay, 30);
  // Not even one cell fits.
  EXPECT_TRUE(choose_delay_chain(kCells, 20, 5, 8).empty());
  // The chain length is capped: 2 cells of 25 ps at most.
  const auto capped = choose_delay_chain(kCells, 200, kInf, 2);
  ASSERT_EQ(capped.size(), 2u);
  EXPECT_EQ(capped, (std::vector<size_t>{1, 1}));
}

TEST(PostRouteHold, RoomIsChargedTheSetupDelay) {
  // A cell adds 10 ps of hold delay but costs 20 ps of setup: with 30 ps of room only one cell fits, though two would
  // cover a need of 15 ps.
  const std::vector<Delay_cell> cells{
      {"BUF", 10, 1, 20}
  };
  EXPECT_EQ(choose_delay_chain(cells, 15, 30, 8), (std::vector<size_t>{0}));
  EXPECT_EQ(choose_delay_chain(cells, 15, 40, 8), (std::vector<size_t>{0, 0}));
}

// A toy timing graph:
//   port `in` drives net 0 with sinks a:D, b:D, c:D (all three fail hold by 18 ps, their paths start at `in`) and g:A
//   (a gate, setup slack 40 ps). Flop q drives net 1 with the single sink d:D (fails by 12 ps, path from q); flop r
//   drives net 2 with e:D (fails, but has only 5 ps of setup slack).
std::vector<Hold_net> toy_nets() {
  return {
      {"in", {"a:D", "b:D", "c:D", "g:A"}, {100, 90, 80, 40}},
      {"n1",                      {"d:D"},              {60}},
      {"n2",                      {"e:D"},               {5}},
  };
}

TEST(PostRouteHold, LocalChainLeavesSetupLimitedSiblingOnItsOriginalDriver) {
  const std::vector<Hold_net> nets{
      {"in", {"slow:D", "tight:D", "ok:D"}, {45, 19, 70}}
  };
  const std::vector<Hold_end> ends{
      { "slow:D", 0, -20,  45, {0}},
      {"tight:D", 0, -80, 100, {0}}
  };
  const auto fixes = plan_post_route_hold(nets, ends, kCells, {10, 10});
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_FALSE(fixes[0].shared);
  EXPECT_EQ(fixes[0].sinks, (std::vector<std::string>{"slow:D"}));
  EXPECT_EQ(fixes[0].need_ps, 30);
  EXPECT_EQ(fixes[0].room_ps, 35);
  EXPECT_EQ(fixes[0].delay_ps, 30);
}

TEST(PostRouteHold, SharedChainAtThePortServesEveryEndpointBehindIt) {
  const std::vector<Hold_end> ends{
      {"a:D", 0, -8, 100, {0}},
      {"b:D", 0, -8,  90, {0}},
      {"c:D", 0, -8,  80, {0}},
      {"d:D", 1, -2,  60, {1}},
      {"e:D", 2, -2,   5, {2}},
  };
  Hold_plan_options opt{10, 10};  // target 10 ps, setup margin 10 ps, min_share 2
  const auto fixes = plan_post_route_hold(toy_nets(), ends, kCells, opt);
  // One shared chain on `in` (all four sinks, room 40 - 10 = 30 ps, need 18 ps: two small cells), one chain at d:D,
  // and none at e:D (5 ps of setup slack is below the margin).
  ASSERT_EQ(fixes.size(), 2u);
  EXPECT_TRUE(fixes[0].shared);
  EXPECT_EQ(fixes[0].net, 0u);
  EXPECT_EQ(fixes[0].sinks.size(), 4u);
  EXPECT_EQ(fixes[0].endpoints.size(), 3u);
  EXPECT_DOUBLE_EQ(fixes[0].room_ps, 30);
  EXPECT_EQ(fixes[0].chain, (std::vector<size_t>{0, 0}));
  EXPECT_FALSE(fixes[1].shared);
  EXPECT_EQ(fixes[1].net, 1u);
  EXPECT_EQ(fixes[1].sinks, (std::vector<std::string>{"d:D"}));
  EXPECT_EQ(fixes[1].chain, (std::vector<size_t>{0, 0}));  // need 12 ps
}

TEST(PostRouteHold, ProtectedWiresAllowRepairsOnOtherNetsAlongThePath) {
  const std::vector<Hold_net> nets{
      {"fixed", {"a", "b", "c"}, {100, 100, 100}, true},
      {"start", {"gate"}, {100}},
      {"local", {"d"}, {100}}
  };
  const std::vector<Hold_end> ends{
      {"a", 0, -8, 100, {1}},
      {"b", 0, -8, 100, {1}},
      {"c", 0, -8, 100, {0}},
      {"d", 2, -8, 100, {0}}
  };
  const auto fixes = plan_post_route_hold(nets, ends, kCells, {10, 10});
  ASSERT_EQ(fixes.size(), 2u);
  EXPECT_TRUE(fixes[0].shared);
  EXPECT_EQ(fixes[0].net, 1u);
  EXPECT_EQ(fixes[0].endpoints, (std::vector<std::string>{"a", "b"}));
  EXPECT_FALSE(fixes[1].shared);
  EXPECT_EQ(fixes[1].net, 2u);
  EXPECT_EQ(fixes[1].sinks, (std::vector<std::string>{"d"}));
}

TEST(PostRouteHold, AChainAtTheEndSpendsWhatTheSharedOneLeaves) {
  // Two endpoints get a shared chain of 60 ps at `start`. The worst hold path of the third one starts elsewhere, but it lies behind
  // `start` too: of its 120 ps of setup slack 60 are left, less the margin of 10.
  const std::vector<Hold_net> nets{
      {"start", {"u:A"}, {100}},
      {"n0", {"a:D"}, {100}},
      {"n1", {"b:D"}, {100}},
      {"n2", {"c:D"}, {120}},
      {"n3", {"d:D"}, {120}}
  };
  const std::vector<Hold_end> ends{
      {"a:D", 1, -50, 100, {0}},
      {"b:D", 2, -50, 100, {0}},
      {"c:D", 3, -50, 120, {}},
      {"d:D", 4, -50, 120, {}}
  };
  const auto fixes = plan_post_route_hold(nets, ends, kCells, {10, 10}, [](size_t start) {
    return start == 0 ? std::vector<size_t>{0, 1, 2, 3} : std::vector<size_t>{};
  });
  ASSERT_EQ(fixes.size(), 3u);
  EXPECT_TRUE(fixes[0].shared);
  EXPECT_EQ(fixes[0].delay_ps, 60);
  EXPECT_EQ(fixes[1].sinks, (std::vector<std::string>{"c:D"}));
  EXPECT_EQ(fixes[1].room_ps, 50);
  EXPECT_EQ(fixes[1].delay_ps, 50);
  EXPECT_EQ(fixes[2].sinks, (std::vector<std::string>{"d:D"}));  // no path from `start` ends there
  EXPECT_EQ(fixes[2].delay_ps, 60);
}

TEST(PostRouteHold, WithoutStartsEachFailingSinkIsRepairedOnItsNet) {
  // No start information: the three failing sinks of net 0 share one chain at the endpoint side, g:A is not delayed.
  const std::vector<Hold_end> ends{
      {"a:D", 0, -8, 100, {}},
      {"b:D", 0, -8,  90, {}},
      {"c:D", 0, -8,  80, {}},
  };
  const auto fixes = plan_post_route_hold(toy_nets(), ends, kCells, {10, 10});
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_FALSE(fixes[0].shared);
  EXPECT_EQ(fixes[0].sinks, (std::vector<std::string>{"a:D", "b:D", "c:D"}));
  EXPECT_DOUBLE_EQ(fixes[0].room_ps, 70);  // the worst moved sink (80) less the margin
}

TEST(PostRouteHold, SharedStartsCompeteOnlyForStillUncoveredEndpoints) {
  const std::vector<Hold_net> nets{
      {  "tight", {"p"},   {5}},
      {  "first", {"q"}, {100}},
      {"overlap", {"r"}, {100}},
      {   "last", {"s"}, {100}}
  };
  const std::vector<Hold_end> ends{
      {"a", 0, -5, 100, {0, 1, 2}},
      {"b", 0, -5, 100,    {0, 1}},
      {"c", 0, -5, 100, {0, 2, 3}},
      {"d", 0, -5, 100,       {3}}
  };
  const auto fixes = plan_post_route_hold(nets, ends, kCells, {10, 10});
  ASSERT_EQ(fixes.size(), 2u);
  EXPECT_EQ(fixes[0].net, 1u);
  EXPECT_EQ(fixes[0].endpoints, (std::vector<std::string>{"a", "b"}));
  EXPECT_EQ(fixes[1].net, 3u);
  EXPECT_EQ(fixes[1].endpoints, (std::vector<std::string>{"c", "d"}));
}

TEST(PostRouteHold, ASingleEndpointPerStartIsNotShared) {
  // min_share 2: d:D alone behind q gets its chain at the endpoint, not on q's net (here the same net, not shared).
  const std::vector<Hold_end> ends{
      {"d:D", 1, -2, 60, {1}},
  };
  const auto fixes = plan_post_route_hold(toy_nets(), ends, kCells, {10, 10});
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_FALSE(fixes[0].shared);
}

TEST(PostRouteHold, ANewSharedViolationTakesPriorityOverExtraMarginAfterStartRepair) {
  const std::vector<Hold_net> nets{
      {"launch",        {"g:A"},    {100}},
      { "other",        {"g:B"},    {100}},
      { "tight",        {"t:D"},      {5}},
      {  "data", {"a:D", "b:D"}, {90, 90}}
  };
  std::vector<Hold_end> ends{
      {"t:D", 2,   9,  5, {1}},
      {"a:D", 3, -35, 90, {0}},
      {"b:D", 3, -30, 90, {0}}
  };
  Hold_plan_options options{10, 10};
  options.last_resort = true;
  options.after_last_resort = true;
  auto fixes = plan_post_route_hold(nets, ends, kCells, options);
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_EQ(fixes[0].net, 0u);
  EXPECT_EQ(fixes[0].endpoints, (std::vector<std::string>{"a:D", "b:D"}));
  ends[0].hold_ps = -1;
  fixes = plan_post_route_hold(nets, ends, kCells, options);
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_TRUE(fixes[0].last_resort);
  EXPECT_EQ(fixes[0].net, 1u);
}

TEST(PostRouteHold, AStartNetServesOneEndpointAsTheLastResort) {
  const std::vector<Hold_net> nets{
      {"start", {"g:A", "h:A"}, {80, 45}},
      {"tight",        {"e:D"},      {5}},
      { "full",        {"f:A"},      {5}},
      { "open",        {"d:D"},     {60}},
      { "lone",        {"k:A"},     {60}}
  };
  const Hold_end no_room{"e:D", 1, -8, 5, {0}};
  EXPECT_TRUE(plan_post_route_hold(nets, {no_room}, kCells, {10, 10}).empty());
  Hold_plan_options last{10, 10};
  last.last_resort = true;
  auto fixes = plan_post_route_hold(nets, {no_room}, kCells, last);
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_TRUE(fixes[0].shared && fixes[0].last_resort);
  EXPECT_EQ(fixes[0].net, 0u);
  EXPECT_EQ(fixes[0].sinks, (std::vector<std::string>{"g:A", "h:A"}));
  EXPECT_EQ(fixes[0].endpoints, (std::vector<std::string>{"e:D"}));
  EXPECT_DOUBLE_EQ(fixes[0].need_ps, 18);
  EXPECT_DOUBLE_EQ(fixes[0].room_ps, 35);  // the tightest sink of the start net less the margin
  // An endpoint with room at its pin is not one of them, even with a start net of its own. Its repair waits.
  fixes = plan_post_route_hold(nets,
                               {
                                   no_room, {"d:D", 3, -2, 60, {4}}
  },
                               kCells, last);
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_TRUE(fixes[0].last_resort);
  EXPECT_EQ(fixes[0].endpoints, (std::vector<std::string>{"e:D"}));
  fixes = plan_post_route_hold(nets,
                               {
                                   {"d:D", 3, -2, 60, {4}}
  },
                               kCells, last);
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_FALSE(fixes[0].shared || fixes[0].last_resort);
  EXPECT_EQ(fixes[0].endpoints, (std::vector<std::string>{"d:D"}));
  // Behind a cell cap the worst of the last resort goes first, whatever its order in the list.
  last.max_cells = 3;
  fixes = plan_post_route_hold(nets,
                               {
                                   {"f:A", 2,   5, 5, {4}},
                                   {"e:D", 1, -18, 5, {0}}
  },
                               kCells, last);
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_EQ(fixes[0].endpoints, (std::vector<std::string>{"e:D"}));
  last.max_cells = 0;
  // No room at the start net either.
  EXPECT_TRUE(plan_post_route_hold(nets,
                                   {
                                       {"e:D", 1, -8, 5, {2}}
  },
                                   kCells, last)
                  .empty());
}

TEST(PostRouteHold, CoverageKeepsTheWorstAndClosesMoreViolationsUnderTheCellCap) {
  const std::vector<Hold_net> nets{
      {"a", {"a:D"}, {100}},
      {"b", {"b:D"}, {100}},
      {"c", {"c:D"}, {100}},
      {"d", {"d:D"}, {100}}
  };
  const std::vector<Hold_end> ends{
      {"a:D", 0, -30, 100, {}},
      {"b:D", 1, -20, 100, {}},
      {"c:D", 2, -10, 100, {}},
      {"d:D", 3, -10, 100, {}}
  };
  Hold_plan_options opt;
  opt.max_cells = 5;
  const auto ordinary = plan_post_route_hold(nets, ends, kCells, opt);
  ASSERT_EQ(ordinary.size(), 2u);
  EXPECT_EQ(ordinary.back().net, 1u);
  opt.by_coverage = true;
  const auto fixes = plan_post_route_hold(nets, ends, kCells, opt);
  ASSERT_EQ(fixes.size(), 3u);
  EXPECT_EQ(fixes[0].net, 0u);
  EXPECT_EQ(fixes[1].net, 2u);
  EXPECT_EQ(fixes[2].net, 3u);
  opt.max_cells = 7;
  const auto all = plan_post_route_hold(nets, ends, kCells, opt);
  ASSERT_EQ(all.size(), 4u);
  EXPECT_EQ(all[1].net, 1u);
}

TEST(PostRouteHold, CellCapSkipsAChainThatDoesNotFit) {
  const std::vector<Hold_end> ends{
      {"d:D", 1,  -2, 60, {}},
      {"a:D", 0, -40, 99, {}},
  };
  Hold_plan_options opt{10, 10};
  opt.max_cells = 3;
  const auto fixes = plan_post_route_hold(toy_nets(), ends, kCells, opt);
  // a:D needs 50 ps: the cheapest chain is five small cells (5 um2 against 6 for two slow ones), over the cap of 3, so
  // it waits for the next round; d:D (12 ps, two cells) fits.
  size_t cells = 0;
  for (const auto& f : fixes) {
    cells += f.chain.size();
  }
  EXPECT_LE(cells, 3u);
  ASSERT_EQ(fixes.size(), 1u);
  EXPECT_EQ(fixes.front().sinks, (std::vector<std::string>{"d:D"}));
}
TEST(PostRouteHold, DeficitBeyondTheLongestChainIsUnfixable) {
  // A chain of 16 slow buffers (80.52 ps each) covers 1,288 ps: -2,514 ps is beyond it; 16 fast ones (14.83 ps) cover -170 ps.
  EXPECT_TRUE(hold_deficit_unfixable(-2514.4, 10, 16, 80.52));
  EXPECT_FALSE(hold_deficit_unfixable(-170.7, 10, 16, 14.83));
  EXPECT_TRUE(hold_deficit_unfixable(-708.2, 10, 16, 14.83));
  EXPECT_FALSE(hold_deficit_unfixable(-5000, 10, 16, 0));  // no estimate: never skipped
}

TEST(PostRouteHold, SetupFloorScalesWithTheCriticalPath) {
  EXPECT_DOUBLE_EQ(hold_setup_floor(-282.26, 10, 0.0025, 1032.26), -282.26 - 0.0025 * 1032.26);
  EXPECT_DOUBLE_EQ(hold_setup_floor(35, 10, 0.0025, 715), 10 - 0.0025 * 715);
  EXPECT_DOUBLE_EQ(hold_setup_floor(-14.51, 10, 0.0025, 214.51), -14.51 - 0.0025 * 214.51);
  EXPECT_DOUBLE_EQ(hold_setup_floor(-5, 10, 0.0025, 0), -5);
  EXPECT_DOUBLE_EQ(hold_setup_floor(-5, 10, 0, 500), -5);
}

TEST(PostRouteHold, RoundStallsOnlyWhenBothGainsAreSmall) {
  EXPECT_FALSE(hold_round_stalled(-688.45, -688.45, 1473, 1473, 0, 0));     // off
  EXPECT_TRUE(hold_round_stalled(-688.45, -688.45, 1473, 1473, 5, 0.05));   // no WNS or endpoint gain
  EXPECT_FALSE(hold_round_stalled(-71.19, -69.54, 489, 77, 5, 0.05));       // endpoints cut
  EXPECT_FALSE(hold_round_stalled(-163.25, -122.36, 1602, 1600, 5, 0.05));  // WNS gain
}
}  // namespace
}  // namespace livehd::placement
