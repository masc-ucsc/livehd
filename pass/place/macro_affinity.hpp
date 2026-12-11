// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <vector>

#include "dreamplace/native/placement.hpp"

namespace livehd::placement {
// synth.place.macro.affinity: macro-to-macro dataflow pulls for the macro-stage GP.
//
// The macro GP sees only the real nets: a memory whose data reach another memory through a few gates or a register
// stage feels that partner only through the cells in between, and those cells follow the density. This pass traces
// the netlist forward from every movable macro's output nets (driver to sinks) through standard cells, never through
// another macro, a fixed node or an IO, and over low-fanout nets only (clock, reset and broadcast nets are skipped).
// A register on the path starts a new stage. Every net that reaches another macro adds one bit to that pair, scaled
// by the path: stage_decay^stages * 4 / (3 + hops) (a direct net is 1). The two directions add up.
//
// Each pair becomes one optimizer-only pair anchor (DreamPlace::native::PairAnchor: a smoothed two-pin pull between the
// two macro centers, never a physical net) of weight weight * min(bits, bit_cap). The total is capped at max_share
// times the active real nets on movable macros, so the pulls never outweigh the macros' own connectivity.
struct Macro_affinity_options {
  bool    enabled     = false;
  double  weight      = 1;        // pull per bit-equivalent (1 = one direct two-pin net)
  double  max_share   = 1;        // total pull <= this x the active real nets touching a movable macro; 0: no cap
  int     max_stages  = 2;        // register stages a path may cross
  int     max_hops    = 32;       // nets followed inside one register stage
  double  stage_decay = .5;       // factor per register stage crossed
  int     max_fanout  = 32;       // nets with more pins (driver included) are not followed
  double  bit_cap     = 64;       // bit-equivalents per macro pair
  int64_t max_visits  = 1 << 20;  // standard cells visited per source macro (safety bound)
};
void validate_macro_affinity_options(const Macro_affinity_options&);

// Node roles for the trace, one per design node.
enum class Affinity_kind : std::uint8_t {
  blocked,  // fixed, masked: not traversed, nets through it still usable from the other pins
  logic,    // movable combinational standard cell
  reg,      // movable sequential standard cell (flop, latch): crossing it starts a new stage
  macro,    // movable hard macro (or native memory proxy): source and target, never traversed
  io        // IO terminal: a net with one is not followed at all
};

struct Macro_affinity_pair {
  int    first = -1, second = -1;  // design nodes, first < second
  int    stages = 0, hops = 0;     // the closest path seen (fewest stages, then hops), either direction
  int    nets   = 0;               // nets reaching the partner, both directions
  double bits   = 0;               // path-scaled bits, both directions, capped at bit_cap
  double weight = 0;               // pair anchor weight
};
struct Macro_affinity_report {
  int                              macros = 0;
  std::vector<Macro_affinity_pair> pairs;
  double                           real_nets    = 0;  // active nets touching a movable macro
  double                           total_weight = 0;  // sum of the pair weights (after the cap)
  double                           scale        = 1;  // cap factor applied to every pair
  int64_t                          visits       = 0;
  int                              truncated    = 0;  // sources that stopped at max_visits
};

// Traces the design's nets. kind has one entry per node; undirected (empty or one per net) marks nets whose first
// pin is not their driver: every pin of such a net drives it. Inactive nets (net_mask 0) are never followed.
Macro_affinity_report macro_affinity(const DreamPlace::native::Design& d, const std::vector<Affinity_kind>& kind,
                                     const std::vector<std::uint8_t>& undirected, const Macro_affinity_options& options);
std::vector<DreamPlace::native::PairAnchor> macro_affinity_anchors(const Macro_affinity_report& report);
}  // namespace livehd::placement
