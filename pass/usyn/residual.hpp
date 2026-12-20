// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>

#include "xag.hpp"

namespace livehd::usyn {

struct Residual_output {
  Xsignal signal;
  bool endpoint_input = false;  // prioritize this output's cone
};

struct Residual_options {
  uint32_t and_cost = 2;
  uint32_t xor_cost = 4;
  uint32_t depth_slack = 0;
  uint32_t max_nodes = 2000000;
  uint32_t rewrite_cuts = 8;
  uint32_t balance_dup_limit = 0;
  uint32_t sweep_inputs = 16;            // exact-sweep support width, 1..16
  uint32_t p1_sweep_inputs = 6;          // P1 (light, pre-selection) sweep width, 1..16
  uint64_t sweep_table_words = 1 << 20;  // retained truth-table words (8 bytes each), bounds sweep memory
  uint32_t mux_balance_min_arms = 3;
  uint32_t mux_balance_area_pct = 25;  // max estimated-cost growth for a depth win
  uint32_t windows = 100000;
  uint32_t window_nodes = 256;
  uint32_t resub_inputs = 8;
  uint32_t divisors = 32;
  uint32_t divisor_scan = 128;
  uint32_t inserted = 2;
  uint64_t window_work = 100000;
  uint64_t stage_work = 20000000;
  // Stage budgets grow with the network: a stage on N nodes gets max(stage_work, stage_work_per_node * N), so a
  // large region is not held to the budget sized for a small one. 0 keeps stage_work alone.
  uint64_t stage_work_per_node = 0;
  uint64_t stage_budget(uint64_t nodes) const {
    if (nodes && stage_work_per_node > unlimited_work / nodes) {
      return unlimited_work;
    }
    return std::max(stage_work, stage_work_per_node * nodes);
  }
  bool zero_gain = true;  // equal-cost rewrites must reduce depth
  bool npn4 = false;
  bool allow_xor = true;  // false keeps rewrite and resubstitution closed over ANDs and complemented edges
  bool sweep = false;
  bool balance = false;
  bool preserve_blocks = false;
  bool mux_balance = false;  // pass.usyn enables it by default
  bool mux_balance_per_chain = false;  // keep each chain's tree only where that chain gets shallower
  bool rewrite = true;
  bool resubstitute = true;
  // pass.usyn.sat_sweep: simulation-guided SAT sweeping of the final CMOS
  // cleanup network (xag_satsweep.hpp); optimize_residual itself never runs it.
  bool sat_sweep = false;
  uint32_t sat_sweep_conflicts = 100;   // per SAT call
  uint32_t sat_sweep_calls = 2000;      // SAT calls per region network
  uint64_t sat_sweep_work = 200000000;  // counted work per region network
};

bool valid_residual_options(const Residual_options& options);

struct Residual_report {
  bool operator==(const Residual_report&) const = default;
  uint64_t cost_before = 0;
  uint64_t cost_after = 0;
  uint64_t sop_roots = 0;
  uint64_t sop_cofactors = 0;
  uint64_t sweep_confirmations = 0;
  uint64_t sweep_wins = 0;
  uint64_t balance_groups = 0;
  uint64_t balance_wins = 0;
  uint64_t balance_duplicates = 0;
  uint64_t mux_chains = 0;
  uint64_t mux_arms = 0;
  uint64_t mux_wins = 0;
  uint64_t rewrite_windows = 0;
  uint64_t rewrite_wins = 0;
  uint64_t resub_windows = 0;
  uint64_t resub_wins = 0;
  uint64_t candidates = 0;
  uint64_t depth_rejections = 0;
  uint64_t cost_rejections = 0;
  uint64_t reference_visits = 0;
  uint64_t sat_sweep_candidates = 0;  // the sat_sweep counters stay 0 unless pass.usyn.sat_sweep (never cached)
  uint64_t sat_sweep_calls = 0;
  uint64_t sat_sweep_merged = 0;
  uint64_t sat_sweep_refuted = 0;
  uint64_t sat_sweep_undecided = 0;
  uint64_t sat_sweep_work = 0;
  bool skipped = false;
  bool exhausted = false;
  std::vector<std::string> limits;
};

struct Residual_network {
  Xag graph;
  // Same order/polarity as the requested outputs. Source order and names are
  // preserved, including unused ports. Only live combinational logic remains.
  std::vector<Residual_output> outputs;
  // Conservative structural-change flags for the one endpoint feedback round.
  std::vector<bool> affected;
  uint64_t estimated_cost = 0;
};

struct Residual_result {
  Status status = Status::invalid;
  std::optional<Residual_network> network;
  Residual_report report;
  std::string reason;
};

// Native cleanup -> rewrite4 -> bounded resubstitution -> cleanup. The caller
// supplies every protected output: DOMINO inputs, POs and special-state ports.
// All replacements preserve their functions on an exact common input basis.
// Shared nodes earn deletion credit only after their final reference vanishes.
// Equal-cost replacements must strictly reduce depth. AND/XOR weights are
// positive area proxies; complemented edges are free in
// this proxy, not a promise about physical CMOS inversion cost. This operation
// neither changes state nor invokes ABC, a solver, or endpoint search itself.
// On an incomplete rebuild, no partial graph is returned; the input is intact.
Residual_result optimize_residual(const Xag& graph, std::span<const Residual_output> outputs, const Residual_options& options, Budget& work);

}  // namespace livehd::usyn
