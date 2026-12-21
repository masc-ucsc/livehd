// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <span>

#include "rapidjson/fwd.h"

namespace hhds {
class Graph;
}

namespace lhd {
struct Options;
struct Result;

// An empty graph set records any diagnostics without marking graph checks complete.
void write_synth_lint(const Options& opts, Result& result, std::span<const hhds::Graph* const> roots = {});
// Regenerate timing advice from this invocation's STA or its cached report.
void write_synth_hints(const Options& opts, Result& result, const rapidjson::Value* sta);
}  // namespace lhd
