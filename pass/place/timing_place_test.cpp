// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "attrs.hpp"
#include "cell_criticality.hpp"
#include "core/diag.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "place_test_fixture.hpp"
#include "repair.hpp"

namespace livehd::placement {
namespace gu = graph_util;
namespace {
size_t pulled(const std::vector<double>& pulls) {
  return static_cast<size_t>(std::ranges::count_if(pulls, [](double pull) { return pull > 0; }));
}
// Gates in a row, each with a second input of its own: g0 -> g1 -> ... -> y.
std::shared_ptr<hhds::Graph> chain(hhds::GraphLibrary& source, int gates) {
  auto io = source.create_io("chain");
  io->add_input("a", 0);
  io->set_bits("a", gates + 1);
  io->add_output("y", 0);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto nand = source.create_io("NAND2");
  nand->add_input("A", 0);
  nand->add_input("B", 1);
  nand->add_output("Y", 0);
  auto a = graph->get_input_pin("a");
  gu::set_bits(a, gates + 1);
  auto last = gu::create_get_mask(*graph, a, gates).get_driver_pin(0);
  for (int i = 0; i < gates; ++i) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sub);
    node.set_subnode(nand);
    node.set_name("g" + std::to_string(i));
    node.create_sink_pin("A").connect_driver(last);
    node.create_sink_pin("B").connect_driver(gu::create_get_mask(*graph, a, i).get_driver_pin(0));
    last = node.create_driver_pin("Y");
    gu::set_bits(last, 1);
  }
  graph->get_output_pin("y").connect_driver(last);
  return graph;
}
}  // namespace

TEST(CriticalPulls, FollowTheTimeOfThePathDownToAFifthBelowTheSlowestOne) {
  std::vector<Timed_reader> readers(100, {90, 100});  // paths of 10 ps
  readers[7].slack = -100;                            // 200 ps
  readers[8].slack = -80;                             // 180 ps
  readers[9].slack = -60;                             // 160 ps
  readers[10].slack = -50;
  const auto pulls = critical_pulls(readers, 1);
  EXPECT_DOUBLE_EQ(pulls[7], 1);
  EXPECT_NEAR(pulls[8], .5, 1e-12);
  EXPECT_NEAR(pulls[9], 0, 1e-12);
  EXPECT_EQ(pulls[10], 0);
  EXPECT_EQ(pulls[0], 0);
  EXPECT_NEAR(critical_pulls(readers, 2)[8], .25, 1e-12);
}

TEST(CriticalPulls, CompareAPathWithTheSlowestOneOfItsClock) {
  std::vector<Timed_reader> readers(100, {900, 1000});
  readers[0] = {-100, 100};  // the slowest path of a fast clock
  readers[1] = {-1000, 1000};
  readers[2] = {-100, 1000};  // the same slack at the slow clock: 1100 of 2000 ps
  auto pulls = critical_pulls(readers, 1);
  EXPECT_DOUBLE_EQ(pulls[0], 1);
  EXPECT_DOUBLE_EQ(pulls[1], 1);
  EXPECT_EQ(pulls[2], 0);
  // A clock that is met takes its period: a path that needs most of it is still kept short, one with room to spare is left alone.
  readers[1].slack = 50;
  readers[2].slack = 500;
  pulls = critical_pulls(readers, 1);
  EXPECT_NEAR(pulls[1], .75, 1e-12);
  EXPECT_EQ(pulls[2], 0);
}

TEST(CriticalPulls, ReachAtMostAFifthOfTheReaders) {
  std::vector<Timed_reader> readers;
  for (int i = 0; i < 100; ++i) {
    readers.push_back({-100. + .2 * i, 100});  // all within a tenth of the slowest path
  }
  const auto pulls = critical_pulls(readers, 1);
  EXPECT_EQ(pulled(pulls), 20u);
  EXPECT_DOUBLE_EQ(pulls[0], 1);
  EXPECT_GT(pulls[19], 0);
  EXPECT_LT(pulls[19], .06);  // from nothing at the edge
  EXPECT_EQ(pulls[20], 0);
}

TEST(CriticalPulls, FavourNobodyWhenAllPathsAreAlike) {
  EXPECT_EQ(pulled(critical_pulls(std::vector<Timed_reader>(50, {-10, 100}), 1)), 0u);
  EXPECT_TRUE(critical_pulls({}, 1).empty());
}

