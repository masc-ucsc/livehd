// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "blast.hpp"
#include "gtest/gtest.h"
#include "lnet_ops.hpp"

namespace {
namespace gu = livehd::graph_util;
using Bit = uint8_t;
struct Bit_ops {
  Bit zero() { return 0; }
  Bit one() { return 1; }
  Bit inv(Bit a) { return !a; }
  Bit and_(Bit a, Bit b) { return a && b; }
  Bit or_(Bit a, Bit b) { return a || b; }
  Bit xor_(Bit a, Bit b) { return a != b; }
  Bit mux(Bit s, Bit t, Bit f) { return s ? t : f; }
};

void check_mux(std::vector<uint64_t> indices, int selector_bits, bool constant_selector) {
  hhds::GraphLibrary library;
  auto io = library.create_io("mux");
  io->add_input("sel", 1);
  io->set_bits("sel", selector_bits);
  io->set_unsign("sel", true);
  for (size_t i = 0; i < indices.size(); ++i) {
    const auto name = "data" + std::to_string(i);
    io->add_input(name, i + 2);
    io->set_bits(name, 1);
    io->set_unsign(name, true);
  }
  auto graph = io->create_graph();
  auto sel = graph->get_input_pin("sel");
  gu::set_ubits(sel, selector_bits);
  std::vector<hhds::Pin_class> data;
  for (size_t i = 0; i < indices.size(); ++i) {
    data.push_back(graph->get_input_pin("data" + std::to_string(i)));
    gu::set_ubits(data.back(), 1);
  }
  const auto mask = (uint64_t{1} << selector_bits) - 1;
  std::vector<uint64_t> selectors;
  if (selector_bits > 32) {
    selectors = {0, 1, 2, uint64_t{1} << 32, (uint64_t{1} << 32) | 1};
  } else {
    for (uint64_t i = 0; i <= mask; ++i) {
      selectors.push_back(i);
    }
  }
  for (const auto selector : selectors) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Mux);
    const auto control = constant_selector ? gu::create_const(*graph, *Dlop::create_integer(selector)) : sel;
    if (constant_selector) {
      gu::set_ubits(control, selector_bits);
    }
    gu::setup_sink_pid(node, 0).connect_driver(control);
    for (size_t i = 0; i < indices.size(); ++i) {
      gu::setup_sink_pid(node, indices[i] + 1).connect_driver(data[i]);
    }
    gu::set_ubits(node.create_driver_pin(0), 1);
    for (uint32_t values = 0; values < (1U << indices.size()); ++values) {
      const auto read = [&](hhds::Pin_class pin, int bit) -> Bit {
        if (pin == control) {
          return (selector >> bit) & 1U;
        }
        for (size_t i = 0; i < data.size(); ++i) {
          if (pin == data[i]) {
            const bool reachable = indices.size() == 2 && indices[0] == 0 && indices[1] == 1 ? i == (selector != 0) : indices[i] == selector;
            if (constant_selector) {
              EXPECT_TRUE(reachable) << "unreachable constant arm was demanded";
            }
            return (values >> i) & 1U;
          }
        }
        ADD_FAILURE() << "unexpected input";
        return 0;
      };
      bool expected = false;
      for (size_t i = 0; i < indices.size(); ++i) {
        const bool selected = indices.size() == 2 && indices[0] == 0 && indices[1] == 1 ? i == (selector != 0) : indices[i] == selector;
        expected |= selected && ((values >> i) & 1U);
      }
      {
        Bit_ops ops;
        livehd::synth::Blast_options options;
        std::vector<Bit> output(1);
        livehd::partition::Region_body body;
        absl::flat_hash_set<hhds::Node_class> region{node};
        const auto refuse = [](hhds::Node_class, std::string_view, std::string_view, std::string_view message, std::string_view, hhds::Pin_class = {},
                               std::string_view = {}) { ADD_FAILURE() << message; };
        const auto refuse_shift = [](const auto&...) { ADD_FAILURE() << "unexpected shift refusal"; };
        livehd::synth::blast_comb(node, 1, output, ops, read, options, body, region, refuse, refuse_shift);
        EXPECT_EQ(output[0], expected) << "selector=" << selector << " data=" << values;
      }
    }
  }
}

