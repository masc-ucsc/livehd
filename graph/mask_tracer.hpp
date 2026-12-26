// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "hhds/graph.hpp"
#include "node_util.hpp"

namespace livehd::graph_util {

// Numbers the function each mask bit computes: 0 and 1 are the constants, and bits with the same number are always equal.
// Looks into the instances of the graph that `trace` starts from.
class Mask_tracer {
public:
  int trace(const hhds::Pin_class& pin, int64_t bit) { return trace(top_, pin, bit, 0); }

private:
  static constexpr int kMaxDepth = 256;

  struct Frame {  // an instance; none for the graph itself
    const Frame* parent = nullptr;
    hhds::Node_class instance{};
    int id = 0;
  };
  using Place = std::pair<int, hhds::Class_index>;  // the frame and a node or pin
  using Bit = std::pair<Place, int64_t>;
  Frame top_;
  std::deque<Frame> frames_;
  absl::flat_hash_map<Place, const Frame*> frame_of_;
  absl::flat_hash_map<Place, std::vector<Concat_lane>> lanes_;
  absl::flat_hash_map<Bit, int> done_;
  absl::flat_hash_map<Bit, int> leaves_;
  absl::flat_hash_map<std::vector<int>, int> functions_;  // {operation, operands...}
  int next_ = 2;

  template <typename Map, typename Key>
  int number(Map& map, Key key) {
    const auto [it, fresh] = map.try_emplace(std::move(key), next_);
    next_ += fresh ? 1 : 0;
    return it->second;
  }

  const Frame& inside(const Frame& frame, const hhds::Node_class& instance) {
    auto& slot = frame_of_[{frame.id, instance.get_class_index()}];
    if (slot == nullptr) {
      slot = &frames_.emplace_back(Frame{&frame, instance, static_cast<int>(frames_.size()) + 1});
    }
    return *slot;
  }

  int trace(const Frame& frame, const hhds::Pin_class& pin, int64_t bit, int depth) {
    if (pin.is_invalid()) {
      return next_++;
    }
    if (const auto value = known(pin, bit)) {
      return *value ? 1 : 0;
    }
    bit = std::min<int64_t>(bit, std::max(1, bits_of(pin)) - 1);  // signed: known() answered an unsigned extension
    const Bit key{
        {frame.id, pin.get_class_index()},
        bit
    };
    if (pin.is_const() || depth >= kMaxDepth) {
      return number(leaves_, key);
    }
    if (const auto it = done_.find(key); it != done_.end()) {
      return it->second;
    }
    int result = -1;
    if (is_graph_input_pin(pin)) {
      if (frame.parent != nullptr) {
        result = trace(*frame.parent, get_driver_of_sink_name(frame.instance, pin.get_pin_name()), bit, depth + 1);
      }
    } else {
      result = function_of(frame, pin, bit, depth + 1).value_or(-1);
    }
    return done_[key] = result >= 0 ? result : number(leaves_, key);
  }

  static std::optional<bool> known(const hhds::Pin_class& pin, int64_t bit) {
    if (pin.is_const()) {
      const auto& value = const_of(pin);
      if (value.unknown_bit_test(bit)) {
        return std::nullopt;
      }
      return bit >= value.get_signed_bits() ? value.is_negative() : value.bit_test(bit);
    }
    return bit >= std::max(1, bits_of(pin)) && is_unsign(pin) ? std::optional<bool>(false) : std::nullopt;
  }

