// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <functional>
#include <map>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "inou/lefdef/cut_rules.hpp"
#include "power_grid_vias.hpp"

namespace livehd::placement {
// The cuts of a supply via: a regular array around its centre, along x and y in DEF DBU.
struct Pg_cuts {
  std::string layer;
  std::array<int64_t, 2> centre{}, size{}, pitch{}, count{1, 1};
  auto operator<=>(const Pg_cuts&) const = default;
};
Pg_cuts pg_cuts(const Pg_via_array&, std::array<int64_t, 2> centre = {});

// The spacing between the cuts of one net on two cut layers: SPACING ... LAYER and SPACINGTABLE ... LAYER, with or without
// SAMENET, STACK and NOSTACK. Rules for the cuts of different nets are left to the spacing of the straps.
class Pg_cut_rules {
public:
  Pg_cut_rules(const physical::Technology&, int64_t dbu);
  // No cut layer has such a rule: every stack takes the arrays with the most cuts.
  bool empty() const { return pairs_.empty() && refused_.empty(); }
  bool bound(const std::string& a, const std::string& b) const { return pairs_.contains({a, b}) || pairs_.contains({b, a}); }
  // No farther cut is bound, edge to edge.
  int64_t reach() const { return reach_; }
  bool kept(const Pg_cuts&, const Pg_cuts&) const;
  // From one cut centre to the next of the other array, along one axis; 0 when no rule binds them.
  int64_t distance(const Pg_cuts&, const Pg_cuts&, int axis) const;
  int64_t grid() const { return grid_; }
  // The vias of a stack around one centre, one per request from the bottom up: the arrays with the most cuts, or others when
  // those break a rule among each other or against `around`, the cuts of the net placed before. Throws Pg_via_no_fit when no
  // choice keeps the rules.
  std::vector<Pg_via_array> stack(std::span<const Pg_via_request>, std::span<const Pg_cuts> around = {}) const;

private:
  using Size = std::array<int64_t, 2>;
  const physical::Cut_cross_spacing& rule(const std::string& cut, const std::string& other, Size, Size) const;

  const physical::Technology& tech_;
  int64_t dbu_, grid_, reach_ = 0;
  std::set<std::pair<std::string, std::string>> pairs_;  // a layer, and the one its rule names
  std::map<std::string, std::string> refused_;           // cut layers with a rule that is not understood
  mutable std::map<std::tuple<std::string, std::string, Size, Size>, physical::Cut_cross_spacing> rules_;
};

// The via stacks of a grid whose technology has such rules, one crossing after the other.
class Pg_spaced_stacks {
public:
  // The requests for a stack whose centre lies this far from the middle of the crossing.
  using Requests = std::function<std::vector<Pg_via_request>(std::array<int64_t, 2> shift)>;
  Pg_spaced_stacks(const physical::Technology& tech, int64_t dbu) : rules_(tech, dbu) {}
  bool needed() const { return !rules_.empty(); }
  // The vias for a crossing of two straps of the net, and their centre. It is the given one, or another place in the crossing
  // where the cuts line up with those placed before or are far enough from them. Throws Pg_via_no_fit.
  const std::vector<Pg_via_array>& place(const std::string& net, const physical::Rect& crossing, std::array<int64_t, 2>& centre, const Requests&);

private:
  struct Choice {
    std::array<int64_t, 2> shift{};
    std::vector<Pg_via_array> vias;
    std::string error;  // no vias keep the rules
  };
  using Size = std::array<int64_t, 2>;
  using Request_key = std::tuple<std::string, std::string, Size, Size, std::array<bool, 4>, Size, Size>;
  using Key = std::tuple<std::vector<Request_key>, std::array<int64_t, 2>, std::vector<Pg_cuts>>;
  const Choice& choose(const Requests&, std::array<int64_t, 2> room, const std::vector<Pg_cuts>& around);
  std::vector<Pg_cuts> near(const std::string& net, const std::vector<Pg_via_array>&, const physical::Rect& window) const;

  static constexpr int64_t bucket = 4096;
  Pg_cut_rules rules_;
  std::map<Key, Choice> choices_;
  // The cuts placed so far, by net and layer and by the squares they touch.
  std::map<std::pair<std::string, std::string>, std::map<std::pair<int64_t, int64_t>, std::vector<Pg_cuts>>> placed_;
};
}  // namespace livehd::placement
