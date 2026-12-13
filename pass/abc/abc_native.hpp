// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <memory>

#include "abc_map.hpp"

namespace livehd::abc {

// Install the ABC Boolean rewrite hook and construct a native cover for its result.
std::unique_ptr<synth::Region_backend> native_cover(Map_options& options, unsigned wire_cost, bool peephole);

}  // namespace livehd::abc