  // `bit` of a cell that works on each bit alone.
  std::optional<int> function_of(const Frame& frame, const hhds::Pin_class& pin, int64_t bit, int depth) {
    const auto node = pin.get_master_node();
    if (const auto next = wired_from(frame, node, bit)) {
      return trace(frame, next->first, next->second, depth);
    }
    const auto op = type_op_of(node);
    if (op == Ntype_op::Sub) {
      const auto callee = node.subnode_loop() ? nullptr : node.get_subnode_graph();
      const auto out = callee ? callee->get_output_pin(pin.get_pin_name()) : hhds::Pin_class{};
      const auto drivers = out.is_invalid() ? decltype(out.get_driver_pins()){} : out.get_driver_pins();
      return drivers.empty() ? std::nullopt : std::optional<int>(trace(inside(frame, node), drivers.front(), bit, depth));
    }
    std::vector<int> operands;
    if (op == Ntype_op::Not) {
      const auto value = trace(frame, get_driver_of_sink_name(node, "a"), bit, depth);
      if (value <= 1) {
        return 1 - value;
      }
      operands.push_back(value);
    } else if (op == Ntype_op::And || op == Ntype_op::Or) {
      const int neutral = op == Ntype_op::And ? 1 : 0;
      for (const auto& driver : inp_drivers_of(node, "as")) {
        const auto value = trace(frame, driver, bit, depth);
        if (value == 1 - neutral) {
          return value;
        }
        if (value != neutral) {
          operands.push_back(value);
        }
      }
      std::ranges::sort(operands);
      const auto repeated = std::ranges::unique(operands);
      operands.erase(repeated.begin(), repeated.end());
      if (operands.size() <= 1) {
        return operands.empty() ? neutral : operands.front();
      }
    } else if (op == Ntype_op::Mux || op == Ntype_op::Hotmux) {
      const auto sinks = node.inp_sorted_pins();
      if (op == Ntype_op::Mux && sinks.size() == 3 && bits_of((*sinks.begin()).get_driver_pin()) == 1) {
        if (const auto taken = trace(frame, (*sinks.begin()).get_driver_pin(), 0, depth); taken <= 1) {
          return trace(frame, (*std::next(sinks.begin(), taken + 1)).get_driver_pin(), bit, depth);
        }
      }
      bool same = op == Ntype_op::Mux;
      for (const auto& sink : sinks) {
        const auto port = static_cast<size_t>(sink.get_port_id());
        // A Hotmux alternates controls and values; the last one, alone, is its default.
        const bool control = op == Ntype_op::Mux ? port == 0 : port % 2 == 0 && port + 1 != sinks.size();
        const auto driver = sink.get_driver_pin();
        operands.push_back(control ? number(leaves_,
                                            Bit{
                                                {frame.id, driver.get_class_index()},
                                                -1
        })
                                   : trace(frame, driver, bit, depth));
        same = same && (control || operands.back() == operands[1]);
      }
      if (same && operands.size() > 1) {
        return operands[1];
      }
    } else {
      return std::nullopt;
    }
    operands.insert(operands.begin(), static_cast<int>(op));
    return number(functions_, std::move(operands));
  }

  // The driver bit that `bit` of a wiring cell copies.
  std::optional<std::pair<hhds::Pin_class, int64_t>> wired_from(const Frame& frame, const hhds::Node_class& node, int64_t bit) {
    const auto op = type_op_of(node);
    if (op == Ntype_op::Get_mask) {
      const auto range = bit_range(node);
      if (range && bit < range->second - range->first) {
        return std::pair{get_driver_of_sink_name(node, "a"), range->first + bit};
      }
    } else if (op == Ntype_op::Sext) {
      const auto keep = get_driver_of_sink_name(node, "b");
      if (keep.is_const() && const_of(keep).is_just_i64() && const_of(keep).to_just_i64() > 0) {
        return std::pair{get_driver_of_sink_name(node, "a"), std::min(bit, const_of(keep).to_just_i64() - 1)};
      }
    } else if (op == Ntype_op::Concat) {
      auto [it, fresh] = lanes_.try_emplace(Place{frame.id, node.get_class_index()});
      if (fresh) {
        it->second = concat_lanes(node);
      }
      // Most significant lane first.
      const auto lane = std::ranges::find_if(it->second, [&](const Concat_lane& l) { return l.offset <= bit; });
      if (lane != it->second.end() && bit < lane->offset + lane->width) {
        return std::pair{lane->value, bit - lane->offset};
      }
    }
    return std::nullopt;
  }
};

}  // namespace livehd::graph_util
