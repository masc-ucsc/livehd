// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "size_plan.hpp"

namespace livehd::tmap {

// The adjacent strengths have the same function, pins and row as the current master.
struct Drive_steps {
  uint32_t weaker = timing::fast::no_index, stronger = timing::fast::no_index;
  double fanout = 0;
};

// On entry the current timing includes any sizing-plan replay. On return the
// timer and its netlist describe the last verified combination of strengths.
void size_frozen(timing::fast::Synth_timing& session, const timing::fast::Report_inputs& inputs, const Design_size_options& options,
                 const Size_plan::Groups& groups, const std::vector<uint8_t>& editable, const std::vector<Drive_steps>& steps, Design_size_stats& stats,
                 uint64_t& spent);

}  // namespace livehd::tmap
