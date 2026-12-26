// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "unknown_choice.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "node_util.hpp"

namespace livehd::synth {
namespace {

namespace gu = livehd::graph_util;
using Pin = hhds::Pin_class;

// A value with its unknown bits, `width` bits wide, as the cells of these graphs pass it on.
struct Value {
  uint64_t one = 0, unknown = 0;
};

// Shared nets in the form the reader emits, over the ports v<k> (data) and e<k> (enable, one bit or a mask).
struct Fixture {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph;
  int bits, writers;
  bool masks;
  std::shared_ptr<hhds::GraphIO> io;

  Fixture(int width, int count, bool per_bit) : bits(width), writers(count), masks(per_bit) {
    io = library.create_io("dut");
    hhds::Port_id port = 1;
    const auto add = [&](const std::string& name, int size, bool input) {
      if (input) {
        io->add_input(name, port++);
      } else {
        io->add_output(name, port++);
      }
      io->set_bits(name, static_cast<uint32_t>(size));
      io->set_unsign(name, true);
    };
    for (int k = 0; k < writers; ++k) {
      add(std::format("v{}", k), bits, true);
      add(std::format("e{}", k), masks ? bits : 1, true);
    }
    add("c", bits, true);
    add("q", bits, false);
    add("r", bits, false);
    graph = io->create_graph();
    for (const auto& input : io->get_input_pin_decls()) {
      gu::set_ubits(graph->get_input_pin(input.name), static_cast<int32_t>(input.bits));
    }
  }

  Pin input(const std::string& name) { return graph->get_input_pin(name); }

  Pin cell(Ntype_op op, const std::vector<Pin>& inputs, int width) {
    auto node = gu::create_typed_node(*graph, op, width);
    for (hhds::Port_id port = 0; const auto& pin : inputs) {
      pin.connect_sink(gu::setup_sink_pid(node, op == Ntype_op::Mux ? port++ : 0));
    }
    return node.get_driver_pin(0);
  }
  Pin inverted(const Pin& pin, int width) {
    const auto out = cell(Ntype_op::Not, {pin}, width + 1);
    gu::set_sign(out);
    const auto low = gu::create_get_mask(*graph, out, 0, width).create_driver_pin(0);
    gu::set_ubits(low, width);
    return low;
  }
  Pin unknown() { return gu::create_const(*graph, *Dlop::from_binary("0" + std::string(static_cast<size_t>(bits), '?'), false)); }
  // The enable of writer `k` for all bits.
  Pin mask(int k) {
    const auto enable = input(std::format("e{}", k));
    if (masks || bits == 1) {
      return enable;
    }
    const auto node = gu::create_typed_node(*graph, Ntype_op::Sext);
    enable.connect_sink(gu::setup_sink_by_name(node, "a"));
    gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(node, "b"));
    gu::set_sbits(node.create_driver_pin(0), 1);
    return node.get_driver_pin(0);
  }
  Pin any(const std::vector<Pin>& pins) { return pins.size() == 1 ? pins.front() : cell(Ntype_op::Or, pins, bits); }
  Pin side(bool high) {
    std::vector<Pin> terms;
    for (int k = 0; k < writers; ++k) {
      const auto data = input(std::format("v{}", k));
      terms.push_back(cell(Ntype_op::And, {mask(k), high ? data : inverted(data, bits)}, bits));
    }
    return any(terms);
  }
  Pin idle_or_conflict(const Pin& high, const Pin& low) { return inverted(cell(Ntype_op::Xor, {high, low}, bits), bits); }

  // q reads the net and r reads net ^ c, in one Xor.
  void connect(const Pin& value, const std::vector<Pin>& where) {
    auto pins = where;
    pins.push_back(unknown());
    const auto free = cell(Ntype_op::And, pins, bits);
    cell(Ntype_op::Xor, {value, free}, bits).connect_sink(graph->get_output_pin("q"));
    cell(Ntype_op::Xor, {input("c"), value, free}, bits).connect_sink(graph->get_output_pin("r"));
  }

