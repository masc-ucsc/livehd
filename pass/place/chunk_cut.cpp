// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "chunk_cut.hpp"

#include <algorithm>
#include <limits>
#include <numeric>

namespace livehd::placement {
namespace {
// A side may miss its share of the load by this part of what is cut. Colors are indivisible, and the wires need the room.
constexpr double balance = .1;
constexpr int passes = 8;
constexpr int rounds = 200;  // of the relaxation, which settles long before for most designs

struct Part {
  Free_area::Box box{};
  std::vector<int> ids;
  int homes = 1;
};
// A net seen from one cut: its length along the cut axis with objects on the low side only, on the high side only, on both.
struct Wire {
  std::array<int, 2> count{};
  std::array<double, 4> length{};
  int net = 0;
  static int mask(int low, int high) { return int(low > 0) + 2 * int(high > 0); }
  // Change of the length when one of its objects leaves side `from`.
  double change(int from) const {
    const int step = from ? 1 : -1;
    return length[mask(count[0] + step, count[1] - step)] - length[mask(count[0], count[1])];
  }
};
}  // namespace

double Free_area::inside(const Box& box) const {
  double area = (box[2] - box[0]) * (box[3] - box[1]);
  for (const auto& o : obstacles) {
    const double w = std::min(o[2], box[2]) - std::max(o[0], box[0]), h = std::min(o[3], box[3]) - std::max(o[1], box[1]);
    if (w > 0 && h > 0) {
      area -= w * h;
    }
  }
  return std::max(0., area);
}
Free_area::Point Free_area::center(const Box& box) const {
  double area = (box[2] - box[0]) * (box[3] - box[1]);
  Point sum{area * (box[0] + box[2]) / 2, area * (box[1] + box[3]) / 2};
  const double whole = area;
  for (const auto& o : obstacles) {
    const Box b{std::max(o[0], box[0]), std::max(o[1], box[1]), std::min(o[2], box[2]), std::min(o[3], box[3])};
    if (b[0] < b[2] && b[1] < b[3]) {
      const double a = (b[2] - b[0]) * (b[3] - b[1]);
      area -= a;
      for (int k = 0; k < 2; ++k) {
        sum[k] -= a * (b[k] + b[k + 2]) / 2;
      }
    }
  }
  if (area <= 1e-9 * whole) {
    return {(box[0] + box[2]) / 2, (box[1] + box[3]) / 2};
  }
  return {sum[0] / area, sum[1] / area};
}
double Free_area::reach(const Box& box, int axis, double wanted, bool high) const {
  const int cross = axis ^ 1;
  const double width = box[axis + 2] - box[axis], height = box[cross + 2] - box[cross];
  std::vector<std::pair<double, double>> steps;  // distance from the side, change of the free cross section there
  for (const auto& o : obstacles) {
    const double blocked = std::min(o[cross + 2], box[cross + 2]) - std::max(o[cross], box[cross]);
    double from = std::max(o[axis], box[axis]) - box[axis], to = std::min(o[axis + 2], box[axis + 2]) - box[axis];
    if (blocked <= 0 || from >= to) {
      continue;
    }
    if (high) {
      std::swap(from, to);
      from = width - from;
      to = width - to;
    }
    steps.emplace_back(from, -blocked);
    steps.emplace_back(to, blocked);
  }
  std::sort(steps.begin(), steps.end());
  double at = 0, open = height;
  for (const auto& [next, change] : steps) {
    if (open * (next - at) >= wanted) {
      break;
    }
    wanted -= open * (next - at);
    at = next;
    open += change;
  }
  return wanted <= 0 ? at : open > 1e-9 * height ? std::min(width, at + wanted / open) : width;
}

namespace {
class Cutter {
  const Free_area& free;
  const std::vector<Cut_net>& nets;
  const double bound;  // bytes of a home, 0 is no bound
  std::vector<Cut_object> objects;
  std::vector<std::vector<int>> incident;
  std::vector<int> side;  // of the running cut; -1 outside of it
  std::vector<double> gain;
  std::vector<bool> locked;
  std::vector<int> local;

