// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <iosfwd>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ann_place.hpp"
#include "interned_name.hpp"
#include "shared_list.hpp"

namespace livehd::physical {
using Orientation = Ann_place::Orientation;
using Status      = Ann_place::Status;
struct Rect {
  double      xl = 0, yl = 0, xh = 0, yh = 0;
  bool        empty() const { return xl >= xh || yl >= yh; }
  bool        contains(const Rect& r) const { return xl <= r.xl && yl <= r.yl && xh >= r.xh && yh >= r.yh; }
  // Positive-area overlap; rectangles sharing only an edge do not overlap.
  bool        overlaps(const Rect& r) const { return xl < r.xh && r.xl < xh && yl < r.yh && r.yl < yh; }
  // Farther than distance from r along either axis.
  bool        farther_than(const Rect& r, double distance) const {
    return xl > r.xh + distance || xh < r.xl - distance || yl > r.yh + distance || yh < r.yl - distance;
  }
  // Overlap or a shared edge segment; a single shared corner point does not touch.
  bool touches(const Rect& r) const {
    const auto x = std::min(xh, r.xh) - std::max(xl, r.xl), y = std::min(yh, r.yh) - std::max(yl, r.yl);
    return x >= 0 && y >= 0 && (x > 0 || y > 0);
  }
  // Empty (possibly inverted) when the rectangles do not overlap.
  Rect intersection(const Rect& r) const {
    return {std::max(xl, r.xl), std::max(yl, r.yl), std::min(xh, r.xh), std::min(yh, r.yh)};
  }
  // Smallest rectangle covering both.
  Rect        hull(const Rect& r) const { return {std::min(xl, r.xl), std::min(yl, r.yl), std::max(xh, r.xh), std::max(yh, r.yh)}; }
  Rect        expanded(double margin) const { return {xl - margin, yl - margin, xh + margin, yh + margin}; }
  Rect        translated(double dx, double dy) const { return {xl + dx, yl + dy, xh + dx, yh + dy}; }
  friend bool operator==(const Rect&, const Rect&) = default;
};
// Union of closed intervals, ascending and disjoint; touching intervals merge.
template <class T>
std::vector<std::pair<T, T>> merge_intervals(std::vector<std::pair<T, T>> intervals) {
  std::ranges::sort(intervals);
  std::vector<std::pair<T, T>> merged;
  for (const auto& interval : intervals) {
    if (merged.empty() || merged.back().second < interval.first) {
      merged.push_back(interval);
    } else {
      merged.back().second = std::max(merged.back().second, interval.second);
    }
  }
  return merged;
}
// DBU conversions. Geometry lands on integral DBU: the nearest integer when
// value is finite, within tolerance of it (floating-point noise; infinity
// accepts plain rounding) and inside the signed 32-bit DEF/OpenDB range.
std::optional<int64_t> rounded_dbu(double value, double tolerance);
// Each coordinate rounded to integral DBU; empty when one is not finite or lies
// farther than tolerance from an integer. The DEF range remains the caller's check.
std::optional<Rect>    snapped_dbu(Rect r, double tolerance);
// Rule distances round up, so a micron spacing or width is never relaxed.
inline double          rule_dbu(double microns, int64_t dbu) { return std::ceil(microns * dbu - 1e-9); }
// Finite integral coordinates within the signed 32-bit DEF/OpenDB range.
inline bool            integral_dbu(const Rect& r) {
  for (auto v : {r.xl, r.yl, r.xh, r.yh}) {
    if (!std::isfinite(v) || v != std::round(v) || std::abs(v) > std::numeric_limits<int32_t>::max()) {
      return false;
    }
  }
  return true;
}
// W/E/FW/FE place a cell with its width and height exchanged.
inline bool swaps_axes(Orientation o) {
  return o == Orientation::W || o == Orientation::E || o == Orientation::FW || o == Orientation::FE;
}
// Qualifiers on PORT and OBS geometry. Distances stay in LEF microns
// when the rectangle is transformed into placed DEF database units.
struct Obstruction_rule {
  enum Kind { layer_default, spacing, design_rule_width } kind             = layer_default;
  double      microns                                                      = 0;
  bool        except_pg_net                                                = false;
  int         mask                                                         = 0;  // LEF mask number, zero for uncolored geometry
  bool        pin_rule                                                     = false;  // Explicit PORT spacing or design rule width.
  bool        has_spacing() const { return kind == spacing; }
  double      spacing_dbu(int64_t dbu) const {
    // Distinct conductors may never touch, even with explicit PIN SPACING 0.
    return pin_rule ? std::max(1., rule_dbu(microns, dbu)) : rule_dbu(microns, dbu);
  }
  friend bool operator==(const Obstruction_rule&, const Obstruction_rule&) = default;
};
struct Shape {
  std::string layer;
  Rect        rect;
  Obstruction_rule obstruction_rule{};
  friend bool operator==(const Shape&, const Shape&) = default;
};
// One source polygon may occupy several rectangular pieces in the physical model.
// An empty vertex list identifies routing-only fringe pieces around a diagonal pin.
struct Polygon_projection {
  size_t                                 pieces;
  std::vector<std::pair<double, double>> vertices;
};
using Polygon_projections = std::map<size_t, Polygon_projection>;
struct Port {
  size_t      first_shape;
  std::string klass;
};
struct Antenna_value {
  std::string keyword, layer;
  double      value;
  friend bool operator==(const Antenna_value&, const Antenna_value&) = default;
};
struct Pin {
  std::string        direction, use;
  std::vector<Shape> shapes;
  std::vector<Port>                                 ports{};
  std::string                                       shape{};
  // An empty oxide key holds values that apply across all antenna models.
  std::map<std::string, std::vector<Antenna_value>> antenna{};
  bool                                              must_join_all_ports = false;
  Polygon_projections                               polygons{};
  bool                                              tristate = false;  // DIRECTION OUTPUT TRISTATE; direction reads "OUTPUT"
  size_t                 port_count() const { return ports.empty() ? size_t(!shapes.empty()) : ports.size(); }
  std::span<const Shape> port_shapes(size_t index) const {
    if (ports.empty()) {
      return shapes;
    }
    const auto begin = ports.at(index).first_shape;
    const auto end   = index + 1 == ports.size() ? shapes.size() : ports.at(index + 1).first_shape;
    if (begin > end || end > shapes.size()) {
      throw std::invalid_argument("invalid LEF port shape range");
    }
    return std::span(shapes).subspan(begin, end - begin);
  }
  size_t                 access_count() const { return must_join_all_ports ? std::max<size_t>(1, port_count()) : 1; }
  std::span<const Shape> access_shapes(size_t index) const {
    return must_join_all_ports ? port_shapes(index) : std::span<const Shape>(shapes);
  }
};
struct Lef_property {
  std::string name, value;
  char        type;
  friend bool operator==(const Lef_property&, const Lef_property&) = default;
};
struct Macro {
  double                     width = 0, height = 0, origin_x = 0, origin_y = 0;
  std::string                site, klass;
  bool                       symmetry_x = false, symmetry_y = false;
  bool                       virtual_proxy = false;  // synthesized RC geometry, not a routable LEF abstract
  std::map<std::string, Pin> pins;
  std::vector<Shape>         obstructions;
  std::set<std::string>      conservative_obstructions;
  std::set<std::string>      blocked_layers;  // OBS layers; routability uses conservative full-footprint blocking
  bool                       fixed_mask = false, symmetry_r90 = false;
  bool                       has_size = true;
  std::string                eeq{}, leq{};
  std::optional<std::string> base_class{};
  std::vector<Lef_property>  properties{};
  // Original zero-area OBS rectangles. Physical algorithms see a one-DBU enclosure on each degenerate axis.
  std::map<size_t, Rect>     line_obstructions{};
  Polygon_projections        obstruction_polygons{};
  // Not in the LEF: set by a loader that also read the liberty, for an integrated clock gate. Its enable and test
  // inputs are data, where a flop's inputs of other spellings than D, SI, SE are taken for asynchronous resets.
  bool clock_gate = false;
  // Only a candidate. The Liberty function decides whether this is a positive-polarity buffer.
  [[nodiscard]] bool clock_buffer_candidate() const {
    unsigned inputs = 0, outputs = 0;
    bool clock = false;
    for (const auto& [name, pin] : pins) {
      inputs += pin.direction == "INPUT";
      outputs += pin.direction == "OUTPUT";
      clock |= pin.use == "CLOCK";
    }
    return clock && inputs == 1 && outputs == 1;
  }
  void                       for_each_shape(const auto& visit) const {
    for (const auto& shape : obstructions) {
      visit(shape);
    }
    for (const auto& [name, pin] : pins) {
      for (const auto& shape : pin.shapes) {
        visit(shape);
      }
    }
  }
};
// Layers whose OBS block power/ground; signal-only OBS remain in blocked_layers.
std::set<std::string> pg_obstruction_layers(const Macro& macro);
// LEF 5.8 `CLASS BLOCK SOFT`: a soft block, the region of a standard-cell
// cluster. Placement moves it in global placement with its full area in
// density and its pins (or center) in wirelength, but it is not a hard macro:
// no macro legalization, halo, channel, track alignment or overlap check, and
// no row legalization. `CLASS BLOCK` and `CLASS BLOCK BLACKBOX` stay hard.
inline bool soft_block(const Macro& m) { return m.klass == "BLOCK SOFT"; }
// A non-CORE master that is not a soft block: the hard-macro placement rules apply.
inline bool hard_macro(const Macro& m) { return !m.klass.starts_with("CORE") && !soft_block(m); }
// Legal row orientations for this footprint: N always, FS with X, FN with Y and S with both. R90 adds the
// rotations of a square footprint (row packers retain the master dimensions) and never widens the others;
// a mirrored rotation also needs X and Y, as in OpenROAD.
inline bool orientation_allowed(const Macro& m, Orientation o) {
  if (swaps_axes(o)) {
    const bool mirrored = o == Orientation::FW || o == Orientation::FE;
    return m.symmetry_r90 && m.width == m.height && (!mirrored || (m.symmetry_x && m.symmetry_y));
  }
  return o == Orientation::N || (o == Orientation::FS && m.symmetry_x) || (o == Orientation::FN && m.symmetry_y)
         || (o == Orientation::S && m.symmetry_x && m.symmetry_y);
}
struct Site {
  double width = 0, height = 0;
  bool                                             symmetry_x = false, symmetry_y = false, symmetry_r90 = false;
  std::string                                      klass{};
  std::vector<std::pair<std::string, Orientation>> row_pattern{};
};
// LEF dimensions remain in microns. A via may be present for placement/import
// even when its geometry cannot yet be used by the native routing oracle.
struct Lef_via {
  std::vector<Shape>    shapes;
  double                resistance = 0;
  bool                  is_default = false;
  std::set<std::string> unsupported;
  bool                                     top_of_stack = false;
  std::string                              foreign_name{};
  std::optional<std::pair<double, double>> foreign_origin{};
  std::optional<Orientation>               foreign_orientation{};
  std::map<std::string, std::string>       properties{};
  friend bool           operator==(const Lef_via&, const Lef_via&) = default;
};
struct Via_rule_layer {
  std::string                          name, direction;
  std::optional<std::array<double, 2>> enclosure, width, spacing;
  std::optional<Rect>                  cut;
  std::optional<double>                resistance;
  friend bool                          operator==(const Via_rule_layer&, const Via_rule_layer&) = default;
};
struct Via_rule {
  bool                        generate = false, is_default = false;
  std::vector<Via_rule_layer> layers;  // LEF order; identify cut/metal by layer type, not index
  std::vector<std::string>    vias;
  std::set<std::string>       unsupported;
  friend bool                 operator==(const Via_rule&, const Via_rule&) = default;
};
struct Cut_enclosure {
  std::string           side;
  double                first, second;
  std::optional<double> width, length, except_extra_cut;
  friend bool           operator==(const Cut_enclosure&, const Cut_enclosure&) = default;
};
struct Array_spacing {
  bool                                long_array;
  double                              cut_spacing;
  std::optional<double>               width{};
  std::vector<std::pair<int, double>> cuts{};
  friend bool                         operator==(const Array_spacing&, const Array_spacing&) = default;
};
struct Cut_spacing {
  double                                distance = 0;
  std::string                           other_layer;
  std::optional<double>                 area;
  std::optional<std::pair<int, double>> adjacent;  // cut count, within distance
  bool                                  center_to_center = false, stack = false, parallel_overlap = false;
  bool                                  same_net = false, pg_only = false, except_same_pg = false;
  friend bool                           operator==(const Cut_spacing&, const Cut_spacing&) = default;
};
struct Cut_layer {
  double                                          width = 0;
  std::vector<double>                             spacing;  // unqualified edge-to-edge distances only
  std::set<std::string>                           unsupported;
  std::map<std::string, std::vector<std::string>> properties;
  // Minimum short/long overhang in microns, below then above the cut.
  std::array<std::array<double, 2>, 2>             enclosure{};
  double                                           resistance = 0;  // LAYER RESISTANCE: ohms per cut, 0 when absent
  std::vector<Cut_enclosure>                       qualified_enclosures{};
  std::vector<std::pair<double, double>>           orthogonal_spacing{};
  std::optional<Array_spacing>                     array_spacing{};
  std::vector<Cut_spacing>                         qualified_spacing{};
  std::optional<std::pair<std::string, std::string>> tsv_layers{};  // explicit LEF58_TYPE TSV endpoints
  friend bool                                     operator==(const Cut_layer&, const Cut_layer&) = default;
};
struct Eol_spacing {
  double                               width = 0, within = 0;
  std::optional<std::array<double, 2>> parallel_edge;  // spacing, within
  bool                                 two_edges = false;
};
struct Wrong_direction_spacing {
  std::optional<double> non_eol_width, prl, length;
};
struct Metal_spacing {
  double                               distance = 0;
  std::optional<std::array<double, 2>> range;
  std::optional<Eol_spacing>           eol;
  std::optional<Wrong_direction_spacing> wrong_direction{};
  std::optional<std::array<double, 2>> other_range{};  // RANGE ... RANGE: the widths of the second wire
};
struct Parallel_spacing {
  std::vector<double>              widths, lengths;
  std::vector<std::vector<double>> spacing;  // indexed by width, then parallel run length
  bool                             same_mask = false, wrong_direction = false;
  std::optional<double> except_end{};                                 // EXCEPTEOL: off for wire ends shorter than this
  std::vector<std::optional<std::array<double, 2>>> except_within{};  // per width row: gaps from low up to high are legal
  bool plain() const { return !same_mask && !wrong_direction; }       // holds for every pair of parallel wires
};
// Both wires select their own row using width and parallel run length.
struct Two_widths_spacing {
  struct Row {
    double              width, prl;
    std::vector<double> spacing;
  };
  std::vector<Row> rows;
  bool same_mask = false, wrong_direction = false;
  int mask = 0;  // of the only mask the table is about; 0 for every mask
  std::optional<double> except_end{};
  bool plain() const { return !same_mask && !wrong_direction && mask == 0; }
  double           spacing(double a, double b, double run) const {
    const auto index = [&](double width) {
      for (size_t i = rows.size(); i-- > 1;) {
        if (width > rows[i].width + 1e-12 && run + 1e-12 >= rows[i].prl) {
          return i;
        }
      }
      return size_t{0};
    };
    return rows.at(index(a)).spacing.at(index(b));
  }
};
struct Min_step {
  double                distance = 0;
  std::string           type;
  std::optional<double> length_sum, adjacent_length, between_length;
  std::optional<int>    max_edges;
  bool                  same_corners = false;
  // LEF58: conditions on the edges beside a short one.
  std::optional<double> other_adjacent_length{}, between_end{};
  std::optional<double> adjacent_end{}, except_end_neighbor{}, min_end_neighbor{};  // NOADJACENTEOL and its conditions
  std::string adjacent_corner{};
  bool except_rectangle = false, concave_ends = false, mixed_corners = false;
};
struct Minimum_cut {
  int                                      cuts;
  double                                   width;
  std::string                              connection{};
  std::optional<double>                    within{};
  std::optional<std::pair<double, double>> length_within{};
  std::string                              cut_class{};
  std::optional<double>                    except_other_width{};
};
struct Min_length_with_cut {
  double length;       // microns of continuous metal through the cut
  bool upper_landing;  // FROMBELOW
  std::vector<std::string> classes;              // every cut when empty
  std::optional<std::array<double, 2>> width{};  // microns across the wire at the cut, both ends included; every width when absent
};
struct Metal_rules {
  bool                                            loaded = false;  // false for synthetic layers without a technology rule model
  double                                          area   = 0;
  std::optional<double> min_width, max_width, wrong_way_min_width, wrong_way_max_width{}, wrong_way_width{};
  std::vector<Metal_spacing>                      spacing;
  std::vector<Parallel_spacing>                   parallel;
  std::vector<Two_widths_spacing>                       two_widths{};
  std::vector<std::array<double, 2>>              min_size;
  std::vector<Min_step>                           min_step;
  std::vector<Minimum_cut>                              minimum_cut{};
  std::vector<Min_length_with_cut> min_length_with_cut{};
  std::vector<std::pair<double, std::optional<double>>> min_enclosed_area{};
  std::optional<std::array<double, 3>>                  protrusion{};
  std::vector<std::array<double, 3>>                    influence{};  // width, within, spacing
  // Preserve extension text for technology-specific parsing. Until interpreted,
  // its PROPERTY entry remains unsupported and the routing oracle must reject it.
  std::map<std::string, std::vector<std::string>> properties;
  std::set<std::string>                           unsupported;
  std::map<std::string, std::vector<std::string>>       modeled_properties{};
  std::set<std::string> unchecked{};  // rules that are understood but not verified
  // The narrowest wire against the preferred direction: the stated minimum, else the default width of such wires.
  std::optional<double> narrowest_wrong_way() const { return wrong_way_min_width ? wrong_way_min_width : wrong_way_width; }
  bool has_landing_rules() const { return !min_length_with_cut.empty() || properties.contains("LEF58_ENCLOSUREWITHEOL"); }
  // The first run-length table that holds for every pair of parallel wires (no mask or wrong-direction condition).
  const Parallel_spacing* plain_parallel() const {
    const auto it = std::ranges::find_if(parallel, &Parallel_spacing::plain);
    return it == parallel.end() ? nullptr : &*it;
  }
};
struct Layer {
  double      width = 0, resistance = 0, capacitance = 0, edge_cap = 0;
  std::string direction;
  double      pitch_x = 0, pitch_y = 0;
  double      offset_x = 0, offset_y = 0;
  bool        has_offset = false;
  double first_last_pitch = 0;  // when positive, tracks repeat in every cell row: the first and last this far from its edges
  Metal_rules rules{};
  std::optional<double> thickness{}, wire_extension{};
};
// Nominal wire width in DBU when it is a positive even integer within the
// signed 32-bit range, so that centerline paths have integral edges.
std::optional<int64_t> wire_width_dbu(const Layer&, int64_t dbu);
enum class Clearance_measure { euclidean, max_xy };
struct Implant_layer {
  double                        width = 0;
  std::map<std::string, double> spacing;  // target implant layer -> minimum spacing in microns
  friend bool                   operator==(const Implant_layer&, const Implant_layer&) = default;
};
// Positive-area overlap is always a conflict, including SPACING 0.
inline bool spacing_conflict(const Rect& a, const Rect& b, double spacing, Clearance_measure measure) {
  if (spacing <= 0) {
    return a.overlaps(b);
  }
  const auto dx = std::max({a.xl - b.xh, b.xl - a.xh, 0.});
  const auto dy = std::max({a.yl - b.yh, b.yl - a.yh, 0.});
  return dx < spacing && dy < spacing && (measure == Clearance_measure::max_xy || dx * dx + dy * dy < spacing * spacing);
}
// LEF geometry is in microns; graph/DEF positions are integer DBU.
struct Same_net_spacing {
  std::string first, second;
  double      spacing;
  bool        stack;
  friend bool operator==(const Same_net_spacing&, const Same_net_spacing&) = default;
};
struct Lef_ndr_layer {
  std::optional<double> width, spacing, wire_extension, resistance, capacitance, edge_cap, diagonal_width;
  friend bool           operator==(const Lef_ndr_layer&, const Lef_ndr_layer&) = default;
};
struct Lef_ndr {
  bool                                 hard = false;
  std::map<std::string, Lef_ndr_layer> layers;
  std::vector<std::string>             vias, use_vias, use_via_rules;
  std::map<std::string, int>           min_cuts;
  std::vector<Same_net_spacing>        same_net;
  friend bool                          operator==(const Lef_ndr&, const Lef_ndr&) = default;
};
struct Layer_antenna {
  bool                          area_diffuse_only = false, side_diffuse_only = false, cumulative_routing_plus_cut = false;
  std::map<std::string, double> factors;
  std::map<std::string, std::vector<std::pair<double, double>>> curves;
};
struct Width_via_rule {
  std::array<double, 2> below, above;  // inclusive width ranges in microns
  std::string           via;
  bool                  pg_only, use_cut_class;
};
struct Max_via_stack {
  int limit = 0;
  std::string bottom, top;  // empty for all routing layers
  friend bool operator==(const Max_via_stack&, const Max_via_stack&) = default;
};
struct Tech_profile;
struct Technology {
  int64_t                          dbu = 1000;
  std::map<std::string, Site>      sites;
  std::map<std::string, Macro>     macros;
  std::map<std::string, Layer>     layers;
  std::vector<std::string>         routing_layers;          // LEF routing-stack order
  double                           manufacturing_grid = 0;  // microns; 0 means unspecified
  std::map<std::string, Lef_via>   vias;
  std::map<std::string, Via_rule>  via_rules;
  std::map<std::string, Cut_layer> cut_layers;
  std::map<std::string, Implant_layer> implant_layers;
  std::set<std::string>                overlap_layers;
  bool                                 use_min_spacing_obs = true;
  Clearance_measure                    clearance_measure   = Clearance_measure::euclidean;
  std::map<std::string, Lef_ndr>                                         nondefault_rules{};
  std::vector<Same_net_spacing>                                          same_net_spacing{};
  std::map<std::string, int>                                             layer_masks{};
  std::map<std::string, std::string>                                     layer_types{};
  std::map<std::string, std::map<std::string, Layer_antenna>>            layer_antenna{};
  // Non-signal layer properties and unmodeled antenna properties on routing and cut layers.
  std::map<std::string, std::map<std::string, std::vector<std::string>>> other_layer_properties{};
  double                                                                 lef_version = 5.8;
  bool        use_min_spacing_pin = false, case_sensitive = true, no_wire_extension_at_pin = false;
  std::string bus_bits = "[]", divider = "/";
  std::map<std::string, std::vector<std::string>>    library_rules{};
  std::map<std::string, std::vector<Width_via_rule>> width_via_rules{};  // indexed by cut layer
  std::optional<Max_via_stack> max_via_stack{};
  std::shared_ptr<const Tech_profile> policy{};  // Optional LIBRARY LHD_POLICY property supplied by a technology LEF.
};
// Resolve the library-wide default when using a macro obstruction for DRC.
Obstruction_rule       effective_obs_rule(const Technology&, const Shape&);
// Manufacturing grid in DBU: 1 when LEF leaves it unspecified, empty when it
// is not a positive integral DBU within the signed 32-bit range.
std::optional<int64_t> manufacturing_grid_dbu(const Technology&, int64_t dbu);
// The routers' base: the index in Technology::routing_layers of the lowest metal with a standard-cell signal pin (CORE
// macros; power pins and virtual proxies excluded), lowered so that two metals stay above it (cells with pins only on upper
// metals); 0 when no cell has a pin. A LEF can list metals below it that cell signals never reach, so choices relative to the
// bottom of the stack count from here.
size_t routing_stack_base(const Technology&);
// Pitch perpendicular to the first signal routing layer, in microns. Zero if no usable grid was supplied.
double signal_track_pitch(const Technology&);
// Like manufacturing_grid_dbu, but empty when LEF leaves the grid unspecified.
std::optional<int64_t> explicit_manufacturing_grid_dbu(const Technology&, int64_t dbu);
struct Row {
  std::string name, site;
  int64_t     x = 0, y = 0, count = 0, step = 0;
  Orientation orientation                        = Orientation::N;
  friend bool operator==(const Row&, const Row&) = default;
};
// A plain, taller CORE SITE can describe a stack of whole base sites. Same-height
// site names and horizontal ROWPATTERNs retain their own placement restrictions.
const std::string& placement_site(const Technology&, const Macro&, const std::string& base);
// Return the site orientation at the given origin, including horizontal ROWPATTERN members.
// An empty master site imposes no name restriction. For a stack, pass the
// same base site on every row so a cell cannot straddle different site bands.
std::optional<Orientation> row_site_at(const Technology&, const Row&, const Macro&, int64_t x, int64_t width, int64_t dbu, const std::string& base = {});
// Component, connection and net names are interned (interned_name.hpp): a design repeats each instance name once
// per connection, and a hierarchical name is about a hundred characters.
struct Component {
  Name        name, macro;
  Ann_place   place;
  friend bool operator==(const Component&, const Component&) = default;
};
// Reserved pinless masks emitted by the fixed-frame replay adapter. Old masks
// are hard; the soft prefix preserves initial-placement-only blockages. These
// are placement constraints, not physical macros or routing obstructions.
enum class Placement_mask { none, hard, soft };
inline Placement_mask placement_mask(const Component& c, const Technology& tech) {
  if (!c.name.starts_with("__lhd_frame_mask_")) {
    return Placement_mask::none;
  }
  const auto m = tech.macros.find(c.macro);
  if (m == tech.macros.end() || m->second.klass.starts_with("CORE") || !m->second.pins.empty()
      || (c.place.status != Status::FIXED && c.place.status != Status::LOCKED) || c.place.orientation != Orientation::N) {
    throw std::invalid_argument("placement mask must be fixed, pinless BLOCK geometry in N orientation: " + c.name);
  }
  return c.name.starts_with("__lhd_frame_mask_soft_") ? Placement_mask::soft : Placement_mask::hard;
}
struct Terminal {
  std::string        name, net, direction;
  int64_t            x = 0, y = 0;
  Orientation        orientation = Orientation::N;
  Status             status      = Status::UNPLACED;
  std::vector<Shape> shapes;  // DEF-local DBU rectangles
  std::string        use                                          = "SIGNAL";
  friend bool        operator==(const Terminal&, const Terminal&) = default;
};
struct Connection {
  Name        instance, pin;
  friend bool operator==(const Connection&, const Connection&) = default;
};
// Timing/demand endpoint identity: "instance:pin", or the bare DEF PIN name.
inline std::string connection_label(const std::string& instance, const std::string& pin) {
  if (instance == "PIN") {
    return pin;
  }
  std::string label;
  label.reserve(instance.size() + 1 + pin.size());
  label.append(instance).append(1, ':').append(pin);
  return label;
}
inline std::string connection_label(const Connection& c) { return connection_label(c.instance, c.pin); }
// Routing geometry uses integer DEF DBU, including via-local coordinates.
// Keep extensions explicit: an omitted extension means half the wire width for
// ordinary nets and zero for special nets. Explicit zero is a flush endpoint.
struct Route_point {
  int64_t                x = 0, y = 0;
  std::optional<int64_t> extension;
  friend bool            operator==(const Route_point&, const Route_point&) = default;
};
struct Route_via {
  std::string name;
  Orientation orientation                                    = Orientation::N;
  friend bool operator==(const Route_via&, const Route_via&) = default;
};
// DEF RECT offsets relative to the preceding route point, on the current
// routing layer (including a layer change through a preceding via).
struct Route_rect {
  int64_t     xl = 0, yl = 0, xh = 0, yh = 0;
  friend bool operator==(const Route_rect&, const Route_rect&) = default;
};
struct Route_path {
  std::string            layer;
  std::optional<int64_t> width;  // mandatory for special wiring, implicit for ordinary signal wiring
  std::string            shape;
  using Steps = std::vector<std::variant<Route_point, Route_via, Route_rect>>;
  Steps                                                         steps;
  std::string                                                   taper_rule;  // width-only DEF NONDEFAULTRULE applied to this path
  bool taper = false;  // TAPER selects the ordinary layer width on a nondefault net.
  [[nodiscard]] Route_path with_steps(std::string on_layer, Steps replacement) const {
    return {std::move(on_layer), width, shape, std::move(replacement), taper_rule, taper};
  }
  friend bool operator==(const Route_path&, const Route_path&) = default;
};
struct Wire {
  std::string             type = "FIXED";
  std::vector<Route_path> paths;
  friend bool             operator==(const Wire&, const Wire&) = default;
};
struct Generated_via {
  std::string                           rule;
  std::array<std::string, 3>            layers;  // bottom metal, cut, top metal
  std::array<int64_t, 2>                cut_size{}, cut_spacing{};
  std::array<int64_t, 4>                enclosure{};  // bottom x/y, top x/y
  std::optional<std::array<int64_t, 2>> row_col, origin;
  std::optional<std::array<int64_t, 4>> offset;
  friend bool                           operator==(const Generated_via&, const Generated_via&) = default;
};
struct Via {
  std::string                  name;
  std::vector<Shape>           shapes;  // explicit rectangular metal and cut shapes, DEF DBU
  std::optional<Generated_via> generated;
  friend bool                  operator==(const Via&, const Via&) = default;
};
struct Net {
  Name                    name;
  std::vector<Connection> connections;
  // Copies share the wires: a power grid can have millions, and every trial that copies a floorplan leaves them as they are.
  Shared_list<Wire> wires{};
  Name                    use{};
  // A cell input or top output without a physical tie master keeps its logical
  // value (0/1) in DEF via + PROPERTY LHD_TIE. Other nets use -1.
  int                     tie = -1;
  friend bool             operator==(const Net&, const Net&) = default;
};
// Unwired ordinary net with at least two endpoints: a signal-routing candidate.
inline bool unrouted_signal(const Net& net) {
  return net.wires.empty() && net.connections.size() >= 2 && (net.use.empty() || net.use == "SIGNAL");
}
struct Track {
  std::string axis, layer;
  int64_t     start = 0, count = 0, step = 0;
  int         mask      = 0;
  bool        same_mask = false;
  // Unmasked, nonempty pattern whose start/step/count fit the signed 32-bit range.
  bool        supported() const {
    return !mask && !same_mask && step > 0 && count > 0 && step <= std::numeric_limits<int32_t>::max()
           && count <= std::numeric_limits<int32_t>::max() && start >= std::numeric_limits<int32_t>::min()
           && start <= std::numeric_limits<int32_t>::max();
  }
  // Inclusive index range of the track coordinates within [lo, hi]; empty when
  // first > last. Requires supported().
  std::pair<int64_t, int64_t> index_range(double lo, double hi) const {
    return {std::max<int64_t>(0, std::ceil((lo - start) / step)), std::min<int64_t>(count - 1, std::floor((hi - start) / step))};
  }
  friend bool operator==(const Track&, const Track&) = default;
};
// Read-only routed snapshots retain all constraints as provenance. Placement
// consumes only the supported rectangular subset through Placement_blockage.
struct Blockage {
  std::string       layer, component;
  bool              placement = false, soft = false, slots = false, fills = false, pushdown = false, except_pg = false;
  double            partial_density = -1;
  int               spacing = -1, design_rule_width = -1, mask = 0;
  std::vector<Rect> rectangles;
  std::vector<std::vector<std::pair<int64_t, int64_t>>> polygons;
  friend bool                                           operator==(const Blockage&, const Blockage&) = default;
};
// DEF placement-only rectangles in absolute DBU. Component association is
// retained for export; moving associated components needs a separate update.
struct Placement_blockage {
  bool              soft = false;
  std::string       component;
  std::vector<Rect> rectangles;
  friend bool       operator==(const Placement_blockage&, const Placement_blockage&) = default;
};
struct Gcell_grid {
  std::string axis;
  int64_t     start = 0, count = 0, step = 0;
  friend bool operator==(const Gcell_grid&, const Gcell_grid&) = default;
};
// Width-only DEF rules, also used as non-owning trial overlays during routing.
using Route_width_rules = std::map<std::string, std::map<std::string, int64_t>>;
// Routed timing snapshots retain the net assignment and spacing constraints of CTS rules.
struct Snapshot_ndr {
  struct Spacing {
    bool hard = false;
    std::map<std::string, int64_t> layers;
    friend bool operator==(const Spacing&, const Spacing&) = default;
  };
  std::set<std::string>                           library_rules{};  // Rule definitions supplied by LEF, referenced from this DEF.
  std::map<std::string, Spacing> spacing;
  std::map<std::string, std::string, std::less<>> net_rules;
  friend bool operator==(const Snapshot_ndr&, const Snapshot_ndr&) = default;
};
struct Placement_exclusion {
  Rect           rect;
  Placement_mask kind = Placement_mask::hard;
};
// The special nets of a DEF text, and the identity of all of the text that decides how they read.
struct Special_nets_text {
  uint64_t id = 0;
  std::vector<Net> nets;
};
struct Floorplan {
  std::string                     design;
  int64_t                         dbu = 1000;
  Rect                            die;
  std::vector<Row>                rows;
  std::vector<Track>              tracks;
  std::vector<Component>          components;
  std::vector<Terminal>           terminals;
  std::vector<Net>                nets;
  std::vector<Placement_blockage> blockages;
  std::vector<Via>                vias;
  std::vector<Net>                special_nets;
  std::vector<Gcell_grid>         gcell_grid;
  Route_width_rules               nondefault_rules;
  std::vector<Blockage>           snapshot_blockages;  // Read-only routed provenance; never placement authority.
  Snapshot_ndr                    snapshot_ndr{};
  // The special nets as the text gave them that this frame was read from: read_def takes them from here for another text with the
  // same ones. Edits of special_nets leave it alone.
  std::shared_ptr<const Special_nets_text> special_nets_text{};
};
Technology                       read_lef(const std::vector<std::string>& paths);
enum class Frame_step { site_width, track_pitch };
// Prefer the DEF grid. Read the LEFs only when the requested step is absent.
int64_t frame_step_dbu(const std::string& def, const std::vector<std::string>& lefs, Frame_step step);
// A net that has the same wires in `known` shares them, and when `known` was read from a text with the same special nets, their text
// is not parsed again. A power grid can have millions of wires, and a flow reads many frames with the same one: the frame that a
// stage starts from, and the read-back of what it wrote. A repair of a routed frame leaves most of its nets as they are.
Floorplan read_def(const std::string& path, const Floorplan* known = nullptr);
Floorplan                        read_def_snapshot(const std::string& path, const Technology* = nullptr);
// read_def and read_def_snapshot of DEF text already in memory (a DEF this process just wrote): the same floorplan and
// the same errors as reading that text from a file named `name`.
Floorplan                        read_def_text(const std::string& text, const std::string& name);
Floorplan read_def_snapshot_text(const std::string& text, const std::string& name, const Technology* = nullptr, const Floorplan* known = nullptr);
// A read_def_snapshot result of a text with no snapshot-only part (no BLOCKAGES, no nondefault rule spacing, net
// assignment or LEF library rule) is what read_def gives for that text: returns true, the floorplan now as read_def
// would have returned it. Otherwise returns false and leaves it unchanged.
bool                             snapshot_as_full_read(Floorplan& fp);
void                             write_def(const Floorplan& floorplan, const std::string& path);
// The same text on a stream: a stage that hands the frame on in memory still serializes it once, for the DEF it delivers.
void                             write_def(const Floorplan& floorplan, std::ostream& out);
std::string                      orientation_name(Orientation orientation);
Orientation                      parse_orientation(const std::string& name);
std::pair<double, double>        orient_point(double x, double y, double width, double height, Orientation orientation);
// Both corners oriented within a width x height frame, normalized.
Rect                             orient_rect(const Rect& r, double width, double height, Orientation orientation);
// Macro-local LEF rectangle (microns) of a placed instance, in unrounded DBU.
Rect                             placed_rect(const Macro&, const Ann_place&, int64_t dbu, const Rect& local);
// Placed overlap-layer rectangles, falling back to the oriented component body.
std::vector<Rect>                placement_outline(const Technology&, const Component&, int64_t dbu);
void                             check_implant_rules(const Technology&, const Floorplan&);
// Center of a macro-local LEF rectangle in the oriented macro frame, in microns.
std::pair<double, double>        oriented_center(const Macro&, const Rect& local, Orientation orientation);
void                             verify_def_roundtrip(const Floorplan& expected, const Floorplan& actual);
// Disjoint hard-first geometry, clipped to the solver domain. Existing fixed
// occupancy is subtracted so overlapping macro bodies are not charged twice.
// Associated components must be fixed: their rectangles cannot silently stay
// behind during macro movement. The original Floorplan remains unchanged.
std::vector<Placement_exclusion> placement_exclusions(const Floorplan& floorplan, const Rect& domain,
                                                      const std::vector<Rect>& fixed_occupancy = {});
// Stage adapter preserving available sites and orientations on a rectangular
// row grid. Missing sites become hard placement rectangles. Restore original
// rows/blockages on final DEF export. Optional routing gaps omit only the bodies
// of original fixed hard macros: LEF obstructions govern routing there.
Floorplan rectangular_placement_frame(const Floorplan& original, const Technology& technology, std::vector<Rect>* routing_gaps = nullptr);
}  // namespace livehd::physical
