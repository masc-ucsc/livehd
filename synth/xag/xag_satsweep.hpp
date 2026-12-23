// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "residual.hpp"
#include "xag.hpp"

namespace livehd::xag {
// Simulation-guided SAT sweeping (fraiging) of a whole XAG. Random and
// justified simulation signatures propose classes of possibly equivalent nodes
// (complements included, constants as the all-zero class); an incremental
// CaDiCaL instance proves each candidate pair under a conflict cap, and the
// counterexample of a refuted pair is simulated so it splits every class it
// separates. A node is replaced only by an earlier node of its class whose
// level is not greater: a fast carry never collapses into its ripple twin, and
// no output gets deeper. Deterministic: fixed seeds, conflict and call caps and
// counted work only (no wall clock).
struct Sat_sweep_options {
  uint32_t conflicts = 100;     // per SAT call; an undecided call keeps the pair apart
  uint32_t max_calls = 2000;    // SAT calls per graph
  uint32_t recycle = 100;       // calls between solver rebuilds (keeps the clause database small)
  uint32_t words = 16;          // initial random 64-pattern simulation words
  uint32_t justify_rounds = 4;  // rounds of patterns justified to split apparent classes
  uint32_t max_words = 64;      // complete simulation words kept (bounds memory: 8 bytes per node and word)
  uint32_t max_nodes = 2000000;
};

struct Sat_sweep_result {
  Status status = Status::invalid;  // feasible: graph/outputs hold a complete (possibly unchanged) network
  Xag graph;                        // every source first, in its original order; only the outputs' cones
  std::vector<Xsignal> outputs;     // same order and polarity as the request
  uint64_t candidates = 0;          // simulation classes with a possible merge (0: no solver was built)
  uint64_t sat_calls = 0;
  uint64_t merged = 0;     // nodes replaced by a proven-equivalent (or complementary) earlier node
  uint64_t constants = 0;  // nodes proven constant
  uint64_t refuted = 0;
  uint64_t undecided = 0;
  uint64_t deeper = 0;   // candidate representatives skipped because they are deeper
  bool limited = false;  // the call cap or the work budget ended the search early
};

// Every output keeps its function; sources keep their names and order. Never
// mutates `source`. A refusal (invalid input, node limit, work exhausted
// before a complete rebuild) returns no graph.
Sat_sweep_result sat_sweep_xag(const Xag& source, std::span<const Xsignal> outputs, const Sat_sweep_options& options, Budget& work);

// The SAT sweep step of a region cleanup: sweeps a residual
// network in place under its own allowance (options.sat_sweep_work; `search`
// lends only its process admission) and accumulates its counters into `report`. The swept network replaces the
// incumbent only when its AND/XOR cost drops and no output gets deeper.
// Returns whether it replaced it.
bool sat_sweep_residual(Residual_network& network, const Residual_options& options, Budget& search, Residual_report& report);
}  // namespace livehd::xag
