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
    bool single;
  };
  const Technology& tech;
  int64_t dbu;
  Routing_occupancy cuts, metal;
  std::vector<Landing> landings;
  std::map<std::string, std::vector<size_t>> by_layer;
  std::map<std::string, int64_t> spacing, obstruction_reach;
  std::map<std::string, std::shared_ptr<const std::vector<Enclosure_with_eol>>> eol_rules;
  bool watches_metal = false;

public:
  struct Finding {
    std::string kind, layer, nets;
    Rect box;
  };
  Via_checks(const Technology&, int64_t dbu, int64_t bucket, std::map<std::string, int64_t> default_spacing);
  void add(const Shape&, const std::string& owner);
  void via(std::span<const Shape> local, const Route_point&, const std::string& owner);
  std::vector<Finding> check() const;
  bool needs_metal() const { return watches_metal; }
};
}  // namespace livehd::physical
