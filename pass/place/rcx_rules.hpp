// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <istream>
#include <map>
#include <string>
#include <vector>

#include "routed_rc.hpp"
#include "synth/bsyn/wire_profile.hpp"

namespace livehd::rcx {
struct Snapshot;

// OpenRCX nominal-width tables. Distances in um, R in ohm/um and C in fF/um.
// A row describes one exposed side of the wire. A pair shares one mutual C.
// `contexts` holds the same rows for a wire between a layer below and one above
// (metal numbers, 0 for none). Each of those is a grid of wires at the routing pitch
// across it. `diagonal` holds what each of two parallel wires on different layers adds.
struct Rules {
  struct Row {
    double gap, mutual, ground;
  };
  using Table = std::vector<Row>;
  struct Layer {
    int metal = 0;
    double width = 0, pitch = 0, resistance = 0;
    Table substrate;
    std::map<int, Table> diagonal;
    std::map<std::pair<int, int>, Table> contexts;
  };
  std::map<std::string, Layer> layers;
  std::optional<bsyn::Wire_profile> signal;
  // Single-corner nominal-width approximation from per-micron wire RC.
  static std::string nominal(const physical::Technology&, const placement::Route_technology_rc&);
  static Rules read(std::istream&, const physical::Technology&, const placement::Route_technology_rc* rc = nullptr);
  static Row sample(const Table&, double gap);
  void configure(placement::Route_technology_rc&) const;
  // The signal wires of an estimate, with the capacitance that this characterization gives them next to one neighbor and with the
  // pins of the cells. `scale` pessimizes both. Unchanged without a characterized signal pair.
  void calibrate(placement::Wire_rc&, double scale = 1) const;
};

struct Metal {
  // Power and ground wires, with no capacitance of their own here. To a signal they are ground.
  static constexpr size_t supply = size_t(-1);
  size_t net;
  placement::Route_geometry::Span span;
};
void extract_metal(Snapshot&, const Rules&, std::vector<Metal>&, int64_t dbu, unsigned threads = 1);
}  // namespace livehd::rcx
