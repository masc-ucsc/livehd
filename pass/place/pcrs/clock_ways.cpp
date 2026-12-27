// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_ways.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <queue>
#include <ranges>

namespace livehd::pcrs {
std::vector<Clock_place> clock_ways(std::span<const std::pair<double, double>> leaves, std::pair<double, double> source,
                                    std::span<const Clock_obstacle> obstacles, const Clock_way_cost& cost) {
  constexpr double none = std::numeric_limits<double>::infinity();
  // A port or a cell on an obstacle has its first stage beside it, so the ways begin there. From a port in the corner of the die, which is
  // outside of the core in both directions, no straight way leads into it.
  std::vector<std::pair<double, double>> ends;
  for (const auto& [x, y] : leaves) {
    ends.push_back(clear_site(obstacles, x, y));
  }
  source = clear_site(obstacles, source.first, source.second);
  Clock_obstacle box{source.first, source.second, source.first, source.second};
  const auto cover
      = [&](double xl, double yl, double xh, double yh) { box = {std::min(box.xl, xl), std::min(box.yl, yl), std::max(box.xh, xh), std::max(box.yh, yh)}; };
  for (const auto& [x, y] : ends) {
    cover(x, y, x, y);
  }
  const double pins = std::max(box.xh - box.xl, box.yh - box.yl);
  // A way can have to go around an obstacle, and then around the ones next to it. One without an end is the outside of the core.
  constexpr double endless = 1e8;
  const double beside = cost.stage_um / 4;
  std::vector<bool> inside(obstacles.size());
  for (bool grown = true; grown;) {
    grown = false;
    for (size_t i = 0; i < obstacles.size(); ++i) {
      const auto& o = obstacles[i];
      if (!inside[i] && o.xh - o.xl < endless && o.yh - o.yl < endless && o.xl < box.xh + beside && o.xh > box.xl - beside && o.yl < box.yh + beside
          && o.yh > box.yl - beside) {
        cover(o.xl, o.yl, o.xh, o.yh);
        inside[i] = grown = true;
      }
    }
  }
  const double size = std::max(box.xh - box.xl, box.yh - box.yl);
  const double step = std::max({std::min(cost.stage_um / 8, pins / 24), size / 200, 1e-3});
  const double x0 = box.xl - 1.5 * step, y0 = box.yl - 1.5 * step;
  const auto cols = size_t((box.xh - x0) / step) + 3, rows = size_t((box.yh - y0) / step) + 3, tiles = cols * rows;
  const auto tile = [&](const std::pair<double, double>& p) { return size_t((p.second - y0) / step) * cols + size_t((p.first - x0) / step); };
  std::vector<std::pair<double, double>> site(tiles, {none, none});  // none: the obstacles cover the tile
  std::vector<const Clock_obstacle*> near;
  std::vector<double> xs, ys;
  for (size_t r = 0; r < rows; ++r) {
    const double low = y0 + double(r) * step;
    near.clear();
    for (const auto& o : obstacles) {
      if (o.yl < low + step && o.yh > low) {
        near.push_back(&o);
      }
    }
    for (size_t c = 0; c < cols; ++c) {
      const double left = x0 + double(c) * step;
      auto& free = site[r * cols + c];
      const auto try_places = [&] {
        for (const double y : ys) {
          for (const double x : xs) {
            if (free.first == none && std::ranges::none_of(near, [&](const auto* o) { return x > o->xl && x < o->xh && y > o->yl && y < o->yh; })) {
              free = {x, y};
            }
          }
        }
      };
      xs = {left + .5 * step, left + .2 * step, left + .8 * step};
      ys = {low + .5 * step, low + .2 * step, low + .8 * step};
      try_places();
      if (free.first != none
          || std::ranges::any_of(near, [&](const auto* o) { return o->xl < left && o->xh > left + step && o->yl < low && o->yh > low + step; })) {
        continue;
      }
      // The channel between two macros can have room for little more than one buffer. It begins at the edge of one of them.
      for (const auto* o : near) {
        std::ranges::copy_if(std::array{o->xl, o->xh}, std::back_inserter(xs), [&](double x) { return x >= left && x <= left + step; });
        std::ranges::copy_if(std::array{o->yl, o->yh}, std::back_inserter(ys), [&](double y) { return y >= low && y <= low + step; });
      }
      try_places();
    }
  }
  site[tile(source)] = source;
  for (const auto& end : ends) {
    if (auto& free = site[tile(end)]; free.first == none) {
      free = end;
    }
  }
  // Along a line, the next tile where a stage can stand, and the time to it. A wire to the other side of an obstacle has no stage.
  struct Hop {
    size_t to = 0;
    double ps = none;
  };
  const auto hop = [&](size_t t, int right, int up) {
    const double free = step * cost.repeated_ps_um[up != 0];
    size_t c = t % cols, r = t / cols;
    for (double crossed = 0;; ++crossed) {
      c += size_t(right);
      r += size_t(up);
      if (c >= cols || r >= rows) {
        return Hop{};
      }
      if (const size_t to = r * cols + c; site[to].first != none) {
        return Hop{to, crossed ? free + std::max(crossed * free, cost.bare_ps(site[t], site[to])) : free};
      }
    }
  };
  // Prim-Dijkstra: the ways grow from the source, and every place of the tree is a new start at its share.
  const size_t home = tile(source);
  std::vector<double> key(tiles, none), way(tiles, 0), last(tiles, 0);  // last: the time from the place above
  std::vector<size_t> up(tiles, tiles), tree{home};
  std::vector<bool> wanted(tiles), in_tree(tiles);
  size_t pending = 0;
  for (const auto& end : ends) {
    const size_t t = tile(end);
    pending += !wanted[t];
    wanted[t] = true;
  }
  using Item = std::pair<double, size_t>;
  std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
  key[home] = 0;
  up[home] = home;
  in_tree[home] = true;
  open.emplace(0, home);
  std::vector<size_t> path;
  while (pending && !open.empty()) {
    const auto [least, t] = open.top();
    open.pop();
    if (least > key[t]) {
      continue;
    }
    if (wanted[t]) {
      wanted[t] = false;
      --pending;
      path.clear();
      for (size_t p = t; !in_tree[p]; p = up[p]) {
        path.push_back(p);
      }
      for (const size_t p : std::views::reverse(path)) {
        way[p] = way[up[p]] + last[p];
        in_tree[p] = true;
        tree.push_back(p);
        if (const double again = cost.share * way[p]; again < key[p]) {
          key[p] = again;
          open.emplace(again, p);
        }
      }
      if (least > key[t]) {
        continue;
      }
    }
    for (const auto& [right, above] : {
             std::pair{ 1,  0},
             std::pair{-1,  0},
             std::pair{ 0,  1},
             std::pair{ 0, -1}
    }) {
      const auto [to, ps] = hop(t, right, above);
      if (ps < none && !in_tree[to] && key[t] + ps < key[to] - 1e-9) {
        key[to] = key[t] + ps;
        last[to] = ps;
        up[to] = t;
        open.emplace(key[to], to);
      }
    }
  }
  if (pending) {
    return {};
  }
  // Paths were appended from their existing parent out to the new leaf. Reversing that order
  // visits every child before its parent even when a wire adds no delay.
  std::ranges::reverse(tree);
  std::vector<size_t> index(tiles, 0);
  std::vector<Clock_place> places;
  for (const size_t t : tree) {
    index[t] = places.size();
    places.push_back({site[t].first, site[t].second});
  }
  for (const size_t t : tree) {
    places[index[t]].up = index[up[t]];
  }
  for (size_t i = 0; i < ends.size(); ++i) {
    places[index[tile(ends[i])]].leaves.push_back(i);
  }
  return places;
}
}  // namespace livehd::pcrs
