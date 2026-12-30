// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>

#include "hhds/graph.hpp"

namespace livehd::synth {

// What trim_color_boundaries did to one graph.
struct Color_boundary_stats {
  uint64_t constant_values = 0;  // crossing values, once per reading color, with bits that this color now reads as constants
  uint64_t constant_bits = 0;    // those bits
  uint64_t wire_values = 0;      // the same for bits that it now reads from the value they come from
  uint64_t wire_bits = 0;
  uint64_t unread_values = 0;    // crossing values handed over through a mask of the bits something reads
  uint64_t unread_bits = 0;      // the bits those masks clear
  uint64_t amount_cells = 0;     // `index * scale + bias` cells copied into the color of the shift they drive
  void add(const Color_boundary_stats& o) {
    constant_values += o.constant_values;
    constant_bits += o.constant_bits;
    wire_values += o.wire_values;
    wire_bits += o.wire_bits;
    unread_values += o.unread_values;
    unread_bits += o.unread_bits;
    amount_cells += o.amount_cells;
  }
};

// Nothing constant, nothing twice and nothing unread crosses a color (synth.boundary_bits, on by default). Run on a colored
// graph right before the partitioner cuts it: a region reads another region's value as free inputs, so without this
//  * a bit the producer makes constant is unknown to the reader (a lane of a packed bus that is always 0, a tied
//    valid), and the reader builds logic for it;
//  * one signal can reach a region as bits of two values (the old state of a record, and its next state with one field
//    changed), and the region builds logic to choose between the two;
//  * a bit no reader asks for is still computed and exported by the producer.
// Each color reads a value with such bits as lanes, made of its own cells: constants (bit_facts), windows of the values that
// the bits come from (bit_sources), and windows of the value itself for all others. Unread bits: mask_unread_color_outputs
// (state_sweep.hpp). No proof search: these are linear walks, and every reader keeps the value it read on every bit it reads.
// Shift amounts: `index * scale + bias` (affine_amount.hpp) is copied into the color of every shift it drives, so only
// the index crosses. The blaster builds a word select over the index when it sees those cells and a full barrel over
// the amount when it does not; the cells themselves cost nothing in either color.
// Duplicate cells are not this step's business: the e-graph fold shares them (hash-consing, its `cse_merged` count) in
// every fold of every flow.
Color_boundary_stats trim_color_boundaries(hhds::Graph* graph);

}  // namespace livehd::synth
