// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "area_fit.hpp"
#include "boundary_pins.hpp"
#include "busorder.hpp"
#include "cell_jump.hpp"
#include "core/metadata.hpp"
#include "core/physical_rc.hpp"
#include "core/timing_feedback.hpp"
#include "core/timing_whatif.hpp"
#include "custom_cells.hpp"
#include "dreamplace/native/floorplan.hpp"
#include "dreamplace/native/macro/topology.hpp"
#include "dreamplace/native/placement.hpp"
#include "fp_repetition.hpp"
#include "hhds/graph.hpp"
#include "inou/lefdef/physical.hpp"
#include "inou/lefdef/row_access.hpp"
#include "legroute.hpp"
#include "macro_anchor.hpp"
#include "macro_dead_space.hpp"
#include "macro_state.hpp"
#include "multirow.hpp"
#include "multirow_eco.hpp"
#include "pass/place/gui/gui_policy.hpp"
#include "pass/place/pcrs/pcrs.hpp"
#include "placement_session.hpp"
#include "power_grid.hpp"
#include "prects_networks.hpp"
#include "preroute_design.hpp"
#include "rc_cache.hpp"
#include "satlegalize.hpp"
#include "terminal_legalize.hpp"

namespace livehd::placement {
namespace timeclosure {
struct Gp_timing_settings;
}
namespace detail {
struct Resize_library;
// Install the measured signal-IO prefix without importing generated supply
// terminals into the placer. Logical net names belong to the graph view.
void install_handoff_io(DreamPlace::native::Design&, std::vector<physical::Terminal>& signal_pins, size_t terminal_begin,
                        const std::vector<physical::Terminal>& measured_pins);
}
namespace buffering {
struct Checkpoint_settings;
}
inline constexpr double max_net_weight = 100;  // physical net weight ceiling shared by option checks and the placement database
// Timing net weights: slack below this fraction of the clock period starts to raise a net's weight.
inline constexpr double default_timing_margin = 0.2;
struct Technology;
struct Chunk_predictor;
struct Growth_budget;
struct Result;
struct Hint_scope;
enum class Placement_stage { floorplan, macro, final };
struct Placement_restart : std::exception {
  physical::Floorplan seed;
  Placement_stage     stage;
  Placement_restart(physical::Floorplan frame, Placement_stage s) : seed(std::move(frame)), stage(s) {}
  const char* what() const noexcept override { return "placement restarted after whole-color resynthesis"; }
};
// legroute with allow_increase_area: the selected plan round still has routing overflow on a generated core, or the
// terminal legalizer does not fit; placement runs again with this utilization and density (a larger core)
struct Placement_area_restart : std::exception {
  double   utilization, density;  // the new utilization and GP target density
  unsigned mesh_variant = 0;      // the region mesh to place with next (0: the given one; see Options::mesh_variant)
  bool     routing      = false;  // legroute's leftover overflow asked for it (counts against legroute_area_restarts)
  Placement_area_restart(double u, double d, unsigned v = 0) : utilization(u), density(d), mesh_variant(v) {}
  const char* what() const noexcept override { return "placement restarted with a larger core for routability"; }
};
using Timing_feedback = livehd::timing::Feedback;
using Evaluate        = std::function<Timing_feedback(const Result&)>;
// Synchronous ranking borrows only the electrical snapshot and its topology's
// control classification. Pin-location maps and DEF connectivity are not timing
// inputs; detailed evaluation continues to receive the complete Result.
struct Ranking_view {
  const std::shared_ptr<hhds::Graph>&          graph;
  const std::shared_ptr<physical::Parasitics>& parasitics;
  const Prects_networks&                       controls;
};
using Rank = std::function<Timing_feedback(const Ranking_view&)>;
}  // namespace livehd::placement
namespace livehd::timing::fast {
struct Wire_trees;
}
namespace livehd::placement {
// The same ranking from numeric wire trees: `parasitics` is a skeleton (one net per tree, only its driver label), not an RC
// snapshot, and the ranking refers to it. Used instead of Rank where the wire is never needed as strings.
struct Trees_view {
  const std::shared_ptr<hhds::Graph>&          graph;
  const timing::fast::Wire_trees&              trees;
  const std::shared_ptr<physical::Parasitics>& skeleton;
  const Prects_networks&                       controls;
};
using Rank_trees = std::function<Timing_feedback(const Trees_view&)>;
struct Stage_route {
  std::string                     model = "inherit";
  DreamPlace::native::RoutePolicy policy;
};
// Read-only diagnostic sample. Both routing measurements use the same pins;
// opaque_* uses full physical macro bodies even during memory growth.
struct Gp_observation {
  int                           iteration   = 0;
  double                        macro_scale = 1, hpwl_um = 0;
  double                        density_overflow = 0;
  double                        route_overflow = 0, opaque_route_overflow = 0;
  double                        route_peak = 0, opaque_route_peak = 0;
  int                           unroutable_nets = 0, opaque_unroutable_nets = 0;
  int                           blocked_pins = 0, opaque_blocked_pins = 0;
  std::optional<Rc_reuse_stats> rc_reuse;
  bool                          rc_reuse_verified = false;
};
inline constexpr double kPrerouteSetupFo4 = 1.5;
// Pre-route work allowances (work steps; see work_budget.hpp), calibrated from the retired wall-clock defaults
// (10 ms per net, 10 s per stage) at the measured step rate of the reference run (docs/placer.html, pre-routing).
inline constexpr uint64_t kPrerouteNetWork = 20000, kPrerouteStageWork = 20000000;
struct Preroute_settings {
  bool        enabled         = false;
  // -1 = auto: setup = kPrerouteSetupFo4 FO4 of the Liberty's smallest NOT; hold = two HOLD_BUF delays;
  // nominal slew = the HOLD_BUF's output slew into one copy of itself
  double      setup_margin_ps = -1, hold_margin_ps = -1, nominal_slew_ps = -1;
  double      capacity_fraction = .30;
  std::string hold_buffer       = "auto";
  // Work steps (deterministic; each search/timing check spends one) per net and for the whole stage; they replace the
  // retired wall-clock place.preroute.budget_ms / stage_budget_ms (kPrerouteNetWork / kPrerouteStageWork).
  uint64_t    net_work = kPrerouteNetWork, stage_work = kPrerouteStageWork;
  int         bins = 64;
  int         max_rows = 0, max_sites = 0;  // Zero leaves original-net pin spans unlimited.
};
namespace gui {
int serve_frozen_owner(int socket, int parent, uint64_t native_identity = 0);
class Session;  // pass/place/gui/gui_session.hpp (2i-interact)
}
using Clock_driver_pins = std::set<std::pair<Name, Name>>;
struct Options {
  // Interactive session (lhd synth --gui): live frames, stage gates, pins. Null: batch.
  std::shared_ptr<gui::Session>                         gui;
  std::shared_ptr<const std::vector<physical::Net>>     unresolved_def_nets;
  struct Repair_trials {
    unsigned limit = 0, used = 0;
    bool     started = false;
  };
  bool capture_exploration_end = false;
  bool gui_post_cts = false;
  std::string resynth_capture;
  bool resynth_mffc = false;  // native mapped cones use fanout-free interiors
  std::shared_ptr<Repair_trials> repair_trials;  // shared by copies of a bounded experimental repair
  bool trial_available() const { return !repair_trials || !repair_trials->started || repair_trials->used < repair_trials->limit; }
  bool take_repair_trial() const {
    if (!trial_available()) {
      return false;
    }
    if (repair_trials && repair_trials->started) {
      ++repair_trials->used;
    }
    return true;
  }
  std::shared_ptr<Mutation_policy> runtime_policy;
  Mutation_policy                  mutation_policy() const { return runtime_policy ? *runtime_policy : Mutation_policy{}; }
  std::shared_ptr<const metadata::Bundle>               metadata;
  // Parsed only from positional user inputs. Internal state emitted between stages is not a new constraint.
  std::shared_ptr<const std::vector<Macro_pose>>        fixed_macro_poses;
  std::shared_ptr<const std::vector<Hint_scope>>        metadata_scopes;             // Before timing seed flattens hierarchy.
  std::shared_ptr<const std::string>                      accepted_chunk_plan;  // validated FP -> detail/repair handoff
  bool                                                  metadata_finalized = false;  // Internal macro-to-final handoff.
  std::shared_ptr<Growth_budget>                        growth_budget;
  double                                                growth_fraction = 0.05;  // synth.place.growth
  double                                                growth_sizing_share = 0.3;  // synth.place.growth.sizing_share
  double                                                growth_electrical = 0.3;   // synth.place.growth.electrical
  // synth.place.repair.iterations: after the first sizing + buffering pass, re-place with the timing weights of the result
  // (new buffers are timed nets, so their rank weight puts them near their loads) and repair again, up to this many times,
  // keeping an iteration only while it improves timing. 0: one pass.
  unsigned                                              repair_iterations = 3;
  unsigned                                              eval_budget     = 6;     // synth.place.eval_budget
  std::optional<double>                                 density_weight_seed;
  // Shared by copies used for checkpoints, rounds and repair. A new Options
  // starts a new snapshot; changing the input paths creates a new snapshot.
  mutable std::shared_ptr<const Technology>             technology_cache;
  mutable std::shared_ptr<const detail::Resize_library> resize_library_cache;
  const Technology&                                     technology() const;

