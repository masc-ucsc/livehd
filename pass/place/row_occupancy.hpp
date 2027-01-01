// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string_view>
#include <vector>

#include "capacity_bins.hpp"
#include "inou/lefdef/physical.hpp"
#include "macro_halo.hpp"

namespace livehd::placement {
// Bounds on legal lower-left coordinates, shared by the single- and
// multi-row packers. Rectangles may collapse to a single row or site.
struct Terminal_legalize_domain {
  bool hold = false;                      // retain the complete input pose and status
  std::optional<physical::Rect> origins;  // inclusive outer search bounds
  std::vector<physical::Rect> regions{};  // exact union for a nonrectangular home
  bool allows(double x, double y) const {
    const auto inside = [&](const physical::Rect& b) { return x >= b.xl && x <= b.xh && y >= b.yl && y <= b.yh; };
    return (!origins || inside(*origins)) && (regions.empty() || std::ranges::any_of(regions, inside));
  }
};

// Row occupancy model shared by terminal legalization and the multi-row
// anchor packer: both build it with row_occupancy, so an obstacle or control
// rule cannot reach only one of them.

// Free sites of one placement row segment. `free` maps the first site of each
// free gap to one past its last; sites count `step` DBU from x.
struct Row_gaps {
  size_t source;  // index into Floorplan::rows
  int64_t x, y, step, height, count;
  std::map<int64_t, int64_t> free;
  std::optional<int64_t> prefix_top{};  // highest row top through this segment, set by row_gaps
};
// DBU rectangle of sites [lo, hi) of a row.
inline physical::Rect gap_rect(const Row_gaps& r, int64_t lo, int64_t hi) {
  return {double(r.x + lo * r.step), double(r.y), double(r.x + hi * r.step), double(r.y + r.height)};
}
// Hull of every free gap.
physical::Rect gaps_extent(const std::vector<Row_gaps>&);
// Remove sites [lo, hi) from a gap map.
void subtract_gaps(std::map<int64_t, int64_t>& gaps, int64_t lo, int64_t hi);
// Occupied cells and hard blockages are excluded. An incomplete placement has no available rows.
std::vector<Row_gaps> unoccupied_rows(const physical::Technology&, const physical::Floorplan&, unsigned padding_sites = 0, int64_t halo_x_dbu = 0,
                                      int64_t halo_y_dbu = 0);
// Closest compatible free site to a requested lower-left corner (DBU).
std::optional<Ann_place> closest_free_site(const physical::Floorplan&, const std::vector<Row_gaps>&, const physical::Macro&, double x, double y,
                                           unsigned padding_sites = 0);
// The frame's rows sorted by (y, x), each with one gap of the complete sites
// inside the die; rows without one are dropped. Throws std::invalid_argument,
// prefixed by owner, for unknown or non-contiguous sites, no usable row and
// overlapping rows.
std::vector<Row_gaps> row_gaps(const physical::Technology&, const physical::Floorplan&, std::string_view owner);
// Remove every site the rectangle overlaps from rows sorted by y.
void reserve_gaps(std::vector<Row_gaps>& rows, const physical::Rect&);

// Return the indices of new single-row cells whose wishes crossed the
// worker boundary. Project only these wishes, before estimating their RC.
std::vector<size_t> project_chunk_wishes(const physical::Technology&, physical::Floorplan&, size_t first_new);

// Fixed WELLTAP or SPACER: physical infrastructure, not logic.
bool fixed_physical_cell(const physical::Component&, const physical::Macro&);
// How the model treats a frame component. Soft placement masks are ignored.
// Non-CORE masters (hard masks included) and fixed physical cells are
// obstacles that remove row capacity. Other fixed CORE cells keep their sites
// and consume density; the remaining CORE cells are movable.
enum class Frame_role : uint8_t { ignored, obstacle, fixed_logic, movable };
Frame_role frame_role(const physical::Technology&, const physical::Component&);
// Sites an obstacle reserves: its footprint, plus the macro halo around a
// non-CORE master that is not a placement mask.
std::vector<physical::Rect> obstacle_rects(const physical::Technology&, const physical::Component&, int64_t halo_x_dbu, int64_t halo_y_dbu);
physical::Rect obstacle_rect(const physical::Technology&, const physical::Component&, int64_t halo_x_dbu, int64_t halo_y_dbu);
// Core area under the blockages and the rectangles, each spot counted once: the halos of neighbouring macros overlap, reach
// past the core and lie on the blockages around them.
double covered_area(const std::vector<physical::Placement_blockage>& blockages, const std::vector<physical::Rect>& rects, const physical::Rect& core);
// Sites a fixed CORE cell reserves: its footprint widened on both sides by
// padding sites of its master's SITE. Throws std::invalid_argument without one.
physical::Rect padded_rect(const physical::Technology&, const physical::Component&, unsigned padding_sites);

// Controls both passes share (synth.place.legalize.*): the bin grid and its
// hard density cap, the padding beside a fixed logic cell, the macro halos.
struct Occupancy_controls {
  unsigned bins_x = 64, bins_y = 64;
  double max_density = .8;
  unsigned padding_sites = 1;
  int64_t macro_halo_x_dbu = 0, macro_halo_y_dbu = 0;
  bool refine_patterns = false;  // only for callers checking child phase and orientation
  gcell::Macro_halos macro_halos{};
};
// The occupancy model of a frame.
struct Row_occupancy {
  std::vector<Row_gaps> rows;
  Capacity_bins grid;             // capacity: the free row area after obstacles; fixed logic deposited (after)
  std::vector<Frame_role> roles;  // by component
};
// row_gaps; obstacle_rect reserved for every obstacle; bin capacity summed
// from the free gaps (on_capacity(bin, row index, area) sees each piece);
// every fixed logic cell deposited and its padded_rect reserved; then, with
// hard_exclusions, the hard placement_exclusions reserved (they take sites,
// not capacity). Components must have known masters.
Row_occupancy row_occupancy(const physical::Technology&, const physical::Floorplan&, const Occupancy_controls&, std::string_view owner, bool hard_exclusions,
                            const std::function<void(size_t bin, size_t row, double area)>& on_capacity = {});
}  // namespace livehd::placement
