// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "core/wire_estimate.hpp"
#include "hhds/graph.hpp"
#include "pass/place/rcx.hpp"
#include "synth/bsyn/wire_profile.hpp"

namespace livehd::rcx {
Snapshot synthesis(hhds::Graph& top, std::string_view liberty_text, const physical::Unplaced_wire& estimate, const bsyn::Ware_stretch& ware_stretch);
}  // namespace livehd::rcx
