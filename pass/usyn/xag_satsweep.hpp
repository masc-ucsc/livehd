// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <atomic>
#include <cstdint>
#include <span>
#include <vector>

#include "residual.hpp"
#include "xag.hpp"

namespace livehd::usyn {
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

// USYN's logic libraries stay solver-free: the target that links the solver
// (//pass/usyn:xag_satsweep) installs sat_sweep_xag here, and callers read it.
using Sat_sweep_fn = Sat_sweep_result (*)(const Xag&, std::span<const Xsignal>, const Sat_sweep_options&, Budget&);
inline std::atomic<Sat_sweep_fn>& sat_sweep_provider() {
  static std::atomic<Sat_sweep_fn> provider{nullptr};
  return provider;
}
// Installs sat_sweep_xag as the provider (only callable from code that links //pass/usyn:xag_satsweep).
void install_sat_sweep();

// The pass.usyn.sat_sweep step of the final CMOS cleanup: sweeps a residual
// network in place under its own allowance (options.sat_sweep_work; `search`
// lends only its process admission) and accumulates its counters into `report`. The swept network replaces the
// incumbent only when its AND/XOR cost drops and no output gets deeper.
// Returns whether it replaced it. Without an installed provider it records a
// limit and changes nothing.
inline bool sat_sweep_residual(Residual_network& network, const Residual_options& options, Budget& search, Residual_report& report) {
  const auto provider = sat_sweep_provider().load();
  if (!provider) {
    report.limits.push_back("SAT sweep provider not linked");
    return false;
  }
  std::vector<Xsignal> roots;
  for (const auto& output : network.outputs) {
    roots.push_back(output.signal);
  }
  Sat_sweep_options sweep;
  sweep.conflicts = options.sat_sweep_conflicts;
  sweep.max_calls = options.sat_sweep_calls;
  sweep.max_nodes = options.max_nodes;
  // Its own fixed allowance, not a slice of `search`: the final cleanup runs
  // after the endpoint search has usually spent the design remainder, and a
  // per-region cap keeps the sweep deterministic and bounded on its own. Only
  // process admission (memory/time refusal) is shared and stays sticky.
  Budget trial_work{options.sat_sweep_work};
  trial_work.admission = search.admission;
  trial_work.admission_interval = search.admission_interval;
  auto trial = provider(network.graph, roots, sweep, trial_work);
  if (trial_work.resource_exhausted) {
    search.resource_exhausted = search.exhausted = true;
  }
  report.sat_sweep_candidates += trial.candidates;
  report.sat_sweep_calls += trial.sat_calls;
  report.sat_sweep_refuted += trial.refuted;
  report.sat_sweep_undecided += trial.undecided;
  report.sat_sweep_work += trial_work.consumed;
  if (trial.limited || trial.status != Status::feasible) {
    report.limits.push_back("SAT sweep call/work bound");
  }
  if (trial.status != Status::feasible || trial.merged + trial.constants == 0) {
    return false;
  }
  // Live AND/XOR weights, the scale of Residual_network::estimated_cost.
  const auto cost = [&](const Xag& graph, std::span<const Xsignal> outputs) {
    uint64_t total = 0;
    std::vector<bool> live(graph.size());
    for (const auto output : outputs) {
      live[output.id] = true;
    }
    for (size_t end = graph.size(); end > 1; --end) {
      const auto& node = graph.node(static_cast<Id>(end - 1));
      if (live[end - 1] && (node.kind == Xag::Kind::and_gate || node.kind == Xag::Kind::xor_gate)) {
        total += node.kind == Xag::Kind::and_gate ? options.and_cost : options.xor_cost;
        live[node.inputs[0].id] = live[node.inputs[1].id] = true;
      }
    }
    return total;
  };
  const auto before = cost(network.graph, roots), after = cost(trial.graph, trial.outputs);
  bool deeper = false;
  for (size_t i = 0; i < roots.size(); ++i) {
    deeper |= trial.graph.node(trial.outputs[i].id).level > network.graph.node(roots[i].id).level;
  }
  if (after >= before || deeper) {
    return false;
  }
  report.sat_sweep_merged += trial.merged + trial.constants;
  network.graph = std::move(trial.graph);
  for (size_t i = 0; i < roots.size(); ++i) {
    network.outputs[i].signal = trial.outputs[i];
  }
  network.estimated_cost = after;
  report.cost_after = after;
  return true;
}
}  // namespace livehd::usyn
