// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "dreamplace/native/placement.hpp"
#include "inou/lefdef/physical.hpp"
#include "routing_tracks.hpp"

namespace livehd::placement {
// Minimum-cost strictly increasing slot assignment. Infinity forbids a slot.
// Returns an empty vector if no feasible assignment exists.
std::vector<int> ordered_pin_slots(size_t lanes, size_t slots, const std::function<double(size_t, size_t)>& cost);
struct Pin_adjust_stats {
  unsigned moved = 0, reversals = 0;
  double travel = 0, before = 0, after = 0;
};
// Hard macros a die-edge pin's route must go around. Each box keeps the share of the routing tracks its LEF
// obstructions take in each direction: a route from a left/right pin crosses a macro horizontally, one from a
// top/bottom pin vertically, so a macro that leaves its upper layers open costs proportionally less.
struct Pin_blockers {
  struct Box {
    double xl, yl, xh, yh, across_h, across_v;
  };
  std::vector<Box> boxes;
};
// The design's hard macros (node_macro, no placement mask) at their current positions. track_capacity is the
// technology's routing tracks per DBU {horizontal, vertical} (lef_track_capacity); a zero direction counts every
// macro as fully blocking it.
Pin_blockers pin_blockers(const DreamPlace::native::Design& design, std::pair<double, double> track_capacity);
// Extra length a route from the die-edge pin (px, py) to the box [xl, xh] x [yl, yh] pays to go around the macro
// that stands between them: zero when the straight approach is free or an L along the edge already passes the
// macro's end. The worst single macro counts (scaled by its blocked share), not their sum.
double pin_detour(const Pin_blockers& blockers, const physical::Rect& die, double px, double py, double xl, double yl, double xh, double yh);
// Index the macros by their projection along each die edge for repeated scoring.
class Pin_detour_index {
public:
  Pin_detour_index(Pin_blockers blockers, const physical::Rect& die);
  [[nodiscard]] bool empty() const { return blockers.boxes.empty(); }
  double operator()(double px, double py, double xl, double yl, double xh, double yh) const;

private:
  static constexpr size_t bin_count = 128;
  using Bins = std::array<std::vector<size_t>, bin_count>;
  static size_t bin(double coordinate, double lower, double upper);
  Pin_blockers blockers;
  physical::Rect die;
  std::optional<std::pair<Bins, Bins>> projections;
};
// buses[i] comes from the graph port declaration, bits[i] from its bit lane.
// Coordinates and spacing are DBU. Initial assignment respects bus order;
// later adjustments preserve that circular order or reverse the whole bus.
// A pin's cost is its nets' HPWL plus, with track_capacity given, its detour around the hard macros between
// the pin and the rest of each net (pin_detour), so pins leave the edge stretches a macro shadows.
Pin_adjust_stats adjust_fp_pins(DreamPlace::native::Design& design, physical::Floorplan& floorplan, const std::vector<std::string>& buses,
                                const std::vector<int>& bits, double pitch, double step_fraction, double improvement, bool initialize,
                                std::optional<std::pair<double, double>> track_capacity = std::nullopt, std::vector<Io_slot> slots = {},
                                bool inherited_start = false);
}  // namespace livehd::placement
