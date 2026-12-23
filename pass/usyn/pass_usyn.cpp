// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pass_usyn.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <new>
#include <print>
#include <set>

#include "artifact.hpp"
#include "depth_choices.hpp"
#include "design_prepare.hpp"
#include "design_synth.hpp"
#include "domino_bundle.hpp"
#include "domino_reference.hpp"
#include "fold_engine.hpp"
#include "graph_library_singleton.hpp"
#include "host_mem.hpp"
#include "job_manager.hpp"
#include "liberty_dff.hpp"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SHA256.h"
#include "memory_module.hpp"
#include "native_report.hpp"
#include "physical_record.hpp"
#include "physical_report.hpp"
#include "physical_select.hpp"
#include "property_types.hpp"
#include "provenance.hpp"
#include "query.hpp"
#include "resource_budget.hpp"
#include "synth_policy.hpp"
#include "synth/ware/generator.hpp"
#include "tmap.hpp"
#include "tune_validation.hpp"
#include "usyn_salt.hpp"
#include "width_validation.hpp"
#include "xag_satsweep.hpp"

static Pass_plugin plugin("pass_usyn", Pass_usyn::setup);

namespace {
// Keep old spellings registered only to produce directed migration errors.
constexpr std::string_view obsolete[]
    = {"support",    "literals",        "series",      "domino_overhead", "cmos_factor",    "static_overhead", "nonunate_penalty",
       "cover_cuts", "domino_levels",   "depth_slack", "duplicate",       "cover_memories", "fanout_boundary", "abc",
       "fallback",   "recovery_rounds", "flow",        "area_flow",       "large_flow",     "large_ge",        "ware_trials"};

template <typename T>
bool parse(std::string_view text, T& value) {
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  return error == std::errc{} && end == text.data() + text.size();
}

constexpr char kDefaultTmap[] = "native";

struct Options {
  livehd::usyn::Design_options design;
  livehd::synth::Tmap_options mapping;
  std::string tmap = kDefaultTmap;
  uint64_t work = 4000000000;
  uint32_t tmap_trials = 1;
  // The workdir physical record. It is always kept up to date; a mapping reads it only with
  // record_wires.
  std::shared_ptr<const livehd::synth::Physical_record> record;
  bool record_wires = false;
  // The opt-in provisional physical profile (pass/domplace). The logical
  // target stays cmos; `none` changes nothing.
  std::string physical = "none";
  livehd::domplace::Select_options domino;
  std::string domino_inverter, domino_register, lef, row_access;
  uint32_t domino_aux = 4, domino_variants = 3;
  // Stage and experiment knobs. Unset coefficients stay null in the bundle
  // sidecar: the stage timing reports that class unmeasured.
  std::optional<double> domino_eval_fo4, domino_precharge_fo4, domino_setup_eval_fo4, domino_precharge_margin_fo4;
  std::optional<double> domino_uncertainty_first_ps, domino_uncertainty_second_ps;
  uint32_t domino_clock_devices = 2, domino_pair_area_pct = 100;
  bool domino_fall_gates = false;
};

bool read_options(const Eprp_var& var, Options& options) {
  for (const auto key : obsolete) {
    if (!var.get_stage(key, "").empty()) {
      livehd::diag::err("pass.usyn", "obsolete-option", "syntax")
          .msg("pass.usyn.{} belongs to the replaced whole-region cover", key)
          .hint(
              "use logical_inputs, stack, branches, cut_inputs and clock_phases; tmap=none|abc|native selects optional mapping; "
              "use "
              "pass.abc for ABC synthesis")
          .emit();
      return false;
    }
  }
  const auto read = [&](std::string_view key, const char* fallback, auto& value) { return parse(var.get_stage(key, fallback), value); };
  const auto flag = [&](std::string_view key, bool& value, const char* fallback = "true") {
    const auto text = var.get_stage(key, fallback);
    value = text == "true" || text == "1" || text == "on";
    return value || text == "false" || text == "0" || text == "off";
  };
  auto& logical = options.design.logical;
  auto& endpoint = logical.endpoint;
  auto& residual = logical.residual;
  const auto adder_text = var.get_stage("adder", "auto");
  options.design.auto_sum_adder = adder_text == "auto";
  const auto adder = livehd::synth::arith::parse_adder_kind(options.design.auto_sum_adder ? "rca" : adder_text);
  if (!adder) {
    livehd::diag::err("pass.usyn", "invalid-options", "syntax")
        .msg("invalid native USYN adder '{}'", adder_text)
        .hint("adder=auto|rca|cska|cla|prefix|brent|sklansky")
        .emit();
    return false;
  }
  if (!read("adder_block", "0", options.design.adder_block) || options.design.adder_block < 0) {
    livehd::diag::err("pass.usyn", "invalid-options", "syntax")
        .msg("invalid native USYN adder_block '{}'", var.get_stage("adder_block", "0"))
        .hint("adder_block is a non-negative group width; 0 derives it from the operating width")
        .emit();
    return false;
  }
  options.design.adder = *adder;
  const auto multiplier_text = var.get_stage("multiplier", "auto");
  const auto multiplier = livehd::synth::arith::parse_mult_kind(multiplier_text == "auto" ? "tdm" : multiplier_text);
  if (!multiplier) {
    livehd::diag::err("pass.usyn", "invalid-options", "syntax")
        .msg("invalid native USYN multiplier '{}'", multiplier_text)
        .hint("multiplier=auto|csa|tree|array|tdm|dadda")
        .emit();
    return false;
  }
  options.design.multiplier = *multiplier;
  options.design.auto_multiplier = multiplier_text == "auto";
  const auto barrel = var.get_stage("barrel", "auto");
  if (barrel != "auto" && barrel != "log" && barrel != "reverse") {
    livehd::diag::err("pass.usyn", "invalid-options", "syntax").msg("barrel must be auto|log|reverse").emit();
    return false;
  }
  if (const auto text = var.get_stage("region_opts", ""); !text.empty()) {
    auto parsed = livehd::synth::parse_region_opts(text, "synth.region_opts");
    if (!parsed) {
      return false;
    }
    options.design.region_opts = std::move(*parsed);
  }
  options.design.reverse_barrel = barrel == "reverse";
  options.design.auto_barrel = barrel == "auto";
  if (!var.get_stage("block_size", "").empty() && (!parse(var.get_stage("block_size", ""), options.design.adder_block) || options.design.adder_block < 0)) {
    return false;
  }
  const auto mux_lowering = var.get_stage("mux_lowering", "decode");
  if (mux_lowering != "decode" && mux_lowering != "tree") {
    livehd::diag::err("pass.usyn", "invalid-options", "syntax")
        .msg("invalid native USYN mux_lowering '{}'", mux_lowering)
        .hint("mux_lowering=decode|tree; tree is an explicit experiment until QoR validation completes")
        .emit();
    return false;
  }
  options.design.mux_tree = mux_lowering == "tree";
  options.tmap = var.get_stage("tmap", kDefaultTmap);
  options.mapping.library = var.get_stage("library", "");
  const auto target = var.get_stage("target", "cmos");
  if (target != "cmos") {
    livehd::diag::err("pass.usyn", "unsupported-target", "unsupported")
        .msg("USYN currently emits target=cmos; physical DominoLatch emission is not implemented")
        .emit();
    return false;
  }
  const auto flatten = var.get_stage("flatten", "auto");
  if (flatten != "auto" && flatten != "true" && flatten != "false") {
    return false;
  }
  options.design.flatten = flatten == "auto"   ? livehd::partition::Flatten_mode::automatic
                           : flatten == "true" ? livehd::partition::Flatten_mode::on
                                               : livehd::partition::Flatten_mode::off;
  if ((options.tmap != "none" && options.tmap != "abc" && options.tmap != "native") || !read("logical_inputs", "8", endpoint.gates.logical_inputs)
      || !read("stack", "4", endpoint.gates.stack) || !read("branches", "10", endpoint.gates.branches) || !read("cut_inputs", "16", endpoint.window.inputs)
      || !read("window_nodes", "100000", endpoint.window.nodes) || !read("clock_phases", "2", endpoint.clock_phases)
      || !read("boundaries", "32", endpoint.boundaries) || !read("divisor_partitions", "32", endpoint.divisor_partitions)
      || !read("care_phases", "16", endpoint.care_phases) || !read("local_divisors", "32", endpoint.local_divisors)
      || !read("local_candidates", "64", endpoint.local_candidates) || !read("max_nodes", "8000000", logical.max_nodes) || logical.max_nodes == 0
      || !read("work", "4000000000", options.work) || options.work == 0 || !read("endpoint_work", "16000000", logical.endpoint_work)
      || logical.endpoint_work == 0 || !read("selection_reserve", "50", logical.selection_reserve_pct) || logical.selection_reserve_pct > 95
      || !read("stage_work_per_node", "256", residual.stage_work_per_node) || !read("pair_candidates", "32", logical.pair_candidates) || logical.pair_candidates > 4096
      || !read("pair_trials", "64", logical.pair_trials) || !logical.pair_trials || logical.pair_trials > 4096
      || !read("pair_choices", "4", logical.pair_choices) || logical.pair_choices > 8 || !read("pair_inputs", "16", logical.pair_inputs)
      || logical.pair_inputs == 0 || logical.pair_inputs > 16 || !read("pair_work", "16000000", logical.pair_work) || logical.pair_work == 0
      || !read("static_and", "2", endpoint.cost.static_and) || !read("static_xor", "4", endpoint.cost.static_xor)
      || !read("static_not", "1", endpoint.cost.static_not) || !read("residual_inputs", "8", residual.resub_inputs)
      || !read("residual_divisors", "32", residual.divisors) || !read("residual_inserted", "2", residual.inserted)
      || !read("rewrite_cuts", "8", residual.rewrite_cuts) || !read("residual_depth_slack", "0", residual.depth_slack)
      || !read("balance_dup_limit", "0", residual.balance_dup_limit) || !read("sweep_inputs", "16", residual.sweep_inputs)
      || !read("sweep_table_words", "1048576", residual.sweep_table_words) || !read("p1_sweep_inputs", "6", residual.p1_sweep_inputs)
      || !read("sat_sweep_conflicts", "100", residual.sat_sweep_conflicts) || !read("sat_sweep_calls", "2000", residual.sat_sweep_calls)
      || !read("sat_sweep_work", "200000000", residual.sat_sweep_work) || !flag("sat_sweep", residual.sat_sweep, "true")
      || !read("mux_balance_min_arms", "3", residual.mux_balance_min_arms) || !read("mux_balance_area_pct", "25", residual.mux_balance_area_pct)
      || !read("tmap_sharing_fanout", "16", options.mapping.sharing_fanout) || !read("tmap_trials", "1", options.tmap_trials) || !options.tmap_trials
      || options.tmap_trials > 2 || (options.mapping.sharing_fanout && (options.mapping.sharing_fanout < 2 || options.mapping.sharing_fanout > 4096))
      || !read("delay", "0", options.mapping.delay_ps) || !std::isfinite(options.mapping.delay_ps) || options.mapping.delay_ps < 0
      || !flag("residual", logical.optimize_residual) || !flag("p1", logical.pre_optimize, "false") || !flag("sop_tree", options.design.sop_tree, "false")
      || !flag("multi_rep", options.design.multi_rep, "false") || !flag("cmos_cleanup", options.design.cmos_cleanup, "true")
      || !flag("npn4", residual.npn4, "true") || !flag("sweep", residual.sweep, "false") || !flag("balance", residual.balance, "false")
      || !flag("mux_balance", residual.mux_balance, "true") || !flag("mux_balance_per_chain", residual.mux_balance_per_chain, "false") || !flag("feedback", logical.feedback) || !flag("fast_accept", endpoint.fast_accept)
      || !flag("eq_balance", options.design.eq_balance, "true") || !flag("search_share", options.design.search_share, "true")
      || !livehd::usyn::valid_endpoint_options(endpoint)
      || !livehd::usyn::valid_residual_options(residual)) {
    return false;
  }
  if (residual.sat_sweep) {
    livehd::usyn::install_sat_sweep();  // the only USYN code that links the SAT solver (//pass/usyn:xag_satsweep)
  }
  // Physical-only tmap techniques, with pass.abc's spelling, defaults and
  // ranges: buffering, gate sizing to the delay budget, the boundary
  // environment/re-size and the mapping-only slack-to-area re-map. No silent
  // fallback: a mistyped value would quietly move every mapped netlist.
  auto& mapping = options.mapping;
  const auto invalid_option = [&](std::string_view key, std::string_view hint) {
    const auto prefix = key.starts_with("backsynth.") ? "pass." : "pass.usyn.";
    livehd::diag::err("pass.usyn", "invalid-options", "syntax").msg("invalid {}{} '{}'", prefix, key, var.get_stage(key, "")).hint(hint).emit();
    return false;
  };
  if (!read("max_fanout", "16", mapping.max_fanout)) {
    return invalid_option("max_fanout", "an integer in [0, 4294967295]; 0 disables the `buffer -N` tail");
  }
  options.design.max_fanout = mapping.max_fanout;
  if (!read("fanout_replicate", "0", options.design.fanout_replicate) || options.design.fanout_replicate > 64) {
    return invalid_option("fanout_replicate", "an integer in [0, 64]: the replicas allowed per register; 0 = off");
  }
  {
    const auto trees = std::string(var.get_stage("fanout_trees", "mapper"));
    if (trees != "mapper" && trees != "post") {
      return invalid_option("fanout_trees", "mapper|post");
    }
    mapping.post_trees = trees == "post";
    mapping.virtual_data = var.get_stage("virtual_data", "false") == "true";
    mapping.post_cap_only = var.get_stage("fanout_cap_only", "false") == "true";
    mapping.input_trees = var.get_stage("input_trees", "false") == "true";
  }
  if (!read("icg_fanout", "8", mapping.icg_fanout) || mapping.icg_fanout == 1) {
    return invalid_option("icg_fanout", "synth.clock.icg_fanout: auto, 0 (no clock fanout tree) or an integer in [2, 4294967295]");
  }
  if (var.get_stage("icg_input_min", "off") != "off" && !read("icg_input_min", "off", mapping.input_clock_min.emplace())) {
    return invalid_option("icg_input_min", "synth.clock.icg_input_min: off or an integer in [0, 4294967295]");
  }
  mapping.pre = std::string(var.get_stage("tmap_pre", "&dch -f -C 500"));
  if (mapping.pre == "timing") {
    // pass.abc's timing restructuring by name: SOP balancing between two rounds of LUT mapping with choices, each
    // keeping its best (`&save`/`&load`). The depth it removes is what the mapper cannot: `&nf` covers the structure
    // it is given. pass.abc's `&mfs` after each LUT mapping is left out: on the lhdsuite fma it took 145 of 171 s
    // for the same slack.
    mapping.pre
        = "&sweep; &synch2 -K 6 -C 500; &if -m -K 6; &save; &dch -C 500; &if -m -K 6; &save; &load; &st; "
          "&sopb -R 10 -C 4; &synch2 -K 6 -C 500; &if -m -K 6; &save; &dch -C 500; &if -m -K 6; &save; &load; &st";
  } else if (mapping.pre == "depth") {
    // SOP balancing alone, then the default choices: the lighter depth-first recipe (less area than `timing`).
    mapping.pre = "&sopb -R 10 -C 4; &dch -f -C 500";
  }
  if (const auto cells = var.get_stage("tmap_cells", "unit"); cells == "unit" || cells == "timed") {
    mapping.timed_cells = cells == "timed";
  } else {
    return invalid_option("tmap_cells", "unit|timed");
  }
  // Mapping prep runs in GIA, so keep its narrower command set.
  static constexpr std::string_view gia_steps[]
      = {"&dch", "&synch2", "&syn2", "&syn3", "&syn4", "&fraig", "&sweep", "&b", "&st", "&sopb", "&if", "&mfs", "&save", "&load"};
  if (!livehd::synth_attr::valid_abc_commands(mapping.pre, gia_steps)) {
    return invalid_option("tmap_pre",
                          "`;`-separated &dch, &synch2, &syn2, &syn3, &syn4, &fraig, &sweep, &b, &st, &sopb, &if, &mfs, &save or &load commands");
  }
  if (!read("area_relax", "100", mapping.area_relax_pct)) {
    return invalid_option("area_relax", "an integer in [0, 4294967295]; 0 always maps for minimum delay");
  }
  if (!read("boundary_rounds", "1", mapping.boundary_rounds) || mapping.boundary_rounds < 1 || mapping.boundary_rounds > 64) {
    return invalid_option("boundary_rounds", "an integer in [1, 64]");
  }
  if (!read("tmap_cut_limit", "12", mapping.cut_limit) || mapping.cut_limit < 1 || mapping.cut_limit > 64) {
    return invalid_option("tmap_cut_limit", "an integer in [1, 64]");
  }
  for (const auto* key : {"depth_care", "depth_divisors", "depth_pins"}) {
    bool enabled = false;
    if (!flag(key, enabled, "false")) {
      return invalid_option(key, "a boolean");
    }
    if (enabled) {
      livehd::diag::err("pass.usyn", "unsupported-search", "unsupported").msg("pass.usyn.{} is not implemented", key).emit();
      return false;
    }
  }
  if (!flag("depth_blocks", residual.preserve_blocks, "false")) {
    return invalid_option("depth_blocks", "a boolean");
  }
  if (!read("depth_choices", "0", mapping.choices.limit) || mapping.choices.limit > 1024 || !flag("depth_adaptive", mapping.adaptive_cuts, "false")) {
    return invalid_option("depth_choices", "0 to 1024 windows per region and a boolean depth_adaptive");
  }
  if (!read("depth_max", "0", mapping.depth_max) || !flag("depth_protect", mapping.depth_protect, "false")) {
    return invalid_option("depth_max/depth_protect", "a non-negative gate count and a boolean");
  }
  mapping.depth_protect |= mapping.adaptive_cuts;
  if (!read("tmap_wire_cost", "0", mapping.wire_cost) || mapping.wire_cost > 100) {
    return invalid_option("tmap_wire_cost", "an integer in [0, 100]");
  }
  if (!read("tmap_block_wire", "0", mapping.block_wire) || !std::isfinite(mapping.block_wire) || mapping.block_wire < 0) {
    return invalid_option("tmap_block_wire", "a non-negative capacitance in fF per square root of area");
  }
  if (!flag("backsynth.prove", mapping.prove_seed, "false")) {
    return invalid_option("backsynth.prove", "true|false");
  }
  bool area_cover = false;
  if (!flag("backsynth.area", area_cover, "false")) {
    return invalid_option("backsynth.area", "true|false");
  }
  mapping.aig_mapper = var.aig_mapper;
  mapping.backsynth_seed = mapping.aig_mapper ? "balanced" : var.get_stage("backsynth.seed", "off");
  const auto& seed_mode = mapping.backsynth_seed;
  if (seed_mode != "off"
      && (options.tmap != "native"
          || (seed_mode != "native" && seed_mode != "usyn" && seed_mode != "balanced" && seed_mode != "raw" && seed_mode != "clean" && seed_mode != "no_mux"
              && seed_mode != "no_resub"))) {
    return invalid_option("backsynth.seed", "off or, with native tmap, raw|balanced|clean|no_mux|no_resub|usyn|native");
  }
  // Ordinary USYN has no direct seed to compare. Keep explicit topology requests subject to validation.
  mapping.backsynth_topology = mapping.aig_mapper ? (mapping.aig_mapper->choices ? "mixed" : "aig")
                                                  : var.get_stage("backsynth.topology", seed_mode == "off" ? "xag" : livehd::synth::kDefaultBsynTopology);
  if (mapping.backsynth_topology != "xag"
      && (seed_mode == "off" || (mapping.backsynth_topology != "aig" && mapping.backsynth_topology != "best" && mapping.backsynth_topology != "mixed"))) {
    return invalid_option("backsynth.topology", "xag or, with a direct seed, aig|best|mixed");
  }
  if (!flag("backsynth.prefix", mapping.seed_prefix, "true")) {
    return invalid_option("backsynth.prefix", "true|false");
  }
  if (const auto v = var.get_stage("tmap_peephole", "true"); v == "true" || v == "false") {
    mapping.peephole = v == "true";
  } else {
    return invalid_option("tmap_peephole", "true|false");
  }
  // Backward delay search needs the pre-rewrite cuts. A caller that
  // maps the AIG directly has no backward bindings to preserve.
  mapping.peephole &= mapping.aig_mapper || seed_mode == "off" || seed_mode == "native" || (area_cover && seed_mode != "usyn");
  if (!read("io_load", "-1", mapping.io_load) || !std::isfinite(mapping.io_load)) {
    return invalid_option("io_load", "a load in fF; negative = one typical input pin of the library");
  }
  if (!flag("boundary", mapping.boundary, "false")) {
    return invalid_option("boundary", "true|false");
  }
  if (!flag("port_bypass", mapping.port_bypass, "false")) {
    return invalid_option("port_bypass", "true|false");
  }
  if (!flag("drop_init", mapping.drop_init, "false")) {
    return invalid_option("drop_init", "true|false");
  }
  double window = -1;
  if (!read("cover_timing_window", "-1", window) || !std::isfinite(window) || (window != -1 && (window < 0 || window > 100))) {
    return invalid_option("cover_timing_window", "-1 or a percentage in [0,100]");
  }
  if (window >= 0) {
    mapping.timing_window_percent = window;
  }
  if (!flag("record_wires", options.record_wires, "false")) {
    return invalid_option("record_wires", "true|false");
  }
  if (!flag("derived_clock", mapping.derived_clock, "true")) {
    return invalid_option("derived_clock", "true|false");
  }
  if (!flag("ware_direct", mapping.ware_direct, "false")) {
    return invalid_option("ware_direct", "true|false");
  }
  mapping.ware_plan = std::string(var.get_stage("ware_plan", ""));
  auto& env = mapping.ware_env;
  env.wire = var.ware_wire;
  env.budget_ps = mapping.delay_ps;
  env.fanout = mapping.max_fanout;
  if (!read("ware_cap", "0", env.cap_ff_um) || !read("ware_res", "0", env.res_ohm_um) || !read("ware_scale", "1", env.area_scale)
      || !std::isfinite(env.cap_ff_um) || !std::isfinite(env.res_ohm_um) || !std::isfinite(env.area_scale) || env.cap_ff_um < 0 || env.res_ohm_um < 0
      || env.area_scale <= 0) {
    return invalid_option("ware_cap, ware_res, ware_scale", "finite nonnegative RC and positive area scale");
  }
  if (mapping.ware_direct) {
    std::vector<std::string> lefs;
    for (std::string_view rest = var.get_stage("lef", ""); !rest.empty();) {
      const auto comma = rest.find(',');
      lefs.emplace_back(rest.substr(0, comma));
      if (comma == std::string_view::npos) {
        break;
      }
      rest.remove_prefix(comma + 1);
    }
    if (!lefs.empty()) {
      const auto geometry = livehd::physical::read_lef(lefs);
      for (const auto& [name, cell] : geometry.macros) {
        if (cell.width > 0 && cell.height > 0) {
          env.masters.emplace(name, std::pair{cell.width, cell.height});
        }
      }
    }
  }
  if (!flag("ware_over_adder", mapping.ware_over_adder, "false") || !flag("ware_over_multiplier", mapping.ware_over_multiplier, "false")) {
    return invalid_option("ware_over_adder, ware_over_multiplier", "true|false");
  }
  try {
    static_cast<void>(livehd::ware::Plan(mapping.ware_plan));
  } catch (const std::invalid_argument& error) {
    return invalid_option("ware_plan", error.what());
  }
  mapping.memory = std::string(var.get_stage("memory", "false"));
  if (!livehd::synth::parse_memory_fold(mapping.memory).has_value()) {
    return invalid_option("memory", "false|true|auto");
  }
  if (!read("memory_max_bits", "1024", mapping.memory_max_bits)) {
    return invalid_option("memory_max_bits", "a non-negative integer; 0 = no limit");
  }
  mapping.boundary_drive = std::string(var.get_stage("boundary_drive", ""));
  mapping.reg_margin = std::string(var.get_stage("reg_margin", "auto"));
  if (double margin = 0; mapping.reg_margin != "auto" && (!parse(mapping.reg_margin, margin) || !std::isfinite(margin) || margin < 0)) {
    return invalid_option("reg_margin", "`auto` (the mapped DFF's clk->Q + setup) or a non-negative number of ps");
  }
  options.design.max_source_nodes = logical.max_nodes;
  options.design.clock_data_input = var.get_stage("clock_data_input", "");
  options.design.specialize = std::string(var.get_stage("specialize", "true")) != "false";
  for (const auto& [switch_name, switch_value] : {
           std::pair{    "state_sweep",     &options.design.state_sweep},
           std::pair{"merge_registers", &options.design.merge_registers},
           std::pair{     "flat_sweep",      &options.design.flat_sweep},
           std::pair{  "boundary_bits",   &options.design.boundary_bits},
           std::pair{     "clock_gate",      &options.design.clock_gate}
  }) {
    const auto text = std::string(var.get_stage(switch_name, switch_value == &options.design.boundary_bits ? "true" : "false"));
    if (text != "true" && text != "false") {
      return invalid_option(switch_name, "true|false");
    }
    *switch_value = text == "true";
  }
  for (const auto& [name, value] : {
           std::pair{"clock_gate_min_bits", &options.design.clock_gate_min_bits},
           std::pair{   "clock_gate_depth",    &options.design.clock_gate_depth}
  }) {
    const auto text = std::string(var.get_stage(name, std::to_string(*value)));
    if (!parse(text, *value) || *value == 0) {
      return invalid_option(name, "a positive 32-bit whole number");
    }
  }
  // Lowered array ports no longer identify the top input that a data-only trial protects.
  if (options.design.clock_gate && options.design.clock_data_input.empty()) {
    mapping.memory_gate_min_bits = options.design.clock_gate_min_bits;
    mapping.memory_gate_depth = options.design.clock_gate_depth;
  }
  {
    const auto text = std::string(var.get_stage("unroll_carry", "true"));
    if (text != "true" && text != "false") {
      return invalid_option("unroll_carry", "true|false");
    }
    options.design.unroll_carry = text == "true";
  }
  options.design.cost_policy = std::string(var.get_stage("cost_mode", "proxy"));
  // EXPERIMENT: literal-network statistics, one JSON line per region (literal_stats.hpp).
  options.design.literal_stats = std::string(var.get_stage("literal_stats", ""));
  {
    const auto text = std::string(var.get_stage("literal_extract", "0"));
    if (text != "0" && text != "1" && text != "2" && text != "3") {
      return invalid_option("literal_extract", "0 (off) or a literal-network depth 1..3");
    }
    options.design.literal_extract = static_cast<uint32_t>(text[0] - '0');
  }
  if (!options.design.literal_stats.empty()) {
    std::ofstream truncate(options.design.literal_stats, std::ios::trunc);
  }
  if (options.design.cost_policy != "proxy" && options.design.cost_policy != "cells" && options.design.cost_policy != "area") {
    return invalid_option("cost_mode", "proxy|cells|area; cells/area need a Liberty and imply multi_rep");
  }
  if (options.design.cost_policy != "proxy") {
    options.design.multi_rep = true;
    options.design.gate_objective = options.design.cost_policy == "cells";
  }
  options.design.cache.directory = std::string(var.get_stage("cache_dir", ""));
  if (!options.design.cache.directory.empty()) {
    options.mapping.cache_directory = (options.design.cache.directory / "tmap").string();
  }
  options.design.cache.context = std::string("unroll-") + (options.design.unroll_carry ? "1" : "0");
  endpoint.cost_nodes = logical.max_nodes;
  residual.max_nodes = logical.max_nodes;

  options.physical = std::string(var.get_stage("physical", "none"));
  if (options.physical != "none" && options.physical != "domino_provisional") {
    return invalid_option("physical", "none|domino_provisional");
  }
  const auto select = var.get_stage("domino_select", "area");
  if (select != "area" && select != "all") {
    return invalid_option("domino_select", "area (convert when the domino estimate is smaller) or all");
  }
  options.domino.policy = select == "all" ? livehd::domplace::Select_options::Policy::all : livehd::domplace::Select_options::Policy::area;
  if (!flag("domino_identity", options.domino.identity, "false")) {
    return invalid_option("domino_identity", "true|false");
  }
  if (!flag("domino_fall_gates", options.domino_fall_gates, "false")) {
    return invalid_option("domino_fall_gates", "true|false");
  }
  options.domino.functions = endpoint.functions;
  options.domino.clock = std::string(var.get_stage("domino_clock", ""));
  options.domino_inverter = std::string(var.get_stage("domino_inverter", ""));
  options.domino_register = std::string(var.get_stage("domino_register", ""));
  options.lef = std::string(var.get_stage("lef", ""));
  if (!read("domino_aux", "4", options.domino_aux) || options.domino_aux > 64) {
    return invalid_option("domino_aux", "0..64 domino-only devices outside the register");
  }
  if (!read("domino_variants", "3", options.domino_variants) || options.domino_variants < 1 || options.domino_variants > 3) {
    return invalid_option("domino_variants", "1..3 drive variants from the register ladder");
  }
  if (!read("domino_clock_devices", "2", options.domino_clock_devices) || options.domino_clock_devices > 16) {
    return invalid_option("domino_clock_devices", "0..16 clocked domino devices (precharge, foot) on CLK");
  }
  if (!read("domino_pair_area_pct", "100", options.domino_pair_area_pct) || options.domino_pair_area_pct < 25 || options.domino_pair_area_pct > 400) {
    return invalid_option("domino_pair_area_pct", "25..400 percent of the x * A_NOT pull-down term");
  }
  if (!read("domino_area_margin_pct", "0", options.domino.area_margin_pct) || options.domino.area_margin_pct > 1000) {
    return invalid_option("domino_area_margin_pct", "0..1000 percent of the CMOS estimate a domino stage may exceed");
  }
  for (auto [key, value] : {
           std::pair{            "domino_eval_fo4",             &options.domino_eval_fo4},
           std::pair{       "domino_precharge_fo4",        &options.domino_precharge_fo4},
           std::pair{      "domino_setup_eval_fo4",       &options.domino_setup_eval_fo4},
           std::pair{"domino_precharge_margin_fo4", &options.domino_precharge_margin_fo4}
  }) {
    const auto text = var.get_stage(key, "");
    double fo4 = 0;
    if (!text.empty() && (!parse(text, fo4) || !std::isfinite(fo4) || fo4 <= 0)) {
      return invalid_option(key, "a positive multiple of the reference inverter's FO4 delay");
    }
    if (!text.empty()) {
      *value = fo4;
    }
  }
  for (auto [key, value] : {
           std::pair{ "domino_uncertainty_first_ps",  &options.domino_uncertainty_first_ps},
           std::pair{"domino_uncertainty_second_ps", &options.domino_uncertainty_second_ps}
  }) {
    const auto text = var.get_stage(key, "");
    double ps = 0;
    if (!text.empty() && (!parse(text, ps) || !std::isfinite(ps) || ps < 0)) {
      return invalid_option(key, "a non-negative stage uncertainty in ps");
    }
    if (!text.empty()) {
      *value = ps;
    }
  }
  options.row_access = std::string(var.get_stage("row_access", "default"));
  const auto profile_error = [&](std::string_view message, std::string_view hint) {
    livehd::diag::err("pass.usyn", "domino-profile", "syntax").msg("{}", message).hint(hint).emit();
    return false;
  };
  if (options.physical == "none") {
    // A domino option spelled at its listed default (as `lhd options` prints
    // it) configures nothing; any other value needs the profile.
    const Options defaults;
    const std::pair<std::string_view, bool> moved[] = {
        {               "domino_select",                   options.domino.policy != defaults.domino.policy},
        {             "domino_identity",               options.domino.identity != defaults.domino.identity},
        {           "domino_fall_gates",           options.domino_fall_gates != defaults.domino_fall_gates},
        {                "domino_clock",                                     !options.domino.clock.empty()},
        {             "domino_inverter",                                  !options.domino_inverter.empty()},
        {             "domino_register",                                  !options.domino_register.empty()},
        {                  "domino_aux",                         options.domino_aux != defaults.domino_aux},
        {             "domino_variants",               options.domino_variants != defaults.domino_variants},
        {             "domino_eval_fo4",                               options.domino_eval_fo4.has_value()},
        {        "domino_precharge_fo4",                          options.domino_precharge_fo4.has_value()},
        {       "domino_setup_eval_fo4",                         options.domino_setup_eval_fo4.has_value()},
        { "domino_precharge_margin_fo4",                   options.domino_precharge_margin_fo4.has_value()},
        { "domino_uncertainty_first_ps",                   options.domino_uncertainty_first_ps.has_value()},
        {"domino_uncertainty_second_ps",                  options.domino_uncertainty_second_ps.has_value()},
        {        "domino_clock_devices",     options.domino_clock_devices != defaults.domino_clock_devices},
        {        "domino_pair_area_pct",     options.domino_pair_area_pct != defaults.domino_pair_area_pct},
        {      "domino_area_margin_pct", options.domino.area_margin_pct != defaults.domino.area_margin_pct},
    };
    for (const auto& [key, differs] : moved) {
      if (differs) {
        return profile_error(std::format("pass.usyn.{} needs pass.usyn.physical=domino_provisional", key),
                             "the domino options only configure the provisional physical profile");
      }
    }
    return true;
  }
  // Every requirement is explicit: no existing default moves for the profile.
  if (endpoint.clock_phases != 1) {
    return profile_error("pass.usyn.physical=domino_provisional needs pass.usyn.clock_phases=1",
                         "the provisional profile has one domino evaluation phase per stage");
  }
  if (endpoint.gates.stack > 4) {
    return profile_error("pass.usyn.physical=domino_provisional caps pass.usyn.stack at 4 devices", "use stack=1..4; excess logic stays in upstream CMOS");
  }
  if (!options.design.literal_stats.empty() || options.design.literal_extract) {
    return profile_error("pass.usyn.literal_stats and literal_extract are not supported with physical=domino_provisional",
                         "run the literal-network experiments without the physical profile");
  }
  if (options.mapping.library.empty()) {
    return profile_error("pass.usyn.physical=domino_provisional needs a Liberty (synth.liberty)",
                         "the reference inverter, register family and CMOS estimate come from it");
  }
  if (options.lef.empty()) {
    return profile_error("pass.usyn.physical=domino_provisional needs the technology and cell LEFs (synth.lef)",
                         "the provisional abstracts use the reference cells' LEF site and footprints");
  }
  if (options.domino.clock.empty()) {
    return profile_error("pass.usyn.physical=domino_provisional needs pass.usyn.domino_clock",
                         "name the one constrained clock port; only its registers may convert");
  }
  return true;
}

using livehd::usyn::hex_digest;

// SHA-256 of a file's bytes; nullopt when it cannot be read.
std::optional<std::string> file_digest(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  llvm::SHA256 hash;
  std::array<char, 65536> bytes;
  while (file) {
    file.read(bytes.data(), bytes.size());
    hash.update(llvm::StringRef(bytes.data(), file.gcount()));
  }
  if (!file.eof()) {
    return std::nullopt;
  }
  return hex_digest(hash);
}

void write_file(const std::filesystem::path& path, const std::string& contents) {
  const auto temporary = std::filesystem::path(path.string() + ".tmp");
  std::ofstream file(temporary);
  file << contents << '\n';
  file.close();
  if (!file) {
    std::error_code ec;
    std::filesystem::remove(temporary, ec);
    livehd::diag::err("pass.usyn", "report-write", "io").msg("cannot write {}", path.string()).fatal();
  }
  std::filesystem::rename(temporary, path);
}
// The Liberty-basis area estimate of every emitted domino cell, which the
// mapping provider leaves unpriced, so the trial comparison charges it.
std::map<std::string, double> domino_cell_area(const livehd::usyn::Logical_design& design) {
  std::map<std::string, double> area;
  for (const auto& region : design.regions) {
    if (!region.physical) {
      continue;
    }
    for (const auto& state : region.physical->states) {
      if (state.decision == livehd::usyn::Physical_decision::domino) {
        area[region.physical->cells.at(state.cell).name] = state.a_domino;
      }
    }
  }
  return area;
}

bool mapped_better(const livehd::synth::Mapped_cost& candidate, const livehd::synth::Mapped_cost& incumbent) {
  if (candidate.gates != incumbent.gates) {
    return candidate.gates < incumbent.gates;
  }
  const auto compare = [](double a, double b) {
    const auto tolerance = 1e-6 * std::max({1.0, std::abs(a), std::abs(b)});
    return a < b - tolerance ? -1 : a > b + tolerance ? 1 : 0;
  };
  const auto area = compare(candidate.area, incumbent.area);
  return area ? area < 0 : compare(candidate.maximum_region_delay, incumbent.maximum_region_delay) < 0;
}
// The host-wide budget's note (who else holds it), as a "; ..." suffix.
std::string shared_budget_suffix() {
  const auto note = livehd::cost::host_budget_note();
  return note.empty() ? std::string{} : "; " + note;
}

// An allocation failed under the process memory backstop (lhd_main arms
// RLIMIT_AS at this budget). The failing frame has unwound and released what
// it held.
[[noreturn]] void fail_out_of_memory() {
  const uint64_t budget = livehd::cost::configured_budget_bytes();
  livehd::diag::err("pass.usyn", "memory-exhausted", "unsupported")
      .msg("{}: pass.usyn ran out of memory (an allocation failed) under {}", livehd::lec::outcome_word(livehd::lec::Outcome::Timeout_memory),
           budget == 0 ? std::string{"the host's memory (no process memory budget could be computed)"}
                       : std::format("the process RAM ceiling of {:.4g} GiB (lhd.ram_max_gb, auto = 80% of physical RAM; "
                                     "also the RLIMIT_AS backstop){}",
                                     static_cast<double>(budget) / 0x1p30, shared_budget_suffix()))
      .hint("color into smaller regions and synthesize those, or synthesize on a host with more memory")
      .fatal();
}
// A refusal by the cooperative resource gate names its limit with the formal
// tools' words, as pass.abc does: the memory gate is a memory limit caught
// before the allocation (TIMEOUT-memory), the wall-time gate a clock limit
// (TIMEOUT-budget). Empty when nothing was refused.
std::string refusal_prefix(const livehd::usyn::Resource_budget& resources) {
  if (resources.reason.empty()) {
    return {};
  }
  return livehd::lec::outcome_word(livehd::lec::Outcome::Timeout_memory) + ": ";
}
}  // namespace

