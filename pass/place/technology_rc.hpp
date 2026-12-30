// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/physical_rc.hpp"
#include "inou/lefdef/physical.hpp"
#include "steiner_net.hpp"

namespace livehd::placement {
std::pair<double, double> placement_pin_offset(const physical::Macro&, const std::string& pin, physical::Orientation, int64_t dbu);
struct Wire_rc {
  double horizontal_r = 0, horizontal_c = 0, vertical_r = 0, vertical_c = 0;
  std::string source;
  Pin_access access{};
  bool operator==(const Wire_rc&) const = default;
};
// Horizontal R, horizontal C, vertical R, vertical C per micron: the layout of
// Rc_policy::per_um and the buffering producer's directional_rc.
inline std::array<double, 4> per_um(const Wire_rc& wire) { return {wire.horizontal_r, wire.horizontal_c, wire.vertical_r, wire.vertical_c}; }
struct Layer_rc {
  double r = -1, c = -1;  // ohm/um and fF/um; negative means uncharacterized
};
struct Wire_coupling {
  // Ground and per-adjacent-track capacitance (fF/um at nominal pitch).
  std::map<std::string, std::pair<double, double>> coupling_ff_um;
  double via_ff = 0;
};
Wire_coupling read_wire_coupling(const std::string& path);
struct Route_technology_rc : Wire_coupling {
  std::map<std::string, Layer_rc> layers;
  std::set<std::string> characterized;  // layers the RC file itself names with set_layer_rc
  std::map<std::string, double> cut_resistance_ohm;
  std::map<std::string, double> via_resistance_ohm;
  std::string source;
  std::optional<double> via_resistance(const physical::Technology&, const std::string& cut, const std::string& via) const;
};
// Physical routing uses each layer's characterization and via resistance;
// a generic set_wire_rc -signal estimate never substitutes for missing layers.
// LEF fixed-via resistances are retained; set_layer_rc -via names cut layers.
Route_technology_rc technology_route_rc(const physical::Technology&, const std::string& liberty, const std::string& rc_file);
// Synthesis without a routing LEF: the RC file declares its own layer names. Use its signal policy or,
// without one, the mean of its characterized layers (there are no preferred routing directions yet).
Wire_rc unplaced_file_rc(const std::string& liberty, const std::string& rc_file);
// Ohm/um and fF/um. Explicit R,C override technology data. Technology files
// contain literal set_wire_rc/set_layer_rc data, optionally set_cmd_units;
// commands are parsed as data and never executed. Unspecified units come from
// the first Liberty library header, matching its technology command units.
Wire_rc technology_wire_rc(const physical::Technology& tech, const std::string& liberty, const std::string& rc_file, double resistance = -1,
                           double capacitance = -1, double rc_pessimism = 1, std::optional<std::string_view> liberty_text = std::nullopt);
struct Net_wire_rc {
  Wire_rc signal, clock;
  std::map<std::string, Wire_rc> clock_by_rule{};
};
// Directional pin bounding-box spans summed over the placed nets, in DEF DBU.
using Wire_span = std::array<double, 2>;
std::optional<Wire_span> placed_wire_span(const physical::Floorplan&, const physical::Technology&);
struct Clock_wire_context {
  const physical::Floorplan* floorplan = nullptr;
  const Wire_coupling* coupling = nullptr;
  std::optional<Wire_span> placed_span{};
};
// A clock-specific set_wire_rc overrides the common estimate on clock nets.
// clock_layers replaces the clock RC by the layer RC of the layers the clock is routed on, averaged by direction:
// "M6-M7" (a range in routing order), "M4,M6" (a list), or "auto" (the two highest routing layers the RC file
// characterizes with set_layer_rc; nothing changes when it has none). Empty keeps the clock wire RC of the file.
Net_wire_rc technology_net_wire_rc(const physical::Technology& tech, const std::string& liberty, const std::string& rc_file, double resistance = -1,
                                   double capacitance = -1, double rc_pessimism = 1, std::optional<std::string_view> liberty_text = std::nullopt,
                                   std::string_view clock_layers = {}, Clock_wire_context context = {});
// The clock model of the nondefault rule shared by the most USE CLOCK nets of the floorplan (the default rule wins a tie
// and covers nets without a rule). Clock planning and placement price every clock net with this one model.
const Wire_rc& dominant_clock_rc(const Net_wire_rc&, const physical::Floorplan&);
// A net that estimate_floorplan_rc gives a wire: a signal with at least two pins.
bool has_placed_wire(const physical::Net&);
// The wire model of a net by its use and its routing rule.
const Wire_rc& net_wire_rc(const physical::Floorplan&, const physical::Net&, const Net_wire_rc&);
// Driver-aware clock/signal RC for a mapped physical timing checkpoint.
physical::Parasitics estimate_floorplan_rc(const physical::Floorplan&, const physical::Technology&, const Net_wire_rc&);
// Optional per-driver calibration for the native leaf and trunk wires in a placement trial.
physical::Parasitics estimate_floorplan_rc(const physical::Floorplan&, const physical::Technology&, const Net_wire_rc&,
                                           const std::map<std::string, Wire_rc>& driver_rc, std::optional<std::span<const size_t>> subset = {},
                                           physical::Pin_locations* pin_locations = nullptr);
// One net's driver-aware Steiner RC from pin labels and positions in DBU.
// The driver label must occur in pins, in any position. Pathological large
// nets exceeding the driver-aware work bound use spatial FLUTE groups and an
// acyclic spanning tree, setting *approximate. All-zero wire RC uses one ideal
// junction independently of pin positions (post-synthesis timing seeds).
physical::Rc_net steiner_rc(std::string driver, const std::vector<std::pair<std::string, std::pair<double, double>>>& pins, const Wire_rc& wire, double dbu,
                            bool* approximate = nullptr);
// Put the pins of cells below their access stacks, even the ones at a junction of the tree: each pin has a leaf edge of its own.
void add_pin_access(physical::Rc_net& tree, const Pin_access& access);
// Where the pins of a frame are, in DBU. The cells of the frame can move meanwhile, but none can come or go.
class Floorplan_pins {
public:
  Floorplan_pins(const physical::Floorplan& frame, const physical::Technology& tech);
  struct Pose {
    double x = 0, y = 0;
    bool drives = false;
  };
  // Empty: the cell or the port has no place yet.
  [[nodiscard]] std::optional<Pose> pose(const physical::Connection& pin) const;
  [[nodiscard]] const physical::Component& cell(const Name& instance) const { return *instances_.at(instance); }
  // A net as steiner_rc takes it. Throws std::invalid_argument for a pin without a place, and unless one pin drives the net.
  struct Placed_net {
    std::string driver;
    std::vector<std::pair<std::string, std::pair<double, double>>> pins;
  };
  [[nodiscard]] Placed_net net(const physical::Net& net) const;

private:
  const physical::Floorplan& frame_;
  const physical::Technology& tech_;
  std::unordered_map<Name, const physical::Component*, Name::Identity_hash> instances_;
  std::unordered_map<std::string_view, const physical::Terminal*> ports_;
};
}  // namespace livehd::placement
