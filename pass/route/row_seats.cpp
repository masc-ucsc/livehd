// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "row_seats.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <ranges>
#include <tuple>

namespace livehd::routing {
namespace {
// Cells that abut. `sum` adds up where the group would start for each cell to stand where placement wants it, so it stands best at sum / count.
struct Group {
  double count = 0, sum = 0, x = 0;
  int64_t width = 0;
  size_t first = 0;  // its first cell in the stretch
};
struct Stretch {
  Row_stretch room;
  int64_t used = 0;
  std::vector<size_t> cells;
  std::vector<Group> groups;
};

// Adds a cell behind all others of the stretch: groups that it would overlap join it. Returns how many groups stay as they are.
size_t join(const Stretch& s, const Floating_cell& cell, Group& group) {
  group = {1, double(cell.x), 0, cell.width, s.cells.size()};
  const auto settle = [&] { group.x = std::clamp(group.sum / group.count, double(s.room.lo), double(s.room.hi - group.width)); };
  settle();
  size_t kept = s.groups.size();
  for (; kept > 0 && s.groups[kept - 1].x + double(s.groups[kept - 1].width) > group.x; --kept) {
    const auto& before = s.groups[kept - 1];
    group.sum = before.sum + group.sum - group.count * double(before.width);
    group.count += before.count;
    group.width += before.width;
    group.first = before.first;
    settle();
  }
  return kept;
}
}  // namespace

std::vector<std::optional<std::pair<int64_t, int64_t>>> seat_cells(std::vector<Row_stretch> stretches, std::span<const Floating_cell> cells, int64_t site,
                                                                   const std::function<bool(size_t cell, int64_t y)>& allowed) {
  std::ranges::sort(stretches, {}, [](const Row_stretch& s) { return std::tuple(s.y, s.lo); });
  std::vector<std::optional<std::pair<int64_t, int64_t>>> seats(cells.size());
  // A cell that stands legally across the edge of a margin fits into neither part. It keeps its place, and both parts end there.
  for (size_t c = 0; c < cells.size(); ++c) {
    const auto& cell = cells[c];
    const auto right = std::ranges::upper_bound(stretches, std::pair(cell.y, cell.x), {}, [](const Row_stretch& s) { return std::pair(s.y, s.lo); });
    if (!cell.in_margin || right == stretches.begin() || right == stretches.end()) {
      continue;
    }
    const auto left = std::prev(right);
    const int64_t end = cell.x + cell.width;
    if (left->y == cell.y && right->y == cell.y && left->hi == right->lo && end > left->hi && end <= right->hi && (cell.x - left->lo) % site == 0
        && allowed(c, cell.y)) {
      seats[c] = {cell.x, cell.y};
      left->hi = cell.x;
      right->lo = end;
    }
  }
  std::vector<std::pair<int64_t, std::vector<Stretch>>> rows;
  for (const auto& s : stretches) {
    if (rows.empty() || rows.back().first != s.y) {
      rows.push_back({s.y, {}});
    }
    rows.back().second.push_back({s, 0, {}, {}});
  }
  std::vector<size_t> order(cells.size());
  std::iota(order.begin(), order.end(), size_t{0});
  std::ranges::stable_sort(order, {}, [&](size_t c) { return cells[c].x; });
  for (const size_t c : order) {
    const auto& cell = cells[c];
    if (seats[c]) {
      continue;
    }
    double least = std::numeric_limits<double>::infinity();
    Stretch* best = nullptr;
    // Both return false once a step further in the same direction can't be nearer than the best place so far.
    const auto try_stretch = [&](Stretch& s, double dy) {
      const double dx = double(std::max({int64_t{0}, s.room.lo - cell.x, cell.x + cell.width - s.room.hi}));
      if (dx + dy >= least) {
        return false;
      }
      if (s.used + cell.width <= s.room.hi - s.room.lo && (!s.room.margin || cell.in_margin)) {
        Group group;
        join(s, cell, group);
        const double cost = std::abs(group.x + double(group.width - cell.width) - double(cell.x)) + dy;
        if (cost < least) {
          least = cost;
          best = &s;
        }
      }
      return true;
    };
    const auto try_row = [&](std::pair<int64_t, std::vector<Stretch>>& row) {
      const double dy = std::abs(double(row.first - cell.y));
      if (dy >= least) {
        return false;
      }
      if (allowed(c, row.first)) {
        const auto here = std::ranges::partition_point(row.second, [&](const Stretch& s) { return s.room.hi <= cell.x; });
        // The cell can stick out of `here`: the stretch behind it may still be nearer.
        for (auto s = here; s != row.second.end() && (try_stretch(*s, dy) || s == here); ++s) {
        }
        for (auto s = here; s != row.second.begin() && try_stretch(*std::prev(s), dy); --s) {
        }
      }
      return true;
    };
    auto above = std::ranges::lower_bound(rows, cell.y, {}, &std::pair<int64_t, std::vector<Stretch>>::first);
    auto below = above;
    for (bool up = true, down = true; up || down;) {
      up = up && above != rows.end() && try_row(*above++);
      down = down && below != rows.begin() && try_row(*--below);
    }
    if (best) {
      Group group;
      best->groups.resize(join(*best, cell, group));
      best->groups.push_back(group);
      best->cells.push_back(c);
      best->used += cell.width;
    }
  }
  for (const auto& s : rows | std::views::values | std::views::join) {
    for (size_t g = 0; g < s.groups.size(); ++g) {
      int64_t x = s.room.lo + std::llround((s.groups[g].x - double(s.room.lo)) / double(site)) * site;
      for (size_t i = s.groups[g].first; i < (g + 1 < s.groups.size() ? s.groups[g + 1].first : s.cells.size()); ++i) {
        seats[s.cells[i]] = {x, s.room.y};
        x += cells[s.cells[i]].width;
      }
    }
  }
  return seats;
}
}  // namespace livehd::routing
