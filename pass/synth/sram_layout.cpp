// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sram_layout.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <stdexcept>

#include "inou/lefdef/routing_rules.hpp"
#include "sram_macro.hpp"

namespace livehd::synth {
namespace {
constexpr int64_t max_dbu = std::numeric_limits<int32_t>::max();

int64_t snap(int64_t value, int64_t increment) {
  const auto result = ((value + increment - 1) / increment) * increment;
  if (result > max_dbu) {
    throw std::invalid_argument("SRAM exceeds the LEF coordinate range");
  }
  return result;
}

// A pair of opposite edges has a common layer, phase and terminal shape.
struct Edge {
  std::string layer;
  bool vertical;  // vertical metal reaches the north/south edges
  int64_t pitch, width, depth, step, reach;
  size_t count;

  physical::Rect terminal(double low, double extent, bool high) const {
    const double start = high ? extent - depth : 0;
    return vertical ? physical::Rect{low, start, low + width, start + depth} : physical::Rect{start, low, start + depth, low + width};
  }

  int64_t minimum_length() const {
    if (!count) {
      return 0;
    }
    const auto intervals = (count - 1) / 2;
    if (intervals > static_cast<size_t>((max_dbu - width) / step)) {
      throw std::invalid_argument("SRAM pin capacity exceeds the coordinate range on " + layer);
    }
    return width + static_cast<int64_t>(intervals) * step;
  }
};

bool separated(const Sram_tech& tech, const std::string& layer, const physical::Rect& a, const physical::Rect& b) {
  return tech.metal ? tech.metal->spacing({layer, a}, {layer, b}).legal : a.farther_than(b, 0);
}

Edge make_edge(const Sram_tech& tech, bool vertical, size_t count) {
  const auto& layer = vertical ? tech.tb_layer : tech.lr_layer;
  const auto distance = [&](double um) {
    const auto db = physical::rounded_dbu(um * tech.dbu, 1e-6);
    if (!db || *db <= 0 || *db % tech.grid) {
      throw std::invalid_argument(std::format("SRAM {} dimension {} is not a positive grid distance", layer, um));
    }
    return *db;
  };
  const auto pitch = distance(vertical ? tech.tb_pitch_um : tech.lr_pitch_um);
  const auto width = distance(vertical ? tech.tb_width_um : tech.lr_width_um);
  const auto depth = distance(vertical ? tech.tb_len_um : tech.lr_len_um);
  if (width % 2) {
    throw std::invalid_argument("SRAM terminal has a fractional DBU center on " + layer);
  }
  const auto reach = tech.metal ? tech.metal->clearance(layer) : std::optional<int64_t>(0);
  if (!reach) {
    throw std::invalid_argument("missing or unsupported SRAM spacing rules on " + layer);
  }
  Edge edge{layer, vertical, pitch, width, depth, pitch, *reach, count};
  // Probe the actual parallel rectangles, including width and run-length qualifications.
  const auto first = edge.terminal(0, 0, false);
  while (edge.step <= edge.width + edge.reach && !separated(tech, layer, first, edge.terminal(edge.step, 0, false))) {
    edge.step += pitch;
    if (edge.step > max_dbu - width) {
      throw std::invalid_argument("no legal SRAM terminal separation on " + layer);
    }
  }
  // A legal row of abutting access tracks can consume every route into
  // the block. Leave an escape track between neighboring terminals on
  // a physical grid. The storage area still sets the size of sparse banks.
  if (tech.metal) {
    edge.step = std::max(edge.step, 2 * pitch);
  }
  return edge;
}

std::vector<int64_t> sites_for(const Sram_tech& tech, const Sram_layout& plan, const Edge& edge) {
  const auto length = edge.vertical ? plan.width : plan.height;
  const auto extent = edge.vertical ? plan.height : plan.width;
  std::vector<int64_t> sites;
  if (edge.count == 0) {
    return sites;
  }
  // Supply rectangles are symmetric in the direction of the terminal depth.
  // Ignore rails beyond the maximum reach of any local rule before enumerating sites.
  std::vector<physical::Rect> near;
  if (edge.layer == tech.supply_layer) {
    for (const auto& rails : plan.supplies) {
      for (const auto& rail : rails) {
        if ((edge.vertical ? rail.yl : rail.xl) <= edge.depth + edge.reach) {
          near.push_back(rail);
        }
      }
    }
  }
  const auto lower = [&](const physical::Rect& r) { return edge.vertical ? r.xl : r.yl; };
  std::ranges::sort(near, {}, lower);
  auto rail = near.begin();
  for (int64_t low = 0; low <= length - edge.width; low += edge.pitch) {
    const auto pin = edge.terminal(low, extent, false);
    while (rail != near.end() && (edge.vertical ? rail->xh : rail->yh) + edge.reach < low) {
      ++rail;
    }
    auto other = rail;
    while (other != near.end() && lower(*other) <= low + edge.width + edge.reach && separated(tech, edge.layer, pin, *other)) {
      ++other;
    }
    if (other == near.end() || lower(*other) > low + edge.width + edge.reach) {
      sites.push_back(low);
    }
  }
  return sites;
}

// Return the number of additional terminals needed on the more crowded side.
size_t place_pair(const Sram_tech& tech, const Sram_layout& plan, const Edge& edge, std::vector<physical::Rect>& pins) {
  const auto length = edge.vertical ? plan.width : plan.height;
  const auto extent = edge.vertical ? plan.height : plan.width;
  const auto sites = sites_for(tech, plan, edge);
  for (size_t side = 0; side < 2; ++side) {
    const size_t n = edge.count / 2 + (side == 0 && edge.count % 2);
    const auto lows = distribute_sram_pins(sites, n, length, edge.width, edge.step);
    if (lows.size() != n) {
      // Earliest-fit gives the exact capacity for a common separation.
      size_t capacity = 0;
      int64_t next = 0;
      for (const auto low : sites) {
        if (low >= next) {
          ++capacity;
          next = low + edge.step;
        }
      }
      return n - capacity;
    }
    pins.resize(edge.count);
    for (size_t i = 0; i < n; ++i) {
      pins[2 * i + side] = edge.terminal(lows[i], extent, edge.vertical == (side == 0));
    }
  }
  return 0;
}
}  // namespace

std::vector<int64_t> distribute_sram_pins(std::span<const int64_t> sites, size_t count, int64_t length, int64_t width, int64_t separation) {
  if (!count || count > sites.size()) {
    return {};
  }
  // Work backwards first. The latest feasible slot at each rank reserves
  // enough room for every successor, even when there are holes in the lattice.
  std::vector<int64_t> result(count);
  auto end = sites.end();
  for (auto it = result.rbegin(); it != result.rend(); ++it) {
    if (end == sites.begin()) {
      return {};
    }
    *it = *--end;
    while (end != sites.begin() && *(end - 1) > *it - separation) {
      --end;
    }
  }
  // Compare doubled centers to (2i+1)*length/count without rounding.
  // DBU coordinates and the number of distinct sites fit in signed 32 bits.
  const auto n = static_cast<int64_t>(count);
  auto next = sites.begin();
  for (int64_t i = 0; i < n; ++i) {
    const auto target = (2 * i + 1) * length;
    const auto error = [&](int64_t low) { return std::abs(n * (2 * low + width) - target); };
    while (next + 1 != sites.end() && next[1] <= result[i] && error(next[1]) < error(*next)) {
      ++next;
    }
    result[i] = *next;
    while (next != sites.end() && *next < result[i] + separation) {
      ++next;
    }
  }
  return result;
}

Sram_layout plan_sram(const Sram_tech& t, double area_um2, size_t inputs, size_t outputs_and_clock) {
  if (t.grid <= 0 || t.dbu <= 0 || t.lr_layer == t.tb_layer || (t.supply_layer == (t.supply_vertical ? t.lr_layer : t.tb_layer))) {
    throw std::invalid_argument("incompatible SRAM grid or layer directions");
  }
  auto lr = make_edge(t, false, inputs);
  auto tb = make_edge(t, true, outputs_and_clock);
  const auto up = [&](double um) {
    const auto db = physical::rounded_dbu(physical::rule_dbu(um, t.dbu), 0);
    if (!db || *db <= 0) {
      throw std::invalid_argument("invalid SRAM geometry");
    }
    return snap(*db, t.grid);
  };
  const auto dx = up(t.snap_w_um), dy = up(t.snap_h_um);
  const auto inset = up(t.supply_inset_um), half_pitch = up(t.supply_pitch_um / 2), rail_width = up(t.supply_width_um);
  if (rail_width >= 2 * half_pitch) {
    throw std::invalid_argument("overlapping SRAM supply rails");
  }
  const auto h = std::sqrt(area_um2 * t.aspect);
  const auto w = area_um2 / h;
  // When both pairs of faces exhaust the array's tracks, escaping one
  // bus competes with turns from the orthogonal bus. Keep one free lane
  // on each side of the terminal instead of sharing the same gap.
  if (t.metal && lr.minimum_length() > up(std::max(h, t.min_dim_um)) && tb.minimum_length() > up(std::max(w, t.min_dim_um))) {
    lr.step = std::max(lr.step, 3 * lr.pitch);
    tb.step = std::max(tb.step, 3 * tb.pitch);
  }
  // Opposite banks cannot touch. Keep at least one supply rectangle per net.
  const auto min_span = 3 * half_pitch + rail_width + t.grid;
  const auto min_depth = 2 * inset + t.grid;
  Sram_layout plan;
  plan.width
      = snap(std::max({up(std::max(w, t.min_dim_um)), tb.minimum_length(), 2 * lr.depth + lr.reach + t.grid, t.supply_vertical ? min_span : min_depth}), dx);
  plan.height
      = snap(std::max({up(std::max(h, t.min_dim_um)), lr.minimum_length(), 2 * tb.depth + tb.reach + t.grid, t.supply_vertical ? min_depth : min_span}), dy);
  // Rebuild the supplies when a blocked edge requires growth. Bound retries
  // because a periodic supply pattern may exclude every available site.
  for (int attempt = 0;; ++attempt) {
    const double span = t.supply_vertical ? plan.width : plan.height;
    const double extent = t.supply_vertical ? plan.height : plan.width;
    for (size_t net = 0; net < 2; ++net) {
      auto& rails = plan.supplies[net];
      rails.clear();
      for (int64_t p = net == 0 ? half_pitch : 3 * half_pitch; p + rail_width < span; p += 4 * half_pitch) {
        const double lo = p, hi = p + rail_width, start = inset;
        rails.push_back(t.supply_vertical ? physical::Rect{lo, start, hi, extent - inset} : physical::Rect{start, lo, extent - inset, hi});
      }
    }
    const auto missing_x = place_pair(t, plan, tb, plan.tb);
    const auto missing_y = place_pair(t, plan, lr, plan.lr);
    if (!missing_x && !missing_y) {
      return plan;
    }
    constexpr int max_growth_attempts = 8;
    if (attempt == max_growth_attempts) {
      const auto& edge = missing_x ? tb : lr;
      const auto need = (edge.count + 1) / 2;
      throw std::invalid_argument(std::format("SRAM growth limit at {} by {} DBU: {} edge on {} needs {} pins, capacity {} at pitch {} DBU", plan.width,
                                              plan.height, missing_x ? "north" : "west", edge.layer, need, need - (missing_x ? missing_x : missing_y),
                                              edge.pitch));
    }
    plan.width = snap(plan.width + static_cast<int64_t>(missing_x) * tb.step, dx);
    plan.height = snap(plan.height + static_cast<int64_t>(missing_y) * lr.step, dy);
  }
}
}  // namespace livehd::synth
