// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "bind_graph.hpp"
#include "engine.hpp"
#include "hhds/graph.hpp"

namespace livehd::timing::fast {
// The buffer trees of a mapped netlist that so far only exist as a plan (Wire_model::net_virtual). The netlist can keep the plan as
// attributes (attrs::trees_planned). Every timing of it then has the same trees. Planned from scratch, the trees of a whole design follow
// from the slacks of the balanced ones, and one more gate somewhere gives nets on other paths another tree.
struct Tree_plan {
  std::vector<Tree_choice> choice;  // [net]
  std::vector<uint8_t> direct;      // [pin] 1: a load that stays on the driver of its tree

  // The one that the engine has.
  static Tree_plan of(const Engine& engine, const Netlist& netlist);
  // The one that the graph keeps, for this binding of it. Nullopt without one.
  static std::optional<Tree_plan> read(const hhds::Graph& top, const Bound_graph& bound, const Fanout_binding& binding);
  // Let the graph keep this one. The occurrences of a module share their trees: the one with the least slack in `engine` decides. A load
  // that is a port of the design, a memory or a bit of a wider pin goes behind the tree.
  void store(hhds::Graph& top, const Bound_graph& bound, const Fanout_binding& binding, Engine& engine) const;
};

// The trees are in the netlist now, or somebody else plans them.
void clear_tree_plan(hhds::GraphLibrary& library);
// Give `top` in `to` the plan that `from` keeps for it. Cells go by their names. What only one of the two has gets a tree as the fanout cap
// asks for.
void copy_tree_plan(hhds::GraphLibrary& from, hhds::GraphLibrary& to, std::string_view top);
}  // namespace livehd::timing::fast
