// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <vector>

namespace livehd::ware {
struct Site {
  int index;
  uint64_t slot;
  double x, y, width, height;
};

// Pack cells sharing a bit slot consecutively. Align the other bits across
// words using the widest slot in each column. The current cell locations pick
// both the center and the reflection of each axis for this occurrence.
inline void arrange(std::vector<Site>& sites, double xl, double yl, double xh, double yh) {
  if (sites.size() < 2) {
    return;
  }
  std::stable_sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) { return a.slot < b.slot; });
  std::map<uint32_t, double> xs, ys;
  double x = 0, y = 0, offset = 0;
  uint64_t last = sites.front().slot;
  for (auto& s : sites) {
    x += s.x + s.width / 2;
    y += s.y + s.height / 2;
    if (s.slot != last) {
      offset = 0;
    }
    last = s.slot;
    offset += s.width;
    auto& w = xs[uint32_t(s.slot)];
    auto& h = ys[s.slot >> 32];
    w = std::max(w, offset);
    h = std::max(h, s.height);
  }
  x /= sites.size();
  y /= sites.size();
  auto origins = [](auto& sizes) {
    double total = 0;
    for (auto& [key, size] : sizes) {
      const auto delta = size;
      size = total;
      total += delta;
    }
    return total;
  };
  const auto width = origins(xs), height = origins(ys);
  double dx = 0, dy = 0;
  offset = 0;
  for (auto& s : sites) {
    if (s.slot != last) {
      offset = 0;
    }
    last = s.slot;
    const auto ox = xs[uint32_t(s.slot)] + offset, oy = ys[s.slot >> 32];
    dx += (s.x + s.width / 2 - x) * (ox + s.width / 2 - width / 2);
    dy += (s.y + s.height / 2 - y) * (oy + s.height / 2 - height / 2);
    s.x = ox;
    s.y = oy;
    offset += s.width;
  }
  // A wide row may not fit in the core. Compress the *starting* pitch
  // uniformly instead of clamping a tail of bits to the same edge.
  const double sx = std::min(1., (xh - xl) / width), sy = std::min(1., (yh - yl) / height);
  x = xl + std::clamp(x - xl - width * sx / 2, 0., std::max(0., xh - xl - width * sx));
  y = yl + std::clamp(y - yl - height * sy / 2, 0., std::max(0., yh - yl - height * sy));
  for (auto& s : sites) {
    s.x = x + sx * (dx < 0 ? width - s.x - s.width : s.x);
    s.y = y + sy * (dy < 0 ? height - s.y - s.height : s.y);
  }
}
}  // namespace livehd::ware