TEST(CriticalPulls, HoldTheSlowestPathWhenMoreThanAFifthAreOnIt) {
  std::vector<Timed_reader> readers(10, {50, 100});
  for (int i = 0; i < 4; ++i) {
    readers[i].slack = -100;
  }
  EXPECT_EQ(critical_pulls(readers, 1), (std::vector<double>{1, 1, 1, 1, 0, 0, 0, 0, 0, 0}));
  // Too few readers for a fifth of them.
  readers = {
      {-100, 100},
      { -90, 100},
      {  50, 100}
  };
  EXPECT_EQ(critical_pulls(readers, 1), (std::vector<double>{1, 0, 0}));
}

TEST(CriticalPulls, NameTheReadersOfDataNets) {
  physical::Parasitics rc;
  Timing_feedback timing;
  timing.clock_period = 100;  // of a pin that does not name its own
  const auto net = [&](const std::string& driver, const std::vector<std::string>& readers) {
    physical::Rc_net added;
    added.driver = driver;
    added.nodes.push_back({driver, 0});
    for (const auto& reader : readers) {
      added.nodes.push_back({reader, 1});
    }
    rc.nets.push_back(std::move(added));
  };
  std::vector<std::string> easy;
  for (int i = 0; i < 20; ++i) {
    easy.push_back("easy" + std::to_string(i) + ":A");
    timing.pin(easy.back()).slack = 95;
  }
  net("in", easy);
  net("slow:Y", {"next:A", "side:A", "untimed:A"});
  net("root:Y", {"leaf:CK"});
  timing.pin("slow:Y").slack = -100;
  timing.pin("next:A").slack = -100;
  timing.pin("side:A").slack = -80;
  timing.pin("root:Y").clock = true;
  timing.pin("leaf:CK").slack = -500;
  EXPECT_EQ(critical_readers(rc, timing).size(), 2u);
  const auto readers = critical_readers(rc, timing);
  EXPECT_DOUBLE_EQ(readers.at("next:A"), 1);
  EXPECT_NEAR(readers.at("side:A"), .5, 1e-12);
  // A net that placement builds itself later is no reason to pull its cells together.
  Prects_networks controls;
  controls.pins.insert("next:A");
  EXPECT_EQ(critical_readers(rc, timing, 1, &controls).count("next:A"), 0u);
  controls.pins.insert("slow:Y");
  EXPECT_TRUE(critical_readers(rc, timing, 1, &controls).empty());
}

TEST(CriticalPulls, GrowOverTheReachOfADriverInTheWireOfTheTechnology) {
  Options options;
  options.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef"};
  options.liberty = "tech/lhdfake2n/base/cells.lib";
  options.resistance_ohm_um = 100;
  options.capacitance_ff_um = .1;
  const auto wire = wire_delay_growth(options);
  EXPECT_GT(wire.reach, 0);
  EXPECT_GT(wire.limit, 0);
  options.resistance_ohm_um = 200;
  options.capacitance_ff_um = .2;
  const auto slower = wire_delay_growth(options);
  EXPECT_NEAR(slower.reach, wire.reach / 2, 1e-9 * wire.reach);
  EXPECT_NEAR(slower.limit, wire.limit / 2, 1e-9 * wire.limit);
}

