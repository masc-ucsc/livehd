// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "chunk_slots.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <tuple>

namespace livehd::placement {
namespace {
double center(const Chunk_box& b, int k) { return .5 * (b[k] + b[k + 2]); }
double cost(const Macro_slot& s, const Chunk_box& b) {
  double x = center(b, 0) - s.goal[0], y = center(b, 1) - s.goal[1];
  return x * x + y * y;
}
// Split the sites and preferred locations at matching ranks along the
// longer axis. Stop at small groups for local minimum-displacement swaps.
void match(std::span<Macro_slot*> goals, std::span<Chunk_box> sites) {
  if (goals.size() <= 16) {
    for (size_t i = 0; i < sites.size(); ++i) {
      goals[i]->box = sites[i];
    }
    return;
  }
  auto bounds = sites.front();
  for (const auto& b : sites) {
    for (int k : {0, 1}) {
      bounds[k] = std::min(bounds[k], b[k]);
      bounds[k + 2] = std::max(bounds[k + 2], b[k + 2]);
    }
  }
  int k = (bounds[3] - bounds[1] > bounds[2] - bounds[0]);
  std::stable_sort(goals.begin(), goals.end(), [k](auto* a, auto* b) { return a->goal[k] < b->goal[k]; });
  std::stable_sort(sites.begin(), sites.end(), [k](const auto& a, const auto& b) { return a[k] < b[k]; });
  const auto half = goals.size() / 2;
  match(goals.first(half), sites.first(half));
  match(goals.subspan(half), sites.subspan(half));
}

// A shelf packing by size alone strands entire banks on one edge. Interleave
// equal-height rows in the order preferred by the placer. A complete packing
// must beat the current assignment before it can replace any of its slots.
void try_rows(std::span<Macro_slot*> slots, const Chunk_box& bounds, std::array<double, 2> pitch, std::span<const Chunk_box> excluded, int x) {
  const int y = 1 - x;
  const auto width = [&](size_t i) { return slots[i]->box[x + 2] - slots[i]->box[x]; };
  std::map<double, std::vector<size_t>> rows;
  for (size_t i = 0; i < slots.size(); ++i) {
    const auto& b = slots[i]->box;
    rows[b[y + 2] - b[y]].push_back(i);
  }
  if (rows.size() <= 1) {
    return;
  }
  std::set<std::pair<double, double>> next;
  for (auto& [height, ids] : rows) {
    std::stable_sort(ids.begin(), ids.end(), [&](auto a, auto b) { return slots[a]->goal[y] > slots[b]->goal[y]; });
    next.emplace(slots[ids.back()]->goal[y], height);
  }
  std::vector<Chunk_box> trial(slots.size());
  double bottom = bounds[y] + pitch[y];
  while (!next.empty()) {
    const auto h = next.begin()->second;
    next.erase(next.begin());
    auto& ids = rows.at(h);
    if (bottom + h + pitch[y] > bounds[y + 2]) {
      return;
    }
    // Split the row at every cutout it crosses. Keep a pitch free for
    // routing-track adjustment on each side of an obstacle.
    std::vector<std::pair<double, double>> walls;
    for (const auto& b : excluded) {
      if (bottom < b[y + 2] && b[y] < bottom + h) {
        walls.emplace_back(b[x], b[x + 2]);
      }
    }
    std::ranges::sort(walls);
    walls.emplace_back(bounds[x + 2], bounds[x + 2]);
    const size_t before = ids.size();
    double left = bounds[x];
    for (auto [right, end] : walls) {
      std::vector<size_t> strip;
      double room = right - left - pitch[x];
      while (!ids.empty() && width(ids.back()) + pitch[x] <= room) {
        strip.push_back(ids.back());
        room -= width(ids.back()) + pitch[x];
        ids.pop_back();
      }
      std::stable_sort(strip.begin(), strip.end(), [&](auto a, auto b) { return slots[a]->goal[x] < slots[b]->goal[x]; });
      for (auto i : strip) {
        const auto wanted = slots[i]->goal[x] - .5 * width(i) - left - pitch[x];
        const auto extra = pitch[x] * std::clamp(std::round(wanted / pitch[x]), 0., std::floor(room / pitch[x]));
        left += pitch[x] + extra;
        room -= extra;
        auto& b = trial[i];
        b[x] = left;
        b[x + 2] = left + width(i);
        b[y] = bottom;
        b[y + 2] = bottom + h;
        left = b[x + 2];
      }
      left = std::max(left, end);
    }
    if (before == ids.size()) {
      return;
    }
    if (!ids.empty()) {
      next.emplace(slots[ids.back()]->goal[y], h);
    }
    bottom += h + pitch[y];
  }
  double saving = 0;
  for (size_t i = 0; i < slots.size(); ++i) {
    saving += cost(*slots[i], slots[i]->box) - cost(*slots[i], trial[i]);
  }
  if (saving > 0) {
    for (size_t i = 0; i < slots.size(); ++i) {
      slots[i]->box = trial[i];
    }
  }
}
}  // namespace

void fit_macro_slots(std::vector<Macro_slot>& slots, Chunk_box bounds, std::array<double, 2> pitch, std::span<const Chunk_box> excluded,
                     std::span<const Chunk_box> pieces) {
  if (slots.empty()) {
    return;
  }
  std::map<std::array<double, 2>, std::vector<Macro_slot*>> banks;
  for (auto& s : slots) {
    banks[{s.box[2] - s.box[0], s.box[3] - s.box[1]}].push_back(&s);
  }
  for (auto& [size, goals] : banks) {
    if (goals.size() < 2) {
      continue;
    }
    std::vector<Chunk_box> sites;
    double before = 0;
    for (const auto* s : goals) {
      before += cost(*s, s->box);
      sites.push_back(s->box);
    }
    auto original = sites;
    auto order = goals;
    match(goals, sites);
    double after = 0;
    for (const auto* s : goals) {
      after += cost(*s, s->box);
    }
    if (after > before) {
      for (size_t i = 0; i < order.size(); ++i) {
        order[i]->box = original[i];
      }
    }
    for (int sweep = 0; sweep < 4; ++sweep) {
      bool changed = false;
      for (size_t i = 0; i < goals.size(); ++i) {
        auto& a = *goals[i];
        for (size_t j = i + 1; j < std::min(goals.size(), i + 64); ++j) {
          auto& b = *goals[j];
          if (cost(a, b.box) + cost(b, a.box) < cost(a, a.box) + cost(b, b.box)) {
            std::swap(a.box, b.box);
            changed = true;
          }
        }
      }
      if (!changed) {
        break;
      }
    }
  }
  // Respect each piece of a fine tile in the initial plan. A merged
  // worker can use the entire union, including its internal seams.
  if (banks.size() > 1) {
    for (const auto& region : pieces.empty() ? std::span(&bounds, 1) : pieces) {
      std::vector<Macro_slot*> local;
      for (auto& s : slots) {
        const auto& b = s.box;
        if (region[0] <= b[0] && region[1] <= b[1] && b[2] <= region[2] && b[3] <= region[3]) {
          local.push_back(&s);
        }
      }
      for (int k : {0, 1}) {
        try_rows(local, region, pitch, excluded, k);
      }
    }
  }
  // Sweep perpendicular to motion. Only obstacles with overlapping
  // projections constrain this coordinate, including cutouts of a T.
  auto box = [&](size_t i) -> const Chunk_box& { return i < slots.size() ? slots[i].box : excluded[i - slots.size()]; };
  for (int pass = 0; pass < 4; ++pass) {
    bool moved = false;
    for (int k : {0, 1}) {
      const int m = 1 - k;
      // The immediate neighbors of each box in each strip suffice. Store
      // only changed adjacencies, even for thousands of macros in one row.
      std::vector<std::tuple<double, bool, size_t>> events;
      std::vector<std::vector<size_t>> neighbors(slots.size());
      for (size_t i = 0; i < slots.size() + excluded.size(); ++i) {
        events.emplace_back(box(i)[m], true, i);
        events.emplace_back(box(i)[m + 2], false, i);
      }
      std::ranges::sort(events);  // Departures precede entries on a shared edge.
      std::set<std::pair<double, size_t>> line;
      auto join = [&](auto it) {
        if (it == line.begin() || it == line.end()) {
          return;
        }
        auto a = std::prev(it)->second, b = it->second;
        if (a < slots.size()) {
          neighbors[a].push_back(b);
        }
        if (b < slots.size()) {
          neighbors[b].push_back(a);
        }
      };
      for (auto [pos, enter, i] : events) {
        auto key = std::pair{box(i)[k], i};
        if (enter) {
          auto it = line.insert(key).first;
          join(it);
          join(std::next(it));
        } else {
          join(line.erase(line.find(key)));
        }
      }
      for (size_t j = 0; j < slots.size(); ++j) {
        const auto i = pass % 2 ? slots.size() - 1 - j : j;
        auto& s = slots[i];
        auto& b = s.box;
        const auto width = b[k + 2] - b[k];
        const auto fits = [&](const auto& p) { return p[0] <= b[0] && p[1] <= b[1] && b[2] <= p[2] && b[3] <= p[3]; };
        const auto piece = std::ranges::find_if(pieces, fits);
        const auto& limit = piece == pieces.end() ? bounds : *piece;
        double lo = limit[k], hi = limit[k + 2] - width;
        for (auto id : neighbors[i]) {
          const auto& p = box(id);
          if (p[k + 2] <= b[k]) {
            lo = std::max(lo, p[k + 2]);
          } else {
            hi = std::min(hi, p[k] - width);
          }
        }
        // Leave a free site or row for the later routing phase adjustment
        // wherever the initial packing already provided it.
        if (b[k] - lo >= pitch[k]) {
          lo += pitch[k];
        }
        if (hi - b[k] >= pitch[k]) {
          hi -= pitch[k];
        }
        if (lo > hi) {
          throw Chunk_plan_infeasible("inconsistent padded macro reservations");
        }
        auto delta = pitch[k] * std::round((s.goal[k] - center(b, k)) / pitch[k]);
        auto start = std::clamp(b[k] + delta, lo, hi);
        moved |= start != b[k];
        b[k] = start;
        b[k + 2] = start + width;
      }
    }
    if (!moved) {
      break;
    }
  }
}
}  // namespace livehd::placement
