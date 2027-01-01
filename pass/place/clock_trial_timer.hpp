// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "core/interned_name.hpp"
#include "core/physical_rc.hpp"
#include "hhds/graph.hpp"
#include "inou/lefdef/physical.hpp"
#include "pass/timing/physical_rank.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
// The wires of a layout whose nets influence each other: all but those of the clock, which have the wire models of their nets. The map holds
// the wire models of single drivers.
struct Clock_rc_estimate {
  physical::Parasitics rc;
  size_t fallbacks = 0;  // nets whose neighbors it could not tell
};
using Clock_rc_estimator = std::function<Clock_rc_estimate(const physical::Floorplan&, const std::map<std::string, Wire_rc>&)>;

// Times the layouts of a clock search, one after the other. Two of them mostly differ in the clock tree alone, so a net with the same pins
// at the same places keeps the wire that was estimated and solved for it. With an `estimate` the nets beside the clock keep theirs only
// together. The graph, its binding and the arrivals are made for each layout: any change of the tree moves all clock arrivals a little, and
// among equal paths the timer takes the one with the lower pin numbers, which follow from the whole graph.
class Clock_trial_timer {
public:
  // Without `keep_wires` the wires of all nets are made for each layout, too.
  Clock_trial_timer(std::unique_ptr<timing::fast::Physical_ranker> timer, const physical::Technology& tech, const Net_wire_rc& wire_rc,
                    const Clock_rc_estimator& estimate, bool keep_wires);
  // Another one that starts with the wires of this one, for a search that runs beside it.
  [[nodiscard]] std::unique_ptr<Clock_trial_timer> twin() const;
  // `branch_rc`: the wire models of single drivers. The result is the number of nets that kept their wires.
  size_t evaluate(const physical::Floorplan& floorplan, const std::map<std::string, Wire_rc>& branch_rc);

  // Among the wires of the last layout, see Clock_rc_estimate.
  [[nodiscard]] size_t fallbacks() const { return fallbacks_; }
  // The timing of the last layout.
  [[nodiscard]] const timing::fast::Engine& engine() const { return *timer_->engine(); }
  [[nodiscard]] const timing::fast::Netlist& netlist() const { return *timer_->bound()->netlist; }
  [[nodiscard]] timing::fast::Engine::Hold_path worst_hold_path(uint32_t endpoint) { return timer_->worst_hold_path(endpoint); }
  // A pin number belongs to one layout, its label to all of them.
  [[nodiscard]] Pin_label label(uint32_t pin);

private:
  // An instance or a port.
  struct Site {
    Name master;
    Ann_place place;
    uint32_t version = 0;                    // changes with the master and the place
    uint32_t cell = timing::fast::no_index;  // in the netlist of the last layout
  };
  // What a net needs to get its wire again, in the order of its pins.
  struct Net_wire {
    struct Pin {
      Pin_label label;
      uint32_t version, local;  // of its site, and among the pins of its cell
      uint32_t node;            // index in the solved RC tree, including junctions
    };
    std::vector<Pin> pins;
    uint32_t driver, nodes;
    bool coupled;
    const Wire_rc* model;
    timing::fast::Net_solver::Solved solved;
  };

  void locate(const physical::Floorplan& floorplan);
  [[nodiscard]] const Site* site_of(const Pin_label& pin) const;
  size_t fill_wires(const physical::Floorplan& floorplan, const std::map<std::string, Wire_rc>& branch_rc, timing::fast::Wire_model& wires);

  std::unique_ptr<timing::fast::Physical_ranker> timer_;
  const physical::Technology& tech_;
  const Net_wire_rc& wire_rc_;
  const Clock_rc_estimator& estimate_;
  bool keep_wires_;
  std::unique_ptr<hhds::GraphLibrary> library_;
  std::shared_ptr<hhds::Graph> graph_;
  absl::flat_hash_map<Name, Site, Name::Identity_hash> instances_, ports_;
  absl::flat_hash_map<Name, Net_wire, Name::Identity_hash> wires_;  // by net
  size_t coupled_ = 0;                                              // the nets that the last `estimate` was for, without those of the clock
  size_t fallbacks_ = 0;                                            // of the last `estimate`
  std::vector<std::shared_ptr<const Wire_rc>> branch_models_;       // each one once
  timing::fast::Net_solver solver_;
  std::vector<Name> cell_name_;  // of the last layout
  std::vector<Name> pin_name_;   // of the cell types
};
}  // namespace livehd::placement
