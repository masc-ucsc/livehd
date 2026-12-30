// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Products and the sums that read them, and cells that only move bits, against integer arithmetic: every input value of small
// regions, and samples of wide ones.
#include "region_blast.hpp"

#include <algorithm>
#include <bit>
#include <functional>
#include <map>
#include <random>

#include "design_prepare.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "random_graphs_test.hpp"

namespace livehd::synth {
namespace {
namespace gu = graph_util;
using Pin = hhds::Pin_class;

constexpr int64_t cut(int64_t value, int width) { return value & ((int64_t{1} << width) - 1); }

// A region over x, y and z, with one or two outputs.
class Expression {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph;
  partition::Region_body rb;
  std::vector<hhds::Node_class> nodes;
  std::vector<int> bits;
  bool is_signed;

public:
  Pin x, y, z;

  Expression(std::vector<int> widths, bool sign) : bits(std::move(widths)), is_signed(sign) {
    auto io = library.create_io("source");
    auto body = library.create_io("region");
    for (size_t i = 0; i < 3; ++i) {
      const std::string name(1, "xyz"[i]);
      for (auto& decl : {io, body}) {
        decl->add_input(name, static_cast<hhds::Port_id>(i + 1));
        decl->set_bits(name, bits[i]);
        decl->set_unsign(name, !sign);
      }
      rb.inputs.push_back({name, {}, bits[i], sign});
    }
    for (const auto port : {4, 5}) {
      io->add_output(port == 4 ? "p" : "q", static_cast<hhds::Port_id>(port));
      body->add_output(port == 4 ? "p" : "q", static_cast<hhds::Port_id>(port));
    }
    graph = io->create_graph();
    for (auto& port : rb.inputs) {
      port.src_driver = graph->get_input_pin(port.name);
      sign ? gu::set_sbits(port.src_driver, port.bits) : gu::set_ubits(port.src_driver, port.bits);
    }
    x = rb.inputs[0].src_driver;
    y = rb.inputs[1].src_driver;
    z = rb.inputs[2].src_driver;
    rb.src = graph.get();
    rb.module_name = "test_region";
    rb.body = body->create_graph().get();
  }

  // The low bits as an unsigned value: cut off, or the sign or zero extension written out.
  Pin low(Pin value, int width) {
    nodes.push_back(gu::create_get_mask(*graph, value, 0, width));
    const auto out = nodes.back().create_driver_pin(0);
    gu::set_ubits(out, width);
    return out;
  }
  Pin node(Ntype_op op, const std::vector<std::pair<Pin, int>>& operands, int width, bool sign) {
    nodes.push_back(gu::create_typed_node(*graph, op));
    for (const auto& [pin, port] : operands) {
      pin.connect_sink(gu::setup_sink_pid(nodes.back(), static_cast<hhds::Port_id>(port)));
    }
    const auto out = nodes.back().create_driver_pin(0);
    sign ? gu::set_sbits(out, width) : gu::set_ubits(out, width);
    return out;
  }
  Pin constant(int64_t value) { return gu::create_const(*graph, *Dlop::create_integer(value)); }
  // A bus whose fields come later, so that they can read it. The most significant one is first.
  Pin bus(int width) { return node(Ntype_op::Concat, {}, width, false); }
  void fields(Pin bus, const std::vector<Pin>& values) {
    for (size_t i = 0; i < values.size(); ++i) {
      constant(gu::bits_of(values[i])).connect_sink(gu::setup_sink_pid(bus.get_master_node(), static_cast<hhds::Port_id>(2 * i + 1)));
      values[i].connect_sink(gu::setup_sink_pid(bus.get_master_node(), static_cast<hhds::Port_id>(2 * i)));
    }
  }
  Pin times(Pin a, Pin b, int width, bool sign) {
    return node(Ntype_op::Mult,
                {
                    {a, 0},
                    {b, 1}
    },
                width, sign);
  }
  Pin plus(Pin a, Pin b, int width, bool sign) {
    return node(Ntype_op::Sum,
                {
                    {a, 0},
                    {b, 2}
    },
                width, sign);
  }
  Pin minus(Pin a, Pin b, int width, bool sign) {
    return node(Ntype_op::Sum,
                {
                    {a, 0},
                    {b, 1}
    },
                width, sign);
  }

