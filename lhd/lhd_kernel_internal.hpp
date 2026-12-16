// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "bench.hpp"
#include "debug_env.hpp"
#include "eprp.hpp"
#include "flow_steps.hpp"
#include "lhd.hpp"
#include "nest_regions.hpp"
#include "stage_mem.hpp"

void setup_inou_yosys();
class Lnast;

namespace livehd::placement::late {
struct Sdc_units;
}

namespace lhd {

namespace fs = std::filesystem;

// Cross-frontend graph names pair by canonical entity only when that entity is
// unique within one side; ambiguous names retain their full spelling.
class Entity_canonicalizer {
public:
  explicit Entity_canonicalizer(const Eprp_var& var);
  [[nodiscard]] std::string operator()(std::string_view full_name) const;

private:
  absl::flat_hash_map<std::string, size_t> counts_;
};

inline constexpr uint32_t kHhdsGraphBodyMagic = 0x48484742;  // "HHGB"
inline constexpr uint32_t kHhdsTreeBodyMagic  = 0x48485442;  // "HHTB"

// One --set/--config namespace. `list` controls `lhd list options`/`describe`
// VISIBILITY only — validation and merge_sets accept every named namespace, so
// a legacy spelling keeps working while the listing shows one canonical name
// per option (sim.* IS the sim vocabulary (compile.sim.* deleted); the formal
// tools share the `formal.` root — formal.lec.* / formal.isabelle.* /
// formal.lean.* — with options common across them listed once as formal.*).
struct Set_pass {
  std::string_view set_name;
  std::string_view method;
  enum class List : uint8_t {
    all,       // canonical namespace: list every label
    none,      // accepted alias (legacy spelling): list nothing
    common,    // list only the labels set_flag_is_common() places here
    specific,  // list every label set_flag_is_common() does not
  } list = List::all;
};

// pass.lec labels whose MEANING is shared across the formal tools (`lhd lec`
// and the `lhd formal` verify engine read all of these): canonical spelling
// `formal.<flag>`. Everything else on pass.lec is ref/impl-pairing machinery:
// canonical spelling `formal.lec.<flag>`.
inline constexpr std::string_view kFormalCommonFlags[] = {
    "abc",
    "abc_conflicts",
    "abc_mem",
    "assume_check",
    "bound",
    "engine",
    "profile",
    "portfolio",
    "effort",
    "ignore_memory",
    "mine",
    "partitions",
    "pdr",
    "pdr_conflicts",
    "phase",
    "report",
    "reset",
    "reset_cycles",
    "retry",
    "reuse",
    "sec_conflicts",
    "solver",
    "spec_mining_work",
    "simfail",
    "simfail_run",
    "split",
    "stats",
    "watchdog_s",
    "witness",
    "work_budget",
};

// pass.color labels that ONLY the `synth` algorithm reads (color_synth*.cpp):
// canonical spelling `pass.color.synth.<flag>`. Every other pass.color label --
// the algorithm choice, generic post-processing, the ware_* policy that
// pass.abc honors under ANY coloring, and the other algorithms' own knobs --
// stays `pass.color.<flag>`.
inline constexpr std::string_view kColorSynthFlags[] = {
    "boundary_wiring",
    "convex",
    "ctrl_cones",
    "ctrl_max_gate",
    "ctrl_min_gate",
    "deep_path",
    "deep_side",
    "flop_to_flop",
    "forward",
    "isolate_divergence",
    "join",
    "join_gain",
    "join_trials",
    "liberty",
    "mapper",
    "max_gate",
    "max_ge",
    "memory_color_first",
    "min_color_nodes",
    "min_gate",
    "min_ge",
    "mode",
    "name_weight",
    "stop_arith",
    "stop_cmp",
    "stop_mux",
    "stop_shift",
};

// The common/specific split of a method shared by two namespaces (Set_pass
// List::common / List::specific): true when `flag` belongs to the COMMON one.
// pass.lec: `formal.<flag>` for kFormalCommonFlags, `formal.lec.<flag>` for the
// pairing machinery. pass.color: `pass.color.<flag>` except kColorSynthFlags,
// which are `pass.color.synth.<flag>`. Keyed on (method, flag), so a label that
// merely SHARES a name with one of these on another method is unaffected.
inline bool set_flag_is_common(std::string_view method, std::string_view flag) {
  const auto in = [flag](const auto& table) {
    for (const auto& f : table) {
      if (f == flag) {
        return true;
      }
    }
    return false;
  };
  if (method == "pass.lec") {
    return in(kFormalCommonFlags);
  }
  if (method == "pass.color") {
    return !in(kColorSynthFlags);
  }
  return false;
}

// REMOVED namespaces/flags (no back-compat): using one
// errors with a directed "use X instead" hint. `formal_split` = the lec split
// (common flags -> formal.<f>, pairing machinery -> formal.lec.<f>).
struct Renamed_ns {
  std::string_view old_ns;
  std::string_view new_ns;
  bool             formal_split = false;
};
inline constexpr Renamed_ns kRenamedSetPasses[] = {
    {      "pass.synth",       "pass.usyn", false},
    {             "lec",          "formal",  true},
    {     "compile.sim",             "sim", false},
    {"compile.isabelle", "formal.isabelle", false},
    {    "compile.lean",     "formal.lean", false},
};
inline constexpr std::pair<std::string_view, std::string_view> kRenamedFlags[] = {
    // `mine` read as "my own", and the one budget funds three SPECULATIVE
    // post-run phases (straggler list, timeout-core diagnosis, invariant
    // mining), so the spelling now says which. Renaming it also frees the
    // `min_*` space: `min_timeout` (the per-unit floor under the soft total) and
    // `mine_timeout` differed by one letter and meant unrelated things.
    { "minetimeout", "spec_mining_work"},
    {"mine_timeout", "spec_mining_work"},
    {     "prpfail",             "simfail"},
    {  "prpfailrun",         "simfail_run"},
    { "prpfail_run",         "simfail_run"},
    {"vcdfakedelay",      "vcd_fake_delay"},
    {         "min",              "min_ge"},
    {         "max",              "max_ge"},
    {         "seq",            "register"},
};

// REMOVED flags with no replacement: a directed "was removed, here is why"
// instead of the generic unknown-flag guess. Keyed on the flag leaf, so it
// applies whatever namespace it was spelled under.
inline constexpr std::pair<std::string_view, std::string_view> kRemovedFlags[] = {
    {       "cache",
     "incremental reuse is ONE kernel switch now: `--set lhd.incremental=false` turns the compile, pass.abc and "
     "formal/lec caches off together (they are on by default under a user --workdir). The per-tier "
     "compile.cache / pass.abc.cache / formal.cache flags are gone"                                                        },
    {       "yosys",
     "yosys is linked in-process now (Yosys::Pass::call), so there is no external binary to point at. The label was "
     "registered but never read; drop the flag"                                                                            },
    { "budget_mode",
     "the budget scheduler is no longer a mode. Use formal.effort to select testing or proof and "
     "formal.work_budget for the deterministic work allowance"                                                                         },
    {      "rlimit",
     "use formal.work_budget (work units, cvc5 resource units underneath) with formal.effort=proof for a "
     "proof-only allowance, or formal.effort=test for sampled testing"                                       },
    {"effort_proof",
     "the separate proof resource budget was removed. Use formal.effort to select testing or proof and "
     "formal.work_budget for the deterministic work allowance"                                                                         },
    {      "absorb",
     "the synth algorithms colour the flat view now, so crossing a module boundary is the default, not a size-triggered "
     "inline; min_ge no longer doubles as the absorb threshold (pass.color.synth.max_gate bounds a `cones` region instead)"},
};

// Retired public settings, including pass labels still used by the kernel.
// Match on method rather than spelling so aliases cannot bypass the boundary.
struct Retired_set_option {
  std::string_view method;
  std::string_view flag;
  std::string_view hint;
};
inline constexpr Retired_set_option kRetiredSetOptions[] = {
    {        "pass.usyn","threads",                                                            "Use --set lhd.jobs=N for shared native synthesis admission."                         },
    {"inou.cgen.verilog",                   "verbose",                                                               "This option had no implemented effect; drop the setting."},
    {        "pass.lean",                 "normalize",                                                               "This option had no implemented effect; drop the setting."},
    {     "pass.semdiff",                       "alg",                                                               "This option had no implemented effect; drop the setting."},
    {     "pass.semdiff",                   "verbose",                                                               "This option had no implemented effect; drop the setting."},
    {       "pass.color",                   "compact",                                                               "This option had no implemented effect; drop the setting."},
    {              "sim",                   "flatten",                                                               "This option had no implemented effect; drop the setting."},
    {      "pass.formal",                   "enabled",                                                   "Use --set compile.formal.mode=none to disable compile-time checking."},
    {         "pass.abc",                       "out",                                                                    "Use --emit-dir lg:DIR for the output graph library."},
    {   "pass.partition",                       "out",                                                                    "Use --emit-dir lg:DIR for the output graph library."},
    {     "pass.liberty",                       "out",                                                                    "Use --emit-dir lg:DIR for the output graph library."},
    { "pass.single_edge",                       "out",                                                                    "Use --emit-dir lg:DIR for the output graph library."},
    {  "inou.yosys.tolg",                  "frontend",                                                                 "Select --reader yosys-verilog or --reader yosys-slang."},
    {       "inou.slang",                   "defines",                                                                       "Pass -D NAME=VALUE after -- to the slang reader."},
    {       "inou.slang",                  "includes",                                                                              "Pass -I DIR after -- to the slang reader."},
    {       "inou.slang",                 "undefines",                                                                             "Pass -U NAME after -- to the slang reader."},
    {         "pass.abc",                "small_flow",                                                             "This unused optional policy was removed; drop the setting."},
    {         "pass.abc",                  "small_ge",                                                             "This unused optional policy was removed; drop the setting."},
    {         "pass.abc",              "small_min_ge",                                                             "This unused optional policy was removed; drop the setting."},
    {         "pass.abc",                 "ctrl_flow",                                                             "This unused optional policy was removed; drop the setting."},
    {         "pass.abc",           "ctrl_area_relax",                                                             "This unused optional policy was removed; drop the setting."},
    {         "pass.abc",       "ctrl_time_budget_ms",                                                             "This unused optional policy was removed; drop the setting."},
    {  "inou.yosys.tolg",                       "abc",                                                             "This unused optional policy was removed; drop the setting."},
    {  "inou.yosys.tolg",                   "techmap",                                                             "This unused optional policy was removed; drop the setting."},
    {  "inou.yosys.tolg",                  "elab_top",                                                             "This unused optional policy was removed; drop the setting."},
    {  "inou.yosys.tolg",                "rename_top",                                                             "This unused optional policy was removed; drop the setting."},
    {      "pass.formal",                    "active",                                           "The kernel manages this implementation setting internally; drop the setting."},
    {      "pass.formal",            "hier_preflight",                                           "The kernel manages this implementation setting internally; drop the setting."},
    {       "pass.upass",              "import_defer",                                           "The kernel manages this implementation setting internally; drop the setting."},
    {       "pass.upass",                       "dce",                                           "The kernel manages this implementation setting internally; drop the setting."},
    {       "pass.upass",                   "inherit",                                           "The kernel manages this implementation setting internally; drop the setting."},
    {       "pass.upass", "preserve_param_provenance",                                           "The kernel manages this implementation setting internally; drop the setting."},
    {       "pass.upass",                "ssa_stream",                                           "The kernel manages this implementation setting internally; drop the setting."},
    {       "inou.slang",               "slang_flags",                                                "Pass reader arguments after -- instead of setting serialized arguments."},
    {  "inou.yosys.tolg",               "slang_flags",                                                "Pass reader arguments after -- instead of setting serialized arguments."},
    {         "pass.abc",                     "stats",                                                                    "Use --stats or --set lhd.stats=true for statistics."},
    {       "pass.color",                     "stats",                                                                    "Use --stats or --set lhd.stats=true for statistics."},
    {   "pass.opentimer",                     "stats",                                                                    "Use --stats or --set lhd.stats=true for statistics."},
    {     "pass.semdiff",                     "stats",                                                                    "Use --stats or --set lhd.stats=true for statistics."},
    {         "pass.lec",                     "stats",                                                                    "Use --stats or --set lhd.stats=true for statistics."},
    {         "pass.lec",
     "allow_oversize",                                                              "The design-size gate was removed: lec and formal verify always attempt the design, and a run that outgrows memory reports "
                                                              "TIMEOUT-memory instead of crashing. Drop the setting."                                    },
    {         "pass.abc",
     "allow_oversize",    "The design-size gate was removed: pass.abc always attempts the design; raise pass.abc.memory_budget_mb for a larger "
    "per-color ceiling, and a run that outgrows memory reports TIMEOUT-memory instead of crashing. Drop the setting."                                    },
    {         "pass.lec",
     "strict",       "formal.strict was removed. Every verdict now carries a modifier: TIMEOUT-budget/-memory exit 0 with a warning (no proof "
       "claimed), REFUTED-cex exits 10, and every other REFUTED-<why> (interface, unsupported, unchecked, vacuous, unexplained) "
       "exits 7; a contradictory assume set or a check with nothing to compare is REFUTED-vacuous. Drop the setting."                                            },
    {        "pass.usyn",
     "recipes",       "pass.usyn runs one native recipe; tune logical_inputs, stack, branches and cut_inputs instead. Drop the setting."                                       },
    {        "pass.usyn",
     "proof_seconds", "pass.usyn no longer proves equivalence; verify the mapped netlist with `lhd lec` as a separate step. Drop the setting."                                 },
    {        "pass.usyn",
     "proof_nodes", "pass.usyn no longer proves equivalence; verify the mapped netlist with `lhd lec` as a separate step. Drop the setting."                                   },
    {        "pass.usyn",           "delay_tolerance",                                     "pass.usyn no longer compares its result against an ABC baseline. Drop the setting."},
    {        "pass.usyn",
     "max_depth",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                         },
    {        "pass.usyn",
     "cuts",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                              },
    {        "pass.usyn",
     "joint_limit",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                       },
    {        "pass.usyn",
     "joint_windows",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                     },
    {        "pass.usyn",
     "image_inputs",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                      },
    {        "pass.usyn",
     "reshape_limit",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                     },
    {        "pass.usyn",
     "encoding_limit",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                    },
    {        "pass.usyn",
     "encoding_code_limit",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                               },
    {        "pass.usyn",
     "encoding_pair_limit",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                               },
    {        "pass.usyn",
     "symbolic_nodes",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                    },
    {        "pass.usyn",
     "cover_limit",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                       },
    {        "pass.usyn",
     "divisor_limit",                                                                                                       "The unate search this bounded was removed; native USYN is bounded by work, endpoint_work, cut_inputs and window_nodes. Drop "
                                                                                                       "the setting."                                     },
    {        "pass.usyn",                     "split",                       "The per-cone split mode was removed; pass.usyn always covers the whole region. Drop the setting."},
    {        "pass.usyn",
     "split_exact",                       "The per-cone split mode was removed; pass.usyn always covers the whole region. Drop the setting."                                   },
    {        "pass.usyn",
     "split_factor",                       "The per-cone split mode was removed; pass.usyn always covers the whole region. Drop the setting."                                  },
    {        "pass.usyn",                 "split_cut",                       "The per-cone split mode was removed; pass.usyn always covers the whole region. Drop the setting."},
    {        "pass.usyn",
     "split_share",                       "The per-cone split mode was removed; pass.usyn always covers the whole region. Drop the setting."                                   },
    {        "pass.usyn",                 "reference",                                                             "The ABC `&if` LUT reference was removed. Drop the setting."},
    {        "pass.usyn",
     "witness_bytes",              "pass.usyn no longer writes a witness archive; verify the mapped netlist with `lhd lec`. Drop the setting."                                 },
};
// synth.<synth_key> options both mappers read as their label <label> (merge_mapper_sets forwards them to `lhd synth`
// and to `lhd pass abc|usyn` alike). The pass.abc.<label> / pass.usyn.<label> spellings are retired: one knob,
// one name, whichever mapper runs. The clock options live under synth.clock.*, the data fanout cap under
// synth.fanout.*; `hint` is the retired pass spelling's message.
struct Synth_mapper_label {
  std::string_view label;      // the mapper's label (pass.abc / pass.usyn)
  std::string_view synth_key;  // its one user spelling, synth.<synth_key>
  std::string_view hint = "use --set synth.<same name>: one spelling shared by `lhd synth` and `lhd pass abc|usyn`";
};
inline constexpr Synth_mapper_label kSynthMapperLabels[] = {
    {"adder", "adder"},
    {"multiplier", "multiplier"},
    {"barrel", "barrel"},
    {"block_size", "block_size"},
    {"specialize", "specialize"},
    {"state_sweep", "state_sweep"},
    {"merge_registers", "merge_registers"},
    {"flat_sweep", "flat_sweep"},
    {"unroll_carry", "unroll_carry"},
    {"drop_init", "drop_init"},
    {"port_bypass", "port_bypass"},
    {"boundary_drive", "boundary_drive"},
    {"boundary_rounds", "boundary_rounds"},
    {"reg_margin", "reg_margin"},
    {"region_opts", "region_opts"},
    {"area_relax", "area_relax"},
    {"boundary", "boundary"},
    {"flatten", "flatten"},
    {"clock_gate", "clock.gate", "use --set synth.clock.gate: one spelling shared by `lhd synth` and `lhd pass abc|usyn`"},
    {"clock_gate_depth", "clock.gate_depth", "use --set synth.clock.gate_depth: one spelling shared by `lhd synth` and `lhd pass abc|usyn`"},
    {"clock_data_input", "clock.data_input", "use --set synth.clock.data_input for both mappers"},
    {"clock_gate_min_bits", "clock.gate_min_bits", "use --set synth.clock.gate_min_bits: one spelling shared by `lhd synth` and `lhd pass abc|usyn`"},
    {"derived_clock", "clock.derived", "use --set synth.clock.derived: one spelling shared by `lhd synth` and `lhd pass abc|usyn`"},
    {"icg_fanout", "clock.icg_fanout", "use --set synth.clock.icg_fanout: one clock fanout cap for either mapper"},
    {"icg_input_min", "clock.icg_input_min", "use --set synth.clock.icg_input_min: one spelling for either mapper"},
    {"max_fanout", "fanout.max", "use --set synth.fanout.max: data fanout cap and fallback for synth.fanout.reset_max"},
    {"fanout_trees", "fanout.trees", "use --set synth.fanout.trees: one spelling shared by `lhd synth` and `lhd pass abc|usyn`"},
    {"fanout_replicate", "fanout.replicate", "use --set synth.fanout.replicate: one spelling shared by `lhd synth` and `lhd pass abc|usyn`"},
};
// The mapper label synth.<synth_key> forwards to, or nullptr.
inline const Synth_mapper_label* synth_mapper_label_of_label(std::string_view label) {
  for (const auto& m : kSynthMapperLabels) {
    if (m.label == label) {
      return &m;
    }
  }
  return nullptr;
}
// Router experiments retired on 2026-12-02. --set refuses each synth.<name> with retired_set_hint.
inline constexpr std::string_view kRetiredRouteOptions[] = {
    "route.pin_swap",
    "route.patch",
    "route.span_um",
    "route.span_gcells",
    "route.span_m1",
    "route.span_m2",
    "route.span_near",
    "route.reserve_m2_exit",
    "route.access_ends",
    "route.access_ripped",
    "route.gcell_margin_fallback",
    "route.joint_access_m2",
    "route.recover_hopeless_cross",
    "route.post_atomic_left",
    "route.recover_atomic_dry",
    "route.long_hweight",
    "route.long_span_um",
    "route.search_eps",
    "route.gcell_bands",
    "route.gcell_band_cost",
    "route.crit_slice_frac",
    "route.crit_slice_bind",
    "route.guide_gate",
    "route.wide_layer_cost",
    "route.wide_via_cost",
    "route.panel_cost",
    "route.panel_min_gcells",
    "route.panel_slack",
    "route.recover_shift_first",
    "route.short_route_anyway",  // B5, 2026-12-02: one flag, synth.place.legroute.continue_on_failure
};
// Placement experiments retired on 2026-12-02. --set refuses each synth.<name> with retired_set_hint.
inline constexpr std::string_view kRetiredPlaceOptions[] = {
    "timing.step_slew",
    "place.repair_electrical.split_fanout",
    "place.hard_pin_pad",
    "place.hard_pin_pad.near",
    "place.hard_pin_pad.near_sites",
    "place.legroute.quadrant_guard",
    "place.legroute.plan.spill",
    "place.legroute.plan.spill_crit",
    "place.legroute.layered",
    "place.legroute.layered_low_hops",
    "place.legroute.layered_via_pitches",
    "place.legroute.layered_escape_share",
    "place.legroute.panel",
    "place.legroute.panel_low_hops",
    "place.legroute.panel_raw",
    "place.legroute.panel_inclusive",
    "place.legroute.cell_metal_charge",
    "place.legroute.sync_route_stack",
    "place.legroute.plan.gate_jumps",
    "place.legroute.plan.gate_mode",
    "place.legroute.plan.gate_alpha",
    "place.legroute.plan.gate_max_ratio",
    "place.legroute.plan.gate_cut_stop",
    "place.legroute.plan.gate_recover",
    "place.io.bus_order",
    "place.legroute.stop_short",  // B5, 2026-12-02: the stop is the default; synth.place.legroute.continue_on_failure
};
// Placement options that set a wall-clock limit (owner rule 2026-12-02): --set refuses each with retired_set_hint.
inline constexpr std::string_view kRetiredPlaceTimeOptions[] = {
    "place.satlegalize.milliseconds",
    "place.preroute.budget_ms",
    "place.preroute.stage_budget_ms",
};
inline std::string_view retired_set_hint(std::string_view method, std::string_view flag) {
  if ((method == "pass.abc" && flag == "threads") || (method == "synth" && flag == "place.threads")) {
    return "use --set lhd.jobs=<N> (0 = the available CPUs): the one concurrency knob for ABC, placement, USYN, formal "
           "and the LLVM build";
  }
  if ((method == "pass.abc" || method == "pass.usyn" || method == "pass.opentimer") && flag == "qor") {
    return "the report path is not an option: qor.json (timing.json) is written under --workdir; use --workdir DIR "
           "or --emit-dir report:DIR to keep it";
  }
  if ((method == "pass.abc" || method == "pass.usyn") && flag == "satopt") {
    return "use --set pass.satopt=true|false (satopt runs in the compile step, default false; unset, lhd synth runs its memory stage ahead of the mapper)";
  }
  if (method == "pass.abc" || method == "pass.usyn") {
    if (const auto* m = synth_mapper_label_of_label(flag)) {
      return m->hint;
    }
    if (flag == "delay") {
      return "use --set synth.delay (ps) or synth.delay_frac: one spelling shared by `lhd synth` and `lhd pass abc|usyn`";
    }
    if (flag == "reset_fanout") {
      return "use synth.fanout.reset_max for synthesis and placement (0 inherits synth.fanout.max)";
    }
    if (flag == "boundary_buffer") {
      return "region inputs are always fanout-treed now (each under its share of synth.fanout.max, a primary input "
             "under the whole cap); drop the setting";
    }
    if (flag == "io_load") {
      return "use --set synth.io_load=<fF>|auto: one primary-output load for pass.abc, pass.usyn and pass.opentimer";
    }
    if (flag == "memory_budget_mb") {
      return "the per-color/per-invocation memory-growth gate was removed: use --set lhd.ram_max_mb=<MiB> (the measured "
             "process ceiling) and lhd.ram_budget_mb (the soft sizing target)";
    }
    if (flag == "time_budget_ms") {
      return "the per-color/per-invocation wall-time limit was removed (no defined recovery when exceeded); drop the setting";
    }
    if (flag == "tune_time_ms") {
      return "the wall-clock tuning cap was retired (load-dependent results): tuning is bounded by synth.tune.attempts "
             "and synth.tune.patience (counts); drop the setting";
    }
    if (method == "pass.usyn" && flag == "adder_block") {
      return "use --set synth.block_size: one spelling shared by `lhd synth` and `lhd pass abc|usyn`";
    }
  }
  if (method == "pass.partition" && flag == "flatten") {
    return "use --set synth.flatten=true|false: one whole-design flatten switch for pass.partition, pass.abc and pass.usyn";
  }
  if (method == "pass.opentimer" && flag == "io_load") {
    return "use --set synth.io_load=<fF>|auto: one primary-output load for pass.abc, pass.usyn and pass.opentimer";
  }
  if ((method == "pass.abc" || method == "pass.usyn") && flag == "memory") {
    return "use --set synth.memory=auto|flops|macro|sram: one storage knob shared by `lhd synth` and `lhd pass abc|usyn` "
           "(flops = the old memory=true, macro = memory=false)";
  }
  if ((method == "pass.abc" || method == "pass.usyn") && flag == "memory_max_bits") {
    return "use --set synth.memory.max_bits=<bits>|auto: one memory size threshold for synth.memory=auto and sram, "
           "shared by `lhd synth` and `lhd pass abc|usyn`";
  }
  if (method == "synth" && flag == "memory.min_bits") {
    return "use --set synth.memory.max_bits=<bits>|auto: one memory size threshold (auto = 2048 under synth.memory=sram)";
  }
  if (method == "synth" && (flag == "place.resize.gp" || flag == "place.resize.gp_margin" || flag == "place.resize.gp_trials")) {
    return "the GP-time buffer repair was removed; buffering and sizing run after placement (synth.place.resize); drop the "
           "setting";
  }
  if ((method == "formal" || method == "pass.lec" || method == "pass.formal")
      && (flag == "min_timeout" || flag == "hard_timeout_mult" || flag == "min_work")) {
    return "formal.work_budget is the one formal budget (deterministic work units); the per-unit floor is fixed and "
           "the wall-clock recovery cap was retired (owner rule 2026-12-02: no verdict may depend on time; "
           "formal.watchdog_s only fails a run that hangs): drop the setting";
  }
  // LEC / formal verification wall-clock budgets retired by the owner rule of 2026-12-02: every decision is a
  // deterministic count; elapsed time is a statistic and one loud watchdog (formal.watchdog_s).
  if (method == "formal" || method == "pass.lec") {
    if (flag == "timeout") {
      return "the wall-clock formal.timeout was retired (verdicts changed with machine load): use --set "
             "formal.work_budget=<work units> (deterministic: 1 unit = 250,000 counted solver steps, ~0.7 s of a "
             "typical sequential LEC on the reference host; the same default 120). formal.watchdog_s=<s> only fails "
             "a run that hangs";
    }
    if (flag == "confirm_timeout") {
      return "use --set formal.lec.confirm_work=<work units> (deterministic, default 30; was seconds)";
    }
    if (flag == "spec_mining_timeout") {
      return "use --set formal.spec_mining_work=<work units> (deterministic, 0 = off; was seconds)";
    }
    if (flag == "pdr_timeout") {
      return "use --set formal.pdr_conflicts=<SAT conflicts per property> (deterministic, default 1,000,000; was 20 "
             "seconds)";
    }
    if (flag == "sec_timeout") {
      return "use --set formal.sec_conflicts=<dsec global conflicts per property> (deterministic, default 150,000; was "
             "3 seconds)";
    }
    if (flag == "abc_budget") {
      return "use --set formal.abc_conflicts=<bmc3 conflicts per SAT call> (deterministic, default 1,000,000; the "
             "ABC pre-pass no longer has a seconds budget)";
    }
  }
  if ((method == "pass.formal" || method == "compile.formal") && flag == "timeout") {
    return "the compile property-checking wall-clock budget was retired (which properties got proven, and the don't-cares "
           "pass.abc saw, depended on machine load): use --set compile.formal.question_budget=<count> (solver "
           "questions, 0 = unbounded)";
  }
  if (method == "synth"
      && (flag.starts_with("place.fp.warpspace") || flag.starts_with("place.macro.warpspace")
          || flag.starts_with("place.legalize.warpspace"))) {
    return "warpspace (density warp of FP centroids, macro pulls and terminal cell targets) was removed; drop the setting";
  }
  if (method == "synth" && flag == "route.time_limit") {
    return "no routed result may depend on time (owner rule 2026-12-02): use --set synth.route.work_limit=<search "
           "expansions> for a deterministic cap (2,000,000 expansions per old CPU second) or synth.route.watchdog_s=<s> "
           "for a livelock guard that fails the run";
  }
  if (method == "synth" && (flag == "place.legroute.stop_short" || flag == "route.short_route_anyway")) {
    return "the flow now stops by default when the global router fails (overflow, "
           "unconnected nets or a gcell over a real capacity, not only a plan short of tracks); "
           "--set synth.place.legroute.continue_on_failure=true routes it anyway (debugging, not the default)";
  }
  if (method == "synth" && std::ranges::find(kRetiredRouteOptions, flag) != std::end(kRetiredRouteOptions)) {
    return "this router experiment failed its keep test and was removed; drop the setting";
  }
  if (method == "synth" && std::ranges::find(kRetiredPlaceOptions, flag) != std::end(kRetiredPlaceOptions)) {
    return "this placement experiment failed its keep test and was removed; drop the setting";
  }
  // Placement wall-clock limits retired by the owner rule of 2026-12-02 (deterministic counters, one loud watchdog).
  if (method == "synth" && std::ranges::find(kRetiredPlaceTimeOptions, flag) != std::end(kRetiredPlaceTimeOptions)) {
    return flag == "place.satlegalize.milliseconds"
               ? "the wall-clock SAT slice was retired (results changed with machine load): each solve is bounded by "
                 "synth.place.satlegalize.conflicts alone (default 10,000: 50 ms at the fastest measured rate); synth.place.watchdog_s only fails a "
                 "run that hangs; drop the setting"
               : "the wall-clock pre-route budgets were retired (results changed with machine load): use "
                 "synth.place.preroute.net_work and synth.place.preroute.stage_work (work steps; 10 ms = 20,000, "
                 "10 s = 20,000,000); synth.place.watchdog_s only fails a run that hangs";
  }
  if (method == "synth" && flag == "tune.time_ms") {
    return "the wall-clock tuning cap was retired (load-dependent results): tuning is bounded by synth.tune.attempts "
           "and synth.tune.patience (counts); drop the setting";
  }
  if (method == "synth" && flag == "place.mesh_variants") {
    return "this option had no effect (the legroute regional mesh retry was removed); drop the setting";
  }
  if (method == "synth") {
    for (const auto& r : kSynthSetRenames) {  // the pre-3g placement partition spellings
      if (r.old_name == flag) {
        return r.hint;
      }
    }
  }
  if (method == "synth" && flag == "memory.sram") {
    return "use --set synth.memory=sram (synth.memory is auto|flops|macro|sram)";
  }
  if (method == "synth" && flag == "opentimer") {
    return "use --set synth.timing=true|false (the engine is synth.timing.engine: fast, or opentimer for debugging)";
  }
  if (method == "synth" && (flag == "place.wire_rc" || flag == "place.tech_rc")) {
    return "use --set synth.wire_rc=<ohm/um,fF/um | RC file | auto>: one wire RC for synthesis timing and placement";
  }
  if (method == "synth" && flag == "place.reset_fanout") {
    return "use synth.fanout.reset_max for synthesis and placement (0 inherits synth.fanout.max)";
  }
  if (method == "synth" && flag == "place.repair.reset") {
    return "this retired control was removed (clock/reset networks are never sized pre-CTS); drop the setting";
  }
  if (method == "synth" && flag == "place.chunk.memory_gb") {
    return "use --set lhd.ram_budget_mb=<MiB>: the one soft RAM target that sizes placement chunks";
  }
  if (method == "sim" && flag == "unknown_zero") {
    return "use --set compile.unknown_zero=true: one switch zero-fills unknown bits at compile time and `?` draws in "
           "the simulator";
  }
  for (int pass = 0; pass < 2; ++pass) {
    for (const auto& option : kRetiredSetOptions) {
      if (option.method == method && option.flag == flag) {
        return option.hint;
      }
    }
    if (method != "pass.usyn") {
      break;
    }
    method = "pass.abc";  // shared mapping labels have the same kernel-owned slots
  }
  return {};
}

inline constexpr Set_pass kSetPasses[] = {
    {     "compile.upass",        "pass.upass",      Set_pass::List::all},
    {     "compile.cprop",      "pass.aegraph",   Set_pass::List::common}, // low_lanes, loop_hoist
    {   "compile.aegraph",      "pass.aegraph", Set_pass::List::specific},
    {  "compile.bitwidth",     "pass.bitwidth",      Set_pass::List::all},
    {     "compile.clock", "pass.enableopt.fills",   Set_pass::List::all},
    {   "compile.bitfuzz",      "pass.bitfuzz",      Set_pass::List::all},
    {    "compile.formal",       "pass.formal", Set_pass::List::specific},
    {       "pass.formal",       "pass.formal",     Set_pass::List::none}, // alias of compile.formal
    {      "compile.cgen", "inou.cgen.verilog",      Set_pass::List::all},
    {     "compile.yosys",   "inou.yosys.tolg",      Set_pass::List::all},
    {     "compile.slang",        "inou.slang",      Set_pass::List::all},
    {   "formal.isabelle",     "pass.isabelle",      Set_pass::List::all},
    {       "formal.lean",         "pass.lean",      Set_pass::List::all},
    {"compile.prp_writer",   "pass.prp_writer",      Set_pass::List::all},
    {        "pass.color",        "pass.color",   Set_pass::List::common},
    {  "pass.color.synth",        "pass.color", Set_pass::List::specific},
    {    "pass.partition",    "pass.partition",      Set_pass::List::all},
    {  "pass.single_edge",  "pass.single_edge",      Set_pass::List::all},
    {          "pass.abc",          "pass.abc",      Set_pass::List::all},
    {       "pass.satopt",       "pass.satopt",      Set_pass::List::all},
    {         "pass.usyn",         "pass.usyn",      Set_pass::List::all},
    {      "pass.liberty",      "pass.liberty",      Set_pass::List::all},
    {    "pass.opentimer",    "pass.opentimer",      Set_pass::List::all},
    {            "formal",          "pass.lec",   Set_pass::List::common},
    {        "formal.lec",          "pass.lec", Set_pass::List::specific},
    {      "pass.semdiff",      "pass.semdiff",      Set_pass::List::all},
    {      "pass.analyze",      "pass.analyze",      Set_pass::List::all},
    {     "pass.lg2lnast",     "pass.lg2lnast",      Set_pass::List::all},
};

struct Ir_inputs {
  std::vector<std::string> ln_dirs;
  std::vector<std::string> lg_dirs;
};

struct Ln_inputs {
  std::vector<std::string> prp_files;
  std::vector<std::string> sv_files;
  std::vector<std::string> ln_dirs;
};

class Stdout_to_log {
public:
  explicit Stdout_to_log(const std::string& log_path);
  Stdout_to_log(const Stdout_to_log&)            = delete;
  Stdout_to_log& operator=(const Stdout_to_log&) = delete;
  ~Stdout_to_log();

private:
  int saved_fd_ = -1;
};

// Scoped wall clock for ONE pipeline phase: appends {name, elapsed ms} to
// res.phase_ms when the scope ends. RAII rather than a start/stop pair because
// the timed regions exit early (a failed build returns, a halting pass throws)
// and a phase that ran must still be reported with the time it burned.
// LHD_PHASE_MEM (debug): one stderr line per phase with the resident memory when it started and
// ended and the highest it reached in between -- `lhd-phase-mem <name> ms=.. start_mb=.. end_mb=..
// peak_mb=..`. The kernel's high-water mark is reset when a phase starts (Linux: clear_refs 5), so
// a phase's peak is its own, not the run's so far; a phase that encloses others keeps the highest
// mark seen while it was open.
namespace phase_mem = livehd::debug::phase_mem;

class Phase_timer {
public:
  Phase_timer(Result& res, std::string_view name)
      : res_(res), name_(name), t0_(std::chrono::steady_clock::now()), cpu0_ms_(process_cpu_ms()), first_row_(res.phase_ms.size()),
        first_cpu_row_(res.phase_cpu_ms.size()) {
    bench_.begin_phase(name_);  // `lhd --bench`: every timed phase is a phase of the trace (a no-op otherwise)
    if (phase_mem::on()) {
      phase_mem::sample_peak();
      phase_mem::reset_high_water();
      start_kb_ = phase_mem::status_kb("VmRSS:");
      peak_kb_  = start_kb_;
      // Only a phase whose memory can be read is tracked: stop() unregisters it only then, and a pointer
      // left behind would dangle once this timer is destroyed (no /proc/self/status, e.g. macOS).
      if (start_kb_ != 0) {
        phase_mem::open_peaks().push_back(&peak_kb_);
      }
    }
  }
  Phase_timer(const Phase_timer&)            = delete;
  Phase_timer& operator=(const Phase_timer&) = delete;
  ~Phase_timer() { stop(); }

