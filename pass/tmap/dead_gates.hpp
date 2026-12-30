// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>

#include "hhds/graph.hpp"
#include "match_library.hpp"
#include "pass/timing/report.hpp"

namespace livehd::tmap {
// Deletes the cells that no output, macro or instance of a mapped design depends on, and folds the gates that read a constant.
//
// The mapper sees one region at a time. Its result can stop reading a signal that another region still computes, because
// the function it found does not depend on it, and a generated operator computes all the bits of its result. In the other
// direction a region does not know that every instance of it ties an input, or that the gates of another region found out
// that a signal never changes. Inside one module nothing shows that, only the binding of the whole design does. The ports
// keep their bits. One that lost its gate reads as zero, or as the constant it has, and nobody looks at it.
//
// A gate that reads constants, or one net on two pins, becomes the smallest cell of the library with what is left of its
// function: a buffer when that is one input, which the sizing takes out of a net that can do without it. The new cell is
// not larger, it is not slower at any load the old one could drive, and its limits are not tighter. Without such a cell
// the gate stays. The occurrences of a gate change together, so only what is constant in all of them counts.
//
// The macros and the instances of the source stay as they are, and so does the function of the gates in front of a clock
// pin. Without `registers` the registers, latches and clock gates stay too, with all they read. Nothing changes in a design
// with an instance or logic the timer has no model for: it could read any signal.
struct Dead_gates {
  // Each count is of the definitions, each area, in um2, of every occurrence.
  size_t gates = 0;
  double area = 0;
  size_t registers = 0;  // with the latches and clock gates
  double register_area = 0;
  size_t folded = 0;  // gates that became a smaller cell, and what that saved
  double folded_area = 0;
};
Dead_gates remove_dead_gates(hhds::GraphLibrary& library, hhds::Graph& top, const timing::fast::Report_inputs& inputs, const Match_library& cells,
                             bool registers);
}  // namespace livehd::tmap