  // Gates of the region, after checking its outputs.
  size_t check(const std::vector<Pin>& outputs, const std::function<std::vector<int64_t>(int64_t, int64_t, int64_t)>& expected) {
    rb.nodes = nodes;
    for (size_t i = 0; i < outputs.size(); ++i) {
      const std::string name(1, "pq"[i]);
      outputs[i].connect_sink(graph->get_output_pin(name));
      rb.outputs.push_back({name, outputs[i], gu::bits_of(outputs[i]), !gu::is_unsign(outputs[i])});
    }
    Blast_options options;
    options.multiplier = arith::Mult_kind::dadda;
    options.adder = arith::Adder_kind::prefix;
    const auto result = blast_region(rb, options, {});
    EXPECT_EQ(result.status, Region_blast::Status::blasted);
    EXPECT_TRUE(result.native_comb_logic.empty()) << "logic that no cell is mapped for";
    const auto& net = result.lnet;
    const auto inputs = bits[0] + bits[1] + bits[2];
    std::mt19937_64 random(1);
    for (int64_t trial = 0; trial < int64_t{1} << std::min(inputs, 12); ++trial) {
      const auto code = inputs <= 12 ? trial : static_cast<int64_t>(random() >> 1);
      const int64_t raw[] = {cut(code, bits[0]), cut(code >> bits[0], bits[1]), cut(code >> (bits[0] + bits[1]), bits[2])};
      std::vector<bool> values(net.size());
      for (Lid id = 0; id < net.size(); ++id) {
        if (net.kind(id) == Lnet::Kind::source) {
          const auto& [port, bit] = result.pi_order.at(net.source_index(id));
          values[id] = raw[port] >> bit & 1;
          continue;
        }
        uint32_t arg = 0;
        for (uint32_t bit = 0; bit < net.fanin_count(id); ++bit) {
          arg |= uint32_t{values[net.fanin(id, bit)]} << bit;
        }
        values[id] = net.eval(id, arg);
      }
      const auto value = [&](size_t i) { return is_signed && raw[i] >> (bits[i] - 1) ? raw[i] - (1 << bits[i]) : raw[i]; };
      const auto want = expected(value(0), value(1), value(2));
      for (size_t i = 0; i < result.po_order.size(); ++i) {
        const auto& [port, bit] = result.po_order[i];
        EXPECT_EQ(values[net.outputs().at(i).node], want.at(port) >> bit & 1)
            << rb.outputs[port].name << "[" << bit << "] for " << value(0) << " " << value(1) << " " << value(2);
      }
      if (::testing::Test::HasFailure()) {
        break;
      }
    }
    return net.size();
  }
};

TEST(RegionBlast, AFactorWrittenOutToTheWidthOfTheResultCostsItsOwnBits) {
  for (const auto& widths : {
           std::vector{3,  4,  4},
           std::vector{9, 17, 17}
  }) {
    const auto product_bits = widths[0] + widths[1], width = product_bits + 2;
    size_t gates[2];
    for (const bool written_out : {false, true}) {
      Expression e(widths, true);
      const auto factor = [&](Pin pin) { return written_out ? e.low(pin, width) : pin; };
      const auto product = e.low(e.times(factor(e.x), factor(e.y), written_out ? 2 * width : product_bits, !written_out), width);
      gates[written_out] = e.check({e.low(e.plus(product, e.low(e.z, width), width + 1, false), width)},
                                   [&](auto x, auto y, auto z) { return std::vector{cut(x * y + z, width)}; });
    }
    EXPECT_LT(static_cast<double>(gates[1]), 1.05 * static_cast<double>(gates[0]));
  }
}

TEST(RegionBlast, TheOnlySumOfAProductAddsItsRows) {
  for (const auto& widths : {
           std::vector{3,  3,  3},
           std::vector{9, 17, 17}
  }) {
    const auto product_bits = widths[0] + widths[1], width = product_bits - 1;
    for (const bool sign : {false, true}) {
      for (const bool subtract : {false, true}) {
        size_t gates[2];
        for (const bool shared : {false, true}) {  // a second reader needs the product itself
          Expression e(widths, sign);
          const auto product = e.low(e.times(e.x, e.y, product_bits, sign), width);
          const auto third = e.low(e.z, width);
          const auto sum = e.low(subtract ? e.minus(third, product, width + 2, true) : e.plus(third, product, width + 1, false), width);
          gates[shared] = e.check(shared ? std::vector{sum, product} : std::vector{sum},
                                  [&](auto x, auto y, auto z) { return std::vector{cut(subtract ? z - x * y : z + x * y, width), cut(x * y, width)}; });
        }
        if (width > 8) {  // one more row for a tiny product costs as much as its adder
          EXPECT_LT(gates[0] + static_cast<size_t>(width), gates[1]);
        }
      }
    }
  }
}

TEST(RegionBlast, ASumThatSeesBeyondASliceOfTheProductKeepsTheSlice) {
  for (const bool sign : {false, true}) {
    Expression e({3, 3, 3}, sign);
    const auto slice = e.low(e.times(e.x, e.y, 6, sign), 4);
    e.check({e.plus(slice, e.low(e.z, 4), 5, false)}, [](auto x, auto y, auto z) { return std::vector{cut(x * y, 4) + cut(z, 4)}; });
  }
}

TEST(RegionBlast, AWiderSumExtendsTheWholeProduct) {
  for (const bool sign : {false, true}) {
    Expression e({3, 3, 4}, sign);
    e.check({e.plus(e.times(e.x, e.y, 6, sign), e.z, 9, sign)}, [](auto x, auto y, auto z) { return std::vector{cut(x * y + z, 9)}; });
  }
}

TEST(RegionBlast, AProductNarrowerThanItsFactorsAndASquareKeepTheirLowBits) {
  for (const bool sign : {false, true}) {
    Expression e({4, 3, 1}, sign);
    e.check({e.low(e.times(e.x, e.y, 7, sign), 3), e.low(e.times(e.low(e.x, 6), e.low(e.x, 6), 12, false), 6)},
            [](auto x, auto y, auto) { return std::vector{cut(x * y, 3), cut(x * x, 6)}; });
  }
}

// Whether no, one or more bits are set takes no count, unless something else reads it.
TEST(RegionBlast, ACountComparedWithASmallConstantIsNotBuilt) {
  for (const auto op : {Ntype_op::EQ, Ntype_op::LT, Ntype_op::GT}) {
    for (const int first : {0, 1}) {  // the side of the count; EQ takes both on one bank
      for (int64_t bound = -1; bound <= 4; ++bound) {
        size_t gates[2];
        for (const bool shared : {false, true}) {
          Expression e({10, 1, 1}, false);
          const auto count = e.node(Ntype_op::Popcount,
                                    {
                                        {           e.x, 0},
                                        {e.constant(10), 1}
          },
                                    4, false);
          const int side = op == Ntype_op::EQ ? 0 : 1;
          const auto test = first ? e.node(op,
                                           {
                                               {e.constant(bound),    0},
                                               {            count, side}
          },
                                           1, false)
                                  : e.node(op, {{count, 0}, {e.constant(bound), side}}, 1, false);
          gates[shared] = e.check(shared ? std::vector{test, count} : std::vector{test}, [&](auto x, auto, auto) {
            const int64_t ones = std::popcount(static_cast<uint64_t>(x)), a = first ? bound : ones, b = first ? ones : bound;
            return std::vector{int64_t{op == Ntype_op::EQ ? a == b : op == Ntype_op::LT ? a < b : a > b}, ones};
          });
        }
        if (bound == 1) {
          EXPECT_LT(2 * gates[0], gates[1]);
        }
      }
    }
  }
}

TEST(RegionBlast, AShiftOfANegativeConstantFillsWithItsSign) {
  for (const auto value : {-1, -2, -7, -128, 1, 5, 127}) {
    const auto width = value >= -2 ? 8 : 9;
    Expression e({4, 1, 1}, false);
    const auto constant = e.constant(value);
    e.check(
        {
            e.low(e.node(Ntype_op::SRA, {{constant, 0}, {e.x, 1}},
             width, true), width)
    },
        [&](auto x, auto, auto) { return std::vector{cut(value >> x, width)}; });
  }
}

// Cells that only move bits are buses of their own from some width on. Whatever that width is, the logic keeps its function,
// and it reads the bits behind such a bus and not the bus.
TEST(RegionBlast, LogicReadsTheBitsBehindABus) {
  std::mt19937 random(20261229);
  std::map<Ntype_op, size_t> behind;  // buses that logic reads, by their cell
  size_t boxes = 0;
  for (int round = 0; round < 400; ++round) {
    hhds::GraphLibrary library;
    random_graphs::Maker make(random, library);
    make.whole_muxes = true;
    const std::vector<random_graphs::Port> ports{
        {3,  true},
        {2, false},
        {3,  true}
    };
    const auto child = make.definition("child", ports, 2, 4, {});
    const auto graph = make.definition("source", ports, 4, 18, {child});
    partition::Region_body rb;
    rb.src = graph.get();
    rb.module_name = "region";
    auto body = library.create_io("region");
    for (const auto& decl : graph->get_io()->get_input_pin_decls()) {
      const auto pin = graph->get_input_pin(decl.name);
      body->add_input(decl.name, decl.port_id);
      rb.inputs.push_back({decl.name, pin, gu::bits_of(pin), !gu::is_unsign(pin)});
    }
    for (const auto& decl : graph->get_io()->get_output_pin_decls()) {
      const auto pin = graph->get_output_pin(decl.name).get_driver_pin();
      if (pin.is_const() || gu::is_graph_input_pin(pin)) {
        continue;  // no part of a region
      }
      body->add_output(decl.name, decl.port_id);
      rb.outputs.push_back({decl.name, pin, gu::bits_of(pin), !gu::is_unsign(pin)});
    }
    rb.body = body->create_graph().get();
    std::vector<hhds::Node_class> nodes;
    for (auto node : graph->body().nodes()) {
      if (!gu::is_builtin_node(node)) {
        nodes.push_back(node);
      }
    }
    rb.nodes = nodes;
    Blast_options options;
    options.native_wiring_bits = std::uniform_int_distribution<int>(1, 8)(random);
    const auto result = blast_region(rb, options, {});
    ASSERT_EQ(result.status, Region_blast::Status::blasted) << "round " << round;
    const auto& net = result.lnet;
    for (const auto& [box, output, bit] : result.bbox_pi) {
      const auto op = result.bboxes.at(box).op;  // an instance, a pack of shifts, or a lane that is cut
      EXPECT_TRUE(op == Ntype_op::Sub || op == Ntype_op::Or || op == Ntype_op::Concat) << "round " << round << " reads a " << Ntype::get_name(op);
      ++boxes;
    }
    for (const auto& node : rb.nodes) {
      const auto pin = node.create_driver_pin(0);
      if (gu::bits_of(pin) >= options.native_wiring_bits) {
        behind[gu::type_op_of(node)] += std::ranges::none_of(result.bboxes, [&](const auto& box) { return box.node == node; }) ? 1 : 0;
      }
    }
    for (auto& v : make.values()) {
      std::vector<bool> values(net.size());
      for (Lid id = 0; id < net.size(); ++id) {
        if (net.kind(id) == Lnet::Kind::source) {
          const auto origin = result.all_pi_order.at(net.source_index(id));
          if (origin.kind == Pi_kind::region_input) {
            const auto& [port, bit] = result.pi_order.at(origin.index);
            values[id] = v.of(rb.inputs[port].src_driver) >> bit & 1;
          } else {
            const auto& [box, output, bit] = result.bbox_pi.at(origin.index);
            values[id] = v.of(result.bboxes[box].outs[output].src_pin) >> bit & 1;
          }
          continue;
        }
        uint32_t arg = 0;
        for (uint32_t bit = 0; bit < net.fanin_count(id); ++bit) {
          arg |= uint32_t{values[net.fanin(id, bit)]} << bit;
        }
        values[id] = net.eval(id, arg);
      }
      for (size_t i = 0; i < result.po_order.size(); ++i) {
        const auto& [port, bit] = result.po_order[i];
        ASSERT_EQ(values[net.outputs().at(i).node], v.of(rb.outputs[port].src_driver) >> bit & 1)
            << "round " << round << " output " << port << " bit " << bit << '\n'
            << random_graphs::text(*graph);
      }
      for (size_t i = 0; i < result.bbox_po.size(); ++i) {
        for (const auto& [box, input, bit] : result.bbox_po[i]) {
          if (const auto slice = gu::bit_range(result.bboxes[box].node); slice && result.bboxes[box].op == Ntype_op::Get_mask && bit >= slice->second) {
            continue;  // not looked at
          }
          ASSERT_EQ(values[net.outputs().at(result.po_order.size() + i).node], v.of(result.bboxes[box].ins[input].drv) >> bit & 1)
              << "round " << round << " input " << input << " of " << result.bboxes[box].node.get_debug_nid() << ", bit " << bit << '\n'
              << random_graphs::text(*graph);
        }
      }
    }
  }
  EXPECT_GT(boxes, 0U);
  for (const auto op : {Ntype_op::Concat, Ntype_op::Get_mask, Ntype_op::Set_mask, Ntype_op::Sext, Ntype_op::SHL, Ntype_op::SRA}) {
    EXPECT_GT(behind[op], 0U) << Ntype::get_name(op);
  }
}

// The words of a register file on one bus, each with a flag that is always set. A cell that reads a word and its flag needs no
// gate for the flag, and the other words are no part of the region.
TEST(RegionBlast, AConstantInAWideBusFolds) {
  Expression e({4, 4, 4}, false);
  std::vector<std::pair<Pin, int>> lanes;
  constexpr int kWords = 1024;
  for (int word = 0; word < kWords; ++word) {
    for (const auto& [value, width] : {
             std::pair{            e.constant(1), 1},
             std::pair{word % 2 != 0 ? e.x : e.y, 4}
    }) {
      lanes.emplace_back(value, static_cast<int>(lanes.size()));
      lanes.emplace_back(e.constant(width), static_cast<int>(lanes.size()));
    }
  }
  const auto bus = e.node(Ntype_op::Concat, lanes, 5 * kWords, false);
  const auto slice = [&](int lo, int width) {
    return e.node(Ntype_op::Get_mask,
                  {
                      {                   bus, 0},
                      {        e.constant(lo), 2},
                      {e.constant(lo + width), 3}
    },
                  width, false);
  };
  const auto word = slice(5 * 6, 4), flag = slice(5 * 6 + 4, 1), same = slice(5 * 8, 4);
  const auto choice = e.node(Ntype_op::Mux,
                             {
                                 {flag, 0},
                                 { e.z, 1},
                                 {word, 2}
  },
                             4, false);
  const auto equal = e.node(Ntype_op::Xor,
                            {
                                {word, 0},
                                {same, 1}
  },
                            4, false);
  EXPECT_LE(e.check({choice, equal}, [](auto x, auto, auto) { return std::vector<int64_t>{x, 0}; }), 7U);  // the bits of x and the constants
}

// The low field of a bus selects what its high field carries. The bus goes through the operators that build a bit from one
// bit of each word before a field of it is read.
TEST(RegionBlast, FieldsOfABusCanDependOnEachOther) {
  Expression e({4, 4, 4}, false);
  const auto bus = e.bus(9);
  auto word = e.node(Ntype_op::And,
                     {
                         {              bus, 0},
                         {e.constant(0x1ff), 1}
  },
                     9, false);
  word = e.node(Ntype_op::Not,
                {
                    {e.node(Ntype_op::Not, {{word, 0}}, 9, false), 0}
  },
                9, false);
  word = e.node(Ntype_op::Xor,
                {
                    {         word, 0},
                    {e.constant(0), 1}
  },
                9, false);
  word = e.node(Ntype_op::Or,
                {
                    {word, 0},
                    {word, 1}
  },
                9, false);
  word = e.node(Ntype_op::Mux,
                {
                    {e.low(e.z, 1), 0},
                    {word, 1},
                    {word, 2}
  },
                9, false);
  const auto valid = e.node(Ntype_op::Ror,
                            {
                                {e.low(word, 4), 0}
  },
                            1, false);
  const auto select = e.low(e.node(Ntype_op::SRA,
                                   {
                                       {e.low(word, 5), 0},
                                       {e.constant(4), 1}
  },
                                   1, false),
                            1);
  e.fields(bus, {
                    e.node(Ntype_op::Mux, {{select, 0}, {e.z, 1}, {e.y, 2}},
                     4, false), valid, e.low(e.x, 4)
  });
  e.check({bus, e.low(word, 9)}, [](auto x, auto y, auto z) {
    const auto want = (x ? y : z) << 5 | int64_t{x != 0} << 4 | x;
    return std::vector{want, want};
  });
}

}  // namespace
}  // namespace livehd::synth
