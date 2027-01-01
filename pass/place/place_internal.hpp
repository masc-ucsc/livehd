// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Shared internals of the placer. place.cpp places one stage; the topic files around it:
//   place_stages.cpp        fp_plan / macro_plan (arrangement search) / final_plan driver
//   place_io.cpp            rows and IO pins of the frame
//   place_rc.cpp            wire RC and wire trees of a placement
//   gp_cache.cpp            GP cache lookup and store
//   place_eco.cpp           incremental (ECO) placement
//   place_gui.cpp           interactive placer
//   reset_distribution.cpp  reset distribution, global-route hints and verdict
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <print>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "attrs.hpp"
#include "bank_plan.hpp"
#include "buffering/checkpoint.hpp"
#include "cell_criticality.hpp"
#include "chunk_legalize.hpp"
#include "chunk_measure.hpp"
#include "chunk_refine.hpp"
#include "clock_model.hpp"
#include "color_centroids.hpp"
#include "color_density.hpp"
#include "core/diag.hpp"
#include "core/file_utils.hpp"
#include "core/job_manager.hpp"
#include "core/process_group.hpp"
#include "core/wire_estimate.hpp"
#include "def_binding.hpp"
#include "dreamplace/native/placement.hpp"
#include "dreamplace/native/rudy.hpp"
#include "filler_budget.hpp"
#include "flow_trace.hpp"
#include "forces/clock_cluster.hpp"
#include "forces/gp_rejection.hpp"
#include "forces/gp_timing.hpp"
#include "forces/legalization.hpp"
#include "fp_chunks.hpp"
#include "fp_repetition_graph.hpp"
#include "graph_library_singleton.hpp"
#include "growth_budget.hpp"
#include "gui/gui_clock.hpp"
#include "gui/gui_geometry.hpp"
#include "gui/gui_gp_owner.hpp"
#include "gui/gui_ipc.hpp"
#include "gui/gui_native_wire.hpp"
#include "gui/gui_wire.hpp"
#include "inou/lefdef/cell_edge_rules.hpp"
#include "place.hpp"
#ifdef __APPLE__
#include <mach/mach.h>
#else
#include <sys/prctl.h>
#endif
#include "centroid_record.hpp"
#include "clock_attract.hpp"
#include "gui/gui_session.hpp"
#include "h2d.hpp"
#include "handoff_pins.hpp"
#include "handoff_rows.hpp"
#include "hash_util.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "macro_clearance.hpp"
#include "macro_edge.hpp"
#include "macro_seed.hpp"
#include "macro_snap.hpp"
#include "macro_tracks.hpp"
#include "magnet_report.hpp"
#include "memory_proxy.hpp"
#include "node_util.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/partition/flatten.hpp"
#include "pass/place/pcrs/clock_gate.hpp"
#include "pass/place/pcrs/pcrs.hpp"
#include "pass/place/place_salt.hpp"
#include "pass/route/route_tech.hpp"
#include "pass/timing/critical_targets.hpp"
#include "pass/timing/physical_rank.hpp"
#include "pg_rails.hpp"
#include "pin_adjust.hpp"
#include "pin_escape_guard.hpp"
#include "placement_hints.hpp"
#include "placement_technology.hpp"
#include "planning_selection.hpp"
#include "power_grid.hpp"
#include "power_grid_rules.hpp"
#include "quadratic_seed.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "repair.hpp"
#include "reset_tree.hpp"
#include "resize_engine.hpp"
#include "routing_tracks.hpp"
#include "row_occupancy.hpp"
#include "signal_router.hpp"
#include "steiner_net.hpp"
#include "steiner_topology.hpp"
#include "technology_rc.hpp"
#include "tie_groups.hpp"
#include "tile_spread.hpp"
#include "track_capacity.hpp"

