// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <functional>

#include "physical.hpp"

namespace livehd::physical {
// LEF58 cell edges are measured from the placement boundary, independent of the pin origin.
class Cell_edge_rules {
  struct Edge {
    size_t type;  // index into the square rule table
    Rect   segment;
  };
  struct Rule {
    int64_t spacing;
    bool    exact, except_abutted;
  };
  struct Master {
    double            width, height;
    std::vector<Edge> edges;
  };
  size_t                         types_ = 0;
  std::vector<std::vector<Rule>> rules_;  // types_ x types_, symmetric; a pair may carry a minimum and exact spacings
  std::map<std::string, Master>  masters_;
  int64_t                        reach_ = 0;
  bool                           conflict(const Master&, const Ann_place&, const Master&, const Ann_place&) const;

public:
  Cell_edge_rules(const Technology&, int64_t dbu);
  bool    empty() const { return rules_.empty(); }
  int64_t reach() const { return reach_; }
  bool    has_edges(const Component& cell) const { return masters_.contains(cell.macro); }
  bool    conflict(const Component&, const Ann_place&, const Component&, const Ann_place&) const;
  // Visits each violating pair once, the cell with the smaller x first.
  void    for_each_violation(const Floorplan&, const std::function<void(const Component&, const Component&)>&) const;
  void    check(const Floorplan&) const;
};
}  // namespace livehd::physical
