// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "row_occupancy.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <string>
#include <tuple>

namespace livehd::placement {
namespace {
namespace ph = physical;
bool fixed(const Ann_place& p) { return p.status == ph::Status::FIXED || p.status == ph::Status::LOCKED; }
}  // namespace

std::vector<Row_gaps> unoccupied_rows(const physical::Technology& tech, const physical::Floorplan& fp, unsigned padding_sites, int64_t halo_x, int64_t halo_y) {
  if (fp.rows.empty()) {
    return {};
  }
  auto rows = row_gaps(tech, fp, "PCRS clock placement");
  for (const auto& c : fp.components) {
    if (c.place.status == physical::Status::UNPLACED) {
      return {};
    }
    const auto& m = tech.macros.at(c.macro);
    if (!m.klass.starts_with("CORE") && !tech.overlap_layers.empty()) {
      for (const auto& piece : obstacle_rects(tech, c, halo_x, halo_y)) {
        reserve_gaps(rows, piece);
      }
      continue;
    }
    auto rect = physical::placed_rect(m, c.place, fp.dbu, {-m.origin_x, -m.origin_y, m.width - m.origin_x, m.height - m.origin_y});
    if (m.klass.starts_with("CORE")) {
      if (padding_sites && !fixed_physical_cell(c, m)) {
        const auto pad = std::llround(tech.sites.at(m.site).width * fp.dbu) * padding_sites;
        rect.xl -= pad;
        rect.xh += pad;
      }
    } else if (physical::placement_mask(c, tech) == physical::Placement_mask::none) {
      rect.xl -= halo_x;
      rect.xh += halo_x;
      rect.yl -= halo_y;
      rect.yh += halo_y;
    }
    reserve_gaps(rows, rect);
  }
  // DEF placement blockages are already in die coordinates. Reserving their
  // union directly also permits a clock handoff carrying snapshot routing NDRs.
  for (const auto& blockage : fp.blockages) {
    if (!blockage.soft) {
      for (const auto& rect : blockage.rectangles) {
        reserve_gaps(rows, rect);
      }
    }
  }
  return rows;
}

std::optional<Ann_place> closest_free_site(const physical::Floorplan& fp, const std::vector<Row_gaps>& rows, const physical::Macro& master, double cx,
                                           double cy, unsigned padding_sites) {
  const auto width = std::llround(master.width * fp.dbu), height = std::llround(master.height * fp.dbu);
  if (width <= 0 || height <= 0 || !std::isfinite(cx) || !std::isfinite(cy)) {
    return {};
  }
  Ann_place pose;
  double best = std::numeric_limits<double>::infinity();
  size_t best_row = rows.size();
  auto above = std::ranges::lower_bound(rows, cy, {}, &Row_gaps::y);
  auto below = above;
  while (above != rows.end() || below != rows.begin()) {
    const double up = above == rows.end() ? std::numeric_limits<double>::infinity() : std::abs(above->y - cy);
    const double down = below == rows.begin() ? std::numeric_limits<double>::infinity() : std::abs(std::prev(below)->y - cy);
    if (std::min(up, down) > best) {
      break;
    }
    const auto it = down < up ? --below : above++;
    const auto& row = *it;
    const auto& source = fp.rows[row.source];
    if (source.site != master.site || !physical::orientation_allowed(master, source.orientation) || row.height != height) {
      continue;
    }
    const auto sites = (width + row.step - 1) / row.step;
    const int64_t aim = std::llround((cx - row.x) / row.step);
    const auto consider = [&](const auto& gap) {
      const int64_t lo = gap.first + padding_sites, hi = gap.second - padding_sites;
      if (hi - lo < sites) {
        return false;
      }
      const auto site = std::clamp<int64_t>(aim, lo, hi - sites);
      const auto x = row.x + site * row.step;
      const auto distance = std::abs(x - cx) + std::abs(row.y - cy);
      const auto index = size_t(it - rows.begin());
      if (distance < best || (distance == best && (index < best_row || (index == best_row && x < pose.x)))) {
        best = distance;
        best_row = index;
        pose = Ann_place(x, row.y, width, height);
        pose.orientation = source.orientation;
        pose.status = physical::Status::PLACED;
      }
      return true;
    };
    // On either side of the requested padded origin the first gap wide enough is closest.
    const auto split = row.free.upper_bound(aim - padding_sites);
    for (auto left = split; left != row.free.begin();) {
      if (consider(*--left)) {
        break;
      }
    }
    for (auto right = split; right != row.free.end(); ++right) {
      if (consider(*right)) {
        break;
      }
    }
  }
  if (!std::isfinite(best)) {
    return {};
  }
  return pose;
}

void subtract_gaps(std::map<int64_t, int64_t>& gaps, int64_t lo, int64_t hi) {
  auto it = gaps.upper_bound(lo);
  if (it != gaps.begin()) {
    --it;
  }
  while (it != gaps.end() && it->first < hi) {
    const auto [a, b] = *it;
    if (b <= lo) {
      ++it;
      continue;
    }
    it = gaps.erase(it);
    if (a < lo) {
      gaps.emplace(a, lo);
    }
    if (b > hi) {
      gaps.emplace(hi, b);
      break;
    }
  }
}

std::vector<Row_gaps> row_gaps(const ph::Technology& tech, const ph::Floorplan& fp, std::string_view owner) {
  const auto fail = [&](const char* what) { throw std::invalid_argument(std::string(owner) + what); };
  std::vector<Row_gaps> rows;
  for (size_t i = 0; i < fp.rows.size(); ++i) {
    const auto& r = fp.rows[i];
    const auto site = tech.sites.find(r.site);
    if (site == tech.sites.end() || r.count <= 0 || r.step <= 0) {
      fail(" requires valid row sites");
    }
    const auto h = std::llround(site->second.height * fp.dbu);
    if (h <= 0 || std::abs(site->second.width * fp.dbu - r.step) > 1e-6) {
      fail(" requires contiguous row sites");
    }
    // Ignore sites outside the die, rounding inward to complete sites.
    const int64_t lo = std::max<int64_t>(0, std::ceil((fp.die.xl - r.x) / r.step));
    const int64_t hi = std::min<int64_t>(r.count, std::floor((fp.die.xh - r.x) / r.step));
    if (hi <= lo || r.y < fp.die.yl || r.y + h > fp.die.yh) {
      continue;
    }
    rows.push_back({i, r.x, r.y, r.step, h, r.count, {{lo, hi}}});
  }
  if (rows.empty()) {
    fail(" has no usable rows");
  }
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return std::tie(a.y, a.x) < std::tie(b.y, b.x); });
  for (size_t i = 0; i < rows.size(); ++i) {
    const auto& a = rows[i];
    rows[i].prefix_top = i ? std::max(*rows[i - 1].prefix_top, a.y + a.height) : a.y + a.height;
    for (size_t j = i + 1; j < rows.size() && rows[j].y < a.y + a.height; ++j) {
      const auto& b = rows[j];
      if (std::max(a.x, b.x) < std::min(a.x + a.count * a.step, b.x + b.count * b.step)) {
        fail(" does not accept overlapping row definitions");
      }
    }
  }
  return rows;
}

