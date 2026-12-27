// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "wire_check.hpp"

#include <algorithm>
#include <format>
#include <ostream>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "attrs.hpp"
#include "bind_graph.hpp"
#include "placed_wire.hpp"

namespace livehd::timing::fast {

Wire_check::Row Wire_check::total() const {
  Row sum;
  for (const auto& row : rows) {
    sum.nets += row.nets;
    sum.estimated_um += row.estimated_um;
    sum.placed_um += row.placed_um;
    sum.estimated_ps += row.estimated_ps;
    sum.placed_ps += row.placed_ps;
  }
  return sum;
}

std::string Wire_check::json() const {
  const auto fields = [](const Row& row) {
    return std::format("\"nets\":{},\"estimated_um\":{:.1f},\"placed_um\":{:.1f},\"estimated_ps\":{:.1f},\"placed_ps\":{:.1f}", row.nets, row.estimated_um,
                       row.placed_um, row.estimated_ps, row.placed_ps);
  };
  auto out = std::format("{{{},\"by_fanout\":[", fields(total()));
  bool first = true;
  for (size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].nets) {
      out += std::format("{}{{\"from\":{},{}}}", first ? "" : ",", kFanout[i], fields(rows[i]));
      first = false;
    }
  }
  return out + "]}";
}

Wire_check check_wires(const hhds::Graph& flat, const Cell_types& types, const physical::Unplaced_wire& estimate,
                       const std::shared_ptr<const physical::Parasitics>& placed, std::ostream* nets) {
  Wire_check result;
  if (!estimate.active()) {
    return result;
  }
  const auto bound = bind_graph(flat, types);
  const auto& netlist = *bound.netlist;
  std::vector<uint32_t> context(netlist.cells(), 0);
  absl::flat_hash_map<uint32_t, uint32_t> regions;
  for (uint32_t cell = 0; cell < netlist.cells(); ++cell) {
    if (const auto& node = bound.cell_node[cell]; node.is_valid()) {
      const auto id = node.attr(attrs::synth_region_id).get_or(0);
      context[cell] = regions.try_emplace(id, static_cast<uint32_t>(regions.size())).first->second;
    }
  }
  std::vector<std::string> ports(netlist.cells());
  for (const auto& port : netlist.ports()) {
    ports[port.cell] = port.name;
  }
  absl::flat_hash_map<std::string, double> wires;
  for (const auto& net : placed->nets) {
    wires.emplace(std::string(net.driver), net.wire_length_um);
  }
  const auto assumed = star_wire(netlist, estimate, context);
  auto measured = assumed;
  Placed_wires(bound, placed).apply(measured);
  const size_t corners = types.corners();
  if (nets) {
    *nets << "driver\tfanout\tregions\tregion_um2\tports\tdesign_um2\testimated_um\tplaced_um\tpins_ff\testimated_ps\tplaced_ps\tplaced_max_ps\n";
  }
  const Star_estimate star(netlist, estimate, context);
  const auto compare = [&](uint32_t net, double length, std::span<const double>) {
    const auto driver = netlist.driver_of(net);
    const auto cell = netlist.cell_of(driver);
    const auto label = bound.cell_node[cell].is_valid() ? std::format("{}:{}", bound.name(cell), netlist.pin_type(driver).name) : ports[cell];
    const auto wire = wires.find(label);
    if (wire == wires.end()) {
      return;
    }
    const auto sinks = netlist.sinks_of(net);
    if (assumed.sink_res_kohm[sinks[0]] > 0 && measured.sink_res_kohm[sinks[0]] > 0) {
      return;  // the placement has it with other readers
    }
    const auto input = [&](uint32_t pin) {
      const auto type = netlist.type_of(netlist.cell_of(pin));
      return double(std::max(types.pin_cap(type, netlist.local_of(pin), 0, 0), types.pin_cap(type, netlist.local_of(pin), 0, 1)));
    };
    double pins_ff = 0, assumed_ps = 0, measured_ps = 0, measured_max = 0;
    for (const auto sink : sinks) {
      pins_ff += input(sink);
    }
    const auto& share = assumed.sharing;
    const double metal_ff = share.metal_behind(assumed.net_cap_ff[net * corners], sinks.size());
    for (const auto sink : sinks) {
      const double delay = measured.sink_delay_ps[sink * corners];
      assumed_ps += assumed.sink_res_kohm[sink] * (metal_ff + share.pins_behind(input(sink), pins_ff)) / double(sinks.size());
      measured_ps += delay / double(sinks.size());
      measured_max = std::max(measured_max, delay);
    }
    const auto at = std::ranges::upper_bound(Wire_check::kFanout, sinks.size()) - Wire_check::kFanout.begin() - 1;
    auto& row = result.rows[at];
    ++row.nets;
    row.estimated_um += length;
    row.placed_um += wire->second;
    row.estimated_ps += assumed_ps;
    row.placed_ps += measured_ps;
    if (nets) {
      std::vector<uint32_t> seen;
      size_t pins = 0;
      const auto count = [&](uint32_t pin) {
        const auto owner = netlist.cell_of(pin);
        if (!bound.cell_node[owner].is_valid()) {
          ++pins;
        } else if (std::ranges::find(seen, context[owner]) == seen.end()) {
          seen.push_back(context[owner]);
        }
      };
      count(driver);
      std::ranges::for_each(sinks, count);
      double area = 0;
      if (const auto areas = star.regions()) {
        for (const auto region : seen) {
          area += areas->colors.at(region);
        }
      }
      *nets << std::format("{}\t{}\t{}\t{:.2f}\t{}\t{:.1f}\t{:.3f}\t{:.3f}\t{:.3f}\t{:.4f}\t{:.4f}\t{:.4f}\n", label, sinks.size(), seen.size(), area, pins,
                           star.regions() ? star.regions()->design : 0, length, wire->second, pins_ff, assumed_ps, measured_ps, measured_max);
    }
  };
  visit_wires(netlist, estimate, compare, context);
  return result;
}

}  // namespace livehd::timing::fast
