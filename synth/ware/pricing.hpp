// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "match_library.hpp"
#include "physical_record.hpp"
#include "tmap.hpp"

namespace livehd::ware {
struct Price {
  double area = 0;
  double delay = 0;
  double violation = 0;
  bool clock_checks = true;
  bool better_than(const Price& other, bool fastest) const;
};

// Local setup estimate for one candidate. The design timer still owns the
// verdict on the assembled netlist, including the actual loads at its ports.
Price price(hhds::Graph& graph, const tmap::Match_library& tech, const synth::Ware_environment& env, const synth::Physical_record::Region* profile, double area,
            double budget, const std::map<hhds::Pid, std::string>& ports);
}  // namespace livehd::ware