TEST(CriticalPulls, ActInPlacementFromTheStartAndFollowItsTiming) {
  hhds::GraphLibrary source;
  const auto graph = chain(source, 24);
  auto options = plain_options();
  options.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef"};
  options.liberty = "tech/lhdfake2n/base/cells.lib";
  options.resistance_ohm_um = 100;
  options.capacitance_ff_um = .1;
  options.core = {0, 0, 6, 6};
  options.bins = 8;
  options.iterations = options.min_iterations = 60;
  options.threads = 1;
  options.legroute = true;  // keeps the session of the optimizer
  options.legroute_plan.iterations = options.legroute_plan.min_iterations = 20;
  options.wished = true;  // no legalizer yet
  struct Run {
    std::map<std::string, double> pulls;  // by reader
    std::vector<double> net_weights;
    double distance_um = 0;  // from g11 to g12
  };
  const auto run = [&](const std::string& name) {
    options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/" + name;
    options.placement_session = std::make_shared<Placement_session>();
    hhds::GraphLibrary library;
    const auto placed = place(*graph, library, options);
    Run out;
    EXPECT_TRUE(options.placement_session->live());
    const auto design = options.placement_session->snapshot().physical;
    EXPECT_FALSE(design.net_weights.empty());
    out.net_weights = design.net_weights;
    const auto net_of = [&](const std::string& driver) {
      for (const auto& net : placed.floorplan.nets) {
        if (std::ranges::any_of(net.connections, [&](const auto& c) { return c.instance == driver && c.pin == "Y"; })) {
          return net.connections;
        }
      }
      return std::vector<physical::Connection>{};
    };
    if (design.pin_timing) {
      const auto& pulls = *design.pin_timing;
      EXPECT_EQ(pulls.coefficient, options.timing_pull);
      EXPECT_GT(pulls.growth_distance, 0);
      EXPECT_GT(pulls.growth_limit, 0);
      for (size_t pin = 0; pin < pulls.weight.size(); ++pin) {
        if (pulls.weight[pin] > 0) {
          EXPECT_EQ(design.pin2net[pulls.driver[pin]], design.pin2net[pin]);
          out.pulls.emplace(std::to_string(design.pin2net[pin]), pulls.weight[pin]);
        }
      }
    }
    EXPECT_EQ(net_of("g11").size(), 2u);
    const auto from = placed.pin_locations.at("g11:Y"), to = placed.pin_locations.at("g12:A");
    out.distance_um = double(std::abs(from.first - to.first) + std::abs(from.second - to.second)) / placed.floorplan.dbu;
    return out;
  };
  const auto plain = run("plain");
  EXPECT_TRUE(plain.pulls.empty());

  // What synthesis ended with is there before placement has any timing of its own.
  options.reader_pulls = {
      {"g12:A", 1.}
  };
  const auto seeded = run("seeded");
  EXPECT_EQ(seeded.pulls.size(), 1u);
  EXPECT_DOUBLE_EQ(seeded.pulls.begin()->second, 1);
  EXPECT_TRUE(std::ranges::all_of(seeded.net_weights, [](double weight) { return weight == 1; }));
  EXPECT_LE(seeded.distance_um, plain.distance_um);

  // The timing of the placement replaces it: another path is the slowest one now.
  options.final_timing_start = 0;
  options.macro_timing_interval = options.legroute_plan.timing_interval = 5;
  options.fp_evaluate = [](const Result&) { return Timing_feedback{}; };
  options.gp_rank = [&](const Ranking_view&) {
    Timing_feedback feedback;
    feedback.ranking_only = true;
    feedback.clock_period = 100;
    for (int i = 0; i < 24; ++i) {
      feedback.pin("g" + std::to_string(i) + ":A").slack = i == 5 ? -100 : i == 6 ? -80 : 50;
    }
    return feedback;
  };
  const auto timed = run("timed");
  std::vector<double> pulls;
  for (const auto& [net, pull] : timed.pulls) {
    pulls.push_back(pull);
  }
  std::ranges::sort(pulls);
  ASSERT_EQ(pulls.size(), 2u);
  EXPECT_NEAR(pulls[0], .5, 1e-12);
  EXPECT_DOUBLE_EQ(pulls[1], 1);
  EXPECT_TRUE(std::ranges::all_of(timed.net_weights, [](double weight) { return weight == 1; }));

  // Without the pull the nets of the slow paths weigh more instead.
  options.timing_pull = 0;
  const auto weighted = run("weighted");
  EXPECT_TRUE(weighted.pulls.empty());
  EXPECT_GT(std::ranges::max(weighted.net_weights), 1);
}

namespace {
Options small_core(const std::string& name) {
  auto options = plain_options();
  options.lefs = {"tech/lhdfake2n/base/tech.lef", "tech/lhdfake2n/base/cells.lef"};
  options.liberty = "tech/lhdfake2n/base/cells.lib";
  options.resistance_ohm_um = 100;
  options.capacitance_ff_um = .1;
  options.core = {0, 0, 6, 6};
  options.bins = 8;
  options.threads = 1;
  options.output_dir = std::string(std::getenv("TEST_TMPDIR")) + "/" + name;
  return options;
}
// The timing of a chain whose slowest path goes through input A of `slow`.
Timing_feedback slow_at(const std::string& slow, int gates) {
  Timing_feedback feedback;
  feedback.clock_period = 100;
  for (int i = 0; i < gates; ++i) {
    feedback.pin("g" + std::to_string(i) + ":A").slack = 50;
  }
  feedback.pin(slow + ":A").slack = -100;
  feedback.wns = feedback.tns = -100;
  feedback.delay = 200;
  return feedback;
}
}  // namespace