TEST(BlastMux, PreservesDenseSparseUnreachableAndWidePredicateSemantics) {
  for (bool constant : {false, true}) {
    check_mux({0, 1, 2, 3}, 2, constant);
    check_mux({0, 2, 5, 7}, 3, constant);
    check_mux({0, 1, 4, 5}, 2, constant);  // two bits never select the last two: the case item 4 or 5 matches none of their values
    check_mux({0, 1}, 4, constant);
    check_mux({0, 1, 2}, 40, constant);
  }
}

// A Hotmux's controls are one-hot by contract. When two are active anyway, the
// blaster ORs the active arms' values: each output bit is the OR over the arms of
// (control AND value bit). `lhd sim` and the Lean simulators take the FIRST
// active arm instead (lhd/tests/lhd_sim_hotmux_overlap_test.sh,
// pass/lean/Exporter/Frontend/scripts/hotmux_overlap_oracle.sh). This records
// the blaster's answer, so a change to either side is seen.
TEST(BlastMux, HotmuxWithTwoActiveArmsOrsTheirValues) {
  hhds::GraphLibrary library;
  auto io = library.create_io("hot");
  const std::array<std::pair<const char*, int>, 5> ports{
      {{"p", 1}, {"q", 1}, {"a", 4}, {"b", 4}, {"c", 4}}
  };
  for (size_t i = 0; i < ports.size(); ++i) {
    io->add_input(ports[i].first, static_cast<int>(i) + 1);
    io->set_bits(ports[i].first, ports[i].second);
    io->set_unsign(ports[i].first, true);
  }
  auto graph = io->create_graph();
  auto pin = [&](const char* name) {
    auto p = graph->get_input_pin(name);
    for (const auto& [port, bits] : ports) {
      if (std::string_view{port} == name) {
        gu::set_ubits(p, bits);
      }
    }
    return p;
  };
  const auto p = pin("p"), q = pin("q"), a = pin("a"), b = pin("b"), c = pin("c");
  // (p, a), (q, b), then the default c.
  auto hot = gu::create_typed_node(*graph, Ntype_op::Hotmux);
  gu::setup_sink_pid(hot, 0).connect_driver(p);
  gu::setup_sink_pid(hot, 1).connect_driver(a);
  gu::setup_sink_pid(hot, 2).connect_driver(q);
  gu::setup_sink_pid(hot, 3).connect_driver(b);
  gu::setup_sink_pid(hot, 4).connect_driver(c);
  gu::set_ubits(hot.create_driver_pin(0), 4);

  constexpr int va = 5, vb = 9, vc = 7;
  for (int pv : {0, 1}) {
    for (int qv : {0, 1}) {
      const auto read = [&](hhds::Pin_class in, int bit) -> Bit {
        const int value = in == p ? pv : in == q ? qv : in == a ? va : in == b ? vb : in == c ? vc : -1;
        if (value < 0) {
          ADD_FAILURE() << "unexpected input";
          return 0;
        }
        return (value >> bit) & 1;
      };
      Bit_ops ops;
      std::vector<Bit> output(4);
      livehd::partition::Region_body body;
      absl::flat_hash_set<hhds::Node_class> region{hot};
      const auto refuse = [](hhds::Node_class, std::string_view, std::string_view, std::string_view message, std::string_view, hhds::Pin_class = {},
                             std::string_view = {}) { ADD_FAILURE() << message; };
      const auto refuse_shift = [](const auto&...) { ADD_FAILURE() << "unexpected shift refusal"; };
      livehd::synth::blast_comb(hot, 4, output, ops, read, {}, body, region, refuse, refuse_shift);
      int got = 0;
      for (int bit = 0; bit < 4; ++bit) {
        got |= output[bit] << bit;
      }
      const int expected = pv && qv ? (va | vb) : pv ? va : qv ? vb : vc;
      EXPECT_EQ(got, expected) << "p=" << pv << " q=" << qv;
    }
  }
  EXPECT_EQ(va | vb, 13) << "the overlap case tells OR (13) from the first arm (5) and the second (9)";
}

// Two-arm Muxes over eight-bit words, lowered in the order they were made.
struct Mux_tree {
  static constexpr int kBits = 8;
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::GraphIO> io = library.create_io("tree");
  std::shared_ptr<hhds::Graph> graph;
  std::vector<hhds::Pin_class> inputs;
  std::vector<hhds::Node_class> muxes;

