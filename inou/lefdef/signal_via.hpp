// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <map>
#include <span>
#include <utility>

#include "cut_rules.hpp"
#include "routing_occupancy.hpp"
#include "routing_rules.hpp"

namespace livehd::physical {
struct Signal_via_intrinsic_check {
  Rule_check check;
  // Valid only when check.legal. The index addresses the supplied via shapes.
  size_t     cut_index   = 0;
  int64_t    cut_spacing = 0;
};
// A cut layer next to another in an inter-layer cut spacing rule: the rule a cut of `upper` keeps from the cuts of
// `lower`, for cuts of any class of the two layers.
struct Cut_layer_pair {
  std::string upper, lower;
  Cut_cross_spacing spacing;
};
// The pairs a cut of `layer` is in: with the layer its own rules name, and with every layer whose rules name it.
// Throws std::invalid_argument for rule text without a model.
std::vector<Cut_layer_pair> cut_layer_pairs(const Technology&, const std::string& layer, int64_t dbu);
// Check only translation-independent via/landing geometry and cut rules.
// Shapes must be decoded by via_geometry() in DEF DBU; both the via shapes and
// complete landing rectangles are relative to the same origin. A legal result
// is not a site certificate: grid/position, DEF overrides, tracks, metal rules,
// die bounds and occupancy still require check_signal_via(). This permits a
// caller to cache impossible landing variants without constructing a floorplan.
// Pin access can supply required_pin_length when the lower pad is inside a
// larger fixed pin. In that case the caller must check the returned length
// against the placed pin union at each site with meets_cut_length().
Signal_via_intrinsic_check check_signal_via_intrinsics(const Technology&, int64_t dbu, std::span<const Shape> via_shapes, const std::array<Shape, 2>& landings,
                                                       int64_t* required_pin_length = nullptr);
// Validate a single-cut LEF via between adjacent routing layers, enclosed in
// two complete rectangular route landings (global DEF DBU). Landings include
// the wire extensions needed for area/minsize rules. Checks existing metal
// and cuts, those of the cut layers next to it under inter-layer cut spacing
// included; callers must also check against other new vias of the trial net.
// Supports single-cut LEF58 classes, all-DEFAULT spacing tables and the modeled
// enclosure forms. Other qualified rules fail closed.
// Optional exact same-owner union supplies the exposed landing contour only;
// rectangle, enclosure, cut, track and die checks remain unchanged. The caller
// must prove ownership of every supplied shape, as for spacing_with_union().
Rule_check check_signal_via(const Technology&, const Floorplan&, const Signal_metal_rules&, const Routing_occupancy&,
                            const Route_via&, int64_t x, int64_t y, const std::array<Shape, 2>& landings,
                            const std::string& own_net, std::span<const Shape> owner_union = {});
// Cuts of the new vias in one routing proposal, all of one net. Access and landing checks only
// cover existing cuts; new cuts must also keep signal cut spacing to each other,
// even on one net, and the inter-layer cut spacing for cuts of one net.
// Technology and frame must outlive this set.
class Signal_cut_set {
  const Technology&              tech_;
  const Floorplan&               frame_;
  std::vector<Shape>             cuts_;
  std::map<std::string, int64_t> spacing_;
  std::map<std::string, std::vector<Cut_layer_pair>> pairs_;

public:
  Signal_cut_set(const Technology& tech, const Floorplan& frame) : tech_(tech), frame_(frame) {}
  // Adds the cuts of a via placed at (x, y); false when one violates spacing to an earlier cut.
  bool add(const Route_via&, int64_t x, int64_t y);
};
}  // namespace livehd::physical
