// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <memory>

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
// LEF58 cut-layer rules of one cut layer, parsed once. All lengths are DBU; thresholds that need not lie on the
// manufacturing grid (widths, lengths, distances a rule compares against) stay unrounded.
enum class Cut_orient : uint8_t { any, horizontal, vertical };
// CUTCLASS name WIDTH w [LENGTH l] [CUTS n] [ORIENT {HORIZONTAL|VERTICAL}]: a cut size, w <= l. ORIENT is the only
// legal direction of the long side of a rectangular cut. One cut of the class counts as `cuts` cuts for MINIMUMCUT,
// and its resistance is the layer's resistance over `cuts`.
struct Cut_class {
  std::string name;
  int64_t width = 0, length = 0;
  int cuts = 1;
  Cut_orient orient = Cut_orient::any;
};
// One LEF58_ENCLOSURE statement (LEF/DEF 5.8 reference, September 2022):
//   ENCLOSURE [CUTCLASS c] [ABOVE|BELOW] [MINCORNER]
//     { EOL w [HORIZONTAL|VERTICAL] [MINLENGTH l] [EOLONLY] [SHORTEDGEONEOL] eolOverhang otherOverhang
//         [SIDESPACING s EXTENSION b f | ENDSPACING s EXTENSION e]
//     | { o1 o2 | [OFFCENTERLINE] END o1 SIDE o2 | HORIZONTAL o1 VERTICAL o2 }
//         [JOGLENGTHONLY l [INCLUDELSHAPE]] [HOLLOW {HORIZONTAL|VERTICAL} l]
//         [ WIDTH w [INCLUDEABUTTED] [EXCEPTEXTRACUT d [PRL|NOSHAREDEDGE|EXACTPRL p]] | LENGTH l
//         | EXTRACUT [EXTRAONLY [PRL p]] | REDUNDANTCUT d
//         | PARALLEL l [l2] WITHIN d [d2] [BELOWENCLOSURE e [ALLSIDES e1 e2] | ABOVEENCLOSURE e]
//         | CONCAVECORNERS n | OTHERWITHINWIDTH w WITHIN d [OTHERSIDE e] ] } ;
struct Cut_enclosure_rule {
  enum class Form : uint8_t { plain, end_side, horizontal_vertical, eol };
  enum class Tail : uint8_t { none, width, length, extra_cut, redundant_cut, parallel, concave_corners, other_within_width };
  enum class Extra_cut : uint8_t { none, within, prl, no_shared_edge, exact_prl };
  int cut_class = -1;  // index into Cut_rule_set::classes; -1 without CUTCLASS (every cut)
  bool above = true, below = true;
  Form form = Form::plain;
  Tail tail = Tail::none;
  int64_t first = 0, second = 0;  // the two overhangs in statement order
  bool min_corner = false, off_center_line = false;
  // EOL form.
  double eol_width = 0;
  Cut_orient eol_edge = Cut_orient::any;
  std::optional<double> eol_min_length;
  bool eol_only = false, short_edge_on_eol = false, side_spacing = false, end_spacing = false;
  double eol_spacing = 0;
  std::array<double, 2> eol_extension{};
  // Modifiers before the tail.
  std::optional<double> jog_length;
  bool include_l_shape = false;
  Cut_orient hollow = Cut_orient::any;  // any: no HOLLOW
  double hollow_length = 0;
  // WIDTH tail.
  double min_width = 0;
  bool include_abutted = false;
  Extra_cut except_extra_cut = Extra_cut::none;
  double cut_within = 0;  // EXCEPTEXTRACUT or REDUNDANTCUT distance
  double prl = 0;         // EXACTPRL value
  // LENGTH tail.
  double min_length = 0;
  // EXTRACUT tail.
  bool extra_only = false;
  std::optional<double> extra_prl;
  // PARALLEL tail. The lengths can be negative.
  double par_length = 0, par_within = 0;
  std::optional<double> par_length2, par_within2, below_enclosure, above_enclosure;
  std::optional<std::array<double, 2>> all_sides;
  // CONCAVECORNERS and OTHERWITHINWIDTH tails.
  int concave_corners = 0;
  double other_width = 0, other_within = 0;
  std::optional<double> other_side;
  std::string text;  // the statement, for messages
};
struct Cut_rule_set {
  static constexpr int no_class = -1, illegal_orientation = -2;
  std::vector<Cut_class> classes;
  std::vector<Cut_enclosure_rule> enclosures;
  struct Eol_enclosure {  // LEF58_EOLENCLOSURE eolWidth [ABOVE|BELOW] overhang
    double eol_width = 0;
    int side = -1;  // -1 both, 0 below, 1 above
    int64_t overhang = 0;
  };
  std::vector<Eol_enclosure> eol_enclosures;
  struct Max_spacing {  // LEF58_MAXSPACING spacing [CUTCLASS c]: a cut needs another cut within the spacing
    int cut_class = -1;
    int64_t spacing = 0;
  };
  std::vector<Max_spacing> max_spacing;
  // Unsupported LEF58_ENCLOSURE or LEF58_EOLENCLOSURE text. cut_enclosures() throws it; the classes stay usable.
  std::string enclosure_error;
  // LEF58_SPACINGTABLE as one edge-to-edge keepout that holds for every class pair and condition of the tables;
  // empty without the property. Unsupported table text goes to table_error, which cut_table_spacing() throws.
  std::optional<int64_t> table_spacing;
  std::string table_error;
  // The class of a cut of this size (x, y): its index, no_class, or illegal_orientation when the size is that of a
  // class whose ORIENT forbids this direction.
  int class_of(const std::array<int64_t, 2>& size) const;
  // The smallest MAXSPACING distance binding a cut of this class (class_of result); empty without one.
  std::optional<int64_t> lonely_distance(int cut_class) const;
};
// Parsed once per thread and cut layer (the cache compares the property text, so an edited layer recompiles).
// Throws std::invalid_argument for unsupported LEF58_CUTCLASS or LEF58_MAXSPACING text.
std::shared_ptr<const Cut_rule_set> compiled_cut_rules(const Cut_layer&, int64_t dbu);
// Class name to {width, length} in DBU. single_cut receives the classes with CUTS 1.
std::map<std::string, std::array<int64_t, 2>> cut_classes(const Cut_layer&, int64_t dbu,
                                                          std::set<std::string>* single_cut = nullptr);