ph::Rect gaps_extent(const std::vector<Row_gaps>& rows) {
  ph::Rect bounds{INFINITY, INFINITY, -INFINITY, -INFINITY};
  for (const auto& r : rows) {
    for (const auto& [lo, hi] : r.free) {
      bounds = bounds.hull(gap_rect(r, lo, hi));
    }
  }
  return bounds;
}

std::vector<size_t> project_chunk_wishes(const ph::Technology& tech, ph::Floorplan& fp, size_t first_new) {
  std::vector<size_t> moved;
  if (first_new >= fp.components.size()) {
    return moved;
  }
  auto rows = row_gaps(tech, fp, "chunk buffer placement");
  const auto bounds = gaps_extent(rows);
  std::vector<ph::Rect> excluded;
  for (const auto& blockage : fp.blockages) {
    if (!blockage.soft) {
      for (const auto& rect : blockage.rectangles) {
        reserve_gaps(rows, rect);
        excluded.push_back(rect);
      }
    }
  }
  // A branch can be centred on a cut pin or the last partial routing
  // tile. Keep continuous positions inside the worker. Other movable
  // cells do not reserve sites until legalization.
  for (size_t i = first_new; i < fp.components.size(); ++i) {
    auto& c = fp.components[i];
    const auto& m = tech.macros.at(c.macro);
    if (fixed(c.place) || !m.klass.starts_with("CORE") || std::llround(tech.sites.at(m.site).height * fp.dbu) != std::llround(m.height * fp.dbu)) {
      continue;  // The multirow anchor packer handles tall cells.
    }
    const ph::Rect body{double(c.place.x), double(c.place.y), double(c.place.x + std::llround(m.width * fp.dbu)),
                        double(c.place.y + std::llround(m.height * fp.dbu))};
    if (body.intersection(bounds) == body && std::ranges::none_of(excluded, [&](const auto& r) { return !body.intersection(r).empty(); })) {
      continue;
    }
    const auto pose = closest_free_site(fp, rows, m, c.place.x, c.place.y);
    if (!pose) {
      throw std::invalid_argument("no row inside the chunk fits " + c.name.str());
    }
    c.place = *pose;
    moved.push_back(i);
  }
  return moved;
}

