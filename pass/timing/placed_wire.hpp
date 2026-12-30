// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "bind_graph.hpp"
#include "core/physical_rc.hpp"
#include "engine.hpp"
#include "wire.hpp"

namespace livehd::timing::fast {

// The Elmore solution of the wire of one net at every corner.
class Net_solver {
public:
  // The wire capacitance is the total of the tree without the pin capacitances, which the engine adds itself. Delay and
  // slew are per node ([node][corner]). With Timing_model::effective_load the driver sees `near` of the load at its pin and
  // the rest behind `far_res` ([corner], fF and kΩ), and `spread`, per node, is how much earlier a node is with the smallest
  // capacitances of the pins (empty when no pin of the net has a range). Otherwise the three are empty.
  struct Solved {
    std::vector<float> cap, delay, slew, near, far_res, spread;
  };
  // `node_pins` are the engine pins of the first nodes, no_index for a junction. The nodes past its end are junctions.
  // False: the edges do not form a tree.
  bool solve(const Netlist& netlist, std::span<const float> wire_cap, std::span<const Wire_edge> edges, std::span<const uint32_t> node_pins, uint32_t root,
             uint32_t driver, Solved& out);
  bool solve(const Netlist& netlist, const physical::Rc_net& net, std::span<const uint32_t> node_pins, uint32_t root, uint32_t driver, Solved& out);

private:
  void solve_pi(size_t corner, Solved& out) const;
  void solve_early(const Netlist& netlist, std::span<const float> wire_cap, std::span<const uint32_t> node_pins, uint32_t driver, size_t corner, Solved& out);
  Elmore solver_;
  std::vector<Wire_edge> edges_;
  std::vector<float> node_cap_, node_wire_cap_, least_cap_;
};
// Room for what the driver sees of a solved net and for its early edges (Wire_model::near_cap_ff, far_res_kohm, sink_spread_ps), which
// no net has yet. Nothing without Timing_model::effective_load.
void add_solved(Wire_model& wire, const Netlist& netlist);
// Give the net of `driver` this solution.
void set_wire(Wire_model& wire, const Netlist& netlist, std::span<const uint32_t> node_pins, uint32_t driver, const Net_solver::Solved& solved);

// The wires of a placement on a netlist that was bound apart from it: the same instances and ports by name.
class Placed_wires {
public:
  Placed_wires(const Bound_graph& bound, std::shared_ptr<const physical::Parasitics> placed);
  // A net with the readers it had in the placement gets its wire from there. An edited one keeps the wire of the model.
  void apply(Wire_model& wire);
  // The buffer trees that the placement keeps virtual.
  void add_virtual_trees(Wire_model& wire) const;
  // Paths through these pins do not count (Parasitics::timing_cuts).
  [[nodiscard]] std::vector<uint32_t> cut_pins() const;

private:
  [[nodiscard]] uint32_t find(const Pin_label& label) const;
  struct Net {
    uint32_t driver, root, first, count;  // in pins_
    const physical::Rc_net* rc;
  };
  const Bound_graph& bound_;
  std::shared_ptr<const physical::Parasitics> placed_;
  Bound_names names_;
  absl::flat_hash_map<std::string_view, uint32_t> ports_;
  std::vector<Net> nets_;
  std::vector<uint32_t> pins_;
  Net_solver solver_;
};

}  // namespace livehd::timing::fast