  // Experimental native fixed-footprint checkpoint binding; absent preserves
  // the existing flow. Requires the native per-pin timing dependency API.
  std::shared_ptr<const timeclosure::Gp_timing_settings> native_gp_timing;
  // Experimental joint native checkpoint, absent by default. Requires native
  // timing and fillers; refreshes source/LR state after all timing gates pass.
  std::shared_ptr<const buffering::Checkpoint_settings>  native_gp_buffering;

  Preroute_settings                                         preroute;
  std::shared_ptr<const Pg_profile>                         tuned_pg;
  std::vector<Pg_channel>                                   pg_channels;  // Opt-in patches; reference grid by default.
  std::optional<double>                                     pg_channel_max_ir_drop_v;
  bool                                                      pg_tolerate_macro_pin_overlap = false;
  // Internal host handoff, collected only for a completed final placement.
  bool                                                      retain_preroute_design = false;
  // Internal fused-flow lifetime: intermediate consumers use Result::parasitics.
  // Standalone placement and final publication retain the persisted annotation.
  bool                                                      persist_parasitics     = true;
  // A geometry-only caller can proceed without an unavailable wire model.
  bool                                                      allow_missing_wire_rc = false;
  // Diagnostic-only, synchronous observation; never supplies optimizer feedback.
  std::function<void(const Result&, const Gp_observation&)> gp_observer;
  int                                                       gp_observer_interval  = 0;
  bool                                                      gp_observer_rc_reuse  = false;
  bool                                                      gp_observer_rc_verify = false;
  // Internal staged-flow freeze: restore user pin constraints before persistence.
  std::map<std::string, physical::Status>                   stage_pin_status;
  std::function<bool(Placement_stage, const Result&)>       after_stage;
  std::shared_ptr<const physical::Floorplan>                restart_seed;
  Placement_stage                                           completed_stage = Placement_stage::final;
  std::vector<std::string>                                  lefs;
  std::string                                               floorplan, output_dir, cache_dir;
  // `floorplan` is the frame this run generated itself, written out so that an incremental trial (a resize, a repair
  // batch, the two-row ECO) re-places inside it. Such a re-entry keeps the density controls its reference placement
  // was legalized with; a frame the run did not size (die, core, an imported floorplan) resolves them from what it holds.
  bool                                                      own_frame = false;
  // TSV (instance, x, y DBU): initial positions of movable cells (a forked region starts from its parent's placement)
  std::string                                               seed_file;
  std::string                                               liberty, tech_rc_file, tracks_file;
  std::array<std::string, 2>                                tie_masters;  // explicit platform tie-low and tie-high masters
  std::string                                               macro_mode = "none";
  // macro.anchor: moving legalized-target soft anchors inside macro GP (macro_anchor.hpp); off by default.
  Macro_anchor_options                  macro_anchor;
  DreamPlace::native::MagnetOptions macro_magnet;
  // Color-level floorplan. The centroid experiments use fp_place. lhd's placement_options() sets it for
  // synth.place.fp=auto|true|chunks; direct callers that force fp off (fp_place = fp_auto = false) keep the legacy path.
  bool                              fp_chunks = false;
  bool                              explicit_chunk_gate = false;  // Even on a trivial one-chunk floorplan.
  std::shared_ptr<const Chunk_predictor> chunk_predictor;
  bool chunk_require_fit=false;
  bool chunk_repeated_scopes = false;
  bool chunk_pack_scopes = false;
  std::string                                               chunk_route_layers;
  bool                                                      io_spread = false;
  // Automatic IO pins pay the detour around hard macros between the pin and its net (pin_adjust.hpp pin_detour), so a
  // pin does not sit in the edge stretch a macro shadows. synth.place.io.macro_detour.
  bool                                                      io_macro_detour    = true;
  unsigned                                                  chunk_shape_rank = 0;
  double                                                    chunk_area_weight = 0;
  int                                                       chunk_target       = 0;
  bool                              chunk_connectivity = true;
  std::string                       chunk_manifest, chunk_only;  // nonempty manifest: export the accepted home jobs before whole-chip placement
  bool                              chunk_seed_detail = true;
  // synth.place.chunk.seed_cache: off, exact or translate (see Chunk_seed_store); the directory is set by the driver.
  std::string                       chunk_seed_cache = "off", chunk_seed_dir;
  uint64_t                          chunk_memory_bytes = uint64_t{8192} << 20;  // lhd.ram_budget_mb
  bool                              fp_place = false, fp_snap_enabled = true;
  // synth.place.fp=auto (the default): when fp_place is false, place() sets it
  // from detect_fp_repetition on the source netlist (fp_repetition.hpp) and
  // reports it as qor.json "fp_auto". fp_place=true forces the floorplan stage;
  // a forced off needs fp_place = fp_auto = false.
  bool                                  fp_auto = true;
  Fp_rep_options                        fp_auto_options;
  bool                              fp_colors           = false;  // eligible color leaves; never independently centroid-snapped
  std::string                       fp_color_source     = "synthesis";
  bool                              analyze_colors_only = false;  // diagnostic: no GP/LG/STA or cache
  double                            fp_color_maximum    = 30000;  // memory-first logic area in equivalent cells
  double                            fp_color_minimum    = -1;     // inherit fp_minimum; physical member area only
  bool                              preserve_imported_io = false;
  bool                              fp_pin_adjust       = true;
  int                               fp_pin_interval     = 50;
  double                            fp_pin_step = .01, fp_pin_improvement = .001;  // perimeter fraction, relative gain
  bool                              macro_pin_adjust   = true;
  int                               macro_pin_interval = 50;
  double                            macro_pin_step = .01, macro_pin_improvement = .001;
  int                               fp_iterations = 1500, fp_min_copies = 4, fp_min_macros = 2;
  int                               fp_timing_interval      = 50;
  double                            fp_timing_movement      = 0;  // RMS bin movement; 0 keeps fixed cadence
  bool                              fp_timing_after_density = false;
  // Rank-based criticality weights over every timed non-clock net: worst slack max_weight, median 1, best min_weight.
  double                            timing_max_weight = 2, timing_min_weight = .5, timing_smoothing = .5;
  // Net weights from slack / clock period: a net with at least this fraction of its period as slack weighs 1
  // (0: the legacy slack-rank weights); the rise below the margin is raised to timing_exponent.
  double                            timing_margin = default_timing_margin, timing_exponent = 1;
  // synth.timing.*: the shared critical-target selector replaces the margin weights when it is on.
  bool                              shared_timing_targets = false;
  double                            timing_window_percent = 10, timing_max_cell_percent = 10;
  double                            timing_spread_weight        = 0;  // [0,1] protection from extra routing/local spreading
  int                               macro_timing_interval       = 50;
  int                               final_timing_start          = 200;      // GP warm-up before placement STA
  std::string                       final_timing_schedule       = "fixed";  // fixed | late (4x, 2x, 1x cadence)
  // GP overflow at which the net weights are refreshed from new placement RC, each once per GP stage, descending: the
  // first comes a few iterations in, while the cells still spread; with the seed and the final sample a run refreshes
  // its weights 3 to 6 times (user, 2026-11-29).
  std::vector<double>               timing_milestones           = {.5, .3, .2, .1};
  // Opt-in fresh timing displacement protection, bounded to 100x.
  double                            legalize_timing_strength    = 0;
  double                            legalize_timing_threshold   = 0;
  unsigned                          legalize_timing_corrections = 0;
  // Internal lifecycle state: optimization trials need legal snapshots before
  // the mandatory final legalization. Never exposed as a user option.
  bool                              optimization_pending        = false;
  // Internal short timing refinement: use fine wirelength smoothing instead
  // of restarting the coarse global-placement objective at the seeded pose.
  bool                              warm_refinement             = false;
  bool                              handoff_taps                = false;   // profile fixed taps before terminal legalization
  std::string                       pg                          = "none";  // opt-in native power-grid profile
  Region_options                    region;  // detail-final region mesh shared by busorder/boundarypins/pinalign
  Boundary_pin_options              boundarypins;
  Cell_jump_options                 cell_jump;                            // diagnostic: extend a supplied distance-one seed
  bool                              vanished_memory             = false;  // final-GP centered memory growth and local-pressure ramp
  double                            vanished_memory_local_floor = 0;
  double                            vanished_memory_initial_scale     = .6;
  int                               vanished_memory_growth_iterations = 25;
  int                               vanished_memory_start             = 70;
  DreamPlace::native::GpSearch      gp_search;               // opt-in final-GP A/B trials
  DreamPlace::native::MacroTransparency macro_transparency;  // diagnostic final-GP barrier schedule
  Terminal_legalize_options             terminal_legalize_options;
  bool                                  legalize_library_multirow = false;
  // synth.place.legroute: the routability step at the end of placement (todo/livehd/2r-route.html). On the
  // converged global placement the plan rounds route the placement on a tile grid, widen the cells of congested
  // nets and resume global placement; the best measured round is kept and the regular terminal legalizer
  // legalizes it. What the router could not fit is reported (legroute_plan_selection.json, qor.json), not fatal.
  bool                                  legroute = false;
  Legroute_options                      legroute_options;
  struct Legroute_plan {
    std::string route_model    = "legacy";  // coarse: actual local H/V pressure replaces whole-tree inflation in recovery
    unsigned    route_interval = 50, route_net_pops = 2000;
    unsigned    local_tiles = 0;  // bounded hotspot movement radius; 0 keeps whole-placement movement during a local recovery slice
    unsigned    rounds = 2, iterations = 100, net_pops = 100000;
    unsigned    min_iterations = 0, timing_interval = 0;  // recovery: at least 50 steps; timing provider defaults to 5-step refresh
    double      max_inflate        = 1.5;
    double      max_degradation_ps = -1;  // estimated data-pin slack versus first candidate; -1 disables
    // inflate = "tile": OpenROAD's routability loop (gpl routeBase): every movable cell whose centre is in a tile of
    // congestion c >= tile_min_congestion (the worse of the tile's H and V use) grows by min((c / min)^tile_exponent,
    // tile_max_ratio), accumulating over rounds, within tile_budget of the movable area (a 1 / tile_budget_parts share
    // per round); rounds go on until the route fits, tile_patience rounds gain less than 0.5%, the budget is spent or
    // tile_rounds is reached, and the best round is kept. "pressure": the cells of the nets under pressure (default).
    std::string inflate             = "tile";  // Sky130 sha3 656 -> 459, liteeth 175 -> 120 unrouted against pressure (2026-11-29)
    double      tile_min_congestion = .95, tile_exponent = 2, tile_max_ratio = 3, tile_budget = .90;
    unsigned    tile_budget_parts   = 18, tile_patience = 5, tile_rounds = 30;
    // HPWL in the acceptance of a round (3p-pnrflow I-a), tile loop: accept_hpwl > 0 rejects a round whose HPWL is
    // over accept_hpwl times the best HPWL measured so far unless its residual fell by at least the same share, and
    // stops the loop (the best measured round stays). 0: off. tile_cell_max > 0 caps a cell's accumulated tile
    // inflation ratio (cells otherwise grow by up to tile_max_ratio per round, compounding: NVDLA p x410, two area
    // retries, HPWL 1.18M vs 0.77M at 16). 16 (3p-pnrflow p4c, 2026-12-02): bit-identical on the ten designs at the
    // default seed; binds on some Sky130 seeds within noise. 0: no cap. Either way a widened cell stays within half
    // the core width (hard feasibility, place.cpp).
    double      accept_hpwl = 1.03, tile_cell_max = 16;
    // With Legroute_options::local_soft: once the route fits, up to local_rounds more rounds spread the gcells over a
    // local limit (bounded local spreading; best with accept_hpwl). 0: the loop stops when the route fits.
    unsigned    local_rounds = 4;
    // accept_hpwl_fits: the HPWL test applies only once a round fits (residual 0); rounds that clear a residual are
    // judged by the residual alone (Sky130 sha3: the test stopped growth that was clearing track overflow)
    bool        accept_hpwl_fits = true;
    // local_select: with Legroute_options::local_soft, the rounds are still ranked (selection, accept_hpwl, patience)
    // by the full residual, per-gcell terms included; local_soft then only decides when the loop may stop
    bool        local_select     = true;
  } legroute_plan;
  // Runtime owner shared across final-cell placement/refinement/finalization.
  // Not serialized or hashed: it is state of this execution, not configuration.
  std::shared_ptr<Placement_session> placement_session;
  bool                               placement_area_resume  = false;  // runtime-only retry of a generated core
  bool                               placement_macro_replan = false;  // trusted fresh macro frame after an area retry, runtime-only
  int                                fp_timing_max_updates  = 10;
  bool                               fp_resize              = false;
  // Resolved by the driver: enabled with resize unless explicitly disabled.

