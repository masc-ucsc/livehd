// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstddef>
#include <iosfwd>
#include <memory>
#include <string>

#include "report.hpp"

namespace livehd::timing::fast {

// The wires that synthesis assumed for a netlist against those of its placement, by fanout. The cells of `flat` still name
// their region (attrs::synth_region_id), so the estimate is the one the unplaced timer makes.
struct Wire_check {
  static constexpr std::array<size_t, 8> kFanout{1, 2, 3, 5, 9, 17, 33, 65};  // the first fanout of each row
  struct Row {
    size_t nets = 0;
    double estimated_um = 0, placed_um = 0;
    double estimated_ps = 0, placed_ps = 0;  // of the wire to a mean reader, summed over the nets
  };
  std::array<Row, kFanout.size()> rows;
  [[nodiscard]] Row total() const;
  [[nodiscard]] std::string json() const;
};

// Nets without a placed wire do not count. `nets` gets one line per net with what the estimate knows about it.
Wire_check check_wires(const hhds::Graph& flat, const Cell_types& types, const physical::Unplaced_wire& estimate,
                       const std::shared_ptr<const physical::Parasitics>& placed, std::ostream* nets = nullptr);

}  // namespace livehd::timing::fast
