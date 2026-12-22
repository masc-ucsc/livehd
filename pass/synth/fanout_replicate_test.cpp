// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <string>
#include <vector>

#include "fanout_budget.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "register_replicate.hpp"

namespace livehd::synth {
namespace {

namespace gu = livehd::graph_util;

constexpr hhds::Port_id kClk = 1, kSel = 2, kA = 3, kB = 4, kOut0 = 10;
constexpr int kWidth = 16;
constexpr int kReaders = 4;

hhds::Port_id sink_pid(Ntype_op op, const char* name) { return static_cast<hhds::Port_id>(Ntype::get_sink_pid(op, name)); }

// A one-bit register `sel` whose Q selects kReaders 16-bit muxes (16 loads each), each followed by
// `tail` adders on the way to an output.
struct Fixture {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::GraphIO> io;
  std::shared_ptr<hhds::Graph> graph;
  hhds::Node_class flop;
  std::vector<hhds::Node_class> muxes;

  explicit Fixture(int tail, int head = 0, const char* name = "top") {
    io = library.create_io(name);
    io->add_input("clk", kClk);
    io->add_input("s", kSel);
    io->add_input("a", kA);
    io->add_input("b", kB);
    io->set_bits("clk", 1);
    io->set_bits("s", 1);
    io->set_bits("a", kWidth);
    io->set_bits("b", kWidth);
    for (int i = 0; i < kReaders; ++i) {
      const auto port = "y" + std::to_string(i);
      io->add_output(port, static_cast<hhds::Port_id>(kOut0 + i));
      io->set_bits(port, kWidth);
    }
    for (const char* port : {"clk", "s", "a", "b"}) {
      io->set_unsign(port, true);
    }
    graph = io->create_graph();

    // D: `head` adders deep (a sum reduced to its low bit) or the input itself.
    hhds::Pin_class d = graph->get_input_pin("s");
    if (head > 0) {
      hhds::Pin_class v = graph->get_input_pin("a");
      for (int i = 0; i < head; ++i) {
        v = sum(v, graph->get_input_pin("b"));
      }
      auto low = gu::create_typed_node(*graph, Ntype_op::Get_mask, 1);
      v.connect_sink(gu::setup_sink_pid(low, sink_pid(Ntype_op::Get_mask, "a")));
      gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(low, sink_pid(Ntype_op::Get_mask, "mask")));
      d = low.create_driver_pin(0);
      gu::set_unsign(d);
    }
    flop = gu::create_typed_node(*graph, Ntype_op::Flop, 1);
    gu::set_unsign(flop.create_driver_pin(0));
    gu::set_color(flop, 1);
    d.connect_sink(gu::setup_sink_pid(flop, sink_pid(Ntype_op::Flop, "din")));
    graph->get_input_pin("clk").connect_sink(gu::setup_sink_pid(flop, sink_pid(Ntype_op::Flop, "clock_pin")));

    for (int i = 0; i < kReaders; ++i) {
      auto mux = gu::create_typed_node(*graph, Ntype_op::Mux, kWidth);
      gu::set_unsign(mux.create_driver_pin(0));
      gu::set_color(mux, 1);
      flop.create_driver_pin(0).connect_sink(gu::setup_sink_pid(mux, 0));
      graph->get_input_pin("a").connect_sink(gu::setup_sink_pid(mux, 1));
      graph->get_input_pin("b").connect_sink(gu::setup_sink_pid(mux, 2));
      muxes.push_back(mux);
      hhds::Pin_class v = mux.create_driver_pin(0);
      for (int k = 0; k < tail; ++k) {
        v = sum(v, graph->get_input_pin("a"));
      }
      v.connect_sink(graph->get_output_pin("y" + std::to_string(i)));
    }
  }

  hhds::Pin_class sum(const hhds::Pin_class& x, const hhds::Pin_class& y) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Sum, kWidth);
    gu::set_unsign(node.create_driver_pin(0));
    gu::set_color(node, 1);
    x.connect_sink(gu::setup_sink_pid(node, 0));
    y.connect_sink(gu::setup_sink_pid(node, 0));
    return node.create_driver_pin(0);
  }

  [[nodiscard]] std::vector<hhds::Node_class> flops() const {
    std::vector<hhds::Node_class> out;
    for (auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Flop) {
        out.push_back(node);
      }
    }
    return out;
  }

  // The register driving each mux select.
  [[nodiscard]] std::vector<hhds::Node_class> select_drivers() const {
    std::vector<hhds::Node_class> out;
    for (const auto& mux : muxes) {
      out.push_back(gu::get_driver_of_sink_name(mux, "s").get_master_node());
    }
    return out;
  }
};

TEST(FanoutWaterLevel, FitsOrOneGroupIsUncapped) {
  EXPECT_EQ(fanout_water_level({30}, 16), 0U);
  EXPECT_EQ(fanout_water_level({6, 6, 4}, 16), 0U);
  EXPECT_EQ(fanout_water_level({}, 16), 0U);
}

TEST(FanoutWaterLevel, SmallGroupsKeepWhatTheyAsk) {
  EXPECT_EQ(fanout_water_level({10, 10}, 16), 8U);
  EXPECT_EQ(fanout_water_level({2, 30, 30}, 16), 7U);                   // 2 + 7 + 7 = 16
  EXPECT_EQ(fanout_water_level(std::vector<uint64_t>(20, 1), 16), 1U);  // never below one slot
}

TEST(CrossingFanoutShare, PrimaryInputKeepsTheWholeCap) {
  Fixture f(/*tail=*/1);
  Instance_index none;
  const auto share = crossing_fanout_share(f.graph.get(), f.graph->get_input_pin("a"), 16, none);
  EXPECT_EQ(share.cap, 0U);
}

