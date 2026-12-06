// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "physical.hpp"
namespace livehd::physical {
// LEF58 property text as whitespace-separated words; ';' is always its own word.
std::vector<std::string> lef58_tokens(const std::string& text);
// Exact nonnegative LEF dimension in DBU within the signed 32-bit range; throws otherwise.
int64_t                  exact_units(double um, int64_t dbu);
void                     read_width_via_rules(Technology&);
// No value means the table has no entry for this cut, use and pair of widths.
// For USEVIACUTCLASS the named via itself is always a safe choice.
std::optional<bool>      mapped_via(const Technology&, const std::string& cut, double below_um, double above_um, bool power,
                                    const std::string& via);
// Width of a pin through a point, across the preferred direction of its layer (horizontal: the y extent).
// At a rectangle boundary both one-sided slices count. The width map compares it with its lower-layer range.
double                   pin_width_through(std::span<const Rect> pin, bool horizontal, double x, double y);
// Ordinary cuts may not touch. The technology specifies the corner distance metric.
inline bool              violates_cut_spacing(const Rect& a, const Rect& b, double spacing, Clearance_measure measure) {
  return !a.farther_than(b, 0) || spacing_conflict(a, b, spacing, measure);
}
// Cut-to-OBS spacing overrides the normal cut rule for this pair only.
inline bool violates_cut_spacing(const Shape& obstacle, const Rect& cut, double default_spacing, int64_t dbu,
                                 Clearance_measure measure) {
  if (!obstacle.obstruction_rule.has_spacing()) {
    return violates_cut_spacing(obstacle.rect, cut, default_spacing, measure);
  }
  const auto distance = obstacle.obstruction_rule.spacing_dbu(dbu);
  return spacing_conflict(obstacle.rect, cut, distance, measure);
}
// Supported LEF58 subset: cut classes, numeric/default class-pair tables and ASAP7
// enclosure forms. Unknown syntax fails explicitly. All dimensions are DBU.
std::map<std::string, std::array<int64_t, 2>> cut_classes(const Cut_layer&, int64_t dbu,
                                                          std::set<std::string>* single_cut = nullptr);
std::optional<int64_t> cut_table_spacing(const Cut_layer&, int64_t dbu, const std::map<std::string, std::array<int64_t, 2>>&);
// PDNGEN conservatively includes EOL enclosures regardless of eolWidth.
// Signal routing retains the LEF applicability threshold.
enum class Cut_enclosure_policy { lef, pdngen };
std::vector<std::array<int64_t, 2>> cut_enclosures(const Cut_layer&, int64_t dbu,
                                                   const std::map<std::string, std::array<int64_t, 2>>&,
                                                   const std::array<int64_t, 2>& cut_size, bool above, const Layer&,
                                                   const std::array<int64_t, 2>& metal_extent,
                                                   Cut_enclosure_policy policy = Cut_enclosure_policy::lef);
// Cuts a via between two neighbouring routing layers needs: classic MINIMUMCUT numCuts WIDTH width
// [FROMABOVE|FROMBELOW] applies to a wire wider than its width (microns), for a via from the stated side.
int minimum_cuts(const Technology&, const std::string& lower, const std::string& upper, double lower_width_um,
                 double upper_width_um);
// Largest unqualified cut SPACING as a DBU rule distance (0 without any). Empty,
// with *error set when given, for a negative or non-finite spacing ("invalid cut
// spacing") or a result beyond the signed 32-bit range ("unrepresentable cut spacing").
std::optional<int64_t>              unqualified_cut_spacing(const Cut_layer&, int64_t dbu, std::string* error = nullptr);
// Conservative edge separation for same-layer conditional, array and orthogonal cut rules.
int64_t                             conditional_cut_spacing_bound(const Cut_layer&, int64_t dbu);
// Maximum ordinary/default-table edge spacing, rejecting unsupported cut features.
int64_t                             signal_cut_spacing(const Cut_layer&, int64_t dbu);
}  // namespace livehd::physical
