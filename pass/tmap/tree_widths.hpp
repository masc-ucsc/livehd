// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <vector>

#include "match_library.hpp"
#include "pass/timing/report.hpp"

// How wide the trees of a design are to be before it is placed.
//
// The widest tree that the fanout cap allows has the fewest buffers. But the wire of a stage grows with its readers, and so does the
// way to each of them. With resistive wires a stage of forty readers waits longer for its wire than two stages of six do for their
// wires and the buffer between them. The timer estimates the wires of a net from its readers (Unplaced_wire). So does this, for every width.
namespace livehd::tmap {

struct Tree_width {
  uint32_t loads = 0;   // the most of a stage. 0: as many as the cap allows
  uint32_t cell = ~0U;  // the buffer of its stages, a gate of the Match_library
};

// Per net of the timed design. Only the data and reset nets on the slowest paths get a width, and those with a pin beyond a limit
// of the library. `window`: how much more slack than the worst path those paths have, a fraction of the time that path takes.
// `limits_only`: just the nets with such a pin. A placement brings the urgent readers of a net together and plans the buffers for the
// others, so in the design that it gets a tree made for the estimated wires is one stage too many.
std::vector<Tree_width> tree_widths(timing::fast::Synth_timing& session, const timing::fast::Fanout_binding& binding, const Match_library& cells,
                                    const physical::Unplaced_wire& wire, float window, bool limits_only = false);

}  // namespace livehd::tmap