// The keepout of the LEF58_SPACINGTABLE statements of the layer (Cut_rule_set::table_spacing); empty without the
// property. Throws std::invalid_argument for a table it cannot bound, such as one against another cut layer.
std::optional<int64_t> cut_table_spacing(const Cut_layer&, int64_t dbu);
// PDNGEN conservatively includes EOL enclosures regardless of eolWidth, and its arrays can hold several cuts.
// Signal routing retains the LEF applicability threshold and places one cut.
enum class Cut_enclosure_policy { lef, pdngen };
// What the PARALLEL enclosures of a cut watch on one of its metals (ENCLOSURE ... PARALLEL length [length2] WITHIN
// within [within2]): a statement binds a cut with a neighbour wire whose edge is nearer to the cut than `within` and
// that runs beside the cut for `length` or more (negative: the wire may end that far short of the cut). This is the
// widest window over the PARALLEL statements for the cut and the side, in DBU: a cut with no other wire in it is
// bound by none of them. Empty without such a statement.
struct Cut_parallel_window {
  double within = 0, length = 0;
};
std::optional<Cut_parallel_window> cut_parallel_window(const Cut_layer&, int64_t dbu, const std::array<int64_t, 2>& cut_size, bool above);
// What the caller can prove about the surroundings of a cut. A PARALLEL enclosure binds a cut with a neighbour
// wire on one side only; without proof it is required together with the ordinary alternatives.
struct Cut_enclosure_query {
  Cut_enclosure_policy policy = Cut_enclosure_policy::lef;
  // Overhang (x, y; the smaller of the two sides) of the metal on the other side of the cut. Proves the
  // BELOWENCLOSURE, ABOVEENCLOSURE and ALLSIDES exemptions of a PARALLEL rule. The first two are taken only when
  // both axes reach the limit.
  std::optional<std::array<int64_t, 2>> other_overhang;
  // No neighbour wire comes nearer than this to the cut across the preferred direction of the landing metal.
  // 0 when unknown.
  int64_t neighbour_clearance = 0;
  // The caller keeps every other wire of the landing metal out of cut_parallel_window(): no PARALLEL statement binds.
  bool no_neighbour = false;
  // An overhang pair without END/SIDE or HORIZONTAL/VERTICAL may go either way round. By default the larger overhang
  // runs along the preferred direction of the metal, the one a wire supplies; set this to get both.
  bool either_orientation = false;
  // Of an EOL statement keep the overhang toward the line end and its opposite side only. For a caller that can
  // lengthen the landing but not widen it: the track router under the default via of a layer.
  bool eol_end_overhang_only = false;
};
// Legal minimum overhangs (x, y) of the landing metal around one cut: meeting any entry suffices. Empty when the
// cut is illegal (its class forbids this orientation). extent is the size of the landing metal through the cut.
// Throws std::invalid_argument for enclosure text it cannot enforce.
std::vector<std::array<int64_t, 2>> cut_enclosures(const Cut_layer&, int64_t dbu, const std::array<int64_t, 2>& cut_size, bool above, const Layer&,
                                                   const std::array<int64_t, 2>& metal_extent, const Cut_enclosure_query& query);
// The same without context; the class map is not used.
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