  // The first inputs are selectors, the others are words.
  Mux_tree(int selectors, int words) {
    for (int i = 0; i < selectors + words; ++i) {
      io->add_input("i" + std::to_string(i), i + 1);
      io->set_bits("i" + std::to_string(i), i < selectors ? 1 : kBits);
      io->set_unsign("i" + std::to_string(i), true);
    }
    graph = io->create_graph();
    for (int i = 0; i < selectors + words; ++i) {
      inputs.push_back(graph->get_input_pin("i" + std::to_string(i)));
      gu::set_ubits(inputs.back(), i < selectors ? 1 : kBits);
    }
  }
  hhds::Pin_class mux(const hhds::Pin_class& sel, const hhds::Pin_class& no, const hhds::Pin_class& yes) {
    auto node = gu::create_typed_node(*graph, Ntype_op::Mux);
    gu::setup_sink_pid(node, 0).connect_driver(sel);
    gu::setup_sink_pid(node, 1).connect_driver(no);
    gu::setup_sink_pid(node, 2).connect_driver(yes);
    gu::set_ubits(node.create_driver_pin(0), kBits);
    muxes.push_back(node);
    return node.create_driver_pin(0);
  }

  struct Result {
    livehd::synth::Lnet net;  // hashed; the outputs are the bits of the last Mux, then those of `seen`
    bool word_select = false;
    [[nodiscard]] size_t gates() const {
      size_t n = 0;
      for (livehd::synth::Lid i = 0; i < net.size(); ++i) {
        n += net.fanin_count(i) == 2 ? 1 : 0;
      }
      return n;
    }
    // The words of the outputs for one value per input.
    [[nodiscard]] std::vector<int> run(const std::vector<int>& values) const {
      std::vector<bool> value(net.size());
      for (livehd::synth::Lid i = 0; i < net.size(); ++i) {
        if (net.kind(i) == livehd::synth::Lnet::Kind::source) {
          const auto& name = net.inputs()[net.source_index(i)].name;  // input.bit
          const auto dot = name.find('.');
          value[i] = values[std::stoi(name.substr(0, dot))] >> std::stoi(name.substr(dot + 1)) & 1;
        } else {
          uint32_t x = 0;
          for (uint32_t k = 0; k < net.fanin_count(i); ++k) {
            x |= static_cast<uint32_t>(value[net.fanin(i, k)]) << k;
          }
          value[i] = net.eval(i, x);
        }
      }
      std::vector<int> words(net.outputs().size() / kBits);
      for (size_t i = 0; i < net.outputs().size(); ++i) {
        words[i / kBits] |= static_cast<int>(value[net.outputs()[i].node]) << (i % kBits);
      }
      return words;
    }
  };
  Result lower(bool decoded, std::optional<hhds::Pin_class> seen = {}) {
    livehd::synth::Lnet raw;
    livehd::synth::Lnet_ops ops(raw);
    absl::flat_hash_map<hhds::Pin_class, std::vector<livehd::synth::Lid>> slots;
    livehd::synth::Region_view<livehd::synth::Lid> view;
    view.observed = [&](const hhds::Pin_class& pin) { return seen && pin == *seen; };
    Result result;
    const auto read = [&](const hhds::Pin_class& pin, int bit) {
      if (pin.is_const()) {
        return gu::const_of(pin).is_known_zero() ? ops.zero() : ops.one();
      }
      auto& known = slots[pin];
      if (known.empty()) {
        known.assign(kBits, livehd::synth::Lnet::kNone);
      }
      if (known[bit] == livehd::synth::Lnet::kNone) {
        const auto at = std::ranges::find(inputs, pin) - inputs.begin();
        EXPECT_LT(at, std::ssize(inputs)) << "a Mux is read before it is lowered";
        known[bit] = raw.add_input(std::format("{}.{}", at, bit));
      }
      return known[bit];
    };
    const auto refuse = [](hhds::Node_class, std::string_view, std::string_view, std::string_view message, std::string_view, hhds::Pin_class = {},
                           std::string_view = {}) { ADD_FAILURE() << message; };
    const auto refuse_shift = [](const auto&...) { ADD_FAILURE() << "unexpected shift refusal"; };
    const absl::flat_hash_set<hhds::Node_class> region(muxes.begin(), muxes.end());
    for (const auto& node : muxes) {
      std::vector<livehd::synth::Lid> out(kBits);
      livehd::synth::blast_comb(node, kBits, out, ops, read, {.decoded_muxes = decoded}, {}, region, refuse, refuse_shift, false, &view);
      slots[node.create_driver_pin(0)] = std::move(out);
    }
    for (const auto& pin : seen ? std::vector{muxes.back().create_driver_pin(0), *seen} : std::vector{muxes.back().create_driver_pin(0)}) {
      for (int bit = 0; bit < kBits; ++bit) {
        raw.add_output(slots[pin][bit], std::format("o{}", raw.outputs().size()));
      }
    }
    result.word_select = view.word_select;
    result.net = std::move(*livehd::synth::strash(raw));
    return result;
  }
};

