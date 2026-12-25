// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "narrow_products.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "node_util.hpp"
#include "state_sweep.hpp"

namespace livehd::synth {
namespace {
namespace gu = livehd::graph_util;

// Names the bits of word-level values. Two bits with one name are equal. A bit that the walk does not see through has a name of
// its own, so different names say nothing.
class Bit_names {
public:
  using Name = uint32_t;
  static constexpr Name kZero = 0, kOne = 1;

  explicit Bit_names(const hhds::Graph& graph) : io_(graph.get_io()) {}

  int64_t width(const hhds::Pin_class& pin) const {
    if (const auto bits = gu::bits_of(pin); bits > 0) {
      return bits;
    }
    return gu::is_graph_input_pin(pin) && io_ ? static_cast<int64_t>(io_->get_bits(pin.get_pin_name())) : 0;
  }
  bool is_unsigned(const hhds::Pin_class& pin) const {
    return gu::is_graph_input_pin(pin) && io_ ? io_->is_unsign(pin.get_pin_name()) : gu::is_unsign(pin);
  }

  // Bit `i` of the value of `pin`, which goes on above its width with zeros or copies of the sign.
  Name of(const hhds::Pin_class& pin, int64_t i, int depth = 0) {
    if (pin.is_const()) {
      const auto& value = gu::const_of(pin);
      if (value.has_unknowns() || !value.is_integer()) {
        return next_++;
      }
      // A right shift can reach beyond the index range of bit_test. Those bits are all sign extension.
      const bool set = i > std::numeric_limits<int>::max() ? value.is_negative() : value.bit_test(static_cast<int>(i));
      return set ? kOne : kZero;
    }
    const auto bits = width(pin);
    if (bits > 0 && i >= bits) {
      if (is_unsigned(pin)) {
        return kZero;
      }
      i = bits - 1;
    }
    const auto key = std::pair{pin.get_class_index(), i};
    if (const auto it = known_.find(key); it != known_.end()) {
      return it->second;
    }
    auto name = kUnknown;
    if (depth < kDepth && steps_ < kSteps && bits > 0 && pin.get_port_id() == 0 && !gu::is_graph_input_pin(pin)) {
      ++steps_;
      name = through(pin.get_master_node(), i, depth + 1);
    }
    if (name == kUnknown) {
      name = next_++;
    }
    known_.emplace(key, name);
    return name;
  }

private:
  static constexpr Name kUnknown = UINT32_MAX;
  static constexpr int kDepth = 24;           // cells in a row
  static constexpr size_t kSteps = 1U << 18;  // cells times bits, over all products of a graph

  std::shared_ptr<hhds::GraphIO> io_;
  absl::flat_hash_map<std::pair<hhds::Class_index, int64_t>, Name> known_;
  std::map<std::vector<uint64_t>, Name> cells_;
  Name next_ = 2;
  size_t steps_ = 0;

  static std::optional<int64_t> amount(const hhds::Node_class& node, std::string_view sink) {
    const auto pin = gu::get_driver_of_sink_name(node, sink);
    if (pin.is_invalid() || !pin.is_const() || gu::const_of(pin).has_unknowns() || !gu::const_of(pin).is_just_i64()) {
      return {};
    }
    const auto value = gu::const_of(pin).to_just_i64();
    return value >= 0 ? std::optional{value} : std::nullopt;
  }

  // One name for the same cell of the same operands.
  Name cell(Ntype_op op, uint64_t which, const std::vector<Name>& operands) {
    std::vector<uint64_t> key{static_cast<uint64_t>(op), which};
    key.insert(key.end(), operands.begin(), operands.end());
    const auto [it, fresh] = cells_.try_emplace(std::move(key), next_);
    next_ += fresh;
    return it->second;
  }

