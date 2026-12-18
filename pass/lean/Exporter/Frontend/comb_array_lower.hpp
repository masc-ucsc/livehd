// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <memory>

#include "hhds/graph.hpp"

namespace lean_export {

std::shared_ptr<hhds::Graph> lower_comb_arrays_copy(const std::shared_ptr<hhds::Graph>& graph, hhds::GraphLibrary& scratch, size_t* lowered = nullptr);

}
