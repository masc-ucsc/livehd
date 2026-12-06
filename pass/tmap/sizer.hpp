// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Discrete gate sizing of a mapped netlist (todo 2t-tmap, step 6): every cell may become another cell of the same
// function on the same pins (Match_library::sizes). The netlist keeps its structure, so it computes what it did.
//
// Delay sweeps visit the cells with negative slack, fanins first. A cell moves to the next larger size, or its
// latest input moves to another pin that reads the same way (the cell's function is symmetric in the two), when
// that improves the worst slack of its local region: its own output, and the nets that drive it, which see other
// pins. Area sweeps then move cells back to a smaller size where the local region keeps a slack that is not
// negative, or not worse than it was. A full timing of the netlist precedes every sweep. No trial netlists, no
// backtracking.
//
// This is the cold regional estimate of sizing: the netlist is one region, timed alone against its budget, and what
// it calls critical is local slack. It reads no Critical_targets (todo 2t-timecrit) and does not count toward that
// selector's cap. The sizing that does, on the timing of the whole design, is design_sizer.hpp.
#include <cstdint>
#include <functional>
#include <vector>

#include "cell_netlist.hpp"
#include "match_library.hpp"

namespace livehd::tmap {

struct Size_options {
  uint32_t              delay_sweeps = 3, area_sweeps = 2;
  // Required time of the outputs. 0: the worst arrival before sizing (the netlist is then only kept as fast).
  double                target = 0;
  std::vector<double>   arrival;         // per source, then per latch output; empty: 0
  std::vector<double>   input_slew_ps;   // per source, then per latch output; empty: library reference slew
  std::vector<double>   required;        // per output, then per latch input; empty: target
  std::vector<double>   output_load_ff;  // per output, then per latch input; empty: the library reference load
  std::vector<double>   wire_ff;         // per cell: the capacitance of the wire its output drives; empty: none
  std::function<bool()> admit;           // polled between cells; false stops the sizing where it is
};

struct Size_stats {
  uint32_t upsized = 0, downsized = 0, swapped = 0;  // moves, not cells: a cell may move in several sweeps
  double   area_delta = 0;
  bool     refused    = false;
};

// Nothing changes with an untimed library.
Size_stats size_netlist(synth::Cell_netlist& netlist, const Match_library& library, const Size_options& options);

}  // namespace livehd::tmap
