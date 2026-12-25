// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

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
// Minimum total landing length in DBU. The upper metal sees the cut FROMBELOW. `width` is the metal across the preferred
// direction at the cut, in DBU. Without it, or without a cut class, the statements for every width or class count.
int64_t min_length_with_cut(const Metal_rules&, int64_t dbu, bool upper_landing, std::string_view cut_class, std::optional<double> width = {});
// A straight strip of the requested length must cover the full cut in the same-owner metal union.
bool meets_cut_length(const Rect& cut, std::span<const Rect> metal, int64_t length);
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
  // LEF58_NOCUTCLASS: no via of this layer has a cut of the class. With EXCEPTMULTICUTS only a cut alone is refused.
  bool banned = false, banned_alone = false;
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
  // LEF58_EOLENCLOSURE eolWidth [MINEOLWIDTH w] [HORIZONTAL|VERTICAL] [EQUALRECTWIDTH] [CUTCLASS c] [ABOVE|BELOW]
  //   { {LONGEDGEONLY|SHORTEDGEONLY} overhang
  //   | overhang [exactOverhang | PARALLELEDGE d EXTENSION b f [MINLENGTH l] | MINLENGTH l | ALLSIDES] } ;
  // A cut at a line end of min_eol_width up to (not including) eol_width keeps the overhang toward that end. PARALLELEDGE,
  // MINLENGTH and EQUALRECTWIDTH are conditions on metal that a landing does not show. They are read and taken as met, and
  // the smaller exact overhang is not used: both can only ask for more metal.
  struct Eol_enclosure {
    enum class Cut_edge : uint8_t { any, long_edge, short_edge };
    double eol_width = 0, min_eol_width = 0;
    int side = -1;                      // -1 both, 0 below, 1 above
    int cut_class = -1;                 // -1: every cut
    Cut_orient edge = Cut_orient::any;  // the direction of the line end
    Cut_edge facing = Cut_edge::any;    // the edges of a rectangular cut that need the overhang when they face the end
    bool all_sides = false;
    int64_t overhang = 0;
  };
  std::vector<Eol_enclosure> eol_enclosures;
  struct Max_spacing {  // LEF58_MAXSPACING spacing [CUTCLASS c]: a cut needs another cut within the spacing
    int cut_class = -1;
    int64_t spacing = 0;
  };
  std::vector<Max_spacing> max_spacing;
  // LEF58_SPACING and LEF58_KEEPOUTZONE between cuts of this layer: the edge-to-edge distance that meets the statement
  // whatever its other conditions are. A class of -1 is any cut.
  struct Keepout {
    int first = -1, second = -1;
    int64_t distance = 0;
  };
  std::vector<Keepout> keepouts;
  // The largest of them between cuts of two classes (class_of results). A cut without a class can be of any.
  int64_t keepout(int a = no_class, int b = no_class) const;
  std::vector<Cut_spacing> interlayer_spacing;  // LEF58_SPACING ... LAYER to another cut layer, as the classic statement
  // LEF58_ARRAYSPACING: the cuts of a via with at least this many rows and columns keep the distance. The rule is for
  // vias with many cuts, so nothing but the power grid asks for it.
  struct Array_rule {
    int cut_class = -1, cuts = 0;
    int64_t distance = 0;
  };
  std::vector<Array_rule> arrays;
  // LEF58_ENCLOSURETABLE: the overhangs a cut can choose from, by the width of the wire. DEFAULT entries have no width and
  // serve every wire; of the others the last width below that of the wire counts.
  struct Enclosure_table {
    struct Entry {
      std::optional<double> width;
      int side = -1;                      // -1 both, 0 below, 1 above
      std::array<int64_t, 2> overhang{};  // past the short edges of the cut, past the long ones; the larger of two sides
      double min_length = 0;              // LENGTH of the wire
      bool unproven = false;              // on a condition that a landing does not show
      bool must_use = false, exact_zero = false;
    };
    int cut_class = -1;
    std::vector<Entry> entries;
  };
  std::vector<Enclosure_table> enclosure_tables;
  // Statements of the properties above that no check covers or that are not understood, for unchecked_cut_rules().
  std::set<std::string> unchecked;
  // Unsupported LEF58_ENCLOSURE or LEF58_EOLENCLOSURE text. cut_enclosures() throws it; the classes stay usable.
  std::string enclosure_error;
  // LEF58_SPACINGTABLE as one edge-to-edge keepout that holds for every class pair and condition of the tables;
  // empty without the property. Unsupported table text goes to table_error, which cut_table_spacing() throws.
  std::optional<int64_t> table_spacing;
  std::string table_error;
  // A LEF58_SPACINGTABLE statement against the cut layer below (LAYER, or the CENTERSPACING form). The rows name
  // classes of that layer, which cut_cross_spacing() resolves.
  struct Cross_table {
    std::string layer;
    bool same_net = false;     // SAMENET, SAMEMETAL or SAMEVIA: binds cuts of one net (the plain table: of two nets)
    bool no_stack = false;     // NOSTACK
    bool centres = false;      // CENTERSPACING: one spacing per pair, between the cut centres
    bool maxxy = false;        // PRL ... MAXXY
    bool has_default = false;  // DEFAULT
    // Per-pair PRLs or directional MAXXY use the larger spacing of each pair.
    bool flat = false;
    int prl_axis = -1;                         // 0 horizontal, 1 vertical, -1 either
    std::optional<double> except_enclosure{};  // DBU on the upper metal
    int64_t fallback = 0;              // DEFAULT: the entries written '-' and the pairs the table leaves out
    int64_t floor = 0;                 // the largest spacing a header condition of its own asks (PRLSPACING, PRLTWOSIDES, ...)
    int64_t extension = 0;             // ENDEXTENSION and SIDEEXTENSION, for the two cuts together
    double prl = 0;                    // DBU: the second spacing of a pair binds cuts with a longer parallel run
    std::vector<std::string> columns;  // classes of this layer, or ALL
    struct Row {
      std::string name;                             // class of the other layer, or ALL
      std::vector<std::optional<int64_t>> spacing;  // per column: without and with the parallel run; empty: '-'
    };
    std::vector<Row> rows;
    std::string text;
  };
  std::vector<Cross_table> cross_tables;
  // Same-layer tables without mask/edge qualifiers can use the actual pair at verification.
  std::vector<Cross_table> local_tables;
  bool exact_local = true;
  // The class of a cut of this size (x, y): its index, no_class, or illegal_orientation when the size is that of a
  // class whose ORIENT forbids this direction.
  int class_of(const std::array<int64_t, 2>& size) const;
  // The smallest MAXSPACING distance binding a cut of this class (class_of result); empty without one.
  std::optional<int64_t> lonely_distance(int cut_class) const;
};
// Parsed once per thread and cut layer (the cache compares the property text, so an edited layer recompiles).
// Throws std::invalid_argument for unsupported LEF58_CUTCLASS or LEF58_MAXSPACING text.
std::shared_ptr<const Cut_rule_set> compiled_cut_rules(const Cut_layer&, int64_t dbu);
// Routing-layer LEF58_ENCLOSUREWITHEOL, one entry per spacing condition, in DBU.
// FROMBELOW selects the upper landing of the via, FROMABOVE the lower one.
struct Enclosure_with_eol {
  std::string cut_class;
  std::optional<bool> upper_landing;
  int64_t width = 0, enclosure = 0;
  double spacing = 0;
  bool except_equal = false;
  bool matches(bool above, const Cut_rule_set& cuts, int cls) const {
    return (!upper_landing || *upper_landing == above) && (cut_class.empty() || (cls >= 0 && cuts.classes[cls].name == cut_class));
  }
};
std::shared_ptr<const std::vector<Enclosure_with_eol>> compiled_enclosure_with_eol(const Metal_rules&, int64_t dbu);
// Class name to {width, length} in DBU. single_cut receives the classes with CUTS 1.
std::map<std::string, std::array<int64_t, 2>> cut_classes(const Cut_layer&, int64_t dbu,
                                                          std::set<std::string>* single_cut = nullptr);
