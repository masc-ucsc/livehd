// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "macro_clearance.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace livehd::placement {
namespace {
namespace dp = DreamPlace::native;
constexpr double none = std::numeric_limits<double>::infinity();

struct Block {
  double xl, yl, xh, yh;
  bool soft;
  bool overlaps(double x, double y, double w, double h) const { return x < xh && x + w > xl && y < yh && y + h > yl; }
};

// Two pins of a slow path that pull each other, seen from the cell of the first.
struct Pull {
  int pin, other;
  double weight;
};

// What global placement pays for the place of one cell: the half perimeter of its nets and the pulls on its pins.
class Cell_cost {
public:
  Cell_cost(const dp::Design& d, int cell, const std::vector<Pull>& pulls) : timing_(d.pin_timing ? &*d.pin_timing : nullptr) {
    const auto x = [&](int pin) { return d.node_x[size_t(d.pin2node[size_t(pin)])] + d.pin_offset_x[size_t(pin)]; };
    const auto y = [&](int pin) { return d.node_y[size_t(d.pin2node[size_t(pin)])] + d.pin_offset_y[size_t(pin)]; };
    for (int i = d.flat_node2pin_start[size_t(cell)]; i < d.flat_node2pin_start[size_t(cell) + 1]; ++i) {
      const int mine = d.flat_node2pin[size_t(i)];
      const auto net = size_t(d.pin2net[size_t(mine)]);
      if (!d.net_mask.empty() && !d.net_mask[net]) {
        continue;
      }
      Box box{none, none, -none, -none, d.pin_offset_x[size_t(mine)], d.pin_offset_y[size_t(mine)], net < d.net_weights.size() ? d.net_weights[net] : 1.};
      for (int j = d.flat_net2pin_start[net]; j < d.flat_net2pin_start[net + 1]; ++j) {
        if (const int pin = d.flat_net2pin[size_t(j)]; d.pin2node[size_t(pin)] != cell) {
          box.xl = std::min(box.xl, x(pin));
          box.xh = std::max(box.xh, x(pin));
          box.yl = std::min(box.yl, y(pin));
          box.yh = std::max(box.yh, y(pin));
        }
      }
      if (box.xl <= box.xh) {
        nets_.push_back(box);
      }
    }
    for (const auto& pull : pulls) {
      if (d.pin2node[size_t(pull.other)] != cell) {
        pulls_.push_back({x(pull.other) - d.pin_offset_x[size_t(pull.pin)], y(pull.other) - d.pin_offset_y[size_t(pull.pin)], pull.weight});
      }
    }
  }
  double at(double x, double y) const {
    double sum = 0;
    for (const auto& b : nets_) {
      const double px = x + b.dx, py = y + b.dy;
      sum += b.weight * (std::max(b.xh, px) - std::min(b.xl, px) + std::max(b.yh, py) - std::min(b.yl, py));
    }
    for (const auto& p : pulls_) {
      const double wx = std::abs(x - p.x), wy = std::abs(y - p.y);
      sum += p.weight * (timing_->length(wx) + timing_->length(wy));
    }
    return sum;
  }

private:
  struct Box {  // of the other pins, with the offset of the cell's own pin
    double xl, yl, xh, yh, dx, dy, weight;
  };
  struct Target {  // where the cell would have to be for the two pins to meet
    double x, y, weight;
  };
  const dp::PinTiming* timing_;
  std::vector<Box> nets_;
  std::vector<Target> pulls_;
};
}  // namespace

