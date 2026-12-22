// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "pass/tmap/mapper.hpp"

namespace livehd::ssyn {
// The input has only ANDs and complemented edges. Its output and state
// boundary is fixed, but no technology cut or gate has been selected.
tmap::Map_result map_aig(const tmap::Subject&, const tmap::Match_library&, const tmap::Map_options&);
}  // namespace livehd::ssyn
