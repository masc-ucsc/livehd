// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "netlist.hpp"

namespace livehd::timing::fast {

// Rows are launch classes. Columns are capture classes. Index 1 denotes a PI at
// launch and a PO at capture. No combinational traversal through storage.
enum class Boundary : uint8_t { reg, port, macro };
struct Depth_path {
  Boundary from{}, to{};
  uint32_t capture = no_index;
  uint32_t gates = 0, stages = 0;
};
struct Logic_depth {
  struct Step {
    uint32_t gates = 0, stages = 0;
    uint32_t input = no_index;  // local predecessor input pin of the deepest path
    bool reached = false;
  };
  std::vector<std::array<Step, 3>> paths;  // indexed by driver pin
  std::vector<uint32_t> downstream;        // maximum remaining logic gates at each driver
  std::vector<Depth_path> endpoints;
  uint32_t loops = 0, missing_support = 0;
  // Launch, then input/output pin pairs of the combinational cells, then capture.
  [[nodiscard]] std::vector<uint32_t> trace(const Netlist& net, const Depth_path& path) const;
};

Logic_depth logic_depth(const Netlist& net);

// A comparison uses stable hierarchical endpoint names. A missing timing check
// is different from a check with an arbitrarily large positive slack.
struct Depth_score {
  struct Endpoint {
    std::optional<float> setup, hold;
    float budget = 0;
    std::array<std::optional<uint32_t>, 3> depth;
    std::string clock;
  };
  std::map<std::string, Endpoint> endpoints;
  double area = 0, tns = 0, wns = 0;
  uint64_t excess = 0, over = 0, cells = 0, wires = 0;
  uint32_t deepest = 0;
  size_t checks = 0, unresolved = 0, loops = 0, fanout = 0, macros = 0;
  bool ambiguous = false;
  void summarize(uint32_t limit);
};

inline auto rank_depth(const Depth_score& s) { return std::tuple{-s.wns, -s.tns, s.checks ? 0U : s.deepest, s.excess, s.over, s.area, s.wires, s.cells}; }

bool prefer_depth(const Depth_score& base, const Depth_score& trial, uint32_t limit, double guard, double growth, std::string& reason, bool relax = false);

}  // namespace livehd::timing::fast
