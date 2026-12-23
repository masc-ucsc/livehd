// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// Renaming the body-less declaration of a placed cell.
#include <string>

#include "hhds/graph.hpp"

namespace livehd::placement {
// Point an instance of a body-less custom declaration at `name`, declared with
// the same pins (port ids, widths, sign, loop breaks) when absent: a geometry
// template of the same cell, such as a multi-row master's rail twin, which
// differs only in its physical PG rails. Every pin, edge and pin attribute
// stays. A declaration with a body, or another declaration under `name` with
// other pins, throws std::invalid_argument.
void change_custom_declaration(hhds::Node_class node, const std::string& name);
}  // namespace livehd::placement
