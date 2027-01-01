// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "chunk_memory.hpp"
#include "core/metadata.hpp"

namespace livehd::placement {
struct Chunk_plan_infeasible : std::runtime_error {
  using std::runtime_error::runtime_error;
};

using Chunk_box = std::array<double, 4>;  // xl, yl, xh, yh in DBU
// Prefer an escape track between neighboring cut pins. The intervening
// slots remain legal when a forced cut runs out of preferred slots.
inline constexpr int contact_track_stride = 2;
inline constexpr double contact_merge_fraction = .75;
// The cut pin allocator selects one crossing layer per edge direction.
// Keep track phase and the one-pitch clearance at both ends of the edge.
struct Chunk_contact_grid {
  struct Pattern {
    double start, step;
    int64_t count;
  };
  std::array<std::vector<Pattern>, 2> lines;
  double share = 1;
  double slots(int axis, double lo, double hi, double fallback_rate) const;
};
// Physical dimensions of an automatically generated placer domain.
struct Chunk_shape {
  static constexpr double adaptive_max_aspect = 8;
  double max_aspect = 4;
  std::array<double, 2> minimum{};
  bool fits(const Chunk_box& b) const {
    const double w = b[2] - b[0], h = b[3] - b[1];
    return w >= minimum[0] && h >= minimum[1] && std::min(w, h) > 0 && std::max(w, h) <= max_aspect * std::min(w, h);
  }
};

struct Chunk_object {
  std::string id, instance, module, local;
  bool macro = false;
  size_t cells = 0, pins = 0, nets = 0;
  double area = 0, width = 0, height = 0;
  std::optional<Chunk_box> fixed{};
  std::array<double, 2> worker_halo{};     // per-side clearance for a macro movable in its home
  std::array<double, 2> route_blockage{};  // fraction of preferred tracks blocked by this master
  bool worker_memory = false;              // Release the parent memory pose inside its assigned home.
  std::string color_id{};                  // Scoped synthesis color shared with logic or other macros, when present.
  Chunk_box macro_footprint(const Chunk_box& slot) const {
    const double x = std::round(slot[0] + .5 * std::max(0., slot[2] - slot[0] - width));
    const double y = std::round(slot[1] + .5 * std::max(0., slot[3] - slot[1] - height));
    return fixed.value_or(Chunk_box{x, y, x + width, y + height});
  }
};
struct Chunk_port {
  std::string net;
  std::array<double, 2> xy;
  size_t net_index = 0;
  std::string role{};  // Stable local interface only when identifiable across instances.
  size_t copy_source_net = SIZE_MAX;
  uint64_t endpoint_key = 0;  // Color/macro endpoints and terminal bounds, independent of density.
};
struct Interface_copy {
  std::string source, requested, orientation, matching;
  size_t matched = 0, source_ports = 0, target_ports = 0;
};
using Contact_taps = std::vector<std::pair<size_t, int>>;  // physical net ordinal, home
struct Fp_chunk {
  std::string id, partition, target_source;
  std::string implementation, implementation_mode;
  std::optional<Interface_copy> interface_copy;
  double target_aspect = 0;
  std::vector<int> objects;
  std::vector<Chunk_port> ports;
  Chunk_box box{};
  // Disjoint site-aligned slabs cover the stepped home. The original box remains its replay scaffold.
  std::vector<Chunk_box> region, exclusions;
  std::vector<Chunk_box> perimeter;  // axis, constant coordinate, low, high
  std::array<double, 2> project_port(std::array<double, 2> point) const;
  Chunk_box worker_box() const {
    auto b = box;
    for (const auto& r : region) {
      for (int k = 0; k < 2; ++k) {
        b[k] = std::min(b[k], r[k]);
        b[k + 2] = std::max(b[k + 2], r[k + 2]);
      }
    }
    return b;
  }
  uint64_t bytes = 0, allowance = 0;
  double density = 0, reserved = 0;
  std::optional<Chunk_box> reference_box;  // Disjoint pre-edit layout for replay.
  bool aspect_locked = false;
  double shared_dbu2 = 0, incident_hpwl = 0, longest_span = 0;
  Chunk_shape shape;
};
struct Chunk_overlap {
  int a, b;
  Chunk_box box;
};
struct Chunk_route_grid {
  static constexpr int bins = 16;
  Chunk_box frame{};
  std::array<std::array<double, 2>, bins * bins> load{};
  double peak_h = 0, peak_v = 0;
};
struct Chunk_family_summary {
  struct Member {
    std::string scope;
    size_t cells, macros, template_colors;
  };
  std::vector<Member> members;
  size_t glue_cells = 0, shared_color_uses = 0;
};
struct Chunk_plan {
  Chunk_family_summary repeated_family;
  std::vector<std::pair<double, std::vector<Chunk_box>>> shape_candidates;
  // Footprints before local seeding, in object order. Never derive the score from the winning placement.
  std::vector<Chunk_box> global_footprints;
  // Each fine tile survives coarsening intact, including its macro slots.
  struct Tile {
    std::vector<Chunk_box> pieces;
    std::vector<int> members;
  };
  std::vector<Tile> fine_tiles;
  size_t congested_merges = 0, contact_extensions = 0, congested_boundaries = 0;
  double initial_contact_pressure = 0, final_contact_pressure = 0;
  enum class Merge_order { compact, crossings, matching };
  struct Trial {
    size_t homes, peak_cells;
    double terminals, peak_pressure, score;
    Merge_order order = Merge_order::compact;
    double feedthroughs = 0;
    double estimated_crossings() const { return terminals / 2 + feedthroughs; }
    double preferred_pressure() const { return contact_track_stride * peak_pressure; }
  };
  std::vector<Trial> tile_trials;
  double fine_overlap = 0, selected_overlap = 0;
  Chunk_route_grid route;
  std::vector<Chunk_overlap> overlaps;
  unsigned overlap_cycles = 0;
  std::map<size_t, Chunk_box> fixed_contacts;
  size_t crossing_nets = 0;
  double center_hpwl = 0, port_hpwl = 0;  // Includes external block terminals.
  unsigned pin_sweeps = 0;
  bool pins_converged = false;
  bool learned_ports_restored = false;
  size_t retained_nets = 0;  // Unchanged interfaces carried across a density trial.
  Chunk_predictor predictor;
  Memory_counts counts{};
  std::vector<Fp_chunk> chunks;
  bool macro_islands = false;
  bool core_cut = false;         // the walls came first, around fixed macros that they may cross
  std::vector<Chunk_box> seeds;  // color working areas and independent macro slots
  std::vector<double> density;
  std::vector<std::string> density_source;
  std::vector<int> home;
  uint64_t budget = 0, input_key = 0;
  std::array<double, 2> pitch{};
  uint64_t route_workspace(const Chunk_box& b, size_t cells, size_t incidences) const {
    return predictor.route_workspace(cells, incidences, (b[2] - b[0]) / pitch[0] * ((b[3] - b[1]) / pitch[1]));
  }
};
class Chunk_model {
  std::map<std::pair<bool, std::string>, int> index;
  struct Edge {
    std::vector<int> nodes;
    std::optional<std::array<double, 2>> terminal;
    std::string name;
    size_t net_index;
    std::optional<Chunk_box> terminal_bounds;
  };
  std::vector<Edge> edges;
  // Pre-tree clocks and other masked nets still need physical tracks on a cut.
  std::map<std::vector<int>, unsigned> routing_only;
  size_t net_count = 0;
  std::optional<Chunk_plan> plan_with(Chunk_box core, double site, double row, uint64_t budget, double density, const metadata::Bundle* input,
                                      const std::string& design, const Chunk_predictor& predictor, bool only_saved) const;

public:
  std::map<std::vector<int>, unsigned> shared_nets(bool include_routing = false) const;
  int target_homes = 0;
  double learn_work = 0;  // Fraction of the placement work available to probe the tile hierarchy.
  unsigned shape_rank = 0;
  double area_weight = 0;
  double flop_span_dbu = 0;  // Positive selects adaptive bounds. A flop equivalent is a square of this side.
  struct Routing_pattern {
    std::string layer;
    int axis;
    double start, step;
    int64_t count;
  };
  std::vector<Routing_pattern> routing_patterns;
  bool spread = false;
  double signal_pitch_dbu = 0;
  double contact_tracks_per_dbu = 0;  // One preferred layer per boundary orientation.
  Chunk_contact_grid contact_grid;
  std::map<size_t, std::pair<std::string, int>> bus_bits;
  double track_pitch = 0;
  std::array<double, 2> tracks_per_dbu{};
  bool repeated_scopes = false;
  bool auto_scopes = false;  // Consider siblings for a split, keeping the single-home control when it fits.
  bool pack_scopes = false;  // group whole colors and macros across instance boundaries up to the worker budget
  bool connectivity = true;
  bool replay_learned_ports = false;  // Production handoff only. Ordinary plan replay recomputes contacts.
  bool release_memory = false;        // The jobs of the homes place their own memories, wherever the parent fixed them.
  // Trial targets use the normalized member IDs. Authored guidance takes
  // precedence. The prior single plan record supplies compatible pins only.
  std::map<std::string, double> learned_density;
  std::shared_ptr<const std::string> prior_chunk_plan;
  std::vector<Chunk_object> objects;
  // A macro that no home can take along: it keeps the position it came with.
  bool obstacle(const Chunk_object& o) const { return o.macro && o.fixed && !(release_memory && o.worker_memory); }
  // Only mapped floorplans can identify the full set of physical pins on a cut.
  // Materialize keys on demand, never while planning a color-only design.
  std::function<std::vector<std::string>(const Chunk_plan&, const Contact_taps&)> contact_keys;
  // Every participating physical cell is counted once. A macro is its own object.
  int cell(std::string id, std::string instance, std::string module, bool macro, double w, double h, std::optional<Chunk_box> fixed = {});
  // Direct mapper/benchmark input: all internal cells, pin and net incidences of one color
  // are accounted for in one record. Add its cross-color edges separately with net().
  int add_summary(Chunk_object object);
  void add_member(int object, double w, double h, std::optional<Chunk_box> fixed);
  void net(std::vector<int>& pins, bool place, std::optional<std::array<double, 2>> terminal = {}, std::string_view name = {},
           std::optional<Chunk_box> terminal_bounds = {}, bool routed = false);
  Chunk_plan plan(Chunk_box core, double site, double row, uint64_t budget, double density, const metadata::Bundle* guidance, const std::string& design,
                  const Chunk_predictor& predictor = {}) const;
  rapidjson::Document record(const Chunk_plan&, const std::string& design) const;
};
inline constexpr char chunk_guidance_class[] = "livehd.placement.chunk_guidance";
inline constexpr char chunk_plan_class[] = "livehd.placement.chunk_plan";
}  // namespace livehd::placement