  // synth.place.resize.engine: "new" = path-based sizing/buffering on the
  // incremental what-if timer (resize_engine.hpp); "legacy" = batch sweeps.
  std::string              resize_engine  = "legacy";
  // synth.place.resize.pick: "fastest" (the lowest-delay cell) or "cover" (the smallest cell covering the slack deficit).
  std::string              resize_pick    = "cover";
  bool                     resize_design_rules = false;  // synth.place.resize.design_rules: the design-rule pass before timing repair
  // The electrical cleanup before the final global route (todo/livehd/3p-pnrflow.html, 0.5), all opt-in:
  // synth.place.repair_electrical.any_wns runs it with setup failing too; .sizing adds the design-rule sizing and
  // design-rule tree sweeps (max transition / capacitance / fanout, electrical allowance) to it.
  bool                     repair_electrical_any_wns = false;
  bool                     repair_electrical_sizing  = false;
  // synth.place.repair_electrical.fanout_limit (0: off): before anything else in the electrical cleanup, every signal
  // net with more sinks than this (port-driven ones included) is split into buffers on Steiner clusters of at most
  // repair_fanout_cluster sinks, under the electrical allowance, and kept whatever the setup estimate: the placement
  // timer sees a port as an ideal driver and misses the far sinks' slew of a long unbuffered wide net.
  unsigned                 repair_fanout_limit       = 0;
  unsigned                 repair_fanout_cluster     = 32;
  double                   repair_split_wire_um      = 0;  // split a longer estimated tree if its sinks exceed one cluster
  bool                     resize_vt_swap = false;  // allow same-footprint swaps across Liberty files (multi-VT)
  std::vector<std::string> resize_dont_use;         // glob patterns never chosen as a new master
  // What-if handle of the timer behind fp_evaluate/evaluate (required by engine=new).
  livehd::timing::Whatif*  whatif       = nullptr;
  // synth.place.reset_fanout: the pre-placement reset buffer tree of every mapper
  // (reset_tree.hpp): a reset net with more loads is dealt through buffers of at
  // most this many loads (0: off). `reset_pins`, by LEF macro, adds reset pins the
  // Liberty does not describe: the domino storage resets (RST) of 2d-domplace U22.
  unsigned                 reset_fanout = 0;
  // synth.place.pcrs: rebuild every reset distribution as a balanced pipelined tree (pass.pcrs) with
  // `reset_fanout` loads per driver, and treat the reset as data. Off: the pre-pcrs buffer tree and the
  // reset exclusion. The domino storage resets (`reset_pins`) always use the legacy tree.
  bool                     pcrs = true;
  // The flop levels of every reset domain, shared by all placement calls of one flow: a timing round that
  // finds a reset path on the worst path deepens its domain here, and the next build keeps the decision.
  // Null: each call keeps the depth already in the graph and starts new domains by the default.
  std::shared_ptr<pcrs::Depth_state> pcrs_depth;
  std::map<std::string, std::vector<std::string>> reset_pins;
  // synth.place.domino_rail_fanout: the same pre-placement fanout tree for nets
  // on domino data rails, which the per-region mapping never buffers (0: off).
  unsigned                                        domino_rail_fanout = 0;
  std::map<std::string, std::vector<std::string>> domino_rail_pins;
  std::string                                     control_ports;  // override optional roots; recognized resets stay excluded
  // Synthesis buffer cleanup keeps a buffer tree whole when its root net reaches more final loads than this (0: no cap).
  unsigned                                        buffer_cleanup_max_fanout = 256;
  // With buffer cleanup: a clock-gating AND whose input is another clock-gating AND's output takes that gate's inputs
  // instead (AND(AND(clk, q0), q1) -> AND3(clk, q0, q1)), so every gated domain is one gate below its root clock and
  // a downstream CTS balances the cascaded domains (synth.place.clock_gate_flatten).
  bool                                            flatten_clock_gates = true;
  // Virtual buffer trees (synth.place.virtual_buffers): buffer cleanup records each synthesis fanout tree it bypasses
  // as one virtual node -- the root driver, its final loads and the mapper's fanout cap -- instead of capping wide
  // trees, and expand_virtual_buffers() rebuilds it from sink positions once global placement has converged.
  // Keyed by the root driver's physical pin label ("cell:pin", or a port name).
  struct Virtual_buffer {
    std::string master;       // the buffer cell the mapper used at the tree root (the expansion's seed drive)
    unsigned    loads   = 0;  // final loads behind the tree
    unsigned    buffers = 0;  // synthesis buffers the tree had
  };
  bool wl_resynth = true;
  // synth.place.color_resynth: whole-color resynthesis inside the final phase (resynthesize_colors in repair.hpp).
  bool     color_resynth                = false;
  double   color_resynth_trigger        = 0.05;   // of the clock period
  unsigned color_resynth_max_cells      = 20000;  // replaceable cells of one color occurrence; 0: no limit
  // Terminal legalization reports cells that do not fit a fixed core before it gives up its padding.
  bool     terminal_unfit_keeps_padding = false;
  // synth.route: the router owns the final cell sites (todo/livehd/3p-pnrflow.html). The final solve keeps the wished
  // positions: no terminal legalization, no tile spread, and the placement it returns is not legal.
  bool     route_handoff = false;
  // Optimization on wished positions (stages 2 and 3 of the same plan): global placement, sizing, buffering and the
  // resynthesis steps keep the positions global placement wished for, with no legalization between them, and the
  // final solve legalizes once, to deliver the placed DEF. route_handoff implies it and leaves that one
  // legalization to the router.
  bool     wished = false;
  // synth.place.wished_spread_new_only: on wished positions, the spread of an edit's pile (spread_wished_edits) moves only
  // the cells the edit added, not a cell of the previous placement that it lists as changed with its master unchanged (a
  // buffer tree's driver flop): spreading those moved Sky130 sha3 flops 200 to 350 um away from their D-pin driver.
  bool     wished_spread_new_only = false;
  bool     clock_tree             = false;
  // A retained clock sink (one that must see its gate's edge on the existing source) farther than this from the source
  // joins the tree as an ordinary sink; 0 keeps every retained sink on the source.
  double   clock_retained_reach_um = 0;
  // Pull (inverse microns, the unit of a centroid's strength) of the generated centroid around each clock leaf group; zero forms none.
  double   clock_leaf_pull        = 0;
  // Late leaf-pull grouping rules (pass/place/clock_attract.hpp), with clock_leaf_pull > 0: a member farther than reach (um)
  // from its group's median centre is left out of the pull; a group of fewer than min flops merges into the nearest group
  // of its gating domain; no group exceeds max flops. Zero turns a rule off.
  double   clock_leaf_pull_reach_um = 0;
  size_t   clock_leaf_pull_min      = 0;
  size_t   clock_leaf_pull_max      = 0;
  // Early gate pull (inverse microns): from the start of final cell GP, one generated centroid per clock gate (an ICG, or a
  // discrete gate with its latch) and the flops it clocks, grouped from the netlist. A gate with more than gate_pull_max
  // flops forms none (0: no bound). Zero forms none.
  double   clock_gate_pull          = 0;
  size_t   clock_gate_pull_max      = 0;
  double   clock_hold_area_um2    = 0;
  // synth.place.pcrs.hold_batch: with clock_hold_area_um2 > 0, repair hold in a few timed rounds of delay chains (one
  // timing per round) in front of failing endpoints or on a net that feeds only failing endpoints, instead of one timing
  // per clock-buffer insertion. clock_hold_target_ps (synth.place.pcrs.hold_target_ps): the hold slack the batch aims
  // for, also kept as setup headroom at every repaired endpoint.
  bool     clock_hold_batch     = false;
  double   clock_hold_target_ps = 0;
  // synth.place.pcrs.hold_area_frac / hold_max_cells: with clock_hold_area_um2 > 0, also cap the hold buffers at this
  // fraction of the placed standard-cell area and at this many cells (0: no cap, the absolute budget alone).
  double   clock_hold_area_frac = 0;
  unsigned clock_hold_max_cells = 0;
  // synth.place.pcrs.reset_follow_sinks: a reset-pipeline flop (pass.pcrs __pcrs_rstf) gets its own clock leaves, delayed
  // to the earliest clock arrival of the flops its Q reaches, kept when timing improves; those pins are exempt from
  // clock_skew_period_fraction. false: they are ordinary sinks of their clock net.
  bool     clock_reset_follow_sinks = false;
  bool     clock_source_upsize = true;  // the strongest buffer for a plain-buffer source of a large gated subtree
  bool     clock_source_buffer = true;  // a buffer beside a weak existing source when it drives the root wire faster
  // A clock source (port or driving cell) farther than this from its tree's root (um) drives a new root buffer, placed on
  // the closest free legal site to the source, and repeaters carry the trunk to the old root. 0: off.
  // synth.place.pcrs.source_root_um.
  double   clock_source_root_um = 0;
  bool     clock_tree_nets     = true;  // the nets of an installed clock tree keep their placement edges
  // synth.place.pcrs.trunk_replant: with the route handoff, the trunk buffers of an installed clock tree go back to their
  // planned positions (shifted by the mean move of their loads) after final legalization's GP rounds.
  bool     clock_trunk_replant          = false;
  // synth.place.pcrs.trunk_fanout: most children of a native clock stage above the leaves (0: the leaf fanout).
  size_t   clock_trunk_fanout           = 0;
  bool     clock_enable_with_gate = true;
  bool     clock_compact_gate_forks     = true;  // synth.place.pcrs.compact_gate_forks
  bool     clock_score_half_cycle = false;
  bool     clock_time_inverted_capture = false;
  bool     clock_windows          = false;  // pad leaves only as far as their setup/hold windows need (Clock_schedule::windows)  // score clock trials without the endpoints an inverted clock branch reaches  // a discrete gate's enable storage is balanced with the gate's clock pin
  // Most balance padding per arm, ps. -2 (auto): clock_skew_period_fraction of the shortest clock period; -1: no limit.
  double   clock_pad_limit_ps  = -1;
  unsigned clock_leaf_drive_steps = 0, clock_skew_rounds = 0, clock_gate_merge_trials = 0, clock_gate_leaf_trials = 0,
           clock_gate_clone_trials = 0, clock_gate_raise_trials = 0;
  bool                                             clock_source_fork        = false;
  bool                                             clock_balance            = false;
  bool clock_balance_unverified = false;  // keep the balanced tree when no check can score it
  // synth.place.pcrs.balance_bounds: 0 all (arrival offset, hold margin, hold TNS), 1 hold (no arrival offset bound),
  // 2 setup (setup alone decides a timed balanced tree). Clock_schedule::balance_bounds.
  uint8_t clock_balance_bounds = 0;
  bool                                             clock_split_scheduled_leaves = false;  // Initial tree for a balanced manual schedule.
  bool                                             clock_incremental_trials = true;
  std::map<std::string, std::pair<std::optional<double>, double>> clock_arrival_targets{};  // insertion override and wanted arrival, ps
  unsigned                                         clock_leaf_fanout    = 24;
  double                                           clock_leaf_radius_um = 0;
  double                                           clock_max_slew_ps    = 0;  // transition target of planned clock stages; 0: library limit
  // Routing layers whose RC (averaged by direction) replaces the platform's clock wire RC: "auto", "M6-M7", "M4,M6" or
  // empty for the platform value. Read only with the native clock tree on; see technology_net_wire_rc.
  std::string                    clock_layers            = "auto";
  // Faster drivers for the stages above the leaves, as many as help (the stage is few cells and every sink below it
  // shares its delay). 0 keeps the smallest legal driver there.
  unsigned                       clock_trunk_drive_steps = std::numeric_limits<unsigned>::max();
  [[nodiscard]] std::string_view clock_rc_layers() const {
    return clock_tree ? std::string_view(clock_layers) : std::string_view{};
  }
  std::array<double, 2>                    clock_leaf_rc_scale{1, 1}, clock_trunk_rc_scale{1, 1};  // resistance, capacitance
  double                                   clock_skew_period_fraction = 0.05;
  std::optional<double>                    clock_skew_hold_margin_ps;
  std::map<std::string, unsigned>          clock_leaf_schedule;
  std::map<std::string, double>            clock_leaf_delays_ps;
  std::map<std::string, double>            clock_activity;  // Fraction of source cycles active on each physical clock net.
  // Physical driver pins survive net renaming during final legalization, including unbuffered clock outputs.
  std::shared_ptr<const Clock_driver_pins> clock_net_drivers;
  [[nodiscard]] bool has_physical_clock_tree() const { return clock_net_drivers && !clock_net_drivers->empty(); }
  bool                                                         virtual_buffers       = true;
  unsigned                                                     virtual_buffer_fanout = 16;  // synth.max_fanout
  // loads above which a recorded tree is realized whatever its driver can carry (routability); 0: drive limits only
  unsigned                                                     virtual_buffer_route_fanout = 0;
  std::shared_ptr<const std::map<std::string, Virtual_buffer>> virtual_buffer_trees;
  Evaluate                                        fp_evaluate;
  // Optional lightweight path ranking for placement weights. Detailed timing
  // remains available through fp_evaluate for resizing and resynthesis.
  Rank                                            chunk_timing;  // Detailed boundary timing at packet export.
  Rank                                            gp_rank;
  Rank_trees                                      gp_rank_trees;  // when set, GP timing checkpoints rank from numeric trees
  std::shared_ptr<timing::Whatif*>                gui_journal;    // owned by the private detailed evaluator
  Rank                                            gui_evaluate;   // explicit full timing at published coordinates
  Rank                                            gui_rank;  // 2i-interact: read-only timing refresh for the panel
  double                                          fp_minimum = 3000, fp_attraction = .25, fp_repulsion = 5, fp_anchor = .25;
  bool                                            fp_distance_attraction = true;
  bool                                            fp_anchor_macros_only = false;  // frozen targets; retain all-member normalization
  double                                          fp_attraction_outside = 4;      // additional stiffness beyond the centroid circle
  double                                          fp_align_weight = 0, fp_align_sigma = .25;
  int                                             fp_align_start = 100, fp_align_full = 500;
  double                                          fp_parent_weight = 0, fp_parent_outside = 4;
  DreamPlace::native::FloorplanOptions            fp_snap;
  DreamPlace::native::macro::Parameters           macro_parameters;
  std::shared_ptr<const DreamPlace::native::macro::Topology> macro_topology;
  // In-process ECO reference; independent of persistent-cache admission.
  std::shared_ptr<const physical::Floorplan>                 previous;
  std::vector<std::string>                                   changed_cells;
  bool                                                       freeze_eco_exterior = false;
  // A windowed edit of an accepted placement (window_edit in repair.hpp): box in DBU. With freeze_eco_exterior the
  // local re-placement stays in the box; buffer repair does not touch instances whose center is outside it.
  struct Edit_window {
    double   xl = 0, yl = 0, xh = 0, yh = 0;
    unsigned iterations = 200;  // local global-placement iterations
  };
  std::optional<Edit_window>                                 edit_window;
  // Two-row CORE cells (pass/domplace provisional domino masters) are anchored
  // before terminal legalization (multirow.hpp). With a convention, a master
  // with a template starts only where each local row lands on a row of its
  // access class; without one, only LEF SYMMETRY filters starts.
  std::optional<physical::Row_access_convention>             row_access;
  std::map<std::string, Multirow_template>                   multirow_templates;  // by LEF macro
  // Internal, no lhd option: with a previous frame and legalize_cells, edited
  // two-row cells take the two-row ECO (multirow_eco.hpp) within these bounds
  // instead of the refusal; nearest-whitespace legalization then re-places the
  // single-row cells they displaced, and any failure throws Multirow_failure.
  std::optional<Multirow_eco_bounds>                         multirow_eco;
  // Internal: set by the kernel for a netlist with two-row (domino) cells. The
  // optimization trials (resize, buffer repair, cone resynthesis) copy it into
  // `multirow_eco`, so their edited-cell re-placement takes the two-row ECO
  // around the unedited two-row cells instead of refusing them.
  std::optional<Multirow_eco_bounds>                         optimization_multirow_eco;
  // Internal: this call is the dedicated region-refinement step (refine_regions). While optimization is
  // pending only this call runs bus ordering / boundary pins / pin alignment, so they run once, on the
  // timing-driven result, instead of in every first-placement, timing-round and resize-trial call.
  bool                                                       region_refine = false;
  // Internal: this call is the dedicated SAT-legalization step (sat_align_placed), run after resize/repair and
  // immediately before final legalization. While optimization is pending only this call runs the SAT pass.
  bool                                                       region_sat    = false;
  // Internal: same-interface variants of custom sequential macros (the domino
  // masters) that domino sizing may swap; part of the environment key.
  std::shared_ptr<const Custom_catalog>                      custom_cells;
  // Opt-in incident-net wirelength cost during nearest-whitespace ECO legalization (0..100).
  double                                                     eco_connectivity_weight = 0;
  // Diagnostic only: exact edited-cell names whose successful ECO seeds/sites are recorded in qor.eco.trace.
  std::vector<std::string>                                   eco_trace_cells;
  std::map<std::string, double>                              net_weights;
  double                                                     utilization = 0.30, aspect = 1, density = 0.5;
  // a generated core (no die, core or floorplan given) may grow when routability needs it (legroute): placement
  // restarts at a lower utilization (Placement_area_restart)
  bool                                                       allow_increase_area = true;
  unsigned                                 area_restarts  = 12;   // placements at a lower utilization before stopping
  // core growths legroute's leftover overflow may ask for; once used up the best plan round continues (with its
  // overflow reported) to the terminal legalizer, as on a fixed core
  unsigned                                 legroute_area_restarts      = 1;
  unsigned                                 legroute_area_restarts_used = 0;  // runtime: growths already taken (driver)
  // The plan is short of tracks (3p-pnrflow B5): in both directions the selected round overflows on at least
  // legroute_short_edges of the direction's gcell edges and its routed demand over capacity (whole grid) is at least
  // legroute_short_demand, or a tenth of the nets has no route. Always measured and reported (legroute_plan_selection.json, qor
  // legroute.short); a report only.
  // When the global router fails (legroute_failure, B5: after the bounded rounds and the core growths, overflow,
  // unconnected nets or a gcell over a real capacity) the flow stops before the detailed route (lhd error class
  // unroutable). legroute_continue_on_failure (synth.place.legroute.continue_on_failure): route it anyway, to see what
  // happens (debugging, not the default). Placement itself always finishes and writes its DEF and the gate report.
  bool                                     legroute_continue_on_failure = false;
  // Which route the stop judges (synth.place.legroute.verdict): true ("real") one extra plan at real capacity
  // (real_capacity_options) on the selected round's frame decides; the comfort plan that steered the rounds is still
  // reported (and still drives the rounds and core growth). false ("comfort"): the steering plan itself decides.
  bool                                     legroute_verdict_real        = true;
  // The final local repair (synth.place.legroute.repair, repair_moves, repair_reach): when the verdict plan fails only on
  // gcells over a real pin or cell-density capacity (no overflow, every net connected, no hard-pin gcell over), up to
  // legroute_repair_passes times the plan's proposal (Legroute_options::repair_moves cells, each within repair_reach
  // gcells) is applied to the selected round and the verdict plan measured again. 0 passes: no repair.
  unsigned                                 legroute_repair_passes = 3, legroute_repair_moves = 20000, legroute_repair_reach = 8;
  // The verdict plan's final rescue (synth.place.legroute.rescue_pops; Legroute_options::rescue_pops): the nets whose
  // maze ran out of plan.net_pops are searched once more with this many pops. 0: none.
  size_t                                   legroute_rescue_pops  = 1600000;
  double                                   legroute_short_demand = 0.85, legroute_short_edges = 0.05;
  double                                   area_step      = .92;  // the utilization factor per push-back step
  // The utilization of the first attempt (0: utilization). A push-back below it grows the padded macros' share of a
  // generated core by the same ratio: that share is not divided by the density, so without it a core whose padded
  // macros fit by area but not by shape never grows however low the utilization goes.
  double                                   requested_utilization       = 0;
  // place.utilization=0: the driver bisects the utilization; placement never retries in place, every failure goes
  // back to the driver as a failed point
  bool                                     area_search    = false;
  // place.area=auto: an imported (fixed) core places in the smallest region that still routes (area_fit.hpp)
  Area_fit_options                                           area_fit;
  // the region mesh to place with (1: regions a quarter larger, 2: a fifth smaller); the driver scales
  // region.max_cells by it
  unsigned                                 mesh_variant   = 0;
  // no frame given by the user (die, core, floorplan): set by lhd and by the outermost place(); nested calls inherit it
  bool                                     generated_core = false;
  // Fixed generated frame in microns, {xl, yl, xh, yh}; empty means derive it from utilization/aspect.
  // `core` is snapped inward to the site/row grid; with only one of the two given the other equals it.
  // An imported `floorplan` (also what the staged macro/cell passes feed themselves) wins over both.
  std::vector<double>                      die, core;
  // Generated frames only: microns between the core rows and the die edge on every side (ORFS CORE_MARGIN), rounded
  // up to whole sites/rows. -1 (auto) is ORFS's default 1 um. The native power grid always gets at least one site/row.
  double                                   core_margin = -1;
  double                                   stop_overflow = .1, initial_density_weight = .01;
  // synth.place.gp_seed: the native GP's random seed (fillers, local-density jitter); 1000 is DREAMPlace's own default.
  uint32_t                                 seed = 1000;
  unsigned                                 quadratic_seed_rounds = 0;
  // synth.place.quadratic_seed_macro: where the seed runs on a design with a macro stage. cells (today): before the
  // first main GP (the macro stage; macros anchor); macros: there with the movable macros in the relaxation; final:
  // only before the final cell GP, from the macro-stage pose; both: cells, then again in the final cell stage.
  std::string                                                quadratic_seed_macro   = "cells";
  // synth.place.quadratic_seed_clock: cohesion weight of the small masked clock/reset nets in the seed (0: ignored).
  double                                                     quadratic_seed_clock   = 0;
  // Internal: set on the staged final cell pass when quadratic_seed_macro asks for a final-stage seed.
  bool                                                       quadratic_seed_handoff = false;
  // -1 resolves to ten placement-row heights; nonnegative values are explicit microns per side.
  double                                   halo_x = -1, halo_y = -1;
  // Unset preserves the macro halo for cells. Applied only after the macro frame is fixed.
  std::optional<std::pair<double, double>> cell_halo;
  // macro.channel: minimum clear spacing between two macro bodies, {x, y} microns rounded up to the manufacturing
  // grid only. Unset (auto) derives it from the technology: the largest minimum metal spacing of the routing layers
  // the macros obstruct, at least one manufacturing grid. Two macros keep max(channel, 2 * halo) per axis.
  std::optional<std::pair<double, double>> macro_channel;
  // macro.pdn: power-grid awareness of macro spacing, from the technology profile's PDN strategy (the `pg` profile
  // when one is named, else the LEF-detected one; none: no effect). "gap": the channel per axis is at least the
  // strategy's any-phase requirement (power_grid_rules.hpp), buildable wherever the macros land; "auto": gap,
  // degrading to align and then off when macro legalization fails or the core cannot hold the channel (legality
  // then requires only the metal channel; QoR macro_pdn.attempts records the ladder); "align":
  // at least the aligned requirement plus a tenth of the feed strap pitch, and movable macro edges snap onto the
  // strap lattice when the frame admits it (else the routing-track alignment alone, counted in QoR); "off": the
  // previous behaviour (metal-spacing channel only).
  std::string                              macro_pdn = "auto";
  // macro.pdn_origin: strap grid origin {x, y} microns for the lattice; unset: the row core's lower-left corner
  // (where pdngen and the native generator start the core grid).
  std::optional<std::pair<double, double>> macro_pdn_origin;
  // macro.edge_snap: after native macro legalization, slide a movable macro toward its nearest core edge when the
  // clear sliver between it and that edge (or an edge-anchored macro) is at most {x, y} microns. Unset (`off`)
  // disables it (the default); a negative axis is `auto`: one tenth of the core extent on that axis (OpenROAD mpl's
  // notch threshold).
  std::optional<std::pair<double, double>> macro_edge_snap;
  bool macro_slivers = true;  // close macro slivers narrower than their clearance (macro_edge.hpp Edge_snap_limits::slivers)
  // macro.row_strip: with a technology profile whose handoff cuts rows around macros (Tech_profile::tap_row_halo),
  // the macro-to-macro spacing on both axes is at least 2 x that row halo plus this usable strip, so every
  // channel the downstream row cut leaves can hold the clock and repair buffers inserted after placement (a macro
  // keeps half the channel to the core edge, so half the strip remains there). Negative: auto (2 placement halos);
  // 0: off. Degrades to the plain spacing when the macros cannot fit.
  double macro_row_strip = -1;
  // macro.dead_space: unset (off, the default) changes nothing. Set: QoR
  // reports the dead-space metric of the final macro frame (`macro_dead_space`), and with `collapse` the native macro
  // flow runs the collapse pass after the edge snap and before routing-track alignment. See macro_dead_space.hpp and
  // README "Macro dead space".
  std::optional<Dead_space_options>        macro_dead_space;
  // macro.refine_rounds / refine_iterations: after the native macro-stage GP and its macro legalization (with edge
  // snap and dead-space collapse), resume GP for `macro_refine_iterations` steps from the legalized pose with the
  // macros movable again, then legalize (snap, collapse, track alignment) again; `macro_refine_rounds` times.
  // Zero rounds (the default) changes nothing.
  unsigned                                 macro_refine_rounds     = 0;
  unsigned                                 macro_refine_iterations = 30;
  bool                       cell_stage = false;  // internal explicit final/placed context; never inferred from an ECO frame
  bool                       scale_macro_density       = true;
  bool                       dynamic_bins              = false;
  bool                       auto_bins                 = false;  // grid.density_mode=auto (see place.cpp)
  bool                       macro_fill_cell_space     = false;  // complement of cell-density target
  double                     macro_filler_fraction     = 0;      // macro GP only; physical macro dimensions
  bool                       virtual_fillers           = true;
  int                        virtual_filler_max_count  = 0;
  double                     virtual_filler_fraction   = 1;
  double                     virtual_filler_cell_scale = 2, virtual_filler_bin_fraction = .25;
  int                        bin_max = 512, local_density_bins = 512;
  int                        route_bins    = 0;  // grid.route: 0 inherits the configured density count (also in dynamic mode)
  int                        legalize_bins = 0;  // legalize.bin.grid: 0 uses the routing grid
  double                     local_density_weight = 0, local_density_range = 4, local_density_jitter = .01;
  // Reach of the local (short-range) spreading in average movable cell sides; > 0 replaces local_density_range,
  // which is in local-grid pitches and so scales with the die, not with the technology's cells.
  double                     local_density_reach  = 1.5;
  // Pairwise short-range cell repulsion in GP (DREAMPlace cell_repulsion_*): weight relative to the ordinary force,
  // reach in multiples of the summed cell radii, first global step. Weight 0: off.
  // weight 1.5 (tried 2026-11-30 for denser-looking Sky130 cells) cut pre-legal overlap by a third but left more nets
  // unrouted: Sky130 sha3 186 against 130, liteeth 94 against 55, same binary
  double                     cell_repulsion_weight = 1, cell_repulsion_reach = 1.5;
  int                        cell_repulsion_start  = 100;
  double                     local_density_target      = -1;  // -1 inherits the global density target
  double                     macro_cell_density_weight = 0;   // standard-cell pressure on macros during macro GP only
  double                     macro_cell_density_reach  = 2;   // screening length / largest physical SRAM side
  double                     macro_density_pull_weight = 0, macro_density_pull_range = 4;
  bool                       automatic_bins = false, exact_macro_density = true, adaptive_density = true, routability = true;
  std::string                route_model = "rsmt";
  Stage_route                fp_route, macro_route, final_route;
  int                        route_degree = 40, route_accuracy = 3;
  // standard-cell pins per um^2 the routability estimate allows per bin (track_capacity.hpp lef_pin_capacity_um2);
  // -1 auto (from the LEF pitches), 0 leaves standard-cell pins out
  double                     route_pin_capacity = -1;
  // FastRoute layer adjustment the routability estimate shares with OpenROAD: RUDY capacity is (1 - this) of the LEF
  // tracks, as `set_global_routing_layer_adjustment` reduces FastRoute's (ORFS asap7: 0.25)
  double                     route_layer_adjustment = .25;
  bool                       tile_spread        = true;  // share routing-tile whitespace after cell legalization (tile_spread.hpp)
  bool                       routability_charge_compensation = true;
  bool                       routability_fixed_charge_level  = true;   // fixed bodies at >= the free core's charge level
  int                        runaway_plateau_samples         = 0;      // GP plateau stop (dp::Options); 0 off
  double                     routability_macro_weight = 1, routability_macro_range = 2;  // direct channel pressure; range in bins
  double                     macro_overlap_weight = 50, macro_jitter = .01;
  double                     macro_align_weight = 25, macro_align_sigma = .25, macro_align_overlap_boost = 0;
  int                        macro_align_start = 100, macro_align_full = 500;
  bool                       macro_align_nearest = false, macro_snap = true;
  bool                       macro_align_global = true;         // same master across colors; refresh strip pairs each GP iteration
  std::string                macro_snap_mode    = "alignment";  // alignment | symmetry
  DreamPlace::native::FloorplanOptions macro_snap_options;
  double                               macro_snap_tolerance = .25;
  int                                  macro_snap_weight    = 100;
  int                                  schedule_iterations = 500, io_iterations = 500;
  double                               cohesion          = 0;
  // Pull of an authored centroid record that has no strength of its own, in the same unit as cohesion.
  double                               centroid_strength = 0.1;
  double                               resistance_ohm_um = -1, capacitance_ff_um = -1;
  bool                                 refine_critical_trees = false;
  double                               rc_pessimism = 1;  // wire R and C each scale by sqrt(factor)
  int                                  iterations = 1500, bins = 64, threads = 1;
  double                               fixed_macro_overlap_weight = 0;
  double                               wirelength_gamma_end       = .05;  // experimental; existing smoothing schedule by default
  int                                  detailed_iterations        = 2;
  // Buffer-tree repair: how many of the planner's alternatives a net of no timing consequence gets (a fraction of the distinct
  // topologies, never fewer than repair_tree_min_topologies), rising linearly to all of them for the worst-slack net. On
  // minion and a tight-clock dino 0.1 changed no result beyond noise and halved the planning time.
  double                               repair_tree_min_effort     = 0.1;
  size_t                               repair_tree_min_topologies = 4;
  bool                                 macro_detailed_place       = true;   // cell detail while macros are movable
  bool                                 macro_legalize_cells       = true;   // false leaves macro-stage cells at GP poses
  bool                                 final_independent_timing   = false;  // synthesis weights, then density-gated final STA
  bool                                 exact_cell_density         = false;
  bool                                 density_upper_bound        = false;  // experimental filler-free upper-bound penalty
  int                                  min_iterations             = 40;
  double              post_density_factor                 = 4;  // bounded continuation after geometry/density settle; zero disables
  double              convergence_tolerance               = .01;
  bool                full                                = true;
  bool                final_cells                         = true;
  int                 final_iterations                    = 0;  // zero inherits iterations; only after fp in full mode
  // Diagnostic physical GP coordinates, before macro/cell legalization.
  bool                snapshots                           = false;
  // Internal post-synthesis STA snapshot: mapped pins and zero wire RC, no GP
  // or legalization, and no placement-cache publication.
  bool                timing_seed                         = false;
  // Timing-only import of a complete saved placement. Preserve every location;
  // do not legalize, optimize or certify the imported placement's legality.
  bool                retain_placement                    = false;
  // Try nearest-whitespace placement of edited/new cells before windowed GP.
  bool                legalize_cells                      = false;
  bool                satlegalize                         = false;
  bool                satlegalize_route                   = false;
  bool                satlegalize_pg_after                = false;
  bool                satlegalize_route_vias              = false;
  double              satlegalize_route_critical_fraction = .10;
  Satlegalize_options satlegalize_options;
  // Opt-in: an unknown (X) constant bit that reaches a physical net is a synthesis
  // don't-care (`assign y = 'x`), so any value is a legal refinement; tie it low
  // instead of refusing the placement. Off keeps the refusal.
  bool                unknown_const_zero     = false;
  // Geometry-only replay: retain characterized imported shared tie masters/nets.
  // Logical constants still receive real per-load physical sources.
  bool                preserve_imported_ties = false;
};
// pass.pcrs is in effect: on, with a reset fanout cap, and no domino storage resets (those keep the legacy tree).
inline bool pcrs_active(const Options& o) { return o.pcrs && o.reset_fanout >= 2 && o.reset_pins.empty(); }
DreamPlace::native::RoutePolicy resolve_route_policy(const Options&, const Stage_route&);
void                            initialize_route_tables();
struct Macro_gp_timing {
  Timing_feedback                                  timing;
  std::shared_ptr<physical::Parasitics>            parasitics;
  physical::Pin_locations                          pin_locations;
};
struct Result {
  std::shared_ptr<const std::string> accepted_chunk_plan;
  // For a supervised repair worker only. Captures immutable geometry from this
  // candidate. Publishing takes the accepted Result's graph/RC after final legalization.
  std::function<void(const Result&, const Options&)> publish_exploration;
  std::shared_ptr<const Preroute_design>           preroute_design;
  // What pass.pcrs built or kept in this call (null when it did not run): which cells serve which domain.
  std::shared_ptr<const pcrs::Stats>               pcrs_stats;
  unsigned                                         fp_resized_cells = 0, fp_repair_edits = 0;
  // Unknown constant bits tied low under Options::unknown_const_zero (zero otherwise).
  size_t                                           unknown_const_tied = 0;
  // Own the last FP topology trial; declared before graph so it outlives it.
  std::map<std::string, std::string>               fp_buffer_origins;
  std::shared_ptr<hhds::GraphLibrary>              fp_library;
  physical::Pin_locations                          pin_locations;
  std::map<std::string, double>                    net_weights;
  std::shared_ptr<hhds::Graph>                     graph;
  std::shared_ptr<physical::Parasitics>            parasitics;
  std::optional<double>                            gp_density_weight;
  bool                                             boundary_refined = false;  // the region boundary refinement ran
  // The cells are on sites and do not overlap. False for a wished placement (Options::wished, route_handoff) until
  // its one legalization has run.
  bool                                             cells_legal = false;
  std::string                                      qor;
  std::string                                      fp_auto;  // fp=auto decision (JSON); empty otherwise
  physical::Floorplan                              floorplan;
  std::shared_ptr<const Satlegalize_route_grid>      hold_pin_access;
  Prects_library                                   prects;
  // Selected GP measurement, before macro snapping. Resynthesis can harvest
  // this without analyzing provisional cells after macro-only legalization.
  std::optional<Macro_gp_timing>                   macro_gp_timing;
};
using Point = std::pair<double, double>;
struct Steiner_tree {
  std::vector<Point>                         points;
  std::vector<std::pair<unsigned, unsigned>> edges;
  std::vector<unsigned>                      terminals;
};
Steiner_tree steiner_tree(const std::vector<Point>& points);
// flat_library must outlive the returned graph. Source graphs are read-only.
Result       place(hhds::Graph& source, hhds::GraphLibrary& flat_library, const Options& options);
// The global route (legroute.global) of a placed frame as the gcell hints the detailed router is bound to
// (todo/livehd/3p-pnrflow.html, B4): same grid and capacity model as the plan rounds. The frame is not changed.
gcell::Hints global_route_hints(const physical::Floorplan& placed, const Options& options, Legroute_plan_report* report = nullptr);
// The real capacity verdict plan (real_capacity_options of the gate's options, the macro halo of the placement) on a
// frame, e.g. the router's legalization of the handed-over frame (synth.place.legroute.verdict_frame=legal). The frame
// carries its power grid; nets are ordered without timing. The frame is not changed.
Legroute_plan_report frame_verdict_plan(const physical::Floorplan& frame, const Options& options);
// A host owning a temporary input may retire it after the final independent
// copy. The callback runs once, before that stage's placement work, and only
// with distinct source/destination libraries. It may destroy source's library.
Result       place(hhds::Graph& source, hhds::GraphLibrary& flat_library, const Options& options,
                   const std::function<void()>& release_source);
// Mark a final/placed context without losing the original macro spacing request.
Options      final_cell_options(const Options& options);
// Regenerate native memory geometry as well as external LEFs for placed-API checks.
void         check_placed_legality(const Result& result, const Options& options);
// With route_handoff and optimization pending, cells keep the positions global placement wished for.
bool         wished_positions(const Options& options);
// Independent physical check against the LEF/DEF model, after DBU rounding.
// channel_x/y (microns, rounded up to the manufacturing grid) is the minimum clear spacing between non-CORE bodies.
std::pair<int64_t,int64_t> placement_cell_halo(const Options&,const physical::Site&,int64_t dbu);
void         check_legality(const physical::Technology& tech, const physical::Floorplan& fp, double halo_x = 0, double halo_y = 0,
                            double channel_x = 0, double channel_y = 0);
void         check_legality(const physical::Technology& tech, const physical::Floorplan& fp, const Options& options);
}  // namespace livehd::placement
