// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Register replication for fanout (synth.fanout.replicate). A register whose Q
// fans out past synth.fanout.max gets up to `copies` replicas, each reading the
// same D, clock, reset, enable and initial value, so each copy drives a share of
// the readers. A replica costs a flop, a clock sink and one more load on every
// input net, so it pays only when the Q side is critical and the D side is not:
// with no timer before mapping, a register qualifies when the logic after Q is
// at least two levels deeper than the logic before D and at least half the
// deepest path of its definition (a word-level estimate: an adder or a compare
// costs log2 of its width, wiring costs nothing).
//
// Readers in another color go first: a replica moves into the color that reads
// it most, so a crossing 1:N net becomes N crossing 1:1 nets (D, which has the
// slack, crosses instead) and each region trees its own copy under the whole
// cap. Replicas left over split the readers in the register's own color, the
// readers with the deepest logic after them sharing the first copy.
//
// Runs on a colored graph right before it is cut into regions (Pass_partition's
// prepare_src seam), after synth.merge_registers, which would merge the copies
// back. A replica of register `r` is named `r__rep<k>`.
#include <cstdint>

#include "hhds/graph.hpp"

namespace livehd::synth {

struct Register_replicate_options {
  uint32_t copies = 0;       // replicas allowed per register (0 = off)
  uint32_t max_fanout = 16;  // synth.fanout.max: readers past it make a register a candidate
};

struct Register_replicate_stats {
  uint64_t candidates = 0;    // registers with more readers than max_fanout
  uint64_t not_critical = 0;  // of those, refused: the Q side is not deeper than the D side
  uint64_t registers = 0;     // registers replicated
  uint64_t copies = 0;        // replicas added
  uint64_t bits = 0;          // their bits
  uint64_t crossing = 0;      // replicas moved into another color
  void add(const Register_replicate_stats& o) {
    candidates += o.candidates;
    not_critical += o.not_critical;
    registers += o.registers;
    copies += o.copies;
    bits += o.bits;
    crossing += o.crossing;
  }
};

Register_replicate_stats replicate_registers(hhds::Graph* graph, const Register_replicate_options& options);

}  // namespace livehd::synth
