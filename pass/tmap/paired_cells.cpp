// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "paired_cells.hpp"

#include <algorithm>
#include <optional>

#include "truth.hpp"

namespace livehd::tmap {
namespace {
std::optional<Lane> lane_of(const liberty::Function_cell& cell, unsigned index, const liberty::timing::Cell* model) {
  const auto& [name, function] = cell.outputs[index];
  const auto truth = liberty::function_truth(function, cell.inputs);
  if (!truth) {
    return std::nullopt;
  }
  Lane lane{name, Lane_kind::buffer, {}, cell.max_fanout.at(index).value_or(0)};
  for (unsigned i = 0; i < cell.inputs.size(); ++i) {
    if (depends_on(*truth, i)) {
      lane.pins.push_back(i);
    }
  }
  if (lane.pins.size() == 1) {
    const auto x = kVar[lane.pins.front()];
    if (*truth != x && *truth != ~x) {
      return std::nullopt;
    }
    lane.kind = *truth == x ? Lane_kind::buffer : Lane_kind::inverter;
  } else if (lane.pins.size() == 2) {
    const auto a = kVar[lane.pins[0]], b = kVar[lane.pins[1]];
    if (*truth != ~(a & b) && *truth != ~(a | b)) {
      return std::nullopt;
    }
    lane.kind = *truth == ~(a & b) ? Lane_kind::nand2 : Lane_kind::nor2;
  } else {
    return std::nullopt;
  }
  if (model) {
    const auto output = model->pins.find(name);
    if (output == model->pins.end() || output->second.three_state) {
      return std::nullopt;
    }
    for (const auto pin : lane.pins) {
      if (!std::ranges::any_of(output->second.arcs, [&](const auto& arc) {
            return arc.related_pin == cell.inputs[pin] && arc.unsupported.empty() && arc.when.empty() && arc.delay[0] && arc.delay[1] && arc.slew[0]
                   && arc.slew[1];
          })) {
        return std::nullopt;
      }
    }
  }
  return lane;
}
}  // namespace

std::vector<Paired_cell> paired_cells(const std::string& text, const liberty::timing::Library* timing) {
  std::vector<Paired_cell> result;
  for (const auto& cell : liberty::scan_function_cells_text(text)) {
    if (cell.outputs.size() != 2 || cell.inputs.size() > 4 || cell.physical_barrier || !(cell.area > 0)) {
      continue;
    }
    const liberty::timing::Cell* model = nullptr;
    if (timing) {
      const auto at = timing->cells.find(cell.name);
      if (at == timing->cells.end() || !at->second.unsupported.empty()) {
        continue;
      }
      model = &at->second;
    }
    const auto a = lane_of(cell, 0, model), b = lane_of(cell, 1, model);
    if (!a || !b || a->pins.size() != b->pins.size()) {
      continue;
    }
    if (cell.inputs.size() == 1) {
      if (a->kind != Lane_kind::buffer && b->kind != Lane_kind::buffer) {
        continue;
      }
    } else {
      // Two NAND/NOR lanes can share zero, one or both inputs. Every declared data pin needs a driver.
      const auto shared = std::ranges::count_if(a->pins, [&](unsigned i) { return std::ranges::find(b->pins, i) != b->pins.end(); });
      if (a->pins.size() != 2 || cell.inputs.size() != 4u - static_cast<unsigned>(shared)) {
        continue;
      }
    }
    result.push_back({
        cell.name, cell.area, cell.inputs, {*a, *b}
    });
  }
  std::stable_sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.area < b.area; });
  return result;
}
}  // namespace livehd::tmap
