// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "interned_name.hpp"

namespace livehd::physical {
// Where each pin is, keyed by its label ("instance:pin", or the bare terminal name), in label-text order.
using Pin_locations = std::map<Pin_label, std::pair<double, double>>;
// A pin of the net (its label), or a junction of the wire (empty).
struct Rc_node {
  Pin_label pin;
  double capacitance_ff = 0;
  bool operator==(const Rc_node&) const = default;
};
struct Rc_edge {
  unsigned from = 0, to = 0;
  double resistance_ohm = 0;
  bool operator==(const Rc_edge&) const = default;
};
struct Rc_net {
  Pin_label driver;
  std::vector<Rc_node> nodes;
  std::vector<Rc_edge> edges;
  double wire_length_um = 0;  // actual estimated Steiner tree, independent of RC units
  bool operator==(const Rc_net&) const = default;
};
struct Parasitics {
  std::string identity;
  bool approximate = true;
  std::vector<Rc_net> nets;
  struct Io {
    Name name;
    int64_t x = 0, y = 0;
    bool operator==(const Io&) const = default;
  };
  std::vector<Io> terminals;
  struct Cell {
    Name name;
    int64_t x = 0, y = 0;
    unsigned orientation = 0;
    Name master;
    int64_t width = 0, height = 0;
    bool operator==(const Cell&) const = default;
  };
  std::vector<Cell> cells;
  // False-path distribution drivers carried with this exact physical graph.
  // Persist alongside RC so standalone STA and completed-placement replay use
  // the same reset policy as the optimization that produced the graph.
  std::set<std::string> timing_cuts{};
  // Buffer trees this exact physical graph still holds virtual (synth.place.virtual_buffers: realization is late, at
  // the stable global route or on request): a timer reading this RC times them as the trees the realization is
  // expected to build (timing::fast::Wire_model::Virtual_tree), never as one driver carrying every load. Roots are the
  // root drivers' pin labels with the buffer master and fanout cap of the tree each stands for; a non-empty default
  // master models every other data net the same way (repeaters included), choosing among `virtual_strengths`.
  struct Virtual_root {
    std::string master;
    unsigned fanout = 16;
    bool operator==(const Virtual_root&) const = default;
  };
  std::map<std::string, Virtual_root> virtual_roots{};
  Virtual_root virtual_default{};
  std::vector<std::string> virtual_strengths{};
  bool virtual_shields = false;  // the realization keeps the urgent loads of a tree on its driver (timing::fast::Tree_order::shield)
  [[nodiscard]] bool has_virtual_buffers() const { return !virtual_roots.empty() || !virtual_default.master.empty(); }
  enum class Stage { placement, synthesis, global_route, detailed_route };
  Stage stage = Stage::placement;
  const char* model() const {
    switch (stage) {
      case Stage::synthesis     : return "rcpred";
      case Stage::global_route  : return "global_route_gcell";
      case Stage::detailed_route: return "detailed_route_rcx";
      default                   : return "placement_flute";
    }
  }
};
std::string serialize_parasitics(const Parasitics& rc);
// fnv1a64 of that text, which is as large as the design and is not built for it.
uint64_t hash_parasitics(const Parasitics& rc);
Parasitics deserialize_parasitics(std::string_view text);
// Explicit full-precision numeric parsing for exact checkpoint replay. Existing
// consumers retain the ordinary reader and its historical conversion behavior.
Parasitics deserialize_parasitics_exact(std::string_view text);
// OpenTimer's RC traversal requires a connected resistor tree. Reject invalid
// producer/what-if topology before its recursive load calculation.
void validate_rc_tree(const Rc_net& net);
}  // namespace livehd::physical
