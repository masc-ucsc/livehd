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

namespace livehd::tmap {
struct Subject;
struct Map_result;
struct Map_options;
class Match_library;
}

namespace livehd::synth {

// A direct mapper receives the optimized, unbound AIG, or with `choices` one
// graph with the original operators beside it. The caller owns cut selection
// and the version of its algorithm in the region cache.
struct Aig_mapper {
  tmap::Map_result (*map)(const tmap::Subject&, const tmap::Match_library&, const tmap::Map_options&);
  uint64_t salt;
  bool choices = false;
};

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

inline constexpr std::string_view kDefaultBsynTopology = "mixed";

struct Tmap_options {
  Ware_environment ware_env;
  std::string library;
  unsigned threads = 1;         // regions mapped at once; the result does not depend on it
  uint32_t sharing_fanout = 0;  // experimental; zero keeps unrestricted mapping
  double delay_ps = 0;          // zero: no timing target
  // Physical-only mapping knobs, with pass.abc's meanings and defaults. They
  // buffer and size mapped cells against the delay budget and the partition
  // environment; none restructures the Boolean network the caller hands over.
  uint32_t max_fanout = 16;     // `buffer -N` cap; 0 disables buffering
  bool virtual_data = false;    // retain the fanout limit for pricing but defer data tree construction
  bool post_cap_only = false;   // with post_trees: a placement realizes the trees, synthesis only bounds the nets past the cap
  bool post_trees = false;      // synth.fanout.trees=post: synthesis builds the fanout trees after mapping, the mapper only sizes
  bool input_trees = false;     // with post_trees: also tree the primary inputs' loads (Driver_options::primary_input_trees)
  bool boundary = true;         // static + exact boundary re-size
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
  // (memory_module.hpp). The logical synthesis before it always sees a memory as a barrier.
  bool ware_direct = false;
  std::string ware_plan;  // the recipe of each generated operation (ware::Plan), empty: the default recipe
  // Generate adders or multipliers although seed_arithmetic names their kind: a cover chose that kind for the operations
  // the plan leaves to the mapper. A kind the user pinned keeps the generator off.
  bool ware_over_adder = false, ware_over_multiplier = false;
  std::string memory = "false";
  uint64_t memory_max_bits = 1024;  // the `auto` storage threshold; 0: no limit
  // Applies to newly lowered flop banks in both logical and direct mapping. Zero disables late inference.
  uint32_t memory_gate_min_bits = 0, memory_gate_depth = 1;
  std::string boundary_drive;       // empty: smallest buffer; `none`: ideal driver
  float io_load = -1.0f;            // fF on primary outputs; <0: typical input pin
  int boundary_rounds = 1;          // exact re-size rounds, 1..64
  uint32_t cut_limit = 12;          // priority cuts retained per node by the native mapper
  uint32_t depth_max = 0;
  bool depth_protect = false;
  Cut_choices choices;
  bool adaptive_cuts = false;
  uint32_t wire_cost = 0;           // price of a live net in percent of minimum inverter area
  float block_wire = 0;             // wire C of a net (fF) per square root of the Liberty area of its region; 0: none
  // The post-cover peephole of the native mapper (pass/tmap; the ABC provider ignores it) that replaces small mapped
  // cones and absorbs inverters when area drops (synth.tmap_peephole; pass.usyn and lhd synth turn it on by default).
  bool peephole = false;
  std::shared_ptr<const Aig_mapper> aig_mapper;
  std::shared_ptr<const State_options> seed_state;
  std::shared_ptr<Preparation_memo> preparation;  // the prepared source of the direct seeds of one command
  // Direct seeds bypass USYN's logical region driver. Carry explicit lowerings
  // to the driver that actually blasts the design, leaving auto choices open.
  Region_opts seed_arithmetic;
  int seed_sum_min_width = 16;
  Region_opts_map seed_regions;
  partition::Flatten_mode seed_flatten{};
  bool seed_unroll = false, seed_specialize = true;
  bool seed_boundary_bits = true;  // synth.boundary_bits: trim_color_boundaries before the colored source is cut
  std::string backsynth_seed = "off";
  std::string backsynth_topology{kDefaultBsynTopology};  // xag, aig, best per region or mixed: both in one graph
  std::shared_ptr<const Cone_plan> cone_plan;
  // Direct seeds: a chain of one operation that is read at every stage gets a prefix network of the adder
  // architecture. False keeps such chains as written.
  bool seed_prefix = true;
  bool prove_seed = false;
  std::string reg_margin = "auto";  // `auto` or non-negative ps
  uint32_t area_relax_pct = 200;    // slack-to-area `&nf -R` remap cap; 0 disables
  // GIA commands run on the handed-over network just before the mapper, `;`
  // separated (default: structural choices, so `&nf` can pick among equivalent
  // structures). Empty maps the network as is. The Boolean function and the
  // region cut are untouched; only the allow-listed commands of pass.usyn are
  // accepted.
  std::string pre = "&dch -f -C 500";
  // The ABC provider covers with the delay of each cell instead of one level per cell (pass.usyn.tmap_cells=timed,
  // abc_map.hpp). The native provider always covers with the library's delays.
  bool timed_cells = false;
  std::string cache_directory;  // internal; empty disables mapped reuse
  // What a placement of this design measured at the roots of an earlier mapping. A provider
  // that keeps a cover applies it to a region it maps whose logic is the one that was measured. Null: none.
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

enum class Tmap_status { mapped, unavailable, invalid, refused };
struct Tmap_result {
  Tmap_status status = Tmap_status::invalid;
  std::unique_ptr<Mapped_design> design;
  std::string reason;
};

// The graph is the complete behavioral expansion, with original state and
// declared ordered ports. Body-less `__lhd_domino_*` instances
// (core/provisional_cell.hpp) are preserved boundaries: the provider must keep
// each one's instance name, declaration and port connectivity, mapping only
// the logic around them.
// The provider must keep source graphs immutable, preserve state/port semantics,
// and return an owned complete result, or no result on failure. Logical cell
// formulas/source correspondence stay in the caller's authoritative artifact.
// No generic synthesis, SATOPT, sequential optimization or ABC fallback is part
// of this interface. Libraries/providers are optional; no provider is linked by
// this target. Graph access and synthesis calls must be serialized by callers.
using Tmap_provider = std::function<Tmap_result(const std::shared_ptr<hhds::Graph>&, const Tmap_options&)>;
// Registration is once per provider name; duplicates are rejected, not replaced.
bool register_tmap_provider(std::string name, Tmap_provider provider);
bool has_tmap_provider(std::string_view name);
Tmap_result technology_map(std::string_view provider, const std::shared_ptr<hhds::Graph>& top, const Tmap_options& options);

}  // namespace livehd::synth
