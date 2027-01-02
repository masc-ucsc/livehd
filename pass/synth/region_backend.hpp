// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The seam between the region driver (region_driver.hpp: partition callbacks,
// caching, translation, read-back, lanes, ware trials) and a mapping backend
// (ABC today, pass/abc/abc_backend.hpp): a backend turns one translated region
// into a Cell_netlist and owns whatever whole-design sizing it offers.
// abc_cleanup.md section 5.
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "arith.hpp"
#include "cell_netlist.hpp"
#include "cone_map.hpp"
#include "fanout_trees.hpp"
#include "io_resynth.hpp"
#include "liberty_dff.hpp"
#include "memory_module.hpp"
#include "pass_partition.hpp"
#include "region_blast.hpp"
#include "region_qor.hpp"
#include "tune_store.hpp"

namespace livehd::synth {

class Region_cache;  // region_cache.hpp
struct Region_ctx;   // below

// The knobs of a region form, as bits. The backend records them with the seed it publishes.
struct Region_form {
  static constexpr uint32_t word = 1, clean = 2, split_late = 4, reverse_barrel = 8, prefix = 16, sklansky = 32;
  // Of rewritten logic: only its ANDs, without the original structure as a choice, and ANDs that make no output deeper.
  static constexpr uint32_t ands = 64, shallow = 128;
  // The small ones: ripple carries, and logic that shares its reductions even where that makes it deeper.
  static constexpr uint32_t ripple = 256, compact = 512;
  // Words are selected by one signal each instead of by the bits of their number.
  static constexpr uint32_t decoded = 1024;
};

// The options the region pipeline itself reads. A backend adds its own.
struct Driver_options {
  std::shared_ptr<Io_store> io_feedback;
  bool io_boundary_timing = false;  // internal: post-resynthesis boundary refinement
  // A clock net (a region input, or a clock gate's output) that clocks more
  // register cells than this is dealt out through a tree of the library's
  // smallest buffer, `icg_fanout` sinks per buffer, level by level. One net on
  // thousands of flops is unbuffered and dominates every gate-level timing report
  // (minion: a 1.5-2.5 ns ICG output as the whole critical path). 0 disables.
  uint32_t icg_fanout = 8;
  bool missing_icg_lef = false;             // Liberty has gates but none with a physical implementation
  std::set<std::string> lef_clock_buffers;  // unary masters carrying LEF USE CLOCK on a pin
  // synth.fanout.trees=post: a mapped region's data nets past this many loads are dealt out through a balanced tree of the
  // library's smallest buffer after mapping (fanout_trees.hpp), and the mapper builds none. 0: the mapper's own buffering.
  uint32_t post_fanout = 0;
  Tree_context trees;  // what they are planned with. The wire is part of the backend's recipe
  Region_fanout region_fanout;
  bool virtual_data = false;  // Retain post_fanout for pricing but defer data tree construction.
  // A placement follows and realizes these trees from positions: synthesis only bounds the nets past the cap.
  bool post_cap_only = false;
  // With post_fanout: also tree the loads of the design's primary inputs (the inputs of a graph no other graph
  // instantiates). Off, a primary input keeps its loads: its fanout is a virtual buffer tree that a later stage realizes,
  // and the synthesis timing estimates it as that tree (Report_inputs::virtual_input_buffer). The mappers set it from
  // the INTERNAL `input_trees` label, which `lhd synth` sets in a synthesis-only run (no later stage realizes the
  // tree) unless synth.place.virtual_data_buffers.realize=false.
  bool primary_input_trees = false;
  // The primary clock port is an ideal driver in a timer, so a tree directly under
  // it only adds launch latency. It pays only when the design's registers are so
  // many that the unbuffered port slews every clock pin (minion: 25k flops on one
  // port). Trees are built under a primary clock net only past this many register
  // bits in the source graph; a derived clock (gate output) is always bounded.
  std::optional<uint32_t> input_clock_min;  // absent leaves the primary clock for CTS
  // The identity of the backend's settings in the region-cache recipe: two regions with equal logic but different
  // settings never share a body.
  std::string backend_recipe;
  bool capture_state = false;  // the backend reads the register correspondence (Region_blast::source_state)
  // A changed producer can rename an anonymous port on an unchanged
  // consumer. Permit exact comparison by pin ID for generated names.
  bool cache_numeric_ports = false;
  // The backend's evidence for a region (Region_qor::evidence) travels with its cache row. evidence_open reads it before the
  // cached body is copied, for several regions at once, and a null result refuses the row. Once the copy succeeded,
  // evidence_replay(region, opened) runs.
  std::function<std::shared_ptr<const void>(std::string_view)> evidence_open;
  std::function<void(std::string_view, std::shared_ptr<const void>)> evidence_replay;

