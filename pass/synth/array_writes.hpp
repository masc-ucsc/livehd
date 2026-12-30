// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>

#include "hhds/graph.hpp"

namespace livehd::synth {

struct Array_writes_stats {
  size_t writes = 0;   // shifts to a run-time position that a decoded index replaced
  size_t words = 0;    // whole-array values rebuilt from their windows
  size_t windows = 0;  // windows of these values that a cell drives
};

// A write to `a[index].field` at a run-time index reaches the graph as a read-modify-write of the whole array: a mask and the data
// shifted to `index*stride + offset`, and an And and an Or as wide as the array. Every `if` around it selects between two arrays.
//
// This gives each entry its own window instead: `index == entry ? data : old`, with the window at constant bits, and moves the
// conditions of the arms into that comparison. The bits that no write reaches pass through untouched, and a position outside the
// array writes nothing, as before. The position is any sum of constants and of indexes times constants whose windows do not overlap
// (affine_sum). A shift with overlapping windows, such as `a[i +: 8]`, keeps its barrel.
//
// Bitwise cells, multiplexers and constant wiring carry the windows on. A cell that needs the whole array reads them concatenated.
Array_writes_stats split_array_writes(hhds::Graph& graph);

// The mask of a window between two run-time positions is as long as their distance. Where that is the same for every index, as in
// `(i*8 + 10) - (2 + i*8)`, this makes it a constant, and constant folding then leaves a mask that split_array_writes() reads. Returns
// whether the graph has changed.
bool fold_window_sizes(hhds::Graph& graph);

}  // namespace livehd::synth
