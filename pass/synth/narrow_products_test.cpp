// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "narrow_products.hpp"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "gtest/gtest.h"
#include "node_util.hpp"

namespace livehd::synth {
namespace {
namespace gu = livehd::graph_util;

int64_t fit(int64_t value, int bits, bool is_signed) {
  const auto shift = 64 - bits;
  const auto up = static_cast<uint64_t>(value) << shift;
  return is_signed ? static_cast<int64_t>(up) >> shift : static_cast<int64_t>(up >> shift);
}

// Inputs `a` and `b`, one output `y`.
struct Design {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> graph;

  Design(int a_bits, bool a_signed, int b_bits, bool b_signed, int y_bits) {
    auto io = library.create_io("top");
    hhds::Port_id pid = 1;
    for (const auto& [name, bits, is_signed] : {std::tuple{"a", a_bits, a_signed}, std::tuple{"b", b_bits, b_signed}}) {
      io->add_input(name, pid++);
      io->set_bits(name, static_cast<uint32_t>(bits));
      io->set_unsign(name, !is_signed);
    }
    io->add_output("y", pid);
    io->set_bits("y", static_cast<uint32_t>(y_bits));
    io->set_unsign("y", true);
    graph = io->create_graph();
    type(graph->get_input_pin("a"), a_bits, a_signed);
    type(graph->get_input_pin("b"), b_bits, b_signed);
  }
  static hhds::Pin_class type(const hhds::Pin_class& pin, int bits, bool is_signed) {
    is_signed ? gu::set_sbits(pin, bits) : gu::set_ubits(pin, bits);
    return pin;
  }
  [[nodiscard]] hhds::Pin_class in(std::string_view name) const { return graph->get_input_pin(name); }
  [[nodiscard]] hhds::Pin_class constant(int64_t value) const { return gu::create_const(*graph, *Dlop::create_integer(value)); }
  [[nodiscard]] hhds::Pin_class cell(Ntype_op op, std::initializer_list<hhds::Pin_class> operands, int bits, bool is_signed) const {
    auto node = gu::create_typed_node(*graph, op);
    hhds::Port_id pid = 0;
    for (const auto& operand : operands) {
      operand.connect_sink(node.create_sink_pin(op == Ntype_op::Mult ? 0 : pid++));
    }
    return type(node.create_driver_pin(0), bits, is_signed);
  }
  [[nodiscard]] hhds::Pin_class product(const hhds::Pin_class& a, const hhds::Pin_class& b, int bits, bool is_signed) const {
    auto node = gu::create_typed_node(*graph, Ntype_op::Mult);
    a.connect_sink(node.create_sink_pin(0));
    b.connect_sink(node.create_sink_pin(1));
    gu::set_color(node, 5);
    return type(node.create_driver_pin(0), bits, is_signed);
  }
  [[nodiscard]] hhds::Pin_class slice(const hhds::Pin_class& value, int lo, int hi) const {
    return type(gu::create_get_mask(*graph, value, lo, hi).create_driver_pin(0), hi - lo, false);
  }
  void output(const hhds::Pin_class& value) const { value.connect_sink(graph->get_output_pin("y")); }

  [[nodiscard]] hhds::Node_class only(Ntype_op op) const {
    hhds::Node_class found;
    for (const auto node : graph->body().nodes()) {
      if (gu::type_op_of(node) == op) {
        EXPECT_TRUE(found.is_invalid()) << "more than one " << Ntype::get_name(op);
        found = node;
      }
    }
    return found;
  }
  [[nodiscard]] std::vector<int> factor_bits() const {
    std::vector<int> bits;
    for (const auto& sink : only(Ntype_op::Mult).inp_sorted_pins()) {
      bits.push_back(gu::bits_of(sink.get_driver_pin()));
    }
    return bits;
  }