  Name through(const hhds::Node_class& node, int64_t i, int depth) {
    const auto op = gu::type_op_of(node);
    const auto operand = [&](std::string_view sink, int64_t at) {
      const auto pin = gu::get_driver_of_sink_name(node, sink);
      return pin.is_invalid() ? kUnknown : of(pin, at, depth);
    };
    switch (op) {
      case Ntype_op::Get_mask: {
        const auto range = gu::bit_range(node);
        return !range ? kUnknown : i < range->second - range->first ? operand("a", range->first + i) : kZero;
      }
      case Ntype_op::Set_mask: {
        const auto range = gu::bit_range(node);
        return !range ? kUnknown : i >= range->first && i < range->second ? operand("value", i - range->first) : operand("a", i);
      }
      case Ntype_op::Sext: {
        const auto keep = amount(node, "b");
        return keep && *keep > 0 ? operand("a", std::min(i, *keep - 1)) : kUnknown;
      }
      case Ntype_op::SHL: {
        const auto by = amount(node, "b");
        return !by ? kUnknown : i < *by ? kZero : operand("a", i - *by);
      }
      case Ntype_op::SRA: {
        const auto by = amount(node, "b");
        return by ? operand("a", i + *by) : kUnknown;
      }
      case Ntype_op::Concat:
        for (const auto& lane : gu::concat_lanes(node)) {
          if (i >= lane.offset && i < int64_t{lane.offset} + lane.width) {
            return of(lane.value, i - lane.offset, depth);
          }
        }
        return kUnknown;
      case Ntype_op::Mux: {
        std::vector<Name> arms;
        for (const auto& sink : node.inp_sorted_pins()) {
          if (sink.get_port_id() != 0) {
            arms.push_back(of(sink.get_driver_pin(), i, depth));
          }
        }
        if (arms.empty()) {
          return kUnknown;
        }
        if (std::ranges::all_of(arms, [&](Name arm) { return arm == arms.front(); })) {
          return arms.front();
        }
        return cell(op, static_cast<uint64_t>(node.get_debug_nid()), arms);  // the arms under one select
      }
      case Ntype_op::Not:
      case Ntype_op::And:
      case Ntype_op::Or :
      case Ntype_op::Xor: {
        std::vector<Name> operands;
        for (const auto& sink : node.inp_sorted_pins()) {
          operands.push_back(of(sink.get_driver_pin(), i, depth));
        }
        if (operands.empty()) {
          return kUnknown;
        }
        if (op == Ntype_op::Not) {
          return operands.front() == kZero ? kOne : operands.front() == kOne ? kZero : cell(op, 0, operands);
        }
        if (op != Ntype_op::Xor) {
          const auto wins = op == Ntype_op::And ? kZero : kOne;
          if (std::ranges::contains(operands, wins)) {
            return wins;
          }
          std::erase(operands, op == Ntype_op::And ? kOne : kZero);
          if (operands.empty()) {
            return op == Ntype_op::And ? kOne : kZero;
          }
        }
        std::ranges::sort(operands);
        return cell(op, 0, operands);
      }
      default: return kUnknown;
    }
  }
};

struct Factor {
  hhds::Pin_class sink;
  int64_t bits = 0;  // the low bits that are the value, zero to leave the factor as it is
  bool is_signed = false;
};
struct Product {
  hhds::Pin_class pin;
  std::vector<Factor> factors;
  int64_t read = 0;     // the bits of the result up to the last one that is read
  bool slices = false;  // the readers need those bits and no others
};
}  // namespace

std::optional<Narrowed_products> narrow_products(hhds::Graph* graph, Preparation_budget* budget) {
  Narrowed_products stats;
  if (graph == nullptr) {
    return stats;
  }
  std::vector<hhds::Pin_class> pins;
  for (const auto node : graph->body().nodes()) {
    if (!admit_preparation(budget, "narrow-products")) {
      return std::nullopt;
    }
    if (gu::type_op_of(node) != Ntype_op::Mult) {
      continue;
    }
    const auto sinks = node.inp_sorted_pins();
    if (const auto pin = node.get_driver_pin(0);
        !pin.is_invalid() && gu::bits_of(pin) > 1 && std::ranges::distance(sinks) > 1
        && std::ranges::none_of(sinks, [](const auto& sink) { return sink.get_driver_pin().is_invalid() || sink.get_driver_pin().is_const(); })) {
      pins.push_back(pin);
    }
  }
  const auto read = pins.empty() ? std::nullopt : read_bits(graph, pins);
  if (!read) {
    return stats;
  }

  // What to change is known before anything does: each fact holds for the bits that are read, and those keep their values.
  Bit_names names(*graph);
  std::vector<Product> products;
  for (size_t p = 0; p < pins.size(); ++p) {
    const auto& used = (*read)[p];
    const auto width = static_cast<int64_t>(used.size());
    Product product{.pin = pins[p]};
    for (int64_t i = 0; i < width; ++i) {
      product.read = used[i] ? i + 1 : product.read;
    }
    if (product.read == 0) {
      continue;  // nothing reads it
    }
    product.slices = product.read < width;
    bool changes = product.slices;
    for (const auto& sink : pins[p].get_master_node().inp_sorted_pins()) {
      auto& factor = product.factors.emplace_back(sink);
      const auto pin = sink.get_driver_pin();
      const auto own = names.width(pin);
      if (own <= 0) {
        continue;
      }
      const auto top = names.of(pin, product.read - 1);
      auto bits = product.read;
      while (bits > 1 && names.of(pin, bits - 2) == top) {
        --bits;
      }
      factor.is_signed = top != Bit_names::kZero;
      bits -= !factor.is_signed;
      if (bits < 1 || bits >= std::min(own, product.read)) {
        continue;
      }
      factor.bits = bits;
      stats.factor_bits += static_cast<uint64_t>(std::min(own, product.read) - bits);
      changes = true;
      // Its value is another one, equal in the bits that are read.
      product.slices = product.slices || own > product.read || factor.is_signed == names.is_unsigned(pin);
    }
    if (changes) {
      ++stats.products;
      stats.result_bits += static_cast<uint64_t>(width - product.read);
      products.push_back(std::move(product));
    }
  }

  absl::flat_hash_map<std::pair<hhds::Class_index, int64_t>, hhds::Pin_class> shorter;  // x * x keeps one x
  const auto colored = [](const hhds::Node_class& node, const hhds::Pin_class& like) {
    if (const auto from = like.get_master_node(); gu::has_color(from)) {
      gu::set_color(node, gu::color_of(from));
    }
  };
  for (const auto& product : products) {
    int64_t exact = 0;
    bool is_signed = false, changed = false;
    for (const auto& factor : product.factors) {
      const auto pin = factor.sink.get_driver_pin();
      exact += factor.bits > 0 ? factor.bits : names.width(pin);
      is_signed = is_signed || (factor.bits > 0 ? factor.is_signed : !names.is_unsigned(pin));
      if (factor.bits == 0) {
        continue;
      }
      changed = true;
      auto& value = shorter[{pin.get_class_index(), factor.is_signed ? factor.bits : -factor.bits}];
      if (value.is_invalid()) {
        hhds::Node_class node;
        if (factor.is_signed) {
          node = gu::create_typed_node(*graph, Ntype_op::Sext);
          pin.connect_sink(gu::setup_sink_by_name(node, "a"));
          gu::create_const(*graph, *Dlop::create_integer(factor.bits)).connect_sink(gu::setup_sink_by_name(node, "b"));
          value = node.create_driver_pin(0);
          gu::set_sbits(value, static_cast<int32_t>(factor.bits));
        } else {
          node = gu::create_get_mask(*graph, pin, 0, static_cast<int>(factor.bits));
          value = node.create_driver_pin(0);
          gu::set_ubits(value, static_cast<int32_t>(factor.bits));
        }
        colored(node, product.pin);
      }
      factor.sink.del_sink(pin);
      value.connect_sink(factor.sink);
    }
    if (!product.slices) {
      continue;
    }
    std::vector<hhds::Pin_class> readers;
    for (const auto& edge : product.pin.out_edges()) {
      readers.push_back(edge.sink);
    }
    const auto width = gu::bits_of(product.pin);
    // A reader that goes above a signed result reads its sign, so the last bit is among those read.
    const bool extends = !gu::is_unsign(product.pin) && product.read == width;
    if (changed) {
      const auto bits = static_cast<int32_t>(exact);
      is_signed ? gu::set_sbits(product.pin, bits) : gu::set_ubits(product.pin, bits);
    }
    hhds::Node_class slice;
    if (extends) {
      slice = gu::create_typed_node(*graph, Ntype_op::Sext);
      product.pin.connect_sink(gu::setup_sink_by_name(slice, "a"));
      gu::create_const(*graph, *Dlop::create_integer(product.read)).connect_sink(gu::setup_sink_by_name(slice, "b"));
    } else {
      slice = gu::create_get_mask(*graph, product.pin, 0, static_cast<int>(product.read));
    }
    colored(slice, product.pin);
    const auto value = slice.create_driver_pin(0);
    extends ? gu::set_sbits(value, static_cast<int32_t>(product.read)) : gu::set_ubits(value, static_cast<int32_t>(product.read));
    for (const auto& reader : readers) {
      reader.del_sink(product.pin);
      value.connect_sink(reader);
    }
  }
  return stats;
}

}  // namespace livehd::synth
