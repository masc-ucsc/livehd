// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <cmath>

#include "legroute_internal.hpp"

namespace livehd::placement {
namespace lr {
Legroute_congestion route_congestion(const Design& d, const Grid& g, const Global_routes& routes,
                                     const std::vector<Global_net>& nets, const std::vector<int>& cap_h,
                                     const std::vector<int>& cap_v) {
  Legroute_congestion out;
  out.bounds          = {double(g.x0), double(g.y0), double(g.left(g.cols)), double(g.bottom(g.rows))};
  out.cols            = g.cols;
  out.rows            = g.rows;
  out.admission_share = d.opt.capacity_share;
  out.signals         = nets.size();
  out.unrouted        = routes.unrouted;
  out.search_limited  = routes.search_limited;
  for (auto* values :
       {&out.horizontal, &out.vertical, &out.pin_utilization, &out.unresolved_horizontal, &out.unresolved_vertical}) {
    values->assign(g.size(), 0);
  }
  out.demand_h.assign(g.size(), 0);
  out.demand_v.assign(g.size(), 0);
  out.limit_h.assign(g.size(), 0);
  out.limit_v.assign(g.size(), 0);
  const auto index = [&](int t) { return size_t(g.col(t)) * g.rows + g.row(t); };
  const auto ratio = [](double used, int capacity) {
    // No capacity is not one free track: preserve a finite, strictly failing
    // utilization for optimization while the exact zero remains in limit_*.
    return capacity > 0 ? used / capacity : used > 0 ? 1 + used : 0;
  };
  for (int t = 0; size_t(t) < g.size(); ++t) {
    const auto k = index(t);
    if (g.col(t) + 1 < g.cols) {
      out.limit_h[k] = int(std::floor(out.admission_share * std::min(cap_h[t], cap_h[t + 1])));
    }
    if (g.row(t) + 1 < g.rows) {
      out.limit_v[k] = int(std::floor(out.admission_share * std::min(cap_v[t], cap_v[t + g.cols])));
    }
  }
  // a layered route (2.1): the limits are the layers' sums and the demand counts every layer's excess (a layer over its
  // limit is over although its direction's sum has room)
  const bool layered = routes.layered && routes.layered_demand_h.size() == g.size() && routes.layered_limit_h.size() == g.size();
  if (layered) {
    if (routes.layer_tile_ratio.size() == g.size()) {
      out.layer_ratio.assign(g.size(), 0);
      for (int t = 0; size_t(t) < g.size(); ++t) {
        out.layer_ratio[index(t)] = routes.layer_tile_ratio[size_t(t)];
      }
    }
    for (int t = 0; size_t(t) < g.size(); ++t) {
      const auto k   = index(t);
      out.limit_h[k] = routes.layered_limit_h[size_t(t)];
      out.limit_v[k] = routes.layered_limit_v[size_t(t)];
      out.demand_h[k] = size_t(routes.layered_demand_h[size_t(t)]);
      out.demand_v[k] = size_t(routes.layered_demand_v[size_t(t)]);
    }
  }
  for (size_t n = 0; n < nets.size(); ++n) {
    const auto& request = nets[n];
    const auto& tree    = routes.trees.at(n);
    for (const auto& [a, b] : tree.edges) {
      if (!layered) {
        ++(g.row(a) == g.row(b) ? out.demand_h : out.demand_v)[index(std::min(a, b))];
      }
    }
    // Pin/via access is not modeled by this aggregate H/V route. Its separate
    // pin_utilization channel is explicitly zero; final routing checks access.
    if (tree.routed) {
      continue;
    }
    // Failed and search-limited requests must not look like zero congestion.
    // Distribute one bounding-box path's directional demand over its tiles.
    int xl = g.cols, xh = -1, yl = g.rows, yh = -1;
    for (int t : request.endpoints) {
      xl = std::min(xl, g.col(t));
      xh = std::max(xh, g.col(t));
      yl = std::min(yl, g.row(t));
      yh = std::max(yh, g.row(t));
    }
    const double area = double(xh - xl + 1) * (yh - yl + 1);
    for (int x = xl; x <= xh; ++x) {
      for (int y = yl; y <= yh; ++y) {
        const int  t                  = g.tile(x, y);
        const auto k                  = index(t);
        out.unresolved_horizontal[k] += ratio(std::max(1, xh - xl) / area, int(std::floor(out.admission_share * cap_h[t])));
        out.unresolved_vertical[k]   += ratio(std::max(1, yh - yl) / area, int(std::floor(out.admission_share * cap_v[t])));
      }
    }
  }
  for (int t = 0; size_t(t) < g.size(); ++t) {
    const auto k   = index(t);
    const auto add = [&](bool h, int q) {
      auto&        values = h ? out.horizontal : out.vertical;
      const double value  = ratio((h ? out.demand_h : out.demand_v)[k], (h ? out.limit_h : out.limit_v)[k]);
      values[k]           = std::max(values[k], value);
      values[index(q)]    = std::max(values[index(q)], value);
    };
    if (g.col(t) + 1 < g.cols) {
      add(true, t + 1);
    }
    if (g.row(t) + 1 < g.rows) {
      add(false, t + g.cols);
    }
  }
  return out;
}
}  // namespace lr

Legroute_shortage legroute_shortage(const Legroute_plan_report& plan, const Legroute_cut_check* cut, double short_demand,
                                    double short_edges, int64_t dbu) {
  Legroute_shortage out;
  const double      edges = double(std::max(1, plan.cols)) * double(std::max(1, plan.rows));
  out.edges_h             = double(plan.overflow_edges_h) / edges;
  out.edges_v             = double(plan.overflow_edges_v) / edges;
  out.demand_h            = cut ? cut->demand_ratio_h : 1.0;
  out.demand_v            = cut ? cut->demand_ratio_v : 1.0;
  out.short_h             = out.edges_h >= short_edges && out.demand_h >= short_demand;
  out.short_v             = out.edges_v >= short_edges && out.demand_v >= short_demand;
  out.short_nets          = plan.unrouted * 10 > plan.signals;
  out.plan_short          = (out.short_h && out.short_v) || out.short_nets;
  const double d          = double(std::max<int64_t>(1, dbu));
  out.grid_um2      = double(plan.cols) * double(plan.tile_width_dbu) * double(plan.rows) * double(plan.tile_height_dbu) / (d * d);
  const double grow = cut ? std::max({1.0, out.demand_h / short_demand, out.demand_v / short_demand, cut->cut_ratio}) : 1.0;
  out.fit_um2       = out.plan_short ? out.grid_um2 * grow * grow : out.grid_um2;
  return out;
}

Legroute_cut_check legroute_cut_check(const Legroute_congestion& map, const std::vector<std::array<int, 4>>& net_boxes) {
  Legroute_cut_check out;
  const int          cols = map.cols, rows = map.rows;
  const size_t       n = size_t(std::max(0, cols)) * size_t(std::max(0, rows));
  if (cols <= 0 || rows <= 0 || map.demand_h.size() != n || map.demand_v.size() != n || map.limit_h.size() != n
      || map.limit_v.size() != n) {
    return out;  // not an original-grid map: no edge demand to check
  }
  double demand_h = 0, demand_v = 0, cap_h = 0, cap_v = 0;
  for (size_t k = 0; k < n; ++k) {
    demand_h += double(map.demand_h[k]);
    demand_v += double(map.demand_v[k]);
    cap_h    += double(std::max(0, map.limit_h[k]));
    cap_v    += double(std::max(0, map.limit_v[k]));
  }
  out.demand_ratio_h = cap_h > 0 ? demand_h / cap_h : 0;
  out.demand_ratio_v = cap_v > 0 ? demand_v / cap_v : 0;
  // nets crossing each boundary: a difference array over the box spans
  std::vector<long> cross_col(size_t(cols) + 1, 0), cross_row(size_t(rows) + 1, 0);
  double            span_h = 0, span_v = 0;
  for (const auto& b : net_boxes) {
    const int xl = std::clamp(b[0], 0, cols - 1), xh = std::clamp(b[2], 0, cols - 1);
    const int yl = std::clamp(b[1], 0, rows - 1), yh = std::clamp(b[3], 0, rows - 1);
    if (xh > xl) {
      span_h += xh - xl;
      ++cross_col[size_t(xl)];
      --cross_col[size_t(xh)];
    }
    if (yh > yl) {
      span_v += yh - yl;
      ++cross_row[size_t(yl)];
      --cross_row[size_t(yh)];
    }
  }
  out.span_ratio_h    = cap_h > 0 ? span_h / cap_h : 0;
  out.span_ratio_v    = cap_v > 0 ? span_v / cap_v : 0;
  const auto consider = [&](bool vertical, int index, long nets, long tracks) {
    if (nets <= 0) {
      return;
    }
    const double ratio = double(nets) / double(std::max(1L, tracks));
    if (ratio > out.cut_ratio) {
      out.cut_ratio    = ratio;
      out.cut_vertical = vertical;
      out.cut_index    = index;
      out.cut_nets     = size_t(nets);
      out.cut_tracks   = size_t(std::max(0L, tracks));
    }
  };
  long nets = 0;
  for (int c = 0; c + 1 < cols; ++c) {  // the boundary between column c and c + 1: edge (c, y) -> (c + 1, y)
    nets        += cross_col[size_t(c)];
    long tracks  = 0;
    for (int y = 0; y < rows; ++y) {
      tracks += std::max(0, map.limit_h[size_t(c) * size_t(rows) + size_t(y)]);
    }
    consider(true, c, nets, tracks);
  }
  nets = 0;
  for (int r = 0; r + 1 < rows; ++r) {  // the boundary between row r and r + 1: edge (x, r) -> (x, r + 1)
    nets        += cross_row[size_t(r)];
    long tracks  = 0;
    for (int x = 0; x < cols; ++x) {
      tracks += std::max(0, map.limit_v[size_t(x) * size_t(rows) + size_t(r)]);
    }
    consider(false, r, nets, tracks);
  }
  size_t hot = 0;
  for (size_t k = 0; k < n; ++k) {
    const double use  = std::max({k < map.horizontal.size() ? map.horizontal[k] : 0.0,
                                 k < map.vertical.size() ? map.vertical[k] : 0.0,
                                 k < map.hard_pin_use.size() ? map.hard_pin_use[k] : 0.0});
    hot              += use >= 1;
  }
  out.hot_share = double(hot) / double(n);
  return out;
}

Legroute_congestion resample_legroute_congestion(const Legroute_congestion& source, const physical::Rect& bounds, int cols,
                                                 int rows) {
  const auto valid_bounds = [](const physical::Rect& r) {
    return std::isfinite(r.xl) && std::isfinite(r.yl) && std::isfinite(r.xh) && std::isfinite(r.yh) && r.xh > r.xl && r.yh > r.yl;
  };
  if (cols <= 0 || rows <= 0 || source.cols <= 0 || source.rows <= 0 || !valid_bounds(bounds) || !valid_bounds(source.bounds)) {
    throw std::invalid_argument("invalid coarse congestion resampling grid");
  }
  Legroute_congestion out;
  out.bounds          = bounds;
  out.cols            = cols;
  out.rows            = rows;
  out.admission_share = source.admission_share;
  out.signals         = source.signals;
  out.unrouted        = source.unrouted;
  out.search_limited  = source.search_limited;
  const double sx     = (source.bounds.xh - source.bounds.xl) / source.cols;
  const double sy     = (source.bounds.yh - source.bounds.yl) / source.rows;
  const double dx = (bounds.xh - bounds.xl) / cols, dy = (bounds.yh - bounds.yl) / rows;
  for (double step : {sx, sy, dx, dy}) {
    if (!std::isfinite(step) || step <= 0) {
      throw std::invalid_argument("invalid coarse congestion cell dimensions");
    }
  }
  const auto sample = [&](const auto& input, auto& output, bool peak, std::vector<double>* means = nullptr) {
    if (input.size() != size_t(source.cols) * source.rows
        || std::ranges::any_of(input, [](double v) { return !std::isfinite(v) || v < 0; })) {
      throw std::invalid_argument("invalid coarse congestion map");
    }
    output.assign(size_t(cols) * rows, 0);
    if (means) {
      means->assign(output.size(), 0);
    }
    for (int x = 0; x < cols; ++x) {
      const double xl = bounds.xl + x * dx, xh = xl + dx;
      const int    first_x = int(std::clamp(std::floor((xl - source.bounds.xl) / sx), 0., double(source.cols)));
      const int    last_x  = int(std::clamp(std::ceil((xh - source.bounds.xl) / sx), 0., double(source.cols)));
      for (int y = 0; y < rows; ++y) {
        const double yl = bounds.yl + y * dy, yh = yl + dy;
        const int    first_y = int(std::clamp(std::floor((yl - source.bounds.yl) / sy), 0., double(source.rows)));
        const int    last_y  = int(std::clamp(std::ceil((yh - source.bounds.yl) / sy), 0., double(source.rows)));
        double       sum = 0, maximum = 0;
        for (int xx = first_x; xx < last_x; ++xx) {
          const double overlap_x
              = std::max(0., std::min(xh, source.bounds.xl + (xx + 1) * sx) - std::max(xl, source.bounds.xl + xx * sx));
          for (int yy = first_y; yy < last_y; ++yy) {
            const double overlap_y
                = std::max(0., std::min(yh, source.bounds.yl + (yy + 1) * sy) - std::max(yl, source.bounds.yl + yy * sy));
            const double value  = input[size_t(xx) * source.rows + yy];
            sum                += overlap_x * overlap_y * value;
            if (overlap_x > 0 && overlap_y > 0) {
              maximum = std::max(maximum, value);
            }
          }
        }
        output[size_t(x) * rows + y] = peak ? maximum : sum / (dx * dy);
        if (means) {
          (*means)[size_t(x) * rows + y] = sum / (dx * dy);
        }
      }
    }
  };
  sample(source.horizontal, out.horizontal, true, &out.mean_horizontal);
  sample(source.vertical, out.vertical, true, &out.mean_vertical);
  sample(source.pin_utilization, out.pin_utilization, false);
  sample(source.unresolved_horizontal, out.unresolved_horizontal, false);
  sample(source.unresolved_vertical, out.unresolved_vertical, false);
  return out;
}
}  // namespace livehd::placement
