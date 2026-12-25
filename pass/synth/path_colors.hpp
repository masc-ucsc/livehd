// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "hhds/graph.hpp"

namespace livehd::synth {

// The colors of the definitions below the top while passes reshape the mapper's private copy.
//
// pass.color colors the flat view of the top, and of each definition that several instances share. A definition that such a
// view opens holds one color per node and instance path (attrs::hier_color). A pass that narrows a register, expands a loop,
// folds a body or gives an instance a definition of its own knows nothing of paths, and whatever it made came out without a
// color: at the cut all of it became one region, however far apart it was. Between the constructor and restore() a node holds
// a class in its own color instead. Two nodes of one class have the same color on every path, so the passes keep and inherit
// it as they do the colors of the top.
class Path_colors {
public:
  using Graphs = std::span<const std::shared_ptr<hhds::Graph>>;

  Path_colors(Graphs definitions, Graphs roots);
  // Write the color of every path back, for the nodes and the instances as they are now. An instance is the one it was
  // when it still is the same node, whatever definition holds that node and whatever definition it instantiates.
  void restore(Graphs definitions, Graphs roots) const;

private:
  // An instance path from a root as it was: the instances below it, by their node. A definition that is colored on its own is
  // a root itself, and its instances lead there from any path.
  struct Context {
    bool is_root = false;
    bool by_path = false;  // its definition had colors per path
    absl::flat_hash_map<hhds::Nid, uint32_t> instances = {};
  };
  using Colors = std::vector<std::pair<uint32_t, int32_t>>;  // (context, color), by context

  std::vector<Context> contexts_;
  absl::flat_hash_map<hhds::Gid, uint32_t> roots_;
  int32_t first_ = 0;  // the first class: above every color of the design
  std::vector<Colors> classes_;

  [[nodiscard]] std::optional<int32_t> color(int32_t cls, uint32_t context) const;
};

}  // namespace livehd::synth
