// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "core/wire_estimate.hpp"
#include "hhds/graph.hpp"
#include "pass/place/rcx.hpp"
#include "synth/bsyn/wire_profile.hpp"

namespace livehd::tmap {
class Match_library;
}

namespace livehd::rcx {
// The same structural clock classification as the mapped fanout audit. A null library includes all clocks.
struct Ideal_clocks {
  const tmap::Match_library* cells = nullptr;
  bool primary = true;
  bool derived = false;
};
Snapshot synthesis(hhds::Graph& top, std::string_view liberty_text, const physical::Unplaced_wire& estimate, const bsyn::Ware_stretch& ware_stretch,
                   Ideal_clocks ideal);
}  // namespace livehd::rcx