void Pass_usyn::setup() {
  Eprp_method m("pass.usyn", "Native register-rooted XAG synthesis with optional technology mapping", &Pass_usyn::work);
  m.add_label_optional("tmap",
                       "Optional technology mapping: none (logical CMOS, no Liberty), abc (mapping only) or native (the "
                       "LiveHD mapper of pass/tmap, no ABC: cut-based delay cover, area recovery and gate sizing against the region budget)",
                       kDefaultTmap);
  m.add_label_optional("tmap_trials",
                       "At most two complete native networks: 1 (default) runs only the requested profile; 2 also tries "
                       "p1+multi_rep and keeps fewer actual mapped gates, sharing native work and process/time limits; "
                       "tmap=none runs one network",
                       "1");
  m.add_label_optional("target", "Output target; currently cmos retains original state", "cmos");
  m.add_label_optional("physical",
                       "Opt-in provisional physical profile: none, or domino_provisional (one-phase domino stages beside "
                       "retained CMOS+DFF, with reason codes; the logical target stays cmos). Needs clock_phases=1, a "
                       "Liberty, the LEFs and domino_clock; converted states become body-less __lhd_domino_* cell "
                       "instances, with their LEF/model bundle in <qor>.domino",
                       "none");
  m.add_label_optional("domino_select",
                       "domino_provisional choice: area (convert when the domino area estimate is below CMOS+DFF; a tie "
                       "keeps CMOS) or all (every legal candidate)",
                       "area");
  m.add_label_optional("domino_identity", "domino_provisional: also convert one-literal endpoints", "false");
  m.add_label_optional("domino_fall_gates",
                       "domino_provisional: also fold clock gates whose enable storage samples at the falling edge (a "
                       "negative-edge flop ANDed with the clock, a latch transparent while it is high ORed with it); exact "
                       "only while the enable holds from the falling to the rising edge, the half-cycle contract of the "
                       "domino stage, so a two-phase LEC can refute them",
                       "false");
  m.add_label_optional("domino_clock", "domino_provisional: the one constrained clock port whose registers may convert", "");
  m.add_label_optional("domino_inverter", "domino_provisional reference NOT cell (empty: the smallest-area Liberty NOT cell)", "");
  m.add_label_optional("domino_register",
                       "domino_provisional reference register (empty: the register-mapping pick); its drive ladder gives "
                       "the variants",
                       "");
  m.add_label_optional("domino_aux", "domino_provisional domino-only devices outside the register (precharge, keeper, foot), 0..64", "4");
  m.add_label_optional("domino_variants", "domino_provisional drive variants from the register ladder, 1..3", "3");
  m.add_label_optional("domino_eval_fo4",
                       "domino_provisional evaluate delay of every master in FO4 of the reference inverter (unset: the "
                       "per-master logical-effort estimate)",
                       "");
  m.add_label_optional("domino_precharge_fo4",
                       "domino_provisional precharge delay of every master in FO4 of the reference inverter (unset: the "
                       "per-master logical-effort estimate)",
                       "");
  m.add_label_optional("domino_setup_eval_fo4",
                       "domino_provisional rail setup before evaluate in FO4 of the reference inverter (unset: the estimate, "
                       "0.5 FO4)",
                       "");
  m.add_label_optional("domino_precharge_margin_fo4", "domino_provisional precharge margin in FO4 of the reference inverter (unset: the estimate, 0.5 FO4)",
                       "");
  m.add_label_optional("domino_uncertainty_first_ps",
                       "domino_provisional clock uncertainty at the T/2 rail capture in ps; replaces the clock uncertainty "
                       "there (unset: 0, the labeled ideal-clock estimate)",
                       "");
  m.add_label_optional("domino_uncertainty_second_ps",
                       "domino_provisional clock uncertainty of the evaluate-to-storage check in ps (unset: 0, the labeled "
                       "ideal-clock estimate)",
                       "");
  m.add_label_optional("domino_clock_devices",
                       "domino_provisional clocked devices (precharge, foot) in the labeled CLK load estimate, at half a "
                       "reference-inverter input each, 0..16",
                       "2");
  m.add_label_optional("domino_pair_area_pct",
                       "domino_provisional experiment knob: percent applied to the x * A_NOT pull-down term of the area model "
                       "(register and rail inverters unscaled), 25..400",
                       "100");
  m.add_label_optional("domino_area_margin_pct",
                       "domino_provisional select=area experiment knob: convert while A_domino + A_rails <= (100 + margin)% of "
                       "the CMOS+DFF estimate, 0..1000 (0: equal areas convert as domino-tie, U25)",
                       "0");
  m.add_label_optional("lef", "INTERNAL technology and cell LEFs from synth.lef; required by physical=domino_provisional", "");
  m.add_label_optional("row_access",
                       "INTERNAL odd/even placement-row access convention from positional livehd.physical.row_access metadata: default (the "
                       "stand-in) or serialized convention",
                       "default");
  m.add_label_optional("unroll_carry",
                       "true|false: expand carry-dependent compact loops per ordinal before synthesis (default true, as "
                       "pass.abc). False maps one generic body and stitches the carry afterwards: the body keeps its "
                       "ordinal-dependent logic, which replicates once per iteration",
                       "true");
  m.add_label_optional("specialize",
                       "true|false: run pass.specialize (constant instance inputs folded into state-free callees) on the "
                       "private copy after pass.color (default true; the synth.specialize spelling)",
                       "true");
  m.add_label_optional("state_sweep",
                       "true|false: delete the registers and cells that no output, memory or body-less cell can observe, and "
                       "narrow each register to its highest observed bit, on the private copy (default false; the "
                       "synth.state_sweep spelling)",
                       "false");
  m.add_label_optional("clock_gate",
                       "true|false: infer clock gates and collapse existing ones on the private copy (default false; the "
                       "synth.clock.gate spelling; pass/synth/clock_gate.hpp)",
                       "false");
  m.add_label_optional("clock_gate_min_bits", "minimum total register bits sharing an inferred clock gate (synth.clock.gate_min_bits)", "4");
  m.add_label_optional("clock_gate_depth", "how many clock gates may be chained (default 1)", "1");
  m.add_label_optional("clock_data_input", "keep terms driven by this top input on the data enable during gate inference", "");
  m.add_label_optional("boundary_bits",
                       "no constant and no unread bit crosses a color, and a word select's index arithmetic is copied into the color that "
                       "reads it (the synth.boundary_bits spelling)",
                       "true");
  m.add_label_optional("merge_registers",
                       "true|false: merge registers that are the same machine on the private copy (default false; the "
                       "synth.merge_registers spelling)",
                       "false");
  m.add_label_optional("flat_sweep",
                       "true|false: flatten the private copy and fold state that is constant across instance boundaries "
                       "(default false; the synth.flat_sweep spelling)",
                       "false");
  m.add_label_optional("adder", "Native arithmetic: auto (Brent-Kung wide sums, comparisons and multiplier carry), rca, cska, cla, prefix, brent or sklansky",
                       "auto");
  m.add_label_optional("tune_profile", "INTERNAL: synth.tune.profile", "auto");
  m.add_label_optional("tune_validate", "INTERNAL: synth.tune.validate", "structural");
  m.add_label_optional("tune_metadata", "INTERNAL class-tagged metadata", "[]");
  m.add_label_optional("tune_design", "INTERNAL metadata design scope", "");
  m.add_label_optional("tune_file", "INTERNAL validated trial selection file", "");
  m.add_label_optional("tune_export", "INTERNAL: synth.tune.export", "");
  m.add_label_optional("tune_dir", "INTERNAL: workdir synthesis tune root", "");
  m.add_label_optional("tune_persist", "INTERNAL: lhd.incremental gate", "true");
  m.add_label_optional("tune_attempts", "INTERNAL: synth.tune.attempts", "24");
  m.add_label_optional("tune_patience", "INTERNAL: synth.tune.patience", "3");
  m.add_label_optional("barrel", "auto|log|reverse shared barrel architecture", "auto");
  m.add_label_optional("block_size", "Shared CSKA/CLA width (alias of adder_block)", "");
  m.add_label_optional("adder_block", "Native CSKA/CLA group width (0: derive from operating width)", "0");
  m.add_label_optional("multiplier",
                       "Native partial-product summation: auto (tdm by default; explored under synth.tune.profile=on), csa "
                       "(carry-save), tree, array, dadda or tdm (three-greedy column compression)",
                       "auto");
  m.add_label_optional("mux_lowering", "Indexed mux lowering: decode or experimental tree; predicates retain nonzero semantics", "decode");
  m.add_label_optional("eq_balance", "Balanced equality reduction (default); false keeps the shared-prefix lowering, a deeper chain", "true");
  m.add_label_optional("logical_inputs", "Maximum logical inputs of one selected gate, counting Q/!Q once (1..16)", "8");
  m.add_label_optional("stack", "Maximum series stack of a selected gate", "4");
  m.add_label_optional("branches", "Maximum factored parallel discharge width of a selected gate", "10");
  m.add_label_optional("cut_inputs", "Analysis-window inputs (1..16), independent of gate legality", "16");
  m.add_label_optional("window_nodes", "Maximum nodes in an endpoint analysis window", "100000");
  m.add_label_optional("clock_phases", "Selected domino structure: one or two phases; CMOS output adds no phase state", "2");
  m.add_label_optional("boundaries", "Retained endpoint frontier (1..4096); up to 12x+2 bounded move trials", "32");
  m.add_label_optional("divisor_partitions", "New functional-divisor partitions (0 disables, up to 4096)", "32");
  m.add_label_optional("care_phases", "Input-phase trials for divisor care completions (0 disables, up to 64)", "16");
  m.add_label_optional("local_divisors", "Existing divisors retained for local endpoint search (1..256)", "32");
  m.add_label_optional("local_candidates", "Witness-guided divisor-set trials per endpoint (0 disables, up to 4096)", "64");
  m.add_label_optional("fast_accept", "Stop after a competitive full-cone result; false continues bounded improvement search", "true");
  m.add_label_optional("max_nodes", "Source-definition and per-region logical/emission node admission limit", "8000000");
  m.add_label_optional("work",
                       "Deterministic work limit: the structural allowance (preparation, partitioning, translation, "
                       "each region's import, identity selection and freeze, emission) and, separately, the search "
                       "remainder shared by region searches in order",
                       "4000000000");
  m.add_label_optional("endpoint_work", "Maximum search work per endpoint", "16000000");
  m.add_label_optional("selection_reserve",
                       "Percent (0..95) of a region's search work that endpoint selection leaves for pair reselection, residual "
                       "rewriting and feedback; 0 lets selection use it all",
                       "50");
  m.add_label_optional("stage_work_per_node",
                       "Residual stage budgets grow to this much work per network node, so large regions are rewritten too; "
                       "0 keeps the fixed stage budget",
                       "256");
  m.add_label_optional("search_share",
                       "Cap each region's search work at its source-node share of the remainder, so every region is searched; "
                       "false lets regions draw on the shared remainder in order",
                       "true");
  m.add_label_optional("pair_candidates", "Shared endpoint pairs retained per sharing snapshot (0 disables, up to 4096)", "32");
  m.add_label_optional("pair_trials", "Maximum pair trials including affected revisits and admission failures (1..4096)", "64");
  m.add_label_optional("pair_choices", "Pair alternatives per endpoint and alternate code trials per partition (0 disables, up to 8)", "4");
  m.add_label_optional("pair_inputs", "Maximum joint independent support for a pair trial (1..16)", "16");
  m.add_label_optional("pair_work", "Maximum work for coordinated pair reselection per region", "16000000");
  m.add_label_optional("static_and", "Positive static AND cost proxy", "2");
  m.add_label_optional("static_xor", "Positive static XOR cost proxy", "4");
  m.add_label_optional("static_not", "Positive static inverter cost proxy", "1");
  m.add_label_optional("rewrite_cuts", "Maximum priority cuts per NPN4 root (1..32)", "8");
  m.add_label_optional("tmap_sharing_fanout", "Complete shared-cone mapping boundary; default 16, 0 disables, otherwise 2..4096", "16");
  m.add_label_optional("tmap_cut_limit", "Priority cuts retained per node by native mapping (1..64)", "12");
  m.add_label_optional("p1", "Bounded light native cleanup before unate endpoint selection", "false");
  m.add_label_optional("sop_tree", "Experimental symbolic SOP/mux alternative; implies final CMOS cleanup", "false");
  m.add_label_optional("literal_extract",
                       "EXPERIMENT: before the final CMOS optimization, rebuild verified DominoLatch next states whose "
                       "literal-network controls are registered as balanced mux trees + a simpler template (0 off, 1..3 depth)",
                       "0");
  m.add_label_optional("literal_stats",
                       "EXPERIMENT: write per-region literal-network (mux-controlled DOMINO input) statistics as JSON lines "
                       "to this file; empty disables. Selection and output are unchanged",
                       "");
  m.add_label_optional("multi_rep", "Experimental bounded SOP/BDD/XAG choices and sharing-aware selection; implies CMOS cleanup", "false");
  m.add_label_optional("cost_mode", "Native choice ranking: proxy, cells or area; cells/area require Liberty and imply multi_rep", "proxy");
  m.add_label_optional("cmos_cleanup", "Optimize a private final behavioral CMOS expansion", "true");
  m.add_label_optional("npn4", "Complete native NPN4 rewrite templates", "true");
  m.add_label_optional("sweep", "Exact functional sweep on at most sweep_inputs boundary inputs", "false");
  m.add_label_optional("sweep_inputs", "Exact-sweep support width in boundary inputs (1..16)", "16");
  m.add_label_optional("p1_sweep_inputs", "Exact-sweep width of the light P1 pass before unate selection (1..16)", "6");
  m.add_label_optional("sweep_table_words", "Exact-sweep truth-table budget in 64-bit words (>= 2); functions past it stay structural", "1048576");
  m.add_label_optional("sat_sweep",
                       "Simulation-guided SAT sweeping (fraiging) of the final CMOS cleanup network: merge proven-equivalent "
                       "or complementary nodes, never into a deeper one (on by default since 2026-12-10)",
                       "true");
  m.add_label_optional("sat_sweep_conflicts", "SAT sweep conflict cap per SAT call (>= 1)", "100");
  m.add_label_optional("sat_sweep_calls", "SAT sweep cap on SAT calls per region network (>= 1)", "2000");
  m.add_label_optional("sat_sweep_work", "SAT sweep counted work per region network (>= 1; simulation, encoding, conflicts)", "200000000");
  m.add_label_optional("mux_balance",
                       "Rebuild priority-mux chains as order-preserving logarithmic trees when the critical depth drops "
                       "and the estimated cost grows by at most mux_balance_area_pct",
                       "true");
  m.add_label_optional("mux_balance_per_chain",
                       "Judge each priority-mux chain on its own: keep a tree only where it is shallower than its chain, and "
                       "accept when any output gets shallower and none deeper",
                       "false");
  m.add_label_optional("mux_balance_min_arms", "Shortest priority-mux chain mux_balance rebuilds (2..256)", "3");
  m.add_label_optional("mux_balance_area_pct", "Largest estimated-cost growth mux_balance accepts, in percent (0..1000)", "25");
  m.add_label_optional("balance", "Bounded area-neutral native AND/XOR balancing", "false");
  m.add_label_optional("balance_dup_limit", "Shared critical-edge crossings in balance (0..1024); full area/depth guard remains", "0");
  m.add_label_optional("residual", "Run one native residual cleanup/rewrite/resubstitution round", "true");
  m.add_label_optional("feedback", "Reconsider affected endpoints once after residual optimization", "true");
  m.add_label_optional("residual_inputs", "Maximum independent inputs of a residual resubstitution window", "8");
  m.add_label_optional("residual_divisors", "Maximum residual resubstitution divisors", "32");
  m.add_label_optional("residual_inserted", "Maximum inserted nodes in a residual replacement (0..2)", "2");
  m.add_label_optional("residual_depth_slack", "Allowed residual depth increase", "0");
  m.add_label_optional("flatten",
                       "internal, set from synth.flatten_debug_only: auto inlines the hierarchy each color spans (dotted instance names), "
                       "so a `pass.color flat` coloring becomes one region; true (debug/benchmark only) inlines the whole hierarchy first",
                       "auto");
  m.add_label_optional("delay",
                       "Optional tmap timing BUDGET in ps (0: none), passed to the provider: buffering/sizing target, "
                       "minus reg_margin for flop-bearing regions. Untimed mapping reports logic levels, not ps",
                       "0");
  // Physical-only tmap knobs: the same meanings and defaults as pass.abc's.
  // They size and buffer mapped cells; none restructures the native network.
  m.add_label_optional("max_fanout", "tmap fanout cap: `buffer -N <n>` plus down-sizing to the budget after mapping (0 disables)", "16");
  m.add_label_optional("fanout_trees",
                       "who builds the max_fanout buffer trees: `mapper` = ABC's `buffer -N` in each region; `post` = synthesis, "
                       "after mapping (balanced, smallest buffer, the structure placement assumes for a virtual buffer node)",
                       "mapper");
  m.add_label_optional(
      "fanout_replicate",
      "registers whose Q drives more than max_fanout loads may get up to this many replicas, each reading the same D, clock, reset, enable and initial value, when the logic after Q is at least two levels deeper than the logic before D (a word-level estimate): one replica per other color that reads the register, moved into it, then the register's own readers split among the rest. Runs before the design is cut into regions; 0 = off",
      "0");
  m.add_label_optional("virtual_data", "INTERNAL: BSYN times data trees on the assembled hierarchy", "false");
  m.add_label_optional("fanout_cap_only", "INTERNAL with fanout_trees=post: a placement realizes the trees, synthesis only bounds the nets past max_fanout", "false");
  m.add_label_optional("input_trees",
                       "INTERNAL with fanout_trees=post: also tree the loads of the design's primary inputs (lhd synth sets it in a "
                       "synthesis-only run unless synth.place.virtual_buffers.realize=false); otherwise their fanout stays a virtual buffer tree",
                       "false");
  m.add_label_optional(
      "tmap_pre",
      "`;`-separated ABC GIA commands run on the logic handed to the mapper just before `&nf` (default: "
      "structural choices, so `&nf` can pick among equivalent structures). Empty maps the network as is. "
      "Heavier restructuring (`&synch2 -K 6 -C 500; &dch -C 500`) shrinks designs whose native search is "
      "exhausted, at some delay cost. Depth-first restructuring (`&sopb`, or LUT rounds `&if -m -K 6; &mfs; &save` "
      "closed by `&load; &st`) is what pass.abc's timing flow runs: `timing` names that sequence and `depth` its SOP balancing alone. Allowed: &dch &synch2 &syn2 &syn3 &syn4 &fraig "
      "&sweep &b &st &sopb &if &mfs &save &load",
      "&dch -f -C 500");
  m.add_label_optional("tmap_cells",
                       "unit|timed, tmap=abc: the delay of a cell while the mapper covers the logic (pass.abc.cells). unit (default): one "
                       "level per cell, the fewest levels on the smallest cells, sized afterwards. timed: each cell's own delay, so "
                       "a slow two-stage AND-OR cell is not taken where an inverting one is faster; more area. synth.covers "
                       "tries it on a missed constraint",
                       "unit");
  m.add_label_optional("area_relax",
                       "max percent of measured slack a timed tmap region trades back for area by re-running the same "
                       "mapping-only `&nf -R <pct>`, then re-sizing to the budget (0 disables; needs delay and NLDM)",
                       "100");
  m.add_label_optional("reg_margin",
                       "register overhead subtracted from delay for a flop-bearing tmap region: auto = mapped DFF clk->Q + "
                       "setup, a number = ps, 0 = none",
                       "auto");
  m.add_label_optional("boundary",
                       "size every tmap region against its partition environment, then re-size each in place against the "
                       "exact stitched loads/drivers (exact re-size needs delay and an NLDM Liberty)",
                       "false");
  m.add_label_optional("icg_fanout", "maximum loads per derived clock stage (0 defers to CTS, synth.clock.icg_fanout)", "8");
  m.add_label_optional("icg_input_min", "primary clock tree threshold in register bits (off defers to CTS, 0 always)", "off");
  m.add_label_optional("ware_cap", "INTERNAL local wire capacitance (fF/um)", "0");
  m.add_label_optional("ware_res", "INTERNAL local wire resistance (ohm/um)", "0");
  m.add_label_optional("ware_scale", "INTERNAL Liberty area to square microns", "1");
  m.add_label_optional("ware_direct", "use the native physical ware generators", "false");
  m.add_label_optional("ware_over_adder", "generate adders although an adder kind is set (direct seeds)", "false");
  m.add_label_optional("ware_over_multiplier", "generate multipliers although a multiplier kind is set (direct seeds)", "false");
  m.add_label_optional(
      "ware_plan",
      "recipe of each generated operation: key=auto|smallest|fastest|ripple|carryN|cska|cska_variable|csla|brent|han_carlson|ladner_fischer|sklansky|kogge_stone|logic, comma separated, * for all others",
      "");
  m.add_label_optional("memory",
                       "false|true|auto: how the mapping step realizes a native memory. false keeps it a native block; true "
                       "lowers it to registers and decode and maps those (synth.memory=flops); auto lowers only storage within "
                       "memory_max_bits or over 3 ports. The logical synthesis always treats a memory as a barrier",
                       "false");
  m.add_label_optional("memory_max_bits", "the `auto` storage threshold in bits; 0 = no limit", "1024");
  m.add_label_optional("derived_clock",
                       "map a register clocked by logic that is not a recognized clock gate to a plain DFF cell whose clock "
                       "pin the mapped logic drives (synth.clock.derived), instead of keeping a native flop that cannot be "
                       "placed",
                       "true");
  m.add_label_optional("drop_init",
                       "map a resetless register with a power-on `initial` value to a plain DFF cell and drop the value "
                       "(synth.drop_init), instead of keeping it on a native flop that cannot be placed",
                       "false");
  m.add_label_optional("port_bypass",
                       "a tmap region output reads the signal at the root of the buffer chain that leads to it, not the "
                       "chain's last buffer (synth.port_bypass); what is beyond a port is buffered by placement",
                       "false");
  m.add_label_optional("cover_timing_window", "INTERNAL recorded timing window passed by synth.timing.targets", "-1");
  m.add_label_optional("record_wires",
                       "INTERNAL a tmap=native region that maps again is sized with the wires the workdir physical record "
                       "measured at its roots. Off: the record is written and no mapping reads it",
                       "false");
  m.add_label_optional("boundary_drive",
                       "stand-in Liberty cell driving a tmap region input without a mapped driver (empty: smallest buffer; "
                       "none: ideal driver)",
                       "");
  m.add_label_optional("boundary_rounds", "rounds of the exact tmap boundary re-size (1..64)", "1");
  m.add_label_optional("depth_care", "reserved for mapped window don't-cares (unsupported)", "false");
  m.add_label_optional("depth_divisors", "reserved for mapped divisor searches (unsupported)", "false");
  m.add_label_optional("depth_blocks", "preserve recognized muxes and adder slices in USYN residual searches", "false");
  m.add_label_optional("depth_pins", "reserved for mapped pin rewiring (unsupported)", "false");
  m.add_label_optional("depth_choices", "Native timing and depth windows per region (0 to 1024)", "0");
  m.add_label_optional("depth_adaptive", "Widen priority cuts near timing or depth limits", "false");
  m.add_label_optional("depth_max", "Native logic depth goal in gates (0 off)", "0");
  m.add_label_optional("depth_protect", "Protect per-output required times during native recovery", "false");
  m.add_label_optional("tmap_wire_cost", "tmap=native price per live net in percent of inverter area, 0 disables the wire surcharge only", "0");
  m.add_label_optional("tmap_block_wire", "tmap=native wire C of a net in fF per square root of the area of its region, 0 for none", "0");
  m.add_label_optional("backsynth.area", "Permit native peephole cleanup on direct BSYN area covers", "false");
  m.add_label_optional("backsynth.prove", "Prove the seed against each original mapped blast with shared PI and Q bits", "false");
  m.add_label_optional("backsynth.seed", "Direct mapped XAG seed with native tmap: off|raw|balanced|clean|no_mux|no_resub|usyn|native", "off");
  m.add_label_optional("backsynth.topology", "Map a direct seed as xag, optimized aig, best of the two per region, or mixed: both in one graph with choices",
                       livehd::synth::kDefaultBsynTopology);
  m.add_label_optional("backsynth.prefix",
                       "Direct seeds: a chain of one operation read at every stage (a fixed-priority grant) gets one prefix network of the adder "
                       "architecture. false keeps the chain as written",
                       "true");
  m.add_label_optional("tmap_peephole", "tmap=native: replace small mapped cones and absorb inverters after covering when area drops (on by default since 2026-12-11)", "true");
  m.add_label_optional("io_load", "load in fF on a primary output for tmap sizing; negative = one typical input pin", "-1");
  m.add_label_optional("threads", "INTERNAL shared worker setting; USYN currently serializes synthesis", "1");
  m.add_label_optional("region_opts", "Per-color targeted synthesis options JSON", "");
  m.add_label_optional("library", "INTERNAL Liberty from synth.liberty; required for tmap=abc and tmap=native", "");
  m.add_label_optional("out", "Output graph-library directory", "");
  m.add_label_optional("qor", "Output report path", "");
  m.add_label_optional("cache_dir", "INTERNAL logical/tmap cache root; controlled by workdir and lhd.incremental", "");
  m.add_label_optional("timing_files", "INTERNAL timing input provenance", "");
  m.add_label_optional("invocation_context", "INTERNAL kernel invocation and observed input provenance", "");
  for (const auto key : obsolete) {
    m.add_label_optional(std::string{key}, "DEPRECATED obsolete cover option; emits a migration diagnostic", "");
  }
  register_pass(m);
}

