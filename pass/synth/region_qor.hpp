// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The region driver's vocabulary shared with every backend: a region's QoR
// row, the stitched-design score of the ware trials, and the per-region option
// overrides (region_opts).
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "arith.hpp"

namespace hhds { class Graph; }

namespace livehd::synth {

// Area without a target; Liberty delay (then area) with a target. Endpoint
// delays are sorted worst first, so improving a tied critical path counts.
struct Ware_qor {
  double area = 0.0;
  std::vector<float> delays;
};
bool ware_qor_better(const Ware_qor& baseline, const Ware_qor& candidate, bool timing);
float ware_delay_target(std::string_view value);

// A backend's score of the stitched design (Region_backend::score).
struct Ware_score : Ware_qor {
  bool valid = false;
  absl::flat_hash_set<std::string> critical_regions;
  absl::flat_hash_map<std::string, float> region_path_delay;
};

// Per-region (color-keyed) overrides of the mapping options that vary per
// region. Unset fields inherit the run-level options. Two
// sources, later wins: a "region_opts" member inside the source graph's
// coloring_info JSON (the block-attribute channel), then the
// --set synth.region_opts CLI JSON. `flow` and `load` are the backend's own
// command strings; the driver carries them to the backend unread.
struct Region_opts {
  std::optional<bool> ware;
  std::optional<std::string> flow;
  std::optional<std::string> pre;  // ABC steps before the built-in flow's mapper
  std::optional<std::string> delay;
  std::optional<std::string> load;
  std::optional<arith::Adder_kind> adder;
  std::optional<int> block_size;
  std::optional<arith::Mult_kind> multiplier;
  std::optional<bool> reverse_barrel;
  std::optional<uint32_t> fanout_max;
};
using Region_opts_map = std::map<int, Region_opts>;
Region_opts_map graph_region_options(const hhds::Graph& graph);

// A region can only tighten a live design cap. Preserve the requested policy separately so that
// changing the design ceiling or reusing a mapped body never loses the original setting.
struct Region_fanout {
  uint32_t requested = 0;
  std::string_view origin = "design";

