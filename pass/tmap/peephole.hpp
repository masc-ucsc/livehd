// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Peephole rewrites of a mapped region across the boundaries of its cover. The cover chooses
// one cell per cut, and two neighbouring cells of two cuts often compute together what one smaller cell (or two
// others) does, or keep an inverter a reader or a driver could absorb. Three rewrites, each taken only when the area
// drops and the timing allows:
//
// - Cones. From every cell, cones of up to five neighbouring cells with at most six leaves are grown towards the
//   inputs. The function of a cone (from the cells' truth tables) is looked up in the match library; it is replaced by
//   one cell, or by two cells found from its cofactors (an inner cell over a bound set of leaves, a root cell over the
//   inner output and the other leaves). Cells of the cone that read nothing outside it leave the netlist.
// - Shared input inverters. An inverter read by several cells leaves when every reader can read its input instead,
//   as the cell of the function with that input complemented.
// - Output inverters. A cell read by an inverter becomes the cell of its complement and drives the inverter's net;
//   its other readers read that net, with their input complemented.
//
// Timing: the netlist is timed with the loads every cell sees, and required times come back from the outputs (a
// target the netlist misses is relaxed to what it reaches, as in the mapper). A rewrite may not make the output it
// changes later unless that output keeps a slack of the guard band, nor load an input net with less slack than the
// guard band. Each pass runs over the netlist from the outputs, so a rewrite tightens the required times of what
// it reads before those cells are visited.
#include <cstdint>
#include <span>
#include <vector>

#include "cell_netlist.hpp"
#include "match_library.hpp"

namespace livehd::tmap {

struct Peephole_options {
  // The boundary as tmap::map gets it (Map_options): per source then latch output, per output then latch input.
  std::span<const double> arrival, input_slew_ps, required, output_load_ff;
  double target = 0;    // required time of every output when `required` is empty; 0: the netlist's worst arrival
  uint32_t rounds = 2;  // passes of the three rewrites while one changes something
  uint32_t cone_cells = 5;
  uint32_t cones = 48;    // cones grown per root
  uint32_t readers = 4;   // a cell with more reader pins is not drawn into a cone
  bool duplicate = true;  // a cone may keep cells other readers still need (their logic is then duplicated)
  bool fixed_bounds = false;  // required already includes each output's own guard and any unavoidable miss
  double guard = 0.10;    // the guard band, as a fraction of the latest required time (untimed: at least one level)
};

struct Peephole_stats {
  uint32_t collapsed = 0;   // cones replaced by one cell
  uint32_t decomposed = 0;  // cones replaced by two cells
  uint32_t inputs = 0;      // shared inverters absorbed by all their readers
  uint32_t outputs = 0;     // inverters absorbed by complementing their driver
  uint32_t removed = 0;     // cells that left (a new inner cell counts back)
  double area_before = 0, area_after = 0;
  [[nodiscard]] uint32_t rewrites() const { return collapsed + decomposed + inputs + outputs; }
};

// Rewrites `net` in place: a netlist as tmap::map emits it, before fanout buffers (one with them is left alone).
// `roots` is per cell (Map_result::roots) and follows the cells: a cell that keeps its net keeps its root, a cell that
// takes over an inverter's net takes its root, a new inner cell realizes no subject literal. With no rewrite the
// netlist is untouched; otherwise the cells are renumbered in topological order.
Peephole_stats peephole(synth::Cell_netlist& net, std::vector<uint32_t>& roots, const Match_library& library, const Peephole_options& options);

}  // namespace livehd::tmap