TEST(CriticalPulls, DropSeedPullsWhenTheCheckpointHasNoClockPeriod) {
  hhds::GraphLibrary source;
  const auto graph = chain(source, 24);
  for (bool empty_ranking : {false, true}) {
    auto options = small_core(empty_ranking ? "empty_ranking" : "no_period");
    options.iterations = options.min_iterations = 60;
    options.legroute = options.wished = true;
    options.legroute_plan.iterations = options.legroute_plan.min_iterations = 20;
    options.placement_session = std::make_shared<Placement_session>();
    options.reader_pulls.emplace("g12:A", 1.);
    options.final_timing_start = 0;
    options.macro_timing_interval = options.legroute_plan.timing_interval = 5;
    options.fp_evaluate = [](const Result&) { return Timing_feedback{}; };
    size_t checkpoints = 0;
    options.gp_rank = [&](const Ranking_view&) {
      ++checkpoints;
      Timing_feedback feedback;
      feedback.ranking_only = true;
      if (empty_ranking) {
        feedback.make_ranking();
      } else {
        feedback.pin("g5:A").slack = -10;
        feedback.pin("g6:A").slack = 40;
      }
      return feedback;
    };
    hhds::GraphLibrary library;
    (void)place(*graph, library, options);
    ASSERT_GT(checkpoints, 0u);
    const auto design = options.placement_session->snapshot().physical;
    EXPECT_FALSE(design.pin_timing && design.pin_timing->enabled());
    if (!empty_ranking) {
      EXPECT_GT(std::ranges::max(design.net_weights), 1);
    }
  }
}

TEST(CriticalPulls, RefreshOnlyDoesNotRetryPlacement) {
  hhds::GraphLibrary source, library;
  const auto graph = chain(source, 24);
  auto options = small_core("refresh");
  options.iterations = options.min_iterations = 20;
  auto placed = place(*graph, library, options);
  const auto frame = placed.floorplan.components;
  int calls = 0;
  auto refreshed = timing_place(
      std::move(placed), options,
      [&](const Result&) {
        ++calls;
        return slow_at("g5", 24);
      },
      0);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(refreshed.placed.floorplan.components, frame);
  EXPECT_FALSE(refreshed.placed.net_weights.empty());
  EXPECT_TRUE(refreshed.report.contains(R"("weights_only":true)"));
  EXPECT_TRUE(refreshed.report.contains(R"("timing_budget_exhausted":false)"));
}

// A later round starts from a placement with a timing of its own. It pulls on the paths that are slow there, not on those that were slow
// before the first placement.
TEST(CriticalPulls, FollowThePlacementThatARoundStartsFrom) {
  hhds::GraphLibrary source, library;
  const auto graph = chain(source, 24);
  auto options = small_core("round");
  options.iterations = options.min_iterations = 60;
  options.legroute = true;  // keeps the session of the optimizer
  options.legroute_plan.iterations = options.legroute_plan.min_iterations = 20;
  options.reader_pulls = {
      {"g12:A", 1.}
  };
  options.placement_session = std::make_shared<Placement_session>();
  auto placed = place(*graph, library, options);
  const auto pulled_readers = [&] {
    const auto design = options.placement_session->snapshot().physical;
    std::vector<int> nets;
    if (design.pin_timing) {
      for (size_t pin = 0; pin < design.pin_timing->weight.size(); ++pin) {
        if (design.pin_timing->weight[pin] > 0) {
          nets.push_back(design.pin2net[pin]);
        }
      }
    }
    return nets;
  };
  const auto net_into = [&](const std::string& reader) {
    const auto& nets = placed.floorplan.nets;
    const auto at = std::ranges::find_if(
        nets, [&](const auto& net) { return std::ranges::any_of(net.connections, [&](const auto& c) { return c.instance == reader && c.pin == "A"; }); });
    return static_cast<int>(at - nets.begin());
  };
  const int before = net_into("g12"), after = net_into("g5");
  EXPECT_EQ(pulled_readers(), std::vector<int>{before});
  timing_place(std::move(placed), options, [](const Result&) { return slow_at("g5", 24); }, 1);
  EXPECT_EQ(pulled_readers(), std::vector<int>{after});
}

// The legalizer and detailed placement know the weights of nets only: they get the same ones as without pulls between pins.
TEST(CriticalPulls, LeaveTheWeightsOfNetsToDetailedPlacement) {
  hhds::GraphLibrary source;
  const auto graph = chain(source, 60);
  const auto run = [&](const std::string& name, double pull, double slack) {
    auto options = small_core(name);
    options.iterations = options.min_iterations = 0;
    options.final_timing_start = 0;
    options.macro_timing_interval = 1;
    options.timing_pull = pull;
    options.timing_smoothing = 1;
    options.timing_max_weight = 20;
    options.fp_evaluate = [&](const Result&) {
      auto feedback = slow_at("g20", 60);
      feedback.pin("g20:A").slack = slack;
      return feedback;
    };
    hhds::GraphLibrary library;
    const auto placed = place(*graph, library, options);
    std::map<std::string, std::pair<int64_t, int64_t>> cells;
    for (const auto& cell : placed.floorplan.components) {
      cells.emplace(cell.name, std::pair{cell.place.x, cell.place.y});
    }
    return cells;
  };
  const auto nets = run("nets", 0, -100);
  EXPECT_NE(nets, run("easy", 0, 50));
  EXPECT_EQ(nets, run("pins", 4, -100));
}