  uint32_t limit(uint32_t design) const { return requested ? std::min(design, requested) : design; }
};

inline Region_fanout region_fanout(int color, const Region_opts_map& graph, const Region_opts_map& cli, uint32_t source) {
  if (source) {
    return {source, "source"};
  }
  if (const auto it = cli.find(color); it != cli.end() && it->second.fanout_max) {
    return {*it->second.fanout_max, "cli"};
  }
  if (const auto it = graph.find(color); it != graph.end() && it->second.fanout_max) {
    return {*it->second.fanout_max, "graph"};
  }
  return {};
}

// Parse {"<color>":{"flow":…,"delay":…,"load":…,"adder":…,"block_size":…,
// "multiplier":…},…}. Unknown keys and malformed values are hard errors (a
// mistyped hint must never silently no-op). Returns nullopt after a diag.
std::optional<Region_opts_map> parse_region_opts(std::string_view json, std::string_view where);

// How a region came to its form, stored with its cache row. A region whose logic changes a little keeps the form.
struct Form_search {
  std::string offers;  // the choices it had. Empty: it had none
  uint32_t form = 0;   // Region_form
  bool later = false;  // found with the later required times of Driver_options::spare_outputs
  bool tight = true;   // Region_qor::tight
  uint64_t size = 0;   // Region_qor::pred_aig when all of the choices were tried
};

// Per-region quality of results. The region driver fills the
// identity and input-size fields, the backend the mapped result: `gates`/
// `area`/`logic_depth`/`delay`/`crit_*` (the base the region cache stores),
// and the objective and boundary-refinement fields it reports. With ABC,
// `delay` is its mapped-delay estimate from the Liberty pin-to-pin data (unit
// logic depth untimed; picoseconds from its SCL timer with a delay target and
// an NLDM Liberty). Per-region only: paths crossing region/blackbox
// boundaries are invisible here (pass.opentimer is the whole-design scorer).
struct Region_qor {
  // Against the time each output is due (Driver_options::due_outputs): the worst miss and the mean over the late ones, in ps.
  float miss = 0, mean_miss = 0;
  // With Driver_options::spare_outputs: the latest time of each output of the subject in any other form, first in the cover, which
  // works at reference loads, and then with its loads. The mapping that sets them misses none.
  std::vector<std::pair<float, float>> limits;
  size_t word_saved = 0;                             // gates a factored seed has less than this one
  bool tight = true;                                 // with more time the region could get smaller
  std::function<void(Region_qor&)> publish;          // hands what the backend keeps of this mapping to the design, once it is the chosen one
  std::shared_ptr<const std::string> evidence;       // stored with the cache row, see Driver_options::evidence_valid
  std::string module;                                // region module name (<top>__c<color>)
  int color = 0;
  int ware_trials = 0;
  std::string ware_selected;
  bool ware_auto = false;             // built under the "auto" recipe
  bool ware_already_fastest = false;  // and "fastest" would build the same block
  uint64_t input_nodes = 0;  // source-region nodes before bit blasting
  uint64_t input_ge = 0;     // graph_util synthesis-GE estimate before ABC
  // Predicted generic-AIG size of the same cone (graph/predict_abc_size.hpp),
  // the unit `pass.color synth` compares cones in. Reported
  // NEXT TO input_ge, never instead of it: the two are different estimates of
  // the same input, and the only ground truth for either is `gates` below --
  // there is no per-op post-ABC attribution, so a region sum is the whole
  // measurement. Every production run therefore validates both predictors.
  uint64_t pred_aig = 0;
  int gates = 0;      // mapped standard cells actually minted (bypassed buffers excluded)
  double area = 0.0;  // sum of their Liberty cell areas
  // Identity buffers ABC minted to decouple a CI->CO / gate->many-CO edge that
  // the read-back aliased away (pass 1b): not in `gates`/`area`, not in the
  // netlist. Diagnostic only -- a cache hit reports 0 (the row is not
  // persisted with it; its gates/area are already net of the bypass).
  int bypassed = 0;
  int logic_depth = -1;     // mapped ABC gate levels between region/state boundaries, before read-back buffer bypass
  float delay = -1.0f;      // critical arrival (unit-delay depth, or ps with an NLDM GENLIB); <0 => unavailable
  bool delay_ps = false;    // true only when a physical timer produced this delay
  std::string crit_output;  // region output port with the worst arrival
  std::string crit_src;     // "file:line" of that output's original driver (may be empty)
  // The cover of a mapper that keeps one (pass/tmap): a digest of the logic it covered and, for cell i of the
  // mapped body (instance g<i>_<cell>), the literal of that logic the cell realizes; UINT32_MAX for a constant or a
  // tree buffer. Stored with the cache row, so a hit reports the cover of the body it reuses. Both empty otherwise.
  std::string structure;
  std::vector<uint32_t> cover;
  Form_search search;
  int wired = 0;  // cells loaded with a wire the workdir physical record measured; a cache hit reports 0
  // The mapping-objective decision (map_region's budget ladder), diagnostic
  // only -- a cache hit reports none of it. `budget` is the region's delay
  // budget in ps (target minus the register margin when it holds flops; <0 =
  // no target). `candidate` names which mapping the region kept: "delay" (the
  // `&nf`-based delay flow, sized to the budget) or "area" (the `amap`-based
  // area flow, kept only when it ALSO met the budget with less SCL area);
  // empty when no comparison ran (no target, custom flow, dummy-PO region,
  // area_flow=none, over large_ge). The two pairs are the SCL timer's numbers
  // for each candidate at decision time (<0 = not run).
  float budget = -1.0f;
  std::string candidate;
  std::string baseline_worker;  // current invocation only; cache hits leave this empty
  float delay_flow_delay = -1.0f;
  double delay_flow_area = -1.0;
  float area_flow_delay = -1.0f;
  double area_flow_area = -1.0;
  // Div/mod nodes left native (unmapped) in this region: their cones are NOT
  // mapped, so gates/area/delay under-report and the score is partial. The
  // blaster maps Div and Rem, so only one preserved in a combinational-cycle
  // remainder counts. Surfaced so an agent never trusts a blind score.
  int div_blackbox = 0;
  // Where this region's wall time went, and whether the incremental cache was
  // able to take it. Without these two, "the cache hit 199 of 264 regions" says
  // nothing about whether the run got faster — the misses can hold all the time.
  double ms = 0.0;                 // wall ms this region spent in map_region
  uint64_t peak_rss_kb = 0;        // whole-process high-water after this color; 0 = unavailable/cache hit
  uint64_t color_peak_rss_kb = 0;  // per-color peak growth over its entry RSS baseline
  const char* cache = "";          // "" (no cache) | hit | miss
  bool direct_ware = false;        // generated directly, without a mapped-cache lookup
  bool resynth = true;             // this invocation rebuilt the region (false = incremental cache hit)
  // Partition-boundary refinement (abc_boundary.cpp): how many of this region's
  // port bits cross to another region or a primary IO, how many cells the
  // exact re-size changed, and the SCL timer's view of the region BEFORE the
  // re-size under the exact environment (<0 = the refinement did not run on
  // it). `delay`/`area` above are updated to the re-sized netlist.
  int boundary_bits = 0;
  int boundary_resized = 0;
  float boundary_delay_pre = -1.0f;
  double boundary_area_pre = -1.0;
};

}  // namespace livehd::synth
