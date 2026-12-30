// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <limits>
#include <vector>

// Where the stages of a planned buffer tree go when its net spans several modules.
//
// The timer plans a tree as if all loads of the net hung on one wire: how many stages a load is away from the driver, how many loads
// a stage has, and which loads stay on the driver. In the netlist a module reads the net through one port, and everything
// that it takes from there is on one wire. A module with few loads leaves them to a stage outside, which they share with the loads of
// other modules. One with more has stages of its own, and these read the port. So the levels are filled from the loads up, each as
// full as the plan has it. From the driver down, every module would round up its own branches.
namespace livehd::tmap {

struct Tree_shape {
  uint32_t branch = 2;    // the loads of a stage
  uint32_t levels = 1;    // the stages between the driver and a load
  uint32_t isolated = 0;  // how many loads the one more stage in front of them can have. 0: the driver feeds the first level itself
};

// What a pin of one module drives: the driver of the net, or the pin behind a port through which the net enters or leaves a module.
struct Tree_part {
  static constexpr uint32_t none = std::numeric_limits<uint32_t>::max();
  struct Use {
    uint32_t weight = 1;    // the loads that it stands for
    bool kept = false;      // stays on the wire of the driver
    uint32_t part = none;   // of a port: what the net reaches behind it
    uint32_t stage = none;  // result: the stage of this part that drives it, none for the pin itself
    bool operator==(const Use&) const = default;
  };
  std::vector<Use> uses;
  std::vector<uint32_t> stages;  // result: the stage that drives each stage of this part, none for the pin. A stage comes after those it drives
};

// Places the stages of a tree. Part 0 has the driver, and each other part is behind one use. Returns how many loads the driver keeps.
uint64_t place_stages(std::vector<Tree_part>& parts, const Tree_shape& shape);

}  // namespace livehd::tmap