// A generated register file is placed as one unit among the memories, and its inner wires are switched off. The slow paths through it pull
// only where they enter and leave, both those of synthesis and those that the timing of the placement finds.
TEST(CriticalPulls, StayOutsideOfABlockThatIsPlacedAsAUnit) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "unit";
  hhds::GraphLibrary source, library;
  const auto graph = chain(source, 60);
  hhds::Pin_class to_ram;
  for (auto node : graph->body().nodes()) {
    const std::string name{node.get_name()};
    if (name == "g40") {
      to_ram = node.get_driver_pin("Y");
    } else if (name.size() == 3 && name.starts_with("g2")) {  // g20 to g29
      node.set_name(std::format("file._mem[{}]", name.back()));
      node.attr(attrs::ware_slot).set(static_cast<uint64_t>(name.back() - '0'));
    }
  }
  auto ram_io = source.create_io("ram");
  ram_io->add_input("A", 0);
  ram_io->add_output("Y", 0);
  auto ram = gu::create_typed_node(*graph, Ntype_op::Sub);
  ram.set_subnode(ram_io);
  ram.set_name("ram");
  ram.create_sink_pin("A").connect_driver(to_ram);

  auto options = plain_options();
  options.lefs = lefs_with_ram(root, 2.4, 2.016);
  options.liberty = "tech/lhdfake2n/base/cells.lib";
  options.resistance_ohm_um = 100;
  options.capacitance_ff_um = .1;
  options.output_dir = root.string();
  options.final_cells = true;
  options.macro_legalize_cells = false;
  options.iterations = options.min_iterations = 60;
  options.bins = 8;
  options.threads = 1;
  options.reader_pulls = {
      {"file._mem[4]:A",  1.},
      {         "g12:A", .75}
  };
  options.macro_timing_interval = 5;
  options.fp_evaluate = [](const Result&) { return Timing_feedback{}; };
  size_t ranked = 0;
  options.gp_rank = [&](const Ranking_view&) {
    ++ranked;
    Timing_feedback feedback;
    feedback.ranking_only = true;
    feedback.clock_period = 100;
    for (int i = 0; i < 60; ++i) {
      const auto name = i / 10 == 2 ? std::format("file._mem[{}]", i % 10) : "g" + std::to_string(i);
      feedback.pin(name + ":A").slack = i == 23 || i == 24 ? -100 : i == 12 ? -80 : 50;
    }
    return feedback;
  };
  diag::set_stats(true);
  const auto before = diag::sink().records().size();
  EXPECT_NO_THROW(place(*graph, library, options));
  diag::set_stats(false);
  EXPECT_GT(ranked, 0u);
  const auto& records = diag::sink().records();
  EXPECT_TRUE(std::any_of(records.begin() + static_cast<std::ptrdiff_t>(before), records.end(),
                          [](const auto& record) { return record.code == "ware-macro" && record.message.starts_with("1 RF blocks"); }));
}

TEST(CellCriticality, CountsThePullAtBothEnds) {
  DreamPlace::native::Design d;
  d.layout = {0, 0, 100, 100, 1, 10};
  d.num_movable = 3;
  d.node_x = {0, 10, 20};
  d.node_y = {0, 0, 0};
  d.node_size_x = d.node_size_y = {1, 1, 1};
  d.pin2node = {0, 1, 2};
  d.pin_offset_x = d.pin_offset_y = {0, 0, 0};
  d.flat_net2pin = {0, 1, 2};
  d.flat_net2pin_start = {0, 3};
  d.build_maps();
  EXPECT_EQ(node_weight_criticality(d), (std::vector<double>{1, 1, 1}));
  d.pin_timing.emplace();
  d.pin_timing->driver = {-1, 0, -1};
  d.pin_timing->weight = {0, .5, 0};
  EXPECT_EQ(node_weight_criticality(d), (std::vector<double>{1.5, 1.5, 1}));
}
}  // namespace livehd::placement