size_t clear_macros(dp::Design& d, double target_density, const std::vector<bool>& late) {
  std::vector<Block> blocks;
  for (size_t i = size_t(d.num_movable); i < d.node_x.size(); ++i) {
    if (i < d.node_macro.size() && d.node_macro[i] && d.node_size_x[i] > 0 && d.node_size_y[i] > 0) {
      const auto hx = d.node_halo_x.empty() ? 0. : d.node_halo_x[i];
      const auto hy = d.node_halo_y.empty() ? 0. : d.node_halo_y[i];
      blocks.push_back({d.node_x[i] - hx, d.node_y[i] - hy, d.node_x[i] + d.node_size_x[i] + hx, d.node_y[i] + d.node_size_y[i] + hy,
                        d.placement_mask(i) == dp::PlacementMask::soft});
    }
  }
  const auto standard = [&](int i) { return d.node_macro.empty() || !d.node_macro[size_t(i)]; };
  const auto placed_late = [&](size_t i) { return i < late.size() && late[i]; };
  const auto on_block = [&](int i, double x, double y) {  // what is in the way of cell i there
    const double w = d.node_size_x[size_t(i)], h = d.node_size_y[size_t(i)];
    const bool any = !placed_late(size_t(i));
    return std::ranges::find_if(blocks, [&](const Block& b) { return (any || !b.soft) && b.overlaps(x, y, w, h); });
  };
  std::vector<int> cells;
  std::vector<int> slot(size_t(d.num_movable), -1);  // of the cell in cells
  for (int i = 0; i < d.num_movable; ++i) {
    if (standard(i) && on_block(i, d.node_x[size_t(i)], d.node_y[size_t(i)]) != blocks.end()) {
      slot[size_t(i)] = int(cells.size());
      cells.push_back(i);
    }
  }
  if (cells.empty()) {
    return 0;
  }

  // The area of the cells in a grid of bins, so that the moved cells don't pile up at the edge of the macro.
  const auto& l = d.layout;
  double row_h = 0;
  for (int i = 0; i < d.num_movable; ++i) {
    row_h = standard(i) ? std::max(row_h, d.node_size_y[size_t(i)]) : row_h;
  }
  const double bin = std::max(1.0, 4 * row_h);
  const int cols = std::max(1, int(std::ceil((l.xh - l.xl) / bin))), rows = std::max(1, int(std::ceil((l.yh - l.yl) / bin)));
  const auto col = [&](double x) { return std::clamp(int((x - l.xl) / bin), 0, cols - 1); };
  const auto row = [&](double y) { return std::clamp(int((y - l.yl) / bin), 0, rows - 1); };
  const auto at = [&](int c, int r) { return size_t(r) * size_t(cols) + size_t(c); };
  std::vector<double> used(size_t(cols) * size_t(rows), 0);
  std::array<std::vector<double>, 2> rooms;  // for the cells of the initial placement, and for those placed late
  rooms.fill(std::vector<double>(used.size(), bin * bin));
  std::vector<char> beside(used.size(), 0);  // a macro covers a part of the bin
  for (const auto& b : blocks) {
    for (int r = row(b.yl); r <= row(b.yh); ++r) {
      for (int c = col(b.xl); c <= col(b.xh); ++c) {
        beside[at(c, r)] = 1;
      }
    }
    for (double y = b.yl + bin / 2; y < b.yh; y += bin) {
      for (double x = b.xl + bin / 2; x < b.xh; x += bin) {
        rooms[0][at(col(x), row(y))] = 0;
        if (!b.soft) {
          rooms[1][at(col(x), row(y))] = 0;
        }
      }
    }
  }
  for (int i = 0; i < d.num_movable; ++i) {
    const auto n = size_t(i);
    if (standard(i) && slot[n] < 0) {
      used[at(col(d.node_x[n] + d.node_size_x[n] / 2), row(d.node_y[n] + d.node_size_y[n] / 2))] += d.node_size_x[n] * d.node_size_y[n];
    }
  }

  std::vector<std::vector<Pull>> pulls(cells.size());
  std::vector<double> urgency(cells.size(), 0);
  if (const auto* timing = d.pin_timing && d.pin_timing->driver.size() == d.pin2node.size() ? &*d.pin_timing : nullptr) {
    for (size_t reader = 0; reader < timing->driver.size(); ++reader) {
      const int driver = timing->driver[reader];
      const double weight = driver < 0 ? 0 : timing->coefficient * timing->weight[reader];
      if (weight <= 0) {
        continue;
      }
      for (const auto& [pin, other] : {
               std::pair{int(reader),      driver},
               std::pair{     driver, int(reader)}
      }) {
        if (const int cell = d.pin2node[size_t(pin)]; cell < d.num_movable && slot[size_t(cell)] >= 0) {
          pulls[size_t(slot[size_t(cell)])].push_back({pin, other, weight});
          urgency[size_t(slot[size_t(cell)])] += weight;
        }
      }
    }
  }
  for (size_t i = 0; i < cells.size(); ++i) {
    for (int j = d.flat_node2pin_start[size_t(cells[i])]; j < d.flat_node2pin_start[size_t(cells[i]) + 1]; ++j) {
      if (const auto net = size_t(d.pin2net[size_t(d.flat_node2pin[size_t(j)])]); net < d.net_weights.size()) {
        urgency[i] += std::max(0., d.net_weights[net] - 1);
      }
    }
  }
  std::ranges::stable_sort(cells, [&](int a, int b) { return urgency[size_t(slot[size_t(a)])] > urgency[size_t(slot[size_t(b)])]; });

  size_t moved = 0;
  for (const int cell : cells) {
    const auto n = size_t(cell);
    const double x0 = d.node_x[n], y0 = d.node_y[n], w = d.node_size_x[n], h = d.node_size_y[n], area = w * h;
    const Cell_cost cost(d, cell, pulls[size_t(slot[n])]);
    const auto& room = rooms[placed_late(n)];
    const auto allowed = [&](double x, double y) {
      if (x < l.xl || y < l.yl || x + w > l.xh || y + h > l.yh) {
        return false;
      }
      const auto* box = d.node_boxes.empty() ? nullptr : &d.node_boxes[n];
      return !box || (x >= box->xl && x <= box->xh && y >= box->yl && y <= box->yh);
    };
    double best_x = x0, best_y = y0;
    // The four ways out, each a bin at a time up to the first one with room. The nearest tells how far to look around. It is only
    // taken when there is nothing better: right at the edge the cells of a macro end up on top of each other.
    const Block out = *on_block(cell, x0, y0);
    double nearest = none;
    for (const auto& [dx, dy] : {
             std::pair{-1,  0},
             std::pair{ 1,  0},
             std::pair{ 0, -1},
             std::pair{ 0,  1}
    }) {
      double x = dx < 0 ? out.xl - w : dx > 0 ? out.xh : x0;
      double y = dy < 0 ? out.yl - h : dy > 0 ? out.yh : y0;
      for (int step = 0; step < 64 && allowed(x, y); ++step, x += dx * bin, y += dy * bin) {
        const auto k = at(col(x + w / 2), row(y + h / 2));
        if (used[k] + area <= target_density * room[k] && on_block(cell, x, y) == blocks.end()) {
          if (const double way = std::abs(x - x0) + std::abs(y - y0); way < nearest) {
            nearest = way;
            best_x = x;
            best_y = y;
          }
          break;
        }
      }
    }
    const double reach = (nearest == none ? 64 * bin : 1.5 * nearest) + 6 * bin;
    std::pair best{none, none};  // the price, then the way there
    for (int r = row(y0 - reach); r <= row(y0 + reach); ++r) {
      for (int c = col(x0 - reach); c <= col(x0 + reach); ++c) {
        const auto k = at(c, r);
        if (used[k] + area > target_density * room[k]) {
          continue;
        }
        const double x = std::clamp(x0, l.xl + c * bin, l.xl + std::max(c * bin, (c + 1) * bin - w));
        const double y = std::clamp(y0, l.yl + r * bin, l.yl + std::max(r * bin, (r + 1) * bin - h));
        if (!allowed(x, y) || ((beside[k] || w > bin || h > bin) && on_block(cell, x, y) != blocks.end())) {
          continue;
        }
        if (const std::pair price{cost.at(x, y), std::abs(x - x0) + std::abs(y - y0)}; price < best) {
          best = price;
          best_x = x;
          best_y = y;
        }
      }
    }
    if (best.first == none && nearest == none) {
      continue;  // no room in reach: global placement has to move it
    }
    d.node_x[n] = best_x;
    d.node_y[n] = best_y;
    used[at(col(best_x + w / 2), row(best_y + h / 2))] += area;
    ++moved;
  }
  return moved;
}
}  // namespace livehd::placement
