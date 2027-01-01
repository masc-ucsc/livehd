// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The synthesis partition: which logic one mapper run sees.
//
// Natural cone boundaries limit the impact of local edits. When packing is
// enabled, budget about a tenth of the graph per color, rounded up in units
// of 512, and at least 4096: smaller colors of a small design hide the logic
// they have in common. At most 16384: an edit maps its whole color again, so
// a larger design gets more colors and not larger ones. What the border of a
// color hides on a slow path, the synthesis joins later. Walls and indivisible
// operators and the input cones of connected SRAMs can exceed the budget.
//
//   1. WALLS. A memory, a stateful instance, an adder wider than 12 bits, a
//      multiplier or divider from about 12 x 12 bits, and a barrel shifter are
//      each a seed. An SRAM also takes its address, data and enable logic up to
//      and including launch registers or other SRAMs. Arrays lowered to logic
//      end the walk. A wall takes the wiring that gives it meaning: the slices
//      of its output and the packing only it reads. Arithmetic that feeds only
//      other arithmetic (a multiply into its accumulate) stays with it, also when
//      it is too small to be a wall itself. A shift
//      by `index * scale + bias` picks a word: it is a mux, not a barrel.
//   2. CONES. The logic between walls splits into maximal fanout-free cones: a
//      node whose every reader is in one cone belongs to that cone. A register
//      goes with the cone of its data input. The output of a multi-bit mux ends
//      a cone too; its select and its arms stay with it, so the mapper sees the
//      whole selection.
//   3. OVERLAP. Behind each cone a boundary observes lies all the logic one run
//      could optimize for it. Two such cones become one color when they share at
//      least half of the smaller one, the pair sharing the most first, until no
//      pair does. Cones that share nothing never join: neither can help the
//      other. A cone that holds only wiring follows its neighbour.
//   4. SHARED LOGIC. What several of those colors read is a color of its own, one
//      per distinct set of readers. The set only shrinks downstream, so a path
//      through this logic never returns to a color it left.
//   5. CLOCK AND RESET. Logic that only clock or reset pins observe is on no data
//      path: it ends at other checks, and a reset can be pipelined. It never
//      joins or splits data cones. What data or an output port reads too stays
//      with data, but cones do not join because they read the same reset. The rest
//      of the reset logic is one color. A clock gate goes with its enable
//      latch, other clock logic with its registers when one color has them all, and
//      the rest of it is one color.
//
//   6. PACKING. Gather shared enable terms from the sampled end first. Small
//      colors prefer combinational neighbors over register crossings. Pack
//      remaining islands by instance. Walls and clock/reset colors stay fixed.
//      These groups have a budget of their own, 4096: filling the colors of rule
//      3 up to theirs would let an edit push small colors from one to the next.
//
// Nodes that compute the same value count as one and get one color, because one
// mapper run builds them once. Constants, constant wiring and the inversion of
// a port or a register (pass.partition), known bits and the index arithmetic of a word select (pass/synth/color_boundary.hpp)
// are handed to every color that reads them, so they never shape a boundary.

#include "color_common.hpp"
#include "hhds/graph.hpp"

namespace livehd::color {

// What makes one operator a wall: properties of that operator alone, never of how
// much logic surrounds it. Predicted sizes are graph/predict_abc_size.hpp units (a
// generic AIG). Fields rather than literals so a unit test can use a small graph.
struct Synth_rules {
  uint32_t adder_bits = 12;       // a wider Sum is a wall
  uint64_t operator_size = 1024;  // Mult/Div/shift: predicted size of a wall (a 12 x 12 multiplier)
  uint64_t small_size = 512;      // a color of a smaller predicted size joins a neighbor; 0: structural cones only, without size budgeting
  uint64_t floor_size = 4096;     // the least size budget of a color, whatever the size of the graph
  uint64_t color_size = 16384;    // the largest one
  uint64_t group_size = 4096;     // the budget where small colors join
  uint32_t shift_stages = 4;      // a shift by fewer select bits is a mux, not a barrel
};

class Color_synth {
public:
  explicit Color_synth(Color_opts opts, Synth_rules rules = {});
  void label(hhds::Graph* g);

private:
  Color_opts opts;
  Synth_rules rules;

  // Put a latch-based clock gate's latch in the color of its AND, where the mapper recognizes the pair.
  static void keep_clock_gates_whole(hhds::Graph* g, Node2Id& colors);
};

}  // namespace livehd::color
