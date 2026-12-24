// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <cstdint>

#include "hhds/graph.hpp"

// The port structure of the clocked Memory cells of one definition.
//
// merge: two writes at one address are one masked write port, for every memory.
//
// check: a memory whose declaration carries a port spec (attrs::memory_spec) is
// held to it. The accesses that can use one port are found with the prover
// (never active at two addresses; a read and a write never active together),
// an assignment to the declared ports is searched, and the cell is rebuilt with
// those ports. What does not fit is reported, and the cell keeps its ports.
//
// Every limit is a count, never a time: one design gives one answer.
namespace livehd::memport {

struct Options {
  bool warn = false;             // report a broken port spec as a warning
  int budget_k = 256;            // Prove_options::budget_k of every question
  int cone_max = 50000;          // Prove_options::cone_max
  size_t max_question = 4096;    // questions per memory; the rest is undecided
  uint64_t max_search = 200000;  // assignment steps per memory
};

struct Stats {
  size_t merged_writes = 0;  // writes that joined another write of the same row
  size_t shared = 0;         // accesses that moved to the port of another access
  size_t checked = 0;        // memories whose declared spec holds
  size_t broken = 0;         // memories with a reported port spec
};

// Transforms and checks every clocked memory of `g`. `broken` counts the
// reports; they are errors unless `options.warn`.
Stats run(hhds::Graph* g, const Options& options = {});

}  // namespace livehd::memport