  // Record now instead of at scope end, for a phase whose region cannot be a
  // scope of its own (the sim host build: its two branches declare locals the
  // code after them does not use, but wrapping them would reindent the world).
  // Idempotent, so the destructor is still the safety net on an early return.
  //
  // noexcept, and it means it: ~Phase_timer is implicitly noexcept, so an
  // exception escaping here while a pass unwinds calls std::terminate — abort,
  // no error envelope, exactly on the whole-design ABC/LEC runs where
  // install_memory_backstop() makes `new -> bad_alloc` a designed-for path
  // (pass/cost/host_mem.hpp). The vector growth inside emplace_back is the only
  // thing that can throw; losing one timing row beats losing the diagnosis.
  void stop() noexcept {
    if (done_) {
      return;
    }
    done_                                              = true;
    const std::chrono::duration<double, std::milli> dt = std::chrono::steady_clock::now() - t0_;
    bench_.end();
    // A long phase can free gigabytes the allocator would otherwise retain.
    if (dt.count() >= 1000.0) {
      phase_mem::trim(/*default_on=*/true);
    }
    if (start_kb_ != 0) {
      phase_mem::sample_peak();
      std::erase(phase_mem::open_peaks(), &peak_kb_);
      const auto mem = phase_mem::allocator_mb();
      std::fprintf(stderr,
                   "lhd-phase-mem %s ms=%.0f start_mb=%llu end_mb=%llu peak_mb=%llu live_mb=%llu free_mb=%llu\n",
                   name_.c_str(),
                   dt.count(),
                   static_cast<unsigned long long>(start_kb_ / 1024),
                   static_cast<unsigned long long>(phase_mem::status_kb("VmRSS:") / 1024),
                   static_cast<unsigned long long>(peak_kb_ / 1024),
                   mem.live,
                   mem.free);
    }
    const double cpu_ms = process_cpu_ms() - cpu0_ms_;
    try {
      // a step whose end this phase marks gets its manifest (lhd.steps; lhd/flow_steps.hpp)
      if (auto* steps = lhd::steps::current(); steps && !std::uncaught_exceptions()) {
        steps->note_phase(name_, dt.count());
      } else if (steps) {
        steps->note_phase_failed(name_);  // left by an exception: that step failed (not after the --until stop)
      }
    } catch (...) {  // NOLINT(bugprone-empty-catch) — a step record must never abort the run it describes
    }
    try {
      // The trace and step manifest measure the full interval. The result rows are additive: all descendants
      // have already appended their exclusive times, so subtract each row exactly once, even for deeper nesting.
      double own_ms = dt.count();
      double own_cpu_ms = cpu_ms;
      for (size_t i = first_row_; i < res_.phase_ms.size(); ++i) {
        own_ms -= res_.phase_ms[i].second;
      }
      for (size_t i = first_cpu_row_; i < res_.phase_cpu_ms.size(); ++i) {
        own_cpu_ms -= res_.phase_cpu_ms[i].second;
      }
      res_.phase_ms.emplace_back(std::move(name_), std::max(0.0, own_ms));
      res_.phase_cpu_ms.emplace_back(res_.phase_ms.size() - 1, std::max(0.0, own_cpu_ms));
    } catch (...) {  // NOLINT(bugprone-empty-catch) — see above: dropping the row is the fix
    }
  }

