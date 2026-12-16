// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "backtiming.hpp"

namespace livehd::bsyn {

// A request names a live logical region with exactly one automatic
// multiplier. No graph handles escape the preparation of either cover.
struct Generator_score {
  Score nominal;
  std::optional<Score> scaled;
  std::string region;
  unsigned stages = 0;
};

Generator_score measure_generator(hhds::Graph& top, const fast::Report_inputs& inputs, const tmap::Match_library& cells, const Options& options,
                                  std::span<const std::string> regions, const Score* reference = nullptr);
bool prefer_generator(const Generator_score& base, const Generator_score& next, const Options& options, std::string& reason);
}  // namespace livehd::bsyn
