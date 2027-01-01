// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <numeric>

#include "chunk_geometry.hpp"

namespace livehd::placement {
namespace {
using Box = Chunk_box;
using Point = std::array<double, 2>;
using Ids = std::vector<int>;

double size(const Box& b, int k) { return b[k + 2] - b[k]; }
double area(const Box& b) { return size(b, 0) * size(b, 1); }
double mid(const Box& b, int k) { return (b[k] + b[k + 2]) * .5; }

struct Mass {
  double weight = 0;
  Point at{};
  void add(const Mass& m) {
    weight += m.weight;
    for (int k : {0, 1}) {
      at[k] = std::lerp(at[k], m.at[k], m.weight / weight);
    }
  }
};

// Equalize demand along the longer axis, keeping the order of the net
// relaxation. These continuous bins have no knowledge of cuts or workers.
void distribute(Ids ids, const std::vector<Mass>& demand, Box box, std::vector<Box>& bins) {
  if (ids.size() == 1) {
    bins[ids.front()] = box;
    return;
  }
  const int k = size(box, 1) > size(box, 0);
  std::stable_sort(ids.begin(), ids.end(), [&](int i, int j) { return demand[i].at[k] < demand[j].at[k]; });
  const double total = std::accumulate(ids.begin(), ids.end(), 0., [&](double v, int i) { return v + demand[i].weight; });
  const auto biggest = std::ranges::max_element(ids, {}, [&](int i) { return demand[i].weight; });
  if (demand[*biggest].weight > .5 * total) {
    // Never squeeze both sides into thin strips around one large color.
    if (biggest - ids.begin() < std::ssize(ids) / 2) {
      std::rotate(ids.begin(), biggest, biggest + 1);
    } else {
      std::rotate(biggest, biggest + 1, ids.end());
    }
  }
  double used = demand[ids.front()].weight;
  auto boundary = ids.begin() + 1;
  while (boundary + 1 != ids.end() && used + .5 * demand[*boundary].weight < .5 * total) {
    used += demand[*boundary++].weight;
  }
  auto a = box, b = box;
  a[k + 2] = b[k] = std::lerp(box[k], box[k + 2], used / total);
  distribute({ids.begin(), boundary}, demand, a, bins);
  distribute({boundary, ids.end()}, demand, b, bins);
}
Ids indices(size_t n) {
  Ids ids(n);
  std::iota(ids.begin(), ids.end(), 0);
  return ids;
}
void translate(Box& b, int k, double step, const Box& core) {
  const auto span = size(b, k);
  if (span <= size(core, k)) {
    b[k] = std::clamp(b[k] + step, core[k], core[k + 2] - span);
  } else {
    b[k] = mid(core, k) - .5 * span;
  }
  b[k + 2] = b[k] + span;
}
}  // namespace

void spread_footprints(std::vector<Box>& boxes, const std::vector<Floorplan_color>& colors, Box core) {
  std::vector<Mass> items, groups(colors.size());
  for (const auto& b : boxes) {
    items.push_back({
        area(b), {mid(b, 0), mid(b, 1)}
    });
  }
  std::map<std::string_view, Ids> families;
  for (size_t j = 0; j < colors.size(); ++j) {
    for (int i : colors[j].members) {
      groups[j].add(items[i]);
    }
    families[colors[j].family].push_back(j);
  }
  std::vector<Mass> demand;
  for (const auto& [name, ids] : families) {
    auto& d = demand.emplace_back();
    for (int j : ids) {
      d.add(groups[j]);
    }
  }
  std::vector<Box> family_boxes(families.size()), color_boxes(colors.size()), bins(items.size());
  distribute(indices(families.size()), demand, core, family_boxes);
  size_t f = 0;
  for (const auto& [name, ids] : families) {
    distribute(ids, groups, family_boxes[f++], color_boxes);
  }
  for (size_t j = 0; j < colors.size(); ++j) {
    distribute(colors[j].members, items, color_boxes[j], bins);
  }
  const auto n = boxes.size();
  for (size_t i = 0; i < n; ++i) {
    for (int k : {0, 1}) {
      translate(boxes[i], k, mid(bins[i], k) - mid(boxes[i], k), core);
    }
  }

  // A square color or a padded macro can protrude from its bin. Repel
  // intersecting pairs along their shortest escape direction. Shift the
  // lighter body farther and pass unused travel at a core edge to its peer.
  auto order = indices(n);
  double best_overlap = INFINITY;
  std::vector<Box> best;
  for (int round = 0; round < 64; ++round) {
    std::stable_sort(order.begin(), order.end(), [&](int i, int j) { return boxes[i][0] < boxes[j][0]; });
    const auto snapshot = boxes;
    double moved = 0, overlap = 0;
    for (size_t a = 0; a < n; ++a) {
      const int i = order[a];
      for (size_t b = a + 1; b < n && snapshot[order[b]][0] < snapshot[i][2]; ++b) {
        const int j = order[b];
        const auto& u = snapshot[i];
        const auto& v = snapshot[j];
        overlap += (std::min(u[2], v[2]) - v[0]) * std::max(0., std::min(u[3], v[3]) - std::max(u[1], v[1]));
        auto gap = [&](int k) { return std::min(boxes[i][k + 2] - boxes[j][k], boxes[j][k + 2] - boxes[i][k]); };
        if (gap(0) <= 0 || gap(1) <= 0) {
          continue;
        }
        // A pair at the die edge may have too little travel on the
        // shorter axis. Let it escape in the other direction instead.
        auto effort = [&](int k) {
          const double free = size(core, k) - size(boxes[i], k) - size(boxes[j], k);
          return gap(k) + std::max(0., -free);
        };
        const int k = effort(1) < effort(0);
        const int left = mid(boxes[i], k) < mid(boxes[j], k) ? i : j;
        const int right = left == i ? j : i;
        const double correction = (round < 32 ? .8 : 1.) * gap(k);
        const double room_l = boxes[left][k] - core[k], room_r = core[k + 2] - boxes[right][k + 2];
        const double share = items[right].weight / (items[left].weight + items[right].weight);
        const double dl = std::min(room_l, std::max(correction * share, correction - room_r));
        const double dr = std::min(room_r, correction - dl);
        translate(boxes[left], k, -dl, core);
        translate(boxes[right], k, dr, core);
        moved = std::max(moved, dl + dr);
      }
    }
    // Dense banks can oscillate as a pair separates and pushes against
    // a third neighbor. Keep the least overlapping global placement.
    if (overlap < best_overlap) {
      best_overlap = overlap;
      best = snapshot;
    }
    if (!overlap || moved < 1e-6 * std::min(size(core, 0), size(core, 1))) {
      break;
    }
  }
  boxes = std::move(best);
}
}  // namespace livehd::placement