namespace livehd::placement {
namespace place_impl {
namespace ph = physical;
namespace gu = graph_util;
namespace dp = DreamPlace::native;
namespace mp = dp::macro;
namespace fs = std::filesystem;

// Every DREAMPlace call of the placer, as the step <category>.dreamplace with its gp / legalize / detail parts
// (flow_trace.hpp).
template <class... Args>
dp::Result dreamplace(Args&&... args) {
  return flow_trace::dreamplace([&] { return dp::place(std::forward<Args>(args)...); });
}
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
using Orientation = ph::Orientation;
using Status = ph::Status;

hhds::Pin_class one_bit_of(hhds::Graph& graph, const hhds::Pin_class& bus, int bit);                                                                // place.cpp
int route_grid_bins(int auxiliary_bins, int density_bins);                                                                                          // place.cpp
void set_macro_state(metadata::Bundle& out, const std::string& hint_design, const ph::Technology& tech, const ph::Floorplan& fp);
void check_fixed_and_macro_legality(const ph::Technology& tech, const ph::Floorplan& fp, const Options& options);                                   // place.cpp
void require_single_row_cell_legalization(const dp::Design& design, std::string_view stage = "placement");                                          // place.cpp
uint64_t hash_text(std::string_view text, uint64_t hash = hash_util::kFnv1a64_offset);                                                              // place.cpp
double legroute_capacity_share(const Options& o);                                                                                                   // place.cpp
std::string file_text(const std::string& path);                                                                                                     // place.cpp
std::pair<double, double> effective_halo(const Options& options);                                                                                   // place.cpp
void validate_cell_halo(const Options& options);                                                                                                    // place.cpp
Options resolve_macro_halo(const Options& options, double row_height);                                                                              // place.cpp
// The macro halo {x, y} resolve_macro_halo would set, without a copy of the options.
std::pair<double, double> resolved_macro_halo(const Options& options, double row_height);  // place.cpp
void resolve_macro_halo_in_place(Options& options, double row_height);                     // place.cpp
// effective_halo of options whose macro halo is macro_halo.
std::pair<double, double> effective_halo(const Options& options, std::pair<double, double> macro_halo);                                             // place.cpp
int64_t macro_halo(double microns, int64_t dbu, int64_t pitch);                                                                                     // place.cpp
void budget_planned_grid(const ph::Technology&, const ph::Floorplan&, const ph::Tech_profile*, Legroute_power&);
const ph::Tech_profile& placement_tech_profile(const ph::Technology& tech, const Options& options);                                                 // place.cpp
std::shared_ptr<hhds::GraphIO> constant_cell_io(hhds::GraphLibrary& library, const std::string& master_name, const liberty::Constant_cell* model);  // place.cpp
std::string pin_name(Pin pin);                                                                                                                      // place.cpp
std::string bit_name(const std::string& name, int bits, int bit);                                                                                   // place.cpp
bool apply_row_orientation(Ann_place& place, const ph::Macro& master, Orientation row);                                                             // place.cpp
double io_spread_dbu(const ph::Floorplan& fp, double signal_pitch_dbu);                                                    // place_io.cpp
void set_auto_terminal_shape(ph::Terminal& t, const ph::Rect& die, const ph::Technology& tech,
                             const std::pair<std::string, std::string>& layers);    // place_io.cpp
std::vector<Io_bank> io_banks(const ph::Technology&, const Options&);
std::pair<std::string, std::string> automatic_io_layers(const ph::Technology& tech, const Options& options);  // place_io.cpp
dp::RoutePolicy route_policy(const Options& options, const Stage_route& stage);     // place_io.cpp
Wire_span placed_wire_span(const dp::Design& d, const double* x, const double* y);  // place_rc.cpp
Region_options region_options_with_tracks(const ph::Technology& tech, const ph::Floorplan& fp, const Region_options& o,
                                          std::string_view route_layers);                                             // place.cpp
double gui_hpwl_um(const dp::Design& d, const double* x, const double* y, double dbu);                                // place_gui.cpp
bool gui_timing_feedback(const Timing_feedback& fb, gui::Timing_query& q, const Options& options);                    // place_gui.cpp
std::optional<std::array<double, 4>> chunk_bounds(const Clock_chunk_homes& homes, bool macro, std::string_view key);  // place_gui.cpp
void gui_apply_positions(dp::Design& physical, const gui::Edits& edits);                                              // place_gui.cpp
dp::Result gui_native_place(dp::Design& design, const dp::Options& control, const Options& options,
                            const std::function<bool()>& idle_pulls = {});  // place_gui.cpp
// The learning phase (learn.cpp). The functions that start a placement are true when a trial or a saved lesson decided its start. False
// leaves the ordinary flow to the caller.
using Final_input = std::function<Options(Result&, const std::string&, int&)>;
bool learn_macros(hhds::Graph& source, Options& options, const Final_input& final_input);
// The macro stage of a design whose macros all have their place: how to solve it, and the solve that became it.
struct Macro_stage {
  std::function<Result(hhds::GraphLibrary&, const Options&)> solve;
  std::unique_ptr<hhds::GraphLibrary> library;
  std::optional<Result> placed;
};
bool learn_start(hhds::Graph& source, Options& options, Macro_stage* macro = nullptr);
// Global placement of the cells to the end in few iterations: they start apart, and no timing refines their nets.
void quick_solve(Options& options, int iterations);
// The finest density grid for that many iterations. A cell moves by half a bin at most in each, and has to get across the core.
int quick_bins(int iterations);
// The full solve after a quick one.
void after_quick_solve(Options& options);
// What a router would lack in the placement of a trial: tracks, and sites in so many gcells, beyond the few that a routable placement lacks
// this early as well. Full pins and nets that the short route of a trial leaves open do not count.
struct Route_lack {
  size_t tracks = 0, gcells = 0;
  bool full = false;  // More than half of the gcells with cells have more cells than sites.
  auto operator<=>(const Route_lack&) const = default;
  [[nodiscard]] bool none() const { return !tracks && !gcells; }
};
Route_lack route_lack(const Legroute_plan_report& report);
// What learning knows about a trial placement.
struct Trial {
  std::string name;
  double wire = 0;
  std::optional<double> slack, tns, pressure;
  double critical_path_ps = 0;
  bool settled = false;
  std::optional<Route_lack> lack;
  // An earlier run of the same command started production here, and its placement failed. With the very same options it fails again. With
  // others from the record of difficulties it may not.
  bool failed = false, doubtful = false;
  std::shared_ptr<const physical::Floorplan> seed;
  std::shared_ptr<const std::string> chunk_plan;
  Bank_metrics bank;
  bool ready = false;

