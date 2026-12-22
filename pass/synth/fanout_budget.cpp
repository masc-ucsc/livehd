// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "fanout_budget.hpp"

#include <algorithm>
#include <string>
#include <tuple>

#include "node_util.hpp"

namespace livehd::synth {
namespace gu = livehd::graph_util;

namespace {
// Readers are walked at most this far: past it the net is a clock-like broadcast the share does not need to be exact
// for, and the walk keeps the whole cap.
constexpr size_t kMaxVisits = size_t{1} << 16;
constexpr int kMaxDepth = 16;

// A node that only moves bits: its readers are the net's readers.
bool is_wiring(const hhds::Node_class& node) {
  const auto op = gu::type_op_of(node);
  if (op == Ntype_op::Concat) {
    return true;
  }
  if (op != Ntype_op::Get_mask && op != Ntype_op::Sext) {
    return false;
  }
  const auto value = gu::find_sink_pin(node, "a");
  for (auto sink : node.inp_sorted_pins()) {
    if (sink == value) {
      continue;
    }
    for (auto drv : sink.get_driver_pins()) {
      if (!drv.is_const()) {
        return false;  // a variable position is logic
      }
    }
  }
  return true;
}

// The bit-level loads one word-level reader puts on the net: a 1-bit select of a 32-bit mux is 32 gate inputs, a 32-bit
// operand of a 32-bit adder about one per bit.
uint64_t reader_loads(const hhds::Pin_class& driver, const hhds::Node_class& reader) {
  const auto out = reader.get_driver_pin(0);
  const int64_t in_bits = std::max<int64_t>(1, gu::bits_of(driver));
  const int64_t out_bits = out.is_invalid() ? 1 : std::max<int64_t>(1, gu::bits_of(out));
  return static_cast<uint64_t>(std::max<int64_t>(1, (out_bits + in_bits - 1) / in_bits));
}

bool is_clock_pin(const hhds::Pin_class& sink) {
  const auto op = gu::type_op_of(sink.get_master_node());
  if (op != Ntype_op::Flop && op != Ntype_op::Latch && op != Ntype_op::Memory) {
    return false;
  }
  const auto name = sink.get_pin_name();
  return name == "clock_pin" || name == "clock" || name.starts_with("clk");
}

struct Walker {
  const Instance_index& instances;
  // The instance path distinguishes two uses of the same color definition.
  // Kind 0 is a color, 1 is a black-box instance and 2 is a design output.
  absl::flat_hash_map<std::tuple<const hhds::Graph*, int, uint64_t, std::vector<hhds::Node_class>>, uint64_t> asks;
  std::vector<hhds::Node_class> stack;  // instances entered on the way down
  size_t visits = 0;
  bool gave_up = false;

  void readers(const hhds::Graph* graph, const hhds::Pin_class& driver, int depth) {
    if (gave_up || driver.is_invalid() || depth <= 0) {
      gave_up = gave_up || depth <= 0;
      return;
    }
    for (auto edge : driver.out_edges()) {
      if (++visits > kMaxVisits) {
        gave_up = true;
        return;
      }
      const auto sink = edge.sink;
      if (gu::is_graph_output_pin(sink)) {
        up(graph, sink.get_pin_name(), depth);
        continue;
      }
      const auto node = sink.get_master_node();
      if (is_clock_pin(sink)) {
        continue;
      }
      if (gu::type_op_of(node) == Ntype_op::Sub) {
        const auto child = node.get_subnode_graph();
        const auto in = child ? child->get_input_pin(sink.get_pin_name()) : hhds::Pin_class{};
        if (child == nullptr || in.is_invalid() || in.out_edges().empty()) {
          ++asks[{graph, 1, static_cast<uint64_t>(node.get_debug_nid()), stack}];  // a black box: one load
          continue;
        }
        stack.push_back(node);
        readers(child.get(), in, depth - 1);
        stack.pop_back();
        continue;
      }
      if (is_wiring(node)) {
        readers(graph, node.get_driver_pin(0), depth - 1);
        continue;
      }
      asks[{graph, 0, static_cast<uint64_t>(static_cast<int64_t>(gu::node_color_of(node))), stack}] += reader_loads(driver, node);
    }
  }