  // Re-map each arithmetic/shifter ware region under the alternative adder,
  // multiplier and barrel lowerings and keep the best stitched result.
  bool ware_trials = false;
  std::string tune_profile = "auto", tune_validate = "structural";
  uint32_t tune_attempts = 24;
  uint32_t tune_patience = 3;    // consecutive rejects before a region stops (0 = never)
  double tune_min_share = 0.02;  // skip regions under this share of the mapped area
  std::shared_ptr<Tune_store> tune_store;

  std::string library;  // Liberty .lib
  // Sequential technology-mapping knobs (independent because their cost differs:
  // a register is one DFF cell per bit, a memory bit-blasts into a whole DFF
  // array + address decode). map_register=true maps flops to Liberty DFF cells
  // (falls back to native flops when the library has none); false keeps them
  // native (cgen emits `always @(posedge clk)`). memory=false preserves a native
  // memory instance; memory=true lowers the emitted memory RTL inside a separate
  // module and maps that body; memory=auto (the default) folds only the
  // memories no macro could be -- see Memory_fold in memory_module.hpp.
  bool map_register = true;
  Memory_fold memory_fold = Memory_fold::Auto;
  // The `auto` storage threshold in bits (0 = no limit); pass.abc.memory_max_bits.
  uint64_t memory_max_bits = 1024;
  // Map a resetless register that carries a power-on `initial` value to a plain
  // DFF cell and drop the value (the Yosys/ORFS ASIC behavior), instead of
  // rebuilding it as a native flop that physical synthesis cannot place. The
  // default keeps the value (synth.drop_init=false).
  bool drop_init = false;
  // A region output reads the root of the buffer chain that leads to it
  // (synth.port_bypass): see Region_writer::Registers::port_bypass.
  bool port_bypass = false;
  // Map a register clocked by region-internal logic that is not a recognized
  // clock gate (a derived/gated clock) to a plain DFF cell whose clock pin is
  // driven by the mapped logic, instead of keeping a native flop that physical
  // synthesis cannot place. The default keeps those registers native
  // (synth.clock.derived=false).
  bool derived_clock = false;
  // Optional explicit DFF cell name for register mapping (empty => auto-detect a
  // plain posedge D-flop from the Liberty).
  std::string dff_cell;
  std::string delay;  // the delay target in ps (empty: untimed)
  // Register overhead subtracted from `delay` to form a region's budget when
  // the region holds flops: "auto" = the mapped DFF cell's clk->Q + setup read
  // off its Liberty timing tables (liberty::Dff_cell), a number = that percentage
  // of the region delay budget, "0" = no margin. A backend's region timer sees only the
  // combinational cone. The clock period also includes the launch flop's
  // clk->Q and the capture flop's setup.
  std::string reg_margin_percent = "auto";
  bool verbose = false;
  // Combinational adder architecture for Sum/comparators (arith.hpp) and the
  // CSKA/CLA block width (0 => auto from the operating width).
  arith::Adder_kind adder = arith::Adder_kind::rca;
  bool ware = true;  // source-section permission, not a global CLI option
  bool source_adder = true, source_multiplier = true, source_barrel = true, source_block = true;
  // Freeze inherited concrete defaults while a local explicit auto is tuned.
  std::optional<arith::Adder_kind> inherited_adder;
  std::optional<arith::Mult_kind> inherited_multiplier;
  std::optional<bool> inherited_barrel;
  uint64_t tune_salt = 0;
  bool force_remap = false;
  // Direct XAG seeds use the width policy before mapping.
  std::optional<int> sum_min_width;
  // A direct mapper can inspect and specialize the resolved region even on a cache hit.
  std::function<void(const partition::Region_body&, Driver_options&)> configure_region;
  bool clean_seed = false;
  bool split_late = false;
  // Map the region with the logic its word bits have in common factored out.
  bool word_seed = false;
  // The backend rewrites the logic. Every region then also tries Region_form::ands, and one with a price tries shallow.
  bool rewritten_forms = false;
  // What a region with time left may give it up for: the small forms, and the other order of a shifter's stages.
  bool compact_form = false, ripple_form = false, reverse_form = false;
  std::map<std::string, uint32_t, std::less<>> late_inputs;  // Cone_choice::late of the region
  float late_target = 0;  // Cone_choice::target of the region
  std::map<std::string, int32_t, std::less<>> due_outputs;  // Cone_choice::due of the region
  std::map<std::string, float, std::less<>> spare_outputs;  // Cone_choice::spare of the region
  std::vector<std::pair<float, float>> limits;              // Region_qor::limits of the settled form, for the forms after it
  float form_price = 0;                                     // Cone_choice::price of the region
  bool clean_form = false;                                  // Only the balanced seed may try full cleanup.
  bool adder_forms = false, barrel_forms = false;            // the arithmetic choices it may try
  std::optional<uint32_t> settled_form;                     // Cone_choice::form: no search, map this one
  uint32_t form = 0;                                        // Region_form of the mapping in progress
  std::string known_structure;                              // a form that ends in this subject was mapped already
  bool auto_adder = true;
  bool auto_multiplier = true;
  bool auto_barrel = true;
  bool reverse_barrel = false;
  int block_size = 0;
  // Combinational multiplier architecture for Mult (partial-product adds use the
  // `adder`/`block_size` above). Array adds rows serially; tree sums balanced pairs.
  arith::Mult_kind multiplier = arith::Mult_kind::array;
  // Size tier: a region at or above this synthesis-GE estimate is never ware-
  // trialed (and a backend may map it with a cheaper tier). 0 disables.
  uint64_t large_ge = 0;
  // Ware trials are skipped when the baseline design maps to more cells than
  // this: each trial re-scores the whole stitched design. 0 disables the limit.
  uint64_t ware_max_cells = 0;
  // Memory admission is the MEASURED process ceiling,
  // lhd.ram_max_gb (cost::configured_budget_bytes): an XSCore flat run once
  // reached 221 GB on a 64 GiB host and was SIGKILLed by the OS. An allocation
  // that still fails is caught at the pass entry as TIMEOUT-memory.
  unsigned threads = 1;  // 0: available CPUs; synth defaults to automatic
  // Optional caller admission in addition to the normal memory gates.
  // False refuses the result; it never switches to an alternative flow.
  std::function<bool(std::string_view)> admission;
};

// What the driver resolved for one region, and the services a backend calls
// back into while it maps it.
struct Region_ctx {
  Region_ctx(const livehd::partition::Region_body& region, const Driver_options& region_options) : rb(region), options(region_options) {}
  const livehd::partition::Region_body& rb;
  const Driver_options& options;  // the region's effective options (region_opts applied)
  // Placed cone re-synthesis overrides the static partition estimate.
  const Cone_boundary* physical_boundary = nullptr;
  // region_opts overrides of the backend's own command strings (flow, load).
  std::optional<std::string> flow;
  std::optional<std::string> load;
  std::optional<std::string> pre;  // ABC optimization steps before the built-in flow's mapper
  // A ware trial re-maps a remembered region under candidate options: its
  // overrides are the ones recorded when the region was first mapped.
  bool ware_trial = false;
  // A delay target anywhere in this run: the run level, this region, or any
  // region_opts (CLI or graph-embedded).
  bool timing_requested = false;
  bool crossing_inputs = false;  // at least one input is driven by another region
  uint64_t input_ge = 0;
  float budget = -1.0f;    // ps, floored; <= 0: no budget
  double margin_ps = 0.0;  // the register margin folded into the budget
  double launch_ps = 0.0;  // the part of it before the logic: a register's output changes this long after the clock edge
  uint64_t rss_entry = 0;  // process footprint when the region started

