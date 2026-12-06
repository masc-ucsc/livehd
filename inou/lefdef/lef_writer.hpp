// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <map>
#include <string>

#include "physical.hpp"

namespace livehd::physical {
// LEF 5.8 cell library holding only MACRO abstracts, read after the technology
// LEF: VERSION/BUSBITCHARS/DIVIDERCHAR, the macros in name order, END LIBRARY.
// It has no UNITS (read_lef would replace the technology DBU) and no SITE.
// Writes macro dimensions, class, symmetry, properties, pins, ports and obstructions.
// Diagonal polygons retain source vertices. Coordinates must be representable in integral DBU.
// Pins without ports are preserved. A synthesized blockage needs an explicit extent for export.
std::string write_lef_macros(const std::map<std::string, Macro>& macros, int64_t dbu);
}  // namespace livehd::physical