// The keepout of the LEF58_SPACINGTABLE statements of the layer between its own cuts (Cut_rule_set::table_spacing);
// empty without such a statement. Throws std::invalid_argument for a table it cannot bound.
std::optional<int64_t> cut_table_spacing(const Cut_layer&, int64_t dbu);
// Inter-layer cut spacing: what a cut keeps from a cut of the cut layer below it. From LEF58_SPACINGTABLE with LAYER
// (two spacings per class pair: without and with a parallel run of the two cuts), its CENTERSPACING form (one
// spacing, between the centres, read as a plain table: cuts of different nets) and SPACING ... LAYER ... [STACK].
// Lengths are DBU. The side and the end of a rectangular class share the larger of their spacings.
//   - The plain table binds cuts of different nets only. With SAMENET (also SAMEMETAL and SAMEVIA, read as SAMENET)
//     it binds cuts of one net, which may still sit on each other unless NOSTACK says otherwise.
//   - A plain SPACING ... LAYER binds every pair, cuts of one net included, unless a SAMENET rule for the same layer
//     replaces it for them; cuts of one net may sit on each other only under STACK.
//   - "Sit on each other": equal cuts on one centre, or the smaller one inside the larger.
// Conditions that only narrow where a table spacing applies (same mask, NONZEROENCLOSURE, EXCEPTENCLOSURE,
// PRLFORALIGNEDCUT, centre measures of single pairs) are met by keeping the spacing for every cut.
struct Cut_cross_spacing {
  struct Distances {
    int64_t apart = 0;     // the cuts have no parallel run longer than prl
    int64_t beside = 0;    // they have one
    double prl = 0;        // negative: cuts that pass within that distance of each other count as beside
    bool maxxy = false;    // beside is measured along x or along y (the larger gap), not corner to corner
    bool centres = false;  // between the cut centres instead of the nearest edges
    int prl_axis = -1;
    friend bool operator==(const Distances&, const Distances&) = default;
  };
  std::optional<Distances> other_nets, same_net;
  bool stack = true;                   // cuts of one net may sit on each other
  using Box = std::array<int64_t, 4>;  // xl, yl, xh, yh
  bool empty() const { return !other_nets && !same_net; }
  // No cut farther than this from another, edge to edge, is bound.
  int64_t reach() const;
  // Whether a cut of the layer and a cut of the layer below break the rule.
  bool violated(const Box& a, const Box& b, bool one_net) const;
};
// For a cut of this size on `cut` against a cut of that size on `below`; without a size, the largest spacings over
// the classes of that layer. Empty result: no rule between the two layers. Throws std::invalid_argument for table
// text it cannot bound and for a row that names a class `below` does not have.
Cut_cross_spacing cut_cross_spacing(const Cut_layer& cut, const std::string& below_name, const Cut_layer& below, int64_t dbu,
                                    const std::optional<std::array<int64_t, 2>>& cut_size = {}, const std::optional<std::array<int64_t, 2>>& below_size = {},
                                    std::optional<int64_t> upper_enclosure = {});