  std::function<void(std::string_view)> trace_stage;
  std::function<double()> elapsed_ms;
  // Exact memory admission after `done` of `total` translation steps; false
  // recorded the refusal. Set for every region the driver maps.
  std::function<bool(uint64_t rss_before, size_t done, size_t total)> fits;
  // Memory admission around a long backend step; false recorded the refusal.
  // (No time admission: a wall-clock refusal made results load-dependent.)
  std::function<bool(std::string_view stage)> admission;
  std::function<void(std::string)> refuse_memory;
  // A backend may release the shared graph lock while it touches only its own
  // objects; it must resume before anything that reads the region's graphs.
  std::function<void()> pause_graph, resume_graph;
  // Names q.crit_output/crit_src after region output `po`.
  std::function<void(size_t po, Region_qor& q)> critical_output;
};

// A backend's per-region decisions, made before translation.
struct Region_plan {
  std::string resolved_flow;
  bool custom_flow = false;
  std::string recipe;  // the backend's cache-recipe fragment (verbatim, compared exactly)
  // The backend's flow keeps every latch as crossed (no retiming, no sequential
  // sweep): a QN-only DFF encoding on the latch input is then exact.
  bool preserves_latches = false;
};

// Whole-design state a backend's refinement and scoring read and update.
struct Design_ctx {
  std::vector<Region_qor>& rows;  // one per mapped region; refinement updates delay/area
  Region_cache* cache;            // refreshed after refinement; null without one
  const std::map<std::string, float>& region_delay_targets;
  const std::optional<liberty::Dff_cell>& dff;
  const std::vector<liberty::Dff_cell>& dff_ladder;
  // The asynchronous clear / preset register cells (Region_driver::areset_ladder_).
  const std::vector<liberty::Dff_cell>& areset0_ladder;
  const std::vector<liberty::Dff_cell>& areset1_ladder;
  // A region's delay budget: `target` minus the register margin when the
  // region holds flops (floored at 1 ps; <= 0 target: no budget).
  std::function<float(float target, bool has_flops)> region_budget;
  // A delay target anywhere in the run (see Region_ctx::timing_requested).
  bool timing_requested = false;
  // The transparent data-latch cells (Dff_selection::latch_ladder) a region
  // may instantiate: register-like boundaries to a netlist reader (d=1,
  // enable=2, q=3, liberty::create_dff_io), never combinational gates.
  std::vector<std::string> latch_cell_names = {};
};

class Region_backend {
public:
  virtual ~Region_backend() = default;

