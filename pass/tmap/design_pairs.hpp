// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "match_library.hpp"
#include "paired_cells.hpp"
#include "pass/timing/report.hpp"

namespace livehd::tmap {
// Pack two live gates of a single definition. Bind their distinct results simultaneously and
// roll back the batch if the whole-design timer finds a regression.
Pair_stats pack_design_pairs(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs, const Match_library& cells,
                             const Pair_options& options);
}  // namespace livehd::tmap