  [[nodiscard]] int64_t value(const hhds::Pin_class& pin, int64_t a, int64_t b, absl::flat_hash_map<hhds::Class_index, int64_t>& known) const {
    if (pin.is_const()) {
      return gu::const_of(pin).to_just_i64();
    }
    if (gu::is_graph_input_pin(pin)) {
      return fit(pin.get_pin_name() == "a" ? a : b, gu::bits_of(pin), !gu::is_unsign(pin));
    }
    if (const auto it = known.find(pin.get_class_index()); it != known.end()) {
      return it->second;
    }
    const auto node = pin.get_master_node();
    const auto operand = [&](std::string_view sink) { return value(gu::get_driver_of_sink_name(node, sink), a, b, known); };
    int64_t result = 0;
    switch (gu::type_op_of(node)) {
      case Ntype_op::Mult:
        result = 1;
        for (const auto& sink : node.inp_sorted_pins()) {
          result = static_cast<int64_t>(static_cast<uint64_t>(result) * static_cast<uint64_t>(value(sink.get_driver_pin(), a, b, known)));
        }
        break;
      case Ntype_op::Get_mask: {
        const auto range = gu::bit_range(node);
        EXPECT_TRUE(range.has_value());
        result = fit(operand("a") >> range->first, static_cast<int>(range->second - range->first), false);
        break;
      }
      case Ntype_op::Sext: result = fit(operand("a"), static_cast<int>(operand("b")), true); break;
      case Ntype_op::SRA : result = operand("a") >> std::min<int64_t>(operand("b"), 63); break;
      case Ntype_op::Xor:
        for (const auto& sink : node.inp_sorted_pins()) {
          result ^= value(sink.get_driver_pin(), a, b, known);
        }
        break;
      case Ntype_op::Mux: result = value(node.get_sink_pin(value(node.get_sink_pin(0).get_driver_pin(), a, b, known) ? 2 : 1).get_driver_pin(), a, b, known); break;
      default: ADD_FAILURE() << "no rule for " << Ntype::get_name(gu::type_op_of(node));
    }
    return known[pin.get_class_index()] = fit(result, gu::bits_of(pin), !gu::is_unsign(pin));
  }
  // The output for every value of the inputs.
  [[nodiscard]] std::vector<int64_t> table() const {
    const auto y = graph->get_output_pin("y").get_driver_pin();
    const auto bits = static_cast<int>(library.find_io("top")->get_bits("y"));
    std::vector<int64_t> rows;
    for (int64_t a = 0; a < int64_t{1} << gu::bits_of(in("a")); ++a) {
      for (int64_t b = 0; b < int64_t{1} << gu::bits_of(in("b")); ++b) {
        absl::flat_hash_map<hhds::Class_index, int64_t> known;
        rows.push_back(fit(value(y, a, b, known), bits, false));
      }
    }
    return rows;
  }
};

// The upper half of a signed product, written with both factors extended to the width of the result.
TEST(Narrow_products, TheUpperHalfOfASignedProductNeedsNoRepeatedSigns) {
  Design d(5, true, 5, true, 5);
  const auto wide = [&](std::string_view name) { return d.cell(Ntype_op::Sext, {d.in(name), d.constant(5)}, 10, true); };
  d.output(d.slice(d.product(wide("a"), wide("b"), 20, true), 5, 10));
  const auto before = d.table();
  const auto done = narrow_products(d.graph.get(), nullptr);
  ASSERT_TRUE(done);
  EXPECT_EQ(done->products, 1U);
  EXPECT_EQ(done->result_bits, 10U);
  EXPECT_EQ(d.factor_bits(), (std::vector{5, 5}));
  EXPECT_EQ(gu::bits_of(d.only(Ntype_op::Mult).get_driver_pin(0)), 10);
  EXPECT_EQ(d.table(), before);
}

// The low half is read by a slice and by a sign extension: only the first one says which bits it takes.
TEST(Narrow_products, ReadersOtherThanASliceTakeTheSameBits) {
  Design d(4, false, 4, false, 12);
  const auto p = d.product(d.in("a"), d.in("b"), 8, false);
  const auto low = d.cell(Ntype_op::Sext, {p, d.constant(4)}, 4, true);
  d.output(d.cell(Ntype_op::Mux, {d.slice(d.in("a"), 0, 1), low, d.slice(p, 0, 4)}, 12, true));
  const auto before = d.table();
  const auto done = narrow_products(d.graph.get(), nullptr);
  ASSERT_TRUE(done);
  EXPECT_EQ(done->result_bits, 4U);
  const auto product = d.only(Ntype_op::Mult).get_driver_pin(0);
  std::vector<hhds::Node_class> readers;
  for (const auto& edge : product.out_edges()) {
    readers.push_back(edge.sink.get_master_node());
  }
  ASSERT_EQ(readers.size(), 1U);
  const auto& slice = readers.front();
  EXPECT_EQ(gu::bits_of(slice.get_driver_pin(0)), 4);
  EXPECT_EQ(gu::color_of(slice), 5);  // in the region of the product
  EXPECT_EQ(d.table(), before);
}

TEST(Narrow_products, ASquareKeepsOneFactor) {
  Design d(5, true, 1, false, 9);
  const auto x = d.cell(Ntype_op::Sext, {d.in("a"), d.constant(5)}, 12, true);
  d.output(d.slice(d.product(x, x, 24, true), 0, 9));
  const auto before = d.table();
  ASSERT_TRUE(narrow_products(d.graph.get(), nullptr));
  std::vector<hhds::Pin_class> factors;
  for (const auto& sink : d.only(Ntype_op::Mult).inp_sorted_pins()) {
    factors.push_back(sink.get_driver_pin());
  }
  ASSERT_EQ(factors.size(), 2U);
  EXPECT_EQ(factors[0].get_class_index(), factors[1].get_class_index());
  EXPECT_EQ(gu::bits_of(factors[0]), 5);
  EXPECT_EQ(d.table(), before);
}

TEST(Narrow_products, LargeRightShiftKeepsTheSignOfAConstant) {
  Design d(1, false, 4, false, 8);
  // Bit 2^32 of -15 is its sign. Truncating the shift to 32 bits instead reads the low nibble, +1.
  const auto shifted = d.cell(Ntype_op::SRA, {d.constant(-15), d.constant(int64_t{1} << 32)}, 4, true);
  d.output(d.product(shifted, d.in("b"), 8, true));
  const auto before = d.table();
  ASSERT_TRUE(narrow_products(d.graph.get(), nullptr));
  EXPECT_EQ(d.table(), before);
}

TEST(Narrow_products, AProductOfWhatItsFactorsHoldStays) {
  Design d(4, false, 4, false, 8);
  d.output(d.product(d.in("a"), d.in("b"), 8, false));
  const auto done = narrow_products(d.graph.get(), nullptr);
  ASSERT_TRUE(done);
  EXPECT_EQ(done->products, 0U);
  Design by_constant(4, true, 1, false, 4);
  by_constant.output(by_constant.slice(by_constant.product(by_constant.in("a"), by_constant.constant(5), 8, true), 0, 4));
  EXPECT_EQ(narrow_products(by_constant.graph.get(), nullptr)->products, 0U);
}

// Any widths and signs, extended or cut factors, and one or two readers of any part of the result.
TEST(Narrow_products, KeepsTheValueOfRandomProducts) {
  std::mt19937 random(7);
  const auto in = [&](int lo, int hi) { return std::uniform_int_distribution(lo, hi)(random); };
  uint64_t changed = 0;
  for (int round = 0; round < 400; ++round) {
    const int a_bits = in(1, 4), b_bits = in(1, 4), y_bits = in(1, 14);
    Design d(a_bits, in(0, 1) != 0, b_bits, in(0, 1) != 0, y_bits);
    const auto factor = [&](std::string_view name, int own) {
      const auto pin = d.in(name);
      switch (in(0, 3)) {
        case 0: return pin;
        case 1: return d.cell(Ntype_op::Sext, {pin, d.constant(in(1, own))}, in(own, 9), true);
        case 2: return d.slice(pin, 0, in(1, 9));
        default: return d.cell(Ntype_op::Xor, {pin, d.slice(pin, own - 1, own)}, in(own, 9), in(0, 1) != 0);
      }
    };
    const int bits = in(1, 18);
    const auto a = factor("a", a_bits);
    const auto p = d.product(a, in(0, 5) == 0 ? a : factor("b", b_bits), bits, in(0, 1) != 0);
    const auto reader = [&] {
      const int lo = in(0, bits - 1);
      return in(0, 3) == 0 ? p : in(0, 2) == 0 ? d.cell(Ntype_op::Sext, {p, d.constant(lo + 1)}, lo + 1, true) : d.slice(p, lo, in(lo + 1, bits));
    };
    d.output(in(0, 1) == 0 ? reader() : d.cell(Ntype_op::Xor, {reader(), reader()}, y_bits, in(0, 1) != 0));
    const auto before = d.table();
    const auto done = narrow_products(d.graph.get(), nullptr);
    ASSERT_TRUE(done);
    changed += done->products;
    ASSERT_EQ(d.table(), before) << "round " << round;
  }
  EXPECT_GT(changed, 100U);
}

}  // namespace
}  // namespace livehd::synth
