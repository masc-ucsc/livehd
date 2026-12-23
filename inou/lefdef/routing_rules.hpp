// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <functional>
#include <span>

#include "physical.hpp"

namespace livehd::physical {
struct Rule_check {
  bool        legal = false;
  std::string reason;
};
// Half-length of the shortest grid-centered wire of this width (at least a
// square) that meets the minimum area, rounded up to the manufacturing grid.
inline double min_area_half_length(double width, double area, double grid) {
  return std::ceil(std::max(width, area / width) / (2 * grid)) * grid;
}
// Rectangular metal primitives for the signal-routing oracle. Coordinates are
// integer DEF DBU. These checks do not certify a net: connectivity, vias, track
// access and the union of touching same-net shapes are separate obligations.
// Unsupported rules fail closed, including extension properties not yet modeled.
// Compile LEF58 statements that feed the same native rule model as classic LEF.
bool       compile_lef58_metal_property(Metal_rules&, const std::string& name, const std::string& value);
Rule_check check_metal_rectangle(const Technology&, int64_t dbu, const Shape&);
// Check spacing between two different-net metal rectangles on the same layer.
// Rules conditional on context use a conservative upper bound when checking
// only this pair (e.g. EOL parallel-edge conditions).
Rule_check check_metal_spacing(const Technology&, int64_t dbu, const Shape&, const Shape&);
// Check routed wires and via pieces against explicit LEF PORT spacing/width overrides
// at their final placements. The callback receives the routed net and the pin's net.
void       check_routed_pin_rules(const Technology&, const Floorplan&,
                                  const std::function<void(const Shape&, const std::string&, const std::string&)>& violation);
// Bounding boxes of holes strictly smaller than the given area in a single net/layer's rectangle union (DBU squared).
std::vector<Rect> small_enclosed_areas(std::span<const Rect> metal, long double minimum);
// Exterior edges of one owner's metal union. With a query, keep only
// edges overlapping a corresponding side of that rectangle.
struct Rect_edge {
  bool vertical, positive;
  double coordinate, lo, hi;
};
std::vector<Rect_edge> exposed_edges(const std::string& layer, std::span<const Shape> shapes, const Rect* query = nullptr);
// Exact geometric coverage for an explicit contour context. Query and all
// same-layer context rectangles must be nonempty integral DBU rectangles; an
// empty context fails. Other layers are ignored. This does not prove ownership,
// manufacturing rules or electrical connectivity.
Rule_check check_metal_union_context(const Shape& query, std::span<const Shape> context);
// Compiles the supported LEF58 forms once. EOL/keepout checks are
// directional and corner checks require facing convex corners. Parallel-edge
// trigger conditions are conservatively assumed active, as are keepout conditions
// on masks, cuts, third wires and rule classes. The original LEF model is
// never modified. Explicit DEF tracks are required for RIGHTWAYONGRIDONLY and
// FIRSTLASTPITCH; there is no uniform-pitch fallback for multi-pattern grids.
class Signal_metal_rules {
  struct Eol_rule {
    double width, spacing, within, end_to_end;
  };
  struct Eol_keepout {
    double min_width, width, backward, side, forward;
    bool corner_only;
    std::optional<bool> vertical_edge;
    std::optional<std::array<double, 2>> except_within;
    std::optional<bool> except_from_front;  // exempt neighbors entering through the front (true) or back edge
    std::optional<double> exact_aligned;    // replaces the extensions between aligned ends of equal width
  };
  // Rectangular AREA tests, in DBU. An edge range applies to the longest edge.
  struct Area_rule {
    double area = 0, min_edge = 0;
    std::optional<double> except_width, except_edge, rect_width;
    std::vector<std::array<double, 2>> except_sizes;
    std::optional<std::array<double, 2>> except_step;
  };
  struct Extension {
    std::vector<Eol_rule> eol;
    std::vector<Eol_keepout> keepouts;
    std::vector<Area_rule> areas;
    double boundary = 0;
    std::vector<std::pair<double, double>> end_bands;
    std::vector<double> corner_spacing;
    double query_radius = 0;
    double lateral = 0;  // largest across-track extent of any parsed extension rule
    std::vector<double> widths;
    std::vector<Track> tracks;
    bool right_way = false, explicit_tracks = false;
    std::string error;
    void parse_area(const std::string& text, int64_t dbu);
    void parse_boundary(const std::string& key, const std::string& text, int64_t dbu);
    void parse_keepout(const std::string& text, const std::string& direction);
  };
  std::map<std::string, int64_t>   obstruction_clearance_;
  Technology                       rules_;
  Rect                             die_;
  int64_t                          dbu_;
  std::map<std::string, Extension> extensions_;
  Rule_check                       spacing_context(const Shape&, const Shape&, std::span<const Shape>, std::span<const Shape>,
                                                   const std::function<bool(const Rect&)>&) const;

public:
  Signal_metal_rules(const Technology&, const Floorplan&);
  Rule_check             rectangle(const Shape&) const;
  const std::string& property_error(const std::string& layer) const { return extensions_.at(layer).error; }
  // Shortest rectangle at least as long as requested, rounded to a multiple
  // of quantum. All arguments and the result are in DBU.
  double minimum_area_length(const std::string& layer, double width, double length, double quantum) const;
  // First possible grid-aligned wire end at this distance or farther from the die edge.
  double boundary_inset(const std::string& layer, double distance, double grid) const;
  // Width in DBU of each blocked strip parallel to the preferred direction.
  double boundary_strip(const std::string& layer) const { return extensions_.at(layer).boundary; }
  // Finite preferred-width candidates in DEF DBU, ascending. Uses the LEF58
  // width table when present, otherwise nominal width. Every placed rectangle
  // still requires rectangle()/spacing() validation.
  std::vector<int64_t>   candidate_widths(const std::string& layer) const;
  Rule_check             spacing(const Shape&, const Shape&) const;
  // The caller supplies actual same-owner metal (or one physical source pin /
  // one member's obstruction union), never foreign geometry or a bounding hull.
  // Nonempty contexts must exactly cover the corresponding queried rectangle.
  // Only directional LEF58 EOL/keepout edges use the exposed union contour;
  // ordinary/PRL spacing and conservative corner checks are unchanged. Empty
  // context retains the rectangular check. This grants no connectivity rights.
  Rule_check             spacing_with_union(const Shape&, const Shape&, std::span<const Shape> source_union = {},
                                            std::span<const Shape> target_union = {}) const;
  // Existing-source metal has no independent EOL at an interior via-pad edge.
  // The caller must prove the source is contained in its original pin metal
  // and that every supplied target footprint was also already present. Each
  // footprint is the exact active directional EOL influence, not the broader
  // query radius. Ordinary, reverse-direction and corner checks still run.
  Rule_check             spacing_with_existing_source(const Shape&, const Shape&,
                                                      const std::function<bool(const Rect&)>& existing_target) const;
  // Conservative query radius for every spacing rule on this layer; missing
  // or unsupported rules return nullopt instead of an unsafe zero radius.
  std::optional<int64_t> clearance(const std::string& layer) const;
  // Maximum explicit OBS spacing for broad-phase searches, in DEF DBU.
  int64_t                obstruction_clearance(const std::string& layer) const;
  // Conservative across-track bound: the largest edge-to-edge distance perpendicular to a wire at which any rule
  // on this layer can apply (ordinary and every PRL table spacing for any width/length, EOL spacing/WITHIN and
  // parallel-edge values, keepout side extension, corner spacing). nullopt when clearance() is nullopt.
  std::optional<int64_t> lateral_reach(const std::string& layer) const;
};
}  // namespace livehd::physical
