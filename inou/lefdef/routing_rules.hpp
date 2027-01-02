// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <functional>
#include <span>

#include "metal_properties.hpp"
#include "physical.hpp"

namespace livehd::physical {
struct Rule_check {
  bool        legal = false;
  std::string reason;
};
// Half-length of the shortest grid-centered wire of this width (at least a
// square) that meets the minimum area, rounded up to the manufacturing grid.
inline double min_area_half_length(double width, double area, double grid) {
  // An area in square microns times the square of the units is rarely the exact product it stands for.
  return std::ceil(std::max(width, area / width) / (2 * grid) - 1e-9) * grid;
}
// Rectangular metal primitives for the signal-routing oracle. Coordinates are
// integer DEF DBU. These checks do not certify a net: connectivity, vias, track
// access and the union of touching same-net shapes are separate obligations.
// Unsupported rules fail closed, including extension properties not yet modeled.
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
  bool step = false;  // ends in an inner corner of the metal: the edge beside a wire that goes on, not a line end
};
std::vector<Rect_edge> exposed_edges(const std::string& layer, std::span<const Shape> shapes, const Rect* query = nullptr);
// Exact geometric coverage for an explicit contour context. Query and all
// same-layer context rectangles must be nonempty integral DBU rectangles; an
// empty context fails. Other layers are ignored. This does not prove ownership,
// manufacturing rules or electrical connectivity.
Rule_check check_metal_union_context(const Shape& query, std::span<const Shape> context);
// One closed outline of merged metal: the length of every edge in order, and whether the corner after it is convex.
struct Contour {
  std::vector<double> length;
  std::vector<bool> convex;
};
// The outlines of the union of rectangles, holes included, and its area. Metal has to be integral DEF DBU.
struct Outlines {
  std::vector<Contour> contours;
  double area = 0;
};
Outlines metal_outlines(std::span<const Rect> metal);
// The minimum-step rule that an outline breaks, or nullptr. Lengths are in DEF DBU.
const Min_step* broken_min_step(const Metal_rules&, int64_t dbu, const Contour&);
// Compiles the supported LEF58 forms once. EOL/keepout checks are
// directional and corner checks require facing convex corners. Parallel-edge
// trigger conditions are conservatively assumed active, as are keepout conditions
// on masks, cuts, third wires and rule classes. The original LEF model is
// never modified. Explicit DEF tracks are required for RIGHTWAYONGRIDONLY and
// FIRSTLASTPITCH; there is no uniform-pitch fallback for multi-pattern grids.
class Signal_metal_rules {
  std::map<std::string, int64_t>   obstruction_clearance_;
  Technology                       rules_;
  Rect                             die_;
  int64_t                          dbu_;
  std::map<std::string, Metal_extension> extensions_;
  // What the broad-phase queries answer for a layer, or why they cannot.
  struct Query {
    std::string unusable;
    int64_t clearance = 0, lateral = 0;
  };
  std::map<std::string, Query> queries_;
  Query query_of(const std::string& layer) const;
  Rule_check check_rectangle(const Shape&, bool pin_pad) const;
  Rule_check spacing_context(const Shape&, const Shape&, std::span<const Shape>, std::span<const Shape>, const std::function<bool(const Rect&)>&,
                             bool steps_are_ends = true) const;

public:
  // Distances between two database units round up. OpenROAD's checker rounds to the nearest unit, so a keepout written to
  // reach a fraction of a unit past the next wire does not bind that wire there; `nearest_windows` reads keepouts like that.
  Signal_metal_rules(const Technology&, const Floorplan&, bool nearest_windows = false);
  Rule_check rectangle(const Shape& s) const { return check_rectangle(s, false); }
  // A pin and its via pad can form one rectangle between the FIRSTLASTPITCH
  // wire tracks. RIGHTWAYONGRIDONLY, where present, still requires a track.
  Rule_check pin_landing(const Shape& s) const { return check_rectangle(s, true); }
  // Every rule of the layer that cannot be read, separated by "; ". Empty when all of them are.
  const std::string& property_error(const std::string& layer) const { return extensions_.at(layer).error; }
  // Why clearance() has no answer for a layer; empty when it has one.
  std::string unusable(const std::string& layer) const;
  // Rules of the layer that are understood but not verified by any check here.
  const std::set<std::string>& unchecked(const std::string& layer) const { return extensions_.at(layer).unchecked; }
  // Shortest rectangle at least as long as requested that meets the minimum area, rounded to a multiple
  // of quantum. All arguments and the result are in DBU.
  double minimum_area_length(const std::string& layer, double width, double length, double quantum) const;
  // The same for every rule on the length of a wire along the preferred direction: area, size, step and span. With
  // `longer`, all longer multiples of quantum are legal too. nullopt when no length of this width is legal.
  std::optional<double> wire_length(const std::string& layer, double width, double length, double quantum, bool longer = false) const;
  // First possible grid-aligned wire end at this distance or farther from the die edge.
  double boundary_inset(const std::string& layer, double distance, double grid) const;
  // Width in DBU of each blocked strip parallel to the preferred direction.
  double boundary_strip(const std::string& layer) const { return extensions_.at(layer).boundary; }
  // Distances from the die edge across the preferred direction, from the first up to the second, where no wire end may lie.
  const std::vector<std::pair<double, double>>& end_bands(const std::string& layer) const { return extensions_.at(layer).end_bands; }
  // Minimum area in DBU squared of metal that is not a rectangle (AREA ... EXCEPTRECTANGLE); 0 without such a rule.
  double polygon_area(const std::string& layer) const { return extensions_.at(layer).polygon_area; }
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
  // LEF calls every short edge a line end. Without `steps_are_ends` one of a union needs two outer corners for that, as in
  // DRC tools: the short edge of a via pad beside its wire is none.
  Rule_check spacing_with_union(const Shape&, const Shape&, std::span<const Shape> source_union = {}, std::span<const Shape> target_union = {},
                                bool steps_are_ends = true) const;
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
