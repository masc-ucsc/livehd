// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "input_support.hpp"

#include <algorithm>
#include <cstdint>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "gtest/gtest.h"

namespace livehd::synth {
namespace {

using Net = Cell_netlist;

struct Input_support_test : testing::Test {
  Cell_library library;
  uint32_t zero = library.add({"_const0_", {}, "Y", 0, 0});
  uint32_t one = library.add({"_const1_", {}, "Y", 0, ~uint64_t{0}});
  uint32_t inv = library.add({"INV", {"A"}, "Y", 1, Lnet::kNot});
  uint32_t buf = library.add({"BUF", {"A"}, "Y", 2, Lnet::kVar0});
  uint32_t and2 = library.add({
      "AND2", {"A", "B"},
       "Y", 3, Lnet::kAnd2
  });
  uint32_t or2 = library.add({
      "OR2", {"A", "B"},
       "Y", 3, Lnet::kOr2
  });
  uint32_t xor2 = library.add({
      "XOR2", {"A", "B"},
       "Y", 5, Lnet::kXor2
  });
  uint32_t mux2 = library.add({
      "MUX2", {"A", "B", "S"},
       "Y", 6, 0xCACACACACACACACAULL
  });  // S ? B : A

  Lnet logic;
  Net net;

  Input_support_test() { library.set_inverter(inv); }

  Lid input(const std::string& name) {
    const auto s = static_cast<uint32_t>(net.signals.size());
    net.signals.push_back({Net::Kind::source, static_cast<uint32_t>(net.sources.size())});
    net.sources.push_back(s);
    return logic.add_input(name);
  }
  uint32_t cell(uint32_t type, std::vector<uint32_t> fanins) {
    const auto s = static_cast<uint32_t>(net.signals.size());
    net.signals.push_back({Net::Kind::cell, static_cast<uint32_t>(net.cells.size())});
    net.cells.push_back({type, std::move(fanins), s});
    return s;
  }
  void output(Lid node, uint32_t signal) {
    logic.add_output(node, "o" + std::to_string(net.outputs.size()));
    net.outputs.push_back(signal);
  }

