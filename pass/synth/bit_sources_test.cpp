// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// bit_sources and the color boundaries that use it against brute force: random word-level graphs and every input value.
#include "bit_sources.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "color_boundary.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "random_graphs_test.hpp"

namespace {
namespace gu = livehd::graph_util;
namespace bs = livehd::synth::bit_sources;
using livehd::random_graphs::Maker;
using livehd::random_graphs::Values;
using livehd::synth::trim_color_boundaries;

int64_t bit(int64_t value, int at) { return (value >> at) & 1; }

TEST(BitSources, HoldForEveryInputOfRandomGraphs) {
  std::mt19937 random(20261229);
  std::map<Ntype_op, size_t> wires;  // bits that another value has, by the cell that passes them on
  for (int round = 0; round < 400; ++round) {
    hhds::GraphLibrary library;
    Maker make(random, library);
    const auto top = make.definition("top",
                                     {
                                         {3,  true},
                                         {2, false},
                                         {3,  true}
    },
                                     0, 14, {});
    livehd::synth::bit_facts::Facts facts;
    bs::Sources sources(facts);
    for (const auto& pin : make.cells()) {
      const auto op = gu::type_op_of(pin.get_master_node());
      for (const int width : {1, gu::bits_of(pin), gu::bits_of(pin) + 3}) {
        const auto runs = sources.of(pin, width);
        int next = 0;
        for (const auto& run : runs) {
          ASSERT_EQ(run.lo, next) << "round " << round << " " << Ntype::get_name(op);
          ASSERT_GT(run.width, 0);
          next += run.width;
          for (int i = run.lo; i < next; ++i) {
            wires[op] += run.from.is_invalid() || run.from == pin ? 0 : 1;
            for (auto& v : make.values()) {
              ASSERT_EQ(bit(v.of(pin), i), run.from.is_invalid() ? run.at : bit(v.of(run.from), run.source(i)))
                  << "round " << round << " " << Ntype::get_name(op) << " bit " << i;
            }
          }
        }
        ASSERT_EQ(next, width);
      }
    }
  }
  for (const auto op : {Ntype_op::And, Ntype_op::Or, Ntype_op::Xor, Ntype_op::Mux, Ntype_op::Hotmux, Ntype_op::Concat, Ntype_op::Get_mask, Ntype_op::Set_mask,
                        Ntype_op::Sext, Ntype_op::SHL, Ntype_op::SRA}) {
    EXPECT_GT(wires[op], 0U) << Ntype::get_name(op);
  }
}

// Whatever the colors are, every output keeps its value. A constant that one run spells out can tell the next one something (a
// shift by it is wires), but that ends.
TEST(ColorBoundary, RandomColorsKeepEveryOutput) {
  std::mt19937 random(20261230);
  livehd::synth::Color_boundary_stats total;
  size_t settled = 0;
  constexpr int kRounds = 1000;
  for (int round = 0; round < kRounds; ++round) {
    hhds::GraphLibrary library;
    Maker make(random, library, false);
    const auto top = make.definition("top",
                                     {
                                         {3,  true},
                                         {2, false},
                                         {3,  true}
    },
                                     4, 16, {});
    const int colors = std::uniform_int_distribution<int>(1, 4)(random);
    for (auto node : top->body().nodes()) {
      if (!gu::is_builtin_node(node)) {
        gu::set_color(node, std::uniform_int_distribution<int>(1, colors)(random));
      }
    }
    std::vector<hhds::Pin_class> outputs;
    for (int o = 0; o < 4; ++o) {
      outputs.push_back(top->get_output_pin("o" + std::to_string(o)));
    }
    std::vector<int64_t> before;
    for (auto& v : make.values()) {
      for (const auto& o : outputs) {
        before.push_back(v.of(o.get_driver_pin()));
      }
    }
    for (int run = 0;; ++run) {
      const auto stats = trim_color_boundaries(top.get());
      if (stats.constant_values + stats.wire_values + stats.unread_values == 0) {
        settled += run <= 1 ? 1 : 0;
        break;
      }
      ASSERT_LT(run, 6) << "round " << round;
      total.add(stats);
      size_t n = 0;
      for (const auto& old : make.values()) {
        auto v = old.again();
        for (const auto& o : outputs) {
          ASSERT_EQ(v.of(o.get_driver_pin()), before[n++]) << "round " << round << " run " << run;
        }
      }
    }
  }
  EXPECT_GT(settled, size_t{kRounds} * 8 / 10);
  EXPECT_GT(total.wire_values, 0U);
  EXPECT_GT(total.constant_values, 0U);
  EXPECT_GT(total.unread_values, 0U);
}

struct Record {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph;
  Record() {
    auto io = library.create_io("top");
    for (hhds::Port_id port = 1; const auto& [name, bits] : std::map<std::string, int>{
                                     {"change", 1},
                                     { "field", 2},
                                     {   "old", 8}
    }) {
      io->add_input(name, port++);
      io->set_bits(name, static_cast<uint32_t>(bits));
      io->set_unsign(name, true);
    }
    io->add_output("chosen", 4);
    io->set_bits("chosen", 9);
    graph = io->create_graph();
    gu::set_ubits(in("change"), 1);
    gu::set_ubits(in("field"), 2);
    gu::set_ubits(in("old"), 8);
  }
  hhds::Pin_class in(const char* name) const { return graph->get_input_pin(name); }
  hhds::Pin_class made(const hhds::Node_class& node, int bits, bool unsign, int color) const {
    gu::set_color(node, color);
    auto out = node.create_driver_pin(0);
    unsign ? gu::set_ubits(out, bits) : gu::set_sbits(out, bits);
    return out;
  }
  // change ? b : a
  hhds::Pin_class choice(const hhds::Pin_class& a, const hhds::Pin_class& b, int bits, bool unsign, int color) const {
    auto mux = gu::create_typed_node(*graph, Ntype_op::Mux);
    in("change").connect_sink(gu::setup_sink_pid(mux, 0));
    a.connect_sink(gu::setup_sink_pid(mux, 1));
    b.connect_sink(gu::setup_sink_pid(mux, 2));
    const auto out = made(mux, bits, unsign, color);
    out.connect_sink(graph->get_output_pin("chosen"));
    return out;
  }
};

hhds::Pin_class arm(const hhds::Pin_class& mux, hhds::Port_id pid) { return mux.get_master_node().get_sink_pin(pid).get_driver_pin(); }

// Color 1 writes one field of a record, and color 2 chooses between the old record and the new one. Seven of the ten bits are
// the same signal on both arms, and color 2 has to see it, or it builds a mux for each of them.
TEST(ColorBoundary, TheUnchangedPartOfARecordIsReadOnce) {
  Record f;
  const auto old = f.in("old");
  const auto changed = f.made(gu::create_set_mask(*f.graph, old, f.in("field"), 3, 5), 8, true, 1);
  const auto chosen = f.choice(old, changed, 8, true, 2);

  const auto stats = trim_color_boundaries(f.graph.get());
  EXPECT_EQ(stats.wire_values, 1U);
  EXPECT_EQ(stats.wire_bits, 6U);
  EXPECT_EQ(stats.unread_bits, 6U);  // color 1 hands over the field alone
  EXPECT_EQ(arm(chosen, 1), old);
  const auto read = arm(chosen, 2);
  EXPECT_NE(read, changed);
  EXPECT_EQ(gu::color_of(read.get_master_node()), 2);
  const auto lanes = gu::concat_lanes(read.get_master_node());
  ASSERT_EQ(lanes.size(), 3U);
  EXPECT_EQ(gu::get_driver_of_sink_name(lanes[0].value.get_master_node(), "a"), old);
  EXPECT_NE(gu::get_driver_of_sink_name(lanes[1].value.get_master_node(), "a"), old);
  EXPECT_EQ(gu::get_driver_of_sink_name(lanes[2].value.get_master_node(), "a"), old);
  EXPECT_EQ(trim_color_boundaries(f.graph.get()).wire_values, 0U);
}

// The color that holds the old record gets the new one back from another color.
TEST(ColorBoundary, ABitThatComesBackIsReadWhereItIsMade) {
  Record f;
  const auto made = [&] {
    auto node = gu::create_typed_node(*f.graph, Ntype_op::Not);
    f.in("old").connect_sink(gu::setup_sink_by_name(node, "a"));
    return f.made(node, 9, false, 2);
  }();
  const auto changed = f.made(gu::create_set_mask(*f.graph, made, f.in("field"), 0, 2), 9, false, 1);
  const auto chosen = f.choice(f.in("old"), changed, 9, false, 2);
  EXPECT_EQ(trim_color_boundaries(f.graph.get()).wire_bits, 6U);  // the highest bit is 1, because `old` has no sign
  const auto read = arm(chosen, 2);
  EXPECT_NE(read, changed);
  EXPECT_FALSE(gu::is_unsign(read));
  EXPECT_EQ(gu::bits_of(read), 9);
}

// The copies of a sign are one signal too.
TEST(ColorBoundary, TheCopiesOfASignAreOneBit) {
  Record f;
  auto node = gu::create_typed_node(*f.graph, Ntype_op::Sext);
  f.in("field").connect_sink(gu::setup_sink_by_name(node, "a"));
  gu::create_const(*f.graph, *Dlop::create_integer(2)).connect_sink(gu::setup_sink_by_name(node, "b"));
  const auto wide = f.made(node, 8, false, 1);
  const auto chosen = f.choice(f.in("old"), wide, 8, false, 2);
  EXPECT_EQ(trim_color_boundaries(f.graph.get()).wire_values, 1U);
  livehd::synth::bit_facts::Facts facts;
  const auto runs = bs::Sources(facts).of(arm(chosen, 2), 8);
  ASSERT_EQ(runs.size(), 2U);
  EXPECT_EQ(runs[1].from, f.in("field"));
  EXPECT_EQ(runs[1].at, 1);
  EXPECT_TRUE(runs[1].repeat);
}

// Also where no reader looks at the bit itself: six copies would cross as six signals.
TEST(ColorBoundary, OnlyTheCopiesOfASignAreRead) {
  Record f;
  auto node = gu::create_typed_node(*f.graph, Ntype_op::Sext);
  f.in("field").connect_sink(gu::setup_sink_by_name(node, "a"));
  gu::create_const(*f.graph, *Dlop::create_integer(2)).connect_sink(gu::setup_sink_by_name(node, "b"));
  const auto wide = f.made(node, 8, false, 1);
  const auto high = f.made(gu::create_get_mask(*f.graph, wide, 2, 8), 6, true, 2);
  f.choice(f.in("old"), high, 8, true, 2);
  const auto stats = trim_color_boundaries(f.graph.get());
  EXPECT_EQ(stats.wire_values, 1U);
  EXPECT_EQ(stats.wire_bits, 6U);
  EXPECT_NE(gu::get_driver_of_sink_name(high.get_master_node(), "a"), wide);
}

// One reader needs nothing: a value that only passes through is read from the color that passes it on, as before.
TEST(ColorBoundary, ABitThatArrivesOnceStays) {
  Record f;
  const auto changed = f.made(gu::create_set_mask(*f.graph, f.in("old"), f.in("field"), 3, 5), 8, true, 1);
  const auto flipped = [&] {
    auto node = gu::create_typed_node(*f.graph, Ntype_op::Not);
    changed.connect_sink(gu::setup_sink_by_name(node, "a"));
    return f.made(node, 9, false, 2);
  }();
  EXPECT_EQ(trim_color_boundaries(f.graph.get()).wire_values, 0U);
  EXPECT_EQ(gu::get_driver_of_sink_name(flipped.get_master_node(), "a"), changed);
}
}  // namespace
