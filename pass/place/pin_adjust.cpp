// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pin_adjust.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>

namespace livehd::placement {
namespace dp = DreamPlace::native;
namespace {
using Point = Io_slot;
struct Bounds {
  double xl, yl, xh, yh, weight;
};
}  // namespace
std::vector<int> ordered_pin_slots(size_t lanes, size_t slots, const std::function<double(size_t, size_t)>& cost) {
  if (!lanes || slots < lanes) {
    return {};
  }
  std::vector<double> previous(slots, INFINITY), current(slots, INFINITY);
  std::vector<std::vector<int>> back(lanes, std::vector<int>(slots, -1));
  for (size_t k = 0; k < lanes; ++k) {
    double prefix = INFINITY;
    int prefix_at = -1;
    std::fill(current.begin(), current.end(), INFINITY);
    for (size_t slot = 0; slot < slots; ++slot) {
      if (slot && previous[slot - 1] < prefix) {
        prefix = previous[slot - 1];
        prefix_at = slot - 1;
      }
      const double prior = k ? prefix : 0;
      if (std::isfinite(prior)) {
        current[slot] = prior + cost(k, slot);
        back[k][slot] = prefix_at;
      }
    }
    previous.swap(current);
  }
  int at = std::min_element(previous.begin(), previous.end()) - previous.begin();
  if (!std::isfinite(previous[at])) {
    return {};
  }
  std::vector<int> chosen(lanes);
  for (int k = int(lanes) - 1; k >= 0; --k) {
    chosen[k] = at;
    at = back[k][at];
  }
  return chosen;
}
Pin_blockers pin_blockers(const dp::Design& d, std::pair<double, double> capacity) {
  Pin_blockers blockers;
  const size_t n = d.node_x.size();
  if (d.node_macro.size() != n || d.node_y.size() != n || d.node_size_x.size() != n || d.node_size_y.size() != n) {
    return blockers;
  }
  const auto share = [](const std::vector<double>& blocked, size_t i, double total) {
    if (total <= 0) {
      return 1.0;
    }
    return i < blocked.size() ? std::clamp(blocked[i] / total, 0.0, 1.0) : 0.0;
  };
  for (size_t i = 0; i < n; ++i) {
    if (!d.node_macro[i] || d.placement_mask(i) != dp::PlacementMask::none || d.node_size_x[i] <= 0 || d.node_size_y[i] <= 0) {
      continue;
    }
    const double h = share(d.node_blocked_capacity_h, i, capacity.first);
    const double v = share(d.node_blocked_capacity_v, i, capacity.second);
    if (h > 0 || v > 0) {
      blockers.boxes.push_back({d.node_x[i], d.node_y[i], d.node_x[i] + d.node_size_x[i], d.node_y[i] + d.node_size_y[i], h, v});
    }
  }
  return blockers;
}
namespace {
double detour_cost(const Pin_blockers& blockers, const physical::Rect& die, double px, double py, double xl, double yl, double xh, double yh,
                   const std::vector<size_t>* horizontal, const std::vector<size_t>* vertical) {
  if (blockers.boxes.empty() || !(xl <= xh) || !(yl <= yh)) {
    return 0;
  }
  // Work in the pin edge's frame: u runs inward from the edge, s along it.
  const std::array<double, 4> gap{std::abs(px - die.xl), std::abs(die.xh - px), std::abs(py - die.yl), std::abs(die.yh - py)};
  const int edge = int(std::min_element(gap.begin(), gap.end()) - gap.begin());
  // [u_lo, u_hi, s_lo, s_hi] of a world box.
  const auto local = [&](double bxl, double byl, double bxh, double byh) -> std::array<double, 4> {
    switch (edge) {
      case 0 : return {bxl - die.xl, bxh - die.xl, byl, byh};
      case 1 : return {die.xh - bxh, die.xh - bxl, byl, byh};
      case 2 : return {byl - die.yl, byh - die.yl, bxl, bxh};
      default: return {die.yh - byh, die.yh - byl, bxl, bxh};
    }
  };
  const auto pin = local(px, py, px, py);
  const auto target = local(xl, yl, xh, yh);
  const double pu = pin[0], ps = pin[2];
  const double tu = std::max(target[0], pu), ts = std::clamp(ps, target[2], target[3]);
  double worst = 0;
  const auto score = [&](const Pin_blockers::Box& b) {
    const double across = edge < 2 ? b.across_h : b.across_v;
    if (across <= 0) {
      return;
    }
    const auto m = local(b.xl, b.yl, b.xh, b.yh);
    // The straight approach along s = ps meets the macro before the target depth.
    if (!(m[2] < ps && ps < m[3]) || !(m[0] < tu && m[1] > pu)) {
      return;
    }
    const double direct = std::abs(ps - ts);
    const double around = std::min(std::abs(m[3] - ps) + std::abs(m[3] - ts), std::abs(ps - m[2]) + std::abs(m[2] - ts)) - direct;
    worst = std::max(worst, across * around);
  };
  if (const auto* candidates = edge < 2 ? horizontal : vertical) {
    for (const size_t index : *candidates) {
      score(blockers.boxes[index]);
    }
  } else {
    for (const auto& box : blockers.boxes) {
      score(box);
    }
  }
  return worst;
}
}  // namespace

double pin_detour(const Pin_blockers& blockers, const physical::Rect& die, double px, double py, double xl, double yl, double xh, double yh) {
  return detour_cost(blockers, die, px, py, xl, yl, xh, yh, nullptr, nullptr);
}

size_t Pin_detour_index::bin(double coordinate, double lower, double upper) {
  if (!(coordinate > lower)) {
    return 0;
  }
  if (coordinate >= upper) {
    return bin_count - 1;
  }
  return std::min(bin_count - 1, size_t((coordinate - lower) / (upper - lower) * bin_count));
}

Pin_detour_index::Pin_detour_index(Pin_blockers boxes, const physical::Rect& frame) : blockers(std::move(boxes)), die(frame) {
  if (blockers.boxes.size() < 32 || die.xl >= die.xh || die.yl >= die.yh) {
    return;
  }
  auto& [horizontal, vertical] = projections.emplace();
  for (size_t i = 0; i < blockers.boxes.size(); ++i) {
    const auto& b = blockers.boxes[i];
    if (b.across_h > 0) {
      for (size_t j = bin(b.yl, die.yl, die.yh), last = bin(b.yh, die.yl, die.yh); j <= last; ++j) {
        horizontal[j].push_back(i);
      }
    }
    if (b.across_v > 0) {
      for (size_t j = bin(b.xl, die.xl, die.xh), last = bin(b.xh, die.xl, die.xh); j <= last; ++j) {
        vertical[j].push_back(i);
      }
    }
  }
}

double Pin_detour_index::operator()(double px, double py, double xl, double yl, double xh, double yh) const {
  if (!projections) {
    return pin_detour(blockers, die, px, py, xl, yl, xh, yh);
  }
  const auto& [horizontal, vertical] = *projections;
  return detour_cost(blockers, die, px, py, xl, yl, xh, yh, &horizontal[bin(py, die.yl, die.yh)], &vertical[bin(px, die.xl, die.xh)]);
}

Pin_adjust_stats adjust_fp_pins(dp::Design& d, physical::Floorplan& fp, const std::vector<std::string>& buses, const std::vector<int>& bits, double pitch,
                                double step_fraction, double improvement, bool initialize, std::optional<std::pair<double, double>> track_capacity,
                                std::vector<Io_slot> slots, bool inherited_start) {
  const size_t count = fp.terminals.size();
  if (buses.size() != count || bits.size() != count || count > d.node_x.size() || !std::isfinite(pitch) || pitch <= 0 || !std::isfinite(step_fraction)
      || step_fraction <= 0 || step_fraction > .5 || !std::isfinite(improvement) || improvement < 0 || improvement >= 1) {
    throw std::invalid_argument("invalid FP pin adjustment input");
  }
  pitch = std::ceil(pitch);  // Integer-DBU slots retain the requested minimum separation.
  const size_t first = d.node_x.size() - count;
  const auto& die = fp.die;
  const double width = die.xh - die.xl, height = die.yh - die.yl;
  const double perimeter = 2 * (width + height), limit = step_fraction * perimeter;
  if (width <= 0 || height <= 0) {
    throw std::invalid_argument("invalid IO die boundary");
  }
  const auto edge_distance
      = [&](const Point& p) { return std::min({std::abs(p.x - die.xl), std::abs(p.x - die.xh), std::abs(p.y - die.yl), std::abs(p.y - die.yh)}); };
  const auto position = [&](const Point& p) {
    // Imported pin centers can be inset from the edge by half their shape.
    // Project those centers for circular ordering; retain their physical XY.
    const double offset = edge_distance(p);
    if (offset > pitch) {
      throw std::invalid_argument("adjustable bus has a pin away from the die perimeter");
    }
    if (std::abs(p.x - die.xl) == offset) {
      return std::clamp(p.y - die.yl, 0., height);
    }
    if (std::abs(p.y - die.yh) == offset) {
      return height + std::clamp(p.x - die.xl, 0., width);
    }
    if (std::abs(p.x - die.xh) == offset) {
      return height + width + std::clamp(die.yh - p.y, 0., height);
    }
    return 2 * height + width + std::clamp(die.xh - p.x, 0., width);
  };
  const auto distance = [&](const Point& a, const Point& b) {
    const double delta = std::abs(position(a) - position(b));
    return std::min(delta, perimeter - delta);
  };
  const bool layered = !slots.empty();
  // Explicit sites are already spaced on each metal. Reserve only that metal at coincident coordinates.
  const double gap = layered ? 1 : pitch;
  const auto precedes
      = [&](const Point& a, const Point& b) { return std::pair{position(a), std::string_view(a.layer)} < std::pair{position(b), std::string_view(b.layer)}; };
  std::vector<Point> xy;
  std::map<std::string, std::vector<int>> groups;
  for (size_t i = 0; i < count; ++i) {
    if (first + i < static_cast<size_t>(d.num_movable) || d.node_size_x[first + i] || d.node_size_y[first + i]) {
      throw std::invalid_argument("IO adjustment requires a zero-area fixed terminal suffix");
    }
    const auto& t = fp.terminals[i];
    xy.emplace_back(t.x, t.y, layered && !t.shapes.empty() ? t.shapes.front().layer : std::string{});
    groups[buses[i]].push_back(i);
  }
  for (auto& [name, group] : groups) {
    (void)name;
    std::sort(group.begin(), group.end(), [&](int a, int b) { return bits[a] < bits[b]; });
    for (size_t i = 1; i < group.size(); ++i) {
      if (bits[group[i - 1]] == bits[group[i]]) {
        throw std::invalid_argument("duplicate IO bus lane");
      }
    }
  }
  const auto fixed = [&](int pin) { return !movable_io(fp.terminals[pin]); };
  // Corners have a full-pitch margin: adjacent-edge rectangles cannot collide.
  if (!layered) {
    for (double y = die.yl + pitch; y <= die.yh - pitch; y += pitch) {
      slots.emplace_back(die.xl, std::round(y));
      slots.emplace_back(die.xh, std::round(y));
    }
    for (double x = die.xl + pitch; x <= die.xh - pitch; x += pitch) {
      slots.emplace_back(std::round(x), die.yl);
      slots.emplace_back(std::round(x), die.yh);
    }
  }
  // An imported fixed pin need not lie on our generated slot grid.
  for (size_t i = 0; i < count; ++i) {
    if (fixed(i)) {
      const auto& group = groups.at(buses[i]);
      if (std::any_of(group.begin(), group.end(), [&](int p) { return !fixed(p); })) {
        (void)position(xy[i]);
        slots.push_back(xy[i]);
      }
    }
  }
  std::sort(slots.begin(), slots.end(), precedes);
  slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
  std::vector<double> slot_position;
  for (const auto& p : slots) {
    slot_position.push_back(position(p));
  }
  std::vector<std::vector<int>> incident(count);
  std::vector<std::vector<Bounds>> bounds(count);
  for (size_t i = 0; i < count; ++i) {
    std::set<int> nets;
    for (int k = d.flat_node2pin_start[first + i]; k < d.flat_node2pin_start[first + i + 1]; ++k) {
      nets.insert(d.pin2net[d.flat_node2pin[k]]);
    }
    for (int net : nets) {
      if (!d.net_mask[net]) {
        continue;
      }
      incident[i].push_back(net);
      Bounds b{INFINITY, INFINITY, -INFINITY, -INFINITY, d.net_weights[net]};
      for (int k = d.flat_net2pin_start[net]; k < d.flat_net2pin_start[net + 1]; ++k) {
        const int p = d.flat_net2pin[k], n = d.pin2node[p];
        if (n == int(first + i)) {
          continue;
        }
        const double x = d.node_x[n] + d.pin_offset_x[p], y = d.node_y[n] + d.pin_offset_y[p];
        b.xl = std::min(b.xl, x);
        b.xh = std::max(b.xh, x);
        b.yl = std::min(b.yl, y);
        b.yh = std::max(b.yh, y);
      }
      if (std::isfinite(b.xl)) {
        bounds[i].push_back(b);
      }
    }
  }
  // Hard macros at their current positions (they may still be moving in a mixed-size GP).
  const Pin_detour_index detour(track_capacity ? pin_blockers(d, *track_capacity) : Pin_blockers{}, die);
  const auto cost = [&](int pin, const Point& p) {
    double value = 0;
    for (const auto& b : bounds[pin]) {
      value += b.weight * (std::max(b.xh, p.x) - std::min(b.xl, p.x) + std::max(b.yh, p.y) - std::min(b.yl, p.y) + detour(p.x, p.y, b.xl, b.yl, b.xh, b.yh));
    }
    return value;
  };
  // Exact acceptance scores touch only the affected nets; scanning the whole
  // design for every lane/reversal would make IO adjustment dominate GP.
  const auto net_cost = [&](const std::vector<int>& nets) {
    double value = 0;
    for (int net : nets) {
      double xl = INFINITY, yl = INFINITY, xh = -INFINITY, yh = -INFINITY;
      for (int k = d.flat_net2pin_start[net]; k < d.flat_net2pin_start[net + 1]; ++k) {
        const int p = d.flat_net2pin[k], n = d.pin2node[p];
        const double x = (size_t(n) >= first ? xy[n - first].x : d.node_x[n]) + d.pin_offset_x[p];
        const double y = (size_t(n) >= first ? xy[n - first].y : d.node_y[n]) + d.pin_offset_y[p];
        xl = std::min(xl, x);
        xh = std::max(xh, x);
        yl = std::min(yl, y);
        yh = std::max(yh, y);
      }
      if (!std::isfinite(xl)) {
        continue;
      }
      value += d.net_weights[net] * (xh - xl + yh - yl);
      if (detour.empty()) {
        continue;
      }
      // Each IO pin of the net detours around the macros between it and the rest of the net.
      for (int k = d.flat_net2pin_start[net]; k < d.flat_net2pin_start[net + 1]; ++k) {
        const int t = d.pin2node[d.flat_net2pin[k]];
        if (size_t(t) < first) {
          continue;
        }
        double ol = INFINITY, ob = INFINITY, orr = -INFINITY, ot = -INFINITY;
        for (int q = d.flat_net2pin_start[net]; q < d.flat_net2pin_start[net + 1]; ++q) {
          const int p = d.flat_net2pin[q], n = d.pin2node[p];
          if (n == t) {
            continue;
          }
          const double x = (size_t(n) >= first ? xy[n - first].x : d.node_x[n]) + d.pin_offset_x[p];
          const double y = (size_t(n) >= first ? xy[n - first].y : d.node_y[n]) + d.pin_offset_y[p];
          ol = std::min(ol, x);
          orr = std::max(orr, x);
          ob = std::min(ob, y);
          ot = std::max(ot, y);
        }
        if (std::isfinite(ol)) {
          value += d.net_weights[net] * detour(xy[t - first].x, xy[t - first].y, ol, ob, orr, ot);
        }
      }
    }
    return value;
  };
  const auto apply = [&] {
    for (size_t i = 0; i < count; ++i) {
      d.node_x[first + i] = xy[i].x;
      d.node_y[first + i] = xy[i].y;
    }
  };
  const auto ordered = [&](const std::vector<int>& group) {
    if (group.size() < 3) {
      return true;
    }
    std::vector<int> order = group;
    std::sort(order.begin(), order.end(), [&](int a, int b) { return precedes(xy[a], xy[b]); });
    const auto zero = std::find(order.begin(), order.end(), group.front()) - order.begin();
    bool up = true, down = true;
    for (size_t k = 0; k < group.size(); ++k) {
      up &= order[(zero + k) % group.size()] == group[k];
      down &= order[(zero + group.size() - k) % group.size()] == group[k];
    }
    return up || down;
  };
  Pin_adjust_stats stats;
  stats.before = dp::hpwl(d);
  const auto original = xy;
  const auto same_layer = [&](size_t i, const Point& slot) {
    if (!layered || !fixed(i)) {
      return xy[i].layer == slot.layer;
    }
    const auto& shapes = fp.terminals[i].shapes;
    return shapes.empty() || std::ranges::any_of(shapes, [&](const auto& shape) { return shape.layer == slot.layer; });
  };
  std::vector<bool> occupied(count);
  for (size_t i = 0; i < count; ++i) {
    occupied[i] = !initialize || fixed(i);
  }
  for (const auto& [name, group] : groups) {
    (void)name;
    if (std::all_of(group.begin(), group.end(), fixed)) {
      continue;
    }
    // A restart can inherit unordered positions from the ordinary pin
    // assignment. Only the first update can establish the missing order.
    // Keep the fixed lanes and every other bus reserved during that solve.
    const bool reorder = !initialize && inherited_start && !ordered(group);
    if (reorder) {
      for (int pin : group) {
        occupied[pin] = fixed(pin);
      }
    }
    // Mark occupied perimeter intervals once per bus, rather than checking
    // every other pin inside the lane-by-slot dynamic program.
    std::vector<int> blocked(slots.size()), blocker(slots.size(), -1);
    for (size_t i = 0; i < count; ++i) {
      if (!occupied[i]) {
        continue;
      }
      // A fully fixed imported pin may lie inside the die. It is an obstacle
      // only when its actual geometry reaches a perimeter slot.
      if (edge_distance(xy[i]) > gap) {
        for (size_t j = 0; j < slots.size(); ++j) {
          if (same_layer(i, slots[j]) && std::abs(xy[i].x - slots[j].x) + std::abs(xy[i].y - slots[j].y) < gap - .1) {
            ++blocked[j];
            blocker[j] = i;
          }
        }
        continue;
      }
      const double t = position(xy[i]);
      for (double shift : {-perimeter, 0., perimeter}) {
        auto lo = std::upper_bound(slot_position.begin(), slot_position.end(), t + shift - gap + .1);
        auto hi = std::lower_bound(slot_position.begin(), slot_position.end(), t + shift + gap - .1);
        for (auto it = lo; it != hi; ++it) {
          const size_t j = it - slot_position.begin();
          if (!same_layer(i, slots[j])) {
            continue;
          }
          ++blocked[j];
          blocker[j] = i;
        }
      }
    }
    const auto clear = [&](size_t slot, int pin) { return !blocked[slot] || (blocked[slot] == 1 && blocker[slot] == pin); };
    if (initialize || reorder) {
      // Ordered assignment by prefix-min dynamic programming. Other buses may
      // occupy intervening slots. A fixed lane anchors the circular cut; free
      // buses try the perimeter origin and their first lane's preferred slot.
      const auto anchor = std::find_if(group.begin(), group.end(), fixed);
      const int pivot = anchor == group.end() ? 0 : int(anchor - group.begin());
      std::vector<size_t> starts{0};
      if (anchor != group.end()) {
        starts = {size_t(std::find(slots.begin(), slots.end(), xy[*anchor]) - slots.begin())};
      } else if (!slots.empty()) {
        starts.push_back(std::min_element(slots.begin(), slots.end(), [&](const Point& a, const Point& b) { return cost(group[0], a) < cost(group[0], b); })
                         - slots.begin());
      }
      double best = INFINITY;
      std::vector<Point> chosen;
      for (int direction : {1, -1}) {
        for (size_t start : starts) {
          const size_t m = slots.size();
          if (!m || start >= m) {
            continue;
          }
          std::vector<int> sequence;
          for (size_t k = 0; k < group.size(); ++k) {
            sequence.push_back(group[(pivot + direction * int(k) + int(group.size())) % group.size()]);
          }
          const auto assigned = ordered_pin_slots(sequence.size(), m, [&](size_t k, size_t slot) {
            const auto& p = slots[(start + slot) % m];
            const int pin = sequence[k];
            if ((fixed(pin) && p != xy[pin]) || !clear((start + slot) % m, pin)) {
              return double(INFINITY);
            }
            return cost(pin, p);
          });
          if (assigned.empty()) {
            continue;
          }
          double value = 0;
          for (size_t k = 0; k < sequence.size(); ++k) {
            value += cost(sequence[k], slots[(start + assigned[k]) % m]);
          }
          if (value < best) {
            best = value;
            chosen = xy;
            for (size_t k = 0; k < sequence.size(); ++k) {
              chosen[sequence[k]] = slots[(start + assigned[k]) % m];
            }
          }
        }
      }
      if (chosen.empty()) {
        throw std::runtime_error("no feasible ordered IO slots for bus " + name);
      }
      xy = std::move(chosen);
      for (int pin : group) {
        occupied[pin] = true;
      }
      apply();
      continue;
    }
    if (!ordered(group)) {
      throw std::runtime_error("FP IO bus lost its circular bit order");
    }
    for (int pin : group) {
      if (fixed(pin)) {
        continue;
      }
      const Point before = xy[pin];
      Point best = before;
      double value = cost(pin, before);
      // A single lane can move only between its current circular neighbors.
      // Establish that interval once instead of sorting the whole bus for
      // every improving slot. Three or fewer lanes permit either orientation;
      // tied perimeter projections retain the general ordering check.
      const double before_position = position(before);
      std::optional<std::pair<double, double>> order_window;
      if (group.size() > 3) {
        std::vector<double> positions;
        positions.reserve(group.size());
        for (int q : group) {
          positions.push_back(position(xy[q]));
        }
        std::sort(positions.begin(), positions.end());
        if (std::adjacent_find(positions.begin(), positions.end()) == positions.end()) {
          const size_t at = std::lower_bound(positions.begin(), positions.end(), before_position) - positions.begin();
          order_window = {positions[(at + positions.size() - 1) % positions.size()], positions[(at + 1) % positions.size()]};
        }
      }
      const auto ordered_candidate = [&](size_t slot) {
        if (group.size() <= 3) {
          return true;
        }
        if (order_window) {
          const auto [lo, hi] = *order_window;
          const double t = slot_position[slot];
          if (t != lo && t != hi) {
            return lo < hi ? lo < t && t < hi : t > lo || t < hi;
          }
        }
        return ordered(group);
      };
      // Other lanes of this bus may have moved since the occupancy map was
      // built. Check those few lanes explicitly; other-bus obstacles are static.
      for (size_t slot = 0; slot < slots.size(); ++slot) {
        const auto& p = slots[slot];
        const double delta = std::abs(before_position - slot_position[slot]);
        if (std::min(delta, perimeter - delta) > limit || !clear(slot, pin)) {
          continue;
        }
        const double candidate = cost(pin, p);
        if (candidate >= value) {
          continue;
        }
        if (std::any_of(group.begin(), group.end(),
                        [&](int q) { return q != pin && same_layer(q, p) && std::abs(xy[q].x - p.x) + std::abs(xy[q].y - p.y) < gap - .1; })) {
          continue;
        }
        xy[pin] = p;
        if (ordered_candidate(slot)) {
          value = candidate;
          best = p;
        }
      }
      xy[pin] = best;
      const double next = net_cost(incident[pin]);
      xy[pin] = before;
      const double prior = net_cost(incident[pin]);
      if (next < prior - improvement * std::max(1., cost(pin, before))) {
        xy[pin] = best;
        apply();
      }
    }
    if (group.size() > 1) {
      const auto saved = xy;
      std::vector<int> nets;
      for (int pin : group) {
        nets.insert(nets.end(), incident[pin].begin(), incident[pin].end());
      }
      std::sort(nets.begin(), nets.end());
      nets.erase(std::unique(nets.begin(), nets.end()), nets.end());
      const double prior = net_cost(nets);
      bool allowed = true;
      // Reverse around each possible physical anchor. This includes reversals
      // around a fixed middle lane; unrelated interleaved pins retain positions.
      double best_cost = prior;
      size_t best_shift = 0;
      for (size_t shift = 0; shift < group.size(); ++shift) {
        xy = saved;
        for (size_t k = 0; k < group.size(); ++k) {
          xy[group[k]] = saved[group[(shift + group.size() - k) % group.size()]];
        }
        allowed = true;
        for (int pin : group) {
          allowed &= (!fixed(pin) || xy[pin] == saved[pin]) && distance(xy[pin], original[pin]) <= limit;
        }
        if (!allowed) {
          continue;
        }
        const double value = net_cost(nets);
        if (value < best_cost) {
          best_cost = value;
          best_shift = shift;
        }
      }
      double local = 0;
      for (int pin : group) {
        local += cost(pin, saved[pin]);
      }
      xy = saved;
      if (best_cost < prior - improvement * std::max(1., local)) {
        // A reversal exchanges pairs of sites. Original sites carry their
        // metal in the terminal, while newly selected slots install it below.
        for (size_t k = 0; k < group.size(); ++k) {
          const size_t other = (best_shift + group.size() - k) % group.size();
          if (k < other) {
            std::swap(xy[group[k]], xy[group[other]]);
            if (layered) {
              std::swap(fp.terminals[group[k]].shapes, fp.terminals[group[other]].shapes);
            }
          }
        }
        ++stats.reversals;
      }
      apply();
    }
  }
  apply();
  for (size_t i = 0; i < count; ++i) {
    if (xy[i] != original[i]) {
      ++stats.moved;
      stats.travel += distance(xy[i], original[i]);
    }
    if (layered && !fixed(i) && xy[i].half > 0) {
      xy[i].install(fp.terminals[i]);
      continue;
    }
    fp.terminals[i].x = std::llround(xy[i].x);
    fp.terminals[i].y = std::llround(xy[i].y);
  }
  stats.after = dp::hpwl(d);
  return stats;
}
}  // namespace livehd::placement