void reserve_gaps(std::vector<Row_gaps>& rows, const ph::Rect& b) {
  auto begin = rows.begin();
  if (!rows.empty() && rows.back().prefix_top) {
    begin = std::ranges::upper_bound(rows, b.yl, {}, [](const Row_gaps& row) { return *row.prefix_top; });
  }
  for (auto it = begin; it != rows.end(); ++it) {
    auto& row = *it;
    if (row.y >= b.yh) {
      break;
    }
    if (row.y + row.height <= b.yl) {
      continue;
    }
    const auto lo = std::clamp<int64_t>(std::floor((b.xl - row.x) / row.step), 0, row.count);
    const auto hi = std::clamp<int64_t>(std::ceil((b.xh - row.x) / row.step), 0, row.count);
    if (hi > lo) {
      subtract_gaps(row.free, lo, hi);
    }
  }
}

bool fixed_physical_cell(const ph::Component& c, const ph::Macro& m) { return fixed(c.place) && (m.klass == "CORE WELLTAP" || m.klass == "CORE SPACER"); }

Frame_role frame_role(const ph::Technology& tech, const ph::Component& c) {
  if (ph::placement_mask(c, tech) == ph::Placement_mask::soft) {
    return Frame_role::ignored;
  }
  const auto& m = tech.macros.at(c.macro);
  if (ph::soft_block(m)) {
    return Frame_role::ignored;  // a soft block keeps its GP pose: neither legalized nor an obstacle
  }
  if (!m.klass.starts_with("CORE") || fixed_physical_cell(c, m)) {
    return Frame_role::obstacle;
  }
  return fixed(c.place) ? Frame_role::fixed_logic : Frame_role::movable;
}

ph::Rect obstacle_rect(const ph::Technology& tech, const ph::Component& c, int64_t halo_x_dbu, int64_t halo_y_dbu) {
  const auto& m = tech.macros.at(c.macro);
  // A frame read from a DEF has no dimensions.
  auto b = c.place.width && c.place.height ? Capacity_bins::footprint(c.place)
                                           : ph::placed_rect(m, c.place, tech.dbu, {-m.origin_x, -m.origin_y, m.width - m.origin_x, m.height - m.origin_y});
  if (!m.klass.starts_with("CORE") && ph::placement_mask(c, tech) == ph::Placement_mask::none) {
    b.xl -= halo_x_dbu;
    b.xh += halo_x_dbu;
    b.yl -= halo_y_dbu;
    b.yh += halo_y_dbu;
  }
  return b;
}

std::vector<ph::Rect> obstacle_rects(const ph::Technology& tech, const ph::Component& c, int64_t x, int64_t y) {
  if (tech.overlap_layers.empty()) {
    return {obstacle_rect(tech, c, x, y)};
  }
  auto pieces = ph::placement_outline(tech, c, tech.dbu);
  if (!tech.macros.at(c.macro).klass.starts_with("CORE") && ph::placement_mask(c, tech) == ph::Placement_mask::none) {
    for (auto& r : pieces) {
      r = {r.xl - x, r.yl - y, r.xh + x, r.yh + y};
    }
  }
  return pieces;
}

