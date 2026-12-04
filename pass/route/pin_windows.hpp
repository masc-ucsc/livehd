// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "pass/route/route.hpp"

namespace livehd::physical {
struct Technology;
}
namespace livehd::routing {
// Try alternative routes around failed terminals on the legalized output frame. Commit only an
// independently verified decrease in opens. The original routing pass keeps its own statistics.
void repair_pin_windows(const Frame&, const Settings&, const physical::Technology&, int trials, Outcome&, int probes = 0,
                        int terminal_limit = 0, int batch_terminals = 0, int joint_checks = 0, int endpoint_batch = 0,
                        double timing_margin_ps = 0);
}  // namespace livehd::routing
