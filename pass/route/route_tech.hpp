// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/routing_rules.hpp"

namespace livehd::routing {
// What the track-interval router needs to know about a technology, read from the technology LEF.
//
// The router's model: every signal wire is a default-width interval on a track of a unidirectional layer, and every
// via is one default via at a crossing of two tracks. A layer then needs six lengths, all in DEF database units:
//   w       default wire width
//   e2e     gap two wire ends on one track keep (end-of-line and end-to-end spacing)
//   cs      along-track gap facing ends on neighbouring tracks keep (corner spacing); 0 when the tracks are far enough
//           apart for the ordinary spacing
//   minlen  shortest piece (minimum area over the width, or MINSIZE)
//   ext     how far a wire runs past the centre of a via (the via's metal along the wire, or half of MINSIZE)
//   wide    spacing kept from metal wider than a wire
// and one across the track:
//   bump    how far the widest default via pad sticks out beside a wire; 0 when the pads are as wide as the wire
struct Tech_layer {
  std::string name;
  bool horiz = false;
  int w = 0, spacing = 0, e2e = 0, cs = 0, minlen = 0, ext = 0, wide = 0, bump = 0;
  int pitch = 0;            // minimum gap between preferred DEF tracks, or the preferred LEF pitch
  std::vector<int> tracks;  // sorted, distinct preferred track coordinates when a DEF is supplied
  int64_t min_area = 0;     // minimum area in squared database units, 0 when the LEF states none
  // LEF58_RECTONLY: every connected polygon of the layer has to be a rectangle, so no metal may run across
  // the tracks between two wires on neighbouring tracks.
  bool rect_only = false;
  // Spacing kept from metal at least this wide (LEF width table), ascending; empty when the LEF has none.
  std::vector<std::pair<int, int>> width_spacing;
  // The width table by parallel run length (SPACINGTABLE PARALLELRUNLENGTH), kept only when the spacing depends on the
  // run (more than one length column): prl_len ascending, and per width row (ascending)
  // the spacing of each column. A short piece beside wide metal (a via pad next to a macro obstruction) then keeps the
  // short-run spacing instead of the largest entry of its row.
  std::vector<int> prl_len;
  std::vector<std::pair<int, std::vector<int>>> prl_rows;
};
// The default via between two neighbouring layers. Rectangles are relative to the via origin, in DEF units.
struct Tech_cut {
  std::string name, via;                // cut layer and LEF via name
  std::string lower, upper;             // metal layers it joins
  int hx = 0, hy = 0, space = 0;        // half sizes of the cut and the cut-to-cut spacing
  physical::Rect lower_pad, upper_pad;  // via metal on the two layers
  int cuts = 1;                         // how many cuts the cut counts as (CUTS of its LEF58 cut class)
  std::string cut_class{};              // selects the MINIMUMCUT count at a pin of nondefault width
  // How far a default-width wire has to run past the cut centre for the enclosure rules of the cut layer
  // (0: the pad is enough). The lower one stays 0 on the pin via, whose landing is the pin.
  int lower_reach = 0, upper_reach = 0;
  // Check the enclosure supplied by the joined pin or wire rectangles at the via centre.
  bool enclosed(const physical::Technology&, int64_t dbu, bool above, std::span<const physical::Rect>, int x, int y) const;
  // LEF58_MAXSPACING binds the class of the cut: another cut of the layer has to lie within this distance. Set only
  // when the layer has no single-cut via of a class without the rule; the router then counts the vias left alone.
  int lonely = 0;
  std::string note;  // a rule of the cut layer the via does not always meet (see Tech_stack::notes)
  // LEF58_ENCLOSURE PARALLEL asks more metal over (or under) a cut that has a neighbour wire near it than this via
  // has. The via is legal as long as no other wire of that metal is in the window the statements watch, and the
  // router keeps it so: no metal on another track whose edge is nearer than keep_across to the via centre, across
  // the tracks, and that reaches into [-keep_along, +keep_along] of it along them. 0 across: no condition.
  int lower_keep_across = 0, lower_keep_along = 0, upper_keep_across = 0, upper_keep_along = 0;
  bool keeps_neighbours_away() const { return lower_keep_across > 0 || upper_keep_across > 0; }
  // Inter-layer cut spacing: what the cut of this via keeps from the cut of the via of the cut layer below it in the
  // stack (LEF58_SPACINGTABLE with LAYER, SPACING ... LAYER). Empty without such a rule, and on the pin via.
  physical::Cut_cross_spacing below;
};
struct Tech_stack {
  std::string pin_layer;                 // the layer standard-cell pins are on; not routed
  bool pin_horiz = false;                // the pin shapes are mostly wider than tall (pin_shapes_horizontal)
  int first_signal = 0, signal_end = 0;  // [first_signal, signal_end) permits through wires
  std::vector<Tech_layer> layers;        // routed layers, bottom up
  std::vector<Tech_cut> cuts;            // cuts[k] joins layers[k - 1] (the pin layer for k == 0) and layers[k]
  int grid = 1;                          // manufacturing grid
  std::vector<std::string> unused;       // top layers left out because their via pad does not fit the tracks below
  std::string blocked;                   // why no via continues the stack above its last layer, when a rule is the reason
  // WARNING: cut rules the default vias do not meet and the router does not enforce (a waived EOL side overhang,
  // LEF58_MAXSPACING without a repair). Not empty means the routes can violate the technology LEF.
  std::vector<std::string> notes;
};
// Whether the standard-cell signal pins on `pin_layer` are mostly wider than tall (counted over the rectangles of the
// CORE macros); the LEF direction of the layer on a tie. The pin via's landing has to be narrow across the pin shapes.
bool pin_shapes_horizontal(const physical::Technology& tech, const std::string& pin_layer);
// Half-open indices in LEF order for an inclusive LOW:HIGH constraint. Empty limits select the whole stack.
std::pair<std::size_t, std::size_t> signal_layer_range(const std::vector<std::string>& order, std::string_view limits);
// The LEF routing layers signal wires may use, bottom-up in LEF order: the inclusive LOW:HIGH `limits` (route.layers), else
// the detected technology profile's signal metals (the router's default), else every layer from the lowest standard-cell
// signal-pin metal up. Pick "the first horizontal routing layer" for pins from here, not from Technology::routing_layers: a
// LEF can list metals signals never use.
std::vector<std::string> signal_routing_layers(const physical::Technology& tech, std::string_view limits = {});
// Through-wire metals for global capacity. On stacks with a dedicated pin layer, escape is the first
// reachable metal above it. Two-metal estimates use both directions, including the pin metal.
struct Capacity_layers {
  std::string escape;
  std::vector<std::string> signals;
};
Capacity_layers derive_capacity_layers(const physical::Technology&, int64_t dbu, const std::function<bool(const std::string&, bool)>& has_tracks,
                                       bool route_escape, std::string_view limits = {});
// Local access for one LEF port. Coordinates and via pads are in DBU. Empty track/stop spans allow
// any manufacturing-grid phase before placement. A visitor returning true stops the search.
struct Row_pin_port {
  Row_pin_port(const physical::Technology&, const physical::Signal_metal_rules&, const physical::Macro&, const physical::Pin&, size_t port, const Ann_place&,
               int64_t dbu);
  bool visit(const std::string& pin_layer, const std::string& wire_layer, const Tech_cut* via, std::span<const int> tracks, std::span<const int> stops,
             const std::function<bool(int, int)>& visitor) const;

private:
  const physical::Technology& tech;
  const physical::Signal_metal_rules& rules;
  int64_t dbu;
  std::map<std::string, std::vector<physical::Rect>> metal;
  std::map<std::string, std::vector<physical::Shape>> obstacles;
};

// Library inventory tests potential access on the connected LEF stack before an instance has a row or DEF tracks.
// `route_layers` (synth.route.layers, LOW:HIGH) caps the stack at its top metal: a pin reachable only above it is not
// accessible. Lower metals stay available for pin access, as in the router. Empty: the whole connected stack.
class Row_pin_access {
  const physical::Technology& tech;
  physical::Signal_metal_rules rules;
  std::vector<std::string> wires;
  std::vector<Tech_cut> cuts;

public:
  Row_pin_access(const physical::Technology&, std::string_view route_layers);
  bool allows(const physical::Macro&, std::span<const std::string_view> names) const;
  bool allows(const physical::Macro& master, std::initializer_list<std::string_view> names) const { return allows(master, std::span(names)); }
};

// Follow single-cut vias from the lowest standard-cell signal-pin metal through preferred-direction tracks.
// With no pin geometry use the lowest LEF routing layer. limits optionally bounds signal wires to LOW:HIGH.
Tech_stack derive_tech_stack(const physical::Technology& tech, int64_t dbu, const std::function<bool(const std::string&, bool)>& has_tracks,
                             bool keep_unfit_top = false, std::string_view limits = {}, std::span<const physical::Track> tracks = {});
}  // namespace livehd::routing
