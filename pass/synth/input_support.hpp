// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The regions of a design are mapped one by one, and the logic of one region may read what another one computes from its own
// outputs: the bits of the two buses follow each other, no bit follows itself. A mapper only keeps the function of each
// output. It may leave an output of the mapped region with a path from an input that the function does not depend on, for
// example after a resubstitution through a node of another output. Alone that is only a false path. Together with the path
// of the other region it can close a combinational loop that the design does not have.
//
// The rule that prevents it needs no view of the other regions, so a cached body stays valid everywhere: a mapped output has
// a path only from the inputs its source logic reads.
#include <cstdint>
#include <span>

#include "cell_netlist.hpp"
#include "lnet.hpp"

namespace livehd::synth {

struct Input_support {
  uint32_t outputs = 0;     // outputs with a path from an input that their source logic does not read
  uint32_t pairs = 0;       // such pairs of an output and an input
  uint32_t added = 0;       // cells
  uint32_t removed = 0;     // cells that nothing reads any more
  double area = 0;          // the change, in Liberty area
  uint32_t unrepaired = 0;  // outputs left as they were: no way to write the cofactor in this library
};

enum class Cell_indices : uint8_t {
  renumber,
  // Someone holds indices of cells (the names of the instances are made of them). A cell that nothing reads any more becomes
  // a constant without inputs, which is not written. New cells follow the others.
  keep,
};

// Give every output of `cells` that breaks the rule its own copy of the gates that the extra inputs reach, with those inputs
// at a constant. The function of the output does not change, because it does not depend on them. The copy is simplified and
// shares the gates it has in common with the netlist. An input or an output whose byte is set can not be part of a
// combinational loop (a register drives or reads it) and is not looked at. Latch inputs never are.
Input_support restore_input_support(const Lnet& logic, const Cell_library& library, Cell_netlist& cells, Cell_indices indices = Cell_indices::renumber,
                                    std::span<const uint8_t> exempt_inputs = {}, std::span<const uint8_t> exempt_outputs = {});

}  // namespace livehd::synth
