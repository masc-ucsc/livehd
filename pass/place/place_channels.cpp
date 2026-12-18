// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "place_internal.hpp"

namespace livehd::placement {
namespace {
struct Channel_box {
  std::array<int64_t, 2> lo, hi;
};
Channel_box box(const Ann_place& p) {
  return {
      {          p.x,            p.y},
      {p.x + p.width, p.y + p.height}
  };
}
int64_t gap(const Channel_box& a, const Channel_box& b, int axis) { return std::max(a.lo[axis] - b.hi[axis], b.lo[axis] - a.hi[axis]); }
struct Channel {
  size_t left, right;
  int axis;
  double pressure;
};
}  // namespace

Channel_refinement refine_channels(const ph::Technology& tech, ph::Floorplan& frame, const Options& options, bool permit_moves) {
  Channel_refinement result;
  if (!options.channel_refine || frame.rows.empty() || frame.dbu != tech.dbu) {
    return result;
  }
  const auto& site = tech.sites.at(frame.rows.front().site);
  const auto halo = resolved_macro_halo(options, site.height);
  const int64_t sw = frame.rows.front().step, rh = std::llround(site.height * frame.dbu);
  if (sw <= 0 || rh <= 0) {
    return result;
  }
  const int64_t pitch[] = {sw, rh};
  const int64_t pad[] = {macro_halo(halo.first, frame.dbu, sw), macro_halo(halo.second, frame.dbu, rh)};
  const auto [cx, cy] = placement_cell_halo(options, site, frame.dbu);
  const int64_t clearance[] = {cx, cy};
  // Leave a strip for local logic and repeaters. Round both edges inward
  // to actual sites rather than treating a sub-site gap as usable area.
  const int64_t target[] = {5 * rh, 4 * rh};
  const int64_t origin[] = {frame.rows.front().x, frame.rows.front().y};
  const auto usable = [&](const Channel_box& a, const Channel_box& b, int axis) {
    const auto step = pitch[axis];
    const auto l = a.hi[axis] + clearance[axis] - origin[axis];
    const auto r = b.lo[axis] - clearance[axis] - origin[axis];
    return (r / step - (l + step - 1) / step) * step;
  };

  std::vector<size_t> ids;
  std::vector<Channel_box> boxes;
  for (size_t i = 0; i < frame.components.size(); ++i) {
    const auto& c = frame.components[i];
    const auto m = tech.macros.find(c.macro);
    if (m == tech.macros.end()) {
      return result;  // Generated memory without a physical master.
    }
    if (!ph::hard_macro(m->second) || ph::placement_mask(c, tech) != ph::Placement_mask::none) {
      continue;
    }
    if (c.place.width <= 0 || c.place.height <= 0 || c.place.status == Status::UNPLACED) {
      return result;
    }
    ids.push_back(i);
    boxes.push_back(box(c.place));
  }
  if (ids.size() < 2) {
    return result;
  }

  // Index the provisional cell centers along each axis once. Only demand
  // near a tight pair of facing edges can justify moving a memory.
  std::array<std::vector<std::pair<int64_t, int64_t>>, 2> centers;
  for (const auto& c : frame.components) {
    if (c.place.status == Status::PLACED && tech.macros.at(c.macro).klass.starts_with("CORE")) {
      const auto x = c.place.x + c.place.width / 2, y = c.place.y + c.place.height / 2;
      centers[0].emplace_back(x, y);
      centers[1].emplace_back(y, x);
    }
  }
  for (auto& list : centers) {
    std::sort(list.begin(), list.end());
  }
  std::vector<Channel> channels;
  for (size_t i = 0; i < ids.size(); ++i) {
    for (size_t j = i + 1; j < ids.size(); ++j) {
      for (int axis : {0, 1}) {
        const auto& a = boxes[i];
        const auto& b = boxes[j];
        const int other = 1 - axis;
        const auto lo = std::max(a.lo[other], b.lo[other]), hi = std::min(a.hi[other], b.hi[other]);
        const auto width = gap(a, b, axis);
        if (hi <= lo || width < 0 || width >= 2 * clearance[axis] + target[axis] + 2 * pad[axis]) {
          continue;
        }
        const auto l = a.hi[axis] <= b.lo[axis] ? i : j;
        const auto r = l == i ? j : i;
        const auto& list = centers[axis];
        auto it = std::lower_bound(list.begin(), list.end(), std::pair<int64_t, int64_t>{boxes[l].hi[axis], INT64_MIN});
        size_t cells = 0;
        for (; it != list.end() && it->first < boxes[r].lo[axis]; ++it) {
          cells += it->second >= lo && it->second < hi;
        }
        channels.push_back({l, r, axis, double(cells) * rh / (hi - lo)});
      }
    }
  }
  if (channels.empty()) {
    return result;
  }
  // Each planner pose is a strong anchor. Try a single translation per
  // macro. A candidate must reduce pressure across all affected channels,
  // including any channel it narrows, enough to pay for its displacement.
  const bool move = permit_moves && (options.macro_pdn == "off" || options.macro_pdn == "auto") && !options.gui && !options.macro_replay_poses
                    && !options.fixed_macro_poses && options.macro_seed_state.empty() && options.chunk_manifest.empty() && frame.blockages.empty()
                    && frame.special_nets.empty() && std::ranges::none_of(frame.nets, [](const auto& n) { return !n.wires.empty(); });
  if (move) {
    const auto original = boxes;
    Channel_box core{
        {INT64_MAX, INT64_MAX},
        {INT64_MIN, INT64_MIN}
    };
    for (const auto& row : frame.rows) {
      core.lo[0] = std::min<int64_t>(core.lo[0], row.x);
      core.lo[1] = std::min<int64_t>(core.lo[1], row.y);
      core.hi[0] = std::max<int64_t>(core.hi[0], row.x + row.count * row.step);
      core.hi[1] = std::max<int64_t>(core.hi[1], row.y + rh);
    }
    const auto grid = std::max<int64_t>(1, std::llround(tech.manufacturing_grid * frame.dbu));
    std::vector<std::vector<size_t>> neighbors(ids.size());
    for (size_t i = 0; i < channels.size(); ++i) {
      neighbors[channels[i].left].push_back(i);
      neighbors[channels[i].right].push_back(i);
    }
    const auto score = [&](size_t i) {
      double cost = 0;
      for (auto k : neighbors[i]) {
        const auto& c = channels[k];
        const auto width = usable(boxes[c.left], boxes[c.right], c.axis);
        cost += (1 + c.pressure) * std::max<int64_t>(0, target[c.axis] - width);
      }
      return cost;
    };
    for (size_t i = 0; i < ids.size(); ++i) {
      const auto& c = frame.components[ids[i]];
      if (c.place.status != Status::PLACED || !std::ranges::any_of(neighbors[i], [&](size_t k) {
            const auto& ch = channels[k];
            return ch.pressure > 0 && usable(boxes[ch.left], boxes[ch.right], ch.axis) < target[ch.axis];
          })) {
        continue;
      }
      const auto lattice = macro_track_lattice(tech, frame, c.macro, c.place.orientation);
      if (!lattice && !tech.macros.at(c.macro).pins.empty()) {
        continue;
      }
      auto best = boxes[i];
      auto best_cost = score(i);
      for (int axis : {0, 1}) {
        const auto step = std::lcm(grid, lattice ? lattice->period[axis] : int64_t{1});
        const auto limit = std::min(pad[axis], target[axis] * 2);
        if (step <= 0 || step > limit) {
          continue;
        }
        for (int sign : {-1, 1}) {
          for (int part = 1; part <= 8; ++part) {
            const int64_t delta = sign * (limit * part / 8 / step) * step;
            if (!delta || original[i].lo[axis] + delta < core.lo[axis] || original[i].hi[axis] + delta > core.hi[axis]) {
              continue;
            }
            boxes[i] = original[i];
            boxes[i].lo[axis] += delta;
            boxes[i].hi[axis] += delta;
            const auto cost = score(i) + std::abs(delta);
            if (cost >= best_cost) {
              continue;
            }
            bool fits = true;
            for (size_t j = 0; j < ids.size(); ++j) {
              if (i != j && gap(boxes[i], boxes[j], 0) < 2 * pad[0] && gap(boxes[i], boxes[j], 1) < 2 * pad[1]) {
                fits = false;
                break;
              }
            }
            if (fits) {
              best = boxes[i];
              best_cost = cost;
            }
          }
        }
      }
      boxes[i] = best;
    }
    // Check the entire proposed frame, including core bounds, actual LEF
    // outlines, fixed standard cells and the technology's channel rules.
    for (size_t i = 0; i < ids.size(); ++i) {
      auto& p = frame.components[ids[i]].place;
      const auto d = std::abs(boxes[i].lo[0] - p.x) + std::abs(boxes[i].lo[1] - p.y);
      result.moved += d != 0;
      result.displacement_dbu += d;
      p.x = boxes[i].lo[0];
      p.y = boxes[i].lo[1];
    }
    if (result.moved) {
      try {
        check_fixed_and_macro_legality(tech, frame, options);
      } catch (const std::runtime_error&) {
        for (size_t i = 0; i < ids.size(); ++i) {
          auto& p = frame.components[ids[i]].place;
          p.x = original[i].lo[0];
          p.y = original[i].lo[1];
        }
        result = {};
        boxes = original;
      }
    }
  }
  if (!options.cell_halo) {
    // Only the final cell exclusion can shrink. Keep at least three
    // quarters of the original halo, rounded up to a site or row.
    int64_t adjusted[] = {pad[0], pad[1]};
    for (const auto& c : channels) {
      const auto a = c.axis;
      const auto missing = target[a] - usable(boxes[c.left], boxes[c.right], a);
      if (missing > 0) {
        const auto step = pitch[a];
        const auto shrink = std::min(pad[a] / 4 / step, (missing + 2 * step - 1) / (2 * step));
        adjusted[a] = std::min(adjusted[a], pad[a] - shrink * step);
      }
    }
    if (adjusted[0] < pad[0] || adjusted[1] < pad[1]) {
      result.cell_halo = std::pair{std::min(halo.first, double(adjusted[0]) / frame.dbu), std::min(halo.second, double(adjusted[1]) / frame.dbu)};
    }
  }
  return result;
}
}  // namespace livehd::placement