// Empty when the verifier must retain the conservative layer bound.
std::optional<int64_t> local_cut_spacing(const Cut_rule_set&, const Cut_cross_spacing::Box&, const Cut_cross_spacing::Box&, bool same_net);
// The layers the inter-layer cut spacing rules of a cut layer name. Throws like cut_cross_spacing().
std::set<std::string> cut_cross_layers(const Cut_layer&, int64_t dbu);
// The largest distance of the SPACING ... LAYER statements of a cut layer, for a caller that keeps one distance.
int64_t interlayer_cut_spacing_bound(const Cut_layer&, int64_t dbu);
// Whether a cut layer has an inter-layer rule at all: a cheap test before the calls above.
inline bool has_cut_cross_rules(const Cut_layer& cut) {
  return cut.properties.contains("LEF58_SPACINGTABLE") || cut.properties.contains("LEF58_SPACING")
         || std::ranges::any_of(cut.qualified_spacing, [](const auto& rule) { return !rule.other_layer.empty(); });
}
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
// Whether a statement of the layer about line ends can ask for metal beside the cut too.
bool has_eol_side_enclosure(const Cut_layer&, int64_t dbu);
// Whether a statement of the layer is about the metal around its cuts.
bool has_enclosure_rules(const Cut_layer&);
// Whether the metal of one net around a cut has no more concave corners near it than ENCLOSURE ... CONCAVECORNERS allows.
bool concave_corners_fit(const Cut_layer&, int64_t dbu, bool above, const Rect& cut, std::span<const Rect> metal);
// The rules of a cut layer that no check of LiveHD evaluates, and those of the spacing and enclosure-table properties
// that are not understood. The names of the metals tell a spacing to a metal from one to another cut layer.
std::set<std::string> unchecked_cut_rules(const Cut_layer&, int64_t dbu, const std::vector<std::string>& metals = {});
// Whether a property leaves the layer usable: it is checked, or it is a rule that unchecked_cut_rules() lists.
bool accepted_cut_property(std::string_view name);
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
  // The centre line of the landing wire crosses the cut: no OFFCENTERLINE statement binds.
  bool on_center_line = false;
};
// Whether `metal`, the metal of one net on one side of a cut, gives the cut an enclosure its layer allows there.
bool cut_enclosed(const Cut_layer&, int64_t dbu, bool above, const Layer&, const Rect& cut, std::span<const Rect> metal, const Cut_enclosure_query& query);
// Legal minimum overhangs (x, y) of the landing metal around one cut: meeting any entry suffices. Empty when the
// cut is illegal (its class forbids this orientation). extent is the size of the landing metal through the cut.
// CONCAVECORNERS is about the shape of the landing (concave_corners_fit()) and OTHERWITHINWIDTH is listed by
// unchecked_cut_rules(). Throws std::invalid_argument for enclosure text that is not understood.
std::vector<std::array<int64_t, 2>> cut_enclosures(const Cut_layer&, int64_t dbu, const std::array<int64_t, 2>& cut_size, bool above, const Layer&,
                                                   const std::array<int64_t, 2>& metal_extent, const Cut_enclosure_query& query);
