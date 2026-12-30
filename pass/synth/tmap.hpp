// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "hhds/graph.hpp"
#include "lnet.hpp"
#include "region_qor.hpp"

namespace livehd::physical {
struct Unplaced_wire;
}

namespace livehd::partition {
enum class Flatten_mode;
}

namespace livehd::synth {

struct State_options;

struct Depth_feedback;
struct Backsynth_seeds;
struct Cone_plan;
class Preparation_memo;
struct Physical_record;  // physical_record.hpp

struct Ware_environment {
  std::shared_ptr<const physical::Unplaced_wire> wire;
  double budget_ps = 0, cap_ff_um = 0, res_ohm_um = 0, area_scale = 1;
  unsigned fanout = 0;
  std::shared_ptr<const Physical_record> placement;  // measured boundary times of generated regions
  std::map<std::string, std::pair<double, double>, std::less<>> masters;  // width and height in microns
};

inline constexpr std::string_view kDefaultBsynTopology = "rewritten";

struct Tmap_options {
  Ware_environment ware_env;
  std::string library;
  unsigned threads = 1;         // regions mapped at once; the result does not depend on it
  uint32_t sharing_fanout = 0;  // readers from which a shared cone maps as its own boundary; zero keeps unrestricted mapping
  double delay_ps = 0;          // zero: no timing target
  uint32_t max_fanout = 16;     // `buffer -N` cap; 0 disables buffering
  bool virtual_data = false;    // retain the fanout limit for pricing but defer data tree construction
  bool post_cap_only = false;   // with post_trees: a placement realizes the trees, synthesis only bounds the nets past the cap
  bool post_trees = false;      // synth.fanout.trees=post: synthesis builds the fanout trees after mapping, the mapper only sizes
  bool input_trees = false;     // with post_trees: also tree the primary inputs' loads (Driver_options::primary_input_trees)
  // A derived clock net (a clock gate's output, a region input another region gates) past this many register clock pins
  // is dealt out through minimum buffers, in netlist order; 0 leaves the net whole for a clock tree built from positions.
  uint32_t icg_fanout = 8;
  // Register bits in the design past which the primary clock net gets the icg_fanout tree too (synth.clock.icg_input_min).
  std::optional<uint32_t> input_clock_min;  // absent leaves the primary clock for CTS
  bool port_bypass = false;     // a region output reads the root of its buffer chain
  // A resetless register with a power-on `initial` value maps to a plain DFF cell and drops the value
  // (synth.drop_init); otherwise it stays a native flop, which physical synthesis cannot place.
  bool drop_init = false;
  // A register clocked by logic that is not a recognized clock gate maps to a plain DFF cell whose clock pin
  // the mapped logic drives (synth.clock.derived); otherwise it stays a native flop.
  bool derived_clock = false;
  // How a native Memory is realized by the mapping step: `false` keeps it a native block (the default),
  // `true` lowers it to registers and decode and maps those, `auto` lowers what no macro could be
  // (memory_module.hpp).
  bool ware_direct = false;
  std::string ware_plan;  // the recipe of each generated operation (ware::Plan), empty: the default recipe
  // Generate adders or multipliers although seed_arithmetic names their kind: a cover chose that kind for the operations
  // the plan leaves to the mapper. A kind the user pinned keeps the generator off.
  bool ware_over_adder = false, ware_over_multiplier = false;
  std::string memory = "false";
  uint64_t memory_max_bits = 1024;  // the `auto` storage threshold; 0: no limit
  // Clock gating of the flop banks a memory was lowered to. Zero disables it.
  uint32_t memory_gate_min_bits = 0, memory_gate_depth = 1;
  uint32_t cut_limit = 12;          // priority cuts retained per node by the native mapper
  uint32_t depth_max = 0;
  bool depth_protect = false;
  bool adaptive_cuts = false;
  uint32_t wire_cost = 0;           // price of a live net in percent of minimum inverter area
  float color_wire = 0;             // wire C of a net (fF) per square root of the Liberty area of a mean cell; 0: none
  // After the cover, replace small mapped cones and absorb inverters where area drops (synth.tmap_peephole).
  bool peephole = false;
  std::shared_ptr<const State_options> seed_state;
  std::shared_ptr<Preparation_memo> preparation;  // the prepared source of the direct seeds of one command
  // Explicit lowerings of the blast. Unset members are the automatic choices.
  Region_opts seed_arithmetic;
  int seed_sum_min_width = 16;
  Region_opts_map seed_regions;
  partition::Flatten_mode seed_flatten{};
  bool seed_unroll = false, seed_specialize = true;
  bool seed_boundary_bits = true;  // synth.boundary_bits: trim_color_boundaries before the colored source is cut
  std::string backsynth_seed = "balanced";               // balanced, clean or native (bsyn::build_backseed)
  std::string backsynth_topology{kDefaultBsynTopology};  // rewritten, mixed or xag (pass.bsyn.topology)
  std::shared_ptr<const Cone_plan> cone_plan;
  // Direct seeds: a chain of one operation that is read at every stage gets a prefix network of the adder
  // architecture. False keeps such chains as written.
  bool seed_prefix = true;
  bool prove_seed = false;
  std::string reg_margin_percent = "auto";  // `auto` or a nonnegative percentage of the delay budget
  std::string cache_directory;  // internal; empty disables mapped reuse
  // What a placement of this design measured at the roots of an earlier mapping. It applies to a region whose logic is
  // the one that was measured. Null: none.
  std::shared_ptr<const Depth_feedback> feedback;
  std::shared_ptr<const Physical_record> physical;
  std::optional<double> timing_window_percent;  // recorded timing in cold cover rounds, when selected

  std::function<bool(std::string_view)> admission;  // optional cancellation/resource admission
};

struct Mapped_design {
  std::shared_ptr<Backsynth_seeds> backsynth_seeds;
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> top;
  std::vector<Region_qor> regions;
  bool cache_enabled = false;
  uint64_t cache_invalid = 0, cache_store_failed = 0;
  // Region `delay` rows are picoseconds only under a delay target (the SCL
  // timer of an NLDM Liberty; a scalar Liberty is reported by the provider).
  // Untimed mapping reports unit-delay logic levels, which are not ps.
  bool delay_ps = false;
};

enum class Tmap_status { mapped, invalid, refused };
struct Tmap_result {
  Tmap_status status = Tmap_status::invalid;
  std::unique_ptr<Mapped_design> design;
  std::string reason;
  bool memory = false;  // refused because a region does not fit in memory
};

}  // namespace livehd::synth
