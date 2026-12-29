// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Products and the sums that read them against integer arithmetic: every input value of small regions, and samples of wide ones.
#include "region_blast.hpp"

#include <bit>
#include <functional>
#include <random>

#include "design_prepare.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"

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

}  // namespace
}  // namespace livehd::synth
