// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "design_sizer.hpp"
#include "pass/timing/bind_graph.hpp"

namespace livehd::tmap {

// A group is a definition cell, including all its occurrences. These indices
// belong to the current binding only. On disk use the module signature and
// the cell's ordinal within that module.
struct Rewire {
  uint32_t group = 0;
  uint8_t i = 0, j = 0, levels = 0;
};
inline constexpr uint8_t kDissolve = 255;

class Size_plan {
public:
  using Groups = std::vector<std::vector<uint32_t>>;
  Size_plan(const timing::fast::Bound_graph& bound, const Groups& groups, const timing::fast::Wire_model& wire, const timing::fast::Report_inputs& in,
            const Design_size_options& options, bool replay);
  void save(const std::vector<Rewire>& edits, const Groups& groups, const std::vector<uint32_t>& original, const timing::fast::Netlist& netlist) const;
  bool active(uint32_t group) const { return search.empty() || search[group]; }
  // A recorded operation of this group does not fit the design as it is now: search the group and those on its nets.
  void reopen(const timing::fast::Netlist& netlist, const std::vector<uint32_t>& cells);

  std::vector<Rewire> connections;
  std::vector<std::pair<uint32_t, std::string>> sizes;
  size_t reused = 0, boundary = 0;  // groups of the modules found in the record, and those of them to search all the same
  size_t settled = 0;               // groups of cells that the caller has finished

private:
  std::string path;
  uint64_t policy = 0;
  std::vector<bool> search;
  std::vector<uint32_t> owner;  // the group of each cell
  std::vector<uint64_t> crossing;
  std::vector<std::pair<uint64_t, uint32_t>> keys;
  std::map<uint64_t, std::vector<uint32_t>> modules;
};
}  // namespace livehd::tmap
