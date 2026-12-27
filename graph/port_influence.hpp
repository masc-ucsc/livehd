// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Which INPUT ports of a definition can influence each of its OUTPUT ports,
// through logic, state and instances alike. (graph/port_reach.hpp is the
// combinational relation: a flop cuts it. Here a flop, latch or memory is a
// step like any other cell.)
//
// Every cell other than a Sub counts as "all inputs reach all outputs", so the
// answer can only over-report. A bodied instance is crossed through its own
// definition's table, computed once; a body-less instance's outputs and a
// property marker's end a path.
//
// All the outputs of one definition are computed together: a walk per output
// repeats the logic the outputs share, which is quadratic on a wide block.

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "hhds/graph.hpp"

namespace livehd::port_influence {

struct Def_influence {
  absl::flat_hash_map<hhds::Port_id, uint32_t> set_of_output;  // output port -> index in `sets`; absent = no input
  std::vector<std::vector<hhds::Port_id>> sets;                // the distinct input sets, each sorted by port id

  // The inputs that can influence `output`.
  [[nodiscard]] const std::vector<hhds::Port_id>& inputs_of(hhds::Port_id output) const;
};

// Memoized tables, one per definition. Not thread-safe.
class Cache {
public:
  // `on_steps(n)` reports counted work (pin and edge visits) as it happens; it
  // may throw to abandon the computation (nothing partial is kept).
  explicit Cache(std::function<void(uint64_t)> on_steps = {}) : on_steps_(std::move(on_steps)) {}

  // The reference stays valid for the Cache's lifetime.
  const Def_influence& of(const std::shared_ptr<hhds::Graph>& g);

private:
  void compute(hhds::Graph* g, Def_influence& res);
  void steps(uint64_t n) {
    if (on_steps_) {
      on_steps_(n);
    }
  }

  std::function<void(uint64_t)> on_steps_;
  absl::flat_hash_map<const hhds::Graph*, std::unique_ptr<Def_influence>> memo_;
  absl::flat_hash_map<const hhds::Graph*, std::unique_ptr<Def_influence>> reentered_;  // every input reaches every output
  absl::flat_hash_set<const hhds::Graph*> busy_;                                       // recursion guard
};

}  // namespace livehd::port_influence