double covered_area(const std::vector<ph::Placement_blockage>& blockages, const std::vector<ph::Rect>& rects, const ph::Rect& core) {
  ph::Floorplan frame;
  for (const auto& b : blockages) {
    frame.blockages.push_back({b.soft, {}, b.rectangles});
  }
  if (!rects.empty()) {
    frame.blockages.push_back({false, {}, rects});
  }
  double area = 0;
  for (const auto& [rect, _] : ph::placement_exclusions(frame, core)) {
    area += (rect.xh - rect.xl) * (rect.yh - rect.yl);
  }
  return area;
}

ph::Rect padded_rect(const ph::Technology& tech, const ph::Component& c, unsigned padding_sites) {
  const auto site = tech.sites.find(tech.macros.at(c.macro).site);
  if (site == tech.sites.end()) {
    throw std::invalid_argument("fixed CORE cell has no site");
  }
  auto b = Capacity_bins::footprint(c.place);
  const double pad = padding_sites * site->second.width * tech.dbu;
  b.xl -= pad;
  b.xh += pad;
  return b;
}

Row_occupancy row_occupancy(const ph::Technology& tech, const ph::Floorplan& fp, const Occupancy_controls& controls, std::string_view owner,
                            bool hard_exclusions, const std::function<void(size_t bin, size_t row, double area)>& on_capacity) {
  Row_occupancy occupancy;
  auto& rows = occupancy.rows;
  auto& grid = occupancy.grid;
  rows = row_gaps(tech, fp, owner);
  if (controls.refine_patterns) {
    for (auto& r : rows) {
      // Account for a child footprint on the common subgrid. The DEF keeps the parent repeat.
      const auto& pattern = tech.sites.at(fp.rows[r.source].site).row_pattern;
      if (!pattern.empty()) {
        int64_t step = r.step;
        for (const auto& part : pattern) {
          step = std::gcd(step, std::llround(tech.sites.at(part.first).width * fp.dbu));
        }
        const auto scale = r.step / step;
        std::map<int64_t, int64_t> gaps;
        for (const auto& [lo, hi] : r.free) {
          gaps.emplace(lo * scale, hi * scale);
        }
        r.free = std::move(gaps);
        r.count *= scale;
        r.step = step;
      }
    }
  }
  grid = Capacity_bins(gaps_extent(rows), controls.bins_x, controls.bins_y);
  occupancy.roles.reserve(fp.components.size());
  for (const auto& c : fp.components) {
    occupancy.roles.push_back(frame_role(tech, c));
    if (occupancy.roles.back() == Frame_role::obstacle) {
      const auto margin = gcell::margin_for(controls.macro_halos, c.name.view(), controls.macro_halo_x_dbu, controls.macro_halo_y_dbu);
      const bool halo = !tech.macros.at(c.macro).klass.starts_with("CORE") && ph::placement_mask(c, tech) == ph::Placement_mask::none;
      for (const auto& piece : obstacle_rects(tech, c, 0, 0)) {
        reserve_gaps(rows, halo ? margin.expand(piece) : piece);
      }
    }
  }
  // Obstacles remove row capacity; fixed logic, blockages and later anchors
  // only occupy sites.
  for (size_t r = 0; r < rows.size(); ++r) {
    for (const auto& [a, b] : rows[r].free) {
      grid.each(gap_rect(rows[r], a, b), [&](size_t bin, double area) {
        grid.bins[bin].capacity += area;
        if (on_capacity) {
          on_capacity(bin, r, area);
        }
      });
    }
  }
  for (size_t i = 0; i < fp.components.size(); ++i) {
    if (occupancy.roles[i] == Frame_role::fixed_logic) {
      grid.deposit(fp.components[i].place, true);
      reserve_gaps(rows, padded_rect(tech, fp.components[i], controls.padding_sites));
    }
  }
  if (hard_exclusions) {
    for (const auto& exclusion : ph::placement_exclusions(fp, grid.bounds)) {
      if (exclusion.kind == ph::Placement_mask::hard) {
        reserve_gaps(rows, exclusion.rect);
      }
    }
  }
  return occupancy;
}
}  // namespace livehd::placement
