// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <ostream>
#include <span>

#include "legroute.hpp"
#include "rcx_rules.hpp"
#include "routed_rc.hpp"
#include "synth/bsyn/backwire.hpp"

namespace livehd::rcx {
// Indices are local to a snapshot. The timing tree plus parallel edges is
// the complete network. Each coupling is listed on both incident nets.
struct Coupling {
  unsigned node;
  size_t other_net;
  unsigned other_node;
  double ff;
};
struct Net {
  std::string name;
  physical::Rc_net tree;
  std::vector<physical::Rc_edge> parallel{};
  std::vector<Coupling> coupling{};
};
struct Snapshot {
  std::vector<Net> nets;
  std::map<std::string, size_t> fallback;
  std::vector<std::pair<std::string, std::string>> failed;
  std::map<Name, std::string> verilog_instances;
  // The timer takes a tree per driver, including each incident coupling
  // once at unit Miller factor. Windowed SI adjusts only the delta.
  void apply(physical::Parasitics& rc, physical::Parasitics::Stage stage) const;
};
// The net of an unplaced estimate with this much metal, with the delays that the timer gives it. `way_um` is the way to each
// sink of a net with repeaters. Without it they are all as far as the mean one.
physical::Rc_net predict(const physical::Unplaced_wire&, double metal_um, const std::string& driver, std::span<const std::string> sinks,
                         std::span<const double> way_um = {});
struct Early_rc {
  placement::Wire_rc wire;
  placement::Route_technology_rc layers;
  double cap_scale = 1;
  const Rules* rules = nullptr;
};
Snapshot placed(const physical::Floorplan&, const physical::Parasitics&, const physical::Pin_locations&, const placement::Layer_capacity_grid&,
                const Early_rc&);
Snapshot global_route(const physical::Floorplan&, const physical::Technology&, const physical::Parasitics&, const gcell::Hints&,
                      const placement::Layer_capacity_grid&, const Early_rc&);
using Access = std::map<std::string, std::vector<placement::Route_rc_pin>>;
Snapshot detailed_route(const physical::Floorplan&, const physical::Technology&, const physical::Parasitics&, placement::Route_technology_rc,
                        const Access& access = {}, const Rules* rules = nullptr);
void write_spef(std::ostream&, std::string_view design, const Snapshot&);
}  // namespace livehd::rcx