  [[nodiscard]] bool value(uint32_t s, uint64_t row) const {
    const auto& signal = net.signals.at(s);
    if (signal.kind != Net::Kind::cell) {
      return ((row >> signal.index) & 1U) != 0;
    }
    const auto& c = net.cells.at(signal.index);
    EXPECT_EQ(c.output, s);
    unsigned pins = 0;
    for (size_t p = 0; p < c.fanins.size(); ++p) {
      pins |= static_cast<unsigned>(value(c.fanins[p], row)) << p;
    }
    return library.type(c.type).evaluate(pins);
  }
  [[nodiscard]] bool source_value(Lid n, uint64_t row) const {
    if (logic.kind(n) == Lnet::Kind::source) {
      return ((row >> logic.source_index(n)) & 1U) != 0;
    }
    uint32_t pins = 0;
    for (uint32_t p = 0; p < logic.fanin_count(n); ++p) {
      pins |= static_cast<uint32_t>(source_value(logic.fanin(n, p), row)) << p;
    }
    return logic.eval(n, pins);
  }
  void reads(uint32_t s, std::set<uint32_t>& into) const {
    const auto& signal = net.signals.at(s);
    if (signal.kind != Net::Kind::cell) {
      into.insert(signal.index);
      return;
    }
    for (const auto f : net.cells.at(signal.index).fanins) {
      reads(f, into);
    }
  }
  [[nodiscard]] std::set<uint32_t> reads(size_t o) const {
    std::set<uint32_t> into;
    reads(net.outputs.at(o), into);
    return into;
  }
  void expect_same_function() const {
    for (uint64_t row = 0; row < (uint64_t{1} << net.sources.size()); ++row) {
      for (size_t o = 0; o < net.outputs.size(); ++o) {
        ASSERT_EQ(value(net.outputs[o], row), source_value(logic.outputs()[o].node, row)) << "output " << o << " row " << row;
      }
    }
  }
  [[nodiscard]] double area() const {
    double sum = 0;
    for (const auto& c : net.cells) {
      sum += library.type(c.type).area;
    }
    return sum;
  }
};

TEST_F(Input_support_test, LeavesANetlistThatKeepsTheRule) {
  const auto a = input("a"), b = input("b"), x = input("x");
  output(logic.add_lut({a, b}, Lnet::kAnd2), cell(and2, {0, 1}));
  output(logic.add_lut({b, x}, Lnet::kOr2), cell(or2, {1, 2}));
  const auto stats = restore_input_support(logic, library, net);
  EXPECT_EQ(stats.outputs, 0u);
  EXPECT_EQ(net.cells.size(), 2u);
}

// o0 = a & b is written as x ? a & b : b & a, and the select is also a real input of o1.
TEST_F(Input_support_test, CutsAFalsePathAndKeepsTheRealOne) {
  const auto a = input("a"), b = input("b"), x = input("x");
  const auto both = logic.add_lut({a, b}, Lnet::kAnd2);
  const auto left = cell(and2, {0, 1}), right = cell(and2, {1, 0}), pick = cell(mux2, {left, right, 2});
  output(both, pick);
  output(logic.add_lut({both, x}, Lnet::kXor2), cell(xor2, {pick, 2}));
  const auto stats = restore_input_support(logic, library, net);
  EXPECT_EQ(stats.outputs, 1u);
  EXPECT_EQ(stats.pairs, 1u);
  EXPECT_EQ(stats.unrepaired, 0u);
  EXPECT_EQ(reads(0), (std::set<uint32_t>{0, 1}));
  EXPECT_EQ(reads(1), (std::set<uint32_t>{0, 1, 2}));
  EXPECT_EQ(net.cells.size(), 4u);  // the output is one of the two gates that were there
  EXPECT_EQ(stats.added, 0u);
  expect_same_function();
}

TEST_F(Input_support_test, RemovesWhatNothingReads) {
  const auto a = input("a"), b = input("b");
  input("x");
  const auto left = cell(and2, {0, 1}), right = cell(and2, {1, 0}), pick = cell(mux2, {left, right, 2});
  output(logic.add_lut({a, b}, Lnet::kAnd2), cell(buf, {pick}));
  const double before = area();
  const auto stats = restore_input_support(logic, library, net);
  EXPECT_EQ(net.cells.size(), 2u);  // one of the two copies, and the output buffer
  EXPECT_EQ(net.signals.size(), 5u);
  EXPECT_DOUBLE_EQ(area() - before, stats.area);
  expect_same_function();
}

// The cells that stay are where they were.
TEST_F(Input_support_test, KeepsTheIndices) {
  const auto a = input("a"), b = input("b");
  input("x");
  const auto left = cell(and2, {0, 1}), right = cell(and2, {1, 0}), pick = cell(mux2, {left, right, 2}), last = cell(or2, {0, 1});
  output(logic.add_lut({a, b}, Lnet::kAnd2), cell(buf, {pick}));
  output(logic.add_lut({a, b}, Lnet::kOr2), last);
  const double before = area();
  const auto stats = restore_input_support(logic, library, net, Cell_indices::keep);
  ASSERT_EQ(net.cells.size(), 6u);
  EXPECT_EQ(net.outputs[1], last);
  EXPECT_EQ(net.cells[3].type, or2);
  EXPECT_EQ(net.cells[2].type, zero);
  EXPECT_TRUE(net.cells[2].fanins.empty());
  EXPECT_EQ(stats.added, 1u);
  EXPECT_EQ(stats.removed, 3u);  // the multiplexer, its buffer and one of the two copies
  EXPECT_DOUBLE_EQ(area() - before, stats.area);
  expect_same_function();
}

// The cofactor of the multiplexer is !s & a: no cell has it, one with an inverter does.
TEST_F(Input_support_test, WritesAFunctionWithAnInverter) {
  const auto a = input("a"), s = input("s");
  input("x");
  // (s ? s & x : a) with s & x cancelled again: o = !s & a.
  const auto odd = cell(and2, {1, 2});
  const auto picked = cell(mux2, {0, odd, 1});
  const auto clear = cell(and2, {odd, 1});
  output(logic.add_lut({a, s}, 0x2222222222222222ULL), cell(xor2, {picked, clear}));
  const auto stats = restore_input_support(logic, library, net);
  EXPECT_EQ(stats.outputs, 1u);
  EXPECT_EQ(reads(0), (std::set<uint32_t>{0, 1}));
  expect_same_function();
}

TEST_F(Input_support_test, AConstantOutput) {
  input("x");
  const auto n = cell(inv, {0});
  output(logic.add_constant(true), cell(or2, {0, n}));
  output(logic.add_constant(false), cell(and2, {0, n}));
  const auto stats = restore_input_support(logic, library, net);
  EXPECT_EQ(stats.outputs, 2u);
  EXPECT_TRUE(reads(0).empty());
  EXPECT_TRUE(reads(1).empty());
  expect_same_function();
}

TEST_F(Input_support_test, SkipsWhatARegisterDrivesOrReads) {
  const auto a = input("a"), b = input("b");
  input("x");
  output(logic.add_lut({a, b}, Lnet::kAnd2), cell(mux2, {cell(and2, {0, 1}), cell(and2, {1, 0}), 2}));
  const std::vector<uint8_t> inputs{0, 0, 1}, outputs{1};
  EXPECT_EQ(restore_input_support(logic, library, net, Cell_indices::keep, inputs).outputs, 0u);
  EXPECT_EQ(restore_input_support(logic, library, net, Cell_indices::keep, {}, outputs).outputs, 0u);
  EXPECT_EQ(net.cells.size(), 3u);
}

// A latch input is no combinational output, and a latch output is not an input of the region.
TEST_F(Input_support_test, KeepsLatches) {
  const auto a = input("a");
  input("x");
  const auto q = static_cast<uint32_t>(net.signals.size());
  net.signals.push_back({Net::Kind::latch, 0});
  const auto k = logic.add_latch("r", 'x');
  const auto same = cell(xor2, {cell(xor2, {0, 1}), 1});
  net.latches.push_back({q, same, Net::Init::none});
  logic.set_latch_input(k, a);
  output(logic.latch(k).q, cell(buf, {q}));
  const auto stats = restore_input_support(logic, library, net);
  EXPECT_EQ(stats.outputs, 0u);
  EXPECT_EQ(net.cells.size(), 3u);
}

// Without constants a function that is one can not be written. The netlist stays whole.
TEST(Input_support_library, NoConstantCell) {
  Cell_library library;
  const auto inv = library.add({"INV", {"A"}, "Y", 1, Lnet::kNot});
  const auto or2 = library.add({
      "OR2", {"A", "B"},
       "Y", 3, Lnet::kOr2
  });
  library.set_inverter(inv);
  Lnet logic;
  logic.add_input("x");
  logic.add_output(logic.add_constant(true), "o");
  Net net;
  net.signals = {
      {Net::Kind::source, 0},
      {  Net::Kind::cell, 0},
      {  Net::Kind::cell, 1}
  };
  net.sources = {0};
  net.cells = {
      {inv,    {0}, 1},
      {or2, {0, 1}, 2}
  };
  net.outputs = {2};
  const auto stats = restore_input_support(logic, library, net);
  EXPECT_EQ(stats.unrepaired, 1u);
  EXPECT_EQ(net.cells.size(), 2u);
  EXPECT_EQ(net.outputs.front(), 2u);
}

// More inputs than one pass over the netlist follows.
TEST_F(Input_support_test, ManyInputs) {
  std::vector<Lid> nodes;
  for (int i = 0; i < 600; ++i) {
    nodes.push_back(input("i" + std::to_string(i)));
  }
  for (const uint32_t extra : {3U, 255U, 256U, 511U, 599U}) {
    output(nodes[7], cell(xor2, {cell(xor2, {7, extra}), extra}));
  }
  const auto stats = restore_input_support(logic, library, net);
  EXPECT_EQ(stats.outputs, 5u);
  EXPECT_EQ(stats.pairs, 5u);
  for (size_t o = 0; o < 5; ++o) {
    EXPECT_EQ(net.outputs[o], 7u);
  }
  EXPECT_TRUE(net.cells.empty());
}

// Random logic. Every output of the mapped netlist also picks between two copies of its function by some other signal.
TEST_F(Input_support_test, RandomNetlists) {
  uint32_t broken = 0;
  for (unsigned seed = 0; seed < 300; ++seed) {
    std::mt19937 random(seed);
    logic = Lnet{};
    net = Net{};
    const auto pick = [&](size_t n) { return static_cast<uint32_t>(random() % n); };
    std::vector<Lid> nodes;
    std::vector<uint32_t> signals;
    for (int i = 0; i < 7; ++i) {
      nodes.push_back(input("i" + std::to_string(i)));
      signals.push_back(static_cast<uint32_t>(i));
    }
    for (int g = 0; g < 24; ++g) {
      const auto l = pick(nodes.size()), r = pick(nodes.size());
      const auto [type, fn] = std::vector<std::pair<uint32_t, uint64_t>>{
          {and2, Lnet::kAnd2},
          { or2,  Lnet::kOr2},
          {xor2, Lnet::kXor2}
      }[pick(3)];
      const auto node = logic.add_lut({nodes[l], nodes[r]}, fn);
      auto signal = cell(type, {signals[l], signals[r]});
      if (pick(3) == 0) {
        const auto by = signals[pick(signals.size())];
        const auto twin = cell(type, {signals[r], signals[l]});
        signal = pick(2) == 0 ? cell(mux2, {signal, twin, by}) : cell(xor2, {cell(xor2, {by, twin}), by});
      }
      nodes.push_back(node);
      signals.push_back(signal);
    }
    for (int o = 0; o < 6; ++o) {
      const auto at = 7 + pick(nodes.size() - 7);
      output(nodes[at], signals[at]);
    }
    expect_same_function();
    const double before = area();
    const auto stats = restore_input_support(logic, library, net);
    EXPECT_EQ(stats.unrepaired, 0u);
    EXPECT_DOUBLE_EQ(area() - before, stats.area);
    expect_same_function();
    for (size_t o = 0; o < net.outputs.size(); ++o) {
      std::set<uint32_t> allowed;
      std::vector<Lid> work{logic.outputs()[o].node};
      while (!work.empty()) {
        const auto n = work.back();
        work.pop_back();
        if (logic.kind(n) == Lnet::Kind::source) {
          allowed.insert(logic.source_index(n));
        }
        work.insert(work.end(), logic.fanins(n).begin(), logic.fanins(n).end());
      }
      EXPECT_TRUE(std::ranges::includes(allowed, reads(o))) << "seed " << seed << " output " << o;
    }
    broken += stats.outputs;
    EXPECT_EQ(restore_input_support(logic, library, net).outputs, 0u);
  }
  EXPECT_GT(broken, 100u);
}

}  // namespace
}  // namespace livehd::synth