  void relax(const std::vector<int>& ids, int axis, double tolerance);

public:
  Cutter(const Free_area& area, uint64_t capacity, std::vector<Cut_object> list, const std::vector<Cut_net>& wires)
      : free(area)
      , nets(wires)
      , bound(double(capacity))
      , objects(std::move(list))
      , incident(objects.size())
      , side(objects.size(), -1)
      , gain(objects.size())
      , locked(objects.size())
      , local(nets.size(), -1) {
    for (size_t e = 0; e < nets.size(); ++e) {
      for (int i : nets[e].objects) {
        incident[i].push_back(e);
      }
    }
  }
  void split(Part& part, Part& low, Part& high);
};

// Every object moves to the mean of its nets, each seen at the mean of its other ends, until nothing moves any more. The
// homes outside of the part and the fixed ends hold the objects apart.
void Cutter::relax(const std::vector<int>& ids, int axis, double tolerance) {
  std::vector<double> sum(nets.size());
  for (int i : ids) {
    for (int e : incident[i]) {
      sum[e] = 0;
      for (int j : nets[e].objects) {
        sum[e] += objects[j].position[axis];
      }
    }
  }
  for (int round = 0; round < rounds; ++round) {
    double moved = 0;
    for (int i : ids) {
      double& at = objects[i].position[axis];
      double target = 0, weight = 0;
      for (int e : incident[i]) {
        const auto& net = nets[e];
        const double ends = double(net.objects.size()) - 1 + bool(net.fixed);
        target += (sum[e] - at + (net.fixed ? std::clamp(at, (*net.fixed)[axis], (*net.fixed)[axis + 2]) : 0.)) / ends;
        ++weight;
      }
      if (weight > 0) {
        const double step = target / weight - at;
        for (int e : incident[i]) {
          sum[e] += step;
        }
        at += step;
        moved = std::max(moved, std::abs(step));
      }
    }
    if (moved < tolerance) {
      break;
    }
  }
}

void Cutter::split(Part& part, Part& low, Part& high) {
  const int axis = part.box[2] - part.box[0] >= part.box[3] - part.box[1] ? 0 : 1;
  low = {part.box, {}, part.homes / 2};
  high = {part.box, {}, part.homes - part.homes / 2};
  const double goal = double(low.homes) / part.homes, room = free.inside(part.box);
  low.box[axis + 2] = high.box[axis] = part.box[axis] + free.reach(part.box, axis, goal * room);
  const std::array<double, 2> middle{free.center(low.box)[axis], free.center(high.box)[axis]};
  double load = 0, total = 0, bytes = 0, all_bytes = 0, low_area = 0, area = 0;  // low side and both
  int colors = 0, all_colors = 0;
  for (int i : part.ids) {
    total += objects[i].load;
    all_bytes += double(objects[i].bytes);
    area += objects[i].area;
    all_colors += objects[i].color;
  }
  // A large movable macro costs little worker memory. Balance the space
  // separately so a cut cannot hide a whole bank in a logic-light corner.
  const bool mixed = std::ranges::any_of(part.ids, [&](int i) { return objects[i].macro; });
  const bool keep_colors = all_colors >= part.homes;
  const auto excess = [&](double l, double b, double a) {
    double over = std::max({0., goal - balance - l / total, l / total - goal - balance});
    if (mixed) {
      over += std::max(0., std::abs(a / area - goal) - balance);
    }
    if (bound > 0) {
      over += (std::max(0., b - low.homes * bound) + std::max(0., all_bytes - b - high.homes * bound)) / std::max(1., all_bytes);
    }
    return over;
  };
  // Start from the order of the relaxation, cut where the load is nearest its share.
  relax(part.ids, axis, 1e-4 * (part.box[axis + 2] - part.box[axis]));
  std::stable_sort(part.ids.begin(), part.ids.end(), [&](int i, int j) { return objects[i].position[axis] < objects[j].position[axis]; });
  size_t members = 0;
  do {
    const auto& o = objects[part.ids[members++]];
    load += o.load;
    bytes += double(o.bytes);
    low_area += o.area;
    colors += o.color;
    if (keep_colors && all_colors - colors == high.homes) {
      break;
    }
  } while (members + 1 < part.ids.size() && ((keep_colors && colors < low.homes) || load + objects[part.ids[members]].load / 2 <= goal * total));
  for (size_t k = 0; k < part.ids.size(); ++k) {
    side[part.ids[k]] = k >= members;
  }
  std::vector<Wire> wires;
  for (int i : part.ids) {
    for (int e : incident[i]) {
      if (local[e] < 0) {
        local[e] = int(wires.size());
        wires.emplace_back().net = e;
      }
      ++wires[local[e]].count[side[i]];
    }
  }
  for (auto& w : wires) {
    const auto& net = nets[w.net];
    double lo = std::numeric_limits<double>::infinity(), hi = -lo;
    if (net.fixed) {
      lo = (*net.fixed)[axis];
      hi = (*net.fixed)[axis + 2];
    }
    for (int i : net.objects) {
      if (side[i] < 0) {
        lo = std::min(lo, objects[i].position[axis]);
        hi = std::max(hi, objects[i].position[axis]);
      }
    }
    for (int mask = 1; mask < 4; ++mask) {
      w.length[mask] = std::max(hi, middle[mask >> 1]) - std::min(lo, middle[(mask & 1) ^ 1]);
    }
  }
  for (int pass = 0; pass < passes; ++pass) {
    for (int i : part.ids) {
      locked[i] = false;
      gain[i] = 0;
      for (int e : incident[i]) {
        gain[i] -= wires[local[e]].change(side[i]);
      }
    }
    std::vector<int> moves;
    size_t keep = 0;
    double saved = 0, best = 0, best_excess = excess(load, bytes, low_area);
    const auto flip = [&](int i, bool update) {
      const int from = side[i];
      for (int e : incident[i]) {
        auto& w = wires[local[e]];
        const std::array<double, 2> before{w.change(0), w.change(1)};
        --w.count[from];
        ++w.count[from ^ 1];
        const std::array<double, 2> change{w.change(0) - before[0], w.change(1) - before[1]};
        if (update && (change[0] != 0 || change[1] != 0)) {
          for (int j : nets[e].objects) {
            if (side[j] >= 0) {
              gain[j] -= change[side[j]];
            }
          }
        }
      }
      side[i] = from ^ 1;
      const double sign = from ? 1 : -1;
      load += sign * objects[i].load;
      bytes += sign * double(objects[i].bytes);
      low_area += sign * objects[i].area;
      if (objects[i].color) {
        colors += from ? 1 : -1;
      }
      members += from ? 1 : -1;
    };
    while (true) {
      const double now = excess(load, bytes, low_area);
      int pick = -1;
      for (int i : part.ids) {
        if (locked[i] || (pick >= 0 && gain[i] <= gain[pick]) || members == (side[i] ? part.ids.size() - 1 : 1)) {
          continue;
        }
        if (keep_colors && objects[i].color && (side[i] ? all_colors - colors == high.homes : colors == low.homes)) {
          continue;
        }
        const double sign = side[i] ? 1 : -1;
        const double then = excess(load + sign * objects[i].load, bytes + sign * double(objects[i].bytes), low_area + sign * objects[i].area);
        if (then <= 0 || then < now) {
          pick = i;
        }
      }
      if (pick < 0) {
        break;
      }
      saved += gain[pick];
      locked[pick] = true;
      flip(pick, true);
      moves.push_back(pick);
      const double over = excess(load, bytes, low_area);
      if (over < best_excess || (over == best_excess && saved > best + 1e-9 * std::abs(best))) {
        best = saved;
        best_excess = over;
        keep = moves.size();
      }
    }
    while (moves.size() > keep) {
      flip(moves.back(), false);
      moves.pop_back();
    }
    if (!keep) {
      break;
    }
  }
  // Recompute the final area without accumulated move/undo rounding.
  low_area = 0;
  for (int i : part.ids) {
    (side[i] ? high : low).ids.push_back(i);
    low_area += side[i] ? 0. : objects[i].area;
  }
  low.box[axis + 2] = high.box[axis] = part.box[axis] + free.reach(part.box, axis, low_area / area * room);
  for (const auto* half : {&low, &high}) {
    const auto at = free.center(half->box);
    for (int i : half->ids) {
      objects[i].position[axis] = at[axis];
      side[i] = -1;
    }
  }
  for (const auto& w : wires) {
    local[w.net] = -1;
  }
}

}  // namespace

std::vector<Cut_home> cut_core(const Free_area::Box& core, const Free_area& free, int homes, uint64_t capacity, std::vector<Cut_object> objects,
                               const std::vector<Cut_net>& nets) {
  std::vector<Part> parts(1);
  parts.front().box = core;
  parts.front().homes = homes;
  parts.front().ids.resize(objects.size());
  std::iota(parts.front().ids.begin(), parts.front().ids.end(), 0);
  Cutter cutter(free, capacity, std::move(objects), nets);
  for (bool again = true; again;) {
    again = false;
    std::vector<Part> next;
    for (auto& part : parts) {
      if (part.homes < 2 || part.ids.size() < 2) {
        next.push_back(std::move(part));
        continue;
      }
      again = true;
      Part low, high;
      cutter.split(part, low, high);
      next.push_back(std::move(low));
      next.push_back(std::move(high));
    }
    parts = std::move(next);
  }
  std::vector<Cut_home> result;
  for (auto& part : parts) {
    std::sort(part.ids.begin(), part.ids.end());
    result.push_back({part.box, std::move(part.ids)});
  }
  return result;
}
}  // namespace livehd::placement