  // The net leaves `graph` through its output `name`: back to the instance it was entered from, else its one instance.
  void up(const hhds::Graph* graph, std::string_view name, int depth) {
    hhds::Node_class instance;
    if (!stack.empty()) {
      instance = stack.back();
      stack.pop_back();
      readers(instance.get_graph(), instance.get_driver_pin(name), depth - 1);
      stack.push_back(instance);
      return;
    }
    const auto it = instances.find(graph->get_gid());
    if (it == instances.end() || it->second.size() != 1) {
      ++asks[{graph, 2, 0, stack}];  // a design output, or a definition with many instances: one load past the port
      return;
    }
    instance = it->second.front();
    readers(instance.get_graph(), instance.get_driver_pin(name), depth - 1);
  }
};

}  // namespace

uint32_t fanout_water_level(std::vector<uint64_t> asks, uint32_t cap) {
  if (asks.size() <= 1 || cap == 0) {
    return 0;
  }
  uint64_t total = 0;
  for (const auto a : asks) {
    total += a;
  }
  if (total <= cap) {
    return 0;
  }
  std::sort(asks.begin(), asks.end());
  uint64_t left = cap;
  for (size_t i = 0; i < asks.size(); ++i) {
    const uint64_t rest = asks.size() - i;
    if (asks[i] * rest > left) {
      return static_cast<uint32_t>(std::max<uint64_t>(1, left / rest));
    }
    left -= asks[i];
  }
  return 0;  // unreachable: the asks exceed the cap
}

Fanout_share crossing_fanout_share(const hhds::Graph* graph, const hhds::Pin_class& driver, uint32_t max_fanout, const Instance_index& instances) {
  Fanout_share share;
  if (graph == nullptr || driver.is_invalid() || driver.is_const() || max_fanout < 2) {
    return share;
  }
  Walker walker{instances, {}, {}, 0, false};
  const hhds::Graph* at = graph;
  auto pin = driver;
  // A graph input: the net's driver is in the parent (a design root's input is a primary input).
  for (int hop = 0; gu::is_graph_input_pin(pin); ++hop) {
    const auto it = instances.find(at->get_gid());
    if (hop >= kMaxDepth || it == instances.end() || it->second.size() != 1) {
      return share;
    }
    const auto instance = it->second.front();
    const auto sink = gu::find_sink_pin(instance, pin.get_pin_name());
    if (sink.is_invalid() || sink.get_driver_pins().size() != 1) {
      return share;
    }
    pin = sink.get_driver_pins().front();
    at = instance.get_graph();
    if (pin.is_const()) {
      return share;
    }
  }
  walker.readers(at, pin, kMaxDepth);
  if (walker.gave_up) {
    return share;
  }
  std::vector<uint64_t> asks;
  asks.reserve(walker.asks.size());
  const auto source_color = static_cast<uint64_t>(static_cast<int64_t>(gu::node_color_of(pin.get_master_node())));
  for (const auto& [group, loads] : walker.asks) {
    const auto& [owner, kind, id, path] = group;
    if (kind != 2 && (kind != 0 || owner != at || id != source_color || !path.empty())) {
      ++share.receivers;
    }
    asks.push_back(loads);
    share.loads += loads;
  }
  share.groups = static_cast<uint32_t>(asks.size());
  share.cap = fanout_water_level(asks, max_fanout);
  share.asks = std::move(asks);
  return share;
}

const Fanout_share& Fanout_shares::of(const hhds::Graph* graph, const hhds::Pin_class& driver, const Instance_index& instances) {
  const auto [it, fresh] = shares_.try_emplace(std::pair{graph->get_gid(), driver});
  if (fresh) {
    constexpr uint32_t any_limit = 2;  // the asks do not depend on it
    it->second = crossing_fanout_share(graph, driver, any_limit, instances);
  }
  return it->second;
}

}  // namespace livehd::synth
