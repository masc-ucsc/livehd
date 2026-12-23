// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "residual.hpp"
#include "xag_lnet.hpp"

namespace livehd::xag {

struct Cleanup_result {
  Status status = Status::invalid;
  std::optional<Xag_region> region;
  Residual_report report;
  std::string reason;
};

// SAT sweep (options.sat_sweep, on its own allowance) and one residual round over every output and next-state cone
// of a region. The boundary keeps its order and names. A refusal returns no region, or the swept one when only the
// residual round was refused.
Cleanup_result clean_region(const Xag_region& source, const Residual_options& options, Budget& search);

}  // namespace livehd::xag
