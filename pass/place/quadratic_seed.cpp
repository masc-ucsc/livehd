// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "quadratic_seed.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <vector>

namespace livehd::placement {
namespace {
struct Edge {
  int a, b;
  double weight;
};

void relax_axis(DreamPlace::native::Design& d, bool horizontal, bool move_macros, double clock_cohesion, std::span<const std::uint8_t> anchors) {
  auto& pos = horizontal ? d.node_x : d.node_y;
  const auto& offset = horizontal ? d.pin_offset_x : d.pin_offset_y;
  const auto& width = horizontal ? d.node_size_x : d.node_size_y;
  const int n = d.num_movable;
  const auto movable = [&](int cell) {
    return !d.legalization_fixed(cell) && (anchors.empty() || !anchors[cell]) && (move_macros || d.node_macro.empty() || !d.node_macro[cell]);
  };
  const auto at = [&](int pin) { return pos[d.pin2node[pin]] + offset[pin]; };
  std::vector<Edge> edges;
  edges.reserve(d.flat_net2pin.size());
  std::vector<double> diagonal(n, 0.), residual(n, 0.);
  // The strength of a spring makes it pull with `scale` at the present distance.
  const auto spring = [&](int p, int q, double scale) {
    const int a = d.pin2node[p], b = d.pin2node[q];
    if (a == b || (!movable(a) && !movable(b))) {
      return;
    }
    const double delta = at(p) - at(q);
    const double weight = scale / std::max(d.layout.site_width, std::abs(delta));
    if (movable(a)) {
      diagonal[a] += weight;
      residual[a] -= weight * delta;
    }
    if (movable(b)) {
      diagonal[b] += weight;
      residual[b] += weight * delta;
    }
    if (movable(a) && movable(b)) {
      edges.push_back({a, b, weight});
    }
  };
  for (size_t net = 0; net + 1 < d.flat_net2pin_start.size(); ++net) {
    const int begin = d.flat_net2pin_start[net], end = d.flat_net2pin_start[net + 1];
    const bool masked = !d.net_mask.empty() && !d.net_mask[net];
    if (end - begin < 2 || (masked && (clock_cohesion <= 0 || end - begin > quadratic_seed_cohesion_pins))) {
      continue;
    }
    const double scale = masked ? clock_cohesion : (d.net_weights.empty() ? 1. : d.net_weights[net]) / (end - begin - 1);
    if (scale <= 0.) {
      continue;
    }
    int low = d.flat_net2pin[begin], high = low;
    for (int k = begin + 1; k < end; ++k) {
      const int pin = d.flat_net2pin[k];
      if (at(pin) < at(low)) {
        low = pin;
      }
      if (at(pin) >= at(high)) {
        high = pin;
      }
    }
    spring(low, high, scale);
    for (int k = begin; k < end; ++k) {
      const int pin = d.flat_net2pin[k];
      if (pin != low && pin != high) {
        spring(low, pin, scale);
        spring(pin, high, scale);
      }
    }
  }
  if (d.pin_timing) {
    const auto& pairs = *d.pin_timing;
    for (size_t pin = 0; pin < pairs.weight.size(); ++pin) {
      if (pairs.weight[pin] > 0) {
        const int reader = static_cast<int>(pin), driver = pairs.driver[pin];
        spring(reader, driver, pairs.coefficient * pairs.weight[pin] * pairs.pull(std::abs(at(reader) - at(driver))));
      }
    }
  }

  // Solve for displacement from this pose. A weak anchor makes disconnected groups positive definite.
  std::vector<double> direction(n), product(n), displacement(n);
  double norm = 0.;
  for (int i = 0; i < n; ++i) {
    diagonal[i] = diagonal[i] > 0. ? 1.001 * diagonal[i] : 1.;
    direction[i] = residual[i] / diagonal[i];
    norm += residual[i] * direction[i];
  }
  const double tolerance = norm * 1e-8;
  for (int step = 0; step < std::min(n, 100) && norm > tolerance; ++step) {
    for (int i = 0; i < n; ++i) {
      product[i] = diagonal[i] * direction[i];
    }
    for (const auto& [a, b, w] : edges) {
      product[a] -= w * direction[b];
      product[b] -= w * direction[a];
    }
    const double curvature = std::inner_product(direction.begin(), direction.end(), product.begin(), 0.);
    if (!(curvature > 0.)) {
      break;
    }
    const double alpha = norm / curvature;
    double next = 0.;
    for (int i = 0; i < n; ++i) {
      displacement[i] += alpha * direction[i];
      residual[i] -= alpha * product[i];
      next += residual[i] * residual[i] / diagonal[i];
    }
    for (int i = 0; i < n; ++i) {
      direction[i] = residual[i] / diagonal[i] + (next / norm) * direction[i];
    }
    norm = next;
  }
  for (int i = 0; i < n; ++i) {
    if (!movable(i) || displacement[i] == 0.) {
      continue;
    }
    double lo = horizontal ? d.layout.xl : d.layout.yl;
    double hi = (horizontal ? d.layout.xh : d.layout.yh) - width[i];
    if (!d.node_boxes.empty()) {
      const auto& box = d.node_boxes[i];
      lo = std::max(lo, horizontal ? box.xl : box.yl);
      hi = std::min(hi, horizontal ? box.xh : box.yh);
    }
    if (lo <= hi) {
      pos[i] = std::clamp(pos[i] + displacement[i], lo, hi);
    }
  }
}
}  // namespace

void quadratic_seed(DreamPlace::native::Design& design, unsigned rounds, bool move_macros, double clock_cohesion, std::span<const std::uint8_t> anchors) {
  if (!anchors.empty() && anchors.size() != static_cast<size_t>(design.num_movable)) {
    throw std::invalid_argument("quadratic seed anchor mask must cover the movable nodes");
  }
  for (unsigned round = 0; round < rounds; ++round) {
    relax_axis(design, true, move_macros, clock_cohesion, anchors);
    relax_axis(design, false, move_macros, clock_cohesion, anchors);
  }
}
}  // namespace livehd::placement
