// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cmath>
#include <cstddef>
#include <span>
#include <utility>
#include <vector>

namespace livehd::placement {
// The placement RC tree of one net as numbers: the capacitance of every node (the input pins first, in order, then the
// junctions of the tree; half of each wire's capacitance on each end) and the resistor edges. The same model as
// steiner_rc, which is this plus labels. A tree of n nodes has n-1 edges.
struct Steiner_net {
  struct Edge {
    unsigned from = 0, to = 0;
    double resistance_ohm = 0;
    bool operator==(const Edge&) const = default;
  };
  std::vector<double> node_cap_ff;
  std::vector<Edge> edges;
  double wire_length_um = 0;
  bool operator==(const Steiner_net&) const = default;
};
// What a wire has at the pin of a cell: the metal that lands on it and the vias up to the routing layers.
struct Pin_access {
  double landing_ff = 0, stack_ohm = 0;
  double turn_ohm = 0;  // the vias of each further change of direction on the way through a net with many readers
  [[nodiscard]] bool any() const { return landing_ff > 0 || stack_ohm > 0 || turn_ohm > 0; }
  [[nodiscard]] double ohm(size_t readers) const { return stack_ohm + (readers > 1 ? turn_ohm * (std::sqrt(double(readers)) - 1) : 0); }
  bool operator==(const Pin_access&) const = default;
};
// `pins` are positions in DBU, `driver_index` indexes them, `per_um` is {horizontal R, horizontal C, vertical R,
// vertical C} per micron (ohm, fF). Throws on a bad driver or coordinates out of the FLUTE range. `approximate` is
// set when the work-bounded fallback built the tree.
Steiner_net steiner_net(const std::vector<std::pair<double, double>>& pins, size_t driver_index, const std::array<double, 4>& per_um, double dbu,
                        bool* approximate = nullptr, std::vector<std::pair<int, int>>* coordinates = nullptr);
// One net of a fixed connectivity layout. Junctions follow the terminal coordinates
// that defined their horizontal and vertical tracks in the original Steiner tree.
class Moving_steiner_net {
public:
  using Point = std::pair<double, double>;
  const Steiner_net& update(const std::vector<Point>& pins, size_t driver, const std::array<double, 4>& per_um, double dbu,
                            std::span<const float> criticality = {}, std::span<const float> pin_caps_ff = {});
  size_t builds() const { return builds_; }
  bool approximate() const { return approximate_; }

private:
  void update_segments(const std::vector<Point>& pins);
  void refine(const std::vector<Point>& pins, std::span<const float> criticality, std::span<const float> pin_caps_ff);
  size_t last_critical_ = static_cast<size_t>(-1);
  Steiner_net tree_;
  std::vector<Point> reference_;
  std::vector<std::pair<unsigned, unsigned>> tracks_;
  double baseline_box_ = 0, baseline_length_ = 0, dbu_ = 0;
  std::array<double, 4> per_um_{};
  size_t driver_ = 0, builds_ = 0;
  bool approximate_ = false;
};
}  // namespace livehd::placement
