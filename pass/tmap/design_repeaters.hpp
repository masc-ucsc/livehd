// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <string_view>

#include "hhds/graph.hpp"
#include "match_library.hpp"
#include "pass/timing/report.hpp"

// Repeaters in the wires to the macros and the ports of a design that has no placement yet.
//
// The pin of a macro can be anywhere on its outline and a port anywhere around the design, so the wire estimate makes such a
// net long. The delay of a wire grows with the square of its length, and no strength of its driver changes that. A buffer
// every so often makes it linear. A fanout tree is no help: most of these nets have one reader.
//
// Each reader that is far away gets a wire of its own from the driver, and the logic behind a pin that is far away gets one
// together. Buffers cut it: the first comes sooner behind a weak driver, the last one later in front of a pin that is a large
// load. attrs::wire_span tells the timer how much metal belongs to each of them, so the way is as long as it was. A netlist
// that will be placed does not need this step: the placement plans its repeaters from the positions.
namespace livehd::tmap {

struct Repeater_options {
  // The wires on paths that take this much less than the slowest one get repeaters too: the logic of that one gets faster.
  float window = 0.2f;
};

struct Repeater_stats {
  uint32_t wires = 0;    // pins of a definition with repeaters
  uint32_t buffers = 0;  // in all of them
  uint32_t longest = 0;  // in one of them
  double area = 0;
};

// Adds them to the mapped design `top` of `library`, in place. `inputs` are those of its timing report. A design without a long
// wire, or a library without a buffer or timing, stays as it is, and so does a pin that has repeaters.
Repeater_stats add_repeaters(hhds::GraphLibrary& library, std::string_view top, const timing::fast::Report_inputs& inputs, const Match_library& cells,
                             const Repeater_options& options = {});

}  // namespace livehd::tmap
