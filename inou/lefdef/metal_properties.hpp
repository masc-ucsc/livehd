// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "physical.hpp"

// LEF58 properties of a routing layer, read for the routing oracle (routing_rules.hpp). Every statement ends in one of three
// ways: it is enforced; it is enforced for more metal than it names, because a condition depends on something a pair of
// rectangles does not show (a cut, a third wire, a mask); or it is listed as unchecked for the user to cover with sign-off
// DRC. Text that is not understood is an error of the layer, never dropped.
namespace livehd::physical {
// The statements of a property, each with its semicolon. Text after the last semicolon is a statement without one.
std::vector<std::string> lef58_statements(const std::string& text);
// Fold LEF58 statements that feed the classic LEF rule model into it. All or nothing: false leaves the rules unchanged and
// gives the reason in `error`.
bool compile_lef58_metal_property(Metal_rules&, const std::string& name, const std::string& value, std::string* error = nullptr);
// Import one property: fold what the classic model holds and keep the other statements as text for the oracle. SPACING and
// SPACINGTABLE statements are independent rules and fold one by one.
void add_lef58_metal_property(Metal_rules&, const std::string& name, const std::string& value);
// LEF58_PITCH in microns: the distance between tracks by axis. With FIRSTLASTPITCH the tracks repeat in every cell row, the
// first and the last this far from its edges.
struct Track_pitch {
  double x = 0, y = 0;
  std::optional<double> first_last{};
};
// Throws std::invalid_argument for text that is not understood.
Track_pitch lef58_track_pitch(const std::string& statement);

// Distances below are DEF database units, rounded up. Thresholds that a value has to exceed keep their fraction.

// SPACING ... ENDOFLINE and SPACING ... EOLPERPENDICULAR: what a wire end keeps from the edges it faces.
struct Eol_rule {
  double width = 0, spacing = 0, within = 0;              // for ends shorter than width
  std::optional<double> end_to_end{};                     // between two ends, which then need no WITHIN; else they keep `spacing` too
  std::optional<double> other_end_width{};                // a facing edge of this length or longer is no end
  double extension = 0;                                   // two ends also face each other when this much longer on each side
  std::optional<double> opposite_width{};                 // off for facing metal at least this deep
  std::optional<double> max_length{};                     // off for longer wires
  std::optional<std::array<double, 2>> end_projection{};  // spacing of an edge that faces only this much of the end
  std::optional<std::array<double, 2>> except_exact{};    // off for ends of exactly this length facing an edge of at most that
  std::optional<bool> vertical_edge{};                    // the only orientation of the end these distances apply to
  bool exact_width = false, same_mask = false;
};
struct Eol_keepout {
  double min_width, width, backward, side, forward;
  bool corner_only;
  std::optional<bool> vertical_edge{};
  std::optional<std::array<double, 2>> except_within{};
  std::optional<bool> except_from_front{};  // exempt neighbours entering through the front (true) or back edge
  std::optional<double> exact_aligned{};    // replaces the extensions between aligned ends of equal width
};
// EOLEXTENSIONSPACING: ends grow by the extension of the first row above their length, then keep the spacing.
struct Eol_extension {
  struct Row {
    double width, extension, end_to_end;
  };
  double spacing = 0;
  std::vector<Row> rows{};
  std::optional<double> other_width{};  // only against wires narrower than this
  bool parallel_only = false, except_ends = false, same_mask = false;
};
// CORNERSPACING CONVEXCORNER: the last row below the width of the wire at the corner applies.
struct Corner_rule {
  struct Row {
    double width, horizontal, vertical;
  };
  std::vector<Row> rows{};
  bool corner_to_corner = false;                    // Euclidean between corners; otherwise a box around the corner
  std::optional<double> except_end{}, only_ends{};  // corners of ends shorter than this are exempt, or the only ones that count
  bool same_mask = false;
};
// SPACINGTABLE DIRECTIONALSPANLENGTH: spacing along one axis by the extent of each wire along that axis.
struct Span_spacing {
  struct Row {
    double span = 0;
    std::optional<double> exact{}, to_min_span{}, self_exact{};  // distances that are legal although below the spacing
    std::optional<double> end_spacing{};                         // between ends exempt from the table
    bool except_ends = true;
    std::vector<double> spacing{};  // by projection
  };
  struct Exact {
    double first, second, projection;
    std::vector<double> distances;
  };
  bool wrong_direction = false, same_mask = false;
  std::optional<double> except_end{};
  std::vector<double> projections{};
  std::vector<Row> rows{};
  std::vector<Exact> exact{};
};
// WIDTHTABLE and SPANLENGTHTABLE: each value is exact but the last, which is a minimum.
struct Width_table {
  std::vector<double> values{};
  std::optional<double> except_other{};           // SPANLENGTHTABLE: only for metal extending farther than this across
  std::vector<std::array<double, 2>> minimums{};  // or, by extent across, a plain minimum
  bool allows(double value, double across) const;
};
// Rectangular AREA tests. An edge range applies to the longest edge.
struct Area_rule {
  double area = 0, min_edge = 0;
  std::optional<double> except_width{}, except_edge{}, rect_width{};
  std::vector<std::array<double, 2>> except_sizes{};
  std::optional<std::array<double, 2>> except_step{};
};
struct Metal_extension {
  std::vector<Eol_rule> eol{};
  std::vector<Eol_keepout> keepouts{};
  std::vector<Eol_extension> end_extensions{};
  std::vector<Corner_rule> corners{};
  std::vector<Span_spacing> spans{};
  std::vector<Area_rule> areas{};
  double polygon_area = 0;                                      // AREA ... EXCEPTRECTANGLE: metal of any other shape
  std::vector<std::vector<std::array<double, 2>>> min_sizes{};  // short and long side; one pair of each list has to fit
  double same_mask_spacing = 0;
  double boundary = 0;
  std::vector<std::pair<double, double>> end_bands{};
  Width_table widths{}, wrong_way_widths{};
  std::array<std::vector<Width_table>, 2> spans_allowed{};  // across, then along the preferred direction
  double grid = 0;
  double query_radius = 0;
  double lateral = 0;  // largest across-track extent of any rule
  std::vector<Track> tracks{};
  bool right_way = false, explicit_tracks = false;
  std::optional<double> off_grid_width{};  // wider wires need no track
  std::string error{};
  std::set<std::string> unchecked{};

  // Read the properties of a layer. What is understood leaves layer.rules.properties; every problem lands in `error`.
  // `nearest_windows` rounds the reach of keepouts to the nearest unit (see Signal_metal_rules).
  void read(Layer& layer, int64_t dbu, bool nearest_windows = false);
  // A rule looks this far around metal, and this far across a wire.
  void reach(double radius, double across);
};
}  // namespace livehd::physical
