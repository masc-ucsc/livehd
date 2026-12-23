// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "pass.hpp"

// BSYN's cover: every region of the colored design becomes an AND/XOR graph, is restructured, and is mapped to cells of
// the Liberty by pass/tmap. The backward search (backsynth.hpp) then edits the assembled design from its timed
// endpoints; it needs the whole hierarchy and runs in `lhd synth`.
class Pass_bsyn : public Pass {
public:
  explicit Pass_bsyn(const Eprp_var& var) : Pass("pass.bsyn", var) {}
  static void setup();
  // An allocation failure anywhere below fails with a `memory-exhausted` TIMEOUT-memory diagnostic.
  static void work(Eprp_var& var);

private:
  static void map(Eprp_var& var);
};
