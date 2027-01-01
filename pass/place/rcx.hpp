// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <ostream>
#include <set>
#include <span>
#include <utility>
#include <vector>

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
// The capacitor between two routed wires of different nets. Each wire passes it to the nodes at its ends: up to four couplings,
// that both nets list. They need several times the room of this record, so Snapshot::couplings makes them when they are read.
struct Wire_pair {
  std::array<uint32_t, 2> net;
  std::array<unsigned, 2> lo, hi;  // the nodes at the ends of each wire
  std::array<double, 2> at;        // where the charge sits on each wire: 0 at its lo node, 1 at its hi node
  double ff;
};
// The guide wires over one gcell edge. Before detailed routing every two of them that are of different nets couple, at both ends of
// the edge. Those capacitors grow with the square of the wires: on a full edge they need far more room than the wires that say
// what they are, so Snapshot::couplings makes them when they are read.
struct Bundle {
  struct Wire {
    size_t net;
    unsigned lo, hi;  // its nodes at the two ends
    double scale;     // the part of the edge that it runs along
  };
  std::vector<Wire> wires;
  double pair_ff = 0;  // between two wires along the whole edge, at each end
};
struct Net {
  std::string name;
  physical::Rc_net tree;
  std::vector<physical::Rc_edge> parallel{};
  std::vector<uint32_t> pairs{};                         // those of Snapshot::pairs that it is in
  std::vector<std::pair<uint32_t, uint32_t>> bundled{};  // its wires in the bundles: which bundle, which wire of it
};
struct Snapshot {
  std::vector<Net> nets;
  std::vector<Wire_pair> pairs;
  std::vector<Bundle> bundles;
  std::map<std::string, size_t> fallback;
  std::vector<std::pair<std::string, std::string>> failed;
  std::map<Name, std::string> verilog_instances;
  // A crossing or shield can change a loop's ground capacitance without
  // creating a mutual capacitor. Only loop nets need this reverse index.
  std::map<std::pair<size_t, unsigned>, std::set<size_t>> loop_context;
  void add(const Wire_pair&);  // to both nets
  // Every coupling capacitor of the net.
  [[nodiscard]] std::vector<Coupling> couplings(size_t net) const;
  // The timer takes a tree per driver, including each incident coupling
  // once at unit Miller factor. Windowed SI adjusts only the delta.
  // True for complete routed coverage. For a repair, the same reduction
  // of an unchanged metal loop on both sides also permits comparison.
  // Such a view remains marked approximate for all consumers.
  // Conflicts name failed nets, changed loop reductions and their affected
  // coupling partners. The caller can intersect these with its edited nets.
  bool apply(physical::Parasitics& rc, physical::Parasitics::Stage stage, const Snapshot* baseline = nullptr,
             std::set<std::string>* conflicts = nullptr) const;
  // Frees the trees and the capacitors, for a snapshot that outlives its last apply(). The names of the nets and the reports stay.
  void drop_rc();
  // Debug comparison on identical metal. Keep shielding and ground
  // capacitance, dropping only the mutual capacitors between nets.
  void drop_coupling();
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
// After site legalization the original pin locations and Steiner trees are stale.
// Rebuild the fallback wires in the same frame as the guides.
Snapshot global_route_from_sites(const physical::Floorplan&, const physical::Technology&, const placement::Net_wire_rc&, const gcell::Hints&,
                                 const placement::Layer_capacity_grid&, const Early_rc&);
using Access = std::map<std::string, std::vector<placement::Route_rc_pin>>;
// Keep the router's exact pin landings on unchanged nets. Extract new
// landings from DEF for the edited nets until rollback restores these entries.
Access take_changed_access(Access& access, const std::set<std::string>& changed);
Snapshot detailed_route(const physical::Floorplan&, const physical::Technology&, const physical::Parasitics&, placement::Route_technology_rc,
                        const Access& access = {}, const Rules* rules = nullptr, unsigned threads = 1);
void write_spef(std::ostream&, std::string_view design, const Snapshot&);
}  // namespace livehd::rcx
