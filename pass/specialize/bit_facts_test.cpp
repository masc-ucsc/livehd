// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// bit_facts against brute force: random word-level graphs, every input value, and a bit may only be called known when it has
// that value every time.
#include "bit_facts.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "node_util.hpp"
#include "random_graphs_test.hpp"

namespace {
namespace gu = livehd::graph_util;
namespace bf = livehd::synth::bit_facts;
using livehd::random_graphs::Maker;
using livehd::random_graphs::Values;

// The bits that every value has the same, among the `width` lowest.
bf::Known always(const std::vector<int64_t>& values, int width) {
  bf::Known k{.zero = std::vector<bool>(static_cast<size_t>(width), true), .one = std::vector<bool>(static_cast<size_t>(width), true)};
  for (const auto v : values) {
    for (int i = 0; i < width; ++i) {
      (((v >> i) & 1) != 0 ? k.zero : k.one)[static_cast<size_t>(i)] = false;
    }
  }
  return k;
}

// Everything `found` says holds.
bool holds(const bf::Known& found, const bf::Known& truth) {
  for (size_t i = 0; i < found.zero.size(); ++i) {
    if ((found.zero[i] && !truth.zero[i]) || (found.one[i] && !truth.one[i])) {
      return false;
    }
  }
  return found.zero.size() == truth.zero.size();
}

std::string text(const bf::Known& k) {  // MSB first
  std::string out;
  for (size_t i = k.zero.size(); i-- > 0;) {
    out.push_back(k.zero[i] ? '0' : k.one[i] ? '1' : '?');
  }
  return out;
}

TEST(BitFacts, HoldForEveryInputOfRandomGraphs) {
  std::mt19937 random(20261229);
  std::map<Ntype_op, std::array<size_t, 3>> said, there;  // bits below the declared width that are always 0, always 1; said: found
  size_t inside = 0;
  for (int round = 0; round < 400; ++round) {
    hhds::GraphLibrary library;
    Maker make(random, library);
    const auto child = make.definition("child",
                                       {
                                           {2,           true},
                                           {3, round % 2 == 0}
    },
                                       2, 6, {});
    const auto child_cells = make.cells();
    const auto top = make.definition("top",
                                     {
                                         {3,  true},
                                         {2, false},
                                         {3,  true}
    },
                                     0, 14, {child});
    bf::Facts facts;
    for (const auto& pin : make.cells()) {
      const auto op = gu::type_op_of(pin.get_master_node());
      std::vector<int64_t> values;
      for (auto& v : make.values()) {
        values.push_back(v.of(pin));
      }
      const int bits = gu::bits_of(pin);
      for (const int width : {static_cast<int>(random() % static_cast<unsigned>(bits)) + 1, bits, bits + 3}) {
        const auto truth = always(values, width);
        const auto found = facts.known(pin, width), alone = bf::known_bits(pin, width);
        ASSERT_TRUE(holds(found, truth)) << "round " << round << " " << Ntype::get_name(op) << " found " << text(found) << " is " << text(truth);
        ASSERT_TRUE(holds(alone, truth)) << "round " << round << " " << Ntype::get_name(op) << " alone " << text(alone) << " is " << text(truth);
        ASSERT_EQ(bf::known_zero_bits(pin, width), alone.zero);
        if (width == bits) {
          for (size_t i = 0; i < found.zero.size(); ++i) {
            said[op][0] += found.zero[i];
            said[op][1] += found.one[i];
            there[op][0] += truth.zero[i];
            there[op][1] += truth.one[i];
          }
        }
      }
    }
    // Spelled out, the known bits do not change the value: also not that of a negative number.
    for (const auto& pin : make.cells()) {
      const auto spelled = bf::known_pin(*top, pin, bf::known_bits(pin, gu::bits_of(pin)));
      for (auto& v : make.values()) {
        ASSERT_EQ(v.of(spelled), v.of(pin)) << "round " << round << " " << Ntype::get_name(gu::type_op_of(pin.get_master_node()));
      }
    }
    // Inside a definition, as its instances see it: each one, and what holds in all of them.
    for (const auto& pin : child_cells) {
      const int width = gu::bits_of(pin) + 1;
      std::vector<int64_t> all;
      for (const auto& instance : make.instances()) {
        std::vector<int64_t> values;
        for (auto& v : make.values()) {
          std::map<hhds::Port_id, int64_t> in;
          for (const auto& sink : instance.inp_sorted_pins()) {
            in.emplace(sink.get_port_id(), v.of(sink.get_driver_pin()));
          }
          values.push_back(Values(in).of(pin));
        }
        const auto found = bf::Facts(instance).known(pin, width), truth = always(values, width);
        ASSERT_TRUE(holds(found, truth)) << "round " << round << " inside, found " << text(found) << " is " << text(truth);
        inside += static_cast<size_t>(std::ranges::count(found.one, true));
        all.insert(all.end(), values.begin(), values.end());
      }
      if (!make.instances().empty()) {
        const auto zero = bf::known_zero_bits(pin, width, make.instances());
        const auto truth = always(all, width);
        for (size_t i = 0; i < zero.size(); ++i) {
          ASSERT_TRUE(!zero[i] || truth.zero[i]) << "round " << round;
        }
      }
    }
  }
  // Every rule had something to say, about both polarities.
  for (const auto& [op, n] : there) {
    RecordProperty(std::string(Ntype::get_name(op)), std::format("zeros {}/{} ones {}/{}", said[op][0], n[0], said[op][1], n[1]));
    EXPECT_GT(said[op][0], 0U) << Ntype::get_name(op);
    EXPECT_GT(said[op][1], 0U) << Ntype::get_name(op);
  }
  EXPECT_EQ(there.size(), 17U);
  EXPECT_GT(inside, 0U);
}

// Not only what random graphs meet: the shapes that made netlists keep logic.
struct By_hand {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph;
  explicit By_hand(int bits) {
    auto io = library.create_io("top");
    io->add_input("d", 1);
    io->set_bits("d", static_cast<uint32_t>(bits));
    io->set_unsign("d", true);
    graph = io->create_graph();
    gu::set_ubits(graph->get_input_pin("d"), bits);
  }
  hhds::Pin_class d() const { return graph->get_input_pin("d"); }
  hhds::Pin_class constant(int64_t v) const { return gu::create_const(*graph, *Dlop::create_integer(v)); }
  hhds::Pin_class cell(Ntype_op op, int bits, bool unsign, const std::vector<hhds::Pin_class>& in) const {
    auto node = gu::create_typed_node(*graph, op);
    for (const auto& pin : in) {
      pin.connect_sink(gu::setup_sink_by_name(node, op == Ntype_op::Not ? "a" : "as"));
    }
    auto out = node.create_driver_pin(0);
    gu::set_bits(out, bits);
    unsign ? gu::set_unsign(out) : gu::set_sign(out);
    return out;
  }
};

// The inverse of a write mask: ones wherever the mask cannot be set. A Not is negative, so ones go on above its width.
TEST(BitFacts, InverseOfAMaskIsOneWhereTheMaskIsZero) {
  By_hand f(1);
  const auto mask = f.cell(Ntype_op::Mult, 6, true, {f.d(), f.constant(0b010010)});
  const auto inverse = f.cell(Ntype_op::Not, 7, false, {mask});
  EXPECT_EQ(text(bf::known_bits(inverse, 9)), "1111?11?1");
  const auto within = f.cell(Ntype_op::Xor, 6, true, {mask, f.constant(0b111111)});
  EXPECT_EQ(text(bf::known_bits(within, 8)), "001?11?1");
}

// Seven in three bits without a sign and -1 in three bits with one: the same bits, and not the same value.
TEST(BitFacts, EqualLooksAtTheSign) {
  By_hand f(3);
  const auto seven = f.cell(Ntype_op::Or, 3, true, {f.d(), f.constant(7)});
  const auto minus = f.cell(Ntype_op::Or, 3, false, {f.d(), f.constant(-1)});
  EXPECT_EQ(text(bf::known_bits(seven, 3)), text(bf::known_bits(minus, 3)));
  EXPECT_EQ(text(bf::known_bits(f.cell(Ntype_op::EQ, 1, true, {seven, minus}), 1)), "0");
  EXPECT_EQ(text(bf::known_bits(f.cell(Ntype_op::EQ, 1, true, {seven, f.constant(7)}), 1)), "1");
  EXPECT_EQ(text(bf::known_bits(f.cell(Ntype_op::EQ, 1, true, {minus, f.constant(-1)}), 1)), "1");
}

// A walk that meets itself (a combinational loop) says nothing about the loop, and what it could not finish is not remembered.
TEST(BitFacts, ALoopIsUnknown) {
  By_hand f(1);
  auto node = gu::create_typed_node(*f.graph, Ntype_op::Or);
  f.d().connect_sink(gu::setup_sink_by_name(node, "as"));
  f.constant(4).connect_sink(gu::setup_sink_by_name(node, "as"));
  const auto loop = node.create_driver_pin(0);
  gu::set_ubits(loop, 4);
  const auto back = f.cell(Ntype_op::And, 4, true, {loop, f.constant(7)});
  back.connect_sink(gu::setup_sink_by_name(node, "as"));
  bf::Facts facts;
  EXPECT_EQ(text(facts.known(back, 4)), "01??");
  EXPECT_EQ(text(facts.known(loop, 4)), "01??");
  EXPECT_EQ(text(facts.known(back, 4)), "01??");
}

// A long chain is followed as far as the limits go. The next question starts from what the ones before it found out.
TEST(BitFacts, ALongChainIsFollowedInSteps) {
  By_hand f(4);
  auto pin = f.cell(Ntype_op::And, 4, true, {f.d(), f.constant(0b0101)});
  std::vector<hhds::Pin_class> chain;
  for (int i = 0; i < 1000; ++i) {
    pin = f.cell(Ntype_op::Xor, 4, true, {pin, f.constant(0b1111)});
    chain.push_back(pin);
  }
  EXPECT_EQ(text(bf::known_bits(chain[19], 4)), "0?0?");
  EXPECT_EQ(text(bf::known_bits(chain.back(), 4)), "????");
  bf::Facts facts;
  for (const auto& link : chain) {
    static_cast<void>(facts.known(link, 4));
  }
  EXPECT_EQ(text(facts.known(chain.back(), 4)), "0?0?");
}
}  // namespace
