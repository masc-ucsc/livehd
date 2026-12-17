// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "index_union_find.hpp"
#include "physical.hpp"

namespace livehd::physical {
const std::string& placement_site(const Technology& tech, const Macro& m, const std::string& base) {
  if (base.empty() || m.site == base || m.site.empty() || !m.klass.starts_with("CORE")) {
    return m.site;
  }
  const auto declared = tech.sites.find(m.site), grid = tech.sites.find(base);
  const auto plain = [](const Site& s) { return s.row_pattern.empty() && (s.klass.empty() || s.klass == "CORE"); };
  if (declared == tech.sites.end() || grid == tech.sites.end() || !plain(declared->second) || !plain(grid->second)) {
    return m.site;
  }
  const auto dbu = [&](double um) { return std::llround(um * tech.dbu); };
  const auto sw = dbu(grid->second.width), rh = dbu(grid->second.height);
  const auto w = dbu(declared->second.width), h = dbu(declared->second.height);
  if (sw > 0 && rh > 0 && w > 0 && h > rh && w % sw == 0 && h % rh == 0 && dbu(m.width) % w == 0 && dbu(m.height) % h == 0) {
    return grid->first;
  }
  return m.site;
}

std::optional<Orientation> row_site_at(const Technology& tech, const Row& row, const Macro& m, int64_t x, int64_t width, int64_t dbu, const std::string& base) {
  if (row.step <= 0 || x < row.x || width <= 0 || x + width > row.x + row.count * row.step) {
    return {};
  }
  const auto phase = (x - row.x) % row.step;
  if (m.site.empty() || row.site == placement_site(tech, m, base)) {
    return phase == 0 ? std::optional{row.orientation} : std::nullopt;
  }
  const auto& parent = tech.sites.at(row.site);
  if (parent.row_pattern.empty() || swaps_axes(row.orientation)) {
    return {};
  }
  const auto flip_x = [](Orientation o) { return o == Orientation::FS || o == Orientation::S; };
  const auto flip_y = [](Orientation o) { return o == Orientation::FN || o == Orientation::S; };
  int64_t offset = 0;
  std::optional<Orientation> result;
  for (const auto& [name, o] : parent.row_pattern) {
    const auto it = tech.sites.find(name);
    if (it == tech.sites.end() || !it->second.row_pattern.empty() || swaps_axes(o)
        || std::llround(it->second.height * dbu) != std::llround(parent.height * dbu)) {
      return {};
    }
    const auto part = std::llround(it->second.width * dbu);
    if (part <= 0 || part > row.step - offset) {
      return {};
    }
    const auto start = flip_y(row.orientation) ? row.step - offset - part : offset;
    if (name == m.site && phase == start && width <= part) {
      const bool fx = flip_x(o) != flip_x(row.orientation), fy = flip_y(o) != flip_y(row.orientation);
      result = fx ? (fy ? Orientation::S : Orientation::FS) : (fy ? Orientation::FN : Orientation::N);
    }
    offset += part;
  }
  return offset == row.step ? result : std::nullopt;
}
std::vector<Rect> placement_outline(const Technology& tech, const Component& cell, int64_t dbu) {
  std::vector<Rect> pieces;
  const auto& macro = tech.macros.at(cell.macro);
  const auto& p = cell.place;
  const Rect body = placed_rect(macro, p, dbu, {-macro.origin_x, -macro.origin_y, macro.width - macro.origin_x, macro.height - macro.origin_y});
  if (!tech.overlap_layers.empty()) {
    for (const auto& shape : macro.obstructions) {
      if (!tech.overlap_layers.contains(shape.layer)) {
        continue;
      }
      const auto box = placed_rect(macro, p, dbu, shape.rect);
      const auto snapped = snapped_dbu(box, 1e-6);
      if (!snapped || snapped->empty() || !body.expanded(1e-6).contains(*snapped)) {
        throw std::runtime_error("invalid LEF OVERLAP footprint: " + cell.name);
      }
      pieces.push_back(*snapped);
    }
  }
  if (pieces.empty()) {
    pieces.push_back({double(p.x), double(p.y), p.x + (p.width ? double(p.width) : std::round(body.xh - body.xl)),
                      p.y + (p.height ? double(p.height) : std::round(body.yh - body.yl))});
  }
  return pieces;
}
namespace {
// Sweep implant union cross-sections in both axes. Abutting fillers can jointly
// satisfy WIDTH even when none of their individual rectangles is wide enough.
void check_width(const std::vector<Rect>& rects, double width, bool transpose, const std::string& layer) {
  if (width <= 0) {
    return;
  }
  using Interval = std::pair<double, double>;
  struct Event {
    double at;
    Interval interval;
    int delta;
  };
  std::vector<Event> events;
  for (auto r : rects) {
    if (transpose) {
      r = {r.yl, r.xl, r.yh, r.xh};
    }
    events.push_back({
        r.xl, {r.yl, r.yh},
         1
    });
    events.push_back({
        r.xh, {r.yl, r.yh},
         -1
    });
  }
  std::ranges::sort(events, {}, &Event::at);
  std::map<Interval, int> active;
  for (size_t i = 0; i < events.size();) {
    const auto at = events[i].at;
    do {
      const auto& e = events[i++];
      if ((active[e.interval] += e.delta) == 0) {
        active.erase(e.interval);
      }
    } while (i < events.size() && events[i].at == at);
    double lo = 0, hi = 0;
    for (const auto& [span, count] : active) {
      if (hi <= lo || span.first > hi) {
        if (hi > lo && hi - lo < width) {
          throw std::runtime_error("implant WIDTH violation on " + layer);
        }
        lo = span.first;
        hi = span.second;
      } else {
        hi = std::max(hi, span.second);
      }
    }
    if (hi > lo && hi - lo < width) {
      throw std::runtime_error("implant WIDTH violation on " + layer);
    }
  }
}
}  // namespace
void check_implant_rules(const Technology& tech, const Floorplan& fp) {
  if (tech.implant_layers.empty()) {
    return;
  }
  std::map<std::string, std::vector<Rect>> shapes;
  for (const auto& cell : fp.components) {
    const auto& macro = tech.macros.at(cell.macro);
    for (const auto& s : macro.obstructions) {
      if (tech.implant_layers.contains(s.layer)) {
        auto r = snapped_dbu(placed_rect(macro, cell.place, fp.dbu, s.rect), 1e-6);
        if (!r || r->empty()) {
          throw std::runtime_error("invalid implant rectangle: " + cell.name);
        }
        shapes[s.layer].push_back(*r);
      }
    }
  }
  for (auto& [name, rects] : shapes) {
    std::ranges::sort(rects, {}, &Rect::xl);
    const auto& rule = tech.implant_layers.at(name);
    const auto width = rule_dbu(rule.width, fp.dbu);
    check_width(rects, width, false, name);
    check_width(rects, width, true, name);
  }
  for (const auto& [name, rects] : shapes) {
    for (const auto& [target, microns] : tech.implant_layers.at(name).spacing) {
      const auto other = shapes.find(target);
      if (other == shapes.end()) {
        continue;
      }
      const auto distance = rule_dbu(microns, fp.dbu);
      const auto& rhs = other->second;
      const bool same = name == target;
      Index_union_find merged(same ? rects.size() : 0);
      if (same) {
        for (size_t i = 0; i < rects.size(); ++i) {
          for (size_t j = i + 1; j < rects.size() && rects[j].xl <= rects[i].xh; ++j) {
            if (rects[i].touches(rects[j])) {
              merged.merge(i, j);
            }
          }
        }
      }
      size_t first = 0;
      for (size_t i = 0; i < rects.size(); ++i) {
        const auto& a = rects[i];
        while (first < rhs.size() && rhs[first].xh + distance < a.xl) {
          ++first;
        }
        for (size_t j = same ? std::max(first, i + 1) : first; j < rhs.size() && rhs[j].xl < a.xh + distance; ++j) {
          if (same && merged.find(i) == merged.find(j)) {
            continue;
          }
          if (spacing_conflict(a, rhs[j], distance, tech.clearance_measure)) {
            throw std::runtime_error("implant SPACING violation on " + name + "/" + target);
          }
        }
      }
    }
  }
}
}  // namespace livehd::physical
