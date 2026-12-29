// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "chunk_legalize.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

#include "inou/lefdef/routing_geometry.hpp"
#include "multirow.hpp"

namespace livehd::placement {
namespace {
namespace ph = physical;
using Tile = std::array<double, 4>;
ph::Rect rect(const Tile& t) { return {t[0], t[1], t[2], t[3]}; }
}  // namespace

// A body may straddle two adjacent tiles of its own home. Find maximal
// rectangles inside the union once per irregular home, before shrinking
// them by the individual cell dimensions. For any contiguous band of
// horizontal strips, intersect their usable horizontal intervals.
std::vector<ph::Rect> inscribed_rectangles(Chunk_regions home) {
  using Intervals = std::vector<std::pair<double, double>>;
  std::vector<double> edges;
  for (const auto& t : home) {
    edges.push_back(t[1]);
    edges.push_back(t[3]);
  }
  std::ranges::sort(edges);
  edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
  std::vector<Intervals> strips;
  for (size_t i = 1; i < edges.size(); ++i) {
    Intervals spans;
    for (const auto& t : home) {
      if (t[1] <= edges[i - 1] && edges[i] <= t[3]) {
        spans.emplace_back(t[0], t[2]);
      }
    }
    strips.push_back(ph::merge_intervals(std::move(spans)));
  }
  std::vector<ph::Rect> result;
  for (size_t i = 0; i < strips.size(); ++i) {
    auto common = strips[i];
    for (size_t j = i; j < strips.size() && !common.empty(); ++j) {
      if (j > i) {
        Intervals next;
        for (auto [l, r] : common) {
          for (auto [a, b] : strips[j]) {
            if (std::max(l, a) < std::min(r, b)) {
              next.emplace_back(std::max(l, a), std::min(r, b));
            }
          }
        }
        common = std::move(next);
      }
      for (auto [l, r] : common) {
        const ph::Rect box{l, edges[i], r, edges[j + 1]};
        if (!std::ranges::any_of(result, [&](const auto& other) { return other.contains(box); })) {
          std::erase_if(result, [&](const auto& other) { return box.contains(other); });
          result.push_back(box);
        }
      }
    }
  }
  return result;
}
bool chunk_contains(Chunk_regions home, const ph::Rect& body) {
  if (home.empty() || rect(home.front()).contains(body)) {
    return true;
  }
  if (home.size() == 1) {
    return false;
  }
  std::vector<ph::Rect> pieces;
  pieces.reserve(home.size());
  for (const auto& t : home) {
    pieces.push_back(rect(t));
  }
  return ph::rect_union_covers(body, pieces);
}

void restrict_chunk_domains(const ph::Technology& tech, const ph::Floorplan& fp, std::span<const Chunk_regions> homes, Terminal_legalize_options& options) {
  if (homes.empty()) {
    return;
  }
  if (homes.size() != fp.components.size() || (!options.domains.empty() && options.domains.size() != homes.size())) {
    throw std::invalid_argument("chunk domains require one home per component");
  }
  options.hard_exclusions = true;
  options.domains.resize(homes.size());
  std::map<std::pair<const Tile*, size_t>, std::vector<ph::Rect>> masks;
  for (size_t i = 0; i < homes.size(); ++i) {
    const auto home = homes[i];
    if (home.empty()) {
      continue;
    }
    const auto& c = fp.components[i];
    const auto role = frame_role(tech, c);
    if (role != Frame_role::movable && role != Frame_role::fixed_logic) {
      continue;
    }
    const auto& p = c.place;
    auto& domain = options.domains[i];
    std::optional<ph::Rect> bounds;
    std::vector<ph::Rect> pieces;
    const auto add = [&](ph::Rect b) {
      b.xh -= p.width;
      b.yh -= p.height;
      if (domain.origins) {
        b = b.intersection(*domain.origins);
      }
      // A single available legal origin is a valid domain.
      if (b.xl <= b.xh && b.yl <= b.yh) {
        if (bounds) {
          if (pieces.empty()) {
            pieces.push_back(*bounds);
          }
          pieces.push_back(b);
          *bounds = bounds->hull(b);
        } else {
          bounds = b;
        }
      }
    };
    if (home.size() == 1) {
      add(rect(home.front()));
    } else {
      auto [it, fresh] = masks.try_emplace({home.data(), home.size()});
      if (fresh) {
        it->second = inscribed_rectangles(home);
      }
      for (const auto& box : it->second) {
        add(box);
      }
    }
    domain.origins = bounds;
    domain.regions = std::move(pieces);
    if (!bounds || ((domain.hold || role == Frame_role::fixed_logic) && !domain.allows(p.x, p.y))) {
      throw Terminal_legalize_unfit("chunk cannot contain the complete footprint of " + c.name);
    }
  }
}

size_t legalize_chunk_cells(const ph::Technology& tech, ph::Floorplan& frame, std::span<const Chunk_regions> homes, const Occupancy_controls& controls) {
  if (homes.empty()) {
    return 0;
  }
  // A displaced placement needs only site packing. Leave the connectivity,
  // timing and routing data in the original frame and commit atomically.
  ph::Floorplan fp;
  fp.dbu = frame.dbu;
  fp.die = frame.die;
  fp.rows = frame.rows;
  fp.blockages = frame.blockages;
  fp.components = frame.components;
  Terminal_legalize_options options;
  options.bins_x = controls.bins_x;
  options.bins_y = controls.bins_y;
  options.max_density = controls.max_density;
  options.target_density = .5 * controls.max_density;
  options.critical_padding_sites = options.padding_sites = controls.padding_sites;
  options.macro_halo_x_dbu = controls.macro_halo_x_dbu;
  options.macro_halo_y_dbu = controls.macro_halo_y_dbu;
  options.macro_halos = controls.macro_halos;
  options.critical_pair_limit = options.local_pair_limit = 0;
  options.remainder_wire_weight = 0;
  restrict_chunk_domains(tech, fp, homes, options);
  bool multirow = false;
  for (size_t i = 0; i < fp.components.size(); ++i) {
    auto& c = fp.components[i];
    if (frame_role(tech, c) != Frame_role::movable) {
      continue;
    }
    multirow |= is_multirow_core(tech, tech.macros.at(c.macro), fp);
    // Begin the bin search inside the home even if native legalization
    // displaced the cell a long way. No site is occupied until packing.
    if (const auto& b = options.domains[i].origins) {
      c.place.x = std::llround(std::clamp(double(c.place.x), b->xl, b->xh));
      c.place.y = std::llround(std::clamp(double(c.place.y), b->yl, b->yh));
    }
  }
  Multirow_report anchors;
  if (multirow) {
    Multirow_options config;
    config.occupancy = controls;
    config.domains = options.domains;
    try {
      anchors = anchor_multirow_cells(tech, fp, config);
    } catch (const Multirow_no_space&) {
      config.compact = true;
      anchors = anchor_multirow_cells(tech, fp, config);
    }
  }
  terminal_legalize(tech, fp, {}, options);
  release_multirow_anchors(fp, anchors);
  size_t moved = 0;
  for (size_t i = 0; i < fp.components.size(); ++i) {
    moved += frame.components[i].place != fp.components[i].place;
  }
  frame.components = std::move(fp.components);
  return moved;
}
}  // namespace livehd::placement
