// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <map>
#include <optional>
#include <span>
#include <string_view>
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
  // Whether two cuts, one of each layer, are too close. False for cuts of other layers.
  bool violated(const Shape& a, const Shape& b, bool one_net) const;
};
// The pairs a cut of `layer` is in: with the layer its own rules name, and with every layer whose rules name it.
// Throws std::invalid_argument for rule text without a model.
std::vector<Cut_layer_pair> cut_layer_pairs(const Technology&, const std::string& layer, int64_t dbu);
// Ordinary spacing of default-width wires of a layer in microns; 0 without a rule.
double ordinary_spacing(const Layer&);
// What the surroundings of a landing prove to its enclosure rules: `other` is the overhang (x, y) of the metal on the other
// side of the cut, `beside` the overhang of this metal across its direction. Metal of another net keeps the ordinary spacing.
Cut_enclosure_query landing_query(const Layer&, int64_t dbu, const std::array<int64_t, 2>& other, int64_t beside);
// A cut at its place: its layer and class, and in one frame its rectangle and the pads of its via on the metal that is
// judged and on the other one.
struct Placed_cut {
  const std::string& layer;
  std::string_view cut_class;
  Rect cut, pad, other_pad;
};
// Whether joined rectangles of one net on `metal_layer`, above or below the cut, give the cut the length, the corners and
// the enclosure that the rules ask. `others` is other metal of that layer near the cut, the only kind that a PARALLEL
// enclosure can depend on. With `end_overhang_only` an EOL enclosure asks its overhang toward the line end alone, as for
// a wire that cannot be wider. Throws std::invalid_argument for enclosure text that is not understood.
Rule_check landing_fits(const Technology&, int64_t dbu, const Placed_cut&, const std::string& metal_layer, bool above, std::span<const Rect> metal,
                        std::span<const Rect> others = {}, bool end_overhang_only = false);
// How far a wire of `width` on `metal_layer`, centred on the cut of a via, has to run past the centre of the cut both
// ways: for its enclosure rules, MINLENGTHWITHCUT and the pad of the via, on the manufacturing grid. `via_shapes` is a
// single-cut via at the origin, in DEF DBU like the width. No value when no length meets the rules or their text is not
// understood.
std::optional<int64_t> landing_reach(const Technology&, int64_t dbu, std::span<const Shape> via_shapes, const std::string& metal_layer, double width);
// Check only translation-independent via/landing geometry and cut rules.
// Shapes must be decoded by via_geometry() in DEF DBU; both the via shapes and
// complete landing rectangles are relative to the same origin. A legal result
// is not a site certificate: grid/position, DEF overrides, tracks, metal rules,
// die bounds and occupancy still require check_signal_via(). This permits a
// caller to cache impossible landing variants without constructing a floorplan.
// With `pin_below` the lower landing is only the pad of the via, inside a larger fixed pin: the caller checks the metal of
// the placed pin around the cut with landing_fits() at each site.
Signal_via_intrinsic_check check_signal_via_intrinsics(const Technology&, int64_t dbu, std::span<const Shape> via_shapes, const std::array<Shape, 2>& landings,
                                                       bool pin_below = false);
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
