// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>

#include "hhds/graph.hpp"
#include "pass/timing/report.hpp"

namespace livehd::tmap {
// Deletes the gates that no output, register or memory of a mapped design depends on.
//
// The mapper sees one region at a time. Its result can stop reading a signal that another region still computes, because
// the function it found does not depend on it, and a generated operator computes all the bits of its result. Inside one
// module nothing shows that, only the binding of the whole design does. The ports keep their bits. One that lost its
// gate reads as zero, and nobody looks at it.
//
// Registers and the instances of the source stay. Nothing is deleted from a design with an instance or logic the timer has
// no model for: it could read any signal.
struct Dead_gates {
  size_t gates = 0;  // of the definitions
  double area = 0;   // um2, of every occurrence
};
Dead_gates remove_dead_gates(hhds::Graph& top, const timing::fast::Report_inputs& inputs);
}  // namespace livehd::tmap