  [[nodiscard]] bool lacks_room() const { return failed || doubtful || (lack && !lack->none()); }
  // Another start may do better. None makes room in a full core.
  [[nodiscard]] bool improvable() const { return failed || doubtful || (lacks_room() && !lack->full); }
};
// Whether the placement had better start from trial `t` than from `base`.
bool improves(const Trial& t, const Trial& base, const Options& options, double wire_margin, double slack_margin);
void promote_arrangement(const std::string& dir, const std::string& candidate, const std::string& backup);
void isolate_trial(Options& options);
struct Explore_scope {
  const std::function<void(bool)>& hook;
  explicit Explore_scope(const Options& options) : hook(options.arrangement_search_scope) {
    if (hook) {
      hook(true);
    }
  }
  ~Explore_scope() {
    if (hook) {
      hook(false);
    }
  }
};
Result place_single_frame(hhds::Graph& source, hhds::GraphLibrary& library, const Options& requested, const std::function<void()>& release_source,
                          bool& notify_after_stage, const Options* probe_source = nullptr);  // place.cpp
void limit_probe(Options& trial, const Options& source, int cap);  // learn.cpp
struct Learn_work {
  unsigned synthesis, placement, trial, limit;
};
Learn_work estimate_learning(const Options& options, const Learn_phase& phase, bool macros);

struct Tie_cell {
  liberty::Constant_cell cell;
  std::string output;
  double area = 0;
  bool flipless = false;  // no LEF SYMMETRY X: cannot sit in an FS row
};
struct Endpoint {
  Name instance, pin;
  int constant = -1;
  friend bool operator==(const Endpoint&, const Endpoint&) = default;
  friend bool operator<(const Endpoint& a, const Endpoint& b) { return std::tie(a.constant, a.instance, a.pin) < std::tie(b.constant, b.instance, b.pin); }
  std::string label() const { return ph::connection_label(instance, pin); }
};
// Lower wiring by demand. The placed graph retains its bus interfaces and pure
// wiring nodes; only physical endpoints enter the placer's array model.
class Resolver {
  std::map<std::pair<uint64_t, int>, Endpoint> memo;
  std::set<std::pair<uint64_t, int>> busy;
  absl::flat_hash_map<uint64_t, std::vector<gu::Concat_lane>> concat_lanes;
  // Distinct unknown constant bits tied low: a top output's driver is resolved twice (the net,
  // then the rewrite to its tie cell), so count the (driver, bit) once, not each lookup.
  std::set<std::pair<uint64_t, int>> tied_unknown;
  const ph::Technology& tech;
  const std::map<uint64_t, std::string>& memories;
  bool unknown_as_zero;

public:
  // unknown_as_zero: tie an unknown constant bit low (a legal refinement of a don't-care)
  // instead of refusing the net; the number of bits tied this way is unknown_tied().
  explicit Resolver(const ph::Technology& t, const std::map<uint64_t, std::string>& m, bool unknown_zero = false)
      : tech(t), memories(m), unknown_as_zero(unknown_zero) {}
  size_t unknown_tied() const { return tied_unknown.size(); }
  Endpoint bit(Pin p, int b, int depth = 0) {
    if (p.is_invalid() || b < 0) {
      throw std::runtime_error("invalid physical wiring operand");
    }
    if (depth > 4096) {
      throw std::runtime_error("physical wiring depth exceeds 4096");
    }
    if (p.is_const()) {
      const auto& c = gu::const_of(p);
      if (c.unknown_bit_test(b)) {
        if (!unknown_as_zero) {
          throw std::runtime_error("physical net has an unknown constant (synth.place.unknown_const=zero ties it low)");
        }
        tied_unknown.emplace(static_cast<uint64_t>(p.get_debug_pid()), b);
        return {{}, {}, 0};
      }
      return {{}, {}, c.bit_test(b) ? 1 : 0};
    }
    auto key = std::pair{static_cast<uint64_t>(p.get_debug_pid()), b};
    if (auto it = memo.find(key); it != memo.end()) {
      return it->second;
    }
    if (!busy.insert(key).second) {
      throw std::runtime_error("cycle in physical wiring aliases");
    }
    auto n = p.get_master_node();
    auto input = [&](std::string_view name, int which) {
      const auto driver = gu::get_driver_of_sink_name(n, name);
      if (driver.is_invalid()) {
        throw std::runtime_error(std::format("invalid physical wiring operand: {} input {} of {} is undriven",
                                             gu::type_op_of(n) == Ntype_op::Sub ? "instance" : "wiring node", name, gu::debug_name(n)));
      }
      return bit(driver, which, depth + 1);
    };
    Endpoint out;
    if (n.is_input_node()) {
      const auto io = n.get_graph()->get_io();
      const auto name = std::string(p.get_pin_name());
      const auto width = std::max(1, static_cast<int>(io->get_bits(name)));
      if (b >= width) {
        out = gu::is_unsign(p) ? Endpoint{{}, {}, 0} : Endpoint{"PIN", bit_name(name, width, width - 1), -1};
      } else {
        out = {"PIN", bit_name(name, width, b), -1};
      }
    } else if (memories.contains(n.get_debug_nid())) {
      // The proxy only has pins below the read width; extend past it like the
      // generic branch (a signed pin repeats its MSB).
      const int width = std::max(1, gu::bits_of(p));
      if (b >= width) {
        out = gu::is_unsign(p) ? Endpoint{{}, {}, 0} : bit(p, width - 1, depth + 1);
      } else {
        out = {std::string(n.get_name()), memory_pin(p.get_port_id(), b, true), -1};
      }
    } else if (auto io = n.get_subnode_io(); io && tech.macros.contains(std::string(io->get_name()))) {
      const auto& macro = tech.macros.at(std::string(io->get_name()));
      auto name = pin_name(p);
      if (macro.pins.contains(name)) {
        if (b == 0) {
          out = {std::string(n.get_name()), name, -1};
        } else {
          out.constant = 0;  // scalar physical cell outputs are zero-extended
        }
      } else {
        name = std::format("{}[{}]", name, b);
        if (!macro.pins.contains(name)) {
          throw std::runtime_error("LEF output pin not found: " + std::string(io->get_name()) + "/" + name + " (instance " + std::string(n.get_name()) + ")");
        }
        out = {std::string(n.get_name()), name, -1};
      }
    } else {
      const auto op = gu::type_op_of(n);
      const int width = std::max(1, gu::bits_of(p));
      if (b >= width) {
        // Bits past the declared width extend the value; a signed pin repeats its
        // MSB (the op-specific indexing below would read an unrelated operand bit).
        out = gu::is_unsign(p) ? Endpoint{{}, {}, 0} : bit(p, width - 1, depth + 1);
      } else if (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask) {
        const auto range = gu::bit_range(n);
        if (!range) {
          throw std::runtime_error("nonconstant physical bit range");
        }
        if (op == Ntype_op::Get_mask) {
          out = input("a", b + range->first);
        } else {
          out = b >= range->first && b < range->second ? input("value", b - range->first) : input("a", b);
        }
      } else if (op == Ntype_op::Concat) {
        // A wide physical bus resolves every bit. Decode its operand table
        // once, and look up the owning lane by its descending bit offset.
        auto [cached, inserted] = concat_lanes.try_emplace(n.get_debug_nid());
        auto& lanes = cached->second;
        if (inserted) {
          lanes = gu::concat_lanes(n);
        }
        if (lanes.empty()) {
          throw std::runtime_error("malformed physical concat");
        }
        out.constant = 0;
        const auto lane = std::lower_bound(lanes.begin(), lanes.end(), b, [](const auto& item, int bit) { return item.offset > bit; });
        if (lane != lanes.end() && b - lane->offset < lane->width) {
          out = bit(lane->value, b - lane->offset, depth + 1);
        }
      } else if (op == Ntype_op::Or || op == Ntype_op::And) {
        out.constant = op == Ntype_op::Or ? 0 : 1;
        std::vector<Pin> operands;
        for (auto sink : n.inp_sorted_pins()) {
          for (auto driver : sink.get_driver_pins()) {
            operands.push_back(driver);
          }
        }
        for (auto operand : operands) {
          const auto v = bit(operand, b, depth + 1);
          if (v.constant == (op == Ntype_op::Or ? 1 : 0)) {
            out = v;
            break;
          }
          if (v.constant >= 0) {
            continue;
          }
          if (out.constant < 0 && out != v) {
            throw std::runtime_error("unmapped Boolean operation in physical netlist");
          }
          out = v;
        }
      } else if (op == Ntype_op::SHL || op == Ntype_op::SRA || op == Ntype_op::Sext) {
        const auto value = gu::get_driver_of_sink_name(n, "a");
        const auto amount = gu::get_driver_of_sink_name(n, "b");
        if (!amount.is_const() || !gu::const_of(amount).is_just_i64()) {
          throw std::runtime_error("unmapped shift in physical netlist");
        }
        const auto shift = gu::const_of(amount).to_just_i64();
        if (shift < 0 || shift > std::numeric_limits<int>::max() - b) {
          throw std::runtime_error("invalid physical shift");
        }
        if (op == Ntype_op::SHL) {
          out = b < shift ? Endpoint{{}, {}, 0} : bit(value, b - static_cast<int>(shift), depth + 1);
        } else if (op == Ntype_op::SRA) {
          out = bit(value, b + static_cast<int>(shift), depth + 1);
        } else {
          out = bit(value, std::min(b, static_cast<int>(shift)), depth + 1);
        }
      } else {
        throw std::runtime_error("physical placement requires mapped cells; found " + std::string(Ntype::get_name(op)) + " '" + std::string(n.get_name())
                                 + "'");
      }
    }
    busy.erase(key);
    memo.emplace(key, out);
    return out;
  }
};
struct Cell {
  Node node;
  Name name, macro, block;
  Ann_place place;
  bool locked = false;
};
struct FloorplanPorts {
  color::Floorplan_kind kind = color::Floorplan_kind::logic;
  bool input_allowlist = false;
  bool constant = false;
  std::set<std::string> data, controls;
};
struct Input_row_frame {
  std::vector<ph::Row> rows;
  std::vector<ph::Placement_blockage> blockages;
  std::vector<ph::Rect> routing_gaps;
  std::vector<ph::Component> physical_cells;
};
struct View;
struct Density_study {
  // Previous wins use local fingerprints. Only the first solve translates
  // them to current IDs. Its measured alternatives share that starting map.
  std::map<std::string, double> prior, initial;
  std::vector<Density_color> colors;
  std::vector<Density_group> groups;
  std::vector<uint64_t> keys;
  absl::flat_hash_map<Name, int> members;
  bool sample_route = false;  // members then holds only the stratified sample
  // In a plan of one chunk too, every trial starts its cells in the reservations of their colors, so that the trials differ in these alone.
  // Else only a trial with other densities does. The cells of the others start freely, which gives shorter wires.
  bool in_reservations = false;
  void identify(const View&, const Options&, const Chunk_model&, std::span<const int> owner);
  void collect(const View&, const Options&, const Chunk_model&, const Chunk_plan&, std::span<const int> owner);
  bool match_sample(std::span<const size_t> counts, bool control);
};
std::optional<dp::Result> place_ware_macros(View& v, const dp::Options& control, const Options& options);

struct View {
  std::shared_ptr<Calibration> calibration;
  double macro_reserve = 0;
  // Physical hyperedges with no unique source. The first endpoint is an
  // array key only. Directed timing is unavailable on these input designs.
  std::set<Endpoint> undirected_edges;
  std::map<std::string, std::string, std::less<>> external_macro_names;
  Prects_library prects;
  Prects_networks ignored;
  std::set<Name> crossing_pins;
  std::vector<size_t> crossing_nets;
  double crossing_weight = 1;
  std::shared_ptr<const Technology> anchor_technology;
  std::set<size_t> discrete_gate_nets;
  // (gate node, latch node) of each discrete clock gate: the two pins a source keeps at their fork.
  std::vector<std::pair<int, int>> discrete_gate_pairs;
  dp::Design design;
  bool hierarchy_snap = false;
  bool wished_rows = false;  // route handoff: a position outside the rows is brought to the nearest row
  bool native_orientations = false;
  bool clock_tree_nets = false;  // options.clock_tree_nets
  unsigned mapped_clock_leaf_fanout = 0;
  bool align_macros = false;
  bool global_macro_alignment = false;
  bool centroids = false;
  double cohesion_pull = 0;  // options.cohesion: the pull of the color centroids
  size_t color_groups = 0;   // leading design.cohesion_groups that are color centroids
  // The centroid records the stage compiled (authored and generated, not colors), by id with their node members, for the GUI.
  std::vector<std::pair<std::string, std::vector<int>>> centroid_view;
  bool color_centroids = false;
  bool placement_colors = false;
  bool memory_colors = false;
  double color_maximum = 30000;
  double color_minimum = 0;
  std::map<std::string, FloorplanPorts> fp_ports;
  color::Floorplan_coloring fp_coloring;
  size_t hierarchy_centroids = 0;
  std::optional<std::vector<dp::CentroidGroup>> frozen_centroids;
  size_t frozen_hierarchy_centroids = 0;
  std::vector<std::vector<std::string>> frozen_members;
  std::vector<std::string> frozen_color_names;
  std::map<std::string, int> frozen_placement_owner;
  double centroid_minimum = 2000;
  int centroid_min_copies = 4;
  int centroid_min_macros = 2;
  int64_t halo_x = 0, halo_y = 0;
  gcell::Macro_halos macro_halos;
  int64_t channel_x = 0, channel_y = 0;  // macro-to-macro clear spacing, DBU
  // macro.pdn: the strategy's macro rules (unset: off or no strategy), the strap origin override (DBU), whether
  // edges snap onto the strap lattice, and how often the alignment had to fall back to routing tracks alone.
  std::optional<Pg_macro_rules> pdn_rules;
  std::optional<std::array<int64_t, 2>> pdn_origin;
  bool pdn_align = false;
  mutable int64_t pdn_alignments = 0, pdn_fallbacks = 0;  // diagnostics only
  // macro.pdn levels this placement may use, strongest first (auto: gap, align, off with equal channels merged;
  // gap/align/off: that level alone), the one in use (channel_x/y, pdn_align follow it), whether it was chosen
  // (make_arrays picks it once the core is known) and every level tried, for QoR.
  struct Pdn_level {
    Pg_macro_level level = Pg_macro_level::off;
    int64_t channel_x = 0, channel_y = 0;
  };
  struct Pdn_attempt {
    Pg_macro_level level = Pg_macro_level::off;
    int64_t channel_x = 0, channel_y = 0;
    std::string result;  // infeasible | legalization_failed | used | frame
  };
  std::vector<Pdn_level> pdn_ladder;
  size_t pdn_level = 0;
  bool pdn_selected = false;
  std::vector<Pdn_attempt> pdn_attempts;
  // macro.edge_snap: resolved sliver limits (DBU, 0 = off) and what the snap did over the stage.
  int64_t edge_snap_x = 0, edge_snap_y = 0;
  bool sliver_snap = false;  // macro.slivers (Edge_snap_limits::slivers)
  Off_track_macros off_track_macros;  // macro.fixed_access=any: the macros that the given floorplan fixed
  // macro.row_strip: core-edge clearance of a macro face with signal pins (Edge_snap_limits::pin_edge_x/y; 0: halo)
  int64_t pin_edge_x = 0, pin_edge_y = 0;
  // Native padding of a movable hard macro per side while macros are planned: the halo, or half the macro channel
  // rounded up to sites/rows when that is larger, so the native macro legalizer already keeps the channel.
  int64_t plan_pad_x = 0, plan_pad_y = 0;
  int64_t edge_snap_moved = 0, edge_snap_moves = 0, edge_snap_distance = 0;
  // macro.dead_space collapse over the stage: the first measurement, the last one, and the moves in between.
  std::optional<Dead_space_collapse_report> dead_space_collapse;
  // macro.refine.rounds: one record per GP burst + macro re-legalization round.
  struct Refine_round {
    int iterations = 0;
    double hpwl = 0, overflow = 0, density_weight = 0;
    int64_t dead_area = -1, macro_displacement = 0, moved_macros = 0;
    bool rejected = false;  // the round lost wirelength and was undone
  };
  std::vector<Refine_round> refine_rounds;
  std::map<Endpoint, Bus_bit> bus_names;
  std::string chunk_results;
  std::vector<Name> chunk_learned;                // local macro and flop starts, stable across node reordering
  std::shared_ptr<const std::string> chunk_plan;  // shared with subsequent GUI scenes and the final metadata bundle
  std::shared_ptr<const Clock_chunk_homes> chunk_homes;                     // parse once per plan, including across timing snapshots
  std::map<std::string, std::vector<Chunk_box>, std::less<>> home_windows;  // maximal rectangles inside stepped regions
  absl::flat_hash_map<Name, std::string> inferred_chunk_owners;             // uncolored cells inserted after partitioning
  void set_chunk_plan(std::shared_ptr<const std::string> plan);
  bool partitioned() const { return chunk_homes && chunk_homes->regions.size() > 1; }
  ph::Floorplan fp;
  // Solver rows span a rectangle; exports retain the imported row segments.
  std::shared_ptr<const Input_row_frame> original_row_frame;
  std::vector<std::string> io_buses;
  std::vector<int> io_bits;
  std::vector<Cell> cells;
  // A representative cell indexes macro-stage reports after expansion.
  struct Ware_macro {
    std::string name;
    int snap_class, align_class;
    double width, height;
  };
  std::map<int, Ware_macro> ware_macros;
  size_t terminal_begin = 0;  // after cells and placement-only mask geometry
  std::set<std::string> constant_masters;
  // Constant loads without a tie cell: the library has none, or it comes later. Keep their values out of the
  // placement nets and export one single-pin DEF net per load for logical reconstruction.
  std::map<Endpoint, int> logical_ties;
  std::vector<Endpoint> pins;
  std::shared_ptr<const Rc_layout> rc_layout;
  std::vector<uint64_t> rc_pin_types;
  std::vector<Endpoint> drivers;
  std::map<Endpoint, std::vector<Endpoint>> nets;
  absl::flat_hash_map<Name, size_t> terminal;
  absl::flat_hash_map<Name, size_t> cell;
  std::map<std::string, double> weights;
  std::map<Name, Name> cohesion_owners;
};
struct Geometry_view {
  const View& view;
  const dp::Design& design;
  bool solver_positions;
  const ph::Technology* legal_technology = nullptr;