// The memory boundary: a std::bad_alloc from anywhere below (the native
// search, technology mapping, the job manager's shared lease) leaves as a
// clean TIMEOUT-memory diagnostic rather than an exception the kernel can only
// call internal. The cooperative Resource_budget admission refuses earlier.
void Pass_usyn::work(Eprp_var& var) {
  try {
    synthesize(var);
  } catch (const std::bad_alloc&) {
    fail_out_of_memory();
  }
}

void Pass_usyn::synthesize(Eprp_var& var) {
  for (const auto& graph : var.graphs) {
    if (graph) {
      livehd::graph_util::require_sized_design(*graph, "pass.usyn");
    }
  }
  namespace fs = std::filesystem;
  namespace usyn = livehd::usyn;
  Options options;
  if (!read_options(var, options)) {
    if (!livehd::diag::sink().has_halting_errors()) {
      livehd::diag::err("pass.usyn", "invalid-options", "syntax")
          .msg("invalid native USYN limits, flags or tmap mode")
          .hint("logical_inputs/cut_inputs=1..16, clock_phases=1|2, positive work/node/cost limits, tmap=none|abc|native")
          .emit();
    }
    return;
  }
  if (options.tmap != "none" && !livehd::synth::has_tmap_provider(options.tmap)) {
    livehd::diag::err("pass.usyn", "tmap-unavailable", "unsupported")
        .msg("technology-mapping provider '{}' is unavailable in this build", options.tmap)
        .hint("use pass.usyn.tmap=native to map without ABC, or pass.usyn.tmap=none for the complete logical CMOS result")
        .emit();
    return;
  }
  options.design.tune_profile = std::string(var.get_stage("tune_profile", "auto"));
  options.design.tune_validate = std::string(var.get_stage("tune_validate", "structural"));
  options.design.tune_attempts = static_cast<uint32_t>(std::stoul(std::string(var.get_stage("tune_attempts", "24"))));
  options.design.tune_patience = static_cast<uint32_t>(std::stoul(std::string(var.get_stage("tune_patience", "3"))));
  const auto make_store = [&] {
    return std::make_shared<livehd::synth::Tune_store>(std::string(var.get_stage("tune_dir", "")), std::string(var.get_stage("tune_file", "")),
                                                       std::string(var.get_stage("tune_export", "")), var.get_stage("tune_persist", "true") != "false",
                                                       options.design.tune_profile != "off", options.design.tune_validate,
                                                       std::string(var.get_stage("tune_metadata", "[]")), std::string(var.get_stage("tune_design", "")));
  };
  options.design.tune_store = make_store();
  options.design.collect_products = bool(var.choose_multiplier);
  const auto requested_top = var.get("top", "");
  std::shared_ptr<hhds::Graph> top;
  for (const auto& graph : var.graphs) {
    if (graph && (requested_top.empty() || graph->get_name() == requested_top)) {
      top = graph;
      break;
    }
  }
  if (!top) {
    livehd::diag::err("pass.usyn", "no-top", "unsupported").msg("source top '{}' not found", requested_top).emit();
    return;
  }
  // The selected domain is a design-top input (a bus bit as port[i]): any
  // other name would quietly retain every register as clock-domain.
  if (options.physical == "domino_provisional") {
    const std::string_view clock = options.domino.clock;
    const std::string port{clock.substr(0, clock.find('['))};
    if (!top->get_io() || !top->get_io()->has_input(port)) {
      livehd::diag::err("pass.usyn", "domino-profile", "syntax")
          .msg("pass.usyn.domino_clock={} names no input of the design top {}", clock, top->get_name())
          .hint("name the one constrained clock port of the top module")
          .emit();
      return;
    }
    // A bus port is one clock per bit: the domain is one of them.
    if (port.size() == clock.size() && top->get_io()->get_bits(port) > 1) {
      livehd::diag::err("pass.usyn", "domino-profile", "syntax")
          .msg("pass.usyn.domino_clock={} is a {}-bit input of {}", clock, top->get_io()->get_bits(port), top->get_name())
          .hint(std::format("select one bit of the clock bus as {}[i]", clock))
          .emit();
      return;
    }
  }
  uint64_t job_units = 0;
  for ([[maybe_unused]] const auto node : top->body().nodes()) {
    ++job_units;
  }
  auto& jobs = livehd::Job_manager::global();
  // A concurrent BSYN cover owns a slot through fanout repair and sizing.
  const bool in_group = jobs.owns_slot();  // one of several covers mapped at once: the group already fills lhd.jobs
  auto shared_slot = var.cover_refusal && in_group ? livehd::Job_slot{} : jobs.acquire(livehd::Job_class::usyn_region, job_units);
  // Explicit whole-design flattening is a single-module output contract.
  // Optional shared-cone partition hints must not recreate module boundaries.
  if (livehd::partition::flatten_is_single_module(top.get(), options.design.flatten)) {
    options.mapping.sharing_fanout = 0;
  }
  const auto output = std::string{var.get("out", "")};
  auto base = std::string{var.get("qor", "")};
  struct Scratch {
    fs::path path;
    ~Scratch() {
      if (!path.empty()) {
        std::error_code ec;
        fs::remove_all(path, ec);
      }
    }
  } scratch;
  if (base.empty()) {
    if (!output.empty()) {
      base = output + ".qor.json";
    } else {
      auto pattern = (fs::temp_directory_path() / "livehd-usyn-XXXXXX").string();
      if (!mkdtemp(pattern.data())) {
        livehd::diag::err("pass.usyn", "scratch-create", "io").msg("cannot create report scratch directory").fatal();
      }
      scratch.path = pattern;
      base = (scratch.path / "qor.json").string();
    }
  }
  fs::create_directories(fs::absolute(base).parent_path());
  // Capture into a staging directory and swap it in only when the report is
  // published, so a failed invocation leaves the previous report's
  // provenance matching that report.
  const auto provenance_path = fs::path(base + ".provenance");
  Scratch provenance_staging;
  provenance_staging.path = fs::path(base + ".provenance.tmp");
  {
    std::error_code ec;
    fs::remove_all(provenance_staging.path, ec);
  }
  const auto provenance
      = usyn::archive_provenance(provenance_staging.path, var.get("invocation_context", ""), std::to_string(livehd::fold_salt_mix(usyn::kUsynSrcSalt)));
  const auto start = std::chrono::steady_clock::now();
  const auto elapsed = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); };
  usyn::Resource_budget resources;
  resources.entry_bytes = livehd::cost::process_footprint_bytes();
  resources.process_limit_bytes = livehd::cost::configured_budget_bytes();
  usyn::Budget work{options.work};
  work.admission = [&] {
    resources.process_limit_bytes = livehd::cost::configured_budget_bytes();  // the fixed per-process ceiling (lhd.ram_max_gb;
                                                                              // host-wide only under lhd.ram_host_share)
    return resources.admit(elapsed(), livehd::cost::process_footprint_bytes());
  };
  // One Liberty content snapshot prices native cells. cost_mode ranks logical
  // choices with it; the domino profile prices CMOS cones with it.
  const auto read_cost_model = [&](usyn::Budget& budget) -> std::optional<std::pair<usyn::Native_cost_model, std::string>> {
    std::ifstream library(options.mapping.library, std::ios::binary);
    if (!library) {
      livehd::diag::err("pass.usyn", "native-cost-library", "io").msg("native cell costs require a readable Liberty file").emit();
      return std::nullopt;
    }
    llvm::SHA256 hash;
    std::string library_contents;
    std::array<char, 65536> buffer;
    while (library) {
      library.read(buffer.data(), buffer.size());
      const auto length = static_cast<size_t>(library.gcount());
      if (length > 64 * 1024 * 1024 - library_contents.size()) {
        livehd::diag::err("pass.usyn", "native-cost-library-limit", "unsupported").msg("Liberty content snapshot exceeds 64 MiB").emit();
        return std::nullopt;
      }
      if (!budget.spend(length)) {
        livehd::diag::err("pass.usyn", "native-cost-budget", "unsupported").msg("Liberty content hashing budget").emit();
        return std::nullopt;
      }
      hash.update(llvm::StringRef(buffer.data(), length));
      library_contents.append(buffer.data(), length);
    }
    if (!library.eof()) {
      livehd::diag::err("pass.usyn", "native-cost-library", "io").msg("cannot read Liberty contents").emit();
      return std::nullopt;
    }
    auto identity = hex_digest(hash);
    auto model_work = budget.slice(100000000, 1, 4096);
    auto model = usyn::read_native_cost_text_model(library_contents, model_work);
    budget.absorb(model_work);
    if (!model) {
      livehd::diag::err("pass.usyn", "native-cost-refused", "unsupported").msg("native legal-cell cost table unavailable or over budget").emit();
      return std::nullopt;
    }
    return std::pair{std::move(*model), std::move(identity)};
  };
  std::shared_ptr<const usyn::Native_cost_model> native_model;
  if (options.design.cost_policy != "proxy") {
    const auto model_work_before = work.consumed;
    auto read = read_cost_model(work);
    options.design.cost_model_work = work.consumed - model_work_before;
    if (!read) {
      return;
    }
    native_model = std::make_shared<const usyn::Native_cost_model>(std::move(read->first));
    options.design.cost_model = native_model;
    options.design.cache.context += "/native-cost-v1/" + options.design.cost_policy + "/" + read->second + "/delay-" + std::to_string(options.mapping.delay_ps);
  }
  // The domino profile's setup has its own allowance (sharing process/time
  // admission), so the logical run and its work accounting are unchanged.
  std::shared_ptr<const livehd::domplace::Domino_reference> domino_reference;
  livehd::domplace::Physical_report_inputs domino_report;
  if (options.physical == "domino_provisional") {
    usyn::Budget physical_work{options.work};
    physical_work.admission = work.admission;
    if (!native_model) {
      auto read = read_cost_model(physical_work);
      if (!read) {
        return;
      }
      native_model = std::make_shared<const usyn::Native_cost_model>(std::move(read->first));
    }
    std::string why;
    auto reference = livehd::domplace::resolve_domino_reference(options.mapping.library, options.domino_inverter, options.domino_register, options.domino_aux,
                                                                options.domino_variants, &why);
    if (!reference) {
      livehd::diag::err("pass.usyn", "domino-reference", "unsupported")
          .msg("domino_provisional reference cells: {}", why)
          .hint("name them with pass.usyn.domino_inverter and pass.usyn.domino_register")
          .emit();
      return;
    }
    const auto cmos = livehd::liberty::find_dff_cell(options.mapping.library);
    if (!cmos || !(cmos->area > 0)) {
      livehd::diag::err("pass.usyn", "domino-reference", "unsupported")
          .msg("domino_provisional: no CMOS register with a Liberty area to compare against")
          .emit();
      return;
    }
    reference->pair_area_pct = options.domino_pair_area_pct;
    reference->clock_devices = options.domino_clock_devices;
    domino_reference = std::make_shared<const livehd::domplace::Domino_reference>(std::move(*reference));
    domino_report = {domino_reference.get(), &options.domino, cmos->name, cmos->area, physical_work.consumed};
    options.design.physical
        = [domino = domino_reference, model = native_model, select = options.domino, area = cmos->area](
              const usyn::Stateful_region& region, std::span<const std::string> names, std::span<const usyn::Physical_hint> gating, usyn::Budget& budget) {
            return livehd::domplace::select_physical(region, names, select, {domino.get(), model.get(), area}, budget, gating);
          };
    // U21: registers on recognized clock gates of the domain become enable
    // registers on the root clock (their gate stays for the CMOS ones).
    livehd::synth::Gated_fold_options fold;
    fold.domain_clock = options.domino.clock;
    fold.fall_sample = options.domino_fall_gates;
    for (const auto& icg : livehd::liberty::scan_icg_cells(options.mapping.library)) {
      fold.icg_cells.push_back({icg.name, icg.clk_pin, icg.en_pin, icg.test_pin, icg.out_pin});
    }
    options.design.gated_fold = std::move(fold);
  }
  options.design.tune_context = options.tmap + "/delay-" + std::to_string(options.mapping.delay_ps);
  if (options.tmap == "native" && options.mapping.delay_ps > 0) {
    // The native technology mapper covers the subject graph without ABC's
    // Boolean restructuring. An eight-bit ripple carry already limits lhdtrack's
    // add and br_counter paths, so give timed narrow sums Brent-Kung carries too.
    options.design.prefix_sum_min_width = 8;
  }
  if (options.tmap == "native" && options.mapping.depth_max) {
    // Only the guarded recovery probe. Its control keeps the normal threshold.
    options.design.prefix_sum_min_width = 4;
  }
  if (!options.mapping.library.empty()) {
    const auto digest = file_digest(options.mapping.library);
    if (!digest) {
      livehd::diag::err("pass.usyn", "tune-library", "io").msg("cannot hash synthesis Liberty").emit();
      return;
    }
    options.design.tune_context += *digest;
  }
  // A bounded alternative has a fixed share, independent of the first trial's
  // cache hits or search consumption. Reserve publication work in the parent.
  // Source graphs stay immutable; selection/artifacts and mapped output move
  // together, so the winner's correspondence is authoritative.
  const bool compare = options.tmap != "none" && options.tmap_trials == 2 && (!options.design.logical.pre_optimize || !options.design.multi_rep);
  const auto trial_cap = compare ? (work.remaining - work.remaining / 16) / 2 : work.remaining;
  auto native_work = work.slice(trial_cap);
  if (options.mapping.choices.limit && options.tmap == "native") {
    auto& choices = options.mapping.choices;
    choices.build = usyn::depth_choices;
    choices.producer = usyn::kUsynSrcSalt;
    // With two trials the parent already withholds 1/16. Spend at most
    // 3/4 of that reserve on windows, leaving 1/64 for publication. This
    // keeps both logical searches identical to their no-choice controls.
    if (compare) {
      choices.credits = trial_cap / 20;
    } else {
      choices.credits = options.design.choice_reserve = trial_cap / 8;
    }
    options.mapping.depth_protect = true;
  }
  if (!options.design.literal_stats.empty() && options.tmap != "none") {
    options.design.literal_tmap = std::make_shared<livehd::synth::Tmap_options>(options.mapping);
    options.design.literal_tmap_provider = options.tmap;
    options.design.literal_tmap->cache_directory.clear();  // the experiment's cones must not pollute the mapped cache
  }
  // What a placement of this design measured. The regions that map again read it only on
  // request: the record is advice that has yet to show a gain after placement.
  if (!options.design.cache.directory.empty()) {
    try {
      auto record = livehd::synth::Physical_record::load(options.design.cache.directory.string());
      if (!record.regions.empty()) {
        options.record = std::make_shared<const livehd::synth::Physical_record>(std::move(record));
      }
    } catch (const std::runtime_error&) {  // an unreadable record is no record
    }
  }
  if (options.record_wires || options.mapping.timing_window_percent) {
    options.mapping.physical = options.record;
  }
  if (options.mapping.timing_window_percent) {
    options.design.measured = options.record;
    options.design.timing_window_percent = options.mapping.timing_window_percent;
  }
  const auto publish = [&](hhds::GraphLibrary& source) {
    if (!output.empty()) {
      auto& destination = livehd::Hhds_graph_library::instance(output);
      if (std::find_if(var.graphs.begin(), var.graphs.end(), [&](const auto& g) { return g && g->get_io()->get_library() == &destination; })
          != var.graphs.end()) {
        livehd::diag::err("pass.usyn", "output-is-input", "io").msg("USYN output library must differ from the source library").fatal();
      }
      for (const auto gid : destination.all_gids()) {
        destination.delete_graphio(destination.find_io(gid));
      }
      if (!livehd::copy_with_callees(destination, source, top->get_name())) {
        livehd::diag::err("pass.usyn", "publish-failed", "internal").msg("could not publish USYN output").fatal();
      }
    }
  };
  const auto record_cover = [&](const livehd::synth::Mapped_design* mapped) {
    // The covers of the selected mapping go to the workdir physical record: a placement of
    // this design measures at those roots. A mapper that keeps no cover (ABC) writes nothing.
    if (mapped && !options.design.cache.directory.empty()
        && std::any_of(mapped->regions.begin(), mapped->regions.end(), [](const auto& q) { return !q.structure.empty(); })) {
      const auto directory = options.design.cache.directory.string();
      // An unreadable record was not loaded for the mapping and starts again here: it is advice, never an input a
      // result needs.
      auto record = options.record ? *options.record : livehd::synth::Physical_record{};
      bool changed = false;
      int wired = 0;
      for (const auto& q : mapped->regions) {
        wired += q.wired;
        if (!q.structure.empty()) {
          changed |= record.mapped(q.module, q.structure, q.cover);
        }
      }
      if (wired > 0) {
        std::print("pass.usyn: {} cell(s) mapped with the wire the workdir physical record measured\n", wired);
      }
      try {
        if (changed) {
          record.save(directory);
        }
      } catch (const std::runtime_error& error) {
        livehd::diag::warn("pass.usyn", "physical-record", "io").msg("{}", error.what()).emit();
      }
    }
  };
  if (options.mapping.ware_direct) {
    options.mapping.ware_env.placement = options.record;
  }
  options.mapping.feedback = var.depth_feedback;
  if (options.mapping.backsynth_seed != "off") {
    if (options.physical != "none" || options.mapping.choices.limit) {
      livehd::diag::err("pass.usyn", "backsynth-mode", "unsupported").msg("direct XAG seeds require CMOS without depth choices").emit();
      return;
    }
  }
  if (options.mapping.backsynth_seed != "off" && options.mapping.backsynth_seed != "usyn" && options.mapping.backsynth_seed != "native") {
    auto& mapping = options.mapping;
    const auto& d = options.design;
    const std::string name(top->get_name());
    mapping.seed_state = std::make_shared<livehd::synth::State_options>(livehd::synth::State_options{.state_sweep = d.state_sweep,
                                                                                                     .merge_registers = d.merge_registers,
                                                                                                     .flat_sweep = d.flat_sweep,
                                                                                                     .clock_gate = d.clock_gate,
                                                                                                     .clock_gate_min_bits = d.clock_gate_min_bits,
                                                                                                     .clock_gate_depth = d.clock_gate_depth,
                                                                                                     .clock_data_input = d.clock_data_input,
                                                                                                     .top = name});
    mapping.seed_flatten = d.flatten;
    if (!d.auto_sum_adder) {
      mapping.seed_arithmetic.adder = d.adder;
    }
    if (!d.auto_multiplier) {
      mapping.seed_arithmetic.multiplier = d.multiplier;
    }
    if (!d.auto_barrel) {
      mapping.seed_arithmetic.reverse_barrel = d.reverse_barrel;
    }
    mapping.seed_arithmetic.block_size = d.adder_block;
    mapping.seed_sum_min_width = d.prefix_sum_min_width;
    mapping.seed_regions = d.region_opts;
    mapping.cone_plan = var.cone_plan;
    mapping.preparation = var.preparation;
    mapping.seed_unroll = d.unroll_carry;
    mapping.seed_specialize = d.specialize;
    mapping.seed_boundary_bits = d.boundary_bits;
    mapping.threads = in_group ? 1 : std::max(1u, jobs.ceiling());
    mapping.admission = [&](std::string_view) { return work.admission(); };
    auto result = livehd::synth::technology_map(options.tmap, top, mapping);
    if (!result.design) {
      if (var.cover_refusal && result.status == livehd::synth::Tmap_status::refused) {
        *var.cover_refusal = result.reason.empty() ? "direct XAG mapping refused" : std::move(result.reason);
        return;
      }
      livehd::diag::err("pass.usyn", "backseed-refused", "unsupported").msg("direct XAG mapping failed: {}", result.reason).emit();
      return;
    }
    record_cover(result.design.get());
    var.backsynth_seeds = result.design->backsynth_seeds;
    // A direct seed has no native decision report: drop an earlier run's, so no reader takes it for this one.
    std::error_code stale_ec;
    fs::remove(base + ".usyn.json", stale_ec);
    fs::remove_all(provenance_path, stale_ec);
    fs::remove_all(base + ".usyn.artifacts", stale_ec);
    write_file(base, usyn::mapping_report(*result.design, options.tmap, mapping));
    publish(result.design->library);
    livehd::diag::stat("pass.usyn", "backseed", "progress")
        .msg("{} seed, {} regions in {:.2f} ms", mapping.backsynth_seed, result.design->regions.size(), elapsed())
        .emit();
    return;
  }
  if (options.mapping.ware_direct && options.tmap == "native" && !options.mapping.prove_seed && options.physical == "none" && !options.design.adder_block
      && options.design.auto_sum_adder && options.design.region_opts.empty()) {
    std::string why;
    if (auto library = livehd::tmap::shared_match_library(options.mapping.library, why, true)) {
      options.design.direct = std::make_shared<livehd::ware::Generator>(std::move(library), std::nullopt, true, options.design.auto_multiplier,
                                                                        livehd::ware::Plan(options.mapping.ware_plan));
    }
  }
  auto selected = usyn::synthesize_cmos_design(top, options.design, native_work);
  work.absorb(native_work);
  if (!selected.design) {
    livehd::diag::err("pass.usyn", "synthesis-refused", "unsupported")
        .msg("{}native synthesis failed: {}{}", refusal_prefix(resources), selected.reason, resources.reason.empty() ? "" : "; " + resources.reason)
        .emit();
    return;
  }
  std::unique_ptr<livehd::synth::Mapped_design> mapped;
  std::vector<usyn::Mapping_trial> trials;
  if (options.tmap != "none") {
    const auto mapping_cache_root = options.mapping.cache_directory;
    // Keep the incumbent's published generation at the existing tmap root.
    // The alternative uses its own generation below choices, so it cannot
    // make a cold invocation look warm by reading the first trial's stores.
    options.mapping.admission = [&](std::string_view) { return work.admission(); };
    auto result = livehd::synth::technology_map(options.tmap, selected.design->top, options.mapping);
    if (!result.design) {
      // A memory refusal from the mapping regions (the lhd.ram_max_gb ceiling) carries the formal tools' word for it.
      const bool memory = result.reason.find("does not fit in memory") != std::string::npos;
      livehd::diag::err("pass.usyn", "tmap-refused", "unsupported")
          .msg("{}technology mapping failed: {}", memory ? livehd::lec::outcome_word(livehd::lec::Outcome::Timeout_memory) + ": " : std::string{},
               result.reason)
          .emit();
      return;
    }
    mapped = std::move(result.design);
    if (compare) {
      const auto price_admission = [&] { return work.spend(1024); };
      auto first_cost = livehd::synth::mapped_cost(*mapped, price_admission, domino_cell_area(*selected.design));
      trials.push_back({options.design.logical.pre_optimize, options.design.multi_rep, true, trial_cap, native_work.consumed, elapsed(), first_cost,
                        first_cost ? "" : "mapped cost unavailable; keep incumbent"});
      for (const auto& region : selected.design->regions) {
        trials.back().search_used += region.search.work + region.cmos_search.work;
      }
      // Without the incumbent's mapped cost no alternative can be selected:
      // do not spend the second native share and a second technology map.
      if (first_cost) {
        auto alternative_options = options.design;
        alternative_options.logical.pre_optimize = true;
        alternative_options.multi_rep = true;
        auto alternative_work = work.slice(trial_cap);
        const auto trial_start = elapsed();
        auto alternative = usyn::synthesize_cmos_design(top, alternative_options, alternative_work);
        work.absorb(alternative_work);
        usyn::Mapping_trial trial{true, true, false, trial_cap, alternative_work.consumed, 0, {}, alternative.reason};
        if (alternative.design) {
          for (const auto& region : alternative.design->regions) {
            trial.search_used += region.search.work + region.cmos_search.work;
          }
        }
        if (alternative.design && !work.resource_exhausted && work.admission()) {
          auto alternative_mapping = options.mapping;
          if (!mapping_cache_root.empty()) {
            alternative_mapping.cache_directory = (fs::path(mapping_cache_root) / "choices").string();
          }
          auto alternative_mapped = livehd::synth::technology_map(options.tmap, alternative.design->top, alternative_mapping);
          trial.reason = alternative_mapped.reason;
          if (alternative_mapped.design) {
            trial.cost = livehd::synth::mapped_cost(*alternative_mapped.design, price_admission, domino_cell_area(*alternative.design));
            if (!trial.cost) {
              trial.reason = "mapped cost unavailable; keep incumbent";
            } else if (var.prefer_mapping ? var.prefer_mapping(mapped->library, alternative_mapped.design->library, trial.reason)
                                          : mapped_better(*trial.cost, *first_cost)) {
              trials.front().selected = false;
              trial.selected = true;
              selected = std::move(alternative);
              mapped = std::move(alternative_mapped.design);
              options.design = std::move(alternative_options);
            }
          }
        }
        trial.elapsed_ms = elapsed() - trial_start;
        trials.push_back(std::move(trial));
      }
    }
  }
  if (var.choose_multiplier && mapped && !selected.design->automatic_products.empty() && !livehd::diag::sink().has_halting_errors()) {
    auto candidate = options.design;
    candidate.tune_store = make_store();
    usyn::Design_result logical;
    livehd::synth::Tmap_result physical;
    usyn::Mapping_trial trial;
    const auto retry = [&](const std::string& region) -> hhds::GraphLibrary* {
      if (!candidate.csa_region.empty() || region.empty() || !work.admission()) {
        return nullptr;
      }
      candidate.csa_region = region;
      // Charge the retry to the remaining structural allowance. Leave
      // publication credit even if the alternative runs out of work.
      auto budget = work.slice(trial_cap, 1, work.remaining / 16);
      const auto retry_start = elapsed();
      trial.p1 = candidate.logical.pre_optimize;
      trial.multi_rep = candidate.multi_rep;
      trial.work_limit = budget.remaining;
      logical = usyn::synthesize_cmos_design(top, candidate, budget);
      work.absorb(budget);
      if (!logical.design || !logical.design->tried_csa || !work.admission()) {
        return nullptr;
      }
      // Like the pre-optimize alternative, map in a private generation so the
      // trial neither reads nor publishes into the incumbent's tmap stores.
      auto retry_mapping = options.mapping;
      if (!retry_mapping.cache_directory.empty()) {
        retry_mapping.cache_directory = (fs::path(retry_mapping.cache_directory) / "multiplier").string();
      }
      physical = livehd::synth::technology_map(options.tmap, logical.design->top, retry_mapping);
      trial.elapsed_ms = elapsed() - retry_start;
      trial.work_used = budget.consumed;
      for (const auto& r : logical.design->regions) {
        trial.search_used += r.search.work + r.cmos_search.work;
      }
      return physical.design ? &physical.design->library : nullptr;
    };
    const bool keep = var.choose_multiplier(mapped->library, selected.design->automatic_products, retry);
    if (physical.design && !trials.empty()) {
      trial.reason = "timing-driven csa in " + candidate.csa_region;
      trial.selected = keep;
      if (keep) {
        for (auto& t : trials) {
          t.selected = false;
        }
      }
      trials.push_back(std::move(trial));
    }
    if (keep && physical.design) {
      selected = std::move(logical);
      mapped = std::move(physical.design);
      options.design = std::move(candidate);
    }
  }
  if (livehd::diag::sink().has_halting_errors()) {
    return;
  }
  if (!work.admission()) {
    livehd::diag::err("pass.usyn", "publication-refused", "unsupported").msg("{}{}", refusal_prefix(resources), resources.reason).emit();
    return;
  }
  record_cover(mapped.get());
  if (options.design.tune_profile == "on" && options.design.tune_validate != "structural") {
    absl::flat_hash_map<hhds::Gid, hhds::Graph*> definitions;
    for (const auto& graph : var.graphs) {
      if (graph) {
        definitions[graph->get_gid()] = graph.get();
      }
    }
    for (auto* library : {&selected.design->library, &selected.design->proof_library}) {
      for (auto gid : library->all_gids()) {
        if (auto graph = library->get_graph(gid)) {
          definitions[gid] = graph.get();
        }
      }
    }
    const auto prove = [&](hhds::Graph* ref, hhds::Graph* impl, std::string_view name) {
      return livehd::synth::validate_tune_equivalence(ref, impl, definitions, *options.design.tune_store, "pass.usyn", options.design.tune_validate, name);
    };
    if (options.design.tune_validate == "design") {
      options.design.tune_store->authorize_all(prove(top.get(), selected.design->top.get(), requested_top));
    } else {
      for (const auto& [name, key] : selected.design->tune_keys) {
        auto ref = selected.design->proof_library.find_io(selected.design->tune_refs[name]), impl = selected.design->library.find_io(name);
        options.design.tune_store->authorize(key, ref && impl && prove(ref->get_graph().get(), impl->get_graph().get(), name));
      }
    }
  }
  options.design.tune_store->save();
  // The provisional model bundle: written to a staging directory now and
  // published with the report, so a refused bundle publishes nothing.
  const auto bundle_path = fs::path(base + ".domino");
  Scratch bundle_staging;
  if (domino_reference) {
    const auto refuse_bundle
        = [](std::string_view reason) { livehd::diag::err("pass.usyn", "domino-bundle", "unsupported").msg("domino_provisional bundle: {}", reason).emit(); };
    auto design = livehd::domplace::collect_domino_design(*selected.design, work);
    if (!design) {
      refuse_bundle("work budget");
      return;
    }
    livehd::domplace::Bundle_inputs inputs;
    std::vector<std::string> lefs;
    for (std::string_view rest = options.lef; !rest.empty();) {
      const auto comma = rest.find(',');
      lefs.emplace_back(rest.substr(0, comma));
      rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
    }
    for (const auto& lef : lefs) {
      const auto digest = file_digest(lef);
      if (lef.empty() || !digest) {
        refuse_bundle("cannot read LEF '" + lef + "'");
        return;
      }
      inputs.provenance.emplace_back("lef", lef + " sha256:" + *digest);
    }
    inputs.provenance.emplace_back("liberty", options.mapping.library + " sha256:" + file_digest(options.mapping.library).value_or("?"));
    inputs.provenance.emplace_back("row_access", options.row_access);
    livehd::physical::Technology tech;
    try {
      tech = livehd::physical::read_lef(lefs);
      const auto route = livehd::domplace::domino_route_policy(tech, &inputs.technology);
      inputs.geometry
          = livehd::domplace::geometry_inputs(tech, domino_reference->inverter.name, route, livehd::physical::resolve_row_access(options.row_access));
    } catch (const std::exception& error) {
      refuse_bundle(error.what());
      return;
    }
    inputs.reference = domino_reference.get();
    inputs.stage.clock = options.domino.clock;
    inputs.eval_fo4 = options.domino_eval_fo4;
    inputs.precharge_fo4 = options.domino_precharge_fo4;
    inputs.setup_eval_fo4 = options.domino_setup_eval_fo4;
    inputs.precharge_margin_fo4 = options.domino_precharge_margin_fo4;
    inputs.stage.uncertainty_first_ps = options.domino_uncertainty_first_ps;
    inputs.stage.uncertainty_second_ps = options.domino_uncertainty_second_ps;
    inputs.area_margin_pct = options.domino.area_margin_pct;
    bundle_staging.path = fs::path(base + ".domino.tmp");
    auto bundle = livehd::domplace::generate_domino_bundle(*design, inputs, bundle_staging.path);
    if (!bundle.ok) {
      refuse_bundle(bundle.reason);
      return;
    }
    if (!bundle.delay_issue.empty()) {
      livehd::diag::warn("pass.usyn", "domino-delay", "unsupported")
          .msg("domino_provisional stage delay: {}", bundle.delay_issue)
          .hint(
              "the stage timing reports the class unmeasured; set pass.usyn.domino_eval_fo4/domino_precharge_fo4 or "
              "use a Liberty with NLDM tables for the reference inverter and register")
          .emit();
    }
    domino_report.bundle = bundle_path.filename().string();
    domino_report.bundle_macros = bundle.macros;
    domino_report.bundle_diagnostics = std::move(bundle.diagnostics);
    domino_report.footprints = std::move(bundle.footprints);
  }
  const auto artifact_path = fs::path(base + ".usyn.artifacts");
  fs::create_directories(artifact_path);
  std::vector<std::string> artifact_paths;
  usyn::Artifact_limits artifact_limits;
  artifact_limits.nodes = options.design.logical.max_nodes;
  artifact_limits.formula_nodes = options.design.logical.endpoint.functions.max_formula_nodes;
  for (size_t i = 0; i < selected.design->regions.size(); ++i) {
    const auto& region = selected.design->regions[i];
    auto artifact = usyn::serialize_artifact(region.module_name, livehd::synth::State_target::cmos, region.selected, work, artifact_limits);
    if (artifact.status != usyn::Status::feasible) {
      livehd::diag::err("pass.usyn", "artifact-refused", "unsupported").msg("{}: {}", region.module_name, artifact.reason).emit();
      return;
    }
    // Content-addressed files keep a previous report's artifacts intact when
    // a later invocation fails before publishing its new report.
    if (!work.spend(artifact.bytes.size())) {
      livehd::diag::err("pass.usyn", "artifact-refused", "unsupported").msg("artifact publication budget").emit();
      return;
    }
    llvm::SHA256 hash;
    hash.update(llvm::StringRef(artifact.bytes));
    const auto digest = hex_digest(hash);
    const auto path = artifact_path / (digest + ".usyn");
    const auto temporary = fs::path(path.string() + ".tmp");
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file.write(artifact.bytes.data(), static_cast<std::streamsize>(artifact.bytes.size()));
    file.close();
    if (!file) {
      std::error_code ec;
      fs::remove(temporary, ec);
      livehd::diag::err("pass.usyn", "artifact-write", "io").msg("cannot write {}", path.string()).fatal();
    }
    fs::rename(temporary, path);
    artifact_paths.push_back((artifact_path.filename() / path.filename()).generic_string());
  }
  if (!work.admission()) {
    livehd::diag::err("pass.usyn", "publication-refused", "unsupported").msg("{}{}", refusal_prefix(resources), resources.reason).emit();
    return;
  }
  const auto report = usyn::native_report(*selected.design, options.design, options.tmap, elapsed(), resources.peak_bytes, provenance_path.filename().string(),
                                          provenance, artifact_paths, trials, options.physical,
                                          domino_reference ? livehd::domplace::physical_report(*selected.design, domino_report) : std::string{});
  {
    // rename() cannot replace a non-empty directory: move the old capture
    // aside (restored if the swap fails), then drop it once the new one is in.
    std::error_code ec;
    const auto previous = fs::path(base + ".provenance.old");
    fs::remove_all(previous, ec);
    bool moved_aside = false;
    if (fs::exists(provenance_path, ec)) {
      fs::rename(provenance_path, previous, ec);
      moved_aside = !ec;
    }
    ec.clear();
    fs::rename(provenance_staging.path, provenance_path, ec);
    if (ec) {
      if (moved_aside) {
        std::error_code restore_ec;
        fs::rename(previous, provenance_path, restore_ec);
      }
      livehd::diag::err("pass.usyn", "provenance-write", "io").msg("cannot publish {}", provenance_path.string()).fatal();
    }
    fs::remove_all(previous, ec);
    provenance_staging.path.clear();
    // The bundle belongs to this report; a run without the profile drops a
    // previous run's bundle.
    fs::remove_all(bundle_path, ec);
    if (!bundle_staging.path.empty()) {
      ec.clear();
      fs::rename(bundle_staging.path, bundle_path, ec);
      if (ec) {
        livehd::diag::err("pass.usyn", "domino-bundle", "io").msg("cannot publish {}", bundle_path.string()).fatal();
      }
      bundle_staging.path.clear();
    }
  }
  write_file(base + ".usyn.json", report);
  write_file(base, mapped ? usyn::mapping_report(*mapped, options.tmap, options.mapping) : report);
  {
    // The new report is published: drop artifacts that only earlier reports
    // referenced, so a copied archive holds exactly this report's regions.
    std::set<std::string> published;
    for (const auto& relative : artifact_paths) {
      published.insert(fs::path(relative).filename().string());
    }
    std::error_code ec;
    for (fs::directory_iterator it(artifact_path, ec), end; !ec && it != end; it.increment(ec)) {
      const auto name = it->path().filename().string();
      if (it->is_regular_file() && it->path().extension() == ".usyn" && !published.contains(name)) {
        std::error_code remove_ec;
        fs::remove(it->path(), remove_ec);
      }
    }
  }
  if (mapped && mapped->backsynth_seeds) {
    var.backsynth_seeds = mapped->backsynth_seeds;
  }
  publish(mapped ? mapped->library : selected.design->library);
  std::print("[pass.usyn] native synthesis: {} region(s), target=cmos, tmap={}, {:.1f} ms\n", selected.design->regions.size(), options.tmap, elapsed());
  if (domino_reference) {
    uint64_t eligible = 0, converted = 0;
    for (const auto& region : selected.design->regions) {
      for (const auto& state : region.physical->states) {
        eligible += state.eligible;
        converted += state.decision == usyn::Physical_decision::domino;
      }
    }
    std::print("[pass.usyn] domino_provisional: {} of {} eligible state(s) are domino cell instances; bundle {} ({} macros)\n", converted, eligible,
               bundle_path.string(), domino_report.bundle_macros);
  }
}
