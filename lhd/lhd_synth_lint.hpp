// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <span>

namespace hhds {
class Graph;
}

namespace lhd {
struct Options;
struct Result;

// An empty graph set records any diagnostics without marking graph checks complete.
void write_synth_lint(const Options& opts, Result& result, std::span<const hhds::Graph* const> roots = {});
}  // namespace lhd