// The least overhang along the wire over those alternatives, for a landing that overhangs the cut by `beside` across it.
// No value when that is too little for every one of them.
std::optional<int64_t> overhang_along(const Cut_layer&, int64_t dbu, const std::array<int64_t, 2>& cut_size, bool above, const Layer&,
                                      const std::array<int64_t, 2>& metal_extent, int64_t beside, const Cut_enclosure_query& query);
// The same without context; the class map is not used.
std::vector<std::array<int64_t, 2>> cut_enclosures(const Cut_layer&, int64_t dbu,
                                                   const std::map<std::string, std::array<int64_t, 2>>&,
                                                   const std::array<int64_t, 2>& cut_size, bool above, const Layer&,
                                                   const std::array<int64_t, 2>& metal_extent,
                                                   Cut_enclosure_policy policy = Cut_enclosure_policy::lef);
// Classic and LEF58 MINIMUMCUT on both landings (widths in microns). Without a known class,
// use the largest requirement. A single physical cut never needs a neighbour to earn its own CUTS.
int minimum_cuts(const Technology&, const std::string& lower, const std::string& upper, double lower_width_um, double upper_width_um,
                 std::string_view cut_class = {});
// In a regular array, WITHIN limits which cuts can be counted together.
struct Cut_array {
  std::string_view cut_class;
  int cuts_per_site;
  std::array<int64_t, 2> count, pitch, size;
  int64_t dbu;
};
bool meets_minimum_cuts(const Technology&, const std::string& lower, const std::string& upper, double lower_width_um, double upper_width_um, const Cut_array&);
// Largest unqualified cut SPACING as a DBU rule distance (0 without any). Empty,
// with *error set when given, for a negative or non-finite spacing ("invalid cut
// spacing") or a result beyond the signed 32-bit range ("unrepresentable cut spacing").
std::optional<int64_t>              unqualified_cut_spacing(const Cut_layer&, int64_t dbu, std::string* error = nullptr);
// Conservative edge separation for the classic conditional, array and orthogonal cut rules of one layer.
int64_t classic_cut_spacing_bound(const Cut_layer&, int64_t dbu);
// The same with LEF58_SPACING and LEF58_KEEPOUTZONE. With the class of a cut (class_of()), only the statements that can
// bind that cut count.
int64_t conditional_cut_spacing_bound(const Cut_layer&, int64_t dbu, int cut_class = Cut_rule_set::no_class);
// Maximum ordinary/default-table edge spacing, rejecting unsupported cut features.
int64_t                             signal_cut_spacing(const Cut_layer&, int64_t dbu);
}  // namespace livehd::physical