  using Inputs = std::map<std::string, uint64_t>;
  Value eval(const Pin& pin, const Inputs& inputs) {
    if (pin.is_const()) {
      const auto& c = gu::const_of(pin);
      Value value;
      for (int b = 0; b < 64; ++b) {
        value.unknown |= static_cast<uint64_t>(c.unknown_bit_test(b)) << b;
        value.one |= static_cast<uint64_t>(!c.unknown_bit_test(b) && c.bit_test(b)) << b;
      }
      return value;
    }
    if (gu::is_graph_input_pin(pin)) {
      return {.one = inputs.at(std::string(pin.get_pin_name())), .unknown = 0};
    }
    std::vector<Value> in;
    const auto node = pin.get_master_node();
    for (const auto& sink : node.inp_sorted_pins()) {
      in.push_back(eval(sink.get_driver_pin(), inputs));
    }
    auto out = in.front();
    const auto op = gu::type_op_of(node);
    for (size_t i = 1; i < in.size(); ++i) {
      const auto a = out, b = in[i];
      if (op == Ntype_op::And) {
        out.one = a.one & b.one;
        out.unknown = (a.one | a.unknown) & (b.one | b.unknown) & ~out.one;
      } else if (op == Ntype_op::Or) {
        out = {.one = a.one | b.one, .unknown = (a.unknown | b.unknown) & ~(a.one | b.one)};
      } else if (op == Ntype_op::Xor) {
        out.unknown = a.unknown | b.unknown;
        out.one = (a.one ^ b.one) & ~out.unknown;
      }
    }
    if (op == Ntype_op::Not) {
      out.one = ~(out.one | out.unknown);
    } else if (op == Ntype_op::Mux) {
      EXPECT_EQ(in.front().unknown, 0U);
      out = in[in.front().one != 0 ? 2 : 1];
    } else if (op == Ntype_op::Sext) {
      out.one = (out.one & 1U) != 0 ? ~uint64_t{0} : 0;  // of one bit
    } else if (op != Ntype_op::Get_mask && op != Ntype_op::And && op != Ntype_op::Or && op != Ntype_op::Xor) {
      ADD_FAILURE() << "unexpected " << Ntype::get_name(op);
    }
    if (gu::is_unsign(pin)) {
      const auto keep = (uint64_t{1} << gu::bits_of(pin)) - 1;
      out = {.one = out.one & keep, .unknown = out.unknown & keep};
    }
    return out;
  }
  Value output(const std::string& name, const Inputs& inputs) { return eval(graph->get_output_pin(name).get_driver_pin(), inputs); }

  int count(Ntype_op op) {
    int cells = 0;
    for (const auto& node : graph->body().nodes()) {
      cells += gu::type_op_of(node) == op ? 1 : 0;
    }
    return cells;
  }

