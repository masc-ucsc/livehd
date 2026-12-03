// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/physical_rc.hpp"
#include "inou/lefdef/physical.hpp"

namespace livehd::placement {
std::pair<double, double> placement_pin_offset(const physical::Macro&, const std::string& pin, physical::Orientation, int64_t dbu);
struct Wire_rc {
  double      horizontal_r = 0, horizontal_c = 0, vertical_r = 0, vertical_c = 0;
  std::string source;
  bool operator==(const Wire_rc&) const = default;
};
// Horizontal R, horizontal C, vertical R, vertical C per micron: the layout of
// Rc_policy::per_um and the buffering producer's directional_rc.
inline std::array<double, 4> per_um(const Wire_rc& wire) {
  return {wire.horizontal_r, wire.horizontal_c, wire.vertical_r, wire.vertical_c};
}
struct Layer_rc {
  double r = -1, c = -1;  // ohm/um and fF/um; negative means uncharacterized
};
struct Route_technology_rc {
  std::map<std::string, Layer_rc> layers;
  std::set<std::string>           characterized;  // layers the RC file itself names with set_layer_rc
  std::map<std::string, double>   cut_resistance_ohm;
  std::map<std::string, double>   via_resistance_ohm;
  std::string                     source;
  // Coupling-aware routed wire capacitance (synth.route.timing_coupling), fF/um per layer: a ground part and a part per
  // adjacent track (either side) that another net's metal occupies, plus fF per via. Empty: the layer C above. Only
  // routed_rc reads it, and only when it is given the floorplan's Route_tracks.
  std::map<std::string, std::pair<double, double>> coupling_ff_um;
  double                                           via_ff = 0;
};
// Physical routing uses each layer's characterization and via resistance;
// a generic set_wire_rc -signal estimate never substitutes for missing layers.
// LEF fixed-via resistances are retained; set_layer_rc -via names cut layers.
Route_technology_rc technology_route_rc(const physical::Technology&, const std::string& liberty, const std::string& rc_file);
// Ohm/um and fF/um. Explicit R,C override technology data. Technology files
// contain literal set_wire_rc/set_layer_rc data, optionally set_cmd_units;
// commands are parsed as data and never executed. Unspecified units come from
// the first Liberty library header, matching its technology command units.
Wire_rc             technology_wire_rc(const physical::Technology& tech, const std::string& liberty, const std::string& rc_file,
                                       double resistance = -1, double capacitance = -1, double rc_pessimism = 1,
                                       std::optional<std::string_view> liberty_text = std::nullopt);
struct Net_wire_rc {
  Wire_rc signal, clock;
};
// A clock-specific set_wire_rc overrides the common estimate on clock nets.
// clock_layers replaces the clock RC by the layer RC of the layers the clock is routed on, averaged by direction:
// "M6-M7" (a range in routing order), "M4,M6" (a list), or "auto" (the two highest routing layers the RC file
// characterizes with set_layer_rc; nothing changes when it has none). Empty keeps the clock wire RC of the file.
// The platform's set_wire_rc -clock is a pessimistic average: on ASAP7 it is about 3.5 times the resistance of the
// layers that carry the long clock arms (M6 and M7), which overestimates a 600 um arm by about 100 ps. The layered
// capacitance is 10% below the layer tables: the double-spaced rule the hand-off routes the trunks with.
Net_wire_rc technology_net_wire_rc(const physical::Technology& tech, const std::string& liberty, const std::string& rc_file,
                                   double resistance = -1, double capacitance = -1, double rc_pessimism = 1,
                                   std::optional<std::string_view> liberty_text = std::nullopt, std::string_view clock_layers = {});
// Driver-aware clock/signal RC for a mapped physical timing checkpoint.
physical::Parasitics estimate_floorplan_rc(const physical::Floorplan&, const physical::Technology&, const Net_wire_rc&);
// Optional per-driver calibration for the native leaf and trunk wires in a placement trial.
physical::Parasitics estimate_floorplan_rc(const physical::Floorplan&, const physical::Technology&, const Net_wire_rc&,
                                           const std::map<std::string, Wire_rc>& driver_rc, std::optional<std::span<const size_t>> subset = {});
// One net's driver-aware Steiner RC from pin labels and positions in DBU.
// The driver label must occur in pins, in any position. Pathological large
// nets exceeding the driver-aware work bound use spatial FLUTE groups and an
// acyclic spanning tree, setting *approximate. All-zero wire RC uses one ideal
// junction independently of pin positions (post-synthesis timing seeds).
physical::Rc_net    steiner_rc(std::string driver, const std::vector<std::pair<std::string, std::pair<double, double>>>& pins,
                               const Wire_rc& wire, double dbu, bool* approximate = nullptr);
}  // namespace livehd::placement