  // A private session with the same run-level options, for a parallel lane.
  [[nodiscard]] virtual std::unique_ptr<Region_backend> lane() const = 0;

  enum class Start { failed, resumed, started };
  // Lazily start (or re-enter) the session: the first region that needs a
  // mapping pays for it, an all-hit incremental run never does. `failed` was
  // diagnosed. `ctx` is that first region's.
  virtual Start start(const Region_ctx& ctx) = 0;
  virtual void stop() = 0;
  // A session was started at some point (false: every region was a cache hit).
  [[nodiscard]] virtual bool started() const = 0;
  // Whatever the backend enters for a region is left when the guard dies.
  [[nodiscard]] virtual std::shared_ptr<void> region_scope() = 0;

  // Per region, before translation (and before the cache lookup).
  [[nodiscard]] virtual Region_plan plan(const Region_ctx& ctx) = 0;
  // Map the translated region, filling the
  // backend's part of `q`. nullopt: refused (recorded through ctx) or failed
  // (diagnosed).
  [[nodiscard]] virtual std::optional<Cell_netlist> map(const Region_ctx& ctx, const Region_blast& blast, Region_qor& q) = 0;
  [[nodiscard]] virtual const Cell_library& cells() const = 0;
  // The times the region was mapped for last, when both ends of its paths have any.
  virtual void boundary_times(Tree_context&) const {}
  // Of a register, as Cell_library::Tree_drive has it for the gates. Zero: unknown.
  [[nodiscard]] virtual float register_slope(const liberty::Dff_cell&) const { return 0; }
  // Release the region's workspace once it is written.
  virtual void end_region() = 0;

  // Scheduling estimate for a parallel lane mapping a region of `aig_nodes`.
  [[nodiscard]] virtual uint64_t projected_memory(uint64_t aig_nodes) const = 0;

  // Whole design, once every region exists: refine every region against the
  // exact environment beyond its boundary (returns the cells changed), and
  // score the stitched design for the ware trials.
  virtual uint64_t refine(hhds::GraphLibrary& outlib, std::string_view top, const Design_ctx& design) = 0;
  virtual Ware_score score(hhds::GraphLibrary& outlib, std::string_view top, const Design_ctx& design) = 0;
};

}  // namespace livehd::synth