  Geometry_view(const View& v) : view(v), design(v.design), solver_positions(false) {}
  Geometry_view(const View& v, const dp::Design& physical) : view(v), design(physical), solver_positions(true) {}
  Geometry_view(const View& v, const dp::Design& physical, const ph::Technology& tech)
      : view(v), design(physical), solver_positions(true), legal_technology(&tech) {}

  Ann_place pose(size_t index) const;
  std::pair<double, double> pin_offset(size_t pin) const;
  std::pair<double, double> pin_position(size_t pin, std::pair<double, double> offset) const;
};
// The wire trees of the nets of a placement view as numbers, for a ranker that never needs them as strings. The identity
// (which pins are on which tree, by label) is built once, while the view keeps its connectivity; each call then only
// updates segment lengths and rebuilds trees that outgrow their movement or stretch bounds.
struct Tree_cache {
  std::shared_ptr<const timing::fast::Tree_topology> topology;
  std::shared_ptr<ph::Parasitics> skeleton;  // one net per tree, driver label only
  std::vector<Moving_steiner_net> nets;
  std::vector<uint32_t> tree_net;  // the view's net index of each tree
};
struct CacheInfo {
  size_t reused = 0, changed = 0;
  bool hit = false;
};
struct Eco_trace {
  std::string name, master;
  Ann_place seed, chosen;
  size_t row = 0, order = 0;
  int64_t gap_lo = 0, gap_hi = 0;
};
struct Eco_stats {
  bool used = false;
  bool single_cell = false;
  bool released_locks = false;  // whole-core retry made cache-reused cells movable
  unsigned attempts = 0, moved = 0;
  double max_displacement_um = 0;
  ph::Rect window;
  std::vector<Eco_trace> trace;
  size_t connectivity_nets = 0, connectivity_pins = 0, candidate_sites = 0, candidate_rows = 0;
  double connectivity_seconds = 0;
};
struct Gui_map_env {
  // the region mesh the page draws ("regions"): its options, the fixed macros and the IO terminals it is cut around
  Region_options region;
  std::vector<int> region_macros;
  std::vector<Region_io> region_ios;
  double dbu = 1;
  double ch = 1, cv = 1;
  std::function<void()> init;
  int bins = 32, degree = 40, accuracy = 3;
};
// GUI measurements and diagnostic observers borrow the placement graph. Timing
// validates graph annotations against RC, so restore the caller's exact poses
// (including absent annotations) even when extraction or evaluation fails.
struct Scoped_poses {
  std::vector<std::pair<Node, std::optional<Ann_place>>> poses;
  ~Scoped_poses() {
    for (auto& [node, pose] : poses) {
      if (pose) {
        node.attr(attrs::place).set(*pose);
      } else {
        node.attr(attrs::place).del();
      }
    }
  }
};
// An object that keeps its place while a macro looks for one: its cell and origin (DBU).
struct Macro_keepout {
  size_t cell;
  int64_t x, y;
};

std::array<std::optional<Tie_cell>, 2> find_tie_cells(const Options& options, const ph::Technology& tech, const std::string& site_name);  // place.cpp
ph::Floorplan blockage_frame(const View& v, bool routing = false);                                                                        // place.cpp
void snapshot_frame(ph::Floorplan& frame, const Geometry_view& geometry);                                                                 // place.cpp
void make_arrays(View& v, const ph::Technology& tech);                                                                                    // place.cpp
Dead_space_limits dead_space_limits(const View& v, const ph::Technology& tech, const dp::Design& physical, const Dead_space_options& o);  // place.cpp
bool apply_row_orientation(Cell& c, const ph::Technology& tech, Orientation row);                                                         // place.cpp
void capture(View& v, const ph::Technology& tech, bool full);                                                                             // place.cpp
std::shared_ptr<const Input_row_frame> prepare_rows(const ph::Technology& tech, ph::Floorplan& fp, std::vector<ph::Component> physical_cells = {});
void warn_pins_off_tracks(const View&, const ph::Technology&, std::string_view route_layers);                                             // place_io.cpp
void warn_macros_off_tracks(const View&, const ph::Technology&);                                                                          // place_io.cpp
std::vector<Io_slot> available_io_slots(const View&, const ph::Technology&, const Options&);
void assign_io(View& v, const ph::Technology& tech, const Options& options, bool preserve_seed_order = false);                            // place_io.cpp
Net_wire_rc placement_wire_rc(const View& view, const dp::Design& design, const ph::Technology& tech, const Options& options);            // place_rc.cpp
std::shared_ptr<ph::Parasitics> estimate_rc(const Geometry_view& geometry, const ph::Technology& tech, const Options& options, ph::Pin_locations* pin_locations,
                                            Rc_cache* cache = nullptr, Rc_reuse_stats* reuse = nullptr, bool provenance = true);  // place_rc.cpp
// estimate_rc with options.full taken as false (the partial RC of a GP checkpoint), without a copy of the options.
std::shared_ptr<ph::Parasitics> estimate_partial_rc(const Geometry_view& geometry, const ph::Technology& tech, const Options& options,
                                                    ph::Pin_locations* pin_locations, Rc_cache* cache = nullptr, Rc_reuse_stats* reuse = nullptr,
                                                    bool provenance = true);                                                      // place_rc.cpp
std::shared_ptr<Tree_cache> make_tree_cache(const Geometry_view& geometry);                                                       // place_rc.cpp
timing::fast::Wire_trees estimate_wire_trees(const Geometry_view& geometry, const ph::Technology& tech, const Options& options, Tree_cache& cache,
                                             ph::Parasitics* named, ph::Pin_locations* pin_locations, const Timing_feedback& previous);  // place_rc.cpp
void record_poses(ph::Parasitics& rc, const Geometry_view& geometry);                                                                    // place_rc.cpp
std::map<std::string, uint64_t> block_hashes(const View& v);                                                                             // gp_cache.cpp
CacheInfo restore_cache(View& v, const ph::Technology& tech, const std::string& path, const std::string& environment,
                        const std::map<std::string, uint64_t>& hashes);                                                  // gp_cache.cpp
bool eco_dirty(const std::map<std::string, const ph::Component*>& reference, const Cell& c);                             // place_eco.cpp
void spread_wished_edits(View& v, const ph::Technology& tech, const ph::Floorplan& reference, const std::vector<std::string>& changed,
                         double density);  // place_eco.cpp
bool legalize_edits(View& v, const ph::Technology& tech, const ph::Floorplan& reference, const std::vector<std::string>& forced, Eco_stats& stats,
                    const std::vector<std::string>& trace_cells, double connectivity_weight, unsigned multirow_padding_sites = 0);         // place_eco.cpp
std::shared_ptr<const gui::Scene> gui_scene(const View& v, const ph::Technology& tech, const std::string& phase, const Options& options);  // place_gui.cpp
gui::Grid gui_map(const std::string& kind, const dp::Design& base, const double* x, const double* y, size_t n, const Gui_map_env& env);    // place_gui.cpp
gui::Timing_provider gui_timing_provider(const View* v, const ph::Technology* tech, const Options* options, const Result* result, const dp::Design* base,
                                         const double* x, const double* y, size_t n, const Gui_map_env* env = nullptr);  // place_gui.cpp
gui::Legalizer gui_legalizer(const View& view, const ph::Technology& tech, const Options& options);                      // place_gui.cpp
std::optional<std::pair<int64_t, int64_t>> nearest_legal_macro_pose(const View& v, const ph::Technology& tech, const dp::Design& design, size_t self, double wx,
                                                                    double wy, int64_t hx, int64_t hy, const std::vector<Macro_keepout>& keep, bool complete,
                                                                    std::string& why,
                                                                    const std::vector<std::array<double, 4>>* regions = nullptr);  // place.cpp
// One home per physical cell, borrowing its text from homes. Masks have no owner.
std::vector<std::string_view> chunk_membership(const View& v, const Clock_chunk_homes& homes);
std::vector<std::string_view> chunk_membership(View& v, const Clock_chunk_homes& homes);
std::vector<Chunk_regions> chunk_regions(const View& v, const Clock_chunk_homes& homes, const ph::Floorplan& frame);
std::vector<Chunk_box> chunk_windows(Chunk_regions regions);
std::optional<dp::PositionBox> chunk_fence_box(const View& v, const Clock_chunk_homes& homes, size_t i, std::string_view home = {});  // place_gui.cpp
std::vector<Macro_keepout> placed_keepouts(const View& v, size_t self);                                                            // place.cpp
std::shared_ptr<Gui_map_env> gui_map_environment(const View& v, const ph::Technology& tech, const Options& options,
                                                 const dp::Options& control);  // place_gui.cpp
void gui_scoped_repair(const gui::Edits& edits, const View& baseline, const dp::Design& physical, const ph::Technology& tech, const Options& options,
                       const Result& source, const Gui_map_env& env);  // place_gui.cpp
void gui_attach(dp::Options& control, const Options& options, View& v, const ph::Technology& tech, const Result& result, const std::string& phase,
                gui::Intent_provider intent = {});  // place_gui.cpp
dp::Result local_place(View& v, const ph::Technology& tech, const Options& options, const ph::Floorplan& reference, const std::vector<std::string>& forced,
                       Eco_stats& stats, const ph::Rect* window_hint = nullptr, const std::map<std::string, std::pair<double, double>>* held = nullptr,
                       bool strict_window = false);  // place_eco.cpp
void gui_edit_mode(View& v, const ph::Technology& tech, const Options& options, const Result& result, const std::function<std::vector<int>()>& macros,
                   const std::function<std::vector<Region_io>()>& ios);                                                                  // place_gui.cpp
void save_cache(const View& v, const std::string& path, const std::string& environment, const std::map<std::string, uint64_t>& hashes);  // gp_cache.cpp

// GP accepts continuous drag coordinates; the row legalizer can hold a standard
// cell exactly only at a site. Otherwise it packs the cell from its GP origin.
void gui_legalization_holds(dp::Design& physical, const auto& pins) {
  physical.node_legalize_fixed.clear();
  const auto on_grid = [](double coordinate, double origin, double pitch) {
    const double sites = (coordinate - origin) / pitch;
    return std::abs(sites - std::round(sites)) < 1e-6;
  };
  for (const auto& p : pins) {
    const auto& l = physical.layout;
    // A standard-cell drag may stop between sites. Keep the requested GP
    // origin as the legalizer's input and let it choose an available row.
    if ((physical.node_macro.empty() || !physical.node_macro.at(p.node)) && (!on_grid(p.x, l.xl, l.site_width) || !on_grid(p.y, l.yl, l.row_height))) {
      continue;
    }
    if (physical.node_legalize_fixed.empty()) {
      physical.node_legalize_fixed.resize(physical.node_x.size());
    }
    physical.node_legalize_fixed.at(p.node) = 1;
  }
}

}  // namespace place_impl
using namespace place_impl;
}  // namespace livehd::placement