  // Resolves the net and compares every input: a known bit stays, no bit is unknown and both outputs read the same net.
  Unknown_choice_stats resolve(const Unknown_pricer& price = gate_price) {
    const auto& ports = io->get_input_pin_decls();
    int total = 0;
    for (const auto& port : ports) {
      total += static_cast<int>(port.bits);
    }
    EXPECT_LE(total, 14);
    std::vector<Inputs> all;
    std::vector<Value> before;
    for (uint64_t x = 0; x < uint64_t{1} << total; ++x) {
      Inputs inputs;
      int at = 0;
      for (const auto& port : ports) {
        inputs[port.name] = x >> at & ((uint64_t{1} << port.bits) - 1);
        at += static_cast<int>(port.bits);
      }
      before.push_back(output("q", inputs));
      all.push_back(std::move(inputs));
    }
    const auto stats = choose_unknown_nets(*graph, price);
    for (size_t i = 0; i < all.size(); ++i) {
      const auto q = output("q", all[i]), r = output("r", all[i]);
      if (q.unknown != 0 || r.unknown != 0 || ((q.one ^ before[i].one) & ~before[i].unknown) != 0 || (q.one ^ all[i].at("c")) != r.one) {
        std::string text;
        for (const auto& [name, value] : all[i]) {
          text += std::format(" {}={}", name, value);
        }
        ADD_FAILURE() << "at" << text << ": was " << before[i].one << " unknown " << before[i].unknown << ", is " << q.one << " and " << r.one;
        break;
      }
    }
    return stats;
  }
};

struct Expected {
  uint64_t zero, data, mux, inverse;
};
void expect(const Unknown_choice_stats& stats, const Expected& expected) {
  EXPECT_EQ(stats.nets, expected.zero + expected.data + expected.mux + expected.inverse);
  EXPECT_EQ(stats.zero, expected.zero);
  EXPECT_EQ(stats.data, expected.data);
  EXPECT_EQ(stats.mux, expected.mux);
  EXPECT_EQ(stats.inverse, expected.inverse);
}

void wire(Fixture& f) {
  const auto high = f.side(true), low = f.side(false);
  f.connect(high, {f.idle_or_conflict(high, low)});
}

TEST(UnknownChoice, OneWriterReadsItsData) {
  for (const auto& [bits, masks] : {
           std::pair{4, false},
           {4,  true},
           {1, false}
  }) {
    Fixture f(bits, 1, masks);
    wire(f);
    expect(f.resolve(), {.zero = 0, .data = 1, .mux = 0, .inverse = 0});
    EXPECT_EQ(f.graph->get_output_pin("q").get_driver_pin(), f.input("v0"));
    EXPECT_EQ(f.count(Ntype_op::And) + f.count(Ntype_op::Not), 0) << "the logic of u goes";
  }
}

TEST(UnknownChoice, TwoWritersNeedOneEnable) {
  for (const auto& [bits, masks] : {
           std::pair{3, false},
           {2,  true},
           {1, false}
  }) {
    Fixture f(bits, 2, masks);
    wire(f);
    expect(f.resolve(), {.zero = 0, .data = 0, .mux = 1, .inverse = 0});
    EXPECT_EQ(f.count(Ntype_op::Mux), masks ? 0 : 1);
    EXPECT_TRUE(f.input("e0").out_edges().empty() != f.input("e1").out_edges().empty());
  }
}

TEST(UnknownChoice, MoreWritersReadZero) {
  Fixture f(1, 4, false);
  wire(f);
  expect(f.resolve(), {.zero = 1, .data = 0, .mux = 0, .inverse = 0});
  EXPECT_EQ(f.count(Ntype_op::And), 4);
  EXPECT_EQ(f.count(Ntype_op::Not) + f.count(Ntype_op::Mux), 0);
}

TEST(UnknownChoice, ThePriceDecides) {
  Fixture f(3, 2, false);
  wire(f);
  // As if a mux took many cells.
  expect(f.resolve([](const Lnet& net) { return net.inputs().size() == 8 ? 1.0 : 2.0; }), {.zero = 1, .data = 0, .mux = 0, .inverse = 0});
}

TEST(UnknownChoice, ReleasedPullIsKnown) {
  for (const bool up : {false, true}) {
    Fixture f(2, 2, false);
    const auto high = f.side(true), low = f.side(false);
    const auto idle = f.inverted(f.any({f.mask(0), f.mask(1)}), 2);
    f.connect(up ? f.cell(Ntype_op::Or, {high, idle}, 2) : high, {high, low});
    expect(f.resolve(), {.zero = up ? 0U : 1U, .data = 0, .mux = 0, .inverse = up ? 1U : 0U});
  }
}

TEST(UnknownChoice, WiredNets) {
  for (const int writers : {1, 2}) {
    for (const bool wand : {false, true}) {
      Fixture f(2, writers, true);
      std::vector<Pin> enables;
      for (int k = 0; k < writers; ++k) {
        enables.push_back(f.mask(k));
      }
      const auto side = f.side(!wand);
      f.connect(wand ? f.inverted(side, 2) : side, {f.inverted(f.any(enables), 2)});
      const bool one = writers == 1;  // two writers that differ have a value, which no mux gives
      expect(f.resolve(), {.zero = one ? 0U : 1U, .data = one ? 1U : 0U, .mux = 0, .inverse = 0});
    }
  }
}

TEST(UnknownChoice, EveryCandidateIsLegal) {
  enum Kind { undriven, pulled_down, pulled_up, wired_or, wired_and };
  Unknown_choice_stats total;
  for (const auto kind : {undriven, pulled_down, pulled_up, wired_or, wired_and}) {
    for (const auto& [bits, writers, masks] : {
             std::tuple{1, 1, false},
             {2, 1,  true},
             {2, 2, false},
             {2, 2,  true},
             {1, 3, false},
             {1, 5, false}
    }) {
      // The candidate `pick` costs nothing.
      for (int pick = 0; pick < 8; ++pick) {
        Fixture f(bits, writers, masks);
        const auto high = f.side(true), low = f.side(false);
        std::vector<Pin> enables;
        for (int k = 0; k < writers; ++k) {
          enables.push_back(f.mask(k));
        }
        const auto idle = f.inverted(f.any(enables), bits);
        switch (kind) {
          case undriven   : f.connect(high, {f.idle_or_conflict(high, low)}); break;
          case pulled_down: f.connect(high, {high, low}); break;
          case pulled_up  : f.connect(f.any({high, idle}), {high, low}); break;
          case wired_or   : f.connect(high, {idle}); break;
          case wired_and  : f.connect(f.inverted(low, bits), {idle}); break;
        }
        int call = 0;
        const auto stats = f.resolve([&](const Lnet&) { return call++ == pick ? 0.0 : 1.0; });
        EXPECT_EQ(stats.nets, 1U);
        total.zero += stats.zero;
        total.data += stats.data;
        total.mux += stats.mux;
        total.inverse += stats.inverse;
        if (testing::Test::HasFailure()) {
          FAIL() << "kind " << kind << ", " << bits << " bits, " << writers << " writers, masks " << masks << ", candidate " << pick;
        }
      }
    }
  }
  EXPECT_GT(std::min({total.zero, total.data, total.mux, total.inverse}), 10U);
}

TEST(UnknownChoice, AnUnrelatedMaskGivesZero) {
  Fixture f(2, 1, true);
  f.connect(f.side(true), {f.mask(0), f.input("v0")});  // unknown where the writer drives a one, and known when it is idle
  expect(f.resolve(), {.zero = 1, .data = 0, .mux = 0, .inverse = 0});
}

TEST(UnknownChoice, AWideXorTakesZero) {
  Fixture f(1, 1, false);
  const auto high = f.side(true);
  const auto free = f.cell(Ntype_op::And, {f.idle_or_conflict(high, f.side(false)), f.unknown()}, 1);
  std::vector<Pin> terms(9, f.input("c"));
  terms.push_back(high);
  terms.push_back(free);
  f.cell(Ntype_op::Xor, {high, free}, 1).connect_sink(f.graph->get_output_pin("q"));
  f.cell(Ntype_op::Xor, terms, 1).connect_sink(f.graph->get_output_pin("r"));
  expect(f.resolve(), {.zero = 1, .data = 0, .mux = 0, .inverse = 0});
  EXPECT_EQ(f.graph->get_output_pin("q").get_driver_pin(), high);
}

TEST(UnknownChoice, OtherUnknownsStay) {
  Fixture f(3, 1, false);
  const auto arm = f.cell(Ntype_op::Mux, {f.input("e0"), f.unknown(), f.input("v0")}, 3);
  arm.connect_sink(f.graph->get_output_pin("q"));
  // A half known constant and a mask that something else reads too.
  const auto half = gu::create_const(*f.graph, *Dlop::from_binary("0?1?", false));
  const auto masked = f.cell(Ntype_op::And, {f.input("v0"), half}, 3);
  const auto read = f.cell(Ntype_op::And, {f.input("v0"), f.unknown()}, 3);
  f.cell(Ntype_op::Xor, {f.input("c"), masked, f.cell(Ntype_op::Or, {read, f.cell(Ntype_op::Xor, {f.input("c"), read}, 3)}, 3)}, 3)
      .connect_sink(f.graph->get_output_pin("r"));
  EXPECT_EQ(choose_unknown_nets(*f.graph).nets, 0U);
  EXPECT_EQ(f.count(Ntype_op::And), 2);
  EXPECT_EQ(f.eval(arm,
                   {
                       {"e0", 0},
                       {"v0", 5}
  })
                .unknown,
            7U);
}

}  // namespace
}  // namespace livehd::synth