TEST(BlastMux, DecodesTheNumberOfAWordOnce) {
  for (const bool shared : {false, true}) {  // something else reads a Mux in the middle of the tree
    Mux_tree tree(3, 8);
    std::vector<hhds::Pin_class> level(tree.inputs.begin() + 3, tree.inputs.end());
    hhds::Pin_class middle;
    for (int bit = 0; bit < 3; ++bit) {
      std::vector<hhds::Pin_class> next;
      for (size_t i = 0; i < level.size(); i += 2) {
        next.push_back(tree.mux(tree.inputs[bit], level[i], level[i + 1]));
      }
      middle = bit == 0 ? next[1] : middle;
      level = std::move(next);
    }
    const auto seen = shared ? std::optional{middle} : std::nullopt;
    const auto plain = tree.lower(false, seen), decoded = tree.lower(true, seen);
    EXPECT_TRUE(plain.word_select);
    // One AND per word and bit instead of two per Mux, beside a decoder of 12 gates.
    EXPECT_LT(decoded.gates(), plain.gates());
    for (int number = 0; number < 8; ++number) {
      std::vector<int> values{number & 1, number >> 1 & 1, number >> 2};
      for (int word = 0; word < 8; ++word) {
        values.push_back((37 * word + 11 * number + 5) & 255);
      }
      std::vector<int> expected{values[3 + number]};
      if (shared) {
        expected.push_back(values[3 + 2 + (number & 1)]);
      }
      EXPECT_EQ(plain.run(values), expected);
      EXPECT_EQ(decoded.run(values), expected);
    }
  }
}

TEST(BlastMux, DoesNotDecodeAPartialTreeWhenAPriorityChainIsDeep) {
  Mux_tree chain(1, 2);
  auto out = chain.inputs[1];
  for (int i = 0; i < 256; ++i) {
    out = chain.mux(chain.inputs[0], chain.inputs[2], out);
  }
  const auto lowered = chain.lower(true);
  EXPECT_FALSE(lowered.word_select);
  EXPECT_EQ(lowered.run({0, 12, 34}), std::vector<int>{34});
  EXPECT_EQ(lowered.run({1, 12, 34}), std::vector<int>{12});
}

TEST(BlastMux, KeepsAPriorityChainAndSkipsUnreachableWords) {
  Mux_tree chain(4, 5);
  auto out = chain.inputs[8];
  for (int i = 3; i >= 0; --i) {
    out = chain.mux(chain.inputs[i], out, chain.inputs[4 + i]);
  }
  const auto plain = chain.lower(false), decoded = chain.lower(true);
  EXPECT_FALSE(plain.word_select);
  EXPECT_EQ(decoded.net.size(), plain.net.size());

  // The highest bit of the number is the constant 0, so the other half of the words is never read.
  Mux_tree half(2, 8);
  std::vector<hhds::Pin_class> level(half.inputs.begin() + 2, half.inputs.end());
  for (int bit = 0; bit < 2; ++bit) {
    std::vector<hhds::Pin_class> next;
    for (size_t i = 0; i < level.size(); i += 2) {
      next.push_back(half.mux(half.inputs[bit], level[i], level[i + 1]));
    }
    level = std::move(next);
  }
  half.mux(gu::create_const(*half.graph, *Dlop::create_integer(0)), level[0], level[1]);
  const auto lowered = half.lower(true);
  EXPECT_TRUE(lowered.word_select);
  for (int number = 0; number < 4; ++number) {
    EXPECT_EQ(lowered.run({number & 1, number >> 1, 10, 20, 30, 40, 50, 60, 70, 80}), std::vector<int>{10 * (number + 1)});
  }
}
}  // namespace