  // CPU of the whole process (every thread) so far, milliseconds; 0 when the clock cannot be read.
  static double process_cpu_ms() noexcept {
    timespec ts{};
    if (::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
      return 0;
    }
    return double(ts.tv_sec) * 1e3 + double(ts.tv_nsec) * 1e-6;
  }

private:
  Result&                               res_;
  std::string                           name_;
  std::chrono::steady_clock::time_point t0_;
  double                                cpu0_ms_  = 0;  // process CPU when the phase started
  size_t                                first_row_;
  size_t                                first_cpu_row_;
  bool                                  done_     = false;
  uint64_t                              start_kb_ = 0;  // LHD_PHASE_MEM: resident memory when the phase started
  uint64_t                              peak_kb_  = 0;
  livehd::bench::Scope                  bench_;
};

std::string       join_csv(const std::vector<std::string>& values);
void              ensure_dir(const std::string& path);
void              check_inputs_exist(const std::vector<std::string>& files);
void              check_ir_body_magic(std::string_view dir, std::string_view subdir_prefix, uint32_t magic, std::string_view kind);
void              check_lg_input_dir(std::string_view dir);
const Typed_path* find_slot(const std::vector<Typed_path>& slots, std::string_view kind);
bool              wants_dump(const Options& opts, std::string_view what);
void              screen_dump_lnasts(const std::vector<std::shared_ptr<Lnast>>& units, std::string_view stage);
void              screen_dump_graphs(const Eprp_var& var, std::string_view stage);
std::string&      workdir(Options& opts);
std::string       next_log_path(Options& opts, std::string_view method);
void              mirror_log_to_stderr(const std::string& log_path);
std::string       map_diag_category(std::string_view category);
void              setup_diag(const Options& opts, std::string_view step);
std::string       step_desc(std::string_view method, const Eprp_var::Eprp_dict& labels);
void              run_step(std::string_view method, Eprp_var& var, const Eprp_var::Eprp_dict& labels, Options& opts, Result& res);
// Fluid flop cells (graph/fflop.hpp) -> their fflop.v decomposition, once per graph.
void              expand_fflop_cells(Eprp_var& var);
// pass.satopt over `var` with the caller's labels plus the --set pass.satopt.*
// options, the workdir proof cache and the report harvest (res.satopt_json).
// `forced` labels are applied after the user's pass.satopt.* sets (a step that must run one stage).
void              run_satopt_step(Eprp_var& var, Eprp_var::Eprp_dict labels, Options& opts, Result& res, const Eprp_var::Eprp_dict& forced = {});
std::string       synth_invocation_context(const Options& opts, const Result& res, const Eprp_var::Eprp_dict& labels);
// Park "which step, which log" where the SIGSEGV handler can read it without
// allocating (see install_crash_reporter). Empty strings clear the slot.
void              set_crash_context(std::string_view step, std::string_view log);
std::string_view  set_pass_method(std::string_view set_name);
bool              is_kernel_label(std::string_view flag);
void              merge_sets(const Options& opts, std::string_view pass_name, Eprp_var::Eprp_dict& labels);
// Merge mapper options using kMappers. Native USYN has its own vocabulary and
// does not inherit ABC synthesis recipes. Both CLI entry points use this seam.
void              merge_mapper_sets(const Options& opts, std::string_view method, Eprp_var::Eprp_dict& labels);
// synth.io_load as the io_load label every reader shares (pass.abc, pass.usyn, pass.opentimer): an explicit fF value,
// else auto = 16 input capacitances of `liberty`'s smallest NOT (a 4xFO4 load), else "-1" (each pass's fallback).
std::string       resolve_io_load(const Options& opts, const std::string& liberty);
// synth.flatten as the flatten label of pass.partition/abc/usyn: "true" (one region for the whole design) or "auto"
// (a color graph is always flat: re-inline exactly where the coloring spans modules or is one color).
std::string       flatten_label(const Options& opts);
bool              mapper_maps_cells(const Options& opts, std::string_view method);
// merge_sets for pass.color: its generic options (`pass.color.*`) and the synth
// coloring's own (`pass.color.synth.*`) both feed the one pass.color method.
void              merge_color_sets(const Options& opts, Eprp_var::Eprp_dict& labels);
void              check_known_set_passes(const Options& opts);
// The `synth.*` command namespace, readable from any command: `synth.liberty`
// is THE one Liberty spelling (`lhd synth`, `lhd pass abc`, `lhd pass
// opentimer` all resolve through resolve_liberty), so no two Liberty readers
// in one flow can end up on different files.
std::string       synth_set(const Options& opts, std::string_view flag, std::string_view def);
// synth.memory.max_bits resolved: auto = 1024, or 2048 under synth.memory=sram; 0 = no threshold.
uint64_t          memory_max_bits(const Options& opts);
// synth.memory as the mappers apply it: `auto` with placement becomes `sram_fit` (see lhd_kernel_common.cpp).
std::string       effective_memory_mode(const Options& opts);
// A comma-separated synth.liberty is read like repeated OpenROAD read_liberty calls and resolves to ONE merged
// library per inferred corner (pass/liberty/liberty_merge.hpp): resolve_liberty is the setup corner (the slowest:
// mapping, sizing and setup timing), resolve_liberty_hold the fastest when the list holds several corners (else
// empty), resolve_macro_liberty the synth.macro_liberty list plus the files of the list kept apart for their units,
// and liberty_option_files the files the user named (the declared inputs).
std::string       resolve_liberty(const Options& opts);
std::string              resolve_liberty_hold(const Options& opts);
std::string              resolve_macro_liberty(const Options& opts);
std::vector<std::string> liberty_option_files(const Options& opts);
// The file every reader of the Liberty `path` is handed. A library of gigabytes is nearly all tables of the signoff
// models (CCS, LVF, noise) that no reader here takes anything from: it is read once, in a stream, into a slim copy
// without them (pass/liberty/liberty_slim.hpp), kept with the merged libraries and named by the library's path, size
// and time of last write, so a later run finds it without opening the library. Any other file, and a library whose
// copy cannot be made, is `path` itself. resolve_liberty already returns the slim copy when available.
std::string       slim_liberty(const Options& opts, const std::string& path);
std::optional<double>              sdc_min_clock_period_ps(const std::string& sdc_path, const std::string& liberty_path);
// The SDC time and load units: the Liberty's first `time_unit` (ps when
// absent, as sdc_min_clock_period_ps reads it) and `capacitive_load_unit`
// (fF when absent).
livehd::placement::late::Sdc_units liberty_sdc_units(const std::string& liberty_path);
// The SDC's clocks: one entry per create_clock or create_generated_clock, in
// order, as the constraint reader of the timers (pass/timing/sdc.hpp) reads the
// file alone: variables, expressions and lists are evaluated. `port` is
// resolved when the clock is on one port; a clock on a pin, on several sources
// or without one (virtual) has port_resolved false. Period and waveform are in
// SDC time units; the waveform is set when the file gives one.
struct Sdc_clock {
  std::string                          name, port;
  bool                                 port_resolved = false;
  std::optional<double>                period;
  std::optional<std::array<double, 2>> waveform;  // rise, fall
};
std::vector<Sdc_clock>   sdc_clocks(const std::string& sdc_path);
// The SDC's one clock: exactly one clock, on one resolved port; nullopt
// otherwise.
std::optional<Sdc_clock> sdc_single_clock(const std::string& sdc_path);
// The provisional domino profile (pass.usyn.physical=domino_provisional, see
// pass/domplace): whether the merged pass.usyn labels request it, and its
// INTERNAL labels -- the comma-joined LEFs, positional row-access metadata, and, when
// pass.usyn.domino_clock is unset, the port of the SDC's one clock.
bool                     domino_profile(const Eprp_var::Eprp_dict& usyn_labels);
void                     domino_profile_labels(const Options& opts, const std::string& lefs, Eprp_var::Eprp_dict& labels);
bool                     lnastfmt_enabled(const Options& opts);
// `compile.verify_frozen`: freeze every legalized def and re-check it after the
// emits (pass/legalize). A full structural digest per graph twice, so on by
// default only in debug builds (same policy as lnast_fmt).
bool                     verify_frozen_enabled(const Options& opts);
bool                     compile_unroll_requested(const Options& opts);  // compile.unroll (default false)
std::optional<bool>      satopt_setting(const Options& opts);            // the explicit pass.satopt, if any
// Options for materializing a --lib model library (lg: -> cgen Verilog): no
// --lib recursion, no top selection (a cell library holds many unrelated
// tops), and satopt pinned off -- an explicit pass.satopt=true targets the
// elaborated design, never the model library.
Options                  library_model_opts(const Options& opts);
// satopt in the compile graph pipeline: explicit setting, otherwise disabled.
bool                     satopt_during_compile(const Options& opts);
bool                     compile_cache_enabled(const Options& opts);
void                     apply_log_settings(const Options& opts);
void                     apply_lhd_settings(Options& opts);
std::vector<std::pair<std::string, std::string>> compile_graph_passes(const Options& opts);
// Per step of `passes` (compile_graph_passes): true when a pass.bitwidth step
// precedes it. pass.aegraph gets the INTERNAL after_bitwidth label exactly there,
// so its low-lane narrowing stays off once bitwidth has run.
inline std::vector<bool>                         follows_bitwidth(const std::vector<std::pair<std::string, std::string>>& passes) {
  std::vector<bool> after;
  bool              seen = false;
  for (const auto& [set_name, method] : passes) {
    after.push_back(seen);
    seen = seen || method == "pass.bitwidth";
  }
  return after;
}
// `compile.aegraph.cost` (synth|sim|auto, default auto: sim under `lhd sim`, synth elsewhere) resolved to the profile pass.aegraph
// runs: `auto` is `sim` under `lhd sim` and `synth` everywhere else; an explicit synth|sim overrides it.
std::string resolve_aegraph_cost(const Options& opts);
// The engine identity the compile-cache descriptor names ("aegraph:both:cost=sim"): the resolved extraction
// cost profile. The spelling is the one the default had when several engines existed, so caches stay valid.
std::string cprop_engine_descriptor(const Options& opts);

void save_ln_dir(Options& opts, Result& res, const std::vector<std::shared_ptr<Lnast>>& units, const std::string& dir);
std::vector<std::shared_ptr<Lnast>> load_ln_dir(const std::string& dir);
void                                emit_ln_outputs(const std::vector<std::shared_ptr<Lnast>>& units, Options& opts, Result& res);
void                     emit_lnast_dump_outputs(const std::vector<std::shared_ptr<Lnast>>& units, Options& opts, Result& res);
std::vector<Eprp_var::Emitted_file> cgen_into(Options& opts, Result& res, Eprp_var& var, const std::string& output_dir,
                                             bool default_srcmap = false, std::string_view top = {});
void                     emit_verilog_outputs(Options& opts, Result& res, Eprp_var& var);
void                     write_manifest(const std::string& dir, std::string_view kind,
                                        const std::vector<std::pair<std::string, uint64_t>>& units);
void                     write_emitted_manifest(const std::string& dir, std::string_view kind,
                                                 const std::vector<Eprp_var::Emitted_file>& files);
std::string              find_header_in_runfiles(std::string_view header);
void                     emit_isabelle_outputs(Options& opts, Result& res, Eprp_var& var);
void                     emit_lean_outputs(Options& opts, Result& res, Eprp_var& var);
void                     emit_pyrope_outputs(Options& opts, Result& res, Eprp_var& var);
void                     emit_pyrope_single_file(Options& opts, Result& res, Eprp_var& var);
std::vector<std::string> harvest_source_files(Result& res, const std::vector<std::shared_ptr<Lnast>>& units,
                                              std::vector<std::string> closure);
void                     write_depfile(const Options& opts, Result& res);
void                     write_unused_inputs(const Options& opts, Result& res, const std::vector<std::string>& closure);

void                                validate_emits(const Options& opts);
void                                validate_dumps(const Options& opts);
std::vector<std::shared_ptr<Lnast>> filter_top(const std::vector<std::shared_ptr<Lnast>>& units, const std::string& top);

// Entity tail of a full internal module name ("file.entity" -> "entity").
std::string_view top_entity_of(std::string_view name);

// Visit the selected subtree once, leaves first. Callers supply sorted child lists.
std::vector<std::string> postorder_sub_hierarchy(const absl::flat_hash_map<std::string, std::vector<std::string>>& children,
                                                 const std::string&                                                top);

// Resolve a user --top/--ref-top/--impl-top against the full internal names
// (`file.entity`) in `names`. An exact match wins (returned as-is, silently).
// Otherwise the entity fallback (lec's long-standing rule), with a diag
// warning naming the substitution: match on the entity tail of BOTH sides, so
// a bare `--top XXX` resolves to the unique `file.XXX` (commonly Pyrope's
// self-named `XXX.XXX`) and a dotted `--top a.XXX` can pair with a
// regenerated `plain.XXX` (the v2prp LEC case). Accepted only when exactly
// one name matches. Returns "" when nothing (or more than one name) matches;
// the caller keeps its own not-found handling. `diag_pass` is the warning's
// origin identity (e.g. "pass.lec").
// Resolve `want` against internal `file.entity` unit names: exact match first,
// then the unique entity-tail match. Returns "" when zero or more than one
// candidate matches. An EMPTY `diag_pass` resolves QUIETLY (no
// `top-entity-fallback` warning) -- for internal probes that are not selecting
// the top on the user's behalf.
std::string resolve_top_name(const std::vector<std::string>& names, std::string_view want, std::string_view diag_pass);

// The shared "pick the top module on a side" ladder (lec / formal verify /
// pass semdiff): explicit per-side top, else --top (resolved via
// resolve_top_name), else the sole module. `side` is "ref"/"impl", or "" for
// a single-sided command (changes the error phrasing); `cmd` prefixes the
// error messages ("lec", "formal verify", "pass semdiff").
std::shared_ptr<hhds::Graph>        pick_top_graph(const Eprp_var& v, const std::string& side_top, const std::string& shared_top,
                                                   std::string_view side, std::string_view cmd, std::string_view diag_pass);
Ir_inputs                           gather_ir_inputs(const Options& opts, std::string_view command);
std::string                         json_escape_min(std::string_view value);
Ln_inputs                           classify_ln_inputs(const std::vector<std::string>& tokens, std::string_view command);
std::vector<std::shared_ptr<Lnast>> ln_tool_units(Options& opts, Result& res, const Ln_inputs& inputs);
std::vector<std::shared_ptr<Lnast>> sorted_by_name(std::vector<std::shared_ptr<Lnast>> units);
void print_line_diff(std::string& out, const std::vector<std::string>& a, const std::vector<std::string>& b, size_t context = 2);
void tool_cat_ln(Options& opts, Result& res, const std::vector<std::string>& tokens);
void tool_diff_ln(Options& opts, Result& res, const std::vector<std::string>& tokens);
// The lg: INPUT libraries a compile absorbed into its working library: the
// dirs, the dir each absorbed module body came from (module, dir), and every
// module the input dirs declare (their library.txt), held or not before.
struct Lg_absorbed {
  std::vector<std::string>                         dirs;
  std::vector<std::pair<std::string, std::string>> origins;
  std::vector<std::string>                         modules;
};
// `absorbed` feeds tolg's stale-instance hint; null when none was absorbed.
void lower_lnasts(Options& opts, Result& res, Eprp_var& var, const std::string& lib_path, bool need_graphs,
                  const Lg_absorbed* absorbed = nullptr);
// transitively pull in imported sibling .prp sources from each
// importing file's own directory (fixpoint; importer-dir-relative only), so a
// single-file load needs no dependency list. `seed_files` are the already-parsed
// on-disk sources (they seed unit->dir); `n_imports` is the index of the first
// source unit in var.lnasts (earlier entries are pre-loaded ln: imports).
// Shared by compile AND the lec/verify side loaders (a Pyrope side never needs
// a pre-compile to lg: just to resolve its imports).
void parse_pyrope_sources(Eprp_var& var, Result& res, const std::vector<std::string>& seeds);
void graph_pipeline_and_emits(Options& opts, Result& res, Eprp_var& var, const std::string& lib_path, bool already_final = false);
Eprp_var compile_sources(Options& opts, Result& res, const Ir_inputs& inputs, bool need_design = false,
                         const std::function<bool()>& reuse_duts = {});
void compile_command(Options& opts, Result& res);
void scan_command(Options& opts, Result& res);

std::string                shell_quote(const std::string& value);
std::string                locate_lgcheck();
std::string                locate_lgcheck_yosys();
std::string                materialize_verilog(Options& opts, Result& res, const std::string& kind, const std::string& path,
                                               std::string_view side);
void                       sim_command(Options& opts, Result& res);
// manifest.json named entries (see lhd_kernel_common.cpp) and the recorded
// invocation a generated directory replays.
void                       manifest_put(const std::string& dir, std::string_view key, std::string_view json_value);
std::optional<std::string> manifest_get(const std::string& dir, std::string_view key);
void record_invocation(const Options& opts, std::string_view command, const std::string& workdir, const std::string& dir);
void load_side_graphs(Options& opts, Result& res, const std::string& kind, const std::string& path, std::string_view side,
                      Eprp_var& var);
void lec_command(Options& opts, Result& res);
void formal_command(Options& opts, Result& res);
void semdiff_command(Options& opts, Result& res);
void load_lg_into_var(const std::string& library_path, Eprp_var& var);
// Apply the nested-color moves recorded by pass.partition (pass/partition/nest_regions.hpp) to the in-memory library
// at `library_path`; call it on a run's final netlist, after any region cache has been saved.
std::vector<livehd::partition::Region_entry> apply_region_nesting(const std::string& library_path);
// <workdir>/synth/color_index.json: every region (color) of the run with its group path, parent region and source
// files, plus a content hash per file; a rerun reports how many colors depend only on unchanged sources.
void write_color_index(const std::vector<livehd::partition::Region_entry>& regions, const std::string& path);
void pass_command(Options& opts, Result& res);
// Stamp labels["top"] with --top resolved once against the graphs in `var`
// (full internal `file.entity` name; an unresolvable name passes through).
void set_top_label(const Options& opts, const Eprp_var& var, Eprp_var::Eprp_dict& labels, std::string_view diag_pass);
// Slurp a pass's "qor" sidecar label into the envelope's "qor" member.
void embed_qor_sidecar(const Eprp_var::Eprp_dict& labels, Result& res);
// Fill res.abc_incr from the technology-map report in res.qor_json (a bare technology-map
// or the `abc` member of a synth report); no-op when there is none.
void harvest_abc_incremental(Result& res);
// pass.opentimer's STA reuse counters, from the `sta` qor object (its own
// report, or the `sta` member of a fused synth envelope) into res.sta_incr.
void harvest_sta_incremental(Result& res, std::string_view sta_json);
// Parse signed and list-valued macro-anchor settings without losing the -1 sentinel
// or accepting a numeric prefix of a malformed value.
int  parse_macro_anchor_dead_space_refreshes(std::string_view text);
std::vector<double> parse_macro_anchor_milestones(std::string_view text);
// `lhd synth`: compile -> pass.color reduce -> pass.color synth -> pass.abc ->
// pass.opentimer over
// ONE in-memory design (lhd_kernel_synth.cpp).
void                route_command(Options& opts, Result& res);
void                synth_command(Options& opts, Result& res);
void                tool_command(Options& opts, Result& res);

}  // namespace lhd
