// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "bit_order.hpp"

#include <algorithm>

#include "absl/container/flat_hash_map.h"
#include "cell.hpp"
#include "node_util.hpp"
#include "port_reach_step.hpp"

namespace livehd::synth {
namespace {
namespace gu = graph_util;

// Every bit of the result needs one bit of each word the node reads, and blast_comb() can build it alone.
bool builds_bits(const hhds::Node_class& node) {
  switch (gu::type_op_of(node)) {
    case Ntype_op::And:
    case Ntype_op::Or:
    case Ntype_op::Xor:
    case Ntype_op::Not:
    case Ntype_op::Mux:
    case Ntype_op::Get_mask:
    case Ntype_op::Set_mask:
    case Ntype_op::Concat:
      return gu::bits_of(node.create_driver_pin(0)) > 0
             && port_reach::step_bit_range(node, 0, 1, [](const hhds::Pin_class&, int, int) {}, [](const hhds::Pin_class&) {});
    default: return false;
  }
}
}  // namespace

Bit_order order_by_bits(std::span<const hhds::Node_class> nodes) {
  absl::flat_hash_map<hhds::Node_class, uint32_t> index;
  for (const auto& node : nodes) {
    index.emplace(node, static_cast<uint32_t>(index.size()));
  }
  const auto count = static_cast<uint32_t>(nodes.size());
  std::vector<std::vector<uint32_t>> producers(count);
  std::vector<uint32_t> readers(count);
  for (uint32_t i = 0; i < count; ++i) {
    for (const auto& sink : nodes[i].inp_sorted_pins()) {
      const auto driver = sink.get_driver_pin();
      if (driver.is_invalid() || driver.is_const()) {
        continue;
      }
      if (const auto it = index.find(driver.get_master_node()); it != index.end()) {
        producers[i].push_back(it->second);
        ++readers[it->second];
      }
    }
  }
  // Without the nodes that only read from cycles, the cycles are left and what lies between them. Those words are split.
  std::vector<uint32_t> ends;
  for (uint32_t i = 0; i < count; ++i) {
    if (readers[i] == 0) {
      ends.push_back(i);
    }
  }
  for (size_t head = 0; head < ends.size(); ++head) {
    for (const auto from : producers[ends[head]]) {
      if (--readers[from] == 0) {
        ends.push_back(from);
      }
    }
  }
  std::vector<uint32_t> first(count + 1);  // the parts of a node: its bits, or one for the whole word
  std::vector<bool> split(count);
  for (uint32_t i = 0; i < count; ++i) {
    split[i] = readers[i] != 0 && builds_bits(nodes[i]);
    first[i + 1] = first[i] + (split[i] ? static_cast<uint32_t>(gu::bits_of(nodes[i].create_driver_pin(0))) : 1);
  }
  struct Edge {
    uint32_t from, to;
  };
  std::vector<Edge> edges;
  for (uint32_t i = 0; i < count; ++i) {
    for (auto part = first[i]; part < first[i + 1]; ++part) {
      const auto needs = [&](const hhds::Pin_class& pin, int lo, int hi) {
        if (pin.is_invalid() || pin.is_const()) {
          return;
        }
        const auto it = index.find(pin.get_master_node());
        if (it == index.end()) {
          return;
        }
        const auto from = it->second;
        if (!split[from]) {
          edges.push_back({first[from], part});
          return;
        }
        const auto width = static_cast<int>(first[from + 1] - first[from]);
        for (auto bit = lo; bit < hi; ++bit) {
          // Above its width a word repeats its sign or is zero.
          if (bit < width || !gu::is_unsign(pin)) {
            edges.push_back({first[from] + static_cast<uint32_t>(std::min(bit, width - 1)), part});
          }
        }
      };
      const auto whole = [&](const hhds::Pin_class& pin) { needs(pin, 0, pin.is_invalid() || pin.is_const() ? 0 : std::max(1, gu::bits_of(pin))); };
      if (split[i]) {
        const auto bit = static_cast<int>(part - first[i]);
        port_reach::step_bit_range(nodes[i], bit, bit + 1, needs, whole);
      } else {
        for (const auto& sink : nodes[i].inp_sorted_pins()) {
          whole(sink.get_driver_pin());
        }
      }
    }
  }
  const auto parts = first[count];
  std::vector<uint32_t> waits(parts), at(parts + 1);
  for (const auto& [from, to] : edges) {
    ++waits[to];
    ++at[from + 1];
  }
  for (uint32_t part = 0; part < parts; ++part) {
    at[part + 1] += at[part];
  }
  std::vector<uint32_t> next(edges.size());
  {
    auto fill = at;
    for (const auto& [from, to] : edges) {
      next[fill[from]++] = to;
    }
  }
  std::vector<uint32_t> order;
  order.reserve(parts);
  for (uint32_t part = 0; part < parts; ++part) {
    if (waits[part] == 0) {
      order.push_back(part);
    }
  }
  for (size_t head = 0; head < order.size(); ++head) {
    for (auto e = at[order[head]]; e < at[order[head] + 1]; ++e) {
      if (--waits[next[e]] == 0) {
        order.push_back(next[e]);
      }
    }
  }
  Bit_order out;
  out.steps.reserve(order.size());
  for (const auto part : order) {
    const auto i = static_cast<uint32_t>(std::upper_bound(first.begin(), first.end(), part) - first.begin()) - 1;
    out.steps.push_back({nodes[i], split[i] ? static_cast<int>(part - first[i]) : -1});
  }
  for (uint32_t i = 0; i < count; ++i) {
    if (std::any_of(waits.begin() + first[i], waits.begin() + first[i + 1], [](uint32_t left) { return left != 0; })) {
      out.cyclic.push_back(nodes[i]);
    }
  }
  return out;
}

}  // namespace livehd::synth
