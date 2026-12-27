// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <utility>
#include <vector>

#include "graph/node_util.hpp"

// Cells in the wires of single bits of a bus.
namespace livehd::tmap {

// The bits from `lo` to before `hi` of `bus`, which has `width` bits.
inline hhds::Pin_class bus_lane(hhds::Graph& graph, const hhds::Pin_class& bus, int width, int lo, int hi) {
  if (width == 1) {
    return bus;
  }
  auto value = graph_util::create_get_mask(graph, bus, lo, hi).create_driver_pin(0);
  graph_util::set_ubits(value, hi - lo);
  return value;
}

// The value of the `width` bits of `bus` with `put(bit, take, what)` for every one that `bits` lists. `take()` is the pin of
// the bit as it was. The bits between two of them stay one lane.
template <class What, class Put>
hhds::Pin_class with_bits(hhds::Graph& graph, const hhds::Pin_class& bus, int width, const std::map<int, What>& bits, const Put& put) {
  namespace gu = graph_util;
  const auto lane = [&](int lo, int hi) { return bus_lane(graph, bus, width, lo, hi); };
  std::vector<std::pair<hhds::Pin_class, int>> lanes;  // least significant first, with their widths
  for (int bit = 0; bit < width;) {
    const auto at = bits.lower_bound(bit);
    if (const int end = at == bits.end() ? width : at->first; end > bit) {
      lanes.emplace_back(lane(bit, end), end - bit);
      bit = end;
      continue;
    }
    lanes.emplace_back(put(bit, [&] { return lane(bit, bit + 1); }, at->second), 1);
    ++bit;
  }
  if (lanes.size() == 1) {
    return lanes.front().first;
  }
  auto word = gu::create_typed_node(graph, Ntype_op::Concat);
  for (size_t i = 0; i < lanes.size(); ++i) {  // the most significant lane has the lowest ports
    const auto pid = static_cast<hhds::Port_id>(2 * (lanes.size() - 1 - i));
    gu::create_const(graph, *Dlop::create_integer(lanes[i].second)).connect_sink(word.create_sink_pin(pid + 1));
    lanes[i].first.connect_sink(word.create_sink_pin(pid));
  }
  auto value = word.create_driver_pin(0);
  gu::set_ubits(value, width);
  return value;
}

}  // namespace livehd::tmap