TEST(CrossingFanoutShare, SplitsTheCapAcrossReadingColors) {
  Fixture f(/*tail=*/1);
  for (int i = 0; i < kReaders; ++i) {
    gu::set_color(f.muxes[i], 2 + (i % 2));  // two reading colors, 32 loads each
  }
  Instance_index none;
  const auto share = crossing_fanout_share(f.graph.get(), f.flop.create_driver_pin(0), 16, none);
  EXPECT_EQ(share.groups, 2U);
  EXPECT_EQ(share.receivers, 2U);
  EXPECT_EQ(share.loads, 64U);
  EXPECT_EQ(share.cap, 8U);
}

TEST(CrossingFanoutShare, LocalReadersDoNotTurnASingleCrossingIntoABroadcast) {
  Fixture f(/*tail=*/1);
  Instance_index none;
  const auto q = f.flop.create_driver_pin(0);
  EXPECT_EQ(crossing_fanout_share(f.graph.get(), q, 4, none).receivers, 0U);
  gu::set_color(f.muxes[0], 2);
  gu::set_color(f.muxes[1], 2);
  EXPECT_EQ(crossing_fanout_share(f.graph.get(), q, 4, none).receivers, 1U);
  gu::set_color(f.muxes[2], 3);
  EXPECT_EQ(crossing_fanout_share(f.graph.get(), q, 4, none).receivers, 2U);
}

TEST(CrossingFanoutShare, NetsOfTwoGraphsWithTheSamePinIdKeepTheirOwnShare) {
  Fixture one(/*tail=*/1), two(/*tail=*/1, /*head=*/0, "two");
  gu::set_color(one.muxes[0], 2);
  gu::set_color(two.muxes[0], 2);
  gu::set_color(two.muxes[1], 3);
  const auto q1 = one.flop.create_driver_pin(0), q2 = two.flop.create_driver_pin(0);
  ASSERT_EQ(q1, q2);
  Instance_index none;
  Fanout_shares shares;
  EXPECT_EQ(shares.of(one.graph.get(), q1, none).receivers, 1U);
  EXPECT_EQ(shares.of(two.graph.get(), q2, none).receivers, 2U);
}

TEST(RegisterReplicate, OffByDefault) {
  Fixture f(/*tail=*/4);
  const auto stats = replicate_registers(f.graph.get(), {});
  EXPECT_EQ(stats.copies, 0U);
  EXPECT_EQ(f.flops().size(), 1U);
}

TEST(RegisterReplicate, ReplicatesAQCriticalRegister) {
  Fixture f(/*tail=*/4);
  const auto stats = replicate_registers(f.graph.get(), {.copies = 3, .max_fanout = 16});
  EXPECT_EQ(stats.candidates, 1U);
  EXPECT_EQ(stats.registers, 1U);
  EXPECT_EQ(stats.copies, 3U);
  EXPECT_EQ(stats.crossing, 0U);
  ASSERT_EQ(f.flops().size(), 4U);
  // Every copy reads the same D and clock, and each mux reads a different one.
  for (const auto& node : f.flops()) {
    EXPECT_EQ(gu::get_driver_of_sink_name(node, "din"), f.graph->get_input_pin("s"));
    EXPECT_EQ(gu::get_driver_of_sink_name(node, "clock_pin"), f.graph->get_input_pin("clk"));
    EXPECT_EQ(gu::node_color_of(node), 1);
  }
  const auto drivers = f.select_drivers();
  ASSERT_EQ(drivers.size(), static_cast<size_t>(kReaders));
  for (size_t i = 0; i < drivers.size(); ++i) {
    for (size_t j = i + 1; j < drivers.size(); ++j) {
      EXPECT_NE(drivers[i], drivers[j]);
    }
  }
}

TEST(RegisterReplicate, LeavesARegisterWhoseDIsDeeper) {
  Fixture f(/*tail=*/0, /*head=*/6);
  const auto stats = replicate_registers(f.graph.get(), {.copies = 3, .max_fanout = 16});
  EXPECT_EQ(stats.candidates, 1U);
  EXPECT_EQ(stats.not_critical, 1U);
  EXPECT_EQ(stats.copies, 0U);
  EXPECT_EQ(f.flops().size(), 1U);
}

TEST(RegisterReplicate, ARegisterUnderTheCapStays) {
  Fixture f(/*tail=*/4);
  const auto stats = replicate_registers(f.graph.get(), {.copies = 3, .max_fanout = 64});
  EXPECT_EQ(stats.candidates, 0U);
  EXPECT_EQ(f.flops().size(), 1U);
}

TEST(RegisterReplicate, ACopyMovesIntoEachReadingColor) {
  Fixture f(/*tail=*/4);
  for (int i = 0; i < kReaders; ++i) {
    gu::set_color(f.muxes[i], 2 + (i % 2));
  }
  const auto stats = replicate_registers(f.graph.get(), {.copies = 3, .max_fanout = 16});
  EXPECT_EQ(stats.registers, 1U);
  EXPECT_GE(stats.crossing, 1U);
  // Every register now drives the select of muxes in one color only, and a moved copy lives in that color.
  absl::flat_hash_map<hhds::Node_class, int32_t> color_of_reader;
  const auto drivers = f.select_drivers();
  for (int i = 0; i < kReaders; ++i) {
    const auto [it, added] = color_of_reader.try_emplace(drivers[i], gu::node_color_of(f.muxes[i]));
    EXPECT_EQ(it->second, gu::node_color_of(f.muxes[i]));
  }
  for (const auto& [reg, color] : color_of_reader) {
    if (reg != f.flop) {
      EXPECT_EQ(gu::node_color_of(reg), color);
    }
  }
}

}  // namespace
}  // namespace livehd::synth
