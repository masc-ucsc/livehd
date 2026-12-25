// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "cut_rules.hpp"
#include "routing_occupancy.hpp"

namespace livehd::physical {
// Verification of written vias. The search stack can omit layers and pick a
// single via per transition, neither assumption holds for a delivered DEF.
class Via_checks {
  struct Landing {
    size_t lower, upper;  // routing layer indices, or no metal for a cut obstruction
    bool single, signal;
  };
  const Technology& tech;
  int64_t dbu;
  Routing_occupancy cuts, metal;
  std::vector<Landing> landings;
  std::map<std::string, std::vector<size_t>> by_layer;
  std::map<std::string, int64_t> spacing, obstruction_reach;
  std::map<std::string, std::shared_ptr<const std::vector<Enclosure_with_eol>>> eol_rules;
  bool watches_metal = false;
  std::string pin_layer;

public:
  struct Finding {
    std::string kind, layer, nets;
    Rect box;
  };
  // `pin_layer`: a metal without wires, where the vias land on cell pins. The metal there is what the library gives, so
  // each via of a signal net is held to the enclosure rules of its cut. Empty: leave them to the choice of the landings.
  Via_checks(const Technology&, int64_t dbu, int64_t bucket, std::map<std::string, int64_t> default_spacing, std::string pin_layer = {});
  void add(const Shape&, const std::string& owner);
  void via(std::span<const Shape> local, const Route_point&, const std::string& owner, bool signal = true);
  // `side_overhangs` counts the vias on pins that miss only the overhang beside the cut of an enclosure about line ends.
  // No wire of default width has it either: those are no findings.
  std::vector<Finding> check(int64_t* side_overhangs = nullptr) const;
  bool needs_metal(std::string_view layer = {}) const { return watches_metal || (!layer.empty() && layer == pin_layer); }
};
}  // namespace livehd::physical
