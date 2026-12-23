// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <memory>

#include "hhds/graph.hpp"
#include "tmap.hpp"

namespace livehd::tmap {

// Map a whole design with BSYN: prepare a private copy of the source, blast and restructure every region, cover it with
// cells of the Liberty and stitch the result. The source graphs stay immutable, state and ports keep their names and
// meaning, and a failure returns no partial design. Calls that share a graph library are serialized by the caller.
synth::Tmap_result map_design(const std::shared_ptr<hhds::Graph>& top, const synth::Tmap_options& request);

}  // namespace livehd::tmap
